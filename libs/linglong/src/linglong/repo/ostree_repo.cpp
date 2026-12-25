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
#include "linglong/api/types/v1/RepositoryCacheMergedItem.hpp"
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
#include "linglong/utils/cmd.h"
#include "linglong/utils/env.h"
#include "linglong/utils/error/error.h"
#include "linglong/utils/file.h"
#include "linglong/utils/filelock.h"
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

#include <QCryptographicHash>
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
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace linglong::repo {

namespace {

constexpr std::string_view elfVerifyPath = "share/deepin-elf-verify";

// Sync children before their directory so a published checkout cannot contain
// directory entries whose file data was lost in a power failure.
std::error_code syncCheckout(const std::filesystem::path &path, bool recursive = true)
{
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(path, ec);
    if (ec) {
        return ec;
    }
    if (std::filesystem::is_symlink(status)) {
        return {};
    }
    const bool directory = std::filesystem::is_directory(status);
    if (recursive && directory) {
        for (std::filesystem::directory_iterator entry(path, ec), end; !ec && entry != end;
             entry.increment(ec)) {
            if (auto childError = syncCheckout(entry->path()); childError) {
                return childError;
            }
        }
        if (ec) {
            return ec;
        }
    } else if (!directory && !std::filesystem::is_regular_file(status)) {
        return {};
    }

    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd == -1) {
        return { errno, std::generic_category() };
    }
    if (fsync(fd) == -1) {
        ec = { errno, std::generic_category() };
    }
    if (close(fd) == -1 && !ec) {
        ec = { errno, std::generic_category() };
    }
    return ec;
}

utils::error::Result<utils::filelock::FileLock>
lockLayerDeployment(const std::filesystem::path &repoDir) noexcept
{
    LINGLONG_TRACE("lock layer deployment");
    using utils::filelock::LockType;
    auto lock = utils::filelock::FileLock::create(repoDir / ".layer-deploy.lock", LockType::Write);
    if (!lock) {
        return LINGLONG_ERR(lock);
    }
    if (auto result = lock->lock(LockType::Write); !result) {
        return LINGLONG_ERR(result);
    }
    return std::move(*lock);
}

bool isCompleteLayer(const std::filesystem::path &path,
                     const api::types::v1::PackageInfoV2 &expected)
{
    std::error_code ec;
    package::LayerDir layer(path);
    // Renaming a symlink restores only the link. Its target may be a staging
    // directory that repair removes immediately after validating the layer.
    if (!std::filesystem::is_directory(std::filesystem::symlink_status(path, ec))
        || !std::filesystem::is_directory(layer.filesDirPath(), ec)
        || !std::filesystem::is_regular_file(path / "info.json", ec)) {
        return false;
    }
    auto info = layer.info();
    // Entry export uses the cached kind, so the checkout must agree on whether this is an app.
    return info && info->kind == expected.kind && info->id == expected.id
      && info->version == expected.version && info->channel == expected.channel
      && info->arch == expected.arch && info->packageInfoV2Module == expected.packageInfoV2Module;
}

struct ostreeUserData
{
    guint last_bytes_transferred{ 0 };
    char *ostree_status{ nullptr };
    service::Task *taskContext{ nullptr };

    ~ostreeUserData() { g_clear_pointer(&ostree_status, g_free); }
};

struct OstreeRefEntry
{
    std::string refspec;
    std::string commit;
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

    if (requested == 0) {
        return;
    }

    // report bytes transferred
    data->taskContext->reportDataArrived(bytes_transferred - data->last_bytes_transferred);
    data->last_bytes_transferred = bytes_transferred;

    // report actual fetched and requested data
    data->taskContext->reportDataHandled(fetched, requested);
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

utils::error::Result<QString> commitDirToRepo(std::vector<GFile *> dirs,
                                              OstreeRepo *repo,
                                              const char *refspec) noexcept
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

    ostree_repo_transaction_set_ref(repo, "local", refspec, commit);

    transaction.commit();

    if (ostree_repo_commit_transaction(repo, NULL, NULL, &gErr) == FALSE) {
        return LINGLONG_ERR(fmt::format("ostree_repo_commit_transaction {}", ptr_view(gErr)));
    }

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

utils::error::Result<package::Reference> OSTreeRepo::clearReferenceLocal(
  const package::FuzzyReference &fuzzy, bool semanticMatching) const noexcept
{
    LINGLONG_TRACE("clear fuzzy reference locally");

    // NOTE: ignore channel, two packages with the same version but different channels are not
    // allowed to be installed
    repoCacheQuery query;
    query.id = fuzzy.id;
    if (fuzzy.arch) {
        query.architecture = fuzzy.arch->toString();
    }
    const auto availablePackage = this->cache->queryLayerItem(query);
    if (availablePackage.empty()) {
        return LINGLONG_ERR("package not found:" + fuzzy.toString(),
                            utils::error::ErrorCode::AppNotFoundFromLocal);
    }

    std::optional<linglong::package::Version> version;
    if (fuzzy.version && !fuzzy.version->empty()) {
        auto ret = linglong::package::Version::parse(fuzzy.version.value());
        if (!ret) {
            return LINGLONG_ERR(ret);
        }
        version = *ret;
    }

    utils::error::Result<linglong::api::types::v1::RepositoryCacheLayersItem> foundRef =
      LINGLONG_ERR("compatible layer not found", utils::error::ErrorCode::LayerCompatibilityError);
    for (const auto &ref : availablePackage) {
        // we should ignore deleted layers
        if (ref.deleted && ref.deleted.value()) {
            continue;
        }

        auto pkgVer = linglong::package::Version::parse(ref.info.version);
        if (!pkgVer) {
            LogE("internal error: broken data of repo cache: {}", ref.info.version);
            return LINGLONG_ERR(pkgVer);
        }

        if (version) {
            if (semanticMatching && pkgVer->semanticMatch(version->toString())) {
                foundRef = ref;
                break;
            }
            if (*pkgVer == version.value()) {
                foundRef = ref;
                break;
            }
            continue;
        }

        foundRef = ref;
        break;
    }

    if (!foundRef) {
        return LINGLONG_ERR(foundRef);
    }

    auto ref = package::Reference::fromPackageInfo(foundRef->info);
    if (!ref) {
        return LINGLONG_ERR(ref);
    }

    LogD("clear fuzzy ref {} to {}", fuzzy.toString(), ref->toString());
    return ref;
}

utils::error::Result<api::types::v1::PackageInfoV2> RefMetaData::getPackageInfo() const noexcept
{
    LINGLONG_TRACE(fmt::format("getPackageInfo from rev {}", rev));

    if (packageInfoContent.empty()) {
        return LINGLONG_ERR("package info is not provided");
    }

    return utils::serialize::parsePackageInfo(packageInfoContent);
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

utils::error::Result<std::string>
OSTreeRepo::resolveRefspecCommit(const std::string &refspec) noexcept
{
    LINGLONG_TRACE(fmt::format("resolve ostree ref {}", refspec));

    g_autoptr(GError) gErr = nullptr;
    g_autofree char *commit{ nullptr };
    if (ostree_repo_resolve_rev_ext(this->ostreeRepo.get(),
                                    refspec.c_str(),
                                    FALSE,
                                    OstreeRepoResolveRevExtFlags::OSTREE_REPO_RESOLVE_REV_EXT_NONE,
                                    &commit,
                                    &gErr)
        == FALSE) {
        return LINGLONG_ERR(fmt::format("ostree_repo_resolve_rev {} {}", refspec, ptr_view(gErr)));
    }

    return std::string{ commit };
}

// Deploy the content of an ostree commit into `target`.
//
// The checkout is done in a temporary directory next to the final one and the
// result is moved into place with rename(2), so `target` is only ever visible
// either as the previous deployment or as a complete new one. That is what
// makes installing or upgrading a layer safe against an unexpected power
// failure: checking the commit out in place could leave a half populated
// `layers/<commit>` behind while the repository cache still advertised the
// layer as installed, and every application using it failed to start
// afterwards.
utils::error::Result<void> OSTreeRepo::deployLayer(const std::string &commit,
                                                   const std::filesystem::path &target) noexcept
{
    LINGLONG_TRACE(fmt::format("deploy layer {} to {}", commit, target.string()));

    std::error_code ec;
    if (auto ret = utils::ensureDirectory(target.parent_path()); !ret) {
        return LINGLONG_ERR("failed to ensure the layers directory", ret);
    }

    // The staging directory is unique per deployment, so two modules of the
    // same package or two clients working at the same time never share a path.
    // Its name starts with a dot to keep it out of the way of the deployed
    // layers.
    const auto uniqueSuffix = QUuid::createUuid().toString(QUuid::Id128).toStdString();
    const auto staging = target.parent_path() / fmt::format(".tmp-{}-{}", commit, uniqueSuffix);

    // A deployment is always retried from scratch, so the staging directory
    // must never outlive this function, whichever error path is taken.
    auto cleanupStaging = utils::finally::finally([&staging]() noexcept {
        std::error_code ignored;
        std::filesystem::remove_all(staging, ignored);
    });

    utils::fd::UniqueFd parent(open(staging.parent_path().c_str(), O_DIRECTORY | O_CLOEXEC));
    if (!parent) {
        return LINGLONG_ERR("failed to open the layers directory", errno);
    }
    const auto stagingName = staging.filename().string();

    g_autoptr(GError) gErr = nullptr;
    if (ostree_repo_checkout_at(this->ostreeRepo.get(),
                                nullptr,
                                parent.get(),
                                stagingName.c_str(),
                                commit.c_str(),
                                nullptr,
                                &gErr)
        == FALSE) {
        return LINGLONG_ERR(
          fmt::format("ostree_repo_checkout_at {} {}", staging.string(), ptr_view(gErr)));
    }

    // The rename only publishes a name; it does not make checkout data durable.
    if (auto syncError = syncCheckout(staging); syncError) {
        return LINGLONG_ERR(fmt::format("failed to sync checkout {}", staging), syncError);
    }
    if (auto syncError = syncCheckout(target.parent_path().parent_path(), false); syncError) {
        return LINGLONG_ERR("failed to sync the repository directory", syncError);
    }

    // rename(2) refuses to replace a non-empty directory, so an already
    // deployed copy is moved aside first. Only the two rename calls below run
    // while the layer directory does not exist; should the machine lose power
    // inside that window, repairLayers() can restore a complete backup or
    // redeploy the commit on the next start.
    const auto replaced = std::filesystem::exists(target, ec);
    if (ec) {
        return LINGLONG_ERR(fmt::format("failed to check the layer directory {}", target), ec);
    }

    const auto backup = target.parent_path() / fmt::format(".old-{}-{}", commit, uniqueSuffix);
    if (replaced) {
        std::filesystem::rename(target, backup, ec);
        if (ec) {
            return LINGLONG_ERR(fmt::format("failed to move {} aside", target), ec);
        }
    }

    std::filesystem::rename(staging, target, ec);
    if (ec) {
        if (replaced) {
            std::error_code restoreEc;
            std::filesystem::rename(backup, target, restoreEc);
            if (restoreEc) {
                LogE("failed to restore {} after a failed deployment: {}",
                     target.string(),
                     restoreEc.message());
            }
        }
        return LINGLONG_ERR(fmt::format("failed to deploy {}", target), ec);
    }

    // Cache updates must only follow a durable directory entry. This also
    // persists the move aside when replacing an existing deployment.
    if (auto syncError = syncCheckout(target.parent_path(), false); syncError) {
        return LINGLONG_ERR(fmt::format("failed to sync layers directory {}", target.parent_path()),
                            syncError);
    }

    if (replaced) {
        std::filesystem::remove_all(backup, ec);
        if (ec) {
            // Only garbage is left, and repairLayers() removes it on the next
            // start, so this must not fail an otherwise complete deployment.
            LogW("failed to remove the replaced layer {}: {}", backup.string(), ec.message());
        }
    }

    return LINGLONG_OK;
}

// Repair the layers deployed by an install or upgrade that was interrupted, for
// example by an unexpected power failure.
//
// Two kinds of leftovers are handled:
//   * the staging and backup directories of the atomic deployment. A backup
//     must itself be a directory to restore a missing target, since cleanup
//     can invalidate links to other leftovers;
//   * a layer recorded in the repository cache whose directory is missing or
//     does not contain a usable info.json. Its commit is still stored in the
//     ostree repository, so the layer is deployed again instead of leaving the
//     application unusable.
//
// Re-export recovered layers when the entries tree exists. A fresh checkout
// lacks rewritten desktop files, and restoring a backup cannot recover
// wrappers stored outside the layer.
utils::error::Result<void> OSTreeRepo::repairLayers() noexcept
{
    LINGLONG_TRACE("repair the deployed layers");

    std::error_code ec;
    const auto layersDir = this->repoDir / "layers";
    const auto items = this->cache->queryExistingLayerItem();
    const bool layersDirExists = std::filesystem::exists(layersDir, ec);
    if (ec) {
        return LINGLONG_ERR(fmt::format("failed to check {}", layersDir), ec);
    }
    if (!layersDirExists && items.empty()) {
        return LINGLONG_OK;
    }
    if (auto result = utils::ensureDirectory(layersDir); !result) {
        return LINGLONG_ERR(result);
    }

    // Collect first and remove afterwards: removing a directory while its
    // parent is being iterated is not portable.
    std::vector<std::filesystem::path> leftovers;
    for (std::filesystem::directory_iterator entry(layersDir, ec), end; !ec && entry != end;
         entry.increment(ec)) {
        const auto name = entry->path().filename().string();
        if (name.rfind(".tmp-", 0) == 0 || name.rfind(".old-", 0) == 0) {
            leftovers.emplace_back(entry->path());
        }
    }
    if (ec) {
        return LINGLONG_ERR(fmt::format("failed to scan {}", layersDir.string()), ec);
    }

    for (const auto &item : items) {
        const auto layerDir = this->layerPath(item.commit);
        bool restored = false;
        if (!std::filesystem::exists(layerDir, ec) && !ec) {
            const auto backupPrefix = fmt::format(".old-{}-", item.commit);
            for (const auto &leftover : leftovers) {
                if (leftover.filename().string().rfind(backupPrefix, 0) != 0
                    || !isCompleteLayer(leftover, item.info)) {
                    continue;
                }
                // A crash between the two renames leaves the previous complete
                // deployment here; keep it usable even if the ref was pruned.
                std::filesystem::rename(leftover, layerDir, ec);
                if (ec) {
                    return LINGLONG_ERR(fmt::format("failed to restore {}", layerDir), ec);
                }
                if (auto syncError = syncCheckout(layersDir, false); syncError) {
                    return LINGLONG_ERR("failed to sync the restored layer", syncError);
                }
                restored = true;
                break;
            }
        }
        if (ec) {
            return LINGLONG_ERR(fmt::format("failed to check {}", layerDir), ec);
        }
        if (!restored) {
            if (isCompleteLayer(layerDir, item.info)) {
                continue;
            }

            LogW("the deployed layer {} of {} is incomplete, deploying it again from {}",
                 item.commit,
                 item.info.id,
                 item.repo);

            auto deployed = this->deployLayer(item.commit, layerDir);
            if (!deployed) {
                LogE("failed to deploy the layer {} again: {}",
                     item.commit,
                     deployed.error().message());
                continue;
            }
        }

        const auto entriesDir = this->getEntriesDir();
        if (std::filesystem::exists(entriesDir, ec)) {
            auto exported = this->exportLayerEntries(entriesDir, item);
            if (!exported) {
                LogW("failed to export the entries of the layer {}: {}",
                     item.commit,
                     exported.error().message());
            }
        }
        ec.clear();
    }

    for (const auto &leftover : leftovers) {
        std::error_code removeEc;
        std::filesystem::remove_all(leftover, removeEc);
        if (removeEc) {
            LogW("failed to remove the leftover of an interrupted deployment {}: {}",
                 leftover.string(),
                 removeEc.message());
        }
    }

    return LINGLONG_OK;
}

utils::error::Result<void> OSTreeRepo::handleRepositoryUpdate(
  QDir layerDir, const api::types::v1::RepositoryCacheLayersItem &layer) noexcept
{
    std::string refspec = ostreeRefSpecFromLayerItem(layer);
    LINGLONG_TRACE(fmt::format("checkout {} from ostree repository to layers dir", refspec));

    auto lock = lockLayerDeployment(this->repoDir);
    if (!lock) {
        return LINGLONG_ERR(lock);
    }
    auto commit = this->resolveRefspecCommit(refspec);
    if (!commit) {
        return LINGLONG_ERR(commit);
    }

    // The layer directory is created by the callers through ensureEmptyLayerDir()
    // and is replaced atomically by deployLayer().
    auto target = std::filesystem::path(layerDir.absolutePath().toStdString());
    auto deployed = this->deployLayer(*commit, target);
    if (!deployed) {
        return LINGLONG_ERR(deployed);
    }

    auto ret = this->cache->addLayerItem(layer);
    if (!ret) {
        return LINGLONG_ERR(ret);
    }
    return LINGLONG_OK;
}

utils::error::Result<QDir> OSTreeRepo::ensureEmptyLayerDir(const std::string &commit) const noexcept
{
    LINGLONG_TRACE(fmt::format("ensure empty layer dir exist {}", commit));

    auto dir = this->repoDir / "layers" / commit;

    std::error_code ec;
    std::optional<std::filesystem::path> target;
    if (std::filesystem::is_symlink(dir, ec)) {
        target = std::filesystem::read_symlink(dir, ec);
        if (ec) {
            return LINGLONG_ERR(fmt::format("failed to resolve symlink {}", dir), ec);
        }

        if (!std::filesystem::remove(dir, ec)) {
            return LINGLONG_ERR(fmt::format("failed to remove symlink {}", dir), ec);
        }
    }
    if (ec && ec != std::errc::no_such_file_or_directory) {
        return LINGLONG_ERR(fmt::format("check {} is symlink failed", dir), ec);
    }

    if (target && std::filesystem::exists(*target, ec)) {
        if (std::filesystem::remove_all(*target, ec) == static_cast<std::uintmax_t>(-1)) {
            return LINGLONG_ERR(fmt::format("failed to remove layer dir {}", *target), ec);
        }
    }

    if (!std::filesystem::create_directories(dir, ec)) {
        if (ec) {
            return LINGLONG_ERR(fmt::format("failed to create layer dir {}", dir), ec);
        }
    }

    return QDir{ dir.c_str() };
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

OSTreeRepo::OSTreeRepo(std::filesystem::path path, api::types::v1::RepoConfigV2 cfg) noexcept
    : cfg(std::move(cfg))
    , repoDir(std::move(path))
{
}

utils::error::Result<void> OSTreeRepo::init(bool create) noexcept
{
    LINGLONG_TRACE("init from existing repo");

    g_autoptr(GError) gErr = nullptr;
    g_autoptr(GFile) repoPath = nullptr;
    g_autoptr(OstreeRepo) ostreeRepo = nullptr;

    repoPath = g_file_new_for_path(ostreeRepoDir().c_str());
    ostreeRepo = ostree_repo_new(repoPath);

    if (ostree_repo_open(ostreeRepo, nullptr, &gErr) == TRUE) {
        this->ostreeRepo.reset(static_cast<OstreeRepo *>(g_steal_pointer(&ostreeRepo)));
    } else {
        if (!create) {
            return LINGLONG_ERR(fmt::format("open ostree repo failed: {}", ptr_view(gErr)));
        }

        auto result = createOstreeRepo(ostreeRepoDir(), this->cfg);
        if (!result) {
            return LINGLONG_ERR(fmt::format("create ostree repo failed: {}", result.error()));
        }
        this->ostreeRepo.reset(*result);
    }

    reconcileHttp2Config(this->ostreeRepo.get());

    std::optional<utils::filelock::FileLock> deploymentLock;
    if (create) {
        auto lock = lockLayerDeployment(this->repoDir);
        if (!lock) {
            return LINGLONG_ERR(lock);
        }
        deploymentLock.emplace(std::move(*lock));
    }
    auto ret = initCache(create);
    if (!ret) {
        return LINGLONG_ERR(ret);
    }

    if (create) {
        // The deployment repair writes to the repository, so it is only done
        // when the repository is opened for writing; the read-only clients must
        // not touch the deployed layers.
        auto repaired = this->repairLayers();
        if (!repaired) {
            // A failed repair must not prevent the daemon from starting, the
            // affected layer is only reported.
            LogW("failed to repair the deployed layers: {}", repaired.error().message());
        }
    }

    return LINGLONG_OK;
}

utils::error::Result<void> OSTreeRepo::initCache(bool create) noexcept
{
    LINGLONG_TRACE("init repo cache");

    this->cache = std::make_unique<RepoCache>(cacheFilePath());
    auto res = this->cache->load();
    if (!res) {
        if (!create) {
            return LINGLONG_ERR(res);
        }

        return this->cache->rebuild(this->cfg, *(this->ostreeRepo));
    }

    return LINGLONG_OK;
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
        return LINGLONG_ERR("repo path doesn't exist");
    }

    auto cfg = linglong::repo::loadConfig(repoRoot / "config.yaml");
    if (!cfg) {
        return LINGLONG_ERR("failed to load config", cfg);
    }

    auto repo = std::unique_ptr<OSTreeRepo>(new OSTreeRepo(std::move(repoRoot), std::move(*cfg)));
    auto err = repo->init(false);
    if (!err) {
        return LINGLONG_ERR(err);
    }

    return repo;
}

utils::error::Result<std::unique_ptr<OSTreeRepo>>
OSTreeRepo::create(std::filesystem::path repoRoot, api::types::v1::RepoConfigV2 cfg) noexcept
{
    LINGLONG_TRACE(fmt::format("create repo at {}", repoRoot));

    utils::EnvironmentVariableGuard gioGuard{ "GIO_USE_VFS", "local" };
    utils::EnvironmentVariableGuard gvfsGuard{ "GVFS_REMOTE_VOLUME_MONITOR_IGNORE", "1" };

    std::error_code ec;
    if (!std::filesystem::exists(repoRoot, ec)) {
        return LINGLONG_ERR("repo path doesn't exist");
    }

    auto configPath = repoRoot / "config.yaml";
    auto configExists = false;
    if (std::filesystem::exists(configPath, ec)) {
        configExists = true;
        auto res = linglong::repo::loadConfig(configPath);
        if (res) {
            cfg = std::move(res).value();
        } else {
            return LINGLONG_ERR("failed to load config", res);
        }
    } else {
        auto validated = validateConfig(cfg);
        if (!validated) {
            return LINGLONG_ERR("invalid repo config", validated);
        }
    }

    auto repo = std::unique_ptr<OSTreeRepo>(new OSTreeRepo(std::move(repoRoot), std::move(cfg)));
    auto err = repo->init(true);
    if (!err) {
        return LINGLONG_ERR(err);
    }

    if (!configExists) {
        auto result = saveConfig(repo->cfg, repo->configFilePath());
        if (!result) {
            return LINGLONG_ERR(fmt::format("save config failed: {}", result.error()));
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
    LogD("set config: {}", nlohmann::json(cfg).dump());

    utils::Transaction transaction;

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
    LogI("update repo cache config");
    if (auto ret = this->cache->updateConfig(cfg); !ret) {
        return LINGLONG_ERR(ret);
    }

    this->cfg = cfg;

    transaction.commit();

    return LINGLONG_OK;
}

utils::error::Result<api::types::v1::RepositoryCacheLayersItem> OSTreeRepo::importLayerDir(
  const package::LayerDir &dir, std::vector<std::filesystem::path> overlays) noexcept
{
    LINGLONG_TRACE("import layer dir");

    if (!dir.valid()) {
        return LINGLONG_ERR(fmt::format("invalid layer directory {}", dir.path()));
    }

    auto info = dir.info();
    if (!info) {
        return LINGLONG_ERR(info);
    }

    auto reference = package::Reference::fromPackageInfo(*info);
    if (!reference) {
        return LINGLONG_ERR(reference);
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
    auto refspec = ostreeSpecFromReferenceV2(*reference, std::nullopt, info->packageInfoV2Module);
    auto commitID = commitDirToRepo(dirs, this->ostreeRepo.get(), refspec.c_str());
    if (!commitID) {
        return LINGLONG_ERR(commitID);
    }

    api::types::v1::RepositoryCacheLayersItem item;

    item.commit = (*commitID).toStdString();
    item.info = *info;
    item.repo = "local";

    auto layerDir = this->ensureEmptyLayerDir(item.commit);
    if (!layerDir) {
        return LINGLONG_ERR(layerDir);
    }

    auto result = this->handleRepositoryUpdate(*layerDir, item);
    if (!result) {
        return LINGLONG_ERR(result);
    }

    return item;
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

utils::error::Result<void> OSTreeRepo::remove(const package::Reference &ref,
                                              const std::string &module) noexcept
{
    LINGLONG_TRACE(fmt::format("remove {}", ref.toString()));

    if (module.empty()) {
        return LINGLONG_ERR("module is empty");
    }

    auto layer = this->getLayerItem(ref, module);
    if (!layer) {
        return LINGLONG_ERR(layer);
    }

    return remove(*layer);
}

utils::error::Result<void>
OSTreeRepo::remove(const api::types::v1::RepositoryCacheLayersItem &item) noexcept
{
    LINGLONG_TRACE(fmt::format("remove commit {}", item.commit));

    // unset ostree ref
    auto res = this->removeOstreeRef(item);
    if (!res) {
        return LINGLONG_ERR(res);
    }

    // delete from db
    res = this->cache->deleteLayerItem(item);
    if (!res) {
        return LINGLONG_ERR(res);
    }

    auto unexported = this->unexportLayerSignData(this->getEntriesDir(), item);
    if (!unexported) {
        LogW("failed to unexport layer before removing {}: {}", item.commit, unexported.error());
    }

    // remove deployed layer
    auto removed = undeployedLayer(item);
    if (!removed) {
        // continue anyway since we've already unset the ostree ref and deleted from db
        LogW("failed to remove layer dir: {}", removed.error());
    }

    return LINGLONG_OK;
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
utils::error::Result<void>
OSTreeRepo::clean(const std::vector<api::types::v1::RepositoryCacheLayersItem> &reserved) noexcept
{
    LINGLONG_TRACE(fmt::format("clean refs: {}", reserved.size()));

    std::unordered_set<std::string> keepCommits;
    keepCommits.reserve(reserved.size());
    for (const auto &item : reserved) {
        keepCommits.insert(item.commit);
    }

    g_autoptr(GHashTable) refsTable = nullptr;
    g_autoptr(GError) gErr = nullptr;
    std::vector<OstreeRefEntry> existingRefs;
    if (ostree_repo_list_refs(this->ostreeRepo.get(), nullptr, &refsTable, nullptr, &gErr)
        == FALSE) {
        return LINGLONG_ERR(fmt::format("ostree_repo_list_refs {}", ptr_view(gErr)));
    }

    g_hash_table_foreach(
      refsTable,
      [](gpointer key, gpointer value, gpointer data) {
          auto *entries = static_cast<std::vector<OstreeRefEntry> *>(data);
          entries->push_back(
            OstreeRefEntry{ static_cast<const char *>(key), static_cast<const char *>(value) });
      },
      &existingRefs);

    for (const auto &entry : existingRefs) {
        if (keepCommits.find(entry.commit) != keepCommits.end()) {
            continue;
        }

        auto removedLayer = this->undeployedLayer(entry.commit);
        if (!removedLayer) {
            LogW("failed to remove layer dir for {}: {}", entry.commit, removedLayer.error());
        }

        g_autoptr(GError) parseErr = nullptr;
        g_autofree char *remote = nullptr;
        g_autofree char *ref = nullptr;
        if (ostree_parse_refspec(entry.refspec.c_str(), &remote, &ref, &parseErr) == FALSE) {
            return LINGLONG_ERR(fmt::format("ostree_parse_refspec {}", ptr_view(parseErr)));
        }

        auto removedRef = this->removeOstreeRef(remote ? remote : "", ref ? ref : "", entry.commit);
        if (!removedRef) {
            return LINGLONG_ERR(removedRef);
        }
    }

    return this->prune();
}

utils::error::Result<void> OSTreeRepo::prune()
{
    LINGLONG_TRACE("prune ostree repo");
    // TODO(wurongjie) Perform pruning at the right time
    [[maybe_unused]] gint out_objects_total = 0;
    [[maybe_unused]] gint out_objects_pruned = 0;
    [[maybe_unused]] guint64 out_pruned_object_size_total = 0;
    g_autoptr(GError) gErr = nullptr;
    if (ostree_repo_prune(this->ostreeRepo.get(),
                          OSTREE_REPO_PRUNE_FLAGS_REFS_ONLY,
                          0,
                          &out_objects_total,
                          &out_objects_pruned,
                          &out_pruned_object_size_total,
                          nullptr,
                          &gErr)
        == FALSE) {
        return LINGLONG_ERR(fmt::format("ostree_repo_prune {}", ptr_view(gErr)));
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
    auto refCandidates = buildPullRefCandidates(refRepo.reference, module);
    auto refString = refCandidates.front();
    LINGLONG_TRACE(fmt::format("fetch info.json from {}:{}", repoName, refString));

    for (size_t idx = 0; idx < refCandidates.size(); ++idx) {
        refString = refCandidates[idx];

        GVariantBuilder builder = this->initOStreePullOptions(refString);
        if (fetchPackageInfo) {
            std::vector<const char *> subdirs{ "/info.json", nullptr };
            g_variant_builder_add(&builder,
                                  "{s@v}",
                                  "subdirs",
                                  g_variant_new_variant(g_variant_new_strv(subdirs.data(), -1)));
        } else {
            g_variant_builder_add(
              &builder,
              "{s@v}",
              "flags",
              g_variant_new_variant(g_variant_new_int32(OSTREE_REPO_PULL_FLAGS_COMMIT_ONLY)));
        }

        g_autoptr(GVariant) pull_options = g_variant_ref_sink(g_variant_builder_end(&builder));
        auto status = ostree_repo_pull_with_options(this->ostreeRepo.get(),
                                                    repoName.c_str(),
                                                    pull_options,
                                                    nullptr,
                                                    nullptr,
                                                    &gErr);
        if (status != FALSE) {
            break;
        }

        if (idx + 1 == refCandidates.size() || !shouldFallbackToRuntimeBranch(module, gErr)) {
            return LINGLONG_ERR(fmt::format("ostree_repo_pull_with_options {}", ptr_view(gErr)));
        }

        LogW("ostree_repo_pull_with_options failed with [{}]: {}", gErr->code, gErr->message);
        LogW("fallback to module runtime, fetch {}", refCandidates[idx + 1]);
        g_clear_error(&gErr);
    }
    g_clear_error(&gErr);

    auto removeRef = utils::finally::finally([this, &repoName, &refString] {
        g_autoptr(GError) gErr = nullptr;
        if (ostree_repo_set_ref_immediate(this->ostreeRepo.get(),
                                          repoName.c_str(),
                                          refString.c_str(),
                                          nullptr,
                                          nullptr,
                                          &gErr)
            == FALSE) {
            LogE("ostree_repo_set_ref_immediate {}", ptr_view(gErr));
        }
    });

    g_autofree char *resolved_rev = NULL;
    if (!ostree_repo_resolve_rev(this->ostreeRepo.get(),
                                 refString.c_str(),
                                 FALSE,
                                 &resolved_rev,
                                 &gErr)) {
        return LINGLONG_ERR(fmt::format("ostree_repo_resolve_rev {}", ptr_view(gErr)));
    }
    g_clear_error(&gErr);

    if (!fetchPackageInfo) {
        return RefMetaData(resolved_rev);
    }

    g_autofree char *commit = nullptr;
    g_autoptr(GFile) layerRootDir = nullptr;
    if (ostree_repo_read_commit(this->ostreeRepo.get(),
                                refString.c_str(),
                                &layerRootDir,
                                &commit,
                                nullptr,
                                &gErr)
        == 0) {
        return LINGLONG_ERR(fmt::format("ostree_repo_read_commit {}", ptr_view(gErr)));
    }
    g_clear_error(&gErr);

    g_autoptr(GFile) infoFile = g_file_resolve_relative_path(layerRootDir, "info.json");
    g_autofree gchar *content = nullptr;
    gsize length = 0;
    if (!g_file_load_contents(infoFile, nullptr, &content, &length, nullptr, &gErr)) {
        return LINGLONG_ERR(fmt::format("g_file_load_contents: {}", ptr_view(gErr)));
    }
    g_clear_error(&gErr);

    return RefMetaData(resolved_rev, std::string_view(content, length));
}

utils::error::Result<api::types::v1::PackageInfoV2> OSTreeRepo::fetchRemotePackageInfo(
  const package::ReferenceWithRepo &refRepo, const std::string &module) noexcept
{
    LINGLONG_TRACE(fmt::format("fetch remote package info for {}", refRepo.reference.toString()));

    auto temporaryDirectory = utils::TemporaryDirectory::create("linglong-remote-info-");
    if (!temporaryDirectory) {
        return LINGLONG_ERR("failed to create temporary directory", temporaryDirectory);
    }

    auto temporaryRepo = OSTreeRepo::create(temporaryDirectory->path(), this->cfg);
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

utils::error::Result<void> OSTreeRepo::pull(service::Task &taskContext,
                                            const package::ReferenceWithRepo &refRepo,
                                            const std::string &module) noexcept
{
    auto repoName = refRepo.repo.alias.value_or(refRepo.repo.name);
    auto refCandidates = buildPullRefCandidates(refRepo.reference, module);
    auto refString = refCandidates.front();
    LINGLONG_TRACE(fmt::format("pull {} from {}", refString, repoName));

    auto *cancellable = taskContext.cancellable();

    ostreeUserData data;
    data.taskContext = &taskContext;

    g_autoptr(OstreeAsyncProgress) progress =
      ostree_async_progress_new_and_connect(progress_changed, (void *)&data);
    Q_ASSERT(progress != nullptr);

    g_autoptr(GError) gErr = nullptr;

    for (size_t idx = 0; idx < refCandidates.size(); ++idx) {
        refString = refCandidates[idx];

        auto builder = this->initOStreePullOptions(refString);
        g_autoptr(GVariant) pull_options = g_variant_ref_sink(g_variant_builder_end(&builder));
        // 这里不能使用g_main_context_push_thread_default，因为会阻塞Qt的事件循环

        auto status = ostree_repo_pull_with_options(this->ostreeRepo.get(),
                                                    repoName.c_str(),
                                                    pull_options,
                                                    progress,
                                                    cancellable,
                                                    &gErr);
        ostree_async_progress_finish(progress);
        if (status != FALSE) {
            break;
        }

        if (idx + 1 == refCandidates.size() || !shouldFallbackToRuntimeBranch(module, gErr)) {
            return LINGLONG_ERR(fmt::format("ostree_repo_pull_with_options {}", ptr_view(gErr)));
        }

        LogW("ostree_repo_pull_with_options failed with [{}]: {}", gErr->code, gErr->message);
        LogW("fallback to module runtime, pull {}", refCandidates[idx + 1]);
        g_clear_error(&gErr);

        g_clear_object(&progress);
        progress = ostree_async_progress_new_and_connect(progress_changed, (void *)&data);
        Q_ASSERT(progress != nullptr);
    }

    g_autofree char *commit = nullptr;
    g_autoptr(GFile) layerRootDir = nullptr;
    api::types::v1::RepositoryCacheLayersItem item;

    g_clear_error(&gErr);
    if (ostree_repo_read_commit(this->ostreeRepo.get(),
                                refString.c_str(),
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

    item.commit = commit;
    item.info = *info;
    item.repo = repoName;

    auto layerDir = this->ensureEmptyLayerDir(item.commit);
    if (!layerDir) {
        return LINGLONG_ERR(layerDir);
    }

    auto result = this->handleRepositoryUpdate(*layerDir, item);
    if (!result) {
        return LINGLONG_ERR(result);
    }

    return LINGLONG_OK;
}

utils::error::Result<std::vector<api::types::v1::PackageInfoV2>>
OSTreeRepo::listLocal() const noexcept
{
    std::vector<api::types::v1::PackageInfoV2> pkgInfos;
    auto items = this->cache->queryExistingLayerItem();
    for (const auto &item : items) {
        if (item.deleted && item.deleted.value()) {
            continue;
        }

        pkgInfos.emplace_back(item.info);
    }

    return pkgInfos;
}

utils::error::Result<std::vector<api::types::v1::RepositoryCacheLayersItem>>
OSTreeRepo::listLayerItem() const noexcept
{
    return this->cache->queryExistingLayerItem();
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
    LINGLONG_TRACE("list local latest package");

    auto allPkgs = this->listLocal();
    if (!allPkgs) {
        return LINGLONG_ERR(allPkgs);
    }

    std::vector<api::types::v1::PackageInfoV2> appPkgs;
    for (const auto &pkg : *allPkgs) {
        if (pkg.kind == "app") {
            appPkgs.push_back(pkg);
        }
    }

    // apps sharing the same ID and channel are considered the same app
    std::sort(appPkgs.begin(), appPkgs.end(), [](const auto &lhs, const auto &rhs) {
        if (lhs.id != rhs.id) {
            return lhs.id < rhs.id;
        }
        if (lhs.channel != rhs.channel) {
            return lhs.channel < rhs.channel;
        }

        auto lhsVer = package::Version::parse(lhs.version);
        auto rhsVer = package::Version::parse(rhs.version);
        if (!lhsVer) {
            return false;
        } else if (!rhsVer) {
            return true;
        }
        return *lhsVer > *rhsVer;
    });
    // return only latest version of each app
    appPkgs.erase(std::unique(appPkgs.begin(),
                              appPkgs.end(),
                              [](const auto &lhs, const auto &rhs) {
                                  return lhs.id == rhs.id && lhs.channel == rhs.channel;
                              }),
                  appPkgs.end());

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

    // use current CPU architecture if no architecture is specified
    auto arch = fuzzyRef.arch.value_or(package::Architecture::currentCPUArchitecture()).toString();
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
        if (item->arch != nullptr) {
            pkgJson["arch"] = nlohmann::json::array({ item->arch });
        }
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
    LINGLONG_TRACE("match remote packages by priority");

    repo::RemotePackages remotePackages;

    if (repo) {
        auto list = this->searchRemote(fuzzyRef, *repo, true);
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
                auto list = this->searchRemote(fuzzyRef, repo, true);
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

utils::error::Result<void>
OSTreeRepo::unexportAppEntries(const std::filesystem::path &rootEntriesDir,
                               const std::vector<std::filesystem::path> &layerDirs) noexcept
{
    LINGLONG_TRACE("unexport app entries");

    if (layerDirs.empty()) {
        return LINGLONG_OK;
    }

    std::vector<QString> layerDirPrefixes;
    layerDirPrefixes.reserve(layerDirs.size());
    for (const auto &path : layerDirs) {
        layerDirPrefixes.emplace_back(QString::fromStdString(path.string()));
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
            LogE("Failed to remove {}", it.filePath().toStdString());
        }
    }

    // Clean up binary wrapper scripts in entries/bin at the appID level: the wrapper is
    // removed only when no other undeleted layer with the same app id remains outside this
    // unexport batch. This keeps the wrapper alive across upgrades and module-level
    // uninstalls and removes it when the last layer of the app is uninstalled.
    std::vector<std::string> handledAppIDs;
    for (const auto &layerPath : layerDirs) {
        package::LayerDir layerDir(layerPath);
        auto infoResult = layerDir.info();
        if (!infoResult) {
            LogW("Failed to read info from {}: {}",
                 layerPath.string(),
                 infoResult.error().message());
            continue;
        }

        auto appID = infoResult->id;
        if (std::find(handledAppIDs.cbegin(), handledAppIDs.cend(), appID)
            != handledAppIDs.cend()) {
            continue;
        }
        handledAppIDs.emplace_back(appID);

        // Is there still an undeleted layer with the same app id that is not part of this
        // unexport batch?
        auto remaining =
          this->cache->queryLayerItem(repoCacheQuery{ .id = appID, .deleted = false });
        auto hasOtherLayer =
          std::any_of(remaining.cbegin(), remaining.cend(), [&](const auto &item) {
              auto itemPath = this->layerPath(item.commit).lexically_normal();
              return std::none_of(layerDirs.cbegin(), layerDirs.cend(), [&](const auto &p) {
                  return p.lexically_normal() == itemPath;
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

    this->updateSharedInfo();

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

void OSTreeRepo::unexportAppReference(const package::Reference &ref,
                                      const std::optional<std::string> &module) noexcept
{
    auto items = this->cache->queryLayerItem(repoCacheQuery{
      .id = ref.id,
      .channel = ref.channel,
      .version = ref.version.toString(),
      .module = module,
      .architecture = ref.arch.toString(),
    });
    if (items.empty()) {
        LogE("Failed to unexport app reference {}: no layer found", ref.toString());
        return;
    }

    std::vector<std::filesystem::path> layerDirs;
    for (const auto &item : items) {
        if (item.info.kind != "app") {
            continue;
        }

        auto layerDir = this->getLayerDir(item);
        if (!layerDir) {
            LogE("Failed to unexport app module {}: {}",
                 item.info.packageInfoV2Module,
                 layerDir.error().message());
            continue;
        }
        layerDirs.emplace_back(layerDir->path());
    }

    if (layerDirs.empty()) {
        LogW("No app module entries unexported for {}", ref.toString());
        return;
    }

    auto ret = this->unexportAppEntries(this->getEntriesDir(), layerDirs);
    if (!ret) {
        LogE("Failed to unexport app reference {}: {}", ref.toString(), ret.error().message());
    }
}

void OSTreeRepo::exportAppReference(const package::Reference &ref,
                                    const std::optional<std::string> &module) noexcept
{
    QDir entriesDir(this->getEntriesDir().c_str());
    if (!entriesDir.exists()) {
        entriesDir.mkpath(".");
    }

    auto items = this->cache->queryLayerItem(repoCacheQuery{
      .id = ref.id,
      .channel = ref.channel,
      .version = ref.version.toString(),
      .module = module,
      .deleted = false,
      .architecture = ref.arch.toString(),
    });
    if (items.empty()) {
        LogE("Failed to export app reference {}: no layer found", ref.toString());
        return;
    }

    bool exported = false;
    for (const auto &item : items) {
        if (item.info.kind != "app") {
            continue;
        }

        auto ret = exportAppEntries(entriesDir.absolutePath().toStdString(), item);
        if (!ret) {
            LogE("Failed to export app module {}: {}",
                 item.info.packageInfoV2Module,
                 ret.error().message());
            continue;
        }
        exported = true;
    }

    if (!exported) {
        LogW("No app module entries exported for {}", ref.toString());
        return;
    }
    this->updateSharedInfo();
}

void OSTreeRepo::exportLayerSignData(const package::Reference &ref,
                                     const std::string &module) noexcept
{
    auto items = this->cache->queryLayerItem(repoCacheQuery{
      .id = ref.id,
      .channel = ref.channel,
      .version = ref.version.toString(),
      .module = module,
      .deleted = false,
      .architecture = ref.arch.toString(),
    });
    for (const auto &item : items) {
        this->exportLayerSignData(item);
        return;
    }

    LogE("Failed to export sign data for {}/{}: no layer found", ref.toString(), module);
}

void OSTreeRepo::exportLayerSignData(const api::types::v1::RepositoryCacheLayersItem &item) noexcept
{
    auto ret = this->exportLayerSignData(this->getEntriesDir(), item);
    if (!ret) {
        LogE("Failed to export sign data for {}/{}: {}",
             item.info.id,
             item.info.packageInfoV2Module,
             ret.error().message());
    }
}

void OSTreeRepo::unexportLayerSignData(
  const api::types::v1::RepositoryCacheLayersItem &item) noexcept
{
    auto ret = this->unexportLayerSignData(this->getEntriesDir(), item);
    if (!ret) {
        LogE("Failed to unexport sign data for {}/{}: {}",
             item.info.id,
             item.info.packageInfoV2Module,
             ret.error().message());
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
                    std::filesystem::rename(source_path, originPath, ec);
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
                        LogW("rewrite file failed: {}", ret.error());
                        continue;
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
                LogE("failed to link {} to {}", linkpath.string(), target.string());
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
OSTreeRepo::exportLayerEntries(const std::filesystem::path &rootEntriesDir,
                               const api::types::v1::RepositoryCacheLayersItem &item) noexcept
{
    LINGLONG_TRACE(fmt::format("export {}", item.info.id));

    auto signDataExported = this->exportLayerSignData(rootEntriesDir, item);
    if (!signDataExported) {
        return signDataExported;
    }

    // Only applications expose the regular desktop integration entries.
    if (item.info.kind != "app") {
        return LINGLONG_OK;
    }

    return this->exportAppEntries(rootEntriesDir, item);
}

utils::error::Result<void>
OSTreeRepo::exportAppEntries(const std::filesystem::path &rootEntriesDir,
                             const api::types::v1::RepositoryCacheLayersItem &item) noexcept
{
    LINGLONG_TRACE(fmt::format("export app entries for {}", item.info.id));

    // Binary wrapper scripts are exported regardless of the white-listed app entries:
    // the appid-named wrapper is generated even when the layer has no entries directory
    // or the host lacks the export-dirs.json whitelist, so the script is always created.
    auto binRet = this->exportAppBinaries(rootEntriesDir, item);
    if (!binRet) {
        return binRet;
    }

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

    // The appid-named wrapper is owned by the binary module; other modules (e.g.
    // develop) must not overwrite it.
    if (item.info.packageInfoV2Module != "binary") {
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

    // Helper: create a wrapper script and a symlink in entries/bin/ pointing to it
    auto exportOne = [&](const std::string &name, const std::vector<std::string> &command) -> void {
        auto realScript = appBinDir / name;
        auto ret = createBinaryWrapperScript(realScript, item.info.id, command);
        if (!ret) {
            LogW("Failed to create binary script {} for {}: {}",
                 name,
                 item.info.id,
                 ret.error().message());
            return;
        }
        // Create relative symlink: entries/bin/<name> → apps/APPID/bin/<name>
        auto linkPath = binDir / name;
        auto target = std::filesystem::path("apps") / item.info.id / "bin" / name;
        std::error_code ec;
        if (std::filesystem::exists(linkPath, ec) || std::filesystem::is_symlink(linkPath, ec)) {
            // Already exists (e.g. upgrade); remove old link before creating new one
            std::filesystem::remove(linkPath, ec);
        }
        std::filesystem::create_symlink(target, linkPath, ec);
        if (ec) {
            LogW("Failed to create symlink {} → {} for {}: {}",
                 linkPath.string(),
                 target.string(),
                 item.info.id,
                 ec.message());
        }
    };

    // Always export a single script named after the appid, using the full command array
    exportOne(item.info.id, cmd);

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

utils::error::Result<void> OSTreeRepo::fixExportAllEntries() noexcept
{
    auto exportVersion = repoDir / "entries/.version";
    auto data = linglong::utils::readFile(exportVersion);
    if (data && data == LINGLONG_EXPORT_VERSION) {
        LogD("skip export entry, already exported: {} {}", exportVersion, *data);
    } else {
        auto ret = exportAllEntries();
        if (!ret.has_value()) {
            LogE("failed to export entries: {}", ret.error());
            return ret;
        } else {
            ret = linglong::utils::writeFile(exportVersion, LINGLONG_EXPORT_VERSION);
            if (!ret.has_value()) {
                LogE("failed to write export version: {}", ret.error());
                return ret;
            }
        }
    }

    return LINGLONG_OK;
}

utils::error::Result<void> OSTreeRepo::exportAllEntries() noexcept
{
    LINGLONG_TRACE("export all entries");
    std::error_code ec;
    // 创建一个新的entries目录，使用UUID作为名称
    auto id = QUuid::createUuid().toString(QUuid::Id128);
    std::filesystem::path entriesDir = repoDir / ("entries_new_" + id).toStdString();
    std::filesystem::create_directory(entriesDir, ec);
    if (ec) {
        return LINGLONG_ERR("create temp share directory", ec);
    }
    // 导出所有layer到新entries目录
    auto items = this->cache->queryExistingLayerItem();
    for (const auto &item : items) {
        auto ret = exportLayerEntries(entriesDir, item);
        if (!ret.has_value()) {
            return ret;
        }
    }
    // 用新的entries目录替换旧的
    std::filesystem::path workdir = repoDir;
    auto existsOldEntries = std::filesystem::exists(workdir / "entries", ec);
    if (ec) {
        return LINGLONG_ERR("check entries directory", ec);
    }
    if (!existsOldEntries) {
        std::filesystem::rename(entriesDir, workdir / "entries", ec);
        if (ec) {
            return LINGLONG_ERR("rename new entries directory", ec);
        }
    } else {
        auto id = QUuid::createUuid().toString(QUuid::Id128).toStdString();
        auto oldEntriesDir = workdir / ("entries_old_" + id);
        std::filesystem::rename(workdir / "entries", oldEntriesDir, ec);
        if (ec) {
            return LINGLONG_ERR("rename old share directory", ec);
        }
        std::filesystem::rename(entriesDir, workdir / "entries", ec);
        if (ec) {
            return LINGLONG_ERR("create new share symlink", ec);
        }
        std::filesystem::remove_all(oldEntriesDir, ec);
        if (ec) {
            return LINGLONG_ERR("remove old share directory", ec);
        }
    }
    this->updateSharedInfo();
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

bool OSTreeRepo::isMarkedDeleted(const package::Reference &ref,
                                 const std::string &module) const noexcept
{
    auto item = this->getLayerItem(ref, module);
    if (!item) {
        return false;
    }

    auto it = this->cache->findMatchingItem(*item);
    if (!it) {
        return false;
    }

    return (*it)->deleted.has_value() && *item->deleted;
}

utils::error::Result<void> OSTreeRepo::markDeleted(const package::Reference &ref,
                                                   bool deleted,
                                                   const std::string &module) noexcept
{
    LINGLONG_TRACE(fmt::format("mark {} to deleted", ref.toString()));

    auto item = this->getLayerItem(ref, module);
    if (!item) {
        return LINGLONG_ERR(item);
    }

    auto it = this->cache->findMatchingItem(*item);
    if (!it) {
        return LINGLONG_ERR(it);
    }

    auto originalValue = (*it)->deleted;
    std::optional<bool> deletedOpt = deleted ? std::optional<bool>(true) : std::nullopt;

    utils::Transaction transaction;
    (*it)->deleted = deletedOpt;
    transaction.addRollBack([iterator = *it, originalValue]() noexcept {
        iterator->deleted = originalValue;
    });

    auto result = this->cache->writeToDisk();
    if (!result) {
        return LINGLONG_ERR(result);
    }

    transaction.commit();

    return LINGLONG_OK;
}

utils::error::Result<api::types::v1::RepositoryCacheLayersItem>
OSTreeRepo::getLayerItem(const package::Reference &ref, std::string module) const noexcept
{
    LINGLONG_TRACE(fmt::format("get latest layer of {}", ref.toString()));
    if (module == "runtime") {
        module = "binary";
    }

    auto queryItem = [this](const repoCacheQuery &query)
      -> utils::error::Result<api::types::v1::RepositoryCacheLayersItem> {
        LINGLONG_TRACE(fmt::format("query item"));

        auto items = this->cache->queryLayerItem(query);
        auto count = items.size();
        if (count > 0) {
            // relay on the cache to ensure the item is the latest one
            return items.front();
        }
        return LINGLONG_ERR(fmt::format("failed to query item {}", query.to_string()));
    };

    repoCacheQuery query{ .id = ref.id,
                          .repo = std::nullopt,
                          .channel = ref.channel,
                          .version = ref.version.toString(),
                          .module = std::move(module),
                          .deleted = std::nullopt,
                          .architecture = ref.arch.toString() };
    auto item = queryItem(query);
    if (item) {
        return *item;
    }

    if (query.module != "binary") {
        return LINGLONG_ERR(item);
    }

    query.module = "runtime";
    item = queryItem(query);
    if (!item) {
        return LINGLONG_ERR(item);
    }

    LogD("fallback to runtime layer: {} {}", query.to_string(), item->commit);
    return *item;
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
    if (!std::filesystem::exists(dir, ec)) {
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

    return getLayerDir(*layer);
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
    repoCacheQuery query{
        .id = ref.id,
        .repo = std::nullopt,
        .channel = ref.channel,
        .version = ref.version.toString(),
        .architecture = ref.arch.toString(),
    };
    auto layers = this->cache->queryLayerItem(query);
    // 按module字母从小到大排序，提前排序以保证后面的commits比较
    std::sort(layers.begin(),
              layers.end(),
              [](const api::types::v1::RepositoryCacheLayersItem &lhs,
                 const api::types::v1::RepositoryCacheLayersItem &rhs) {
                  return lhs.info.packageInfoV2Module < rhs.info.packageInfoV2Module;
              });

    std::vector<std::string> modules;
    modules.reserve(layers.size());
    for (auto &item : layers) {
        modules.emplace_back(std::move(item.info.packageInfoV2Module));
    }
    return modules;
}

// 获取合并后的layerDir，如果没有找到则返回binary模块的layerDir
utils::error::Result<package::LayerDir>
OSTreeRepo::getMergedModuleDir(const package::Reference &ref, bool fallbackLayerDir) const noexcept
{
    LINGLONG_TRACE(fmt::format("get merge dir from ref {}", ref.toString()));
    LogD("getMergedModuleDir: {}", ref.toString());
    auto layer = this->getLayerItem(ref, "binary");
    if (!layer) {
        LogD("no such item {}/binary: {}", ref.toString(), layer.error().message());
        return LINGLONG_ERR(layer);
    }
    return getMergedModuleDir(*layer, fallbackLayerDir);
}

// 获取合并后的layerDir，如果没有找到则返回binary模块的layerDir
utils::error::Result<package::LayerDir> OSTreeRepo::getMergedModuleDir(
  const api::types::v1::RepositoryCacheLayersItem &layer, bool fallbackLayerDir) const noexcept
{
    LINGLONG_TRACE("get merge dir from layer " + layer.info.id);
    auto mergedDir = this->repoDir / "merged";
    auto items = this->cache->queryMergedItems();
    // 如果没有merged记录，尝试使用layer
    if (!items.has_value()) {
        LogD("not exists merged items");
        if (fallbackLayerDir) {
            return getLayerDir(layer);
        }
        return LINGLONG_ERR("no merged item found");
    }
    // 如果找到layer对应的merge，就返回merge目录，否则回退到layer目录
    for (const auto &item : items.value()) {
        if (item.binaryCommit == layer.commit) {
            auto dir = mergedDir / item.id;
            std::error_code ec;
            if (std::filesystem::exists(dir, ec)) {
                return dir;
            }

            LogW("not exists merged dir {}", dir);
        }
    }

    if (fallbackLayerDir) {
        return getLayerDir(layer);
    }
    return LINGLONG_ERR("merged doesn't exist");
}

// Select only the requested modules for a build or run context.
// The returned TempLayerDir owns and removes the directory automatically.
utils::error::Result<package::TempLayerDir> OSTreeRepo::createTempMergedModuleDir(
  const package::Reference &ref, const std::vector<std::string> &loadModules) const noexcept
{
    LINGLONG_TRACE("merge modules");
    auto mergedDir = this->repoDir / "merged";
    if (auto ret = utils::ensureDirectory(mergedDir); !ret) {
        return LINGLONG_ERR("failed to ensure merged directory", ret);
    }

    QCryptographicHash hash(QCryptographicHash::Sha256);
    std::vector<std::string> commits;
    const auto layerItems = this->cache->queryExistingLayerItem();

    // ADD_FILES keeps files from the first checkout. Keep the main module first so its
    // info.json describes the merged layer.
    auto orderedModules = loadModules;
    auto binaryModule = std::find(orderedModules.begin(), orderedModules.end(), "binary");
    if (binaryModule == orderedModules.end()) {
        binaryModule = std::find(orderedModules.begin(), orderedModules.end(), "runtime");
    }
    if (binaryModule != orderedModules.end()) {
        std::iter_swap(orderedModules.begin(), binaryModule);
    }

    for (const auto &module : orderedModules) {
        const auto layer =
          std::find_if(layerItems.cbegin(), layerItems.cend(), [&](const auto &item) {
              const auto arch = item.info.arch.empty() ? std::string{} : item.info.arch.front();
              return item.info.id == ref.id && item.info.channel == ref.channel
                && item.info.version == ref.version.toString() && arch == ref.arch.toString()
                && item.info.packageInfoV2Module == module;
          });
        if (layer == layerItems.cend()) {
            return LINGLONG_ERR("failed to find module " + module + " for " + ref.toString());
        }

        commits.push_back(layer->commit);
        hash.addData(QString::fromStdString(layer->commit).toUtf8());
    }
    if (commits.empty()) {
        return LINGLONG_ERR("not found any layer");
    }
    // 合并layer，生成临时merged目录
    const QString mergeID = hash.result().toHex();
    auto temporaryDirectory =
      utils::TemporaryDirectory::create("tmp_" + mergeID.toStdString() + "_", mergedDir);
    if (!temporaryDirectory) {
        return LINGLONG_ERR("failed to create temporary merged module directory",
                            temporaryDirectory);
    }
    const auto mergeTmp = temporaryDirectory->path();
    for (const auto &commit : commits) {
        int root = open("/", O_DIRECTORY);
        auto _ = utils::finally::finally([root]() {
            close(root);
        });
        g_autoptr(GError) gErr = nullptr;
        OstreeRepoCheckoutAtOptions opt = {};
        opt.overwrite_mode = OSTREE_REPO_CHECKOUT_OVERWRITE_ADD_FILES;
        if (ostree_repo_checkout_at(this->ostreeRepo.get(),
                                    &opt,
                                    root,
                                    mergeTmp.relative_path().c_str(),
                                    commit.c_str(),
                                    nullptr,
                                    &gErr)
            == FALSE) {
            return LINGLONG_ERR(
              fmt::format("ostree_repo_checkout_at {} {}", mergeTmp, ptr_view(gErr)));
        }
    }

    return package::TempLayerDir{ std::move(*temporaryDirectory) };
}

utils::error::Result<void> OSTreeRepo::mergeModules() const noexcept
{
    LINGLONG_TRACE("merge modules");

    std::error_code ec;
    const auto mergedDir = this->repoDir / "merged";
    auto res = utils::ensureDirectory(mergedDir);
    if (!res) {
        return LINGLONG_ERR(res);
    }

    auto layerItems = this->cache->queryExistingLayerItem();
    auto mergedItems = this->cache->queryMergedItems();
    // 对layerItems分组
    std::map<std::string, std::vector<api::types::v1::RepositoryCacheLayersItem>> layerGroup;
    for (auto &layer : layerItems) {
        std::string arch;
        if (!layer.info.arch.empty()) {
            arch = layer.info.arch.front();
        }
        // Group modules by channel, ID, version, and architecture.
        const auto groupKey =
          fmt::format("{}:{}/{}/{}", layer.info.channel, layer.info.id, layer.info.version, arch);
        layerGroup[groupKey].push_back(layer);
    }

    // 对同组layer进行合并，生成mergedItem
    std::vector<api::types::v1::RepositoryCacheMergedItem> newMergedItems;
    for (auto &it : layerGroup) {
        auto &layers = it.second;
        // 只有一个module不需要合并
        if (layers.size() == 1) {
            continue;
        }
        // 按module字母从小到大排序，提前排序以保证后面的commits比较
        std::sort(layers.begin(),
                  layers.end(),
                  [](api::types::v1::RepositoryCacheLayersItem lhs,
                     api::types::v1::RepositoryCacheLayersItem rhs) {
                      return lhs.info.packageInfoV2Module < rhs.info.packageInfoV2Module;
                  });
        // ADD_FILES keeps files from the first checkout. Prefer binary metadata, or runtime
        // metadata for repositories using the legacy runtime-as-binary layout.
        auto primaryLayer = std::find_if(layers.begin(), layers.end(), [](const auto &layer) {
            return layer.info.packageInfoV2Module == "binary";
        });
        if (primaryLayer == layers.end()) {
            primaryLayer = std::find_if(layers.begin(), layers.end(), [](const auto &layer) {
                return layer.info.packageInfoV2Module == "runtime";
            });
        }
        if (primaryLayer != layers.end()) {
            std::iter_swap(layers.begin(), primaryLayer);
        }
        // 查找binary模块的commit id
        std::string binaryCommit;
        std::vector<std::string> commits;
        std::vector<std::string> modules;
        QCryptographicHash hash(QCryptographicHash::Sha256);
        for (const auto &layer : layers) {
            commits.push_back(layer.commit);
            modules.push_back(layer.info.packageInfoV2Module);
            hash.addData(QString::fromStdString(layer.commit).toUtf8());
            if (layer.info.packageInfoV2Module == "binary"
                || layer.info.packageInfoV2Module == "runtime") {
                binaryCommit = layer.commit;
            }
        }
        if (binaryCommit.empty()) {
            continue;
        }
        auto mergeID = hash.result().toHex().toStdString();
        // 判断单个merged是否有变动
        auto mergedChanged = true;
        if (mergedItems.has_value()) {
            // 查找已存在的merged记录
            for (auto &merge : mergedItems.value()) {
                if (merge.id == mergeID) {
                    if (merge.commits == commits) {
                        newMergedItems.push_back(merge);
                        mergedChanged = false;
                    }
                    break;
                }
            }
        }
        if (!mergedChanged) {
            continue;
        }
        // 创建临时目录
        auto mergeTmp = mergedDir / ("tmp_" + mergeID);
        std::filesystem::remove_all(mergeTmp, ec);
        if (ec) {
            return LINGLONG_ERR("clean merge tmp dir", ec);
        }
        std::filesystem::create_directories(mergeTmp, ec);
        if (ec) {
            return LINGLONG_ERR("create merge tmp dir", ec);
        }
        // 将所有module文件合并到临时目录
        for (const auto &layer : layers) {
            LogD("merge module {} {}", it.first, layer.info.packageInfoV2Module);
            int root = open("/", O_DIRECTORY);
            auto _ = utils::finally::finally([root]() {
                close(root);
            });
            g_autoptr(GError) gErr = nullptr;
            OstreeRepoCheckoutAtOptions opt = {};
            opt.overwrite_mode = OSTREE_REPO_CHECKOUT_OVERWRITE_ADD_FILES;
            if (ostree_repo_checkout_at(this->ostreeRepo.get(),
                                        &opt,
                                        root,
                                        mergeTmp.relative_path().c_str(),
                                        layer.commit.c_str(),
                                        nullptr,
                                        &gErr)
                == FALSE) {
                return LINGLONG_ERR(
                  fmt::format("ostree_repo_checkout_at {} {}", layer.commit, ptr_view(gErr)));
            }
        }
        // 将临时目录改名到正式目录，以binary模块的commit为文件名
        auto mergeOutput = mergedDir / mergeID;
        std::filesystem::remove_all(mergeOutput, ec);
        if (ec) {
            return LINGLONG_ERR("clean merge dir", ec);
        }
        std::filesystem::rename(mergeTmp, mergeOutput, ec);
        if (ec) {
            return LINGLONG_ERR("rename merge dir", ec);
        }
        newMergedItems.push_back({
          .binaryCommit = binaryCommit,
          .commits = commits,
          .id = mergeID,
          .modules = modules,
          .name = it.first,
        });
    }
    // 保存merged记录
    auto ret = this->cache->updateMergedItems(newMergedItems);
    if (!ret.has_value()) {
        return LINGLONG_ERR("update merged items", ret);
    }
    // 清理merged无效目录
    auto iter = std::filesystem::directory_iterator(mergedDir, ec);
    if (ec) {
        return LINGLONG_ERR("read merge directory", ec);
    }
    for (const auto &entry : iter) {
        auto leak = true;
        for (const auto &mergedItem : newMergedItems) {
            if (entry.path().filename() == mergedItem.id) {
                leak = false;
            }
        }
        if (leak) {
            std::filesystem::remove_all(entry.path(), ec);
            if (ec) {
                LogW("failed to remove unused merged dir {}: {}", entry.path(), ec.message());
            }
        }
    }
    return LINGLONG_OK;
}

utils::error::Result<std::vector<api::types::v1::RepositoryCacheLayersItem>>
OSTreeRepo::listLocalBy(const linglong::repo::repoCacheQuery &query) const noexcept
{
    return this->cache->queryLayerItem(query);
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
            LogW("No Exec section in {} group, set a default value", group.toStdString());
            auto defaultExec = QString("%1 run %2").arg(LINGLONG_CLIENT_PATH, id);
            file->setValue("Exec", defaultExec, group);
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

utils::error::Result<package::ReferenceWithRepo>
OSTreeRepo::latestRemoteReference(const package::FuzzyReference &fuzzyRef) const noexcept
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

    return package::ReferenceWithRepo{
        .repo = latestPackage->first,
        .reference = std::move(ref).value(),
    };
}

utils::error::Result<package::Reference>
OSTreeRepo::latestLocalReference(const package::FuzzyReference &fuzzyRef) const noexcept
{
    LINGLONG_TRACE("get latest local reference");

    auto ref = this->clearReferenceLocal(fuzzyRef, true);
    if (!ref) {
        return LINGLONG_ERR(ref);
    }
    return ref;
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
        auto fuzzy =
          package::FuzzyReference::create(pkg.channel,
                                          pkg.id,
                                          std::nullopt,
                                          package::Architecture::currentCPUArchitecture());
        if (!fuzzy) {
            LogW("failed to create fuzzy reference: {}", fuzzy.error());
            continue;
        }

        auto remoteRef = this->latestRemoteReference(*fuzzy);
        if (!remoteRef) {
            LogD("Failed to find remote latest reference: {}", remoteRef.error());
            continue;
        }

        auto localRef = package::Reference::fromPackageInfo(pkg);
        if (!localRef) {
            LogW("failed to parse local reference: {}", localRef.error());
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
