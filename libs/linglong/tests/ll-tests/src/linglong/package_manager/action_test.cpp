/*
 * SPDX-FileCopyrightText: 2025 - 2026 UnionTech Software Technology Co., Ltd.
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "../../common/tempdir.h"
#include "linglong/package_manager/action.h"
#include "linglong/package_manager/package_manager.h"
#include "linglong/repo/ostree_repo.h"
#include "linglong/runtime/container_builder.h"
#include "ocppi/cli/crun/Crun.hpp"

#include <atomic>
#include <thread>
#include <vector>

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
        : repo::OSTreeRepo(path)
    {
    }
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

    utils::error::Result<void> prepare() override { return utils::error::Result<void>(); }

    utils::error::Result<void> doAction([[maybe_unused]] service::PackageTask &task) override
    {
        return utils::error::Result<void>();
    }
};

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
        pm = std::make_unique<service::PackageManager>(std::move(repoOwner),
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

    std::unique_ptr<TempDir> tempDir;
    std::unique_ptr<ocppi::cli::crun::Crun> cli;
    runtime::ContainerBuilder *containerBuilder{ nullptr };
    MockRepo *repo{ nullptr };
    std::unique_ptr<service::PackageManager> pm;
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

} // namespace
