# benchmark module — fixture-class wiring for SdkBenchmarkTest cells.
#
# The 4 SdkBenchmark* test bodies (ManySmallUploads / 1kSmallUploads /
# SingleLargeUpload / LargePlusManySmall) live in SdkTest_test.cpp; this
# module owns the fixture-class declaration so future extraction has a
# clean target (mirrors wsupload/wsupload.cmake).
#
# Unconditional — the 4 cells themselves compile in every test_integration
# build (no #ifdef on their TEST_F sites); the bench_framework output is
# the part gated by MEGA_BENCH_FRAMEWORK_ENABLED.

target_sources(test_integration
    PRIVATE
    benchmark/headers/BenchmarkRunners.h
    benchmark/BenchmarkRunners.cpp
    benchmark/headers/SdkBenchmarkTest.h
    benchmark/SdkBenchmarkTest.cpp
    # Restart-resume (RR) family, SDK-6775: the row and axes shared with the WS restore cells,
    # and the HTTP-upload driver (runs in builds without MEGA_USE_WSUPLOAD, skips in the others).
    benchmark/headers/RestartResumeBench.h
    benchmark/SdkRrLegacy_test.cpp
)
