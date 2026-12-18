/*
 * SPDX-FileCopyrightText: 2025 - 2026 UnionTech Software Technology Co., Ltd.
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "../../common/tempdir.h"
#include "linglong/api/types/v1/Generators.hpp"
#include "linglong/package/layer_dir.h"
#include "linglong/package_manager/action.h"
#include "linglong/package_manager/package_manager.h"
#include "linglong/repo/ostree_repo.h"
#include "linglong/runtime/container_builder.h"
#include "linglong/utils/finally/finally.h"
#include "ocppi/cli/crun/Crun.hpp"

#include <nlohmann/json.hpp>

#include <QCoreApplication>
#include <QEventLoop>
#include <QTimer>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <future>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

namespace linglong::runtime {
class ContainerBuilder;
}

namespace linglong::service {
class PackageTask;
}

using namespace linglong;
using ::testing::_;
using ::testing::Return;

namespace {

class MockRepo : public repo::OSTreeRepo
{
public:
    MockRepo(const std::filesystem::path &path)
        : repo::OSTreeRepo(
            path, api::types::v1::RepoConfigV2{ .defaultRepo = "", .repos = {}, .version = 2 })
    {
    }

    utils::error::Result<void> initialize() { return init(true); }

    MOCK_METHOD(utils::error::Result<std::vector<api::types::v1::RepositoryCacheLayersItem>>,
                listLocalBy,
                (const repo::repoCacheQuery &query),
                (override, const, noexcept));
    MOCK_METHOD(utils::error::Result<void>, prune, (), (override));
};

class MockAction : public service::Action
{
public:
    MockAction(service::PackageManager &pm,
               repo::OSTreeRepo &repo,
               api::types::v1::CommonOptions opts)
        : service::Action(pm, repo, opts)
    {
        setTaskName("mock_action");
    }

    using Action::getTaskMessage;
    using Action::setTaskMessage;
    using Action::setTaskName;

    utils::error::Result<service::ActionOperation>
    testActionOperation(const api::types::v1::PackageInfoV2 &target, bool extraModuleOnly)
    {
        return getActionOperation(target, extraModuleOnly);
    }

    utils::error::Result<void> prepare() override { return utils::error::Result<void>(); }

    utils::error::Result<void> doAction([[maybe_unused]] service::PackageTask &task) override
    {
        return utils::error::Result<void>();
    }
};

} // namespace

namespace linglong::service::tests {

class ActionTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        tempDir = std::make_unique<TempDir>();
        auto repoOwner = std::make_unique<MockRepo>(tempDir->path());
        repo = repoOwner.get();
        cli = ocppi::cli::crun::Crun::New(tempDir->path()).value();
        auto containerBuilderOwner = std::make_unique<runtime::ContainerBuilder>(*cli);
        containerBuilder = containerBuilderOwner.get();
        pm = std::make_unique<PackageManager>(std::move(repoOwner),
                                              std::move(containerBuilderOwner),
                                              nullptr);
        mockAction = std::make_unique<MockAction>(*pm, *repo, api::types::v1::CommonOptions());
    }

    void TearDown() override
    {
        mockAction.reset();
        pm.reset();
        cli.reset();
        tempDir.reset();
    }

    void setRepoLockPath(const std::filesystem::path &path) { pm->m_repoLockPath = path; }

    int getLockFd() const { return pm->lockFd; }

    void injectLockFd(int fd) { pm->lockFd = fd; }

    utils::error::Result<void> lockRepo()
    {
        const std::lock_guard lock(pm->m_repoLockMutex);
        return pm->lockRepo();
    }

    utils::error::Result<void> unlockRepo()
    {
        const std::lock_guard lock(pm->m_repoLockMutex);
        return pm->unlockRepo();
    }

    void deferredUninstall() { pm->deferredUninstall(); }

    utils::error::Result<bool> isRefBusy(const package::Reference &ref)
    {
        return pm->isRefBusy(ref);
    }

    std::unique_ptr<TempDir> tempDir;
    std::unique_ptr<ocppi::cli::crun::Crun> cli;
    runtime::ContainerBuilder *containerBuilder{ nullptr };
    MockRepo *repo{ nullptr };
    std::unique_ptr<PackageManager> pm;
    std::unique_ptr<MockAction> mockAction;
};

TEST_F(ActionTest, TaskTextSnapshotsSurviveLaterUpdates)
{
    EXPECT_EQ(mockAction->getTaskName(), "mock_action");
    EXPECT_TRUE(mockAction->getTaskMessage().empty());
    mockAction->setTaskName("Install application");
    mockAction->setTaskMessage(std::string(4096, 'a'));
    const auto name = mockAction->getTaskName();
    const auto message = mockAction->getTaskMessage();

    mockAction->setTaskName("Update application");
    mockAction->setTaskMessage(std::string(8192, 'b'));
    EXPECT_EQ(name, "Install application");
    EXPECT_EQ(message, std::string(4096, 'a'));
    EXPECT_EQ(mockAction->getTaskName(), "Update application");
    EXPECT_EQ(mockAction->getTaskMessage(), std::string(8192, 'b'));
}

TEST_F(ActionTest, TaskTextSupportsConcurrentReadersAndWriters)
{
    const std::string first(4096, 'a');
    const std::string second(8192, 'b');
    mockAction->setTaskName(first);
    mockAction->setTaskMessage(first);
    std::atomic<bool> start{ false };
    std::atomic<bool> valid{ true };
    std::vector<std::thread> threads;

    threads.emplace_back([&] {
        while (!start.load()) {
            std::this_thread::yield();
        }
        for (int i = 0; i < 3000; ++i) {
            const auto &text = i % 2 == 0 ? second : first;
            mockAction->setTaskName(text);
            mockAction->setTaskMessage(text);
        }
    });
    for (int reader = 0; reader < 3; ++reader) {
        threads.emplace_back([&] {
            while (!start.load()) {
                std::this_thread::yield();
            }
            for (int i = 0; i < 3000; ++i) {
                const auto name = mockAction->getTaskName();
                const auto message = mockAction->getTaskMessage();
                if ((name != first && name != second) || (message != first && message != second)) {
                    valid.store(false);
                }
            }
        });
    }
    start.store(true);
    for (auto &thread : threads) {
        thread.join();
    }
    EXPECT_TRUE(valid.load());
}

TEST_F(ActionTest, InstallNewApp)
{
    api::types::v1::PackageInfoV2 packageInfo = {
        .arch = std::vector<std::string>{ "x86_64" },
        .channel = "main",
        .id = "id1",
        .kind = "app",
        .packageInfoV2Module = "binary",
        .version = "1.0.0",
    };

    EXPECT_CALL(*repo, listLocalBy(_))
      .WillOnce(Return(std::vector<api::types::v1::RepositoryCacheLayersItem>{}));

    auto result = mockAction->testActionOperation(packageInfo, false);
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result->operation, service::ActionOperation::Policy::Install);
    EXPECT_EQ(result->kind, "app");
    EXPECT_EQ(result->oldRef, std::nullopt);
    EXPECT_EQ(result->newRef->reference.toString(), "main:id1/1.0.0/x86_64");
}

TEST_F(ActionTest, OverwriteApp)
{
    api::types::v1::PackageInfoV2 packageInfo = {
        .arch = std::vector<std::string>{ "x86_64" },
        .channel = "main",
        .id = "id1",
        .kind = "app",
        .packageInfoV2Module = "binary",
        .version = "1.0.0",
    };

    EXPECT_CALL(*repo, listLocalBy(_))
      .WillOnce(Return(std::vector<api::types::v1::RepositoryCacheLayersItem>{
        api::types::v1::RepositoryCacheLayersItem{
          .info = packageInfo,
        } }));

    auto result = mockAction->testActionOperation(packageInfo, false);
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result->operation, service::ActionOperation::Policy::Overwrite);
    EXPECT_EQ(result->kind, "app");
    EXPECT_EQ(result->oldRef->toString(), "main:id1/1.0.0/x86_64");
    EXPECT_EQ(result->newRef->reference.toString(), "main:id1/1.0.0/x86_64");
}

TEST_F(ActionTest, UpgradeApp)
{
    api::types::v1::PackageInfoV2 packageInfo = {
        .arch = std::vector<std::string>{ "x86_64" },
        .channel = "main",
        .id = "id1",
        .kind = "app",
        .packageInfoV2Module = "binary",
        .version = "2.0.0",
    };

    EXPECT_CALL(*repo, listLocalBy(_))
      .WillOnce(Return(std::vector<api::types::v1::RepositoryCacheLayersItem>{
        api::types::v1::RepositoryCacheLayersItem{ .info = {
                                                     .arch = std::vector<std::string>{ "x86_64" },
                                                     .channel = "main",
                                                     .id = "id1",
                                                     .kind = "app",
                                                     .packageInfoV2Module = "binary",
                                                     .version = "1.0.0",
                                                   } } }));

    auto result = mockAction->testActionOperation(packageInfo, false);
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result->operation, service::ActionOperation::Policy::Upgrade);
    EXPECT_EQ(result->kind, "app");
    EXPECT_EQ(result->oldRef->toString(), "main:id1/1.0.0/x86_64");
    EXPECT_EQ(result->newRef->reference.toString(), "main:id1/2.0.0/x86_64");
}

TEST_F(ActionTest, DowngradeApp)
{
    api::types::v1::PackageInfoV2 packageInfo = {
        .arch = std::vector<std::string>{ "x86_64" },
        .channel = "main",
        .id = "id1",
        .kind = "app",
        .packageInfoV2Module = "binary",
        .version = "1.0.0",
    };

    EXPECT_CALL(*repo, listLocalBy(_))
      .WillOnce(Return(std::vector<api::types::v1::RepositoryCacheLayersItem>{
        api::types::v1::RepositoryCacheLayersItem{ .info = {
                                                     .arch = std::vector<std::string>{ "x86_64" },
                                                     .channel = "main",
                                                     .id = "id1",
                                                     .kind = "app",
                                                     .packageInfoV2Module = "binary",
                                                     .version = "2.0.0",
                                                   } } }));

    auto result = mockAction->testActionOperation(packageInfo, false);
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result->operation, service::ActionOperation::Policy::Downgrade);
    EXPECT_EQ(result->kind, "app");
    EXPECT_EQ(result->oldRef->toString(), "main:id1/2.0.0/x86_64");
    EXPECT_EQ(result->newRef->reference.toString(), "main:id1/1.0.0/x86_64");
}

TEST_F(ActionTest, InstallLowVersionRuntime)
{
    api::types::v1::PackageInfoV2 packageInfo = {
        .arch = std::vector<std::string>{ "x86_64" },
        .channel = "main",
        .id = "id1",
        .kind = "runtime",
        .packageInfoV2Module = "binary",
        .version = "1.0.0",
    };

    EXPECT_CALL(*repo, listLocalBy(_))
      .WillOnce(Return(std::vector<api::types::v1::RepositoryCacheLayersItem>{
        api::types::v1::RepositoryCacheLayersItem{ .info = {
                                                     .arch = std::vector<std::string>{ "x86_64" },
                                                     .channel = "main",
                                                     .id = "id1",
                                                     .kind = "runtime",
                                                     .packageInfoV2Module = "binary",
                                                     .version = "2.0.0",
                                                   } } }));

    auto result = mockAction->testActionOperation(packageInfo, false);
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result->operation, service::ActionOperation::Policy::Install);
    EXPECT_EQ(result->kind, "runtime");
    EXPECT_EQ(result->oldRef, std::nullopt);
    EXPECT_EQ(result->newRef->reference.toString(), "main:id1/1.0.0/x86_64");
}

TEST_F(ActionTest, InstallHighVersionRuntime)
{
    api::types::v1::PackageInfoV2 packageInfo = {
        .arch = std::vector<std::string>{ "x86_64" },
        .channel = "main",
        .id = "id1",
        .kind = "runtime",
        .packageInfoV2Module = "binary",
        .version = "2.0.0",
    };

    EXPECT_CALL(*repo, listLocalBy(_))
      .WillOnce(Return(std::vector<api::types::v1::RepositoryCacheLayersItem>{
        api::types::v1::RepositoryCacheLayersItem{ .info = {
                                                     .arch = std::vector<std::string>{ "x86_64" },
                                                     .channel = "main",
                                                     .id = "id1",
                                                     .kind = "runtime",
                                                     .packageInfoV2Module = "binary",
                                                     .version = "1.0.0",
                                                   } } }));

    auto result = mockAction->testActionOperation(packageInfo, false);
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result->operation, service::ActionOperation::Policy::Install);
    EXPECT_EQ(result->kind, "runtime");
    EXPECT_EQ(result->oldRef, std::nullopt);
    EXPECT_EQ(result->newRef->reference.toString(), "main:id1/2.0.0/x86_64");
}

TEST_F(ActionTest, InstallSameRuntime)
{
    api::types::v1::PackageInfoV2 packageInfo = {
        .arch = std::vector<std::string>{ "x86_64" },
        .channel = "main",
        .id = "id1",
        .kind = "runtime",
        .packageInfoV2Module = "binary",
        .version = "1.0.0",
    };

    EXPECT_CALL(*repo, listLocalBy(_)).WillOnce(Return(std::vector<api::types::v1::RepositoryCacheLayersItem>{
        api::types::v1::RepositoryCacheLayersItem{
            .info = {
                .arch = std::vector<std::string>{ "x86_64" },
                .channel = "main",
                .id = "id1",
                .kind = "runtime",
                .packageInfoV2Module = "binary",
                .version = "2.0.0",
            }
        },
        api::types::v1::RepositoryCacheLayersItem{
            .info = {
                .arch = std::vector<std::string>{ "x86_64" },
                .channel = "main",
                .id = "id1",
                .kind = "runtime",
                .packageInfoV2Module = "binary",
                .version = "1.0.0",
            }
        }
    }));

    auto result = mockAction->testActionOperation(packageInfo, false);
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result->operation, service::ActionOperation::Policy::Overwrite);
    EXPECT_EQ(result->kind, "runtime");
    EXPECT_EQ(result->oldRef->toString(), "main:id1/1.0.0/x86_64");
    EXPECT_EQ(result->newRef->reference.toString(), "main:id1/1.0.0/x86_64");
}

TEST_F(ActionTest, PackageManagerRepoLockLifecycle)
{
    const auto lockFilePath = tempDir->path() / "test_repo_lifecycle.lock";
    {
        std::ofstream ofs(lockFilePath);
        ASSERT_TRUE(ofs.is_open());
    }

    setRepoLockPath(lockFilePath);

    // Initial state: not locked, unlockRepo returns success cleanly.
    EXPECT_EQ(getLockFd(), -1);
    EXPECT_TRUE(unlockRepo());
    EXPECT_EQ(getLockFd(), -1);

    // Acquire repo lock
    auto lockRet = lockRepo();
    ASSERT_TRUE(lockRet) << lockRet.error().message();
    EXPECT_NE(getLockFd(), -1);

    // Verify FD_CLOEXEC flag is set on the opened descriptor
    int flags = ::fcntl(getLockFd(), F_GETFD);
    ASSERT_NE(flags, -1);
    EXPECT_TRUE((flags & FD_CLOEXEC) != 0);

    // Re-entrant lock attempt must be rejected
    auto secondLock = lockRepo();
    EXPECT_FALSE(secondLock);

    // Unlocking releases the lock and resets lockFd to -1
    EXPECT_TRUE(unlockRepo());
    EXPECT_EQ(getLockFd(), -1);

    // Double unlock is safe and idempotent
    EXPECT_TRUE(unlockRepo());
    EXPECT_EQ(getLockFd(), -1);
}

TEST_F(ActionTest, PackageManagerRepoLockSerializesDeferredUninstallAndTask)
{
    const auto runtimeDir = tempDir->path() / "runtime";
    ASSERT_TRUE(std::filesystem::create_directory(runtimeDir));
    const auto lockFilePath = runtimeDir / "lock";
    {
        std::ofstream ofs(lockFilePath);
        ASSERT_TRUE(ofs.is_open());
    }
    setRepoLockPath(lockFilePath);

    const auto initialized = repo->initialize();
    ASSERT_TRUE(initialized) << initialized.error().message();
    const auto sourceLayer = tempDir->path() / "layer-source";
    ASSERT_TRUE(std::filesystem::create_directories(sourceLayer / "files"));
    api::types::v1::PackageInfoV2 info{};
    info.id = "org.example.RepoLockTest";
    info.channel = "main";
    info.version = "1.0.0";
    info.kind = "app";
    info.arch = { "x86_64" };
    info.packageInfoV2Module = "binary";
    {
        std::ofstream infoFile(sourceLayer / "info.json");
        infoFile << nlohmann::json(info).dump();
        ASSERT_TRUE(infoFile);
    }

    const auto ref = package::Reference::fromPackageInfo(info);
    ASSERT_TRUE(ref);
    const auto layer = repo->importLayerDir(package::LayerDir{ sourceLayer });
    ASSERT_TRUE(layer) << layer.error().message();
    const auto deployedLayer = repo->getLayerDir(*ref, info.packageInfoV2Module);
    ASSERT_TRUE(deployedLayer) << deployedLayer.error().message();
    const auto marked = repo->markDeleted(*ref, true, info.packageInfoV2Module);
    ASSERT_TRUE(marked) << marked.error().message();

    int argc = 1;
    char programName[] = "ll-tests";
    char *argv[] = { programName, nullptr };
    std::optional<QCoreApplication> app;
    if (!QCoreApplication::instance()) {
        app.emplace(argc, argv);
    }

    constexpr auto waitLimit = std::chrono::seconds(5);
    std::promise<void> pruningStarted;
    auto pruningStartedFuture = pruningStarted.get_future();
    std::promise<void> taskEnteringBusyCheck;
    auto taskEnteringBusyCheckFuture = taskEnteringBusyCheck.get_future();
    std::promise<utils::error::Result<bool>> taskResult;
    auto taskResultFuture = taskResult.get_future();

    PackageTaskQueue queue(nullptr);
    auto queuedTask = queue.addPackageTask([&](Task &task) {
        if (pruningStartedFuture.wait_for(waitLimit) != std::future_status::ready) {
            return;
        }
        taskEnteringBusyCheck.set_value();
        taskResult.set_value(isRefBusy(*ref));
        task.updateState(api::types::v1::State::Succeed, "busy check finished");
    });
    ASSERT_TRUE(queuedTask);
    QCoreApplication::processEvents();

    EXPECT_CALL(*repo, listLocalBy(_)).WillOnce([&](const repo::repoCacheQuery &query) {
        EXPECT_EQ(query.deleted, true);
        return repo->OSTreeRepo::listLocalBy(query);
    });
    EXPECT_CALL(*repo, prune()).WillOnce([&]() {
        EXPECT_FALSE(std::filesystem::exists(deployedLayer->path()));
        EXPECT_GE(getLockFd(), 0);

        const auto nested = isRefBusy(*ref);
        EXPECT_FALSE(nested);
        if (!nested) {
            EXPECT_THAT(nested.error().message(), ::testing::HasSubstr("already locked"));
        }

        pruningStarted.set_value();
        EXPECT_EQ(taskEnteringBusyCheckFuture.wait_for(waitLimit), std::future_status::ready);
        EXPECT_EQ(taskResultFuture.wait_for(std::chrono::milliseconds(100)),
                  std::future_status::timeout);
        auto pruned = repo->OSTreeRepo::prune();
        EXPECT_TRUE(pruned) << pruned.error().message();
        EXPECT_EQ(taskResultFuture.wait_for(std::chrono::seconds(0)), std::future_status::timeout);
        return pruned;
    });

    QEventLoop loop;
    QTimer::singleShot(0, &loop, [&] {
        deferredUninstall();
        loop.quit();
    });
    QTimer::singleShot(waitLimit, &loop, &QEventLoop::quit);
    loop.exec();

    ASSERT_EQ(taskResultFuture.wait_for(waitLimit), std::future_status::ready);
    const auto result = taskResultFuture.get();
    ASSERT_TRUE(result) << result.error().message();
    EXPECT_FALSE(*result);
    EXPECT_EQ(getLockFd(), -1);
}

TEST_F(ActionTest, PackageManagerRepoLockContentionNoLeak)
{
    const auto lockFilePath = tempDir->path() / "test_repo_contention.lock";
    {
        std::ofstream ofs(lockFilePath);
        ASSERT_TRUE(ofs.is_open());
    }

    setRepoLockPath(lockFilePath);

    int childReadyPipe[2]{ -1, -1 };
    int parentDonePipe[2]{ -1, -1 };
    pid_t pid = -1;

    auto closeFd = [](int &fd) {
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
    };

    // RAII cleanup guard established BEFORE pipe creation and fork
    auto cleanup = utils::finally::finally([&] {
        closeFd(childReadyPipe[0]);
        closeFd(childReadyPipe[1]);
        closeFd(parentDonePipe[0]);
        closeFd(parentDonePipe[1]);
        if (pid > 0) {
            ::kill(pid, SIGKILL);
            int status = 0;
            while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) { }
            pid = -1;
        }
    });

    ASSERT_EQ(::pipe(childReadyPipe), 0);
    ASSERT_EQ(::pipe(parentDonePipe), 0);

    pid = ::fork();
    ASSERT_GE(pid, 0);

    if (pid == 0) {
        // Child process
        closeFd(childReadyPipe[0]);
        closeFd(parentDonePipe[1]);

        int childFd = ::open(lockFilePath.c_str(), O_WRONLY | O_CLOEXEC);
        if (childFd == -1) {
            ::_exit(1);
        }

        struct flock locker{ .l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 0, .l_len = 0 };
        if (::fcntl(childFd, F_SETLK, &locker) == -1) {
            ::close(childFd);
            ::_exit(2);
        }

        char ready = 'R';
        ssize_t written = 0;
        do {
            written = ::write(childReadyPipe[1], &ready, sizeof(ready));
        } while (written < 0 && errno == EINTR);

        closeFd(childReadyPipe[1]);
        if (written != sizeof(ready)) {
            ::close(childFd);
            ::_exit(3);
        }

        char done = 0;
        ssize_t nread = 0;
        do {
            nread = ::read(parentDonePipe[0], &done, sizeof(done));
        } while (nread < 0 && errno == EINTR);

        closeFd(parentDonePipe[0]);
        ::close(childFd);
        ::_exit(0);
    }

    // Parent process
    closeFd(childReadyPipe[1]);
    closeFd(parentDonePipe[0]);

    // Wait until child has successfully acquired the lock
    char ready = 0;
    ssize_t nread = 0;
    do {
        nread = ::read(childReadyPipe[0], &ready, sizeof(ready));
    } while (nread < 0 && errno == EINTR);
    ASSERT_EQ(nread, 1);
    EXPECT_EQ(ready, 'R');
    closeFd(childReadyPipe[0]);

    // On Linux test environments, /proc/self/fd is available to verify file descriptors
    std::error_code ec;
    ASSERT_TRUE(std::filesystem::exists("/proc/self/fd", ec));

    auto countOpenFds = [](size_t &outCount) -> bool {
        std::error_code ec;
        std::filesystem::directory_iterator it("/proc/self/fd", ec);
        if (ec) {
            return false;
        }
        size_t count = 0;
        const std::filesystem::directory_iterator endIt;
        while (it != endIt) {
            ++count;
            it.increment(ec);
            if (ec) {
                return false;
            }
        }
        outCount = count;
        return true;
    };

    size_t fdsBefore = 0;
    ASSERT_TRUE(countOpenFds(fdsBefore));

    // With the child holding the lock, lockRepo() must fail and close descriptor immediately
    for (int i = 0; i < 5; ++i) {
        auto ret = lockRepo();
        EXPECT_FALSE(ret);
        if (!ret) {
            EXPECT_THAT(ret.error().message(), ::testing::HasSubstr("failed to lock"));
        }
        EXPECT_EQ(getLockFd(), -1);
    }

    size_t fdsAfter = 0;
    ASSERT_TRUE(countOpenFds(fdsAfter));
    RecordProperty("fds_before", std::to_string(fdsBefore));
    RecordProperty("fds_after", std::to_string(fdsAfter));
    EXPECT_EQ(fdsBefore, fdsAfter);

    // Signal child to release lock and exit
    char done = 'D';
    ssize_t written = 0;
    do {
        written = ::write(parentDonePipe[1], &done, sizeof(done));
    } while (written < 0 && errno == EINTR);
    EXPECT_EQ(written, 1);
    closeFd(parentDonePipe[1]);

    int status = 0;
    pid_t waitedPid = -1;
    do {
        waitedPid = ::waitpid(pid, &status, 0);
    } while (waitedPid < 0 && errno == EINTR);

    ASSERT_EQ(waitedPid, pid);

    // waitpid has already successfully reaped the child process, clear pid immediately
    // so cleanup guard does not try to kill a recycled PID if subsequent status assertions fail.
    pid = -1;

    ASSERT_TRUE(WIFEXITED(status));
    ASSERT_EQ(WEXITSTATUS(status), 0);

    // After child exits, repo lock is free and lockRepo() should succeed
    auto lockRet = lockRepo();
    EXPECT_TRUE(lockRet);
    EXPECT_NE(getLockFd(), -1);
    EXPECT_TRUE(unlockRepo());
    EXPECT_EQ(getLockFd(), -1);
}

TEST_F(ActionTest, PackageManagerRepoUnlockFailureCleansUpAndResets)
{
    const auto lockFilePath = tempDir->path() / "test_repo_unlock_failure.lock";
    {
        std::ofstream ofs(lockFilePath);
        ASSERT_TRUE(ofs.is_open());
    }
    setRepoLockPath(lockFilePath);

    // Linux accepts F_GETFD on O_PATH descriptors and rejects record locking with EBADF.
    const int testFd = ::open(lockFilePath.c_str(), O_PATH | O_CLOEXEC);
    ASSERT_GE(testFd, 0);
    injectLockFd(testFd);
    ASSERT_EQ(::fcntl(testFd, F_GETFD), FD_CLOEXEC);
    struct flock unlocker{ .l_type = F_UNLCK, .l_whence = SEEK_SET, .l_start = 0, .l_len = 0 };
    ASSERT_EQ(::fcntl(testFd, F_SETLK, &unlocker), -1);
    ASSERT_EQ(errno, EBADF);

    const auto unlockRet = unlockRepo();
    const int flags = ::fcntl(testFd, F_GETFD);
    const int fdError = errno;
    if (flags != -1 && getLockFd() == -1) {
        ::close(testFd);
    }
    ASSERT_FALSE(unlockRet);
    EXPECT_THAT(unlockRet.error().message(), ::testing::HasSubstr("failed to unlock"));
    EXPECT_EQ(getLockFd(), -1);
    EXPECT_EQ(flags, -1);
    EXPECT_EQ(fdError, EBADF);

    EXPECT_TRUE(unlockRepo());
    ASSERT_TRUE(lockRepo());
    EXPECT_TRUE(unlockRepo());
}

} // namespace linglong::service::tests
