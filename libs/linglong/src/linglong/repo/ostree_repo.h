/*
 * SPDX-FileCopyrightText: 2022 - 2026 UnionTech Software Technology Co., Ltd.
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#pragma once

#include "linglong/api/types/v1/PackageInfoV2.hpp"
#include "linglong/api/types/v1/Repo.hpp"
#include "linglong/api/types/v1/RepoConfigV2.hpp"
#include "linglong/package/fuzzy_reference.h"
#include "linglong/package/layer_dir.h"
#include "linglong/package/reference.h"
#include "linglong/package_manager/package_task.h"
#include "linglong/repo/client_factory.h"
#include "linglong/repo/config.h"
#include "linglong/repo/layer_query.h"
#include "linglong/repo/remote_packages.h"
#include "linglong/repo/repo_cache.h"
#include "linglong/repo/repository_write_lock.h"
#include "linglong/utils/error/error.h"
#include "linglong/utils/temporary_directory.h"

#include <ostree.h>

#include <QDir>

#include <cstddef>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace linglong::repo {

enum class OSTreeStorageState { NoExist, Valid };

class RefMetaData
{
public:
    RefMetaData(const std::string_view &rev)
        : rev(rev)
    {
    }

    RefMetaData(const std::string_view &rev, const std::string_view &packageInfo)
        : rev(rev)
        , packageInfoContent(packageInfo)
    {
    }

    utils::error::Result<api::types::v1::PackageInfoV2> getPackageInfo() const noexcept;

    std::string getRev() const noexcept { return rev; }

private:
    std::string rev;
    std::string packageInfoContent;
};

struct RefStatistics
{
    uint64_t archived;
    uint64_t unpacked;
    uint64_t objects;
    uint64_t needed_archived;
    uint64_t needed_unpacked;
    uint64_t needed_objects;
};

enum class LocalResolvePolicy {
    Target,      // Match an explicit version exactly. An omitted channel matches any channel.
    Requirement, // Match compatible versions. An omitted channel defaults to main.
};

enum class RemoveMode {
    Immediate,
    Deferred,
};

// Controls whether to keep other versions of the same application ID and architecture.
enum class AppVersionPolicy {
    KeepAll,
    ReplaceOthers,
};

// Multiple modules and commits for the same reference count as a single candidate.
[[nodiscard]] utils::error::Result<package::Reference>
uniqueReference(const std::vector<package::Reference> &candidates) noexcept;

// Map each current application reference to its primary module's index in the input snapshot.
// RepoCache supplies newest first. Equal versions keep the first channel with a usable primary.
[[nodiscard]] std::unordered_map<package::Reference, std::size_t>
selectDefaultApps(const std::vector<LayerItem> &layers) noexcept;

// Requirements default to main and the host architecture. Explicit values take precedence.
[[nodiscard]] bool matchesRequirement(const package::Reference &ref,
                                      const package::FuzzyReference &requirement) noexcept;
[[nodiscard]] std::string describeRequirement(const package::FuzzyReference &requirement);

// Supply available primary layers (Ready and not deleted), ordered newest first.
// Requirement defaults an omitted channel to main. Target accepts any channel if omitted.
// An omitted architecture defaults to the host. Use withFallbackArch() to inherit the
// application's architecture before calling.
[[nodiscard]] utils::error::Result<package::Reference>
resolveLocalFromLayers(const std::vector<LayerItem> &layers,
                       const package::FuzzyReference &request,
                       LocalResolvePolicy policy = LocalResolvePolicy::Target) noexcept;
[[nodiscard]] utils::error::Result<package::Reference>
resolveLocalFromLayers(const std::vector<const LayerItem *> &layers,
                       const package::FuzzyReference &request,
                       LocalResolvePolicy policy = LocalResolvePolicy::Target) noexcept;

class OSTreeRepo : public QObject

{
    Q_OBJECT
public:
    OSTreeRepo(const OSTreeRepo &) = delete;
    OSTreeRepo(OSTreeRepo &&) = delete;
    OSTreeRepo &operator=(const OSTreeRepo &) = delete;
    OSTreeRepo &operator=(OSTreeRepo &&) = delete;

    // Load an existing repository. Returns an error if any component is missing or invalid.
    static utils::error::Result<std::unique_ptr<OSTreeRepo>>
    loadFromPath(std::filesystem::path repoRoot) noexcept;

    // Load a complete repository, or create one when both the ostree repository and cache are
    // absent. An existing local config is used as the initial config for a new repository.
    static utils::error::Result<std::unique_ptr<OSTreeRepo>> loadOrCreate(
      std::filesystem::path repoRoot, api::types::v1::RepoConfigV2 initialConfig) noexcept;

    ~OSTreeRepo() override;

    // Callers serialize all local data access to this instance. Reload at task boundaries
    // to discard uncommitted changes and refresh modifications made by other writers.
    virtual utils::error::Result<void> reloadCache() noexcept;

    [[nodiscard]] const api::types::v1::RepoConfigV2 &getConfig() const noexcept;
    [[nodiscard]] api::types::v1::RepoConfigV2 getOrderedConfig() const noexcept;
    [[nodiscard]] utils::error::Result<api::types::v1::Repo>
    getRepoByAlias(const std::string &alias) const noexcept;
    [[nodiscard]] virtual std::vector<std::vector<api::types::v1::Repo>>
    getPriorityGroupedRepos() const noexcept;
    utils::error::Result<void> setConfig(const api::types::v1::RepoConfigV2 &cfg) noexcept;

    utils::error::Result<void>
    importLayerDir(const package::LayerDir &dir,
                   std::vector<std::filesystem::path> overlays = {},
                   LayerView *view = nullptr,
                   AppVersionPolicy appVersionPolicy = AppVersionPolicy::KeepAll) noexcept;

    struct LayerImport
    {
        package::LayerDir directory;
        std::vector<std::filesystem::path> overlays;
    };

    // Prepare a complete Ready view with the primary module first.
    // A full build retires omitted modules of this exact reference.
    utils::error::Result<void>
    importLayerDirs(const std::vector<LayerImport> &layers,
                    LayerView *view = nullptr,
                    AppVersionPolicy appVersionPolicy = AppVersionPolicy::KeepAll,
                    bool replaceModuleSet = false) noexcept;

    virtual utils::error::Result<package::LayerDir>
    getLayerDir(const package::Reference &ref, const std::string &module = "binary") const noexcept;
    // Keep the returned directory alive until the selected modules have been packed.
    [[nodiscard]] utils::error::Result<utils::TemporaryDirectory> createTempMergedModuleDir(
      const package::Reference &ref, const std::vector<std::string> &modules) const noexcept;
    [[nodiscard]] utils::error::Result<void>
    push(const package::Reference &reference, const std::string &module = "binary") const noexcept;

    [[nodiscard]] utils::error::Result<void>
    pushToRemote(const std::string &remoteRepo,
                 const std::string &url,
                 const package::Reference &reference,
                 const std::string &module = "binary") const noexcept;
    // On success the optional output view starts with the primary module.
    [[nodiscard]] virtual utils::error::Result<void>
    prepareModules(service::Task &taskContext,
                   const package::Reference &ref,
                   const std::vector<std::string> &modules,
                   const ModuleSources &sources,
                   LayerView *view = nullptr,
                   AppVersionPolicy appVersionPolicy = AppVersionPolicy::KeepAll) noexcept;

    using LayerDownloader = std::function<utils::error::Result<LayerItem>(
      service::Task &, const package::ReferenceWithRepo &, const std::string &)>;

    void setLayerDownloader(LayerDownloader acquire) { layerDownloader = std::move(acquire); }

    static utils::error::Result<LayerItem> downloadLayer(const std::filesystem::path &root,
                                                         service::Task &task,
                                                         const package::ReferenceWithRepo &source,
                                                         const std::string &module,
                                                         const std::string &commit = {}) noexcept;

    // Select the newest matching available primary. Architecture defaults to the host.
    [[nodiscard]] virtual utils::error::Result<package::Reference>
    resolveLocal(const package::FuzzyReference &fuzzyRef,
                 LocalResolvePolicy policy = LocalResolvePolicy::Target) const noexcept;

    // Searches default to the host architecture and leave an omitted channel unrestricted.
    utils::error::Result<std::vector<api::types::v1::PackageInfoV2>> virtual searchRemote(
      std::string searching, const api::types::v1::Repo &repo) const noexcept;
    utils::error::Result<std::vector<api::types::v1::PackageInfoV2>> virtual searchRemote(
      const package::FuzzyReference &fuzzyRef,
      const api::types::v1::Repo &repo,
      bool semanticMatching = false) const noexcept;
    // Match an installation requirement in one priority group, defaulting to main and the host.
    utils::error::Result<repo::RemotePackages> virtual matchRemoteByPriority(
      const package::FuzzyReference &fuzzyRef,
      const std::optional<api::types::v1::Repo> &repo = std::nullopt) const noexcept;
    // Keep an already selected Reference exact when choosing a group for missing modules.
    virtual utils::error::Result<repo::RemotePackages> matchRemoteReferenceByPriority(
      const package::Reference &ref,
      const std::optional<api::types::v1::Repo> &repo = std::nullopt) const noexcept;

    // Stable newest-first order. The result may include multiple commits per module.
    [[nodiscard]] virtual std::vector<LayerItem>
    queryLayers(const LayerQuery &query) const noexcept;
    utils::error::Result<int64_t>
    getLayerCreateTime(const api::types::v1::RepositoryCacheLayersItem &item) const noexcept;
    [[nodiscard]] utils::error::Result<package::LayerDir>
    getLayerDir(const api::types::v1::RepositoryCacheLayersItem &layer) const noexcept;
    // Return completed removals; Deferred only marks layers and returns an empty list.
    utils::error::Result<std::vector<LayerItem>> remove(const package::Reference &ref,
                                                        const std::vector<std::string> &modules,
                                                        RemoveMode mode) noexcept;
    utils::error::Result<std::vector<LayerItem>>
    remove(const api::types::v1::RepositoryCacheLayersItem &item) noexcept;
    // Process each reference separately; earlier references remain removed if a later one fails.
    utils::error::Result<std::vector<LayerItem>>
    remove(const std::vector<LayerItem> &items) noexcept;
    // After a successful Builder import, collect inactive layers of this exact reference.
    utils::error::Result<void> cleanupInactiveLayers(const package::Reference &ref) noexcept;
    utils::error::Result<void> releaseDownloadRef(const std::string &commit) noexcept;
    // Explicit cleanup removes download refs and all layers outside the reserved set.
    utils::error::Result<void> clean(const std::vector<LayerItem> &reserved) noexcept;
    // Keep download refs and every recorded layer, including pending and deferred removals.
    utils::error::Result<void> cleanOrphans() noexcept;

    virtual utils::error::Result<void> prune();

    virtual utils::error::Result<RefMetaData>
    fetchRefMetaData(const package::ReferenceWithRepo &refRepo,
                     const std::string &module = "binary",
                     bool fetchPackageInfo = false) noexcept;
    virtual utils::error::Result<api::types::v1::PackageInfoV2> fetchRemotePackageInfo(
      const package::ReferenceWithRepo &refRepo, const std::string &module = "binary") noexcept;
    virtual utils::error::Result<RefStatistics>
    getRefStatistics(const RefMetaData &meta) const noexcept;

    virtual utils::error::Result<void> publishReference(const package::Reference &ref) noexcept;
    void updateSharedInfo() noexcept;

    // Unique module names among Ready, undeleted commits for this reference.
    virtual std::vector<std::string> getModuleList(const package::Reference &ref) const noexcept;
    // Installed modules, independent of deployment directories and publication.
    // Empty without a Ready primary module. Otherwise binary (or legacy runtime) comes first.
    virtual LayerView getDefaultView(const package::Reference &ref) const noexcept;
    [[nodiscard]] virtual utils::error::Result<std::vector<std::string>> getRemoteModuleList(
      const package::Reference &ref, const api::types::v1::Repo &repo) const noexcept;
    // Resolve the newest compatible version in the selected priority group and its module source.
    // Defaults to main and the host architecture.
    virtual utils::error::Result<package::ReferenceWithRepo> resolveRemoteRequirement(
      const package::FuzzyReference &fuzzyRef, const std::string &module = "binary") const noexcept;

    [[nodiscard]] virtual utils::error::Result<api::types::v1::RepositoryCacheLayersItem>
    getLayerItem(const package::Reference &ref, std::string module = "binary") const noexcept;
    // Return the Ready main module for this exact reference. Writers recheck under the lock.
    [[nodiscard]] utils::error::Result<LayerItem>
    checkExtraModuleInstall(const package::Reference &ref) const noexcept;
    utils::error::Result<void> fixExportAllEntries() noexcept;
    [[nodiscard]] std::filesystem::path resolveEntryExportPath(
      const std::filesystem::path &relativePath, bool preferLibSystemdUser = false) const noexcept;
    [[nodiscard]] std::filesystem::path
    resolveDesktopFileExportPath(const std::filesystem::path &relativePath) const noexcept;

    virtual std::unique_ptr<ClientAPIWrapper> createClientV2(const std::string &url) const
    {
        return ClientFactory(url).createClientV2();
    }

    const api::types::v1::Repo &getDefaultRepo() const
    {
        return linglong::repo::getDefaultRepo(cfg);
    }

    [[nodiscard]] const std::filesystem::path &getRepoDir() const noexcept { return repoDir; }

    virtual utils::error::Result<std::vector<api::types::v1::PackageInfoV2>>
    listLocalApps() const noexcept;
    utils::error::Result<std::vector<std::pair<package::Reference, package::ReferenceWithRepo>>>
    upgradableApps() const noexcept;

private:
    utils::error::Result<OSTreeStorageState> inspectOSTreeRepo() noexcept;
    utils::error::Result<void> migrateState(std::vector<LayerItem> layers);
    utils::error::Result<void>
    publishRepositoryViews(const RepositoryWriteLock &writeLock) noexcept;
    utils::error::Result<repo::RemotePackages>
    matchRemoteGroup(const package::FuzzyReference &fuzzyRef,
                     const std::optional<api::types::v1::Repo> &repo,
                     const package::Reference *exactRef) const noexcept;
    utils::error::Result<LayerItem>
    importLayer(const RepositoryWriteLock &writeLock,
                const package::LayerDir &dir,
                std::vector<std::filesystem::path> overlays) noexcept;
    utils::error::Result<LayerItem>
    prepareModule(const RepositoryWriteLock &writeLock,
                  service::Task &taskContext,
                  const package::Reference &ref,
                  const std::string &module,
                  const std::optional<api::types::v1::Repo> &remoteRepo) noexcept;
    utils::error::Result<void> prune(const RepositoryWriteLock &writeLock,
                                     bool pruneDownloads = false);
    utils::error::Result<void> cleanOrphansLocked(const RepositoryWriteLock &writeLock,
                                                  bool pruneDownloads);
    utils::error::Result<LayerItem> downloadLayer(const RepositoryWriteLock &writeLock,
                                                  service::Task &taskContext,
                                                  const package::ReferenceWithRepo &refRepo,
                                                  const std::string &module) noexcept;
    utils::error::Result<LayerItem> checkoutLayer(const RepositoryWriteLock &writeLock,
                                                  LayerItem item) noexcept;
    // Reuse or check out module content without changing or committing repository state.
    utils::error::Result<package::LayerDir> prepareLayerDirectory(const LayerItem &item) noexcept;
    utils::error::Result<void> commitLayers(const RepositoryWriteLock &writeLock,
                                            std::vector<LayerItem> items,
                                            LayerView *view,
                                            AppVersionPolicy appVersionPolicy,
                                            bool replaceModuleSet = false) noexcept;
    // Complete module exports and stage Ready records without persisting the snapshot.
    utils::error::Result<void> finishLayers(const RepositoryWriteLock &writeLock,
                                            std::vector<LayerItem> &items) noexcept;
    void publishEntries(const LayerView &view) noexcept;
    utils::error::Result<LayerItem> stageLayer(const RepositoryWriteLock &writeLock,
                                               LayerItem item) noexcept;
    utils::error::Result<std::optional<LayerItem>>
    handleLocalLayerState(const RepositoryWriteLock &writeLock,
                          const package::Reference &ref,
                          const std::string &module) noexcept;
    std::optional<LayerItem> getRefModuleItem(const package::Reference &ref,
                                              const std::string &module) const noexcept;
    utils::error::Result<void> removeLayer(const RepositoryWriteLock &writeLock,
                                           const LayerItem &item) noexcept;
    utils::error::Result<std::vector<LayerItem>> removeLayerGroups(
      const RepositoryWriteLock &writeLock, const std::vector<LayerItem> &items) noexcept;
    // Items must be unique layers belonging to the same reference.
    utils::error::Result<std::vector<LayerItem>> removeLayers(const RepositoryWriteLock &writeLock,
                                                              std::vector<LayerItem> items,
                                                              RemoveMode mode) noexcept;
    utils::error::Result<void> finishRemovingLayer(const RepositoryWriteLock &writeLock,
                                                   const LayerItem &item) noexcept;
    api::types::v1::RepoConfigV2 cfg{};

    struct OstreeRepoDeleter
    {
        void operator()(OstreeRepo *repo) { g_clear_object(&repo); }
    };

    std::unique_ptr<OstreeRepo, OstreeRepoDeleter> ostreeRepo = nullptr;
    std::filesystem::path repoDir;
    LayerDownloader layerDownloader;
    std::unique_ptr<linglong::repo::RepoCache> cache{ nullptr };

    std::filesystem::path ostreeRepoDir() const noexcept;
    std::filesystem::path cacheFilePath() const noexcept;
    std::filesystem::path configFilePath() const noexcept;
    utils::error::Result<package::LayerDir> handleRepositoryUpdate(const LayerItem &layer) noexcept;
    utils::error::Result<void> removeOstreeRef(const std::string &remote,
                                               const std::string &ref,
                                               const std::string &commit) noexcept;
    utils::error::Result<void>
    removeOstreeRef(const api::types::v1::RepositoryCacheLayersItem &layer) noexcept;
    utils::error::Result<void> undeployedLayer(const std::string &commit) noexcept;
    utils::error::Result<void>
    undeployedLayer(const api::types::v1::RepositoryCacheLayersItem &layer) noexcept;
    [[nodiscard]] std::filesystem::path layerPath(const std::string &commit) const noexcept;
    [[nodiscard]] utils::error::Result<package::LayerDir>
    getLayerDir(const std::string &commit) const noexcept;
    static utils::error::Result<void> IniLikeFileRewrite(const QFileInfo &info,
                                                         const QString &id) noexcept;

    // Rebuild entries exported by all locally installed layers.
    utils::error::Result<std::vector<LayerView>>
    selectDefaultViews(const std::vector<LayerItem> &layers) const noexcept;
    utils::error::Result<void> exportAllEntries(const RepositoryWriteLock &writeLock,
                                                const std::vector<LayerItem> &layers,
                                                const std::vector<LayerView> &views) noexcept;
    utils::error::Result<std::vector<guint64>> getCommitSize(const std::string &remote,
                                                             const std::string &refString) noexcept;
    static GVariantBuilder initOStreePullOptions(const std::string &ref) noexcept;

protected:
    explicit OSTreeRepo(std::filesystem::path path) noexcept;
    static std::vector<std::string> buildPullRefCandidates(const package::Reference &ref,
                                                           const std::string &module) noexcept;
    static bool shouldFallbackToRuntimeBranch(const std::string &module,
                                              const GError *gErr) noexcept;

    utils::error::Result<void> openExisting(api::types::v1::RepoConfigV2 persistedConfig) noexcept;
    utils::error::Result<void> createNew(api::types::v1::RepoConfigV2 initialConfig) noexcept;
    utils::error::Result<void> openOstree() noexcept;
    utils::error::Result<void> loadCache() noexcept;
    utils::error::Result<void>
    createCache(const api::types::v1::RepoConfigV2 &initialConfig) noexcept;
    utils::error::Result<void>
    recoverCache(const RepositoryWriteLock &writeLock,
                 const api::types::v1::RepoConfigV2 &recoveredConfig) noexcept;
    utils::error::Result<std::vector<LayerItem>> scanOstreeLayers() noexcept;

    // entries目录，/var/lib/linglong/entries
    std::filesystem::path getEntriesDir() const noexcept;
    // 默认的shared目录，/var/lib/linglong/entries/share
    std::filesystem::path getDefaultSharedDir() const noexcept;
    // 能覆盖系统目录的shared目录，/var/lib/linglong/entries/apps/share
    virtual std::filesystem::path getOverlayShareDir() const noexcept;
    utils::error::Result<void> exportDir(const std::string &appID,
                                         const std::filesystem::path &source,
                                         const std::filesystem::path &rootEntriesDir,
                                         const std::filesystem::path &relativeDestination,
                                         const int &max_depth);
    utils::error::Result<void> exportLayerSignData(
      const std::filesystem::path &, const api::types::v1::RepositoryCacheLayersItem &) noexcept;
    virtual utils::error::Result<bool> shouldExportSignData() const noexcept;
    utils::error::Result<void> exportAppEntries(
      const std::filesystem::path &, const api::types::v1::RepositoryCacheLayersItem &) noexcept;
    // Export a single wrapper script named after the appid to entries/bin
    utils::error::Result<void>
    exportAppBinaries(const std::filesystem::path &rootEntriesDir,
                      const api::types::v1::RepositoryCacheLayersItem &item) noexcept;
    utils::error::Result<void> unexportLayerSignData(
      const std::filesystem::path &, const api::types::v1::RepositoryCacheLayersItem &) noexcept;
    utils::error::Result<void> unexportAppEntries(const std::filesystem::path &,
                                                  const std::vector<LayerItem> &) noexcept;
};

} // namespace linglong::repo
