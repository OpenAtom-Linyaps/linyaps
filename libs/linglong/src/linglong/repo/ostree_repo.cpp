/*
 * SPDX-FileCopyrightText: 2022 - 2026 UnionTech Software Technology Co., Ltd.
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#include "ostree_repo.h"

#include "api/ClientAPI.h"
#include "configure.h"
#include "linglong/api/types/v1/ExportDirs.hpp"
#include "linglong/api/types/v1/Generators.hpp" // IWYU pragma: keep
#include "linglong/api/types/v1/PackageInfoV2.hpp"
#include "linglong/api/types/v1/Repo.hpp"
#include "linglong/api/types/v1/RepositoryCacheLayersItem.hpp"
#include "linglong/common/constants.h"
#include "linglong/common/error.h"
#include "linglong/common/formatter.h"
#include "linglong/common/gkeyfile_wrapper.h"
#include "linglong/common/strings.h"
#include "linglong/common/version.h"
#include "linglong/package/fuzzy_reference.h"
#include "linglong/package/layer_dir.h"
#include "linglong/package/reference.h"
#include "linglong/package_manager/package_task.h"
#include "linglong/repo/config.h"
#include "linglong/repo/http2.h"
#include "linglong/repo/layer_utils.h"
#include "linglong/repo/migrate.h"
#include "linglong/utils/cmd.h"
#include "linglong/utils/env.h"
#include "linglong/utils/error/error.h"
#include "linglong/utils/file.h"
#include "linglong/utils/finally/finally.h"
#include "linglong/utils/log/log.h"
#include "linglong/utils/serialize/json.h"
#include "linglong/utils/serialize/packageinfo_handler.h"
#include "linglong/utils/temporary_directory.h"
#include "linglong/utils/transaction.h"
#include "linglong/utils/unique_fd.h"

#include <gio/gio.h>
#include <glib.h>
#include <nlohmann/json.hpp>
#include <ostree-repo.h>

#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QEventLoop>
#include <QProcess>
#include <QTemporaryDir>
#include <QTimer>
#include <QtGlobal>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace linglong::repo {

namespace {

constexpr std::string_view elfVerifyPath = "share/deepin-elf-verify";

// Three components keep checksum pins out of module discovery and migration.
constexpr std::string_view downloadRefPrefix = "linglong/downloads/";

std::string downloadRef(const std::string &commit)
{
    return std::string(downloadRefPrefix) + commit;
}

struct ostreeUserData
{
    guint64 last_bytes_transferred{ 0 };
    char *ostree_status{ nullptr };
    service::Task *taskContext{ nullptr };

    ~ostreeUserData() { g_clear_pointer(&ostree_status, g_free); }
};

void progress_changed(OstreeAsyncProgress *progress, gpointer user_data)
{
    auto *data = static_cast<ostreeUserData *>(user_data);
    g_clear_pointer(&data->ostree_status, g_free);

    gboolean caught_error{ false };
    guint fetched{ 0 };
    guint requested{ 0 };
    guint64 bytes_transferred{ 0 };

    ostree_async_progress_get(progress,
                              "fetched",
                              "u",
                              &fetched,
                              "requested",
                              "u",
                              &requested,
                              "caught-error",
                              "b",
                              &caught_error,
                              "bytes-transferred",
                              "t",
                              &bytes_transferred,
                              "status",
                              "s",
                              &data->ostree_status,
                              nullptr);

    // report bytes transferred
    const auto arrived = bytes_transferred - data->last_bytes_transferred;
    data->last_bytes_transferred = bytes_transferred;
    if (arrived > 0) {
        data->taskContext->reportDataArrived(arrived);
    }

    // report actual fetched and requested data
    if (requested > 0) {
        data->taskContext->reportDataHandled(fetched, requested);
    }
}

std::string ostreeRefFromLayerItem(const api::types::v1::RepositoryCacheLayersItem &layer)
{
    std::string refspec = layer.info.channel + "/" + layer.info.id + "/" + layer.info.version + "/"
      + layer.info.arch.front() + "/" + layer.info.packageInfoV2Module;

    return refspec;
}

std::string ostreeRefSpecFromLayerItem(const api::types::v1::RepositoryCacheLayersItem &layer)
{
    std::string refspec = layer.repo + ":" + ostreeRefFromLayerItem(layer);
    return refspec;
}

std::string referenceKey(const api::types::v1::RepositoryCacheLayersItem &layer)
{
    std::string arch;
    if (!layer.info.arch.empty()) {
        arch = layer.info.arch.front();
    }
    // Group modules by channel, ID, version, and architecture.
    return fmt::format("{}:{}/{}/{}", layer.info.channel, layer.info.id, layer.info.version, arch);
}

// Both primary names replace the same module. Keep the actual name in metadata and refs.
std::string moduleKey(const std::string &name)
{
    return isPrimaryModule(name) ? "binary" : name;
}

LayerQuery moduleCandidates(const package::Reference &ref, const std::string &module)
{
    auto query = LayerQuery::all();
    query.reference(ref);
    if (isPrimaryModule(module)) {
        query.primary();
    } else {
        query.module(module);
    }
    return query;
}

std::string ostreeSpecFromReference(const package::Reference &ref,
                                    const std::optional<std::string> &repo = std::nullopt,
                                    std::string module = "binary") noexcept
{
    if (module == "binary") {
        module = "runtime";
    }

    auto spec = ref.channel + "/" + ref.id + "/" + ref.version.toString() + "/"
      + ref.arch.toString() + "/" + module;

    if (repo) {
        spec = repo.value() + ":" + spec;
    }
    return spec;
}

std::string ostreeSpecFromReferenceV2(const package::Reference &ref,
                                      const std::optional<std::string> &repo = std::nullopt,
                                      std::string module = "binary") noexcept
{
    auto ret = ref.channel + "/" + ref.id + "/" + ref.version.toString() + "/" + ref.arch.toString()
      + "/" + module;

    if (repo) {
        ret = repo.value() + ":" + ret;
    }
    return ret;
}

utils::error::Result<QString> commitDirToRepo(std::vector<GFile *> dirs, OstreeRepo *repo) noexcept
{
    Q_ASSERT(dirs.size() >= 1);
    Q_ASSERT(repo != nullptr);

    LINGLONG_TRACE("commit to ostree linglong repo");

    g_autoptr(GError) gErr = nullptr;
    utils::Transaction transaction;
    if (ostree_repo_prepare_transaction(repo, NULL, NULL, &gErr) == FALSE) {
        return LINGLONG_ERR(fmt::format("ostree_repo_prepare_transaction {}", ptr_view(gErr)));
    }

    transaction.addRollBack([repo]() noexcept {
        g_autoptr(GError) gErr = nullptr;
        if (ostree_repo_abort_transaction(repo, nullptr, &gErr) == FALSE) {
            LogE("ostree_repo_abort_transaction {}", ptr_view(gErr));
        }
    });

    g_autoptr(OstreeMutableTree) mtree = ostree_mutable_tree_new();
    g_autoptr(OstreeRepoCommitModifier) modifier = nullptr;
    modifier =
      ostree_repo_commit_modifier_new(OSTREE_REPO_COMMIT_MODIFIER_FLAGS_CANONICAL_PERMISSIONS,
                                      nullptr,
                                      nullptr,
                                      nullptr);
    Q_ASSERT(modifier != nullptr);
    if (modifier == nullptr) {
        return LINGLONG_ERR("ostree_repo_commit_modifier_new return a nullptr");
    }

    for (auto *dir : dirs) {
        if (ostree_repo_write_directory_to_mtree(repo, dir, mtree, modifier, nullptr, &gErr)
            == FALSE) {
            return LINGLONG_ERR(
              fmt::format("ostree_repo_write_directory_to_mtree {}", ptr_view(gErr)));
        }
    }

    g_autoptr(GFile) file = nullptr;
    if (ostree_repo_write_mtree(repo, mtree, &file, nullptr, &gErr) == FALSE) {
        return LINGLONG_ERR(fmt::format("ostree_repo_write_mtree {}", ptr_view(gErr)));
    }

    g_autofree char *commit = nullptr;
    if (ostree_repo_write_commit(repo,
                                 nullptr,
                                 nullptr,
                                 nullptr,
                                 nullptr,
                                 OSTREE_REPO_FILE(file),
                                 &commit,
                                 NULL,
                                 &gErr)
        == FALSE) {
        return LINGLONG_ERR(fmt::format("ostree_repo_write_commit {}", ptr_view(gErr)));
    }

    if (ostree_repo_commit_transaction(repo, NULL, NULL, &gErr) == FALSE) {
        return LINGLONG_ERR(fmt::format("ostree_repo_commit_transaction {}", ptr_view(gErr)));
    }
    transaction.commit();

    return commit;
}

utils::error::Result<void>
updateOstreeRepoConfig(OstreeRepo *repo,
                       const linglong::api::types::v1::RepoConfigV2 &config,
                       const QString &parent = "") noexcept
{
    LINGLONG_TRACE("update configuration");

    g_autoptr(GError) gErr = nullptr;

    g_auto(GStrv) remoteNames = ostree_repo_remote_list(repo, nullptr);

    // 删除全部仓库
    if (remoteNames != nullptr) {
        for (auto remoteName = remoteNames; *remoteName != nullptr; remoteName++) {
            if (ostree_repo_remote_change(repo,
                                          nullptr,
                                          OSTREE_REPO_REMOTE_CHANGE_DELETE,
                                          *remoteName,
                                          nullptr,
                                          nullptr,
                                          nullptr,
                                          &gErr)
                == FALSE) {
                return LINGLONG_ERR(fmt::format("ostree_repo_remote_change {}", ptr_view(gErr)));
            }
        }
    }

    for (const auto &repoCfg : config.repos) {
        const std::string &remoteUrl = repoCfg.url + "/repos/" + repoCfg.name;
        g_autoptr(GVariant) options = NULL;
        GVariantBuilder builder;
        g_variant_builder_init(&builder, G_VARIANT_TYPE("a{sv}"));
        g_variant_builder_add(&builder, "{sv}", "gpg-verify", g_variant_new_boolean(FALSE));
        // Decide http2 by the runtime libcurl version so the GOAWAY retry fix
        // (https://github.com/curl/curl/issues/11859) is taken into account.
        g_variant_builder_add(&builder,
                              "{sv}",
                              "http2",
                              g_variant_new_boolean(curlRuntimeSupportsHttp2()));
        // add contenturl to use mirrorlist
        if (repoCfg.mirrorEnabled.value_or(false)) {
            auto mirrorlist = std::string("mirrorlist=") + repoCfg.url + "/api/v2/mirrors/stable";
            if (repoCfg.region.has_value() && !repoCfg.region->empty()) {
                mirrorlist += "?region=" + *repoCfg.region;
            }
            g_variant_builder_add(&builder,
                                  "{sv}",
                                  "contenturl",
                                  g_variant_new_string(mirrorlist.c_str()));
        }
        options = g_variant_ref_sink(g_variant_builder_end(&builder));

        if (ostree_repo_remote_change(repo,
                                      nullptr,
                                      OSTREE_REPO_REMOTE_CHANGE_ADD,
                                      repoCfg.alias.value_or(repoCfg.name).c_str(),
                                      remoteUrl.c_str(),
                                      options,
                                      nullptr,
                                      &gErr)
            == FALSE) {
            return LINGLONG_ERR(fmt::format("ostree_repo_remote_change {}", ptr_view(gErr)));
        }
    }

    GKeyFile *configKeyFile = ostree_repo_get_config(repo);
    Q_ASSERT(configKeyFile != nullptr);

    g_key_file_set_string(configKeyFile, "core", "min-free-space-size", "600MB");
    if (!parent.isEmpty()) {
        QDir parentDir = parent;
        Q_ASSERT(parentDir.exists());
        g_key_file_set_string(configKeyFile, "core", "parent", parentDir.absolutePath().toUtf8());
    }

    if (ostree_repo_write_config(repo, configKeyFile, &gErr) == FALSE) {
        return LINGLONG_ERR(fmt::format("ostree_repo_write_config {}", ptr_view(gErr)));
    }

    return LINGLONG_OK;
}

// Brings the persisted http2 option of every remote in line with the runtime
// libcurl version. Only writes when a remote differs, so existing installs
// regain HTTP/2 after upgrading to a fixed libcurl without extra I/O on every
// startup. Failures are logged and never block the repository open.
void reconcileHttp2Config(OstreeRepo *repo) noexcept
{
    g_autoptr(GError) gErr = nullptr;

    g_auto(GStrv) remoteNames = ostree_repo_remote_list(repo, nullptr);
    if (remoteNames == nullptr) {
        return;
    }

    const gboolean desired = curlRuntimeSupportsHttp2() ? TRUE : FALSE;

    GKeyFile *configKeyFile = ostree_repo_get_config(repo);
    if (configKeyFile == nullptr) {
        LogW("failed to get config for http2 reconcile");
        return;
    }

    bool changed = false;
    for (auto remoteName = remoteNames; *remoteName != nullptr; remoteName++) {
        gboolean http2 = FALSE;
        g_autoptr(GError) optionErr = nullptr;
        if (ostree_repo_get_remote_boolean_option(repo,
                                                  *remoteName,
                                                  "http2",
                                                  TRUE,
                                                  &http2,
                                                  &optionErr)
            == FALSE) {
            LogW("failed to read http2 option of remote {}: {}", *remoteName, ptr_view(optionErr));
            continue;
        }

        if (http2 == desired) {
            continue;
        }

        g_autofree char *group = g_strdup_printf("remote \"%s\"", *remoteName);
        g_key_file_set_boolean(configKeyFile, group, "http2", desired);
        changed = true;
    }

    if (!changed) {
        return;
    }

    if (ostree_repo_write_config(repo, configKeyFile, &gErr) == FALSE) {
        LogW("failed to write http2 reconcile config: {}", ptr_view(gErr));
    }
}

utils::error::Result<OstreeRepo *>
createOstreeRepo(const std::filesystem::path &location,
                 const linglong::api::types::v1::RepoConfigV2 &config,
                 const QString &parent = "") noexcept
{
    LINGLONG_TRACE(fmt::format("create ostree repo at {}", location));

    g_autoptr(GError) gErr = nullptr;
    g_autoptr(GFile) repoPath = nullptr;
    g_autoptr(OstreeRepo) ostreeRepo = nullptr;

    auto result = utils::ensureDirectory(location);
    if (!result) {
        return LINGLONG_ERR(result);
    }

    repoPath = g_file_new_for_path(location.c_str());
    ostreeRepo = ostree_repo_new(repoPath);
    assert(ostreeRepo != nullptr);

    if (ostree_repo_create(ostreeRepo, OSTREE_REPO_MODE_BARE_USER_ONLY, nullptr, &gErr) == FALSE) {
        return LINGLONG_ERR(fmt::format("ostree_repo_create {}", ptr_view(gErr)));
    }

    result = updateOstreeRepoConfig(ostreeRepo, config, parent);
    if (!result) {
        return LINGLONG_ERR(result);
    }

    return static_cast<OstreeRepo *>(g_steal_pointer(&ostreeRepo));
}

// The OSTree config and initial directory entries must survive publication of states.json.
utils::error::Result<void> syncOstreeLayout(const std::filesystem::path &root)
{
    LINGLONG_TRACE("sync new ostree repository");
    utils::fd::UniqueFd config{ ::open((root / "config").c_str(), O_RDONLY | O_CLOEXEC) };
    if (!config) {
        return LINGLONG_ERR("open ostree config for syncing",
                            std::error_code(errno, std::generic_category()));
    }
    auto synced = utils::fsyncRetry(config.get());
    if (!synced) {
        return LINGLONG_ERR(synced);
    }
    return utils::syncDirectory(root);
}

utils::error::Result<bool> semanticMatch(const package::FuzzyReference &fuzzy,
                                         const api::types::v1::PackageInfoV2 &record) noexcept
{
    LINGLONG_TRACE("semanticMatch");

    auto version = package::Version::parse(record.version);
    if (!version) {
        return LINGLONG_ERR(version);
    }

    auto arch = package::Architecture::parse(record.arch[0]);
    if (!arch) {
        return LINGLONG_ERR(arch);
    }

    auto reference = package::Reference::create(record.channel, record.id, *version, *arch);
    if (!reference) {
        return LINGLONG_ERR(reference);
    }

    return reference->semanticMatch(fuzzy);
}

} // namespace

utils::error::Result<package::Reference>
uniqueReference(const std::vector<package::Reference> &candidates) noexcept
{
    LINGLONG_TRACE("resolve a unique local reference");

    if (candidates.empty()) {
        return LINGLONG_ERR("package not found", utils::error::ErrorCode::AppNotFoundFromLocal);
    }
    if (candidates.size() > 1) {
        std::set<std::string> refs;
        for (const auto &ref : candidates) {
            refs.insert(ref.toString());
        }
        if (refs.size() > 1) {
            return LINGLONG_ERR(common::strings::join({ refs.begin(), refs.end() }, '\n'),
                                utils::error::ErrorCode::AmbiguousReference);
        }
    }
    return candidates.front();
}

namespace {

package::FuzzyReference withDefaultChannel(package::FuzzyReference query)
{
    if (!query.channel) {
        query.channel = common::default_channel;
    }
    return query;
}

package::FuzzyReference normalizeRequirement(const package::FuzzyReference &request)
{
    return withDefaultChannel(
      request.withFallbackArch(package::Architecture::currentCPUArchitecture()));
}

package::FuzzyReference normalizeLocalRequest(const package::FuzzyReference &request,
                                              LocalResolvePolicy policy)
{
    if (policy == LocalResolvePolicy::Requirement) {
        return normalizeRequirement(request);
    }
    return request.withFallbackArch(package::Architecture::currentCPUArchitecture());
}

const LayerItem *layerPointer(const LayerItem &layer) noexcept
{
    return &layer;
}

const LayerItem *layerPointer(const LayerItem *layer) noexcept
{
    return layer;
}

template <typename Candidate>
utils::error::Result<package::Reference>
resolveLocalFromCandidateLayers(const std::vector<Candidate> &layers,
                                const package::FuzzyReference &fuzzy,
                                LocalResolvePolicy policy) noexcept
{
    LINGLONG_TRACE("resolve local reference " + fuzzy.toString());

    const auto arch = fuzzy.arch->toString();
    bool hasCandidate = false;
    for (const auto &candidate : layers) {
        const auto *layer = layerPointer(candidate);
        if (layer == nullptr) {
            continue;
        }
        const auto &info = layer->info;
        if (info.id != fuzzy.id) {
            continue;
        }
        if (fuzzy.channel && *fuzzy.channel != info.channel) {
            continue;
        }
        if (info.arch.empty() || info.arch.front() != arch) {
            continue;
        }

        hasCandidate = true;
        if (fuzzy.version && !fuzzy.version->empty() && info.version != *fuzzy.version) {
            if (policy == LocalResolvePolicy::Target) {
                continue;
            }
            auto version = package::Version::parse(info.version);
            if (!version) {
                return LINGLONG_ERR(version);
            }
            if (!version->semanticMatch(*fuzzy.version)) {
                continue;
            }
        }
        return package::Reference::fromPackageInfo(info);
    }

    if (!hasCandidate) {
        return LINGLONG_ERR("package not found:" + fuzzy.toString(),
                            utils::error::ErrorCode::AppNotFoundFromLocal);
    }
    return LINGLONG_ERR("compatible layer not found",
                        utils::error::ErrorCode::LayerCompatibilityError);
}

} // namespace

bool matchesRequirement(const package::Reference &ref,
                        const package::FuzzyReference &requirement) noexcept
{
    return ref.semanticMatch(normalizeRequirement(requirement));
}

std::string describeRequirement(const package::FuzzyReference &requirement)
{
    return normalizeRequirement(requirement).toString();
}

utils::error::Result<package::Reference>
resolveLocalFromLayers(const std::vector<LayerItem> &layers,
                       const package::FuzzyReference &request,
                       LocalResolvePolicy policy) noexcept
{
    return resolveLocalFromCandidateLayers(layers, normalizeLocalRequest(request, policy), policy);
}

utils::error::Result<package::Reference>
resolveLocalFromLayers(const std::vector<const LayerItem *> &layers,
                       const package::FuzzyReference &request,
                       LocalResolvePolicy policy) noexcept
{
    return resolveLocalFromCandidateLayers(layers, normalizeLocalRequest(request, policy), policy);
}

utils::error::Result<package::Reference> OSTreeRepo::resolveLocal(
  const package::FuzzyReference &request, LocalResolvePolicy policy) const noexcept
{
    const auto fuzzy = normalizeLocalRequest(request, policy);
    const auto layers = queryLayers(LayerQuery::available()
                                      .primary()
                                      .id(fuzzy.id)
                                      .channel(fuzzy.channel)
                                      .architecture(fuzzy.arch->toString()));
    return resolveLocalFromCandidateLayers(layers, fuzzy, policy);
}

utils::error::Result<api::types::v1::PackageInfoV2> RefMetaData::getPackageInfo() const noexcept
{
    LINGLONG_TRACE(fmt::format("getPackageInfo from rev {}", rev));

    if (packageInfoContent.empty()) {
        return LINGLONG_ERR("package info is not provided");
    }

    return utils::serialize::parsePackageInfo(packageInfoContent);
}

utils::error::Result<void> OSTreeRepo::releaseDownloadRef(const std::string &commit) noexcept
{
    if (!ostree_validate_checksum_string(commit.c_str(), nullptr)) {
        return LINGLONG_OK;
    }
    return removeOstreeRef("local", downloadRef(commit), commit);
}

utils::error::Result<void> OSTreeRepo::removeOstreeRef(const std::string &remote,
                                                       const std::string &ref,
                                                       const std::string &commit) noexcept
{
    LINGLONG_TRACE("remove ostree refspec from repository");

    auto refspec = remote.empty() ? ref : remote + ":" + ref;

    g_autoptr(GError) gErr = nullptr;
    g_autofree char *rev{ nullptr };

    if (ostree_repo_resolve_rev_ext(this->ostreeRepo.get(),
                                    refspec.c_str(),
                                    FALSE,
                                    OstreeRepoResolveRevExtFlags::OSTREE_REPO_RESOLVE_REV_EXT_NONE,
                                    &rev,
                                    &gErr)) {
        if (commit != rev) {
            LogD("skip unset ref on mismatched commit");
            return LINGLONG_OK;
        }

        if (ostree_repo_set_ref_immediate(this->ostreeRepo.get(),
                                          remote.c_str(),
                                          ref.c_str(),
                                          nullptr,
                                          nullptr,
                                          &gErr)
            == FALSE) {
            return LINGLONG_ERR(fmt::format("ostree_repo_set_ref_immediate {}", ptr_view(gErr)));
        }
    }

    return LINGLONG_OK;
}

utils::error::Result<void>
OSTreeRepo::removeOstreeRef(const api::types::v1::RepositoryCacheLayersItem &layer) noexcept
{
    return this->removeOstreeRef(layer.repo, ostreeRefFromLayerItem(layer), layer.commit);
}

static utils::error::Result<bool> hasDeployment(const std::filesystem::path &directory)
{
    LINGLONG_TRACE("check deployment directory");
    std::error_code ec;
    const bool present = std::filesystem::is_directory(directory, ec);
    if (ec && ec != std::errc::no_such_file_or_directory && ec != std::errc::not_a_directory) {
        return LINGLONG_ERR("inspect deployment " + directory.string(), ec);
    }
    return present;
}

utils::error::Result<package::LayerDir>
OSTreeRepo::prepareLayerDirectory(const LayerItem &item) noexcept
{
    LINGLONG_TRACE("prepare module directory from an acquired commit");
    const auto directory = layerPath(item.commit);
    auto present = hasDeployment(directory);
    if (!present) {
        return LINGLONG_ERR(present);
    }
    if (!*present) {
        return handleRepositoryUpdate(item);
    }

    package::LayerDir deployed{ directory };
    if (item.state == LayerState::CheckingOut) {
        // The state may have survived a power loss with only part of the checkout.
        // Keep a complete deployment when retrying a later export or cache failure.
        std::error_code ec;
        const bool hasFiles = std::filesystem::is_directory(deployed.filesDirPath(), ec);
        if (ec && ec != std::errc::no_such_file_or_directory && ec != std::errc::not_a_directory) {
            return LINGLONG_ERR("inspect layer files", ec);
        }
        auto info = deployed.info();
        if (!hasFiles || !info || info->id != item.info.id || info->kind != item.info.kind
            || info->version != item.info.version || info->channel != item.info.channel
            || info->arch != item.info.arch
            || info->packageInfoV2Module != item.info.packageInfoV2Module) {
            return handleRepositoryUpdate(item);
        }
        // A previous attempt may have failed after rename but before the directory sync.
        auto synced = utils::syncDirectory(directory.parent_path());
        if (!synced) {
            return LINGLONG_ERR(synced);
        }
    }
    return deployed;
}

utils::error::Result<package::LayerDir>
OSTreeRepo::handleRepositoryUpdate(const LayerItem &layer) noexcept
{
    std::string refspec = ostreeRefSpecFromLayerItem(layer);
    LINGLONG_TRACE(fmt::format("checkout {} from ostree repository to layers dir", refspec));

    const auto layerDir = layerPath(layer.commit);
    if (!layerDir.is_absolute()) {
        return LINGLONG_ERR(fmt::format("layer directory must be absolute: {}", layerDir));
    }

    std::error_code ec;
    const bool created = std::filesystem::create_directories(layerDir.parent_path(), ec);
    if (ec) {
        return LINGLONG_ERR(
          fmt::format("failed to create layers directory {}", layerDir.parent_path()),
          ec);
    }

    if (created) {
        auto synced = utils::syncDirectory(layerDir.parent_path().parent_path());
        if (!synced) {
            return LINGLONG_ERR(synced);
        }
    }

    // Directory presence signals a finished checkout, so publish only after checkout succeeds.
    // The repository write lock serializes checkouts, including retries after interruption.
    const auto staging = layerDir.parent_path() / ".checkout";
    std::filesystem::remove_all(staging, ec);
    if (ec) {
        return LINGLONG_ERR("clean interrupted layer checkout", ec);
    }

    int root = open("/", O_DIRECTORY);
    auto _ = utils::finally::finally([root]() {
        close(root);
    });

    const auto path = staging.relative_path();
    g_autoptr(GError) gErr = nullptr;
    if (ostree_repo_checkout_at(this->ostreeRepo.get(),
                                nullptr,
                                root,
                                path.c_str(),
                                layer.commit.c_str(),
                                nullptr,
                                &gErr)
        == FALSE) {
        return LINGLONG_ERR(
          fmt::format("ostree_repo_checkout_at {} {}", path.string(), ptr_view(gErr)));
    }

    auto synced = utils::syncDirectory(staging);
    if (!synced) {
        return LINGLONG_ERR(synced);
    }
    std::filesystem::remove_all(layerDir, ec);
    if (ec) {
        return LINGLONG_ERR(fmt::format("failed to remove layer directory {}", layerDir), ec);
    }
    std::filesystem::rename(staging, layerDir, ec);
    if (ec) {
        return LINGLONG_ERR("publish layer checkout", ec);
    }
    synced = utils::syncDirectory(layerDir.parent_path());
    if (!synced) {
        return LINGLONG_ERR(synced);
    }
    return package::LayerDir{ layerDir };
}

std::filesystem::path OSTreeRepo::ostreeRepoDir() const noexcept
{
    return repoDir / "repo";
}

std::filesystem::path OSTreeRepo::cacheFilePath() const noexcept
{
    return repoDir / "states.json";
}

std::filesystem::path OSTreeRepo::configFilePath() const noexcept
{
    return repoDir / "config.yaml";
}

OSTreeRepo::OSTreeRepo(std::filesystem::path path) noexcept
    : repoDir(std::move(path))
{
}

utils::error::Result<void>
OSTreeRepo::openExisting(api::types::v1::RepoConfigV2 persistedConfig) noexcept
{
    LINGLONG_TRACE("open existing repo");

    auto opened = openOstree();
    if (!opened) {
        return LINGLONG_ERR(opened);
    }

    auto result = loadCache();
    if (!result) {
        return LINGLONG_ERR(result);
    }

    this->cfg = std::move(persistedConfig);
    return LINGLONG_OK;
}

utils::error::Result<OSTreeStorageState> OSTreeRepo::inspectOSTreeRepo() noexcept
{
    LINGLONG_TRACE("inspect ostree repository");
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(ostreeRepoDir(), ec);
    if (status.type() == std::filesystem::file_type::not_found) {
        return OSTreeStorageState::NoExist;
    }
    if (ec) {
        return LINGLONG_ERR("cannot inspect ostree repository", ec);
    }
    auto opened = openOstree();
    if (!opened) {
        return LINGLONG_ERR(opened);
    }
    return OSTreeStorageState::Valid;
}

utils::error::Result<void> OSTreeRepo::openOstree() noexcept
{
    LINGLONG_TRACE("open ostree repository");

    g_autoptr(GError) gErr = nullptr;
    g_autoptr(GFile) repoPath = nullptr;
    g_autoptr(OstreeRepo) ostreeRepo = nullptr;

    repoPath = g_file_new_for_path(ostreeRepoDir().c_str());
    ostreeRepo = ostree_repo_new(repoPath);

    if (ostree_repo_open(ostreeRepo, nullptr, &gErr) == FALSE) {
        return LINGLONG_ERR(fmt::format("open ostree repo failed: {}", ptr_view(gErr)));
    }
    this->ostreeRepo.reset(static_cast<OstreeRepo *>(g_steal_pointer(&ostreeRepo)));
    return LINGLONG_OK;
}

utils::error::Result<void>
OSTreeRepo::createNew(api::types::v1::RepoConfigV2 initialConfig) noexcept
{
    LINGLONG_TRACE("create new repo");

    std::error_code ec;
    const auto ostreeExists = std::filesystem::exists(ostreeRepoDir(), ec);
    if (ec) {
        return LINGLONG_ERR("cannot inspect ostree repository", ec);
    }
    if (ostreeExists) {
        return LINGLONG_ERR("ostree repository already exists");
    }

    const auto cacheExists = std::filesystem::exists(cacheFilePath(), ec);
    if (ec) {
        return LINGLONG_ERR("cannot inspect repository cache", ec);
    }
    if (cacheExists) {
        return LINGLONG_ERR("repository cache already exists");
    }

    const auto staging = repoDir / ".repo.tmp";
    std::filesystem::remove_all(staging, ec);
    if (ec) {
        return LINGLONG_ERR("clean interrupted ostree repository creation", ec);
    }
    auto cleanup = utils::finally::finally([&staging]() {
        std::error_code cleanupError;
        std::filesystem::remove_all(staging, cleanupError);
        if (cleanupError) {
            LogW("failed to remove temporary ostree repository {}: {}",
                 staging.string(),
                 cleanupError.message());
        }
    });

    auto result = createOstreeRepo(staging, initialConfig);
    if (!result) {
        return LINGLONG_ERR(fmt::format("create ostree repo failed: {}", result.error()));
    }
    g_object_unref(*result);

    auto synced = syncOstreeLayout(staging);
    if (!synced) {
        return LINGLONG_ERR(synced);
    }
    std::filesystem::rename(staging, ostreeRepoDir(), ec);
    if (ec) {
        return LINGLONG_ERR("publish new ostree repository", ec);
    }
    synced = utils::syncDirectory(repoDir);
    if (!synced) {
        return LINGLONG_ERR(synced);
    }

    auto opened = openOstree();
    if (!opened) {
        return LINGLONG_ERR(opened);
    }

    auto cacheCreated = createCache(initialConfig);
    if (!cacheCreated) {
        return LINGLONG_ERR(cacheCreated);
    }

    this->cfg = std::move(initialConfig);
    return LINGLONG_OK;
}

utils::error::Result<void> OSTreeRepo::loadCache() noexcept
{
    LINGLONG_TRACE("load repository cache");
    this->cache = std::make_unique<RepoCache>(cacheFilePath());
    auto result = this->cache->load();
    if (!result) {
        return LINGLONG_ERR(result);
    }
    return LINGLONG_OK;
}

utils::error::Result<void> OSTreeRepo::reloadCache() noexcept
{
    LINGLONG_TRACE("reload repository cache at a task boundary");
    RepositoryWriteLock writeLock(repoDir);
    if (!writeLock) {
        return LINGLONG_ERR("cannot lock repository");
    }
    return cache->load();
}

utils::error::Result<void>
OSTreeRepo::createCache(const api::types::v1::RepoConfigV2 &initialConfig) noexcept
{
    LINGLONG_TRACE("create repository cache");
    this->cache = std::make_unique<RepoCache>(cacheFilePath());
    auto initialized = this->cache->initialize(initialConfig);
    if (!initialized) {
        return LINGLONG_ERR(initialized);
    }
    return cache->commit();
}

utils::error::Result<std::vector<LayerItem>> OSTreeRepo::scanOstreeLayers() noexcept
{
    LINGLONG_TRACE("scan layers from ostree repository");
    g_autoptr(GError) gErr = nullptr;
    g_autoptr(GHashTable) refs = nullptr;
    if (!ostree_repo_list_refs(ostreeRepo.get(), nullptr, &refs, nullptr, &gErr)) {
        return LINGLONG_ERR(fmt::format("list refs: {}", ptr_view(gErr)));
    }

    GHashTableIter iter;
    gpointer key = nullptr;
    gpointer value = nullptr;
    g_hash_table_iter_init(&iter, refs);
    std::vector<std::pair<std::string, std::string>> sortedRefs;
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        sortedRefs.emplace_back(static_cast<const char *>(key), static_cast<const char *>(value));
    }

    // Keep the first module refspec as the source of each commit, independent of hash order.
    std::sort(sortedRefs.begin(), sortedRefs.end());

    std::set<std::string> seenCommits;
    std::vector<LayerItem> layers;
    for (const auto &[refspec, commitID] : sortedRefs) {
        auto branch = std::string_view(refspec);
        auto repo = std::string("local");
        const auto separator = branch.find(':');
        if (separator != std::string_view::npos) {
            repo = branch.substr(0, separator);
            branch.remove_prefix(separator + 1);
        }
        if (common::strings::split(branch, '/').size() != 5) {
            continue;
        }
        if (!seenCommits.insert(commitID).second) {
            continue;
        }

        g_autoptr(GFile) layerRoot = nullptr;
        g_autofree char *commit = nullptr;
        g_clear_error(&gErr);
        if (!ostree_repo_read_commit(ostreeRepo.get(),
                                     commitID.c_str(),
                                     &layerRoot,
                                     &commit,
                                     nullptr,
                                     &gErr)) {
            return LINGLONG_ERR(fmt::format("read commit {}: {}", commitID, ptr_view(gErr)));
        }
        g_autoptr(GFile) infoFile = g_file_resolve_relative_path(layerRoot, "info.json");
        g_autofree gchar *content = nullptr;
        g_clear_error(&gErr);
        if (!g_file_load_contents(infoFile, nullptr, &content, nullptr, nullptr, &gErr)) {
            return LINGLONG_ERR(
              fmt::format("read info.json from {}: {}", commitID, ptr_view(gErr)));
        }
        auto info = utils::serialize::parsePackageInfo(content);
        if (!info) {
            return LINGLONG_ERR(fmt::format("parse info.json from {}", commitID), info);
        }

        LayerItem item{ .commit = commitID,
                        .deleted = false,
                        .info = std::move(*info),
                        .repo = std::move(repo) };
        layers.push_back(std::move(item));
    }
    return layers;
}

utils::error::Result<std::unique_ptr<OSTreeRepo>>
OSTreeRepo::loadFromPath(std::filesystem::path repoRoot) noexcept
{
    LINGLONG_TRACE(fmt::format("load repo from {}", repoRoot));

    // To avoid glib start thread
    // set GIO_USE_VFS to local and GVFS_REMOTE_VOLUME_MONITOR_IGNORE to 1
    utils::EnvironmentVariableGuard gioGuard{ "GIO_USE_VFS", "local" };
    utils::EnvironmentVariableGuard gvfsGuard{ "GVFS_REMOTE_VOLUME_MONITOR_IGNORE", "1" };

    std::error_code ec;
    if (!std::filesystem::exists(repoRoot, ec)) {
        if (ec) {
            return LINGLONG_ERR("cannot inspect repo path", ec);
        }
        return LINGLONG_ERR("repo path doesn't exist");
    }

    auto persistedConfig = linglong::repo::loadConfig(repoRoot / "config.yaml");
    if (!persistedConfig) {
        return LINGLONG_ERR("failed to load config", persistedConfig);
    }

    auto repo = std::unique_ptr<OSTreeRepo>(new OSTreeRepo(std::move(repoRoot)));
    auto err = repo->openExisting(std::move(*persistedConfig));
    if (!err) {
        return LINGLONG_ERR(err);
    }

    return repo;
}

namespace {

// Invalid databases and storage return their diagnostic through Result.
enum class DatabaseState { NoExist, Legacy, Valid };
enum class InitializationAction { CreateNew, Recover, Migrate, Load };

struct DatabaseInspection
{
    DatabaseState state{ DatabaseState::NoExist };
    nlohmann::json metadata;
    std::vector<LayerItem> legacyLayers;
    std::unique_ptr<RepoCache> current;
};

utils::error::Result<DatabaseInspection> inspectDatabase(const std::filesystem::path &path)
{
    LINGLONG_TRACE("inspect repository database");
    std::error_code ec;
    auto status = std::filesystem::symlink_status(path, ec);
    if (status.type() == std::filesystem::file_type::not_found) {
        return DatabaseInspection{};
    }
    if (ec) {
        return LINGLONG_ERR("cannot inspect repository database", ec);
    }
    if (!std::filesystem::is_regular_file(path, ec)) {
        return LINGLONG_ERR("repository database must be a regular file");
    }

    auto source = utils::serialize::LoadJSONFile<nlohmann::json>(path);
    if (!source) {
        return LINGLONG_ERR(source);
    }
    if (!source->is_object()) {
        return LINGLONG_ERR("repository state must be an object");
    }
    auto field = source->find("version");
    const auto *version = field != source->end() ? field->get_ptr<const std::string *>() : nullptr;
    if (!version) {
        return LINGLONG_ERR("repository state version must be a string");
    }

    DatabaseInspection database;
    if (*version == RepoCache::currentVersion) {
        database.current = std::make_unique<RepoCache>(path);
        auto loaded = database.current->loadDocument(*source);
        if (!loaded) {
            return LINGLONG_ERR(loaded);
        }
        database.state = DatabaseState::Valid;
    } else if (*version == "1" || *version == "2") {
        auto records = source->find("layers");
        if (records == source->end()) {
            return LINGLONG_ERR("repository layers are missing");
        }
        auto layers = utils::serialize::LoadJSON<std::vector<LayerItem>>(*records);
        if (!layers) {
            return LINGLONG_ERR(layers);
        }
        database.state = DatabaseState::Legacy;
        database.legacyLayers = std::move(*layers);
    } else {
        return LINGLONG_ERR("unsupported cache version: " + *version);
    }

    // The layers are decoded. Keep the remaining metadata for config fallback.
    source->erase("layers");
    database.metadata = std::move(*source);
    return database;
}

utils::error::Result<InitializationAction> determineAction(DatabaseState database,
                                                           OSTreeStorageState storage)
{
    LINGLONG_TRACE("choose repository initialization");
    if (storage == OSTreeStorageState::NoExist) {
        if (database != DatabaseState::NoExist) {
            return LINGLONG_ERR("repository cache exists but its OSTree repository is missing");
        }
        return InitializationAction::CreateNew;
    }
    switch (database) {
    case DatabaseState::NoExist:
        return InitializationAction::Recover;
    case DatabaseState::Legacy:
        return InitializationAction::Migrate;
    case DatabaseState::Valid:
        return InitializationAction::Load;
    }
    return LINGLONG_ERR("unknown database state");
}

enum class ConfigSource { Local, Database, Initial };

struct ResolvedConfig
{
    api::types::v1::RepoConfigV2 config;
    ConfigSource source;
};

utils::error::Result<ResolvedConfig> resolveConfig(const std::filesystem::path &path,
                                                   const DatabaseInspection &database,
                                                   api::types::v1::RepoConfigV2 initial)
{
    LINGLONG_TRACE("resolve repository config");
    auto local = loadConfig(path);
    if (local) {
        return ResolvedConfig{ std::move(*local), ConfigSource::Local };
    }
    // loadConfig already validated the local config. Validate only the selected fallback.
    ResolvedConfig resolved{ std::move(initial), ConfigSource::Initial };
    if (database.state != DatabaseState::NoExist) {
        auto cached = RepoCache::configFromDocument(database.metadata);
        if (!cached) {
            return LINGLONG_ERR("existing repository has no recoverable configuration", cached);
        }
        resolved = { std::move(*cached), ConfigSource::Database };
    }
    auto validated = validateConfig(resolved.config);
    if (!validated) {
        return LINGLONG_ERR("invalid repo config", validated);
    }
    return resolved;
}

utils::error::Result<void> persistConfig(const std::filesystem::path &root,
                                         OstreeRepo *storage,
                                         const ResolvedConfig &resolved)
{
    LINGLONG_TRACE("persist repository config");
    if (resolved.source == ConfigSource::Local) {
        return LINGLONG_OK;
    }
    if (resolved.source == ConfigSource::Initial && storage) {
        // Recovery must use the same remotes as the new database.
        auto updated = updateOstreeRepoConfig(storage, resolved.config);
        if (!updated) {
            return LINGLONG_ERR(updated);
        }
        auto synced = syncOstreeLayout(root / "repo");
        if (!synced) {
            return LINGLONG_ERR(synced);
        }
    }
    return saveConfig(resolved.config, root / "config.yaml");
}

} // namespace

utils::error::Result<std::unique_ptr<OSTreeRepo>> OSTreeRepo::loadOrCreate(
  std::filesystem::path repoRoot, api::types::v1::RepoConfigV2 initialConfig) noexcept
{
    LINGLONG_TRACE(fmt::format("load or create repo at {}", repoRoot));
    RepositoryWriteLock writeLock(repoRoot);
    if (!writeLock) {
        return LINGLONG_ERR("cannot lock repository");
    }

    utils::EnvironmentVariableGuard gioGuard{ "GIO_USE_VFS", "local" };
    utils::EnvironmentVariableGuard gvfsGuard{ "GVFS_REMOTE_VOLUME_MONITOR_IGNORE", "1" };

    auto repo = std::unique_ptr<OSTreeRepo>(new OSTreeRepo(repoRoot));
    auto database = inspectDatabase(repo->cacheFilePath());
    if (!database) {
        return LINGLONG_ERR(database);
    }
    auto storage = repo->inspectOSTreeRepo();
    if (!storage) {
        return LINGLONG_ERR(storage);
    }
    auto action = determineAction(database->state, *storage);
    if (!action) {
        return LINGLONG_ERR(action);
    }

    auto config = resolveConfig(repo->configFilePath(), *database, std::move(initialConfig));
    if (!config) {
        return LINGLONG_ERR(config);
    }

    bool updateMarker = true;
    if (*storage == OSTreeStorageState::Valid) {
        auto layout = detail::migrateLegacyLayout(repo->ostreeRepo.get(), repoRoot, config->config);
        if (!layout) {
            return LINGLONG_ERR(layout);
        }
        updateMarker = *layout;
    }

    auto saved = persistConfig(repoRoot, repo->ostreeRepo.get(), *config);
    if (!saved) {
        return LINGLONG_ERR(saved);
    }
    repo->cfg = std::move(config->config);

    utils::error::Result<void> initialized;
    switch (*action) {
    case InitializationAction::CreateNew:
        initialized = repo->createNew(repo->cfg);
        break;
    case InitializationAction::Recover:
        initialized = repo->recoverCache(writeLock, repo->cfg);
        break;
    case InitializationAction::Migrate:
        initialized = repo->migrateState(std::move(database->legacyLayers));
        break;
    case InitializationAction::Load:
        repo->cache = std::move(database->current);
        initialized = repo->cache->updateConfig(repo->cfg);
        if (initialized) {
            initialized = repo->cache->commit();
        }
        break;
    }
    if (!initialized) {
        return LINGLONG_ERR(initialized);
    }

    if (*storage == OSTreeStorageState::Valid) {
        reconcileHttp2Config(repo->ostreeRepo.get());
    }

    // Never mark a failed migration as complete.
    if (updateMarker) {
        auto marked = utils::writeFileAtomically(repoRoot / ".version",
                                                 LINGLONG_VERSION,
                                                 common::shared_file_permissions);
        if (!marked) {
            LogW("cannot update repository layout marker: {}", marked.error());
        }
    }

    return repo;
}

const api::types::v1::RepoConfigV2 &OSTreeRepo::getConfig() const noexcept
{
    return cfg;
}

api::types::v1::RepoConfigV2 OSTreeRepo::getOrderedConfig() const noexcept
{
    auto orderCfg = this->cfg;
    orderCfg.repos = repo::getPrioritySortedRepos(this->cfg);
    return orderCfg;
}

std::vector<std::vector<api::types::v1::Repo>> OSTreeRepo::getPriorityGroupedRepos() const noexcept
{
    return repo::getPriorityGroupedRepos(this->cfg);
}

/*
 * @brief Get the repo by repo alias.
 * @param alias the alias of the repo
 * @return repo
 */
utils::error::Result<api::types::v1::Repo>
OSTreeRepo::getRepoByAlias(const std::string &alias) const noexcept
{
    LINGLONG_TRACE("get repo by alias")
    auto repo = this->cfg.repos;
    if (repo.empty()) {
        return LINGLONG_ERR("no repo found");
    }
    auto it = std::find_if(repo.begin(), repo.end(), [&alias](const api::types::v1::Repo &repo) {
        return repo.alias.value_or(repo.name) == alias;
    });
    if (it == repo.end()) {
        return LINGLONG_ERR("no repo found");
    }
    return *it;
}

utils::error::Result<void> OSTreeRepo::setConfig(const api::types::v1::RepoConfigV2 &cfg) noexcept
{
    LINGLONG_TRACE("set config");
    RepositoryWriteLock writeLock(repoDir);
    if (!writeLock) {
        return LINGLONG_ERR("cannot lock repository");
    }
    auto refreshed = cache->load();
    if (!refreshed) {
        return LINGLONG_ERR(refreshed);
    }
    LogD("set config: {}", nlohmann::json(cfg).dump());

    utils::Transaction transaction;
    transaction.addRollBack([this]() noexcept {
        auto loaded = cache->load();
        if (!loaded) {
            LogE("failed to reload repository cache: {}", loaded.error());
        }
    });

    LogI("save config to disk");
    auto result = saveConfig(cfg, configFilePath());
    if (!result) {
        return LINGLONG_ERR(result);
    }
    transaction.addRollBack([this]() noexcept {
        auto result = saveConfig(this->cfg, configFilePath());
        if (!result) {
            LogE("{}", result.error());
        }
    });
    LogI("update ostree repo config");
    result = updateOstreeRepoConfig(this->ostreeRepo.get(), cfg);
    if (!result) {
        return LINGLONG_ERR(result);
    }
    transaction.addRollBack([this]() noexcept {
        auto result = updateOstreeRepoConfig(this->ostreeRepo.get(), this->cfg);
        if (!result) {
            LogE("{}", result.error());
        }
    });
    LogI("update repository cache config");
    if (auto ret = this->cache->updateConfig(cfg); !ret) {
        return LINGLONG_ERR(ret);
    }

    auto committed = cache->commit();
    if (!committed) {
        return LINGLONG_ERR(committed);
    }
    this->cfg = cfg;

    transaction.commit();

    return LINGLONG_OK;
}

utils::error::Result<void> OSTreeRepo::importLayerDir(const package::LayerDir &dir,
                                                      std::vector<std::filesystem::path> overlays,
                                                      LayerView *view,
                                                      AppVersionPolicy appVersionPolicy) noexcept
{
    LINGLONG_TRACE("import layer dir");
    return importLayerDirs({ { dir, std::move(overlays) } }, view, appVersionPolicy);
}

utils::error::Result<void> OSTreeRepo::importLayerDirs(const std::vector<LayerImport> &layers,
                                                       LayerView *view,
                                                       AppVersionPolicy appVersionPolicy,
                                                       bool replaceModuleSet) noexcept
{
    LINGLONG_TRACE("import modules of one reference");
    if (layers.empty()) {
        return LINGLONG_ERR("no modules to import");
    }
    // Validate the complete request before replacing or staging any layer.
    std::optional<package::Reference> reference;
    std::set<std::string> modules;
    for (const auto &source : layers) {
        auto info = source.directory.info();
        if (!info) {
            return LINGLONG_ERR(info);
        }
        auto ref = package::Reference::fromPackageInfo(*info);
        if (!ref) {
            return LINGLONG_ERR(ref);
        }
        if (reference && *reference != *ref) {
            return LINGLONG_ERR("module batch must belong to one reference");
        }
        reference = *ref;
        if (!modules.insert(moduleKey(info->packageInfoV2Module)).second) {
            return LINGLONG_ERR("duplicate module in import request");
        }
    }
    RepositoryWriteLock writeLock(repoDir);
    if (!writeLock) {
        return LINGLONG_ERR("cannot lock repository");
    }
    auto refreshed = cache->load();
    if (!refreshed) {
        return LINGLONG_ERR(refreshed);
    }
    if (findPrimaryModule(modules.begin(), modules.end()) == modules.end()) {
        auto checked = checkExtraModuleInstall(*reference);
        if (!checked) {
            return LINGLONG_ERR(checked);
        }
    }

    utils::Transaction transaction;
    transaction.addRollBack([this]() noexcept {
        auto loaded = cache->load();
        if (!loaded) {
            LogE("failed to reload repository cache: {}", loaded.error());
        }
    });

    std::vector<LayerItem> items;
    for (const auto &source : layers) {
        auto item = importLayer(writeLock, source.directory, source.overlays);
        if (!item) {
            return LINGLONG_ERR(item);
        }

        items.push_back(std::move(*item));
    }

    g_autoptr(GError) error = nullptr;
    if (!ostree_repo_prepare_transaction(ostreeRepo.get(), nullptr, nullptr, &error)) {
        return LINGLONG_ERR(fmt::format("prepare imported module refs: {}", ptr_view(error)));
    }
    transaction.addRollBack([this]() noexcept {
        g_autoptr(GError) error = nullptr;
        if (!ostree_repo_abort_transaction(ostreeRepo.get(), nullptr, &error)) {
            LogE("abort imported module refs: {}", ptr_view(error));
        }
    });

    // Publish recoverable module refs only after the entire batch is Ready.
    for (const auto &item : items) {
        const auto branch = ostreeRefFromLayerItem(item);
        ostree_repo_transaction_set_ref(ostreeRepo.get(),
                                        item.repo.c_str(),
                                        branch.c_str(),
                                        item.commit.c_str());
    }

    auto completed =
      commitLayers(writeLock, std::move(items), view, appVersionPolicy, replaceModuleSet);
    if (!completed) {
        return LINGLONG_ERR(completed);
    }

    if (!ostree_repo_commit_transaction(ostreeRepo.get(), nullptr, nullptr, &error)) {
        return LINGLONG_ERR(fmt::format("commit imported module refs: {}", ptr_view(error)));
    }

    transaction.commit();
    return LINGLONG_OK;
}

utils::error::Result<LayerItem>
OSTreeRepo::importLayer(const RepositoryWriteLock &writeLock,
                        const package::LayerDir &dir,
                        std::vector<std::filesystem::path> overlays) noexcept
{
    LINGLONG_TRACE("acquire imported module");
    if (!dir.valid()) {
        return LINGLONG_ERR(fmt::format("invalid layer directory {}", dir.path()));
    }

    auto info = dir.info();
    if (!info) {
        return LINGLONG_ERR(info);
    }

    overlays.insert(overlays.begin(), dir.path());

    std::vector<GFile *> dirs;
    auto cleanRes = utils::finally::finally([&dirs] {
        std::for_each(dirs.begin(), dirs.end(), [](GFile *file) {
            g_object_unref(file);
        });
    });

    for (const auto &overlay : overlays) {
        auto *gFile = g_file_new_for_path(overlay.c_str());
        if (gFile == nullptr) {
            return LINGLONG_ERR(fmt::format("g_file_new_for_path {} failed", overlay));
        }
        dirs.push_back(gFile);
    }

    // NOTE: we save repo info in cache, if import a local layer dir, set repo to 'local'
    auto commitID = commitDirToRepo(dirs, this->ostreeRepo.get());
    if (!commitID) {
        return LINGLONG_ERR(commitID);
    }

    const auto commit = commitID->toStdString();
    g_autoptr(GError) error = nullptr;
    g_autoptr(GFile) layerRoot = nullptr;
    g_autofree char *resolvedCommit = nullptr;
    if (!ostree_repo_read_commit(ostreeRepo.get(),
                                 commit.c_str(),
                                 &layerRoot,
                                 &resolvedCommit,
                                 nullptr,
                                 &error)) {
        return LINGLONG_ERR(
          fmt::format("cannot read imported commit {}: {}", commit, ptr_view(error)));
    }

    g_autoptr(GFile) infoFile = g_file_resolve_relative_path(layerRoot, "info.json");
    g_autofree char *content = nullptr;
    if (!g_file_load_contents(infoFile, nullptr, &content, nullptr, nullptr, &error)) {
        return LINGLONG_ERR(fmt::format("cannot read imported metadata: {}", ptr_view(error)));
    }
    auto committedInfo = utils::serialize::parsePackageInfo(content);
    if (!committedInfo) {
        return LINGLONG_ERR(committedInfo);
    }
    if (committedInfo->id != info->id || committedInfo->version != info->version
        || committedInfo->channel != info->channel || committedInfo->arch != info->arch
        || committedInfo->packageInfoV2Module != info->packageInfoV2Module) {
        return LINGLONG_ERR("imported metadata does not match the source module");
    }

    api::types::v1::RepositoryCacheLayersItem item;

    item.commit = resolvedCommit;
    item.info = std::move(*committedInfo);
    item.repo = "local";

    auto staged = stageLayer(writeLock, std::move(item));
    if (!staged) {
        return LINGLONG_ERR(staged);
    }

    return checkoutLayer(writeLock, std::move(*staged));
}

[[nodiscard]] utils::error::Result<void> OSTreeRepo::push(const package::Reference &reference,
                                                          const std::string &module) const noexcept
{
    const auto &defaultRepo = getDefaultRepo();
    return pushToRemote(defaultRepo.name, defaultRepo.url, reference, module);
}

utils::error::Result<void> OSTreeRepo::pushToRemote(const std::string &remoteRepo,
                                                    const std::string &url,
                                                    const package::Reference &reference,
                                                    const std::string &module) const noexcept
{
    LINGLONG_TRACE(fmt::format("push {}", reference.toString()));
    auto layerDir = this->getLayerDir(reference, module);
    if (!layerDir) {
        return LINGLONG_ERR("layer not found", layerDir);
    }
    auto env = QProcessEnvironment::systemEnvironment();
    auto client = this->createClientV2(url);

    // 登录认证
    auto envUsername = env.value("LINGLONG_USERNAME").toUtf8();
    auto envPassword = env.value("LINGLONG_PASSWORD").toUtf8();
    request_auth_t auth;
    auth.username = envUsername.data();
    auth.password = envPassword.data();
    auto signRes = client->signIn(&auth);
    if (!signRes) {
        return LINGLONG_ERR(
          fmt::format("sign error(repository {}): cannot send request to remote server",
                      remoteRepo));
    }
    if (signRes->code != 200) {
        const auto *msg = signRes->msg ? signRes->msg : "cannot send request to remote server";
        return LINGLONG_ERR(fmt::format("sign error(repository {}): {}", remoteRepo, msg));
    }
    auto *token = signRes->data->token;
    // 创建上传任务
    schema_new_upload_task_req_t newTaskReq;
    auto refStr = ostreeSpecFromReferenceV2(reference, std::nullopt, module);
    newTaskReq.ref = const_cast<char *>(refStr.c_str());
    newTaskReq.repo_name = const_cast<char *>(remoteRepo.c_str());
    auto newTaskRes = client->newUploadTaskID(token, &newTaskReq);
    if (!newTaskRes) {
        return LINGLONG_ERR("create task error");
    }
    if (newTaskRes->code != 200) {
        auto msg = newTaskRes->msg ? newTaskRes->msg : "cannot send request to remote server";
        return LINGLONG_ERR(fmt::format("create task error: {}", msg));
    }
    auto *taskID = newTaskRes->data->id;

    // 上传tar文件
    const QTemporaryDir tmpDir;
    if (!tmpDir.isValid()) {
        return LINGLONG_ERR(tmpDir.errorString().toStdString());
    }

    const auto tarFileName = fmt::format("{}.tgz", reference.id);
    const QString tarFilePath =
      QDir::cleanPath(tmpDir.filePath(QString::fromStdString(tarFileName)));
    auto tarStdout =
      utils::Cmd("tar").exec({ "-zcf", tarFilePath.toStdString(), "-C", layerDir->path(), "." });
    if (!tarStdout) {
        return LINGLONG_ERR(tarStdout);
    }

    // 上传文件, 原来的binary_t需要将文件存储到内存，对大文件上传不友好，改为存储文件名
    // 底层改用 curl_mime_filedata 替换 curl_mime_data
    auto filepath = tarFilePath.toUtf8();
    binary_t binary;
    binary.filepath = filepath.data();
    binary.filename = const_cast<char *>(tarFileName.data());
    auto uploadTaskRes = client->uploadTaskFile(token, taskID, &binary);
    if (!uploadTaskRes) {
        return LINGLONG_ERR(fmt::format("upload file error({})", taskID));
    }
    if (uploadTaskRes->code != 200) {
        const auto *msg =
          uploadTaskRes->msg ? uploadTaskRes->msg : "cannot send request to remote server";
        return LINGLONG_ERR(fmt::format("upload file error({}): {}", taskID, msg));
    }
    // 查询任务状态
    while (true) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        auto uploadInfo = client->uploadTaskInfo(token, taskID);
        if (!uploadInfo) {
            return LINGLONG_ERR(fmt::format("get upload info error({})", taskID));
        }
        if (uploadInfo->code != 200) {
            auto msg = uploadInfo->msg ? uploadInfo->msg : "cannot send request to remote server";
            return LINGLONG_ERR(fmt::format("get upload info error({}): {}", taskID, msg));
        }

        LogI("pushing {}/{} status: {}", reference.toString(), module, uploadInfo->data->status);
        if (std::string(uploadInfo->data->status) == "complete") {
            return LINGLONG_OK;
        }
        if (std::string(uploadInfo->data->status) == "failed") {
            return LINGLONG_ERR(fmt::format("An error occurred on the remote server({})", taskID));
        }
    }
}

utils::error::Result<std::vector<LayerItem>> OSTreeRepo::remove(
  const package::Reference &ref, const std::vector<std::string> &modules, RemoveMode mode) noexcept
{
    LINGLONG_TRACE(fmt::format("remove {}", ref.toString()));
    RepositoryWriteLock writeLock(repoDir);
    if (!writeLock) {
        return LINGLONG_ERR("cannot lock repository");
    }
    auto refreshed = cache->load();
    if (!refreshed) {
        return LINGLONG_ERR(refreshed);
    }

    utils::Transaction transaction;
    transaction.addRollBack([this]() noexcept {
        auto loaded = cache->load();
        if (!loaded) {
            LogE("failed to reload repository cache: {}", loaded.error());
        }
    });

    if (std::all_of(modules.begin(), modules.end(), [](const auto &module) {
            return module.empty();
        })) {
        return std::vector<LayerItem>{};
    }

    auto refItems = queryLayers(LayerQuery::all().reference(ref));
    std::vector<LayerItem> items;
    for (auto item : refItems) {
        const auto &module = item.info.packageInfoV2Module;
        bool selected = std::find(modules.begin(), modules.end(), module) != modules.end();
        if (!selected && module == "runtime"
            && std::find(modules.begin(), modules.end(), "binary") != modules.end()) {
            selected = std::none_of(refItems.begin(), refItems.end(), [](const auto &candidate) {
                return candidate.info.packageInfoV2Module == "binary";
            });
        }
        if (selected) {
            items.push_back(std::move(item));
        }
    }
    if (items.empty()) {
        return LINGLONG_ERR("layer not found");
    }

    auto removed = removeLayers(writeLock, std::move(items), mode);
    if (!removed) {
        return LINGLONG_ERR(removed);
    }
    transaction.commit();
    return std::move(*removed);
}

utils::error::Result<std::vector<LayerItem>>
OSTreeRepo::remove(const api::types::v1::RepositoryCacheLayersItem &item) noexcept
{
    return remove(std::vector<LayerItem>{ item });
}

utils::error::Result<std::vector<LayerItem>>
OSTreeRepo::remove(const std::vector<LayerItem> &items) noexcept
{
    LINGLONG_TRACE("remove retained layers");
    RepositoryWriteLock writeLock(repoDir);
    if (!writeLock) {
        return LINGLONG_ERR("cannot lock repository");
    }
    auto refreshed = cache->load();
    if (!refreshed) {
        return LINGLONG_ERR(refreshed);
    }

    utils::Transaction transaction;
    transaction.addRollBack([this]() noexcept {
        auto loaded = cache->load();
        if (!loaded) {
            LogE("failed to reload repository cache: {}", loaded.error());
        }
    });

    auto removed = removeLayerGroups(writeLock, items);
    if (!removed) {
        return LINGLONG_ERR(removed);
    }
    transaction.commit();
    return std::move(*removed);
}

utils::error::Result<std::vector<LayerItem>> OSTreeRepo::removeLayerGroups(
  const RepositoryWriteLock &writeLock, const std::vector<LayerItem> &items) noexcept
{
    LINGLONG_TRACE("remove layers grouped by reference");
    std::map<std::string, std::vector<LayerItem>> groups;
    for (const auto &item : items) {
        groups[referenceKey(item)].push_back(item);
    }

    std::vector<LayerItem> removedItems;
    for (auto &[name, group] : groups) {
        auto removed = removeLayers(writeLock, std::move(group), RemoveMode::Immediate);
        if (!removed) {
            return LINGLONG_ERR(removed);
        }
        for (auto &item : *removed) {
            removedItems.push_back(std::move(item));
        }
    }
    return removedItems;
}

utils::error::Result<void> OSTreeRepo::cleanupInactiveLayers(const package::Reference &ref) noexcept
{
    LINGLONG_TRACE("clean up inactive layers of " + ref.toString());

    RepositoryWriteLock writeLock(repoDir);
    if (!writeLock) {
        return LINGLONG_ERR("cannot lock repository");
    }
    auto refreshed = cache->load();
    if (!refreshed) {
        return LINGLONG_ERR(refreshed);
    }

    utils::Transaction transaction;
    transaction.addRollBack([this]() noexcept {
        auto loaded = cache->load();
        if (!loaded) {
            LogE("failed to reload repository cache: {}", loaded.error());
        }
    });

    auto items = queryLayers(LayerQuery::all().reference(ref));
    items.erase(std::remove_if(items.begin(), items.end(), isAvailable), items.end());
    if (!items.empty()) {
        auto removed = removeLayerGroups(writeLock, items);
        if (!removed) {
            return LINGLONG_ERR(removed);
        }
    }

    // A previous cleanup may have removed the records before it could prune the objects.
    auto pruned = prune(writeLock);
    if (!pruned) {
        return LINGLONG_ERR(pruned);
    }

    transaction.commit();
    return LINGLONG_OK;
}

utils::error::Result<void> OSTreeRepo::removeLayer(const RepositoryWriteLock &writeLock,
                                                   const LayerItem &item) noexcept
{
    LINGLONG_TRACE("remove layer under repository lock");

    auto removed = removeLayers(writeLock, { item }, RemoveMode::Immediate);
    if (!removed) {
        return LINGLONG_ERR(removed);
    }
    return LINGLONG_OK;
}

utils::error::Result<std::vector<LayerItem>> OSTreeRepo::removeLayers(
  const RepositoryWriteLock &writeLock, std::vector<LayerItem> items, RemoveMode mode) noexcept
{
    LINGLONG_TRACE("remove layers under repository lock");
    if (!writeLock.owns(repoDir)) {
        return LINGLONG_ERR("cannot lock repository");
    }

    if (items.empty()) {
        return std::vector<LayerItem>{};
    }

    if (std::any_of(items.begin(), items.end(), [](const auto &item) {
            return item.deleted.value_or(false);
        })) {
        const auto current = queryLayers(LayerQuery::all());
        items.erase(std::remove_if(
                      items.begin(),
                      items.end(),
                      [&](const auto &item) {
                          if (!item.deleted.value_or(false)) {
                              return false;
                          }
                          auto found =
                            std::find_if(current.begin(), current.end(), [&](const auto &record) {
                                return sameLayer(record, item);
                            });
                          // A retained commit may have been reused since the cleanup snapshot was
                          // taken.
                          return found != current.end() && !found->deleted.value_or(false);
                      }),
                    items.end());
        if (items.empty()) {
            return std::vector<LayerItem>{};
        }
    }

    const auto &info = items.front().info;
    auto reference = package::Reference::fromPackageInfo(info);
    const bool republish =
      info.kind == "app" && std::any_of(items.begin(), items.end(), isAvailable);
    for (auto &item : items) {
        item.deleted = true;
        if (mode != RemoveMode::Deferred) {
            item.state = LayerState::Removing;
        }
    }

    auto marked = cache->updateLayerItems(items);
    if (!marked) {
        return LINGLONG_ERR(marked);
    }

    auto committed = cache->commit();
    if (!committed) {
        return LINGLONG_ERR(committed);
    }

    if (info.kind == "app") {
        auto unexported = unexportAppEntries(getEntriesDir(), items);
        if (!unexported) {
            return LINGLONG_ERR(unexported);
        }
    }

    if (mode != RemoveMode::Deferred) {
        for (const auto &item : items) {
            auto removed = finishRemovingLayer(writeLock, item);
            if (!removed) {
                return LINGLONG_ERR(removed);
            }
        }
    }

    if (republish && reference) {
        auto remaining = getDefaultView(*reference);
        if (!remaining.empty()) {
            publishEntries(remaining);
        }
    }

    if (mode != RemoveMode::Deferred) {
        // Retain the batch until physical cleanup has succeeded.
        auto deleted = cache->deleteLayerItems(items);
        if (!deleted) {
            return LINGLONG_ERR(deleted);
        }

        auto committed = cache->commit();
        if (!committed) {
            return LINGLONG_ERR(committed);
        }
    }

    if (info.kind == "app") {
        updateSharedInfo();
    }

    if (mode == RemoveMode::Deferred) {
        // Entries are withdrawn, but callers must retain runtime caches with the content.
        return std::vector<LayerItem>{};
    }
    return items;
}

utils::error::Result<void> OSTreeRepo::finishRemovingLayer(const RepositoryWriteLock &writeLock,
                                                           const LayerItem &item) noexcept
{
    LINGLONG_TRACE("finish removing layer");
    if (!writeLock.owns(repoDir)) {
        return LINGLONG_ERR("cannot lock repository");
    }
    if (item.state != LayerState::Removing || !item.deleted.value_or(false)) {
        return LINGLONG_ERR("layer has not entered removal");
    }

    auto signs = unexportLayerSignData(getEntriesDir(), item);
    if (!signs) {
        return LINGLONG_ERR(signs);
    }

    auto removed = undeployedLayer(item);
    if (!removed) {
        return LINGLONG_ERR(removed);
    }
    auto res = removeOstreeRef(item);
    if (!res) {
        return LINGLONG_ERR(res);
    }
    return LINGLONG_OK;
}

utils::error::Result<std::optional<LayerItem>>
OSTreeRepo::handleLocalLayerState(const RepositoryWriteLock &writeLock,
                                  const package::Reference &ref,
                                  const std::string &module) noexcept
{
    LINGLONG_TRACE("handle pulled layer state");
    if (!writeLock.owns(repoDir)) {
        return LINGLONG_ERR("cannot lock repository");
    }
    auto existing = getRefModuleItem(ref, module);
    if (existing) {
        return existing;
    }

    // Finish interrupted cleanup without retiring a commit retained for a running container.
    for (const auto &item :
         queryLayers(moduleCandidates(ref, module).deleted(true).state(LayerState::Removing))) {
        auto result = removeLayer(writeLock, item);
        if (!result) {
            return LINGLONG_ERR(result);
        }
    }
    return std::optional<LayerItem>{};
}

utils::error::Result<void> OSTreeRepo::undeployedLayer(const std::string &commit) noexcept
{
    LINGLONG_TRACE(fmt::format("undeployed layer {}", commit));

    const auto layerPath = this->layerPath(commit);
    std::error_code ec;
    const auto layerStatus = std::filesystem::symlink_status(layerPath, ec);
    if (ec && ec != std::errc::no_such_file_or_directory) {
        return LINGLONG_ERR(fmt::format("failed to get status of layer dir {}", layerPath), ec);
    }
    if (!std::filesystem::exists(layerStatus)) {
        LogW("layer dir {} not found, skip remove", layerPath.string());
        return LINGLONG_OK;
    }

    // In older versions, LINGLONG_ROOT/layers/<commit> was a symlink into the pre-1.7 layer
    // layout (layers/<channel>/<id>/<version>/<arch>/<module>). The target must be resolved
    // before remove_all() deletes the link itself.
    std::filesystem::path legacyTarget;
    if (std::filesystem::is_symlink(layerStatus)) {
        legacyTarget = std::filesystem::read_symlink(layerPath, ec);
        if (ec) {
            LogW("failed to read legacy symlink {}: {}", layerPath.string(), ec.message());
            legacyTarget.clear();
        }
    }

    std::filesystem::remove_all(layerPath, ec);
    if (ec) {
        return LINGLONG_ERR(fmt::format("failed to remove layer dir {}", layerPath), ec);
    }

    if (legacyTarget.empty()) {
        return LINGLONG_OK;
    }

    const auto layersDir = layerPath.parent_path().lexically_normal();
    const auto legacyDir =
      (legacyTarget.is_absolute() ? legacyTarget : layersDir / legacyTarget).lexically_normal();

    // Only clean up targets inside the layers directory.
    const auto relative = legacyDir.lexically_relative(layersDir);
    if (relative.empty() || relative == "." || *relative.begin() == "..") {
        LogW("skip legacy cleanup outside of {}: {}", layersDir.string(), legacyTarget.string());
        return LINGLONG_OK;
    }

    std::error_code cleanupEc;
    std::filesystem::remove_all(legacyDir, cleanupEc);
    if (cleanupEc) {
        LogW("failed to remove legacy layer dir {}: {}", legacyDir.string(), cleanupEc.message());
        return LINGLONG_OK;
    }

    // Prune empty parent directories until one is not empty.
    for (auto dir = legacyDir.parent_path(); dir != layersDir; dir = dir.parent_path()) {
        std::error_code pruneEc;
        if (!std::filesystem::remove(dir, pruneEc)) {
            break;
        }
    }

    return LINGLONG_OK;
}

utils::error::Result<void>
OSTreeRepo::undeployedLayer(const api::types::v1::RepositoryCacheLayersItem &layer) noexcept
{
    return this->undeployedLayer(layer.commit);
}

// clean all checkout files and refs/objects from ostree repo but reserved items
utils::error::Result<void> OSTreeRepo::clean(const std::vector<LayerItem> &reserved) noexcept
{
    LINGLONG_TRACE("clean repository");
    RepositoryWriteLock writeLock(repoDir);
    if (!writeLock) {
        return LINGLONG_ERR("cannot lock repository");
    }
    auto refreshed = cache->load();
    if (!refreshed) {
        return LINGLONG_ERR(refreshed);
    }

    utils::Transaction transaction;
    transaction.addRollBack([this]() noexcept {
        auto loaded = cache->load();
        if (!loaded) {
            LogE("failed to reload repository cache: {}", loaded.error());
        }
    });

    auto isReserved = [&](const std::string &commit) {
        return std::any_of(reserved.begin(), reserved.end(), [&](const auto &item) {
            return item.commit == commit;
        });
    };

    std::map<std::string, std::vector<LayerItem>> groups;
    for (const auto &item : queryLayers(LayerQuery::all())) {
        if (!isReserved(item.commit)) {
            groups[referenceKey(item)].push_back(item);
        }
    }

    for (auto &[name, group] : groups) {
        auto removed = removeLayers(writeLock, std::move(group), RemoveMode::Immediate);
        if (!removed) {
            return LINGLONG_ERR(removed);
        }
    }

    auto completed = cleanOrphansLocked(writeLock, true);
    if (!completed) {
        return LINGLONG_ERR(completed);
    }
    transaction.commit();
    return LINGLONG_OK;
}

utils::error::Result<void> OSTreeRepo::cleanOrphans() noexcept
{
    LINGLONG_TRACE("clean untracked repository content");
    RepositoryWriteLock writeLock(repoDir);
    if (!writeLock) {
        return LINGLONG_ERR("cannot lock repository");
    }
    auto loaded = cache->load();
    if (!loaded) {
        return LINGLONG_ERR(loaded);
    }
    return cleanOrphansLocked(writeLock, false);
}

utils::error::Result<void> OSTreeRepo::cleanOrphansLocked(const RepositoryWriteLock &writeLock,
                                                          bool pruneDownloads)
{
    LINGLONG_TRACE("collect untracked module deployments");
    if (!writeLock.owns(repoDir)) {
        return LINGLONG_ERR("cannot lock repository");
    }
    std::set<std::string> commits;
    std::set<std::pair<std::string, std::string>> recordedRefs;
    for (const auto &item : queryLayers(LayerQuery::all())) {
        commits.insert(item.commit);
        recordedRefs.emplace(ostreeRefSpecFromLayerItem(item), item.commit);
    }
    const auto sweep = [](const std::filesystem::path &root,
                          const std::set<std::string> &keep) -> utils::error::Result<void> {
        LINGLONG_TRACE("clean untracked deployments");
        namespace fs = std::filesystem;
        std::error_code ec;
        auto status = fs::symlink_status(root, ec);
        if (status.type() == fs::file_type::not_found) {
            return LINGLONG_OK;
        }
        if (!fs::is_directory(status)) {
            return LINGLONG_ERR("invalid deployment directory " + root.string());
        }
        fs::directory_iterator it(root, ec);
        for (; !ec && it != fs::directory_iterator{}; it.increment(ec)) {
            const auto id = it->path().filename().string();
            // Only canonical deployment names belong to this sweep. Leave temporary
            // directories and legacy layouts alone.
            if (!ostree_validate_checksum_string(id.c_str(), nullptr) || keep.count(id)) {
                continue;
            }
            const auto type = it->symlink_status(ec);
            if (ec) {
                break;
            }
            if (fs::is_directory(type) || fs::is_symlink(type)) {
                fs::remove_all(it->path(), ec);
                if (ec) {
                    break;
                }
            }
        }
        if (ec) {
            return LINGLONG_ERR("clean deployments in " + root.string(), ec);
        }
        return LINGLONG_OK;
    };
    auto layers = sweep(repoDir / "layers", commits);
    if (!layers) {
        return LINGLONG_ERR(layers);
    }

    g_autoptr(GHashTable) refs = nullptr;
    g_autoptr(GError) error = nullptr;
    if (!ostree_repo_list_refs(ostreeRepo.get(), nullptr, &refs, nullptr, &error)) {
        return LINGLONG_ERR(fmt::format("list repository refs: {}", error->message));
    }
    GHashTableIter iter;
    gpointer key = nullptr;
    gpointer value = nullptr;
    g_hash_table_iter_init(&iter, refs);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        const std::string spec(static_cast<const char *>(key));
        const auto *commit = static_cast<const char *>(value);
        const auto separator = spec.find(':');
        const auto branch = spec.substr(separator == std::string::npos ? 0 : separator + 1);
        const auto parts = common::strings::split(branch, '/');
        if (parts.size() != 5
            || !package::Reference::parse(
              fmt::format("{}:{}/{}/{}", parts[0], parts[1], parts[2], parts[3]))) {
            continue;
        }
        const auto remote = separator == std::string::npos ? "local" : spec.substr(0, separator);
        if (recordedRefs.count({ remote + ":" + branch, commit })) {
            continue;
        }
        if (!ostree_repo_set_ref_immediate(ostreeRepo.get(),
                                           separator == std::string::npos ? nullptr
                                                                          : remote.c_str(),
                                           branch.c_str(),
                                           nullptr,
                                           nullptr,
                                           &error)) {
            return LINGLONG_ERR(fmt::format("remove ref {}: {}", spec, error->message));
        }
    }
    return prune(writeLock, pruneDownloads);
}

utils::error::Result<void> OSTreeRepo::prune()
{
    LINGLONG_TRACE("prune ostree repo");
    RepositoryWriteLock writeLock(repoDir);
    if (!writeLock) {
        return LINGLONG_ERR("cannot lock repository");
    }

    return prune(writeLock);
}

utils::error::Result<void> OSTreeRepo::prune(const RepositoryWriteLock &writeLock,
                                             bool pruneDownloads)
{
    LINGLONG_TRACE("prune ostree repo under repository lock");
    if (!writeLock.owns(repoDir)) {
        return LINGLONG_ERR("cannot lock repository");
    }

    auto refreshed = cache->load();
    if (!refreshed) {
        return LINGLONG_ERR(refreshed);
    }

    std::set<std::string> commits;
    for (const auto &item : queryLayers(LayerQuery::all())) {
        commits.insert(item.commit);
    }

    g_autoptr(GError) gErr = nullptr;
    g_autoptr(GHashTable) refs = nullptr;
    if (!ostree_repo_list_refs(ostreeRepo.get(), nullptr, &refs, nullptr, &gErr)) {
        return LINGLONG_ERR(fmt::format("cannot list repository refs: {}", ptr_view(gErr)));
    }

    constexpr std::string_view commitRefPrefix = "local:linglong/layers/";
    std::vector<std::string> obsoleteRefs;
    GHashTableIter iter;
    gpointer key = nullptr;
    gpointer value = nullptr;
    g_hash_table_iter_init(&iter, refs);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        const std::string_view name(static_cast<const char *>(key));
        const std::string commit(static_cast<const char *>(value));
        if (name.rfind(commitRefPrefix, 0) == 0) {
            obsoleteRefs.emplace_back(name.substr(std::string_view("local:").size()));
            continue;
        }
        if (pruneDownloads && name == "local:" + downloadRef(commit)) {
            obsoleteRefs.push_back(downloadRef(commit));
            continue;
        }
        commits.insert(commit);
    }

    g_autoptr(GHashTable) reachable = ostree_repo_traverse_new_reachable();
    for (const auto &commit : commits) {
        // Traversal tolerates missing commits. Validate each retention root before pruning.
        g_autoptr(GVariant) commitData = nullptr;
        if (!ostree_repo_load_commit(ostreeRepo.get(),
                                     commit.c_str(),
                                     &commitData,
                                     nullptr,
                                     &gErr)) {
            return LINGLONG_ERR(fmt::format("cannot load commit {}: {}", commit, ptr_view(gErr)));
        }

        if (!ostree_repo_traverse_commit_union(ostreeRepo.get(),
                                               commit.c_str(),
                                               0,
                                               reachable,
                                               nullptr,
                                               &gErr)) {
            return LINGLONG_ERR(
              fmt::format("cannot traverse commit {}: {}", commit, ptr_view(gErr)));
        }
    }

    // Validate the remaining roots before dropping any pins.
    for (const auto &branch : obsoleteRefs) {
        if (!ostree_repo_set_ref_immediate(ostreeRepo.get(),
                                           "local",
                                           branch.c_str(),
                                           nullptr,
                                           nullptr,
                                           &gErr)) {
            return LINGLONG_ERR(
              fmt::format("cannot remove obsolete commit ref {}: {}", branch, ptr_view(gErr)));
        }
    }

    OstreeRepoPruneOptions options{};
    options.flags = OSTREE_REPO_PRUNE_FLAGS_NONE;
    options.reachable = reachable;

    [[maybe_unused]] gint out_objects_total = 0;
    [[maybe_unused]] gint out_objects_pruned = 0;
    [[maybe_unused]] guint64 out_pruned_object_size_total = 0;
    if (ostree_repo_prune_from_reachable(this->ostreeRepo.get(),
                                         &options,
                                         &out_objects_total,
                                         &out_objects_pruned,
                                         &out_pruned_object_size_total,
                                         nullptr,
                                         &gErr)
        == FALSE) {
        return LINGLONG_ERR(fmt::format("ostree_repo_prune_from_reachable {}", ptr_view(gErr)));
    }
    return LINGLONG_OK;
}

utils::error::Result<RefMetaData>
OSTreeRepo::fetchRefMetaData(const package::ReferenceWithRepo &refRepo,
                             const std::string &module,
                             bool fetchPackageInfo) noexcept
{
    auto repoName = refRepo.repo.alias.value_or(refRepo.repo.name);

    g_autoptr(GError) gErr = nullptr;
    const auto refCandidates = buildPullRefCandidates(refRepo.reference, module);
    LINGLONG_TRACE(fmt::format("fetch metadata for {}:{}", repoName, refCandidates.front()));

    g_autoptr(GHashTable) remoteRefs = nullptr;
    if (!ostree_repo_remote_list_refs(ostreeRepo.get(),
                                      repoName.c_str(),
                                      &remoteRefs,
                                      nullptr,
                                      &gErr)) {
        return LINGLONG_ERR(fmt::format("ostree_repo_remote_list_refs {}", ptr_view(gErr)));
    }

    std::string checksum;
    for (const auto &candidate : refCandidates) {
        const auto *revision =
          static_cast<const char *>(g_hash_table_lookup(remoteRefs, candidate.c_str()));
        if (revision) {
            checksum = revision;
            break;
        }
    }
    if (checksum.empty()) {
        return LINGLONG_ERR(
          fmt::format("remote module not found: {}:{}", repoName, refCandidates.front()));
    }

    // A checksum pull fetches objects without updating any local branch refs.
    GVariantBuilder builder = initOStreePullOptions(checksum);
    if (fetchPackageInfo) {
        const char *subdirs[] = { "/info.json", nullptr };
        g_variant_builder_add(&builder,
                              "{s@v}",
                              "subdirs",
                              g_variant_new_variant(g_variant_new_strv(subdirs, -1)));
    } else {
        g_variant_builder_add(
          &builder,
          "{s@v}",
          "flags",
          g_variant_new_variant(g_variant_new_int32(OSTREE_REPO_PULL_FLAGS_COMMIT_ONLY)));
    }
    g_autoptr(GVariant) options = g_variant_ref_sink(g_variant_builder_end(&builder));
    if (!ostree_repo_pull_with_options(ostreeRepo.get(),
                                       repoName.c_str(),
                                       options,
                                       nullptr,
                                       nullptr,
                                       &gErr)) {
        return LINGLONG_ERR(fmt::format("ostree_repo_pull_with_options {}", ptr_view(gErr)));
    }

    if (!fetchPackageInfo) {
        return RefMetaData(checksum);
    }

    g_autofree char *commit = nullptr;
    g_autoptr(GFile) layerRootDir = nullptr;
    if (!ostree_repo_read_commit(ostreeRepo.get(),
                                 checksum.c_str(),
                                 &layerRootDir,
                                 &commit,
                                 nullptr,
                                 &gErr)) {
        return LINGLONG_ERR(fmt::format("ostree_repo_read_commit {}", ptr_view(gErr)));
    }

    g_autoptr(GFile) infoFile = g_file_resolve_relative_path(layerRootDir, "info.json");
    g_autofree gchar *content = nullptr;
    gsize length = 0;
    if (!g_file_load_contents(infoFile, nullptr, &content, &length, nullptr, &gErr)) {
        return LINGLONG_ERR(fmt::format("g_file_load_contents: {}", ptr_view(gErr)));
    }
    g_clear_error(&gErr);

    return RefMetaData(checksum, std::string_view(content, length));
}

utils::error::Result<api::types::v1::PackageInfoV2> OSTreeRepo::fetchRemotePackageInfo(
  const package::ReferenceWithRepo &refRepo, const std::string &module) noexcept
{
    LINGLONG_TRACE(fmt::format("fetch remote package info for {}", refRepo.reference.toString()));

    auto temporaryDirectory = utils::TemporaryDirectory::create("linglong-remote-info-");
    if (!temporaryDirectory) {
        return LINGLONG_ERR("failed to create temporary directory", temporaryDirectory);
    }

    auto temporaryRepo = OSTreeRepo::loadOrCreate(temporaryDirectory->path(), this->cfg);
    if (!temporaryRepo) {
        return LINGLONG_ERR("failed to create temporary repository", temporaryRepo);
    }

    auto meta = (*temporaryRepo)->fetchRefMetaData(refRepo, module, true);
    if (!meta) {
        return LINGLONG_ERR("failed to fetch remote package info", meta);
    }

    return meta->getPackageInfo();
}

utils::error::Result<RefStatistics>
OSTreeRepo::getRefStatistics(const RefMetaData &meta) const noexcept
{
    LINGLONG_TRACE(fmt::format("statistics ref {}", meta.getRev()));

    g_autoptr(GError) gErr = nullptr;
    g_autoptr(GVariant) commit = NULL;
    if (!ostree_repo_load_variant(this->ostreeRepo.get(),
                                  OSTREE_OBJECT_TYPE_COMMIT,
                                  meta.getRev().c_str(),
                                  &commit,
                                  &gErr)) {
        return LINGLONG_ERR(fmt::format("ostree_repo_load_variant {}", ptr_view(gErr)));
    }
    g_clear_error(&gErr);

    RefStatistics stat{};

#if OSTREE_CHECK_VERSION(2020, 1)
    g_autoptr(GPtrArray) sizes = NULL;
    if (!ostree_commit_get_object_sizes(commit, &sizes, &gErr)) {
        return LINGLONG_ERR(fmt::format("ostree_commit_get_object_sizes {}", ptr_view(gErr)));
    }
    g_clear_error(&gErr);

    for (guint i = 0; i < sizes->len; i++) {
        OstreeCommitSizesEntry *entry = (OstreeCommitSizesEntry *)sizes->pdata[i];
        stat.archived += entry->archived;
        stat.unpacked += entry->unpacked;
        ++stat.objects;

        gboolean exists;
        if (!ostree_repo_has_object(this->ostreeRepo.get(),
                                    entry->objtype,
                                    entry->checksum,
                                    &exists,
                                    NULL,
                                    &gErr)) {
            return LINGLONG_ERR(fmt::format("ostree_repo_has_object {}", ptr_view(gErr)));
        }
        g_clear_error(&gErr);

        // Object not in local repo, so we need to download it
        if (!exists) {
            stat.needed_archived += entry->archived;
            stat.needed_unpacked += entry->unpacked;
            stat.needed_objects++;
        }
    }
#else
    // For ostree < 2020.1, ostree_commit_get_object_sizes is not available.
    // Return empty statistics as fallback.
    (void)commit; // suppress unused variable warning
#endif

    return stat;
}

// 初始化一个GVariantBuilder
GVariantBuilder OSTreeRepo::initOStreePullOptions(const std::string &ref) noexcept
{
    std::array<const char *, 2> refs{ ref.c_str(), nullptr };
    GVariantBuilder builder;
    g_variant_builder_init(&builder, G_VARIANT_TYPE("a{sv}"));
    std::string userAgent = "linglong/" + std::string{ common::versionFull() };
    g_variant_builder_add(&builder,
                          "{s@v}",
                          "append-user-agent",
                          g_variant_new_variant(g_variant_new_string(userAgent.c_str())));
    g_variant_builder_add(&builder,
                          "{s@v}",
                          "disable-static-deltas",
                          g_variant_new_variant(g_variant_new_boolean(true)));

    g_variant_builder_add(&builder,
                          "{s@v}",
                          "refs",
                          g_variant_new_variant(g_variant_new_strv(refs.data(), -1)));
    return builder;
}

std::vector<std::string> OSTreeRepo::buildPullRefCandidates(const package::Reference &ref,
                                                            const std::string &module) noexcept
{
    std::vector<std::string> candidates;
    candidates.emplace_back(ostreeSpecFromReferenceV2(ref, std::nullopt, module));
    if (module == "binary") {
        candidates.emplace_back(ostreeSpecFromReference(ref, std::nullopt, module));
    }
    return candidates;
}

bool OSTreeRepo::shouldFallbackToRuntimeBranch(const std::string &module,
                                               const GError *gErr) noexcept
{
    return module == "binary" && gErr != nullptr && gErr->message != nullptr
      && strstr(gErr->message, "No such branch") != nullptr;
}

utils::error::Result<void> OSTreeRepo::prepareModules(service::Task &taskContext,
                                                      const package::Reference &ref,
                                                      const std::vector<std::string> &modules,
                                                      const ModuleSources &sources,
                                                      LayerView *view,
                                                      AppVersionPolicy appVersionPolicy) noexcept
{
    LINGLONG_TRACE("prepare modules of " + ref.toString());
    if (std::all_of(modules.begin(), modules.end(), [](const auto &module) {
            return module.empty();
        })) {
        return LINGLONG_ERR("no modules to prepare");
    }

    RepositoryWriteLock writeLock(repoDir);
    if (!writeLock) {
        return LINGLONG_ERR("cannot lock repository");
    }

    auto refreshed = cache->load();
    if (!refreshed) {
        return LINGLONG_ERR(refreshed);
    }
    if (findPrimaryModule(modules.begin(), modules.end()) == modules.end()) {
        auto checked = checkExtraModuleInstall(ref);
        if (!checked) {
            return LINGLONG_ERR(checked);
        }
    }

    utils::Transaction transaction;
    transaction.addRollBack([this]() noexcept {
        auto loaded = cache->load();
        if (!loaded) {
            LogE("failed to reload repository cache: {}", loaded.error());
        }
    });

    std::vector<LayerItem> items;
    for (const auto &module : modules) {
        if (module.empty()) {
            continue;
        }

        if (taskContext.isTaskDone()) {
            return LINGLONG_ERR("task was cancelled");
        }

        if (std::any_of(items.begin(), items.end(), [&](const auto &item) {
                const auto &name = item.info.packageInfoV2Module;
                return moduleKey(name) == moduleKey(module);
            })) {
            continue;
        }

        const auto source = sources.find(module);
        auto item =
          prepareModule(writeLock,
                        taskContext,
                        ref,
                        module,
                        source == sources.end() ? std::nullopt : std::optional{ source->second });
        if (!item) {
            return LINGLONG_ERR(item);
        }
        items.push_back(std::move(*item));
    }

    if (taskContext.isTaskDone()) {
        return LINGLONG_ERR("task was cancelled");
    }

    auto completed = commitLayers(writeLock, std::move(items), view, appVersionPolicy);
    if (!completed) {
        return LINGLONG_ERR(completed);
    }
    transaction.commit();
    return LINGLONG_OK;
}

utils::error::Result<LayerItem>
OSTreeRepo::prepareModule(const RepositoryWriteLock &writeLock,
                          service::Task &taskContext,
                          const package::Reference &ref,
                          const std::string &module,
                          const std::optional<api::types::v1::Repo> &remoteRepo) noexcept
{
    LINGLONG_TRACE(fmt::format("prepare module {} of {}", module, ref.toString()));
    if (!writeLock.owns(repoDir)) {
        return LINGLONG_ERR("cannot lock repository");
    }

    auto handled = handleLocalLayerState(writeLock, ref, module);
    if (!handled) {
        return LINGLONG_ERR(handled);
    }

    if (!handled->has_value()) {
        if (!remoteRepo) {
            return LINGLONG_ERR(
              "module is not available locally and no remote repository was provided: "
              + ref.toString() + "/" + module);
        }

        const package::ReferenceWithRepo source{ .repo = *remoteRepo, .reference = ref };
        auto downloaded = downloadLayer(writeLock, taskContext, source, module);
        if (!downloaded) {
            return LINGLONG_ERR(downloaded);
        }

        auto staged = stageLayer(writeLock, std::move(*downloaded));
        if (!staged) {
            return LINGLONG_ERR(staged);
        }
        handled->emplace(std::move(*staged));
    }

    auto checked = checkoutLayer(writeLock, std::move(**handled));
    if (!checked) {
        return LINGLONG_ERR(checked);
    }

    g_autoptr(GError) error = nullptr;
    const auto branch = ostreeRefFromLayerItem(*checked);
    if (!ostree_repo_set_ref_immediate(ostreeRepo.get(),
                                       checked->repo.c_str(),
                                       branch.c_str(),
                                       checked->commit.c_str(),
                                       nullptr,
                                       &error)) {
        return LINGLONG_ERR(fmt::format("cannot retain acquired module ref: {}", ptr_view(error)));
    }
    return checked;
}

utils::error::Result<LayerItem> OSTreeRepo::downloadLayer(const RepositoryWriteLock &writeLock,
                                                          service::Task &task,
                                                          const package::ReferenceWithRepo &source,
                                                          const std::string &module) noexcept
{
    LINGLONG_TRACE("acquire layer content");

    if (!writeLock.owns(repoDir)) {
        return LINGLONG_ERR("cannot lock repository");
    }

    if (layerDownloader) {
        return layerDownloader(task, source, module);
    }

    return downloadLayer(repoDir, task, source, module);
}

utils::error::Result<LayerItem>
OSTreeRepo::downloadLayer(const std::filesystem::path &root,
                          service::Task &taskContext,
                          const package::ReferenceWithRepo &refRepo,
                          const std::string &module,
                          const std::string &expectedCommit) noexcept
{
    LINGLONG_TRACE("download module objects");

    g_autoptr(GFile) path = g_file_new_for_path((root / "repo").c_str());
    g_autoptr(OstreeRepo) handle = ostree_repo_new(path);
    g_autoptr(GError) openError = nullptr;
    if (!ostree_repo_open(handle, taskContext.cancellable(), &openError)) {
        return LINGLONG_ERR(
          fmt::format("cannot open download repository: {}", ptr_view(openError)));
    }

    // Preserve the caller's event-loop integration. Concurrent download workers provide
    // their own thread-default main context rather than sharing Qt's default context.
    auto repoName = refRepo.repo.alias.value_or(refRepo.repo.name);
    auto refCandidates = buildPullRefCandidates(refRepo.reference, module);
    auto refString = refCandidates.front();
    LogD("download {} from {}", refString, repoName);

    auto *cancellable = taskContext.cancellable();

    ostreeUserData data;
    data.taskContext = &taskContext;

    g_autoptr(OstreeAsyncProgress) progress =
      ostree_async_progress_new_and_connect(progress_changed, (void *)&data);
    Q_ASSERT(progress != nullptr);

    g_autoptr(GError) gErr = nullptr;

    for (size_t idx = 0; idx < refCandidates.size(); ++idx) {
        refString = refCandidates[idx];

        auto builder = initOStreePullOptions(expectedCommit.empty() ? refString : expectedCommit);
        g_autoptr(GVariant) pull_options = g_variant_ref_sink(g_variant_builder_end(&builder));

        auto status = ostree_repo_pull_with_options(handle,
                                                    repoName.c_str(),
                                                    pull_options,
                                                    progress,
                                                    cancellable,
                                                    &gErr);
        ostree_async_progress_finish(progress);
        if (status != FALSE) {
            break;
        }

        if (!expectedCommit.empty() || idx + 1 == refCandidates.size()
            || !shouldFallbackToRuntimeBranch(module, gErr)) {
            return LINGLONG_ERR(fmt::format("ostree_repo_pull_with_options {}", ptr_view(gErr)));
        }

        LogW("ostree_repo_pull_with_options failed with [{}]: {}", gErr->code, gErr->message);
        LogW("fallback to module runtime, pull {}", refCandidates[idx + 1]);
        g_clear_error(&gErr);

        g_clear_object(&progress);
        data.last_bytes_transferred = 0;
        progress = ostree_async_progress_new_and_connect(progress_changed, (void *)&data);
        Q_ASSERT(progress != nullptr);
    }

    g_autofree char *commit = nullptr;
    g_autoptr(GFile) layerRootDir = nullptr;
    api::types::v1::RepositoryCacheLayersItem item;

    g_clear_error(&gErr);
    if (ostree_repo_read_commit(
          handle,
          (expectedCommit.empty() ? repoName + ":" + refString : expectedCommit).c_str(),
          &layerRootDir,
          &commit,
          cancellable,
          &gErr)
        == 0) {
        return LINGLONG_ERR(fmt::format("ostree_repo_read_commit {}", ptr_view(gErr)));
    }

    g_autoptr(GFile) infoFile = g_file_resolve_relative_path(layerRootDir, "info.json");
    g_clear_error(&gErr);
    g_autofree gchar *content = nullptr;
    if (!g_file_load_contents(infoFile, nullptr, &content, nullptr, nullptr, &gErr)) {
        return LINGLONG_ERR(fmt::format("g_file_load_contents: {}", ptr_view(gErr)));
    }

    auto info = utils::serialize::parsePackageInfo(content);
    if (!info) {
        return LINGLONG_ERR(info);
    }

    auto reference = package::Reference::fromPackageInfo(*info);
    if (!reference) {
        return LINGLONG_ERR(reference);
    }
    if (ostreeSpecFromReferenceV2(*reference, std::nullopt, info->packageInfoV2Module) != refString
        && !(module == "binary" && info->packageInfoV2Module == "runtime"
             && ostreeSpecFromReference(*reference, std::nullopt, "binary")
               == ostreeSpecFromReference(refRepo.reference, std::nullopt, "binary"))) {
        return LINGLONG_ERR(
          fmt::format("downloaded metadata does not match requested branch {}", refString));
    }

    if (!expectedCommit.empty()
        && !ostree_repo_set_ref_immediate(handle,
                                          "local",
                                          downloadRef(commit).c_str(),
                                          commit,
                                          nullptr,
                                          &gErr)) {
        return LINGLONG_ERR(fmt::format("cannot retain downloaded commit: {}", ptr_view(gErr)));
    }

    item.commit = commit;
    item.info = *info;
    item.repo = repoName;

    return item;
}

utils::error::Result<int64_t>
OSTreeRepo::getLayerCreateTime(const api::types::v1::RepositoryCacheLayersItem &item) const noexcept
{
    LINGLONG_TRACE("get install time");
    auto dir = this->getLayerDir(item);
    if (!dir.has_value()) {
        return LINGLONG_ERR("get layer dir", dir);
    }
    return QFileInfo(dir->path().c_str()).birthTime().toSecsSinceEpoch();
}

utils::error::Result<std::vector<api::types::v1::PackageInfoV2>>
OSTreeRepo::listLocalApps() const noexcept
{
    LINGLONG_TRACE("list default local applications");

    auto layers = queryLayers(LayerQuery::available().kind("app").primary());
    const auto apps = selectDefaultApps(layers);
    std::vector<api::types::v1::PackageInfoV2> appPkgs;
    appPkgs.reserve(apps.size());
    for (const auto &[ref, index] : apps) {
        appPkgs.push_back(std::move(layers[index].info));
    }

    std::sort(appPkgs.begin(), appPkgs.end(), [](const auto &lhs, const auto &rhs) {
        if (lhs.id != rhs.id) {
            return lhs.id < rhs.id;
        }
        return lhs.channel < rhs.channel;
    });

    return appPkgs;
}

utils::error::Result<std::vector<api::types::v1::PackageInfoV2>>
OSTreeRepo::searchRemote(std::string searching, const api::types::v1::Repo &repo) const noexcept
{
    LINGLONG_TRACE("search remote packages");

    auto fuzzyRef = package::FuzzyReference::create(std::nullopt,
                                                    std::move(searching),
                                                    std::nullopt,
                                                    std::nullopt);
    if (!fuzzyRef) {
        return LINGLONG_ERR(fuzzyRef);
    }

    return searchRemote(*fuzzyRef, repo);
}

utils::error::Result<std::vector<api::types::v1::PackageInfoV2>>
OSTreeRepo::searchRemote(const package::FuzzyReference &fuzzyRef,
                         const api::types::v1::Repo &repo,
                         bool semanticMatching) const noexcept
{
    LINGLONG_TRACE("list remote packages");

    LogD("searchRemote {} [{}] from repo {}",
         fuzzyRef.toString(),
         semanticMatching,
         nlohmann::json(repo).dump());

    auto client = this->createClientV2(repo.url);

    char *app_id = strndup(fuzzyRef.id.data(), fuzzyRef.id.size());
    if (app_id == nullptr) {
        return LINGLONG_ERR(fmt::format("strndup app_id failed: {}", fuzzyRef.id));
    }
    char *repo_name = strndup(repo.name.data(), repo.name.size());
    if (repo_name == nullptr) {
        return LINGLONG_ERR(fmt::format("strndup repo_name failed: {}", repo.name));
    }

    char *channel = nullptr;
    if (fuzzyRef.channel) {
        channel = strndup(fuzzyRef.channel->data(), fuzzyRef.channel->size());
        if (channel == nullptr) {
            return LINGLONG_ERR(fmt::format("strndup channel failed: {}", *fuzzyRef.channel));
        }
    }

    // use prefix matching on version strings when searching the remote server
    char *version = nullptr;
    if (fuzzyRef.version) {
        version = strndup(fuzzyRef.version->data(), fuzzyRef.version->size());
        if (version == nullptr) {
            return LINGLONG_ERR(fmt::format("strndup version failed: {}", *fuzzyRef.version));
        }
    }

    const auto arch =
      fuzzyRef.arch.value_or(package::Architecture::currentCPUArchitecture()).toString();
    char *archStr = strndup(arch.data(), arch.size());
    if (archStr == nullptr) {
        return LINGLONG_ERR(fmt::format("strndup arch failed: {}", arch));
    }

    auto req = request_fuzzy_search_req_create(app_id, archStr, channel, repo_name, version);
    if (!req) {
        return LINGLONG_ERR("failed to create request");
    }
    auto freeIfNotNull = utils::finally::finally([req] {
        request_fuzzy_search_req_free(req);
    });
    auto response = client->fuzzySearch(req);
    if (!response) {
        return LINGLONG_ERR("failed to send request to remote server\nIf the network is slow, "
                            "set a longer timeout via the LINGLONG_CONNECT_TIMEOUT environment "
                            "variable (current default: 5 seconds).",
                            utils::error::ErrorCode::NetworkError);
    }

    if (response->code != 200) {
        std::string msg = (response->msg != nullptr)
          ? response->msg
          : fmt::format("cannot send request to remote server: {}\nIf the network is slow, "
                        "set a longer timeout via the LINGLONG_CONNECT_TIMEOUT environment "
                        "variable (current default: 5 seconds).",
                        response->code);

        return LINGLONG_ERR(msg,
                            (response->msg != nullptr ? utils::error::ErrorCode::Failed
                                                      : utils::error::ErrorCode::NetworkError));
    }

    if (response->data == nullptr || response->data->count == 0) {
        return {};
    }

    std::vector<api::types::v1::PackageInfoV2> pkgInfos;
    pkgInfos.reserve(response->data->count);
    for (auto *entry = response->data->firstEntry; entry != nullptr; entry = entry->nextListEntry) {
        if (entry->data == nullptr) {
            LogW("skip null package info entry from repo {}", repo.name);
            continue;
        }

        auto *item = (request_register_struct_t *)entry->data;
        nlohmann::json pkgJson = nlohmann::json::object();
        if (!item->arch || arch != item->arch) {
            continue;
        }
        pkgJson["arch"] = nlohmann::json::array({ item->arch });
        if (item->base != nullptr) {
            pkgJson["base"] = item->base;
        }
        if (item->channel != nullptr) {
            pkgJson["channel"] = item->channel;
        }
        if (item->app_id != nullptr) {
            pkgJson["id"] = item->app_id;
        }
        if (item->kind != nullptr) {
            pkgJson["kind"] = item->kind;
        }
        if (item->module != nullptr) {
            pkgJson["module"] = item->module;
        }
        if (item->name != nullptr) {
            pkgJson["name"] = item->name;
        }
        if (item->version != nullptr) {
            pkgJson["version"] = item->version;
        }
        pkgJson["schema_version"] = PACKAGE_INFO_VERSION;
        pkgJson["size"] = item->size;
        if (item->description != nullptr) {
            pkgJson["description"] = item->description;
        }
        if (item->runtime != nullptr) {
            pkgJson["runtime"] = item->runtime;
        }

        auto pkgInfo = utils::serialize::LoadJSON<api::types::v1::PackageInfoV2>(pkgJson);
        if (!pkgInfo) {
            LogW("skip invalid package info from repo {}: {}", repo.name, pkgInfo.error());
            continue;
        }

        // apply semantic matching to search results to correctly filter:
        // versions like app/1.10 when match for app/1.1
        // id like app.1 when match for app
        if (semanticMatching) {
            auto matched = semanticMatch(fuzzyRef, *pkgInfo);
            if (!matched) {
                LogE("invalid packageInfo", matched.error());
                continue;
            }

            if (!*matched) {
                continue;
            }
        }

        pkgInfos.emplace_back(std::move(*pkgInfo));
    }

    return pkgInfos;
}

utils::error::Result<repo::RemotePackages>
OSTreeRepo::matchRemoteByPriority(const package::FuzzyReference &fuzzyRef,
                                  const std::optional<api::types::v1::Repo> &repo) const noexcept
{
    return matchRemoteGroup(withDefaultChannel(fuzzyRef), repo, nullptr);
}

utils::error::Result<repo::RemotePackages> OSTreeRepo::matchRemoteReferenceByPriority(
  const package::Reference &ref, const std::optional<api::types::v1::Repo> &repo) const noexcept
{
    LINGLONG_TRACE("match an exact remote reference by priority");
    auto fuzzy = package::FuzzyReference::parse(ref.toString());
    if (!fuzzy) {
        return LINGLONG_ERR(fuzzy);
    }
    return matchRemoteGroup(*fuzzy, repo, &ref);
}

utils::error::Result<repo::RemotePackages>
OSTreeRepo::matchRemoteGroup(const package::FuzzyReference &fuzzyRef,
                             const std::optional<api::types::v1::Repo> &repo,
                             const package::Reference *exactRef) const noexcept
{
    LINGLONG_TRACE("match remote packages by priority");

    auto search = [&](const api::types::v1::Repo &remote) {
        auto result = searchRemote(fuzzyRef, remote, true);
        if (result && exactRef) {
            auto &packages = *result;
            packages.erase(std::remove_if(packages.begin(),
                                          packages.end(),
                                          [&](const auto &info) {
                                              return info.id != exactRef->id
                                                || info.channel != exactRef->channel
                                                || info.version != exactRef->version.toString()
                                                || info.arch.empty()
                                                || info.arch.front() != exactRef->arch.toString();
                                          }),
                           packages.end());
        }
        return result;
    };

    repo::RemotePackages remotePackages;
    if (repo) {
        auto list = search(*repo);
        if (!list) {
            return LINGLONG_ERR(fmt::format("failed to search remote packages from {}", repo->name),
                                utils::error::ErrorCode::NetworkError);
        }

        if (!list->empty()) {
            remotePackages.addPackages(*repo, std::move(list).value());
        }
    } else {
        bool allError = true;
        auto repos = this->getPriorityGroupedRepos();
        for (const auto &repoGroup : repos) {
            for (const auto &repo : repoGroup) {
                auto list = search(repo);
                if (!list) {
                    LogW("failed to search remote packages from {}: {}", repo.name, list.error());
                    continue;
                }
                allError = false;

                if (list->empty()) {
                    continue;
                }

                remotePackages.addPackages(repo, std::move(list).value());
            }

            // try a lower-priority repo when no matched result
            if (!remotePackages.empty()) {
                break;
            }
        }

        if (allError) {
            return LINGLONG_ERR("failed to search remote packages",
                                utils::error::ErrorCode::NetworkError);
        }
    }

    return remotePackages;
}

utils::error::Result<void> OSTreeRepo::unexportAppEntries(
  const std::filesystem::path &rootEntriesDir, const std::vector<LayerItem> &items) noexcept
{
    LINGLONG_TRACE("unexport app entries");

    if (items.empty()) {
        return LINGLONG_OK;
    }

    std::error_code ec;
    const auto exists = std::filesystem::exists(rootEntriesDir, ec);
    if (ec) {
        return LINGLONG_ERR("cannot check entries directory", ec);
    }
    if (!exists) {
        return LINGLONG_OK;
    }
    const auto isDirectory = std::filesystem::is_directory(rootEntriesDir, ec);
    if (ec) {
        return LINGLONG_ERR("cannot inspect entries directory", ec);
    }
    if (!isDirectory) {
        return LINGLONG_ERR("entries path is not a directory");
    }

    std::vector<QString> layerDirPrefixes;
    layerDirPrefixes.reserve(items.size());
    for (const auto &item : items) {
        layerDirPrefixes.emplace_back(QString::fromStdString(layerPath(item.commit).string()));
    }

    QDir entriesDir(rootEntriesDir.c_str());
    QDirIterator it(entriesDir.absolutePath(),
                    QDir::AllEntries | QDir::NoDot | QDir::NoDotDot | QDir::System,
                    QDirIterator::Subdirectories);
    while (it.hasNext()) {
        it.next();
        const auto info = it.fileInfo();
        if (info.isDir()) {
            continue;
        }

        if (!info.isSymLink()) {
            // update-desktop-database and update-mime-database will generate system files in
            // specify a directory. these files do not belong to the applications and should not be
            // printed in the log.
            if (info.absoluteFilePath().contains("share/mime")
                || info.absoluteFilePath().contains("share/applications")
                || info.absoluteFilePath().startsWith(entriesDir.absoluteFilePath("bin") + "/")) {
                // entries/bin holds regular wrapper script files that are not symlinks.
                continue;
            }

            // NOTE: Everything in entries should be directory or symbol link.
            // But it can be some cache file, we should not remove it too.
            LogW("Invalid file detected. {}\nIf the file is a cache or something like that, ignore "
                 "this warning.",
                 info.absoluteFilePath().toStdString());
            continue;
        }

        auto relativePath = entriesDir.relativeFilePath(info.absoluteFilePath()).toStdString();
        if (relativePath == elfVerifyPath
            || common::strings::starts_with(relativePath, std::string{ elfVerifyPath } + "/")) {
            continue;
        }

        auto belongsToApp = std::any_of(layerDirPrefixes.cbegin(),
                                        layerDirPrefixes.cend(),
                                        [&info](const QString &layerDir) {
                                            return info.symLinkTarget().startsWith(layerDir);
                                        });
        if (!belongsToApp) {
            continue;
        }

        if (!entriesDir.remove(it.filePath())) {
            return LINGLONG_ERR("failed to remove entry " + it.filePath().toStdString());
        }
    }

    // Clean up binary wrapper scripts in entries/bin at the appID level: the wrapper is
    // removed only when no other undeleted layer with the same app id remains outside this
    // unexport batch. This keeps the wrapper alive across upgrades and module-level
    // uninstalls and removes it when the last layer of the app is uninstalled.
    std::vector<std::string> handledAppIDs;
    for (const auto &removed : items) {
        const auto &appID = removed.info.id;
        if (std::find(handledAppIDs.cbegin(), handledAppIDs.cend(), appID)
            != handledAppIDs.cend()) {
            continue;
        }
        handledAppIDs.emplace_back(appID);

        // Is there still an undeleted layer with the same app id that is not part of this
        // unexport batch?
        auto remaining = queryLayers(LayerQuery::all().deleted(false).id(appID));
        auto hasOtherLayer =
          std::any_of(remaining.cbegin(), remaining.cend(), [&](const auto &item) {
              return std::none_of(items.cbegin(), items.cend(), [&](const auto &removed) {
                  return removed.commit == item.commit;
              });
          });

        auto binDir = rootEntriesDir / "bin";
        if (hasOtherLayer) {
            // Upgrade or module-level uninstall: another version/module of the app remains.
            LogI("Keep binary wrapper for {}: another layer still exists", appID);
            continue;
        }

        // The last layer of this app is being removed: delete the wrapper contents.
        std::error_code ec;
        std::filesystem::remove(binDir / appID, ec);
        if (ec) {
            LogW("Failed to remove binary wrapper {} for {}: {}",
                 (binDir / appID).string(),
                 appID,
                 ec.message());
        }
        auto appBinDir = binDir / "apps" / appID;
        std::filesystem::remove_all(appBinDir, ec);
        if (ec) {
            LogW("Failed to remove {}: {}", appBinDir.string(), ec.message());
        }
    }

    const QString entriesRoot = entriesDir.absolutePath();
    std::function<void(const QString &path)> removeEmptySubdirectories =
      [&removeEmptySubdirectories, &entriesRoot](const QString &path) {
          QDir dir(path);

          // 获取目录下的所有子目录
          const QFileInfoList entries = dir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot);

          // 遍历子目录
          for (const QFileInfo &entry : entries) {
              QString subDirPath = entry.absoluteFilePath();

              // 递归调用，先处理子目录
              removeEmptySubdirectories(subDirPath);

              // 检查子目录是否为空
              QDir subDir(subDirPath);
              if (subDir.isEmpty()) {
                  // Keep the top-level bin/share directories (referenced by the
                  // PATH/XDG_DATA_DIRS injection, created by the export logic) so the injected
                  // environment stays stable across uninstalls.
                  bool topLevelBinShare = path == entriesRoot
                    && (entry.fileName() == "bin" || entry.fileName() == "share");
                  // 如果子目录为空，则删除它
                  if (!topLevelBinShare && !subDir.rmdir(subDirPath)) {
                      LogD("Failed to remove directory: {}", subDirPath.toStdString());
                      continue;
                  }
              }
          }
      };
    removeEmptySubdirectories(entriesRoot);

    return LINGLONG_OK;
}

utils::error::Result<void> OSTreeRepo::publishReference(const package::Reference &ref) noexcept
{
    LINGLONG_TRACE("publish installed application modules");
    RepositoryWriteLock lock(repoDir);
    if (!lock) {
        return LINGLONG_ERR("cannot lock repository");
    }
    auto loaded = cache->load();
    if (!loaded) {
        return LINGLONG_ERR(loaded);
    }
    auto view = getDefaultView(ref);
    if (view.empty()) {
        return LINGLONG_ERR("no installed view for " + ref.toString());
    }
    publishEntries(view);
    updateSharedInfo();
    return LINGLONG_OK;
}

void OSTreeRepo::publishEntries(const LayerView &view) noexcept
{
    const auto &primary = view.front();
    if (primary.info.kind != "app") {
        return;
    }

    std::error_code ec;
    std::filesystem::create_directories(getEntriesDir(), ec);
    if (ec) {
        LogW("Cannot create application entries directory: {}", ec.message());
        return;
    }
    auto retired = queryLayers(
      LayerQuery::all().deleted(true).id(primary.info.id).architecture(primary.info.arch.front()));
    auto withdrawn = unexportAppEntries(getEntriesDir(), retired);
    if (!withdrawn) {
        LogW("Cannot withdraw old application entries: {}", withdrawn.error());
        return;
    }
    auto wrapper = exportAppBinaries(getEntriesDir(), primary);
    if (!wrapper) {
        LogW("Cannot publish {} wrapper: {}", primary.info.id, wrapper.error());
    }
    for (const auto &layer : view) {
        auto result = exportAppEntries(getEntriesDir(), layer);
        if (!result) {
            LogW("Cannot publish {}: {}", layer.commit, result.error());
        }
    }
}

// 递归源目录所有文件，并在目标目录创建软链接，max_depth 控制递归深度以避免环形链接导致的无限递归
utils::error::Result<void> OSTreeRepo::exportDir(const std::string &appID,
                                                 const std::filesystem::path &source,
                                                 const std::filesystem::path &rootEntriesDir,
                                                 const std::filesystem::path &relativeDestination,
                                                 const int &max_depth)
{
    LINGLONG_TRACE(fmt::format("export {}", source.string()));
    if (max_depth <= 0) {
        LogW("max depth reached, skipping export for {}", source.c_str());
        return LINGLONG_OK;
    }

    const auto normalizedDestination = relativeDestination.lexically_normal();
    if (normalizedDestination.is_absolute()
        || (!normalizedDestination.empty() && *normalizedDestination.begin() == "..")) {
        return LINGLONG_ERR("export destination must be relative to the entries root");
    }
    const auto destination = rootEntriesDir / normalizedDestination;

    std::error_code ec;
    // 检查源目录是否存在
    if (!std::filesystem::is_directory(source, ec)) {
        auto msg = fmt::format("{} is not a directory", source.string());
        if (ec) {
            return LINGLONG_ERR(std::move(msg), ec);
        }
        return LINGLONG_ERR(std::move(msg));
    }
    auto ret = utils::ensureDirectory(destination);
    if (!ret.has_value()) {
        return LINGLONG_ERR(ret);
    }

    auto iterator = std::filesystem::directory_iterator(source, ec);
    if (ec) {
        return LINGLONG_ERR("list directory: " + source.string(), ec);
    }

    // 遍历源目录中的所有文件和子目录
    for (const auto &entry : iterator) {
        const auto &source_path = entry.path();
        // 跳过无效的软链接
        auto status = std::filesystem::status(source_path, ec);
        if (ec) {
            return LINGLONG_ERR("failed to check file status: " + source_path.string(), ec);
        }

        const auto relativeTarget = normalizedDestination / source_path.filename();
        const auto target_path = rootEntriesDir / relativeTarget;
        // 如果是文件，创建符号链接
        if (std::filesystem::is_regular_file(status)) {
            // linyaps.original结尾的文件是重写之前的备份文件，不应该被导出
            if (common::strings::ends_with(source_path.string(), ".linyaps.original")) {
                continue;
            }
            // 在导出桌面文件和dbus服务文件时，需要修改其中的Exec和TryExec字段
            // 所以会先给原始文件添加.linyaps.original后缀作为备份，修改后的文件保存为原始文件名
            // 导出时，如果存在linyaps.original文件，则优先使用该原始文件进行重写，避免已经重写过的文件被再次重写
            auto info = QFileInfo(target_path.c_str());
            if ((info.path().contains("share/applications") && info.suffix() == "desktop")
                || (info.path().contains("share/dbus-1") && info.suffix() == "service")
                || (info.path().contains("share/systemd/user") && info.suffix() == "service")
                || (info.path().contains("share/applications/context-menus"))) {
                // We should not modify the files of the checked application directly, but
                // should copy them and then modify.
                auto timestamp = std::chrono::system_clock::now().time_since_epoch().count();
                auto sourceNewPath = QString{ "%1/%2_%3.%4" }
                                       .arg(QFileInfo(source_path.c_str()).absolutePath(),
                                            info.completeBaseName(),
                                            QString::number(timestamp),
                                            info.suffix())
                                       .toStdString();

                // 如果原始文件不存在，当前source作为原始文件
                auto originPath = source_path.string() + ".linyaps.original";
                if (!std::filesystem::exists(originPath, ec)) {
                    // Keep the source available until the rewritten file can replace it.
                    // Legacy copies with a single link have already been rewritten.
                    const auto links = std::filesystem::hard_link_count(source_path, ec);
                    if (ec) {
                        return LINGLONG_ERR("get source link count", ec);
                    }
                    if (links > 1) {
                        std::filesystem::create_hard_link(source_path, originPath, ec);
                    } else {
                        std::filesystem::copy_file(source_path, originPath, ec);
                    }
                    if (ec) {
                        return LINGLONG_ERR(fmt::format("failed to backup file: {}", source_path),
                                            ec);
                    }
                }
                // 复制原始文件到临时文件用于重写
                std::filesystem::copy_file(originPath, sourceNewPath, ec);
                if (ec) {
                    return LINGLONG_ERR(
                      fmt::format("failed to copy file from {} to {}", originPath, sourceNewPath),
                      ec);
                }

                // 目前的重写方式不支持重复重写，因此需要判断是否重写过
                // 旧版本直接在经过复制的 source_path 上进行重写，硬链接数为 1
                // 当前版本通过 rename source_path 创建，硬链接数大于 1
                auto hard_link_count = std::filesystem::hard_link_count(originPath, ec);
                if (ec) {
                    return LINGLONG_ERR("get hard link count", ec);
                }
                if (hard_link_count > 1) {
                    auto ret = IniLikeFileRewrite(QFileInfo(sourceNewPath.c_str()), appID.c_str());
                    if (!ret) {
                        std::filesystem::remove(sourceNewPath, ec);
                        return LINGLONG_ERR("rewrite file failed", ret);
                    }
                }
                std::filesystem::rename(sourceNewPath, source_path, ec);
                if (ec) {
                    return LINGLONG_ERR("rename new path", ec);
                }
            }
            const auto oldAppDir = this->getDefaultSharedDir() / "applications";
            const auto newAppDir = this->getOverlayShareDir() / "applications";
            const auto relativePath = relativeTarget.lexically_relative("share/applications");
            // Read the existing layout from the live entries tree, but write all links
            // into this export's root (which may be a temporary tree during a rebuild).
            if (oldAppDir != newAppDir && !relativePath.empty() && *relativePath.begin() != ".."
                && !relativePath.is_absolute() && target_path.extension() == ".desktop") {
                std::vector<std::filesystem::path> exportPaths;
                for (const auto &appDir : { oldAppDir, newAppDir }) {
                    const auto status = std::filesystem::symlink_status(appDir / relativePath, ec);
                    if (ec && ec != std::errc::no_such_file_or_directory) {
                        return LINGLONG_ERR("check existing desktop entry", ec);
                    }
                    if (std::filesystem::exists(status)) {
                        exportPaths.push_back(appDir.lexically_relative(this->getEntriesDir())
                                              / relativePath);
                    }
                }
                if (exportPaths.empty()) {
                    exportPaths.push_back(newAppDir.lexically_relative(this->getEntriesDir())
                                          / relativePath);
                }
                for (const auto &path : exportPaths) {
                    const auto linkpath = rootEntriesDir / path;
                    auto ret = utils::ensureDirectory(linkpath.parent_path());
                    if (!ret) {
                        return LINGLONG_ERR("create parent dir", ret);
                    }
                    auto result =
                      utils::relinkFileTo(linkpath,
                                          source_path.lexically_relative(linkpath.parent_path()));
                    if (!result) {
                        return LINGLONG_ERR("export desktop entry", result);
                    }
                }
                continue;
            }

            // 在destination创建指向source的符号链接
            // 这里使用相对链接，避免容器环境下的路径问题（例如帮助手册）
            auto linkpath = target_path;
            auto target = source_path.lexically_relative(linkpath.parent_path());
            auto res = utils::relinkFileTo(linkpath, target);
            if (!res) {
                return LINGLONG_ERR(res);
            }
            continue;
        }

        if (std::filesystem::is_directory(status)) {
            auto ret =
              this->exportDir(appID, source_path, rootEntriesDir, relativeTarget, max_depth - 1);
            if (!ret.has_value()) {
                return ret;
            }
            continue;
        }

        LogW("ignore file {} type {}", source_path.string(), static_cast<int>(status.type()));
    }
    return LINGLONG_OK;
}

utils::error::Result<void>
OSTreeRepo::exportAppEntries(const std::filesystem::path &rootEntriesDir,
                             const api::types::v1::RepositoryCacheLayersItem &item) noexcept
{
    LINGLONG_TRACE(fmt::format("export app entries for {}", item.info.id));

    auto layerDir = getLayerDir(item);
    if (!layerDir.has_value()) {
        return LINGLONG_ERR("get layer dir", layerDir);
    }
    std::error_code ec;
    // 检查目录是否存在
    std::filesystem::path appEntriesDir = layerDir->path() / "entries";
    auto exists = std::filesystem::exists(appEntriesDir, ec);
    if (ec) {
        return LINGLONG_ERR("check appEntriesDir exists", ec);
    }
    if (!exists) {
        LogE("Failed to export {}: {} not exists", item.info.id, appEntriesDir.string());
        return LINGLONG_OK;
    }

    // TODO: The current whitelist logic is not very flexible.
    // The application configuration file can be exported after configuring it in the build
    // configuration file(linglong.yaml).
    const std::filesystem::path exportDirConfigPath = LINGLONG_DATA_DIR "/export-dirs.json";
    exists = std::filesystem::exists(exportDirConfigPath, ec);
    if (ec) {
        return LINGLONG_ERR("check export config file", ec);
    }
    if (!exists) {
        return LINGLONG_OK;
    }
    auto exportDirConfig =
      linglong::utils::serialize::LoadJSONFile<linglong::api::types::v1::ExportDirs>(
        exportDirConfigPath);
    if (!exportDirConfig) {
        return LINGLONG_ERR(
          fmt::format("failed to load export config file: {}", exportDirConfigPath));
    }

    // 如果存在lib/systemd目录，优先导出lib/systemd，否则导出share/systemd（为兼容旧应用，新应用应该逐步将配置文件放在lib/systemd目录下）
    exists = std::filesystem::exists(appEntriesDir / "lib/systemd/user", ec);
    if (ec) {
        return LINGLONG_ERR("Failed to check the existence of lib/systemd directory: {}", ec);
    }
    if (exists) {
        exportDirConfig->exportPaths.push_back("lib/systemd/user");
    } else {
        exportDirConfig->exportPaths.push_back("share/systemd/user");
    }

    // 导出应用entries目录下的所有文件到玲珑仓库的entries目录下
    for (const auto &path : exportDirConfig->exportPaths) {
        // This path is exported for every layer above and must always be commit-isolated.
        if (path == elfVerifyPath) {
            continue;
        }

        auto source = appEntriesDir / path;
        std::filesystem::path relativeDestination = path;
        // 将 share/systemd 目录下的文件导出到 lib/systemd 目录下
        if (path == "share/systemd/user") {
            relativeDestination = "lib/systemd/user";
        }

        // 检查源目录是否存在，跳过不存在的目录
        exists = std::filesystem::exists(source, ec);
        if (ec) {
            return LINGLONG_ERR(fmt::format("Failed to check file existence: {}", source), ec);
        }
        if (!exists) {
            continue;
        }
        auto ret = this->exportDir(item.info.id, source, rootEntriesDir, relativeDestination, 10);
        if (!ret.has_value()) {
            return ret;
        }
    }

    return LINGLONG_OK;
}

namespace {

// Build the script content for a wrapper script: each element of command is
// single-quoted for shell safety.
std::string buildWrapperScriptContent(const std::string &appID,
                                      const std::vector<std::string> &command)
{
    auto quotedAppID = common::strings::quoteBashArg(appID);

    std::string cmdArgs;
    for (const auto &arg : command) {
        if (!cmdArgs.empty()) {
            cmdArgs += ' ';
        }
        cmdArgs += common::strings::quoteBashArg(arg);
    }
    return fmt::format("#!/usr/bin/env sh\nexec ll-cli run {} -- {} \"$@\"\n",
                       quotedAppID,
                       cmdArgs);
}

// Content: #!/usr/bin/env sh\nexec ll-cli run <appID> -- <command...> "$@"
// The wrapper is created atomically with O_EXCL. If the file already exists (e.g. a
// previous version was installed), the creation is idempotent: identical content is a
// no-op and different content is overwritten, so the script always tracks the latest command.
utils::error::Result<void>
createBinaryWrapperScript(const std::filesystem::path &path,
                          const std::string &appID,
                          const std::vector<std::string> &command) noexcept
{
    LINGLONG_TRACE(fmt::format("create binary wrapper script {}", path.string()));

    auto dir = path.parent_path();
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) {
        return LINGLONG_ERR(
          fmt::format("create directories for {}: {}", path.string(), ec.message()));
    }

    const std::string content = buildWrapperScriptContent(appID, command);

    int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0755);
    if (fd < 0) {
        if (errno != EEXIST) {
            return LINGLONG_ERR(
              fmt::format("open {}: {}", path.string(), common::error::errorString(errno)));
        }

        // The wrapper already exists. Keep it untouched when the content matches, otherwise
        // overwrite so the exported command always reflects the latest version.
        auto existing = linglong::utils::readFile(path);
        if (existing && *existing == content) {
            return LINGLONG_OK;
        }
        fd = ::open(path.c_str(), O_WRONLY | O_TRUNC | O_CLOEXEC);
        if (fd < 0) {
            return LINGLONG_ERR(fmt::format("open {} for overwrite: {}",
                                            path.string(),
                                            common::error::errorString(errno)));
        }
    }

    // fchmod ensures executable bit regardless of process umask
    if (::fchmod(fd, 0755) != 0) {
        ::close(fd);
        std::error_code rmEc;
        std::filesystem::remove(path, rmEc);
        return LINGLONG_ERR(
          fmt::format("fchmod {}: {}", path.string(), common::error::errorString(errno)));
    }

    ssize_t written = ::write(fd, content.data(), content.size());
    if (written < 0) {
        ::close(fd);
        std::error_code rmEc;
        std::filesystem::remove(path, rmEc);
        return LINGLONG_ERR(
          fmt::format("write to {}: {}", path.string(), common::error::errorString(errno)));
    }
    if (static_cast<size_t>(written) != content.size()) {
        ::close(fd);
        std::error_code rmEc;
        std::filesystem::remove(path, rmEc);
        return LINGLONG_ERR(fmt::format("partial write to {}", path.string()));
    }

    if (::close(fd) != 0) {
        std::error_code rmEc;
        std::filesystem::remove(path, rmEc);
        return LINGLONG_ERR(
          fmt::format("close {}: {}", path.string(), common::error::errorString(errno)));
    }

    return LINGLONG_OK;
}
} // namespace

utils::error::Result<void>
OSTreeRepo::exportAppBinaries(const std::filesystem::path &rootEntriesDir,
                              const api::types::v1::RepositoryCacheLayersItem &item) noexcept
{
    LINGLONG_TRACE(fmt::format("export app binaries for {}", item.info.id));

    // The appid-named wrapper belongs to the selected main module.
    if (!isPrimaryModule(item.info.packageInfoV2Module)) {
        return LINGLONG_OK;
    }

    // command is required for app kind; guard defensively
    const auto &cmd = item.info.command.value_or(std::vector<std::string>{});
    if (cmd.empty()) {
        // A previous version may have exported a wrapper script. Drop it so entries/bin
        // matches the current (command-less) layer, consistent with the cleanup that
        // unexportAppEntries performs.
        LogW("Skipping binary export for {}: command field is empty; removing stale wrapper",
             item.info.id);
        auto staleBinDir = rootEntriesDir / "bin";
        auto staleAppBinDir = staleBinDir / "apps" / item.info.id;
        std::error_code staleEc;
        std::filesystem::remove(staleBinDir / item.info.id, staleEc);
        std::filesystem::remove_all(staleAppBinDir, staleEc);
        return LINGLONG_OK;
    }

    auto binDir = rootEntriesDir / "bin";
    // Actual scripts live under entries/bin/apps/APPID/bin/
    auto appBinDir = binDir / "apps" / item.info.id / "bin";

    // The entries/bin and entries/share dirs are not pre-created by tmpfiles
    // anymore; the wrapper script path below creates entries/bin/apps/<APPID>/bin,
    // while entries/share (referenced by the environment injection) is ensured here.
    std::error_code dirEc;
    std::filesystem::create_directories(rootEntriesDir / "share", dirEc);
    if (dirEc) {
        return LINGLONG_ERR(
          fmt::format("create {}: {}", (rootEntriesDir / "share").string(), dirEc.message()));
    }

    const auto &name = item.info.id;
    auto script = createBinaryWrapperScript(appBinDir / name, name, cmd);
    if (!script) {
        return LINGLONG_ERR(script);
    }

    // The public link is relative to entries/bin, even during an entries rebuild.
    const auto linkPath = binDir / name;
    const auto target = std::filesystem::path("apps") / name / "bin" / name;
    std::error_code ec;
    std::filesystem::remove(linkPath, ec);
    if (ec) {
        return LINGLONG_ERR("cannot replace application wrapper link", ec);
    }
    std::filesystem::create_symlink(target, linkPath, ec);
    if (ec) {
        return LINGLONG_ERR("cannot link application wrapper", ec);
    }
    return LINGLONG_OK;
}

utils::error::Result<void>
OSTreeRepo::exportLayerSignData(const std::filesystem::path &rootEntriesDir,
                                const api::types::v1::RepositoryCacheLayersItem &item) noexcept
{
    LINGLONG_TRACE(fmt::format("export sign data for {}", item.info.id));

    auto shouldExport = this->shouldExportSignData();
    if (!shouldExport) {
        return LINGLONG_ERR("check whether layer sign data should be exported", shouldExport);
    }
    if (!*shouldExport) {
        return LINGLONG_OK;
    }

    auto layerDir = getLayerDir(item);
    if (!layerDir) {
        return LINGLONG_ERR("get layer dir", layerDir);
    }

    auto source = layerDir->path() / "entries" / elfVerifyPath;
    std::error_code ec;
    auto exists = std::filesystem::exists(source, ec);
    if (ec) {
        return LINGLONG_ERR(fmt::format("Failed to check file existence: {}", source), ec);
    }
    if (!exists) {
        return LINGLONG_OK;
    }

    auto relativeDestination = std::filesystem::path(elfVerifyPath) / item.commit;
    return this->exportDir(item.info.id, source, rootEntriesDir, relativeDestination, 10);
}

utils::error::Result<bool> OSTreeRepo::shouldExportSignData() const noexcept
{
    LINGLONG_TRACE("check whether layer sign data should be exported");

    const std::filesystem::path exportDirConfigPath = LINGLONG_DATA_DIR "/export-dirs.json";
    std::error_code ec;
    auto exists = std::filesystem::exists(exportDirConfigPath, ec);
    if (ec) {
        return LINGLONG_ERR("check export config file", ec);
    }
    if (!exists) {
        return false;
    }
    auto exportDirConfig =
      linglong::utils::serialize::LoadJSONFile<linglong::api::types::v1::ExportDirs>(
        exportDirConfigPath);
    if (!exportDirConfig) {
        return LINGLONG_ERR(
          fmt::format("failed to load export config file: {}", exportDirConfigPath));
    }

    return std::find(exportDirConfig->exportPaths.cbegin(),
                     exportDirConfig->exportPaths.cend(),
                     std::string{ elfVerifyPath })
      != exportDirConfig->exportPaths.cend();
}

utils::error::Result<void>
OSTreeRepo::unexportLayerSignData(const std::filesystem::path &rootEntriesDir,
                                  const api::types::v1::RepositoryCacheLayersItem &item) noexcept
{
    LINGLONG_TRACE(fmt::format("unexport sign data for {}", item.info.id));

    auto signDataDir = rootEntriesDir / elfVerifyPath / item.commit;
    std::error_code ec;
    std::filesystem::remove_all(signDataDir, ec);
    if (ec) {
        return LINGLONG_ERR(fmt::format("failed to remove sign data directory {}", signDataDir),
                            ec);
    }

    auto signDataRoot = rootEntriesDir / elfVerifyPath;
    auto exists = std::filesystem::exists(signDataRoot, ec);
    if (ec) {
        return LINGLONG_ERR("failed to check sign data directory", ec);
    }
    if (exists && std::filesystem::is_empty(signDataRoot, ec)) {
        std::filesystem::remove(signDataRoot, ec);
    }
    if (ec) {
        return LINGLONG_ERR("failed to remove empty sign data directory", ec);
    }

    return LINGLONG_OK;
}

std::unordered_map<package::Reference, std::size_t>
selectDefaultApps(const std::vector<LayerItem> &layers) noexcept
{
    std::set<std::pair<std::string, std::string>> seen;
    std::unordered_map<package::Reference, std::size_t> defaults;
    for (std::size_t i = 0; i < layers.size(); ++i) {
        const auto &item = layers[i];
        if (!isAvailable(item) || item.info.kind != "app" || !isPrimaryModule(moduleName(item))) {
            continue;
        }
        auto ref = package::Reference::fromPackageInfo(item.info);
        if (!ref) {
            LogW("skipping invalid application reference: {}", ref.error());
            continue;
        }
        if (seen.emplace(ref->id, ref->arch.toString()).second) {
            defaults.emplace(std::move(*ref), i);
        } else if (moduleName(item) == "binary") {
            // A binary can supersede a legacy runtime only within the selected reference.
            auto selected = defaults.find(*ref);
            if (selected != defaults.end()) {
                selected->second = i;
            }
        }
    }
    return defaults;
}

utils::error::Result<std::vector<LayerView>>
OSTreeRepo::selectDefaultViews(const std::vector<LayerItem> &layers) const noexcept
{
    LINGLONG_TRACE("select default installed views");

    const auto apps = selectDefaultApps(layers);
    // Group the snapshot once, preserving cache order without querying it again per reference.
    std::unordered_map<package::Reference, std::size_t> groups;
    std::vector<LayerView> grouped;
    for (auto &item : layers) {
        auto ref = package::Reference::fromPackageInfo(item.info);
        if (!ref) {
            return LINGLONG_ERR(ref);
        }
        if (item.info.kind == "app" && apps.count(*ref) == 0) {
            continue;
        }
        auto [it, inserted] = groups.try_emplace(*ref, grouped.size());
        if (inserted) {
            grouped.emplace_back();
        }
        grouped[it->second].push_back(item);
    }

    std::vector<LayerView> views;
    views.reserve(grouped.size());
    for (auto &view : grouped) {
        if (orderModules(view)) {
            views.push_back(std::move(view));
        }
    }
    return views;
}

utils::error::Result<void> OSTreeRepo::fixExportAllEntries() noexcept
{
    LINGLONG_TRACE("fix all exported entries");
    RepositoryWriteLock writeLock(repoDir);
    if (!writeLock) {
        return LINGLONG_ERR("cannot lock repository");
    }
    auto refreshed = cache->load();
    if (!refreshed) {
        return LINGLONG_ERR(refreshed);
    }

    const auto exportVersion = getEntriesDir() / ".version";
    auto data = utils::readFile(exportVersion);
    if (data && data == LINGLONG_EXPORT_VERSION) {
        LogD("skip export entry, already exported: {} {}", exportVersion, *data);
        return LINGLONG_OK;
    }

    const auto layers = queryLayers(LayerQuery::available());
    auto views = selectDefaultViews(layers);
    if (!views) {
        return LINGLONG_ERR(views);
    }
    auto exported = exportAllEntries(writeLock, layers, *views);
    if (!exported) {
        return LINGLONG_ERR(exported);
    }
    return utils::writeFile(exportVersion, LINGLONG_EXPORT_VERSION);
}

utils::error::Result<void>
OSTreeRepo::exportAllEntries(const RepositoryWriteLock &writeLock,
                             const std::vector<LayerItem> &layers,
                             const std::vector<LayerView> &views) noexcept
{
    LINGLONG_TRACE("export all entries");
    if (!writeLock.owns(repoDir)) {
        return LINGLONG_ERR("cannot lock repository");
    }

    std::error_code ec;
    const auto id = QUuid::createUuid().toString(QUuid::Id128);
    const auto entriesDir = repoDir / ("entries_new_" + id).toStdString();
    std::filesystem::create_directory(entriesDir, ec);
    if (ec) {
        return LINGLONG_ERR("create temp share directory", ec);
    }
    auto cleanup = utils::finally::finally([&entriesDir] {
        std::error_code error;
        std::filesystem::remove_all(entriesDir, error);
        if (error) {
            LogW("failed to clean temporary entries directory {}: {}",
                 entriesDir.string(),
                 error.message());
        }
    });

    for (const auto &item : layers) {
        auto signs = exportLayerSignData(entriesDir, item);
        if (!signs) {
            return LINGLONG_ERR(signs);
        }
    }

    for (const auto &view : views) {
        for (const auto &layer : view) {
            auto directory = getLayerDir(layer);
            if (!directory) {
                return LINGLONG_ERR(directory);
            }
        }
        const auto &primary = view.front();
        if (primary.info.kind == "app") {
            auto wrapper = exportAppBinaries(entriesDir, primary);
            if (!wrapper) {
                return LINGLONG_ERR(wrapper);
            }

            for (const auto &layer : view) {
                auto exported = exportAppEntries(entriesDir, layer);
                if (!exported) {
                    return LINGLONG_ERR(exported);
                }
            }
        }
    }

    const auto currentEntries = getEntriesDir();
    const auto existsOldEntries = std::filesystem::exists(currentEntries, ec);
    if (ec) {
        return LINGLONG_ERR("check entries directory", ec);
    }
    if (!existsOldEntries) {
        std::filesystem::rename(entriesDir, currentEntries, ec);
        if (ec) {
            return LINGLONG_ERR("rename new entries directory", ec);
        }
    } else {
        const auto oldID = QUuid::createUuid().toString(QUuid::Id128).toStdString();
        const auto oldEntriesDir = repoDir / ("entries_old_" + oldID);
        std::filesystem::rename(currentEntries, oldEntriesDir, ec);
        if (ec) {
            return LINGLONG_ERR("rename old share directory", ec);
        }
        std::filesystem::rename(entriesDir, currentEntries, ec);
        if (ec) {
            std::error_code restored;
            std::filesystem::rename(oldEntriesDir, currentEntries, restored);
            if (restored) {
                LogE("failed to restore entries directory: {}", restored.message());
            }
            return LINGLONG_ERR("create new share directory", ec);
        }
        std::filesystem::remove_all(oldEntriesDir, ec);
        if (ec) {
            return LINGLONG_ERR("remove old share directory", ec);
        }
    }

    updateSharedInfo();
    return LINGLONG_OK;
}

void OSTreeRepo::updateSharedInfo() noexcept
{
    auto defaultApplicationDir = this->repoDir / "entries/share/applications";
    // 自定义desktop安装路径
    auto desktopExportPath = std::string{ LINGLONG_EXPORT_PATH } + "/applications";
    auto customApplicationDir = this->repoDir / "entries" / desktopExportPath;
    auto mimeDataDir = this->repoDir / "entries/share/mime";

    std::vector<std::string> desktopDirs;
    std::error_code ec;
    if (std::filesystem::exists(defaultApplicationDir, ec)) {
        desktopDirs.emplace_back(defaultApplicationDir.string());
    }

    if (defaultApplicationDir != customApplicationDir) {
        if (std::filesystem::exists(customApplicationDir, ec)) {
            desktopDirs.emplace_back(customApplicationDir.string());
        } else {
            LogW("custom application dir {} does not exist, ignoring", customApplicationDir);
        }
    }

    // 更新 desktop database
    if (!desktopDirs.empty()) {
        auto ret = utils::Cmd("update-desktop-database").exec(desktopDirs);
        if (!ret) {
            LogW("failed to update desktop database in {}",
                 common::strings::join(desktopDirs, ' '));
        }
    }

    // 更新 mime type database
    if (std::filesystem::exists(mimeDataDir, ec)) {
        auto ret = utils::Cmd("update-mime-database").exec({ mimeDataDir });
        if (!ret) {
            LogW("failed to update mime type database in {}: {}", mimeDataDir, ret.error());
        }
    }
}

std::vector<LayerItem> OSTreeRepo::queryLayers(const LayerQuery &query) const noexcept
{
    if (!query.filter()) {
        return {};
    }
    return cache->queryLayerItem(*query.filter());
}

LayerView OSTreeRepo::getDefaultView(const package::Reference &ref) const noexcept
{
    auto items = queryLayers(LayerQuery::available().reference(ref));
    if (!orderModules(items)) {
        return {};
    }
    return items;
}

std::optional<LayerItem> OSTreeRepo::getRefModuleItem(const package::Reference &ref,
                                                      const std::string &module) const noexcept
{
    // Prefer a usable main module over an interrupted checkout, then binary over runtime.
    const auto priority = [](const LayerItem &item) {
        return std::pair{ isAvailable(item), moduleName(item) == "binary" };
    };
    std::optional<LayerItem> candidate;
    for (auto &item : queryLayers(moduleCandidates(ref, module).deleted(false))) {
        if (!candidate || priority(item) > priority(*candidate)) {
            candidate = std::move(item);
        }
    }
    return candidate;
}

utils::error::Result<LayerItem> OSTreeRepo::stageLayer(const RepositoryWriteLock &writeLock,
                                                       LayerItem item) noexcept
{
    LINGLONG_TRACE("stage acquired layer");
    if (!writeLock.owns(repoDir)) {
        return LINGLONG_ERR("cannot lock repository");
    }

    auto reference = package::Reference::fromPackageInfo(item.info);
    if (!reference) {
        return LINGLONG_ERR(reference);
    }

    // A fresh pull or import identifies the requested commit. A retained copy must stay
    // hidden until the whole batch is ready, even when its deployment can be reused.
    const auto key = moduleKey(item.info.packageInfoV2Module);
    std::optional<LayerItem> identical;
    std::vector<LayerItem> superseded;
    for (auto &old : queryLayers(LayerQuery::all().reference(*reference))) {
        if (old.commit == item.commit) {
            if (old.state == LayerState::Removing) {
                return LINGLONG_ERR(
                  "identical commit is being removed; finish cleanup before installing");
            }
            identical = std::move(old);
        } else if (old.state == LayerState::CheckingOut && !old.deleted.value_or(false)
                   && moduleKey(old.info.packageInfoV2Module) == key) {
            old.deleted = true;
            old.state = LayerState::Removing;
            superseded.push_back(std::move(old));
        }
    }
    if (!superseded.empty()) {
        auto retired = cache->updateLayerItems(superseded);
        if (!retired) {
            return LINGLONG_ERR(retired);
        }

        auto committed = cache->commit();
        if (!committed) {
            return LINGLONG_ERR(committed);
        }
    }

    if (identical) {
        return std::move(*identical);
    }

    item.state = LayerState::CheckingOut;
    item.deleted = false;

    auto added = cache->addLayerItem(item);
    if (!added) {
        return LINGLONG_ERR(added);
    }

    auto committed = cache->commit();
    if (!committed) {
        return LINGLONG_ERR(committed);
    }

    return item;
}

utils::error::Result<LayerItem> OSTreeRepo::checkoutLayer(const RepositoryWriteLock &writeLock,
                                                          LayerItem item) noexcept
{
    LINGLONG_TRACE("checkout acquired layer");
    if (!writeLock.owns(repoDir)) {
        return LINGLONG_ERR("cannot lock repository");
    }

    if (item.state == LayerState::Removing || !item.state) {
        return LINGLONG_ERR("layer cannot be installed");
    }

    auto dir = prepareLayerDirectory(item);
    if (!dir) {
        return LINGLONG_ERR(dir);
    }
    return item;
}

utils::error::Result<void> OSTreeRepo::commitLayers(const RepositoryWriteLock &writeLock,
                                                    std::vector<LayerItem> items,
                                                    LayerView *view,
                                                    AppVersionPolicy appVersionPolicy,
                                                    bool replaceModuleSet) noexcept
{
    LINGLONG_TRACE("commit installed modules");
    if (!writeLock.owns(repoDir) || items.empty()) {
        return LINGLONG_ERR("cannot commit an empty or unlocked module batch");
    }
    auto ref = package::Reference::fromPackageInfo(items.front().info);
    if (!ref) {
        return LINGLONG_ERR(ref);
    }
    std::set<std::string> modules;
    for (const auto &item : items) {
        if (referenceKey(item) != ref->toString()
            || !modules.insert(moduleKey(item.info.packageInfoV2Module)).second) {
            return LINGLONG_ERR("invalid module batch");
        }
    }
    auto previous =
      queryLayers(LayerQuery::available().id(ref->id).architecture(ref->arch.toString()));
    const auto version = ref->version.toString();
    const bool replaceAppVersions =
      appVersionPolicy == AppVersionPolicy::ReplaceOthers && items.front().info.kind == "app";
    std::vector<LayerItem> retired;
    for (auto &old : previous) {
        const bool sameReference = old.info.version == version && old.info.channel == ref->channel;
        if (!sameReference && !(replaceAppVersions && old.info.kind == "app")) {
            continue;
        }
        if (sameReference) {
            if (!replaceModuleSet && !modules.count(moduleKey(old.info.packageInfoV2Module))) {
                items.push_back(std::move(old));
                continue;
            }
            if (std::any_of(items.begin(), items.end(), [&](const auto &item) {
                    return item.commit == old.commit;
                })) {
                continue;
            }
        }
        old.deleted = true;
        retired.push_back(std::move(old));
    }
    if (findPrimaryModule(items.begin(), items.end()) == items.end()) {
        return LINGLONG_ERR("installation requires a main module");
    }
    auto finished = finishLayers(writeLock, items);
    if (!finished) {
        return LINGLONG_ERR(finished);
    }
    // Readers of this repository instance must also see a single switch.
    std::vector<LayerItem> changes = std::move(retired);
    changes.insert(changes.end(), items.begin(), items.end());
    auto updated = cache->updateLayerItems(changes);
    if (!updated) {
        return LINGLONG_ERR(updated);
    }
    auto committed = cache->commit();
    if (!committed) {
        return LINGLONG_ERR(committed);
    }
    if (view) {
        orderModules(items);
        *view = std::move(items);
    }
    return LINGLONG_OK;
}

utils::error::Result<void> OSTreeRepo::finishLayers(const RepositoryWriteLock &writeLock,
                                                    std::vector<LayerItem> &items) noexcept
{
    LINGLONG_TRACE("complete module exports");
    if (!writeLock.owns(repoDir)) {
        return LINGLONG_ERR("cannot modify repository without its write lock");
    }
    if (std::any_of(items.begin(), items.end(), [](const auto &item) {
            return !isAvailable(item);
        })) {
        std::error_code ec;
        std::filesystem::create_directories(getEntriesDir(), ec);
        if (ec) {
            return LINGLONG_ERR("cannot create entries directory", ec);
        }
    }
    for (auto &item : items) {
        if (isAvailable(item)) {
            continue;
        }
        auto directory = getLayerDir(item);
        if (!directory) {
            return LINGLONG_ERR(directory);
        }
        auto exported = exportLayerSignData(getEntriesDir(), item);
        if (!exported) {
            return LINGLONG_ERR(exported);
        }
        item.state = LayerState::Ready;
        item.deleted = false;
    }
    return LINGLONG_OK;
}

utils::error::Result<api::types::v1::RepositoryCacheLayersItem>
OSTreeRepo::getLayerItem(const package::Reference &ref, std::string module) const noexcept
{
    LINGLONG_TRACE(fmt::format("get latest layer of {}", ref.toString()));
    auto item = getRefModuleItem(ref, module);
    if (!item) {
        return LINGLONG_ERR("failed to query layer " + ref.toString() + "/" + module);
    }
    return std::move(*item);
}

utils::error::Result<LayerItem>
OSTreeRepo::checkExtraModuleInstall(const package::Reference &ref) const noexcept
{
    LINGLONG_TRACE("check extra module installation for " + ref.toString());
    auto primary = getLayerItem(ref);
    if (primary && isAvailable(*primary)) {
        return primary;
    }

    // Only look across channels to diagnose a missing exact match.
    const auto installed = queryLayers(LayerQuery::available()
                                         .primary()
                                         .id(ref.id)
                                         .version(ref.version.toString())
                                         .architecture(ref.arch.toString()));
    const auto main = findPrimaryModule(installed.begin(), installed.end());
    if (main != installed.end() && main->info.channel != ref.channel) {
        return LINGLONG_ERR(fmt::format("Channel mismatch. The installed main module uses '{}', "
                                        "but the requested module uses '{}'.",
                                        main->info.channel,
                                        ref.channel));
    }
    return LINGLONG_ERR("no matched Ready main module found",
                        utils::error::ErrorCode::AppInstallModuleRequireAppFirst);
}

std::filesystem::path OSTreeRepo::layerPath(const std::string &commit) const noexcept
{
    return this->repoDir / "layers" / commit;
}

auto OSTreeRepo::getLayerDir(const std::string &commit) const noexcept
  -> utils::error::Result<package::LayerDir>
{
    LINGLONG_TRACE(fmt::format("get dir from commit {}", commit));

    auto dir = this->layerPath(commit);
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec)) {
        return LINGLONG_ERR(fmt::format("{} doesn't exist", dir));
    }

    return dir;
}

auto OSTreeRepo::getLayerDir(const api::types::v1::RepositoryCacheLayersItem &layer) const noexcept
  -> utils::error::Result<package::LayerDir>
{
    LINGLONG_TRACE(fmt::format("get dir from layer {}", layer.commit));
    return getLayerDir(layer.commit);
}

auto OSTreeRepo::getLayerDir(const package::Reference &ref,
                             const std::string &module) const noexcept
  -> utils::error::Result<package::LayerDir>
{
    LINGLONG_TRACE(fmt::format("get dir from ref {}", ref.toString()));

    auto layer = this->getLayerItem(ref, module);
    if (!layer) {
        LogD("no such item: {}/{}:{}", ref.toString(), module, layer.error().message());
        return LINGLONG_ERR(layer);
    }

    if (!isAvailable(*layer)) {
        return LINGLONG_ERR("layer is not an available candidate");
    }
    return getLayerDir(*layer);
}

utils::error::Result<utils::TemporaryDirectory> OSTreeRepo::createTempMergedModuleDir(
  const package::Reference &ref, const std::vector<std::string> &modules) const noexcept
{
    LINGLONG_TRACE("check out modules for export " + ref.toString());

    // Preserve the default view's precedence. ADD_FILES keeps the first file at each path.
    auto items = getDefaultView(ref);
    const auto excluded = [&](const auto &item) {
        return std::find(modules.begin(), modules.end(), moduleName(item)) == modules.end();
    };
    items.erase(std::remove_if(items.begin(), items.end(), excluded), items.end());
    if (items.empty() || items.size() != modules.size()
        || !isPrimaryModule(moduleName(items.front()))) {
        return LINGLONG_ERR("invalid or missing modules for export: " + ref.toString());
    }

    // Stay on the repository filesystem so OSTree can hard-link the objects.
    auto directory = utils::TemporaryDirectory::create(".export-", repoDir);
    if (!directory) {
        return LINGLONG_ERR(directory);
    }
    OstreeRepoCheckoutAtOptions options{};
    options.overwrite_mode = OSTREE_REPO_CHECKOUT_OVERWRITE_ADD_FILES;
    for (const auto &item : items) {
        g_autoptr(GError) error = nullptr;
        if (!ostree_repo_checkout_at(ostreeRepo.get(),
                                     &options,
                                     AT_FDCWD,
                                     directory->path().c_str(),
                                     item.commit.c_str(),
                                     nullptr,
                                     &error)) {
            return LINGLONG_ERR(
              fmt::format("checkout module {} for export: {}", moduleName(item), ptr_view(error)));
        }
    }
    return directory;
}

// get all module list
utils::error::Result<std::vector<std::string>> OSTreeRepo::getRemoteModuleList(
  const package::Reference &ref, const api::types::v1::Repo &repo) const noexcept
{
    LINGLONG_TRACE("get remote module list");
    auto fuzzy =
      package::FuzzyReference::create(ref.channel, ref.id, ref.version.toString(), ref.arch);
    if (!fuzzy.has_value()) {
        return LINGLONG_ERR("create fuzzy reference", fuzzy);
    }
    auto list = this->searchRemote(*fuzzy, repo, true);
    if (!list.has_value()) {
        return LINGLONG_ERR("list remote reference", fuzzy);
    }
    if (list->size() == 0) {
        return {};
    }

    std::vector<std::string> modules;
    for (const auto &ref : *list) {
        modules.emplace_back(ref.packageInfoV2Module);
    }
    std::sort(modules.begin(), modules.end());
    auto it = std::unique(modules.begin(), modules.end());
    modules.erase(it, modules.end());
    return modules;
}

// get all module list
std::vector<std::string> OSTreeRepo::getModuleList(const package::Reference &ref) const noexcept
{
    std::vector<std::string> modules;
    for (const auto &layer : queryLayers(LayerQuery::available().reference(ref))) {
        modules.push_back(layer.info.packageInfoV2Module);
    }
    std::sort(modules.begin(), modules.end());
    return modules;
}

QString getOriginRawExec(const QString &execArgs, [[maybe_unused]] const QString &id)
{
    // Note: These strings have appeared in the app-conf-generator.sh of linglong-builder.
    // We need to remove them.

    const QString oldExec = "--exec ";
    const QString newExec = "-- ";

    auto index = execArgs.indexOf(oldExec);
    if (index != -1) {
        return execArgs.mid(index + oldExec.length());
    }

    index = execArgs.indexOf(newExec);
    if (index != -1) {
        return execArgs.mid(index + newExec.length());
    }

    LogE("'-- ' or '--exec ' is not exist in {}, return an empty string", execArgs.toStdString());
    return "";
}

QString buildDesktopExec(QString origin, const QString &appID) noexcept
{
    auto newExec = QString{ "%1 run %2 " }.arg(LINGLONG_CLIENT_PATH, appID);

    if (origin.isEmpty()) {
        Q_ASSERT(false);
        return newExec;
    }

    auto *begin = origin.begin();
    while (true) {
        if (begin == origin.end()) {
            break;
        }

        begin = std::find(begin, origin.end(), '%');
        if (begin == origin.end()) {
            break;
        }

        auto *next = begin + 1;
        if (next == origin.end()) {
            break;
        }

        if (*next == '%') {
            begin = next + 1;
            continue;
        }

        QString code{ *next };
        switch (next->toLatin1()) {
        case 'f':
            [[fallthrough]];
        case 'F': {
            origin.insert(next - origin.begin(), '%');
            auto tmp = QString{ "--file %%1 -- -- %2" }.arg(std::move(code), std::move(origin));
            newExec.append(tmp);
            return newExec;
        }
        case 'u':
            [[fallthrough]];
        case 'U': {
            origin.insert(next - origin.begin(), '%');
            auto tmp = QString{ "--url %%1 -- -- %2" }.arg(std::move(code), std::move(origin));
            newExec.append(tmp);
            return newExec;
        }
        default: {
            LogD("no need to mapping {}", next->toLatin1());
        } break;
        }

        break;
    }

    return newExec.append(QString{ "-- %1" }.arg(origin));
}

utils::error::Result<void> desktopFileRewrite(const QString &filePath, const QString &id)
{
    LINGLONG_TRACE(fmt::format("rewrite desktop file {}", filePath.toStdString()));

    auto file = common::GKeyFileWrapper::New(filePath);
    if (!file) {
        return LINGLONG_ERR(file);
    }

    const auto groups = file->getGroups();
    // set Exec
    for (const auto &group : groups) {
        auto hasExecRet = file->hasKey("Exec", group);
        if (!hasExecRet) {
            return LINGLONG_ERR(hasExecRet);
        }

        const auto &hasExec = *hasExecRet;
        if (!hasExec) {
            continue;
        }

        auto originExec = file->getValue<QString>("Exec", group);
        if (!originExec) {
            return LINGLONG_ERR(originExec);
        }
        const auto &originExecStr = originExec->toStdString();

        auto rawExec = *originExec;
        if (originExec->contains(LINGLONG_CLIENT_NAME)) {
            LogD("The Exec section in {} has been generated, rewrite again.",
                 filePath.toStdString());
            rawExec = getOriginRawExec(*originExec, id);
        }

        file->setValue("Exec", buildDesktopExec(rawExec, id), group);
    }

    file->setValue("TryExec", LINGLONG_CLIENT_PATH, common::GKeyFileWrapper::DesktopEntry);
    file->setValue("X-linglong", id, common::GKeyFileWrapper::DesktopEntry);

    // save file
    auto ret = file->saveToFile(filePath);
    if (!ret) {
        return LINGLONG_ERR(ret);
    }

    return LINGLONG_OK;
}

utils::error::Result<void> dbusServiceRewrite(const QString &filePath, const QString &id)
{
    LINGLONG_TRACE(fmt::format("rewrite dbus service file {}", filePath.toStdString()));

    auto file = common::GKeyFileWrapper::New(filePath);
    if (!file) {
        return LINGLONG_ERR(file);
    }

    auto hasExecRet = file->hasKey("Exec", common::GKeyFileWrapper::DBusService);
    if (!hasExecRet) {
        return LINGLONG_ERR(hasExecRet);
    }
    const auto &hasExec = *hasExecRet;
    if (!hasExec) {
        LogW("DBus service {} has no Exec Section.", filePath.toStdString());
        return LINGLONG_OK;
    }

    auto originExec = file->getValue<QString>("Exec", common::GKeyFileWrapper::DBusService);
    if (!originExec) {
        return LINGLONG_ERR(originExec);
    }

    auto rawExec = *originExec;
    if (originExec->contains(LINGLONG_CLIENT_NAME)) {
        LogD("The Exec section in {} has been generated, rewrite again.", filePath.toStdString());
        rawExec = getOriginRawExec(*originExec, id);
    }

    auto newExec = QString("%1 run %2 -- %3").arg(LINGLONG_CLIENT_PATH, id, rawExec);
    file->setValue("Exec", newExec, common::GKeyFileWrapper::DBusService);

    auto ret = file->saveToFile(filePath);
    if (!ret) {
        return LINGLONG_ERR(ret);
    }

    return LINGLONG_OK;
}

utils::error::Result<void> systemdServiceRewrite(const QString &filePath, const QString &id)
{
    LINGLONG_TRACE(fmt::format("rewrite systemd user service {}", filePath.toStdString()));

    // Related doc: https://www.freedesktop.org/software/systemd/man/latest/systemd.service.html
    // NOTE: The key is allowed to be repeated in the service group
    QStringList execKeys{ "ExecStart", "ExecStartPost", "ExecCondition",
                          "ExecStop",  "ExecStopPost",  "ExecReload" };
    auto file = common::GKeyFileWrapper::New(filePath);
    if (!file) {
        return LINGLONG_ERR(file);
    }

    auto keysRet = file->getkeys(common::GKeyFileWrapper::SystemdService);
    if (!keysRet) {
        return LINGLONG_ERR(keysRet);
    }
    const auto &keys = *keysRet;

    for (const auto &key : keys) {
        if (!execKeys.contains(key)) {
            continue;
        }

        auto originExec = file->getValue<QString>(key, common::GKeyFileWrapper::SystemdService);
        if (!originExec) {
            return LINGLONG_ERR(originExec);
        }

        auto rawExec = *originExec;
        if (originExec->contains(LINGLONG_CLIENT_NAME)) {
            LogD("The Exec section in {} has been generated, rewrite again.",
                 filePath.toStdString());
            rawExec = getOriginRawExec(*originExec, id);
        }

        auto newExec = QString("%1 run %2 -- %3").arg(LINGLONG_CLIENT_PATH, id, rawExec);
        file->setValue(key, newExec, common::GKeyFileWrapper::SystemdService);
    }

    auto ret = file->saveToFile(filePath);
    if (!ret) {
        return LINGLONG_ERR(ret);
    }

    return LINGLONG_OK;
}

utils::error::Result<void> contextMenuRewrite(const QString &filePath, const QString &id)
{
    LINGLONG_TRACE(fmt::format("rewrite context menu{}", filePath.toStdString()));

    auto file = common::GKeyFileWrapper::New(filePath);
    if (!file) {
        return LINGLONG_ERR(file);
    }

    const auto groups = file->getGroups();
    // set Exec
    for (const auto &group : groups) {
        auto hasExecRet = file->hasKey("Exec", group);
        if (!hasExecRet) {
            return LINGLONG_ERR(hasExecRet);
        }
        const auto &hasExec = *hasExecRet;
        // first group has no Exec, just skip it
        if (!hasExec) {
            continue;
        }

        auto originExec = file->getValue<QString>("Exec", group);
        if (!originExec) {
            return LINGLONG_ERR(originExec);
        }
        auto rawExec = *originExec;
        if (originExec->contains(LINGLONG_CLIENT_NAME)) {
            LogD("The Exec section in {} has been generated, rewrite again.",
                 filePath.toStdString());
            rawExec = getOriginRawExec(*originExec, id);
        }

        file->setValue("Exec", buildDesktopExec(rawExec, id), group);
    }

    auto ret = file->saveToFile(filePath);
    if (!ret) {
        return LINGLONG_ERR(ret);
    }

    return LINGLONG_OK;
}

utils::error::Result<void> OSTreeRepo::IniLikeFileRewrite(const QFileInfo &info,
                                                          const QString &id) noexcept
{
    LINGLONG_TRACE("ini-like file rewrite");

    if (info.path().contains("share/applications") && info.suffix() == "desktop") {
        auto ret = desktopFileRewrite(info.absoluteFilePath(), id);
        if (!ret) {
            return LINGLONG_ERR(ret);
        }
        // In KDE environment, every desktop should own the executable permission
        // We just set the file permission to 0755 here.
        if (!QFile::setPermissions(info.absoluteFilePath(),
                                   QFileDevice::ReadOwner | QFileDevice::WriteOwner
                                     | QFileDevice::ExeOwner | QFileDevice::ReadGroup
                                     | QFileDevice::ExeGroup | QFileDevice::ReadOther
                                     | QFileDevice::ExeOther)) {
            LogE("Failed to chmod {}", info.absoluteFilePath().toStdString());
            Q_ASSERT(false);
        }

    } else if (info.path().contains("share/dbus-1") && info.suffix() == "service") {
        return dbusServiceRewrite(info.absoluteFilePath(), id);
    } else if (info.path().contains("share/systemd/user") && info.suffix() == "service") {
        return systemdServiceRewrite(info.absoluteFilePath(), id);
    } else if (info.path().contains("share/applications/context-menus")
               && info.suffix() == "conf") {
        return contextMenuRewrite(info.absoluteFilePath(), id);
    }

    return LINGLONG_OK;
}

utils::error::Result<package::ReferenceWithRepo> OSTreeRepo::resolveRemoteRequirement(
  const package::FuzzyReference &fuzzyRef, const std::string &module) const noexcept
{
    LINGLONG_TRACE("get latest reference");

    auto candidates = this->matchRemoteByPriority(fuzzyRef);
    if (!candidates) {
        return LINGLONG_ERR(candidates);
    }

    auto latestPackage = candidates->getLatestPackage();
    if (!latestPackage) {
        return LINGLONG_ERR(latestPackage);
    }

    auto ref = package::Reference::fromPackageInfo(latestPackage->second);
    if (!ref) {
        return LINGLONG_ERR(ref);
    }

    const bool isMainModule = module == "binary" || module == "runtime";
    auto source = candidates->getReferenceRepo(*ref, isMainModule ? "binary" : module);
    if (!source && isMainModule) {
        source = candidates->getReferenceRepo(*ref, "runtime");
    }
    if (!source) {
        return LINGLONG_ERR("requested module not found: " + ref->toString() + "/" + module);
    }

    return package::ReferenceWithRepo{
        .repo = std::move(*source),
        .reference = std::move(ref).value(),
    };
}

utils::error::Result<std::vector<std::pair<package::Reference, package::ReferenceWithRepo>>>
OSTreeRepo::upgradableApps() const noexcept
{
    LINGLONG_TRACE("get upgradable apps");

    auto appPkgs = this->listLocalApps();
    if (!appPkgs) {
        return LINGLONG_ERR(appPkgs);
    }

    std::vector<std::pair<package::Reference, package::ReferenceWithRepo>> upgradeList;
    for (const auto &pkg : *appPkgs) {
        auto localRef = package::Reference::fromPackageInfo(pkg);
        if (!localRef) {
            LogW("failed to parse local reference: {}", localRef.error());
            continue;
        }
        auto fuzzy =
          package::FuzzyReference::create(pkg.channel, pkg.id, std::nullopt, localRef->arch);
        if (!fuzzy) {
            LogW("failed to create fuzzy reference: {}", fuzzy.error());
            continue;
        }

        auto remoteRef = this->resolveRemoteRequirement(*fuzzy);
        if (!remoteRef) {
            LogD("Failed to find remote latest reference: {}", remoteRef.error());
            continue;
        }

        if (remoteRef->reference.version > localRef->version) {
            upgradeList.emplace_back(
              std::make_pair(std::move(localRef).value(), std::move(remoteRef).value()));
        }
    }
    return upgradeList;
}

std::filesystem::path OSTreeRepo::getEntriesDir() const noexcept
{
    return this->repoDir / "entries";
}

std::filesystem::path OSTreeRepo::getDefaultSharedDir() const noexcept
{
    return this->repoDir / "entries/share";
}

std::filesystem::path OSTreeRepo::resolveEntryExportPath(const std::filesystem::path &relativePath,
                                                         bool preferLibSystemdUser) const noexcept
{
    auto relative = relativePath.generic_string();
    if (relative.empty()) {
        return {};
    }

    const auto entriesDir = getEntriesDir();

    if (common::strings::starts_with(relative, "share/applications/")
        && common::strings::ends_with(relative, ".desktop")) {
        return this->resolveDesktopFileExportPath(
          std::filesystem::path(relative).lexically_relative(std::filesystem::path{ "share" }));
    }

    // exportAppEntries() will export systemd user units to entries/lib/systemd/user:
    // 1. Prefer entries/lib/systemd/user when the app ships it directly.
    // 2. Fall back to entries/share/systemd/user only for legacy apps, but still map the
    //    resulting visible path to entries/lib/systemd/user.
    // Returning an empty path here skips the legacy share path when lib/systemd/user exists,
    // so `ll-cli content` does not emit the same exported target twice.
    constexpr std::string_view shareSystemdUser = "share/systemd/user";
    if (relative == shareSystemdUser
        || common::strings::starts_with(relative, "share/systemd/user/")) {
        if (preferLibSystemdUser) {
            return {};
        }

        auto suffix = relative.substr(shareSystemdUser.size());
        return entriesDir / std::filesystem::path("lib/systemd/user" + suffix);
    }

    constexpr std::string_view libSystemdUser = "lib/systemd/user";
    if (relative == libSystemdUser || common::strings::starts_with(relative, "lib/systemd/user/")) {
        return entriesDir / relativePath;
    }

    return entriesDir / relativePath;
}

std::filesystem::path
OSTreeRepo::resolveDesktopFileExportPath(const std::filesystem::path &relativePath) const noexcept
{
    const auto defaultDesktopPath = getDefaultSharedDir() / relativePath;
    const auto overlayDesktopPath = getOverlayShareDir() / relativePath;
    if (overlayDesktopPath != defaultDesktopPath && std::filesystem::exists(overlayDesktopPath)) {
        return overlayDesktopPath;
    }

    if (std::filesystem::exists(defaultDesktopPath)) {
        return defaultDesktopPath;
    }

    return overlayDesktopPath;
}

std::filesystem::path OSTreeRepo::getOverlayShareDir() const noexcept
{
    return this->repoDir / "entries" / LINGLONG_EXPORT_PATH;
}

OSTreeRepo::~OSTreeRepo() = default;

} // namespace linglong::repo
