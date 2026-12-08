// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "linglong/package_manager/data_monitor.h"
#include "linglong/package_manager/package_task.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

using namespace linglong::service;
using namespace std::chrono_literals;

namespace {
template <typename Predicate>
bool waitFor(Predicate predicate, std::chrono::seconds timeout = 3s)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!predicate() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(10ms);
    }
    return predicate();
}
} // namespace

TEST(DataMonitor, TaskCompletionIsSeparateFromNewTraffic)
{
    PackageTask task;
    std::atomic<int> samples{ 0 };
    DataMonitor monitor(task, [&] {
        ++samples;
        return "Downloading";
    });
    task.reportDataProgress(100, 60);
    EXPECT_DOUBLE_EQ(task.percentage(), 59.4);
    EXPECT_EQ(samples, 0);
    EXPECT_DOUBLE_EQ(monitor.getCurrentSpeed(), 0);

    task.reportDataArrived(20);
    EXPECT_DOUBLE_EQ(task.percentage(), 59.4);
    task.reportDataProgress(100, 80);
    EXPECT_DOUBLE_EQ(task.percentage(), 79.2);
    EXPECT_TRUE(waitFor([&] {
        return monitor.getCurrentSpeed() > 0;
    }));
    monitor.stop();
    EXPECT_DOUBLE_EQ(monitor.getCurrentSpeed(), 0);
}

TEST(DataMonitor, RawTrafficStillSupportsDirectDownloads)
{
    PackageTask task;
    DataMonitor monitor(task, [] {
        return "Downloading";
    });
    task.reportDataArrived(uint64_t{ 1 } << 34);
    ASSERT_TRUE(waitFor([&] {
        return monitor.getCurrentSpeed() > 0 && task.Task::message().find("Downloading [") == 0;
    }));
    EXPECT_DOUBLE_EQ(task.percentage(), 0);
    EXPECT_THAT(task.Task::message(), testing::StartsWith("Downloading ["));
    const auto before = std::chrono::steady_clock::now();
    monitor.stop();
    EXPECT_LT(std::chrono::steady_clock::now() - before, 1s);
    monitor.stop();
}

TEST(DataMonitor, SpeedDecaysWithoutNewTraffic)
{
    PackageTask task;
    DataMonitor monitor(task, [] {
        return "Downloading";
    });
    task.reportDataArrived(1024);
    ASSERT_TRUE(waitFor([&] {
        return monitor.getCurrentSpeed() > 0;
    }));
    EXPECT_TRUE(waitFor(
      [&] {
          return monitor.getCurrentSpeed() == 0;
      },
      7s));
}

TEST(DataMonitor, ConfiguredRangeAndIntervalControlSampling)
{
    using Clock = std::chrono::steady_clock;
    PackageTask task;
    std::mutex mutex;
    std::condition_variable sampled;
    std::vector<std::pair<Clock::time_point, double>> samples;
    DataMonitor monitor(
      task,
      [&] {
          std::lock_guard lock(mutex);
          samples.emplace_back(Clock::now(), monitor.getCurrentSpeed());
          sampled.notify_all();
          return "Downloading";
      },
      1,
      2);

    const auto started = Clock::now();
    task.reportDataArrived(1024);
    bool receivedSamples;
    {
        std::unique_lock lock(mutex);
        receivedSamples = sampled.wait_for(lock, 6s, [&] {
            return samples.size() >= 2;
        });
    }
    const auto stopping = Clock::now();
    monitor.stop();
    EXPECT_LT(Clock::now() - stopping, 1s);

    ASSERT_TRUE(receivedSamples);
    EXPECT_GE(samples[0].first - started, 2s);
    EXPECT_GT(samples[0].second, 0);
    EXPECT_GE(samples[1].first - samples[0].first, 2s);
    EXPECT_DOUBLE_EQ(samples[1].second, 0);
}

TEST(DataMonitor, CompletionStopsAt99UntilTheOperationSucceeds)
{
    PackageTask task;
    DataMonitor monitor(task, [] {
        return "Downloading";
    });
    task.reportDataProgress(100, 25);
    EXPECT_DOUBLE_EQ(task.percentage(), 24.75);
    task.reportDataArrived(100);
    EXPECT_DOUBLE_EQ(task.percentage(), 24.75);
    task.reportDataProgress(100, 200);
    EXPECT_DOUBLE_EQ(task.percentage(), 99);
    ASSERT_TRUE(waitFor([&] {
        return monitor.getCurrentSpeed() > 0;
    }));
    EXPECT_FALSE(task.isTaskDone());
    monitor.stop();
    EXPECT_DOUBLE_EQ(monitor.getCurrentSpeed(), 0);
    task.updateProgress(100);
    EXPECT_DOUBLE_EQ(task.percentage(), 100);
}

TEST(DataMonitor, StoppingDisconnectsBothNotificationsAndPreservesLaterMessages)
{
    PackageTask task;
    DataMonitor monitor(task, [] {
        return "Downloading";
    });
    task.reportDataProgress(100, 20);
    EXPECT_DOUBLE_EQ(task.percentage(), 19.8);
    monitor.stop();
    task.updateStateMessage("Deploying");
    task.reportDataProgress(100, 70);
    task.reportDataArrived(50);
    EXPECT_DOUBLE_EQ(task.percentage(), 19.8);
    EXPECT_EQ(task.Task::message(), "Deploying");
}

TEST(DataMonitor, DataTaskCanUpdateAContainerStage)
{
    PackageTask task;
    task.updateProgress(25);
    TaskContainer stages(task, { 40, 35 });
    auto &dependency = stages.next();
    DataMonitor monitor(task, dependency, [] {
        return "Installing dependency";
    });
    dependency.reportDataArrived(20);
    EXPECT_DOUBLE_EQ(task.percentage(), 25);
    dependency.reportDataProgress(100, 50);
    EXPECT_DOUBLE_EQ(dependency.percentage(), 49.5);
    EXPECT_NEAR(task.percentage(), 44.8, 0.001);
    dependency.reportDataProgress(100, 100);
    EXPECT_NEAR(task.percentage(), 64.6, 0.001);
    monitor.stop();
    dependency.updateProgress(100);
    stages.next().updateProgress(100);
    EXPECT_DOUBLE_EQ(task.percentage(), 100);
}

TEST(DataMonitor, NoTrafficDoesNotStartSampling)
{
    PackageTask task;
    task.updateStateMessage("Activating local modules");
    std::atomic<int> samples{ 0 };
    DataMonitor monitor(task, [&] {
        ++samples;
        return "Installing";
    });
    task.reportDataProgress(100, 60);
    monitor.stop();
    EXPECT_EQ(samples, 0);
    EXPECT_DOUBLE_EQ(task.percentage(), 59.4);
    EXPECT_EQ(task.Task::message(), "Activating local modules");
}
