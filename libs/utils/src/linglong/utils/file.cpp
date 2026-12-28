// SPDX-FileCopyrightText: 2024 - 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "file.h"

#include "linglong/common/error.h"
#include "linglong/utils/error/error.h"
#include "linglong/utils/finally/finally.h"
#include "linglong/utils/log/log.h"
#include "linglong/utils/unique_fd.h"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace linglong::utils {

namespace {

linglong::utils::error::Result<void>
ensureOwnerPermissionsIfNeeded(const std::filesystem::path &path,
                               std::filesystem::perms currentPerms,
                               std::filesystem::perms requiredPerms) noexcept
{
    LINGLONG_TRACE("ensure owner permissions if needed");

    if ((currentPerms & requiredPerms) == requiredPerms) {
        return LINGLONG_OK;
    }

    std::error_code ec;
    std::filesystem::permissions(path, requiredPerms, std::filesystem::perm_options::add, ec);
    if (ec) {
        return LINGLONG_ERR(fmt::format("failed to change permissions: {}", path), ec);
    }

    return LINGLONG_OK;
}

} // namespace

linglong::utils::error::Result<std::string> readFile(const std::filesystem::path &filepath)
{
    LINGLONG_TRACE(fmt::format("read file {}", filepath));
    std::error_code ec;
    auto exists = std::filesystem::exists(filepath, ec);
    if (ec) {
        return LINGLONG_ERR("check file", ec);
    }
    if (!exists) {
        return LINGLONG_ERR("file not found");
    }
    std::ifstream in{ filepath };
    if (!in.is_open()) {
        auto msg = std::string("open file:") + common::error::errorString(errno);
        return LINGLONG_ERR(msg.c_str());
    }
    std::stringstream buffer;
    buffer << in.rdbuf();
    if (buffer.bad()) {
        auto msg = std::string("read file: ") + common::error::errorString(errno);
        return LINGLONG_ERR(msg.c_str());
    }
    return buffer.str();
}

linglong::utils::error::Result<void> writeAll(int fd, std::string_view content) noexcept
{
    LINGLONG_TRACE("write all bytes");

    std::size_t offset = 0;
    while (offset < content.size()) {
        const auto written = ::write(fd, content.data() + offset, content.size() - offset);
        if (written == -1) {
            if (errno == EINTR) {
                continue;
            }
            return LINGLONG_ERR(common::error::errorString(errno));
        }
        if (written == 0) {
            return LINGLONG_ERR("short write");
        }
        offset += static_cast<std::size_t>(written);
    }

    return LINGLONG_OK;
}

linglong::utils::error::Result<void> fsyncRetry(int fd) noexcept
{
    LINGLONG_TRACE("sync file descriptor");

    while (::fsync(fd) == -1) {
        if (errno == EINTR) {
            continue;
        }
        return LINGLONG_ERR("failed to sync file descriptor",
                            std::error_code(errno, std::generic_category()));
    }
    return LINGLONG_OK;
}

linglong::utils::error::Result<void> syncDirectory(const std::filesystem::path &directory) noexcept
{
    LINGLONG_TRACE(fmt::format("sync directory {}", directory));

    utils::fd::UniqueFd fd{ ::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC) };
    if (!fd) {
        return LINGLONG_ERR("failed to open directory for syncing",
                            std::error_code(errno, std::generic_category()));
    }
    return fsyncRetry(fd.get());
}

linglong::utils::error::Result<void>
writeFileAtomically(const std::filesystem::path &filepath,
                    std::string_view content,
                    std::optional<std::filesystem::perms> permissions) noexcept
{
    LINGLONG_TRACE(fmt::format("write file atomically {}", filepath));

    std::error_code ec;
    auto temporaryTemplate =
      (filepath.parent_path() / ("." + filepath.filename().string() + ".tmp.XXXXXX")).string();
    utils::fd::UniqueFd temporaryFD{ ::mkostemp(temporaryTemplate.data(), O_CLOEXEC) };
    if (!temporaryFD) {
        return LINGLONG_ERR("failed to create temporary file",
                            std::error_code(errno, std::generic_category()));
    }

    const auto temporary = std::filesystem::path(temporaryTemplate);
    auto cleanup = finally::finally([&temporary]() {
        std::error_code cleanupError;
        std::filesystem::remove(temporary, cleanupError);
    });

    auto written = writeAll(temporaryFD.get(), content);
    if (!written) {
        return LINGLONG_ERR(written);
    }
    if (permissions && ::fchmod(temporaryFD.get(), static_cast<mode_t>(*permissions)) == -1) {
        return LINGLONG_ERR("failed to set temporary file permissions",
                            std::error_code(errno, std::generic_category()));
    }
    auto synced = fsyncRetry(temporaryFD.get());
    if (!synced) {
        return LINGLONG_ERR(synced);
    }
    if (::close(temporaryFD.release()) == -1) {
        return LINGLONG_ERR("failed to close temporary file",
                            std::error_code(errno, std::generic_category()));
    }

    std::filesystem::rename(temporary, filepath, ec);
    if (ec) {
        return LINGLONG_ERR(fmt::format("failed to replace {}", filepath), ec);
    }

    return syncDirectory(filepath.has_parent_path() ? filepath.parent_path() : ".");
}

linglong::utils::error::Result<void> writeFile(const std::filesystem::path &filepath,
                                               const std::string &content)
{
    LINGLONG_TRACE(fmt::format("write file {}", filepath));

    utils::fd::UniqueFd fd{
        ::open(filepath.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666)
    };
    if (!fd) {
        const auto err = errno;
        return LINGLONG_ERR(
          fmt::format("failed to open file {}: {}", filepath, common::error::errorString(err)));
    }

    auto written = writeAll(fd.get(), content);
    if (!written) {
        return LINGLONG_ERR(
          fmt::format("failed to write file {}: {}", filepath, written.error().message()));
    }

    if (::close(fd.release()) == -1) {
        const auto err = errno;
        return LINGLONG_ERR(
          fmt::format("failed to close file {}: {}", filepath, common::error::errorString(err)));
    }

    return LINGLONG_OK;
}

linglong::utils::error::Result<void> writeFile(const std::filesystem::path &filepath,
                                               const std::string &content,
                                               std::filesystem::perms permissions)
{
    LINGLONG_TRACE(fmt::format("write file {} with permissions", filepath));

    auto result = writeFile(filepath, content);
    if (!result) {
        return LINGLONG_ERR(result);
    }

    std::error_code ec;
    std::filesystem::permissions(filepath, permissions, std::filesystem::perm_options::replace, ec);
    if (ec) {
        return LINGLONG_ERR(fmt::format("failed to set permissions for {}", filepath), ec);
    }

    return LINGLONG_OK;
}

linglong::utils::error::Result<void> concatFile(const std::filesystem::path &source,
                                                const std::filesystem::path &target)
{
    LINGLONG_TRACE(fmt::format("concat file {} to {}", source, target));

    std::error_code ec;
    if (!std::filesystem::exists(source, ec)) {
        return LINGLONG_ERR("source file not exists", ec);
    }

    if (std::filesystem::exists(target, ec) && std::filesystem::equivalent(source, target, ec)) {
        return LINGLONG_ERR("source and target are the same file", ec);
    }

    std::ifstream ifs(source, std::ios::binary);
    if (!ifs) {
        return LINGLONG_ERR(fmt::format("failed to open source {}", source));
    }

    std::ofstream ofs(target, std::ios::binary | std::ios::app);
    if (!ofs) {
        return LINGLONG_ERR(fmt::format("failed to open target {}", target));
    }

    ofs << ifs.rdbuf();
    if (ofs.bad()) {
        return LINGLONG_ERR(
          fmt::format("failed to write target {} {}", target, common::error::errorString(errno)));
    }
    return LINGLONG_OK;
}

linglong::utils::error::Result<uintmax_t>
calculateDirectorySize(const std::filesystem::path &dir) noexcept
{
    LINGLONG_TRACE("calculate directory size")

    uintmax_t size{ 0 };
    std::error_code ec;

    auto fsIter = std::filesystem::recursive_directory_iterator{ dir, ec };
    if (ec) {
        return LINGLONG_ERR("failed to calculate directory size", ec);
    }

    for (const auto &entry : fsIter) {
        auto path = entry.path().string();
        if (entry.is_symlink(ec)) {
            struct stat64 st{};

            if (::lstat64(path.c_str(), &st) == -1) {
                return LINGLONG_ERR(
                  fmt::format("failed to get symlink size: {}", common::error::errorString(errno)));
            }

            size += st.st_size;
            continue;
        }
        if (ec) {
            return LINGLONG_ERR(fmt::format("failed to get entry type of {}", entry.path()), ec);
        }

        if (entry.is_directory(ec)) {
            struct stat64 st{};

            if (::stat64(path.c_str(), &st) == -1) {
                return LINGLONG_ERR(fmt::format("failed to get directory size: {}",
                                                common::error::errorString(errno)));
            }
            size += st.st_size;
            continue;
        }
        if (ec) {
            return LINGLONG_ERR(fmt::format("failed to get entry type of {}", entry.path()), ec);
        }

        // the throwing overload must not be used inside this noexcept function:
        // a file removed between visitation and file_size() would raise
        // filesystem_error and terminate the process
        uintmax_t entrySize = entry.file_size(ec);
        if (ec) {
            return LINGLONG_ERR(fmt::format("failed to get file size of {}", entry.path().string()),
                                ec);
        }
        size += entrySize;
    }

    return size;
}

linglong::utils::error::Result<void>
copyDirectory(const std::filesystem::path &src,
              const std::filesystem::path &dest,
              std::function<bool(const std::filesystem::path &)> matcher)
{
    LINGLONG_TRACE("copy directory");

    std::error_code ec;
    auto iterator = std::filesystem::recursive_directory_iterator(src, ec);
    if (ec) {
        return LINGLONG_ERR(fmt::format("failed to iterate directory {}", src), ec);
    }

    if (!dest.parent_path().empty()) {
        std::filesystem::create_directories(dest.parent_path(), ec);
        if (ec) {
            return LINGLONG_ERR(fmt::format("failed to create directory {}", dest.parent_path()),
                                ec);
        }
    }
    std::filesystem::create_directory(dest, src, ec);
    if (ec) {
        return LINGLONG_ERR(fmt::format("failed to create directory {}", dest), ec);
    }

    const auto end = std::filesystem::recursive_directory_iterator{};
    while (iterator != end) {
        const auto &fromPath = iterator->path();
        const auto status = iterator->symlink_status(ec);
        if (ec) {
            return LINGLONG_ERR(fmt::format("failed to inspect source entry {}", fromPath), ec);
        }
        const auto relativePath = fromPath.lexically_relative(src);
        if ((!matcher || matcher(relativePath))
            && (std::filesystem::is_directory(status) || std::filesystem::is_regular_file(status)
                || std::filesystem::is_symlink(status))) {
            const auto toPath = dest / relativePath;
            LogD("{} -> {}", fromPath, toPath);
            std::filesystem::create_directories(toPath.parent_path(), ec);
            if (ec) {
                return LINGLONG_ERR(
                  fmt::format("failed to create directory {}", toPath.parent_path()),
                  ec);
            }

            if (std::filesystem::is_directory(status)) {
                std::filesystem::create_directory(toPath, fromPath, ec);
            } else {
                // Inspect the link itself so dangling destination links are also kept.
                const auto targetStatus = std::filesystem::symlink_status(toPath, ec);
                if (ec == std::errc::no_such_file_or_directory) {
                    ec.clear();
                }
                if (ec) {
                    return LINGLONG_ERR(fmt::format("failed to inspect destination {}", toPath),
                                        ec);
                }
                if (!std::filesystem::exists(targetStatus)) {
                    if (std::filesystem::is_regular_file(status)) {
                        std::filesystem::copy_file(fromPath,
                                                   toPath,
                                                   std::filesystem::copy_options::skip_existing,
                                                   ec);
                    } else if (std::filesystem::is_symlink(status)) {
                        std::filesystem::copy_symlink(fromPath, toPath, ec);
                    }
                }
            }
            if (ec) {
                return LINGLONG_ERR(fmt::format("failed to copy {} to {}", fromPath, toPath), ec);
            }
        }

        iterator.increment(ec);
        if (ec) {
            return LINGLONG_ERR(fmt::format("failed to iterate directory {}", src), ec);
        }
    }

    return LINGLONG_OK;
}

linglong::utils::error::Result<void>
moveFiles(const std::filesystem::path &src,
          const std::filesystem::path &dest,
          std::function<bool(const std::filesystem::path &)> matcher)
{
    LINGLONG_TRACE(fmt::format("move files from {} to {}", src, dest).c_str());

    // it must collect all files that need to be moved first, because moveing files during iteration
    // is an undefine behavior
    auto files = getFiles(src);
    if (!files) {
        return LINGLONG_ERR("failed to get files", files);
    }

    for (const auto &relPath : *files) {
        if (matcher && !matcher(relPath)) {
            continue;
        }

        const auto fromPath = src / relPath;
        const auto toPath = dest / relPath;
        LogD("{} -> {}", fromPath, toPath);

        std::error_code ec;
        auto status = std::filesystem::symlink_status(fromPath, ec);
        if (ec) {
            LogD("failed to get symlink status of {}: {}", fromPath, ec.message());
            continue;
        }
        if (!std::filesystem::exists(status)) {
            LogD("{} does not exist, skip it", fromPath);
            continue;
        }

        std::filesystem::create_directories(toPath.parent_path(), ec);
        if (ec) {
            LogW("failed to create directory {}: {}", toPath, ec.message());
            continue;
        }
        std::filesystem::rename(fromPath, toPath, ec);
        if (ec) {
            LogW("failed to copy {} to {}: {}", fromPath, toPath, ec.message());
            continue;
        }
    }

    return LINGLONG_OK;
}

linglong::utils::error::Result<std::vector<std::filesystem::path>>
getFiles(const std::filesystem::path &dir)
{
    LINGLONG_TRACE(fmt::format("get files in directory {}", dir).c_str());

    std::vector<std::filesystem::path> files;

    std::error_code ec;
    for (const auto &entry : std::filesystem::recursive_directory_iterator(
           dir,
           std::filesystem::directory_options::skip_permission_denied,
           ec)) {
        const auto &fromPath = entry.path();
        files.emplace_back(fromPath.lexically_relative(dir));
    }

    if (ec) {
        return LINGLONG_ERR(fmt::format("failed to iterator: {}", ec.message()).c_str());
    }

    return files;
}

linglong::utils::error::Result<void> ensureDirectory(const std::filesystem::path &dir)
{
    LINGLONG_TRACE(fmt::format("ensure directory {}", dir));

    std::error_code ec;
    auto status = std::filesystem::symlink_status(dir, ec);
    if (!ec) {
        if (std::filesystem::is_directory(status)) {
            return LINGLONG_OK;
        }

        std::filesystem::remove(dir, ec);
        if (ec) {
            return LINGLONG_ERR("failed to remove directory", ec);
        }
    }

    if (!std::filesystem::create_directories(dir, ec) && ec) {
        return LINGLONG_ERR("failed to create directory", ec);
    }

    return LINGLONG_OK;
}

linglong::utils::error::Result<void> ensureDirectory(const std::filesystem::path &dir,
                                                     std::filesystem::perms permissions)
{
    LINGLONG_TRACE(fmt::format("ensure directory {} with permissions", dir));

    std::vector<std::filesystem::path> missingDirectories;
    for (auto current = dir; !current.empty();) {
        std::error_code ec;
        if (std::filesystem::exists(current, ec)) {
            break;
        }
        if (ec) {
            return LINGLONG_ERR(fmt::format("failed to check directory {}", current), ec);
        }

        missingDirectories.push_back(current);
        auto parent = current.parent_path();
        if (parent == current) {
            break;
        }
        current = std::move(parent);
    }

    auto result = ensureDirectory(dir);
    if (!result) {
        return LINGLONG_ERR(result);
    }

    if (missingDirectories.empty()) {
        missingDirectories.push_back(dir);
    }
    for (const auto &directory : missingDirectories) {
        std::error_code ec;
        std::filesystem::permissions(directory,
                                     permissions,
                                     std::filesystem::perm_options::replace,
                                     ec);
        if (ec) {
            return LINGLONG_ERR(fmt::format("failed to set permissions for {}", directory), ec);
        }
    }

    return LINGLONG_OK;
}

linglong::utils::error::Result<void>
makeDirectoryTreeRemovable(const std::filesystem::path &root) noexcept
{
    LINGLONG_TRACE("make directory tree removable");

    namespace fs = std::filesystem;

    std::error_code ec;
    fs::recursive_directory_iterator iter{ root,
                                           fs::directory_options::skip_permission_denied,
                                           ec };
    if (ec) {
        return LINGLONG_ERR(fmt::format("failed to iterate directory: {}", root), ec);
    }

    const fs::recursive_directory_iterator end;
    for (; iter != end; iter.increment(ec)) {
        if (ec) {
            return LINGLONG_ERR(fmt::format("failed to iterate directory: {}", root), ec);
        }

        auto status = iter->symlink_status(ec);
        if (ec) {
            return LINGLONG_ERR(fmt::format("failed to get entry status: {}", iter->path()), ec);
        }

        if (status.type() == fs::file_type::directory) {
            auto ret = ensureOwnerPermissionsIfNeeded(iter->path(),
                                                      status.permissions(),
                                                      fs::perms::owner_all);
            if (!ret) {
                return ret;
            }
        }
    }

    return LINGLONG_OK;
}

linglong::utils::error::Result<void> relinkFileTo(const std::filesystem::path &link,
                                                  const std::filesystem::path &target) noexcept
{
    LINGLONG_TRACE(fmt::format("relink {} to {}", link.string(), target.string()));

    auto tmpPath = link.string() + ".linyaps.tmp";

    std::error_code ec;
    std::ignore = std::filesystem::symlink_status(tmpPath, ec);
    if (!ec) {
        std::filesystem::remove(tmpPath, ec);
    }

    std::filesystem::create_symlink(target, tmpPath, ec);
    if (ec) {
        return LINGLONG_ERR("failed to create symlink", ec);
    }

    std::filesystem::rename(tmpPath, link, ec);
    if (ec) {
        LogW("failed to rename {} to {}: {}, fallback to remove",
             tmpPath,
             link.string(),
             ec.message());

        std::filesystem::remove_all(link, ec);
        if (ec) {
            return LINGLONG_ERR(fmt::format("failed to remove {}", link.string()), ec);
        }

        std::filesystem::rename(tmpPath, link, ec);
        if (ec) {
            return LINGLONG_ERR(fmt::format("failed to rename {} to {}", tmpPath, link.string()),
                                ec);
        }
    }

    return LINGLONG_OK;
}

} // namespace linglong::utils
