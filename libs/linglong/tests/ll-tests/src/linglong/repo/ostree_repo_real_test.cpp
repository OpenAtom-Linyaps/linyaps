// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "../../common/tempdir.h"
#include "configure.h"
#include "linglong/adaptors/package_manager/package_manager1.h"
#include "linglong/api/types/v1/Generators.hpp"
#include "linglong/builder/linglong_builder.h"
#include "linglong/common/serialize/json.h"
#include "linglong/package/fuzzy_reference.h"
#include "linglong/package/layer_dir.h"
#include "linglong/package/layer_file.h"
#include "linglong/package/reference.h"
#include "linglong/package_manager/data_monitor.h"
#include "linglong/package_manager/download_queue.h"
#include "linglong/package_manager/package_manager.h"
#include "linglong/package_manager/package_task.h"
#include "linglong/package_manager/package_update.h"
#include "linglong/package_manager/ref_installation.h"
#include "linglong/package_manager/task.h"
#include "linglong/repo/http2.h"
#include "linglong/repo/layer_utils.h"
#include "linglong/repo/ostree_repo.h"
#include "linglong/runtime/container_builder.h"
#include "linglong/runtime/run_context.h"
#include "linglong/utils/file.h"
#include "linglong/utils/finally/finally.h"
#include "ocppi/cli/crun/Crun.hpp"

#include <glib.h>
#include <ostree.h>

#include <QCoreApplication>
#include <QDBusMetaType>
#include <QDBusPendingCall>
#include <QDBusServer>
#include <QDataStream>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <map>
#include <memory>
#include <optional>
#include <thread>

namespace linglong::repo::test {

namespace fs = std::filesystem;

namespace {

using linglong::api::types::v1::PackageInfoV2;
using linglong::api::types::v1::Repo;
using linglong::api::types::v1::RepoConfigV2;
using linglong::package::FuzzyReference;
using linglong::package::LayerDir;
using linglong::package::Reference;
using linglong::repo::OSTreeRepo;

// Reads the http2 option of a remote from the on-disk OSTree config file.
std::optional<bool> readRemoteHttp2(const fs::path &repoRoot,
                                    const std::string &remoteName) noexcept
{
    const auto configPath = repoRoot / "repo" / "config";
    g_autoptr(GKeyFile) keyFile = g_key_file_new();
    g_autoptr(GError) loadErr = nullptr;
    if (!g_key_file_load_from_file(keyFile, configPath.c_str(), G_KEY_FILE_NONE, &loadErr)) {
        return std::nullopt;
    }

    const auto group = "remote \"" + remoteName + "\"";
    g_autoptr(GError) keyErr = nullptr;
    const auto value = g_key_file_get_boolean(keyFile, group.c_str(), "http2", &keyErr);
    if (keyErr != nullptr) {
        return std::nullopt;
    }
    return static_cast<bool>(value);
}

// Overwrites the http2 option of a remote in the on-disk OSTree config to
// simulate an existing install that predates automatic http2 switching.
bool setRemoteHttp2(const fs::path &repoRoot, const std::string &remoteName, bool value) noexcept
{
    const auto configPath = repoRoot / "repo" / "config";
    g_autoptr(GKeyFile) keyFile = g_key_file_new();
    g_autoptr(GError) loadErr = nullptr;
    if (!g_key_file_load_from_file(keyFile, configPath.c_str(), G_KEY_FILE_NONE, &loadErr)) {
        return false;
    }

    const auto group = "remote \"" + remoteName + "\"";
    g_key_file_set_boolean(keyFile, group.c_str(), "http2", value ? TRUE : FALSE);
    gsize length = 0;
    g_autofree char *data = g_key_file_to_data(keyFile, &length, &loadErr);
    if (data == nullptr) {
        return false;
    }

    std::ofstream configStream{ configPath };
    configStream.write(data, static_cast<std::streamsize>(length));
    return configStream.good();
}

RepoConfigV2 makeRepoConfig()
{
    return RepoConfigV2{
        .defaultRepo = "stable",
        .repos = { Repo{ .name = "stable", .priority = 0, .url = "https://example.com/repo" } },
        .version = 2,
    };
}

class RealRepoTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        tempDir = std::make_unique<TempDir>();
        repoRoot = tempDir->path() / "repo-root";
        ASSERT_TRUE(fs::create_directories(repoRoot));

        auto created = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
        ASSERT_TRUE(created.has_value()) << created.error().message();
        repo = std::move(*created);

        appRef = importLayer(
          "com.example.app",
          "1.0.0",
          "app",
          "binary",
          { "files/usr/bin/hello", "files/share/applications/com.example.app.desktop" });
        ASSERT_TRUE(appRef.has_value()) << "failed to import app layer";
        runtimeRef = importLayer(
          "org.deepin.runtime",
          "23",
          "runtime",
          "binary",
          { "files/usr/lib/libruntime.so", "files/lib/systemd/user/org.deepin.runtime.service" });
        ASSERT_TRUE(runtimeRef.has_value()) << "failed to import runtime layer";
    }

    // Creates a layer directory on disk (info.json + files), commits it into
    // the real ostree repo, and returns the resulting local reference.
    std::optional<Reference> importLayer(const std::string &id,
                                         const std::string &version,
                                         const std::string &kind,
                                         const std::string &module,
                                         const std::vector<std::string> &relFiles)
    {
        std::error_code ec;
        auto layerDir = repoRoot / ("layersrc-" + id);
        fs::remove_all(layerDir, ec);
        ec.clear();
        for (const auto &rel : relFiles) {
            auto p = layerDir / rel;
            fs::create_directories(p.parent_path(), ec);
            if (ec) {
                ADD_FAILURE() << "create dirs failed: " << ec.message();
                return std::nullopt;
            }
            std::ofstream{ p } << "test content";
        }

        PackageInfoV2 info;
        info.id = id;
        info.version = version;
        info.kind = kind;
        info.channel = "stable";
        info.arch = { "x86_64" };
        info.packageInfoV2Module = module;
        nlohmann::json j = info;
        std::ofstream{ layerDir / "info.json" } << j.dump();

        LayerDir ld(layerDir);
        if (!ld.valid()) {
            ADD_FAILURE() << "layer dir should be valid";
            return std::nullopt;
        }
        auto imported = repo->importLayerDir(ld);
        if (!imported) {
            ADD_FAILURE() << imported.error().message();
            return std::nullopt;
        }

        auto ref = Reference::parse("stable:" + id + "/" + version + "/x86_64");
        if (!ref) {
            ADD_FAILURE() << ref.error().message();
            return std::nullopt;
        }
        return *ref;
    }

    std::vector<OSTreeRepo::LayerImport> moduleSources(const Reference &ref,
                                                       const std::vector<std::string> &modules,
                                                       const std::string &kind = "app")
    {
        std::vector<OSTreeRepo::LayerImport> sources;
        for (const auto &module : modules) {
            const auto source = repoRoot / ("batch-" + ref.id + "-" + module);
            fs::create_directories(source / "files");
            PackageInfoV2 info{};
            info.id = ref.id;
            info.version = ref.version.toString();
            info.channel = ref.channel;
            info.arch = { ref.arch.toString() };
            info.kind = kind;
            info.packageInfoV2Module = module;
            std::ofstream(source / "info.json") << nlohmann::json(info).dump();
            std::ofstream(source / "files" / module) << module;
            sources.push_back({ LayerDir(source), {} });
        }
        return sources;
    }

    static void expectRunnableModules(const OSTreeRepo &repository,
                                      const Reference &ref,
                                      size_t count)
    {
        auto layer = runtime::ResolvedLayer::create(ref, repository);
        ASSERT_TRUE(layer) << layer.error().message();
        EXPECT_EQ(layer->getFilesDirs().size(), count);
    }

    static void setAppCommand(const OSTreeRepo::LayerImport &primary)
    {
        auto info = primary.directory.info().value();
        info.command = std::vector<std::string>{ "run" };
        std::ofstream(primary.directory.path() / "info.json") << nlohmann::json(info);
    }

    void stageModules(const std::vector<OSTreeRepo::LayerImport> &sources)
    {
        fs::rename(repoRoot / "entries", repoRoot / "entries-saved");
        std::ofstream(repoRoot / "entries") << "interrupt signature export";
        EXPECT_FALSE(repo->importLayerDirs(sources));
        fs::remove(repoRoot / "entries");
        fs::rename(repoRoot / "entries-saved", repoRoot / "entries");
    }

    void openDownloadRepo()
    {
        const auto remoteRoot = tempDir->path() / "remote";
        ASSERT_TRUE(fs::create_directories(remoteRoot / "repos"));
        fs::create_directory_symlink(repoRoot / "repo", remoteRoot / "repos/stable");
        auto config = makeRepoConfig();
        config.repos.front().url = "file://" + remoteRoot.string();

        const auto downloadRoot = tempDir->path() / "download-root";
        ASSERT_TRUE(fs::create_directories(downloadRoot));
        auto created = OSTreeRepo::loadOrCreate(downloadRoot, config);
        ASSERT_TRUE(created) << created.error().message();
        repo = std::move(*created);
        repoRoot = downloadRoot;
    }

    void openAppDownloadRepo()
    {
        for (const auto &item : repo->getDefaultView(*appRef)) {
            const auto &info = item.info;
            setOstreeRef(info.channel + "/" + info.id + "/" + info.version + "/" + info.arch.front()
                           + "/" + info.packageInfoV2Module,
                         item.commit.c_str());
        }
        openDownloadRepo();
    }

    nlohmann::json readCache() const
    {
        std::ifstream input(repoRoot / "states.json");
        return nlohmann::json::parse(input);
    }

    void writeLegacyCache(nlohmann::json document, const std::string &version = "2") const
    {
        document["version"] = version;
        if (version == "1") {
            auto repositories = nlohmann::json::object();
            for (const auto &repository : document["config"]["repos"]) {
                repositories[repository.at("name").get<std::string>()] = repository.at("url");
            }
            document["config"]["version"] = 1;
            document["config"]["repos"] = std::move(repositories);
        }
        for (auto &layer : document["layers"]) {
            layer.erase("state");
            if (version == "1") {
                layer.erase("deleted");
            }
        }
        std::ofstream(repoRoot / "states.json") << document.dump();
    }

    void setOstreeRef(const std::string &spec, const char *commit = nullptr) const
    {
        g_autoptr(GError) error = nullptr;
        g_autoptr(GFile) path = g_file_new_for_path((repoRoot / "repo").c_str());
        g_autoptr(OstreeRepo) ostree = ostree_repo_new(path);
        ASSERT_TRUE(ostree_repo_open(ostree, nullptr, &error)) << error->message;

        g_autofree char *remote = nullptr;
        g_autofree char *ref = nullptr;
        ASSERT_TRUE(ostree_parse_refspec(spec.c_str(), &remote, &ref, &error)) << error->message;
        ASSERT_TRUE(ostree_repo_set_ref_immediate(ostree, remote, ref, commit, nullptr, &error))
          << error->message;
    }

    void setOstreeRef(const LayerItem &item, const char *commit = nullptr) const
    {
        const auto &info = item.info;
        setOstreeRef(item.repo + ":" + info.channel + "/" + info.id + "/" + info.version + "/"
                       + info.arch.front() + "/" + info.packageInfoV2Module,
                     commit);
    }

    std::string resolveOstreeRef(const std::string &spec) const
    {
        g_autoptr(GError) error = nullptr;
        g_autoptr(GFile) path = g_file_new_for_path((repoRoot / "repo").c_str());
        g_autoptr(OstreeRepo) ostree = ostree_repo_new(path);
        if (!ostree_repo_open(ostree, nullptr, &error)) {
            ADD_FAILURE() << error->message;
            return {};
        }
        g_autofree char *commit = nullptr;
        if (!ostree_repo_resolve_rev(ostree, spec.c_str(), TRUE, &commit, &error)) {
            ADD_FAILURE() << error->message;
            return {};
        }
        return commit ? commit : "";
    }

    std::string resolveOstreeRef(const LayerItem &item) const
    {
        const auto &info = item.info;
        return resolveOstreeRef(item.repo + ":" + info.channel + "/" + info.id + "/" + info.version
                                + "/" + info.arch.front() + "/" + info.packageInfoV2Module);
    }

    bool hasOstreeCommit(const std::string &commit) const
    {
        g_autoptr(GError) error = nullptr;
        g_autoptr(GFile) path = g_file_new_for_path((repoRoot / "repo").c_str());
        g_autoptr(OstreeRepo) ostree = ostree_repo_new(path);
        if (!ostree_repo_open(ostree, nullptr, &error)) {
            ADD_FAILURE() << error->message;
            return false;
        }

        gboolean exists = FALSE;
        if (!ostree_repo_has_object(ostree,
                                    OSTREE_OBJECT_TYPE_COMMIT,
                                    commit.c_str(),
                                    &exists,
                                    nullptr,
                                    &error)) {
            ADD_FAILURE() << error->message;
            return false;
        }
        return exists;
    }

    std::unique_ptr<TempDir> tempDir;
    fs::path repoRoot;
    std::unique_ptr<OSTreeRepo> repo;
    std::optional<Reference> appRef;
    std::optional<Reference> runtimeRef;
};

class ImportPackageManager : public service::PackageManager
{
public:
    ImportPackageManager(std::unique_ptr<OSTreeRepo> repo, fs::path lockPath)
        : PackageManager(std::move(repo), nullptr, nullptr)
        , lockPath(std::move(lockPath))
    {
    }

    std::vector<api::types::v1::ContainerProcessStateInfo> containers;
    bool failLock{ false };

protected:
    utils::error::Result<LockedRunningContainers> lockRunningContainers() noexcept override
    {
        LINGLONG_TRACE("lock test running containers");
        if (failLock) {
            return LINGLONG_ERR("cannot inspect running containers");
        }

        auto lock = utils::filelock::FileLock::create(lockPath, utils::filelock::LockType::Write);
        if (!lock) {
            return LINGLONG_ERR(lock);
        }
        auto locked = lock->lock(utils::filelock::LockType::Write);
        if (!locked) {
            return LINGLONG_ERR(locked);
        }

        return LockedRunningContainers{ std::move(*lock), containers };
    }

private:
    fs::path lockPath;
};

void operationOverPeer(service::PackageManager &manager,
                       const fs::path &socketPath,
                       const QString &method,
                       const QVariantMap &params,
                       QVariantMap &result)
{
    auto waitUntil = [](auto predicate) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!predicate() && std::chrono::steady_clock::now() < deadline) {
            QCoreApplication::processEvents();
            std::this_thread::yield();
        }
        return predicate();
    };

    manager.initDaemonMode(true);
    if (!manager.findChild<adaptors::package_manger::PackageManager1 *>()) {
        new adaptors::package_manger::PackageManager1(&manager);
    }
    QDBusServer server(QString::fromStdString("unix:path=" + socketPath.string()));
    ASSERT_TRUE(server.isConnected());
    const QString managerPath = "/org/deepin/linglong/PackageManager1";
    std::vector<QDBusConnection> connections;
    QObject::connect(&server, &QDBusServer::newConnection, [&](const auto &connection) {
        connections.push_back(connection);
        EXPECT_TRUE(connections.back().registerObject(managerPath,
                                                      &manager,
                                                      QDBusConnection::ExportAdaptors));
    });
    auto client = QDBusConnection::connectToPeer(server.address(), "pm-uninstall-test");
    ASSERT_TRUE(client.isConnected());
    auto disconnect = utils::finally::finally([] {
        QDBusConnection::disconnectFromPeer("pm-uninstall-test");
    });

    auto message = QDBusMessage::createMethodCall({},
                                                  managerPath,
                                                  "org.deepin.linglong.PackageManager1",
                                                  method);
    message.setArguments({ params });
    auto call = client.asyncCall(message, 5000);
    ASSERT_TRUE(waitUntil([&] {
        return call.isFinished();
    }));
    ASSERT_NE(call.reply().type(), QDBusMessage::ErrorMessage)
      << call.reply().errorMessage().toStdString();
    const auto response = qdbus_cast<QVariantMap>(call.reply().arguments().front());
    const auto taskPath = response.value("taskObjectPath").toString();
    ASSERT_FALSE(taskPath.isEmpty());
    ASSERT_FALSE(connections.empty());
    auto *task =
      qobject_cast<service::PackageTask *>(connections.front().objectRegisteredAt(taskPath));
    ASSERT_NE(task, nullptr);
    const auto finished =
      QObject::connect(task, &service::PackageTask::TaskFinished, [&](const auto &value) {
          result = value;
      });
    auto disconnectFinished = utils::finally::finally([&] {
        QObject::disconnect(finished);
    });
    task->Start();
    ASSERT_TRUE(waitUntil([&] {
        return !result.empty();
    }));
}

void uninstallOverPeer(service::PackageManager &manager,
                       const fs::path &socketPath,
                       const api::types::v1::PackageManager1UninstallParameters &params,
                       QVariantMap &result)
{
    operationOverPeer(manager,
                      socketPath,
                      "Uninstall",
                      common::serialize::toQVariantMap(params),
                      result);
}

class PlannedRemoteRepo : public OSTreeRepo
{
public:
    PlannedRemoteRepo(const fs::path &root, Repo remote, LayerItem layer)
        : OSTreeRepo(root)
        , remote(std::move(remote))
        , layer(std::move(layer))
    {
    }

    using OSTreeRepo::openExisting;

    int metadataFetches{ 0 };

    utils::error::Result<RemotePackages> matchRemoteByPriority(
      const FuzzyReference &, const std::optional<Repo> &) const noexcept override
    {
        RemotePackages candidates;
        candidates.addPackages(remote, { layer.info });
        return candidates;
    }

    utils::error::Result<RefMetaData> fetchRefMetaData(const package::ReferenceWithRepo &,
                                                       const std::string &,
                                                       bool) noexcept override
    {
        ++metadataFetches;
        return RefMetaData(layer.commit, nlohmann::json(layer.info).dump());
    }

private:
    Repo remote;
    LayerItem layer;
};

TEST_F(RealRepoTest, InstallRefRejectsMissingPreparedModuleWithoutResolvingNewMetadata)
{
    const auto binary = repo->getLayerItem(*runtimeRef).value();
    const auto view = repo->getDefaultView(*runtimeRef);
    const auto config = repo->getConfig();
    repo.reset();
    auto owner = std::make_unique<PlannedRemoteRepo>(repoRoot, config.repos.front(), binary);
    ASSERT_TRUE(owner->openExisting(config));
    auto *repository = owner.get();
    ImportPackageManager manager(std::move(owner), tempDir->path() / "running.lock");
    const std::vector<service::DownloadQueue::Request> requests{
        { repoRoot, { config.repos.front(), *runtimeRef }, "binary", binary.commit }
    };

    service::Task task;
    auto downloads = manager.createDownloadSession(task, requests);
    auto installed = manager.installRef(task, *runtimeRef, { "binary", "develop" }, downloads);
    ASSERT_FALSE(installed);
    EXPECT_THAT(installed.error().message(), testing::HasSubstr("develop"));
    EXPECT_EQ(repository->metadataFetches, 0);
    EXPECT_FALSE(repository->getLayerItem(*runtimeRef, "develop"));
    EXPECT_EQ(nlohmann::json(repository->getDefaultView(*runtimeRef)), nlohmann::json(view));
}

TEST_F(RealRepoTest, InstallRefReportsProgressThroughItsTask)
{
    const auto original = repo->getLayerItem(*runtimeRef).value();
    openDownloadRepo();
    const auto remote = repo->getConfig().repos.front();
    auto *repository = repo.get();
    ImportPackageManager manager(std::move(repo), tempDir->path() / "running.lock");
    const std::vector<service::DownloadQueue::Request> requests{
        { repoRoot, { remote, *runtimeRef }, "binary", original.commit, 100 }
    };
    service::PackageTask task;
    service::DataMonitor monitor(task, [] {
        return "Installing runtime";
    });
    auto downloads = manager.createDownloadSession(task, requests);

    auto installed = manager.installRef(task, *runtimeRef, { "binary" }, downloads);
    ASSERT_TRUE(installed) << installed.error().message();
    EXPECT_DOUBLE_EQ(task.percentage(), 99);
    EXPECT_FALSE(repository->getDefaultView(*runtimeRef).empty());
}

TEST_F(RealRepoTest, SequentialInstallRefsShareTheOperationsDownloadProgress)
{
    const auto otherRef =
      importLayer("org.example.base", "1.0.0", "runtime", "binary", { "files/usr/lib/libbase.so" });
    ASSERT_TRUE(otherRef);
    const auto runtime = repo->getLayerItem(*runtimeRef).value();
    const auto base = repo->getLayerItem(*otherRef).value();
    openDownloadRepo();
    const auto remote = repo->getConfig().repos.front();
    auto *repository = repo.get();
    ImportPackageManager manager(std::move(repo), tempDir->path() / "running.lock");
    service::PackageTask task;
    service::DataMonitor monitor(task, [] {
        return "Installing dependencies";
    });
    auto downloads = manager.createDownloadSession(
      task,
      { { repoRoot, { remote, *runtimeRef }, "binary", runtime.commit, 100 },
        { repoRoot, { remote, *otherRef }, "binary", base.commit, 200 } });

    auto installed = manager.installRef(task, *runtimeRef, { "binary" }, downloads);
    ASSERT_TRUE(installed) << installed.error().message();
    EXPECT_DOUBLE_EQ(task.percentage(), 33);
    EXPECT_FALSE(repository->getDefaultView(*runtimeRef).empty());
    EXPECT_FALSE(repository->getLayerItem(*otherRef));

    installed = manager.installRef(task, *otherRef, { "binary" }, downloads);
    ASSERT_TRUE(installed) << installed.error().message();
    EXPECT_DOUBLE_EQ(task.percentage(), 99);
    EXPECT_FALSE(repository->getDefaultView(*otherRef).empty());
}

TEST_F(RealRepoTest, DownloadOnlyKeepsObjectsUninstalledThenNormalInstallActivatesThem)
{
    int argc = 0;
    QCoreApplication application(argc, nullptr);
    auto original = repo->getLayerItem(*runtimeRef);
    ASSERT_TRUE(original);
    openDownloadRepo();
    auto config = repo->getConfig();
    repo.reset();
    auto consumer = std::make_unique<PlannedRemoteRepo>(repoRoot, config.repos.front(), *original);
    ASSERT_TRUE(consumer->openExisting(config));
    auto *installed = consumer.get();
    {
        ImportPackageManager manager(std::move(consumer), tempDir->path() / "running.lock");
        auto params = api::types::v1::PackageManager1InstallParameters{
            .downloadOnly = true,
            .options = {},
            .package = { .channel = runtimeRef->channel,
                         .id = runtimeRef->id,
                         .modules = std::vector<std::string>{ "binary" },
                         .version = runtimeRef->version.toString() }
        };
        QVariantMap result;
        operationOverPeer(manager,
                          tempDir->path() / "download.socket",
                          "Install",
                          common::serialize::toQVariantMap(params),
                          result);
        ASSERT_TRUE(result.contains("code"));
        ASSERT_EQ(result.value("code").toInt(), 0)
          << result.value("message").toString().toStdString();
        EXPECT_TRUE(installed->queryLayers(LayerQuery::all()).empty());
        EXPECT_TRUE(installed->getDefaultView(*runtimeRef).empty());
        EXPECT_FALSE(fs::exists(repoRoot / "layers" / original->commit));
        g_autoptr(GFile) path = g_file_new_for_path((repoRoot / "repo").c_str());
        g_autoptr(OstreeRepo) raw = ostree_repo_new(path);
        ASSERT_TRUE(ostree_repo_open(raw, nullptr, nullptr));
        gboolean exists = false;
        ASSERT_TRUE(ostree_repo_has_object(raw,
                                           OSTREE_OBJECT_TYPE_COMMIT,
                                           original->commit.c_str(),
                                           &exists,
                                           nullptr,
                                           nullptr));
        EXPECT_TRUE(exists);
        const auto pin = "local:linglong/downloads/" + original->commit;
        EXPECT_EQ(resolveOstreeRef(pin), original->commit);
        ASSERT_TRUE(installed->cleanOrphans());
        EXPECT_TRUE(hasOstreeCommit(original->commit));

        params.downloadOnly = false;
        params.options.skipInteraction = true;
        result.clear();
        operationOverPeer(manager,
                          tempDir->path() / "install.socket",
                          "Install",
                          common::serialize::toQVariantMap(params),
                          result);
        ASSERT_EQ(result.value("code").toInt(), 0)
          << result.value("message").toString().toStdString();
        auto layer = installed->getLayerItem(*runtimeRef);
        ASSERT_TRUE(layer);
        EXPECT_EQ(layer->commit, original->commit);
        EXPECT_TRUE(resolveOstreeRef(pin).empty());
        EXPECT_EQ(resolveOstreeRef(*layer), original->commit);
        EXPECT_TRUE(isAvailable(*layer));
        EXPECT_FALSE(installed->getDefaultView(*runtimeRef).empty());
    }
    // A checksum download must regain the regular module ref when installed, so recovery works.
    ASSERT_TRUE(fs::remove(repoRoot / "states.json"));
    auto recovered = OSTreeRepo::loadOrCreate(repoRoot, config);
    ASSERT_TRUE(recovered) << recovered.error().message();
    EXPECT_EQ((*recovered)->getLayerItem(*runtimeRef)->commit, original->commit);
}

TEST_F(RealRepoTest, DownloadJobReportsPartialFailureOnlyAfterAcquiringPreparedObjects)
{
    const auto runtime = repo->getLayerItem(*runtimeRef).value();
    openDownloadRepo();
    const auto remote = repo->getConfig().repos.front();
    auto *repository = repo.get();
    ImportPackageManager manager(std::move(repo), tempDir->path() / "running.lock");

    for (const bool validRequest : { false, true }) {
        SCOPED_TRACE(validRequest);
        service::PackageTask task;
        manager.enqueueDownloadJob(
          task,
          { { repoRoot, { remote, *runtimeRef }, "binary", validRequest ? runtime.commit : "" } },
          "Downloading updates",
          "Failed to prepare update downloads (1/2): other");
        ASSERT_TRUE(task.advance());
        task.runJob();
        EXPECT_FALSE(task.advance());
        const auto result = task.stateSnapshot();
        EXPECT_EQ(result.state, api::types::v1::State::Failed);
        EXPECT_THAT(result.message, testing::HasSubstr("(1/2): other"));
        if (validRequest) {
            EXPECT_EQ(result.code, utils::error::ErrorCode::AppUpgradePartialFailed);
        } else {
            EXPECT_EQ(result.code, utils::error::ErrorCode::Failed);
            EXPECT_THAT(result.message, testing::HasSubstr(runtimeRef->toString() + "/binary"));
            EXPECT_THAT(result.message, testing::HasSubstr("download commit is missing"));
        }
        EXPECT_EQ(hasOstreeCommit(runtime.commit), validRequest);
        EXPECT_FALSE(repository->getLayerItem(*runtimeRef));
    }
}

TEST_F(RealRepoTest, OrphanCleanupBetweenDownloadsPreservesTheWholeBatchAcrossRecovery)
{
    const auto app = repo->getLayerItem(*appRef).value();
    const auto runtime = repo->getLayerItem(*runtimeRef).value();
    openDownloadRepo();
    const auto config = repo->getConfig();
    const auto remote = config.repos.front();
    using Queue = service::DownloadQueue;
    Queue queue(1, [&](service::Task &task, const Queue::Request &request) {
        if (request.commit == runtime.commit) {
            EXPECT_TRUE(hasOstreeCommit(app.commit));
            EXPECT_TRUE(repo->cleanOrphans());
            EXPECT_TRUE(hasOstreeCommit(app.commit));
        }
        return OSTreeRepo::downloadLayer(request.root,
                                         task,
                                         request.source,
                                         request.module,
                                         request.commit);
    });
    service::Task task;
    auto result = queue.download(task,
                                 std::vector<Queue::Request>{
                                   { repoRoot, { remote, *appRef }, "binary", app.commit },
                                   { repoRoot, { remote, *runtimeRef }, "binary", runtime.commit },
                                 });
    ASSERT_TRUE(result) << result.error().message();
    ASSERT_EQ(result->size(), 2U);

    repo.reset();
    ASSERT_TRUE(fs::remove(repoRoot / "states.json"));
    auto recovered = OSTreeRepo::loadOrCreate(repoRoot, config);
    ASSERT_TRUE(recovered) << recovered.error().message();
    EXPECT_TRUE((*recovered)->queryLayers(LayerQuery::all()).empty());
    ASSERT_TRUE((*recovered)->cleanOrphans());
    for (const auto &layer : *result) {
        EXPECT_TRUE(hasOstreeCommit(layer.commit));
        EXPECT_EQ(resolveOstreeRef("local:linglong/downloads/" + layer.commit), layer.commit);
        EXPECT_FALSE(fs::exists(repoRoot / "layers" / layer.commit));
    }
}

TEST_F(RealRepoTest, ExplicitPruneClearsDownloadCacheEvenWithActiveSubscribers)
{
    const auto app = repo->getLayerItem(*appRef).value();
    const auto runtime = repo->getLayerItem(*runtimeRef).value();
    openDownloadRepo();
    const auto remote = repo->getConfig().repos.front();
    ImportPackageManager manager(std::move(repo), tempDir->path() / "running.lock");
    service::Task completed;
    auto first =
      manager.createDownloadSession(completed,
                                    { { repoRoot, { remote, *appRef }, "binary", app.commit } });
    ASSERT_TRUE(first.download());

    // Prune before the subscriber releases its result. Only physical pulls must finish.
    const service::DownloadQueue::Request runtimeRequest{ repoRoot,
                                                          { remote, *runtimeRef },
                                                          "binary",
                                                          runtime.commit,
                                                          1 };
    service::PackageTask active;
    bool pruned = false;
    QObject::connect(&active,
                     &service::PackageTask::DataProgressChanged,
                     [&](qulonglong, qulonglong received) {
                         if (!received || pruned) {
                             return;
                         }
                         ASSERT_TRUE(manager.pruneUnused());
                         pruned = true;
                     });
    auto second = manager.createDownloadSession(active, { runtimeRequest });
    auto result = second.download();
    ASSERT_TRUE(result) << result.error().message();
    ASSERT_TRUE(pruned);
    for (const auto &commit : { app.commit, runtime.commit }) {
        EXPECT_TRUE(resolveOstreeRef("local:linglong/downloads/" + commit).empty());
        EXPECT_FALSE(hasOstreeCommit(commit));
    }

    auto retry = manager.createDownloadSession(completed, { runtimeRequest });
    ASSERT_TRUE(retry.download());
    EXPECT_EQ(resolveOstreeRef("local:linglong/downloads/" + runtime.commit), runtime.commit);
    EXPECT_TRUE(hasOstreeCommit(runtime.commit));
}

TEST_F(RealRepoTest, InstallReleasesDownloadRefWhileAnotherSubscriberIsActive)
{
    const auto runtime = repo->getLayerItem(*runtimeRef).value();
    openDownloadRepo();
    const service::DownloadQueue::Request request{ repoRoot,
                                                   { repo->getConfig().repos.front(), *runtimeRef },
                                                   "binary",
                                                   runtime.commit,
                                                   1 };
    auto *repository = repo.get();
    ImportPackageManager manager(std::move(repo), tempDir->path() / "running.lock");
    service::PackageTask active;
    bool installed = false;
    QObject::connect(&active,
                     &service::PackageTask::DataProgressChanged,
                     [&](qulonglong, qulonglong received) {
                         if (!received || installed) {
                             return;
                         }
                         service::Task install;
                         auto shared = manager.createDownloadSession(install, { request });
                         ASSERT_TRUE(
                           manager.installRef(install, *runtimeRef, { "binary" }, shared));
                         installed = true;
                     });
    auto downloads = manager.createDownloadSession(active, { request });
    ASSERT_TRUE(downloads.download());
    ASSERT_TRUE(installed);
    EXPECT_TRUE(resolveOstreeRef("local:linglong/downloads/" + runtime.commit).empty());
    auto layer = repository->getLayerItem(*runtimeRef);
    ASSERT_TRUE(layer);
    EXPECT_EQ(resolveOstreeRef(*layer), runtime.commit);
    EXPECT_TRUE(hasOstreeCommit(runtime.commit));
}

TEST_F(RealRepoTest, InvalidDownloadDoesNotPublishAPin)
{
    const auto app = repo->getLayerItem(*appRef).value();
    openDownloadRepo();
    service::Task task;
    service::DownloadQueue queue(1);
    const auto remote = repo->getConfig().repos.front();
    auto result = queue.download(
      task,
      service::DownloadQueue::Request{ repoRoot, { remote, *appRef }, "develop", app.commit });
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(), testing::HasSubstr(appRef->toString() + "/develop"));
    EXPECT_THAT(result.error().message(), testing::HasSubstr("downloaded metadata does not match"));
    EXPECT_TRUE(resolveOstreeRef("local:linglong/downloads/" + app.commit).empty());
    ASSERT_TRUE(repo->cleanOrphans());
    EXPECT_FALSE(hasOstreeCommit(app.commit));
}

TEST_F(RealRepoTest, DownloadFailsIfThePinCannotBePublished)
{
    const auto app = repo->getLayerItem(*appRef).value();
    openDownloadRepo();
    const auto remote = repo->getConfig().repos.front();
    const auto parent = repoRoot / "repo/refs/remotes/local/linglong";
    fs::create_directories(parent);
    ASSERT_TRUE(std::ofstream(parent / "downloads") << "block the pin directory");
    service::Task task;
    service::DownloadQueue queue(1);
    const service::DownloadQueue::Request request{ repoRoot,
                                                   { remote, *appRef },
                                                   "binary",
                                                   app.commit };
    auto failed = queue.download(task, request);
    ASSERT_FALSE(failed);
    EXPECT_THAT(failed.error().message(), testing::HasSubstr("cannot retain downloaded commit"));
    ASSERT_TRUE(fs::remove(parent / "downloads"));
    ASSERT_TRUE(queue.download(task, request));
    EXPECT_EQ(resolveOstreeRef("local:linglong/downloads/" + app.commit), app.commit);
}

TEST_F(RealRepoTest, ConcurrentObjectDownloadsDoNotRegisterOrCheckoutLayers)
{
    const auto app = repo->getLayerItem(*appRef).value();
    const auto runtime = repo->getLayerItem(*runtimeRef).value();
    openDownloadRepo();
    const auto remote = repo->getConfig().repos.front();
    service::DownloadQueue queue(2);
    service::Task appTask;
    service::Task runtimeTask;
    std::promise<void> release;
    auto gate = release.get_future().share();
    auto first = std::async(std::launch::async, [&] {
        gate.wait();
        return queue.download(
          appTask,
          service::DownloadQueue::Request{ repoRoot, { remote, *appRef }, "binary", app.commit });
    });
    auto second = std::async(std::launch::async, [&] {
        gate.wait();
        return queue.download(runtimeTask,
                              service::DownloadQueue::Request{ repoRoot,
                                                               { remote, *runtimeRef },
                                                               "binary",
                                                               runtime.commit });
    });
    release.set_value();
    auto appResult = first.get();
    auto runtimeResult = second.get();
    ASSERT_TRUE(appResult) << appResult.error().message();
    ASSERT_TRUE(runtimeResult) << runtimeResult.error().message();
    EXPECT_EQ(appResult->commit, app.commit);
    EXPECT_EQ(runtimeResult->commit, runtime.commit);
    EXPECT_TRUE(repo->queryLayers(LayerQuery::all()).empty());
    EXPECT_FALSE(fs::exists(repoRoot / "layers" / app.commit));
    EXPECT_FALSE(fs::exists(repoRoot / "layers" / runtime.commit));
}

TEST_F(RealRepoTest, DownloadOnlyAlreadyInstalledContentSucceedsWithoutChangingItsView)
{
    int argc = 0;
    QCoreApplication application(argc, nullptr);
    const auto host = package::Architecture::currentCPUArchitecture().toString();
    const auto native = Reference::parse("stable:org.example.Runtime/1.0.0/" + host).value();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(native, { "binary" }, "runtime")));
    const auto before = repo->getDefaultView(native);
    ASSERT_FALSE(before.empty());
    auto *installed = repo.get();
    ImportPackageManager manager(std::move(repo), tempDir->path() / "running.lock");
    const auto params = api::types::v1::PackageManager1InstallParameters{
        .downloadOnly = true,
        .options = {},
        .package = { .channel = native.channel,
                     .id = native.id,
                     .modules = std::vector<std::string>{ "binary" },
                     .version = native.version.toString() }
    };
    QVariantMap result;
    operationOverPeer(manager,
                      tempDir->path() / "download.socket",
                      "Install",
                      common::serialize::toQVariantMap(params),
                      result);
    ASSERT_EQ(result.value("code").toInt(), 0) << result.value("message").toString().toStdString();
    EXPECT_EQ(nlohmann::json(installed->getDefaultView(native)), nlohmann::json(before));
}

TEST_F(RealRepoTest, UninstallRequestRemovesEveryCommitOfTheSelectedReference)
{
    int argc = 0;
    QCoreApplication app(argc, nullptr);
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "develop" })));
    ASSERT_TRUE(repo->publishReference(*appRef));
    const auto oldPrimary = repo->getLayerItem(*appRef).value();
    LayerView replacement;
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "binary" }), &replacement));
    const auto newPrimary =
      std::find_if(replacement.begin(), replacement.end(), [](const auto &item) {
          return item.info.packageInfoV2Module == "binary";
      });
    ASSERT_NE(newPrimary, replacement.end());
    EXPECT_NE(newPrimary->commit, oldPrimary.commit);
    const auto layers = repo->queryLayers(LayerQuery::all().reference(*appRef));
    ASSERT_EQ(layers.size(), 3);
    EXPECT_EQ(repo->getLayerItem(*appRef)->commit, newPrimary->commit);
    auto *repository = repo.get();
    ImportPackageManager manager(std::move(repo), repoRoot / "running.lock");

    QVariantMap result;
    uninstallOverPeer(manager,
                      tempDir->path() / "bus",
                      { .options = { .noAutoPrune = true },
                        .package = { .id = appRef->id, .version = appRef->version.toString() } },
                      result);
    ASSERT_FALSE(result.empty());
    EXPECT_EQ(result.value("code").toInt(), static_cast<int>(utils::error::ErrorCode::Success))
      << result.value("message").toString().toStdString();
    EXPECT_TRUE(repository->queryLayers(LayerQuery::all().reference(*appRef)).empty());
    for (const auto &item : layers) {
        EXPECT_FALSE(fs::exists(repoRoot / "layers" / item.commit));
        EXPECT_TRUE(resolveOstreeRef(item).empty());
    }
    EXPECT_FALSE(repository->queryLayers(LayerQuery::all().reference(*runtimeRef)).empty());
}

TEST_F(RealRepoTest, UninstallAmbiguityListsEachReferenceOnceDespiteMultipleCommits)
{
    int argc = 0;
    QCoreApplication app(argc, nullptr);
    const auto newer = Reference::parse("stable:org.deepin.runtime/24/x86_64").value();
    for (const auto &ref : { *runtimeRef, newer }) {
        SCOPED_TRACE(ref.toString());
        if (ref == newer) {
            ASSERT_TRUE(repo->importLayerDirs(moduleSources(ref, { "binary" }, "runtime")));
        }
        ASSERT_TRUE(repo->publishReference(ref));
        auto sources = moduleSources(ref, { "binary" }, "runtime");
        std::ofstream(sources.front().directory.path() / "files/replacement") << ref.toString();
        ASSERT_TRUE(repo->importLayerDirs(sources));
        ASSERT_EQ(repo->queryLayers(LayerQuery::all().reference(ref)).size(), 2);
    }
    const auto olderItems = repo->queryLayers(LayerQuery::all().reference(*runtimeRef));
    const auto newerItems = repo->queryLayers(LayerQuery::all().reference(newer));
    auto *repository = repo.get();
    ImportPackageManager manager(std::move(repo), repoRoot / "running.lock");

    QVariantMap result;
    uninstallOverPeer(
      manager,
      tempDir->path() / "bus",
      { .options = { .force = true, .noAutoPrune = true }, .package = { .id = runtimeRef->id } },
      result);
    ASSERT_FALSE(result.empty());
    EXPECT_EQ(result.value("code").toInt(),
              static_cast<int>(utils::error::ErrorCode::AmbiguousReference));
    const auto message = result.value("message").toString().toStdString();
    for (const auto &ref : { *runtimeRef, newer }) {
        const auto name = ref.toString();
        EXPECT_NE(message.find(name), std::string::npos);
        EXPECT_EQ(message.find(name), message.rfind(name));
    }
    EXPECT_EQ(repository->queryLayers(LayerQuery::all().reference(*runtimeRef)).size(),
              olderItems.size());
    EXPECT_EQ(repository->queryLayers(LayerQuery::all().reference(newer)).size(),
              newerItems.size());
}

TEST_F(RealRepoTest, PackageManagerReimportsWhileKeepingBusyContentUntilUsersExit)
{
    const auto original = repo->getLayerItem(*appRef).value();
    ASSERT_TRUE(repo->remove(*appRef, { "binary" }, RemoveMode::Deferred));
    auto sources = moduleSources(*appRef, { "binary" });
    auto *repository = repo.get();
    const auto lockPath = repoRoot / "running.lock";
    ImportPackageManager manager(std::move(repo), lockPath);

    // The reference can be used as the application or any kind of dependency.
    for (const auto &role : { "app", "base", "runtime", "extension" }) {
        SCOPED_TRACE(role);
        api::types::v1::ContainerProcessStateInfo container;
        if (std::string(role) == "app") {
            container.app = appRef->toString();
        } else if (std::string(role) == "base") {
            container.base = appRef->toString();
        } else if (std::string(role) == "runtime") {
            container.runtime = appRef->toString();
        } else {
            container.extensions = std::vector<std::string>{ appRef->toString() };
        }
        manager.containers = { container };

        ASSERT_TRUE(manager.importLayers(*appRef, sources));
        EXPECT_TRUE(isAvailable(*repository->getLayerItem(*appRef)));
        EXPECT_TRUE(fs::exists(repoRoot / "layers" / original.commit));
    }

    manager.containers.clear();
    ASSERT_TRUE(repository->remove(original));
    EXPECT_TRUE(isAvailable(*repository->getLayerItem(*appRef)));
    EXPECT_FALSE(fs::exists(repoRoot / "layers" / original.commit));

    // The import releases its lock before the caller can switch application versions.
    EXPECT_TRUE(utils::filelock::FileLock::create(lockPath, utils::filelock::LockType::Write));
}

TEST_F(RealRepoTest, PackageManagerAllowsNewModulesOnBusyReferences)
{
    ASSERT_TRUE(repo->publishReference(*appRef));
    const auto original = repo->getLayerItem(*appRef).value();
    auto sources = moduleSources(*appRef, { "develop" });
    auto *repository = repo.get();
    ImportPackageManager manager(std::move(repo), repoRoot / "running.lock");
    manager.containers = { { .app = appRef->toString() } };

    ASSERT_TRUE(manager.importLayers(*appRef, sources));
    EXPECT_EQ(repository->getLayerItem(*appRef)->commit, original.commit);
    EXPECT_TRUE(fs::exists(repoRoot / "layers" / original.commit));
    EXPECT_TRUE(isAvailable(*repository->getLayerItem(*appRef, "develop")));
}

TEST_F(RealRepoTest, BusyReplacementKeepsRetiredDirectoriesUntilCollection)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "develop" })));
    auto old = repo->getDefaultView(*appRef);
    ASSERT_EQ(old.size(), 2);
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "binary" })));
    auto current = repo->getDefaultView(*appRef);
    ASSERT_EQ(current.size(), 2);
    EXPECT_NE(current.front().commit, old.front().commit);
    EXPECT_EQ(current.back().commit, old.back().commit);
    auto retired = repo->queryLayers(LayerQuery::all()
                                       .state(LayerState::Ready)
                                       .reference(*appRef)
                                       .module("binary")
                                       .commit(old.front().commit));
    ASSERT_EQ(retired.size(), 1U);
    EXPECT_TRUE(retired.front().deleted.value_or(false));
    ASSERT_TRUE(repo->cleanOrphans());
    EXPECT_TRUE(fs::exists(repoRoot / "layers" / retired.front().commit));
    ASSERT_TRUE(repo->remove(retired));
    EXPECT_FALSE(fs::exists(repoRoot / "layers" / retired.front().commit));
    expectRunnableModules(*repo, *appRef, 2);
}

TEST_F(RealRepoTest, PackageManagerRetainsSupersededPendingModulesUntilCleanup)
{
    const std::vector<LayerState> states{ LayerState::CheckingOut, LayerState::Removing };
    std::vector<std::pair<LayerItem, std::vector<OSTreeRepo::LayerImport>>> requests;
    for (std::size_t index = 0; index < states.size(); ++index) {
        const auto module = "pending-" + std::to_string(index);
        auto sources = moduleSources(*appRef, { module });
        ASSERT_TRUE(repo->importLayerDirs(sources));
        auto original = repo->getLayerItem(*appRef, module).value();
        std::ofstream(sources.front().directory.path() / "files/new-input") << "replacement";
        requests.emplace_back(std::move(original), std::move(sources));
    }
    ImportPackageManager manager(std::move(repo), repoRoot / "running.lock");
    manager.containers = { { .app = appRef->toString() } };

    for (std::size_t index = 0; index < states.size(); ++index) {
        auto &[original, sources] = requests[index];
        RepoCache cache(repoRoot / "states.json");
        ASSERT_TRUE(cache.load());
        original.state = states[index];
        original.deleted = states[index] == LayerState::Removing;
        ASSERT_TRUE(cache.updateLayerItems({ original }));
        ASSERT_TRUE(cache.commit());

        EXPECT_TRUE(manager.importLayers(*appRef, sources));
        EXPECT_TRUE(fs::exists(repoRoot / "layers" / original.commit));
    }
}

TEST_F(RealRepoTest, PackageManagerPreparationDoesNotInspectRunningContainers)
{
    auto sources = moduleSources(*appRef, { "binary" });
    const auto before = readCache();
    ImportPackageManager manager(std::move(repo), repoRoot / "running.lock");
    manager.failLock = true;

    EXPECT_TRUE(manager.importLayers(*appRef, sources));
    EXPECT_NE(readCache(), before);
}

TEST_F(RealRepoTest, ModuleBatchPublishesOnlyAfterEveryExportSucceeds)
{
    const auto ref = Reference::parse("stable:com.example.app/2.0.0/x86_64").value();
    auto sources = moduleSources(ref, { "binary", "develop" });
    fs::rename(repoRoot / "entries", repoRoot / "entries-saved");
    std::ofstream(repoRoot / "entries") << "block batch export";
    EXPECT_FALSE(repo->importLayerDirs(sources));
    auto pending = repo->queryLayers(LayerQuery::all().reference(ref));
    ASSERT_EQ(pending.size(), 2);
    for (const auto &item : pending) {
        EXPECT_EQ(item.state, LayerState::CheckingOut);
        EXPECT_FALSE(isAvailable(item));
    }
    EXPECT_TRUE(repo->getDefaultView(ref).empty());
    EXPECT_TRUE(isAvailable(*repo->getLayerItem(*appRef)));
    fs::remove(repoRoot / "entries");
    fs::rename(repoRoot / "entries-saved", repoRoot / "entries");

    service::Task task;
    package::ReferenceWithRepo request{ .repo = { .name = "unconfigured" }, .reference = ref };
    const auto binary = repo->getLayerItem(ref, "binary").value();
    const auto deployedAt = fs::last_write_time(repoRoot / "layers" / binary.commit);
    repo.reset();
    auto reopened = OSTreeRepo::loadFromPath(repoRoot);
    ASSERT_TRUE(reopened);
    repo = std::move(*reopened);
    ASSERT_TRUE(repo->prepareModules(task,
                                     request.reference,
                                     { "binary", "develop" },
                                     { { "binary", request.repo }, { "develop", request.repo } }));
    EXPECT_EQ(fs::last_write_time(repoRoot / "layers" / binary.commit), deployedAt);
    for (const auto &item : repo->queryLayers(LayerQuery::all().reference(ref))) {
        EXPECT_TRUE(isAvailable(item));
        EXPECT_TRUE(std::any_of(pending.begin(), pending.end(), [&](const auto &previous) {
            return previous.commit == item.commit;
        }));
    }
    expectRunnableModules(*repo, ref, 2);
}

TEST_F(RealRepoTest, ReplacementKeepsOldReadyAndRefsUntilTheWholeBatchIsPrepared)
{
    auto sources = moduleSources(*appRef, { "binary", "develop", "locale" });
    LayerView initial;
    ASSERT_TRUE(repo->importLayerDirs(sources, &initial));
    ASSERT_TRUE(repo->publishReference(*appRef));
    const auto oldBinary = repo->getLayerItem(*appRef).value();
    const auto oldView = (repoRoot / "layers" / repo->getLayerItem(*appRef)->commit);
    EXPECT_EQ(resolveOstreeRef(oldBinary), oldBinary.commit);
    for (const auto &source : sources) {
        std::ofstream(source.directory.path() / "files/new-generation") << "new content";
    }
    fs::rename(repoRoot / "entries", repoRoot / "saved-entries");
    std::ofstream(repoRoot / "entries") << "fail sign preparation";

    EXPECT_FALSE(repo->importLayerDirs(sources));
    EXPECT_EQ(repo->getLayerItem(*appRef)->commit, oldBinary.commit);
    EXPECT_EQ(resolveOstreeRef(oldBinary), oldBinary.commit);
    EXPECT_EQ((repoRoot / "layers" / repo->getLayerItem(*appRef)->commit), oldView);
    EXPECT_FALSE(fs::exists(oldView / "files/new-generation"));

    fs::remove(repoRoot / "entries");
    fs::rename(repoRoot / "saved-entries", repoRoot / "entries");
    repo.reset();
    auto reopened = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(reopened);
    repo = std::move(*reopened);
    EXPECT_EQ(resolveOstreeRef(oldBinary), oldBinary.commit);
    LayerView target;
    ASSERT_TRUE(repo->importLayerDirs(sources, &target));
    const auto preparedMain = std::find_if(target.begin(), target.end(), [](const auto &item) {
        return item.info.packageInfoV2Module == "binary";
    });
    ASSERT_NE(preparedMain, target.end());
    EXPECT_EQ(resolveOstreeRef(oldBinary), preparedMain->commit);
    ASSERT_TRUE(repo->publishReference(*appRef));
    const auto current = repo->getLayerItem(*appRef).value();
    EXPECT_NE(current.commit, oldBinary.commit);
    EXPECT_EQ(resolveOstreeRef(current), current.commit);
    EXPECT_EQ(repo->getModuleList(*appRef).size(), 3);
    EXPECT_TRUE(fs::exists(repoRoot / "layers" / oldBinary.commit));
    EXPECT_TRUE(fs::exists((repoRoot / "layers" / repo->getLayerItem(*appRef)->commit)
                           / "files/new-generation"));

    // Startup leaves legacy refs untouched. Prune uses the cache and module branches.
    const auto currentPin = "local:linglong/layers/" + current.commit;
    const auto orphanPin = "local:linglong/layers/" + std::string(64, 'f');
    setOstreeRef(currentPin, current.commit.c_str());
    setOstreeRef(orphanPin, oldBinary.commit.c_str());
    repo.reset();
    reopened = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(reopened);
    repo = std::move(*reopened);
    EXPECT_EQ(resolveOstreeRef(current), current.commit);
    EXPECT_EQ(resolveOstreeRef(currentPin), current.commit);
    EXPECT_EQ(resolveOstreeRef(orphanPin), oldBinary.commit);
    ASSERT_TRUE(repo->prune());
    EXPECT_TRUE(fs::exists(repoRoot / "layers" / oldBinary.commit));
    EXPECT_TRUE(resolveOstreeRef(currentPin).empty());
    EXPECT_TRUE(resolveOstreeRef(orphanPin).empty());
    EXPECT_TRUE(hasOstreeCommit(oldBinary.commit));
    EXPECT_TRUE(hasOstreeCommit(current.commit));
}

TEST_F(RealRepoTest, RetiredCleanupSkipsACommitReactivatedSinceItsSnapshot)
{
    const auto old = repo->getLayerItem(*appRef).value();
    openAppDownloadRepo();
    const ModuleSources sources{ { "binary", repo->getConfig().repos.front() } };
    service::Task task;
    ASSERT_TRUE(repo->prepareModules(task, *appRef, { "binary" }, sources));
    ASSERT_TRUE(repo->remove(*appRef, { "binary" }, RemoveMode::Deferred));
    const auto retired = repo->queryLayers(LayerQuery::all().reference(*appRef));
    ASSERT_EQ(retired.size(), 1);
    ASSERT_TRUE(repo->prepareModules(task, *appRef, { "binary" }, sources));
    ASSERT_TRUE(repo->publishReference(*appRef));
    auto removed = repo->remove(retired);
    ASSERT_TRUE(removed);
    EXPECT_TRUE(removed->empty());
    EXPECT_EQ(repo->getLayerItem(*appRef)->commit, old.commit);
    EXPECT_TRUE(fs::exists(repoRoot / "layers" / old.commit));
}

TEST_F(RealRepoTest, FailedEntryExportLeavesTheDatabaseAndRunnableViewUnchanged)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "develop" })));
    const auto before = readCache();
    fs::rename(repoRoot / "entries", repoRoot / "saved");
    std::ofstream(repoRoot / "entries") << "blocked";
    ASSERT_TRUE(repo->publishReference(*appRef));
    EXPECT_EQ(readCache(), before);
    auto loaded = OSTreeRepo::loadFromPath(repoRoot);
    ASSERT_TRUE(loaded);
    expectRunnableModules(**loaded, *appRef, 2);
}

TEST_F(RealRepoTest, UninstallAndReinstallRestoreMissingWrapper)
{
    const auto ref = Reference::parse("stable:com.example.wrapper/1.0.0/x86_64").value();
    auto sources = moduleSources(ref, { "binary", "locale" });
    setAppCommand(sources.front());
    const auto wrapper = repoRoot / "entries/bin" / ref.id;
    auto *repository = repo.get();
    ImportPackageManager manager(std::move(repo), repoRoot / "running.lock");
    auto install = [&] {
        LayerView view;
        ASSERT_TRUE(manager.importLayers(ref, sources, &view));
        const auto before = readCache();
        ASSERT_TRUE(manager.publishRef(ref, view));
        EXPECT_EQ(readCache(), before);
        expectRunnableModules(*repository, ref, 2);
    };

    std::ofstream(wrapper.parent_path()) << "not a directory";
    ASSERT_NO_FATAL_FAILURE(install());
    EXPECT_FALSE(fs::is_symlink(wrapper));
    ASSERT_TRUE(fs::remove(wrapper.parent_path()));

    service::PackageTask task;
    ASSERT_TRUE(manager.Uninstall(task, ref, "binary", true));
    EXPECT_TRUE(repository->getDefaultView(ref).empty());
    ASSERT_NO_FATAL_FAILURE(install());
    EXPECT_TRUE(fs::is_symlink(wrapper));
    EXPECT_TRUE(fs::is_regular_file(wrapper));
}

TEST_F(RealRepoTest, TemporaryExportCheckoutLinksOnlySelectedModulesWithPrimaryFirst)
{
    auto sources = moduleSources(*appRef, { "develop", "locale" });
    ASSERT_TRUE(repo->importLayerDirs(sources));
    const auto binary = repo->getLayerDir(*appRef, "binary").value();
    const auto develop = repo->getLayerDir(*appRef, "develop").value();
    const auto state = readCache();
    fs::path path;
    {
        auto checkout = repo->createTempMergedModuleDir(*appRef, { "develop", "binary" });
        ASSERT_TRUE(checkout) << checkout.error().message();
        path = checkout->path();
        const auto info = LayerDir(path).info();
        ASSERT_TRUE(info) << info.error().message();
        EXPECT_EQ(info->packageInfoV2Module, "binary");
        EXPECT_TRUE(
          fs::equivalent(path / "files/usr/bin/hello", binary.filesDirPath() / "usr/bin/hello"));
        EXPECT_TRUE(fs::equivalent(path / "files/develop", develop.filesDirPath() / "develop"));
        EXPECT_FALSE(fs::exists(path / "files/locale"));
    }
    EXPECT_FALSE(fs::exists(path));
    EXPECT_FALSE(fs::exists(repoRoot / "merged"));
    EXPECT_EQ(readCache(), state);
}

TEST_F(RealRepoTest, TemporaryExportCheckoutRejectsInvalidSelections)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "develop" })));
    EXPECT_FALSE(repo->createTempMergedModuleDir(*appRef, {}));
    EXPECT_FALSE(repo->createTempMergedModuleDir(*appRef, { "develop" }));
    EXPECT_FALSE(repo->createTempMergedModuleDir(*appRef, { "binary", "missing" }));
    EXPECT_FALSE(repo->createTempMergedModuleDir(*appRef, { "binary", "binary" }));
}

TEST_F(RealRepoTest, TemporaryExportCheckoutCleansPartialDirectoryOnFailure)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "develop" })));
    const auto commit = repo->getLayerItem(*appRef, "develop")->commit;
    ASSERT_TRUE(
      fs::remove(repoRoot / "repo/objects" / commit.substr(0, 2) / (commit.substr(2) + ".commit")));
    const auto binary = repo->getLayerDir(*appRef, "binary")->filesDirPath() / "usr/bin/hello";
    const auto links = fs::hard_link_count(binary);
    auto checkout = repo->createTempMergedModuleDir(*appRef, { "binary", "develop" });
    ASSERT_FALSE(checkout);
    EXPECT_THAT(checkout.error().message(), testing::HasSubstr("develop"));
    EXPECT_EQ(fs::hard_link_count(binary), links);
    for (const auto &entry : fs::directory_iterator(repoRoot)) {
        EXPECT_NE(entry.path().filename().string().find(".export-"), 0U);
    }
}

TEST_F(RealRepoTest, BuilderFullReplacementRetiresOmittedModulesWithoutPublishing)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "develop", "locale" })));
    auto inputs = moduleSources(*appRef, { "binary", "develop" });
    setAppCommand(inputs.front());
    LayerView view;
    ASSERT_TRUE(
      repo->importLayerDirs(inputs, &view, AppVersionPolicy::KeepAll, /*replaceModuleSet=*/true));
    ASSERT_EQ(view.size(), 2);
    EXPECT_THAT(repo->getModuleList(*appRef), testing::ElementsAre("binary", "develop"));
    EXPECT_FALSE(fs::exists(repoRoot / "entries/bin" / appRef->id));
    EXPECT_FALSE(readCache().contains("merged"));
    EXPECT_FALSE(fs::exists(repoRoot / "merged"));
}

TEST_F(RealRepoTest, ReplacingOnlyMainModuleKeepsExistingExtraModules)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "develop", "locale" })));
    ASSERT_TRUE(repo->publishReference(*appRef));
    const auto original = repo->getLayerItem(*appRef).value();
    auto sources = moduleSources(*appRef, { "binary" });
    LayerView target;
    ASSERT_TRUE(repo->importLayerDirs(sources, &target));
    ASSERT_TRUE(repo->publishReference(*appRef));
    EXPECT_NE(repo->getLayerItem(*appRef)->commit, original.commit);
    EXPECT_EQ(repo->getModuleList(*appRef).size(), 3);
    expectRunnableModules(*repo, *appRef, 3);
    EXPECT_TRUE(fs::exists(repo->getLayerDir(*appRef, "develop")->path() / "files/develop"));
    EXPECT_TRUE(fs::exists(repo->getLayerDir(*appRef, "locale")->path() / "files/locale"));
    EXPECT_TRUE(fs::exists(repoRoot / "layers" / original.commit));
}

TEST_F(RealRepoTest, SwitchingPrimaryModuleNamesRetiresOnlyThePreviousMain)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "develop" })));
    const auto develop = repo->getLayerItem(*appRef, "develop").value();
    for (const auto *name : { "runtime", "binary" }) {
        SCOPED_TRACE(name);
        ASSERT_TRUE(repo->publishReference(*appRef));
        const auto old = repo->getLayerItem(*appRef).value();
        const auto &oldName = old.info.packageInfoV2Module;
        ASSERT_NE(oldName, name);

        LayerView view;
        ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { name }), &view));
        ASSERT_EQ(view.size(), 2);
        EXPECT_EQ(moduleName(view.front()), name);
        EXPECT_EQ(view.back().commit, develop.commit);
        EXPECT_EQ(repo->getLayerItem(*appRef)->commit, view.front().commit);
        const auto retired = repo->queryLayers(LayerQuery::all()
                                                 .state(LayerState::Ready)
                                                 .reference(*appRef)
                                                 .module(oldName)
                                                 .commit(old.commit));
        ASSERT_EQ(retired.size(), 1U);
        EXPECT_TRUE(retired.front().deleted.value_or(false));
        EXPECT_TRUE(fs::exists(repoRoot / "layers" / old.commit));

        service::Task retry;
        ASSERT_TRUE(repo->prepareModules(retry, *appRef, { oldName }, {}));
        const auto current = repo->getDefaultView(*appRef);
        ASSERT_EQ(current.size(), 2);
        EXPECT_EQ(current.front().commit, view.front().commit);
        EXPECT_EQ(current.back().commit, develop.commit);
    }
}

TEST_F(RealRepoTest, ImportRejectsBothPrimaryNamesBeforeStaging)
{
    const auto before = readCache();
    auto sources = moduleSources(*appRef, { "binary", "runtime" });
    EXPECT_FALSE(repo->importLayerDirs(sources));
    EXPECT_EQ(readCache(), before);
}

TEST_F(RealRepoTest, ImportBatchReplacesReadyModulesWithCurrentInput)
{
    const auto original = repo->getLayerItem(*appRef).value();
    auto sources = moduleSources(*appRef, { "binary", "develop" });
    auto imported = repo->importLayerDirs(sources);
    ASSERT_TRUE(imported) << imported.error().message();
    const auto binary = repo->getLayerItem(*appRef).value();
    EXPECT_NE(binary.commit, original.commit);
    EXPECT_TRUE(fs::exists(repoRoot / "layers" / original.commit));
    EXPECT_FALSE(fs::exists(repoRoot / "layers" / binary.commit / "files/usr/bin/hello"));
    expectRunnableModules(*repo, *appRef, 2);
}

TEST_F(RealRepoTest, DirectDownloadWorksWithoutSharedProgressAdapter)
{
    const auto original = repo->getLayerItem(*runtimeRef).value();
    const auto branch = runtimeRef->channel + "/" + runtimeRef->id + "/"
      + runtimeRef->version.toString() + "/" + runtimeRef->arch.toString() + "/binary";
    setOstreeRef(branch, original.commit.c_str());
    openDownloadRepo();
    service::PackageTask task;
    service::DataMonitor monitor(task, [] {
        return "Downloading runtime";
    });
    unsigned int aggregateEvents = 0;
    QObject::connect(&task,
                     &service::PackageTask::DataProgressChanged,
                     [&](qulonglong, qulonglong) {
                         ++aggregateEvents;
                     });

    const repo::ModuleSources sources{ { "binary", repo->getConfig().repos.front() } };
    auto installed = repo->prepareModules(task, *runtimeRef, { "binary" }, sources);
    ASSERT_TRUE(installed) << installed.error().message();
    monitor.stop();
    // Local file pulls need not emit network traffic, and direct callers need no adapter.
    EXPECT_EQ(aggregateEvents, 0);
    EXPECT_DOUBLE_EQ(monitor.getCurrentSpeed(), 0);
    EXPECT_DOUBLE_EQ(task.percentage(), 0);
    EXPECT_TRUE(isAvailable(*repo->getLayerItem(*runtimeRef)));
}

TEST_F(RealRepoTest, DownloadedBranchRetainsCommitWhenRecordingTheLayerFails)
{
    const auto original = repo->getLayerItem(*appRef).value();
    const auto branch =
      "stable/" + appRef->id + "/" + appRef->version.toString() + "/x86_64/binary";
    setOstreeRef(branch, original.commit.c_str());

    openDownloadRepo();
    const auto remote = repo->getConfig().repos.front();

    // Fail the cache write after downloading, before stageLayer can record the commit.
    ASSERT_TRUE(fs::create_directory(repoRoot / "temp-states.json"));
    service::Task task;
    auto pulled = repo->prepareModules(task, *appRef, { "binary" }, { { "binary", remote } });
    EXPECT_FALSE(pulled);
    EXPECT_TRUE(repo->queryLayers(LayerQuery::all().reference(*appRef)).empty());
    EXPECT_TRUE(resolveOstreeRef("local:linglong/layers/" + original.commit).empty());
    EXPECT_EQ(resolveOstreeRef("stable:" + branch), original.commit);
    ASSERT_TRUE(repo->prune());
    EXPECT_TRUE(hasOstreeCommit(original.commit));

    ASSERT_TRUE(fs::remove(repoRoot / "temp-states.json"));
    service::Task retry;
    LayerView view;
    auto installed =
      repo->prepareModules(retry, *appRef, { "binary" }, { { "binary", remote } }, &view);
    ASSERT_TRUE(installed) << installed.error().message();
    ASSERT_EQ(view.size(), 1);
    EXPECT_TRUE(isAvailable(view.front()));
    ASSERT_TRUE(repo->publishReference(*appRef));
    EXPECT_EQ(resolveOstreeRef("stable:" + branch), original.commit);
    ASSERT_TRUE(repo->remove(*appRef, { "binary" }, RemoveMode::Immediate));
    EXPECT_TRUE(resolveOstreeRef("local:linglong/layers/" + original.commit).empty());
    EXPECT_TRUE(resolveOstreeRef("stable:" + branch).empty());
    ASSERT_TRUE(repo->prune());
    EXPECT_FALSE(hasOstreeCommit(original.commit));
}

TEST_F(RealRepoTest, ModuleBatchUsesSeparateRemotesAndBecomesReadyTogether)
{
    const auto original = repo->getLayerItem(*appRef).value();
    setOstreeRef("stable/" + appRef->id + "/1.0.0/x86_64/binary", original.commit.c_str());
    const auto secondRoot = tempDir->path() / "second-source";
    ASSERT_TRUE(fs::create_directory(secondRoot));
    auto second = OSTreeRepo::loadOrCreate(secondRoot, makeRepoConfig());
    ASSERT_TRUE(second);
    ASSERT_TRUE((*second)->importLayerDirs(moduleSources(*appRef, { "binary", "develop" })));
    fs::copy(secondRoot / "repo/refs/remotes/local",
             secondRoot / "repo/refs/heads",
             fs::copy_options::recursive | fs::copy_options::overwrite_existing);
    const auto secondRemote = tempDir->path() / "second-remote";
    ASSERT_TRUE(fs::create_directories(secondRemote / "repos"));
    fs::create_directory_symlink(secondRoot / "repo", secondRemote / "repos/stable");

    openDownloadRepo();
    auto config = repo->getConfig();
    const auto firstRepo = config.repos.front();
    api::types::v1::Repo secondRepo{ .alias = "second",
                                     .name = "stable",
                                     .priority = 0,
                                     .url = "file://" + secondRemote.string() };
    config.repos.push_back(secondRepo);
    ASSERT_TRUE(repo->setConfig(config));

    service::Task task;
    // An incomplete batch retains its progress, without making the main module Ready.
    repo::ModuleSources incomplete{ { "binary", firstRepo } };
    EXPECT_FALSE(repo->prepareModules(task, *appRef, { "binary", "develop" }, incomplete));
    auto pending = repo->queryLayers(LayerQuery::all().reference(*appRef));
    ASSERT_EQ(pending.size(), 1);
    EXPECT_EQ(pending.front().state, LayerState::CheckingOut);
    EXPECT_FALSE(repo->getLayerDir(*appRef));

    const repo::ModuleSources sources{ { "binary", firstRepo }, { "develop", secondRepo } };
    LayerView view;
    auto prepared = repo->prepareModules(task, *appRef, { "binary", "develop" }, sources, &view);
    ASSERT_TRUE(prepared) << prepared.error().message();
    ASSERT_EQ(view.size(), 2);
    EXPECT_TRUE(std::all_of(view.begin(), view.end(), isAvailable));
    EXPECT_EQ(repo->getLayerItem(*appRef, "binary")->repo, "stable");
    EXPECT_EQ(repo->getLayerItem(*appRef, "develop")->repo, "second");
    ASSERT_TRUE(repo->publishReference(*appRef));
}

TEST_F(RealRepoTest, DownloadRejectsMetadataThatDoesNotMatchTheRequestedBranchBeforeStaging)
{
    const auto original = repo->getLayerItem(*appRef).value();
    const std::vector<std::pair<std::string, std::string>> requests{
        { "stable:org.example.other/1.0.0/x86_64", "binary" },
        { "stable:com.example.app/2.0.0/x86_64", "binary" },
        { "testing:com.example.app/1.0.0/x86_64", "binary" },
        { "stable:com.example.app/1.0.0/arm64", "binary" },
        { appRef->toString(), "develop" },
    };
    for (const auto &[rawRef, module] : requests) {
        const auto ref = Reference::parse(rawRef).value();
        const auto branch = ref.channel + "/" + ref.id + "/" + ref.version.toString() + "/"
          + ref.arch.toString() + "/" + module;
        setOstreeRef(branch, original.commit.c_str());
    }

    openDownloadRepo();
    const auto remote = repo->getConfig().repos.front();
    for (const auto &[rawRef, module] : requests) {
        SCOPED_TRACE(rawRef + "/" + module);
        if (module == "develop") {
            // Reach remote metadata validation with a Ready local primary.
            ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "binary" })));
        }
        const auto before = readCache();
        service::Task task;
        auto pulled = repo->prepareModules(task,
                                           Reference::parse(rawRef).value(),
                                           { module },
                                           { { module, remote } });
        ASSERT_FALSE(pulled);
        EXPECT_THAT(pulled.error().message(),
                    testing::HasSubstr("downloaded metadata does not match requested branch"));
        EXPECT_EQ(readCache(), before);
        EXPECT_FALSE(fs::exists(repoRoot / "layers" / original.commit));
    }
}

TEST_F(RealRepoTest, DownloadedLegacyRuntimeRemainsUsableAsBinary)
{
    auto ref = importLayer("org.example.legacy", "1.0.0", "runtime", "runtime", { "files/legacy" });
    ASSERT_TRUE(ref);
    const auto original = repo->getLayerItem(*ref).value();
    const auto branch = "stable/" + ref->id + "/" + ref->version.toString() + "/x86_64/runtime";
    setOstreeRef(branch, original.commit.c_str());

    openDownloadRepo();
    const package::ReferenceWithRepo request{ .repo = repo->getConfig().repos.front(),
                                              .reference = *ref };
    service::Task task;
    auto pulled =
      repo->prepareModules(task, request.reference, { "runtime" }, { { "runtime", request.repo } });
    ASSERT_TRUE(pulled) << pulled.error().message();
    auto item = repo->getLayerItem(*ref, "binary");
    ASSERT_TRUE(item);
    EXPECT_EQ(item->commit, original.commit);
    EXPECT_EQ(item->info.packageInfoV2Module, "runtime");
    EXPECT_TRUE(isAvailable(*item));

    service::Task retry;
    ASSERT_TRUE(
      repo->prepareModules(retry, request.reference, { "binary" }, { { "binary", request.repo } }));
    EXPECT_EQ(repo->getLayerItem(*ref)->commit, original.commit);
}

TEST_F(RealRepoTest, PrepareDeduplicatesRequestsAndKeepsReadyMainModule)
{
    ASSERT_TRUE(repo->publishReference(*appRef));
    const auto binary = repo->getLayerItem(*appRef).value();
    auto sources = moduleSources(*appRef, { "develop" });
    fs::rename(repoRoot / "entries", repoRoot / "entries-saved");
    std::ofstream(repoRoot / "entries") << "interrupt preparation";
    EXPECT_FALSE(repo->importLayerDirs(sources));
    fs::remove(repoRoot / "entries");
    fs::rename(repoRoot / "entries-saved", repoRoot / "entries");

    service::Task task;
    package::ReferenceWithRepo request{ .repo = { .name = "unconfigured" }, .reference = *appRef };
    LayerView view;
    ASSERT_TRUE(repo->prepareModules(task,
                                     request.reference,
                                     { "", "binary", "binary", "", "develop", "develop", "" },
                                     { { "binary", request.repo }, { "develop", request.repo } },
                                     &view));
    EXPECT_EQ(view.size(), 2);
    EXPECT_EQ(repo->getLayerItem(*appRef)->commit, binary.commit);
    EXPECT_TRUE(isAvailable(*repo->getLayerItem(*appRef)));
    EXPECT_TRUE(isAvailable(*repo->getLayerItem(*appRef, "develop")));

    const auto before = readCache();
    EXPECT_FALSE(repo->prepareModules(task, request.reference, {}, {}));
    EXPECT_FALSE(repo->prepareModules(task, request.reference, { "", "" }, {}));
    EXPECT_EQ(readCache(), before);
}

TEST_F(RealRepoTest, LaterPullFailureDoesNotPublishEarlierModule)
{
    const auto ref = Reference::parse("stable:com.example.app/2.0.0/x86_64").value();
    auto sources = moduleSources(ref, { "binary" });
    fs::rename(repoRoot / "entries", repoRoot / "entries-saved");
    std::ofstream(repoRoot / "entries") << "block publication of the pending binary";
    EXPECT_FALSE(repo->importLayerDirs(sources));
    fs::remove(repoRoot / "entries");
    fs::rename(repoRoot / "entries-saved", repoRoot / "entries");
    service::Task task;
    EXPECT_FALSE(repo->prepareModules(task, ref, { "binary", "develop" }, {}));
    auto binary = repo->getLayerItem(ref, "binary");
    ASSERT_TRUE(binary);
    EXPECT_EQ(binary->state, LayerState::CheckingOut);
    EXPECT_TRUE(repo->getDefaultView(ref).empty());
    EXPECT_FALSE(repo->getLayerItem(ref, "develop"));
}

TEST_F(RealRepoTest, ExtraModuleBatchKeepsExistingReadyGenerationAndExcludesOtherPendingModules)
{
    ASSERT_TRUE(importLayer("com.example.app", "1.0.0", "app", "locale", { "files/locale" }));
    auto binary = repo->getLayerItem(*appRef).value();
    const auto deployedAt = fs::last_write_time(repoRoot / "layers" / binary.commit);
    const auto previous = repo->getLayerDir(*appRef, "binary")->path();
    auto unrelated = moduleSources(*appRef, { "unrequested" });
    auto sources = moduleSources(*appRef, { "develop", "doc" });
    fs::rename(repoRoot / "entries", repoRoot / "entries-saved");
    std::ofstream(repoRoot / "entries") << "block batch export";
    EXPECT_FALSE(repo->importLayerDirs(unrelated));
    EXPECT_FALSE(repo->importLayerDirs(sources));
    EXPECT_TRUE(isAvailable(*repo->getLayerItem(*appRef, "binary")));
    EXPECT_TRUE(isAvailable(*repo->getLayerItem(*appRef, "locale")));
    EXPECT_EQ(repo->getLayerDir(*appRef, "binary")->path(), previous);
    fs::remove(repoRoot / "entries");
    fs::rename(repoRoot / "entries-saved", repoRoot / "entries");
    service::Task task;
    ASSERT_TRUE(repo->prepareModules(task, *appRef, { "binary", "develop", "doc" }, {}));
    expectRunnableModules(*repo, *appRef, 4);
    EXPECT_EQ(repo->getLayerItem(*appRef, "unrequested")->state, LayerState::CheckingOut);
    EXPECT_EQ(fs::last_write_time(repoRoot / "layers" / binary.commit), deployedAt);
}

TEST_F(RealRepoTest, MissingDirectoryAffectsOnlyRuntimeSelection)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "develop" })));
    ASSERT_TRUE(repo->publishReference(*appRef));
    auto old = repo->getDefaultView(*appRef);
    ASSERT_EQ(old.size(), 2);
    fs::remove_all(repoRoot / "layers" / old.back().commit);
    EXPECT_EQ(repo->getDefaultView(*appRef).size(), 2);
    EXPECT_FALSE(runtime::ResolvedLayer::create(*appRef, *repo));
    EXPECT_TRUE(
      runtime::ResolvedLayer::create(*appRef, *repo, std::vector<std::string>{ "binary" }));
    EXPECT_TRUE(repo->remove(*appRef, { "develop" }, RemoveMode::Immediate));
    expectRunnableModules(*repo, *appRef, 1);
}

TEST_F(RealRepoTest, ReimportRestoresMissingDeployment)
{
    ASSERT_TRUE(repo->publishReference(*appRef));
    const auto original = repo->getLayerItem(*appRef).value();
    const auto directory = repoRoot / "layers" / original.commit;
    const auto source = repoRoot / ("layersrc-" + appRef->id);
    ASSERT_TRUE(fs::is_regular_file(directory / "files/usr/bin/hello"));
    ASSERT_TRUE(fs::is_regular_file(source / "files/usr/bin/hello"));
    ASSERT_GT(fs::remove_all(directory), 0);

    LayerView prepared;
    auto imported = repo->importLayerDir(LayerDir(source), {}, &prepared);
    ASSERT_TRUE(imported) << imported.error().message();
    ASSERT_EQ(prepared.size(), 1);
    EXPECT_TRUE(isAvailable(prepared.front()));
    EXPECT_TRUE(
      fs::is_regular_file(repoRoot / "layers" / prepared.front().commit / "files/usr/bin/hello"));

    // OSTree commit timestamps can give the same content a new commit on reimport.
    const auto current = repo->getLayerItem(*appRef);
    ASSERT_TRUE(current);
    EXPECT_EQ(current->commit, prepared.front().commit);
}

TEST_F(RealRepoTest, PrepareWithoutRemoteReportsMissingModulesAndPreservesReadyContent)
{
    const auto binary = repo->getLayerItem(*appRef).value();
    const auto deployedAt = fs::last_write_time(repoRoot / "layers" / binary.commit);
    const auto before = readCache();
    service::Task task;
    auto prepared = repo->prepareModules(task, *appRef, { "binary", "develop" }, {});
    ASSERT_FALSE(prepared);
    EXPECT_THAT(prepared.error().message(),
                testing::HasSubstr("no remote repository was provided"));
    EXPECT_THAT(prepared.error().message(), testing::HasSubstr("/develop"));
    EXPECT_EQ(readCache(), before);
    EXPECT_TRUE(isAvailable(*repo->getLayerItem(*appRef)));
    EXPECT_FALSE(repo->getLayerItem(*appRef, "develop"));
    EXPECT_EQ(fs::last_write_time(repoRoot / "layers" / binary.commit), deployedAt);
}

TEST_F(RealRepoTest, EntryExportsDoNotWriteTheLayerDatabase)
{
    auto sources = moduleSources(*appRef, { "binary", "develop" });
    setAppCommand(sources.front());
    ASSERT_TRUE(repo->importLayerDirs(sources));
    const auto before = readCache();
    ASSERT_TRUE(fs::create_directory(repoRoot / "temp-states.json"));
    const auto wrapper = repoRoot / "entries/bin" / appRef->id;
    ASSERT_TRUE(repo->publishReference(*appRef));
    ASSERT_TRUE(fs::is_symlink(wrapper));
    ASSERT_TRUE(fs::remove(wrapper));
    ASSERT_TRUE(repo->fixExportAllEntries());
    EXPECT_TRUE(fs::is_symlink(wrapper));
    EXPECT_EQ(readCache(), before);
}

TEST(LayerSelectionTest, FindsBinaryOrLegacyRuntimeAmongExtraModules)
{
    for (const auto *module : { "binary", "runtime" }) {
        SCOPED_TRACE(module);
        LayerView view(3);
        view[0].info.packageInfoV2Module = "develop";
        view[1].info.packageInfoV2Module = "doc";
        view[2].info.packageInfoV2Module = module;
        EXPECT_EQ(findPrimaryModule(view.cbegin(), view.cend()), view.cbegin() + 2);

        std::reverse(view.begin(), view.end());
        EXPECT_EQ(findPrimaryModule(view.cbegin(), view.cend()), view.cbegin());

        view.erase(view.begin());
        EXPECT_EQ(findPrimaryModule(view.cbegin(), view.cend()), view.cend());
    }
}

TEST(LayerSelectionTest, OrderingReportsWhetherTheFirstModuleIsPrimary)
{
    std::vector<std::string> modules;
    EXPECT_FALSE(orderModules(modules));
    modules = { "locale", "develop" };
    EXPECT_FALSE(orderModules(modules));
    modules.push_back("runtime");
    ASSERT_TRUE(orderModules(modules));
    EXPECT_EQ(modules.front(), "runtime");
    modules.push_back("binary");
    ASSERT_TRUE(orderModules(modules));
    EXPECT_EQ(modules.front(), "binary");
}

TEST_F(RealRepoTest, DefaultViewOmitsReadyExtrasWithoutAPrimaryModule)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "develop" })));
    ASSERT_TRUE(repo->remove(*appRef, { "binary" }, RemoveMode::Immediate));
    auto extra = repo->getLayerItem(*appRef, "develop");
    ASSERT_TRUE(extra);
    EXPECT_TRUE(isAvailable(*extra));
    EXPECT_TRUE(repo->getDefaultView(*appRef).empty());
}

TEST_F(RealRepoTest, PendingMainCommitDoesNotDisplaceReadyContent)
{
    for (const auto state : { LayerState::CheckingOut }) {
        SCOPED_TRACE(static_cast<int>(state));
        const auto ref =
          importLayer("org.example.pending-" + std::to_string(static_cast<int>(state)),
                      "1.0.0",
                      "app",
                      "runtime",
                      { "files/legacy" });
        ASSERT_TRUE(ref);
        const auto legacy = repo->getLayerItem(*ref).value();
        stageModules(moduleSources(*ref, { "runtime" }));
        const auto selected = repo->getDefaultView(*ref);
        ASSERT_EQ(selected.size(), 1);
        EXPECT_EQ(selected.front().commit, legacy.commit);
        ASSERT_TRUE(repo->publishReference(*ref));
        const auto active = repo->getDefaultView(*ref);
        ASSERT_EQ(active.size(), 1);
        EXPECT_EQ(active.front().commit, legacy.commit);
    }
}

TEST_F(RealRepoTest, ImportReplacesLegacyMainCommitAndKeepsUnchangedExtras)
{
    auto ref = importLayer("org.example.legacy", "1.0.0", "app", "runtime", { "files/legacy" });
    ASSERT_TRUE(ref);
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*ref, { "develop" })));
    ASSERT_TRUE(repo->publishReference(*ref));
    const auto oldMain = repo->getLayerItem(*ref).value();
    const auto oldDevelop = repo->getLayerItem(*ref, "develop").value();

    LayerView prepared;
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*ref, { "runtime" }), &prepared));
    ASSERT_EQ(prepared.size(), 2);
    EXPECT_EQ(moduleName(prepared.front()), "runtime");
    EXPECT_THAT(prepared, testing::Contains(testing::Field(&LayerItem::commit, oldDevelop.commit)));
    EXPECT_THAT(
      prepared,
      testing::Not(testing::Contains(testing::Field(&LayerItem::commit, oldMain.commit))));
    const auto installed = repo->getDefaultView(*ref);
    ASSERT_EQ(installed.size(), 2);
    EXPECT_EQ(moduleName(installed.front()), "runtime");
    EXPECT_EQ(installed.front().commit, prepared.front().commit);

    ASSERT_TRUE(repo->publishReference(*ref));
    EXPECT_EQ(repo->getLayerItem(*ref)->info.packageInfoV2Module, "runtime");
    EXPECT_THAT(repo->getDefaultView(*ref),
                testing::Contains(testing::Field(&LayerItem::commit, oldDevelop.commit)));
    EXPECT_THAT(repo->queryLayers(LayerQuery::all()
                                    .state(LayerState::Ready)
                                    .reference(*ref)
                                    .module("runtime")
                                    .commit(oldMain.commit)),
                testing::ElementsAre(testing::Field(&LayerItem::deleted, true)));
}

TEST_F(RealRepoTest, PullReusesReadyLayersIncludingLegacyMainModule)
{
    auto legacyRef =
      importLayer("org.example.legacy", "1.0.0", "runtime", "runtime", { "files/legacy" });
    ASSERT_TRUE(legacyRef);

    fs::rename(repoRoot / "entries", repoRoot / "entries-saved");
    std::ofstream(repoRoot / "entries") << "Ready layers must not re-export";

    for (const auto &ref : { *appRef, *legacyRef }) {
        auto original = repo->getLayerItem(ref);
        ASSERT_TRUE(original);
        const auto layerPath = repoRoot / "layers" / original->commit;
        const auto timestamp = fs::last_write_time(layerPath);

        service::Task task;
        // This remote does not exist: success requires reusing the local Ready layer.
        package::ReferenceWithRepo requested{ .repo = { .name = "unconfigured" },
                                              .reference = ref };
        const std::vector<std::string> modules = ref == *legacyRef
          ? std::vector<std::string>{ "binary", "runtime", "binary" }
          : std::vector<std::string>{ "binary", "binary" };
        repo::ModuleSources remoteSources;
        for (const auto &module : modules) {
            remoteSources.emplace(module, requested.repo);
        }
        LayerView view;
        auto result =
          repo->prepareModules(task, requested.reference, modules, remoteSources, &view);
        ASSERT_TRUE(result) << result.error().message();
        ASSERT_EQ(view.size(), 1);
        EXPECT_EQ(view.front().commit, original->commit);
        auto reused = repo->getLayerItem(ref);
        ASSERT_TRUE(reused);
        EXPECT_EQ(reused->commit, original->commit);
        EXPECT_TRUE(isAvailable(*reused));
        EXPECT_EQ(fs::last_write_time(layerPath), timestamp);
        EXPECT_EQ(repo->queryLayers(LayerQuery::all().reference(ref)).size(), 1);
    }
}

TEST_F(RealRepoTest, RetiredCommitDoesNotReplaceRequestedRemoteContent)
{
    const auto remoteMain = repo->getLayerItem(*appRef).value();
    openAppDownloadRepo();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "binary" })));
    const auto local = repo->getLayerItem(*appRef).value();
    ASSERT_NE(local.commit, remoteMain.commit);
    ASSERT_TRUE(repo->remove(*appRef, { "binary" }, RemoveMode::Deferred));

    EXPECT_FALSE(repo->getLayerItem(*appRef));
    EXPECT_FALSE(repo->getLayerItem(*appRef, "runtime"));
    service::Task task;
    EXPECT_FALSE(repo->prepareModules(task, *appRef, { "binary" }, {}));
    ASSERT_TRUE(repo->prepareModules(task,
                                     *appRef,
                                     { "binary" },
                                     { { "binary", repo->getConfig().repos.front() } }));
    ASSERT_EQ(repo->getLayerItem(*appRef).value().commit, remoteMain.commit);
    const auto retired = repo->queryLayers(LayerQuery::all()
                                             .state(LayerState::Ready)
                                             .reference(*appRef)
                                             .module("binary")
                                             .commit(local.commit));
    ASSERT_EQ(retired.size(), 1U);
    EXPECT_TRUE(retired.front().deleted.value_or(false));
    EXPECT_TRUE(fs::exists(repoRoot / "layers" / local.commit));
    ASSERT_TRUE(repo->remove(retired.front()));
    EXPECT_EQ(repo->getLayerItem(*appRef).value().commit, remoteMain.commit);
}

TEST_F(RealRepoTest, ModuleSelectionResumesPendingButRequiresASourceForRetiredModules)
{
    stageModules(moduleSources(*appRef, { "develop" }));
    ASSERT_TRUE(repo->remove(*appRef, { "binary" }, RemoveMode::Deferred));
    ImportPackageManager manager(std::move(repo), repoRoot / "running.lock");
    const RemotePackages empty;
    EXPECT_FALSE(manager.selectInstallModules(*appRef, { "binary" }, empty, { "binary" }));
    auto selected = manager.selectInstallModules(*appRef, { "develop" }, empty, { "develop" });
    ASSERT_TRUE(selected);
    EXPECT_THAT(*selected, testing::ElementsAre("develop"));
}

TEST_F(RealRepoTest, RestoringDeletedReadyModulesReusesContentBeforeEntryExport)
{
    auto layers = moduleSources(*appRef, { "binary", "locale" });
    setAppCommand(layers.front());
    ASSERT_TRUE(repo->importLayerDirs(layers));
    openAppDownloadRepo();
    const auto remote = repo->getConfig().repos.front();
    const ModuleSources sources{ { "binary", remote }, { "locale", remote } };
    service::Task task;
    ASSERT_TRUE(repo->prepareModules(task, *appRef, { "binary", "locale" }, sources));
    ASSERT_TRUE(repo->publishReference(*appRef));
    const auto wrapper = repoRoot / "entries/bin" / appRef->id;
    ASSERT_TRUE(fs::is_symlink(wrapper));
    auto original = repo->getLayerItem(*appRef);
    ASSERT_TRUE(original);
    const auto layerPath = repoRoot / "layers" / original->commit;
    const auto timestamp = fs::last_write_time(layerPath);

    ASSERT_TRUE(repo->remove(*appRef, { "binary", "locale" }, RemoveMode::Deferred));
    EXPECT_FALSE(
      repo->prepareModules(task, *appRef, { "binary", "locale" }, { { "binary", remote } }));
    EXPECT_TRUE(repo->getDefaultView(*appRef).empty());
    EXPECT_FALSE(repo->getLayerItem(*appRef));
    EXPECT_FALSE(repo->getLayerItem(*appRef, "locale"));
    ASSERT_TRUE(repo->prepareModules(task, *appRef, { "binary", "locale" }, sources));
    EXPECT_EQ(repo->queryLayers(LayerQuery::all().reference(*appRef)).size(), 2);
    auto reused = repo->getLayerItem(*appRef);
    ASSERT_TRUE(reused);
    EXPECT_EQ(reused->commit, original->commit);
    EXPECT_TRUE(isAvailable(*reused));
    EXPECT_FALSE(fs::is_symlink(wrapper));
    EXPECT_TRUE(isAvailable(repo->getLayerItem(*appRef, "locale").value()));
    EXPECT_EQ(fs::last_write_time(layerPath), timestamp);
    const auto modules = repo->getModuleList(*appRef);
    EXPECT_THAT(modules, testing::ElementsAre("binary", "locale"));

    fs::rename(repoRoot / "entries", repoRoot / "entries-saved");
    std::ofstream(repoRoot / "entries") << "block re-publication";
    EXPECT_TRUE(repo->publishReference(*appRef));
    EXPECT_TRUE(isAvailable(repo->getLayerItem(*appRef).value()));

    fs::remove(repoRoot / "entries");
    fs::rename(repoRoot / "entries-saved", repoRoot / "entries");
    ASSERT_TRUE(repo->publishReference(*appRef));
    EXPECT_TRUE(fs::is_symlink(wrapper));
    EXPECT_EQ(fs::last_write_time(layerPath), timestamp);
}

class RealRepoInstallMock : public OSTreeRepo
{
public:
    explicit RealRepoInstallMock(const fs::path &path)
        : OSTreeRepo(path)
    {
    }

    using OSTreeRepo::openExisting;
    MOCK_METHOD(utils::error::Result<RemotePackages>,
                matchRemoteByPriority,
                (const FuzzyReference &, const std::optional<Repo> &),
                (override, const, noexcept));

    utils::error::Result<RemotePackages> matchRemoteReferenceByPriority(
      const Reference &ref, const std::optional<Repo> &remote) const noexcept override
    {
        LINGLONG_TRACE("match an exact test reference");
        auto fuzzy = FuzzyReference::parse(ref.toString());
        if (!fuzzy) {
            return LINGLONG_ERR(fuzzy);
        }
        return matchRemoteByPriority(*fuzzy, remote);
    }

protected:
    utils::error::Result<bool> shouldExportSignData() const noexcept override { return true; }
};

TEST_F(RealRepoTest, MissingDeploymentDoesNotTriggerReinstallOrSameVersionUpgrade)
{
    auto sources = moduleSources(*appRef, { "develop" });
    ASSERT_TRUE(repo->importLayerDirs(sources));
    ASSERT_TRUE(repo->publishReference(*appRef));
    const auto view = repo->getDefaultView(*appRef);
    ASSERT_EQ(view.size(), 2);
    const auto directory = repoRoot / "layers" / view.back().commit;
    ASSERT_GT(fs::remove_all(directory), 0);

    auto owner = std::make_unique<RealRepoInstallMock>(repoRoot);
    ASSERT_TRUE(owner->openExisting(makeRepoConfig()));
    auto *repository = owner.get();
    service::PackageManager manager(std::move(owner), nullptr, nullptr);
    const auto fuzzy = FuzzyReference::parse(appRef->toString()).value();
    for (const auto &item : view) {
        const auto &module = item.info.packageInfoV2Module;
        SCOPED_TRACE(module);
        auto action = service::RefInstallationAction::create(fuzzy,
                                                             { module },
                                                             manager,
                                                             *repository,
                                                             { .skipInteraction = true },
                                                             std::nullopt);
        service::PackageTask task;
        auto result = action->doAction(task);
        ASSERT_FALSE(result);
        const auto code = module == "binary"
          ? utils::error::ErrorCode::AppInstallAlreadyInstalled
          : utils::error::ErrorCode::AppInstallModuleAlreadyExists;
        EXPECT_EQ(result.error().code(), static_cast<int>(code));
    }

    EXPECT_CALL(*repository, matchRemoteByPriority(testing::_, testing::_))
      .WillOnce([&](auto &&...) {
          RemotePackages remote;
          remote.addPackages(makeRepoConfig().repos.front(),
                             { view.front().info, view.back().info });
          return utils::error::Result<RemotePackages>{ std::move(remote) };
      });
    std::optional<Reference> local = *appRef;
    auto upgrade = manager.needToUpgrade(fuzzy, local);
    ASSERT_TRUE(upgrade) << upgrade.error().message();
    EXPECT_FALSE(upgrade->has_value());
    EXPECT_FALSE(fs::exists(directory));

    ASSERT_TRUE(repository->remove(*appRef, { "develop" }, RemoveMode::Immediate));
    ASSERT_TRUE(repository->importLayerDirs(sources));
    expectRunnableModules(*repository, *appRef, 2);
}

TEST_F(RealRepoTest, ExportWithdrawsEntriesOfRetiredVersions)
{
    ASSERT_TRUE(repo->publishReference(*appRef));
    const auto old = repo->getLayerItem(*appRef).value();
    const auto oldEntry = repoRoot / "entries/share/applications/old-version-only.desktop";
    fs::create_directories(oldEntry.parent_path());
    fs::create_symlink(repoRoot / "layers" / old.commit
                         / "files/share/applications/com.example.app.desktop",
                       oldEntry);
    const auto newer = Reference::parse("stable:com.example.app/2.0.0/x86_64").value();
    auto sources = moduleSources(newer, { "binary" });
    setAppCommand(sources.front());
    auto *repository = repo.get();
    ImportPackageManager manager(std::move(repo), repoRoot / "running.lock");
    LayerView view;
    ASSERT_TRUE(manager.importLayers(newer, sources, &view));
    ASSERT_TRUE(fs::is_symlink(oldEntry));
    ASSERT_TRUE(manager.publishRef(newer, view));
    EXPECT_TRUE(fs::is_symlink(repoRoot / "entries/bin" / newer.id));
    EXPECT_FALSE(fs::is_symlink(oldEntry));
    ASSERT_TRUE(manager.cleanupOtherAppVersions(newer));
    EXPECT_TRUE(repository->queryLayers(LayerQuery::all().reference(*appRef)).empty());
}

TEST_F(RealRepoTest, OtherVersionCleanupPreservesRunningContentAndPendingVersions)
{
    ASSERT_TRUE(repo->publishReference(*appRef));
    const auto old = repo->getLayerItem(*appRef).value();
    const auto oldEntry = repoRoot / "entries/share/applications/old-version-only.desktop";
    fs::create_directories(oldEntry.parent_path());
    fs::create_symlink(repoRoot / "layers" / old.commit
                         / "files/share/applications/com.example.app.desktop",
                       oldEntry);
    const auto pendingRef = Reference::parse("stable:com.example.app/3.0.0/x86_64");
    ASSERT_TRUE(pendingRef);
    stageModules(moduleSources(*pendingRef, { "binary" }));

    auto *repository = repo.get();
    ImportPackageManager manager(std::move(repo), repoRoot / "running.lock");
    api::types::v1::ContainerProcessStateInfo container;
    container.app = appRef->toString();
    manager.containers = { container };

    const auto newer = Reference::parse("stable:com.example.app/2.0.0/x86_64").value();
    ASSERT_TRUE(manager.importLayers(newer, moduleSources(newer, { "binary" })));
    ASSERT_TRUE(repository->publishReference(newer));
    auto cleaned = manager.cleanupOtherAppVersions(newer);
    ASSERT_TRUE(cleaned) << cleaned.error().message();
    EXPECT_TRUE(*cleaned);
    EXPECT_FALSE(fs::is_symlink(oldEntry));
    EXPECT_FALSE(repository->getLayerItem(*appRef));
    auto retired = repository->queryLayers(LayerQuery::all()
                                             .state(LayerState::Ready)
                                             .reference(*appRef)
                                             .module("binary")
                                             .commit(old.commit));
    ASSERT_EQ(retired.size(), 1U);
    EXPECT_TRUE(retired.front().deleted.value_or(false));
    EXPECT_TRUE(fs::exists(repoRoot / "layers" / old.commit));
    auto retained = repository->getLayerItem(*pendingRef);
    ASSERT_TRUE(retained);
    EXPECT_EQ(retained->state, LayerState::CheckingOut);
    EXPECT_FALSE(retained->deleted.value_or(false));
}

TEST_F(RealRepoTest, MissingInheritedModulesDoNotForceDownloadOfStagedContent)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "locale" })));
    ASSERT_TRUE(repo->publishReference(*appRef));
    const auto newer = Reference::parse("stable:com.example.app/2.0.0/x86_64");
    ASSERT_TRUE(newer);
    auto sources = moduleSources(*newer, { "binary" });
    auto info = sources.front().directory.info().value();
    info.base = runtimeRef->toString();
    std::ofstream(sources.front().directory.path() / "info.json") << nlohmann::json(info);
    stageModules(sources);

    auto mock = std::make_unique<RealRepoInstallMock>(repoRoot);
    ASSERT_TRUE(mock->openExisting(makeRepoConfig()));
    auto *repository = mock.get();
    RemotePackages candidates;
    candidates.addPackages(makeRepoConfig().repos.front(),
                           { repository->getLayerItem(*newer)->info });
    EXPECT_CALL(*repository, matchRemoteByPriority(testing::_, testing::_))
      .WillOnce(testing::Return(std::move(candidates)));
    ImportPackageManager manager(std::move(mock), repoRoot / "running.lock");
    auto action =
      service::RefInstallationAction::create(FuzzyReference::parse(newer->toString()).value(),
                                             { "binary" },
                                             manager,
                                             *repository,
                                             { .noAutoPrune = true, .skipInteraction = true },
                                             std::nullopt);
    service::PackageTask task;
    auto installed = action->doAction(task);
    ASSERT_TRUE(installed) << installed.error().message();
    EXPECT_FALSE(repository->getLayerItem(*newer, "locale"));
    EXPECT_TRUE(repository->queryLayers(LayerQuery::all().reference(*appRef)).empty());
}

TEST_F(RealRepoTest, PendingLocalModulesResumeWithoutRemoteLookupAndRunHooks)
{
    class PackageManagerWithHooks : public service::PackageManager
    {
    public:
        using PackageManager::PackageManager;
        std::vector<std::string> hooks;

        utils::error::Result<void>
        executePostInstallHooks(const Reference &ref, const std::string &module) noexcept override
        {
            hooks.push_back(ref.toString() + "/" + module);
            return LINGLONG_OK;
        }
    };

    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*runtimeRef, { "develop" }, "runtime")));
    const auto primary = repo->getLayerItem(*runtimeRef).value();
    const auto develop = repo->getLayerItem(*runtimeRef, "develop").value();
    auto mock = std::make_unique<RealRepoInstallMock>(repoRoot);
    ASSERT_TRUE(mock->openExisting(makeRepoConfig()));
    auto *repository = mock.get();
    EXPECT_CALL(*repository, matchRemoteByPriority(testing::_, testing::_)).Times(0);
    PackageManagerWithHooks manager(std::move(mock), nullptr, nullptr);

    for (const auto state : { LayerState::CheckingOut }) {
        SCOPED_TRACE(static_cast<int>(state));
        RepoCache cache(repoRoot / "states.json");
        ASSERT_TRUE(cache.load());
        auto pending = develop;
        pending.state = state;
        ASSERT_TRUE(cache.updateLayerItems({ pending }));
        ASSERT_TRUE(cache.commit());
        ASSERT_TRUE(repository->reloadCache());

        auto action = service::RefInstallationAction::create(
          FuzzyReference::parse(runtimeRef->toString()).value(),
          { "develop" },
          manager,
          *repository,
          {},
          std::nullopt);
        service::PackageTask task;
        auto installed = action->doAction(task);
        ASSERT_TRUE(installed) << installed.error().message();
        const auto restored = repository->getLayerItem(*runtimeRef, "develop");
        ASSERT_TRUE(restored);
        EXPECT_TRUE(isAvailable(*restored));
        EXPECT_EQ(restored->commit, develop.commit);
        EXPECT_EQ(repository->getLayerItem(*runtimeRef)->commit, primary.commit);
        EXPECT_FALSE(repository->getDefaultView(*runtimeRef).empty());
    }
    EXPECT_THAT(manager.hooks, testing::ElementsAre(runtimeRef->toString() + "/develop"));
}

TEST_F(RealRepoTest, UpgradeInheritsOnlyInstalledModulesAndSkipsUnavailableInheritedModules)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "develop", "locale" })));
    ASSERT_TRUE(repo->publishReference(*appRef));
    stageModules(moduleSources(*appRef, { "doc" }));

    const auto newer = Reference::parse("stable:com.example.app/2.0.0/x86_64");
    ASSERT_TRUE(newer);
    auto sources = moduleSources(*newer, { "binary", "develop" });
    auto info = sources.front().directory.info().value();
    info.base = runtimeRef->toString();
    std::ofstream(sources.front().directory.path() / "info.json") << nlohmann::json(info);
    stageModules(sources);

    RemotePackages remote;
    auto binary = repo->getLayerItem(*newer)->info;
    auto doc = binary;
    doc.packageInfoV2Module = "doc";
    auto added = binary;
    added.packageInfoV2Module = "new-module";
    remote.addPackages(makeRepoConfig().repos.front(), { binary, doc, added });

    auto mock = std::make_unique<RealRepoInstallMock>(repoRoot);
    ASSERT_TRUE(mock->openExisting(makeRepoConfig()));
    auto *repository = mock.get();
    EXPECT_CALL(*repository, matchRemoteByPriority(testing::_, testing::_))
      .WillOnce([&](const auto &query, const auto &) {
          EXPECT_EQ(query.toString(), newer->toString());
          return utils::error::Result<RemotePackages>{ std::move(remote) };
      });
    ImportPackageManager manager(std::move(mock), repoRoot / "running.lock");
    auto action =
      service::RefInstallationAction::create(FuzzyReference::parse(newer->toString()).value(),
                                             { "binary" },
                                             manager,
                                             *repository,
                                             { .noAutoPrune = true, .skipInteraction = true },
                                             std::nullopt);
    service::PackageTask task;
    auto installed = action->doAction(task);
    ASSERT_TRUE(installed) << installed.error().message();

    const auto view = repository->getDefaultView(*newer);
    ASSERT_EQ(view.size(), 2);
    EXPECT_THAT(view,
                testing::Contains(
                  testing::Field(&LayerItem::info,
                                 testing::Field(&PackageInfoV2::packageInfoV2Module, "binary"))));
    EXPECT_THAT(view,
                testing::Contains(
                  testing::Field(&LayerItem::info,
                                 testing::Field(&PackageInfoV2::packageInfoV2Module, "develop"))));
    auto directory = repository->getLayerDir(*newer, "develop");
    ASSERT_TRUE(directory);
    EXPECT_TRUE(fs::exists(directory->path() / "files/develop"));
    EXPECT_FALSE(fs::exists(directory->path() / "files/doc"));
    EXPECT_FALSE(fs::exists(directory->path() / "files/locale"));
    EXPECT_FALSE(fs::exists(directory->path() / "files/new-module"));
}

TEST_F(RealRepoTest, ReadyModulesAreInstalledBeforeEntryExport)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "develop", "doc" })));
    auto mock = std::make_unique<RealRepoInstallMock>(repoRoot);
    ASSERT_TRUE(mock->openExisting(makeRepoConfig()));
    auto *repository = mock.get();
    EXPECT_CALL(*repository, matchRemoteByPriority(testing::_, testing::_)).Times(0);
    service::PackageManager manager(std::move(mock), nullptr, nullptr);
    const auto fuzzy = FuzzyReference::parse(appRef->toString()).value();
    const auto before = readCache();
    for (const std::string module : { "binary", "develop" }) {
        SCOPED_TRACE(module);
        auto action = service::RefInstallationAction::create(fuzzy,
                                                             { module },
                                                             manager,
                                                             *repository,
                                                             { .skipInteraction = true },
                                                             std::nullopt);
        service::PackageTask task;
        auto result = action->doAction(task);
        ASSERT_FALSE(result);
        const auto code = module == "binary"
          ? utils::error::ErrorCode::AppInstallAlreadyInstalled
          : utils::error::ErrorCode::AppInstallModuleAlreadyExists;
        EXPECT_EQ(result.error().code(), static_cast<int>(code));
    }
    EXPECT_EQ(readCache(), before);
    expectRunnableModules(*repository, *appRef, 3);
}

TEST_F(RealRepoTest, SameVersionUpdateAfterMigrationSkipsHooksAndAutoPrune)
{
    class Manager : public ImportPackageManager
    {
    public:
        using ImportPackageManager::ImportPackageManager;
        MOCK_METHOD(utils::error::Result<void>,
                    executePostInstallHooks,
                    (const Reference &, const std::string &),
                    (noexcept, override));
        MOCK_METHOD(utils::error::Result<void>,
                    pruneUnusedDependencies,
                    (const DependencySet &),
                    (noexcept, override));
    };

    auto sources = moduleSources(*appRef, { "binary", "locale" });
    auto info = sources.front().directory.info().value();
    info.base = runtimeRef->toString();
    std::ofstream(sources.front().directory.path() / "info.json") << nlohmann::json(info);
    ASSERT_TRUE(repo->importLayerDirs(sources));
    const auto runtimeInfo = repo->getLayerItem(*runtimeRef)->info;
    ASSERT_TRUE(repo->fixExportAllEntries());
    writeLegacyCache(readCache());
    repo.reset();
    auto migrated = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(migrated);
    ASSERT_TRUE((*migrated)->fixExportAllEntries());
    const auto before = readCache();

    auto owner = std::make_unique<RealRepoInstallMock>(repoRoot);
    ASSERT_TRUE(owner->openExisting(makeRepoConfig()));
    auto *repository = owner.get();
    EXPECT_CALL(*repository, matchRemoteByPriority(testing::_, testing::_))
      .Times(2)
      .WillRepeatedly([&](const FuzzyReference &query, const auto &) {
          RemotePackages packages;
          packages.addPackages(makeRepoConfig().repos.front(),
                               { query.id == appRef->id ? info : runtimeInfo });
          return utils::error::Result<RemotePackages>{ std::move(packages) };
      });
    Manager manager(std::move(owner), repoRoot / "running.lock");
    EXPECT_CALL(manager, executePostInstallHooks(testing::_, testing::_)).Times(0);
    EXPECT_CALL(manager, pruneUnusedDependencies(testing::_)).Times(0);
    auto action = service::PackageUpdateAction::create({}, false, false, manager, *repository);
    ASSERT_TRUE(action->prepare());
    service::PackageTask task;
    auto updated = action->doAction(task);
    ASSERT_TRUE(updated) << updated.error().message();
    EXPECT_FALSE(task.isTaskDone());
    EXPECT_EQ(readCache(), before);
}

TEST_F(RealRepoTest, UpgradeUpdatesDependenciesWhenTheAppIsOnlyInstalledLocally)
{
    const auto base = importLayer("org.example.base", "1.0.0", "base", "binary", { "files/base" });
    ASSERT_TRUE(base);
    ASSERT_TRUE(repo->publishReference(*base));
    const auto newerBase =
      importLayer("org.example.base", "2.0.0", "base", "binary", { "files/new-base" });
    ASSERT_TRUE(newerBase);

    auto app = repo->getLayerItem(*appRef)->info;
    app.base = base->id;
    const auto source = repoRoot / "layersrc-com.example.app";
    std::ofstream{ source / "info.json" } << nlohmann::json(app).dump();
    LayerView prepared;
    ASSERT_TRUE(repo->importLayerDir(LayerDir(source), {}, &prepared));
    ASSERT_TRUE(repo->publishReference(*appRef));
    ASSERT_EQ(prepared.size(), 1);

    auto owner = std::make_unique<RealRepoInstallMock>(repoRoot);
    ASSERT_TRUE(owner->openExisting(makeRepoConfig()));
    auto *repository = owner.get();
    const auto remoteBase = repo->getLayerItem(*newerBase)->info;
    EXPECT_CALL(*repository,
                matchRemoteByPriority(testing::Field(&FuzzyReference::id, app.id), testing::_))
      .WillOnce([](const auto &, const auto &) {
          return utils::error::Result<RemotePackages>{ RemotePackages{} };
      });
    EXPECT_CALL(*repository,
                matchRemoteByPriority(testing::Field(&FuzzyReference::id, base->id), testing::_))
      .WillOnce([&](const auto &, const auto &) {
          RemotePackages packages;
          packages.addPackages(makeRepoConfig().repos.front(), { remoteBase });
          return utils::error::Result<RemotePackages>{ std::move(packages) };
      });
    ImportPackageManager manager(std::move(owner), repoRoot / "running.lock");
    auto action = service::PackageUpdateAction::create({}, false, true, manager, *repository);
    ASSERT_TRUE(action->prepare());

    service::PackageTask task;
    const auto updated = action->doAction(task);
    ASSERT_TRUE(updated) << updated.error().message();
    EXPECT_FALSE(repository->getDefaultView(*newerBase).empty());
}

TEST_F(RealRepoTest, AutomaticPruneRemovesPendingExtraModuleWithUnusedRuntime)
{
    const auto base = importLayer("org.example.base", "1.0.0", "base", "binary", { "files/base" });
    ASSERT_TRUE(base);
    const auto extension =
      importLayer("org.example.ext", "1.0.0", "extension", "binary", { "files/ext" });
    ASSERT_TRUE(extension);
    const auto runtime = Reference::parse("stable:org.deepin.runtime/24/x86_64").value();
    auto sources = moduleSources(runtime, { "binary" }, "runtime");
    auto info = sources.front().directory.info().value();
    info.extensions = std::vector<api::types::v1::ExtensionDefine>{
        { .channel = extension->channel, .directory = "/opt/ext", .name = extension->id }
    };
    std::ofstream(sources.front().directory.path() / "info.json") << nlohmann::json(info);
    ASSERT_TRUE(repo->importLayerDirs(sources));
    stageModules(moduleSources(runtime, { "develop" }, "runtime"));

    auto app = moduleSources(*appRef, { "binary" });
    auto appInfo = app.front().directory.info().value();
    appInfo.base = base->toString();
    appInfo.runtime = runtime.toString();
    std::ofstream(app.front().directory.path() / "info.json") << nlohmann::json(appInfo);
    ASSERT_TRUE(repo->importLayerDirs(app));

    auto *repository = repo.get();
    ImportPackageManager manager(std::move(repo), repoRoot / "running.lock");
    ASSERT_TRUE(manager.pruneUnusedDependencies({ runtime, *extension }));
    ASSERT_FALSE(repository->getDefaultView(runtime).empty());
    auto extra = repository->getLayerItem(runtime, "develop");
    ASSERT_TRUE(extra) << extra.error().message();
    ASSERT_EQ(extra->state, LayerState::CheckingOut);
    ASSERT_FALSE(repository->getDefaultView(*extension).empty());

    service::PackageTask task;
    ASSERT_TRUE(manager.Uninstall(task, *appRef, "binary"));
    EXPECT_TRUE(repository->queryLayers(LayerQuery::all().reference(runtime)).empty());
    EXPECT_TRUE(resolveOstreeRef(*extra).empty());
    EXPECT_TRUE(repository->getDefaultView(*extension).empty());
    EXPECT_FALSE(repository->getDefaultView(*runtimeRef).empty());
}

TEST_F(RealRepoTest, StandaloneRuntimeInstallPrunesOnlyTheDisplacedVersion)
{
    auto app = moduleSources(*appRef, { "binary" });
    auto info = app.front().directory.info().value();
    info.runtime = "stable:org.deepin.runtime";
    std::ofstream(app.front().directory.path() / "info.json") << nlohmann::json(info);
    ASSERT_TRUE(repo->importLayerDirs(app));

    const auto unused = Reference::parse("stable:org.deepin.runtime/22/x86_64").value();
    const auto next = Reference::parse("stable:org.deepin.runtime/24/x86_64").value();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(unused, { "binary" }, "runtime")));
    const auto requirement = FuzzyReference::parse("stable:org.deepin.runtime//x86_64").value();
    ASSERT_EQ(repo->resolveLocal(requirement, LocalResolvePolicy::Requirement).value(),
              *runtimeRef);
    auto sources = moduleSources(next, { "binary" }, "runtime");
    const auto nextInfo = sources.front().directory.info().value();
    stageModules(sources);

    auto owner = std::make_unique<RealRepoInstallMock>(repoRoot);
    ASSERT_TRUE(owner->openExisting(makeRepoConfig()));
    auto *repository = owner.get();
    RemotePackages packages;
    packages.addPackages(makeRepoConfig().repos.front(), { nextInfo });
    EXPECT_CALL(*repository, matchRemoteByPriority(testing::_, testing::_))
      .WillOnce(testing::Return(std::move(packages)));
    ImportPackageManager manager(std::move(owner), repoRoot / "running.lock");
    auto action =
      service::RefInstallationAction::create(FuzzyReference::parse(next.toString()).value(),
                                             { "binary" },
                                             manager,
                                             *repository,
                                             {},
                                             std::nullopt);
    ASSERT_TRUE(action->prepare());
    service::PackageTask task;
    auto installed = action->doAction(task);
    ASSERT_TRUE(installed) << installed.error().message();
    EXPECT_EQ(repository->resolveLocal(requirement, LocalResolvePolicy::Requirement).value(), next);
    EXPECT_TRUE(repository->getDefaultView(*runtimeRef).empty());
    EXPECT_FALSE(repository->getDefaultView(next).empty());
    EXPECT_FALSE(repository->getDefaultView(unused).empty());
    EXPECT_FALSE(repository->getDefaultView(*appRef).empty());
}

TEST_F(RealRepoTest, DependencyOnlyUpgradeKeepsUnrelatedReadyAndPendingLayers)
{
    const auto old = repo->getLayerItem(*runtimeRef).value();
    auto app = moduleSources(*appRef, { "binary" });
    auto info = app.front().directory.info().value();
    info.base = "stable:org.deepin.runtime";
    std::ofstream(app.front().directory.path() / "info.json") << nlohmann::json(info);
    ASSERT_TRUE(repo->importLayerDirs(app));

    const auto next = Reference::parse("stable:org.deepin.runtime/24/x86_64").value();
    const auto pending = Reference::parse("stable:org.example.pending/1.0.0/x86_64").value();
    const auto unrelated = Reference::parse("other:org.deepin.runtime/23/x86_64").value();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(unrelated, { "binary" }, "runtime")));
    stageModules(moduleSources(pending, { "binary" }));
    auto sources = moduleSources(next, { "binary" }, "runtime");
    const auto nextInfo = sources.front().directory.info().value();
    stageModules(sources);

    auto owner = std::make_unique<RealRepoInstallMock>(repoRoot);
    ASSERT_TRUE(owner->openExisting(makeRepoConfig()));
    auto *repository = owner.get();
    RemotePackages packages;
    packages.addPackages(makeRepoConfig().repos.front(), { nextInfo });
    EXPECT_CALL(*repository, matchRemoteByPriority(testing::_, testing::_))
      .WillOnce(testing::Return(std::move(packages)));
    ImportPackageManager manager(std::move(owner), repoRoot / "running.lock");
    auto action = service::PackageUpdateAction::create({}, true, false, manager, *repository);
    ASSERT_TRUE(action->prepare());
    service::PackageTask task;
    auto updated = action->doAction(task);
    ASSERT_TRUE(updated) << updated.error().message();
    EXPECT_FALSE(repository->getLayerItem(*runtimeRef));
    EXPECT_FALSE(repository->getDefaultView(next).empty());
    EXPECT_FALSE(repository->getDefaultView(unrelated).empty());
    EXPECT_FALSE(repository->getDefaultView(*appRef).empty());
    const auto staged = repository->getLayerItem(pending);
    ASSERT_TRUE(staged) << staged.error().message();
    EXPECT_EQ(staged->state, LayerState::CheckingOut);

    // Dropping a layer removes its ref immediately, while object collection runs later.
    EXPECT_TRUE(resolveOstreeRef(old).empty());
    EXPECT_TRUE(hasOstreeCommit(old.commit));
    ASSERT_TRUE(repository->cleanOrphans());
    EXPECT_FALSE(hasOstreeCommit(old.commit));
    EXPECT_TRUE(hasOstreeCommit(staged->commit));
    EXPECT_FALSE(repository->getDefaultView(next).empty());
}

TEST_F(RealRepoTest, UpdateCompletesLocallyPendingModulesMissingFromRemote)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "locale" })));
    ASSERT_TRUE(repo->publishReference(*appRef));
    const auto target = Reference::parse("stable:" + appRef->id + "/2.0.0/x86_64").value();
    auto sources = moduleSources(target, { "binary", "locale" });
    auto binary = repo->getLayerItem(*appRef)->info;
    binary.version = target.version.toString();
    binary.base = runtimeRef->toString();
    std::ofstream(sources.front().directory.path() / "info.json") << nlohmann::json(binary).dump();
    stageModules(sources);

    for (const auto *module : { "binary", "locale" }) {
        const auto pending = repo->getLayerItem(target, module);
        ASSERT_TRUE(pending) << pending.error().message();
        ASSERT_EQ(pending->state, LayerState::CheckingOut);
    }
    const auto runtimeInfo = repo->getLayerItem(*runtimeRef)->info;

    auto owner = std::make_unique<RealRepoInstallMock>(repoRoot);
    ASSERT_TRUE(owner->openExisting(makeRepoConfig()));
    auto *repository = owner.get();
    EXPECT_CALL(*repository, matchRemoteByPriority(testing::_, testing::_))
      .Times(2)
      .WillRepeatedly([&](const FuzzyReference &query, const auto &) {
          RemotePackages packages;
          packages.addPackages(makeRepoConfig().repos.front(),
                               { query.id == target.id ? binary : runtimeInfo });
          return utils::error::Result<RemotePackages>{ std::move(packages) };
      });
    ImportPackageManager manager(std::move(owner), repoRoot / "running.lock");
    auto action = service::PackageUpdateAction::create({}, false, true, manager, *repository);
    ASSERT_TRUE(action->prepare());
    service::PackageTask task;
    auto updated = action->doAction(task);
    ASSERT_TRUE(updated) << updated.error().message();
    EXPECT_FALSE(task.isTaskDone());
    EXPECT_EQ(repository->getLayerItem(target, "locale")->state, LayerState::Ready);
    const auto active = repository->getDefaultView(target);
    ASSERT_EQ(active.size(), 2);
    EXPECT_FALSE(repository->getLayerItem(*appRef));
}

TEST_F(RealRepoTest, UpgradeInheritsOnlyTheDefaultViewModules)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "locale" })));
    ASSERT_TRUE(repo->publishReference(*appRef));
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "develop" })));
    ASSERT_TRUE(isAvailable(*repo->getLayerItem(*appRef, "develop")));
    ASSERT_EQ(repo->getDefaultView(*appRef).size(), 3);
    auto binary = repo->getLayerItem(*appRef)->info;
    binary.version = "2.0.0";
    auto locale = binary;
    locale.packageInfoV2Module = "locale";
    auto develop = binary;
    develop.packageInfoV2Module = "develop";
    auto owner = std::make_unique<RealRepoInstallMock>(repoRoot);
    ASSERT_TRUE(owner->openExisting(makeRepoConfig()));
    auto *repository = owner.get();
    EXPECT_CALL(*repository, matchRemoteByPriority(testing::_, testing::_))
      .WillOnce([&](auto &&...) {
          RemotePackages packages;
          packages.addPackages(makeRepoConfig().repos.front(), { binary, locale, develop });
          return utils::error::Result<RemotePackages>{ std::move(packages) };
      });
    ImportPackageManager manager(std::move(owner), repoRoot / "running.lock");
    std::optional<Reference> local = *appRef;
    auto selected = manager.needToUpgrade(
      FuzzyReference::create(appRef->channel, appRef->id, std::nullopt, appRef->arch).value(),
      local);
    ASSERT_TRUE(selected) << selected.error().message();
    ASSERT_TRUE(selected->has_value());
    EXPECT_THAT(selected->value().modules,
                testing::UnorderedElementsAre("binary", "develop", "locale"));
}

TEST_F(RealRepoTest, UpgradeOnlyInheritsReadyModules)
{
    ASSERT_TRUE(repo->publishReference(*appRef));
    auto binary = repo->getLayerItem(*appRef)->info;
    auto develop = binary;
    develop.packageInfoV2Module = "develop";
    const auto source = repoRoot / "layersrc-com.example.app";
    std::ofstream(source / "info.json") << nlohmann::json(develop).dump();
    fs::rename(repoRoot / "entries", repoRoot / "entries-saved");
    std::ofstream(repoRoot / "entries") << "block new module export";
    EXPECT_FALSE(repo->importLayerDir(LayerDir(source)));
    fs::remove(repoRoot / "entries");
    fs::rename(repoRoot / "entries-saved", repoRoot / "entries");

    const auto newerRef = Reference::parse("stable:com.example.app/2.0.0/x86_64").value();
    stageModules(moduleSources(newerRef, { "binary", "develop" }));

    EXPECT_EQ(repo->getModuleList(*appRef), (std::vector<std::string>{ "binary" }));
    EXPECT_EQ(repo->getLayerItem(*appRef, "develop")->state, LayerState::CheckingOut);
    EXPECT_EQ(repo->getLayerItem(newerRef, "develop")->state, LayerState::CheckingOut);

    auto mock = std::make_unique<RealRepoInstallMock>(repoRoot);
    ASSERT_TRUE(mock->openExisting(makeRepoConfig()));
    auto *repository = mock.get();
    EXPECT_CALL(*repository, matchRemoteByPriority(::testing::_, ::testing::_))
      .Times(2)
      .WillRepeatedly([&](const auto &, const auto &) {
          RemotePackages remote;
          remote.addPackages(makeRepoConfig().repos.front(), { binary, develop });
          return utils::error::Result<RemotePackages>{ std::move(remote) };
      });
    service::PackageManager manager(std::move(mock), nullptr, nullptr);
    auto fuzzy = FuzzyReference::parse("stable:com.example.app").value();
    std::optional<Reference> local{ *appRef };
    auto sameVersion = manager.needToUpgrade(fuzzy, local, true);
    ASSERT_TRUE(sameVersion);
    EXPECT_FALSE(sameVersion->has_value());

    binary.version = newerRef.version.toString();
    develop.version = binary.version;
    auto upgrade = manager.needToUpgrade(fuzzy, local, true);
    ASSERT_TRUE(upgrade);
    ASSERT_TRUE(upgrade->has_value());
    EXPECT_EQ(upgrade->value().reference, newerRef);
    EXPECT_THAT(upgrade->value().modules, ::testing::ElementsAre("binary"));
}

TEST_F(RealRepoTest, BuilderFullBuildPreservesOtherAppReferences)
{
    const auto other = Reference::parse("testing:com.example.app/1.0.0/arm64").value();
    auto next = Reference::parse("testing:com.example.app/2.0.0/x86_64").value();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(other, { "binary" })));
    auto sources = moduleSources(next, { "binary", "locale" });
    ASSERT_TRUE(repo->publishReference(*appRef));
    ASSERT_TRUE(repo->importLayerDirs(sources,
                                      nullptr,
                                      AppVersionPolicy::KeepAll,
                                      /*replaceModuleSet=*/true));
    EXPECT_FALSE(repo->getDefaultView(*appRef).empty());
    expectRunnableModules(*repo, next, 2);
    EXPECT_FALSE(repo->getDefaultView(other).empty());
    ASSERT_TRUE(repo->publishReference(*appRef));
    auto loaded = OSTreeRepo::loadFromPath(repoRoot);
    ASSERT_TRUE(loaded);
    EXPECT_FALSE((*loaded)->getDefaultView(*appRef).empty());
    expectRunnableModules(**loaded, next, 2);
}

TEST_F(RealRepoTest, AppVersionPolicyAppliesOnlyToTheCurrentInstall)
{
    const auto next = Reference::parse("testing:com.example.app/2.0.0/x86_64").value();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(next, { "binary" })));
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(next, { "locale" }),
                                      nullptr,
                                      AppVersionPolicy::ReplaceOthers));
    EXPECT_TRUE(repo->getDefaultView(*appRef).empty());
    expectRunnableModules(*repo, next, 2);

    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "binary" })));
    expectRunnableModules(*repo, *appRef, 1);
    expectRunnableModules(*repo, next, 2);
}

TEST_F(RealRepoTest, FailedAppSwitchCommitKeepsPreviousVersionUntilRetry)
{
    ASSERT_TRUE(repo->publishReference(*appRef));
    const auto target = Reference::parse("stable:com.example.app/2.0.0/x86_64").value();
    stageModules(moduleSources(target, { "binary", "develop" }));
    const auto before = readCache();
    auto *repository = repo.get();
    ImportPackageManager manager(std::move(repo), repoRoot / "running.lock");

    // Both modules are already staged, so the next write is the version switch.
    ASSERT_TRUE(fs::create_directory(repoRoot / "temp-states.json"));
    service::Task task;
    auto downloads = manager.createDownloadSession(task, {});
    EXPECT_FALSE(manager.installRef(task, target, { "binary", "develop" }, downloads));
    EXPECT_EQ(readCache(), before);
    EXPECT_TRUE(repository->getDefaultView(target).empty());

    ASSERT_TRUE(fs::remove(repoRoot / "temp-states.json"));
    service::Task retry;
    auto retryDownloads = manager.createDownloadSession(retry, {});
    ASSERT_TRUE(manager.installRef(retry, target, { "binary", "develop" }, retryDownloads));
    EXPECT_TRUE(repository->getDefaultView(*appRef).empty());
    expectRunnableModules(*repository, target, 2);
}

TEST_F(RealRepoTest, PackageManagerSwitchesAllModulesBeforePublicationAndCleanup)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "develop" })));
    ASSERT_TRUE(repo->publishReference(*appRef));
    const auto previous = repo->getDefaultView(*appRef);
    ASSERT_EQ(previous.size(), 2);
    const auto target = Reference::parse("testing:com.example.app/0.9.0/x86_64").value();
    auto sources = moduleSources(target, { "binary", "locale" });
    auto *repository = repo.get();
    ImportPackageManager manager(std::move(repo), repoRoot / "running.lock");

    fs::rename(repoRoot / "entries", repoRoot / "entries-saved");
    std::ofstream(repoRoot / "entries") << "interrupt signature export";
    ASSERT_FALSE(manager.importLayers(target, sources));
    ASSERT_TRUE(fs::remove(repoRoot / "entries"));
    fs::rename(repoRoot / "entries-saved", repoRoot / "entries");
    auto before = OSTreeRepo::loadFromPath(repoRoot);
    ASSERT_TRUE(before);
    expectRunnableModules(**before, *appRef, 2);
    EXPECT_TRUE((*before)->getDefaultView(target).empty());

    ASSERT_TRUE(manager.importLayers(target, sources));
    EXPECT_TRUE(repository->getDefaultView(*appRef).empty());
    expectRunnableModules(*repository, target, 2);
    manager.failLock = true;
    ASSERT_TRUE(manager.cleanupOtherAppVersions(target));

    auto after = OSTreeRepo::loadFromPath(repoRoot);
    ASSERT_TRUE(after);
    EXPECT_TRUE((*after)->getDefaultView(*appRef).empty());
    expectRunnableModules(**after, target, 2);
    auto selected = (*after)->resolveLocal(
      FuzzyReference::parse(appRef->id).value().withFallbackArch(target.arch));
    ASSERT_TRUE(selected);
    EXPECT_EQ(*selected, target);
    for (const auto &old : previous) {
        auto retired = (*after)->queryLayers(LayerQuery::all()
                                               .state(LayerState::Ready)
                                               .reference(*appRef)
                                               .module(old.info.packageInfoV2Module)
                                               .commit(old.commit));
        ASSERT_EQ(retired.size(), 1U);
        EXPECT_TRUE(retired.front().deleted.value_or(false));
        EXPECT_TRUE(fs::exists(repoRoot / "layers" / old.commit));
    }

    manager.failLock = false;
    ASSERT_TRUE(manager.pruneUnused());
    EXPECT_TRUE(repository->queryLayers(LayerQuery::all().reference(*appRef)).empty());
    expectRunnableModules(*repository, target, 2);
}

TEST_F(RealRepoTest, PruneKeepsHighestReadyAppVersionPerArchitectureRegardlessOfPublication)
{
    const auto next = Reference::parse("testing:com.example.app/2.0.0/x86_64").value();
    const auto otherArch = Reference::parse("stable:com.example.app/1.0.0/arm64").value();
    ASSERT_TRUE(repo->publishReference(*appRef));
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(next, { "binary", "locale" })));
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(otherArch, { "binary" })));

    auto *repository = repo.get();
    ImportPackageManager manager(std::move(repo), repoRoot / "running.lock");
    auto pruned = manager.pruneUnused();
    ASSERT_TRUE(pruned) << pruned.error().message();
    EXPECT_TRUE(repository->queryLayers(LayerQuery::all().reference(*appRef)).empty());
    expectRunnableModules(*repository, next, 2);
    expectRunnableModules(*repository, otherArch, 1);
}

TEST_F(RealRepoTest, PruneKeepsOnlyTheDeclaredRuntimeChannel)
{
    auto appSources = moduleSources(*appRef, { "binary" });
    auto appInfo = appSources.front().directory.info();
    ASSERT_TRUE(appInfo);
    appInfo->runtime = runtimeRef->toString();
    std::ofstream(appSources.front().directory.path() / "info.json")
      << nlohmann::json(*appInfo).dump();
    ASSERT_TRUE(repo->importLayerDirs(appSources));

    const auto testingRuntime = Reference::parse("testing:org.deepin.runtime/23/x86_64").value();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(testingRuntime, { "binary" }, "runtime")));
    expectRunnableModules(*repo, *runtimeRef, 1);
    expectRunnableModules(*repo, testingRuntime, 1);

    auto *repository = repo.get();
    ImportPackageManager manager(std::move(repo), repoRoot / "running.lock");
    auto pruned = manager.pruneUnused();
    ASSERT_TRUE(pruned) << pruned.error().message();
    expectRunnableModules(*repository, *runtimeRef, 1);
    EXPECT_TRUE(repository->getDefaultView(testingRuntime).empty());
    EXPECT_FALSE(repository->getDefaultView(*appRef).empty());
}

TEST_F(RealRepoTest, NonAppVersionsAreReadyTogetherWithoutExportingAppEntries)
{
    EXPECT_FALSE(repo->getDefaultView(*runtimeRef).empty());
    ASSERT_TRUE(repo->publishReference(*appRef));
    const auto appEntries = repoRoot / "entries/share/applications/com.example.app.desktop";
    // Keep an existing published entry without depending on the host's export configuration.
    fs::create_directories(appEntries.parent_path());
    fs::create_symlink(repo->getLayerDir(*appRef)->path()
                         / "files/share/applications/com.example.app.desktop",
                       appEntries);
    ASSERT_TRUE(fs::exists(appEntries));
    const auto appTarget = fs::read_symlink(appEntries);
    const auto newer =
      importLayer("org.deepin.runtime",
                  "24",
                  "runtime",
                  "binary",
                  { "files/usr/lib/new.so", "entries/share/applications/nonapp.desktop" });
    ASSERT_TRUE(newer);
    ASSERT_TRUE(repo->publishReference(*newer));
    EXPECT_FALSE(repo->getDefaultView(*runtimeRef).empty());
    EXPECT_FALSE(fs::exists(repoRoot / "entries/share/applications/nonapp.desktop"));
    EXPECT_EQ(fs::read_symlink(appEntries), appTarget);
    EXPECT_EQ(repo
                ->resolveLocal(FuzzyReference::parse("stable:org.deepin.runtime//x86_64").value(),
                               LocalResolvePolicy::Requirement)
                ->toString(),
              newer->toString());

    EXPECT_FALSE(repo->getDefaultView(*runtimeRef).empty());
    ASSERT_TRUE(repo->remove(*newer, { "binary" }, RemoveMode::Immediate));
    EXPECT_FALSE(repo->getDefaultView(*runtimeRef).empty());
}

TEST_F(RealRepoTest, NonAppExtraModulesCanBeInstalledOnAnyReadyVersion)
{
    std::vector<std::pair<Reference, Reference>> versions;
    for (const auto &kind : { "base", "runtime" }) {
        for (const auto &module : { "binary", "runtime" }) {
            SCOPED_TRACE(kind);
            const auto id = std::string("org.example.") + kind + "." + module;
            const auto older = importLayer(id, "1.0.0", kind, module, { "files/older" });
            ASSERT_TRUE(older);
            const auto newer = importLayer(id, "2.0.0", kind, module, { "files/newer" });
            ASSERT_TRUE(newer);
            ASSERT_EQ(repo
                        ->resolveLocal(FuzzyReference::parse("stable:" + id + "//x86_64").value(),
                                       LocalResolvePolicy::Requirement)
                        .value(),
                      *newer);
            auto sources = moduleSources(*older, { "develop" }, kind);
            fs::rename(repoRoot / "entries", repoRoot / "saved");
            std::ofstream(repoRoot / "entries") << "blocked";
            ASSERT_FALSE(repo->importLayerDirs(sources));
            fs::remove(repoRoot / "entries");
            fs::rename(repoRoot / "saved", repoRoot / "entries");
            versions.emplace_back(*older, *newer);
        }
    }

    auto *repository = repo.get();
    ImportPackageManager manager(std::move(repo), repoRoot / "running.lock");
    for (const auto &[older, newer] : versions) {
        SCOPED_TRACE(older.toString());
        auto action =
          service::RefInstallationAction::create(FuzzyReference::parse(older.toString()).value(),
                                                 { "develop" },
                                                 manager,
                                                 *repository,
                                                 {},
                                                 std::nullopt);
        service::PackageTask task;
        ASSERT_TRUE(action->prepare());
        auto installed = action->doAction(task);
        ASSERT_TRUE(installed) << installed.error().message();
        EXPECT_TRUE(isAvailable(*repository->getLayerItem(newer)));
        EXPECT_TRUE(
          fs::exists(repository->getLayerDir(older, "develop")->path() / "files/develop"));
    }
}

TEST_F(RealRepoTest, CrossChannelUpgradeSwitchesVersionAndRemovesThePreviousVersion)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "locale" })));
    ASSERT_TRUE(repo->publishReference(*appRef));
    const auto target = Reference::parse("testing:com.example.app/2.0.0/x86_64").value();
    auto sources = moduleSources(target, { "binary", "locale" });
    setAppCommand(sources.front());
    stageModules(sources);
    auto owner = std::make_unique<RealRepoInstallMock>(repoRoot);
    ASSERT_TRUE(owner->openExisting(makeRepoConfig()));
    auto *repository = owner.get();
    RemotePackages remote;
    remote.addPackages(
      makeRepoConfig().repos.front(),
      { repository->getLayerItem(target)->info, repository->getLayerItem(target, "locale")->info });
    EXPECT_CALL(*repository, matchRemoteByPriority(testing::_, testing::_))
      .WillOnce(testing::Return(std::move(remote)));
    ImportPackageManager manager(std::move(owner), repoRoot / "running.lock");

    auto action =
      service::RefInstallationAction::create(FuzzyReference::parse(target.toString()).value(),
                                             { "binary" },
                                             manager,
                                             *repository,
                                             { .noAutoPrune = true, .skipInteraction = true },
                                             std::nullopt);
    service::PackageTask task;
    auto installed = action->doAction(task);
    ASSERT_TRUE(installed) << installed.error().message();
    EXPECT_TRUE(fs::is_symlink(repoRoot / "entries/bin" / target.id));
    EXPECT_THAT(repository->getModuleList(target), testing::ElementsAre("binary", "locale"));
    EXPECT_TRUE(repository->queryLayers(LayerQuery::all().reference(*appRef)).empty());
    EXPECT_FALSE(repository->getDefaultView(*runtimeRef).empty());
}

TEST_F(RealRepoTest, ForcedDowngradeCanSwitchToAnAlreadyReadyVersion)
{
    auto sources = moduleSources(*appRef, { "binary" });
    setAppCommand(sources.front());
    ASSERT_TRUE(repo->importLayerDirs(sources));
    const auto current = Reference::parse("stable:com.example.app/2.0.0/x86_64").value();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(current, { "binary" })));
    auto owner = std::make_unique<RealRepoInstallMock>(repoRoot);
    ASSERT_TRUE(owner->openExisting(makeRepoConfig()));
    auto *repository = owner.get();
    EXPECT_CALL(*repository, matchRemoteByPriority(testing::_, testing::_)).Times(0);
    ImportPackageManager manager(std::move(owner), repoRoot / "running.lock");
    ASSERT_EQ(manager.findCurrentAppRef(appRef->id, appRef->arch.toString()).value(), current);
    auto action = service::RefInstallationAction::create(
      FuzzyReference::parse(appRef->toString()).value(),
      { "binary" },
      manager,
      *repository,
      { .force = true, .noAutoPrune = true, .skipInteraction = true },
      std::nullopt);
    service::PackageTask task;
    auto installed = action->doAction(task);
    ASSERT_TRUE(installed) << installed.error().message();
    EXPECT_TRUE(repository->getDefaultView(current).empty());
    expectRunnableModules(*repository, *appRef, 1);
    EXPECT_TRUE(fs::is_symlink(repoRoot / "entries/bin" / appRef->id));
}

TEST_F(RealRepoTest, CrossChannelDowngradeRequiresChannelConfirmationOnly)
{
    ASSERT_TRUE(repo->publishReference(*appRef));
    const auto target = Reference::parse("testing:com.example.app/0.9.0/x86_64").value();
    stageModules(moduleSources(target, { "binary" }));
    auto owner = std::make_unique<RealRepoInstallMock>(repoRoot);
    ASSERT_TRUE(owner->openExisting(makeRepoConfig()));
    auto *repository = owner.get();
    ImportPackageManager manager(std::move(owner), repoRoot / "running.lock");
    for (const auto *reply : { "no", "yes" }) {
        SCOPED_TRACE(reply);
        RemotePackages candidates;
        candidates.addPackages(makeRepoConfig().repos.front(),
                               { repository->getLayerItem(target)->info });
        EXPECT_CALL(*repository, matchRemoteByPriority(testing::_, testing::_))
          .WillOnce(testing::Return(std::move(candidates)));
        auto action =
          service::RefInstallationAction::create(FuzzyReference::parse(target.toString()).value(),
                                                 { "binary" },
                                                 manager,
                                                 *repository,
                                                 { .noAutoPrune = true },
                                                 std::nullopt);
        service::PackageTask task;
        int prompts = 0;
        QObject::connect(
          &task,
          &service::PackageTask::RequestInteraction,
          [&](const QString &id, int type, const QVariantMap &message) {
              ++prompts;
              EXPECT_EQ(type,
                        static_cast<int>(api::types::v1::InteractionMessageType::UseNewChannel));
              EXPECT_EQ(message.value("LocalRef").toString().toStdString(), appRef->toString());
              EXPECT_EQ(message.value("RemoteRef").toString().toStdString(), target.toString());
              task.ReplyInteraction(id, { { "action", QString::fromLatin1(reply) } });
          });
        auto installed = action->doAction(task);
        ASSERT_EQ(prompts, 1);
        if (std::string(reply) == "yes") {
            ASSERT_TRUE(installed) << installed.error().message();
            expectRunnableModules(*repository, target, 1);
            EXPECT_TRUE(repository->queryLayers(LayerQuery::all().reference(*appRef)).empty());
        } else {
            EXPECT_FALSE(installed);
            expectRunnableModules(*repository, *appRef, 1);
            EXPECT_TRUE(repository->getDefaultView(target).empty());
        }
    }
}

TEST_F(RealRepoTest, ExplicitChannelSelectsRemoteMainDespiteSameLocalVersion)
{
    ASSERT_TRUE(repo->publishReference(*appRef));
    const auto target = Reference::parse("testing:com.example.app/1.0.0/x86_64").value();
    stageModules(moduleSources(target, { "binary" }));

    auto owner = std::make_unique<RealRepoInstallMock>(repoRoot);
    ASSERT_TRUE(owner->openExisting(makeRepoConfig()));
    auto *repository = owner.get();
    RemotePackages candidates;
    candidates.addPackages(makeRepoConfig().repos.front(), { repo->getLayerItem(target)->info });
    EXPECT_CALL(*repository, matchRemoteByPriority(testing::_, testing::_))
      .WillOnce([&](const FuzzyReference &query, const auto &) {
          EXPECT_EQ(query.toString(), target.toString());
          return utils::error::Result<RemotePackages>{ std::move(candidates) };
      });
    ImportPackageManager manager(std::move(owner), repoRoot / "running.lock");
    auto action =
      service::RefInstallationAction::create(FuzzyReference::parse(target.toString()).value(),
                                             { "binary" },
                                             manager,
                                             *repository,
                                             { .noAutoPrune = true, .skipInteraction = true },
                                             std::nullopt);
    service::PackageTask task;
    auto installed = action->doAction(task);
    ASSERT_TRUE(installed) << installed.error().message();
    expectRunnableModules(*repository, target, 1);
    EXPECT_TRUE(repository->queryLayers(LayerQuery::all().reference(*appRef)).empty());
}

TEST_F(RealRepoTest, SameVersionChannelSwitchPreservesOtherArchitectures)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "develop" })));
    ASSERT_TRUE(repo->publishReference(*appRef));
    const auto target = Reference::parse("testing:com.example.app/1.0.0/x86_64").value();
    const auto otherArch = Reference::parse("stable:com.example.app/1.0.0/arm64").value();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(otherArch, { "binary" })));

    auto *repository = repo.get();
    ImportPackageManager manager(std::move(repo), repoRoot / "running.lock");
    ASSERT_TRUE(manager.importLayers(target, moduleSources(target, { "binary" })));
    EXPECT_TRUE(repository->getDefaultView(*appRef).empty());
    EXPECT_TRUE(isAvailable(*repository->getLayerItem(otherArch)));
    auto activated = manager.publishRef(target, repository->getDefaultView(target));
    ASSERT_TRUE(activated) << activated.error().message();

    auto cleaned = manager.cleanupOtherAppVersions(target);
    ASSERT_TRUE(cleaned) << cleaned.error().message();
    EXPECT_TRUE(*cleaned);
    EXPECT_TRUE(repository->queryLayers(LayerQuery::all().reference(*appRef)).empty());
    EXPECT_TRUE(isAvailable(*repository->getLayerItem(otherArch)));
    EXPECT_FALSE(repository->getDefaultView(*runtimeRef).empty());
}

TEST_F(RealRepoTest, BuilderImportCleansReplacedLayerAndKeepsOtherModules)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "develop" })));
    stageModules(moduleSources(*appRef, { "locale" }));
    const auto pending = repo->getLayerItem(*appRef, "locale").value();
    ASSERT_EQ(pending.state, LayerState::CheckingOut);
    const auto oldBinary = repo->getLayerItem(*appRef).value();
    auto sources = moduleSources(*appRef, { "binary" });
    std::ofstream(sources.front().directory.path() / "files/replacement") << "new";

    ASSERT_TRUE(builder::Builder::importFromFile(*repo, sources.front().directory.path()));

    auto current = repo->getLayerItem(*appRef);
    ASSERT_TRUE(current);
    EXPECT_NE(current->commit, oldBinary.commit);
    EXPECT_FALSE(fs::exists(repoRoot / "layers" / oldBinary.commit));
    EXPECT_FALSE(hasOstreeCommit(oldBinary.commit));
    EXPECT_FALSE(repo->getLayerItem(*appRef, "locale"));
    EXPECT_FALSE(fs::exists(repoRoot / "layers" / pending.commit));
    EXPECT_FALSE(hasOstreeCommit(pending.commit));
    EXPECT_TRUE(isAvailable(*repo->getLayerItem(*appRef, "develop")));
    EXPECT_EQ(repo->getDefaultView(*appRef).size(), 2);
}

TEST_F(RealRepoTest, ExtraModulesCannotSwitchChannelsOrLeavePendingContent)
{
    const auto target = Reference::parse("testing:com.example.app/1.0.0/x86_64").value();
    auto extra = moduleSources(target, { "develop" });
    const auto before = readCache();
    auto imported = builder::Builder::importFromFile(*repo, extra.front().directory.path());
    ASSERT_FALSE(imported);
    EXPECT_THAT(imported.error().message(), testing::HasSubstr("Channel mismatch"));
    EXPECT_THAT(imported.error().message(), testing::HasSubstr("stable"));
    EXPECT_THAT(imported.error().message(), testing::HasSubstr("testing"));

    auto direct = repo->importLayerDirs(extra);
    ASSERT_FALSE(direct);
    EXPECT_THAT(direct.error().message(), testing::HasSubstr("Channel mismatch"));

    service::Task task;
    auto prepared = repo->prepareModules(task, target, { "develop" }, {});
    ASSERT_FALSE(prepared);
    EXPECT_THAT(prepared.error().message(), testing::HasSubstr("Channel mismatch"));
    EXPECT_EQ(readCache(), before);
    EXPECT_TRUE(repo->queryLayers(LayerQuery::all().reference(target)).empty());
    expectRunnableModules(*repo, *appRef, 1);
}

TEST_F(RealRepoTest, ExtraModuleWritersRecheckTheMainModuleAfterPreflight)
{
    auto importer = OSTreeRepo::loadFromPath(repoRoot);
    auto downloader = OSTreeRepo::loadFromPath(repoRoot);
    ASSERT_TRUE(importer);
    ASSERT_TRUE(downloader);
    ASSERT_TRUE((*importer)->checkExtraModuleInstall(*appRef));
    ASSERT_TRUE((*downloader)->checkExtraModuleInstall(*appRef));

    const auto target = Reference::parse("testing:com.example.app/1.0.0/x86_64").value();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(target, { "binary" }),
                                      nullptr,
                                      AppVersionPolicy::ReplaceOthers));
    ASSERT_TRUE(repo->getDefaultView(*appRef).empty());
    const auto before = readCache();
    auto imported = (*importer)->importLayerDirs(moduleSources(*appRef, { "develop" }));
    ASSERT_FALSE(imported);
    EXPECT_THAT(imported.error().message(), testing::HasSubstr("Channel mismatch"));
    service::Task task;
    auto prepared = (*downloader)->prepareModules(task, *appRef, { "develop" }, {});
    ASSERT_FALSE(prepared);
    EXPECT_THAT(prepared.error().message(), testing::HasSubstr("Channel mismatch"));
    EXPECT_EQ(readCache(), before);
    expectRunnableModules(**importer, target, 1);
    expectRunnableModules(**downloader, target, 1);
}

TEST_F(RealRepoTest, BuilderRejectsExtraLayerFromAnotherChannelBeforeUnpacking)
{
    const auto target = Reference::parse("testing:com.example.app/1.0.0/x86_64").value();
    const auto info = moduleSources(target, { "develop" }).front().directory.info();
    ASSERT_TRUE(info);
    const auto header = nlohmann::json{ { "version", "1" }, { "info", *info } }.dump();
    // A header without a payload would fail if the importer attempted to unpack it.
    const auto path = repoRoot / "extra.layer";
    QFile file(QString::fromStdString(path.string()));
    ASSERT_TRUE(file.open(QIODevice::WriteOnly));
    file.write(package::magicNumber());
    QDataStream stream(&file);
    stream.setByteOrder(QDataStream::LittleEndian);
    stream << static_cast<quint32>(header.size());
    file.write(header.data(), header.size());
    file.close();

    auto imported = builder::Builder::importFromFile(*repo, path);
    ASSERT_FALSE(imported);
    EXPECT_THAT(imported.error().message(), testing::HasSubstr("Channel mismatch"));
    EXPECT_TRUE(repo->queryLayers(LayerQuery::all().reference(target)).empty());
}

TEST_F(RealRepoTest, BuilderImportKeepsChannelsWithIndependentModules)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "develop" })));
    const auto target = Reference::parse("testing:com.example.app/1.0.0/x86_64").value();
    auto sources = moduleSources(target, { "binary" });
    stageModules(sources);
    expectRunnableModules(*repo, *appRef, 2);
    EXPECT_TRUE(repo->getDefaultView(target).empty());

    ASSERT_TRUE(builder::Builder::importFromFile(*repo, sources.front().directory.path()));
    auto reopened = OSTreeRepo::loadFromPath(repoRoot);
    ASSERT_TRUE(reopened);
    expectRunnableModules(**reopened, *appRef, 2);
    EXPECT_THAT((*reopened)->getModuleList(target), testing::ElementsAre("binary"));
    auto selected = (*reopened)->resolveLocal(FuzzyReference::parse(target.toString()).value());
    ASSERT_TRUE(selected);
    EXPECT_EQ(*selected, target);
}

TEST_F(RealRepoTest, LegacyRuntimeChannelsCoexistAtTheSameVersion)
{
    const auto old = Reference::parse("stable:org.example.legacy/1.0.0/x86_64").value();
    const auto target = Reference::parse("testing:org.example.legacy/1.0.0/x86_64").value();
    const auto other = Reference::parse("stable:org.example.legacy/2.0.0/x86_64").value();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(old, { "runtime", "develop" }, "runtime")));
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(other, { "runtime" }, "runtime")));
    stageModules(moduleSources(target, { "runtime" }, "runtime"));
    auto *repository = repo.get();
    ImportPackageManager manager(std::move(repo), repoRoot / "running.lock");
    service::Task task;
    auto downloads = manager.createDownloadSession(task, {});
    ASSERT_TRUE(manager.installRef(task, target, { "runtime" }, downloads));
    expectRunnableModules(*repository, old, 2);
    expectRunnableModules(*repository, target, 1);
    expectRunnableModules(*repository, other, 1);
}

TEST_F(RealRepoTest, CleanupInactiveLayersDiscardsOmittedModulesAfterInterruptedBuild)
{
    stageModules(moduleSources(*appRef, { "binary", "develop" }));
    const auto pending = repo->getLayerItem(*appRef, "develop").value();
    ASSERT_EQ(pending.state, LayerState::CheckingOut);
    ASSERT_FALSE(pending.deleted.value_or(false));
    ASSERT_TRUE(fs::exists(repoRoot / "layers" / pending.commit));
    ASSERT_TRUE(hasOstreeCommit(pending.commit));

    auto sources = moduleSources(*appRef, { "binary" });
    LayerView view;
    ASSERT_TRUE(repo->importLayerDirs(sources,
                                      &view,
                                      AppVersionPolicy::KeepAll,
                                      /*replaceModuleSet=*/true));
    ASSERT_EQ(view.size(), 1);
    ASSERT_TRUE(repo->cleanupInactiveLayers(*appRef));

    auto reopened = OSTreeRepo::loadFromPath(repoRoot);
    ASSERT_TRUE(reopened);
    auto remaining = (*reopened)->queryLayers(LayerQuery::all().reference(*appRef));
    ASSERT_EQ(remaining.size(), 1);
    EXPECT_TRUE(isAvailable(remaining.front()));
    EXPECT_EQ(remaining.front().commit, view.front().commit);
    EXPECT_EQ(resolveOstreeRef(remaining.front()), view.front().commit);
    EXPECT_FALSE(fs::exists(repoRoot / "layers" / pending.commit));
    EXPECT_FALSE(hasOstreeCommit(pending.commit));
    expectRunnableModules(**reopened, *appRef, 1);
}

TEST_F(RealRepoTest, BuilderFullBuildCleansOnlyTheExactReference)
{
    const auto otherVersion = Reference::parse("stable:com.example.app/2.0.0/x86_64").value();
    const auto target = Reference::parse("testing:com.example.app/1.0.0/x86_64").value();
    const auto otherArch = Reference::parse("stable:com.example.app/1.0.0/arm64").value();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "develop" })));
    stageModules(moduleSources(*appRef, { "doc" }));
    const auto old = repo->queryLayers(LayerQuery::all().reference(*appRef));
    ASSERT_EQ(old.size(), 3);
    for (const auto &other : { otherVersion, otherArch }) {
        ASSERT_TRUE(repo->importLayerDirs(moduleSources(other, { "binary" })));
        stageModules(moduleSources(other, { "develop" }));
    }

    auto sources = moduleSources(target, { "binary", "locale" });
    ASSERT_TRUE(repo->importLayerDirs(sources,
                                      nullptr,
                                      AppVersionPolicy::KeepAll,
                                      /*replaceModuleSet=*/true));
    expectRunnableModules(*repo, *appRef, 2);
    EXPECT_THAT(repo->getModuleList(target), testing::ElementsAre("binary", "locale"));
    stageModules(moduleSources(target, { "doc" }));
    ASSERT_TRUE(repo->cleanupInactiveLayers(target));
    EXPECT_EQ(repo->queryLayers(LayerQuery::all().reference(*appRef)).size(), old.size());
    EXPECT_EQ(repo->queryLayers(LayerQuery::all().reference(target)).size(), 2);
    expectRunnableModules(*repo, target, 2);
    for (const auto &item : old) {
        EXPECT_TRUE(fs::exists(repoRoot / "layers" / item.commit));
        EXPECT_TRUE(hasOstreeCommit(item.commit));
        if (isAvailable(item)) {
            EXPECT_EQ(resolveOstreeRef(item), item.commit);
        } else {
            // A staged import keeps its commit but has not advanced the branch yet.
            EXPECT_TRUE(resolveOstreeRef(item).empty());
            const auto pending = repo->getLayerItem(*appRef, item.info.packageInfoV2Module);
            ASSERT_TRUE(pending);
            EXPECT_EQ(pending->state, LayerState::CheckingOut);
            EXPECT_EQ(pending->commit, item.commit);
        }
    }
    for (const auto &other : { otherVersion, otherArch }) {
        EXPECT_FALSE(repo->getDefaultView(other).empty());
        auto pending = repo->getLayerItem(other, "develop");
        ASSERT_TRUE(pending);
        EXPECT_EQ(pending->state, LayerState::CheckingOut);
        EXPECT_TRUE(fs::exists(repoRoot / "layers" / pending->commit));
        EXPECT_TRUE(hasOstreeCommit(pending->commit));
    }
}

TEST_F(RealRepoTest, CleanupInactiveLayersRetainsRecordsForRetry)
{
    const auto oldBinary = repo->getLayerItem(*appRef).value();
    stageModules(moduleSources(*appRef, { "develop" }));
    const auto pending = repo->getLayerItem(*appRef, "develop").value();
    auto replacement = moduleSources(*appRef, { "binary" });
    std::ofstream(replacement.front().directory.path() / "files/replacement") << "new";
    ASSERT_TRUE(repo->importLayerDirs(replacement));

    fs::rename(repoRoot / "entries", repoRoot / "entries-saved");
    std::ofstream(repoRoot / "entries") << "block cleanup";
    EXPECT_FALSE(repo->cleanupInactiveLayers(*appRef));

    auto retained = repo->queryLayers(LayerQuery::all().deleted(true).reference(*appRef));
    ASSERT_EQ(retained.size(), 2);
    for (const auto &item : retained) {
        EXPECT_EQ(item.state, LayerState::Removing);
    }
    expectRunnableModules(*repo, *appRef, 1);

    fs::remove(repoRoot / "entries");
    fs::rename(repoRoot / "entries-saved", repoRoot / "entries");
    ASSERT_TRUE(repo->cleanupInactiveLayers(*appRef));
    EXPECT_FALSE(fs::exists(repoRoot / "layers" / oldBinary.commit));
    EXPECT_FALSE(hasOstreeCommit(oldBinary.commit));
    EXPECT_FALSE(fs::exists(repoRoot / "layers" / pending.commit));
    EXPECT_FALSE(hasOstreeCommit(pending.commit));
    EXPECT_EQ(repo->queryLayers(LayerQuery::all().reference(*appRef)).size(), 1);
    expectRunnableModules(*repo, *appRef, 1);
}

TEST_F(RealRepoTest, BuilderImportCommitsReadyModulesWithoutPublishing)
{
    for (const std::string kind : { "base", "runtime", "app" }) {
        const auto ref =
          Reference::parse("stable:org.example.import." + kind + "/1.0.0/x86_64").value();
        for (const auto &module : { "binary", "locale" }) {
            auto sources = moduleSources(ref, { module }, kind);
            if (kind == "app" && repo::isPrimaryModule(module)) {
                setAppCommand(sources.front());
            }
            ASSERT_TRUE(builder::Builder::importFromFile(*repo, sources.front().directory.path()));
            EXPECT_TRUE(isAvailable(*repo->getLayerItem(ref, module)));
            EXPECT_FALSE(fs::exists(repoRoot / "entries/bin" / ref.id));
        }
        EXPECT_THAT(repo->getModuleList(ref), testing::ElementsAre("binary", "locale"));
        auto resolved =
          runtime::ResolvedLayer::create(ref,
                                         *repo,
                                         std::vector<std::string>{ "binary", "locale" });
        ASSERT_TRUE(resolved) << resolved.error().message();
        EXPECT_TRUE(fs::exists(resolved->getFilesDirs().back() / "locale"));
    }
}

TEST_F(RealRepoTest, ImportCommitsAndQueries)
{
    // Both committed layers show up in the cache.
    ASSERT_EQ(repo->queryLayers(LayerQuery::available()).size(), 2);

    // getLayerItem by reference works for the app.
    auto appItem = repo->getLayerItem(*appRef, "binary");
    ASSERT_TRUE(appItem.has_value()) << appItem.error().message();
    EXPECT_EQ(appItem->info.id, "com.example.app");

    // getLayerDir by reference returns an existing directory.
    auto dir = repo->getLayerDir(*appRef, "binary");
    ASSERT_TRUE(dir.has_value()) << dir.error().message();
    EXPECT_TRUE(fs::exists(dir->path() / "info.json"));
    EXPECT_TRUE(fs::exists(dir->path() / "files" / "usr" / "bin" / "hello"));

    // getModuleList returns the binary module.
    auto modules = repo->getModuleList(*appRef);
    EXPECT_EQ(modules, std::vector<std::string>{ "binary" });

    // getLayerCreateTime works for a committed layer.
    auto createTime = repo->getLayerCreateTime(*appItem);
    EXPECT_TRUE(createTime.has_value());
}

TEST_F(RealRepoTest, InstallationResumesEachPersistedStageAfterReload)
{
    for (const auto &[blocker, expected] : std::vector<std::pair<std::string, LayerState>>{
           { "layers", LayerState::CheckingOut },
           { "entries", LayerState::CheckingOut } }) {
        SCOPED_TRACE(blocker);
        const auto source = repoRoot / "layersrc-com.example.app";
        std::ifstream infoInput(source / "info.json");
        auto info = nlohmann::json::parse(infoInput);
        const auto module = "test-" + blocker;
        info["module"] = module;
        std::ofstream(source / "info.json") << info.dump();

        const auto blocked = repoRoot / blocker;
        const auto saved = repoRoot / (blocker + "-saved");
        fs::rename(blocked, saved);
        std::ofstream(blocked) << "block stage without depending on permissions";
        EXPECT_FALSE(repo->importLayerDir(LayerDir(source)));
        auto pending = repo->queryLayers(LayerQuery::all().id(appRef->id).module(module));
        ASSERT_EQ(pending.size(), 1);
        EXPECT_EQ(pending.front().state, expected);
        EXPECT_FALSE(isAvailable(pending.front()));
        fs::remove(blocked);
        fs::rename(saved, blocked);

        const auto commit = pending.front().commit;
        const auto layerPath = repoRoot / "layers" / commit;
        std::optional<fs::file_time_type> deployedAt;
        if (blocker == "entries") {
            deployedAt = fs::last_write_time(layerPath);
        }
        repo.reset();
        auto reopened = OSTreeRepo::loadFromPath(repoRoot);
        ASSERT_TRUE(reopened);
        repo = std::move(*reopened);
        service::Task task;
        auto resumed = repo->prepareModules(task, *appRef, { module }, {});
        ASSERT_TRUE(resumed) << resumed.error().message();
        const auto ready = repo->getLayerItem(*appRef, module);
        ASSERT_TRUE(ready);
        EXPECT_EQ(ready->commit, commit);
        EXPECT_TRUE(isAvailable(*ready));
        if (deployedAt) {
            EXPECT_EQ(fs::last_write_time(layerPath), *deployedAt);
        }
    }
}

TEST_F(RealRepoTest, UnsupportedCacheVersionOrStateDoesNotTriggerRecovery)
{
    std::ifstream input(repoRoot / "states.json");
    const auto original = nlohmann::json::parse(input);
    repo.reset();
    for (const bool futureVersion : { true, false }) {
        auto document = original;
        if (futureVersion) {
            document["version"] = "4";
        } else {
            document["layers"][0]["state"] = "future-state";
        }
        const auto contents = document.dump();
        std::ofstream(repoRoot / "states.json") << contents;
        EXPECT_FALSE(OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig()));
        std::ifstream after(repoRoot / "states.json");
        EXPECT_EQ(std::string(std::istreambuf_iterator<char>(after), {}), contents);
        EXPECT_FALSE(fs::exists(repoRoot / "temp-states.json"));
    }
}

TEST_F(RealRepoTest, VersionOneMigrationPreservesRecordedModulesAndUsesSelectedConfig)
{
    const auto binary = repo->getLayerItem(*appRef).value();
    const auto runtime = repo->getLayerItem(*runtimeRef).value();
    ASSERT_TRUE(importLayer("com.example.app", "1.0.0", "app", "develop", { "files/develop" }));
    const auto develop = repo->getLayerItem(*appRef, "develop").value();
    auto document = readCache();
    auto &layers = document["layers"];
    layers.erase(std::remove_if(layers.begin(),
                                layers.end(),
                                [&](const auto &layer) {
                                    return layer.at("commit") == develop.commit;
                                }),
                 layers.end());
    setOstreeRef(runtime);
    ASSERT_TRUE(fs::remove(repoRoot / "config.yaml"));
    writeLegacyCache(std::move(document), "1");
    repo.reset();

    auto migrated = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(migrated) << migrated.error().message();
    repo = std::move(*migrated);
    EXPECT_EQ(repo->queryLayers(LayerQuery::available()).size(), 2);
    EXPECT_EQ(repo->queryLayers(LayerQuery::all().reference(*appRef)).size(), 1);
    EXPECT_FALSE(repo->getLayerItem(*appRef, "develop"));
    for (const auto &original : { binary, runtime }) {
        const auto ref = Reference::fromPackageInfo(original.info).value();
        auto restored = repo->getLayerItem(ref);
        ASSERT_TRUE(restored);
        EXPECT_EQ(restored->commit, original.commit);
        EXPECT_TRUE(isAvailable(*restored));
        EXPECT_FALSE(restored->deleted.value_or(false));
        auto directory = repo->getLayerDir(ref);
        ASSERT_TRUE(directory);
        EXPECT_TRUE(directory->valid());
    }
    EXPECT_EQ(repo->getDefaultView(*appRef).size(), 1);
    EXPECT_EQ(nlohmann::json(repo->getConfig()), nlohmann::json(makeRepoConfig()));
    EXPECT_TRUE(fs::exists(repoRoot / "config.yaml"));
    EXPECT_EQ(readCache().at("version"), "3");
}

TEST_F(RealRepoTest, LegacyMigrationUsesSelectedConfigWithoutParsingCachedConfig)
{
    const auto original = readCache();
    repo.reset();
    for (const auto &version : { "1", "2" }) {
        for (const bool missingConfig : { false, true }) {
            SCOPED_TRACE(version);
            SCOPED_TRACE(missingConfig);
            writeLegacyCache(original, version);
            auto document = readCache();
            if (missingConfig) {
                document.erase("config");
            } else {
                document["config"] = "obsolete-cache-config";
            }
            std::ofstream(repoRoot / "states.json") << document.dump();

            auto loaded = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
            ASSERT_TRUE(loaded) << loaded.error().message();
            EXPECT_EQ(readCache().at("config"), nlohmann::json(makeRepoConfig()));
            EXPECT_EQ(nlohmann::json((*loaded)->getConfig()), nlohmann::json(makeRepoConfig()));
            EXPECT_TRUE(isAvailable(*(*loaded)->getLayerItem(*appRef)));
        }
    }
}

TEST_F(RealRepoTest, VersionTwoLayersBecomeReadyDuringMigration)
{
    auto original = repo->getLayerItem(*appRef);
    ASSERT_TRUE(original);
    writeLegacyCache(readCache());
    repo.reset();
    auto migrated = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(migrated) << migrated.error().message();
    auto ready = (*migrated)->getLayerItem(*appRef);
    ASSERT_TRUE(ready);
    EXPECT_EQ(ready->commit, original->commit);
    EXPECT_TRUE(isAvailable(*ready));
    std::ifstream after(repoRoot / "states.json");
    EXPECT_EQ(nlohmann::json::parse(after)["version"], "3");
}

TEST_F(RealRepoTest, VersionThreeLoadsInstalledModulesWithoutMigration)
{
    ASSERT_TRUE(repo->publishReference(*appRef));
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "develop" })));
    const auto document = readCache();
    ASSERT_EQ(document.at("version"), "3");
    EXPECT_FALSE(document.contains("merged"));
    repo.reset();

    auto loaded = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(loaded) << loaded.error().message();
    const auto view = (*loaded)->getDefaultView(*appRef);
    ASSERT_EQ(view.size(), 2);
    EXPECT_TRUE(std::all_of(view.begin(), view.end(), isAvailable));
    EXPECT_EQ(readCache(), document);
}

TEST_F(RealRepoTest, MalformedLegacyStateIsPreservedAndCanBeRetried)
{
    const auto original = readCache();
    repo.reset();
    for (const auto &version : { "1", "2" }) {
        for (const bool invalidVersionType : { false, true }) {
            SCOPED_TRACE(version);
            SCOPED_TRACE(invalidVersionType);
            writeLegacyCache(original, version);
            auto malformed = readCache();
            if (invalidVersionType) {
                malformed["version"] = 2;
            } else {
                malformed["layers"][0].erase("commit");
            }
            std::ofstream(repoRoot / "states.json") << malformed.dump();

            auto rejected = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
            ASSERT_FALSE(rejected);
            EXPECT_EQ(readCache(), malformed);

            writeLegacyCache(original, version);
            auto retried = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
            ASSERT_TRUE(retried) << retried.error().message();
            EXPECT_EQ(readCache()["version"], "3");
        }
    }
}

TEST_F(RealRepoTest, VersionTwoMigrationRetainsDeletedLayersUntilNoLongerBusy)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "locale" })));
    const auto locale = repo->getLayerItem(*appRef, "locale").value();
    const auto directory = repoRoot / "layers" / locale.commit;
    auto document = readCache();
    for (auto &layer : document["layers"]) {
        if (layer["commit"] == locale.commit) {
            layer["deleted"] = true;
        }
    }
    writeLegacyCache(std::move(document));
    repo.reset();

    auto migrated = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(migrated) << migrated.error().message();
    auto *repository = migrated->get();
    auto deleted = repository->queryLayers(LayerQuery::all().deleted(true).id(appRef->id));
    ASSERT_EQ(deleted.size(), 1);
    EXPECT_EQ(deleted.front().commit, locale.commit);
    EXPECT_EQ(deleted.front().state, LayerState::Ready);
    EXPECT_FALSE(isAvailable(deleted.front()));
    EXPECT_TRUE(fs::exists(directory / "files/locale"));
    EXPECT_THAT(repository->getModuleList(*appRef), testing::ElementsAre("binary"));
    ASSERT_TRUE(repository->cleanOrphans());
    EXPECT_TRUE(fs::exists(directory));

    ImportPackageManager manager(std::move(*migrated), repoRoot / "running.lock");
    manager.containers = { { .app = appRef->toString() } };
    ASSERT_TRUE(manager.pruneUnused());
    EXPECT_TRUE(fs::exists(directory));
    EXPECT_EQ(resolveOstreeRef(locale), locale.commit);
    EXPECT_EQ(repository->queryLayers(LayerQuery::all().reference(*appRef)).size(), 2);
    manager.containers.clear();
    ASSERT_TRUE(manager.pruneUnused());
    EXPECT_FALSE(fs::exists(directory));
    EXPECT_TRUE(resolveOstreeRef(locale).empty());
    EXPECT_EQ(repository->queryLayers(LayerQuery::all().reference(*appRef)).size(), 1);
}

TEST_F(RealRepoTest, VersionTwoMigrationKeepsDeletedExtrasWhenMainCommitIsMissing)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "locale", "doc" })));
    const auto main = repo->getLayerItem(*appRef).value();
    const auto locale = repo->getLayerItem(*appRef, "locale").value();
    auto document = readCache();
    for (auto &layer : document["layers"]) {
        if (layer["commit"] == main.commit) {
            layer["commit"] = std::string(64, 'f');
            layer["deleted"] = true;
        } else if (layer["commit"] == locale.commit) {
            layer["deleted"] = true;
        }
    }
    writeLegacyCache(std::move(document));
    repo.reset();
    auto migrated = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(migrated) << migrated.error().message();
    const auto retained = (*migrated)->queryLayers(LayerQuery::all().reference(*appRef));
    ASSERT_EQ(retained.size(), 3);
    EXPECT_EQ(std::count_if(retained.begin(),
                            retained.end(),
                            [](const auto &item) {
                                return item.deleted.value_or(false);
                            }),
              3);
    EXPECT_TRUE((*migrated)->getDefaultView(*appRef).empty());
}

TEST_F(RealRepoTest, VersionTwoMigrationDoesNotImportUnrecordedModules)
{
    ASSERT_TRUE(importLayer("com.example.app", "1.0.0", "app", "develop", { "files/develop" }));
    const auto develop = repo->getLayerItem(*appRef, "develop").value();
    auto document = readCache();
    auto &layers = document["layers"];
    layers.erase(std::remove_if(layers.begin(),
                                layers.end(),
                                [&](const auto &layer) {
                                    return layer.at("commit") == develop.commit;
                                }),
                 layers.end());
    writeLegacyCache(std::move(document));
    repo.reset();

    auto migrated = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(migrated) << migrated.error().message();
    EXPECT_EQ((*migrated)->queryLayers(LayerQuery::all().reference(*appRef)).size(), 1);
    EXPECT_FALSE((*migrated)->getLayerItem(*appRef, "develop"));
    EXPECT_TRUE(fs::exists(repoRoot / "layers" / develop.commit));
    auto directory = (*migrated)->getLayerDir(*appRef, "binary");
    ASSERT_TRUE(directory) << directory.error().message();
    EXPECT_FALSE(fs::exists(directory->path() / "files/develop"));
}

TEST_F(RealRepoTest, VersionTwoMigrationRetainsUsableLayersWithoutOstreeRefs)
{
    const auto original = repo->getLayerItem(*appRef).value();
    const auto directory = repoRoot / "layers" / original.commit;
    const auto modifiedAt = fs::last_write_time(directory);
    setOstreeRef(original);
    writeLegacyCache(readCache());
    repo.reset();

    auto migrated = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(migrated) << migrated.error().message();
    auto retained = (*migrated)->getLayerItem(*appRef);
    ASSERT_TRUE(retained);
    EXPECT_EQ(retained->commit, original.commit);
    EXPECT_TRUE(isAvailable(*retained));
    EXPECT_EQ(fs::last_write_time(directory), modifiedAt);
    EXPECT_TRUE(fs::exists(directory / "files/usr/bin/hello"));
}

TEST_F(RealRepoTest, LegacyMigrationAllowsUninstallAndReinstallWithMissingCommitAndDirectories)
{
    int argc = 0;
    QCoreApplication app(argc, nullptr);
    auto sources = moduleSources(*appRef, { "locale" });
    ASSERT_TRUE(repo->importLayerDirs(sources));
    const auto binary = repo->getLayerItem(*appRef).value();
    const auto directory = repoRoot / "layers" / binary.commit;
    const auto object = repoRoot / "repo/objects" / binary.commit.substr(0, 2)
      / (binary.commit.substr(2) + ".commit");
    writeLegacyCache(readCache());
    repo.reset();
    ASSERT_TRUE(fs::remove(object));
    ASSERT_GT(fs::remove_all(directory), 0);

    auto migrated = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(migrated) << migrated.error().message();
    auto *repository = migrated->get();
    EXPECT_EQ(repository->getDefaultView(*appRef).size(), 2);
    EXPECT_FALSE(runtime::ResolvedLayer::create(*appRef, *repository));
    EXPECT_FALSE(fs::exists(directory));
    EXPECT_FALSE(fs::exists(object));
    EXPECT_TRUE(isAvailable(*repository->getLayerItem(*runtimeRef)));

    ImportPackageManager manager(std::move(*migrated), repoRoot / "running.lock");
    QVariantMap result;
    uninstallOverPeer(manager,
                      tempDir->path() / "bus",
                      { .options = { .noAutoPrune = true },
                        .package = { .id = appRef->id, .version = appRef->version.toString() } },
                      result);
    ASSERT_FALSE(result.empty());
    ASSERT_EQ(result.value("code").toInt(), static_cast<int>(utils::error::ErrorCode::Success))
      << result.value("message").toString().toStdString();
    EXPECT_TRUE(repository->queryLayers(LayerQuery::all().reference(*appRef)).empty());
    EXPECT_TRUE(resolveOstreeRef(binary).empty());

    sources.push_back({ LayerDir(repoRoot / "layersrc-com.example.app"), {} });
    auto installed = repository->importLayerDirs(sources);
    ASSERT_TRUE(installed) << installed.error().message();
    expectRunnableModules(*repository, *appRef, 2);
}

TEST_F(RealRepoTest, LegacyMigrationPreservesEqualVersionChannelFallbackOrder)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "locale" })));
    const auto other = Reference::parse("beta:com.example.app/1.0.0/x86_64").value();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(other, { "binary" })));
    const auto app = repo->getLayerItem(*appRef).value();
    const auto locale = repo->getLayerItem(*appRef, "locale").value();
    const auto alternate = repo->getLayerItem(other).value();
    const auto runtime = repo->getLayerItem(*runtimeRef).value();
    auto original = readCache();
    original["layers"] = nlohmann::json::array({ locale, alternate, app, runtime });
    for (auto &layer : original["layers"]) {
        layer["deleted"] = false;
    }
    repo.reset();

    for (const auto &version : { "1", "2" }) {
        SCOPED_TRACE(version);
        writeLegacyCache(original, version);
        auto migrated = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
        ASSERT_TRUE(migrated) << migrated.error().message();
        const auto snapshot = readCache();
        ASSERT_EQ(snapshot["layers"].size(), original["layers"].size());
        for (std::size_t index = 0; index < original["layers"].size(); ++index) {
            EXPECT_EQ(snapshot["layers"][index]["commit"], original["layers"][index]["commit"]);
        }
    }
}

TEST_F(RealRepoTest, VersionTwoMigrationDoesNotPublishModulesWithDeletedMain)
{
    const auto ref = Reference::parse("stable:com.example.legacy/1.0.0/x86_64").value();
    // Reproduce a v2 record with a deleted binary alongside a live runtime and locale.
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(ref, { "binary", "locale" })));
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(ref, { "runtime" })));
    const auto locale = repo->getLayerItem(ref, "locale").value();
    const auto directory = repoRoot / "layers" / locale.commit;
    ASSERT_GT(fs::remove_all(directory), 0);
    const auto legacy =
      importLayer("org.example.legacy", "1.0.0", "app", "runtime", { "files/legacy" });
    ASSERT_TRUE(legacy);
    writeLegacyCache(readCache());
    repo.reset();

    auto migrated = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(migrated) << migrated.error().message();
    const auto retained = (*migrated)->queryLayers(LayerQuery::all().reference(ref));
    ASSERT_EQ(retained.size(), 3);
    for (const auto &item : retained) {
        EXPECT_TRUE(item.deleted.value_or(false));
        EXPECT_EQ(item.state, LayerState::Ready);
    }
    EXPECT_FALSE(fs::exists(directory));
    EXPECT_TRUE((*migrated)->getDefaultView(ref).empty());
    EXPECT_EQ((*migrated)->getDefaultView(*legacy).size(), 1);
    EXPECT_TRUE(isAvailable(*(*migrated)->getLayerItem(*runtimeRef)));
}

TEST_F(RealRepoTest, LegacyMigrationKeepsLayersWithMissingOrInvalidInfo)
{
    const auto original = readCache();
    const auto app = repo->getLayerItem(*appRef).value();
    g_autoptr(GError) error = nullptr;
    g_autoptr(GFile) path = g_file_new_for_path((repoRoot / "repo").c_str());
    g_autoptr(OstreeRepo) ostree = ostree_repo_new(path);
    ASSERT_TRUE(ostree_repo_open(ostree, nullptr, &error)) << error->message;
    g_autoptr(GFile) root = nullptr;
    ASSERT_TRUE(
      ostree_repo_read_commit(ostree, app.commit.c_str(), &root, nullptr, nullptr, &error))
      << error->message;
    g_autoptr(GFile) info = g_file_resolve_relative_path(root, "info.json");
    ASSERT_TRUE(ostree_repo_file_ensure_resolved(OSTREE_REPO_FILE(info), &error)) << error->message;
    const std::string checksum = ostree_repo_file_get_checksum(OSTREE_REPO_FILE(info));
    const auto objectPath =
      repoRoot / "repo/objects" / checksum.substr(0, 2) / (checksum.substr(2) + ".file");
    const auto saved = repoRoot / "saved-info-object";
    repo.reset();

    for (const auto &version : { "1", "2" }) {
        for (const bool missing : { true, false }) {
            SCOPED_TRACE(version);
            SCOPED_TRACE(missing);
            fs::rename(objectPath, saved);
            if (!missing) {
                std::ofstream(objectPath) << "{invalid json";
            }
            writeLegacyCache(original, version);

            auto migrated = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
            ASSERT_TRUE(migrated) << migrated.error().message();
            EXPECT_EQ((*migrated)->getLayerItem(*appRef)->commit, app.commit);
            EXPECT_TRUE(isAvailable(*(*migrated)->getLayerItem(*runtimeRef)));
            EXPECT_EQ(readCache()["version"], "3");

            fs::remove(objectPath);
            fs::rename(saved, objectPath);
        }
    }
}

TEST_F(RealRepoTest, VersionTwoMigrationSkipsInvalidRecordedReferences)
{
    const auto original = readCache();
    const auto app = repo->getLayerItem(*appRef).value();
    repo.reset();
    for (const bool deleted : { false, true }) {
        SCOPED_TRACE(deleted);
        auto document = original;
        for (auto &layer : document["layers"]) {
            if (layer["commit"] == app.commit) {
                layer["info"]["arch"] = nlohmann::json::array();
                layer["deleted"] = deleted;
            }
        }
        writeLegacyCache(std::move(document));

        auto migrated = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
        ASSERT_TRUE(migrated) << migrated.error().message();
        EXPECT_TRUE((*migrated)->queryLayers(LayerQuery::all().reference(*appRef)).empty());
        EXPECT_TRUE(isAvailable(*(*migrated)->getLayerItem(*runtimeRef)));
        EXPECT_EQ(readCache()["version"], "3");
    }
}

TEST_F(RealRepoTest, LegacyLayoutAndStateMigrateTogether)
{
    const auto original = repo->getLayerItem(*appRef).value();
    const auto branch = original.info.channel + "/" + original.info.id + "/" + original.info.version
      + "/" + original.info.arch.front() + "/" + original.info.packageInfoV2Module;
    setOstreeRef(branch, original.commit.c_str());
    const auto oldDirectory = repoRoot / "layers" / branch;
    fs::create_directories(oldDirectory.parent_path());
    fs::rename(repoRoot / "layers" / original.commit, oldDirectory);
    writeLegacyCache(readCache(), "1");
    std::ofstream(repoRoot / ".version") << "1.5.0";
    repo.reset();

    auto migrated = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(migrated) << migrated.error().message();
    EXPECT_EQ(readCache().at("version"), "3");
    EXPECT_EQ(resolveOstreeRef("stable:" + branch), original.commit);
    EXPECT_TRUE(fs::is_symlink(repoRoot / "layers" / original.commit));
    std::ifstream marker(repoRoot / ".version");
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(marker), {}), LINGLONG_VERSION);
}

TEST_F(RealRepoTest, LegacyLayoutCompatibilityIsIndependentOfStateFormat)
{
    const auto original = repo->getLayerItem(*appRef).value();
    const auto document = readCache();
    const auto branch = original.info.channel + "/" + original.info.id + "/" + original.info.version
      + "/" + original.info.arch.front() + "/" + original.info.packageInfoV2Module;
    setOstreeRef(branch, original.commit.c_str());
    const auto oldDirectory = repoRoot / "layers" / branch;
    fs::create_directories(oldDirectory.parent_path());
    fs::rename(repoRoot / "layers" / original.commit, oldDirectory);
    std::ofstream(repoRoot / ".version") << "1.5.0";
    repo.reset();

    auto loaded = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(loaded) << loaded.error().message();
    EXPECT_EQ(readCache(), document);
    EXPECT_EQ(resolveOstreeRef("stable:" + branch), original.commit);
    EXPECT_TRUE(fs::is_symlink(repoRoot / "layers" / original.commit));
    auto directory = (*loaded)->getLayerDir(*appRef);
    ASSERT_TRUE(directory);
    EXPECT_TRUE(directory->valid());
}

TEST_F(RealRepoTest, InterruptedLayoutMigrationCompletesLinksForCommittedRefs)
{
    const auto original = repo->getLayerItem(*appRef).value();
    const auto branch = original.info.channel + "/" + original.info.id + "/" + original.info.version
      + "/" + original.info.arch.front() + "/" + original.info.packageInfoV2Module;
    setOstreeRef(branch, original.commit.c_str());
    setOstreeRef("stable:" + branch, original.commit.c_str());
    const auto oldDirectory = repoRoot / "layers" / branch;
    fs::create_directories(oldDirectory.parent_path());
    fs::rename(repoRoot / "layers" / original.commit, oldDirectory);
    std::ofstream(repoRoot / ".version") << "1.5.0";
    repo.reset();

    auto loaded = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(loaded) << loaded.error().message();
    EXPECT_TRUE(fs::equivalent(repoRoot / "layers" / original.commit, oldDirectory));
    EXPECT_EQ(resolveOstreeRef("stable:" + branch), original.commit);
    EXPECT_FALSE(fs::exists(repoRoot / "repo/refs/heads" / branch));
    EXPECT_EQ(utils::readFile(repoRoot / ".version").value(), LINGLONG_VERSION);
}

TEST_F(RealRepoTest, MigratedModuleCanBeReinstalledAfterObjectCorruption)
{
    const auto sourceRoot = repoRoot;
    openAppDownloadRepo();
    const auto config = repo->getConfig();
    const auto install = [&] {
        service::Task task;
        return repo->prepareModules(task,
                                    *appRef,
                                    { "binary" },
                                    { { "binary", config.repos.front() } });
    };
    ASSERT_TRUE(install());
    const auto item = repo->getLayerItem(*appRef).value();
    const auto branch = "stable/" + appRef->id + "/1.0.0/x86_64/binary";
    setOstreeRef(branch, item.commit.c_str());
    setOstreeRef(item);
    writeLegacyCache(readCache());
    std::ofstream(repoRoot / ".version") << "1.5.0";
    repo.reset();

    auto migrated = OSTreeRepo::loadOrCreate(repoRoot, config);
    ASSERT_TRUE(migrated) << migrated.error().message();
    repo = std::move(*migrated);
    EXPECT_EQ(resolveOstreeRef(item), item.commit);
    EXPECT_FALSE(fs::exists(repoRoot / "repo/refs/heads" / branch));

    // Replace the local object without writing through a hard link to the file:// remote.
    const auto objects = repoRoot / "repo/objects";
    fs::path object;
    for (const auto &entry : fs::recursive_directory_iterator(objects)) {
        if (entry.path().extension() == ".file"
            && utils::readFile(entry.path()).value() == "test content") {
            object = entry.path();
            break;
        }
    }
    ASSERT_FALSE(object.empty());
    const auto remoteObject = sourceRoot / "repo/objects" / object.lexically_relative(objects);
    std::ofstream(repoRoot / "damaged") << "corruption";
    fs::rename(repoRoot / "damaged", object);
    ASSERT_EQ(utils::readFile(remoteObject).value(), "test content");

    ASSERT_TRUE(repo->remove(*appRef, { "binary" }, RemoveMode::Immediate));
    ASSERT_TRUE(repo->prune());
    EXPECT_FALSE(fs::exists(object));
    ASSERT_TRUE(install());
    const auto deployed = repo->getLayerDir(*appRef)->path() / "files/usr/bin/hello";
    EXPECT_EQ(utils::readFile(deployed).value(), "test content");
}

TEST_F(RealRepoTest, LegacyLayoutIsPreparedBeforeCacheRecovery)
{
    const auto original = repo->getLayerItem(*appRef).value();
    const auto branch = original.info.channel + "/" + original.info.id + "/" + original.info.version
      + "/" + original.info.arch.front() + "/" + original.info.packageInfoV2Module;
    setOstreeRef(branch, original.commit.c_str());
    const auto oldDirectory = repoRoot / "layers" / branch;
    fs::create_directories(oldDirectory.parent_path());
    fs::rename(repoRoot / "layers" / original.commit, oldDirectory);
    ASSERT_TRUE(fs::remove(repoRoot / "states.json"));
    std::ofstream(repoRoot / ".version") << "1.5.0";
    repo.reset();

    auto recovered = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(recovered) << recovered.error().message();
    EXPECT_EQ(resolveOstreeRef("stable:" + branch), original.commit);
    EXPECT_TRUE(fs::is_symlink(repoRoot / "layers" / original.commit));
    EXPECT_FALSE((*recovered)->getDefaultView(*runtimeRef).empty());
    EXPECT_EQ(readCache().at("version"), "3");
}

TEST_F(RealRepoTest, LegacyStateWithoutProgramVersionRunsLayoutAndStateSteps)
{
    const auto original = repo->getLayerItem(*appRef).value();
    const auto branch = original.info.channel + "/" + original.info.id + "/" + original.info.version
      + "/" + original.info.arch.front() + "/" + original.info.packageInfoV2Module;
    setOstreeRef(branch, original.commit.c_str());
    ASSERT_TRUE(fs::remove(repoRoot / ".version"));
    writeLegacyCache(readCache(), "2");
    repo.reset();

    auto migrated = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(migrated) << migrated.error().message();
    EXPECT_EQ(resolveOstreeRef("stable:" + branch), original.commit);
    EXPECT_EQ(readCache().at("version"), "3");
}

TEST_F(RealRepoTest, InvalidDatabasePreventsLegacyLayoutChanges)
{
    const auto original = repo->getLayerItem(*appRef).value();
    const auto branch = original.info.channel + "/" + original.info.id + "/" + original.info.version
      + "/" + original.info.arch.front() + "/" + original.info.packageInfoV2Module;
    setOstreeRef(branch, original.commit.c_str());
    const auto oldDirectory = repoRoot / "layers" / branch;
    fs::create_directories(oldDirectory.parent_path());
    fs::rename(repoRoot / "layers" / original.commit, oldDirectory);
    const auto state = readCache();
    std::ofstream(repoRoot / ".version") << "1.5.0";
    repo.reset();

    auto unsupported = state;
    unsupported["version"] = "999";
    auto malformedLegacy = state;
    malformedLegacy["version"] = "2";
    malformedLegacy["layers"] = "invalid";
    auto duplicate = state;
    duplicate["layers"].push_back(state["layers"].front());
    for (const auto &contents :
         { unsupported.dump(), malformedLegacy.dump(), duplicate.dump(), std::string("{") }) {
        SCOPED_TRACE(contents);
        std::ofstream(repoRoot / "states.json") << contents;
        EXPECT_FALSE(OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig()));
        EXPECT_TRUE(resolveOstreeRef("stable:" + branch).empty());
        EXPECT_FALSE(fs::exists(repoRoot / "layers" / original.commit));
        EXPECT_EQ(utils::readFile(repoRoot / "states.json").value(), contents);
        EXPECT_EQ(utils::readFile(repoRoot / ".version").value(), "1.5.0");
    }

    std::ofstream(repoRoot / "states.json") << state.dump();
    ASSERT_TRUE(OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig()));
    EXPECT_EQ(resolveOstreeRef("stable:" + branch), original.commit);
    EXPECT_TRUE(fs::equivalent(repoRoot / "layers" / original.commit, oldDirectory));
}

TEST_F(RealRepoTest, InvalidLegacyProgramVersionPreservesStateAndAllowsRetry)
{
    const auto original = readCache();
    repo.reset();
    for (const auto &version : { "1", "2" }) {
        writeLegacyCache(original, version);
        const auto legacy = readCache();
        std::ofstream(repoRoot / ".version") << "invalid-version";
        EXPECT_FALSE(OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig()));
        EXPECT_EQ(readCache(), legacy);

        std::ofstream(repoRoot / ".version") << "1.9.0";
        auto retried = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
        ASSERT_TRUE(retried) << retried.error().message();
        EXPECT_EQ(readCache().at("version"), "3");
    }
}

TEST_F(RealRepoTest, NonRegularVersionMarkerStopsBeforeMigration)
{
    const auto app = repo->getLayerItem(*appRef).value();
    const std::string branch = "main/org.example.legacy/1.0.0/x86_64/binary";
    setOstreeRef(branch, app.commit.c_str());
    repo.reset();
    ASSERT_TRUE(fs::remove(repoRoot / ".version"));
    ASSERT_TRUE(fs::create_directory(repoRoot / ".version"));
    ASSERT_TRUE(fs::remove(repoRoot / "config.yaml"));
    EXPECT_FALSE(OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig()));
    EXPECT_TRUE(resolveOstreeRef("stable:" + branch).empty());
    EXPECT_FALSE(fs::exists(repoRoot / "config.yaml"));
    EXPECT_TRUE(fs::is_directory(repoRoot / ".version"));
}

TEST_F(RealRepoTest, InvalidVersionIsRejectedWithoutChangingState)
{
    const auto document = readCache();
    const auto marker = repoRoot / ".version";
    repo.reset();
    for (const auto &prefix : { "", "1.", "1.7.", "invalid-version" }) {
        SCOPED_TRACE(prefix);
        std::ofstream(marker) << prefix;
        EXPECT_FALSE(OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig()));
        EXPECT_EQ(readCache(), document);
        EXPECT_EQ(utils::readFile(marker).value(), prefix);
    }
}

TEST_F(RealRepoTest, CurrentStateLoadingDoesNotDependOnProgramVersion)
{
    const auto original = repo->getLayerItem(*appRef).value();
    const auto branch = original.info.channel + "/" + original.info.id + "/" + original.info.version
      + "/" + original.info.arch.front() + "/" + original.info.packageInfoV2Module;
    setOstreeRef(branch, original.commit.c_str());
    const auto document = readCache();
    repo.reset();
    for (const auto &version : { "1.5.0", "invalid-version" }) {
        std::ofstream(repoRoot / ".version") << version;
        auto loaded = OSTreeRepo::loadFromPath(repoRoot);
        ASSERT_TRUE(loaded) << loaded.error().message();
        EXPECT_EQ(readCache(), document);
        EXPECT_EQ(resolveOstreeRef("stable:" + branch), "");
    }
    ASSERT_TRUE(fs::remove(repoRoot / ".version"));
    EXPECT_TRUE(OSTreeRepo::loadFromPath(repoRoot));
    EXPECT_EQ(readCache(), document);
}

TEST_F(RealRepoTest, CurrentStateLoadPreservesLayerStates)
{
    const auto original = readCache();
    repo.reset();
    for (const auto state : { LayerState::CheckingOut, LayerState::Ready, LayerState::Removing }) {
        auto document = original;
        auto &layer = document["layers"][0];
        layer["state"] = state;
        layer["deleted"] = state == LayerState::Removing;
        std::ofstream(repoRoot / "states.json") << document.dump();
        std::ofstream(repoRoot / ".version") << LINGLONG_VERSION;
        std::ofstream(repoRoot / "entries/state-marker") << "preserve exports";

        auto loaded = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
        ASSERT_TRUE(loaded) << loaded.error().message();
        EXPECT_EQ(readCache(), document);
        EXPECT_TRUE(fs::exists(repoRoot / "entries/state-marker"));
    }
}

TEST_F(RealRepoTest, LegacyLayoutRecoveryReadsOldPackageInfoAndRuntimeMainModule)
{
    const auto ref = Reference::parse("main:org.example.legacy/1.0.0/x86_64").value();
    const auto sources = moduleSources(ref, { "runtime" }, "runtime");
    auto info = sources.front().directory.info();
    ASSERT_TRUE(info);
    auto oldInfo = nlohmann::json(*info);
    oldInfo["appid"] = oldInfo.at("id");
    oldInfo.erase("id");
    oldInfo.erase("channel");
    std::ofstream(sources.front().directory.path() / "info.json") << oldInfo.dump();
    ASSERT_TRUE(repo->importLayerDirs(sources));
    const auto original = repo->getLayerItem(ref).value();
    ASSERT_EQ(original.info.packageInfoV2Module, "runtime");
    const auto branch = "main/org.example.legacy/1.0.0/x86_64/runtime";
    setOstreeRef(original);
    setOstreeRef(branch, original.commit.c_str());
    const auto oldDirectory = repoRoot / "layers" / branch;
    fs::create_directories(oldDirectory.parent_path());
    fs::rename(repoRoot / "layers" / original.commit, oldDirectory);
    ASSERT_TRUE(fs::remove(repoRoot / "states.json"));
    std::ofstream(repoRoot / ".version") << "1.5.0";
    repo.reset();

    auto recovered = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(recovered) << recovered.error().message();
    const auto retained = (*recovered)->getLayerItem(ref);
    ASSERT_TRUE(retained);
    EXPECT_EQ(retained->commit, original.commit);
    EXPECT_EQ(retained->info.id, ref.id);
    EXPECT_EQ(retained->info.channel, "main");
    EXPECT_EQ(retained->info.packageInfoV2Module, "runtime");
    EXPECT_TRUE(isAvailable(*retained));
    EXPECT_TRUE(fs::exists(repoRoot / "layers" / original.commit / "files/runtime"));
}

TEST_F(RealRepoTest, LegacyMigrationDeduplicatesCommitAliasesAndKeepsFirstRecord)
{
    const auto original = repo->getLayerItem(*appRef).value();
    const auto baseline = readCache();
    repo.reset();
    for (const bool firstDeleted : { false, true }) {
        SCOPED_TRACE(firstDeleted);
        auto document = baseline;
        auto alias = nlohmann::json(original);
        alias["repo"] = "another-source";
        alias["deleted"] = firstDeleted;
        document["layers"].insert(document["layers"].begin(), alias);
        writeLegacyCache(std::move(document));

        auto migrated = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
        ASSERT_TRUE(migrated) << migrated.error().message();
        const auto retained = (*migrated)->queryLayers(LayerQuery::all().reference(*appRef));
        ASSERT_EQ(retained.size(), 1);
        EXPECT_EQ(retained.front().commit, original.commit);
        EXPECT_EQ(retained.front().repo, "another-source");
        EXPECT_EQ(retained.front().deleted.value_or(false), firstDeleted);
        EXPECT_EQ(isAvailable(retained.front()), !firstDeleted);
    }
}

TEST_F(RealRepoTest, LegacyMigrationLeavesMissingPayloadForReinstall)
{
    const auto original = repo->getLayerItem(*appRef).value();
    const auto executable = repoRoot / "layers" / original.commit / "files/usr/bin/hello";
    ASSERT_TRUE(fs::remove(executable));
    writeLegacyCache(readCache());
    repo.reset();

    auto migrated = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(migrated) << migrated.error().message();
    repo = std::move(*migrated);
    EXPECT_FALSE(fs::exists(executable));
    EXPECT_TRUE(isAvailable(*repo->getLayerItem(*appRef)));

    ASSERT_TRUE(repo->remove(*appRef, { "binary" }, RemoveMode::Immediate));
    ASSERT_TRUE(repo->importLayerDir(LayerDir(repoRoot / "layersrc-com.example.app")));
    auto installed = repo->getLayerDir(*appRef);
    ASSERT_TRUE(installed);
    EXPECT_TRUE(fs::exists(installed->path() / "files/usr/bin/hello"));
}

TEST_F(RealRepoTest, LegacyMigrationAcceptsMissingDeletionMarks)
{
    for (const auto &version : { "1", "2" }) {
        writeLegacyCache(readCache(), version);
        auto document = readCache();
        for (auto &layer : document["layers"]) {
            layer.erase("deleted");
        }
        std::ofstream(repoRoot / "states.json") << document.dump();
        repo.reset();
        auto migrated = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
        ASSERT_TRUE(migrated) << migrated.error().message();
        repo = std::move(*migrated);
        EXPECT_TRUE(isAvailable(*repo->getLayerItem(*appRef)));
    }
}

TEST_F(RealRepoTest, LegacyMigrationLeavesMissingLayerDirectories)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "develop" })));
    const auto main = repo->getLayerItem(*appRef).value();
    const auto develop = repo->getLayerItem(*appRef, "develop").value();
    const auto existing = repoRoot / "layers" / main.commit;
    const auto missing = repoRoot / "layers" / develop.commit;
    const auto baseline = readCache();
    ASSERT_TRUE(fs::remove(existing / "info.json"));
    ASSERT_GT(fs::remove_all(missing), 0);
    for (const auto &version : { "1", "2" }) {
        SCOPED_TRACE(version);
        writeLegacyCache(baseline, version);
        repo.reset();

        auto migrated = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
        ASSERT_TRUE(migrated) << migrated.error().message();
        repo = std::move(*migrated);
        EXPECT_FALSE(fs::exists(existing / "info.json"));
        EXPECT_FALSE(fs::exists(missing));
        EXPECT_EQ(repo->getLayerItem(*appRef)->commit, main.commit);
        EXPECT_EQ(repo->getLayerItem(*appRef, "develop")->commit, develop.commit);
    }
}

TEST_F(RealRepoTest, LegacyMigrationLeavesPublicationToTheExportVersionCheck)
{
    for (const auto &version : { "1", "2" }) {
        SCOPED_TRACE(version);
        std::ofstream(repoRoot / "entries/old-marker") << "old entries";
        std::ofstream(repoRoot / "entries/.version") << LINGLONG_EXPORT_VERSION;
        writeLegacyCache(readCache(), version);
        repo.reset();

        auto migrated = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
        ASSERT_TRUE(migrated) << migrated.error().message();
        repo = std::move(*migrated);
        for (const auto &ref : { *appRef, *runtimeRef }) {
            auto retained = repo->getLayerItem(ref);
            ASSERT_TRUE(retained);
            EXPECT_TRUE(isAvailable(*retained));
        }
        ASSERT_TRUE(repo->fixExportAllEntries());
        EXPECT_TRUE(fs::exists(repoRoot / "entries/old-marker"));

        std::ofstream(repoRoot / "entries/.version") << "outdated";
        ASSERT_TRUE(repo->fixExportAllEntries());
        EXPECT_FALSE(fs::exists(repoRoot / "entries/old-marker"));
        std::ifstream versionFile(repoRoot / "entries/.version");
        EXPECT_EQ(std::string(std::istreambuf_iterator<char>(versionFile), {}),
                  LINGLONG_EXPORT_VERSION);
        EXPECT_EQ(readCache().at("version"), "3");
    }
}

TEST_F(RealRepoTest, LegacyMigrationPreservesEntriesAndRetriesAfterSaveFailure)
{
    std::ofstream(repoRoot / "entries/old-marker") << "old entries";
    auto document = readCache();
    auto missing = nlohmann::json(repo->getLayerItem(*appRef).value());
    missing["commit"] = std::string(64, 'f');
    missing["info"]["module"] = "locale";
    document["layers"].push_back(std::move(missing));
    writeLegacyCache(std::move(document));
    const auto legacy = readCache();
    repo.reset();
    ASSERT_TRUE(fs::remove(repoRoot / "config.yaml"));
    ASSERT_TRUE(fs::create_directory(repoRoot / "temp-states.json"));

    auto migrated = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_FALSE(migrated);
    EXPECT_NE(migrated.error().message().find("cannot save migrated repository"),
              std::string::npos);
    EXPECT_EQ(readCache(), legacy);
    // Configuration is restored before committing the database, even if that commit fails.
    EXPECT_EQ(loadConfig(repoRoot / "config.yaml").value(), makeRepoConfig());
    EXPECT_TRUE(fs::exists(repoRoot / "entries/old-marker"));

    ASSERT_TRUE(fs::remove(repoRoot / "temp-states.json"));
    auto retried = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(retried) << retried.error().message();
    EXPECT_TRUE(fs::exists(repoRoot / "entries/old-marker"));
    EXPECT_EQ(readCache().at("version"), "3");
    EXPECT_EQ((*retried)->queryLayers(LayerQuery::all().reference(*appRef)).size(), 2);
    EXPECT_TRUE((*retried)->getLayerItem(*appRef, "locale"));
}

TEST_F(RealRepoTest, CurrentCacheDoesNotPublishReadyViewsDuringLoad)
{
    const auto document = readCache();
    std::ofstream(repoRoot / "entries/marker") << "unchanged";
    repo.reset();

    auto loaded = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(loaded) << loaded.error().message();
    EXPECT_EQ(readCache(), document);
    EXPECT_TRUE(fs::exists(repoRoot / "entries/marker"));
}

TEST_F(RealRepoTest, DeferredRemovalChangesQueryAndList)
{
    ASSERT_TRUE(repo->getLayerItem(*appRef, "binary").has_value());

    auto removed = repo->remove(*appRef, { "binary" }, RemoveMode::Deferred);
    ASSERT_TRUE(removed.has_value()) << removed.error().message();
    EXPECT_TRUE(removed->empty());
    auto deleted = repo->queryLayers(LayerQuery::all().deleted(true).id(appRef->id));
    ASSERT_EQ(deleted.size(), 1);

    const auto local = repo->queryLayers(LayerQuery::available());
    ASSERT_EQ(local.size(), 1);
    EXPECT_EQ(local.front().info.id, "org.deepin.runtime");

    ASSERT_TRUE(repo->importLayerDir(LayerDir(repoRoot / "layersrc-com.example.app")));
    auto restored = repo->getLayerItem(*appRef);
    ASSERT_TRUE(restored) << restored.error().message();
    EXPECT_EQ(restored->state, LayerState::Ready);
    EXPECT_FALSE(restored->deleted.value_or(false));
}

TEST_F(RealRepoTest, DeferredRemovalWithdrawsEntriesAndPreservesContentUntilCleanup)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "locale" })));
    ASSERT_TRUE(repo->publishReference(*appRef));
    const auto items = repo->queryLayers(LayerQuery::all().reference(*appRef));
    const auto main = repo->getLayerItem(*appRef).value();
    const auto originalPath = repo->getLayerDir(*appRef, "binary")->path();
    const auto entry = repoRoot / "entries/share/applications/old.desktop";
    fs::create_directories(entry.parent_path());
    fs::create_symlink(repoRoot / "layers" / main.commit
                         / "files/share/applications/com.example.app.desktop",
                       entry);
    const auto wrapper = repoRoot / "entries/bin/apps" / appRef->id / "bin" / appRef->id;
    fs::create_directories(wrapper.parent_path());
    std::ofstream(wrapper) << "old wrapper";
    const auto wrapperLink = repoRoot / "entries/bin" / appRef->id;
    fs::remove(wrapperLink);
    fs::create_symlink(fs::path("apps") / appRef->id / "bin" / appRef->id, wrapperLink);
    const auto signature =
      repoRoot / "entries/share/deepin-elf-verify" / main.commit / ".elfsign/signature";
    fs::create_directories(signature.parent_path());
    fs::create_symlink(repoRoot / "layers" / main.commit / "files/usr/bin/hello", signature);
    const auto runtimeCache = repoRoot / "cache" / main.commit / "ld.so.cache";
    fs::create_directories(runtimeCache.parent_path());
    std::ofstream(runtimeCache) << "cache still used by the running version";

    auto deferred = repo->remove(*appRef, { "binary", "locale" }, RemoveMode::Deferred);
    ASSERT_TRUE(deferred) << deferred.error().message();
    EXPECT_TRUE(deferred->empty());
    EXPECT_FALSE(fs::is_symlink(entry));
    EXPECT_FALSE(fs::exists(wrapper));
    EXPECT_FALSE(fs::is_symlink(wrapperLink));
    EXPECT_TRUE(fs::exists(signature));
    EXPECT_TRUE(fs::exists(runtimeCache));
    const auto retained = repo->queryLayers(LayerQuery::all().reference(*appRef));
    ASSERT_EQ(retained.size(), items.size());
    for (const auto &item : retained) {
        EXPECT_EQ(item.state, LayerState::Ready);
        EXPECT_TRUE(item.deleted.value_or(false));
        EXPECT_TRUE(fs::exists(repoRoot / "layers" / item.commit));
    }
    EXPECT_TRUE(fs::exists(originalPath));

    auto removed = repo->remove(items);
    ASSERT_TRUE(removed) << removed.error().message();
    EXPECT_EQ(removed->size(), items.size());
    EXPECT_TRUE(repo->queryLayers(LayerQuery::all().reference(*appRef)).empty());
    EXPECT_FALSE(fs::exists(signature));
    for (const auto &item : items) {
        EXPECT_FALSE(fs::exists(repoRoot / "layers" / item.commit));
    }
    EXPECT_FALSE(fs::exists(originalPath));
}

TEST_F(RealRepoTest, NonAppRemovalPreservesAppEntriesAndRetainsSignaturesUntilCleanup)
{
    ASSERT_TRUE(repo->publishReference(*appRef));
    const auto runtime = repo->getLayerItem(*runtimeRef).value();
    const auto entry = repoRoot / "entries/share/applications/published.desktop";
    fs::create_directories(entry.parent_path());
    const auto target =
      repo->getLayerDir(*appRef)->path() / "files/share/applications/com.example.app.desktop";
    fs::create_symlink(target, entry);
    const auto iconsDir = repoRoot / "entries/share/icons";
    fs::create_directories(iconsDir);
    const auto signature =
      repoRoot / "entries/share/deepin-elf-verify" / runtime.commit / ".elfsign/signature";
    fs::create_directories(signature.parent_path());
    fs::create_symlink(repoRoot / "layers" / runtime.commit / "files/usr/lib/libruntime.so",
                       signature);

    auto deferred = repo->remove(*runtimeRef, { "binary" }, RemoveMode::Deferred);
    ASSERT_TRUE(deferred) << deferred.error().message();
    EXPECT_TRUE(deferred->empty());
    EXPECT_TRUE(fs::exists(signature));
    EXPECT_TRUE(fs::exists(repoRoot / "layers" / runtime.commit));
    EXPECT_TRUE(fs::is_directory(iconsDir));
    EXPECT_EQ(fs::read_symlink(entry), target);

    auto removed = repo->remove(runtime);
    ASSERT_TRUE(removed) << removed.error().message();
    EXPECT_EQ(removed->size(), 1);
    EXPECT_FALSE(fs::exists(signature.parent_path().parent_path()));
    EXPECT_FALSE(fs::exists(repoRoot / "layers" / runtime.commit));
    EXPECT_TRUE(fs::is_directory(iconsDir));
    EXPECT_EQ(fs::read_symlink(entry), target);
}

TEST_F(RealRepoTest, DeferredModuleRemovalPublishesRemainingReadyViewBeforeCleanup)
{
    auto sources = moduleSources(*appRef, { "binary", "locale", "develop" });
    setAppCommand(sources.front());
    ASSERT_TRUE(repo->importLayerDirs(sources));
    ASSERT_TRUE(repo->publishReference(*appRef));
    const auto wrapper = repoRoot / "entries/bin" / appRef->id;
    ASSERT_TRUE(fs::remove(wrapper));
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "doc" })));
    const auto develop = repo->getLayerItem(*appRef, "develop").value();
    const auto entry = repoRoot / "entries/share/applications/develop.desktop";
    fs::create_directories(entry.parent_path());
    fs::create_symlink(repoRoot / "layers" / develop.commit / "files/develop", entry);

    auto deferred = repo->remove(*appRef, { "develop" }, RemoveMode::Deferred);
    ASSERT_TRUE(deferred) << deferred.error().message();
    EXPECT_TRUE(deferred->empty());
    EXPECT_FALSE(fs::is_symlink(entry));
    EXPECT_TRUE(fs::exists(repoRoot / "layers" / develop.commit));
    EXPECT_TRUE(fs::exists(repoRoot / "layers" / develop.commit / "files/develop"));
    EXPECT_FALSE(repo->getLayerItem(*appRef, "develop"));
    auto retained = repo->queryLayers(LayerQuery::all()
                                        .state(LayerState::Ready)
                                        .reference(*appRef)
                                        .module("develop")
                                        .commit(develop.commit));
    ASSERT_EQ(retained.size(), 1U);
    EXPECT_EQ(retained.front().state, LayerState::Ready);
    EXPECT_TRUE(retained.front().deleted.value_or(false));
    EXPECT_TRUE(fs::is_symlink(wrapper));
    const auto modules = repo->getModuleList(*appRef);
    EXPECT_THAT(modules, testing::ElementsAre("binary", "doc", "locale"));
    const auto publishedPath = repo->getLayerDir(*appRef, "binary")->path();

    auto removed = repo->remove(develop);
    ASSERT_TRUE(removed);
    EXPECT_EQ(removed->size(), 1);
    EXPECT_FALSE(repo->getLayerItem(*appRef, "develop"));
    EXPECT_TRUE(fs::is_symlink(wrapper));
    EXPECT_EQ(repo->getLayerDir(*appRef, "binary")->path(), publishedPath);
}

TEST_F(RealRepoTest, DeferredRemovalOfOldVersionKeepsNewVersionPublished)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "locale" })));
    ASSERT_TRUE(repo->publishReference(*appRef));
    const auto oldMain = repo->getLayerItem(*appRef).value();
    const auto newer = Reference::parse("stable:com.example.app/2.0.0/x86_64").value();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(newer, { "binary" })));
    ASSERT_TRUE(repo->publishReference(newer));
    const auto newMain = repo->getLayerItem(newer).value();
    const auto entries = repoRoot / "entries/share/applications";
    fs::create_directories(entries);
    fs::create_symlink(repoRoot / "layers" / oldMain.commit / "files/usr/bin/hello",
                       entries / "old.desktop");
    fs::create_symlink(repoRoot / "layers" / newMain.commit / "files/binary",
                       entries / "new.desktop");
    const auto wrapper = repoRoot / "entries/bin/apps" / appRef->id / "bin" / appRef->id;
    fs::create_directories(wrapper.parent_path());
    std::ofstream(wrapper) << "new wrapper";
    const auto wrapperLink = repoRoot / "entries/bin" / appRef->id;
    fs::remove(wrapperLink);
    fs::create_symlink(fs::path("apps") / appRef->id / "bin" / appRef->id, wrapperLink);

    auto removed = repo->remove(*appRef, { "binary", "locale" }, RemoveMode::Deferred);
    ASSERT_TRUE(removed) << removed.error().message();
    EXPECT_TRUE(removed->empty());
    EXPECT_FALSE(fs::is_symlink(entries / "old.desktop"));
    EXPECT_TRUE(fs::exists(entries / "new.desktop"));
    EXPECT_TRUE(fs::exists(wrapper));
    EXPECT_TRUE(fs::is_symlink(wrapperLink));
    EXPECT_TRUE(fs::exists(repoRoot / "layers" / oldMain.commit));
}

TEST_F(RealRepoTest, DeferredEntriesFailureRetainsDeletedRecordsAndCanBeRetried)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "locale" })));
    ASSERT_TRUE(repo->publishReference(*appRef));
    const auto items = repo->queryLayers(LayerQuery::all().reference(*appRef));
    const auto main = repo->getLayerItem(*appRef).value();
    const auto entry = repoRoot / "entries/share/applications/old.desktop";
    fs::create_directories(entry.parent_path());
    fs::create_symlink(repoRoot / "layers" / main.commit / "files/usr/bin/hello", entry);
    fs::rename(repoRoot / "entries", repoRoot / "entries-saved");
    std::ofstream(repoRoot / "entries") << "block withdrawal";

    EXPECT_FALSE(repo->remove(*appRef, { "binary", "locale" }, RemoveMode::Deferred));
    const auto retained = repo->queryLayers(LayerQuery::all().reference(*appRef));
    ASSERT_EQ(retained.size(), items.size());
    for (const auto &item : retained) {
        EXPECT_EQ(item.state, LayerState::Ready);
        EXPECT_TRUE(item.deleted.value_or(false));
        EXPECT_TRUE(fs::exists(repoRoot / "layers" / item.commit));
    }

    ASSERT_TRUE(fs::remove(repoRoot / "entries"));
    fs::rename(repoRoot / "entries-saved", repoRoot / "entries");
    repo.reset();
    auto reopened = OSTreeRepo::loadFromPath(repoRoot);
    ASSERT_TRUE(reopened);
    repo = std::move(*reopened);
    auto retried = repo->remove(*appRef, { "binary", "locale" }, RemoveMode::Deferred);
    ASSERT_TRUE(retried) << retried.error().message();
    EXPECT_TRUE(retried->empty());
    EXPECT_FALSE(fs::is_symlink(entry));
    auto removed = repo->remove(items);
    ASSERT_TRUE(removed);
    EXPECT_EQ(removed->size(), items.size());
    EXPECT_TRUE(repo->queryLayers(LayerQuery::all().reference(*appRef)).empty());
}

TEST_F(RealRepoTest, RemoveDeletesLayerAndCacheEntry)
{
    auto appItem = repo->getLayerItem(*appRef, "binary");
    ASSERT_TRUE(appItem.has_value()) << appItem.error().message();
    auto commit = appItem->commit;

    auto runCache = repoRoot / "cache" / commit;
    fs::create_directories(runCache);
    std::ofstream(runCache / "ld.so.cache") << "runtime cache owned by PM";

    auto removed = repo->remove(*appRef, { "binary" }, RemoveMode::Immediate);
    ASSERT_TRUE(removed.has_value()) << removed.error().message();

    ASSERT_EQ(removed->size(), 1);
    EXPECT_EQ(removed->front().commit, commit);

    EXPECT_FALSE(repo->getLayerItem(*appRef, "binary").has_value());
    // after removal the checkpoint layer directory is gone
    EXPECT_FALSE(fs::exists(repoRoot / "layers" / commit));
    EXPECT_TRUE(fs::exists(runCache / "ld.so.cache"));
}

TEST_F(RealRepoTest, BuilderRemoveDeletesAllModulesOfTheReference)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "develop", "locale" })));
    ASSERT_TRUE(repo->publishReference(*appRef));
    const auto items = repo->queryLayers(LayerQuery::all().reference(*appRef));
    ASSERT_EQ(items.size(), 3);

    ASSERT_TRUE(builder::cmdRemoveApp(*repo, { appRef->toString() }, false));
    EXPECT_TRUE(repo->queryLayers(LayerQuery::all().reference(*appRef)).empty());
    for (const auto &item : items) {
        EXPECT_FALSE(fs::exists(repoRoot / "layers" / item.commit));
    }
    EXPECT_TRUE(isAvailable(repo->getLayerItem(*runtimeRef).value()));
    ASSERT_TRUE(builder::cmdRemoveApp(*repo, { appRef->toString() }, false));
}

TEST_F(RealRepoTest, BuilderExportUABRejectsAmbiguousRefInsteadOfPickingNewestVersion)
{
    const auto newer = Reference::parse("stable:com.example.app/2.0.0/x86_64").value();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(newer, { "binary" })));

    auto ociCLI = ocppi::cli::crun::Crun::New("/bin/false");
    ASSERT_TRUE(ociCLI);
    runtime::ContainerBuilder containerBuilder(**ociCLI);
    const api::types::v1::BuilderConfig config{ .repo = "", .version = 1 };
    builder::Builder exporter(std::nullopt, tempDir->path(), *repo, containerBuilder, config);
    const auto result = exporter.exportUAB({ .ref = "stable:com.example.app//x86_64" });
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(), static_cast<int>(utils::error::ErrorCode::AmbiguousReference));
    EXPECT_THAT(result.error().message(), testing::HasSubstr(appRef->toString()));
    EXPECT_THAT(result.error().message(), testing::HasSubstr(newer.toString()));
}

TEST_F(RealRepoTest, BuilderRemoveCleansInterruptedCheckoutWithoutAReadyModule)
{
    const auto pending = Reference::parse("stable:com.example.app/2.0.0/x86_64").value();
    stageModules(moduleSources(pending, { "binary", "develop" }));
    ASSERT_TRUE(repo->getModuleList(pending).empty());
    const auto layers = repo->queryLayers(LayerQuery::all().reference(pending));
    ASSERT_EQ(layers.size(), 2);
    ASSERT_TRUE(builder::cmdRemoveApp(*repo, { pending.toString() }, true));
    EXPECT_TRUE(repo->queryLayers(LayerQuery::all().reference(pending)).empty());
    for (const auto &layer : layers) {
        EXPECT_FALSE(fs::exists(repoRoot / "layers" / layer.commit));
        EXPECT_TRUE(resolveOstreeRef(layer).empty());
    }
    EXPECT_TRUE(repo->getLayerItem(*appRef));
}

TEST_F(RealRepoTest, BuilderRemoveKeepsEveryModuleRemovingAfterCleanupFailure)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "develop", "locale" })));
    fs::rename(repoRoot / "entries", repoRoot / "entries-saved");
    std::ofstream(repoRoot / "entries") << "block module cleanup";
    auto removed = builder::cmdRemoveApp(*repo, { appRef->toString() }, false);
    ASSERT_TRUE(fs::remove(repoRoot / "entries"));
    fs::rename(repoRoot / "entries-saved", repoRoot / "entries");
    ASSERT_TRUE(removed);

    const auto items = repo->queryLayers(LayerQuery::all().reference(*appRef));
    ASSERT_EQ(items.size(), 3);
    for (const auto &item : items) {
        EXPECT_TRUE(item.deleted.value_or(false));
        EXPECT_EQ(item.state, LayerState::Removing);
    }
    ASSERT_TRUE(builder::cmdRemoveApp(*repo, { appRef->toString() }, false));
    EXPECT_TRUE(repo->queryLayers(LayerQuery::all().reference(*appRef)).empty());
    EXPECT_TRUE(isAvailable(repo->getLayerItem(*runtimeRef).value()));
}

TEST_F(RealRepoTest, InterruptedBatchRemovalRetainsAllRecordsUntilRetryCompletes)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "develop", "locale" })));
    const auto items = repo->queryLayers(LayerQuery::all().reference(*appRef));
    ASSERT_EQ(items.size(), 3);

    fs::rename(repoRoot / "entries", repoRoot / "entries-saved");
    std::ofstream(repoRoot / "entries") << "block physical layer cleanup";
    EXPECT_FALSE(repo->remove(items));

    // Simulate interruption after the main layer was physically removed.
    const auto removing = repo->queryLayers(LayerQuery::all().reference(*appRef));
    const auto mainIt = std::find_if(removing.begin(), removing.end(), [](const auto &item) {
        return item.info.packageInfoV2Module == "binary";
    });
    ASSERT_NE(mainIt, removing.end());
    const auto main = *mainIt;
    ASSERT_EQ(main.state, LayerState::Removing);
    fs::remove_all(repoRoot / "layers" / main.commit);
    setOstreeRef(main);
    EXPECT_FALSE(repo->remove(items));
    const auto retained = repo->queryLayers(LayerQuery::all().reference(*appRef));
    ASSERT_EQ(retained.size(), items.size());
    for (const auto &item : retained) {
        EXPECT_EQ(item.state, LayerState::Removing);
        EXPECT_TRUE(item.deleted.value_or(false));
    }

    ASSERT_TRUE(fs::remove(repoRoot / "entries"));
    fs::rename(repoRoot / "entries-saved", repoRoot / "entries");
    repo.reset();
    auto reopened = OSTreeRepo::loadFromPath(repoRoot);
    ASSERT_TRUE(reopened);
    repo = std::move(*reopened);

    auto removed = repo->remove(items);
    ASSERT_TRUE(removed) << removed.error().message();
    ASSERT_EQ(removed->size(), items.size());
    for (const auto &item : items) {
        EXPECT_THAT(*removed, testing::Contains(testing::Field(&LayerItem::commit, item.commit)));
        EXPECT_FALSE(fs::exists(repoRoot / "layers" / item.commit));
    }
    EXPECT_TRUE(repo->queryLayers(LayerQuery::all().reference(*appRef)).empty());
    EXPECT_TRUE(isAvailable(repo->getLayerItem(*runtimeRef).value()));
}

TEST_F(RealRepoTest, RemovingExtraKeepsRemainingModulesPublished)
{
    auto sources = moduleSources(*appRef, { "binary", "develop", "locale" });
    setAppCommand(sources.front());
    ASSERT_TRUE(repo->importLayerDirs(sources));
    ASSERT_TRUE(repo->publishReference(*appRef));
    const auto wrapper = repoRoot / "entries/bin" / appRef->id;
    ASSERT_TRUE(fs::remove(wrapper));
    ASSERT_TRUE(repo->remove(*appRef, { "develop" }, RemoveMode::Immediate));
    EXPECT_THAT(repo->getModuleList(*appRef), testing::ElementsAre("binary", "locale"));
    EXPECT_TRUE(fs::is_symlink(wrapper));
    EXPECT_FALSE(fs::exists(repoRoot / "merged"));
}

TEST_F(RealRepoTest, RemoveGroupsModulesByReference)
{
    for (const auto &ref : { *appRef, *runtimeRef }) {
        const auto kind = ref == *appRef ? "app" : "runtime";
        ASSERT_TRUE(
          repo->importLayerDirs(moduleSources(ref, { "locale", "develop", "doc" }, kind)));
        ASSERT_TRUE(repo->publishReference(ref));
    }
    std::vector<LayerItem> items;
    for (const auto &module : { "develop", "doc" }) {
        for (const auto &ref : { *appRef, *runtimeRef }) {
            items.push_back(repo->getLayerItem(ref, module).value());
        }
    }

    auto removed = repo->remove(items);
    ASSERT_TRUE(removed) << removed.error().message();
    ASSERT_EQ(removed->size(), items.size());
    for (const auto &item : items) {
        EXPECT_EQ(std::count_if(removed->begin(),
                                removed->end(),
                                [&](const auto &removedItem) {
                                    return removedItem.commit == item.commit;
                                }),
                  1);
        EXPECT_FALSE(fs::exists(repoRoot / "layers" / item.commit));
    }

    EXPECT_FALSE(readCache().contains("merged"));
    for (const auto &ref : { *appRef, *runtimeRef }) {
        EXPECT_THAT(repo->getModuleList(ref), testing::ElementsAre("binary", "locale"));
    }
}

TEST_F(RealRepoTest, RemoveReferencesRetainsCompletedGroupsWhenALaterGroupFails)
{
    const auto app = repo->getLayerItem(*appRef).value();
    const auto runtime = repo->getLayerItem(*runtimeRef).value();
    auto stale = runtime;
    stale.commit = "missing-commit";

    auto removed = repo->remove(std::vector<LayerItem>{ stale, app });
    ASSERT_FALSE(removed);
    EXPECT_THAT(removed.error().message(), testing::HasSubstr("layer no longer exists"));
    auto remainingApp = repo->queryLayers(LayerQuery::all().id(appRef->id));
    EXPECT_TRUE(remainingApp.empty());
    EXPECT_FALSE(fs::exists(repoRoot / "layers" / app.commit));
    EXPECT_TRUE(isAvailable(repo->getLayerItem(*runtimeRef).value()));
    EXPECT_FALSE(repo->getDefaultView(*runtimeRef).empty());
    EXPECT_TRUE(fs::exists(repoRoot / "layers" / runtime.commit));

    auto retried = repo->remove(runtime);
    ASSERT_TRUE(retried) << retried.error().message();
    ASSERT_EQ(retried->size(), 1);
    EXPECT_EQ(retried->front().commit, runtime.commit);
}

TEST_F(RealRepoTest, CleanKeepsOnlyReservedReadyModules)
{
    for (const auto &ref : { *appRef, *runtimeRef }) {
        const auto kind = ref == *appRef ? "app" : "runtime";
        ASSERT_TRUE(
          repo->importLayerDirs(moduleSources(ref, { "locale", "develop", "doc" }, kind)));
        ASSERT_TRUE(repo->publishReference(ref));
    }
    auto items = repo->queryLayers(LayerQuery::all());
    std::vector<LayerItem> reserved;
    for (const auto &item : items) {
        if (item.info.packageInfoV2Module == "binary"
            || item.info.packageInfoV2Module == "locale") {
            reserved.push_back(item);
        }
    }
    ASSERT_EQ(reserved.size(), 4);
    ASSERT_TRUE(repo->clean(reserved));
    EXPECT_FALSE(readCache().contains("merged"));
    for (const auto &ref : { *appRef, *runtimeRef }) {
        EXPECT_THAT(repo->getModuleList(ref), testing::ElementsAre("binary", "locale"));
    }
    EXPECT_FALSE(repo->getDefaultView(*runtimeRef).empty());
}

TEST_F(RealRepoTest, CleanRemovesPendingLayersWithInvalidVersionMetadata)
{
    const auto ref = Reference::parse("stable:com.example.invalid/1.0.0/x86_64").value();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(ref, { "binary" })));
    const auto item = repo->getLayerItem(ref).value();
    auto document = readCache();
    for (auto &layer : document["layers"]) {
        if (layer["commit"] == item.commit) {
            layer["info"]["version"] = "invalid";
            layer["state"] = "checking-out";
        }
    }
    std::ofstream(repoRoot / "states.json") << document.dump();
    repo.reset();
    auto reopened = OSTreeRepo::loadFromPath(repoRoot);
    ASSERT_TRUE(reopened);
    repo = std::move(*reopened);
    auto reserved = repo->queryLayers(LayerQuery::available());
    ASSERT_EQ(reserved.size(), 2);

    ASSERT_TRUE(repo->clean(reserved));
    auto remaining = repo->queryLayers(LayerQuery::all().id(ref.id));
    EXPECT_TRUE(remaining.empty());
    EXPECT_FALSE(fs::exists(repoRoot / "layers" / item.commit));
    EXPECT_TRUE(isAvailable(repo->getLayerItem(*appRef).value()));
    EXPECT_TRUE(isAvailable(repo->getLayerItem(*runtimeRef).value()));
}

TEST_F(RealRepoTest, ExactRemovalBatchRejectsStaleItemsWithoutDeletingCurrentLayers)
{
    const auto original = repo->getLayerItem(*appRef).value();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "develop" })));
    const auto develop = repo->getLayerItem(*appRef, "develop").value();
    const auto source = repoRoot / "layersrc-com.example.app";
    std::ofstream(source / "files/replacement") << "updated content";
    ASSERT_TRUE(repo->importLayerDir(LayerDir(source)));
    auto imported = repo->getLayerItem(*appRef);
    ASSERT_TRUE(imported) << imported.error().message();
    ASSERT_NE(imported->commit, original.commit);

    // A retained generation can be cleaned without unsetting the replacement's ref.
    ASSERT_EQ(resolveOstreeRef(*imported), imported->commit);
    ASSERT_TRUE(repo->remove(original));
    EXPECT_EQ(repo->getLayerItem(*appRef)->commit, imported->commit);
    EXPECT_EQ(resolveOstreeRef(*imported), imported->commit);
    const auto before = readCache();
    for (const auto &items :
         std::vector<std::vector<LayerItem>>{ { original, develop }, { develop, original } }) {
        auto removed = repo->remove(items);
        ASSERT_FALSE(removed);
        EXPECT_THAT(removed.error().message(), testing::HasSubstr("layer no longer exists"));
        EXPECT_EQ(readCache(), before);
        auto current = repo->getLayerItem(*appRef);
        ASSERT_TRUE(current);
        EXPECT_EQ(current->commit, imported->commit);
        EXPECT_TRUE(isAvailable(*current));
        EXPECT_TRUE(isAvailable(*repo->getLayerItem(*appRef, "develop")));
        EXPECT_TRUE(fs::exists(repoRoot / "layers" / develop.commit));
        EXPECT_TRUE(fs::exists(repoRoot / "layers" / current->commit / "files/replacement"));
    }
}

TEST_F(RealRepoTest, PruneRetainsRecordedStatesAndCollectsCommitsKeptOnlyByObsoletePins)
{
    ASSERT_TRUE(repo->importLayerDirs(
      moduleSources(*appRef, { "locale", "develop", "doc", "retired", "removing" })));
    auto retained = repo->queryLayers(LayerQuery::all().reference(*appRef));
    for (auto &item : retained) {
        const auto &module = item.info.packageInfoV2Module;
        if (module == "develop") {
            item.state = LayerState::CheckingOut;
        } else if (module == "doc") {
            item.state = LayerState::CheckingOut;
        } else if (module == "retired" || module == "removing") {
            item.deleted = true;
            if (module == "removing") {
                item.state = LayerState::Removing;
            }
        }
        EXPECT_EQ(resolveOstreeRef(item), item.commit);
        setOstreeRef(item);
        EXPECT_TRUE(resolveOstreeRef("local:linglong/layers/" + item.commit).empty());
    }

    auto orphanRef =
      importLayer("org.example.orphan", "1.0.0", "runtime", "binary", { "files/orphan" });
    ASSERT_TRUE(orphanRef);
    const auto orphan = repo->getLayerItem(*orphanRef).value();
    setOstreeRef(orphan);
    RepoCache cache(repoRoot / "states.json");
    ASSERT_TRUE(cache.load());
    ASSERT_TRUE(cache.updateLayerItems(retained));
    ASSERT_TRUE(cache.commit());
    auto removing = orphan;
    removing.state = LayerState::Removing;
    removing.deleted = true;
    ASSERT_TRUE(cache.updateLayerItems({ removing }));
    ASSERT_TRUE(cache.commit());
    ASSERT_TRUE(cache.deleteLayerItem(orphan));
    ASSERT_TRUE(cache.commit());
    const auto obsoletePin = "local:linglong/layers/" + orphan.commit;
    setOstreeRef(obsoletePin, orphan.commit.c_str());

    ASSERT_TRUE(repo->prune());
    for (const auto &item : retained) {
        EXPECT_TRUE(hasOstreeCommit(item.commit)) << item.info.packageInfoV2Module;
    }
    EXPECT_FALSE(hasOstreeCommit(orphan.commit));
    EXPECT_TRUE(resolveOstreeRef(obsoletePin).empty());

    // Rebuilding a different module view still needs the retained trees and files.
    expectRunnableModules(*repo, *appRef, 2);
}

TEST_F(RealRepoTest, OrphanCleanupKeepsPendingLayersDeferredViewsAndUnrelatedRefs)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "locale" })));
    ASSERT_TRUE(repo->publishReference(*appRef));
    const auto locale = repo->getLayerItem(*appRef, "locale").value();
    ASSERT_TRUE(repo->remove(*appRef, { "locale" }, RemoveMode::Deferred));
    auto pending = repo->getLayerItem(*runtimeRef).value();
    pending.state = LayerState::CheckingOut;
    RepoCache cache(repoRoot / "states.json");
    ASSERT_TRUE(cache.load());
    ASSERT_TRUE(cache.updateLayerItems({ pending }));
    ASSERT_TRUE(cache.commit());
    setOstreeRef("local:custom/backup", pending.commit.c_str());
    ASSERT_TRUE(repo->cleanOrphans());
    EXPECT_EQ(resolveOstreeRef("local:custom/backup"), pending.commit);
    for (const auto &item : { pending, locale }) {
        EXPECT_TRUE(fs::exists(repoRoot / "layers" / item.commit));
        EXPECT_EQ(resolveOstreeRef(item), item.commit);
        EXPECT_TRUE(hasOstreeCommit(item.commit));
    }
}

TEST_F(RealRepoTest, PruneRetainsUnrecordedModuleRefsUntilTheyAreRemoved)
{
    auto legacyRef =
      importLayer("org.example.legacy", "1.0.0", "runtime", "binary", { "files/legacy" });
    ASSERT_TRUE(legacyRef);
    const auto legacy = repo->getLayerItem(*legacyRef).value();
    setOstreeRef(legacy, legacy.commit.c_str());
    RepoCache cache(repoRoot / "states.json");
    ASSERT_TRUE(cache.load());
    auto removing = legacy;
    removing.state = LayerState::Removing;
    removing.deleted = true;
    ASSERT_TRUE(cache.updateLayerItems({ removing }));
    ASSERT_TRUE(cache.commit());
    ASSERT_TRUE(cache.deleteLayerItem(legacy));
    ASSERT_TRUE(cache.commit());

    ASSERT_TRUE(repo->prune());
    EXPECT_TRUE(repo->queryLayers(LayerQuery::all().reference(*legacyRef)).empty());
    EXPECT_EQ(resolveOstreeRef(legacy), legacy.commit);
    EXPECT_TRUE(hasOstreeCommit(legacy.commit));

    setOstreeRef(legacy);
    ASSERT_TRUE(repo->prune());
    EXPECT_FALSE(hasOstreeCommit(legacy.commit));
}

TEST_F(RealRepoTest, PruneDoesNotDeleteObjectsWhenARecordedCommitCannotBeTraversed)
{
    auto orphanRef =
      importLayer("org.example.orphan", "1.0.0", "runtime", "binary", { "files/orphan" });
    ASSERT_TRUE(orphanRef);
    const auto orphan = repo->getLayerItem(*orphanRef).value();
    setOstreeRef(orphan);
    auto missing = repo->getLayerItem(*appRef).value();
    missing.commit = std::string(64, 'f');
    missing.state = LayerState::CheckingOut;
    RepoCache cache(repoRoot / "states.json");
    ASSERT_TRUE(cache.load());
    auto removing = orphan;
    removing.state = LayerState::Removing;
    removing.deleted = true;
    ASSERT_TRUE(cache.updateLayerItems({ removing }));
    ASSERT_TRUE(cache.commit());
    ASSERT_TRUE(cache.deleteLayerItem(orphan));
    ASSERT_TRUE(cache.commit());
    ASSERT_TRUE(cache.addLayerItem(missing));
    ASSERT_TRUE(cache.commit());

    auto pruned = repo->prune();
    ASSERT_FALSE(pruned);
    EXPECT_THAT(pruned.error().message(), testing::HasSubstr(missing.commit));
    EXPECT_TRUE(hasOstreeCommit(orphan.commit));
}

TEST_F(RealRepoTest, PruneAfterRemovalSucceeds)
{
    auto removed = repo->remove(*appRef, { "binary" }, RemoveMode::Immediate);
    ASSERT_TRUE(removed.has_value()) << removed.error().message();

    auto pruned = repo->prune();
    EXPECT_TRUE(pruned.has_value()) << pruned.error().message();
}

TEST_F(RealRepoTest, PruneWaitsForTheRepositoryWriter)
{
    using namespace std::chrono_literals;
    auto writer = std::make_unique<RepositoryWriteLock>(repoRoot);
    ASSERT_TRUE(*writer);
    std::promise<void> started;
    auto pruning = std::async(std::launch::async, [&] {
        started.set_value();
        return repo->prune();
    });
    started.get_future().wait();
    EXPECT_EQ(pruning.wait_for(50ms), std::future_status::timeout);

    writer.reset();
    auto pruned = pruning.get();
    ASSERT_TRUE(pruned) << pruned.error().message();
}

TEST_F(RealRepoTest, ConcurrentRepositoryInstancesPreserveBothImports)
{
    auto second = OSTreeRepo::loadFromPath(repoRoot);
    ASSERT_TRUE(second);
    const auto firstRef = Reference::parse("stable:com.example.first/1.0.0/x86_64").value();
    const auto secondRef = Reference::parse("stable:com.example.second/1.0.0/x86_64").value();
    auto firstSources = moduleSources(firstRef, { "binary" });
    auto secondSources = moduleSources(secondRef, { "binary" });
    std::promise<void> start;
    auto ready = start.get_future().share();
    auto firstImport = std::async(std::launch::async, [&] {
        ready.wait();
        return repo->importLayerDirs(firstSources);
    });
    auto secondImport = std::async(std::launch::async, [&] {
        ready.wait();
        return (*second)->importLayerDirs(secondSources);
    });
    start.set_value();
    auto firstResult = firstImport.get();
    auto secondResult = secondImport.get();
    ASSERT_TRUE(firstResult) << firstResult.error().message();
    ASSERT_TRUE(secondResult) << secondResult.error().message();

    auto reopened = OSTreeRepo::loadFromPath(repoRoot);
    ASSERT_TRUE(reopened);
    for (const auto &ref : { firstRef, secondRef }) {
        auto item = (*reopened)->getLayerItem(ref);
        ASSERT_TRUE(item);
        EXPECT_TRUE(isAvailable(*item));
    }
}

TEST_F(RealRepoTest, CleanPreservesReservedLayersAndDeletesAllOthers)
{
    auto reserved = repo->getLayerItem(*appRef);
    ASSERT_TRUE(reserved.has_value()) << reserved.error().message();

    auto runtimeItem = repo->getLayerItem(*runtimeRef);
    ASSERT_TRUE(runtimeItem);
    auto runCache = repoRoot / "cache" / runtimeItem->commit;
    fs::create_directories(runCache);
    std::ofstream(runCache / "ld.so.cache") << "runtime cache owned by PM";

    auto cleaned = repo->clean({ *reserved });
    ASSERT_TRUE(cleaned.has_value()) << cleaned.error().message();

    EXPECT_TRUE(repo->getLayerItem(*appRef));
    EXPECT_FALSE(repo->getLayerItem(*runtimeRef));
    EXPECT_TRUE(fs::exists(repoRoot / "layers" / reserved->commit));
    EXPECT_TRUE(fs::exists(runCache / "ld.so.cache"));
}

TEST_F(RealRepoTest, CheckoutRetryReusesAnAlreadyCompleteDirectory)
{
    auto pending = repo->getLayerItem(*appRef).value();
    const auto directory = repoRoot / "layers" / pending.commit;
    const auto modifiedAt = fs::last_write_time(directory);
    pending.state = LayerState::CheckingOut;
    RepoCache cache(repoRoot / "states.json");
    ASSERT_TRUE(cache.load());
    ASSERT_TRUE(cache.updateLayerItems({ pending }));
    ASSERT_TRUE(cache.commit());
    ASSERT_TRUE(repo->reloadCache());

    service::Task task;
    LayerView prepared;
    auto retried = repo->prepareModules(task, *appRef, { "binary" }, {}, &prepared);
    ASSERT_TRUE(retried) << retried.error().message();
    ASSERT_EQ(prepared.size(), 1);
    EXPECT_EQ(prepared.front().commit, pending.commit);
    EXPECT_TRUE(isAvailable(prepared.front()));
    EXPECT_EQ(fs::last_write_time(directory), modifiedAt);
    EXPECT_TRUE(fs::exists(directory / "files/usr/bin/hello"));
}

TEST_F(RealRepoTest, CheckoutRetryRestoresIncompletePublishedDirectory)
{
    for (const auto &damage : { "missing metadata", "truncated metadata", "missing files" }) {
        SCOPED_TRACE(damage);
        auto pending = repo->getLayerItem(*appRef).value();
        const auto directory = repoRoot / "layers" / pending.commit;
        pending.state = LayerState::CheckingOut;
        RepoCache cache(repoRoot / "states.json");
        ASSERT_TRUE(cache.load());
        ASSERT_TRUE(cache.updateLayerItems({ pending }));
        ASSERT_TRUE(cache.commit());
        ASSERT_TRUE(repo->reloadCache());

        if (std::string(damage) == "missing files") {
            ASSERT_GT(fs::remove_all(directory / "files"), 0);
        } else {
            // Unlink first so the OSTree object cannot be modified through a hard link.
            ASSERT_TRUE(fs::remove(directory / "info.json"));
            if (std::string(damage) == "truncated metadata") {
                std::ofstream(directory / "info.json") << "{";
            }
        }
        service::Task task;
        LayerView prepared;
        auto retried = repo->prepareModules(task, *appRef, { "binary" }, {}, &prepared);
        ASSERT_TRUE(retried) << retried.error().message();
        ASSERT_EQ(prepared.size(), 1);
        EXPECT_EQ(prepared.front().commit, pending.commit);
        EXPECT_TRUE(isAvailable(prepared.front()));
        auto info = LayerDir(directory).info();
        ASSERT_TRUE(info) << info.error().message();
        EXPECT_EQ(info->id, appRef->id);
        EXPECT_EQ(utils::readFile(directory / "files/usr/bin/hello").value(), "test content");
    }
}

TEST_F(RealRepoTest, CheckoutRetryRemovesLeftoverContentAndFileTypeConflicts)
{
    for (const bool directoryConflict : { false, true }) {
        SCOPED_TRACE(directoryConflict);
        const auto ref =
          Reference::parse(directoryConflict ? "stable:com.example.retry.directory/1.0.0/x86_64"
                                             : "stable:com.example.retry.file/1.0.0/x86_64")
            .value();
        auto sources = moduleSources(ref, { "binary" });
        fs::rename(repoRoot / "layers", repoRoot / "layers-saved");
        std::ofstream(repoRoot / "layers") << "interrupt module checkout";
        EXPECT_FALSE(repo->importLayerDirs(sources));
        ASSERT_TRUE(fs::remove(repoRoot / "layers"));
        fs::rename(repoRoot / "layers-saved", repoRoot / "layers");

        auto pending = repo->getLayerItem(ref);
        ASSERT_TRUE(pending);
        EXPECT_EQ(pending->state, LayerState::CheckingOut);
        const auto layerDir = repoRoot / "layers" / pending->commit;
        // An interrupted checkout may have already written metadata in the staging directory.
        const auto staging = repoRoot / "layers/.checkout";
        ASSERT_TRUE(fs::create_directories(staging / "files"));
        fs::copy_file(sources.front().directory.path() / "info.json", staging / "info.json");
        std::ofstream(staging / "extra") << "leftover root file";
        std::ofstream(staging / "files/stale") << "leftover nested file";
        if (directoryConflict) {
            fs::create_directories(staging / "files/binary");
            std::ofstream(staging / "files/binary/extra") << "directory in place of a file";
        } else {
            std::ofstream(staging / "files/binary") << "old file content";
        }

        service::Task task;
        auto retried = repo->prepareModules(task, ref, { "binary" }, {});
        ASSERT_TRUE(retried) << retried.error().message();
        EXPECT_FALSE(fs::exists(staging));
        EXPECT_TRUE(isAvailable(repo->getLayerItem(ref).value()));
        auto current = repo->getLayerDir(ref);
        ASSERT_TRUE(current);
        EXPECT_EQ(current->path(), layerDir);
        EXPECT_FALSE(fs::exists(current->path() / "extra"));
        EXPECT_FALSE(fs::exists(current->path() / "files/stale"));
        EXPECT_TRUE(fs::is_regular_file(current->path() / "files/binary"));
        std::ifstream binary(current->path() / "files/binary");
        std::string content;
        std::getline(binary, content);
        EXPECT_EQ(content, "binary");
    }
}

TEST_F(RealRepoTest, CleanRemovesIncompleteInstallationsAndPreservesReadyModules)
{
    ASSERT_TRUE(repo->publishReference(*appRef));
    auto developSources = moduleSources(*appRef, { "develop" });
    fs::rename(repoRoot / "entries", repoRoot / "entries-saved");
    std::ofstream(repoRoot / "entries") << "interrupt module preparation";
    EXPECT_FALSE(repo->importLayerDirs(developSources));
    ASSERT_TRUE(fs::remove(repoRoot / "entries"));
    fs::rename(repoRoot / "entries-saved", repoRoot / "entries");

    const auto pendingRef = Reference::parse("stable:com.example.pending/1.0.0/x86_64").value();
    auto pendingSources = moduleSources(pendingRef, { "binary" });
    fs::rename(repoRoot / "layers", repoRoot / "layers-saved");
    std::ofstream(repoRoot / "layers") << "interrupt module checkout";
    EXPECT_FALSE(repo->importLayerDirs(pendingSources));
    ASSERT_TRUE(fs::remove(repoRoot / "layers"));
    fs::rename(repoRoot / "layers-saved", repoRoot / "layers");

    auto merging = repo->getLayerItem(*appRef, "develop");
    ASSERT_TRUE(merging);
    EXPECT_EQ(merging->state, LayerState::CheckingOut);
    EXPECT_FALSE(merging->deleted.value_or(false));
    EXPECT_TRUE(fs::exists(repoRoot / "layers" / merging->commit));
    auto checkingOut = repo->getLayerItem(pendingRef);
    ASSERT_TRUE(checkingOut);
    EXPECT_EQ(checkingOut->state, LayerState::CheckingOut);
    EXPECT_FALSE(checkingOut->deleted.value_or(false));

    auto reserved = repo->queryLayers(LayerQuery::available());
    ASSERT_EQ(reserved.size(), 2);
    auto cleaned = repo->clean(reserved);
    ASSERT_TRUE(cleaned) << cleaned.error().message();

    EXPECT_EQ(repo->getModuleList(*appRef), (std::vector<std::string>{ "binary" }));
    EXPECT_TRUE(isAvailable(repo->getLayerItem(*runtimeRef).value()));
    EXPECT_FALSE(repo->getLayerItem(*appRef, "develop"));
    EXPECT_FALSE(fs::exists(repoRoot / "layers" / merging->commit));
    EXPECT_TRUE(repo->queryLayers(LayerQuery::all().reference(pendingRef)).empty());
    auto merged = repo->getLayerDir(*appRef, "binary");
    ASSERT_TRUE(merged);
    EXPECT_TRUE(fs::exists(merged->path() / "files/usr/bin/hello"));
}

TEST_F(RealRepoTest, OmittedArchitectureSelectsHostAndExplicitArchitectureIsPreserved)
{
    const auto host = package::Architecture::currentCPUArchitecture();
    const auto other =
      package::Architecture::parse(host.toString() == "arm64" ? "x86_64" : "arm64").value();
    const auto query = FuzzyReference::parse("org.example.MultiArch").value();
    const auto native = Reference::parse("main:" + query.id + "/1.0.0/" + host.toString()).value();
    const auto foreign =
      Reference::parse("main:" + query.id + "/2.0.0/" + other.toString()).value();

    ASSERT_TRUE(repo->importLayerDirs(moduleSources(foreign, { "binary" }, "runtime")));
    EXPECT_FALSE(repo->resolveLocal(query));
    EXPECT_FALSE(repo->resolveLocal(query, LocalResolvePolicy::Requirement));
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(native, { "binary" }, "runtime")));
    EXPECT_EQ(builder::detail::resolveExportReference(*repo, query).value(), native);
    EXPECT_EQ(repo->resolveLocal(query).value(), native);
    EXPECT_EQ(repo->resolveLocal(query, LocalResolvePolicy::Requirement).value(), native);

    const auto explicitArch = FuzzyReference::parse(query.id + "//" + other.toString()).value();
    EXPECT_EQ(builder::detail::resolveExportReference(*repo, explicitArch).value(), foreign);
    EXPECT_EQ(repo->resolveLocal(explicitArch).value(), foreign);
    EXPECT_EQ(repo->resolveLocal(explicitArch, LocalResolvePolicy::Requirement).value(), foreign);
    EXPECT_FALSE(query.arch);
    EXPECT_FALSE(query.channel);
}

TEST_F(RealRepoTest, LocalTargetIsChannelAgnosticWhileRequirementsDefaultToMain)
{
    const auto unspecified =
      FuzzyReference::parse(appRef->id).value().withFallbackArch(appRef->arch);
    EXPECT_EQ(repo->resolveLocal(unspecified).value(), *appRef);
    EXPECT_FALSE(repo->resolveLocal(unspecified, LocalResolvePolicy::Requirement));

    const auto testing = Reference::parse("testing:com.example.app/1.0.0/x86_64").value();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(testing, { "binary" })));
    const auto stableFuzzy = FuzzyReference::parse(appRef->toString()).value();
    const auto testingFuzzy = FuzzyReference::parse(testing.toString()).value();
    EXPECT_EQ(repo->resolveLocal(stableFuzzy, LocalResolvePolicy::Requirement).value(), *appRef);
    EXPECT_EQ(repo->resolveLocal(testingFuzzy, LocalResolvePolicy::Requirement).value(), testing);
    EXPECT_FALSE(repo->resolveLocal(unspecified, LocalResolvePolicy::Requirement));
    EXPECT_EQ(repo->resolveLocal(unspecified).value(), *appRef);
    auto ambiguous = builder::detail::resolveExportReference(*repo, unspecified);
    ASSERT_FALSE(ambiguous);
    EXPECT_EQ(ambiguous.error().code(),
              static_cast<int>(utils::error::ErrorCode::AmbiguousReference));
    EXPECT_EQ(ambiguous.error().message(), appRef->toString() + "\n" + testing.toString());

    const auto main = Reference::parse("main:com.example.app/1.0.0/x86_64").value();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(main, { "binary" })));
    EXPECT_EQ(repo->resolveLocal(unspecified, LocalResolvePolicy::Requirement).value(), main);
    EXPECT_EQ(repo->resolveLocal(unspecified).value(), *appRef);
    EXPECT_FALSE(builder::detail::resolveExportReference(*repo, unspecified));
    EXPECT_EQ(repo->resolveLocal(stableFuzzy).value(), *appRef);
    EXPECT_EQ(repo->resolveLocal(testingFuzzy, LocalResolvePolicy::Requirement).value(), testing);
}

TEST_F(RealRepoTest, BuilderExportUsesAllExplicitFieldsAndDeduplicatesModules)
{
    const auto older = Reference::parse("main:org.example.Runtime/1.0.0/x86_64").value();
    const auto newer = Reference::parse("main:org.example.Runtime/2.0.0/x86_64").value();
    const auto beta = Reference::parse("beta:org.example.Runtime/2.0.0/x86_64").value();
    for (const auto &ref : { older, newer, beta }) {
        ASSERT_TRUE(repo->importLayerDirs(moduleSources(ref, { "binary", "develop" }, "runtime")));
    }
    auto resolve = [&](const std::string &input) {
        return builder::detail::resolveExportReference(
          *repo,
          FuzzyReference::parse(input).value().withFallbackArch(older.arch));
    };
    auto expectAmbiguous = [&](const std::string &input, const std::string &expected) {
        SCOPED_TRACE(input);
        auto result = resolve(input);
        ASSERT_FALSE(result);
        EXPECT_EQ(result.error().code(),
                  static_cast<int>(utils::error::ErrorCode::AmbiguousReference));
        EXPECT_EQ(result.error().message(), expected);
    };
    const auto mainRefs = older.toString() + "\n" + newer.toString();
    expectAmbiguous(older.id, beta.toString() + "\n" + mainRefs);
    expectAmbiguous("main:" + older.id, mainRefs);
    expectAmbiguous(older.id + "/2.0.0", beta.toString() + "\n" + newer.toString());
    EXPECT_EQ(resolve(older.id + "/1.0.0").value(), older);
    EXPECT_EQ(resolve("beta:" + older.id).value(), beta);
    EXPECT_EQ(resolve(newer.toString()).value(), newer);
    EXPECT_FALSE(resolve("testing:" + older.id));
    EXPECT_FALSE(resolve("main:" + older.id + "/2.0.0/arm64"));
    for (const auto &input : { older.id, "main:" + older.id }) {
        const auto query = FuzzyReference::parse(input).value().withFallbackArch(older.arch);
        EXPECT_EQ(repo->resolveLocal(query, LocalResolvePolicy::Requirement).value(), newer);
    }
}

TEST_F(RealRepoTest, LocalResolutionTreatsUnavailableLayersAsNotInstalled)
{
    // A Ready extra module must not make an unavailable primary a candidate.
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "develop" })));
    auto item = repo->getLayerItem(*appRef);
    ASSERT_TRUE(item);
    const auto fuzzy = FuzzyReference::parse(appRef->toString()).value();
    RepoCache cache(repoRoot / "states.json");
    ASSERT_TRUE(cache.load());

    for (const auto &[state, deleted] :
         std::vector<std::pair<LayerState, bool>>{ { LayerState::CheckingOut, false },
                                                   { LayerState::Ready, true },
                                                   { LayerState::Removing, true } }) {
        SCOPED_TRACE(nlohmann::json(state).dump() + (deleted ? ":deleted" : ":undeleted"));
        item->state = state;
        item->deleted = deleted;
        ASSERT_TRUE(cache.updateLayerItems({ *item }));
        ASSERT_TRUE(cache.commit());

        repo.reset();
        auto reopened = OSTreeRepo::loadFromPath(repoRoot);
        ASSERT_TRUE(reopened) << reopened.error().message();
        repo = std::move(*reopened);

        ASSERT_TRUE(isAvailable(repo->getLayerItem(*appRef, "develop").value()));
        for (const auto &result : { repo->resolveLocal(fuzzy),
                                    builder::detail::resolveExportReference(*repo, fuzzy),
                                    repo->resolveLocal(fuzzy, LocalResolvePolicy::Requirement) }) {
            ASSERT_FALSE(result);
            EXPECT_EQ(result.error().code(),
                      static_cast<int>(utils::error::ErrorCode::AppNotFoundFromLocal));
        }
    }
}

TEST_F(RealRepoTest, LocalTargetSelectsHighestMatchingVersionAcrossChannels)
{
    const auto older = Reference::parse("main:org.example.latest/1.0.0/x86_64").value();
    const auto newer = Reference::parse("main:org.example.latest/2.0.0/x86_64").value();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(older, { "binary" }, "runtime")));
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(newer, { "binary" }, "runtime")));

    auto resolve = [&](const std::string &input) {
        return repo->resolveLocal(
          FuzzyReference::parse(input).value().withFallbackArch(older.arch));
    };

    EXPECT_EQ(resolve(older.id).value(), newer);
    EXPECT_EQ(resolve("main:" + older.id).value(), newer);
    EXPECT_EQ(resolve(older.id + "/1.0.0").value(), older);

    const auto beta = Reference::parse("beta:org.example.latest/3.0.0/x86_64").value();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(beta, { "binary" }, "runtime")));
    EXPECT_EQ(resolve("beta:" + older.id).value(), beta);
    EXPECT_EQ(resolve(older.id).value(), beta);
    EXPECT_EQ(resolve("main:" + older.id).value(), newer);
    EXPECT_EQ(resolve(older.id + "/2.0.0").value(), newer);

    const auto betaOlder = Reference::parse("beta:org.example.latest/1.5.0/x86_64").value();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(betaOlder, { "binary" }, "runtime")));
    EXPECT_EQ(resolve("beta:" + older.id).value(), beta);
}

TEST_F(RealRepoTest, LocalTargetsRequireExactVersionsWhileRequirementsAllowCompatibleVersions)
{
    const auto older = Reference::parse("main:com.example.semantic/1.2.3/x86_64").value();
    const auto newer = Reference::parse("main:com.example.semantic/1.2.4/x86_64").value();
    const auto incompatible = Reference::parse("main:com.example.semantic/1.3.0/x86_64").value();
    for (const auto &ref : { older, newer, incompatible }) {
        ASSERT_TRUE(repo->importLayerDirs(moduleSources(ref, { "binary" }, "runtime")));
    }
    const auto fuzzy = FuzzyReference::parse("com.example.semantic/1.2/x86_64").value();
    auto unmatched = repo->resolveLocal(fuzzy);
    ASSERT_FALSE(unmatched);
    EXPECT_EQ(unmatched.error().code(),
              static_cast<int>(utils::error::ErrorCode::LayerCompatibilityError));
    EXPECT_EQ(repo->resolveLocal(fuzzy, LocalResolvePolicy::Requirement).value(), newer);
    const auto beta = Reference::parse("beta:com.example.semantic/1.2.5/x86_64").value();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(beta, { "runtime" }, "runtime")));
    const auto explicitBeta = FuzzyReference::parse("beta:com.example.semantic/1.2/x86_64").value();
    EXPECT_EQ(repo->resolveLocal(explicitBeta, LocalResolvePolicy::Requirement).value(), beta);
    EXPECT_FALSE(repo->resolveLocal(explicitBeta, LocalResolvePolicy::Target));
    EXPECT_EQ(repo->resolveLocal(fuzzy, LocalResolvePolicy::Requirement).value(), newer);
    EXPECT_FALSE(builder::detail::resolveExportReference(*repo, fuzzy));
    EXPECT_EQ(
      builder::detail::resolveExportReference(*repo, FuzzyReference::parse(beta.toString()).value())
        .value(),
      beta);
    EXPECT_EQ(repo->resolveLocal(FuzzyReference::parse(older.toString()).value()).value(), older);

    const auto missing = FuzzyReference::parse("com.example.semantic/2.0/x86_64").value();
    for (const auto &result : { repo->resolveLocal(missing),
                                builder::detail::resolveExportReference(*repo, missing),
                                repo->resolveLocal(missing, LocalResolvePolicy::Requirement) }) {
        ASSERT_FALSE(result);
        EXPECT_EQ(result.error().code(),
                  static_cast<int>(utils::error::ErrorCode::LayerCompatibilityError));
    }
}

TEST_F(RealRepoTest, ListLocalAppsReturnsLatestVersionPerApp)
{
    importLayer("com.example.app", "2.0.0", "app", "binary", { "files/usr/bin/hello2" });

    auto apps = repo->listLocalApps();
    ASSERT_TRUE(apps.has_value()) << apps.error().message();
    // Only the latest version of com.example.app remains; runtime layers are
    // filtered out by kind.
    ASSERT_EQ(apps->size(), 1);
    EXPECT_EQ(apps->at(0).id, "com.example.app");
    EXPECT_EQ(apps->at(0).version, "2.0.0");
}

TEST_F(RealRepoTest, ListLocalAppsKeepsArchitecturesSeparateAcrossChannels)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "locale" })));
    ASSERT_TRUE(repo->publishReference(*appRef));
    const auto prepared = Reference::parse("testing:com.example.app/2.0.0/x86_64").value();
    const auto otherArch = Reference::parse("testing:com.example.app/2.0.0/arm64").value();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(prepared, { "binary", "develop" })));
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(otherArch, { "binary" })));

    auto apps = repo->listLocalApps();
    ASSERT_TRUE(apps) << apps.error().message();
    ASSERT_EQ(apps->size(), 2);
    std::vector<Reference> defaults;
    for (const auto &info : *apps) {
        defaults.push_back(Reference::fromPackageInfo(info).value());
    }
    EXPECT_THAT(defaults, testing::UnorderedElementsAre(prepared, otherArch));

    auto sources = repo->queryLayers(LayerQuery::available().id(appRef->id).architecture("x86_64"));
    EXPECT_THAT(
      sources,
      testing::Contains(
        testing::Field(&LayerItem::info, testing::Field(&PackageInfoV2::channel, "testing"))));
    EXPECT_TRUE(isAvailable(*repo->getLayerItem(prepared)));
}

TEST_F(RealRepoTest, CurrentAppDefaultsToHostWithoutFallingBackToAnotherArchitecture)
{
    const auto host = package::Architecture::currentCPUArchitecture().toString();
    const std::string other = host == "arm64" ? "x86_64" : "arm64";
    const auto native = Reference::parse("main:org.example.MultiArch/1.0.0/" + host).value();
    const auto foreign = Reference::parse("beta:org.example.MultiArch/2.0.0/" + other).value();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(foreign, { "binary" })));

    auto *repository = repo.get();
    ImportPackageManager manager(std::move(repo), repoRoot / "running.lock");
    EXPECT_EQ(manager.findCurrentAppRef(native.id, std::nullopt).value(), std::nullopt);
    ASSERT_TRUE(repository->importLayerDirs(moduleSources(native, { "runtime" })));
    EXPECT_EQ(manager.findCurrentAppRef(native.id, std::nullopt).value(), native);
    EXPECT_EQ(manager.findCurrentAppRef(native.id, other).value(), foreign);
}

TEST_F(RealRepoTest, UpgradeRejectsInstalledChannelThatIsNotCurrent)
{
    const auto newer = Reference::parse("beta:com.example.app/2.0.0/x86_64").value();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(newer, { "binary", "develop" })));
    auto owner = std::make_unique<RealRepoInstallMock>(repoRoot);
    ASSERT_TRUE(owner->openExisting(makeRepoConfig()));
    auto *repository = owner.get();
    EXPECT_CALL(*repository, matchRemoteByPriority(testing::_, testing::_)).Times(0);
    ImportPackageManager manager(std::move(owner), repoRoot / "running.lock");
    auto action = service::PackageUpdateAction::create(
      { api::types::v1::PackageManager1Package{ .arch = appRef->arch.toString(),
                                                .channel = appRef->channel,
                                                .id = appRef->id } },
      false,
      true,
      manager,
      *repository);
    ASSERT_TRUE(action->prepare());
    service::PackageTask task;
    auto result = action->doAction(task);
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(),
              static_cast<int>(utils::error::ErrorCode::AppUpgradeTargetMismatch));
    EXPECT_EQ(result.error().message(), newer.toString());
    EXPECT_FALSE(repository->getDefaultView(*appRef).empty());
    EXPECT_FALSE(repository->getDefaultView(newer).empty());
}

TEST_F(RealRepoTest, DefaultAppSelectionIgnoresHigherVersionWithoutMainModule)
{
    const auto newer = Reference::parse("beta:com.example.app/2.0.0/x86_64").value();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(newer, { "binary", "develop" })));
    auto check = [&](const Reference &expected) {
        const auto apps = repo->listLocalApps();
        ASSERT_TRUE(apps);
        ASSERT_EQ(apps->size(), 1);
        EXPECT_EQ(Reference::fromPackageInfo(apps->front()).value(), expected);
    };
    check(newer);

    // An orphan extra module must not displace the next usable application.
    ASSERT_TRUE(repo->remove(newer, { "binary" }, RemoveMode::Immediate));
    check(*appRef);
    const auto query = FuzzyReference::parse(appRef->id).value().withFallbackArch(appRef->arch);
    EXPECT_EQ(repo->resolveLocal(query).value(), *appRef);
    fs::remove(repoRoot / "entries" / ".version");
    ASSERT_TRUE(repo->fixExportAllEntries());

    ImportPackageManager manager(std::move(repo), repoRoot / "running.lock");
    const auto current = manager.findCurrentAppRef(newer.id, newer.arch.toString());
    ASSERT_TRUE(current);
    EXPECT_EQ(*current, *appRef);
}

TEST_F(RealRepoTest, EqualVersionChannelsUseFirstReadyPrimaryForResolutionExportAndPrune)
{
    auto sources = moduleSources(*appRef, { "binary" });
    setAppCommand(sources.front());
    ASSERT_TRUE(repo->importLayerDirs(sources));
    const auto other = Reference::parse("beta:com.example.app/1.0.0/x86_64").value();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(other, { "binary", "locale" })));
    auto state = readCache();
    auto &layers = state["layers"];
    // The other channel's extra module comes first, but stable has the first primary.
    const auto extra = repo->getLayerItem(other, "locale").value();
    const auto first = repo->getLayerItem(*appRef).value();
    const auto second = repo->getLayerItem(other).value();
    layers =
      nlohmann::json::array({ extra, first, second, repo->getLayerItem(*runtimeRef).value() });
    std::ofstream(repoRoot / "states.json") << state.dump();
    ASSERT_TRUE(repo->reloadCache());

    const auto query = FuzzyReference::parse(appRef->id).value().withFallbackArch(appRef->arch);
    EXPECT_EQ(repo->resolveLocal(query).value(), *appRef);
    const auto apps = repo->listLocalApps();
    ASSERT_TRUE(apps);
    ASSERT_EQ(apps->size(), 1);
    EXPECT_EQ(Reference::fromPackageInfo(apps->front()).value(), *appRef);
    fs::remove(repoRoot / "entries" / ".version");
    ASSERT_TRUE(repo->fixExportAllEntries());
    EXPECT_TRUE(fs::is_symlink(repoRoot / "entries/bin" / appRef->id));

    auto *repository = repo.get();
    ImportPackageManager manager(std::move(repo), repoRoot / "running.lock");
    ASSERT_TRUE(manager.pruneUnused());
    EXPECT_FALSE(repository->getDefaultView(*appRef).empty());
    EXPECT_TRUE(repository->getDefaultView(other).empty());
}

TEST_F(RealRepoTest, ListLocalAppsPrefersBinaryOnlyWithinTheSelectedReference)
{
    const auto binary = repo->getLayerItem(*appRef).value();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "runtime" })));
    const auto legacy = repo->getLayerItem(*appRef).value();
    ASSERT_EQ(moduleName(legacy), "runtime");
    const auto other = Reference::parse("beta:com.example.app/1.0.0/x86_64").value();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(other, { "binary" })));
    const auto otherBinary = repo->getLayerItem(other).value();

    auto state = readCache();
    auto check = [&](const LayerItem &expected) {
        std::ofstream(repoRoot / "states.json") << state.dump();
        ASSERT_TRUE(repo->reloadCache());
        auto apps = repo->listLocalApps();
        ASSERT_TRUE(apps) << apps.error().message();
        ASSERT_EQ(apps->size(), 1);
        EXPECT_EQ(Reference::fromPackageInfo(apps->front()).value(), *appRef);
        EXPECT_EQ(apps->front().packageInfoV2Module, expected.info.packageInfoV2Module);
    };

    state["layers"] = nlohmann::json::array({ legacy, otherBinary });
    check(legacy);
    // A legacy database can contain both primary names for the same reference.
    state["layers"].push_back(binary);
    check(binary);
    const auto both = repo->queryLayers(LayerQuery::available().reference(*appRef).primary());
    ASSERT_EQ(both.size(), 2U);
    EXPECT_EQ(both.front().commit, legacy.commit);
    EXPECT_EQ(both.back().commit, binary.commit);
}

TEST_F(RealRepoTest, ListLocalAppsSkipsMalformedReferences)
{
    auto state = readCache();
    auto invalidRuntime = repo->getLayerItem(*runtimeRef).value();
    invalidRuntime.info.channel.clear();
    auto invalidApp = repo->getLayerItem(*appRef).value();
    invalidApp.commit = std::string(64, 'a');
    invalidApp.info.channel.clear();
    invalidApp.info.version = "2.0.0";
    state["layers"] =
      nlohmann::json::array({ invalidRuntime, invalidApp, repo->getLayerItem(*appRef).value() });
    std::ofstream(repoRoot / "states.json") << state.dump();
    ASSERT_TRUE(repo->reloadCache());

    const auto apps = repo->listLocalApps();
    ASSERT_TRUE(apps) << apps.error().message();
    ASSERT_EQ(apps->size(), 1);
    EXPECT_EQ(Reference::fromPackageInfo(apps->front()).value(), *appRef);
}

TEST_F(RealRepoTest, ListLocalAppsUsesCurrentMainModuleMetadata)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "locale" })));
    const auto oldInfo = repo->getLayerItem(*appRef)->info;
    const auto oldDirectory = repo->getLayerDir(*appRef, "binary")->path();

    const auto sources = moduleSources(*appRef, { "binary" });
    const auto source = sources.front().directory.path();
    auto newInfo = oldInfo;
    newInfo.base = "stable:org.example.base/2.0.0/x86_64";
    newInfo.command = std::vector<std::string>{ "new-command" };
    std::ofstream(source / "info.json") << nlohmann::json(newInfo).dump();
    ASSERT_TRUE(repo->importLayerDirs(sources));

    auto apps = repo->listLocalApps();
    ASSERT_TRUE(apps);
    ASSERT_EQ(apps->size(), 1);
    EXPECT_EQ(apps->front().base, newInfo.base);
    EXPECT_EQ(apps->front().command, newInfo.command);
    EXPECT_EQ(apps->front().packageInfoV2Module, "binary");

    const auto newDirectory = repo->getLayerDir(*appRef, "binary")->path();
    ASSERT_NE(newDirectory, oldDirectory);
    fs::rename(newDirectory, repoRoot / "saved-new-layer");
    EXPECT_FALSE(repo->getLayerDir(*appRef, "binary"));

    apps = repo->listLocalApps();
    ASSERT_TRUE(apps);
    ASSERT_EQ(apps->size(), 1);
    EXPECT_EQ(apps->front().base, newInfo.base);
    EXPECT_EQ(apps->front().command, newInfo.command);
    auto request = runtime::ResolvedLayer::create(*appRef, *repo);
    EXPECT_FALSE(request);
}

TEST_F(RealRepoTest, ConfigHelpersAndSetConfig)
{
    EXPECT_EQ(repo->getConfig().defaultRepo, "stable");
    EXPECT_EQ(repo->getOrderedConfig().repos.size(), 1);

    auto byAlias = repo->getRepoByAlias("stable");
    ASSERT_TRUE(byAlias.has_value()) << byAlias.error().message();
    EXPECT_EQ(byAlias->url, "https://example.com/repo");
    EXPECT_FALSE(repo->getRepoByAlias("missing").has_value());

    RepoConfigV2 newCfg{
        .defaultRepo = "a",
        .repos = { Repo{ .name = "a", .priority = 2, .url = "http://a" },
                   Repo{ .name = "b", .priority = 1, .url = "http://b" } },
        .version = 2,
    };
    auto set = repo->setConfig(newCfg);
    ASSERT_TRUE(set.has_value()) << set.error().message();
    EXPECT_EQ(repo->getConfig().repos.size(), 2);
}

TEST_F(RealRepoTest, CreateWritesRuntimeHttp2Option)
{
    auto http2 = readRemoteHttp2(repoRoot, "stable");
    ASSERT_TRUE(http2.has_value()) << "failed to read http2 option";
    EXPECT_EQ(*http2, curlRuntimeSupportsHttp2());
}

TEST_F(RealRepoTest, SetConfigRefreshesRuntimeHttp2Option)
{
    auto updated = repo->getConfig();
    updated.repos.front().url = "https://example.com/updated";
    ASSERT_TRUE(repo->setConfig(updated).has_value());

    auto http2 = readRemoteHttp2(repoRoot, "stable");
    ASSERT_TRUE(http2.has_value()) << "failed to read http2 option";
    EXPECT_EQ(*http2, curlRuntimeSupportsHttp2());
}

TEST_F(RealRepoTest, LoadFromPathPreservesStaleHttp2Option)
{
    repo.reset();
    const bool stale = !curlRuntimeSupportsHttp2();
    ASSERT_TRUE(setRemoteHttp2(repoRoot, "stable", stale));

    auto reopened = OSTreeRepo::loadFromPath(repoRoot);
    ASSERT_TRUE(reopened.has_value()) << reopened.error().message();
    EXPECT_EQ(readRemoteHttp2(repoRoot, "stable"), stale);
}

TEST_F(RealRepoTest, LoadOrCreateReconcilesStaleHttp2Option)
{
    repo.reset();
    const bool expected = curlRuntimeSupportsHttp2();
    ASSERT_TRUE(setRemoteHttp2(repoRoot, "stable", !expected));

    auto reopened = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(reopened.has_value()) << reopened.error().message();
    repo = std::move(*reopened);

    auto http2 = readRemoteHttp2(repoRoot, "stable");
    ASSERT_TRUE(http2.has_value()) << "failed to read http2 option";
    EXPECT_EQ(*http2, expected);

    // The other persisted options must survive the reconciliation.
    const auto configPath = repoRoot / "repo" / "config";
    g_autoptr(GKeyFile) keyFile = g_key_file_new();
    g_autoptr(GError) loadErr = nullptr;
    ASSERT_TRUE(g_key_file_load_from_file(keyFile, configPath.c_str(), G_KEY_FILE_NONE, &loadErr))
      << "failed to load ostree config";
    const auto group = std::string("remote \"stable\"");
    g_autoptr(GError) gpgErr = nullptr;
    // gpg-verify is written as false on create and must survive reconciliation.
    EXPECT_FALSE(g_key_file_get_boolean(keyFile, group.c_str(), "gpg-verify", &gpgErr));
    g_autoptr(GError) spaceErr = nullptr;
    const auto minFreeSpace =
      g_key_file_get_string(keyFile, "core", "min-free-space-size", &spaceErr);
    EXPECT_STREQ(minFreeSpace, "600MB");
}

TEST_F(RealRepoTest, SetConfigPreservesDeletedLayersAcrossReload)
{
    ASSERT_TRUE(repo->remove(*appRef, { "binary" }, RemoveMode::Deferred).has_value());
    auto before = repo->queryLayers(LayerQuery::all());
    auto expected = nlohmann::json(before);

    auto config = repo->getConfig();
    config.repos.front().url = "https://example.com/updated";
    ASSERT_TRUE(repo->setConfig(config).has_value());

    auto checkLayers = [&]() {
        auto items = repo->queryLayers(LayerQuery::all());
        EXPECT_EQ(nlohmann::json(items), expected);
        auto deleted = repo->queryLayers(LayerQuery::all().deleted(true).id(appRef->id));
        EXPECT_EQ(deleted.size(), 1);
        auto visible = repo->queryLayers(LayerQuery::all().deleted(false));
        ASSERT_EQ(visible.size(), 1);
        EXPECT_EQ(visible.front().info.id, runtimeRef->id);
        EXPECT_EQ(nlohmann::json(repo->getConfig()), nlohmann::json(config));
    };
    checkLayers();

    repo.reset();
    auto reopened = OSTreeRepo::loadFromPath(repoRoot);
    ASSERT_TRUE(reopened.has_value());
    repo = std::move(*reopened);
    checkLayers();
}

TEST_F(RealRepoTest, ReimportRepairsMissingModuleRef)
{
    const auto original = repo->getLayerItem(*appRef).value();
    ASSERT_EQ(resolveOstreeRef(original), original.commit);
    setOstreeRef(original);
    ASSERT_TRUE(resolveOstreeRef(original).empty());

    LayerView prepared;
    ASSERT_TRUE(
      repo->importLayerDir(LayerDir(repoRoot / "layersrc-com.example.app"), {}, &prepared));
    ASSERT_EQ(prepared.size(), 1);
    EXPECT_TRUE(isAvailable(prepared.front()));
    EXPECT_EQ(resolveOstreeRef(prepared.front()), prepared.front().commit);
}

TEST_F(RealRepoTest, ImportReportsRefWriteFailureAndCanRetryReadyModules)
{
    const auto ref = Reference::parse("stable:org.example.refwrite/1.0.0/x86_64").value();
    const auto sources = moduleSources(ref, { "binary", "develop" });
    const auto blocker = repoRoot / "repo/refs/remotes/local/stable" / ref.id;
    fs::create_directories(blocker.parent_path());
    std::ofstream(blocker) << "block module ref publication";

    EXPECT_FALSE(repo->importLayerDirs(sources));
    const auto prepared = repo->queryLayers(LayerQuery::all().reference(ref));
    ASSERT_EQ(prepared.size(), 2);
    for (const auto &item : prepared) {
        EXPECT_TRUE(isAvailable(item));
    }

    ASSERT_TRUE(fs::remove(blocker));
    LayerView retried;
    auto result = repo->importLayerDirs(sources, &retried);
    ASSERT_TRUE(result) << result.error().message();
    ASSERT_EQ(retried.size(), 2);
    for (const auto &item : retried) {
        EXPECT_TRUE(isAvailable(item));
        EXPECT_EQ(resolveOstreeRef(item), item.commit);
    }
}

TEST_F(RealRepoTest, ExistingRepositoryWithoutCacheIsRebuiltWithDefaultLayerState)
{
    const auto app = repo->getLayerItem(*appRef).value();
    const auto runtime = repo->getLayerItem(*runtimeRef).value();
    EXPECT_EQ(resolveOstreeRef(app), app.commit);
    EXPECT_EQ(resolveOstreeRef(runtime), runtime.commit);
    repo.reset();
    ASSERT_TRUE(fs::remove(repoRoot / "states.json"));

    auto recovered = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(recovered.has_value()) << recovered.error().message();
    auto layers = (*recovered)->queryLayers(LayerQuery::all());
    ASSERT_EQ(layers.size(), 2);
    EXPECT_EQ((*recovered)->getLayerItem(*appRef)->commit, app.commit);
    EXPECT_EQ((*recovered)->getLayerItem(*runtimeRef)->commit, runtime.commit);
    for (const auto &layer : layers) {
        EXPECT_EQ(layer.state, LayerState::Ready);
        EXPECT_FALSE(layer.deleted.value_or(false));
    }
}

TEST_F(RealRepoTest, CacheRecoveryDeduplicatesCommitsAndSelectsFirstModuleRefspec)
{
    const auto original = repo->getLayerItem(*appRef).value();
    const auto branch = appRef->channel + "/" + appRef->id + "/" + appRef->version.toString() + "/"
      + appRef->arch.toString() + "/binary";
    // Create the lexically last source first, and keep the original local ref as well.
    const std::vector<std::string> aliases{ "z-source:" + branch, "a-source:" + branch };
    for (const auto &refspec : aliases) {
        setOstreeRef(refspec, original.commit.c_str());
    }
    const auto pin = "a-pin:linglong/layers/" + original.commit;
    setOstreeRef(pin, original.commit.c_str());

    for (int recovery = 0; recovery < 2; ++recovery) {
        SCOPED_TRACE(recovery);
        repo.reset();
        ASSERT_TRUE(fs::remove(repoRoot / "states.json"));
        auto recovered = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
        ASSERT_TRUE(recovered) << recovered.error().message();
        repo = std::move(*recovered);

        const auto items = repo->queryLayers(LayerQuery::all().reference(*appRef));
        ASSERT_EQ(items.size(), 1);
        EXPECT_EQ(items.front().commit, original.commit);
        EXPECT_EQ(items.front().repo, "a-source");
        EXPECT_TRUE(isAvailable(items.front()));
        const auto directory = repo->getLayerDir(items.front());
        ASSERT_TRUE(directory);
        EXPECT_TRUE(fs::exists(directory->path() / "files/usr/bin/hello"));
        const auto all = repo->queryLayers(LayerQuery::all());
        EXPECT_EQ(all.size(), 2);

        for (const auto &refspec : aliases) {
            EXPECT_EQ(resolveOstreeRef(refspec), original.commit);
        }
        EXPECT_EQ(resolveOstreeRef(original), original.commit);
        EXPECT_EQ(resolveOstreeRef(pin), original.commit);
    }
}

TEST_F(RealRepoTest, CacheRecoveryKeepsDifferentCommitsOfDifferentPackageVersions)
{
    const auto original = repo->getLayerItem(*appRef).value();
    const auto newer = Reference::parse("stable:com.example.app/2.0.0/x86_64").value();
    LayerView prepared;
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(newer, { "binary" }), &prepared));
    ASSERT_EQ(prepared.size(), 1);
    ASSERT_NE(prepared.front().commit, original.commit);
    const std::vector<LayerItem> expected{ original, prepared.front() };

    repo.reset();
    ASSERT_TRUE(fs::remove(repoRoot / "states.json"));
    auto recovered = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(recovered) << recovered.error().message();
    repo = std::move(*recovered);

    for (const auto &item : expected) {
        const auto ref = Reference::fromPackageInfo(item.info);
        ASSERT_TRUE(ref);
        const auto restored = repo->queryLayers(LayerQuery::all().reference(*ref));
        ASSERT_EQ(restored.size(), 1);
        EXPECT_EQ(restored.front().commit, item.commit);
        EXPECT_EQ(restored.front().repo, item.repo);
        EXPECT_TRUE(isAvailable(restored.front()));
    }
    const auto all = repo->queryLayers(LayerQuery::all());
    EXPECT_EQ(all.size(), 3);

    const auto query = FuzzyReference::parse(appRef->id).value().withFallbackArch(appRef->arch);
    auto latest = repo->resolveLocal(query);
    ASSERT_TRUE(latest) << latest.error().message();
    EXPECT_EQ(*latest, newer);

    auto unique = builder::detail::resolveExportReference(*repo, query);
    ASSERT_FALSE(unique);
    EXPECT_EQ(unique.error().code(), static_cast<int>(utils::error::ErrorCode::AmbiguousReference));
}

TEST_F(RealRepoTest, CacheRecoveryRestoresModulesWithoutMergedDirectory)
{
    LayerView prepared;
    ASSERT_TRUE(
      repo->importLayerDirs(moduleSources(*appRef, { "binary", "develop", "locale" }), &prepared));
    for (const auto &item : prepared) {
        EXPECT_EQ(resolveOstreeRef(item), item.commit);
    }
    repo.reset();
    ASSERT_TRUE(fs::remove(repoRoot / "states.json"));
    auto recovered = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(recovered) << recovered.error().message();

    EXPECT_THAT((*recovered)->getModuleList(*appRef),
                testing::ElementsAre("binary", "develop", "locale"));
    for (const auto &item : prepared) {
        auto restored = (*recovered)->getLayerItem(*appRef, item.info.packageInfoV2Module);
        ASSERT_TRUE(restored);
        EXPECT_EQ(restored->commit, item.commit);
        EXPECT_TRUE(isAvailable(*restored));
        EXPECT_EQ(restored->repo, "local");
    }
    expectRunnableModules(**recovered, *appRef, 3);
    EXPECT_FALSE(fs::exists(repoRoot / "merged"));
}

TEST_F(RealRepoTest, CacheRecoveryStopsWhenContentPreparationFails)
{
    fs::rename(repoRoot / "entries", repoRoot / "entries-saved");
    std::ofstream(repoRoot / "entries") << "block recovered content preparation";
    repo.reset();
    ASSERT_TRUE(fs::remove(repoRoot / "states.json"));

    EXPECT_FALSE(OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig()));

    EXPECT_FALSE(fs::exists(repoRoot / "states.json"));
    EXPECT_FALSE(OSTreeRepo::loadFromPath(repoRoot));

    ASSERT_TRUE(fs::remove(repoRoot / "entries"));
    fs::rename(repoRoot / "entries-saved", repoRoot / "entries");
    auto retried = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(retried) << retried.error().message();
    for (const auto &ref : { *appRef, *runtimeRef }) {
        EXPECT_TRUE(isAvailable(*(*retried)->getLayerItem(ref)));
    }
}

TEST_F(RealRepoTest, EmptyLegacyRepositoryCanRecoverWithoutLayerDirectories)
{
    const auto root = tempDir->path() / "empty-legacy-repo";
    ASSERT_TRUE(fs::create_directory(root));
    auto created = OSTreeRepo::loadOrCreate(root, makeRepoConfig());
    ASSERT_TRUE(created) << created.error().message();
    created->reset();
    ASSERT_TRUE(fs::remove(root / "states.json"));
    std::ofstream(root / ".version") << "1.0.0";

    auto recovered = OSTreeRepo::loadOrCreate(root, makeRepoConfig());
    ASSERT_TRUE(recovered) << recovered.error().message();
    EXPECT_TRUE((*recovered)->queryLayers(LayerQuery::available()).empty());
    EXPECT_TRUE(fs::exists(root / "states.json"));
}

TEST_F(RealRepoTest, InitializationCoversAllDatabaseAndStorageStates)
{
    enum class Database { NoExist, Legacy, Valid, Invalid };
    enum class Storage { NoExist, Valid, Invalid };
    const auto snapshot = readCache();
    for (auto database :
         { Database::NoExist, Database::Legacy, Database::Valid, Database::Invalid }) {
        for (auto storage : { Storage::NoExist, Storage::Valid, Storage::Invalid }) {
            SCOPED_TRACE(static_cast<int>(database));
            SCOPED_TRACE(static_cast<int>(storage));
            TempDir rootDir;
            const auto root = rootDir.path();
            const auto path = root / "states.json";
            if (storage == Storage::Valid) {
                fs::copy(repoRoot / "repo",
                         root / "repo",
                         fs::copy_options::recursive | fs::copy_options::copy_symlinks);
                fs::copy_file(repoRoot / "config.yaml", root / "config.yaml");
            } else if (storage == Storage::Invalid) {
                std::ofstream(root / "repo") << "invalid storage";
            }
            auto document = snapshot;
            if (database == Database::Legacy) {
                document["version"] = "2";
                for (auto &layer : document["layers"]) {
                    layer.erase("state");
                }
            } else if (database == Database::Invalid) {
                document["version"] = "999";
            }
            if (database != Database::NoExist) {
                std::ofstream(path) << document.dump();
            }

            auto opened = OSTreeRepo::loadOrCreate(root, makeRepoConfig());
            const bool create = database == Database::NoExist && storage == Storage::NoExist;
            const bool existing = storage == Storage::Valid && database != Database::Invalid;
            if (!create && !existing) {
                EXPECT_FALSE(opened);
                EXPECT_FALSE(fs::exists(root / ".version"));
                EXPECT_EQ(fs::exists(root / "config.yaml"), storage == Storage::Valid);
                EXPECT_EQ(fs::exists(root / "repo"), storage != Storage::NoExist);
                if (database == Database::NoExist) {
                    EXPECT_FALSE(fs::exists(path));
                } else {
                    EXPECT_EQ(utils::readFile(path).value(), document.dump());
                }
                continue;
            }

            ASSERT_TRUE(opened) << opened.error().message();
            auto current = nlohmann::json::parse(utils::readFile(path).value());
            EXPECT_EQ(current.at("version"), "3");
            EXPECT_EQ(current.at("layers").size(), create ? 0U : snapshot.at("layers").size());
            if (database == Database::Valid) {
                EXPECT_EQ(current, snapshot);
            }
            EXPECT_TRUE(OSTreeRepo::loadFromPath(root));
        }
    }
}

TEST_F(RealRepoTest, FirstCreationRecoversAfterOstreeCreatedBeforeState)
{
    const auto root = tempDir->path() / "interrupted-init";
    ASSERT_TRUE(fs::create_directories(root));
    auto created = OSTreeRepo::loadOrCreate(root, makeRepoConfig());
    ASSERT_TRUE(created) << created.error().message();
    created->reset();

    // Simulate an interruption after config and OSTree creation but before states and .version.
    ASSERT_TRUE(fs::remove(root / "states.json"));
    ASSERT_TRUE(fs::remove(root / ".version"));
    ASSERT_TRUE(fs::exists(root / "config.yaml"));
    ASSERT_TRUE(fs::exists(root / "repo"));

    auto recovered = OSTreeRepo::loadOrCreate(root, makeRepoConfig());
    ASSERT_TRUE(recovered) << recovered.error().message();
    EXPECT_TRUE(fs::exists(root / "states.json"));
    EXPECT_TRUE(fs::exists(root / ".version"));
    EXPECT_TRUE((*recovered)->queryLayers(LayerQuery::available()).empty());
}

TEST_F(RealRepoTest, FirstStateCommitFailureRetriesWithPersistedConfig)
{
    const auto root = tempDir->path() / "first-commit-failure";
    ASSERT_TRUE(fs::create_directories(root / "temp-states.json"));
    EXPECT_FALSE(OSTreeRepo::loadOrCreate(root, makeRepoConfig()));
    EXPECT_TRUE(fs::exists(root / "config.yaml"));
    EXPECT_TRUE(fs::exists(root / "repo" / "config"));
    EXPECT_FALSE(fs::exists(root / "states.json"));
    EXPECT_FALSE(fs::exists(root / ".version"));

    ASSERT_TRUE(fs::remove(root / "temp-states.json"));
    auto other = makeRepoConfig();
    other.defaultRepo = other.repos.front().name = "other";
    auto recovered = OSTreeRepo::loadOrCreate(root, other);
    ASSERT_TRUE(recovered) << recovered.error().message();
    EXPECT_EQ((*recovered)->getConfig().defaultRepo, "stable");
    EXPECT_TRUE(OSTreeRepo::loadFromPath(root));
}

TEST_F(RealRepoTest, EmptyRepositoryWithoutConfigUsesInitialConfig)
{
    const auto root = tempDir->path() / "empty-repo-without-config";
    ASSERT_TRUE(fs::create_directories(root));
    auto created = OSTreeRepo::loadOrCreate(root, makeRepoConfig());
    ASSERT_TRUE(created) << created.error().message();
    created->reset();

    ASSERT_TRUE(fs::remove(root / "config.yaml"));
    ASSERT_TRUE(fs::remove(root / "states.json"));
    ASSERT_TRUE(fs::remove(root / ".version"));

    auto config = makeRepoConfig();
    config.defaultRepo = config.repos.front().name = "replacement";
    auto recovered = OSTreeRepo::loadOrCreate(root, config);
    ASSERT_TRUE(recovered) << recovered.error().message();
    EXPECT_TRUE(readRemoteHttp2(root, "replacement").has_value());
    EXPECT_FALSE(readRemoteHttp2(root, "stable").has_value());
    EXPECT_TRUE(fs::exists(root / "config.yaml"));
    EXPECT_TRUE(fs::exists(root / "states.json"));
    EXPECT_TRUE(fs::exists(root / ".version"));
}

TEST_F(RealRepoTest, RecoverWithoutConfigPreservesOstreeRefsAndLayers)
{
    const auto app = repo->getLayerItem(*appRef).value();
    const auto runtime = repo->getLayerItem(*runtimeRef).value();
    repo.reset();
    ASSERT_TRUE(fs::remove(repoRoot / "config.yaml"));
    ASSERT_TRUE(fs::remove(repoRoot / "states.json"));

    auto config = makeRepoConfig();
    config.defaultRepo = config.repos.front().name = "replacement";
    auto recovered = OSTreeRepo::loadOrCreate(repoRoot, config);
    ASSERT_TRUE(recovered) << recovered.error().message();
    EXPECT_EQ(resolveOstreeRef(app), app.commit);
    EXPECT_EQ(resolveOstreeRef(runtime), runtime.commit);
    auto reader = OSTreeRepo::loadFromPath(repoRoot);
    ASSERT_TRUE(reader) << reader.error().message();
    EXPECT_EQ((*reader)->getConfig(), config);
    EXPECT_EQ((*reader)->getLayerItem(*appRef).value().commit, app.commit);
    EXPECT_EQ((*reader)->getLayerItem(*runtimeRef).value().commit, runtime.commit);
}

TEST_F(RealRepoTest, RecoverWithoutConfigDoesNotInstallUnreferencedObjects)
{
    const auto app = repo->getLayerItem(*appRef).value();
    const auto runtime = repo->getLayerItem(*runtimeRef).value();
    repo.reset();
    setOstreeRef(app);
    setOstreeRef(runtime);
    ASSERT_TRUE(fs::remove(repoRoot / "config.yaml"));
    ASSERT_TRUE(fs::remove(repoRoot / "states.json"));
    ASSERT_TRUE(fs::remove(repoRoot / ".version"));

    auto recovered = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(recovered) << recovered.error().message();
    EXPECT_TRUE((*recovered)->queryLayers(LayerQuery::all()).empty());
    EXPECT_TRUE(hasOstreeCommit(app.commit));
    EXPECT_TRUE(hasOstreeCommit(runtime.commit));
}

TEST_F(RealRepoTest, PartialOstreeDirectoryIsPreservedWithoutConfig)
{
    const auto root = tempDir->path() / "partial-repo";
    ASSERT_TRUE(fs::create_directories(root / "repo"));
    std::ofstream(root / "repo" / "garbage") << "incomplete";

    auto rejected = OSTreeRepo::loadOrCreate(root, makeRepoConfig());
    EXPECT_FALSE(rejected);
    EXPECT_TRUE(fs::exists(root / "repo" / "garbage"));
    EXPECT_FALSE(fs::exists(root / "config.yaml"));
}

TEST_F(RealRepoTest, StaleTemporaryOstreeRepositoryIsReplaced)
{
    const auto root = tempDir->path() / "stale-temp-repo";
    ASSERT_TRUE(fs::create_directories(root / ".repo.tmp"));
    std::ofstream(root / ".repo.tmp" / "garbage") << "incomplete";

    auto created = OSTreeRepo::loadOrCreate(root, makeRepoConfig());
    ASSERT_TRUE(created) << created.error().message();
    EXPECT_FALSE(fs::exists(root / ".repo.tmp"));
    EXPECT_TRUE(fs::exists(root / "repo"));
    EXPECT_TRUE(fs::exists(root / "config.yaml"));
    EXPECT_TRUE(fs::exists(root / "states.json"));
    EXPECT_TRUE(fs::exists(root / ".version"));
}

TEST_F(RealRepoTest, CacheRecoveryRetriesAfterFinalCommitFailure)
{
    repo.reset();
    ASSERT_TRUE(fs::remove(repoRoot / "states.json"));
    ASSERT_TRUE(fs::create_directory(repoRoot / "temp-states.json"));
    std::ofstream(repoRoot / "entries/old-marker") << "old export";
    std::ofstream(repoRoot / ".version") << "1.9.0";

    auto recovered = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_FALSE(recovered);
    EXPECT_FALSE(fs::exists(repoRoot / "states.json"));
    EXPECT_FALSE(fs::exists(repoRoot / "entries/old-marker"));
    std::ifstream marker(repoRoot / ".version");
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(marker), {}), "1.9.0");

    ASSERT_TRUE(fs::remove(repoRoot / "temp-states.json"));
    auto retried = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(retried) << retried.error().message();
    EXPECT_EQ(readCache().at("version"), "3");
    EXPECT_FALSE((*retried)->getDefaultView(*runtimeRef).empty());
}

TEST_F(RealRepoTest, CorruptCacheIsPreservedWithoutRebuilding)
{
    repo.reset();
    std::ofstream(repoRoot / "states.json") << "broken cache";
    EXPECT_FALSE(OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig()));
    std::ifstream input(repoRoot / "states.json");
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(input), {}), "broken cache");
}

TEST_F(RealRepoTest, ImportRejectsOverlayIdentityChangesBeforeRecordingOrRetiringLayers)
{
    ASSERT_TRUE(repo->publishReference(*appRef));
    const auto original = repo->getLayerItem(*appRef).value();
    const auto source = LayerDir(repoRoot / "layersrc-com.example.app");
    const auto overlay = repoRoot / "metadata-overlay";
    ASSERT_TRUE(fs::create_directory(overlay));
    const auto before = readCache();
    const nlohmann::json originalInfo = original.info;
    const nlohmann::json changes = { { "id", "org.example.other" },
                                     { "version", "2.0.0" },
                                     { "channel", "testing" },
                                     { "arch", { "aarch64" } },
                                     { "module", "develop" } };

    for (auto it = changes.begin(); it != changes.end(); ++it) {
        SCOPED_TRACE(it.key());
        auto info = originalInfo;
        info[it.key()] = it.value();
        std::ofstream(overlay / "info.json") << info.dump();

        auto imported = repo->importLayerDir(source, { overlay });
        ASSERT_FALSE(imported);
        EXPECT_THAT(imported.error().message(),
                    testing::HasSubstr("imported metadata does not match the source module"));
        EXPECT_EQ(readCache(), before);
        EXPECT_EQ(repo->getLayerItem(*appRef)->commit, original.commit);
    }

    std::ofstream(overlay / "info.json") << "invalid metadata";
    EXPECT_FALSE(repo->importLayerDir(source, { overlay }));
    EXPECT_EQ(readCache(), before);
}

TEST_F(RealRepoTest, ImportRecordsFinalMetadataAndContentFromOverlays)
{
    const auto source = LayerDir(repoRoot / "layersrc-com.example.app");
    const auto overlay = repoRoot / "metadata-overlay";
    ASSERT_TRUE(fs::create_directories(overlay / "files"));
    auto info = source.info().value();
    info.command = std::vector<std::string>{ "overlay-command" };
    std::ofstream(overlay / "info.json") << nlohmann::json(info).dump();
    std::ofstream(overlay / "files/overlay-only") << "overlay content";

    ASSERT_TRUE(repo->importLayerDir(source, { overlay }));
    auto imported = repo->getLayerItem(*appRef);
    ASSERT_TRUE(imported);
    EXPECT_TRUE(isAvailable(*imported));
    EXPECT_EQ(nlohmann::json(imported->info), nlohmann::json(info));
    auto directory = repo->getLayerDir(*imported);
    ASSERT_TRUE(directory);
    EXPECT_EQ(nlohmann::json(directory->info().value()), nlohmann::json(imported->info));
    EXPECT_TRUE(fs::exists(directory->path() / "files/overlay-only"));
}

TEST_F(RealRepoTest, ImportReplacesPendingLayersWithCurrentInput)
{
    for (const bool deployed : { false, true }) {
        const std::string module = !deployed ? "retry-checkout" : "retry-export";
        SCOPED_TRACE(module);
        auto sources = moduleSources(*appRef, { module });
        ASSERT_TRUE(repo->importLayerDirs(sources));
        auto original = repo->getLayerItem(*appRef, module).value();
        RepoCache cache(repoRoot / "states.json");
        ASSERT_TRUE(cache.load());
        original.state = LayerState::CheckingOut;
        ASSERT_TRUE(cache.updateLayerItems({ original }));
        ASSERT_TRUE(cache.commit());

        repo.reset();
        auto opened = OSTreeRepo::loadFromPath(repoRoot);
        ASSERT_TRUE(opened);
        repo = std::move(*opened);
        if (!deployed) {
            ASSERT_TRUE(fs::remove_all(repoRoot / "layers" / original.commit));
        }
        const auto source = sources.front().directory.path();
        ASSERT_TRUE(fs::remove(source / "files" / module));
        std::ofstream(source / "files/current-input") << "new content";

        if (!deployed) {
            auto imported = repo->importLayerDir(sources.front().directory);
            ASSERT_TRUE(imported) << imported.error().message();
        } else {
            auto imported = repo->importLayerDirs(sources);
            ASSERT_TRUE(imported) << imported.error().message();
        }
        auto current = repo->getLayerItem(*appRef, module);
        ASSERT_TRUE(current);
        EXPECT_TRUE(isAvailable(*current));
        EXPECT_NE(current->commit, original.commit);
        EXPECT_EQ(fs::exists(repoRoot / "layers" / original.commit), deployed);
        EXPECT_TRUE(fs::exists(repoRoot / "layers" / current->commit / "files/current-input"));
        EXPECT_FALSE(fs::exists(repoRoot / "layers" / current->commit / "files" / module));
    }
}

TEST_F(RealRepoTest, ExtraModulesWithoutPrimaryAreRejectedBeforeStaging)
{
    const auto ref = Reference::parse("stable:org.example.needsprimary/1.0.0/x86_64").value();
    const auto before = readCache();
    for (const auto &modules : { std::vector<std::string>{ "develop" },
                                 std::vector<std::string>{ "develop", "locale" } }) {
        SCOPED_TRACE(nlohmann::json(modules).dump());
        const auto sources = moduleSources(ref, modules);
        auto result = repo->importLayerDirs(sources);
        ASSERT_FALSE(result);
        EXPECT_THAT(result.error().message(), testing::HasSubstr("main module"));
        auto imported = builder::Builder::importFromFile(*repo, sources.front().directory.path());
        ASSERT_FALSE(imported);
        EXPECT_THAT(imported.error().message(), testing::HasSubstr("main module"));
        service::Task task;
        auto prepared = repo->prepareModules(task, ref, modules, {});
        ASSERT_FALSE(prepared);
        EXPECT_THAT(prepared.error().message(), testing::HasSubstr("main module"));
        EXPECT_EQ(readCache(), before);
        EXPECT_TRUE(repo->queryLayers(LayerQuery::all().reference(ref)).empty());
    }

    ASSERT_TRUE(repo->importLayerDirs(moduleSources(ref, { "binary" })));
    EXPECT_THAT(repo->getModuleList(ref), testing::ElementsAre("binary"));
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(ref, { "develop", "locale" })));
    EXPECT_THAT(repo->getModuleList(ref), testing::ElementsAre("binary", "develop", "locale"));
    for (const auto &module : { "binary", "develop", "locale" }) {
        auto item = repo->getLayerItem(ref, module);
        ASSERT_TRUE(item);
        EXPECT_TRUE(isAvailable(*item));
        EXPECT_EQ(resolveOstreeRef(*item), item->commit);
    }
}

TEST_F(RealRepoTest, PendingOrDeletedMainCannotAcceptExtraModules)
{
    const auto ref = Reference::parse("stable:org.example.pending/1.0.0/x86_64").value();
    stageModules(moduleSources(ref, { "runtime" }, "runtime"));
    ASSERT_EQ(repo->getLayerItem(ref)->state, LayerState::CheckingOut);
    ASSERT_TRUE(repo->remove(*appRef, { "binary" }, RemoveMode::Deferred));
    ASSERT_FALSE(repo->getLayerItem(*appRef));

    const auto before = readCache();
    for (const auto &target : { ref, *appRef }) {
        auto extra = moduleSources(target, { "develop" }, target == ref ? "runtime" : "app");
        auto result = repo->importLayerDirs(extra);
        ASSERT_FALSE(result);
        EXPECT_EQ(result.error().code(),
                  static_cast<int>(utils::error::ErrorCode::AppInstallModuleRequireAppFirst));
        EXPECT_FALSE(repo->getLayerItem(target, "develop"));
    }
    EXPECT_EQ(readCache(), before);
}

TEST_F(RealRepoTest, ImportReplacesExistingReferenceModule)
{
    const auto original = repo->getLayerItem(*appRef).value();
    auto source = repoRoot / "layersrc-com.example.app";
    std::ofstream(source / "files/replacement") << "updated";

    auto imported = repo->importLayerDir(LayerDir(source));
    ASSERT_TRUE(imported) << imported.error().message();

    auto items = repo->queryLayers(LayerQuery::all().reference(*appRef));
    ASSERT_EQ(items.size(), 2);
    auto current = repo->getLayerItem(*appRef);
    ASSERT_TRUE(current);
    EXPECT_NE(current->commit, original.commit);
    EXPECT_TRUE(isAvailable(*current));
    EXPECT_TRUE(fs::exists(repoRoot / "layers" / original.commit));
    auto layer = repo->getLayerDir(*appRef);
    ASSERT_TRUE(layer) << layer.error().message();
    EXPECT_TRUE(fs::exists(layer->path() / "files/replacement"));
}

TEST_F(RealRepoTest, ImportReinstallsUnchangedDirectory)
{
    auto original = repo->getLayerItem(*appRef);
    ASSERT_TRUE(original);
    ASSERT_TRUE(fs::remove_all(repoRoot / "layers" / original->commit));

    ASSERT_TRUE(repo->importLayerDir(LayerDir(repoRoot / "layersrc-com.example.app")));
    auto imported = repo->getLayerItem(*appRef);
    ASSERT_TRUE(imported) << imported.error().message();
    EXPECT_EQ(imported->state, LayerState::Ready);
    EXPECT_TRUE(fs::exists(repoRoot / "layers" / imported->commit / "files/usr/bin/hello"));
}

TEST_F(RealRepoTest, RemovalFailureRetainsIntentAndResumesAfterReload)
{
    auto item = repo->getLayerItem(*appRef);
    ASSERT_TRUE(item);
    // ENOTDIR while unexporting sign data, without relying on permissions or uid.
    fs::rename(repoRoot / "entries", repoRoot / "entries-saved");
    std::ofstream(repoRoot / "entries") << "block sign data cleanup";
    EXPECT_FALSE(repo->remove(*appRef, { "binary" }, RemoveMode::Immediate));
    EXPECT_FALSE(repo->getLayerItem(*appRef));
    auto removing = repo->queryLayers(LayerQuery::all().id(appRef->id));
    ASSERT_EQ(removing.size(), 1);
    EXPECT_EQ(removing.front().state, LayerState::Removing);
    EXPECT_TRUE(removing.front().deleted.value_or(false));
    repo.reset();
    auto opened = OSTreeRepo::loadFromPath(repoRoot);
    ASSERT_TRUE(opened);
    repo = std::move(*opened);
    ASSERT_TRUE(fs::remove(repoRoot / "entries"));
    fs::rename(repoRoot / "entries-saved", repoRoot / "entries");
    ASSERT_TRUE(repo->remove(*item));
    EXPECT_FALSE(repo->getLayerItem(*appRef));
    const auto afterRemoval = readCache();
    auto repeated = repo->remove(*item);
    ASSERT_FALSE(repeated);
    EXPECT_THAT(repeated.error().message(), testing::HasSubstr("layer no longer exists"));
    EXPECT_EQ(readCache(), afterRemoval);
}

TEST_F(RealRepoTest, ImportRetainsInterruptedRemovalWhileStagingDifferentContent)
{
    fs::rename(repoRoot / "entries", repoRoot / "entries-saved");
    std::ofstream(repoRoot / "entries") << "block sign data cleanup";
    EXPECT_FALSE(repo->remove(*appRef, { "binary" }, RemoveMode::Immediate));
    EXPECT_FALSE(repo->getLayerItem(*appRef));

    ASSERT_TRUE(fs::remove(repoRoot / "entries"));
    fs::rename(repoRoot / "entries-saved", repoRoot / "entries");
    std::ofstream(repoRoot / "layersrc-com.example.app/files/new-content") << "new input";
    ASSERT_TRUE(repo->importLayerDir(LayerDir(repoRoot / "layersrc-com.example.app")));

    auto items = repo->queryLayers(LayerQuery::all().reference(*appRef));
    ASSERT_EQ(items.size(), 2);
    EXPECT_TRUE(isAvailable(*repo->getLayerItem(*appRef)));
    EXPECT_TRUE(repo->getLayerDir(*appRef));
}

TEST_F(RealRepoTest, SequentialWritersRefreshCacheBeforeUpdatingConfig)
{
    auto second = OSTreeRepo::loadFromPath(repoRoot);
    ASSERT_TRUE(second);
    ASSERT_TRUE(repo->remove(*appRef, { "binary" }, RemoveMode::Deferred));
    auto config = (*second)->getConfig();
    config.repos.front().url = "https://example.com/updated";
    ASSERT_TRUE((*second)->setConfig(config));
    auto reopened = OSTreeRepo::loadFromPath(repoRoot);
    ASSERT_TRUE(reopened);
    const auto items = (*reopened)->queryLayers(LayerQuery::all().reference(*appRef));
    ASSERT_FALSE(items.empty());
    for (const auto &item : items) {
        EXPECT_TRUE(item.deleted.value_or(false));
    }
}

TEST_F(RealRepoTest, QueriesForMissingReferencesFail)
{
    auto missingRef = Reference::parse("stable:com.example.nope/1.0.0/x86_64");
    ASSERT_TRUE(missingRef.has_value());
    EXPECT_FALSE(repo->getLayerItem(*missingRef, "binary").has_value());
    EXPECT_FALSE(repo->getLayerDir(*missingRef, "binary").has_value());

    auto fuzzy = FuzzyReference::parse("com.example.nope");
    ASSERT_TRUE(fuzzy.has_value());
    EXPECT_FALSE(repo->resolveLocal(*fuzzy).has_value());
}

TEST_F(RealRepoTest, RemoveSkipsEmptyModuleNamesAndRejectsMissingTargets)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "develop" })));
    const auto original = readCache();
    const auto developPath = repo->getLayerDir(*appRef, "develop")->path();
    for (const auto mode : { RemoveMode::Immediate, RemoveMode::Deferred }) {
        for (const auto &modules : std::vector<std::vector<std::string>>{ {}, { "", "" } }) {
            auto removed = repo->remove(*appRef, modules, mode);
            ASSERT_TRUE(removed);
            EXPECT_TRUE(removed->empty());
            EXPECT_EQ(readCache(), original);
            EXPECT_TRUE(fs::exists(developPath));
        }
        for (const auto &modules :
             std::vector<std::vector<std::string>>{ { "missing" }, { "", "missing" } }) {
            auto removed = repo->remove(*appRef, modules, mode);
            ASSERT_FALSE(removed);
            EXPECT_THAT(removed.error().message(), testing::HasSubstr("layer not found"));
            EXPECT_EQ(readCache(), original);
        }
    }

    auto removed = repo->remove(*appRef, { "", "develop", "" }, RemoveMode::Immediate);
    ASSERT_TRUE(removed);
    ASSERT_EQ(removed->size(), 1);
    EXPECT_EQ(removed->front().info.packageInfoV2Module, "develop");
    EXPECT_FALSE(fs::exists(developPath));
    EXPECT_FALSE(repo->getLayerItem(*appRef, "develop"));
    EXPECT_TRUE(isAvailable(*repo->getLayerItem(*appRef)));
}

TEST_F(RealRepoTest, BuilderProjectRecordsModuleCommitsWithoutPersistingTemporaryView)
{
    ASSERT_TRUE(
      repo->importLayerDirs(moduleSources(*runtimeRef, { "develop", "locale" }, "runtime")));
    api::types::v1::BuilderProject project;
    project.version = "1";
    project.package.id = "org.test.Build";
    project.package.kind = "app";
    project.package.version = "1.0.0";
    project.base = runtimeRef->toString();
    api::types::v1::BuilderProjectLock lock{
        .dependencies = { { *project.base,
                            { { "binary", "develop" }, runtimeRef->toString() },
                            "base" } },
        .sources = {},
        .version = 1
    };
    runtime::RunContext context(*repo);
    auto resolved = context.resolve(project, repoRoot / "build-output", lock);
    ASSERT_TRUE(resolved) << resolved.error().message();
    const auto config = context.getConfig();
    ASSERT_TRUE(config.modules);
    const std::map<std::string, std::string> expected{
        { "binary", repo->getLayerItem(*runtimeRef, "binary")->commit },
        { "develop", repo->getLayerItem(*runtimeRef, "develop")->commit }
    };
    EXPECT_EQ(config.modules->at(runtimeRef->toString()), expected);
    const auto directory = context.getBaseLayerPaths();
    ASSERT_TRUE(directory);
    ASSERT_EQ(directory->size(), 2);
    EXPECT_TRUE(fs::exists(directory->back() / "develop"));
    EXPECT_FALSE(fs::exists(directory->back() / "locale"));

    const auto serialized = nlohmann::json(config).dump();
    auto restoredConfig = nlohmann::json::parse(serialized).get<api::types::v1::RunContextConfig>();
    // Builder supplies its own rootfs. Replaying these modules for Run needs a backend.
    EXPECT_FALSE(restoredConfig.overlayfs);
    restoredConfig.overlayfs = "kernel";
    runtime::RunContext restored(*repo);
    EXPECT_TRUE(restored.resolve(restoredConfig));
}

TEST_F(RealRepoTest, RunContextRestoresRetiredExactCommitsButRejectsMissingLayer)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*runtimeRef, { "develop" }, "runtime")));
    const auto oldView = repo->getDefaultView(*runtimeRef);
    const auto oldDirectory = repoRoot / "layers" / oldView.front().commit;
    api::types::v1::RunContextConfig config;
    config.version = "1";
    config.overlayfs = "kernel";
    config.base = runtimeRef->toString();
    config.extensions = std::map<std::string, std::vector<std::string>>{};
    config.modules = std::map<std::string, std::map<std::string, std::string>>{};
    for (const auto &item : oldView) {
        (*config.modules)[*config.base][item.info.packageInfoV2Module] = item.commit;
    }
    runtime::RunContext original(*repo);
    ASSERT_TRUE(original.resolve(config));

    auto sources = moduleSources(*runtimeRef, { "binary" }, "runtime");
    std::ofstream(sources.front().directory.path() / "files/replacement") << "new generation";
    LayerView replacement;
    ASSERT_TRUE(repo->importLayerDirs(sources, &replacement));
    const auto oldPrimary =
      repo->queryLayers(LayerQuery::all()
                          .state(LayerState::Ready)
                          .reference(*runtimeRef)
                          .module("binary")
                          .commit(config.modules->at(*config.base).at("binary")));
    ASSERT_EQ(oldPrimary.size(), 1U);
    EXPECT_TRUE(oldPrimary.front().deleted.value_or(false));
    EXPECT_EQ(oldPrimary.front().state, LayerState::Ready);

    runtime::RunContext restored(*repo);
    ASSERT_TRUE(restored.resolve(config));
    EXPECT_EQ(restored.getContainerId(), original.getContainerId());
    EXPECT_EQ(restored.getBaseLayerPaths()->front(), oldDirectory / "files");
    EXPECT_EQ(restored.getBaseLayer()->getPrimaryItem().commit, oldPrimary.front().commit);
    EXPECT_FALSE(fs::exists(restored.getBaseLayerPaths()->front() / "replacement"));

    fs::remove_all(oldDirectory);
    const auto cacheBefore = readCache();
    runtime::RunContext missing(*repo);
    EXPECT_FALSE(missing.resolve(config));
    EXPECT_FALSE(fs::exists(oldDirectory));
    EXPECT_EQ(readCache(), cacheBefore);
}

TEST_F(RealRepoTest, LegacyRuntimeModuleHasFirstOverlayPriority)
{
    auto reference =
      importLayer("org.test.LegacyBase", "1.0.0", "base", "runtime", { "files/main" });
    ASSERT_TRUE(reference);
    auto sources = moduleSources(*reference, { "develop", "locale" }, "base");
    for (const auto &source : sources) {
        const auto module = source.directory.path().filename().string();
        std::ofstream(source.directory.path() / "files/shared") << module;
    }
    ASSERT_TRUE(repo->importLayerDirs(sources));
    auto resolved = runtime::ResolvedLayer::create(*reference, *repo);
    ASSERT_TRUE(resolved);
    auto paths = resolved->getFilesDirs();
    ASSERT_EQ(paths.size(), 3);
    EXPECT_TRUE(fs::exists(paths[0] / "main"));
    EXPECT_TRUE(fs::exists(paths[1] / "locale"));
    EXPECT_TRUE(fs::exists(paths[2] / "develop"));
}

TEST_F(RealRepoTest, ResolvedLayerKeepsModulePathsAfterMove)
{
    ASSERT_TRUE(
      repo->importLayerDirs(moduleSources(*runtimeRef, { "develop", "locale" }, "runtime")));
    fs::path temporary;
    {
        auto resolved =
          runtime::ResolvedLayer::create(*runtimeRef,
                                         *repo,
                                         std::vector<std::string>{ "binary", "develop" });
        ASSERT_TRUE(resolved) << resolved.error().message();
        auto moved = std::move(*resolved);
        temporary = moved.getFilesDirs().back();
        EXPECT_TRUE(fs::exists(temporary / "develop"));
        EXPECT_FALSE(fs::exists(temporary / "locale"));
        EXPECT_EQ(moved.getModules().size(), 2);
        EXPECT_EQ(moved.getModules().at("binary"), moved.getPrimaryItem().commit);
    }
    EXPECT_TRUE(fs::exists(temporary));
}

TEST_F(RealRepoTest, RuntimeLayerRequiresPrimaryInRecordedView)
{
    ASSERT_TRUE(
      repo->importLayerDirs(moduleSources(*runtimeRef, { "develop", "locale" }, "runtime")));
    const auto develop = repo->getLayerItem(*runtimeRef, "develop")->commit;
    const auto locale = repo->getLayerItem(*runtimeRef, "locale")->commit;
    const std::vector<std::map<std::string, std::string>> viewsWithoutPrimary{
        {},
        { { "develop", develop } },
        { { "develop", develop }, { "locale", locale } }
    };

    for (const auto &modules : viewsWithoutPrimary) {
        SCOPED_TRACE(nlohmann::json(modules).dump());
        EXPECT_FALSE(runtime::ResolvedLayer::restore(*runtimeRef, *repo, modules));
    }
}

TEST_F(RealRepoTest, RuntimeLayerRequiresPrimaryAfterModuleSelection)
{
    ASSERT_TRUE(
      repo->importLayerDirs(moduleSources(*runtimeRef, { "develop", "locale" }, "runtime")));
    for (const auto &modules : { std::vector<std::string>{ "develop" },
                                 std::vector<std::string>{ "develop", "locale" } }) {
        SCOPED_TRACE(nlohmann::json(modules).dump());
        EXPECT_FALSE(runtime::ResolvedLayer::create(*runtimeRef, *repo, modules));
    }

    EXPECT_FALSE(runtime::ResolvedLayer::create(*runtimeRef,
                                                *repo,
                                                std::nullopt,
                                                std::vector<std::string>{ "binary" }));
}

TEST_F(RealRepoTest, RestoreRejectsMissingExtraModuleCommit)
{
    const auto primary = repo->getLayerItem(*runtimeRef).value();
    const std::map<std::string, std::string> modules{ { "binary", primary.commit },
                                                      { "develop", std::string(64, '0') } };
    EXPECT_FALSE(runtime::ResolvedLayer::restore(*runtimeRef, *repo, modules));
}

TEST_F(RealRepoTest, RunContextRejectsMissingOrMismatchedRecordedCommits)
{
    const auto binary = repo->getLayerItem(*runtimeRef).value();
    api::types::v1::RunContextConfig config;
    config.version = "1";
    config.overlayfs = "kernel";
    config.base = runtimeRef->toString();
    config.modules = std::map<std::string, std::map<std::string, std::string>>{
        { *config.base, { { "binary", binary.commit } } }
    };
    runtime::RunContext valid(*repo);
    ASSERT_TRUE(valid.resolve(config));

    std::vector<api::types::v1::RunContextConfig> invalid;
    auto changed = config;
    changed.modules.reset();
    invalid.push_back(changed);
    changed = config;
    changed.modules->at(*config.base)["binary"] = std::string(64, '0');
    invalid.push_back(changed);
    changed = config;
    changed.modules->at(*config.base)["binary"] = repo->getLayerItem(*appRef)->commit;
    invalid.push_back(changed);
    changed = config;
    changed.modules->at(*config.base) = { { "develop", binary.commit } };
    invalid.push_back(changed);
    changed = config;
    changed.modules->at(*config.base).clear();
    invalid.push_back(changed);
    changed = config;
    changed.modules->clear();
    invalid.push_back(changed);
    for (const auto &candidate : invalid) {
        SCOPED_TRACE(nlohmann::json(candidate).dump());
        runtime::RunContext context(*repo);
        EXPECT_FALSE(context.resolve(candidate));
    }

    for (const auto state : { LayerState::CheckingOut, LayerState::Removing }) {
        auto pending = binary;
        pending.state = state;
        pending.deleted = state == LayerState::Removing;
        RepoCache cache(repoRoot / "states.json");
        ASSERT_TRUE(cache.load());
        ASSERT_TRUE(cache.updateLayerItems({ pending }));
        ASSERT_TRUE(cache.commit());
        ASSERT_TRUE(repo->reloadCache());
        runtime::RunContext context(*repo);
        EXPECT_FALSE(context.resolve(config));
    }
}

TEST_F(RealRepoTest, RunContextModuleChangesUseNewIdentity)
{
    api::types::v1::RunContextConfig config;
    config.version = "1";
    config.overlayfs = "kernel";
    config.base = runtimeRef->toString();
    config.extensions = std::map<std::string, std::vector<std::string>>{};
    config.modules = std::map<std::string, std::map<std::string, std::string>>{
        { *config.base, { { "binary", repo->getLayerItem(*runtimeRef)->commit } } }
    };
    runtime::RunContext original(*repo);
    ASSERT_TRUE(original.resolve(config));
    EXPECT_EQ(original.getContainerId(), runtime::genContainerID(config));

    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*runtimeRef, { "develop" }, "runtime")));
    auto updatedConfig = config;
    for (const auto &item : repo->getDefaultView(*runtimeRef)) {
        (*updatedConfig.modules)[*config.base][item.info.packageInfoV2Module] = item.commit;
    }
    runtime::RunContext updated(*repo);
    ASSERT_TRUE(updated.resolve(updatedConfig));
    EXPECT_NE(updated.getContainerId(), original.getContainerId());

    runtime::RunContext restored(*repo);
    ASSERT_TRUE(restored.resolve(config));
    EXPECT_EQ(restored.getContainerId(), original.getContainerId());
    EXPECT_EQ(restored.getBaseLayerPaths()->size(), 1);
}

TEST_F(RealRepoTest, LayerQuerySeparatesAvailabilityFromRecordedCommits)
{
    const auto main = repo->getLayerItem(*appRef).value();
    auto state = readCache();
    auto add = [&](char id, LayerState layerState, bool deleted) {
        auto item = main;
        item.commit = std::string(64, id);
        item.state = layerState;
        item.deleted = deleted;
        state["layers"].push_back(item);
        return item.commit;
    };
    const auto pending = add('a', LayerState::CheckingOut, false);
    const auto retained = add('b', LayerState::Ready, true);
    const auto abandoned = add('c', LayerState::CheckingOut, true);
    const auto removing = add('d', LayerState::Removing, true);
    std::ofstream(repoRoot / "states.json") << state.dump();
    ASSERT_TRUE(repo->reloadCache());

    auto commits = [&](LayerQuery query) {
        std::vector<std::string> result;
        for (const auto &layer : repo->queryLayers(query.reference(*appRef))) {
            result.push_back(layer.commit);
        }
        return result;
    };
    EXPECT_THAT(commits(LayerQuery::all()),
                testing::ElementsAre(main.commit, pending, retained, abandoned, removing));
    EXPECT_THAT(commits(LayerQuery::available()), testing::ElementsAre(main.commit));
    EXPECT_THAT(commits(LayerQuery::all().deleted(false)),
                testing::ElementsAre(main.commit, pending));
    EXPECT_THAT(commits(LayerQuery::all().deleted(true)),
                testing::ElementsAre(retained, abandoned, removing));
    EXPECT_THAT(commits(LayerQuery::all().state(LayerState::Ready)),
                testing::ElementsAre(main.commit, retained));
    EXPECT_EQ(repo->getLayerItem(*appRef).value().commit, main.commit);
    EXPECT_THAT(
      commits(LayerQuery::all().state(LayerState::Ready).module("binary").commit(retained)),
      testing::ElementsAre(retained));
    EXPECT_TRUE(
      commits(LayerQuery::all().state(LayerState::Ready).module("binary").commit(abandoned))
        .empty());
    EXPECT_EQ(repo->getDefaultView(*appRef).size(), 1);
}

TEST_F(RealRepoTest, LayerQueryCombinesFlagsAndRejectsContradictions)
{
    auto main = repo->getLayerItem(*appRef).value();
    auto state = readCache();
    for (auto &entry : state["layers"]) {
        if (entry["commit"] == main.commit) {
            entry.erase("deleted");
        }
    }
    std::ofstream(repoRoot / "states.json") << state.dump();
    ASSERT_TRUE(repo->reloadCache());

    auto exact = LayerQuery::available().reference(*appRef).module("binary").commit(main.commit);
    EXPECT_EQ(repo->queryLayers(exact).size(), 1U);
    EXPECT_TRUE(repo->queryLayers(LayerQuery::available().deleted(true)).empty());
    EXPECT_TRUE(repo->queryLayers(LayerQuery::available().state(LayerState::CheckingOut)).empty());
    EXPECT_TRUE(repo->queryLayers(LayerQuery::all().channel("other").reference(*appRef)).empty());
    EXPECT_TRUE(repo->queryLayers(LayerQuery::all().reference(*appRef).module("runtime")).empty());
    EXPECT_TRUE(repo->queryLayers(LayerQuery::all().id("other").id(appRef->id)).empty());
    EXPECT_EQ(repo->queryLayers(exact.id(std::nullopt).repo(main.repo)).size(), 1U);
    EXPECT_TRUE(repo->queryLayers(exact.repo(main.repo + "-other")).empty());
}

TEST_F(RealRepoTest, LayerQueryIntersectsModuleFiltersAndIncludesLegacyPrimaries)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "develop", "locale" })));
    const auto legacy = Reference::parse("beta:com.example.app/2.0.0/x86_64").value();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(legacy, { "runtime" })));

    auto names = [&](const LayerQuery &query) {
        std::vector<std::string> result;
        for (const auto &layer : repo->queryLayers(query)) {
            result.push_back(layer.info.packageInfoV2Module);
        }
        return result;
    };
    EXPECT_THAT(names(LayerQuery::available().kind("app").primary()),
                testing::ElementsAre("runtime", "binary"));
    EXPECT_THAT(names(LayerQuery::available().primary().module("runtime")),
                testing::ElementsAre("runtime"));
    EXPECT_THAT(names(LayerQuery::available().kind("app").module("binary").primary()),
                testing::ElementsAre("binary"));
    EXPECT_THAT(names(LayerQuery::available()
                        .reference(*appRef)
                        .modules({ "binary", "develop", "develop" })
                        .modules({ "locale", "develop" })
                        .module(std::nullopt)),
                testing::ElementsAre("develop"));
    EXPECT_TRUE(names(LayerQuery::available().kind("app").kind("runtime")).empty());
    EXPECT_TRUE(names(LayerQuery::available().primary().module("develop")).empty());
    EXPECT_TRUE(names(LayerQuery::all().modules({}).primary()).empty());
}

TEST_F(RealRepoTest, RestoreAndRebuildEachReadOneLayerSnapshot)
{
    struct CountingRepo : OSTreeRepo
    {
        explicit CountingRepo(const fs::path &path)
            : OSTreeRepo(path)
        {
        }

        using OSTreeRepo::getEntriesDir;
        using OSTreeRepo::openExisting;
        mutable int queries = 0;

        std::vector<LayerItem> queryLayers(const LayerQuery &query) const noexcept override
        {
            ++queries;
            return OSTreeRepo::queryLayers(query);
        }
    };

    ASSERT_TRUE(
      repo->importLayerDirs(moduleSources(*runtimeRef, { "develop", "locale" }, "runtime")));
    std::map<std::string, std::string> modules;
    for (const auto &item : repo->getDefaultView(*runtimeRef)) {
        modules.emplace(item.info.packageInfoV2Module, item.commit);
    }
    ASSERT_EQ(modules.size(), 3U);
    CountingRepo reader(repoRoot);
    ASSERT_TRUE(reader.openExisting(makeRepoConfig()));
    reader.queries = 0;
    auto restored = runtime::ResolvedLayer::restore(*runtimeRef, reader, modules);
    ASSERT_TRUE(restored) << restored.error().message();
    EXPECT_EQ(restored->getModules(), modules);
    EXPECT_EQ(reader.queries, 1);

    fs::remove(reader.getEntriesDir() / ".version");
    reader.queries = 0;
    auto rebuilt = reader.fixExportAllEntries();
    ASSERT_TRUE(rebuilt) << rebuilt.error().message();
    EXPECT_EQ(reader.queries, 1);
}

TEST_F(RealRepoTest, QueryLayersFiltersByIdentity)
{
    auto all = repo->queryLayers(LayerQuery::all().id("com.example.app"));
    ASSERT_EQ(all.size(), 1);
    EXPECT_EQ(all.front().info.id, "com.example.app");

    auto runtime = repo->queryLayers(LayerQuery::all().id("org.deepin.runtime"));
    ASSERT_EQ(runtime.size(), 1);
    EXPECT_EQ(runtime.front().info.id, "org.deepin.runtime");
}

// Understandable: upgradableApps needs the remote side, which is mocked while
// the local side runs against a real repo containing a committed app layer.
class RealRepoUpgradeMock : public linglong::repo::OSTreeRepo
{
public:
    explicit RealRepoUpgradeMock(const fs::path &path)
        : OSTreeRepo(path)
    {
    }

    using linglong::repo::OSTreeRepo::openExisting;

    MOCK_METHOD(utils::error::Result<linglong::package::ReferenceWithRepo>,
                resolveRemoteRequirement,
                (const FuzzyReference &fuzzyRef, const std::string &module),
                (override, const, noexcept));
};

TEST_F(RealRepoTest, UpgradableAppsUsesOnlyTheDefaultAppAcrossChannels)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "locale" })));
    ASSERT_TRUE(repo->publishReference(*appRef));
    const auto prepared = Reference::parse("testing:com.example.app/2.0.0/x86_64").value();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(prepared, { "binary" })));

    auto mock = std::make_unique<RealRepoUpgradeMock>(repoRoot);
    ASSERT_TRUE(mock->openExisting(makeRepoConfig()));
    const auto remote = Reference::parse("testing:com.example.app/2.1.0/x86_64").value();
    EXPECT_CALL(*mock, resolveRemoteRequirement(testing::_, "binary"))
      .WillOnce([&](const FuzzyReference &query, const std::string &) {
          EXPECT_EQ(query.id, appRef->id);
          EXPECT_EQ(query.channel, prepared.channel);
          return utils::error::Result<package::ReferenceWithRepo>{
              package::ReferenceWithRepo{ makeRepoConfig().repos.front(), remote }
          };
      });

    auto upgrades = mock->upgradableApps();
    ASSERT_TRUE(upgrades) << upgrades.error().message();
    ASSERT_EQ(upgrades->size(), 1);
    EXPECT_EQ(upgrades->front().first, prepared);
    EXPECT_EQ(upgrades->front().second.reference, remote);
}

TEST_F(RealRepoTest, UpgradableAppsDetectsNewerRemote)
{
    // The repo already contains com.example.app/1.0.0 from SetUp. Re-open it
    // through the mock subclass so the remote lookup can be stubbed.
    auto mock = std::make_unique<RealRepoUpgradeMock>(repoRoot);
    auto init = mock->openExisting(makeRepoConfig());
    ASSERT_TRUE(init.has_value()) << init.error().message();

    auto remoteRef = Reference::parse("stable:com.example.app/2.0.0/x86_64");
    ASSERT_TRUE(remoteRef.has_value());
    EXPECT_CALL(*mock, resolveRemoteRequirement(testing::_, testing::_))
      .WillOnce(::testing::Return(linglong::package::ReferenceWithRepo{
        .repo = linglong::api::types::v1::Repo{ .name = "stable",
                                                .priority = 0,
                                                .url = "https://example.com/repo" },
        .reference = *remoteRef,
      }));

    auto upgradeList = mock->upgradableApps();
    ASSERT_TRUE(upgradeList.has_value()) << upgradeList.error().message();
    ASSERT_EQ(upgradeList->size(), 1);
    EXPECT_EQ(upgradeList->at(0).first.version.toString(), "1.0.0");
    EXPECT_EQ(upgradeList->at(0).second.reference.version.toString(), "2.0.0");
}

class LocalRemoteRepoTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        tempDir = std::make_unique<TempDir>();
        sourceRoot = tempDir->path() / "source";
        remoteRoot = tempDir->path() / "remote";
        consumerRoot = tempDir->path() / "consumer";
        ASSERT_TRUE(fs::create_directories(sourceRoot));

        auto sourceConfig = makeRepoConfig();
        auto created = OSTreeRepo::loadOrCreate(sourceRoot, sourceConfig);
        ASSERT_TRUE(created.has_value()) << created.error().message();
        source = std::move(*created);

        // Publish both remote branches while keeping binary active in the source repository.
        legacyRuntimeRef =
          importLayer("org.example.remote",
                      "2.0.0",
                      "app",
                      "runtime",
                      { "files/usr/bin/remote-app", "files/share/applications/remote.desktop" });
        ASSERT_TRUE(legacyRuntimeRef.has_value());
        appRef =
          importLayer("org.example.remote",
                      "2.0.0",
                      "app",
                      "binary",
                      { "files/usr/bin/remote-app", "files/share/applications/remote.desktop" });
        ASSERT_TRUE(appRef.has_value());
    }

    std::optional<Reference> importLayer(const std::string &id,
                                         const std::string &version,
                                         const std::string &kind,
                                         const std::string &module,
                                         const std::vector<std::string> &relFiles)
    {
        auto layerDir = sourceRoot / ("layersrc-" + id + "-" + module);
        std::error_code ec;
        fs::remove_all(layerDir, ec);
        ec.clear();
        for (const auto &rel : relFiles) {
            auto path = layerDir / rel;
            fs::create_directories(path.parent_path(), ec);
            if (ec) {
                ADD_FAILURE() << "create dirs failed: " << ec.message();
                return std::nullopt;
            }
            std::ofstream{ path } << "remote content";
        }

        PackageInfoV2 info;
        info.id = id;
        info.version = version;
        info.kind = kind;
        info.channel = "stable";
        info.arch = { "x86_64" };
        info.packageInfoV2Module = module;
        std::ofstream{ layerDir / "info.json" } << nlohmann::json(info).dump();

        auto imported = source->importLayerDir(LayerDir{ layerDir });
        if (!imported) {
            ADD_FAILURE() << imported.error().message();
            return std::nullopt;
        }

        auto ref = Reference::parse("stable:" + id + "/" + version + "/x86_64");
        if (!ref) {
            ADD_FAILURE() << ref.error().message();
            return std::nullopt;
        }
        return *ref;
    }

    void publishRemote(const std::vector<std::pair<std::string, std::string>> &refs = {})
    {
        const auto remoteRepo = remoteRoot / "repos" / "stable";
        std::error_code ec;
        fs::create_directories(remoteRepo.parent_path(), ec);
        ASSERT_FALSE(ec) << ec.message();
        fs::copy(sourceRoot / "repo", remoteRepo, fs::copy_options::recursive, ec);
        ASSERT_FALSE(ec) << ec.message();

        const auto localRefs = remoteRepo / "refs" / "remotes" / "local";
        ASSERT_TRUE(fs::exists(localRefs));
        fs::copy(localRefs,
                 remoteRepo / "refs" / "heads",
                 fs::copy_options::recursive | fs::copy_options::overwrite_existing,
                 ec);
        ASSERT_FALSE(ec) << ec.message();

        for (const auto &[from, to] : refs) {
            const auto sourceRef = remoteRepo / "refs" / "heads" / from;
            ASSERT_TRUE(fs::exists(sourceRef)) << sourceRef;
            fs::create_directories((remoteRepo / "refs" / "heads" / to).parent_path(), ec);
            ASSERT_FALSE(ec) << ec.message();
            fs::copy_file(sourceRef, remoteRepo / "refs" / "heads" / to, ec);
            ASSERT_FALSE(ec) << ec.message();
        }

        regenerateRemoteSummary(remoteRepo);

        auto consumerConfig = makeRepoConfig();
        consumerConfig.repos.front().url = "file://" + remoteRoot.string();
        fs::create_directories(consumerRoot, ec);
        ASSERT_FALSE(ec) << ec.message();
        auto loaded = OSTreeRepo::loadOrCreate(consumerRoot, consumerConfig);
        ASSERT_TRUE(loaded.has_value()) << loaded.error().message();
        consumer = std::move(*loaded);
        remoteRepoConfig = consumerConfig.repos.front();
    }

    void regenerateRemoteSummary(const fs::path &repoPath)
    {
        g_autoptr(GError) error = nullptr;
        g_autoptr(GFile) repoFile = g_file_new_for_path(repoPath.c_str());
        g_autoptr(OstreeRepo) repo = ostree_repo_new(repoFile);
        ASSERT_TRUE(ostree_repo_open(repo, nullptr, &error))
          << (error != nullptr ? error->message : "failed to open remote ostree repo");
        ASSERT_TRUE(ostree_repo_regenerate_summary(repo, nullptr, nullptr, &error))
          << (error != nullptr ? error->message : "failed to regenerate remote summary");
    }

    package::ReferenceWithRepo remoteReference() const
    {
        return package::ReferenceWithRepo{ .repo = remoteRepoConfig, .reference = *appRef };
    }

    std::map<std::string, std::string> consumerRefs() const
    {
        g_autoptr(GError) error = nullptr;
        g_autoptr(GFile) path = g_file_new_for_path((consumerRoot / "repo").c_str());
        g_autoptr(OstreeRepo) repo = ostree_repo_new(path);
        if (!ostree_repo_open(repo, nullptr, &error)) {
            ADD_FAILURE() << error->message;
            return {};
        }
        g_autoptr(GHashTable) refs = nullptr;
        if (!ostree_repo_list_refs(repo, nullptr, &refs, nullptr, &error)) {
            ADD_FAILURE() << error->message;
            return {};
        }

        std::map<std::string, std::string> result;
        GHashTableIter iter;
        gpointer key = nullptr;
        gpointer value = nullptr;
        g_hash_table_iter_init(&iter, refs);
        while (g_hash_table_iter_next(&iter, &key, &value)) {
            result.emplace(static_cast<const char *>(key), static_cast<const char *>(value));
        }
        return result;
    }

    std::optional<std::string> replaceRemoteBinary(const std::string &command)
    {
        const auto directory = sourceRoot / ("layersrc-" + appRef->id + "-binary");
        auto info = source->getLayerItem(*appRef)->info;
        info.command = std::vector<std::string>{ command };
        std::ofstream(directory / "info.json") << nlohmann::json(info).dump();
        LayerView view;
        auto imported = source->importLayerDir(LayerDir(directory), {}, &view);
        if (!imported) {
            ADD_FAILURE() << imported.error().message();
            return std::nullopt;
        }
        auto binary = std::find_if(view.begin(), view.end(), [](const auto &item) {
            return item.info.packageInfoV2Module == "binary";
        });
        if (binary == view.end()) {
            ADD_FAILURE() << "missing imported binary";
            return std::nullopt;
        }

        const auto remote = remoteRoot / "repos" / "stable";
        std::error_code ec;
        fs::copy(sourceRoot / "repo/objects",
                 remote / "objects",
                 fs::copy_options::recursive | fs::copy_options::skip_existing,
                 ec);
        if (ec) {
            ADD_FAILURE() << ec.message();
            return std::nullopt;
        }
        const auto branch = "stable/" + appRef->id + "/2.0.0/x86_64/binary";
        std::ofstream(remote / "refs/heads" / branch) << binary->commit << '\n';
        regenerateRemoteSummary(remote);
        return binary->commit;
    }

    std::unique_ptr<TempDir> tempDir;
    fs::path sourceRoot;
    fs::path remoteRoot;
    fs::path consumerRoot;
    std::unique_ptr<OSTreeRepo> source;
    std::unique_ptr<OSTreeRepo> consumer;
    std::optional<Reference> appRef;
    std::optional<Reference> legacyRuntimeRef;
    Repo remoteRepoConfig;
};

TEST_F(LocalRemoteRepoTest, PullImportsLayerAndFetchesMetadata)
{
    publishRemote();
    const auto refRepo = remoteReference();

    service::Task pullTask;
    auto pulled = consumer->prepareModules(pullTask,
                                           refRepo.reference,
                                           { "binary" },
                                           { { "binary", refRepo.repo } });
    ASSERT_TRUE(pulled) << pulled.error().message();

    const auto local = consumer->queryLayers(LayerQuery::available());
    ASSERT_EQ(local.size(), 1);
    EXPECT_EQ(local.front().info.id, "org.example.remote");

    auto item = consumer->getLayerItem(*appRef, "binary");
    ASSERT_TRUE(item) << item.error().message();
    EXPECT_EQ(item->info.version, "2.0.0");
    EXPECT_TRUE(
      fs::exists(consumerRoot / "layers" / item->commit / "files" / "usr" / "bin" / "remote-app"));

    auto metadata = consumer->fetchRefMetaData(refRepo, "binary", true);
    ASSERT_TRUE(metadata) << metadata.error().message();
    EXPECT_FALSE(metadata->getRev().empty());
    auto metadataInfo = metadata->getPackageInfo();
    ASSERT_TRUE(metadataInfo) << metadataInfo.error().message();
    EXPECT_EQ(metadataInfo->id, "org.example.remote");

    auto remoteInfo = consumer->fetchRemotePackageInfo(refRepo, "binary");
    ASSERT_TRUE(remoteInfo) << remoteInfo.error().message();
    EXPECT_EQ(remoteInfo->packageInfoV2Module, "binary");
}

TEST_F(LocalRemoteRepoTest, MetadataFetchDoesNotCreateRefs)
{
    publishRemote();
    for (const bool fetchInfo : { false, true }) {
        SCOPED_TRACE(fetchInfo);
        auto metadata = consumer->fetchRefMetaData(remoteReference(), "binary", fetchInfo);
        ASSERT_TRUE(metadata) << metadata.error().message();
        EXPECT_EQ(metadata->getRev(), source->getLayerItem(*appRef)->commit);
        if (fetchInfo) {
            auto info = metadata->getPackageInfo();
            ASSERT_TRUE(info) << info.error().message();
            EXPECT_EQ(info->id, appRef->id);
        }
        EXPECT_TRUE(consumerRefs().empty());
        EXPECT_TRUE(consumer->queryLayers(LayerQuery::all().reference(*appRef)).empty());
    }
}

TEST_F(LocalRemoteRepoTest, MetadataFetchFailsWhenTheRemoteSummaryIsMissing)
{
    publishRemote();
    ASSERT_TRUE(fs::remove(remoteRoot / "repos/stable/summary"));
    auto metadata = consumer->fetchRefMetaData(remoteReference(), "binary", true);
    ASSERT_FALSE(metadata);
    EXPECT_THAT(metadata.error().message(), testing::HasSubstr("summary"));
    EXPECT_TRUE(consumerRefs().empty());
}

TEST_F(LocalRemoteRepoTest, MetadataFetchPreservesInstalledRefsWhenTheRemoteCommitChanges)
{
    publishRemote();
    service::Task task;
    ASSERT_TRUE(
      consumer->prepareModules(task, *appRef, { "binary" }, { { "binary", remoteRepoConfig } }));
    const auto original = consumer->getLayerItem(*appRef).value();
    const auto refs = consumerRefs();
    ASSERT_FALSE(refs.empty());

    auto replacement = replaceRemoteBinary("replacement-command");
    ASSERT_TRUE(replacement);
    ASSERT_NE(*replacement, original.commit);
    for (const bool fetchInfo : { false, true }) {
        auto metadata = consumer->fetchRefMetaData(remoteReference(), "binary", fetchInfo);
        ASSERT_TRUE(metadata) << metadata.error().message();
        EXPECT_EQ(metadata->getRev(), *replacement);
        if (fetchInfo) {
            auto info = metadata->getPackageInfo();
            ASSERT_TRUE(info) << info.error().message();
            EXPECT_EQ(info->command, std::vector<std::string>{ "replacement-command" });
        }
        EXPECT_EQ(consumerRefs(), refs);
        EXPECT_EQ(consumer->getLayerItem(*appRef)->commit, original.commit);
    }
}

TEST_F(LocalRemoteRepoTest, FailedMetadataFetchPreservesInstalledRefs)
{
    publishRemote();
    service::Task task;
    ASSERT_TRUE(
      consumer->prepareModules(task, *appRef, { "binary" }, { { "binary", remoteRepoConfig } }));
    const auto refs = consumerRefs();
    auto replacement = replaceRemoteBinary("unavailable-command");
    ASSERT_TRUE(replacement);
    ASSERT_TRUE(fs::remove(remoteRoot / "repos/stable/objects" / replacement->substr(0, 2)
                           / (replacement->substr(2) + ".commit")));

    auto metadata = consumer->fetchRefMetaData(remoteReference(), "binary", true);
    ASSERT_FALSE(metadata);
    EXPECT_EQ(consumerRefs(), refs);
}

TEST_F(LocalRemoteRepoTest, MetadataFetchFallsBackToLegacyRuntimeWithoutCreatingRefs)
{
    publishRemote();
    ASSERT_TRUE(fs::remove(
      remoteRoot / "repos/stable/refs/heads/stable/org.example.remote/2.0.0/x86_64/binary"));
    regenerateRemoteSummary(remoteRoot / "repos/stable");

    auto metadata = consumer->fetchRefMetaData(remoteReference(), "binary", true);
    ASSERT_TRUE(metadata) << metadata.error().message();
    auto info = metadata->getPackageInfo();
    ASSERT_TRUE(info) << info.error().message();
    EXPECT_EQ(info->packageInfoV2Module, "runtime");
    EXPECT_TRUE(consumerRefs().empty());
}

TEST_F(LocalRemoteRepoTest, GetRefStatisticsWithoutObjectSizeMetadataReturnsError)
{
    publishRemote();
    auto metadata = consumer->fetchRefMetaData(remoteReference(), "binary", true);
    ASSERT_TRUE(metadata) << metadata.error().message();

    auto statistics = consumer->getRefStatistics(*metadata);
    if (statistics.has_value()) {
        GTEST_SKIP() << "OSTree commit exposes object size metadata; this test covers the "
                        "missing-metadata error path";
    }

    EXPECT_THAT(statistics.error().message(),
                ::testing::HasSubstr("ostree_commit_get_object_sizes"))
      << "OSTree version or commit metadata changed; update the precondition if this is no "
         "longer the missing-object-size error";
}

TEST_F(LocalRemoteRepoTest, PullFallsBackToLegacyRuntimeBranch)
{
    const std::string v2Ref = "stable/org.example.remote/2.0.0/x86_64/binary";
    const std::string legacyRef = "stable/org.example.remote/2.0.0/x86_64/runtime";
    publishRemote();

    const auto remoteHeads = remoteRoot / "repos" / "stable" / "refs" / "heads";
    std::error_code ec;
    ASSERT_TRUE(fs::exists(remoteHeads / legacyRef));
    ASSERT_TRUE(fs::remove(remoteHeads / v2Ref, ec)) << ec.message();
    EXPECT_FALSE(fs::exists(remoteHeads / v2Ref))
      << "binary candidate must be absent so pull has to fall back";
    regenerateRemoteSummary(remoteRoot / "repos" / "stable");

    service::Task pullTask;
    auto pulled = consumer->prepareModules(pullTask,
                                           remoteReference().reference,
                                           { "binary" },
                                           { { "binary", remoteReference().repo } });

    ASSERT_TRUE(pulled) << pulled.error().message();
    EXPECT_FALSE(fs::exists(remoteHeads / v2Ref));
    auto item = consumer->getLayerItem(*appRef, "runtime");
    ASSERT_TRUE(item) << item.error().message();
    EXPECT_EQ(item->info.packageInfoV2Module, "runtime")
      << "fallback must install the layer published on the legacy runtime branch";
}

TEST_F(LocalRemoteRepoTest, PullAndMetadataReportMissingRemoteBranch)
{
    publishRemote();
    auto missingRef = Reference::parse("stable:org.example.remote/9.9.9/x86_64");
    ASSERT_TRUE(missingRef.has_value());
    const auto missing =
      package::ReferenceWithRepo{ .repo = remoteRepoConfig, .reference = *missingRef };

    service::Task pullTask;
    auto pulled = consumer->prepareModules(pullTask,
                                           missing.reference,
                                           { "binary" },
                                           { { "binary", missing.repo } });
    EXPECT_FALSE(pulled.has_value());
    EXPECT_THAT(pulled.error().message(), ::testing::HasSubstr("ostree_repo_pull_with_options"));

    auto metadata = consumer->fetchRefMetaData(missing, "binary", false);
    EXPECT_FALSE(metadata.has_value());
}

TEST(RefMetaDataTest, GetPackageInfoWhenEmptyReturnsError)
{
    linglong::repo::RefMetaData meta{ "rev" };

    auto result = meta.getPackageInfo();

    EXPECT_FALSE(result.has_value());
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("package info is not provided"));
}

TEST(RefMetaDataTest, GetPackageInfoParsesValidV2Json)
{
    const std::string content = R"({
        "arch": ["x86_64"],
        "base": "org.deepin.base",
        "channel": "main",
        "command": ["testapp"],
        "description": "Test application",
        "id": "com.example.testapp",
        "kind": "app",
        "module": "binary",
        "name": "TestApp",
        "schema_version": "1.0",
        "size": 1024,
        "version": "1.0.0"
    })";
    linglong::repo::RefMetaData meta{ "rev", content };

    auto result = meta.getPackageInfo();

    ASSERT_TRUE(result.has_value()) << result.error().message();
    EXPECT_EQ(result->id, "com.example.testapp");
    EXPECT_EQ(result->version, "1.0.0");
    EXPECT_EQ(result->packageInfoV2Module, "binary");
}

TEST(RefMetaDataTest, GetPackageInfoRejectsInvalidContent)
{
    linglong::repo::RefMetaData meta{ "rev", "this is not valid json" };

    auto result = meta.getPackageInfo();

    EXPECT_FALSE(result.has_value());
}

namespace {

using linglong::api::types::v1::RepositoryCacheLayersItem;

// Exposes the protected entry-export helpers so their behaviour can be verified
// against a real OSTree repository and an isolated entries tree.
class ExportRepo : public OSTreeRepo
{
public:
    ExportRepo(const std::filesystem::path &root, RepoConfigV2 config)
        : OSTreeRepo(root)
    {
        auto initialized = this->createNew(std::move(config));
        EXPECT_TRUE(initialized.has_value()) << initialized.error().message();
    }

    using OSTreeRepo::buildPullRefCandidates;
    using OSTreeRepo::exportAppBinaries;
    using OSTreeRepo::exportAppEntries;
    using OSTreeRepo::exportDir;
    using OSTreeRepo::exportLayerSignData;
    using OSTreeRepo::getDefaultSharedDir;
    using OSTreeRepo::getEntriesDir;
    using OSTreeRepo::getOverlayShareDir;
    using OSTreeRepo::shouldFallbackToRuntimeBranch;

    utils::error::Result<bool> shouldExportSignData() const noexcept override { return true; }
};

class RealRepoExportTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        tempDir = std::make_unique<TempDir>();
        repoRoot = tempDir->path() / "repo-root";
        ASSERT_TRUE(std::filesystem::create_directories(repoRoot));

        auto config = makeRepoConfig();
        config.repos.push_back(Repo{ .name = "testing", .priority = 5, .url = "https://test" });
        config.repos.push_back(Repo{ .name = "stable2", .priority = 0, .url = "https://two" });
        repo = std::make_unique<ExportRepo>(repoRoot, config);
    }

    std::optional<RepositoryCacheLayersItem>
    importLayer(const std::string &id,
                const std::string &kind,
                const std::string &module,
                const std::vector<std::string> &files,
                const std::vector<std::string> &command = {})
    {
        auto layerDir = tempDir->path() / ("export-" + id + "-" + module);
        std::error_code ec;
        std::filesystem::remove_all(layerDir, ec);
        std::filesystem::create_directories(layerDir / "files", ec);
        for (const auto &rel : files) {
            auto path = layerDir / rel;
            std::filesystem::create_directories(path.parent_path(), ec);
            std::ofstream{ path } << "[Desktop Entry]\nName=Demo\nExec=/usr/bin/demo %U\n"
                                     "Type=Application\n";
        }

        PackageInfoV2 info;
        info.id = id;
        info.version = "1.0.0";
        info.kind = kind;
        info.channel = "stable";
        info.arch = { "x86_64" };
        info.packageInfoV2Module = module;
        info.command = command;
        std::ofstream{ layerDir / "info.json" } << nlohmann::json(info).dump();

        auto imported = repo->importLayerDir(LayerDir{ layerDir });
        if (!imported) {
            ADD_FAILURE() << imported.error().message();
            return std::nullopt;
        }
        auto ref = Reference::fromPackageInfo(info);
        if (!ref) {
            ADD_FAILURE() << ref.error().message();
            return std::nullopt;
        }
        auto item = repo->getLayerItem(*ref, module);
        if (!item) {
            ADD_FAILURE() << item.error().message();
            return std::nullopt;
        }
        return *item;
    }

    std::unique_ptr<TempDir> tempDir;
    std::filesystem::path repoRoot;
    std::unique_ptr<ExportRepo> repo;
};

TEST_F(RealRepoExportTest, ExportDirLinksFilesAndRecursesIntoDirectories)
{
    const auto source = tempDir->path() / "source";
    std::filesystem::create_directories(source / "nested");
    std::ofstream{ source / "plain.txt" } << "plain";
    std::ofstream{ source / "nested" / "deep.txt" } << "deep";
    std::ofstream{ source / "backup.linyaps.original" } << "backup";

    const auto entries = tempDir->path() / "entries";
    auto exported = repo->exportDir("com.example.app", source, entries, "files", 10);
    ASSERT_TRUE(exported.has_value()) << exported.error().message();

    EXPECT_TRUE(std::filesystem::is_symlink(entries / "files" / "plain.txt"));
    EXPECT_TRUE(std::filesystem::is_symlink(entries / "files" / "nested" / "deep.txt"));
    EXPECT_FALSE(std::filesystem::exists(entries / "files" / "backup.linyaps.original"));
    EXPECT_EQ(std::filesystem::canonical(entries / "files" / "plain.txt"), source / "plain.txt");
}

TEST_F(RealRepoExportTest, ExportDirRejectsInvalidDestinationsAndSources)
{
    const auto source = tempDir->path() / "source";
    std::filesystem::create_directories(source);
    const auto entries = tempDir->path() / "entries";

    auto absolute = repo->exportDir("com.example.app", source, entries, "/absolute", 10);
    EXPECT_FALSE(absolute.has_value());

    auto parent = repo->exportDir("com.example.app", source, entries, "../escape", 10);
    EXPECT_FALSE(parent.has_value());

    auto missing = repo->exportDir("com.example.app", source / "missing", entries, "files", 10);
    EXPECT_FALSE(missing.has_value());
}

TEST_F(RealRepoExportTest, ExportDirStopsAtZeroDepth)
{
    const auto source = tempDir->path() / "source";
    std::filesystem::create_directories(source);
    std::ofstream{ source / "plain.txt" } << "plain";
    const auto entries = tempDir->path() / "entries";

    auto exported = repo->exportDir("com.example.app", source, entries, "files", 0);
    ASSERT_TRUE(exported.has_value()) << exported.error().message();
    EXPECT_FALSE(std::filesystem::exists(entries / "files"));
}

TEST_F(RealRepoExportTest, ExportDirRewritesApplicationEntriesInPlace)
{
    const auto source = tempDir->path() / "source";
    std::filesystem::create_directories(source / "share" / "applications");
    const auto desktop = source / "share" / "applications" / "com.example.app.desktop";
    std::ofstream{ desktop } << "[Desktop Entry]\nName=Demo\nExec=/usr/bin/demo %U\n"
                                "TryExec=/usr/bin/demo\nType=Application\n";

    const auto entries = tempDir->path() / "entries";
    auto exported = repo->exportDir("com.example.app", source / "share", entries, "share", 10);
    ASSERT_TRUE(exported.has_value()) << exported.error().message();

    EXPECT_TRUE(std::filesystem::exists(desktop));
    EXPECT_TRUE(std::filesystem::exists(desktop.string() + ".linyaps.original"));
    // 导出的桌面文件落在哪个目录由构建期的 LINGLONG_EXPORT_PATH 决定：
    // 默认是 share，deb 打包传的是 apps/share，这里不能写死。
    const auto applicationsDir = std::string{ LINGLONG_EXPORT_PATH } + "/applications";
    EXPECT_TRUE(std::filesystem::exists(entries / applicationsDir / "com.example.app.desktop"));
}

TEST_F(RealRepoExportTest, ExportAppBinariesCreatesExecutableWrapperAndSkipsOtherModules)
{
    RepositoryCacheLayersItem item{};
    item.info.id = "com.example.app";
    item.info.packageInfoV2Module = "binary";
    item.info.command = std::vector<std::string>{ "/usr/bin/demo", "--flag" };

    const auto entries = tempDir->path() / "entries";
    auto exported = repo->exportAppBinaries(entries, item);
    ASSERT_TRUE(exported.has_value()) << exported.error().message();

    const auto wrapper = entries / "bin" / "apps" / item.info.id / "bin" / item.info.id;
    ASSERT_TRUE(std::filesystem::exists(wrapper));
    EXPECT_TRUE(std::filesystem::is_symlink(entries / "bin" / item.info.id));
    EXPECT_EQ(std::filesystem::status(wrapper).permissions() & std::filesystem::perms::owner_exec,
              std::filesystem::perms::owner_exec);
    std::ifstream script{ wrapper };
    std::string content{ std::istreambuf_iterator<char>{ script },
                         std::istreambuf_iterator<char>{} };
    EXPECT_NE(content.find("/usr/bin/demo"), std::string::npos);

    RepositoryCacheLayersItem develop = item;
    develop.info.packageInfoV2Module = "develop";
    EXPECT_TRUE(repo->exportAppBinaries(entries, develop).has_value());

    RepositoryCacheLayersItem empty = item;
    empty.info.command = std::vector<std::string>{};
    EXPECT_TRUE(repo->exportAppBinaries(entries, empty).has_value());
    EXPECT_FALSE(std::filesystem::exists(entries / "bin" / item.info.id));
}

TEST_F(RealRepoExportTest, LegacyMainCommitReplacementPublishesAndRebuildsTheNewWrapper)
{
    const std::string appID = "com.example.export";
    auto primary = importLayer(appID, "app", "runtime", {}, { "/usr/bin/old" });
    ASSERT_TRUE(primary);
    ASSERT_TRUE(importLayer(appID, "app", "develop", {}, { "/usr/bin/extra" }));

    const auto ref = Reference::fromPackageInfo(primary->info).value();
    const auto entries = repo->getEntriesDir();
    const auto wrapper = entries / "bin" / appID;
    const auto readWrapper = [&] {
        std::ifstream script{ wrapper };
        return std::string{ std::istreambuf_iterator<char>{ script }, {} };
    };
    ASSERT_TRUE(repo->publishReference(ref));
    EXPECT_THAT(readWrapper(), testing::HasSubstr("'/usr/bin/old'"));

    auto runtime = primary->info;
    runtime.command = std::vector<std::string>{ "/usr/bin/new" };
    const auto source = tempDir->path() / "legacy-main";
    ASSERT_TRUE(std::filesystem::create_directories(source / "files"));
    std::ofstream{ source / "info.json" } << nlohmann::json(runtime).dump();

    LayerView replacement;
    ASSERT_TRUE(repo->importLayerDir(LayerDir{ source }, {}, &replacement));
    ASSERT_EQ(replacement.size(), 2);
    ASSERT_TRUE(repo->publishReference(ref));
    auto newCommand = testing::AllOf(testing::HasSubstr("'/usr/bin/new'"),
                                     testing::Not(testing::HasSubstr("'/usr/bin/old'")),
                                     testing::Not(testing::HasSubstr("'/usr/bin/extra'")));
    EXPECT_THAT(readWrapper(), newCommand);

    ASSERT_TRUE(std::filesystem::remove(wrapper));
    std::ofstream{ entries / ".version" } << "stale-entries";
    ASSERT_TRUE(repo->fixExportAllEntries());
    EXPECT_THAT(readWrapper(), newCommand);
}

TEST_F(RealRepoExportTest, ExportLayerSignDataCopiesVerifyEntries)
{
    auto item = importLayer("com.example.signed",
                            "app",
                            "binary",
                            { "entries/share/deepin-elf-verify/sign.json" },
                            { "/usr/bin/signed" });
    ASSERT_TRUE(item.has_value());

    const auto entries = tempDir->path() / "entries";
    auto exported = repo->exportLayerSignData(entries, *item);
    ASSERT_TRUE(exported.has_value()) << exported.error().message();
    EXPECT_TRUE(std::filesystem::exists(entries / "share" / "deepin-elf-verify" / item->commit
                                        / "sign.json"));

    RepositoryCacheLayersItem missing = *item;
    missing.commit = "missing-commit";
    EXPECT_FALSE(repo->exportLayerSignData(entries, missing).has_value());
}

TEST_F(RealRepoExportTest, PriorityGroupsAliasesAndFallbackCandidates)
{
    auto groups = repo->getPriorityGroupedRepos();
    ASSERT_EQ(groups.size(), 2);
    auto testingGroup = std::find_if(groups.begin(), groups.end(), [](const auto &group) {
        return group.size() == 1 && group.front().name == "testing";
    });
    ASSERT_NE(testingGroup, groups.end());

    auto alias = repo->getRepoByAlias("stable2");
    ASSERT_TRUE(alias.has_value()) << alias.error().message();
    EXPECT_EQ(alias->name, "stable2");
    EXPECT_FALSE(repo->getRepoByAlias("missing").has_value());

    const auto binaryRef = Reference::parse("stable:com.example.app/1.0.0/x86_64");
    ASSERT_TRUE(binaryRef.has_value()) << binaryRef.error().message();
    EXPECT_EQ(repo->buildPullRefCandidates(*binaryRef, "binary").size(), 2);
    EXPECT_EQ(repo->buildPullRefCandidates(*binaryRef, "develop").size(), 1);

    EXPECT_FALSE(repo->shouldFallbackToRuntimeBranch("develop", nullptr));
    EXPECT_FALSE(repo->shouldFallbackToRuntimeBranch("binary", nullptr));
    GError noBranch{ G_FILE_ERROR, G_FILE_ERROR_FAILED, nullptr };
    noBranch.message = const_cast<gchar *>("No such branch");
    EXPECT_TRUE(repo->shouldFallbackToRuntimeBranch("binary", &noBranch));
    GError otherError{ G_FILE_ERROR, G_FILE_ERROR_FAILED, nullptr };
    otherError.message = const_cast<gchar *>("other");
    EXPECT_FALSE(repo->shouldFallbackToRuntimeBranch("binary", &otherError));
}

} // namespace

} // namespace

TEST_F(RealRepoTest, FixExportAllEntriesRebuildsAndSkipsMatchingVersion)
{
    auto first = repo->fixExportAllEntries();
    ASSERT_TRUE(first) << first.error().message();
    EXPECT_TRUE(fs::exists(repoRoot / "entries"));
    const auto versionFile = repoRoot / "entries" / ".version";
    ASSERT_TRUE(fs::exists(versionFile));

    // A matching version marker short-circuits the rebuild.
    auto second = repo->fixExportAllEntries();
    ASSERT_TRUE(second) << second.error().message();

    // A stale marker forces another rebuild.
    std::ofstream{ versionFile } << "stale-version";
    auto third = repo->fixExportAllEntries();
    ASSERT_TRUE(third) << third.error().message();
    std::ifstream versionInput{ versionFile };
    std::string version;
    std::getline(versionInput, version);
    EXPECT_FALSE(version.empty());
    EXPECT_NE(version, "stale-version");
}

namespace {

class RemoteModuleRepo : public OSTreeRepo
{
public:
    RemoteModuleRepo(const std::filesystem::path &root, RepoConfigV2 config)
        : OSTreeRepo(root)
    {
        auto initialized = this->createNew(std::move(config));
        EXPECT_TRUE(initialized.has_value()) << initialized.error().message();
    }

    std::function<utils::error::Result<std::vector<PackageInfoV2>>(const FuzzyReference &,
                                                                   const Repo &)>
      onSearchRemote;

    utils::error::Result<std::vector<PackageInfoV2>> searchRemote(const FuzzyReference &fuzzyRef,
                                                                  const Repo &repo,
                                                                  bool) const noexcept override
    {
        LINGLONG_TRACE("searchRemote");
        if (onSearchRemote) {
            return onSearchRemote(fuzzyRef, repo);
        }
        return LINGLONG_ERR("not mocked");
    }
};

} // namespace

TEST(RemoteModuleListTest, ReturnsSortedUniqueModulesFromRemoteSearch)
{
    TempDir tempDir;
    auto root = tempDir.path() / "repo-root";
    ASSERT_TRUE(fs::create_directories(root));
    RemoteModuleRepo repo(root, makeRepoConfig());
    auto ref = Reference::parse("stable:com.example.app/1.0.0/x86_64");
    ASSERT_TRUE(ref) << ref.error().message();

    repo.onSearchRemote = [](const FuzzyReference &, const Repo &) {
        std::vector<PackageInfoV2> packages(3);
        packages[0].packageInfoV2Module = "develop";
        packages[1].packageInfoV2Module = "binary";
        packages[2].packageInfoV2Module = "binary";
        return packages;
    };

    auto modules = repo.getRemoteModuleList(*ref, makeRepoConfig().repos.front());

    ASSERT_TRUE(modules) << modules.error().message();
    EXPECT_EQ(*modules, (std::vector<std::string>{ "binary", "develop" }));
}

TEST(RemoteModuleListTest, EmptyRemoteSearchYieldsNoModules)
{
    TempDir tempDir;
    auto root = tempDir.path() / "repo-root";
    ASSERT_TRUE(fs::create_directories(root));
    RemoteModuleRepo repo(root, makeRepoConfig());
    auto ref = Reference::parse("stable:com.example.app/1.0.0/x86_64");
    ASSERT_TRUE(ref) << ref.error().message();

    repo.onSearchRemote = [](const FuzzyReference &, const Repo &) {
        return std::vector<PackageInfoV2>{};
    };

    auto modules = repo.getRemoteModuleList(*ref, makeRepoConfig().repos.front());

    ASSERT_TRUE(modules) << modules.error().message();
    EXPECT_TRUE(modules->empty());
}

TEST_F(RealRepoExportTest, ExportAppEntriesExportsWhitelistedEntries)
{
    namespace fs = std::filesystem;
    const fs::path dataDir{ LINGLONG_DATA_DIR };
    const auto configFile = dataDir / "export-dirs.json";
    std::error_code ec;
    const bool dataDirExisted = fs::exists(dataDir, ec);
    fs::create_directories(dataDir, ec);
    if (ec) {
        GTEST_SKIP() << "cannot create data directory " << dataDir << ": " << ec.message();
    }
    {
        std::ofstream out(configFile);
        out << R"({"export-paths":["share/applications"]})";
        if (!out) {
            GTEST_SKIP() << "cannot write " << configFile;
        }
    }

    auto cleanup = linglong::utils::finally::finally([&] {
        std::error_code cleanupEc;
        fs::remove(configFile, cleanupEc);
        if (!dataDirExisted) {
            fs::remove(dataDir, cleanupEc);
        }
    });

    auto item = importLayer("com.example.whitelist",
                            "app",
                            "binary",
                            { "entries/share/applications/com.example.whitelist.desktop" },
                            { "/usr/bin/whitelist" });
    ASSERT_TRUE(item.has_value());

    const auto entries = tempDir->path() / "entries";
    auto exported = repo->exportAppEntries(entries, *item);
    ASSERT_TRUE(exported.has_value()) << exported.error().message();
    EXPECT_TRUE(std::filesystem::exists(entries / "share" / "applications"
                                        / "com.example.whitelist.desktop"));
}

} // namespace linglong::repo::test
