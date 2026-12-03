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
    Fail,
    Invalidate // its session URL was invalidated while it held or waited for a slot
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
    // The URL's pinned pool got new server credit since the previous pass (a use of the URL).
    bool urlCredited{false};
    // The URL's pinned pool has a worker blocked inside a send with no accepted bytes and no
    // server frame for the longest window (sendStuckYieldDue): it gives its turn away.
    bool urlSendStuck{false};
};

// The turn limit of an admitted restored upload: an admitted URL that got no server credit for
// kPinTurnMaxDs of run time gives its class's turn to a restored file of another URL waiting in
// that class (AdmissionReason::Turn). It must outlast the watchdog's usual way out of a silent
// server (3 episodes of at most kPinWindowMaxDs + handshake), so a yield normally comes only when
// the watchdog cannot see the stall (a stuck reader, connections that close inside the window, a
// disabled watchdog). 40 min.
constexpr dstime kPinTurnMaxDs = 24000;

// The clock of the turn limit: run time (the steady clock minus the freezes the manager
// detected), so a freeze neither counts nor restarts the turn. turnMaxDs 0 = no turn limit.
struct TurnClock
{
    dstime runNowDs{0};
    dstime turnMaxDs{0};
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
    Turn, // the turn limit passed the class's turn to another URL (kPinTurnMaxDs)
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
    dstime noCreditDs{-1}; // Release reason=turn: run time without credit (noCreditS=)
    bool sendStuck{false}; // Release reason=turn by a send stuck without progress (sendStuck=1)
};

// "[WsAdmit] <verb> urlh=<8hex|-> cls=<n|-> slot=<n|-> fileno=<n> size=<bytes> reason=<r>
//  inClass=<n> variant=<v>[ hold=quota][ collide=1][ classes=<n>][ noCreditS=<s>][ sendStuck=1]"
std::string admissionEventLine(const AdmissionEvent& event, int variant);

class PinnedAdmissionTable
{
public:
    // Admission variant: 1 = at most one admitted session URL per size class, FIFO.
    static constexpr int kVariant = 1;

    // The size classes of an applied USC reply (each the max size of its class, 0 = unbounded).
    // True when they replace different bounds (a rekey); false for the first or identical ones.
    bool setClassBounds(std::vector<m_off_t> maxima);
    bool haveBounds() const noexcept;
    const std::vector<m_off_t>& classBounds() const noexcept;
    std::optional<int> classOf(m_off_t size) const noexcept;

    // Whether files of this URL may send (O(#slots)).
    bool urlAdmitted(const std::string& url) const;
    bool hasSlots() const noexcept;
    // Whether a file's wait was logged and its admission or leave was not (yet).
    bool hasWaiting() const noexcept;
    std::size_t admittedInClass(int cls) const;
    // Whether the file holds a slot (O(#slots)).
    bool isHolder(std::uint32_t fileno) const;
    // Whether the file holds a slot or waits for one (O(#slots)).
    bool tracks(std::uint32_t fileno) const;

    // remove() records how a file left; the next reconcile consumes and clears the records.
    void noteDeparture(std::uint32_t fileno, Departure departure);
    void clearDepartures();
    // An unhonoured force-reconnect on the URL's pool: release its slot at the next reconcile if
    // the flag is still pending then. Cleared at that slot's release.
    void markUnhonoured(const std::string& url);
    // The turn clocks of the slots start again at runNowDs (an engine restart: the time it was
    // stopped is not time without credit).
    void restartTurnClocks(dstime runNowDs);
    // Whether the URL gave its class's turn away and waits behind restored files of other URLs.
    bool yielded(const std::string& url) const;
    // Forgets the URLs that yielded (nothing restored is left to schedule).
    void clearYielded();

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
                   std::vector<std::string>& admittedUrls,
                   const TurnClock& clock = TurnClock{});

    int variant() const noexcept
    {
        return kVariant;
    }

private:
    struct Holder
    {
        std::uint32_t fileno{0};
        m_off_t size{0};
    };

    // One admitted session URL in one size class; its holders are the files of that URL and
    // class that send under it (the first one created it).
    struct Slot
    {
        std::string url;
        int cls{0};
        std::vector<Holder> holders;
        bool unhonoured{false};
        // The holder whose prune emptied the slot, and why.
        Holder lastPruned;
        AdmissionReason lastPruneReason{AdmissionReason::Cancel};
        // Run time (TurnClock) of the slot's creation or of its URL's last credit since then.
        dstime progressRunDs{0};
    };

    // A file whose wait was logged: its class then and its URL (for its leave line).
    struct Waiting
    {
        int cls{0};
        std::string url;
        m_off_t size{0};
    };

    const Slot* slotOf(const std::string& url) const;
    void rekeySlotsAndWaiting(const std::vector<AdmissionFileView>& views,
                              std::vector<AdmissionEvent>& events);

    std::vector<m_off_t> mMaxima;
    bool mHaveBounds{false};
    bool mRekeyPending{false};
    std::vector<Slot> mSlots;
    std::unordered_map<std::uint32_t, Departure> mDepartures;
    std::unordered_map<std::uint32_t, Waiting> mWaitLogged;

    // A URL that gave its class's turn away (AdmissionReason::Turn), with the order of that yield
    // (mYieldSeq, monotonic). Turns go round: a yielded URL is admitted again only when no restored
    // file of a URL that has not yielded waits in its class (the class is taken from the files
    // each pass), and then the oldest yield of the class goes first. Erased at the URL's
    // admission, or when no file carries it.
    std::unordered_map<std::string, std::uint64_t> mYielded;
    std::uint64_t mYieldSeq{0};
};

} // namespace ws
} // namespace mega

#endif // MEGA_USE_WSUPLOAD

#endif // MEGA_TRANSFER_WS_WS_PINNED_ADMISSION_H
