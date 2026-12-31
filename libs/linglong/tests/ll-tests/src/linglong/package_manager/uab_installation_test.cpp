/*
 * SPDX-FileCopyrightText: 2025 - 2026 UnionTech Software Technology Co., Ltd.
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "../../common/layer_query_matchers.h"
#include "../../common/tempdir.h"
#include "linglong/api/types/v1/Generators.hpp"
#include "linglong/api/types/v1/PackageInfoV2.hpp"
#include "linglong/api/types/v1/UabLayer.hpp"
#include "linglong/package/architecture.h"
#include "linglong/package/reference.h"
#include "linglong/package/uab_packager.h"
#include "linglong/package_manager/uab_installation.h"
#include "linglong/repo/ostree_repo.h"
#include "linglong/runtime/container_builder.h"
#include "linglong/utils/error/error.h"
#include "linglong/utils/finally/finally.h"
#include "ocppi/cli/crun/Crun.hpp"

#include <fstream>
#include <functional>

#include <fcntl.h>
#include <unistd.h>

using namespace linglong;
using linglong::service::UabInstallationAction;
using repo::LocalResolvePolicy;
using ::testing::_;
using ::testing::Return;

class MockOSTreeRepo : public repo::OSTreeRepo
{
public:
    MOCK_METHOD(utils::error::Result<void>,
                prepareModules,
                (service::Task & task,
                 const package::Reference &ref,
                 const std::vector<std::string> &modules,
                 const repo::ModuleSources &,
                 repo::LayerView *,
                 repo::AppVersionPolicy),
                (override, noexcept));

    MockOSTreeRepo(const std::filesystem::path &path)
        : repo::OSTreeRepo(path)
    {
    }

    MOCK_METHOD(utils::error::Result<package::Reference>,
                resolveLocal,
                (const package::FuzzyReference &fuzzyRef, LocalResolvePolicy),
                (override, const, noexcept));

    MOCK_METHOD(std::vector<repo::LayerItem>,
                queryLayers,
                (const repo::LayerQuery &query),
                (override, const, noexcept));

    MOCK_METHOD(utils::error::Result<repo::LayerItem>,
                getLayerItem,
                (const package::Reference &ref, std::string module),
                (override, const, noexcept));

    MOCK_METHOD(utils::error::Result<repo::RefMetaData>,
                fetchRefMetaData,
                (const package::ReferenceWithRepo &ref, const std::string &module, bool getInfo),
                (override, noexcept));

    MOCK_METHOD(utils::error::Result<repo::RefStatistics>,
                getRefStatistics,
                (const repo::RefMetaData &meta),
                (override, const, noexcept));
};

namespace {
api::types::v1::UabLayer create_layer(const std::string &id,
                                      const std::string &version,
                                      const std::string &channel,
                                      const std::string &kind)
{
    auto currentArch = package::Architecture::currentCPUArchitecture().toString();
    api::types::v1::UabLayer layer;
    layer.minified = false;
    layer.info.id = id;
    layer.info.version = version;
    layer.info.channel = channel;
    layer.info.kind = kind;
    layer.info.packageInfoV2Module = "binary";
    layer.info.arch = { currentArch };
    return layer;
}
} // namespace

TEST(CheckDistributionModeUABLayers, ArchMismatch)
{
    std::vector<api::types::v1::UabLayer> layers;
    api::types::v1::UabLayer layer;
    // An arch that doesn't match current arch
    layer.minified = false;
    layer.info.arch = { "non-existent-arch" };
    layers.push_back(layer);

    auto result = UabInstallationAction::checkDistributionModeUABLayers(layers);
    EXPECT_FALSE(result.has_value());
}

TEST(CheckDistributionModeUABLayers, MissingArchitecture)
{
    auto layer = create_layer("id1", "1.0.0", "main", "app");
    layer.info.packageInfoV2Module = "binary";
    layer.info.arch.clear();

    auto result = UabInstallationAction::checkDistributionModeUABLayers({ layer });
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(), testing::HasSubstr("missing architecture"));
}

TEST(CheckDistributionModeUABLayers, RejectsPathComponents)
{
    for (const auto &value : { std::string("."),
                               std::string(".."),
                               std::string("../x"),
                               std::string("/absolute"),
                               std::string("a/b"),
                               std::string("name\0suffix", 11) }) {
        auto layer = create_layer("org.example.app", "1.0.0", "main", "app");
        layer.info.id = value;
        auto result = UabInstallationAction::checkDistributionModeUABLayers({ layer });
        ASSERT_FALSE(result.has_value());
        EXPECT_THAT(result.error().message(), testing::HasSubstr("invalid uab layer id"));

        layer.info.id = "org.example.app";
        layer.info.packageInfoV2Module = value;
        auto moduleResult = UabInstallationAction::checkDistributionModeUABLayers({ layer });
        ASSERT_FALSE(moduleResult.has_value());
        EXPECT_THAT(moduleResult.error().message(), testing::HasSubstr("invalid uab layer module"));
    }
}

TEST(CheckDistributionModeUABLayers, RejectsEmptyOrUnparsableMetadataFields)
{
    using Mutator = void (*)(api::types::v1::UabLayer &);

    struct TestCase
    {
        const char *name;
        Mutator mutate;
        const char *expectedMessage;
    };

    const TestCase cases[] = {
        { "id",
          [](api::types::v1::UabLayer &layer) {
              layer.info.id.clear();
          },
          "missing id" },
        { "channel",
          [](api::types::v1::UabLayer &layer) {
              layer.info.channel.clear();
          },
          "missing channel" },
        { "empty version",
          [](api::types::v1::UabLayer &layer) {
              layer.info.version.clear();
          },
          "missing version" },
        { "unparsable version",
          [](api::types::v1::UabLayer &layer) {
              layer.info.version = ".";
          },
          "parse version failed" },
        { "kind",
          [](api::types::v1::UabLayer &layer) {
              layer.info.kind.clear();
          },
          "missing kind" },
        { "module",
          [](api::types::v1::UabLayer &layer) {
              layer.info.packageInfoV2Module.clear();
          },
          "missing module" },
    };

    for (const auto &testCase : cases) {
        SCOPED_TRACE(testCase.name);
        auto layer = create_layer("id1", "1.0.0", "main", "app");
        testCase.mutate(layer);

        auto result = UabInstallationAction::checkDistributionModeUABLayers({ layer });
        ASSERT_FALSE(result.has_value());
        EXPECT_THAT(result.error().message(), testing::HasSubstr(testCase.expectedMessage));
    }
}

TEST(CheckDistributionModeUABLayers, ValidatesLaterLayersAndArchitectures)
{
    auto binary = create_layer("org.example.app", "1.0.0", "main", "app");
    auto extra = binary;
    extra.info.packageInfoV2Module = "develop";
    const auto other = binary.info.arch.front() == "x86_64" ? "arm64" : "x86_64";
    extra.info.arch.push_back(other);
    EXPECT_TRUE(UabInstallationAction::checkDistributionModeUABLayers({ binary, extra }));
    extra.info.arch.back() = "unknown-arch";
    EXPECT_FALSE(UabInstallationAction::checkDistributionModeUABLayers({ binary, extra }));
    extra.info.arch.clear();
    EXPECT_FALSE(UabInstallationAction::checkDistributionModeUABLayers({ binary, extra }));
}

TEST(CheckDistributionModeUABLayers, DuplicateExtraModules)
{
    auto extra = create_layer("id1", "1.0.0", "main", "app");
    extra.info.packageInfoV2Module = "develop";

    auto result = UabInstallationAction::checkDistributionModeUABLayers({ extra, extra });
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(), testing::HasSubstr("duplicate module"));
}

TEST(CheckDistributionModeUABLayers, BinaryAndRuntimeAreBothMainModules)
{
    auto binary = create_layer("id1", "1.0.0", "main", "app");
    binary.info.packageInfoV2Module = "binary";
    auto runtime = binary;
    runtime.info.packageInfoV2Module = "runtime";

    auto result = UabInstallationAction::checkDistributionModeUABLayers({ binary, runtime });
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(), testing::HasSubstr("more than one main module"));
}

TEST(CheckDistributionModeUABLayers, DifferentIds)
{
    std::vector<api::types::v1::UabLayer> layers;
    auto currentArch = package::Architecture::currentCPUArchitecture().toString();

    api::types::v1::UabLayer layer1;
    layer1.minified = false;
    layer1.info.arch = { currentArch };
    layer1.info.id = "id1";
    layers.push_back(layer1);

    api::types::v1::UabLayer layer2;
    layer2.minified = false;
    layer2.info.arch = { currentArch };
    layer2.info.id = "id2";
    layers.push_back(layer2);

    auto result = UabInstallationAction::checkDistributionModeUABLayers(layers);
    EXPECT_FALSE(result.has_value());
}

TEST(CheckDistributionModeUABLayers, DifferentVersions)
{
    std::vector<api::types::v1::UabLayer> layers;
    auto currentArch = package::Architecture::currentCPUArchitecture().toString();

    api::types::v1::UabLayer layer1;
    layer1.minified = false;
    layer1.info.arch = { currentArch };
    layer1.info.id = "id1";
    layer1.info.version = "1.0.0";
    layers.push_back(layer1);

    api::types::v1::UabLayer layer2;
    layer2.minified = false;
    layer2.info.arch = { currentArch };
    layer2.info.id = "id1";
    layer2.info.version = "2.0.0";
    layers.push_back(layer2);

    auto result = UabInstallationAction::checkDistributionModeUABLayers(layers);
    EXPECT_FALSE(result.has_value());
}

TEST(CheckDistributionModeUABLayers, ExtraModuleWithBinary)
{
    std::vector<api::types::v1::UabLayer> layers;
    auto currentArch = package::Architecture::currentCPUArchitecture().toString();

    api::types::v1::UabLayer layer1;
    layer1.minified = false;
    layer1.info.kind = "app";
    layer1.info.channel = "main";
    layer1.info.arch = { currentArch };
    layer1.info.id = "id1";
    layer1.info.version = "1.0.0";
    layer1.info.packageInfoV2Module = "extra";
    layers.push_back(layer1);

    api::types::v1::UabLayer layer2;
    layer2.minified = false;
    layer2.info.kind = "app";
    layer2.info.channel = "main";
    layer2.info.arch = { currentArch };
    layer2.info.id = "id1";
    layer2.info.version = "1.0.0";
    layer2.info.packageInfoV2Module = "binary";
    layers.push_back(layer2);

    auto result = UabInstallationAction::checkDistributionModeUABLayers(layers);
    EXPECT_TRUE(result.has_value());
}

TEST(CheckDistributionModeUABLayers, ExtraModulesAreValidContentWithoutInstalledMain)
{
    auto extra = create_layer("id1", "1.0.0", "main", "app");
    extra.info.packageInfoV2Module = "develop";

    EXPECT_TRUE(UabInstallationAction::checkDistributionModeUABLayers({ extra }));
}

TEST(CheckDistributionModeUABLayers, NoLayers)
{
    std::vector<api::types::v1::UabLayer> layers;
    auto result = UabInstallationAction::checkDistributionModeUABLayers(layers);
    EXPECT_FALSE(result.has_value());
}

TEST(CheckDistributionModeUABLayers, DifferentChannels)
{
    auto binary = create_layer("id1", "1.0.0", "main", "app");
    binary.info.packageInfoV2Module = "binary";
    auto develop = create_layer("id1", "1.0.0", "testing", "app");
    develop.info.packageInfoV2Module = "develop";

    EXPECT_FALSE(UabInstallationAction::checkDistributionModeUABLayers({ binary, develop }));
}

TEST(CheckDistributionModeUABLayers, BothAppAndOtherLayers)
{
    for (const bool appFirst : { false, true }) {
        SCOPED_TRACE(appFirst);
        std::vector<api::types::v1::UabLayer> layers = {
            create_layer("id1", "1.0.0", "main", appFirst ? "app" : "runtime"),
            create_layer("id1", "1.0.0", "main", appFirst ? "runtime" : "app")
        };
        auto result = UabInstallationAction::checkDistributionModeUABLayers(layers);
        EXPECT_FALSE(result.has_value());
    }
}

TEST(CheckDistributionModeUABLayers, OnlyAppLayers)
{
    auto layer = create_layer("id1", "1.0.0", "main", "app");
    layer.info.packageInfoV2Module = "binary";
    std::vector<api::types::v1::UabLayer> layers = { layer };
    auto result = UabInstallationAction::checkDistributionModeUABLayers(layers);
    EXPECT_TRUE(result.has_value());
}

TEST(CheckDistributionModeUABLayers, OnlyOtherLayers)
{
    auto layer = create_layer("id1", "1.0.0", "main", "runtime");
    layer.info.packageInfoV2Module = "runtime";
    std::vector<api::types::v1::UabLayer> layers = { layer };
    auto result = UabInstallationAction::checkDistributionModeUABLayers(layers);
    EXPECT_TRUE(result.has_value());
}

TEST(CheckDistributionModeUABLayers, ConstrainFailOnAppLayers)
{
    std::vector<api::types::v1::UabLayer> layers = { create_layer("id1", "1.0.0", "main", "app"),
                                                     create_layer("id2", "1.0.0", "main", "app") };
    auto result = UabInstallationAction::checkDistributionModeUABLayers(layers);
    EXPECT_FALSE(result.has_value());
}

TEST(CheckDistributionModeUABLayers, ConstrainFailOnOtherLayers)
{
    std::vector<api::types::v1::UabLayer> layers = {
        create_layer("id1", "1.0.0", "main", "runtime"),
        create_layer("id1", "2.0.0", "main", "runtime")
    };
    auto result = UabInstallationAction::checkDistributionModeUABLayers(layers);
    EXPECT_FALSE(result.has_value());
}

namespace linglong::service {

class MockUabPackageManager : public PackageManager
{
public:
    using PackageManager::PackageManager;

    MOCK_METHOD(utils::error::Result<void>,
                publishRef,
                (const package::Reference &ref, const repo::LayerView &view),
                (override, noexcept));

    MOCK_METHOD(utils::error::Result<void>,
                importLayers,
                (const package::Reference &ref,
                 const std::vector<repo::OSTreeRepo::LayerImport> &sources,
                 repo::LayerView *),
                (override, noexcept));

    MOCK_METHOD(utils::error::Result<bool>,
                uninstallRef,
                (const package::Reference &ref),
                (override, noexcept));
    MOCK_METHOD(utils::error::Result<bool>,
                cleanupOtherAppVersions,
                (const package::Reference &ref),
                (override, noexcept));
    MOCK_METHOD(utils::error::Result<void>,
                executePostInstallHooks,
                (const package::Reference &ref, const std::string &module),
                (override, noexcept));
    MOCK_METHOD(utils::error::Result<void>,
                pruneUnusedDependencies,
                (const DependencySet &),
                (override, noexcept));
    MOCK_METHOD(utils::error::Result<std::optional<package::ReferenceWithRepo>>,
                needToInstall,
                (const std::string &ref, const package::Architecture &),
                (override));
};

class UabInstallationTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        auto repoOwner = std::make_unique<testing::NiceMock<MockOSTreeRepo>>(tempDir.path());
        repo = repoOwner.get();
        cli = ocppi::cli::crun::Crun::New(tempDir.path()).value();
        auto builder = std::make_unique<runtime::ContainerBuilder>(*cli);
        pm = std::make_unique<testing::NiceMock<MockUabPackageManager>>(std::move(repoOwner),
                                                                        std::move(builder),
                                                                        nullptr);

        ON_CALL(*pm, uninstallRef(_)).WillByDefault([](const auto &) {
            return utils::error::Result<bool>{ true };
        });
        ON_CALL(*pm, cleanupOtherAppVersions(_)).WillByDefault([](const auto &) {
            return utils::error::Result<bool>{ false };
        });
        ON_CALL(*repo, getLayerItem(_, _))
          .WillByDefault([](const auto &, const auto &) -> utils::error::Result<repo::LayerItem> {
              LINGLONG_TRACE("query missing uab module");
              return LINGLONG_ERR("not installed");
          });
        ON_CALL(*pm, needToInstall(_, _))
          .WillByDefault(
            [](const auto &,
               const auto &) -> utils::error::Result<std::optional<package::ReferenceWithRepo>> {
                return std::nullopt;
            });
        task.setState(api::types::v1::State::Processing);
    }

    utils::error::Result<void> prepareInstall(const std::vector<api::types::v1::UabLayer> &layers,
                                              api::types::v1::CommonOptions options = {
                                                .skipInteraction = true })
    {
        action = UabInstallationAction::create(-1, *pm, *repo, options);
        std::vector<api::types::v1::PackageInfoV2> modules;
        for (const auto &layer : layers) {
            modules.push_back(layer.info);
        }
        return action->prepareInstall(task, modules);
    }

    utils::error::Result<void>
    installPreparedLayers(std::vector<api::types::v1::UabLayer> layers = {})
    {
        action->uabLayers = std::move(layers);
        action->uabMountPoint = tempDir.path() / "unpacked";
        task.resetProgress();
        task.updateProgress(10);
        auto progress = action->beginUnpack(task);
        progress.next().updateProgress(100);
        return action->installDistributionModeUAB(task, progress);
    }

    utils::error::Result<void> postInstall() { return action->postInstall(task); }

    void stageUnpackedLayer(const api::types::v1::UabLayer &layer)
    {
        auto file = package::UABFile::loadFromFile("/proc/self/exe");
        ASSERT_TRUE(file);
        action->uabFile = std::move(*file);

        const auto dir =
          tempDir.path() / "unpacked" / "layers" / layer.info.id / layer.info.packageInfoV2Module;
        ASSERT_TRUE(std::filesystem::create_directories(dir));
        std::ofstream{ dir / "info.json" } << nlohmann::json(layer.info).dump();
    }

    void expectReadyPrimary(api::types::v1::PackageInfoV2 info,
                            const std::string &module = "binary")
    {
        info.packageInfoV2Module = module;
        const auto ref = package::Reference::fromPackageInfo(info).value();
        EXPECT_CALL(*repo, getLayerItem(ref, "binary"))
          .WillOnce(
            Return(repo::LayerItem{ .info = std::move(info), .state = repo::LayerState::Ready }));
    }

    std::size_t dependencyCount() const { return action->dependencies.size(); }

    package::ReferenceWithRepo baseDependency()
    {
        auto info = create_layer("base", "1.0.0", "main", "runtime").info;
        return { .reference = package::Reference::fromPackageInfo(info).value() };
    }

    api::types::v1::UabLayer layer(const std::string &version = "1.0.0",
                                   const std::string &kind = "app",
                                   const std::string &module = "binary")
    {
        auto result = create_layer("id1", version, "main", kind);
        result.info.packageInfoV2Module = module;
        return result;
    }

    TempDir tempDir;
    std::unique_ptr<ocppi::cli::crun::Crun> cli;
    MockOSTreeRepo *repo{ nullptr };
    std::unique_ptr<MockUabPackageManager> pm;
    PackageTask task;
    std::shared_ptr<UabInstallationAction> action;
};

TEST_F(UabInstallationTest, InstallsNewApplication)
{
    auto target = layer();
    auto targetRef = package::Reference::fromPackageInfo(target.info).value();
    EXPECT_CALL(*repo, queryLayers(test::availableLayers()))
      .WillOnce(Return(std::vector<repo::LayerItem>{}));
    EXPECT_CALL(*repo, queryLayers(test::dependencyLayers())).Times(0);

    ASSERT_TRUE(prepareInstall({ target }));

    EXPECT_CALL(*pm, publishRef(targetRef, testing::_))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, pruneUnusedDependencies(_)).Times(0);
    ASSERT_TRUE(installPreparedLayers());
    EXPECT_TRUE(postInstall());
}

TEST_F(UabInstallationTest, RejectsUnpackedLayerMetadataThatDiffersFromHeader)
{
    using Mutation = std::function<void(api::types::v1::UabLayer &)>;
    const std::vector<std::pair<std::string, Mutation>> cases{
        { "base",
          [](auto &layer) {
              layer.info.base = "other-base";
          } },
        { "runtime",
          [](auto &layer) {
              layer.info.runtime = "main:other-runtime/1.0.0";
          } },
        { "id",
          [](auto &layer) {
              layer.info.id = "other-id";
          } },
        { "channel",
          [](auto &layer) {
              layer.info.channel = "other-channel";
          } },
        { "version",
          [](auto &layer) {
              layer.info.version = "2.0.0";
          } },
        { "arch",
          [](auto &layer) {
              const auto host = package::Architecture::currentCPUArchitecture().toString();
              layer.info.arch = { host == "arm64" ? "x86_64" : "arm64" };
          } },
        { "kind",
          [](auto &layer) {
              layer.info.kind = "runtime";
          } },
        { "module",
          [](auto &layer) {
              layer.info.packageInfoV2Module = "develop";
          } },
    };

    EXPECT_CALL(*pm, importLayers(_, _, _)).Times(0);
    EXPECT_CALL(*pm, publishRef(_, _)).Times(0);
    EXPECT_CALL(*pm, executePostInstallHooks(_, _)).Times(0);

    for (const auto &[name, mutate] : cases) {
        SCOPED_TRACE(name);
        std::error_code ec;
        std::filesystem::remove_all(tempDir.path() / "unpacked", ec);
        ASSERT_FALSE(ec);
        task.setState(api::types::v1::State::Processing);
        auto header = layer();
        header.info.base = "base-a";
        header.info.runtime = std::optional<std::string>{ "main:runtime-a/1.0.0" };
        ASSERT_TRUE(prepareInstall({ header }));

        auto payload = header;
        mutate(payload);
        ASSERT_NO_FATAL_FAILURE(stageUnpackedLayer(header));
        const auto dir =
          tempDir.path() / "unpacked" / "layers" / header.info.id / header.info.packageInfoV2Module;
        std::ofstream{ dir / "info.json" } << nlohmann::json(payload.info).dump();

        const auto result = installPreparedLayers({ header });
        ASSERT_FALSE(result);
        EXPECT_THAT(result.error().message(), testing::HasSubstr("does not match"));
    }
}

TEST_F(UabInstallationTest, MissingExtraModuleMainFailsBeforeDefaultSelection)
{
    LINGLONG_TRACE("supplementing a module requires the exact target main module");
    const auto target = layer("1.0.0", "app", "develop");
    const auto targetRef = package::Reference::fromPackageInfo(target.info).value();
    const auto other = layer("2.0.0");
    const auto otherRef = package::Reference::fromPackageInfo(other.info).value();
    ON_CALL(*repo, getLayerItem(otherRef, "binary")).WillByDefault([other](auto &&...) {
        return utils::error::Result<repo::LayerItem>{
            repo::LayerItem{ .info = other.info, .state = repo::LayerState::Ready }
        };
    });
    EXPECT_CALL(*repo, getLayerItem(targetRef, "binary"))
      .WillOnce(Return(LINGLONG_ERR("requested version is not installed")));
    EXPECT_CALL(*repo, resolveLocal(_, _)).Times(0);
    EXPECT_CALL(*repo,
                queryLayers(testing::AllOf(
                  test::availableLayers(),
                  testing::Truly([version = target.info.version](const repo::LayerQuery &query) {
                      return query.filter() && query.filter()->version == version;
                  }))));

    const auto result = prepareInstall({ target });
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(),
              static_cast<int>(utils::error::ErrorCode::AppInstallModuleRequireAppFirst));
}

TEST_F(UabInstallationTest, ExtraModuleChannelMismatchFailsBeforeDependenciesOrImport)
{
    auto target = layer("1.0.0", "app", "develop");
    target.info.channel = "testing";
    const auto primary = layer();
    EXPECT_CALL(*repo, resolveLocal(_, _)).Times(0);
    EXPECT_CALL(*repo, queryLayers(test::availableLayers()))
      .WillOnce([&](const repo::LayerQuery &query) {
          EXPECT_EQ(query.filter()->id, target.info.id);
          EXPECT_EQ(query.filter()->version, target.info.version);
          EXPECT_EQ(query.filter()->architecture, target.info.arch.front());
          EXPECT_FALSE(query.filter()->channel.has_value());
          return std::vector<repo::LayerItem>{ { .info = primary.info,
                                                 .state = repo::LayerState::Ready } };
      });
    EXPECT_CALL(*pm, needToInstall(_, _)).Times(0);
    EXPECT_CALL(*pm, importLayers(_, _, _)).Times(0);
    const auto result = prepareInstall({ target }, { .force = true });
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(), testing::HasSubstr("Channel mismatch"));
    EXPECT_THAT(result.error().message(), testing::HasSubstr("main"));
    EXPECT_THAT(result.error().message(), testing::HasSubstr("testing"));
}

TEST_F(UabInstallationTest, ExtraModulesRequireTheMainModuleToBeReady)
{
    EXPECT_CALL(*repo, resolveLocal(_, _)).Times(0);
    EXPECT_CALL(*repo, queryLayers(test::availableLayers())).Times(2);
    for (const auto *kind : { "app", "runtime" }) {
        for (const auto state : { repo::LayerState::CheckingOut }) {
            SCOPED_TRACE(std::string(kind) + "/" + std::to_string(static_cast<int>(state)));
            const auto primary = layer("1.0.0", kind);
            const auto ref = package::Reference::fromPackageInfo(primary.info).value();
            EXPECT_CALL(*repo, getLayerItem(ref, "binary"))
              .WillOnce(Return(repo::LayerItem{ .info = primary.info, .state = state }));

            const auto result = prepareInstall({ layer("1.0.0", kind, "develop") });
            ASSERT_FALSE(result);
            EXPECT_EQ(result.error().code(),
                      static_cast<int>(utils::error::ErrorCode::AppInstallModuleRequireAppFirst));
        }
    }
}

TEST_F(UabInstallationTest, ExtraModulesMustMatchTheInstalledMainModuleKind)
{
    const auto primary = layer("1.0.0", "app");
    const auto extra = layer("1.0.0", "runtime", "develop");
    expectReadyPrimary(primary.info);
    EXPECT_CALL(*repo, getLayerItem(_, "develop")).Times(0);
    EXPECT_CALL(*repo, resolveLocal(_, _)).Times(0);
    EXPECT_CALL(*repo, queryLayers(_)).Times(0);

    const auto result = prepareInstall({ extra }, { .force = true, .skipInteraction = true });
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(),
                testing::HasSubstr("module develop has kind runtime, but the installed "
                                   "main module has kind app"));
}

TEST_F(UabInstallationTest, ExtraAppModulesRequireTheDefaultMainModuleVersion)
{
    const auto target = layer("1.0.0", "app", "develop");
    const auto targetRef = package::Reference::fromPackageInfo(target.info).value();
    for (const auto *version : { "1.0.0", "2.0.0" }) {
        SCOPED_TRACE(version);
        const auto selected = layer(version);
        const auto selectedRef = package::Reference::fromPackageInfo(selected.info).value();
        expectReadyPrimary(target.info);
        EXPECT_CALL(*repo, resolveLocal(_, _)).Times(0);
        EXPECT_CALL(*repo, queryLayers(test::availableLayers()))
          .WillOnce([&](const repo::LayerQuery &query) {
              EXPECT_FALSE(query.filter()->version.has_value());
              EXPECT_EQ(query.filter()->id, targetRef.id);
              EXPECT_EQ(query.filter()->architecture, targetRef.arch.toString());
              return std::vector<repo::LayerItem>{ { .info = selected.info,
                                                     .state = repo::LayerState::Ready } };
          });
        EXPECT_CALL(*repo, getLayerItem(targetRef, "develop"))
          .Times(selectedRef == targetRef ? 1 : 0);

        const auto result = prepareInstall({ target });
        EXPECT_EQ(result.has_value(), selectedRef == targetRef);
        if (!result) {
            EXPECT_EQ(result.error().code(),
                      static_cast<int>(utils::error::ErrorCode::AppInstallModuleRequireAppFirst));
        }
    }
}

TEST_F(UabInstallationTest, ExtraAppModulesRequireADefaultApplication)
{
    const auto target = layer("1.0.0", "app", "develop");
    expectReadyPrimary(target.info);
    EXPECT_CALL(*repo, resolveLocal(_, _)).Times(0);
    EXPECT_CALL(*repo, queryLayers(test::availableLayers()))
      .WillOnce(Return(std::vector<repo::LayerItem>{}));

    const auto result = prepareInstall({ target });
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(),
              static_cast<int>(utils::error::ErrorCode::AppInstallModuleRequireAppFirst));
}

TEST_F(UabInstallationTest, NonAppExtraModulesOnlyRequireTheRequestedMainModuleToBeReady)
{
    EXPECT_CALL(*repo, resolveLocal(_, _)).Times(0);
    EXPECT_CALL(*repo, queryLayers(_)).Times(0);
    for (const auto *kind : { "base", "runtime" }) {
        for (const auto *primary : { "binary", "runtime" }) {
            SCOPED_TRACE(std::string(kind) + "/" + primary);
            const auto target = layer("1.0.0", kind, "develop");
            expectReadyPrimary(target.info, primary);
            const auto ref = package::Reference::fromPackageInfo(target.info).value();
            EXPECT_CALL(*repo, getLayerItem(ref, "develop")).Times(1);
            const auto result = prepareInstall({ target });
            ASSERT_TRUE(result) << result.error().message();
        }
    }
}

TEST_F(UabInstallationTest, SameActiveReferenceAllowsNewExtraModules)
{
    auto target = layer("1.0.0", "app", "develop");
    auto current = layer();
    expectReadyPrimary(current.info);
    auto targetRef = package::Reference::fromPackageInfo(target.info).value();
    EXPECT_CALL(*repo, getLayerItem(targetRef, "develop")).Times(1);
    EXPECT_CALL(*repo, resolveLocal(_, _)).Times(0);
    EXPECT_CALL(*repo, queryLayers(test::availableLayers()))
      .WillOnce(Return(std::vector<repo::LayerItem>{
        { .info = current.info, .state = repo::LayerState::Ready } }));

    ASSERT_TRUE(prepareInstall({ target }));

    EXPECT_CALL(*pm, publishRef(targetRef, testing::_))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, pruneUnusedDependencies(_)).Times(0);
    ASSERT_TRUE(installPreparedLayers());
    EXPECT_TRUE(postInstall());
}

TEST_F(UabInstallationTest, RejectsDowngradeFromActiveVersion)
{
    auto current = layer("2.0.0");
    EXPECT_CALL(*repo, queryLayers(test::availableLayers()))
      .WillOnce(Return(std::vector<repo::LayerItem>{
        { .info = current.info, .state = repo::LayerState::Ready } }));

    auto result = prepareInstall({ layer() });
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(),
              static_cast<int>(utils::error::ErrorCode::AppInstallNeedDowngrade));
}

TEST_F(UabInstallationTest, ForcedDowngradeSwitchesAndPrunesPreviousVersion)
{
    auto current = layer("2.0.0");
    auto base = create_layer("org.example.base", "1.0.0", "main", "base").info;
    base.packageInfoV2Module = "binary";
    current.info.base = base.id;
    auto currentRef = package::Reference::fromPackageInfo(current.info).value();
    auto target = layer();
    auto targetRef = package::Reference::fromPackageInfo(target.info).value();
    EXPECT_CALL(*repo, queryLayers(test::availableLayers()))
      .WillOnce(Return(std::vector<repo::LayerItem>{
        { .info = current.info, .state = repo::LayerState::Ready } }));

    EXPECT_CALL(*repo, queryLayers(test::dependencyLayers()))
      .WillOnce(Return(repo::LayerView{ { .info = current.info, .state = repo::LayerState::Ready },
                                        { .info = base, .state = repo::LayerState::Ready } }));
    ASSERT_TRUE(prepareInstall({ target }, { .force = true, .skipInteraction = true }));

    testing::InSequence sequence;
    EXPECT_CALL(*pm, publishRef(targetRef, testing::_))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, executePostInstallHooks(targetRef, "binary"))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, cleanupOtherAppVersions(targetRef))
      .WillOnce(Return(utils::error::Result<bool>{ true }));
    EXPECT_CALL(*pm,
                pruneUnusedDependencies(
                  testing::UnorderedElementsAre(package::Reference::fromPackageInfo(base).value())))
      .WillOnce(Return(utils::error::Result<void>{}));
    ASSERT_TRUE(installPreparedLayers());
    EXPECT_TRUE(postInstall());
}

TEST_F(UabInstallationTest, SameVersionOverwriteChecksPreviousDependenciesWithoutRetiredVersions)
{
    auto current = layer();
    auto base = create_layer("org.example.oldbase", "1.0.0", "main", "base").info;
    base.packageInfoV2Module = "binary";
    current.info.base = base.id;
    const auto target = package::Reference::fromPackageInfo(current.info).value();
    expectReadyPrimary(current.info);
    EXPECT_CALL(*repo, queryLayers(test::availableLayers()))
      .WillOnce(
        Return(repo::LayerView{ { .info = current.info, .state = repo::LayerState::Ready } }));
    EXPECT_CALL(*repo, queryLayers(test::dependencyLayers()))
      .WillOnce(Return(repo::LayerView{ { .info = current.info, .state = repo::LayerState::Ready },
                                        { .info = base, .state = repo::LayerState::Ready } }));
    ASSERT_TRUE(prepareInstall({ layer() }, { .force = true, .skipInteraction = true }));

    EXPECT_CALL(*pm, publishRef(target, _)).WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, cleanupOtherAppVersions(target))
      .WillOnce(Return(utils::error::Result<bool>{ false }));
    EXPECT_CALL(*pm,
                pruneUnusedDependencies(
                  testing::UnorderedElementsAre(package::Reference::fromPackageInfo(base).value())))
      .WillOnce(Return(utils::error::Result<void>{}));
    ASSERT_TRUE(installPreparedLayers());
    EXPECT_TRUE(postInstall());
}

TEST_F(UabInstallationTest, OldVersionLookupFailureDoesNotFailInstallation)
{
    LINGLONG_TRACE("finish uab installation despite old version cleanup failure");
    auto current = layer();
    auto target = layer("2.0.0");
    auto currentRef = package::Reference::fromPackageInfo(current.info).value();
    auto targetRef = package::Reference::fromPackageInfo(target.info).value();
    EXPECT_CALL(*repo, queryLayers(test::availableLayers()))
      .WillOnce(Return(std::vector<repo::LayerItem>{
        { .info = current.info, .state = repo::LayerState::Ready } }));
    EXPECT_CALL(*repo, queryLayers(test::dependencyLayers())).Times(1);
    ASSERT_TRUE(prepareInstall({ target }));

    testing::InSequence sequence;
    EXPECT_CALL(*pm, publishRef(targetRef, _)).WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, executePostInstallHooks(targetRef, "binary"))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, cleanupOtherAppVersions(targetRef))
      .WillOnce(Return(LINGLONG_ERR("old version lookup failed")));
    EXPECT_CALL(*pm, pruneUnusedDependencies(_)).Times(0);

    ASSERT_TRUE(installPreparedLayers());
    ASSERT_TRUE(postInstall());
    EXPECT_FALSE(task.isTaskDone());
}

TEST_F(UabInstallationTest, CleansUpOtherVersionsWithoutAnActivePredecessor)
{
    auto current = layer();
    auto target = layer("2.0.0");
    const auto targetRef = package::Reference::fromPackageInfo(target.info).value();
    EXPECT_CALL(*repo, queryLayers(test::availableLayers()))
      .WillOnce(Return(std::vector<repo::LayerItem>{
        { .info = current.info, .state = repo::LayerState::Ready } }));
    EXPECT_CALL(*repo, queryLayers(test::dependencyLayers())).Times(1);
    ASSERT_TRUE(prepareInstall({ target }));

    testing::InSequence sequence;
    EXPECT_CALL(*pm, publishRef(targetRef, _)).WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, executePostInstallHooks(targetRef, "binary"))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, cleanupOtherAppVersions(targetRef))
      .WillOnce(Return(utils::error::Result<bool>{ true }));
    EXPECT_CALL(*pm, pruneUnusedDependencies(_)).Times(0);

    ASSERT_TRUE(installPreparedLayers());
    ASSERT_TRUE(postInstall());
    EXPECT_FALSE(task.isTaskDone());
}

TEST_F(UabInstallationTest, VersionSwitchFromReadyFallbackRequiresConfirmation)
{
    auto current = layer("2.0.0");
    auto currentRef = package::Reference::fromPackageInfo(current.info).value();
    for (const bool downgrade : { false, true }) {
        SCOPED_TRACE(downgrade);
        auto target = layer(downgrade ? "1.0.0" : "3.0.0");
        auto targetRef = package::Reference::fromPackageInfo(target.info).value();
        using Interaction = api::types::v1::InteractionMessageType;
        const auto expectedType = downgrade ? Interaction::Downgrade : Interaction::Upgrade;
        for (const bool accept : { true, false }) {
            SCOPED_TRACE(accept);
            task.setState(api::types::v1::State::Processing);
            EXPECT_CALL(*repo, queryLayers(test::availableLayers()))
              .WillOnce(Return(std::vector<repo::LayerItem>{
                { .info = current.info, .state = repo::LayerState::Ready } }));
            EXPECT_CALL(*repo, queryLayers(test::dependencyLayers())).Times(accept ? 1 : 0);
            int requests = 0;
            auto connection = QObject::connect(
              &task,
              &PackageTask::RequestInteraction,
              [&](const QString &interactionId, int type, const QVariantMap &message) {
                  ++requests;
                  EXPECT_EQ(type, static_cast<int>(expectedType));
                  EXPECT_EQ(message.value("LocalRef").toString().toStdString(),
                            currentRef.toString());
                  EXPECT_EQ(message.value("RemoteRef").toString().toStdString(),
                            targetRef.toString());
                  task.ReplyInteraction(interactionId, { { "action", accept ? "yes" : "no" } });
              });

            auto result = prepareInstall({ target }, { .force = downgrade });
            EXPECT_EQ(result.has_value(), accept);
            EXPECT_EQ(requests, 1);
            if (!accept) {
                EXPECT_EQ(task.state(), api::types::v1::State::Canceled);
            }
            QObject::disconnect(connection);
        }
    }
}

TEST_F(UabInstallationTest, SwitchingChannelsPromptsOnceRegardlessOfVersion)
{
    auto current = layer("2.0.0");
    using Interaction = api::types::v1::InteractionMessageType;
    for (const auto *version : { "1.0.0", "2.0.0", "3.0.0" }) {
        SCOPED_TRACE(version);
        auto target = layer(version);
        target.info.channel = "beta";
        EXPECT_CALL(*repo, queryLayers(test::availableLayers()))
          .WillOnce(Return(std::vector<repo::LayerItem>{
            { .info = current.info, .state = repo::LayerState::Ready } }));
        EXPECT_CALL(*repo, queryLayers(test::dependencyLayers())).Times(1);
        int prompts = 0;
        auto connection = QObject::connect(
          &task,
          &PackageTask::RequestInteraction,
          [&](const QString &id, int type, const QVariantMap &message) {
              ++prompts;
              EXPECT_EQ(type, static_cast<int>(Interaction::UseNewChannel));
              EXPECT_TRUE(message.value("LocalRef").toString().startsWith("main:"));
              EXPECT_TRUE(message.value("RemoteRef").toString().startsWith("beta:"));
              task.ReplyInteraction(id, { { "action", "yes" } });
          });
        auto result = prepareInstall({ target }, {});
        QObject::disconnect(connection);
        ASSERT_TRUE(result) << result.error().message();
        EXPECT_EQ(prompts, 1);
    }
}

TEST_F(UabInstallationTest, ReadyDefaultVersionRequiresForceToDowngrade)
{
    auto current = layer("2.0.0");
    auto currentRef = package::Reference::fromPackageInfo(current.info).value();
    EXPECT_CALL(*repo, queryLayers(test::availableLayers()))
      .WillOnce(Return(std::vector<repo::LayerItem>{
        { .info = current.info, .state = repo::LayerState::Ready } }));
    QObject::connect(&task, &PackageTask::RequestInteraction, [&] {
        ADD_FAILURE() << "downgrade without --force must fail before prompting";
        task.Cancel();
    });

    auto result = prepareInstall({ layer("1.0.0") }, {});
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(),
              static_cast<int>(utils::error::ErrorCode::AppInstallNeedDowngrade));
}

TEST_F(UabInstallationTest, FirstLocalLayerCanBeAnExtraModule)
{
    auto extra = layer("2.0.0", "app", "develop");
    auto primary = layer("2.0.0");
    auto previous = layer();
    const auto ref = package::Reference::fromPackageInfo(extra.info).value();
    expectReadyPrimary(extra.info);
    EXPECT_CALL(*repo, getLayerItem(ref, "doc")).Times(1);
    EXPECT_CALL(*repo, resolveLocal(_, _)).Times(0);
    EXPECT_CALL(*repo, queryLayers(test::availableLayers()))
      .WillOnce(Return(std::vector<repo::LayerItem>{
        { .info = extra.info, .state = repo::LayerState::Ready },
        { .info = primary.info, .state = repo::LayerState::Ready },
        { .info = previous.info, .state = repo::LayerState::Ready } }));

    ASSERT_TRUE(prepareInstall({ layer("2.0.0", "app", "doc") }));
}

TEST_F(UabInstallationTest, StandaloneInstallLeavesPreviouslyUnusedVersionsAlone)
{
    auto unused = layer("0.9.0", "runtime");
    EXPECT_CALL(*repo, queryLayers(test::dependencyLayers()))
      .Times(4)
      .WillRepeatedly(
        Return(repo::LayerView{ { .info = unused.info, .state = repo::LayerState::Ready } }));
    EXPECT_CALL(*pm, uninstallRef(_)).Times(0);
    EXPECT_CALL(*pm, pruneUnusedDependencies(_)).Times(0);
    for (const auto &kind : { "runtime", "base" }) {
        for (const auto &version : { "1.0.0", "2.0.0" }) {
            SCOPED_TRACE(std::string(kind) + "/" + version);
            task.setState(api::types::v1::State::Processing);
            auto target = layer(version, kind);
            auto ref = package::Reference::fromPackageInfo(target.info).value();
            ASSERT_TRUE(prepareInstall({ target }, {}));

            EXPECT_CALL(*pm, publishRef(ref, testing::_))
              .WillOnce(Return(utils::error::Result<void>{}));
            ASSERT_TRUE(installPreparedLayers());
            EXPECT_TRUE(postInstall());
        }
    }
}

TEST_F(UabInstallationTest, StandaloneBaseInstallRespectsNoAutoPrune)
{
    const auto old = layer("1.0.0", "base");
    const auto next = layer("2.0.0", "base");
    auto app = layer();
    app.info.id = "app";
    app.info.base = old.info.id;
    const auto ref = package::Reference::fromPackageInfo(old.info).value();
    for (bool disabled : { false, true }) {
        SCOPED_TRACE(disabled);
        task.setState(api::types::v1::State::Processing);
        if (disabled) {
            EXPECT_CALL(*repo, queryLayers(_)).Times(0);
            EXPECT_CALL(*pm, pruneUnusedDependencies(_)).Times(0);
        } else {
            EXPECT_CALL(*repo, queryLayers(test::dependencyLayers()))
              .WillOnce(
                Return(repo::LayerView{ { .info = old.info, .state = repo::LayerState::Ready },
                                        { .info = app.info, .state = repo::LayerState::Ready } }));
            EXPECT_CALL(*pm, pruneUnusedDependencies(testing::UnorderedElementsAre(ref)))
              .WillOnce(Return(utils::error::Result<void>{}));
        }
        ASSERT_TRUE(prepareInstall({ next }, { .noAutoPrune = disabled }));
        ASSERT_TRUE(installPreparedLayers());
        ASSERT_TRUE(postInstall());
    }
}

TEST_F(UabInstallationTest, ReadyMainRequiresForceEvenWhenOtherModulesAreMissing)
{
    EXPECT_CALL(*repo, queryLayers(_)).Times(0);
    EXPECT_CALL(*repo, getLayerItem(_, "develop")).Times(0);
    for (const auto &kind : { "app", "runtime" }) {
        SCOPED_TRACE(kind);
        auto binary = layer("1.0.0", kind);
        auto develop = layer("1.0.0", kind, "develop");
        expectReadyPrimary(binary.info);

        auto result = prepareInstall({ binary, develop });
        ASSERT_FALSE(result);
        EXPECT_EQ(result.error().code(),
                  static_cast<int>(utils::error::ErrorCode::AppInstallAlreadyInstalled));
    }
}

TEST_F(UabInstallationTest, ExtraModuleBatchWithAnyReadyModuleRequiresForce)
{
    EXPECT_CALL(*repo, resolveLocal(_, _)).Times(0);
    for (const auto &kind : { "app", "runtime" }) {
        for (const bool readyFirst : { false, true }) {
            SCOPED_TRACE(std::string(kind) + (readyFirst ? ":ready-first" : ":missing-first"));
            auto develop = layer("1.0.0", kind, "develop");
            auto doc = layer("1.0.0", kind, "doc");
            auto ref = package::Reference::fromPackageInfo(develop.info).value();
            expectReadyPrimary(develop.info);
            if (std::string(kind) == "app") {
                EXPECT_CALL(*repo, queryLayers(test::availableLayers()))
                  .WillOnce(Return(std::vector<repo::LayerItem>{
                    { .info = layer().info, .state = repo::LayerState::Ready } }));
            } else {
                EXPECT_CALL(*repo, queryLayers(_)).Times(0);
            }
            EXPECT_CALL(*repo, getLayerItem(ref, "develop"))
              .WillOnce(
                Return(repo::LayerItem{ .info = develop.info, .state = repo::LayerState::Ready }));
            EXPECT_CALL(*repo, getLayerItem(ref, "doc")).Times(readyFirst ? 0 : 1);
            std::vector<api::types::v1::UabLayer> modules = readyFirst
              ? std::vector<api::types::v1::UabLayer>{ develop, doc }
              : std::vector<api::types::v1::UabLayer>{ doc, develop };

            auto result = prepareInstall(modules);
            ASSERT_FALSE(result);
            EXPECT_EQ(result.error().code(),
                      static_cast<int>(utils::error::ErrorCode::AppInstallModuleAlreadyExists));
        }
    }
}

TEST_F(UabInstallationTest, ForcedOverwriteRequiresOneConfirmation)
{
    auto binary = layer();
    auto develop = layer("1.0.0", "app", "develop");
    auto doc = layer("1.0.0", "app", "doc");
    const auto ref = package::Reference::fromPackageInfo(binary.info).value();

    for (const bool extraModulesOnly : { false, true }) {
        SCOPED_TRACE(extraModulesOnly);
        for (const bool accept : { true, false }) {
            SCOPED_TRACE(accept);
            task.setState(api::types::v1::State::Processing);
            expectReadyPrimary(binary.info);
            EXPECT_CALL(*repo, queryLayers(test::availableLayers()))
              .WillOnce(Return(std::vector<repo::LayerItem>{
                { .info = binary.info, .state = repo::LayerState::Ready } }));
            if (extraModulesOnly) {
                EXPECT_CALL(*repo, getLayerItem(ref, "develop"))
                  .WillOnce(Return(
                    repo::LayerItem{ .info = develop.info, .state = repo::LayerState::Ready }));
            }

            EXPECT_CALL(*repo, queryLayers(test::dependencyLayers()))
              .Times(!extraModulesOnly && accept ? 1 : 0);
            int requests = 0;
            auto connection = QObject::connect(
              &task,
              &PackageTask::RequestInteraction,
              [&](const QString &interactionId, int type, const QVariantMap &message) {
                  ++requests;
                  EXPECT_EQ(type,
                            static_cast<int>(api::types::v1::InteractionMessageType::Overwrite));
                  EXPECT_EQ(message.value("LocalRef").toString().toStdString(), ref.toString());
                  EXPECT_EQ(message.value("RemoteRef").toString().toStdString(), ref.toString());
                  task.ReplyInteraction(interactionId, { { "action", accept ? "yes" : "no" } });
              });

            auto layers =
              extraModulesOnly ? std::vector{ develop, doc } : std::vector{ binary, develop };
            auto result = prepareInstall(layers, { .force = true });
            EXPECT_EQ(result.has_value(), accept);
            EXPECT_EQ(requests, 1);
            if (!accept) {
                EXPECT_EQ(task.state(), api::types::v1::State::Canceled);
            }
            QObject::disconnect(connection);
        }
    }
}

TEST_F(UabInstallationTest, PendingMainAllowsRetryOfWholeUab)
{
    EXPECT_CALL(*repo, getLayerItem(_, "develop")).Times(0);
    for (const auto state : { repo::LayerState::CheckingOut }) {
        auto binary = layer();
        auto develop = layer("1.0.0", "app", "develop");
        auto ref = package::Reference::fromPackageInfo(binary.info).value();
        EXPECT_CALL(*repo, getLayerItem(ref, "binary"))
          .WillOnce(Return(repo::LayerItem{ .info = binary.info, .state = state }));

        EXPECT_TRUE(prepareInstall({ binary, develop }));
    }
}

TEST_F(UabInstallationTest, PendingExtraModuleAllowsRetryOnActiveReference)
{
    auto current = layer();
    auto develop = layer("1.0.0", "app", "develop");
    auto ref = package::Reference::fromPackageInfo(current.info).value();
    expectReadyPrimary(current.info);
    EXPECT_CALL(*repo, resolveLocal(_, _)).Times(0);
    EXPECT_CALL(*repo, getLayerItem(ref, "develop"))
      .WillOnce(
        Return(repo::LayerItem{ .info = develop.info, .state = repo::LayerState::CheckingOut }));
    EXPECT_CALL(*repo, queryLayers(test::availableLayers()))
      .WillOnce(Return(std::vector<repo::LayerItem>{
        { .info = current.info, .state = repo::LayerState::Ready } }));

    ASSERT_TRUE(prepareInstall({ develop }));
}

TEST_F(UabInstallationTest, LegacyRuntimeMainCountsAsInstalledReference)
{
    auto binary = layer("1.0.0", "runtime");
    auto legacy = layer("1.0.0", "runtime", "runtime");
    auto ref = package::Reference::fromPackageInfo(binary.info).value();
    EXPECT_CALL(*repo, getLayerItem(ref, "binary"))
      .WillOnce(Return(repo::LayerItem{ .info = legacy.info, .state = repo::LayerState::Ready }));
    EXPECT_CALL(*repo, queryLayers(_)).Times(0);

    auto result = prepareInstall({ binary });
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(),
              static_cast<int>(utils::error::ErrorCode::AppInstallAlreadyInstalled));
}

TEST_F(UabInstallationTest, PostInstallHookFailureDoesNotSkipOtherModules)
{
    LINGLONG_TRACE("run post-install hooks for each imported module");
    auto binary = layer();
    auto develop = layer("1.0.0", "app", "develop");
    const auto ref = package::Reference::fromPackageInfo(binary.info).value();
    ASSERT_TRUE(prepareInstall({ binary, develop }));
    ASSERT_NO_FATAL_FAILURE(stageUnpackedLayer(binary));
    ASSERT_NO_FATAL_FAILURE(stageUnpackedLayer(develop));

    testing::InSequence sequence;
    EXPECT_CALL(*pm, importLayers(ref, testing::SizeIs(2), _))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, publishRef(ref, _)).WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, executePostInstallHooks(ref, "binary"))
      .WillOnce(Return(LINGLONG_ERR("binary hook failed")));
    EXPECT_CALL(*pm, executePostInstallHooks(ref, "develop"))
      .WillOnce(Return(utils::error::Result<void>{}));

    ASSERT_TRUE(installPreparedLayers({ binary, develop }));
}

TEST_F(UabInstallationTest, ActivationFailureIsReportedDuringInstallation)
{
    LINGLONG_TRACE("test activation failure during uab installation");

    EXPECT_CALL(*pm, executePostInstallHooks(_, _)).Times(0);
    EXPECT_CALL(*pm, pruneUnusedDependencies(_)).Times(0);
    for (const auto &kind : { "app", "runtime" }) {
        SCOPED_TRACE(kind);
        auto target = layer("1.0.0", kind);
        auto ref = package::Reference::fromPackageInfo(target.info).value();
        ASSERT_TRUE(prepareInstall({ target }));
        if (target.info.kind == "app") {
            EXPECT_CALL(*pm, publishRef(ref, testing::_))
              .WillOnce(Return(LINGLONG_ERR("publication failed")));
        } else {
            EXPECT_CALL(*pm, publishRef(ref, testing::_))
              .WillOnce(Return(LINGLONG_ERR("publication failed")));
        }

        auto result = installPreparedLayers();
        ASSERT_FALSE(result);
        EXPECT_THAT(result.error().message(), testing::HasSubstr("publication failed"));
        EXPECT_EQ(task.state(), api::types::v1::State::Processing);
    }
}

TEST_F(UabInstallationTest, DependencyDownloadProgressStaysWithinItsStageUntilFinalization)
{
    auto target = layer();
    target.info.base = "base";
    auto targetRef = package::Reference::fromPackageInfo(target.info).value();
    auto base = baseDependency();
    EXPECT_CALL(*pm, needToInstall(_, _))
      .WillOnce(Return(std::optional<package::ReferenceWithRepo>{ base }));
    EXPECT_CALL(*repo, fetchRefMetaData(_, "binary", false))
      .WillOnce(Return(repo::RefMetaData("base-commit")));
    EXPECT_CALL(*repo, getRefStatistics(_))
      .WillOnce(Return(repo::RefStatistics{ .needed_archived = 100 }));
    ASSERT_TRUE(prepareInstall({ target }));
    ASSERT_NO_FATAL_FAILURE(stageUnpackedLayer(target));

    EXPECT_CALL(*repo, prepareModules(_, base.reference, _, _, _, _))
      .WillOnce([&](Task &progress, auto &&...) {
          EXPECT_NEAR(task.percentage(), 25, 0.001);
          progress.reportDataArrived(50);
          progress.reportDataProgress(100, 50);
          EXPECT_NEAR(task.percentage(), 44.8, 0.001);
          progress.reportDataProgress(100, 100);
          EXPECT_NEAR(task.percentage(), 64.6, 0.001);
          return utils::error::Result<void>{};
      });
    EXPECT_CALL(*pm, publishRef(base.reference, _)).WillOnce([&](auto &&...) {
        EXPECT_NEAR(task.percentage(), 64.6, 0.001);
        return utils::error::Result<void>{};
    });
    EXPECT_CALL(*pm, importLayers(targetRef, testing::SizeIs(1), _)).WillOnce([&](auto &&...) {
        EXPECT_NEAR(task.percentage(), 65, 0.001);
        EXPECT_EQ(task.Task::message(), "Installing " + targetRef.toString());
        return utils::error::Result<void>{};
    });
    EXPECT_CALL(*pm, publishRef(targetRef, _)).WillOnce([&](auto &&...) {
        EXPECT_NEAR(task.percentage(), 90, 0.001);
        EXPECT_EQ(task.Task::message(), "Activating " + targetRef.toString());
        return utils::error::Result<void>{};
    });
    EXPECT_CALL(*pm, cleanupOtherAppVersions(targetRef)).WillOnce([&](auto &&...) {
        EXPECT_NEAR(task.percentage(), 95, 0.001);
        EXPECT_EQ(task.Task::message(), "Finishing " + targetRef.toString());
        EXPECT_FALSE(task.isTaskDone());
        return utils::error::Result<bool>{ false };
    });

    ASSERT_TRUE(installPreparedLayers({ target }));
    EXPECT_NEAR(task.percentage(), 95, 0.001);
    EXPECT_FALSE(task.isTaskDone());
    ASSERT_TRUE(postInstall());
    EXPECT_DOUBLE_EQ(task.percentage(), 100);
    EXPECT_FALSE(task.isTaskDone());
}

TEST_F(UabInstallationTest, NoDependenciesSkipsDownloadStatisticsAndStillCompletesAllStages)
{
    const auto target = layer();
    const auto targetRef = package::Reference::fromPackageInfo(target.info).value();
    EXPECT_CALL(*repo, getRefStatistics(_)).Times(0);
    EXPECT_CALL(*repo, prepareModules(_, _, _, _, _, _)).Times(0);
    ASSERT_TRUE(prepareInstall({ target }));
    ASSERT_NO_FATAL_FAILURE(stageUnpackedLayer(target));
    EXPECT_CALL(*pm, importLayers(targetRef, _, _)).WillOnce([&](auto &&...) {
        EXPECT_NEAR(task.percentage(), 65, 0.001);
        return utils::error::Result<void>{};
    });
    EXPECT_CALL(*pm, publishRef(targetRef, _)).WillOnce([&](auto &&...) {
        EXPECT_NEAR(task.percentage(), 90, 0.001);
        return utils::error::Result<void>{};
    });

    ASSERT_TRUE(installPreparedLayers({ target }));
    EXPECT_NEAR(task.percentage(), 95, 0.001);
    ASSERT_TRUE(postInstall());
    EXPECT_DOUBLE_EQ(task.percentage(), 100);
}

TEST_F(UabInstallationTest, DependencyFailurePreventsVersionSwitch)
{
    LINGLONG_TRACE("test dependency failure before uab activation");

    auto target = layer();
    target.info.base = "base";
    auto base = baseDependency();
    EXPECT_CALL(*pm, needToInstall("base", _))
      .WillOnce(Return(std::optional<package::ReferenceWithRepo>{ base }));
    EXPECT_CALL(*repo, fetchRefMetaData(_, "binary", false))
      .WillOnce(Return(repo::RefMetaData("base-commit")));
    ASSERT_TRUE(prepareInstall({ target }));
    ASSERT_NO_FATAL_FAILURE(stageUnpackedLayer(target));
    EXPECT_CALL(*repo, prepareModules(_, _, testing::ElementsAre("binary"), _, _, _))
      .WillOnce(Return(LINGLONG_ERR("dependency installation failed")));
    EXPECT_CALL(*pm, uninstallRef(_)).Times(0);
    EXPECT_CALL(*pm, executePostInstallHooks(_, _)).Times(0);
    EXPECT_CALL(*pm, pruneUnusedDependencies(_)).Times(0);

    auto result = installPreparedLayers({ target });
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(), testing::HasSubstr("dependency installation failed"));
    EXPECT_NEAR(task.percentage(), 25, 0.001);
    EXPECT_FALSE(task.isTaskDone());
}

TEST_F(UabInstallationTest, DependencyActivationFailurePreventsTargetImportAndVersionSwitch)
{
    LINGLONG_TRACE("test dependency activation before uab target installation");
    auto target = layer();
    target.info.base = "base";
    auto base = baseDependency();
    EXPECT_CALL(*pm, needToInstall("base", _))
      .WillOnce(Return(std::optional<package::ReferenceWithRepo>{ base }));
    EXPECT_CALL(*repo, fetchRefMetaData(_, "binary", false))
      .WillOnce(Return(repo::RefMetaData("base-commit")));
    ASSERT_TRUE(prepareInstall({ target }));
    ASSERT_NO_FATAL_FAILURE(stageUnpackedLayer(target));

    testing::InSequence sequence;
    EXPECT_CALL(*repo, prepareModules(_, _, testing::ElementsAre("binary"), _, _, _))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, publishRef(base.reference, testing::_))
      .WillOnce(Return(LINGLONG_ERR("dependency activation failed")));
    EXPECT_CALL(*pm, uninstallRef(_)).Times(0);
    EXPECT_CALL(*pm, executePostInstallHooks(_, _)).Times(0);

    auto result = installPreparedLayers({ target });
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(), testing::HasSubstr("dependency activation failed"));
}

TEST_F(UabInstallationTest, DependenciesComeFromPrimaryEvenWhenExtraIsFirst)
{
    auto extra = layer("1.0.0", "app", "develop");
    extra.info.base = "extra-base";
    auto primary = layer();
    primary.info.base = "app-base";
    EXPECT_CALL(*pm, needToInstall("app-base", _)).WillOnce(Return(std::nullopt));
    EXPECT_CALL(*pm, needToInstall("extra-base", _)).Times(0);

    ASSERT_TRUE(prepareInstall({ extra, primary }));
}

TEST_F(UabInstallationTest, DependenciesArePlannedOnceAndHooksRunAfterActivation)
{
    LINGLONG_TRACE("test planned dependencies and hooks after each activation");

    auto target = layer();
    target.info.base = "base";
    target.info.runtime = "main:base/1.0.0";
    auto targetRef = package::Reference::fromPackageInfo(target.info).value();
    auto base = baseDependency();

    testing::InSequence sequence;
    EXPECT_CALL(*repo, queryLayers(test::availableLayers())).Times(1);
    EXPECT_CALL(*pm, needToInstall("base", _))
      .WillOnce(Return(std::optional<package::ReferenceWithRepo>{ base }));
    EXPECT_CALL(*repo, fetchRefMetaData(_, "binary", false))
      .WillOnce(Return(repo::RefMetaData("base-commit")));
    EXPECT_CALL(*pm, needToInstall("main:base/1.0.0", _))
      .WillOnce(Return(std::optional<package::ReferenceWithRepo>{ base }));
    EXPECT_CALL(*repo, queryLayers(test::dependencyLayers())).Times(1);
    EXPECT_CALL(*repo, prepareModules(_, base.reference, testing::ElementsAre("binary"), _, _, _))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, publishRef(base.reference, testing::_))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, executePostInstallHooks(base.reference, "binary"))
      .WillOnce(Return(LINGLONG_ERR("dependency hook failed")));
    EXPECT_CALL(*pm, publishRef(targetRef, testing::_))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, executePostInstallHooks(targetRef, "binary"))
      .WillOnce(Return(utils::error::Result<void>{}));

    ASSERT_TRUE(prepareInstall({ target }));
    EXPECT_EQ(dependencyCount(), 1);
    ASSERT_TRUE(installPreparedLayers());
    ASSERT_TRUE(postInstall());
    EXPECT_FALSE(task.isTaskDone());
}

TEST_F(UabInstallationTest, DependenciesWithSameIdAndVersionInDifferentChannelsStaySeparate)
{
    auto target = layer();
    target.info.base = "base";
    target.info.runtime = "testing:base/1.0.0";
    auto base = baseDependency();
    auto testingBase = base;
    testingBase.reference.channel = "testing";

    EXPECT_CALL(*pm, needToInstall("base", _))
      .WillOnce(Return(std::optional<package::ReferenceWithRepo>{ base }));
    EXPECT_CALL(
      *pm,
      needToInstall("testing:base/1.0.0", package::Architecture::currentCPUArchitecture()))
      .WillOnce(Return(std::optional<package::ReferenceWithRepo>{ testingBase }));
    using Source = package::ReferenceWithRepo;
    EXPECT_CALL(
      *repo,
      fetchRefMetaData(testing::Field(&Source::reference, base.reference), "binary", false))
      .WillOnce(Return(repo::RefMetaData("main-commit")));
    EXPECT_CALL(
      *repo,
      fetchRefMetaData(testing::Field(&Source::reference, testingBase.reference), "binary", false))
      .WillOnce(Return(repo::RefMetaData("testing-commit")));

    ASSERT_TRUE(prepareInstall({ target }));
    EXPECT_EQ(dependencyCount(), 2);
}

TEST_F(UabInstallationTest, DependencyPreparationFailureDoesNotStartInstallation)
{
    LINGLONG_TRACE("test dependency resolution failure during preparation");

    auto target = layer();
    target.info.base = "base";
    target.info.runtime = "runtime";
    auto base = baseDependency();
    EXPECT_CALL(*pm, needToInstall("base", _))
      .WillOnce(Return(std::optional<package::ReferenceWithRepo>{ base }));
    EXPECT_CALL(*repo, fetchRefMetaData(_, "binary", false))
      .WillOnce(Return(repo::RefMetaData("base-commit")));
    EXPECT_CALL(*pm, needToInstall("runtime", _))
      .WillOnce(Return(LINGLONG_ERR("runtime not found")));
    EXPECT_CALL(*repo, prepareModules(_, _, _, _, _, _)).Times(0);
    EXPECT_CALL(*pm, uninstallRef(_)).Times(0);
    EXPECT_CALL(*pm, executePostInstallHooks(_, _)).Times(0);

    auto result = prepareInstall({ target });
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(), testing::HasSubstr("runtime not found"));
}

TEST_F(UabInstallationTest, InstalledDependenciesAreSkipped)
{
    EXPECT_CALL(*repo, queryLayers(test::availableLayers())).Times(1);
    EXPECT_CALL(*repo, queryLayers(test::dependencyLayers())).Times(0);
    auto target = layer();
    target.info.base = "base";
    target.info.runtime = "runtime";
    auto targetRef = package::Reference::fromPackageInfo(target.info).value();
    EXPECT_CALL(*pm, needToInstall("base", _)).WillOnce(Return(std::nullopt));
    EXPECT_CALL(*pm, needToInstall("runtime", _)).WillOnce(Return(std::nullopt));
    EXPECT_CALL(*repo, fetchRefMetaData(_, _, _)).Times(0);
    EXPECT_CALL(*repo, prepareModules(_, _, _, _, _, _)).Times(0);
    EXPECT_CALL(*pm, executePostInstallHooks(targetRef, "binary"))
      .WillOnce(Return(utils::error::Result<void>{}));

    ASSERT_TRUE(prepareInstall({ target }));
    EXPECT_EQ(dependencyCount(), 0);
    ASSERT_TRUE(installPreparedLayers());
    EXPECT_TRUE(postInstall());
}

TEST_F(UabInstallationTest, ReadyDependencyModulesRunHooksWithoutFetchingMetadata)
{
    EXPECT_CALL(*repo, queryLayers(test::availableLayers())).Times(1);
    EXPECT_CALL(*repo, queryLayers(test::dependencyLayers())).Times(0);
    auto target = layer();
    target.info.base = "base";
    auto targetRef = package::Reference::fromPackageInfo(target.info).value();
    auto base = baseDependency();
    auto info = create_layer(base.reference.id, "1.0.0", "main", "runtime").info;
    info.packageInfoV2Module = "binary";
    EXPECT_CALL(*pm, needToInstall("base", _))
      .WillOnce(Return(std::optional<package::ReferenceWithRepo>{ base }));
    EXPECT_CALL(*repo, fetchRefMetaData(_, "binary", false)).Times(0);
    EXPECT_CALL(*repo, getLayerItem(targetRef, "binary")).Times(1);
    EXPECT_CALL(*repo, getLayerItem(base.reference, "binary"))
      .WillOnce(Return(repo::LayerItem{ .info = info, .state = repo::LayerState::Ready }));
    EXPECT_CALL(*repo, prepareModules(_, _, testing::ElementsAre("binary"), _, _, _))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, executePostInstallHooks(base.reference, "binary"))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, executePostInstallHooks(targetRef, "binary"))
      .WillOnce(Return(utils::error::Result<void>{}));

    ASSERT_TRUE(prepareInstall({ target }));
    EXPECT_EQ(dependencyCount(), 1);
    ASSERT_TRUE(installPreparedLayers());
    EXPECT_TRUE(postInstall());
}

TEST_F(UabInstallationTest, UabImportFailureKeepsSuccessfulDependencyHooks)
{
    LINGLONG_TRACE("test failed target import after successful dependency installation");

    auto target = layer();
    target.info.base = "base";
    auto base = baseDependency();
    EXPECT_CALL(*pm, needToInstall("base", _))
      .WillOnce(Return(std::optional<package::ReferenceWithRepo>{ base }));
    EXPECT_CALL(*repo, fetchRefMetaData(_, "binary", false))
      .WillOnce(Return(repo::RefMetaData("base-commit")));
    ASSERT_TRUE(prepareInstall({ target }));
    ASSERT_NO_FATAL_FAILURE(stageUnpackedLayer(target));
    EXPECT_CALL(*repo, prepareModules(_, _, testing::ElementsAre("binary"), _, _, _))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, publishRef(base.reference, testing::_))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, uninstallRef(_)).Times(0);
    EXPECT_CALL(*pm, executePostInstallHooks(base.reference, "binary"))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, importLayers(_, _, _)).WillOnce(Return(LINGLONG_ERR("target import failed")));
    EXPECT_CALL(
      *pm,
      executePostInstallHooks(package::Reference::fromPackageInfo(target.info).value(), _))
      .Times(0);

    auto result = installPreparedLayers({ target });
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(), testing::HasSubstr("target import failed"));
}

TEST_F(UabInstallationTest, CancellationBeforeImportStopsLocalInstallation)
{
    auto target = layer();
    ASSERT_TRUE(prepareInstall({ target }));
    ASSERT_NO_FATAL_FAILURE(stageUnpackedLayer(target));
    EXPECT_CALL(*pm, importLayers(_, _, _)).Times(0);
    EXPECT_CALL(*pm, publishRef(_, _)).Times(0);

    task.Cancel();
    const auto cancelledAt = task.percentage();

    const auto result = installPreparedLayers({ target });
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(), static_cast<int>(utils::error::ErrorCode::Canceled));
    EXPECT_DOUBLE_EQ(task.percentage(), cancelledAt);
}

TEST_F(UabInstallationTest, CancellationDuringImportPreventsActivation)
{
    auto target = layer();
    auto ref = package::Reference::fromPackageInfo(target.info).value();
    ASSERT_TRUE(prepareInstall({ target }));
    ASSERT_NO_FATAL_FAILURE(stageUnpackedLayer(target));

    EXPECT_CALL(*pm, importLayers(ref, testing::SizeIs(1), _))
      .WillOnce([&](const auto &, const auto &, auto *view) -> utils::error::Result<void> {
          *view = { { .info = target.info, .state = repo::LayerState::Ready } };
          task.Cancel();
          return {};
      });
    EXPECT_CALL(*pm, publishRef(_, _)).Times(0);
    EXPECT_CALL(*pm, executePostInstallHooks(_, _)).Times(0);

    const auto result = installPreparedLayers({ target });
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(), static_cast<int>(utils::error::ErrorCode::Canceled));
}

TEST_F(UabInstallationTest, PostInstallDoesNotRepeatActivationHooks)
{
    EXPECT_CALL(*pm, executePostInstallHooks(_, _)).Times(0);
    EXPECT_CALL(*pm, uninstallRef(_)).Times(0);
    EXPECT_CALL(*pm, publishRef(_, testing::_)).Times(0);
    EXPECT_CALL(*pm, pruneUnusedDependencies(_)).Times(0);
    for (const auto &kind : { "app", "runtime" }) {
        SCOPED_TRACE(kind);
        task.setState(api::types::v1::State::Processing);
        auto target = layer("1.0.0", kind);
        ASSERT_TRUE(prepareInstall({ target }));

        ASSERT_TRUE(postInstall());
        EXPECT_FALSE(task.isTaskDone());
    }
}

} // namespace linglong::service

namespace {

using linglong::api::types::v1::CommonOptions;
using linglong::api::types::v1::PackageInfoV2;

class UabInstallationFlowTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        tempDir = std::make_unique<TempDir>();
        repoRoot = tempDir->path() / "repo";
        ASSERT_TRUE(std::filesystem::create_directories(repoRoot));

        auto created = repo::OSTreeRepo::loadOrCreate(
          repoRoot,
          api::types::v1::RepoConfigV2{
            .defaultRepo = "stable",
            .repos = { api::types::v1::Repo{ .name = "stable",
                                             .url = "https://example.com/repo" } },
            .version = 2,
          });
        ASSERT_TRUE(created) << created.error().message();
        repo = created->get();
        packageManager =
          std::make_unique<service::PackageManager>(std::move(*created), nullptr, nullptr);
    }

    std::filesystem::path createLayer(const std::string &id,
                                      const std::string &version,
                                      const std::string &kind,
                                      const std::string &module,
                                      const std::optional<std::string> &base = std::nullopt)
    {
        auto layerDir = tempDir->path() / "layers" / (id + "-" + module);
        std::error_code ec;
        std::filesystem::create_directories(layerDir / "files" / "usr" / "bin", ec);
        EXPECT_FALSE(ec) << ec.message();
        std::ofstream{ layerDir / "files" / "usr" / "bin" / id } << id;

        PackageInfoV2 info;
        info.id = id;
        info.version = version;
        info.channel = "main";
        info.kind = kind;
        info.packageInfoV2Module = module;
        info.arch = { package::Architecture::currentCPUArchitecture().toString() };
        if (base) {
            info.base = *base;
        }
        std::ofstream{ layerDir / "info.json" } << nlohmann::json(info).dump();
        return layerDir;
    }

    std::filesystem::path createUab(const std::string &name,
                                    const std::vector<std::filesystem::path> &layerDirs)
    {
        auto header = tempDir->path() / "uab-header";
        std::filesystem::copy_file("/proc/self/exe", header);

        auto buildDir = tempDir->path() / ("build-" + name);
        std::filesystem::create_directories(buildDir);
        package::UABPackager packager(buildDir);
        packager.setDefaultHeader(header);
        packager.setCompressor("lz4");
        for (const auto &layerDir : layerDirs) {
            auto appended = packager.appendLayer(package::LayerDir{ layerDir });
            EXPECT_TRUE(appended) << appended.error().message();
        }

        auto output = tempDir->path() / (name + ".uab");
        auto packed = packager.pack(output, package::UABPackagerMode::Distribution);
        EXPECT_TRUE(packed) << packed.error().message();
        return output;
    }

    utils::error::Result<void> runAction(const std::filesystem::path &uabPath,
                                         service::PackageTask &task,
                                         CommonOptions options = {})
    {
        LINGLONG_TRACE("run uab installation action");
        int fd = ::open(uabPath.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd == -1) {
            return LINGLONG_ERR("failed to open uab file");
        }
        auto closeFd = linglong::utils::finally::finally([fd] {
            ::close(fd);
        });

        auto action = UabInstallationAction::create(fd, *packageManager, *repo, options);
        if (!action) {
            return LINGLONG_ERR("failed to create uab action");
        }

        auto prepared = action->prepare();
        if (!prepared) {
            return prepared;
        }

        return action->doAction(task);
    }

    std::unique_ptr<TempDir> tempDir;
    std::filesystem::path repoRoot;
    repo::OSTreeRepo *repo{ nullptr };
    std::unique_ptr<service::PackageManager> packageManager;
};

TEST_F(UabInstallationFlowTest, InstallsDistributionUabWithBaseLayer)
{
    if (!std::filesystem::exists("/dev/fuse")) {
        GTEST_SKIP() << "fuse device is not available";
    }

    auto baseLayer = createLayer("org.deepin.base", "1.0.0", "base", "binary");
    auto uab = createUab("base-only", { baseLayer });

    service::PackageTask task;
    auto result = runAction(uab, task);

    ASSERT_TRUE(result) << result.error().message();
    EXPECT_FALSE(task.isTaskDone());

    auto installed = repo->queryLayers(repo::LayerQuery::all().id("org.deepin.base"));
    ASSERT_EQ(installed.size(), 1);
    EXPECT_EQ(installed.front().info.packageInfoV2Module, "binary");
    EXPECT_TRUE(std::filesystem::exists(
      repo
        ->getLayerDir(
          package::Reference::parse("main:org.deepin.base/1.0.0/"
                                    + package::Architecture::currentCPUArchitecture().toString())
            .value(),
          "binary")
        .value()
        .path()
      / "info.json"));
}

TEST_F(UabInstallationFlowTest, InstallsAppUabWhenBaseIsAlreadyInstalled)
{
    if (!std::filesystem::exists("/dev/fuse")) {
        GTEST_SKIP() << "fuse device is not available";
    }

    auto baseLayer = createLayer("org.deepin.base", "1.0.0", "base", "binary");
    auto imported = repo->importLayerDir(package::LayerDir{ baseLayer });
    ASSERT_TRUE(imported) << imported.error().message();

    const auto baseRef =
      "org.deepin.base/1.0.0/" + package::Architecture::currentCPUArchitecture().toString();
    auto appLayer = createLayer("org.example.app", "1.0.0", "app", "binary", baseRef);
    auto uab = createUab("app-only", { appLayer });

    service::PackageTask task;
    auto result = runAction(uab, task);

    ASSERT_TRUE(result) << result.error().message();
    EXPECT_FALSE(task.isTaskDone());

    auto installed = repo->queryLayers(repo::LayerQuery::all().id("org.example.app"));
    ASSERT_EQ(installed.size(), 1);
    EXPECT_EQ(installed.front().info.kind, "app");
}

TEST_F(UabInstallationFlowTest, RejectsMalformedUabBeforeInstallingAnything)
{
    auto malformed = tempDir->path() / "malformed.uab";
    std::ofstream{ malformed } << "not an elf file";

    service::PackageTask task;
    auto result = runAction(malformed, task);

    EXPECT_FALSE(result.has_value());
    EXPECT_TRUE(repo->queryLayers(repo::LayerQuery::available()).empty());
}

} // namespace
