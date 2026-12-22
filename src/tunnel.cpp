#include "tunnel.hpp"
#include <nghttp2/nghttp2.h>
#include <openssl/err.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <iostream>
#include <map>
#include <stdexcept>

namespace vless {
namespace {
constexpr size_t high_water = 256 * 1024;
constexpr size_t max_streams = 64;
constexpr size_t max_pending = max_message + high_water * 2;
constexpr size_t chunk_size = 16384;
using Clock = std::chrono::steady_clock;

void check(int result) {
    if (result < 0) throw std::runtime_error(nghttp2_strerror(result));
}
nghttp2_nv header(const char* name, const std::string& value) {
    return {reinterpret_cast<uint8_t*>(const_cast<char*>(name)),
            reinterpret_cast<uint8_t*>(const_cast<char*>(value.data())),
            std::strlen(name), value.size(), NGHTTP2_NV_FLAG_NONE};
}
bool grpc_content(const std::string& value) {
    return value == "application/grpc" || value.rfind("application/grpc+proto", 0) == 0 ||
           value.rfind("application/grpc;", 0) == 0;
}

struct Stream {
    Socket peer;
    Buffer incoming_frames;
    Buffer to_peer;
    Buffer outgoing_frames;
    std::string method, path, content, http_status, grpc_status;
    size_t credit = 0;
    size_t header_bytes = 0;
    bool request_valid = false;
    bool response_headers = false;
    bool vless_ready = false;
    bool peer_eof = false;
    bool remote_eof = false;
    bool peer_shutdown = false;
    bool h2_closed = false;
    bool failed = false;
    bool provider_done = false;
    bool headers_submitted = false;
    int status = 0;
};

class Tunnel {
public:
    Tunnel(SSL* tls, int fd, const Uuid& uuid, std::string path, bool server,
           Connector connector = connect_tcp)
        : tls_(tls), fd_(fd), uuid_(uuid), path_(std::move(path)), server_(server),
          connector_(std::move(connector)), session_(nullptr, nghttp2_session_del) {
        nghttp2_session_callbacks* callbacks = nullptr;
        check(nghttp2_session_callbacks_new(&callbacks));
        std::unique_ptr<nghttp2_session_callbacks, decltype(&nghttp2_session_callbacks_del)> cb(callbacks, nghttp2_session_callbacks_del);
        nghttp2_session_callbacks_set_on_begin_headers_callback(callbacks, begin_headers);
        nghttp2_session_callbacks_set_on_header_callback(callbacks, on_header);
        nghttp2_session_callbacks_set_on_frame_recv_callback(callbacks, on_frame);
        nghttp2_session_callbacks_set_on_data_chunk_recv_callback(callbacks, on_data);
        nghttp2_session_callbacks_set_on_stream_close_callback(callbacks, on_close);
        nghttp2_option* options = nullptr;
        check(nghttp2_option_new(&options));
        std::unique_ptr<nghttp2_option, decltype(&nghttp2_option_del)> opt(options, nghttp2_option_del);
        nghttp2_option_set_no_auto_window_update(options, 1);
        nghttp2_session* raw = nullptr;
        if (server) check(nghttp2_session_server_new2(&raw, callbacks, this, options));
        else check(nghttp2_session_client_new2(&raw, callbacks, this, options));
        session_.reset(raw);
        const nghttp2_settings_entry settings[] = {
            {NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS, max_streams},
            {NGHTTP2_SETTINGS_INITIAL_WINDOW_SIZE, high_water},
            {NGHTTP2_SETTINGS_MAX_HEADER_LIST_SIZE, 8192}
        };
        check(nghttp2_submit_settings(s(), NGHTTP2_FLAG_NONE, settings, std::size(settings)));
    }

    void start_client(const std::string& authority, Socket local, const Destination& target) {
        auto stream = std::make_unique<Stream>();
        stream->peer = std::move(local);
        const auto request = request_header(uuid_, target);
        stream->outgoing_frames.append(grpc_frame(request.data(), request.size()));
        const std::string post = "POST", https = "https", content = "application/grpc", trailers = "trailers", identity = "identity";
        const nghttp2_nv headers[] = {header(":method", post), header(":scheme", https),
            header(":path", path_), header(":authority", authority), header("content-type", content),
            header("te", trailers), header("grpc-accept-encoding", identity)};
        auto provider = data_provider();
        const int32_t id = nghttp2_submit_request(s(), nullptr, headers, std::size(headers), &provider, nullptr);
        check(id);
        socks_reply(stream->peer.get(), 0);
        streams_.emplace(id, std::move(stream));
    }

    void run() {
        auto last_activity = Clock::now();
        while (true) {
            cleanup();
            if (!server_ && streams_.empty() && wire_.empty() && !nghttp2_session_want_write(s())) return;
            if (!nghttp2_session_want_read(s()) && !nghttp2_session_want_write(s()) && wire_.empty()) return;
            prepare_wire();
            std::vector<pollfd> fds;
            std::vector<int32_t> ids;
            short tls_events = POLLIN;
            if (read_wants_write_ || (!wire_.empty() && !write_wants_read_)) tls_events |= POLLOUT;
            fds.push_back({fd_, tls_events, 0});
            for (auto& [id, stream] : streams_) {
                if (!stream->peer) continue;
                short events = 0;
                if (!stream->h2_closed && !stream->peer_eof && !stream->failed && stream->outgoing_frames.size() < high_water)
                    events |= POLLIN;
                if (!stream->to_peer.empty() && stream->vless_ready) events |= POLLOUT;
                if (events) { fds.push_back({stream->peer.get(), events, 0}); ids.push_back(id); }
            }
            const bool buffered = SSL_pending(tls_) > 0 && !read_wants_write_ && !write_wants_read_;
            int ready = poll(fds.data(), fds.size(), buffered ? 0 : 1000);
            if (ready < 0) { if (errno == EINTR) continue; throw std::runtime_error("poll failed"); }
            if (ready || buffered) last_activity = Clock::now();
            if (Clock::now() - last_activity > std::chrono::minutes(5)) return;
            const short events = fds[0].revents;
            if (events & (POLLERR | POLLNVAL)) throw std::runtime_error("TLS socket error");
            if (events & POLLHUP && !(events & (POLLIN | POLLOUT))) return;
            if (!wire_.empty() && ((write_wants_read_ && (events & (POLLIN | POLLHUP))) ||
                                   (!write_wants_read_ && !read_wants_write_ && (events & POLLOUT))))
                write_tls();
            if (!write_wants_read_ && ((read_wants_write_ && (events & POLLOUT)) ||
                                      (!read_wants_write_ && (buffered || (events & (POLLIN | POLLHUP)))))) {
                if (!read_tls()) return;
            }
            for (size_t i = 1; i < fds.size(); ++i) {
                auto* stream = find(ids[i - 1]);
                if (stream && stream->peer && stream->peer.get() == fds[i].fd)
                    peer_io(ids[i - 1], *stream, fds[i].revents);
            }
        }
    }

private:
    SSL* tls_;
    int fd_;
    Uuid uuid_;
    std::string path_;
    bool server_;
    Connector connector_;
    std::unique_ptr<nghttp2_session, decltype(&nghttp2_session_del)> session_;
    std::map<int32_t, std::unique_ptr<Stream>> streams_;
    Buffer wire_;
    bool write_wants_read_ = false;
    bool read_wants_write_ = false;
    std::array<uint8_t, chunk_size> tls_input_{};

    nghttp2_session* s() { return session_.get(); }
    Stream* find(int32_t id) {
        auto it = streams_.find(id);
        return it == streams_.end() ? nullptr : it->second.get();
    }
    static Tunnel& self(void* user) { return *static_cast<Tunnel*>(user); }
    static nghttp2_data_provider data_provider() {
        nghttp2_data_provider provider{};
        provider.read_callback = read_source;
        return provider;
    }
    void resume(int32_t id) {
        const int result = nghttp2_session_resume_data(s(), id);
        if (result != NGHTTP2_ERR_INVALID_ARGUMENT) check(result);
    }
    void queue(int32_t id, Stream& stream, const uint8_t* bytes, size_t size) {
        stream.outgoing_frames.append(grpc_frame(bytes, size));
        resume(id);
    }
    void submit_response(int32_t id, Stream& stream) {
        const std::string ok = "200", content = "application/grpc", identity = "identity";
        const nghttp2_nv headers[] = {header(":status", ok), header("content-type", content), header("grpc-accept-encoding", identity)};
        auto provider = data_provider();
        check(nghttp2_submit_response(s(), id, headers, std::size(headers), &provider));
        stream.headers_submitted = true;
    }
    void fail(int32_t id, Stream& stream, int status) {
        if (stream.failed) return;
        stream.failed = true;
        stream.status = status;
        stream.peer = Socket();
        stream.to_peer.clear();
        stream.outgoing_frames.clear();
        stream.incoming_frames.clear();
        stream.peer_eof = true;
        if (stream.h2_closed) return;
        if (server_ && !stream.provider_done) {
            if (!stream.headers_submitted) submit_response(id, stream);
            resume(id);
        } else {
            check(nghttp2_submit_rst_stream(s(), NGHTTP2_FLAG_NONE, id, NGHTTP2_CANCEL));
        }
    }
    void credit(int32_t id, Stream& stream) {
        if (stream.credit && !stream.h2_closed && stream.to_peer.size() < high_water) {
            check(nghttp2_session_consume_stream(s(), id, stream.credit));
            stream.credit = 0;
        }
    }
    void shutdown_peer(Stream& stream) {
        if (stream.remote_eof && stream.to_peer.empty() && stream.peer && !stream.peer_shutdown) {
            shutdown(stream.peer.get(), SHUT_WR);
            stream.peer_shutdown = true;
        }
    }
    void handle_data(int32_t id, Stream& stream, const uint8_t* data, size_t length) {
        if (stream.failed) return;
        if ((!server_ && !stream.response_headers) || (server_ && !stream.request_valid)) {
            fail(id, stream, 13); return;
        }
        stream.incoming_frames.append(data, length);
        while (auto payload = read_grpc_frame(stream.incoming_frames)) {
            stream.to_peer.append(*payload);
            if (stream.to_peer.size() > max_pending) throw std::runtime_error("stream buffer limit exceeded");
            if (!stream.vless_ready) {
                if (server_) {
                    const auto destination = parse_request(stream.to_peer, uuid_);
                    if (!destination) continue;
                    try { stream.peer = connector_(*destination); }
                    catch (const std::exception&) { fail(id, stream, 14); return; }
                    const uint8_t reply[] = {0, 0};
                    queue(id, stream, reply, sizeof(reply));
                    stream.vless_ready = true;
                } else {
                    stream.vless_ready = parse_response(stream.to_peer);
                }
            }
        }
    }
    static int begin_headers(nghttp2_session*, const nghttp2_frame* frame, void* user) noexcept {
        try {
            auto& t = self(user);
            const auto id = frame->hd.stream_id;
            if (t.server_ && frame->headers.cat == NGHTTP2_HCAT_REQUEST) {
                if (t.streams_.size() >= max_streams) {
                    check(nghttp2_submit_rst_stream(t.s(), NGHTTP2_FLAG_NONE, id, NGHTTP2_REFUSED_STREAM));
                    return 0;
                }
                t.streams_.emplace(id, std::make_unique<Stream>());
            }
            return 0;
        } catch (...) { return NGHTTP2_ERR_CALLBACK_FAILURE; }
    }
    static int on_header(nghttp2_session*, const nghttp2_frame* frame, const uint8_t* name, size_t namelen,
                         const uint8_t* value, size_t valuelen, uint8_t, void* user) noexcept {
        try {
            auto& t = self(user);
            auto* stream = t.find(frame->hd.stream_id);
            if (!stream) return 0;
            stream->header_bytes += namelen + valuelen + 32;
            if (stream->header_bytes > 16384) return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
            const std::string key(reinterpret_cast<const char*>(name), namelen);
            const std::string text(reinterpret_cast<const char*>(value), valuelen);
            if (key == ":method") stream->method = text;
            else if (key == ":path") stream->path = text;
            else if (key == "content-type") stream->content = text;
            else if (key == ":status") stream->http_status = text;
            else if (key == "grpc-status") stream->grpc_status = text;
            return 0;
        } catch (...) { return NGHTTP2_ERR_CALLBACK_FAILURE; }
    }
    static int on_frame(nghttp2_session*, const nghttp2_frame* frame, void* user) noexcept {
        try {
            auto& t = self(user);
            const auto id = frame->hd.stream_id;
            auto* stream = t.find(id);
            if (!stream) return 0;
            if (frame->hd.type == NGHTTP2_HEADERS) {
                if (t.server_ && frame->headers.cat == NGHTTP2_HCAT_REQUEST) {
                    if (stream->method != "POST" || stream->path != t.path_ || !grpc_content(stream->content)) {
                        t.fail(id, *stream, 12);
                    } else {
                        stream->request_valid = true;
                        t.submit_response(id, *stream);
                    }
                } else if (!t.server_ && frame->headers.cat == NGHTTP2_HCAT_RESPONSE) {
                    stream->response_headers = stream->http_status == "200" && grpc_content(stream->content);
                    if (!stream->response_headers) t.fail(id, *stream, 13);
                }
            }
            if ((frame->hd.type == NGHTTP2_HEADERS || frame->hd.type == NGHTTP2_DATA) &&
                (frame->hd.flags & NGHTTP2_FLAG_END_STREAM)) {
                if (!stream->incoming_frames.empty() || !stream->vless_ready ||
                    (!t.server_ && stream->grpc_status != "0")) {
                    t.fail(id, *stream, 13);
                } else {
                    stream->remote_eof = true;
                    t.shutdown_peer(*stream);
                }
            }
            return 0;
        } catch (...) { return NGHTTP2_ERR_CALLBACK_FAILURE; }
    }
    static int on_data(nghttp2_session*, uint8_t, int32_t id, const uint8_t* data, size_t length, void* user) noexcept {
        try {
            auto& t = self(user);
            check(nghttp2_session_consume_connection(t.s(), length));
            auto* stream = t.find(id);
            if (!stream) return 0;
            stream->credit += length;
            try { t.handle_data(id, *stream, data, length); }
            catch (const std::exception&) { t.fail(id, *stream, 3); }
            t.credit(id, *stream);
            return 0;
        } catch (...) { return NGHTTP2_ERR_CALLBACK_FAILURE; }
    }
    static int on_close(nghttp2_session*, int32_t id, uint32_t error, void* user) noexcept {
        auto* stream = self(user).find(id);
        if (stream) {
            stream->h2_closed = true;
            if (error != NGHTTP2_NO_ERROR) {
                stream->failed = true;
                stream->peer = Socket();
                stream->to_peer.clear();
            }
        }
        return 0;
    }
    static ssize_t read_source(nghttp2_session* session, int32_t id, uint8_t* data, size_t length,
                               uint32_t* flags, nghttp2_data_source*, void* user) noexcept {
        try {
            auto& t = self(user);
            auto* stream = t.find(id);
            if (!stream) return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
            if (stream->outgoing_frames.empty() && !stream->peer_eof) return NGHTTP2_ERR_DEFERRED;
            const size_t count = std::min(length, stream->outgoing_frames.size());
            if (count) {
                std::memcpy(data, stream->outgoing_frames.data(), count);
                stream->outgoing_frames.consume(count);
            }
            if (stream->outgoing_frames.empty() && stream->peer_eof) {
                *flags |= NGHTTP2_DATA_FLAG_EOF;
                stream->provider_done = true;
                if (t.server_) {
                    *flags |= NGHTTP2_DATA_FLAG_NO_END_STREAM;
                    const std::string status = std::to_string(stream->status);
                    const nghttp2_nv trailers[] = {header("grpc-status", status)};
                    check(nghttp2_submit_trailer(session, id, trailers, std::size(trailers)));
                }
            }
            return static_cast<ssize_t>(count);
        } catch (...) { return NGHTTP2_ERR_CALLBACK_FAILURE; }
    }
    void peer_io(int32_t id, Stream& stream, short events) {
        if (events & (POLLERR | POLLNVAL)) { fail(id, stream, 14); return; }
        if ((events & (POLLOUT | POLLHUP)) && !stream.to_peer.empty() && stream.vless_ready) {
            auto size = write(stream.peer.get(), stream.to_peer.data(), stream.to_peer.size());
            if (size > 0) stream.to_peer.consume(size);
            else if (size < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                fail(id, stream, 14); return;
            }
            credit(id, stream);
            shutdown_peer(stream);
        }
        if (!stream.h2_closed && !stream.peer_eof && stream.outgoing_frames.size() < high_water && (events & (POLLIN | POLLHUP))) {
            uint8_t data[chunk_size];
            auto size = read(stream.peer.get(), data, sizeof(data));
            if (size > 0) queue(id, stream, data, size);
            else if (size == 0) { stream.peer_eof = true; resume(id); }
            else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) fail(id, stream, 14);
        }
    }
    void cleanup() {
        for (auto it = streams_.begin(); it != streams_.end();) {
            auto& stream = *it->second;
            shutdown_peer(stream);
            if (stream.h2_closed && (stream.to_peer.empty() || !stream.peer || stream.failed))
                it = streams_.erase(it);
            else ++it;
        }
    }
    void prepare_wire() {
        if (!wire_.empty()) return;
        const uint8_t* data = nullptr;
        const auto size = nghttp2_session_mem_send(s(), &data);
        if (size < 0) check(static_cast<int>(size));
        if (size) wire_.append(data, size);
    }
    void write_tls() {
        ERR_clear_error();
        const int size = SSL_write(tls_, wire_.data(), static_cast<int>(wire_.size()));
        if (size > 0) { wire_.consume(size); write_wants_read_ = false; return; }
        const int error = SSL_get_error(tls_, size);
        write_wants_read_ = error == SSL_ERROR_WANT_READ;
        if (!write_wants_read_ && error != SSL_ERROR_WANT_WRITE) throw std::runtime_error("TLS write failed");
    }
    bool read_tls() {
        ERR_clear_error();
        const int size = SSL_read(tls_, tls_input_.data(), tls_input_.size());
        if (size > 0) {
            read_wants_write_ = false;
            const auto consumed = nghttp2_session_mem_recv(s(), tls_input_.data(), size);
            if (consumed < 0) check(static_cast<int>(consumed));
            if (consumed != size) throw std::runtime_error("incomplete HTTP/2 consumption");
            return true;
        }
        const int error = SSL_get_error(tls_, size);
        read_wants_write_ = error == SSL_ERROR_WANT_WRITE;
        if (error == SSL_ERROR_ZERO_RETURN || (error == SSL_ERROR_SYSCALL && size == 0)) return false;
        if (error != SSL_ERROR_WANT_READ && error != SSL_ERROR_WANT_WRITE) throw std::runtime_error("TLS read failed");
        return true;
    }
};
} // namespace

void run_server_tunnel(SSL* tls, int fd, const Uuid& uuid, const std::string& path,
                       Connector connector) {
    Tunnel tunnel(tls, fd, uuid, path, true, std::move(connector));
    tunnel.run();
}
void run_client_tunnel(SSL* tls, int fd, const Uuid& uuid, const std::string& path,
                       const std::string& authority, Socket local, const Destination& target) {
    Tunnel tunnel(tls, fd, uuid, path, false);
    tunnel.start_client(authority, std::move(local), target);
    tunnel.run();
}
} // namespace vless
