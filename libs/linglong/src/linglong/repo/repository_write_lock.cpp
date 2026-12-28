// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "repository_write_lock.h"

#include <map>

namespace linglong::repo {
namespace {
std::mutex registryMutex;
pid_t registryPid = ::getpid();
std::map<std::filesystem::path, std::weak_ptr<std::mutex>> registry;

std::shared_ptr<std::mutex> mutexFor(const std::filesystem::path &root)
{
    std::lock_guard<std::mutex> guard(registryMutex);
    if (registryPid != ::getpid()) {
        registry.clear();
        registryPid = ::getpid();
    }
    for (auto it = registry.begin(); it != registry.end();) {
        if (it->second.expired()) {
            it = registry.erase(it);
        } else {
            ++it;
        }
    }
    auto &entry = registry[root];
    auto mutex = entry.lock();
    if (!mutex) {
        mutex = std::make_shared<std::mutex>();
        entry = mutex;
    }
    return mutex;
}
} // namespace

RepositoryWriteLock::RepositoryWriteLock(const std::filesystem::path &root)
    : thread(std::this_thread::get_id())
    , pid(::getpid())
{
    std::error_code ec;
    auto canonicalRoot = std::filesystem::canonical(root, ec);
    if (ec) {
        return;
    }
    this->root = std::move(canonicalRoot);
    mutex = mutexFor(this->root);
    guard = std::unique_lock<std::mutex>(*mutex);

    auto file = utils::filelock::FileLock::create(this->root / ".database.lock",
                                                  utils::filelock::LockType::Write);
    if (!file) {
        return;
    }
    auto locked = file->lock(utils::filelock::LockType::Write);
    if (!locked) {
        return;
    }
    this->file.emplace(std::move(*file));
}

RepositoryWriteLock::~RepositoryWriteLock() = default;

RepositoryWriteLock::operator bool() const noexcept
{
    return pid == ::getpid() && thread == std::this_thread::get_id() && file && file->isLocked();
}

bool RepositoryWriteLock::owns(const std::filesystem::path &root) const noexcept
{
    if (!*this) {
        return false;
    }
    std::error_code ec;
    const auto canonicalRoot = std::filesystem::canonical(root, ec);
    return !ec && canonicalRoot == this->root;
}

} // namespace linglong::repo
