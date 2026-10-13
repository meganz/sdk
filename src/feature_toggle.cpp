/**
 * @file mega/feature_toggle.cpp
 * @brief Classes for feature toggle management
 *
 * (c) 2013-2026 by Mega Limited, Auckland, New Zealand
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

#include "mega/feature_toggle.h"

#include <atomic>
#include <cstddef>
#include <iterator>

namespace mega
{

namespace
{

struct FeatureDefault
{
    MegaFeature feature;
    bool enabled;
};

constexpr FeatureDefault kDefaults[] = {
    {MegaFeature::FEATURE_USER_ALERT, true},
};

constexpr bool defaultsInEnumOrder()
{
    for (std::size_t i = 0; i < std::size(kDefaults); ++i)
    {
        if (toIndex(kDefaults[i].feature) != i)
        {
            return false;
        }
    }
    return true;
}

static_assert(std::size(kDefaults) == toIndex(MegaFeature::NUM_FEATURES) && defaultsInEnumOrder(),
              "kDefaults must list every MegaFeature once, in enum order");

}

FeatureToggle::FeatureToggle()
{
    for (const auto& d: kDefaults)
    {
        mFeatureStates[toIndex(d.feature)].store(d.enabled, std::memory_order_relaxed);
    }
}

bool FeatureToggle::isValid(MegaFeature feature)
{
    const auto i = static_cast<int>(feature);
    return i >= 0 && i < static_cast<int>(MegaFeature::NUM_FEATURES);
}

bool FeatureToggle::setEnabled(MegaFeature feature, bool enabled)
{
    if (!isValid(feature))
    {
        return false;
    }

    mFeatureStates[toIndex(feature)].store(enabled, std::memory_order_relaxed);
    return true;
}

bool FeatureToggle::isEnabled(MegaFeature feature) const
{
    if (!isValid(feature))
    {
        return false;
    }

    return mFeatureStates[toIndex(feature)].load(std::memory_order_relaxed);
}

}
