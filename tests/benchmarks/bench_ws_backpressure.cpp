// Fixed-rate output-path benchmark. Real nonblocking sockets and Connection
// objects, no network stack, database, server thread or acknowledgement barrier.
#include "serving/HttpServer.hpp"
#include "common/Logger.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/resource.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {
using namespace cortex::serving;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
constexpr int clients = 1000;
constexpr int rounds = 120;
constexpr auto period = 50ms;
constexpr size_t payload_size = 4096;
constexpr size_t frame_size = payload_size + 4;

// The driver calls on_writable directly once per tick on every active socket.
struct ManualPoller final : IOPoller {
    void add(int, IOEvent, IOCallback) override {}
    void modify(int, IOEvent) override {}
    void remove(int) override {}
    void run() override {}
    void stop() override {}
    void wakeup() override {}
};

struct Subscriber {
    int fd = -1;
    std::unique_ptr<Connection> writer;
    std::string partial;
    int received = 0;

    explicit Subscriber(ManualPoller& poller) {
        int pair[2];
        if (::socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0)
            throw std::runtime_error("socketpair failed, set ulimit -n 4096");
        fd = pair[1];
        writer = std::make_unique<Connection>(pair[0], poller);
        int bytes = 16384;
        if (::setsockopt(pair[0], SOL_SOCKET, SO_SNDBUF, &bytes, sizeof(bytes)) ||
            ::fcntl(pair[0], F_SETFL, O_NONBLOCK))
            throw std::runtime_error("socket setup failed");
        writer->upgrade_to_websocket("dGhlIHNhbXBsZSBub25jZQ==", "0022300001");
        writer->on_writable();
        char buf[512];
        auto n = ::recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
        if (n <= 0 || !std::string_view(buf, n).ends_with("\r\n\r\n"))
            throw std::runtime_error("upgrade failed");
    }

    ~Subscriber() { if (fd >= 0) ::close(fd); }

    void sample(const std::vector<Clock::time_point>& sent, std::vector<double>& latency) {
        char buffer[16384];
        auto n = ::recv(fd, buffer, sizeof(buffer), MSG_DONTWAIT);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        if (n <= 0) throw std::runtime_error("healthy reader disconnected");
        auto now = Clock::now();
        partial.append(buffer, n);
        while (partial.size() >= frame_size) {
            if (partial.compare(0, 4, "\x81\x7e\x10\x00", 4) != 0 ||
                !std::string_view(partial).substr(4).starts_with(std::to_string(received) + ":"))
                throw std::runtime_error("unexpected frame or sequence");
            latency.push_back(std::chrono::duration<double, std::milli>(
                now - sent.at(received++)).count());
            partial.erase(0, frame_size);
        }
    }
};
} // namespace

int main(int argc, char** argv) try {
    if (argc != 2 || (std::string_view(argv[1]) != "0" &&
                      std::string_view(argv[1]) != "1" && std::string_view(argv[1]) != "10"))
        throw std::runtime_error("usage: cortex_ws_backpressure 0|1|10");
    cortex::get_logger("ws")->set_level(spdlog::level::warn);
    const int slow = clients * std::atoi(argv[1]) / 100;
    ManualPoller poller;
    std::vector<std::unique_ptr<Subscriber>> peers;
    for (int i = 0; i < clients; ++i)
        peers.push_back(std::make_unique<Subscriber>(poller));

    std::vector<Clock::time_point> sent;
    std::vector<double> latency;
    latency.reserve(rounds * clients);
    size_t peak_total = 0, peak_client = 0;
    int slow_closed = 0, healthy_closed = 0;
    auto start = Clock::now();
    for (int r = 0; r < rounds; ++r) {
        std::string payload = std::to_string(r) + ":";
        payload.resize(payload_size, 'x');
        std::this_thread::sleep_until(start + r * period);
        sent.push_back(Clock::now());
        size_t total = 0;
        for (int i = 0; i < clients; ++i) {
            auto& p = *peers[i];
            if (!p.writer) continue;
            p.writer->ws_send(payload);
            if (!p.writer->closed()) p.writer->on_writable();
            if (p.writer->closed()) {
                ++(i < slow ? slow_closed : healthy_closed);
                p.writer.reset();
                continue;
            }
            // Each flush drains the queue into this buffer, including on EAGAIN.
            auto pending = p.writer->write_buf_.size() - p.writer->write_buf_offset_;
            peak_client = std::max(peak_client, pending);
            total += pending;
        }
        peak_total = std::max(peak_total, total);
        for (int i = slow; i < clients; ++i)
            if (peers[i]->writer) peers[i]->sample(sent, latency);
    }
    // Only the terminal drain has a deadline. It cannot pace the producer.
    auto deadline = Clock::now() + 1s;
    while (Clock::now() < deadline) {
        bool complete = true;
        for (int i = slow; i < clients; ++i) {
            auto& p = *peers[i];
            if (!p.writer || p.received == rounds) continue;
            p.writer->on_writable();
            p.sample(sent, latency);
            complete = false;
        }
        if (complete) break;
        std::this_thread::sleep_for(1ms);
    }
    int timeouts = 0;
    for (int i = slow; i < clients; ++i)
        if (peers[i]->writer && peers[i]->received < rounds) ++timeouts;
    std::sort(latency.begin(), latency.end());
    double p99 = latency.empty() ? -1 : latency[(latency.size() * 99 - 1) / 100];
    double seconds = std::chrono::duration<double>(sent.back() - sent.front()).count();
    struct rusage usage{};
    ::getrusage(RUSAGE_SELF, &usage);
    long rss_kib = usage.ru_maxrss;
#ifdef __APPLE__
    rss_kib /= 1024;
#endif
    std::printf("clients=%d slow_pct=%s rounds=%d target_hz=20 actual_hz=%.3f "
                "healthy_samples=%zu healthy_p99_ms=%.3f peak_buffered_bytes=%zu "
                "peak_client_bytes=%zu peak_rss_kib=%ld slow_disconnects=%d "
                "healthy_disconnects=%d healthy_timeouts=%d\n",
                clients, argv[1], rounds, (rounds - 1) / seconds, latency.size(), p99,
                peak_total, peak_client, rss_kib, slow_closed, healthy_closed, timeouts);
    return healthy_closed || timeouts || latency.empty() ? 1 : 0;
} catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
