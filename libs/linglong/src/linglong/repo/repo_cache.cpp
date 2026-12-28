/*
 * SPDX-FileCopyrightText: 2024 - 2026 UnionTech Software Technology Co., Ltd.
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */
#include "repo_cache.h"

#include "configure.h"
#include "linglong/api/types/v1/Generators.hpp"
#include "linglong/common/formatter.h"
#include "linglong/package/version.h"
#include "linglong/repo/config.h"
#include "linglong/utils/file.h"
#include "linglong/utils/finally/finally.h"
#include "linglong/utils/log/log.h"
#include "linglong/utils/serialize/json.h"
#include "linglong/utils/unique_fd.h"

#include <cerrno>
#include <fstream>

#include <fcntl.h>
#include <unistd.h>

namespace linglong::repo {

bool isAvailable(const LayerItem &item) noexcept
{
    return item.state == LayerState::Ready && !item.deleted.value_or(false);
}

bool needsCheckout(const LayerItem &item) noexcept
{
    return item.state == LayerState::CheckingOut;
}

static bool sameRef(const LayerItem &a, const LayerItem &b) noexcept
{
    return a.info.id == b.info.id && a.info.channel == b.info.channel
      && a.info.version == b.info.version && a.info.arch == b.info.arch;
}

bool sameLayer(const LayerItem &a, const LayerItem &b) noexcept
{
    return sameRef(a, b) && a.repo == b.repo && a.commit == b.commit
      && a.info.packageInfoV2Module == b.info.packageInfoV2Module;
}

static bool valid(const LayerItem &item) noexcept
{
    const auto state = item.state;
    if (state != LayerState::Ready && state != LayerState::CheckingOut
        && state != LayerState::Removing) {
        return false;
    }
    return !item.info.arch.empty()
      && (state != LayerState::Removing || item.deleted.value_or(false));
}

static const char *validationError(const std::vector<LayerItem> &layers) noexcept
{
    for (const auto &item : layers) {
        if (!valid(item)) {
            return "invalid layer state";
        }
    }
    for (auto it = layers.begin(); it != layers.end(); ++it) {
        for (auto other = it + 1; other != layers.end(); ++other) {
            if (it->commit == other->commit) {
                return "commit must identify exactly one layer";
            }
            if (isAvailable(*it) && isAvailable(*other) && sameRef(*it, *other)
                && it->info.packageInfoV2Module == other->info.packageInfoV2Module) {
                return "multiple installed commits for one module";
            }
        }
    }
    return nullptr;
}

static utils::error::Result<api::types::v1::RepoConfigV2>
parseRepositoryConfig(const nlohmann::json &config)
{
    LINGLONG_TRACE("parse repository cache config");

    const auto repos = config.find("repos");
    if (repos == config.end() || !repos->is_object()) {
        return utils::serialize::LoadJSON<api::types::v1::RepoConfigV2>(config);
    }

    auto legacyConfig = utils::serialize::LoadJSON<api::types::v1::RepoConfig>(config);
    if (!legacyConfig) {
        return LINGLONG_ERR(legacyConfig);
    }
    if (legacyConfig->repos.find(legacyConfig->defaultRepo) == legacyConfig->repos.end()) {
        return LINGLONG_ERR("default repo not found in legacy repository config");
    }

    return convertToV2(*legacyConfig);
}

RepoCache::RepoCache(std::filesystem::path cacheFile)
    : cacheFile(std::move(cacheFile))
{
    cache.llVersion = LINGLONG_VERSION;
    cache.version = currentVersion;
}

utils::error::Result<api::types::v1::RepoConfigV2>
RepoCache::loadConfig(const std::filesystem::path &cacheFile)
{
    LINGLONG_TRACE("load config from repository cache");
    auto data = utils::serialize::LoadJSONFile<nlohmann::json>(cacheFile);
    if (!data) {
        return LINGLONG_ERR(data);
    }
    return configFromDocument(*data);
}

utils::error::Result<api::types::v1::RepoConfigV2>
RepoCache::configFromDocument(const nlohmann::json &document)
{
    LINGLONG_TRACE("load config from repository document");
    const auto config = document.find("config");
    if (config == document.end()) {
        return LINGLONG_ERR("repository cache config is missing");
    }
    return parseRepositoryConfig(*config);
}

utils::error::Result<void> RepoCache::load()
{
    LINGLONG_TRACE("load repository cache");
    std::unique_lock<std::shared_mutex> guard(mutex);
    auto document = utils::serialize::LoadJSONFile<nlohmann::json>(cacheFile);
    if (!document) {
        return LINGLONG_ERR(document);
    }
    return loadDocumentLocked(*document);
}

utils::error::Result<void> RepoCache::loadDocument(const nlohmann::json &document)
{
    std::unique_lock<std::shared_mutex> guard(mutex);
    return loadDocumentLocked(document);
}

utils::error::Result<void> RepoCache::loadDocumentLocked(const nlohmann::json &document)
{
    LINGLONG_TRACE("validate current repository database");
    const auto version = document.find("version");
    if (version == document.end() || *version != currentVersion) {
        return LINGLONG_ERR("unsupported cache version; migration or a newer reader is required");
    }
    auto loaded = utils::serialize::LoadJSON<api::types::v1::RepositoryCache>(document);
    if (!loaded) {
        return LINGLONG_ERR(loaded);
    }
    if (const auto *error = validationError(loaded->layers); error != nullptr) {
        return LINGLONG_ERR(error);
    }
    cache = std::move(*loaded);
    dirty = false;
    return LINGLONG_OK;
}

utils::error::Result<void> RepoCache::replaceSnapshot(api::types::v1::RepositoryCache snapshot)
{
    LINGLONG_TRACE("stage repository snapshot");
    std::unique_lock<std::shared_mutex> guard(mutex);
    if (snapshot.version != currentVersion) {
        return LINGLONG_ERR("unsupported cache version: " + snapshot.version);
    }
    return replace(std::move(snapshot));
}

utils::error::Result<void> RepoCache::commit()
{
    LINGLONG_TRACE("save repository cache");
    std::unique_lock<std::shared_mutex> guard(mutex);
    if (!dirty) {
        return LINGLONG_OK;
    }

    auto saved = writeToDisk(cache);
    if (!saved) {
        return LINGLONG_ERR(saved);
    }
    dirty = false;
    return LINGLONG_OK;
}

utils::error::Result<void>
RepoCache::initialize(const api::types::v1::RepoConfigV2 &config,
                      std::vector<api::types::v1::RepositoryCacheLayersItem> layers)
{
    LINGLONG_TRACE("initialize repository cache");
    std::unique_lock<std::shared_mutex> guard(mutex);
    std::error_code ec;
    if (std::filesystem::exists(cacheFile, ec) || ec) {
        return LINGLONG_ERR("cache already exists or cannot be inspected");
    }
    auto next = cache;
    next.config = config;
    next.layers = std::move(layers);
    return replace(std::move(next));
}

utils::error::Result<void> RepoCache::replace(api::types::v1::RepositoryCache next)
{
    LINGLONG_TRACE("replace in-memory repository cache");
    if (const auto *error = validationError(next.layers); error != nullptr) {
        return LINGLONG_ERR(error);
    }
    cache = std::move(next);
    dirty = true;
    return LINGLONG_OK;
}

utils::error::Result<void> RepoCache::updateConfig(const api::types::v1::RepoConfigV2 &config)
{
    LINGLONG_TRACE("cache write");
    std::unique_lock<std::shared_mutex> guard(mutex);
    if (cache.config == config) {
        return LINGLONG_OK;
    }
    auto next = cache;
    next.config = config;
    return replace(std::move(next));
}

utils::error::Result<void> RepoCache::addLayerItem(const LayerItem &item)
{
    LINGLONG_TRACE("add layer item");
    std::unique_lock<std::shared_mutex> guard(mutex);
    auto next = cache;
    for (const auto &existing : cache.layers) {
        if (sameLayer(existing, item)) {
            return LINGLONG_ERR("item already exists");
        }
    }
    next.layers.push_back(item);
    return replace(std::move(next));
}

utils::error::Result<void> RepoCache::updateLayerItems(const std::vector<LayerItem> &items)
{
    LINGLONG_TRACE("update cache records");
    std::unique_lock<std::shared_mutex> guard(mutex);
    auto next = cache;
    for (const auto &item : items) {
        auto it = std::find_if(next.layers.begin(), next.layers.end(), [&](const auto &v) {
            return sameLayer(v, item);
        });
        if (it == next.layers.end()) {
            return LINGLONG_ERR("layer no longer exists");
        }
        if (it->state == LayerState::Removing
            && (item.state != LayerState::Removing || !item.deleted.value_or(false))) {
            return LINGLONG_ERR("cannot revive a removing layer");
        }
        *it = item;
    }

    return replace(std::move(next));
}

utils::error::Result<void> RepoCache::deleteLayerItem(const LayerItem &item) noexcept
{
    return deleteLayerItems({ item });
}

utils::error::Result<void> RepoCache::deleteLayerItems(const std::vector<LayerItem> &items) noexcept
{
    LINGLONG_TRACE("delete layer records");
    std::unique_lock<std::shared_mutex> guard(mutex);
    auto next = cache;
    for (const auto &item : items) {
        auto it = std::find_if(next.layers.begin(), next.layers.end(), [&](const auto &v) {
            return sameLayer(v, item);
        });
        if (it == next.layers.end()) {
            continue;
        }
        if (it->state != LayerState::Removing) {
            return LINGLONG_ERR("layer has not entered removal");
        }
        next.layers.erase(it);
    }
    if (next.layers.size() == cache.layers.size()) {
        return LINGLONG_OK;
    }
    return replace(std::move(next));
}

std::vector<LayerItem> RepoCache::queryLayerItem(const repoCacheQuery &query) const noexcept
{
    std::shared_lock<std::shared_mutex> guard(mutex);
    return queryLayerItemLocked(query);
}

std::vector<LayerItem> RepoCache::queryLayerItemLocked(const repoCacheQuery &query) const noexcept
{
    using itemRef = std::reference_wrapper<const api::types::v1::RepositoryCacheLayersItem>;
    std::vector<itemRef> layers_view;
    for (const auto &layer : cache.layers) {
        if (query.commit && *query.commit != layer.commit) {
            continue;
        }
        if (query.id && query.id.value() != layer.info.id) {
            continue;
        }

        if (query.repo && query.repo.value() != layer.repo) {
            continue;
        }

        if (query.channel && query.channel.value() != layer.info.channel) {
            continue;
        }

        if (query.version && query.version.value() != layer.info.version) {
            continue;
        }

        if (query.kind && *query.kind != layer.info.kind) {
            continue;
        }

        if (query.modules && !query.modules->count(layer.info.packageInfoV2Module)) {
            continue;
        }

        if (query.architecture && query.architecture.value() != layer.info.arch.front()) {
            continue;
        }

        if (query.deleted && *query.deleted != layer.deleted.value_or(false)) {
            continue;
        }
        if (query.state && query.state != layer.state) {
            continue;
        }
        layers_view.emplace_back(layer);
    }

    std::stable_sort(layers_view.begin(), layers_view.end(), [](itemRef lhs, itemRef rhs) {
        return package::versionLess(rhs.get().info.version, lhs.get().info.version);
    });

    return { layers_view.cbegin(), layers_view.cend() };
}

utils::error::Result<void> RepoCache::writeToDisk(const api::types::v1::RepositoryCache &next)
{
    LINGLONG_TRACE("save repository cache");

    std::error_code ec;
    auto parent_path = this->cacheFile.parent_path();
    if (!std::filesystem::exists(parent_path, ec)) {
        return LINGLONG_ERR("The parent directory of state.json doesn't exist", ec);
    }

    utils::fd::UniqueFd directoryFd{ ::open(parent_path.c_str(),
                                            O_RDONLY | O_DIRECTORY | O_CLOEXEC) };
    if (!directoryFd) {
        return LINGLONG_ERR(fmt::format("failed to open cache directory {}", parent_path),
                            std::error_code(errno, std::generic_category()));
    }

    auto tmpFile = parent_path / ("temp-" + this->cacheFile.filename().string());
    std::string data;
    try {
        data = nlohmann::json(next).dump();
    } catch (const nlohmann::json::exception &e) {
        return LINGLONG_ERR("failed to serialize repository cache", e);
    }

    utils::fd::UniqueFd temporaryFd{
        ::open(tmpFile.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0666)
    };
    if (!temporaryFd) {
        return LINGLONG_ERR(fmt::format("failed to open temporary cache file {}", tmpFile),
                            std::error_code(errno, std::generic_category()));
    }

    auto cleanup = utils::finally::finally([&tmpFile] {
        std::error_code cleanupError;
        std::filesystem::remove(tmpFile, cleanupError);
        if (cleanupError) {
            LogE("failed to remove file {}: {}", tmpFile.string(), cleanupError.message());
        }
    });

    auto written = utils::writeAll(temporaryFd.get(), data);
    if (!written) {
        return LINGLONG_ERR(fmt::format("failed to write repository cache: {}", written.error()));
    }

    // Persist the complete snapshot before making it visible to readers.
    auto synced = utils::fsyncRetry(temporaryFd.get());
    if (!synced) {
        return LINGLONG_ERR(
          fmt::format("failed to sync temporary cache file {}: {}", tmpFile, synced.error()));
    }
    if (::close(temporaryFd.release()) == -1) {
        return LINGLONG_ERR(fmt::format("failed to close temporary cache file {}", tmpFile),
                            std::error_code(errno, std::generic_category()));
    }

    std::filesystem::rename(tmpFile, this->cacheFile, ec);
    if (ec) {
        return LINGLONG_ERR(fmt::format("failed to replace cache file {}", cacheFile), ec);
    }

    // The new file is already visible. Report a failed directory sync without rolling it back;
    // commit() retains the pending changes so the caller can retry the durable replacement.
    auto directorySynced = utils::fsyncRetry(directoryFd.get());
    if (!directorySynced) {
        return LINGLONG_ERR(fmt::format("failed to sync cache directory {}: {}",
                                        parent_path,
                                        directorySynced.error()));
    }
    return LINGLONG_OK;
}

} // namespace linglong::repo
