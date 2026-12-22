#!/usr/bin/env bash

# SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
#
# SPDX-License-Identifier: LGPL-3.0-or-later

set -Eeuo pipefail

usage() {
    printf 'Usage: %s <expected-version> <path-to-CMakeLists.txt>\n' "$0" >&2
}

if [[ $# -ne 2 ]]; then
    usage
    exit 1
fi

EXPECTED_VERSION="$1"
CMAKE_FILE="$2"
CMAKE_VERSION="missing"
RELEASE_FLAG="missing"

if [[ -f "$CMAKE_FILE" && -r "$CMAKE_FILE" ]]; then
    CMAKE_VERSION="$(
        sed -n '/project(/,/)/p' "$CMAKE_FILE" |
            sed -n 's/^[[:space:]]*VERSION[[:space:]][[:space:]]*\([0-9][0-9.]*\).*/\1/p' |
            sed -n '1p'
    )"
    CMAKE_VERSION="${CMAKE_VERSION:-missing}"

    RELEASE_FLAG="$(
        sed -n '/set(LINGLONG_RELEASE/,/)/p' "$CMAKE_FILE" |
            sed -n 's/^[[:space:]]*ON$/ON/p; s/^[[:space:]]*OFF$/OFF/p' |
            sed -n '1p'
    )"
    RELEASE_FLAG="${RELEASE_FLAG:-missing}"
fi

printf 'Release version: %s\n' "$EXPECTED_VERSION"
printf 'CMAKE_VERSION: %s\n' "$CMAKE_VERSION"
printf 'LINGLONG_RELEASE: %s\n' "$RELEASE_FLAG"

if [[ ! "$EXPECTED_VERSION" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
    printf 'Invalid release version: %s (expected major.minor.patch)\n' "$EXPECTED_VERSION" >&2
    exit 1
fi

if [[ ! -f "$CMAKE_FILE" || ! -r "$CMAKE_FILE" ]]; then
    printf 'CMakeLists file is missing or unreadable: %s\n' "$CMAKE_FILE" >&2
    exit 1
fi

if [[ ! "$CMAKE_VERSION" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
    printf 'CMake VERSION is missing or invalid: %s\n' "$CMAKE_VERSION" >&2
    exit 1
fi

if [[ "$CMAKE_VERSION" != "$EXPECTED_VERSION" ]]; then
    printf 'CMake VERSION %s does not match release version %s\n' "$CMAKE_VERSION" "$EXPECTED_VERSION" >&2
    exit 1
fi

if [[ "$RELEASE_FLAG" != "ON" ]]; then
    printf 'LINGLONG_RELEASE must be ON, found %s\n' "$RELEASE_FLAG" >&2
    exit 1
fi

printf 'Release version check passed.\n'
