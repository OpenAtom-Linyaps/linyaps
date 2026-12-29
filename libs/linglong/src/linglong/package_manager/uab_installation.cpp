// SPDX-FileCopyrightText: 2025 - 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "uab_installation.h"

#include "linglong/utils/finally/finally.h"
#include "linglong/utils/log/log.h"

#include <algorithm>
#include <set>

namespace linglong::service {

std::shared_ptr<UabInstallationAction> UabInstallationAction::create(
  int uabFD, PackageManager &pm, repo::OSTreeRepo &repo, api::types::v1::CommonOptions opts)
{
    auto p = new UabInstallationAction(uabFD, pm, repo, std::move(opts));
    return std::shared_ptr<UabInstallationAction>(p);
}

// distribution mode includes one or more module layers from a single package
utils::error::Result<void> UabInstallationAction::checkDistributionModeUABLayers(
  const std::vector<linglong::api::types::v1::UabLayer> &layers)
{
    LINGLONG_TRACE("check distribution mode uab layers");

    if (layers.empty()) {
        return LINGLONG_ERR("no layers found");
    }

    const bool isApp = layers.front().info.kind == "app";
    if (std::any_of(layers.begin(), layers.end(), [isApp](const auto &layer) {
            return (layer.info.kind == "app") != isApp;
        })) {
        return LINGLONG_ERR("layers from multiple packages found");
    }

    const auto &front = layers.front().info;
    std::set<std::string> modules;
    bool hasPrimary = false;
    for (const auto &layer : layers) {
        if (layer.info.arch.empty()) {
            return LINGLONG_ERR("missing architecture in UAB layer");
        }
        auto arch = package::Architecture::parse(layer.info.arch.front());
        if (!arch) {
            return LINGLONG_ERR(arch);
        }
        if (*arch != package::Architecture::currentCPUArchitecture()) {
            return LINGLONG_ERR(
              fmt::format("uab arch: {} not match host architecture", layer.info.arch.front()));
        }

        // The first architecture determines the installed reference. Other entries
        // may describe additional supported architectures.
        const auto &info = layer.info;
        for (size_t i = 1; i < info.arch.size(); ++i) {
            auto additional = package::Architecture::parse(info.arch[i]);
            if (!additional) {
                return LINGLONG_ERR(additional);
            }
        }

        if (info.id.empty()) {
            return LINGLONG_ERR("uab layer is missing id");
        }
        // These values become individual path components below the bundle mount.
        const auto isComponent = [](const std::string &name) {
            return name != "." && name != ".." && name.find('/') == std::string::npos
              && name.find('\0') == std::string::npos;
        };
        if (!isComponent(info.id)) {
            return LINGLONG_ERR("invalid uab layer id");
        }
        if (info.channel.empty()) {
            return LINGLONG_ERR("uab layer is missing channel");
        }
        if (info.version.empty()) {
            return LINGLONG_ERR("uab layer is missing version");
        }

        auto version = package::Version::parse(info.version);
        if (!version) {
            return LINGLONG_ERR(version);
        }

        if (info.kind.empty()) {
            return LINGLONG_ERR("uab layer is missing kind");
        }
        if (info.packageInfoV2Module.empty()) {
            return LINGLONG_ERR("uab layer is missing module");
        }

        if (!isComponent(info.packageInfoV2Module)) {
            return LINGLONG_ERR("invalid uab layer module");
        }

        if (info.kind != front.kind) {
            return LINGLONG_ERR("modules have different kind");
        }

        if (layer.info.id != front.id) {
            return LINGLONG_ERR("more than one layers with different id");
        }

        if (layer.info.version != front.version) {
            return LINGLONG_ERR("modules have different version");
        }

        if (layer.info.channel != front.channel) {
            return LINGLONG_ERR("modules have different channel");
        }

        const auto &module = layer.info.packageInfoV2Module;
        if (!modules.insert(module).second) {
            return LINGLONG_ERR(fmt::format("duplicate module in UAB: {}", module));
        }
        if (module == "binary" || module == "runtime") {
            if (hasPrimary) {
                return LINGLONG_ERR("UAB contains more than one main module");
            }
            hasPrimary = true;
        }
    }

    return LINGLONG_OK;
}

UabInstallationAction::UabInstallationAction(int uabFD,
                                             PackageManager &pm,
                                             repo::OSTreeRepo &repo,
                                             api::types::v1::CommonOptions opts)
    : FileInstallationAction(uabFD, "uab", pm, repo, opts)
{
}

utils::error::Result<void> UabInstallationAction::loadUABFile(const std::filesystem::path &path)
{
    LINGLONG_TRACE("load staged uab file");

    auto uabFileRet = package::UABFile::loadFromFile(path);
    if (!uabFileRet) {
        return LINGLONG_ERR(fmt::format("failed to load staged uab file {}", path), uabFileRet);
    }
    auto uabFile = std::move(uabFileRet).value();

    auto res = uabFile->verify();
    if (!res) {
        return LINGLONG_ERR(res);
    }
    if (!*res) {
        return LINGLONG_ERR("failed to verify uab file");
    }

    auto metaInfoRet = uabFile->getMetaInfo();
    if (!metaInfoRet) {
        return LINGLONG_ERR(metaInfoRet);
    }
    const auto &metaInfo = metaInfoRet->get();

    if (metaInfo.onlyApp.value_or(false)) {
        return LINGLONG_ERR("executable UAB installation is not supported");
    }

    auto checked = checkDistributionModeUABLayers(metaInfo.layers);
    if (!checked) {
        return LINGLONG_ERR(checked);
    }

    uabLayers = metaInfo.layers;

    this->uabFile = std::move(uabFile);

    return LINGLONG_OK;
}

utils::error::Result<void> UabInstallationAction::installFile(PackageTask &task,
                                                              const std::filesystem::path &path)
{
    LINGLONG_TRACE("install staged uab");
    auto loaded = loadUABFile(path);
    if (!loaded) {
        return loaded;
    }
    // Unmount the bundle before the common staging directory is removed.
    auto unmount = utils::finally::finally([this] {
        uabFile.reset();
    });

    std::vector<api::types::v1::PackageInfoV2> modules;
    for (const auto &layer : uabLayers) {
        modules.push_back(layer.info);
    }
    auto prepared = prepareInstall(task, modules);
    if (!prepared) {
        return prepared;
    }

    uabMountPoint = path;
    uabMountPoint += ".unpack";
    uabMountPoint /= "unpack";
    auto unpacked = uabFile->unpack(uabMountPoint);
    if (!unpacked) {
        return unpacked;
    }
    return installDistributionModeUAB(task);
}

utils::error::Result<void> UabInstallationAction::installDistributionModeUAB(PackageTask &task)
{
    LINGLONG_TRACE("install distribution mode uab");
    std::vector<repo::OSTreeRepo::LayerImport> sources;
    std::vector<std::filesystem::path> overlays;
    auto cleanup = utils::finally::finally([&overlays] {
        for (const auto &dir : overlays) {
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
            if (ec) {
                LogW("failed to remove temporary directory {}", dir);
            }
        }
    });
    for (const auto &layer : uabLayers) {
        std::error_code ec;
        auto layerDirPath =
          uabMountPoint / "layers" / layer.info.id / layer.info.packageInfoV2Module;
        if (!std::filesystem::exists(layerDirPath, ec)) {
            if (ec) {
                auto msg = fmt::format("get status of {} failed: {}", layerDirPath, ec.message());
                return LINGLONG_ERR(msg);
            }

            auto msg = fmt::format("layer directory {} doesn't exist", layerDirPath);
            return LINGLONG_ERR(msg);
        }

        package::LayerDir layerDir{ layerDirPath };
        auto info = layerDir.info();
        if (!info) {
            return LINGLONG_ERR(info);
        }
        if (info->kind != layer.info.kind
            || info->packageInfoV2Module != layer.info.packageInfoV2Module
            || info->id != layer.info.id || info->channel != layer.info.channel
            || info->version != layer.info.version || info->arch != layer.info.arch
            || info->base != layer.info.base || info->runtime != layer.info.runtime) {
            return LINGLONG_ERR("unpacked layer metadata does not match the UAB module");
        }

        if (sources.empty()) {
            auto signPath = uabFile->extractSignData(uabMountPoint.parent_path() / "sign-data");
            if (!signPath) {
                return LINGLONG_ERR(signPath);
            }
            if (!signPath->empty()) {
                overlays.emplace_back(std::move(*signPath));
            }
        }
        sources.push_back({ std::move(layerDir), overlays });
    }

    // Validate every unpacked layer before installing dependencies from the header metadata.
    auto installed = installDependencies(task);
    if (!installed) {
        return installed;
    }
    return importAndPublish(task, sources);
}

} // namespace linglong::service
