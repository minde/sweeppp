// SPDX-FileCopyrightText: 2026 Sweep++ contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sweeppp/remote/RemoteProtocol.hpp"

#include "sweeppp/core/Toml.hpp"
#include "sweeppp/fft/Window.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>
#include <sstream>
#include <sweeps/FileFormat.hpp>
#include <type_traits>

#if SWEEPPP_REMOTE_HAVE_ZLIB
#include <zlib.h>
#endif

#if !defined(_WIN32)
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace sweeppp::remote {

namespace {

/// uLong is std::size_t on some platforms and not on others, so a plain cast
/// is "useless" (-Wuseless-cast) on one and needed on the other; a template
/// only instantiates the branch that applies.
template <typename To, typename From>
[[maybe_unused]] constexpr To toZlibSize(From value) {
    if constexpr (std::is_same_v<To, From>) {
        return value;
    } else {
        return static_cast<To>(value);
    }
}

constexpr std::size_t kHeaderBytes = 8;

void putU32(std::byte* out, std::uint32_t value) {
    for (int i = 0; i < 4; ++i) {
        out[i] = static_cast<std::byte>((value >> (8 * i)) & 0xFFU);
    }
}

void putU16(std::byte* out, std::uint16_t value) {
    out[0] = static_cast<std::byte>(value & 0xFFU);
    out[1] = static_cast<std::byte>((value >> 8U) & 0xFFU);
}

std::uint32_t getU32(const std::byte* in) {
    std::uint32_t value = 0;
    for (int i = 0; i < 4; ++i) {
        value |= static_cast<std::uint32_t>(in[i]) << (8 * i);
    }
    return value;
}

std::uint16_t getU16(const std::byte* in) {
    return static_cast<std::uint16_t>(static_cast<std::uint16_t>(in[0]) |
                                      (static_cast<std::uint16_t>(in[1]) << 8U));
}

#if !defined(_WIN32)
std::string errnoText() {
    return std::strerror(errno);
}
#endif

} // namespace

// ---- messages ---------------------------------------------------------------

Message textMessage(MessageType type, std::string_view text) {
    Message message{.type = type, .payload = {}};
    message.payload.resize(text.size());
    // Not for nothing: an empty view may have a null data(), which memcpy
    // may not be given even for zero bytes.
    if (!text.empty()) {
        std::memcpy(message.payload.data(), text.data(), text.size());
    }
    return message;
}

Message tomlMessage(MessageType type, const ::toml::table& table) {
    std::ostringstream text;
    text << table;
    return textMessage(type, text.str());
}

Result<::toml::table> parseToml(const Message& message) {
    return toml_util::parse(message.text(), "remote message");
}

// ---- sockets ----------------------------------------------------------------

#if defined(_WIN32)

// The remote link is POSIX sockets only for now: the field node and the
// desktop this was written for are both Linux. Everything above the socket
// builds everywhere; on Windows connecting reports why it cannot.

Connection::~Connection() = default;

Result<std::unique_ptr<Connection>> Connection::connect(const std::string&, std::uint16_t,
                                                        std::chrono::milliseconds) {
    return fail(ErrorCode::Unavailable, "the remote link is not available on Windows yet");
}
Status Connection::send(const Message&) {
    return fail(ErrorCode::Unavailable, "not connected");
}
Result<std::optional<Message>> Connection::receive(std::chrono::milliseconds) {
    return fail(ErrorCode::Unavailable, "not connected");
}
void Connection::shutdown() noexcept {
}
void Connection::limitUnsentBytes(int) noexcept {
}
std::string Connection::peerName() const {
    return {};
}
Status Connection::readExact(std::byte*, std::size_t, std::chrono::steady_clock::time_point,
                             bool&) {
    return fail(ErrorCode::Unavailable, "not connected");
}
Listener::~Listener() = default;
Status Listener::listen(const std::string&, std::uint16_t) {
    return fail(ErrorCode::Unavailable, "the remote server is not available on Windows yet");
}
Result<std::unique_ptr<Connection>> Listener::accept(std::chrono::milliseconds) {
    return fail(ErrorCode::Unavailable, "not listening");
}

#else

Connection::~Connection() {
    if (m_fd >= 0) {
        ::close(m_fd);
    }
}

namespace {

void tuneSocket(int fd) {
    const int one = 1;
    // Frames are small and latency-sensitive; Nagle would hold a control reply
    // back waiting for more bytes that are not coming.
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    // A field link that silently dies -- a modem rebooting, a satellite
    // handover -- must be noticed by the kernel too, not only by our pings.
    ::setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
#ifdef TCP_KEEPIDLE
    const int idle = 15;
    const int interval = 5;
    const int count = 4;
    ::setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
    ::setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &interval, sizeof(interval));
    ::setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &count, sizeof(count));
#endif
    // A send that cannot make progress for this long is on a dead link. Without
    // it a full socket buffer to a peer that vanished blocks the sender for
    // as long as TCP takes to give up, which is many minutes.
    timeval sendTimeout{.tv_sec = 20, .tv_usec = 0};
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &sendTimeout, sizeof(sendTimeout));
#ifdef SO_NOSIGPIPE
    ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
}

#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif

} // namespace

Result<std::unique_ptr<Connection>> Connection::connect(const std::string& host, std::uint16_t port,
                                                        std::chrono::milliseconds timeout) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* found = nullptr;
    const std::string service = std::to_string(port);
    if (const int rc = ::getaddrinfo(host.c_str(), service.c_str(), &hints, &found); rc != 0) {
        return fail(ErrorCode::NotFound, "cannot resolve {}: {}", host, ::gai_strerror(rc));
    }

    std::string lastError = "no address";
    for (addrinfo* entry = found; entry != nullptr; entry = entry->ai_next) {
        const int fd = ::socket(entry->ai_family, entry->ai_socktype, entry->ai_protocol);
        if (fd < 0) {
            lastError = errnoText();
            continue;
        }

        // Non-blocking for the connect only, so an unreachable host costs the
        // timeout rather than the kernel's two minutes.
        const int flags = ::fcntl(fd, F_GETFL, 0);
        ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        int rc = ::connect(fd, entry->ai_addr, entry->ai_addrlen);
        if (rc != 0 && errno == EINPROGRESS) {
            pollfd waiter{.fd = fd, .events = POLLOUT, .revents = 0};
            rc = ::poll(&waiter, 1, static_cast<int>(timeout.count()));
            if (rc == 1) {
                int soError = 0;
                socklen_t length = sizeof(soError);
                ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &soError, &length);
                if (soError == 0) {
                    rc = 0;
                } else {
                    errno = soError;
                    rc = -1;
                }
            } else {
                if (rc == 0) {
                    errno = ETIMEDOUT;
                }
                rc = -1;
            }
        }
        if (rc != 0) {
            lastError = errnoText();
            ::close(fd);
            continue;
        }
        ::fcntl(fd, F_SETFL, flags);
        tuneSocket(fd);
        ::freeaddrinfo(found);
        return std::make_unique<Connection>(fd);
    }
    ::freeaddrinfo(found);
    return fail(ErrorCode::Unavailable, "cannot connect to {}:{}: {}", host, port, lastError);
}

Status Connection::send(const Message& message) {
    const std::lock_guard lock(m_sendMutex);
    if (m_fd < 0) {
        return fail(ErrorCode::Unavailable, "not connected");
    }
    if (message.payload.size() > kMaxMessageBytes) {
        return fail(ErrorCode::InvalidArgument, "message too large");
    }

    std::byte header[kHeaderBytes];
    putU32(header, static_cast<std::uint32_t>(message.payload.size()));
    putU16(header + 4, static_cast<std::uint16_t>(message.type));
    putU16(header + 6, 0);

    const auto writeAll = [this](const std::byte* data, std::size_t bytes) -> Status {
        while (bytes > 0) {
            const ssize_t written = ::send(m_fd, data, bytes, kSendFlags);
            if (written < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return fail(ErrorCode::IoError, "send failed: {}", errnoText());
            }
            data += written;
            bytes -= static_cast<std::size_t>(written);
            m_bytesSent += static_cast<std::uint64_t>(written);
        }
        return ok();
    };

    if (auto sent = writeAll(header, kHeaderBytes); !sent) {
        return sent;
    }
    return writeAll(message.payload.data(), message.payload.size());
}

Status Connection::readExact(std::byte* out, std::size_t bytes,
                             std::chrono::steady_clock::time_point deadline,
                             bool& timedOutBeforeAnyByte) {
    std::size_t got = 0;
    timedOutBeforeAnyByte = false;
    while (got < bytes) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            if (got == 0) {
                timedOutBeforeAnyByte = true;
                return fail(ErrorCode::TimedOut, "timed out");
            }
            // Half a message and then silence: the peer is gone or broken,
            // and the stream cannot be resynchronised.
            return fail(ErrorCode::TimedOut, "the peer stopped mid-message");
        }
        const auto remaining =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        pollfd waiter{.fd = m_fd, .events = POLLIN, .revents = 0};
        const int rc = ::poll(&waiter, 1, static_cast<int>(std::max<long long>(remaining, 1)));
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            return fail(ErrorCode::IoError, "poll failed: {}", errnoText());
        }
        if (rc == 0) {
            continue;
        }
        const ssize_t received = ::recv(m_fd, out + got, bytes - got, 0);
        if (received == 0) {
            return fail(ErrorCode::IoError, "the connection was closed");
        }
        if (received < 0) {
            if (errno == EINTR || errno == EAGAIN) {
                continue;
            }
            return fail(ErrorCode::IoError, "receive failed: {}", errnoText());
        }
        got += static_cast<std::size_t>(received);
        m_bytesReceived += static_cast<std::uint64_t>(received);
    }
    return ok();
}

Result<std::optional<Message>> Connection::receive(std::chrono::milliseconds timeout) {
    if (m_fd < 0) {
        return fail(ErrorCode::Unavailable, "not connected");
    }
    const auto deadline = std::chrono::steady_clock::now() + timeout;

    std::byte header[kHeaderBytes];
    bool idle = false;
    if (auto read = readExact(header, kHeaderBytes, deadline, idle); !read) {
        if (idle) {
            return std::optional<Message>{};
        }
        return std::unexpected(read.error());
    }

    const std::uint32_t length = getU32(header);
    if (length > kMaxMessageBytes) {
        return fail(ErrorCode::ProtocolError, "a {}-byte message is not this protocol", length);
    }

    Message message;
    message.type = static_cast<MessageType>(getU16(header + 4));
    message.payload.resize(length);
    if (length > 0) {
        // The body gets its own, generous deadline: the header promised it,
        // and a slow link may take a while to deliver a wide keyframe.
        const auto bodyDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        bool unused = false;
        if (auto read = readExact(message.payload.data(), length, bodyDeadline, unused); !read) {
            return std::unexpected(read.error());
        }
    }
    return std::optional<Message>{std::move(message)};
}

void Connection::shutdown() noexcept {
    if (m_fd >= 0) {
        ::shutdown(m_fd, SHUT_RDWR);
    }
}

void Connection::limitUnsentBytes(int bytes) noexcept {
#ifdef TCP_NOTSENT_LOWAT
    ::setsockopt(m_fd, IPPROTO_TCP, TCP_NOTSENT_LOWAT, &bytes, sizeof(bytes));
#endif
    // Also bounds the kernel buffer itself, for kernels without the option.
    const int buffer = std::max(bytes * 4, 64 * 1024);
    ::setsockopt(m_fd, SOL_SOCKET, SO_SNDBUF, &buffer, sizeof(buffer));
}

std::string Connection::peerName() const {
    sockaddr_storage address{};
    socklen_t length = sizeof(address);
    if (::getpeername(m_fd, reinterpret_cast<sockaddr*>(&address), &length) != 0) {
        return "unknown";
    }
    char host[NI_MAXHOST] = {};
    char service[NI_MAXSERV] = {};
    if (::getnameinfo(reinterpret_cast<sockaddr*>(&address), length, host, sizeof(host), service,
                      sizeof(service), NI_NUMERICHOST | NI_NUMERICSERV) != 0) {
        return "unknown";
    }
    return std::format("{}:{}", host, service);
}

Listener::~Listener() {
    if (m_fd >= 0) {
        ::close(m_fd);
    }
}

Status Listener::listen(const std::string& address, std::uint16_t port) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;
    addrinfo* found = nullptr;
    const std::string service = std::to_string(port);
    const char* node = (address.empty() || address == "*") ? nullptr : address.c_str();
    if (const int rc = ::getaddrinfo(node, service.c_str(), &hints, &found); rc != 0) {
        return fail(ErrorCode::InvalidArgument, "cannot listen on {}: {}", address,
                    ::gai_strerror(rc));
    }

    std::string lastError = "no address";
    for (addrinfo* entry = found; entry != nullptr; entry = entry->ai_next) {
        const int fd = ::socket(entry->ai_family, entry->ai_socktype, entry->ai_protocol);
        if (fd < 0) {
            lastError = errnoText();
            continue;
        }
        const int one = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        if (::bind(fd, entry->ai_addr, entry->ai_addrlen) != 0 || ::listen(fd, 4) != 0) {
            lastError = errnoText();
            ::close(fd);
            continue;
        }
        m_fd = fd;
        ::freeaddrinfo(found);
        return ok();
    }
    ::freeaddrinfo(found);
    return fail(ErrorCode::IoError, "cannot listen on {}:{}: {}", address, port, lastError);
}

Result<std::unique_ptr<Connection>> Listener::accept(std::chrono::milliseconds timeout) {
    pollfd waiter{.fd = m_fd, .events = POLLIN, .revents = 0};
    const int rc = ::poll(&waiter, 1, static_cast<int>(timeout.count()));
    if (rc < 0 && errno != EINTR) {
        return fail(ErrorCode::IoError, "poll failed: {}", errnoText());
    }
    if (rc <= 0) {
        return std::unique_ptr<Connection>{};
    }
    const int fd = ::accept(m_fd, nullptr, nullptr);
    if (fd < 0) {
        return std::unique_ptr<Connection>{};
    }
    tuneSocket(fd);
    return std::make_unique<Connection>(fd);
}

#endif

Result<Endpoint> parseEndpoint(std::string_view text) {
    Endpoint endpoint;
    if (text.starts_with("watch:")) {
        endpoint.watch = true;
        text.remove_prefix(6);
    }
    if (text.starts_with("tcp:")) {
        text.remove_prefix(4);
    }
    if (const std::size_t at = text.rfind('@'); at != std::string_view::npos) {
        endpoint.token = std::string(text.substr(0, at));
        text.remove_prefix(at + 1);
    }
    if (text.empty()) {
        return fail(ErrorCode::InvalidArgument, "no host given");
    }

    std::string_view portText;
    if (text.front() == '[') {
        const std::size_t close = text.find(']');
        if (close == std::string_view::npos) {
            return fail(ErrorCode::InvalidArgument, "unterminated [ in '{}'", text);
        }
        endpoint.host = std::string(text.substr(1, close - 1));
        if (close + 1 < text.size() && text[close + 1] == ':') {
            portText = text.substr(close + 2);
        }
    } else if (const std::size_t colon = text.rfind(':');
               colon != std::string_view::npos && text.find(':') == colon) {
        endpoint.host = std::string(text.substr(0, colon));
        portText = text.substr(colon + 1);
    } else {
        endpoint.host = std::string(text);
    }

    if (!portText.empty()) {
        unsigned value = 0;
        for (const char c : portText) {
            if (c < '0' || c > '9') {
                return fail(ErrorCode::InvalidArgument, "'{}' is not a port", portText);
            }
            value = value * 10 + static_cast<unsigned>(c - '0');
            if (value > 65535) {
                return fail(ErrorCode::InvalidArgument, "'{}' is not a port", portText);
            }
        }
        endpoint.port = static_cast<std::uint16_t>(value);
    }
    if (endpoint.host.empty()) {
        return fail(ErrorCode::InvalidArgument, "no host given");
    }
    return endpoint;
}

// ---- frames -----------------------------------------------------------------

std::vector<ViewWindow> mergeViews(std::vector<ViewWindow> views, std::size_t limit) {
    std::erase_if(views, [](const ViewWindow& view) {
        return !std::isfinite(view.fromHz) || !std::isfinite(view.toHz) ||
               !(view.toHz > view.fromHz);
    });
    std::ranges::sort(views, {}, &ViewWindow::fromHz);

    std::vector<ViewWindow> merged;
    for (const ViewWindow& view : views) {
        if (!merged.empty() && view.fromHz <= merged.back().toHz) {
            merged.back().toHz = std::max(merged.back().toHz, view.toHz);
        } else {
            merged.push_back(view);
        }
    }
    while (merged.size() > std::max<std::size_t>(limit, 1)) {
        std::size_t closest = 0;
        for (std::size_t i = 1; i + 1 < merged.size(); ++i) {
            if (merged[i + 1].fromHz - merged[i].toHz <
                merged[closest + 1].fromHz - merged[closest].toHz) {
                closest = i;
            }
        }
        merged[closest].toHz = merged[closest + 1].toHz;
        merged.erase(merged.begin() + static_cast<std::ptrdiff_t>(closest) + 1);
    }
    return merged;
}

Reduced reduce(const SpectrumFrame& frame, std::size_t maxBins, double fromHz, double toHz) {
    Reduced out;
    const std::size_t total = frame.binsDbfs.size();
    if (total == 0 || frame.binWidthHz <= 0.0) {
        out.startHz = frame.startHz;
        out.binWidthHz = frame.binWidthHz;
        return out;
    }

    std::size_t first = 0;
    std::size_t last = total;
    if (toHz > fromHz && toHz > 0.0) {
        const double lo = (fromHz - frame.startHz) / frame.binWidthHz;
        const double hi = (toHz - frame.startHz) / frame.binWidthHz;
        first =
            static_cast<std::size_t>(std::clamp(std::floor(lo), 0.0, static_cast<double>(total)));
        last = static_cast<std::size_t>(std::clamp(std::ceil(hi), 0.0, static_cast<double>(total)));
        if (last <= first) {
            first = 0;
            last = total;
        }
    }

    const std::size_t span = last - first;
    const std::size_t factor =
        maxBins == 0 ? 1 : std::max<std::size_t>(1, (span + maxBins - 1) / maxBins);
    const std::size_t count = (span + factor - 1) / factor;

    out.startHz = frame.startHz + frame.binWidthHz * static_cast<double>(first);
    out.binWidthHz = frame.binWidthHz * static_cast<double>(factor);
    out.levels.assign(count, kUnmeasuredDbfs);

    for (std::size_t group = 0; group < count; ++group) {
        const std::size_t begin = first + group * factor;
        const std::size_t end = std::min(begin + factor, last);
        float peak = kUnmeasuredDbfs;
        for (std::size_t i = begin; i < end; ++i) {
            const float level = frame.binsDbfs[i];
            if (measured(level) && level > peak) {
                peak = level;
            }
        }
        out.levels[group] = peak;
    }
    return out;
}

float chooseOrigin(const std::vector<float>& levels) noexcept {
    float low = 0.0F;
    float high = 0.0F;
    bool any = false;
    for (const float level : levels) {
        if (!measured(level) || !std::isfinite(level)) {
            continue;
        }
        if (!any) {
            low = high = level;
            any = true;
        } else {
            low = std::min(low, level);
            high = std::max(high, level);
        }
    }
    if (!any) {
        return -150.0F;
    }
    // The levels sit in the middle of the span, with what is left over shared
    // above and below. The origin holds until the next keyframe, seconds away,
    // and the spectrum moves meanwhile: a floor that drops by more than the
    // room under it is drawn flat at the bottom of the scale. When the levels
    // span more than the encoding does, it is the floor that gives.
    const float span = static_cast<float>(sweeps::kQuantSpanDb) - 2.0F;
    const float spare = std::max(0.0F, span - (high - low));
    const float origin = std::max(low - 1.0F - spare / 2.0F, high + 1.0F - span);
    return std::floor(origin);
}

bool fitsOrigin(const std::vector<float>& levels, float originDb) noexcept {
    // The lowest and highest bytes are where a level beyond the span lands,
    // so a level that would be stored as either may not be what it was.
    const float lowest = originDb + 1.5F * static_cast<float>(sweeps::kDbPerStep);
    const float highest = originDb + 254.5F * static_cast<float>(sweeps::kDbPerStep);
    return std::ranges::all_of(levels, [&](float level) {
        return !measured(level) || !std::isfinite(level) || (level >= lowest && level <= highest);
    });
}

void quantise(const std::vector<float>& levels, float originDb, std::vector<std::uint8_t>& out) {
    out.resize(levels.size());
    for (std::size_t i = 0; i < levels.size(); ++i) {
        out[i] = sweeps::quantiseDb(static_cast<double>(levels[i]), static_cast<double>(originDb));
    }
}

bool compressionAvailable() noexcept {
#if SWEEPPP_REMOTE_HAVE_ZLIB
    return true;
#else
    return false;
#endif
}

namespace {

enum FrameFlags : std::uint8_t {
    kPassComplete = 1U << 0U,
    kKeyframe = 1U << 1U,
    kDetail = 1U << 2U,
    kHasDetail = 1U << 3U,
};
constexpr unsigned kDetailShift = 4U;
constexpr unsigned kDetailIndexMask = 0x3U;   // a detail frame: its window
constexpr unsigned kDetailWindowsMask = 0xFU; // an overview: windows with detail
static_assert(kMaxDetailWindows <= kDetailIndexMask + 1);

enum class LevelEncoding : std::uint8_t {
    Raw = 0,
    /// Each byte the difference from its neighbour, then deflated. Adjacent
    /// bins of a noise floor differ by a step or two, which deflate turns into
    /// a fraction of a byte each; raw noise barely compresses at all.
    DeltaDeflate = 1,
};

} // namespace

void resamplePeak(double srcStartHz, double srcBinWidthHz, const float* src, std::size_t srcCount,
                  double dstStartHz, double dstBinWidthHz, float* dst, std::size_t dstCount,
                  bool onlyCovered) {
    if (srcCount == 0 || dstCount == 0 || !(srcBinWidthHz > 0.0) || !(dstBinWidthHz > 0.0)) {
        return;
    }
    const double srcStopHz = srcStartHz + srcBinWidthHz * static_cast<double>(srcCount);
    // A hair of slack so bins that meet exactly (the usual case: the detail
    // grid is cut on the node's bin boundaries) are not lost to rounding.
    const double slack = std::min(srcBinWidthHz, dstBinWidthHz) * 1e-6;
    for (std::size_t i = 0; i < dstCount; ++i) {
        const double lowHz = dstStartHz + dstBinWidthHz * static_cast<double>(i);
        const double highHz = lowHz + dstBinWidthHz;
        if (onlyCovered && (lowHz < srcStartHz - slack || highHz > srcStopHz + slack)) {
            continue;
        }
        const double firstPos = (lowHz - srcStartHz) / srcBinWidthHz;
        const double lastPos = (highHz - srcStartHz) / srcBinWidthHz;
        if (lastPos <= 0.0 || firstPos >= static_cast<double>(srcCount)) {
            continue;
        }
        const auto first = static_cast<std::size_t>(std::max(0.0, std::floor(firstPos + 1e-9)));
        auto last = static_cast<std::size_t>(std::max(0.0, std::ceil(lastPos - 1e-9)));
        last = std::clamp<std::size_t>(last, first + 1, srcCount);
        float peak = src[first];
        for (std::size_t j = first + 1; j < last; ++j) {
            peak = std::max(peak, src[j]);
        }
        dst[i] = peak;
    }
}

Message encodeFrame(const QuantisedFrame& frame, bool compress) {
    std::vector<std::byte> out;
    out.reserve(80 + frame.levels.size());

    sweeps::writeU32(out, frame.configGeneration);
    sweeps::writeU64(out, frame.sequence);
    sweeps::writeU64(out, frame.wallTimeNs);
    sweeps::writeU64(out, frame.sweepPass);
    sweeps::writeU32(out, frame.sweepStep);
    std::uint8_t flags = 0;
    if (frame.passComplete) {
        flags |= kPassComplete;
    }
    if (frame.keyframe) {
        flags |= kKeyframe;
    }
    if (frame.detail) {
        flags |= kDetail;
    }
    if (frame.hasDetail) {
        flags |= kHasDetail;
    }
    // The upper four bits: which window a detail frame is, or which windows
    // an overview has detail for. They were zero before there was more than
    // one window, which reads as "the first" either way.
    if (frame.detail) {
        flags |= static_cast<std::uint8_t>((frame.detailIndex & kDetailIndexMask) << kDetailShift);
    } else if (frame.hasDetail) {
        flags |= static_cast<std::uint8_t>((frame.detailMask & kDetailWindowsMask) << kDetailShift);
    }
    sweeps::writeU8(out, flags);
    sweeps::writeF64(out, frame.startHz);
    sweeps::writeF64(out, frame.binWidthHz);
    sweeps::writeF64(out, frame.sourceBinWidthHz);
    sweeps::writeU32(out, frame.averageCount);
    sweeps::writeF32(out, frame.clippedFraction);
    sweeps::writeF32(out, frame.originDb);
    sweeps::writeU32(out, frame.gridBins);
    sweeps::writeU32(out, frame.patchOffset);
    sweeps::writeU32(out, static_cast<std::uint32_t>(frame.levels.size()));

    bool packed = false;
#if SWEEPPP_REMOTE_HAVE_ZLIB
    if (compress && frame.levels.size() >= 64) {
        std::vector<std::uint8_t> delta(frame.levels.size());
        std::uint8_t previous = 0;
        for (std::size_t i = 0; i < frame.levels.size(); ++i) {
            delta[i] = static_cast<std::uint8_t>(frame.levels[i] - previous);
            previous = frame.levels[i];
        }
        const uLong sourceBytes = toZlibSize<uLong>(delta.size());
        uLongf bound = compressBound(sourceBytes);
        std::vector<Bytef> deflated(bound);
        if (compress2(deflated.data(), &bound, delta.data(), sourceBytes, 6) == Z_OK &&
            bound < delta.size()) {
            sweeps::writeU8(out, static_cast<std::uint8_t>(LevelEncoding::DeltaDeflate));
            sweeps::writeU32(out, static_cast<std::uint32_t>(bound));
            sweeps::writeBytes(out, deflated.data(), bound);
            packed = true;
        }
    }
#else
    (void)compress;
#endif
    if (!packed) {
        sweeps::writeU8(out, static_cast<std::uint8_t>(LevelEncoding::Raw));
        sweeps::writeU32(out, static_cast<std::uint32_t>(frame.levels.size()));
        sweeps::writeBytes(out, frame.levels.data(), frame.levels.size());
    }

    return Message{.type = MessageType::Frame, .payload = std::move(out)};
}

Result<QuantisedFrame> decodeFrame(const Message& message) {
    sweeps::ByteReader in(message.payload.data(), message.payload.size());
    QuantisedFrame frame;

#define SWEEPPP_READ(target, call)                                                                 \
    do {                                                                                           \
        auto value_ = in.call();                                                                   \
        if (!value_) {                                                                             \
            return fail(ErrorCode::ProtocolError, "truncated frame");                              \
        }                                                                                          \
        target = *value_;                                                                          \
    } while (false)

    std::uint8_t flags = 0;
    std::uint32_t count = 0;
    std::uint8_t encoding = 0;
    std::uint32_t dataBytes = 0;
    SWEEPPP_READ(frame.configGeneration, readU32);
    SWEEPPP_READ(frame.sequence, readU64);
    SWEEPPP_READ(frame.wallTimeNs, readU64);
    SWEEPPP_READ(frame.sweepPass, readU64);
    SWEEPPP_READ(frame.sweepStep, readU32);
    SWEEPPP_READ(flags, readU8);
    SWEEPPP_READ(frame.startHz, readF64);
    SWEEPPP_READ(frame.binWidthHz, readF64);
    SWEEPPP_READ(frame.sourceBinWidthHz, readF64);
    SWEEPPP_READ(frame.averageCount, readU32);
    SWEEPPP_READ(frame.clippedFraction, readF32);
    SWEEPPP_READ(frame.originDb, readF32);
    SWEEPPP_READ(frame.gridBins, readU32);
    SWEEPPP_READ(frame.patchOffset, readU32);
    SWEEPPP_READ(count, readU32);
    SWEEPPP_READ(encoding, readU8);
    SWEEPPP_READ(dataBytes, readU32);
#undef SWEEPPP_READ

    frame.passComplete = (flags & kPassComplete) != 0;
    frame.keyframe = (flags & kKeyframe) != 0;
    frame.detail = (flags & kDetail) != 0;
    frame.hasDetail = (flags & kHasDetail) != 0;
    if (frame.detail) {
        frame.detailIndex = static_cast<std::uint8_t>((flags >> kDetailShift) & kDetailIndexMask);
    } else if (frame.hasDetail) {
        frame.detailMask = static_cast<std::uint8_t>((flags >> kDetailShift) & kDetailWindowsMask);
        if (frame.detailMask == 0) {
            frame.detailMask = 1; // a node from before several windows
        }
    }

    if (count > kMaxMessageBytes || dataBytes > in.remaining() ||
        static_cast<std::uint64_t>(frame.patchOffset) + count > frame.gridBins) {
        return fail(ErrorCode::ProtocolError, "frame sizes do not add up");
    }

    // Before anything is reserved for it: a few dozen bytes must not be able
    // to claim tens of megabytes. Raw levels are a byte each, and deflate
    // cannot expand by more than about 1032 to 1.
    const bool raw = encoding == static_cast<std::uint8_t>(LevelEncoding::Raw);
    if (raw ? dataBytes != count
            : static_cast<std::uint64_t>(count) >
                  static_cast<std::uint64_t>(dataBytes) * 1032U + 64U) {
        return fail(ErrorCode::ProtocolError, "frame sizes do not add up");
    }

    frame.levels.resize(count);
    if (raw) {
        if (auto read = in.readBytes(frame.levels.data(), count); !read) {
            return fail(ErrorCode::ProtocolError, "truncated frame");
        }
    } else if (encoding == static_cast<std::uint8_t>(LevelEncoding::DeltaDeflate)) {
#if SWEEPPP_REMOTE_HAVE_ZLIB
        std::vector<Bytef> deflated(dataBytes);
        if (auto read = in.readBytes(deflated.data(), dataBytes); !read) {
            return fail(ErrorCode::ProtocolError, "truncated frame");
        }
        uLongf inflatedBytes = count;
        if (uncompress(frame.levels.data(), &inflatedBytes, deflated.data(), dataBytes) != Z_OK ||
            inflatedBytes != count) {
            return fail(ErrorCode::ProtocolError, "frame levels do not inflate");
        }
        std::uint8_t previous = 0;
        for (std::uint8_t& level : frame.levels) {
            level = static_cast<std::uint8_t>(level + previous);
            previous = level;
        }
#else
        return fail(ErrorCode::Unavailable,
                    "the server compresses frames and this build has no zlib; turn compression "
                    "off in the device panel");
#endif
    } else {
        return fail(ErrorCode::ProtocolError, "unknown level encoding {}", encoding);
    }
    return frame;
}

// ---- TOML -------------------------------------------------------------------

void writeValue(::toml::table& table, std::string_view key, const SdrValue& value) {
    std::visit([&table, key](const auto& held) { table.insert_or_assign(key, held); }, value);
}

std::optional<SdrValue> readValue(const ::toml::node& node) {
    if (const auto* boolean = node.as_boolean()) {
        return SdrValue{boolean->get()};
    }
    if (const auto* integer = node.as_integer()) {
        return SdrValue{integer->get()};
    }
    if (const auto* real = node.as_floating_point()) {
        return SdrValue{real->get()};
    }
    if (const auto* text = node.as_string()) {
        return SdrValue{text->get()};
    }
    return std::nullopt;
}

namespace {

double getD(const ::toml::table& table, std::string_view key, double fallback = 0.0) {
    const ::toml::node* node = table.get(key);
    if (node == nullptr) {
        return fallback;
    }
    if (const auto* real = node->as_floating_point()) {
        return real->get();
    }
    if (const auto* integer = node->as_integer()) {
        return static_cast<double>(integer->get());
    }
    return fallback;
}

std::string getS(const ::toml::table& table, std::string_view key) {
    return table[key].value_or(std::string{});
}

bool getB(const ::toml::table& table, std::string_view key, bool fallback = false) {
    return table[key].value_or(fallback);
}

::toml::table versionTable(const VersionReport& report) {
    return ::toml::table{{"version", report.version},
                         {"known_latest", report.knownLatest},
                         {"ahead", report.aheadOfDriver}};
}

VersionReport versionFrom(const ::toml::node_view<const ::toml::node> node) {
    VersionReport report;
    if (const auto* table = node.as_table()) {
        report.version = getS(*table, "version");
        report.knownLatest = getS(*table, "known_latest");
        report.aheadOfDriver = getB(*table, "ahead");
    }
    return report;
}

} // namespace

::toml::table toToml(const SdrDeviceInfo& info) {
    return ::toml::table{
        {"driver", info.driver},
        {"id", info.id},
        {"label", info.label},
        {"serial", info.serial},
        {"hardware_revision", info.hardwareRevision},
        {"firmware", versionTable(info.firmware)},
        {"fpga", versionTable(info.fpga)},
        {"min_frequency", info.minFrequencyHz},
        {"max_frequency", info.maxFrequencyHz},
        {"min_sample_rate", info.minSampleRate},
        {"max_sample_rate", info.maxSampleRate},
        {"link_capacity", static_cast<std::int64_t>(info.linkCapacityBytesPerSec)},
        {"link_description", info.linkDescription},
    };
}

SdrDeviceInfo deviceInfoFromToml(const ::toml::table& table) {
    SdrDeviceInfo info;
    info.driver = getS(table, "driver");
    info.id = getS(table, "id");
    info.label = getS(table, "label");
    info.serial = getS(table, "serial");
    info.hardwareRevision = getS(table, "hardware_revision");
    info.firmware = versionFrom(table["firmware"]);
    info.fpga = versionFrom(table["fpga"]);
    info.minFrequencyHz = getD(table, "min_frequency");
    info.maxFrequencyHz = getD(table, "max_frequency");
    info.minSampleRate = getD(table, "min_sample_rate");
    info.maxSampleRate = getD(table, "max_sample_rate");
    info.linkCapacityBytesPerSec =
        static_cast<std::uint64_t>(table["link_capacity"].value_or(std::int64_t{0}));
    info.linkDescription = getS(table, "link_description");
    return info;
}

::toml::table toToml(const SdrParameter& parameter) {
    ::toml::table out{
        {"key", parameter.key},
        {"label", parameter.label},
        {"group", parameter.group},
        {"type", static_cast<std::int64_t>(parameter.type)},
        {"unit", parameter.unit},
        {"min", parameter.min},
        {"max", parameter.max},
        {"step", parameter.step},
        {"read_only", parameter.readOnly},
        {"grid_affecting", parameter.gridAffecting},
        {"calibration_affecting", parameter.calibrationAffecting},
        {"requires_stop", parameter.requiresStop},
        {"description", parameter.description},
        {"applies_when_key", parameter.appliesWhenKey},
    };
    writeValue(out, "default", parameter.defaultValue);

    ::toml::array values;
    for (const SdrEnumValue& value : parameter.enumValues) {
        values.push_back(::toml::table{
            {"value", value.value}, {"label", value.label}, {"description", value.description}});
    }
    out.insert_or_assign("enum_values", std::move(values));

    ::toml::array when;
    for (const std::string& value : parameter.appliesWhenValues) {
        when.push_back(value);
    }
    out.insert_or_assign("applies_when_values", std::move(when));
    return out;
}

SdrParameter parameterFromToml(const ::toml::table& table) {
    SdrParameter parameter;
    parameter.key = getS(table, "key");
    parameter.label = getS(table, "label");
    parameter.group = getS(table, "group");
    parameter.type = static_cast<SdrParameterType>(
        std::clamp<std::int64_t>(table["type"].value_or(std::int64_t{2}), 0, 4));
    parameter.unit = getS(table, "unit");
    parameter.min = getD(table, "min");
    parameter.max = getD(table, "max");
    parameter.step = getD(table, "step");
    parameter.readOnly = getB(table, "read_only");
    parameter.gridAffecting = getB(table, "grid_affecting");
    parameter.calibrationAffecting = getB(table, "calibration_affecting");
    parameter.requiresStop = getB(table, "requires_stop");
    parameter.description = getS(table, "description");
    parameter.appliesWhenKey = getS(table, "applies_when_key");
    if (const ::toml::node* node = table.get("default")) {
        if (auto value = readValue(*node)) {
            parameter.defaultValue = *value;
        }
    }
    if (const auto* values = table["enum_values"].as_array()) {
        for (const ::toml::node& node : *values) {
            if (const auto* entry = node.as_table()) {
                parameter.enumValues.push_back(
                    SdrEnumValue{.value = getS(*entry, "value"),
                                 .label = getS(*entry, "label"),
                                 .description = getS(*entry, "description")});
            }
        }
    }
    if (const auto* when = table["applies_when_values"].as_array()) {
        for (const ::toml::node& node : *when) {
            if (const auto* text = node.as_string()) {
                parameter.appliesWhenValues.push_back(text->get());
            }
        }
    }
    return parameter;
}

::toml::table toToml(const SdrRxPort& port) {
    return ::toml::table{
        {"id", port.id},
        {"label", port.label},
        {"connector", port.connector},
        {"min", port.minHz},
        {"max", port.maxHz},
        {"bias_tee", port.biasTee},
        {"requires_stop", port.requiresStop},
        {"switch_seconds", port.switchSeconds},
    };
}

SdrRxPort rxPortFromToml(const ::toml::table& table) {
    return SdrRxPort{.id = getS(table, "id"),
                     .label = getS(table, "label"),
                     .connector = getS(table, "connector"),
                     .minHz = getD(table, "min"),
                     .maxHz = getD(table, "max"),
                     .biasTee = getB(table, "bias_tee"),
                     .requiresStop = getB(table, "requires_stop"),
                     .switchSeconds = getD(table, "switch_seconds")};
}

::toml::table toToml(const AcquisitionConfig& config) {
    ::toml::table out{
        {"center", config.centerHz},
        {"span", config.spanHz},
        {"sample_rate", config.sampleRate},
        {"fft_size", static_cast<std::int64_t>(config.fftSize)},
        {"window", std::string(sweeps::toString(config.window))},
        {"window_beta", config.windowBeta},
        {"window_enbw", config.windowEnbw},
        {"overlap", config.overlap},
        {"rbw", config.rbwHz},
        {"reference_level", config.referenceLevelDbm},
        {"dbfs_to_dbm", config.dbfsToDbmOffset},
        {"device_id", config.deviceId},
        {"device_label", config.deviceLabel},
    };
    ::toml::array gains;
    for (const auto& [name, value] : config.gains) {
        gains.push_back(::toml::table{{"name", name}, {"value", value}});
    }
    out.insert_or_assign("gains", std::move(gains));
    return out;
}

AcquisitionConfig acquisitionConfigFromToml(const ::toml::table& table) {
    AcquisitionConfig config;
    config.centerHz = getD(table, "center");
    config.spanHz = getD(table, "span");
    config.sampleRate = getD(table, "sample_rate");
    config.fftSize = static_cast<std::uint32_t>(table["fft_size"].value_or(std::int64_t{0}));
    if (auto window = windowTypeFromString(getS(table, "window"))) {
        config.window = *window;
    }
    config.windowBeta = getD(table, "window_beta", 8.6);
    config.windowEnbw = getD(table, "window_enbw", 1.5);
    config.overlap = getD(table, "overlap");
    config.rbwHz = getD(table, "rbw");
    config.referenceLevelDbm = getD(table, "reference_level");
    config.dbfsToDbmOffset = getD(table, "dbfs_to_dbm");
    config.deviceId = getS(table, "device_id");
    config.deviceLabel = getS(table, "device_label");
    if (const auto* gains = table["gains"].as_array()) {
        for (const ::toml::node& node : *gains) {
            if (const auto* entry = node.as_table()) {
                config.gains.emplace_back(getS(*entry, "name"), getD(*entry, "value"));
            }
        }
    }
    return config;
}

} // namespace sweeppp::remote
