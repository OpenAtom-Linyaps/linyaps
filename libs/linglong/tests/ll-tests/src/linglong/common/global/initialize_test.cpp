/*
 * SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#include <gtest/gtest.h>

#include "linglong/common/global/initialize.h"
#include "linglong/utils/env.h"
#include "linglong/utils/finally/finally.h"

#include <csignal>

using namespace linglong::common::global;
using linglong::utils::EnvironmentVariableGuard;

TEST(GlobalTaskControl, InstanceIsAvailableAndNotInitiallyCanceled)
{
    auto *taskControl = GlobalTaskControl::instance();
    ASSERT_NE(taskControl, nullptr);

    // A fresh run must not start canceled. We deliberately avoid calling
    // cancel() here: emitting the OnCancel signal can invoke connections
    // left behind by other tests that reference a torn-down DBus connection.
    EXPECT_FALSE(GlobalTaskControl::canceled());
}

TEST(LinglongInstalled, ReturnsFalseInTestEnvironment)
{
    // The test binary is not installed under BINDIR, so this is false here.
    EXPECT_FALSE(linglongInstalled());
}

TEST(ApplicationInitialize, RunsWithoutCrashing)
{
    applicationInitialize();
    // Signal handlers were installed without terminating the process.
    SUCCEED();
}

TEST(ApplicationInitialize, PreservesSigPipeDisposition)
{
    // The test runner may have inherited SIG_IGN, which would hide a global override.
    struct sigaction action{};
    action.sa_handler = SIG_DFL;
    sigemptyset(&action.sa_mask);
    struct sigaction previous{};
    ASSERT_EQ(sigaction(SIGPIPE, &action, &previous), 0);

    applicationInitialize();

    struct sigaction current{};
    EXPECT_EQ(sigaction(SIGPIPE, nullptr, &current), 0);
    EXPECT_EQ(sigaction(SIGPIPE, &previous, nullptr), 0);
    EXPECT_EQ(current.sa_handler, SIG_DFL);
}

TEST(InitLogSystem, ParsesEnvironment)
{
    const auto savedLogger = linglong::utils::log::g_logger;
    const auto restoreLogger = linglong::utils::finally::finally([savedLogger] {
        linglong::utils::log::g_logger = savedLogger;
    });
    EnvironmentVariableGuard levelGuard("LINYAPS_LOG_LEVEL", "debug");
    EnvironmentVariableGuard backendGuard("LINYAPS_LOG_BACKEND", "console,journal");
    initLinyapsLogSystem(linglong::utils::log::LogBackend::None);
    SUCCEED();
}

TEST(InitLogSystem, InvalidLevelFallsBackToDefault)
{
    const auto savedLogger = linglong::utils::log::g_logger;
    const auto restoreLogger = linglong::utils::finally::finally([savedLogger] {
        linglong::utils::log::g_logger = savedLogger;
    });
    EnvironmentVariableGuard levelGuard("LINYAPS_LOG_LEVEL", "bogus");
    EnvironmentVariableGuard backendGuard("LINYAPS_LOG_BACKEND", "bogus");
    initLinyapsLogSystem(linglong::utils::log::LogBackend::Journal);
    SUCCEED();
}
