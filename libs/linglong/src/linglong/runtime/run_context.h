/*
 * SPDX-FileCopyrightText: 2025 - 2026 UnionTech Software Technology Co., Ltd.
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#pragma once

#include "linglong/api/types/v1/BuilderProject.hpp"
#include "linglong/api/types/v1/BuilderProjectLock.hpp"
#include "linglong/api/types/v1/ContainerProcessStateInfo.hpp"
#include "linglong/api/types/v1/ExtensionDefine.hpp"
#include "linglong/api/types/v1/Mount.hpp"
#include "linglong/api/types/v1/RunContextConfig.hpp"
#include "linglong/api/types/v1/RuntimeConfigure.hpp"
#include "linglong/repo/ostree_repo.h"
#include "linglong/runtime/layer.h"
#include "linglong/runtime/wayland_resource.h"
#include "linglong/utils/error/error.h"
#include "linglong/utils/overlayfs.h"

#include <filesystem>
#include <functional>
#include <list>

namespace linglong::cli {
struct RunOptions;
}

namespace linglong::generator {
class ContainerCfgBuilder;
}

namespace linglong::runtime {

struct ResolveOptions
{
    bool depsExcludeDev{ false };
    bool resolveRuntimeEnvironment{ true };
    utils::OverlayMode overlayMode{ utils::OverlayMode::Auto };
    std::optional<std::vector<std::string>> appModules;
    std::optional<std::string> baseRef;
    std::optional<std::vector<api::types::v1::CdiDeviceEntry>> cdiDevices;
    std::optional<std::string> runtimeRef;
    std::optional<std::vector<std::string>> extensionRefs;
    std::optional<std::string> instance;
    std::optional<std::map<std::string, std::vector<api::types::v1::ExtensionDefine>>>
      externalExtensionDefs;
    std::optional<std::vector<api::types::v1::Mount>> mounts;
    // Base and runtime dependencies without an architecture normally inherit the runnable's.
    std::optional<package::Architecture> defaultDependencyArch;

    auto applyRuntimeConfig(const api::types::v1::RuntimeConfigure &runtimeConfig)
      -> utils::error::Result<void>;
    auto applyCliRunOptions(const cli::RunOptions &options) -> utils::error::Result<void>;
    auto applyOptions(const std::optional<api::types::v1::RuntimeConfigure> &runtimeConfig,
                      const cli::RunOptions &options) -> utils::error::Result<void>;
};

class RunContext
{
public:
    explicit RunContext(repo::OSTreeRepo &r)
        : repo(r)
    {
    }

    virtual ~RunContext();

    utils::error::Result<void> resolve(const linglong::package::Reference &runnable,
                                       const ResolveOptions &opts = ResolveOptions{});

    utils::error::Result<void> resolve(const api::types::v1::BuilderProject &target,
                                       const std::filesystem::path &buildOutput,
                                       const api::types::v1::BuilderProjectLock &lock);

    utils::error::Result<void> resolve(const api::types::v1::RunContextConfig &config);

    [[nodiscard]] const api::types::v1::RunContextConfig &getConfig() const { return contextCfg; }

    utils::error::Result<void> fillContextCfg(generator::ContainerCfgBuilder &builder,
                                              const std::filesystem::path &bundlePath);
    utils::error::Result<void> setupCDIDevices(generator::ContainerCfgBuilder &builder,
                                               bool applyHooks = true) const;
    api::types::v1::ContainerProcessStateInfo stateInfo();

    [[nodiscard]] repo::OSTreeRepo &getRepo() const noexcept { return repo; }

    [[nodiscard]] const std::string &getContainerId() const noexcept { return containerID; }

    [[nodiscard]] const std::string &getTargetID() const noexcept { return targetId; }

    [[nodiscard]] const WaylandEndpointConfig &getWaylandEndpointConfig() const noexcept
    {
        return waylandEndpoint;
    }

    [[nodiscard]] const std::optional<ResolvedLayer> &getBaseLayer() const noexcept
    {
        return layers.base;
    }

    [[nodiscard]] const std::optional<ResolvedLayer> &getRuntimeLayer() const noexcept
    {
        return layers.runtime;
    }

    [[nodiscard]] const std::optional<ResolvedLayer> &getAppLayer() const noexcept
    {
        return layers.app;
    }

    [[nodiscard]] const std::list<ResolvedLayer> &getExtensionLayers() const noexcept
    {
        return layers.extensions;
    }

    [[nodiscard]] const std::optional<std::filesystem::path> &getAppOutput() const noexcept
    {
        return layers.appOutput;
    }

    [[nodiscard]] const std::optional<std::filesystem::path> &getRuntimeOutput() const noexcept
    {
        return layers.runtimeOutput;
    }

    [[nodiscard]] const std::optional<std::filesystem::path> &getExtensionOutput() const noexcept
    {
        return layers.extensionOutput;
    }

    [[nodiscard]] utils::error::Result<std::vector<std::filesystem::path>>
    getBaseLayerPaths() const;
    [[nodiscard]] utils::error::Result<std::vector<std::filesystem::path>>
    getRuntimeLayerPaths() const;

    [[nodiscard]] utils::error::Result<std::reference_wrapper<ResolvedLayer>> getTargetLayer();

    [[nodiscard]] utils::error::Result<api::types::v1::RepositoryCacheLayersItem>
    getTargetPrimaryItem();

    [[nodiscard]] bool hasRuntime() const noexcept { return !!layers.runtime; }

protected:
    virtual auto selectOverlayMode(utils::OverlayMode requestedMode) const
      -> utils::error::Result<utils::OverlayMode>;

private:
    struct Layers
    {
        std::optional<ResolvedLayer> base;
        std::optional<ResolvedLayer> runtime;
        std::optional<ResolvedLayer> app;
        std::list<ResolvedLayer> extensions;
        std::optional<std::filesystem::path> appOutput;
        std::optional<std::filesystem::path> runtimeOutput;
        std::optional<std::filesystem::path> extensionOutput;
    };

    utils::error::Result<void> finishResolve(Layers resolved);
    utils::error::Result<void>
    resolveExtensions(const ResolvedLayer &targetLayer,
                      const std::vector<api::types::v1::ExtensionDefine> &extDefs,
                      std::list<ResolvedLayer> &extensions,
                      bool skipOnNotFound,
                      const std::optional<package::Architecture> &arch = std::nullopt);
    utils::error::Result<void> fillExtraAppMounts(generator::ContainerCfgBuilder &builder,
                                                  const std::filesystem::path &bundlePath);
    void detectDisplaySystem(generator::ContainerCfgBuilder &builder) noexcept;
    std::vector<api::types::v1::ExtensionDefine> matchedExtensionDefines(
      const package::Reference &ref,
      const std::optional<std::map<std::string, std::vector<api::types::v1::ExtensionDefine>>>
        &externalExtensionDefs);
    utils::error::Result<void> resolveNetworkConf();
    utils::error::Result<void> resolveTimeZone();
    void resolveHostDynamic();

    repo::OSTreeRepo &repo;
    Layers layers;

    std::string targetId;

    std::string containerID;
    std::map<std::string, std::string> environment;
    WaylandEndpointConfig waylandEndpoint;

    api::types::v1::RunContextConfig contextCfg;
};

} // namespace linglong::runtime
