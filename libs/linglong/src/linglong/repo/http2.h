/*
 * SPDX-FileCopyrightText: 2022 - 2026 UnionTech Software Technology Co., Ltd.
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#pragma once

namespace linglong::repo {

// libcurl 8.4.0 is the first release shipping the fix for the HTTP/2
// GOAWAY retry issue (https://github.com/curl/curl/issues/11859).
constexpr unsigned int HTTP2_SAFE_VERSION_NUM = 0x080400u;

// Decides whether HTTP/2 should be enabled based on the libcurl version_num.
bool shouldEnableHttp2(unsigned int versionNum) noexcept;

// Reads the runtime libcurl version; returns false on detection failure.
bool curlRuntimeSupportsHttp2() noexcept;

} // namespace linglong::repo
