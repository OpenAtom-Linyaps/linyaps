// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "linglong/runtime/confinement.h"

namespace linglong::runtime::detail {

void applyEdits(generator::ContainerCfgBuilder &builder, const SandboxEdits &edits) noexcept
{
    for (const auto &binding : edits.suppressDirectBindings) {
        builder.suppressDirectBinding(binding);
    }

    for (const auto &mount : edits.mounts) {
        builder.addExtraMount(mount);
    }

    for (const auto &[key, value] : edits.environment) {
        builder.appendEnv(key, value, true);
    }

    for (const auto &key : edits.environmentRemove) {
        builder.removeEnv(key);
    }

    for (const auto &[annotation, value] : edits.annotations) {
        builder.setAnnotation(annotation, value);
    }
}

} // namespace linglong::runtime::detail
