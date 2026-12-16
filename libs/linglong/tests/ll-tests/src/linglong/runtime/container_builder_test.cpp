// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "../../common/tempdir.h"
#include "linglong/api/types/v1/Generators.hpp"
#include "linglong/cli/cli.h"
#include "linglong/common/dir.h"
#include "linglong/package/reference.h"
#include "linglong/repo/ostree_repo.h"
#include "linglong/runtime/container_builder.h"
#include "linglong/runtime/run_context.h"
#include "linglong/utils/env.h"
#include "ocppi/cli/crun/Crun.hpp"
#include "ocppi/runtime/RunOption.hpp"
#include "ocppi/runtime/config/types/Process.hpp"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>

#include <sys/stat.h>

using namespace linglong;

TEST(RunContainerOptionsTest, ApplyRuntimeConfigEnablesDevicePassthru)
{
    runtime::RunContainerOptions options;

    api::types::v1::RuntimeConfigure runtimeConfig;
    runtimeConfig.deviceMode =
      std::vector<api::types::v1::DeviceOption>{ api::types::v1::DeviceOption::Passthru };

    auto result = options.applyRuntimeConfig(runtimeConfig);
    ASSERT_TRUE(result);
    EXPECT_TRUE(options.isDevicePassthruEnabled());
}

TEST(RunContainerOptionsTest, ApplyRuntimeConfigDisablesXdp)
{
    runtime::RunContainerOptions options;

    api::types::v1::RuntimeConfigure runtimeConfig;
    runtimeConfig.disableXdp = true;

    auto result = options.applyRuntimeConfig(runtimeConfig);
    ASSERT_TRUE(result);
    EXPECT_TRUE(options.isXdpDisabled());
}

TEST(RunContainerOptionsTest, ApplyCliRunOptionsEnablesDevicePassthru)
{
    runtime::RunContainerOptions options;
    cli::RunOptions runOptions;
    runOptions.deviceOptions = { api::types::v1::DeviceOption::Passthru };

    auto result = options.applyCliRunOptions(runOptions);
    ASSERT_TRUE(result);
    EXPECT_TRUE(options.isDevicePassthruEnabled());
}

TEST(RunContainerOptionsTest, ApplyCliRunOptionsPreservesRuntimeConfigXdpSettingByDefault)
{
    runtime::RunContainerOptions options;

    api::types::v1::RuntimeConfigure runtimeConfig;
    runtimeConfig.disableXdp = true;

    auto runtimeResult = options.applyRuntimeConfig(runtimeConfig);
    ASSERT_TRUE(runtimeResult);
    ASSERT_TRUE(options.isXdpDisabled());

    cli::RunOptions runOptions;
    auto cliResult = options.applyCliRunOptions(runOptions);
    ASSERT_TRUE(cliResult);
    EXPECT_TRUE(options.isXdpDisabled());
}

TEST(RunContainerOptionsTest, ApplyCliRunOptionsOverridesRuntimeConfigXdpSettingWhenSpecified)
{
    runtime::RunContainerOptions options;

    api::types::v1::RuntimeConfigure runtimeConfig;
    runtimeConfig.disableXdp = false;

    auto runtimeResult = options.applyRuntimeConfig(runtimeConfig);
    ASSERT_TRUE(runtimeResult);
    ASSERT_FALSE(options.isXdpDisabled());

    cli::RunOptions runOptions;
    runOptions.disableXdp = true;

    auto cliResult = options.applyCliRunOptions(runOptions);
    ASSERT_TRUE(cliResult);
    EXPECT_TRUE(options.isXdpDisabled());
}

TEST(RunContainerOptionsTest, ApplyRuntimeConfigEnablesPipewireSocketMount)
{
    runtime::RunContainerOptions options;

    api::types::v1::RuntimeConfigure runtimeConfig;
    runtimeConfig.enablePipewire = true;

    auto result = options.applyRuntimeConfig(runtimeConfig);
    ASSERT_TRUE(result);
    EXPECT_TRUE(options.isPipewireSocketMountEnabled());
}

TEST(RunContainerOptionsTest, ApplyCliRunOptionsPreservesRuntimeConfigPipewireSettingByDefault)
{
    runtime::RunContainerOptions options;

    api::types::v1::RuntimeConfigure runtimeConfig;
    runtimeConfig.enablePipewire = true;

    auto runtimeResult = options.applyRuntimeConfig(runtimeConfig);
    ASSERT_TRUE(runtimeResult);
    ASSERT_TRUE(options.isPipewireSocketMountEnabled());

    cli::RunOptions runOptions;
    auto cliResult = options.applyCliRunOptions(runOptions);
    ASSERT_TRUE(cliResult);
    EXPECT_TRUE(options.isPipewireSocketMountEnabled());
}

TEST(RunContainerOptionsTest, ApplyCliRunOptionsOverridesRuntimeConfigPipewireSettingWhenSpecified)
{
    runtime::RunContainerOptions options;

    api::types::v1::RuntimeConfigure runtimeConfig;
    runtimeConfig.enablePipewire = false;

    auto runtimeResult = options.applyRuntimeConfig(runtimeConfig);
    ASSERT_TRUE(runtimeResult);
    ASSERT_FALSE(options.isPipewireSocketMountEnabled());

    cli::RunOptions runOptions;
    runOptions.enablePipewireSocketMount = true;

    auto cliResult = options.applyCliRunOptions(runOptions);
    ASSERT_TRUE(cliResult);
    EXPECT_TRUE(options.isPipewireSocketMountEnabled());
}

TEST(RunContainerOptionsTest, ApplyRuntimeConfigEnablesAtSpiSocketMount)
{
    runtime::RunContainerOptions options;

    api::types::v1::RuntimeConfigure runtimeConfig;
    runtimeConfig.enableAtspi = true;

    auto result = options.applyRuntimeConfig(runtimeConfig);
    ASSERT_TRUE(result);
    EXPECT_TRUE(options.isAtSpiSocketMountEnabled());
}

TEST(RunContainerOptionsTest, ApplyCliRunOptionsPreservesRuntimeConfigAtSpiSettingByDefault)
{
    runtime::RunContainerOptions options;

    api::types::v1::RuntimeConfigure runtimeConfig;
    runtimeConfig.enableAtspi = true;

    auto runtimeResult = options.applyRuntimeConfig(runtimeConfig);
    ASSERT_TRUE(runtimeResult);
    ASSERT_TRUE(options.isAtSpiSocketMountEnabled());

    cli::RunOptions runOptions;
    auto cliResult = options.applyCliRunOptions(runOptions);
    ASSERT_TRUE(cliResult);
    EXPECT_TRUE(options.isAtSpiSocketMountEnabled());
}

TEST(RunContainerOptionsTest, ApplyCliRunOptionsOverridesRuntimeConfigAtSpiSettingWhenSpecified)
{
    runtime::RunContainerOptions options;

    api::types::v1::RuntimeConfigure runtimeConfig;
    runtimeConfig.enableAtspi = false;

    auto runtimeResult = options.applyRuntimeConfig(runtimeConfig);
    ASSERT_TRUE(runtimeResult);
    ASSERT_FALSE(options.isAtSpiSocketMountEnabled());

    cli::RunOptions runOptions;
    runOptions.enableAtSpiSocketMount = true;

    auto cliResult = options.applyCliRunOptions(runOptions);
    ASSERT_TRUE(cliResult);
    EXPECT_TRUE(options.isAtSpiSocketMountEnabled());
}

TEST(RunContainerOptionsTest, ApplyCliRunOptionsRejectsMalformedEnv)
{
    runtime::RunContainerOptions options;
    cli::RunOptions runOptions;
    runOptions.envs = { "NOEQUALS" };
    auto result = options.applyCliRunOptions(runOptions);
    EXPECT_FALSE(result.has_value());
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("invalid environment variable"));
}

TEST(RunContainerOptionsTest, ApplyCliRunOptionsParsesEnvAndCaps)
{
    runtime::RunContainerOptions options;
    cli::RunOptions runOptions;
    runOptions.envs = { "FOO=bar", "EMPTY=" };
    runOptions.capsAdd = { "CAP_SYS_ADMIN" };
    runOptions.privileged = true;
    runOptions.deviceOptions = { api::types::v1::DeviceOption::Passthru };

    auto result = options.applyCliRunOptions(runOptions);
    ASSERT_TRUE(result.has_value()) << result.error().message();
    EXPECT_EQ(options.getEnv().at("FOO"), "bar");
    EXPECT_EQ(options.getEnv().at("EMPTY"), "");
    EXPECT_THAT(options.getCapabilities(), ::testing::Contains("CAP_SYS_ADMIN"));
    EXPECT_TRUE(options.isPrivileged());
    EXPECT_TRUE(options.isDevicePassthruEnabled());
}

TEST(RunContainerOptionsTest, RootUidAutomaticallyUsesPrivilegedMode)
{
    runtime::RunContainerOptions options;

    EXPECT_TRUE(options.shouldUsePrivilegedMode(0));
}

TEST(RunContainerOptionsTest, NonRootUidDoesNotAutomaticallyUsePrivilegedMode)
{
    runtime::RunContainerOptions options;

    EXPECT_FALSE(options.shouldUsePrivilegedMode(1000));
}

TEST(RunContainerOptionsTest, ExplicitPrivilegedModeIsPreservedForNonRootUid)
{
    runtime::RunContainerOptions options;
    options.privileged = true;

    EXPECT_TRUE(options.shouldUsePrivilegedMode(1000));
}

TEST(RunContainerOptionsTest, EnableSecurityContext)
{
    runtime::RunContainerOptions options;
    options.enableSecurityContext({ runtime::SecurityContextType::WAYLAND });
    options.enableSecurityContext({ runtime::SecurityContextType::WAYLAND });
    EXPECT_EQ(options.getSecurityContexts().size(), 1);
    EXPECT_EQ(options.getSecurityContexts().front(), runtime::SecurityContextType::WAYLAND);
}

TEST(RunContainerOptionsTest, DefaultStateIsDisabled)
{
    runtime::RunContainerOptions options;
    EXPECT_FALSE(options.isXdpDisabled());
    EXPECT_FALSE(options.isPipewireSocketMountEnabled());
    EXPECT_FALSE(options.isAtSpiSocketMountEnabled());
    EXPECT_FALSE(options.isPrivileged());
    EXPECT_FALSE(options.isDevicePassthruEnabled());
    EXPECT_TRUE(options.getEnv().empty());
    EXPECT_TRUE(options.getCapabilities().empty());
    EXPECT_TRUE(options.getSecurityContexts().empty());
}

TEST(ContainerBuilderUtil, GenContainerIDIsDeterministic)
{
    api::types::v1::RunContextConfig cfg;
    cfg.version = "1";
    cfg.base = "stable:org.deepin.base/23/x86_64";

    EXPECT_EQ(runtime::genContainerID(cfg), runtime::genContainerID(cfg));

    api::types::v1::RunContextConfig different = cfg;
    different.base = "stable:org.deepin.base/24/x86_64";
    EXPECT_NE(runtime::genContainerID(cfg), runtime::genContainerID(different));
}

TEST(ContainerBuilderUtil, GenContainerIDIncludesDBusPolicy)
{
    api::types::v1::RunContextConfig cfg;
    cfg.version = "1";
    cfg.base = "stable:org.deepin.base/23/x86_64";

    const auto original = runtime::genContainerID(cfg);

    cfg.dbus = api::types::v1::DBusProxyConfig{};
    cfg.dbus->session = api::types::v1::DBusProxyPolicy{};
    cfg.dbus->session->enabled = true;
    cfg.dbus->session->talk = std::vector<std::string>{ "org.example.Talk" };
    const auto proxied = runtime::genContainerID(cfg);
    EXPECT_NE(proxied, original);

    cfg.dbus->session->talk = std::vector<std::string>{ "org.example.OtherTalk" };
    EXPECT_NE(runtime::genContainerID(cfg), proxied);

    cfg.dbus->session->talk = std::vector<std::string>{ "org.example.Talk" };
    EXPECT_EQ(runtime::genContainerID(cfg), proxied);
}

TEST(ContainerBuilderUtil, GenContainerIDIgnoresChecksummedCdiSpecPaths)
{
    api::types::v1::RunContextConfig cfg;
    cfg.version = "1";
    cfg.cdiDevices = std::vector<api::types::v1::CdiDeviceEntry>{
        { "example.com/gpu", "render", { "checksum", "/run/cdi/generation-old/spec/gpu" } }
    };

    auto refreshed = cfg;
    refreshed.cdiDevices->front().spec.path = "/run/cdi/generation-new/spec/gpu";
    const auto original = nlohmann::json(cfg);
    const auto updated = nlohmann::json(refreshed);

    EXPECT_EQ(runtime::genContainerID(cfg), runtime::genContainerID(refreshed));
    EXPECT_EQ(nlohmann::json(cfg), original);
    EXPECT_EQ(nlohmann::json(refreshed), updated);
}

TEST(ContainerBuilderUtil, GenContainerIDTracksCdiContentAndDeviceSelection)
{
    api::types::v1::RunContextConfig cfg;
    cfg.version = "1";
    cfg.cdiDevices = std::vector<api::types::v1::CdiDeviceEntry>{
        { "example.com/gpu", "render", { "checksum", "/run/cdi/generation-old/spec/gpu" } }
    };
    const auto originalID = runtime::genContainerID(cfg);

    auto changed = cfg;
    changed.cdiDevices->front().spec.checksum = "new-checksum";
    EXPECT_NE(runtime::genContainerID(changed), originalID);

    changed = cfg;
    changed.cdiDevices->front().kind = "other.example/gpu";
    EXPECT_NE(runtime::genContainerID(changed), originalID);

    changed = cfg;
    changed.cdiDevices->front().name = "display";
    EXPECT_NE(runtime::genContainerID(changed), originalID);
}

TEST(ContainerBuilderUtil, GenContainerIDKeepsPathsForCdiSpecsWithoutChecksums)
{
    api::types::v1::RunContextConfig cfg;
    cfg.version = "1";
    cfg.cdiDevices = std::vector<api::types::v1::CdiDeviceEntry>{
        { "example.com/gpu", "render", { "checksum", "/run/cdi/generation-old/spec/gpu" } },
        { "other.example/gpu", "display", { "", "/etc/cdi/display.json" } }
    };
    const auto originalID = runtime::genContainerID(cfg);

    auto changed = cfg;
    changed.cdiDevices->front().spec.path = "/run/cdi/generation-new/spec/gpu";
    EXPECT_EQ(runtime::genContainerID(changed), originalID);

    changed.cdiDevices->back().spec.path = "/etc/cdi/other-display.json";
    EXPECT_NE(runtime::genContainerID(changed), originalID);
}

TEST(ContainerBuilderUtil, RootfsBoundaryResolvesEscapingSymlinks)
{
    TempDir tempDir("linglong-rootfs-boundary-");
    const auto rootfs = tempDir.path() / "rootfs";
    const auto outside = tempDir.path() / "outside";
    std::filesystem::create_directories(rootfs);
    std::filesystem::create_directories(outside);
    std::filesystem::create_directory_symlink(outside, rootfs / "etc");

    EXPECT_FALSE(runtime::detail::resolveRootfsPath("/etc/resolv.conf", rootfs));
    EXPECT_FALSE(runtime::detail::resolveRootfsPath("/../outside/file", rootfs));
    EXPECT_FALSE(runtime::detail::resolveRootfsPath("/", rootfs));
}

TEST(ContainerBuilderUtil, RootfsBoundaryAllowsInternalSymlinks)
{
    TempDir tempDir("linglong-rootfs-internal-link-");
    const auto rootfs = tempDir.path() / "rootfs";
    std::filesystem::create_directories(rootfs / "usr/etc");
    std::filesystem::create_directory_symlink("usr/etc", rootfs / "etc");

    const auto resolved = runtime::detail::resolveRootfsPath("/etc/localtime", rootfs);
    ASSERT_TRUE(resolved);
    EXPECT_EQ(*resolved, rootfs / "usr/etc/localtime");
}

TEST(ContainerBuilderUtil, RootfsBoundaryAllowsFinalSymlinksToBeReplaced)
{
    TempDir tempDir("linglong-rootfs-leaf-link-");
    const auto rootfs = tempDir.path() / "rootfs";
    const auto outside = tempDir.path() / "outside";
    std::filesystem::create_directories(rootfs);
    std::filesystem::create_directories(outside);
    std::filesystem::create_symlink(outside, rootfs / "localtime");

    const auto resolved = runtime::detail::resolveRootfsPath("/localtime/", rootfs);
    ASSERT_TRUE(resolved);
    EXPECT_EQ(*resolved, rootfs / "localtime");
}

TEST(SecurityContextTest, FromAndToType)
{
    EXPECT_EQ(runtime::fromType(runtime::SecurityContextType::WAYLAND), "wayland");
    EXPECT_EQ(runtime::fromType(runtime::SecurityContextType::UNKNOWN), "unknown");
    EXPECT_EQ(runtime::fromType(static_cast<runtime::SecurityContextType>(99)), "unknown");

    EXPECT_EQ(runtime::toType("wayland"), runtime::SecurityContextType::WAYLAND);
    EXPECT_EQ(runtime::toType("bogus"), runtime::SecurityContextType::UNKNOWN);
}

TEST(SecurityContextTest, GetManagerReturnsNullForUnknownType)
{
    auto mgr = runtime::getSecurityContextManager(runtime::SecurityContextType::UNKNOWN);
    EXPECT_EQ(mgr, nullptr);
}

TEST(ContainerBuilderUtil, MakeBundleDirCreatesBundleDirectory)
{
    TempDir tempDir;
    ASSERT_TRUE(std::filesystem::is_directory(tempDir.path()));

    linglong::utils::EnvironmentVariableGuard env("XDG_RUNTIME_DIR", tempDir.path().string());

    auto bundle = linglong::runtime::makeBundleDir("test-container");
    ASSERT_TRUE(bundle.has_value()) << bundle.error().message();

    EXPECT_EQ(*bundle, tempDir.path() / "linglong" / "test-container");
    EXPECT_TRUE(std::filesystem::is_directory(*bundle));
}

TEST(ContainerBuilderUtil, MakeBundleDirAppendsSuffix)
{
    TempDir tempDir;
    ASSERT_TRUE(std::filesystem::is_directory(tempDir.path()));

    linglong::utils::EnvironmentVariableGuard env("XDG_RUNTIME_DIR", tempDir.path().string());

    auto bundle = linglong::runtime::makeBundleDir("test-container", "-build");
    ASSERT_TRUE(bundle.has_value()) << bundle.error().message();

    EXPECT_EQ(*bundle, tempDir.path() / "linglong" / "test-container-build");
}

TEST(ContainerBuilderUtil, MakeBundleDirRemovesExistingContent)
{
    TempDir tempDir;
    ASSERT_TRUE(std::filesystem::is_directory(tempDir.path()));

    linglong::utils::EnvironmentVariableGuard env("XDG_RUNTIME_DIR", tempDir.path().string());

    auto first = linglong::runtime::makeBundleDir("test-container");
    ASSERT_TRUE(first.has_value()) << first.error().message();
    std::ofstream{ *first / "stale.txt" } << "stale content";
    ASSERT_TRUE(std::filesystem::exists(*first / "stale.txt"));

    auto bundle = linglong::runtime::makeBundleDir("test-container");
    ASSERT_TRUE(bundle.has_value()) << bundle.error().message();

    EXPECT_TRUE(std::filesystem::is_directory(*bundle));
    EXPECT_FALSE(std::filesystem::exists(*bundle / "stale.txt"));
}

TEST(SecurityContextTest, DefaultSecurityContextsAreRecognizedAndRoundTrip)
{
    auto &ctxs = runtime::getDefaultSecurityContexts();

    for (const auto ctx : ctxs) {
        EXPECT_NE(ctx, runtime::SecurityContextType::UNKNOWN) << "default context is unknown";
        EXPECT_EQ(runtime::toType(runtime::fromType(ctx)), ctx) << "context does not round trip";
    }
}

namespace {

class ScopedUnsetEnv
{
public:
    explicit ScopedUnsetEnv(const char *name)
        : name_(name)
    {
        const auto *value = ::getenv(name);
        if (value != nullptr) {
            value_ = value;
            existed_ = true;
        }
        ::unsetenv(name);
    }

    ~ScopedUnsetEnv()
    {
        if (existed_) {
            ::setenv(name_.c_str(), value_.c_str(), 1);
        }
    }

    ScopedUnsetEnv(const ScopedUnsetEnv &) = delete;
    ScopedUnsetEnv &operator=(const ScopedUnsetEnv &) = delete;

private:
    std::string name_;
    std::string value_;
    bool existed_{ false };
};

std::string currentPath()
{
    const auto *value = std::getenv("PATH");
    return value != nullptr ? std::string{ value } : std::string{ "/usr/bin:/bin" };
}

void writeFakeDBusProxy(const std::filesystem::path &binDir, bool ready)
{
    std::filesystem::create_directories(binDir);
    const auto script = binDir / "xdg-dbus-proxy";
    std::ofstream out(script);
    out << "#!/bin/sh\n";
    if (ready) {
        out << R"(
fd=""
for arg in "$@"; do
  case "$arg" in
    --fd=*) fd="${arg#--fd=}" ;;
  esac
done
if [ -n "$2" ]; then
  : > "$2"
fi
if [ -n "$fd" ]; then
  printf x >&"$fd"
fi
exec sleep 30
)";
    } else {
        out << "exit 1\n";
    }
    out.close();
    ASSERT_TRUE(out);
    ASSERT_EQ(::chmod(script.c_str(), 0755), 0);
}

nlohmann::json readContainerConfig(const std::filesystem::path &bundleDir)
{
    std::ifstream input(bundleDir / "config.json");
    EXPECT_TRUE(input.is_open());
    return input.is_open() ? nlohmann::json::parse(input) : nlohmann::json::object();
}

bool hasMount(const nlohmann::json &config,
              const std::string &destination,
              std::filesystem::path *source = nullptr)
{
    for (const auto &mount : config.at("mounts")) {
        if (mount.at("destination").get<std::string>() != destination) {
            continue;
        }
        if (source != nullptr) {
            *source = mount.at("source").get<std::string>();
        }
        return true;
    }
    return false;
}

std::optional<std::string> containerEnvironment(const nlohmann::json &config,
                                                const std::string &key)
{
    auto process = config.find("process");
    if (process == config.end()) {
        return std::nullopt;
    }
    auto environment = process->find("env");
    if (environment == process->end()) {
        return std::nullopt;
    }
    const auto prefix = key + "=";
    for (const auto &entry : *environment) {
        const auto value = entry.get<std::string>();
        if (value.rfind(prefix, 0) == 0) {
            return value.substr(prefix.size());
        }
    }
    return std::nullopt;
}

class FakeResolveRepo : public repo::OSTreeRepo
{
public:
    explicit FakeResolveRepo(const std::filesystem::path &path)
        : repo::OSTreeRepo(
            path, api::types::v1::RepoConfigV2{ .defaultRepo = "", .repos = {}, .version = 2 })
    {
    }

    MOCK_METHOD(utils::error::Result<api::types::v1::RepositoryCacheLayersItem>,
                getLayerItem,
                (const package::Reference &, std::string),
                (override, const, noexcept));
    MOCK_METHOD(utils::error::Result<package::LayerDir>,
                getMergedModuleDir,
                (const package::Reference &, bool),
                (override, const, noexcept));
};

class ContainerBuilderCreateTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        tempDir = std::make_unique<TempDir>();
        xdgRuntimeEnv_ =
          std::make_unique<linglong::utils::EnvironmentVariableGuard>("XDG_RUNTIME_DIR",
                                                                      tempDir->path().string());
        homeEnv_ =
          std::make_unique<linglong::utils::EnvironmentVariableGuard>("HOME",
                                                                      tempDir->path().string());
        repo = std::make_unique<FakeResolveRepo>(tempDir->path() / "repo");
        cli = ocppi::cli::crun::Crun::New("/bin/false").value();
        builder = std::make_unique<runtime::ContainerBuilder>(*cli);

        std::filesystem::create_directories(tempDir->path() / ".ssh");
        std::filesystem::create_directories(tempDir->path() / ".gnupg");
    }

    void TearDown() override
    {
        builder.reset();
        cli.reset();
        repo.reset();
        homeEnv_.reset();
        xdgRuntimeEnv_.reset();
        tempDir.reset();
    }

    package::Reference addBaseLayer(const std::string &version)
    {
        auto ref = package::Reference::parse("stable:org.deepin.base/" + version + "/x86_64");
        EXPECT_TRUE(ref.has_value()) << ref.error().message();

        api::types::v1::RepositoryCacheLayersItem item;
        item.info.id = "org.deepin.base";
        item.info.version = version;
        item.info.kind = "base";
        item.info.channel = "stable";
        item.info.arch = { "x86_64" };
        item.info.packageInfoV2Module = "binary";
        item.commit = "base-commit";

        auto layerDir = tempDir->path() / ("base-" + version);
        std::filesystem::create_directories(layerDir / "files");

        EXPECT_CALL(*repo, getLayerItem(*ref, testing::_)).WillRepeatedly(testing::Invoke([item]() {
            return utils::error::Result<api::types::v1::RepositoryCacheLayersItem>{ item };
        }));
        EXPECT_CALL(*repo, getMergedModuleDir(*ref, true))
          .WillRepeatedly(testing::Invoke([layerDir]() {
              return utils::error::Result<package::LayerDir>{ package::LayerDir{ layerDir } };
          }));
        return *ref;
    }

    void resolveBase(runtime::RunContext &context, const package::Reference &ref)
    {
        api::types::v1::RunContextConfig config;
        config.version = "1";
        config.base = ref.toString();
        auto resolved = context.resolve(config);
        ASSERT_TRUE(resolved) << resolved.error().message();
    }

    runtime::RunContainerOptions makeRunOptions()
    {
        runtime::RunContainerOptions options;
        options.disableXdp = true;
        options.common.containerCachePath = tempDir->path() / "cache";
        std::filesystem::create_directories(*options.common.containerCachePath);
        return options;
    }

    void materializeRunConfig(runtime::Container &container)
    {
        ocppi::runtime::config::types::Process process;
        process.args = std::vector<std::string>{ "echo", "hello" };
        auto run = container.run(process, {});
        EXPECT_FALSE(run) << "the /bin/false runtime should report a failure";
    }

    std::unique_ptr<TempDir> tempDir;
    std::unique_ptr<linglong::utils::EnvironmentVariableGuard> xdgRuntimeEnv_;
    std::unique_ptr<linglong::utils::EnvironmentVariableGuard> homeEnv_;
    std::unique_ptr<FakeResolveRepo> repo;
    std::unique_ptr<ocppi::cli::crun::Crun> cli;
    std::unique_ptr<runtime::ContainerBuilder> builder;
};

class ContainerBuilderInvalidMountTest : public ContainerBuilderCreateTest,
                                         public ::testing::WithParamInterface<const char *>
{
};

} // namespace

TEST_F(ContainerBuilderCreateTest, CreateBuildContainerNormalizesTimezoneAndMountPoints)
{
    const auto baseRef = addBaseLayer("29.0.0");
    runtime::RunContext context(*repo);

    api::types::v1::RunContextConfig config;
    config.version = "1";
    config.base = baseRef.toString();
    config.timezone = "Asia/Shanghai";
    config.mounts = std::vector<api::types::v1::Mount>{
        { .destination = "/etc/created-file",
          .source = "/host/file",
          .srcType = "file",
          .type = "bind" },
        { .destination = "/var/created-dir",
          .source = "/host/dir",
          .srcType = "dir",
          .type = "bind" },
        { .destination = "/etc/replaced-dir",
          .source = "/host/file",
          .srcType = "file",
          .type = "bind" },
        { .destination = "/var/replaced-file",
          .source = "/host/dir",
          .srcType = "dir",
          .type = "bind" },
    };
    config.hostDynamic = std::vector<api::types::v1::Mount>{
        { .destination = "/run/dynamic-file",
          .source = "/host/dynamic",
          .srcType = "file",
          .type = "bind" },
    };
    auto resolved = context.resolve(config);
    ASSERT_TRUE(resolved) << resolved.error().message();

    const auto basePath = tempDir->path() / "build-base-normalized";
    std::filesystem::create_directories(basePath / "files" / "etc" / "replaced-dir");
    std::filesystem::create_directories(basePath / "files" / "var");
    std::ofstream{ basePath / "files" / "var" / "replaced-file" } << "old";
    std::filesystem::create_directories(basePath / "files" / "etc" / "localtime");

    runtime::BuilderContainerOptions options;
    options.basePath = basePath / "files";
    options.common.containerCachePath = tempDir->path() / "build-cache-normalized";
    std::filesystem::create_directories(*options.common.containerCachePath);

    auto container = builder->createBuildContainer(context, options);
    ASSERT_TRUE(container) << container.error().message();

    const auto &rootfs = options.basePath;
    EXPECT_TRUE(std::filesystem::is_regular_file(rootfs / "etc" / "created-file"));
    EXPECT_TRUE(std::filesystem::is_directory(rootfs / "var" / "created-dir"));
    EXPECT_TRUE(std::filesystem::is_regular_file(rootfs / "etc" / "replaced-dir"));
    EXPECT_TRUE(std::filesystem::is_directory(rootfs / "var" / "replaced-file"));
    EXPECT_TRUE(std::filesystem::is_regular_file(rootfs / "run" / "dynamic-file"));
    EXPECT_TRUE(std::filesystem::is_symlink(rootfs / "etc" / "localtime"));
}

TEST_F(ContainerBuilderCreateTest, CreateBuildContainerRejectsMountOutsideRootfs)
{
    const auto baseRef = addBaseLayer("30.0.0");
    runtime::RunContext context(*repo);

    api::types::v1::RunContextConfig config;
    config.version = "1";
    config.base = baseRef.toString();
    config.mounts = std::vector<api::types::v1::Mount>{
        { .destination = "/../escaped", .source = "/host/file", .srcType = "file", .type = "bind" },
    };
    auto resolved = context.resolve(config);
    ASSERT_TRUE(resolved) << resolved.error().message();

    const auto basePath = tempDir->path() / "build-base-escaped";
    std::filesystem::create_directories(basePath / "files");
    runtime::BuilderContainerOptions options;
    options.basePath = basePath / "files";
    options.common.containerCachePath = tempDir->path() / "build-cache-escaped";
    std::filesystem::create_directories(*options.common.containerCachePath);

    auto container = builder->createBuildContainer(context, options);
    ASSERT_FALSE(container);
    EXPECT_THAT(container.error().message(), testing::HasSubstr("outside rootfs"));
    EXPECT_FALSE(std::filesystem::exists(tempDir->path() / "escaped"));
}

TEST_P(ContainerBuilderInvalidMountTest, RejectsUnsafeDestinationWithoutChangingFiles)
{
    const auto baseRef = addBaseLayer("30.0.0");
    runtime::RunContext context(*repo);
    api::types::v1::RunContextConfig config;
    config.version = "1";
    config.base = baseRef.toString();
    config.mounts = std::vector<api::types::v1::Mount>{
        { .destination = GetParam(), .source = "/host/file", .srcType = "file", .type = "bind" },
    };
    auto resolved = context.resolve(config);
    ASSERT_TRUE(resolved) << resolved.error().message();

    const auto rootfs = tempDir->path() / "rootfs";
    const auto outside = tempDir->path() / "outside";
    std::filesystem::create_directories(rootfs / "etc");
    std::filesystem::create_directories(outside / "child");
    std::filesystem::create_directory_symlink(outside / "child", rootfs / "link");
    std::ofstream{ rootfs / "sentinel" } << "keep rootfs";
    std::ofstream{ outside / "sentinel" } << "keep outside";

    runtime::BuilderContainerOptions options;
    options.basePath = rootfs;
    options.common.containerCachePath = tempDir->path() / "cache";
    auto container = builder->createBuildContainer(context, options);
    ASSERT_FALSE(container);
    EXPECT_THAT(container.error().message(), testing::HasSubstr("outside rootfs"));
    std::ifstream rootfsSentinel(rootfs / "sentinel");
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(rootfsSentinel), {}), "keep rootfs");
    std::ifstream outsideSentinel(outside / "sentinel");
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(outsideSentinel), {}), "keep outside");
    EXPECT_FALSE(std::filesystem::exists(outside / "escaped"));
    EXPECT_FALSE(std::filesystem::exists(outside / "child/escaped"));
}

INSTANTIATE_TEST_SUITE_P(
  UnsafeDestinations,
  ContainerBuilderInvalidMountTest,
  ::testing::Values(
    "", "/", "/.", ".", "./", "/link/..", "/link/../escaped", "/link/escaped", "/../escaped"));

TEST_F(ContainerBuilderCreateTest, CreateBuildContainerReplacesLeafLinksAndResolvesInternalParents)
{
    const auto baseRef = addBaseLayer("30.0.0");
    runtime::RunContext context(*repo);
    api::types::v1::RunContextConfig config;
    config.version = "1";
    config.base = baseRef.toString();
    config.timezone = "Asia/Shanghai";
    config.mounts = std::vector<api::types::v1::Mount>{
        { .destination = "/file-link", .source = "/host/file", .srcType = "file", .type = "bind" },
        { .destination = "/dangling-link",
          .source = "/host/file",
          .srcType = "file",
          .type = "bind" },
        { .destination = "/dir-link/", .source = "/host/dir", .srcType = "dir", .type = "bind" },
        { .destination = "/internal/new-file",
          .source = "/host/file",
          .srcType = "file",
          .type = "bind" },
    };
    auto resolved = context.resolve(config);
    ASSERT_TRUE(resolved) << resolved.error().message();

    const auto rootfs = tempDir->path() / "rootfs";
    const auto outside = tempDir->path() / "outside";
    std::filesystem::create_directories(rootfs / "etc");
    std::filesystem::create_directories(rootfs / "usr/data");
    std::filesystem::create_directories(outside / "child");
    std::ofstream{ outside / "sentinel" } << "keep outside";
    std::filesystem::create_symlink(outside / "sentinel", rootfs / "file-link");
    std::filesystem::create_symlink(outside / "missing", rootfs / "dangling-link");
    std::filesystem::create_directory_symlink(outside / "child", rootfs / "dir-link");
    std::filesystem::create_directory_symlink("usr/data", rootfs / "internal");
    std::filesystem::create_symlink(outside / "missing-timezone", rootfs / "etc/localtime");
    std::filesystem::create_symlink(outside / "missing-dns", rootfs / "etc/resolv.conf");

    runtime::BuilderContainerOptions options;
    options.basePath = rootfs;
    options.common.containerCachePath = tempDir->path() / "cache";
    auto container = builder->createBuildContainer(context, options);
    ASSERT_TRUE(container) << container.error().message();

    EXPECT_TRUE(std::filesystem::is_regular_file(rootfs / "file-link"));
    EXPECT_FALSE(std::filesystem::is_symlink(rootfs / "file-link"));
    EXPECT_TRUE(std::filesystem::is_regular_file(rootfs / "dangling-link"));
    EXPECT_FALSE(std::filesystem::is_symlink(rootfs / "dangling-link"));
    EXPECT_TRUE(std::filesystem::is_directory(rootfs / "dir-link"));
    EXPECT_FALSE(std::filesystem::is_symlink(rootfs / "dir-link"));
    EXPECT_TRUE(std::filesystem::is_symlink(rootfs / "internal"));
    EXPECT_TRUE(std::filesystem::is_regular_file(rootfs / "usr/data/new-file"));
    EXPECT_EQ(std::filesystem::read_symlink(rootfs / "etc/localtime"),
              generator::ContainerCfgBuilder::zoneinfoMountPoint / "Asia/Shanghai");
    EXPECT_FALSE(std::filesystem::is_symlink(rootfs / "etc/resolv.conf"));
    std::ifstream outsideSentinel(outside / "sentinel");
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(outsideSentinel), {}), "keep outside");
    EXPECT_TRUE(std::filesystem::is_empty(outside / "child"));
    EXPECT_FALSE(std::filesystem::exists(outside / "missing"));
    EXPECT_FALSE(std::filesystem::exists(outside / "missing-timezone"));
    EXPECT_FALSE(std::filesystem::exists(outside / "missing-dns"));
}

TEST_F(ContainerBuilderCreateTest, CreateRunContainerBuildsBundleAndRunsRuntime)
{
    const auto baseRef = addBaseLayer("23.0.0");
    runtime::RunContext context(*repo);
    resolveBase(context, baseRef);

    runtime::RunContainerOptions options;
    options.disableXdp = true;
    options.common.containerCachePath = tempDir->path() / "cache";
    std::filesystem::create_directories(*options.common.containerCachePath);

    auto container = builder->createRunContainer(context, options);
    ASSERT_TRUE(container) << container.error().message();

    const auto bundle = (*container)->bundle();
    EXPECT_TRUE(std::filesystem::is_directory(bundle));

    ocppi::runtime::config::types::Process process;
    process.args = std::vector<std::string>{ "echo", "hello" };
    auto run = (*container)->run(process, {});
    EXPECT_FALSE(run) << "the /bin/false runtime should report a failure";
    EXPECT_TRUE(std::filesystem::is_regular_file(bundle / "config.json"));
    EXPECT_TRUE(std::filesystem::is_regular_file(bundle / "entrypoint.sh"));
}

TEST_F(ContainerBuilderCreateTest, CreateRunContainerExposesSshAndGnupgUnderHomeBind)
{
    const auto baseRef = addBaseLayer("29.0.0");
    runtime::RunContext context(*repo);
    resolveBase(context, baseRef);

    runtime::RunContainerOptions options;
    options.disableXdp = true;
    options.common.containerCachePath = tempDir->path() / "cache";
    std::filesystem::create_directories(*options.common.containerCachePath);

    auto container = builder->createRunContainer(context, options);
    ASSERT_TRUE(container) << container.error().message();

    const auto bundle = (*container)->bundle();
    ocppi::runtime::config::types::Process process;
    process.args = std::vector<std::string>{ "echo", "hello" };
    auto run = (*container)->run(process, {});
    EXPECT_FALSE(run) << "the /bin/false runtime should report a failure";

    const auto configPath = bundle / "config.json";
    ASSERT_TRUE(std::filesystem::is_regular_file(configPath));
    std::ifstream input(configPath);
    ASSERT_TRUE(input.is_open());
    const auto config = nlohmann::json::parse(input);

    const auto sshDestination = (tempDir->path() / ".ssh").string();
    const auto gnupgDestination = (tempDir->path() / ".gnupg").string();
    bool hasSshMount = false;
    bool hasGnupgMount = false;
    for (const auto &mount : config.at("mounts")) {
        const auto destination = mount.at("destination").get<std::string>();
        hasSshMount = hasSshMount || destination == sshDestination;
        hasGnupgMount = hasGnupgMount || destination == gnupgDestination;
    }
    EXPECT_FALSE(hasSshMount) << "~/.ssh must be visible through the home bind";
    EXPECT_FALSE(hasGnupgMount) << "~/.gnupg must be visible through the home bind";
}

TEST_F(ContainerBuilderCreateTest, CreateRunContainerStartsDBusProxyAndCleansUp)
{
    const auto baseRef = addBaseLayer("40.0.0");
    runtime::RunContext context(*repo);
    resolveBase(context, baseRef);

    const auto upstream = tempDir->path() / "session-bus";
    std::ofstream{ upstream } << "bus";
    const auto fakeBin = tempDir->path() / "fake-proxy-bin";
    writeFakeDBusProxy(fakeBin, true);
    linglong::utils::EnvironmentVariableGuard pathGuard("PATH",
                                                        fakeBin.string() + ":" + currentPath());
    ScopedUnsetEnv sessionAddress("DBUS_SESSION_BUS_ADDRESS");
    ScopedUnsetEnv systemAddress("DBUS_SYSTEM_BUS_ADDRESS");

    auto policyResult =
      runtime::resolveDBusPolicy("org.example.App", std::nullopt, {}, std::nullopt, {});
    ASSERT_TRUE(policyResult) << policyResult.error().message();
    auto policy = std::move(policyResult).value();
    policy.session.enabled = true;
    policy.system.enabled = true;
    policy.session.address = "unix:path=" + upstream.string();

    auto options = makeRunOptions();
    options.dbusPolicy = policy;

    const auto sessionDest =
      std::filesystem::path{ "/run/user" } / std::to_string(::geteuid()) / "bus";
    std::filesystem::path proxySocket;
    {
        auto container = builder->createRunContainer(context, options);
        ASSERT_TRUE(container) << container.error().message();
        materializeRunConfig(**container);

        const auto config = readContainerConfig((*container)->bundle());
        ASSERT_TRUE(hasMount(config, sessionDest.string(), &proxySocket));
        EXPECT_EQ(proxySocket.filename().string(), "session");
        EXPECT_THAT(proxySocket.string(), testing::HasSubstr("linglong/dbus/"));
        EXPECT_TRUE(std::filesystem::exists(proxySocket));

        auto sessionEnv = containerEnvironment(config, "DBUS_SESSION_BUS_ADDRESS");
        ASSERT_TRUE(sessionEnv);
        EXPECT_EQ(*sessionEnv, "unix:path=" + sessionDest.string());
        EXPECT_FALSE(containerEnvironment(config, "DBUS_SYSTEM_BUS_ADDRESS"));
        EXPECT_FALSE(hasMount(config, "/run/dbus/system_bus_socket"));
    }
    EXPECT_FALSE(std::filesystem::exists(proxySocket));
}

TEST_F(ContainerBuilderCreateTest, CreateRunContainerFailsWhenStrictDBusProxyCannotStart)
{
    const auto baseRef = addBaseLayer("41.0.0");
    runtime::RunContext context(*repo);
    resolveBase(context, baseRef);

    const auto upstream = tempDir->path() / "session-bus";
    std::ofstream{ upstream } << "bus";
    const auto fakeBin = tempDir->path() / "fake-failing-proxy-bin";
    writeFakeDBusProxy(fakeBin, false);
    linglong::utils::EnvironmentVariableGuard pathGuard("PATH",
                                                        fakeBin.string() + ":" + currentPath());
    ScopedUnsetEnv sessionAddress("DBUS_SESSION_BUS_ADDRESS");
    ScopedUnsetEnv systemAddress("DBUS_SYSTEM_BUS_ADDRESS");

    auto policyResult =
      runtime::resolveDBusPolicy("org.example.App", std::nullopt, {}, std::nullopt, {});
    ASSERT_TRUE(policyResult) << policyResult.error().message();
    auto policy = std::move(policyResult).value();
    policy.session.enabled = true;
    policy.session.address = "unix:path=" + upstream.string();
    policy.session.strict = true;

    auto options = makeRunOptions();
    options.dbusPolicy = policy;

    auto container = builder->createRunContainer(context, options);
    ASSERT_FALSE(container);
    EXPECT_THAT(container.error().message(),
                testing::HasSubstr("failed to start D-Bus session proxy"));
    const auto proxyRoot = tempDir->path() / "linglong" / "dbus";
    if (std::filesystem::exists(proxyRoot)) {
        EXPECT_TRUE(std::filesystem::is_empty(proxyRoot));
    }
}

TEST_F(ContainerBuilderCreateTest, CreateRunContainerFallsBackToDirectBusWhenProxyFails)
{
    const auto baseRef = addBaseLayer("42.0.0");
    runtime::RunContext context(*repo);
    resolveBase(context, baseRef);

    const auto upstream = tempDir->path() / "session-bus";
    std::ofstream{ upstream } << "bus";
    const auto fakeBin = tempDir->path() / "fake-failing-proxy-bin";
    writeFakeDBusProxy(fakeBin, false);
    linglong::utils::EnvironmentVariableGuard pathGuard("PATH",
                                                        fakeBin.string() + ":" + currentPath());
    ScopedUnsetEnv sessionAddress("DBUS_SESSION_BUS_ADDRESS");
    ScopedUnsetEnv systemAddress("DBUS_SYSTEM_BUS_ADDRESS");

    auto policyResult =
      runtime::resolveDBusPolicy("org.example.App", std::nullopt, {}, std::nullopt, {});
    ASSERT_TRUE(policyResult) << policyResult.error().message();
    auto policy = std::move(policyResult).value();
    policy.session.enabled = true;
    policy.system.enabled = true;
    policy.session.address = "unix:path=" + upstream.string();

    auto options = makeRunOptions();
    options.dbusPolicy = policy;

    const auto sessionDest =
      std::filesystem::path{ "/run/user" } / std::to_string(::geteuid()) / "bus";
    auto container = builder->createRunContainer(context, options);
    ASSERT_TRUE(container) << container.error().message();
    materializeRunConfig(**container);

    const auto config = readContainerConfig((*container)->bundle());
    std::filesystem::path mountSource;
    ASSERT_TRUE(hasMount(config, sessionDest.string(), &mountSource));
    EXPECT_EQ(mountSource, upstream);
    auto sessionEnv = containerEnvironment(config, "DBUS_SESSION_BUS_ADDRESS");
    ASSERT_TRUE(sessionEnv);
    EXPECT_EQ(*sessionEnv, "unix:path=" + sessionDest.string());
    EXPECT_FALSE(containerEnvironment(config, "DBUS_SYSTEM_BUS_ADDRESS"));
    EXPECT_FALSE(hasMount(config, "/run/dbus/system_bus_socket"));
}

TEST_F(ContainerBuilderCreateTest, CreateRunContainerFailsWhenStrictDBusProxyHasEmptyUpstream)
{
    const auto baseRef = addBaseLayer("46.0.0");
    runtime::RunContext context(*repo);
    resolveBase(context, baseRef);

    ScopedUnsetEnv sessionAddress("DBUS_SESSION_BUS_ADDRESS");
    ScopedUnsetEnv systemAddress("DBUS_SYSTEM_BUS_ADDRESS");

    auto policyResult =
      runtime::resolveDBusPolicy("org.example.App", std::nullopt, {}, std::nullopt, {});
    ASSERT_TRUE(policyResult) << policyResult.error().message();
    auto policy = std::move(policyResult).value();
    policy.session.enabled = true;
    policy.session.strict = true;

    auto options = makeRunOptions();
    options.dbusPolicy = policy;

    auto container = builder->createRunContainer(context, options);
    ASSERT_FALSE(container);
    EXPECT_THAT(container.error().message(), testing::HasSubstr("strict mode"));
}

TEST_F(ContainerBuilderCreateTest, CreateRunContainerFailsWhenStrictDBusProxyHasNoSocket)
{
    const auto baseRef = addBaseLayer("47.0.0");
    runtime::RunContext context(*repo);
    resolveBase(context, baseRef);

    ScopedUnsetEnv sessionAddress("DBUS_SESSION_BUS_ADDRESS");
    ScopedUnsetEnv systemAddress("DBUS_SYSTEM_BUS_ADDRESS");

    auto policyResult =
      runtime::resolveDBusPolicy("org.example.App", std::nullopt, {}, std::nullopt, {});
    ASSERT_TRUE(policyResult) << policyResult.error().message();
    auto policy = std::move(policyResult).value();
    policy.session.enabled = true;
    policy.session.address = "unix:path=" + (tempDir->path() / "missing-session-bus").string();
    policy.session.strict = true;

    auto options = makeRunOptions();
    options.dbusPolicy = policy;

    auto container = builder->createRunContainer(context, options);
    ASSERT_FALSE(container);
    EXPECT_THAT(container.error().message(), testing::HasSubstr("strict mode"));
}

TEST_F(ContainerBuilderCreateTest, CreateRunContainerMountsDirectBusWhenProxyIsDisabled)
{
    const auto baseRef = addBaseLayer("48.0.0");
    runtime::RunContext context(*repo);
    resolveBase(context, baseRef);

    const auto upstream = tempDir->path() / "session-bus";
    std::ofstream{ upstream } << "bus";
    ScopedUnsetEnv sessionAddress("DBUS_SESSION_BUS_ADDRESS");
    ScopedUnsetEnv systemAddress("DBUS_SYSTEM_BUS_ADDRESS");

    auto policyResult =
      runtime::resolveDBusPolicy("org.example.App", std::nullopt, {}, std::nullopt, {});
    ASSERT_TRUE(policyResult) << policyResult.error().message();
    auto policy = std::move(policyResult).value();
    policy.session.enabled = false;
    policy.system.enabled = true;
    policy.session.address = "unix:path=" + upstream.string();

    auto options = makeRunOptions();
    options.dbusPolicy = policy;

    const auto sessionDest =
      std::filesystem::path{ "/run/user" } / std::to_string(::geteuid()) / "bus";
    auto container = builder->createRunContainer(context, options);
    ASSERT_TRUE(container) << container.error().message();
    materializeRunConfig(**container);

    const auto config = readContainerConfig((*container)->bundle());
    std::filesystem::path mountSource;
    ASSERT_TRUE(hasMount(config, sessionDest.string(), &mountSource));
    EXPECT_EQ(mountSource, upstream);
    auto sessionEnv = containerEnvironment(config, "DBUS_SESSION_BUS_ADDRESS");
    ASSERT_TRUE(sessionEnv);
    EXPECT_EQ(*sessionEnv, "unix:path=" + sessionDest.string());
    EXPECT_FALSE(containerEnvironment(config, "DBUS_SYSTEM_BUS_ADDRESS"));
    EXPECT_FALSE(hasMount(config, "/run/dbus/system_bus_socket"));
}

TEST_F(ContainerBuilderCreateTest, CreateRunContainerExposesSystemBusProxyWhenGranted)
{
    const auto baseRef = addBaseLayer("44.0.0");
    runtime::RunContext context(*repo);
    resolveBase(context, baseRef);

    const auto upstream = tempDir->path() / "system-bus";
    std::ofstream{ upstream } << "bus";
    const auto fakeBin = tempDir->path() / "fake-proxy-bin";
    writeFakeDBusProxy(fakeBin, true);
    linglong::utils::EnvironmentVariableGuard pathGuard("PATH",
                                                        fakeBin.string() + ":" + currentPath());
    ScopedUnsetEnv sessionAddress("DBUS_SESSION_BUS_ADDRESS");
    ScopedUnsetEnv systemAddress("DBUS_SYSTEM_BUS_ADDRESS");

    auto policyResult =
      runtime::resolveDBusPolicy("org.example.App", std::nullopt, {}, std::nullopt, {});
    ASSERT_TRUE(policyResult) << policyResult.error().message();
    auto policy = std::move(policyResult).value();
    policy.session.enabled = false;
    policy.system.enabled = true;
    policy.system.talk = { "org.example.System" };
    policy.system.address = "unix:path=" + upstream.string();

    auto options = makeRunOptions();
    options.dbusPolicy = policy;

    const auto sessionDest =
      std::filesystem::path{ "/run/user" } / std::to_string(::geteuid()) / "bus";
    std::filesystem::path proxySocket;
    {
        auto container = builder->createRunContainer(context, options);
        ASSERT_TRUE(container) << container.error().message();
        materializeRunConfig(**container);

        const auto config = readContainerConfig((*container)->bundle());
        ASSERT_TRUE(hasMount(config, "/run/dbus/system_bus_socket", &proxySocket));
        EXPECT_EQ(proxySocket.filename().string(), "system");
        EXPECT_THAT(proxySocket.string(), testing::HasSubstr("linglong/dbus/"));
        EXPECT_TRUE(std::filesystem::exists(proxySocket));

        auto systemEnv = containerEnvironment(config, "DBUS_SYSTEM_BUS_ADDRESS");
        ASSERT_TRUE(systemEnv);
        EXPECT_EQ(*systemEnv, "unix:path=/run/dbus/system_bus_socket");
        EXPECT_FALSE(containerEnvironment(config, "DBUS_SESSION_BUS_ADDRESS"));
        EXPECT_FALSE(hasMount(config, sessionDest.string()));
    }
    EXPECT_FALSE(std::filesystem::exists(proxySocket));
}

TEST_F(ContainerBuilderCreateTest, CreateRunContainerOmitsSystemBusWithoutGrants)
{
    const auto baseRef = addBaseLayer("45.0.0");
    runtime::RunContext context(*repo);
    resolveBase(context, baseRef);

    ScopedUnsetEnv sessionAddress("DBUS_SESSION_BUS_ADDRESS");
    ScopedUnsetEnv systemAddress("DBUS_SYSTEM_BUS_ADDRESS");

    auto policyResult =
      runtime::resolveDBusPolicy("org.example.App", std::nullopt, {}, std::nullopt, {});
    ASSERT_TRUE(policyResult) << policyResult.error().message();
    auto policy = std::move(policyResult).value();
    policy.system.enabled = true;
    EXPECT_FALSE(policy.hasSystemGrants());

    auto options = makeRunOptions();
    options.dbusPolicy = policy;

    auto container = builder->createRunContainer(context, options);
    ASSERT_TRUE(container) << container.error().message();
    materializeRunConfig(**container);

    const auto config = readContainerConfig((*container)->bundle());
    EXPECT_FALSE(containerEnvironment(config, "DBUS_SYSTEM_BUS_ADDRESS"));
    EXPECT_FALSE(containerEnvironment(config, "DBUS_SESSION_BUS_ADDRESS"));
    EXPECT_FALSE(hasMount(config, "/run/dbus/system_bus_socket"));
}

TEST_F(ContainerBuilderCreateTest, CreateRunContainerDirectMountsBusesWhenProxyIsDisabledByDefault)
{
    const auto baseRef = addBaseLayer("49.0.0");
    runtime::RunContext context(*repo);
    resolveBase(context, baseRef);

    const auto sessionUpstream = tempDir->path() / "session-bus";
    const auto systemUpstream = tempDir->path() / "system-bus";
    std::ofstream{ sessionUpstream } << "session bus";
    std::ofstream{ systemUpstream } << "system bus";
    ScopedUnsetEnv sessionAddress("DBUS_SESSION_BUS_ADDRESS");
    ScopedUnsetEnv systemAddress("DBUS_SYSTEM_BUS_ADDRESS");

    auto policyResult =
      runtime::resolveDBusPolicy("org.example.App", std::nullopt, {}, std::nullopt, {});
    ASSERT_TRUE(policyResult) << policyResult.error().message();
    auto policy = std::move(policyResult).value();
    ASSERT_FALSE(policy.session.enabled);
    ASSERT_FALSE(policy.system.enabled);
    policy.session.address = "unix:path=" + sessionUpstream.string();
    policy.system.address = "unix:path=" + systemUpstream.string();

    auto options = makeRunOptions();
    options.dbusPolicy = policy;

    const auto sessionDest =
      std::filesystem::path{ "/run/user" } / std::to_string(::geteuid()) / "bus";
    auto container = builder->createRunContainer(context, options);
    ASSERT_TRUE(container) << container.error().message();
    materializeRunConfig(**container);

    const auto config = readContainerConfig((*container)->bundle());
    std::filesystem::path sessionSource;
    ASSERT_TRUE(hasMount(config, sessionDest.string(), &sessionSource));
    EXPECT_EQ(sessionSource, sessionUpstream);
    auto sessionEnv = containerEnvironment(config, "DBUS_SESSION_BUS_ADDRESS");
    ASSERT_TRUE(sessionEnv);
    EXPECT_EQ(*sessionEnv, "unix:path=" + sessionDest.string());

    std::filesystem::path systemSource;
    ASSERT_TRUE(hasMount(config, "/run/dbus/system_bus_socket", &systemSource));
    EXPECT_EQ(systemSource, systemUpstream);
    auto systemEnv = containerEnvironment(config, "DBUS_SYSTEM_BUS_ADDRESS");
    ASSERT_TRUE(systemEnv);
    EXPECT_EQ(*systemEnv, "unix:path=/run/dbus/system_bus_socket");
}

TEST_F(ContainerBuilderCreateTest, CreateInitContainerBuildsBundle)
{
    const auto baseRef = addBaseLayer("24.0.0");
    runtime::RunContext context(*repo);
    resolveBase(context, baseRef);

    auto container = builder->createInitContainer(context);
    ASSERT_TRUE(container) << container.error().message();
    EXPECT_TRUE(std::filesystem::is_directory((*container)->bundle()));
}

TEST_F(ContainerBuilderCreateTest, CreateBuildContainerUsesExplicitBasePath)
{
    const auto baseRef = addBaseLayer("25.0.0");
    runtime::RunContext context(*repo);
    resolveBase(context, baseRef);

    const auto basePath = tempDir->path() / "build-base";
    std::filesystem::create_directories(basePath / "files");
    runtime::BuilderContainerOptions options;
    options.basePath = basePath / "files";
    options.common.containerCachePath = tempDir->path() / "build-cache";
    std::filesystem::create_directories(*options.common.containerCachePath);

    auto container = builder->createBuildContainer(context, options);
    ASSERT_TRUE(container) << container.error().message();
    EXPECT_TRUE(std::filesystem::is_directory((*container)->bundle()));
}

TEST_F(ContainerBuilderCreateTest, CreateRunContainerAppliesEnvironmentCapabilitiesAndDevices)
{
    const auto baseRef = addBaseLayer("26.0.0");
    runtime::RunContext context(*repo);
    resolveBase(context, baseRef);

    runtime::RunContainerOptions options;
    options.disableXdp = false;
    options.devicePassthru = true;
    options.enablePipewireSocketMount = true;
    options.enableAtSpiSocketMount = true;
    options.env = { { "LINGLONG_TEST_ENV", "value" } };
    options.capabilities = { "CAP_NET_RAW" };

    auto container = builder->createRunContainer(context, options);
    ASSERT_TRUE(container) << container.error().message();

    const auto envScript = (*container)->bundle() / "00env.sh";
    ASSERT_TRUE(std::filesystem::is_regular_file(envScript));
    std::ifstream input(envScript);
    const std::string content{ std::istreambuf_iterator<char>(input),
                               std::istreambuf_iterator<char>() };
    EXPECT_THAT(content, testing::HasSubstr("LINGLONG_TEST_ENV='value'"));
}

TEST_F(ContainerBuilderCreateTest, CreateRunContainerWithoutHomeReportsError)
{
    const auto baseRef = addBaseLayer("27.0.0");
    runtime::RunContext context(*repo);
    resolveBase(context, baseRef);

    ScopedUnsetEnv unsetHome("HOME");
    runtime::RunContainerOptions options;
    options.disableXdp = true;

    auto container = builder->createRunContainer(context, options);
    ASSERT_FALSE(container);
    EXPECT_THAT(container.error().message(), testing::HasSubstr("HOME is not set"));
}

TEST_F(ContainerBuilderCreateTest, CreateRunContainerHonorsPrivilegedModeByUid)
{
    const auto baseRef = addBaseLayer("28.0.0");
    runtime::RunContext context(*repo);
    resolveBase(context, baseRef);

    runtime::RunContainerOptions options;
    options.disableXdp = true;
    options.privileged = true;

    auto container = builder->createRunContainer(context, options);
    if (getuid() == 0) {
        EXPECT_TRUE(container) << container.error().message();
    } else {
        ASSERT_FALSE(container);
        EXPECT_THAT(container.error().message(),
                    testing::HasSubstr("privileged mode requires running as root"));
    }
}
