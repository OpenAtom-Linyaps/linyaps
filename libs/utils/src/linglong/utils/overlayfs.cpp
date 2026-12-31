// SPDX-FileCopyrightText: 2025 - 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "overlayfs.h"

#include "linglong/common/error.h"
#include "linglong/common/strings.h"
#include "linglong/utils/cmd.h"
#include "linglong/utils/log/log.h"

#include <sys/mount.h>

#include <array>
#include <cstdio>
#include <fstream>

#include <sys/utsname.h>

namespace linglong::utils {
namespace {

auto filesystemHasOverlay() noexcept -> bool
{
    std::ifstream filesystems("/proc/filesystems");
    if (!filesystems.is_open()) {
        return false;
    }

    std::string line;
    while (std::getline(filesystems, line)) {
        if (line.find("overlay") != std::string::npos) {
            return true;
        }
    }

    return false;
}

auto modinfoHasOverlay() noexcept -> bool
{
    auto modinfo = utils::Cmd("modinfo");
    if (!modinfo.exists()) {
        return false;
    }

    return modinfo.exec({ "overlay" }).has_value();
}

auto overlayModuleExists() noexcept -> bool
{
    struct utsname uts{};
    if (uname(&uts) != 0) {
        return false;
    }

    const auto modulesRoot = std::filesystem::path("/lib/modules") / uts.release;
    const auto overlayModuleDir = modulesRoot / "kernel" / "fs" / "overlayfs";
    constexpr std::array<std::string_view, 4> overlayModules{
        "overlay.ko",
        "overlay.ko.gz",
        "overlay.ko.xz",
        "overlay.ko.zst",
    };

    std::error_code ec;
    for (const auto module : overlayModules) {
        if (std::filesystem::exists(overlayModuleDir / module, ec)) {
            return true;
        }
    }

    for (const auto &index : { "modules.dep", "modules.builtin" }) {
        std::ifstream modulesIndex(modulesRoot / index);
        if (!modulesIndex.is_open()) {
            continue;
        }

        std::string line;
        while (std::getline(modulesIndex, line)) {
            if (line.find("kernel/fs/overlayfs/overlay.ko") != std::string::npos) {
                return true;
            }
        }
    }

    return false;
}

auto kernelVersionSupportsUserNamespaceOverlay() noexcept -> bool
{
    struct utsname uts{};
    if (uname(&uts) != 0) {
        return false;
    }

    int major = 0;
    int minor = 0;
    if (std::sscanf(uts.release, "%d.%d", &major, &minor) == 2) {
        return major > 5 || (major == 5 && minor >= 11);
    }

    return false;
}

bool canUseKernelOverlay() noexcept
{
    return kernelVersionSupportsUserNamespaceOverlay()
      && (filesystemHasOverlay() || modinfoHasOverlay() || overlayModuleExists());
}

} // namespace

auto overlayModeToString(OverlayMode mode) noexcept -> std::string_view
{
    switch (mode) {
    case OverlayMode::Auto:
        return "auto";
    case OverlayMode::Kernel:
        return "kernel";
    case OverlayMode::FUSE:
        return "fuse";
    }

    return "unknown";
}

auto overlayModeFromString(std::string_view mode) noexcept -> utils::error::Result<OverlayMode>
{
    LINGLONG_TRACE("parse overlayfs mode");

    if (mode == "auto") {
        return OverlayMode::Auto;
    }
    if (mode == "kernel") {
        return OverlayMode::Kernel;
    }
    if (mode == "fuse") {
        return OverlayMode::FUSE;
    }

    return LINGLONG_ERR(fmt::format("invalid overlayfs mode: {}", mode));
}

auto OverlayFS::resolveMode(OverlayMode mode, const std::string &fuseCommand) noexcept
  -> error::Result<OverlayMode>
{
    LINGLONG_TRACE("resolve overlayfs mode");

    switch (mode) {
    case OverlayMode::Kernel:
        if (canUseKernelOverlay()) {
            return OverlayMode::Kernel;
        }
        return LINGLONG_ERR("kernel overlayfs is unavailable");
    case OverlayMode::FUSE:
        if (Cmd(fuseCommand).exists()) {
            return OverlayMode::FUSE;
        }
        return LINGLONG_ERR("fuse-overlayfs command is unavailable");
    case OverlayMode::Auto:
        if (canUseKernelOverlay()) {
            return OverlayMode::Kernel;
        }
        if (Cmd(fuseCommand).exists()) {
            return OverlayMode::FUSE;
        }
        return LINGLONG_ERR("no available overlayfs implementation");
    }

    return LINGLONG_ERR("unknown overlayfs mode");
}

OverlayFS::OverlayFS(std::vector<std::filesystem::path> lowerdirs,
                     std::optional<std::filesystem::path> upperdir,
                     std::optional<std::filesystem::path> workdir,
                     std::filesystem::path merged,
                     OverlayMode mode,
                     std::string fuseOverlayfsCommand)
    : lowerdirs_(std::move(lowerdirs))
    , upperdir_(std::move(upperdir))
    , workdir_(std::move(workdir))
    , merged_(std::move(merged))
    , mounted_(false)
    , mode_(mode)
    , fuseOverlayfsCommand_(std::move(fuseOverlayfsCommand))
{
}

OverlayFS::~OverlayFS()
{
    unmount();
}

bool OverlayFS::mount()
{
    if (mounted_) {
        LogW("OverlayFS already mounted at {}", merged_.string());
        return false;
    }

    if (lowerdirs_.empty() || upperdir_.has_value() != workdir_.has_value()) {
        LogW("invalid overlay directories for {}", merged_.string());
        return false;
    }

    auto backend = mode_;
    if (backend == OverlayMode::Auto) {
        auto selected = resolveMode(backend, fuseOverlayfsCommand_);
        if (!selected) {
            LogW("cannot select overlayfs backend: {}", selected.error());
            return false;
        }
        backend = *selected;
    }

    bool success = false;
    if (backend == OverlayMode::Kernel) {
        success = mountKernelOverlay();
        if (!success && mode_ == OverlayMode::Auto && Cmd(fuseOverlayfsCommand_).exists()) {
            backend = OverlayMode::FUSE;
        }
    }
    if (backend == OverlayMode::FUSE) {
        success = mountFUSEOverlay();
    }

    if (success) {
        mode_ = backend;
        mounted_ = true;
        LogD("OverlayFS mounted successfully at {} using mode: {}",
             merged_.string(),
             overlayModeToString(mode_));
    } else {
        LogW("OverlayFS mount failed at {}", merged_.string());
    }

    return success;
}

void OverlayFS::unmount()
{
    if (!mounted_) {
        return;
    }

    if (mode_ == OverlayMode::Kernel) {
        if (umount(merged_.c_str()) != 0) {
            if (errno != EINVAL && errno != ENOENT) {
                if (umount2(merged_.c_str(), MNT_DETACH) != 0) {
                    LogW("failed to umount {}: {}",
                         merged_.string(),
                         common::error::errorString(errno));
                }
            }
        } else {
            LogD("Kernel overlay umounted: {}", merged_.string());
        }
    } else {
        auto res = utils::Cmd("fusermount").exec({ "-z", "-u", merged_.string() });
        if (!res) {
            LogW("failed to umount {}: {}", merged_.string(), res.error());
        }
    }

    mounted_ = false;
}

bool OverlayFS::mountKernelOverlay()
{
    std::string options;
    if (upperdir_ && workdir_) {
        options = fmt::format("lowerdir={},upperdir={},workdir={},userxattr",
                              lowerdirOption(),
                              upperdir_->string(),
                              workdir_->string());
    } else {
        options = fmt::format("lowerdir={}", lowerdirOption());
    }

    LogD("mounting kernel overlay with options: {}", options);

    // A lower-only overlay already has a read-only superblock. Leave the mount flag to
    // the runtime so it is not locked when the container enters a new user namespace.
    if (::mount("none", merged_.c_str(), "overlay", 0, options.c_str()) != 0) {
        LogW("kernel overlay mount failed: {}", common::error::errorString(errno));
        return false;
    }

    return true;
}

bool OverlayFS::mountFUSEOverlay()
{
    const auto mount = [this](const std::string &options) {
        return utils::Cmd(fuseOverlayfsCommand_).exec({ "-o", options, merged_.string() });
    };
    const auto lower = lowerdirOption();
    std::string options;
    if (upperdir_ && workdir_) {
        options = fmt::format("lowerdir={},upperdir={},workdir={}",
                              lower,
                              upperdir_->string(),
                              workdir_->string());
    } else {
        // fuse-overlayfs >= 0.7 supports read-only mounts with just lowerdir (upstream #133).
        // Try this first so a successful mount needs no writable layer.
        auto readOnly = mount("lowerdir=" + lower);
        if (readOnly) {
            return true;
        }
        LogD("lower-only fuse-overlayfs mount failed, retrying with temporary directories: {}",
             readOnly.error());

        // Before 0.7 both upperdir and workdir are required. Versions before 1.1.0
        // also ignore "ro" (upstream #202), so isolate any writes in a disposable upper.
        auto scratch = TemporaryDirectory::create("overlay-");
        if (!scratch) {
            LogW("create temporary overlay directories: {}", scratch.error());
            return false;
        }
        fuseScratch_.emplace(std::move(*scratch));
        const auto upper = fuseScratch_->path() / "upper";
        const auto work = fuseScratch_->path() / "work";
        std::error_code ec;
        if (!std::filesystem::create_directory(upper, ec)
            || !std::filesystem::create_directory(work, ec)) {
            LogW("create temporary overlay directories: {}", ec.message());
            return false;
        }
        options = fmt::format("ro,lowerdir={},upperdir={},workdir={}",
                              lower,
                              upper.string(),
                              work.string());
    }

    auto res = mount(options);
    if (!res) {
        LogW("fuse-overlayfs mount failed: {}", res.error());
    }
    return !!res;
}

std::string OverlayFS::lowerdirOption()
{
    std::string lowerdirs;
    for (size_t i = 0; i < lowerdirs_.size(); ++i) {
        if (i > 0) {
            lowerdirs += ":";
        }
        auto escaped = common::strings::replaceSubstring(lowerdirs_[i].string(), ":", "\\:");
        escaped = common::strings::replaceSubstring(escaped, ",", "\\,");
        lowerdirs += escaped;
    }
    return lowerdirs;
}

} // namespace linglong::utils
