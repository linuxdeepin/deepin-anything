// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "filenameindexdbus.h"
#include "private/filenameindexdbus_p.h"
#include "utils/filetypemapper.h"
#include "utils/indexutility.h"
#include "utils/pinyinprocessor.h"

#include <QDir>
#include <QDBusConnection>
#include <QDebug>
#include <QFile>

#include <fcntl.h>
#include <unistd.h>
#include "utils/loggerrules.h"

ANYTHING_INDEX_USE_NAMESPACE

namespace {

// Sentinel file used to detect abnormal service exit (SIGKILL, crash, OOM).
// Created at startup, removed during normal cleanup(). If it still exists
// when the service starts, the previous run was killed without cleanup.
inline constexpr char kSentinelFileName[] = ".filename_index_running";

QString sentinelFilePath(const QString &indexDir)
{
    if (indexDir.isEmpty()) {
        return QString();
    }

    return indexDir + QLatin1Char('/') + QLatin1String(kSentinelFileName);
}

QStringList defaultPathsToProcess()
{
    const auto &configuredDirs = DFMSEARCH::Global::defaultIndexedDirectory();
    if (configuredDirs.isEmpty()) {
        return { QDir::homePath() };
    }

    return configuredDirs;
}

}   // namespace

void FileNameIndexDBusPrivate::initialize()
{
    runtime->fsEventController()->setupFSEventCollector();

    // 在主线程预热依赖 DConfig / 字典文件的单例：避免首次在 worker 线程构造时
    // 跨线程创建 DConfig（DConfig 内部走 DBus，跨线程亲和性风险）或读字典。
    PinyinProcessor::instance();
    FileTypeMapper::instance();

    // Mark silently-refresh-started so that the first SetEnabled(true) triggers
    // the silent index update path. Previously this was done via a separate
    // DBus "Init" method called by the daemon; now it is set at construction
    // time because the service process is always started fresh by the daemon.
    runtime->fsEventController()->setSilentlyRefreshStarted(true);

    // Sentinel file: detect abnormal exit from the previous run.
    // On normal shutdown cleanup() removes the sentinel. If it still exists
    // at startup, the previous process was killed without a chance to clean
    // up (SIGKILL, segfault, OOM) — mark state Dirty so handleSilentStart()
    // triggers a compensating full Update that covers all missed file changes.
    const QString indexDir = runtime->profile().indexDirectory();
    const QString sentinelPath = sentinelFilePath(indexDir);
    if (!sentinelPath.isEmpty() && QFile::exists(sentinelPath)) {
        qCWarning(logIndex) << "FileNameIndexDBus: Sentinel file found, previous exit was abnormal, marking state as dirty";
        runtime->stateStore().setIndexState(IndexUtility::IndexState::Dirty);
    }

    // Create (or recreate) the sentinel file for this run.
    // Use O_NOFOLLOW to avoid following symlinks that could truncate an
    // arbitrary file if an attacker pre-placed one in the index directory.
    if (!indexDir.isEmpty()) {
        QDir().mkpath(indexDir);
        const QByteArray pathBytes = QFile::encodeName(sentinelPath);
        int fd = ::open(pathBytes.constData(), O_CREAT | O_WRONLY | O_NOFOLLOW | O_TRUNC, 0644);
        if (fd >= 0) {
            ::close(fd);
        } else {
            qCWarning(logIndex) << "FileNameIndexDBus: Failed to create sentinel file:" << sentinelPath;
        }
    }

    // Check for dirty state at startup and set recovery pending flag
    // This must be done before any incremental task can complete and clear the Dirty state
    const IndexUtility::IndexState state = runtime->stateStore().getIndexState();
    if (state != IndexUtility::IndexState::Clean) {
        qCInfo(logIndex) << "FileNameIndexDBus: Dirty state detected at startup, setting recovery pending flag";
        runtime->taskManager()->setRecoveryPending(true);
    }
}

void FileNameIndexDBusPrivate::initConnect()
{
    QObject::connect(runtime->taskManager(), &TaskManager::taskFinished,
                     q, [this](const QString &type, const QString &path, bool success) {
                         emit q->TaskFinished(type, path, success);
                     });

    QObject::connect(runtime->taskManager(), &TaskManager::taskProgressChanged,
                     q, [this](const QString &type, const QString &path, qint64 count, qint64 total) {
                         emit q->TaskProgressChanged(type, path, count, total);
                     });

    QObject::connect(runtime->taskManager(), &TaskManager::indexStatusChanged,
                     q, [this](const QString &state, const QString &grade) {
                         emit q->IndexStatusChanged(state, grade);
                     });

    QObject::connect(runtime->fsEventController(), &FSEventController::requestProcessFileChanges,
                     q, &FileNameIndexDBus::ProcessFileChanges);
    QObject::connect(runtime->fsEventController(), &FSEventController::requestProcessFileMoves,
                     q, &FileNameIndexDBus::ProcessFileMoves);
    QObject::connect(runtime->fsEventController(), &FSEventController::monitoring,
                     q, [this](bool start) {
                         handleMonitoring(start);
                     });
    QObject::connect(runtime->fsEventController(), &FSEventController::requestSilentStart,
                     q, [this]() {
                         handleSilentStart();
                     });

    // Lost-event recovery: schedule a compensating full update when the
    // monitor reports dropped filesystem events (dispatcher disconnect /
    // event queue overflow).
    QObject::connect(runtime->fsEventController(), &FSEventController::requestEventsRecovery,
                     q, [this]() {
                         const QStringList pathsToProcess = defaultPathsToProcess();
                         if (pathsToProcess.isEmpty()) {
                             qCWarning(logIndex) << "FileNameIndexDBus: No configured paths available for events recovery";
                             return;
                         }

                         if (!q->IndexDatabaseExists()) {
                             qCInfo(logIndex) << "FileNameIndexDBus: Index database does not exist, starting create task for events recovery:" << pathsToProcess;
                             runtime->taskManager()->startTask(IndexTask::Type::Create, pathsToProcess);
                             return;
                         }

                         qCInfo(logIndex) << "FileNameIndexDBus: Starting update task for events recovery:" << pathsToProcess;
                         // 内部恢复：跳过全库清理（cleanupIndexs），见 UpdateIndexHandler 注释
                         runtime->taskManager()->startTask(IndexTask::Type::Update, pathsToProcess,
                                                           IndexTask::Grade::None, false, true);
                     });

    QObject::connect(IndexUtility::AnythingConfigWatcher::instance(), &IndexUtility::AnythingConfigWatcher::rebuildRequired,
                     q, [this](const QString &reason) {
                         qCInfo(logIndex) << "FileNameIndexDBus: ANYTHING config changed, marking rebuild required. reason:" << reason;
                         runtime->stateStore().setNeedsRebuild(true);
                     });
    QObject::connect(IndexUtility::DlnfsConfigWatcher::instance(), &IndexUtility::DlnfsConfigWatcher::rebuildRequired,
                     q, [this](const QString &reason) {
                         qCInfo(logIndex) << "FileNameIndexDBus: DLNFS config changed, marking rebuild required. reason:" << reason;
                         runtime->stateStore().setNeedsRebuild(true);
                     });
}

void FileNameIndexDBusPrivate::handleMonitoring(bool start)
{
    qCInfo(logIndex) << "FileNameIndexDBus: FS event monitoring state changed to:" << start;
    if (!start) {
        runtime->fsEventController()->stopFSMonitoring();
        return;
    }

    runtime->fsEventController()->startFSMonitoring();
}

void FileNameIndexDBusPrivate::handleSilentStart()
{
    static std::once_flag flag;
    std::call_once(flag, [this]() {
        const QStringList pathsToProcess = defaultPathsToProcess();
        if (pathsToProcess.isEmpty()) {
            qCWarning(logIndex) << "FileNameIndexDBus: No configured paths available for silent refresh";
            return;
        }

        if (!canSilentlyRefreshIndex(pathsToProcess.first())) {
            qCWarning(logIndex) << "FileNameIndexDBus: Unable to refresh index, task already running for:" << pathsToProcess.first();
            return;
        }

        if (!q->IndexDatabaseExists()) {
            qCInfo(logIndex) << "FileNameIndexDBus: Index database does not exist, starting create task for:" << pathsToProcess;
            runtime->taskManager()->startTask(IndexTask::Type::Create, pathsToProcess);
            return;
        }

        // Use recoveryPending flag which was set at startup if Dirty state was detected
        const bool needsRecovery = runtime->taskManager()->isRecoveryPending();
        const bool needsRebuild = runtime->stateStore().needsRebuild();

        if (needsRebuild) {
            qCInfo(logIndex) << "FileNameIndexDBus: Config changed, clearing needsRebuild flag";
            runtime->stateStore().setNeedsRebuild(false);
        }

        if (needsRebuild || needsRecovery) {
            qCInfo(logIndex) << "FileNameIndexDBus: Starting update task - needsRebuild:" << needsRebuild
                     << "needsRecovery:" << needsRecovery << "for:" << pathsToProcess;
            // 内部恢复（Dirty/needsRebuild）静默更新：跳过全库清理，见 UpdateIndexHandler 注释
            runtime->taskManager()->startTask(IndexTask::Type::Update, pathsToProcess,
                                              IndexTask::Grade::None, false, true);
            return;
        }

        qCInfo(logIndex) << "FileNameIndexDBus: Clean state and no config changes, skipping global update";
    });
}

bool FileNameIndexDBusPrivate::canSilentlyRefreshIndex(const QString &path) const
{
    if (auto taskTypeOpt = runtime->taskManager()->currentTaskType(); taskTypeOpt.has_value()) {
        if (auto taskPathOpt = runtime->taskManager()->currentTaskPath(); taskPathOpt.has_value()) {
            const auto &type = *taskTypeOpt;
            const auto &taskPath = *taskPathOpt;

            if ((type == IndexTask::Type::Create || type == IndexTask::Type::Update) && (taskPath == path)) {
                return false;
            }
        }
    }

    return true;
}

FileNameIndexDBus::FileNameIndexDBus(QObject *parent)
    : QObject(parent), QDBusContext(), d(new FileNameIndexDBusPrivate(this))
{
    QDBusConnection::RegisterOptions opts =
            QDBusConnection::ExportAllSlots | QDBusConnection::ExportAllSignals | QDBusConnection::ExportAllProperties;
    QDBusConnection::sessionBus().registerObject(Defines::kFileNameIndexDBusObjectPath, this, opts);
}

FileNameIndexDBus::~FileNameIndexDBus() { }

void FileNameIndexDBus::cleanup()
{
    d->runtime->fsEventController()->setEnabledNow(false);

    // Attempt to complete pending incremental tasks before giving up.
    // If the backlog is small enough (bounded by a hardcoded threshold),
    // let the worker finish within a bounded timeout instead of immediately
    // marking Dirty and forcing a full scan on next startup.
    // Extreme cases (hundreds of thousands of pending files) exceed the
    // threshold and skip straight to the Dirty fallback.
    const bool flushed = d->runtime->taskManager()->flushPendingTasks(5000);

    const bool hasUnfinishedWork = d->runtime->taskManager()->hasRunningTask()
            || d->runtime->taskManager()->hasQueuedTasks();
    if (!flushed && hasUnfinishedWork) {
        qCWarning(logIndex) << "FileNameIndexDBus: Service cleanup with unfinished indexing work, marking state as dirty";
        d->runtime->stateStore().setIndexState(IndexUtility::IndexState::Dirty);
    }

    StopCurrentTask();

    // Remove sentinel file on normal exit so the next startup knows
    // the previous shutdown was clean.
    const QString indexDir = d->runtime->profile().indexDirectory();
    const QString sentinelPath = sentinelFilePath(indexDir);
    if (!sentinelPath.isEmpty() && QFile::exists(sentinelPath) && !QFile::remove(sentinelPath)) {
        qCWarning(logIndex) << "FileNameIndexDBus: Failed to remove sentinel file:" << sentinelPath;
    }
}

bool FileNameIndexDBus::IsEnabled()
{
    return d->runtime->fsEventController()->isEnabled();
}

void FileNameIndexDBus::SetEnabled(bool enabled)
{
    // 持久化用户启停意图：禁用即索引失去维护契约（监控停止、任务停止、恢复
    // Update 不触发），数据源类判定（isFileNameIndexUsableAsDataSource）据
    // disabled 标志拒绝把冻结索引当数据源。仅在值变化时写盘；cleanup 内部的
    // setEnabledNow(false) 属正常关机路径，不经过此处，不会误标 disabled。
    if (d->runtime->stateStore().isDisabled() == enabled) {
        d->runtime->stateStore().setDisabled(!enabled);
    }

    d->runtime->fsEventController()->setEnabled(enabled);
}

bool FileNameIndexDBus::CreateIndexTask(const QStringList &paths, const QVariantMap &options)
{
    Q_UNUSED(options)
    return d->runtime->taskManager()->startTask(IndexTask::Type::Create, paths);
}

bool FileNameIndexDBus::UpdateIndexTask(const QStringList &paths, const QVariantMap &options)
{
    Q_UNUSED(options)
    return d->runtime->taskManager()->startTask(IndexTask::Type::Update, paths);
}

bool FileNameIndexDBus::StopCurrentTask()
{
    if (!d->runtime->taskManager()->hasRunningTask()) {
        return false;
    }

    d->runtime->taskManager()->stopCurrentTask();
    return true;
}

bool FileNameIndexDBus::HasRunningTask()
{
    return d->runtime->taskManager()->hasRunningTask();
}

bool FileNameIndexDBus::IndexDatabaseExists()
{
    if (!d->runtime->profile().isIndexAvailable()) {
        return false;
    }

    if (!d->runtime->stateStore().isCompatibleVersion()) {
        qCWarning(logIndex) << "FileNameIndexDBus: Index database exists but version is incompatible."
                    << "Current version:" << d->runtime->profile().runtimeIndexVersion()
                    << "Stored version:" << d->runtime->stateStore().getIndexVersion();
        return false;
    }

    if (d->runtime->stateStore().getLastUpdateTime().isEmpty()) {
        qCWarning(logIndex) << "FileNameIndexDBus: Last update time is empty, index may be corrupted";
        return false;
    }

    return true;
}

QString FileNameIndexDBus::GetLastUpdateTime()
{
    return d->runtime->stateStore().getLastUpdateTime();
}

bool FileNameIndexDBus::ProcessFileChanges(const QStringList &createdFiles,
                                      const QStringList &modifiedFiles,
                                      const QStringList &deletedFiles)
{
    bool tasksQueued = false;

    if (!deletedFiles.isEmpty()) {
        qCInfo(logIndex) << "FileNameIndexDBus: Processing" << deletedFiles.size() << "deleted files";
        tasksQueued = d->runtime->taskManager()->startFileListTask(IndexTask::Type::RemoveFileList, deletedFiles) || tasksQueued;
    }

    if (!createdFiles.isEmpty()) {
        qCInfo(logIndex) << "FileNameIndexDBus: Processing" << createdFiles.size() << "created files";
        tasksQueued = d->runtime->taskManager()->startFileListTask(IndexTask::Type::CreateFileList, createdFiles) || tasksQueued;
    }

    if (!modifiedFiles.isEmpty()) {
        qCInfo(logIndex) << "FileNameIndexDBus: Processing" << modifiedFiles.size() << "modified files";
        tasksQueued = d->runtime->taskManager()->startFileListTask(IndexTask::Type::UpdateFileList, modifiedFiles) || tasksQueued;
    }

    return tasksQueued;
}

bool FileNameIndexDBus::ProcessFileMoves(const QHash<QString, QString> &movedFiles)
{
    if (movedFiles.isEmpty()) {
        qCDebug(logIndex) << "FileNameIndexDBus: No file moves to process";
        return false;
    }

    qCInfo(logIndex) << "FileNameIndexDBus: Processing" << movedFiles.size() << "moved files";
    return d->runtime->taskManager()->startFileMoveTask(movedFiles);
}

QVariantMap FileNameIndexDBus::GetIndexStatus()
{
    QVariantMap status;
    auto *tm = d->runtime->taskManager();

    // Always delegate to TaskManager::currentIndexStatus() so the client
    // receives the specific waiting state (WaitingPower / WaitingPowerSave /
    // WaitingIdle / WaitingUpgrade / Failed / Running / Idle) rather than
    // the generic "Blocked"/"Idle" that bypasses environment checks.
    status["state"] = tm->currentIndexStatus();
    auto grade = tm->currentOrQueuedGrade();
    status["grade"] = grade.has_value() ? TaskManager::gradeToString(*grade) : QStringLiteral("none");

    return status;
}

bool FileNameIndexDBus::ForceUpdateIndex(const QStringList &paths, const QVariantMap &options)
{
    const bool manual = options.value("manual", true).toBool();
    qCInfo(logIndex) << "FileNameIndexDBus: Force update index requested for" << paths.size() << "paths"
             << "manual:" << manual;

    bool exists = IndexDatabaseExists();
    auto type = exists ? IndexTask::Type::Update : IndexTask::Type::Create;

    if (manual) {
        return d->runtime->taskManager()->startTask(type, paths, IndexTask::Grade::Manual, true);
    }
    return d->runtime->taskManager()->startTask(type, paths, IndexTask::Grade::None, true);
}
