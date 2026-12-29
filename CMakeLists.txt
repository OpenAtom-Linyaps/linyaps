# SPDX-FileCopyrightText: 2023 - 2026 UnionTech Software Technology Co., Ltd.
#
# SPDX-License-Identifier: LGPL-3.0-or-later

cmake_minimum_required(VERSION 3.14.0)

project(
  linglong
  VERSION 1.15.0
  DESCRIPTION "a container based application package manager for Linux desktop"
  HOMEPAGE_URL "https://github.com/OpenAtom-Linyaps/linyaps"
  LANGUAGES CXX C)

set(LINGLONG_VERSION
    ""
    CACHE STRING "The version of linglong project.")

if(NOT LINGLONG_VERSION STREQUAL "")
  message(STATUS "Project version has been overridden to ${LINGLONG_VERSION}")
  set(PROJECT_VERSION ${LINGLONG_VERSION})
endif()

set(LINGLONG_RELEASE
    OFF
    CACHE BOOL "Build a release version of the project.")
set(LINGLONG_GIT_HASH
    ""
    CACHE STRING "The Git commit hash included in the build metadata.")
set(LINGLONG_BUILD_CHANNEL
    ""
    CACHE STRING "The build channel included in the build metadata.")

if(NOT PROJECT_VERSION MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+$")
  message(FATAL_ERROR "LINGLONG_VERSION must use the major.minor.patch format")
endif()

if(LINGLONG_GIT_HASH STREQUAL "" AND NOT LINGLONG_RELEASE)
  execute_process(
    COMMAND git rev-parse --git-path HEAD
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    OUTPUT_VARIABLE LINGLONG_GIT_HEAD_FILE
    OUTPUT_STRIP_TRAILING_WHITESPACE
    RESULT_VARIABLE LINGLONG_GIT_HEAD_RESULT
    ERROR_QUIET)
  if(LINGLONG_GIT_HEAD_RESULT EQUAL 0)
    get_filename_component(
      LINGLONG_GIT_HEAD_FILE "${LINGLONG_GIT_HEAD_FILE}" ABSOLUTE
      BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
    set_property(
      DIRECTORY APPEND
      PROPERTY CMAKE_CONFIGURE_DEPENDS "${LINGLONG_GIT_HEAD_FILE}")

    execute_process(
      COMMAND git symbolic-ref -q HEAD
      WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
      OUTPUT_VARIABLE LINGLONG_GIT_REF
      OUTPUT_STRIP_TRAILING_WHITESPACE
      RESULT_VARIABLE LINGLONG_GIT_REF_RESULT
      ERROR_QUIET)
    if(LINGLONG_GIT_REF_RESULT EQUAL 0)
      execute_process(
        COMMAND git rev-parse --git-path "${LINGLONG_GIT_REF}"
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        OUTPUT_VARIABLE LINGLONG_GIT_REF_FILE
        OUTPUT_STRIP_TRAILING_WHITESPACE
        RESULT_VARIABLE LINGLONG_GIT_REF_FILE_RESULT
        ERROR_QUIET)
      if(LINGLONG_GIT_REF_FILE_RESULT EQUAL 0)
        get_filename_component(
          LINGLONG_GIT_REF_FILE "${LINGLONG_GIT_REF_FILE}" ABSOLUTE
          BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
        set_property(
          DIRECTORY APPEND
          PROPERTY CMAKE_CONFIGURE_DEPENDS "${LINGLONG_GIT_REF_FILE}")
      endif()
    endif()
  endif()

  execute_process(
    COMMAND git rev-parse --short=7 HEAD
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    OUTPUT_VARIABLE LINGLONG_GIT_HASH
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET)
endif()

if(NOT LINGLONG_GIT_HASH STREQUAL ""
   AND NOT LINGLONG_GIT_HASH MATCHES "^[0-9A-Fa-f]+$")
  message(FATAL_ERROR "LINGLONG_GIT_HASH must be a Git hash")
endif()

set(LINGLONG_BUILDINFO "${LINGLONG_GIT_HASH}")
if(NOT LINGLONG_BUILD_CHANNEL STREQUAL "")
  if(NOT LINGLONG_BUILDINFO STREQUAL "")
    string(APPEND LINGLONG_BUILDINFO ".")
  endif()
  string(APPEND LINGLONG_BUILDINFO "${LINGLONG_BUILD_CHANNEL}")
endif()
set(LINGLONG_VERSION_FULL "${PROJECT_VERSION}")
if(NOT LINGLONG_RELEASE)
  string(APPEND LINGLONG_VERSION_FULL "-dev")
endif()
if(NOT LINGLONG_BUILDINFO STREQUAL "")
  string(APPEND LINGLONG_VERSION_FULL "+${LINGLONG_BUILDINFO}")
endif()

message(STATUS "Linglong version: ${LINGLONG_VERSION_FULL}")

set(ENABLE_LINGLONG_APP_BUILDER_UTILS
    OFF
    CACHE BOOL "enable build ll-builder-utils to linglong app")

set(BUILD_LINGLONG_BUILDER_UTILS_IN_BOX
    OFF
    CACHE BOOL "build ll-builder-utils in box")

set(ENABLE_LINGLONG_INSTALLER
    OFF
    CACHE BOOL "enable linglong installer")

set(ENABLE_TESTING
    ON
    CACHE BOOL "enable testing")

option(ENABLE_CPM "enable CPM module" ON)

set(LINGLONG_USERNAME
    "deepin-linglong"
    CACHE STRING "The username for linglong package manager")
set(LINGLONG_ROOT
    "/var/lib/linglong"
    CACHE STRING "The location where linglong related program puts their data")
set(LINGLONG_DEFAULT_OCI_RUNTIME
    "ll-box"
    CACHE STRING "The oci runtime which linglong use by default")

set(LINGLONG_CLI_BIN
    "ll-cli"
    CACHE STRING "The client of package management.")
set(GETTEXT_DOMAIN_NAME
    "linyaps"
    CACHE STRING "The name of gettext domain.")
set(QT_VERSION_MAJOR CACHE STRING "The major version of qt.")
set(LINGLONG_EXPORT_PATH
    "share"
    CACHE STRING
          "The path to export linglong config files, it must end with share.")

if(NOT LINGLONG_EXPORT_PATH MATCHES ".*share$")
  message(
    WARNING
      "LINGLONG_EXPORT_PATH '${LINGLONG_EXPORT_PATH}' must end with 'share'")
  set(LINGLONG_EXPORT_PATH "share")
endif()

set(LINGLONG_ENABLE_WAYLAND_SEC_CTX_SUPPORT
    OFF
    CACHE BOOL "enable linglong wayland security context support")

# harden the build
include(CheckPIESupported)
check_pie_supported()

string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" SYSTEM_PROC_LOWER)
if(BUILD_LINGLONG_BUILDER_UTILS_IN_BOX AND SYSTEM_PROC_LOWER MATCHES "^sw_?64$")
    # PIE inflates per-object GOTs and prevents SW64's static linker from merging
    # them, which breaks BRSGP relocations in the static libc.
    message(STATUS "disable PIE for static SW64 builder utilities")
    set(CMAKE_POSITION_INDEPENDENT_CODE OFF)
    add_compile_options(-fno-pie)
    add_link_options(-no-pie)
elseif(CMAKE_CXX_LINK_PIE_SUPPORTED)
    message(STATUS "enable position independent code")
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)
endif()

set(CMAKE_EXE_LINKER_FLAGS
    "${CMAKE_EXE_LINKER_FLAGS} -Wl,-z,relro -Wl,-z,now")

add_compile_options(-fstack-protector-strong)
if(NOT CMAKE_BUILD_TYPE STREQUAL "Debug")
  message(STATUS "Non-Debug build, enabling FORTIFY_SOURCE")
  include(CheckCXXSourceCompiles)
  check_cxx_source_compiles(
        "
#ifdef _FORTIFY_SOURCE
#  error predefined FORTIFY_SOURCE
#endif
int main() { return 0; }"
  FORTIFY_NOT_PREDEFINED)

  if (FORTIFY_NOT_PREDEFINED)
    add_compile_definitions(_FORTIFY_SOURCE=2)
  endif()
endif()

if(SYSTEM_PROC_LOWER MATCHES "^mips")
  message(STATUS "MIPS architecture detected. Adding -mxgot to C/CXX flags.")
  add_compile_options(-mxgot)
endif()

# Speed up incremental and repeated builds by enabling ccache automatically
# when it is available. Pass -DCMAKE_CXX_COMPILER_LAUNCHER=<launcher> to use a
# different launcher, or -DENABLE_CCACHE=OFF to disable this auto-detection.
# CCACHE_BASEDIR and -ffile-prefix-map normalize source/build paths so cache
# entries can be shared between git worktrees.
option(ENABLE_CCACHE "Use ccache as the compiler launcher when available" ON)
if(ENABLE_CCACHE)
  find_program(_LINGLONG_CCACHE_PROGRAM ccache)
  if(_LINGLONG_CCACHE_PROGRAM)
    foreach(_linglong_lang IN ITEMS CXX C)
      if(NOT CMAKE_${_linglong_lang}_COMPILER_LAUNCHER)
        set(CMAKE_${_linglong_lang}_COMPILER_LAUNCHER
            "${CMAKE_COMMAND};-E;env;CCACHE_BASEDIR=${CMAKE_SOURCE_DIR};${_LINGLONG_CCACHE_PROGRAM}"
            CACHE STRING "Compiler launcher for ${_linglong_lang}")
      endif()
    endforeach()

    add_compile_options("-ffile-prefix-map=${CMAKE_SOURCE_DIR}=/linglong/src")

    if(CMAKE_CXX_COMPILER_LAUNCHER)
      message(STATUS "Compiler launcher: ${CMAKE_CXX_COMPILER_LAUNCHER}")
    endif()
  endif()
endif()

list(APPEND CMAKE_MODULE_PATH ${CMAKE_CURRENT_SOURCE_DIR}/cmake)
include(PFL)

if(CMAKE_VERSION VERSION_LESS "3.14")
  set(ENABLE_CPM NO)
  message(
    STATUS "cmake version ${CMAKE_VERSION} not compatible with CPM.cmake.")
endif()

# we don't support CPM_LOCAL_PACKAGES_ONLY
if(CPM_LOCAL_PACKAGES_ONLY)
  set(ENABLE_CPM NO)
endif()

if(ENABLE_CPM)
  include(CPM)
endif()

if(BUILD_LINGLONG_BUILDER_UTILS_IN_BOX)
  set(CMAKE_FIND_LIBRARY_SUFFIXES ".a")
endif()

# Use CPMFindPackage if ENABLE_CPM is enabled.
# Otherwise, use find_package, find_library or
# include the header-only version from external directory
function(gen_library_target name)
  set(is_static ${BUILD_LINGLONG_BUILDER_UTILS_IN_BOX})

  if("${name}" STREQUAL "tl-expected")
    set(output "tl::expected")
    if(ENABLE_CPM)
      CPMFindPackage(
        NAME tl-expected
        VERSION
          1.2.0 # NOTE: Upstream cmake version doesn't match git tag, we need
                # https://github.com/TartanLlama/expected/pull/62 in v1.1.0, but
                # cmake version of v1.1.0 is 1.0.0. upstream fix this issue in
                # https://github.com/TartanLlama/expected/commit/17d0058a5a5d3e0ea647884f9b29c518dd06f26e
                # so we require tl-expected >= 1.2.0
        GITHUB_REPOSITORY TartanLlama/expected
        GIT_TAG v1.3.1
        GIT_SHALLOW ON
        OPTIONS "EXPECTED_BUILD_TESTS OFF"
        EXCLUDE_FROM_ALL ON)
    else()
      find_package(tl-expected 1.2.0 QUIET)
      if(NOT tl-expected_FOUND)
        message(STATUS "tl-expected not found, using external tl-expected")
        add_library(tl-expected INTERFACE)
        add_library(${output} ALIAS tl-expected)
        target_include_directories(tl-expected
                                   INTERFACE ./external/tl-expected/include)
        # somebody calls find_package with tl-expected later should works
        list(APPEND CMAKE_MODULE_PATH ${CMAKE_CURRENT_SOURCE_DIR}/cmake.external)
        set(CMAKE_MODULE_PATH ${CMAKE_MODULE_PATH} PARENT_SCOPE)
      endif()
    endif()
  elseif("${name}" STREQUAL "nlohmann_json")
    set(output "nlohmann_json::nlohmann_json")
    if(ENABLE_CPM)
      CPMFindPackage(
        NAME nlohmann_json
        VERSION 3.5.0
        URL "https://github.com/nlohmann/json/archive/refs/tags/v3.5.0.tar.gz"
        EXCLUDE_FROM_ALL ON
        OPTIONS "JSON_BuildTests OFF")
    else()
      find_package(nlohmann_json 3.5.0 QUIET)
      if(NOT nlohmann_json_FOUND)
        list(APPEND CMAKE_MODULE_PATH ${CMAKE_CURRENT_SOURCE_DIR}/cmake.fix)
        set(CMAKE_MODULE_PATH ${CMAKE_MODULE_PATH} PARENT_SCOPE)
        find_package(nlohmann_json 3.5.0 REQUIRED)
      endif()
    endif()
  elseif("${name}" STREQUAL "yaml-cpp")
    set(output "yaml-cpp::yaml-cpp")
    if(ENABLE_CPM)
      CPMFindPackage(
        NAME yaml-cpp
        VERSION 0.6.2
        GITHUB_REPOSITORY jbeder/yaml-cpp
        GIT_TAG 0.8.0 # NOTE: When use this project with CPM.cmake(FetchContent), we
                      # need https://github.com/jbeder/yaml-cpp/pull/583 in v0.8.0
        EXCLUDE_FROM_ALL ON
        OPTIONS "YAML_CPP_INSTALL ON" "YAML_CPP_BUILD_TESTS OFF")
    else()
      if(is_static)
        message(STATUS "use static yaml-cpp")
        find_library(yaml-cpp yaml-cpp)
        add_library(yaml-cpp INTERFACE)
        target_link_libraries(yaml-cpp INTERFACE ${yaml-cpp})
      else()
        find_package(yaml-cpp REQUIRED)
      endif()
    endif()
    if(NOT TARGET ${output})
      add_library(${output} ALIAS yaml-cpp)
    endif()
  elseif("${name}" STREQUAL "CLI11")
    set(output "CLI11::CLI11")
    if(ENABLE_CPM)
      CPMFindPackage(
        NAME CLI11
        VERSION 2.4.1
        GITHUB_REPOSITORY CLIUtils/CLI11
        GIT_TAG v2.6.1
        EXCLUDE_FROM_ALL ON
        OPTIONS "CLI11_BUILD_TESTS OFF")
    else()
      find_package(CLI11 2.4.1 QUIET)
      if(NOT CLI11_FOUND)
        message(STATUS "CLI11 not found, using external CLI11")
        add_library(CLI11 INTERFACE)
        add_library(${output} ALIAS CLI11)
        target_include_directories(CLI11 INTERFACE ./external/CLI11)
      endif()
    endif()
  elseif("${name}" STREQUAL "gtest" OR "${name}" STREQUAL "gmock")
    if("${name}" STREQUAL "gtest")
      set(output "GTest::gtest")
    elseif("${name}" STREQUAL "gmock")
      set(output "GTest::gmock")
    endif()
    if(ENABLE_CPM)
      CPMFindPackage(
        NAME googletest
        GITHUB_REPOSITORY google/googletest
        GIT_TAG v1.14.0
        VERSION 1.12.1
        OPTIONS "INSTALL_GTEST OFF" "gtest_force_shared_crt"
        FIND_PACKAGE_ARGUMENTS "NAMES GTest"
        GIT_SHALLOW ON
        EXCLUDE_FROM_ALL ON)
    else()
      find_package(GTest REQUIRED)
    endif()
  elseif("${name}" STREQUAL "fmt")
    set(output "fmt::fmt-lib")
    find_package(fmt 5.2.1 QUIET)
    if(fmt_FOUND)
      get_target_property(fmt_type fmt::fmt TYPE)
    endif()

    # ll-init always needs fmt without a shared-library dependency.
    add_library(fmt-static INTERFACE)
    add_library(fmt::fmt-static ALIAS fmt-static)
    if(fmt_FOUND AND fmt_type STREQUAL "STATIC_LIBRARY")
      message(STATUS "use static fmt library")
      target_link_libraries(fmt-static INTERFACE fmt::fmt)
    elseif(TARGET fmt::fmt-header-only)
      message(STATUS "use fmt header only for static linking")
      target_link_libraries(fmt-static INTERFACE fmt::fmt-header-only)
    else()
      message(STATUS "use external fmt header only for static linking")
      target_include_directories(fmt-static INTERFACE external/fmt/include)
      target_compile_definitions(fmt-static INTERFACE FMT_HEADER_ONLY)
    endif()

    if(is_static OR NOT fmt_FOUND)
      add_library(${output} ALIAS fmt-static)
    else()
      add_library(${output} ALIAS fmt::fmt)
    endif()
  endif()

  if(NOT TARGET ${output})
    message(FATAL_ERROR "library ${name} not found target ${output}")
  else()
    message(STATUS "library ${name} found: ${output}")
  endif()
endfunction()

find_package(PkgConfig REQUIRED)

gen_library_target(tl-expected)
gen_library_target(nlohmann_json)
gen_library_target(yaml-cpp)
gen_library_target(CLI11)
gen_library_target(fmt)
if(ENABLE_TESTING)
  include(CTest)
  pkg_search_module(CRYPTO REQUIRED IMPORTED_TARGET libcrypto)
  gen_library_target(gtest)
  gen_library_target(gmock)
endif()

set(linglong_EXTERNALS "ytj ytj::ytj")

if(LINGLONG_ENABLE_WAYLAND_SEC_CTX_SUPPORT)
  message(STATUS "enable linglong wayland security context support")
  pkg_search_module(WAYLAND_CLIENT REQUIRED IMPORTED_TARGET wayland-client)
  pkg_search_module(WAYLAND_PROTOCOLS REQUIRED IMPORTED_TARGET
                    wayland-protocols)
  find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)
endif()

function(get_real_target_name output target)
  get_target_property("${output}" "${target}" ALIASED_TARGET)
  if("${output}" STREQUAL "")
    set("${output}" "${target}")
  endif()
  set("${output}"
      ${${output}}
      PARENT_SCOPE)
endfunction()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include(GNUInstallDirs)
include(CheckIncludeFileCXX)
option(ENABLE_SYSTEMD "Enable libsystemd integration" ON)
set(HAVE_SYSTEMD OFF)
set(HAVE_SD_DEVICE OFF)
if(ENABLE_SYSTEMD)
  pkg_search_module(systemd REQUIRED IMPORTED_TARGET libsystemd)
  set(HAVE_SYSTEMD ON)
  check_include_file_cxx("systemd/sd-device.h" HAVE_SD_DEVICE_HEADER)
  if(HAVE_SD_DEVICE_HEADER)
    set(HAVE_SD_DEVICE ON)
  endif()
endif()
message(STATUS "libsystemd support: ${HAVE_SYSTEMD}")
message(STATUS "libsystemd sd-device support: ${HAVE_SD_DEVICE}")

# depends on GNUInstallDirs
configure_file(configure.h.in ${CMAKE_CURRENT_BINARY_DIR}/configure.h @ONLY)
include_directories(${CMAKE_CURRENT_BINARY_DIR})

pkg_search_module(cap REQUIRED IMPORTED_TARGET libcap)

# build ll-build-utils only
if(BUILD_LINGLONG_BUILDER_UTILS_IN_BOX)
  pfl_init(AUTO)
  pfl_add_libraries(
    LIBS
    api
    common
    oci-cfg-generators
    cdi
    ocppi
    utils
    APPS
    ll-builder-utils
    uab)
  return()
endif()

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
set(CMAKE_AUTOUIC ON)

# NOTE(black_desk): Qt keywords conflict with glib.
add_definitions("-DQT_NO_KEYWORDS")

# NOTE(black_desk): Enable Qt logging with context.
add_definitions("-DQT_MESSAGELOGCONTEXT")

# FIXME: can not start container since the kernel does not support the
# CLONE_NEWUSER feature in the chroot environment, reference:
# https://man7.org/linux/man-pages/man2/unshare.2.html. so we skip font cache
# generator by LINGLONG_FONT_CACHE_GENERATOR, it can be removed when the above
# problem is solved.
set(ENABLE_FONT_CACHE_GENERATOR
    OFF
    CACHE BOOL "enable font cache generator")

if(ENABLE_FONT_CACHE_GENERATOR)
  add_definitions(-DLINGLONG_FONT_CACHE_GENERATOR)
endif()

# we need support Qt 5 versions older than 5.15
# https://doc.qt.io/qt-6/cmake-qt5-and-qt6-compatibility.html#supporting-qt-5-versions-older-than-5-15
if(${QT_VERSION_MAJOR})
  message(STATUS "trying specified Qt version: ${QT_VERSION_MAJOR}")
  find_package(
    Qt${QT_VERSION_MAJOR}
    COMPONENTS Core DBus
    REQUIRED)
else()
  message(STATUS "resolving Qt version automatically")

  while(true)
    find_package(Qt6 COMPONENTS Core DBus)
    if(Qt6_FOUND AND Qt6_VERSION VERSION_GREATER_EQUAL "6.10")
      find_package(Qt6 COMPONENTS DBusPrivate)
    endif()
    if(Qt6_FOUND)
      set(QT_VERSION_MAJOR "6")
      break()
    endif()

    find_package(Qt5 COMPONENTS Core DBus)
    if(Qt5_FOUND)
      set(QT_VERSION_MAJOR "5")
      break()
    endif()

    message(FATAL_ERROR "Qt not found")
  endwhile()
endif()

message(STATUS "compiling with Qt${QT_VERSION_MAJOR}")

pkg_search_module(glib2 REQUIRED IMPORTED_TARGET glib-2.0)
pkg_search_module(ostree1 REQUIRED IMPORTED_TARGET ostree-1>=2017.1)
pkg_search_module(ELF REQUIRED IMPORTED_TARGET libelf)
pkg_search_module(uuid REQUIRED IMPORTED_TARGET uuid)

set(ytj_ENABLE_TESTING NO)
set(ytj_ENABLE_INSTALL NO)

pfl_init(AUTO)

pfl_add_libraries(
  LIBS
  api
  common
  dbus-api
  utils
  ocppi
  linglong
  oci-cfg-generators
  cdi
  cdi_drv
  APPS
  ll-init
  ll-builder
  ll-cli
  ll-cdi-drv
  ll-package-manager
  llpkg
  ll-driver-detect)

if(ENABLE_LINGLONG_APP_BUILDER_UTILS)
  add_subdirectory(apps/ll-builder-utils)
endif()

add_subdirectory(misc)
add_subdirectory(po)
