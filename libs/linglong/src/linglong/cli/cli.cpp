/*
 * SPDX-FileCopyrightText: 2023 - 2026 UnionTech Software Technology Co., Ltd.
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#include "linglong/cli/cli.h"

#include "configure.h"
#include "linglong/api/dbus/v1/dbus_peer.h"
#include "linglong/api/types/v1/Generators.hpp" // IWYU pragma: keep
#include "linglong/api/types/v1/InteractionReply.hpp"
#include "linglong/api/types/v1/InteractionRequest.hpp"
#include "linglong/api/types/v1/LinglongAPIV1.hpp"
#include "linglong/api/types/v1/PackageInfoDisplay.hpp"
#include "linglong/api/types/v1/PackageInfoV2.hpp"
#include "linglong/api/types/v1/PackageManager1InstallParameters.hpp"
#include "linglong/api/types/v1/PackageManager1Package.hpp"
#include "linglong/api/types/v1/PackageManager1PackageTaskResult.hpp"
#include "linglong/api/types/v1/PackageManager1PruneResult.hpp"
#include "linglong/api/types/v1/PackageManager1SearchParameters.hpp"
#include "linglong/api/types/v1/PackageManager1SearchResult.hpp"
#include "linglong/api/types/v1/PackageManager1UninstallParameters.hpp"
#include "linglong/api/types/v1/State.hpp"
#include "linglong/cli/printer.h"
#include "linglong/common/constants.h"
#include "linglong/common/dir.h"
#include "linglong/common/error.h"
#include "linglong/common/socket.h"
#include "linglong/common/strings.h"
#include "linglong/oci-cfg-generators/container_cfg_builder.h"
#include "linglong/package/layer_file.h"
#include "linglong/package/version.h"
#include "linglong/runtime/cdi_config.h"
#include "linglong/runtime/container_builder.h"
#include "linglong/runtime/dbus_policy.h"
#include "linglong/runtime/run_context.h"
#include "linglong/utils/bash_command_helper.h"
#include "linglong/utils/error/error.h"
#include "linglong/utils/file.h"
#include "linglong/utils/filelock.h"
#include "linglong/utils/finally/finally.h"
#include "linglong/utils/gettext.h"
#include "linglong/utils/io/event_loop.h"
#include "linglong/utils/io/forwarder.h"
#include "linglong/utils/io/pipe.h"
#include "linglong/utils/namespace.h"
#include "linglong/utils/runtime_config.h"
#include "linglong/utils/signal/signal_blocker.h"
#include "linglong/utils/temporary_directory.h"
#include "linglong/utils/terminal/terminal_guard.h"
#include "linglong/utils/unique_fd.h"
#include "linglong/utils/xdp.h"
#include "ocppi/cli/CommandFailedError.hpp"
#include "ocppi/runtime/ExecOption.hpp"
#include "ocppi/runtime/RunOption.hpp" // IWYU pragma: keep
#include "ocppi/types/ContainerListItem.hpp"

#include <fmt/ranges.h>
#include <linux/un.h>
#include <nlohmann/json.hpp>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/signalfd.h>
#include <uuid.h>

#include <QDBusReply>
#include <QDBusUnixFileDescriptor>
#include <QDir>
#include <QEventLoop>
#include <QFileInfo>
#include <QProcess>

#include <algorithm>
#include <array>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <pwd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

using namespace linglong::utils::error;

namespace {

constexpr std::size_t ContainerIDDisplayLength = 12;
constexpr const char *DebugDevelopModule = "develop";
const std::filesystem::path BaseDebugFileDirectory{ "/usr/lib/debug" };

linglong::utils::error::Result<int> setNonBlock(int fd) noexcept
{
    LINGLONG_TRACE(fmt::format("set fd {} nonblock", fd));

    int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags == -1) {
        return LINGLONG_ERR(linglong::common::error::errorString(errno));
    }
    if (::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == -1) {
        return LINGLONG_ERR(linglong::common::error::errorString(errno));
    }
    return flags;
}

struct ContainerStatus
{
    bool canReuse{ false };
    bool shouldRetry{ false };
};

ContainerStatus checkContainerStatus(const std::string &id,
                                     linglong::utils::filelock::FileLock &lock) noexcept
{
    auto containerLock = linglong::common::dir::getBundleDir(id) / ".lock";

    auto ret = lock.tryLock(linglong::utils::filelock::LockType::Read);
    if (!ret) {
        return { false, true };
    }

    if (!*ret) {
        LogD("container lock is busy, will retry");
        return { false, true };
    }

    // Read state through the locked fd: opening a separate ifstream on the
    // same file would close a second fd, which on Linux releases ALL fcntl
    // locks the process holds on that file — including the read lock above.
    auto lockedFd = lock.nativeHandle();
    if (::lseek(lockedFd, 0, SEEK_SET) == -1) {
        return { false, false };
    }

    std::string content;
    std::array<char, 64> buf{};
    while (true) {
        auto n = ::read(lockedFd, buf.data(), buf.size());
        if (n <= 0) {
            break;
        }
        content.append(buf.data(), static_cast<std::size_t>(n));
    }

    if (content != "running") {
        return { false, true };
    }

    return { true, false };
}

struct IOSetup
{
    ocppi::runtime::ExecOption option;
    std::filesystem::path consoleSocket;
    std::optional<linglong::utils::io::PipeSet> pipes;
    linglong::utils::fd::UniqueFd listenFd;
};

linglong::utils::error::Result<IOSetup> setupIOChannels() noexcept
{
    LINGLONG_TRACE("setup IO channels");

    IOSetup setup;
    setup.option.uid = ::getuid();
    setup.option.gid = ::getgid();
    setup.option.tty = false;

    if (isatty(STDIN_FILENO) != 0 && isatty(STDOUT_FILENO) != 0) {
        setup.option.tty = true;

        setup.consoleSocket = linglong::common::dir::getRuntimeDir()
          / ("socket-" + linglong::common::strings::generateRandomString(6));

        auto socketRet = linglong::common::socket::createUnixSocket(setup.consoleSocket.c_str());
        if (!socketRet) {
            return LINGLONG_ERR(fmt::format("failed to create unix socket: {}", socketRet.error()));
        }
        setup.listenFd.reset(*socketRet);

        if (auto ret = setNonBlock(setup.listenFd.get()); !ret) {
            return LINGLONG_ERR(ret);
        }

        setup.option.extra.emplace_back(
          fmt::format("--console-socket={}", setup.consoleSocket.string()));
    } else {
        auto pipes = linglong::utils::io::PipeSet::create(O_CLOEXEC);
        if (!pipes) {
            return LINGLONG_ERR("failed to create pipes");
        }
        setup.pipes = std::move(*pipes);
    }

    return setup;
}

linglong::utils::error::Result<linglong::utils::fd::UniqueFd> acceptConsoleFd(int listenFd,
                                                                              int signalFd) noexcept
{
    LINGLONG_TRACE("accept console fd");

    auto epollRet = linglong::utils::io::EventLoop::create(2);
    if (!epollRet) {
        return LINGLONG_ERR(epollRet);
    }
    auto &epoll = *epollRet;

    if (auto ret = epoll.add(listenFd, EPOLLIN); !ret) {
        return LINGLONG_ERR(ret);
    }
    if (auto ret = epoll.add(signalFd, EPOLLIN); !ret) {
        return LINGLONG_ERR(ret);
    }

    while (true) {
        auto waitRet = epoll.wait(-1);
        if (!waitRet) {
            return LINGLONG_ERR(waitRet);
        }

        for (int i = 0; i < waitRet->count; ++i) {
            auto fd = waitRet->events[i].data.fd;
            if (fd == signalFd) {
                struct signalfd_siginfo info{};
                const auto n = ::read(signalFd, &info, sizeof(info));
                if (n == sizeof(info) && info.ssi_signo == SIGCHLD) {
                    return LINGLONG_ERR("runtime child exited before console connection");
                }
                continue;
            }

            struct sockaddr_un clientAddr{};
            socklen_t addrLen = sizeof(clientAddr);
            auto client = ::accept4(listenFd,
                                    reinterpret_cast<struct sockaddr *>(&clientAddr),
                                    &addrLen,
                                    SOCK_CLOEXEC);
            if (client < 0) {
                if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                    continue;
                }
                return LINGLONG_ERR(linglong::common::error::errorString(errno));
            }

            linglong::utils::fd::UniqueFd clientFd{ client };
            auto data = linglong::common::socket::recvFdWithPayload(clientFd.get());
            if (!data) {
                return LINGLONG_ERR(data.error());
            }

            struct stat buf{};
            if (::fstat(data->fd, &buf) != 0 || !S_ISCHR(buf.st_mode)) {
                return LINGLONG_ERR("received fd is not a character device");
            }

            return linglong::utils::fd::UniqueFd{ data->fd };
        }
    }
}

bool isTerminalTaskState(linglong::api::types::v1::State state) noexcept
{
    return state == linglong::api::types::v1::State::Canceled
      || state == linglong::api::types::v1::State::Failed
      || state == linglong::api::types::v1::State::Succeed;
}

std::string makeDebugInstanceID()
{
    uuid_t uuid;
    uuid_generate_random(uuid);

    std::array<char, 37> uuidString{};
    uuid_unparse_lower(uuid, uuidString.data());
    return "debug-" + std::string{ uuidString.data() };
}

std::string gdbRemoteTarget(const std::string &listen) noexcept
{
    if (!listen.empty() && listen.front() == ':') {
        return "localhost" + listen;
    }

    return listen;
}

std::string shellQuote(const std::string &value)
{
    std::string quoted{ "'" };
    for (auto ch : value) {
        if (ch == '\'') {
            quoted += "'\\''";
            continue;
        }
        quoted += ch;
    }
    quoted += "'";

    return quoted;
}

std::vector<std::string> makeDebugCommand(const linglong::cli::RunOptions &options,
                                          std::vector<std::string> commands)
{
    commands.insert(commands.begin(), options.debugListen);
    commands.insert(commands.begin(), "--once");
    commands.insert(commands.begin(), "gdbserver");
    return commands;
}

std::string makeDebugSymbolDir(const linglong::runtime::RunContext &runContext)
{
    std::vector<std::filesystem::path> dirs{
        BaseDebugFileDirectory,
    };

    if (runContext.getRuntimeLayer()) {
        dirs.emplace_back(linglong::generator::ContainerCfgBuilder::runtimeMountPoint
                          / "lib/debug");
    }

    if (runContext.getAppLayer()) {
        dirs.emplace_back(
          linglong::generator::ContainerCfgBuilder::appMountPoint(runContext.getTargetID())
          / "lib/debug");
    }

    for (const auto &extension : runContext.getExtensionLayers()) {
        dirs.emplace_back(
          linglong::generator::ContainerCfgBuilder::extensionMountPoint(extension.getReference().id)
          / "lib/debug");
    }

    std::ostringstream stream;
    for (const auto &dir : dirs) {
        if (stream.tellp() > 0) {
            stream << ':';
        }
        stream << dir.string();
    }

    return stream.str();
}

std::string mergeDebugSymbolDir(const std::optional<std::string> &debugSymbolDir,
                                const std::string &defaultDebugSymbolDir)
{
    if (!debugSymbolDir || debugSymbolDir->empty()) {
        return defaultDebugSymbolDir;
    }

    if (defaultDebugSymbolDir.empty()) {
        return *debugSymbolDir;
    }

    return *debugSymbolDir + ":" + defaultDebugSymbolDir;
}

std::string makeDebugAttachScriptContent(const linglong::cli::RunOptions &options)
{
    std::ostringstream script;
    script << "#!/bin/sh\n";

    script << "set -- -ex " << shellQuote("target remote " + gdbRemoteTarget(options.debugListen))
           << " \"$@\"\n";
    if (options.debugSymbolDir && !options.debugSymbolDir->empty()) {
        script << "set -- -ex " << shellQuote("set debug-file-directory " + *options.debugSymbolDir)
               << " \"$@\"\n";
    }
    if (options.debugDebuginfod && !options.debugDebuginfod->empty()) {
        script << "DEBUGINFOD_URLS=" << shellQuote(*options.debugDebuginfod) << "\n";
        script << "export DEBUGINFOD_URLS\n";
        script << "if gdb -nx -batch -ex " << shellQuote("show debuginfod enabled")
               << " 2>&1 | grep -q " << shellQuote("^Debuginfod ") << "; then\n";
        script << "    set -- -ex " << shellQuote("set debuginfod urls " + *options.debugDebuginfod)
               << " \"$@\"\n";
        script << "    set -- -ex " << shellQuote("set debuginfod enabled on") << " \"$@\"\n";
        script << "fi\n";
    }
    script << "exec gdb \"$@\"\n";

    return script.str();
}

Result<std::filesystem::path> createDebugAttachScript(const linglong::cli::RunOptions &options)
{
    LINGLONG_TRACE("create debug attach script");

    std::error_code ec;
    auto tempDir = std::filesystem::temp_directory_path(ec);
    if (ec) {
        return LINGLONG_ERR("failed to get temporary directory", ec);
    }

    uuid_t uuid;
    uuid_generate_random(uuid);
    std::array<char, 37> uuidString{};
    uuid_unparse_lower(uuid, uuidString.data());

    auto scriptPath = tempDir / ("linglong-gdb-" + std::string{ uuidString.data() } + ".sh");
    std::ofstream script{ scriptPath };
    if (!script) {
        return LINGLONG_ERR(fmt::format("failed to create {}", scriptPath.string()));
    }

    script << makeDebugAttachScriptContent(options);
    script.close();
    if (!script) {
        return LINGLONG_ERR(fmt::format("failed to write {}", scriptPath.string()));
    }

    std::filesystem::permissions(scriptPath,
                                 std::filesystem::perms::owner_read
                                   | std::filesystem::perms::owner_write
                                   | std::filesystem::perms::owner_exec,
                                 std::filesystem::perm_options::replace,
                                 ec);
    if (ec) {
        return LINGLONG_ERR(fmt::format("failed to set {} executable", scriptPath.string()), ec);
    }

    return scriptPath;
}

void printDebugAttachHint(const linglong::cli::RunOptions &options)
{
    if (::isatty(::fileno(stdout)) == 0) {
        return;
    }

    auto script = createDebugAttachScript(options);
    if (!script) {
        std::cout << _("Debug mode is enabled. Attach from another terminal with gdb:")
                  << std::endl;
        if (options.debugDebuginfod && !options.debugDebuginfod->empty()) {
            std::cout << "  (shell) export DEBUGINFOD_URLS=" << shellQuote(*options.debugDebuginfod)
                      << std::endl;
            std::cout << "  (shell) gdb" << std::endl;
            std::cout << "  (gdb) # For newer gdb, you may also enable debuginfod explicitly."
                      << std::endl;
        }
        if (options.debugSymbolDir && !options.debugSymbolDir->empty()) {
            std::cout << "  (gdb) set debug-file-directory " << *options.debugSymbolDir
                      << std::endl;
        }
        std::cout << "  (gdb) target remote " << gdbRemoteTarget(options.debugListen) << std::endl;
        LogW("failed to create gdb attach script: {}", script.error().message());
        return;
    }

    auto scriptContent = makeDebugAttachScriptContent(options);
    std::cout << "============================================================" << std::endl;
    std::cout << _("Debug mode is enabled. Attach from another terminal with:") << std::endl;
    std::cout << "  " << script->string() << std::endl;
    std::cout << std::endl;
    std::cout << _("Generated gdb attach script:") << std::endl;
    std::cout << "------------------------------------------------------------" << std::endl;
    std::cout << scriptContent;
    std::cout << "------------------------------------------------------------" << std::endl;
    std::cout << "============================================================" << std::endl;
}

Result<linglong::utils::TemporaryDirectory> preparePeerSocketDir() noexcept
{
    LINGLONG_TRACE("prepare peer socket directory");

    auto peerSocketDir =
      linglong::utils::TemporaryDirectory::create("linglong-package-manager-", "/tmp");
    if (!peerSocketDir) {
        return LINGLONG_ERR("failed to create peer socket directory", peerSocketDir);
    }

    auto *pw = ::getpwnam(LINGLONG_USERNAME);
    if (pw == nullptr) {
        return LINGLONG_ERR(fmt::format("failed to get user info for {}", LINGLONG_USERNAME));
    }

    if (::chown(peerSocketDir->path().c_str(), pw->pw_uid, pw->pw_gid) != 0) {
        return LINGLONG_ERR("failed to change peer socket directory owner", errno);
    }

    return std::move(*peerSocketDir);
}

Result<void> waitForDBusPeerReady(const QString &service,
                                  const QString &path,
                                  const QDBusConnection &connection) noexcept
{
    LINGLONG_TRACE("wait for dbus peer ready");

    auto peer = linglong::api::dbus::v1::DBusPeer(service, path, connection);
    auto reply = peer.Ping();
    reply.waitForFinished();
    if (!reply.isValid()) {
        return LINGLONG_ERR(reply.error().message().toStdString());
    }

    return LINGLONG_OK;
}

std::vector<std::string> getAutoModuleList() noexcept
{
    auto getModuleFromLanguageEnv = [](const std::string &lang) -> std::vector<std::string> {
        if (lang.length() < 2) {
            return {};
        }

        if (!std::all_of(lang.begin(), lang.begin() + 2, [](char c) {
                return 'a' <= c && c <= 'z';
            })) {
            return {};
        }

        std::vector<std::string> modules;
        modules.push_back("lang_" + lang.substr(0, 2));

        if (lang.length() == 2) {
            return modules;
        }

        if (lang[2] == '.') {
            return modules;
        }

        if (lang[2] == '@') {
            return modules;
        }

        if (lang[2] != '_') {
            return {};
        }

        if (lang.length() < 5) {
            return {};
        }

        modules.push_back("lang_" + lang.substr(0, 5));

        if (lang.length() == 5) {
            return modules;
        }

        if (lang[5] == '.') {
            return modules;
        }

        if (lang[5] == '@') {
            return modules;
        }

        return {};
    };

    auto envs = {
        "LANG",           "LC_ADDRESS",  "LC_ALL",       "LC_IDENTIFICATION",
        "LC_MEASUREMENT", "LC_MESSAGES", "LC_MONETARY",  "LC_NAME",
        "LC_NUMERIC",     "LC_PAPER",    "LC_TELEPHONE", "LC_TIME",
    };

    std::vector<std::string> result = { "binary" };

    for (const auto &env : envs) {
        auto lang = getenv(env);
        if (lang == nullptr) {
            continue;
        }
        auto modules = getModuleFromLanguageEnv(lang);
        result.insert(result.end(), modules.begin(), modules.end());
    }

    std::sort(result.begin(), result.end());
    return { result.begin(), std::unique(result.begin(), result.end()) };
}

struct ModuleSize
{
    std::uint64_t exclusiveSize{ 0 };
    std::uint64_t sharedSize{ 0 };
    std::uint64_t logicalSize{ 0 };
    std::uint64_t actualSize{ 0 };
};

struct InodeKey
{
    dev_t device{ 0 };
    ino_t inode{ 0 };

    bool operator==(const InodeKey &that) const noexcept
    {
        return this->device == that.device && this->inode == that.inode;
    }
};

struct InodeKeyHash
{
    std::size_t operator()(const InodeKey &key) const noexcept
    {
        const auto deviceHash = std::hash<dev_t>{}(key.device);
        const auto inodeHash = std::hash<ino_t>{}(key.inode);
        return deviceHash ^ (inodeHash + 0x9e3779b9 + (deviceHash << 6) + (deviceHash >> 2));
    }
};

struct InodeUsage
{
    std::uint64_t diskUsage{ 0 };
    std::unordered_set<std::size_t> modules;
};

struct ModuleSizeCalculation
{
    std::vector<ModuleSize> moduleSizes;
    std::uint64_t actualTotalSize{ 0 };
};

bool moduleNameLess(const linglong::cli::Printer::ModuleSizeInfo &lhs,
                    const linglong::cli::Printer::ModuleSizeInfo &rhs) noexcept
{
    if (lhs.id != rhs.id) {
        return lhs.id < rhs.id;
    }
    if (lhs.channel != rhs.channel) {
        return lhs.channel < rhs.channel;
    }
    if (lhs.module != rhs.module) {
        return lhs.module < rhs.module;
    }

    return linglong::package::versionLess(lhs.version, rhs.version);
}

Result<ModuleSizeCalculation>
calculateModuleSizes(const std::vector<std::filesystem::path> &moduleDirs) noexcept
{
    LINGLONG_TRACE("calculate module sizes");

    ModuleSizeCalculation calculation;
    calculation.moduleSizes.resize(moduleDirs.size());
    std::unordered_map<InodeKey, InodeUsage, InodeKeyHash> inodeUsages;
    std::error_code ec;

    auto addEntry = [&](const std::filesystem::path &path,
                        std::size_t moduleIndex) -> Result<void> {
        struct stat64 st{};
        if (::lstat64(path.c_str(), &st) == -1) {
            const auto err = errno;
            return LINGLONG_ERR(fmt::format("failed to stat {}: {}",
                                            path,
                                            linglong::common::error::errorString(err)));
        }

        const auto diskUsage = static_cast<std::uint64_t>(st.st_blocks) * 512;
        if (st.st_nlink == 1) {
            auto &moduleSize = calculation.moduleSizes[moduleIndex];
            moduleSize.exclusiveSize += diskUsage;
            moduleSize.logicalSize += diskUsage;
            moduleSize.actualSize += diskUsage;
            calculation.actualTotalSize += diskUsage;
            return LINGLONG_OK;
        }

        const auto inodeKey = InodeKey{ st.st_dev, st.st_ino };
        auto &usage = inodeUsages[inodeKey];
        usage.diskUsage = diskUsage;
        usage.modules.insert(moduleIndex);

        return LINGLONG_OK;
    };

    for (std::size_t moduleIndex = 0; moduleIndex < moduleDirs.size(); ++moduleIndex) {
        const auto &dir = moduleDirs[moduleIndex];
        auto addRoot = addEntry(dir, moduleIndex);
        if (!addRoot) {
            return LINGLONG_ERR(addRoot);
        }

        auto iterator = std::filesystem::recursive_directory_iterator{
            dir,
            std::filesystem::directory_options::skip_permission_denied,
            ec
        };
        if (ec) {
            return LINGLONG_ERR(fmt::format("failed to open module directory {}", dir), ec);
        }

        const auto end = std::filesystem::recursive_directory_iterator{};
        while (iterator != end) {
            const auto &entry = *iterator;
            auto addResult = addEntry(entry.path(), moduleIndex);
            if (!addResult) {
                return LINGLONG_ERR(addResult);
            }

            iterator.increment(ec);
            if (ec) {
                return LINGLONG_ERR(fmt::format("failed to iterate module directory {}", dir), ec);
            }
        }
    }

    for (const auto &[_, usage] : inodeUsages) {
        const auto moduleCount = usage.modules.size();
        if (moduleCount == 0) {
            continue;
        }

        calculation.actualTotalSize += usage.diskUsage;
        const auto actualSize = usage.diskUsage / moduleCount;
        for (auto moduleIndex : usage.modules) {
            auto &moduleSize = calculation.moduleSizes[moduleIndex];
            moduleSize.logicalSize += usage.diskUsage;
            if (moduleCount == 1) {
                moduleSize.exclusiveSize += usage.diskUsage;
                moduleSize.actualSize += usage.diskUsage;
            } else {
                moduleSize.sharedSize += usage.diskUsage;
                moduleSize.actualSize += actualSize;
            }
        }
    }

    return calculation;
}

Result<std::uint64_t> calculateRealDiskUsage(const std::filesystem::path &dir) noexcept
{
    LINGLONG_TRACE("calculate real disk usage");

    std::uint64_t size{ 0 };
    std::unordered_set<InodeKey, InodeKeyHash> visitedInodes;

    auto addPath = [&](const std::filesystem::path &path) -> Result<void> {
        struct stat64 st{};

        if (::lstat64(path.c_str(), &st) == -1) {
            const auto err = errno;
            return LINGLONG_ERR(fmt::format("failed to stat {}: {}",
                                            path,
                                            linglong::common::error::errorString(err)));
        }

        if (st.st_nlink > 1) {
            const auto inodeKey = InodeKey{ st.st_dev, st.st_ino };
            if (!visitedInodes.insert(inodeKey).second) {
                return LINGLONG_OK;
            }
        }

        size += static_cast<std::uint64_t>(st.st_blocks) * 512;
        return LINGLONG_OK;
    };

    auto rootResult = addPath(dir);
    if (!rootResult) {
        return LINGLONG_ERR(rootResult);
    }

    std::error_code ec;
    auto iterator = std::filesystem::recursive_directory_iterator{
        dir,
        std::filesystem::directory_options::skip_permission_denied,
        ec
    };
    if (ec) {
        return LINGLONG_ERR(fmt::format("failed to open repository directory {}", dir), ec);
    }

    const auto end = std::filesystem::recursive_directory_iterator{};
    while (iterator != end) {
        const auto &entry = *iterator;
        auto result = addPath(entry.path());
        if (!result) {
            return LINGLONG_ERR(result);
        }

        iterator.increment(ec);
        if (ec) {
            return LINGLONG_ERR(fmt::format("failed to iterate repository directory {}", dir), ec);
        }
    }

    return size;
}

using DependsNode = linglong::cli::Printer::DependsNode;

DependsNode &appendDependsNode(std::vector<DependsNode> &nodes,
                               const std::string &ref,
                               const std::string &kind)
{
    auto iter = std::find_if(nodes.begin(), nodes.end(), [&ref](const DependsNode &node) {
        return node.ref == ref;
    });
    if (iter != nodes.end()) {
        if (iter->kind.empty()) {
            iter->kind = kind;
        }
        return *iter;
    }

    nodes.push_back(DependsNode{ .ref = ref, .kind = kind });
    return nodes.back();
}

void sortDependsTree(std::vector<DependsNode> &nodes)
{
    std::sort(nodes.begin(), nodes.end(), [](const DependsNode &lhs, const DependsNode &rhs) {
        auto kindRank = [](const std::string &kind) {
            if (kind == "base") {
                return 0;
            }
            if (kind == "runtime") {
                return 1;
            }
            if (kind == "app") {
                return 2;
            }
            if (kind == "extension") {
                return 3;
            }
            return 4;
        };

        auto lhsRank = kindRank(lhs.kind);
        auto rhsRank = kindRank(rhs.kind);
        if (lhsRank != rhsRank) {
            return lhsRank < rhsRank;
        }
        return lhs.ref < rhs.ref;
    });

    for (auto &node : nodes) {
        sortDependsTree(node.children);
    }
}

} // namespace

namespace linglong::cli {

void RunOptions::addCdiOptions(CLI::App &app)
{
    app.add_option("--cdi-spec-dir", cdiSpecDir, _("CDI spec directory"))
      ->delimiter(',')
      ->capture_default_str()
      ->allow_extra_args(false);

    auto activeSpec = std::make_shared<std::optional<std::string>>();
    app
      .add_option_function<std::string>(
        "--cdi-spec",
        [activeSpec](const auto &path) {
            *activeSpec = path;
        },
        _("Use a CDI spec file for subsequent --device options"))
      ->type_name("FILE")
      ->trigger_on_parse();
    app
      .add_option_function<std::vector<std::string>>(
        "--device",
        [this, activeSpec](const auto &names) {
            for (const auto &name : names) {
                if (*activeSpec) {
                    cdiDevices.emplace_back(api::types::v1::CdiDeviceRequest{ name, **activeSpec });
                } else {
                    cdiDevices.emplace_back(name);
                }
            }
        },
        _("Add CDI devices"))
      ->delimiter(',')
      ->allow_extra_args(false)
      ->trigger_on_parse();
}

utils::error::ErrorCode errorCodeFromDBus(QDBusError::ErrorType type) noexcept
{
    if (type == QDBusError::AccessDenied) {
        return utils::error::ErrorCode::PermissionDenied;
    }

    return utils::error::ErrorCode::Failed;
}

void Cli::onTaskEvent(const QString &event, const QVariantMap &data)
{
    if (event == QStringLiteral("state")) {
        auto state = common::serialize::fromQVariantMap<api::types::v1::TaskState>(data);
        if (!state) {
            LogE("dbus ipc error, couldn't parse task state event: {}", state.error());
            return;
        }

        taskState.state = state->state;
        // Keep run-context initialization progress off the application's stdout.
        if (taskState.taskType != TaskType::InitRunContext && !globalOptions.noProgress
            && !isTerminalTaskState(state->state)) {
            printer.printProgress(std::clamp(state->progress, 0.0, 100.0), state->message);
        }
        return;
    }

    if (event == QStringLiteral("message")) {
        const auto message = data.value(QStringLiteral("message"));
        if (!message.canConvert<QString>()) {
            LogE("dbus ipc error, task event message couldn't convert to QString");
            return;
        }

        printer.finishProgress();
        printer.printMessage(message.toString().toStdString());
        return;
    }

    LogW("unknown task event: {}", event.toStdString());
}

void Cli::onTaskFinished(const QVariantMap &result)
{
    if (taskFinished) {
        return;
    }

    taskFinished = true;
    taskResult = result;
    Q_EMIT taskDone();
}

void Cli::interaction(const QString &interactionId,
                      int messageID,
                      const QVariantMap &additionalMessage)
{
    LINGLONG_TRACE("interactive with user")
    auto messageType = static_cast<api::types::v1::InteractionMessageType>(messageID);
    auto msg = common::serialize::fromQVariantMap<
      api::types::v1::PackageManager1RequestInteractionAdditionalMessage>(additionalMessage);

    std::vector<std::string> actions{ "yes", "Yes", "no", "No" };

    api::types::v1::InteractionRequest req;
    req.actions = actions;
    req.summary = "Package Manager needs to confirm request.";

    if (!msg) {
        LogE("invalid interaction request: {}", msg.error());
        req.body = "invalid interaction request";
    } else {
        auto renderDBusPermissions = [&]() {
            auto formatBusPolicy =
              [](const QString &busLabel,
                 const std::optional<api::types::v1::ApplicationDBusPolicy> &policy) {
                  QStringList lines;
                  if (!policy) {
                      return lines;
                  }
                  auto append =
                    [&lines, &busLabel](const char *category,
                                        const std::optional<std::vector<std::string>> &entries) {
                        if (!entries) {
                            return;
                        }
                        for (const auto &entry : *entries) {
                            lines << QStringLiteral("  %1 %2: %3")
                                       .arg(busLabel,
                                            QString::fromLatin1(category),
                                            QString::fromStdString(entry));
                        }
                    };
                  append("see", policy->see);
                  append("talk", policy->talk);
                  append("own", policy->own);
                  append("call", policy->call);
                  append("broadcast", policy->broadcast);
                  return lines;
              };

            QStringList body;
            body << QStringLiteral("Application %1 requests the following D-Bus permissions:")
                      .arg(QString::fromStdString(msg->permissions->appID));
            body += formatBusPolicy(QStringLiteral("session"), msg->permissions->dbus->session);
            body += formatBusPolicy(QStringLiteral("system"), msg->permissions->dbus->system);
            body << QStringLiteral("Do you want to allow these permissions?");
            req.summary = "Application requests D-Bus permissions";
            req.body = body.join('\n').toStdString();
        };

        switch (messageType) {
        case api::types::v1::InteractionMessageType::Upgrade: {
            auto tips =
              QString("The lower version %1 is currently installed. Do you "
                      "want to continue installing the latest version %2?")
                .arg(QString::fromStdString(msg->localRef), QString::fromStdString(msg->remoteRef));
            req.body = tips.toStdString();
        } break;
        case api::types::v1::InteractionMessageType::Install: {
            // D-Bus permission confirmations are sent using the Install message type;
            // route them by the permissions payload rather than the Install semantics.
            if (msg->permissions && msg->permissions->dbus
                && runtime::hasAnyDBusPermission(msg->permissions->dbus)) {
                renderDBusPermissions();
            } else {
                req.body = "unknown interaction type";
            }
        } break;
        case api::types::v1::InteractionMessageType::Downgrade:
        case api::types::v1::InteractionMessageType::Uninstall:
            [[fallthrough]];
        case api::types::v1::InteractionMessageType::Unknown:
            // reserve for future use
            req.body = "unknown interaction type";
            break;
        }
    }

    std::string action;
    auto notifyReply = notifier->request(req);
    if (!notifyReply) {
        LogE("internal error: notify failed");
        action = "no";
    } else {
        action = notifyReply->action.value_or(std::string{ "no" });
    }

    // FIXME: if the notifier is a DummyNotifier, treat the action as yes.(for deepin-app-store)
    // But this behavior is no correct. We should treat it as no and tell people to add additional
    // option '-y'.
    if (action == "Y" || action == "y" || action == "Yes" || action == "yes" || action == "dummy") {
        action = "yes";
    } else {
        action = "no";
    }

    LogD("action: {}", action);

    auto reply = api::types::v1::InteractionReply{ .action = action };
    if (!task) {
        LogE("task disappeared before interaction reply");
        return;
    }

    QDBusPendingReply<void> dbusReply =
      task->ReplyInteraction(interactionId, common::serialize::toQVariantMap(reply));
    dbusReply.waitForFinished();
    if (dbusReply.isError()) {
        auto code = errorCodeFromDBus(dbusReply.error().type());
        this->printer.printErr(LINGLONG_ERRV(dbusReply.error().message().toStdString(), code));
    }
}

Cli::Cli(Printer &printer,
         ocppi::cli::CLI &ociCLI,
         runtime::ContainerBuilder &containerBuilder,
         bool peerMode,
         std::unique_ptr<InteractiveNotifier> &&notifier,
         QObject *parent)
    : QObject(parent)
    , printer(printer)
    , ociCLI(ociCLI)
    , containerBuilder(containerBuilder)
    , notifier(std::move(notifier))
    , peerMode(peerMode)
{
}

utils::error::Result<repo::OSTreeRepo *> Cli::getRepo(bool forceReload) noexcept
{
    LINGLONG_TRACE("get local repo");

    if (this->repository && !forceReload) {
        return this->repository.get();
    }

    auto repo = this->loadRepoFromPath(LINGLONG_ROOT);
    if (!repo) {
        LogD("failed to load repo, try to initialize repo via package manager: {}", repo.error());

        auto initRepo = this->initializeRepo();
        if (!initRepo) {
            return LINGLONG_ERR(initRepo);
        }

        repo = this->loadRepoFromPath(LINGLONG_ROOT);
        if (!repo) {
            return LINGLONG_ERR(repo);
        }
    }

    this->repository = std::move(repo).value();
    return this->repository.get();
}

utils::error::Result<std::unique_ptr<repo::OSTreeRepo>>
Cli::loadRepoFromPath(const std::filesystem::path &repoRoot) noexcept
{
    LINGLONG_TRACE("load repo from path");

    return repo::OSTreeRepo::loadFromPath(repoRoot);
}

utils::error::Result<void> Cli::initializeRepo() noexcept
{
    LINGLONG_TRACE("initialize repo");

    auto pkgMan = this->getPkgMan();
    if (!pkgMan) {
        return LINGLONG_ERR("failed to initialize repo via package manager", pkgMan);
    }

    return LINGLONG_OK;
}

utils::error::Result<api::dbus::v1::PackageManager *> Cli::getPkgMan()
{
    LINGLONG_TRACE("get package manager");

    if (this->pkgMan) {
        return this->pkgMan.get();
    }

    auto pkgMan = this->peerMode ? this->initializePeerModePackageManager()
                                 : this->initializeDBusPackageManager();
    if (!pkgMan) {
        return LINGLONG_ERR(pkgMan);
    }
    auto pkgManProxy = std::move(*pkgMan);

    pkgManProxy->setTimeout(INT_MAX);

    this->pkgMan = std::move(pkgManProxy);
    return this->pkgMan.get();
}

utils::error::Result<std::unique_ptr<api::dbus::v1::PackageManager>>
Cli::initializePeerModePackageManager()
{
    LINGLONG_TRACE("initialize peer mode package manager");

    if (getuid() != 0) {
        return LINGLONG_ERR("--no-dbus should only be used by root user.");
    }

    auto socketDirRet = preparePeerSocketDir();
    if (!socketDirRet) {
        return LINGLONG_ERR("failed to prepare peer socket directory", std::move(socketDirRet));
    }

    auto socketDir = std::move(*socketDirRet);
    const auto socketPath = socketDir.path() / "package-manager.socket";
    const auto socketPathString = socketPath.string();
    const auto pkgManAddressString = "unix:path=" + socketPathString;
    auto started = QProcess::startDetached("sudo",
                                           { "--user",
                                             LINGLONG_USERNAME,
                                             "--preserve-env=QT_FORCE_STDERR_LOGGING",
                                             "--preserve-env=QDBUS_DEBUG",
                                             LINGLONG_LIBEXEC_DIR "/ll-package-manager",
                                             "--no-dbus",
                                             "--peer-socket",
                                             QString::fromStdString(socketPathString) });
    if (!started) {
        return LINGLONG_ERR("Failed to start ll-package-manager");
    }

    QDBusConnection pkgManConn("ll-package-manager");
    using namespace std::chrono_literals;
    for (int retry = 0; retry < 50 && !pkgManConn.isConnected(); ++retry) {
        QDBusConnection::disconnectFromPeer("ll-package-manager");
        std::this_thread::sleep_for(200ms);
        pkgManConn = QDBusConnection::connectToPeer(QString::fromStdString(pkgManAddressString),
                                                    "ll-package-manager");
    }

    if (!pkgManConn.isConnected()) {
        return LINGLONG_ERR(fmt::format("Failed to connect to ll-package-manager: {}",
                                        pkgManConn.lastError().message().toStdString()));
    }

    auto peerReady = waitForDBusPeerReady("", "/org/deepin/linglong/PackageManager1", pkgManConn);
    if (!peerReady) {
        return LINGLONG_ERR("Failed to initialize peer connection", peerReady);
    }

    std::error_code ec;
    std::filesystem::remove(socketPath, ec);
    if (ec) {
        LogW("failed to remove peer package manager socket {}: {}",
             socketPath.string(),
             ec.message());
    }

    return std::make_unique<api::dbus::v1::PackageManager>("",
                                                           "/org/deepin/linglong/PackageManager1",
                                                           pkgManConn,
                                                           QCoreApplication::instance());
}

utils::error::Result<std::unique_ptr<api::dbus::v1::PackageManager>>
Cli::initializeDBusPackageManager()
{
    LINGLONG_TRACE("initialize dbus package manager");

    const auto &pkgManConn = QDBusConnection::systemBus();

    auto peerReady = waitForDBusPeerReady("org.deepin.linglong.PackageManager1",
                                          "/org/deepin/linglong/PackageManager1",
                                          pkgManConn);
    if (!peerReady) {
        return LINGLONG_ERR("Failed to activate org.deepin.linglong.PackageManager1", peerReady);
    }

    return std::make_unique<api::dbus::v1::PackageManager>("org.deepin.linglong.PackageManager1",
                                                           "/org/deepin/linglong/PackageManager1",
                                                           pkgManConn,
                                                           QCoreApplication::instance());
}

utils::error::Result<int> Cli::reuseContainer(const std::string &id,
                                              const std::vector<std::string> &commands) noexcept
{
    LINGLONG_TRACE(fmt::format("reuse container {}", id));

    LogD("attempting to reuse container");
    if (commands.empty()) {
        return LINGLONG_ERR("empty command");
    }

    auto containerLock = common::dir::getBundleDir(id) / ".lock";
    auto lockRet =
      utils::filelock::FileLock::create(containerLock, utils::filelock::LockType::Read, false);
    if (!lockRet) {
        LogD("lock file {} doesn't exist", containerLock);
        return 0;
    }
    auto lock = std::move(lockRet).value();

    auto status = checkContainerStatus(id, lock);
    if (!status.canReuse) {
        return status.shouldRetry ? 0 : -1;
    }

    auto ioSetup = setupIOChannels();
    if (!ioSetup) {
        return LINGLONG_ERR(ioSetup);
    }

    auto socketCleaner = utils::finally::finally([&]() {
        if (!ioSetup->consoleSocket.empty()) {
            std::error_code ec;
            std::filesystem::remove(ioSetup->consoleSocket, ec);
        }
    });

    const utils::signal::SignalBlocker signalBlocker{ SIGCHLD, SIGWINCH };
    if (!signalBlocker.valid()) {
        return LINGLONG_ERR("failed to block signals");
    }

    auto child = ::fork();
    if (child < 0) {
        return LINGLONG_ERR(fmt::format("failed to fork: {}", common::error::errorString(errno)));
    }

    if (child == 0) {
        signalBlocker.restore();

        if (ioSetup->option.tty) {
            ioSetup->listenFd.reset();
        } else if (ioSetup->pipes) {
            if (!ioSetup->pipes->setupChildStdio()) {
                _exit(EXIT_FAILURE);
            }
        }

        auto reuseCommand = utils::BashCommandHelper::generateBashCommandBase();
        reuseCommand.push_back(utils::BashCommandHelper::generateEntrypointScript(commands));
        auto result =
          ociCLI.exec(id, "/run/linglong/container-init", reuseCommand, ioSetup->option);
        if (!result) {
            LogE("failed to exec container: {}", LINGLONG_ERRV(result));
            try {
                std::rethrow_exception(result.error());
            } catch (const ocppi::cli::CommandFailedError &e) {
                _exit(e.exitStatus());
            } catch (...) {
                _exit(EXIT_FAILURE);
            }
        }

        _exit(EXIT_SUCCESS);
    }

    auto signalFd = ::signalfd(-1, &signalBlocker.blocked(), SFD_NONBLOCK | SFD_CLOEXEC);
    if (signalFd < 0) {
        return LINGLONG_ERR(
          fmt::format("failed to create signalfd: {}", common::error::errorString(errno)));
    }
    const utils::fd::UniqueFd signalFdGuard{ signalFd };

    std::optional<utils::terminal::TerminalGuard> termGuard;
    utils::fd::UniqueFd masterIn;
    utils::fd::UniqueFd masterOut;
    utils::fd::UniqueFd stdoutRead;
    utils::fd::UniqueFd stderrRead;

    if (ioSetup->option.tty) {
        auto acceptRet = acceptConsoleFd(ioSetup->listenFd.get(), signalFd);
        if (!acceptRet) {
            return LINGLONG_ERR(acceptRet);
        }
        masterIn = std::move(acceptRet).value();

        auto dupFd = ::dup(masterIn.get());
        if (dupFd < 0) {
            return LINGLONG_ERR(common::error::errorString(errno));
        }
        masterOut.reset(dupFd);

        auto termRet = utils::terminal::TerminalGuard::create(STDOUT_FILENO);
        if (!termRet) {
            return LINGLONG_ERR("failed to set terminal to raw mode");
        }
        termGuard = std::move(*termRet);

        struct winsize ws{};
        bool wsSet = false;
        if (::ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0 && ws.ws_row > 0) {
            wsSet = ::ioctl(masterIn.get(), TIOCSWINSZ, &ws) == 0;
        }
        if (!wsSet) {
            auto ttyFd = ::open("/dev/tty", O_RDWR | O_CLOEXEC);
            if (ttyFd >= 0) {
                utils::fd::UniqueFd ttyGuard{ ttyFd };
                if (::ioctl(ttyFd, TIOCGWINSZ, &ws) == 0) {
                    ::ioctl(masterIn.get(), TIOCSWINSZ, &ws);
                }
            }
        }

        if (auto ret = setNonBlock(masterIn.get()); !ret) {
            return LINGLONG_ERR(ret);
        }
        if (auto ret = setNonBlock(masterOut.get()); !ret) {
            return LINGLONG_ERR(ret);
        }
    } else if (ioSetup->pipes) {
        ioSetup->pipes->closeChildEnds();
        masterOut.reset(ioSetup->pipes->stdinPipe->releaseWriteEnd());
        stdoutRead.reset(ioSetup->pipes->stdoutPipe->releaseReadEnd());
        stderrRead.reset(ioSetup->pipes->stderrPipe->releaseReadEnd());

        if (auto ret = setNonBlock(masterOut.get()); !ret) {
            return LINGLONG_ERR(ret);
        }
        if (auto ret = setNonBlock(stdoutRead.get()); !ret) {
            return LINGLONG_ERR(ret);
        }
        if (auto ret = setNonBlock(stderrRead.get()); !ret) {
            return LINGLONG_ERR(ret);
        }
    }

    const auto stdinFlags = setNonBlock(STDIN_FILENO);
    const auto stdoutFlags = setNonBlock(STDOUT_FILENO);
    const auto stderrFlags = setNonBlock(STDERR_FILENO);
    const auto flagsGuard = utils::finally::finally([&]() {
        if (stdinFlags) {
            ::fcntl(STDIN_FILENO, F_SETFL, *stdinFlags);
        }
        if (stdoutFlags) {
            ::fcntl(STDOUT_FILENO, F_SETFL, *stdoutFlags);
        }
        if (stderrFlags) {
            ::fcntl(STDERR_FILENO, F_SETFL, *stderrFlags);
        }
    });

    auto epollRet = utils::io::EventLoop::create(6);
    if (!epollRet) {
        return LINGLONG_ERR(epollRet);
    }
    auto &epoll = *epollRet;

    if (auto ret = epoll.add(signalFd, EPOLLIN); !ret) {
        return LINGLONG_ERR(ret);
    }

    std::optional<utils::io::IOForwarder> inFwd;
    std::optional<utils::io::IOForwarder> outFwd;
    std::optional<utils::io::IOForwarder> errFwd;

    inFwd.emplace(epoll, 8 * 1024);
    inFwd->setSrc(STDIN_FILENO);
    inFwd->setDst(masterOut.get());

    bool stdinWatchable = true;
    auto stdinAddRet = epoll.add(STDIN_FILENO, EPOLLIN);
    if (!stdinAddRet) {
        return LINGLONG_ERR(stdinAddRet);
    }
    stdinWatchable = *stdinAddRet;

    if (ioSetup->option.tty) {
        outFwd.emplace(epoll, 8 * 1024);
        outFwd->setSrc(masterIn.get());
        outFwd->setDst(STDOUT_FILENO);

        if (auto ret = epoll.add(masterIn.get(), EPOLLIN); !ret) {
            return LINGLONG_ERR(ret);
        }
    } else {
        outFwd.emplace(epoll, 8 * 1024);
        outFwd->setSrc(stdoutRead.get());
        outFwd->setDst(STDOUT_FILENO);

        errFwd.emplace(epoll, 8 * 1024);
        errFwd->setSrc(stderrRead.get());
        errFwd->setDst(STDERR_FILENO);

        if (auto ret = epoll.add(stdoutRead.get(), EPOLLIN); !ret) {
            return LINGLONG_ERR(ret);
        }
        if (auto ret = epoll.add(stderrRead.get(), EPOLLIN); !ret) {
            return LINGLONG_ERR(ret);
        }
    }

    if (!stdinWatchable) {
        while (!inFwd->isFinished()) {
            inFwd->drive();
            if (inFwd->needsWriteWatch()) {
                break;
            }
        }
        if (inFwd->isFinished()) {
            inFwd.reset();
            masterOut.reset();
        }
    }

    outFwd->drive();
    if (errFwd) {
        errFwd->drive();
    }

    bool childExited = false;
    int childExitCode = -1;

    auto reapChild = [&]() {
        if (childExited) {
            return;
        }

        int waitStatus = 0;
        auto ret = ::waitpid(child, &waitStatus, WNOHANG);
        if (ret == child) {
            childExited = true;
            if (WIFEXITED(waitStatus)) {
                childExitCode = WEXITSTATUS(waitStatus);
                LogD("oci runtime child {} exited with status {}", child, childExitCode);
            } else if (WIFSIGNALED(waitStatus)) {
                childExitCode = WTERMSIG(waitStatus) + 128;
                LogD("oci runtime child {} killed by signal {}", child, WTERMSIG(waitStatus));
            } else {
                LogW("oci runtime child {} changed to unexpected status {}", child, waitStatus);
            }

            if (auto unlockRet = lock.unlock(); !unlockRet) {
                LogE("failed to unlock cli lock: {}", unlockRet.error());
            }
        } else if (ret == -1 && errno == ECHILD) {
            childExited = true;
        }
    };

    auto drainSignals = [&]() {
        while (true) {
            struct signalfd_siginfo info{};
            auto n = ::read(signalFd, &info, sizeof(info));
            if (n == sizeof(info)) {
                if (info.ssi_signo == SIGCHLD) {
                    reapChild();
                    continue;
                }

                if (info.ssi_signo == SIGWINCH && ioSetup->option.tty && masterIn) {
                    utils::terminal::TerminalGuard::propagateWindowSize(STDOUT_FILENO,
                                                                        masterIn.get());
                }
                continue;
            }

            if (n < 0 && errno == EINTR) {
                continue;
            }

            break;
        }
    };

    while (!childExited || outFwd || (errFwd && !errFwd->isFinished())
           || (inFwd && !stdinWatchable && !inFwd->isFinished())) {
        reapChild();

        auto waitRet = epoll.wait(-1);
        if (!waitRet) {
            LogI("???");
            return LINGLONG_ERR(waitRet);
        }

        for (int i = 0; i < waitRet->count; ++i) {
            const auto &ev = waitRet->events[i];
            auto fd = ev.data.fd;

            if (fd == signalFd) {
                drainSignals();
                continue;
            }

            if ((ev.events & EPOLLIN) != 0) {
                if (fd == STDIN_FILENO && inFwd) {
                    inFwd->drive();
                }
                if (outFwd && fd == outFwd->srcFd()) {
                    outFwd->drive();
                }
                if (errFwd && fd == errFwd->srcFd()) {
                    errFwd->drive();
                }
            }

            if ((ev.events & (EPOLLERR | EPOLLHUP)) != 0) {
                auto markFdError = [&](auto &fwd) noexcept {
                    if (!fwd.has_value()) {
                        return;
                    }
                    if (fd == fwd->srcFd()) {
                        fwd->markSrcEof();
                    }
                    if (fd == fwd->dstFd()) {
                        fwd->markDstFailed();
                    }
                };
                if (inFwd) {
                    if (fd == STDIN_FILENO) {
                        inFwd->markSrcEof();
                    }
                    if (fd == masterOut.get()) {
                        inFwd->markDstFailed();
                    }
                }
                markFdError(outFwd);
                markFdError(errFwd);
            }

            if ((ev.events & EPOLLOUT) != 0) {
                auto handleDstWritable = [&](auto &fwd) noexcept {
                    if (!fwd.has_value()) {
                        return;
                    }
                    if (fd == fwd->dstFd() && fwd->needsWriteWatch()) {
                        fwd->onDstWritable();
                    }
                };
                handleDstWritable(inFwd);
                handleDstWritable(outFwd);
                handleDstWritable(errFwd);
            }
        }

        if (inFwd && !stdinWatchable && !inFwd->isFinished()) {
            while (!inFwd->isFinished()) {
                inFwd->drive();
                if (inFwd->needsWriteWatch()) {
                    break;
                }
            }
        }

        if (inFwd && inFwd->isFinished()) {
            inFwd.reset();
            masterOut.reset();
        }
        if (outFwd && outFwd->isFinished()) {
            outFwd.reset();
        }
        if (errFwd && errFwd->isFinished()) {
            errFwd.reset();
        }
    }

    return childExitCode >= 0 ? childExitCode + 1 : -1;
}

bool DBusRunOptions::hasPolicyOptions() const noexcept
{
    return verbose.has_value() || enableProxy.has_value() || disableProxy.has_value()
      || sessionPolicy.has_value() || systemPolicy.has_value();
}

bool RunOptions::hasDBusPolicyOptions() const noexcept
{
    return dbus.hasPolicyOptions();
}

namespace {

bool hasBadDBusPolicyChars(std::string_view value) noexcept
{
    for (unsigned char ch : value) {
        if (ch <= 0x20 || ch == 0x7F) {
            return true;
        }
    }
    return false;
}

std::vector<std::string_view> splitDBusCommaList(std::string_view value)
{
    std::vector<std::string_view> parts;
    std::size_t start = 0;
    while (start <= value.size()) {
        auto pos = value.find(',', start);
        if (pos == std::string_view::npos) {
            parts.push_back(value.substr(start));
            break;
        }
        parts.push_back(value.substr(start, pos - start));
        start = pos + 1;
    }
    return parts;
}

bool persistentDBusProxyEnabled(
  const std::optional<api::types::v1::RuntimeConfigure> &runtimeConfig,
  bool session) noexcept
{
    if (!runtimeConfig || !runtimeConfig->dbus) {
        return false;
    }
    const auto &policy = session ? runtimeConfig->dbus->session : runtimeConfig->dbus->system;
    return policy && policy->enabled.value_or(false);
}

struct EffectiveDBusRunOptions
{
    DBusCliPolicy session;
    DBusCliPolicy system;
    std::optional<bool> verbose;
    std::optional<bool> sessionEnabledOverride;
    std::optional<bool> systemEnabledOverride;
    bool sessionProxyEnabled{ false };
    bool systemProxyEnabled{ false };
};

utils::error::Result<EffectiveDBusRunOptions>
filterDBusRunOptions(const DBusRunOptions &input,
                     const std::optional<api::types::v1::RuntimeConfigure> &runtimeConfig,
                     bool warn = true)
{
    LINGLONG_TRACE("filter D-Bus run options");

    DBusProxyBusSelection enable{};
    if (input.enableProxy) {
        auto parsed = parseDBusProxyBusList(*input.enableProxy);
        if (!parsed) {
            return LINGLONG_ERR(parsed);
        }
        enable = *parsed;
    }

    DBusProxyBusSelection disable{};
    if (input.disableProxy) {
        auto parsed = parseDBusProxyBusList(*input.disableProxy);
        if (!parsed) {
            return LINGLONG_ERR(parsed);
        }
        disable = *parsed;
    }

    if ((enable.session && disable.session) || (enable.system && disable.system)) {
        return LINGLONG_ERR("a D-Bus proxy bus cannot be both enabled and disabled");
    }

    EffectiveDBusRunOptions result;
    if (enable.session) {
        result.sessionEnabledOverride = true;
    } else if (disable.session) {
        result.sessionEnabledOverride = false;
    }
    if (enable.system) {
        result.systemEnabledOverride = true;
    } else if (disable.system) {
        result.systemEnabledOverride = false;
    }

    result.sessionProxyEnabled =
      result.sessionEnabledOverride.value_or(persistentDBusProxyEnabled(runtimeConfig, true));
    result.systemProxyEnabled =
      result.systemEnabledOverride.value_or(persistentDBusProxyEnabled(runtimeConfig, false));

    const bool hasPolicyOptions =
      input.sessionPolicy.has_value() || input.systemPolicy.has_value();
    if (!result.sessionProxyEnabled && !result.systemProxyEnabled) {
        if (warn && (hasPolicyOptions || input.verbose.has_value())) {
            LogW("D-Bus proxy is disabled; ignoring specified D-Bus options");
        }
        return result;
    }

    if (input.sessionPolicy) {
        if (!result.sessionProxyEnabled) {
            if (warn) {
                LogW("D-Bus session proxy is disabled; ignoring session D-Bus options");
            }
        } else {
            auto parsed = parseDBusBusPolicy(*input.sessionPolicy);
            if (!parsed) {
                return LINGLONG_ERR(parsed);
            }
            result.session = std::move(*parsed);
        }
    }

    if (input.systemPolicy) {
        if (!result.systemProxyEnabled) {
            if (warn) {
                LogW("D-Bus system proxy is disabled; ignoring system D-Bus options");
            }
        } else {
            auto parsed = parseDBusBusPolicy(*input.systemPolicy);
            if (!parsed) {
                return LINGLONG_ERR(parsed);
            }
            result.system = std::move(*parsed);
        }
    }

    if (input.verbose) {
        result.verbose = input.verbose;
    }

    return result;
}

utils::error::Result<runtime::ResolvedDBusPolicy>
resolveRunDBusPolicy(runtime::RunContext &runContext,
                     const std::optional<api::types::v1::RuntimeConfigure> &runtimeConfig,
                     const EffectiveDBusRunOptions &dbusOptions)
{
    LINGLONG_TRACE("resolve run D-Bus policy");
    if (!dbusOptions.sessionProxyEnabled && !dbusOptions.systemProxyEnabled) {
        return runtime::ResolvedDBusPolicy{};
    }

    runtime::DBusPolicyOverrides dbusOverrides;
    dbusOverrides.sessionEnabled = dbusOptions.sessionEnabledOverride;
    dbusOverrides.systemEnabled = dbusOptions.systemEnabledOverride;
    if (dbusOptions.verbose.has_value()) {
        if (dbusOptions.sessionProxyEnabled) {
            dbusOverrides.session.verbose = dbusOptions.verbose;
        }
        if (dbusOptions.systemProxyEnabled) {
            dbusOverrides.system.verbose = dbusOptions.verbose;
        }
    }
    dbusOverrides.session.see = dbusOptions.session.see;
    dbusOverrides.session.talk = dbusOptions.session.talk;
    dbusOverrides.session.own = dbusOptions.session.own;
    dbusOverrides.session.call = dbusOptions.session.call;
    dbusOverrides.session.broadcast = dbusOptions.session.broadcast;
    dbusOverrides.session.denySee = dbusOptions.session.denySee;
    dbusOverrides.session.denyTalk = dbusOptions.session.denyTalk;
    dbusOverrides.session.denyOwn = dbusOptions.session.denyOwn;
    dbusOverrides.session.denyCall = dbusOptions.session.denyCall;
    dbusOverrides.session.denyBroadcast = dbusOptions.session.denyBroadcast;
    dbusOverrides.system.see = dbusOptions.system.see;
    dbusOverrides.system.talk = dbusOptions.system.talk;
    dbusOverrides.system.own = dbusOptions.system.own;
    dbusOverrides.system.call = dbusOptions.system.call;
    dbusOverrides.system.broadcast = dbusOptions.system.broadcast;
    dbusOverrides.system.denySee = dbusOptions.system.denySee;
    dbusOverrides.system.denyTalk = dbusOptions.system.denyTalk;
    dbusOverrides.system.denyOwn = dbusOptions.system.denyOwn;
    dbusOverrides.system.denyCall = dbusOptions.system.denyCall;
    dbusOverrides.system.denyBroadcast = dbusOptions.system.denyBroadcast;

    std::optional<api::types::v1::ApplicationDBusPermissions> appDBusPermissions;
    const auto &appLayer = runContext.getAppLayer();
    if (appLayer) {
        const auto &permissions = appLayer->getCachedItem().info.permissions;
        if (permissions && permissions->dbus) {
            appDBusPermissions = permissions->dbus;
        }
    }
    std::vector<api::types::v1::ApplicationDBusPermissions> extensionDBusPermissions;
    for (const auto &extension : runContext.getExtensionLayers()) {
        const auto &permissions = extension.getCachedItem().info.permissions;
        if (permissions && permissions->dbus) {
            extensionDBusPermissions.push_back(*permissions->dbus);
        }
    }
    auto resolvedDBusPolicy = runtime::resolveDBusPolicy(runContext.getTargetID(),
                                                         appDBusPermissions,
                                                         extensionDBusPermissions,
                                                         runtimeConfig,
                                                         dbusOverrides);
    if (!resolvedDBusPolicy) {
        return LINGLONG_ERR(resolvedDBusPolicy);
    }
    return std::move(resolvedDBusPolicy).value();
}

} // namespace

utils::error::Result<DBusProxyBusSelection>
parseDBusProxyBusList(std::string_view value)
{
    LINGLONG_TRACE("parse D-Bus proxy bus list");

    if (value.empty()) {
        return LINGLONG_ERR("D-Bus proxy bus list cannot be empty");
    }

    DBusProxyBusSelection result;
    for (auto entry : splitDBusCommaList(value)) {
        if (entry.empty()) {
            return LINGLONG_ERR("D-Bus proxy bus list contains an empty entry");
        }
        if (entry == "session") {
            result.session = true;
        } else if (entry == "system") {
            result.system = true;
        } else {
            return LINGLONG_ERR(
              fmt::format("invalid D-Bus bus '{}', expected 'session' or 'system'", entry));
        }
    }
    return result;
}

utils::error::Result<DBusCliPolicy> parseDBusBusPolicy(std::string_view value)
{
    LINGLONG_TRACE("parse D-Bus bus policy");

    if (value.empty()) {
        return LINGLONG_ERR("D-Bus bus policy cannot be empty");
    }

    auto validateName = [&](std::string_view entry) -> utils::error::Result<void> {
        if (entry.empty() || hasBadDBusPolicyChars(entry)) {
            return LINGLONG_ERR(fmt::format("invalid D-Bus name '{}'", entry));
        }
        return LINGLONG_OK;
    };
    auto validateRule = [&](std::string_view entry) -> utils::error::Result<void> {
        auto pos = entry.find('=');
        if (pos == std::string_view::npos || pos == 0 || pos + 1 >= entry.size()
            || hasBadDBusPolicyChars(entry)) {
            return LINGLONG_ERR(
              fmt::format("invalid D-Bus rule '{}', expected NAME=RULE", entry));
        }
        return LINGLONG_OK;
    };

    DBusCliPolicy policy;
    for (auto entry : splitDBusCommaList(value)) {
        if (entry.empty()) {
            return LINGLONG_ERR("D-Bus bus policy contains an empty entry");
        }

        auto colon = entry.find(':');
        if (colon == std::string_view::npos || colon == 0 || colon + 1 >= entry.size()) {
            return LINGLONG_ERR(
              fmt::format("invalid D-Bus policy entry '{}', expected ACTION:VALUE", entry));
        }

        auto action = entry.substr(0, colon);
        auto policyValue = entry.substr(colon + 1);

        if (action == "see" || action == "talk" || action == "own") {
            auto validation = validateName(policyValue);
            if (!validation) {
                return LINGLONG_ERR(validation);
            }
            if (action == "see") {
                policy.see.emplace_back(policyValue);
            } else if (action == "talk") {
                policy.talk.emplace_back(policyValue);
            } else {
                policy.own.emplace_back(policyValue);
            }
            continue;
        }

        if (action == "call" || action == "broadcast") {
            auto validation = validateRule(policyValue);
            if (!validation) {
                return LINGLONG_ERR(validation);
            }
            if (action == "call") {
                policy.call.emplace_back(policyValue);
            } else {
                policy.broadcast.emplace_back(policyValue);
            }
            continue;
        }

        if (action == "deny") {
            auto denyValue = [&](std::string_view prefix,
                                 std::string_view target,
                                 bool isRule,
                                 std::vector<std::string> &dst)
              -> utils::error::Result<bool> {
                if (target.size() <= prefix.size()
                    || target.substr(0, prefix.size()) != prefix) {
                    return false;
                }
                auto rest = target.substr(prefix.size());
                auto validation = isRule ? validateRule(rest) : validateName(rest);
                if (!validation) {
                    return LINGLONG_ERR(validation);
                }
                dst.emplace_back(rest);
                return true;
            };

            auto handled = denyValue("see:", policyValue, false, policy.denySee);
            if (!handled) {
                return LINGLONG_ERR(handled);
            }
            if (*handled) {
                continue;
            }
            handled = denyValue("talk:", policyValue, false, policy.denyTalk);
            if (!handled) {
                return LINGLONG_ERR(handled);
            }
            if (*handled) {
                continue;
            }
            handled = denyValue("own:", policyValue, false, policy.denyOwn);
            if (!handled) {
                return LINGLONG_ERR(handled);
            }
            if (*handled) {
                continue;
            }
            handled = denyValue("call:", policyValue, true, policy.denyCall);
            if (!handled) {
                return LINGLONG_ERR(handled);
            }
            if (*handled) {
                continue;
            }
            handled = denyValue("broadcast:", policyValue, true, policy.denyBroadcast);
            if (!handled) {
                return LINGLONG_ERR(handled);
            }
            if (*handled) {
                continue;
            }

            auto validation = validateName(policyValue);
            if (!validation) {
                return LINGLONG_ERR(validation);
            }
            policy.denySee.emplace_back(policyValue);
            policy.denyTalk.emplace_back(policyValue);
            policy.denyOwn.emplace_back(policyValue);
            continue;
        }

        return LINGLONG_ERR(fmt::format("unknown D-Bus policy action '{}'", action));
    }

    return policy;
}

int Cli::run(const RunOptions &options)
{
    LINGLONG_TRACE("command run");

    auto userContainerDir = std::filesystem::path{ "/run/linglong" } / std::to_string(getuid());
    if (auto ret = utils::ensureDirectory(userContainerDir, common::shared_directory_permissions);
        !ret) {
        this->printer.printErr(ret.error());
        return -1;
    }

    auto fuzzyRef = package::FuzzyReference::parse(options.appid);
    if (!fuzzyRef) {
        this->printer.printErr(fuzzyRef.error());
        return -1;
    }

    auto repo = this->getRepo();
    if (!repo) {
        this->printer.printErr(repo.error());
        return -1;
    }

    auto curAppRef = (*repo)->clearReferenceLocal(*fuzzyRef);
    if (!curAppRef) {
        this->printer.printErr(curAppRef.error());
        return -1;
    }

    auto loaded = linglong::utils::loadRuntimeConfig(options.appid, options.instance.value_or(""));
    if (!loaded) {
        this->printer.printErr(loaded.error());
        return -1;
    }

    auto dbusOptions = filterDBusRunOptions(options.dbus, *loaded);
    if (!dbusOptions) {
        this->printer.printErr(dbusOptions.error());
        return -1;
    }

    std::optional<std::string> effectiveInstance = options.instance;
    if (options.debug) {
        effectiveInstance = makeDebugInstanceID();
    }

    linglong::runtime::ResolveOptions opts;
    auto applied = opts.applyOptions(*loaded, options);
    if (!applied) {
        this->printer.printErr(applied.error());
        return -1;
    }
    opts.instance = effectiveInstance;
    const auto generation = runtime::loadCdiDriverGeneration(common::dir::cdiDriverRuntimeDir);
    auto devices = runtime::resolveCdiDevices(generation, *loaded, options);
    if (!devices) {
        this->printer.printErr(devices.error());
        return -1;
    }
    opts.cdiDevices = std::move(*devices);

    bool nvidiaCdiFound = false;
    if (opts.cdiDevices) {
        nvidiaCdiFound = std::any_of(opts.cdiDevices->begin(),
                                     opts.cdiDevices->end(),
                                     [](const api::types::v1::CdiDeviceEntry &device) {
                                         return device.kind == "nvidia.com/gpu";
                                     });
    }

    if (!nvidiaCdiFound) {
        detectDrivers();
    }

    auto runContext = std::make_unique<runtime::RunContext>(**repo);
    auto res = runContext->resolve(*curAppRef, opts);
    if (!res) {
        handleCommonError(res.error());
        return -1;
    }

    if (options.debug) {
        auto installRes = ensureBaseDevelopModule(*runContext);
        if (!installRes) {
            this->printer.printErr(installRes.error());
            return -1;
        }

        repo = this->getRepo(true);
        if (!repo) {
            this->printer.printErr(repo.error());
            return -1;
        }

        runContext = std::make_unique<runtime::RunContext>(**repo);
        res = runContext->resolve(*curAppRef, opts);
        if (!res) {
            handleCommonError(res.error());
            return -1;
        }
    }

    auto resolvedDBusPolicy = resolveRunDBusPolicy(*runContext, *loaded, *dbusOptions);
    if (!resolvedDBusPolicy) {
        this->printer.printErr(resolvedDBusPolicy.error());
        return -1;
    }
    runContext->setDBusPolicy(runtime::toDBusProxyConfig(*resolvedDBusPolicy));

    auto runContextCfg = runContext->getConfig();
    LogD("RunContext Config:\n{}", nlohmann::json(runContextCfg).dump());

    auto containerID = runContext->getContainerId();
    LogD("run {} with container id: {}", curAppRef->toString(), containerID);

    auto targetItem = runContext->getCachedTargetItem();
    if (!targetItem) {
        this->printer.printErr(LINGLONG_ERRV("failed to get cached target item", targetItem));
        return -1;
    }
    const auto &info = targetItem->info;

    auto commands = options.commands;
    if (options.commands.empty()) {
        commands = info.command.value_or(std::vector<std::string>{ "bash" });
    }
    commands = filePathMapping(commands, options);

    const auto lockName = fmt::format(".cli.{}.lock", containerID);
    auto cliLockRet = utils::filelock::FileLock::create(userContainerDir / lockName,
                                                        utils::filelock::LockType::Write);
    if (!cliLockRet) {
        this->printer.printErr(cliLockRet.error());
        return -1;
    }
    auto cli_lock = std::move(cliLockRet).value();

    while (true) {
        auto lock_ret = cli_lock.tryLock(utils::filelock::LockType::Write);
        if (!lock_ret) {
            this->printer.printErr(lock_ret.error());
            return -1;
        }

        if (*lock_ret) {
            break;
        }

        auto ret = reuseContainer(containerID, commands);
        if (!ret) {
            LogW("unexpected reuse error: {}", ret.error());
            return -1;
        }

        if (*ret > 0) {
            // reuse succeeded; return the actual command exit code
            return *ret - 1;
        }

        if (*ret < 0) {
            LogE("failed to reuse container");
            return -1;
        }

        // reuse failed, try again
        using namespace std::chrono_literals;
        std::this_thread::sleep_for(3s);
    }

    LogD("start a new container");
    // this lambda will dump reference of containerID, app, base and runtime to
    // /run/linglong/<uid>/<pid> to store these needed information
    auto dumpContainerInfo = [&userContainerDir, &runContext, this]() -> bool {
        LINGLONG_TRACE("dump info")
        auto repoLock = utils::filelock::FileLock::create(common::dir::repoLockPath,
                                                          utils::filelock::LockType::Read,
                                                          false);
        if (!repoLock) {
            LogD("failed to create repo lock");
            this->printer.printErr(repoLock.error());
            return false;
        }
        auto lock = std::move(repoLock).value();
        auto ret = lock.lock(utils::filelock::LockType::Read);
        if (!ret) {
            LogD("failed to lock repo");
            this->printer.printErr(ret.error());
            return false;
        }

        auto pidFile = userContainerDir / std::to_string(getpid());
        auto result = utils::writeFile(pidFile,
                                       nlohmann::json(runContext->stateInfo()).dump(),
                                       common::shared_file_permissions);
        if (!result) {
            this->printer.printErr(result.error());
            return false;
        }

        return true;
    };

    if (!dumpContainerInfo()) {
        return -1;
    }

    auto pidFileGuard = utils::finally::finally([&userContainerDir]() {
        std::error_code ec;
        std::filesystem::remove(userContainerDir / std::to_string(::getpid()), ec);
    });

    auto cacheRes = this->ensureCache(*runContext);
    if (!cacheRes) {
        handleCommonError(cacheRes.error());
        return -1;
    }

    auto namespaceRes = linglong::utils::needRunInNamespace();
    if (!namespaceRes) {
        this->printer.printErr(namespaceRes.error());
        return -1;
    }

    if (*namespaceRes) {
        LogD("run in new namespace");
        const auto qtArgs = QCoreApplication::arguments();
        auto selfExe = linglong::utils::getSelfExe();
        if (!selfExe) {
            this->printer.printErr(selfExe.error());
            return -1;
        }

        std::vector<std::string> args;
        args.reserve(static_cast<std::size_t>(qtArgs.size()) + 2);
        for (const auto &arg : qtArgs) {
            args.emplace_back(arg.toStdString());
        }
        args[0] = std::move(*selfExe);

        auto insertPos = std::find(args.begin(), args.end(), std::string{ "run" });
        if (insertPos == args.end()) {
            this->printer.printErr(LINGLONG_ERRV("failed to locate run subcommand"));
            return -1;
        }

        auto contextJson = nlohmann::json(runContext->getConfig()).dump();
        args.insert(insertPos + 1, { "--run-context", contextJson });

        std::vector<char *> argPointers;
        argPointers.reserve(args.size() + 1);
        for (auto &arg : args) {
            argPointers.push_back(arg.data());
        }
        argPointers.push_back(nullptr);

        auto runRes = linglong::utils::runInNamespace(static_cast<int>(args.size()),
                                                      argPointers.data(),
                                                      geteuid(),
                                                      getegid());
        if (!runRes) {
            this->printer.printErr(runRes.error());
            return -1;
        }

        return *runRes;
    }

    return this->runResolvedContext(*runContext,
                                    options,
                                    std::move(*loaded),
                                    std::move(*resolvedDBusPolicy));
}

int Cli::runWithContext(const RunOptions &options)
{
    LINGLONG_TRACE("command run with context");

    if (!options.runContext) {
        this->printer.printErr(LINGLONG_ERRV("run context is required"));
        return -1;
    }

    api::types::v1::RunContextConfig cfg;
    try {
        cfg = nlohmann::json::parse(*options.runContext).get<api::types::v1::RunContextConfig>();
    } catch (const std::exception &e) {
        this->printer.printErr(
          LINGLONG_ERRV(fmt::format("failed to parse run context: {}", e.what())));
        return -1;
    }

    auto loaded = linglong::utils::loadRuntimeConfig(options.appid, options.instance.value_or(""));
    if (!loaded) {
        this->printer.printErr(loaded.error());
        return -1;
    }
    auto runtimeConfig = std::move(loaded).value();

    auto repo = this->getRepo();
    if (!repo) {
        this->printer.printErr(repo.error());
        return -1;
    }

    runtime::RunContext runContext(**repo);
    auto res = runContext.resolve(cfg);
    if (!res) {
        this->printer.printErr(res.error());
        return -1;
    }

    auto dbusOptions = filterDBusRunOptions(options.dbus, runtimeConfig, false);
    if (!dbusOptions) {
        this->printer.printErr(dbusOptions.error());
        return -1;
    }
    auto resolvedDBusPolicy = resolveRunDBusPolicy(runContext, runtimeConfig, *dbusOptions);
    if (!resolvedDBusPolicy) {
        this->printer.printErr(resolvedDBusPolicy.error());
        return -1;
    }
    runContext.setDBusPolicy(runtime::toDBusProxyConfig(*resolvedDBusPolicy));

    return this->runResolvedContext(runContext,
                                    options,
                                    std::move(runtimeConfig),
                                    std::move(*resolvedDBusPolicy));
}

utils::error::Result<void> Cli::ensureBaseDevelopModule(runtime::RunContext &runContext)
{
    LINGLONG_TRACE("ensure base develop module");

    const auto &baseLayer = runContext.getBaseLayer();
    if (!baseLayer) {
        return LINGLONG_ERR("run context has no base layer");
    }

    const auto &baseRef = baseLayer->getReference();
    auto modules = runContext.getRepo().getModuleList(baseRef);
    if (std::find(modules.begin(), modules.end(), DebugDevelopModule) != modules.end()) {
        return LINGLONG_OK;
    }

    this->printer.printMessage(
      fmt::format(_("Base {} has no develop module installed, installing it now."),
                  baseRef.toString()));

    auto installResult = this->install(InstallOptions{
      .appid = baseRef.toString(),
      .module = DebugDevelopModule,
    });
    if (installResult != 0) {
        return LINGLONG_ERR(
          fmt::format("failed to install develop module for base {}", baseRef.toString()));
    }

    return LINGLONG_OK;
}

int Cli::runResolvedContext(runtime::RunContext &runContext,
                            const RunOptions &options,
                            std::optional<api::types::v1::RuntimeConfigure> runtimeConfig,
                            std::optional<runtime::ResolvedDBusPolicy> resolvedDBusPolicy)
{
    LINGLONG_TRACE("run resolved context");

    auto dbusOptions = filterDBusRunOptions(options.dbus,
                                            runtimeConfig,
                                            !options.runContext.has_value());
    if (!dbusOptions) {
        this->printer.printErr(dbusOptions.error());
        return -1;
    }

    auto targetItem = runContext.getCachedTargetItem();
    if (!targetItem) {
        this->printer.printErr(LINGLONG_ERRV("failed to get cached target item", targetItem));
        return -1;
    }

    auto debugOptions = options;
    if (debugOptions.debug) {
        debugOptions.debugSymbolDir =
          mergeDebugSymbolDir(debugOptions.debugSymbolDir, makeDebugSymbolDir(runContext));
    }

    auto commands = debugOptions.commands;
    if (options.commands.empty()) {
        commands = targetItem->info.command.value_or(std::vector<std::string>{ "bash" });
    }
    commands = filePathMapping(commands, debugOptions);
    if (debugOptions.debug) {
        commands = makeDebugCommand(debugOptions, std::move(commands));
    }

    auto appCache =
      common::dir::getContainerCacheDir(targetItem->commit, runContext.getContainerId());

    runtime::RunContainerOptions runOptions;
    runOptions.enableSecurityContext(runtime::getDefaultSecurityContexts());
    runOptions.common.containerCachePath = appCache;
    runOptions.lockName = ".lock";
    if (runtimeConfig) {
        auto runtimeConfigRes = runOptions.applyRuntimeConfig(*runtimeConfig);
        if (!runtimeConfigRes) {
            this->printer.printErr(runtimeConfigRes.error());
            return -1;
        }
    }
    auto res = runOptions.applyCliRunOptions(debugOptions);
    if (!res) {
        this->printer.printErr(res.error());
        return -1;
    }

    if (!resolvedDBusPolicy) {
        auto policy = resolveRunDBusPolicy(runContext, runtimeConfig, *dbusOptions);
        if (!policy) {
            this->printer.printErr(policy.error());
            return -1;
        }
        resolvedDBusPolicy = std::move(*policy);
    }
    if (resolvedDBusPolicy->session.enabled || resolvedDBusPolicy->system.enabled) {
        runOptions.dbusPolicy = std::move(*resolvedDBusPolicy);
    }

    const auto &appid = runContext.getTargetID();
    if (!options.disableXdp.has_value() && !utils::isValidXdgDesktopPortalId(appid)) {
        LogW("appid '{}' doesn't conform to XDP ID specification, disabling XDP integration. "
             "Use --enable-xdp to override.",
             appid);
        runOptions.disableXdp = true;
    }

    auto containerRet = this->containerBuilder.createRunContainer(runContext, runOptions);
    if (!containerRet) {
        this->printer.printErr(containerRet.error());
        return -1;
    }
    auto container = std::move(containerRet).value();

    auto containerLock =
      utils::filelock::FileLock::create(container->bundle() / runOptions.lockName,
                                        utils::filelock::LockType::Write);
    if (!containerLock) {
        this->printer.printErr(containerLock.error());
        return -1;
    }
    auto lock = std::move(containerLock).value();
    auto lockRet = lock.tryLock(utils::filelock::LockType::Write);
    if (!lockRet) {
        this->printer.printErr(lockRet.error());
        return -1;
    }

    if (!*lockRet) {
        this->printer.printErr(LINGLONG_ERRV("failed to acquire container lock"));
        return -1;
    }

    auto fd = lock.nativeHandle();
    const auto &content = "initializing";
    if (::write(fd, static_cast<const void *>(content), sizeof(content) - 1) == -1) {
        this->printer.printErr(LINGLONG_ERRV(
          fmt::format("failed to write to lock file: {}", common::error::errorString(errno))));
        return -1;
    }

    auto ret = lock.unlock();
    if (!ret) {
        this->printer.printErr(ret.error());
        return -1;
    }

    auto process = ocppi::runtime::config::types::Process{ .args = std::move(commands) };
    if (debugOptions.debug) {
        printDebugAttachHint(debugOptions);
    }
    if (!debugOptions.workdir.value_or("").empty()) {
        auto workdir = std::filesystem::path(debugOptions.workdir.value());
        if (!workdir.is_absolute()) {
            auto msg = fmt::format("Workdir must be an absolute path: {}", workdir);
            this->printer.printErr(LINGLONG_ERRV(msg));
            return -1;
        }
        process.cwd = workdir;
    }

    auto result = container->run(process, {});
    if (!result) {
        this->printer.printErr(result.error());
        return -1;
    }

    return 0;
}

int Cli::enter(const EnterOptions &options)
{
    LINGLONG_TRACE("ll-cli exec");
    auto containerIDList = this->getRunningAppContainers(options.instance);
    if (!containerIDList) {
        this->printer.printErr(containerIDList.error());
        return -1;
    }

    if (containerIDList->empty()) {
        this->printer.printErr(LINGLONG_ERRV("no container found"));
        return -1;
    }

    auto containerID = containerIDList->front();
    LogI("select container id: {}", containerID);
    auto commands = options.commands;
    if (commands.empty()) {
        commands = utils::BashCommandHelper::generateDefaultBashCommand();
    }

    auto opt = ocppi::runtime::ExecOption{ .tty = true, .uid = ::getuid(), .gid = ::getgid() };

    auto result =
      this->ociCLI.exec(containerID, commands[0], { commands.begin() + 1, commands.end() }, opt);
    if (!result) {
        auto err = LINGLONG_ERRV(result);
        this->printer.printErr(err);
        try {
            std::rethrow_exception(result.error());
        } catch (const ocppi::cli::CommandFailedError &e) {
            return e.exitStatus();
        } catch (...) {
            return -1;
        }
    }
    return 0;
}

utils::error::Result<std::vector<api::types::v1::CliContainer>>
Cli::getCurrentContainers() const noexcept
{
    LINGLONG_TRACE("get current running containers")

    auto containersRet = this->ociCLI.list();
    if (!containersRet) {
        return LINGLONG_ERR(containersRet);
    }
    auto containers = std::move(containersRet).value();

    std::vector<api::types::v1::CliContainer> myContainers;
    auto infoDir = std::filesystem::path{ "/run/linglong" } / std::to_string(::getuid());

    std::error_code ec;
    auto it = std::filesystem::directory_iterator{ infoDir, ec };
    if (ec) {
        if (ec == std::errc::no_such_file_or_directory) {
            return myContainers;
        }

        return LINGLONG_ERR(fmt::format("failed to list {}", infoDir), ec);
    }

    for (const auto &pidFile : it) {
        const auto &file = pidFile.path();
        const auto &process = "/proc" / file.filename();

        std::error_code ec;
        if (!std::filesystem::exists(process, ec)) {
            // this process may exit abnormally, skip it.
            LogD("{} doesn't exist", process.string());
            continue;
        }

        if (pidFile.file_size(ec) == 0) {
            continue;
        }

        auto info = linglong::utils::serialize::LoadJSONFile<
          linglong::api::types::v1::ContainerProcessStateInfo>(file);
        if (!info) {
            LogD("load info from {}: {}", file.string(), info.error());
            continue;
        }

        auto container = std::find_if(containers.begin(),
                                      containers.end(),
                                      [&info](const ocppi::types::ContainerListItem &item) {
                                          return item.id == info->containerID;
                                      });
        if (container == containers.cend()) {
            LogD("couldn't find container that process {} belongs to", file.filename().string());
            continue;
        }

        myContainers.emplace_back(api::types::v1::CliContainer{
          .id = std::move(info->containerID),
          .package = !info->app.empty()
            ? info->app
            : (info->runtime && !info->runtime->empty() ? *info->runtime : info->base),
          .pid = container->pid,
        });
    }

    return myContainers;
}

int Cli::ps(const PsOptions &options)
{
    auto myContainers = getCurrentContainers();
    if (!myContainers) {
        this->printer.printErr(myContainers.error());
        return -1;
    }

    if (!options.noTruncate) {
        std::for_each(myContainers->begin(),
                      myContainers->end(),
                      [](api::types::v1::CliContainer &container) {
                          container.id = container.id.substr(0, ContainerIDDisplayLength);
                      });
    }

    this->printer.printContainers(*myContainers);

    return 0;
}

bool Cli::isContainerIDMatch(const std::string &containerID, const std::string &shortID)
{
    if (containerID == shortID) {
        return true;
    }

    if (shortID.size() < ContainerIDDisplayLength) {
        return false;
    }

    return common::strings::starts_with(containerID, shortID);
}

utils::error::Result<std::vector<std::string>> Cli::getRunningAppContainers(const std::string &id)
{
    LINGLONG_TRACE("get app running containers");

    std::vector<std::string> containerIDList{};
    auto containers = getCurrentContainers();
    if (!containers) {
        return LINGLONG_ERR(containers);
    }

    for (const auto &container : *containers) {
        // first check if the id matches container id, then check if the id matches package appid or
        // reference
        if (isContainerIDMatch(container.id, id)) {
            containerIDList.emplace_back(container.id);
            continue;
        }

        auto ref = package::Reference::parse(container.package);
        if (!ref) {
            LogW("{}", ref.error());
            continue;
        }

        if (ref->id == id || ref->toString() == id) {
            containerIDList.emplace_back(container.id);
        }
    }

    if (containerIDList.size() > 1) {
        auto msg =
          fmt::format("multiple running containers match the specified identifier '{}': {}. "
                      "Please specify a more specific identifier.",
                      id,
                      containerIDList);
        return LINGLONG_ERR(msg);
    }

    return containerIDList;
}

int Cli::kill(const KillOptions &options)
{
    LINGLONG_TRACE("command kill");

    auto containerIDList = this->getRunningAppContainers(options.appid);
    if (!containerIDList) {
        this->printer.printErr(containerIDList.error());
        return -1;
    }

    if (containerIDList->empty()) {
        this->printer.printErr(LINGLONG_ERRV("no container found"));
        return -1;
    }

    auto ret = 0;
    for (const auto &containerID : *containerIDList) {
        LogI("select container id {}", containerID);
        auto result = this->ociCLI.kill(ocppi::runtime::ContainerID(containerID),
                                        ocppi::runtime::Signal(options.signal));
        if (!result) {
            auto err = LINGLONG_ERRV(result);
            this->printer.printErr(err);
            ret = -1;
        }
    }

    return ret;
}

void Cli::cancelCurrentTask()
{
    if (this->task != nullptr) {
        LogD("cancel running task");
        this->task->Cancel();
    }
}

int Cli::installFromFile(const QFileInfo &fileInfo,
                         const api::types::v1::CommonOptions &commonOptions)
{
    auto filePath = fileInfo.absoluteFilePath();
    LINGLONG_TRACE(fmt::format("install from file {}", filePath.toStdString()));

    LogI("install from file {}", filePath.toStdString());
    QFile file{ filePath };
    if (!file.open(QIODevice::ReadOnly | QIODevice::ExistingOnly)) {
        auto err = LINGLONG_ERR(file.errorString().toStdString());
        this->printer.printErr(err.value());
        return -1;
    }

    QDBusUnixFileDescriptor dbusFileDescriptor(file.handle());

    auto pkgMan = this->getPkgMan();
    if (!pkgMan) {
        this->printer.printErr(pkgMan.error());
        return -1;
    }

    auto caps = (*pkgMan)->connection().connectionCapabilities();
    if (!(caps & QDBusConnection::UnixFileDescriptorPassing)) {
        this->printer.printErr(LINGLONG_ERRV("peer connection does not support Unix FD passing"));
        return -1;
    }

    auto pendingReply = (*pkgMan)->InstallFromFile(dbusFileDescriptor,
                                                   fileInfo.suffix(),
                                                   common::serialize::toQVariantMap(commonOptions));
    auto res = runTaskSync(pendingReply, TaskType::InstallFromFile);
    if (!res) {
        this->handleInstallFromFileError(res.error());
        return -1;
    }

    if (!printCommonResult(*res)) {
        return -1;
    }

    updateAM();

    return 0;
}

int Cli::install(const InstallOptions &options)
{
    LINGLONG_TRACE("command install");

    auto params =
      api::types::v1::PackageManager1InstallParameters{ .options = { .force = false,
                                                                     .skipInteraction = false } };
    params.options.force = options.forceOpt;
    params.options.skipInteraction = options.confirmOpt;
    params.options.noAutoPrune = options.noAutoPrune;
    params.repo = options.repo;

    const std::filesystem::path localPath{ options.appid };
    std::error_code ec;
    const auto pathExists = std::filesystem::exists(localPath, ec);
    if (pathExists) {
        if (!std::filesystem::is_regular_file(localPath, ec)) {
            this->printer.printErr(
              LINGLONG_ERRV(fmt::format(_("{} is not a regular file; expected a .layer or .uab "
                                          "file."),
                                        options.appid),
                            utils::error::ErrorCode::AppInstallUnsupportedFileFormat));
            return -1;
        }

        const auto extension = localPath.extension();
        const auto isSupportedPackageFile = extension == ".layer" || extension == ".uab";
        if (!isSupportedPackageFile) {
            this->printer.printErr(LINGLONG_ERRV(
              fmt::format(_("Unsupported file format {}; expected a .layer or .uab file."),
                          options.appid),
              utils::error::ErrorCode::AppInstallUnsupportedFileFormat));
            return -1;
        }

        return installFromFile(QFileInfo{ QString::fromStdString(options.appid) }, params.options);
    } else {
        const auto isExplicitPath = localPath.is_absolute()
          || common::strings::starts_with(localPath.string(), "./")
          || common::strings::starts_with(localPath.string(), "../");
        if (isExplicitPath) {
            this->printer.printErr(
              LINGLONG_ERRV(fmt::format(_("Package file {} does not exist."), options.appid)));
            return -1;
        }
    }

    auto fuzzyRef = package::FuzzyReference::parse(options.appid);
    if (!fuzzyRef) {
        this->printer.printErr(fuzzyRef.error());
        return -1;
    }

    params.package.id = fuzzyRef->id;
    if (fuzzyRef->channel) {
        params.package.channel = fuzzyRef->channel;
    }
    if (fuzzyRef->version) {
        params.package.version = fuzzyRef->version;
    }

    if (!options.module.empty()) {
        params.package.modules = { options.module };
    } else {
        params.package.modules = getAutoModuleList();
    }

    LogD("install module: {}", common::strings::join(*params.package.modules));

    auto pkgMan = this->getPkgMan();
    if (!pkgMan) {
        this->printer.printErr(pkgMan.error());
        return -1;
    }

    auto pendingReply = (*pkgMan)->Install(common::serialize::toQVariantMap(params));
    auto res = runTaskSync(pendingReply, TaskType::Install);
    if (!res) {
        handleInstallError(res.error(), params);
        return -1;
    }

    if (!printCommonResult(*res)) {
        return -1;
    }

    updateAM();
    return 0;
}

int Cli::upgrade(const UpgradeOptions &options)
{
    LINGLONG_TRACE("command upgrade");

    std::vector<package::Reference> toUpgrade;
    if (!options.appid.empty()) {
        auto fuzzyRef = package::FuzzyReference::parse(options.appid);
        if (!fuzzyRef) {
            this->printer.printErr(fuzzyRef.error());
            return -1;
        }

        auto repo = this->getRepo();
        if (!repo) {
            this->printer.printErr(repo.error());
            return -1;
        }

        auto localRef = (*repo)->clearReferenceLocal(*fuzzyRef);
        if (!localRef) {
            this->printer.printMessage(
              fmt::format(_("Application {} is not installed."), options.appid));
            return -1;
        }

        auto layerItemRet = (*repo)->getLayerItem(*localRef);
        if (!layerItemRet) {
            this->printer.printErr(layerItemRet.error());
            return -1;
        }
        if (layerItemRet->info.kind != "app") {
            this->printer.printMessage(fmt::format(_("{} is not an application."), options.appid));
            return -1;
        }
        toUpgrade.emplace_back(std::move(localRef).value());
    }

    api::types::v1::PackageManager1UpdateParameters params;
    params.depsOnly = options.depsOnly;
    params.noAutoPrune = options.noAutoPrune;
    for (const auto &ref : toUpgrade) {
        api::types::v1::PackageManager1Package package;
        package.id = ref.id;
        package.channel = ref.channel;
        params.packages.emplace_back(std::move(package));
    }

    auto pkgMan = this->getPkgMan();
    if (!pkgMan) {
        this->printer.printErr(pkgMan.error());
        return -1;
    }

    auto pendingReply = (*pkgMan)->Update(common::serialize::toQVariantMap(params));
    auto res = runTaskSync(pendingReply, TaskType::Upgrade);
    if (!res) {
        handleUpgradeError(res.error());
        return -1;
    }

    if (!printCommonResult(*res)) {
        return -1;
    }

    updateAM();

    return 0;
}

int Cli::search(const SearchOptions &options)
{
    LINGLONG_TRACE("command search");

    auto params = api::types::v1::PackageManager1SearchParameters{
        .id = options.appid,
        .repos = {},
    };

    auto repo = this->getRepo();
    if (!repo) {
        this->printer.printErr(repo.error());
        return -1;
    }

    auto repoConfig = (*repo)->getOrderedConfig();
    if (repoConfig.repos.empty()) {
        this->printer.printErr(LINGLONG_ERRV("no repo found"));
        return -1;
    }

    if (options.repo) {
        auto it = std::find_if(repoConfig.repos.begin(),
                               repoConfig.repos.end(),
                               [&options](const api::types::v1::Repo &repo) {
                                   return repo.alias.value_or(repo.name) == options.repo.value();
                               });
        if (it == repoConfig.repos.end()) {
            this->printer.printErr(
              LINGLONG_ERRV(fmt::format("repo {} not found", options.repo.value())));
            return -1;
        }
        params.repos.emplace_back(options.repo.value());
    } else {
        // search all repos
        for (const auto &repo : repoConfig.repos) {
            params.repos.emplace_back(repo.alias.value_or(repo.name));
        }
    }

    auto pkgMan = this->getPkgMan();
    if (!pkgMan) {
        this->printer.printErr(pkgMan.error());
        return -1;
    }

    auto pendingReply = (*pkgMan)->Search(common::serialize::toQVariantMap(params));
    auto result = runTaskSync(pendingReply, TaskType::Search);
    if (!result) {
        handleCommonError(result.error());
        return -1;
    }

    return handleSearchResult(*result, options) ? 0 : -1;
}

int Cli::prune()
{
    LINGLONG_TRACE("command prune");

    auto pkgMan = this->getPkgMan();
    if (!pkgMan) {
        this->printer.printErr(pkgMan.error());
        return -1;
    }

    auto pendingReply = (*pkgMan)->Prune();
    auto result = runTaskSync(pendingReply, TaskType::Prune);
    if (!result) {
        handleCommonError(result.error());
        return -1;
    }

    auto pruneResult =
      common::serialize::fromQVariantMap<api::types::v1::PackageManager1PruneResult>(*result);
    if (!pruneResult) {
        this->printer.printErr(pruneResult.error());
        return -1;
    }

    if (!pruneResult->packages) {
        this->printer.printErr(LINGLONG_ERRV("No packages to prune."));
        return 0;
    }

    this->printer.printPruneResult(*pruneResult->packages);
    return 0;
}

int Cli::uninstall(const UninstallOptions &options)
{
    LINGLONG_TRACE("command uninstall");

    auto fuzzyRef = package::FuzzyReference::parse(options.appid);
    if (!fuzzyRef) {
        this->printer.printErr(fuzzyRef.error());
        return -1;
    }

    auto params = api::types::v1::PackageManager1UninstallParameters{};
    params.options = api::types::v1::CommonOptions{
        .force = options.forceOpt,
        .skipInteraction = false,
    };
    params.options.noAutoPrune = options.noAutoPrune;
    params.package.id = fuzzyRef->id;
    if (fuzzyRef->channel) {
        params.package.channel = fuzzyRef->channel;
    }
    if (fuzzyRef->version) {
        params.package.version = fuzzyRef->version;
    }
    if (!options.module.empty()) {
        params.package.packageManager1PackageModule = options.module;
    }

    auto pkgMan = this->getPkgMan();
    if (!pkgMan) {
        this->printer.printErr(pkgMan.error());
        return -1;
    }

    auto pendingReply = (*pkgMan)->Uninstall(common::serialize::toQVariantMap(params));
    auto res = runTaskSync(pendingReply, TaskType::Uninstall);
    if (!res) {
        this->handleUninstallError(res.error());
        return -1;
    }

    if (!printCommonResult(*res)) {
        return -1;
    }

    return 0;
}

int Cli::list(const ListOptions &options)
{
    if (options.showUpgradeList) {
        auto upgradeList = this->listUpgradable();
        if (!upgradeList) {
            this->printer.printErr(upgradeList.error());
            return -1;
        }
        // 按id排序
        std::sort(upgradeList->begin(), upgradeList->end(), [](const auto &lhs, const auto &rhs) {
            return lhs.id < rhs.id;
        });
        this->printer.printUpgradeList(*upgradeList);
        return 0;
    }
    auto repo = this->getRepo();
    if (!repo) {
        this->printer.printErr(repo.error());
        return -1;
    }

    auto items = (*repo)->listLayerItem();
    if (!items) {
        this->printer.printErr(items.error());
        return -1;
    }
    std::vector<api::types::v1::PackageInfoDisplay> list;
    for (const auto &item : *items) {
        nlohmann::json json = item.info;
        auto m = json.get<api::types::v1::PackageInfoDisplay>();
        auto t = (*repo)->getLayerCreateTime(item);
        if (t.has_value()) {
            m.installTime = *t;
        }
        list.push_back(std::move(m));
    }
    if (!options.type.empty()) {
        filterPackageInfosByType(list, options.type);
    }
    // 按id排序
    std::sort(list.begin(), list.end(), [](const auto &lhs, const auto &rhs) {
        return lhs.id < rhs.id;
    });
    this->printer.printPackages(list);
    return 0;
}

int Cli::size(const SizeOptions &options)
{
    auto repo = this->getRepo();
    if (!repo) {
        this->printer.printErr(repo.error());
        return -1;
    }

    auto items = (*repo)->listLayerItem();
    if (!items) {
        this->printer.printErr(items.error());
        return -1;
    }

    std::vector<Printer::ModuleSizeInfo> moduleSizes;
    moduleSizes.reserve(items->size());
    std::vector<std::filesystem::path> modulePaths;
    modulePaths.reserve(items->size());

    for (const auto &item : *items) {
        if (item.deleted.value_or(false)) {
            continue;
        }

        auto ref = package::Reference::fromPackageInfo(item.info);
        if (!ref) {
            this->printer.printErr(ref.error());
            return -1;
        }

        auto layerDir = (*repo)->getLayerDir(*ref, item.info.packageInfoV2Module);
        if (!layerDir) {
            this->printer.printErr(layerDir.error());
            return -1;
        }

        moduleSizes.push_back(Printer::ModuleSizeInfo{
          .id = item.info.id,
          .name = item.info.name,
          .version = item.info.version,
          .channel = item.info.channel,
          .module = item.info.packageInfoV2Module,
        });
        modulePaths.push_back(layerDir->path());
    }

    auto calculatedSizes = calculateModuleSizes(modulePaths);
    if (!calculatedSizes) {
        this->printer.printErr(calculatedSizes.error());
        return -1;
    }

    for (std::size_t index = 0; index < moduleSizes.size(); ++index) {
        moduleSizes[index].exclusiveSize = calculatedSizes->moduleSizes.at(index).exclusiveSize;
        moduleSizes[index].sharedSize = calculatedSizes->moduleSizes.at(index).sharedSize;
        moduleSizes[index].logicalSize = calculatedSizes->moduleSizes.at(index).logicalSize;
        moduleSizes[index].actualSize = calculatedSizes->moduleSizes.at(index).actualSize;
    }

    std::sort(moduleSizes.begin(), moduleSizes.end(), [&options](const auto &lhs, const auto &rhs) {
        auto compareSize = [&options, &lhs, &rhs](std::uint64_t lhsSize, std::uint64_t rhsSize) {
            if (lhsSize == rhsSize) {
                return moduleNameLess(lhs, rhs);
            }

            return options.ascending ? lhsSize < rhsSize : lhsSize > rhsSize;
        };

        if (options.sortBy == "id") {
            return options.ascending ? moduleNameLess(lhs, rhs) : moduleNameLess(rhs, lhs);
        }
        if (options.sortBy == "logical") {
            return compareSize(lhs.logicalSize, rhs.logicalSize);
        }
        if (options.sortBy == "exclusive") {
            return compareSize(lhs.exclusiveSize, rhs.exclusiveSize);
        }
        if (options.sortBy == "shared") {
            return compareSize(lhs.sharedSize, rhs.sharedSize);
        }

        return compareSize(lhs.actualSize, rhs.actualSize);
    });

    auto repoSize = calculateRealDiskUsage((*repo)->getRepoDir());
    if (!repoSize) {
        this->printer.printErr(repoSize.error());
        return -1;
    }

    this->printer.printModuleSizes(moduleSizes, calculatedSizes->actualTotalSize, *repoSize);
    return 0;
}

int Cli::depends(const DependsOptions &options)
{
    LINGLONG_TRACE("command depends");

    auto repo = this->getRepo();
    if (!repo) {
        this->printer.printErr(repo.error());
        return -1;
    }

    std::vector<package::Reference> appRefs;
    if (options.appid.empty()) {
        auto items = (*repo)->listLayerItem();
        if (!items) {
            this->printer.printErr(items.error());
            return -1;
        }

        std::unordered_set<std::string> seen;
        for (const auto &item : *items) {
            if (item.deleted.value_or(false) || item.info.kind != "app"
                || item.info.packageInfoV2Module != "binary") {
                continue;
            }

            auto ref = package::Reference::fromPackageInfo(item.info);
            if (!ref) {
                this->printer.printErr(ref.error());
                return -1;
            }

            if (seen.insert(ref->toString()).second) {
                appRefs.push_back(std::move(ref).value());
            }
        }
    } else {
        auto fuzzyRef = package::FuzzyReference::parse(options.appid);
        if (!fuzzyRef) {
            this->printer.printErr(fuzzyRef.error());
            return -1;
        }

        auto appRef = (*repo)->clearReferenceLocal(*fuzzyRef);
        if (!appRef) {
            this->printer.printErr(appRef.error());
            return -1;
        }

        auto item = (*repo)->getLayerItem(*appRef);
        if (!item) {
            this->printer.printErr(item.error());
            return -1;
        }
        if (item->info.kind != "app") {
            this->printer.printErr(
              LINGLONG_ERRV(fmt::format("{} is not an app", appRef->toString())));
            return -1;
        }

        appRefs.push_back(std::move(appRef).value());
    }

    std::sort(appRefs.begin(), appRefs.end(), [](const auto &lhs, const auto &rhs) {
        return lhs.toString() < rhs.toString();
    });

    std::vector<DependsNode> trees;
    for (const auto &appRef : appRefs) {
        runtime::RunContext runContext(**repo);
        runtime::ResolveOptions resolveOptions;
        resolveOptions.resolveRuntimeEnvironment = false;
        auto resolveResult = runContext.resolve(appRef, resolveOptions);
        if (!resolveResult) {
            this->printer.printErr(resolveResult.error());
            return -1;
        }

        const auto &baseLayer = runContext.getBaseLayer();
        if (!baseLayer) {
            this->printer.printErr(
              LINGLONG_ERRV(fmt::format("failed to resolve base for {}", appRef.toString())));
            return -1;
        }

        auto addExtensions = [&runContext](DependsNode &targetNode, const std::string &targetRef) {
            for (const auto &extension : runContext.getExtensionLayers()) {
                const auto &extensionInfo = extension.getExtensionInfo();
                if (!extensionInfo || extensionInfo->forRef != targetRef) {
                    continue;
                }

                appendDependsNode(targetNode.children,
                                  extension.getReference().toString(),
                                  extension.getCachedItem().info.kind);
            }
        };

        const auto baseRef = baseLayer->getReference().toString();
        auto &baseNode = appendDependsNode(trees, baseRef, baseLayer->getCachedItem().info.kind);
        addExtensions(baseNode, baseRef);

        DependsNode *appParent = &baseNode;
        const auto &runtimeLayer = runContext.getRuntimeLayer();
        if (runtimeLayer) {
            const auto runtimeRef = runtimeLayer->getReference().toString();
            auto &runtimeNode = appendDependsNode(baseNode.children,
                                                  runtimeRef,
                                                  runtimeLayer->getCachedItem().info.kind);
            addExtensions(runtimeNode, runtimeRef);
            appParent = &runtimeNode;
        }

        const auto &appLayer = runContext.getAppLayer();
        if (!appLayer) {
            this->printer.printErr(
              LINGLONG_ERRV(fmt::format("failed to resolve app {}", appRef.toString())));
            return -1;
        }

        const auto appRefStr = appLayer->getReference().toString();
        auto &appNode =
          appendDependsNode(appParent->children, appRefStr, appLayer->getCachedItem().info.kind);
        addExtensions(appNode, appRefStr);
    }

    sortDependsTree(trees);
    this->printer.printDepends(trees);
    return 0;
}

utils::error::Result<std::vector<api::types::v1::UpgradeListResult>> Cli::listUpgradable()
{
    LINGLONG_TRACE("list upgradable");

    // only applications can be upgraded
    auto repo = this->getRepo();
    if (!repo) {
        return LINGLONG_ERR(repo);
    }

    auto upgradablePkgs = (*repo)->upgradableApps();
    if (!upgradablePkgs) {
        return LINGLONG_ERR(upgradablePkgs);
    }

    std::vector<api::types::v1::UpgradeListResult> upgradeList;
    for (const auto &pkg : *upgradablePkgs) {
        upgradeList.emplace_back(
          api::types::v1::UpgradeListResult{ .id = pkg.first.id,
                                             .newVersion = pkg.second.reference.version.toString(),
                                             .oldVersion = pkg.first.version.toString() });
    }
    return upgradeList;
}

int Cli::repo(CLI::App *app, const common::cli::RepoOptions &options)
{
    common::cli::RepoConfigBackend backend{
        .getConfig = [this]() -> utils::error::Result<api::types::v1::RepoConfigV2> {
            LINGLONG_TRACE("get repo config from package manager");

            auto pkgMan = this->getPkgMan();
            if (!pkgMan) {
                return LINGLONG_ERR(pkgMan);
            }

            auto propCfg = (*pkgMan)->configuration();
            if ((*pkgMan)->lastError().isValid()) {
                return LINGLONG_ERR((*pkgMan)->lastError().message().toStdString());
            }

            auto cfg = common::serialize::fromQVariantMap<api::types::v1::RepoConfigV2>(propCfg);
            if (!cfg) {
                return LINGLONG_ERR("failed to parse repo config", cfg.error());
            }

            return *cfg;
        },
        .setConfig = [this](const api::types::v1::RepoConfigV2 &cfg) -> utils::error::Result<void> {
            LINGLONG_TRACE("set repo config to package manager");

            return this->setRepoConfig(common::serialize::toQVariantMap(cfg));
        },
    };

    auto ret = common::cli::handleRepoCommand(app,
                                              options,
                                              backend,
                                              { .showConfig = [this](const auto &cfg) {
                                                  this->printer.printRepoConfig(cfg);
                                              } });
    if (!ret) {
        handleCommonError(ret.error());
        return -1;
    }

    return 0;
}

utils::error::Result<void> Cli::setRepoConfig(const QVariantMap &config)
{
    LINGLONG_TRACE("set repo config");

    auto pkgMan = this->getPkgMan();
    if (!pkgMan) {
        return LINGLONG_ERR(pkgMan);
    }

    auto reply = (*pkgMan)->SetConfiguration(config);
    reply.waitForFinished();
    if (reply.isError()) {
        auto code = errorCodeFromDBus(reply.error().type());
        return LINGLONG_ERR(reply.error().message().toStdString(), code);
    }
    return LINGLONG_OK;
}

int Cli::info(const InfoOptions &options)
{
    LINGLONG_TRACE("command info");

    QString app = QString::fromStdString(options.appid);

    if (app.isEmpty()) {
        auto err = LINGLONG_ERR("failed to get layer path").value();
        this->printer.printErr(err);
        return err.code();
    }

    QFileInfo file(app);
    auto isLayerFile = file.isFile() && file.suffix() == "layer";

    // 如果是app，显示app 包信息
    if (!isLayerFile) {
        auto fuzzyRef = package::FuzzyReference::parse(app.toStdString());
        if (!fuzzyRef) {
            this->printer.printErr(fuzzyRef.error());
            return -1;
        }

        auto repo = this->getRepo();
        if (!repo) {
            this->printer.printErr(repo.error());
            return -1;
        }

        auto ref = (*repo)->clearReferenceLocal(*fuzzyRef);
        if (!ref) {
            LogD("{}", ref.error());
            this->printer.printErr(LINGLONG_ERRV("Cannot find such application.",
                                                 utils::error::ErrorCode::AppNotFoundFromLocal));
            return -1;
        }

        auto layer = (*repo)->getLayerDir(*ref, "binary");
        if (!layer) {
            this->printer.printErr(layer.error());
            return -1;
        }

        auto info = layer->info();
        if (!info) {
            this->printer.printErr(info.error());
            return -1;
        }
        this->printer.printPackage(*info);

        return 0;
    }

    // 如果是layer文件，显示layer文件 包信息
    const auto layerFile = package::LayerFile::New(app);

    if (!layerFile) {
        this->printer.printErr(layerFile.error());
        return -1;
    }

    const auto layerInfo = (*layerFile)->metaInfo();
    if (!layerInfo) {
        this->printer.printErr(layerInfo.error());
        return -1;
    }

    this->printer.printLayerInfo(*layerInfo);
    return 0;
}

int Cli::content(const ContentOptions &options)
{
    LINGLONG_TRACE("command content");

    QStringList contents{};

    auto fuzzyRef = package::FuzzyReference::parse(options.appid);
    if (!fuzzyRef) {
        this->printer.printErr(fuzzyRef.error());
        return -1;
    }

    auto repo = this->getRepo();
    if (!repo) {
        this->printer.printErr(repo.error());
        return -1;
    }

    auto ref = (*repo)->clearReferenceLocal(*fuzzyRef);
    if (!ref) {
        LogD("{}", ref.error());
        this->printer.printErr(LINGLONG_ERRV("Can not find such application."));
        return -1;
    }

    auto layerItem = (*repo)->getLayerItem(*ref);
    if (!layerItem) {
        this->printer.printErr(layerItem.error());
        return -1;
    }

    if (layerItem->info.kind != "app") {
        this->printer.printErr(LINGLONG_ERRV("Only supports viewing app content"));
        return -1;
    }

    auto layer = (*repo)->getLayerDir(*ref, "binary");
    if (!layer) {
        this->printer.printErr(layer.error());
        return -1;
    }

    QDir entriesDir((layer->path() / "entries").c_str());
    if (!entriesDir.exists()) {
        this->printer.printErr(LINGLONG_ERR("no entries found").value());
        return -1;
    }

    const auto preferLibSystemdUser = QFileInfo(entriesDir.filePath("lib/systemd/user")).exists();

    QDirIterator it(entriesDir.absolutePath(),
                    QDir::AllEntries | QDir::NoDot | QDir::NoDotDot | QDir::System,
                    QDirIterator::Subdirectories | QDirIterator::FollowSymlinks);
    while (it.hasNext()) {
        it.next();
        const auto entryPath = it.fileInfo().absoluteFilePath();
        const auto relativePath =
          std::filesystem::path(entriesDir.relativeFilePath(entryPath).toStdString());
        const auto exportPath = (*repo)->resolveEntryExportPath(relativePath, preferLibSystemdUser);
        if (!exportPath.empty()) {
            contents.append(QString::fromStdString(exportPath.string()));
        }
    }

    // only show the contents which are exported
    QStringList exportedContents{};
    for (const auto &content : std::as_const(contents)) {
        QFileInfo info(content);
        if (!info.exists() || info.isDir()) {
            continue;
        }
        exportedContents.append(content);
    }

    this->printer.printContent(exportedContents);
    return 0;
}

[[nodiscard]] std::string Cli::mappingFile(const std::filesystem::path &file) noexcept
{
    std::error_code ec;
    auto target = file;

    if (!target.is_absolute()) {
        return target;
    }

    if (std::filesystem::is_symlink(file, ec)) {
        std::array<char, PATH_MAX + 1> buf{};
        auto *real = ::realpath(file.c_str(), buf.data());

        if (real != nullptr) {
            target = real;
        } else {
            LogE("resolve symlink {} error: {}", file, common::error::errorString(errno));
        }
    }

    if (ec) {
        LogE("failed to check symlink {}: {}", file.c_str(), ec.message());
    }

    auto *homePath = ::getenv("HOME");
    if (homePath == nullptr || homePath[0] == '\0') {
        LogE("failed to get HOME env");
        return target;
    }

    // Don't map files under the user's home directory
    auto homeStr = std::string(homePath);
    if (homeStr.back() != '/') {
        homeStr.push_back('/');
    }
    if (auto tmp = target.string(); tmp.rfind(homeStr, 0) == 0) {
        return target;
    }

    return std::filesystem::path{ "/run/host/rootfs" }
    / std::filesystem::path{ target }.lexically_relative("/");
}

[[nodiscard]] std::string Cli::mappingUrl(std::string_view url) noexcept
{
    if (url.rfind('/', 0) == 0) {
        return mappingFile(url);
    }

    // if the scheme of url is "file", we need to map the native file path to the corresponding
    // container path, others will deliver to app directly.
    constexpr std::string_view filePrefix = "file://";
    if (url.rfind(filePrefix, 0) == 0) {
        std::filesystem::path nativePath = url.substr(filePrefix.size());
        std::filesystem::path target = mappingFile(nativePath);
        return std::string{ filePrefix } + target.string();
    }

    return std::string{ url };
}

std::vector<std::string> Cli::filePathMapping(const std::vector<std::string> &command,
                                              const RunOptions &options) const noexcept
{
    // FIXME: couldn't handle command like 'll-cli run org.xxx.yyy --file f1 f2 f3 org.xxx.yyy %%F'
    // can't distinguish the boundary of command , need validate the command arguments in the future

    std::vector<std::string> execArgs;
    // if the --file or --url option is specified, need to map the file path to the linglong
    // path(/run/host).
    for (const auto &arg : command) {
        if (arg.rfind('%', 0) != 0) {
            execArgs.emplace_back(arg);
            continue;
        }

        if (arg == "%f" || arg == "%F") {
            if (arg == "%f" && options.filePaths.size() > 1) {
                // refer:
                // https://specifications.freedesktop.org/desktop-entry-spec/latest/exec-variables.html
                LogW("more than one file path specified, all file paths will be passed.");
            }

            for (const auto &file : options.filePaths) {
                if (file.empty()) {
                    continue;
                }

                execArgs.emplace_back(mappingFile(file));
            }

            continue;
        }

        if (arg == "%u" || arg == "%U") {
            if (arg == "%u" && options.fileUrls.size() > 1) {
                LogW("more than one url specified, all file paths will be passed.");
            }

            for (const auto &url : options.fileUrls) {
                if (url.empty()) {
                    continue;
                }

                execArgs.emplace_back(mappingUrl(url));
            }

            continue;
        }

        LogW("unknown command argument {}", arg);
    }

    return execArgs;
}

void Cli::filterPackageInfosByType(
  std::map<std::string, std::vector<api::types::v1::PackageInfoV2>> &list,
  const std::string &type) noexcept
{
    // if type is all, do nothing, return app of all packages.
    if (type == "all") {
        return;
    }

    std::map<std::string, std::vector<api::types::v1::PackageInfoV2>> filtered;

    for (const auto &[key, packages] : list) {
        std::vector<api::types::v1::PackageInfoV2> filteredPackages;

        std::copy_if(packages.begin(),
                     packages.end(),
                     std::back_inserter(filteredPackages),
                     [&type](const api::types::v1::PackageInfoV2 &pkg) {
                         return pkg.kind == type;
                     });

        if (!filteredPackages.empty()) {
            filtered.emplace(key, std::move(filteredPackages));
        }
    }

    list = std::move(filtered);
}

void Cli::filterPackageInfosByType(std::vector<api::types::v1::PackageInfoDisplay> &list,
                                   const std::string &type)
{
    if (type == "all") {
        return;
    }
    list.erase(std::remove_if(list.begin(),
                              list.end(),
                              [&type](const api::types::v1::PackageInfoDisplay &pkg) {
                                  return pkg.kind != type;
                              }),
               list.end());
}

void Cli::filterPackageInfosByVersion(
  std::map<std::string, std::vector<api::types::v1::PackageInfoV2>> &list) noexcept
{
    for (const auto &[pkgRepo, packages] : list) {
        std::map<std::string, api::types::v1::PackageInfoV2> temp;
        for (const auto &pkgInfo : packages) {
            auto key =
              QString("%1-%2-%3")
                .arg(pkgRepo.c_str(), pkgInfo.id.c_str(), pkgInfo.packageInfoV2Module.c_str())
                .toStdString();

            auto it = temp.find(key);
            if (it == temp.end()) {
                temp.emplace(key, pkgInfo);
                continue;
            }

            auto oldVersion = package::Version::parse(it->second.version);
            if (!oldVersion) {
                LogW("failed to parse old version: {}", oldVersion.error());
                continue;
            }

            auto newVersion = package::Version::parse(pkgInfo.version);
            if (!newVersion) {
                LogW("failed to parse new version: {}", newVersion.error());
                continue;
            }

            if (*oldVersion < *newVersion) {
                it->second = pkgInfo;
            }
        }

        if (temp.empty()) {
            continue;
        }

        std::vector<api::types::v1::PackageInfoV2> filteredPackages;
        filteredPackages.reserve(temp.size());

        for (auto &[_, pkgInfo] : temp) {
            filteredPackages.emplace_back(std::move(pkgInfo));
        }

        auto it = list.find(pkgRepo);
        if (it != list.end()) {
            it->second = std::move(filteredPackages);
        } else {
            list.emplace(pkgRepo, std::move(filteredPackages));
        }
    }
}

utils::error::Result<std::filesystem::path> Cli::ensureCache(runtime::RunContext &context) noexcept
{
    LINGLONG_TRACE("ensure cache via PM");

    const auto &containerID = context.getContainerId();
    auto targetItem = context.getCachedTargetItem();
    if (!targetItem) {
        return LINGLONG_ERR("failed to get cached target item", targetItem);
    }

    auto appCache = common::dir::getContainerCacheDir(targetItem->commit, containerID);
    auto runContextConfigFile = appCache / ".config";
    std::error_code ec;
    if (std::filesystem::exists(runContextConfigFile, ec)) {
        return appCache;
    }
    if (ec) {
        return LINGLONG_ERR(fmt::format("failed to check {}", runContextConfigFile), ec);
    }

    auto pkgMan = this->getPkgMan();
    if (!pkgMan) {
        return LINGLONG_ERR(pkgMan);
    }

    auto cfgJson = nlohmann::json(context.getConfig()).dump();
    QDBusPendingReply<QVariantMap> pendingReply =
      (*pkgMan)->InitRunContext(QString::fromStdString(cfgJson),
                                QString::fromStdString(containerID));
    auto result = runTaskSync(pendingReply, TaskType::InitRunContext);
    if (!result) {
        return LINGLONG_ERR(result);
    }

    return appCache;
}

void Cli::updateAM() noexcept
{
    // NOTE: make sure AM refresh the cache of desktop
    if ((QSysInfo::productType() == "Deepin" || QSysInfo::productType() == "deepin")
        && this->taskState.state == linglong::api::types::v1::State::Succeed) {
        QDBusConnection conn = QDBusConnection::systemBus();
        if (!conn.isConnected()) {
            LogW("Failed to connect to the system bus");
        }

        auto peer = linglong::api::dbus::v1::DBusPeer("org.desktopspec.ApplicationUpdateNotifier1",
                                                      "/org/desktopspec/ApplicationUpdateNotifier1",
                                                      conn);
        auto reply = peer.Ping();
        reply.waitForFinished();
        if (!reply.isValid()) {
            LogW("Failed to ping org.desktopspec.ApplicationUpdateNotifier1: {}",
                 reply.error().message().toStdString());
        }
    }
}

int Cli::inspect(CLI::App *app, const InspectOptions &options)
{
    LINGLONG_TRACE("command inspect");

    auto argsParseFunc = [&app](const std::string &name) -> bool {
        return app->get_subcommand(name)->parsed();
    };

    if (argsParseFunc("dir")) {
        if (options.dirType == "layer") {
            return this->getLayerDir(options);
        } else if (options.dirType == "bundle") {
            return this->getBundleDir(options);
        } else {
            this->printer.printErr(LINGLONG_ERRV(
              fmt::format("Invalid type: {}, type must be layer or bundle", options.dirType)));
            return -1;
        }
    }

    if (argsParseFunc("remote-info")) {
        return this->remoteInfo(options);
    }

    return 0;
}

int Cli::remoteInfo(const InspectOptions &options)
{
    LINGLONG_TRACE("command inspect remote-info");

    auto fuzzyRef = package::FuzzyReference::parse(options.appid);
    if (!fuzzyRef) {
        this->printer.printErr(fuzzyRef.error());
        return -1;
    }

    auto repo = this->getRepo();
    if (!repo) {
        this->printer.printErr(repo.error());
        return -1;
    }

    std::optional<api::types::v1::Repo> specifiedRepo;
    if (options.repo) {
        auto result = (*repo)->getRepoByAlias(*options.repo);
        if (!result) {
            this->printer.printErr(LINGLONG_ERRV(fmt::format("repo {} not found", *options.repo)));
            return -1;
        }
        specifiedRepo = std::move(result).value();
    }

    auto candidates = (*repo)->matchRemoteByPriority(*fuzzyRef, specifiedRepo);
    if (!candidates) {
        this->printer.printErr(candidates.error());
        return -1;
    }

    auto target = candidates->getLatestPackage();
    if (!target) {
        this->printer.printErr(LINGLONG_ERRV("Cannot find such application from remote."));
        return -1;
    }

    auto reference = package::Reference::fromPackageInfo(target->second.get());
    if (!reference) {
        this->printer.printErr(reference.error());
        return -1;
    }

    auto info = (*repo)->fetchRemotePackageInfo(package::ReferenceWithRepo{
      .repo = target->first.get(),
      .reference = std::move(reference).value(),
    });
    if (!info) {
        this->printer.printErr(info.error());
        return -1;
    }

    this->printer.printPackage(*info);
    return 0;
}

int Cli::getLayerDir(const InspectOptions &options)
{
    LINGLONG_TRACE("Get Layer dir");

    auto fuzzyString = options.appid;

    auto fuzzyRef = package::FuzzyReference::parse(fuzzyString);
    if (!fuzzyRef) {
        this->printer.printErr(fuzzyRef.error());
        return -1;
    }

    auto repo = this->getRepo();
    if (!repo) {
        this->printer.printErr(repo.error());
        return -1;
    }

    auto ref = (*repo)->clearReferenceLocal(*fuzzyRef);
    if (!ref) {
        LogD("{}", ref.error());
        this->printer.printErr(LINGLONG_ERRV("Can not find such application."));
        return -1;
    }

    std::string module = "binary";
    if (!options.module.empty()) {
        module = options.module;
    }

    auto layerDir = (*repo)->getLayerDir(*ref, module);
    if (!layerDir) {
        this->printer.printErr(layerDir.error());
        return -1;
    }

    std::cout << layerDir->path().string() << std::endl;

    return 0;
}

int Cli::getBundleDir(const InspectOptions &options)
{
    LINGLONG_TRACE("Get Bundle dir");

    auto containerIDList = getRunningAppContainers(options.appid);
    if (!containerIDList) {
        this->printer.printErr(containerIDList.error());
        return -1;
    }

    if (containerIDList->empty()) {
        this->printer.printErr(LINGLONG_ERRV("Can not find the running application."));
        return -1;
    }

    auto bundleDir = linglong::common::dir::getBundleDir(containerIDList->front());

    std::cout << bundleDir.string() << std::endl;

    return 0;
}

utils::error::Result<void> Cli::waitTaskCreated(QDBusPendingReply<QVariantMap> &reply,
                                                TaskType taskType)
{
    LINGLONG_TRACE("waitTaskCreated");

    auto result = waitDBusReply<api::types::v1::PackageManager1PackageTaskResult>(reply);
    if (!result) {
        return LINGLONG_ERR(result);
    }

    auto resultCode = static_cast<utils::error::ErrorCode>(result->code);
    if (resultCode != utils::error::ErrorCode::Success) {
        return LINGLONG_ERR(result->message, result->code);
    }

    auto pkgMan = this->getPkgMan();
    if (!pkgMan) {
        return LINGLONG_ERR(pkgMan);
    }

    auto conn = (*pkgMan)->connection();
    this->taskObjectPath = QString::fromStdString(result->taskObjectPath.value());
    auto newTask =
      std::make_unique<api::dbus::v1::Task1>((*pkgMan)->service(), taskObjectPath, conn);
    this->taskState.state = linglong::api::types::v1::State::Pending;
    this->taskState.taskType = taskType;
    this->taskFinished = false;
    this->taskResult.clear();

    LogD("task object path: {}", this->taskObjectPath.toStdString());

    if (!QObject::connect(newTask.get(),
                          &api::dbus::v1::Task1::TaskEvent,
                          this,
                          &Cli::onTaskEvent)) {
        newTask->Cancel().waitForFinished();
        return LINGLONG_ERR("failed to connect task event signal");
    }

    if (!QObject::connect(newTask.get(),
                          &api::dbus::v1::Task1::TaskFinished,
                          this,
                          &Cli::onTaskFinished)) {
        newTask->Cancel().waitForFinished();
        return LINGLONG_ERR("failed to connect task finished signal");
    }

    if (!QObject::connect(newTask.get(),
                          &api::dbus::v1::Task1::RequestInteraction,
                          this,
                          &Cli::interaction)) {
        newTask->Cancel().waitForFinished();
        return LINGLONG_ERR("failed to connect task interaction signal");
    }

    auto startReply = newTask->Start();
    startReply.waitForFinished();
    if (startReply.isError()) {
        const auto error = startReply.error().message().toStdString();
        newTask->Cancel().waitForFinished();
        return LINGLONG_ERR(error);
    }

    this->task = std::move(newTask);
    return LINGLONG_OK;
}

utils::error::Result<QVariantMap> Cli::waitTaskDone()
{
    LINGLONG_TRACE("waitTaskDone");

    if (!this->taskFinished) {
        QEventLoop loop;
        if (QObject::connect(this, &Cli::taskDone, &loop, &QEventLoop::quit) == nullptr) {
            task.reset();
            return LINGLONG_ERR("failed to connect taskDone signal");
        }
        loop.exec();
    }

    task.reset();

    if (taskState.state == api::types::v1::State::Succeed) {
        return taskResult;
    }

    auto result = common::serialize::fromQVariantMap<api::types::v1::CommonResult>(taskResult);
    if (!result) {
        return LINGLONG_ERR("failed to parse task result", result);
    }

    return LINGLONG_ERR(result->message, result->code);
}

utils::error::Result<QVariantMap> Cli::runTaskSync(QDBusPendingReply<QVariantMap> &reply,
                                                   TaskType taskType)
{
    LINGLONG_TRACE("runTaskSync");

    auto finishProgress = utils::finally::finally([this]() {
        printer.finishProgress();
    });

    auto taskCreated = waitTaskCreated(reply, taskType);
    if (!taskCreated) {
        return LINGLONG_ERR(taskCreated);
    }

    return waitTaskDone();
}

void Cli::handleInstallError(const utils::error::Error &error,
                             const api::types::v1::PackageManager1InstallParameters &params)
{
    auto errorCode = static_cast<utils::error::ErrorCode>(error.code());
    switch (errorCode) {
    case utils::error::ErrorCode::AppInstallModuleRequireAppFirst:
        this->printer.printMessage(_("To install the module, one must first install the app."));
        break;
    case utils::error::ErrorCode::AppInstallModuleAlreadyExists:
        this->printer.printMessage(_("Module is already installed."));
        break;
    case utils::error::ErrorCode::AppInstallModuleNotFound:
        this->printer.printMessage(_("The module could not be found remotely."));
        break;
    case utils::error::ErrorCode::AppInstallAlreadyInstalled:
        this->printer.printMessage(_("Application already installed"));
        break;
    case utils::error::ErrorCode::AppInstallNotFoundFromRemote:
        this->printer.printMessage(
          fmt::format(_("Application {} is not found in remote repo."), params.package.id));
        break;
    case utils::error::ErrorCode::AppInstallModuleNoVersion:
        this->printer.printMessage(_("Cannot specify a version when installing a module."));
        break;
    case utils::error::ErrorCode::AppInstallNeedDowngrade:
        this->printer.printMessage(
          fmt::format(_("The latest version has been installed. If you want to "
                        "replace it, try using 'll-cli install {} --force'"),
                      params.package.id));
        break;
    case utils::error::ErrorCode::Unknown:
    case utils::error::ErrorCode::AppInstallFailed:
        this->printer.printMessage(_("Install failed"));
        break;
    default:
        if (!handleCommonError(error)) {
            return;
        }
        break;
    }

    if (this->globalOptions.verbose) {
        this->printer.printErr(error);
    }
}

void Cli::handleInstallFromFileError(const utils::error::Error &error)
{
    auto errorCode = static_cast<utils::error::ErrorCode>(error.code());
    switch (errorCode) {
    case utils::error::ErrorCode::AppInstallAlreadyInstalled:
        this->printer.printMessage(_("Application already installed"));
        break;
    default:
        if (!handleCommonError(error)) {
            return;
        }
        break;
    }

    if (this->globalOptions.verbose) {
        this->printer.printErr(error);
    }
}

void Cli::handleUninstallError(const utils::error::Error &error)
{
    auto errorCode = static_cast<utils::error::ErrorCode>(error.code());
    switch (errorCode) {
    case utils::error::ErrorCode::AppUninstallAppIsRunning: {

        auto ret = this->notifier->notify(api::types::v1::InteractionRequest{
          .appName = "ll-cli",
          .summary = _("The application is currently running and cannot be "
                       "uninstalled. Please turn off the application and try again.") });
        if (!ret) {
            this->printer.printErr(ret.error());
        }
        break;
    }
    case utils::error::ErrorCode::AppUninstallNotFoundFromLocal:
        this->printer.printMessage(_("Application is not installed."));
        break;
    case utils::error::ErrorCode::AppUninstallMultipleVersions:
        this->printer.printMessage(
          fmt::format(_("Multiple versions of the package are installed. Please specify a single "
                        "version to uninstall:\n{}"),
                      error.message()));
        break;
    case utils::error::ErrorCode::AppUninstallBaseOrRuntime:
        this->printer.printMessage(
          _("Base or runtime cannot be uninstalled, please use 'll-cli prune'."));
        break;
    case utils::error::ErrorCode::AppUninstallFailed:
    case utils::error::ErrorCode::Unknown:
        this->printer.printMessage(_("Uninstall failed"));
        break;
    default:
        if (!handleCommonError(error)) {
            return;
        }
        break;
    }

    if (this->globalOptions.verbose) {
        this->printer.printErr(error);
    }
}

void Cli::handleUpgradeError(const utils::error::Error &error)
{
    auto errorCode = static_cast<utils::error::ErrorCode>(error.code());
    switch (errorCode) {
    case utils::error::ErrorCode::AppUpgradeLocalNotFound:
        this->printer.printMessage(_("Application is not installed."));
        break;
    case utils::error::ErrorCode::AppUpgradeFailed:
    case utils::error::ErrorCode::Unknown:
        this->printer.printMessage(_("Upgrade failed"));
        break;
    default:
        if (!handleCommonError(error)) {
            return;
        }
        break;
    }

    if (this->globalOptions.verbose) {
        this->printer.printErr(error);
    }
}

bool Cli::handleCommonError(const utils::error::Error &error)
{
    auto errorCode = static_cast<utils::error::ErrorCode>(error.code());
    switch (errorCode) {
    case utils::error::ErrorCode::NetworkError:
        this->printer.printMessage(_("Network connection failed. Please:"
                                     "\n1. Check your internet connection"
                                     "\n2. Verify network proxy settings if used"));
        break;
    case utils::error::ErrorCode::LayerCompatibilityError:
        this->printer.printMessage(_("Package not found"));
        break;
    case utils::error::ErrorCode::Canceled:
        this->printer.printMessage(_("Operation canceled"));
        break;
    case utils::error::ErrorCode::PermissionDenied:
        this->printer.printMessage(_("Permission denied, authentication is required"));
        break;
    default:
        this->printer.printErr(error);
        return false;
    }

    return true;
}

bool Cli::handleSearchResult(const QVariantMap &result, const SearchOptions &options)
{
    auto searchResult =
      common::serialize::fromQVariantMap<api::types::v1::PackageManager1SearchResult>(result);
    if (!searchResult) {
        this->printer.printErr(searchResult.error());
        return false;
    }

    auto allPackages =
      std::move(searchResult->packages)
        .value_or(std::map<std::string, std::vector<api::types::v1::PackageInfoV2>>{});
    if (!options.showDevel) {
        for (auto &entry : allPackages) {
            auto &packages = entry.second;
            packages.erase(std::remove_if(packages.begin(),
                                          packages.end(),
                                          [](const api::types::v1::PackageInfoV2 &package) {
                                              return package.packageInfoV2Module == "develop";
                                          }),
                           packages.end());
        }
    }

    if (!options.type.empty()) {
        filterPackageInfosByType(allPackages, options.type);
    }
    if (!options.showAllVersion) {
        filterPackageInfosByVersion(allPackages);
    }

    // 搜索结果排序, 优先级为 repo > id > channel > module > version, 高版本在前
    for (auto &[repo, packages] : allPackages) {
        std::stable_sort(packages.begin(), packages.end(), [](const auto &lhs, const auto &rhs) {
            if (lhs.id != rhs.id) {
                return lhs.id < rhs.id;
            }
            if (lhs.channel != rhs.channel) {
                return lhs.channel < rhs.channel;
            }
            if (lhs.packageInfoV2Module != rhs.packageInfoV2Module) {
                return lhs.packageInfoV2Module < rhs.packageInfoV2Module;
            }

            return package::versionLess(rhs.version, lhs.version);
        });
    }

    this->printer.printSearchResult(std::move(allPackages));
    return true;
}

bool Cli::printCommonResult(const QVariantMap &result)
{
    auto commonResult = common::serialize::fromQVariantMap<api::types::v1::CommonResult>(result);
    if (!commonResult) {
        this->printer.printErr(commonResult.error());
        return false;
    }

    this->printer.printMessage(commonResult->message);
    return true;
}

void Cli::detectDrivers()
{
    QProcess process;
    process.setProgram(QString(LINGLONG_LIBEXEC_DIR "/ll-driver-detect"));
    // 禁用标准输入 (stdin)
    process.setStandardInputFile("/dev/null");
    // 禁用标准输出 (stdout)
    process.setStandardOutputFile("/dev/null");
    // 禁用标准错误输出 (stderr)
    process.setStandardErrorFile("/dev/null");
    process.startDetached();
}

} // namespace linglong::cli
