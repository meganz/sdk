/**
 * (c) 2026 by MEGA Privacy Kft, Csomad, Hungary
 *
 * This file is part of the MEGA SDK - Client Access Engine.
 *
 * SDK-6775 — unit cells for the pure policy of restored (pinned) websocket
 * uploads (mega/transfer/ws/ws_restore_policy.h):
 *   - U8  ackStallWatchdogApplies: the watchdog mode of a pool;
 *   - U9  pinnedStallWindow (window rows), the rate estimators, and both together on slow links;
 *     U9e-U9i the connections left from a stall fire (connLeftFromStallFire,
 *     pinnedConnStallWindow, PinnedStallState::noteFire);
 *   - U10 connIsAckStalled: the per-connection rule of class pools; U10b/U10c the pool gate's
 *     stall clock (from the staging of the oldest chunk in flight) and fresh-clock stamps;
 *   - U11 silentEpisodeStep / sendBlockedForEpisode: silent-stall episodes, blocked sends and the
 *     invalidation;
 *   - U13 releaseGraceDs / unhonouredReleaseDue: releasing the turn of an unhonoured fire;
 *   - U14 pinnedPoolRetireDue / pinnedPoolBumpExempt: retiring a finished pinned pool;
 *   - U15 forceReconnectStillDue: a fire the connection has outlived closes nothing;
 *   - U16 pollOverrunIsFreeze / afterFreezeForEpisode: process freezes are no silent episode;
 *   - U17 armedInvalidationStep: the third episode's invalidation waits for its fire to be
 *     carried out; connOwnersHeldForEpisode and unhonouredScanApplies: the facts beside it;
 *   - U18 sendStuckYieldDue: a holder stuck inside a send with no progress gives its turn away.
 * Every cell asserts the final behaviour of the fix.
 */

#include "mega/transfer/ws/ws_restore_policy.h"

#ifndef NDEBUG
#include "mega/wsupload.h" // UploadEngine::urlHashForTesting
#endif

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#ifdef MEGA_USE_WSUPLOAD

// ::mega:: prefixes throughout: under C++20 a bare `mega::` combined with a
// `using namespace std;` in a translation unit resolves ambiguously against
// std::mega (SI prefix helpers).
using ::mega::dstime;
using ::mega::ws::ackStallWatchdogApplies;
using ::mega::ws::afterFreezeForEpisode;
using ::mega::ws::ArmedInvalidationAction;
using ::mega::ws::armedInvalidationCancelName;
using ::mega::ws::ArmedInvalidationFacts;
using ::mega::ws::armedInvalidationStep;
using ::mega::ws::classIndexForSize;
using ::mega::ws::connIsAckStalled;
using ::mega::ws::connLeftFromStallFire;
using ::mega::ws::connOwnersHeldForEpisode;
using ::mega::ws::ConnStallFacts;
using ::mega::ws::creditRateBps;
using ::mega::ws::CreditSample;
using ::mega::ws::EngineRateTracker;
using ::mega::ws::EpisodeEvent;
using ::mega::ws::EpisodeFacts;
using ::mega::ws::EpisodeState;
using ::mega::ws::forceReconnectStillDue;
using ::mega::ws::HonourFacts;
using ::mega::ws::kPinK;
using ::mega::ws::kPinnedRetireGraceDs;
using ::mega::ws::kPinRateFloorBps;
using ::mega::ws::kPinWindowMaxDs;
using ::mega::ws::kPollFreezeDs;
using ::mega::ws::kRelGraceMinDs;
using ::mega::ws::kSendBlockedEpisodeMinDs;
using ::mega::ws::pinnedConnStallWindow;
using ::mega::ws::pinnedPoolBumpExempt;
using ::mega::ws::pinnedPoolRetireDue;
using ::mega::ws::pinnedPoolSkipsReconnect;
using ::mega::ws::pinnedRateEstimate;
using ::mega::ws::PinnedStallState;
using ::mega::ws::pinnedStallWindow;
using ::mega::ws::PinnedWindow;
using ::mega::ws::PinnedWindowFacts;
using ::mega::ws::pollOverrunIsFreeze;
using ::mega::ws::RateEstimate;
using ::mega::ws::RateSrc;
using ::mega::ws::rateSrcName;
using ::mega::ws::recordCreditSample;
using ::mega::ws::releaseGraceDs;
using ::mega::ws::RetireFacts;
using ::mega::ws::sendBlockedForEpisode;
using ::mega::ws::SendStuckFacts;
using ::mega::ws::sendStuckYieldDue;
using ::mega::ws::silentEpisodeStep;
using ::mega::ws::UnhonouredFacts;
using ::mega::ws::unhonouredReleaseDue;
using ::mega::ws::unhonouredScanApplies;
using ::mega::ws::WatchdogMode;
using ::mega::ws::WatchdogPoolFacts;
using ::mega::ws::WsCloseReason;
using ::mega::ws::wsCloseReasonName;
using ::mega::ws::WsRefreshReason;
using ::mega::ws::wsRefreshReasonName;
using ::mega::ws::wsUrlHash8;

namespace
{

constexpr std::uint64_t kMiB = 1048576;
constexpr dstime kW0Ds = 450; // ackStallTimeoutDs() default (45 s)

WatchdogPoolFacts poolFacts(const bool pinned,
                            const bool admitted,
                            const bool retiring = false,
                            const bool throttled = false,
                            const bool enabled = true)
{
    return WatchdogPoolFacts{enabled, pinned, admitted, retiring, throttled};
}

PinnedWindowFacts windowFacts(const double bps, const RateSrc src, const std::uint64_t bout)
{
    return PinnedWindowFacts{RateEstimate{bps, src, 0}, bout, kW0Ds};
}

// A fire on a connection with open sequence connSeq while the pool's sequence is poolSeq.
EpisodeFacts fireSeq(const dstime freshNowDs,
                     const std::uint64_t connSeq,
                     const std::uint64_t poolSeq,
                     const std::uint64_t credit,
                     const bool ownerHeld = false,
                     const bool sendBlocked = false)
{
    EpisodeFacts f;
    f.event = EpisodeEvent::Fire;
    f.freshNowDs = freshNowDs;
    f.firingConnOpenSeq = connSeq;
    f.poolOpenSeq = poolSeq;
    f.poolCreditBytes = credit;
    f.ownerHeld = ownerHeld;
    f.sendBlocked = sendBlocked;
    return f;
}

// The rows written on deciseconds: a connection's open sequence is the decisecond it opened, and
// the pool's sequence at a fire is the fire's decisecond (no connection opens later than now).
EpisodeFacts fire(const dstime freshNowDs,
                  const dstime openedDs,
                  const std::uint64_t credit,
                  const bool ownerHeld = false,
                  const bool sendBlocked = false)
{
    return fireSeq(freshNowDs,
                   static_cast<std::uint64_t>(openedDs),
                   static_cast<std::uint64_t>(freshNowDs),
                   credit,
                   ownerHeld,
                   sendBlocked);
}

EpisodeFacts credit(const std::uint64_t credit)
{
    EpisodeFacts f;
    f.poolCreditBytes = credit;
    return f;
}

// An OPEN connection with chunks in flight, as the pool gate sees it.
ConnStallFacts poolGateConn(const dstime lastInboundDs,
                            const dstime lastSendDs,
                            const dstime oldestStagedDs,
                            const bool pending = false)
{
    return ConnStallFacts{true, true, lastInboundDs, lastSendDs, pending, oldestStagedDs};
}

HonourFacts honour(const bool pinned,
                   const dstime fireDs,
                   const dstime lastInboundDs,
                   const dstime lastSendDs)
{
    return HonourFacts{pinned, fireDs, lastInboundDs, lastSendDs};
}

// A pool of `conns` connections that each send 1 MiB chunks over a link of `bps` bytes/s, acked
// as whole chunks: the C acks of a round together (the connections run in step) or spread
// evenly. At every credit the manager samples, the window the estimator gives to the C MiB then
// in flight must outlast k times their drain at the true rate (W_MAX bounds it).
void expectEstimatedWindowOutlastsTheDrain(const double bps,
                                           const unsigned conns,
                                           const bool together,
                                           const int rounds)
{
    SCOPED_TRACE(std::to_string(bps) + " B/s C=" + std::to_string(conns) +
                 (together ? " acks together" : " acks spread"));
    constexpr dstime admittedDs = 1000;
    const std::uint64_t boutBytes = conns * kMiB;
    const double chunkDs = 10.0 * static_cast<double>(kMiB) / bps;
    const double drainDs = 10.0 * static_cast<double>(boutBytes) / bps;
    const double floorDs = std::min(kPinK * drainDs, static_cast<double>(kPinWindowMaxDs));
    std::vector<CreditSample> credits{{admittedDs, 0}};
    const unsigned acksPerSample = together ? conns : 1u;
    const unsigned samples = static_cast<unsigned>(rounds) * conns / acksPerSample;
    for (unsigned i = 1; i <= samples; ++i)
    {
        const auto ackDs =
            admittedDs + static_cast<dstime>(std::llround(i * acksPerSample * chunkDs));
        recordCreditSample(credits, ackDs, std::uint64_t{i} * acksPerSample * kMiB);
        const RateEstimate rate = pinnedRateEstimate(credits, admittedDs, true, 0, 0, 0);
        ASSERT_EQ(rate.src, RateSrc::Pool) << "credit " << i;
        // Within the rounding of the sample times to whole deciseconds.
        EXPECT_NEAR(rate.bps, bps, bps * 0.01) << "credit " << i;
        const dstime windowDs =
            pinnedStallWindow(PinnedWindowFacts{rate, boutBytes, kW0Ds}).windowDs;
        EXPECT_GE(static_cast<double>(windowDs), floorDs * 0.99) << "credit " << i;
        EXPECT_LE(windowDs, kPinWindowMaxDs) << "credit " << i;
    }
}

void expectState(const EpisodeState& s,
                 const int episode,
                 const dstime startDs,
                 const std::uint64_t at)
{
    EXPECT_EQ(s.episode, episode);
    EXPECT_EQ(s.startDs, startDs);
    EXPECT_EQ(s.creditAtStart, at);
}

// A finished pinned pool: its file completed (only the hint remains) and it has no work.
RetireFacts finishedPool(const dstime nowDs, const dstime noReferenceSinceDs)
{
    RetireFacts f;
    f.pinned = true;
    f.retiring = false;
    f.hasLiveReference = false;
    f.hasNoLiveWork = true;
    f.nowDs = nowDs;
    f.passNowDs = nowDs - 3;
    f.lastActiveDs = nowDs - 20; // active a moment ago
    f.noReferenceSinceDs = noReferenceSinceDs;
    f.keepAliveDs = 600;
    f.hasReference = true; // the completed file's hint until remove()
    f.hasNoWork = true;
    return f;
}

} // namespace

// ---------- U8 ----------

TEST(WsRestorePolicy, U8_WatchdogModeOfAdmittedPinnedPoolsIsThePoolGate)
{
    EXPECT_EQ(ackStallWatchdogApplies(poolFacts(true, true)), WatchdogMode::PoolGate);
    // A retiring pinned pool keeps no watchdog, as before, even while its URL is admitted for
    // another pool of that URL.
    EXPECT_EQ(ackStallWatchdogApplies(poolFacts(true, true, true)), WatchdogMode::None);
    EXPECT_EQ(ackStallWatchdogApplies(poolFacts(true, false, true)), WatchdogMode::None);
    // A waiting pinned pool has no watchdog.
    EXPECT_EQ(ackStallWatchdogApplies(poolFacts(true, false)), WatchdogMode::None);
    // Class pools, retiring ones included, keep the engine gate.
    EXPECT_EQ(ackStallWatchdogApplies(poolFacts(false, true)), WatchdogMode::EngineGate);
    EXPECT_EQ(ackStallWatchdogApplies(poolFacts(false, true, true)), WatchdogMode::EngineGate);
    // Disabled or server-throttled: no watchdog, and that outranks the admission.
    EXPECT_EQ(ackStallWatchdogApplies(poolFacts(true, true, false, false, false)),
              WatchdogMode::None);
    EXPECT_EQ(ackStallWatchdogApplies(poolFacts(true, true, false, true)), WatchdogMode::None);
    EXPECT_EQ(ackStallWatchdogApplies(poolFacts(false, true, false, true)), WatchdogMode::None);
    EXPECT_EQ(ackStallWatchdogApplies(poolFacts(false, true, false, false, false)),
              WatchdogMode::None);
}

// ---------- U9: window ----------

TEST(WsRestorePolicy, U9_PinnedStallWindowScalesWithBytesInFlightOverTheRate)
{
    // clamp(2 * Bout / Rp, W0, W_MAX), in ds.
    const auto w = pinnedStallWindow(windowFacts(20000, RateSrc::Pool, kMiB));
    EXPECT_EQ(w.windowDs, 1049); // 104.86 s
    EXPECT_DOUBLE_EQ(w.rpBps, 20000);
    EXPECT_EQ(w.src, RateSrc::Pool);

    EXPECT_EQ(pinnedStallWindow(windowFacts(20000, RateSrc::Pool, 64 * 1024)).windowDs, kW0Ds);
    EXPECT_EQ(pinnedStallWindow(windowFacts(100, RateSrc::Pool, kMiB)).windowDs, kPinWindowMaxDs);
    EXPECT_EQ(pinnedStallWindow(windowFacts(50000, RateSrc::Hist, 4 * kMiB)).windowDs, 1678);

    // R_P = 0 (engine not quiet, nothing confirmed in 120 s): W_MAX.
    const auto zero = pinnedStallWindow(windowFacts(0, RateSrc::Engine, kMiB));
    EXPECT_EQ(zero.windowDs, kPinWindowMaxDs);
    EXPECT_EQ(zero.src, RateSrc::Engine);

    // No history at all: the floor rate; 1 MiB in flight waits W_MAX.
    EXPECT_EQ(pinnedStallWindow(windowFacts(kPinRateFloorBps, RateSrc::Floor, kMiB)).windowDs,
              kPinWindowMaxDs);
}

TEST(WsRestorePolicy, U9_PinnedStallWindowDoesNotFireOnSlowHealthyLinks)
{
    // Cold restore, nothing confirmed yet (floor rate), first 128 KiB chunk in flight: the window
    // outlasts the chunk's transfer at 128 kbit/s and at 10 kbit/s.
    const dstime coldDs =
        pinnedStallWindow(windowFacts(kPinRateFloorBps, RateSrc::Floor, 128 * 1024)).windowDs;
    EXPECT_EQ(coldDs, 2560);
    EXPECT_GT(coldDs, static_cast<dstime>(128 * 1024 * 10 / 16000)); // 128 kbit/s
    EXPECT_GT(coldDs, static_cast<dstime>(128 * 1024 * 10 / 1250)); // 10 kbit/s

    // Tail drain at 128 kbit/s with 4 MiB in flight: the window outlasts the drain.
    const dstime drainDs = pinnedStallWindow(windowFacts(16000, RateSrc::Pool, 4 * kMiB)).windowDs;
    EXPECT_EQ(drainDs, 5243);
    EXPECT_GT(drainDs, static_cast<dstime>(4 * kMiB * 10 / 16000));

    // Registered exposure: a 750 KB tail at 10 kbit/s drains in more than W_MAX.
    EXPECT_EQ(pinnedStallWindow(windowFacts(1250, RateSrc::Pool, 768000)).windowDs,
              kPinWindowMaxDs);
}

TEST(WsRestorePolicy, U9_EstimatedWindowOutlastsTheDrainOnSlowLinks)
{
    // The estimator and the window together, with whole-chunk credits. 128 kbit/s with 4 MiB in
    // flight: one round of 4 chunks takes 262 s, longer than the 120 s rate span; the window is
    // 2 x 262 s, not 2 x 4 MiB over 120 s (240 s, shorter than the drain).
    constexpr int kRounds = 6;
    for (const bool together: {true, false})
    {
        expectEstimatedWindowOutlastsTheDrain(16000, 4, together, kRounds);
        // 10 kbit/s: the drain of 1 or 3 chunks exceeds W_MAX, so the window is W_MAX.
        expectEstimatedWindowOutlastsTheDrain(1250, 1, together, kRounds);
        expectEstimatedWindowOutlastsTheDrain(1250, 3, together, kRounds);
        // A round of C chunks takes longer than the 120 s span below about 26 KB/s at C = 3 and
        // 70 KB/s at C = 8.
        expectEstimatedWindowOutlastsTheDrain(20000, 3, together, kRounds);
        expectEstimatedWindowOutlastsTheDrain(26000, 3, together, kRounds);
        expectEstimatedWindowOutlastsTheDrain(50000, 8, together, kRounds);
        expectEstimatedWindowOutlastsTheDrain(69000, 8, together, kRounds);
        // Pools whose per-connection frame takes about 600 s (42 kbit/s at C = 3, 112 kbit/s at
        // C = 8) up to 240 s (105 kbit/s at C = 3, 280 kbit/s at C = 8).
        expectEstimatedWindowOutlastsTheDrain(5250, 3, together, kRounds);
        expectEstimatedWindowOutlastsTheDrain(13125, 3, together, kRounds);
        expectEstimatedWindowOutlastsTheDrain(14000, 8, together, kRounds);
        expectEstimatedWindowOutlastsTheDrain(35000, 8, together, kRounds);
        // Dense credits (a fast link): the rate and the window follow the link.
        expectEstimatedWindowOutlastsTheDrain(500000, 4, together, kRounds);
    }

    // The 128 kbit/s case in numbers: 2 rounds of 4 acks together.
    std::vector<CreditSample> credits{{0, 0}};
    recordCreditSample(credits, 2621, 4 * kMiB);
    recordCreditSample(credits, 5243, 8 * kMiB);
    const RateEstimate rate = pinnedRateEstimate(credits, 0, true, 0, 0, 0);
    EXPECT_NEAR(rate.bps, 16000, 10);
    EXPECT_GE(pinnedStallWindow(PinnedWindowFacts{rate, 4 * kMiB, kW0Ds}).windowDs, 5240);
}

// ---------- U9: rate estimators ----------

TEST(WsRestorePolicy, U9_CreditRateAndSamples)
{
    const std::vector<CreditSample> samples{{100, 0}, {200, 100000}};
    EXPECT_DOUBLE_EQ(creditRateBps(samples, 100, 200), 10000);
    // The span never starts before the first sample (its bytes have no start time).
    EXPECT_DOUBLE_EQ(creditRateBps(samples, 0, 200), 10000);
    // Under 2 s: no rate.
    EXPECT_DOUBLE_EQ(creditRateBps({{100, 0}, {115, 5000}}, 100, 115), 0);
    EXPECT_DOUBLE_EQ(creditRateBps({}, 0, 1000), 0);
    // Credits further apart than the span: the bytes after the sample at or before the span
    // start, over the time since that sample.
    const std::vector<CreditSample> sparse{{0, 0}, {2000, 4 * kMiB}, {4000, 8 * kMiB}};
    EXPECT_DOUBLE_EQ(creditRateBps(sparse, 2800, 4000), 4.0 * kMiB * 10 / 2000);
    EXPECT_DOUBLE_EQ(creditRateBps(sparse, 800, 2000), 4.0 * kMiB * 10 / 2000);
    // Dense credits: the span itself.
    const std::vector<CreditSample> dense{{0, 0}, {100, kMiB}, {200, 2 * kMiB}, {300, 3 * kMiB}};
    EXPECT_DOUBLE_EQ(creditRateBps(dense, 100, 300), 2.0 * kMiB * 10 / 200);

    // recordCreditSample: appends changes only; keeps the newest sample a 120 s span can start at.
    std::vector<CreditSample> recorded;
    recordCreditSample(recorded, 100, 10);
    recordCreditSample(recorded, 150, 10); // unchanged
    ASSERT_EQ(recorded.size(), 1u);
    recordCreditSample(recorded, 1000, 20);
    recordCreditSample(recorded, 1250, 30);
    recordCreditSample(recorded, 2500, 40); // cutoff 1300: keeps (1250, 30) onwards
    ASSERT_EQ(recorded.size(), 2u);
    EXPECT_EQ(recorded.front().ds, 1250);
    EXPECT_EQ(recorded.back().cumBytes, 40u);

    PinnedStallState stall;
    stall.episode.episode = 2;
    stall.resetAt(5000, 777);
    EXPECT_EQ(stall.admittedDs, 5000);
    ASSERT_EQ(stall.credits.size(), 1u);
    EXPECT_EQ(stall.credits[0].cumBytes, 777u);
    EXPECT_EQ(stall.lastSampledCredit, 777u);
    EXPECT_EQ(stall.creditAtLastFire, 777u);
    EXPECT_EQ(stall.episode.episode, 0);
    EXPECT_EQ(stall.episode.creditAtStart, 777u);
}

TEST(WsRestorePolicy, U9_PinnedRateEstimate)
{
    // The pool's own credits over the span ending at its last credit, from its admission.
    const std::vector<CreditSample> history{{1000, 0}, {1100, kMiB}, {1200, 2 * kMiB}};
    const RateEstimate own = pinnedRateEstimate(history, 1000, true, 0, 0, 0);
    EXPECT_EQ(own.src, RateSrc::Pool);
    EXPECT_DOUBLE_EQ(own.bps, 2.0 * kMiB * 10 / 200);
    EXPECT_EQ(own.spanStartDs, 1000);
    // Held: the estimate does not depend on the engine (busy or quiet) or on the time since.
    EXPECT_DOUBLE_EQ(pinnedRateEstimate(history, 1000, false, 1, 8, 1).bps, own.bps);

    // Span start = max(admission, last credit - 120 s); the 10 MiB credited after the sample at
    // or before the span start took the 1200 s since that sample.
    const std::vector<CreditSample> longRun{{0, 0}, {1000, 10 * kMiB}, {13000, 20 * kMiB}};
    const RateEstimate span = pinnedRateEstimate(longRun, 0, true, 0, 0, 0);
    EXPECT_EQ(span.src, RateSrc::Pool);
    EXPECT_EQ(span.spanStartDs, 11800);
    EXPECT_DOUBLE_EQ(span.bps, 10.0 * kMiB * 10 / 12000);
    const std::vector<CreditSample> lateAdmission{{12500, 15 * kMiB}, {13000, 20 * kMiB}};
    const RateEstimate late = pinnedRateEstimate(lateAdmission, 12500, true, 0, 0, 0);
    EXPECT_EQ(late.spanStartDs, 12500);
    EXPECT_DOUBLE_EQ(late.bps, 5.0 * kMiB * 10 / 500);

    // No estimate (baseline only, or a span under 2 s).
    const std::vector<CreditSample> none{{1000, 0}};
    const std::vector<CreditSample> tooShort{{1000, 0}, {1010, kMiB}};
    // Engine busy: its rate shared by the sending pools.
    const RateEstimate busy = pinnedRateEstimate(none, 1000, false, 30000, 3, 5000);
    EXPECT_EQ(busy.src, RateSrc::Engine);
    EXPECT_DOUBLE_EQ(busy.bps, 10000);
    EXPECT_DOUBLE_EQ(pinnedRateEstimate(tooShort, 1000, false, 30000, 0, 0).bps, 30000);
    // R_P = 0: engine not quiet but nothing confirmed in its window.
    const RateEstimate zero = pinnedRateEstimate(none, 1000, false, 0, 2, 5000);
    EXPECT_EQ(zero.src, RateSrc::Engine);
    EXPECT_DOUBLE_EQ(zero.bps, 0);
    // Engine quiet: its last rate, else the floor.
    const RateEstimate hist = pinnedRateEstimate(none, 1000, true, 0, 0, 5000);
    EXPECT_EQ(hist.src, RateSrc::Hist);
    EXPECT_DOUBLE_EQ(hist.bps, 5000);
    const RateEstimate floor = pinnedRateEstimate(tooShort, 1000, true, 0, 0, 0);
    EXPECT_EQ(floor.src, RateSrc::Floor);
    EXPECT_DOUBLE_EQ(floor.bps, kPinRateFloorBps);
}

TEST(WsRestorePolicy, U9_EngineRateTrackerHoldsItsLastRateThroughSilence)
{
    EngineRateTracker tracker;
    EXPECT_TRUE(tracker.quiet(1000, kW0Ds)); // nothing credited yet
    EXPECT_DOUBLE_EQ(tracker.rHistBps(), 0);
    tracker.onSample(1000, 0, 0); // still nothing
    EXPECT_TRUE(tracker.quiet(1000, kW0Ds));

    tracker.onSample(1005, 1000, kMiB);
    EXPECT_DOUBLE_EQ(tracker.rHistBps(), 0); // one credit: no span yet
    tracker.onSample(1105, 1100, 2 * kMiB);
    const double rate = 1.0 * kMiB * 10 / 100;
    EXPECT_DOUBLE_EQ(tracker.rHistBps(), rate);
    EXPECT_DOUBLE_EQ(tracker.rEngBps(1100), rate);
    EXPECT_FALSE(tracker.quiet(1105, kW0Ds));

    // 200 s of silence: the 120 s engine rate drops to 0, the historical one is held.
    tracker.onSample(3100, 1100, 2 * kMiB);
    EXPECT_DOUBLE_EQ(tracker.rEngBps(3100), 0);
    EXPECT_DOUBLE_EQ(tracker.rHistBps(), rate);
    EXPECT_TRUE(tracker.quiet(3100, kW0Ds));
    EXPECT_FALSE(tracker.quiet(1550, kW0Ds));
    EXPECT_TRUE(tracker.quiet(1551, kW0Ds));
}

TEST(WsRestorePolicy, U9_RateAfterIdleGapsBurstsAndCapPatterns)
{
    constexpr std::uint64_t boutBytes = kMiB;
    constexpr double trueBps = static_cast<double>(kMiB); // 1 MiB/s: one 1 MiB credit per second
    const auto windowOf = [](const RateEstimate& rate, const std::uint64_t bout)
    {
        return pinnedStallWindow(PinnedWindowFacts{rate, bout, kW0Ds}).windowDs;
    };

    // Credits, 30 min idle inside one admission, credits again: for up to 120 s after the gap
    // the bytes are divided by the time since the last sample before it, so the rate is low and
    // the window long (never above W_MAX); then the rate is the link's again.
    std::vector<CreditSample> credits{{0, 0}};
    std::uint64_t cum = 0;
    dstime t = 0;
    for (int i = 0; i < 60; ++i)
    {
        t += 10;
        cum += kMiB;
        recordCreditSample(credits, t, cum);
    }
    const dstime lastBeforeGapDs = t;
    t += 18000;
    cum += kMiB;
    recordCreditSample(credits, t, cum);
    RateEstimate rate = pinnedRateEstimate(credits, 0, true, 0, 0, 0);
    EXPECT_EQ(rate.src, RateSrc::Pool);
    EXPECT_DOUBLE_EQ(rate.bps, 1.0 * kMiB * 10 / static_cast<double>(t - lastBeforeGapDs));
    EXPECT_EQ(windowOf(rate, boutBytes), kPinWindowMaxDs);
    // The registered residual (A13) is the idle gap with no fire: no connection is left from a
    // stall fire, so every connection keeps this window. The same deflation after a fire, for the
    // connections that fire left behind, is not A13 (U9e).
    PinnedStallState idle;
    idle.resetAt(0, 0);
    EXPECT_FALSE(connLeftFromStallFire(1, 1, idle.lastFireDs));
    EXPECT_EQ(pinnedStallWindow(PinnedWindowFacts{rate, boutBytes, kW0Ds}).windowDs,
              kPinWindowMaxDs);
    const dstime gapEndDs = t;
    while (t + 10 < gapEndDs + 1200)
    {
        t += 10;
        cum += kMiB;
        recordCreditSample(credits, t, cum);
        rate = pinnedRateEstimate(credits, 0, true, 0, 0, 0);
        EXPECT_GT(rate.bps, 0) << t;
        EXPECT_LT(rate.bps, trueBps) << t;
        EXPECT_LE(windowOf(rate, boutBytes), kPinWindowMaxDs) << t;
        EXPECT_GE(windowOf(rate, boutBytes), kW0Ds) << t;
    }
    t += 10;
    cum += kMiB;
    recordCreditSample(credits, t, cum);
    rate = pinnedRateEstimate(credits, 0, true, 0, 0, 0);
    EXPECT_NEAR(rate.bps, trueBps, trueBps * 0.01);
    EXPECT_EQ(windowOf(rate, boutBytes), kW0Ds);

    // A budget burst right after the admission (5 MiB in the first second), then 1 MiB/s: the
    // rate stays above the sustained one for a while, the window never goes below W0, and the
    // rate is the link's once the burst left the span.
    std::vector<CreditSample> burst{{0, 0}};
    recordCreditSample(burst, 10, 5 * kMiB);
    cum = 5 * kMiB;
    for (t = 20; t <= 1400; t += 10)
    {
        cum += kMiB;
        recordCreditSample(burst, t, cum);
        rate = pinnedRateEstimate(burst, 0, true, 0, 0, 0);
        ASSERT_EQ(rate.src, RateSrc::Pool) << t;
        EXPECT_GE(rate.bps, trueBps * 0.99) << t;
        EXPECT_GE(windowOf(rate, boutBytes), kW0Ds) << t;
    }
    EXPECT_NEAR(rate.bps, trueBps, trueBps * 0.01);

    // An app cap low enough that one chunk is granted at a time (the budget bucket, 5 s of cap,
    // holds less than a chunk): one 1 MiB credit per grant period g = 1 MiB / cap, whatever the
    // number of connections, and about one chunk in flight. Each chunk is acked within g of its
    // staging (the link is faster than the cap); the window is about 2 g.
    for (const double capBps: {10000.0, 50000.0, 200000.0})
    {
        const double gDs = 10.0 * static_cast<double>(kMiB) / capBps;
        std::vector<CreditSample> capped{{0, 0}};
        for (int i = 1; i <= 8; ++i)
        {
            recordCreditSample(capped,
                               static_cast<dstime>(std::llround(i * gDs)),
                               static_cast<std::uint64_t>(i) * kMiB);
            rate = pinnedRateEstimate(capped, 0, true, 0, 0, 0);
            ASSERT_EQ(rate.src, RateSrc::Pool) << capBps;
            EXPECT_NEAR(rate.bps, capBps, capBps * 0.01) << capBps;
            const dstime w = windowOf(rate, boutBytes);
            EXPECT_GE(static_cast<double>(w),
                      std::min(2.0 * gDs * 0.99, static_cast<double>(kPinWindowMaxDs)))
                << capBps;
            EXPECT_GT(static_cast<double>(w), gDs) << capBps;
        }
    }
}

// ---------- U9: cold window ----------

TEST(WsRestorePolicy, U9_ColdWindowOutlastsTheHealthyColdTail)
{
    // No pool credit, no engine credit, no history: the floor rate.
    PinnedStallState stall;
    stall.resetAt(1000, 0);
    const RateEstimate rate = pinnedRateEstimate(stall.credits, 1000, true, 0, 0, 0);
    ASSERT_EQ(rate.src, RateSrc::Floor);
    ASSERT_DOUBLE_EQ(rate.bps, kPinRateFloorBps);

    // A restored file whose last 512 KiB is staged at once: at 128 kbit/s with one connection the
    // first frame came 55.3 s after the staging on a healthy link.
    constexpr dstime kHealthyColdGapDs = 553;
    const dstime w = pinnedStallWindow(PinnedWindowFacts{rate, 512 * 1024, kW0Ds}).windowDs;
    EXPECT_EQ(w, kPinWindowMaxDs);
    EXPECT_GT(w, kHealthyColdGapDs);
    // A cold window of W0 would fire inside that healthy gap: shortening the cold window has to
    // delete this row on purpose.
    EXPECT_LT(kW0Ds, kHealthyColdGapDs);
}

TEST(WsRestorePolicy, U9_ColdWindowOutlastsOneRoundAtEightConnections)
{
    const RateEstimate rate{kPinRateFloorBps, RateSrc::Floor, 0};
    // 8 MiB in flight (C = 8): one round drains in 524.3 s at 128 kbit/s; W_MAX leaves a 1.15x
    // margin.
    const dstime w = pinnedStallWindow(PinnedWindowFacts{rate, 8 * kMiB, kW0Ds}).windowDs;
    EXPECT_EQ(w, kPinWindowMaxDs);
    EXPECT_GE(w, 5243);
    EXPECT_GE(w, static_cast<dstime>(8 * kMiB * 10 / 16000));
}

TEST(WsRestorePolicy, U9_ColdPhaseEndsAtTheFirstRateSource)
{
    constexpr dstime admittedDs = 1000;
    EngineRateTracker idleEngine; // no engine credit, no history

    // One pool credit 1.9 s after the admission: the span is under 2 s, still the floor.
    PinnedStallState early;
    early.resetAt(admittedDs, 0);
    recordCreditSample(early.credits, admittedDs + 19, 128 * 1024);
    const RateEstimate floor = pinnedRateEstimate(early.credits,
                                                  admittedDs,
                                                  idleEngine.quiet(admittedDs + 19, kW0Ds),
                                                  idleEngine.rEngBps(admittedDs + 19),
                                                  1,
                                                  idleEngine.rHistBps());
    EXPECT_EQ(floor.src, RateSrc::Floor);
    EXPECT_STREQ(rateSrcName(floor.src), "floor");

    // The same credit 2.0 s after the admission: the pool's own rate.
    PinnedStallState onTime;
    onTime.resetAt(admittedDs, 0);
    recordCreditSample(onTime.credits, admittedDs + 20, 128 * 1024);
    const RateEstimate pool = pinnedRateEstimate(onTime.credits,
                                                 admittedDs,
                                                 idleEngine.quiet(admittedDs + 20, kW0Ds),
                                                 idleEngine.rEngBps(admittedDs + 20),
                                                 1,
                                                 idleEngine.rHistBps());
    EXPECT_EQ(pool.src, RateSrc::Pool);
    EXPECT_STREQ(rateSrcName(pool.src), "pool");
    EXPECT_DOUBLE_EQ(pool.bps, 128.0 * 1024 * 10 / 20);

    // No pool credit, but the engine credited within W0: the engine rate.
    PinnedStallState silent;
    silent.resetAt(admittedDs, 0);
    EngineRateTracker engine;
    engine.onSample(admittedDs + 5, admittedDs, kMiB);
    engine.onSample(admittedDs + 105, admittedDs + 100, 2 * kMiB);
    const dstime insideW0Ds = admittedDs + 100 + kW0Ds;
    const RateEstimate shared = pinnedRateEstimate(silent.credits,
                                                   admittedDs,
                                                   engine.quiet(insideW0Ds, kW0Ds),
                                                   engine.rEngBps(insideW0Ds),
                                                   1,
                                                   engine.rHistBps());
    EXPECT_EQ(shared.src, RateSrc::Engine);
    EXPECT_STREQ(rateSrcName(shared.src), "engine");
    EXPECT_GT(shared.bps, 0);

    // The engine went quiet after a 2 s credit span: its latched rate.
    const dstime quietDs = insideW0Ds + 1;
    const RateEstimate hist = pinnedRateEstimate(silent.credits,
                                                 admittedDs,
                                                 engine.quiet(quietDs, kW0Ds),
                                                 engine.rEngBps(quietDs),
                                                 1,
                                                 engine.rHistBps());
    EXPECT_EQ(hist.src, RateSrc::Hist);
    EXPECT_STREQ(rateSrcName(hist.src), "hist");
    EXPECT_DOUBLE_EQ(hist.bps, 1.0 * kMiB * 10 / 100);
}

TEST(WsRestorePolicy, U9_EngineShareIsTheSmallerOfThePoolAndConnectionShares)
{
    const std::vector<CreditSample> none{{1000, 0}};
    constexpr double rEng = 1e6;
    // Per pool only (connection counts not given): 1 / hSend, as before.
    EXPECT_DOUBLE_EQ(pinnedRateEstimate(none, 1000, false, rEng, 2, 0).bps, rEng / 2);
    // A pinned pool of 3 connections beside a boosted dataset pool of 32: 3/35, not 1/2.
    const RateEstimate thin = pinnedRateEstimate(none, 1000, false, rEng, 2, 0, 3, 35);
    EXPECT_EQ(thin.src, RateSrc::Engine);
    EXPECT_DOUBLE_EQ(thin.bps, rEng * 3 / 35);
    // The pinned pool heavier than its sibling (8 of 9 connections) keeps the per-pool
    // share: the window is never shorter than the per-pool estimate gave.
    EXPECT_DOUBLE_EQ(pinnedRateEstimate(none, 1000, false, rEng, 2, 0, 8, 9).bps, rEng / 2);
    // Equal pools: both shares agree.
    EXPECT_DOUBLE_EQ(pinnedRateEstimate(none, 1000, false, rEng, 2, 0, 3, 6).bps, rEng / 2);
    // Connection counts missing on one side: per pool.
    EXPECT_DOUBLE_EQ(pinnedRateEstimate(none, 1000, false, rEng, 2, 0, 0, 6).bps, rEng / 2);
    EXPECT_DOUBLE_EQ(pinnedRateEstimate(none, 1000, false, rEng, 2, 0, 3, 0).bps, rEng / 2);

    // The window at the thin share: 2 * 3 MiB * 35 / (3 * 1e6) s, inside [W0, W_MAX].
    const auto w = pinnedStallWindow(PinnedWindowFacts{thin, 3 * kMiB, kW0Ds}).windowDs;
    EXPECT_EQ(w, static_cast<dstime>(std::llround(10.0 * 2 * 3 * kMiB * 35 / (3 * rEng))));
    EXPECT_LE(w, kPinWindowMaxDs);
    // Any share, however thin, stays within W_MAX.
    const RateEstimate thinnest = pinnedRateEstimate(none, 1000, false, rEng, 2, 0, 1, 10000);
    EXPECT_EQ(pinnedStallWindow(PinnedWindowFacts{thinnest, 8 * kMiB, kW0Ds}).windowDs,
              kPinWindowMaxDs);
}

// ---------- U9e-U9i: connections left from a stall fire ----------

// The pinned pool of a restored upload after one stall fire: admitted at admittedDs and silent
// from its first byte, fired on at fireDs with the window of the engine's last rate (hist), which
// reconnected one of its three connections. The re-sends of that connection are its only credits
// since; the two connections still silent hold boutBytes and have heard nothing since they opened.
struct PartialHealCase
{
    const char* run;
    dstime admittedDs;
    dstime fireDs;
    double fireBps;
    std::vector<CreditSample> credits;
    std::uint64_t boutBytes;
    double measuredBps; // the pool rate the build computed (gdb)
    dstime measuredWindowDs; // the window it used for every connection (gdb)
    dstime leftWindowDs; // the window of a connection left from the fire
};

// SPinWait_Real_C3 (fu10 triage, spinwait_c3_triage/runs/*/gdb_snap.txt): W0 is the cell's hook.
constexpr dstime kCellW0Ds = 50;

PinnedStallState stallAfterFire(const PartialHealCase& c)
{
    PinnedStallState stall;
    stall.resetAt(c.admittedDs, 0);
    stall.noteFire(c.fireDs, PinnedWindow{245, c.fireBps, RateSrc::Hist}, false);
    for (const auto& sample: c.credits)
    {
        recordCreditSample(stall.credits, sample.ds, sample.cumBytes);
    }
    return stall;
}

TEST(WsRestorePolicy, U9e_ConnectionsLeftFromAStallFireKeepTheFiresRate)
{
    const std::vector<PartialHealCase> cases{
        {"r22_2",
         4922045,
         4922391,
         2072576,
         {{4922399, 524288}, {4922402, 2621440}},
         22413312,
         73429.691876750701,
         6000,
         216},
        {"r22_3",
         4926172,
         4926493,
         2098811.1392405061,
         {{4926503, 3407872}},
         21626880,
         102956.8580060423,
         4201,
         206},
        {"r23_1",
         4932273,
         4932609,
         2100512.8205128205,
         {{4932617, 1048576}, {4932619, 2097152}},
         23068672,
         60611.329479768785,
         6000,
         220},
        {"r23_2",
         4934236,
         4934596,
         1542382.1395348837,
         {{4934611, 393216}, {4934615, 3276800}},
         21889024,
         86459.102902374667,
         5063,
         284},
    };
    for (const auto& c: cases)
    {
        SCOPED_TRACE(c.run);
        const PinnedStallState stall = stallAfterFire(c);
        const RateEstimate measured =
            pinnedRateEstimate(stall.credits, stall.admittedDs, true, 0, 0, c.fireBps);
        ASSERT_EQ(measured.src, RateSrc::Pool);
        EXPECT_NEAR(measured.bps, c.measuredBps, 1e-6);
        const PinnedWindowFacts pool{measured, c.boutBytes, kCellW0Ds};
        // The defect: the pool's own rate counts the silence the fire acted on, and its window
        // (up to W_MAX) kept the two silent connections from being fired on.
        EXPECT_EQ(pinnedStallWindow(pool).windowDs, c.measuredWindowDs);

        // The silent connections: inbound seeded at their open, chunks staged at the admission.
        const dstime openedDs = c.admittedDs + 1;
        ASSERT_TRUE(connLeftFromStallFire(openedDs, openedDs, stall.lastFireDs));
        const PinnedWindow left = pinnedConnStallWindow(pool, stall);
        EXPECT_EQ(left.windowDs, c.leftWindowDs);
        EXPECT_DOUBLE_EQ(left.rpBps, c.fireBps);
        EXPECT_EQ(left.src, RateSrc::Hist);

        // The reconnected connection heard frames after the fire: the pool's window.
        EXPECT_FALSE(connLeftFromStallFire(c.credits.back().ds, c.fireDs + 2, stall.lastFireDs));
        EXPECT_EQ(pinnedStallWindow(pool).windowDs, c.measuredWindowDs);
    }
}

TEST(WsRestorePolicy, U9f_LeftFromAStallFireBoundaries)
{
    constexpr dstime fireDs = 1000;
    EXPECT_TRUE(connLeftFromStallFire(fireDs - 1, fireDs - 1, fireDs));
    // A frame at the fire's own pass stamp may have come after the manager read the stamps.
    EXPECT_FALSE(connLeftFromStallFire(fireDs, fireDs - 1, fireDs));
    EXPECT_FALSE(connLeftFromStallFire(fireDs + 1, fireDs - 1, fireDs));
    // The oldest chunk in flight staged at or after the fire: bytes the fire never judged.
    EXPECT_FALSE(connLeftFromStallFire(fireDs - 1, fireDs, fireDs));
    EXPECT_FALSE(connLeftFromStallFire(fireDs - 1, fireDs + 1, fireDs));
    // No stall fire since the admission, or a stamp never written.
    EXPECT_FALSE(connLeftFromStallFire(fireDs - 1, fireDs - 1, 0));
    EXPECT_FALSE(connLeftFromStallFire(0, fireDs - 1, fireDs));
    EXPECT_FALSE(connLeftFromStallFire(fireDs - 1, 0, fireDs));
    // The order of the stamps decides, not their size: across 2^31 and 2^32 deciseconds.
    for (const dstime base: {dstime{1} << 31, dstime{1} << 32})
    {
        EXPECT_TRUE(connLeftFromStallFire(base - 5, base - 5, base + 5)) << base;
        EXPECT_FALSE(connLeftFromStallFire(base + 5, base - 5, base - 4)) << base;
        EXPECT_FALSE(connLeftFromStallFire(base - 5, base + 6, base + 5)) << base;
    }

    // The rate: never below the fire's, whatever the measured source; above it, the measured.
    PinnedStallState fired;
    fired.resetAt(800, 0);
    fired.noteFire(900, PinnedWindow{kW0Ds, 2e6, RateSrc::Hist}, false);
    const PinnedWindowFacts slow{RateEstimate{60000, RateSrc::Pool, 900}, 8 * kMiB, kW0Ds};
    const PinnedWindow kept = pinnedConnStallWindow(slow, fired);
    EXPECT_DOUBLE_EQ(kept.rpBps, 2e6);
    EXPECT_EQ(kept.src, RateSrc::Hist);
    const PinnedWindowFacts faster{RateEstimate{3e6, RateSrc::Pool, 900}, 8 * kMiB, kW0Ds};
    EXPECT_DOUBLE_EQ(pinnedConnStallWindow(faster, fired).rpBps, 3e6);
    EXPECT_EQ(pinnedConnStallWindow(faster, fired).src, RateSrc::Pool);
    // A fire whose window had no rate (engine at 0): nothing to keep.
    PinnedStallState noRate;
    noRate.resetAt(800, 0);
    noRate.noteFire(900, PinnedWindow{kPinWindowMaxDs, 0, RateSrc::Engine}, false);
    EXPECT_DOUBLE_EQ(pinnedConnStallWindow(slow, noRate).rpBps, 60000);
}

TEST(WsRestorePolicy, U9g_WavesOfLeftConnectionsKeepTheFirstFiresRate)
{
    // C = 8 under an app cap: the connections stop sending at different times, so the first fire
    // takes one of them and later waves take the others. Every wave is judged at the first
    // fire's rate; a fire on a left connection never moves the stall fire.
    constexpr double fireBps = 2e6;
    constexpr dstime admittedDs = 1000;
    constexpr dstime w0 = kCellW0Ds;
    constexpr dstime openedDs = admittedDs + 1; // every connection's inbound seed
    PinnedStallState stall;
    stall.resetAt(admittedDs, 0);

    // Wave 1: no credit yet, the engine's last rate; 8 MiB in flight.
    const RateEstimate first = pinnedRateEstimate(stall.credits, admittedDs, true, 0, 0, fireBps);
    ASSERT_EQ(first.src, RateSrc::Hist);
    const PinnedWindow firstWindow = pinnedStallWindow(PinnedWindowFacts{first, 8 * kMiB, w0});
    EXPECT_EQ(firstWindow.windowDs, 84);
    stall.noteFire(1100, firstWindow, false);
    EXPECT_EQ(stall.lastFireDs, 1100);
    EXPECT_DOUBLE_EQ(stall.rateAtFireBps, fireBps);

    // Each wave: the reconnects' re-sends are credited, then the next left connections fire.
    std::uint64_t cum = 0;
    std::uint64_t bout = 8 * kMiB;
    dstime now = 1100;
    for (const unsigned firing: {2u, 3u, 2u})
    {
        SCOPED_TRACE("wave of " + std::to_string(firing) + " at " + std::to_string(now + 100));
        cum += bout == 8 * kMiB ? kMiB : 2 * kMiB;
        bout -= bout == 8 * kMiB ? kMiB : 2 * kMiB;
        recordCreditSample(stall.credits, now + 10, cum);
        now += 100;
        const RateEstimate measured =
            pinnedRateEstimate(stall.credits, admittedDs, true, 0, 0, fireBps);
        ASSERT_EQ(measured.src, RateSrc::Pool);
        const PinnedWindowFacts pool{measured, bout, w0};
        ASSERT_TRUE(connLeftFromStallFire(openedDs, openedDs, stall.lastFireDs));
        const PinnedWindow leftWindow = pinnedConnStallWindow(pool, stall);
        EXPECT_DOUBLE_EQ(leftWindow.rpBps, fireBps);
        EXPECT_LE(static_cast<double>(leftWindow.windowDs),
                  1.2 * static_cast<double>(firstWindow.windowDs));
        // The pool's own rate counts the silence: its window is several times longer.
        EXPECT_GT(pinnedStallWindow(pool).windowDs, 5 * leftWindow.windowDs);
        for (unsigned i = 0; i < firing; ++i)
        {
            stall.noteFire(now, leftWindow, true);
        }
        EXPECT_EQ(stall.lastFireDs, 1100);
        EXPECT_DOUBLE_EQ(stall.rateAtFireBps, fireBps);
        EXPECT_EQ(stall.srcAtFire, RateSrc::Hist);
    }

    // A later stall: a connection that reconnected after the first fire is not left from it, and
    // its fire (at the pool's window) becomes the stall fire.
    EXPECT_FALSE(connLeftFromStallFire(1115, 1115, stall.lastFireDs));
    const PinnedWindow fresh{450, 30000, RateSrc::Pool};
    stall.noteFire(2000, fresh, false);
    EXPECT_EQ(stall.lastFireDs, 2000);
    EXPECT_DOUBLE_EQ(stall.rateAtFireBps, 30000);
    EXPECT_EQ(stall.srcAtFire, RateSrc::Pool);
}

TEST(WsRestorePolicy, U9h_AConnectionOpenedAfterTheFireKeepsThePoolsWindow)
{
    // Guard against widening the stall fire's rate to the whole pool. A real stall at a fast
    // rate (5 MB/s), then the reconnects run on a slow link (25 kB/s: 1 MiB credited every 42 s)
    // with 3 MiB in flight. Their silences between frames are long and healthy: they are judged
    // with the pool's own (low) rate, never with the fire's.
    constexpr dstime admittedDs = 1000;
    constexpr dstime fireDs = 1500;
    PinnedStallState stall;
    stall.resetAt(admittedDs, 0);
    stall.noteFire(fireDs, PinnedWindow{kW0Ds, 5e6, RateSrc::Hist}, false);
    // The reconnect opened after the fire: its inbound seed and its staging are after it.
    ASSERT_FALSE(connLeftFromStallFire(fireDs + 5, fireDs + 6, stall.lastFireDs));
    const std::vector<std::pair<dstime, dstime>> expected{{fireDs + 420, 5520},
                                                          {fireDs + 840, 4020}};
    std::uint64_t cum = 0;
    for (const auto& [creditDs, windowDs]: expected)
    {
        cum += kMiB;
        recordCreditSample(stall.credits, creditDs, cum);
        const RateEstimate measured =
            pinnedRateEstimate(stall.credits, admittedDs, true, 0, 1, 5e6);
        ASSERT_EQ(measured.src, RateSrc::Pool);
        const PinnedWindow w = pinnedStallWindow(PinnedWindowFacts{measured, 3 * kMiB, kW0Ds});
        EXPECT_EQ(w.windowDs, windowDs) << creditDs;
        EXPECT_GT(w.windowDs, kW0Ds) << creditDs;
        EXPECT_EQ(w.src, RateSrc::Pool) << creditDs;
    }
}

TEST(WsRestorePolicy, U9i_ALeftConnectionKeepsTheFiresRateWhateverTheSource)
{
    // The engine credited 2 MiB/s, went idle for 10 min, then credited one 128 KiB chunk of
    // another upload: its rates dropped to about 218 B/s. A pinned pool with no credit of its own
    // that fired at the old rate gets W_MAX from either source; its left connections keep the
    // fire's window.
    EngineRateTracker engine;
    std::uint64_t total = 0;
    for (dstime t = 100; t <= 200; t += 10)
    {
        total += 2 * kMiB;
        engine.onSample(t, t, total);
    }
    const double fireBps = engine.rHistBps();
    EXPECT_NEAR(fireBps, 2.0 * kMiB, 1e-6);
    total += 128 * 1024;
    engine.onSample(6200, 6200, total);

    PinnedStallState stall;
    stall.resetAt(6000, 0);
    stall.noteFire(6100, PinnedWindow{kW0Ds, fireBps, RateSrc::Hist}, false);
    const RateEstimate shared = pinnedRateEstimate(stall.credits,
                                                   6000,
                                                   engine.quiet(6210, kW0Ds),
                                                   engine.rEngBps(6210),
                                                   1,
                                                   engine.rHistBps());
    const RateEstimate hist =
        pinnedRateEstimate(stall.credits, 6000, true, 0, 1, engine.rHistBps());
    ASSERT_EQ(shared.src, RateSrc::Engine);
    ASSERT_EQ(hist.src, RateSrc::Hist);
    for (const RateEstimate& measured: {shared, hist})
    {
        SCOPED_TRACE(rateSrcName(measured.src));
        EXPECT_LT(measured.bps, 220);
        const PinnedWindowFacts pool{measured, 8 * kMiB, kW0Ds};
        EXPECT_EQ(pinnedStallWindow(pool).windowDs, kPinWindowMaxDs);
        const PinnedWindow left = pinnedConnStallWindow(pool, stall);
        EXPECT_DOUBLE_EQ(left.rpBps, fireBps);
        EXPECT_EQ(left.src, RateSrc::Hist);
        EXPECT_EQ(left.windowDs, kW0Ds); // 2 x 8 MiB at 2 MiB/s = 8 s, below W0
    }
    // A measured rate above the fire's is the left connections' rate too.
    const RateEstimate faster{3.0 * kMiB, RateSrc::Pool, 6000};
    const PinnedWindow left =
        pinnedConnStallWindow(PinnedWindowFacts{faster, 8 * kMiB, kW0Ds}, stall);
    EXPECT_DOUBLE_EQ(left.rpBps, faster.bps);
    EXPECT_EQ(left.src, RateSrc::Pool);
}

// ---------- U10 ----------

TEST(WsRestorePolicy, U10_ConnAckStallBoundariesOfClassPools)
{
    const ConnStallFacts hung{true, true, 1000, 1000, false};
    EXPECT_FALSE(connIsAckStalled(hung, 1450, kW0Ds)); // exactly the window
    EXPECT_TRUE(connIsAckStalled(hung, 1451, kW0Ds));

    EXPECT_FALSE(connIsAckStalled(ConnStallFacts{true, true, 1000, 1200, false}, 1500, kW0Ds));
    EXPECT_FALSE(connIsAckStalled(ConnStallFacts{true, true, 1200, 1000, false}, 1500, kW0Ds));
    EXPECT_FALSE(connIsAckStalled(ConnStallFacts{true, true, 0, 1000, false}, 5000, kW0Ds));
    EXPECT_FALSE(connIsAckStalled(ConnStallFacts{true, true, 1000, 0, false}, 5000, kW0Ds));
    EXPECT_FALSE(connIsAckStalled(ConnStallFacts{false, true, 1000, 1000, false}, 5000, kW0Ds));
    EXPECT_FALSE(connIsAckStalled(ConnStallFacts{true, false, 1000, 1000, false}, 5000, kW0Ds));
    EXPECT_FALSE(connIsAckStalled(ConnStallFacts{true, true, 1000, 1000, true}, 5000, kW0Ds));
}

TEST(WsRestorePolicy, U10b_PoolGateStallClockStartsAtTheOldestStagedChunk)
{
    // Idle for 10 windows with nothing in flight, then a chunk is staged: its stamps are as old
    // as the idle period, but the obligation is new. Not stalled until it is a window old.
    constexpr dstime idleEndDs = 1000 + 10 * kW0Ds;
    EXPECT_FALSE(connIsAckStalled(poolGateConn(1000, 1000, idleEndDs), idleEndDs, kW0Ds));
    EXPECT_FALSE(connIsAckStalled(poolGateConn(1000, 1000, idleEndDs), idleEndDs + 1, kW0Ds));
    EXPECT_FALSE(connIsAckStalled(poolGateConn(1000, 1000, idleEndDs), idleEndDs + kW0Ds, kW0Ds));
    EXPECT_TRUE(
        connIsAckStalled(poolGateConn(1000, 1000, idleEndDs), idleEndDs + kW0Ds + 1, kW0Ds));

    // The oldest chunk was staged long ago but curl accepted bytes recently: not stalled.
    EXPECT_FALSE(connIsAckStalled(poolGateConn(1000, 5400, 1000), 5500, kW0Ds));
    // Staged long ago, a frame came in recently: not stalled.
    EXPECT_FALSE(connIsAckStalled(poolGateConn(5400, 1000, 1000), 5500, kW0Ds));
    // Accepted bytes after the staging: the clock runs from the accept.
    EXPECT_FALSE(connIsAckStalled(poolGateConn(1000, 3000, 2000), 3000 + kW0Ds, kW0Ds));
    EXPECT_TRUE(connIsAckStalled(poolGateConn(1000, 3000, 2000), 3000 + kW0Ds + 1, kW0Ds));

    // The other conditions are unchanged: a pending request, nothing in flight, not OPEN, no
    // stamps.
    EXPECT_FALSE(connIsAckStalled(poolGateConn(1000, 1000, 1000, true), 9000, kW0Ds));
    EXPECT_FALSE(
        connIsAckStalled(ConnStallFacts{true, false, 1000, 1000, false, 1000}, 9000, kW0Ds));
    EXPECT_FALSE(
        connIsAckStalled(ConnStallFacts{false, true, 1000, 1000, false, 1000}, 9000, kW0Ds));
    EXPECT_FALSE(connIsAckStalled(poolGateConn(0, 1000, 1000), 9000, kW0Ds));
    EXPECT_FALSE(connIsAckStalled(poolGateConn(1000, 0, 1000), 9000, kW0Ds));

    // Staging fact 0 (size-class pools, which never pass it): the boundaries of U10 exactly.
    EXPECT_FALSE(connIsAckStalled(poolGateConn(1000, 1000, 0), 1450, kW0Ds));
    EXPECT_TRUE(connIsAckStalled(poolGateConn(1000, 1000, 0), 1451, kW0Ds));
    EXPECT_FALSE(connIsAckStalled(poolGateConn(1000, 1200, 0), 1500, kW0Ds));
    EXPECT_FALSE(connIsAckStalled(poolGateConn(1200, 1000, 0), 1500, kW0Ds));
    EXPECT_FALSE(connIsAckStalled(poolGateConn(0, 1000, 0), 5000, kW0Ds));
    EXPECT_FALSE(connIsAckStalled(poolGateConn(1000, 0, 0), 5000, kW0Ds));
    EXPECT_FALSE(connIsAckStalled(poolGateConn(1000, 1000, 0, true), 5000, kW0Ds));
    // An older staging than both stamps changes nothing either.
    EXPECT_FALSE(connIsAckStalled(poolGateConn(1000, 1000, 900), 1450, kW0Ds));
    EXPECT_TRUE(connIsAckStalled(poolGateConn(1000, 1000, 900), 1451, kW0Ds));
}

TEST(WsRestorePolicy, U10c_StampsNewerThanThePassNeverStall)
{
    // The pass stamp lags fresh stamps (SteadyTime::ds() written after the pass began): a stamp
    // newer than `now` gives a negative age, never a stall.
    EXPECT_FALSE(connIsAckStalled(ConnStallFacts{true, true, 5003, 5003, false}, 5000, kW0Ds));
    EXPECT_FALSE(connIsAckStalled(ConnStallFacts{true, true, 5003, 1000, false}, 5000, kW0Ds));
    EXPECT_FALSE(connIsAckStalled(ConnStallFacts{true, true, 1000, 5003, false}, 5000, kW0Ds));
    // A chunk staged after the pass began, on stamps from long ago.
    EXPECT_FALSE(connIsAckStalled(poolGateConn(1000, 1000, 5003), 5000, kW0Ds));
    EXPECT_FALSE(connIsAckStalled(poolGateConn(1000, 1000, 5000), 5000, kW0Ds));
}

// ---------- U11 ----------

TEST(WsRestorePolicy, U11_SilentStallEpisodes)
{
    // The first fire opens episode 1.
    auto step = silentEpisodeStep(EpisodeState{}, fire(5000, 4000, 100));
    expectState(step.next, 1, 5000, 100);
    EXPECT_FALSE(step.invalidate);
    EpisodeState s = step.next;

    // C = 8 connections of the same stall firing over several passes: one episode.
    for (dstime opened = 4000; opened < 4008; ++opened)
    {
        step = silentEpisodeStep(s, fire(5000 + opened - 4000, opened, 100));
        expectState(step.next, 1, 5000, 100);
        EXPECT_FALSE(step.invalidate);
    }
    // A connection opened exactly at the episode start belongs to it.
    step = silentEpisodeStep(s, fire(5100, 5000, 100));
    expectState(step.next, 1, 5000, 100);

    // A pause does not count.
    step = silentEpisodeStep(s, fire(5200, 5150, 100, true));
    expectState(step.next, 1, 5000, 100);
    EXPECT_FALSE(step.invalidate);
    step = silentEpisodeStep(EpisodeState{}, fire(5200, 5150, 100, true));
    expectState(step.next, 0, 0, 0);

    // A connection opened after the episode began: a new episode.
    step = silentEpisodeStep(s, fire(5600, 5100, 100));
    expectState(step.next, 2, 5600, 100);
    EXPECT_FALSE(step.invalidate);
    s = step.next;

    // A credit closes the episode.
    step = silentEpisodeStep(s, credit(200));
    expectState(step.next, 0, 0, 200);
    EXPECT_FALSE(step.invalidate);
    // No credit advance: nothing changes.
    expectState(silentEpisodeStep(s, credit(100)).next, 2, 5600, 100);

    // Third episode: invalidate.
    step = silentEpisodeStep(s, fire(6200, 5700, 100));
    expectState(step.next, 3, 6200, 100);
    EXPECT_TRUE(step.invalidate);
}

TEST(WsRestorePolicy, U11_FiresOnABlockedSendAreNoSilentEpisode)
{
    // A fire while the worker is still inside a send (a blocking send on a slow link) neither
    // opens an episode nor moves one on, so it never invalidates.
    auto step = silentEpisodeStep(EpisodeState{}, fire(5000, 4000, 100, false, true));
    expectState(step.next, 0, 0, 0);
    EXPECT_FALSE(step.invalidate);

    // The chain: every reconnect blocks in its first send past the window again.
    EpisodeState s;
    for (dstime t = 5000; t < 9000; t += 1000)
    {
        step = silentEpisodeStep(s, fire(t, t - 500, 100, false, true));
        EXPECT_FALSE(step.invalidate);
        s = step.next;
    }
    expectState(s, 0, 0, 0);

    // Inside an open episode: a blocked reconnect neither starts episode 2 nor 3.
    step = silentEpisodeStep(EpisodeState{}, fire(5000, 4000, 100));
    expectState(step.next, 1, 5000, 100);
    s = step.next;
    step = silentEpisodeStep(s, fire(5600, 5100, 100, false, true));
    expectState(step.next, 1, 5000, 100);
    step = silentEpisodeStep(s, fire(5600, 5100, 100));
    expectState(step.next, 2, 5600, 100);
    s = step.next;
    step = silentEpisodeStep(s, fire(6200, 5700, 100, false, true));
    expectState(step.next, 2, 5600, 100);
    EXPECT_FALSE(step.invalidate);
    // The same fire with the worker out of its send is the third silent episode.
    step = silentEpisodeStep(s, fire(6200, 5700, 100));
    expectState(step.next, 3, 6200, 100);
    EXPECT_TRUE(step.invalidate);

    // A paused owner and a blocked send together: unchanged as well. Credits still end the
    // episode.
    expectState(silentEpisodeStep(s, fire(6200, 5700, 100, true, true)).next, 2, 5600, 100);
    expectState(silentEpisodeStep(s, credit(300)).next, 0, 0, 300);
}

TEST(WsRestorePolicy, U11_BlockedSendBoundaryAndVoidedFires)
{
    // A send entered 9 ds before the fire is a send in progress: the fire counts. From 1 s on it
    // is a blocked send: the fire does not count. Not inside a send: counts.
    EXPECT_EQ(kSendBlockedEpisodeMinDs, 10);
    EXPECT_FALSE(sendBlockedForEpisode(5000 - 9, 5000));
    EXPECT_TRUE(sendBlockedForEpisode(5000 - 10, 5000));
    EXPECT_TRUE(sendBlockedForEpisode(5000 - 600, 5000));
    EXPECT_FALSE(sendBlockedForEpisode(0, 5000));
    // Entered after the fire's clock read (a fresh send on another thread): not blocked.
    EXPECT_FALSE(sendBlockedForEpisode(5001, 5000));
    const auto stepAt = [](const EpisodeState& state, const dstime enteredDs, const dstime nowDs)
    {
        return silentEpisodeStep(
            state,
            fire(nowDs, 4000, 100, false, sendBlockedForEpisode(enteredDs, nowDs)));
    };
    expectState(stepAt(EpisodeState{}, 4991, 5000).next, 1, 5000, 100);
    expectState(stepAt(EpisodeState{}, 4990, 5000).next, 0, 0, 0);

    // A fire that counted and was then voided (the connection outlived it, so it was not
    // closed): its episode stays open, and further fires on the same connection, opened before
    // the episode began, are the same episode. Only a credit ends it.
    auto step = silentEpisodeStep(EpisodeState{}, fire(5000, 4000, 100));
    expectState(step.next, 1, 5000, 100);
    EpisodeState s = step.next;
    for (dstime t = 5500; t <= 9500; t += 500)
    {
        step = silentEpisodeStep(s, fire(t, 4000, 100));
        expectState(step.next, 1, 5000, 100);
        EXPECT_FALSE(step.invalidate);
    }
    expectState(silentEpisodeStep(s, credit(200)).next, 0, 0, 200);
}

TEST(WsRestorePolicy, U11_EpisodeOrderIsTheConnectionOpenSequence)
{
    // The reconnect of a fire reached OPEN in the fire's own decisecond. By time it did
    // not open "after the episode began"; by sequence it did (sequences cannot tie).
    auto step = silentEpisodeStep(EpisodeState{}, fireSeq(5000, 3, 4, 100));
    expectState(step.next, 1, 5000, 100);
    EXPECT_EQ(step.next.startSeq, 4u);
    EpisodeState s = step.next;
    step = silentEpisodeStep(s, fireSeq(5000, 5, 5, 100));
    expectState(step.next, 2, 5000, 100);
    EXPECT_EQ(step.next.startSeq, 5u);
    EXPECT_FALSE(step.invalidate);

    // A sibling that opened in the same decisecond before the fire (its sequence is at most the
    // pool's at the fire): the same episode.
    step = silentEpisodeStep(s, fireSeq(5000, 4, 5, 100));
    expectState(step.next, 1, 5000, 100);
    EXPECT_EQ(step.next.startSeq, 4u);

    // C = 8 fired in one pass (sequences 1..8, the pool at 8): one episode.
    s = EpisodeState{};
    for (std::uint64_t seq = 1; seq <= 8; ++seq)
    {
        step = silentEpisodeStep(s, fireSeq(6000, seq, 8, 100));
        s = step.next;
        expectState(s, 1, 6000, 100);
        EXPECT_EQ(s.startSeq, 8u);
    }

    // A connection the pool opened by scaling up after the episode began (not a reconnect)
    // fires: it went silent too, the episode moves on.
    step = silentEpisodeStep(s, fireSeq(6400, 9, 9, 100));
    expectState(step.next, 2, 6400, 100);
    s = step.next;
    // Three in a row on reconnects: invalidate exactly at the third.
    step = silentEpisodeStep(s, fireSeq(6800, 10, 12, 100));
    expectState(step.next, 3, 6800, 100);
    EXPECT_EQ(step.next.startSeq, 12u);
    EXPECT_TRUE(step.invalidate);

    // A credit closes the episode and forgets the sequence.
    step = silentEpisodeStep(s, credit(200));
    expectState(step.next, 0, 0, 200);
    EXPECT_EQ(step.next.startSeq, 0u);

    // A neutral fire (blocked send) opens nothing; the fire on its reconnect is counted and
    // opens episode 1, the next reconnect's fire moves it to 2.
    step = silentEpisodeStep(EpisodeState{}, fireSeq(7000, 3, 3, 100, false, true));
    expectState(step.next, 0, 0, 0);
    step = silentEpisodeStep(step.next, fireSeq(7500, 4, 4, 100));
    expectState(step.next, 1, 7500, 100);
    step = silentEpisodeStep(step.next, fireSeq(8000, 5, 5, 100));
    expectState(step.next, 2, 8000, 100);
}

TEST(WsRestorePolicy, U11_LeftConnectionsAfterACreditOpenOneEpisode)
{
    // A partial heal: the first fire takes connection 1 (pool sequence 3); its reconnect (4)
    // credits, which closes the episode; the connections left from the fire (2 and 3) fire
    // later. The first of them opens episode 1 again, the second belongs to it: a partial heal
    // never invalidates the URL faster than a full one.
    auto step = silentEpisodeStep(EpisodeState{}, fireSeq(5000, 1, 3, 0));
    expectState(step.next, 1, 5000, 0);
    step = silentEpisodeStep(step.next, credit(3 * kMiB));
    expectState(step.next, 0, 0, 3 * kMiB);
    step = silentEpisodeStep(step.next, fireSeq(5300, 2, 4, 3 * kMiB));
    expectState(step.next, 1, 5300, 3 * kMiB);
    EXPECT_EQ(step.next.startSeq, 4u);
    EXPECT_FALSE(step.invalidate);
    step = silentEpisodeStep(step.next, fireSeq(5301, 3, 4, 3 * kMiB));
    expectState(step.next, 1, 5300, 3 * kMiB);
    EXPECT_FALSE(step.invalidate);
}

TEST(WsRestorePolicy, U11_AVoidFireOnALeftConnectionKeepsItLeft)
{
    // The stall fire at 1000 on connection X (open sequence 2, the pool at 3). The worker finds it
    // void by send progress (a send that blocked returned at 1005); X heard no frame. X is still
    // left from that fire: its next fire uses the stall fire's rate, keeps the stall fire and
    // stays in the same episode, so a void fire never lets a left connection raise an episode.
    PinnedStallState stall;
    stall.resetAt(500, 0);
    stall.noteFire(1000, PinnedWindow{kW0Ds, 2e6, RateSrc::Hist}, false);
    auto step = silentEpisodeStep(EpisodeState{}, fireSeq(1000, 2, 3, 0));
    expectState(step.next, 1, 1000, 0);
    EXPECT_FALSE(forceReconnectStillDue(honour(true, 1000, 600, 1005)));
    EXPECT_TRUE(connLeftFromStallFire(600, 700, stall.lastFireDs));
    const PinnedWindow w = pinnedConnStallWindow(
        PinnedWindowFacts{RateEstimate{50000, RateSrc::Pool, 500}, 8 * kMiB, kW0Ds},
        stall);
    EXPECT_DOUBLE_EQ(w.rpBps, 2e6);
    stall.noteFire(1100, w, true);
    EXPECT_EQ(stall.lastFireDs, 1000);
    EXPECT_DOUBLE_EQ(stall.rateAtFireBps, 2e6);
    step = silentEpisodeStep(step.next, fireSeq(1100, 2, 3, 0));
    expectState(step.next, 1, 1000, 0);
    EXPECT_FALSE(step.invalidate);
}

// ---------- U13 ----------

TEST(WsRestorePolicy, U13_ReleaseGraceOfAnUnhonouredFire)
{
    // clamp(2 * Fsend / rate, 10 s, W_MAX), the rate the fire used whatever its source.
    EXPECT_EQ(releaseGraceDs(static_cast<std::uint32_t>(kMiB), 20000, RateSrc::Pool), 1049);
    EXPECT_EQ(releaseGraceDs(64 * 1024, 20000, RateSrc::Pool), kRelGraceMinDs);
    EXPECT_EQ(releaseGraceDs(static_cast<std::uint32_t>(4 * kMiB), 50000, RateSrc::Hist), 1678);
    // R_P = 0: W_MAX.
    EXPECT_EQ(releaseGraceDs(static_cast<std::uint32_t>(kMiB), 0, RateSrc::Engine),
              kPinWindowMaxDs);
    // No estimate: the floor rate; a 1 MiB frame waits W_MAX.
    EXPECT_EQ(releaseGraceDs(static_cast<std::uint32_t>(kMiB), kPinRateFloorBps, RateSrc::Floor),
              kPinWindowMaxDs);
    // The worker is not inside a send (e.g. a stuck read): 10 s.
    EXPECT_EQ(releaseGraceDs(0, 20000, RateSrc::Pool), kRelGraceMinDs);
}

TEST(WsRestorePolicy, U13_UnhonouredFireReleasesTheTurnAfterItsGrace)
{
    const auto facts = [](const dstime nowDs, const bool pending, const double rate)
    {
        return UnhonouredFacts{nowDs,
                               1000,
                               pending,
                               static_cast<std::uint32_t>(kMiB),
                               rate,
                               RateSrc::Pool};
    };
    EXPECT_FALSE(unhonouredReleaseDue(facts(1000 + 1049 - 1, true, 20000)).release);
    const auto due = unhonouredReleaseDue(facts(1000 + 1049, true, 20000));
    EXPECT_TRUE(due.release);
    EXPECT_EQ(due.graceDs, 1049);
    // Honoured meanwhile: nothing to release.
    EXPECT_FALSE(unhonouredReleaseDue(facts(1000 + 5000, false, 20000)).release);
    // R_P = 0: W_MAX.
    EXPECT_FALSE(unhonouredReleaseDue(facts(1000 + kPinWindowMaxDs - 1, true, 0)).release);
    EXPECT_TRUE(unhonouredReleaseDue(facts(1000 + kPinWindowMaxDs, true, 0)).release);
}

TEST(WsRestorePolicy, U13_NoReleaseWhileTheWorkerWritesAFrame)
{
    // Fire at 1000 on a 1 MiB frame at 20 kB/s: grace 1049 ds.
    const auto facts = [](const dstime nowDs, const bool inSend)
    {
        UnhonouredFacts f{nowDs,
                          1000,
                          true,
                          static_cast<std::uint32_t>(inSend ? kMiB : 0),
                          20000,
                          RateSrc::Pool};
        f.workerInSend = inSend;
        f.lastInboundDs = 400;
        f.lastSendDs = 400;
        return f;
    };
    // Schannel writes the whole frame inside one send on a slow link: the fire is not
    // unhonoured, however long the send takes, and the grace it reports stays the same.
    auto due = unhonouredReleaseDue(facts(1000 + kPinWindowMaxDs, true));
    EXPECT_FALSE(due.release);
    EXPECT_EQ(due.graceDs, 1049);
    UnhonouredFacts frozen = facts(1500 + kPinWindowMaxDs, true);
    frozen.resumeDs = 1500;
    EXPECT_FALSE(unhonouredReleaseDue(frozen).release);

    // A worker stuck outside a send (a local read, a lock convoy) with a silent connection:
    // released 10 s after the fire, as before.
    EXPECT_FALSE(unhonouredReleaseDue(facts(1000 + kRelGraceMinDs - 1, false)).release);
    EXPECT_TRUE(unhonouredReleaseDue(facts(1000 + kRelGraceMinDs, false)).release);

    // The send returned with bytes accepted, or a frame came in, at or after the fire: the
    // fire is void-in-waiting (the worker reaches the honour read next), never released, even
    // between the send's return and the honour.
    UnhonouredFacts accepted = facts(1000 + kPinWindowMaxDs, false);
    accepted.lastSendDs = 1050;
    EXPECT_FALSE(unhonouredReleaseDue(accepted).release);
    accepted.lastSendDs = 1000; // in the fire's own decisecond: progress after the fire
    EXPECT_FALSE(unhonouredReleaseDue(accepted).release);
    UnhonouredFacts inbound = facts(1000 + kPinWindowMaxDs, false);
    inbound.lastInboundDs = 1000;
    EXPECT_FALSE(unhonouredReleaseDue(inbound).release);
    // Progress only before the fire: released.
    accepted.lastSendDs = 999;
    EXPECT_TRUE(unhonouredReleaseDue(accepted).release);
}

// ---------- U14 ----------

TEST(WsRestorePolicy, U14_FinishedPinnedPoolRetiresAfterItsGrace)
{
    // The last live reference completed (its hint remains until remove()): retire after 4 s.
    EXPECT_TRUE(pinnedPoolRetireDue(finishedPool(10000, 10000 - kPinnedRetireGraceDs)));
    EXPECT_FALSE(pinnedPoolRetireDue(finishedPool(10000, 10000 - kPinnedRetireGraceDs + 1)));

    // A sibling still uploading keeps it.
    RetireFacts sibling = finishedPool(10000, 0);
    sibling.hasLiveReference = true;
    EXPECT_FALSE(pinnedPoolRetireDue(sibling));
    // Work left (in flight, resends): kept.
    RetireFacts busy = finishedPool(10000, 9000);
    busy.hasNoLiveWork = false;
    busy.hasNoWork = false;
    EXPECT_FALSE(pinnedPoolRetireDue(busy));
    // Already retiring, or not pinned: nothing to do.
    RetireFacts retiring = finishedPool(10000, 9000);
    retiring.retiring = true;
    EXPECT_FALSE(pinnedPoolRetireDue(retiring));
    RetireFacts classPool = finishedPool(10000, 9000);
    classPool.pinned = false;
    EXPECT_FALSE(pinnedPoolRetireDue(classPool));

    // The keep-alive rule still retires a pool nobody references.
    RetireFacts idle = finishedPool(10000, 9990);
    idle.hasReference = false;
    idle.lastActiveDs = idle.passNowDs - 601;
    EXPECT_TRUE(pinnedPoolRetireDue(idle));

    // A pool without a live reference is not stamped active by a refresh, so the keep-alive
    // clock is not reset under it.
    EXPECT_TRUE(pinnedPoolBumpExempt(true, 9960));
    EXPECT_FALSE(pinnedPoolBumpExempt(true, 0));
    EXPECT_FALSE(pinnedPoolBumpExempt(false, 9960));
}

TEST(WsRestorePolicy, U14_LingeringPinnedPoolSkipsReconnect)
{
    // A finished pinned pool in its grace does not re-handshake after a close.
    EXPECT_TRUE(pinnedPoolSkipsReconnect(true, 9960));
    // A live reference (a file of its URL still to send, waiting or retrying): it reconnects.
    EXPECT_FALSE(pinnedPoolSkipsReconnect(true, 0));
    // Size-class pools always reconnect.
    EXPECT_FALSE(pinnedPoolSkipsReconnect(false, 9960));
    EXPECT_FALSE(pinnedPoolSkipsReconnect(false, 0));
}

// ---------- U15 ----------

TEST(WsRestorePolicy, U15_FireTheConnectionOutlivedIsVoid)
{
    constexpr dstime fireDs = 5000;
    // Stamps as they were when the fire was set (both older than fire - w): due.
    EXPECT_TRUE(forceReconnectStillDue(honour(true, fireDs, fireDs - 500, fireDs - 500)));
    // curl accepted bytes after the fire (a send that blocked while it was set, then returned):
    // void.
    EXPECT_FALSE(forceReconnectStillDue(honour(true, fireDs, fireDs - 500, fireDs + 1)));
    EXPECT_FALSE(forceReconnectStillDue(honour(true, fireDs, fireDs - 500, fireDs + 80)));
    // A frame came in after the fire (read before acting on it): void.
    EXPECT_FALSE(forceReconnectStillDue(honour(true, fireDs, fireDs + 1, fireDs - 500)));
    EXPECT_FALSE(forceReconnectStillDue(honour(true, fireDs, fireDs + 3, fireDs + 2)));
    // A stamp equal to the fire's pass stamp: the fire needed both stamps older than the pass
    // stamp minus the window, so a stamp at the pass stamp was written after the manager read
    // it: progress after the fire (the decisecond tie, here on the void rule): void.
    EXPECT_FALSE(forceReconnectStillDue(honour(true, fireDs, fireDs, fireDs)));
    EXPECT_FALSE(forceReconnectStillDue(honour(true, fireDs, fireDs - 500, fireDs)));
    EXPECT_FALSE(forceReconnectStillDue(honour(true, fireDs, fireDs, fireDs - 500)));
    // One decisecond before the pass stamp: not after the fire.
    EXPECT_TRUE(forceReconnectStillDue(honour(true, fireDs, fireDs - 1, fireDs - 1)));
    // Never stamped (0): no progress.
    EXPECT_TRUE(forceReconnectStillDue(honour(true, fireDs, 0, fireDs - 500)));
    EXPECT_TRUE(forceReconnectStillDue(honour(true, fireDs, 0, 0)));
    // No fire time known: honoured.
    EXPECT_TRUE(forceReconnectStillDue(honour(true, 0, fireDs + 1, fireDs + 1)));
    // Size-class pools always honour, whatever the connection did.
    EXPECT_TRUE(forceReconnectStillDue(honour(false, fireDs, fireDs + 1, fireDs + 1)));
    EXPECT_TRUE(forceReconnectStillDue(honour(false, fireDs, fireDs - 500, fireDs - 500)));
}

TEST(WsRestorePolicy, U15_RegisteredResidualsAreVoidOnceTheWorkerMovesOn)
{
    constexpr dstime w = kW0Ds;
    // Throttle expiry (no new stamp at the expiry): the pass that sees the throttle end fires on
    // stamps as old as the throttle; the worker resumes within 100 ms and curl accepts the next
    // bytes, so the fire is void when the worker takes it.
    constexpr dstime throttleFrameDs = 1000;
    constexpr dstime expiryFireDs = throttleFrameDs + 3 * w;
    EXPECT_TRUE(
        connIsAckStalled(poolGateConn(throttleFrameDs, throttleFrameDs, 900), expiryFireDs, w));
    EXPECT_FALSE(
        forceReconnectStillDue(honour(true, expiryFireDs, throttleFrameDs, expiryFireDs + 1)));
    // The server stays silent after the expiry and nothing goes out: due.
    EXPECT_TRUE(
        forceReconnectStillDue(honour(true, expiryFireDs, throttleFrameDs, throttleFrameDs)));

    // Worker stuck outside a send for longer than the window (slow local read, lock convoy,
    // CPU starvation): it could not read the acks. The fire is set; the worker's read before
    // acting on it takes in the ack that arrived meanwhile: void.
    constexpr dstime stuckFromDs = 2000;
    constexpr dstime stuckFireDs = stuckFromDs + w + 1;
    EXPECT_TRUE(
        connIsAckStalled(poolGateConn(stuckFromDs, stuckFromDs, stuckFromDs - 10), stuckFireDs, w));
    EXPECT_FALSE(forceReconnectStillDue(honour(true, stuckFireDs, stuckFireDs + 2, stuckFromDs)));
    // Nothing had arrived: due (one counted episode; the next credit ends it).
    EXPECT_TRUE(forceReconnectStillDue(honour(true, stuckFireDs, stuckFromDs, stuckFromDs)));
}

// ---------- U16 ----------

TEST(WsRestorePolicy, U16_PollOverrunIsAFreeze)
{
    // The manager's poll waits at most 0.5 s; one that returns more than 10 s later overran.
    EXPECT_EQ(kPollFreezeDs, 100);
    EXPECT_FALSE(pollOverrunIsFreeze(1000, 1005));
    EXPECT_FALSE(pollOverrunIsFreeze(1000, 1000 + kPollFreezeDs));
    EXPECT_TRUE(pollOverrunIsFreeze(1000, 1000 + kPollFreezeDs + 1));
    EXPECT_TRUE(pollOverrunIsFreeze(1000, 1000 + 36000));
    // No start stamp (never polled): no freeze.
    EXPECT_FALSE(pollOverrunIsFreeze(0, 5000));
}

TEST(WsRestorePolicy, U16_FiresWithinTheWindowAfterAFreezeAreNoSilentEpisode)
{
    constexpr dstime w = kW0Ds;
    constexpr dstime resumeDs = 5000;
    // Within the fire's window of the end of a freeze: the stamps may have aged in the freeze.
    EXPECT_TRUE(afterFreezeForEpisode(resumeDs, resumeDs, w));
    EXPECT_TRUE(afterFreezeForEpisode(resumeDs, resumeDs + w, w));
    // One decisecond later the connection has been silent for a whole window of run time.
    EXPECT_FALSE(afterFreezeForEpisode(resumeDs, resumeDs + w + 1, w));
    // No freeze detected: today's rule.
    EXPECT_FALSE(afterFreezeForEpisode(0, resumeDs, w));

    const auto fireAfter = [](const dstime nowDs,
                              const std::uint64_t connSeq,
                              const std::uint64_t poolSeq,
                              const bool afterFreeze)
    {
        EpisodeFacts f = fireSeq(nowDs, connSeq, poolSeq, 100);
        f.afterFreeze = afterFreeze;
        return f;
    };
    // Such a fire neither opens nor moves an episode on.
    auto step = silentEpisodeStep(EpisodeState{}, fireAfter(5000, 1, 1, true));
    expectState(step.next, 0, 0, 0);
    step = silentEpisodeStep(EpisodeState{}, fireAfter(5000, 1, 1, false));
    expectState(step.next, 1, 5000, 100);
    EpisodeState s = step.next;
    step = silentEpisodeStep(s, fireAfter(5600, 2, 2, true));
    expectState(step.next, 1, 5000, 100);
    EXPECT_FALSE(step.invalidate);

    // Three suspensions in a row, no credit in between; after each resume the
    // first pass fires on stamps aged in the freeze, the reconnect is frozen again before its
    // first credit. Today's rule counted 1, 2, 3 and invalidated; none counts now.
    s = EpisodeState{};
    std::uint64_t seq = 1;
    for (dstime resume = 10000; resume < 40000; resume += 10000)
    {
        step = silentEpisodeStep(
            s,
            fireAfter(resume + 2, seq, seq, afterFreezeForEpisode(resume, resume + 2, w)));
        s = step.next;
        ++seq;
        EXPECT_FALSE(step.invalidate);
    }
    expectState(s, 0, 0, 0);

    // A server that stays silent after the resume is still detected: the reconnect's fire a
    // window later counts, and so do the next ones.
    s = EpisodeState{};
    step = silentEpisodeStep(s, fireAfter(10002, 1, 1, afterFreezeForEpisode(10000, 10002, w)));
    s = step.next;
    for (int round = 1; round <= 3; ++round)
    {
        const dstime now = 10002 + round * (w + 5);
        const auto seq = static_cast<std::uint64_t>(1 + round);
        step = silentEpisodeStep(s, fireAfter(now, seq, seq, afterFreezeForEpisode(10000, now, w)));
        s = step.next;
        EXPECT_EQ(s.episode, round);
    }
    EXPECT_TRUE(step.invalidate);
}

TEST(WsRestorePolicy, U16_AFreezeIsNoTimeAFireWentUnhonoured)
{
    const auto facts = [](const dstime nowDs, const dstime resumeDs)
    {
        return UnhonouredFacts{nowDs,
                               1000,
                               true,
                               static_cast<std::uint32_t>(kMiB),
                               20000,
                               RateSrc::Pool,
                               resumeDs};
    };
    // Grace 1049 ds. A freeze ended 50 ds after the fire: the grace counts from the resume.
    EXPECT_FALSE(unhonouredReleaseDue(facts(1000 + 1049, 1050)).release);
    EXPECT_FALSE(unhonouredReleaseDue(facts(1050 + 1049 - 1, 1050)).release);
    EXPECT_TRUE(unhonouredReleaseDue(facts(1050 + 1049, 1050)).release);
    // A freeze before the fire, or none: from the fire, as before.
    EXPECT_TRUE(unhonouredReleaseDue(facts(1000 + 1049, 900)).release);
    EXPECT_TRUE(unhonouredReleaseDue(facts(1000 + 1049, 0)).release);
}

// ---------- U17 ----------

TEST(WsRestorePolicy, U17_ArmedInvalidationWaitsForItsFireAndIsCancelledByProgress)
{
    // Armed at the third episode, voids counted 7 at that time.
    ArmedInvalidationFacts f;
    f.armed = true;
    f.episode = 3;
    f.honourVoids = 7;
    f.honourVoidsAtArm = 7;
    // Its fire (or a sibling's) is still pending: wait for the worker.
    f.anyFirePending = true;
    EXPECT_EQ(armedInvalidationStep(f), ArmedInvalidationAction::Keep);
    // Every fire carried out as due, no progress: invalidate.
    f.anyFirePending = false;
    EXPECT_EQ(armedInvalidationStep(f), ArmedInvalidationAction::Queue);
    // A fire found void since the arm (the connection outlived the stall): cancel, whether or not
    // another fire is still pending.
    f.honourVoids = 8;
    EXPECT_EQ(armedInvalidationStep(f), ArmedInvalidationAction::CancelVoid);
    f.anyFirePending = true;
    EXPECT_EQ(armedInvalidationStep(f), ArmedInvalidationAction::CancelVoid);
    f.honourVoids = 7;
    f.anyFirePending = false;
    // Credit since the episode began (read with the void, or on another connection): cancel,
    // even if the per-pass credit step has not reset the episode yet.
    f.creditSinceEpisode = true;
    EXPECT_EQ(armedInvalidationStep(f), ArmedInvalidationAction::CancelCredit);
    f.creditSinceEpisode = false;
    f.episode = 0; // the credit step already ran
    EXPECT_EQ(armedInvalidationStep(f), ArmedInvalidationAction::CancelCredit);
    f.episode = 3;
    // A retiring pool drops it (a newer pool of the URL must not be invalidated
    // by it), before anything else.
    f.retiring = true;
    EXPECT_EQ(armedInvalidationStep(f), ArmedInvalidationAction::CancelRetiring);
    f.honourVoids = 9;
    EXPECT_EQ(armedInvalidationStep(f), ArmedInvalidationAction::CancelRetiring);
    f.retiring = false;
    f.honourVoids = 7;
    // Not armed, or already queued: nothing.
    f.armed = false;
    EXPECT_EQ(armedInvalidationStep(f), ArmedInvalidationAction::None);
    f.armed = true;
    f.queued = true;
    EXPECT_EQ(armedInvalidationStep(f), ArmedInvalidationAction::None);

    EXPECT_STREQ(armedInvalidationCancelName(ArmedInvalidationAction::CancelVoid), "void");
    EXPECT_STREQ(armedInvalidationCancelName(ArmedInvalidationAction::CancelCredit), "credit");
    EXPECT_STREQ(armedInvalidationCancelName(ArmedInvalidationAction::CancelRetiring), "retire");
}

TEST(WsRestorePolicy, U17_ArmedStateOutlivesAReAdmissionAndEpisodesStopAtThree)
{
    // The admission of the URL (resetAt) does not drop an armed invalidation.
    PinnedStallState stall;
    stall.episode = EpisodeState{3, 5000, 100, 12};
    stall.invalidationArmed = true;
    stall.honourVoidsAtArm = 4;
    stall.resetAt(6000, 100);
    EXPECT_TRUE(stall.invalidationArmed);
    EXPECT_EQ(stall.honourVoidsAtArm, 4u);
    EXPECT_EQ(stall.episode.episode, 3);
    EXPECT_EQ(stall.episode.startSeq, 12u);
    EXPECT_EQ(stall.admittedDs, 6000);
    // Not armed: a fresh state, as before.
    PinnedStallState plain;
    plain.episode = EpisodeState{2, 5000, 100, 9};
    plain.resetAt(6000, 150);
    EXPECT_FALSE(plain.invalidationArmed);
    EXPECT_EQ(plain.episode.episode, 0);
    EXPECT_EQ(plain.episode.creditAtStart, 150u);

    // A counted fire on a newer connection at episode 3 (the arm was cancelled
    // by a void, or the L3 waits) keeps the count at 3 and moves the sequence on; it asks for
    // the invalidation again.
    const auto step = silentEpisodeStep(EpisodeState{3, 5000, 100, 12}, fireSeq(5600, 13, 14, 100));
    expectState(step.next, 3, 5600, 100);
    EXPECT_EQ(step.next.startSeq, 14u);
    EXPECT_TRUE(step.invalidate);
}

TEST(WsRestorePolicy, U17_FireOwnersAndTheUnhonouredScan)
{
    // Every chunk on the firing connection belongs to a paused or held file: held.
    EXPECT_TRUE(connOwnersHeldForEpisode(2, 2, false));
    // One chunk of a file that is sending (or whose file is gone): not held, whatever the
    // pool's current file is.
    EXPECT_FALSE(connOwnersHeldForEpisode(2, 1, true));
    EXPECT_FALSE(connOwnersHeldForEpisode(3, 0, true));
    // No chunk in flight: the pool's current file decides.
    EXPECT_TRUE(connOwnersHeldForEpisode(0, 0, true));
    EXPECT_FALSE(connOwnersHeldForEpisode(0, 0, false));

    // The unhonoured-fire scan skips a retiring pool, a class pool, a waiting one and a released
    // one.
    EXPECT_TRUE(unhonouredScanApplies(true, false, true, false));
    EXPECT_FALSE(unhonouredScanApplies(true, true, true, false));
    EXPECT_FALSE(unhonouredScanApplies(false, false, true, false));
    EXPECT_FALSE(unhonouredScanApplies(true, false, false, false));
    EXPECT_FALSE(unhonouredScanApplies(true, false, true, true));
}

// ---------- U18 ----------

TEST(WsRestorePolicy, U18_AHolderStuckInASendWithNoProgressYieldsAfterTheLongestWindow)
{
    const auto stuck = [](const dstime nowDs, const dstime progressDs, const bool inSend)
    {
        SendStuckFacts f;
        f.workerInSend = inSend;
        f.lastProgressDs = progressDs;
        f.nowDs = nowDs;
        return f;
    };
    // No accepted bytes and no server frame since 1000, a worker inside a send: the turn goes
    // after 10 min, not a decisecond earlier.
    EXPECT_FALSE(sendStuckYieldDue(stuck(1000 + kPinWindowMaxDs - 1, 1000, true)));
    EXPECT_TRUE(sendStuckYieldDue(stuck(1000 + kPinWindowMaxDs, 1000, true)));
    // Any progress restarts the clock.
    EXPECT_FALSE(sendStuckYieldDue(stuck(1000 + kPinWindowMaxDs, 3000, true)));
    EXPECT_TRUE(sendStuckYieldDue(stuck(3000 + kPinWindowMaxDs, 3000, true)));
    // Not inside a send (a silent server with the send returning, or a stuck reader): this rule
    // does not apply; the episodes, the unhonoured-fire release and the turn limit do.
    EXPECT_FALSE(sendStuckYieldDue(stuck(1000 + 10 * kPinWindowMaxDs, 1000, false)));
    // A freeze is no time without progress: counted from the resume when it is later.
    SendStuckFacts frozen = stuck(4000 + kPinWindowMaxDs - 1, 1000, true);
    frozen.resumeDs = 4000;
    EXPECT_FALSE(sendStuckYieldDue(frozen));
    frozen.nowDs = 4000 + kPinWindowMaxDs;
    EXPECT_TRUE(sendStuckYieldDue(frozen));
    SendStuckFacts earlyFreeze = stuck(1000 + kPinWindowMaxDs, 1000, true);
    earlyFreeze.resumeDs = 900;
    EXPECT_TRUE(sendStuckYieldDue(earlyFreeze));
    // Never stamped (no progress ever): from the send's start is unknown, nothing yields here;
    // the turn limit covers it.
    EXPECT_FALSE(sendStuckYieldDue(stuck(1000 + kPinWindowMaxDs, 0, true)));

    // The clock starts at the send: a connection idle for 20 min whose first send began 1 min
    // ago has not been stuck in a send for 10 min; one whose send began 10 min ago has.
    constexpr dstime now = 50000;
    SendStuckFacts idleThenSend = stuck(now, now - 12000, true);
    idleThenSend.sendEnteredDs = now - 600;
    EXPECT_FALSE(sendStuckYieldDue(idleThenSend));
    idleThenSend.sendEnteredDs = now - kPinWindowMaxDs;
    EXPECT_TRUE(sendStuckYieldDue(idleThenSend));
    idleThenSend.sendEnteredDs = now - kPinWindowMaxDs + 1;
    EXPECT_FALSE(sendStuckYieldDue(idleThenSend));

    // A shortened window (test hook): the same rule at 60 s.
    SendStuckFacts shortWindow = stuck(1000 + 600, 1000, true);
    shortWindow.windowDs = 600;
    EXPECT_TRUE(sendStuckYieldDue(shortWindow));
    shortWindow.nowDs = 1000 + 599;
    EXPECT_FALSE(sendStuckYieldDue(shortWindow));
}

TEST(WsRestorePolicy, U10d_AWindowFromTheRateBeforeAnAbruptSlowdown)
{
    // The pool credited at 845 kB/s, then the link dropped to 8 kB/s. With 1 MiB in flight the
    // window is the class window W0 (the drain at the old rate is 2.5 s). A gap of 5.2 s
    // between two accepted writes on a live connection then outlasts a 5 s W0 (a test hook) and
    // the connection is fired on; with the default W0 of 45 s it is not. The window follows the
    // pool rate, not the link's current one.
    const RateEstimate oldRate{845626, RateSrc::Pool, 0};
    constexpr dstime hookedW0 = 50;
    const dstime hooked = pinnedStallWindow(PinnedWindowFacts{oldRate, kMiB, hookedW0}).windowDs;
    EXPECT_EQ(hooked, hookedW0);
    const dstime lastAccept = 10000;
    const dstime now = lastAccept + 52;
    EXPECT_TRUE(
        connIsAckStalled(poolGateConn(lastAccept - 200, lastAccept, lastAccept), now, hooked));
    const dstime realW = pinnedStallWindow(PinnedWindowFacts{oldRate, kMiB, kW0Ds}).windowDs;
    EXPECT_EQ(realW, kW0Ds);
    EXPECT_FALSE(
        connIsAckStalled(poolGateConn(lastAccept - 200, lastAccept, lastAccept), now, realW));
    // At the default W0 a live connection is fired on only when its accept gap exceeds 45 s.
    EXPECT_TRUE(connIsAckStalled(poolGateConn(lastAccept - 200, lastAccept, lastAccept),
                                 lastAccept + kW0Ds + 1,
                                 realW));
}

// ---------- Helpers and log vocabulary ----------

TEST(WsRestorePolicy, SizeClassUrlHashAndLogVocabulary)
{
    const std::vector<m_off_t> maxima{1048576, 10485760, 0};
    EXPECT_FALSE(classIndexForSize({}, 5).has_value());
    EXPECT_EQ(classIndexForSize(maxima, 0), 0);
    EXPECT_EQ(classIndexForSize(maxima, 1048575), 0);
    EXPECT_EQ(classIndexForSize(maxima, 1048576), 1);
    EXPECT_EQ(classIndexForSize(maxima, 50000000), 2); // unbounded last class
    EXPECT_EQ(classIndexForSize({100, 200}, 500), 1); // clamped to the last class

    // First 8 lower-case hex digits of SHA-256.
    EXPECT_EQ(wsUrlHash8("abc"), "ba7816bf");
    EXPECT_EQ(wsUrlHash8(""), "e3b0c442");
#ifndef NDEBUG
    const std::string url = "wss://upload.example.invalid/ws/token";
    EXPECT_EQ(wsUrlHash8(url), ::mega::ws::UploadEngine::urlHashForTesting(url));
#endif

    EXPECT_STREQ(wsCloseReasonName(WsCloseReason::AckStall), "ackstall");
    EXPECT_STREQ(wsCloseReasonName(WsCloseReason::Idle), "idle");
    EXPECT_STREQ(wsCloseReasonName(WsCloseReason::Exit), "exit");
    EXPECT_STREQ(wsRefreshReasonName(WsRefreshReason::ServerTimeout), "servertimeout");
    EXPECT_STREQ(wsRefreshReasonName(WsRefreshReason::PreAdmission), "preadmission");
    EXPECT_STREQ(rateSrcName(RateSrc::Hist), "hist");
    EXPECT_STREQ(rateSrcName(RateSrc::Floor), "floor");
}

#endif // MEGA_USE_WSUPLOAD
