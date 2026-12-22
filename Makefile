CXX ?= g++
CXXFLAGS ?= -O2 -g
CXXFLAGS += -std=c++17 -Wall -Wextra -Wpedantic -pthread
NGHTTP2_CFLAGS ?= $(shell pkg-config --cflags libnghttp2 2>/dev/null)
NGHTTP2_LIBS ?= $(shell pkg-config --libs libnghttp2 2>/dev/null || echo -lnghttp2)
ifeq ($(shell pkg-config --exists libnghttp2 2>/dev/null && echo yes),)
ifneq ($(wildcard $(CONDA_PREFIX)/include/nghttp2/nghttp2.h),)
NGHTTP2_CFLAGS = -I$(CONDA_PREFIX)/include
NGHTTP2_LIBS = -L$(CONDA_PREFIX)/lib -Wl,-rpath,$(CONDA_PREFIX)/lib -lnghttp2
endif
endif
CPPFLAGS += $(NGHTTP2_CFLAGS)
LDLIBS += $(NGHTTP2_LIBS) -lssl -lcrypto -pthread
SOURCES = src/config.cpp src/main.cpp src/net.cpp src/protocol.cpp src/tunnel.cpp
HEADERS = $(wildcard src/*.hpp)
.PHONY: all clean test
all: vless
vless: $(SOURCES) $(HEADERS)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(LDFLAGS) $(SOURCES) -o $@ $(LDLIBS)
protocol_test: tests/protocol_test.cpp src/protocol.cpp src/protocol.hpp
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(LDFLAGS) -Isrc tests/protocol_test.cpp src/protocol.cpp -o $@ -lcrypto
tunnel_test: tests/tunnel_test.cpp src/net.cpp src/protocol.cpp src/tunnel.cpp $(HEADERS)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(LDFLAGS) -Isrc tests/tunnel_test.cpp src/net.cpp src/protocol.cpp src/tunnel.cpp -o $@ $(LDLIBS)
test: vless protocol_test tunnel_test
	./protocol_test
	bash tests/config_test.sh ./vless
	bash tests/run_tunnel_test.sh ./tunnel_test
clean:
	rm -f vless protocol_test tunnel_test
