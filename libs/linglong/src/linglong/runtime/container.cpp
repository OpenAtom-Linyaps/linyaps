/*
 * SPDX-FileCopyrightText: 2022 - 2026 UnionTech Software Technology Co., Ltd.
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#include "linglong/runtime/container.h"

#include "configure.h"
#include "linglong/common/dir.h"
#include "linglong/common/error.h"
#include "linglong/common/socket.h"
#include "linglong/oci-cfg-generators/container_cfg_builder.h"
#include "linglong/runtime/container_builder.h"
#include "linglong/runtime/run_context.h"
#include "linglong/utils/bash_command_helper.h"
#include "linglong/utils/file.h"
#include "linglong/utils/filelock.h"
#include "linglong/utils/finally/finally.h"
#include "linglong/utils/log/log.h"
#include "linglong/utils/overlayfs.h"
#include "ocppi/runtime/ExecOption.hpp"
#include "ocppi/runtime/RunOption.hpp"
#include "ocppi/runtime/config/types/Generators.hpp"

#include <fmt/format.h>
#include <sys/epoll.h>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <sys/sysmacros.h>
#include <sys/termios.h>

#include <cassert>
#include <fstream>
#include <memory>
#include <optional>
#include <utility>
#include <variant>
#include <vector>

#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {
void mergeProcessConfig(ocppi::runtime::config::types::Process &dst,
                        const ocppi::runtime::config::types::Process &src)
{
    if (src.user) {
        dst.user = src.user;
    }

    if (src.apparmorProfile) {
        dst.apparmorProfile = src.apparmorProfile;
    }

    if (src.args) {
        dst.args = src.args;
    }

    if (src.capabilities) {
        dst.capabilities = src.capabilities;
    }

    if (src.commandLine) {
        dst.commandLine = src.commandLine;
    }

    if (src.consoleSize) {
        dst.consoleSize = src.consoleSize;
    }

    if (!src.cwd.empty()) {
        dst.cwd = src.cwd;
    }

    if (src.env) {
        if (!dst.env) {
            dst.env = src.env;
        } else {
            auto &dstEnv = dst.env.value();
            for (const auto &env : src.env.value()) {
                auto key = env.find_first_of('=');
                if (key == std::string::npos) {
                    continue;
                }

                auto it =
                  std::find_if(dstEnv.begin(), dstEnv.end(), [&key, &env](const std::string &dst) {
                      return dst.rfind(std::string_view(env.data(), key + 1), 0) == 0;
                  });

                if (it != dstEnv.end()) {
                    LogW("environment set multiple times {} {}", *it, env);
                    *it = env;
                } else {
                    dstEnv.emplace_back(env);
                }
            }
        }
    }

    if (src.ioPriority) {
        dst.ioPriority = src.ioPriority;
    }

    if (src.noNewPrivileges) {
        dst.noNewPrivileges = src.noNewPrivileges;
    }

    if (src.oomScoreAdj) {
        dst.oomScoreAdj = src.oomScoreAdj;
    }

    if (src.rlimits) {
        dst.rlimits = src.rlimits;
    }

    if (src.scheduler) {
        dst.scheduler = src.scheduler;
    }

    if (src.selinuxLabel) {
        dst.selinuxLabel = src.selinuxLabel;
    }

    if (src.terminal) {
        dst.terminal = src.terminal;
    }

    if (src.user) {
        dst.user = src.user;
    }
}

} // namespace

namespace linglong::runtime {

auto ContainerContext::create(RunContext &context, CreateOptions options)
  -> utils::error::Result<std::unique_ptr<ContainerContext>>
{
    LINGLONG_TRACE("create container context");

    auto mode = utils::overlayModeFromString(context.getConfig().overlayfs.value_or("auto"));
    if (!mode) {
        return LINGLONG_ERR(mode);
    }

    auto containerID = context.getContainerId();
    auto bundleDir = makeBundleDir(containerID, options.bundleSuffix);
    if (!bundleDir) {
        return LINGLONG_ERR("create bundle dir", bundleDir);
    }

    auto res = utils::ensureDirectory(*bundleDir / "rootfs");
    if (!res) {
        return LINGLONG_ERR(res);
    }

    if (options.appCache) {
        res = utils::ensureDirectory(*options.appCache);
        if (!res) {
            return LINGLONG_ERR("ensure app cache directory", res);
        }
    }

    auto ret = std::make_unique<ContainerContext>(constract_passkey{},
                                                  std::move(containerID),
                                                  std::move(bundleDir).value(),
                                                  *mode,
                                                  std::move(options.appCache));
    return ret;
}

ContainerContext::ContainerContext([[maybe_unused]] constract_passkey key,
                                   std::string containerID,
                                   std::filesystem::path bundleDir,
                                   utils::OverlayMode mode,
                                   std::optional<std::filesystem::path> appCache)
    : containerID(std::move(containerID))
    , bundleDir(std::move(bundleDir))
    , appCache(std::move(appCache))
    , overlayMode(mode)
{
}

utils::error::Result<void>
ContainerContext::setupLayerMounts(const RunContext &context,
                                   const LayerMountOptions &options,
                                   generator::ContainerCfgBuilder &builder)
{
    LINGLONG_TRACE("setup layer mounts");

    const auto &base = context.getBaseLayer();
    if (!base) {
        return LINGLONG_ERR("base layer not found");
    }

    const bool build = options.mode == ContainerMode::Build;
    if (build) {
        builder.setBasePath(options.basePath, false);
        const auto &runtime =
          options.runtimePath ? options.runtimePath : context.getRuntimeOutput();
        if (runtime) {
            builder.setRuntimePath(*runtime, false);
        }
    } else {
        auto mounted = mountRootfs(base->getFilesDirs(), options.mode == ContainerMode::Init);
        if (!mounted) {
            return LINGLONG_ERR(mounted);
        }
        builder.enableOverlayMode(bundleDir / "rootfs", options.mode == ContainerMode::Run);

        if (const auto &runtime = context.getRuntimeLayer()) {
            auto path = mountModules(runtime->getFilesDirs());
            if (!path) {
                return LINGLONG_ERR(path);
            }
            builder.setRuntimePath(*path);
        }
    }

    if (build && context.getAppOutput()) {
        builder.setAppPath(*context.getAppOutput(), false);
    } else if (const auto &app = context.getAppLayer()) {
        auto path = mountModules(app->getFilesDirs());
        if (!path) {
            return LINGLONG_ERR(path);
        }
        builder.setAppPath(*path);
    }

    std::vector<ocppi::runtime::config::types::Mount> extensions;
    auto addExtension =
      [&](const std::string &id, const std::filesystem::path &path, bool readOnly) {
          std::vector<std::string> flags{ "rbind" };
          if (readOnly) {
              flags.emplace_back("ro");
          }
          extensions.push_back({
            .destination = generator::ContainerCfgBuilder::extensionMountPoint(id),
            .options = std::move(flags),
            .source = path,
            .type = "bind",
          });
      };

    const bool buildExtension = build && context.getExtensionOutput();
    if (buildExtension) {
        addExtension(context.getTargetID(), *context.getExtensionOutput(), false);
    }
    for (const auto &ext : context.getExtensionLayers()) {
        const auto &id = ext.getReference().id;
        if (buildExtension && id == context.getTargetID()) {
            continue;
        }
        auto path = mountModules(ext.getFilesDirs());
        if (!path) {
            return LINGLONG_ERR(path);
        }
        addExtension(id, *path, true);
    }
    if (!extensions.empty()) {
        builder.setExtensionMounts(std::move(extensions));
    }

    return LINGLONG_OK;
}

utils::error::Result<std::filesystem::path>
ContainerContext::mountModules(const std::vector<std::filesystem::path> &paths)
{
    LINGLONG_TRACE("mount container modules");
    if (paths.empty()) {
        return LINGLONG_ERR("empty module view");
    }
    if (paths.size() == 1) {
        return paths.front();
    }

    auto mountPoint = bundleDir / fmt::format("modules-{}", overlays.size());
    auto created = utils::ensureDirectory(mountPoint);
    if (!created) {
        return LINGLONG_ERR(created);
    }
    auto mounted = mountOverlay(paths, mountPoint);
    if (!mounted) {
        return LINGLONG_ERR(mounted);
    }
    return mountPoint;
}

utils::error::Result<void>
ContainerContext::mountRootfs(std::vector<std::filesystem::path> lowerdirs, bool persistent)
{
    LINGLONG_TRACE("mount container rootfs");
    if (!appCache) {
        return LINGLONG_ERR("app cache is empty");
    }

    auto writableDir = *appCache / "overlay";
    if (!persistent) {
        // Keep the init container's changes above all Base modules, and isolate run-time writes.
        lowerdirs.insert(lowerdirs.begin(), writableDir / "upperdir");
        writableDir = bundleDir / "overlay";
    }
    return mountOverlay(std::move(lowerdirs), bundleDir / "rootfs", writableDir);
}

utils::error::Result<void>
ContainerContext::mountOverlay(std::vector<std::filesystem::path> lowerdirs,
                               const std::filesystem::path &mountPoint,
                               const std::optional<std::filesystem::path> &writableDir)
{
    LINGLONG_TRACE("mount overlay at " + mountPoint.string());
    std::optional<std::filesystem::path> upper;
    std::optional<std::filesystem::path> work;
    if (writableDir) {
        upper = *writableDir / "upperdir";
        work = *writableDir / "workdir";
        for (const auto &dir : { *upper, *work }) {
            auto created = utils::ensureDirectory(dir);
            if (!created) {
                return LINGLONG_ERR(created);
            }
        }
    }

    auto overlay = std::make_unique<utils::OverlayFS>(std::move(lowerdirs),
                                                      std::move(upper),
                                                      std::move(work),
                                                      mountPoint,
                                                      overlayMode);
    if (!overlay->mount()) {
        return LINGLONG_ERR("failed to mount overlay at " + mountPoint.string());
    }
    overlays.push_back(std::move(overlay));
    return LINGLONG_OK;
}

auto ContainerContext::getContainerID() const -> const std::string &
{
    return this->containerID;
}

auto ContainerContext::getBundleDir() const -> const std::filesystem::path &
{
    return this->bundleDir;
}

auto ContainerContext::getContainerCache() const -> const std::optional<std::filesystem::path> &
{
    return this->appCache;
}

void ContainerContext::addConfinement(std::unique_ptr<Confinement> confinement)
{
    this->confinements.emplace_back(std::move(confinement));
}

auto ContainerContext::genLdConf(const std::string &ldConf, bool overlayEnabled)
  -> utils::error::Result<void>
{
    LINGLONG_TRACE("generate ld.so.conf");

    std::filesystem::path ldConfPath;
    if (overlayEnabled) {
        ldConfPath =
          this->bundleDir / "rootfs" / "etc" / "ld.so.conf.d" / "zz_deepin-linglong-app.conf";

        auto ensureRes = utils::ensureDirectory(ldConfPath.parent_path());
        if (!ensureRes) {
            return LINGLONG_ERR("create ld config directory in overlay rootfs", ensureRes);
        }
    } else {
        if (!this->appCache) {
            return LINGLONG_ERR("container cache is empty");
        }

        ldConfPath = *this->appCache / "ld.so.conf";
    }

    auto res = utils::writeFile(ldConfPath, ldConf);
    if (!res) {
        return LINGLONG_ERR(fmt::format("failed to write {}", ldConfPath), res);
    }

    return LINGLONG_OK;
}

ContainerContext::~ContainerContext()
{
    this->confinements.clear();

    while (!overlays.empty()) {
        overlays.pop_back();
    }

    if (getenv("LINGLONG_DEBUG") == nullptr && !this->bundleDir.empty()) {
        std::error_code ec;
        std::filesystem::remove_all(this->bundleDir, ec);
        if (ec) {
            LogW("failed to remove bundle directory {}: {}", this->bundleDir, ec.message());
        }
    }
}

Container::Container(ocppi::runtime::config::types::Config cfg,
                     std::unique_ptr<ContainerContext> context,
                     ocppi::cli::CLI &cli)
    : cfg(std::move(cfg))
    , context(std::move(context))
    , cli(cli)
{
    assert(this->context != nullptr);
    assert(this->cfg.process.has_value());
}

utils::error::Result<void> Container::run(const ocppi::runtime::config::types::Process &process,
                                          ocppi::runtime::RunOption opt) noexcept
{
    LINGLONG_TRACE(fmt::format("run container {}", this->context->getContainerID()));

    auto curProcess =
      std::move(this->cfg.process).value_or(ocppi::runtime::config::types::Process{});
    mergeProcessConfig(curProcess, process);
    this->cfg.process = std::move(curProcess);

    std::error_code ec;
    if (this->cfg.process->cwd.empty()) {
        auto cwd = std::filesystem::current_path(ec);
        LogD("cwd of process is empty, run process in current directory {}.", cwd);
        this->cfg.process->cwd = std::filesystem::path{ "/run/host/rootfs" } / cwd;
    }

    if (!this->cfg.process->user) {
        this->cfg.process->user =
          ocppi::runtime::config::types::User{ .gid = ::getgid(), .uid = ::getuid() };
    }

    if (isatty(STDOUT_FILENO) == 1 || isatty(STDERR_FILENO) == 1) {
        this->cfg.process->terminal = true;
    }

    this->cfg.mounts->push_back(ocppi::runtime::config::types::Mount{
      .destination = "/run/linglong/container-init",
      .options = { { "ro", "rbind" } },
      .source = std::string{ LINGLONG_CONTAINER_INIT },
      .type = "bind",
    });

    auto originalArgs =
      this->cfg.process->args.value_or(std::vector<std::string>{ "echo", "noting to run" });

    auto bundleDir = this->context->getBundleDir();
    auto entrypoint = bundleDir / "entrypoint.sh";
    auto res = utils::writeFile(entrypoint,
                                utils::BashCommandHelper::generateEntrypointScript(originalArgs));
    if (!res) {
        return LINGLONG_ERR(fmt::format("failed to write to {}", entrypoint), res);
    }

    std::filesystem::permissions(entrypoint, std::filesystem::perms::owner_all, ec);
    if (ec) {
        return LINGLONG_ERR("make entrypoint executable", ec);
    }

    const auto *entrypointPath = "/run/linglong/entrypoint.sh";

    this->cfg.mounts->push_back(ocppi::runtime::config::types::Mount{
      .destination = entrypointPath,
      .options = { { "ro", "rbind" } },
      .source = entrypoint,
      .type = "bind",
    });

    auto cmd = utils::BashCommandHelper::generateInitCommand(entrypointPath);
    this->cfg.process->args = cmd;
    res = utils::writeFile(bundleDir / "config.json", nlohmann::json(this->cfg).dump());
    if (!res) {
        return LINGLONG_ERR("failed to write to config.json", res);
    }

    LogD("run container with bundle {}", bundleDir);
    // 禁用crun自己创建cgroup，便于AM识别和管理玲珑应用
    opt.GlobalOption::extra.emplace_back("--cgroup-manager=disabled");

    auto result = this->cli.run(this->context->getContainerID(), bundleDir, opt);
    if (!result) {
        return LINGLONG_ERR("cli run", result.error());
    }

    return LINGLONG_OK;
}

} // namespace linglong::runtime
