/**
 * @file WsRestoreCapabilities.h
 * @brief SDK-6775 compile-time capability probes for the restore / pinned-pool cells.
 *
 * kHasSdk6515Pin: the tree carries the SDK-6515 engine pin (its MegaTestHooks seam
 * onWsClientUseForTesting). The 10.22.x line ships to mobile without SDK-6515, so the Windows
 * cells that depend on the pin (a worker blocked inside a Schannel send) skip there:
 * GTEST_SKIP() << "needs the SDK-6515 pin". Linux, macOS and the seam twins run everywhere.
 */

#pragma once

#include "mega/testhooks.h"

#include <type_traits>

namespace mega::test::wsupload
{

template<class T, class = void>
struct HasSdk6515Pin: std::false_type
{};

template<class T>
struct HasSdk6515Pin<T, std::void_t<decltype(&T::onWsClientUseForTesting)>>: std::true_type
{};

inline constexpr bool kHasSdk6515Pin = HasSdk6515Pin<::mega::MegaTestHooks>::value;

} // namespace mega::test::wsupload
