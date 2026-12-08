// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include <gtest/gtest.h>

#include "linglong/package_manager/download_queue.h"

using namespace linglong;
using service::DownloadQueue;

namespace {
class RecordingTask : public service::Task
{
public:
    void reportDataProgress(uint64_t total, uint64_t completed) noexcept override
    {
        totalBytes = total;
        completedBytes = completed;
        ++progressEvents;
    }

    void reportDataArrived(uint64_t bytes) noexcept override { receivedBytes += bytes; }

    uint64_t totalBytes{ 0 };
    uint64_t completedBytes{ 0 };
    uint64_t receivedBytes{ 0 };
    unsigned int progressEvents{ 0 };
};

DownloadQueue::Request request(const std::string &commit, uint64_t total)
{
    return { "/tmp/download-session-test",
             { api::types::v1::Repo{ .name = "stable", .url = "https://example.com/repo" },
               package::Reference::parse("main:org.example/1.0.0/x86_64").value() },
             "binary",
             commit,
             total };
}
} // namespace

TEST(DownloadSession, SequentialModulesAndReferencesKeepTheOperationsProgress)
{
    unsigned int started = 0;
    DownloadQueue queue(3,
                        [&](service::Task &task, const DownloadQueue::Request &req)
                          -> utils::error::Result<repo::LayerItem> {
                            ++started;
                            task.reportDataArrived(req.estimatedBytes);
                            repo::LayerItem item;
                            item.commit = req.commit;
                            return item;
                        });
    auto binary = request("binary", 100);
    auto develop = request("develop", 200);
    develop.module = "develop";
    auto app = request("app", 300);
    app.source.reference = package::Reference::parse("main:org.app/2.0.0/x86_64").value();
    RecordingTask task;
    auto session = queue.createSession(task, { binary, develop, app });
    EXPECT_EQ(task.totalBytes, 600);
    EXPECT_EQ(task.completedBytes, 0);
    EXPECT_EQ(started, 0);

    ASSERT_TRUE(session.download(binary));
    EXPECT_EQ(task.totalBytes, 600);
    EXPECT_EQ(task.completedBytes, 100);
    EXPECT_EQ(task.receivedBytes, 100);
    EXPECT_EQ(started, 1);

    ASSERT_TRUE(session.download(develop));
    EXPECT_EQ(task.totalBytes, 600);
    EXPECT_EQ(task.completedBytes, 300);
    EXPECT_EQ(task.receivedBytes, 300);
    EXPECT_EQ(started, 2);

    ASSERT_TRUE(session.download(app));
    EXPECT_EQ(task.totalBytes, 600);
    EXPECT_EQ(task.completedBytes, 600);
    EXPECT_EQ(task.receivedBytes, 600);
    EXPECT_EQ(started, 3);
}

TEST(DownloadSession, DuplicateRequestsCountOnlyOnce)
{
    DownloadQueue queue(1,
                        [](service::Task &, const DownloadQueue::Request &req)
                          -> utils::error::Result<repo::LayerItem> {
                            repo::LayerItem item;
                            item.commit = req.commit;
                            return item;
                        });
    RecordingTask task;
    const auto planned = request("one", 100);
    auto session = queue.createSession(task, { planned, planned });
    EXPECT_EQ(session.requests().size(), 1);
    EXPECT_EQ(task.totalBytes, 100);

    auto acquired = session.download();
    ASSERT_TRUE(acquired);
    EXPECT_EQ(acquired->size(), 1);
    EXPECT_EQ(task.completedBytes, 100);
    EXPECT_EQ(task.receivedBytes, 0);
}

TEST(DownloadSession, UnplannedRequestDoesNotStartADownloadOrChangeProgress)
{
    unsigned int started = 0;
    DownloadQueue queue(1,
                        [&](service::Task &, const DownloadQueue::Request &req)
                          -> utils::error::Result<repo::LayerItem> {
                            ++started;
                            repo::LayerItem item;
                            item.commit = req.commit;
                            return item;
                        });
    RecordingTask task;
    auto session = queue.createSession(task, { request("one", 100) });

    EXPECT_FALSE(session.download(request("other", 200)));
    EXPECT_EQ(started, 0);
    EXPECT_EQ(task.totalBytes, 100);
    EXPECT_EQ(task.completedBytes, 0);
    EXPECT_EQ(task.progressEvents, 1);
}
