#!/usr/bin/env bash

# SPDX-FileCopyrightText: None
#
# SPDX-License-Identifier: LGPL-3.0-or-later

set -eu

source "$1"

# Keep depends completion independent of installed applications and the daemon.
__ll_cli_get_installed_list() {
    echo "org.example.viewer"
}

check_completion() {
    local expected="$1"
    shift
    COMP_WORDS=(ll-cli "$@")
    COMP_CWORD=$#
    if ! _ll_cli_completion || [[ "${COMPREPLY[*]}" != "$expected" ]]; then
        printf 'll-cli %s: expected <%s>, got <%s>\n' "$*" "$expected" "${COMPREPLY[*]}" >&2
        exit 1
    fi
}

check_completion --asc analyze size --sort actual --a
check_completion --sort analyze size --asc --s
check_completion logical analyze size --asc --sort lo
check_completion --asc analyze --json size --sort id --a
check_completion "" analyze size --sort actual --s
check_completion "" analyze size --asc --a
check_completion size analyze si
check_completion org.example.viewer analyze depends org.ex
check_completion "" analyze depends org.example.viewer --a
