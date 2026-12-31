#include "air/air.h"
#include "host/net.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {
struct End {
    std::mutex m;
    std::condition_variable cv;
    std::deque<std::vector<uint8_t>> q;
};
End g_end[2];
std::atomic<uint64_t> g_latestTime{0};
constexpr size_t kMost = 8192;

struct Udp {
    std::mutex mu;
    int fd = -1;
    sockaddr_in peer{};
    bool havePeer = false;
    bool isClient = false; // true = Station client connecting to a simulated access point over UDP
};
Udp g_udp;
} // namespace

extern "C" int air_listen_udp(const char* address, int port) {
    std::lock_guard<std::mutex> lk(g_udp.mu);
    if (g_udp.fd >= 0) return 1;
    host::net::Init();
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(uint16_t(port));
    const int fd = host::net::OpenSocket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0 || ::inet_pton(AF_INET, address, &a.sin_addr) != 1 ||
        ::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) < 0) {
        std::fprintf(stderr, "[AIR] cannot listen on UDP %s:%d\n", address, port);
        if (fd >= 0) host::net::CloseSocket(fd);
        return 0;
    }
    host::net::SetNonBlocking(fd);
    g_udp.fd = fd;
    g_udp.isClient = false;
    g_udp.havePeer = false;
    return 1;
}

extern "C" int air_connect_udp(const char* address, int port) {
    air_disconnect_udp();
    std::lock_guard<std::mutex> lk(g_udp.mu);
    host::net::Init();
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(uint16_t(port));
    if (::inet_pton(AF_INET, address, &a.sin_addr) != 1) {
        std::fprintf(stderr, "[AIR] invalid UDP address %s\n", address);
        return 0;
    }
    const int fd = host::net::OpenSocket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return 0;
    host::net::SetNonBlocking(fd);
    g_udp.fd = fd;
    g_udp.peer = a;
    g_udp.havePeer = true;
    g_udp.isClient = true;
    std::printf("[AIR] UDP station connected to access point at %s:%d\n", address, port);
    return 1;
}

extern "C" void air_disconnect_udp(void) {
    std::lock_guard<std::mutex> lk(g_udp.mu);
    if (g_udp.fd >= 0) {
        host::net::CloseSocket(g_udp.fd);
        g_udp.fd = -1;
    }
    g_udp.havePeer = false;
    g_udp.isClient = false;
}

extern "C" int air_external(void) {
    std::lock_guard<std::mutex> lk(g_udp.mu);
    return g_udp.fd >= 0 && !g_udp.isClient;
}

extern "C" int air_udp_client(void) {
    std::lock_guard<std::mutex> lk(g_udp.mu);
    return g_udp.fd >= 0 && g_udp.isClient;
}

extern "C" void air_put(int to, const uint8_t* msg, int len) {
    if (len <= 0) return;
    {
        std::lock_guard<std::mutex> lk(g_udp.mu);
        if (g_udp.fd >= 0) {
            if (!g_udp.isClient) {
                if (to == AIR_STATION && g_udp.havePeer) {
                    host::net::SendTo(g_udp.fd, msg, size_t(len),
                                      reinterpret_cast<const sockaddr*>(&g_udp.peer), sizeof g_udp.peer);
                }
                return;
            } else {
                if (to == AIR_ACCESS_POINT && g_udp.havePeer) {
                    host::net::SendTo(g_udp.fd, msg, size_t(len),
                                      reinterpret_cast<const sockaddr*>(&g_udp.peer), sizeof g_udp.peer);
                }
                return;
            }
        }
    }
    if (to == AIR_STATION && len >= 9 && msg[0] == 'T') {
        uint64_t t = 0;
        for (int i = 0; i < 8; i++) t |= uint64_t(msg[1 + i]) << (8 * i);
        g_latestTime.store(t, std::memory_order_release);
    }
    End& e = g_end[to & 1];
    {
        std::lock_guard<std::mutex> lk(e.m);
        if (e.q.size() >= kMost) return;
        e.q.emplace_back(msg, msg + len);
    }
    e.cv.notify_one();
}

extern "C" int air_get(int at, uint8_t* buf, int max) {
    {
        std::lock_guard<std::mutex> lk(g_udp.mu);
        if (g_udp.fd >= 0) {
            if (!g_udp.isClient) {
                if (at != AIR_ACCESS_POINT) return 0;
                sockaddr_in from{}; socklen_t fl = sizeof from;
                const long n = host::net::RecvFrom(g_udp.fd, buf, size_t(max),
                                                   reinterpret_cast<sockaddr*>(&from), &fl);
                if (n <= 0) return 0;
                g_udp.peer = from; g_udp.havePeer = true;
                return int(n);
            } else {
                if (at != AIR_STATION) return 0;
                sockaddr_in from{}; socklen_t fl = sizeof from;
                const long n = host::net::RecvFrom(g_udp.fd, buf, size_t(max),
                                                   reinterpret_cast<sockaddr*>(&from), &fl);
                if (n <= 0) return 0;
                if (n >= 9 && buf[0] == 'T') {
                    uint64_t t = 0;
                    for (int i = 0; i < 8; i++) t |= uint64_t(buf[1 + i]) << (8 * i);
                    g_latestTime.store(t, std::memory_order_release);
                }
                return int(n);
            }
        }
    }
    End& e = g_end[at & 1];
    std::lock_guard<std::mutex> lk(e.m);
    if (e.q.empty()) return 0;
    const std::vector<uint8_t>& f = e.q.front();
    const int n = int(f.size()) < max ? int(f.size()) : max;
    std::memcpy(buf, f.data(), size_t(n));
    e.q.pop_front();
    return n;
}

extern "C" int air_wait(int at, int ms) {
    if (air_udp_client() && at == AIR_STATION) {
        std::this_thread::sleep_for(std::chrono::milliseconds(ms > 0 ? ms : 1));
        return 1;
    }
    End& e = g_end[at & 1];
    std::unique_lock<std::mutex> lk(e.m);
    return e.cv.wait_for(lk, std::chrono::milliseconds(ms), [&] { return !e.q.empty(); }) ? 1 : 0;
}

extern "C" void air_clear(int at) {
    End& e = g_end[at & 1];
    std::lock_guard<std::mutex> lk(e.m);
    e.q.clear();
}

extern "C" unsigned air_depth(int at) {
    End& e = g_end[at & 1];
    std::lock_guard<std::mutex> lk(e.m);
    return unsigned(e.q.size());
}

extern "C" uint64_t air_latest_time(void) {
    return g_latestTime.load(std::memory_order_acquire);
}
