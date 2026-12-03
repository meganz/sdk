/**
 * @file mega/transfer/ws/ws_restore_policy.h
 * @brief Pure policy functions of the websocket-upload engine for restored
 *        (pinned) uploads: the ack-stall watchdog mode and window of a pinned
 *        pool, its silent-stall episodes, the unhonoured-fire release, pinned
 *        pool retirement, the rate estimators they use and the log vocabulary.
 *
 *        Every function here only reads its arguments, so unit tests drive it
 *        directly; the engine gathers the facts under uploadMutex.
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

#ifndef MEGA_TRANSFER_WS_WS_RESTORE_POLICY_H
#define MEGA_TRANSFER_WS_WS_RESTORE_POLICY_H 1

#ifdef MEGA_USE_WSUPLOAD

#include "mega/types.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace mega
{
namespace ws
{

// ---------- Constants (deciseconds unless named otherwise) ----------

// Pinned-pool stall window: w = clamp(kPinK * Bout / Rp, W0, kPinWindowMaxDs).
constexpr double kPinK = 2.0;
constexpr dstime kPinWindowMaxDs = 6000; // 10 min
// Rate used when nothing was ever confirmed in this session (bytes/s).
constexpr double kPinRateFloorBps = 1024.0;
// Rate spans: at most 120 s, and at least 2 s for a rate to count.
constexpr dstime kPinRateSpanDs = 1200;
constexpr dstime kPinRateMinSpanDs = 20;
// Silent-stall episodes of one pinned pool that invalidate its session URL.
constexpr int kPinEpisodesToInvalidate = 3;
// Lower bound of the grace before an unhonoured fire releases the admission slot.
constexpr dstime kRelGraceMinDs = 100;
// A pinned pool with no live reference retires this long after it lost the last one.
constexpr dstime kPinnedRetireGraceDs = 40;
// A worker that stays inside one send this long is logged once per threshold.
constexpr std::array<dstime, 3> kSendBlockedLogDs{300, 1200, 6000};
// A fire on a connection whose worker has been inside one send at least this long does not count
// as a silent-stall episode: the send is still writing a frame (a blocking send on a slow link),
// so the server is not known to be silent. Shorter stays are a non-blocking send in progress.
constexpr dstime kSendBlockedEpisodeMinDs = 10; // 1 s
// The manager's unlocked curl poll waits at most 0.5 s. A poll that returns this much later means
// the manager thread did not run meanwhile, for reasons that are not a lock wait (the poll holds
// no lock): the process was frozen (background suspension, SIGSTOP, a paused VM) or the thread
// was not scheduled. Every stamp of the engine aged by the freeze without any server silence.
constexpr dstime kPollFreezeDs = 100; // 10 s

// ---------- Log vocabulary ----------

// Why a WS connection was closed (the [WsConn] close line).
enum class WsCloseReason : std::uint8_t
{
    AckStall, // the ack-stall watchdog's force-reconnect
    Disconnect, // network disconnect notification
    Recv, // receive error, server close or invalid inbound frame
    Send, // send error
    Idle, // capped-mode idle retire of a stale connection
    Shed, // a pool sheds an unneeded connection
    Exit, // the worker thread exits
    Other
};
const char* wsCloseReasonName(WsCloseReason reason) noexcept;

// What triggered a USC refresh (the [WsRefresh] line).
enum class WsRefreshReason : std::uint8_t
{
    Start, // engine start
    Freshness, // a pool older than POOLFRESHNESS
    ServerTimeout, // a pool with work and no server response for SERVERTIMEOUT
    HandshakeFail, // a worker's handshakes keep failing
    Distress, // server event 5
    PreAdmission, // restored uploads wait for their first size classes
    Test
};
const char* wsRefreshReasonName(WsRefreshReason reason) noexcept;

// Why the engine itself invalidates a pinned session URL (queued under uploadMutex, run unlocked).
enum class PinnedInvalidationReason : std::uint8_t
{
    Stall, // kPinEpisodesToInvalidate silent-stall episodes
    Age // the URL was not used for Transfer::WS_RESUME_TIMEOUT_TS
};
const char* pinnedInvalidationReasonName(PinnedInvalidationReason reason) noexcept;

// Where the rate of a stall window came from.
enum class RateSrc : std::uint8_t
{
    Class, // no pool rate: a class pool's fire (window = W0)
    Pool, // the pool's own confirmed bytes
    Engine, // the engine's confirmed rate shared by the sending pools
    Hist, // the engine's last rate before it went quiet
    Floor // kPinRateFloorBps
};
const char* rateSrcName(RateSrc src) noexcept;

// First 8 lower-case hex digits of SHA-256(url): the log identity of a WS session URL. The URL
// itself (it carries an upload token) is never logged by the lines that use this.
std::string wsUrlHash8(const std::string& url);

// ---------- Ack-stall watchdog mode ----------

enum class WatchdogMode : std::uint8_t
{
    None, // no watchdog for this pool
    EngineGate, // the window opens when the whole engine stopped receiving (class pools)
    PoolGate // the window opens when this pool stopped receiving (admitted pinned pools)
};

struct WatchdogPoolFacts
{
    bool enabled{false}; // MEGA_WS_ACKSTALL_WATCHDOG and loss recovery
    bool pinned{false};
    bool admitted{false}; // class pools: always true
    bool retiring{false};
    bool throttledByServer{false};
};

WatchdogMode ackStallWatchdogApplies(const WatchdogPoolFacts& facts) noexcept;

// ---------- Per-connection ack-stall predicate ----------

struct ConnStallFacts
{
    bool open{false};
    bool hasInFlight{false};
    dstime lastInboundDs{0};
    dstime lastSendDs{0};
    bool forceReconnectPending{false};
    // When the oldest chunk still in flight on the connection was staged; 0 = not used. Only the
    // pool gate passes it: the send side of a pinned connection is silent from the later of its
    // last accepted bytes and that staging, so a chunk staged after an idle period starts a full
    // window of its own.
    dstime oldestInFlightStagedDs{0};
};

bool connIsAckStalled(const ConnStallFacts& facts, dstime nowDs, dstime windowDs) noexcept;

// ---------- Honouring a fire ----------

// A force-reconnect request as its connection's worker takes it, after one more read of what the
// server sent.
struct HonourFacts
{
    bool pinned{false}; // the connection's pool is pinned
    dstime fireDs{0}; // the pass stamp of the fire (mForceReconnectSetDs); 0 = unknown
    dstime lastInboundDs{0};
    dstime lastSendDs{0};
};

// Whether the worker still closes the connection for the fire. A fire on a pinned pool's
// connection that has received a frame or had bytes accepted since the fire was set is void: the
// silence it saw is over (typically a send that blocked while the fire was set, and returned).
// Size-class pools always honour.
bool forceReconnectStillDue(const HonourFacts& facts) noexcept;

// ---------- Rates ----------

// Cumulative confirmed bytes at the time of a credit event.
struct CreditSample
{
    dstime ds{0};
    std::uint64_t cumBytes{0};
};

// Bytes/s confirmed in (fromDs, toDs], over chronological cumulative samples. The span starts at
// the first sample at the earliest (the bytes of the first sample have no start time) and must
// last >= kPinRateMinSpanDs; 0 otherwise. The bytes counted are those after the newest sample at
// or before the span start, so the rate divides them by the time since that sample, not by the
// span: whole-chunk credits further apart than the span give the rate between credits.
double creditRateBps(const std::vector<CreditSample>& samples, dstime fromDs, dstime toDs) noexcept;

// Appends a sample when cumBytes changed and drops samples no rate can need any more: all but the
// newest one at or before nowDs - kPinRateSpanDs.
void recordCreditSample(std::vector<CreditSample>& samples, dstime ds, std::uint64_t cumBytes);

// Engine-wide confirmed-byte rates. Sampled once per manager pass with the engine's cumulative
// credited bytes and the time of its last credit.
class EngineRateTracker
{
public:
    void onSample(dstime nowDs, dstime lastCreditDs, std::uint64_t total);
    // Rate over the kPinRateSpanDs ending at nowDs.
    double rEngBps(dstime nowDs) const noexcept;
    // The rate of the span ending at the last credit, latched at each credit: it never decays
    // through a silence. 0 until a span of >= kPinRateMinSpanDs exists.
    double rHistBps() const noexcept;
    // No engine credit yet, or none within w0Ds.
    bool quiet(dstime nowDs, dstime w0Ds) const noexcept;

private:
    std::vector<CreditSample> mSamples;
    double mHistBps{0};
    dstime mLastCreditDs{0};
};

struct RateEstimate
{
    double bps{0};
    RateSrc src{RateSrc::Class};
    dstime spanStartDs{0}; // Pool: start of the measured span; otherwise 0
};

// Rate of a pinned pool. Pool: its credits over the span ending at its last credit, never before
// its admission (credits[0] is the admission baseline). Without one: the engine rate shared by
// the sending pools while the engine is not quiet; else the engine's last rate; else the floor.
// The engine share is the smaller of the per-pool share (1 / hSend) and, when the connection
// counts are given, the per-connection share (connsP of connsAll connections with chunks in
// flight): TCP shares a link per connection, and the smaller share only lengthens the window.
RateEstimate pinnedRateEstimate(const std::vector<CreditSample>& credits,
                                dstime admittedDs,
                                bool engineQuiet,
                                double rEngBps,
                                unsigned hSend,
                                double rHistBps,
                                unsigned connsP = 0,
                                unsigned connsAll = 0) noexcept;

struct PinnedWindowFacts
{
    RateEstimate rate;
    std::uint64_t boutBytes{0}; // bytes in flight over the pool's OPEN connections
    dstime w0Ds{0}; // the class window (ackStallTimeoutDs())
};

struct PinnedWindow
{
    dstime windowDs{0};
    double rpBps{0}; // the rate the window used
    RateSrc src{RateSrc::Class};
};

PinnedWindow pinnedStallWindow(const PinnedWindowFacts& facts) noexcept;

// ---------- Connections left from a stall fire ----------

// A pinned connection is left from its pool's stall fire (at stallFireDs; 0 = none since the
// admission) when it has received no frame since before that fire and its oldest chunk in flight
// was staged before it: the silence that fire acted on, on this connection too. A connection that
// received a frame or opened after the fire, or whose chunks in flight were all staged after it,
// is new evidence. A fire found void by send progress does not end it (no frame came).
bool connLeftFromStallFire(dstime lastInboundDs,
                           dstime oldestInFlightStagedDs,
                           dstime stallFireDs) noexcept;

// ---------- Silent-stall episodes ----------

struct EpisodeState
{
    int episode{0}; // 0 = no open episode
    dstime startDs{0}; // when the episode began or last moved on (logs)
    std::uint64_t creditAtStart{0};
    // The pool's connection open sequence when the episode began or last moved on: a connection
    // with a larger sequence opened after that (sequences cannot tie, unlike deciseconds).
    std::uint64_t startSeq{0};
};

enum class EpisodeEvent : std::uint8_t
{
    Fire, // an ack-stall fire on the pool
    Credit // the per-pass credit sample of the pool
};

struct EpisodeFacts
{
    EpisodeEvent event{EpisodeEvent::Credit};
    dstime freshNowDs{0};
    std::uint64_t firingConnOpenSeq{0}; // Fire: the firing connection's open sequence
    std::uint64_t poolCreditBytes{0};
    bool ownerHeld{false}; // the pool's file is paused or held
    // Fire: the firing connection's worker has been inside one send for at least
    // kSendBlockedEpisodeMinDs.
    bool sendBlocked{false};
    std::uint64_t poolOpenSeq{0}; // Fire: the pool's connection open sequence at the fire
    // Fire: within the fire's window of the end of a detected freeze (afterFreezeForEpisode).
    bool afterFreeze{false};
};

struct EpisodeStep
{
    EpisodeState next;
    bool invalidate{false};
};

EpisodeStep silentEpisodeStep(const EpisodeState& state, const EpisodeFacts& facts) noexcept;

// EpisodeFacts::sendBlocked of a fire at nowDs (a fresh SteadyTime::ds()) on a connection whose
// worker entered its current send at sendEnteredDs (0 = not inside a send).
bool sendBlockedForEpisode(dstime sendEnteredDs, dstime nowDs) noexcept;

// Whether the manager's curl poll that started at pollStartDs and returned at pollEndDs overran
// by a freeze (kPollFreezeDs). The poll holds no lock, so a lock wait is never taken for one.
bool pollOverrunIsFreeze(dstime pollStartDs, dstime pollEndDs) noexcept;

// EpisodeFacts::afterFreeze of a fire at nowDs with window windowDs, the last detected freeze
// having ended at resumeDs (0 = none): the stamps it fired on may have aged in the freeze, not in
// a silence of the server. Such a fire still reconnects, and may still release the turn when
// its worker is not inside a send.
bool afterFreezeForEpisode(dstime resumeDs, dstime nowDs, dstime windowDs) noexcept;

// EpisodeFacts::ownerHeld of a fire: every one of the `chunks` chunks in flight on the firing
// connection belongs to a paused or held file (`heldChunks` of them do; a chunk whose file is gone
// is not held). A pinned pool may carry several files of its URL, so the pool's current file does
// not decide for the others; without chunks in flight it does (poolFileHeld).
bool connOwnersHeldForEpisode(std::size_t chunks,
                              std::size_t heldChunks,
                              bool poolFileHeld) noexcept;

// ---------- Armed invalidation (confirmed after the third episode) ----------

// The fire that reached kPinEpisodesToInvalidate arms the invalidation of the pool's URL; each
// manager pass (before the admission pass) decides what becomes of it.
enum class ArmedInvalidationAction : std::uint8_t
{
    None, // nothing armed, or already queued
    Keep, // a fire of the pool is still pending: wait for its worker
    Queue, // every pending fire was carried out as due, the episode stands: invalidate (L3)
    CancelVoid, // a fire was found void since it was armed (the connection outlived the stall)
    CancelCredit, // the server confirmed bytes on the pool since the episode began
    CancelRetiring // the pool retires (its URL may be admitted again for a newer pool)
};

struct ArmedInvalidationFacts
{
    bool armed{false};
    bool queued{false};
    bool retiring{false};
    int episode{0};
    bool creditSinceEpisode{false}; // pool credit != EpisodeState::creditAtStart
    std::uint64_t honourVoids{0}; // WsPool::mHonourVoids now
    std::uint64_t honourVoidsAtArm{0};
    bool anyFirePending{false}; // a connection of the pool has mForceReconnect set
};

ArmedInvalidationAction armedInvalidationStep(const ArmedInvalidationFacts& facts) noexcept;
// "void" / "credit" / "retire" for the cancel actions (the invalidate-cancel line's by=).
const char* armedInvalidationCancelName(ArmedInvalidationAction action) noexcept;

// ---------- Unhonoured fire ----------

// Grace before an unhonoured fire releases the slot: 2 * Fsend / rate, clamped to
// [kRelGraceMinDs, kPinWindowMaxDs]; kPinWindowMaxDs when the rate is 0. Fsend 0 (the worker is
// not inside a send) gives kRelGraceMinDs. A fire is never released while its worker is inside a
// send (unhonouredReleaseDue), so at a release Fsend is 0: the Fsend term only documents the rule
// and stays for the release line.
dstime releaseGraceDs(std::uint32_t fSendBytes, double rateAtFireBps, RateSrc src) noexcept;

struct UnhonouredFacts
{
    dstime nowDs{0};
    dstime fireDs{0};
    bool stillPending{false};
    std::uint32_t fSendBytes{0};
    double rateAtFireBps{0};
    RateSrc srcAtFire{RateSrc::Class};
    // The end of the last detected freeze (0 = none): the grace counts from it when it is later
    // than the fire, so a freeze does not count as time the fire went unhonoured.
    dstime resumeDs{0};
    // The connection's worker is inside a send now (WsConn::mSendEnteredDs set): the frame is
    // still being written, so the fire is not unhonoured, it waits for the send's return.
    bool workerInSend{false};
    // The connection's last inbound frame and last accepted bytes: progress at or after the fire
    // means the fire will be found void when the worker reaches it (forceReconnectStillDue).
    dstime lastInboundDs{0};
    dstime lastSendDs{0};
};

struct ReleaseDue
{
    bool release{false};
    dstime graceDs{0};
};

// An unhonoured fire releases the admission slot after its grace only while the connection
// stays silent and its worker is not writing a frame: not while the worker is inside a send, and
// not once the connection accepted bytes or received a frame since the fire (that fire is void).
ReleaseDue unhonouredReleaseDue(const UnhonouredFacts& facts) noexcept;

// A holder blocked inside a send with no progress at all (no accepted bytes, no server frame on
// any connection of its pool) for kPinWindowMaxDs gives its class's turn away, like the turn
// limit: no restart, its progress kept.
struct SendStuckFacts
{
    bool workerInSend{false}; // a connection of the pool has its worker inside a send now
    dstime lastProgressDs{0}; // newest inbound frame or accepted bytes over the pool's connections
    dstime resumeDs{0}; // the end of the last detected freeze (0 = none)
    dstime nowDs{0};
    // When the oldest send in progress on the pool began (WsConn::mSendEnteredDs): idle time
    // before that send is not time the send made no progress.
    dstime sendEnteredDs{0};
    dstime windowDs{kPinWindowMaxDs}; // the no-progress window (a test may shorten it)
};

bool sendStuckYieldDue(const SendStuckFacts& facts) noexcept;

// Whether the unhonoured-fire scan looks at a pool: an admitted pinned pool that is not
// retiring (a retiring pool's URL may be admitted for a newer pool, whose slot it must not
// release) and whose last fire did not release its turn yet.
bool unhonouredScanApplies(bool pinned,
                           bool retiring,
                           bool admitted,
                           bool alreadyReleased) noexcept;

// ---------- Pinned pool retirement ----------

struct RetireFacts
{
    bool pinned{false};
    bool retiring{false};
    bool hasLiveReference{false}; // a file bound to or hinted at the pool, not completed
    bool hasNoLiveWork{false};
    dstime nowDs{0}; // fresh SteadyTime::ds() of this pass
    dstime passNowDs{0}; // the manager pass stamp (keep-alive rule)
    dstime lastActiveDs{0};
    dstime noReferenceSinceDs{0}; // 0 = has a live reference
    dstime keepAliveDs{0};
    bool hasReference{false}; // any file bound to or hinted at the pool
    bool hasNoWork{false};
};

bool pinnedPoolRetireDue(const RetireFacts& facts) noexcept;

// A pinned pool exempt from the refresh's activity bump (bumpAllPools).
bool pinnedPoolBumpExempt(bool pinned, dstime noReferenceSinceDs) noexcept;

// A pinned pool whose worker does not reconnect a closed connection: it lost its last live
// reference and waits for its retirement (nothing of its URL is left to send).
bool pinnedPoolSkipsReconnect(bool pinned, dstime noReferenceSinceDs) noexcept;

// ---------- Per-pool R3 state (WsPool::mPinStall, uploadMutex) ----------

struct PinnedStallState
{
    dstime admittedDs{0};
    std::vector<CreditSample> credits; // [0] = admission baseline
    std::uint64_t lastSampledCredit{0};
    EpisodeState episode;
    bool invalidationQueued{false};
    // The fire that reached kPinEpisodesToInvalidate is waiting for its worker to act on it: the
    // invalidation is queued once every pending fire of the pool was carried out as due, and
    // cancelled by a credit or by a fire found void (the connection outlived the stall).
    bool invalidationArmed{false};
    std::uint64_t honourVoidsAtArm{0}; // WsPool::mHonourVoids when it was armed
    // The stall fire: the last fire on a connection that was not left from the previous stall
    // fire (connLeftFromStallFire), the rate its window used and that rate's source.
    dstime lastFireDs{0};
    double rateAtFireBps{0};
    RateSrc srcAtFire{RateSrc::Class};
    bool unhonouredReleased{false}; // the last fire already released its slot
    std::uint64_t creditAtLastFire{0}; // base of the next fire's confirmedSinceEpisode
    PinnedWindow lastWindow; // the pool gate's last window (E1)
    bool lastWindowValid{false};

    // Fresh state for an admission at nowDs with creditBytes confirmed on the pool so far.
    void resetAt(dstime nowDs, std::uint64_t creditBytes);
    // A fire at nowDs judged with `window`. A fire on a connection left from the stall fire is
    // that stall continuing: the stall fire stays as it was.
    void noteFire(dstime nowDs, const PinnedWindow& window, bool leftFromStallFire);
};

// The window of a connection left from the stall fire of `stall` (connLeftFromStallFire), the pool
// gate included: the pool's facts at a rate never below that fire's, whatever the source of the
// pool's estimate now (after the fire the pool credits only the reconnects' re-sends, over a span
// that holds the silence the fire acted on); a measured rate above the fire's is kept. Every other
// connection is judged with the pool's window, pinnedStallWindow(pool).
PinnedWindow pinnedConnStallWindow(const PinnedWindowFacts& pool,
                                   const PinnedStallState& stall) noexcept;

// ---------- Size classes ----------

// Index of the size class of `size` under the USC bounds (each the max size of its class, 0 =
// unbounded); sizes at or above the last bound clamp to the last class. nullopt without bounds.
std::optional<int> classIndexForSize(const std::vector<m_off_t>& maxima, m_off_t size) noexcept;

} // namespace ws
} // namespace mega

#endif // MEGA_USE_WSUPLOAD

#endif // MEGA_TRANSFER_WS_WS_RESTORE_POLICY_H
