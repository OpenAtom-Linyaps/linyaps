/*
 * SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "../../common/tempdir.h"
#include "linglong/repo/ostree_repo.h"
#include "linglong/runtime/container.h"
#include "linglong/runtime/container_builder.h"
#include "linglong/runtime/run_context.h"
#include "linglong/utils/env.h"
#include "linglong/utils/error/error.h"
#include "ocppi/cli/crun/Crun.hpp"
#include "ocppi/runtime/RunOption.hpp"
#include "ocppi/runtime/config/types/Config.hpp"
#include "ocppi/runtime/config/types/Process.hpp"

#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <string_view>

namespace fs = std::filesystem;

namespace {

using linglong::generator::ContainerCfgBuilder;
using linglong::package::Reference;
using linglong::runtime::Container;
using linglong::runtime::ContainerContext;
using linglong::runtime::ContainerMode;
using linglong::runtime::RunContext;
using linglong::utils::EnvironmentVariableGuard;

class DummyRepo : public linglong::repo::OSTreeRepo
{
public:
    DummyRepo(const fs::path &path)
        : linglong::repo::OSTreeRepo(path)
        , fixtureCache(path / "states.json")
    {
    }

    void initialize()
    {
        ASSERT_TRUE(
          fixtureCache.initialize({ .defaultRepo = "local", .repos = {}, .version = 2 }, {}));
    }

    void addLayer(const linglong::repo::LayerItem &item)
    {
        ASSERT_TRUE(fixtureCache.addLayerItem(item));
        ASSERT_TRUE(fixtureCache.commit());
        ASSERT_TRUE(loadCache());
    }

private:
    linglong::repo::RepoCache fixtureCache;
};

class ContainerTestRunContext final : public RunContext
{
public:
    explicit ContainerTestRunContext(linglong::repo::OSTreeRepo &r)
        : RunContext(r)
    {
    }

protected:
    auto selectOverlayMode(linglong::utils::OverlayMode requestedMode) const
      -> linglong::utils::error::Result<linglong::utils::OverlayMode> override
    {
        return requestedMode;
    }
};

ocppi::runtime::config::types::Process makeProcess()
{
    ocppi::runtime::config::types::Process process;
    process.args = std::vector<std::string>{ "echo", "hello" };
    process.cwd = "/";
    return process;
}

ocppi::runtime::config::types::Config makeConfig()
{
    ocppi::runtime::config::types::Config cfg;
    cfg.ociVersion = "1.0.2";
    cfg.process = makeProcess();
    cfg.mounts = std::vector<ocppi::runtime::config::types::Mount>{};
    return cfg;
}

class ContainerTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        temp_dir = std::make_unique<TempDir>();
        env_guard =
          std::make_unique<EnvironmentVariableGuard>("XDG_RUNTIME_DIR", temp_dir->path().string());
        repo = std::make_unique<DummyRepo>(temp_dir->path());
        ASSERT_NO_FATAL_FAILURE(repo->initialize());
        context = std::make_unique<ContainerTestRunContext>(*repo);
    }

    fs::path addModule(const std::string &kind,
                       const std::string &module = "binary",
                       std::string id = {},
                       const std::string &channel = "stable")
    {
        if (id.empty()) {
            id = "org.test." + kind;
        }
        linglong::repo::LayerItem item{ .state = linglong::repo::LayerState::Ready };
        item.info.channel = channel;
        item.info.version = "1.0.0";
        item.info.arch = { "x86_64" };
        item.info.kind = kind;
        item.info.id = id;
        item.info.packageInfoV2Module = module;
        item.commit = channel + "-" + id + "-" + module;
        repo->addLayer(item);
        const auto files = temp_dir->path() / "layers" / item.commit / "files";
        fs::create_directories(files);
        return files;
    }

    std::unique_ptr<TempDir> temp_dir;
    std::unique_ptr<EnvironmentVariableGuard> env_guard;
    std::unique_ptr<DummyRepo> repo;
    std::unique_ptr<ContainerTestRunContext> context;
};

TEST_F(ContainerTest, CreateMakesBundleDirectoryAndRootfs)
{
    auto result =
      ContainerContext::create(*context,
                               ContainerContext::CreateOptions{ .bundleSuffix = "-test" });
    ASSERT_TRUE(result.has_value());

    const auto &ctx = *result;
    EXPECT_EQ(ctx->getContainerID(), "");
    EXPECT_EQ(ctx->getBundleDir(), temp_dir->path() / "linglong" / "-test");
    EXPECT_FALSE(ctx->getContainerCache().has_value());
    EXPECT_TRUE(fs::is_directory(ctx->getBundleDir() / "rootfs"));
}

TEST_F(ContainerTest, CreateWithAppCacheCreatesCacheDirectory)
{
    auto cache = temp_dir->path() / "app-cache";
    auto result =
      ContainerContext::create(*context, ContainerContext::CreateOptions{ .appCache = cache });
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ((*result)->getContainerCache(), cache);
    EXPECT_TRUE(fs::is_directory(cache));
}

TEST_F(ContainerTest, SingleBaseModuleStillRequiresRootfsCache)
{
    const auto path = addModule("base");
    const auto ref = Reference::parse("stable:org.test.base/1.0.0/x86_64");
    ASSERT_TRUE(ref);
    ASSERT_TRUE(context->resolve(*ref));
    for (auto mode : { ContainerMode::Init, ContainerMode::Run }) {
        auto ctx = ContainerContext::create(*context, { .bundleSuffix = "-single" });
        ASSERT_TRUE(ctx);
        ContainerCfgBuilder builder;
        builder.setAppId(ref->id).setBundlePath((*ctx)->getBundleDir());
        auto result = (*ctx)->setupLayerMounts(*context, { .mode = mode }, builder);
        ASSERT_FALSE(result);
        EXPECT_THAT(result.error().message(), ::testing::HasSubstr("app cache is empty"));
    }
    EXPECT_TRUE(fs::is_directory(path));
}

TEST_F(ContainerTest, BuildUsesExplicitBaseAndOnlyTheCurrentWritableOutput)
{
    addModule("base");
    addModule("base", "develop");
    const auto base = temp_dir->path() / "builder-base";
    fs::create_directory(base);
    linglong::api::types::v1::BuilderProject project;
    project.version = "1";
    project.package.id = "org.test.project";
    project.package.version = "1.0.0.0";
    project.base = "stable:org.test.base/1.0.0";
    const linglong::api::types::v1::BuilderProjectLock lock{
        .dependencies = { { *project.base,
                            { { "binary", "develop" }, "stable:org.test.base/1.0.0/x86_64" },
                            "base" } },
        .sources = {},
        .version = 1
    };

    struct Target
    {
        std::string kind;
        fs::path destination;
        bool overrideRuntime = false;
    };

    const std::vector<Target> targets{
        { "app", ContainerCfgBuilder::appMountPoint(project.package.id) },
        { "extension", ContainerCfgBuilder::extensionMountPoint(project.package.id) },
        { "runtime", "/runtime" },
        { "runtime", "/runtime", true },
    };
    for (const auto &[kind, destination, overrideRuntime] : targets) {
        SCOPED_TRACE(kind);
        project.package.kind = kind;
        const auto output = temp_dir->path() / kind;
        fs::create_directory(output);
        auto resolved = context->resolve(project, output, lock);
        ASSERT_TRUE(resolved) << resolved.error().message();
        if (kind == "extension") {
            // Project resolution currently has no extension dependencies. Supply both a
            // same-ID layer and an unrelated dependency to exercise mount selection.
            auto &extensions = const_cast<std::list<linglong::runtime::ResolvedLayer> &>(
              context->getExtensionLayers());
            for (const auto &id : { project.package.id, std::string("org.test.other") }) {
                addModule("extension", "binary", id);
                auto ref = Reference::parse("stable:" + id + "/1.0.0/x86_64");
                ASSERT_TRUE(ref);
                auto layer = linglong::runtime::ResolvedLayer::create(*ref, *repo);
                ASSERT_TRUE(layer);
                extensions.push_back(std::move(*layer));
            }
        }
        auto ctx = ContainerContext::create(*context, { .bundleSuffix = "-build" });
        ASSERT_TRUE(ctx);
        ContainerCfgBuilder builder;
        builder.setAppId(project.package.id).setBundlePath((*ctx)->getBundleDir());
        linglong::runtime::LayerMountOptions options{ .mode = ContainerMode::Build,
                                                      .basePath = base };
        if (overrideRuntime) {
            options.runtimePath = temp_dir->path() / "runtime-overlay";
            fs::create_directory(*options.runtimePath);
        }
        ASSERT_TRUE((*ctx)->setupLayerMounts(*context, options, builder));
        ASSERT_TRUE(builder.build());
        const auto &cfg = builder.getConfig();
        ASSERT_TRUE(cfg.root);
        EXPECT_EQ(cfg.root->path, base);
        ASSERT_TRUE(cfg.mounts);
        int outputs = 0;
        int dependencies = 0;
        for (const auto &mount : *cfg.mounts) {
            if (mount.destination == ContainerCfgBuilder::extensionMountPoint("org.test.other")) {
                ++dependencies;
                ASSERT_TRUE(mount.options);
                EXPECT_THAT(*mount.options, ::testing::Contains("ro"));
            }
            if (mount.destination == destination
                || (mount.source && fs::path(*mount.source).parent_path() == temp_dir->path())) {
                ++outputs;
                ASSERT_TRUE(mount.source);
                EXPECT_EQ(mount.source.value(), options.runtimePath.value_or(output));
                EXPECT_EQ(mount.destination, destination);
                ASSERT_TRUE(mount.options);
                EXPECT_THAT(*mount.options, ::testing::Not(::testing::Contains("ro")));
            }
        }
        EXPECT_EQ(outputs, 1);
        EXPECT_EQ(dependencies, kind == "extension" ? 1 : 0);
    }
}

TEST_F(ContainerTest, ModuleMountsLiveUntilContainerCleanup)
{
    addModule("base", "binary", {}, "main");
    const auto runtime = addModule("runtime", "binary", {}, "main");
    for (const auto &kind : { "app", "extension" }) {
        const auto *channel = std::string_view(kind) == "app" ? "stable" : "main";
        std::ofstream(addModule(kind, "binary", {}, channel) / "same") << kind;
        auto extra = addModule(kind, "develop", {}, channel);
        std::ofstream(extra / "same") << "extra";
        std::ofstream(extra / "other") << "secondary";
    }
    const auto ref = Reference::parse("stable:org.test.app/1.0.0/x86_64");
    ASSERT_TRUE(ref);
    linglong::runtime::ResolveOptions opts;
    opts.baseRef = "org.test.base";
    opts.runtimeRef = "org.test.runtime";
    opts.extensionRefs = { "org.test.extension" };
    auto resolved = context->resolve(*ref, opts);
    ASSERT_TRUE(resolved) << resolved.error().message();
    ASSERT_EQ(context->getExtensionLayers().size(), 1);
    EXPECT_EQ(context->getExtensionLayers().front().getReference().channel, "main");
    ASSERT_TRUE(context->getRuntimeLayer());
    EXPECT_EQ(context->getRuntimeLayer()->getReference().channel, "main");
    ASSERT_TRUE(context->getBaseLayer());
    EXPECT_EQ(context->getBaseLayer()->getReference().channel, "main");

    fs::path appPath;
    fs::path extensionPath;
    {
        const auto cache = temp_dir->path() / "cache";
        fs::create_directories(cache / "overlay/upperdir");
        auto ctx =
          ContainerContext::create(*context, { .bundleSuffix = "-modules", .appCache = cache });
        ASSERT_TRUE(ctx);
        ContainerCfgBuilder builder;
        builder.setAppId(ref->id).setBundlePath((*ctx)->getBundleDir());
        auto mounted = (*ctx)->setupLayerMounts(*context, { .mode = ContainerMode::Run }, builder);
        if (!mounted) {
            GTEST_SKIP() << mounted.error().message();
        }
        ASSERT_TRUE(builder.build());
        ASSERT_TRUE(builder.getConfig().root);
        EXPECT_EQ(builder.getConfig().root->path, (*ctx)->getBundleDir() / "rootfs");
        const auto &mounts = builder.getConfig().mounts;
        ASSERT_TRUE(mounts);
        std::map<fs::path, fs::path> sources;
        for (const auto &mount : *mounts) {
            if (mount.source) {
                sources[mount.destination] = *mount.source;
            }
        }
        EXPECT_EQ(sources["/runtime"], runtime);
        appPath = sources[ContainerCfgBuilder::appMountPoint(ref->id)];
        extensionPath = sources[ContainerCfgBuilder::extensionMountPoint("org.test.extension")];
        ASSERT_FALSE(appPath.empty());
        ASSERT_FALSE(extensionPath.empty());
        EXPECT_NE(appPath, extensionPath);
        std::string contents;
        std::ifstream(appPath / "same") >> contents;
        EXPECT_EQ(contents, "app");
        std::ifstream(extensionPath / "same") >> contents;
        EXPECT_EQ(contents, "extension");
        EXPECT_TRUE(fs::exists(appPath / "other"));
        EXPECT_TRUE(fs::exists(extensionPath / "other"));
    }
    EXPECT_FALSE(fs::exists(appPath / "same"));
    EXPECT_FALSE(fs::exists(extensionPath / "same"));
}

TEST_F(ContainerTest, RunRootfsUsesInitCacheAboveAllBaseModulesAndIsolatesWrites)
{
    const auto cache = temp_dir->path() / "cache";
    const auto main = addModule("base");
    const auto extra = addModule("base", "develop");
    auto ref = Reference::parse("stable:org.test.base/1.0.0/x86_64");
    ASSERT_TRUE(ref);
    ASSERT_TRUE(context->resolve(*ref));
    std::ofstream(main / "same") << "primary";
    std::ofstream(extra / "same") << "extra";
    std::ofstream(extra / "other") << "secondary";
    {
        auto init =
          ContainerContext::create(*context, { .bundleSuffix = "-init", .appCache = cache });
        ASSERT_TRUE(init);
        ContainerCfgBuilder builder;
        builder.setAppId(ref->id).setBundlePath((*init)->getBundleDir());
        auto mounted =
          (*init)->setupLayerMounts(*context, { .mode = ContainerMode::Init }, builder);
        if (!mounted) {
            GTEST_SKIP() << mounted.error().message();
        }
        const auto root = (*init)->getBundleDir() / "rootfs";
        ASSERT_TRUE(builder.build());
        ASSERT_TRUE(builder.getConfig().root);
        EXPECT_EQ(builder.getConfig().root->path, root);
        EXPECT_EQ(builder.getConfig().root->readonly, false);
        std::string contents;
        std::ifstream(root / "same") >> contents;
        EXPECT_EQ(contents, "primary");
        EXPECT_TRUE(fs::exists(root / "other"));
        ASSERT_TRUE(std::ofstream(root / "same") << "init");
    }
    const auto cached = cache / "overlay" / "upperdir" / "same";
    ASSERT_TRUE(fs::exists(cached));
    {
        auto run =
          ContainerContext::create(*context, { .bundleSuffix = "-run", .appCache = cache });
        ASSERT_TRUE(run);
        ContainerCfgBuilder builder;
        builder.setAppId(ref->id).setBundlePath((*run)->getBundleDir());
        auto mounted = (*run)->setupLayerMounts(*context, { .mode = ContainerMode::Run }, builder);
        ASSERT_TRUE(mounted) << mounted.error().message();
        const auto root = (*run)->getBundleDir() / "rootfs";
        ASSERT_TRUE(builder.build());
        ASSERT_TRUE(builder.getConfig().root);
        EXPECT_EQ(builder.getConfig().root->path, root);
        EXPECT_EQ(builder.getConfig().root->readonly, true);
        std::string contents;
        std::ifstream(root / "same") >> contents;
        EXPECT_EQ(contents, "init");
        EXPECT_TRUE(fs::exists(root / "other"));
        ASSERT_TRUE(std::ofstream(root / "same") << "run");
        EXPECT_TRUE(fs::exists((*run)->getBundleDir() / "overlay" / "upperdir" / "same"));
    }
    std::string contents;
    std::ifstream(cached) >> contents;
    EXPECT_EQ(contents, "init");
    std::ifstream(main / "same") >> contents;
    EXPECT_EQ(contents, "primary");
}

TEST_F(ContainerTest, GenLdConfWithOverlayWritesIntoRootfs)
{
    auto result =
      ContainerContext::create(*context, ContainerContext::CreateOptions{ .bundleSuffix = "-ld" });
    ASSERT_TRUE(result.has_value());

    auto gen = (*result)->genLdConf("custom ld config", true);
    ASSERT_TRUE(gen.has_value());

    auto confPath =
      (*result)->getBundleDir() / "rootfs" / "etc" / "ld.so.conf.d" / "zz_deepin-linglong-app.conf";
    EXPECT_TRUE(fs::exists(confPath));
}

TEST_F(ContainerTest, GenLdConfWithoutOverlayWritesIntoAppCache)
{
    auto cache = temp_dir->path() / "cache";
    auto result =
      ContainerContext::create(*context, ContainerContext::CreateOptions{ .appCache = cache });
    ASSERT_TRUE(result.has_value());

    auto gen = (*result)->genLdConf("cache ld config", false);
    ASSERT_TRUE(gen.has_value());
    EXPECT_TRUE(fs::exists(cache / "ld.so.conf"));
}

TEST_F(ContainerTest, GenLdConfWithoutOverlayFailsWhenCacheMissing)
{
    auto result =
      ContainerContext::create(*context, ContainerContext::CreateOptions{ .bundleSuffix = "-n" });
    ASSERT_TRUE(result.has_value());

    auto gen = (*result)->genLdConf("content", false);
    EXPECT_FALSE(gen.has_value());
    EXPECT_THAT(gen.error().message(), testing::HasSubstr("container cache is empty"));
}

TEST_F(ContainerTest, RunWritesEntrypointAndConfigAndInvokesRuntime)
{
    auto runtimePath = temp_dir->path() / "runtime";
    {
        std::ofstream runtime(runtimePath);
        runtime << "#!/bin/sh\n"
                   "exit 0\n";
    }
    fs::permissions(runtimePath, fs::perms::owner_all, fs::perm_options::replace);

    auto cli = ocppi::cli::crun::Crun::New(runtimePath);
    ASSERT_TRUE(cli.has_value());

    auto createResult =
      ContainerContext::create(*context, ContainerContext::CreateOptions{ .bundleSuffix = "-run" });
    ASSERT_TRUE(createResult.has_value());

    auto cfg = makeConfig();
    Container container(std::move(cfg), std::move(*createResult), **cli);

    ocppi::runtime::RunOption option;
    auto result = container.run(makeProcess(), option);

    ASSERT_TRUE(result.has_value());
    auto bundleDir = container.bundle();
    EXPECT_TRUE(fs::exists(bundleDir / "entrypoint.sh"));
    EXPECT_TRUE(fs::exists(bundleDir / "config.json"));
}

TEST_F(ContainerTest, RunReportsRuntimeFailure)
{
    auto runtimePath = temp_dir->path() / "runtime-fail";
    {
        std::ofstream runtime(runtimePath);
        runtime << "#!/bin/sh\n"
                   "exit 42\n";
    }
    fs::permissions(runtimePath, fs::perms::owner_all, fs::perm_options::replace);

    auto cli = ocppi::cli::crun::Crun::New(runtimePath);
    ASSERT_TRUE(cli.has_value());

    auto createResult =
      ContainerContext::create(*context,
                               ContainerContext::CreateOptions{ .bundleSuffix = "-fail" });
    ASSERT_TRUE(createResult.has_value());

    auto cfg = makeConfig();
    Container container(std::move(cfg), std::move(*createResult), **cli);

    ocppi::runtime::RunOption option;
    auto result = container.run(makeProcess(), option);

    EXPECT_FALSE(result.has_value());
}

TEST_F(ContainerTest, RunMergesProcessConfigOverridesIntoBundle)
{
    auto runtimePath = temp_dir->path() / "runtime-merge";
    {
        std::ofstream runtime(runtimePath);
        runtime << "#!/bin/sh\n"
                   "exit 0\n";
    }
    fs::permissions(runtimePath, fs::perms::owner_all, fs::perm_options::replace);

    auto cli = ocppi::cli::crun::Crun::New(runtimePath);
    ASSERT_TRUE(cli.has_value());

    auto createResult =
      ContainerContext::create(*context,
                               ContainerContext::CreateOptions{ .bundleSuffix = "-merge" });
    ASSERT_TRUE(createResult.has_value());

    auto cfg = makeConfig();
    cfg.process->env = std::vector<std::string>{ "PATH=/usr/bin", "LL_MERGE_KEEP=old" };
    Container container(std::move(cfg), std::move(*createResult), **cli);

    ocppi::runtime::config::types::Process override;
    override.args = std::vector<std::string>{ "echo", "merged" };
    override.cwd = "/tmp";
    override.env = std::vector<std::string>{ "LL_MERGE_KEEP=new", "LL_MERGE_ADDED=1", "NOEQUALS" };
    override.user = ocppi::runtime::config::types::User{ .gid = 5, .uid = 6 };
    override.noNewPrivileges = true;
    override.terminal = false;

    auto result = container.run(override, ocppi::runtime::RunOption{});
    ASSERT_TRUE(result.has_value()) << result.error().message();

    std::ifstream input(container.bundle() / "config.json");
    const std::string content{ std::istreambuf_iterator<char>(input),
                               std::istreambuf_iterator<char>() };
    EXPECT_THAT(content, testing::HasSubstr("LL_MERGE_KEEP=new"));
    EXPECT_THAT(content, testing::HasSubstr("LL_MERGE_ADDED=1"));
    EXPECT_THAT(content, testing::Not(testing::HasSubstr("LL_MERGE_KEEP=old")));
    EXPECT_THAT(content, testing::HasSubstr("\"uid\":6"));
    EXPECT_THAT(content, testing::HasSubstr("\"gid\":5"));
    EXPECT_THAT(content, testing::HasSubstr("\"cwd\":\"/tmp\""));
}
} // namespace
