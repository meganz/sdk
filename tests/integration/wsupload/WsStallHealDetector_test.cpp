/**
 * @file WsStallHealDetector_test.cpp
 * @brief WsStallHealDetector: the ramp-aware HEALED_EARLY rule of the stall cells (healOpens,
 *        WsRestoreCellsB.h) on tables of connection opens (SDK-6775).
 *
 * No account and no network: the rule is a pure function of the opens of one URL.
 */

#include "wsupload/headers/WsRestoreCellsB.h"

#include <gtest/gtest.h>

#if defined(MEGA_USE_WSUPLOAD) && !defined(NDEBUG)

#include <array>
#include <chrono>
#include <cstddef>
#include <vector>

namespace
{

using ::mega::test::wsupload::restore::cellsb::ConnOpen;
using ::mega::test::wsupload::restore::cellsb::E1Sample;
using ::mega::test::wsupload::restore::cellsb::healOpens;
using ::mega::test::wsupload::restore::cellsb::stampLower;
using ::mega::test::wsupload::restore::cellsb::stampUpper;
using Clock = std::chrono::steady_clock;
using Ms = std::chrono::milliseconds;

// Distinct connection identities (never dereferenced): elements of one array, so their addresses
// differ whatever the linker folds.
const std::array<char, 3> kConns{};
const void* const kConnA = &kConns[0];
const void* const kConnB = &kConns[1];
const void* const kConnC = &kConns[2];

class OpenTable
{
public:
    explicit OpenTable(const Clock::time_point t0):
        mT0(t0)
    {}

    OpenTable& open(const void* conn, const long long atMs)
    {
        ConnOpen o;
        o.t = mT0 + Ms(atMs);
        o.conn = conn;
        o.urlh = "0000abcd";
        mOpens.push_back(o);
        return *this;
    }

    const std::vector<ConnOpen>& opens() const
    {
        return mOpens;
    }

private:
    Clock::time_point mT0;
    std::vector<ConnOpen> mOpens;
};

class WsStallHealDetector: public ::testing::Test
{
protected:
    // Release at 0, engagement at 1 s, detection bound at 20 s.
    const Clock::time_point mT0 = Clock::now();
    const Clock::time_point mReleased = mT0;
    const Clock::time_point mEngaged = mT0 + Ms(1000);
    const Clock::time_point mUntil = mT0 + Ms(20000);
};

} // namespace

// C = 2: the second ramp connection opens after the first engaged (a slow handshake): no heal.
TEST_F(WsStallHealDetector, RampOfTwoAfterEngagementIsNoHeal)
{
    OpenTable t(mT0);
    t.open(kConnA, 500).open(kConnB, 3000);
    EXPECT_TRUE(healOpens(t.opens(), mReleased, mEngaged, mUntil, 2).empty());
    // Both ramp opens after the engagement (the cold-start cap of 1 staggers them): no heal.
    OpenTable late(mT0);
    late.open(kConnA, 1500).open(kConnB, 6000);
    EXPECT_TRUE(healOpens(late.opens(), mReleased, mEngaged, mUntil, 2).empty());
}

// A reopen of an identity already opened since the release: a heal.
TEST_F(WsStallHealDetector, ReopenOfSeenIdentityIsHeal)
{
    OpenTable t(mT0);
    t.open(kConnA, 200).open(kConnB, 400).open(kConnA, 5000);
    const auto heals = healOpens(t.opens(), mReleased, mEngaged, mUntil, 2);
    ASSERT_EQ(heals.size(), 1u);
    EXPECT_EQ(heals.front().conn, kConnA);
    EXPECT_EQ(heals.front().t, mT0 + Ms(5000));
    // The same reopen with C = 8 (the ramp not complete): still a heal.
    EXPECT_EQ(healOpens(t.opens(), mReleased, mEngaged, mUntil, 8).size(), 1u);
}

// A third distinct identity with C = 2: a heal (beyond the ramp).
TEST_F(WsStallHealDetector, ThirdIdentityWithTwoConnectionsIsHeal)
{
    OpenTable t(mT0);
    t.open(kConnA, 200).open(kConnB, 2000).open(kConnC, 4000);
    const auto heals = healOpens(t.opens(), mReleased, mEngaged, mUntil, 2);
    ASSERT_EQ(heals.size(), 1u);
    EXPECT_EQ(heals.front().conn, kConnC);
    // With C = 3 the third identity is the ramp: no heal.
    EXPECT_TRUE(healOpens(t.opens(), mReleased, mEngaged, mUntil, 3).empty());
}

// An identity opened in session 1 only (before the release) is not counted: the same object
// opening in session 2 is a ramp open, and it does not fill the ramp for the others.
TEST_F(WsStallHealDetector, SessionOneOpensAreNotCounted)
{
    const auto released = mT0 + Ms(10000);
    const auto engaged = released + Ms(1000);
    const auto until = released + Ms(20000);
    OpenTable t(mT0);
    t.open(kConnA, 1000).open(kConnB, 2000).open(kConnC, 3000); // session 1
    t.open(kConnA, 10500).open(kConnB, 13000); // session 2, C = 2 ramp
    EXPECT_TRUE(healOpens(t.opens(), released, engaged, until, 2).empty());
}

// Opens outside (engaged, until) are never reported, but they count as seen identities.
TEST_F(WsStallHealDetector, OnlyOpensInsideTheDetectionWindowAreReported)
{
    OpenTable t(mT0);
    t.open(kConnA, 200).open(kConnB, 400).open(kConnA, 25000); // reopen after the bound
    EXPECT_TRUE(healOpens(t.opens(), mReleased, mEngaged, mUntil, 2).empty());
    OpenTable before(mT0);
    before.open(kConnA, 200).open(kConnA, 800).open(kConnB, 5000); // reopen before engaging
    const auto heals = healOpens(before.opens(), mReleased, mEngaged, mUntil, 2);
    // kConnB is the second identity: the ramp; the reopen of kConnA was before the engagement.
    EXPECT_TRUE(heals.empty());
}

// The stamp of an E1 age lies in [taken - (age + 1) ds, t - (age - 1) ds]; no stamp for -1.
TEST_F(WsStallHealDetector, StampIntervalContainsTheStamp)
{
    E1Sample s;
    s.taken = mT0;
    s.t = mT0 + Ms(2);
    ASSERT_TRUE(stampLower(s, 37).has_value());
    ASSERT_TRUE(stampUpper(s, 37).has_value());
    EXPECT_EQ(*stampLower(s, 37), mT0 - Ms(3800));
    EXPECT_EQ(*stampUpper(s, 37), mT0 + Ms(2) - Ms(3600));
    EXPECT_FALSE(stampLower(s, -1).has_value());
    EXPECT_FALSE(stampUpper(s, -1).has_value());
}

// A sample whose build took 1.5 s: the lower bound does not move, the upper one moves 1.5 s
// later, so a "newer than X" check cannot flag what the fast sample did not.
TEST_F(WsStallHealDetector, ASlowSampleOnlyWidensTheInterval)
{
    E1Sample fast;
    fast.taken = mT0;
    fast.t = mT0 + Ms(2);
    E1Sample slow;
    slow.taken = mT0;
    slow.t = mT0 + Ms(1500);
    ASSERT_TRUE(stampLower(slow, 37).has_value());
    ASSERT_TRUE(stampUpper(slow, 37).has_value());
    EXPECT_EQ(*stampLower(slow, 37), *stampLower(fast, 37));
    EXPECT_EQ(*stampUpper(slow, 37), mT0 + Ms(1500) - Ms(3600));
    const auto x = mT0 - Ms(3700);
    EXPECT_FALSE(*stampLower(fast, 37) > x);
    EXPECT_FALSE(*stampLower(slow, 37) > x);
}

#endif
