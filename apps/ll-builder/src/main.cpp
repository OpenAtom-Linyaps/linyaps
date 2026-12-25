/*
 * SPDX-FileCopyrightText: 2022 - 2026 UnionTech Software Technology Co., Ltd.
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#include "command_options.h"
#include "configure.h"
#include "linglong/api/types/v1/Generators.hpp"
#include "linglong/builder/builder_directory.h"
#include "linglong/builder/builder_script.h"
#include "linglong/builder/config.h"
#include "linglong/builder/linglong_builder.h"
#include "linglong/builder/project_lock.h"
#include "linglong/builder/project_validation.h"
#include "linglong/cli/cli.h"
#include "linglong/cli/cli_printer.h"
#include "linglong/common/global/initialize.h"
#include "linglong/common/version.h"
#include "linglong/package/architecture.h"
#include "linglong/package/version.h"
#include "linglong/repo/client_factory.h"
#include "linglong/repo/config.h"
#include "linglong/repo/migrate.h"
#include "linglong/utils/error/error.h"
#include "linglong/utils/file.h"
#include "linglong/utils/gettext.h"
#include "linglong/utils/log/log.h"
#include "linglong/utils/namespace.h"
#include "linglong/utils/serialize/yaml.h"
#include "ocppi/cli/crun/Crun.hpp"

#include <CLI/CLI.hpp>

#include <QCoreApplication>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <list>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>

#include <wordexp.h>

namespace {

std::string validateNonEmptyString(const std::string &parameter)
{
    if (parameter.empty()) {
        return std::string{ _("Input parameter is empty, please input valid parameter instead") };
    }
    return {};
}

linglong::utils::error::Result<linglong::api::types::v1::BuilderProject>
parseProjectConfig(const std::filesystem::path &filename)
{
    LINGLONG_TRACE("parse project config " + filename.string());
    std::cerr << "Using project file " + filename.string() << std::endl;
    auto project =
      linglong::utils::serialize::LoadYAMLFile<linglong::api::types::v1::BuilderProject>(filename);
    if (!project) {
        return project;
    }
    auto version = linglong::package::VersionV1::parse(project->package.version);
    if (!version || !version->tweak) {
        return LINGLONG_ERR("Please ensure the package.version number has three parts formatted as "
                            "'MAJOR.MINOR.PATCH.TWEAK'");
    }

    auto packageIdRet = linglong::builder::validatePackageId(project->package.id);
    if (!packageIdRet) {
        return LINGLONG_ERR(packageIdRet);
    }

    if (project->modules.has_value()) {
        for (const auto &module : *project->modules) {
            auto moduleRet = linglong::builder::validateModuleName(module.name);
            if (!moduleRet) {
                return LINGLONG_ERR(moduleRet);
            }
        }
    }

    if (project->modules.has_value()) {
        if (std::any_of(project->modules->begin(), project->modules->end(), [](const auto &module) {
                return module.name == "binary";
            })) {
            return LINGLONG_ERR("configuration of binary modules is not allowed. see "
                                "https://linyaps.org.cn/guide/building/modules.html");
        }
    }
    if (project->package.kind == "app" && !project->command.has_value()) {
        return LINGLONG_ERR(
          "'command' field is missing, app should have command as the default startup command");
    }

    if (!project->base && !project->runtime) {
        return LINGLONG_ERR("at least one of 'base' or 'runtime' must be specified");
    }

    // 校验 base 和 runtime 版本是否合法
    auto validateDependency = [&](const std::optional<std::string> &dependency,
                                  std::string_view field) -> linglong::utils::error::Result<void> {
        if (!dependency) {
            return LINGLONG_OK;
        }

        auto fuzzyRef = linglong::package::FuzzyReference::parse(*dependency);
        if (!fuzzyRef) {
            return LINGLONG_ERR(fmt::format("failed to parse {} field", field), fuzzyRef);
        }
        if (!fuzzyRef->version) {
            return LINGLONG_ERR(fmt::format("{} version is missing", field));
        }

        auto ret = linglong::package::Version::validateDependVersion(*fuzzyRef->version);
        if (!ret) {
            return LINGLONG_ERR(fmt::format("{} version is not valid", field), ret);
        }
        return LINGLONG_OK;
    };

    auto ret = validateDependency(project->base, "base");
    if (!ret) {
        return LINGLONG_ERR(ret);
    }
    ret = validateDependency(project->runtime, "runtime");
    if (!ret) {
        return LINGLONG_ERR(ret);
    }
    return project;
}

int handleCreate(const CreateCommandOptions &options)
{
    LogI("Handling create for project: {}", options.projectName);

    auto packageIdRet = linglong::builder::validatePackageId(options.projectName);
    if (!packageIdRet) {
        LogE("{}", packageIdRet.error());
        return -1;
    }

    std::error_code ec;
    const auto currentDir = std::filesystem::current_path(ec);
    if (ec) {
        LogE("Failed to get current directory: {}", ec.message());
        return -1;
    }
    const auto projectDir = currentDir / options.projectName;
    if (std::filesystem::exists(projectDir, ec)) {
        LogE("{} project dir already exists", options.projectName);
        return -1;
    }
    if (ec) {
        LogE("Failed to check project directory {}: {}", projectDir.string(), ec.message());
        return -1;
    }
    if (!std::filesystem::create_directories(projectDir, ec)) {
        LogE("Failed to create project directory {}: {}", projectDir.string(), ec.message());
        return -1;
    }

    const auto configFilePath = projectDir / "linglong.yaml";
    auto templateFilePath = linglong::builder::findBuilderTemplate();
    if (!templateFilePath) {
        LogE("Failed to find project template: {}", templateFilePath.error());
        return -1;
    }

    auto rawData = linglong::utils::readFile(*templateFilePath);
    if (!rawData) {
        LogE("Failed to read template file {}: {}", templateFilePath->string(), rawData.error());
        return -1;
    }

    const auto &id = options.projectName;
    constexpr std::string_view placeholder = "@ID@";
    for (auto position = rawData->find(placeholder); position != std::string::npos;
         position = rawData->find(placeholder, position + id.size())) {
        rawData->replace(position, placeholder.size(), id);
    }

    auto written = linglong::utils::writeFile(configFilePath, *rawData);
    if (!written) {
        LogE("Failed to write config file {}: {}", configFilePath.string(), written.error());
        return -1;
    }

    LogI("Project {} created successfully at {}", options.projectName, projectDir.string());
    return 0;
}

int handleProjectLock(linglong::builder::Builder &builder, linglong::builder::ProjectLockMode mode)
{
    auto result = builder.processProjectLock(mode);
    if (!result) {
        LogE("failed to process project lock: {}", result.error());
        return result.error().code();
    }

    LogI("Project lock processed successfully.");
    return 0;
}

int handleBuild(linglong::builder::Builder &builder, const BuildCommandOptions &options)
{
    LogI("Handling build command");

    auto cfg = builder.getConfig();

    auto finalBuildOptions = options.builderSpecificOptions;

    // Offline builds still prepare sources from the verified source cache.
    if (options.buildOffline || cfg.offline.value_or(false)) {
        finalBuildOptions.skipPullDepend = true;
        finalBuildOptions.offline = true;
    }

    builder.setBuildOptions(finalBuildOptions);

    auto ret = builder.build(options.commands);
    if (!ret) {
        LogE("Build failed: {}", ret.error());
        return ret.error().code();
    }

    LogI("Build completed successfully.");

    return 0;
}

int handleRun(linglong::builder::Builder &builder, const RunCommandOptions &options)
{
    LogI("Handling run command");

    std::vector<std::string> modules = { "binary" };
    if (options.debugMode) {
        modules.emplace_back("develop");
    }
    if (!options.execModules.empty()) {
        for (const auto &module : options.execModules) {
            if (std::find(modules.begin(), modules.end(), module) == modules.end()) {
                modules.emplace_back(module);
            }
        }
    }

    auto result = builder.run(modules,
                              options.commands,
                              options.debugMode,
                              options.workdir,
                              options.extensions);
    if (!result) {
        LogE("Run failed: {}", result.error());
        return result.error().code();
    }

    LogI("Run completed successfully.");
    return 0;
}

int handleExport(linglong::builder::Builder &builder, const ExportCommandOptions &options)
{
    // Create a mutable copy of the export options to potentially modify defaults
    auto exportOpts = options.exportSpecificOptions;
    exportOpts.mode = options.uabxMode ? linglong::builder::ExportMode::Exec
                                       : linglong::builder::ExportMode::Distribution;
    // layer 默认使用lz4, 保持和之前版本的兼容
    if (exportOpts.compressor.empty()) {
        LogI("Compressor not specified, defaulting to lz4 for layer export.");
        exportOpts.compressor = "lz4";
    }

    if (options.layerMode) {
        auto result = builder.exportLayer(exportOpts);
        if (!result) {
            LogE("Export layer failed: {}", result.error());
            return result.error().code();
        }

        return 0;
    }

    auto result = builder.exportUAB(exportOpts, options.outputFile);
    if (!result) {
        LogE("Export UAB failed: {}", result.error());
        return result.error().code();
    }

    return 0;
}

int handlePush(linglong::builder::Builder &builder, const PushCommandOptions &options)
{
    LogI("Handling push command");
    const auto &repoOpts = options.repoOptions;

    for (const auto &module : options.pushModules) {
        LogI("Pushing module: {}", module);

        auto result = builder.push(module, repoOpts.repoUrl, repoOpts.repoName);
        if (!result) {
            LogE("Push failed for module {}: {}", module, result.error());
            return result.error().code();
        }
        LogI("Module {} pushed successfully.", module);
    }

    LogI("All modules pushed successfully.");
    return 0;
}

int handleList(linglong::repo::OSTreeRepo &repo, [[maybe_unused]] const ListCommandOptions &options)
{
    auto ret = linglong::builder::cmdListApp(repo);
    if (!ret.has_value()) {
        return -1;
    }
    return 0;
}

int handleRemove(linglong::repo::OSTreeRepo &repo, const RemoveCommandOptions &options)
{
    auto ret = linglong::builder::cmdRemoveApp(repo, options.removeList, !options.noCleanObjects);
    if (!ret.has_value()) {
        return -1;
    }
    return 0;
}

int handleImport(linglong::repo::OSTreeRepo &repo, const ImportCommandOptions &options)
{
    if (options.layerFile.empty()) {
        LogE("LAYER is required, usage: ll-builder import [OPTIONS] LAYER");
        return -1;
    }

    LogI("Handling import command for layer file: {}", options.layerFile);

    auto result = linglong::builder::Builder::importLayer(repo, options.layerFile);
    if (!result) {
        LogE("Import layer failed: {}", result.error());
        return result.error().code();
    }

    LogI("Layer import completed successfully.");
    return 0;
}

int handleImportUAB(linglong::repo::OSTreeRepo &repo, const ImportUABCommandOptions &options)
{
    LogI("Handling import uab command for file: {}", options.uabFile);

    auto result = linglong::builder::Builder::importUAB(repo, options.uabFile);
    if (!result) {
        LogE("Import UAB failed: {}", result.error());
        return result.error().code();
    }

    LogI("UAB import completed successfully.");
    return 0;
}

int handleImportDir(linglong::repo::OSTreeRepo &repo, const ImportDirCommandOptions &options)
{
    LogI("Handling import-dir command for layer directory: {}", options.layerDir);

    auto result = linglong::builder::Builder::importLayer(repo, options.layerDir);
    if (!result) {
        LogE("Import layer directory failed: {}", result.error());
        return result.error().code();
    }

    LogI("Layer directory import completed successfully.");
    return 0;
}

int handleExtract(const ExtractCommandOptions &options)
{
    LogI("Handling extract command for layer file: {} to directory: {}",
         options.layerFile,
         options.dir);

    QString layerFile = QString::fromStdString(options.layerFile);
    QString targetDir = QString::fromStdString(options.dir);

    auto result = linglong::builder::Builder::extractLayer(layerFile, targetDir);
    if (!result) {
        LogE("Extract layer failed: {}", result.error());
        return result.error().code();
    }

    LogI("Layer extraction completed successfully.");
    return 0;
}

int handleClean(linglong::builder::Builder &builder,
                [[maybe_unused]] const CleanCommandOptions &options)
{
    auto result = builder.cleanBuildArtifacts();
    if (!result) {
        LogE("Clean failed: {}", result.error());
        return result.error().code();
    }

    LogI("Clean completed successfully.");
    return 0;
}

std::vector<std::string> getProjectModule(const linglong::api::types::v1::BuilderProject &project)
{
    std::list<std::string> modules = { "binary", "develop" }; // Start with base modules
    if (project.modules.has_value()) {
        for (const auto &moduleConfig : project.modules.value()) {
            // Add module name from the project config
            modules.push_back(moduleConfig.name);
        }
    }
    // Ensure uniqueness in the list
    modules.sort();
    modules.unique();

    // Convert the unique list to a vector for the return type
    return { modules.begin(), modules.end() };
}

std::optional<std::filesystem::path>
backupFailedMigrationRepo(const std::filesystem::path &repoPath)
{
    LogW("Repository migration failed. Attempting to back up the old repository {}",
         repoPath.string());

    auto backupDirPattern = (repoPath.parent_path() / "linglong-builder.old-XXXXXX").string();
    std::error_code ec;

    char *backupDir = ::mkdtemp(backupDirPattern.data());
    if (backupDir == nullptr) {
        LogE("we couldn't generate a temporary directory for migrate, old repo will be removed.");
        std::filesystem::remove_all(repoPath, ec); // Use remove_all for directories
        if (ec) {
            LogE("failed to remove the old repo: {}", repoPath);
        }
        return std::nullopt;
    }

    std::filesystem::rename(repoPath, backupDir, ec);
    if (ec) {
        LogE("Failed to move the old repository to the backup location ({}): {}\nPlease move or "
             "remove it manually: {}",
             backupDir,
             ec.message(),
             repoPath.string());
        // Attempt to clean up the created backup directory if rename failed
        return std::nullopt;
    }

    LogI("Old repository successfully backed up to: {}. All data will need to be pulled again.",
         backupDir);
    return backupDir;
}

} // namespace

int main(int argc, char **argv)
{
    bindtextdomain(PACKAGE_LOCALE_DOMAIN, PACKAGE_LOCALE_DIR);
    textdomain(PACKAGE_LOCALE_DOMAIN);
    QCoreApplication app(argc, argv);
    // 初始化应用，builder在非tty环境也输出日志
    linglong::common::global::applicationInitialize();
    linglong::common::global::initLinyapsLogSystem(linglong::utils::log::LogBackend::Console);

    CLI::App commandParser{ _("linyaps builder CLI \n"
                              "A CLI program to build linyaps application\n") };
    commandParser.get_help_ptr()->description(_("Print this help message and exit"));
    commandParser.set_help_all_flag("--help-all", _("Expand all help"));

    commandParser.usage(_("Usage: ll-builder [OPTIONS] [SUBCOMMAND]"));
    commandParser.footer([]() {
        return _(R"(If you found any problems during use
You can report bugs to the linyaps team under this project: https://github.com/OpenAtom-Linyaps/linyaps/issues)");
    });

    CLI::Validator validatorString{ validateNonEmptyString, "" };

    CreateCommandOptions createOpts;
    BuildCommandOptions buildOpts;
    RunCommandOptions runOpts;
    ExportCommandOptions exportOpts;
    PushCommandOptions pushOpts;
    ListCommandOptions listOpts;
    RemoveCommandOptions removeOpts;
    ImportCommandOptions importOpts;
    ImportUABCommandOptions importUABOpts;
    ImportDirCommandOptions importDirOpts;
    ExtractCommandOptions extractOpts;
    CleanCommandOptions cleanOpts;
    RepoSubcommandOptions repoCmdOpts;

    // add builder flags
    bool versionFlag = false;
    commandParser.add_flag("--version", versionFlag, _("Show version"));
    int verbose = 0;
    commandParser.add_flag("-v,--verbose",
                           verbose,
                           _("Increase debugging verbosity; repeatable.\n"
                             "-v outputs debug information; -vv also enables backtrace"));

    // add builder create
    auto buildCreate =
      commandParser.add_subcommand("create", _("Create linyaps build template project"));
    buildCreate->usage(_("Usage: ll-builder create [OPTIONS] NAME"));
    buildCreate->add_option("NAME", createOpts.projectName, _("Project name"))
      ->required()
      ->check(validatorString);

    // add builder build
    std::string filePath;
    // group empty will hide command
    std::string hiddenGroup = "";
    auto buildBuilder = commandParser.add_subcommand("build", _("Build a linyaps project"));
    buildBuilder->usage(_("Usage: ll-builder build [OPTIONS] [COMMAND...]"));
    buildBuilder->add_option("-f, --file", filePath, _("File path of the linglong.yaml"))
      ->type_name("FILE")
      ->check(CLI::ExistingFile);
    buildBuilder->add_option(
      "COMMAND",
      buildOpts.commands,
      _("Enter the container to execute command instead of building applications"));
    buildBuilder->add_flag("--offline",
                           buildOpts.buildOffline,
                           _("Only use verified cached sources and local dependencies"));
    auto *lockedFlag =
      buildBuilder->add_flag("--locked",
                             buildOpts.builderSpecificOptions.locked,
                             _("Require an existing up-to-date project lock file"));
    buildBuilder
      ->add_flag("--full-develop-module",
                 buildOpts.builderSpecificOptions.fullDevelop,
                 _("Build full develop packages, runtime requires"))
      ->group(hiddenGroup);
    buildBuilder
      ->add_flag("--skip-fetch-source",
                 buildOpts.builderSpecificOptions.skipFetchSource,
                 _("Skip fetching sources and use existing sources as-is"))
      ->excludes(lockedFlag);
    buildBuilder->add_flag("--skip-pull-depend",
                           buildOpts.builderSpecificOptions.skipPullDepend,
                           _("Skip pull dependency"));
    buildBuilder->add_flag("--skip-run-container",
                           buildOpts.builderSpecificOptions.skipRunContainer,
                           _("Skip run container"));
    buildBuilder->add_flag("--skip-commit-output",
                           buildOpts.builderSpecificOptions.skipCommitOutput,
                           _("Skip commit build output"));
    buildBuilder->add_flag("--skip-output-check",
                           buildOpts.builderSpecificOptions.skipCheckOutput,
                           _("Skip output check"));
    buildBuilder->add_flag("--skip-strip-symbols",
                           buildOpts.builderSpecificOptions.skipStripSymbols,
                           _("Skip strip debug symbols"));
    buildBuilder->add_flag("--isolate-network",
                           buildOpts.builderSpecificOptions.isolateNetWork,
                           _("Build in an isolated network environment"));

    auto generateLock =
      commandParser.add_subcommand("generate-lockfile",
                                   _("Generate a project lock file without building"));
    generateLock->add_option("-f, --file", filePath, _("File path of the linglong.yaml"))
      ->type_name("FILE")
      ->check(CLI::ExistingFile);

    auto updateLock =
      commandParser.add_subcommand("update-lockfile", _("Update the project lock file"));
    updateLock->add_option("-f, --file", filePath, _("File path of the linglong.yaml"))
      ->type_name("FILE")
      ->check(CLI::ExistingFile);

    // add builder run
    auto buildRun = commandParser.add_subcommand("run", _("Run built linyaps app"));
    buildRun->usage(_("Usage: ll-builder run [OPTIONS] [COMMAND...]"));
    buildRun->add_option("-f, --file", filePath, _("File path of the linglong.yaml"))
      ->type_name("FILE")
      ->check(CLI::ExistingFile);
    buildRun
      ->add_option("--modules",
                   runOpts.execModules,
                   _("Run specified module. eg: --modules binary,develop"))
      ->delimiter(',')
      ->allow_extra_args(false)
      ->type_name("modules");
    buildRun
      ->add_option("--workdir",
                   runOpts.workdir,
                   _("Specify the working directory where the application runs"))
      ->type_name("PATH");
    buildRun->add_option(
      "COMMAND",
      runOpts.commands,
      _("Enter the container to execute command instead of running application"));
    buildRun->add_flag("--debug",
                       runOpts.debugMode,
                       _("Run in debug mode (enable develop module)"));
    buildRun
      ->add_option("--extensions",
                   runOpts.extensions,
                   _("Specify extension(s) used by the app to run"))
      ->type_name("REF")
      ->delimiter(',')
      ->allow_extra_args(false)
      ->check(validatorString);

    auto buildList = commandParser.add_subcommand("list", _("List built linyaps app"));
    buildList->usage(_("Usage: ll-builder list [OPTIONS]"));
    auto buildRemove = commandParser.add_subcommand("remove", _("Remove built linyaps app"));
    buildRemove->usage(_("Usage: ll-builder remove [OPTIONS] [APP...]"));
    buildRemove->add_flag("--no-clean-objects",
                          removeOpts.noCleanObjects,
                          _("Do not clean objects files before remove apps"));
    buildRemove->add_option("APP", removeOpts.removeList);

    // build export
    auto *buildExport = commandParser.add_subcommand("export", _("Export to linyaps layer or UAB"));
    buildExport->usage(_("Usage: ll-builder export [OPTIONS]"));

    buildExport->add_option("-f, --file", filePath, _("File path of the linglong.yaml"))
      ->type_name("FILE")
      ->check(CLI::ExistingFile);
    buildExport
      ->add_option("-z, --compressor",
                   exportOpts.exportSpecificOptions.compressor,
                   "supported compressors are: lz4(default), lzma, zstd")
      ->type_name("X");
    auto *iconOpt =
      buildExport
        ->add_option("--icon", exportOpts.exportSpecificOptions.iconPath, _("Uab icon (optional)"))
        ->type_name("FILE")
        ->check(CLI::ExistingFile);
    auto *layerFlag =
      buildExport
        ->add_flag("--layer", exportOpts.layerMode, _("Export to linyaps layer file (deprecated)"))
        ->excludes(iconOpt);
    auto *uabxFlag =
      buildExport->add_flag("--uabx", exportOpts.uabxMode, _("Export an executable UABX file"))
        ->excludes(layerFlag);
    iconOpt->needs(uabxFlag);
    buildExport
      ->add_option("--loader", exportOpts.exportSpecificOptions.loader, _("Use custom loader"))
      ->type_name("FILE")
      ->check(CLI::ExistingFile)
      ->needs(uabxFlag)
      ->excludes(layerFlag);
    buildExport
      ->add_flag("--no-develop",
                 exportOpts.exportSpecificOptions.noExportDevelop,
                 _("Don't export the develop module"))
      ->needs(layerFlag);
    buildExport->add_option("-o, --output", exportOpts.outputFile, _("Output file"))
      ->type_name("FILE")
      ->excludes(layerFlag);
    buildExport
      ->add_option("--ref", exportOpts.exportSpecificOptions.ref, _("Reference of the package"))
      ->type_name("REF")
      ->check(validatorString)
      ->excludes(layerFlag);
    buildExport
      ->add_option("--modules", exportOpts.exportSpecificOptions.modules, _("Modules to export"))
      ->type_name("MODULES")
      ->delimiter(',')
      ->check(validatorString)
      ->excludes(layerFlag);

    // build push
    std::string pushModule;
    auto *buildPush = commandParser.add_subcommand("push", _("Push linyaps app to remote repo"));
    buildPush->usage(_("Usage: ll-builder push [OPTIONS]"));
    buildPush->add_option("-f, --file", filePath, _("File path of the linglong.yaml"))
      ->type_name("FILE")
      ->check(CLI::ExistingFile);
    buildPush->add_option("--repo-url", pushOpts.repoOptions.repoUrl, _("Remote repo url"))
      ->type_name("URL")
      ->check(validatorString);
    buildPush->add_option("--repo-name", pushOpts.repoOptions.repoName, _("Remote repo name"))
      ->type_name("NAME")
      ->check(validatorString);
    buildPush->add_option("--module", pushModule, _("Push single module"))->check(validatorString);

    // add build import
    auto buildImport =
      commandParser.add_subcommand("import", _("Import linyaps layer or UAB to build repo"));
    buildImport->usage(_("Usage: ll-builder import [OPTIONS] LAYER\n"
                         "       ll-builder import uab [OPTIONS] UAB"));
    buildImport->add_option("LAYER", importOpts.layerFile, _("Layer file path"))
      ->type_name("FILE")
      ->check(CLI::ExistingFile);
    auto *buildImportUab =
      buildImport->add_subcommand("uab", _("Import distribution UAB to build repo"));
    buildImportUab->usage(_("Usage: ll-builder import uab [OPTIONS] UAB"));
    buildImportUab->add_option("UAB", importUABOpts.uabFile, _("Distribution UAB file path"))
      ->type_name("FILE")
      ->required()
      ->check(CLI::ExistingFile);

    // add build importDir
    auto buildImportDir =
      commandParser.add_subcommand("import-dir", _("Import linyaps layer dir to build repo"))
        ->group(hiddenGroup);
    buildImportDir->usage(_("Usage: ll-builder import-dir PATH"));
    buildImportDir->add_option("PATH", importDirOpts.layerDir, _("Layer dir path"))
      ->type_name("PATH")
      ->required();

    // add build extract
    auto buildExtract = commandParser.add_subcommand("extract", _("Extract linyaps layer to dir"));
    buildExtract->usage(_("Usage: ll-builder extract [OPTIONS] LAYER DIR"));
    buildExtract->add_option("LAYER", extractOpts.layerFile, _("Layer file path"))
      ->required()
      ->check(CLI::ExistingFile);
    buildExtract->add_option("DIR", extractOpts.dir, _("Destination directory"))
      ->type_name("DIR")
      ->required();
    // add builder clean
    auto buildClean = commandParser.add_subcommand("clean", _("Clean build artifacts"));
    buildClean->usage(_("Usage: ll-builder clean"));
    buildClean->add_option("-f, --file", filePath, _("File path of the linglong.yaml"))
      ->type_name("FILE")
      ->check(CLI::ExistingFile);

    auto *buildRepo = linglong::common::cli::addRepoCommand(commandParser,
                                                            repoCmdOpts.repoOptions,
                                                            _("Managing remote repositories"),
                                                            validatorString,
                                                            "ll-builder");

    CLI11_PARSE(commandParser, argc, argv);

    if (versionFlag) {
        std::cout << _("linyaps build tool version ") << linglong::common::versionFull()
                  << std::endl;
        return 0;
    }

    if (verbose > 0) {
        linglong::utils::log::setLogLevel(linglong::utils::log::LogLevel::Debug);
    }
    if (verbose > 1) {
        ::setenv("LINYAPS_BACKTRACE", "1", 1);
    }

    // command which runs container need run in new user namespace and mount namespace
    if (buildBuilder->parsed() || buildExport->parsed() || buildRun->parsed()) {
        auto res = linglong::utils::needRunInNamespace();
        if (!res) {
            LogE("failed to check need run in namespace {}", res.error());
            return -1;
        }

        std::optional<uid_t> uid, gid;
        if (buildRun->parsed()) {
            uid = geteuid();
            gid = getegid();
        }

        if (*res) {
            auto res = linglong::utils::runInNamespace(argc, argv, uid, gid);
            if (!res) {
                LogE("failed to run in namespace {}", res.error());
                return -1;
            }
            return *res;
        }
    }

    linglong::utils::checkPauseDebugger();

    if (buildCreate->parsed()) {
        return handleCreate(createOpts);
    }

    if (buildExtract->parsed()) {
        return handleExtract(extractOpts);
    }

    // following command need repo
    auto builderCfg = linglong::builder::loadConfig();
    if (!builderCfg) {
        LogE("failed to load build config {}", builderCfg.error());
        return -1;
    }

    auto repoCfg = linglong::repo::loadConfig(
      { builderCfg->repo + "/config.yaml", LINGLONG_DATA_DIR "/config.yaml" });
    if (!repoCfg) {
        LogE("{}", repoCfg.error());
        return -1;
    }

    auto result = linglong::repo::tryMigrate(builderCfg->repo, *repoCfg);
    if (result == linglong::repo::MigrateResult::Failed) {
        if (!backupFailedMigrationRepo(builderCfg->repo)) {
            return -1;
        }
    }

    std::filesystem::path repoRoot(builderCfg->repo);
    auto res = linglong::utils::ensureDirectory(repoRoot);
    if (!res) {
        LogE("failed to create the repository of builder: {}", res.error());
        return -1;
    }

    auto repo = linglong::repo::OSTreeRepo::create(repoRoot, *repoCfg);
    if (!repo) {
        LogE("failed to create ostree repo {}", repo.error());
        return -1;
    }

    if (buildRepo->parsed()) {
        linglong::cli::CLIPrinter printer;
        linglong::common::cli::RepoConfigBackend backend{
            .getConfig =
              [&repo]() -> linglong::utils::error::Result<linglong::api::types::v1::RepoConfigV2> {
                LINGLONG_TRACE("get builder repo config");

                return (*repo)->getConfig();
            },
            .setConfig = [&repo](const linglong::api::types::v1::RepoConfigV2 &cfg)
              -> linglong::utils::error::Result<void> {
                LINGLONG_TRACE("set builder repo config");

                auto ret = (*repo)->setConfig(cfg);
                if (!ret) {
                    return LINGLONG_ERR(ret);
                }
                return LINGLONG_OK;
            },
        };
        auto ret =
          linglong::common::cli::handleRepoCommand(buildRepo,
                                                   repoCmdOpts.repoOptions,
                                                   backend,
                                                   { .showConfig = [&printer](const auto &cfg) {
                                                       printer.printRepoConfig(cfg);
                                                   } });
        if (!ret) {
            printer.printErr(ret.error());
            return -1;
        }

        return 0;
    }

    if (buildImportUab->parsed()) {
        return handleImportUAB(**repo, importUABOpts);
    }

    if (buildImport->parsed()) {
        return handleImport(**repo, importOpts);
    }

    if (buildImportDir->parsed()) {
        return handleImportDir(**repo, importDirOpts);
    }

    if (buildList->parsed()) {
        return handleList(**repo, listOpts);
    }

    if (buildRemove->parsed()) {
        return handleRemove(**repo, removeOpts);
    }

    // following command need builder
    auto ociRuntimeCLI = qgetenv("LINGLONG_OCI_RUNTIME");
    if (ociRuntimeCLI.isEmpty()) {
        ociRuntimeCLI = LINGLONG_DEFAULT_OCI_RUNTIME;
    }

    auto path = QStandardPaths::findExecutable(ociRuntimeCLI);
    if (path.isEmpty()) {
        LogE("{} not found", ociRuntimeCLI.toStdString());
        return -1;
    }

    auto ociRuntime = ocppi::cli::crun::Crun::New(path.toStdString());
    if (!ociRuntime.has_value()) {
        std::rethrow_exception(ociRuntime.error());
    }

    auto containerBuilder = std::make_unique<linglong::runtime::ContainerBuilder>(**ociRuntime);

    // use the current directory as the project(working) directory
    std::error_code ec;
    auto cwd = std::filesystem::current_path(ec);
    if (ec) {
        LogE("invalid current directory: {}", ec.message());
        return -1;
    }

    if (buildClean->parsed()) {
        linglong::builder::Builder builder(std::nullopt,
                                           cwd,
                                           **repo,
                                           *containerBuilder,
                                           *builderCfg);
        return handleClean(builder, cleanOpts);
    }

    auto projectYamlPath = linglong::builder::getProjectYamlPath(cwd, filePath);
    if (projectYamlPath
        && std::mismatch(cwd.begin(), cwd.end(), projectYamlPath->begin(), projectYamlPath->end())
             .first
          != cwd.end()) {
        LogE("the project file {} is not under the current working directory {}",
             projectYamlPath->string(),
             cwd.string());
        return -1;
    }

    std::optional<linglong::api::types::v1::BuilderProject> project;
    if (projectYamlPath && std::filesystem::exists(*projectYamlPath, ec)) {
        auto projectRet = parseProjectConfig(*projectYamlPath);
        if (!projectRet) {
            LogE("{}", projectRet.error());
            return -1;
        }

        project = std::move(projectRet).value();
    }

    linglong::builder::Builder builder(project, cwd, **repo, *containerBuilder, *builderCfg);

    if (project) {
        builder.projectYamlFile = projectYamlPath->string();
    }

    if (buildExport->parsed()) {
        return handleExport(builder, exportOpts);
    }

    if (!project) {
        LogE("the project file is not found");
        return -1;
    }

    if (generateLock->parsed()) {
        return handleProjectLock(builder, linglong::builder::ProjectLockMode::Generate);
    }

    if (updateLock->parsed()) {
        return handleProjectLock(builder, linglong::builder::ProjectLockMode::Update);
    }

    if (buildPush->parsed()) {
        if (!pushModule.empty()) {
            pushOpts.pushModules = { pushModule };
        } else {
            pushOpts.pushModules = getProjectModule(*project);
        }
        return handlePush(builder, pushOpts);
    }

    if (buildBuilder->parsed()) {
        return handleBuild(builder, buildOpts);
    }

    if (buildRun->parsed()) {
        return handleRun(builder, runOpts);
    }

    std::cout << commandParser.help("", CLI::AppFormatMode::All);

    return 0;
}
