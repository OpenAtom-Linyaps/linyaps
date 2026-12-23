/*
 * SPDX-FileCopyrightText: 2022 - 2026 UnionTech Software Technology Co., Ltd.
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#include "linglong/runtime/container_builder.h"

#include "linglong/api/types/v1/Generators.hpp"
#include "linglong/cli/cli.h"
#include "linglong/common/dir.h"
#include "linglong/common/strings.h"
#include "linglong/common/xdg.h"
#include "linglong/oci-cfg-generators/container_cfg_builder.h"
#include "linglong/package/architecture.h"
#include "linglong/runtime/dbus_proxy.h"
#include "linglong/runtime/run_context.h"
#include "linglong/utils/log/log.h"

#include <fmt/format.h>
#include <fmt/ranges.h>

#include <QDBusConnection>
#include <QDBusInterface>
#include <QDBusReply>

#include <algorithm>
#include <fstream>

#include <sys/un.h>
#include <unistd.h>

namespace linglong::runtime {

namespace {

const std::vector<std::string> buildContainerCaps = {
    "CAP_CHOWN",   "CAP_DAC_OVERRIDE",     "CAP_FOWNER",     "CAP_FSETID",
    "CAP_KILL",    "CAP_NET_BIND_SERVICE", "CAP_SETFCAP",    "CAP_SETGID",
    "CAP_SETPCAP", "CAP_SETUID",           "CAP_SYS_CHROOT",
};

auto getXDPDocumentsMountPoint() noexcept -> utils::error::Result<std::filesystem::path>
{
    LINGLONG_TRACE("get XDP Documents mount point");

    auto bus = QDBusConnection::sessionBus();
    if (!bus.isConnected()) {
        return LINGLONG_ERR("session bus is not connected");
    }

    QDBusInterface documentsPortal("org.freedesktop.portal.Documents",
                                   "/org/freedesktop/portal/documents",
                                   "org.freedesktop.portal.Documents",
                                   bus);
    if (!documentsPortal.isValid()) {
        return LINGLONG_ERR("org.freedesktop.portal.Documents is not available");
    }

    auto reply = documentsPortal.call(QDBus::Block, "GetMountPoint");
    if (reply.type() == QDBusMessage::ErrorMessage) {
        return LINGLONG_ERR(reply.errorMessage().toStdString());
    }

    if (reply.arguments().isEmpty()) {
        return LINGLONG_ERR("Documents portal mount point reply is empty");
    }

    auto arguments = reply.arguments();
    const auto &value = arguments.constFirst();
    if (!value.canConvert<QByteArray>()) {
        return LINGLONG_ERR(
          fmt::format("unexpected Documents portal mount point type: {}", value.typeName()));
    }
    auto mountPoint = value.toByteArray().toStdString();

    if (mountPoint.empty()) {
        return LINGLONG_ERR("Documents portal mount point is empty");
    }

    // c_str is crucial here, without it the path may include trailing null bytes
    return std::filesystem::path{ mountPoint.c_str() };
}

} // namespace

auto detail::resolveRootfsPath(const std::filesystem::path &destination,
                               const std::filesystem::path &rootfs) noexcept
  -> std::optional<std::filesystem::path>
{
    // Reject traversal before lexical normalization can hide a symlink followed by "..".
    if (std::any_of(destination.begin(), destination.end(), [](const auto &component) {
            return component == "..";
        })) {
        return std::nullopt;
    }

    auto relative = destination.relative_path().lexically_normal();
    // A trailing separator would make filesystem operations follow a final directory symlink.
    while (!relative.empty() && relative.filename().empty()) {
        relative = relative.parent_path();
    }
    if (relative.empty() || relative == ".") {
        return std::nullopt;
    }

    std::error_code ec;
    const auto canonicalRootfs = std::filesystem::canonical(rootfs, ec);
    if (ec) {
        return std::nullopt;
    }
    const auto parent =
      std::filesystem::weakly_canonical(canonicalRootfs / relative.parent_path(), ec);
    if (ec) {
        return std::nullopt;
    }

    const auto parentRelative = parent.lexically_relative(canonicalRootfs);
    if (parentRelative.empty()
        || std::any_of(parentRelative.begin(), parentRelative.end(), [](const auto &component) {
               return component == "..";
           })) {
        return std::nullopt;
    }

    // Use the checked parent for subsequent operations; leave the final entry unresolved.
    return parent / relative.filename();
}

utils::error::Result<std::filesystem::path> makeBundleDir(const std::string &containerID,
                                                          const std::string &bundleSuffix)
{
    LINGLONG_TRACE("get bundle dir");
    auto bundle = common::dir::getBundleDir(containerID);
    if (!bundleSuffix.empty()) {
        bundle += bundleSuffix;
    }
    std::error_code ec;
    if (std::filesystem::exists(bundle, ec)) {
        std::filesystem::remove_all(bundle, ec);
        if (ec) {
            LogW("failed to remove bundle directory {}: {}", bundle.c_str(), ec.message());
        }
    }

    if (!std::filesystem::create_directories(bundle, ec) && ec) {
        return LINGLONG_ERR(fmt::format("failed to create bundle directory {}", bundle), ec);
    }

    return bundle;
}

std::string genContainerID(const api::types::v1::RunContextConfig &config) noexcept
{
    auto identity = nlohmann::json(config);
    if (auto devices = identity.find("cdiDevices"); devices != identity.end()) {
        for (auto &device : *devices) {
            auto &spec = device["spec"];
            // A checksummed spec's path only locates the snapshot, not its identity.
            if (!spec["checksum"].get_ref<const std::string &>().empty()) {
                spec.erase("path");
            }
        }
    }
    auto jsonStr = identity.dump();
    return QCryptographicHash::hash(QByteArray::fromStdString(jsonStr), QCryptographicHash::Sha256)
      .toHex()
      .toStdString();
}

auto RunContainerOptions::applyRuntimeConfig(
  const api::types::v1::RuntimeConfigure &runtimeConfig) noexcept -> utils::error::Result<void>
{
    if (runtimeConfig.disableXdp.has_value()) {
        this->disableXdp = *runtimeConfig.disableXdp;
    }

    if (runtimeConfig.enablePipewire.has_value()) {
        this->enablePipewireSocketMount = *runtimeConfig.enablePipewire;
    }

    if (runtimeConfig.enableAtspi.has_value()) {
        this->enableAtSpiSocketMount = *runtimeConfig.enableAtspi;
    }

    if (runtimeConfig.deviceMode) {
        for (const auto &option : *runtimeConfig.deviceMode) {
            if (option == api::types::v1::DeviceOption::Passthru) {
                this->devicePassthru = true;
                break;
            }
        }
    }

    if (runtimeConfig.env) {
        for (const auto &[key, value] : *runtimeConfig.env) {
            this->env.insert_or_assign(key, value);
        }
    }

    return LINGLONG_OK;
}

auto RunContainerOptions::applyCliRunOptions(const cli::RunOptions &options) noexcept
  -> utils::error::Result<void>
{
    LINGLONG_TRACE("apply cli run options to run config");

    for (const auto &option : options.deviceOptions) {
        if (option == api::types::v1::DeviceOption::Passthru) {
            this->devicePassthru = true;
            break;
        }
    }

    for (const auto &item : options.envs) {
        auto split = item.find('=');
        if (split == std::string::npos || split == 0) {
            return LINGLONG_ERR(fmt::format("invalid environment variable: {}", item));
        }

        this->env.insert_or_assign(item.substr(0, split), item.substr(split + 1));
    }

    if (options.disableXdp.has_value()) {
        this->disableXdp = *options.disableXdp;
    }

    if (options.enablePipewireSocketMount.has_value()) {
        this->enablePipewireSocketMount = *options.enablePipewireSocketMount;
    }

    if (options.enableAtSpiSocketMount.has_value()) {
        this->enableAtSpiSocketMount = *options.enableAtSpiSocketMount;
    }
    this->privileged = options.privileged;
    this->capabilities.insert(this->capabilities.end(),
                              options.capsAdd.begin(),
                              options.capsAdd.end());

    return LINGLONG_OK;
}

auto RunContainerOptions::getEnv() const noexcept -> const std::map<std::string, std::string> &
{
    return this->env;
}

auto RunContainerOptions::getCapabilities() const noexcept -> const std::vector<std::string> &
{
    return this->capabilities;
}

void RunContainerOptions::enableSecurityContext(const std::vector<SecurityContextType> &ctxs)
{
    for (const auto &type : ctxs) {
        if (std::find(this->securityContexts.begin(), this->securityContexts.end(), type)
            == this->securityContexts.end()) {
            this->securityContexts.emplace_back(type);
        }
    }
}

auto RunContainerOptions::getSecurityContexts() const noexcept
  -> const std::vector<SecurityContextType> &
{
    return this->securityContexts;
}

auto RunContainerOptions::isDevicePassthruEnabled() const noexcept -> bool
{
    return this->devicePassthru;
}

auto RunContainerOptions::isPipewireSocketMountEnabled() const noexcept -> bool
{
    return this->enablePipewireSocketMount;
}

auto RunContainerOptions::isAtSpiSocketMountEnabled() const noexcept -> bool
{
    return this->enableAtSpiSocketMount;
}

auto RunContainerOptions::getDBusPolicy() const noexcept
  -> const std::optional<ResolvedDBusPolicy> &
{
    return this->dbusPolicy;
}

auto RunContainerOptions::isXdpDisabled() const noexcept -> bool
{
    return this->disableXdp;
}

auto RunContainerOptions::isPrivileged() const noexcept -> bool
{
    return this->privileged;
}

auto RunContainerOptions::shouldUsePrivilegedMode(uid_t uid) const noexcept -> bool
{
    return this->privileged || uid == 0;
}

ContainerBuilder::ContainerBuilder(ocppi::cli::CLI &cli)
    : cli(cli)
{
}

auto ContainerBuilder::bundleSuffixFor(ContainerMode mode) -> std::string
{
    switch (mode) {
    case ContainerMode::Init:
        return ".init";
    case ContainerMode::Build:
        return ".build";
    case ContainerMode::Run:
        return "";
    }

    return "";
}

auto ContainerBuilder::overlayReadOnlyFor(ContainerMode mode) -> bool
{
    switch (mode) {
    case ContainerMode::Init:
        return false;
    case ContainerMode::Build:
        return false;
    case ContainerMode::Run:
        return true;
    }

    return true;
}

auto ContainerBuilder::appCacheReadOnlyFor(ContainerMode mode) -> bool
{
    switch (mode) {
    case ContainerMode::Init:
        return false;
    case ContainerMode::Build:
        return false;
    case ContainerMode::Run:
        return true;
    }

    return true;
}

auto ContainerBuilder::createBuildContainer(runtime::RunContext &context,
                                            const BuilderContainerOptions &options) noexcept
  -> utils::error::Result<std::unique_ptr<Container>>
{
    LINGLONG_TRACE("create build container");

    auto prepared = this->prepareContainer(context, ContainerMode::Build, options.common);
    if (!prepared) {
        return LINGLONG_ERR(prepared);
    }

    auto res = this->configureBuildContainer(*prepared, options);
    if (!res) {
        return LINGLONG_ERR(res);
    }

    return this->finalizeContainer(*prepared);
}

auto ContainerBuilder::create(const linglong::generator::ContainerCfgBuilder &cfgBuilder,
                              std::unique_ptr<ContainerContext> context) noexcept
  -> utils::error::Result<std::unique_ptr<Container>>
{
    LINGLONG_TRACE("create container");

    auto config = cfgBuilder.getConfig();
    if (!context) {
        return LINGLONG_ERR("container context is null");
    }

    return std::make_unique<Container>(config, std::move(context), this->cli);
}

auto ContainerBuilder::prepareContainer(runtime::RunContext &context,
                                        ContainerMode mode,
                                        const CommonContainerOptions &options) noexcept
  -> utils::error::Result<PreparedContainer>
{
    LINGLONG_TRACE("prepare container");

    auto containerContext = ContainerContext::create(context,
                                                     ContainerContext::CreateOptions{
                                                       .bundleSuffix = bundleSuffixFor(mode),
                                                       .appCache = options.containerCachePath,
                                                     });
    if (!containerContext) {
        return LINGLONG_ERR("failed to create container context of " + context.getContainerId(),
                            containerContext);
    }

    PreparedContainer prepared{
        .runContext = &context,
        .context = std::move(*containerContext),
        .mode = mode,
    };

    auto res = context.fillContextCfg(prepared.cfgBuilder, prepared.context->getBundleDir());
    if (!res) {
        return LINGLONG_ERR(res);
    }

    if (!options.extraMounts.empty()) {
        prepared.cfgBuilder.addExtraMounts(options.extraMounts);
    }

    auto uid = getuid();
    auto gid = getgid();

    prepared.cfgBuilder.setAppId(prepared.runContext->getTargetID())
      .setBundlePath(prepared.context->getBundleDir())
      .addUIdMapping(uid, uid, 1)
      .addGIdMapping(gid, gid, 1)
      .bindDefault()
      .bindCgroup();

    if (const auto &appCache = prepared.context->getContainerCache(); appCache) {
        prepared.cfgBuilder.setAppCache(*appCache, appCacheReadOnlyFor(mode));
    }

    return prepared;
}

auto ContainerBuilder::finalizeContainer(PreparedContainer &prepared) noexcept
  -> utils::error::Result<std::unique_ptr<Container>>
{
    LINGLONG_TRACE("finalize container");

    auto buildErr = prepared.cfgBuilder.build();
    if (!buildErr) {
        return LINGLONG_ERR("build cfg error", buildErr);
    }

    // must be set after cfgBuilder.build()
    std::string triplet;
    bool useOverlayMode = true;
    bool needGenLdConf = false;
    if (prepared.mode == ContainerMode::Init) {
        auto targetLayer = prepared.runContext->getTargetLayer();
        if (!targetLayer) {
            return LINGLONG_ERR("target layer not found", targetLayer);
        }

        triplet = targetLayer->get().getReference().arch.getTriplet();
        needGenLdConf = true;
    } else if (prepared.mode == ContainerMode::Build) {
        triplet = package::Architecture::currentCPUArchitecture().getTriplet();
        useOverlayMode = false;
        needGenLdConf = true;
    }

    if (needGenLdConf) {
        auto genRes =
          prepared.context->genLdConf(prepared.cfgBuilder.ldConf(triplet), useOverlayMode);
        if (!genRes) {
            return LINGLONG_ERR("generate ld config", genRes);
        }
    }

    return this->create(prepared.cfgBuilder, std::move(prepared.context));
}

auto ContainerBuilder::configureBuildContainer(PreparedContainer &prepared,
                                               const BuilderContainerOptions &options) noexcept
  -> utils::error::Result<void>
{
    LINGLONG_TRACE("configure build container");

    prepared.cfgBuilder.setBasePath(options.basePath, false)
      .forwardDefaultEnv()
      .appendEnv("LINYAPS_INIT_SKIP_LOCK", "YES")
      .disableUserNamespace()
      .setCapabilities(buildContainerCaps)
      .enableLDConf();

    if (options.runtimePath) {
        prepared.cfgBuilder.setRuntimePath(*options.runtimePath, false);
    }

    if (!options.startContainerHooks.empty()) {
        prepared.cfgBuilder.setStartContainerHooks(options.startContainerHooks);
    }

    if (!options.masks.empty()) {
        prepared.cfgBuilder.addMask(options.masks);
    }

    if (options.isolateNetWork) {
        prepared.cfgBuilder.isolateNetWork();
    }

    auto res = normalizeContainerRootfs(options.basePath, prepared.runContext->getConfig());
    if (!res) {
        return LINGLONG_ERR(res);
    }

    return LINGLONG_OK;
}

auto ContainerBuilder::normalizeContainerRootfs(
  const std::filesystem::path &rootfs, const api::types::v1::RunContextConfig &config) noexcept
  -> utils::error::Result<void>
{
    LINGLONG_TRACE("normalize container rootfs");

    // these files may be created as symlink, remove them from rootfs to avoid create failure
    std::vector<std::filesystem::path> remove{
        "/etc/localtime",
        "/etc/resolv.conf",
    };

    for (const auto &r : remove) {
        std::error_code ec;
        auto resolved = detail::resolveRootfsPath(r, rootfs);
        if (!resolved) {
            return LINGLONG_ERR(
              fmt::format("normalization target {} escapes rootfs {}", r, rootfs));
        }
        const auto &target = *resolved;
        const auto targetStatus = std::filesystem::symlink_status(target, ec);
        if (ec == std::errc::no_such_file_or_directory || ec == std::errc::not_a_directory) {
            ec.clear();
        }
        if (!ec && std::filesystem::exists(targetStatus)) {
            std::filesystem::remove(target, ec);
            if (ec) {
                LogW("failed to remove {}: {}", target, ec.message());
            }
        }
    }

    // create symlink for timezone
    if (config.timezone && !config.timezone->empty()) {
        auto resolved = detail::resolveRootfsPath("/etc/localtime", rootfs);
        if (!resolved) {
            return LINGLONG_ERR(
              fmt::format("timezone path /etc/localtime escapes rootfs {}", rootfs));
        }
        const auto &localtimePath = *resolved;
        auto timezonePath = generator::ContainerCfgBuilder::zoneinfoMountPoint / *config.timezone;
        std::error_code ec;
        std::filesystem::create_symlink(timezonePath, localtimePath, ec);
        if (ec) {
            return LINGLONG_ERR(
              fmt::format("failed to create symlink {} -> {}", localtimePath, timezonePath),
              ec);
        }
    }

    auto ensureMountPoint = [&](const std::string &destination,
                                const std::string &srcType) -> utils::error::Result<void> {
        auto resolved = detail::resolveRootfsPath(destination, rootfs);
        if (!resolved) {
            return LINGLONG_ERR(
              fmt::format("mount destination {} is outside rootfs {}", destination, rootfs));
        }
        const auto &dest = *resolved;

        std::error_code ec;
        const auto destStatus = std::filesystem::symlink_status(dest, ec);
        const auto destIsSymlink = !ec && std::filesystem::is_symlink(destStatus);
        if (ec == std::errc::no_such_file_or_directory || ec == std::errc::not_a_directory) {
            ec.clear();
        }
        if (ec) {
            LogW("failed to inspect mount point {}: {}", dest, ec.message());
            return LINGLONG_OK;
        }

        // Mount targets must be real entries under rootfs. Even a valid symlink can redirect
        // the eventual mount operation outside the rootfs, so replace the leaf link itself.
        if (destIsSymlink) {
            std::filesystem::remove(dest, ec);
            if (ec) {
                return LINGLONG_ERR(fmt::format("failed to remove mount point symlink {}", dest),
                                    ec);
            }
        }

        const auto destExists = std::filesystem::exists(dest, ec);
        if (ec) {
            LogW("failed to inspect mount point {}: {}", dest, ec.message());
            return LINGLONG_OK;
        }

        if (destExists) {
            const auto destIsDirectory = std::filesystem::is_directory(dest, ec);
            if (!ec
                && ((srcType == "file" && !destIsDirectory)
                    || (srcType != "file" && destIsDirectory))) {
                return LINGLONG_OK;
            }

            ec.clear();
            std::filesystem::remove_all(dest, ec);
            if (ec) {
                LogW("failed to recreate mount point {}: {}", dest, ec.message());
                return LINGLONG_OK;
            }
        }
        if (srcType == "file") {
            std::filesystem::create_directories(dest.parent_path(), ec);
            if (ec) {
                LogW("failed to create directories for mount point {}: {}",
                     dest.parent_path(),
                     ec.message());
                return LINGLONG_OK;
            }
            std::ofstream(dest) << "";
        } else {
            std::filesystem::create_directories(dest, ec);
            if (ec) {
                LogW("failed to create mount point {}: {}", dest, ec.message());
            }
        }
        return LINGLONG_OK;
    };

    if (config.mounts) {
        for (const auto &m : *config.mounts) {
            if (!m.srcType) {
                continue;
            }
            auto ret = ensureMountPoint(m.destination, *m.srcType);
            if (!ret) {
                return ret;
            }
        }
    }

    if (config.hostDynamic) {
        for (const auto &state : *config.hostDynamic) {
            if (!state.srcType) {
                continue;
            }
            auto ret = ensureMountPoint(state.destination, *state.srcType);
            if (!ret) {
                return ret;
            }
        }
    }

    return LINGLONG_OK;
}

auto ContainerBuilder::configureInitContainer(PreparedContainer &prepared) noexcept
  -> utils::error::Result<void>
{
    LINGLONG_TRACE("configure init container");

    auto &runContext = *prepared.runContext;

    prepared.cfgBuilder.bindUserGroup()
      .bindXDGRuntime()
      .bindHostRoot()
      .forwardDefaultEnv()
      .appendEnv("LINYAPS_INIT_SKIP_LOCK", "YES");

    if (runContext.getConfig().overlayfs) {
        auto res = prepared.context->setupOverlayFS(runContext, true);
        if (!res) {
            return LINGLONG_ERR("setup overlayfs", res);
        }

        res = normalizeContainerRootfs(prepared.context->getBundleDir() / "rootfs",
                                       runContext.getConfig());
        if (!res) {
            return LINGLONG_ERR(res);
        }

        prepared.cfgBuilder.enableOverlayMode(prepared.context->getBundleDir() / "rootfs", false);
    }

    auto applyRes = runContext.setupCDIDevices(prepared.cfgBuilder);
    if (!applyRes) {
        return LINGLONG_ERR(applyRes);
    }

    return LINGLONG_OK;
}

auto ContainerBuilder::createInitContainer(runtime::RunContext &context,
                                           const CommonContainerOptions &options) noexcept
  -> utils::error::Result<std::unique_ptr<Container>>
{
    LINGLONG_TRACE("create init container");

    auto prepared = this->prepareContainer(context, ContainerMode::Init, options);
    if (!prepared) {
        return LINGLONG_ERR(prepared);
    }

    auto res = this->configureInitContainer(*prepared);
    if (!res) {
        return LINGLONG_ERR(res);
    }

    return this->finalizeContainer(*prepared);
}

auto ContainerBuilder::configureRunContainer(PreparedContainer &prepared,
                                             const RunContainerOptions &options) noexcept
  -> utils::error::Result<void>
{
    LINGLONG_TRACE("configure run container");

    auto *homeEnv = ::getenv("HOME");
    if (homeEnv == nullptr) {
        return LINGLONG_ERR("HOME is not set");
    }
    std::filesystem::path homePath{ homeEnv };

    prepared.cfgBuilder.setAnnotation(generator::ANNOTATION::LAST_PID, std::to_string(::getpid()))
      .bindUserGroup(true)
      .bindXDGRuntime()
      .bindRemovableStorageMounts()
      .bindHostRoot()
      .bindHome(homePath)
      .bindIPC()
      .forwardDefaultEnv();

    if (const auto &dbusPolicy = options.getDBusPolicy()) {
        auto upstreamAddress = [](const ResolvedDBusBusPolicy &busPolicy,
                                  const char *envName,
                                  std::string_view defaultAddress) -> std::string {
            if (!busPolicy.address.empty()) {
                return busPolicy.address;
            }
            if (const char *envValue = ::getenv(envName);
                envValue != nullptr && envValue[0] != '\0') {
                return envValue;
            }
            return std::string{ defaultAddress };
        };

        auto configureBus = [&](const ResolvedDBusBusPolicy &busPolicy,
                                generator::DBusBusMountOption &mountOption,
                                DBusBus busType,
                                const char *envName,
                                std::string_view defaultAddress) -> utils::error::Result<void> {
            const std::string_view label = busType == DBusBus::Session ? "session" : "system";
            auto upstream = upstreamAddress(busPolicy, envName, defaultAddress);
            auto hasGrants = [](const ResolvedDBusBusPolicy &policy) {
                return !policy.see.empty() || !policy.talk.empty() || !policy.own.empty()
                  || !policy.call.empty() || !policy.broadcast.empty();
            };

            if (!busPolicy.enabled) {
                mountOption.mode = generator::DBusBusMountMode::Direct;
                mountOption.address = upstream;
                return LINGLONG_OK;
            }

            if (busType == DBusBus::System && !hasGrants(busPolicy)) {
                mountOption.mode = generator::DBusBusMountMode::None;
                return LINGLONG_OK;
            }

            if (upstream.empty()) {
                if (busPolicy.strict) {
                    return LINGLONG_ERR(
                      fmt::format("D-Bus {} upstream address is empty, cannot start proxy in "
                                  "strict mode",
                                  label));
                }
                LogW("D-Bus {} upstream address is empty, skipping proxy", label);
                mountOption.mode = generator::DBusBusMountMode::None;
                return LINGLONG_OK;
            }

            auto unixPath = generator::findDBusUnixSocketPath(upstream);
            if (!unixPath) {
                if (busPolicy.strict) {
                    return LINGLONG_ERR(
                      fmt::format("no valid unix D-Bus socket found in address '{}' for {}, "
                                  "cannot start proxy in strict mode",
                                  upstream,
                                  label));
                }
                LogW("no valid unix D-Bus socket found in address '{}' for {}, skipping proxy",
                     upstream,
                     label);
                mountOption.mode = generator::DBusBusMountMode::None;
                return LINGLONG_OK;
            }

            const auto runtimeDir = common::xdg::getXDGRuntimeDir();
            const auto socketPath =
              dbusProxySocketPath(runtimeDir, prepared.runContext->getContainerId(), busType);
            if (std::string(socketPath).size() >= sizeof(sockaddr_un::sun_path)) {
                return LINGLONG_ERR(
                  fmt::format("D-Bus {} proxy socket path is too long ({} bytes): {}",
                              label,
                              std::string(socketPath).size(),
                              socketPath.string()));
            }

            DBusProxyStartOptions startOptions{
                .bus = busType,
                .policy = busPolicy,
                .containerID = prepared.runContext->getContainerId(),
                .runtimeDir = runtimeDir,
                .busAddress = "unix:path=" + unixPath->string(),
            };
            auto proxy = DBusProxy::start(startOptions);
            if (!proxy) {
                if (busPolicy.strict) {
                    return LINGLONG_ERR(fmt::format("failed to start D-Bus {} proxy", label),
                                        proxy);
                }
                LogW("failed to start D-Bus {} proxy: {}, falling back to direct bus",
                     label,
                     proxy.error());
                mountOption.mode = generator::DBusBusMountMode::Direct;
                mountOption.address = upstream;
                return LINGLONG_OK;
            }

            mountOption.mode = generator::DBusBusMountMode::Proxy;
            mountOption.proxySocket = (*proxy)->socketPath();
            prepared.context->addDBusProxy(std::move(*proxy));
            return LINGLONG_OK;
        };

        generator::DBusIPCMountOption ipcOption;
        auto dbusRes = configureBus(dbusPolicy->session,
                                    ipcOption.session,
                                    DBusBus::Session,
                                    "DBUS_SESSION_BUS_ADDRESS",
                                    "");
        if (!dbusRes) {
            return LINGLONG_ERR(dbusRes);
        }
        dbusRes = configureBus(dbusPolicy->system,
                               ipcOption.system,
                               DBusBus::System,
                               "DBUS_SYSTEM_BUS_ADDRESS",
                               "unix:path=/var/run/dbus/system_bus_socket");
        if (!dbusRes) {
            return LINGLONG_ERR(dbusRes);
        }
        prepared.cfgBuilder.enableDBusIPC(std::move(ipcOption));
    }

    if (!options.isXdpDisabled()) {
        auto docMountPoint = getXDPDocumentsMountPoint();
        if (docMountPoint) {
            prepared.cfgBuilder.enableXDP(generator::XdpOption{
              .docMountPoint = std::move(*docMountPoint),
            });
        } else {
            LogW("failed to get XDP Documents mount point: {}, skip XDP integration",
                 docMountPoint.error());
        }
    }
    if (options.isPipewireSocketMountEnabled()) {
        auto pwSocketPath = common::xdg::getXDGRuntimeDir() / "pipewire-0";
        prepared.cfgBuilder.enablePipewireSocketMount(
          generator::PipewireMountOption{ .hostSocketPath = std::move(pwSocketPath) });
    }
    if (options.isAtSpiSocketMountEnabled()) {
        auto atSpiSocketPath = common::xdg::getXDGRuntimeDir() / "at-spi" / "bus_0";
        prepared.cfgBuilder.enableAtSpiSocketMount(
          generator::AtSpiMountOption{ .hostSocketPath = std::move(atSpiSocketPath) });
    }

    if (options.isDevicePassthruEnabled()) {
        prepared.cfgBuilder.bindDev(true);
    } else {
        prepared.cfgBuilder.bindDevNode();
    }

    std::error_code ec;
    auto socketDir = prepared.context->getBundleDir() / "init";
    std::filesystem::create_directories(socketDir, ec);
    if (ec) {
        return LINGLONG_ERR("failed to create init socket directory", ec);
    }

    prepared.cfgBuilder.addExtraMount(
      ocppi::runtime::config::types::Mount{ .destination = "/run/linglong/init",
                                            .options = std::vector<std::string>{ "bind" },
                                            .source = socketDir.string(),
                                            .type = "bind" });

    if (!options.getEnv().empty()) {
        prepared.cfgBuilder.appendEnv(options.getEnv());
    }

    const auto uid = getuid();
    std::vector<std::string> capabilities;
    if (options.shouldUsePrivilegedMode(uid)) {
        if (uid != 0) {
            return LINGLONG_ERR("privileged mode requires running as root");
        }

        LogI("uid {} enables privileged run mode (explicit: {})", uid, options.isPrivileged());
        prepared.cfgBuilder.disableUserNamespace();
        capabilities = { "CAP_CHOWN",    "CAP_DAC_OVERRIDE",     "CAP_FOWNER",     "CAP_FSETID",
                         "CAP_KILL",     "CAP_NET_BIND_SERVICE", "CAP_SETFCAP",    "CAP_SETGID",
                         "CAP_SETPCAP",  "CAP_SETUID",           "CAP_SYS_CHROOT", "CAP_NET_RAW",
                         "CAP_NET_ADMIN" };
    }

    const auto &extraCapabilities = options.getCapabilities();
    capabilities.insert(capabilities.end(), extraCapabilities.begin(), extraCapabilities.end());
    prepared.cfgBuilder.setCapabilities(std::move(capabilities));

    auto &runContext = *prepared.runContext;
    for (const auto &type : options.getSecurityContexts()) {
        auto manager = getSecurityContextManager(type);
        if (!manager) {
            auto msg = "failed to get security context manager: " + fromType(type);
            return LINGLONG_ERR(msg.c_str());
        }

        auto securityContext = manager->createSecurityContext(runContext, *prepared.context);
        if (!securityContext) {
            auto msg = "failed to create security context: " + fromType(type);
            return LINGLONG_ERR(msg.c_str());
        }

        auto res = (*securityContext)->apply(prepared.cfgBuilder);
        if (!res) {
            auto msg = "failed to apply security context: " + fromType(type);
            return LINGLONG_ERR(msg.c_str(), res);
        }

        prepared.context->addSecurityContext(std::move(*securityContext));
    }

    if (runContext.getConfig().overlayfs) {
        auto res = prepared.context->setupOverlayFS(runContext, false);
        if (!res) {
            return LINGLONG_ERR("setup overlayfs", res);
        }
        prepared.cfgBuilder.enableOverlayMode(prepared.context->getBundleDir() / "rootfs", true);
    }

    auto applyRes = runContext.setupCDIDevices(prepared.cfgBuilder, false);
    if (!applyRes) {
        return LINGLONG_ERR(applyRes);
    }

    auto addExtraMounts = [&prepared](const auto &mounts) {
        if (!mounts) {
            return;
        }

        for (const auto &m : *mounts) {
            ocppi::runtime::config::types::Mount ociMount{
                .destination = m.destination,
                .gidMappings = {},
                .options = m.options,
                .source = m.source,
                .type = m.type,
                .uidMappings = {},
            };
            prepared.cfgBuilder.addExtraMount(ociMount);
        }
    };

    const auto &config = runContext.getConfig();
    addExtraMounts(config.hostDynamic);
    addExtraMounts(config.mounts);

    return LINGLONG_OK;
}

auto ContainerBuilder::createRunContainer(runtime::RunContext &context,
                                          const RunContainerOptions &options) noexcept
  -> utils::error::Result<std::unique_ptr<Container>>
{
    LINGLONG_TRACE("create run container");

    auto prepared = this->prepareContainer(context, ContainerMode::Run, options.common);
    if (!prepared) {
        return LINGLONG_ERR(prepared);
    }

    if (!options.lockName.empty()) {
        const auto lockPath = prepared->context->getBundleDir() / options.lockName;
        prepared->cfgBuilder.addExtraMount(ocppi::runtime::config::types::Mount{
          .destination = common::dir::containerLockPath,
          .options = std::vector<std::string>{ "bind" },
          .source = lockPath.string(),
          .type = "bind",
        });
    }

    auto res = this->configureRunContainer(*prepared, options);
    if (!res) {
        return LINGLONG_ERR(res);
    }

    return this->finalizeContainer(*prepared);
}

} // namespace linglong::runtime
