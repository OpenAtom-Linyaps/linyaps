// SPDX-FileCopyrightText: 2025 - 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "../../common/tempdir.h"
#include "linglong/api/types/v1/Generators.hpp"
#include "linglong/cdi/cdi.h"
#include "linglong/cli/cli.h"
#include "linglong/oci-cfg-generators/container_cfg_builder.h"
#include "linglong/repo/ostree_repo.h"
#include "linglong/runtime/cdi_config.h"
#include "linglong/runtime/container_builder.h"
#include "linglong/runtime/run_context.h"
#include "linglong/utils/env.h"
#include "linglong/utils/finally/finally.h"
#include "linglong/utils/temporary_directory.h"

#include <QCryptographicHash>
#include <QFile>

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

using namespace linglong;
using ::testing::AtLeast;
using ::testing::Return;

namespace {

using ResolvedLayer = linglong::runtime::ResolvedLayer;
using ResolveOptions = linglong::runtime::ResolveOptions;
using InnerBind = linglong::api::types::v1::ApplicationConfigurationPermissionsInnerBind;

class TestRunContext final : public linglong::runtime::RunContext
{
public:
    using linglong::runtime::RunContext::RunContext;

protected:
    auto selectOverlayMode(utils::OverlayMode requestedMode) const
      -> utils::error::Result<utils::OverlayMode> override
    {
        if (requestedMode == utils::OverlayMode::Auto) {
            return utils::OverlayMode::FUSE;
        }

        return requestedMode;
    }
};

using RunContext = TestRunContext;

std::string specChecksum(const std::filesystem::path &path)
{
    QFile file(QString::fromStdString(path.string()));
    EXPECT_TRUE(file.open(QIODevice::ReadOnly));

    QCryptographicHash hash(QCryptographicHash::Sha256);
    EXPECT_TRUE(hash.addData(&file));

    return hash.result().toHex().toStdString();
}

class MockRepo : public repo::OSTreeRepo
{
public:
    MockRepo(const std::filesystem::path &path)
        : repo::OSTreeRepo(path)
        , root(path)
    {
    }

    repo::LayerView makeDefaultView(const package::Reference &ref,
                                    repo::LayerItem primary,
                                    std::vector<std::string> modules = {})
    {
        primary.info.id = ref.id;
        primary.info.channel = ref.channel;
        primary.info.version = ref.version.toString();
        primary.info.arch = { ref.arch.toString() };
        if (primary.info.packageInfoV2Module.empty()) {
            primary.info.packageInfoV2Module = "binary";
        }
        if (modules.empty()) {
            modules.push_back(primary.info.packageInfoV2Module);
        }
        repo::LayerView result;
        for (const auto &module : modules) {
            auto item = primary;
            item.info.packageInfoV2Module = module;
            if (item.commit.empty() || module != primary.info.packageInfoV2Module) {
                item.commit = QCryptographicHash::hash(
                                QByteArray::fromStdString(nlohmann::json(item.info).dump()),
                                QCryptographicHash::Sha256)
                                .toHex()
                                .toStdString();
            }
            const auto directory = root / "layers" / item.commit;
            std::filesystem::create_directories(directory / "files");
            std::ofstream(directory / "info.json") << nlohmann::json(item.info).dump();
            result.push_back(std::move(item));
        }
        return result;
    }

    void recordLayers(const std::vector<repo::LayerItem> &layers)
    {
        repo::RepoCache recorded(root / "states.json");
        const api::types::v1::RepoConfigV2 config{ .defaultRepo = "stable",
                                                   .repos = { api::types::v1::Repo{
                                                     .name = "stable",
                                                     .priority = 0,
                                                     .url = "https://example.com/repo" } },
                                                   .version = 2 };
        auto initialized = recorded.initialize(config, layers);
        ASSERT_TRUE(initialized) << initialized.error().message();
        for (const auto &layer : layers) {
            std::filesystem::create_directories(root / "layers" / layer.commit);
        }
        ASSERT_TRUE(recorded.commit());
        ASSERT_TRUE(loadCache());
    }

    MOCK_METHOD(repo::LayerView,
                getDefaultView,
                (const package::Reference &ref),
                (override, const, noexcept));
    MOCK_METHOD(utils::error::Result<api::types::v1::RepositoryCacheLayersItem>,
                getLayerItem,
                (const package::Reference &ref, std::string module),
                (override, const, noexcept));
    MOCK_METHOD(std::vector<std::string>,
                getModuleList,
                (const package::Reference &ref),
                (override, const, noexcept));

    // Exercise the real channel and version matching against the same layers used for deployment.
    void installViews(std::initializer_list<repo::LayerView> views)
    {
        std::vector<repo::LayerItem> layers;
        for (const auto &view : views) {
            layers.insert(layers.end(), view.begin(), view.end());
        }
        ASSERT_NO_FATAL_FAILURE(recordLayers(layers));
        EXPECT_CALL(*this, getDefaultView(testing::_))
          .WillRepeatedly([this](const package::Reference &ref) {
              return OSTreeRepo::getDefaultView(ref);
          });
    }

private:
    std::filesystem::path root;
};

class RunContextTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        tempDir = std::make_unique<TempDir>();
        repo = std::make_unique<MockRepo>(tempDir->path());
    }

    void TearDown() override
    {
        tempDir.reset();
        repo.reset();
    }

    repo::LayerView view(const package::Reference &ref,
                         const std::string &kind,
                         const std::string &base = {},
                         std::optional<std::string> runtime = std::nullopt)
    {
        repo::LayerItem item{ .state = repo::LayerState::Ready };
        item.info.kind = kind;
        item.info.base = base;
        item.info.runtime = std::move(runtime);
        return repo->makeDefaultView(ref, item);
    }

    const package::Reference app =
      package::Reference::parse("stable:org.example.runnable/1.0.0/x86_64").value();
    const package::Reference mainBase =
      package::Reference::parse("main:org.deepin.base/23.0.0/x86_64").value();
    const package::Reference mainRuntime =
      package::Reference::parse("main:org.deepin.runtime/23.0.0/x86_64").value();

    repo::LayerView appView()
    {
        return view(app, "app", "org.deepin.base/23.0.0", "org.deepin.runtime/23.0.0");
    }

    repo::LayerView runtimeView() { return view(mainRuntime, "runtime", "org.deepin.base/23.0.0"); }

    std::unique_ptr<TempDir> tempDir;
    std::unique_ptr<MockRepo> repo;
};

struct InnerBindFillResult
{
    utils::error::Result<void> fillResult;
    std::optional<std::vector<ocppi::runtime::config::types::Mount>> mounts;
};

auto fillContextWithInnerBinds(MockRepo &repo,
                               const std::filesystem::path &tempRoot,
                               std::vector<InnerBind> innerBinds) -> InnerBindFillResult
{
    LINGLONG_TRACE("fill context with inner binds");

    auto appRef = package::Reference::parse("stable:org.example.runnable/1.0.0/x86_64");
    auto runtimeRef = package::Reference::parse("stable:org.deepin.runtime/23.0.0/x86_64");
    auto baseRef = package::Reference::parse("stable:org.deepin.base/23.0.0/x86_64");
    if (!appRef || !runtimeRef || !baseRef) {
        return { LINGLONG_ERR("failed to parse test references"), std::nullopt };
    }

    api::types::v1::RepositoryCacheLayersItem appItem;
    appItem.info.id = "org.example.runnable";
    appItem.info.version = "1.0.0";
    appItem.info.kind = "app";
    appItem.info.channel = "stable";
    appItem.info.arch = { std::string{ "x86_64" } };
    appItem.info.base = "org.deepin.base/23.0.0";
    appItem.info.runtime = "org.deepin.runtime/23.0.0";
    appItem.info.permissions = api::types::v1::ApplicationConfigurationPermissions{
        .innerBinds = std::move(innerBinds),
    };

    api::types::v1::RepositoryCacheLayersItem runtimeItem;
    runtimeItem.info.id = "org.deepin.runtime";
    runtimeItem.info.version = "23.0.0";
    runtimeItem.info.kind = "runtime";
    runtimeItem.info.channel = "stable";
    runtimeItem.info.arch = { std::string{ "x86_64" } };
    runtimeItem.info.base = "org.deepin.base/23.0.0";

    api::types::v1::RepositoryCacheLayersItem baseItem;
    baseItem.info.id = "org.deepin.base";
    baseItem.info.version = "23.0.0";
    baseItem.info.kind = "base";
    baseItem.info.channel = "stable";
    baseItem.info.arch = { std::string{ "x86_64" } };

    EXPECT_CALL(repo, getLayerItem(*appRef, testing::_)).WillOnce(Return(appItem));
    EXPECT_CALL(repo, clearReferenceLocal(testing::_, testing::_))
      .WillOnce(Return(*runtimeRef))
      .WillOnce(Return(*baseRef));
    EXPECT_CALL(repo, getLayerItem(*runtimeRef, testing::_)).WillOnce(Return(runtimeItem));
    EXPECT_CALL(repo, getLayerItem(*baseRef, testing::_)).WillOnce(Return(baseItem));

    const auto appDir = tempRoot / "app";
    const auto runtimeDir = tempRoot / "runtime";
    const auto baseDir = tempRoot / "base";
    const auto bundlePath = tempRoot / "bundle";
    package::LayerDir appLayerDir(appDir);
    package::LayerDir runtimeLayerDir(runtimeDir);
    package::LayerDir baseLayerDir(baseDir);
    EXPECT_CALL(repo, getMergedModuleDir(*appRef, testing::_))
      .WillOnce(Return(utils::error::Result<package::LayerDir>(appLayerDir)));
    EXPECT_CALL(repo, getMergedModuleDir(*runtimeRef, testing::_))
      .WillOnce(Return(utils::error::Result<package::LayerDir>(runtimeLayerDir)));
    EXPECT_CALL(repo, getMergedModuleDir(*baseRef, testing::_))
      .WillOnce(Return(utils::error::Result<package::LayerDir>(baseLayerDir)));

    std::filesystem::create_directories(appDir / "files");
    std::filesystem::create_directories(runtimeDir / "files");
    std::filesystem::create_directories(baseDir / "files");
    std::filesystem::create_directories(bundlePath / "rootfs");

    RunContext context(repo);
    auto resolved = context.resolve(*appRef);
    if (!resolved) {
        return { std::move(resolved), std::nullopt };
    }

    generator::ContainerCfgBuilder builder;
    builder.setAppId("org.example.runnable").setBundlePath(bundlePath).disablePatch();

    auto filled = context.fillContextCfg(builder, bundlePath);
    if (!filled) {
        return { std::move(filled), std::nullopt };
    }

    auto built = builder.build();
    if (!built) {
        return { std::move(built), std::nullopt };
    }

    return { utils::error::Result<void>{}, builder.getConfig().mounts };
}

auto findMount(const std::vector<ocppi::runtime::config::types::Mount> &mounts,
               const std::string &destination) -> const ocppi::runtime::config::types::Mount *
{
    auto iter = std::find_if(mounts.cbegin(), mounts.cend(), [&destination](const auto &mount) {
        return mount.destination == destination;
    });
    return iter == mounts.cend() ? nullptr : &*iter;
}

TEST(RunContextBuildModules, UsesExactBaseAndRuntimeModulesIncludingLegacyMainModule)
{
    for (const auto &binaryName : { "binary", "runtime" }) {
        SCOPED_TRACE(binaryName);
        TempDir temporary;
        const auto repoRoot = temporary.path() / "repo";
        std::filesystem::create_directories(repoRoot);
        auto repo = repo::OSTreeRepo::loadOrCreate(
          repoRoot,
          api::types::v1::RepoConfigV2{
            .defaultRepo = "stable",
            .repos = { api::types::v1::Repo{ .name = "stable",
                                             .priority = 0,
                                             .url = "https://example.com/repo" } },
            .version = 2 });
        ASSERT_TRUE(repo) << repo.error().message();

        for (const auto &module : { binaryName, "develop", "locale" }) {
            const auto directory = temporary.path() / module;
            std::filesystem::create_directories(directory / "files");
            const api::types::v1::PackageInfoV2 info{ .arch = { "x86_64" },
                                                      .channel = "main",
                                                      .id = "org.test.Base",
                                                      .kind = "runtime",
                                                      .packageInfoV2Module = module,
                                                      .version = "1.0.0.0" };
            std::ofstream(directory / "info.json") << nlohmann::json(info).dump();
            std::ofstream(directory / "files" / module) << module;
            auto imported = (*repo)->importLayerDir(package::LayerDir(directory));
            ASSERT_TRUE(imported) << imported.error().message();
        }

        api::types::v1::BuilderProject project;
        project.version = "1";
        project.package.id = "org.test.App";
        project.package.kind = "app";
        project.package.version = "1.0.0.0";
        project.package.architecture = "arm64";
        project.base = "org.test.Base/1.0.0.0/x86_64";
        project.runtime = project.base;
        const auto output = temporary.path() / "output";
        const std::string reference = "main:org.test.Base/1.0.0.0/x86_64";

        // A newly generated lock can include all installed modules.
        const std::vector<std::string> allModules{ binaryName, "develop", "locale" };
        const api::types::v1::BuilderProjectLock complete{
            .dependencies = { { *project.base, { allModules, reference }, "base" },
                              { *project.runtime, { allModules, reference }, "runtime" } },
            .sources = {},
            .version = 1
        };
        runtime::RunContext defaultContext(**repo);
        ASSERT_TRUE(defaultContext.resolve(project, output, complete));
        EXPECT_FALSE(defaultContext.getConfig().hostDynamic.has_value());
        const auto defaultLayer = defaultContext.getBaseLayerPaths();
        ASSERT_TRUE(defaultLayer);
        ASSERT_EQ(defaultLayer->size(), 3);
        EXPECT_TRUE(std::any_of(defaultLayer->begin(), defaultLayer->end(), [](const auto &dir) {
            return std::filesystem::exists(dir / "locale");
        }));

        for (const auto &modules : { std::vector<std::string>{ binaryName },
                                     std::vector<std::string>{ binaryName, "develop" } }) {
            SCOPED_TRACE(modules.size());
            runtime::RunContext lockedContext(**repo);
            const api::types::v1::BuilderProjectLockDependency base{ *project.base,
                                                                     { modules, reference },
                                                                     "base" };
            const api::types::v1::BuilderProjectLockDependency runtime{ *project.runtime,
                                                                        { modules, reference },
                                                                        "runtime" };
            const api::types::v1::BuilderProjectLock lock{ .dependencies = { base, runtime },
                                                           .sources = {},
                                                           .version = 1 };
            auto resolved = lockedContext.resolve(project, output, lock);
            ASSERT_TRUE(resolved) << resolved.error().message();

            const auto baseLayer = lockedContext.getBaseLayerPaths();
            const auto runtimeLayer = lockedContext.getRuntimeLayerPaths();
            ASSERT_TRUE(baseLayer);
            ASSERT_TRUE(runtimeLayer);
            for (const auto &layer : { *baseLayer, *runtimeLayer }) {
                ASSERT_EQ(layer.size(), modules.size());
                for (size_t i = 0; i < modules.size(); ++i) {
                    EXPECT_TRUE(std::filesystem::exists(layer[i] / modules[i]));
                    EXPECT_FALSE(std::filesystem::exists(layer[i] / "locale"));
                }
            }

            auto baseOnly = lock;
            baseOnly.dependencies.pop_back();
            ASSERT_TRUE(lockedContext.resolve(project, output, baseOnly));
            EXPECT_FALSE(lockedContext.hasRuntime());
        }
    }
}

TEST(RunContextBuildModules, BaseUsesLockedArchitectureOrBuildHost)
{
    for (const bool explicitArchitecture : { false, true }) {
        SCOPED_TRACE(explicitArchitecture);
        const auto host = package::Architecture::currentCPUArchitecture().toString();
        const std::string other = host == "arm64" ? "x86_64" : "arm64";
        const auto baseArchitecture = explicitArchitecture ? other : host;
        const std::string baseDeclaration =
          "org.test.Base/1.0.0" + (explicitArchitecture ? "/" + other : "");
        TempDir temporary;
        const auto root = temporary.path() / "repo";
        std::filesystem::create_directories(root);
        auto repository = repo::OSTreeRepo::loadOrCreate(
          root,
          api::types::v1::RepoConfigV2{
            .defaultRepo = "stable",
            .repos = { api::types::v1::Repo{ .name = "stable",
                                             .priority = 0,
                                             .url = "https://example.com/repo" } },
            .version = 2 });
        ASSERT_TRUE(repository) << repository.error().message();
        for (const auto &id : { "org.test.Base", "org.test.Runtime" }) {
            const auto directory = temporary.path() / id;
            std::filesystem::create_directories(directory / "files");
            api::types::v1::PackageInfoV2 info{
                .arch = { std::string(id) == "org.test.Base" ? baseArchitecture : other },
                .base = baseDeclaration,
                .channel = "main",
                .id = id,
                .kind = "runtime",
                .packageInfoV2Module = "binary",
                .version = "1.0.0.0"
            };
            std::ofstream(directory / "info.json") << nlohmann::json(info).dump();
            std::ofstream(directory / "files" / id) << id;
            ASSERT_TRUE((*repository)->importLayerDir(package::LayerDir(directory)));
        }
        api::types::v1::BuilderProject project;
        project.version = "1";
        project.package.id = "org.test.App";
        project.package.kind = "app";
        project.package.version = "1.0.0.0";
        project.package.architecture = other;
        project.runtime = "org.test.Runtime/1.0.0/" + other;
        api::types::v1::BuilderProjectLock lock{
            .dependencies = { { baseDeclaration,
                                { { "binary" },
                                  "main:org.test.Base/1.0.0.0/"
                                    + (explicitArchitecture ? other : "unknown") },
                                "base" },
                              { *project.runtime,
                                { { "binary" }, "main:org.test.Runtime/1.0.0.0/" + other },
                                "runtime" } },
            .sources = {},
            .version = 1
        };
        const auto original = nlohmann::json(lock);
        runtime::RunContext context(**repository);
        auto resolved = context.resolve(project, temporary.path() / "output", lock);
        ASSERT_TRUE(resolved) << resolved.error().message();
        ASSERT_TRUE(context.getBaseLayer());
        ASSERT_TRUE(context.getRuntimeLayer());
        EXPECT_EQ(context.getBaseLayer()->getReference().arch.toString(), baseArchitecture);
        EXPECT_EQ(context.getRuntimeLayer()->getReference().arch.toString(), other);
        EXPECT_EQ(nlohmann::json(lock), original);
    }
}

TEST_F(RunContextTest, layerExist)
{
    // Create a valid reference
    auto ref = package::Reference::parse("stable:org.example.test/1.0.0/x86_64");
    ASSERT_TRUE(ref.has_value()) << "Failed to create reference: " << ref.error().message();

    // Mock the default view
    api::types::v1::RepositoryCacheLayersItem mockItem;
    mockItem.state = repo::LayerState::Ready;
    mockItem.info.packageInfoV2Module = "binary";
    mockItem.info.id = "org.example.test";
    mockItem.info.version = "1.0.0";
    mockItem.info.kind = "app";
    mockItem.info.channel = "stable";
    mockItem.info.arch = { std::string{ "x86_64" } };

    EXPECT_CALL(*repo, getDefaultView(testing::_))
      .WillOnce(Return(repo->makeDefaultView(*ref, mockItem)));

    // Create runtime layer

    auto layer = ResolvedLayer::create(*ref, *repo);
    ASSERT_TRUE(layer.has_value()) << "Failed to create runtime layer: " << layer.error().message();
}

TEST_F(RunContextTest, DefaultViewMustContainPrimary)
{
    const auto ref = package::Reference::parse("stable:org.example.test/1.0.0/x86_64").value();
    repo::LayerItem extra;
    extra.state = repo::LayerState::Ready;
    extra.info.packageInfoV2Module = "develop";
    EXPECT_CALL(*repo, getDefaultView(ref)).WillOnce(Return(repo::LayerView{ extra }));
    EXPECT_CALL(*repo, getLayerItem(testing::_, testing::_)).Times(0);

    EXPECT_FALSE(ResolvedLayer::create(ref, *repo));
}

TEST_F(RunContextTest, layerNotExist)
{
    LINGLONG_TRACE("layerNotExist");

    // Create a valid reference
    auto ref = package::Reference::parse("stable:org.example.nonexistent/1.0.0/x86_64");
    ASSERT_TRUE(ref.has_value()) << "Failed to create reference: " << ref.error().message();

    EXPECT_CALL(*repo, getDefaultView(*ref)).WillOnce(Return(repo::LayerView{}));
    EXPECT_CALL(*repo, getLayerItem(testing::_, testing::_)).Times(0);

    // Attempt to create runtime layer

    auto layer = ResolvedLayer::create(*ref, *repo);
    EXPECT_FALSE(layer.has_value()) << "Expected layer creation to fail for non-existent layer";
    EXPECT_TRUE(layer.error().message().find("no primary module in view") != std::string::npos);
}

TEST_F(RunContextTest, ResolveOrdersAndFiltersModuleDirectoriesWithoutMounting)
{
    const auto ref = package::Reference::parse("stable:org.example.app/1.0.0/x86_64").value();
    for (const std::string main : { "binary", "runtime" }) {
        repo::LayerItem primary{ .state = repo::LayerState::Ready };
        primary.info.packageInfoV2Module = main;
        const auto view = repo->makeDefaultView(ref, primary, { "locale", main, "develop" });
        EXPECT_CALL(*repo, getDefaultView(ref)).WillRepeatedly(Return(view));
        auto all = ResolvedLayer::create(ref, *repo);
        ASSERT_TRUE(all) << all.error().message();
        ASSERT_EQ(all->getFilesDirs().size(), 3);
        EXPECT_EQ(all->getFilesDirs().front(),
                  tempDir->path() / "layers" / view[1].commit / "files");
        auto subset =
          ResolvedLayer::create(ref, *repo, std::vector<std::string>{ "develop", main });
        ASSERT_TRUE(subset);
        ASSERT_EQ(subset->getFilesDirs().size(), 2);
        EXPECT_EQ(subset->getFilesDirs().back(),
                  tempDir->path() / "layers" / view[2].commit / "files");
        auto exclude =
          ResolvedLayer::create(ref, *repo, std::nullopt, std::vector<std::string>{ "locale" });
        ASSERT_TRUE(exclude);
        EXPECT_EQ(exclude->getModules(), subset->getModules());
        auto single = ResolvedLayer::create(ref, *repo, std::vector<std::string>{ main });
        ASSERT_TRUE(single);
        EXPECT_EQ(single->getFilesDirs().size(), 1);
        EXPECT_FALSE(ResolvedLayer::create(ref, *repo, std::vector<std::string>{}));
        EXPECT_FALSE(ResolvedLayer::create(ref, *repo, std::vector<std::string>{ "develop" }));
        EXPECT_FALSE(
          ResolvedLayer::create(ref, *repo, std::vector<std::string>{ main, "missing" }));
        EXPECT_FALSE(
          ResolvedLayer::create(ref, *repo, std::nullopt, std::vector<std::string>{ main }));
        std::filesystem::remove_all(tempDir->path() / "layers" / view[1].commit);
        EXPECT_FALSE(ResolvedLayer::create(ref, *repo));
        EXPECT_FALSE(std::filesystem::exists(tempDir->path() / "merged"));
    }
}

TEST_F(RunContextTest, FiltersRunnableBeforeCheckingModuleDirectories)
{
    const auto ref = package::Reference::parse("stable:org.example.base/1.0.0/x86_64").value();
    repo::LayerItem primary{ .state = repo::LayerState::Ready };
    primary.info.kind = "base";
    const auto view = repo->makeDefaultView(ref, primary, { "binary", "develop", "locale" });
    std::filesystem::remove_all(tempDir->path() / "layers" / view[1].commit);
    EXPECT_CALL(*repo, getDefaultView(ref)).WillOnce(Return(view));
    EXPECT_CALL(*repo, getLayerItem(testing::_, testing::_)).Times(0);

    RunContext context(*repo);
    ResolveOptions options;
    options.resolveRuntimeEnvironment = false;
    options.depsExcludeDev = true;
    auto result = context.resolve(ref, options);
    ASSERT_TRUE(result) << result.error().message();
    const auto &base = context.getBaseLayer();
    ASSERT_TRUE(base);
    EXPECT_EQ(base->getPrimaryItem().commit, view[0].commit);
    EXPECT_THAT(base->getFilesDirs(),
                testing::ElementsAre(tempDir->path() / "layers" / view[0].commit / "files",
                                     tempDir->path() / "layers" / view[2].commit / "files"));
    EXPECT_EQ(context.getConfig().modules->at(ref.toString()), base->getModules());
}

TEST_F(RunContextTest, AppAndDependenciesUseTheirOwnModuleFilters)
{
    const auto app = package::Reference::parse("stable:org.test.App/1.0.0/x86_64").value();
    const auto base = package::Reference::parse("main:org.test.Base/1.0.0/x86_64").value();
    const auto runtime = package::Reference::parse("stable:org.test.Runtime/1.0.0/x86_64").value();
    repo::LayerItem primary{ .state = repo::LayerState::Ready };
    primary.info.kind = "app";
    primary.info.base = base.id;
    primary.info.runtime = runtime.toString();
    const std::vector<std::string> modules{ "binary", "develop", "locale" };
    const auto appModules = repo->makeDefaultView(app, primary, modules);
    primary.info.runtime.reset();
    primary.info.kind = "runtime";
    const auto runtimeModules = repo->makeDefaultView(runtime, primary, modules);
    primary.info.kind = "base";
    primary.info.base.clear();
    ASSERT_NO_FATAL_FAILURE(repo->installViews(
      { appModules, runtimeModules, repo->makeDefaultView(base, primary, modules) }));

    RunContext context(*repo);
    ResolveOptions options;
    options.resolveRuntimeEnvironment = false;
    options.depsExcludeDev = true;
    options.appModules = std::vector<std::string>{ "binary", "develop" };
    auto result = context.resolve(app, options);
    ASSERT_TRUE(result) << result.error().message();
    const auto &selected = *context.getConfig().modules;
    EXPECT_THAT(selected.at(app.toString()),
                testing::ElementsAre(testing::Key("binary"), testing::Key("develop")));
    EXPECT_THAT(selected.at(base.toString()),
                testing::ElementsAre(testing::Key("binary"), testing::Key("locale")));
    EXPECT_THAT(selected.at(runtime.toString()),
                testing::ElementsAre(testing::Key("binary"), testing::Key("locale")));
}

TEST_F(RunContextTest, resolveRunnableWithApp)
{
    // Keep same-version alternatives first. Neither the app channel nor cache order selects them.
    auto stableBase = mainBase;
    auto stableRuntime = mainRuntime;
    stableBase.channel = stableRuntime.channel = app.channel;
    ASSERT_NO_FATAL_FAILURE(
      repo->installViews({ appView(),
                           view(stableRuntime, "runtime", "org.deepin.base/23.0.0"),
                           view(stableBase, "base"),
                           runtimeView(),
                           view(mainBase, "base") }));

    RunContext context(*repo);
    auto result = context.resolve(app);
    ASSERT_TRUE(result) << result.error().message();
    ASSERT_TRUE(context.getAppLayer());
    ASSERT_TRUE(context.getRuntimeLayer());
    ASSERT_TRUE(context.getBaseLayer());
    EXPECT_EQ(context.getAppLayer()->getReference(), app);
    EXPECT_EQ(context.getRuntimeLayer()->getReference(), mainRuntime);
    EXPECT_EQ(context.getBaseLayer()->getReference(), mainBase);
    ASSERT_TRUE(context.getConfig().timezone);
    EXPECT_FALSE(context.getConfig().timezone->empty());
}

TEST_F(RunContextTest, dependsResolveSkipsHostRuntimeEnvironment)
{
    ASSERT_NO_FATAL_FAILURE(
      repo->installViews({ appView(), runtimeView(), view(mainBase, "base") }));
    RunContext context(*repo);
    auto result = context.resolve(app, ResolveOptions{ .resolveRuntimeEnvironment = false });
    ASSERT_TRUE(result) << result.error().message();
    EXPECT_TRUE(context.getAppLayer());
    EXPECT_TRUE(context.getRuntimeLayer());
    EXPECT_TRUE(context.getBaseLayer());
    EXPECT_FALSE(context.getConfig().overlayfs.has_value());
    EXPECT_FALSE(context.getConfig().timezone.has_value());
    EXPECT_FALSE(context.getConfig().resolvConf.has_value());
    EXPECT_FALSE(context.getConfig().hostDynamic.has_value());
}

TEST_F(RunContextTest, resolveRunnableWithRuntime)
{
    auto runtime = mainRuntime;
    runtime.channel = "stable";
    ASSERT_NO_FATAL_FAILURE(repo->installViews(
      { view(runtime, "runtime", "org.deepin.base/23.0.0"), view(mainBase, "base") }));

    RunContext context(*repo);
    auto result = context.resolve(runtime);
    ASSERT_TRUE(result) << result.error().message();
    EXPECT_FALSE(context.getAppLayer());
    ASSERT_TRUE(context.getRuntimeLayer());
    ASSERT_TRUE(context.getBaseLayer());
    EXPECT_EQ(context.getRuntimeLayer()->getReference(), runtime);
    EXPECT_EQ(context.getBaseLayer()->getReference(), mainBase);
}

TEST_F(RunContextTest, DependenciesInheritTargetArchitectureAndManualExtensionKeepsExplicitArch)
{
    const auto host = package::Architecture::currentCPUArchitecture();
    const auto other =
      package::Architecture::parse(host.toString() == "arm64" ? "x86_64" : "arm64").value();
    auto target = app;
    target.arch = other;
    auto base = mainBase;
    base.arch = other;
    auto runtime = mainRuntime;
    runtime.arch = other;
    auto extension =
      package::Reference::parse("main:org.example.extension/1.0.0/" + other.toString()).value();
    auto hostExtension = extension;
    hostExtension.arch = host;
    auto hostBase = base;
    hostBase.arch = host;
    auto hostRuntime = runtime;
    hostRuntime.arch = host;

    auto runtimeLayers = view(runtime, "runtime", base.id);
    runtimeLayers.front().info.extensions = std::vector<api::types::v1::ExtensionDefine>{
        { .directory = "/opt/extension", .name = extension.id, .version = "1.0.0" }
    };
    ASSERT_NO_FATAL_FAILURE(repo->installViews({ view(target, "app", base.id, runtime.id),
                                                 view(hostBase, "base"),
                                                 view(hostRuntime, "runtime", hostBase.id),
                                                 view(hostExtension, "extension"),
                                                 view(base, "base"),
                                                 runtimeLayers,
                                                 view(extension, "extension") }));
    RunContext context(*repo);
    auto result = context.resolve(
      target,
      ResolveOptions{ .resolveRuntimeEnvironment = false,
                      .extensionRefs = std::vector<std::string>{ hostExtension.toString() } });
    ASSERT_TRUE(result) << result.error().message();
    const auto &config = context.getConfig();
    EXPECT_EQ(config.base, base.toString());
    EXPECT_EQ(config.runtime, runtime.toString());
    ASSERT_TRUE(config.extensions);
    EXPECT_THAT(config.extensions->at(runtime.toString()),
                testing::ElementsAre(extension.toString()));
    EXPECT_THAT(config.extensions->at(target.toString()),
                testing::ElementsAre(hostExtension.toString()));
}

TEST_F(RunContextTest, DefaultDependencyArchOnlyAppliesToUnspecifiedBaseAndRuntime)
{
    const auto host = package::Architecture::currentCPUArchitecture();
    auto target = app;
    target.arch =
      package::Architecture::parse(host.toString() == "arm64" ? "x86_64" : "arm64").value();
    auto hostBase = mainBase;
    hostBase.arch = host;
    auto hostRuntime = mainRuntime;
    hostRuntime.arch = host;
    auto targetBase = mainBase;
    targetBase.arch = target.arch;
    auto targetRuntime = mainRuntime;
    targetRuntime.arch = target.arch;
    auto explicitTarget = target;
    explicitTarget.id = "org.example.explicit";
    ASSERT_NO_FATAL_FAILURE(repo->installViews(
      { view(target, "app", mainBase.id, mainRuntime.id),
        view(explicitTarget, "app", targetBase.toString(), targetRuntime.toString()),
        view(hostBase, "base"),
        view(hostRuntime, "runtime", hostBase.id),
        view(targetBase, "base"),
        view(targetRuntime, "runtime", targetBase.id) }));

    const ResolveOptions options{ .resolveRuntimeEnvironment = false,
                                  .defaultDependencyArch = host };
    RunContext context(*repo);
    auto result = context.resolve(target, options);
    ASSERT_TRUE(result) << result.error().message();
    EXPECT_EQ(context.getConfig().app, target.toString());
    EXPECT_EQ(context.getConfig().base, hostBase.toString());
    EXPECT_EQ(context.getConfig().runtime, hostRuntime.toString());

    RunContext explicitContext(*repo);
    auto explicitResult = explicitContext.resolve(explicitTarget, options);
    ASSERT_TRUE(explicitResult) << explicitResult.error().message();
    EXPECT_EQ(explicitContext.getConfig().base, targetBase.toString());
    EXPECT_EQ(explicitContext.getConfig().runtime, targetRuntime.toString());
}

TEST_F(RunContextTest, ExplicitDependencyChannelsOverrideMainAndTheAppChannel)
{
    auto requested = mainRuntime;
    requested.channel = "testing";
    auto otherBase = mainBase;
    otherBase.channel = "preview";
    ASSERT_NO_FATAL_FAILURE(repo->installViews(
      { view(app, "app", "preview:org.deepin.base/23.0.0", "testing:org.deepin.runtime/23.0.0"),
        runtimeView(),
        view(mainBase, "base"),
        view(requested, "runtime", otherBase.toString()),
        view(otherBase, "base") }));
    RunContext context(*repo);
    auto result = context.resolve(app, ResolveOptions{ .resolveRuntimeEnvironment = false });
    ASSERT_TRUE(result) << result.error().message();
    EXPECT_EQ(context.getConfig().base, otherBase.toString());
    EXPECT_EQ(context.getConfig().runtime, requested.toString());
}

TEST_F(RunContextTest, ExplicitDependencyChannelsDoNotFallBackToMain)
{
    const auto extension =
      package::Reference::parse("main:org.example.extension/1.0.0/x86_64").value();
    ASSERT_NO_FATAL_FAILURE(repo->installViews(
      { appView(), runtimeView(), view(mainBase, "base"), view(extension, "extension") }));
    const auto expectMissing = [&](ResolveOptions options, const std::string &expected) {
        SCOPED_TRACE(expected);
        RunContext context(*repo);
        options.resolveRuntimeEnvironment = false;
        auto result = context.resolve(app, options);
        ASSERT_FALSE(result);
        EXPECT_THAT(result.error().message(), testing::HasSubstr(expected));
        EXPECT_FALSE(context.getAppLayer());
    };
    expectMissing({ .runtimeRef = "testing:org.deepin.runtime/23.0.0" },
                  "testing:org.deepin.runtime");
    expectMissing({ .baseRef = "testing:org.deepin.base/23.0.0" }, "testing:org.deepin.base");
    expectMissing(
      { .extensionRefs = std::vector<std::string>{ "testing:org.example.extension/1.0.0" } },
      "extension is not installed");
}

TEST_F(RunContextTest, resolveRunnableWithBase)
{
    LINGLONG_TRACE("resolveRunnableWithBase");

    auto runnableRef = package::Reference::parse("stable:org.deepin.base/23.0.0/x86_64");
    ASSERT_TRUE(runnableRef.has_value())
      << "Failed to create reference: " << runnableRef.error().message();

    api::types::v1::RepositoryCacheLayersItem baseItem;
    baseItem.state = repo::LayerState::Ready;
    baseItem.info.packageInfoV2Module = "binary";
    baseItem.info.id = "org.deepin.base";
    baseItem.info.version = "23.0.0";
    baseItem.info.kind = "base";
    baseItem.info.channel = "stable";
    baseItem.info.arch = { std::string{ "x86_64" } };

    EXPECT_CALL(*repo, getDefaultView(*runnableRef))
      .Times(2)
      .WillRepeatedly(Return(repo->makeDefaultView(*runnableRef, baseItem)));

    RunContext context(*this->repo);
    auto result = context.resolve(*runnableRef);
    ASSERT_TRUE(result.has_value()) << "Failed to resolve runnable: " << result.error().message();

    EXPECT_FALSE(context.getAppLayer().has_value());
    EXPECT_FALSE(context.getRuntimeLayer().has_value());
    EXPECT_TRUE(context.getBaseLayer().has_value());
    ASSERT_TRUE(context.getConfig().overlayfs.has_value());
    EXPECT_EQ(*context.getConfig().overlayfs, "fuse");

    ResolveOptions opts;
    ASSERT_TRUE(opts.applyRuntimeConfig({ .overlayfs = "kernel" }));
    RunContext kernel(*repo);
    ASSERT_TRUE(kernel.resolve(*runnableRef, opts));
    EXPECT_EQ(kernel.getConfig().overlayfs, "kernel");
    EXPECT_NE(kernel.getContainerId(), context.getContainerId());
}

TEST_F(RunContextTest, resolveRunnableWithInvalidKind)
{
    LINGLONG_TRACE("resolveRunnableWithInvalidKind");

    auto runnableRef = package::Reference::parse("stable:org.example.invalid/1.0.0/x86_64");
    ASSERT_TRUE(runnableRef.has_value())
      << "Failed to create reference: " << runnableRef.error().message();

    api::types::v1::RepositoryCacheLayersItem invalidItem;
    invalidItem.state = repo::LayerState::Ready;
    invalidItem.info.packageInfoV2Module = "binary";
    invalidItem.info.id = "org.example.invalid";
    invalidItem.info.version = "1.0.0";
    invalidItem.info.kind = "invalid";
    invalidItem.info.channel = "stable";
    invalidItem.info.arch = { std::string{ "x86_64" } };

    EXPECT_CALL(*repo, getDefaultView(*runnableRef))
      .WillOnce(Return(repo->makeDefaultView(*runnableRef, invalidItem)));

    RunContext context(*this->repo);
    auto result = context.resolve(*runnableRef);
    EXPECT_FALSE(result.has_value()) << "Expected resolve to fail for invalid kind";
    EXPECT_TRUE(result.error().message().find("kind") != std::string::npos
                || result.error().message().find("not runnable") != std::string::npos);
}

TEST_F(RunContextTest, resolveHostDynamicPaths)
{
    LINGLONG_TRACE("resolveHostDynamicPaths");

    auto baseRef = package::Reference::parse("stable:org.deepin.base/23.0.0/x86_64");
    ASSERT_TRUE(baseRef.has_value())
      << "Failed to create base reference: " << baseRef.error().message();

    api::types::v1::RepositoryCacheLayersItem baseItem;
    baseItem.state = repo::LayerState::Ready;
    baseItem.info.packageInfoV2Module = "binary";
    baseItem.info.id = "org.deepin.base";
    baseItem.info.version = "23.0.0";
    baseItem.info.kind = "base";
    baseItem.info.channel = "stable";
    baseItem.info.arch = { std::string{ "x86_64" } };

    EXPECT_CALL(*repo, getDefaultView(*baseRef))
      .WillOnce(Return(repo->makeDefaultView(*baseRef, baseItem)));

    RunContext context(*this->repo);
    auto result = context.resolve(*baseRef);
    ASSERT_TRUE(result.has_value()) << "Failed to resolve runnable: " << result.error().message();

    constexpr std::array<const char *, 7> candidates{
        "/etc/machine-id",   "/usr/lib/locale",       "/usr/share/fonts",       "/usr/share/icons",
        "/usr/share/themes", "/var/cache/fontconfig", "/usr/local/share/fonts",
    };

    const auto &config = context.getConfig();
    auto findMount = [&config](std::string_view destination) -> const api::types::v1::Mount * {
        if (!config.hostDynamic) {
            return nullptr;
        }
        auto it = std::find_if(config.hostDynamic->begin(),
                               config.hostDynamic->end(),
                               [destination](const auto &mount) {
                                   return mount.destination == destination;
                               });
        return it == config.hostDynamic->end() ? nullptr : &*it;
    };

    std::size_t expectedCount = 0;
    for (const auto *path : candidates) {
        SCOPED_TRACE(path);
        std::error_code ec;
        const bool exists = std::filesystem::exists(path, ec);
        ASSERT_FALSE(ec) << ec.message();

        const auto *mount = findMount(path);
        if (!exists) {
            EXPECT_EQ(mount, nullptr);
            continue;
        }

        ++expectedCount;
        ASSERT_NE(mount, nullptr);
        EXPECT_EQ(mount->destination, path);
        EXPECT_EQ(mount->source, path);
        EXPECT_EQ(mount->type, "bind");
        ASSERT_TRUE(mount->options.has_value());
        EXPECT_EQ(*mount->options, (std::vector<std::string>{ "rbind", "ro", "rslave" }));
        ASSERT_TRUE(mount->srcType.has_value());
        EXPECT_EQ(*mount->srcType, std::filesystem::is_directory(path) ? "dir" : "file");
    }

    if (expectedCount == 0) {
        EXPECT_FALSE(config.hostDynamic.has_value());
        return;
    }

    ASSERT_TRUE(config.hostDynamic.has_value());
    // resolveHostDynamic() mounts every existing entry of its internal paths
    // array, and the packaging branch may add more directories to that list.
    // Only assert a lower bound here and validate every produced mount below,
    // so this test stays compatible with such patches.
    EXPECT_GE(config.hostDynamic->size(), expectedCount);
    for (const auto &mount : *config.hostDynamic) {
        EXPECT_TRUE(mount.srcType.has_value());
    }
}

TEST_F(RunContextTest, resolveRunnableRejectsUnavailableManualExtension)
{
    LINGLONG_TRACE("resolve a manual extension with an unavailable module view");

    const auto baseRef = package::Reference::parse("stable:org.test.Base/1.0.0/x86_64");
    const auto extensionRef = package::Reference::parse("stable:org.test.Extension/1.0.0/x86_64");
    ASSERT_TRUE(baseRef);
    ASSERT_TRUE(extensionRef);

    repo::LayerItem baseItem;
    baseItem.state = repo::LayerState::Ready;
    baseItem.info.id = baseRef->id;
    baseItem.info.version = baseRef->version.toString();
    baseItem.info.kind = "base";
    baseItem.info.channel = baseRef->channel;
    baseItem.info.arch = { baseRef->arch.toString() };
    baseItem.info.packageInfoV2Module = "binary";

    auto extensionItem = baseItem;
    extensionItem.info.id = extensionRef->id;
    extensionItem.info.kind = "extension";

    auto extensionView = repo->makeDefaultView(*extensionRef, extensionItem);
    ASSERT_NO_FATAL_FAILURE(
      repo->installViews({ repo->makeDefaultView(*baseRef, baseItem), extensionView }));
    std::filesystem::remove_all(tempDir->path() / "layers" / extensionView.front().commit);

    RunContext context(*repo);
    auto result = context.resolve(
      *baseRef,
      ResolveOptions{ .resolveRuntimeEnvironment = false,
                      .extensionRefs = std::vector<std::string>{ extensionRef->toString() } });
    ASSERT_FALSE(result.has_value());
    EXPECT_FALSE(context.getBaseLayer().has_value());
    EXPECT_TRUE(context.getExtensionLayers().empty());
}

TEST_F(RunContextTest, resolveRunnableSkipsUnavailableAutomaticExtension)
{
    LINGLONG_TRACE("resolve automatic extensions even if an earlier one is unavailable");

    const auto baseRef = package::Reference::parse("stable:org.test.Base/1.0.0/x86_64");
    const auto missingRef = package::Reference::parse("stable:org.test.Missing/1.0.0/x86_64");
    const auto validRef = package::Reference::parse("stable:org.test.Valid/1.0.0/x86_64");
    ASSERT_TRUE(baseRef);
    ASSERT_TRUE(missingRef);
    ASSERT_TRUE(validRef);

    repo::LayerItem baseItem;
    baseItem.state = repo::LayerState::Ready;
    baseItem.info.id = baseRef->id;
    baseItem.info.version = baseRef->version.toString();
    baseItem.info.kind = "base";
    baseItem.info.channel = baseRef->channel;
    baseItem.info.arch = { baseRef->arch.toString() };
    baseItem.info.packageInfoV2Module = "binary";
    baseItem.info.extensions = std::vector<api::types::v1::ExtensionDefine>{
        { .directory = "/opt/extensions/" + missingRef->id,
          .name = missingRef->id,
          .version = missingRef->version.toString() },
        { .channel = validRef->channel,
          .directory = "/opt/extensions/" + validRef->id,
          .name = validRef->id,
          .version = validRef->version.toString() },
    };

    auto extensionItem = baseItem;
    extensionItem.info.extensions.reset();
    extensionItem.info.id = validRef->id;
    extensionItem.info.kind = "extension";

    // Missing from main, even though the extension exists on the parent's stable channel.
    ASSERT_NO_FATAL_FAILURE(
      repo->installViews({ repo->makeDefaultView(*baseRef, baseItem),
                           repo->makeDefaultView(*missingRef, extensionItem),
                           repo->makeDefaultView(*validRef, extensionItem) }));

    RunContext context(*repo);
    auto result = context.resolve(*baseRef, ResolveOptions{ .resolveRuntimeEnvironment = false });
    ASSERT_TRUE(result) << result.error().message();
    ASSERT_TRUE(context.getBaseLayer());
    ASSERT_EQ(context.getExtensionLayers().size(), 1);
    EXPECT_EQ(context.getExtensionLayers().front().getReference(), *validRef);
    EXPECT_THAT(context.getConfig().extensions->at(baseRef->toString()),
                testing::ElementsAre(validRef->toString()));
}

TEST_F(RunContextTest, toConfig)
{
    const auto extension =
      package::Reference::parse("stable:org.example.extension/1.0.0/x86_64").value();
    ASSERT_NO_FATAL_FAILURE(repo->installViews(
      { appView(), runtimeView(), view(mainBase, "base"), view(extension, "extension") }));
    RunContext context(*repo);
    auto result = context.resolve(
      app,
      ResolveOptions{ .extensionRefs = std::vector<std::string>{ extension.toString() } });
    ASSERT_TRUE(result) << result.error().message();

    const auto &config = context.getConfig();
    EXPECT_EQ(config.app, app.toString());
    EXPECT_EQ(config.base, mainBase.toString());
    EXPECT_EQ(config.runtime, mainRuntime.toString());
    ASSERT_TRUE(config.extensions);
    EXPECT_THAT(config.extensions->at(app.toString()), testing::ElementsAre(extension.toString()));
}

TEST_F(RunContextTest, resolveFromConfig)
{
    LINGLONG_TRACE("resolveFromConfig");

    auto runtimeRef = package::Reference::parse("stable:org.deepin.runtime/23.0.0/x86_64");
    ASSERT_TRUE(runtimeRef.has_value())
      << "Failed to create runtime reference: " << runtimeRef.error().message();

    auto baseRef = package::Reference::parse("stable:org.deepin.base/23.0.0/x86_64");
    ASSERT_TRUE(baseRef.has_value())
      << "Failed to create base reference: " << baseRef.error().message();

    auto appRef = package::Reference::parse("stable:org.example.app/1.0.0/x86_64");
    ASSERT_TRUE(appRef.has_value())
      << "Failed to create app reference: " << appRef.error().message();

    auto extensionRef = package::Reference::parse("stable:org.example.extension/1.0.0/x86_64");
    ASSERT_TRUE(extensionRef.has_value())
      << "Failed to create extension reference: " << extensionRef.error().message();

    api::types::v1::RunContextConfig config;
    config.version = "1";
    config.overlayfs = "kernel";
    config.base = baseRef->toString();
    config.runtime = runtimeRef->toString();
    config.app = appRef->toString();
    config.resolvConf = "/run/systemd/resolve/stub-resolv.conf";
    config.hostDynamic = std::vector<api::types::v1::Mount>{
        { .destination = "/etc/hosts", .source = "/etc/hosts", .srcType = "file", .type = "bind" },
    };
    config.extensions = std::map<std::string, std::vector<std::string>>{
        { appRef->toString(), std::vector<std::string>{ extensionRef->toString() } }
    };

    api::types::v1::RepositoryCacheLayersItem baseItem;
    baseItem.state = repo::LayerState::Ready;
    baseItem.commit = std::string(64, 'a');
    baseItem.info.packageInfoV2Module = "binary";
    baseItem.info.id = "org.deepin.base";
    baseItem.info.version = "23.0.0";
    baseItem.info.kind = "base";
    baseItem.info.channel = "stable";
    baseItem.info.arch = { std::string{ "x86_64" } };

    api::types::v1::RepositoryCacheLayersItem runtimeItem;
    runtimeItem.state = repo::LayerState::Ready;
    runtimeItem.commit = std::string(64, 'b');
    runtimeItem.info.packageInfoV2Module = "binary";
    runtimeItem.info.id = "org.deepin.runtime";
    runtimeItem.info.version = "23.0.0";
    runtimeItem.info.kind = "runtime";
    runtimeItem.info.channel = "stable";
    runtimeItem.info.arch = { std::string{ "x86_64" } };

    api::types::v1::RepositoryCacheLayersItem appItem;
    appItem.state = repo::LayerState::Ready;
    appItem.commit = std::string(64, 'c');
    appItem.info.packageInfoV2Module = "binary";
    appItem.info.id = "org.example.app";
    appItem.info.version = "1.0.0";
    appItem.info.kind = "app";
    appItem.info.channel = "stable";
    appItem.info.arch = { std::string{ "x86_64" } };

    api::types::v1::RepositoryCacheLayersItem extensionItem;
    extensionItem.state = repo::LayerState::Ready;
    extensionItem.commit = std::string(64, 'd');
    extensionItem.info.packageInfoV2Module = "binary";
    extensionItem.info.id = "org.example.extension";
    extensionItem.info.version = "1.0.0";
    extensionItem.info.kind = "extension";
    extensionItem.info.channel = "stable";
    extensionItem.info.arch = { std::string{ "x86_64" } };

    config.modules = std::map<std::string, std::map<std::string, std::string>>{
        { *config.base, { { "binary", baseItem.commit } } },
        { *config.runtime, { { "binary", runtimeItem.commit } } },
        { *config.app, { { "binary", appItem.commit } } },
        { extensionRef->toString(), { { "binary", extensionItem.commit } } }
    };
    ASSERT_NO_FATAL_FAILURE(repo->recordLayers({ baseItem, runtimeItem, appItem, extensionItem }));

    RunContext context(*this->repo);
    auto result = context.resolve(config);
    ASSERT_TRUE(result.has_value()) << "Failed to resolve config: " << result.error().message();

    const auto &retConfig = context.getConfig();
    EXPECT_EQ(retConfig.version, "1");
    EXPECT_EQ(retConfig.modules, config.modules);
    EXPECT_TRUE(retConfig.base.has_value());
    EXPECT_EQ(retConfig.base.value(), baseRef->toString());
    EXPECT_TRUE(retConfig.runtime.has_value());
    EXPECT_EQ(retConfig.runtime.value(), runtimeRef->toString());
    EXPECT_TRUE(retConfig.app.has_value());
    EXPECT_EQ(retConfig.app.value(), appRef->toString());
    ASSERT_TRUE(retConfig.resolvConf.has_value());
    EXPECT_EQ(*retConfig.resolvConf, "/run/systemd/resolve/stub-resolv.conf");
    ASSERT_TRUE(retConfig.hostDynamic.has_value());
    ASSERT_EQ(retConfig.hostDynamic->size(), 1);
    EXPECT_EQ(retConfig.hostDynamic->front().destination, "/etc/hosts");
    EXPECT_EQ(retConfig.hostDynamic->front().srcType, "file");
    ASSERT_TRUE(retConfig.extensions.has_value());
    ASSERT_FALSE(retConfig.extensions->empty());
    ASSERT_EQ(retConfig.extensions->size(), 1);

    EXPECT_TRUE(context.getBaseLayer().has_value());
    EXPECT_TRUE(context.getRuntimeLayer().has_value());
    EXPECT_TRUE(context.getAppLayer().has_value());

    (*config.modules)[extensionRef->toString()]["binary"] = std::string(64, '0');
    RunContext restored(*repo);
    auto withoutExtension = restored.resolve(config);
    ASSERT_FALSE(withoutExtension.has_value());
    EXPECT_THAT(withoutExtension.error().message(),
                ::testing::HasSubstr("failed to create extension layer"));
    EXPECT_FALSE(restored.getAppLayer());
    EXPECT_TRUE(restored.getExtensionLayers().empty());
}

TEST_F(RunContextTest, resolveFromConfigBaseOnly)
{
    LINGLONG_TRACE("resolveFromConfigBaseOnly");

    auto baseRef = package::Reference::parse("stable:org.deepin.base/23.0.0/x86_64");
    ASSERT_TRUE(baseRef.has_value())
      << "Failed to create base reference: " << baseRef.error().message();

    api::types::v1::RunContextConfig config;
    config.version = "1";
    config.overlayfs = "kernel";
    config.base = baseRef->toString();
    config.runtime = std::nullopt;
    config.app = std::nullopt;
    config.extensions = std::nullopt;

    api::types::v1::RepositoryCacheLayersItem baseItem;
    baseItem.state = repo::LayerState::Ready;
    baseItem.commit = std::string(64, 'a');
    baseItem.info.packageInfoV2Module = "binary";
    baseItem.info.id = "org.deepin.base";
    baseItem.info.version = "23.0.0";
    baseItem.info.kind = "base";
    baseItem.info.channel = "stable";
    baseItem.info.arch = { std::string{ "x86_64" } };

    config.modules = std::map<std::string, std::map<std::string, std::string>>{
        { *config.base, { { "binary", baseItem.commit } } }
    };
    ASSERT_NO_FATAL_FAILURE(repo->recordLayers({ baseItem }));

    RunContext context(*this->repo);
    auto result = context.resolve(config);
    ASSERT_TRUE(result.has_value()) << "Failed to resolve config: " << result.error().message();

    EXPECT_EQ(context.getConfig().version, "1");
    EXPECT_TRUE(context.getBaseLayer().has_value());
    EXPECT_FALSE(context.getRuntimeLayer().has_value());
    EXPECT_FALSE(context.getAppLayer().has_value());
}

TEST_F(RunContextTest, resolveWithCDIDevicesInOptions)
{
    LINGLONG_TRACE("resolveWithCDIDevicesInOptions");

    auto baseRef = package::Reference::parse("stable:org.deepin.base/23.0.0/x86_64");
    ASSERT_TRUE(baseRef.has_value())
      << "Failed to create base reference: " << baseRef.error().message();

    api::types::v1::RepositoryCacheLayersItem baseItem;
    baseItem.state = repo::LayerState::Ready;
    baseItem.commit = std::string(64, 'a');
    baseItem.info.packageInfoV2Module = "binary";
    baseItem.info.id = "org.deepin.base";
    baseItem.info.version = "23.0.0";
    baseItem.info.kind = "base";
    baseItem.info.channel = "stable";
    baseItem.info.arch = { std::string{ "x86_64" } };

    EXPECT_CALL(*repo, getDefaultView(*baseRef))
      .WillOnce(Return(repo->makeDefaultView(*baseRef, baseItem)));

    const auto specPath = tempDir->path() / "vendor.yaml";
    std::ofstream spec(specPath);
    spec << R"(cdiVersion: "0.6.0"
kind: "vendor.com/device"
devices:
  - name: "gpu0"
    containerEdits:
      env:
        - "FOO=BAR"
)";
    spec.close();

    RunContext context(*this->repo);
    auto result = context.resolve(
      *baseRef,
      ResolveOptions{
        .cdiDevices = std::vector<api::types::v1::CdiDeviceEntry>{ api::types::v1::CdiDeviceEntry{
          .kind = "vendor.com/device",
          .name = "gpu0",
          .spec =
            api::types::v1::CdiSpec{
              .checksum = specChecksum(specPath),
              .path = specPath.string(),
            },
        } },
      });
    ASSERT_TRUE(result.has_value()) << "Failed to resolve config: " << result.error().message();

    const auto &retConfig = context.getConfig();
    ASSERT_TRUE(retConfig.cdiDevices.has_value());
    ASSERT_EQ(retConfig.cdiDevices->size(), 1);
    EXPECT_EQ(retConfig.cdiDevices->at(0).kind, "vendor.com/device");
    EXPECT_EQ(retConfig.cdiDevices->at(0).name, "gpu0");
    EXPECT_EQ(retConfig.cdiDevices->at(0).spec.path, specPath.string());
    EXPECT_FALSE(retConfig.cdiDevices->at(0).spec.checksum.empty());

    ASSERT_TRUE(retConfig.modules);
    ASSERT_NO_FATAL_FAILURE(repo->recordLayers({ baseItem }));

    RunContext restored(*this->repo);
    result = restored.resolve(retConfig);
    ASSERT_TRUE(result.has_value())
      << "Failed to resolve config with CDI: " << result.error().message();

    ASSERT_TRUE(restored.getConfig().cdiDevices.has_value());
    ASSERT_EQ(restored.getConfig().cdiDevices->size(), 1);
    EXPECT_EQ(restored.getConfig().cdiDevices->at(0).spec.path, specPath.string());
}

TEST_F(RunContextTest, cdiEnvPreservesEqualsInValue)
{
    LINGLONG_TRACE("cdiEnvPreservesEqualsInValue");

    auto baseRef = package::Reference::parse("stable:org.deepin.base/23.0.0/x86_64");
    ASSERT_TRUE(baseRef.has_value())
      << "Failed to create base reference: " << baseRef.error().message();

    api::types::v1::RepositoryCacheLayersItem baseItem;
    baseItem.state = repo::LayerState::Ready;
    baseItem.info.packageInfoV2Module = "binary";
    baseItem.info.id = "org.deepin.base";
    baseItem.info.version = "23.0.0";
    baseItem.info.kind = "base";
    baseItem.info.channel = "stable";
    baseItem.info.arch = { std::string{ "x86_64" } };

    EXPECT_CALL(*repo, getDefaultView(*baseRef))
      .WillOnce(Return(repo->makeDefaultView(*baseRef, baseItem)));

    const auto specPath = tempDir->path() / "vendor-env.yaml";
    std::ofstream spec(specPath);
    spec << R"(cdiVersion: "0.6.0"
kind: "vendor.com/device"
devices:
  - name: "gpu0"
    containerEdits:
      env:
        - "FOO=a=b"
)";
    spec.close();

    RunContext context(*this->repo);
    auto result = context.resolve(
      *baseRef,
      ResolveOptions{
        .cdiDevices = std::vector<api::types::v1::CdiDeviceEntry>{ api::types::v1::CdiDeviceEntry{
          .kind = "vendor.com/device",
          .name = "gpu0",
          .spec =
            api::types::v1::CdiSpec{
              .checksum = specChecksum(specPath),
              .path = specPath.string(),
            },
        } },
      });
    ASSERT_TRUE(result.has_value()) << "Failed to resolve config: " << result.error().message();

    const auto basePath = tempDir->path() / "base";
    const auto bundlePath = tempDir->path() / "bundle";
    std::filesystem::create_directories(basePath);
    std::filesystem::create_directories(bundlePath);

    generator::ContainerCfgBuilder builder;
    builder.setAppId("org.deepin.base")
      .setBasePath(basePath)
      .setBundlePath(bundlePath)
      .disablePatch();

    result = context.setupCDIDevices(builder);
    ASSERT_TRUE(result.has_value()) << "Failed to apply CDI edits: " << result.error().message();

    result = builder.build();
    ASSERT_TRUE(result.has_value()) << "Failed to build OCI config: " << result.error().message();

    ASSERT_TRUE(builder.getConfig().process.has_value());
    ASSERT_TRUE(builder.getConfig().process->env.has_value());
    EXPECT_THAT(*builder.getConfig().process->env, ::testing::Contains("FOO=a=b"));
}

TEST_F(RunContextTest, resolveFromConfigRequiresModules)
{
    api::types::v1::RunContextConfig config;
    config.version = "1";
    config.overlayfs = "kernel";
    config.base = "stable:org.deepin.base/23.0.0/x86_64";
    EXPECT_CALL(*repo, getLayerItem(testing::_, testing::_)).Times(0);

    RunContext context(*repo);
    auto result = context.resolve(config);
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("missing recorded modules"));
}

TEST_F(RunContextTest, resolveFromConfigRequiresResolvedOverlayBackend)
{
    api::types::v1::RunContextConfig config;
    config.version = "1";
    config.modules.emplace();
    RunContext context(*repo);
    auto missing = context.resolve(config);
    ASSERT_FALSE(missing);
    EXPECT_THAT(missing.error().message(), ::testing::HasSubstr("missing overlayfs"));
    for (const auto *mode : { "auto", "", "unsupported" }) {
        SCOPED_TRACE(mode);
        config.overlayfs = mode;
        auto result = context.resolve(config);
        ASSERT_FALSE(result);
        EXPECT_THAT(result.error().message(), ::testing::HasSubstr("overlayfs"));
    }
}

TEST_F(RunContextTest, resolveFromConfigVersionMismatch)
{
    LINGLONG_TRACE("resolveFromConfigVersionMismatch");

    api::types::v1::RunContextConfig config;
    config.version = "2";
    config.base = "stable:org.deepin.base/23.0.0/x86_64";

    RunContext context(*this->repo);
    auto result = context.resolve(config);
    ASSERT_FALSE(result.has_value()) << "Expected resolve to fail for version mismatch";
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("version mismatch"));
}

TEST(ResolveOptionsTest, RuntimeConfigSelectsOverlayBackend)
{
    ResolveOptions opts;
    EXPECT_EQ(opts.overlayMode, utils::OverlayMode::Auto);
    ASSERT_TRUE(opts.applyRuntimeConfig({ .overlayfs = "fuse" }));
    EXPECT_EQ(opts.overlayMode, utils::OverlayMode::FUSE);
    ASSERT_TRUE(opts.applyRuntimeConfig({ .overlayfs = "auto" }));
    EXPECT_EQ(opts.overlayMode, utils::OverlayMode::Auto);
    EXPECT_FALSE(opts.applyRuntimeConfig({ .overlayfs = "" }));
    EXPECT_FALSE(opts.applyRuntimeConfig({ .overlayfs = "unsupported" }));
}

TEST(ResolveOptionsTest, ApplyRuntimeConfigSetsExtDefs)
{
    ResolveOptions opts;

    api::types::v1::RuntimeConfigure runtimeConfig;
    runtimeConfig.extDefs = std::map<std::string, std::vector<api::types::v1::ExtensionDefine>>{
        { "org.deepin.base",
          { api::types::v1::ExtensionDefine{
            .directory = "/opt/extensions/test",
            .name = "test-extension",
            .version = "1.0.0",
          } } }
    };

    auto result = opts.applyRuntimeConfig(runtimeConfig);
    ASSERT_TRUE(result);
    ASSERT_TRUE(opts.externalExtensionDefs.has_value());
    EXPECT_EQ(opts.externalExtensionDefs->size(), 1);
}

TEST(ResolveOptionsTest, ApplyRuntimeConfigSetsMounts)
{
    ResolveOptions opts;

    api::types::v1::RuntimeConfigure runtimeConfig;
    runtimeConfig.mounts = std::vector<api::types::v1::Mount>{
        { .destination = "/tmp/test",
          .options = std::vector<std::string>{ "rw", "rbind" },
          .source = "/host/tmp",
          .type = "bind" },
    };

    auto result = opts.applyRuntimeConfig(runtimeConfig);
    ASSERT_TRUE(result);
    ASSERT_TRUE(opts.mounts.has_value());
    EXPECT_EQ(opts.mounts->size(), 1);
    EXPECT_EQ(opts.mounts->at(0).destination, "/tmp/test");
    EXPECT_EQ(opts.mounts->at(0).source, "/host/tmp");
}

TEST(CdiConfigTest, AcceptsEmptyDeviceConfig)
{
    TempDir tempDir;
    const auto specPath = tempDir.path() / "nvidia.yaml";
    std::ofstream spec(specPath);
    spec << R"(cdiVersion: "0.6.0"
kind: "nvidia.com/gpu"
devices:
  - name: "all"
    containerEdits:
      env:
        - "NVIDIA_VISIBLE_DEVICES=all"
)";
    spec.close();

    api::types::v1::RuntimeConfigure runtimeConfig;
    runtimeConfig.devices = std::vector<api::types::v1::Device>{};
    cli::RunOptions runOptions;
    runOptions.cdiSpecDir = { tempDir.path().string() };

    auto result = runtime::resolveCdiDevices({}, runtimeConfig, runOptions);
    ASSERT_TRUE(result);
    ASSERT_TRUE(result->has_value());
    EXPECT_TRUE((*result)->empty());
}

TEST(CdiConfigTest, RejectsInvalidDeviceConfig)
{
    api::types::v1::RuntimeConfigure runtimeConfig;
    runtimeConfig.devices = std::vector<api::types::v1::Device>{ "invalid-device" };
    cli::RunOptions runOptions;

    auto result = runtime::resolveCdiDevices({}, runtimeConfig, runOptions);
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("invalid device format"));
}

TEST(CdiConfigTest, UsesCliSpecDirectories)
{
    TempDir tempDir;
    const auto specPath = tempDir.path() / "vendor.yaml";
    std::ofstream spec(specPath);
    spec << R"(cdiVersion: "0.6.0"
kind: "vendor.com/device"
devices:
  - name: "gpu0"
    containerEdits:
      env:
        - "FOO=GPU0"
  - name: "gpu1"
    containerEdits:
      env:
        - "FOO=GPU1"
)";
    spec.close();

    api::types::v1::RuntimeConfigure runtimeConfig;
    runtimeConfig.devices = std::vector<api::types::v1::Device>{ "vendor.com/device=gpu0" };

    cli::RunOptions runOptions;
    runOptions.cdiSpecDir = { tempDir.path().string() };

    auto result = runtime::resolveCdiDevices({}, runtimeConfig, runOptions);
    ASSERT_TRUE(result);
    ASSERT_TRUE(result->has_value());
    ASSERT_EQ((*result)->size(), 1);
    EXPECT_EQ((*result)->at(0).name, "gpu0");
}

TEST(CdiConfigTest, RelativeSpecDirectorySurvivesRunContextRestoreInAnotherDirectory)
{
    namespace fs = std::filesystem;
    TempDir directory;
    ASSERT_TRUE(fs::create_directory(directory.path() / "specs"));
    ASSERT_TRUE(fs::create_directory(directory.path() / "other"));
    const auto spec = directory.path() / "specs/gpu.json";
    std::ofstream(spec) << R"({
        "cdiVersion":"0.6.0","kind":"vendor.com/device",
        "devices":[{"name":"gpu","containerEdits":{"env":["TEST=1"]}}]
    })";
    const auto previous = fs::current_path();
    const auto restoreDirectory = utils::finally::finally([&previous] {
        fs::current_path(previous);
    });
    fs::current_path(directory.path());
    cli::RunOptions options;
    options.cdiSpecDir = { "specs" };
    options.cdiDevices = { "vendor.com/device=gpu" };
    auto devices = runtime::resolveCdiDevices({}, std::nullopt, options);
    ASSERT_TRUE(devices) << devices.error().message();
    ASSERT_TRUE(*devices);
    ASSERT_EQ((**devices).size(), 1);
    EXPECT_TRUE(fs::path((**devices).front().spec.path).is_absolute());

    api::types::v1::RunContextConfig context;
    context.version = "1";
    context.cdiDevices = **devices;
    const auto restored = nlohmann::json(context).get<api::types::v1::RunContextConfig>();
    fs::current_path(directory.path() / "other");
    auto edits = cdi::getCDIDeviceEdits(restored.cdiDevices->front());
    ASSERT_TRUE(edits) << edits.error().message();
    ASSERT_TRUE(edits->env);
    EXPECT_EQ(*edits->env, (std::vector<std::string>{ "TEST=1" }));
}

TEST(CdiConfigTest, CliDevicesOverrideConfig)
{
    TempDir tempDir;
    const auto specPath = tempDir.path() / "vendor.yaml";
    std::ofstream spec(specPath);
    spec << R"(cdiVersion: "0.6.0"
kind: "vendor.com/device"
devices:
  - name: "gpu0"
    containerEdits:
      env:
        - "FOO=GPU0"
  - name: "gpu1"
    containerEdits:
      env:
        - "FOO=GPU1"
)";
    spec.close();

    api::types::v1::RuntimeConfigure runtimeConfig;
    runtimeConfig.devices = std::vector<api::types::v1::Device>{ "vendor.com/device=gpu0" };

    cli::RunOptions runOptions;
    runOptions.cdiSpecDir = { tempDir.path().string() };
    runOptions.cdiDevices = { "vendor.com/device=gpu1" };

    auto result = runtime::resolveCdiDevices({}, runtimeConfig, runOptions);
    ASSERT_TRUE(result);
    ASSERT_TRUE(result->has_value());
    ASSERT_EQ((*result)->size(), 1);
    EXPECT_EQ((*result)->at(0).name, "gpu1");
}

TEST(ResolveOptionsTest, AppliesRuntimeLayersWithResolvedCdiDevices)
{
    TempDir temporary;
    const auto spec = temporary.path() / "gpu.json";
    std::ofstream(spec) << R"({
        "cdiVersion":"0.6.0","kind":"vendor.com/device",
        "devices":[
            {"name":"default","containerEdits":{"env":["TEST=default"]}},
            {"name":"configured","containerEdits":{"env":["TEST=config"]}},
            {"name":"cli","containerEdits":{"env":["TEST=cli"]}}
        ]
    })";

    runtime::CdiDriverGeneration defaults;
    defaults.specDir = temporary.path();
    defaults.devices = {
        api::types::v1::CdiDeviceRequest{ "vendor.com/device=default", spec.string() },
        api::types::v1::CdiDeviceRequest{ "vendor.com/device=configured",
                                          (temporary.path() / "missing.json").string() }
    };
    api::types::v1::RuntimeConfigure configured;
    configured.devices = std::vector<api::types::v1::Device>{
        api::types::v1::CdiDeviceRequest{ "vendor.com/device=configured", spec.string() }
    };
    configured.env = std::map<std::string, std::string>{ { "ORDER", "config" } };
    configured.disableXdp = false;

    cli::RunOptions runOptions;
    runOptions.cdiSpecDir.clear();
    runOptions.envs = { "ORDER=cli" };
    runOptions.disableXdp = true;
    ResolveOptions resolve;
    ASSERT_TRUE(resolve.applyOptions(configured, runOptions));
    EXPECT_FALSE(resolve.cdiDevices);

    auto devices = runtime::resolveCdiDevices(defaults, configured, runOptions);
    ASSERT_TRUE(devices) << devices.error().message();
    ASSERT_TRUE(*devices);
    ASSERT_EQ((*devices)->size(), 2);
    EXPECT_EQ((*devices)->at(0).name, "default");
    EXPECT_EQ((*devices)->at(1).name, "configured");

    runtime::RunContainerOptions container;
    ASSERT_TRUE(container.applyRuntimeConfig(configured));
    ASSERT_TRUE(container.applyCliRunOptions(runOptions));
    EXPECT_EQ(container.getEnv().at("ORDER"), "cli");
    EXPECT_TRUE(container.isXdpDisabled());

    configured.devices->clear();
    auto disabled = runtime::resolveCdiDevices(defaults, configured, runOptions);
    ASSERT_TRUE(disabled) << disabled.error().message();
    ASSERT_TRUE(*disabled);
    EXPECT_TRUE((*disabled)->empty());

    runOptions.cdiDevices = { "vendor.com/device=cli" };
    auto explicitDevices = runtime::resolveCdiDevices(defaults, configured, runOptions);
    ASSERT_TRUE(explicitDevices) << explicitDevices.error().message();
    ASSERT_TRUE(*explicitDevices);
    ASSERT_EQ((*explicitDevices)->size(), 1);
    EXPECT_EQ((*explicitDevices)->front().name, "cli");
}

TEST(CdiConfigTest, UsesCdiSpecActiveWhenEachDeviceIsParsed)
{
    TempDir temp;
    const auto searchDir = temp.path() / "search";
    ASSERT_TRUE(std::filesystem::create_directory(searchDir));
    const auto legacy = searchDir / "legacy.json";
    const auto first = temp.path() / "a.json";
    const auto second = temp.path() / "b.json";
    const auto secondTarget = temp.path() / "spec-data";
    const auto spec = R"({
        "cdiVersion":"0.6.0","kind":"vendor.com/device",
        "devices":[
            {"name":"legacy","containerEdits":{"env":["TEST=legacy"]}},
            {"name":"gpu0","containerEdits":{"env":["TEST=0"]}},
            {"name":"gpu1","containerEdits":{"env":["TEST=1"]}},
            {"name":"gpu2","containerEdits":{"env":["TEST=2"]}}
        ]
    })";
    for (const auto &path : { legacy, first, secondTarget }) {
        std::ofstream(path) << spec;
    }
    std::filesystem::create_symlink(secondTarget.filename(), second);
    const auto relativeFirst = std::filesystem::relative(first);

    cli::RunOptions runOptions;
    CLI::App parser;
    runOptions.addCdiOptions(parser);
    std::vector<std::string> args{
        "--cdi-spec-dir", searchDir.string(),
        "--device",       "vendor.com/device=legacy",
        "--cdi-spec",     relativeFirst.string(),
        "--device",       "vendor.com/device=gpu0,vendor.com/device=gpu1",
        "--cdi-spec",     second.string(),
        "--device",       "vendor.com/device=gpu2"
    };
    std::reverse(args.begin(), args.end());
    ASSERT_NO_THROW(parser.parse(args));

    auto result = runtime::resolveCdiDevices({}, std::nullopt, runOptions);
    ASSERT_TRUE(result) << result.error().message();
    ASSERT_TRUE(*result);
    ASSERT_EQ((*result)->size(), 4);
    EXPECT_EQ((*result)->at(0).spec.path, legacy.string());
    EXPECT_EQ((*result)->at(1).spec.path, std::filesystem::absolute(relativeFirst).string());
    EXPECT_EQ((*result)->at(2).spec.path, (*result)->at(1).spec.path);
    EXPECT_EQ((*result)->at(3).spec.path, second.string());
}

TEST(CdiConfigTest, TracksDeviceSourcesInRuntimeConfig)
{
    TempDir temp;
    const auto first = temp.path() / "a.json";
    const auto second = temp.path() / "b.json";
    const auto missingDevice = temp.path() / "other.json";
    const auto spec = R"({
        "cdiVersion":"0.6.0","kind":"vendor.com/device",
        "devices":[{"name":"gpu","containerEdits":{"env":["TEST=1"]}}]
    })";
    std::ofstream(second) << spec;
    std::ofstream(first) << spec;
    std::ofstream(missingDevice) << R"({
        "cdiVersion":"0.6.0","kind":"vendor.com/device",
        "devices":[{"name":"other","containerEdits":{"env":["TEST=2"]}}]
    })";

    cli::RunOptions runOptions;
    runOptions.cdiSpecDir = { temp.path().string() };
    api::types::v1::RuntimeConfigure config;
    config.devices = std::vector<api::types::v1::Device>{ "vendor.com/device=gpu" };
    auto firstMatch = runtime::resolveCdiDevices({}, config, runOptions);
    ASSERT_TRUE(firstMatch) << firstMatch.error().message();
    ASSERT_TRUE(*firstMatch);
    ASSERT_EQ((*firstMatch)->size(), 1);
    EXPECT_EQ((*firstMatch)->front().spec.path, first.string());

    runtime::CdiDriverGeneration defaults;
    defaults.devices = {
        api::types::v1::CdiDeviceRequest{ "vendor.com/device=gpu", second.string() },
        api::types::v1::CdiDeviceRequest{ "vendor.com/device=gpu", first.string() }
    };
    auto autoSelected = runtime::resolveCdiDevices(defaults, std::nullopt, runOptions);
    ASSERT_TRUE(autoSelected) << autoSelected.error().message();
    ASSERT_TRUE(*autoSelected);
    ASSERT_EQ((*autoSelected)->size(), 1);
    EXPECT_EQ((*autoSelected)->front().spec.path, second.string());

    config.devices = std::vector<api::types::v1::Device>{
        api::types::v1::CdiDeviceRequest{ "vendor.com/device=gpu", second.string() }
    };
    auto selected = runtime::resolveCdiDevices({}, config, runOptions);
    ASSERT_TRUE(selected) << selected.error().message();
    ASSERT_TRUE(*selected);
    ASSERT_EQ((*selected)->size(), 1);
    EXPECT_EQ((*selected)->front().spec.path, second.string());

    config.devices->push_back(config.devices->front());
    auto repeated = runtime::resolveCdiDevices({}, config, runOptions);
    ASSERT_TRUE(repeated) << repeated.error().message();
    ASSERT_TRUE(*repeated);
    EXPECT_EQ((*repeated)->size(), 1);

    config.devices->emplace_back(
      api::types::v1::CdiDeviceRequest{ "vendor.com/device=gpu", first.string() });
    auto duplicate = runtime::resolveCdiDevices({}, config, runOptions);
    ASSERT_TRUE(duplicate) << duplicate.error().message();
    ASSERT_TRUE(*duplicate);
    ASSERT_EQ((*duplicate)->size(), 1);
    EXPECT_EQ((*duplicate)->at(0).spec.path, second.string());

    config.devices->emplace_back(
      api::types::v1::CdiDeviceRequest{ "vendor.com/device=gpu",
                                        (temp.path() / "missing.json").string() });
    auto ignored = runtime::resolveCdiDevices({}, config, runOptions);
    ASSERT_TRUE(ignored) << ignored.error().message();
    ASSERT_TRUE(*ignored);
    ASSERT_EQ((*ignored)->size(), 1);
    EXPECT_EQ((*ignored)->front().spec.path, second.string());

    config.devices = std::vector<api::types::v1::Device>{
        api::types::v1::CdiDeviceRequest{ "vendor.com/device=gpu", missingDevice.string() }
    };
    auto missing = runtime::resolveCdiDevices({}, config, runOptions);
    ASSERT_FALSE(missing);
    EXPECT_THAT(missing.error().message(), ::testing::HasSubstr(missingDevice.string()));
}

TEST(CdiConfigTest, BareReferencesUseDirectoryPriorityThenFilenameOrder)
{
    TempDir temp;
    const auto first = temp.path() / "first";
    const auto second = temp.path() / "second";
    ASSERT_TRUE(std::filesystem::create_directory(first));
    ASSERT_TRUE(std::filesystem::create_directory(second));
    auto spec = nlohmann::json::parse(R"({
        "cdiVersion":"0.6.0","kind":"vendor.com/device",
        "devices":[{"name":"gpu","containerEdits":{"env":["TEST=1"]}}]
    })");
    std::ofstream(first / "z.json") << spec.dump();
    std::ofstream(first / "a.json") << spec.dump();
    std::ofstream(second / "0.json") << spec.dump();
    spec["devices"][0]["name"] = "other";
    std::ofstream(first / "01-other.json") << spec.dump();
    std::ofstream(first / "00-invalid.json") << "invalid JSON";
    cli::RunOptions options;
    options.cdiDevices = { "vendor.com/device=gpu" };
    options.cdiSpecDir = { first.string(), second.string() };
    auto devices = runtime::resolveCdiDevices({}, std::nullopt, options);
    ASSERT_TRUE(devices) << devices.error().message();
    ASSERT_TRUE(*devices);
    ASSERT_EQ((**devices).size(), 1);
    EXPECT_EQ((**devices).front().spec.path, (first / "a.json").string());

    options.cdiSpecDir = { second.string(), first.string() };
    devices = runtime::resolveCdiDevices({}, std::nullopt, options);
    ASSERT_TRUE(devices) << devices.error().message();
    ASSERT_TRUE(*devices);
    ASSERT_EQ((**devices).size(), 1);
    EXPECT_EQ((**devices).front().spec.path, (second / "0.json").string());
}

TEST(CdiConfigTest, KeepsFirstBindingWhenNameRepeatsThroughAliases)
{
    TempDir temp;
    const auto spec = temp.path() / "gpu.json";
    const auto symbolic = temp.path() / "symbolic.json";
    const auto hard = temp.path() / "hard.json";
    std::ofstream(spec) << R"({
        "cdiVersion":"0.6.0","kind":"vendor.com/device",
        "devices":[{"name":"gpu","containerEdits":{"env":["TEST=1"]}}]
    })";
    std::filesystem::create_symlink(spec.filename(), symbolic);
    std::filesystem::create_hard_link(spec, hard);
    cli::RunOptions options;
    options.cdiSpecDir.clear();
    for (const auto &path : { spec, symbolic, hard }) {
        options.cdiDevices.emplace_back(
          api::types::v1::CdiDeviceRequest{ "vendor.com/device=gpu", path.string() });
    }
    auto devices = runtime::resolveCdiDevices({}, std::nullopt, options);
    ASSERT_TRUE(devices) << devices.error().message();
    ASSERT_TRUE(*devices);
    ASSERT_EQ((**devices).size(), 1);
    EXPECT_EQ((**devices).front().spec.path, spec.string());
}

TEST(CdiConfigTest, OrdinaryConfigOverridesGeneratedNameAndKeepsFirstConfiguredSource)
{
    TempDir temp;
    const auto first = temp.path() / "a.json";
    const auto second = temp.path() / "b.json";
    const auto alias = temp.path() / "z-link.json";
    const auto spec = R"({
        "cdiVersion":"0.6.0","kind":"vendor.com/device",
        "devices":[
            {"name":"gpu","containerEdits":{"env":["TEST=1"]}},
            {"name":"extra","containerEdits":{"env":["TEST=2"]}}
        ]
    })";
    std::ofstream(first) << spec;
    std::ofstream(second) << spec;
    std::filesystem::create_symlink(first.filename(), alias);
    runtime::CdiDriverGeneration defaults;
    defaults.devices = {
        api::types::v1::CdiDeviceRequest{ "vendor.com/device=gpu", first.string() },
        api::types::v1::CdiDeviceRequest{ "vendor.com/device=gpu", second.string() },
        api::types::v1::CdiDeviceRequest{ "vendor.com/device=extra", first.string() }
    };
    api::types::v1::RuntimeConfigure configured;
    configured.devices = std::vector<api::types::v1::Device>{
        api::types::v1::CdiDeviceRequest{ "vendor.com/device=gpu", alias.string() },
        api::types::v1::CdiDeviceRequest{ "vendor.com/device=gpu", second.string() }
    };
    cli::RunOptions options;
    options.cdiSpecDir = { temp.path().string() };
    auto devices = runtime::resolveCdiDevices(defaults, configured, options);
    ASSERT_TRUE(devices) << devices.error().message();
    ASSERT_TRUE(*devices);
    ASSERT_EQ((**devices).size(), 2);
    EXPECT_EQ((**devices)[0].name, "extra");
    EXPECT_EQ((**devices)[0].spec.path, first.string());
    EXPECT_EQ((**devices)[1].spec.path, alias.string());

    configured.devices = std::vector<api::types::v1::Device>{ "vendor.com/device=gpu" };
    devices = runtime::resolveCdiDevices(defaults, configured, options);
    ASSERT_TRUE(devices) << devices.error().message();
    ASSERT_TRUE(*devices);
    ASSERT_EQ((**devices).size(), 2);
    EXPECT_EQ((**devices)[0].name, "extra");
    EXPECT_EQ((**devices)[0].spec.path, first.string());
    EXPECT_EQ((**devices)[1].spec.path, first.string());
}

TEST(CdiConfigTest, AutoDetectsNvidiaCdiDevice)
{
    TempDir tempDir;
    const auto specPath = tempDir.path() / "nvidia.yaml";
    std::ofstream spec(specPath);
    spec << R"(cdiVersion: "0.6.0"
kind: "nvidia.com/gpu"
devices:
  - name: "all"
    containerEdits:
      env:
        - "NVIDIA_VISIBLE_DEVICES=all"
)";
    spec.close();

    cli::RunOptions runOptions;
    runOptions.cdiSpecDir = { tempDir.path().string() };

    auto result = runtime::resolveCdiDevices({}, std::nullopt, runOptions);
    ASSERT_TRUE(result);
    ASSERT_TRUE(result->has_value());
    ASSERT_EQ((*result)->size(), 1);
    EXPECT_EQ((*result)->at(0).kind, "nvidia.com/gpu");
    EXPECT_EQ((*result)->at(0).name, "all");
}

TEST(ResolveOptionsTest, ApplyCliRunOptionsSetsFields)
{
    ResolveOptions opts;

    cli::RunOptions runOptions;
    runOptions.base = "org.deepin.base/23.0.0";
    runOptions.runtime = "org.deepin.runtime/23.0.0";
    runOptions.extensions = { "org.deepin.extension1", "org.deepin.extension2" };
    runOptions.instance = "test-instance";

    auto result = opts.applyCliRunOptions(runOptions);
    ASSERT_TRUE(result);
    EXPECT_EQ(opts.baseRef.value(), "org.deepin.base/23.0.0");
    EXPECT_EQ(opts.runtimeRef.value(), "org.deepin.runtime/23.0.0");
    ASSERT_TRUE(opts.extensionRefs.has_value());
    EXPECT_EQ(opts.extensionRefs->size(), 2);
    EXPECT_EQ(opts.instance.value(), "test-instance");
}

TEST(ResolveOptionsTest, ApplyCliRunOptionsSkipsEmptyExtensions)
{
    ResolveOptions opts;

    cli::RunOptions runOptions;
    runOptions.base = "org.deepin.base/23.0.0";

    auto result = opts.applyCliRunOptions(runOptions);
    ASSERT_TRUE(result);
    EXPECT_EQ(opts.baseRef.value(), "org.deepin.base/23.0.0");
    EXPECT_FALSE(opts.extensionRefs.has_value());
}

TEST_F(RunContextTest, LayerGettersFailBeforeResolve)
{
    RunContext context(*this->repo);

    auto basePath = context.getBaseLayerPaths();
    EXPECT_FALSE(basePath.has_value());
    EXPECT_THAT(basePath.error().message(), testing::HasSubstr("doesn't resolved"));

    auto runtimePath = context.getRuntimeLayerPaths();
    EXPECT_FALSE(runtimePath.has_value());
    EXPECT_THAT(runtimePath.error().message(), testing::HasSubstr("no runtime layer"));

    auto targetLayer = context.getTargetLayer();
    EXPECT_FALSE(targetLayer.has_value());
    EXPECT_THAT(targetLayer.error().message(), testing::HasSubstr("no layer resolved"));

    auto targetItem = context.getTargetPrimaryItem();
    EXPECT_FALSE(targetItem.has_value());
    EXPECT_THAT(targetItem.error().message(), testing::HasSubstr("no layer resolved"));

    auto state = context.stateInfo();
    EXPECT_TRUE(state.containerID.empty());
    EXPECT_TRUE(state.base.empty());
    EXPECT_TRUE(state.app.empty());
    EXPECT_FALSE(state.runtime.has_value());
    ASSERT_TRUE(state.extensions.has_value());
    EXPECT_TRUE(state.extensions->empty());
}

TEST_F(RunContextTest, LayerGettersReportResolvedBase)
{
    LINGLONG_TRACE("LayerGettersReportResolvedBase");

    auto baseRef = package::Reference::parse("stable:org.deepin.base/23.0.0/x86_64");
    ASSERT_TRUE(baseRef.has_value());

    api::types::v1::RepositoryCacheLayersItem baseItem;
    baseItem.info.id = "org.deepin.base";
    baseItem.info.version = "23.0.0";
    baseItem.info.kind = "base";
    baseItem.info.channel = "stable";
    baseItem.info.arch = { std::string{ "x86_64" } };

    EXPECT_CALL(*repo, getDefaultView(*baseRef))
      .WillOnce(Return(repo->makeDefaultView(*baseRef, baseItem)));

    RunContext context(*this->repo);
    auto result = context.resolve(*baseRef, ResolveOptions{});
    ASSERT_TRUE(result.has_value()) << result.error().message();

    auto basePath = context.getBaseLayerPaths();
    ASSERT_TRUE(basePath.has_value());
    ASSERT_EQ(basePath->size(), 1);
    EXPECT_EQ(basePath->front(),
              tempDir->path() / "layers" / context.getBaseLayer()->getPrimaryItem().commit
                / "files");

    auto runtimePath = context.getRuntimeLayerPaths();
    EXPECT_FALSE(runtimePath.has_value());
    EXPECT_THAT(runtimePath.error().message(), testing::HasSubstr("no runtime layer"));

    auto targetLayer = context.getTargetLayer();
    ASSERT_TRUE(targetLayer.has_value());
    EXPECT_EQ((*targetLayer).get().getReference().toString(),
              "stable:org.deepin.base/23.0.0/x86_64");

    auto targetItem = context.getTargetPrimaryItem();
    ASSERT_TRUE(targetItem.has_value());
    EXPECT_EQ(targetItem->info.id, "org.deepin.base");

    auto state = context.stateInfo();
    EXPECT_EQ(state.containerID, context.getContainerId());
    EXPECT_EQ(state.base, "stable:org.deepin.base/23.0.0/x86_64");
    EXPECT_TRUE(state.app.empty());
    EXPECT_FALSE(state.runtime.has_value());
}

TEST_F(RunContextTest, FillContextCfgAppliesPermissionsEnvironmentAndDisplayHints)
{
    repo::LayerItem appItem{ .state = repo::LayerState::Ready };
    appItem.info.kind = "app";
    appItem.info.base = "org.deepin.base/23.0.0";
    appItem.info.runtime = "org.deepin.runtime/23.0.0";
    appItem.info.permissions = api::types::v1::ApplicationConfigurationPermissions{
        .binds =
          std::vector<api::types::v1::ApplicationConfigurationPermissionsBind>{
            api::types::v1::ApplicationConfigurationPermissionsBind{ .destination = "/data",
                                                                     .source = "/host/data" } },
        .innerBinds =
          std::vector<api::types::v1::ApplicationConfigurationPermissionsInnerBind>{
            api::types::v1::ApplicationConfigurationPermissionsInnerBind{
              .destination = "/etc/config",
              .source = "/usr/share/config" } },
    };

    ASSERT_NO_FATAL_FAILURE(repo->installViews(
      { repo->makeDefaultView(app, appItem), runtimeView(), view(mainBase, "base") }));

    RunContext context(*repo);
    auto resolved = context.resolve(app);
    ASSERT_TRUE(resolved.has_value()) << resolved.error().message();

    const auto xauth = tempDir->path() / "Xauthority";
    const auto wayland = tempDir->path() / "wayland-0";
    std::ofstream{ xauth } << "cookie";
    std::ofstream{ wayland } << "socket";
    utils::EnvironmentVariableGuard xauthEnv("XAUTHORITY", xauth.string());
    utils::EnvironmentVariableGuard waylandEnv("WAYLAND_DISPLAY", wayland.string());

    generator::ContainerCfgBuilder builder;
    builder.setAppId("org.example.runnable");
    builder.setBundlePath(tempDir->path() / "bundle");
    auto filled = context.fillContextCfg(builder, tempDir->path() / "bundle");
    EXPECT_TRUE(filled.has_value()) << filled.error().message();

    auto unresolved = runtime::RunContext(*repo).fillContextCfg(builder, tempDir->path());
    EXPECT_FALSE(unresolved.has_value());
}

TEST_F(RunContextTest, FillContextCfgNormalizesInnerBindSources)
{
    const auto bundlePath = tempDir->path() / "bundle";

    auto checkSource = [this, &bundlePath](const std::string &source,
                                           const std::filesystem::path &expectedRelative) {
        SCOPED_TRACE(source);

        auto outcome = fillContextWithInnerBinds(
          *repo,
          tempDir->path(),
          { InnerBind{ .destination = "/etc/config", .source = source } });
        ASSERT_TRUE(outcome.fillResult) << outcome.fillResult.error().message();
        ASSERT_TRUE(outcome.mounts.has_value());

        const auto *mount = findMount(*outcome.mounts, "/etc/config");
        ASSERT_NE(mount, nullptr);
        ASSERT_TRUE(mount->source.has_value());
        EXPECT_EQ(*mount->source, (bundlePath / "rootfs" / expectedRelative).string());
    };

    checkSource("/usr/share/config", "usr/share/config");
    checkSource("usr/share/config", "usr/share/config");
    checkSource("usr/../etc/config", "etc/config");
    checkSource("usr/share/not-exist", "usr/share/not-exist");
}

TEST_F(RunContextTest, FillContextCfgRejectsInnerBindEscapes)
{
    auto expectFailure = [this](const std::string &source, const std::string &message) {
        SCOPED_TRACE(source);

        auto outcome = fillContextWithInnerBinds(
          *repo,
          tempDir->path(),
          { InnerBind{ .destination = "/etc/config", .source = source } });
        ASSERT_FALSE(outcome.fillResult);
        EXPECT_THAT(outcome.fillResult.error().message(), ::testing::HasSubstr(message));
        EXPECT_FALSE(outcome.mounts.has_value());
    };

    expectFailure("../../etc/passwd", "escapes rootfs");
    expectFailure("/../etc/passwd", "escapes rootfs");
    expectFailure("", "must not be empty or the rootfs itself");
    expectFailure("/", "must not be empty or the rootfs itself");
}

TEST_F(RunContextTest, FillContextCfgRejectsInnerBindSymlinkEscape)
{
    const auto rootfs = tempDir->path() / "bundle" / "rootfs";
    const auto outside = tempDir->path() / "outside";
    std::filesystem::create_directories(rootfs);
    std::filesystem::create_directories(outside);
    std::filesystem::create_directory_symlink(outside, rootfs / "escape");

    auto outcome = fillContextWithInnerBinds(
      *repo,
      tempDir->path(),
      { InnerBind{ .destination = "/etc/config", .source = "escape/passwd" } });
    ASSERT_FALSE(outcome.fillResult);
    EXPECT_THAT(outcome.fillResult.error().message(), ::testing::HasSubstr("escapes rootfs"));
    EXPECT_FALSE(outcome.mounts.has_value());
}

TEST_F(RunContextTest, resolveRunnableRejectsMalformedRuntime)
{
    LINGLONG_TRACE("resolveRunnableRejectsMalformedRuntime");

    auto runnableRef = package::Reference::parse("stable:org.example.app/1.0.0/x86_64");
    ASSERT_TRUE(runnableRef.has_value()) << runnableRef.error().message();

    api::types::v1::RepositoryCacheLayersItem appItem;
    appItem.info.id = "org.example.app";
    appItem.info.version = "1.0.0";
    appItem.info.kind = "app";
    appItem.info.channel = "stable";
    appItem.info.arch = { std::string{ "x86_64" } };
    appItem.info.base = "org.deepin.base/23.0.0";
    appItem.info.runtime = "invalid/runtime/ref/extra";

    EXPECT_CALL(*repo, getDefaultView(*runnableRef))
      .WillOnce(Return(repo->makeDefaultView(*runnableRef, appItem)));

    RunContext context(*repo);
    auto result = context.resolve(*runnableRef);
    ASSERT_FALSE(result.has_value());
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("invalid fuzzy reference"));
}

TEST_F(RunContextTest, resolveRunnableReportsMissingRuntimeLayer)
{
    auto stableRuntime = mainRuntime;
    stableRuntime.channel = app.channel;
    ASSERT_NO_FATAL_FAILURE(
      repo->installViews({ appView(),
                           view(mainBase, "base"),
                           view(stableRuntime, "runtime", "org.deepin.base/23.0.0") }));
    RunContext context(*repo);
    auto result = context.resolve(app, ResolveOptions{ .resolveRuntimeEnvironment = false });
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(), testing::HasSubstr("org.deepin.runtime"));
    EXPECT_FALSE(context.getAppLayer());
}

TEST_F(RunContextTest, resolveRunnableFailsWhenRuntimeLayerItemMissing)
{
    ASSERT_NO_FATAL_FAILURE(
      repo->installViews({ appView(), runtimeView(), view(mainBase, "base") }));
    EXPECT_CALL(*repo, getDefaultView(mainRuntime)).WillOnce(Return(repo::LayerView{}));
    RunContext context(*repo);
    auto result = context.resolve(app, ResolveOptions{ .resolveRuntimeEnvironment = false });
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(), testing::HasSubstr("no primary module in view"));
}

TEST_F(RunContextTest, resolveRunnableRejectsMalformedBase)
{
    LINGLONG_TRACE("resolveRunnableRejectsMalformedBase");

    auto runnableRef = package::Reference::parse("stable:org.example.app/1.0.0/x86_64");
    ASSERT_TRUE(runnableRef.has_value()) << runnableRef.error().message();

    api::types::v1::RepositoryCacheLayersItem appItem;
    appItem.info.id = "org.example.app";
    appItem.info.version = "1.0.0";
    appItem.info.kind = "app";
    appItem.info.channel = "stable";
    appItem.info.arch = { std::string{ "x86_64" } };
    appItem.info.base = "invalid/base/ref/extra";

    EXPECT_CALL(*repo, getDefaultView(*runnableRef))
      .WillOnce(Return(repo->makeDefaultView(*runnableRef, appItem)));

    RunContext context(*repo);
    auto result = context.resolve(*runnableRef);
    ASSERT_FALSE(result.has_value());
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("invalid fuzzy reference"));
}

TEST_F(RunContextTest, resolveRunnableReportsMissingBaseLayer)
{
    auto stableBase = mainBase;
    stableBase.channel = app.channel;
    ASSERT_NO_FATAL_FAILURE(
      repo->installViews({ appView(), runtimeView(), view(stableBase, "base") }));
    RunContext context(*repo);
    auto result = context.resolve(app, ResolveOptions{ .resolveRuntimeEnvironment = false });
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(), testing::HasSubstr("main:org.deepin.base"));
    EXPECT_FALSE(context.getAppLayer());
}

TEST_F(RunContextTest, resolveRunnableFailsWhenBaseLayerItemMissing)
{
    ASSERT_NO_FATAL_FAILURE(
      repo->installViews({ appView(), runtimeView(), view(mainBase, "base") }));
    EXPECT_CALL(*repo, getDefaultView(mainBase)).WillOnce(Return(repo::LayerView{}));
    RunContext context(*repo);
    auto result = context.resolve(app, ResolveOptions{ .resolveRuntimeEnvironment = false });
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(), testing::HasSubstr("no primary module in view"));
}

TEST_F(RunContextTest, resolveRunnableRejectsMalformedManualExtension)
{
    LINGLONG_TRACE("resolveRunnableRejectsMalformedManualExtension");

    auto runnableRef = package::Reference::parse("stable:org.example.extbase/1.0.0/x86_64");
    ASSERT_TRUE(runnableRef.has_value()) << runnableRef.error().message();

    api::types::v1::RepositoryCacheLayersItem baseItem;
    baseItem.info.id = "org.example.extbase";
    baseItem.info.version = "1.0.0";
    baseItem.info.kind = "base";
    baseItem.info.channel = "stable";
    baseItem.info.arch = { std::string{ "x86_64" } };

    EXPECT_CALL(*repo, getDefaultView(*runnableRef))
      .WillOnce(Return(repo->makeDefaultView(*runnableRef, baseItem)));

    ResolveOptions opts;
    opts.extensionRefs = std::vector<std::string>{ "invalid/extension/ref/extra" };

    RunContext context(*repo);
    auto result = context.resolve(*runnableRef, opts);
    ASSERT_FALSE(result.has_value());
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("failed to parse extension ref"));
    EXPECT_FALSE(context.getBaseLayer());
    EXPECT_TRUE(context.getExtensionLayers().empty());
}

TEST_F(RunContextTest, resolveConfigRejectsVersionMismatch)
{
    api::types::v1::RunContextConfig config;
    config.version = "999";

    RunContext context(*repo);
    auto result = context.resolve(config);
    ASSERT_FALSE(result.has_value());
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("version mismatch"));
}

TEST_F(RunContextTest, resolveConfigRequiresBaseLayer)
{
    api::types::v1::RunContextConfig config;
    config.version = "1";
    config.overlayfs = "kernel";
    config.modules.emplace();
    config.base = "";

    RunContext context(*repo);
    auto result = context.resolve(config);
    ASSERT_FALSE(result.has_value());
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("base layer is required"));
}

TEST_F(RunContextTest, resolveConfigRejectsInvalidBaseReference)
{
    api::types::v1::RunContextConfig config;
    config.version = "1";
    config.overlayfs = "kernel";
    config.modules.emplace();
    config.base = "not/a/valid/reference/at/all";

    RunContext context(*repo);
    auto result = context.resolve(config);
    ASSERT_FALSE(result.has_value());
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("failed to create base layer"));
}

TEST_F(RunContextTest, resolveConfigRejectsUnknownExtensionTarget)
{
    auto baseRef = package::Reference::parse("stable:org.dde.base/23.0.0/x86_64");
    ASSERT_TRUE(baseRef.has_value()) << baseRef.error().message();

    api::types::v1::RepositoryCacheLayersItem baseItem;
    baseItem.info.id = "org.dde.base";
    baseItem.info.version = "23.0.0";
    baseItem.info.kind = "base";
    baseItem.info.channel = "stable";
    baseItem.info.arch = { std::string{ "x86_64" } };
    baseItem.state = repo::LayerState::Ready;
    baseItem.commit = std::string(64, 'a');
    baseItem.info.packageInfoV2Module = "binary";

    api::types::v1::RunContextConfig config;
    config.version = "1";
    config.overlayfs = "kernel";
    config.base = "stable:org.dde.base/23.0.0/x86_64";
    config.extensions = std::map<std::string, std::vector<std::string>>{
        { "stable:org.other.app/1.0.0/x86_64", { "stable:org.dde.extension/1.0.0/x86_64" } },
    };

    ASSERT_NO_FATAL_FAILURE(repo->recordLayers({ baseItem }));
    config.modules = std::map<std::string, std::map<std::string, std::string>>{
        { *config.base, { { "binary", baseItem.commit } } }
    };

    RunContext context(*repo);
    auto result = context.resolve(config);
    ASSERT_FALSE(result.has_value());
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("target layer not found"));
    EXPECT_FALSE(context.getBaseLayer());
    EXPECT_TRUE(context.getExtensionLayers().empty());
}

TEST_F(RunContextTest, resolveConfigRejectsNonExtensionLayer)
{
    auto baseRef = package::Reference::parse("stable:org.dde.base/23.0.0/x86_64");
    ASSERT_TRUE(baseRef.has_value()) << baseRef.error().message();
    auto extRef = package::Reference::parse("stable:org.dde.extension/1.0.0/x86_64");
    ASSERT_TRUE(extRef.has_value()) << extRef.error().message();

    api::types::v1::RepositoryCacheLayersItem baseItem;
    baseItem.info.id = "org.dde.base";
    baseItem.info.version = "23.0.0";
    baseItem.info.kind = "base";
    baseItem.info.channel = "stable";
    baseItem.info.arch = { std::string{ "x86_64" } };
    baseItem.state = repo::LayerState::Ready;
    baseItem.commit = std::string(64, 'a');
    baseItem.info.packageInfoV2Module = "binary";

    api::types::v1::RepositoryCacheLayersItem wrongItem = baseItem;
    wrongItem.info.id = "org.dde.extension";
    wrongItem.info.version = "1.0.0";
    wrongItem.info.kind = "app";
    wrongItem.commit = std::string(64, 'b');

    api::types::v1::RunContextConfig config;
    config.version = "1";
    config.overlayfs = "kernel";
    config.base = "stable:org.dde.base/23.0.0/x86_64";
    config.extensions = std::map<std::string, std::vector<std::string>>{
        { "stable:org.dde.base/23.0.0/x86_64", { "stable:org.dde.extension/1.0.0/x86_64" } },
    };

    ASSERT_NO_FATAL_FAILURE(repo->recordLayers({ baseItem, wrongItem }));
    config.modules = std::map<std::string, std::map<std::string, std::string>>{
        { *config.base, { { "binary", baseItem.commit } } }
    };
    (*config.modules)[extRef->toString()] = { { "binary", wrongItem.commit } };

    RunContext context(*repo);
    auto result = context.resolve(config);
    ASSERT_FALSE(result.has_value());
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("invalid extension kind"));
    EXPECT_FALSE(context.getBaseLayer());
    EXPECT_TRUE(context.getExtensionLayers().empty());
}

TEST_F(RunContextTest, resolveRejectsMalformedCdiDevice)
{
    cli::RunOptions runOptions;
    runOptions.cdiDevices = { "no-equals-sign" };

    runOptions.cdiSpecDir.clear();

    auto result = runtime::resolveCdiDevices({}, std::nullopt, runOptions);
    ASSERT_FALSE(result.has_value());
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("invalid device format"));
}

TEST_F(RunContextTest, resolveRejectsUnknownCdiDevice)
{
    cli::RunOptions runOptions;
    runOptions.cdiDevices = { "nvidia.com/gpu=missing" };

    runOptions.cdiSpecDir.clear();

    auto result = runtime::resolveCdiDevices({}, std::nullopt, runOptions);
    ASSERT_FALSE(result.has_value());
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("device not found"));
}

TEST_F(RunContextTest, resolveAcceptsExplicitEmptyCdiDeviceList)
{
    cli::RunOptions runOptions;
    runOptions.cdiDevices.clear();

    api::types::v1::RuntimeConfigure runtimeConfig;
    runtimeConfig.devices = std::vector<api::types::v1::Device>{};

    runOptions.cdiSpecDir.clear();

    auto result = runtime::resolveCdiDevices({}, runtimeConfig, runOptions);
    ASSERT_TRUE(result.has_value()) << result.error().message();
    ASSERT_TRUE(result->has_value());
    EXPECT_TRUE((*result)->empty());
}
} // namespace
