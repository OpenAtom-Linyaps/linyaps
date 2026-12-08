// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#pragma once

#include <QMetaObject>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

namespace linglong::service {

class PackageTask;
class Task;

// Samples one task's traffic and displays its aggregate completion, independent of requests.
class DataMonitor
{
public:
    // range is the number of retained sampling intervals; interval is in seconds.
    // Values below one are treated as one.
    DataMonitor(PackageTask &task,
                std::function<std::string()> messageProvider,
                int range = 5,
                int interval = 1);
    DataMonitor(PackageTask &dataTask,
                Task &progressTask,
                std::function<std::string()> messageProvider,
                int range = 5,
                int interval = 1);
    ~DataMonitor();

    // Producers must finish reporting before stop(); stopping joins the sampling thread.
    void stop();
    double getCurrentSpeed() const noexcept;
    std::string getHumanSpeed() const;

private:
    void startSampling();
    void monitorLoop();
    void updateProgress(uint64_t totalBytes, uint64_t completedBytes);

    using Clock = std::chrono::steady_clock;
    Task &m_task;
    std::function<std::string()> m_messageProvider;
    const std::size_t m_range;
    const std::chrono::seconds m_interval;
    QMetaObject::Connection m_arrivedConnection;
    QMetaObject::Connection m_progressConnection;
    std::mutex m_mutex;
    std::condition_variable m_changed;
    std::thread m_sampler;
    std::deque<std::pair<Clock::time_point, uint64_t>> m_samples;
    uint64_t m_receivedBytes{ 0 };
    std::atomic<double> m_speed{ 0 };
    bool m_stopping{ false };
};

} // namespace linglong::service
