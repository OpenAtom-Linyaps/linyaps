// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include <gtest/gtest.h>

#include "../../common/tempdir.h"
#include "common/test_process.h"
#include "linglong/repo/repository_write_lock.h"
#include "linglong/utils/filelock.h"

#include <chrono>
#include <filesystem>
#include <future>

#include <sys/wait.h>
#include <unistd.h>

namespace linglong::repo::test {
namespace fs = std::filesystem;

TEST(RepositoryWriteLockTest, RepositoryContextsSerializeWritersWithoutBlockingOtherRepositories)
{
    TempDir tempDir;
    using namespace std::chrono_literals;
    TempDir otherRoot;
    auto outer = std::make_unique<RepositoryWriteLock>(tempDir.path());
    ASSERT_TRUE(*outer);
    const auto alias = tempDir.path() / "alias";
    fs::create_directory_symlink(tempDir.path(), alias);
    EXPECT_TRUE(outer->owns(tempDir.path()));
    EXPECT_TRUE(outer->owns(alias));
    EXPECT_FALSE(outer->owns(otherRoot.path()));

    std::promise<void> started;
    auto waiting = std::async(std::launch::async, [&] {
        started.set_value();
        RepositoryWriteLock context(alias);
        return bool(context) && context.owns(tempDir.path());
    });
    started.get_future().wait();
    EXPECT_EQ(waiting.wait_for(50ms), std::future_status::timeout);
    auto independent = std::async(std::launch::async, [&] {
        RepositoryWriteLock context(otherRoot.path());
        return bool(context);
    });
    EXPECT_EQ(independent.wait_for(5s), std::future_status::ready);
    // Release before joining, even if a regression serialized different repositories.
    outer.reset();
    EXPECT_TRUE(waiting.get());
    EXPECT_TRUE(independent.get());
}

TEST(RepositoryWriteLockTest, RepositoryFileLockLastsForContextLifetime)
{
    TempDir tempDir;
    auto probe = [&](bool expectedAvailable) {
        linglong::test::TestProcess child({ "filelock",
                                            expectedAvailable ? "write-available" : "write-busy",
                                            (tempDir.path() / ".database.lock").string() });
        ASSERT_EQ(child.wait(), 0) << child.stderrOutput();
    };
    {
        RepositoryWriteLock lock(tempDir.path());
        ASSERT_TRUE(lock);
        probe(false);
    }
    probe(true);
}

TEST(RepositoryWriteLockTest, OwnershipCannotBeUsedFromAnotherThreadOrProcess)
{
    TempDir tempDir;
    RepositoryWriteLock lock(tempDir.path());
    ASSERT_TRUE(lock);
    auto otherThread = std::async(std::launch::async, [&] {
        return bool(lock) || lock.owns(tempDir.path());
    });
    EXPECT_FALSE(otherThread.get());

    const auto child = ::fork();
    ASSERT_NE(child, -1);
    if (child == 0) {
        ::_exit(bool(lock) || lock.owns(tempDir.path()) ? 1 : 0);
    }
    int status = 0;
    ASSERT_EQ(::waitpid(child, &status, 0), child);
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), 0);
}

TEST(RepositoryWriteLockTest, FailedFileLockCanBeAcquiredAfterTheBlockerIsRemoved)
{
    TempDir tempDir;
    const auto blocker = tempDir.path() / ".database.lock";
    ASSERT_TRUE(fs::create_directory(blocker));
    {
        RepositoryWriteLock failed(tempDir.path());
        EXPECT_FALSE(failed);
        EXPECT_FALSE(failed.owns(tempDir.path()));
    }

    ASSERT_TRUE(fs::remove(blocker));
    RepositoryWriteLock retried(tempDir.path());
    EXPECT_TRUE(retried);
    EXPECT_TRUE(retried.owns(tempDir.path()));
}

} // namespace linglong::repo::test
