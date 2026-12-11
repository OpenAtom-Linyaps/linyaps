// SPDX-FileCopyrightText: 2024 - 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "linglong/package/uab_packager.h"

#include "configure.h"
#include "linglong/api/types/v1/Generators.hpp"
#include "linglong/api/types/v1/UabLayer.hpp"
#include "linglong/api/types/v1/Version.hpp"
#include "linglong/common/error.h"
#include "linglong/common/strings.h"
#include "linglong/common/uab_signature.h"
#include "linglong/utils/cmd.h"
#include "linglong/utils/error/error.h"
#include "linglong/utils/file.h"
#include "linglong/utils/finally/finally.h"
#include "linglong/utils/log/log.h"
#include "linglong/utils/unique_fd.h"

#include <fmt/format.h>

#include <QCryptographicHash>
#include <QFile>
#include <QUuid>

#include <algorithm>
#include <array>
#include <cerrno>
#include <filesystem>
#include <functional>
#include <system_error>
#include <utility>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace linglong::package {

namespace {

bool isInRange(int value, int minimum, int maximum) noexcept
{
    return value >= minimum && value <= maximum;
}

utils::error::Result<void> validateCompressionOptions(api::types::v1::BundleFormat format,
                                                      std::string_view compressor,
                                                      const std::optional<int> &level) noexcept
{
    LINGLONG_TRACE("validate compression options");

    if (format == api::types::v1::BundleFormat::Erofs) {
        if (compressor != "lz4" && compressor != "lzma" && compressor != "zstd") {
            return LINGLONG_ERR(fmt::format("unsupported EROFS compressor: {}", compressor));
        }
        if (!level) {
            return LINGLONG_OK;
        }
        if (compressor == "lzma" && (isInRange(*level, 0, 9) || isInRange(*level, 100, 109))) {
            return LINGLONG_OK;
        }
        if (compressor == "zstd" && isInRange(*level, 0, 22)) {
            return LINGLONG_OK;
        }
        return LINGLONG_ERR(
          fmt::format("compression level {} is not valid for EROFS/{}", *level, compressor));
    }

    if (format == api::types::v1::BundleFormat::Squashfs) {
        if (compressor != "gzip" && compressor != "lzo" && compressor != "lz4"
            && compressor != "lzma" && compressor != "xz" && compressor != "zstd") {
            return LINGLONG_ERR(fmt::format("unsupported SquashFS compressor: {}", compressor));
        }
        if (!level) {
            return LINGLONG_OK;
        }
        if ((compressor == "gzip" || compressor == "lzo") && isInRange(*level, 1, 9)) {
            return LINGLONG_OK;
        }
        if (compressor == "zstd" && isInRange(*level, 1, 22)) {
            return LINGLONG_OK;
        }
        return LINGLONG_ERR(
          fmt::format("compression level {} is not valid for SquashFS/{}", *level, compressor));
    }

    return LINGLONG_ERR("unsupported bundle format");
}

} // namespace

utils::error::Result<void> detail::copyDirectoryForDistributedBundle(
  const std::filesystem::path &source, const std::filesystem::path &destination) noexcept
{
    LINGLONG_TRACE("copy directory for distributed bundle")

    std::error_code ec;
    std::filesystem::create_directories(destination, ec);
    if (ec) {
        return LINGLONG_ERR(fmt::format("couldn't create directory {}", destination), ec);
    }

    struct stat sourceStat{};
    if (stat(source.c_str(), &sourceStat) == -1) {
        return LINGLONG_ERR("couldn't stat source directory: " + source.string());
    }

    struct stat destinationStat{};
    if (stat(destination.c_str(), &destinationStat) == -1) {
        return LINGLONG_ERR("couldn't stat destination directory: " + destination.string());
    }

    if (sourceStat.st_dev != destinationStat.st_dev) {
        std::filesystem::copy(source,
                              destination,
                              std::filesystem::copy_options::copy_symlinks
                                | std::filesystem::copy_options::recursive,
                              ec);
        if (ec) {
            return LINGLONG_ERR(fmt::format("couldn't copy from {} to {}", source, destination),
                                ec);
        }
        return LINGLONG_OK;
    }

    auto iterator = std::filesystem::recursive_directory_iterator(source, ec);
    if (ec) {
        return LINGLONG_ERR(fmt::format("couldn't iterate directory {}", source), ec);
    }

    const auto end = std::filesystem::recursive_directory_iterator{};
    while (iterator != end) {
        const auto &entry = *iterator;
        auto relativePath = entry.path().lexically_relative(source);
        auto destinationPath = destination / relativePath;

        // is_directory() follows symlinks, so inspect the symlink itself first. Otherwise,
        // a symlink to a directory would be exported as an empty directory.
        auto status = entry.symlink_status(ec);
        if (ec) {
            return LINGLONG_ERR(fmt::format("couldn't get status of {}", entry.path()), ec);
        }

        if (std::filesystem::is_symlink(status)) {
            std::filesystem::create_directories(destinationPath.parent_path(), ec);
            if (ec) {
                return LINGLONG_ERR(
                  fmt::format("couldn't create directories {}", destinationPath.parent_path()),
                  ec);
            }

            std::filesystem::copy(entry.path(),
                                  destinationPath,
                                  std::filesystem::copy_options::copy_symlinks,
                                  ec);
            if (ec) {
                return LINGLONG_ERR(
                  fmt::format("couldn't copy symlink from {} to {}", entry.path(), destinationPath),
                  ec);
            }
        } else if (std::filesystem::is_directory(status)) {
            std::filesystem::create_directories(destinationPath, ec);
            if (ec) {
                return LINGLONG_ERR(fmt::format("couldn't create directory {}", destinationPath),
                                    ec);
            }
        } else {
            std::filesystem::create_directories(destinationPath.parent_path(), ec);
            if (ec) {
                return LINGLONG_ERR(
                  fmt::format("couldn't create directories {}", destinationPath.parent_path()),
                  ec);
            }

            std::filesystem::create_hard_link(entry.path(), destinationPath, ec);
            if (ec) {
                std::filesystem::copy(entry.path(),
                                      destinationPath,
                                      std::filesystem::copy_options::copy_symlinks,
                                      ec);
                if (ec) {
                    return LINGLONG_ERR(
                      fmt::format("couldn't copy from {} to {}", entry.path(), destinationPath),
                      ec);
                }
            }
        }

        iterator.increment(ec);
        if (ec) {
            return LINGLONG_ERR(fmt::format("couldn't iterate directory {}", source), ec);
        }
    }

    return LINGLONG_OK;
}

utils::error::Result<std::string> detail::generateExecEntry(
  const std::vector<std::string> &command, const std::filesystem::path &prefix) noexcept
{
    LINGLONG_TRACE("generate executable UAB entry");

    if (command.empty() || command.front().empty()) {
        return LINGLONG_ERR("package command is empty");
    }

    auto executable = std::filesystem::path{ command.front() }.lexically_normal();
    if (executable.empty() || executable == "." || executable == ".."
        || common::strings::starts_with(executable.string(), "../")) {
        return LINGLONG_ERR(fmt::format("invalid package command: {}", command.front()));
    }

    auto relativeExecutable = executable.lexically_relative(prefix.lexically_normal());
    const auto commandInPrefix = !relativeExecutable.empty() && *relativeExecutable.begin() != "..";

    std::string entry = "#!/bin/sh\n"
                        "set -eu\n"
                        ": \"${LINGLONG_UAB_APPROOT:?LINGLONG_UAB_APPROOT is not set}\"\n"
                        "cd \"$LINGLONG_UAB_APPROOT\"\n"
                        "exec ";
    if (executable.is_relative()) {
        entry +=
          "\"$LINGLONG_UAB_APPROOT/bin\"/" + common::strings::quoteBashArg(executable.string());
    } else if (commandInPrefix) {
        entry += "\"$LINGLONG_UAB_APPROOT\"";
        if (relativeExecutable != ".") {
            entry += "/" + common::strings::quoteBashArg(relativeExecutable.string());
        }
    } else {
        entry += common::strings::quoteBashArg(executable.string());
    }
    for (auto it = std::next(command.cbegin()); it != command.cend(); ++it) {
        entry += " " + common::strings::quoteBashArg(*it);
    }
    entry += " \"$@\"\n";

    return entry;
}

std::string detail::generateExecLoader() noexcept
{
    return "#!/bin/sh\n"
           "set -eu\n"
           ": \"${LINGLONG_UAB_APPROOT:?LINGLONG_UAB_APPROOT is not set}\"\n"
           "exec \"$LINGLONG_UAB_APPROOT/entry.sh\" \"$@\"\n";
}

utils::error::Result<void> detail::exportToFile(const std::filesystem::path &source,
                                                const std::filesystem::path &destination) noexcept
{
    LINGLONG_TRACE(fmt::format("export {} to {}", source, destination));

    // 0755: the UAB must be executable regardless of the filesystem it is exported to.
    constexpr mode_t exportedMode = S_IRWXU | S_IRGRP | S_IXGRP | S_IROTH | S_IXOTH;
    const auto destinationDir =
      destination.parent_path().empty() ? std::filesystem::path{ "." } : destination.parent_path();

    // Set the permissions before renaming so the destination is never visible with the wrong mode.
    // chmod() follows symlinks, so operate on the source instead of the final path.
    std::error_code ec;
    std::filesystem::permissions(source,
                                 static_cast<std::filesystem::perms>(exportedMode),
                                 std::filesystem::perm_options::replace,
                                 ec);
    if (ec && ec != std::errc::no_such_file_or_directory) {
        LogW("failed to set permissions on {}: {}", source, ec.message());
    }

    ec.clear();
    std::filesystem::rename(source, destination, ec);
    if (ec && ec != std::errc::cross_device_link) {
        return LINGLONG_ERR(fmt::format("failed to rename {} to {}", source, destination), ec);
    }

    if (ec == std::errc::cross_device_link) {
        // rename() cannot move a file to another filesystem (EXDEV), e.g. when the output is on
        // another partition, a tmpfs or a removable disk. Copy the file into the destination
        // directory under a temporary name and rename it there, so the destination never holds a
        // partial file.
        auto temporary = destinationDir / ("." + destination.filename().string() + ".tmp");

        // The temporary file must be created by this call. A leftover file from a previous run is
        // an error, and O_EXCL also prevents following a pre-existing symlink at this path.
        utils::fd::UniqueFd tempFd{
            ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, S_IRUSR | S_IWUSR)
        };
        if (!tempFd) {
            const int err = errno;
            if (err == EEXIST) {
                return LINGLONG_ERR(
                  fmt::format("failed to create temporary file {}: {}; remove the stale file if "
                              "no other export is running",
                              temporary,
                              common::error::errorString(err)),
                  std::error_code(err, std::generic_category()));
            }
            return LINGLONG_ERR(fmt::format("failed to create temporary file {}: {}",
                                            temporary,
                                            common::error::errorString(err)),
                                std::error_code(err, std::generic_category()));
        }

        // Remove the temporary file unless it has been renamed into place.
        bool exported = false;
        auto cleanupTemporary = utils::finally::finally([&temporary, &exported]() {
            if (exported) {
                return;
            }
            std::error_code removeEc;
            std::filesystem::remove(temporary, removeEc);
        });

        utils::fd::UniqueFd sourceFd{ ::open(source.c_str(), O_RDONLY | O_CLOEXEC) };
        if (!sourceFd) {
            const int err = errno;
            return LINGLONG_ERR(
              fmt::format("failed to open {}: {}", source, common::error::errorString(err)),
              std::error_code(err, std::generic_category()));
        }

        // Write through the descriptor returned by open() instead of reopening the temporary path.
        std::array<char, 64 * 1024> buffer{};
        for (;;) {
            const auto readSize = ::read(sourceFd.get(), buffer.data(), buffer.size());
            if (readSize < 0) {
                if (errno == EINTR) {
                    continue;
                }
                const int err = errno;
                return LINGLONG_ERR(
                  fmt::format("failed to read {}: {}", source, common::error::errorString(err)),
                  std::error_code(err, std::generic_category()));
            }
            if (readSize == 0) {
                break;
            }
            for (ssize_t written = 0; written < readSize;) {
                const auto writeSize =
                  ::write(tempFd.get(), buffer.data() + written, readSize - written);
                if (writeSize < 0) {
                    if (errno == EINTR) {
                        continue;
                    }
                    const int err = errno;
                    return LINGLONG_ERR(fmt::format("failed to write {}: {}",
                                                    temporary,
                                                    common::error::errorString(err)),
                                        std::error_code(err, std::generic_category()));
                }
                if (writeSize == 0) {
                    return LINGLONG_ERR(
                      fmt::format("failed to write {}: write returned zero bytes", temporary),
                      std::error_code(EIO, std::generic_category()));
                }
                written += writeSize;
            }
        }

        if (::fchmod(tempFd.get(), exportedMode) != 0) {
            LogW("failed to set permissions on {}: {}",
                 temporary,
                 common::error::errorString(errno));
        }

        if (::fsync(tempFd.get()) != 0) {
            LogW("failed to flush {}: {}", temporary, common::error::errorString(errno));
        }

        if (::close(tempFd.release()) != 0) {
            LogW("failed to close {}: {}", temporary, common::error::errorString(errno));
        }

        std::filesystem::rename(temporary, destination, ec);
        if (ec) {
            return LINGLONG_ERR(fmt::format("failed to rename {} to {}", temporary, destination),
                                ec);
        }
        exported = true;

        std::filesystem::remove(source, ec);
        if (ec) {
            LogW("failed to remove {} after exporting it to {}: {}",
                 source,
                 destination,
                 ec.message());
        }
    }

    // Persist the rename so the destination cannot disappear after a power loss.
    utils::fd::UniqueFd dirFd{ ::open(destinationDir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC) };
    if (!dirFd) {
        LogW("failed to open {} to flush it: {}",
             destinationDir,
             common::error::errorString(errno));
    } else if (::fsync(dirFd.get()) != 0) {
        LogW("failed to flush {}: {}", destinationDir, common::error::errorString(errno));
    }

    return LINGLONG_OK;
}

utils::error::Result<void>
detail::ensureExecEntry(const std::filesystem::path &entryPath,
                        const std::optional<std::vector<std::string>> &command,
                        const std::filesystem::path &prefix) noexcept
{
    LINGLONG_TRACE("ensure executable UAB entry");

    std::error_code ec;
    if (std::filesystem::exists(std::filesystem::symlink_status(entryPath, ec))) {
        const auto status = std::filesystem::status(entryPath, ec);
        if (ec) {
            return LINGLONG_ERR(fmt::format("failed to check {} status", entryPath), ec);
        }
        if (!std::filesystem::is_regular_file(status)) {
            return LINGLONG_ERR(fmt::format("{} is not a regular file", entryPath));
        }

        constexpr auto executablePermissions = std::filesystem::perms::owner_exec
          | std::filesystem::perms::group_exec | std::filesystem::perms::others_exec;
        if ((status.permissions() & executablePermissions) == std::filesystem::perms::none) {
            return LINGLONG_ERR(fmt::format("{} is not executable", entryPath));
        }
        return LINGLONG_OK;
    }
    if (ec && ec != std::errc::no_such_file_or_directory) {
        return LINGLONG_ERR(fmt::format("failed to check {}", entryPath), ec);
    }

    if (!command || command->empty()) {
        return LINGLONG_ERR("package command is required for executable bundle");
    }

    auto entry = generateExecEntry(*command, prefix);
    if (!entry) {
        return LINGLONG_ERR("failed to generate executable UAB entry", entry);
    }
    if (auto ret = utils::writeFile(entryPath, *entry); !ret) {
        return LINGLONG_ERR(fmt::format("failed to write {}", entryPath), ret);
    }

    std::filesystem::permissions(entryPath,
                                 std::filesystem::perms::owner_exec
                                   | std::filesystem::perms::group_exec
                                   | std::filesystem::perms::others_exec,
                                 std::filesystem::perm_options::add,
                                 ec);
    if (ec) {
        return LINGLONG_ERR(fmt::format("failed to set {} permissions", entryPath), ec);
    }

    return LINGLONG_OK;
}

UABPackager::UABPackager(std::filesystem::path workingDir)
{
    this->buildDir = std::move(workingDir);

    meta.version = api::types::v1::Version::The1;
    meta.uuid = QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
}

utils::error::Result<void> UABPackager::setIcon(std::filesystem::path newIcon) noexcept
{
    LINGLONG_TRACE("append icon to uab")

    std::error_code ec;
    auto status = std::filesystem::status(newIcon, ec);
    if (ec) {
        return LINGLONG_ERR(fmt::format("failed to check icon file status {}", newIcon.string()),
                            ec);
    }

    if (!std::filesystem::is_regular_file(status)) {
        return LINGLONG_ERR("icon isn't a file");
    }

    icon = std::move(newIcon);
    return LINGLONG_OK;
}

utils::error::Result<void> UABPackager::appendLayer(LayerDir layer) noexcept
{
    LINGLONG_TRACE("append layer to uab")

    if (!layer.valid()) {
        return LINGLONG_ERR(fmt::format("invalid layer directory {}", layer.path()));
    }

    layers.push_back(std::move(layer));
    return LINGLONG_OK;
}

utils::error::Result<void> UABPackager::pack(const std::filesystem::path &uabFilePath,
                                             UABPackagerMode mode) noexcept
{
    LINGLONG_TRACE("package uab")

    auto uabHeader = !defaultHeader.empty()
      ? defaultHeader
      : std::filesystem::path{ LINGLONG_UAB_DATA_LOCATION } / "uab-header";
    std::error_code ec;
    if (!std::filesystem::exists(uabHeader, ec)) {
        return LINGLONG_ERR(fmt::format("uab-header {} is missing", uabHeader), ec);
    }

    auto uabApp = buildDir / ".exported.uab";
    if (!std::filesystem::copy_file(uabHeader,
                                    uabApp,
                                    std::filesystem::copy_options::overwrite_existing,
                                    ec)) {
        return LINGLONG_ERR(
          fmt::format("couldn't copy uab header from {} to {}", uabHeader, uabApp),
          ec);
    }

    auto uab = ElfHandler::create(uabApp);
    if (!uab) {
        return LINGLONG_ERR(uab);
    }
    this->uab = std::move(uab).value();

    if (icon) {
        if (auto ret = packIcon(); !ret) {
            return ret;
        }
    }

    if (auto ret = packBundle(mode); !ret) {
        return ret;
    }

    if (auto ret = packMetaInfo(); !ret) {
        return ret;
    }

    if (auto ret = detail::exportToFile(uabApp, uabFilePath); !ret) {
        return LINGLONG_ERR(fmt::format("export uab from {} to {} failed", uabApp, uabFilePath),
                            ret);
    }

    return LINGLONG_OK;
}

utils::error::Result<void> UABPackager::packIcon() noexcept
{
    LINGLONG_TRACE("add icon to uab")

    std::string iconSection{ "linglong.icon" };
    if (auto ret = this->uab->addSection(iconSection, icon.value()); !ret) {
        return LINGLONG_ERR(ret);
    }

    this->meta.sections.icon = iconSection;

    return LINGLONG_OK;
}

utils::error::Result<void>
UABPackager::prepareExecutableBundle(const std::filesystem::path &bundleDir) noexcept
{
    LINGLONG_TRACE("prepare executable bundle")

    this->meta.onlyApp = true;
    auto ret = prepareDistributedBundle(bundleDir);
    if (!ret) {
        return LINGLONG_ERR(ret);
    }

    std::error_code ec;
    auto destLoader = bundleDir / "loader";
    if (!this->loader.empty()) {
        if (!std::filesystem::copy_file(this->loader, destLoader, ec)) {
            return LINGLONG_ERR(
              fmt::format("couldn't copy loader {} to {}", this->loader, destLoader),
              ec);
        }
    } else {
        const auto app =
          std::find_if(this->meta.layers.cbegin(), this->meta.layers.cend(), [](const auto &layer) {
              return layer.info.kind == "app";
          });
        if (app == this->meta.layers.cend()) {
            return LINGLONG_ERR("app layer is required for executable bundle");
        }
        const auto entryPath = bundleDir / "layers" / app->info.id / app->info.packageInfoV2Module
          / "files" / "entry.sh";
        if (auto entryRet = detail::ensureExecEntry(entryPath,
                                                    app->info.command,
                                                    std::filesystem::path{ "/opt/apps" }
                                                      / app->info.id / "files");
            !entryRet) {
            return LINGLONG_ERR(entryRet);
        }

        if (auto writeRet = utils::writeFile(destLoader, detail::generateExecLoader()); !writeRet) {
            return LINGLONG_ERR(fmt::format("failed to write {}", destLoader), writeRet);
        }
    }

    std::filesystem::permissions(destLoader,
                                 std::filesystem::perms::owner_exec
                                   | std::filesystem::perms::group_exec
                                   | std::filesystem::perms::others_exec,
                                 std::filesystem::perm_options::add,
                                 ec);
    if (ec) {
        return LINGLONG_ERR(fmt::format("failed to set {} permissions", destLoader), ec);
    }

    return LINGLONG_OK;
}

utils::error::Result<void>
UABPackager::prepareDistributedBundle(const std::filesystem::path &bundleDir) noexcept
{
    LINGLONG_TRACE("prepare distributed bundle")

    // export layers
    auto layersDir = bundleDir / "layers";
    std::error_code ec;
    std::filesystem::create_directories(layersDir, ec);
    if (ec) {
        return LINGLONG_ERR(fmt::format("couldn't create directory {}", layersDir.string()), ec);
    }

    for (const auto &layer : std::as_const(this->layers)) {
        auto info = layer.info();
        if (!info) {
            return LINGLONG_ERR(info);
        }

        LogI("info.id: {}, info.packageInfoV2Module: {}", info->id, info->packageInfoV2Module);
        auto layerPath = layer.path();
        auto modulePath = layersDir / info->id / info->packageInfoV2Module;
        auto ret = detail::copyDirectoryForDistributedBundle(layerPath, modulePath);
        if (!ret) {
            return LINGLONG_ERR("couldn't prepare distributed layer", ret);
        }

        // add layer info to meta
        this->meta.layers.emplace_back(
          linglong::api::types::v1::UabLayer{ .info = *info, .minified = false });
    }

    return LINGLONG_OK;
}

utils::error::Result<void> UABPackager::packBundle(UABPackagerMode mode) noexcept
{
    LINGLONG_TRACE("add layers to uab")

    auto bundleDir = buildDir / "bundle";
    std::error_code ec;
    // A leftover bundle directory from an interrupted export must neither fail this
    // export nor leak its stale content into the new bundle, so remove it first.
    // create_directories returns false without an error when the directory already
    // exists, therefore only the error code decides whether it failed.
    std::filesystem::remove_all(bundleDir, ec);
    if (ec) {
        return LINGLONG_ERR(fmt::format("couldn't clean up directory {}", bundleDir), ec);
    }
    std::filesystem::create_directories(bundleDir, ec);
    if (ec) {
        return LINGLONG_ERR(fmt::format("couldn't create directory {}", bundleDir), ec);
    }

    auto bundleFile = buildDir / "bundle.ef";
    if (std::filesystem::exists(bundleFile) && !std::filesystem::remove(bundleFile, ec)) {
        return LINGLONG_ERR(fmt::format("couldn't remove file {}", bundleFile));
    }

    auto ret = mode == UABPackagerMode::Distribution ? prepareDistributedBundle(bundleDir)
                                                     : prepareExecutableBundle(bundleDir);
    if (!ret) {
        return ret;
    }

    if (auto validation =
          validateCompressionOptions(this->bundleFormat, this->compressor, this->compressionLevel);
        !validation) {
        return LINGLONG_ERR(validation);
    }

    if (bundleCB) {
        ret = bundleCB(bundleFile, bundleDir);
        if (!ret) {
            return LINGLONG_ERR("bundle error", ret);
        }
    } else if (bundleFormat == api::types::v1::BundleFormat::Erofs) {
        // https://github.com/erofs/erofs-utils/blob/b526c0d7da46b14f1328594cf1d1b2401770f59b/README#L171-L183
        auto erofsCompressor = compressor;
        if (this->compressionLevel) {
            erofsCompressor += fmt::format(",level={}", *this->compressionLevel);
        }
        if (auto ret = utils::Cmd("mkfs.erofs")
                         .exec({ "-z" + erofsCompressor,
                                 "-Efragments,dedupe,ztailpacking",
                                 "-C1048576",
                                 "-b4096", // force 4096 block size, default is page size
                                 bundleFile,
                                 bundleDir });
            !ret) {
            return LINGLONG_ERR(ret);
        }
    } else if (bundleFormat == api::types::v1::BundleFormat::Squashfs) {
        std::vector<std::string> args{
            bundleDir.string(),
            bundleFile.string(),
            "-noappend",
            "-no-progress",
            "-b",
            "1M",
            "-comp",
            compressor,
        };
        if (this->compressionLevel) {
            args.emplace_back("-Xcompression-level");
            args.emplace_back(std::to_string(*this->compressionLevel));
        }
        if (auto ret = utils::Cmd("mksquashfs").exec(args); !ret) {
            return LINGLONG_ERR(ret);
        }
    } else {
        return LINGLONG_ERR("unsupported bundle format");
    }

    // calculate digest
    QFile bundle{ QString::fromStdString(bundleFile.string()) };
    if (!bundle.open(QIODevice::ReadOnly | QIODevice::ExistingOnly)) {
        return LINGLONG_ERR(fmt::format("failed to open bundle file {}", bundleFile));
    }

    QCryptographicHash cryptor{ QCryptographicHash::Sha256 };
    if (!cryptor.addData(&bundle)) {
        return LINGLONG_ERR(fmt::format("failed to calculate digest from {}: {}",
                                        bundleFile,
                                        bundle.errorString().toStdString()));
    }
    this->meta.digest = cryptor.result().toHex().toStdString();
    const auto *bundleSection = "linglong.bundle";
    if (auto ret = this->uab->addSection(bundleSection, bundleFile); !ret) {
        return LINGLONG_ERR(ret);
    }
    this->meta.sections.bundle = bundleSection;
    this->meta.sections.bundleFormat = this->bundleFormat;

    return LINGLONG_OK;
}

utils::error::Result<void> UABPackager::packMetaInfo() noexcept
{
    LINGLONG_TRACE("add metaInfo to uab")

    auto metaFilePath = buildDir / "metaInfo.json";
    if (auto ret = utils::writeFile(metaFilePath, nlohmann::json(meta).dump()); !ret) {
        return LINGLONG_ERR(fmt::format("failed to write meta file {}", metaFilePath), ret);
    }

    const auto *metaSection = "linglong.meta";
    if (auto ret = this->uab->addSection(metaSection, metaFilePath); !ret) {
        return LINGLONG_ERR(ret);
    }

    QFile metaFile{ QString::fromStdString(metaFilePath.string()) };
    if (!metaFile.open(QIODevice::ReadOnly | QIODevice::ExistingOnly)) {
        return LINGLONG_ERR(fmt::format("failed to open meta file {}", metaFilePath));
    }
    QCryptographicHash cryptor{ QCryptographicHash::Sha256 };
    if (!cryptor.addData(&metaFile)) {
        return LINGLONG_ERR(fmt::format("failed to calculate digest from {}: {}",
                                        metaFilePath,
                                        metaFile.errorString().toStdString()));
    }
    const auto metaDigest = cryptor.result().toHex().toStdString();

    const auto signatureSection = std::string{ common::uab::signatureSection };
    if (auto ret = this->uab->writeSectionData(signatureSection,
                                               common::uab::digestOffset,
                                               metaDigest.data(),
                                               metaDigest.size());
        !ret) {
        return LINGLONG_ERR(
          fmt::format("failed to write digest for section {}", common::uab::metaSection),
          ret);
    }

    return LINGLONG_OK;
}

void UABPackager::setLoader(std::filesystem::path loader) noexcept
{
    this->loader = std::move(loader);
}

void UABPackager::setCompressor(std::string compressor) noexcept
{
    this->compressor = std::move(compressor);
}

void UABPackager::setCompressionLevel(std::optional<int> level) noexcept
{
    this->compressionLevel = level;
}

void UABPackager::setBundleFormat(api::types::v1::BundleFormat format) noexcept
{
    this->bundleFormat = format;
}

void UABPackager::setDefaultHeader(std::filesystem::path header) noexcept
{
    this->defaultHeader = std::move(header);
}

void UABPackager::setBundleCB(
  std::function<utils::error::Result<void>(const std::filesystem::path &,
                                           const std::filesystem::path &)> bundleCB) noexcept
{
    this->bundleCB = std::move(bundleCB);
}

} // namespace linglong::package
