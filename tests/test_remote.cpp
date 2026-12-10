// SPDX-FileCopyrightText: 2026 Sweep++ contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ReferenceFft.hpp"
#include "RemoteFixtures.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <doctest/doctest.h>
#include <mutex>
#include <sweeppp/core/Clock.hpp>
#include <sweeppp/pipeline/FrameBus.hpp>
#include <sweeppp/profile/Profile.hpp>
#include <sweeppp/remote/RemoteDevice.hpp>
#include <sweeppp/remote/RemoteProtocol.hpp>
#include <sweeppp/remote/RemoteServer.hpp>
#include <sweeppp/sdr/ISdrDevice.hpp>
#include <thread>
#include <unistd.h>

using namespace sweeppp;
using namespace sweeppp::remote;
using namespace sweeppp::testing;
using namespace std::chrono_literals;

TEST_CASE("remote: endpoints parse with and without port and token") {
    auto plain = parseEndpoint("node.local");
    REQUIRE(plain);
    CHECK(plain->host == "node.local");
    CHECK(plain->port == kDefaultPort);
    CHECK(plain->token.empty());

    auto full = parseEndpoint("tcp:s3cret@100.64.0.7:9000");
    REQUIRE(full);
    CHECK(full->host == "100.64.0.7");
    CHECK(full->port == 9000);
    CHECK(full->token == "s3cret");

    auto v6 = parseEndpoint("[fd7a::1]:7400");
    REQUIRE(v6);
    CHECK(v6->host == "fd7a::1");
    CHECK(v6->port == 7400);

    CHECK_FALSE(full->watch);

    auto watch = parseEndpoint("watch:s3cret@100.64.0.7");
    REQUIRE(watch);
    CHECK(watch->watch);
    CHECK(watch->host == "100.64.0.7");
    CHECK(watch->token == "s3cret");
    CHECK(parseEndpoint("watch:tcp:node.local")->watch);

    CHECK_FALSE(parseEndpoint(""));
    CHECK_FALSE(parseEndpoint("host:99999"));
    CHECK_FALSE(parseEndpoint("host:http"));
}

TEST_CASE("remote: a node with a token listens on the network, one without only to itself") {
    // Left out, the address follows the token.
    CHECK(resolveListenAddress("", "s3cret") == "0.0.0.0");
    CHECK(resolveListenAddress("", "") == "127.0.0.1");
    // Given, it is used as it is, token or none.
    CHECK(resolveListenAddress("127.0.0.1", "s3cret") == "127.0.0.1");
    CHECK(resolveListenAddress("100.101.102.103", "s3cret") == "100.101.102.103");
    CHECK(resolveListenAddress("0.0.0.0", "") == "0.0.0.0");
    CHECK(resolveListenAddress("::1", "") == "::1");
}

TEST_CASE("remote: reduction keeps the peak of each group and skips unmeasured bins") {
    SpectrumFrame frame;
    frame.startHz = 100.0;
    frame.binWidthHz = 1.0;
    frame.binsDbfs = {-90, -80, -95, -90, kUnmeasuredDbfs, kUnmeasuredDbfs, -70, -99};

    const Reduced reduced = reduce(frame, 4);
    REQUIRE(reduced.levels.size() == 4);
    CHECK(reduced.binWidthHz == doctest::Approx(2.0));
    CHECK(reduced.startHz == doctest::Approx(100.0));
    CHECK(reduced.levels[0] == doctest::Approx(-80.0F));
    CHECK(reduced.levels[1] == doctest::Approx(-90.0F));
    CHECK_FALSE(measured(reduced.levels[2]));
    CHECK(reduced.levels[3] == doctest::Approx(-70.0F));

    const Reduced cropped = reduce(frame, 0, 102.0, 104.0);
    REQUIRE(cropped.levels.size() == 2);
    CHECK(cropped.startHz == doctest::Approx(102.0));
    CHECK(cropped.levels[0] == doctest::Approx(-95.0F));
}

TEST_CASE("remote: frames survive encoding, compressed or not, keyframe or patch") {
    std::vector<float> levels;
    for (int i = 0; i < 2000; ++i) {
        levels.push_back(-100.0F + static_cast<float>(i % 7) + (i == 1234 ? 60.0F : 0.0F));
    }
    levels[10] = kUnmeasuredDbfs;

    QuantisedFrame frame;
    frame.configGeneration = 3;
    frame.sequence = 42;
    frame.sweepPass = 7;
    frame.passComplete = true;
    frame.startHz = 88e6;
    frame.binWidthHz = 10e3;
    frame.originDb = chooseOrigin(levels);
    frame.gridBins = static_cast<std::uint32_t>(levels.size());
    quantise(levels, frame.originDb, frame.levels);

    for (const bool compress : {false, true}) {
        auto decoded = decodeFrame(encodeFrame(frame, compress));
        REQUIRE(decoded);
        CHECK(decoded->levels == frame.levels);
        CHECK(decoded->sequence == 42);
        CHECK(decoded->passComplete);
        CHECK(decoded->keyframe);
        CHECK(decoded->startHz == doctest::Approx(88e6));
    }

    // Half a dB of quantisation, and the peak is not clipped.
    CHECK(sweeps::dequantiseDb(frame.levels[1234], frame.originDb) ==
          doctest::Approx(levels[1234]).epsilon(0.01));
    CHECK_FALSE(sweeps::isMeasured(frame.levels[10]));

    QuantisedFrame patch = frame;
    patch.keyframe = false;
    patch.patchOffset = 100;
    patch.levels.assign(frame.levels.begin() + 100, frame.levels.begin() + 150);
    auto decoded = decodeFrame(encodeFrame(patch, true));
    REQUIRE(decoded);
    CHECK_FALSE(decoded->keyframe);
    CHECK(decoded->patchOffset == 100);
    CHECK(decoded->levels.size() == 50);

    // A patch that claims to reach past its grid is refused, not applied.
    patch.patchOffset = 1990;
    CHECK_FALSE(decodeFrame(encodeFrame(patch, false)));
}

TEST_CASE("remote: the level scale of a frame leaves room for the levels to move") {
    // A noise floor around -50 dBFS with one strong signal: what a zoom
    // window on a quiet band holds.
    std::vector<float> levels;
    for (int i = 0; i < 43; ++i) {
        levels.push_back(-50.0F - static_cast<float>(i % 7));
    }
    levels[20] = -13.0F;
    levels[5] = kUnmeasuredDbfs;

    const float origin = chooseOrigin(levels);
    CHECK(fitsOrigin(levels, origin));

    // The floor drops 20 dB before the next keyframe -- fewer captures
    // averaged at each step, an antenna pulled -- and the signal rises 20.
    // Each bin is still told from its neighbour: with a dB of room under the
    // lowest level, as there was, all of this floor became one flat line.
    std::vector<float> moved = levels;
    for (float& level : moved) {
        if (measured(level)) {
            level += level > -40.0F ? 20.0F : -20.0F;
        }
    }
    CHECK(fitsOrigin(moved, origin));
    std::vector<std::uint8_t> bytes;
    quantise(moved, origin, bytes);
    for (std::size_t i = 0; i < moved.size(); ++i) {
        if (measured(moved[i])) {
            CHECK(sweeps::dequantiseDb(bytes[i], origin) ==
                  doctest::Approx(moved[i]).epsilon(0.01));
        }
    }
    CHECK_FALSE(sweeps::isMeasured(bytes[5]));

    // Further than the scale reaches, either way, is noticed, so the node
    // sends a keyframe with a scale of its own instead of a patch.
    std::vector<float> fallen = levels;
    fallen[3] = origin - 4.0F;
    CHECK_FALSE(fitsOrigin(fallen, origin));
    std::vector<float> risen = levels;
    risen[3] = origin + static_cast<float>(sweeps::kQuantSpanDb) + 4.0F;
    CHECK_FALSE(fitsOrigin(risen, origin));
    // What was never measured is not a level and is on every scale.
    CHECK(fitsOrigin(std::vector<float>(8, kUnmeasuredDbfs), origin));

    // Levels wider apart than the encoding spans: the peak is kept.
    std::vector<float> wide{-170.0F, -100.0F, -5.0F};
    const float wideOrigin = chooseOrigin(wide);
    quantise(wide, wideOrigin, bytes);
    CHECK(sweeps::dequantiseDb(bytes[2], wideOrigin) == doctest::Approx(-5.0).epsilon(0.01));
    CHECK_FALSE(fitsOrigin(wide, wideOrigin));
}

TEST_CASE("remote: a profile round-trips through a table") {
    Profile profile;
    profile.name = "field";
    profile.sweeping = true;
    profile.sweepPlan.segments = {SweepSegment{.startHz = 430e6, .stopHz = 440e6}};
    profile.sweepPlan.sampleRate = 10e6;
    profile.pipeline.averageCount = 4;
    profile.corrections.flatten = true;
    profile.deviceParameters.emplace_back("lna_gain", SdrValue{std::int64_t{24}});

    auto back = Profile::fromTable(profile.toTable(), "x", "test");
    REQUIRE(back);
    REQUIRE(back->sweepPlan.segments.size() == 1);
    CHECK(back->sweepPlan.segments[0].startHz == doctest::Approx(430e6));
    CHECK(back->sweepPlan.sampleRate == doctest::Approx(10e6));
    CHECK(back->pipeline.averageCount == 4);
    CHECK(back->corrections.flatten);
    REQUIRE(back->deviceParameters.size() == 1);
    CHECK(asInt(back->deviceParameters[0].second) == 24);
}

namespace {

TEST_CASE("remote: resampling keeps peaks both ways and overlays only what it covers") {
    // Down: 8 bins onto 4, each the higher of its pair.
    const std::vector<float> fine{-90, -80, -95, -94, -60, -99, -91, -92};
    std::vector<float> coarse(4, 0.0F);
    resamplePeak(0.0, 1.0, fine.data(), fine.size(), 0.0, 2.0, coarse.data(), coarse.size(), false);
    CHECK(coarse == std::vector<float>{-80, -94, -60, -91});

    // Up: 4 bins onto 8, each repeated.
    std::vector<float> up(8, 0.0F);
    resamplePeak(0.0, 2.0, coarse.data(), coarse.size(), 0.0, 1.0, up.data(), up.size(), false);
    CHECK(up == std::vector<float>{-80, -80, -94, -94, -60, -60, -91, -91});

    // Overlay: a 2-bin detail over bins 2..3 of 8 replaces just those.
    const std::vector<float> detail{-10, -20};
    resamplePeak(2.0, 1.0, detail.data(), detail.size(), 0.0, 1.0, up.data(), up.size(), true);
    CHECK(up == std::vector<float>{-80, -80, -10, -20, -60, -60, -91, -91});
}

TEST_CASE("remote: detail flags and the source bin width cross the wire") {
    QuantisedFrame frame;
    frame.startHz = 1e9;
    frame.binWidthHz = 50e3;
    frame.sourceBinWidthHz = 12.5e3;
    frame.gridBins = 3;
    frame.levels = {10, 20, 30};
    frame.detail = true;
    auto decoded = decodeFrame(encodeFrame(frame, false));
    REQUIRE(decoded);
    CHECK(decoded->detail);
    CHECK_FALSE(decoded->hasDetail);
    CHECK(decoded->sourceBinWidthHz == doctest::Approx(12.5e3));

    frame.detail = false;
    frame.hasDetail = true;
    decoded = decodeFrame(encodeFrame(frame, false));
    REQUIRE(decoded);
    CHECK_FALSE(decoded->detail);
    CHECK(decoded->hasDetail);
    // No window named, as from a node that knows of one: the first.
    CHECK(decoded->detailMask == 1);
}

TEST_CASE("remote: a frame says which zoom window it is, and which windows go with it") {
    QuantisedFrame frame;
    frame.startHz = 1e9;
    frame.binWidthHz = 50e3;
    frame.gridBins = 3;
    frame.levels = {10, 20, 30};

    frame.detail = true;
    for (std::uint8_t index = 0; index < kMaxDetailWindows; ++index) {
        frame.detailIndex = index;
        for (const bool compress : {false, true}) {
            auto decoded = decodeFrame(encodeFrame(frame, compress));
            REQUIRE(decoded);
            CHECK(decoded->detail);
            CHECK(decoded->detailIndex == index);
            CHECK(decoded->levels == frame.levels);
        }
    }

    frame.detail = false;
    frame.detailIndex = 0;
    frame.hasDetail = true;
    for (const std::uint8_t mask : {0b0001, 0b0101, 0b1010, 0b1111}) {
        frame.detailMask = mask;
        auto decoded = decodeFrame(encodeFrame(frame, false));
        REQUIRE(decoded);
        CHECK(decoded->hasDetail);
        CHECK(decoded->detailMask == mask);
        CHECK(decoded->keyframe);
    }

    // Neither means anything on a frame that is neither, and nothing leaks
    // into the flags the rest of the frame is read by.
    frame.hasDetail = false;
    frame.detailMask = 0b1111;
    frame.passComplete = true;
    auto plain = decodeFrame(encodeFrame(frame, false));
    REQUIRE(plain);
    CHECK_FALSE(plain->hasDetail);
    CHECK_FALSE(plain->detail);
    CHECK(plain->detailMask == 0);
    CHECK(plain->passComplete);
}

TEST_CASE("remote: panel ranges become at most four windows, nearest joined first") {
    using Views = std::vector<ViewWindow>;

    CHECK(mergeViews({}).empty());
    // Not windows: empty, backwards, or not numbers.
    CHECK(mergeViews({{0.0, 0.0}, {5e6, 4e6}, {std::nan(""), 1e6}, {1e6, HUGE_VAL}}).empty());

    // In frequency order, whatever order the panels are in.
    CHECK(mergeViews({{900e6, 950e6}, {100e6, 110e6}}) == Views{{100e6, 110e6}, {900e6, 950e6}});

    // Overlapping, touching and nested ranges are one window.
    CHECK(mergeViews({{100e6, 120e6}, {110e6, 130e6}}) == Views{{100e6, 130e6}});
    CHECK(mergeViews({{100e6, 120e6}, {120e6, 130e6}}) == Views{{100e6, 130e6}});
    CHECK(mergeViews({{100e6, 200e6}, {120e6, 130e6}}) == Views{{100e6, 200e6}});
    CHECK(mergeViews({{100e6, 110e6}, {100e6, 110e6}}) == Views{{100e6, 110e6}});

    // Four fit as they are.
    const Views four{{100e6, 110e6}, {200e6, 210e6}, {300e6, 310e6}, {400e6, 410e6}};
    CHECK(mergeViews(four) == four);

    // A fifth: the two with the least between them are joined, here the pair
    // 5 MHz apart, and the rest are left alone.
    CHECK(mergeViews(
              {{100e6, 110e6}, {200e6, 210e6}, {215e6, 220e6}, {300e6, 310e6}, {400e6, 410e6}}) ==
          Views{{100e6, 110e6}, {200e6, 220e6}, {300e6, 310e6}, {400e6, 410e6}});

    // Many more than fit still come out as four, covering every one.
    Views many;
    for (int i = 0; i < 40; ++i) {
        many.push_back({1e9 + i * 10e6, 1e9 + i * 10e6 + 1e6});
    }
    const Views merged = mergeViews(many);
    CHECK(merged.size() == kMaxDetailWindows);
    for (const ViewWindow& view : many) {
        CHECK(std::ranges::any_of(merged, [&](const ViewWindow& window) {
            return window.fromHz <= view.fromHz && window.toHz >= view.toHz;
        }));
    }
    for (std::size_t i = 1; i < merged.size(); ++i) {
        CHECK(merged[i].fromHz > merged[i - 1].toHz);
    }

    // A limit of one is the range covering everything, which is what a node
    // from before several windows is sent.
    CHECK(mergeViews(four, 1) == Views{{100e6, 410e6}});
}

TEST_CASE("remote: saved settings of another radio are skipped, not forced on this one") {
    registerBuiltinSdrDevices();
    auto device = SdrDeviceManager::instance().openSpecifier("synthetic");
    REQUIRE(device);
    // `lna_gain` is a HackRF setting; the synthetic radio has `noise_floor`.
    const std::vector<std::pair<std::string, SdrValue>> saved{
        {"lna_gain", SdrValue{24.0}},
        {"noise_floor", SdrValue{-90.0}},
    };
    CHECK(applyDeviceParameters(**device, saved, "test") == 1);
    const auto floor = (*device)->getParameter("noise_floor");
    REQUIRE(floor);
    CHECK(asDouble(*floor) == doctest::Approx(-90.0));
}

} // namespace

TEST_CASE("remote: a node streams its sweep to a client, end to end") {
    registerReferenceFftBackend();
    registerBuiltinSdrDevices();

    const std::uint16_t port = testPort();
    // A few milliseconds at each step. With none, a pass takes 3 ms, and a
    // machine short of CPU (a sanitizer build on a shared runner) keeps up by
    // skipping the same later steps of every pass: part of the range is then
    // never measured, however long the test waits, and the checks below on
    // what is measured have nothing to look at.
    remote::ServerOptions options = TestNode::defaults(port);
    options.initialRun->sweepPlan.dwellSeconds = 0.005;
    TestNode node(std::move(options));
    REQUIRE_MESSAGE(node.opened(), node.opened().error().describe());
    CHECK(node.server().running());

    SUBCASE("a wrong token is refused at open") {
        auto refused = RemoteDevice::connect(std::format("wrong@127.0.0.1:{}", port));
        REQUIRE_FALSE(refused);
        CHECK(refused.error().code() == ErrorCode::PermissionDenied);
    }

    SUBCASE("frames arrive, describe the node's range, and follow a new run") {
        auto device = RemoteDevice::connect(std::format("s3cret@127.0.0.1:{}", port));
        REQUIRE_MESSAGE(device, device.error().describe());
        CHECK((*device)->info().driver == "remote");
        CHECK((*device)->info().maxFrequencyHz > 1e9);
        CHECK_FALSE((*device)->parameters().empty());
        CHECK((*device)->nodeRunning());

        FrameBus bus;
        Collector collector;
        bus.subscribe(&collector);
        (*device)->setFrameSink(&bus);
        (*device)->setParameter("link_max_fps", SdrValue{20.0}).value();
        REQUIRE((*device)->attach());

        // A pass with levels in it. The first few of a run can be empty, and
        // under a sanitizer, where the reference DFT is slower still, most are.
        SpectrumFramePtr pass;
        REQUIRE(waitUntil(30s, [&] {
            pass = collector.waitForPass(8s, 88e6);
            if (pass != nullptr && std::ranges::count_if(pass->binsDbfs, measured) > 0) {
                return true;
            }
            collector.clear();
            return false;
        }));
        REQUIRE(pass != nullptr);
        CHECK(pass->startHz == doctest::Approx(88e6).epsilon(0.02));
        CHECK(pass->stopHz() == doctest::Approx(108e6).epsilon(0.02));
        CHECK(pass->binCount() <= 131072);
        const auto measuredBins = std::ranges::count_if(pass->binsDbfs, measured);
        // The suite's reference DFT is too slow to cover every step of a fast
        // synthetic sweep, so coverage here is partial by design; what is
        // checked is that measured levels made it across the link.
        CHECK(measuredBins > 0);

        // Zooming in: with the link limited to fewer bins than the node has,
        // the overview is coarser than the spectrum; a view brings the node's
        // own bins for that window. The published grid stays the same size.
        (*device)->setParameter("link_max_bins", SdrValue{std::int64_t{128}}).value();
        std::this_thread::sleep_for(1s);
        // Counted over as many passes as it takes for every bin of the window
        // to have been measured once, not in one pass: on a starved machine (a
        // sanitizer build on a shared runner) the pipeline skips steps to keep
        // up, a single pass has holes in it, and two passes with holes cannot
        // be compared.
        std::size_t gridBins = 0;
        const auto detailIn = [&](double lowHz, double highHz) {
            std::vector<float> seen;
            double startHz = 0.0;
            double binWidthHz = 0.0;
            collector.clear();
            (void)waitUntil(40s, [&] {
                const SpectrumFramePtr next = collector.waitForPass(8s, 88e6);
                collector.clear();
                if (next == nullptr) {
                    return false;
                }
                if (seen.size() != next->binsDbfs.size()) {
                    seen.assign(next->binsDbfs.size(), kUnmeasuredDbfs);
                    startHz = next->startHz;
                    binWidthHz = next->binWidthHz;
                }
                bool complete = true;
                for (std::size_t i = 0; i < seen.size(); ++i) {
                    if (measured(next->binsDbfs[i])) {
                        seen[i] = next->binsDbfs[i];
                    }
                    const double hz = startHz + binWidthHz * static_cast<double>(i);
                    complete = complete && (hz < lowHz || hz >= highHz || measured(seen[i]));
                }
                return complete;
            });
            gridBins = seen.size();
            int distinct = 0;
            for (std::size_t i = 1; i < seen.size(); ++i) {
                const double hz = startHz + binWidthHz * static_cast<double>(i);
                if (hz >= lowHz && hz < highHz && seen[i] != seen[i - 1]) {
                    ++distinct;
                }
            }
            return distinct;
        };
        // The window is at the bottom of the range because that is the part a
        // starved pipeline still measures: short of CPU it keeps the first
        // steps of each pass and skips the rest.
        const double lowHz = 88.5e6;
        const double highHz = 91.5e6;
        // And two narrower windows inside it with a gap between, for the
        // check on several windows further down.
        const int firstBefore = detailIn(88.3e6, 89.7e6);
        const int gapBefore = detailIn(89.8e6, 90.2e6);
        const int secondBefore = detailIn(90.3e6, 91.7e6);
        const int before = detailIn(lowHz, highHz);
        const std::size_t coarseBins = gridBins;
        REQUIRE(before > 0);
        (*device)->setView(lowHz, highHz);
        std::this_thread::sleep_for(1500ms);
        const int after = detailIn(lowHz, highHz);
        INFO("distinct neighbours in the window: before ", before, ", after ", after);
        CHECK(after > before * 2);
        CHECK(gridBins == coarseBins);

        // Two panels on two parts of the span: each gets the node's own bins,
        // and what lies between them stays as coarse as the overview.
        REQUIRE(firstBefore > 0);
        REQUIRE(secondBefore > 0);
        (*device)->setViews({{90.3e6, 91.7e6}, {88.3e6, 89.7e6}});
        std::this_thread::sleep_for(1500ms);
        const int firstAfter = detailIn(88.3e6, 89.7e6);
        const int secondAfter = detailIn(90.3e6, 91.7e6);
        const int gapAfter = detailIn(89.8e6, 90.2e6);
        INFO("first ", firstBefore, " -> ", firstAfter, ", second ", secondBefore, " -> ",
             secondAfter, ", between ", gapBefore, " -> ", gapAfter);
        // By half as much again at least. The overview here has a third of
        // the node's bins, and neighbouring bins of noise are sometimes equal
        // at half a decibel a step, so the count is not a clean three times.
        CHECK(firstAfter * 2 > firstBefore * 3);
        CHECK(secondAfter * 2 > secondBefore * 3);
        CHECK(gapAfter <= gapBefore + 1);
        CHECK(gridBins == coarseBins);
        (*device)->setView(0.0, 0.0);

        // A new run moves the node, and the stream with it.
        Profile run;
        run.sweeping = true;
        run.sweepPlan.segments = {SweepSegment{.startHz = 400e6, .stopHz = 450e6}};
        run.sweepPlan.sampleRate = 20e6;
        REQUIRE((*device)->run(run));
        const SpectrumFramePtr moved = collector.waitForPass(8s, 400e6);
        REQUIRE(moved != nullptr);
        CHECK(moved->startHz == doctest::Approx(400e6).epsilon(0.02));

        // Detaching leaves the node sweeping.
        (*device)->detach();
        std::this_thread::sleep_for(200ms);
        CHECK(node.server().running());

        (*device)->stopRun();
        std::this_thread::sleep_for(300ms);
        CHECK_FALSE(node.server().running());
        (*device)->setFrameSink(nullptr);
    }
}

TEST_CASE("remote: one controller drives a node while viewers watch it read-only") {
    registerReferenceFftBackend();
    registerBuiltinSdrDevices();

    const std::uint16_t port = testPort();

    SUBCASE("a viewer joins without displacing the controller, and can change nothing") {
        TestNode node(port);
        REQUIRE_MESSAGE(node.opened(), node.opened().error().describe());

        auto controller = RemoteDevice::connect(std::format("s3cret@127.0.0.1:{}", port));
        REQUIRE_MESSAGE(controller, controller.error().describe());
        CHECK_FALSE((*controller)->readOnly());

        auto viewer = RemoteDevice::connect(std::format("watch:s3cret@127.0.0.1:{}", port));
        REQUIRE_MESSAGE(viewer, viewer.error().describe());
        CHECK((*viewer)->readOnly());
        auto second = RemoteDevice::connect(std::format("watch:s3cret@127.0.0.1:{}", port));
        REQUIRE_MESSAGE(second, second.error().describe());

        FrameBus bus;
        Collector collector;
        bus.subscribe(&collector);
        (*viewer)->setFrameSink(&bus);
        // Its own stream is the viewer's to set; the radio is not.
        CHECK((*viewer)->setParameter("link_max_fps", SdrValue{20.0}));
        const std::span<const SdrParameter> parameters = (*viewer)->parameters();
        const auto radioSetting = std::ranges::find_if(parameters, [](const SdrParameter& p) {
            return !p.key.starts_with("link_") && p.key != "sample_rate";
        });
        REQUIRE(radioSetting != parameters.end());
        CHECK(radioSetting->readOnly);
        const Status refused =
            (*viewer)->setParameter(radioSetting->key, radioSetting->defaultValue);
        REQUIRE_FALSE(refused);
        CHECK(refused.error().code() == ErrorCode::PermissionDenied);

        // A run asked for by a viewer only attaches it: the node stays on 88 MHz.
        Profile elsewhere;
        elsewhere.sweeping = true;
        elsewhere.sweepPlan.segments = {SweepSegment{.startHz = 900e6, .stopHz = 950e6}};
        elsewhere.sweepPlan.sampleRate = 20e6;
        REQUIRE((*viewer)->run(elsewhere));
        const SpectrumFramePtr watched = collector.waitForPass(8s, 88e6);
        REQUIRE(watched != nullptr);
        CHECK(collector.waitForPass(500ms, 900e6) == nullptr);

        // The controller was not dropped by either viewer arriving.
        std::this_thread::sleep_for(300ms);
        CHECK((*controller)->connected());
        CHECK_FALSE(lostItsLink(**controller));

        // What the controller does, the viewer is told and shown.
        const std::uint64_t serialBefore = (*viewer)->stateSerial();
        Profile run;
        run.sweeping = true;
        run.sweepPlan.segments = {SweepSegment{.startHz = 400e6, .stopHz = 450e6}};
        run.sweepPlan.sampleRate = 20e6;
        REQUIRE((*controller)->run(run));
        const SpectrumFramePtr moved = collector.waitForPass(8s, 400e6);
        REQUIRE(moved != nullptr);
        // The frames and the State telling of the change come separately, in
        // either order.
        CHECK(waitUntil(10s, [&] { return (*viewer)->stateSerial() != serialBefore; }));
        const std::optional<Profile> told = (*viewer)->nodeProfile();
        REQUIRE(told);
        REQUIRE_FALSE(told->sweepPlan.segments.empty());
        CHECK(told->sweepPlan.segments.front().startHz == doctest::Approx(400e6).epsilon(0.02));

        // A viewer's Stop ends its own stream, not the node's run.
        (*viewer)->stopRun();
        std::this_thread::sleep_for(300ms);
        CHECK(node.server().running());

        // A new controller leaves the viewers where they are.
        controller->reset();
        auto usurper = RemoteDevice::connect(std::format("s3cret@127.0.0.1:{}", port));
        REQUIRE_MESSAGE(usurper, usurper.error().describe());
        std::this_thread::sleep_for(300ms);
        CHECK((*second)->connected());
        CHECK_FALSE(lostItsLink(**second));

        // And the controller's Stop is still a stop.
        (*usurper)->stopRun();
        std::this_thread::sleep_for(300ms);
        CHECK_FALSE(node.server().running());
        (*viewer)->setFrameSink(nullptr);
    }

    SUBCASE("a second controller takes control, and the first watches from then on") {
        std::optional<TestNode> node(std::in_place, port);
        REQUIRE_MESSAGE(node->opened(), node->opened().error().describe());

        auto first = RemoteDevice::connect(std::format("s3cret@127.0.0.1:{}", port));
        REQUIRE_MESSAGE(first, first.error().describe());
        CHECK_FALSE((*first)->readOnly());
        (void)(*first)->takeNotices();

        auto second = RemoteDevice::connect(std::format("s3cret@127.0.0.1:{}", port));
        REQUIRE_MESSAGE(second, second.error().describe());
        CHECK_FALSE((*second)->readOnly());

        // The first is told, and is neither dropped nor left in control.
        REQUIRE(waitUntil(5s, [&] { return (*first)->readOnly(); }));
        CHECK((*first)->connected());
        bool told = false;
        bool lost = false;
        REQUIRE(waitUntil(3s, [&] {
            for (const auto& [level, message] : (*first)->takeNotices()) {
                told = told || message.contains("took control");
                lost = lost || message.contains("lost");
            }
            return told;
        }));
        CHECK_FALSE(lost);
        const std::span<const SdrParameter> parameters = (*first)->parameters();
        const auto radioSetting = std::ranges::find_if(parameters, [](const SdrParameter& p) {
            return !p.key.starts_with("link_") && p.key != "sample_rate";
        });
        REQUIRE(radioSetting != parameters.end());
        CHECK(radioSetting->readOnly);

        // Its Stop no longer stops the node, and the second's control holds:
        // nothing hands the node back while both stay open.
        (*first)->stopRun();
        std::this_thread::sleep_for(1500ms);
        CHECK(node->server().running());
        CHECK((*second)->connected());
        CHECK_FALSE((*second)->readOnly());
        CHECK_FALSE(lostItsLink(**second));

        // Across a lost link too. The node restarts, both reconnect, and the
        // first comes back as the viewer it was made.
        node.reset();
        REQUIRE(waitUntil(5s, [&] { return !(*first)->connected() && !(*second)->connected(); }));
        node.emplace(port);
        REQUIRE_MESSAGE(node->opened(), node->opened().error().describe());
        REQUIRE(waitUntil(20s, [&] { return (*first)->connected() && (*second)->connected(); }));
        std::this_thread::sleep_for(1500ms);
        CHECK((*first)->connected());
        CHECK((*first)->readOnly());
        CHECK((*second)->connected());
        CHECK_FALSE((*second)->readOnly());
    }

    SUBCASE("a node that takes no viewers shows a displaced controller out for good") {
        TestNode node(port, {}, 0);
        REQUIRE_MESSAGE(node.opened(), node.opened().error().describe());

        auto first = RemoteDevice::connect(std::format("s3cret@127.0.0.1:{}", port));
        REQUIRE_MESSAGE(first, first.error().describe());
        auto second = RemoteDevice::connect(std::format("s3cret@127.0.0.1:{}", port));
        REQUIRE_MESSAGE(second, second.error().describe());

        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while ((*first)->connected() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(20ms);
        }
        REQUIRE_FALSE((*first)->connected());
        bool refused = false;
        for (const auto& [level, message] : (*first)->takeNotices()) {
            refused = refused || message.contains("took control");
        }
        CHECK(refused);

        // It does not come back and take the node from the second.
        std::this_thread::sleep_for(3s);
        CHECK_FALSE((*first)->connected());
        CHECK((*second)->connected());
        CHECK_FALSE((*second)->readOnly());
        CHECK_FALSE(lostItsLink(**second));
    }

    SUBCASE("the watch token makes a viewer of whoever presents it") {
        TestNode node(port, "look-only", 1);
        REQUIRE_MESSAGE(node.opened(), node.opened().error().describe());

        // Asked for nothing in particular, and so for control; given watch.
        auto viewer = RemoteDevice::connect(std::format("look-only@127.0.0.1:{}", port));
        REQUIRE_MESSAGE(viewer, viewer.error().describe());
        CHECK((*viewer)->readOnly());
        (*viewer)->stopRun();
        std::this_thread::sleep_for(300ms);
        CHECK(node.server().running());

        // One viewer was this node's limit.
        auto oneTooMany = RemoteDevice::connect(std::format("watch:s3cret@127.0.0.1:{}", port));
        REQUIRE_FALSE(oneTooMany);
        CHECK(oneTooMany.error().code() == ErrorCode::PermissionDenied);

        // The node's own token still controls.
        auto controller = RemoteDevice::connect(std::format("s3cret@127.0.0.1:{}", port));
        REQUIRE_MESSAGE(controller, controller.error().describe());
        CHECK_FALSE((*controller)->readOnly());
    }
}
