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
    if (!facts.enabled || facts.throttledByServer || facts.pinned)
    {
        return WatchdogMode::None;
    }
    return WatchdogMode::EngineGate;
}

bool connIsAckStalled(const ConnStallFacts& facts,
                      const dstime nowDs,
                      const dstime windowDs) noexcept
{
    // A connection is hung only if both the server acks and our own send progress have been
    // silent for longer than the window while it holds in-flight chunks; a pending force-reconnect
    // is not fired twice.
    return facts.open && facts.hasInFlight && facts.lastInboundDs && facts.lastSendDs &&
           differenceDs(nowDs, facts.lastInboundDs) > windowDs &&
           differenceDs(nowDs, facts.lastSendDs) > windowDs && !facts.forceReconnectPending;
}

// ---------- Honouring a fire ----------

bool forceReconnectStillDue(const HonourFacts& facts) noexcept
{
    (void)facts;
    return true;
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
    (void)lastInboundDs;
    (void)oldestInFlightStagedDs;
    (void)stallFireDs;
    return false;
}

PinnedWindow pinnedStallWindow(const PinnedWindowFacts& facts) noexcept
{
    return PinnedWindow{facts.w0Ds, facts.rate.bps, facts.rate.src};
}

// ---------- Silent-stall episodes ----------

EpisodeStep silentEpisodeStep(const EpisodeState& state, const EpisodeFacts& facts) noexcept
{
    (void)facts;
    return EpisodeStep{state, false};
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
    return ReleaseDue{false,
                      releaseGraceDs(facts.fSendBytes, facts.rateAtFireBps, facts.srcAtFire)};
}

// ---------- Pinned pool retirement ----------

bool pinnedPoolRetireDue(const RetireFacts& facts) noexcept
{
    return facts.pinned && !facts.retiring && !facts.hasReference && facts.hasNoWork &&
           differenceDs(facts.passNowDs, facts.lastActiveDs) > facts.keepAliveDs;
}

bool pinnedPoolBumpExempt(const bool pinned, const dstime noReferenceSinceDs) noexcept
{
    (void)pinned;
    (void)noReferenceSinceDs;
    return false;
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
    (void)facts;
    return ArmedInvalidationAction::None;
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
    (void)facts;
    return false;
}

// ---------- Lingering pinned pools (SDK-6775) ----------

bool pinnedPoolSkipsReconnect(const bool pinned, const dstime noReferenceSinceDs) noexcept
{
    (void)pinned;
    (void)noReferenceSinceDs;
    return false;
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
