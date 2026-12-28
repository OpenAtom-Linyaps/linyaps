// SPDX-FileCopyrightText: 2024 - 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "migrate.h"

#include "configure.h"
#include "linglong/common/strings.h"
#include "linglong/package/reference.h"
#include "linglong/repo/config.h"
#include "linglong/repo/layer_utils.h"
#include "linglong/repo/ostree_repo.h"
#include "linglong/utils/file.h"
#include "linglong/utils/log/log.h"

#include <algorithm>
#include <fstream>
#include <map>
#include <unordered_set>
#include <vector>

namespace linglong::repo::detail {

std::optional<Version> parseVersion(std::string_view version)
{
    auto p1 = version.find('.');
    if (p1 == std::string::npos) {
        return std::nullopt;
    }
    auto p2 = version.find('.', p1 + 1);
    if (p2 == std::string::npos) {
        return std::nullopt;
    }
    if (version.find('.', p2 + 1) != std::string::npos) {
        return std::nullopt;
    }
    Version v;
    try {
        v.major = std::stoi(std::string{ version.substr(0, p1) });
        v.minor = std::stoi(std::string{ version.substr(p1 + 1, p2 - p1 - 1) });
        v.patch = std::stoi(std::string{ version.substr(p2 + 1) });
    } catch (const std::exception &) {
        return std::nullopt;
    }
    return v;
}

} // namespace linglong::repo::detail

namespace linglong::repo {
namespace {
using detail::Version;

struct MigrateRefData
{
    std::filesystem::path root;
    std::string repoName;
};

utils::error::Result<void> migrateRef(OstreeRepo *repo, const MigrateRefData &data)
{
    LINGLONG_TRACE("migrate legacy repository refs");

    g_autoptr(GError) gErr = nullptr;
    g_autoptr(GHashTable) refsTable{ nullptr };
    if (ostree_repo_list_refs(repo, nullptr, &refsTable, nullptr, &gErr) == FALSE) {
        return LINGLONG_ERR(fmt::format("couldn't list refs in repo: {}", gErr->message));
    }

    using Ref = std::pair<std::string_view, std::string_view>;
    std::vector<Ref> refsToCreate;
    std::vector<Ref> legacyRefs;
    const auto refPrefix = data.repoName + ":";
    GHashTableIter iter;
    gpointer key = nullptr;
    gpointer value = nullptr;
    g_hash_table_iter_init(&iter, refsTable);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        const std::string_view ref(static_cast<const char *>(key));
        if (ref.find(':') != std::string_view::npos) {
            continue;
        }
        const auto parts = common::strings::split(ref, '/');
        if (parts.size() != 5
            || !package::Reference::parse(
              fmt::format("{}:{}/{}/{}", parts[0], parts[1], parts[2], parts[3]))) {
            continue;
        }

        const std::string_view checksum(static_cast<const char *>(value));
        const auto prefixed = refPrefix + std::string{ ref };
        const auto *existing =
          static_cast<const char *>(g_hash_table_lookup(refsTable, prefixed.c_str()));
        if (!existing) {
            refsToCreate.emplace_back(ref, checksum);
        } else if (checksum != existing) {
            continue;
        }
        // A previous attempt may have committed the new ref but left the old one.
        legacyRefs.emplace_back(ref, checksum);
    }

    if (legacyRefs.empty()) {
        return LINGLONG_OK;
    }

    std::error_code ec;
    auto layers = data.root / "layers";
    const auto layersExist = std::filesystem::exists(layers, ec);
    if (ec) {
        return LINGLONG_ERR(fmt::format("couldn't get status of {}", layers), ec);
    }

    if (layersExist) {
        for (auto [ref, checksum] : legacyRefs) {
            std::string realRef{ ref };
            auto lastSlash = ref.find_last_of('/');
            auto module = ref.substr(lastSlash + 1);
            auto oldLayerPath = layers / ref;
            if (!std::filesystem::exists(oldLayerPath, ec)) {
                if (ec) {
                    LogW("couldn't get status of layer directory {}: {}",
                         oldLayerPath.string(),
                         ec.message());
                    continue;
                }

                if (module == "runtime") {
                    auto fallback = std::string{ ref.substr(0, lastSlash) } + "/binary";
                    auto fallbackPath = layers / fallback;
                    if (!std::filesystem::exists(fallbackPath, ec)) {
                        if (ec) {
                            LogW("couldn't get status of layer directory {}: {}",
                                 fallbackPath.string(),
                                 ec.message());
                        }

                        continue;
                    }

                    realRef = std::move(fallback);
                } else {
                    continue;
                }
            }

            auto newLayerPath = layers / checksum;
            std::filesystem::create_symlink(realRef, newLayerPath, ec);
            if (ec && ec != std::errc::file_exists) {
                return LINGLONG_ERR(fmt::format("couldn't create symlink from {} to {}",
                                                oldLayerPath.string(),
                                                newLayerPath.string()),
                                    ec);
            }
        }

        auto synced = utils::syncDirectory(layers);
        if (!synced) {
            return LINGLONG_ERR("cannot sync migrated layer links", synced);
        }
    } else {
        LogW("layers not found: {}", layers);
    }

    if (!refsToCreate.empty()) {
        if (ostree_repo_prepare_transaction(repo, nullptr, nullptr, &gErr) == FALSE) {
            return LINGLONG_ERR(fmt::format("failed to prepare transaction: {}", gErr->message));
        }

        for (auto [ref, checksum] : refsToCreate) {
            ostree_repo_transaction_set_ref(repo,
                                            data.repoName.c_str(),
                                            ref.data(),
                                            checksum.data());
        }

        if (ostree_repo_commit_transaction(repo, nullptr, nullptr, &gErr) == 0) {
            return LINGLONG_ERR(fmt::format("failed to commit transaction: {}", gErr->message));
        }
    }

    // Keep the old refs until every replacement is committed. A retry can finish any
    // remaining deletions without losing the only ref to a commit.
    for (const auto &[ref, checksum] : legacyRefs) {
        if (!ostree_repo_set_ref_immediate(repo, nullptr, ref.data(), nullptr, nullptr, &gErr)) {
            return LINGLONG_ERR(
              fmt::format("failed to remove legacy ref {}: {}", ref, gErr->message));
        }
    }

    return LINGLONG_OK;
}

// Recover each reference independently. Only the package manager enforces a
// single application version during installation and pruning.
void selectInstalledLayers(std::vector<LayerItem> &layers)
{
    std::map<std::string, std::map<std::string, LayerItem *>> groups;
    for (auto &layer : layers) {
        if (layer.state != LayerState::Ready) {
            continue;
        }
        auto ref = package::Reference::fromPackageInfo(layer.info);
        if (!ref) {
            continue;
        }
        auto &slot = groups[ref->toString()][layer.info.packageInfoV2Module];
        if (!slot || !isAvailable(*slot) || isAvailable(layer)) {
            if (slot) {
                slot->deleted = true;
            }
            slot = &layer;
        } else {
            layer.deleted = true;
        }
    }
    for (auto &[name, group] : groups) {
        auto main = group.find("binary");
        if (main == group.end()) {
            main = group.find("runtime");
        }
        if (main != group.end() && isAvailable(*main->second)) {
            continue;
        }
        for (auto &[module, layer] : group) {
            layer->deleted = true;
        }
    }
}

} // namespace

utils::error::Result<bool> detail::migrateLegacyLayout(::OstreeRepo *repo,
                                                       const std::filesystem::path &root,
                                                       const api::types::v1::RepoConfigV2 &config)
{
    LINGLONG_TRACE("migrate refs and directories from before 1.7");

    std::error_code ec;
    const auto marker = root / ".version";
    std::string programVersion = "1.5.0";
    if (std::filesystem::exists(marker, ec)) {
        auto contents = utils::readFile(marker);
        if (!contents) {
            return LINGLONG_ERR(contents);
        }
        programVersion = std::move(*contents);
    } else if (ec) {
        return LINGLONG_ERR("cannot inspect repository version", ec);
    }

    if (programVersion == LINGLONG_VERSION) {
        return false;
    }

    auto parsed = detail::parseVersion(programVersion);
    if (!parsed) {
        return LINGLONG_ERR("invalid repository program version: " + programVersion);
    }

    if (!(*parsed < Version{ 1, 7, 0 })) {
        return true;
    }

    const auto &remote = getDefaultRepo(config);
    auto migrated = migrateRef(repo, { root, remote.name });
    if (!migrated) {
        return LINGLONG_ERR("cannot migrate legacy repository layout", migrated);
    }
    return true;
}

utils::error::Result<void> OSTreeRepo::migrateState(std::vector<LayerItem> layers)
{
    LINGLONG_TRACE("migrate legacy repository state");

    api::types::v1::RepositoryCache snapshot{
        .config = cfg,
        .llVersion = LINGLONG_VERSION,
        .version = RepoCache::currentVersion,
    };

    std::unordered_set<std::string> seen;
    for (auto &item : layers) {
        if (!package::Reference::fromPackageInfo(item.info)
            || !ostree_validate_checksum_string(item.commit.c_str(), nullptr)) {
            LogW("Skipping invalid legacy layer {}", item.commit);
            continue;
        }
        if (seen.insert(item.commit).second) {
            item.state = LayerState::Ready;
            snapshot.layers.push_back(std::move(item));
        }
    }
    selectInstalledLayers(snapshot.layers);

    cache = std::make_unique<RepoCache>(cacheFilePath());
    auto staged = cache->replaceSnapshot(std::move(snapshot));
    if (!staged) {
        return LINGLONG_ERR(staged);
    }
    auto committed = cache->commit();
    if (!committed) {
        return LINGLONG_ERR("cannot save migrated repository", committed);
    }
    return LINGLONG_OK;
}

utils::error::Result<void>
OSTreeRepo::recoverCache(const RepositoryWriteLock &writeLock,
                         const api::types::v1::RepoConfigV2 &recoveredConfig) noexcept
{
    LINGLONG_TRACE("recover missing repository state");
    if (!writeLock.owns(repoDir)) {
        return LINGLONG_ERR("cannot lock repository");
    }
    auto layers = scanOstreeLayers();
    if (!layers) {
        return LINGLONG_ERR(layers);
    }
    std::vector<LayerItem> recovered;
    for (auto &item : *layers) {
        if (package::Reference::fromPackageInfo(item.info)) {
            item.state = LayerState::Ready;
            recovered.push_back(std::move(item));
        }
    }
    selectInstalledLayers(recovered);
    // Retired layers remain addressable for cleanup but have no deployment to prepare.
    std::vector<LayerItem> retired;
    auto unselected = std::stable_partition(recovered.begin(), recovered.end(), isAvailable);
    retired.assign(unselected, recovered.end());
    recovered.erase(unselected, recovered.end());
    for (auto &item : recovered) {
        auto directory = prepareLayerDirectory(item);
        if (!directory) {
            return LINGLONG_ERR("cannot restore layer " + item.commit, directory);
        }
        item.state = LayerState::CheckingOut;
    }
    auto finished = finishLayers(writeLock, recovered);
    if (!finished) {
        return LINGLONG_ERR(finished);
    }
    recovered.insert(recovered.end(), retired.begin(), retired.end());
    cache = std::make_unique<RepoCache>(cacheFilePath());
    auto initialized = cache->initialize(recoveredConfig, std::move(recovered));
    if (!initialized) {
        return LINGLONG_ERR(initialized);
    }
    auto published = publishRepositoryViews(writeLock);
    if (!published) {
        return LINGLONG_ERR(published);
    }
    // Publish only a fully prepared snapshot. Until this commit, retries still enter
    // recovery because no intermediate state file has been written.
    auto committed = cache->commit();
    if (!committed) {
        return LINGLONG_ERR("cannot save recovered repository", committed);
    }
    return LINGLONG_OK;
}

utils::error::Result<void>
OSTreeRepo::publishRepositoryViews(const RepositoryWriteLock &writeLock) noexcept
{
    LINGLONG_TRACE("publish default repository views before committing state");
    const auto layers = queryLayers(LayerQuery::available());
    auto views = selectDefaultViews(layers);
    if (!views) {
        return LINGLONG_ERR(views);
    }
    auto exported = exportAllEntries(writeLock, layers, *views);
    if (!exported) {
        return LINGLONG_ERR("cannot publish prepared repository views", exported);
    }
    auto marked = utils::writeFile(getEntriesDir() / ".version", LINGLONG_EXPORT_VERSION);
    if (!marked) {
        return LINGLONG_ERR(marked);
    }
    return LINGLONG_OK;
}
} // namespace linglong::repo
