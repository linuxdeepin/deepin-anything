// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef TASKMANAGER_H
#define TASKMANAGER_H

#include "index_global.h"
#include "core/indexcontext.h"
#include "indextask.h"
#include "backlogtracker.h"

#include <QObject>
#include <QThread>
#include <QQueue>
#include <QHash>
#include <QTimer>

ANYTHING_INDEX_BEGIN_NAMESPACE

class EnvDetector;
struct EnvState;

// 任务队列项
struct TaskQueueItem
{
    IndexTask::Type type;
    IndexTask::Grade grade { IndexTask::Grade::None };   // 任务分级
    QString path;
    QStringList pathList;   // 当传入多个路径时使用
    QStringList fileList;   // 仅在文件列表类型任务中使用
    QStringList remainingFiles;   // 暂停任务的剩余文件列表
    QHash<QString, QString> movedFiles;   // 仅在移动任务中使用 (fromPath -> toPath)
    bool forceBypass { false };   // 手动绕过环境门槛
    // 内部恢复类 Update 跳过 cleanupIndexs（见 UpdateIndexHandler 注释）；
    // 用户经 DBus 触发的更新保持 false。
    bool skipStaleCleanup { false };
};

class TaskManager : public QObject
{
    Q_OBJECT
public:
    explicit TaskManager(const IndexContext *context, QObject *parent = nullptr);
    TaskManager(const IndexContext *context, BacklogTracker *backlogTracker, QObject *parent);
    ~TaskManager();

    bool startTask(IndexTask::Type type, const QStringList &pathList,
                   IndexTask::Grade grade = IndexTask::Grade::None, bool forceBypass = false,
                   bool skipStaleCleanup = false);
    bool startTask(IndexTask::Type type, const QString &path);

    bool startFileListTask(IndexTask::Type type, const QStringList &fileList);

    bool startFileMoveTask(const QHash<QString, QString> &movedFiles);

    bool hasRunningTask() const;
    bool hasQueuedTasks() const;
    void stopCurrentTask();

    // Attempt to complete all pending tasks within a bounded timeout.
    // Uses a drain loop: wait for the running task via
    // workerThread.quit()+wait() (no QEventLoop, no re-entrancy), then
    // call schedule() to start the next queued task, repeating until the
    // queue is empty or the timeout expires.  Returns true if all tasks
    // completed and the queue is empty, false on timeout, when the backlog
    // exceeds the flush threshold, or when no task can be started.
    bool flushPendingTasks(int timeoutMs);

    std::optional<IndexTask::Type> currentTaskType() const;
    std::optional<QString> currentTaskPath() const;
    std::optional<IndexTask::Grade> currentTaskGrade() const;
    std::optional<IndexTask::Grade> currentOrQueuedGrade() const;
    QString currentIndexStatus() const;

    static QString gradeToString(IndexTask::Grade grade);

    // Recovery state management - used to prevent incremental tasks from
    // clearing Dirty state before recovery task completes
    void setRecoveryPending(bool pending);
    bool isRecoveryPending() const;

public Q_SLOTS:
    void onEnabledChanged(bool enabled);

Q_SIGNALS:
    void taskFinished(const QString &type, const QString &path, bool success);
    void taskProgressChanged(const QString &type, const QString &path, qint64 count, qint64 total);
    void startTaskInThread();
    void indexStatusChanged(const QString &state, const QString &grade);

private Q_SLOTS:
    void onTaskProgress(IndexTask::Type type, qint64 count, qint64 total);
    void onTaskFinished(IndexTask::Type type, ANYTHING_INDEX_NAMESPACE::HandlerResult result);
    void onTaskPaused(IndexTask::Type type, ANYTHING_INDEX_NAMESPACE::HandlerResult result);
    void onEnvStateChanged(const EnvState &env);

private:
    void cleanupTask();
    void schedule();
    bool canRun(IndexTask::Grade grade, bool forceBypass, const EnvState &env) const;
    bool isIndexDatabaseReady() const;
    void pauseCurrentTask();
    void launchTask(IndexTask *task, IndexTask::Grade grade, bool forceBypass = false,
                    qint64 initialIncrementalPending = 0);
    bool tryEnqueueIfBlocked(IndexTask::Grade grade, bool forceBypass, const TaskQueueItem &item);
    void startQueuedTask(const TaskQueueItem &item);
    TaskHandler getTaskHandler(IndexTask::Type type, bool skipStaleCleanup = false);
    bool isFullScanTask(IndexTask::Type type) const;
    bool enqueueCompensationTask(const QStringList &paths);
    QStringList applyDirectoryMovePlans(const QHash<QString, QString> &movedFiles);
    void removeDuplicateFullScanTasks(IndexTask::Type type, const QStringList &pathList);
    qint64 queuedIncrementalCount() const;
    void updateBacklogState();
    void recordIngestedFiles(qint64 count);
    // 任务边界处的条件式堆回收（见实现处注释）
    void maybeTrimHeap();

    // Task grading
    IndexTask::Grade gradeFileListTask(const QStringList &fileList) const;
    IndexTask::Grade gradeUpdateTask() const;

    // onTaskFinished sub-routines
    bool handleCorruptedIndex(IndexTask::Type type, const HandlerResult &result, const QString &taskPath, bool forceBypass = false);
    void handleRootPathFailure(bool success, bool interrupted, const QString &taskPath);
    void updateIndexStatusOnSuccess(IndexTask::Type type, const HandlerResult &result);
    void finalizeIndexState(IndexTask::Type type, const HandlerResult &result);

    static QString typeToString(IndexTask::Type type);
    static int gradePriority(IndexTask::Grade grade);

    const IndexContext *m_context { nullptr };
    BacklogTracker *m_backlogTracker { nullptr };
    QThread workerThread;
    IndexTask *currentTask { nullptr };

    // 保存待执行的任务信息
    QQueue<TaskQueueItem> taskQueue;

    // Recovery pending flag - set at service startup if Dirty state detected
    // Prevents incremental tasks from clearing Dirty state before recovery completes
    bool m_recoveryPending { false };
    bool m_lastTaskFailed { false };
    qint64 m_currentIncrementalPending { 0 };

    // 突发体量跟踪：自上次事件静默以来经 collector 累计进入 task 层的文件数。
    // update() 只见 task 层瞬时排队量——1s 收集窗口把大突发预分批成小任务，
    // filename 任务处理快、波间排空，瞬时积压始终到不了降级阈值；累计口径
    // 才能反映"解压/拷贝大量文件"的突发体量。
    // m_burstRecheckTimer：burst 静默期内 task 层排空后没有任何任务事件会
    // 再触发评估，靠它在静默期满后补一次评估以清除 backlogExceeded。
    qint64 m_burstFiles { 0 };
    qint64 m_lastIngestMsecs { 0 };
    QTimer *m_burstRecheckTimer { nullptr };

    // 上次堆回收时刻（毫秒），用于限制 trim 频率
    qint64 m_lastTrimMsecs { 0 };
};

ANYTHING_INDEX_END_NAMESPACE
#endif   // TASKMANAGER_H
