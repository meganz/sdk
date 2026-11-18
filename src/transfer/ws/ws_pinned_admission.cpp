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
#include <sstream>
#include <unordered_map>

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
        case AdmissionReason::Eager:
            return "eager";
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
    return os.str();
}

// ========== PinnedAdmissionTable ==========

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

bool PinnedAdmissionTable::urlAdmitted(const std::string& url) const
{
    (void)url; // variant 0: every URL may send
    return true;
}

bool PinnedAdmissionTable::hasSlots() const noexcept
{
    return !mSlots.empty();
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

void PinnedAdmissionTable::reconcile(const std::vector<AdmissionFileView>& views,
                                     const m_time_t maxUrlAgeS,
                                     std::vector<std::pair<std::uint32_t, bool>>& holdDecisions,
                                     std::vector<AdmissionEvent>& events,
                                     std::vector<std::string>& ageInvalidations,
                                     std::vector<std::string>& admittedUrls)
{
    holdDecisions.clear();
    events.clear();
    ageInvalidations.clear();
    admittedUrls.clear();
    (void)maxUrlAgeS;
    mRekeyPending = false;

    // Variant 0: no slot and no hold. Each restored file is logged once as admitted, at the first
    // pass where its size class is known; inClass counts the distinct URLs of the live restored
    // files of that class.
    std::unordered_set<std::uint32_t> present;
    std::unordered_map<int, std::unordered_set<std::string>> urlsPerClass;
    for (const AdmissionFileView& view: views)
    {
        if (!view.url)
        {
            continue;
        }
        holdDecisions.emplace_back(view.fileno, false);
        present.insert(view.fileno);
        const std::optional<int> cls = classOf(view.size);
        if (cls && view.live && !view.completed)
        {
            urlsPerClass[*cls].insert(*view.url);
        }
    }

    for (const AdmissionFileView& view: views)
    {
        const std::optional<int> cls = classOf(view.size);
        if (!view.url || !cls || !view.live || view.completed || mEagerLogged.count(view.fileno))
        {
            continue;
        }
        AdmissionEvent event;
        event.verb = AdmissionVerb::Admit;
        event.url = *view.url;
        event.cls = *cls;
        event.fileno = view.fileno;
        event.size = view.size;
        event.reason = AdmissionReason::Eager;
        event.inClass = urlsPerClass[*cls].size();
        events.push_back(std::move(event));
        mEagerLogged.insert(view.fileno);
    }

    for (auto it = mEagerLogged.begin(); it != mEagerLogged.end();)
    {
        it = present.count(*it) ? std::next(it) : mEagerLogged.erase(it);
    }
    mDepartures.clear();
}

// ========== Engine adapter ==========

// Once per checkPools pass, manager thread, uploadMutex held.
void UploadEngine::Impl::reconcilePinnedAdmissionsLocked()
{
    // Fresh sessions (no pinned pool, no slot) stop after one scan of the pools.
    const bool anyPinnedPool = std::any_of(poolMgr.mPools.begin(),
                                           poolMgr.mPools.end(),
                                           [](const std::unique_ptr<WsPool>& p)
                                           {
                                               return p && p->mPinned;
                                           });
    if (!anyPinnedPool && !mPinnedAdmission.hasSlots())
    {
        mPinnedAdmission.clearDepartures();
        return;
    }

    // URLs whose live pinned pool has an OPEN connection with a pending force-reconnect.
    std::vector<const std::string*> barredUrls;
    for (const auto& p: poolMgr.mPools)
    {
        if (!p || !p->mPinned || p->mRetiring)
        {
            continue;
        }
        for (const WsConn* const c: p->mConns)
        {
            if (c && c->readyState.load(std::memory_order_relaxed) == WsConn::ReadyState::OPEN &&
                c->mForceReconnect.load(std::memory_order_relaxed))
            {
                barredUrls.push_back(&p->mUrl);
                break;
            }
        }
    }

    std::vector<AdmissionFileView> views;
    for (WsUploadFile* const f: fileList)
    {
        if (!f || f->sessionUrlHint().empty())
        {
            continue;
        }
        const std::string& url = f->sessionUrlHint();
        AdmissionFileView view;
        view.fileno = f->fileno();
        view.url = &url;
        view.size = f->size();
        view.userHeld = f->paused();
        view.quotaHeld = f->quotaHeld();
        view.completed = f->uploadCompletedLocked();
        view.failed = f->hasFailed();
        view.live = f->continuingUpload(currentTime);
        view.sendable = f->hasPendingBytesOrEofToSend() || f->hasPool();
        view.bound = f->hasPool();
        view.barred = std::any_of(barredUrls.begin(),
                                  barredUrls.end(),
                                  [&url](const std::string* barred)
                                  {
                                      return *barred == url;
                                  });
        views.push_back(view);
    }

    std::vector<std::pair<std::uint32_t, bool>> holdDecisions;
    std::vector<AdmissionEvent> events;
    std::vector<std::string> ageInvalidations;
    std::vector<std::string> admittedUrls;
    mPinnedAdmission.reconcile(views,
                               Transfer::WS_RESUME_TIMEOUT_TS,
                               holdDecisions,
                               events,
                               ageInvalidations,
                               admittedUrls);

    for (const AdmissionEvent& event: events)
    {
        LOG_info << admissionEventLine(event, mPinnedAdmission.variant());
#ifdef MEGASDK_DEBUG_TEST_HOOKS_ENABLED
        if (event.verb == AdmissionVerb::Release)
        {
            // SDK-6775 observer (manager thread, under uploadMutex).
            DEBUG_TEST_HOOK_WS_ADMISSION_RELEASED(wsUrlHash8(event.url),
                                                  admissionReasonName(event.reason));
        }
#endif
    }
    for (const std::string& url: ageInvalidations)
    {
        queuePinnedInvalidationLocked(url, PinnedInvalidationReason::Age);
    }
    // Variant 0 holds nothing and creates no slot, so holdDecisions and admittedUrls need no
    // action here.
}

} // namespace ws
} // namespace mega

#endif // MEGA_USE_WSUPLOAD
