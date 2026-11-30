add_executable(test_unit)

target_sources(test_unit
    PRIVATE
    ChunkMacFoldTestHelpers.h
    constants.h
    DefaultedDbTable.h
    DefaultedDirAccess.h
    DefaultedFileAccess.h
    DefaultedFileSystemAccess.h
    FsNode.h
    NodeManagerTestBase.h
    NotImplemented.h
    utils.h
    WsUploadFilenoHarness.h

    main.cpp
    Arguments_test.cpp
    AttrMap_test.cpp
    Base64_test.cpp
    CacheLRU_test.cpp
    canceller_test.cpp
    ChildNodeLookup_test.cpp
    ChunkMacMap_test.cpp
    ChunkMacMapFoldHang_test.cpp
    MacModelFuzz_test.cpp
    TransferCacheMacMarker_test.cpp
    integrity/MetaMacIntegrity_test.cpp
    Commands_test.cpp
    Crypto_test.cpp
    CurlHttpIoConfig_test.cpp
    cxx20_features_test.cpp
    ExecTimers_test.cpp
    FeatureToggle_test.cpp
    FileAttributeFetch_test.cpp
    FileFingerprint_test.cpp
    FileFingerprint_CRC_test.cpp
    File_test.cpp
    FileSubType_test.cpp
    FsNode.cpp
    getDefaultLogName.cpp
    hashcash_test.cpp
    Heartbeat_test.cpp
    Logging_test.cpp
    MediaProperties_test.cpp
    MegaApi_test.cpp
    KeyManagerPendingInShares_test.cpp
    NodeKeyValidation_test.cpp
    NodesMatchedByFsid_test.cpp
    JSON_test.cpp
    JSONNumericParsers_test.cpp
    name_collision_test.cpp
    PayCrypter_test.cpp
    PendingContactRequest_test.cpp
    PinnedItems_test.cpp
    proxy_test.cpp
    Scoped_timer_test.cpp
    Serialization_test.cpp
    SetsAndElements_test.cpp
    Share_test.cpp
    Sync_conflict_test.cpp
    Sync_test.cpp
    SyncUploadThrottling_test.cpp
    TextChat_test.cpp
    TransferQuotaChecker_test.cpp
    Transfer_test.cpp
    TransferKey_test.cpp
    Transferstats_test.cpp
    UserAlerts_test.cpp
    User_test.cpp
    user_attributes_test.cpp
    impl/share_test.cpp
    utils.cpp
    utils_test.cpp
    utils_optional_test.cpp
    pwm_file_parser_test.cpp
    pwm_import_validation.cpp
    LRUCache_test.cpp
    PublicNodeCache_test.cpp
    MacComparison_test.cpp
    totp_test.cpp
    localpath_test.cpp
    shared_mutex_tests.cpp
    uripath_test.cpp
    Sqlite_test.cpp
    SqliteLexicographicListing_test.cpp
    DateSection_test.cpp
    DirectChildCountsDb_test.cpp
    SqliteNodesPerf_test.cpp
    SqliteDateSectionsPerf_test.cpp
    async_mutex_tests.cpp
    async_mutex_traits_test.cpp
    file_access_tests.cpp
    jsonsplitter_test.cpp
    megaclient_test.cpp
    move_only_function_tests.cpp
    SharedMemoryZone_test.cpp
    sc_streaming_parser_test.cpp
    TestHooks_test.cpp
    DnsNegativeCache_test.cpp
    WsHandshakeCancel_test.cpp
    WsUpload_test.cpp
    WsUploadFileno_test.cpp
    WsUploadFilenoSeed_test.cpp
    WsUploadReorder_test.cpp
    WsQuota_test.cpp
    WsRestorePolicy_test.cpp
    WsPinnedAdmission_test.cpp
    MediaTs_test.cpp
    MediaTs_db_test.cpp
    NodeComparator_test.cpp
)

target_sources_conditional(test_unit
    FLAG USE_LIBUV
    PRIVATE
    impl/http_streaming_buffer_test.cpp
    impl/tcp_context_pool_test.cpp
)

target_sources_conditional(test_unit
    FLAG USE_PDFIUM
    PRIVATE
    PdfiumReader_test.cpp
)

target_sources_conditional(test_unit
    FLAG ENABLE_ISOLATED_GFX
    PRIVATE
    Isolatedprocess_test.cpp
    GfxCommands_test.cpp
)

target_sources_conditional(test_unit
    FLAG UNIX
    PRIVATE
    CurlHttpIoSpeedLimit_test.cpp
    FdWatchSet_test.cpp
    PosixWaiter_test.cpp
    PosixConsoleWaiter_test.cpp
)

# Load File Service test sources.
include(file_service/file_service.cmake)

# Load FUSE test sources.
include(fuse/fuse.cmake)

# Link with SDKlib
target_link_libraries(test_unit PRIVATE
                                MEGA::CommonHeaderPaths
                                MEGA::SDKlib
)

# Link with the common interface library for the tests.
target_link_libraries(test_unit PRIVATE MEGA::test_tools MEGA::test_common)

# Adjust compilation flags for warnings and errors
target_platform_compile_options(
    TARGET test_unit
    WINDOWS /we4800 # Implicit conversion from 'type' to bool. Possible information loss
    UNIX $<$<CONFIG:Debug>:-ggdb3> -Wall -Wextra -Wconversion
)

if(ENABLE_SDKLIB_WERROR)
    target_platform_compile_options(
        TARGET test_unit
        WINDOWS /WX
        UNIX  $<$<CONFIG:Debug>: -Werror>
    )
endif()
