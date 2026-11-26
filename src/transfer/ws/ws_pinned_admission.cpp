/**
 * @file src/transfer/ws/ws_pinned_admission.cpp
 * @brief PinnedAdmissionTable (pure) and the engine adapter that feeds it once
 *        per manager pass (UploadEngine::Impl::reconcilePinnedAdmissionsLocked).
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

#include "mega/transfer/ws/ws_pinned_admission.h"

#include "mega/logging.h"
#include "mega/testhooks.h"
#include "mega/transfer.h" // Transfer::WS_RESUME_TIMEOUT_TS
#include "mega/transfer/ws/ws_restore_policy.h"
#include "mega/transfer/ws/ws_upload_file.h"
#include "mega/transfer/ws/wsupload_engine.h"
#include "mega/transfer/ws/wsupload_internal.h"

#include <algorithm>
#include <iterator>
#include <sstream>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace mega
{
namespace ws
{

const char* admissionVerbName(const AdmissionVerb verb) noexcept
{
    switch (verb)
    {
        case AdmissionVerb::Wait:
            return "wait";
        case AdmissionVerb::Admit:
            return "admit";
        case AdmissionVerb::Join:
            return "join";
        case AdmissionVerb::Release:
            return "release";
        case AdmissionVerb::Leave:
            return "leave";
        case AdmissionVerb::Rekey:
            return "rekey";
    }
    return "wait";
}

const char* admissionReasonName(const AdmissionReason reason) noexcept
{
    switch (reason)
    {
        case AdmissionReason::Complete:
            return "complete";
        case AdmissionReason::Pause:
            return "pause";
        case AdmissionReason::Cancel:
            return "cancel";
        case AdmissionReason::Invalidate:
            return "invalidate";
        case AdmissionReason::Fail:
            return "fail";
        case AdmissionReason::Age:
            return "age";
        case AdmissionReason::Unhonoured:
            return "unhonoured";
        case AdmissionReason::Turn:
            return "turn";
        case AdmissionReason::Fifo:
            return "fifo";
        case AdmissionReason::Sibling:
            return "sibling";
        case AdmissionReason::Bounds:
            return "bounds";
        case AdmissionReason::Rekey:
            return "rekey";
    }
    return "fifo";
}

std::string admissionEventLine(const AdmissionEvent& event, const int variant)
{
    std::ostringstream os;
    os << "[WsAdmit] " << admissionVerbName(event.verb)
       << " urlh=" << (event.url.empty() ? std::string("-") : wsUrlHash8(event.url))
       << " cls=" << (event.cls >= 0 ? std::to_string(event.cls) : std::string("-"))
       << " slot=" << (event.slot >= 0 ? std::to_string(event.slot) : std::string("-"))
       << " fileno=" << event.fileno << " size=" << event.size
       << " reason=" << admissionReasonName(event.reason) << " inClass=" << event.inClass
       << " variant=" << variant;
    if (event.quotaHold)
    {
        os << " hold=quota";
    }
    if (event.collide)
    {
        os << " collide=1";
    }
    if (event.classes >= 0)
    {
        os << " classes=" << event.classes;
    }
    if (event.noCreditDs >= 0)
    {
        os << " noCreditS=" << event.noCreditDs / 10;
    }
    if (event.sendStuck)
    {
        os << " sendStuck=1";
    }
    return os.str();
}

// ========== PinnedAdmissionTable ==========

namespace
{
// A file that waits for its class's turn and could send now: live, not completed, not paused or
// held, something to send, its URL not barred. The admission pass and the turn limit's "is
// anybody else waiting" share it.
bool admissibleNow(const AdmissionFileView& view) noexcept
{
    // A URL whose worker is stuck inside a send cannot send now, whether or not a fire is pending
    // on it yet.
    return view.live && !view.completed && !view.userHeld && view.sendable && !view.barred &&
           !view.urlSendStuck;
}

AdmissionReason departureReason(const Departure departure) noexcept
{
    switch (departure)
    {
        case Departure::Complete:
            return AdmissionReason::Complete;
        case Departure::Fail:
            return AdmissionReason::Fail;
        case Departure::Invalidate:
            return AdmissionReason::Invalidate;
        case Departure::Cancel:
            break;
    }
    return AdmissionReason::Cancel;
}
} // namespace

bool PinnedAdmissionTable::setClassBounds(std::vector<m_off_t> maxima)
{
    const bool rekey = mHaveBounds && maxima != mMaxima;
    mMaxima = std::move(maxima);
    mHaveBounds = !mMaxima.empty();
    mRekeyPending = mRekeyPending || rekey;
    return rekey;
}

bool PinnedAdmissionTable::haveBounds() const noexcept
{
    return mHaveBounds;
}

const std::vector<m_off_t>& PinnedAdmissionTable::classBounds() const noexcept
{
    return mMaxima;
}

std::optional<int> PinnedAdmissionTable::classOf(const m_off_t size) const noexcept
{
    return mHaveBounds ? classIndexForSize(mMaxima, size) : std::nullopt;
}

const PinnedAdmissionTable::Slot* PinnedAdmissionTable::slotOf(const std::string& url) const
{
    for (const Slot& slot: mSlots)
    {
        if (slot.url == url)
        {
            return &slot;
        }
    }
    return nullptr;
}

bool PinnedAdmissionTable::urlAdmitted(const std::string& url) const
{
    return slotOf(url) != nullptr;
}

bool PinnedAdmissionTable::hasSlots() const noexcept
{
    return !mSlots.empty();
}

bool PinnedAdmissionTable::hasWaiting() const noexcept
{
    return !mWaitLogged.empty();
}

std::size_t PinnedAdmissionTable::admittedInClass(const int cls) const
{
    return static_cast<std::size_t>(std::count_if(mSlots.begin(),
                                                  mSlots.end(),
                                                  [cls](const Slot& slot)
                                                  {
                                                      return slot.cls == cls;
                                                  }));
}

bool PinnedAdmissionTable::isHolder(const std::uint32_t fileno) const
{
    for (const Slot& slot: mSlots)
    {
        for (const Holder& holder: slot.holders)
        {
            if (holder.fileno == fileno)
            {
                return true;
            }
        }
    }
    return false;
}

bool PinnedAdmissionTable::tracks(const std::uint32_t fileno) const
{
    return mWaitLogged.count(fileno) || isHolder(fileno);
}

void PinnedAdmissionTable::noteDeparture(const std::uint32_t fileno, const Departure departure)
{
    mDepartures[fileno] = departure;
}

void PinnedAdmissionTable::clearDepartures()
{
    mDepartures.clear();
}

void PinnedAdmissionTable::markUnhonoured(const std::string& url)
{
    for (Slot& slot: mSlots)
    {
        if (slot.url == url)
        {
            slot.unhonoured = true;
        }
    }
}

void PinnedAdmissionTable::restartTurnClocks(const dstime runNowDs)
{
    for (Slot& slot: mSlots)
    {
        slot.progressRunDs = runNowDs;
    }
}

bool PinnedAdmissionTable::yielded(const std::string& url) const
{
    return mYielded.count(url) != 0;
}

void PinnedAdmissionTable::clearYielded()
{
    mYielded.clear();
}

// New size classes: each slot takes the class of its first holder (a bound holder is never
// revoked, so two slots may share a class until one is released), and a waiting file whose class
// changed leaves and waits again in its new class.
void PinnedAdmissionTable::rekeySlotsAndWaiting(const std::vector<AdmissionFileView>& views,
                                                std::vector<AdmissionEvent>& events)
{
    std::vector<const Slot*> moved;
    for (Slot& slot: mSlots)
    {
        if (slot.holders.empty())
        {
            continue;
        }
        const std::optional<int> cls = classOf(slot.holders.front().size);
        if (cls && *cls != slot.cls)
        {
            slot.cls = *cls;
            moved.push_back(&slot);
        }
    }
    for (const Slot* const slot: moved)
    {
        AdmissionEvent event;
        event.verb = AdmissionVerb::Rekey;
        event.url = slot->url;
        event.cls = slot->cls;
        event.slot = slot->cls;
        event.fileno = slot->holders.front().fileno;
        event.size = slot->holders.front().size;
        event.reason = AdmissionReason::Bounds;
        event.inClass = admittedInClass(slot->cls);
        event.collide = event.inClass > 1;
        events.push_back(std::move(event));
    }

    for (const AdmissionFileView& view: views)
    {
        const auto waiting = mWaitLogged.find(view.fileno);
        if (waiting == mWaitLogged.end() || !view.url)
        {
            continue;
        }
        const std::optional<int> cls = classOf(view.size);
        if (cls && *cls == waiting->second.cls)
        {
            continue;
        }
        AdmissionEvent event;
        event.verb = AdmissionVerb::Leave;
        event.url = waiting->second.url;
        event.cls = waiting->second.cls;
        event.fileno = view.fileno;
        event.size = waiting->second.size;
        event.reason = AdmissionReason::Rekey;
        event.inClass = admittedInClass(waiting->second.cls);
        events.push_back(std::move(event));
        mWaitLogged.erase(waiting);
    }
}

// Variant 1. Per pass: prune each slot's holders, then decide each slot (release or keep), then
// walk the files in queue order and admit the first one that may send in each free class.
void PinnedAdmissionTable::reconcile(const std::vector<AdmissionFileView>& views,
                                     const m_time_t maxUrlAgeS,
                                     std::vector<std::pair<std::uint32_t, bool>>& holdDecisions,
                                     std::vector<AdmissionEvent>& events,
                                     std::vector<std::string>& ageInvalidations,
                                     std::vector<std::string>& admittedUrls,
                                     const TurnClock& clock)
{
    holdDecisions.clear();
    events.clear();
    ageInvalidations.clear();
    admittedUrls.clear();

    std::unordered_map<std::uint32_t, const AdmissionFileView*> byFileno;
    std::unordered_set<std::string_view> barredUrls;
    std::unordered_set<std::string_view> boundUrls;
    // The age of a URL is that of its newest use by any of its files (their stamps converge only
    // at the URL's first credit of this session): the 24 h guard invalidates the URL for all of
    // them, so it must not read the age of whichever file is first in the queue. Computed only
    // where the guard reads it (at most one admission per class per pass).
    const auto urlAgeS = [&views](const std::string& url)
    {
        m_time_t newest = 0;
        bool found = false;
        for (const AdmissionFileView& v: views)
        {
            if (v.url && *v.url == url)
            {
                newest = found ? std::min(newest, v.urlAgeS) : v.urlAgeS;
                found = true;
            }
        }
        return newest;
    };
    for (const AdmissionFileView& view: views)
    {
        byFileno.emplace(view.fileno, &view);
        if (view.url && view.barred)
        {
            barredUrls.insert(*view.url);
        }
        if (view.url && view.bound)
        {
            boundUrls.insert(*view.url);
        }
    }

    if (mRekeyPending)
    {
        rekeySlotsAndWaiting(views, events);
        mRekeyPending = false;
    }

    // Prune the holders that stopped sending under their slot: gone from the engine (how they
    // left, cancel if unknown), completed (at the completion frame, before remove()), failed and
    // still waiting for their retry, or no longer hinted at the slot's URL (invalidated).
    for (Slot& slot: mSlots)
    {
        for (auto it = slot.holders.begin(); it != slot.holders.end();)
        {
            std::optional<AdmissionReason> pruned;
            const auto found = byFileno.find(it->fileno);
            if (found == byFileno.end())
            {
                const auto departure = mDepartures.find(it->fileno);
                pruned = departure == mDepartures.end() ? AdmissionReason::Cancel :
                                                          departureReason(departure->second);
            }
            else if (found->second->completed)
            {
                pruned = AdmissionReason::Complete;
            }
            else if (found->second->failed && !found->second->live)
            {
                pruned = AdmissionReason::Fail;
            }
            else if (!found->second->url || *found->second->url != slot.url)
            {
                pruned = AdmissionReason::Invalidate;
            }

            if (!pruned)
            {
                ++it;
                continue;
            }
            slot.lastPruned = *it;
            slot.lastPruneReason = *pruned;
            it = slot.holders.erase(it);
        }
    }

    // The turn limit's facts: credit on a slot's URL restarts its turn; the classes in which a
    // restored file of a URL that holds no slot (and did not yield) waits and could send now; and
    // the URLs that took the turn of a yielded URL that waits and could send now (they owe it).
    std::unordered_set<std::string_view> creditedUrls;
    std::unordered_set<std::string_view> stuckUrls;
    for (const AdmissionFileView& view: views)
    {
        if (view.url && view.urlCredited)
        {
            creditedUrls.insert(*view.url);
        }
        if (view.url && view.urlSendStuck)
        {
            stuckUrls.insert(*view.url);
        }
    }
    // Per class, among the files that wait and could send now (not holders, their URL holds no
    // slot): whether one belongs to a URL that has not yielded (a fresh waiter), and the oldest
    // yield among the URLs that have (round-robin: it is the next to get the turn back).
    std::unordered_set<int> freshWaiterClasses;
    std::unordered_map<int, std::uint64_t> oldestYieldWaiting;
    const auto collectWaiters = [this, &views, &freshWaiterClasses, &oldestYieldWaiting]()
    {
        freshWaiterClasses.clear();
        oldestYieldWaiting.clear();
        for (const AdmissionFileView& view: views)
        {
            const std::optional<int> cls = view.url ? classOf(view.size) : std::nullopt;
            if (!cls || isHolder(view.fileno) || !admissibleNow(view) || urlAdmitted(*view.url))
            {
                continue;
            }
            const auto yield = mYielded.find(*view.url);
            if (yield == mYielded.end())
            {
                freshWaiterClasses.insert(*cls);
                continue;
            }
            const auto oldest = oldestYieldWaiting.emplace(*cls, yield->second);
            if (!oldest.second)
            {
                oldest.first->second = std::min(oldest.first->second, yield->second);
            }
        }
    };
    collectWaiters();
    for (Slot& slot: mSlots)
    {
        if (creditedUrls.count(slot.url))
        {
            slot.progressRunDs = clock.runNowDs;
        }
    }

    // Decide each slot, first match wins: an unhonoured force-reconnect still pending on its
    // URL's pool; no holder left; every holder paused or held by the quota ledger; the turn limit
    // or a holder stuck inside a send without progress (no credit for turnMaxDs of run time, or
    // the URL's send stuck, while a restored file of another URL that could send waits in the
    // class, and the class holds no other slot); else keep.
    for (auto it = mSlots.begin(); it != mSlots.end();)
    {
        std::optional<AdmissionReason> release;
        bool quotaHold = false;
        if (it->unhonoured)
        {
            if (barredUrls.count(it->url))
            {
                release = AdmissionReason::Unhonoured;
            }
            else
            {
                it->unhonoured = false;
            }
        }
        if (!release && it->holders.empty())
        {
            release = it->lastPruneReason;
        }
        if (!release)
        {
            bool allHeld = true;
            bool allQuota = true;
            for (const Holder& holder: it->holders)
            {
                const AdmissionFileView& view = *byFileno.at(holder.fileno);
                allHeld = allHeld && view.userHeld;
                allQuota = allQuota && view.quotaHeld;
            }
            if (allHeld)
            {
                release = AdmissionReason::Pause;
                quotaHold = allQuota;
            }
        }
        dstime noCreditDs = -1;
        bool sendStuck = false;
        if (!release && (freshWaiterClasses.count(it->cls) || oldestYieldWaiting.count(it->cls)) &&
            admittedInClass(it->cls) == 1)
        {
            // The turn limit, or a holder stuck inside a send without progress: the same yield.
            const bool turnOver =
                clock.turnMaxDs > 0 && clock.runNowDs - it->progressRunDs >= clock.turnMaxDs;
            sendStuck = !turnOver && stuckUrls.count(it->url);
            if (turnOver || sendStuck)
            {
                release = AdmissionReason::Turn;
                noCreditDs = clock.runNowDs - it->progressRunDs;
                mYielded[it->url] = ++mYieldSeq;
            }
        }
        if (!release)
        {
            ++it;
            continue;
        }

        const Holder subject = it->holders.empty() ? it->lastPruned : it->holders.front();
        AdmissionEvent event;
        event.verb = AdmissionVerb::Release;
        event.url = std::move(it->url);
        event.cls = classOf(subject.size).value_or(it->cls);
        event.slot = it->cls;
        event.fileno = subject.fileno;
        event.size = subject.size;
        event.reason = *release;
        event.quotaHold = quotaHold;
        event.noCreditDs = noCreditDs;
        event.sendStuck = sendStuck;
        it = mSlots.erase(it);
        event.inClass = admittedInClass(event.slot);
        events.push_back(std::move(event));
    }

    // The slots released above (and the yields they gave back) change who waits: the admission
    // pass defers a yielded URL to the waiters of other URLs as they are now.
    collectWaiters();

    // Admission, in queue order. A file that may send (live, not paused or held by the quota
    // ledger, something to send, its URL not barred by a pending force-reconnect) joins the slot
    // its URL holds in its class, or creates one if its class has none and its URL holds none in
    // another class; else it waits.
    std::unordered_set<std::string_view> agedUrls;
    for (const AdmissionFileView& view: views)
    {
        const auto waiting = mWaitLogged.find(view.fileno);
        if (!view.url)
        {
            if (waiting != mWaitLogged.end())
            {
                AdmissionEvent event;
                event.verb = AdmissionVerb::Leave;
                event.url = waiting->second.url;
                event.cls = waiting->second.cls;
                event.fileno = view.fileno;
                event.size = waiting->second.size;
                event.reason = AdmissionReason::Invalidate;
                event.inClass = admittedInClass(waiting->second.cls);
                events.push_back(std::move(event));
                mWaitLogged.erase(waiting);
            }
            continue;
        }
        const std::string& url = *view.url;
        if (isHolder(view.fileno))
        {
            holdDecisions.emplace_back(view.fileno, false);
            continue;
        }

        bool held = true;
        const std::optional<int> cls = classOf(view.size);
        std::optional<AdmissionReason> leave;
        if (view.completed)
        {
            leave = AdmissionReason::Complete;
        }
        else if (view.failed && !view.live)
        {
            leave = AdmissionReason::Fail;
        }
        else if (!view.live)
        {
            leave = AdmissionReason::Cancel;
        }
        else if (view.userHeld)
        {
            leave = AdmissionReason::Pause;
        }

        if (!cls)
        {
            // No size classes yet: every restored file waits, silently.
        }
        else if (leave)
        {
            if (waiting != mWaitLogged.end())
            {
                AdmissionEvent event;
                event.verb = AdmissionVerb::Leave;
                event.url = url;
                event.cls = waiting->second.cls;
                event.fileno = view.fileno;
                event.size = view.size;
                event.reason = *leave;
                event.quotaHold = *leave == AdmissionReason::Pause && view.quotaHeld;
                event.inClass = admittedInClass(waiting->second.cls);
                events.push_back(std::move(event));
                mWaitLogged.erase(waiting);
            }
        }
        else if (!agedUrls.count(url))
        {
            // A URL that yielded its turn waits while a restored file of a URL that has not
            // yielded waits in its class, and behind the URLs that yielded before it.
            const auto yield = mYielded.find(url);
            const bool yieldedTurnDue =
                yield == mYielded.end() ||
                (!freshWaiterClasses.count(*cls) && oldestYieldWaiting.count(*cls) &&
                 yield->second == oldestYieldWaiting.at(*cls));
            const bool mayAdmit = admissibleNow(view) && yieldedTurnDue;
            const auto sibling = std::find_if(mSlots.begin(),
                                              mSlots.end(),
                                              [&url, &cls](const Slot& slot)
                                              {
                                                  return slot.cls == *cls && slot.url == url;
                                              });
            AdmissionEvent event;
            event.url = url;
            event.cls = *cls;
            event.fileno = view.fileno;
            event.size = view.size;
            event.reason = AdmissionReason::Fifo;
            bool logged = true;
            if (mayAdmit && sibling != mSlots.end())
            {
                sibling->holders.push_back(Holder{view.fileno, view.size});
                held = false;
                event.verb = AdmissionVerb::Join;
                event.slot = *cls;
                event.reason = AdmissionReason::Sibling;
            }
            else if (mayAdmit && !admittedInClass(*cls) && !urlAdmitted(url))
            {
                if (!boundUrls.count(url) && urlAgeS(url) >= maxUrlAgeS)
                {
                    // Not used for too long: the URL is invalidated instead of connected, and
                    // the turn passes to the next file.
                    agedUrls.insert(url);
                    ageInvalidations.push_back(url);
                    event.verb = AdmissionVerb::Release;
                    event.reason = AdmissionReason::Age;
                }
                else
                {
                    Slot slot;
                    slot.url = url;
                    slot.cls = *cls;
                    slot.holders.push_back(Holder{view.fileno, view.size});
                    slot.progressRunDs = clock.runNowDs;
                    mSlots.push_back(std::move(slot));
                    mYielded.erase(url);
                    admittedUrls.push_back(url);
                    held = false;
                    event.verb = AdmissionVerb::Admit;
                    event.slot = *cls;
                }
            }
            else if (waiting == mWaitLogged.end())
            {
                event.verb = AdmissionVerb::Wait;
            }
            else
            {
                logged = false; // still waiting, logged before
            }

            if (logged)
            {
                event.inClass = admittedInClass(*cls);
                if (event.verb == AdmissionVerb::Wait)
                {
                    mWaitLogged.emplace(view.fileno, Waiting{*cls, url, view.size});
                }
                else if (waiting != mWaitLogged.end())
                {
                    mWaitLogged.erase(waiting);
                }
                events.push_back(std::move(event));
            }
        }
        holdDecisions.emplace_back(view.fileno, held);
    }

    // Waiting files that left the engine.
    std::vector<std::uint32_t> gone;
    for (const auto& waiting: mWaitLogged)
    {
        if (!byFileno.count(waiting.first))
        {
            gone.push_back(waiting.first);
        }
    }
    std::sort(gone.begin(), gone.end());
    for (const std::uint32_t fileno: gone)
    {
        const auto waiting = mWaitLogged.find(fileno);
        const auto departure = mDepartures.find(fileno);
        AdmissionEvent event;
        event.verb = AdmissionVerb::Leave;
        event.url = waiting->second.url;
        event.cls = waiting->second.cls;
        event.fileno = fileno;
        event.size = waiting->second.size;
        event.reason = departure == mDepartures.end() ? AdmissionReason::Cancel :
                                                        departureReason(departure->second);
        event.inClass = admittedInClass(waiting->second.cls);
        events.push_back(std::move(event));
        mWaitLogged.erase(waiting);
    }
    mDepartures.clear();

    // URLs that yielded and that no file carries any more.
    for (auto it = mYielded.begin(); it != mYielded.end();)
    {
        const bool carried = std::any_of(views.begin(),
                                         views.end(),
                                         [&it](const AdmissionFileView& view)
                                         {
                                             return view.url && *view.url == it->first;
                                         });
        it = carried ? std::next(it) : mYielded.erase(it);
    }
}

// ========== Engine adapter ==========

// Once per checkPools pass, manager thread, uploadMutex held.
void UploadEngine::Impl::reconcilePinnedAdmissionsLocked()
{
    // Fresh sessions (no pinned pool, no slot, no waiting file) stop after one scan of the pools.
    // A waiting file keeps the table busy after the last pinned pool is gone (its URL was
    // invalidated and its pool closed), so its leave is logged and it is no longer tracked.
    const bool anyPinnedPool = std::any_of(poolMgr.mPools.begin(),
                                           poolMgr.mPools.end(),
                                           [](const std::unique_ptr<WsPool>& p)
                                           {
                                               return p && p->mPinned;
                                           });
    if (!anyPinnedPool && !mPinnedAdmission.hasSlots() && !mPinnedAdmission.hasWaiting())
    {
        mPinnedAdmission.clearDepartures();
        mPinnedAdmission.clearYielded();
        return;
    }

    // Restored uploads are admitted per size class, so none sends before the first USC reply.
    // While one waits for it, ask again at the refresh spacing (refreshPools keeps its own
    // throttle, failure backoff and in-flight gates; an empty reply has no backoff).
    if (!mPinnedAdmission.haveBounds())
    {
        const dstime nowDs = SteadyTime::ds();
        const bool refreshDue = !poolMgr.mLastRefreshStartedDs ||
                                SteadyTime::difference(nowDs, poolMgr.mLastRefreshStartedDs) >=
                                    WsPoolMgr::WS_REFRESH_MIN_INTERVAL;
        if (refreshDue && std::any_of(fileList.begin(),
                                      fileList.end(),
                                      [this](const WsUploadFile* f)
                                      {
                                          return f && !f->sessionUrlHint().empty() &&
                                                 f->continuingUpload(currentTime);
                                      }))
        {
            poolMgr.refreshPools(WsRefreshReason::PreAdmission);
        }
    }

    // URLs whose live pinned pool has an OPEN connection with a pending force-reconnect, and URLs
    // whose pool got new server credit since the previous pass (a use of the URL). The bar has no
    // time bound: a worker that never returns from its send (a send blocked by a zero window)
    // keeps its URL, and every other file of that URL, barred until it returns; its own file
    // stays stuck with it (a registered residual).
    std::vector<const std::string*> barredUrls;
    std::vector<const std::string*> creditedUrls;
    std::vector<const std::string*> sendStuckUrls;
    const dstime freshNowDs = SteadyTime::ds();
    dstime sendStuckWindowDs = kPinWindowMaxDs;
#ifdef MEGASDK_DEBUG_TEST_HOOKS_ENABLED
    // SDK-6775 seam: a test may shorten the no-progress window of a send-stuck holder.
    DEBUG_TEST_HOOK_WS_SEND_STUCK_WINDOW_DS(sendStuckWindowDs);
#endif
    for (const auto& p: poolMgr.mPools)
    {
        if (!p || !p->mPinned || p->mRetiring)
        {
            continue;
        }
        if (p->mCreditBytes != p->mUrlUseCreditBytes)
        {
            p->mUrlUseCreditBytes = p->mCreditBytes;
            creditedUrls.push_back(&p->mUrl);
        }
        SendStuckFacts stuck;
        stuck.resumeDs = poolMgr.mResumeDs;
        stuck.nowDs = freshNowDs;
        stuck.windowDs = sendStuckWindowDs;
        bool barred = false;
        for (const WsConn* const c: p->mConns)
        {
            if (!c)
            {
                continue;
            }
            barred = barred || c->forceReconnectPendingWhileOpen();
            const dstime enteredDs = c->mSendEnteredDs.load(std::memory_order_relaxed);
            if (enteredDs)
            {
                stuck.workerInSend = true;
                stuck.sendEnteredDs =
                    stuck.sendEnteredDs ? std::min(stuck.sendEnteredDs, enteredDs) : enteredDs;
            }
            stuck.lastProgressDs =
                std::max({stuck.lastProgressDs,
                          c->mLastInboundFrameDs.load(std::memory_order_relaxed),
                          c->mLastSendProgressDs.load(std::memory_order_relaxed)});
        }
        if (barred)
        {
            barredUrls.push_back(&p->mUrl);
        }
        if (sendStuckYieldDue(stuck))
        {
            sendStuckUrls.push_back(&p->mUrl);
        }
    }
    const auto listed = [](const std::vector<const std::string*>& urls, const std::string& url)
    {
        return std::any_of(urls.begin(),
                           urls.end(),
                           [&url](const std::string* u)
                           {
                               return *u == url;
                           });
    };

    // One view per hinted file, plus the files whose hint was cleared (invalidated) while they
    // held or waited for a slot, so their release or leave names the invalidation.
    const m_time_t nowWallS = m_time();
    std::vector<AdmissionFileView> views;
    for (WsUploadFile* const f: fileList)
    {
        if (!f)
        {
            continue;
        }
        const std::string& url = f->sessionUrlHint();
        if (url.empty() && !mPinnedAdmission.tracks(f->fileno()))
        {
            continue;
        }
        if (!url.empty() && listed(creditedUrls, url))
        {
            f->touchUrlUse(nowWallS);
        }
        AdmissionFileView view;
        view.fileno = f->fileno();
        view.url = url.empty() ? nullptr : &url;
        view.size = f->size();
        view.userHeld = f->pausedOrQuotaHeld();
        view.quotaHeld = f->quotaHeld();
        view.completed = f->uploadCompletedLocked();
        view.failed = f->hasFailed();
        view.live = f->continuingUpload(currentTime);
        view.sendable = f->hasPendingBytesOrEofToSend() || f->hasPool();
        view.bound = f->hasPool();
        view.barred = !url.empty() && listed(barredUrls, url);
        view.urlCredited = !url.empty() && listed(creditedUrls, url);
        view.urlSendStuck = !url.empty() && listed(sendStuckUrls, url);
        view.urlAgeS = nowWallS - f->urlLastUseWallS();
#ifdef MEGASDK_DEBUG_TEST_HOOKS_ENABLED
        if (!url.empty())
        {
            // SDK-6775 seam: a test may age the URL past the 24 h guard.
            DEBUG_TEST_HOOK_WS_PINNED_URL_AGE_S(url, view.urlAgeS);
        }
#endif
        views.push_back(view);
    }

    std::vector<std::pair<std::uint32_t, bool>> holdDecisions;
    std::vector<AdmissionEvent> events;
    std::vector<std::string> ageInvalidations;
    std::vector<std::string> admittedUrls;
    // The turn limit runs on run time: the freezes the manager detected do not count.
    TurnClock turnClock{SteadyTime::ds() - poolMgr.mFrozenTotalDs, kPinTurnMaxDs};
#ifdef MEGASDK_DEBUG_TEST_HOOKS_ENABLED
    // SDK-6775 seam: a test may shorten the turn limit.
    DEBUG_TEST_HOOK_WS_PINNED_TURN_MAX_DS(turnClock.turnMaxDs);
#endif
    mPinnedAdmission.reconcile(views,
                               Transfer::WS_RESUME_TIMEOUT_TS,
                               holdDecisions,
                               events,
                               ageInvalidations,
                               admittedUrls,
                               turnClock);

    bool wake = false;
    for (const auto& decision: holdDecisions)
    {
        const auto it = fileByNo.find(decision.first);
        if (it != fileByNo.end() && it->second && it->second->admissionHeld() != decision.second)
        {
            it->second->setAdmissionHeld(decision.second);
            wake = wake || !decision.second;
        }
    }

    const auto pinnedPoolOf = [this](const std::string& url) -> WsPool*
    {
        for (const auto& p: poolMgr.mPools)
        {
            if (p && p->mPinned && !p->mRetiring && p->mUrl == url)
            {
                return p.get();
            }
        }
        return nullptr;
    };

    for (const AdmissionEvent& event: events)
    {
        LOG_info << admissionEventLine(event, mPinnedAdmission.variant());
        if (event.verb == AdmissionVerb::Admit)
        {
            // A new slot: post its file's preflight first, ahead of anything the pool's workers
            // queue on the client thread (their handshakes when parallel handshakes are off);
            // then reset the pool's stall state and raise it to the pool connection limit (its
            // workers connect once the file is eligible).
            const auto head = fileByNo.find(event.fileno);
            if (head != fileByNo.end() && head->second && mCb.preflightStart &&
                (!mCb.canStartAnotherFile || mCb.canStartAnotherFile()))
            {
                (void)mCb.preflightStart(head->second->transfer());
            }
            if (WsPool* const pool = pinnedPoolOf(event.url))
            {
                pool->mPinStall.resetAt(SteadyTime::ds(), pool->mCreditBytes);
                if (pool->mNumberOfConnections < mPoolConnectionLimit)
                {
                    pool->setPoolNumConn(mPoolConnectionLimit);
                }
            }
            wake = true;
        }
        else if (event.verb == AdmissionVerb::Release)
        {
#ifdef MEGASDK_DEBUG_TEST_HOOKS_ENABLED
            // SDK-6775 observer (manager thread, under uploadMutex).
            DEBUG_TEST_HOOK_WS_ADMISSION_RELEASED(wsUrlHash8(event.url),
                                                  admissionReasonName(event.reason));
#endif
            // A released URL whose pool has nothing left to send but still has waiting files
            // goes back to one parked thread (its worker sheds the connection).
            WsPool* const pool = event.slot >= 0 && !mPinnedAdmission.urlAdmitted(event.url) ?
                                     pinnedPoolOf(event.url) :
                                     nullptr;
            if (pool && !pool->mNoReferenceSinceDs && poolMgr.poolHasNoWork(*pool) &&
                pool->mNumberOfConnections > 1)
            {
                pool->setPoolNumConn(1);
            }
            wake = true;
        }
    }
    for (const std::string& url: ageInvalidations)
    {
        queuePinnedInvalidationLocked(url, PinnedInvalidationReason::Age);
    }
    if (wake)
    {
        notifyWorkersLocked();
    }
}

} // namespace ws
} // namespace mega

#endif // MEGA_USE_WSUPLOAD
