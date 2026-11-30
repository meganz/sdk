/**
 * @file WsUploadReorder_test.cpp
 * @brief SDK-6860: after a queued WS upload is moved, the engine picks files in the new queue
 *        order.
 *
 * Each cell drives a REAL, never-started mega::ws::UploadEngine with synthetic PUT transfers and
 * replays what TransferList::movetransfer asks of it (reposition before the transfer that follows
 * the insertion point, or nullptr for the end), then reads the picks a pool would make through
 * UploadEngine::nextEligibleForTesting. A file a pool is sending stays in the queue until it
 * completes (engine remove()), as in production.
 *
 * (c) 2026 by MEGA Privacy Kft, Csomad, Hungary
 *
 * This file is part of the MEGA SDK - Client Access Engine.
 */

#include <gtest/gtest.h>

#ifdef MEGA_USE_WSUPLOAD

#include "WsUploadFilenoHarness.h"

#include <mega/megaapp.h>

#include <memory>
#include <string>
#include <vector>

namespace
{

using mt::wsfileno::makeUnstartedEngine;
using mt::wsfileno::SyntheticUpload;

const std::string kPrefix{"wsreorder_"};
constexpr m_off_t kSmallSize = 1024 * 1024;
// The production USC reply splits the classes at 5 MiB.
constexpr m_off_t kClassBound = 5 * 1024 * 1024;

class WsUploadReorder: public ::testing::Test
{
protected:
    // Adds a queued upload of `size` bytes, enqueued after the ones added before it.
    mega::Transfer& add(const std::string& name, const m_off_t size = kSmallSize)
    {
        mUploads.push_back(std::make_unique<SyntheticUpload>(*mClient, kPrefix + name));
        mega::Transfer& t = mUploads.back()->transfer();
        t.size = size;
        t.files.front()->size = size;
        mEngine->enqueue(t);
        return t;
    }

    // The name given to add() of the transfer a pool of sizes [min, max) picks next, or "none".
    std::string pick(const m_off_t min = 0, const m_off_t max = 0)
    {
        const mega::Transfer* const t = mEngine->nextEligibleForTesting(min, max);
        if (!t)
        {
            return "none";
        }
        const std::string path = t->localfilename.toPath(false);
        return path.substr(path.rfind(kPrefix) + kPrefix.size());
    }

    void TearDown() override
    {
        for (const auto& u: mUploads)
        {
            mEngine->remove(u->transfer());
        }
    }

    mega::MegaApp mApp;
    std::shared_ptr<mega::MegaClient> mClient{mt::makeClient(mApp)};
    std::vector<std::unique_ptr<SyntheticUpload>> mUploads;
    // Declared last, destroyed first: the engine never outlives the transfers it tracks.
    std::unique_ptr<mega::ws::UploadEngine> mEngine{makeUnstartedEngine(*mClient)};
};

} // namespace

// moveTransferToFirst while T0 is being sent: TransferList passes T0 (its head) as the transfer
// to insert before. When T0 completes, the moved file is the next one to start.
TEST_F(WsUploadReorder, MoveToFirstIsNextPick)
{
    mega::Transfer& t0 = add("t0");
    add("t1");
    add("t2");
    add("t3");
    mega::Transfer& t4 = add("t4");

    ASSERT_EQ(pick(), "t0");
    mEngine->reposition(t4, &t0);
    mEngine->remove(t0);

    EXPECT_EQ(pick(), "t4");
}

// moveTransferBefore / moveTransferUp to the place of the next queued file (iOS drag-to-reorder):
// the moved file starts first, then the rest keep their order.
TEST_F(WsUploadReorder, MoveBeforeNextQueuedKeepsNewOrder)
{
    mega::Transfer& t0 = add("t0");
    mega::Transfer& t1 = add("t1");
    add("t2");
    mega::Transfer& t3 = add("t3");
    add("t4");

    ASSERT_EQ(pick(), "t0");
    mEngine->reposition(t3, &t1);
    mEngine->remove(t0);

    EXPECT_EQ(pick(), "t3");
    EXPECT_EQ(pick(), "t1");
    EXPECT_EQ(pick(), "t2");
    EXPECT_EQ(pick(), "t4");
}

// moveTransferToLast: TransferList passes nullptr. The moved file starts after all the others.
TEST_F(WsUploadReorder, MoveToLastIsLastPick)
{
    mega::Transfer& t0 = add("t0");
    mega::Transfer& t1 = add("t1");
    add("t2");
    add("t3");
    add("t4");

    ASSERT_EQ(pick(), "t0");
    mEngine->reposition(t1, nullptr);
    mEngine->remove(t0);

    EXPECT_EQ(pick(), "t2");
    EXPECT_EQ(pick(), "t3");
    EXPECT_EQ(pick(), "t4");
    EXPECT_EQ(pick(), "t1");
}

// Two size classes share one queue: a small file moved to first is the next small pick, and the
// large class keeps its own order.
TEST_F(WsUploadReorder, MoveToFirstTwoClasses)
{
    mega::Transfer& s0 = add("s0");
    mega::Transfer& l0 = add("l0", 2 * kClassBound);
    add("s1");
    add("l1", 2 * kClassBound);
    mega::Transfer& s2 = add("s2");

    ASSERT_EQ(pick(0, kClassBound), "s0");
    ASSERT_EQ(pick(kClassBound, 0), "l0");
    mEngine->reposition(s2, &s0);
    mEngine->remove(s0);
    mEngine->remove(l0);

    EXPECT_EQ(pick(0, kClassBound), "s2");
    EXPECT_EQ(pick(kClassBound, 0), "l1");
    EXPECT_EQ(pick(0, kClassBound), "s1");
}

// A paused file moved to first does not hold the queue: the next unpaused file starts.
TEST_F(WsUploadReorder, PausedMovedFileDoesNotBlock)
{
    mega::Transfer& t0 = add("t0");
    add("t1");
    add("t2");
    mega::Transfer& t3 = add("t3");

    ASSERT_EQ(pick(), "t0");
    mEngine->pause(t3);
    mEngine->reposition(t3, &t0);
    mEngine->remove(t0);

    EXPECT_EQ(pick(), "t1");
}

// Pause a queued file, move it to first, and resume it after another file has started: the
// resumed file is the next pick. The pick made while it was paused moved the scan position past
// it.
TEST_F(WsUploadReorder, ResumedMovedFileIsNextPick)
{
    mega::Transfer& t0 = add("t0");
    add("t1");
    add("t2");
    mega::Transfer& t3 = add("t3");

    ASSERT_EQ(pick(), "t0");
    mEngine->pause(t3);
    mEngine->reposition(t3, &t0);
    mEngine->remove(t0);
    ASSERT_EQ(pick(), "t1");
    mEngine->unpause(t3);

    EXPECT_EQ(pick(), "t3");
}

// Resuming a file that was never moved keeps the scan position: t1, queued behind the failed t0,
// still starts before t0's retry.
TEST_F(WsUploadReorder, ResumedUnmovedFileKeepsRetryOrder)
{
    mega::Transfer& t0 = add("t0");
    mega::Transfer& t1 = add("t1");
    mega::Transfer& t2 = add("t2");

    mEngine->pause(t2);
    ASSERT_EQ(pick(), "t0");
    mEngine->remove(t0);
    mEngine->enqueue(t0);
    mEngine->reposition(t0, &t1, false);
    mEngine->unpause(t2);

    EXPECT_EQ(pick(), "t1");
}

// The failure requeue (MegaClient::wsReenqueueTransferAfterFailure) re-enqueues the file and
// repositions it before the next WS transfer: it keeps its place in the queue order, not the end
// where enqueue() appends it. The scan has wrapped to the head, so the picks follow the queue
// order.
TEST_F(WsUploadReorder, RequeuedFileKeepsQueuePlace)
{
    add("t0");
    mega::Transfer& t1 = add("t1");
    mega::Transfer& t2 = add("t2");

    ASSERT_EQ(pick(), "t0");
    ASSERT_EQ(pick(), "t1");
    ASSERT_EQ(pick(), "t2");
    mEngine->remove(t1);
    mEngine->enqueue(t1);
    mEngine->reposition(t1, &t2, false);

    EXPECT_EQ(pick(), "t0");
    EXPECT_EQ(pick(), "t1");
    EXPECT_EQ(pick(), "t2");
}

// The failure requeue keeps the scan position: the files queued behind the failed file start
// before its retry, as before SDK-6860. The re-enqueued WsUploadFile has no failure time, so only
// the scan position defers the retry.
TEST_F(WsUploadReorder, RequeuedFileRetriesAfterQueuedFiles)
{
    mega::Transfer& t0 = add("t0");
    mega::Transfer& t1 = add("t1");
    add("t2");

    ASSERT_EQ(pick(), "t0");
    mEngine->remove(t0);
    mEngine->enqueue(t0);
    mEngine->reposition(t0, &t1, false);

    EXPECT_EQ(pick(), "t1");
    EXPECT_EQ(pick(), "t2");
    EXPECT_EQ(pick(), "t0");
}

#else

TEST(WsUploadReorder, DisabledWithoutWsUpload)
{
    GTEST_SKIP() << "MEGA_USE_WSUPLOAD is disabled";
}

#endif
