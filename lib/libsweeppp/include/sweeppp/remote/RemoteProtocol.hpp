// SPDX-FileCopyrightText: 2026 Sweep++ contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "sweeppp/core/Result.hpp"
#include "sweeppp/pipeline/SpectrumFrame.hpp"
#include "sweeppp/sdr/SdrDeviceInfo.hpp"
#include "sweeppp/sdr/SdrParameter.hpp"
#include "sweeppp/sdr/SdrRxPort.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <toml++/toml.hpp>
#include <vector>

/// The remote protocol: a sweep runs next to the radio, and only the stitched
/// spectrum crosses the network.
///
/// Raw IQ is the wrong thing to ship over a field link. A HackRF at 20 MS/s
/// produces 40 MB/s; a 4G or satellite uplink carries a few hundred kB/s on a
/// good day. A finished sweep line is one byte per displayed bin -- a few kB --
/// and that is what travels here: the server runs the same Pipeline and
/// SweepEngine the desktop does, and the client receives frames that drop
/// straight onto its display bus.
///
/// Wire format: TCP, one message after another, each
///
///     u32 payloadBytes | u16 type | u16 reserved (0) | payload
///
/// little-endian. Control-plane messages carry a TOML document as UTF-8 text,
/// so they read like the settings files they mirror and need no schema
/// compiler; the data plane (`Frame`) is binary.
namespace sweeppp::remote {

/// 2: frame acknowledgements, zoom detail frames, the node's native bin width.
/// 3: roles. Hello may ask for `role = "watch"`, and Welcome says which role
///    was given.
inline constexpr std::uint32_t kProtocolVersion = 3;
/// The oldest protocol a node still serves. A protocol 2 client knows nothing
/// of roles and is a controller, as every client was then. A controller also
/// still says 2 in its Hello: it uses nothing newer, and so keeps working
/// against a node that has not been updated. Only a viewer needs a node that
/// knows what one is -- an older node would let it take the controller's place.
inline constexpr std::uint32_t kOldestProtocolVersion = 2;
inline constexpr std::uint16_t kDefaultPort = 7332;

/// Frames the node sends ahead of the client's acknowledgements.
///
/// Socket limits alone cannot bound the lag: every hop between node and client
/// -- the kernel's buffers at both ends, a 4G modem's notoriously deep queue --
/// absorbs frames, and on a 4 kB/s link a few tens of kilobytes is ten seconds
/// of the past. Counting acknowledgements bounds it end to end: what the
/// operator sees is never more than this many frames plus one round trip old,
/// however much buffering the path has. Three keeps a fast link busy at the
/// update rates that matter while costing a slow one a frame or two.
inline constexpr int kFramesInFlight = 3;

/// A message larger than this is a corrupt stream or a hostile peer, not a
/// frame: the widest grid a radio here can produce is well under a megabyte.
inline constexpr std::uint32_t kMaxMessageBytes = 64U << 20U;

enum class MessageType : std::uint16_t {
    Hello = 1,     ///< C->S, TOML: protocol, token, client, role
    Welcome = 2,   ///< S->C, TOML: the device, its parameters, the role given
    Reject = 3,    ///< S->C, TOML: reason; the server closes after it
    Control = 4,   ///< C->S, TOML: op = run | attach | stop | set | stream
    State = 5,     ///< S->C, TOML: running, plan, parameter values, error
    Frame = 6,     ///< S->C, binary; see encodeFrame
    Config = 7,    ///< S->C, TOML: an AcquisitionConfig and its generation
    Telemetry = 8, ///< S->C, TOML: the server's counters, about once a second
    Ping = 9,      ///< either way, empty
    Pong = 10,     ///< either way, empty
    Notice = 11,   ///< S->C, TOML: level, message -- for the client's toasts
    /// C->S, empty: one per Frame received. The node keeps at most
    /// `kFramesInFlight` frames unacknowledged, which is what bounds the lag
    /// on a slow link -- see the server's sender.
    Ack = 12,
};

struct Message {
    MessageType type = MessageType::Ping;
    std::vector<std::byte> payload;

    [[nodiscard]] std::string_view text() const noexcept {
        return {reinterpret_cast<const char*>(payload.data()), payload.size()};
    }
};

[[nodiscard]] Message textMessage(MessageType type, std::string_view text);
[[nodiscard]] Message tomlMessage(MessageType type, const ::toml::table& table);
[[nodiscard]] Result<::toml::table> parseToml(const Message& message);

// ---- sockets ----------------------------------------------------------------

/// One TCP connection, blocking, with a deadline on every read.
///
/// Sends are serialised by an internal mutex so a reader thread answering a
/// ping and a UI thread sending a control message cannot interleave bytes.
class Connection {
public:
    Connection() = default;
    explicit Connection(int fd) noexcept : m_fd(fd) {}
    ~Connection();
    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;

    [[nodiscard]] static Result<std::unique_ptr<Connection>>
    connect(const std::string& host, std::uint16_t port, std::chrono::milliseconds timeout);

    [[nodiscard]] bool open() const noexcept { return m_fd >= 0; }

    [[nodiscard]] Status send(const Message& message);

    /// Waits up to `timeout` for a whole message. `nullopt` when the deadline
    /// passed with nothing arriving; an error when the peer went away or sent
    /// something that is not this protocol.
    [[nodiscard]] Result<std::optional<Message>> receive(std::chrono::milliseconds timeout);

    /// Unblocks a thread sitting in `receive` or `send` on another thread.
    void shutdown() noexcept;

    /// Bytes this side has written, for the link-rate readout.
    [[nodiscard]] std::uint64_t bytesSent() const noexcept { return m_bytesSent; }
    [[nodiscard]] std::uint64_t bytesReceived() const noexcept { return m_bytesReceived; }

    /// Caps the bytes queued in the kernel but not yet on the wire.
    ///
    /// Without it a slow link buffers seconds of frames in the socket, and the
    /// operator watches the past. With it a send blocks once a few frames are
    /// waiting, and the sender's latest-frame-wins slot drops the stale ones
    /// instead -- the display lags by one frame, not by the size of a buffer.
    void limitUnsentBytes(int bytes) noexcept;

    [[nodiscard]] std::string peerName() const;

private:
    [[nodiscard]] Status readExact(std::byte* out, std::size_t bytes,
                                   std::chrono::steady_clock::time_point deadline,
                                   bool& timedOutBeforeAnyByte);

    int m_fd = -1;
    std::mutex m_sendMutex;
    std::uint64_t m_bytesSent = 0;
    std::uint64_t m_bytesReceived = 0;
};

class Listener {
public:
    Listener() = default;
    ~Listener();
    Listener(const Listener&) = delete;
    Listener& operator=(const Listener&) = delete;

    [[nodiscard]] Status listen(const std::string& address, std::uint16_t port);

    /// Waits up to `timeout` for a connection; null when none arrived.
    [[nodiscard]] Result<std::unique_ptr<Connection>> accept(std::chrono::milliseconds timeout);

private:
    int m_fd = -1;
};

/// "host", "host:port" or "[v6]:port", with an optional "token@" in front.
/// The two things a client can be to a node.
///
/// One **controller** drives it: the range, the radio's settings, start and
/// stop. Any number of **viewers** receive the same spectrum and can change
/// nothing but their own stream (rate, resolution, zoom window).
inline constexpr std::string_view kRoleControl = "control";
inline constexpr std::string_view kRoleWatch = "watch";

/// "[watch:][tcp:][token@]host[:port]". `watch:` asks to be a viewer.
struct Endpoint {
    std::string host;
    std::uint16_t port = kDefaultPort;
    std::string token;
    bool watch = false;
};
[[nodiscard]] Result<Endpoint> parseEndpoint(std::string_view text);

// ---- frames -----------------------------------------------------------------

/// Levels as bytes, 0.5 dB a step from `originDb`, with 0 meaning "never
/// measured" -- the `.sweeps` tile encoding, so a decoded frame and a decoded
/// recording are the same numbers.
struct QuantisedFrame {
    std::uint32_t configGeneration = 0;
    std::uint64_t sequence = 0;
    std::uint64_t wallTimeNs = 0;
    std::uint64_t sweepPass = 0;
    std::uint32_t sweepStep = 0;
    bool passComplete = false;

    double startHz = 0.0;
    double binWidthHz = 0.0;
    std::uint32_t averageCount = 1;
    float clippedFraction = 0.0F;
    float originDb = 0.0F;

    /// The whole grid's size. A patch carries `levels` for
    /// [patchOffset, patchOffset + levels.size()) of it and leaves the rest as
    /// the previous frame had it; a keyframe carries all of it.
    std::uint32_t gridBins = 0;
    std::uint32_t patchOffset = 0;
    bool keyframe = true;
    std::vector<std::uint8_t> levels;

    /// A detail frame: the client's zoom window at up to the node's own
    /// resolution, sent just before the overview frame cut from the same
    /// spectrum. It has its own grid (and shadow) and is not acknowledged; the
    /// overview that follows is what the client publishes.
    bool detail = false;
    /// On an overview frame: a detail grid belongs with it, so the client
    /// overlays its latest one. Clear means the client draws the overview only.
    bool hasDetail = false;
    /// On a detail frame: which of the client's zoom windows it is, below
    /// kMaxDetailWindows. A client with several panels open on different parts
    /// of the span has one window each.
    std::uint8_t detailIndex = 0;
    /// On an overview frame with `hasDetail`: a bit per zoom window that has a
    /// detail grid belonging with it. A node from before several windows sets
    /// none, which decodes as the first window alone.
    std::uint8_t detailMask = 0;
    /// Bin width of the spectrum on the node before reduction -- the finest the
    /// client could ever be sent, which sets the grid it publishes.
    double sourceBinWidthHz = 0.0;
};

/// The most zoom windows a node serves one client at once.
inline constexpr std::size_t kMaxDetailWindows = 4;

/// A part of the span a client is looking at.
struct ViewWindow {
    double fromHz = 0.0;
    double toHz = 0.0;

    [[nodiscard]] bool operator==(const ViewWindow&) const = default;
};

/// The windows a client asks a node for, from the ranges its panels show:
/// in frequency order, with empty and non-finite ones dropped, overlapping and
/// touching ones joined, and -- while there are more than `limit` -- the two
/// with the smallest gap between them joined, since that costs the least
/// detail spent on what nobody is looking at.
[[nodiscard]] std::vector<ViewWindow> mergeViews(std::vector<ViewWindow> views,
                                                 std::size_t limit = kMaxDetailWindows);

/// Paints `src` (a uniform grid) onto `dst` (another), each destination bin
/// taking the highest source bin it overlaps -- peak-keeping in both
/// directions, so upsampling repeats a bin and downsampling keeps its maximum.
/// With `onlyCovered`, destination bins not wholly inside the source's range
/// are left alone: that is how a detail window is laid over an overview.
void resamplePeak(double srcStartHz, double srcBinWidthHz, const float* src, std::size_t srcCount,
                  double dstStartHz, double dstBinWidthHz, float* dst, std::size_t dstCount,
                  bool onlyCovered);

/// Reduces a frame to at most `maxBins` bins by an integer factor, keeping the
/// peak of each group -- a narrow carrier must survive the reduction, and an
/// average would bury it in the floor beside it.
///
/// `fromHz`/`toHz` crop first when they lie inside the frame; zero or an
/// inverted pair keeps everything. Unmeasured bins do not contribute to a
/// group, and a group with none measured stays unmeasured.
struct Reduced {
    double startHz = 0.0;
    double binWidthHz = 0.0;
    std::vector<float> levels;
};
[[nodiscard]] Reduced reduce(const SpectrumFrame& frame, std::size_t maxBins, double fromHz = 0.0,
                             double toHz = 0.0);

/// An origin that keeps every measured level of `levels` inside the 127.5 dB
/// the byte encoding spans, with room on both sides for the levels to move
/// before the next keyframe picks again. When they span more than the
/// encoding does it favours the top: a clipped peak is a wrong reading, a
/// clipped floor is a floor drawn high.
[[nodiscard]] float chooseOrigin(const std::vector<float>& levels) noexcept;

/// Whether every measured level of `levels` is stored as itself against
/// `originDb`, none of them pinned to either end of the span. When this is
/// false the grid needs a keyframe with an origin of its own.
[[nodiscard]] bool fitsOrigin(const std::vector<float>& levels, float originDb) noexcept;

void quantise(const std::vector<float>& levels, float originDb, std::vector<std::uint8_t>& out);

/// Whether this build compresses frames. Without zlib frames still flow, at
/// roughly twice the bytes.
[[nodiscard]] bool compressionAvailable() noexcept;

[[nodiscard]] Message encodeFrame(const QuantisedFrame& frame, bool compress);
[[nodiscard]] Result<QuantisedFrame> decodeFrame(const Message& message);

// ---- TOML forms of the device description -----------------------------------

[[nodiscard]] ::toml::table toToml(const SdrDeviceInfo& info);
[[nodiscard]] SdrDeviceInfo deviceInfoFromToml(const ::toml::table& table);

[[nodiscard]] ::toml::table toToml(const SdrParameter& parameter);
[[nodiscard]] SdrParameter parameterFromToml(const ::toml::table& table);

[[nodiscard]] ::toml::table toToml(const SdrRxPort& port);
[[nodiscard]] SdrRxPort rxPortFromToml(const ::toml::table& table);

[[nodiscard]] ::toml::table toToml(const AcquisitionConfig& config);
[[nodiscard]] AcquisitionConfig acquisitionConfigFromToml(const ::toml::table& table);

void writeValue(::toml::table& table, std::string_view key, const SdrValue& value);
[[nodiscard]] std::optional<SdrValue> readValue(const ::toml::node& node);

} // namespace sweeppp::remote
