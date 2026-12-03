// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#pragma once

#include "linglong/api/types/v1/BundleFormat.hpp"
#include "linglong/utils/error/error.h"

#include <string_view>

namespace linglong::package {

[[nodiscard]] utils::error::Result<api::types::v1::BundleFormat>
parseBundleFormat(std::string_view value) noexcept;

[[nodiscard]] std::string_view bundleFormatToString(api::types::v1::BundleFormat format) noexcept;

} // namespace linglong::package
