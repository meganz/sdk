/**
 * @file src/transfer/ws/ws_restore_policy.cpp
 * @brief Pure policy functions for restored (pinned) websocket uploads. See
 *        mega/transfer/ws/ws_restore_policy.h.
 *
 * (c) 2026 by MEGA Privacy Kft, Csomad, Hungary
 *
 * This file is part of the MEGA SDK - Client Access Engine.
 *
 * Applications using the MEGA API must present a valid application key
 * and comply with the rules set forth in the Terms of Service.
 *
 * @copyright Simplified (2-clause) BSD License.
 */

#ifdef MEGA_USE_WSUPLOAD

#include "mega/transfer/ws/ws_restore_policy.h"

#include "mega/utils.h" // Utils::stringToHex

#include <algorithm>
#include <cctype>
#include <cmath>

namespace mega
{
namespace ws
{

namespace
{
constexpr double kDsPerSecondF = 10.0;

// Same arithmetic as SteadyTime::difference (wsupload_internal.h), which the engine's own
// comparisons use.
std::int32_t differenceDs(const dstime a, const dstime b) noexcept
{
    return static_cast<std::int32_t>(a - b);
}

dstime clampWindowDs(const double ds, const dstime lowDs, const dstime highDs) noexcept
{
    if (!(ds < static_cast<double>(highDs)))
    {
        return std::max(lowDs, highDs);
    }
    return std::max(lowDs, static_cast<dstime>(std::llround(ds)));
}
} // namespace

// ---------- Log vocabulary ----------

const char* wsCloseReasonName(const WsCloseReason reason) noexcept
{
    switch (reason)
    {
        case WsCloseReason::AckStall:
            return "ackstall";
        case WsCloseReason::Disconnect:
            return "disconnect";
        case WsCloseReason::Recv:
            return "recv";
        case WsCloseReason::Send:
            return "send";
        case WsCloseReason::Idle:
            return "idle";
        case WsCloseReason::Shed:
            return "shed";
        case WsCloseReason::Exit:
            return "exit";
        case WsCloseReason::Other:
            break;
    }
    return "other";
}

const char* wsRefreshReasonName(const WsRefreshReason reason) noexcept
{
    switch (reason)
    {
        case WsRefreshReason::Start:
            return "start";
        case WsRefreshReason::Freshness:
            return "freshness";
        case WsRefreshReason::ServerTimeout:
            return "servertimeout";
        case WsRefreshReason::HandshakeFail:
            return "handshakefail";
        case WsRefreshReason::Distress:
            return "distress";
        case WsRefreshReason::PreAdmission:
            return "preadmission";
        case WsRefreshReason::Test:
            return "test";
    }
    return "other";
}

const char* pinnedInvalidationReasonName(const PinnedInvalidationReason reason) noexcept
{
    return reason == PinnedInvalidationReason::Age ? "age" : "stall";
}

const char* rateSrcName(const RateSrc src) noexcept
{
    switch (src)
    {
        case RateSrc::Class:
            return "class";
        case RateSrc::Pool:
            return "pool";
        case RateSrc::Engine:
            return "engine";
        case RateSrc::Hist:
            return "hist";
        case RateSrc::Floor:
            return "floor";
    }
    return "class";
}

std::string wsUrlHash8(const std::string& url)
{
    HashSHA256 hash;
    hash.add(reinterpret_cast<const byte*>(url.data()), static_cast<unsigned>(url.size()));
    std::string digest;
    hash.get(&digest);
    std::string hex = Utils::stringToHex(digest.substr(0, 4)); // upper case
    std::transform(hex.begin(),
                   hex.end(),
                   hex.begin(),
                   [](const unsigned char c)
                   {
                       return static_cast<char>(std::tolower(c));
                   });
    return hex;
}

// ---------- Ack-stall watchdog ----------

WatchdogMode ackStallWatchdogApplies(const WatchdogPoolFacts& facts) noexcept
{
    // Disabled, or the server is throttling the pool: no watchdog, whatever the pool.
    if (!facts.enabled || facts.throttledByServer)
    {
        return WatchdogMode::None;
    }
    // A restored (pinned) pool is watched on its own inbound stamp while its URL is admitted; a
    // waiting one sends nothing, and a retiring one keeps no watchdog (its URL may be admitted for
    // a newer pool). Size-class pools, retiring ones included, keep the engine-wide gate.
    if (facts.pinned)
    {
        return facts.admitted && !facts.retiring ? WatchdogMode::PoolGate : WatchdogMode::None;
    }
    return WatchdogMode::EngineGate;
}

bool connIsAckStalled(const ConnStallFacts& facts,
                      const dstime nowDs,
                      const dstime windowDs) noexcept
{
    // A connection is hung only if both the server acks and our own send progress have been
    // silent for longer than the window while it holds in-flight chunks; a pending force-reconnect
    // is not fired twice. When the staging of the oldest chunk in flight is given, the send side
    // is silent only from the later of that staging and the last accepted bytes: a chunk staged
    // after an idle period has been owed for no longer than since its staging.
    dstime sendSinceDs = facts.lastSendDs;
    if (facts.oldestInFlightStagedDs && differenceDs(facts.oldestInFlightStagedDs, sendSinceDs) > 0)
    {
        sendSinceDs = facts.oldestInFlightStagedDs;
    }
    return facts.open && facts.hasInFlight && facts.lastInboundDs && facts.lastSendDs &&
           differenceDs(nowDs, facts.lastInboundDs) > windowDs &&
           differenceDs(nowDs, sendSinceDs) > windowDs && !facts.forceReconnectPending;
}

// ---------- Honouring a fire ----------

bool forceReconnectStillDue(const HonourFacts& facts) noexcept
{
    // Size-class pools honour every fire, and so does a request whose fire time is unknown.
    if (!facts.pinned || !facts.fireDs)
    {
        return true;
    }
    // A frame received or bytes accepted after the fire was set: the connection is not silent any
    // more (typically the send that was blocked when the fire was set has returned). Closing it
    // now would throw away the frame just written and the ack on its way. The fire needed both
    // stamps older than its pass stamp minus the window, so a stamp at the pass stamp itself was
    // written after the manager read it: progress after the fire too (no decisecond tie).
    return differenceDs(facts.lastInboundDs, facts.fireDs) < 0 &&
           differenceDs(facts.lastSendDs, facts.fireDs) < 0;
}

// ---------- Rates ----------

double creditRateBps(const std::vector<CreditSample>& samples,
                     const dstime fromDs,
                     const dstime toDs) noexcept
{
    if (samples.empty())
    {
        return 0;
    }
    const dstime spanStartDs = std::max(fromDs, samples.front().ds);
    if (toDs - spanStartDs < kPinRateMinSpanDs)
    {
        return 0;
    }
    // The bytes after the newest sample at or before the span start arrived since that sample.
    dstime startSampleDs = samples.front().ds;
    std::uint64_t cumAtStart = samples.front().cumBytes;
    std::uint64_t cumAtEnd = cumAtStart;
    for (const CreditSample& s: samples)
    {
        if (s.ds > toDs)
        {
            break;
        }
        if (s.ds <= spanStartDs)
        {
            startSampleDs = s.ds;
            cumAtStart = s.cumBytes;
        }
        cumAtEnd = s.cumBytes;
    }
    if (cumAtEnd <= cumAtStart)
    {
        return 0;
    }
    return static_cast<double>(cumAtEnd - cumAtStart) * kDsPerSecondF /
           static_cast<double>(toDs - startSampleDs);
}

void recordCreditSample(std::vector<CreditSample>& samples,
                        const dstime ds,
                        const std::uint64_t cumBytes)
{
    if (!samples.empty() && samples.back().cumBytes == cumBytes)
    {
        return;
    }
    samples.push_back(CreditSample{ds, cumBytes});

    const dstime cutoffDs = ds - kPinRateSpanDs;
    std::size_t keepFrom = 0;
    for (std::size_t i = 0; i < samples.size() && samples[i].ds <= cutoffDs; ++i)
    {
        keepFrom = i;
    }
    if (keepFrom)
    {
        samples.erase(samples.begin(), samples.begin() + static_cast<std::ptrdiff_t>(keepFrom));
    }
}

void EngineRateTracker::onSample(const dstime nowDs,
                                 const dstime lastCreditDs,
                                 const std::uint64_t total)
{
    if (!total || (!mSamples.empty() && mSamples.back().cumBytes == total))
    {
        return;
    }
    mLastCreditDs = lastCreditDs ? lastCreditDs : nowDs;
    recordCreditSample(mSamples, mLastCreditDs, total);
    const double rate = creditRateBps(mSamples, mLastCreditDs - kPinRateSpanDs, mLastCreditDs);
    if (rate > 0)
    {
        mHistBps = rate;
    }
}

double EngineRateTracker::rEngBps(const dstime nowDs) const noexcept
{
    return creditRateBps(mSamples, nowDs - kPinRateSpanDs, nowDs);
}

double EngineRateTracker::rHistBps() const noexcept
{
    return mHistBps;
}

bool EngineRateTracker::quiet(const dstime nowDs, const dstime w0Ds) const noexcept
{
    return !mLastCreditDs || nowDs - mLastCreditDs > w0Ds;
}

RateEstimate pinnedRateEstimate(const std::vector<CreditSample>& credits,
                                const dstime admittedDs,
                                const bool engineQuiet,
                                const double rEngBps,
                                const unsigned hSend,
                                const double rHistBps,
                                const unsigned connsP,
                                const unsigned connsAll) noexcept
{
    if (credits.size() >= 2)
    {
        const dstime lastCreditDs = credits.back().ds;
        const dstime spanStartDs = std::max(admittedDs, lastCreditDs - kPinRateSpanDs);
        const double rate = creditRateBps(credits, spanStartDs, lastCreditDs);
        if (rate > 0)
        {
            return RateEstimate{rate, RateSrc::Pool, std::max(spanStartDs, credits.front().ds)};
        }
    }
    if (!engineQuiet)
    {
        double share = rEngBps / static_cast<double>(std::max(1u, hSend));
        if (connsP && connsAll)
        {
            share = std::min(share,
                             rEngBps * static_cast<double>(connsP) /
                                 static_cast<double>(std::max(connsP, connsAll)));
        }
        return RateEstimate{share, RateSrc::Engine, 0};
    }
    if (rHistBps > 0)
    {
        return RateEstimate{rHistBps, RateSrc::Hist, 0};
    }
    return RateEstimate{kPinRateFloorBps, RateSrc::Floor, 0};
}

// ---------- Connections left from a stall fire ----------

bool connLeftFromStallFire(const dstime lastInboundDs,
                           const dstime oldestInFlightStagedDs,
                           const dstime stallFireDs) noexcept
{
    // Heard nothing since before the fire, and owes bytes staged before it: the silence the fire
    // acted on, on this connection too. A stamp at the fire's own pass stamp may have been written
    // after the manager read it, so it counts as after the fire.
    return stallFireDs && lastInboundDs && oldestInFlightStagedDs &&
           differenceDs(stallFireDs, lastInboundDs) > 0 &&
           differenceDs(stallFireDs, oldestInFlightStagedDs) > 0;
}

PinnedWindow pinnedStallWindow(const PinnedWindowFacts& facts) noexcept
{
    // Long enough for the bytes in flight to drain twice at the pool's rate, never shorter than
    // the class window and never longer than kPinWindowMaxDs; no rate at all: the longest window.
    if (!(facts.rate.bps > 0))
    {
        return PinnedWindow{std::max(facts.w0Ds, kPinWindowMaxDs), facts.rate.bps, facts.rate.src};
    }
    const double drainDs =
        kDsPerSecondF * kPinK * static_cast<double>(facts.boutBytes) / facts.rate.bps;
    return PinnedWindow{clampWindowDs(drainDs, facts.w0Ds, kPinWindowMaxDs),
                        facts.rate.bps,
                        facts.rate.src};
}

// ---------- Silent-stall episodes ----------

EpisodeStep silentEpisodeStep(const EpisodeState& state, const EpisodeFacts& facts) noexcept
{
    if (facts.event == EpisodeEvent::Credit)
    {
        // Bytes the server confirmed on the pool end the stall: no episode is open any more.
        if (facts.poolCreditBytes != state.creditAtStart)
        {
            return EpisodeStep{EpisodeState{0, 0, facts.poolCreditBytes}, false};
        }
        return EpisodeStep{state, false};
    }

    // A fire while the pool's file is paused or held is not a silent server, and neither is one
    // while the worker is still inside a send (the frame is still being written: a blocking send
    // on a slow link), nor one within its window of the end of a process freeze (the stamps aged
    // in the freeze). The fire still reconnects, and may still release the admission slot when its
    // worker is not inside a send.
    if (facts.ownerHeld || facts.sendBlocked || facts.afterFreeze)
    {
        return EpisodeStep{state, false};
    }
    EpisodeState next = state;
    if (!state.episode)
    {
        next = EpisodeState{1, facts.freshNowDs, facts.poolCreditBytes, facts.poolOpenSeq};
    }
    else if (facts.firingConnOpenSeq > state.startSeq)
    {
        // A connection opened after this episode began (the reconnect of an earlier fire, or one
        // the pool added since) went silent too: the server stayed silent across a reconnect.
        // Ordered by the pool's open sequence, which cannot tie as deciseconds can. The count
        // stops at kPinEpisodesToInvalidate (the invalidation it asks for may still be waiting).
        if (next.episode < kPinEpisodesToInvalidate)
        {
            ++next.episode;
        }
        next.startDs = facts.freshNowDs;
        next.startSeq = facts.poolOpenSeq;
    }
    // Otherwise another connection of the same stall: the same episode.
    return EpisodeStep{next, next.episode >= kPinEpisodesToInvalidate};
}

bool sendBlockedForEpisode(const dstime sendEnteredDs, const dstime nowDs) noexcept
{
    return sendEnteredDs && differenceDs(nowDs, sendEnteredDs) >= kSendBlockedEpisodeMinDs;
}

// ---------- Unhonoured fire ----------

dstime releaseGraceDs(const std::uint32_t fSendBytes,
                      const double rateAtFireBps,
                      const RateSrc src) noexcept
{
    (void)src; // the rate the fire used, whatever its source
    if (!(rateAtFireBps > 0))
    {
        return kPinWindowMaxDs;
    }
    const double graceDs = kDsPerSecondF * kPinK * static_cast<double>(fSendBytes) / rateAtFireBps;
    return std::min(clampWindowDs(graceDs, kRelGraceMinDs, kPinWindowMaxDs), kPinWindowMaxDs);
}

ReleaseDue unhonouredReleaseDue(const UnhonouredFacts& facts) noexcept
{
    const dstime graceDs = releaseGraceDs(facts.fSendBytes, facts.rateAtFireBps, facts.srcAtFire);
    // A freeze that ended after the fire is no time the fire went unhonoured: from the resume.
    const dstime fromDs = facts.resumeDs && differenceDs(facts.resumeDs, facts.fireDs) > 0 ?
                              facts.resumeDs :
                              facts.fireDs;
    // A worker inside a send is writing a frame (Schannel holds the whole frame in one call on a
    // slow link); a connection that accepted bytes or received a frame since the fire is not
    // silent, and its worker finds the fire void next. Neither leaves the fire unhonoured.
    const bool silentSinceFire = forceReconnectStillDue(
        HonourFacts{true, facts.fireDs, facts.lastInboundDs, facts.lastSendDs});
    return ReleaseDue{facts.stillPending && !facts.workerInSend && silentSinceFire &&
                          differenceDs(facts.nowDs, fromDs) >= graceDs,
                      graceDs};
}

// ---------- Pinned pool retirement ----------

bool pinnedPoolRetireDue(const RetireFacts& facts) noexcept
{
    // Never while a restored upload of its URL still needs it (sending, waiting or retrying), or
    // while it has work left.
    if (!facts.pinned || facts.retiring || facts.hasLiveReference || !facts.hasNoLiveWork)
    {
        return false;
    }
    // Its last live reference completed or left: retire it a short grace later (the completion
    // frame wakes the manager pass that starts this clock).
    if (facts.noReferenceSinceDs &&
        differenceDs(facts.nowDs, facts.noReferenceSinceDs) >= kPinnedRetireGraceDs)
    {
        return true;
    }
    // The keep-alive rule: a pool nobody references any more (not even a completed file's hint)
    // that has been idle past the keep-alive retires without waiting for the grace above.
    return !facts.hasReference && facts.hasNoWork &&
           differenceDs(facts.passNowDs, facts.lastActiveDs) > facts.keepAliveDs;
}

bool pinnedPoolBumpExempt(const bool pinned, const dstime noReferenceSinceDs) noexcept
{
    return pinned && noReferenceSinceDs != 0;
}

// ---------- Per-pool R3 state ----------

void PinnedStallState::resetAt(const dstime nowDs, const std::uint64_t creditBytes)
{
    // An armed invalidation outlives a re-admission of its URL (the turn the unhonoured-fire
    // release gave away can come back before the armed fire was carried out): its episode and arm
    // are kept for its decision.
    const bool keepArmed = invalidationArmed;
    const EpisodeState armedEpisode = episode;
    const std::uint64_t armedVoids = honourVoidsAtArm;
    *this = PinnedStallState{};
    admittedDs = nowDs;
    credits.push_back(CreditSample{nowDs, creditBytes});
    lastSampledCredit = creditBytes;
    creditAtLastFire = creditBytes;
    episode.creditAtStart = creditBytes;
    if (keepArmed)
    {
        invalidationArmed = true;
        honourVoidsAtArm = armedVoids;
        episode = armedEpisode;
    }
}

void PinnedStallState::noteFire(const dstime nowDs,
                                const PinnedWindow& window,
                                const bool leftFromStallFire)
{
    if (leftFromStallFire)
    {
        return;
    }
    lastFireDs = nowDs;
    rateAtFireBps = window.rpBps;
    srcAtFire = window.src;
}

PinnedWindow pinnedConnStallWindow(const PinnedWindowFacts& pool,
                                   const PinnedStallState& stall) noexcept
{
    if (!(stall.rateAtFireBps > pool.rate.bps))
    {
        return pinnedStallWindow(pool);
    }
    return pinnedStallWindow(
        PinnedWindowFacts{RateEstimate{stall.rateAtFireBps, stall.srcAtFire, 0},
                          pool.boutBytes,
                          pool.w0Ds});
}

// ---------- Fire facts and the armed invalidation (SDK-6775) ----------

bool connOwnersHeldForEpisode(const std::size_t chunks,
                              const std::size_t heldChunks,
                              const bool poolFileHeld) noexcept
{
    return chunks ? heldChunks == chunks : poolFileHeld;
}

bool unhonouredScanApplies(const bool pinned,
                           const bool retiring,
                           const bool admitted,
                           const bool alreadyReleased) noexcept
{
    return pinned && !retiring && admitted && !alreadyReleased;
}

ArmedInvalidationAction armedInvalidationStep(const ArmedInvalidationFacts& facts) noexcept
{
    if (!facts.armed || facts.queued)
    {
        return ArmedInvalidationAction::None;
    }
    // A retiring pool's URL may be admitted for a newer pool, which it must not invalidate.
    if (facts.retiring)
    {
        return ArmedInvalidationAction::CancelRetiring;
    }
    // A fire found void since the arm: a connection outlived the stall (its acks were read).
    if (facts.honourVoids != facts.honourVoidsAtArm)
    {
        return ArmedInvalidationAction::CancelVoid;
    }
    // Bytes the server confirmed since the episode began end it.
    if (facts.creditSinceEpisode || facts.episode < kPinEpisodesToInvalidate)
    {
        return ArmedInvalidationAction::CancelCredit;
    }
    // Wait until every pending fire was carried out (as due: a void would have counted above).
    return facts.anyFirePending ? ArmedInvalidationAction::Keep : ArmedInvalidationAction::Queue;
}

const char* armedInvalidationCancelName(const ArmedInvalidationAction action) noexcept
{
    switch (action)
    {
        case ArmedInvalidationAction::CancelVoid:
            return "void";
        case ArmedInvalidationAction::CancelCredit:
            return "credit";
        case ArmedInvalidationAction::CancelRetiring:
            return "retire";
        case ArmedInvalidationAction::None:
        case ArmedInvalidationAction::Keep:
        case ArmedInvalidationAction::Queue:
            break;
    }
    return "-";
}

// ---------- A holder stuck inside a send ----------

bool sendStuckYieldDue(const SendStuckFacts& facts) noexcept
{
    // No accepted bytes and no server frame on the pool for the longest window while a worker
    // sits inside a send: a live link takes that long for a 1 MiB frame only below about
    // 1.75 kB/s. A freeze is no time without progress.
    if (!facts.workerInSend || !facts.lastProgressDs)
    {
        return false;
    }
    // From the latest of the last progress, the end of a freeze and the start of the send.
    dstime fromDs = facts.lastProgressDs;
    for (const dstime later: {facts.resumeDs, facts.sendEnteredDs})
    {
        if (later && differenceDs(later, fromDs) > 0)
        {
            fromDs = later;
        }
    }
    return differenceDs(facts.nowDs, fromDs) >= facts.windowDs;
}

// ---------- Lingering pinned pools (SDK-6775) ----------

bool pinnedPoolSkipsReconnect(const bool pinned, const dstime noReferenceSinceDs) noexcept
{
    // The same pools the refresh no longer stamps active: they wait for their retirement.
    return pinned && noReferenceSinceDs != 0;
}

// ---------- Process freezes (SDK-6775) ----------

bool pollOverrunIsFreeze(const dstime pollStartDs, const dstime pollEndDs) noexcept
{
    return pollStartDs && differenceDs(pollEndDs, pollStartDs) > kPollFreezeDs;
}

bool afterFreezeForEpisode(const dstime resumeDs,
                           const dstime nowDs,
                           const dstime windowDs) noexcept
{
    return resumeDs && differenceDs(nowDs, resumeDs) <= windowDs;
}

// ---------- Size classes ----------

std::optional<int> classIndexForSize(const std::vector<m_off_t>& maxima,
                                     const m_off_t size) noexcept
{
    if (maxima.empty())
    {
        return std::nullopt;
    }
    for (std::size_t i = 0; i < maxima.size(); ++i)
    {
        if (!maxima[i] || size < maxima[i])
        {
            return static_cast<int>(i);
        }
    }
    return static_cast<int>(maxima.size() - 1);
}

} // namespace ws
} // namespace mega

#endif // MEGA_USE_WSUPLOAD
