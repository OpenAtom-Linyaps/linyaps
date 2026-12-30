// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "linglong/runtime/wayland_confinement.h"

#include "linglong/common/socket.h"
#include "linglong/oci-cfg-generators/container_cfg_builder.h"
#include "linglong/runtime/wayland_resource.h"
#include "linglong/utils/finally/finally.h"
#include "linglong/utils/log/log.h"
#include "wayland-security-context-v1.h"

#include <sys/eventfd.h>

#include <algorithm>
#include <exception>
#include <utility>

#include <sys/socket.h>
#include <unistd.h>

namespace linglong::runtime {

namespace {

class WaylandConnection
{
public:
    explicit WaylandConnection(const std::filesystem::path &hostSocket)
        : display(wl_display_connect(hostSocket.c_str()))
    {
        if (display == nullptr) {
            throw std::system_error(errno,
                                    std::generic_category(),
                                    "failed to connect to wayland display " + hostSocket.string());
        }

        auto constructed = false;
        const auto releaseDisplay = linglong::utils::finally::finally([this, &constructed] {
            if (!constructed && this->display != nullptr) {
                wl_display_disconnect(this->display);
                this->display = nullptr;
            }
        });

        const auto releaseManager = linglong::utils::finally::finally([this, &constructed] {
            if (!constructed && this->manager != nullptr) {
                wp_security_context_manager_v1_destroy(this->manager);
                this->manager = nullptr;
            }
        });

        auto *registry = wl_display_get_registry(display);
        if (registry == nullptr) {
            throw std::system_error(errno,
                                    std::generic_category(),
                                    "failed to get wayland registry");
        }

        const auto releaseRegistry = linglong::utils::finally::finally([registry] {
            wl_registry_destroy(registry);
        });

        const auto registryListener = wl_registry_listener{
            [](void *data,
               wl_registry *registry,
               uint32_t id,
               const char *interface,
               uint32_t version) {
                if (std::string_view{ interface } != "wp_security_context_manager_v1") {
                    return;
                }

                auto *ret = wl_registry_bind(registry,
                                             id,
                                             &wp_security_context_manager_v1_interface,
                                             std::min(version, 1U));
                if (ret == nullptr) {
                    LogE("failed to bind wp_security_context_manager_v1: {}", errno);
                }

                auto *self = static_cast<WaylandConnection *>(data);
                self->manager = static_cast<wp_security_context_manager_v1 *>(ret);
            },
            []([[maybe_unused]] void *data,
               [[maybe_unused]] wl_registry *registry,
               [[maybe_unused]] uint32_t id) { },
        };

        const auto ret = wl_registry_add_listener(registry, &registryListener, this);
        if (ret != 0) {
            throw std::runtime_error("failed to add listener to registry");
        }

        if (wl_display_roundtrip(display) < 0) {
            throw std::system_error(errno, std::generic_category(), "failed to roundtrip display");
        }

        if (manager == nullptr) {
            throw std::runtime_error("failed to get wp_security_context_manager_v1, maybe "
                                     "compositor doesn't support this protocol");
        }

        constructed = true;
    }

    ~WaylandConnection()
    {
        if (manager != nullptr) {
            wp_security_context_manager_v1_destroy(manager);
            manager = nullptr;
        }

        if (display != nullptr) {
            wl_display_disconnect(display);
            display = nullptr;
        }
    }

    WaylandConnection(const WaylandConnection &) = delete;
    WaylandConnection &operator=(const WaylandConnection &) = delete;

    [[nodiscard]] wp_security_context_manager_v1 *securityContextManager() const noexcept
    {
        return this->manager;
    }

    [[nodiscard]] wl_display *getDisplay() const noexcept { return this->display; }

private:
    wl_display *display{ nullptr };
    wp_security_context_manager_v1 *manager{ nullptr };
};

} // namespace

utils::error::Result<std::unique_ptr<Confinement>> WaylandConfinement::create(
  const SandboxView &sandbox, const WaylandEndpointConfig &endpointConfig) noexcept
{
    LINGLONG_TRACE("confine wayland display");

    std::unique_ptr<WaylandConnection> connection;
    try {
        connection = std::make_unique<WaylandConnection>(endpointConfig.hostSocket);
    } catch (const std::exception &e) {
        return LINGLONG_ERR("failed to connect to wayland compositor: " + std::string(e.what()));
    }

    auto closeFd = ::eventfd(0, 0);
    if (closeFd == -1) {
        return LINGLONG_ERR("failed to create eventfd for close fd", errno);
    }

    const auto releaseCloseFd = linglong::utils::finally::finally([&closeFd]() {
        if (closeFd != -1) {
            ::close(closeFd);
        }
    });

    auto waylandSocket = sandbox.bundleDir / "ws";

    std::error_code ec;
    std::filesystem::create_directories(waylandSocket.parent_path(), ec);
    if (ec) {
        return LINGLONG_ERR("failed to create directories for socket", ec);
    }

    const auto releaseIfError = linglong::utils::finally::finally([&waylandSocket]() {
        if (!waylandSocket.empty()) {
            std::error_code ec;
            std::filesystem::remove(waylandSocket, ec);
            if (ec) {
                LogE("failed to remove socket: {}", ec.message());
            }
        }
    });

    auto listenFdRet =
      linglong::common::socket::createUnixSocket(waylandSocket.string(), SOCK_STREAM);
    if (!listenFdRet) {
        return LINGLONG_ERR("failed to create unix socket: " + listenFdRet.error());
    }

    int listenFd = *listenFdRet;
    const auto releaseListenFd = linglong::utils::finally::finally([&listenFd]() {
        if (listenFd != -1) {
            ::close(listenFd);
        }
    });

    auto *securityContext =
      wp_security_context_manager_v1_create_listener(connection->securityContextManager(),
                                                     listenFd,
                                                     closeFd);
    if (securityContext == nullptr) {
        return LINGLONG_ERR("failed to create wayland security context listener", errno);
    }

    const auto releaseContext = linglong::utils::finally::finally([securityContext]() {
        wp_security_context_v1_destroy(securityContext);
    });

    wp_security_context_v1_set_app_id(securityContext, sandbox.appId.c_str());
    wp_security_context_v1_set_sandbox_engine(securityContext, "cn.org.linyaps");
    wp_security_context_v1_set_instance_id(securityContext, sandbox.containerId.c_str());
    wp_security_context_v1_commit(securityContext);
    if (wl_display_roundtrip(connection->getDisplay()) < 0) {
        return LINGLONG_ERR("failed to roundtrip display", errno);
    }

    const auto containerSocket = sandbox.containerRuntimeDir.empty()
      ? std::filesystem::path{ "/run/linglong/wayland-0" }
      : sandbox.containerRuntimeDir / "wayland-0";
    const auto containerSocketPath = containerSocket.string();

    SandboxEdits content;
    content.suppressDirectBindings.insert(generator::DirectBinding::WaylandDisplay);
    content.mounts.emplace_back(ocppi::runtime::config::types::Mount{
      .destination = containerSocketPath,
      .options = std::vector<std::string>{ "bind", "ro" },
      .source = waylandSocket.string(),
      .type = "bind",
    });
    content.environment["WAYLAND_DISPLAY"] = containerSocketPath;
    content.environmentRemove.insert("WAYLAND_SOCKET");
    content.annotations[generator::ANNOTATION::WAYLAND_SOCKET] = waylandSocket.string();

    WaylandConfinement *rawConfinement{ nullptr };
    try {
        rawConfinement =
          new WaylandConfinement(std::move(content), listenFd, closeFd, std::move(waylandSocket));
    } catch (const std::exception &e) {
        const auto msg = std::string{ "failed to create wayland confinement: " } + e.what();
        return LINGLONG_ERR(msg.c_str());
    }

    auto confinement = std::unique_ptr<Confinement>(rawConfinement);

    closeFd = -1;
    listenFd = -1;

    return confinement;
}

WaylandConfinement::WaylandConfinement(SandboxEdits content,
                                       int listenFd,
                                       int closeFd,
                                       std::filesystem::path socketPath)
    : content(std::move(content))
    , socketPath(std::move(socketPath))
    , listenFd(listenFd)
    , closeFd(closeFd)
{
}

WaylandConfinement::~WaylandConfinement()
{
    if (listenFd != -1) {
        ::close(listenFd);
        listenFd = -1;
    }

    if (closeFd != -1) {
        ::close(closeFd);
        closeFd = -1;
    }

    if (!socketPath.empty()) {
        std::error_code ec;
        std::filesystem::remove(socketPath, ec);
        if (ec) {
            LogE("failed to remove socket path: {}", ec.message());
        }

        socketPath.clear();
    }
}

} // namespace linglong::runtime
