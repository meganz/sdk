/**
 * @file mega/transfer/ws/ws_pinned_admission.h
 * @brief PinnedAdmissionTable — which restored (pinned) websocket uploads may
 *        send, per size class, and the [WsAdmit] log lines of its decisions.
 *
 *        Pure bookkeeping: the engine builds one AdmissionFileView per file
 *        under uploadMutex once per manager pass and applies the decisions.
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

#ifndef MEGA_TRANSFER_WS_WS_PINNED_ADMISSION_H
#define MEGA_TRANSFER_WS_WS_PINNED_ADMISSION_H 1

#ifdef MEGA_USE_WSUPLOAD

#include "mega/types.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace mega
{
namespace ws
{

// How a file left the engine (UploadEngine::Impl::remove()).
enum class Departure : std::uint8_t
{
    Complete,
    Cancel,
    Fail
};

// One file that has a session URL hint or holds an admission slot, in fileList order.
struct AdmissionFileView
{
    std::uint32_t fileno{0};
    const std::string* url{nullptr}; // the session URL hint; nullptr = hint cleared
    m_off_t size{0};
    bool userHeld{false}; // paused by the user or held by the quota ledger
    bool quotaHeld{false}; // held by the quota ledger
    bool completed{false}; // the completion frame arrived
    bool failed{false};
    bool live{false}; // continuingUpload() and not aborted
    bool sendable{false}; // bytes or EOF to send, or bound to a pool
    bool bound{false};
    // The non-retiring pinned pool of this URL has an OPEN connection with a pending
    // force-reconnect, whether or not this file is bound to it.
    bool barred{false};
    m_time_t urlAgeS{0}; // since the URL was last used
};

enum class AdmissionVerb : std::uint8_t
{
    Wait, // a file starts waiting for its class's slot
    Admit, // a file creates a slot
    Join, // a file joins the slot its URL already holds in its class
    Release, // a slot is released (or an aged URL gives up its turn)
    Leave, // a waiting file stops waiting without an admission
    Rekey // the size classes changed
};

enum class AdmissionReason : std::uint8_t
{
    Complete,
    Pause,
    Cancel,
    Invalidate,
    Fail,
    Age,
    Unhonoured,
    Eager, // admission variant 0: every restored file sends at once
    Fifo,
    Sibling,
    Bounds,
    Rekey
};

const char* admissionVerbName(AdmissionVerb verb) noexcept;
const char* admissionReasonName(AdmissionReason reason) noexcept;

struct AdmissionEvent
{
    AdmissionVerb verb{AdmissionVerb::Wait};
    std::string url; // empty: no URL (urlh=-)
    int cls{-1}; // -1: unknown (cls=-)
    int slot{-1}; // the class of the slot involved; -1: none (slot=-)
    std::uint32_t fileno{0};
    m_off_t size{0};
    AdmissionReason reason{AdmissionReason::Fifo};
    std::size_t inClass{0}; // admitted URLs in the class after the event
    bool quotaHold{false}; // Release/Leave by a quota hold (hold=quota)
    bool collide{false}; // a rekey left two slots in one class (collide=1)
    int classes{-1}; // Rekey of the bounds: number of size classes (classes=)
};

// "[WsAdmit] <verb> urlh=<8hex|-> cls=<n|-> slot=<n|-> fileno=<n> size=<bytes> reason=<r>
//  inClass=<n> variant=<v>[ hold=quota][ collide=1][ classes=<n>]"
std::string admissionEventLine(const AdmissionEvent& event, int variant);

class PinnedAdmissionTable
{
public:
    // Admission variant: 0 = every restored file sends at once (no hold, no slot).
    static constexpr int kVariant = 0;

    // The size classes of an applied USC reply (each the max size of its class, 0 = unbounded).
    // True when they replace different bounds (a rekey); false for the first or identical ones.
    bool setClassBounds(std::vector<m_off_t> maxima);
    bool haveBounds() const noexcept;
    const std::vector<m_off_t>& classBounds() const noexcept;
    std::optional<int> classOf(m_off_t size) const noexcept;

    // Whether files of this URL may send (O(#slots)).
    bool urlAdmitted(const std::string& url) const;
    bool hasSlots() const noexcept;
    std::size_t admittedInClass(int cls) const;

    // remove() records how a file left; the next reconcile consumes and clears the records.
    void noteDeparture(std::uint32_t fileno, Departure departure);
    void clearDepartures();
    // An unhonoured force-reconnect on the URL's pool: release its slot at the next reconcile if
    // the flag is still pending then. Cleared at that slot's release.
    void markUnhonoured(const std::string& url);

    // One pass. Outputs (cleared first):
    //  - holdDecisions: (fileno, held) for every view with a URL, in view order;
    //  - events: the [WsAdmit] lines of the pass, in order;
    //  - ageInvalidations: URLs that waited too long since their last use (to invalidate);
    //  - admittedUrls: URLs whose slot was created in this pass (not sibling joins).
    void reconcile(const std::vector<AdmissionFileView>& views,
                   m_time_t maxUrlAgeS,
                   std::vector<std::pair<std::uint32_t, bool>>& holdDecisions,
                   std::vector<AdmissionEvent>& events,
                   std::vector<std::string>& ageInvalidations,
                   std::vector<std::string>& admittedUrls);

    int variant() const noexcept
    {
        return kVariant;
    }

private:
    struct Slot
    {
        std::string url;
        int cls{0};
        std::vector<std::uint32_t> holders;
        bool unhonoured{false};
    };

    std::vector<m_off_t> mMaxima;
    bool mHaveBounds{false};
    bool mRekeyPending{false};
    std::vector<Slot> mSlots;
    std::unordered_map<std::uint32_t, Departure> mDepartures;
    std::unordered_set<std::uint32_t> mWaitLogged;
    std::unordered_set<std::uint32_t> mEagerLogged; // variant 0
};

} // namespace ws
} // namespace mega

#endif // MEGA_USE_WSUPLOAD

#endif // MEGA_TRANSFER_WS_WS_PINNED_ADMISSION_H
