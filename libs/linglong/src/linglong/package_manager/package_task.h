// SPDX-FileCopyrightText: 2024 - 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#pragma once

#include "linglong/api/types/v1/InteractionMessageType.hpp"
#include "linglong/api/types/v1/PackageManager1RequestInteractionAdditionalMessage.hpp"
#include "linglong/api/types/v1/State.hpp"
#include "linglong/package_manager/task.h"
#include "linglong/utils/error/error.h"
#include "linglong/utils/log/log.h"

#include <QDBusConnection>
#include <QDBusContext>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QDBusServiceWatcher>
#include <QEvent>
#include <QMap>
#include <QObject>
#include <QString>
#include <QUuid>
#include <QVariantMap>

#include <atomic>
#include <condition_variable>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

Q_DECLARE_METATYPE(linglong::api::types::v1::State)

namespace linglong::service {

struct CallerContext
{
    QDBusConnection connection{ QDBusConnection::systemBus() };
    QDBusMessage message;

    [[nodiscard]] QString callerBusName() const { return message.service(); }

    [[nodiscard]] bool isPeerMode() const { return connection.baseService().isEmpty(); }
};

class PackageTaskQueue;

class PackageTask : public QObject, protected QDBusContext, public Task, public TaskReporter
{
    Q_OBJECT
public:
    PackageTask();
    PackageTask(PackageTask &&other) = delete;
    PackageTask &operator=(PackageTask &&other) = delete;
    ~PackageTask() override;

    void onProgress() noexcept override;
    void onStateChanged() noexcept override;
    void onStateMessageChanged() noexcept override;

    // report a standalone text output event
    void onMessage(const std::string &message) noexcept override;

    void onDataArrived(uint64_t arrived) noexcept override { Q_EMIT DataArrived(arrived); }

    void onDataProgress(uint64_t total, uint64_t completed) noexcept override
    {
        Q_EMIT DataProgressChanged(total, completed);
    }

    void onHandled(uint handled, uint total) noexcept override
    {
        Q_EMIT PartChanged(handled, total);
    }

    [[nodiscard]] std::string taskObjectPath() const noexcept
    {
        return "/org/deepin/linglong/Task1/" + taskID();
    }

    virtual GCancellable *cancellable() noexcept override { return m_cancelFlag; }

    utils::error::Result<void> exposeOnDBus() noexcept;

    void setCallerContext(const CallerContext &ctx);

    bool requestInteraction(api::types::v1::InteractionMessageType msgType,
                            const api::types::v1::PackageManager1RequestInteractionAdditionalMessage
                              &additionalMessage) noexcept;

    // The result must contain a "type" field identifying its concrete API type.
    void setResult(QVariantMap result) noexcept { m_result = std::move(result); }

public Q_SLOTS:
    void Start() noexcept;
    void Cancel() noexcept;
    void ReplyInteraction(const QString &interactionId, const QVariantMap &replies) noexcept;

Q_SIGNALS:
    void TaskEvent(QString event, QVariantMap data);
    void TaskFinished(QVariantMap result);
    void DataArrived(qulonglong arrived);
    void DataProgressChanged(qulonglong totalBytes, qulonglong completedBytes);
    void PartChanged(uint fetched, uint request);
    void RequestInteraction(QString interactionId, int messageID, QVariantMap additionalMessage);
    void startRequested();
    void terminalStateReached();

private Q_SLOTS:
    void onCallerDisconnected() noexcept;

private:
    friend class PackageTaskQueue;

    void emitStateEvent(const StateSnapshot &snapshot) noexcept;
    void finish() noexcept;
    void completeInteraction(bool accepted) noexcept;
    [[nodiscard]] bool authorizeCaller() noexcept;

    GCancellable *m_cancelFlag{ nullptr };
    CallerContext m_callerContext;
    std::unique_ptr<QDBusServiceWatcher> m_callerWatcher;
    std::atomic_bool m_finishedEmitted{ false };
    std::atomic_bool m_callerDisconnected{ false };
    std::mutex m_interactionMutex;
    std::condition_variable m_interactionChanged;
    QString m_interactionId;
    std::optional<bool> m_interactionResult;
    bool m_interactionActive{ false };
    bool m_exposed{ false };
    std::optional<QVariantMap> m_result;
};

// Queues share the main thread for bookkeeping; repository queues default to one worker.
// Following jobs are handed off only after the current worker has been joined.
class PackageTaskQueue : public QObject
{
    Q_OBJECT
public:
    explicit PackageTaskQueue(QObject *parent, size_t concurrency = 1);
    ~PackageTaskQueue();

    template <typename Func>
    utils::error::Result<std::reference_wrapper<PackageTask>>
    addPackageTask(Func &&job, std::optional<CallerContext> ctx = std::nullopt) noexcept;

    template <typename Func>
    utils::error::Result<std::reference_wrapper<Task>> addTask(Func &&job) noexcept;

    utils::error::Result<std::reference_wrapper<Task>> getTask(const std::string &taskID) noexcept;

    [[nodiscard]] QueueHandle weakHandle() const noexcept { return m_handle; }

    void cancelAll();
    void wait();

private:
    void enqueue(std::unique_ptr<Task> task);
    static void taskFinished(Task &task) noexcept;
    void jobFinished(std::list<std::unique_ptr<Task>>::iterator taskIt);
    void transferTaskTo(std::list<std::unique_ptr<Task>>::iterator taskIt,
                        const QueueHandle &target);
    void tryRunTask();

    std::list<std::unique_ptr<Task>> m_taskQueue;
    std::map<Task *, std::thread> m_running;
    // Observes the queue's lifetime without giving jobs ownership of the queue.
    std::shared_ptr<PackageTaskQueue *> m_handle;
    size_t concurrency;
    bool stopping{ false };
};

template <typename Func>
utils::error::Result<std::reference_wrapper<PackageTask>>
PackageTaskQueue::addPackageTask(Func &&job, std::optional<CallerContext> ctx) noexcept
{
    LINGLONG_TRACE("add package task");
    static_assert(std::is_invocable_r_v<utils::error::Result<void>, Func, Task &>,
                  "mismatch function signature");

    if (stopping) {
        return LINGLONG_ERR("task queue is stopping", utils::error::ErrorCode::Canceled);
    }

    auto ownedTask = std::make_unique<PackageTask>();
    PackageTask &task = *ownedTask;

    if (ctx) {
        task.setState(api::types::v1::State::Pending);
        task.setCallerContext(*ctx);
        auto ret = task.exposeOnDBus();
        if (!ret) {
            return LINGLONG_ERR(ret);
        }
    }

    ownedTask->setJob(std::forward<Func>(job));
    enqueue(std::move(ownedTask));

    return task;
}

template <typename Func>
utils::error::Result<std::reference_wrapper<Task>> PackageTaskQueue::addTask(Func &&job) noexcept
{
    LINGLONG_TRACE("add task");
    static_assert(std::is_invocable_r_v<utils::error::Result<void>, Func, Task &>,
                  "mismatch function signature");

    if (stopping) {
        return LINGLONG_ERR("task queue is stopping", utils::error::ErrorCode::Canceled);
    }

    auto ownedTask = std::make_unique<Task>();
    Task &task = *ownedTask;

    ownedTask->setJob(std::forward<Func>(job));
    enqueue(std::move(ownedTask));

    return task;
}

} // namespace linglong::service
