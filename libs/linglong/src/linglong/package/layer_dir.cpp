/*
 * SPDX-FileCopyrightText: 2022 - 2026 UnionTech Software Technology Co., Ltd.
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#include "linglong/package/layer_dir.h"

#include "linglong/api/types/v1/Generators.hpp" // IWYU pragma: keep
#include "linglong/utils/serialize/packageinfo_handler.h"

#include <fmt/format.h>

namespace linglong::package {

utils::error::Result<api::types::v1::PackageInfoV2> LayerDir::info() const
{
    LINGLONG_TRACE(fmt::format("get layer info from {}", this->path_.string()));

    auto info = utils::serialize::parsePackageInfoFile(this->path_ / "info.json");
    if (!info) {
        return LINGLONG_ERR(info);
    }

    return info;
}

namespace {

// Identify wrong packages before serializing optional fields. Do not print values
// supplied by the layer when reporting a mismatch.
const char *mismatchedIdentity(const api::types::v1::PackageInfoV2 &actual,
                               const api::types::v1::PackageInfoV2 &expected)
{
    if (actual.id != expected.id) {
        return "id";
    }
    if (actual.channel != expected.channel) {
        return "channel";
    }
    if (actual.version != expected.version) {
        return "version";
    }
    if (actual.arch != expected.arch) {
        return "arch";
    }
    if (actual.kind != expected.kind) {
        return "kind";
    }
    if (actual.packageInfoV2Module != expected.packageInfoV2Module) {
        return "module";
    }
    return nullptr;
}

} // namespace

utils::error::Result<api::types::v1::PackageInfoV2>
LayerDir::readInfoIfMatches(const api::types::v1::PackageInfoV2 &expected) const
{
    LINGLONG_TRACE("compare layer package metadata");
    auto actual = info();
    if (!actual) {
        return LINGLONG_ERR(actual);
    }

    if (const auto *field = mismatchedIdentity(*actual, expected)) {
        return LINGLONG_ERR(fmt::format("layer metadata field '{}' does not match info.json in {}",
                                        field,
                                        this->path_.string()));
    }

    // Compare the complete generated schema too, including optional fields.
    if (nlohmann::json(*actual) != nlohmann::json(expected)) {
        return LINGLONG_ERR(
          fmt::format("layer metadata does not match info.json in {}", this->path_.string()));
    }
    return actual;
}

std::filesystem::path LayerDir::filesDirPath() const noexcept
{
    return this->path_ / "files";
}

bool LayerDir::valid() const noexcept
{
    std::error_code ec;
    return std::filesystem::exists(this->path_ / "info.json", ec);
}

TempLayerDir::TempLayerDir(utils::TemporaryDirectory directory)
    : temporaryDirectory_(std::move(directory))
    , layerDir_(temporaryDirectory_.path())
{
}

TempLayerDir::TempLayerDir(TempLayerDir &&other) noexcept
    : temporaryDirectory_(std::move(other.temporaryDirectory_))
    , layerDir_(std::move(other.layerDir_))
{
}

TempLayerDir &TempLayerDir::operator=(TempLayerDir &&other) noexcept
{
    if (this == &other) {
        return *this;
    }

    temporaryDirectory_ = std::move(other.temporaryDirectory_);
    layerDir_ = std::move(other.layerDir_);
    return *this;
}

} // namespace linglong::package
