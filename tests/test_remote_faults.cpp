// SPDX-FileCopyrightText: 2026 Sweep++ contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// What goes wrong in the field, done on purpose: a link that cuts out, stalls
// or crawls; a peer that sends rubbish; a radio that stops delivering; a node
// that loses power; clients that come and go for hours. Each test states what
// the node or the desktop must still be doing afterwards.
//
// The soak cases are short here so the suite stays quick. `make soak` runs
// them for as long as SWEEPPP_SOAK_SECONDS says, and with SWEEPPP_SLOW_TESTS
// also the cases that have to wait out real timeouts.

#include "ReferenceFft.hpp"
#include "RemoteFixtures.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <doctest/doctest.h>
#include <filesystem>
#include <format>
#include <fstream>
#include <random>
#include <string>
#include <sweeppp/history/SessionReader.hpp>
#include <thread>
#include <vector>

using namespace sweeppp;
using namespace sweeppp::remote;
using namespace sweeppp::testing;
using namespace std::chrono_literals;

namespace {

[[nodiscard]] Profile sweepOf(double startHz, double stopHz) {
    Profile run;
    run.sweeping = true;
    run.sweepPlan.segments = {SweepSegment{.startHz = startHz, .stopHz = stopHz}};
    run.sweepPlan.sampleRate = 20e6;
    run.sweepPlan.rbwHz = 50e3;
    return run;
}

/// A client with its frames collected, as every test here wants one.
struct Watcher {
    std::unique_ptr<RemoteDevice> device;
    FrameBus bus;
    Collector frames;
    std::vector<std::pair<std::string, std::string>> notices;

    ~Watcher() {
        if (device) {
            device->setFrameSink(nullptr);
        }
    }

    /// Whether a notice containing `text` has arrived, waiting up to `timeout`.
    [[nodiscard]] bool sawNotice(std::string_view text, std::chrono::milliseconds timeout) {
        return waitUntil(timeout, [&] {
            for (auto& notice : device->takeNotices()) {
                notices.push_back(std::move(notice));
            }
            return std::ranges::any_of(
                notices, [&](const auto& notice) { return notice.second.contains(text); });
        });
    }
    void forgetNotices() {
        (void)device->takeNotices();
        notices.clear();
    }
};

[[nodiscard]] std::unique_ptr<Watcher> watch(std::uint16_t port, std::string_view prefix = "") {
    auto watcher = std::make_unique<Watcher>();
    auto device = RemoteDevice::connect(std::format("{}s3cret@127.0.0.1:{}", prefix, port));
    if (!device) {
        MESSAGE("connect failed: ", device.error().describe());
        return nullptr;
    }
    watcher->device = std::move(*device);
    watcher->bus.subscribe(&watcher->frames);
    watcher->device->setFrameSink(&watcher->bus);
    (void)watcher->device->setParameter("link_max_fps", SdrValue{20.0});
    if (!watcher->device->attach()) {
        return nullptr;
    }
    return watcher;
}

/// The check every fault ends with: a client that connects now is served.
[[nodiscard]] bool nodeStillServes(std::uint16_t port) {
    auto watcher = watch(port);
    if (!watcher) {
        return false;
    }
    if (!watcher->device->run(sweepOf(88e6, 108e6))) {
        return false;
    }
    return watcher->frames.waitForPass(10s, 88e6) != nullptr;
}

[[nodiscard]] std::filesystem::path scratchDirectory(std::string_view name) {
    const std::filesystem::path path = std::filesystem::temp_directory_path() /
                                       std::format("sweeppp-test-{}-{}", ::getpid(), name);
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
    std::filesystem::create_directories(path, ec);
    return path;
}

[[nodiscard]] QuantisedFrame sampleFrame(std::size_t bins, std::mt19937& random) {
    QuantisedFrame frame;
    frame.configGeneration = 3;
    frame.sequence = 41;
    frame.wallTimeNs = 1'700'000'000'000'000'000ULL;
    frame.startHz = 88e6;
    frame.binWidthHz = 25e3;
    frame.sourceBinWidthHz = 12.5e3;
    frame.gridBins = static_cast<std::uint32_t>(bins);
    frame.keyframe = true;
    frame.levels.resize(bins);
    std::uint8_t level = 90;
    for (std::uint8_t& out : frame.levels) {
        level = static_cast<std::uint8_t>(
            std::clamp(level + static_cast<int>(random() % 5) - 2, 1, 255));
        out = level;
    }
    return frame;
}

} // namespace

// ---- the decoder -------------------------------------------------------------

TEST_CASE("reliability: the frame decoder survives truncated, corrupted and random bytes") {
    std::mt19937 random(20261209);

    for (const bool compress : {false, true}) {
        const Message whole = encodeFrame(sampleFrame(2048, random), compress);
        REQUIRE(decodeFrame(whole));

        // Every way of cutting it short is an error, never a read past the end.
        for (std::size_t length = 0; length < whole.payload.size(); ++length) {
            Message cut{.type = MessageType::Frame, .payload = {}};
            cut.payload.assign(whole.payload.begin(),
                               whole.payload.begin() + static_cast<std::ptrdiff_t>(length));
            CHECK_FALSE(decodeFrame(cut));
        }

        // Flipped bits either decode to something bounded or are refused.
        for (int round = 0; round < 20000; ++round) {
            Message damaged = whole;
            const int flips = 1 + static_cast<int>(random() % 4);
            for (int i = 0; i < flips; ++i) {
                const std::size_t at = random() % damaged.payload.size();
                damaged.payload[at] ^= static_cast<std::byte>(1U << (random() % 8));
            }
            if (const auto decoded = decodeFrame(damaged)) {
                CHECK(decoded->levels.size() <= kMaxMessageBytes);
                CHECK(static_cast<std::uint64_t>(decoded->patchOffset) + decoded->levels.size() <=
                      decoded->gridBins);
            }
        }
    }

    // Noise of every length up to a few kilobytes.
    for (int round = 0; round < 20000; ++round) {
        Message noise{.type = MessageType::Frame, .payload = {}};
        noise.payload.resize(random() % 4096);
        for (std::byte& byte : noise.payload) {
            byte = static_cast<std::byte>(random() & 0xFFU);
        }
        if (const auto decoded = decodeFrame(noise)) {
            CHECK(decoded->levels.size() <= noise.payload.size() * 1100 + 64);
        }
    }

    // A header that promises far more than it carries must not be believed:
    // a few dozen bytes cannot be allowed to reserve gigabytes.
    {
        QuantisedFrame small = sampleFrame(16, random);
        Message lying = encodeFrame(small, false);
        // The fixed header is 86 bytes: gridBins at 69, patchOffset at 73,
        // count at 77, encoding at 81, dataBytes at 82.
        REQUIRE(lying.payload.size() == 86 + 16);
        const auto put = [&](std::size_t at, std::uint32_t value) {
            for (std::size_t i = 0; i < 4; ++i) {
                lying.payload[at + i] = static_cast<std::byte>((value >> (8 * i)) & 0xFFU);
            }
        };
        put(69, 0xFFFFFFFFU);
        put(77, 0xFFFFFFFFU);
        CHECK_FALSE(decodeFrame(lying));
        // Within the message limit but far beyond what sixteen bytes can hold,
        // raw and "compressed" alike.
        put(77, kMaxMessageBytes);
        CHECK_FALSE(decodeFrame(lying));
        lying.payload[81] = std::byte{1};
        CHECK_FALSE(decodeFrame(lying));
    }

    // And the text side: whatever arrives as TOML or as an address.
    for (int round = 0; round < 5000; ++round) {
        std::string text(random() % 200, '\0');
        for (char& c : text) {
            c = static_cast<char>(random() & 0xFFU);
        }
        (void)parseToml(textMessage(MessageType::Control, text));
        (void)parseEndpoint(text);
    }
    // Characters outside ASCII, outside a string: the vendored TOML parser
    // has no answer for most of them (it runs into an "unreachable"), so they
    // are refused before it sees them. Inside a string they are text.
    for (const std::string_view stray :
         {"\xC3\xA9", "\xD0\x96", "\xE2\xB1\x9E", "\xEF\xAC\x86", "\xEF\xBB\xBE", "\xFF"}) {
        const std::string c(stray);
        CHECK_FALSE(parseToml(textMessage(MessageType::Hello, c + "a = 1")));
        CHECK_FALSE(parseToml(textMessage(MessageType::Hello, "a = 1\n" + c)));
        CHECK_FALSE(parseToml(textMessage(MessageType::Hello, "a = \"x\" " + c)));
        CHECK_FALSE(parseToml(textMessage(MessageType::Hello, "a = 'it''s' " + c)));
    }
    for (const std::string_view fine : {"\xC3\xA9", "\xD0\x96", "\xEF\xAC\x86"}) {
        const std::string c(fine);
        CHECK(parseToml(textMessage(MessageType::Hello, "a = \"" + c + "\"")));
        CHECK(parseToml(textMessage(MessageType::Hello, "a = '" + c + "'")));
        CHECK(parseToml(textMessage(MessageType::Hello, "a = \"\"\"\n" + c + " \"q\"\n\"\"\"")));
        CHECK(parseToml(textMessage(MessageType::Hello, "a = \"\\\"" + c + "\"  # " + c)));
        CHECK(parseToml(textMessage(MessageType::Hello, "\"" + c + "\" = 1")));
    }
    // A byte-order mark at the start is allowed.
    CHECK(parseToml(textMessage(MessageType::Hello, "\xEF\xBB\xBF"
                                                    "a = 1")));

    const std::string nested = std::string(5000, '[') + std::string(5000, ']');
    CHECK_FALSE(parseToml(textMessage(MessageType::Control, "x = " + nested)));
}

// ---- peers that are not clients -----------------------------------------------

TEST_CASE("reliability: hostile and broken peers do not disturb a node") {
    registerReferenceFftBackend();
    registerBuiltinSdrDevices();
    const std::uint16_t port = testPort();
    TestNode node(port);
    REQUIRE_MESSAGE(node.opened(), node.opened().error().describe());
    std::mt19937 random(7332);

    SUBCASE("a peer that connects and says nothing") {
        RawPeer silent(port);
        REQUIRE(silent.open());
        CHECK(nodeStillServes(port));
    }

    SUBCASE("a peer that sends noise") {
        for (int round = 0; round < 20; ++round) {
            RawPeer noisy(port);
            REQUIRE(noisy.open());
            std::vector<std::uint8_t> noise(1 + random() % 8192);
            for (std::uint8_t& byte : noise) {
                byte = static_cast<std::uint8_t>(random() & 0xFFU);
            }
            (void)noisy.sendBytes(noise);
            if (round % 2 == 0) {
                noisy.reset();
            }
        }
        CHECK(nodeStillServes(port));
    }

    SUBCASE("a message that claims an impossible size, or never finishes") {
        RawPeer huge(port);
        REQUIRE(huge.open());
        (void)huge.sendMessage(1, "", 0xFFFFFFFFU);
        CHECK(huge.drain(3s)); // shown the door

        // Sixty megabytes promised, a kilobyte sent, then nothing: the node
        // must neither wait on it nor let it hold anyone else up.
        RawPeer stalling(port);
        REQUIRE(stalling.open());
        (void)stalling.sendMessage(1, std::string(1024, 'a'), 60U << 20U);
        CHECK(nodeStillServes(port));
    }

    SUBCASE("a hello that is not one") {
        const std::vector<std::string> hellos{
            "",
            "\xff\xfe\x00not toml",
            "protocol = \"three\"\ntoken = 5\nrole = [1, 2]",
            "protocol = 99999999999999\ntoken = \"s3cret\"",
            "protocol = -1\ntoken = \"s3cret\"",
            "protocol = 3\ntoken = \"s3cret\"\nrole = \"root\"",
            "protocol = 3\ntoken = \"" + std::string(1 << 20, 'x') + "\"",
            "protocol = nan\ntoken = \"s3cret\"",
        };
        for (const std::string& hello : hellos) {
            RawPeer peer(port);
            REQUIRE(peer.open());
            (void)peer.sendMessage(1, hello);
            CHECK(peer.drain(3s));
        }
        // And a message that is not a hello at all, first.
        for (const std::uint16_t type : {std::uint16_t{0}, std::uint16_t{4}, std::uint16_t{6},
                                         std::uint16_t{12}, std::uint16_t{65535}}) {
            RawPeer peer(port);
            REQUIRE(peer.open());
            (void)peer.sendMessage(type, "op = \"stop\"");
            CHECK(peer.drain(3s));
        }
        CHECK(node.server().running());
        CHECK(nodeStillServes(port));
    }

    SUBCASE("a controller that sends controls no desktop would") {
        const std::vector<std::string> controls{
            "",
            "\xff\xfe\x00not toml",
            "op = 5",
            "op = \"no such thing\"",
            "op = \"run\"",
            "op = \"run\"\nprofile = 7",
            "op = \"run\"\n[profile]\nsweeping = \"yes\"",
            "op = \"run\"\n[profile.profile]\nsweeping = true\n[profile.sweep]\nsample_rate = nan",
            "op = \"run\"\n[profile.profile]\nsweeping = true\n[profile.sweep]\nsample_rate = "
            "-5.0\n"
            "rbw = 0.0\n[[profile.sweep.segments]]\nstart = 9e30\nstop = -9e30",
            "op = \"run\"\n[profile.profile]\nsweeping = true\n[profile.sweep]\nsample_rate = "
            "1e300\n"
            "rbw = 1e-300\n[[profile.sweep.segments]]\nstart = 0.0\nstop = inf",
            "op = \"set\"",
            "op = \"set\"\nkey = \"\"\nvalue = 1",
            "op = \"set\"\nkey = \"no_such_setting\"\nvalue = 1",
            "op = \"set\"\nkey = \"sample_rate\"\nvalue = \"fast\"",
            "op = \"set\"\nkey = \"sample_rate\"\nvalue = nan",
            "op = \"set\"\nkey = \"sample_rate\"\nvalue = -1e30",
            "op = \"set\"\nkey = \"noise_floor\"\nvalue = [1, 2, 3]",
            "op = \"stream\"\nmax_fps = nan\nmax_bins = -5",
            "op = \"stream\"\nmax_fps = -inf\nmax_bins = 999999999999\nview_from = inf\n"
            "view_to = -inf",
            "op = \"stream\"\nmax_fps = \"x\"\nmax_bins = \"y\"\ncompress = 3\npartials = \"no\"",
            "op = \"stream\"\nview_from = nan\nview_to = nan",
            "op = \"attach\"\nextra = { a = { b = { c = 1 } } }",
            "op = \"" + std::string(1 << 20, 'r') + "\"",
        };
        RawPeer peer(port);
        REQUIRE(peer.open());
        REQUIRE(peer.hello());
        (void)peer.sendMessage(4, "op = \"attach\"");
        for (const std::string& control : controls) {
            (void)peer.sendMessage(4, control);
            // In between, what only a node sends, and types that do not exist.
            (void)peer.sendMessage(static_cast<std::uint16_t>(2 + random() % 20), control);
        }
        // A flood of acknowledgements for frames never sent.
        for (int i = 0; i < 20000; ++i) {
            (void)peer.sendMessage(12, "");
        }
        (void)peer.drain(1s);
        CHECK(nodeStillServes(port));
        CHECK(node.server().running());
    }

    SUBCASE("a viewer that tries to drive the node") {
        RawPeer peer(port);
        REQUIRE(peer.open());
        REQUIRE(peer.hello("s3cret", "watch"));
        (void)peer.sendMessage(4, "op = \"stop\"");
        (void)peer.sendMessage(4, "op = \"set\"\nkey = \"noise_floor\"\nvalue = -20.0");
        (void)peer.sendMessage(
            4, "op = \"run\"\n[profile.profile]\nsweeping = true\n[profile.sweep]\n"
               "sample_rate = 20e6\n[[profile.sweep.segments]]\nstart = 900e6\nstop = 950e6");
        (void)peer.drain(1s);
        CHECK(node.server().running());
        const NodeHealth health = node.server().health();
        CHECK(health.running);
    }

    SUBCASE("many peers at once, most of them dead weight") {
        std::vector<std::unique_ptr<RawPeer>> crowd;
        for (int i = 0; i < 64; ++i) {
            crowd.push_back(std::make_unique<RawPeer>(port));
            if (i % 3 == 0) {
                (void)crowd.back()->hello("wrong token");
            } else if (i % 3 == 1) {
                (void)crowd.back()->sendMessage(1, "half a hel", 4096);
            }
        }
        CHECK(nodeStillServes(port));
        for (std::size_t i = 0; i < crowd.size(); i += 2) {
            crowd[i]->reset();
        }
        CHECK(nodeStillServes(port));
    }

    SUBCASE("a client that vanishes mid-stream, again and again") {
        for (int round = 0; round < 30; ++round) {
            RawPeer peer(port);
            REQUIRE(peer.open());
            REQUIRE(peer.hello());
            (void)peer.sendMessage(4, "op = \"attach\"");
            // Never acknowledges and never reads: the link that went dead.
            if (round % 3 == 0) {
                std::this_thread::sleep_for(50ms);
            }
            peer.reset();
        }
        CHECK(nodeStillServes(port));
    }
}

// ---- the link -----------------------------------------------------------------

TEST_CASE("reliability: a client rides out a link that keeps cutting, and resumes each time") {
    registerReferenceFftBackend();
    registerBuiltinSdrDevices();
    TestNode node(testPort());
    REQUIRE_MESSAGE(node.opened(), node.opened().error().describe());
    ChaosProxy proxy(proxyPort(), testPort());
    REQUIRE(proxy.ok());

    auto watcher = watch(proxyPort());
    REQUIRE(watcher);
    REQUIRE(watcher->frames.waitForPass(10s, 88e6) != nullptr);

    std::mt19937 random(11);
    const auto started = std::chrono::steady_clock::now();
    const double seconds = soakSeconds(0.0);
    int cuts = 0;
    while (cuts < 5 ||
           std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count() <
               seconds) {
        watcher->forgetNotices();
        proxy.cut();
        ++cuts;
        INFO("cut ", cuts);
        REQUIRE(watcher->sawNotice("reconnected", 20s));
        REQUIRE(watcher->frames.waitForNewFrame(10s));
        // The sweep is the node's, not the connection's: it never stopped.
        REQUIRE(node.server().running());
        // Sometimes straight away again, sometimes after it has settled.
        std::this_thread::sleep_for(std::chrono::milliseconds(random() % 400));
    }
    watcher->frames.clear();
    CHECK(watcher->frames.waitForPass(10s, 88e6) != nullptr);
    MESSAGE("link cut ", cuts, " times; resumed every time");
}

TEST_CASE("reliability: a node that cannot be reached for a while is found again") {
    registerReferenceFftBackend();
    registerBuiltinSdrDevices();
    TestNode node(testPort());
    REQUIRE_MESSAGE(node.opened(), node.opened().error().describe());
    ChaosProxy proxy(proxyPort(), testPort());
    REQUIRE(proxy.ok());

    auto watcher = watch(proxyPort());
    REQUIRE(watcher);
    REQUIRE(watcher->device->run(sweepOf(400e6, 450e6)));
    REQUIRE(watcher->frames.waitForPass(10s, 400e6) != nullptr);
    const std::uint64_t passesBefore = node.server().health().passes;

    // The modem is down: the address answers, the node does not.
    watcher->forgetNotices();
    proxy.setDown(true);
    proxy.cut();
    REQUIRE(watcher->sawNotice("lost", 10s));
    std::this_thread::sleep_for(4s);
    CHECK_FALSE(watcher->device->connected());
    CHECK(proxy.connectionsAccepted() >= 2); // it kept trying

    // Meanwhile the node swept on, with nobody watching.
    CHECK(node.server().running());
    CHECK(node.server().health().passes > passesBefore);

    proxy.setDown(false);
    REQUIRE(watcher->sawNotice("reconnected", 30s));
    watcher->frames.clear();
    const SpectrumFramePtr pass = watcher->frames.waitForPass(10s, 400e6);
    REQUIRE(pass != nullptr);
    // The run the operator set is the one still running.
    const std::optional<Profile> told = watcher->device->nodeProfile();
    REQUIRE(told);
    REQUIRE_FALSE(told->sweepPlan.segments.empty());
    CHECK(told->sweepPlan.segments.front().startHz == doctest::Approx(400e6).epsilon(0.02));
}

TEST_CASE("reliability: a desktop gives a restarted node its run back") {
    registerReferenceFftBackend();
    registerBuiltinSdrDevices();
    const std::uint16_t port = testPort();
    std::optional<TestNode> node(std::in_place, port);
    REQUIRE_MESSAGE(node->opened(), node->opened().error().describe());

    auto watcher = watch(port);
    REQUIRE(watcher);
    REQUIRE(watcher->device->run(sweepOf(400e6, 450e6)));
    REQUIRE(watcher->frames.waitForPass(10s, 400e6) != nullptr);

    // The node reboots with nothing kept and nothing to start: no state file,
    // no run on its command line.
    node.reset();
    REQUIRE(waitUntil(5s, [&] { return !watcher->device->connected(); }));
    ServerOptions bare = TestNode::defaults(port);
    bare.initialRun.reset();
    bare.autostart = false;
    watcher->forgetNotices();
    watcher->frames.clear();
    node.emplace(std::move(bare));
    REQUIRE_MESSAGE(node->opened(), node->opened().error().describe());

    REQUIRE(watcher->sawNotice("reconnected", 30s));
    const SpectrumFramePtr pass = watcher->frames.waitForPass(15s, 400e6);
    REQUIRE(pass != nullptr);
    CHECK(node->server().running());
}

TEST_CASE("reliability: on a link of a few kilobytes a second the picture stays current") {
    registerReferenceFftBackend();
    registerBuiltinSdrDevices();
    TestNode node(testPort());
    REQUIRE_MESSAGE(node.opened(), node.opened().error().describe());
    ChaosProxy proxy(proxyPort(), testPort());
    REQUIRE(proxy.ok());

    // A poor 2G-class bearer. The handshake alone is seconds of it.
    constexpr double kBytesPerSecond = 4000.0;
    proxy.setDownlinkBytesPerSecond(kBytesPerSecond);

    auto watcher = watch(proxyPort());
    REQUIRE(watcher);
    REQUIRE(watcher->frames.waitForPass(30s, 88e6) != nullptr);

    // What the operator sees must be what the antenna hears now, not what it
    // heard when the queue started filling: that is what the frame window is
    // for. Ages are measured once the link has been saturated for a while.
    const double seconds = std::max(8.0, soakSeconds(0.0));
    std::this_thread::sleep_for(3s);
    const std::size_t framesBefore = watcher->frames.count();
    const std::uint64_t bytesBefore = proxy.bytesToClient();
    std::vector<double> ages;
    const auto started = std::chrono::steady_clock::now();
    std::size_t seen = framesBefore;
    while (std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count() <
           seconds) {
        if (watcher->frames.count() != seen) {
            seen = watcher->frames.count();
            if (const SpectrumFramePtr frame = watcher->frames.latest()) {
                ages.push_back(static_cast<double>(wallClockNs() - frame->wallTimeNs) / 1e9);
            }
        }
        std::this_thread::sleep_for(10ms);
    }
    const double elapsed =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    const double rate = static_cast<double>(proxy.bytesToClient() - bytesBefore) / elapsed;

    REQUIRE(ages.size() >= 5);
    std::ranges::sort(ages);
    const double median = ages[ages.size() / 2];
    const double worst = ages.back();
    MESSAGE(ages.size(), " frames over ", elapsed, " s at ", rate, " B/s; age median ", median,
            " s, worst ", worst, " s");
    CHECK(rate <= kBytesPerSecond * 1.3);
    CHECK(median < 2.0);
    CHECK(worst < 5.0);
    CHECK(watcher->device->connected());
    CHECK_FALSE(lostItsLink(*watcher->device));
}

TEST_CASE("reliability: a link that goes silent without closing is noticed and replaced") {
    if (!slowTestsEnabled()) {
        MESSAGE("skipped: waits out the 30 s silence limit; set SWEEPPP_SLOW_TESTS=1");
        return;
    }
    registerReferenceFftBackend();
    registerBuiltinSdrDevices();
    TestNode node(testPort());
    REQUIRE_MESSAGE(node.opened(), node.opened().error().describe());
    ChaosProxy proxy(proxyPort(), testPort());
    REQUIRE(proxy.ok());

    auto watcher = watch(proxyPort());
    REQUIRE(watcher);
    REQUIRE(watcher->frames.waitForPass(10s, 88e6) != nullptr);

    // The bearer drops and nobody is told: both sockets stay open, and
    // nothing crosses. Only the silence gives it away.
    watcher->forgetNotices();
    proxy.setStalled(true);
    REQUIRE(watcher->sawNotice("lost", 50s));
    CHECK(node.server().running());

    proxy.setStalled(false);
    proxy.cut(); // the half-made connections of the retries in between
    REQUIRE(watcher->sawNotice("reconnected", 60s));
    watcher->frames.clear();
    CHECK(watcher->frames.waitForPass(15s, 88e6) != nullptr);
}

// ---- the node across a restart ---------------------------------------------------

TEST_CASE("reliability: a node that loses power comes back sweeping what it was sweeping") {
    registerReferenceFftBackend();
    registerBuiltinSdrDevices();
    const std::uint16_t port = testPort();
    const std::filesystem::path scratch = scratchDirectory("restart");
    const std::filesystem::path stateFile = scratch / "state" / "run.toml";
    const std::filesystem::path recordings = scratch / "recordings";

    const auto options = [&] {
        ServerOptions out = TestNode::defaults(port);
        out.stateFile = stateFile;
        out.recordDirectory = recordings;
        return out;
    };

    {
        TestNode node(options());
        REQUIRE_MESSAGE(node.opened(), node.opened().error().describe());
        auto watcher = watch(port);
        REQUIRE(watcher);
        REQUIRE(watcher->device->run(sweepOf(400e6, 450e6)));
        REQUIRE(watcher->frames.waitForPass(10s, 400e6) != nullptr);
        std::this_thread::sleep_for(500ms);
    }
    REQUIRE(std::filesystem::exists(stateFile));

    SUBCASE("it resumes the run it was given, not the one it was installed with") {
        ServerOptions second = options();
        second.initialRun.reset(); // as the service starts it: nothing on the command line
        TestNode node(std::move(second));
        REQUIRE_MESSAGE(node.opened(), node.opened().error().describe());
        CHECK(node.server().running());
        auto watcher = watch(port, "watch:");
        REQUIRE(watcher);
        CHECK(watcher->frames.waitForPass(10s, 400e6) != nullptr);
    }

    SUBCASE("everything it recorded reads back intact") {
        std::size_t files = 0;
        for (const auto& item : std::filesystem::directory_iterator(recordings)) {
            if (item.path().extension() != ".sweeps") {
                continue;
            }
            ++files;
            INFO(item.path().string());
            auto reader = session::SessionReader::open(item.path());
            REQUIRE(reader.has_value());
            CHECK((*reader)->verify().has_value());
        }
        CHECK(files >= 1);
    }

    SUBCASE("a state file damaged by the power cut does not keep the node down") {
        for (const std::string_view damage :
             {std::string_view{}, std::string_view{"[profile\nname = "},
              std::string_view{"\xff\xfe\x00\x00garbage", 11},
              std::string_view{"[sweep]\nsample_rate = \"fast\"\nsegments = 7\n"},
              std::string_view{"[sweep]\nsample_rate = nan\nrbw = -1.0\n[[sweep.segments]]\n"
                               "start = 5e9\nstop = 1e9\n"}}) {
            {
                std::ofstream out(stateFile, std::ios::binary | std::ios::trunc);
                out.write(damage.data(), static_cast<std::streamsize>(damage.size()));
            }
            INFO("state file: ", std::string(damage));
            ServerOptions second = options();
            second.initialRun.reset();
            TestNode node(std::move(second));
            // Up and answering, whatever it decided to sweep: an operator can
            // then set it right from the desktop, which a node that refuses to
            // start does not allow.
            REQUIRE_MESSAGE(node.opened(), node.opened().error().describe());
            // And sweeping, not waiting to be told to: nobody may be there to.
            CHECK(node.server().running());
            CHECK(nodeStillServes(port));
        }
    }

    SUBCASE("a recording directory it cannot write to does not stop the sweep") {
        // A file where the directory should be: the disk that did not mount.
        const std::filesystem::path blocked = scratch / "not-a-directory";
        {
            std::ofstream(blocked) << "x";
        }
        ServerOptions second = options();
        second.recordDirectory = blocked / "recordings";
        TestNode node(std::move(second));
        REQUIRE_MESSAGE(node.opened(), node.opened().error().describe());
        CHECK(nodeStillServes(port));
    }

    std::error_code ec;
    std::filesystem::remove_all(scratch, ec);
}

// ---- the radio ---------------------------------------------------------------------

TEST_CASE("reliability: the watchdog reopens a radio that stops delivering") {
    registerReferenceFftBackend();
    registerBuiltinSdrDevices();
    FlakyRadioControl& radio = registerFlakyRadio();
    const std::uint16_t port = testPort();

    ServerOptions options = TestNode::defaults(port);
    options.deviceSpecifier = "flaky";
    options.watchdogSeconds = 1.0;

    SUBCASE("a stall a reopen cures is cured, and the clients are told") {
        TestNode node(std::move(options));
        REQUIRE_MESSAGE(node.opened(), node.opened().error().describe());
        auto watcher = watch(port);
        REQUIRE(watcher);
        REQUIRE(watcher->frames.waitForPass(10s, 88e6) != nullptr);
        const int opensBefore = radio.opens.load();

        radio.stalled.store(true);
        REQUIRE(watcher->sawNotice("restarting the radio", 10s));
        REQUIRE(watcher->sawNotice("sweeping again", 10s));
        CHECK(radio.opens.load() == opensBefore + 1);
        CHECK_FALSE(node.server().watchdogTripped());
        CHECK_FALSE(node.returned());
        CHECK(node.server().running());

        // Samples flow again, and reach the desktop as measured levels.
        const std::uint64_t delivered = node.server().health().samplesDelivered;
        REQUIRE(waitUntil(5s, [&] { return node.server().health().samplesDelivered > delivered; }));
        watcher->frames.clear();
        const SpectrumFramePtr pass = watcher->frames.waitForPass(10s, 88e6);
        REQUIRE(pass != nullptr);
        CHECK(watcher->device->connected());

        // It can happen again an hour later and be cured again.
        std::this_thread::sleep_for(1500ms);
        radio.stalled.store(true);
        REQUIRE(waitUntil(10s, [&] { return radio.opens.load() == opensBefore + 2; }));
        CHECK_FALSE(node.server().watchdogTripped());
    }

    SUBCASE("a stall nothing cures ends the process, for the service manager to restart") {
        radio.reopenCures.store(false);
        TestNode node(std::move(options));
        REQUIRE_MESSAGE(node.opened(), node.opened().error().describe());
        auto watcher = watch(port);
        REQUIRE(watcher);
        radio.stalled.store(true);
        REQUIRE(waitUntil(30s, [&] { return node.returned(); }));
        CHECK(node.server().watchdogTripped());
        CHECK_FALSE(node.server().watchdogReason().empty());
        CHECK(watcher->sawNotice("restarting the node", 5s));
        radio.stalled.store(false);
    }

    SUBCASE("a radio gone from the bus ends the process at the first failed reopen") {
        TestNode node(std::move(options));
        REQUIRE_MESSAGE(node.opened(), node.opened().error().describe());
        radio.absent.store(true);
        radio.stalled.store(true);
        REQUIRE(waitUntil(15s, [&] { return node.returned(); }));
        CHECK(node.server().watchdogTripped());
        radio.absent.store(false);
        radio.stalled.store(false);
    }

    SUBCASE("a node whose radio is absent at start says so rather than starting blind") {
        radio.absent.store(true);
        TestNode node(std::move(options));
        CHECK_FALSE(node.opened());
        radio.absent.store(false);
    }
}

// ---- hours of ordinary use ---------------------------------------------------------

TEST_CASE("reliability: clients coming and going for hours leak nothing") {
    registerReferenceFftBackend();
    registerBuiltinSdrDevices();
    const std::uint16_t port = testPort();
    TestNode node(port);
    REQUIRE_MESSAGE(node.opened(), node.opened().error().describe());

    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> served{0};
    std::atomic<std::uint64_t> failed{0};

    const auto churn = [&](unsigned seed, bool asViewer) {
        std::mt19937 random(seed);
        while (!stop.load()) {
            switch (random() % 4) {
            case 0: {
                // A peer that dies without a word.
                RawPeer peer(port);
                if (peer.open()) {
                    (void)peer.hello("s3cret", asViewer ? "watch" : "control");
                    (void)peer.sendMessage(4, "op = \"attach\"");
                    peer.reset();
                }
                break;
            }
            default: {
                auto device = RemoteDevice::connect(
                    std::format("{}s3cret@127.0.0.1:{}", asViewer ? "watch:" : "", port));
                if (!device) {
                    failed.fetch_add(1);
                    break;
                }
                FrameBus bus;
                Collector frames;
                bus.subscribe(&frames);
                (*device)->setFrameSink(&bus);
                (void)(*device)->attach();
                std::this_thread::sleep_for(std::chrono::milliseconds(random() % 60));
                (*device)->setFrameSink(nullptr);
                served.fetch_add(1);
                break;
            }
            }
        }
    };

    const auto runFor = [&](double seconds) {
        stop.store(false);
        std::vector<std::thread> threads;
        threads.emplace_back(churn, 1U, false);
        threads.emplace_back(churn, 2U, true);
        threads.emplace_back(churn, 3U, true);
        threads.emplace_back(churn, 4U, true);
        std::this_thread::sleep_for(std::chrono::duration<double>(seconds));
        stop.store(true);
        for (std::thread& thread : threads) {
            thread.join();
        }
        // What the node still holds of them is reaped within a tick or two.
        std::this_thread::sleep_for(1500ms);
    };

    // Once round first, so that whatever is allocated once and kept -- thread
    // pools, logging -- is in the baseline rather than counted as a leak.
    runFor(1.0);
    const std::size_t descriptorsBefore = openDescriptors();
    const std::size_t threadsBefore = liveThreads();

    runFor(soakSeconds(4.0));

    const std::size_t descriptorsAfter = openDescriptors();
    const std::size_t threadsAfter = liveThreads();
    MESSAGE(served.load(), " clients served, ", failed.load(), " refused; descriptors ",
            descriptorsBefore, " -> ", descriptorsAfter, ", threads ", threadsBefore, " -> ",
            threadsAfter);
    CHECK(served.load() > 20);
    // A few either way is timing; growth with the number served is a leak.
    CHECK(descriptorsAfter <= descriptorsBefore + 4);
    CHECK(threadsAfter <= threadsBefore + 4);
    CHECK(node.server().running());
    CHECK(nodeStillServes(port));
}

TEST_CASE("reliability: a full house of viewers all follow the controller") {
    registerReferenceFftBackend();
    registerBuiltinSdrDevices();
    const std::uint16_t port = testPort();
    TestNode node(port);
    REQUIRE_MESSAGE(node.opened(), node.opened().error().describe());

    auto controller = watch(port);
    REQUIRE(controller);
    std::vector<std::unique_ptr<Watcher>> viewers;
    for (int i = 0; i < 8; ++i) {
        viewers.push_back(watch(port, "watch:"));
        REQUIRE(viewers.back());
    }
    // The ninth is refused, and politely.
    auto extra = RemoteDevice::connect(std::format("watch:s3cret@127.0.0.1:{}", port));
    CHECK_FALSE(extra);

    const double seconds = soakSeconds(0.0);
    const auto started = std::chrono::steady_clock::now();
    int rounds = 0;
    do {
        for (const double startHz : {400e6, 900e6, 88e6}) {
            INFO("round ", rounds, ", range from ", startHz);
            for (auto& viewer : viewers) {
                viewer->frames.clear();
            }
            REQUIRE(controller->device->run(sweepOf(startHz, startHz + 20e6)));
            for (std::size_t i = 0; i < viewers.size(); ++i) {
                INFO("viewer ", i);
                REQUIRE(viewers[i]->frames.waitForPass(15s, startHz) != nullptr);
                CHECK(viewers[i]->device->connected());
            }
        }
        ++rounds;
    } while (std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count() <
             seconds);
    CHECK(node.server().running());
    for (auto& viewer : viewers) {
        CHECK_FALSE(lostItsLink(*viewer->device));
    }
}

TEST_CASE("reliability: an operator changing everything at once never wedges the node") {
    registerReferenceFftBackend();
    registerBuiltinSdrDevices();
    const std::uint16_t port = testPort();
    TestNode node(port);
    REQUIRE_MESSAGE(node.opened(), node.opened().error().describe());

    auto watcher = watch(port);
    REQUIRE(watcher);
    std::mt19937 random(99);
    const double seconds = soakSeconds(4.0);
    const auto started = std::chrono::steady_clock::now();
    int changes = 0;
    while (std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count() <
           seconds) {
        switch (random() % 7) {
        case 0:
            (void)watcher->device->run(sweepOf(88e6, 108e6));
            break;
        case 1:
            (void)watcher->device->run(sweepOf(400e6 + 1e6 * (random() % 50), 470e6));
            break;
        case 2:
            watcher->device->stopRun();
            break;
        case 3:
            (void)watcher->device->setParameter("link_max_bins",
                                                SdrValue{std::int64_t{64} << (random() % 8)});
            break;
        case 4:
            watcher->device->setView(90e6 + 1e6 * (random() % 10), 101e6 + 1e6 * (random() % 5));
            break;
        case 5:
            (void)watcher->device->setParameter(
                "noise_floor", SdrValue{-100.0 + static_cast<double>(random() % 30)});
            break;
        default:
            // `detach` lets go of the frame sink too, as closing a view does.
            watcher->device->detach();
            watcher->device->setFrameSink(&watcher->bus);
            (void)watcher->device->attach();
            break;
        }
        ++changes;
        std::this_thread::sleep_for(std::chrono::milliseconds(random() % 30));
    }
    MESSAGE(changes, " changes in ", seconds, " s");

    // After all of it, an ordinary run gives an ordinary picture.
    watcher->device->setView(0.0, 0.0);
    watcher->frames.clear();
    REQUIRE(watcher->device->run(sweepOf(88e6, 108e6)));
    REQUIRE(watcher->frames.waitForPass(15s, 88e6) != nullptr);
    CHECK(node.server().running());
    CHECK(watcher->device->connected());
    CHECK_FALSE(lostItsLink(*watcher->device));
}
