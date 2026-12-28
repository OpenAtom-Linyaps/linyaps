// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "layer_installation.h"

#include "linglong/api/types/v1/Generators.hpp" // IWYU pragma: keep
#include "linglong/package/layer_file.h"
#include "linglong/package/layer_packager.h"
#include "linglong/package_manager/package_task.h"
#include "linglong/utils/serialize/packageinfo_handler.h"

namespace linglong::service {

LayerInstallationAction::LayerInstallationAction(int fd,
                                                 PackageManager &pm,
                                                 repo::OSTreeRepo &repo,
                                                 api::types::v1::CommonOptions options)
    : FileInstallationAction(fd, "layer", pm, repo, options)
{
}

utils::error::Result<void> LayerInstallationAction::installFile(PackageTask &task,
                                                                const std::filesystem::path &path)
{
    LINGLONG_TRACE("install staged layer");

    auto file = package::LayerFile::New(QString::fromStdString(path.string()));
    if (!file) {
        return LINGLONG_ERR(file);
    }
    auto meta = (*file)->metaInfo();
    if (!meta) {
        return LINGLONG_ERR(meta);
    }
    auto info = utils::serialize::parsePackageInfo(meta->info);
    if (!info) {
        return LINGLONG_ERR(info);
    }
    auto prepared = prepareInstall(task, { *info });
    if (!prepared) {
        return prepared;
    }

    package::LayerPackager packager;
    auto directory = packager.unpack(**file);
    if (!directory) {
        return LINGLONG_ERR(directory);
    }
    auto unpacked = directory->info();
    if (!unpacked) {
        return LINGLONG_ERR(unpacked);
    }
    if (unpacked->kind != info->kind || unpacked->packageInfoV2Module != info->packageInfoV2Module
        || unpacked->id != info->id || unpacked->channel != info->channel
        || unpacked->version != info->version || unpacked->arch != info->arch
        || unpacked->base != info->base || unpacked->runtime != info->runtime) {
        return LINGLONG_ERR("unpacked layer metadata does not match the layer header");
    }

    auto installed = installDependencies(task);
    if (!installed) {
        return installed;
    }
    return importAndPublish(task, { { std::move(*directory), {} } });
}

} // namespace linglong::service
