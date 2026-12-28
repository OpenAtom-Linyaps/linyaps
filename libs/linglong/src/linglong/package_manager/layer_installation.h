// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#pragma once

#include "linglong/package_manager/file_installation.h"

namespace linglong::service {

class LayerInstallationAction final : public FileInstallationAction
{
public:
    LayerInstallationAction(int fd,
                            PackageManager &pm,
                            repo::OSTreeRepo &repo,
                            api::types::v1::CommonOptions options);

private:
    utils::error::Result<void> installFile(PackageTask &task,
                                           const std::filesystem::path &path) override;
};

} // namespace linglong::service
