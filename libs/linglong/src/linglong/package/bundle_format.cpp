// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "linglong/package/bundle_format.h"

#include <fmt/format.h>

namespace linglong::package {

utils::error::Result<api::types::v1::BundleFormat>
parseBundleFormat(std::string_view value) noexcept
{
    LINGLONG_TRACE("parse bundle format");

    if (value == "erofs") {
        return api::types::v1::BundleFormat::Erofs;
    }
    if (value == "squashfs") {
        return api::types::v1::BundleFormat::Squashfs;
    }

    return LINGLONG_ERR(fmt::format("unsupported bundle format: {}", value));
}

std::string_view bundleFormatToString(api::types::v1::BundleFormat format) noexcept
{
    switch (format) {
    case api::types::v1::BundleFormat::Erofs:
        return "erofs";
    case api::types::v1::BundleFormat::Squashfs:
        return "squashfs";
    }

    return "unknown";
}

} // namespace linglong::package
