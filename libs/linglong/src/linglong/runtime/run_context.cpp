/* SPDX-FileCopyrightText: 2025 - 2026 UnionTech Software Technology Co., Ltd.  + *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#include "linglong/runtime/run_context.h"

#include "linglong/builder/project_lock.h"
#include "linglong/cdi/cdi.h"
#include "linglong/cli/cli.h"
#include "linglong/common/constants.h"
#include "linglong/common/display.h"
#include "linglong/common/strings.h"
#include "linglong/extension/extension.h"
#include "linglong/oci-cfg-generators/container_cfg_builder.h"
#include "linglong/runtime/container_builder.h"
#include "linglong/utils/log/log.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <map>
#include <utility>

namespace linglong::runtime {

namespace {

constexpr const char *runContextConfigVersion = "1";

api::types::v1::ExtensionDefine manualExtension(const std::string &id, const std::string &version)
{
    return { .directory = generator::ContainerCfgBuilder::extensionMountPoint(id).string(),
             .name = id,
             .version = version };
}

void ensureMountSrcType(std::vector<api::types::v1::Mount> &mounts)
{
    for (auto &m : mounts) {
        if (m.srcType && !m.srcType->empty()) {
            continue;
        }
        std::error_code ec;
        auto srcPath = std::filesystem::path(m.source);
        if (!std::filesystem::exists(srcPath, ec)) {
            m.srcType = std::nullopt;
        } else if (std::filesystem::is_directory(srcPath, ec)) {
            m.srcType = "dir";
        } else {
            m.srcType = "file";
        }
    }
}

std::optional<std::string> timezoneFromPath(const std::filesystem::path &path,
                                            const std::filesystem::path &zoneinfoRoot)
{
    auto normalizedPath = path.lexically_normal();
    auto normalizedRoot = zoneinfoRoot.lexically_normal();
    auto relative = normalizedPath.lexically_relative(normalizedRoot);
    if (relative.empty() || relative == "."
        || linglong::common::strings::starts_with(relative.string(), "..")) {
        return std::nullopt;
    }

    return relative.string();
}

} // namespace

RunContext::~RunContext() = default;

auto ResolveOptions::applyRuntimeConfig(const api::types::v1::RuntimeConfigure &runtimeConfig)
  -> utils::error::Result<void>
{
    LINGLONG_TRACE("apply runtime config to resolve options");

    if (runtimeConfig.overlayfs) {
        auto mode = utils::overlayModeFromString(*runtimeConfig.overlayfs);
        if (!mode) {
            return LINGLONG_ERR(mode);
        }
        overlayMode = *mode;
    }
    if (runtimeConfig.extDefs) {
        this->externalExtensionDefs = *runtimeConfig.extDefs;
    }
    if (runtimeConfig.mounts) {
        this->mounts = *runtimeConfig.mounts;
    }
    return LINGLONG_OK;
}

auto ResolveOptions::applyCliRunOptions(const cli::RunOptions &options)
  -> utils::error::Result<void>
{
    LINGLONG_TRACE("apply cli run options to resolve options");

    this->baseRef = options.base;
    this->runtimeRef = options.runtime;
    if (!options.extensions.empty()) {
        this->extensionRefs = options.extensions;
    }
    this->instance = options.instance;
    return LINGLONG_OK;
}

auto ResolveOptions::applyOptions(
  const std::optional<api::types::v1::RuntimeConfigure> &runtimeConfig,
  const cli::RunOptions &options) -> utils::error::Result<void>
{
    LINGLONG_TRACE("apply runtime config and CLI options");

    if (runtimeConfig) {
        auto applied = this->applyRuntimeConfig(*runtimeConfig);
        if (!applied) {
            return LINGLONG_ERR(applied);
        }
    }
    return this->applyCliRunOptions(options);
}

utils::error::Result<void> RunContext::resolve(const linglong::package::Reference &runnable,
                                               const ResolveOptions &opts)
{
    LINGLONG_TRACE("resolve RunContext from runnable " + runnable.toString());

    Layers resolved;

    std::optional<std::vector<std::string>> excluded;
    if (opts.depsExcludeDev) {
        excluded = std::vector<std::string>{ "develop" };
    }

    auto view = repo.getDefaultView(runnable);
    if (view.empty()) {
        return LINGLONG_ERR("no primary module in view: " + runnable.toString());
    }
    const auto &kind = view.front().info.kind;
    const bool isApp = kind == "app";
    std::optional<std::vector<std::string>> include;
    if (isApp) {
        if (opts.appModules && !opts.appModules->empty()) {
            include = opts.appModules;
        }
    } else if (kind != "runtime" && kind != "base") {
        return LINGLONG_ERR(fmt::format("kind {} is not runnable", kind));
    }
    auto layer = ResolvedLayer::fromView(runnable,
                                         repo,
                                         std::move(view),
                                         include,
                                         isApp ? std::nullopt : excluded);
    if (!layer) {
        return LINGLONG_ERR(layer);
    }

    auto info = layer->getPrimaryItem().info;
    const auto dependencyArch = opts.defaultDependencyArch.value_or(runnable.arch);
    targetId = info.id;
    if (info.kind == "base") {
        resolved.base = std::move(layer).value();
    } else if (info.kind == "app") {
        resolved.app = std::move(layer).value();
        auto runtime = opts.runtimeRef.value_or(info.runtime.value_or(""));
        if (!runtime.empty()) {
            auto runtimeFuzzyRef = package::FuzzyReference::parse(runtime);
            if (!runtimeFuzzyRef) {
                return LINGLONG_ERR(runtimeFuzzyRef);
            }

            auto ref = repo.resolveLocal(runtimeFuzzyRef->withFallbackArch(dependencyArch),
                                         repo::LocalResolvePolicy::Requirement);
            if (!ref) {
                return LINGLONG_ERR("ref doesn't exist " + runtimeFuzzyRef->toString());
            }
            auto res = ResolvedLayer::create(std::move(*ref), repo, std::nullopt, excluded);
            if (!res) {
                return LINGLONG_ERR(res);
            }
            resolved.runtime = std::move(res).value();
        }
    } else {
        resolved.runtime = std::move(layer).value();
    }

    // base layer must be resolved for all kinds
    if (!resolved.base) {
        auto baseRef = opts.baseRef.value_or(info.base);
        auto baseFuzzyRef = package::FuzzyReference::parse(baseRef);
        if (!baseFuzzyRef) {
            return LINGLONG_ERR(baseFuzzyRef);
        }

        auto ref = repo.resolveLocal(baseFuzzyRef->withFallbackArch(dependencyArch),
                                     repo::LocalResolvePolicy::Requirement);
        if (!ref) {
            return LINGLONG_ERR(ref);
        }
        auto res = ResolvedLayer::create(std::move(*ref), repo, std::nullopt, excluded);
        if (!res) {
            return LINGLONG_ERR(res);
        }
        resolved.base = std::move(res).value();
    }

    for (const auto *target : { &resolved.base, &resolved.runtime, &resolved.app }) {
        if (!*target) {
            continue;
        }
        const auto &info = (*target)->getPrimaryItem().info;
        if (info.extensions) {
            auto result = resolveExtensions(**target, *info.extensions, resolved.extensions, true);
            if (!result) {
                return LINGLONG_ERR(result);
            }
        }
        auto defs = matchedExtensionDefines((*target)->getReference(), opts.externalExtensionDefs);
        auto result = resolveExtensions(**target, defs, resolved.extensions, true);
        if (!result) {
            return LINGLONG_ERR(result);
        }
    }

    // 手动解析多个扩展
    if (opts.extensionRefs && !opts.extensionRefs->empty()) {
        ResolvedLayer *targetLayer = nullptr;
        if (resolved.app) {
            targetLayer = &*resolved.app;
        } else if (resolved.runtime) {
            targetLayer = &*resolved.runtime;
        } else {
            targetLayer = &*resolved.base;
        }

        for (const auto &ref : *opts.extensionRefs) {
            auto fuzzy = package::FuzzyReference::parse(ref);
            if (!fuzzy) {
                return LINGLONG_ERR("failed to parse extension ref", fuzzy);
            }
            auto def = manualExtension(fuzzy->id, fuzzy->version.value_or(""));
            def.channel = fuzzy->channel;
            auto result =
              resolveExtensions(*targetLayer, { def }, resolved.extensions, false, fuzzy->arch);
            if (!result) {
                return LINGLONG_ERR(result);
            }
        }
    }

    if (opts.resolveRuntimeEnvironment) {
        auto mode = selectOverlayMode(opts.overlayMode);
        if (!mode) {
            return LINGLONG_ERR("failed to resolve overlayfs mode", mode);
        }
        contextCfg.overlayfs = std::string(utils::overlayModeToString(*mode));

        auto timezoneRet = resolveTimeZone();
        if (!timezoneRet) {
            return LINGLONG_ERR("failed to resolve timezone", timezoneRet);
        }

        auto networkConfRet = resolveNetworkConf();
        if (!networkConfRet) {
            return LINGLONG_ERR("failed to resolve network configuration", networkConfRet);
        }

        resolveHostDynamic();
    }

    if (opts.cdiDevices) {
        contextCfg.cdiDevices = opts.cdiDevices.value();
    }
    contextCfg.instance = opts.instance;

    if (opts.mounts) {
        contextCfg.mounts = *opts.mounts;
        ensureMountSrcType(*contextCfg.mounts);
    }

    return finishResolve(std::move(resolved));
}

utils::error::Result<void> RunContext::resolve(const api::types::v1::BuilderProject &target,
                                               const std::filesystem::path &buildOutput,
                                               const api::types::v1::BuilderProjectLock &lock)
{
    LINGLONG_TRACE("resolve RunContext from builder project " + target.package.id);

    Layers resolved;

    auto targetRef = package::Reference::fromBuilderProject(target);
    if (!targetRef) {
        return LINGLONG_ERR(targetRef);
    }
    targetId = target.package.id;

    if (target.package.kind == "extension") {
        resolved.extensionOutput = buildOutput;
    } else if (target.package.kind == "app") {
        resolved.appOutput = buildOutput;
    } else if (target.package.kind == "runtime") {
        resolved.runtimeOutput = buildOutput;
    } else {
        return LINGLONG_ERR("can't resolve run context from package kind " + target.package.kind);
    }

    const auto base =
      std::find_if(lock.dependencies.begin(), lock.dependencies.end(), [](const auto &entry) {
          return entry.type == "base";
      });
    if (base == lock.dependencies.end()) {
        return LINGLONG_ERR("project lock base dependency is missing");
    }

    const auto runtime =
      std::find_if(lock.dependencies.begin(), lock.dependencies.end(), [](const auto &entry) {
          return entry.type == "runtime";
      });
    if (runtime != lock.dependencies.end()) {
        auto ref = builder::lockedDependencyReference(*runtime);
        if (!ref) {
            return LINGLONG_ERR("invalid locked runtime reference", ref);
        }

        auto res = ResolvedLayer::create(std::move(*ref), repo, runtime->resolved.modules);
        if (!res) {
            return LINGLONG_ERR(res);
        }
        resolved.runtime = std::move(res).value();
    }

    auto ref = builder::lockedDependencyReference(*base);
    if (!ref) {
        return LINGLONG_ERR("invalid locked base reference", ref);
    }

    auto res = ResolvedLayer::create(std::move(*ref), repo, base->resolved.modules);
    if (!res) {
        return LINGLONG_ERR(res);
    }
    resolved.base = std::move(res).value();

    auto timezoneRet = resolveTimeZone();
    if (!timezoneRet) {
        return LINGLONG_ERR("failed to resolve timezone", timezoneRet);
    }

    auto networkConfRet = resolveNetworkConf();
    if (!networkConfRet) {
        return LINGLONG_ERR("failed to resolve network configuration", networkConfRet);
    }

    // Build containers must not carry host runtime mounts. Reset any value left by a
    // previous resolve; leaving hostDynamic unset also keeps normalizeContainerRootfs
    // from pre-creating host-only mount points.
    contextCfg.hostDynamic.reset();

    return finishResolve(std::move(resolved));
}

utils::error::Result<void> RunContext::resolve(const api::types::v1::RunContextConfig &config)
{
    LINGLONG_TRACE("resolve RunContext from config");

    Layers resolved;

    if (config.version != runContextConfigVersion) {
        return LINGLONG_ERR(fmt::format("run context config version mismatch: config version {}, "
                                        "expected version {}",
                                        config.version,
                                        runContextConfigVersion));
    }

    if (!config.modules) {
        return LINGLONG_ERR("run context config is missing recorded modules");
    }

    // Init and Run must use the same backend, even across mount namespaces.
    if (!config.overlayfs) {
        return LINGLONG_ERR("run context config is missing overlayfs");
    }
    auto mode = utils::overlayModeFromString(*config.overlayfs);
    if (!mode) {
        return LINGLONG_ERR(mode);
    }
    if (*mode == utils::OverlayMode::Auto) {
        return LINGLONG_ERR("run context requires a resolved overlayfs backend");
    }

    auto createLayer = [this,
                        &config](const std::string &refStr) -> utils::error::Result<ResolvedLayer> {
        LINGLONG_TRACE("create runtime layer");
        if (refStr.empty()) {
            return LINGLONG_ERR("reference is empty");
        }

        auto ref = package::Reference::parse(refStr);
        if (!ref) {
            return LINGLONG_ERR(ref);
        }

        const auto found = config.modules->find(ref->toString());
        if (found == config.modules->end()) {
            return LINGLONG_ERR("missing recorded modules for " + ref->toString());
        }

        return ResolvedLayer::restore(std::move(*ref), repo, found->second);
    };
    auto findTargetLayer = [&](const std::string &targetRefStr)
      -> utils::error::Result<std::reference_wrapper<ResolvedLayer>> {
        LINGLONG_TRACE("find target layer");

        auto fuzzyRef = package::FuzzyReference::parse(targetRefStr);
        if (!fuzzyRef) {
            return LINGLONG_ERR("failed to parse target layer reference", fuzzyRef);
        }

        auto matches = [&fuzzyRef](ResolvedLayer &layer) {
            const auto &ref = layer.getReference();
            if (fuzzyRef->id != ref.id) {
                return false;
            }
            if (fuzzyRef->channel && *fuzzyRef->channel != ref.channel) {
                return false;
            }
            if (fuzzyRef->version && !ref.version.semanticMatch(*fuzzyRef->version)) {
                return false;
            }
            if (fuzzyRef->arch && *fuzzyRef->arch != ref.arch) {
                return false;
            }

            return true;
        };

        if (resolved.app && matches(*resolved.app)) {
            return std::ref(*resolved.app);
        }
        if (resolved.runtime && matches(*resolved.runtime)) {
            return std::ref(*resolved.runtime);
        }
        if (resolved.base && matches(*resolved.base)) {
            return std::ref(*resolved.base);
        }

        return LINGLONG_ERR(fmt::format("target layer not found: {}", targetRefStr));
    };

    if (config.base && !config.base->empty()) {
        auto result = createLayer(*config.base);
        if (!result) {
            return LINGLONG_ERR("failed to create base layer", result);
        }

        resolved.base = std::move(result).value();
    }

    if (config.runtime && !config.runtime->empty()) {
        auto result = createLayer(*config.runtime);
        if (!result) {
            return LINGLONG_ERR("failed to create runtime layer", result);
        }

        resolved.runtime = std::move(result).value();
    }

    if (config.app && !config.app->empty()) {
        auto result = createLayer(*config.app);
        if (!result) {
            return LINGLONG_ERR("failed to create app layer", result);
        }

        resolved.app = std::move(result).value();
    }

    if (resolved.app) {
        targetId = resolved.app->getReference().id;
    } else if (resolved.runtime) {
        targetId = resolved.runtime->getReference().id;
    } else if (resolved.base) {
        targetId = resolved.base->getReference().id;
    }

    if (!resolved.base) {
        return LINGLONG_ERR("base layer is required");
    }

    if (config.extensions && !config.extensions->empty()) {
        for (const auto &[targetRefStr, extensionRefs] : *config.extensions) {
            auto targetLayer = findTargetLayer(targetRefStr);
            if (!targetLayer) {
                return LINGLONG_ERR(targetLayer);
            }

            for (const auto &extensionRefStr : extensionRefs) {
                auto result = createLayer(extensionRefStr);
                if (!result) {
                    return LINGLONG_ERR("failed to create extension layer", result);
                }

                auto &extLayer = *result;
                if (extLayer.getPrimaryItem().info.kind != "extension") {
                    return LINGLONG_ERR(
                      fmt::format("invalid extension kind in config.extensions: {}",
                                  extensionRefStr));
                }

                api::types::v1::ExtensionDefine extDef;
                const auto &targetInfo = targetLayer->get().getPrimaryItem().info;
                const auto *matchedDef = [&]() -> const api::types::v1::ExtensionDefine * {
                    if (!targetInfo.extensions) {
                        return nullptr;
                    }
                    for (const auto &def : *targetInfo.extensions) {
                        std::string name = def.name;
                        auto ext = extension::ExtensionFactory::makeExtension(name);
                        if (ext->shouldEnable(name) && name == extLayer.getReference().id
                            && def.channel.value_or(common::default_channel)
                              == extLayer.getReference().channel) {
                            return &def;
                        }
                    }
                    return nullptr;
                }();

                if (matchedDef) {
                    extDef = *matchedDef;
                } else {
                    LogW("extension {} not found in target layer {}'s extensions, "
                         "using manual extension define",
                         extLayer.getReference().toString(),
                         targetLayer->get().getReference().toString());
                    const auto &ref = extLayer.getReference();
                    extDef = manualExtension(ref.id, ref.version.toString());
                    extDef.channel = ref.channel;
                }

                extLayer.setExtensionInfo(LayerExtensionInfo{
                  .extensionInfo = std::move(extDef),
                  .forRef = targetRefStr,
                });
                resolved.extensions.push_back(std::move(extLayer));
            }
        }
    }

    if (config.cdiDevices) {
        contextCfg.cdiDevices = config.cdiDevices.value();
    }

    contextCfg.overlayfs = config.overlayfs;
    contextCfg.resolvConf = config.resolvConf;
    contextCfg.timezone = config.timezone;
    contextCfg.instance = config.instance;
    contextCfg.hostDynamic = config.hostDynamic;
    contextCfg.mounts = config.mounts;
    contextCfg.version = runContextConfigVersion;

    return finishResolve(std::move(resolved));
}

utils::error::Result<void> RunContext::setupCDIDevices(generator::ContainerCfgBuilder &builder,
                                                       bool applyHooks) const
{
    LINGLONG_TRACE("setup CDI devices");

    if (!contextCfg.cdiDevices) {
        return LINGLONG_OK;
    }

    for (const auto &device : *contextCfg.cdiDevices) {
        auto edits = cdi::getCDIDeviceEdits(device);
        if (!edits) {
            return LINGLONG_ERR(
              fmt::format("failed to resolve CDI device edits {}={}", device.kind, device.name),
              edits);
        }

        auto containerEdits = *edits;
        if (!applyHooks) {
            containerEdits.hooks = std::nullopt;
        }

        auto applyRes = builder.applyCDIPatch(containerEdits);
        if (!applyRes) {
            return LINGLONG_ERR("apply CDI device edits", applyRes);
        }
    }

    return LINGLONG_OK;
}

utils::error::Result<void> RunContext::finishResolve(Layers resolved)
{
    LINGLONG_TRACE("finish run context");

    auto resolvedEnvironment = environment;
    auto resolvedConfig = contextCfg;
    for (auto &ext : resolved.extensions) {
        const auto &extensionOf = ext.getExtensionInfo();
        if (!extensionOf) {
            LogW("failed getExtensionInfo, skip");
            continue;
        }

        const auto &extensionDefine = extensionOf->extensionInfo;
        const auto &extInfo = ext.getPrimaryItem().info;
        if (!extInfo.extImpl) {
            LogW("no ext_impl found for {}", ext.getReference().toString());
            continue;
        }
        const auto &extImpl = *extInfo.extImpl;
        if (!extImpl.env) {
            continue;
        }
        for (const auto &env : *extImpl.env) {
            // if allowEnv is not defined, all envs are allowed
            std::string defaultValue;
            if (extensionDefine.allowEnv) {
                const auto &allowEnv = *extensionDefine.allowEnv;
                auto allowed = allowEnv.find(env.first);
                if (allowed == allowEnv.end()) {
                    LogW("env {} not allowed in {}", env.first, ext.getReference().toString());
                    continue;
                }
                defaultValue = allowed->second;
            }

            std::string res = common::strings::replaceSubstring(
              env.second,
              "$PREFIX",
              generator::ContainerCfgBuilder::extensionMountPoint(ext.getReference().id).string());
            auto &value = resolvedEnvironment[env.first];
            if (value.empty()) {
                value = defaultValue;
            }
            // If $ORIGIN is unset and the default value is empty, the environment variable
            // may become ":NEW_VALUE" or "NEW_VALUE:". We cannot remove the leading/trailing
            // colon because the value might represent a non-path element (e.g., a delimiter)
            res = common::strings::replaceSubstring(res, "$ORIGIN", value);

            value = res;
            LogD("environment[{}]={}", env.first, res);
        }
    }

    resolvedConfig.base = resolved.base->getReference().toString();
    resolvedConfig.runtime = resolved.runtime
      ? std::make_optional(resolved.runtime->getReference().toString())
      : std::nullopt;
    resolvedConfig.app =
      resolved.app ? std::make_optional(resolved.app->getReference().toString()) : std::nullopt;

    resolvedConfig.version = runContextConfigVersion;
    resolvedConfig.extensions = std::map<std::string, std::vector<std::string>>{};
    for (const auto &extension : resolved.extensions) {
        const auto &extInfo = extension.getExtensionInfo();
        if (extInfo) {
            auto forRef = extInfo->forRef;
            auto extRef = extension.getReference().toString();

            if (resolvedConfig.extensions->find(forRef) == resolvedConfig.extensions->end()) {
                (*resolvedConfig.extensions)[forRef] = std::vector<std::string>{};
            }
            (*resolvedConfig.extensions)[forRef].push_back(extRef);
        }
    }

    std::map<std::string, std::map<std::string, std::string>> modules;
    auto recordModules = [&](const ResolvedLayer &layer) -> bool {
        const auto [it, inserted] =
          modules.emplace(layer.getReference().toString(), layer.getModules());
        return inserted || it->second == layer.getModules();
    };
    for (const auto *layer : { &resolved.base, &resolved.runtime, &resolved.app }) {
        if (*layer && !recordModules(**layer)) {
            return LINGLONG_ERR("one reference resolved to different module views");
        }
    }
    for (const auto &layer : resolved.extensions) {
        if (!recordModules(layer)) {
            return LINGLONG_ERR("one reference resolved to different extension views");
        }
    }
    resolvedConfig.modules = std::move(modules);
    auto resolvedID = runtime::genContainerID(resolvedConfig);

    layers = std::move(resolved);
    environment = std::move(resolvedEnvironment);
    contextCfg = std::move(resolvedConfig);
    containerID = std::move(resolvedID);
    return LINGLONG_OK;
}

auto RunContext::selectOverlayMode(utils::OverlayMode requestedMode) const
  -> utils::error::Result<utils::OverlayMode>
{
    return utils::OverlayFS::resolveMode(requestedMode);
}

utils::error::Result<void> RunContext::resolveNetworkConf()
{
    LINGLONG_TRACE("resolve network configuration");

    const std::filesystem::path path{ "/etc/resolv.conf" };
    std::error_code ec;
    auto status = std::filesystem::symlink_status(path, ec);
    if (ec) {
        if (ec == std::errc::no_such_file_or_directory) {
            contextCfg.resolvConf = std::nullopt;
            return LINGLONG_OK;
        }
        return LINGLONG_ERR(fmt::format("failed to get status of {}", path), ec);
    }

    if (!std::filesystem::exists(status)) {
        contextCfg.resolvConf = std::nullopt;
        return LINGLONG_OK;
    }

    if (std::filesystem::is_symlink(status)) {
        auto target = std::filesystem::canonical(path, ec);
        if (ec) {
            if (ec == std::errc::no_such_file_or_directory) {
                contextCfg.resolvConf = std::nullopt;
                return LINGLONG_OK;
            }
            return LINGLONG_ERR(fmt::format("failed to resolve symlink {}", path), ec);
        }
        contextCfg.resolvConf = target.string();
        return LINGLONG_OK;
    }

    contextCfg.resolvConf = path.string();
    return LINGLONG_OK;
}

utils::error::Result<void> RunContext::resolveTimeZone()
{
    LINGLONG_TRACE("resolve timezone");

    auto *tzdirEnv = std::getenv("TZDIR");
    auto zoneinfoRoot = (tzdirEnv != nullptr && tzdirEnv[0] != '\0')
      ? std::filesystem::path(tzdirEnv)
      : std::filesystem::path("/usr/share/zoneinfo");

    auto localtimePath = std::filesystem::path("/etc/localtime");
    std::error_code ec;
    auto localtimeStatus = std::filesystem::symlink_status(localtimePath, ec);
    if (ec) {
        if (ec == std::errc::no_such_file_or_directory) {
            contextCfg.timezone = "UTC";
            return LINGLONG_OK;
        }
        return LINGLONG_ERR(fmt::format("failed to get status of {}", localtimePath), ec);
    }

    if (!std::filesystem::exists(localtimeStatus)) {
        contextCfg.timezone = "UTC";
        return LINGLONG_OK;
    }

    if (!std::filesystem::is_symlink(localtimeStatus)) {
        contextCfg.timezone = "";
        return LINGLONG_OK;
    }

    auto targetPath = std::filesystem::read_symlink(localtimePath, ec);
    if (ec) {
        return LINGLONG_ERR(fmt::format("failed to read symlink {}", localtimePath), ec);
    }
    targetPath = std::filesystem::absolute(localtimePath.parent_path() / targetPath, ec);
    if (ec) {
        return LINGLONG_ERR(fmt::format("failed to get absolute path of {}", localtimePath), ec);
    }

    auto timezone = timezoneFromPath(targetPath, zoneinfoRoot);
    if (!timezone) {
        auto canonicalPath = std::filesystem::weakly_canonical(targetPath, ec);
        if (ec) {
            return LINGLONG_ERR(fmt::format("failed to canonicalize {}", targetPath), ec);
        }
        timezone = timezoneFromPath(canonicalPath, zoneinfoRoot);
    }

    if (timezone) {
        contextCfg.timezone = std::move(*timezone);
    }

    return LINGLONG_OK;
}

void RunContext::resolveHostDynamic()
{
    LINGLONG_TRACE("resolve host dynamic paths");

    struct HostDynamicEntry
    {
        const char *path;
        bool readOnly = true;
    };

    // Default host paths mounted into the container; kept local because
    // resolveHostDynamic() is the only consumer of this table.
    constexpr std::array<HostDynamicEntry, 7> hostDynamicPaths{ {
      { "/etc/machine-id" },
      // FIXME: support for host /etc/ssl, ref https://github.com/p11-glue/p11-kit
      { "/usr/lib/locale" },
      { "/usr/share/fonts" },
      { "/usr/share/icons" },
      { "/usr/share/themes" },
      { "/var/cache/fontconfig" },
      { "/usr/local/share/fonts" },
    } };

    std::vector<api::types::v1::Mount> hostDynamic;
    hostDynamic.reserve(hostDynamicPaths.size());
    for (const auto &entry : hostDynamicPaths) {
        hostDynamic.emplace_back(api::types::v1::Mount{
          .destination = entry.path,
          .options = std::vector<std::string>{ "rbind", entry.readOnly ? "ro" : "rw", "rslave" },
          .source = entry.path,
          .srcType = std::nullopt,
          .type = "bind",
        });
    }

    ensureMountSrcType(hostDynamic);
    hostDynamic.erase(std::remove_if(hostDynamic.begin(),
                                     hostDynamic.end(),
                                     [](const auto &mount) {
                                         return !mount.srcType;
                                     }),
                      hostDynamic.end());

    if (hostDynamic.empty()) {
        contextCfg.hostDynamic.reset();
        return;
    }
    contextCfg.hostDynamic = std::move(hostDynamic);
}

utils::error::Result<void>
RunContext::resolveExtensions(const ResolvedLayer &targetLayer,
                              const std::vector<api::types::v1::ExtensionDefine> &extDefs,
                              std::list<ResolvedLayer> &extensions,
                              bool skipOnNotFound,
                              const std::optional<package::Architecture> &arch)
{
    LINGLONG_TRACE("resolve extensions");

    for (const auto &extDef : extDefs) {
        LogD("handle extensions: {}", extDef.name);
        LogD("version: {}", extDef.version);
        LogD("directory: {}", extDef.directory);
        if (extDef.allowEnv) {
            for (const auto &allowEnv : *extDef.allowEnv) {
                LogD("allowEnv: {}:{}", allowEnv.first, allowEnv.second);
            }
        }

        std::string name = extDef.name;
        auto ext = extension::ExtensionFactory::makeExtension(name);
        if (!ext->shouldEnable(name)) {
            continue;
        }

        std::optional<std::string> version;
        if (!extDef.version.empty()) {
            version = extDef.version;
        }
        auto fuzzyRef =
          package::FuzzyReference::create(extDef.channel,
                                          name,
                                          version,
                                          arch.value_or(targetLayer.getReference().arch));
        if (!fuzzyRef) {
            return LINGLONG_ERR("invalid extension reference", fuzzyRef);
        }
        auto ref = repo.resolveLocal(*fuzzyRef, repo::LocalResolvePolicy::Requirement);
        if (!ref) {
            LogD("extension is not installed: {}", fuzzyRef->toString());
            if (skipOnNotFound) {
                continue;
            }
            return LINGLONG_ERR("extension is not installed", ref);
        }

        auto layer = ResolvedLayer::create(*ref, repo);
        if (!layer) {
            if (skipOnNotFound) {
                LogW("skip unavailable extension {}: {}", ref->toString(), layer.error());
                continue;
            }
            return LINGLONG_ERR(layer);
        }

        if (layer->getPrimaryItem().info.kind != "extension") {
            return LINGLONG_ERR(fmt::format("{} is not an extension", ref->toString()));
        }

        auto &extensionLayer = extensions.emplace_back(std::move(layer).value());
        extensionLayer.setExtensionInfo(LayerExtensionInfo{
          .extensionInfo = extDef,
          .forRef = targetLayer.getReference().toString(),
        });
    }

    return LINGLONG_OK;
}

std::vector<api::types::v1::ExtensionDefine> RunContext::matchedExtensionDefines(
  const package::Reference &ref,
  const std::optional<std::map<std::string, std::vector<api::types::v1::ExtensionDefine>>>
    &externalExtensionDefs)
{
    std::vector<api::types::v1::ExtensionDefine> result;

    if (externalExtensionDefs.has_value()) {
        for (const auto &[key, defs] : *externalExtensionDefs) {
            auto fuzzyRef = package::FuzzyReference::parse(key);
            if (!fuzzyRef) {
                LogE("invalid ref {}: {}", key, fuzzyRef.error());
                continue;
            }

            if (!ref.semanticMatch(*fuzzyRef)) {
                continue;
            }

            result.insert(result.end(), defs.begin(), defs.end());
        }
    }

    return result;
}

void RunContext::detectDisplaySystem(generator::ContainerCfgBuilder &builder) noexcept
{
    while (true) {
        auto *xOrgAuthFileEnv = ::getenv("XAUTHORITY");
        if (xOrgAuthFileEnv == nullptr || xOrgAuthFileEnv[0] == '\0') {
            LogD("XAUTHORITY is not set, ignore it");
            break;
        }

        auto xOrgAuthFile = common::display::getXOrgAuthFile(xOrgAuthFileEnv);
        if (!xOrgAuthFile) {
            LogW("failed to get XOrg auth file: {}, ignore it", xOrgAuthFile.error());
            break;
        }

        builder.bindXAuthFile(xOrgAuthFile.value());
        break;
    }

    waylandEndpoint = resolveWaylandEndpointConfig();
    if (!waylandEndpoint.fromEnvironment) {
        LogD("WAYLAND_DISPLAY is not set, ignore it");
    } else {
        std::error_code ec;
        const auto exists = std::filesystem::exists(waylandEndpoint.hostSocket, ec);
        if (ec) {
            LogW("failed to check Wayland socket {}: {}, ignore it",
                 waylandEndpoint.hostSocket.string(),
                 ec.message());
        } else if (!exists) {
            LogW("failed to get Wayland display: Wayland socket path not found at {}, ignore it",
                 waylandEndpoint.hostSocket.string());
        } else {
            builder.bindWaylandSocket(waylandEndpoint.hostSocket);
        }
    }
}

utils::error::Result<void> RunContext::fillContextCfg(
  linglong::generator::ContainerCfgBuilder &builder, const std::filesystem::path &bundlePath)
{
    LINGLONG_TRACE("fill ContainerCfgBuilder with run context");

    builder.setContainerId(containerID);
    if (contextCfg.timezone) {
        builder.setTimezone(*contextCfg.timezone);
    }
    if (contextCfg.resolvConf) {
        builder.setResolvConf(*contextCfg.resolvConf);
    }

    if (!layers.base) {
        return LINGLONG_ERR("run context doesn't resolved");
    }

    for (auto &ext : layers.extensions) {
        const auto &info = ext.getPrimaryItem().info;
        if (info.extImpl && info.extImpl->deviceNodes) {
            for (auto &node : *info.extImpl->deviceNodes) {
                ocppi::runtime::config::types::Mount mount = {
                    .destination = node.path,
                    .options = { { "bind" } },
                    .source = node.hostPath.value_or(node.path),
                    .type = "bind",
                };
                builder.addExtraMount(mount);
            }
        }
    }

    auto res = fillExtraAppMounts(builder, bundlePath);
    if (!res) {
        return res;
    }

    if (!environment.empty()) {
        builder.appendEnv(environment);
    }

    detectDisplaySystem(builder);

    return LINGLONG_OK;
}

utils::error::Result<void> RunContext::fillExtraAppMounts(generator::ContainerCfgBuilder &builder,
                                                          const std::filesystem::path &bundlePath)
{
    LINGLONG_TRACE("fill extra app mounts");

    auto fillPermissionsBinds = [&builder,
                                 &bundlePath](ResolvedLayer &layer) -> utils::error::Result<void> {
        const auto &info = layer.getPrimaryItem().info;

        if (info.permissions) {
            std::vector<ocppi::runtime::config::types::Mount> applicationMounts{};
            auto bindMount =
              [&applicationMounts](
                const api::types::v1::ApplicationConfigurationPermissionsBind &bind) {
                  applicationMounts.push_back(ocppi::runtime::config::types::Mount{
                    .destination = bind.destination,
                    .gidMappings = {},
                    .options = { { "rbind" } },
                    .source = bind.source,
                    .type = "bind",
                    .uidMappings = {},
                  });
              };

            auto bindInnerMount =
              [&applicationMounts, &bundlePath](
                const api::types::v1::ApplicationConfigurationPermissionsInnerBind &bind)
              -> utils::error::Result<void> {
                LINGLONG_TRACE("normalize inner bind source");

                const std::filesystem::path source = bind.source;
                const std::filesystem::path rootfs = bundlePath / "rootfs";

                std::error_code ec;
                const auto canonicalRootfs = std::filesystem::weakly_canonical(rootfs, ec);
                if (ec) {
                    return LINGLONG_ERR("failed to canonicalize inner bind rootfs "
                                          + rootfs.string(),
                                        ec);
                }

                const auto relativeSource = source.is_absolute() ? source.relative_path() : source;
                const auto canonicalSource =
                  std::filesystem::weakly_canonical(canonicalRootfs / relativeSource, ec);
                if (ec) {
                    return LINGLONG_ERR("failed to canonicalize inner bind source "
                                          + source.string(),
                                        ec);
                }

                const auto relative = canonicalSource.lexically_relative(canonicalRootfs);
                if (relative.empty() || relative == ".") {
                    return LINGLONG_ERR("inner bind source must not be empty or the rootfs "
                                        "itself: "
                                        + bind.source);
                }
                for (const auto &component : relative) {
                    if (component == "..") {
                        return LINGLONG_ERR("inner bind source escapes rootfs: " + bind.source);
                    }
                }

                applicationMounts.push_back(ocppi::runtime::config::types::Mount{
                  .destination = bind.destination,
                  .gidMappings = {},
                  .options = { { "rbind" } },
                  .source = rootfs / relative,
                  .type = "bind",
                  .uidMappings = {},
                });

                return LINGLONG_OK;
            };

            const auto &perm = info.permissions;
            if (perm->binds) {
                const auto &binds = perm->binds;
                std::for_each(binds->cbegin(), binds->cend(), bindMount);
            }

            if (perm->innerBinds) {
                const auto &innerBinds = perm->innerBinds;
                for (const auto &bind : *innerBinds) {
                    auto res = bindInnerMount(bind);
                    if (!res) {
                        return res;
                    }
                }
            }

            builder.addExtraMounts(applicationMounts);
        }

        return LINGLONG_OK;
    };

    if (layers.app) {
        auto res = fillPermissionsBinds(*layers.app);
        if (!res) {
            return LINGLONG_ERR("failed to apply permission binds for "
                                  + layers.app->getReference().toString(),
                                res);
        }
    }

    for (auto &ext : layers.extensions) {
        if (!fillPermissionsBinds(ext)) {
            LogW("failed to apply permission binds for {}", ext.getReference().toString());
            continue;
        }
    }

    return LINGLONG_OK;
}

api::types::v1::ContainerProcessStateInfo RunContext::stateInfo()
{
    auto state = linglong::api::types::v1::ContainerProcessStateInfo{
        .containerID = containerID,
    };

    if (layers.base) {
        state.base = layers.base->getReference().toString();
    }

    if (layers.app) {
        state.app = layers.app->getReference().toString();
    }

    if (layers.runtime) {
        state.runtime = layers.runtime->getReference().toString();
    }

    state.extensions = std::vector<std::string>{};
    for (auto &ext : layers.extensions) {
        state.extensions->push_back(ext.getReference().toString());
    }

    return state;
}

utils::error::Result<std::vector<std::filesystem::path>> RunContext::getBaseLayerPaths() const
{
    LINGLONG_TRACE("get base layer path");

    if (!layers.base) {
        return LINGLONG_ERR("run context doesn't resolved");
    }

    return layers.base->getFilesDirs();
}

utils::error::Result<std::vector<std::filesystem::path>> RunContext::getRuntimeLayerPaths() const
{
    LINGLONG_TRACE("get runtime layer path");

    if (!layers.runtime) {
        return LINGLONG_ERR("no runtime layer exist");
    }

    return layers.runtime->getFilesDirs();
}

utils::error::Result<std::reference_wrapper<ResolvedLayer>> RunContext::getTargetLayer()
{
    LINGLONG_TRACE("get target layer");

    if (layers.app) {
        return std::ref(*layers.app);
    }
    if (layers.runtime) {
        return std::ref(*layers.runtime);
    }
    if (layers.base) {
        return std::ref(*layers.base);
    }

    return LINGLONG_ERR("no layer resolved");
}

utils::error::Result<api::types::v1::RepositoryCacheLayersItem> RunContext::getTargetPrimaryItem()
{
    LINGLONG_TRACE("get target primary item");

    if (layers.app) {
        return layers.app->getPrimaryItem();
    }
    if (layers.runtime) {
        return layers.runtime->getPrimaryItem();
    }
    if (layers.base) {
        return layers.base->getPrimaryItem();
    }

    return LINGLONG_ERR("no layer resolved");
}

} // namespace linglong::runtime
