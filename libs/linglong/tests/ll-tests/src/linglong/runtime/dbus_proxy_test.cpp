// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "../../common/tempdir.h"
#include "linglong/runtime/dbus_proxy.h"
#include "linglong/utils/env.h"

#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusContext>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QProcess>
#include <QStringList>
#include <QThread>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace linglong::runtime;

namespace {

constexpr auto kContainerID = "0123456789abcdef0123456789abcdef";

std::string originalPath()
{
    const auto *value = std::getenv("PATH");
    return value != nullptr ? std::string{ value } : std::string{ "/usr/bin:/bin" };
}

void writeExecutable(const std::filesystem::path &path, const std::string &content)
{
    std::ofstream out(path);
    out << content;
    out.close();
    ASSERT_TRUE(out) << "failed to write " << path;
    ASSERT_EQ(::chmod(path.c_str(), 0755), 0) << std::strerror(errno);
}

std::filesystem::path makeFakeProxyDir(const TempDir &tempDir, const std::string &behavior)
{
    auto dir = tempDir.path() / ("fake-proxy-" + behavior);
    std::filesystem::create_directories(dir);
    auto script = dir / "xdg-dbus-proxy";

    const std::string ready = R"(
fd=""
for arg in "$@"; do
  case "$arg" in
    --fd=*) fd="${arg#--fd=}" ;;
  esac
done
if [ -n "$2" ]; then
  : > "$2"
fi
printf 'fake-proxy-log\n' >&2
if [ "$fd" = "3" ]; then
  printf x >&3
elif [ "$fd" = "4" ]; then
  printf x >&4
fi
exec sleep 30
)";

    if (behavior == "success") {
        writeExecutable(script, "#!/bin/sh\n" + ready);
    } else if (behavior == "early-exit") {
        writeExecutable(script, "#!/bin/sh\nexit 1\n");
    } else if (behavior == "timeout") {
        writeExecutable(script, "#!/bin/sh\nexec sleep 10\n");
    } else {
        ADD_FAILURE() << "unknown fake proxy behavior: " << behavior;
    }
    return dir;
}

bool waitForFileContent(const std::filesystem::path &path, std::size_t minSize)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (std::chrono::steady_clock::now() < deadline) {
        std::error_code ec;
        if (std::filesystem::file_size(path, ec) >= minSize && !ec) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

class PrivateBus
{
public:
    bool start()
    {
        auto *pipe = ::popen("dbus-daemon --session --fork --print-address=1 --print-pid=1", "r");
        if (pipe == nullptr) {
            return false;
        }

        char addressBuf[1024] = {};
        char pidText[64] = {};
        const bool readAddress = std::fgets(addressBuf, sizeof(addressBuf), pipe) != nullptr;
        const bool readPid = std::fgets(pidText, sizeof(pidText), pipe) != nullptr;
        ::pclose(pipe);

        if (!readAddress || !readPid) {
            return false;
        }

        std::string addr{ addressBuf };
        while (!addr.empty() && (addr.back() == '\n' || addr.back() == '\r')) {
            addr.pop_back();
        }
        if (addr.empty()) {
            return false;
        }

        pid = static_cast<pid_t>(std::strtol(pidText, nullptr, 10));
        if (pid <= 0) {
            return false;
        }

        address = std::move(addr);
        return true;
    }

    void stop()
    {
        if (pid > 0) {
            ::kill(pid, SIGTERM);
            int status = 0;
            ::waitpid(pid, &status, 0);
            pid = -1;
        }
    }

    ~PrivateBus() { stop(); }

    const std::string &busAddress() const { return address; }

private:
    pid_t pid{ -1 };
    std::string address;
};

class ProxyTestService : public QObject, protected QDBusContext
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.example.ProxyTest")

public Q_SLOTS:

    QString Ping() { return QStringLiteral("pong"); }

    QString Other() { return QStringLiteral("other"); }
};

struct ProcessResult
{
    int exitCode{ -1 };
    std::string output;
};

ProcessResult runGdbusCall(const std::filesystem::path &proxySocket,
                           const std::string &destination,
                           const std::string &method)
{
    QProcess process;
    process.start(QStringLiteral("gdbus"),
                  QStringList{ QStringLiteral("call"),
                               QStringLiteral("--address"),
                               QString::fromStdString("unix:path=" + proxySocket.string()),
                               QStringLiteral("--dest"),
                               QString::fromStdString(destination),
                               QStringLiteral("--object-path"),
                               QStringLiteral("/org/example/ProxyTest"),
                               QStringLiteral("--method"),
                               QString::fromStdString(method) });

    QElapsedTimer timer;
    timer.start();
    while (process.state() != QProcess::NotRunning && timer.elapsed() < 5000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        QThread::msleep(5);
    }

    if (process.state() != QProcess::NotRunning) {
        process.kill();
        process.waitForFinished(1000);
        return ProcessResult{ .exitCode = -1, .output = "gdbus call timed out" };
    }

    const auto output = process.readAllStandardOutput() + process.readAllStandardError();
    return ProcessResult{ .exitCode = process.exitCode(), .output = output.toStdString() };
}

void ensureCoreApplication()
{
    if (QCoreApplication::instance() != nullptr) {
        return;
    }

    static int argc = 1;
    static char arg0[] = "dbus-proxy-test";
    static char *argv[] = { arg0, nullptr };
    static auto *application = new QCoreApplication(argc, argv);
    (void)application;
}

} // namespace

TEST(DBusProxyTest, SocketPathTruncatesContainerID)
{
    const auto runtimeDir = std::filesystem::path{ "/run/user/1000" };

    EXPECT_EQ(dbusProxySocketPath(runtimeDir, kContainerID, DBusBus::Session),
              runtimeDir / "linglong" / "dbus" / "0123456789abcdef" / "session");
    EXPECT_EQ(dbusProxySocketPath(runtimeDir, kContainerID, DBusBus::System),
              runtimeDir / "linglong" / "dbus" / "0123456789abcdef" / "system");
    EXPECT_EQ(dbusProxySocketPath(runtimeDir, "abc", DBusBus::Session),
              runtimeDir / "linglong" / "dbus" / "abc" / "session");
}

TEST(DBusProxyTest, BuildArgsOrdersOptionsAndKeepsReadyFdLast)
{
    ResolvedDBusBusPolicy policy;
    policy.filter = true;
    policy.verbose = true;
    policy.see = { "org.example.Seen" };
    policy.talk = { "org.example.Talk" };
    policy.own = { "org.example.Own" };
    policy.call = { "org.example.Call=*" };
    policy.broadcast = { "org.example.Broadcast=org.example.Signal@/org/example" };
    policy.extraArgs = { "--sloppy-names", "--log" };

    const auto args = DBusProxy::buildArgs(policy,
                                           "unix:path=/run/bus",
                                           "/run/user/1000/linglong/dbus/abc/session",
                                           7);

    const std::vector<std::string> expected{
        "unix:path=/run/bus",
        "/run/user/1000/linglong/dbus/abc/session",
        "--filter",
        "--see=org.example.Seen",
        "--talk=org.example.Talk",
        "--own=org.example.Own",
        "--call=org.example.Call=*",
        "--broadcast=org.example.Broadcast=org.example.Signal@/org/example",
        "--sloppy-names",
        "--log",
        "--fd=7",
    };
    EXPECT_EQ(args, expected);
}

TEST(DBusProxyTest, BuildArgsOmitsFilterAndAppendsVerboseLog)
{
    ResolvedDBusBusPolicy policy;
    policy.filter = false;
    policy.verbose = true;

    auto args = DBusProxy::buildArgs(policy, "unix:path=/run/bus", "/tmp/session", 3);
    EXPECT_EQ(
      args,
      (std::vector<std::string>{ "unix:path=/run/bus", "/tmp/session", "--log", "--fd=3" }));

    policy.verbose = false;
    args = DBusProxy::buildArgs(policy, "unix:path=/run/bus", "/tmp/session", 3);
    EXPECT_EQ(args, (std::vector<std::string>{ "unix:path=/run/bus", "/tmp/session", "--fd=3" }));
}

TEST(DBusProxyTest, StartRejectsInvalidInputsAndLongPaths)
{
    TempDir tempDir;
    ResolvedDBusBusPolicy policy;

    DBusProxyStartOptions options{
        .bus = DBusBus::Session,
        .policy = policy,
        .containerID = kContainerID,
        .runtimeDir = tempDir.path(),
        .busAddress = "unix:path=/run/bus",
    };

    auto missingRuntime = options;
    missingRuntime.runtimeDir.clear();
    EXPECT_FALSE(DBusProxy::start(missingRuntime));

    auto missingAddress = options;
    missingAddress.busAddress.clear();
    EXPECT_FALSE(DBusProxy::start(missingAddress));

    auto missingContainer = options;
    missingContainer.containerID.clear();
    EXPECT_FALSE(DBusProxy::start(missingContainer));

    auto longRuntime = options;
    longRuntime.runtimeDir = tempDir.path() / std::string(120, 'a');
    auto longResult = DBusProxy::start(longRuntime);
    ASSERT_FALSE(longResult);
    EXPECT_THAT(longResult.error().message(), ::testing::HasSubstr("too long"));
}

TEST(DBusProxyTest, StartFailsWhenBinaryIsMissing)
{
    TempDir tempDir;
    auto emptyBin = tempDir.path() / "empty-bin";
    std::filesystem::create_directories(emptyBin);
    linglong::utils::EnvironmentVariableGuard pathGuard("PATH", emptyBin.string());

    ResolvedDBusBusPolicy policy;
    auto result = DBusProxy::start(DBusProxyStartOptions{
      .bus = DBusBus::Session,
      .policy = policy,
      .containerID = kContainerID,
      .runtimeDir = tempDir.path(),
      .busAddress = "unix:path=/run/bus",
    });

    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("failed to spawn xdg-dbus-proxy"));
    EXPECT_FALSE(
      std::filesystem::exists(dbusProxySocketPath(tempDir.path(), kContainerID, DBusBus::Session)));
}

TEST(DBusProxyTest, StartFailsWhenProxyExitsBeforeReady)
{
    TempDir tempDir;
    const auto fakeDir = makeFakeProxyDir(tempDir, "early-exit");
    linglong::utils::EnvironmentVariableGuard pathGuard("PATH",
                                                        fakeDir.string() + ":" + originalPath());

    ResolvedDBusBusPolicy policy;
    auto result = DBusProxy::start(DBusProxyStartOptions{
      .bus = DBusBus::Session,
      .policy = policy,
      .containerID = kContainerID,
      .runtimeDir = tempDir.path(),
      .busAddress = "unix:path=/run/bus",
    });

    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("before becoming ready"));
    EXPECT_FALSE(
      std::filesystem::exists(dbusProxySocketPath(tempDir.path(), kContainerID, DBusBus::Session)));
}

TEST(DBusProxyTest, StartTimesOutWhenProxyDoesNotSignalReady)
{
    TempDir tempDir;
    const auto fakeDir = makeFakeProxyDir(tempDir, "timeout");
    linglong::utils::EnvironmentVariableGuard pathGuard("PATH",
                                                        fakeDir.string() + ":" + originalPath());

    ResolvedDBusBusPolicy policy;
    const auto started = std::chrono::steady_clock::now();
    auto result = DBusProxy::start(DBusProxyStartOptions{
      .bus = DBusBus::Session,
      .policy = policy,
      .containerID = kContainerID,
      .runtimeDir = tempDir.path(),
      .busAddress = "unix:path=/run/bus",
    });
    const auto elapsed = std::chrono::steady_clock::now() - started;

    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("timed out"));
    EXPECT_GE(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count(), 4000);
}

TEST(DBusProxyTest, StartsWithFakeProxyAndCleansUpSocket)
{
    TempDir tempDir;
    const auto fakeDir = makeFakeProxyDir(tempDir, "success");
    linglong::utils::EnvironmentVariableGuard pathGuard("PATH",
                                                        fakeDir.string() + ":" + originalPath());

    ResolvedDBusBusPolicy policy;
    auto proxy = DBusProxy::start(DBusProxyStartOptions{
      .bus = DBusBus::Session,
      .policy = policy,
      .containerID = kContainerID,
      .runtimeDir = tempDir.path(),
      .busAddress = "unix:path=/run/bus",
    });
    ASSERT_TRUE(proxy) << proxy.error().message();

    const auto socketPath = (*proxy)->socketPath();
    const auto proxyDir = socketPath.parent_path();
    EXPECT_EQ(socketPath, dbusProxySocketPath(tempDir.path(), kContainerID, DBusBus::Session));
    EXPECT_TRUE(std::filesystem::exists(socketPath));
    EXPECT_FALSE(std::filesystem::exists((*proxy)->logPath()));

    const auto dirPerms = std::filesystem::status(proxyDir).permissions();
    EXPECT_EQ(dirPerms & std::filesystem::perms::owner_all, std::filesystem::perms::owner_all);
    EXPECT_EQ(dirPerms & std::filesystem::perms::group_all, std::filesystem::perms::none);
    EXPECT_EQ(dirPerms & std::filesystem::perms::others_all, std::filesystem::perms::none);

    std::move(*proxy).reset();
    EXPECT_FALSE(std::filesystem::exists(socketPath));
    EXPECT_FALSE(std::filesystem::exists(proxyDir));
}

TEST(DBusProxyTest, VerboseRedirectsLogAndRestrictsPermissions)
{
    TempDir tempDir;
    const auto fakeDir = makeFakeProxyDir(tempDir, "success");
    linglong::utils::EnvironmentVariableGuard pathGuard("PATH",
                                                        fakeDir.string() + ":" + originalPath());

    ResolvedDBusBusPolicy policy;
    policy.verbose = true;
    auto proxy = DBusProxy::start(DBusProxyStartOptions{
      .bus = DBusBus::System,
      .policy = policy,
      .containerID = kContainerID,
      .runtimeDir = tempDir.path(),
      .busAddress = "unix:path=/run/system/bus",
    });
    ASSERT_TRUE(proxy) << proxy.error().message();

    const auto logPath = (*proxy)->logPath();
    ASSERT_TRUE(waitForFileContent(logPath, 1));
    std::ifstream input(logPath);
    const std::string content{ std::istreambuf_iterator<char>(input),
                               std::istreambuf_iterator<char>() };
    EXPECT_THAT(content, ::testing::HasSubstr("fake-proxy-log"));

    const auto logPerms = std::filesystem::status(logPath).permissions();
    EXPECT_EQ(logPerms & std::filesystem::perms::owner_all,
              std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
    EXPECT_EQ(logPerms & std::filesystem::perms::group_all, std::filesystem::perms::none);
    EXPECT_EQ(logPerms & std::filesystem::perms::others_all, std::filesystem::perms::none);

    const auto socketPath = (*proxy)->socketPath();
    std::move(*proxy).reset();
    EXPECT_FALSE(std::filesystem::exists(socketPath));
    EXPECT_TRUE(std::filesystem::exists(logPath));
}

TEST(DBusProxyTest, RealProxyFiltersCallsAndSupportsEscapeHatch)
{
    if (::access("/usr/bin/xdg-dbus-proxy", X_OK) != 0
        || ::access("/usr/bin/dbus-daemon", X_OK) != 0 || ::access("/usr/bin/gdbus", X_OK) != 0) {
        GTEST_SKIP() << "xdg-dbus-proxy, dbus-daemon or gdbus is not available";
    }

    ensureCoreApplication();

    PrivateBus bus;
    ASSERT_TRUE(bus.start()) << "failed to start private dbus-daemon";

    const QString connectionName = QStringLiteral("linglong-dbus-proxy-test-%1").arg(::getpid());
    auto connection =
      QDBusConnection::connectToBus(QString::fromStdString(bus.busAddress()), connectionName);
    ASSERT_TRUE(connection.isConnected()) << connection.lastError().message().toStdString();

    ProxyTestService service;
    ASSERT_TRUE(connection.registerObject("/org/example/ProxyTest",
                                          &service,
                                          QDBusConnection::ExportAllSlots));
    ASSERT_TRUE(connection.registerService("org.example.ProxyTest"));

    TempDir tempDir;

    auto startProxy = [&](ResolvedDBusBusPolicy policy) {
        return DBusProxy::start(DBusProxyStartOptions{
          .bus = DBusBus::Session,
          .policy = policy,
          .containerID = kContainerID,
          .runtimeDir = tempDir.path(),
          .busAddress = bus.busAddress(),
        });
    };

    {
        ResolvedDBusBusPolicy policy;
        policy.filter = true;
        policy.talk = { "org.example.ProxyTest" };
        auto proxy = startProxy(policy);
        ASSERT_TRUE(proxy) << proxy.error().message();

        auto allowed = runGdbusCall((*proxy)->socketPath(),
                                    "org.example.ProxyTest",
                                    "org.example.ProxyTest.Ping");
        EXPECT_EQ(allowed.exitCode, 0) << allowed.output;
        EXPECT_THAT(allowed.output, ::testing::HasSubstr("pong"));
    }

    {
        ResolvedDBusBusPolicy policy;
        policy.filter = true;
        policy.call = { "org.example.ProxyTest=org.example.ProxyTest.Ping@/org/example/ProxyTest" };
        auto proxy = startProxy(policy);
        ASSERT_TRUE(proxy) << proxy.error().message();

        auto allowed = runGdbusCall((*proxy)->socketPath(),
                                    "org.example.ProxyTest",
                                    "org.example.ProxyTest.Ping");
        EXPECT_EQ(allowed.exitCode, 0) << allowed.output;
        EXPECT_THAT(allowed.output, ::testing::HasSubstr("pong"));

        auto deniedMethod = runGdbusCall((*proxy)->socketPath(),
                                         "org.example.ProxyTest",
                                         "org.example.ProxyTest.Other");
        EXPECT_NE(deniedMethod.exitCode, 0);
        EXPECT_THAT(deniedMethod.output, ::testing::HasSubstr("AccessDenied"));
    }

    {
        ResolvedDBusBusPolicy policy;
        policy.filter = true;
        policy.see = { "org.example.ProxyTest" };
        auto proxy = startProxy(policy);
        ASSERT_TRUE(proxy) << proxy.error().message();

        auto denied = runGdbusCall((*proxy)->socketPath(),
                                   "org.example.ProxyTest",
                                   "org.example.ProxyTest.Ping");
        EXPECT_NE(denied.exitCode, 0);
        EXPECT_THAT(denied.output, ::testing::HasSubstr("AccessDenied"));
    }

    {
        ResolvedDBusBusPolicy policy;
        policy.filter = false;
        auto proxy = startProxy(policy);
        ASSERT_TRUE(proxy) << proxy.error().message();

        auto allowed = runGdbusCall((*proxy)->socketPath(),
                                    "org.example.ProxyTest",
                                    "org.example.ProxyTest.Ping");
        EXPECT_EQ(allowed.exitCode, 0) << allowed.output;
        EXPECT_THAT(allowed.output, ::testing::HasSubstr("pong"));
    }

    connection.unregisterService("org.example.ProxyTest");
    connection.unregisterObject("/org/example/ProxyTest");
    QDBusConnection::disconnectFromBus(connectionName);
}

#include "dbus_proxy_test.moc"
