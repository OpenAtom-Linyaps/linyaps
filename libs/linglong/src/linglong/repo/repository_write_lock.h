// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#pragma once

#include "linglong/utils/filelock.h"

#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

#include <sys/types.h>

namespace linglong::repo {

// Thread-bound, non-recursive write lock for one repository.
// Internal operations must reuse the caller's lock instead of acquiring another one.
class RepositoryWriteLock
{
public:
    explicit RepositoryWriteLock(const std::filesystem::path &root);
    ~RepositoryWriteLock();
    RepositoryWriteLock(const RepositoryWriteLock &) = delete;
    RepositoryWriteLock &operator=(const RepositoryWriteLock &) = delete;
    RepositoryWriteLock(RepositoryWriteLock &&) = delete;
    RepositoryWriteLock &operator=(RepositoryWriteLock &&) = delete;

    explicit operator bool() const noexcept;
    [[nodiscard]] bool owns(const std::filesystem::path &root) const noexcept;

private:
    std::filesystem::path root;
    std::shared_ptr<std::mutex> mutex;
    std::unique_lock<std::mutex> guard;
    // Release the file lock before allowing the next thread to acquire the mutex.
    std::optional<utils::filelock::FileLock> file;
    std::thread::id thread;
    pid_t pid{ -1 };
};

} // namespace linglong::repo
