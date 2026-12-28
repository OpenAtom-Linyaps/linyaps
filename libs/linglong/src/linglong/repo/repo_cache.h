/*
 * SPDX-FileCopyrightText: 2024 - 2026 UnionTech Software Technology Co., Ltd.
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#pragma once

#include "linglong/api/types/v1/RepoConfigV2.hpp"
#include "linglong/api/types/v1/RepositoryCache.hpp"
#include "linglong/api/types/v1/RepositoryLayerState.hpp"
#include "linglong/package/architecture.h"
#include "linglong/utils/error/error.h"

#include <nlohmann/json_fwd.hpp>

#include <filesystem>
#include <mutex>
#include <optional>
#include <set>
#include <shared_mutex>
#include <sstream>

namespace linglong::repo {

using LayerState = api::types::v1::RepositoryLayerState;
using LayerItem = api::types::v1::RepositoryCacheLayersItem;
// Modules assembled for a single Reference. Queries and batches use std::vector<LayerItem>.
using LayerView = std::vector<LayerItem>;

bool isAvailable(const LayerItem &item) noexcept;
bool needsCheckout(const LayerItem &item) noexcept;
bool sameLayer(const LayerItem &a, const LayerItem &b) noexcept;

struct repoCacheQuery
{
    std::optional<std::string> id;
    std::optional<std::string> repo;
    std::optional<std::string> channel;
    std::optional<std::string> version;
    std::optional<std::string> kind;
    // Omitted matches any module. An empty set matches none.
    std::optional<std::set<std::string>> modules;
    std::optional<bool> deleted;
    std::optional<std::string> architecture;
    std::optional<LayerState> state;
    std::optional<std::string> commit;

    auto arch() const
    {
        return architecture.value_or(package::Architecture::currentCPUArchitecture().toString());
    }

    [[nodiscard]] std::string to_string() const noexcept
    {
        std::stringstream ss;
        ss << repo.value_or("undefined") << ":" << channel.value_or("undefined") << "/"
           << id.value_or("undefined") << "/" << version.value_or("undefined") << "/" << arch()
           << "/";
        if (!modules) {
            ss << "undefined";
        } else {
            const char *separator = "";
            for (const auto &name : *modules) {
                ss << separator << name;
                separator = ",";
            }
        }
        return ss.str();
    }
};

// Thread-safe within one instance. Callers must serialize writes across instances/processes
// and reload after acquiring their external lock before modifying an existing cache.
// Mutations affect memory only. Call commit() explicitly to persist pending changes.
// load() discards pending changes; a failed commit keeps them available for retry.
class RepoCache
{
public:
    static constexpr auto currentVersion = "3";

    RepoCache(std::filesystem::path cacheFile);
    RepoCache(const RepoCache &) = delete;
    RepoCache &operator=(const RepoCache &) = delete;
    RepoCache(RepoCache &&other) = delete;
    RepoCache &operator=(RepoCache &&other) = delete;
    ~RepoCache() = default;

    static utils::error::Result<api::types::v1::RepoConfigV2>
    loadConfig(const std::filesystem::path &cacheFile);
    static utils::error::Result<api::types::v1::RepoConfigV2>
    configFromDocument(const nlohmann::json &document);
    utils::error::Result<void> load();
    // Reuse the document already read during repository initialization.
    utils::error::Result<void> loadDocument(const nlohmann::json &document);
    // Stage a validated snapshot in memory. The caller prepares its contents and commits it.
    utils::error::Result<void> replaceSnapshot(api::types::v1::RepositoryCache snapshot);
    // Persist pending changes and the replacement directory entry before returning success.
    // A failed directory sync may leave the new snapshot visible; pending changes remain retryable.
    // No disk write is needed when there are no pending changes.
    utils::error::Result<void> commit();
    utils::error::Result<void> updateConfig(const api::types::v1::RepoConfigV2 &config);
    utils::error::Result<void>
    initialize(const api::types::v1::RepoConfigV2 &config,
               std::vector<api::types::v1::RepositoryCacheLayersItem> layers = {});
    utils::error::Result<void> updateLayerItems(const std::vector<LayerItem> &items);
    utils::error::Result<void> addLayerItem(const api::types::v1::RepositoryCacheLayersItem &item);
    utils::error::Result<void>
    deleteLayerItem(const api::types::v1::RepositoryCacheLayersItem &item) noexcept;
    // Validate and remove all records in one memory update.
    utils::error::Result<void> deleteLayerItems(const std::vector<LayerItem> &items) noexcept;

    [[nodiscard]] std::vector<LayerItem> queryLayerItem(const repoCacheQuery &query) const noexcept;

private:
    // Helpers require the caller to hold mutex.
    utils::error::Result<void> loadDocumentLocked(const nlohmann::json &document);
    utils::error::Result<void> replace(api::types::v1::RepositoryCache next);
    utils::error::Result<void> writeToDisk(const api::types::v1::RepositoryCache &next);
    std::vector<LayerItem> queryLayerItemLocked(const repoCacheQuery &query) const noexcept;
    mutable std::shared_mutex mutex;
    api::types::v1::RepositoryCache cache;
    std::filesystem::path cacheFile;
    bool dirty{ false };
};
} // namespace linglong::repo
