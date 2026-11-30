/**
 * @file SdkTestTransferReorder_test.cpp
 * @brief SDK-6860: moving a queued upload changes which file starts next.
 *
 * Each cell queues a few uploads under an upload-speed cap, so that the queue stays long, moves
 * one of the files that have not started yet with the public move API, and checks the order in
 * which the files that were still queued at the move start (the transfer turns ACTIVE or reports
 * bytes). It also logs the time from the move to the moved file's start.
 *
 * WS uploads send one file per size class at a time: the moved file must be the next to start in
 * its class, after the file being sent at the move (no preemption). Legacy HTTP uploads run many
 * files at once, so in a WS-off build every file may already be running at the move: the cell
 * then logs the timing reference and skips the order check.
 *
 * Every uploaded file is also checked for integrity: strict meta-MAC against the local file, and a
 * non-zero AES key and CTR IV, unique across the cell's files.
 */

#include "integrity/headers/MetaMacCheck.h"
#include "integrity/headers/UploadIntegrityOracle.h"
#include "sdk_test_utils.h"
#include "SdkTest_test.h"
#include "wsupload/headers/ScopedUploadSpeedLimit.h"

#if defined(MEGA_USE_WSUPLOAD) && !defined(NDEBUG)
#include "wsupload/headers/WsUploadTestHelpers.h"
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <vector>

namespace
{

using Clock = std::chrono::steady_clock;

constexpr int kCapBytesPerSecond = 100 * 1024;
constexpr size_t kSmallFileSize = 1536 * 1024;
// Just above the 5 MiB bound of the production USC reply: a second WS size class.
constexpr size_t kLargeFileSize = 5632 * 1024;

std::string randomContent(const size_t size)
{
    std::mt19937_64 gen{std::random_device{}()};
    std::uniform_int_distribution<int> byte(0, 255);
    std::string content(size, '\0');
    for (auto& c: content)
    {
        c = static_cast<char>(byte(gen));
    }
    return content;
}

// Records, per upload tag, when the transfer started (first ACTIVE state or first bytes) and how
// it finished.
class StartRecorder: public ::mega::MegaTransferListener
{
public:
    void onTransferUpdate(::mega::MegaApi*, ::mega::MegaTransfer* t) override
    {
        if (t && t->getType() == ::mega::MegaTransfer::TYPE_UPLOAD &&
            (t->getState() == ::mega::MegaTransfer::STATE_ACTIVE || t->getTransferredBytes() > 0))
        {
            noteStart(t->getTag());
        }
    }

    void onTransferFinish(::mega::MegaApi*, ::mega::MegaTransfer* t, ::mega::MegaError* e) override
    {
        if (!t || t->getType() != ::mega::MegaTransfer::TYPE_UPLOAD)
        {
            return;
        }
        noteStart(t->getTag());
        std::lock_guard<std::mutex> g(mMutex);
        mResults[t->getTag()] = e ? e->getErrorCode() : ::mega::API_EINTERNAL;
        mNodes[t->getTag()] = t->getNodeHandle();
    }

    std::set<int> started() const
    {
        std::lock_guard<std::mutex> g(mMutex);
        return {mOrder.begin(), mOrder.end()};
    }

    std::vector<int> order() const
    {
        std::lock_guard<std::mutex> g(mMutex);
        return mOrder;
    }

    std::optional<Clock::time_point> startedAt(const int tag) const
    {
        std::lock_guard<std::mutex> g(mMutex);
        const auto it = mStartedAt.find(tag);
        return it == mStartedAt.end() ? std::nullopt : std::make_optional(it->second);
    }

    std::map<int, int> results() const
    {
        std::lock_guard<std::mutex> g(mMutex);
        return mResults;
    }

    ::mega::MegaHandle nodeOf(const int tag) const
    {
        std::lock_guard<std::mutex> g(mMutex);
        const auto it = mNodes.find(tag);
        return it == mNodes.end() ? ::mega::INVALID_HANDLE : it->second;
    }

private:
    void noteStart(const int tag)
    {
        std::lock_guard<std::mutex> g(mMutex);
        if (mStartedAt.emplace(tag, Clock::now()).second)
        {
            mOrder.push_back(tag);
        }
    }

    mutable std::mutex mMutex;
    std::vector<int> mOrder;
    std::map<int, Clock::time_point> mStartedAt;
    std::map<int, int> mResults;
    std::map<int, ::mega::MegaHandle> mNodes;
};

} // namespace

class SdkTestTransferReorder: public SdkTest
{
protected:
    // Moves upload `moved` (an index into the queued files) with the public API, given every
    // queued file's tag; returns the API result.
    using Move = std::function<int(::mega::MegaApi&, const std::vector<int>& tags, int moved)>;
    // Called once the files `runningAtMove` run, given every queued file's tag; returns when the
    // move must be made (false: the moment never came).
    using MoveMoment = std::function<bool(const std::vector<int>& tags)>;
    // Called once every file is queued, before the wait for the files `runningAtMove`.
    using Prepare = std::function<void(::mega::MegaApi&, const std::vector<int>& tags)>;
    // Installs the read hold before queueing. The guard releases it after the move snapshots or
    // on an early exit, before cancelling the uploads.
    using HoldReads = std::function<::mega::ScopedDestructor()>;

    // Queues one upload per entry of `sizes`, in order, waits until the files `runningAtMove`
    // are running (all of them at once), moves file `moved` and checks that the files still
    // queued at the move start in the order given by `expectedAfterMove` (indices into the queued
    // files), which must all be queued at the move. Only the files listed there are checked, so
    // a cell with two size classes lists the files of the moved file's class.
    void runCell(const std::string& cell,
                 const std::vector<size_t>& sizes,
                 const int moved,
                 const Move& move,
                 const std::vector<int>& expectedAfterMove,
                 const std::vector<int>& runningAtMove = {0},
                 const MoveMoment& moveMoment = {},
                 const Prepare& prepare = {},
                 const HoldReads& holdReads = {})
    {
        ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
        ::mega::MegaApi& api = *megaApi[0];
        std::unique_ptr<::mega::MegaNode> root{api.getRootNode()};
        ASSERT_TRUE(root);

        std::vector<std::string> names;
        std::vector<sdk_test::LocalTempFile> files;
        for (size_t i = 0; i < sizes.size(); ++i)
        {
            names.push_back("sdk6860_" + cell + "_" + std::to_string(i) + ".bin");
            files.emplace_back(names.back(), randomContent(sizes[i]));
        }

        StartRecorder recorder;
        api.addTransferListener(&recorder);
        // Unregisters the stack listener on every exit, ASSERT failures included.
        const std::unique_ptr<StartRecorder, std::function<void(StartRecorder*)>> listenerGuard{
            &recorder,
            [&api](StartRecorder* r)
            {
                api.removeTransferListener(r);
            }};
        ::mega::test::wsupload::ScopedUploadSpeedLimit cap{api, kCapBytesPerSecond};

        // Declared after the speed cap and the local files, so on an early exit the uploads are
        // cancelled before the cap is lifted and the files are deleted.
        const auto cancelUploads = ::mega::makeScopedDestructor(
            [this]()
            {
                (void)synchronousCancelTransfers(0, ::mega::MegaTransfer::TYPE_UPLOAD);
            });
        std::optional<::mega::ScopedDestructor> readHold;
        if (holdReads)
        {
            readHold.emplace(holdReads());
        }
        for (const auto& name: names)
        {
            ::mega::MegaUploadOptions options;
            api.startUpload(name, root.get(), nullptr, &options, nullptr);
        }

        // Every queued file's tag, by name.
        std::vector<int> tags(names.size(), 0);
        ASSERT_TRUE(WaitFor(
            [&]()
            {
                std::unique_ptr<::mega::MegaTransferList> list{
                    api.getTransfers(::mega::MegaTransfer::TYPE_UPLOAD)};
                for (int i = 0; list && i < list->size(); ++i)
                {
                    const auto* t = list->get(i);
                    const auto it =
                        std::find(names.begin(), names.end(), std::string{t->getFileName()});
                    if (it != names.end())
                    {
                        tags[static_cast<size_t>(it - names.begin())] = t->getTag();
                    }
                }
                return std::count(tags.begin(), tags.end(), 0) == 0;
            },
            60000))
            << cell << ": not every upload was queued";

        if (prepare)
        {
            ASSERT_NO_FATAL_FAILURE(prepare(api, tags));
        }

        ASSERT_TRUE(WaitFor(
            [&]()
            {
                const auto started = recorder.started();
                return std::all_of(runningAtMove.begin(),
                                   runningAtMove.end(),
                                   [&](const int index)
                                   {
                                       return started.count(tags[static_cast<size_t>(index)]) > 0;
                                   });
            },
            120000))
            << cell << ": the files that must run at the move did not start";

        if (moveMoment)
        {
            ASSERT_TRUE(moveMoment(tags)) << cell << ": the moment to move never came";
        }

        const auto queuedBefore = notStarted(recorder, tags);
        const int movedTag = tags[static_cast<size_t>(moved)];
        const int moveResult = move(api, tags, moved);
        ASSERT_EQ(moveResult, ::mega::API_OK) << cell << ": the move request failed";
        const auto moveAt = Clock::now();
        const auto queuedAfter = notStarted(recorder, tags);
        const auto finishedAfter = recorder.results();
        readHold.reset();

        const auto indexOf = [&tags](const int tag)
        {
            return static_cast<int>(std::find(tags.begin(), tags.end(), tag) - tags.begin());
        };
        std::string queuedText;
        for (const int tag: queuedBefore)
        {
            queuedText += " " + std::to_string(indexOf(tag));
        }
        LOG_info << "[SDK6860] " << cell << " queued at the move:" << queuedText;

        // Validity: every file of `expectedAfterMove` (the moved one among them) was still queued,
        // nothing started while the move was processed, and no file of `runningAtMove` had
        // finished when the move completed.
        const bool running =
            std::none_of(runningAtMove.begin(),
                         runningAtMove.end(),
                         [&](const int index)
                         {
                             return finishedAfter.count(tags[static_cast<size_t>(index)]) > 0;
                         });
        const bool allQueued =
            std::all_of(expectedAfterMove.begin(),
                        expectedAfterMove.end(),
                        [&](const int index)
                        {
                            return queuedBefore.count(tags[static_cast<size_t>(index)]) > 0;
                        });
        const bool valid = queuedBefore.count(movedTag) && allQueued && queuedBefore.size() >= 2 &&
                           queuedBefore == queuedAfter && running;

        ASSERT_TRUE(WaitFor(
            [&]()
            {
                return recorder.results().size() == tags.size();
            },
            600000))
            << cell << ": not every upload finished";

        for (const auto& [tag, error]: recorder.results())
        {
            EXPECT_EQ(error, ::mega::API_OK) << cell << ": upload " << indexOf(tag) << " failed";
        }
        ASSERT_NO_FATAL_FAILURE(expectIntegrity(api, cell, names, tags, recorder));

        if (const auto at = recorder.startedAt(movedTag))
        {
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(*at - moveAt);
            LOG_info << "[SDK6860] " << cell << " moved file " << moved << " started at move+"
                     << ms.count() << " ms";
        }

        std::vector<int> startedAfterMove;
        for (const int tag: recorder.order())
        {
            if (queuedBefore.count(tag))
            {
                startedAfterMove.push_back(indexOf(tag));
            }
        }
        std::string orderText;
        for (const int index: startedAfterMove)
        {
            orderText += " " + std::to_string(index);
        }
        LOG_info << "[SDK6860] " << cell << " start order after the move:" << orderText;

        if (!valid)
        {
#ifdef MEGA_USE_WSUPLOAD
            FAIL() << "[SDK6860] INVALID " << cell << ": the moved file and at least one other "
                   << "must still be queued, and the files that run at the move still running "
                   << "(queued:" << queuedText << ", running=" << running << ")";
#else
            GTEST_SKIP() << "[SDK6860] legacy arm: files already running at the move ("
                         << "queued:" << queuedText << "), timing reference only";
#endif
        }

        std::vector<int> actual;
        for (const int index: startedAfterMove)
        {
            if (std::find(expectedAfterMove.begin(), expectedAfterMove.end(), index) !=
                expectedAfterMove.end())
            {
                actual.push_back(index);
            }
        }
        EXPECT_EQ(actual, expectedAfterMove)
            << cell << ": files queued at the move did not start in the "
            << "order the move asked for";
    }

private:
    // Strict meta-MAC of every uploaded file against its local source, and a non-zero AES key
    // and CTR IV that no other file of the cell shares.
    static void expectIntegrity(::mega::MegaApi& api,
                                const std::string& cell,
                                const std::vector<std::string>& names,
                                const std::vector<int>& tags,
                                const StartRecorder& recorder)
    {
        using ::mega::test::integrity::allZero;
        using ::mega::test::integrity::splitNodeKey;
        using ::mega::test::integrity::strictMetaMacMatches;
        std::set<std::string> keys;
        std::set<std::string> ivs;
        for (size_t i = 0; i < tags.size(); ++i)
        {
            std::unique_ptr<::mega::MegaNode> node{api.getNodeByHandle(recorder.nodeOf(tags[i]))};
            ASSERT_TRUE(node) << cell << ": no node for upload " << i;
            EXPECT_TRUE(strictMetaMacMatches(node.get(), names[i])) << cell << ": upload " << i;
            const auto parts = splitNodeKey(node->getNodeKey());
            ASSERT_TRUE(parts.valid) << cell << ": upload " << i << " has no file key";
            EXPECT_FALSE(allZero(parts.aesKey)) << cell << ": upload " << i << " has a zero key";
            EXPECT_FALSE(allZero(parts.ctrIv)) << cell << ": upload " << i << " has a zero IV";
            EXPECT_TRUE(keys.insert(parts.aesKey).second)
                << cell << ": upload " << i << " shares its key";
            EXPECT_TRUE(ivs.insert(parts.ctrIv).second)
                << cell << ": upload " << i << " shares its IV";
        }
        LOG_info << "[SDK6860] " << cell << " integrity checked for " << tags.size() << " files";
    }

    static std::set<int> notStarted(const StartRecorder& recorder, const std::vector<int>& tags)
    {
        const auto started = recorder.started();
        std::set<int> out;
        for (const int tag: tags)
        {
            if (!started.count(tag))
            {
                out.insert(tag);
            }
        }
        return out;
    }
};

namespace
{

int waitMove(::mega::MegaApi& api, const std::function<void(::RequestTracker&)>& call)
{
    ::RequestTracker rt(&api);
    call(rt);
    return rt.waitForResult(60);
}

} // namespace

// Queue 0 1 2 3, move 3 to first while 0 uploads: 3 starts next, then 1 and 2.
TEST_F(SdkTestTransferReorder, MoveToFirst)
{
    runCell("MoveToFirst",
            std::vector<size_t>(4, kSmallFileSize),
            3,
            [](::mega::MegaApi& api, const std::vector<int>& tags, const int moved)
            {
                return waitMove(api,
                                [&](::RequestTracker& rt)
                                {
                                    api.moveTransferToFirstByTag(tags[static_cast<size_t>(moved)],
                                                                 &rt);
                                });
            },
            {3, 1, 2});
}

// Queue 0 1 2 3, move 1 to last: 2 and 3 start before 1.
TEST_F(SdkTestTransferReorder, MoveToLast)
{
    runCell("MoveToLast",
            std::vector<size_t>(4, kSmallFileSize),
            1,
            [](::mega::MegaApi& api, const std::vector<int>& tags, const int moved)
            {
                return waitMove(api,
                                [&](::RequestTracker& rt)
                                {
                                    api.moveTransferToLastByTag(tags[static_cast<size_t>(moved)],
                                                                &rt);
                                });
            },
            {2, 3, 1});
}

// Queue 0 1 2 3, move 3 before 1 (iOS drag-to-reorder): 3 starts next, then 1 and 2.
TEST_F(SdkTestTransferReorder, MoveBefore)
{
    runCell("MoveBefore",
            std::vector<size_t>(4, kSmallFileSize),
            3,
            [](::mega::MegaApi& api, const std::vector<int>& tags, const int moved)
            {
                return waitMove(
                    api,
                    [&](::RequestTracker& rt)
                    {
                        api.moveTransferBeforeByTag(tags[static_cast<size_t>(moved)], tags[1], &rt);
                    });
            },
            {3, 1, 2});
}

// Queue 0 1 2 3, move 2 up: 2 starts before 1.
TEST_F(SdkTestTransferReorder, MoveUp)
{
    runCell("MoveUp",
            std::vector<size_t>(4, kSmallFileSize),
            2,
            [](::mega::MegaApi& api, const std::vector<int>& tags, const int moved)
            {
                return waitMove(api,
                                [&](::RequestTracker& rt)
                                {
                                    api.moveTransferUpByTag(tags[static_cast<size_t>(moved)], &rt);
                                });
            },
            {2, 1, 3});
}

// Queue 0 1 2 3, move 2 down to the last place: 3 starts before 2.
TEST_F(SdkTestTransferReorder, MoveDownToLast)
{
    runCell("MoveDownToLast",
            std::vector<size_t>(4, kSmallFileSize),
            2,
            [](::mega::MegaApi& api, const std::vector<int>& tags, const int moved)
            {
                return waitMove(api,
                                [&](::RequestTracker& rt)
                                {
                                    api.moveTransferDownByTag(tags[static_cast<size_t>(moved)],
                                                              &rt);
                                });
            },
            {1, 3, 2});
}

// Queue 0 1 2 3, move 1 (the next file, already prepared by the pool's lookahead) down: 2 starts
// before 1.
TEST_F(SdkTestTransferReorder, MoveDownNext)
{
    runCell("MoveDownNext",
            std::vector<size_t>(4, kSmallFileSize),
            1,
            [](::mega::MegaApi& api, const std::vector<int>& tags, const int moved)
            {
                return waitMove(api,
                                [&](::RequestTracker& rt)
                                {
                                    api.moveTransferDownByTag(tags[static_cast<size_t>(moved)],
                                                              &rt);
                                });
            },
            {2, 1, 3});
}

// Queue s0 L0 s1 L1 s2 (two WS size classes), move s2 to first while s0 and L0 upload (both run
// at the move, so there are two class pools): s2 is the next small file to start, before s1.
TEST_F(SdkTestTransferReorder, TwoClassMoveToFirst)
{
    runCell("TwoClassMoveToFirst",
            {kSmallFileSize, kLargeFileSize, kSmallFileSize, kLargeFileSize, kSmallFileSize},
            4,
            [](::mega::MegaApi& api, const std::vector<int>& tags, const int moved)
            {
                return waitMove(api,
                                [&](::RequestTracker& rt)
                                {
                                    api.moveTransferToFirstByTag(tags[static_cast<size_t>(moved)],
                                                                 &rt);
                                });
            },
            {4, 2},
            {0, 1});
}

#if defined(MEGA_USE_WSUPLOAD) && !defined(NDEBUG) // NDEBUG: MEGASDK_DEBUG_TEST_HOOKS_ENABLED
// Queue 0 1 2 3, pause 3 and move it to first, then resume it once 1 runs: 3 starts before 2.
// The read hold keeps 0 at its first read until 3 is paused and moved, and 1 at its first read
// until 3 is resumed, so the pick of 1 skips the paused 3 and the resume comes after that pick.
TEST_F(SdkTestTransferReorder, ResumeMovedToFirst)
{
    struct ReadHold
    {
        std::mutex mutex;
        std::condition_variable changed;
        std::set<std::uint32_t> readers;
        std::uint32_t releasedFileno = 0;
        bool releasedAll = false;

        bool waitForRead(const std::uint32_t fileno)
        {
            std::unique_lock<std::mutex> lock(mutex);
            return changed.wait_for(lock,
                                    std::chrono::seconds(120),
                                    [&]()
                                    {
                                        return readers.count(fileno) != 0;
                                    });
        }
    };

    const auto hold = std::make_shared<ReadHold>();
    std::uint32_t secondFileno = 0;
    runCell(
        "ResumeMovedToFirst",
        std::vector<size_t>(4, kSmallFileSize),
        3,
        [](::mega::MegaApi& api, const std::vector<int>& tags, const int moved)
        {
            return waitMove(
                api,
                [&](::RequestTracker& rt)
                {
                    api.pauseTransferByTag(tags[static_cast<size_t>(moved)], false, &rt);
                });
        },
        {3, 2},
        {1},
        [&](const std::vector<int>&)
        {
            return hold->waitForRead(secondFileno);
        },
        [&](::mega::MegaApi& api, const std::vector<int>& tags)
        {
            std::vector<::mega::test::wsupload::WsUploadTransferSnapshot> snapshots;
            ASSERT_TRUE(::mega::test::wsupload::fetchWsUploadTransferSnapshots(api, snapshots));
            std::uint32_t firstFileno = 0;
            for (const auto& snapshot: snapshots)
            {
                if (snapshot.tag == tags[0])
                {
                    firstFileno = snapshot.wsFileno;
                }
                if (snapshot.tag == tags[1])
                {
                    secondFileno = snapshot.wsFileno;
                }
            }
            ASSERT_NE(firstFileno, 0u);
            ASSERT_NE(secondFileno, 0u);
            ASSERT_TRUE(hold->waitForRead(firstFileno)) << "File 0 did not reach its first read";

            ASSERT_EQ(waitMove(api,
                               [&](::RequestTracker& rt)
                               {
                                   api.pauseTransferByTag(tags[3], true, &rt);
                               }),
                      ::mega::API_OK);
            ASSERT_EQ(waitMove(api,
                               [&](::RequestTracker& rt)
                               {
                                   api.moveTransferToFirstByTag(tags[3], &rt);
                               }),
                      ::mega::API_OK);

            {
                std::lock_guard<std::mutex> lock(hold->mutex);
                // A WS size class sends one file at a time, so 1 cannot be picked while 0 is
                // held. If it was, the move came after that pick and the cell could pass without
                // the fix.
                ASSERT_FALSE(hold->readers.count(secondFileno))
                    << "File 1 started before 3 was paused and moved";
                hold->releasedFileno = firstFileno;
            }
            hold->changed.notify_all();
        },
        [hold]()
        {
            std::lock_guard<std::mutex> lock(::mega::globalMegaTestHooks.mMutex);
            ::mega::globalMegaTestHooks.onWsUploadBlockingReadForTesting =
                [hold](const std::uint32_t fileno)
            {
                std::unique_lock<std::mutex> readLock(hold->mutex);
                hold->readers.insert(fileno);
                hold->changed.notify_all();
                hold->changed.wait(readLock,
                                   [&]()
                                   {
                                       return hold->releasedAll || hold->releasedFileno == fileno;
                                   });
            };
            return ::mega::makeScopedDestructor(
                [hold]()
                {
                    {
                        std::lock_guard<std::mutex> readLock(hold->mutex);
                        hold->releasedAll = true;
                    }
                    hold->changed.notify_all();
                    std::lock_guard<std::mutex> hookLock(::mega::globalMegaTestHooks.mMutex);
                    ::mega::globalMegaTestHooks.onWsUploadBlockingReadForTesting = nullptr;
                });
        });
}

// Queue 0 1 2 3, move 3 to first right after 0 has sent its bytes: 0 has left the WS queue but is
// still the head of the transfer list (here its post-upload verify reports a transient error until
// the move has returned; pending file attributes hold it the same way). 3 starts before 2.
TEST_F(SdkTestTransferReorder, MoveToFirstBehindCompleting)
{
    struct State
    {
        std::atomic<int> tag{-1};
        std::promise<void> held;
        std::atomic<int> calls{0};
        std::atomic<bool> holding{true};
    };

    const auto state = std::make_shared<State>();
    auto held = state->held.get_future();
    {
        std::lock_guard<std::mutex> g{::mega::globalMegaTestHooks.mMutex};
        ::mega::globalMegaTestHooks.onWsUploadVerifyHold = [state](const int tag)
        {
            if (tag != state->tag.load())
            {
                return false;
            }
            // The second call comes from a verify retry: the hold has outlasted one retry, so the
            // cell checks that it lasts until the move has returned, not only for the first one.
            if (++state->calls == 2)
            {
                state->held.set_value();
            }
            return state->holding.load();
        };
    }
    const std::unique_ptr<void, std::function<void(void*)>> hookGuard{
        state.get(),
        [](void*)
        {
            std::lock_guard<std::mutex> g{::mega::globalMegaTestHooks.mMutex};
            ::mega::globalMegaTestHooks.onWsUploadVerifyHold = nullptr;
        }};

    runCell(
        "MoveToFirstBehindCompleting",
        std::vector<size_t>(4, kSmallFileSize),
        3,
        [&state](::mega::MegaApi& api, const std::vector<int>& tags, const int moved)
        {
            const int result =
                waitMove(api,
                         [&](::RequestTracker& rt)
                         {
                             api.moveTransferToFirstByTag(tags[static_cast<size_t>(moved)], &rt);
                         });
            state->holding = false; // its next verify retry (1.1 s) completes it
            return result;
        },
        {3, 2},
        {0},
        [&state, &held](const std::vector<int>& tags)
        {
            state->tag = tags[0];
            return held.wait_for(std::chrono::seconds(120)) == std::future_status::ready;
        });
}
#endif
