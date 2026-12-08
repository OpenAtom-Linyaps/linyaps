// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "data_monitor.h"

#include "linglong/package_manager/package_task.h"

#include <fmt/format.h>

#include <algorithm>
#include <utility>

namespace linglong::service {

DataMonitor::DataMonitor(PackageTask &task,
                         std::function<std::string()> messageProvider,
                         int range,
                         int interval)
    : DataMonitor(task, task, std::move(messageProvider), range, interval)
{
}

DataMonitor::DataMonitor(PackageTask &dataTask,
                         Task &progressTask,
                         std::function<std::string()> messageProvider,
                         int range,
                         int interval)
    : m_task(progressTask)
    , m_messageProvider(std::move(messageProvider))
    , m_range(std::max(1, range))
    , m_interval(std::max(1, interval))
{
    m_arrivedConnection =
      QObject::connect(&dataTask, &PackageTask::DataArrived, [this](qulonglong bytes) {
          std::lock_guard lock(m_mutex);
          if (m_stopping) {
              return;
          }

          m_receivedBytes += bytes;
          if (bytes > 0) {
              startSampling();
          }
      });
    m_progressConnection = QObject::connect(&dataTask,
                                            &PackageTask::DataProgressChanged,
                                            [this](qulonglong total, qulonglong completed) {
                                                updateProgress(total, completed);
                                            });
}

DataMonitor::~DataMonitor()
{
    stop();
}

void DataMonitor::startSampling()
{
    // Called with m_mutex held.
    if (!m_sampler.joinable()) {
        m_samples.emplace_back(Clock::now(), 0);
        m_sampler = std::thread(&DataMonitor::monitorLoop, this);
    }
}

void DataMonitor::updateProgress(uint64_t totalBytes, uint64_t completedBytes)
{
    if (totalBytes > 0) {
        m_task.updateProgress(std::min(99.0, 99.0 * completedBytes / totalBytes));
    }
}

void DataMonitor::monitorLoop()
{
    std::unique_lock lock(m_mutex);
    while (!m_changed.wait_for(lock, m_interval, [this] {
        return m_stopping;
    })) {
        const auto now = Clock::now();
        m_samples.emplace_back(now, m_receivedBytes);
        if (m_samples.size() > m_range + 1) {
            m_samples.pop_front();
        }
        const auto seconds = std::chrono::duration<double>(now - m_samples.front().first).count();
        m_speed.store((m_receivedBytes - m_samples.front().second) / seconds);
        lock.unlock();
        m_task.updateStateMessage(fmt::format("{} [{}]", m_messageProvider(), getHumanSpeed()));
        lock.lock();
    }
}

void DataMonitor::stop()
{
    QObject::disconnect(m_arrivedConnection);
    QObject::disconnect(m_progressConnection);
    {
        std::lock_guard lock(m_mutex);
        m_stopping = true;
    }
    m_changed.notify_all();
    if (m_sampler.joinable()) {
        m_sampler.join();
    }
    m_speed.store(0);
}

double DataMonitor::getCurrentSpeed() const noexcept
{
    return m_speed.load();
}

std::string DataMonitor::getHumanSpeed() const
{
    const char *units[] = { "B/s", "KB/s", "MB/s", "GB/s", "TB/s" };
    double speed = getCurrentSpeed();
    int unitIndex = 0;
    while (speed >= 1024.0 && unitIndex < 4) {
        speed /= 1024.0;
        ++unitIndex;
    }
    if (unitIndex == 0) {
        return fmt::format("{:.0f}{}", speed, units[unitIndex]);
    }
    return fmt::format("{:.2f}{}", speed, units[unitIndex]);
}

} // namespace linglong::service
