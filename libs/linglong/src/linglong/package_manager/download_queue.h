// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#pragma once

#include "linglong/package/reference.h"
#include "linglong/package_manager/task.h"
#include "linglong/repo/repo_cache.h"

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace linglong::service {

// Object downloads only: workers do not access the installation database or post to task queues.
class DownloadQueue
{
    struct Progress
    {
        uint64_t totalBytes{ 0 };
        uint64_t completedBytes{ 0 };
    };

public:
    struct Request
    {
        std::filesystem::path root;
        package::ReferenceWithRepo source;
        std::string module;
        std::string commit;
        uint64_t estimatedBytes{ 0 };
    };

    // One operation's downloads and cumulative progress. Use from one caller at a time.
    // The queue and task must outlive the session.
    class Session
    {
    public:
        Session(DownloadQueue &queue, Task &task, std::vector<Request> requests);
        Session(const Session &) = delete;
        Session &operator=(const Session &) = delete;

        const std::vector<Request> &requests() const noexcept { return m_requests; }

        // Sequential calls retain progress for previously completed requests.
        utils::error::Result<repo::LayerItem> download(const Request &request);
        // Submit all planned requests concurrently.
        utils::error::Result<repo::LayerView> download();

    private:
        utils::error::Result<repo::LayerView>
        downloadRequests(const std::vector<Request> &requests);
        void reportProgress();

        DownloadQueue &queue;
        Task &task;
        std::vector<Request> m_requests;
        std::map<std::string, Progress> progress;
        std::optional<Progress> reported;
    };

    using Fetcher = std::function<utils::error::Result<repo::LayerItem>(Task &, const Request &)>;

    explicit DownloadQueue(size_t concurrency = 3, Fetcher fetch = {});
    ~DownloadQueue();

    Session createSession(Task &task, std::vector<Request> requests);

    // Events are reported on the waiting caller's worker, outside the pool lock.
    utils::error::Result<repo::LayerView> download(Task &task,
                                                   const std::vector<Request> &requests);
    utils::error::Result<repo::LayerItem> download(Task &task, const Request &request);

    static std::string requestKey(const Request &request);

    class Pause
    {
    public:
        explicit Pause(DownloadQueue &owner);
        Pause(Pause &&other) noexcept;
        Pause(const Pause &) = delete;
        Pause &operator=(const Pause &) = delete;
        ~Pause();

    private:
        DownloadQueue *owner;
    };

    // Block new physical pulls and wait for running pulls to finish. Subscribers may still queue.
    Pause pause();
    void shutdown();

private:
    struct Job;

    struct Subscription
    {
        std::shared_ptr<Job> job;
        uint64_t receivedBytes;
    };

    void run();
    void report(Job &job, uint64_t bytes);
    utils::error::Result<Subscription> subscribe(Task &task, const Request &request);
    void release(const std::vector<Subscription> &subscriptions);

    std::mutex mutex;
    std::condition_variable changed;
    std::map<std::string, std::shared_ptr<Job>> jobs;
    std::deque<std::shared_ptr<Job>> pending;
    std::vector<std::thread> workers;
    Fetcher fetch;
    unsigned paused{ 0 };
    unsigned active{ 0 };
    bool stopping{ false };
};

} // namespace linglong::service
