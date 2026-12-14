/*
 * SPDX-FileCopyrightText: 2023 UnionTech Software Technology Co., Ltd.:
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */
#include "linglong/package/version.h"

#include "linglong/package/fallback_version.h"
#include "linglong/package/versionv2.h"
#include "linglong/utils/log/log.h"

#include <fmt/format.h>

#include <QRegularExpression>
#include <QString>

#include <variant>

namespace linglong::package {

utils::error::Result<Version> Version::parse(const std::string &raw,
                                             const ParseOptions parseOpt) noexcept
{
    LINGLONG_TRACE(fmt::format("parse version {}", raw));

    auto versionV2 = VersionV2::parse(raw, parseOpt.strict);
    if (versionV2) {
        return Version(*versionV2);
    }

    if (!parseOpt.fallback) {
        return LINGLONG_ERR("parse version failed");
    }

    auto versionV1 = VersionV1::parse(raw);
    if (versionV1) {
        return Version(*versionV1);
    }

    auto fallbackVersion = FallbackVersion::parse(raw);
    if (fallbackVersion) {
        return Version(*fallbackVersion);
    }
    return LINGLONG_ERR("parse version failed");
}

utils::error::Result<void> Version::validateDependVersion(const std::string &raw) noexcept
{
    LINGLONG_TRACE(fmt::format("validate depend version {}", raw));
    static auto regexExp = []() noexcept {
        QRegularExpression regexExp(R"(^(0|[1-9]\d*)\.(0|[1-9]\d*)(?:\.(0|[1-9]\d*))?$)");
        regexExp.optimize();
        return regexExp;
    }();

    QRegularExpressionMatch matched = regexExp.match(QString::fromStdString(raw));
    if (!matched.hasMatch()) {
        return LINGLONG_ERR(
          "version regex mismatched, please use three digits version like MAJOR.MINOR[.PATCH]");
    }
    return LINGLONG_OK;
}

std::vector<linglong::api::types::v1::PackageInfoV2> Version::filterByFuzzyVersion(
  std::vector<linglong::api::types::v1::PackageInfoV2> list, const std::string &fuzzyVersion)
{
    for (auto it = list.begin(); it != list.end();) {
        auto packageVerRet = package::Version::parse(it->version.c_str());
        if (!packageVerRet) {
            LogW("Ignore invalid package record {}", packageVerRet.error());
            it = list.erase(it);
            continue;
        }

        if (!packageVerRet->semanticMatch(fuzzyVersion)) {
            it = list.erase(it);
            continue;
        }
        ++it;
    }
    return list;
}

bool Version::semanticMatch(const std::string &versionStr) const
{
    if (std::holds_alternative<VersionV1>(version)) {
        return std::get<VersionV1>(version).semanticMatch(versionStr);
    }

    if (std::holds_alternative<VersionV2>(version)) {
        return std::get<VersionV2>(version).semanticMatch(versionStr);
    }

    if (std::holds_alternative<FallbackVersion>(version)) {
        return std::get<FallbackVersion>(version).semanticMatch(versionStr);
    }

    return false;
}

void Version::ignoreTweak() noexcept
{
    if (std::holds_alternative<VersionV1>(version)) {
        std::get<VersionV1>(version).tweak = std::nullopt;
    }
}

bool Version::isVersionV1() noexcept
{
    return std::holds_alternative<VersionV1>(version);
}

bool Version::hasTweak() noexcept
{
    if (std::holds_alternative<VersionV1>(version)) {
        return std::get<VersionV1>(version).tweak.has_value();
    }
    return false;
}

bool Version::operator==(const Version &that) const noexcept
{
    return std::visit(
      [&](const auto &thisVersion, const auto &thatVersion) {
          return thisVersion == thatVersion;
      },
      this->version,
      that.version);
}

bool Version::operator!=(const Version &that) const noexcept
{
    return !(*this == that);
}

bool Version::operator<(const Version &that) const noexcept
{
    return std::visit(
      [&](const auto &thisVersion, const auto &thatVersion) {
          return thisVersion < thatVersion;
      },
      this->version,
      that.version);
}

bool Version::operator>(const Version &that) const noexcept
{
    return !(*this == that) && !(*this < that);
}

bool Version::operator<=(const Version &that) const noexcept
{
    return (*this == that) || (*this < that);
}

bool Version::operator>=(const Version &that) const noexcept
{
    return !(*this < that);
}

std::string Version::toString() const noexcept
{
    if (std::holds_alternative<VersionV1>(version)) {
        return std::get<VersionV1>(version).toString();
    }

    if (std::holds_alternative<VersionV2>(version)) {
        return std::get<VersionV2>(version).toString();
    }

    if (std::holds_alternative<FallbackVersion>(version)) {
        return std::get<FallbackVersion>(version).toString();
    }

    return "unknown version type";
}

bool versionLess(const std::string &lhs, const std::string &rhs) noexcept
{
    auto lhsVersion = Version::parse(lhs);
    auto rhsVersion = Version::parse(rhs);
    if (lhsVersion && rhsVersion) {
        if (*lhsVersion != *rhsVersion) {
            return *lhsVersion < *rhsVersion;
        }
    }

    return lhs < rhs;
}

} // namespace linglong::package
