/**
 * (c) 2026 by Mega Limited, Auckland, New Zealand
 *
 * This file is part of the MEGA SDK - Client Access Engine.
 *
 * Applications using the MEGA API must present a valid application key
 * and comply with the the rules set forth in the Terms of Service.
 *
 * The MEGA SDK is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 *
 * @copyright Simplified (2-clause) BSD License.
 *
 * You should have received a copy of the license along with this
 * program.
 */

#include <gtest/gtest.h>
#include <mega/feature_toggle.h>

using ::mega::FeatureToggle;
using ::mega::MegaFeature;
using ::mega::toIndex;

TEST(FeatureToggle, IsValidAcceptsOnlyDeclaredFeatures)
{
    EXPECT_TRUE(FeatureToggle::isValid(MegaFeature::FEATURE_USER_ALERT));

    EXPECT_FALSE(FeatureToggle::isValid(MegaFeature::NUM_FEATURES));
    EXPECT_FALSE(FeatureToggle::isValid(static_cast<MegaFeature>(-1)));
    EXPECT_FALSE(
        FeatureToggle::isValid(static_cast<MegaFeature>(toIndex(MegaFeature::NUM_FEATURES) + 1)));
}

TEST(FeatureToggle, InvalidFeatureIsRejectedAndReadsAsDisabled)
{
    FeatureToggle toggle;
    const auto invalid = static_cast<MegaFeature>(toIndex(MegaFeature::NUM_FEATURES) + 1);

    EXPECT_FALSE(toggle.setEnabled(invalid, true));
    EXPECT_FALSE(toggle.isEnabled(invalid));

    // a rejected write must not disturb a valid feature
    EXPECT_TRUE(toggle.isEnabled(MegaFeature::FEATURE_USER_ALERT));
}

TEST(FeatureToggle, UserAlertsAreEnabledByDefault)
{
    const FeatureToggle toggle;
    EXPECT_TRUE(toggle.isEnabled(MegaFeature::FEATURE_USER_ALERT));
}
