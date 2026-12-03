include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
set_target_properties(transport PROPERTIES EXPORT_NAME server)
set_target_properties(muduo_core PROPERTIES EXPORT_NAME core)
set_target_properties(transport_wire PROPERTIES EXPORT_NAME wire)
install(TARGETS transport muduo_core transport_wire EXPORT cldtServerTargets
    ARCHIVE DESTINATION lib)
install(DIRECTORY "${PROJECT_SOURCE_DIR}/include/"
    "${PROJECT_SOURCE_DIR}/transport/include/"
    "${PROJECT_SOURCE_DIR}/transport/middleware/include/"
    "${PROJECT_SOURCE_DIR}/transport/p2p/include/"
    DESTINATION include/cldt/server FILES_MATCHING PATTERN "*.h")
install(DIRECTORY "${PROJECT_SOURCE_DIR}/transport/async/"
    DESTINATION include/cldt/server/async FILES_MATCHING PATTERN "*.h")
# Keep the selected pool package alongside the installed server SDK.
get_filename_component(XMD_MEMORY_POOL_VARIANT "${XMD_MEMORY_POOL_PACKAGE_DIR}" NAME)
set(XMD_MEMORY_POOL_VARIANT "${XMD_MEMORY_POOL_VARIANT}" CACHE INTERNAL "Selected xmdMemoryPool package variant" FORCE)
install(DIRECTORY "${XMD_MEMORY_POOL_PACKAGE_DIR}/"
    DESTINATION "dependencies/${XMD_MEMORY_POOL_VARIANT}")
install(EXPORT cldtServerTargets NAMESPACE cldt:: DESTINATION lib/cmake/cldt_server_sdk)
configure_package_config_file("${PROJECT_SOURCE_DIR}/cmake/cldt_server_sdkConfig.cmake.in"
    "${PROJECT_BINARY_DIR}/cldt_server_sdkConfig.cmake"
    INSTALL_DESTINATION lib/cmake/cldt_server_sdk)
write_basic_package_version_file("${PROJECT_BINARY_DIR}/cldt_server_sdkConfigVersion.cmake"
    VERSION 0.2.0 COMPATIBILITY SameMinorVersion)
install(FILES "${PROJECT_BINARY_DIR}/cldt_server_sdkConfig.cmake"
    "${PROJECT_BINARY_DIR}/cldt_server_sdkConfigVersion.cmake"
    DESTINATION lib/cmake/cldt_server_sdk)
install(FILES "${PROJECT_SOURCE_DIR}/transport/server_sdk/README.md" DESTINATION share/doc/cldt_server_sdk)
install(FILES "${PROJECT_SOURCE_DIR}/transport/middleware/STORAGE.md"
    "${PROJECT_SOURCE_DIR}/transport/middleware/CLUSTER.md"
    DESTINATION share/doc/cldt_server_sdk)
