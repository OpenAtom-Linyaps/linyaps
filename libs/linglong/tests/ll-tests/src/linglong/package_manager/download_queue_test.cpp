// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include <gtest/gtest.h>

#include "linglong/package_manager/data_monitor.h"
#include "linglong/package_manager/download_queue.h"
#include "linglong/package_manager/package_task.h"

#include <QCoreApplication>

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <thread>

namespace {
using namespace linglong;
using service::DownloadQueue;
using namespace std::chrono_literals;

class DownloadTask : public service::Task
{
public:
    ~DownloadTask() override { g_object_unref(cancel); }

    GCancellable *cancellable() noexcept override { return cancel; }

    void reportDataProgress(uint64_t total, uint64_t completed) noexcept override
    {
        totalBytes.store(total);
        bytes.store(completed);
        ++progressEvents;
    }

    void stop() { g_cancellable_cancel(cancel); }

    std::atomic<uint64_t> bytes{ 0 };
    std::atomic<uint64_t> totalBytes{ 0 };
    std::atomic<unsigned int> progressEvents{ 0 };

private:
    GCancellable *cancel{ g_cancellable_new() };
};

template <typename Predicate>
bool waitFor(Predicate predicate)
{
    const auto deadline = std::chrono::steady_clock::now() + 3s;
    while (!predicate() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    return predicate();
}

DownloadQueue::Request request(const std::string &commit = "one")
{
    return { "/tmp/download-test",
             { api::types::v1::Repo{ .name = "stable", .url = "https://example.com/repo" },
               package::Reference::parse("main:org.example/1.0.0/x86_64").value() },
             "binary",
             commit };
}

// The gate has a deadline so a failed assertion cannot strand the test's worker threads.
struct FetchGate
{
    utils::error::Result<repo::LayerItem> fetch(service::Task &task,
                                                const DownloadQueue::Request &req)
    {
        LINGLONG_TRACE("controlled download");
        ++started;
        task.reportDataArrived(10);
        waitFor([&] {
            return released || g_cancellable_is_cancelled(task.cancellable());
        });
        if (g_cancellable_is_cancelled(task.cancellable())) {
            ++cancelled;
            return LINGLONG_ERR("physical download cancelled");
        }
        task.reportDataArrived(10);
        if (fail) {
            return LINGLONG_ERR("download failed", 123);
        }
        repo::LayerItem item;
        item.commit = req.commit;
        return item;
    }

    std::atomic<int> started{ 0 };
    std::atomic<int> cancelled{ 0 };
    std::atomic_bool released{ false };
    bool fail{ false };
};

TEST(DownloadQueue, Preserves64BitTrafficFromTheFetcher)
{
    const uint64_t bytes = uint64_t{ 1 } << 34;
    DownloadQueue queue(1,
                        [bytes](service::Task &task, const DownloadQueue::Request &req)
                          -> utils::error::Result<repo::LayerItem> {
                            task.reportDataArrived(bytes);

                            repo::LayerItem item;
                            item.commit = req.commit;
                            return item;
                        });
    DownloadTask task;
    auto acquired = queue.download(task, request());
    ASSERT_TRUE(acquired) << acquired.error().message();
    EXPECT_EQ(task.bytes, bytes);
}

TEST(DownloadQueue, ReportsOnlyChangedCompletionCounters)
{
    for (const uint64_t total : { 0, 100 }) {
        SCOPED_TRACE(total);
        std::atomic<bool> started{ false }, released{ false };
        DownloadQueue queue(
          1,
          [&](service::Task &task,
              const DownloadQueue::Request &req) -> utils::error::Result<repo::LayerItem> {
              LINGLONG_TRACE("download without new traffic");
              started = true;
              if (!waitFor([&] {
                      return released || g_cancellable_is_cancelled(task.cancellable());
                  })
                  || g_cancellable_is_cancelled(task.cancellable())) {
                  return LINGLONG_ERR("download cancelled or timed out");
              }

              repo::LayerItem item;
              item.commit = req.commit;
              return item;
          });
        auto req = request();
        req.estimatedBytes = total;
        DownloadTask task;
        auto downloaded = std::async(std::launch::async, [&] {
            return queue.download(task, req);
        });
        ASSERT_TRUE(waitFor([&] {
            return started && task.progressEvents == 1;
        }));
        EXPECT_EQ(task.bytes, 0);

        std::this_thread::sleep_for(150ms);
        EXPECT_EQ(task.progressEvents, 1);

        released = true;
        ASSERT_TRUE(downloaded.get());
        EXPECT_EQ(task.bytes, total);
        EXPECT_EQ(task.progressEvents, total == 0 ? 1 : 2);
    }
}

TEST(DownloadQueue, TaskEventsRunOnTheWaitingCaller)
{
    DownloadQueue queue(1,
                        [](service::Task &task, const DownloadQueue::Request &req)
                          -> utils::error::Result<repo::LayerItem> {
                            task.reportDataArrived(42);

                            repo::LayerItem item;
                            item.commit = req.commit;
                            return item;
                        });
    service::PackageTask task;
    const auto caller = std::this_thread::get_id();
    uint64_t received = 0;
    unsigned int progressEvents = 0;
    QObject::connect(&task, &service::PackageTask::DataArrived, [&](qulonglong bytes) {
        EXPECT_EQ(std::this_thread::get_id(), caller);
        received += bytes;
    });
    QObject::connect(&task,
                     &service::PackageTask::DataProgressChanged,
                     [&](qulonglong, qulonglong) {
                         EXPECT_EQ(std::this_thread::get_id(), caller);
                         ++progressEvents;
                     });

    auto downloaded = queue.download(task, request());
    ASSERT_TRUE(downloaded) << downloaded.error().message();
    EXPECT_EQ(received, 42);
    EXPECT_GT(progressEvents, 0);
}

TEST(DownloadQueue, SessionKeepsTheFirstRequestPerDownloadInBatchOrder)
{
    auto first = request();
    first.estimatedBytes = 100;
    auto duplicate = first;
    duplicate.estimatedBytes = 200;
    auto differentCommit = request("two");
    auto differentRepository = first;
    differentRepository.source.repo.name = "other";
    auto differentUrl = first;
    differentUrl.source.repo.url = "https://example.com/other";
    auto differentRoot = first;
    differentRoot.root = "/tmp/other-download-test";
    auto sameAlias = first;
    sameAlias.source.repo.name = "renamed";
    sameAlias.source.repo.alias = "stable";
    unsigned int started = 0;
    DownloadQueue queue(1,
                        [&](service::Task &, const DownloadQueue::Request &req)
                          -> utils::error::Result<repo::LayerItem> {
                            ++started;
                            repo::LayerItem item;
                            item.commit = req.commit;
                            return item;
                        });
    DownloadTask task;
    auto session = queue.createSession(task,
                                       { first,
                                         differentCommit,
                                         duplicate,
                                         differentRepository,
                                         differentUrl,
                                         differentRoot,
                                         sameAlias,
                                         first,
                                         differentCommit });
    const auto &requests = session.requests();

    ASSERT_EQ(requests.size(), 5);
    EXPECT_EQ(requests[0].estimatedBytes, 100);
    EXPECT_EQ(requests[1].commit, "two");
    EXPECT_EQ(requests[2].source.repo.name, "other");
    EXPECT_EQ(requests[3].source.repo.url, "https://example.com/other");
    EXPECT_EQ(requests[4].root, "/tmp/other-download-test");
    EXPECT_EQ(task.totalBytes, 400);
    EXPECT_EQ(task.bytes, 0);

    auto downloaded = session.download();
    ASSERT_TRUE(downloaded);
    EXPECT_EQ(downloaded->size(), 5);
    EXPECT_EQ(started, 5);
    EXPECT_EQ(task.bytes, 400);
}

TEST(DownloadQueue, DifferentCommitsDownloadConcurrentlyWithIndependentProgress)
{
    FetchGate gate;
    DownloadQueue queue(2, [&](auto &task, const auto &req) {
        return gate.fetch(task, req);
    });
    DownloadTask firstTask;
    DownloadTask secondTask;
    auto first = std::async(std::launch::async, [&] {
        return queue.download(firstTask, request());
    });
    auto second = std::async(std::launch::async, [&] {
        return queue.download(secondTask, request("two"));
    });
    EXPECT_TRUE(waitFor([&] {
        return gate.started == 2;
    }));
    EXPECT_TRUE(waitFor([&] {
        return firstTask.bytes == 10 && secondTask.bytes == 10;
    }));
    gate.released = true;
    ASSERT_TRUE(first.get());
    ASSERT_TRUE(second.get());
    EXPECT_EQ(firstTask.bytes, 20);
    EXPECT_EQ(secondTask.bytes, 20);
}

TEST(DownloadQueue, CancellingOneSubscriberKeepsSharedDownloadAndOtherProgress)
{
    FetchGate gate;
    DownloadQueue queue(2, [&](auto &task, const auto &req) {
        return gate.fetch(task, req);
    });
    DownloadTask firstTask;
    DownloadTask secondTask;
    auto first = std::async(std::launch::async, [&] {
        return queue.download(firstTask, request());
    });
    EXPECT_TRUE(waitFor([&] {
        return firstTask.bytes == 10;
    }));
    auto second = std::async(std::launch::async, [&] {
        return queue.download(secondTask, request());
    });
    EXPECT_TRUE(waitFor([&] {
        return secondTask.bytes == 10;
    }));
    firstTask.stop();
    auto cancelled = first.get();
    ASSERT_FALSE(cancelled);
    EXPECT_EQ(cancelled.error().code(), static_cast<int>(utils::error::ErrorCode::Canceled));
    EXPECT_EQ(gate.started, 1);
    EXPECT_EQ(gate.cancelled, 0);
    gate.released = true;
    ASSERT_TRUE(second.get());
    EXPECT_EQ(firstTask.bytes, 10);
    EXPECT_EQ(secondTask.bytes, 20);
    EXPECT_EQ(gate.cancelled, 0);
}

TEST(DownloadQueue, LateSubscriberAdoptsTheSharedTotalBeforeAnyTraffic)
{
    std::atomic<int> started{ 0 };
    std::atomic<bool> released{ false };
    DownloadQueue queue(
      1,
      [&](service::Task &task,
          const DownloadQueue::Request &req) -> utils::error::Result<repo::LayerItem> {
          LINGLONG_TRACE("download without initial traffic");
          ++started;
          if (!waitFor([&] {
                  return released || g_cancellable_is_cancelled(task.cancellable());
              })
              || g_cancellable_is_cancelled(task.cancellable())) {
              return LINGLONG_ERR("download cancelled or timed out");
          }
          repo::LayerItem item;
          item.commit = req.commit;
          return item;
      });
    auto firstRequest = request();
    firstRequest.estimatedBytes = 100;
    auto lateRequest = firstRequest;
    lateRequest.estimatedBytes = 200;
    DownloadTask firstTask;
    DownloadTask lateTask;
    auto first = std::async(std::launch::async, [&] {
        return queue.download(firstTask, firstRequest);
    });
    EXPECT_TRUE(waitFor([&] {
        return started == 1;
    }));

    auto late = std::async(std::launch::async, [&] {
        return queue.download(lateTask, lateRequest);
    });
    EXPECT_TRUE(waitFor([&] {
        return lateTask.totalBytes == 100;
    }));
    EXPECT_EQ(lateTask.bytes, 0);
    EXPECT_EQ(started, 1);

    released = true;
    EXPECT_TRUE(first.get());
    EXPECT_TRUE(late.get());
    EXPECT_EQ(firstTask.totalBytes, 100);
    EXPECT_EQ(lateTask.totalBytes, 100);
    EXPECT_EQ(firstTask.bytes, 100);
    EXPECT_EQ(lateTask.bytes, 100);
}

TEST(DownloadQueue, LateSubscriberUsesTheOriginalTotalWithoutReplayingTraffic)
{
    FetchGate gate;
    DownloadQueue queue(1, [&](auto &task, const auto &req) {
        return gate.fetch(task, req);
    });
    auto firstRequest = request();
    firstRequest.estimatedBytes = 100;
    auto lateRequest = firstRequest;
    lateRequest.estimatedBytes = 90;
    service::PackageTask firstTask;
    service::PackageTask lateTask;
    std::atomic<uint64_t> firstReceived{ 0 }, lateReceived{ 0 };
    QObject::connect(&firstTask, &service::PackageTask::DataArrived, [&](qulonglong bytes) {
        firstReceived += bytes;
    });
    QObject::connect(&lateTask, &service::PackageTask::DataArrived, [&](qulonglong bytes) {
        lateReceived += bytes;
    });
    service::DataMonitor firstMonitor(firstTask, [] {
        return "First download";
    });
    service::DataMonitor lateMonitor(lateTask, [] {
        return "Shared download";
    });
    auto firstSession = queue.createSession(firstTask, { firstRequest });
    auto lateSession = queue.createSession(lateTask, { lateRequest });

    auto first = std::async(std::launch::async, [&] {
        return firstSession.download(firstRequest);
    });
    ASSERT_TRUE(waitFor([&] {
        return firstTask.percentage() == 9.9 && firstMonitor.getCurrentSpeed() > 0;
    }));
    auto late = std::async(std::launch::async, [&] {
        return lateSession.download(lateRequest);
    });
    EXPECT_TRUE(waitFor([&] {
        return lateTask.percentage() == 9.9;
    }));
    EXPECT_DOUBLE_EQ(lateMonitor.getCurrentSpeed(), 0);
    EXPECT_EQ(firstReceived, 10);
    EXPECT_EQ(lateReceived, 0);
    EXPECT_EQ(gate.started, 1);

    gate.released = true;
    auto firstResult = first.get();
    auto lateResult = late.get();
    ASSERT_TRUE(firstResult);
    ASSERT_TRUE(lateResult);
    EXPECT_EQ(firstResult->commit, firstRequest.commit);
    EXPECT_EQ(lateResult->commit, firstRequest.commit);
    EXPECT_DOUBLE_EQ(firstTask.percentage(), 99);
    EXPECT_DOUBLE_EQ(lateTask.percentage(), 99);
    firstMonitor.stop();
    lateMonitor.stop();
    EXPECT_DOUBLE_EQ(firstMonitor.getCurrentSpeed(), 0);
    EXPECT_DOUBLE_EQ(lateMonitor.getCurrentSpeed(), 0);
    EXPECT_EQ(firstReceived, 20);
    EXPECT_EQ(lateReceived, 10);
}

TEST(DownloadQueue, OverlappingTasksAggregateOnlyTheirOwnTransfers)
{
    std::atomic<int> startedA{ 0 }, startedB{ 0 }, startedC{ 0 };
    std::atomic<bool> releaseA{ false }, releaseB{ false }, releaseC{ false };
    DownloadQueue queue(
      3,
      [&](service::Task &task,
          const DownloadQueue::Request &req) -> utils::error::Result<repo::LayerItem> {
          LINGLONG_TRACE("controlled overlapping downloads");
          if (req.commit == "A") {
              ++startedA;
          } else if (req.commit == "B") {
              ++startedB;
          } else {
              ++startedC;
          }
          task.reportDataArrived(req.commit == "B" ? 100 : 50);
          const auto &released = req.commit == "A" ? releaseA
            : req.commit == "B"                    ? releaseB
                                                   : releaseC;
          if (!waitFor([&] {
                  return released.load() || g_cancellable_is_cancelled(task.cancellable());
              })
              || g_cancellable_is_cancelled(task.cancellable())) {
              return LINGLONG_ERR("download cancelled or timed out");
          }
          repo::LayerItem item;
          item.commit = req.commit;
          return item;
      });
    auto a = request("A");
    a.estimatedBytes = 100;
    auto b = request("B");
    b.estimatedBytes = 200;
    auto c = request("C");
    c.estimatedBytes = 300;
    auto lateB = b;
    lateB.estimatedBytes = 100;
    service::PackageTask firstTask, secondTask;
    std::atomic<uint64_t> firstReceived{ 0 }, secondReceived{ 0 };
    QObject::connect(&firstTask, &service::PackageTask::DataArrived, [&](qulonglong bytes) {
        firstReceived += bytes;
    });
    QObject::connect(&secondTask, &service::PackageTask::DataArrived, [&](qulonglong bytes) {
        secondReceived += bytes;
    });
    service::DataMonitor firstMonitor(firstTask, [] {
        return "First task";
    });
    service::DataMonitor secondMonitor(secondTask, [] {
        return "Second task";
    });
    auto firstSession = queue.createSession(firstTask, { a, b });
    auto secondSession = queue.createSession(secondTask, { lateB, c });

    auto first = std::async(std::launch::async, [&] {
        return firstSession.download();
    });
    EXPECT_TRUE(waitFor([&] {
        return firstTask.percentage() == 49.5;
    }));
    auto second = std::async(std::launch::async, [&] {
        return secondSession.download();
    });
    EXPECT_TRUE(waitFor([&] {
        return secondTask.percentage() == 29.7;
    }));
    EXPECT_DOUBLE_EQ(firstTask.percentage(), 49.5);
    EXPECT_EQ(firstReceived, 150);
    EXPECT_EQ(secondReceived, 50);
    EXPECT_EQ(startedA, 1);
    EXPECT_EQ(startedB, 1);
    EXPECT_EQ(startedC, 1);

    releaseA = true;
    EXPECT_TRUE(waitFor([&] {
        return firstTask.percentage() == 66;
    }));
    EXPECT_DOUBLE_EQ(secondTask.percentage(), 29.7);
    releaseB = true;
    EXPECT_EQ(first.wait_for(3s), std::future_status::ready);
    EXPECT_TRUE(first.get());
    EXPECT_DOUBLE_EQ(firstTask.percentage(), 99);
    EXPECT_TRUE(waitFor([&] {
        return secondTask.percentage() == 49.5;
    }));
    EXPECT_EQ(second.wait_for(0ms), std::future_status::timeout);

    releaseC = true;
    EXPECT_TRUE(second.get());
    EXPECT_DOUBLE_EQ(secondTask.percentage(), 99);
    EXPECT_EQ(firstReceived, 150);
    EXPECT_EQ(secondReceived, 50);
    firstMonitor.stop();
    secondMonitor.stop();
    EXPECT_DOUBLE_EQ(firstMonitor.getCurrentSpeed(), 0);
    EXPECT_DOUBLE_EQ(secondMonitor.getCurrentSpeed(), 0);
}

TEST(DownloadQueue, LastSubscriberCancelsPhysicalDownloadAndNextRequestCanRetry)
{
    FetchGate gate;
    DownloadQueue queue(1, [&](auto &task, const auto &req) {
        return gate.fetch(task, req);
    });
    DownloadTask firstTask;
    auto first = std::async(std::launch::async, [&] {
        return queue.download(firstTask, request());
    });
    EXPECT_TRUE(waitFor([&] {
        return firstTask.bytes == 10;
    }));
    firstTask.stop();
    EXPECT_FALSE(first.get());
    EXPECT_TRUE(waitFor([&] {
        return gate.cancelled == 1;
    }));
    gate.released = true;
    DownloadTask retry;
    ASSERT_TRUE(queue.download(retry, request()));
    EXPECT_EQ(gate.started, 2);
}

TEST(DownloadQueue, CancellingBatchDiscardsPendingDownloads)
{
    FetchGate gate;
    DownloadQueue queue(1, [&](auto &task, const auto &req) {
        return gate.fetch(task, req);
    });
    DownloadTask task;
    auto batch = std::async(std::launch::async, [&] {
        return queue.download(task, { request("one"), request("two"), request("three") });
    });
    // The session reports progress only after it has subscribed to the entire batch.
    ASSERT_TRUE(waitFor([&] {
        return task.bytes == 10;
    }));
    task.stop();
    auto result = batch.get();
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(), static_cast<int>(utils::error::ErrorCode::Canceled));

    // A fresh request runs behind any work left in the single worker's queue.
    gate.released = true;
    DownloadTask next;
    ASSERT_TRUE(queue.download(next, request("next")));
    EXPECT_EQ(gate.started, 2);
    EXPECT_EQ(gate.cancelled, 1);
}

TEST(DownloadQueue, AbandonedPendingRequestCanBeResubscribedWhilePaused)
{
    FetchGate gate;
    gate.released = true;
    DownloadQueue queue(1, [&](auto &task, const auto &req) {
        return gate.fetch(task, req);
    });
    DownloadTask task;
    DownloadTask retry;
    // The invalid second request makes the session release the first subscription
    // without waiting for a worker. A retry must reach that same error before resume.
    const std::vector<DownloadQueue::Request> batch{ request("one"), request("") };
    auto paused = std::make_unique<DownloadQueue::Pause>(queue);
    ASSERT_FALSE(queue.download(task, batch));
    auto second = std::async(std::launch::async, [&] {
        return queue.download(retry, batch);
    });
    EXPECT_EQ(second.wait_for(1s), std::future_status::ready);
    paused.reset();
    EXPECT_FALSE(second.get());
    ASSERT_TRUE(queue.download(retry, request("one")));
    EXPECT_EQ(gate.started, 1);
}

TEST(DownloadQueue, AlreadyCancelledTaskDoesNotStartADownload)
{
    FetchGate gate;
    DownloadQueue queue(1, [&](auto &task, const auto &req) {
        return gate.fetch(task, req);
    });
    DownloadTask task;
    task.stop();

    auto result = queue.download(task, request());
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(), static_cast<int>(utils::error::ErrorCode::Canceled));
    EXPECT_EQ(gate.started, 0);
}

TEST(DownloadQueue, CancellationDuringProgressReportingIsNotLost)
{
    class CancelOnProgressTask : public DownloadTask
    {
        void reportDataProgress(uint64_t total, uint64_t completed) noexcept override
        {
            DownloadTask::reportDataProgress(total, completed);
            if (completed == 10) {
                stop();
            }
        }
    };

    FetchGate gate;
    DownloadQueue queue(1, [&](auto &task, const auto &req) {
        return gate.fetch(task, req);
    });
    CancelOnProgressTask task;
    auto downloaded = std::async(std::launch::async, [&] {
        return queue.download(task, request());
    });

    EXPECT_EQ(downloaded.wait_for(1s), std::future_status::ready);
    gate.released = true;
    auto result = downloaded.get();
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(), static_cast<int>(utils::error::ErrorCode::Canceled));
}

TEST(DownloadQueue, CancellationWakesSubscriberWaitingForAnAbandonedDownload)
{
    std::atomic<int> started{ 0 };
    std::atomic<bool> cancelling{ false };
    std::promise<void> finish;
    auto finished = finish.get_future().share();
    DownloadQueue queue(1,
                        [&](service::Task &task, const DownloadQueue::Request &)
                          -> utils::error::Result<repo::LayerItem> {
                            LINGLONG_TRACE("wait for cancelled download to exit");
                            ++started;
                            waitFor([&] {
                                return g_cancellable_is_cancelled(task.cancellable());
                            });
                            cancelling = true;
                            // Bound the wait so a failed assertion cannot strand the worker.
                            finished.wait_for(3s);
                            return LINGLONG_ERR("physical download cancelled");
                        });
    DownloadTask firstTask;
    auto first = std::async(std::launch::async, [&] {
        return queue.download(firstTask, request());
    });
    EXPECT_TRUE(waitFor([&] {
        return started == 1;
    }));
    firstTask.stop();
    EXPECT_FALSE(first.get());
    EXPECT_TRUE(waitFor([&] {
        return cancelling.load();
    }));

    DownloadTask secondTask;
    auto second = std::async(std::launch::async, [&] {
        return queue.download(secondTask, request());
    });
    EXPECT_EQ(second.wait_for(100ms), std::future_status::timeout);
    EXPECT_EQ(started, 1);

    secondTask.stop();
    EXPECT_EQ(second.wait_for(1s), std::future_status::ready);
    finish.set_value();
    auto result = second.get();
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(), static_cast<int>(utils::error::ErrorCode::Canceled));
    EXPECT_EQ(started, 1);
}

TEST(DownloadQueue, SharedFailureReachesAllSubscribers)
{
    FetchGate gate;
    gate.fail = true;
    DownloadQueue queue(2, [&](auto &task, const auto &req) {
        return gate.fetch(task, req);
    });
    DownloadTask firstTask;
    DownloadTask secondTask;
    auto other = request();
    other.source.reference.channel = "testing";
    other.module = "runtime";
    auto first = std::async(std::launch::async, [&] {
        return queue.download(firstTask, request());
    });
    EXPECT_TRUE(waitFor([&] {
        return firstTask.bytes == 10;
    }));
    auto second = std::async(std::launch::async, [&] {
        return queue.download(secondTask, other);
    });
    EXPECT_TRUE(waitFor([&] {
        return secondTask.bytes == 10;
    }));
    gate.released = true;
    auto firstResult = first.get();
    auto secondResult = second.get();
    ASSERT_FALSE(firstResult);
    ASSERT_FALSE(secondResult);
    EXPECT_EQ(firstResult.error().code(), 123);
    EXPECT_EQ(secondResult.error().code(), 123);
    EXPECT_NE(
      firstResult.error().message().find("main:org.example/1.0.0/x86_64/binary: download failed"),
      std::string::npos);
    EXPECT_NE(secondResult.error().message().find(
                "testing:org.example/1.0.0/x86_64/runtime: download failed"),
              std::string::npos);
    EXPECT_EQ(gate.started, 1);
}

TEST(DownloadQueue, PauseWaitsForRunningPullAndBlocksNewPullsUntilResume)
{
    FetchGate gate;
    DownloadQueue queue(1, [&](auto &task, const auto &req) {
        return gate.fetch(task, req);
    });
    DownloadTask firstTask;
    auto first = std::async(std::launch::async, [&] {
        return queue.download(firstTask, request());
    });
    EXPECT_TRUE(waitFor([&] {
        return firstTask.bytes == 10;
    }));
    auto pausing = std::async(std::launch::async, [&] {
        return std::make_unique<DownloadQueue::Pause>(queue);
    });
    EXPECT_EQ(pausing.wait_for(50ms), std::future_status::timeout);
    gate.released = true;
    ASSERT_TRUE(first.get());
    ASSERT_EQ(pausing.wait_for(3s), std::future_status::ready);
    auto paused = pausing.get();
    DownloadTask secondTask;
    auto second = std::async(std::launch::async, [&] {
        return queue.download(secondTask, request("two"));
    });
    EXPECT_EQ(second.wait_for(50ms), std::future_status::timeout);
    EXPECT_EQ(gate.started, 1);
    paused.reset();
    ASSERT_TRUE(second.get());
    EXPECT_EQ(gate.started, 2);
}

TEST(DownloadQueue, CompletedResultIsNotTreatedAsDurableCachedContent)
{
    FetchGate gate;
    gate.released = true;
    DownloadQueue queue(1, [&](auto &task, const auto &req) {
        return gate.fetch(task, req);
    });
    DownloadTask task;
    ASSERT_TRUE(queue.download(task, request()));
    {
        auto paused = queue.pause();
        // Prune may remove downloaded objects here. The next request must recheck OSTree.
    }
    ASSERT_TRUE(queue.download(task, request()));
    EXPECT_EQ(gate.started, 2);
}

TEST(DownloadQueue, ShutdownReleasesRunningAndPendingRequests)
{
    FetchGate gate;
    DownloadQueue queue(1, [&](auto &task, const auto &req) {
        return gate.fetch(task, req);
    });
    DownloadTask firstTask;
    DownloadTask secondTask;
    auto first = std::async(std::launch::async, [&] {
        return queue.download(firstTask, request());
    });
    EXPECT_TRUE(waitFor([&] {
        return firstTask.bytes == 10;
    }));
    auto second = std::async(std::launch::async, [&] {
        return queue.download(secondTask, request("two"));
    });
    queue.shutdown();
    EXPECT_FALSE(first.get());
    EXPECT_FALSE(second.get());
    EXPECT_EQ(gate.cancelled, 1);
}

TEST(DownloadQueue, TaskQueueShutdownKeepsPoolAliveUntilItsJobReturns)
{
    int argc = 0;
    QCoreApplication app(argc, nullptr);
    FetchGate gate;
    std::weak_ptr<DownloadQueue> lifetime;
    {
        service::PackageTaskQueue tasks(nullptr);
        auto pool = std::make_shared<DownloadQueue>(1, [&](auto &task, const auto &req) {
            return gate.fetch(task, req);
        });
        lifetime = pool;
        auto created =
          tasks.addPackageTask([pool](service::Task &task) -> utils::error::Result<void> {
              LINGLONG_TRACE("download with shared pool");
              auto result = pool->download(task, request());
              if (!result) {
                  return LINGLONG_ERR(result);
              }
              return LINGLONG_OK;
          });
        ASSERT_TRUE(created);

        pool.reset();
        EXPECT_FALSE(lifetime.expired());
        QCoreApplication::processEvents();
        EXPECT_TRUE(waitFor([&] {
            return gate.started == 1;
        }));

        tasks.cancelAll();
    }

    EXPECT_TRUE(lifetime.expired());
    EXPECT_EQ(gate.cancelled, 1);
}

} // namespace
