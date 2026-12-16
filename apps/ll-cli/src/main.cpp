/*
 * SPDX-FileCopyrightText: 2022 - 2026 UnionTech Software Technology Co., Ltd.
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */
#include "configure.h"
#include "linglong/cli/cli.h"
#include "linglong/cli/cli_printer.h"
#include "linglong/cli/dbus_notifier.h"
#include "linglong/cli/dummy_notifier.h"
#include "linglong/cli/json_printer.h"
#include "linglong/cli/terminal_notifier.h"
#include "linglong/common/error.h"
#include "linglong/common/global/initialize.h"
#include "linglong/common/version.h"
#include "linglong/runtime/container_builder.h"
#include "linglong/utils/finally/finally.h"
#include "linglong/utils/gettext.h"
#include "linglong/utils/log/log.h"
#include "ocppi/cli/crun/Crun.hpp"
#include "transform_old_exec.h"

#include <CLI/CLI.hpp>
#include <sys/file.h>

#include <QDBusConnection>
#include <QDBusMetaType>
#include <QDBusObjectPath>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QtGlobal>

#include <algorithm>
#include <functional>
#include <map>
#include <memory>
#include <thread>

#include <fcntl.h>
#include <signal.h>
#include <unistd.h>
#include <wordexp.h>

using namespace linglong::utils::error;
using namespace linglong::package;
using namespace linglong::cli;

namespace {

// Validator for string inputs
CLI::Validator validatorString{
    [](const std::string &parameter) {
        if (parameter.empty()) {
            return std::string{ _(
              "Input parameter is empty, please input valid parameter instead") };
        }
        return std::string();
    },
    ""
};

CLI::Validator validatorDBusBusList{ [](const std::string &parameter) {
                                        auto result = parseDBusProxyBusList(parameter);
                                        if (!result) {
                                            return result.error().message();
                                        }
                                        return std::string();
                                    },
                                     "" };

CLI::Validator validatorDBusBusPolicy{ [](const std::string &parameter) {
                                          auto result = parseDBusBusPolicy(parameter);
                                          if (!result) {
                                              return result.error().message();
                                          }
                                          return std::string();
                                      },
                                       "" };

// Function to add the run subcommand
void addRunCommand(CLI::App &commandParser, RunOptions &runOptions, const std::string &group)
{
    auto *cliRun =
      commandParser.add_subcommand("run", _("Run an application"))->group(group)->fallthrough();

    // add sub command run options
    cliRun->add_option("APP", runOptions.appid, _("Specify the application ID"))
      ->required()
      ->check(validatorString);
    cliRun->usage(_(R"(Usage: ll-cli run [OPTIONS] APP [COMMAND...]

Example:
# run application by appid
ll-cli run org.deepin.demo
# execute commands in the container rather than running the application
ll-cli run org.deepin.demo bash
ll-cli run org.deepin.demo -- bash
ll-cli run org.deepin.demo -- bash -x /path/to/bash/script)"));
    cliRun
      ->add_option("--file",
                   runOptions.filePaths,
                   _("Pass file to applications running in a sandbox"))
      ->type_name("FILE")
      ->expected(0, -1);
    cliRun
      ->add_option("--url", runOptions.fileUrls, _("Pass url to applications running in a sandbox"))
      ->type_name("URL")
      ->expected(0, -1);
    cliRun->add_option("--env", runOptions.envs, _("Set environment variables for the application"))
      ->type_name("ENV")
      // vector parameter allow extra args by default, but we don't want it
      ->allow_extra_args(false)
      ->check([](const std::string &env) -> std::string {
          if (env.find('=') == std::string::npos) {
              return std::string{ _(
                "Input parameter is invalid, please input valid parameter instead") };
          }

          return {};
      });
    cliRun
      ->add_option("--base", runOptions.base, _("Specify the base used by the application to run"))
      ->type_name("REF")
      ->check(validatorString);
    cliRun
      ->add_option("--runtime",
                   runOptions.runtime,
                   _("Specify the runtime used by the application to run"))
      ->type_name("REF")
      ->check(validatorString);
    cliRun
      ->add_option("--workdir",
                   runOptions.workdir,
                   _("Specify the working directory where the application runs"))
      ->type_name("PATH");
    cliRun
      ->add_option("--extensions",
                   runOptions.extensions,
                   _("Specify extension(s) used by the application to run"))
      ->type_name("REF")
      ->delimiter(',')          // 支持以逗号分隔
      ->allow_extra_args(false) // 避免吞掉后面的参数
      ->check(validatorString);
    cliRun
      ->add_flag("--enable-xdp{false},!--disable-xdp{true}",
                 runOptions.disableXdp,
                 _("Enable or disable xdg-desktop-portal related integration inside the sandbox"))
      ->take_last();
    cliRun
      ->add_flag("--enable-pipewire",
                 runOptions.enablePipewireSocketMount,
                 _("Enable PipeWire socket mount inside the sandbox"))
      ->take_last();
    cliRun
      ->add_flag("--enable-atspi",
                 runOptions.enableAtSpiSocketMount,
                 _("Enable AT SPI socket mount inside the sandbox"))
      ->take_last();
    cliRun->add_option("--run-context", runOptions.runContext, _("Run context json string"))
      ->group("");
    cliRun
      ->add_flag("--privileged", runOptions.privileged, _("Run the application in privileged mode"))
      ->group("");
    cliRun->add_option("--caps-add", runOptions.capsAdd, _("Add capabilities to the application"))
      ->delimiter(',')
      ->allow_extra_args(false)
      ->group("");
    runOptions.addCdiOptions(*cliRun);
    const std::map<std::string, linglong::api::types::v1::DeviceOption> deviceOptionMap = {
        { "passthru", linglong::api::types::v1::DeviceOption::Passthru },
    };
    cliRun->add_option("--device-mode", runOptions.deviceOptions, _("Add device options"))
      ->delimiter(',')
      ->transform(CLI::CheckedTransformer(deviceOptionMap, CLI::ignore_case))
      ->allow_extra_args(false);
    cliRun
      ->add_option("--instance",
                   runOptions.instance,
                   _("Specify the container instance name for reuse or identification"))
      ->type_name("NAME")
      ->check(validatorString);

    cliRun
      ->add_option("--enable-dbus-proxy",
                   runOptions.dbus.enableProxy,
                   _("Enable xdg-dbus-proxy for comma-separated buses (session,system)"))
      ->type_name("system,session")
      ->expected(1)
      ->allow_extra_args(false)
      ->check(validatorDBusBusList);
    cliRun
      ->add_option("--disable-dbus-proxy",
                   runOptions.dbus.disableProxy,
                   _("Disable xdg-dbus-proxy for comma-separated buses (session,system)"))
      ->type_name("system,session")
      ->expected(1)
      ->allow_extra_args(false)
      ->check(validatorDBusBusList);
    cliRun
      ->add_option("--session-bus-policy",
                   runOptions.dbus.sessionPolicy,
                   _("Configure session bus proxy policy using comma-separated ACTION:VALUE "
                     "entries"))
      ->type_name("ACTION:VALUE,...")
      ->expected(1)
      ->allow_extra_args(false)
      ->check(validatorDBusBusPolicy);
    cliRun
      ->add_option("--system-bus-policy",
                   runOptions.dbus.systemPolicy,
                   _("Configure system bus proxy policy using comma-separated ACTION:VALUE "
                     "entries"))
      ->type_name("ACTION:VALUE,...")
      ->expected(1)
      ->allow_extra_args(false)
      ->check(validatorDBusBusPolicy);
    cliRun
      ->add_flag("--dbus-verbose",
                 runOptions.dbus.verbose,
                 _("Enable xdg-dbus-proxy message logging for session and system buses"))
      ->take_last();
    auto *debugOpt =
      cliRun->add_flag("--debug", runOptions.debug, _("Run the application under gdbserver"));
    cliRun
      ->add_option("--debug-listen",
                   runOptions.debugListen,
                   _("Specify the gdbserver listen address"))
      ->type_name("ADDR")
      ->check(validatorString)
      ->capture_default_str()
      ->needs(debugOpt);
    cliRun
      ->add_option("--debug-debuginfod",
                   runOptions.debugDebuginfod,
                   _("Specify debuginfod urls for debugging"))
      ->type_name("URLS")
      ->check(validatorString)
      ->needs(debugOpt);
    cliRun
      ->add_option("--debug-symbol-dir",
                   runOptions.debugSymbolDir,
                   _("Specify the directory used by gdb to load debug symbols"))
      ->type_name("DIR")
      ->check(validatorString)
      ->needs(debugOpt);
    cliRun->add_option("COMMAND", runOptions.commands, _("Run commands in a running sandbox"));
}

// Function to add the ps subcommand
void addPsCommand(CLI::App &commandParser, PsOptions &psOptions, const std::string &group)
{
    auto *cliPs = commandParser.add_subcommand("ps", _("List running applications"))
                    ->fallthrough()
                    ->group(group);
    cliPs->add_flag("--no-truncated", psOptions.noTruncate, _("Do not truncate container IDs"));
    cliPs->usage(_("Usage: ll-cli ps [OPTIONS]"));
}

// Function to add the exec subcommand
void addEnterCommand(CLI::App &commandParser, EnterOptions &enterOptions, const std::string &group)
{

    auto *cliEnter =
      commandParser
        .add_subcommand("enter", _("Enter the namespace where the application is running"))
        ->fallthrough()
        ->group(group);
    cliEnter
      ->add_option("INSTANCE",
                   enterOptions.instance,
                   _("Specify the application running instance(you can get it by ps command)"))
      ->required()
      ->check(validatorString);
    cliEnter
      ->add_option("--working-directory", enterOptions.workDir, _("Specify working directory"))
      ->type_name("PATH")
      ->check(CLI::ExistingDirectory);
    cliEnter->add_option("COMMAND", enterOptions.commands, _("Run commands in a running sandbox"));
}

// Function to add the kill subcommand
void addKillCommand(CLI::App &commandParser, KillOptions &killOptions, const std::string &group)
{
    auto *cliKill = commandParser.add_subcommand("kill", _("Stop running applications"))
                      ->group(group)
                      ->fallthrough();
    cliKill->usage(_("Usage: ll-cli kill [OPTIONS] APP"));
    cliKill
      ->add_option("-s,--signal",
                   killOptions.signal,
                   _("Specify the signal to send to the application"))
      ->default_val("SIGTERM");
    cliKill->add_option("APP", killOptions.appid, _("Specify the running application"))
      ->required()
      ->check(validatorString);
}

// Function to add the install subcommand
void addInstallCommand(CLI::App &commandParser,
                       InstallOptions &installOptions,
                       const std::string &group)
{
    auto *cliInstall =
      commandParser.add_subcommand("install", _("Installing an application or runtime"))
        ->group(group)
        ->fallthrough();
    cliInstall->usage(_(R"(Usage: ll-cli install [OPTIONS] APP

Example:
# install application by appid
ll-cli install org.deepin.demo
# install application by linyaps layer
ll-cli install ./demo_0.0.0.1_x86_64_binary.layer
# install application by linyaps uab
ll-cli install ./demo_x86_64_0.0.0.1_main.uab
# install specified module of the appid
ll-cli install org.deepin.demo --module=binary
# install specified version of the appid
ll-cli install org.deepin.demo/0.0.0.1
# install application by detailed reference
ll-cli install stable:org.deepin.demo/0.0.0.1/x86_64
    )"));
    cliInstall
      ->add_option("APP",
                   installOptions.appid,
                   _("Specify the application ID, and it can also be a .uab or .layer file"))
      ->required()
      ->check(validatorString);
    cliInstall->add_option("--module", installOptions.module, _("Install a specify module"))
      ->type_name("MODULE")
      ->check(validatorString);
    cliInstall->add_option("--repo", installOptions.repo, _("Install from a specific repo"))
      ->type_name("REPO")
      ->check(validatorString);
    cliInstall->add_flag("--force", installOptions.forceOpt, _("Force install the application"));
    cliInstall->add_flag("-y",
                         installOptions.confirmOpt,
                         _("Automatically answer yes to all questions"));
    cliInstall->add_flag("--no-auto-prune",
                         installOptions.noAutoPrune,
                         _("Do not automatically remove unused dependencies"));
}

// Function to add the uninstall subcommand
void addUninstallCommand(CLI::App &commandParser,
                         UninstallOptions &uninstallOptions,
                         const std::string &group)
{
    auto *cliUninstall =
      commandParser.add_subcommand("uninstall", _("Uninstall the application or runtimes"))
        ->group(group)
        ->fallthrough();
    cliUninstall->usage(_("Usage: ll-cli uninstall [OPTIONS] APP"));
    cliUninstall->add_option("APP", uninstallOptions.appid, _("Specify the applications ID"))
      ->required()
      ->check(validatorString);
    cliUninstall->add_option("--module", uninstallOptions.module, _("Uninstall a specify module"))
      ->type_name("MODULE")
      ->check(validatorString);
    cliUninstall->add_flag("--force",
                           uninstallOptions.forceOpt,
                           _("Force uninstall base or runtime"));
    cliUninstall->add_flag("--no-auto-prune",
                           uninstallOptions.noAutoPrune,
                           _("Do not automatically remove unused dependencies"));

    // below options are used for compatibility with old ll-cli
    const auto &pruneDescription = std::string{ _("Remove all unused modules") };
    [[maybe_unused]] auto *pruneFlag =
      cliUninstall->add_flag("--prune", pruneDescription)->group("");

    const auto &allDescription = std::string{ _("Uninstall all modules") };
    [[maybe_unused]] auto *allFlag = cliUninstall->add_flag("--all", allDescription)->group("");
}

// Function to add the upgrade subcommand
void addUpgradeCommand(CLI::App &commandParser,
                       UpgradeOptions &upgradeOptions,
                       const std::string &group)
{
    auto *cliUpgrade =
      commandParser.add_subcommand("upgrade", _("Upgrade the application or runtimes"))
        ->group(group)
        ->fallthrough();
    cliUpgrade->usage(_("Usage: ll-cli upgrade [OPTIONS] [APP]"));
    cliUpgrade
      ->add_option("APP",
                   upgradeOptions.appid,
                   _("Specify the application ID. If it not be specified, all "
                     "applications will be upgraded"))
      ->check(validatorString);
    cliUpgrade->add_flag("--deps-only",
                         upgradeOptions.depsOnly,
                         _("Only upgrade dependencies of application"));
    cliUpgrade->add_flag("--no-auto-prune",
                         upgradeOptions.noAutoPrune,
                         _("Do not automatically remove unused dependencies"));
}

// Function to add the search subcommand
void addSearchCommand(CLI::App &commandParser,
                      SearchOptions &searchOptions,
                      const std::string &group)
{
    auto *cliSearch = commandParser
                        .add_subcommand("search",
                                        _("Search the applications/runtimes containing the "
                                          "specified text from the remote repository"))
                        ->fallthrough()
                        ->group(group);
    cliSearch->usage(_(R"(Usage: ll-cli search [OPTIONS] KEYWORDS

Example:
# find remotely application(s), base(s) or runtime(s) by keywords
ll-cli search org.deepin.demo
# find all of app of remote
ll-cli search .
# find all of base(s) of remote
ll-cli search . --type=base
# find all of runtime(s) of remote
ll-cli search . --type=runtime)"));
    cliSearch->add_option("KEYWORDS", searchOptions.appid, _("Specify the Keywords"))
      ->required()
      ->check(validatorString);
    cliSearch
      ->add_option(
        "--type",
        searchOptions.type,
        _(R"(Filter result with specify type. One of "runtime", "base", "app" or "all")"))
      ->type_name("TYPE")
      ->capture_default_str()
      ->check(validatorString);
    cliSearch->add_option("--repo", searchOptions.repo, _("Specify the repo"))
      ->type_name("REPO")
      ->check(validatorString);
    cliSearch->add_flag("--dev",
                        searchOptions.showDevel,
                        _("Include develop application in result"));
    cliSearch->add_flag("--show-all-version",
                        searchOptions.showAllVersion,
                        _("Show all versions of an application(s), base(s) or runtime(s)"));
}

// Function to add the list subcommand
void addListCommand(CLI::App &commandParser, ListOptions &listOptions, const std::string &group)
{
    auto *cliList =
      commandParser
        .add_subcommand("list", _("List installed application(s), base(s) or runtime(s)"))
        ->fallthrough()
        ->group(group);
    cliList->usage(_(R"(Usage: ll-cli list [OPTIONS]

Example:
# show installed application(s), base(s) or runtime(s)
ll-cli list
# show installed base(s)
ll-cli list --type=base
# show installed runtime(s)
ll-cli list --type=runtime
# show the latest version list of the currently installed application(s)
ll-cli list --upgradable
)"));
    cliList
      ->add_option(
        "--type",
        listOptions.type,
        _(R"(Filter result with specify type. One of "runtime", "base", "app" or "all")"))
      ->type_name("TYPE")
      ->capture_default_str()
      ->check(validatorString);
    cliList->add_flag("--upgradable",
                      listOptions.showUpgradeList,
                      _("Show the list of latest version of the currently installed "
                        "application(s), base(s) or runtime(s)"));
}

// Function to add the analyze size subcommand
void addAnalyzeSizeCommand(CLI::App &cliAnalyze, SizeOptions &sizeOptions)
{
    auto *cliSize =
      cliAnalyze.add_subcommand("size", _("Show installed module sizes and repository real size"))
        ->fallthrough();
    cliSize->usage(_(R"(Usage: ll-cli analyze size [OPTIONS]

Example:
# show installed module sizes
ll-cli analyze size
)"));
    cliSize
      ->add_option(
        "--sort",
        sizeOptions.sortBy,
        _(R"(Sort result by specify field. One of "actual", "logical", "exclusive", "shared" or "id")"))
      ->type_name("FIELD")
      ->capture_default_str()
      ->check(CLI::IsMember({ "actual", "logical", "exclusive", "shared", "id" }));
    cliSize->add_flag("--asc", sizeOptions.ascending, _("Sort in ascending order"));
}

// Function to add the analyze subcommands
void addAnalyzeCommand(CLI::App &commandParser,
                       SizeOptions &sizeOptions,
                       DependsOptions &dependsOptions,
                       const std::string &group)
{
    auto *cliAnalyze = commandParser.add_subcommand("analyze", _("Analyze installed applications"))
                         ->group(group)
                         ->fallthrough()
                         ->usage(_("Usage: ll-cli analyze SUBCOMMAND [OPTIONS]"));
    cliAnalyze->require_subcommand(1);

    addAnalyzeSizeCommand(*cliAnalyze, sizeOptions);

    auto *cliDepends =
      cliAnalyze->add_subcommand("depends", _("Display installed application dependency tree"))
        ->fallthrough();
    cliDepends->usage(_(R"(Usage: ll-cli analyze depends [APP]

Example:
# show dependency tree for all installed application(s)
ll-cli analyze depends
# show dependency tree for an installed application
ll-cli analyze depends org.deepin.demo
)"));
    cliDepends->add_option("APP", dependsOptions.appid, _("Specify the installed application ID"))
      ->check(validatorString);
}

// Function to add the info subcommand
void addInfoCommand(CLI::App &commandParser, InfoOptions &infoOptions, const std::string &group)
{
    auto *cliInfo =
      commandParser
        .add_subcommand("info", _("Display information about installed apps or runtimes"))
        ->fallthrough()
        ->group(group);
    cliInfo->usage(_("Usage: ll-cli info [OPTIONS] APP"));
    cliInfo
      ->add_option("APP",
                   infoOptions.appid,
                   _("Specify the application ID, and it can also be a .layer file"))
      ->required()
      ->check(validatorString);
}

// Function to add the content subcommand
void addContentCommand(CLI::App &commandParser,
                       ContentOptions &contentOptions,
                       const std::string &group)
{
    auto *cliContent =
      commandParser
        .add_subcommand("content", _("Display the exported files of installed application"))
        ->fallthrough()
        ->group(group);
    cliContent->usage(_("Usage: ll-cli content [OPTIONS] APP"));
    cliContent->add_option("APP", contentOptions.appid, _("Specify the installed application ID"))
      ->required()
      ->check(validatorString);
}

// Function to add the prune subcommand
void addPruneCommand(CLI::App &commandParser, const std::string &group)
{
    commandParser.add_subcommand("prune", _("Remove the unused base or runtime"))
      ->group(group)
      ->fallthrough()
      ->usage(_("Usage: ll-cli prune [OPTIONS]"));
}

// Function to add the inspect subcommand
void addInspectCommand(CLI::App &commandParser,
                       InspectOptions &inspectOptions,
                       const std::string &group)
{
    auto *cliInspect =
      commandParser
        .add_subcommand("inspect",
                        _("Display the inspect information of the installed application"))
        ->group(group)
        ->fallthrough()
        ->usage(_("Usage: ll-cli inspect SUBCOMMAND [OPTIONS]"));

    cliInspect->require_subcommand(1);

    // 创建 inspect dir 子命令
    auto *cliInspectDir = cliInspect->add_subcommand(
      "dir",
      _("Display the data(bundle) directory of the installed(running) application"));
    cliInspectDir->usage(_("Usage: ll-cli inspect dir [OPTIONS] APP"));
    cliInspectDir
      ->add_option("APP",
                   inspectOptions.appid,
                   _("Specify the application ID, and it can also be reference"))
      ->required()
      ->check(validatorString);
    cliInspectDir
      ->add_option("-t, --type",
                   inspectOptions.dirType,
                   _("Specify the directory type (layer or bundle),the default is layer"))
      ->type_name("TYPE")
      ->capture_default_str()
      ->check(validatorString);
    cliInspectDir
      ->add_option("-m, --module",
                   inspectOptions.module,
                   _("Specify the module type (binary or develop). Only works when type is layer"))
      ->check(validatorString);

    auto *cliInspectRemoteInfo = cliInspect->add_subcommand(
      "remote-info",
      _("Display package information fetched from the remote repository"));
    cliInspectRemoteInfo->usage(_("Usage: ll-cli inspect remote-info [OPTIONS] REF"));
    cliInspectRemoteInfo
      ->add_option("REF", inspectOptions.appid, _("Specify the application reference"))
      ->required()
      ->check(validatorString);
    cliInspectRemoteInfo->add_option("--repo", inspectOptions.repo, _("Specify the repo"))
      ->type_name("REPO")
      ->check(validatorString);
}

} // namespace

int runCliApplication(int argc, char **mainArgv)
{
    CLI::App commandParser{ _(
      "linyaps CLI\n"
      "A CLI program to run application and manage application and runtime\n") };
    auto argv = commandParser.ensure_utf8(mainArgv);
    if (argc == 1) {
        std::cout << commandParser.help() << std::endl;
        return 0;
    }

    commandParser.get_help_ptr()->description(_("Print this help message and exit"));
    commandParser.set_help_all_flag("--help-all", _("Expand all help"));
    commandParser.usage(_("Usage: ll-cli [OPTIONS] [SUBCOMMAND]"));
    commandParser.footer(_(R"(If you found any problems during use,
You can report bugs to the linyaps team under this project: https://github.com/OpenAtom-Linyaps/linyaps/issues)"));

    // group empty will hide command
    constexpr auto CliHiddenGroup = "";

    // version flag
    const auto &versionDescription = std::string{ _("Show version") };
    auto *versionFlag = commandParser.add_flag("--version", versionDescription);

    // no-dbus flag
    const auto &noDBusDescription = std::string{ _(
      "Use peer to peer DBus, this is used only in case that DBus daemon is not available") };
    auto *noDBusFlag =
      commandParser.add_flag("--no-dbus", noDBusDescription)->group(CliHiddenGroup);

    // json flag
    const auto &jsonDescription = std::string{ _("Use json format to output result") };
    auto *jsonFlag = commandParser.add_flag("--json", jsonDescription);

    // verbose flag
    GlobalOptions globalOptions{ .verbose = 0, .noProgress = false };
    commandParser.add_flag("-v,--verbose",
                           globalOptions.verbose,
                           _("Increase debugging verbosity; repeatable.\n"
                             "-v outputs debug information; -vv also enables backtrace"));
    commandParser.add_flag("--no-progress",
                           globalOptions.noProgress,
                           _("Don't output progress information"));

    // subcommand options
    RunOptions runOptions{};
    EnterOptions enterOptions{};
    KillOptions killOptions{};
    PsOptions psOptions{};
    InstallOptions installOptions{};
    UpgradeOptions upgradeOptions{};
    SearchOptions searchOptions{};
    UninstallOptions uninstallOptions{};
    ListOptions listOptions{};
    SizeOptions sizeOptions{};
    DependsOptions dependsOptions{};
    InfoOptions infoOptions{};
    ContentOptions contentOptions{};
    linglong::common::cli::RepoOptions repoOptions{};
    InspectOptions inspectOptions{};

    // groups for subcommands
    auto *CliBuildInGroup = _("Managing installed applications and runtimes");
    auto *CliAppManagingGroup = _("Managing running applications");
    auto *CliSearchGroup = _("Finding applications and runtimes");
    auto *CliRepoGroup = _("Managing remote repositories");

    // add all subcommands using the new functions
    addRunCommand(commandParser, runOptions, CliAppManagingGroup);
    addPsCommand(commandParser, psOptions, CliAppManagingGroup);
    addEnterCommand(commandParser, enterOptions, CliAppManagingGroup);
    addKillCommand(commandParser, killOptions, CliAppManagingGroup);
    addInstallCommand(commandParser, installOptions, CliBuildInGroup);
    addUninstallCommand(commandParser, uninstallOptions, CliBuildInGroup);
    addUpgradeCommand(commandParser, upgradeOptions, CliBuildInGroup);
    addSearchCommand(commandParser, searchOptions, CliSearchGroup);
    addListCommand(commandParser, listOptions, CliBuildInGroup);
    addAnalyzeCommand(commandParser, sizeOptions, dependsOptions, CliBuildInGroup);
    linglong::common::cli::addRepoCommand(commandParser,
                                          repoOptions,
                                          CliRepoGroup,
                                          validatorString,
                                          "ll-cli");
    addInfoCommand(commandParser, infoOptions, CliBuildInGroup);
    addContentCommand(commandParser, contentOptions, CliBuildInGroup);
    addPruneCommand(commandParser, CliAppManagingGroup);
    addInspectCommand(commandParser, inspectOptions, CliHiddenGroup);

    auto res = transformOldExec(argc, argv);
    CLI11_PARSE(commandParser, std::move(res));

    // print version if --version flag is set
    if (*versionFlag) {
        if (*jsonFlag) {
            std::cout << nlohmann::json{ { "version", linglong::common::versionFull() } }
                      << std::endl;
        } else {
            std::cout << _("linyaps CLI version ") << linglong::common::versionFull() << std::endl;
        }
        return 0;
    }
    // set log level if --verbose flag is set
    if (globalOptions.verbose) {
        linglong::utils::log::setLogLevel(linglong::utils::log::LogLevel::Debug);
    }
    if (globalOptions.verbose > 1) {
        ::setenv("LINYAPS_BACKTRACE", "1", 1);
    }

    // create printer
    std::unique_ptr<Printer> printer;
    if (*jsonFlag) {
        printer = std::make_unique<JSONPrinter>();
    } else {
        printer = std::make_unique<CLIPrinter>();
    }

    // get oci runtime
    auto ociRuntimeCLI = qgetenv("LINGLONG_OCI_RUNTIME");
    if (ociRuntimeCLI.isEmpty()) {
        ociRuntimeCLI = LINGLONG_DEFAULT_OCI_RUNTIME;
    }

    // check oci runtime
    auto path = QStandardPaths::findExecutable(ociRuntimeCLI, { BINDIR });
    if (path.isEmpty()) {
        LogE("{} not found", ociRuntimeCLI.toStdString());
        return -1;
    }

    // create oci runtime
    auto ociRuntime = ocppi::cli::crun::Crun::New(path.toStdString());
    if (!ociRuntime) {
        std::rethrow_exception(ociRuntime.error());
    }

    // create container builder
    auto containerBuilder = std::make_unique<linglong::runtime::ContainerBuilder>(**ociRuntime);

    // create notifier
    std::unique_ptr<InteractiveNotifier> notifier{ nullptr };

    // if ll-cli is running in tty, should use terminalNotifier.
    if (::isatty(STDIN_FILENO) != 0 && ::isatty(STDOUT_FILENO) != 0) {
        notifier = std::make_unique<TerminalNotifier>();
    } else {
        try {
            notifier = std::make_unique<DBusNotifier>();
        } catch (std::runtime_error &err) {
            LogW("initialize DBus notifier failed: {} try to fallback to terminal notifier.",
                 err.what());
        }
    }

    if (!notifier) {
        LogW("Using DummyNotifier, expected interactions and prompts will not be displayed.");
        notifier = std::make_unique<linglong::cli::DummyNotifier>();
    }

    const bool peerMode = noDBusFlag->count() > 0;
    // create cli
    auto *cli = new linglong::cli::Cli(*printer,
                                       **ociRuntime,
                                       *containerBuilder,
                                       peerMode,
                                       std::move(notifier),
                                       QCoreApplication::instance());
    cli->setGlobalOptions(std::move(globalOptions));

    // connect signal
    if (QObject::connect(QCoreApplication::instance(),
                         &QCoreApplication::aboutToQuit,
                         cli,
                         &Cli::cancelCurrentTask)
        == nullptr) {
        LogE("failed to connect signal: aboutToQuit");
        return -1;
    }

    // get subcommands
    const auto &commands = commandParser.get_subcommands();
    auto ret = std::find_if(commands.begin(), commands.end(), [](CLI::App *app) {
        return app->parsed();
    });

    // if no subcommand is set, print help
    if (ret == commands.end()) {
        std::cout << commandParser.help("", CLI::AppFormatMode::All);
        return -1;
    }

    // get subcommand name
    const auto &name = (*ret)->get_name();
    int result = -1;
    // call corresponding function according to subcommand name and pass corresponding options
    if (name == "run") {
        if (runOptions.runContext) {
            result = cli->runWithContext(runOptions);
        } else {
            result = cli->run(runOptions);
        }
    } else if (name == "enter") {
        result = cli->enter(enterOptions);
    } else if (name == "ps") {
        result = cli->ps(psOptions);
    } else if (name == "kill") {
        result = cli->kill(killOptions);
    } else if (name == "install") {
        result = cli->install(installOptions);
    } else if (name == "upgrade") {
        result = cli->upgrade(upgradeOptions);
    } else if (name == "search") {
        result = cli->search(searchOptions);
    } else if (name == "uninstall") {
        result = cli->uninstall(uninstallOptions);
    } else if (name == "list") {
        result = cli->list(listOptions);
    } else if (name == "analyze") {
        const auto &subcommands = (*ret)->get_subcommands();
        auto subcommand = std::find_if(subcommands.begin(), subcommands.end(), [](CLI::App *app) {
            return app->parsed();
        });
        if (subcommand != subcommands.end()) {
            const auto &subcommandName = (*subcommand)->get_name();
            if (subcommandName == "size") {
                result = cli->size(sizeOptions);
            } else if (subcommandName == "depends") {
                result = cli->depends(dependsOptions);
            }
        }
    } else if (name == "info") {
        result = cli->info(infoOptions);
    } else if (name == "content") {
        result = cli->content(contentOptions);
    } else if (name == "prune") {
        result = cli->prune();
    } else if (name == "inspect") {
        result = cli->inspect(*ret, inspectOptions);
    } else if (name == "repo") {
        result = cli->repo(*ret, repoOptions);
    } else {
        // if subcommand name is not found, print help
        std::cout << commandParser.help("", CLI::AppFormatMode::All);
        return -1;
    }
    // return result
    return result;
}

int main(int argc, char **argv)
{
    qDBusRegisterMetaType<QDBusObjectPath>();

    // bind text domain
    bindtextdomain(PACKAGE_LOCALE_DOMAIN, PACKAGE_LOCALE_DIR);
    // text domain
    textdomain(PACKAGE_LOCALE_DOMAIN);

    QCoreApplication app(argc, argv);
    // application initialize
    linglong::common::global::applicationInitialize();
    linglong::common::global::initLinyapsLogSystem(linglong::utils::log::LogBackend::Journal);

    // invoke method
    auto ret = QMetaObject::invokeMethod(
      QCoreApplication::instance(),
      [argc, argv]() {
          QCoreApplication::exit(runCliApplication(argc, argv));
      },
      Qt::QueuedConnection);
    // assert
    Q_ASSERT(ret);

    // exec
    return QCoreApplication::exec();
}
