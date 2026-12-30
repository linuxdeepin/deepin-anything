// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "indextask.h"

#include "progressnotifier.h"
#include "utils/systemdcpuutils.h"
#include "utils/textindexconfig.h"

#include <LuceneException.h>

#include <QDebug>
#include <QThread>
#include <QCoreApplication>
#include "utils/loggerrules.h"

ANYTHING_INDEX_USE_NAMESPACE
using namespace Lucene;

IndexTask::IndexTask(Type type, const QString &path, TaskHandler handler, QObject *parent)
    : QObject(parent), m_type(type), m_path(path), m_handler(handler)
{
    qCInfo(logIndex) << "[IndexTask] Created new task - type:" << static_cast<int>(type) << "path:" << path;

    // 连接进度通知
    connect(ProgressNotifier::instance(), &ProgressNotifier::progressChanged,
            this, &IndexTask::onProgressChanged);
}

IndexTask::~IndexTask()
{
    qCDebug(logIndex) << "[IndexTask] Destroying task for path:" << m_path;
    disconnect(ProgressNotifier::instance(), &ProgressNotifier::progressChanged,
               this, &IndexTask::onProgressChanged);
}

void IndexTask::onProgressChanged(qint64 count, qint64 total)
{
    if (m_state.isRunning()) {
        // 避免在高频进度更新中打印过多日志，只在特定条件下打印
        static qint64 lastLoggedCount = 0;
        if (count == 0 || total == 0 || count == total || (count - lastLoggedCount) >= 1000) {
            qCDebug(logIndex) << "[IndexTask::onProgressChanged] Task progress - type:" << static_cast<int>(m_type)
                      << "processed:" << count << "total:" << total;
            lastLoggedCount = count;
        }
        emit progressChanged(m_type, count, total);
    }
}

void IndexTask::applyResourcePolicy()
{
    switch (m_grade) {
    case Grade::Light:
    case Grade::Medium:
    case Grade::Heavy: {
        int limit = TextIndexConfig::instance().cpuUsageLimitPercent();
        qCDebug(logIndex) << "[IndexTask::applyResourcePolicy] Acquiring CPU quota:" << limit
                  << "% for grade:" << static_cast<int>(m_grade) << "service:" << Defines::kIndexSystemdUnitName;
        SystemdCpuUtils::acquireCpuQuota(Defines::kIndexSystemdUnitName, limit);
        break;
    }
    case Grade::Manual: {
        qCInfo(logIndex) << "[IndexTask::applyResourcePolicy] Manual grade - resetting CPU quota for service:" << Defines::kIndexSystemdUnitName;
        SystemdCpuUtils::manualTaskCpuQuota(Defines::kIndexSystemdUnitName);
        break;
    }
    default:
        qCWarning(logIndex) << "[IndexTask::applyResourcePolicy] Unknown grade:" << static_cast<int>(m_grade);
        break;
    }
}

void IndexTask::releaseResourcePolicy()
{
    switch (m_grade) {
    case Grade::Light:
    case Grade::Medium:
    case Grade::Heavy:
        qCDebug(logIndex) << "[IndexTask::releaseResourcePolicy] Releasing CPU quota for grade:" << static_cast<int>(m_grade);
        SystemdCpuUtils::releaseCpuQuota(Defines::kIndexSystemdUnitName);
        break;
    case Grade::Manual:
        qCDebug(logIndex) << "[IndexTask::releaseResourcePolicy] Manual grade - resetting CPU quota";
        SystemdCpuUtils::manualTaskCpuQuota(Defines::kIndexSystemdUnitName);
        break;
    default:
        break;
    }
}

void IndexTask::start()
{
    if (m_state.isRunning()) {
        qCWarning(logIndex) << "[IndexTask::start] Task already running, ignoring start request - path:" << m_path;
        return;
    }

    qCInfo(logIndex) << "[IndexTask::start] Starting task - type:" << static_cast<int>(m_type)
             << "path:" << m_path;

    m_state.start();
    m_status = Status::Running;

    Q_ASSERT(QThread::currentThread() != QCoreApplication::instance()->thread());
    qCDebug(logIndex) << "[IndexTask::start] Task executing in worker thread:" << QThread::currentThread()
              << "main thread:" << QCoreApplication::instance()->thread();

    doTask();
}

void IndexTask::stop()
{
    qCInfo(logIndex) << "[IndexTask::stop] Stopping task - type:" << static_cast<int>(m_type) << "path:" << m_path;
    m_state.stop();
}

void IndexTask::requestPause()
{
    qCInfo(logIndex) << "[IndexTask::requestPause] Requesting pause - type:" << static_cast<int>(m_type) << "path:" << m_path;
    m_state.requestPause();
}

bool IndexTask::isRunning() const
{
    return m_status == Status::Running;
}

QString IndexTask::taskPath() const
{
    return m_path;
}

IndexTask::Type IndexTask::taskType() const
{
    return m_type;
}

IndexTask::Status IndexTask::status() const
{
    return m_status;
}

IndexTask::Grade IndexTask::grade() const
{
    return m_grade;
}

void IndexTask::setGrade(Grade grade)
{
    m_grade = grade;
    qCInfo(logIndex) << "[IndexTask::setGrade] Grade set to:" << static_cast<int>(grade) << "for path:" << m_path;
}

bool IndexTask::forceBypass() const
{
    return m_forceBypass;
}

void IndexTask::setForceBypass(bool bypass)
{
    m_forceBypass = bypass;
}

bool IndexTask::isIndexCorrupted() const
{
    return m_indexCorrupted;
}

void IndexTask::setIndexCorrupted(bool corrupted)
{
    if (m_indexCorrupted != corrupted) {
        qCWarning(logIndex) << "[IndexTask::setIndexCorrupted] Index corruption status changed to:" << corrupted
                    << "for path:" << m_path;
        m_indexCorrupted = corrupted;
    }
}

void IndexTask::doTask()
{
    qCInfo(logIndex) << "[IndexTask::doTask] Executing task handler - type:" << static_cast<int>(m_type)
             << "path:" << m_path << "grade:" << static_cast<int>(m_grade);

    HandlerResult result { false, false };
    bool resourcePolicyApplied = false;

    if (m_handler) {
        try {
            setIndexCorrupted(false);
            m_state.clearPauseRequest();
            applyResourcePolicy();
            resourcePolicyApplied = true;

            qCDebug(logIndex) << "[IndexTask::doTask] Invoking task handler for path:" << m_path;
            result = m_handler(m_path, m_state);

            if (m_state.isPauseRequested() && !result.success) {
                result.paused = true;
                qCInfo(logIndex) << "[IndexTask::doTask] Task paused by request - path:" << m_path;
            } else if (result.fatal) {
                qCCritical(logIndex) << "[IndexTask::doTask] Task handler reported fatal error - path:" << m_path;
                setIndexCorrupted(true);
            } else if (!result.success) {
                qCWarning(logIndex) << "[IndexTask::doTask] Task handler failed - path:" << m_path;
            } else {
                qCDebug(logIndex) << "[IndexTask::doTask] Task handler completed successfully - path:" << m_path;
            }
        } catch (const LuceneException &e) {
            qCCritical(logIndex) << "[IndexTask::doTask] Lucene exception caught, index corrupted - path:" << m_path
                         << "error:" << QString::fromStdWString(e.getError());
            setIndexCorrupted(true);
            result.success = false;
        } catch (const std::exception &e) {
            qCCritical(logIndex) << "[IndexTask::doTask] Standard exception caught - path:" << m_path
                         << "error:" << e.what();
            result.success = false;
        } catch (...) {
            qCCritical(logIndex) << "[IndexTask::doTask] Unknown exception caught - path:" << m_path;
            result.success = false;
        }
    } else {
        qCCritical(logIndex) << "[IndexTask::doTask] No task handler provided - path:" << m_path;
    }

    if (resourcePolicyApplied) {
        releaseResourcePolicy();
    }

    if (result.paused) {
        m_status = Status::Paused;
        emit paused(m_type, result);
    } else {
        m_state.stop();
        m_status = result.success ? Status::Finished : Status::Failed;

        if (result.success) {
            qCDebug(logIndex) << "[IndexTask::doTask] Task completed successfully - type:" << static_cast<int>(m_type)
                      << "path:" << m_path;
        } else {
            qCWarning(logIndex) << "[IndexTask::doTask] Task failed - type:" << static_cast<int>(m_type)
                        << "path:" << m_path << "corrupted:" << m_indexCorrupted;
        }

        emit finished(m_type, result);
    }
}
