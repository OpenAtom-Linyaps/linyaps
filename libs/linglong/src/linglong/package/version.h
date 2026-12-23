/*
 * SPDX-FileCopyrightText: 2023 UnionTech Software Technology Co., Ltd.:
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#pragma once

#include "linglong/api/types/v1/PackageInfoV2.hpp"
#include "linglong/package/fallback_version.h"
#include "linglong/package/versionv1.h"
#include "linglong/package/versionv2.h"
#include "linglong/utils/error/error.h"

#include <QString>

#include <variant>

namespace linglong::package {

struct ParseOptions
{
    bool strict = true;   // 是否严格解析
    bool fallback = true; // 是否允许回退到 V1 解析
};

class Version final
{
public:
    static utils::error::Result<Version> parse(const std::string &raw,
                                               ParseOptions parseOpt = {
                                                 .strict = true, .fallback = true }) noexcept;

    static std::vector<linglong::api::types::v1::PackageInfoV2> filterByFuzzyVersion(
      std::vector<linglong::api::types::v1::PackageInfoV2> list, const std::string &fuzzyVersion);
    bool semanticMatch(const std::string &versionStr) const;

    static utils::error::Result<void> validateDependVersion(const std::string &raw) noexcept;
    explicit Version(const std::string &raw) = delete;

    explicit Version(const VersionV1 &version)
        : version(version) { };

    explicit Version(const VersionV2 &version)
        : version(version) { };

    explicit Version(const FallbackVersion &version)
        : version(version) { };

    void ignoreTweak() noexcept;
    bool isVersionV1() noexcept;
    bool hasTweak() noexcept;

    bool operator==(const Version &that) const noexcept;
    bool operator!=(const Version &that) const noexcept;
    bool operator<(const Version &that) const noexcept;
    bool operator>(const Version &that) const noexcept;
    bool operator<=(const Version &that) const noexcept;
    bool operator>=(const Version &that) const noexcept;

    [[nodiscard]] std::string toString() const noexcept;

private:
    std::variant<VersionV2, VersionV1, FallbackVersion> version;
};

// Compare two raw version strings in ascending order. When both operands can be
// parsed as versions, compare them semantically; otherwise fall back to a plain
// string comparison so that unparseable versions still have a deterministic
// order usable by standard algorithms (a strict weak ordering).
[[nodiscard]] bool versionLess(const std::string &lhs, const std::string &rhs) noexcept;

} // namespace linglong::package
