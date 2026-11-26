# wsupload integration-test module.
#
# WS-upload test bodies and supporting helpers extracted from SdkTest_test.cpp.
# Test names were renamed from SdkTest.SdkWsUploadX to SdkWsUploadTest.X during
# the extraction.
#
# Module is gated by MEGA_USE_WSUPLOAD because every test here exercises the
# WS upload path; consumers of test_integration with MEGA_USE_WSUPLOAD=OFF would
# never run these.

target_sources_conditional(test_integration
    FLAG MEGA_USE_WSUPLOAD
    PRIVATE
    wsupload/headers/SdkWsUploadTest.h
    wsupload/SdkWsUploadTest.cpp
    wsupload/SdkWsUploadCrashTest.cpp
    wsupload/SdkWsQuotaTest.cpp
    wsupload/SdkWsQuotaRealTest.cpp
    wsupload/headers/OverquotaAppContractRecorder.h
    wsupload/headers/ScopedUploadSpeedLimit.h
    wsupload/headers/SecondTimer.h
    wsupload/headers/TransferTempErrorTracker.h
    wsupload/headers/WsChunkSendOverquotaCapture.h
    wsupload/headers/WsOneShotHelper.h
    wsupload/headers/WsQuotaClientThread.h
    wsupload/headers/WsQuotaHoldTracker.h
    wsupload/headers/WsQuotaHookCaptures.h
    wsupload/headers/WsUploadDebugHelpers.h
    wsupload/headers/WsUploadHelpers.h
    wsupload/headers/WsUploadHookGate.h
    wsupload/headers/WsUploadRetryTracker.h
    wsupload/headers/WsUploadTestHelpers.h
    wsupload/headers/WsUploadTransitionCapture.h
    wsupload/headers/WsUscCommand.h
    wsupload/WsUscCommand.cpp
    wsupload/headers/WsTfsCommand.h
    wsupload/WsTfsCommand.cpp
    wsupload/headers/WsRestoreCapabilities.h
    wsupload/headers/WsRestoreHarness.h
    wsupload/WsRestoreHarness.cpp
    wsupload/headers/WsRestoreStaging.h
    wsupload/headers/WsRestoreCellsA.h
    wsupload/SdkWsUploadRestore_test.cpp
    wsupload/headers/SilentRelay.h
    wsupload/SilentRelay.cpp
    wsupload/headers/SilentRelayControl.h
    wsupload/SilentRelayControl.cpp
    wsupload/SilentRelaySelfTest_test.cpp
    wsupload/WsStallHealDetector_test.cpp
    wsupload/headers/WsRestoreCellsB.h
    wsupload/SdkWsUploadPinnedStall_test.cpp
    wsupload/SdkWsUploadPinnedFalseFire_test.cpp
)

if(MEGA_USE_WSUPLOAD AND WIN32)
    # SilentRelay.cpp and its self-test use WinSock directly.
    target_link_libraries(test_integration PRIVATE ws2_32)
endif()

# SDK-6775: standalone SilentRelay process for the shaped (netns) cells; it runs outside the
# client's network namespace and is driven over an AF_UNIX control socket. POSIX only.
if(MEGA_USE_WSUPLOAD AND UNIX AND NOT IOS)
    add_executable(silent_relay
        wsupload/headers/SilentRelay.h
        wsupload/SilentRelay.cpp
        wsupload/headers/SilentRelayControl.h
        wsupload/SilentRelayControl.cpp
        wsupload/tools/silent_relay_main.cpp
    )
    target_include_directories(silent_relay PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    find_package(Threads REQUIRED)
    target_link_libraries(silent_relay PRIVATE Threads::Threads)
    target_platform_compile_options(
        TARGET silent_relay
        UNIX -Wall -Wextra -Wconversion
    )
endif()

target_include_directories(test_integration PRIVATE
    $<$<BOOL:${MEGA_USE_WSUPLOAD}>:${CMAKE_CURRENT_SOURCE_DIR}>
)
