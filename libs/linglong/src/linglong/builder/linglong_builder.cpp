/*
 * SPDX-FileCopyrightText: 2022 - 2026 UnionTech Software Technology Co., Ltd.
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#include "linglong_builder.h"

#include "configure.h"
#include "linglong/api/types/v1/ExportDirs.hpp"
#include "linglong/api/types/v1/Generators.hpp"
#include "linglong/builder/builder_script.h"
#include "linglong/builder/printer.h"
#include "linglong/builder/source_cache.h"
#include "linglong/common/global/initialize.h"
#include "linglong/common/strings.h"
#include "linglong/common/version.h"
#include "linglong/package/architecture.h"
#include "linglong/package/bundle_format.h"
#include "linglong/package/fuzzy_reference.h"
#include "linglong/package/layer_dir.h"
#include "linglong/package/layer_file.h"
#include "linglong/package/layer_packager.h"
#include "linglong/package/reference.h"
#include "linglong/package/uab_file.h"
#include "linglong/package/uab_packager.h"
#include "linglong/repo/config.h"
#include "linglong/repo/layer_utils.h"
#include "linglong/repo/ostree_repo.h"
#include "linglong/runtime/container.h"
#include "linglong/utils/cmd.h"
#include "linglong/utils/error/error.h"
#include "linglong/utils/file.h"
#include "linglong/utils/finally/finally.h"
#include "linglong/utils/log/log.h"
#include "linglong/utils/serialize/json.h"
#include "linglong/utils/serialize/packageinfo_handler.h"
#include "linglong/utils/temporary_directory.h"
#include "linglong/utils/xdp.h"
#include "ocppi/runtime/RunOption.hpp"
#include "project_lock.h"
#include "project_validation.h"

#include <elf.h>
#include <fmt/ranges.h>
#include <nlohmann/json.hpp>
#include <uuid.h>

#include <QDir>
#include <QRegularExpression>

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <string>
#include <system_error>
#include <unordered_set>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>

namespace linglong::builder {

std::vector<std::string> Builder::privilegeBuilderCaps = {
    "CAP_CHOWN",   "CAP_DAC_OVERRIDE",     "CAP_FOWNER",     "CAP_FSETID",
    "CAP_KILL",    "CAP_NET_BIND_SERVICE", "CAP_SETFCAP",    "CAP_SETGID",
    "CAP_SETPCAP", "CAP_SETUID",           "CAP_SYS_CHROOT",
};

namespace {

constexpr auto builderUtilsID = "cn.org.linyaps.builder.utils";
constexpr auto minimumBuilderUtilsVersion = "0.0.4.0";

utils::error::Result<package::Reference>
currentReference(const api::types::v1::BuilderProject &project)
{
    return package::Reference::fromBuilderProject(project);
}

void printSourceFetchStatus(std::size_t,
                            const api::types::v1::BuilderProjectSource &source,
                            SourceFetchStatus status)
{
    auto url = QString::fromStdString(source.url.value_or(""));
    if (url.length() > 75) {
        url = "..." + url.right(70);
    }

    std::string_view statusText;
    switch (status) {
    case SourceFetchStatus::Fetching:
        statusText = "fetching ...";
        break;
    case SourceFetchStatus::Complete:
        statusText = "complete\n";
        break;
    case SourceFetchStatus::Failed:
        statusText = "failed\n";
        break;
    }

    printReplacedText(fmt::format("{:<20}{:<15}{:<75}{}",
                                  sourceOutputName(source),
                                  source.kind,
                                  url.toStdString(),
                                  statusText),
                      2);
}

void printDependencyStatus(const package::Reference &reference,
                           std::string_view module,
                           std::string_view status)
{
    printReplacedText(fmt::format("{:<35}{:<15}{:<15}{}\n",
                                  reference.id,
                                  reference.version.toString(),
                                  module,
                                  status),
                      2);
}

} // namespace

namespace detail {

utils::error::Result<void> pullResolvedRef(const package::ReferenceWithRepo &refRepo,
                                           repo::OSTreeRepo &repo,
                                           const std::string &module) noexcept
{
    const auto &ref = refRepo.reference;
    LINGLONG_TRACE("pull " + ref.toString());

    if (repo.getLayerDir(ref, module)) {
        return LINGLONG_OK;
    }

    service::PackageTask tmpTask({});
    auto partChanged = [&ref, module](const uint fetched, const uint requested) {
        auto percentage = (uint)((((double)fetched) / requested) * 100);
        auto progress = fmt::format("({}/{} {}%)", fetched, requested, percentage);
        printReplacedText(fmt::format("{:<35}{:<15}{:<15}{:<15} {:<15}",
                                      ref.id,
                                      ref.version.toString(),
                                      module,
                                      "downloading",
                                      progress),
                          2);
    };

    QObject::connect(&tmpTask, &service::PackageTask::PartChanged, partChanged);
    printReplacedText(
      fmt::format("{:<35}{:<15}{:<15}waiting ...", ref.id, ref.version.toString(), module),
      2);
    // The connection must be scoped to tmpTask's lifetime: without a context
    // object it outlives the stack-local task and a later cancel signal would
    // invoke Cancel() on destroyed storage (use-after-free).
    QObject::connect(common::global::GlobalTaskControl::instance(),
                     &common::global::GlobalTaskControl::OnCancel,
                     &tmpTask,
                     [&tmpTask]() {
                         tmpTask.Cancel();
                     });
    return repo.prepareModules(tmpTask,
                               ref,
                               { module },
                               { { module, refRepo.repo } },
                               nullptr,
                               repo::AppVersionPolicy::KeepAll);
}

utils::error::Result<package::Reference> resolveExportReference(
  const repo::OSTreeRepo &repository, const package::FuzzyReference &fuzzy) noexcept
{
    LINGLONG_TRACE("resolve export reference " + fuzzy.toString());
    const auto arch = fuzzy.arch.value_or(package::Architecture::currentCPUArchitecture());
    const auto layers = repository.queryLayers(repo::LayerQuery::available()
                                                 .primary()
                                                 .id(fuzzy.id)
                                                 .channel(fuzzy.channel)
                                                 .architecture(arch.toString()));
    std::vector<package::Reference> matches;
    for (const auto &layer : layers) {
        if (fuzzy.version && !fuzzy.version->empty() && layer.info.version != *fuzzy.version) {
            continue;
        }
        auto ref = package::Reference::fromPackageInfo(layer.info);
        if (!ref) {
            return LINGLONG_ERR(ref);
        }
        matches.push_back(std::move(*ref));
    }
    if (matches.empty() && !layers.empty()) {
        return LINGLONG_ERR("compatible layer not found",
                            utils::error::ErrorCode::LayerCompatibilityError);
    }
    return repo::uniqueReference(matches);
}

utils::error::Result<DependencyReference> clearDependency(const package::FuzzyReference &fuzzyRef,
                                                          repo::OSTreeRepo &repo,
                                                          bool useRemote) noexcept
{
    LINGLONG_TRACE("clear dependency " + fuzzyRef.toString());

    std::optional<package::Reference> localRef;
    auto localResult = repo.resolveLocal(fuzzyRef, repo::LocalResolvePolicy::Requirement);
    if (localResult) {
        localRef = std::move(localResult).value();
    }
    if (localRef && fuzzyRef.version && *fuzzyRef.version == localRef->version.toString()) {
        return DependencyReference{ std::nullopt, std::move(localRef) };
    }

    if (!useRemote) {
        if (localRef) {
            return DependencyReference{ std::nullopt, std::move(localRef) };
        }
        return LINGLONG_ERR(fmt::format("failed to get local ref {}", fuzzyRef.toString()),
                            localResult);
    }

    std::optional<package::ReferenceWithRepo> remoteRef;
    std::optional<repo::RemotePackages> candidates;
    auto remoteResult = repo.matchRemoteByPriority(fuzzyRef);
    if (remoteResult) {
        candidates = std::move(*remoteResult);
        if (!candidates->empty()) {
            auto primary = candidates->getLatestPackage();
            if (!primary && !localRef) {
                return LINGLONG_ERR(primary);
            }
            if (primary) {
                auto reference = package::Reference::fromPackageInfo(primary->second.get());
                if (!reference) {
                    return LINGLONG_ERR(reference);
                }
                remoteRef = package::ReferenceWithRepo{ primary->first.get(), *reference };
            }
        }
    }

    bool preferRemote =
      remoteRef && (!localRef || remoteRef->reference.version > localRef->version);
    if (!preferRemote && !localRef) {
        return LINGLONG_ERR(fmt::format("ref doesn't exist {}", fuzzyRef.toString()));
    }

    if (!preferRemote) {
        remoteRef.reset();
    }

    std::optional<repo::ModuleSources> sources;
    if (candidates) {
        const auto &selected = remoteRef ? remoteRef->reference : *localRef;
        const auto modules = candidates->getReferenceModules(selected);
        // A group matched by the fuzzy request may only contain older versions than the
        // reused local primary. Select a group for that exact Reference when needed.
        if (!modules.empty()) {
            sources = candidates->getReferenceSources(selected, modules);
        }
    }
    return DependencyReference{ std::move(remoteRef), std::move(localRef), std::move(sources) };
}

utils::error::Result<package::Reference> pullDependency(const package::FuzzyReference &fuzzyRef,
                                                        repo::OSTreeRepo &repo) noexcept
{
    LINGLONG_TRACE("pull dependency " + fuzzyRef.toString());

    auto ref = clearDependency(fuzzyRef, repo, true);
    if (!ref) {
        return LINGLONG_ERR(ref);
    }

    auto &refRepo = ref->remote;
    auto &localRef = ref->local;
    if (!refRepo) {
        return std::move(*localRef);
    }

    const auto primaryModule =
      ref->sources && ref->sources->count("binary") == 0 ? "runtime" : "binary";
    auto pullRes = pullResolvedRef(*refRepo, repo, primaryModule);
    if (!pullRes) {
        if (localRef) {
            LogW("failed to pull version {}, use local version {}: {}",
                 refRepo->reference.toString(),
                 localRef->toString(),
                 pullRes.error().message());
            return std::move(*localRef);
        }
        return LINGLONG_ERR("failed to pull version " + refRepo->reference.toString(), pullRes);
    }

    return std::move(refRepo->reference);
}

utils::error::Result<void> mergeOutput(const std::vector<std::filesystem::path> &src,
                                       const std::filesystem::path &dest,
                                       const std::vector<std::string> &targets,
                                       const std::vector<std::string> &excludes)
{
    LINGLONG_TRACE("merge build output");

    for (const auto &dir : src) {
        LogD("merge {} to {}", dir, dest);
        auto matcher = [&dir, &targets, &excludes](const std::filesystem::path &path) {
            if (common::strings::starts_with(path.filename().string(), ".wh.")) {
                return false;
            }

            struct stat st;
            if (-1 == lstat((dir / path).c_str(), &st)) {
                return false;
            }
            if (st.st_size == 0 && st.st_rdev == 0 && st.st_mode == S_IFCHR) {
                return false;
            }

            for (const auto &exclude : excludes) {
                if (common::strings::starts_with(path.string(), exclude)) {
                    return false;
                }
            }
            for (const auto &target : targets) {
                if (common::strings::starts_with(path.string(), target)) {
                    return true;
                }
            }

            return false;
        };

        auto copied = utils::copyDirectory(dir, dest, matcher);
        if (!copied) {
            return LINGLONG_ERR(copied);
        }
    }

    return LINGLONG_OK;
}

auto prepareBuildOverlays(const BuilderDirectoryLayout &directories,
                          const std::string &dependencyState,
                          bool hasRuntime) -> utils::error::Result<bool>
{
    LINGLONG_TRACE("prepare build overlays");

    const auto &marker = directories.buildOverlayState();
    auto previousState = utils::readFile(marker);
    std::error_code ec;
    if (previousState && *previousState == dependencyState
        && std::filesystem::is_directory(directories.buildBaseOverlay() / "upperdir", ec)
        && (!hasRuntime
            || std::filesystem::is_directory(directories.buildRuntimeOverlay() / "upperdir", ec))) {
        return true;
    }

    std::filesystem::remove(marker, ec);
    if (ec) {
        return LINGLONG_ERR("failed to invalidate build overlay state: " + ec.message());
    }

    auto baseReset = directories.resetOverlay(directories.buildBaseOverlay(), true);
    if (!baseReset) {
        return LINGLONG_ERR(baseReset);
    }
    auto runtimeReset = directories.resetOverlay(directories.buildRuntimeOverlay(), hasRuntime);
    if (!runtimeReset) {
        return LINGLONG_ERR(runtimeReset);
    }

    auto temporaryMarker = marker;
    temporaryMarker += ".tmp";
    auto written = utils::writeFile(temporaryMarker, dependencyState);
    if (!written) {
        return LINGLONG_ERR("failed to write build overlay state", written);
    }
    std::filesystem::rename(temporaryMarker, marker, ec);
    if (ec) {
        return LINGLONG_ERR("failed to publish build overlay state: " + ec.message());
    }
    return false;
}

} // namespace detail

// install module files by rules
// files will be moved from buildOutput to moduleOutput
utils::error::Result<std::vector<std::filesystem::path>>
installModule(const std::filesystem::path &buildOutput,
              const std::filesystem::path &moduleOutput,
              const std::unordered_set<std::string> &rules)
{
    LINGLONG_TRACE("install module file");

    auto ret = utils::moveFiles(
      buildOutput,
      moduleOutput,
      [&buildOutput, &rules](const std::filesystem::path &path) {
          for (auto rule : rules) {
              LogD("{} - {}", path, rule);
              // skip empty rule and comment start with #<space>
              if (rule.empty() || (rule.size() > 1 && rule[0] == '#' && rule[1] == ' ')) {
                  continue;
              }

              if (rule.rfind("^", 0) != 0) {
                  // if rule is not start with ^, it's a normal path
                  if (rule[0] == '/') {
                      rule = rule.substr(1);
                  }
                  auto rulePath = buildOutput / rule;
                  auto relativePath = (buildOutput / path).lexically_relative(rulePath);
                  if (!relativePath.empty() && relativePath.string().rfind("..", 0) != 0) {
                      return true;
                  }
              } else {
                  // rule is a regex
                  if (rule.rfind("^/", 0) != 0) {
                      rule.insert(1, buildOutput.string() + "/");
                  } else {
                      rule.insert(1, buildOutput);
                  }

                  QRegularExpression regexp(rule.c_str());
                  if (regexp.match((buildOutput / path).c_str()).hasMatch()) {
                      return true;
                  }
              }
          }
          return false;
      });

    if (!ret) {
        return LINGLONG_ERR("failed to move files", ret);
    }

    return utils::getFiles(moduleOutput);
}

utils::error::Result<void> cmdListApp(repo::OSTreeRepo &repo)
{
    LINGLONG_TRACE("cmd list app");
    std::vector<std::string> refs;
    for (const auto &item : repo.queryLayers(repo::LayerQuery::available().primary())) {
        auto ref = package::Reference::fromPackageInfo(item.info);
        if (!ref.has_value()) {
            continue;
        }
        refs.push_back(ref->toString());
    }
    std::sort(refs.begin(), refs.end());
    auto it = std::unique(refs.begin(), refs.end());
    refs.erase(it, refs.end());
    for (const auto &ref : refs) {
        std::cout << ref << std::endl;
    }
    return LINGLONG_OK;
}

utils::error::Result<void> cmdRemoveApp(repo::OSTreeRepo &repo,
                                        std::vector<std::string> refs,
                                        bool prune)
{
    for (const auto &ref : refs) {
        auto r = package::Reference::parse(ref);
        if (!r.has_value()) {
            std::cerr << ref << ": " << r.error().message() << std::endl;
            continue;
        }
        // Interrupted installs and removals may have no Ready modules.
        auto items = repo.queryLayers(repo::LayerQuery::all().reference(*r));
        if (!items.empty()) {
            auto v = repo.remove(items);
            if (!v.has_value()) {
                std::cerr << ref << ": " << v.error().message() << std::endl;
            }
        }
    }
    if (prune) {
        auto v = repo.cleanOrphans();
        if (!v.has_value()) {
            std::cerr << v.error().message();
        }
    }
    return LINGLONG_OK;
}

Builder::Builder(std::optional<api::types::v1::BuilderProject> project,
                 std::filesystem::path projectDir,
                 repo::OSTreeRepo &repo,
                 runtime::ContainerBuilder &containerBuilder,
                 const api::types::v1::BuilderConfig &cfg)
    : repo(repo)
    , directories(std::move(projectDir))
    , project(project)
    , containerBuilder(containerBuilder)
    , cfg(cfg)
    , buildContext(repo)
{
    LogD("builder working dir: {}", directories.project());
}

auto Builder::getConfig() const noexcept -> api::types::v1::BuilderConfig
{
    return this->cfg;
}

void Builder::setConfig(const api::types::v1::BuilderConfig &cfg) noexcept
{
    if (this->cfg.repo != cfg.repo) {
        LogE("update ostree repo path of builder is not supported.");
        std::abort();
    }

    this->cfg = cfg;
}

auto Builder::lockProject() noexcept -> utils::error::Result<void>
{
    LINGLONG_TRACE("lock builder project operation");

    if (projectMutex) {
        return LINGLONG_OK;
    }

    auto lock = directories.lockProject();
    if (!lock) {
        return LINGLONG_ERR(lock);
    }

    std::optional<utils::filelock::FileLock> yamlLock;
    if (!projectYamlFile.empty()) {
        std::error_code ec;
        const auto projectDirectory = std::filesystem::canonical(directories.project(), ec);
        if (ec) {
            return LINGLONG_ERR("failed to resolve project directory: " + ec.message());
        }

        const auto manifest = std::filesystem::path(projectYamlFile);
        const auto parent =
          manifest.has_parent_path() ? manifest.parent_path() : std::filesystem::path(".");
        const auto yamlDirectory = std::filesystem::canonical(parent, ec);
        if (ec) {
            return LINGLONG_ERR("failed to resolve project YAML directory: " + ec.message());
        }

        if (yamlDirectory != projectDirectory) {
            auto acquired = BuilderDirectoryLayout(yamlDirectory).lockProject();
            if (!acquired) {
                return LINGLONG_ERR(acquired);
            }
            yamlLock.emplace(std::move(*acquired));
        }
    }

    // Publish ownership only after every required lock has been acquired.
    projectMutex.emplace(std::move(*lock));
    projectYamlMutex = std::move(yamlLock);
    return LINGLONG_OK;
}

std::filesystem::path Builder::builderHelperPath() const
{
    return LINGLONG_BUILDER_HELPER;
}

utils::error::Result<void> Builder::buildStagePrepare() noexcept
{
    LINGLONG_TRACE("build prepare");

    if (buildOptions.locked && buildOptions.skipFetchSource) {
        return LINGLONG_ERR("--locked cannot be combined with --skip-fetch-source");
    }

    projectLock.reset();
    pendingSources.reset();

    const auto path = projectLockPath(projectYamlFile);
    std::error_code ec;
    const bool exists = std::filesystem::exists(path, ec);
    if (ec) {
        return LINGLONG_ERR("failed to check project lock file: " + ec.message());
    }

    if (exists) {
        auto loaded = readProjectLock(path);
        if (!loaded) {
            return LINGLONG_ERR(loaded);
        }
        projectLock = std::move(*loaded);
    } else if (buildOptions.locked) {
        return LINGLONG_ERR(path.string() + " does not exist; run ll-builder generate-lockfile");
    }

    uid = getuid();
    gid = getgid();

    auto ref = currentReference(this->project.value());
    if (!ref) {
        return LINGLONG_ERR("invalid project info", ref);
    }
    projectRef = std::move(ref).value();

    if (!utils::isValidXdgDesktopPortalId(projectRef->id)) {
        LogW("This app id does not follow the reverse domain name notation convention. "
             "See https://wikipedia.org/wiki/Reverse_domain_name_notation");
    }

    if (this->project->package.kind == "app") {
        if (project->command.value_or(std::vector<std::string>{}).empty()) {
            return LINGLONG_ERR("command field is required, please specify!");
        }
        installPrefix = "/opt/apps/" + this->project->package.id + "/files";
    } else if (this->project->package.kind == "runtime") {
        installPrefix = "/runtime";
    } else if (this->project->package.kind == "extension") {
        installPrefix = "/opt/extensions/" + this->project->package.id;
    }

    if (!QFileInfo::exists(QString::fromStdString(builderHelperPath().string()))) {
        return LINGLONG_ERR("builder helper doesn't exists");
    }

    if (!checkDeprecatedInstallFile()) {
        return LINGLONG_ERR("$appid.install is deprecated, please use modules instead. see "
                            "https://linyaps.org.cn/guide/building/modules.html");
    }

    printBasicInfo();

    printRepo();

    auto ensured = directories.ensureRoot();
    if (!ensured) {
        return LINGLONG_ERR(ensured);
    }

    return LINGLONG_OK;
}

utils::error::Result<void> Builder::buildStageFetchSource() noexcept
{
    LINGLONG_TRACE("build stage fetch source");

    if (this->buildOptions.skipFetchSource) {
        LogW("using existing sources without source lock verification");
        return LINGLONG_OK;
    }

    utils::error::Result<ProjectSourcePlan> plan;
    if (this->buildOptions.locked) {
        // buildStagePrepare() requires and loads the lock for locked builds.
        assert(projectLock.has_value());
        plan = verifyProjectLockSources(this->project->sources, *projectLock);
    } else {
        plan = resolveProjectLockSources(this->project->sources, projectLock);
    }
    if (!plan) {
        return LINGLONG_ERR(plan);
    }

    printMessage("[Processing Sources]");
    printMessage(QString("%1%2%3%4")
                   .arg("Name", -20) // NOLINT
                   .arg("Type", -15) // NOLINT
                   .arg("Url", -75)  // NOLINT
                   .arg("Status")
                   .toStdString(),
                 2);

    auto reset = directories.resetSources();
    if (!reset) {
        return LINGLONG_ERR(reset);
    }

    auto entries = fetchProjectSources(*plan,
                                       sourceCachePath(),
                                       directories.sources(),
                                       this->buildOptions.offline,
                                       printSourceFetchStatus);
    if (!entries) {
        return LINGLONG_ERR(entries);
    }

    if (!this->buildOptions.locked && plan->changed) {
        pendingSources = std::move(*entries);
    }

    return LINGLONG_OK;
}

utils::error::Result<void> Builder::processProjectLock(ProjectLockMode mode) noexcept
{
    LINGLONG_TRACE("process project lock");

    auto locked = lockProject();
    if (!locked) {
        return LINGLONG_ERR(locked);
    }

    projectLock.reset();
    pendingSources.reset();

    const auto path = projectLockPath(projectYamlFile);
    std::error_code ec;
    const bool exists = std::filesystem::exists(path, ec);
    if (ec) {
        return LINGLONG_ERR("failed to check project lock file: " + ec.message());
    }

    if (mode == ProjectLockMode::Generate && exists) {
        return LINGLONG_ERR(path.string() + " already exists; run ll-builder update-lockfile");
    }
    if (mode == ProjectLockMode::Update && !exists) {
        return LINGLONG_ERR(path.string() + " does not exist; run ll-builder generate-lockfile");
    }

    auto plan = resolveProjectLockSources(this->project->sources, projectLock);
    if (!plan) {
        return LINGLONG_ERR(plan);
    }

    const auto cache = sourceCachePath();
    SourceCacheLayout cacheLayout(cache);
    auto ensured = cacheLayout.ensure();
    if (!ensured) {
        return LINGLONG_ERR(ensured);
    }

    auto temporaryDestination =
      utils::TemporaryDirectory::create("fetch-", cacheLayout.temporary());
    if (!temporaryDestination) {
        return LINGLONG_ERR(temporaryDestination);
    }

    auto entries = fetchProjectSources(*plan, cache, temporaryDestination->path(), false);
    if (!entries) {
        return LINGLONG_ERR(entries);
    }

    if (plan->changed) {
        pendingSources = std::move(*entries);
    }

    return buildStagePullDependency();
}

auto Builder::sourceCachePath() const -> std::filesystem::path
{
    if (const auto *cacheEnv = std::getenv("LINGLONG_FETCH_CACHE");
        cacheEnv && cacheEnv[0] != '\0') {
        return std::filesystem::path(cacheEnv);
    }
    return directories.cache();
}

utils::error::Result<package::Reference>
Builder::ensureUtils(const std::string &id, const package::Architecture &arch) noexcept
{
    LINGLONG_TRACE("ensureUtils");

    auto fuzzyRef = package::FuzzyReference::create(std::nullopt, id, std::nullopt, arch);
    if (!fuzzyRef) {
        return LINGLONG_ERR(fuzzyRef);
    }

    auto ref = detail::pullDependency(*fuzzyRef, this->repo);
    if (!ref) {
        return LINGLONG_ERR("failed to get utils " + id, ref);
    }

    if (id == builderUtilsID) {
        auto minimumVersion = package::Version::parse(minimumBuilderUtilsVersion);
        if (!minimumVersion) {
            return LINGLONG_ERR(fmt::format("failed to parse minimum builder-utils version {}",
                                            minimumBuilderUtilsVersion),
                                minimumVersion);
        }
        if (ref->version < *minimumVersion) {
            return LINGLONG_ERR(
              fmt::format("builder-utils {} is too old; version {} or newer is required",
                          ref->version.toString(),
                          minimumBuilderUtilsVersion));
        }
    }

    auto layerItem = this->repo.getLayerItem(*ref);
    if (!layerItem) {
        return LINGLONG_ERR("failed to get layer item of " + ref->toString());
    }
    const auto &info = layerItem->info;

    // The UAB header comes from the target architecture, but the export script runs on
    // the host. This assumes the same builder-utils version is built for both architectures
    // and its dependencies are available on the host.
    auto baseFuzzy = package::FuzzyReference::parse(info.base);
    if (!baseFuzzy) {
        return LINGLONG_ERR("invalid base reference " + info.base, baseFuzzy);
    }
    auto baseRef = detail::pullDependency(*baseFuzzy, this->repo);
    if (!baseRef) {
        return LINGLONG_ERR("base not exist: " + info.base, baseRef);
    }

    if (info.runtime) {
        auto runtimeFuzzy = package::FuzzyReference::parse(info.runtime.value());
        if (!runtimeFuzzy) {
            return LINGLONG_ERR("invalid runtime reference " + info.runtime.value(), runtimeFuzzy);
        }
        auto runtimeRef = detail::pullDependency(*runtimeFuzzy, this->repo);
        if (!runtimeRef) {
            return LINGLONG_ERR("runtime not exist: " + info.runtime.value(), runtimeRef);
        }
    }

    return ref;
}

utils::error::Result<void> Builder::buildStagePullDependency() noexcept
{
    LINGLONG_TRACE("build stage pull dependency");

    assert(!buildOptions.locked || projectLock.has_value());
    auto plan =
      planProjectDependencies(project->base, project->runtime, projectLock, buildOptions.locked);
    if (!plan) {
        return LINGLONG_ERR(plan);
    }

    printMessage("[Processing Dependency]");
    printMessage(QString("%1%2%3%4")
                   .arg("Package", -35) // NOLINT
                   .arg("Version", -15) // NOLINT
                   .arg("Module", -15)  // NOLINT
                   .arg("Status")
                   .toStdString(),
                 2);

    std::optional<package::FuzzyReference> runtimeBase;
    std::optional<package::Reference> runtimeRef;
    if (plan->runtime) {
        auto fetched = fetchProjectDependency(*plan->runtime);
        if (!fetched) {
            return LINGLONG_ERR(fetched);
        }

        runtimeRef = std::move(*fetched);
        auto runtimeItem = repo.getLayerItem(*runtimeRef);
        if (!runtimeItem) {
            return LINGLONG_ERR("failed to get runtime information", runtimeItem);
        }

        auto requiredBase = package::FuzzyReference::parse(runtimeItem->info.base);
        if (!requiredBase) {
            return LINGLONG_ERR("failed to parse base required by runtime", requiredBase);
        }
        runtimeBase = std::move(*requiredBase);

        if (!plan->base) {
            // Preserve the runtime's base declaration, including any explicit architecture.
            const auto &baseDeclaration = runtimeItem->info.base;
            auto oldBase = projectLock ? lockedDependency(*projectLock, "base") : std::nullopt;
            if (oldBase && oldBase->requested == baseDeclaration) {
                plan->base = LockedDependencyRequest{ std::move(*oldBase) };
            } else {
                if (buildOptions.locked) {
                    return LINGLONG_ERR("base differs from linglong.lock; run ll-builder "
                                        "update-lockfile");
                }

                plan->base = ResolveDependencyRequest{ baseDeclaration, "base" };
                plan->changed = true;
            }
        }
    }

    assert(plan->base.has_value());
    auto baseRef = fetchProjectDependency(*plan->base);
    if (!baseRef) {
        return LINGLONG_ERR(baseRef);
    }

    if (runtimeBase) {
        if (!repo::matchesRequirement(*baseRef, *runtimeBase)) {
            return LINGLONG_ERR(
              fmt::format("base is not compatible with runtime. \n - Current base: {}\n - "
                          "Current runtime: {}\n - base required by runtime: {}",
                          baseRef->toString(),
                          runtimeRef->toString(),
                          repo::describeRequirement(*runtimeBase)));
        }
    }

    auto finished = finishProjectLockDependencies(*plan, *baseRef, runtimeRef);
    if (!finished) {
        return LINGLONG_ERR(finished);
    }

    return LINGLONG_OK;
}

auto Builder::fetchProjectDependency(const DependencyFetchRequest &request) noexcept
  -> utils::error::Result<package::Reference>
{
    LINGLONG_TRACE("fetch project dependency");

    if (const auto *lockedRequest = std::get_if<LockedDependencyRequest>(&request)) {
        const auto &lockedEntry = lockedRequest->entry;
        auto reference = lockedDependencyReference(lockedEntry);
        if (!reference) {
            return LINGLONG_ERR("invalid locked dependency reference", reference);
        }

        std::optional<repo::ModuleSources> sources;
        auto modules = lockedEntry.resolved.modules;
        repo::orderModules(modules);
        for (const auto &module : modules) {
            auto fetched = ensureDependencyModule(*reference, module, sources);
            if (!fetched) {
                printDependencyStatus(*reference, module, "failed");
                return LINGLONG_ERR(fetched);
            }
            printDependencyStatus(*reference, module, "complete");
        }
        return *reference;
    }

    return fetchResolvedProjectDependency(std::get<ResolveDependencyRequest>(request));
}

auto Builder::fetchResolvedProjectDependency(const ResolveDependencyRequest &request) noexcept
  -> utils::error::Result<package::Reference>
{
    LINGLONG_TRACE("resolve and fetch dependency " + request.requested);

    auto fuzzyRef = package::FuzzyReference::parse(request.requested);
    if (!fuzzyRef) {
        return LINGLONG_ERR("invalid dependency reference " + request.requested, fuzzyRef);
    }

    // Shared locks resolve omitted architectures in the build environment.
    auto ref = detail::clearDependency(*fuzzyRef, repo, !buildOptions.skipPullDepend);
    if (!ref) {
        return LINGLONG_ERR(ref);
    }

    auto &[remote, localRef, sources] = *ref;
    auto reference = remote ? remote->reference : *localRef;

    auto binary = ensureDependencyModule(reference, "binary", sources);
    if (!binary && localRef && *localRef != reference) {
        LogW("failed to fetch binary module of {}, use local version {}: {}",
             reference.toString(),
             localRef->toString(),
             binary.error().message());
        reference = *localRef;
        remote.reset();
        sources.reset();
        binary = ensureDependencyModule(reference, "binary", sources);
    }
    if (!binary) {
        printDependencyStatus(reference, "binary", "failed");
        return LINGLONG_ERR(binary);
    }
    printDependencyStatus(reference, "binary", "complete");

    auto develop = ensureDependencyModule(reference, "develop", sources);
    if (!develop && !buildOptions.skipPullDepend) {
        LogW("failed to fetch develop module of {}: {}",
             reference.toString(),
             develop.error().message());
    }
    printDependencyStatus(reference, "develop", develop ? "complete" : "missing");
    return reference;
}

auto Builder::ensureDependencyModule(const package::Reference &reference,
                                     const std::string &module,
                                     std::optional<repo::ModuleSources> &sources) noexcept
  -> utils::error::Result<void>
{
    LINGLONG_TRACE("ensure dependency module " + reference.toString() + "/" + module);

    if (repo.getLayerDir(reference, module)) {
        return LINGLONG_OK;
    }

    if (buildOptions.skipPullDepend) {
        return LINGLONG_ERR("dependency is unavailable locally: " + reference.toString() + "/"
                            + module);
    }

    if (!repo::isPrimaryModule(module)) {
        auto primary = repo.checkExtraModuleInstall(reference);
        if (!primary) {
            return LINGLONG_ERR(primary);
        }
    }

    if (!sources) {
        auto candidates = repo.matchRemoteReferenceByPriority(reference);
        if (!candidates) {
            return LINGLONG_ERR("failed to find dependency remotely: " + reference.toString(),
                                candidates);
        }
        sources =
          candidates->getReferenceSources(reference, candidates->getReferenceModules(reference));
    }

    auto source = sources->find(module);
    if (module == "binary" || module == "runtime") {
        source = sources->find("binary");
        if (source == sources->end()) {
            source = sources->find("runtime");
        }
    }
    if (source == sources->end()) {
        return LINGLONG_ERR("dependency module is unavailable in the selected priority group: "
                            + reference.toString() + "/" + module);
    }

    const package::ReferenceWithRepo remote{ source->second, reference };
    auto pulled = detail::pullResolvedRef(remote, repo, source->first);
    if (!pulled) {
        return LINGLONG_ERR(pulled);
    }

    if (!repo.getLayerDir(reference, module)) {
        return LINGLONG_ERR("dependency module is unavailable: " + reference.toString() + "/"
                            + module);
    }
    return LINGLONG_OK;
}

auto Builder::recordProjectDependency(const DependencyFetchRequest &request,
                                      const package::Reference &reference) noexcept
  -> utils::error::Result<LockedDependency>
{
    LINGLONG_TRACE("record locked dependency");

    if (const auto *lockedRequest = std::get_if<LockedDependencyRequest>(&request)) {
        return lockedRequest->entry;
    }

    const auto &resolved = std::get<ResolveDependencyRequest>(request);
    auto fuzzy = package::FuzzyReference::parse(resolved.requested);
    if (!fuzzy) {
        return LINGLONG_ERR(fuzzy);
    }
    if (!repo::matchesRequirement(reference, *fuzzy)) {
        return LINGLONG_ERR("resolved dependency does not match its declaration");
    }

    fuzzy->channel = reference.channel;
    fuzzy->id = reference.id;
    fuzzy->version = reference.version.toString();

    LockedDependency locked;
    locked.requested = resolved.requested;
    locked.type = resolved.type;
    locked.resolved.reference = fuzzy->toString();
    locked.resolved.modules = repo.getModuleList(reference);

    std::sort(locked.resolved.modules.begin(), locked.resolved.modules.end());
    locked.resolved.modules.erase(
      std::unique(locked.resolved.modules.begin(), locked.resolved.modules.end()),
      locked.resolved.modules.end());

    if (locked.resolved.modules.empty()) {
        return LINGLONG_ERR("dependency has no available modules: " + reference.toString());
    }

    return locked;
}

auto Builder::finishProjectLockDependencies(
  const ProjectDependencyPlan &plan,
  const package::Reference &base,
  const std::optional<package::Reference> &runtime) noexcept -> utils::error::Result<void>
{
    LINGLONG_TRACE("finish project dependency lock");

    if (!plan.changed && !pendingSources) {
        return LINGLONG_OK;
    }

    assert(plan.base.has_value());
    auto baseEntry = recordProjectDependency(*plan.base, base);
    if (!baseEntry) {
        return LINGLONG_ERR(baseEntry);
    }

    std::optional<LockedDependency> runtimeEntry;
    if (runtime) {
        assert(plan.runtime.has_value());
        auto recorded = recordProjectDependency(*plan.runtime, *runtime);
        if (!recorded) {
            return LINGLONG_ERR(recorded);
        }
        runtimeEntry = std::move(*recorded);
    }

    std::vector<api::types::v1::BuilderSourceLockEntry> sources;
    if (pendingSources) {
        sources = *pendingSources;
    } else if (projectLock) {
        sources = projectLock->sources;
    }

    auto complete =
      completeProjectLock(std::move(sources), std::move(*baseEntry), std::move(runtimeEntry));
    auto written = writeCompleteProjectLock(projectYamlFile, complete);
    if (!written) {
        return LINGLONG_ERR("failed to write complete project lock", written);
    }

    projectLock = std::move(complete);
    pendingSources.reset();
    return LINGLONG_OK;
}

std::unique_ptr<utils::OverlayFS>
Builder::makeOverlay(const std::vector<std::filesystem::path> &lowerdirs,
                     const std::filesystem::path &overlayDir) noexcept
{
    const auto upperdir = overlayDir / "upperdir";
    const auto workdir = overlayDir / "workdir";
    const auto merged = overlayDir / "merged";

    for (const auto &dir : { upperdir, workdir, merged }) {
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        if (ec) {
            LogE("failed to create overlay directory {}: {}", dir.string(), ec.message());
            return nullptr;
        }
    }

    std::unique_ptr<utils::OverlayFS> overlay =
      std::make_unique<utils::OverlayFS>(lowerdirs,
                                         upperdir,
                                         workdir,
                                         merged,
                                         utils::OverlayMode::FUSE);
    if (!overlay->mount()) {
        return nullptr;
    }

    return overlay;
}

// when using overlayfs, remove /etc/localtime and allow the container(box for now) to create the
// correct mount point
void Builder::fixLocaltimeInOverlay(std::unique_ptr<utils::OverlayFS> &baseOverlay)
{
    std::filesystem::path base{ baseOverlay->mergedDirPath() };
    std::vector<std::string> remove{
        "etc/localtime",
        "etc/resolv.conf",
    };

    for (const auto &r : remove) {
        std::error_code ec;
        auto target = base / r;
        if (std::filesystem::exists(target, ec)) {
            std::filesystem::remove(target, ec);
            if (ec) {
                LogW("failed to remove {}: {}", target.c_str(), ec.message().c_str());
            }
        }
    }
}

utils::error::Result<void> Builder::processBuildDepends() noexcept
{
    LINGLONG_TRACE("process build depends");

    // processing buildext.apt.buildDepends
    auto res = generateBuildDependsScript();
    if (!res) {
        return LINGLONG_ERR("failed to generate build depends script", res);
    }
    if (!*res) {
        return LINGLONG_OK;
    }

    printMessage("[Processing buildext.apt.buildDepends]");

    runtime::BuilderContainerOptions options{
        .common =
          runtime::CommonContainerOptions{
            .containerCachePath = directories.cache(),
            .extraMounts =
              std::vector<ocppi::runtime::config::types::Mount>{
                ocppi::runtime::config::types::Mount{
                  .destination = directories.containerProject.string(),
                  .options = { { "rbind", "ro" } },
                  .source = directories.project(),
                  .type = "bind",
                },
              },
          },
        .basePath = baseOverlay->mergedDirPath(),
    };
    if (runtimeOverlay) {
        options.runtimePath = runtimeOverlay->mergedDirPath();
    }

    auto container = this->containerBuilder.createBuildContainer(this->buildContext, options);
    if (!container) {
        return LINGLONG_ERR(container);
    }

    auto process = ocppi::runtime::config::types::Process{};
    process.args = { "/bin/bash", directories.containerBuildExtScript.string() };
    process.cwd = directories.containerProject.string();
    process.noNewPrivileges = true;

    ocppi::runtime::RunOption opt{};
    auto result = (*container)->run(process, opt);
    if (!result) {
        return LINGLONG_ERR("failed to process buildext.apt.buildDepends", result);
    }

    return LINGLONG_OK;
}

utils::error::Result<void> Builder::buildStagePreBuild() noexcept
{
    LINGLONG_TRACE("build stage pre build");

    auto resetOutput = directories.resetOutput();
    if (!resetOutput) {
        return LINGLONG_ERR(resetOutput);
    }
    LogD("create develop output success");

    assert(projectLock.has_value());
    auto res = buildContext.resolve(this->project.value(), directories.buildOutput(), *projectLock);
    if (!res) {
        return LINGLONG_ERR(res);
    }

    auto baseLayerPath = buildContext.getBaseLayerPaths();
    if (!baseLayerPath) {
        return LINGLONG_ERR(baseLayerPath);
    }

    std::optional<std::vector<std::filesystem::path>> runtimeLayerPath;
    if (buildContext.hasRuntime()) {
        auto resolved = buildContext.getRuntimeLayerPaths();
        if (!resolved) {
            return LINGLONG_ERR(resolved);
        }
        runtimeLayerPath = std::move(*resolved);
    }

    auto state = projectLockDependencyState(*projectLock);
    if (!state) {
        return LINGLONG_ERR("failed to get project lock dependencies", state);
    }

    baseOverlay.reset();
    runtimeOverlay.reset();
    auto prepared = detail::prepareBuildOverlays(directories, *state, runtimeLayerPath.has_value());
    if (!prepared) {
        return LINGLONG_ERR(prepared);
    }
    LogD("build overlays: {}", *prepared ? "reusing existing state" : "reset for dependencies");

    baseOverlay = makeOverlay(*baseLayerPath, directories.buildBaseOverlay());
    if (!baseOverlay) {
        return LINGLONG_ERR("failed to mount build base overlayfs");
    }
    fixLocaltimeInOverlay(baseOverlay);

    if (runtimeLayerPath) {
        runtimeOverlay = makeOverlay(*runtimeLayerPath, directories.buildRuntimeOverlay());
        if (!runtimeOverlay) {
            return LINGLONG_ERR("failed to mount build runtime overlayfs");
        }
    }

    res = processBuildDepends();
    if (!res) {
        return LINGLONG_ERR("failed to process buildext", res);
    }

    return LINGLONG_OK;
}

utils::error::Result<bool> Builder::buildStageBuild(std::vector<std::string> args) noexcept
{
    LINGLONG_TRACE("build stage build");

    if (this->buildOptions.skipRunContainer) {
        return false;
    }

    utils::error::Result<void> res;
    if (!(res = buildStagePreBuild())) {
        return LINGLONG_ERR("stage pre build failed", res);
    }

    // Set current pgid as foreground process group. If
    // someone takes the foreground process group and dies,
    // We may catch SIGTTIN/SIGTTOU signal
    takeTerminalForeground();

    res = generateEntryScript();
    if (!res) {
        return LINGLONG_ERR("failed to generate entry script", res);
    }

    runtime::BuilderContainerOptions containerOptions{
        .common =
          runtime::CommonContainerOptions{
            .containerCachePath = directories.cache(),
            .extraMounts = std::vector<ocppi::runtime::config::types::Mount>{
              ocppi::runtime::config::types::Mount{
                .destination = directories.containerProject.string(),
                .options = { { "rbind", "rw" } },
                .source = directories.project(),
                .type = "bind",
              },
              ocppi::runtime::config::types::Mount{ .destination = builderHelperPath(),
                                                    .options = { { "rbind", "ro" } },
                                                    .source = builderHelperPath(),
                                                    .type = "bind" },
            },
          },
        .basePath = baseOverlay->mergedDirPath(),
        .isolateNetWork = this->buildOptions.isolateNetWork,
        .masks = {
            directories.containerOutput.string(),
            directories.containerOverlays.string(),
        },
        .startContainerHooks = std::vector<ocppi::runtime::config::types::Hook>{
            ocppi::runtime::config::types::Hook{ .path = "/sbin/ldconfig" },
        },
    };
    if (runtimeOverlay) {
        containerOptions.runtimePath = runtimeOverlay->mergedDirPath();
    }

    auto container =
      this->containerBuilder.createBuildContainer(this->buildContext, containerOptions);
    if (!container) {
        return LINGLONG_ERR(container);
    }
    LogD("create container success");

    auto process = ocppi::runtime::config::types::Process{};
    process.args = std::move(args);
    process.cwd = directories.containerProject.string();
    process.env = { {
      "PREFIX=" + installPrefix,
      // During the build stage, we use overlayfs where /etc/ld.so.cache is safe
      // to serve as the dynamic library cache. This allows direct invocation of
      // ldconfig without the -C option.
      //
      // Note: LINGLONG_LD_SO_CACHE is retained here solely for backward compatibility.
      "LINGLONG_LD_SO_CACHE=/etc/ld.so.cache",
      "TRIPLET=" + package::Architecture::currentCPUArchitecture().getTriplet(),
    } };
    process.noNewPrivileges = true;

    printMessage("[Start Build]");
    ocppi::runtime::RunOption opt{};
    auto result = (*container)->run(process, opt);
    if (!result) {
        return LINGLONG_ERR(result);
    }
    LogD("run container success");

    return true;
}

utils::error::Result<void> Builder::buildStagePreCommit() noexcept
{
    LINGLONG_TRACE("build stage pre commit");

    auto &project = *this->project;

    // processing buildext.apt.depends
    auto res = generateDependsScript();
    if (!res) {
        return LINGLONG_ERR("failed to generate depends script", res);
    }
    if (!*res) {
        return LINGLONG_OK;
    }

    takeTerminalForeground();

    // clean prepare overlay
    baseOverlay.reset();
    runtimeOverlay.reset();
    auto baseReset = directories.resetOverlay(directories.prepareBaseOverlay());
    if (!baseReset) {
        return LINGLONG_ERR(baseReset);
    }
    auto runtimeReset = directories.resetOverlay(directories.prepareRuntimeOverlay());
    if (!runtimeReset) {
        return LINGLONG_ERR(runtimeReset);
    }

    // prepare overlay
    auto baseLayerPath = buildContext.getBaseLayerPaths();
    if (!baseLayerPath) {
        return LINGLONG_ERR(baseLayerPath);
    }
    baseOverlay = makeOverlay(*baseLayerPath, directories.prepareBaseOverlay());
    if (!baseOverlay) {
        return LINGLONG_ERR("failed to mount prepare base overlayfs");
    }
    fixLocaltimeInOverlay(baseOverlay);

    if (buildContext.hasRuntime()) {
        auto runtimeLayerPath = buildContext.getRuntimeLayerPaths();
        if (!runtimeLayerPath) {
            return LINGLONG_ERR(runtimeLayerPath);
        }
        runtimeOverlay = makeOverlay(*runtimeLayerPath, directories.prepareRuntimeOverlay());
        if (!runtimeOverlay) {
            return LINGLONG_ERR("failed to mount prepare runtime overlayfs");
        }
    }

    runtime::BuilderContainerOptions containerOptions{
        .common =
          runtime::CommonContainerOptions{
            .containerCachePath = directories.cache(),
            .extraMounts =
              std::vector<ocppi::runtime::config::types::Mount>{
                ocppi::runtime::config::types::Mount{
                  .destination = directories.containerProject.string(),
                  .options = { { "rbind", "rw" } },
                  .source = directories.project(),
                  .type = "bind",
                },
              },
          },
        .basePath = baseOverlay->mergedDirPath(),
    };
    if (runtimeOverlay) {
        containerOptions.runtimePath = runtimeOverlay->mergedDirPath();
    }

    auto container =
      this->containerBuilder.createBuildContainer(this->buildContext, containerOptions);
    if (!container) {
        return LINGLONG_ERR(container);
    }

    ocppi::runtime::config::types::Process process;
    process.args = { "bash", directories.containerBuildExtScript.string() };
    ocppi::runtime::RunOption opt{};
    auto result = (*container)->run(process, opt);
    if (!result) {
        return LINGLONG_ERR(result);
    }
    LogD("install depends success");

    // merge subdirectory
    // 1. merge base to runtime, Or
    // 2. merge base and runtime to app,
    // base prefix is /usr, and runtime prefix is /runtime
    if (!baseOverlay->upperDirPath()) {
        return LINGLONG_ERR("base overlay missing upperdir");
    }

    const auto baseUpper = *baseOverlay->upperDirPath();
    std::error_code ec;
    const auto baseUpperStatus = std::filesystem::status(baseUpper, ec);
    if (ec) {
        return LINGLONG_ERR(fmt::format("failed to inspect base overlay upperdir {}", baseUpper),
                            ec);
    }
    if (!std::filesystem::is_directory(baseUpperStatus)) {
        return LINGLONG_ERR(fmt::format("base overlay upperdir is not a directory: {}", baseUpper));
    }

    // /usr can remain entirely in the lower layer if no changes were made there.
    const auto baseUsr = baseUpper / "usr";
    const auto hasUsrChanges = std::filesystem::exists(baseUsr, ec);
    if (ec) {
        return LINGLONG_ERR(fmt::format("failed to inspect base overlay directory {}", baseUsr),
                            ec);
    }
    std::vector<std::filesystem::path> src;
    if (hasUsrChanges) {
        src.push_back(baseUsr);
    }
    if (project.package.kind == "app" || project.package.kind == "extension") {
        if (runtimeOverlay) {
            if (!runtimeOverlay->upperDirPath()) {
                return LINGLONG_ERR("runtime overlay missing upperdir");
            }
            src.push_back(*runtimeOverlay->upperDirPath());
        }
    }
    return detail::mergeOutput(src,
                               directories.buildOutput(),
                               { "bin/", "sbin/", "lib/" },
                               { "lib/systemd", "share/systemd" });
}

utils::error::Result<void> Builder::generateAppConf() noexcept
{
    LINGLONG_TRACE("generate application configure");

    auto &project = *this->project;
    if (project.package.kind != "app") {
        return LINGLONG_OK;
    }

    // generate application's configure file
    auto scriptFile = findBuilderScript("app-conf-generator");
    if (!scriptFile) {
        return LINGLONG_ERR(scriptFile);
    }
    auto output = utils::Cmd("bash").exec(
      { "-e", scriptFile->string(), project.package.id, directories.buildOutput().string() });
    if (!output) {
        return LINGLONG_ERR(output);
    }

    return LINGLONG_OK;
}

utils::error::Result<void> Builder::installFiles() noexcept
{
    LINGLONG_TRACE("install files");

    if (!this->project) {
        return LINGLONG_ERR("not a linyaps project");
    }
    auto &project = *this->project;

    auto appIDPrintWidth = project.package.id.size() + 5;
    printMessage("[Install Files]");
    printMessage(fmt::format("{:<{}}{:<15}{:<15}", "Package", appIDPrintWidth, "Version", "Module"),
                 2);
    // 保存全量的develop, runtime需要对旧的ll-builder保持兼容
    if (this->buildOptions.fullDevelop) {
        auto copied =
          utils::copyDirectory(directories.buildOutput(), directories.module("develop") / "files");
        if (!copied) {
            return LINGLONG_ERR("failed to copy develop module files", copied);
        }
    }

    std::vector<api::types::v1::BuilderProjectModules> projectModules;
    auto hasDevelop = false;
    auto hasBinary = false;
    if (project.modules.has_value()) {
        for (const auto &module : *project.modules) {
            if (module.name == "develop") {
                hasDevelop = true;
            } else if (module.name == "binary") {
                hasBinary = true;
            }
            projectModules.emplace_back(module);
            packageModules.emplace_back(module.name);
        }
    }
    if (!hasDevelop) {
        packageModules.emplace_back("develop");
        // 如果没有develop模块，则添加一个默认的，包含include/**, lib/debug/**, lib/**.a三种匹配
        if (!this->buildOptions.fullDevelop) {
            projectModules.emplace_back(api::types::v1::BuilderProjectModules{
              .files = { "^/include/.+", "^/lib/debug/.+", "^/lib/.+\\.a$" },
              .name = "develop",
            });
        }
    }
    // if binary module doesn't exist, add it as default
    if (!hasBinary) {
        packageModules.emplace_back("binary");
        projectModules.emplace_back(api::types::v1::BuilderProjectModules{
          .files = { "/" },
          .name = "binary",
        });
    }

    for (const auto &module : projectModules) {
        std::unordered_set<std::string> installRules;
        auto moduleDir = directories.module(module.name);
        auto moduleFilesDir = moduleDir / "files";
        std::error_code ec;
        std::filesystem::create_directories(moduleFilesDir, ec);
        if (ec) {
            return LINGLONG_ERR(
              fmt::format("failed to create module directory {}: {}", moduleFilesDir, ec.message())
                .c_str());
        }
        printReplacedText(fmt::format("{:<{}}{:<15}{:<15}installing",
                                      project.package.id,
                                      appIDPrintWidth,
                                      project.package.version,
                                      module.name),
                          2);
        LogD("install module {}", module.name);
        for (const auto &file : module.files) {
            installRules.emplace(file);
        }
        auto ret = installModule(directories.buildOutput(), moduleFilesDir, installRules);
        if (!ret.has_value()) {
            return LINGLONG_ERR("install module", ret);
        }

        // save installed files to ${appid}.install
        const auto installRulePath = moduleDir / (project.package.id + ".install");
        std::ofstream configFile(installRulePath, std::ios::out | std::ios::trunc);
        if (!configFile.is_open()) {
            return LINGLONG_ERR(fmt::format("failed to open file {}", installRulePath).c_str());
        }
        for (const auto &installed : *ret) {
            configFile << (std::filesystem::path{ "/" } / installed).string() << '\n';
        }
        configFile.close();
        if (!configFile) {
            return LINGLONG_ERR(fmt::format("failed to write file {}", installRulePath).c_str());
        }
        printReplacedText(fmt::format("{:<{}}{:<15}{:<15}complete",
                                      project.package.id,
                                      appIDPrintWidth,
                                      project.package.version,
                                      module.name),
                          2);
    }

    return LINGLONG_OK;
}

utils::error::Result<void> Builder::generateEntries() noexcept
{
    LINGLONG_TRACE("generate entries");

    printMessage("");

    auto &project = *this->project;
    if (project.package.kind != "app") {
        return LINGLONG_OK;
    }

    LogD("generate entries");
    // TODO: The current whitelist logic is not very flexible.
    // The application configuration file can be exported after configuring it in the build
    // configuration file(linglong.yaml).
    // 仅导出名单中的目录，以避免意外文件影响系统功能
    const std::filesystem::path exportDirConfigPath = LINGLONG_DATA_DIR "/export-dirs.json";
    std::error_code ec;
    const auto exportDirConfigExists = std::filesystem::exists(exportDirConfigPath, ec);
    if (ec) {
        return LINGLONG_ERR(fmt::format("failed to check export config file {}: {}",
                                        exportDirConfigPath,
                                        ec.message()));
    }
    if (!exportDirConfigExists) {
        return LINGLONG_ERR(
          fmt::format("this export config file doesn't exist: {}", exportDirConfigPath));
    }
    auto exportDirConfig =
      linglong::utils::serialize::LoadJSONFile<linglong::api::types::v1::ExportDirs>(
        exportDirConfigPath);
    if (!exportDirConfig) {
        return LINGLONG_ERR(
          fmt::format("failed to load export config file {}", exportDirConfigPath),
          exportDirConfig);
    }

    QDir binaryFiles(QString::fromStdString(directories.module("binary") / "files"));
    QDir binaryEntries(QString::fromStdString(directories.module("binary") / "entries"));

    if (!binaryEntries.mkpath(".")) {
        return LINGLONG_ERR("make path " + binaryEntries.absolutePath().toStdString()
                            + ": failed.");
    }

    if (binaryFiles.exists("share")) {
        if (!binaryEntries.mkpath("share")) {
            return LINGLONG_ERR("mkpath files/share: failed");
        }
    }

    for (const auto &exportPath : exportDirConfig->exportPaths) {
        const auto &path = QString::fromStdString(exportPath);
        if (!binaryFiles.exists(path)) {
            continue;
        }
        // appdata是旧版本的metainfo
        const auto entryPath = path == "share/appdata" ? binaryEntries.filePath("share/metainfo")
                                                       : binaryEntries.absoluteFilePath(path);
        auto copied = utils::copyDirectory(binaryFiles.absoluteFilePath(path).toStdString(),
                                           entryPath.toStdString());
        if (!copied) {
            return LINGLONG_ERR("failed to copy application entries", copied);
        }
    }

    if (binaryFiles.exists("lib/systemd/user")) {
        // 配置放到share/systemd/user或lib/systemd/user对systemd来说基本等价
        // 但玲珑仅将share导出到XDG_DATA_DIR，所以要将lib/systemd/user的内容复制到share/systemd/user
        // 2025-03-24 修订
        // XDG_DATA_DIR的优先级高于/usr/lib/systemd，如果应用意外导出了系统服务文件，例如dbus.service，会导致系统功能异常
        // 现在安装应用时会通过generator脚本将lib/systemd/user下的文件复制到优先级最低的generator.late目录
        // 因此构建时将files/lib/systemd/user的内容复制到entries/lib/systemd/user
        if (!binaryEntries.mkpath("lib/systemd/user")) {
            LogW("mkpath files/lib/systemd/user: failed");
        }

        auto copied =
          utils::copyDirectory(binaryFiles.filePath("lib/systemd/user").toStdString(),
                               binaryEntries.absoluteFilePath("lib/systemd/user").toStdString());
        if (!copied) {
            return LINGLONG_ERR("failed to copy systemd user entries", copied);
        }
    }

    return LINGLONG_OK;
}

utils::error::Result<void> Builder::commitToLocalRepo() noexcept
{
    LINGLONG_TRACE("commit to local repo");

    auto &project = *this->project;
    auto appIDPrintWidth = -project.package.id.size() + -5;

    auto info = api::types::v1::PackageInfoV2{
        .arch = { projectRef->arch.toString() },
        .channel = projectRef->channel,
        .command = project.command,
        .description = project.package.description,
        .id = project.package.id,
        .kind = project.package.kind,
        .name = project.package.name,
        .permissions = project.permissions,
        .runtime = project.runtime,
        .schemaVersion = PACKAGE_INFO_VERSION,
        .version = project.package.version,
    };

    assert(projectLock.has_value());
    const auto base = lockedDependency(*projectLock, "base");
    if (!base) {
        return LINGLONG_ERR("project lock base dependency is missing");
    }
    info.base = base->requested;

    if (info.kind == "extension") {
        info.extImpl = api::types::v1::ExtensionImpl{ .deviceNodes = project.package.deviceNodes,
                                                      .env = project.package.env,
                                                      .libs = project.package.libs };
    }

    std::vector<repo::OSTreeRepo::LayerImport> sources;
    // 推送新的ref到本地仓库
    printMessage("[Commit Contents]");
    printMessage(QString("%1%2%3%4")
                   .arg("Package", appIDPrintWidth) // NOLINT
                   .arg("Version", -15)             // NOLINT
                   .arg("Module", -15)              // NOLINT
                   .arg("Status")
                   .toStdString(),
                 2);
    for (const auto &module : std::as_const(packageModules)) {
        auto moduleOutput = directories.module(module);
        info.packageInfoV2Module = module;
        auto ret = linglong::utils::calculateDirectorySize(moduleOutput);
        if (!ret) {
            return LINGLONG_ERR(ret);
        }
        info.size = static_cast<int64_t>(*ret);

        auto res = utils::writeFile(moduleOutput / "info.json", nlohmann::json(info).dump());
        if (!res) {
            return LINGLONG_ERR(res);
        }

        LogD("copy linglong.yaml to output");

        std::error_code ec;
        if (!std::filesystem::copy_file(this->projectYamlFile,
                                        moduleOutput / "linglong.yaml",
                                        ec)) {
            return LINGLONG_ERR("copy linglong.yaml to output failed", ec);
        }
        LogD("import module to layers");
        printReplacedText(QString("%1%2%3%4")
                            .arg(info.id.c_str(), appIDPrintWidth) // NOLINT
                            .arg(info.version.c_str(), -15)        // NOLINT
                            .arg(module.c_str(), -15)              // NOLINT
                            .arg("committing")
                            .toStdString(),
                          2);
        sources.push_back({ moduleOutput, {} });
    }
    auto prepared = repo.importLayerDirs(sources,
                                         nullptr,
                                         repo::AppVersionPolicy::KeepAll,
                                         /*replaceModuleSet=*/true);
    if (!prepared) {
        return LINGLONG_ERR(prepared);
    }
    for (const auto &module : std::as_const(packageModules)) {
        printReplacedText(QString("%1%2%3%4")
                            .arg(info.id.c_str(), appIDPrintWidth) // NOLINT
                            .arg(info.version.c_str(), -15)        // NOLINT
                            .arg(module.c_str(), -15)              // NOLINT
                            .arg("complete\n")
                            .toStdString(),
                          2);
    }

    auto cleanup = repo.cleanupInactiveLayers(*projectRef);
    if (!cleanup) {
        LogW("failed to clean up inactive layers of {}: {}",
             projectRef->toString(),
             cleanup.error());
    }

    return LINGLONG_OK;
}

utils::error::Result<bool> Builder::buildStageCommit() noexcept
{
    LINGLONG_TRACE("build stage commit");

    if (this->buildOptions.skipCommitOutput) {
        return false;
    }

    utils::error::Result<void> res;
    if (!(res = buildStagePreCommit())) {
        return LINGLONG_ERR("stage pre commit failed", res);
    }

    if (!(res = generateAppConf())) {
        return LINGLONG_ERR("failed to generate app conf", res);
    }

    if (!(res = installFiles())) {
        return LINGLONG_ERR("failed to install files", res);
    }

    if (!(res = generateEntries())) {
        return LINGLONG_ERR("failed to generate entries", res);
    }

    if (!(res = commitToLocalRepo())) {
        return LINGLONG_ERR("failed to commit to local repo", res);
    }

    return true;
}

utils::error::Result<void> Builder::build(std::vector<std::string> args) noexcept
{
    LINGLONG_TRACE(fmt::format("build project {}", directories.project() / "linglong.yaml"));

    auto locked = lockProject();
    if (!locked) {
        return LINGLONG_ERR(locked);
    }

    auto &project = *this->project;
    if (args.empty()) {
        args.push_back(directories.containerEntryScript.string());
    }

    utils::error::Result<void> res;
    if (!(res = buildStagePrepare())) {
        return LINGLONG_ERR("stage prepare error", res);
    }

    if (!(res = buildStageFetchSource())) {
        return LINGLONG_ERR("stage fetch source error", res);
    }

    if (!(res = buildStagePullDependency())) {
        return LINGLONG_ERR("stage pull dependency error", res);
    }

    utils::error::Result<bool> success;
    if (!(success = buildStageBuild(std::move(args)))) {
        return LINGLONG_ERR("stage build error", success);
    }
    // skip build stage means skip all following stage
    if (!*success) {
        return LINGLONG_OK;
    }

    if (!(success = buildStageCommit())) {
        return LINGLONG_ERR("stage commit error", success);
    }
    // skip commit stage
    if (!*success) {
        return LINGLONG_OK;
    }

    if (!(res = runtimeCheck())) {
        return LINGLONG_ERR("stage runtime check error", res);
    }

    printMessage("Successfully build " + project.package.id);

    return LINGLONG_OK;
}

utils::error::Result<void> Builder::exportUAB(const ExportOption &option,
                                              const std::filesystem::path &outputFile)
{
    LINGLONG_TRACE("export uab file");

    auto bundleFormat = package::parseBundleFormat(option.bundleFormat.empty()
                                                     ? std::string_view{ "erofs" }
                                                     : std::string_view{ option.bundleFormat });
    if (!bundleFormat) {
        return LINGLONG_ERR(bundleFormat);
    }

    auto locked = lockProject();
    if (!locked) {
        return LINGLONG_ERR(locked);
    }

    auto exportWorkingDir = directories.project() / ".uabBuild";
    auto res = utils::ensureDirectory(exportWorkingDir);
    if (!res) {
        return LINGLONG_ERR("failed to ensure export working directory", res);
    }
    auto removeWorkingDir = utils::finally::finally([&exportWorkingDir]() {
        std::error_code ec;
        auto *env = ::getenv("LINGLONG_UAB_DEBUG");
        if (env != nullptr) {
            uuid_t uuid;
            uuid_generate_random(uuid);
            auto randomName = fmt::format("{}-{}", exportWorkingDir, fmt::join(uuid, ""));
            std::filesystem::rename(exportWorkingDir, randomName, ec);
            if (!ec) {
                return;
            }

            LogW("couldn't rename export working directory {} to {}", exportWorkingDir, randomName);
        }

        std::filesystem::remove_all(exportWorkingDir, ec);
        if (ec) {
            LogE("couldn't remove export working directory, please remove it manually.");
        }
    });

    auto exportOpts = option;
    if (exportOpts.compressor.empty()) {
        LogI("Compressor not specified, defaulting to lz4 for UAB export.");
        exportOpts.compressor = "lz4";
    }
    if (exportOpts.modules.empty()) {
        exportOpts.modules.emplace_back("binary");
    }

    auto curRef = [this, &exportOpts]() -> utils::error::Result<package::Reference> {
        LINGLONG_TRACE("get export reference");

        if (!exportOpts.ref.empty()) {
            auto fuzzyRef = package::FuzzyReference::parse(exportOpts.ref);
            if (!fuzzyRef) {
                return LINGLONG_ERR("fuzzy ref", fuzzyRef);
            }

            auto targetRef = detail::resolveExportReference(this->repo, *fuzzyRef);
            if (!targetRef) {
                return LINGLONG_ERR("clear ref", targetRef);
            }
            return targetRef;
        }

        if (!this->project) {
            return LINGLONG_ERR("not under project and --ref is not specified");
        }
        return currentReference(*this->project);
    }();
    if (!curRef) {
        return LINGLONG_ERR(curRef);
    }

    package::UABPackager packager(exportWorkingDir);
    packager.setCompressor(exportOpts.compressor);
    packager.setCompressionLevel(exportOpts.compressionLevel);
    packager.setBundleFormat(*bundleFormat);

    // Only the architecture-matched UAB header is needed by either mode. Exec mode generates its
    // own loader, and neither mode embeds ll-box.
    auto utilsRef = ensureUtils(builderUtilsID, curRef->arch);
    if (utilsRef) {
        LogD("using static files from cn.org.linyaps.builder.utils");
        std::vector<std::string> args{
            "/opt/apps/cn.org.linyaps.builder.utils/files/bin/ll-builder-export",
            "--get-header",
            "/project/.uabBuild/uab-header",
        };

        auto utilsResult = runFromRepo(*utilsRef, args);
        if (utilsResult) {
            std::error_code ec;
            const bool hasHeader = std::filesystem::exists(exportWorkingDir / "uab-header", ec);
            if (hasHeader) {
                packager.setDefaultHeader(exportWorkingDir / "uab-header");
            } else {
                return LINGLONG_ERR(
                  "builder utils did not provide uab-header for target architecture "
                  + curRef->arch.toString());
            }
        } else {
            return LINGLONG_ERR("failed to get UAB utilities for target architecture "
                                  + curRef->arch.toString(),
                                utilsResult);
        }
    } else {
        return LINGLONG_ERR("failed to get builder utils for target architecture "
                              + curRef->arch.toString(),
                            utilsRef);
    }

    // Use packdir from builder-utils matching the host architecture.
    const auto &hostArch = package::Architecture::currentCPUArchitecture();
    if (hostArch != curRef->arch) {
        utilsRef = ensureUtils(builderUtilsID, hostArch);
    }
    if (utilsRef) {
        auto utilsBundler =
          [&utilsRef, &exportOpts, &bundleFormat, this](
            const std::filesystem::path &bundleFile,
            const std::filesystem::path &bundleDir) -> utils::error::Result<void> {
            LINGLONG_TRACE("use utils to bundle file");

            std::error_code ec;
            const auto relativeBundleFile =
              std::filesystem::relative(bundleFile, directories.project(), ec);
            if (ec) {
                return LINGLONG_ERR(fmt::format("failed to get relative path {}", bundleFile), ec);
            }
            const auto relativeBundleDir =
              std::filesystem::relative(bundleDir, directories.project(), ec);
            if (ec) {
                return LINGLONG_ERR(fmt::format("failed to get relative path {}", bundleDir), ec);
            }
            if (common::strings::starts_with(relativeBundleFile.string(), "../")
                || common::strings::starts_with(relativeBundleDir.string(), "../")) {
                return LINGLONG_ERR("file must be in project directory");
            }

            std::vector<std::string> args{
                "/opt/apps/cn.org.linyaps.builder.utils/files/bin/ll-builder-export",
                "--packdir",
                fmt::format("{}:{}",
                            directories.containerProject / relativeBundleDir,
                            directories.containerProject / relativeBundleFile),
                "-z",
                exportOpts.compressor,
                "--bundle-format",
                std::string{ package::bundleFormatToString(*bundleFormat) },
            };
            if (exportOpts.compressionLevel) {
                args.emplace_back("--compression-level");
                args.emplace_back(std::to_string(*exportOpts.compressionLevel));
            }
            return runFromRepo(*utilsRef, args);
        };
        packager.setBundleCB(utilsBundler);
    } else {
        LogW("cn.org.linyaps.builder.utils not found, using system tools");
    }

    std::filesystem::path uabFile;
    if (!outputFile.empty()) {
        if (outputFile.is_absolute()) {
            uabFile = outputFile;
        } else {
            std::error_code ec;
            uabFile = std::filesystem::weakly_canonical(outputFile, ec);
            if (ec) {
                return LINGLONG_ERR(fmt::format("failed to get canonical path {}", outputFile), ec);
            }
        }
    } else {
        uabFile = directories.project() / uabExportFilename(*curRef, exportOpts.mode);
    }

    std::optional<utils::TemporaryDirectory> exportLayerDir;
    if (exportOpts.mode == ExportMode::Exec) {
        if (std::find(exportOpts.modules.cbegin(), exportOpts.modules.cend(), "binary")
            == exportOpts.modules.cend()) {
            return LINGLONG_ERR("binary module is required in UABX mode");
        }

        auto binaryLayerDir = this->repo.getLayerDir(*curRef, "binary");
        if (!binaryLayerDir) {
            return LINGLONG_ERR("binary module is required in UABX mode", binaryLayerDir);
        }

        auto info = binaryLayerDir->info();
        if (!info) {
            return LINGLONG_ERR(info);
        }
        if (info->kind != "app") {
            return LINGLONG_ERR("only app packages can be exported in UABX mode");
        }

        auto layerDir = *binaryLayerDir;
        if (exportOpts.modules.size() > 1) {
            auto merged = repo.createTempMergedModuleDir(*curRef, exportOpts.modules);
            if (!merged) {
                return LINGLONG_ERR("failed to merge modules for UABX export", merged);
            }
            exportLayerDir.emplace(std::move(*merged));
            layerDir = package::LayerDir(exportLayerDir->path());
        }

        if (auto ret = packager.appendLayer(std::move(layerDir)); !ret) {
            return LINGLONG_ERR(ret);
        }
    } else {
        const auto layers = repo.queryLayers(repo::LayerQuery::available().reference(*curRef));
        for (const auto &module : exportOpts.modules) {
            const auto item = repo::isPrimaryModule(module)
              ? repo::findPrimaryModule(layers.begin(), layers.end())
              : std::find_if(layers.begin(), layers.end(), [&](const auto &layer) {
                    return repo::moduleName(layer) == module;
                });
            if (item == layers.end()) {
                return LINGLONG_ERR("failed to query layer " + curRef->toString() + "/" + module);
            }
            auto layerDir = this->repo.getLayerDir(*item);
            if (!layerDir) {
                return LINGLONG_ERR(layerDir);
            }

            if (auto ret = packager.appendLayer(*layerDir); !ret) {
                return LINGLONG_ERR(ret);
            }
        }
    }

    auto packagerMode = package::UABPackagerMode::Distribution;
    if (exportOpts.mode == ExportMode::Exec) {
        if (!exportOpts.iconPath.empty()) {
            if (auto ret = packager.setIcon(exportOpts.iconPath); !ret) {
                return LINGLONG_ERR(ret);
            }
        }

        if (!exportOpts.loader.empty()) {
            packager.setLoader(exportOpts.loader);
        }
        packagerMode = package::UABPackagerMode::Exec;
    }

    if (auto ret = packager.pack(uabFile, packagerMode); !ret) {
        return LINGLONG_ERR(ret);
    }

    return LINGLONG_OK;
}

utils::error::Result<void> Builder::exportLayer(const ExportOption &option)
{
    LINGLONG_TRACE("export layer file");

    auto bundleFormat = package::parseBundleFormat(option.bundleFormat.empty()
                                                     ? std::string_view{ "erofs" }
                                                     : std::string_view{ option.bundleFormat });
    if (!bundleFormat) {
        return LINGLONG_ERR(bundleFormat);
    }
    if (*bundleFormat != api::types::v1::BundleFormat::Erofs) {
        return LINGLONG_ERR("squashfs bundle format is only supported for UAB and UABX");
    }
    if (option.compressionLevel) {
        return LINGLONG_ERR("compression level is only supported for UAB and UABX");
    }

    auto locked = lockProject();
    if (!locked) {
        return LINGLONG_ERR(locked);
    }

    auto &project = *this->project;
    auto ref = currentReference(project);
    if (!ref) {
        return LINGLONG_ERR(ref);
    }

    auto layers = repo.queryLayers(repo::LayerQuery::available().reference(*ref));
    if (layers.empty()) {
        return LINGLONG_ERR(fmt::format("no {} found", ref->toString()));
    }

    package::LayerPackager pkger;
    if (!option.compressor.empty()) {
        pkger.setCompressor(option.compressor.c_str());
    }
    std::sort(layers.begin(), layers.end(), [](const auto &left, const auto &right) {
        return repo::moduleName(left) < repo::moduleName(right);
    });
    const auto primary = repo::findPrimaryModule(layers.begin(), layers.end());
    for (const auto &item : layers) {
        const auto &module = item.info.packageInfoV2Module;
        if (option.noExportDevelop && module == "develop") {
            continue;
        }

        auto layerDir = this->repo.getLayerDir(repo::isPrimaryModule(module) ? *primary : item);
        if (!layerDir) {
            LogE("resolve layer {}/{} failed: {}",
                 ref->toString(),
                 module.c_str(),
                 layerDir.error().message());
            continue;
        }

        auto layerFile =
          QString::fromStdString(directories.project() / layerExportFilename(*ref, module));
        auto ret = pkger.pack(*layerDir, layerFile);
        if (!ret) {
            LogE("export layer {}/{} failed: {}", ref->toString(), module, ret.error());
            return LINGLONG_ERR("export layer {}/{} failed", ret);
        }
    }

    return LINGLONG_OK;
}

utils::error::Result<void> Builder::extractLayer(const QString &layerPath,
                                                 const QString &destination)
{
    LINGLONG_TRACE("extract " + layerPath.toStdString() + " to " + destination.toStdString());

    auto layerFile = package::LayerFile::New(layerPath);
    if (!layerFile) {
        return LINGLONG_ERR(layerFile);
    }

    QDir destDir = destination;
    if (destDir.exists()) {
        return LINGLONG_ERR(destination.toStdString() + " already exists");
    }

    package::LayerPackager pkg;
    auto layerDir = pkg.unpack(*(*layerFile));
    if (!layerDir) {
        return LINGLONG_ERR(layerDir);
    }

    auto output =
      utils::Cmd("cp").exec({ "-r", layerDir->path(), destDir.absolutePath().toStdString() });
    if (!output) {
        return LINGLONG_ERR(output);
    }
    return LINGLONG_OK;
}

linglong::utils::error::Result<void> Builder::push(const std::string &module,
                                                   const std::string &repoUrl,
                                                   const std::string &repoName)
{
    LINGLONG_TRACE("push reference to remote repository");

    auto locked = lockProject();
    if (!locked) {
        return LINGLONG_ERR(locked);
    }

    if (!this->project) {
        return LINGLONG_ERR("not under project");
    }

    auto ref = currentReference(*this->project);
    if (!ref) {
        return LINGLONG_ERR(ref);
    }

    if (repoName.empty() && repoUrl.empty()) {
        return repo.push(*ref, module);
    }

    if (repoName.empty()) {
        return LINGLONG_ERR("--repo-name is required when --repo-url is specified");
    }

    // 只给了仓库名时，从仓库配置里解析出对应的仓库，而不是静默回落到默认仓库
    auto remoteUrl = repoUrl;
    std::string remoteName = repoName;
    if (remoteUrl.empty()) {
        auto remote = repo.getRepoByAlias(repoName);
        if (!remote) {
            return LINGLONG_ERR(fmt::format(
              "repository {} is not found in repo config, specify --repo-url or add it with "
              "'ll-builder repo add'",
              repoName));
        }
        remoteUrl = remote->url;
        remoteName = remote->name;
    }

    return repo.pushToRemote(remoteName, remoteUrl, *ref, module);
}

namespace {

utils::error::Result<void> importDistributionUAB(repo::OSTreeRepo &ostree,
                                                 const std::filesystem::path &path)
{
    LINGLONG_TRACE("import distribution uab");

    // The UABFile destructor unmounts the bundle, so it must be destroyed before the
    // temporary directory is removed.
    auto tempDir = utils::TemporaryDirectory::create("linglong-import-uab-");
    if (!tempDir) {
        return LINGLONG_ERR(tempDir);
    }

    auto uabFile = package::UABFile::loadFromFile(path);
    if (!uabFile) {
        return LINGLONG_ERR(fmt::format("failed to load distribution UAB file {}", path.string()),
                            uabFile);
    }

    auto verifyRet = (*uabFile)->verify();
    if (!verifyRet) {
        return LINGLONG_ERR(fmt::format("file is not a valid distribution UAB: {}", path.string()),
                            verifyRet);
    }
    if (!*verifyRet) {
        return LINGLONG_ERR(fmt::format("failed to verify uab file {}", path.string()));
    }

    auto metaRet = (*uabFile)->getMetaInfo();
    if (!metaRet) {
        return LINGLONG_ERR(metaRet);
    }
    const auto &meta = metaRet->get();

    if (meta.onlyApp.value_or(false)) {
        return LINGLONG_ERR("executable UAB (UABX) is not supported by import, only distribution "
                            "UAB can be imported");
    }

    if (meta.layers.empty()) {
        return LINGLONG_ERR("uab contains no layers");
    }

    const auto &frontInfo = meta.layers.front().info;
    std::unordered_set<std::string> modules;
    for (const auto &layer : meta.layers) {
        const auto &info = layer.info;

        if (layer.minified) {
            return LINGLONG_ERR(
              fmt::format("minified layer {} is not supported", info.packageInfoV2Module));
        }

        if (auto ret = validatePackageId(info.id); !ret) {
            return LINGLONG_ERR(ret);
        }
        if (auto ret = validateModuleName(info.packageInfoV2Module); !ret) {
            return LINGLONG_ERR(ret);
        }
        if (info.kind.empty()) {
            return LINGLONG_ERR(
              fmt::format("layer {} has an empty kind", info.packageInfoV2Module));
        }
        if (info.arch.size() != 1) {
            return LINGLONG_ERR(fmt::format("layer {} must target exactly one architecture",
                                            info.packageInfoV2Module));
        }
        if (auto ret = package::Reference::fromPackageInfo(info); !ret) {
            return LINGLONG_ERR(ret);
        }

        if (info.id != frontInfo.id || info.channel != frontInfo.channel
            || info.version != frontInfo.version || info.arch != frontInfo.arch
            || info.kind != frontInfo.kind) {
            return LINGLONG_ERR("all layers in a distribution UAB must belong to the same package");
        }

        if (!modules.emplace(info.packageInfoV2Module).second) {
            return LINGLONG_ERR(
              fmt::format("duplicate module {} in uab", info.packageInfoV2Module));
        }
    }

    auto ref = package::Reference::fromPackageInfo(frontInfo);
    if (!ref) {
        return LINGLONG_ERR(ref);
    }

    for (const auto &layer : meta.layers) {
        const auto &info = layer.info;
        auto existing = ostree.queryLayers(
          repo::LayerQuery::available().reference(*ref).module(info.packageInfoV2Module));
        if (!existing.empty()) {
            return LINGLONG_ERR(fmt::format(
              "layer {} module {} already exists in build repository, run 'll-builder remove {}' "
              "first",
              ref->toString(),
              info.packageInfoV2Module,
              ref->toString()));
        }
    }

    auto bundleDir = tempDir->path() / "bundle";
    auto unpackRet = (*uabFile)->unpack(bundleDir);
    if (!unpackRet) {
        return LINGLONG_ERR(unpackRet);
    }

    std::vector<repo::OSTreeRepo::LayerImport> sources;
    sources.reserve(meta.layers.size());
    for (const auto &layer : meta.layers) {
        const auto &info = layer.info;
        auto layerPath = bundleDir / "layers" / info.id / info.packageInfoV2Module;

        std::error_code ec;
        if (!std::filesystem::is_directory(layerPath, ec)) {
            if (ec) {
                return LINGLONG_ERR(fmt::format("failed to inspect layer directory {}: {}",
                                                layerPath.string(),
                                                ec.message()));
            }
            return LINGLONG_ERR(
              fmt::format("layer directory {} doesn't exist", layerPath.string()));
        }

        package::LayerDir layerDir{ layerPath };
        auto innerInfoRet = layerDir.info();
        if (!innerInfoRet) {
            return LINGLONG_ERR(innerInfoRet);
        }
        const auto &innerInfo = *innerInfoRet;
        if (innerInfo.id != info.id || innerInfo.channel != info.channel
            || innerInfo.version != info.version || innerInfo.arch != info.arch
            || innerInfo.kind != info.kind
            || innerInfo.packageInfoV2Module != info.packageInfoV2Module) {
            return LINGLONG_ERR(
              fmt::format("layer {} metadata does not match uab meta", layerPath.string()));
        }

        // Importing a distribution UAB skips linglong.bundle.sign data, so no signature
        // overlay is passed to the repository import.
        sources.push_back({ std::move(layerDir), {} });
    }

    repo::LayerView view;
    auto imported = ostree.importLayerDirs(sources, &view, repo::AppVersionPolicy::KeepAll);
    auto cleanup = ostree.cleanupInactiveLayers(*ref);
    if (!cleanup) {
        LogW("failed to clean up inactive layers of {}: {}", ref->toString(), cleanup.error());
    }
    if (!imported) {
        return LINGLONG_ERR(imported);
    }

    for (const auto &item : view) {
        LogI("imported layer {} module {} commit {}",
             item.info.id,
             item.info.packageInfoV2Module,
             item.commit);
    }

    return LINGLONG_OK;
}

} // namespace

utils::error::Result<void> Builder::importFromFile(repo::OSTreeRepo &ostree,
                                                   const std::filesystem::path &path)
{
    LINGLONG_TRACE("import file");

    auto check = [&](const api::types::v1::PackageInfoV2 &info) -> utils::error::Result<void> {
        if (repo::isPrimaryModule(info.packageInfoV2Module)) {
            return LINGLONG_OK;
        }
        auto ref = package::Reference::fromPackageInfo(info);
        if (!ref) {
            return LINGLONG_ERR(ref);
        }
        auto primary = ostree.checkExtraModuleInstall(*ref);
        if (!primary) {
            return LINGLONG_ERR(primary);
        }
        return LINGLONG_OK;
    };

    auto import = [&](const package::LayerDir &layerDir) -> utils::error::Result<void> {
        repo::LayerView view;
        auto imported = ostree.importLayerDir(layerDir, {}, &view, repo::AppVersionPolicy::KeepAll);
        if (!imported) {
            return LINGLONG_ERR(imported);
        }
        if (view.empty()) {
            return LINGLONG_ERR("imported layer view is empty");
        }

        auto ref = package::Reference::fromPackageInfo(view.front().info);
        if (!ref) {
            return LINGLONG_ERR(ref);
        }

        auto cleanup = ostree.cleanupInactiveLayers(*ref);
        if (!cleanup) {
            LogW("failed to clean up inactive layers of {}: {}", ref->toString(), cleanup.error());
        }
        return LINGLONG_OK;
    };

    std::error_code ec;
    if (std::filesystem::is_directory(path, ec)) {
        package::LayerDir directory(path);
        auto info = directory.info();
        if (!info) {
            return LINGLONG_ERR(info);
        }
        auto checked = check(*info);
        if (!checked) {
            return checked;
        }
        return import(directory);
    }

    std::ifstream file(path, std::ios::binary);
    if (!file) {
        return LINGLONG_ERR(
          fmt::format("failed to open {}: {}", path.string(), std::strerror(errno)));
    }

    const auto &layerMagic = package::magicNumber();
    std::vector<char> header(layerMagic.size());
    file.read(header.data(), static_cast<std::streamsize>(header.size()));
    const auto headerSize = static_cast<std::size_t>(file.gcount());

    if (headerSize == static_cast<std::size_t>(layerMagic.size())
        && std::memcmp(header.data(), layerMagic.constData(), layerMagic.size()) == 0) {
        auto layerFile = package::LayerFile::New(path.c_str());
        if (!layerFile) {
            return LINGLONG_ERR(layerFile);
        }
        auto meta = (*layerFile)->metaInfo();
        if (!meta) {
            return LINGLONG_ERR(meta);
        }
        auto info = utils::serialize::parsePackageInfo(meta->info);
        if (!info) {
            return LINGLONG_ERR(info);
        }
        auto checked = check(*info);
        if (!checked) {
            return checked;
        }

        package::LayerPackager pkg;
        auto layerDir = pkg.unpack(*(*layerFile));
        if (!layerDir) {
            return LINGLONG_ERR(layerDir);
        }
        return import(*layerDir);
    }

    if (headerSize >= SELFMAG && std::memcmp(header.data(), ELFMAG, SELFMAG) == 0) {
        return importDistributionUAB(ostree, path);
    }

    return LINGLONG_ERR(fmt::format(
      "unsupported file format: expected a linyaps layer file or a distribution UAB file: {}",
      path.string()));
}

utils::error::Result<void> Builder::run(std::vector<std::string> modules,
                                        std::vector<std::string> args,
                                        bool debug,
                                        const std::string &workdir,
                                        std::vector<std::string> extensions)
{
    LINGLONG_TRACE("run application");

    auto locked = lockProject();
    if (!locked) {
        return LINGLONG_ERR(locked);
    }

    auto &project = *this->project;
    if (project.package.kind != "app") {
        return LINGLONG_ERR("only app can run");
    }

    auto curRef = currentReference(project);
    if (!curRef) {
        return LINGLONG_ERR(curRef);
    }

    runtime::RunContext runContext(this->repo);
    linglong::runtime::ResolveOptions opts;
    opts.depsExcludeDev = !debug;
    opts.appModules = std::move(modules);
    if (!extensions.empty()) {
        opts.extensionRefs = extensions;
    }
    auto res = runContext.resolve(*curRef, opts);
    if (!res) {
        return LINGLONG_ERR(res);
    }

    std::vector<ocppi::runtime::config::types::Mount> applicationMounts{
        ocppi::runtime::config::types::Mount{
          .destination = directories.containerProject.string(),
          .options = { { "rbind", "rw" } },
          .source = directories.project(),
          .type = "bind",
        },
        ocppi::runtime::config::types::Mount{ .destination = builderHelperPath(),
                                              .options = { { "rbind", "ro" } },
                                              .source = builderHelperPath(),
                                              .type = "bind" },
    };

    auto appCache = directories.cache();

    {
        // run init container
        auto container = this->containerBuilder.createInitContainer(
          runContext,
          runtime::CommonContainerOptions{ .containerCachePath = appCache,
                                           .extraMounts = applicationMounts });
        if (!container) {
            return LINGLONG_ERR(container);
        }

        ocppi::runtime::config::types::Process process{ .args = std::vector<std::string>{
                                                          "/sbin/ldconfig" } };
        ocppi::runtime::RunOption opt{};
        auto result = (*container)->run(process, opt);
        if (!result) {
            return LINGLONG_ERR("failed to generate ld cache", result);
        }
    }

    if (debug) {
        // 生成 host_gdbinit 可使用 gdb --init-command=linglong/host_gdbinit 从宿主机调试
        {
            auto gdbinit = directories.root() / "host_gdbinit";
            auto debugDir = directories.module("develop") / "files/lib/debug";
            std::ofstream hostConf(gdbinit);
            hostConf << "set substitute-path " << directories.containerProject << ' '
                     << directories.project() << std::endl;
            hostConf << "set debug-file-directory " << debugDir << std::endl;
            hostConf << "# target remote :12345";
        }
        // 生成 gdbinit 支持在容器中使用gdb $binary调试
        {
            auto *homeEnv = ::getenv("HOME");
            if (homeEnv == nullptr) {
                return LINGLONG_ERR("Couldn't get HOME env.");
            }

            std::string appPrefix = "/opt/apps/" + project.package.id + "/files";
            std::string debugDir = "/usr/lib/debug:/runtime/lib/debug:" + appPrefix + "/lib/debug";
            auto gdbinit = directories.root() / "gdbinit";
            std::ofstream f(gdbinit);
            f << "set debug-file-directory " << debugDir << std::endl;

            applicationMounts.push_back(ocppi::runtime::config::types::Mount{
              .destination = std::string{ homeEnv } + "/.gdbinit",
              .options = { { "ro", "rbind" } },
              .source = gdbinit,
              .type = "bind",
            });
        }
    }

    runtime::RunContainerOptions runOptions;
    runOptions.common = runtime::CommonContainerOptions{
        .containerCachePath = appCache,
        .extraMounts = applicationMounts,
    };

    auto container = this->containerBuilder.createRunContainer(runContext, runOptions);
    if (!container) {
        return LINGLONG_ERR(container);
    }

    ocppi::runtime::config::types::Process process;
    if (!workdir.empty()) {
        if (!std::filesystem::path(workdir).is_absolute()) {
            return LINGLONG_ERR(fmt::format("Workdir must be an absolute path: {}", workdir));
        }
        process.cwd = workdir;
    }
    if (!args.empty()) {
        process.args = std::move(args);
    } else {
        process.args = project.command;
        if (!process.args) {
            process.args = std::vector<std::string>{ "bash" };
        }
    }

    ocppi::runtime::RunOption opt{};
    auto result = (*container)->run(process, opt);
    if (!result) {
        return LINGLONG_ERR(result);
    }

    return LINGLONG_OK;
}

utils::error::Result<void> Builder::runFromRepo(const package::Reference &ref,
                                                const std::vector<std::string> &args)
{
    LINGLONG_TRACE("run with ref " + ref.toString());

    runtime::RunContext runContext(this->repo);
    auto res = runContext.resolve(
      ref,
      { .defaultDependencyArch = package::Architecture::currentCPUArchitecture() });
    if (!res) {
        return LINGLONG_ERR(res);
    }

    uid = getuid();
    gid = getgid();

    auto appCache = directories.cache() / ref.id;

    {
        auto container = this->containerBuilder.createInitContainer(
          runContext,
          runtime::CommonContainerOptions{ .containerCachePath = appCache });
        if (!container) {
            return LINGLONG_ERR(container);
        }

        ocppi::runtime::config::types::Process process{ .args = std::vector<std::string>{
                                                          "/sbin/ldconfig",
                                                          "-X",
                                                          "-C",
                                                          "/run/linglong/cache/ld.so.cache" } };
        ocppi::runtime::RunOption opt{};
        auto result = (*container)->run(process, opt);
        if (!result) {
            return LINGLONG_ERR("failed to generate ld cache", result);
        }
    }

    runtime::RunContainerOptions runOptions;
    runOptions.common = runtime::CommonContainerOptions{
        .containerCachePath = appCache,
        .extraMounts =
          std::vector<ocppi::runtime::config::types::Mount>{
            ocppi::runtime::config::types::Mount{
              .destination = directories.containerProject.string(),
              .options = { { "rbind", "rw" } },
              .source = directories.project(),
              .type = "bind",
            },
          },
    };

    auto container = this->containerBuilder.createRunContainer(runContext, runOptions);
    if (!container) {
        return LINGLONG_ERR(container);
    }

    ocppi::runtime::RunOption opt{};
    auto result =
      (*container)->run(ocppi::runtime::config::types::Process{ .args = std::move(args) }, opt);
    if (!result) {
        return LINGLONG_ERR("failed to run with " + ref.toString());
    }

    return LINGLONG_OK;
}

utils::error::Result<void> Builder::runtimeCheck()
{
    LINGLONG_TRACE("runtime check");
    printMessage("[Runtime Check]");
    // skip runtime check for non-app packages
    auto &project = *this->project;
    if (project.package.kind != "app") {
        printMessage("Runtime check skipped", 2);
        return LINGLONG_OK;
    }
    printMessage("Start runtime check", 2);
    // 导出uab时需要使用main-check统计的信息，所以无论是否跳过检查，都需要执行main-check
    auto args = std::vector<std::string>{ builderHelperPath() / "main-check.sh" };
    if (package::Architecture::currentCPUArchitecture() != projectRef->arch) {
        args.push_back("--skip-ldd-check");
    }
    auto ret = this->run(packageModules, args);
    // ignore runtime check if skipCheckOutput is set
    if (this->buildOptions.skipCheckOutput) {
        printMessage("Runtime check ignored", 2);
        return LINGLONG_OK;
    }
    if (!ret) {
        printMessage("Runtime check failed", 2);
        return LINGLONG_ERR(ret);
    }
    printMessage("Runtime check done", 2);
    return LINGLONG_OK;
}

utils::error::Result<void> Builder::generateEntryScript() noexcept
{
    LINGLONG_TRACE("generate entry script");

    auto &project = *this->project;
    const auto &entry = directories.entryScript();
    std::string scriptContent = R"(#!/bin/bash
set -e

# This file is generated by `build` in linglong.yaml
# DO NOT EDIT IT
)";
    if (!this->buildOptions.skipStripSymbols) {
        scriptContent.push_back('\n');
        scriptContent.append("# enable strip symbols\n");
        scriptContent.append("export CFLAGS=\"-g $CFLAGS\"\n");
        scriptContent.append("export CXXFLAGS=\"-g $CXXFLAGS\"\n");
    }
    scriptContent.append(project.build);
    scriptContent.push_back('\n');
    scriptContent.append("# POST BUILD PROCESS\n");
    if (!this->buildOptions.skipStripSymbols) {
        scriptContent.append((builderHelperPath() / "symbols-strip.sh").string() + "\n");
    }
    scriptContent.append((builderHelperPath() / "compile-schemas.sh").string() + "\n");

    auto res = utils::writeFile(entry, scriptContent);
    if (!res) {
        return LINGLONG_ERR(res);
    }

    LogD("build script: {}", scriptContent);

    std::error_code ec;
    std::filesystem::permissions(entry, std::filesystem::perms::owner_all, ec);
    if (ec) {
        return LINGLONG_ERR("set file permission error", ec);
    }
    LogD("generated entry.sh success");

    return LINGLONG_OK;
}

utils::error::Result<bool> Builder::generateBuildDependsScript() noexcept
{
    LINGLONG_TRACE("generate build depends script");

    auto &project = *this->project;
    if (project.buildext) {
        std::string content;

        auto &buildext = *project.buildext;
        if (buildext.apt) {
            auto &apt = *buildext.apt;
            if (apt.buildDepends) {
                std::string packages;

                for (auto &package : *apt.buildDepends) {
                    packages.append(" ");
                    packages.append(package);
                }

                if (!packages.empty()) {
                    content.append("set -e\n");
                    // ll-box current support single-user mode only, force apt use user
                    content.append("echo 'APT::Sandbox::User \"root\";' > "
                                   "/etc/apt/apt.conf.d/99linglong-builder.conf\n");
                    content.append("apt update\n");
                    content.append("apt -y install --no-install-recommends");
                    content.append(packages);
                    content.append("\n");
                }
            }
        }

        if (!content.empty()) {
            auto res = utils::writeFile(directories.buildExtScript(), content);

            return res ? utils::error::Result<bool>(true) : LINGLONG_ERR(res);
        }
    }

    return false;
}

utils::error::Result<bool> Builder::generateDependsScript() noexcept
{
    LINGLONG_TRACE("generate depends script");

    auto &project = *this->project;
    if (project.buildext) {
        std::string content;

        auto &buildext = *project.buildext;
        if (buildext.apt) {
            auto &apt = *buildext.apt;
            if (apt.depends) {
                std::string packages;

                for (auto &package : *apt.depends) {
                    packages.append(" ");
                    packages.append(package);
                }

                if (!packages.empty()) {
                    content.append("apt -o APT::Sandbox::User=root update || echo \"$?\"\n");
                    content.append(
                      "apt -o APT::Sandbox::User=root -y install --no-install-recommends");
                    content.append(packages);
                    content.append(" || echo \"$?\"\n");
                }
            }
        }

        if (!content.empty()) {
            auto res = utils::writeFile(directories.buildExtScript(), content);

            return res ? utils::error::Result<bool>(true) : LINGLONG_ERR(res);
        }
    }

    return false;
}

void Builder::takeTerminalForeground()
{
    struct sigaction sa{};

    sa.sa_handler = SIG_IGN;
    sigaction(SIGTTOU, &sa, NULL);

    int pgid = getpgid(0);
    int tty = open("/dev/tty", O_RDONLY);
    if (tty != -1) {
        if (pgid != -1) {
            tcsetpgrp(tty, pgid);
        }

        if (tcgetpgrp(tty) != pgid) {
            LogW("{} is not terminal foreground process group", pgid);
        }

        close(tty);
    }
}

void Builder::printBasicInfo()
{
    printMessage("[Builder info]");
    printMessage(std::string("Linglong Builder Version: ") + common::versionFull(), 2);
    printMessage("[Build Target]");
    const auto &project = *this->project;
    printMessage(project.package.id, 2);
    printMessage("[Project Info]");
    printMessage("Package Name: " + project.package.name, 2);
    printMessage("Version: " + project.package.version, 2);
    printMessage("Package Type: " + project.package.kind, 2);
    printMessage("Build Arch: " + package::Architecture::currentCPUArchitecture().toString(), 2);
    printMessage("Target Arch: " + projectRef->arch.toString(), 2);
}

void Builder::printRepo()
{
    auto repoCfg = this->repo.getConfig();
    printMessage("[Current Repo]");
    printMessage("Name: " + repoCfg.defaultRepo, 2);
    std::string repoUrl;
    const auto &defaultRepo =
      std::find_if(repoCfg.repos.begin(), repoCfg.repos.end(), [&repoCfg](const auto &repo) {
          return repo.alias.value_or(repo.name) == repoCfg.defaultRepo;
      });
    repoUrl = defaultRepo->url;
    printMessage("Url: " + repoUrl, 2);
}

bool Builder::checkDeprecatedInstallFile()
{
    auto installFilepath = directories.project() / (this->project->package.id + ".install");
    std::error_code ec;
    return !std::filesystem::exists(installFilepath, ec);
}

std::string Builder::uabExportFilename(const linglong::package::Reference &ref, ExportMode mode)
{
    return fmt::format("{}_{}_{}_{}.{}",
                       ref.id,
                       ref.version.toString(),
                       ref.arch.toString(),
                       ref.channel,
                       mode == ExportMode::Exec ? "uabx" : "uab");
}

std::string Builder::layerExportFilename(const linglong::package::Reference &ref,
                                         const std::string &module)
{
    return fmt::format("{}_{}_{}_{}.layer",
                       ref.id,
                       ref.version.toString(),
                       ref.arch.toString(),
                       module);
}

utils::error::Result<void> Builder::cleanBuildArtifacts() noexcept
{
    LINGLONG_TRACE("clean build artifacts");

    auto locked = lockProject();
    if (!locked) {
        return LINGLONG_ERR(locked);
    }

    baseOverlay.reset();
    runtimeOverlay.reset();
    return directories.clean();
}

} // namespace linglong::builder
