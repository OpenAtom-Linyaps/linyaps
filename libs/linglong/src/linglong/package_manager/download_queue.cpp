// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "download_queue.h"

#include "linglong/repo/ostree_repo.h"
#include "linglong/utils/finally/finally.h"

#include <fmt/format.h>

#include <algorithm>
#include <optional>
#include <utility>

namespace linglong::service {
namespace {
bool cancelled(Task &task)
{
    return task.isTaskDone()
      || (task.cancellable() && g_cancellable_is_cancelled(task.cancellable()));
}

std::string downloadFailureMessage(const DownloadQueue::Request &request, const std::string &reason)
{
    return fmt::format("Failed to download {}/{}: {}",
                       request.source.reference.toString(),
                       request.module,
                       reason);
}
} // namespace

struct DownloadQueue::Job : Task
{
    Job(DownloadQueue &owner, Request request)
        : owner(owner)
        , request(std::move(request))
        , cancelFlag(g_cancellable_new())
        , progress{ this->request.estimatedBytes }
    {
    }

    ~Job() override { g_object_unref(cancelFlag); }

    GCancellable *cancellable() noexcept override { return cancelFlag; }

    void reportDataArrived(uint64_t bytes) noexcept override { owner.report(*this, bytes); }

    void reportDataHandled(uint, uint) noexcept override { }

    DownloadQueue &owner;
    Request request;
    GCancellable *cancelFlag;
    size_t subscribers{ 0 };
    Progress progress;
    uint64_t receivedBytes{ 0 };
    bool abandoning{ false };
    std::optional<utils::error::Result<repo::LayerItem>> result;
};

DownloadQueue::DownloadQueue(size_t concurrency, Fetcher fetch)
    : fetch(std::move(fetch))
{
    if (!this->fetch) {
        this->fetch = [](Task &task, const Request &request) {
            return repo::OSTreeRepo::downloadLayer(request.root,
                                                   task,
                                                   request.source,
                                                   request.module,
                                                   request.commit);
        };
    }
    for (size_t index = 0; index < std::max(size_t{ 1 }, concurrency); ++index) {
        workers.emplace_back([this] {
            run();
        });
    }
}

DownloadQueue::~DownloadQueue()
{
    shutdown();
}

std::string DownloadQueue::requestKey(const Request &request)
{
    return request.root.string() + ":"
      + request.source.repo.alias.value_or(request.source.repo.name) + ":" + request.source.repo.url
      + ":" + request.commit;
}

DownloadQueue::Session DownloadQueue::createSession(Task &task, std::vector<Request> requests)
{
    return Session(*this, task, std::move(requests));
}

DownloadQueue::Session::Session(DownloadQueue &queue, Task &task, std::vector<Request> requests)
    : queue(queue)
    , task(task)
{
    m_requests.reserve(requests.size());
    for (auto &request : requests) {
        if (progress.try_emplace(requestKey(request), Progress{ request.estimatedBytes }).second) {
            m_requests.push_back(std::move(request));
        }
    }
    if (!progress.empty()) {
        reportProgress();
    }
}

void DownloadQueue::Session::reportProgress()
{
    uint64_t total = 0;
    uint64_t completed = 0;
    uint64_t transferred = 0;
    for (const auto &[id, source] : progress) {
        total += source.totalBytes;
        completed += std::min(source.totalBytes, source.completedBytes);
        transferred += source.completedBytes;
    }
    if (total == 0) {
        completed = transferred;
    }
    if (reported && reported->totalBytes == total && reported->completedBytes == completed) {
        return;
    }
    reported = Progress{ total, completed };
    task.reportDataProgress(total, completed);
}

void DownloadQueue::report(Job &job, uint64_t bytes)
{
    {
        std::lock_guard lock(mutex);
        if (bytes > 0) {
            job.progress.completedBytes += bytes;
            job.receivedBytes += bytes;
        }
    }
    changed.notify_all();
}

utils::error::Result<DownloadQueue::Subscription> DownloadQueue::subscribe(Task &task,
                                                                           const Request &request)
{
    LINGLONG_TRACE("subscribe to a shared download");
    if (request.commit.empty()) {
        return LINGLONG_ERR(downloadFailureMessage(request, "download commit is missing"));
    }

    const auto identity = requestKey(request);
    std::unique_lock lock(mutex);
    // Session connects cancellation notifications before subscribing.
    changed.wait(lock, [&] {
        if (stopping || cancelled(task)) {
            return true;
        }
        const auto found = jobs.find(identity);
        return found == jobs.end() || !found->second->abandoning;
    });
    if (stopping || cancelled(task)) {
        return LINGLONG_ERR("download cancelled", utils::error::ErrorCode::Canceled);
    }

    auto found = jobs.find(identity);
    if (found == jobs.end()) {
        auto job = std::make_shared<Job>(*this, request);
        found = jobs.emplace(identity, job).first;
        pending.push_back(std::move(job));
    }
    auto &job = found->second;
    ++job->subscribers;
    Subscription subscription{ job, job->receivedBytes };

    lock.unlock();
    changed.notify_all();
    return subscription;
}

void DownloadQueue::release(const std::vector<Subscription> &subscriptions)
{
    std::vector<std::shared_ptr<Job>> cancel;
    {
        std::lock_guard lock(mutex);
        for (const auto &subscription : subscriptions) {
            const auto &job = subscription.job;
            --job->subscribers;
            if (job->subscribers == 0 && !job->result) {
                job->abandoning = true;
                cancel.push_back(job);
            }
        }

        // Only running downloads need to block retries until their worker exits.
        if (!cancel.empty()) {
            auto discarded = std::remove_if(pending.begin(), pending.end(), [&](const auto &job) {
                if (!job->abandoning) {
                    return false;
                }
                jobs.erase(requestKey(job->request));
                return true;
            });
            pending.erase(discarded, pending.end());
        }
    }
    for (const auto &job : cancel) {
        g_cancellable_cancel(job->cancelFlag);
    }
    changed.notify_all();
}

utils::error::Result<repo::LayerView>
DownloadQueue::Session::downloadRequests(const std::vector<Request> &requests)
{
    LINGLONG_TRACE("acquire shared downloads");

    std::vector<Subscription> subscriptions;
    auto unsubscribe = utils::finally::finally([&] {
        queue.release(subscriptions);
    });

    auto *cancellable = task.cancellable();
    gulong cancelHandler = 0;
    if (cancellable) {
        cancelHandler = g_cancellable_connect(cancellable,
                                              G_CALLBACK(+[](GCancellable *, gpointer data) {
                                                  auto *queue = static_cast<DownloadQueue *>(data);
                                                  // Serialize notification with predicate checks to
                                                  // avoid a lost cancellation.
                                                  std::lock_guard lock(queue->mutex);
                                                  queue->changed.notify_all();
                                              }),
                                              &queue,
                                              nullptr);
    }
    // Disconnect outside the pool lock: this waits for an in-flight callback to finish.
    auto disconnectCancellation = utils::finally::finally([&] {
        g_cancellable_disconnect(cancellable, cancelHandler);
    });

    for (const auto &request : requests) {
        auto subscription = queue.subscribe(task, request);
        if (!subscription) {
            return LINGLONG_ERR(subscription);
        }
        subscriptions.push_back(std::move(*subscription));
    }

    for (;;) {
        std::unique_lock lock(queue.mutex);
        if (queue.stopping || cancelled(task)) {
            return LINGLONG_ERR("download cancelled", utils::error::ErrorCode::Canceled);
        }

        uint64_t arrived = 0;
        bool progressChanged = false;
        bool complete = true;
        for (size_t i = 0; i < subscriptions.size(); ++i) {
            auto &subscription = subscriptions[i];
            const auto &job = *subscription.job;
            if (job.result && !job.result->has_value()) {
                // A shared job may have been started for a different ref of the same commit.
                const auto &error = job.result->error();
                return LINGLONG_ERR(downloadFailureMessage(requests[i], error.message()),
                                    error.code());
            }

            arrived += job.receivedBytes - subscription.receivedBytes;
            subscription.receivedBytes = job.receivedBytes;

            auto &current = progress.at(requestKey(job.request));
            if (current.totalBytes != job.progress.totalBytes
                || current.completedBytes != job.progress.completedBytes) {
                current = job.progress;
                progressChanged = true;
            }
            complete = complete && job.result.has_value();
        }

        if (arrived == 0 && !progressChanged && !complete) {
            // Check and wait under the same lock so updates and cancellation cannot be lost.
            queue.changed.wait(lock);
            continue;
        }
        lock.unlock();

        // Report from the waiting task's worker, without holding the pool lock.
        if (arrived > 0) {
            task.reportDataArrived(arrived);
        }

        if (progressChanged) {
            reportProgress();
        }
        if (complete) {
            repo::LayerView layers;
            for (const auto &subscription : subscriptions) {
                layers.push_back(**subscription.job->result);
            }
            return layers;
        }
    }
}

utils::error::Result<repo::LayerItem> DownloadQueue::Session::download(const Request &request)
{
    LINGLONG_TRACE("acquire shared layer");

    const auto identity = requestKey(request);
    const auto selected =
      std::find_if(m_requests.begin(), m_requests.end(), [&](const auto &entry) {
          return requestKey(entry) == identity;
      });
    if (selected == m_requests.end()) {
        return LINGLONG_ERR("request is not part of the download session");
    }

    auto result = downloadRequests({ *selected });
    if (!result) {
        return LINGLONG_ERR(result);
    }
    return std::move(result->front());
}

utils::error::Result<repo::LayerView> DownloadQueue::Session::download()
{
    return downloadRequests(m_requests);
}

utils::error::Result<repo::LayerView> DownloadQueue::download(Task &task,
                                                              const std::vector<Request> &requests)
{
    auto session = createSession(task, requests);
    return session.download();
}

utils::error::Result<repo::LayerItem> DownloadQueue::download(Task &task, const Request &request)
{
    auto session = createSession(task, { request });
    return session.download(request);
}

void DownloadQueue::run()
{
    for (;;) {
        std::shared_ptr<Job> job;
        {
            std::unique_lock lock(mutex);
            changed.wait(lock, [&] {
                return stopping || (!paused && !pending.empty());
            });
            if (stopping) {
                return;
            }
            job = std::move(pending.front());
            pending.pop_front();
            ++active;
        }

        g_autoptr(GMainContext) context = g_main_context_new();
        g_main_context_push_thread_default(context);
        auto pop = utils::finally::finally([&] {
            g_main_context_pop_thread_default(context);
        });
        auto result = fetch(*job, job->request);

        {
            std::lock_guard lock(mutex);
            if (result) {
                job->progress.completedBytes =
                  std::max(job->progress.completedBytes, job->progress.totalBytes);
            }
            job->result.emplace(std::move(result));
            --active;
            // Keep only in-flight jobs. A completed result does not prove that Prune has
            // retained its objects; a later request must let OSTree check its object store.
            auto found = jobs.find(requestKey(job->request));
            if (found != jobs.end() && found->second == job) {
                jobs.erase(found);
            }
        }
        changed.notify_all();
    }
}

DownloadQueue::Pause::Pause(DownloadQueue &owner)
    : owner(&owner)
{
    std::unique_lock lock(owner.mutex);
    ++owner.paused;
    owner.changed.wait(lock, [&] {
        return owner.active == 0;
    });
}

DownloadQueue::Pause::Pause(Pause &&other) noexcept
    : owner(std::exchange(other.owner, nullptr))
{
}

DownloadQueue::Pause::~Pause()
{
    if (owner) {
        std::lock_guard lock(owner->mutex);
        --owner->paused;
        owner->changed.notify_all();
    }
}

DownloadQueue::Pause DownloadQueue::pause()
{
    return Pause(*this);
}

void DownloadQueue::shutdown()
{
    std::vector<std::shared_ptr<Job>> cancel;
    {
        std::lock_guard lock(mutex);
        stopping = true;
        for (const auto &[identity, job] : jobs) {
            cancel.push_back(job);
        }
    }
    for (const auto &job : cancel) {
        g_cancellable_cancel(job->cancelFlag);
    }
    changed.notify_all();
    for (auto &worker : workers) {
        if (worker.joinable()) {
            worker.join();
        }
    }
}

} // namespace linglong::service
