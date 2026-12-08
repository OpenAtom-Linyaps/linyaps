/*
 * SPDX-FileCopyrightText: 2022 - 2026 UnionTech Software Technology Co., Ltd.
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#include "package_manager.h"

#include "configure.h"
#include "linglong/api/types/helper.h"
#include "linglong/api/types/v1/Generators.hpp" // IWYU pragma: keep
#include "linglong/api/types/v1/PackageInfoV2.hpp"
#include "linglong/api/types/v1/PackageManager1PruneResult.hpp"
#include "linglong/api/types/v1/Repo.hpp"
#include "linglong/api/types/v1/RunContextConfig.hpp"
#include "linglong/api/types/v1/State.hpp"
#include "linglong/common/dir.h"
#include "linglong/common/error.h"
#include "linglong/common/serialize/json.h"
#include "linglong/common/strings.h"
#include "linglong/package/architecture.h"
#include "linglong/package/reference.h"
#include "linglong/package_manager/data_monitor.h"
#include "linglong/package_manager/dependency_snapshot.h"
#include "linglong/package_manager/layer_installation.h"
#include "linglong/package_manager/package_task.h"
#include "linglong/package_manager/package_update.h"
#include "linglong/package_manager/polkit_authority.h"
#include "linglong/package_manager/ref_installation.h"
#include "linglong/package_manager/uab_installation.h"
#include "linglong/repo/config.h"
#include "linglong/repo/layer_utils.h"
#include "linglong/repo/ostree_repo.h"
#include "linglong/runtime/container_builder.h"
#include "linglong/runtime/run_context.h"
#include "linglong/utils/cmd.h"
#include "linglong/utils/error/error.h"
#include "linglong/utils/file.h"
#include "linglong/utils/filelock.h"
#include "linglong/utils/finally/finally.h"
#include "linglong/utils/gettext.h"
#include "linglong/utils/hooks.h"
#include "linglong/utils/log/log.h"
#include "linglong/utils/namespace.h"
#include "linglong/utils/serialize/json.h"
#include "ocppi/runtime/RunOption.hpp"

#include <sys/sendfile.h>

#include <QDBusInterface>
#include <QDBusReply>
#include <QDBusUnixFileDescriptor>
#include <QMetaObject>
#include <QTimer>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <unordered_map>
#include <utility>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace linglong::service {

namespace {

template <typename T>
QVariantMap toDBusReply(const utils::error::Result<T> &x, std::string type = "display") noexcept
{
    Q_ASSERT(!x.has_value());

    return common::serialize::toQVariantMap(
      api::types::v1::CommonResult{ .code = x.error().code(),       // NOLINT
                                    .message = x.error().message(), // NOLINT
                                    .type = std::move(type) });
}

QVariantMap toDBusReply(utils::error::ErrorCode code,
                        const std::string &message,
                        const std::string &type = "display") noexcept
{
    return common::serialize::toQVariantMap(
      api::types::v1::CommonResult{ .code = static_cast<int>(code), // NOLINT
                                    .message = message,             // NOLINT
                                    .type = type });
}

void checkPolkitAuthorizationAsync(const std::string &actionId,
                                   const std::string &systemBusName,
                                   std::function<void(utils::error::Result<void>)> callback)
{
    PolkitAuthority::checkAuthorizationAsync(
      actionId,
      systemBusName,
      [callback = std::move(callback)](utils::error::Result<bool> authResult) {
          LINGLONG_TRACE("check polkit authorization");
          if (!authResult) {
              callback(LINGLONG_ERR(authResult));
              return;
          }

          if (!(*authResult)) {
              callback(LINGLONG_ERR("not authorized by polkit; check that an authentication agent "
                                    "is running and review journalctl -u polkit / PAM logs",
                                    utils::error::ErrorCode::PermissionDenied));
              return;
          }

          callback(LINGLONG_OK);
      });
}

using LayerItem = api::types::v1::RepositoryCacheLayersItem;

std::vector<std::string>
runningReferences(const std::vector<api::types::v1::ContainerProcessStateInfo> &containers)
{
    std::vector<std::string> refs;
    for (const auto &container : containers) {
        refs.push_back(container.app);
        refs.push_back(container.base);
        if (container.runtime) {
            refs.push_back(*container.runtime);
        }
        if (container.extensions) {
            refs.insert(refs.end(), container.extensions->begin(), container.extensions->end());
        }
    }
    return refs;
}

void reserveLayer(const LayerItem &item, std::vector<LayerItem> &reserved)
{
    if (std::none_of(reserved.begin(), reserved.end(), [&](const auto &reservedItem) {
            return repo::sameLayer(reservedItem, item);
        })) {
        reserved.emplace_back(item);
    }
}

void reserveRefLayers(repo::OSTreeRepo &repository,
                      const package::Reference &ref,
                      std::vector<LayerItem> &reserved)
{
    for (const auto &item : repository.queryLayers(repo::LayerQuery::all().reference(ref))) {
        reserveLayer(item, reserved);
    }
}

} // namespace

PackageManager::PackageManager(
  std::unique_ptr<linglong::repo::OSTreeRepo> repo,
  std::unique_ptr<linglong::runtime::ContainerBuilder> containerBuilder,
  QObject *parent)
    : QObject(parent)
    , repo(std::move(repo))
    , configuration(this->repo->getConfig())
    , containerBuilder(std::move(containerBuilder))
    , tasks(this)
    , m_search_queue(this)
    , m_init_run_context_queue(this)
    , downloadTasks(this, 8)
    , downloads(std::make_shared<DownloadQueue>())
{
}

PackageManager::~PackageManager()
{
    const std::array queues{ &downloadTasks, &tasks, &m_search_queue, &m_init_run_context_queue };
    for (auto *queue : queues) {
        queue->cancelAll();
    }

    // Jobs can still register continuations while stopping. Keep all queues alive until
    // their workers have returned.
    for (auto *queue : queues) {
        queue->wait();
    }
}

utils::error::Result<std::filesystem::path> PackageManager::copyToStaging(int sourceFD) noexcept
{
    LINGLONG_TRACE("copy package file to staging");

    const auto stagingDir = repo->getRepoDir() / "staging";
    auto ret = utils::ensureDirectory(stagingDir);
    if (!ret) {
        return LINGLONG_ERR("failed to create staging directory", ret);
    }

    auto pathTemplate = (stagingDir / "install-XXXXXX").string();
    const auto stagedFD = ::mkostemp(pathTemplate.data(), O_CLOEXEC);
    if (stagedFD == -1) {
        return LINGLONG_ERR(fmt::format("failed to create temporary file in {}: {}",
                                        stagingDir,
                                        common::error::errorString(errno)));
    }

    auto closeStagedFD = utils::finally::finally([stagedFD] {
        if (::close(stagedFD) == -1) {
            LogW("failed to close staged file: {}", common::error::errorString(errno));
        }
    });

    struct stat sourceStat{};
    if (::fstat(sourceFD, &sourceStat) == -1) {
        return LINGLONG_ERR(
          fmt::format("failed to stat source file: {}", common::error::errorString(errno)));
    }
    if (!S_ISREG(sourceStat.st_mode)) {
        return LINGLONG_ERR("source file descriptor is not a regular file");
    }

    off_t offset = 0;
    while (offset < sourceStat.st_size) {
        constexpr off_t maxCopySize = 1024 * 1024 * 1024;
        const auto copySize =
          static_cast<size_t>(std::min(sourceStat.st_size - offset, maxCopySize));
        const auto copied = ::sendfile(stagedFD, sourceFD, &offset, copySize);
        if (copied == -1 && errno == EINTR) {
            continue;
        }
        if (copied == -1) {
            return LINGLONG_ERR(
              fmt::format("failed to copy source file: {}", common::error::errorString(errno)));
        }
        if (copied == 0) {
            return LINGLONG_ERR("source file was truncated while being copied");
        }
    }

    return std::filesystem::path(pathTemplate);
}

utils::error::Result<void> PackageManager::cleanStaging() noexcept
{
    LINGLONG_TRACE("clean staging directory");

    const auto stagingDir = repo->getRepoDir() / "staging";
    std::error_code ec;
    std::filesystem::remove_all(stagingDir, ec);
    if (ec) {
        return LINGLONG_ERR(
          fmt::format("failed to remove staging directory {}: {}", stagingDir, ec.message()));
    }

    return LINGLONG_OK;
}

void PackageManager::initDaemonMode(bool peerMode) noexcept
{
    if (daemonModeInitialized) {
        return;
    }
    daemonModeInitialized = true;
    m_peerMode = peerMode;

    using namespace std::chrono_literals;
    auto deferredTimeOut = 3600s;
    auto *deferredTimeOutEnv = ::getenv("LINGLONG_DEFERRED_TIMEOUT");
    if (deferredTimeOutEnv != nullptr) {
        try {
            deferredTimeOut = std::stoi(deferredTimeOutEnv) * 1s;
        } catch (std::invalid_argument &e) {
            LogW("failed to parse LINGLONG_DEFERRED_TIMEOUT[{}]: {}", deferredTimeOutEnv, e.what());
        } catch (std::out_of_range &e) {
            LogW("failed to parse LINGLONG_DEFERRED_TIMEOUT[{}]: {}", deferredTimeOutEnv, e.what());
        }
    }

    LogD("deferredTimeOut: {}s", deferredTimeOut.count());

    auto *timer = new QTimer(this);
    timer->setInterval(deferredTimeOut);
    connect(timer, &QTimer::timeout, [this, timer] {
        this->scheduleDeferredUninstall();
        timer->start();
    });

    timer->start();
}

bool PackageManager::isRefBusy(
  const package::Reference &ref,
  const std::vector<api::types::v1::ContainerProcessStateInfo> &running) noexcept
{
    LINGLONG_TRACE(fmt::format("check if ref[{}] is used by some apps", ref.toString()));

    std::string refStr = ref.toString();
    return std::find_if(running.cbegin(),
                        running.cend(),
                        [&refStr](const api::types::v1::ContainerProcessStateInfo &info) {
                            if (info.app == refStr || info.base == refStr) {
                                return true;
                            }

                            if (info.runtime && *info.runtime == refStr) {
                                return true;
                            }

                            if (info.extensions) {
                                for (const auto &extension : *info.extensions) {
                                    if (extension == refStr) {
                                        return true;
                                    }
                                }
                            }

                            return false;
                        })
      != running.cend();
}

utils::error::Result<std::vector<api::types::v1::ContainerProcessStateInfo>>
PackageManager::getAllRunningContainers() noexcept
{
    LINGLONG_TRACE("get all running containers");

    std::error_code ec;
    auto user_iterator =
      std::filesystem::directory_iterator{ common::dir::containerInfoRootPath, ec };
    if (ec) {
        return LINGLONG_ERR(fmt::format("failed to list {}", common::dir::containerInfoRootPath),
                            ec);
    }

    std::vector<api::types::v1::ContainerProcessStateInfo> result;
    for (const auto &entry : user_iterator) {
        if (!entry.is_directory()) {
            continue;
        }

        auto process_iterator = std::filesystem::directory_iterator{ entry.path(), ec };
        if (ec) {
            return LINGLONG_ERR(fmt::format("failed to list {}", entry.path()), ec);
        }

        for (const auto &process_entry : process_iterator) {
            if (!process_entry.is_regular_file()) {
                continue;
            }

            auto pid = process_entry.path().filename().string();
            if (auto procDir = "/proc/" + pid; !std::filesystem::exists(procDir, ec)) {
                if (ec) {
                    return LINGLONG_ERR(fmt::format("failed to get state of {}", procDir), ec);
                }

                LogI("ignore {} because corresponding process is not found",
                     process_entry.path().c_str());
                continue;
            }

            auto content =
              utils::serialize::LoadJSONFile<api::types::v1::ContainerProcessStateInfo>(
                process_entry.path());
            if (!content) {
                return LINGLONG_ERR(
                  fmt::format("failed to load info from {}", process_entry.path()),
                  content);
            }

            result.emplace_back(std::move(content).value());
        }
    }

    return result;
}

utils::error::Result<PackageManager::LockedRunningContainers>
PackageManager::lockRunningContainers() noexcept
{
    LINGLONG_TRACE("lock running containers");
    auto lock = utils::filelock::FileLock::create(common::dir::repoLockPath,
                                                  utils::filelock::LockType::Write,
                                                  false);
    if (!lock) {
        return LINGLONG_ERR(lock);
    }
    auto locked = lock->lock(utils::filelock::LockType::Write);
    if (!locked) {
        return LINGLONG_ERR(locked);
    }
    auto running = getAllRunningContainers();
    if (!running) {
        return LINGLONG_ERR(running);
    }
    return LockedRunningContainers{
        .lock = std::move(*lock),
        .containers = std::move(*running),
    };
}

utils::error::Result<void>
PackageManager::importLayers(const package::Reference &ref,
                             const std::vector<repo::OSTreeRepo::LayerImport> &sources,
                             repo::LayerView *view) noexcept
{
    LINGLONG_TRACE("import package modules");

    for (const auto &source : sources) {
        auto info = source.directory.info();
        if (!info) {
            return LINGLONG_ERR(info);
        }

        auto sourceRef = package::Reference::fromPackageInfo(*info);
        if (!sourceRef || *sourceRef != ref) {
            return LINGLONG_ERR("imported modules must belong to the target reference");
        }
    }

    auto prepared = repo->importLayerDirs(sources, view, repo::AppVersionPolicy::ReplaceOthers);
    if (!prepared) {
        return LINGLONG_ERR(prepared);
    }
    return LINGLONG_OK;
}

DownloadQueue::Session
PackageManager::createDownloadSession(Task &task, std::vector<DownloadQueue::Request> requests)
{
    return downloads->createSession(task, std::move(requests));
}

utils::error::Result<void> PackageManager::installRef(Task &task,
                                                      const package::Reference &ref,
                                                      const std::vector<std::string> &modules,
                                                      DownloadQueue::Session &downloads) noexcept
{
    LINGLONG_TRACE("install and publish reference");

    repo::ModuleSources sources;
    const auto &requests = downloads.requests();
    for (const auto &request : requests) {
        if (request.source.reference == ref) {
            sources.emplace(request.module, request.source.repo);
        }
    }

    // Preparation stays synchronous. Only object acquisition is delegated to the pool.
    repo->setLayerDownloader(
      [&downloads, &requests](Task &,
                              const package::ReferenceWithRepo &source,
                              const std::string &module) -> utils::error::Result<repo::LayerItem> {
          LINGLONG_TRACE("acquire installation content from download pool");
          auto selected = std::find_if(requests.begin(), requests.end(), [&](const auto &request) {
              return request.source.reference == source.reference && request.module == module;
          });
          if (selected == requests.end()) {
              return LINGLONG_ERR(fmt::format("missing prepared download request for {}/{}",
                                              source.reference.toString(),
                                              module));
          }

          return downloads.download(*selected);
      });
    auto restore = utils::finally::finally([this] {
        repo->setLayerDownloader({});
    });

    repo::LayerView view;
    auto prepared = repo->prepareModules(task,
                                         ref,
                                         modules,
                                         sources,
                                         &view,
                                         repo::AppVersionPolicy::ReplaceOthers);
    if (!prepared) {
        return LINGLONG_ERR(prepared);
    }

    // The installed module refs now own the objects.
    for (const auto &layer : view) {
        auto removed = repo->releaseDownloadRef(layer.commit);
        if (!removed) {
            LogW("cannot release download ref: {}", removed.error());
        }
    }

    if (task.isTaskDone()) {
        return LINGLONG_ERR("task was cancelled", utils::error::ErrorCode::Canceled);
    }

    return publishRef(ref, view);
}

utils::error::Result<std::optional<package::Reference>> PackageManager::findCurrentAppRef(
  const std::string &id, const std::optional<std::string> &architecture) const noexcept
{
    LINGLONG_TRACE("find current application reference");

    const auto arch =
      architecture ? *architecture : package::Architecture::currentCPUArchitecture().toString();
    const auto items = repo->queryLayers(
      repo::LayerQuery::available().kind("app").primary().id(id).architecture(arch));
    // RepoCache returns newest first across channels for this ID and architecture.
    for (const auto &item : items) {
        auto ref = package::Reference::fromPackageInfo(item.info);
        if (!ref) {
            LogW("skipping invalid application reference: {}", ref.error());
            continue;
        }
        return std::optional{ std::move(*ref) };
    }
    return std::nullopt;
}

utils::error::Result<void> PackageManager::publishRef(const package::Reference &ref,
                                                      const repo::LayerView &view) noexcept
{
    LINGLONG_TRACE("publish application modules");

    if (view.empty() || !repo::isPrimaryModule(repo::moduleName(view.front()))) {
        return LINGLONG_ERR("installed view must start with the primary module");
    }
    if (view.front().info.kind != "app") {
        return LINGLONG_OK;
    }

    return repo->publishReference(ref);
}

void PackageManager::deferredUninstall() noexcept
{
    auto running = lockRunningContainers();
    if (!running) {
        LogE("failed to lock running containers: {}", running.error());
        return;
    }

    const auto busy = runningReferences(running->containers);
    // Old clients may still be using an on-disk view after upgrading.
    if (busy.empty() && !repo->getRepoDir().empty()) {
        std::error_code ec;
        std::filesystem::remove_all(repo->getRepoDir() / "merged", ec);
        if (ec) {
            LogW("Cannot remove legacy module directories: {}", ec.message());
        }
    }

    const auto uninstalled = repo->queryLayers(repo::LayerQuery::all().deleted(true));

    std::unordered_map<std::string, std::vector<api::types::v1::RepositoryCacheLayersItem>>
      uninstalledLayers;
    for (const auto &item : uninstalled) {
        auto ref = package::Reference::fromPackageInfo(item.info);
        if (!ref) {
            LogE("underlying storage was broken: {}\n{}",
                 ref.error(),
                 nlohmann::json(item.info).dump());
            continue;
        }

        auto [node, isNew] =
          uninstalledLayers.try_emplace(ref->toString(),
                                        std::vector<api::types::v1::RepositoryCacheLayersItem>{});
        node->second.push_back(item);
    }

    for (const auto &ref : busy) {
        uninstalledLayers.erase(ref);
    }

    for (const auto &layers : uninstalledLayers) {
        auto ret = removeRef(layers.second);
        if (!ret) {
            LogE("failed to remove lazy deleted reference {}: {}", layers.first, ret.error());
        }
    }
}

void PackageManager::scheduleDeferredUninstall() noexcept
{
    if (deferredUninstallScheduled.exchange(true)) {
        return;
    }
    auto task = tasks.addTask([this](Task &task) -> linglong::utils::error::Result<void> {
        LINGLONG_TRACE("package manager job");
        auto loaded = repo->reloadCache();
        if (!loaded) {
            deferredUninstallScheduled = false;
            return LINGLONG_ERR(loaded);
        }
        deferredUninstall();
        // Orphans have no owner to check against running containers. Release the container
        // lock before walking the repository, even when no deferred removals were pending.
        // Wait for each in-flight pull to publish its download ref before collecting objects.
        auto paused = downloads->pause();
        auto cleaned = repo->cleanOrphans();
        if (!cleaned) {
            LogW("failed to clean untracked repository content: {}", cleaned.error());
        }
        deferredUninstallScheduled = false;
        task.updateStateMessage("deferred uninstall");
        return LINGLONG_OK;
    });
    if (!task) {
        deferredUninstallScheduled = false;
        LogE("failed to schedule deferred uninstall: {}", task.error());
        return;
    }
    task->get().updateState(api::types::v1::State::Queued, "deferred uninstall");
}

auto PackageManager::getConfiguration() const noexcept -> QVariantMap
{
    if (!daemonModeInitialized) {
        return toDBusReply(utils::error::ErrorCode::Failed, "daemon mode not initialized");
    }
    return common::serialize::toQVariantMap(configuration);
}

void PackageManager::SetConfiguration(const QVariantMap &parameters) noexcept
{
    LogI("set configuration for package manager");
    if (!daemonModeInitialized) {
        sendErrorReply(QDBusError::Failed, "daemon mode not initialized");
        return;
    }

    const CallerContext ctx{ connection(), message() };
    setDelayedReply(true);
    if (!m_peerMode) {
        checkPolkitAuthorizationAsync(
          "org.deepin.linglong.PackageManager1.set-configuration",
          ctx.callerBusName().toStdString(),
          [this, parameters, ctx](utils::error::Result<void> authorized) {
              if (!authorized) {
                  ctx.connection.send(ctx.message.createErrorReply(
                    QDBusError::AccessDenied,
                    QString::fromStdString(authorized.error().message())));
                  return;
              }
              queueConfigurationUpdate(parameters, ctx);
          });
        return;
    }
    queueConfigurationUpdate(parameters, ctx);
}

void PackageManager::queueConfigurationUpdate(const QVariantMap &parameters,
                                              const CallerContext &ctx) noexcept
{
    auto queued =
      tasks.addTask([this, parameters, ctx](Task &task) -> linglong::utils::error::Result<void> {
          LINGLONG_TRACE("package manager job");
          auto updated = repo->reloadCache();
          if (updated) {
              updated = setConfigurationImpl(parameters);
          }
          const auto error =
            updated ? QString{} : QString::fromStdString(updated.error().message());
          const auto config = repo->getConfig();
          QMetaObject::invokeMethod(
            this,
            [this, ctx, config, error] {
                if (!error.isEmpty()) {
                    ctx.connection.send(ctx.message.createErrorReply(QDBusError::Failed, error));
                    return;
                }
                configuration = config;
                ctx.connection.send(ctx.message.createReply());
            },
            Qt::QueuedConnection);
          if (!updated) {
              return LINGLONG_ERR(updated);
          }
          task.updateStateMessage("configuration updated");
          return LINGLONG_OK;
      });
    if (!queued) {
        ctx.connection.send(
          ctx.message.createErrorReply(QDBusError::Failed,
                                       QString::fromStdString(queued.error().message())));
        return;
    }
    queued->get().updateState(api::types::v1::State::Queued, "waiting to update configuration");
}

utils::error::Result<api::types::v1::Repo>
PackageManager::getConfiguredRepo(const std::string &alias) const noexcept
{
    LINGLONG_TRACE("get repository from the main-thread configuration copy");
    const auto &repositories = configuration.repos;
    auto found = std::find_if(repositories.begin(), repositories.end(), [&](const auto &item) {
        return item.alias.value_or(item.name) == alias;
    });
    if (found == repositories.end()) {
        return LINGLONG_ERR("no repo found: " + alias);
    }
    return *found;
}

utils::error::Result<void>
PackageManager::setConfigurationImpl(const QVariantMap &parameters) noexcept
{
    LINGLONG_TRACE("set configuration");
    auto cfg = common::serialize::fromQVariantMap<api::types::v1::RepoConfigV2>(parameters);
    if (!cfg) {
        return LINGLONG_ERR(cfg);
    }

    const auto &cfgRef = *cfg;

    auto validated = repo::validateConfig(cfgRef);
    if (!validated) {
        return LINGLONG_ERR(validated);
    }

    const auto &curCfg = repo->getConfig();

    LogD("new config: {}", nlohmann::json(cfgRef).dump());
    LogD("cur config: {}", nlohmann::json(curCfg).dump());
    if (cfgRef == curCfg) {
        LogI("configuration not changed, ignore setting.");
        return LINGLONG_OK;
    }

    auto result = this->repo->setConfig(*cfg);
    if (!result) {
        return LINGLONG_ERR(result);
    }

    return LINGLONG_OK;
}

auto PackageManager::InstallFromFile(const QDBusUnixFileDescriptor &fd,
                                     const QString &fileType,
                                     const QVariantMap &options) noexcept -> QVariantMap
{
    if (!daemonModeInitialized) {
        return toDBusReply(utils::error::ErrorCode::Failed, "daemon mode not initialized");
    }

    if (!m_peerMode) {
        auto msg = message();
        auto conn = connection();
        setDelayedReply(true);

        CallerContext ctx{ conn, msg };

        checkPolkitAuthorizationAsync(
          "org.deepin.linglong.PackageManager1.install-from-file",
          msg.service().toStdString(),
          [this, fdDup = fd, fileType, options, ctx](utils::error::Result<void> authResult) {
              if (!authResult) {
                  ctx.connection.send(
                    ctx.message.createReply(toDBusReply(utils::error::ErrorCode::PermissionDenied,
                                                        authResult.error().message())));
                  return;
              }

              auto result = installFromFileImpl(fdDup, fileType, options, ctx);
              ctx.connection.send(ctx.message.createReply(result));
          });
        return {};
    }

    return installFromFileImpl(fd, fileType, options, CallerContext{ connection(), message() });
}

QVariantMap PackageManager::installFromFileImpl(const QDBusUnixFileDescriptor &fd,
                                                const QString &fileType,
                                                const QVariantMap &options,
                                                const CallerContext &ctx) noexcept
{
    if (!fd.isValid()) {
        return toDBusReply(utils::error::ErrorCode::Failed, "invalid file descriptor");
    }

    auto opts = common::serialize::fromQVariantMap<api::types::v1::CommonOptions>(options);
    if (!opts) {
        return toDBusReply(opts);
    }

    if (fileType == "layer") {
        auto action =
          std::make_shared<LayerInstallationAction>(fd.fileDescriptor(), *this, *repo, *opts);
        return runActionOnTaskQueue(action, ctx);
    }

    if (fileType == "uab") {
        auto action = UabInstallationAction::create(fd.fileDescriptor(), *this, *repo, *opts);
        return runActionOnTaskQueue(action, ctx);
    }

    auto msg = fmt::format("{} is unsupported fileType", fileType.toStdString());
    return toDBusReply(utils::error::ErrorCode::AppInstallUnsupportedFileFormat, msg);
}

auto PackageManager::Install(const QVariantMap &parameters) noexcept -> QVariantMap
{
    if (!daemonModeInitialized) {
        return toDBusReply(utils::error::ErrorCode::Failed, "daemon mode not initialized");
    }

    if (!m_peerMode) {
        auto msg = message();
        auto conn = connection();
        setDelayedReply(true);

        CallerContext ctx{ conn, msg };

        checkPolkitAuthorizationAsync(
          "org.deepin.linglong.PackageManager1.install",
          msg.service().toStdString(),
          [this, parameters, ctx](utils::error::Result<void> authResult) {
              if (!authResult) {
                  ctx.connection.send(
                    ctx.message.createReply(toDBusReply(utils::error::ErrorCode::PermissionDenied,
                                                        authResult.error().message())));
                  return;
              }

              auto result = installImpl(parameters, ctx);
              ctx.connection.send(ctx.message.createReply(result));
          });
        return {};
    }

    return installImpl(parameters, CallerContext{ connection(), message() });
}

QVariantMap PackageManager::installImpl(const QVariantMap &parameters,
                                        const CallerContext &ctx) noexcept
{
    auto paras =
      common::serialize::fromQVariantMap<api::types::v1::PackageManager1InstallParameters>(
        parameters);
    if (!paras) {
        return toDBusReply(utils::error::ErrorCode::AppInstallFailed, paras.error().message());
    }

    const auto &package = paras->package;
    auto fuzzyRef =
      package::FuzzyReference::create(package.channel, package.id, package.version, std::nullopt);
    if (!fuzzyRef) {
        return toDBusReply(utils::error::ErrorCode::AppInstallFailed, fuzzyRef.error().message());
    }

    // install binary module by default
    auto modules = package.modules.value_or(std::vector<std::string>{ "binary" });
    auto optionalModules = package.optionalModules.value_or(std::vector<std::string>{});

    LogI("install {} {} (optional: {}) from {}",
         fuzzyRef->toString(),
         common::strings::join(modules),
         common::strings::join(optionalModules),
         paras->repo.value_or("(all)"));

    auto action = RefInstallationAction::create(*fuzzyRef,
                                                modules,
                                                *this,
                                                *repo,
                                                paras->options,
                                                paras->repo,
                                                std::move(optionalModules),
                                                paras->downloadOnly.value_or(false));
    if (!action) {
        return toDBusReply(utils::error::ErrorCode::AppInstallFailed, "");
    }

    return runActionOnTaskQueue(action, ctx);
}

auto PackageManager::Uninstall(const QVariantMap &parameters) noexcept -> QVariantMap
{
    if (!daemonModeInitialized) {
        return toDBusReply(utils::error::ErrorCode::Failed, "daemon mode not initialized");
    }

    if (!m_peerMode) {
        auto msg = message();
        auto conn = connection();
        setDelayedReply(true);

        CallerContext ctx{ conn, msg };

        checkPolkitAuthorizationAsync(
          "org.deepin.linglong.PackageManager1.uninstall",
          msg.service().toStdString(),
          [this, parameters, ctx](utils::error::Result<void> authResult) {
              if (!authResult) {
                  ctx.connection.send(
                    ctx.message.createReply(toDBusReply(utils::error::ErrorCode::PermissionDenied,
                                                        authResult.error().message())));
                  return;
              }

              auto result = uninstallImpl(parameters, ctx);
              ctx.connection.send(ctx.message.createReply(result));
          });
        return {};
    }

    return uninstallImpl(parameters, CallerContext{ connection(), message() });
}

QVariantMap PackageManager::uninstallImpl(const QVariantMap &parameters,
                                          const CallerContext &ctx) noexcept
{
    auto paras =
      common::serialize::fromQVariantMap<api::types::v1::PackageManager1UninstallParameters>(
        parameters);
    if (!paras) {
        return toDBusReply(utils::error::ErrorCode::AppUninstallFailed, paras.error().message());
    }

    const auto request = paras->package.id;
    auto taskRet = tasks.addPackageTask(
      [this, params = std::move(*paras)](Task &taskRef) -> linglong::utils::error::Result<void> {
          LINGLONG_TRACE("package manager job");
          auto loaded = repo->reloadCache();
          if (!loaded) {
              return LINGLONG_ERR(loaded);
          }
          auto removed = uninstallRequested(dynamic_cast<PackageTask &>(taskRef), params);
          if (!removed) {
              return LINGLONG_ERR(removed);
          }
          return LINGLONG_OK;
      },
      ctx);
    if (!taskRet) {
        return toDBusReply(taskRet);
    }

    auto &taskRef = taskRet->get();
    taskRef.updateState(linglong::api::types::v1::State::Pending, "waiting to uninstall");
    return common::serialize::toQVariantMap(api::types::v1::PackageManager1PackageTaskResult{
      .taskObjectPath = taskRef.taskObjectPath(),
      .code = 0,
      .message = request + " is queued for uninstall",
    });
}

utils::error::Result<void> PackageManager::uninstallRequested(
  PackageTask &task, const api::types::v1::PackageManager1UninstallParameters &params) noexcept
{
    LINGLONG_TRACE("resolve uninstall request on the repository task queue");
    const auto candidate = repo->queryLayers(repo::LayerQuery::all()
                                               .deleted(false)
                                               .primary()
                                               .id(params.package.id)
                                               .channel(params.package.channel)
                                               .version(params.package.version)
                                               .architecture(params.package.arch));

    // Uninstall also needs to reach unfinished checkouts after an interrupted install.
    std::vector<package::Reference> refs;
    std::string mainKind;
    for (const auto &item : candidate) {
        auto ref = package::Reference::fromPackageInfo(item.info);
        if (!ref) {
            return LINGLONG_ERR(ref);
        }
        refs.push_back(std::move(*ref));
        mainKind = item.info.kind;
    }
    if (refs.empty()) {
        return LINGLONG_ERR("the package is not installed",
                            utils::error::ErrorCode::AppUninstallNotFoundFromLocal);
    }
    auto mainRef = repo::uniqueReference(refs);
    if (!mainRef) {
        return LINGLONG_ERR(mainRef);
    }
    if ((mainKind == "base" || mainKind == "runtime") && !params.options.force) {
        return LINGLONG_ERR("base or runtime package cannot be uninstalled",
                            utils::error::ErrorCode::AppUninstallBaseOrRuntime);
    }

    const auto module = params.package.packageManager1PackageModule.value_or("binary");
    return Uninstall(task, *mainRef, module, params.options.noAutoPrune.value_or(false));
}

utils::error::Result<void> PackageManager::Uninstall(PackageTask &taskContext,
                                                     const package::Reference &ref,
                                                     const std::string &module,
                                                     bool noAutoPrune) noexcept
{
    LINGLONG_TRACE(fmt::format("uninstall ref {} {}", ref.toString(), module));

    taskContext.updateState(api::types::v1::State::Processing,
                            fmt::format("Uninstalling {}", ref.toString()));

    std::vector<std::string> removedModules{ module };
    DependencySet previousDependencies;
    const auto mainModule = module == "binary" || module == "runtime";

    {
        auto running = lockRunningContainers();
        if (!running) {
            return LINGLONG_ERR(running);
        }
        if (isRefBusy(ref, running->containers)) {
            return LINGLONG_ERR("ref is busy", utils::error::ErrorCode::AppUninstallAppIsRunning);
        }

        auto item = repo->getLayerItem(ref, module);
        if (!item) {
            return LINGLONG_ERR(item);
        }

        if (mainModule) {
            // remove main module means remove all modules
            removedModules.clear();
            for (const auto &layer : repo->queryLayers(repo::LayerQuery::all().reference(ref))) {
                removedModules.push_back(layer.info.packageInfoV2Module);
            }
        }

        if (!noAutoPrune && mainModule && item->info.kind == "app" && repo::isAvailable(*item)) {
            previousDependencies = snapshotDependencies();
        }

        auto res = uninstallRefLocked(ref, removedModules, *running);
        if (!res) {
            return LINGLONG_ERR(res);
        }
        if (!*res) {
            return LINGLONG_ERR("reference is busy; removal deferred");
        }
    }

    if (!previousDependencies.empty()) {
        auto pruneRet = pruneUnusedDependencies(previousDependencies);
        if (!pruneRet) {
            LogE("failed to prune after uninstalling {}: {}", ref.toString(), pruneRet.error());
        }
    }

    taskContext.updateStateMessage(fmt::format("Uninstall {} {} success", ref.toString(), module));

    return LINGLONG_OK;
}

auto PackageManager::Update(const QVariantMap &parameters) noexcept -> QVariantMap
{
    if (!daemonModeInitialized) {
        return toDBusReply(utils::error::ErrorCode::Failed, "daemon mode not initialized");
    }

    if (!m_peerMode) {
        auto msg = message();
        auto conn = connection();
        setDelayedReply(true);

        CallerContext ctx{ conn, msg };

        checkPolkitAuthorizationAsync(
          "org.deepin.linglong.PackageManager1.update",
          msg.service().toStdString(),
          [this, parameters, ctx](utils::error::Result<void> authResult) {
              if (!authResult) {
                  ctx.connection.send(
                    ctx.message.createReply(toDBusReply(utils::error::ErrorCode::PermissionDenied,
                                                        authResult.error().message())));
                  return;
              }

              auto result = updateImpl(parameters, ctx);
              ctx.connection.send(ctx.message.createReply(result));
          });
        return {};
    }

    return updateImpl(parameters, CallerContext{ connection(), message() });
}

QVariantMap PackageManager::updateImpl(const QVariantMap &parameters,
                                       const CallerContext &ctx) noexcept
{
    auto paras =
      common::serialize::fromQVariantMap<api::types::v1::PackageManager1UpdateParameters>(
        parameters);
    if (!paras) {
        return toDBusReply(utils::error::ErrorCode::AppUpgradeFailed, paras.error().message());
    }

    auto action = PackageUpdateAction::create(paras->packages,
                                              paras->depsOnly,
                                              paras->noAutoPrune.value_or(false),
                                              *this,
                                              *repo,
                                              paras->downloadOnly.value_or(false));
    if (!action) {
        return toDBusReply(utils::error::ErrorCode::AppUpgradeFailed,
                           "failed to create update action");
    }

    return runActionOnTaskQueue(action, ctx);
}

utils::error::Result<bool> PackageManager::uninstallRef(const package::Reference &ref) noexcept
{
    LINGLONG_TRACE(fmt::format("uninstall ref {}", ref.toString()));
    auto running = lockRunningContainers();
    if (!running) {
        return LINGLONG_ERR(running);
    }
    return uninstallRefLocked(ref, std::nullopt, *running);
}

utils::error::Result<bool>
PackageManager::cleanupOtherAppVersions(const package::Reference &targetRef) noexcept
{
    LINGLONG_TRACE("clean up other application versions of " + targetRef.toString());

    // The install commit already selected the active version. Only collect retired layers.
    const auto layers = repo->queryLayers(repo::LayerQuery::all()
                                            .deleted(true)
                                            .kind("app")
                                            .primary()
                                            .id(targetRef.id)
                                            .architecture(targetRef.arch.toString()));

    std::vector<package::Reference> references;
    for (const auto &layer : layers) {
        auto ref = package::Reference::fromPackageInfo(layer.info);
        if (!ref) {
            LogW("cannot identify an old application version: {}", ref.error());
            continue;
        }
        if (*ref == targetRef
            || std::find(references.begin(), references.end(), *ref) != references.end()) {
            continue;
        }
        references.push_back(std::move(*ref));
    }

    for (const auto &ref : references) {
        auto removed = uninstallRef(ref);
        if (!removed) {
            LogW("failed to remove old version {} after installing {}: {}",
                 ref.toString(),
                 targetRef.toString(),
                 removed.error());
        }
    }
    return !references.empty();
}

utils::error::Result<bool>
PackageManager::uninstallRefLocked(const package::Reference &ref,
                                   std::optional<std::vector<std::string>> modules,
                                   const LockedRunningContainers &running) noexcept
{
    LINGLONG_TRACE(fmt::format("uninstall ref {}", ref.toString()));

    if (!modules) {
        modules = std::vector<std::string>{};
        for (const auto &item : this->repo->queryLayers(repo::LayerQuery::all().reference(ref))) {
            modules->push_back(item.info.packageInfoV2Module);
        }
    }

    if (modules->empty()) {
        return true;
    }
    LogD("uninstall ref {} modules: {}",
         ref.toString(),
         common::strings::join(modules.value(), ','));

    auto busy = isRefBusy(ref, running.containers);
    auto mode = busy ? repo::RemoveMode::Deferred : repo::RemoveMode::Immediate;
    auto res = removeRef(ref, *modules, mode);
    if (!res) {
        return LINGLONG_ERR(res);
    }
    if (busy) {
        return false;
    }
    // Keep invoking the post-uninstall hook once for each removed module.
    for (std::size_t index = 0; index < modules->size(); ++index) {
        auto res = executePostUninstallHooks(ref);
        if (!res) {
            LogW(fmt::format("failed to execute postUninstall hooks {}", ref.toString()));
        }
    }

    return true;
}

utils::error::Result<void> PackageManager::removeRef(const package::Reference &ref,
                                                     const std::vector<std::string> &modules,
                                                     repo::RemoveMode mode) noexcept
{
    LINGLONG_TRACE(fmt::format("remove ref {}", ref.toString()));

    auto removed = repo->remove(ref, modules, mode);
    if (!removed) {
        return LINGLONG_ERR(removed);
    }
    removeCaches(*removed);
    return LINGLONG_OK;
}

utils::error::Result<void> PackageManager::removeRef(const std::vector<LayerItem> &items) noexcept
{
    LINGLONG_TRACE("remove retained layers");

    auto removed = repo->remove(items);
    if (!removed) {
        return LINGLONG_ERR(removed);
    }
    removeCaches(*removed);
    return LINGLONG_OK;
}

void PackageManager::removeCaches(const std::vector<LayerItem> &items) noexcept
{
    for (const auto &item : items) {
        auto removed = removeCache(item);
        if (!removed) {
            LogW("failed to remove layer {} cache: {}", item.commit, removed.error());
        }
    }
}

auto PackageManager::Search(const QVariantMap &parameters) noexcept -> QVariantMap
{
    if (!daemonModeInitialized) {
        return toDBusReply(utils::error::ErrorCode::Failed, "daemon mode not initialized");
    }

    auto paras =
      common::serialize::fromQVariantMap<api::types::v1::PackageManager1SearchParameters>(
        parameters);
    if (!paras) {
        return toDBusReply(paras);
    }

    std::vector<api::types::v1::Repo> repositories;
    std::vector<std::string> missingRepositories;
    for (const auto &alias : paras->repos) {
        auto configured = getConfiguredRepo(alias);
        if (configured) {
            repositories.push_back(std::move(*configured));
        } else {
            missingRepositories.push_back(alias);
        }
    }

    const auto searchID = paras->id;
    auto task = m_search_queue.addPackageTask(
      [this,
       params = std::move(*paras),
       repositories = std::move(repositories),
       missingRepositories =
         std::move(missingRepositories)](Task &task) -> linglong::utils::error::Result<void> {
          LINGLONG_TRACE("package manager job");
          auto &packageTask = dynamic_cast<PackageTask &>(task);
          task.updateState(api::types::v1::State::Processing,
                           fmt::format("searching {}", params.id));
          std::map<std::string, std::vector<api::types::v1::PackageInfoV2>> pkgs;
          for (const auto &alias : missingRepositories) {
              task.sendMessage(fmt::format(_("repo {} not found"), alias));
          }
          for (const auto &remote : repositories) {
              const auto repoAlias = remote.alias.value_or(remote.name);
              task.updateStateMessage(fmt::format("searching {} from {}", params.id, repoAlias));
              auto pkgInfosRet = this->repo->searchRemote(params.id, remote);
              if (!pkgInfosRet) {
                  LogW("failed to search remote: {}", pkgInfosRet.error());
                  task.sendMessage(fmt::format(_("failed to search {} from {}: {}"),
                                               params.id,
                                               repoAlias,
                                               pkgInfosRet.error()));
                  continue;
              }

              if (pkgInfosRet->empty()) {
                  continue;
              }

              pkgs.emplace(repoAlias, std::move(*pkgInfosRet));
          }

          packageTask.setResult(
            common::serialize::toQVariantMap(api::types::v1::PackageManager1SearchResult{
              .packages = std::move(pkgs),
              .code = 0,
              .message = "",
              .type = "PackageManager1SearchResult",
            }));
          task.updateStateMessage("search completed");
          return LINGLONG_OK;
      },
      CallerContext{ connection(), message() });
    if (!task) {
        return toDBusReply(task);
    }

    auto &taskRef = task->get();
    taskRef.updateState(linglong::api::types::v1::State::Queued,
                        fmt::format("waiting to search {}", searchID));
    return common::serialize::toQVariantMap(api::types::v1::PackageManager1PackageTaskResult{
      .taskObjectPath = taskRef.taskObjectPath(),
      .code = 0,
      .message = fmt::format("{} is waiting to be searched", searchID),
    });
}

utils::error::Result<std::optional<package::ReferenceWithRepo>>
PackageManager::needToInstall(const std::string &refStr, const package::Architecture &parentArch)
{
    LINGLONG_TRACE("need to install ref " + refStr);

    auto fuzzyRef = package::FuzzyReference::parse(refStr);
    if (!fuzzyRef) {
        return LINGLONG_ERR(fuzzyRef);
    }

    const auto query = fuzzyRef->withFallbackArch(parentArch);
    auto local = this->repo->resolveLocal(query, repo::LocalResolvePolicy::Requirement);
    // if the component version is already installed, do nothing
    if (local) {
        return std::nullopt;
    }

    auto remote = this->repo->resolveRemoteRequirement(query);
    if (!remote) {
        return LINGLONG_ERR(remote);
    }

    return remote;
}

utils::error::Result<std::vector<std::string>>
PackageManager::selectInstallModules(const package::Reference &targetRef,
                                     const std::vector<std::string> &requestedModules,
                                     const repo::RemotePackages &candidates,
                                     const std::vector<std::string> &requiredModules)
{
    LINGLONG_TRACE("select modules to install");

    auto remoteModules = candidates.getReferenceModules(targetRef);
    auto installModules = std::vector<std::string>{};
    auto appendInstallModule = [&installModules](const std::string &module) {
        if (std::find(installModules.begin(), installModules.end(), module)
            == installModules.end()) {
            installModules.emplace_back(module);
        }
    };

    for (const auto &module : requestedModules) {
        auto local = repo->getLayerItem(targetRef, module);
        if (local) {
            appendInstallModule(local->info.packageInfoV2Module);
            continue;
        }

        const bool isMainModule = module == "binary" || module == "runtime";
        const auto selected = isMainModule
          ? (std::find(remoteModules.begin(), remoteModules.end(), "binary") != remoteModules.end()
               ? "binary"
               : "runtime")
          : module;
        if (std::find(remoteModules.begin(), remoteModules.end(), selected)
            != remoteModules.end()) {
            appendInstallModule(selected);
            continue;
        }

        if (std::find(requiredModules.begin(), requiredModules.end(), module)
            != requiredModules.end()) {
            return LINGLONG_ERR("requested module not found: " + module);
        }
    }

    return installModules;
}

utils::error::Result<std::optional<PackageManager::UpgradePlan>>
PackageManager::needToUpgrade(const package::FuzzyReference &fuzzyRef,
                              std::optional<package::Reference> &local,
                              bool installIfMissing)
{
    LINGLONG_TRACE(fmt::format("need to upgrade ref {}", fuzzyRef.toString()));

    if (!local) {
        auto res = this->repo->resolveLocal(fuzzyRef, repo::LocalResolvePolicy::Requirement);
        if (res) {
            local = std::move(res).value();
        }
    }

    if (!local && !installIfMissing) {
        return std::nullopt;
    }

    auto query = fuzzyRef;
    if (local) {
        if (query.channel && *query.channel != local->channel) {
            return LINGLONG_ERR("cannot switch channels during an update");
        }
        if (query.arch && *query.arch != local->arch) {
            return LINGLONG_ERR("cannot switch architectures during an update");
        }
        query.channel = local->channel;
        query.arch = local->arch;
    }
    auto candidates = repo->matchRemoteByPriority(query);
    if (!candidates) {
        return LINGLONG_ERR(candidates);
    }
    if (local && candidates->empty()) {
        return std::nullopt;
    }

    auto target = candidates->getLatestPackage();
    if (!target) {
        return LINGLONG_ERR(target);
    }

    auto remoteRef = package::Reference::fromPackageInfo(target->second.get());
    if (!remoteRef) {
        return LINGLONG_ERR(remoteRef);
    }

    std::vector<std::string> modules;
    if (!local) {
        modules = { "binary" };
    } else {
        if (remoteRef->version <= local->version) {
            return std::nullopt;
        }

        for (const auto &item : repo->getDefaultView(*local)) {
            modules.push_back(item.info.packageInfoV2Module);
        }
    }

    auto remoteModules = candidates->getReferenceModules(*remoteRef);
    if (remoteModules.empty()) {
        return LINGLONG_ERR(fmt::format("no modules found for {}", remoteRef->toString()),
                            utils::error::ErrorCode::AppUpgradeFailed);
    }

    auto installModules = selectInstallModules(*remoteRef, modules, *candidates, {});
    if (!installModules) {
        return LINGLONG_ERR(installModules);
    }
    if (installModules->empty()) {
        return LINGLONG_ERR("no modules found to upgrade",
                            utils::error::ErrorCode::AppUpgradeFailed);
    }

    auto sources = candidates->getReferenceSources(*remoteRef, *installModules);
    return UpgradePlan{ std::move(*remoteRef), std::move(*installModules), std::move(sources) };
}

auto PackageManager::Prune() noexcept -> QVariantMap
{
    if (!daemonModeInitialized) {
        return toDBusReply(utils::error::ErrorCode::Failed, "daemon mode not initialized");
    }

    if (!m_peerMode) {
        auto msg = message();
        auto conn = connection();
        setDelayedReply(true);

        checkPolkitAuthorizationAsync(
          "org.deepin.linglong.PackageManager1.prune",
          msg.service().toStdString(),
          [this, msg, conn](utils::error::Result<void> authResult) {
              if (!authResult) {
                  conn.send(msg.createReply(toDBusReply(utils::error::ErrorCode::PermissionDenied,
                                                        authResult.error().message())));
                  return;
              }

              auto result = pruneImpl(CallerContext{ conn, msg });
              conn.send(msg.createReply(result));
          });
        return {};
    }

    return pruneImpl(CallerContext{ connection(), message() });
}

QVariantMap PackageManager::pruneImpl(const CallerContext &ctx) noexcept
{
    auto task = tasks.addPackageTask(
      [this](Task &task) -> linglong::utils::error::Result<void> {
          LINGLONG_TRACE("package manager job");
          auto loaded = repo->reloadCache();
          if (!loaded) {
              return LINGLONG_ERR(loaded);
          }
          task.updateState(linglong::api::types::v1::State::Processing, "pruning");

          std::vector<api::types::v1::PackageInfoV2> pkgs;
          auto ret = Prune(pkgs);
          if (!ret.has_value()) {
              return LINGLONG_ERR(ret);
          }

          auto &packageTask = dynamic_cast<PackageTask &>(task);
          packageTask.setResult(
            common::serialize::toQVariantMap(api::types::v1::PackageManager1PruneResult{
              .packages = pkgs,
              .code = static_cast<int64_t>(utils::error::ErrorCode::Success),
              .message = "",
              .type = "PackageManager1PruneResult",
            }));
          task.updateStateMessage("prune");
          return LINGLONG_OK;
      },
      ctx);
    if (!task) {
        return toDBusReply(task);
    }

    auto &taskRef = task->get();
    taskRef.updateState(linglong::api::types::v1::State::Pending, "waiting to prune");
    return common::serialize::toQVariantMap(api::types::v1::PackageManager1PackageTaskResult{
      .taskObjectPath = taskRef.taskObjectPath(),
      .code = 0,
      .message = "prune task is pending",
    });
}

utils::error::Result<void>
PackageManager::Prune(std::vector<api::types::v1::PackageInfoV2> &removed) noexcept
{
    LINGLONG_TRACE("prune");
    auto paused = downloads->pause();
    auto running = lockRunningContainers();
    if (!running) {
        return LINGLONG_ERR(running);
    }
    const auto layerItems = repo->queryLayers(repo::LayerQuery::all());

    const auto keepApps = repo::selectDefaultApps(layerItems);

    std::unordered_map<package::Reference, repo::LayerView> target;
    std::vector<LayerItem> reserved;

    const auto dependencies = DependencySnapshot::dependenciesOf(layerItems, keepApps);
    for (const auto &layerItem : layerItems) {
        // Deferred removals can still be in use regardless of their layer state.
        const bool deleted = layerItem.deleted.value_or(false);
        if (!deleted && layerItem.state != repo::LayerState::Ready) {
            continue;
        }

        const auto &info = layerItem.info;
        auto ref = package::Reference::fromPackageInfo(info);
        if (!ref) {
            LogW("{}", ref.error());
            reserveLayer(layerItem, reserved);
            continue;
        }

        if (deleted) {
            if (isRefBusy(*ref, running->containers)) {
                reserveLayer(layerItem, reserved);
            }
            continue;
        }

        target[*ref].push_back(layerItem);
    }

    for (const auto &[ref, layers] : target) {
        const auto mainLayer = repo::findPrimaryModule(layers.begin(), layers.end());
        if (mainLayer == layers.end()) {
            continue;
        }
        if (keepApps.count(ref) || dependencies.count(ref)) {
            // all modules should be handled
            for (const auto &layer : layers) {
                reserveLayer(layer, reserved);
            }
            continue;
        }

        auto res = uninstallRefLocked(ref, std::nullopt, *running);
        if (!res) {
            LogW("{}", res.error());
            reserveRefLayers(*this->repo, ref, reserved);
            continue;
        }
        if (!*res) {
            reserveRefLayers(*this->repo, ref, reserved);
        }
        removed.emplace_back(mainLayer->info);
    }

    auto pruneRet = this->repo->clean(reserved);
    if (!pruneRet) {
        return LINGLONG_ERR(pruneRet);
    }
    return LINGLONG_OK;
}

PackageManager::DependencySet PackageManager::snapshotDependencies() const
{
    return DependencySnapshot::dependenciesOf(
      repo->queryLayers(repo::LayerQuery::available().primary()));
}

utils::error::Result<void>
PackageManager::pruneUnusedDependencies(const DependencySet &candidates) noexcept
{
    LINGLONG_TRACE("prune dependencies no longer in use");
    if (candidates.empty()) {
        return LINGLONG_OK;
    }

    const auto unused = DependencySnapshot::unusedDependencies(
      repo->queryLayers(repo::LayerQuery::available().primary()),
      candidates);
    if (unused.empty()) {
        return LINGLONG_OK;
    }

    auto running = lockRunningContainers();
    if (!running) {
        return LINGLONG_ERR(running);
    }
    for (const auto &ref : unused) {
        auto removed = uninstallRefLocked(ref, std::nullopt, *running);
        if (!removed) {
            LogW("failed to remove unused dependency {}: {}", ref.toString(), removed.error());
        }
    }
    // Object collection walks the entire repository. Leave it to periodic or explicit cleanup.
    return LINGLONG_OK;
}

utils::error::Result<void> PackageManager::pruneUnused() noexcept
{
    std::vector<api::types::v1::PackageInfoV2> removed;
    return Prune(removed);
}

auto PackageManager::InitRunContext(const QString &runContextCfg,
                                    const QString &containerID) noexcept -> QVariantMap
{
    if (!daemonModeInitialized) {
        return toDBusReply(utils::error::ErrorCode::Failed, "daemon mode not initialized");
    }

    auto task = m_init_run_context_queue.addPackageTask(
      [this, runContextCfg = runContextCfg.toStdString(), containerID = containerID.toStdString()](
        Task &task) -> linglong::utils::error::Result<void> {
          LINGLONG_TRACE("init run context");

          auto namespaceRet = utils::needRunInNamespace();
          if (!namespaceRet) {
              return LINGLONG_ERR(namespaceRet);
          }

          auto selfExe = utils::getSelfExe();
          if (!selfExe) {
              return LINGLONG_ERR(selfExe);
          }

          std::optional<utils::error::Error> err;
          if (*namespaceRet) {
              std::vector<std::string> args{ std::move(*selfExe),
                                             "--init-run",
                                             runContextCfg,
                                             "--id",
                                             containerID };
              std::vector<char *> argPointers;
              argPointers.reserve(args.size() + 1);
              for (auto &arg : args) {
                  argPointers.push_back(arg.data());
              }
              argPointers.push_back(nullptr);

              auto ret = utils::runInNamespace(static_cast<int>(args.size()), argPointers.data());
              if (!ret) {
                  err = std::move(ret).error();
              } else if (*ret != 0) {
                  err = LINGLONG_ERRV(fmt::format("init run context exited with code {}", *ret));
              }
          } else {
              auto ret =
                utils::Cmd(*selfExe).exec({ "--init-run", runContextCfg, "--id", containerID });
              if (!ret) {
                  err = std::move(ret).error();
              }
          }

          if (err) {
              return LINGLONG_ERR(std::move(*err));
          }

          task.updateStateMessage("InitRunContext succeed");
          return LINGLONG_OK;
      },
      CallerContext{ connection(), message() });
    if (!task) {
        return toDBusReply(task);
    }

    auto &taskRef = task->get();
    taskRef.updateState(linglong::api::types::v1::State::Pending, "InitRunContext");
    return common::serialize::toQVariantMap(api::types::v1::PackageManager1PackageTaskResult{
      .taskObjectPath = taskRef.taskObjectPath(),
      .code = 0,
      .message = "InitRunContext queued",
    });
}

utils::error::Result<void> PackageManager::removeCache(const LayerItem &item) noexcept
{
    LINGLONG_TRACE("remove the cache of " + item.commit);

    if (item.info.packageInfoV2Module != "binary" && item.info.packageInfoV2Module != "runtime") {
        return LINGLONG_OK;
    }

    const auto appCache = std::filesystem::path(LINGLONG_ROOT) / "cache" / item.commit;
    std::error_code ec;
    std::filesystem::remove_all(appCache, ec);
    if (ec) {
        LogD("failed to remove cache directory {}, retry after fixing permissions: {}",
             appCache,
             ec.message());

        auto ret = utils::makeDirectoryTreeRemovable(appCache);
        if (!ret) {
            return LINGLONG_ERR("failed to make cache directory removable", ret);
        }

        std::filesystem::remove_all(appCache, ec);
        if (ec) {
            return LINGLONG_ERR("failed to remove cache directory", ec);
        }
    }

    return LINGLONG_OK;
}

utils::error::Result<void> PackageManager::initRunContext(const std::string &runContextCfg,
                                                          const std::string &containerID) noexcept
{
    LINGLONG_TRACE("init run context");

    api::types::v1::RunContextConfig config;
    try {
        config = nlohmann::json::parse(runContextCfg);
    } catch (const std::exception &e) {
        return LINGLONG_ERR(fmt::format("failed to parse run context config: {}", e.what()));
    }

    runtime::RunContext ctx(*this->repo);
    auto ret = ctx.resolve(config);
    if (!ret) {
        return LINGLONG_ERR(ret);
    }

    const auto &expectedContainerID = ctx.getContainerId();
    if (expectedContainerID != containerID) {
        return LINGLONG_ERR("container id mismatch");
    }

    auto targetItem = ctx.getTargetPrimaryItem();
    if (!targetItem) {
        return LINGLONG_ERR("failed to get cached target item", targetItem);
    }

    auto appCache = common::dir::getContainerCacheDir(targetItem->commit, containerID);
    auto runContextConfigFile = appCache / ".config";
    std::error_code ec;
    if (std::filesystem::exists(runContextConfigFile, ec)) {
        return LINGLONG_OK;
    }

    auto container = this->containerBuilder->createInitContainer(
      ctx,
      runtime::CommonContainerOptions{ .containerCachePath = appCache });
    if (!container) {
        return LINGLONG_ERR(container);
    }

    ocppi::runtime::config::types::Process process{};
    process.cwd = "/";
    process.noNewPrivileges = true;
    process.args = std::vector<std::string>{ "/sbin/ldconfig" };

    ocppi::runtime::RunOption opt{};
    opt.GlobalOption::root = common::dir::getRuntimeDir() / "ll-box";
    auto result = (*container)->run(process, opt);
    if (!result) {
        return LINGLONG_ERR(result);
    }

    ret = utils::writeFile(runContextConfigFile, runContextCfg);
    if (!ret) {
        return LINGLONG_ERR(fmt::format("failed to write {}", runContextConfigFile), ret);
    }

    return LINGLONG_OK;
}

utils::error::Result<void>
PackageManager::executeInstallHooks(const std::filesystem::path &packageFile) noexcept
{
    LINGLONG_TRACE("execute install hooks for: " + packageFile.string());

    utils::InstallHookManager installHookManager;
    auto ret = installHookManager.parseInstallHooks();
    if (!ret) {
        return LINGLONG_ERR(ret);
    }

    ret = installHookManager.executeInstallHooks(packageFile);
    if (!ret) {
        return LINGLONG_ERR(ret);
    }

    return LINGLONG_OK;
}

utils::error::Result<void> PackageManager::executePostInstallHooks(
  const package::Reference &ref, const std::string &module) noexcept
{
    LINGLONG_TRACE("execute post install hooks for: " + ref.toString() + "/" + module);

    utils::InstallHookManager installHookManager;
    auto ret = installHookManager.parseInstallHooks();
    if (!ret) {
        return LINGLONG_ERR(ret);
    }

    auto dir = repo->getLayerDir(ref, module);
    if (!dir) {
        return LINGLONG_ERR(dir);
    }
    return installHookManager.executePostInstallHooks(ref.id, dir->path());
}

utils::error::Result<void>
PackageManager::executePostUninstallHooks(const package::Reference &ref) noexcept
{
    LINGLONG_TRACE("execute post uninstall hooks for: " + ref.toString());

    std::unique_ptr<utils::InstallHookManager> installHookManager =
      std::make_unique<utils::InstallHookManager>();
    auto ret = installHookManager->parseInstallHooks();
    if (!ret) {
        return LINGLONG_ERR(ret);
    }

    ret = installHookManager->executePostUninstallHooks(ref.id);
    if (!ret) {
        return LINGLONG_ERR(ret);
    }

    return LINGLONG_OK;
}

void PackageManager::enqueueDownloadJob(Task &task,
                                        std::vector<DownloadQueue::Request> requests,
                                        std::string message,
                                        std::string partialFailure)
{
    task.enqueueJob(downloadTasks,
                    [downloads = downloads,
                     requests = std::move(requests),
                     message = std::move(message),
                     partialFailure = std::move(partialFailure)](
                      Task &task) mutable -> utils::error::Result<void> {
                        LINGLONG_TRACE("download package resources");
                        task.updateState(api::types::v1::State::Processing, message);

                        DataMonitor monitor(dynamic_cast<PackageTask &>(task), [&message] {
                            return message;
                        });
                        auto session = downloads->createSession(task, std::move(requests));
                        auto acquired = session.download();
                        monitor.stop();
                        if (!acquired) {
                            using utils::error::ErrorCode;
                            const auto &error = acquired.error();
                            const auto code = static_cast<ErrorCode>(error.code());
                            if (partialFailure.empty() || code == ErrorCode::Canceled) {
                                return LINGLONG_ERR(acquired);
                            }
                            return LINGLONG_ERR(partialFailure + "\n" + error.message(), code);
                        }

                        if (!partialFailure.empty()) {
                            return LINGLONG_ERR(partialFailure,
                                                utils::error::ErrorCode::AppUpgradePartialFailed);
                        }

                        task.updateProgress(100, "Download complete");
                        return LINGLONG_OK;
                    });
}

QVariantMap PackageManager::runActionOnTaskQueue(std::shared_ptr<Action> action,
                                                 const CallerContext &ctx)
{
    // prepare runs on the main thread before the task is queued.
    auto prepared = action->prepare();
    if (!prepared) {
        return toDBusReply(prepared);
    }

    auto taskRet = tasks.addPackageTask(
      [this, action](Task &task) -> utils::error::Result<void> {
          LINGLONG_TRACE("execute package action");
          auto loaded = repo->reloadCache();
          if (!loaded) {
              return LINGLONG_ERR(loaded);
          }
          auto result = action->doAction(dynamic_cast<PackageTask &>(task));
          if (!result) {
              LogE("action {} failed: {}", action->getTaskName(), result.error());
              return LINGLONG_ERR(result);
          }
          LogI("action {} step completed: {}", action->getTaskName(), task.message());
          return LINGLONG_OK;
      },
      ctx);
    if (!taskRet) {
        return toDBusReply(taskRet);
    }

    auto &taskRef = taskRet->get();
    taskRef.updateState(linglong::api::types::v1::State::Pending, action->getTaskName());
    return common::serialize::toQVariantMap(api::types::v1::PackageManager1PackageTaskResult{
      .taskObjectPath = taskRef.taskObjectPath(),
      .code = 0,
      .message = action->getTaskName() + " is queued",
    });
}

} // namespace linglong::service
