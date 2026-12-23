/*
 * SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "linglong/api/types/v1/Generators.hpp"
#include "linglong/cli/dbus_notifier.h"

#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QMetaObject>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariantMap>

#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

using namespace linglong;
namespace v1 = api::types::v1;

constexpr quint32 ExpiredReason{ 1 };
constexpr quint32 DismissedReason{ 2 };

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

        address = addr;
        return true;
    }

    ~PrivateBus()
    {
        if (pid > 0) {
            ::kill(pid, SIGTERM);
            int status = 0;
            ::waitpid(pid, &status, 0);
        }
    }

    const std::string &busAddress() const { return address; }

private:
    pid_t pid{ -1 };
    std::string address;
};

PrivateBus &privateBus()
{
    static PrivateBus bus;
    static const bool started = bus.start();
    (void)started;
    return bus;
}

class FakeNotificationService : public QObject
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.Notifications")

public:
    FakeNotificationService(quint32 closeReason, std::string invokedAction)
        : m_closeReason(closeReason)
        , m_invokedAction(std::move(invokedAction))
    {
    }

public Q_SLOTS:

    quint32 Notify(const QString &,
                   quint32,
                   const QString &,
                   const QString &,
                   const QString &,
                   const QStringList &,
                   const QVariantMap &,
                   qint32)
    {
        const auto id = ++m_lastID;

        QMetaObject::invokeMethod(
          this,
          [this, id]() {
              auto connection = QDBusConnection::sessionBus();

              if (!m_invokedAction.empty()) {
                  auto invoked = QDBusMessage::createSignal("/org/freedesktop/Notifications",
                                                            "org.freedesktop.Notifications",
                                                            "ActionInvoked");
                  invoked << id << QString::fromStdString(m_invokedAction);
                  connection.send(invoked);
              }

              auto closed = QDBusMessage::createSignal("/org/freedesktop/Notifications",
                                                       "org.freedesktop.Notifications",
                                                       "NotificationClosed");
              closed << id << m_closeReason;
              connection.send(closed);
          },
          Qt::QueuedConnection);

        return id;
    }

private:
    quint32 m_closeReason;
    std::string m_invokedAction;
    quint32 m_lastID{ 0 };
};

v1::InteractionRequest interactionRequest()
{
    return v1::InteractionRequest{
        .actions = std::vector<std::string>{ "yes", "no" },
        .appName = "ll-cli",
        .body = "install it?",
        .summary = "confirm",
    };
}

class CliDBusNotifierTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        auto &bus = privateBus();
        if (bus.busAddress().empty()) {
            GTEST_SKIP() << "a private dbus-daemon is required for dbus notifier tests";
        }

        if (QCoreApplication::instance() == nullptr) {
            static int argc = 0;
            application = std::make_unique<QCoreApplication>(argc, nullptr);
        }

        if (!QDBusConnection::connectToBus(QString::fromStdString(bus.busAddress()),
                                           QStringLiteral("qt_default_session_bus"))
               .isConnected()) {
            GTEST_SKIP() << "failed to connect to the private session bus";
        }
    }

    void TearDown() override
    {
        if (service != nullptr) {
            auto connection = QDBusConnection::sessionBus();
            connection.unregisterObject(QStringLiteral("/org/freedesktop/Notifications"));
            connection.unregisterService(QStringLiteral("org.freedesktop.Notifications"));
            service.reset();
        }

        // Keep the private bus address and the single QCoreApplication alive for
        // the rest of the process; Qt does not support recreating them.
        application.release();
    }

    bool installFakeService(quint32 closeReason, const std::string &invokedAction = {})
    {
        auto connection = QDBusConnection::sessionBus();
        service = std::make_unique<FakeNotificationService>(closeReason, invokedAction);

        return connection.registerService(QStringLiteral("org.freedesktop.Notifications"))
          && connection.registerObject(QStringLiteral("/org/freedesktop/Notifications"),
                                       service.get(),
                                       QDBusConnection::ExportAllSlots);
    }

    std::unique_ptr<QCoreApplication> application;
    std::unique_ptr<FakeNotificationService> service;
};

TEST_F(CliDBusNotifierTest, NotifyReportsServiceFailure)
{
    cli::DBusNotifier notifier;

    auto result = notifier.notify(interactionRequest());
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("failed to notify"));
}

TEST_F(CliDBusNotifierTest, RequestReportsServiceFailureBeforeWaiting)
{
    cli::DBusNotifier notifier;

    auto reply = notifier.request(interactionRequest());
    ASSERT_FALSE(reply);
    EXPECT_THAT(reply.error().message(), ::testing::HasSubstr("failed to notify"));
}

TEST_F(CliDBusNotifierTest, RequestSurvivesExpiredNotification)
{
    ASSERT_TRUE(installFakeService(ExpiredReason));

    cli::DBusNotifier notifier;
    auto reply = notifier.request(interactionRequest());

    ASSERT_TRUE(reply.has_value()) << reply.error().message();
    ASSERT_TRUE(reply->action.has_value());
    EXPECT_TRUE(reply->action->empty());
}

TEST_F(CliDBusNotifierTest, RequestReturnsInvokedActionWhenServerReportsExpired)
{
    ASSERT_TRUE(installFakeService(ExpiredReason, "yes"));

    cli::DBusNotifier notifier;
    auto reply = notifier.request(interactionRequest());

    ASSERT_TRUE(reply.has_value()) << reply.error().message();
    ASSERT_TRUE(reply->action.has_value());
    EXPECT_EQ(*reply->action, "yes");
}

TEST_F(CliDBusNotifierTest, RequestReturnsChoiceWhenDismissed)
{
    ASSERT_TRUE(installFakeService(DismissedReason, "no"));

    cli::DBusNotifier notifier;
    auto reply = notifier.request(interactionRequest());

    ASSERT_TRUE(reply.has_value()) << reply.error().message();
    ASSERT_TRUE(reply->action.has_value());
    EXPECT_EQ(*reply->action, "no");
}

} // namespace

#include "linglong/cli/dbus_notifier_test.moc"
