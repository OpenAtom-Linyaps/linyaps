/*
 * SPDX-FileCopyrightText: 2022 - 2026 UnionTech Software Technology Co., Ltd.
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#pragma once

#include "linglong/runtime/security_context.h"
#include "linglong/utils/error/error.h"
#include "linglong/utils/filelock.h"
#include "ocppi/cli/CLI.hpp"
#include "ocppi/runtime/config/types/Config.hpp"
#include "ocppi/runtime/config/types/Process.hpp"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace linglong::utils {
class OverlayFS;
enum class OverlayMode;
} // namespace linglong::utils

namespace linglong::runtime {

class RunContext;

enum class ContainerMode : uint8_t {
    Init,
    Build,
    Run,
};

struct LayerMountOptions
{
    ContainerMode mode;
    // Builder supplies the writable overlays it prepared for these dependencies.
    std::filesystem::path basePath;
    std::optional<std::filesystem::path> runtimePath;
};

class ContainerContext
{
    struct constract_passkey
    {
        explicit constract_passkey() = default;
        friend class ContainerContext;
    };

public:
    struct CreateOptions
    {
        std::string bundleSuffix;
        std::optional<std::filesystem::path> appCache;
    };

    static auto create(RunContext &context, CreateOptions options)
      -> utils::error::Result<std::unique_ptr<ContainerContext>>;
    ContainerContext(constract_passkey key,
                     std::string containerID,
                     std::filesystem::path bundleDir,
                     utils::OverlayMode mode,
                     std::optional<std::filesystem::path> appCache = std::nullopt);
    ~ContainerContext();

    ContainerContext(const ContainerContext &) = delete;
    auto operator=(const ContainerContext &) -> ContainerContext & = delete;
    ContainerContext(ContainerContext &&) = delete;
    auto operator=(ContainerContext &&) -> ContainerContext & = delete;

    [[nodiscard]] auto getContainerID() const -> const std::string &;
    [[nodiscard]] auto getBundleDir() const -> const std::filesystem::path &;
    [[nodiscard]] auto getContainerCache() const -> const std::optional<std::filesystem::path> &;
    void addSecurityContext(std::unique_ptr<SecurityContext> securityContext);
    utils::error::Result<void> setupLayerMounts(const RunContext &context,
                                                const LayerMountOptions &options,
                                                generator::ContainerCfgBuilder &builder);
    auto genLdConf(const std::string &ldConf, bool overlayEnabled) -> utils::error::Result<void>;

private:
    utils::error::Result<std::filesystem::path>
    mountModules(const std::vector<std::filesystem::path> &paths);
    utils::error::Result<void> mountRootfs(std::vector<std::filesystem::path> lowerdirs,
                                           bool persistent);
    utils::error::Result<void>
    mountOverlay(std::vector<std::filesystem::path> lowerdirs,
                 const std::filesystem::path &mountPoint,
                 const std::optional<std::filesystem::path> &writableDir = std::nullopt);

    std::string containerID;
    std::filesystem::path bundleDir;
    std::optional<std::filesystem::path> appCache;
    std::vector<std::unique_ptr<SecurityContext>> securityContexts;
    utils::OverlayMode overlayMode;
    std::vector<std::unique_ptr<utils::OverlayFS>> overlays;
};

class Container
{
public:
    Container(ocppi::runtime::config::types::Config cfg,
              std::unique_ptr<ContainerContext> context,
              ocppi::cli::CLI &cli);

    utils::error::Result<void> run(const ocppi::runtime::config::types::Process &process,
                                   ocppi::runtime::RunOption opt) noexcept;

    [[nodiscard]] const std::filesystem::path &bundle() const noexcept
    {
        return context->getBundleDir();
    }

private:
    ocppi::runtime::config::types::Config cfg;
    std::unique_ptr<ContainerContext> context;
    ocppi::cli::CLI &cli;
};

}; // namespace linglong::runtime
