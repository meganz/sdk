/**
 * (c) 2026 by MEGA Privacy Kft, Csomad, Hungary
 *
 * This file is part of the MEGA SDK - Client Access Engine.
 *
 * SDK-6775 — unit cells for PinnedAdmissionTable (mega/transfer/ws/ws_pinned_admission.h):
 * at most one restored (pinned) upload URL sends per size class, beside the class pool.
 *   - U6/U7 one admitted URL per class, keyed by size; nothing before the first size classes;
 *           paused files take no slot; FIFO within a class;
 *   - U12   holders pruned before the slot is decided (siblings, completion before remove(),
 *           failures, invalidation, departures), unhonoured releases and the barred URL, the
 *           cross-class rule, re-keying, the 24 h age guard (URL-wide), the turn limit.
 * Every cell asserts the final behaviour of the fix. Plus the [WsAdmit] line format.
 */

#include "mega/transfer/ws/ws_pinned_admission.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

#ifdef MEGA_USE_WSUPLOAD

// ::mega:: prefixes throughout: under C++20 a bare `mega::` combined with a
// `using namespace std;` in a translation unit resolves ambiguously against
// std::mega (SI prefix helpers).
using ::mega::dstime;
using ::mega::m_time_t;
using ::mega::ws::AdmissionEvent;
using ::mega::ws::admissionEventLine;
using ::mega::ws::AdmissionFileView;
using ::mega::ws::AdmissionReason;
using ::mega::ws::AdmissionVerb;
using ::mega::ws::Departure;
using ::mega::ws::kPinTurnMaxDs;
using ::mega::ws::PinnedAdmissionTable;
using ::mega::ws::TurnClock;

namespace
{

constexpr m_off_t kMiB = 1048576;
constexpr m_time_t kMaxUrlAgeS = 24 * 3600;
const std::vector<m_off_t> kBounds{10 * kMiB, 0}; // class 0: < 10 MiB; class 1: the rest

const std::string U1 = "wss://u1.example.invalid/ws/a";
const std::string U2 = "wss://u2.example.invalid/ws/b";
const std::string U3 = "wss://u3.example.invalid/ws/c";
const std::string U4 = "wss://u4.example.invalid/ws/d";
const std::string U5 = "wss://u5.example.invalid/ws/e";

struct FileSpec
{
    std::uint32_t fileno{0};
    std::string url; // empty: hint cleared
    m_off_t size{0};
    bool userHeld{false};
    bool quotaHeld{false};
    bool completed{false};
    bool failed{false};
    bool live{true};
    bool sendable{true};
    bool bound{false};
    bool barred{false};
    m_time_t urlAgeS{0};
    bool urlCredited{false};
    bool urlSendStuck{false};
};

FileSpec file(const std::uint32_t fileno, const std::string& url, const m_off_t size)
{
    FileSpec f;
    f.fileno = fileno;
    f.url = url;
    f.size = size;
    return f;
}

FileSpec* byFileno(std::vector<FileSpec>& files, const std::uint32_t fileno)
{
    for (FileSpec& f: files)
    {
        if (f.fileno == fileno)
        {
            return &f;
        }
    }
    return nullptr;
}

void eraseFile(std::vector<FileSpec>& files, const std::uint32_t fileno)
{
    files.erase(std::remove_if(files.begin(),
                               files.end(),
                               [fileno](const FileSpec& f)
                               {
                                   return f.fileno == fileno;
                               }),
                files.end());
}

struct Pass
{
    std::map<std::uint32_t, bool> held;
    std::vector<AdmissionEvent> events;
    std::vector<std::string> ageInvalidations;
    std::vector<std::string> admittedUrls;

    bool isHeld(const std::uint32_t fileno) const
    {
        const auto it = held.find(fileno);
        return it != held.end() && it->second;
    }

    bool isAdmitted(const std::uint32_t fileno) const
    {
        const auto it = held.find(fileno);
        return it != held.end() && !it->second;
    }

    std::size_t count(const AdmissionVerb verb) const
    {
        return static_cast<std::size_t>(std::count_if(events.begin(),
                                                      events.end(),
                                                      [verb](const AdmissionEvent& e)
                                                      {
                                                          return e.verb == verb;
                                                      }));
    }

    const AdmissionEvent* find(const AdmissionVerb verb, const std::uint32_t fileno) const
    {
        for (const AdmissionEvent& e: events)
        {
            if (e.verb == verb && e.fileno == fileno)
            {
                return &e;
            }
        }
        return nullptr;
    }
};

Pass runPass(PinnedAdmissionTable& table,
             const std::vector<FileSpec>& files,
             const m_time_t maxUrlAgeS = kMaxUrlAgeS,
             const TurnClock& clock = TurnClock{})
{
    std::vector<AdmissionFileView> views;
    for (const FileSpec& f: files)
    {
        AdmissionFileView v;
        v.fileno = f.fileno;
        v.url = f.url.empty() ? nullptr : &f.url;
        v.size = f.size;
        v.userHeld = f.userHeld || f.quotaHeld;
        v.quotaHeld = f.quotaHeld;
        v.completed = f.completed;
        v.failed = f.failed;
        v.live = f.live;
        v.sendable = f.sendable;
        v.bound = f.bound;
        v.barred = f.barred;
        v.urlAgeS = f.urlAgeS;
        v.urlCredited = f.urlCredited;
        v.urlSendStuck = f.urlSendStuck;
        views.push_back(v);
    }
    Pass pass;
    std::vector<std::pair<std::uint32_t, bool>> holds;
    table.reconcile(views,
                    maxUrlAgeS,
                    holds,
                    pass.events,
                    pass.ageInvalidations,
                    pass.admittedUrls,
                    clock);
    for (const auto& h: holds)
    {
        pass.held[h.first] = h.second;
    }
    return pass;
}

void expectRelease(const Pass& pass,
                   const std::uint32_t fileno,
                   const AdmissionReason reason,
                   const int slot)
{
    const AdmissionEvent* e = pass.find(AdmissionVerb::Release, fileno);
    ASSERT_NE(e, nullptr) << "no release event for fileno " << fileno;
    EXPECT_EQ(e->reason, reason);
    EXPECT_EQ(e->slot, slot);
}

void expectAdmit(const Pass& pass, const std::uint32_t fileno, const int cls)
{
    EXPECT_TRUE(pass.isAdmitted(fileno));
    const AdmissionEvent* e = pass.find(AdmissionVerb::Admit, fileno);
    ASSERT_NE(e, nullptr) << "no admit event for fileno " << fileno;
    EXPECT_EQ(e->reason, AdmissionReason::Fifo);
    EXPECT_EQ(e->cls, cls);
    EXPECT_EQ(e->slot, cls);
    EXPECT_EQ(e->inClass, 1u);
}

} // namespace

// ---------- U6 / U7 ----------

TEST(WsPinnedAdmission, U6_OneAdmittedRestoredUrlPerSizeClass)
{
    PinnedAdmissionTable table;
    EXPECT_FALSE(table.setClassBounds(kBounds)); // the first bounds are no rekey
    std::vector<FileSpec> files{file(1, U1, kMiB), file(2, U2, 2 * kMiB), file(3, U3, 20 * kMiB)};

    Pass p = runPass(table, files);
    expectAdmit(p, 1, 0);
    EXPECT_TRUE(p.isHeld(2));
    expectAdmit(p, 3, 1);
    EXPECT_EQ(p.admittedUrls, (std::vector<std::string>{U1, U3}));
    const AdmissionEvent* wait = p.find(AdmissionVerb::Wait, 2);
    ASSERT_NE(wait, nullptr);
    EXPECT_EQ(wait->cls, 0);
    EXPECT_EQ(wait->slot, -1);
    EXPECT_TRUE(table.urlAdmitted(U1));
    EXPECT_FALSE(table.urlAdmitted(U2));
    EXPECT_TRUE(table.urlAdmitted(U3));
    EXPECT_EQ(table.admittedInClass(0), 1u);
    EXPECT_EQ(table.admittedInClass(1), 1u);
    EXPECT_EQ(table.variant(), 1);

    // A steady pass changes nothing and logs nothing (wait is logged once).
    p = runPass(table, files);
    EXPECT_TRUE(p.events.empty());
    EXPECT_TRUE(p.admittedUrls.empty());
    EXPECT_TRUE(p.isAdmitted(1));
    EXPECT_TRUE(p.isHeld(2));
    EXPECT_TRUE(p.isAdmitted(3));
}

TEST(WsPinnedAdmission, U6_NoAdmissionBeforeTheFirstSizeClasses)
{
    PinnedAdmissionTable table;
    const std::vector<FileSpec> files{file(1, U1, kMiB), file(2, U2, 20 * kMiB)};

    Pass p = runPass(table, files);
    EXPECT_TRUE(p.isHeld(1));
    EXPECT_TRUE(p.isHeld(2));
    EXPECT_EQ(p.count(AdmissionVerb::Admit), 0u);
    EXPECT_TRUE(p.admittedUrls.empty());
    EXPECT_FALSE(table.urlAdmitted(U1));

    table.setClassBounds(kBounds);
    p = runPass(table, files);
    expectAdmit(p, 1, 0);
    expectAdmit(p, 2, 1);
}

TEST(WsPinnedAdmission, U7_PausedFilesTakeNoSlotAndTurnsAreFifoWithinAClass)
{
    PinnedAdmissionTable table;
    table.setClassBounds(kBounds);
    std::vector<FileSpec> files{file(1, U1, kMiB), file(2, U2, kMiB), file(3, U3, 2 * kMiB)};
    byFileno(files, 1)->userHeld = true;

    Pass p = runPass(table, files);
    EXPECT_TRUE(p.isHeld(1)); // paused: never admitted, no pool
    expectAdmit(p, 2, 0);
    EXPECT_TRUE(p.isHeld(3));
    EXPECT_EQ(table.admittedInClass(0), 1u);

    // Unpaused: waits for the turn like the others.
    byFileno(files, 1)->userHeld = false;
    p = runPass(table, files);
    EXPECT_TRUE(p.isHeld(1));
    EXPECT_TRUE(p.isAdmitted(2));

    // The holder completes: the turn goes to the first waiting file of the class.
    byFileno(files, 2)->completed = true;
    p = runPass(table, files);
    expectRelease(p, 2, AdmissionReason::Complete, 0);
    expectAdmit(p, 1, 0);
    EXPECT_TRUE(p.isHeld(3));

    // The new holder is cancelled (removed): released, the next one admitted.
    eraseFile(files, 2);
    table.noteDeparture(1, Departure::Cancel);
    eraseFile(files, 1);
    p = runPass(table, files);
    expectRelease(p, 1, AdmissionReason::Cancel, 0);
    expectAdmit(p, 3, 0);

    // The holder is held by the quota ledger: released as a pause (hold=quota), the turn passes.
    files.push_back(file(4, U4, kMiB));
    byFileno(files, 3)->quotaHeld = true;
    p = runPass(table, files);
    expectRelease(p, 3, AdmissionReason::Pause, 0);
    const AdmissionEvent* quota = p.find(AdmissionVerb::Release, 3);
    EXPECT_TRUE(quota && quota->quotaHold);
    EXPECT_TRUE(p.isHeld(3));
    expectAdmit(p, 4, 0);
}

// ---------- U12 ----------

TEST(WsPinnedAdmission, U12_SiblingJoinsItsUrlsSlotAndKeepsItWhileASiblingSends)
{
    PinnedAdmissionTable table;
    table.setClassBounds(kBounds);
    std::vector<FileSpec> files{file(1, U1, kMiB), file(2, U1, 2 * kMiB), file(3, U2, kMiB)};

    Pass p = runPass(table, files);
    expectAdmit(p, 1, 0);
    EXPECT_TRUE(p.isAdmitted(2));
    const AdmissionEvent* join = p.find(AdmissionVerb::Join, 2);
    ASSERT_NE(join, nullptr);
    EXPECT_EQ(join->reason, AdmissionReason::Sibling);
    EXPECT_EQ(join->slot, 0);
    EXPECT_TRUE(p.isHeld(3));
    EXPECT_EQ(p.admittedUrls, (std::vector<std::string>{U1}));
    EXPECT_EQ(table.admittedInClass(0), 1u);

    // One sibling completes while the other still sends: the slot stays, no line.
    byFileno(files, 1)->completed = true;
    p = runPass(table, files);
    EXPECT_EQ(p.count(AdmissionVerb::Release), 0u);
    EXPECT_TRUE(p.events.empty());
    EXPECT_TRUE(p.isAdmitted(2));
    EXPECT_TRUE(p.isHeld(3));
    EXPECT_TRUE(table.urlAdmitted(U1));

    // ... and is removed: still kept.
    table.noteDeparture(1, Departure::Complete);
    eraseFile(files, 1);
    p = runPass(table, files);
    EXPECT_EQ(p.count(AdmissionVerb::Release), 0u);
    EXPECT_TRUE(p.isHeld(3));

    // The last sibling completes: released at its completion, not at remove().
    byFileno(files, 2)->completed = true;
    p = runPass(table, files);
    expectRelease(p, 2, AdmissionReason::Complete, 0);
    expectAdmit(p, 3, 0);
    EXPECT_FALSE(table.urlAdmitted(U1));
}

TEST(WsPinnedAdmission, U12_FilesOfOneUrlInTwoClassesTakeTurns)
{
    PinnedAdmissionTable table;
    table.setClassBounds(kBounds);
    std::vector<FileSpec> files{file(1, U1, kMiB), file(2, U1, 20 * kMiB), file(3, U2, 30 * kMiB)};

    // The URL holds a slot in class 0, so its class-1 file waits; class 1 goes to the next URL.
    Pass p = runPass(table, files);
    expectAdmit(p, 1, 0);
    EXPECT_TRUE(p.isHeld(2));
    expectAdmit(p, 3, 1);

    byFileno(files, 3)->completed = true;
    p = runPass(table, files);
    expectRelease(p, 3, AdmissionReason::Complete, 1);
    EXPECT_TRUE(p.isHeld(2)); // U1 still holds class 0

    byFileno(files, 1)->completed = true;
    p = runPass(table, files);
    expectRelease(p, 1, AdmissionReason::Complete, 0);
    expectAdmit(p, 2, 1);
}

TEST(WsPinnedAdmission, U12_UnhonouredReleasePassesTheTurnAndTheUrlRejoinsAfterHonour)
{
    PinnedAdmissionTable table;
    table.setClassBounds(kBounds);
    std::vector<FileSpec> files{file(1, U1, kMiB), file(2, U1, 2 * kMiB), file(3, U2, kMiB)};
    byFileno(files, 1)->bound = true;

    Pass p = runPass(table, files);
    expectAdmit(p, 1, 0);
    EXPECT_TRUE(p.isAdmitted(2));
    EXPECT_TRUE(p.isHeld(3));

    // An admitted connection keeps a force-reconnect pending: no release by itself.
    byFileno(files, 1)->barred = true;
    byFileno(files, 2)->barred = true;
    p = runPass(table, files);
    EXPECT_TRUE(p.events.empty());
    EXPECT_TRUE(p.isAdmitted(1));

    // The unhonoured-fire scan marks it while the flag is still pending: exactly one release; the
    // unbound sibling of the barred URL stays barred and the turn goes to the next URL.
    table.markUnhonoured(U1);
    p = runPass(table, files);
    EXPECT_EQ(p.count(AdmissionVerb::Release), 1u);
    const AdmissionEvent* release = p.events.empty() ? nullptr : &p.events.front();
    ASSERT_NE(release, nullptr);
    EXPECT_EQ(release->verb, AdmissionVerb::Release);
    EXPECT_EQ(release->reason, AdmissionReason::Unhonoured);
    EXPECT_EQ(release->url, U1);
    EXPECT_TRUE(p.isHeld(1));
    EXPECT_TRUE(p.isHeld(2));
    expectAdmit(p, 3, 0);
    EXPECT_FALSE(table.urlAdmitted(U1));

    p = runPass(table, files);
    EXPECT_EQ(p.count(AdmissionVerb::Release), 0u);
    EXPECT_TRUE(p.isHeld(1));

    // Honoured: the URL rejoins the queue in its order (class 0 is taken meanwhile).
    byFileno(files, 1)->barred = false;
    byFileno(files, 2)->barred = false;
    p = runPass(table, files);
    EXPECT_TRUE(p.isHeld(1));
    EXPECT_TRUE(p.isHeld(2));
    byFileno(files, 3)->completed = true;
    p = runPass(table, files);
    expectRelease(p, 3, AdmissionReason::Complete, 0);
    expectAdmit(p, 1, 0);
    EXPECT_TRUE(p.isAdmitted(2));
}

TEST(WsPinnedAdmission, U12_UnhonouredMarkWithoutAPendingFlagIsDropped)
{
    PinnedAdmissionTable table;
    table.setClassBounds(kBounds);
    std::vector<FileSpec> files{file(1, U1, kMiB), file(2, U2, kMiB)};

    Pass p = runPass(table, files);
    expectAdmit(p, 1, 0);
    table.markUnhonoured(U1);
    p = runPass(table, files); // honoured before this pass: no release
    EXPECT_EQ(p.count(AdmissionVerb::Release), 0u);
    EXPECT_TRUE(p.isAdmitted(1));
    byFileno(files, 1)->barred = true; // a later, not yet unhonoured, fire
    p = runPass(table, files);
    EXPECT_EQ(p.count(AdmissionVerb::Release), 0u);
    EXPECT_TRUE(p.isAdmitted(1));
    EXPECT_TRUE(p.isHeld(2));
}

TEST(WsPinnedAdmission, U12_HoldersArePrunedByFailureInvalidationAndRemoval)
{
    PinnedAdmissionTable table;
    table.setClassBounds(kBounds);
    std::vector<FileSpec> files{file(1, U1, kMiB),
                                file(2, U2, kMiB),
                                file(3, U3, kMiB),
                                file(4, U4, kMiB),
                                file(5, U5, kMiB)};
    Pass p = runPass(table, files);
    expectAdmit(p, 1, 0);

    // Failed and waiting for its retry: pruned.
    byFileno(files, 1)->failed = true;
    byFileno(files, 1)->live = false;
    p = runPass(table, files);
    expectRelease(p, 1, AdmissionReason::Fail, 0);
    expectAdmit(p, 2, 0);
    eraseFile(files, 1);

    // Failed but its retry window is over (an in-place retry): kept, admitted once.
    byFileno(files, 2)->failed = true;
    p = runPass(table, files);
    EXPECT_EQ(p.count(AdmissionVerb::Release), 0u);
    EXPECT_EQ(p.count(AdmissionVerb::Admit), 0u);
    EXPECT_TRUE(p.isAdmitted(2));

    // Its session URL is invalidated (hint cleared): pruned.
    byFileno(files, 2)->url.clear();
    p = runPass(table, files);
    expectRelease(p, 2, AdmissionReason::Invalidate, 0);
    expectAdmit(p, 3, 0);
    eraseFile(files, 2);

    // Removed without a departure record: cancel.
    eraseFile(files, 3);
    p = runPass(table, files);
    expectRelease(p, 3, AdmissionReason::Cancel, 0);
    expectAdmit(p, 4, 0);

    // Departure records last one pass: a stale one does not name a later removal.
    table.noteDeparture(4, Departure::Fail);
    p = runPass(table, files);
    EXPECT_TRUE(p.isAdmitted(4));
    eraseFile(files, 4);
    p = runPass(table, files);
    expectRelease(p, 4, AdmissionReason::Cancel, 0);
    expectAdmit(p, 5, 0);

    // ... and the early-out of a pass without pinned pools clears them too.
    table.noteDeparture(5, Departure::Fail);
    table.clearDepartures();
    eraseFile(files, 5);
    p = runPass(table, files);
    expectRelease(p, 5, AdmissionReason::Cancel, 0);
}

TEST(WsPinnedAdmission, U12_InvalidatedFilesReleaseAndLeaveAsInvalidated)
{
    PinnedAdmissionTable table;
    table.setClassBounds(kBounds);
    // File 2 waits: its URL already holds a slot in another class.
    std::vector<FileSpec> files{file(1, U1, kMiB), file(2, U1, 20 * kMiB)};
    Pass p = runPass(table, files);
    expectAdmit(p, 1, 0);
    ASSERT_NE(p.find(AdmissionVerb::Wait, 2), nullptr);

    // The URL is invalidated (every hint of it cleared) before the next pass.
    byFileno(files, 1)->url.clear();
    byFileno(files, 2)->url.clear();
    p = runPass(table, files);
    expectRelease(p, 1, AdmissionReason::Invalidate, 0);
    const AdmissionEvent* leave = p.find(AdmissionVerb::Leave, 2);
    ASSERT_NE(leave, nullptr);
    EXPECT_EQ(leave->reason, AdmissionReason::Invalidate);

    // Invalidated and removed before the next pass: the departure records name the invalidation.
    files = {file(3, U2, kMiB), file(4, U2, 20 * kMiB)};
    p = runPass(table, files);
    expectAdmit(p, 3, 0);
    ASSERT_NE(p.find(AdmissionVerb::Wait, 4), nullptr);
    EXPECT_TRUE(table.tracks(3));
    EXPECT_TRUE(table.tracks(4));
    EXPECT_FALSE(table.tracks(1));
    table.noteDeparture(3, Departure::Invalidate);
    table.noteDeparture(4, Departure::Invalidate);
    files.clear();
    p = runPass(table, files);
    expectRelease(p, 3, AdmissionReason::Invalidate, 0);
    leave = p.find(AdmissionVerb::Leave, 4);
    ASSERT_NE(leave, nullptr);
    EXPECT_EQ(leave->reason, AdmissionReason::Invalidate);
    EXPECT_FALSE(table.tracks(3));
    EXPECT_FALSE(table.tracks(4));
}

TEST(WsPinnedAdmission, U12_AWaitingFileWithoutASlotKeepsTheTableBusy)
{
    // A barred file waits with no slot in the table. Until its leave is logged the engine keeps
    // reconciling, even when no pinned pool is left (its URL was invalidated and its pool closed).
    PinnedAdmissionTable table;
    table.setClassBounds(kBounds);
    EXPECT_FALSE(table.hasSlots());
    EXPECT_FALSE(table.hasWaiting());
    std::vector<FileSpec> files{file(1, U1, kMiB)};
    byFileno(files, 1)->barred = true;
    Pass p = runPass(table, files);
    ASSERT_NE(p.find(AdmissionVerb::Wait, 1), nullptr);
    EXPECT_FALSE(table.hasSlots());
    EXPECT_TRUE(table.hasWaiting());
    EXPECT_TRUE(table.tracks(1));

    // Invalidated (hint cleared): the next pass logs its leave and the table is idle again.
    byFileno(files, 1)->url.clear();
    p = runPass(table, files);
    const AdmissionEvent* leave = p.find(AdmissionVerb::Leave, 1);
    ASSERT_NE(leave, nullptr);
    EXPECT_EQ(leave->reason, AdmissionReason::Invalidate);
    EXPECT_FALSE(table.hasWaiting());
    EXPECT_FALSE(table.tracks(1));
}

TEST(WsPinnedAdmission, U12_RekeyNeverRevokesABoundHolder)
{
    PinnedAdmissionTable table;
    table.setClassBounds(kBounds);
    std::vector<FileSpec> files{file(1, U1, 2 * kMiB), file(2, U2, 20 * kMiB)};
    byFileno(files, 1)->bound = true;
    byFileno(files, 2)->bound = true;
    Pass p = runPass(table, files);
    expectAdmit(p, 1, 0);
    expectAdmit(p, 2, 1);

    EXPECT_FALSE(table.setClassBounds(kBounds)); // identical: no rekey
    EXPECT_TRUE(table.setClassBounds({kMiB, 0})); // file 1 moves to class 1
    files.push_back(file(3, U3, 3 * kMiB));
    p = runPass(table, files);
    EXPECT_TRUE(p.isAdmitted(1));
    EXPECT_TRUE(p.isAdmitted(2));
    EXPECT_GE(p.count(AdmissionVerb::Rekey), 1u);
    const AdmissionEvent* rekey = p.find(AdmissionVerb::Rekey, 1);
    ASSERT_NE(rekey, nullptr);
    EXPECT_EQ(rekey->cls, 1);
    EXPECT_TRUE(rekey->collide);
    EXPECT_EQ(table.admittedInClass(1), 2u);
    EXPECT_TRUE(p.isHeld(3)); // no new admission while the class holds >= 1

    byFileno(files, 1)->completed = true;
    p = runPass(table, files);
    expectRelease(p, 1, AdmissionReason::Complete, 1);
    EXPECT_TRUE(p.isHeld(3));
    byFileno(files, 2)->completed = true;
    p = runPass(table, files);
    expectRelease(p, 2, AdmissionReason::Complete, 1);
    expectAdmit(p, 3, 1);
}

TEST(WsPinnedAdmission, U12_AgeGuardInvalidatesUnboundStaleUrlsOnly)
{
    PinnedAdmissionTable table;
    table.setClassBounds(kBounds);
    std::vector<FileSpec> files{file(1, U1, kMiB), file(2, U2, kMiB)};
    byFileno(files, 1)->urlAgeS = kMaxUrlAgeS;

    Pass p = runPass(table, files);
    EXPECT_EQ(p.ageInvalidations, (std::vector<std::string>{U1}));
    const AdmissionEvent* aged = p.find(AdmissionVerb::Release, 1);
    ASSERT_NE(aged, nullptr);
    EXPECT_EQ(aged->reason, AdmissionReason::Age);
    EXPECT_EQ(aged->cls, 0);
    EXPECT_EQ(aged->slot, -1);
    EXPECT_FALSE(p.isAdmitted(1));
    expectAdmit(p, 2, 0);

    // A URL with a bound file never ages out.
    PinnedAdmissionTable bound;
    bound.setClassBounds(kBounds);
    std::vector<FileSpec> boundFiles{file(3, U3, kMiB), file(4, U3, 2 * kMiB)};
    byFileno(boundFiles, 3)->bound = true;
    byFileno(boundFiles, 3)->urlAgeS = 10 * kMaxUrlAgeS;
    byFileno(boundFiles, 4)->urlAgeS = 10 * kMaxUrlAgeS;
    p = runPass(bound, boundFiles);
    EXPECT_TRUE(p.ageInvalidations.empty());
    expectAdmit(p, 3, 0);
    EXPECT_TRUE(p.isAdmitted(4));
}

TEST(WsPinnedAdmission, U12_UrlAgeIsTheNewestUseOfItsFiles)
{
    // The stale file is first in the queue, its sibling of the same URL was used 20
    // minutes ago. The URL is fresh: admitted, the sibling joins, nothing is invalidated.
    {
        PinnedAdmissionTable table;
        table.setClassBounds(kBounds);
        std::vector<FileSpec> files{file(1, U1, kMiB), file(2, U1, 2 * kMiB)};
        byFileno(files, 1)->urlAgeS = kMaxUrlAgeS;
        byFileno(files, 2)->urlAgeS = 1200;
        const Pass p = runPass(table, files);
        EXPECT_TRUE(p.ageInvalidations.empty());
        expectAdmit(p, 1, 0);
        EXPECT_TRUE(p.isAdmitted(2));
        EXPECT_NE(p.find(AdmissionVerb::Join, 2), nullptr);
    }
    // The fresh sibling first in the queue: the same outcome.
    {
        PinnedAdmissionTable table;
        table.setClassBounds(kBounds);
        std::vector<FileSpec> files{file(2, U1, 2 * kMiB), file(1, U1, kMiB)};
        byFileno(files, 1)->urlAgeS = kMaxUrlAgeS;
        byFileno(files, 2)->urlAgeS = 1200;
        const Pass p = runPass(table, files);
        EXPECT_TRUE(p.ageInvalidations.empty());
        expectAdmit(p, 2, 0);
        EXPECT_TRUE(p.isAdmitted(1));
    }
    // Both stale: the URL is invalidated once, the turn passes to another URL.
    {
        PinnedAdmissionTable table;
        table.setClassBounds(kBounds);
        std::vector<FileSpec> files{file(1, U1, kMiB), file(2, U1, 2 * kMiB), file(3, U2, kMiB)};
        byFileno(files, 1)->urlAgeS = kMaxUrlAgeS;
        byFileno(files, 2)->urlAgeS = 2 * kMaxUrlAgeS;
        const Pass p = runPass(table, files);
        EXPECT_EQ(p.ageInvalidations, (std::vector<std::string>{U1}));
        expectRelease(p, 1, AdmissionReason::Age, -1);
        EXPECT_EQ(p.find(AdmissionVerb::Release, 2), nullptr);
        expectAdmit(p, 3, 0);
    }
    // A completed file still hinting at the URL was a use of it.
    {
        PinnedAdmissionTable table;
        table.setClassBounds(kBounds);
        std::vector<FileSpec> files{file(1, U1, kMiB), file(2, U1, 2 * kMiB)};
        byFileno(files, 1)->urlAgeS = kMaxUrlAgeS;
        byFileno(files, 2)->urlAgeS = 600;
        byFileno(files, 2)->completed = true;
        const Pass p = runPass(table, files);
        EXPECT_TRUE(p.ageInvalidations.empty());
        expectAdmit(p, 1, 0);
    }
    // The same URL in two classes: one age for the URL; it takes one class at a time.
    {
        PinnedAdmissionTable table;
        table.setClassBounds(kBounds);
        std::vector<FileSpec> files{file(1, U1, kMiB), file(2, U1, 20 * kMiB)};
        byFileno(files, 1)->urlAgeS = kMaxUrlAgeS;
        byFileno(files, 2)->urlAgeS = 600;
        const Pass p = runPass(table, files);
        EXPECT_TRUE(p.ageInvalidations.empty());
        expectAdmit(p, 1, 0);
        EXPECT_TRUE(p.isHeld(2));
    }
    // A file whose hint was cleared does not take part; a wall clock stepped back (negative age)
    // is fresh.
    {
        PinnedAdmissionTable table;
        table.setClassBounds(kBounds);
        std::vector<FileSpec> files{file(1, U1, kMiB), file(2, "", kMiB), file(3, U1, kMiB)};
        byFileno(files, 1)->urlAgeS = kMaxUrlAgeS;
        byFileno(files, 2)->urlAgeS = 0;
        byFileno(files, 3)->urlAgeS = -50;
        const Pass p = runPass(table, files);
        EXPECT_TRUE(p.ageInvalidations.empty());
        expectAdmit(p, 1, 0);
        EXPECT_TRUE(p.isAdmitted(3));
    }
}

// ---------- Turn limit ----------

namespace
{
constexpr dstime kTurn = 1000; // a short turn limit for the rows (production: kPinTurnMaxDs)

Pass turnPass(PinnedAdmissionTable& table, const std::vector<FileSpec>& files, const dstime runNow)
{
    return runPass(table, files, kMaxUrlAgeS, TurnClock{runNow, kTurn});
}
} // namespace

TEST(WsPinnedAdmission, U12_TurnPassesOnlyToAWaiterOfAnotherUrl)
{
    EXPECT_EQ(kPinTurnMaxDs, 24000); // 40 min of run time
    PinnedAdmissionTable table;
    table.setClassBounds(kBounds);
    std::vector<FileSpec> files{file(1, U1, kMiB), file(2, U2, kMiB)};
    Pass p = turnPass(table, files, 0);
    expectAdmit(p, 1, 0);
    EXPECT_TRUE(p.isHeld(2));

    // T1: no credit for one decisecond less than the limit: kept.
    p = turnPass(table, files, kTurn - 1);
    EXPECT_TRUE(p.isAdmitted(1));
    EXPECT_EQ(p.count(AdmissionVerb::Release), 0u);

    // T2: at the limit, with a restored file of another URL waiting in the class: the turn
    // passes in the same pass; the yielded file waits, nothing is invalidated.
    p = turnPass(table, files, kTurn);
    expectRelease(p, 1, AdmissionReason::Turn, 0);
    EXPECT_EQ(p.find(AdmissionVerb::Release, 1)->noCreditDs, kTurn);
    expectAdmit(p, 2, 0);
    EXPECT_TRUE(p.isHeld(1));
    EXPECT_TRUE(p.ageInvalidations.empty());
    EXPECT_TRUE(table.yielded(U1));
    EXPECT_EQ(table.admittedInClass(0), 1u);
    EXPECT_NE(admissionEventLine(*p.find(AdmissionVerb::Release, 1), 1).find(" noCreditS=100"),
              std::string::npos);

    // T5: a fresh waiter of a third URL, behind the yielded file in the queue, goes first once
    // the class frees.
    files.push_back(file(3, U3, kMiB));
    byFileno(files, 2)->completed = true;
    p = turnPass(table, files, kTurn + 10);
    expectRelease(p, 2, AdmissionReason::Complete, 0);
    expectAdmit(p, 3, 0);
    EXPECT_TRUE(p.isHeld(1));

    // T12: the yielded file paused and resumed meanwhile stays behind waiters of other URLs.
    byFileno(files, 1)->userHeld = true;
    p = turnPass(table, files, kTurn + 20);
    EXPECT_TRUE(table.yielded(U1));
    byFileno(files, 1)->userHeld = false;

    // T4: no waiter of another URL left: the yielded URL is admitted again (a fresh turn).
    byFileno(files, 3)->completed = true;
    p = turnPass(table, files, kTurn + 30);
    expectAdmit(p, 1, 0);
    EXPECT_FALSE(table.yielded(U1));
}

TEST(WsPinnedAdmission, U12_TurnLimitNeedsSomebodyToPassItTo)
{
    // T3: nobody else waits: the holder keeps its turn however long it stays silent.
    {
        PinnedAdmissionTable table;
        table.setClassBounds(kBounds);
        std::vector<FileSpec> files{file(1, U1, kMiB), file(2, U2, 20 * kMiB)};
        turnPass(table, files, 0);
        const Pass p = turnPass(table, files, 10 * kTurn);
        EXPECT_TRUE(p.isAdmitted(1));
        EXPECT_EQ(p.count(AdmissionVerb::Release), 0u);
    }
    // A waiter in another class, a paused waiter, a barred waiter, a waiter with nothing to send,
    // or a same-URL sibling: none is somebody to pass the turn to.
    {
        PinnedAdmissionTable table;
        table.setClassBounds(kBounds);
        std::vector<FileSpec> files{file(1, U1, kMiB)};
        turnPass(table, files, 0);
        FileSpec paused = file(2, U2, kMiB);
        paused.userHeld = true;
        FileSpec barred = file(3, U3, kMiB);
        barred.barred = true;
        FileSpec idle = file(4, U4, kMiB);
        idle.sendable = false;
        files.push_back(paused);
        files.push_back(barred);
        files.push_back(idle);
        const Pass p = turnPass(table, files, 5 * kTurn);
        EXPECT_TRUE(p.isAdmitted(1));
        EXPECT_EQ(p.find(AdmissionVerb::Release, 1), nullptr);
    }
    // T6: credit restarts the turn.
    {
        PinnedAdmissionTable table;
        table.setClassBounds(kBounds);
        std::vector<FileSpec> files{file(1, U1, kMiB), file(2, U2, kMiB)};
        turnPass(table, files, 0);
        byFileno(files, 1)->urlCredited = true;
        turnPass(table, files, kTurn - 1);
        byFileno(files, 1)->urlCredited = false;
        Pass p = turnPass(table, files, 2 * kTurn - 2);
        EXPECT_TRUE(p.isAdmitted(1));
        p = turnPass(table, files, 2 * kTurn - 1);
        expectRelease(p, 1, AdmissionReason::Turn, 0);
    }
    // T7: the clock is run time. Wall time 2 kTurn of which a detected freeze of 1.5 kTurn: the
    // adapter passes runNow = wall - frozen, so the turn is not over yet.
    {
        PinnedAdmissionTable table;
        table.setClassBounds(kBounds);
        std::vector<FileSpec> files{file(1, U1, kMiB), file(2, U2, kMiB)};
        turnPass(table, files, 0);
        constexpr dstime frozen = 3 * kTurn / 2;
        Pass p = turnPass(table, files, 2 * kTurn - frozen);
        EXPECT_TRUE(p.isAdmitted(1));
        p = turnPass(table, files, 5 * kTurn / 2 - frozen);
        expectRelease(p, 1, AdmissionReason::Turn, 0);
    }
    // Turn limit 0: off.
    {
        PinnedAdmissionTable table;
        table.setClassBounds(kBounds);
        std::vector<FileSpec> files{file(1, U1, kMiB), file(2, U2, kMiB)};
        runPass(table, files, kMaxUrlAgeS, TurnClock{0, 0});
        const Pass p = runPass(table, files, kMaxUrlAgeS, TurnClock{100 * kTurn, 0});
        EXPECT_TRUE(p.isAdmitted(1));
    }
}

TEST(WsPinnedAdmission, U12_TurnLimitEdges)
{
    // T10: a slot with two holders (same-URL siblings) is released as a whole; both wait.
    {
        PinnedAdmissionTable table;
        table.setClassBounds(kBounds);
        std::vector<FileSpec> files{file(1, U1, kMiB), file(2, U1, 2 * kMiB), file(3, U2, kMiB)};
        Pass p = turnPass(table, files, 0);
        EXPECT_TRUE(p.isAdmitted(1));
        EXPECT_TRUE(p.isAdmitted(2));
        p = turnPass(table, files, kTurn);
        EXPECT_EQ(p.find(AdmissionVerb::Release, 1)->reason, AdmissionReason::Turn);
        EXPECT_TRUE(p.isHeld(1));
        EXPECT_TRUE(p.isHeld(2));
        expectAdmit(p, 3, 0);
    }
    // T8: the only waiter's URL is past the 24 h guard: the turn passes so that the guard can
    // move it to a class pool; nobody is admitted in that pass, and the yielded URL comes back
    // once the aged file has gone.
    {
        PinnedAdmissionTable table;
        table.setClassBounds(kBounds);
        std::vector<FileSpec> files{file(1, U1, kMiB), file(2, U2, kMiB)};
        byFileno(files, 2)->urlAgeS = kMaxUrlAgeS;
        Pass p = turnPass(table, files, 0);
        expectAdmit(p, 1, 0);
        // (no age release yet: the class was not free)
        EXPECT_TRUE(p.ageInvalidations.empty());
        p = turnPass(table, files, kTurn);
        expectRelease(p, 1, AdmissionReason::Turn, 0);
        EXPECT_EQ(p.ageInvalidations, (std::vector<std::string>{U2}));
        EXPECT_TRUE(p.isHeld(1));
        byFileno(files, 2)->url.clear(); // the invalidation cleared its hint
        p = turnPass(table, files, kTurn + 5);
        expectAdmit(p, 1, 0);
    }
    // T11: two slots in one class after a re-key (collide=1): no turn release, it would admit
    // nobody.
    {
        PinnedAdmissionTable table;
        table.setClassBounds(kBounds);
        std::vector<FileSpec> files{file(1, U1, kMiB), file(3, U3, 20 * kMiB)};
        Pass p = turnPass(table, files, 0);
        expectAdmit(p, 1, 0);
        expectAdmit(p, 3, 1);
        table.setClassBounds({0}); // one unbounded class: both slots in class 0
        files.push_back(file(2, U2, kMiB));
        p = turnPass(table, files, kTurn);
        EXPECT_EQ(table.admittedInClass(0), 2u);
        EXPECT_EQ(p.count(AdmissionVerb::Release), 0u);
        EXPECT_TRUE(p.isHeld(2));
    }
    // T9: the yielded URL's files all leave: it is forgotten.
    {
        PinnedAdmissionTable table;
        table.setClassBounds(kBounds);
        std::vector<FileSpec> files{file(1, U1, kMiB), file(2, U2, kMiB)};
        turnPass(table, files, 0);
        turnPass(table, files, kTurn);
        EXPECT_TRUE(table.yielded(U1));
        eraseFile(files, 1);
        table.noteDeparture(1, Departure::Cancel);
        turnPass(table, files, kTurn + 1);
        EXPECT_FALSE(table.yielded(U1));
    }
    // An engine restart starts the turn clocks again.
    {
        PinnedAdmissionTable table;
        table.setClassBounds(kBounds);
        std::vector<FileSpec> files{file(1, U1, kMiB), file(2, U2, kMiB)};
        turnPass(table, files, 0);
        table.restartTurnClocks(kTurn - 10);
        const Pass p = turnPass(table, files, kTurn + 5);
        EXPECT_TRUE(p.isAdmitted(1));
    }
}

TEST(WsPinnedAdmission, U12_AYieldedUrlGetsItsTurnBackFromTheUrlThatTookIt)
{
    // B (healthy but slow) yields to A; A's reader is stuck for good. When A's turn ends, B is
    // waiting for the turn A took from it: A yields back, B is admitted. Without the give-back, B,
    // being "yielded", would be nobody to pass the turn to, and A would keep the class for ever.
    PinnedAdmissionTable table;
    table.setClassBounds(kBounds);
    std::vector<FileSpec> files{file(2, U2, kMiB), file(1, U1, kMiB)};
    Pass p = turnPass(table, files, 0);
    expectAdmit(p, 2, 0);
    p = turnPass(table, files, kTurn);
    expectRelease(p, 2, AdmissionReason::Turn, 0);
    expectAdmit(p, 1, 0);
    EXPECT_TRUE(table.yielded(U2));

    // A makes no progress either; B waits for A's turn to end.
    p = turnPass(table, files, 2 * kTurn - 1);
    EXPECT_TRUE(p.isAdmitted(1));
    p = turnPass(table, files, 2 * kTurn);
    expectRelease(p, 1, AdmissionReason::Turn, 0);
    expectAdmit(p, 2, 0);
    EXPECT_FALSE(table.yielded(U2));
    EXPECT_TRUE(table.yielded(U1));
    EXPECT_EQ(table.admittedInClass(0), 1u);

    // Two URLs without progress take turns of a turn limit each (order only, nothing is lost).
    p = turnPass(table, files, 3 * kTurn);
    expectRelease(p, 2, AdmissionReason::Turn, 0);
    expectAdmit(p, 1, 0);
    // B's credit while it waits does not change that: it waits for A's turn to end.
    byFileno(files, 2)->urlCredited = true;
    p = turnPass(table, files, 3 * kTurn + 5);
    EXPECT_TRUE(p.isAdmitted(1));
    EXPECT_TRUE(p.isHeld(2));
    // The URL that took the turn completes instead: the yielded URL stays behind a waiter that
    // has not had a turn, and gets the class back when that one's turn ends.
    {
        PinnedAdmissionTable t;
        t.setClassBounds(kBounds);
        std::vector<FileSpec> fs{file(1, U1, kMiB), file(2, U2, kMiB), file(3, U3, kMiB)};
        turnPass(t, fs, 0); // U1 admitted
        turnPass(t, fs, kTurn); // U1 yields, U2 admitted
        byFileno(fs, 2)->completed = true;
        Pass q = turnPass(t, fs, kTurn + 1);
        expectAdmit(q, 3, 0); // U3 ahead of the yielded U1
        EXPECT_TRUE(t.yielded(U1));
        q = turnPass(t, fs, 2 * kTurn + 1); // U3 stuck for a turn: it gives the turn to U1
        expectRelease(q, 3, AdmissionReason::Turn, 0);
        expectAdmit(q, 1, 0);
    }
}

namespace
{
// The fileno admitted in class 0 by this pass, 0 if none.
std::uint32_t admittedIn(const Pass& p)
{
    for (const AdmissionEvent& e: p.events)
    {
        if (e.verb == AdmissionVerb::Admit && e.slot == 0)
        {
            return e.fileno;
        }
    }
    return 0;
}
} // namespace

TEST(WsPinnedAdmission, U12_TurnsGoRoundInYieldOrder)
{
    // Three URLs in one class, none makes progress. Every turn end admits the URL that has waited
    // longest: U1, U2, U3, U1, U2, U3, ... (alternating U1 and U2 for ever would starve U3).
    {
        PinnedAdmissionTable table;
        table.setClassBounds(kBounds);
        std::vector<FileSpec> files{file(1, U1, kMiB), file(2, U2, kMiB), file(3, U3, kMiB)};
        Pass p = turnPass(table, files, 0);
        EXPECT_EQ(admittedIn(p), 1u);
        const std::vector<std::uint32_t> expected{2, 3, 1, 2, 3, 1, 2, 3};
        for (std::size_t k = 0; k < expected.size(); ++k)
        {
            p = turnPass(table, files, static_cast<dstime>(k + 1) * kTurn);
            EXPECT_EQ(admittedIn(p), expected[k]) << "turn end " << k + 1;
            EXPECT_EQ(table.admittedInClass(0), 1u);
        }
    }
    // Four URLs: every URL gets a turn within four turn ends, in queue order, again and again.
    {
        PinnedAdmissionTable table;
        table.setClassBounds(kBounds);
        std::vector<FileSpec> files{file(1, U1, kMiB),
                                    file(2, U2, kMiB),
                                    file(3, U3, kMiB),
                                    file(4, U4, kMiB)};
        Pass p = turnPass(table, files, 0);
        EXPECT_EQ(admittedIn(p), 1u);
        std::map<std::uint32_t, int> turns{{1, 1}};
        for (std::uint32_t k = 1; k <= 11; ++k)
        {
            p = turnPass(table, files, static_cast<dstime>(k) * kTurn);
            EXPECT_EQ(admittedIn(p), k % 4 + 1) << "turn end " << k;
            ++turns[admittedIn(p)];
        }
        for (std::uint32_t f = 1; f <= 4; ++f)
        {
            EXPECT_EQ(turns[f], 3) << "fileno " << f;
        }
    }
    // A restored file of a fifth URL enqueued late has not had a turn: it goes first at the next
    // turn end, then the round goes on where it was.
    {
        PinnedAdmissionTable table;
        table.setClassBounds(kBounds);
        std::vector<FileSpec> files{file(1, U1, kMiB), file(2, U2, kMiB), file(3, U3, kMiB)};
        turnPass(table, files, 0); // U1
        turnPass(table, files, kTurn); // U2
        turnPass(table, files, 2 * kTurn); // U3
        files.push_back(file(5, U5, kMiB));
        Pass p = turnPass(table, files, 3 * kTurn);
        EXPECT_EQ(admittedIn(p), 5u);
        p = turnPass(table, files, 4 * kTurn);
        EXPECT_EQ(admittedIn(p), 1u);
        p = turnPass(table, files, 5 * kTurn);
        EXPECT_EQ(admittedIn(p), 2u);
    }
}

TEST(WsPinnedAdmission, U12_AYieldedUrlFollowsItsFileIntoANewClass)
{
    // U1 yields in class 0; new bounds move its file to class 1, where
    // U3 holds the turn without progress. U3's turn ends for U1 (the class comes from the files
    // each pass, not from the yield).
    PinnedAdmissionTable table;
    table.setClassBounds(kBounds);
    std::vector<FileSpec> files{file(1, U1, 2 * kMiB), file(2, U2, kMiB), file(3, U3, 20 * kMiB)};
    Pass p = turnPass(table, files, 0);
    expectAdmit(p, 1, 0);
    expectAdmit(p, 3, 1);
    p = turnPass(table, files, kTurn);
    expectRelease(p, 1, AdmissionReason::Turn, 0);
    expectAdmit(p, 2, 0);
    table.setClassBounds({3 * kMiB / 2, 0}); // U1's 2 MiB file moves to class 1, U2 stays in 0
    p = turnPass(table, files, kTurn + 5); // U3 is past its turn, U1 now waits in its class
    expectRelease(p, 3, AdmissionReason::Turn, 1);
    EXPECT_TRUE(p.isAdmitted(1));
    EXPECT_FALSE(table.yielded(U1));
    EXPECT_TRUE(table.yielded(U3));
}

TEST(WsPinnedAdmission, U12_AHolderStuckInASendGivesItsTurnAway)
{
    // U1's worker is blocked inside a send with no progress for the longest window (the
    // adapter's sendStuckYieldDue): it yields at once, long before the turn limit, with the same
    // give-back as the turn limit; nothing is invalidated.
    {
        PinnedAdmissionTable table;
        table.setClassBounds(kBounds);
        std::vector<FileSpec> files{file(1, U1, kMiB), file(2, U2, kMiB)};
        turnPass(table, files, 0);
        Pass p = turnPass(table, files, kTurn / 4);
        EXPECT_TRUE(p.isAdmitted(1)); // not stuck: the turn limit is far
        byFileno(files, 1)->urlSendStuck = true;
        p = turnPass(table, files, kTurn / 4 + 1);
        const AdmissionEvent* e = p.find(AdmissionVerb::Release, 1);
        ASSERT_NE(e, nullptr);
        EXPECT_EQ(e->reason, AdmissionReason::Turn);
        EXPECT_TRUE(e->sendStuck);
        EXPECT_NE(admissionEventLine(*e, 1).find(" sendStuck=1"), std::string::npos);
        expectAdmit(p, 2, 0);
        EXPECT_TRUE(table.yielded(U1));
        EXPECT_TRUE(p.ageInvalidations.empty());
        // While its fire is pending its URL is barred: it does not take the turn back.
        byFileno(files, 1)->barred = true;
        byFileno(files, 2)->completed = true;
        p = turnPass(table, files, kTurn / 4 + 2);
        EXPECT_TRUE(p.isHeld(1));
        // The send returned, the fire was void, progress again: it comes back in its turn.
        byFileno(files, 1)->barred = false;
        byFileno(files, 1)->urlSendStuck = false;
        p = turnPass(table, files, kTurn / 4 + 3);
        expectAdmit(p, 1, 0);
    }
    // Nobody waits, or two slots in the class: no yield, as for the turn limit.
    {
        PinnedAdmissionTable table;
        table.setClassBounds(kBounds);
        std::vector<FileSpec> files{file(1, U1, kMiB)};
        turnPass(table, files, 0);
        byFileno(files, 1)->urlSendStuck = true;
        const Pass p = turnPass(table, files, 1);
        EXPECT_TRUE(p.isAdmitted(1));
        EXPECT_EQ(p.count(AdmissionVerb::Release), 0u);
    }
    // The turn limit switched off (0): a holder stuck in a send still yields.
    {
        PinnedAdmissionTable table;
        table.setClassBounds(kBounds);
        std::vector<FileSpec> files{file(1, U1, kMiB), file(2, U2, kMiB)};
        runPass(table, files, kMaxUrlAgeS, TurnClock{0, 0});
        byFileno(files, 1)->urlSendStuck = true;
        const Pass p = runPass(table, files, kMaxUrlAgeS, TurnClock{1, 0});
        expectRelease(p, 1, AdmissionReason::Turn, 0);
        expectAdmit(p, 2, 0);
    }
    // A URL stuck in a send is not a waiter that could send: stuck holders do not hand the class
    // to each other, and a holder keeps it when every waiter is stuck too.
    {
        PinnedAdmissionTable table;
        table.setClassBounds(kBounds);
        std::vector<FileSpec> files{file(1, U1, kMiB), file(2, U2, kMiB), file(3, U3, kMiB)};
        turnPass(table, files, 0);
        for (FileSpec& f: files)
        {
            f.urlSendStuck = true;
        }
        const Pass p = turnPass(table, files, 1);
        EXPECT_TRUE(p.isAdmitted(1));
        EXPECT_EQ(p.count(AdmissionVerb::Release), 0u);
    }
}

TEST(WsPinnedAdmission, U12_AStuckUrlIsNotReAdmittedWhileStuck)
{
    // The yield came before any fire (the window at its maximum): the URL is not barred, but it
    // is still stuck in its send, so the free class does not go back to it.
    PinnedAdmissionTable table;
    table.setClassBounds(kBounds);
    std::vector<FileSpec> files{file(1, U1, kMiB), file(2, U2, kMiB)};
    turnPass(table, files, 0);
    byFileno(files, 1)->urlSendStuck = true;
    Pass p = turnPass(table, files, 1);
    expectRelease(p, 1, AdmissionReason::Turn, 0);
    expectAdmit(p, 2, 0);
    byFileno(files, 2)->completed = true;
    p = turnPass(table, files, 2);
    EXPECT_TRUE(p.isHeld(1));
    EXPECT_EQ(p.count(AdmissionVerb::Admit), 0u);
    byFileno(files, 1)->urlSendStuck = false; // the send returned
    p = turnPass(table, files, 3);
    expectAdmit(p, 1, 0);
}

TEST(WsPinnedAdmission, U12_SendStuckYieldAroundOtherRules)
{
    // Two slots in the class after a re-key: no yield (it would admit nobody).
    {
        PinnedAdmissionTable table;
        table.setClassBounds(kBounds);
        std::vector<FileSpec> files{file(1, U1, kMiB), file(3, U3, 20 * kMiB)};
        turnPass(table, files, 0);
        table.setClassBounds({0});
        files.push_back(file(2, U2, kMiB));
        byFileno(files, 1)->urlSendStuck = true;
        const Pass p = turnPass(table, files, 1);
        EXPECT_EQ(table.admittedInClass(0), 2u);
        EXPECT_EQ(p.count(AdmissionVerb::Release), 0u);
    }
    // Stuck and an unhonoured mark with its flag pending in one pass: one release, unhonoured.
    {
        PinnedAdmissionTable table;
        table.setClassBounds(kBounds);
        std::vector<FileSpec> files{file(1, U1, kMiB), file(2, U2, kMiB)};
        turnPass(table, files, 0);
        table.markUnhonoured(U1);
        byFileno(files, 1)->barred = true;
        byFileno(files, 1)->urlSendStuck = true;
        const Pass p = turnPass(table, files, 1);
        EXPECT_EQ(p.count(AdmissionVerb::Release), 1u);
        expectRelease(p, 1, AdmissionReason::Unhonoured, 0);
        EXPECT_FALSE(table.yielded(U1));
    }
    // Stuck and every holder paused: the pause release wins.
    {
        PinnedAdmissionTable table;
        table.setClassBounds(kBounds);
        std::vector<FileSpec> files{file(1, U1, kMiB), file(2, U2, kMiB)};
        turnPass(table, files, 0);
        byFileno(files, 1)->userHeld = true;
        byFileno(files, 1)->urlSendStuck = true;
        const Pass p = turnPass(table, files, 1);
        expectRelease(p, 1, AdmissionReason::Pause, 0);
        EXPECT_FALSE(p.find(AdmissionVerb::Release, 1)->sendStuck);
    }
    // Stuck and the turn limit over in the same pass: one turn release, by the turn limit.
    {
        PinnedAdmissionTable table;
        table.setClassBounds(kBounds);
        std::vector<FileSpec> files{file(1, U1, kMiB), file(2, U2, kMiB)};
        turnPass(table, files, 0);
        byFileno(files, 1)->urlSendStuck = true;
        const Pass p = turnPass(table, files, kTurn);
        const AdmissionEvent* e = p.find(AdmissionVerb::Release, 1);
        ASSERT_NE(e, nullptr);
        EXPECT_EQ(e->reason, AdmissionReason::Turn);
        EXPECT_FALSE(e->sendStuck);
        EXPECT_EQ(admissionEventLine(*e, 1).find("sendStuck"), std::string::npos);
    }
}

TEST(WsPinnedAdmission, U12_TurnLimitRowsAroundOtherRules)
{
    // A waiter whose URL holds a slot in another class is nobody to pass the turn to (the
    // cross-class rule would not admit it).
    {
        PinnedAdmissionTable table;
        table.setClassBounds(kBounds);
        std::vector<FileSpec> files{file(1, U1, kMiB), file(3, U2, 20 * kMiB), file(2, U2, kMiB)};
        Pass p = turnPass(table, files, 0);
        expectAdmit(p, 1, 0);
        expectAdmit(p, 3, 1);
        EXPECT_TRUE(p.isHeld(2));
        p = turnPass(table, files, kTurn);
        EXPECT_TRUE(p.isAdmitted(1));
        EXPECT_EQ(p.find(AdmissionVerb::Release, 1), nullptr);
    }
    // An unhonoured mark and the turn limit in the same pass: the unhonoured release wins.
    {
        PinnedAdmissionTable table;
        table.setClassBounds(kBounds);
        std::vector<FileSpec> files{file(1, U1, kMiB), file(2, U2, kMiB)};
        turnPass(table, files, 0);
        table.markUnhonoured(U1);
        byFileno(files, 1)->barred = true;
        const Pass p = turnPass(table, files, kTurn);
        expectRelease(p, 1, AdmissionReason::Unhonoured, 0);
        EXPECT_FALSE(table.yielded(U1));
        expectAdmit(p, 2, 0);
    }
    // Bounds change while U1 is yielded (both files re-keyed into class 1), then the URL that
    // took its turn completes: U1 is admitted and no longer yielded.
    {
        PinnedAdmissionTable table;
        table.setClassBounds(kBounds);
        std::vector<FileSpec> files{file(1, U1, kMiB), file(2, U2, kMiB)};
        turnPass(table, files, 0);
        turnPass(table, files, kTurn);
        EXPECT_TRUE(table.yielded(U1));
        table.setClassBounds({kMiB / 2, 0}); // U1's and U2's 1 MiB files move to class 1
        byFileno(files, 2)->completed = true;
        const Pass p = turnPass(table, files, kTurn + 1);
        EXPECT_TRUE(p.isAdmitted(1));
        EXPECT_FALSE(table.yielded(U1));
    }
    // restartTurnClocks then a credit: the turn counts from the credit.
    {
        PinnedAdmissionTable table;
        table.setClassBounds(kBounds);
        std::vector<FileSpec> files{file(1, U1, kMiB), file(2, U2, kMiB)};
        turnPass(table, files, 0);
        table.restartTurnClocks(500);
        byFileno(files, 1)->urlCredited = true;
        turnPass(table, files, 800);
        byFileno(files, 1)->urlCredited = false;
        Pass p = turnPass(table, files, 800 + kTurn - 1);
        EXPECT_TRUE(p.isAdmitted(1));
        p = turnPass(table, files, 800 + kTurn);
        expectRelease(p, 1, AdmissionReason::Turn, 0);
    }
}

// ---------- Format and bounds ----------

TEST(WsPinnedAdmission, AdmissionLineFormatAndClassBounds)
{
    AdmissionEvent admit;
    admit.verb = AdmissionVerb::Admit;
    admit.url = "abc"; // SHA-256 "ba7816bf..."
    admit.cls = 1;
    admit.slot = 1;
    admit.fileno = 7;
    admit.size = 1234;
    admit.reason = AdmissionReason::Fifo;
    admit.inClass = 1;
    EXPECT_EQ(admissionEventLine(admit, 1),
              "[WsAdmit] admit urlh=ba7816bf cls=1 slot=1 fileno=7 size=1234 reason=fifo "
              "inClass=1 variant=1");

    AdmissionEvent pause = admit;
    pause.verb = AdmissionVerb::Release;
    pause.reason = AdmissionReason::Pause;
    pause.inClass = 0;
    pause.quotaHold = true;
    EXPECT_EQ(admissionEventLine(pause, 1),
              "[WsAdmit] release urlh=ba7816bf cls=1 slot=1 fileno=7 size=1234 reason=pause "
              "inClass=0 variant=1 hold=quota");

    AdmissionEvent rekey;
    rekey.verb = AdmissionVerb::Rekey;
    rekey.reason = AdmissionReason::Bounds;
    rekey.classes = 3;
    EXPECT_EQ(admissionEventLine(rekey, 0),
              "[WsAdmit] rekey urlh=- cls=- slot=- fileno=0 size=0 reason=bounds inClass=0 "
              "variant=0 classes=3");

    PinnedAdmissionTable table;
    EXPECT_FALSE(table.haveBounds());
    EXPECT_FALSE(table.classOf(5).has_value());
    EXPECT_FALSE(table.setClassBounds({kMiB, 0}));
    EXPECT_TRUE(table.haveBounds());
    EXPECT_EQ(table.classOf(kMiB - 1), 0);
    EXPECT_EQ(table.classOf(kMiB), 1);
    EXPECT_FALSE(table.setClassBounds({kMiB, 0}));
    EXPECT_TRUE(table.setClassBounds({2 * kMiB, 0}));
}

#endif // MEGA_USE_WSUPLOAD
