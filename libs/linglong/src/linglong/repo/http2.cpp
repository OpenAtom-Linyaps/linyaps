/*
 * SPDX-FileCopyrightText: 2022 - 2026 UnionTech Software Technology Co., Ltd.
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#include "http2.h"

#include <curl/curl.h>

namespace linglong::repo {

bool shouldEnableHttp2(unsigned int versionNum) noexcept
{
    return versionNum >= HTTP2_SAFE_VERSION_NUM;
}

bool curlRuntimeSupportsHttp2() noexcept
{
    const auto *curlInfo = curl_version_info(CURLVERSION_NOW);
    if (curlInfo == nullptr) {
        return false;
    }

    return shouldEnableHttp2(curlInfo->version_num);
}

} // namespace linglong::repo
