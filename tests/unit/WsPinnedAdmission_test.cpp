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
 *           cross-class rule, re-keying, the 24 h age guard.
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
using ::mega::m_time_t;
using ::mega::ws::AdmissionEvent;
using ::mega::ws::admissionEventLine;
using ::mega::ws::AdmissionFileView;
using ::mega::ws::AdmissionReason;
using ::mega::ws::AdmissionVerb;
using ::mega::ws::Departure;
using ::mega::ws::PinnedAdmissionTable;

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
             const m_time_t maxUrlAgeS = kMaxUrlAgeS)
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
        views.push_back(v);
    }
    Pass pass;
    std::vector<std::pair<std::uint32_t, bool>> holds;
    table
        .reconcile(views, maxUrlAgeS, holds, pass.events, pass.ageInvalidations, pass.admittedUrls);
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
