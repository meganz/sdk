/**
 * @file mega/feature_toggle.h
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

#ifndef MEGA_FEATURE_TOGGLE_H
#define MEGA_FEATURE_TOGGLE_H 1
#include <array>
#include <atomic>
#include <cstddef>

namespace mega
{

// Features may be changed at any time and are not reset on logout.
enum class MegaFeature : int
{
    FEATURE_USER_ALERT = 0,
    NUM_FEATURES,
};

constexpr std::size_t toIndex(const MegaFeature feature) noexcept
{
    return static_cast<std::size_t>(feature);
}

class FeatureToggle
{
public:
    FeatureToggle();
    // delete copy and move
    FeatureToggle(const FeatureToggle&) = delete;
    FeatureToggle& operator=(const FeatureToggle&) = delete;
    FeatureToggle(FeatureToggle&&) = delete;
    FeatureToggle& operator=(FeatureToggle&&) = delete;

    static bool isValid(MegaFeature feature);

    bool setEnabled(MegaFeature feature, bool enabled);
    bool isEnabled(MegaFeature feature) const;

private:
    static constexpr std::size_t kCount = toIndex(MegaFeature::NUM_FEATURES);

    std::array<std::atomic<bool>, kCount> mFeatureStates{};
};

}
#endif
