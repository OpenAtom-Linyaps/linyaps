# SPDX-FileCopyrightText: 2023 - 2026 UnionTech Software Technology Co., Ltd.
#
# SPDX-License-Identifier: LGPL-3.0-or-later

if(NOT ENABLE_TESTING)
  return()
endif()

pfl_add_executable(
  OUTPUT_NAME
  ll-tests
  DISABLE_INSTALL
  SOURCES
  # find -regex '\./src/.+\.[ch]\(pp\)?' -type f -printf '%P\n'| sort
  src/common/scoped_runtime_paths.h
  src/common/scoped_umask.h
  src/common/test_process.cpp
  src/common/test_process.h
  src/common/test_process_test.cpp
  src/common/tempdir.h
  src/linglong/builder/builder_script_test.cpp
  src/linglong/builder/config_test.cpp
  src/linglong/builder/linglong_builder_test.cpp
  src/linglong/builder/pull_dependency_test.cpp
  src/linglong/builder/builder_commands_test.cpp
  src/linglong/builder/source_fetcher_test.cpp
  src/linglong/builder/project_lock_test.cpp
  src/linglong/builder/project_validation_test.cpp
  src/linglong/cli/cli_printer_test.cpp
  src/linglong/cli/cli_command_test.cpp
  src/linglong/cli/cli_test.cpp
  src/linglong/cli/dbus_notifier_test.cpp
  src/linglong/cli/notifier_test.cpp
  src/linglong/cdi_drv/drm_test.cpp
  src/linglong/cdi_drv/watch_test.cpp
  src/linglong/common/gkeyfile_wrapper_test.cpp
  src/linglong/common/global/initialize_test.cpp
  src/linglong/common/cli/repo_test.cpp
  src/linglong/common/dir_test.cpp
  src/linglong/common/strings_test.cpp
  src/linglong/common/display_test.cpp
  src/linglong/common/socket_test.cpp
  src/linglong/common/xdg_test.cpp
  src/linglong/mocks/layer_packager_mock.h
  src/linglong/mocks/linglong_builder_mock.h
  src/linglong/mocks/ostree_repo_mock.h
  src/linglong/mocks/uab_file_mock.h
  src/linglong/oci-cfg-generators/container_cfg_builder_test.cpp
  src/linglong/extension/extension_test.cpp
  src/linglong/package/architecture_test.cpp
  src/linglong/package/elf_handler_test.cpp
  src/linglong/package/fallback_version_test.cpp
  src/linglong/package/layer_dir_test.cpp
  src/linglong/package/layer_file_test.cpp
  src/linglong/package/layer_packager_test.cpp
  src/linglong/package_manager/action_test.cpp
  src/linglong/package_manager/data_monitor_test.cpp
  src/linglong/package_manager/dependency_snapshot_test.cpp
  src/linglong/package_manager/download_session_test.cpp
  src/linglong/package_manager/task_test.cpp
  src/linglong/package_manager/download_queue_test.cpp
  src/linglong/package_manager/task_queue_test.cpp
  src/linglong/package_manager/package_update_test.cpp
  src/linglong/package_manager/ref_installation_test.cpp
  src/linglong/package_manager/uab_installation_test.cpp
  src/linglong/package_manager/package_manager_test.cpp
  src/linglong/package_manager/package_manager_command_test.cpp
  src/linglong/package/reference_test.cpp
  src/linglong/package/semver_compare_test.cpp
  src/linglong/package/semver_increment_test.cpp
  src/linglong/package/semver_prerelease_test.cpp
  src/linglong/package/semver_serialization_test.cpp
  src/linglong/package/semver_version_test.cpp
  src/linglong/package/uab_file_test.cpp
  src/linglong/package/uab_packager_test.cpp
  src/linglong/package/version_extra_test.cpp
  src/linglong/package/version_test.cpp
  src/linglong/package/versionv1_test.cpp
  src/linglong/package/versionv2_test.cpp
  src/linglong/repo/client_factory_test.cpp
  src/linglong/repo/config_test.cpp
  src/linglong/repo/http2_test.cpp
  src/linglong/repo/migrate_test.cpp
  src/linglong/repo/ostree_repo_test.cpp
  src/linglong/repo/ostree_repo_real_test.cpp
  src/linglong/repo/remote_packages_test.cpp
  src/linglong/repo/repo_cache_test.cpp
  src/linglong/repo/repository_write_lock_test.cpp
  src/linglong/runtime/container_builder_test.cpp
  src/linglong/runtime/container_test.cpp
  src/linglong/runtime/run_context_test.cpp
  src/linglong/utils/bash_command_helper_test.cpp
  src/linglong/utils/cmd_test.cpp
  src/linglong/utils/error/error_test.cpp
  src/linglong/utils/file_test.cpp
  src/linglong/utils/filelock_test.cpp
  src/linglong/utils/hooks_test.cpp
  src/linglong/utils/io_test.cpp
  src/linglong/utils/log.cpp
  src/linglong/utils/namespce.cpp
  src/linglong/utils/overlayfs_test.cpp
  src/linglong/utils/packageinfo_handler_test.cpp
  src/linglong/utils/runtime_config_test.cpp
  src/linglong/utils/serialize/json_test.cpp
  src/linglong/utils/utils_edge_test.cpp
  src/linglong/utils/sha256_test.cpp
  src/linglong/utils/temporary_directory_test.cpp
  src/linglong/utils/transaction_test.cpp
  src/linglong/utils/xdg/directory_test.cpp
  src/linglong/utils/xdp_test.cpp
  src/linglong/utils/testability_seams_test.cpp
  src/main.cpp
  src/ocppi/cli/common_cli_test.cpp

  src/apps/ll-cdi-drv/refresh_test.cpp

  # ll-driver-detect tests
  ${PROJECT_SOURCE_DIR}/apps/ll-driver-detect/src/nvidia_driver_detector.cpp
  ${PROJECT_SOURCE_DIR}/apps/ll-driver-detect/src/repo_driver_detector.cpp
  ${PROJECT_SOURCE_DIR}/apps/ll-driver-detect/src/intel_media_driver_detector.cpp
  ${PROJECT_SOURCE_DIR}/apps/ll-driver-detect/src/driver_detection_config.cpp
  ${PROJECT_SOURCE_DIR}/apps/ll-driver-detect/src/dbus_notifier.cpp
  ${PROJECT_SOURCE_DIR}/apps/ll-driver-detect/src/application_singleton.cpp
  ${PROJECT_SOURCE_DIR}/apps/ll-driver-detect/src/driver_detection_manager.cpp
  src/apps/ll-driver-detect/nvidia_driver_detector_test.cpp
  src/apps/ll-driver-detect/intel_media_driver_detector_test.cpp
  src/apps/ll-driver-detect/driver_detection_config_test.cpp
  src/apps/ll-driver-detect/application_singleton_test.cpp
  src/apps/ll-driver-detect/driver_detection_manager_test.cpp
  src/apps/ll-driver-detect/dbus_notifier_test.cpp

  # ll-cli tests
  ${PROJECT_SOURCE_DIR}/apps/ll-cli/src/transform_old_exec.cpp
  src/apps/ll-cli/transform_old_exec_test.cpp
  COMPILE_FEATURES
  PUBLIC
  cxx_std_17
  LINK_LIBRARIES
  PRIVATE
  GTest::gtest
  GTest::gmock
  linglong::cdi_drv
  linglong::linglong
  linglong::oci-cfg-generators
  PkgConfig::CRYPTO)

include(GoogleTest)
get_real_target_name(tests linglong::linglong::ll-tests)
add_dependencies(${tests} linglong::ll-cdi-drv)
# Keep the path relative to the test binary so the compile command does not
# embed a worktree-specific absolute path, which would break ccache sharing.
set_property(
  SOURCE src/apps/ll-cdi-drv/refresh_test.cpp
  APPEND PROPERTY COMPILE_DEFINITIONS
                  "LL_CDI_DRV_BINARY=\"$<PATH:RELATIVE_PATH,$<TARGET_FILE:linglong::ll-cdi-drv>,$<TARGET_FILE_DIR:${tests}>>\"")
gtest_discover_tests(${tests} WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})

# FIXME: we should'n include header directly
target_include_directories(${tests}
                           PUBLIC ${PROJECT_SOURCE_DIR}/apps/uab/header/src)
target_include_directories(${tests}
                           PUBLIC ${PROJECT_SOURCE_DIR}/apps/ll-driver-detect/src)
target_include_directories(${tests}
                           PUBLIC ${PROJECT_SOURCE_DIR}/apps/ll-cli/src)
