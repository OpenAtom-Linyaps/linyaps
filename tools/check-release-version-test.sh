#!/usr/bin/env bash

# SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
#
# SPDX-License-Identifier: LGPL-3.0-or-later

set -Eeuo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
CHECK_SCRIPT="${SCRIPT_DIR}/check-release-version.sh"
TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"' EXIT

FAILURES=0

fail() {
    printf 'FAIL: %s\n' "$*" >&2
    FAILURES=$((FAILURES + 1))
}

pass() {
    printf 'PASS: %s\n' "$*"
}

write_cmake() {
    local path="$1"
    local version="$2"
    local release="$3"
    cat > "$path" <<EOF
cmake_minimum_required(VERSION 3.14.0)

project(
  linglong
  VERSION ${version}
  LANGUAGES CXX C)

set(LINGLONG_RELEASE
    ${release}
    CACHE BOOL "Build a release version of the project.")
EOF
}

run_check() {
    local name="$1"
    local expected_status="$2"
    local stdout_file="$3"
    local stderr_file="$4"
    shift 4

    set +e
    "$@" > "$stdout_file" 2> "$stderr_file"
    local status=$?
    set -e

    if [[ "$expected_status" == "success" && "$status" -eq 0 ]]; then
        pass "$name"
    elif [[ "$expected_status" == "failure" && "$status" -ne 0 ]]; then
        pass "$name"
    else
        fail "$name (exit $status)"
        cat "$stdout_file" "$stderr_file" >&2
    fi
}

assert_contains() {
    local file="$1"
    local pattern="$2"
    local message="$3"
    if ! grep -q -- "$pattern" "$file"; then
        fail "$message"
        cat "$file" >&2
    fi
}

assert_not_contains() {
    local file="$1"
    local pattern="$2"
    local message="$3"
    if grep -q -- "$pattern" "$file"; then
        fail "$message"
        cat "$file" >&2
    fi
}

SUCCESS_CMAKE="$TMP_DIR/CMakeLists.success.txt"
write_cmake "$SUCCESS_CMAKE" 1.14.7 ON
run_check "matching version and release flag" success \
    "$TMP_DIR/success.out" "$TMP_DIR/success.err" \
    bash "$CHECK_SCRIPT" 1.14.7 "$SUCCESS_CMAKE"
assert_contains "$TMP_DIR/success.out" '^Release version: 1.14.7$' \
    "success output should include the expected release version"
assert_contains "$TMP_DIR/success.out" '^CMAKE_VERSION: 1.14.7$' \
    "success output should include CMAKE_VERSION"
assert_contains "$TMP_DIR/success.out" '^LINGLONG_RELEASE: ON$' \
    "success output should include LINGLONG_RELEASE"

MISMATCH_CMAKE="$TMP_DIR/CMakeLists.mismatch.txt"
write_cmake "$MISMATCH_CMAKE" 1.14.4 ON
run_check "mismatched version" failure \
    "$TMP_DIR/mismatch.out" "$TMP_DIR/mismatch.err" \
    bash "$CHECK_SCRIPT" 1.14.5 "$MISMATCH_CMAKE"
assert_contains "$TMP_DIR/mismatch.out" '^Release version: 1.14.5$' \
    "mismatch output should include the expected release version"
assert_contains "$TMP_DIR/mismatch.out" '^CMAKE_VERSION: 1.14.4$' \
    "mismatch output should include the actual CMAKE_VERSION"
assert_contains "$TMP_DIR/mismatch.err" 'does not match' \
    "mismatch error should be written to stderr"

OFF_CMAKE="$TMP_DIR/CMakeLists.off.txt"
write_cmake "$OFF_CMAKE" 1.14.7 OFF
run_check "LINGLONG_RELEASE OFF" failure \
    "$TMP_DIR/off.out" "$TMP_DIR/off.err" \
    bash "$CHECK_SCRIPT" 1.14.7 "$OFF_CMAKE"
assert_contains "$TMP_DIR/off.out" '^LINGLONG_RELEASE: OFF$' \
    "OFF output should include LINGLONG_RELEASE"
assert_contains "$TMP_DIR/off.err" 'LINGLONG_RELEASE must be ON' \
    "OFF error should be written to stderr"

run_check "invalid expected version" failure \
    "$TMP_DIR/invalid-expected.out" "$TMP_DIR/invalid-expected.err" \
    bash "$CHECK_SCRIPT" 1.14 "$SUCCESS_CMAKE"
assert_contains "$TMP_DIR/invalid-expected.out" '^Release version: 1.14$' \
    "invalid expected version should still be logged"
assert_contains "$TMP_DIR/invalid-expected.err" 'Invalid release version' \
    "invalid expected version error should be written to stderr"

MISSING_FILE="$TMP_DIR/missing/CMakeLists.txt"
run_check "missing CMakeLists file" failure \
    "$TMP_DIR/missing-file.out" "$TMP_DIR/missing-file.err" \
    bash "$CHECK_SCRIPT" 1.14.7 "$MISSING_FILE"
assert_contains "$TMP_DIR/missing-file.out" '^CMAKE_VERSION: missing$' \
    "missing file should report missing CMAKE_VERSION"
assert_contains "$TMP_DIR/missing-file.out" '^LINGLONG_RELEASE: missing$' \
    "missing file should report missing LINGLONG_RELEASE"
assert_contains "$TMP_DIR/missing-file.err" 'CMakeLists file is missing or unreadable' \
    "missing file error should be written to stderr"

NO_VERSION_CMAKE="$TMP_DIR/CMakeLists.no-version.txt"
cat > "$NO_VERSION_CMAKE" <<'EOF'
cmake_minimum_required(VERSION 3.14.0)

project(
  linglong
  LANGUAGES CXX C)

set(LINGLONG_RELEASE
    ON
    CACHE BOOL "Build a release version of the project.")
EOF
run_check "missing VERSION field" failure \
    "$TMP_DIR/no-version.out" "$TMP_DIR/no-version.err" \
    bash "$CHECK_SCRIPT" 1.14.7 "$NO_VERSION_CMAKE"
assert_contains "$TMP_DIR/no-version.out" '^CMAKE_VERSION: missing$' \
    "missing VERSION field should report missing CMAKE_VERSION"
assert_not_contains "$TMP_DIR/no-version.out" '^CMAKE_VERSION: [0-9]' \
    "missing VERSION field should not invent a CMAKE_VERSION"
assert_contains "$TMP_DIR/no-version.err" 'CMake VERSION is missing or invalid' \
    "missing VERSION field error should be written to stderr"

INVALID_CMAKE_VERSION="$TMP_DIR/CMakeLists.invalid-version.txt"
write_cmake "$INVALID_CMAKE_VERSION" 1.14 ON
run_check "invalid CMake VERSION" failure \
    "$TMP_DIR/invalid-cmake.out" "$TMP_DIR/invalid-cmake.err" \
    bash "$CHECK_SCRIPT" 1.14.7 "$INVALID_CMAKE_VERSION"
assert_contains "$TMP_DIR/invalid-cmake.out" '^CMAKE_VERSION: 1.14$' \
    "invalid CMake VERSION should be logged"
assert_contains "$TMP_DIR/invalid-cmake.err" 'CMake VERSION is missing or invalid' \
    "invalid CMake VERSION error should be written to stderr"

NO_RELEASE_CMAKE="$TMP_DIR/CMakeLists.no-release.txt"
cat > "$NO_RELEASE_CMAKE" <<'EOF'
cmake_minimum_required(VERSION 3.14.0)

project(
  linglong
  VERSION 1.14.7
  LANGUAGES CXX C)
EOF
run_check "missing LINGLONG_RELEASE" failure \
    "$TMP_DIR/no-release.out" "$TMP_DIR/no-release.err" \
    bash "$CHECK_SCRIPT" 1.14.7 "$NO_RELEASE_CMAKE"
assert_contains "$TMP_DIR/no-release.out" '^LINGLONG_RELEASE: missing$' \
    "missing LINGLONG_RELEASE should be logged"
assert_contains "$TMP_DIR/no-release.err" 'LINGLONG_RELEASE must be ON' \
    "missing LINGLONG_RELEASE error should be written to stderr"

if [[ "$FAILURES" -ne 0 ]]; then
    printf '%d check(s) failed.\n' "$FAILURES" >&2
    exit 1
fi

printf 'All release version checks passed.\n'
