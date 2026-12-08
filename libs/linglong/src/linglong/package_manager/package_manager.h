/*
 * SPDX-FileCopyrightText: 2022 - 2026 UnionTech Software Technology Co., Ltd.
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#pragma once

#include "linglong/api/types/v1/CommonOptions.hpp"
#include "linglong/api/types/v1/ContainerProcessStateInfo.hpp"
#include "linglong/api/types/v1/PackageManager1UninstallParameters.hpp"
#include "linglong/api/types/v1/Repo.hpp"
#include "linglong/api/types/v1/UabLayer.hpp"
#include "linglong/package/fuzzy_reference.h"
#include "linglong/package/reference.h"
#include "linglong/package_manager/download_queue.h"
#include "linglong/repo/ostree_repo.h"
#include "linglong/runtime/container_builder.h"
#include "linglong/utils/filelock.h"
#include "linglong/utils/log/log.h"
#include "package_task.h"

#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusContext>
#include <QList>
#include <QObject>

#include <atomic>
#include <filesystem>
#include <memory>
#include <optional>
#include <unordered_set>

namespace linglong::service {

class Action;

class PackageManager : public QObject, protected QDBusContext
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.deepin.linglong.PackageManager1")
    Q_PROPERTY(QVariantMap Configuration READ getConfiguration)

public:
    PackageManager(std::unique_ptr<linglong::repo::OSTreeRepo> repo,
                   std::unique_ptr<linglong::runtime::ContainerBuilder> containerBuilder,
                   QObject *parent);

    ~PackageManager() override;
    PackageManager(const PackageManager &) = delete;
    PackageManager(PackageManager &&) = delete;
    auto operator=(const PackageManager &) -> PackageManager & = delete;
    auto operator=(PackageManager &&) -> PackageManager & = delete;

public
    Q_SLOT : [[nodiscard]] auto getConfiguration() const noexcept -> QVariantMap;
    void SetConfiguration(const QVariantMap &parameters) noexcept;
    auto Install(const QVariantMap &parameters) noexcept -> QVariantMap;
    auto InstallFromFile(const QDBusUnixFileDescriptor &fd,
                         const QString &fileType,
                         const QVariantMap &options) noexcept -> QVariantMap;
    auto Uninstall(const QVariantMap &parameters) noexcept -> QVariantMap;
    auto Update(const QVariantMap &parameters) noexcept -> QVariantMap;
    auto Search(const QVariantMap &parameters) noexcept -> QVariantMap;
    auto Prune() noexcept -> QVariantMap;

    auto InitRunContext(const QString &runContextCfg, const QString &containerID) noexcept
      -> QVariantMap;
    utils::error::Result<void> initRunContext(const std::string &runContextCfg,
                                              const std::string &containerID) noexcept;
    void initDaemonMode(bool peerMode = false) noexcept;

    DownloadQueue::Session createDownloadSession(Task &task,
                                                 std::vector<DownloadQueue::Request> requests);
    // Missing content requires a request in the operation's download session.
    utils::error::Result<void> installRef(Task &task,
                                          const package::Reference &ref,
                                          const std::vector<std::string> &modules,
                                          DownloadQueue::Session &downloads) noexcept;
    void enqueueDownloadJob(Task &task,
                            std::vector<DownloadQueue::Request> requests,
                            std::string message,
                            std::string partialFailure = {});
    // Select the newest app across channels, defaulting to the host architecture.
    utils::error::Result<std::optional<package::Reference>> findCurrentAppRef(
      const std::string &id, const std::optional<std::string> &architecture) const noexcept;
    // Publish desktop entries and wrappers from a primary-first installed view.
    virtual utils::error::Result<void> publishRef(const package::Reference &ref,
                                                  const repo::LayerView &view) noexcept;
    virtual utils::error::Result<void>
    importLayers(const package::Reference &ref,
                 const std::vector<repo::OSTreeRepo::LayerImport> &sources,
                 repo::LayerView *view = nullptr) noexcept;
    // Scan installed application dependencies and remove unreferenced packages.
    virtual utils::error::Result<void> pruneUnused() noexcept;

    using DependencySet = std::unordered_set<package::Reference>;
    // Capture references in use before the first change to the repository.
    [[nodiscard]] DependencySet snapshotDependencies() const;
    // Automatic cleanup only considers dependencies from the pre-change snapshot.
    virtual utils::error::Result<void>
    pruneUnusedDependencies(const DependencySet &candidates) noexcept;
    utils::error::Result<void>
    executeInstallHooks(const std::filesystem::path &packageFile) noexcept;
    virtual utils::error::Result<void> executePostInstallHooks(const package::Reference &ref,
                                                               const std::string &module) noexcept;
    utils::error::Result<void> executePostUninstallHooks(const package::Reference &ref) noexcept;
    utils::error::Result<std::filesystem::path> copyToStaging(int sourceFD) noexcept;
    utils::error::Result<void> cleanStaging() noexcept;

    // Required modules must exist; unavailable inherited modules can be skipped.
    // Resolve the binary/runtime aliases through the target's primary module.
    utils::error::Result<std::vector<std::string>>
    selectInstallModules(const package::Reference &targetRef,
                         const std::vector<std::string> &requestedModules,
                         const repo::RemotePackages &candidates,
                         const std::vector<std::string> &requiredModules);

    virtual utils::error::Result<std::optional<package::ReferenceWithRepo>>
    needToInstall(const std::string &refStr, const package::Architecture &parentArch);

    struct UpgradePlan
    {
        package::Reference reference;
        std::vector<std::string> modules;
        repo::ModuleSources sources;
    };

    virtual utils::error::Result<std::optional<UpgradePlan>>
    needToUpgrade(const package::FuzzyReference &fuzzyRef,
                  std::optional<package::Reference> &local,
                  bool installIfMissing = false);
    utils::error::Result<void> Uninstall(PackageTask &taskContext,
                                         const package::Reference &ref,
                                         const std::string &module,
                                         bool noAutoPrune = false) noexcept;
    virtual utils::error::Result<bool> uninstallRef(const package::Reference &ref) noexcept;
    // Return whether other Ready application versions were found, including deferred or failed
    // removals. Individual removal failures are logged so cleanup can continue.
    virtual utils::error::Result<bool>
    cleanupOtherAppVersions(const package::Reference &targetRef) noexcept;

protected:
    struct LockedRunningContainers
    {
        utils::filelock::FileLock lock;
        std::vector<api::types::v1::ContainerProcessStateInfo> containers;
    };

    [[nodiscard]] virtual utils::error::Result<LockedRunningContainers>
    lockRunningContainers() noexcept;

private:
    QVariantMap installFromFileImpl(const QDBusUnixFileDescriptor &fd,
                                    const QString &fileType,
                                    const QVariantMap &options,
                                    const CallerContext &ctx) noexcept;

    QVariantMap installImpl(const QVariantMap &parameters, const CallerContext &ctx) noexcept;

    QVariantMap uninstallImpl(const QVariantMap &parameters, const CallerContext &ctx) noexcept;

    QVariantMap updateImpl(const QVariantMap &parameters, const CallerContext &ctx) noexcept;

    QVariantMap pruneImpl(const CallerContext &ctx) noexcept;

    void queueConfigurationUpdate(const QVariantMap &parameters, const CallerContext &ctx) noexcept;
    utils::error::Result<api::types::v1::Repo>
    getConfiguredRepo(const std::string &alias) const noexcept;
    utils::error::Result<void> uninstallRequested(
      PackageTask &task, const api::types::v1::PackageManager1UninstallParameters &params) noexcept;

    utils::error::Result<void> setConfigurationImpl(const QVariantMap &parameters) noexcept;

    [[nodiscard]] static utils::error::Result<
      std::vector<api::types::v1::ContainerProcessStateInfo>>
    getAllRunningContainers() noexcept;
    static bool
    isRefBusy(const package::Reference &ref,
              const std::vector<api::types::v1::ContainerProcessStateInfo> &running) noexcept;
    // The caller already holds the running-container lock.
    utils::error::Result<bool> uninstallRefLocked(const package::Reference &ref,
                                                  std::optional<std::vector<std::string>> modules,
                                                  const LockedRunningContainers &running) noexcept;
    utils::error::Result<void> removeRef(const package::Reference &ref,
                                         const std::vector<std::string> &modules,
                                         repo::RemoveMode mode) noexcept;
    utils::error::Result<void>
    removeRef(const std::vector<api::types::v1::RepositoryCacheLayersItem> &items) noexcept;
    void removeCaches(const std::vector<api::types::v1::RepositoryCacheLayersItem> &items) noexcept;
    void deferredUninstall() noexcept;
    void scheduleDeferredUninstall() noexcept;
    utils::error::Result<void>
    Prune(std::vector<api::types::v1::PackageInfoV2> &removedInfo) noexcept;
    utils::error::Result<void>
    removeCache(const api::types::v1::RepositoryCacheLayersItem &item) noexcept;

    QVariantMap runActionOnTaskQueue(std::shared_ptr<Action> action, const CallerContext &ctx);

    // Local repository data is accessed only from tasks after startup. Search uses copied
    // repository configuration and request-local clients, without touching the local cache.
    std::unique_ptr<linglong::repo::OSTreeRepo> repo;
    // Accessed only on the main thread; updated after a successful configuration task.
    api::types::v1::RepoConfigV2 configuration;
    std::unique_ptr<linglong::runtime::ContainerBuilder> containerBuilder;
    PackageTaskQueue tasks;
    PackageTaskQueue m_search_queue;
    PackageTaskQueue m_init_run_context_queue;
    PackageTaskQueue downloadTasks;
    std::shared_ptr<DownloadQueue> downloads;

    std::atomic_bool deferredUninstallScheduled{ false };
    bool daemonModeInitialized{ false };
    bool m_peerMode{ false };
};

} // namespace linglong::service
