/*
 * SPDX-FileCopyrightText: 2023 - 2026 UnionTech Software Technology Co., Ltd.
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#include <gtest/gtest.h>

#include "linglong/repo/http2.h"

namespace linglong::repo::test {

using linglong::repo::HTTP2_SAFE_VERSION_NUM;
using linglong::repo::shouldEnableHttp2;

TEST(Http2Test, ShouldEnableHttp2RejectsVersionsBelowThreshold)
{
    EXPECT_FALSE(shouldEnableHttp2(0x000000u));
    EXPECT_FALSE(shouldEnableHttp2(0x020000u));
    EXPECT_FALSE(shouldEnableHttp2(0x070600u));
    EXPECT_FALSE(shouldEnableHttp2(0x080300u));
    EXPECT_FALSE(shouldEnableHttp2(HTTP2_SAFE_VERSION_NUM - 1u));
}

TEST(Http2Test, ShouldEnableHttp2AcceptsThresholdAndAbove)
{
    EXPECT_TRUE(shouldEnableHttp2(HTTP2_SAFE_VERSION_NUM));
    EXPECT_TRUE(shouldEnableHttp2(0x080401u));
    EXPECT_TRUE(shouldEnableHttp2(0x080B00u));
    EXPECT_TRUE(shouldEnableHttp2(0x090000u));
    EXPECT_TRUE(shouldEnableHttp2(0xFFFFFFFFu));
}

} // namespace linglong::repo::test
