/*
 * SPDX-FileCopyrightText: 2025 - 2026 UnionTech Software Technology Co., Ltd.
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "../../common/tempdir.h"
#include "linglong/adaptors/package_manager/package_manager1.h"
#include "linglong/api/types/v1/Generators.hpp"
#include "linglong/common/serialize/json.h"
#include "linglong/package_manager/package_manager.h"
#include "linglong/package_manager/package_task.h"
#include "linglong/repo/ostree_repo.h"
#include "linglong/utils/finally/finally.h"
#include "linglong/utils/log/log.h"

#include <QCoreApplication>
#include <QDBusMetaType>
#include <QDBusPendingCall>
#include <QDBusServer>
#include <QObject>
#include <QPointer>
#include <QVariantMap>

#include <array>
#include <atomic>
#include <future>
#include <memory>
#include <thread>
#include <vector>

namespace {

using namespace linglong::service;
using ::testing::_;

template <typename Predicate>
bool processEventsUntil(Predicate &&predicate,
                        std::chrono::milliseconds timeout = std::chrono::seconds(1))
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!predicate() && std::chrono::steady_clock::now() < deadline) {
        QCoreApplication::processEvents();
        std::this_thread::yield();
    }
    return predicate();
}

TEST(PackageTask, emitsTypedEventsAndFinishesOnce)
{
    int argc = 0;
    QCoreApplication app(argc, nullptr);
    PackageTaskQueue queue(nullptr);
    std::vector<std::pair<QString, QVariantMap>> events;
    std::vector<QVariantMap> results;
    auto ret = queue.addPackageTask([](Task &task) -> linglong::utils::error::Result<void> {
        task.updateProgress(25, "downloading");
        task.updateStateMessage("verifying");
        task.sendMessage("a standalone message");
        task.updateState(linglong::api::types::v1::State::Processing, "processing");
        task.updateState(linglong::api::types::v1::State::Succeed, "succeeded");
        task.updateState(linglong::api::types::v1::State::Succeed, "still succeeded");
        return LINGLONG_OK;
    });
    ASSERT_TRUE(ret);
    auto &task = ret->get();
    QObject::connect(&task,
                     &PackageTask::TaskEvent,
                     [&events](const QString &event, const QVariantMap &data) {
                         events.emplace_back(event, data);
                     });
    QObject::connect(&task, &PackageTask::TaskFinished, [&results](const QVariantMap &result) {
        results.push_back(result);
    });

    ASSERT_TRUE(processEventsUntil([&results]() {
        return !results.empty();
    }));

    ASSERT_EQ(events.size(), 5U);
    EXPECT_EQ(events[0].first, QStringLiteral("state"));
    auto state = linglong::common::serialize::fromQVariantMap<linglong::api::types::v1::TaskState>(
      events[0].second);
    ASSERT_TRUE(state);
    EXPECT_EQ(state->state, linglong::api::types::v1::State::Queued);
    EXPECT_DOUBLE_EQ(state->progress, 25);
    EXPECT_EQ(state->message, "downloading");

    EXPECT_EQ(events[1].first, QStringLiteral("state"));
    state = linglong::common::serialize::fromQVariantMap<linglong::api::types::v1::TaskState>(
      events[1].second);
    ASSERT_TRUE(state);
    EXPECT_EQ(state->state, linglong::api::types::v1::State::Queued);
    EXPECT_DOUBLE_EQ(state->progress, 25);
    EXPECT_EQ(state->message, "verifying");

    EXPECT_EQ(events[2].first, QStringLiteral("message"));
    EXPECT_EQ(events[2].second.value(QStringLiteral("message")).toString(),
              QStringLiteral("a standalone message"));

    EXPECT_EQ(events[3].first, QStringLiteral("state"));
    state = linglong::common::serialize::fromQVariantMap<linglong::api::types::v1::TaskState>(
      events[3].second);
    ASSERT_TRUE(state);
    EXPECT_EQ(state->state, linglong::api::types::v1::State::Processing);
    EXPECT_DOUBLE_EQ(state->progress, 25);
    EXPECT_EQ(state->message, "processing");

    ASSERT_EQ(results.size(), 1U);
    EXPECT_FALSE(results[0].contains(QStringLiteral("state")));
    EXPECT_TRUE(results[0].value(QStringLiteral("type")).toString().isEmpty());
    EXPECT_EQ(results[0].value(QStringLiteral("code")).toInt(),
              static_cast<int>(linglong::utils::error::ErrorCode::Success));
    EXPECT_EQ(results[0].value(QStringLiteral("message")).toString(), QStringLiteral("succeeded"));
}

TEST(PackageTask, acceptsOnlyTheActiveInteractionReply)
{
    PackageTask task;
    task.setState(linglong::api::types::v1::State::Processing);
    QString requestId;
    QObject::connect(
      &task,
      &PackageTask::RequestInteraction,
      [&](const QString &interactionId, int, const QVariantMap &) {
          requestId = interactionId;
          task.ReplyInteraction(QStringLiteral("stale-interaction"),
                                linglong::common::serialize::toQVariantMap(
                                  linglong::api::types::v1::InteractionReply{ .action = "yes" }));
          task.ReplyInteraction(interactionId,
                                linglong::common::serialize::toQVariantMap(
                                  linglong::api::types::v1::InteractionReply{ .action = "yes" }));
      });

    EXPECT_TRUE(task.requestInteraction(
      linglong::api::types::v1::InteractionMessageType::Upgrade,
      linglong::api::types::v1::PackageManager1RequestInteractionAdditionalMessage{}));
    EXPECT_FALSE(requestId.isEmpty());
    EXPECT_EQ(task.state(), linglong::api::types::v1::State::Processing);
}

TEST(PackageTask, rejectsInteractionWithoutChangingTaskState)
{
    PackageTask task;
    task.setState(linglong::api::types::v1::State::Processing);
    QObject::connect(&task,
                     &PackageTask::RequestInteraction,
                     [&](const QString &interactionId, int, const QVariantMap &) {
                         task.ReplyInteraction(
                           interactionId,
                           linglong::common::serialize::toQVariantMap(
                             linglong::api::types::v1::InteractionReply{ .action = "no" }));
                     });

    EXPECT_FALSE(task.requestInteraction(
      linglong::api::types::v1::InteractionMessageType::Upgrade,
      linglong::api::types::v1::PackageManager1RequestInteractionAdditionalMessage{}));
    EXPECT_EQ(task.state(), linglong::api::types::v1::State::Processing);
}

TEST(PackageTask, cancelReleasesPendingInteraction)
{
    PackageTask task;
    task.setState(linglong::api::types::v1::State::Processing);
    std::promise<void> requested;
    QObject::connect(&task,
                     &PackageTask::RequestInteraction,
                     [&](const QString &, int, const QVariantMap &) {
                         requested.set_value();
                     });

    auto interaction = std::async(std::launch::async, [&task]() {
        return task.requestInteraction(
          linglong::api::types::v1::InteractionMessageType::Upgrade,
          linglong::api::types::v1::PackageManager1RequestInteractionAdditionalMessage{});
    });
    EXPECT_EQ(requested.get_future().wait_for(std::chrono::seconds(1)), std::future_status::ready);

    task.Cancel();

    EXPECT_EQ(interaction.wait_for(std::chrono::seconds(1)), std::future_status::ready);
    EXPECT_FALSE(interaction.get());
    EXPECT_EQ(task.state(), linglong::api::types::v1::State::Canceled);
}

TEST(PackageTask, callerDisconnectReleasesPendingInteraction)
{
    PackageTask task;
    task.setState(linglong::api::types::v1::State::Processing);
    std::promise<void> requested;
    QObject::connect(&task,
                     &PackageTask::RequestInteraction,
                     [&](const QString &, int, const QVariantMap &) {
                         requested.set_value();
                     });

    auto interaction = std::async(std::launch::async, [&task]() {
        return task.requestInteraction(
          linglong::api::types::v1::InteractionMessageType::Upgrade,
          linglong::api::types::v1::PackageManager1RequestInteractionAdditionalMessage{});
    });
    EXPECT_EQ(requested.get_future().wait_for(std::chrono::seconds(1)), std::future_status::ready);

    ASSERT_TRUE(QMetaObject::invokeMethod(&task, "onCallerDisconnected", Qt::DirectConnection));

    EXPECT_EQ(interaction.wait_for(std::chrono::seconds(1)), std::future_status::ready);
    EXPECT_FALSE(interaction.get());
    EXPECT_EQ(task.state(), linglong::api::types::v1::State::Processing);
}

TEST(PackageTask, startIsIdempotent)
{
    PackageTask task;
    task.setState(linglong::api::types::v1::State::Pending);
    int starts = 0;
    QObject::connect(&task, &PackageTask::startRequested, [&starts]() {
        starts++;
    });

    task.Start();
    task.Start();

    EXPECT_EQ(task.state(), linglong::api::types::v1::State::Queued);
    EXPECT_EQ(starts, 1);
}

TEST(PackageTask, emitsConcreteResultSelectedByType)
{
    int argc = 0;
    QCoreApplication app(argc, nullptr);
    PackageTaskQueue queue(nullptr);
    QVariantMap result;
    auto ret = queue.addPackageTask([](Task &task) -> linglong::utils::error::Result<void> {
        auto &packageTask = dynamic_cast<PackageTask &>(task);
        packageTask.setResult({ { QStringLiteral("type"), QStringLiteral("ExampleResult") },
                                { QStringLiteral("value"), 42 } });
        task.updateState(linglong::api::types::v1::State::Succeed, "succeeded");
        return LINGLONG_OK;
    });
    ASSERT_TRUE(ret);
    auto &task = ret->get();
    QObject::connect(&task, &PackageTask::TaskFinished, [&result](const QVariantMap &value) {
        result = value;
    });

    ASSERT_TRUE(processEventsUntil([&result]() {
        return !result.empty();
    }));

    EXPECT_EQ(result.value(QStringLiteral("type")).toString(), QStringLiteral("ExampleResult"));
    EXPECT_EQ(result.value(QStringLiteral("value")).toInt(), 42);
    EXPECT_FALSE(result.contains(QStringLiteral("state")));
}

TEST(PackageTask, canceledTaskIgnoresConcreteResult)
{
    int argc = 0;
    QCoreApplication app(argc, nullptr);
    PackageTaskQueue queue(nullptr);
    QVariantMap result;
    auto ret = queue.addPackageTask([](Task &) -> linglong::utils::error::Result<void> {
        return LINGLONG_OK;
    });
    ASSERT_TRUE(ret);
    auto &task = ret->get();
    task.setState(linglong::api::types::v1::State::Pending);
    task.setResult({ { QStringLiteral("type"), QStringLiteral("ExampleResult") },
                     { QStringLiteral("value"), 42 } });
    QObject::connect(&task, &PackageTask::TaskFinished, [&result](const QVariantMap &value) {
        result = value;
    });

    task.Cancel();
    ASSERT_TRUE(processEventsUntil([&result]() {
        return !result.empty();
    }));

    EXPECT_EQ(result.value(QStringLiteral("code")).toInt(),
              static_cast<int>(linglong::utils::error::ErrorCode::Canceled));
    EXPECT_FALSE(result.contains(QStringLiteral("value")));
}

TEST(PackageTask, successfulJobCompletesTask)
{
    int argc = 0;
    QCoreApplication app(argc, nullptr);
    PackageTaskQueue queue(nullptr);
    QVariantMap result;
    auto ret = queue.addPackageTask([](Task &) -> linglong::utils::error::Result<void> {
        return LINGLONG_OK;
    });
    ASSERT_TRUE(ret);
    auto &task = ret->get();
    QObject::connect(&task, &PackageTask::TaskFinished, [&result](const QVariantMap &value) {
        result = value;
    });

    ASSERT_TRUE(processEventsUntil([&result]() {
        return !result.empty();
    }));

    EXPECT_EQ(result.value(QStringLiteral("code")).toInt(), 0);
    EXPECT_EQ(result.value(QStringLiteral("message")).toString(), QStringLiteral("Task complete"));
}

TEST(PackageTask, cancelBeforeStartFinishes)
{
    int argc = 0;
    QCoreApplication app(argc, nullptr);
    PackageTaskQueue queue(nullptr);
    auto ret = queue.addPackageTask([](Task &) -> linglong::utils::error::Result<void> {
        return LINGLONG_OK;
    });
    ASSERT_TRUE(ret);
    auto &task = ret->get();
    task.setState(linglong::api::types::v1::State::Pending);
    QStringList sequence;
    QObject::connect(&task,
                     &PackageTask::TaskEvent,
                     [&sequence](const QString &event, const QVariantMap &) {
                         sequence.push_back(event);
                     });
    QObject::connect(&task, &PackageTask::TaskFinished, [&sequence](const QVariantMap &) {
        sequence.push_back(QStringLiteral("finished"));
    });
    task.Cancel();

    ASSERT_TRUE(processEventsUntil([&sequence]() {
        return sequence.contains(QStringLiteral("finished"));
    }));
    EXPECT_EQ(sequence, QStringList({ QStringLiteral("state"), QStringLiteral("finished") }));
}

TEST(PackageTask, cancelWhileRunningFinishesAfterJobReturns)
{
    int argc = 0;
    QCoreApplication app(argc, nullptr);
    PackageTaskQueue queue(nullptr);
    std::promise<void> started;
    auto startedFuture = started.get_future();
    std::promise<void> release;
    auto releaseFuture = release.get_future();
    std::atomic_bool jobReturned{ false };
    auto ret = queue.addPackageTask([&](Task &) -> linglong::utils::error::Result<void> {
        started.set_value();
        releaseFuture.wait();
        jobReturned = true;
        return LINGLONG_OK;
    });
    ASSERT_TRUE(ret);
    auto &task = ret->get();

    std::promise<void> finished;
    auto finishedFuture = finished.get_future();
    QObject::connect(&task, &PackageTask::TaskFinished, [&](const QVariantMap &) {
        EXPECT_TRUE(jobReturned);
        finished.set_value();
    });

    QCoreApplication::processEvents();
    ASSERT_EQ(startedFuture.wait_for(std::chrono::seconds(1)), std::future_status::ready);

    task.Cancel();

    EXPECT_EQ(finishedFuture.wait_for(std::chrono::milliseconds(0)), std::future_status::timeout);

    release.set_value();
    EXPECT_TRUE(processEventsUntil([&finishedFuture]() {
        return finishedFuture.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready;
    }));
}

TEST(TaskQueue, defersDiscardUntilCancelReturns)
{
    int argc = 0;
    QCoreApplication app(argc, nullptr);

    PackageTaskQueue queue(nullptr);
    auto ret = queue.addPackageTask([](Task &) -> linglong::utils::error::Result<void> {
        return LINGLONG_OK;
    });
    ASSERT_TRUE(ret);

    auto &task = ret->get();
    const auto taskID = task.taskID();
    QPointer<PackageTask> taskPointer{ &task };
    task.setState(linglong::api::types::v1::State::Pending);

    task.Cancel();

    EXPECT_FALSE(taskPointer.isNull());
    EXPECT_TRUE(queue.getTask(taskID));

    QCoreApplication::processEvents();

    EXPECT_TRUE(taskPointer.isNull());
    EXPECT_FALSE(queue.getTask(taskID));
}

TEST(TaskQueue, addTask)
{
    int argc = 0;
    QCoreApplication app(argc, nullptr);

    PackageTaskQueue queue(nullptr);
    std::promise<void> jobBlocked;
    auto jobBlockedFuture = jobBlocked.get_future();
    std::promise<void> release;
    auto releaseFuture = release.get_future();
    auto ret = queue.addTask([&](Task &task) -> linglong::utils::error::Result<void> {
        task.updateState(linglong::api::types::v1::State::Succeed, "succeeded");
        jobBlocked.set_value();
        releaseFuture.wait();
        return LINGLONG_OK;
    });
    ASSERT_TRUE(ret);
    const auto taskID = ret->get().taskID();

    QCoreApplication::processEvents();
    ASSERT_EQ(jobBlockedFuture.wait_for(std::chrono::seconds(1)), std::future_status::ready);

    auto task = queue.getTask(taskID);
    ASSERT_TRUE(task);
    EXPECT_EQ(task->get().state(), linglong::api::types::v1::State::Succeed);
    EXPECT_EQ(task->get().message(), "succeeded");

    release.set_value();

    ASSERT_TRUE(processEventsUntil([&queue, &taskID]() {
        return !queue.getTask(taskID);
    }));
}

TEST(TaskQueue, joinTask)
{
    int argc = 0;
    QCoreApplication app(argc, nullptr);

    int called = 0;
    {
        PackageTaskQueue queue(nullptr);
        auto ret =
          queue.addTask([&app, &called](Task &task) -> linglong::utils::error::Result<void> {
              called++;
              // quit application, so next task will not be run
              app.quit();

              std::this_thread::sleep_for(std::chrono::seconds(1));

              task.updateState(linglong::api::types::v1::State::Succeed, "succeeded");
              return LINGLONG_OK;
          });
        EXPECT_TRUE(ret);

        ret = queue.addTask([&called](Task &task) -> linglong::utils::error::Result<void> {
            called++;
            task.updateState(linglong::api::types::v1::State::Succeed, "succeeded");
            return LINGLONG_OK;
        });
        EXPECT_TRUE(ret);
        app.exec();
    }

    EXPECT_EQ(called, 1);
}

class SerializedAccessRepo : public linglong::repo::OSTreeRepo
{
public:
    explicit SerializedAccessRepo(const std::filesystem::path &root)
        : OSTreeRepo(root)
    {
    }

    using OSTreeRepo::createNew;
    std::function<void()> onList;
    mutable std::promise<std::string> searchedURL;
    std::thread::id mainThread{ std::this_thread::get_id() };

    linglong::utils::error::Result<void> reloadCache() noexcept override
    {
        EXPECT_NE(std::this_thread::get_id(), mainThread);
        return OSTreeRepo::reloadCache();
    }

    linglong::utils::error::Result<std::vector<linglong::api::types::v1::PackageInfoV2>>
    listLocalApps() const noexcept override
    {
        EXPECT_NE(std::this_thread::get_id(), mainThread);
        onList();
        return std::vector<linglong::api::types::v1::PackageInfoV2>{};
    }

    linglong::utils::error::Result<std::vector<linglong::api::types::v1::PackageInfoV2>>
    searchRemote(std::string, const linglong::api::types::v1::Repo &remote) const noexcept override
    {
        searchedURL.set_value(remote.url);
        return std::vector<linglong::api::types::v1::PackageInfoV2>{};
    }
};

TEST(PackageManagerQueue, ConfigurationWaitsForRepositoryTaskAndSearchUsesCopiedConfiguration)
{
    int argc = 0;
    QCoreApplication app(argc, nullptr);
    TempDir directory;
    auto owner = std::make_unique<SerializedAccessRepo>(directory.path());
    auto *repository = owner.get();
    linglong::api::types::v1::RepoConfigV2 config{
        .defaultRepo = "stable",
        .repos = { { .name = "stable", .priority = 0, .url = "https://old.example/repo" } },
        .version = 2
    };
    ASSERT_TRUE(repository->createNew(config));
    auto searched = repository->searchedURL.get_future();
    std::promise<void> started;
    auto startedFuture = started.get_future();
    std::promise<void> release;
    auto released = release.get_future();
    std::atomic_bool didRelease{ false };
    repository->onList = [&] {
        started.set_value();
        released.wait();
    };
    PackageManager manager(std::move(owner), nullptr, nullptr);
    manager.initDaemonMode(true);
    auto releaseOnExit = linglong::utils::finally::finally([&] {
        if (!didRelease.exchange(true)) {
            release.set_value();
        }
    });

    new linglong::adaptors::package_manger::PackageManager1(&manager);
    QDBusServer server(QString::fromStdString("unix:path=" + (directory.path() / "bus").string()));
    ASSERT_TRUE(server.isConnected());
    std::vector<QDBusConnection> connections;
    QObject::connect(&server, &QDBusServer::newConnection, [&](const QDBusConnection &connection) {
        connections.push_back(connection);
        EXPECT_TRUE(connections.back().registerObject("/org/deepin/linglong/PackageManager1",
                                                      &manager,
                                                      QDBusConnection::ExportAdaptors));
    });
    auto client = QDBusConnection::connectToPeer(server.address(), "pm-serialized-test");
    ASSERT_TRUE(client.isConnected());
    auto disconnect = linglong::utils::finally::finally([] {
        QDBusConnection::disconnectFromPeer("pm-serialized-test");
    });
    auto call = [&](const QString &path,
                    const QString &interface,
                    const QString &method,
                    const QVariantList &arguments) {
        auto message = QDBusMessage::createMethodCall({}, path, interface, method);
        message.setArguments(arguments);
        return client.asyncCall(message, 3000);
    };
    const QString path = "/org/deepin/linglong/PackageManager1";
    const QString interface = "org.deepin.linglong.PackageManager1";
    auto update =
      call(path,
           interface,
           "Update",
           { linglong::common::serialize::toQVariantMap(
             linglong::api::types::v1::PackageManager1UpdateParameters{ .depsOnly = false,
                                                                        .packages = {} }) });
    ASSERT_TRUE(processEventsUntil(
      [&] {
          return update.isFinished();
      },
      std::chrono::seconds(3)));
    ASSERT_NE(update.reply().type(), QDBusMessage::ErrorMessage)
      << update.reply().errorMessage().toStdString();
    const auto updateResult = qdbus_cast<QVariantMap>(update.reply().arguments().front());
    const auto updatePath = updateResult.value("taskObjectPath").toString();
    ASSERT_FALSE(updatePath.isEmpty());
    auto startUpdate = call(updatePath, "org.deepin.linglong.Task1", "Start", {});
    ASSERT_TRUE(processEventsUntil(
      [&] {
          return startedFuture.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
      },
      std::chrono::seconds(3)));

    auto search =
      call(path,
           interface,
           "Search",
           { QVariantMap{ { "id", "example" }, { "repos", QStringList{ "stable" } } } });
    ASSERT_TRUE(processEventsUntil(
      [&] {
          return search.isFinished();
      },
      std::chrono::seconds(3)));
    ASSERT_NE(search.reply().type(), QDBusMessage::ErrorMessage)
      << search.reply().errorMessage().toStdString();
    const auto searchResult = qdbus_cast<QVariantMap>(search.reply().arguments().front());
    const auto searchPath = searchResult.value("taskObjectPath").toString();
    ASSERT_FALSE(searchPath.isEmpty());

    auto changed = config;
    changed.repos.front().url = "https://new.example/repo";
    auto setConfig = call(path,
                          interface,
                          "SetConfiguration",
                          { linglong::common::serialize::toQVariantMap(changed) });
    QCoreApplication::processEvents();
    EXPECT_FALSE(setConfig.isFinished());
    EXPECT_EQ(manager.getConfiguration(), linglong::common::serialize::toQVariantMap(config));

    auto startSearch = call(searchPath, "org.deepin.linglong.Task1", "Start", {});
    ASSERT_TRUE(processEventsUntil(
      [&] {
          return searched.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
      },
      std::chrono::seconds(3)));
    EXPECT_EQ(searched.get(), config.repos.front().url);
    EXPECT_FALSE(setConfig.isFinished());
    if (!didRelease.exchange(true)) {
        release.set_value();
    }
    ASSERT_TRUE(processEventsUntil(
      [&] {
          return setConfig.isFinished();
      },
      std::chrono::seconds(3)));
    EXPECT_NE(setConfig.reply().type(), QDBusMessage::ErrorMessage)
      << setConfig.reply().errorMessage().toStdString();
    EXPECT_EQ(manager.getConfiguration(), linglong::common::serialize::toQVariantMap(changed));
}

TEST(TaskQueue, ConfigurableConcurrencyRunsIndependentJobsWithoutChangingDefaultQueue)
{
    int argc = 0;
    QCoreApplication app(argc, nullptr);
    PackageTaskQueue queue(nullptr, 2);
    std::atomic<int> started{ 0 };
    std::promise<void> release;
    auto gate = release.get_future().share();
    for (int i = 0; i < 2; ++i) {
        ASSERT_TRUE(queue.addTask([&](Task &task) -> linglong::utils::error::Result<void> {
            ++started;
            gate.wait_for(std::chrono::seconds(3));
            task.updateState(linglong::api::types::v1::State::Succeed, "done");
            return LINGLONG_OK;
        }));
    }
    EXPECT_TRUE(processEventsUntil([&] {
        return started == 2;
    }));
    release.set_value();
    queue.wait();
    QCoreApplication::processEvents();
}

TEST(TaskQueue, StoppingQueueFinishesQueuedTasksWithoutRunningJobs)
{
    int argc = 0;
    QCoreApplication app(argc, nullptr);
    PackageTaskQueue queue(nullptr);
    std::atomic<int> executed{ 0 };
    int finished = 0;
    QVariantMap result;
    auto created = queue.addPackageTask([&](Task &) -> linglong::utils::error::Result<void> {
        ++executed;
        return LINGLONG_OK;
    });
    ASSERT_TRUE(created);
    const auto id = created->get().taskID();
    QObject::connect(&created->get(), &PackageTask::TaskFinished, [&](const QVariantMap &value) {
        ++finished;
        result = value;
    });

    queue.cancelAll();

    ASSERT_TRUE(processEventsUntil([&] {
        return finished == 1;
    }));
    EXPECT_EQ(executed, 0);
    EXPECT_EQ(result.value("code").toInt(),
              static_cast<int>(linglong::utils::error::ErrorCode::Canceled));
    EXPECT_FALSE(queue.getTask(id));
    QCoreApplication::processEvents();
    EXPECT_EQ(finished, 1);
}

TEST(TaskQueue, StoppedQueueRejectsNewTasks)
{
    int argc = 0;
    QCoreApplication app(argc, nullptr);
    PackageTaskQueue queue(nullptr);
    queue.cancelAll();
    std::atomic<int> executed{ 0 };
    auto run = [&](Task &) -> linglong::utils::error::Result<void> {
        ++executed;
        return LINGLONG_OK;
    };

    auto plain = queue.addTask(run);
    ASSERT_FALSE(plain);
    EXPECT_EQ(plain.error().code(), static_cast<int>(linglong::utils::error::ErrorCode::Canceled));
    EXPECT_THAT(plain.error().message(), ::testing::HasSubstr("task queue is stopping"));

    auto package = queue.addPackageTask(run);
    ASSERT_FALSE(package);
    EXPECT_EQ(package.error().code(),
              static_cast<int>(linglong::utils::error::ErrorCode::Canceled));
    EXPECT_THAT(package.error().message(), ::testing::HasSubstr("task queue is stopping"));
    QCoreApplication::processEvents();
    EXPECT_EQ(executed, 0);
}

TEST(TaskQueue, StoppingQueueFinishesRunningTaskAfterItsJobReturns)
{
    int argc = 0;
    QCoreApplication app(argc, nullptr);
    PackageTaskQueue queue(nullptr);
    std::promise<void> release;
    auto gate = release.get_future().share();
    std::atomic_bool started{ false };
    std::atomic_bool returned{ false };
    std::atomic<int> following{ 0 };
    int finished = 0;
    QVariantMap result;
    auto cleanup = linglong::utils::finally::finally([&] {
        if (gate.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
            release.set_value();
        }
        queue.wait();
    });
    auto created = queue.addPackageTask([&](Task &task) -> linglong::utils::error::Result<void> {
        task.enqueueJob(queue, [&](Task &) -> linglong::utils::error::Result<void> {
            ++following;
            return LINGLONG_OK;
        });
        started = true;
        gate.wait_for(std::chrono::seconds(3));
        returned = true;
        return LINGLONG_OK;
    });
    ASSERT_TRUE(created);
    const auto id = created->get().taskID();
    QObject::connect(&created->get(), &PackageTask::TaskFinished, [&](const QVariantMap &value) {
        EXPECT_TRUE(returned);
        ++finished;
        result = value;
    });

    ASSERT_TRUE(processEventsUntil([&] {
        return started.load();
    }));
    queue.cancelAll();
    QCoreApplication::processEvents();
    EXPECT_EQ(finished, 0);

    release.set_value();
    ASSERT_TRUE(processEventsUntil([&] {
        return finished == 1;
    }));
    EXPECT_EQ(following, 0);
    EXPECT_EQ(result.value("code").toInt(),
              static_cast<int>(linglong::utils::error::ErrorCode::Canceled));
    EXPECT_FALSE(queue.getTask(id));
    QCoreApplication::processEvents();
    EXPECT_EQ(finished, 1);
}

TEST(Task, AdvancePreparesNextJobAndReturnsItsQueue)
{
    int argc = 0;
    QCoreApplication app(argc, nullptr);
    PackageTaskQueue target(nullptr);
    Task task;
    int firstRuns = 0;
    int secondRuns = 0;
    task.setJob([&](Task &task) -> linglong::utils::error::Result<void> {
        ++firstRuns;
        task.updateState(linglong::api::types::v1::State::Processing, "first job");
        task.enqueueJob(target, [&](Task &task) -> linglong::utils::error::Result<void> {
            ++secondRuns;
            task.updateState(linglong::api::types::v1::State::Processing, "second job");
            return LINGLONG_OK;
        });
        return LINGLONG_OK;
    });

    task.runJob();
    auto next = task.advance();
    ASSERT_TRUE(next);
    const auto handle = next->lock();
    ASSERT_TRUE(handle);
    EXPECT_EQ(*handle, &target);
    EXPECT_EQ(task.state(), linglong::api::types::v1::State::Queued);
    EXPECT_FALSE(task.isTaskDone());
    EXPECT_EQ(secondRuns, 0);

    task.runJob();
    EXPECT_EQ(firstRuns, 1);
    EXPECT_EQ(secondRuns, 1);
    EXPECT_FALSE(task.advance());
    EXPECT_EQ(task.state(), linglong::api::types::v1::State::Succeed);
}

TEST(Task, AdvancePreservesCancellationDuringJobReplacement)
{
    int argc = 0;
    QCoreApplication app(argc, nullptr);
    PackageTaskQueue target(nullptr);
    PackageTask task;

    // Replacing the first job releases its last capture, after advance's initial state check.
    auto cancelOnRelease = std::shared_ptr<void>(nullptr, [&](void *) {
        std::thread cancel(&PackageTask::Cancel, &task);
        cancel.join();
    });
    task.setJob([&target, guard = std::move(cancelOnRelease)](
                  Task &task) -> linglong::utils::error::Result<void> {
        task.updateState(linglong::api::types::v1::State::Processing, "planning");
        task.enqueueJob(target, [](Task &) -> linglong::utils::error::Result<void> {
            ADD_FAILURE() << "canceled task ran the next job";
            return LINGLONG_OK;
        });
        return LINGLONG_OK;
    });

    task.runJob();
    ASSERT_FALSE(task.isTaskDone());
    EXPECT_FALSE(task.advance());
    EXPECT_EQ(task.state(), linglong::api::types::v1::State::Canceled);
    EXPECT_TRUE(g_cancellable_is_cancelled(task.cancellable()));
}

TEST(TaskQueue, SameQueueContinuationYieldsToWaitingTasks)
{
    int argc = 0;
    QCoreApplication app(argc, nullptr);
    PackageTaskQueue queue(nullptr);
    std::vector<std::string> order;
    auto cleanup = linglong::utils::finally::finally([&] {
        queue.wait();
    });
    auto first = queue.addTask([&](Task &task) -> linglong::utils::error::Result<void> {
        order.push_back("first:1");
        task.enqueueJob(queue, [&](Task &) -> linglong::utils::error::Result<void> {
            order.push_back("first:2");
            return LINGLONG_OK;
        });
        return LINGLONG_OK;
    });
    ASSERT_TRUE(first);
    const auto firstID = first->get().taskID();
    auto waiting = queue.addTask([&](Task &) -> linglong::utils::error::Result<void> {
        order.push_back("waiting");
        return LINGLONG_OK;
    });
    ASSERT_TRUE(waiting);
    const auto waitingID = waiting->get().taskID();

    ASSERT_TRUE(processEventsUntil([&] {
        return !queue.getTask(firstID) && !queue.getTask(waitingID);
    }));
    EXPECT_THAT(order, ::testing::ElementsAre("first:1", "waiting", "first:2"));
}

TEST(TaskQueue, HandoffKeepsOneTaskAndReleasesTheRepositoryQueue)
{
    int argc = 0;
    QCoreApplication app(argc, nullptr);
    PackageTaskQueue repository(nullptr);
    PackageTaskQueue downloading(nullptr);
    std::promise<void> release;
    auto gate = release.get_future().share();
    std::atomic_bool planReturned{ false };
    std::atomic_bool downloadStarted{ false };
    std::atomic_bool repositoryAvailable{ false };
    Task *identity = nullptr;
    std::string path;
    int finished = 0;
    QVariantMap result;

    auto cleanup = linglong::utils::finally::finally([&] {
        if (gate.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
            release.set_value();
        }
        repository.wait();
        downloading.wait();
    });
    auto created =
      repository.addPackageTask([&](Task &task) -> linglong::utils::error::Result<void> {
          task.updateState(linglong::api::types::v1::State::Processing, "planning");
          task.enqueueJob(downloading, [&](Task &task) -> linglong::utils::error::Result<void> {
              EXPECT_TRUE(planReturned);
              EXPECT_EQ(&task, identity);
              EXPECT_EQ(dynamic_cast<PackageTask &>(task).taskObjectPath(), path);
              downloadStarted = true;
              gate.wait_for(std::chrono::seconds(3));
              task.updateState(linglong::api::types::v1::State::Succeed, "downloaded");
              return LINGLONG_OK;
          });
          planReturned = true;
          return LINGLONG_OK;
      });
    ASSERT_TRUE(created);
    auto &task = created->get();
    identity = &task;
    path = task.taskObjectPath();
    QPointer<PackageTask> alive(&task);
    QObject::connect(&task, &PackageTask::TaskFinished, [&](const QVariantMap &value) {
        ++finished;
        result = value;
    });
    ASSERT_TRUE(repository.addTask([&](Task &task) -> linglong::utils::error::Result<void> {
        repositoryAvailable = true;
        task.updateState(linglong::api::types::v1::State::Succeed, "repository available");
        return LINGLONG_OK;
    }));

    EXPECT_TRUE(processEventsUntil([&] {
        return downloadStarted && repositoryAvailable;
    }));
    EXPECT_TRUE(alive);
    EXPECT_EQ(finished, 0);
    release.set_value();
    ASSERT_TRUE(processEventsUntil([&] {
        return finished == 1;
    }));
    EXPECT_EQ(result.value("code").toInt(), 0);
    EXPECT_FALSE(alive);
}

TEST(TaskQueue, PlainTaskCanContinueOnAnotherQueueAndReturnToItsOriginalQueue)
{
    int argc = 0;
    QCoreApplication app(argc, nullptr);
    PackageTaskQueue source(nullptr);
    PackageTaskQueue target(nullptr);
    Task *identity = nullptr;
    std::atomic<int> stage{ 0 };
    auto cleanup = linglong::utils::finally::finally([&] {
        source.wait();
        target.wait();
    });
    auto created = source.addTask([&](Task &task) -> linglong::utils::error::Result<void> {
        EXPECT_EQ(&task, identity);
        stage = 1;
        task.enqueueJob(target, [&](Task &task) -> linglong::utils::error::Result<void> {
            EXPECT_EQ(&task, identity);
            EXPECT_EQ(stage.load(), 1);
            stage = 2;
            task.enqueueJob(source, [&](Task &task) -> linglong::utils::error::Result<void> {
                EXPECT_EQ(&task, identity);
                EXPECT_EQ(stage.load(), 2);
                stage = 3;
                task.updateState(linglong::api::types::v1::State::Succeed, "completed");
                return LINGLONG_OK;
            });
            return LINGLONG_OK;
        });
        return LINGLONG_OK;
    });
    ASSERT_TRUE(created);
    identity = &created->get();
    const auto id = identity->taskID();

    ASSERT_TRUE(processEventsUntil([&] {
        return stage == 3 && !source.getTask(id) && !target.getTask(id);
    }));
}

TEST(TaskQueue, StoppingNextQueueCancelsTheTaskWithoutRunningItsFollowingJob)
{
    int argc = 0;
    QCoreApplication app(argc, nullptr);
    PackageTaskQueue source(nullptr);
    PackageTaskQueue target(nullptr);
    target.cancelAll();
    std::atomic<int> executed{ 0 };
    int finished = 0;
    QVariantMap result;
    auto cleanup = linglong::utils::finally::finally([&] {
        source.wait();
        target.wait();
    });
    auto created = source.addPackageTask([&](Task &task) -> linglong::utils::error::Result<void> {
        task.enqueueJob(target, [&](Task &) -> linglong::utils::error::Result<void> {
            ++executed;
            return LINGLONG_OK;
        });
        return LINGLONG_OK;
    });
    ASSERT_TRUE(created);
    const auto id = created->get().taskID();
    QObject::connect(&created->get(), &PackageTask::TaskFinished, [&](const QVariantMap &value) {
        ++finished;
        result = value;
    });

    ASSERT_TRUE(processEventsUntil([&] {
        return !result.empty();
    }));
    EXPECT_EQ(finished, 1);
    EXPECT_EQ(executed, 0);
    EXPECT_EQ(result.value("code").toInt(),
              static_cast<int>(linglong::utils::error::ErrorCode::Canceled));
    EXPECT_THAT(result.value("message").toString().toStdString(),
                ::testing::HasSubstr("task queue is stopping"));
    EXPECT_FALSE(source.getTask(id));
    EXPECT_FALSE(target.getTask(id));
}

TEST(TaskQueue, ConcurrentJobsKeepTheirTasksAndFollowingStepsSeparate)
{
    int argc = 0;
    QCoreApplication app(argc, nullptr);
    std::promise<void> release;
    auto gate = release.get_future().share();
    std::atomic<int> started{ 0 };
    std::atomic<int> downloaded{ 0 };
    std::array<Task *, 2> identities{};
    int finished = 0;
    PackageTaskQueue source(nullptr, 2);
    PackageTaskQueue target(nullptr, 2);
    auto cleanup = linglong::utils::finally::finally([&] {
        if (gate.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
            release.set_value();
        }
        source.wait();
        target.wait();
    });

    for (size_t index = 0; index < identities.size(); ++index) {
        auto created = source.addPackageTask([&, index](
                                               Task &task) -> linglong::utils::error::Result<void> {
            task.updateProgress(10 * (index + 1));
            ++started;
            gate.wait_for(std::chrono::seconds(3));
            task.enqueueJob(target, [&, index](Task &task) -> linglong::utils::error::Result<void> {
                EXPECT_EQ(&task, identities[index]);
                EXPECT_DOUBLE_EQ(task.percentage(), 10 * (index + 1));
                ++downloaded;
                task.updateState(linglong::api::types::v1::State::Succeed, "completed");
                return LINGLONG_OK;
            });
            return LINGLONG_OK;
        });
        ASSERT_TRUE(created);
        identities[index] = &created->get();
        QObject::connect(&created->get(),
                         &PackageTask::TaskFinished,
                         [&](const QVariantMap &result) {
                             EXPECT_EQ(result.value("code").toInt(), 0);
                             ++finished;
                         });
    }

    ASSERT_TRUE(processEventsUntil([&] {
        return started == 2;
    }));
    release.set_value();
    ASSERT_TRUE(processEventsUntil([&] {
        return finished == 2;
    }));
    EXPECT_EQ(downloaded, 2);
}

TEST(TaskQueue, CancelDuringPlanningDiscardsTheFollowingJob)
{
    int argc = 0;
    QCoreApplication app(argc, nullptr);
    PackageTaskQueue repository(nullptr);
    PackageTaskQueue downloading(nullptr);
    std::promise<void> release;
    auto gate = release.get_future().share();
    std::atomic_bool planned{ false };
    std::atomic<int> downloaded{ 0 };
    int finished = 0;
    QVariantMap result;
    auto cleanup = linglong::utils::finally::finally([&] {
        if (gate.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
            release.set_value();
        }
        repository.wait();
        downloading.wait();
    });
    auto created =
      repository.addPackageTask([&](Task &task) -> linglong::utils::error::Result<void> {
          task.enqueueJob(downloading, [&](Task &) -> linglong::utils::error::Result<void> {
              ++downloaded;
              return LINGLONG_OK;
          });
          planned = true;
          gate.wait_for(std::chrono::seconds(3));
          return LINGLONG_OK;
      });
    ASSERT_TRUE(created);
    auto &task = created->get();
    QObject::connect(&task, &PackageTask::TaskFinished, [&](const QVariantMap &value) {
        ++finished;
        result = value;
    });

    EXPECT_TRUE(processEventsUntil([&] {
        return planned.load();
    }));
    task.Cancel();
    EXPECT_EQ(finished, 0);
    release.set_value();
    ASSERT_TRUE(processEventsUntil([&] {
        return finished == 1;
    }));
    EXPECT_EQ(downloaded, 0);
    EXPECT_EQ(result.value("code").toInt(),
              static_cast<int>(linglong::utils::error::ErrorCode::Canceled));
}

TEST(TaskQueue, CancelAfterHandoffFinishesWithoutRunningTheQueuedJob)
{
    int argc = 0;
    QCoreApplication app(argc, nullptr);
    PackageTaskQueue repository(nullptr);
    PackageTaskQueue downloading(nullptr);
    std::promise<void> release;
    auto gate = release.get_future().share();
    std::atomic_bool blocked{ false };
    std::atomic<int> downloaded{ 0 };
    int finished = 0;
    auto cleanup = linglong::utils::finally::finally([&] {
        if (gate.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
            release.set_value();
        }
        repository.wait();
        downloading.wait();
    });
    auto blocker = downloading.addTask([&](Task &task) -> linglong::utils::error::Result<void> {
        blocked = true;
        gate.wait_for(std::chrono::seconds(3));
        task.updateState(linglong::api::types::v1::State::Succeed, "released");
        return LINGLONG_OK;
    });
    ASSERT_TRUE(blocker);
    const auto blockerId = blocker->get().taskID();
    ASSERT_TRUE(processEventsUntil([&] {
        return blocked.load();
    }));

    auto created =
      repository.addPackageTask([&](Task &task) -> linglong::utils::error::Result<void> {
          task.enqueueJob(downloading, [&](Task &) -> linglong::utils::error::Result<void> {
              ++downloaded;
              return LINGLONG_OK;
          });
          return LINGLONG_OK;
      });
    ASSERT_TRUE(created);
    auto &task = created->get();
    const auto id = task.taskID();
    QObject::connect(&task, &PackageTask::TaskFinished, [&](const QVariantMap &) {
        ++finished;
    });

    ASSERT_TRUE(processEventsUntil([&] {
        return downloading.getTask(id).has_value();
    }));
    EXPECT_FALSE(repository.getTask(id));
    task.Cancel();
    ASSERT_TRUE(processEventsUntil([&] {
        return finished == 1;
    }));
    EXPECT_EQ(downloaded, 0);
    release.set_value();
    ASSERT_TRUE(processEventsUntil([&] {
        return !downloading.getTask(blockerId);
    }));
    EXPECT_EQ(finished, 1);
}

TEST(TaskQueue, FollowingJobsRunInRegistrationOrderAcrossQueues)
{
    int argc = 0;
    QCoreApplication app(argc, nullptr);
    PackageTaskQueue source(nullptr);
    PackageTaskQueue target(nullptr);
    std::vector<char> order;
    Task *identity = nullptr;
    std::string path;
    int finished = 0;
    QVariantMap result;
    auto cleanup = linglong::utils::finally::finally([&] {
        source.wait();
        target.wait();
    });
    auto record = [&](Task &task, char step) {
        EXPECT_EQ(&task, identity);
        EXPECT_EQ(dynamic_cast<PackageTask &>(task).taskObjectPath(), path);
        EXPECT_FALSE(task.isTaskDone());
        order.push_back(step);
    };
    auto created = source.addPackageTask([&](Task &task) -> linglong::utils::error::Result<void> {
        record(task, 'A');
        task.enqueueJob(target, [&](Task &task) -> linglong::utils::error::Result<void> {
            record(task, 'B');
            task.enqueueJob(source, [&](Task &task) -> linglong::utils::error::Result<void> {
                record(task, 'D');
                task.updateStateMessage("all steps complete");
                return LINGLONG_OK;
            });
            return LINGLONG_OK;
        });
        task.enqueueJob(source, [&](Task &task) -> linglong::utils::error::Result<void> {
            record(task, 'C');
            return LINGLONG_OK;
        });
        return LINGLONG_OK;
    });
    ASSERT_TRUE(created);
    identity = &created->get();
    path = created->get().taskObjectPath();
    QPointer<PackageTask> alive(&created->get());
    QObject::connect(&created->get(), &PackageTask::TaskFinished, [&](const QVariantMap &value) {
        ++finished;
        result = value;
    });

    ASSERT_TRUE(processEventsUntil([&] {
        return finished == 1;
    }));
    EXPECT_EQ(order, (std::vector<char>{ 'A', 'B', 'C', 'D' }));
    EXPECT_EQ(result.value("code").toInt(), 0);
    EXPECT_EQ(result.value("message").toString(), QStringLiteral("all steps complete"));
    EXPECT_FALSE(alive);
    QCoreApplication::processEvents();
    EXPECT_EQ(finished, 1);
}

TEST(TaskQueue, FailedJobDiscardsAllRemainingJobs)
{
    int argc = 0;
    QCoreApplication app(argc, nullptr);
    PackageTaskQueue source(nullptr);
    PackageTaskQueue target(nullptr);
    std::atomic<int> executed{ 0 };
    QVariantMap result;
    auto created = source.addPackageTask([&](Task &task) -> linglong::utils::error::Result<void> {
        task.enqueueJob(target, [&](Task &task) -> linglong::utils::error::Result<void> {
            LINGLONG_TRACE("fail an intermediate step");
            task.enqueueJob(source, [&](Task &) -> linglong::utils::error::Result<void> {
                ++executed;
                return LINGLONG_OK;
            });
            return LINGLONG_ERR("intermediate step failed");
        });
        task.enqueueJob(source, [&](Task &) -> linglong::utils::error::Result<void> {
            ++executed;
            return LINGLONG_OK;
        });
        return LINGLONG_OK;
    });
    ASSERT_TRUE(created);
    QObject::connect(&created->get(), &PackageTask::TaskFinished, [&](const QVariantMap &value) {
        result = value;
    });

    ASSERT_TRUE(processEventsUntil([&] {
        return !result.empty();
    }));
    EXPECT_NE(result.value("code").toInt(), 0);
    EXPECT_EQ(executed, 0);
    EXPECT_THAT(result.value("message").toString().toStdString(),
                ::testing::HasSubstr("intermediate step failed"));
}

TEST(TaskQueue, CanceledJobDiscardsAllRemainingJobs)
{
    int argc = 0;
    QCoreApplication app(argc, nullptr);
    PackageTaskQueue source(nullptr);
    PackageTaskQueue target(nullptr);
    std::atomic<int> executed{ 0 };
    QVariantMap result;
    auto created = source.addPackageTask([&](Task &task) -> linglong::utils::error::Result<void> {
        auto following = [&](Task &) -> linglong::utils::error::Result<void> {
            ++executed;
            return LINGLONG_OK;
        };
        task.enqueueJob(target, following);
        task.enqueueJob(source, following);
        task.updateState(linglong::api::types::v1::State::Canceled, "canceled during planning");
        return LINGLONG_OK;
    });
    ASSERT_TRUE(created);
    QObject::connect(&created->get(), &PackageTask::TaskFinished, [&](const QVariantMap &value) {
        result = value;
    });

    ASSERT_TRUE(processEventsUntil([&] {
        return !result.empty();
    }));
    EXPECT_EQ(result.value("code").toInt(),
              static_cast<int>(linglong::utils::error::ErrorCode::Canceled));
    EXPECT_EQ(executed, 0);
}

TEST(TaskQueue, PlanningFailureDiscardsTheFollowingJob)
{
    int argc = 0;
    QCoreApplication app(argc, nullptr);
    PackageTaskQueue repository(nullptr);
    PackageTaskQueue downloading(nullptr);
    std::atomic<int> downloaded{ 0 };
    QVariantMap result;
    auto cleanup = linglong::utils::finally::finally([&] {
        repository.wait();
        downloading.wait();
    });
    auto created =
      repository.addPackageTask([&](Task &task) -> linglong::utils::error::Result<void> {
          LINGLONG_TRACE("fail planning before handing off");
          task.enqueueJob(downloading, [&](Task &) -> linglong::utils::error::Result<void> {
              ++downloaded;
              return LINGLONG_OK;
          });
          task.reportError(LINGLONG_ERRV("planning failed"));
          return LINGLONG_OK;
      });
    ASSERT_TRUE(created);
    QObject::connect(&created->get(), &PackageTask::TaskFinished, [&](const QVariantMap &value) {
        result = value;
    });

    ASSERT_TRUE(processEventsUntil([&] {
        return !result.empty();
    }));
    EXPECT_NE(result.value("code").toInt(), 0);
    EXPECT_EQ(downloaded, 0);
    EXPECT_THAT(result.value("message").toString().toStdString(),
                ::testing::HasSubstr("planning failed"));
}

TEST(TaskQueue, DestroyedNextQueueFailsTheTaskWithoutAccessingIt)
{
    int argc = 0;
    QCoreApplication app(argc, nullptr);
    PackageTaskQueue repository(nullptr);
    auto downloading = std::make_unique<PackageTaskQueue>(nullptr);
    std::promise<void> release;
    auto gate = release.get_future().share();
    std::atomic_bool planned{ false };
    QVariantMap result;
    auto cleanup = linglong::utils::finally::finally([&] {
        if (gate.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
            release.set_value();
        }
        repository.wait();
        if (downloading) {
            downloading->wait();
        }
    });
    auto created =
      repository.addPackageTask([&](Task &task) -> linglong::utils::error::Result<void> {
          task.enqueueJob(*downloading, [](Task &) -> linglong::utils::error::Result<void> {
              ADD_FAILURE() << "queue was destroyed";
              return LINGLONG_OK;
          });
          planned = true;
          gate.wait_for(std::chrono::seconds(3));
          return LINGLONG_OK;
      });
    ASSERT_TRUE(created);
    QObject::connect(&created->get(), &PackageTask::TaskFinished, [&](const QVariantMap &value) {
        result = value;
    });

    ASSERT_TRUE(processEventsUntil([&] {
        return planned.load();
    }));
    downloading.reset();
    release.set_value();
    ASSERT_TRUE(processEventsUntil([&] {
        return !result.empty();
    }));
    EXPECT_NE(result.value("code").toInt(), 0);
    EXPECT_THAT(result.value("message").toString().toStdString(),
                ::testing::HasSubstr("next job queue no longer exists"));
}

} // namespace
