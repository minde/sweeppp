// SPDX-FileCopyrightText: 2026 Sweep++ contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// What the remote tests share: a node on loopback, a client-side frame
// collector, and the three things that break a field link on purpose -- a
// peer that sends whatever it likes, a proxy that cuts, stalls and throttles
// the link, and a radio that stops delivering.

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <memory>
#include <mutex>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <optional>
#include <poll.h>
#include <span>
#include <string>
#include <string_view>
#include <sweeppp/core/Clock.hpp>
#include <sweeppp/pipeline/FrameBus.hpp>
#include <sweeppp/profile/Profile.hpp>
#include <sweeppp/remote/RemoteDevice.hpp>
#include <sweeppp/remote/RemoteProtocol.hpp>
#include <sweeppp/remote/RemoteServer.hpp>
#include <sweeppp/sdr/ISdrDevice.hpp>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace sweeppp::testing {

/// Writing to a socket the other end has closed must be an error, not a
/// signal that ends the test run. Linux asks for that per send; macOS has no
/// such flag, so there the signal is ignored for the whole process instead.
#if defined(MSG_NOSIGNAL)
inline constexpr int kNoSignal = MSG_NOSIGNAL;
#else
inline constexpr int kNoSignal = 0;
inline const bool kSigpipeIgnored = (std::signal(SIGPIPE, SIG_IGN), true);
#endif

/// Two ports per process, so parallel test runs -- one process per test case
/// under ctest -j -- do not collide: the node's, and the proxy's beside it.
///
/// Below 32768 on purpose. Above it is where Linux takes the port for an
/// outgoing connection from, and a test that makes thousands of those leaves
/// them lingering: every so often one sat on the port the next test's node
/// wanted, and that test failed at once with nothing wrong.
[[nodiscard]] inline std::uint16_t testPort() {
    return static_cast<std::uint16_t>(12000 + (::getpid() % 10000) * 2);
}
[[nodiscard]] inline std::uint16_t proxyPort() {
    return static_cast<std::uint16_t>(testPort() + 1);
}

/// How long the soak tests run, in seconds. They are short by default so the
/// suite stays quick; `make soak` sets SWEEPPP_SOAK_SECONDS for the long run.
[[nodiscard]] inline double soakSeconds(double quick) {
    if (const char* text = std::getenv("SWEEPPP_SOAK_SECONDS")) {
        const double asked = std::atof(text);
        if (asked > 0.0) {
            return asked;
        }
    }
    return quick;
}

/// Tests that take the better part of a minute each (they wait out real
/// timeouts) run only when asked for: SWEEPPP_SLOW_TESTS=1, as `make soak` sets.
[[nodiscard]] inline bool slowTestsEnabled() {
    const char* text = std::getenv("SWEEPPP_SLOW_TESTS");
    return text != nullptr && text[0] != '\0' && text[0] != '0';
}

template <typename Condition>
[[nodiscard]] bool waitUntil(std::chrono::milliseconds timeout, const Condition& condition) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (condition()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return condition();
}

/// Collects frames from a bus for the end-to-end tests.
class Collector final : public IFrameConsumer {
public:
    void onFrame(const SpectrumFramePtr& frame) noexcept override {
        const std::lock_guard lock(m_mutex);
        m_frames.push_back(frame);
        // A soak runs for hours; what the tests ask about is always recent.
        if (m_frames.size() > 4096) {
            m_frames.erase(m_frames.begin(), m_frames.begin() + 2048);
        }
        ++m_total;
    }
    [[nodiscard]] std::string_view consumerName() const noexcept override { return "collector"; }

    [[nodiscard]] SpectrumFramePtr waitForPass(std::chrono::milliseconds timeout,
                                               double startNearHz = 0.0) {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < deadline) {
            {
                const std::lock_guard lock(m_mutex);
                for (auto it = m_frames.rbegin(); it != m_frames.rend(); ++it) {
                    if ((*it)->passComplete &&
                        (startNearHz == 0.0 || std::abs((*it)->startHz - startNearHz) < 5e6)) {
                        return *it;
                    }
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        return nullptr;
    }

    /// Frames ever received, including those no longer kept.
    [[nodiscard]] std::size_t count() {
        const std::lock_guard lock(m_mutex);
        return m_total;
    }

    [[nodiscard]] SpectrumFramePtr latest() {
        const std::lock_guard lock(m_mutex);
        return m_frames.empty() ? nullptr : m_frames.back();
    }

    void clear() {
        const std::lock_guard lock(m_mutex);
        m_frames.clear();
    }

    /// Waits for a frame that arrives after this call.
    [[nodiscard]] bool waitForNewFrame(std::chrono::milliseconds timeout) {
        const std::size_t before = count();
        return waitUntil(timeout, [&] { return count() > before; });
    }

private:
    std::mutex m_mutex;
    std::vector<SpectrumFramePtr> m_frames;
    std::size_t m_total = 0;
};

/// A server on loopback running the synthetic radio, served from a thread.
class TestNode {
public:
    /// The node every test starts from: the synthetic radio sweeping
    /// 88-108 MHz, token "s3cret".
    [[nodiscard]] static remote::ServerOptions defaults(std::uint16_t port) {
        remote::ServerOptions options;
        options.port = port;
        options.token = "s3cret";
        options.deviceSpecifier = "synthetic";
        options.fftBackend = "reference";
        options.autostart = true;
        Profile run;
        run.sweeping = true;
        run.sweepPlan.segments = {SweepSegment{.startHz = 88e6, .stopHz = 108e6}};
        // A low rate on purpose. The suite's reference DFT is O(n^2), and at
        // 20 MS/s a sanitizer build keeps up with so little of the stream
        // that no pass ever carries a measured level; at 2 MS/s the transform
        // is a hundredth of the work and every build measures the whole pass.
        run.sweepPlan.sampleRate = 2e6;
        run.sweepPlan.rbwHz = 50e3;
        options.initialRun = run;
        return options;
    }

    explicit TestNode(std::uint16_t port, std::string watchToken = {}, std::size_t maxViewers = 8)
        : TestNode([&] {
              remote::ServerOptions options = defaults(port);
              options.watchToken = std::move(watchToken);
              options.maxViewers = maxViewers;
              return options;
          }()) {}

    explicit TestNode(remote::ServerOptions options) {
        m_server = std::make_unique<remote::Server>(std::move(options));
        m_opened = m_server->open();
        if (m_opened) {
            m_thread = std::thread([this] {
                m_server->run(m_stop);
                m_returned.store(true);
            });
        }
    }
    ~TestNode() {
        m_stop.store(true);
        if (m_thread.joinable()) {
            m_thread.join();
        }
    }
    TestNode(const TestNode&) = delete;
    TestNode& operator=(const TestNode&) = delete;

    [[nodiscard]] const Status& opened() const noexcept { return m_opened; }
    [[nodiscard]] remote::Server& server() noexcept { return *m_server; }
    /// `run()` came back by itself -- the watchdog gave up.
    [[nodiscard]] bool returned() const noexcept { return m_returned.load(); }

private:
    std::unique_ptr<remote::Server> m_server;
    Status m_opened;
    std::atomic<bool> m_stop{false};
    std::atomic<bool> m_returned{false};
    std::thread m_thread;
};

/// Whether the node dropped this client since the last look.
[[nodiscard]] inline bool lostItsLink(remote::RemoteDevice& device) {
    bool lost = false;
    for (const auto& [level, message] : device.takeNotices()) {
        lost = lost || message.contains("lost");
    }
    return lost;
}

// ---- a peer that is not a Sweep++ client ------------------------------------

/// A bare TCP socket to the node, for sending it what no client would.
class RawPeer {
public:
    explicit RawPeer(std::uint16_t port) {
        m_fd = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(port);
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (m_fd >= 0 &&
            ::connect(m_fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
            ::close(m_fd);
            m_fd = -1;
        }
    }
    ~RawPeer() { close(); }
    RawPeer(const RawPeer&) = delete;
    RawPeer& operator=(const RawPeer&) = delete;

    [[nodiscard]] bool open() const noexcept { return m_fd >= 0; }

    /// False once the node has closed the connection.
    bool sendBytes(std::span<const std::uint8_t> bytes) {
        std::size_t sent = 0;
        while (m_fd >= 0 && sent < bytes.size()) {
            const ssize_t wrote = ::send(m_fd, bytes.data() + sent, bytes.size() - sent, kNoSignal);
            if (wrote <= 0) {
                if (wrote < 0 && errno == EINTR) {
                    continue;
                }
                return false;
            }
            sent += static_cast<std::size_t>(wrote);
        }
        return m_fd >= 0;
    }

    /// One protocol envelope around `payload`, with whatever length it claims.
    bool sendMessage(std::uint16_t type, std::string_view payload,
                     std::optional<std::uint32_t> claimedLength = std::nullopt) {
        const std::uint32_t length =
            claimedLength.value_or(static_cast<std::uint32_t>(payload.size()));
        std::vector<std::uint8_t> bytes(8 + payload.size());
        for (int i = 0; i < 4; ++i) {
            bytes[static_cast<std::size_t>(i)] =
                static_cast<std::uint8_t>((length >> (8 * i)) & 0xFFU);
        }
        bytes[4] = static_cast<std::uint8_t>(type & 0xFFU);
        bytes[5] = static_cast<std::uint8_t>(type >> 8U);
        std::copy(payload.begin(), payload.end(), bytes.begin() + 8);
        return sendBytes(bytes);
    }

    bool hello(std::string_view token = "s3cret", std::string_view role = "control") {
        return sendMessage(1, std::format("protocol = 3\ntoken = \"{}\"\nclient = \"raw peer\"\n"
                                          "role = \"{}\"\n",
                                          token, role));
    }

    /// Reads and throws away whatever arrives for `duration`; true if the node
    /// closed the connection in that time.
    bool drain(std::chrono::milliseconds duration) {
        const auto deadline = std::chrono::steady_clock::now() + duration;
        std::uint8_t buffer[4096];
        while (m_fd >= 0 && std::chrono::steady_clock::now() < deadline) {
            pollfd waiter{.fd = m_fd, .events = POLLIN, .revents = 0};
            if (::poll(&waiter, 1, 20) <= 0) {
                continue;
            }
            const ssize_t got = ::recv(m_fd, buffer, sizeof(buffer), 0);
            if (got == 0 || (got < 0 && errno != EINTR && errno != EAGAIN)) {
                return true;
            }
            if (got > 0) {
                m_received += static_cast<std::size_t>(got);
            }
        }
        return false;
    }

    [[nodiscard]] std::size_t received() const noexcept { return m_received; }

    /// Closes with a reset rather than a goodbye, as a link that dies does.
    void reset() {
        if (m_fd >= 0) {
            const linger hard{.l_onoff = 1, .l_linger = 0};
            ::setsockopt(m_fd, SOL_SOCKET, SO_LINGER, &hard, sizeof(hard));
        }
        close();
    }

    void close() {
        if (m_fd >= 0) {
            ::close(m_fd);
            m_fd = -1;
        }
    }

private:
    int m_fd = -1;
    std::size_t m_received = 0;
};

// ---- a link that misbehaves -------------------------------------------------

/// A TCP proxy between a client and the node that can be told to behave like a
/// field link: cut every connection, refuse new ones, pass nothing while
/// keeping the sockets open (the modem that has lost its bearer), or carry
/// only so many bytes a second towards the client.
class ChaosProxy {
public:
    ChaosProxy(std::uint16_t listenPort, std::uint16_t nodePort) : m_nodePort(nodePort) {
        m_listener = ::socket(AF_INET, SOCK_STREAM, 0);
        const int yes = 1;
        ::setsockopt(m_listener, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(listenPort);
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        m_ok =
            m_listener >= 0 &&
            ::bind(m_listener, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0 &&
            ::listen(m_listener, 16) == 0;
        if (m_ok) {
            m_thread = std::thread([this] { loop(); });
        }
    }
    ~ChaosProxy() {
        m_stop.store(true);
        if (m_thread.joinable()) {
            m_thread.join();
        }
        if (m_listener >= 0) {
            ::close(m_listener);
        }
    }
    ChaosProxy(const ChaosProxy&) = delete;
    ChaosProxy& operator=(const ChaosProxy&) = delete;

    [[nodiscard]] bool ok() const noexcept { return m_ok; }

    /// Drops every connection now, as a reset. New ones are still accepted.
    void cut() { m_cuts.fetch_add(1); }
    /// While set, a connection is accepted and dropped at once: the node's
    /// address answers and the node does not.
    void setDown(bool down) { m_down.store(down); }
    /// While set, nothing is forwarded either way and nothing is closed.
    void setStalled(bool stalled) { m_stalled.store(stalled); }
    /// Bytes a second towards the client; 0 is unlimited.
    void setDownlinkBytesPerSecond(double rate) { m_rate.store(rate); }

    [[nodiscard]] std::uint64_t bytesToClient() const noexcept { return m_toClient.load(); }
    [[nodiscard]] std::uint64_t connectionsAccepted() const noexcept { return m_accepted.load(); }

private:
    struct Pair {
        int client = -1;
        int node = -1;
    };

    static void hardClose(int fd) {
        const linger hard{.l_onoff = 1, .l_linger = 0};
        ::setsockopt(fd, SOL_SOCKET, SO_LINGER, &hard, sizeof(hard));
        ::close(fd);
    }

    [[nodiscard]] int dialNode() const {
        const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(m_nodePort);
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (fd >= 0 &&
            ::connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
            ::close(fd);
            return -1;
        }
        return fd;
    }

    /// Moves up to `limit` bytes from one socket to the other; false when
    /// either end is gone.
    static bool forward(int from, int to, std::size_t limit, std::uint64_t& moved) {
        std::uint8_t buffer[16384];
        const ssize_t got = ::recv(from, buffer, std::min(limit, sizeof(buffer)), MSG_DONTWAIT);
        if (got == 0) {
            return false;
        }
        if (got < 0) {
            return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
        }
        std::size_t sent = 0;
        while (sent < static_cast<std::size_t>(got)) {
            const ssize_t wrote =
                ::send(to, buffer + sent, static_cast<std::size_t>(got) - sent, kNoSignal);
            if (wrote <= 0) {
                if (wrote < 0 && errno == EINTR) {
                    continue;
                }
                return false;
            }
            sent += static_cast<std::size_t>(wrote);
        }
        moved += static_cast<std::uint64_t>(got);
        return true;
    }

    void loop() {
        std::vector<Pair> pairs;
        std::uint64_t cutsSeen = 0;
        double tokens = 0.0;
        auto lastRefill = std::chrono::steady_clock::now();

        const auto closeAll = [&] {
            for (const Pair& pair : pairs) {
                hardClose(pair.client);
                hardClose(pair.node);
            }
            pairs.clear();
        };

        while (!m_stop.load()) {
            if (const std::uint64_t cuts = m_cuts.load(); cuts != cutsSeen) {
                cutsSeen = cuts;
                closeAll();
            }

            const double rate = m_rate.load();
            const auto now = std::chrono::steady_clock::now();
            const double elapsed = std::chrono::duration<double>(now - lastRefill).count();
            lastRefill = now;
            // A quarter of a second of burst: a real slow link has a queue too.
            tokens = rate > 0.0 ? std::min(tokens + rate * elapsed, rate * 0.25) : 0.0;

            const bool stalled = m_stalled.load();
            const bool downlinkOpen = !stalled && (rate <= 0.0 || tokens >= 1.0);

            std::vector<pollfd> waiters;
            waiters.push_back({.fd = m_listener, .events = POLLIN, .revents = 0});
            for (const Pair& pair : pairs) {
                waiters.push_back(
                    {.fd = pair.client, .events = short(stalled ? 0 : POLLIN), .revents = 0});
                waiters.push_back(
                    {.fd = pair.node, .events = short(downlinkOpen ? POLLIN : 0), .revents = 0});
            }
            if (::poll(waiters.data(), waiters.size(), 10) < 0) {
                continue;
            }

            std::vector<Pair> alive;
            for (std::size_t i = 0; i < pairs.size(); ++i) {
                const Pair pair = pairs[i];
                const short fromClient = waiters[1 + i * 2].revents;
                const short fromNode = waiters[2 + i * 2].revents;
                bool keep = true;
                std::uint64_t moved = 0;
                if (!stalled && (fromClient & (POLLIN | POLLHUP | POLLERR)) != 0) {
                    keep = forward(pair.client, pair.node, 16384, moved);
                }
                if (keep && downlinkOpen && (fromNode & (POLLIN | POLLHUP | POLLERR)) != 0) {
                    const std::size_t limit =
                        rate > 0.0 ? static_cast<std::size_t>(std::max(tokens, 1.0)) : 16384;
                    std::uint64_t down = 0;
                    keep = forward(pair.node, pair.client, limit, down);
                    tokens -= static_cast<double>(down);
                    m_toClient.fetch_add(down);
                }
                if (keep) {
                    alive.push_back(pair);
                } else {
                    hardClose(pair.client);
                    hardClose(pair.node);
                }
            }
            pairs = std::move(alive);

            if ((waiters[0].revents & POLLIN) != 0) {
                const int client = ::accept(m_listener, nullptr, nullptr);
                if (client >= 0) {
                    m_accepted.fetch_add(1);
                    const int node = m_down.load() ? -1 : dialNode();
                    if (node < 0) {
                        hardClose(client);
                    } else {
                        const int yes = 1;
                        ::setsockopt(client, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));
                        ::setsockopt(node, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));
                        pairs.push_back({.client = client, .node = node});
                    }
                }
            }
        }
        closeAll();
    }

    std::uint16_t m_nodePort;
    int m_listener = -1;
    bool m_ok = false;
    std::atomic<bool> m_stop{false};
    std::atomic<std::uint64_t> m_cuts{0};
    std::atomic<bool> m_down{false};
    std::atomic<bool> m_stalled{false};
    std::atomic<double> m_rate{0.0};
    std::atomic<std::uint64_t> m_toClient{0};
    std::atomic<std::uint64_t> m_accepted{0};
    std::thread m_thread;
};

// ---- a radio that misbehaves ------------------------------------------------

/// What the "flaky" radio is told to do, from the test.
struct FlakyRadioControl {
    /// While set, the radio streams nothing: started, tuned, and silent -- a
    /// USB stream wedged in firmware.
    std::atomic<bool> stalled{false};
    /// Reopening the radio clears `stalled`, as a fresh open clears a wedged
    /// stream. Off, the stall outlasts every reopen.
    std::atomic<bool> reopenCures{true};
    /// While set, the radio cannot be opened at all: gone from the bus.
    std::atomic<bool> absent{false};
    std::atomic<int> opens{0};
};

[[nodiscard]] inline FlakyRadioControl& flakyRadio() {
    static FlakyRadioControl control;
    return control;
}

/// The synthetic radio behind a switch that silences it. Driver "flaky".
class FlakyDevice final : public ISdrDevice {
public:
    explicit FlakyDevice(std::unique_ptr<ISdrDevice> inner) : m_inner(std::move(inner)) {
        m_info = m_inner->info();
        m_info.driver = "flaky";
    }

    [[nodiscard]] const SdrDeviceInfo& info() const noexcept override { return m_info; }
    [[nodiscard]] std::span<const SdrParameter> parameters() const noexcept override {
        return m_inner->parameters();
    }
    [[nodiscard]] Result<SdrValue> getParameter(std::string_view key) const override {
        return m_inner->getParameter(key);
    }
    [[nodiscard]] Status setParameter(std::string_view key, const SdrValue& value) override {
        return m_inner->setParameter(key, value);
    }
    [[nodiscard]] SampleFormat nativeFormat() const noexcept override {
        return m_inner->nativeFormat();
    }
    [[nodiscard]] std::vector<double> supportedSampleRates() const override {
        return m_inner->supportedSampleRates();
    }
    [[nodiscard]] Status start(BlockPool& pool, const StreamConfig& config,
                               IqCallback callback) override {
        return m_inner->start(pool, config, [callback = std::move(callback)](IqBlock&& block) {
            if (flakyRadio().stalled.load()) {
                return; // the block goes back to the pool; nothing is delivered
            }
            callback(std::move(block));
        });
    }
    void stop() override { m_inner->stop(); }
    [[nodiscard]] bool streaming() const noexcept override { return m_inner->streaming(); }
    [[nodiscard]] Status retune(double centerHz) override { return m_inner->retune(centerHz); }
    [[nodiscard]] double retuneSettleSeconds() const noexcept override {
        return m_inner->retuneSettleSeconds();
    }
    [[nodiscard]] double deliveryGranularitySeconds(double sampleRate) const noexcept override {
        return m_inner->deliveryGranularitySeconds(sampleRate);
    }
    [[nodiscard]] std::vector<HealthReading> healthReadings() const override {
        return m_inner->healthReadings();
    }
    void attachTelemetry(StreamCounters* counters) noexcept override {
        m_inner->attachTelemetry(counters);
    }

private:
    std::unique_ptr<ISdrDevice> m_inner;
    SdrDeviceInfo m_info;
};

class FlakyFactory final : public ISdrDeviceFactory {
public:
    [[nodiscard]] std::string_view driver() const noexcept override { return "flaky"; }
    [[nodiscard]] std::string displayName() const override { return "Flaky test radio"; }
    [[nodiscard]] std::vector<SdrDeviceInfo> enumerate() const override {
        std::vector<SdrDeviceInfo> found = SdrDeviceManager::instance().enumerateAll();
        std::erase_if(found, [](const SdrDeviceInfo& info) { return info.driver != "synthetic"; });
        for (SdrDeviceInfo& info : found) {
            info.driver = "flaky";
        }
        return found;
    }
    [[nodiscard]] Result<std::unique_ptr<ISdrDevice>> open(std::string_view id) override {
        (void)id;
        FlakyRadioControl& control = flakyRadio();
        if (control.absent.load()) {
            return fail(ErrorCode::Unavailable, "the flaky radio is not on the bus");
        }
        auto inner = SdrDeviceManager::instance().openSpecifier("synthetic");
        if (!inner) {
            return std::unexpected(inner.error());
        }
        control.opens.fetch_add(1);
        if (control.reopenCures.load()) {
            control.stalled.store(false);
        }
        return std::make_unique<FlakyDevice>(std::move(*inner));
    }
};

/// Registers the flaky radio and returns its controls, reset.
inline FlakyRadioControl& registerFlakyRadio() {
    SdrDeviceManager::instance().registerFactory(std::make_unique<FlakyFactory>());
    FlakyRadioControl& control = flakyRadio();
    control.stalled.store(false);
    control.reopenCures.store(true);
    control.absent.store(false);
    control.opens.store(0);
    return control;
}

// ---- what the process is holding ---------------------------------------------

/// Open file descriptors of this process; 0 where that cannot be counted.
[[nodiscard]] inline std::size_t openDescriptors() {
    std::error_code ec;
    std::size_t count = 0;
    for (std::filesystem::directory_iterator it("/proc/self/fd", ec), end; !ec && it != end;
         it.increment(ec)) {
        ++count;
    }
    return count;
}

/// Threads of this process; 0 where that cannot be counted.
[[nodiscard]] inline std::size_t liveThreads() {
    std::error_code ec;
    std::size_t count = 0;
    for (std::filesystem::directory_iterator it("/proc/self/task", ec), end; !ec && it != end;
         it.increment(ec)) {
        ++count;
    }
    return count;
}

} // namespace sweeppp::testing
