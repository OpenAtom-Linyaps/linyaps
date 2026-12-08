// SPDX-FileCopyrightText: 2024 - 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "package_task.h"

#include "linglong/adaptors/task/task1.h"
#include "linglong/api/types/v1/Generators.hpp"
#include "linglong/api/types/v1/InteractionReply.hpp"
#include "linglong/common/dbus/register.h"
#include "linglong/common/serialize/json.h"
#include "linglong/package_manager/package_manager.h"
#include "linglong/utils/error/error.h"
#include "linglong/utils/log/formatter.h" // IWYU pragma: keep

#include <fmt/format.h>
#include <sys/prctl.h>

#include <QDBusConnectionInterface>
#include <QDBusError>
#include <QThread>

#include <chrono>
#include <utility>

namespace linglong::service {

PackageTask::PackageTask()
    : m_cancelFlag(g_cancellable_new())
{
    setReporter(this);
}

PackageTask::~PackageTask()
{
    if (m_cancelFlag != nullptr) {
        g_object_unref(m_cancelFlag);
    }
}

void PackageTask::onProgress() noexcept
{
    const auto snapshot = stateSnapshot();
    LogD("task {} onProgress {}: {}", taskID(), snapshot.percentage, snapshot.message);
    emitStateEvent(snapshot);
}

void PackageTask::onStateChanged() noexcept
{
    const auto snapshot = stateSnapshot();
    LogD("task {} updateState {}: {}",
         taskID(),
         static_cast<int>(snapshot.state),
         snapshot.message);
    emitStateEvent(snapshot);

    if (!isDoneState(snapshot.state)) {
        return;
    }

    Q_EMIT terminalStateReached();
}

void PackageTask::onStateMessageChanged() noexcept
{
    const auto snapshot = stateSnapshot();
    LogD("task {} updateStateMessage {}", taskID(), snapshot.message);
    emitStateEvent(snapshot);
}

void PackageTask::emitStateEvent(const StateSnapshot &snapshot) noexcept
{
    Q_EMIT TaskEvent(QStringLiteral("state"),
                     common::serialize::toQVariantMap(api::types::v1::TaskState{
                       .message = snapshot.message,
                       .progress = snapshot.percentage,
                       .state = snapshot.state,
                     }));
}

void PackageTask::onMessage(const std::string &message) noexcept
{
    LogD("task {} sendMessage {}", taskID(), message);

    Q_EMIT TaskEvent(QStringLiteral("message"),
                     { { QStringLiteral("message"), QString::fromStdString(message) } });
}

void PackageTask::finish() noexcept
{
    if (m_finishedEmitted.exchange(true)) {
        return;
    }

    const auto snapshot = stateSnapshot();
    auto resultCode = snapshot.code;
    if (resultCode == utils::error::ErrorCode::Unknown) {
        switch (snapshot.state) {
        case api::types::v1::State::Succeed:
            resultCode = utils::error::ErrorCode::Success;
            break;
        case api::types::v1::State::Canceled:
            resultCode = utils::error::ErrorCode::Canceled;
            break;
        case api::types::v1::State::Failed:
            resultCode = utils::error::ErrorCode::Failed;
            break;
        default:
            break;
        }
    }

    if (snapshot.state == api::types::v1::State::Succeed && m_result) {
        if (!m_result->contains(QStringLiteral("type"))) {
            LogW("task {} result doesn't contain a type", taskID());
        }
        Q_EMIT TaskFinished(std::move(*m_result));
        return;
    }

    Q_EMIT TaskFinished(common::serialize::toQVariantMap(api::types::v1::CommonResult{
      .code = static_cast<int>(resultCode),
      .message = snapshot.message,
    }));
}

void PackageTask::Start() noexcept
{
    if (!authorizeCaller()) {
        return;
    }

    if (state() != api::types::v1::State::Pending) {
        return;
    }

    updateState(api::types::v1::State::Queued, Task::message());
    Q_EMIT startRequested();
}

void PackageTask::Cancel() noexcept
{
    if (!authorizeCaller()) {
        return;
    }

    if (isTaskDone()) {
        return;
    }

    LogI("user attempts to cancel task {}", taskID());
    auto msg = fmt::format("task {} has been canceled by user", taskID());
    updateState(linglong::api::types::v1::State::Canceled, msg);
    completeInteraction(false);

    if (m_cancelFlag == nullptr || g_cancellable_is_cancelled(m_cancelFlag) == TRUE) {
        return;
    }

    g_cancellable_cancel(m_cancelFlag);
}

void PackageTask::ReplyInteraction(const QString &interactionId,
                                   const QVariantMap &replies) noexcept
{
    if (!authorizeCaller()) {
        return;
    }

    auto reply = common::serialize::fromQVariantMap<api::types::v1::InteractionReply>(replies);
    if (!reply || (reply->action != "yes" && reply->action != "no")) {
        if (calledFromDBus()) {
            sendErrorReply(QDBusError::InvalidArgs, QStringLiteral("invalid interaction reply"));
        }
        return;
    }

    {
        std::lock_guard lock(m_interactionMutex);
        if (!m_interactionActive || interactionId != m_interactionId) {
            if (calledFromDBus()) {
                sendErrorReply(QDBusError::InvalidArgs,
                               QStringLiteral("interaction is not active"));
            }
            return;
        }
    }

    completeInteraction(reply->action == "yes");
}

void PackageTask::setCallerContext(const CallerContext &ctx)
{
    m_callerContext = ctx;

    if (ctx.isPeerMode()) {
        const auto watchingPeer = m_callerContext.connection.connect("",
                                                                     "/org/freedesktop/DBus/Local",
                                                                     "org.freedesktop.DBus.Local",
                                                                     "Disconnected",
                                                                     this,
                                                                     SLOT(onCallerDisconnected()));
        if (!watchingPeer) {
            LogW("failed to watch peer caller for task {}", taskID());
        }
        return;
    }

    const auto callerName = ctx.callerBusName();
    if (callerName.isEmpty()) {
        return;
    }

    m_callerWatcher =
      std::make_unique<QDBusServiceWatcher>(callerName,
                                            ctx.connection,
                                            QDBusServiceWatcher::WatchForUnregistration,
                                            this);
    QObject::connect(m_callerWatcher.get(),
                     &QDBusServiceWatcher::serviceUnregistered,
                     this,
                     &PackageTask::onCallerDisconnected);

    auto *busInterface = ctx.connection.interface();
    if (busInterface == nullptr) {
        LogW("failed to query caller {} for task {}", callerName, taskID());
        return;
    }

    const auto registered = busInterface->isServiceRegistered(callerName);
    if (!registered.isValid()) {
        LogW("failed to query caller {} for task {}: {}",
             callerName,
             taskID(),
             registered.error().message());
        return;
    }

    if (!registered.value()) {
        QMetaObject::invokeMethod(this, &PackageTask::onCallerDisconnected, Qt::QueuedConnection);
    }
}

void PackageTask::onCallerDisconnected() noexcept
{
    if (m_callerDisconnected.exchange(true)) {
        return;
    }

    if (state() == api::types::v1::State::Pending) {
        LogW("caller disconnected before task {} was started", taskID());
        updateState(api::types::v1::State::Canceled, "caller disconnected");
    }
    completeInteraction(false);
}

bool PackageTask::requestInteraction(
  api::types::v1::InteractionMessageType msgType,
  const api::types::v1::PackageManager1RequestInteractionAdditionalMessage
    &additionalMessage) noexcept
{
    if (isTaskDone()) {
        return false;
    }

    const auto interactionId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    {
        std::lock_guard lock(m_interactionMutex);
        if (m_callerDisconnected.load() || m_interactionActive) {
            return false;
        }
        m_interactionActive = true;
        m_interactionId = interactionId;
        m_interactionResult.reset();
    }

    // Task1 sends integers on D-Bus and codegen sorts enum names, so pin the current numeric
    // mapping here. Any future enum change that breaks this assertion must be evaluated for
    // compatibility with peers that decode these integers.
    using Interaction = api::types::v1::InteractionMessageType;
    static_assert(
      static_cast<int>(Interaction::Downgrade) == 0 && static_cast<int>(Interaction::Install) == 1
      && static_cast<int>(Interaction::Overwrite) == 2
      && static_cast<int>(Interaction::Uninstall) == 3
      && static_cast<int>(Interaction::Unknown) == 4 && static_cast<int>(Interaction::Upgrade) == 5
      && static_cast<int>(Interaction::UseNewChannel) == 6);

    Q_EMIT RequestInteraction(interactionId,
                              static_cast<int>(msgType),
                              common::serialize::toQVariantMap(additionalMessage));

    std::unique_lock lock(m_interactionMutex);
    const bool replied = m_interactionChanged.wait_for(lock, std::chrono::seconds(180), [this] {
        return m_interactionResult.has_value();
    });
    if (!replied) {
        m_interactionActive = false;
        m_interactionId.clear();
        return false;
    }

    const bool accepted = *m_interactionResult;
    m_interactionResult.reset();
    return accepted;
}

void PackageTask::completeInteraction(bool accepted) noexcept
{
    {
        std::lock_guard lock(m_interactionMutex);
        if (!m_interactionActive) {
            return;
        }
        m_interactionActive = false;
        m_interactionId.clear();
        m_interactionResult = accepted;
    }
    m_interactionChanged.notify_all();
}

bool PackageTask::authorizeCaller() noexcept
{
    if (!calledFromDBus() || m_callerContext.isPeerMode()) {
        return true;
    }

    if (QDBusContext::message().service() == m_callerContext.callerBusName()) {
        return true;
    }

    sendErrorReply(QDBusError::AccessDenied, QStringLiteral("not the task owner"));
    return false;
}

utils::error::Result<void> PackageTask::exposeOnDBus() noexcept
{
    LINGLONG_TRACE(fmt::format("expose task {} on dbus", taskID()));

    if (m_exposed) {
        return LINGLONG_OK;
    }

    auto *ptr = new linglong::adaptors::task::Task1(this);
    const auto *mo = ptr->metaObject();
    auto interfaceIndex = mo->indexOfClassInfo("D-Bus Interface");
    if (interfaceIndex == -1) {
        return LINGLONG_ERR("internal adaptor error");
    }
    auto ret =
      common::dbus::registerDBusObject(m_callerContext.connection, taskObjectPath().c_str(), this);
    if (!ret) {
        return LINGLONG_ERR(ret);
    }

    m_exposed = true;

    return LINGLONG_OK;
}

PackageTaskQueue::PackageTaskQueue(QObject *parent, size_t concurrency)
    : QObject(parent)
    , m_handle(std::make_shared<PackageTaskQueue *>(this))
    , concurrency(std::max(size_t{ 1 }, concurrency))
{
}

PackageTaskQueue::~PackageTaskQueue()
{
    cancelAll();
    wait();
}

void PackageTaskQueue::cancelAll()
{
    stopping = true;
    for (auto &task : m_taskQueue) {
        if (auto *package = dynamic_cast<PackageTask *>(task.get())) {
            package->completeInteraction(false);
            g_cancellable_cancel(package->cancellable());
        }
        task->updateState(api::types::v1::State::Canceled, "service stopping");
    }
}

void PackageTaskQueue::wait()
{
    for (auto &[task, worker] : m_running) {
        if (worker.joinable()) {
            worker.join();
        }
    }
}

void PackageTaskQueue::taskFinished(Task &task) noexcept
{
    LINGLONG_TRACE(fmt::format("task {} finished", task.taskID()));

    if (auto *packageTask = dynamic_cast<PackageTask *>(&task)) {
        packageTask->finish();
    }
}

void PackageTaskQueue::jobFinished(std::list<std::unique_ptr<Task>>::iterator taskIt)
{
    LINGLONG_TRACE("job finished");

    auto &task = **taskIt;
    auto &worker = m_running.at(&task);
    if (worker.joinable()) {
        worker.join();
    }
    m_running.erase(&task);

    if (auto target = task.advance()) {
        transferTaskTo(taskIt, *target);
    }

    tryRunTask();
}

void PackageTaskQueue::transferTaskTo(std::list<std::unique_ptr<Task>>::iterator taskIt,
                                      const QueueHandle &target)
{
    LINGLONG_TRACE("transfer task");

    auto &task = **taskIt;
    const auto handle = target.lock();
    auto *nextQueue = handle ? *handle : nullptr;
    if (!nextQueue) {
        task.reportError(LINGLONG_ERRV("next job queue no longer exists"));
        return;
    }

    if (nextQueue->stopping) {
        task.updateState(api::types::v1::State::Canceled, "task queue is stopping");
        return;
    }

    Q_ASSERT(QThread::currentThread() == nextQueue->thread());

    if (nextQueue == this) {
        m_taskQueue.splice(m_taskQueue.end(), m_taskQueue, taskIt);
        return;
    }

    if (auto *package = dynamic_cast<PackageTask *>(&task)) {
        QObject::disconnect(package,
                            &PackageTask::startRequested,
                            this,
                            &PackageTaskQueue::tryRunTask);
        QObject::disconnect(package,
                            &PackageTask::terminalStateReached,
                            this,
                            &PackageTaskQueue::tryRunTask);
    }

    nextQueue->enqueue(std::move(*taskIt));
    m_taskQueue.erase(taskIt);
}

// tryRunTask runs on PackageTaskQueue's thread
void PackageTaskQueue::tryRunTask()
{
    for (auto it = m_taskQueue.begin(); it != m_taskQueue.end();) {
        if (!m_running.count(it->get()) && (*it)->isTaskDone()) {
            taskFinished(**it);
            it = m_taskQueue.erase(it);
        } else {
            ++it;
        }
    }

    if (stopping) {
        return;
    }

    for (auto it = m_taskQueue.begin(); it != m_taskQueue.end() && m_running.size() < concurrency;
         ++it) {
        auto *task = it->get();
        if (m_running.count(task) || task->state() != api::types::v1::State::Queued) {
            continue;
        }
        auto taskIt = it;
        // Insert before starting: bookkeeping and completion are confined to the owner thread.
        auto &worker = m_running[task];
        worker = std::thread([this, taskIt, task] {
            prctl(PR_SET_NAME, "package-task", 0, 0, 0);
            task->runJob();
            QMetaObject::invokeMethod(
              this,
              [this, taskIt] {
                  jobFinished(taskIt);
              },
              Qt::QueuedConnection);
        });
    }
}

void PackageTaskQueue::enqueue(std::unique_ptr<Task> ownedTask)
{
    LINGLONG_TRACE(fmt::format("enqueue task {}", ownedTask->taskID()));

    auto &task = *ownedTask;
    if (auto *package = dynamic_cast<PackageTask *>(&task)) {
        QObject::connect(package,
                         &PackageTask::startRequested,
                         this,
                         &PackageTaskQueue::tryRunTask,
                         Qt::QueuedConnection);
        QObject::connect(package,
                         &PackageTask::terminalStateReached,
                         this,
                         &PackageTaskQueue::tryRunTask,
                         Qt::QueuedConnection);
    }

    m_taskQueue.emplace_back(std::move(ownedTask));
    QMetaObject::invokeMethod(
      this,
      [this] {
          tryRunTask();
      },
      Qt::QueuedConnection);
    LogD("task {} enqueued", task.taskID());
}

utils::error::Result<std::reference_wrapper<Task>>
PackageTaskQueue::getTask(const std::string &taskID) noexcept
{
    LINGLONG_TRACE(fmt::format("get task {}", taskID));

    auto it = std::find_if(m_taskQueue.begin(),
                           m_taskQueue.end(),
                           [taskID](const std::unique_ptr<Task> &task) {
                               return task->taskID() == taskID;
                           });
    if (it == m_taskQueue.end()) {
        return LINGLONG_ERR(fmt::format("task {} not found", taskID));
    }
    return **it;
}

} // namespace linglong::service
