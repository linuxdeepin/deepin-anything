// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "taskmanager.h"
#include "taskqueueutils.h"
#include "utils/indexutility.h"
#include "utils/textindexconfig.h"
#include "utils/threadscheduling.h"
#include "env/envdetector.h"

#include <QMetaType>
#include <QJsonDocument>
#include <QJsonObject>
#include <QFile>
#include <QDir>
#include <QDateTime>
#include <QFileInfo>
#include <QTimer>
#include <QElapsedTimer>
#include <QDebug>

#include <malloc.h>
#include <unistd.h>
#include "utils/loggerrules.h"

ANYTHING_INDEX_USE_NAMESPACE

namespace {
void registerMetaTypes()
{
    static bool registered = false;
    if (!registered) {
        qRegisterMetaType<IndexTask::Type>();
        qRegisterMetaType<IndexTask::Type>("IndexTask::Type");
        qRegisterMetaType<ANYTHING_INDEX_NAMESPACE::IndexTask::Type>();
        qRegisterMetaType<ANYTHING_INDEX_NAMESPACE::IndexTask::Type>("ANYTHING_INDEX_NAMESPACE::IndexTask::Type");
        qRegisterMetaType<HandlerResult>();
        registered = true;
        qCDebug(logIndex) << "[TaskManager] Meta types registered successfully";
    }
}

// 突发静默期：距最近一次事件摄入超过该时长即认为上一轮突发已结束，
// burst 累计清零。须大于 collector 的 1s 收集窗口，容忍波间抖动。
constexpr qint64 kBurstQuietMs = 5000;

// 堆回收阈值：只按"可回收空闲堆量"判断，不用固定静默期。本服务面对持续
// 增量事件（实测 30 分钟内约 240 次任务结束）与长事务（commit/merge 期间
// 没有进度信号）时，按"任务结束后 30 秒无新任务"起算的静默窗口几乎不出现，
// trim 会被无限顺延。改为任务边界处看 fordblks：阈值以下不做无谓 madvise，
// 以上则立即归还，覆盖高频小任务与突发大任务两种形态。
constexpr std::size_t kTrimFreeThresholdBytes = 32 * 1024 * 1024;
// 最小间隔：避免连续重任务在边界上反复 trim（每次都会丢弃温热页）
constexpr qint64 kTrimMinIntervalMs = 10000;

// 当前进程 RSS（kB）。仅用于 trim 前后的可观测性日志。
qint64 selfRssKb()
{
    QFile statm(QStringLiteral("/proc/self/statm"));
    if (!statm.open(QIODevice::ReadOnly))
        return -1;
    const QList<QByteArray> fields = statm.readAll().simplified().split(' ');
    if (fields.size() < 2)
        return -1;
    const qint64 pages = fields.at(1).toLongLong();
    return pages * (sysconf(_SC_PAGESIZE) / 1024);
}

struct HeapStats
{
    std::size_t freeBytes { 0 };
    std::size_t usedBytes { 0 };
};

// 进程所有 arena 的堆统计（mallinfo2 为 glibc 2.33+ 提供的非截断版本）
HeapStats heapStats()
{
#if defined(__GLIBC__) && __GLIBC_PREREQ(2, 33)
    const struct mallinfo2 info = mallinfo2();
#else
    const struct mallinfo info = mallinfo();
#endif
    return { static_cast<std::size_t>(info.fordblks), static_cast<std::size_t>(info.uordblks) };
}

TaskQueueItem createCompensationTaskItem(const QStringList &paths)
{
    TaskQueueItem item;
    item.type = IndexTask::Type::UpdateFileList;
    item.grade = IndexTask::Grade::Light;
    item.path = paths.isEmpty() ? QString() : paths.first();
    item.fileList = paths;
    return item;
}

}   // namespace

TaskManager::TaskManager(const IndexContext *context, QObject *parent)
    : TaskManager(context, nullptr, parent)
{
}

TaskManager::TaskManager(const IndexContext *context, BacklogTracker *backlogTracker, QObject *parent)
    : QObject(parent),
      m_context(context),
      m_backlogTracker(backlogTracker)
{
    qCInfo(logIndex) << "[TaskManager] Initializing TaskManager instance";
    registerMetaTypes();

    // 索引任务属于可让位的后台负载：worker 线程标记为 SCHED_IDLE，
    // 任务运行期间把 CPU 让给普通线程（含 VfsMonitor 读线程），仅当系统
    // 空闲时推进。workerThread 可能随任务启停重建，started() 每次都会触发，
    // 重复设置无副作用；无特权要求，失败仅记录（不影响任务执行）。
    connect(&workerThread, &QThread::started, &workerThread, []() {
        QString err;
        if (!ThreadScheduling::setSelfSchedulerIdle(&err))
            qCDebug(logIndex) << "[TaskManager] Failed to mark worker thread SCHED_IDLE:" << err;
    }, Qt::DirectConnection);

    connect(&EnvDetector::instance(), &EnvDetector::envStateChanged,
            this, &TaskManager::onEnvStateChanged);

    // 突发静默期满后的复评定时器（singleShot，restart 天然去重）。
    m_burstRecheckTimer = new QTimer(this);
    m_burstRecheckTimer->setSingleShot(true);
    connect(m_burstRecheckTimer, &QTimer::timeout, this, &TaskManager::updateBacklogState);

    if (m_backlogTracker)
        m_backlogTracker->onStartup();

    // 启动防御：updateInProgress 正常只能由 finalizeIndexState 在 Update 成功后清除，
    // 且清除时 state 仍为 dirty（之后才置 Clean）。若启动时读到 state==Clean 且标志仍
    // 为 true，说明上一会话的 Update 失败/中断后，后续普通增量任务成功时把 state 置
    // Clean 却不清该标志（finalizeIndexState 的增量分支不处理它）——此后启动检测因
    // Clean 跳过恢复流程，标志将永久残留，搜索无限期降级 Realtime。防御性重置，与
    // backlogExceeded 的启动处理（FilenameBacklogTracker::onStartup）对称。
    if (m_context && m_context->stateStore()
        && m_context->stateStore()->getIndexState() == IndexUtility::IndexState::Clean
        && m_context->stateStore()->isUpdateInProgress()) {
        qCWarning(logIndex) << "[TaskManager] Stale updateInProgress flag detected on clean state at startup, resetting";
        m_context->stateStore()->setUpdateInProgress(false);
    }

    qCInfo(logIndex) << "[TaskManager] TaskManager initialization completed";
}

TaskManager::~TaskManager()
{
    qCInfo(logIndex) << "[TaskManager] Destroying TaskManager instance";
    if (currentTask) {
        qCInfo(logIndex) << "[TaskManager] Stopping current task before destruction";
        stopCurrentTask();
        currentTask->disconnect();
    }

    if (workerThread.isRunning()) {
        qCInfo(logIndex) << "[TaskManager] Stopping worker thread";
        workerThread.quit();
        // worker 为事件循环模型(QThread::exec)，quit() 属协作式退出：当前正在处理的槽
        // (IndexWriter::commit/optimize 或文件内容提取)执行完后事件循环才会返回。Lucene++ 的长
        // 操作没有中途取消接口，进入后只能等待其执行完成。
        // 严禁使用 terminate() —— 其底层是 pthread_cancel，会向 worker 线程注入 forced-unwind
        // 异常；若 worker 此刻正处在带 catch(...) 的调用链中(如 taskhandler 的索引处理、docparser
        // 的内容提取)，异常会被 catch(...) 截留且未 rethrow，从而触发 "FATAL: exception not
        // rethrown"，导致整个进程被 SIGABRT 中止(参见历史 dde-file-manager coredump)。
        // 此处给足等待时间，超时则交由进程退出兜底(进程 _exit 时线程由内核直接终止，不走 unwind)。
        if (!workerThread.wait(5000)) {
            qCWarning(logIndex) << "[TaskManager] Worker thread still running after 5s, "
                           "will be cleaned up on process exit (terminate() removed to avoid SIGABRT)";
            _exit(1);
        }
    }
    qCInfo(logIndex) << "[TaskManager] TaskManager destroyed successfully";
}

// 单路径版本，调用多路径版本保持兼容性
bool TaskManager::startTask(IndexTask::Type type, const QString &path)
{
    qCDebug(logIndex) << "[TaskManager::startTask] Single path task request - type:" << static_cast<int>(type)
              << "path:" << path;
    return startTask(type, QStringList { path });
}

// 多路径版本的startTask实现
bool TaskManager::startTask(IndexTask::Type type, const QStringList &pathList,
                            IndexTask::Grade grade, bool forceBypass)
{
    Q_ASSERT_X(type == IndexTask::Type::Create || type == IndexTask::Type::Update,
               "Type error", "Only create and update supported");

    qCInfo(logIndex) << "[TaskManager::startTask] Multi-path task request - type:" << static_cast<int>(type)
             << "paths:" << pathList.size()
             << "grade:" << static_cast<int>(grade) << "forceBypass:" << forceBypass;

    // 如果 grade 未指定，自动判定
    if (grade == IndexTask::Grade::None) {
        grade = (type == IndexTask::Type::Create) ? IndexTask::Grade::Heavy : gradeUpdateTask();
    }

    // 检查路径列表是否为空
    if (pathList.isEmpty()) {
        qCWarning(logIndex) << "[TaskManager::startTask] Cannot start task - path list is empty";
        return false;
    }

    // 所有路径都必须是默认索引目录
    bool allPathsValid = true;
    QStringList invalidPaths;
    for (const auto &path : pathList) {
        if (!IndexUtility::isDefaultIndexedDirectory(path)) {
            qCWarning(logIndex) << "[TaskManager::startTask] Invalid path detected:" << path;
            invalidPaths.append(path);
            allPathsValid = false;
        }
    }

    if (!allPathsValid) {
        qCWarning(logIndex) << "[TaskManager::startTask] Cannot start task - invalid paths found:" << invalidPaths;
        return false;
    }

    // 获取第一个路径作为任务的主路径（用于日志和进度通知）
    QString primaryPath = pathList.first();

    // Create 任务的 createInProgress 标记必须在入队检查之前完成，否则当任务被环境
    // 阻塞入队时，服务重启后队列丢失，恢复逻辑会误判为 Light 级 Update。
    //
    // 注意：此处不调用 saveIndexStatus() 写入版本号。版本号仅在 CreateIndexHandler
    // 实际执行并创建 .old 目录后才写入（taskhandler.cpp），或任务成功完成后由
    // updateIndexStatusOnSuccess 写入。若在入队前就写入新版本号，一旦服务在
    // handler 执行前重启，IndexDatabaseExists() 会因版本匹配返回 true，导致
    // 进入 CreateResumeHandler 但无 .old 目录可迁移，索引不会真正重建。
    if (type == IndexTask::Type::Create) {
        qCInfo(logIndex) << "[TaskManager::startTask] Create task detected, clearing existing index status";
        if (m_context && m_context->stateStore()) {
            m_context->stateStore()->removeIndexStatusFile();
            m_context->stateStore()->setCreateFileListCache({});
            m_context->stateStore()->setCreateCheckpoint(0);
            m_context->stateStore()->setCreateInProgress(true);
        }
    }

    // Update 任务是"cleanup + 按 mtime 全量对比"的扫盘过程（恢复 Update / needsRebuild
    // Update / 手动 ForceUpdateIndex），期间索引滞后不可信。写 updateInProgress 落盘标志，
    // 让外部（dfm-search isReady/状态映射）在任务启动即可见"scanning"并降级搜索。
    // 与 createInProgress 一样必须在入队检查之前完成：任务被环境阻塞入队后服务重启，
    // 队列丢失，标志仍需落盘以覆盖该窗口。
    // 普通事件增量任务（UpdateFileList 等）不走此分支，不置位。
    // MoveFileList 的 updateInProgress 在 startFileMoveTask() 中单独设置。
    if (type == IndexTask::Type::Update) {
        if (m_context && m_context->stateStore()
            && !m_context->stateStore()->isUpdateInProgress()) {
            qCInfo(logIndex) << "[TaskManager::startTask] Update task detected, marking updateInProgress";
            m_context->stateStore()->setUpdateInProgress(true);
        }
    }

    // 环境检查：如果当前环境不允许该分级任务运行，入队等待而非直接执行
    {
        TaskQueueItem item;
        item.type = type;
        item.grade = grade;
        item.forceBypass = forceBypass;
        item.path = primaryPath;
        item.pathList = pathList;
        if (tryEnqueueIfBlocked(grade, forceBypass, item))
            return true;
    }

    // 如果当前有任务在运行，停止它并将新任务保存为待执行任务
    if (hasRunningTask()) {
        qCInfo(logIndex) << "[TaskManager::startTask] Current task running, queuing new task - paths:" << pathList.size()
                 << "primary:" << primaryPath;

        // 停止当前任务
        stopCurrentTask();

        // startTask 的优先级高于 startFileListTask，因此直接重置任务队列
        if (!taskQueue.isEmpty()) {
            qCInfo(logIndex) << "[TaskManager::startTask] Clearing existing task queue with" << taskQueue.size() << "pending tasks";
            taskQueue.clear();
        }

        // 将任务加入队列
        TaskQueueItem item;
        item.type = type;
        item.grade = grade;
        item.forceBypass = forceBypass;
        item.path = primaryPath;   // 保留主路径用于兼容现有代码
        item.pathList = pathList;   // 保存所有路径
        taskQueue.enqueue(item);
        updateBacklogState();

        qCInfo(logIndex) << "[TaskManager::startTask] Task queued successfully, will execute after current task stops";
        // 返回true表示任务已经被接受，将在当前任务停止后执行
        return true;
    }

    // 正常启动任务流程
    qCInfo(logIndex) << "[TaskManager::startTask] Starting new task immediately - paths:" << pathList.size()
             << "primary:" << primaryPath << "type:" << static_cast<int>(type);

    // 清除队列中与新任务同类型同路径的冗余任务，避免暂停→手动更新→完成后重复执行
    removeDuplicateFullScanTasks(type, pathList);

    // force-bypass 全量任务覆盖了所有增量变更，清除队列中所有被阻塞的任务。
    // 否则任务完成后队列非空 → finalizeIndexState 不设 Clean → 状态卡在 Waiting*。
    // 全量扫描覆盖了所有路径，包括 FileList 任务的 path 格式（FileList-yyyymmdd-hhmmss）
    // 和 MoveFileList 任务的 path 格式（MoveList-yyyymmdd-hhmmss），这些路径无法通过
    // 路径匹配来识别，因此直接清空整个队列。
    if (forceBypass && isFullScanTask(type) && !taskQueue.isEmpty()) {
        qCInfo(logIndex) << "[TaskManager::startTask] Clearing" << taskQueue.size()
                 << "blocked task(s) from queue - force-bypass full-scan supersedes all pending work";
        taskQueue.clear();
    }

    // 获取对应的任务处理器
    TaskHandler handler = getTaskHandler(type, pathList);
    if (!handler) {
        qCCritical(logIndex) << "[TaskManager::startTask] Unknown task type:" << static_cast<int>(type);
        return false;
    }

    Q_ASSERT(!currentTask);
    // Update（非 Create 续建）由多路径 handler 一次性处理整个 pathList，共享 reader/writer
    // 与 seen 位图，所有根遍历完成后统一做未 seen 条目清理；Create/CreateResume 仍按路径循环。
    const bool multiPathUpdate = (type == IndexTask::Type::Update)
            && !(m_context && m_context->stateStore() && m_context->stateStore()->isCreateInProgress());
    // 创建新的任务对象，使用路径列表作为输入
    // 注意：为了最小修改现有代码，我们仍然将主路径作为任务路径，但在handler中会使用整个路径列表
    IndexTask *task = new IndexTask(type, primaryPath, [handler, pathList, multiPathUpdate](const QString &primaryPath, TaskState &state) -> HandlerResult {
        if (multiPathUpdate) {
            qCDebug(logIndex) << "[TaskManager::startTask] Executing multi-path update handler for"
                              << pathList.size() << "paths";
            HandlerResult result = handler(primaryPath, state);
            qCInfo(logIndex) << "[TaskManager::startTask] Update handler execution completed - success:"
                             << result.success << "interrupted:" << result.interrupted
                             << "fatal:" << result.fatal << "indexChanged:" << result.indexChanged;
            return result;
        }

        qCDebug(logIndex) << "[TaskManager::startTask] Executing task handler for" << pathList.size() << "paths";
        HandlerResult finalResult { true, false, false, false };

        for (const auto &path : pathList) {
            if (!state.isRunning()) {
                qCInfo(logIndex) << "[TaskManager::startTask] Task execution interrupted during path processing";
                finalResult.interrupted = true;
                break;
            }

            qCDebug(logIndex) << "[TaskManager::startTask] Processing path:" << path;
            HandlerResult pathResult = handler(path, state);

            if (!pathResult.success) {
                qCWarning(logIndex) << "[TaskManager::startTask] Path processing failed:" << path;
                finalResult.success = false;
            }

            if (pathResult.fatal) {
                qCCritical(logIndex) << "[TaskManager::startTask] Fatal error occurred during path processing:" << path;
                finalResult.fatal = true;
                break;
            }

            if (pathResult.interrupted) {
                qCInfo(logIndex) << "[TaskManager::startTask] Path processing interrupted:" << path;
                finalResult.interrupted = true;
                break;
            }

            if (pathResult.useAnything) {
                qCInfo(logIndex) << "[TaskManager::startTask] Using ANYTHING for file discovery, skipping remaining paths";
                break;
            }

            if (pathResult.indexChanged) {
                finalResult.indexChanged = true;
            }
        }

        qCInfo(logIndex) << "[TaskManager::startTask] Task handler execution completed - success:" << finalResult.success
                 << "interrupted:" << finalResult.interrupted << "fatal:" << finalResult.fatal;
        return finalResult;
    });

    launchTask(task, grade, forceBypass);
    qCInfo(logIndex) << "[TaskManager::startTask] Task started successfully in worker thread";
    return true;
}

bool TaskManager::startFileListTask(IndexTask::Type type, const QStringList &fileList)
{
    qCInfo(logIndex) << "[TaskManager::startFileListTask] File list task request - type:" << static_cast<int>(type)
             << "files:" << fileList.size();

    if (fileList.isEmpty()) {
        qCWarning(logIndex) << "[TaskManager::startFileListTask] Cannot start task - file list is empty";
        return false;
    }

    // 索引库尚未建立（首次创建前 / 版本升级等待重建）且没有任务在运行时，增量
    // 事件无法落盘也不需要落盘：待执行的 Create 是 deleteAll + 按磁盘现状全量
    // 重扫，必然覆盖这些变化（与 force-bypass 全量任务清空增量队列同一语义，
    // 见 startTask）。此时若放行，handler 在不存在的索引上打开 IndexReader 会
    // 抛 LuceneException 导致任务失败，m_lastTaskFailed 置位后状态会从
    // WaitingUpgrade 误变为 Failed，故直接跳过（返回 true 表示已受理）。
    // 注意有任务运行时不能跳过：全量扫描窗口内新建/修改的文件不在扫描结果里，
    // 事件必须正常入队，在全量任务完成后按序补偿执行。
    if (!currentTask && !isIndexDatabaseReady()) {
        qCInfo(logIndex) << "[TaskManager::startFileListTask] Index database not ready, skipping incremental task"
                 << "- type:" << static_cast<int>(type) << "files:" << fileList.size()
                 << "(changes will be covered by the pending full create)";
        return true;
    }

    recordIngestedFiles(fileList.size());

    // RemoveFileList 始终视为轻量任务，与大小和总数无关
    const IndexTask::Grade grade = (type == IndexTask::Type::RemoveFileList)
            ? IndexTask::Grade::Light
            : gradeFileListTask(fileList);

    // RemoveFileList 是纯索引元数据删除操作，开销极低且需要保持索引与现实同步，
    // 不受环境门槛限制（电池/节能/空闲），始终立即执行
    const bool bypassEnv = (type == IndexTask::Type::RemoveFileList);

    // 环境检查：如果当前环境不允许该分级任务运行，入队等待而非直接执行
    {
        TaskQueueItem item;
        item.type = type;
        item.grade = grade;
        item.forceBypass = bypassEnv;
        item.path = QString("FileList-%1").arg(QDateTime::currentDateTime().toString("yyyyMMdd-hhmmss"));
        item.fileList = fileList;
        if (tryEnqueueIfBlocked(grade, bypassEnv, item))
            return true;
    }

    // 如果当前有任务在运行，将新任务加入队列
    if (hasRunningTask() || currentTask) {
        qCInfo(logIndex) << "[TaskManager::startFileListTask] Current task running, queuing file list task with"
                 << fileList.size() << "files";

        TaskQueueItem item;
        item.type = type;
        item.grade = grade;
        item.forceBypass = bypassEnv;
        item.path = QString("FileList-%1").arg(QDateTime::currentDateTime().toString("yyyyMMdd-hhmmss"));
        item.fileList = fileList;
        taskQueue.enqueue(item);
        updateBacklogState();

        qCDebug(logIndex) << "[TaskManager::startFileListTask] File list task queued successfully with grade:" << static_cast<int>(item.grade);
        return true;
    }

    // 正常启动任务流程
    qCInfo(logIndex) << "[TaskManager::startFileListTask] Starting file list task immediately - files:" << fileList.size()
             << "type:" << static_cast<int>(type);

    // 获取对应的任务处理器
    TaskHandler handler;
    switch (type) {
    case IndexTask::Type::CreateFileList:
        handler = TaskHandlers::CreateOrUpdateFileListHandler(*m_context, fileList);
        break;
    case IndexTask::Type::UpdateFileList:
        handler = TaskHandlers::CreateOrUpdateFileListHandler(*m_context, fileList);
        break;
    case IndexTask::Type::RemoveFileList:
        handler = TaskHandlers::RemoveFileListHandler(*m_context, fileList);
        break;
    default:
        qCCritical(logIndex) << "[TaskManager::startFileListTask] Unknown file list task type:" << static_cast<int>(type);
        return false;
    }

    QString pathId = QString("FileList-%1").arg(QDateTime::currentDateTime().toString("yyyyMMdd-hhmmss"));
    launchTask(new IndexTask(type, pathId, handler), grade, bypassEnv, fileList.size());
    qCDebug(logIndex) << "[TaskManager::startFileListTask] File list task started successfully in worker thread";
    return true;
}

bool TaskManager::startFileMoveTask(const QHash<QString, QString> &movedFiles)
{
    qCInfo(logIndex) << "[TaskManager::startFileMoveTask] File move task request - moves:" << movedFiles.size();

    if (movedFiles.isEmpty()) {
        qCWarning(logIndex) << "[TaskManager::startFileMoveTask] Cannot start task - moved files list is empty";
        return false;
    }

    // 与 startFileListTask 同理：仅当没有任务在运行且索引库未建立时跳过增量
    // move 事件（由待执行的全量 Create 覆盖）；有任务运行时事件照常入队补偿。
    if (!currentTask && !isIndexDatabaseReady()) {
        qCInfo(logIndex) << "[TaskManager::startFileMoveTask] Index database not ready, skipping incremental task"
                 << "- moves:" << movedFiles.size()
                 << "(changes will be covered by the pending full create)";
        return true;
    }

    recordIngestedFiles(movedFiles.size());

    // 目录移动期间 DirectoryMoveProcessor 可能长时间运行（大目录 + CPU 受限），
    // 此期间索引路径尚未更新完毕，设置 updateInProgress 让外部搜索降级为 realtime，
    // 确保移动期间文件名搜索的准确性。与 startTask() 中 Update 类型的处理同理，
    // 必须在入队检查之前完成：任务被环境阻塞入队后服务重启，标志仍需落盘。
    if (m_context && m_context->stateStore()
        && !m_context->stateStore()->isUpdateInProgress()) {
        qCInfo(logIndex) << "[TaskManager::startFileMoveTask] Marking updateInProgress for directory move";
        m_context->stateStore()->setUpdateInProgress(true);
    }

    const QStringList compensationPaths = applyDirectoryMovePlans(movedFiles);

    // MoveFileList 是纯索引路径更新操作，开销极低且需要保持索引与现实同步，
    // 不受环境门槛限制（电池/节能/空闲），始终立即执行
    {
        TaskQueueItem item;
        item.type = IndexTask::Type::MoveFileList;
        item.grade = IndexTask::Grade::Light;
        item.forceBypass = true;
        item.path = QString("MoveList-%1").arg(QDateTime::currentDateTime().toString("yyyyMMdd-hhmmss"));
        item.movedFiles = movedFiles;
        if (tryEnqueueIfBlocked(IndexTask::Grade::Light, true, item)) {
            enqueueCompensationTask(compensationPaths);
            return true;
        }
    }

    // 如果当前有任务在运行，将新任务加入队列
    if (hasRunningTask() || currentTask) {
        qCInfo(logIndex) << "[TaskManager::startFileMoveTask] Current task running, queuing file move task with"
                 << movedFiles.size() << "moves";

        TaskQueueItem item;
        item.type = IndexTask::Type::MoveFileList;
        item.grade = IndexTask::Grade::Light;
        item.forceBypass = true;
        item.path = QString("MoveList-%1").arg(QDateTime::currentDateTime().toString("yyyyMMdd-hhmmss"));
        item.movedFiles = movedFiles;
        taskQueue.enqueue(item);
        updateBacklogState();
        enqueueCompensationTask(compensationPaths);

        qCDebug(logIndex) << "[TaskManager::startFileMoveTask] File move task queued successfully";
        return true;
    }

    // 正常启动任务流程
    qCInfo(logIndex) << "[TaskManager::startFileMoveTask] Starting file move task immediately - moves:" << movedFiles.size();

    TaskHandler handler = TaskHandlers::MoveFileListHandler(*m_context, movedFiles);
    if (!handler) {
        qCCritical(logIndex) << "[TaskManager::startFileMoveTask] Failed to create move file list handler";
        return false;
    }

    QString pathId = QString("MoveList-%1").arg(QDateTime::currentDateTime().toString("yyyyMMdd-hhmmss"));
    launchTask(new IndexTask(IndexTask::Type::MoveFileList, pathId, handler), IndexTask::Grade::Light, true,
               movedFiles.size());
    qCDebug(logIndex) << "[TaskManager::startFileMoveTask] File move task started successfully in worker thread";

    enqueueCompensationTask(compensationPaths);
    return true;
}

TaskHandler TaskManager::getTaskHandler(IndexTask::Type type, const QStringList &pathList)
{
    if (!m_context)
        return nullptr;

    switch (type) {
    case IndexTask::Type::Create:
        return TaskHandlers::CreateIndexHandler(*m_context);
    case IndexTask::Type::Update:
        if (m_context->stateStore() && m_context->stateStore()->isCreateInProgress())
            return TaskHandlers::CreateResumeHandler(*m_context);
        if (!pathList.isEmpty())
            return TaskHandlers::UpdateIndexHandler(*m_context, pathList);
        return TaskHandlers::UpdateIndexHandler(*m_context);
    default:
        qCWarning(logIndex) << "[TaskManager::getTaskHandler] Unknown task type:" << static_cast<int>(type);
        return nullptr;
    }
}

QString TaskManager::typeToString(IndexTask::Type type)
{
    switch (type) {
    case IndexTask::Type::Create:
        return "create";
    case IndexTask::Type::Update:
        return "update";
    case IndexTask::Type::CreateFileList:
        return "create-file-list";
    case IndexTask::Type::UpdateFileList:
        return "update-file-list";
    case IndexTask::Type::RemoveFileList:
        return "remove-file-list";
    case IndexTask::Type::MoveFileList:
        return "move-file-list";
    default:
        qCWarning(logIndex) << "[TaskManager::typeToString] Unknown task type:" << static_cast<int>(type);
        return "unknown";
    }
}

void TaskManager::onTaskProgress(IndexTask::Type type, qint64 count, qint64 total)
{
    if (!currentTask) {
        qCWarning(logIndex) << "[TaskManager::onTaskProgress] Received progress update but no current task exists";
        return;
    }

    emit taskProgressChanged(typeToString(type), currentTask->taskPath(), count, total);
    if (m_backlogTracker && (type == IndexTask::Type::CreateFileList
                             || type == IndexTask::Type::UpdateFileList
                             || type == IndexTask::Type::RemoveFileList
                             || type == IndexTask::Type::MoveFileList)) {
        m_currentIncrementalPending = qMax<qint64>(0, total - count);
        updateBacklogState();
    }
}

void TaskManager::onTaskPaused(IndexTask::Type type, HandlerResult result)
{
    if (!currentTask) {
        qCWarning(logIndex) << "[TaskManager::onTaskPaused] Received paused signal but no current task exists";
        return;
    }

    const QString taskPath = currentTask->taskPath();
    const IndexTask::Grade grade = currentTask->grade();
    qCInfo(logIndex) << "[TaskManager::onTaskPaused] Task paused - type:" << static_cast<int>(type)
             << "path:" << taskPath << "grade:" << static_cast<int>(grade);

    // Save remaining work to queue
    TaskQueueItem item;
    item.grade = grade;

    if (!result.remainingFiles.isEmpty()) {
        // File list task: save remaining files
        item.type = IndexTask::Type::UpdateFileList;
        item.fileList = result.remainingFiles;
        item.path = QString("Resumed-%1").arg(QDateTime::currentDateTime().toString("yyyyMMdd-hhmmss"));
    } else {
        // Full-scan task (Heavy or Light/Medium): resume as Update (skip already indexed files)
        item.type = IndexTask::Type::Update;
        item.path = taskPath;
        item.pathList = QStringList { taskPath };
    }

    item.forceBypass = currentTask->forceBypass();
    taskQueue.enqueue(item);
    updateBacklogState();

    cleanupTask();

    updateBacklogState();
    emit indexStatusChanged(currentIndexStatus(), gradeToString(grade));

    // Try to schedule the next runnable task
    schedule();
    maybeTrimHeap();
}

void TaskManager::onEnvStateChanged(const EnvState &env)
{
    qCInfo(logIndex) << "[TaskManager::onEnvStateChanged] Environment changed -"
             << "battery:" << env.onBattery << "powerSave:" << env.powerSaveMode << "idle:" << env.idle;

    // 1. Check if current running task needs to be paused.
    //    forceBypass tasks (user-initiated "update anyway") bypass both
    //    the start gate and runtime env checks, per the one-shot bypass
    //    requirement. RemoveFileList/MoveFileList are always exempt.
    if (currentTask) {
        const auto type = currentTask->taskType();
        const bool exempt = (type == IndexTask::Type::RemoveFileList
                             || type == IndexTask::Type::MoveFileList);
        if (!exempt && !canRun(currentTask->grade(), currentTask->forceBypass(), env)) {
            qCInfo(logIndex) << "[TaskManager::onEnvStateChanged] Current task can no longer run, pausing";
            pauseCurrentTask();
            return;   // schedule() will be called from onTaskPaused, which emits
        }
    }

    // 2. Try to schedule next task if worker is idle
    if (!hasRunningTask()) {
        schedule();
    }

    // 3. Always emit status change so clients can update their display.
    //    Even with no running/queued task, the status may have changed
    //    (e.g., "Idle" → "WaitingPowerSave" when entering power-save mode
    //    with a dirty index that needs updating).
    emit indexStatusChanged(currentIndexStatus(),
                            gradeToString(currentOrQueuedGrade().value_or(IndexTask::Grade::None)));
}

bool TaskManager::canRun(IndexTask::Grade grade, bool forceBypass, const EnvState &env) const
{
    if (forceBypass)
        return true;

    // Profiles with checkEnvPolicy disabled (e.g. filename index) bypass env checks
    if (m_context && !m_context->profile().shouldCheckEnvPolicy())
        return true;

    switch (grade) {
    case IndexTask::Grade::Manual:
    case IndexTask::Grade::Light:
        return !env.powerSaveMode;
    case IndexTask::Grade::Medium:
    case IndexTask::Grade::Heavy:
        return !env.onBattery && !env.powerSaveMode && env.idle;
    default:
        return false;
    }
    }

// 与 TextIndexDBus::IndexDatabaseExists() 保持同一判定口径：索引文件可用且
// status.json 中版本兼容、lastUpdateTime 非空。任一条件不满足即视为"索引库
// 未就绪"，增量事件交给待执行的全量 Create 覆盖。
bool TaskManager::isIndexDatabaseReady() const
{
    if (!m_context || !m_context->stateStore())
        return false;
    if (!m_context->profile().isIndexAvailable())
        return false;
    if (!m_context->stateStore()->isCompatibleVersion())
        return false;
    return !m_context->stateStore()->getLastUpdateTime().isEmpty();
}

void TaskManager::pauseCurrentTask()
{
    if (currentTask) {
        qCInfo(logIndex) << "[TaskManager::pauseCurrentTask] Requesting pause for current task - type:"
                 << static_cast<int>(currentTask->taskType()) << "path:" << currentTask->taskPath();
        currentTask->requestPause();
    }
}

void TaskManager::launchTask(IndexTask *task, IndexTask::Grade grade, bool forceBypass,
                             qint64 initialIncrementalPending)
{
    Q_ASSERT(!currentTask);
    currentTask = task;
    m_currentIncrementalPending = initialIncrementalPending;
    currentTask->setGrade(grade);
    currentTask->setForceBypass(forceBypass);
    currentTask->moveToThread(&workerThread);

    connect(currentTask, &IndexTask::progressChanged, this, &TaskManager::onTaskProgress, Qt::QueuedConnection);
    connect(currentTask, &IndexTask::finished, this, &TaskManager::onTaskFinished, Qt::QueuedConnection);
    connect(currentTask, &IndexTask::paused, this, &TaskManager::onTaskPaused, Qt::QueuedConnection);
    connect(this, &TaskManager::startTaskInThread, currentTask, &IndexTask::start, Qt::QueuedConnection);
    workerThread.start();

    if (m_context && m_context->stateStore())
        m_context->stateStore()->setIndexState(IndexUtility::IndexState::Dirty);

    emit startTaskInThread();
    emit indexStatusChanged("Running", gradeToString(grade));
    updateBacklogState();
}

bool TaskManager::tryEnqueueIfBlocked(IndexTask::Grade grade, bool forceBypass, const TaskQueueItem &item)
{
    const EnvState env = EnvDetector::instance().currentState();
    if (canRun(grade, forceBypass, env))
        return false;

    qCInfo(logIndex) << "[TaskManager] Environment not suitable for grade" << static_cast<int>(grade)
             << ", queuing task - battery:" << env.onBattery
             << "powerSave:" << env.powerSaveMode << "idle:" << env.idle;
    taskQueue.enqueue(item);
    updateBacklogState();

    // A task being blocked means there's pending index work that hasn't been
    // reflected in the index yet.  Mark the state Dirty so that:
    // 1. A kill -9 (no cleanup) still leaves Dirty on disk → next startup
    //    detects it and runs a recovery Update.
    // 2. The indexStatusChanged signal (below) carries the correct status.
    if (m_context && m_context->stateStore())
        m_context->stateStore()->setIndexState(IndexUtility::IndexState::Dirty);

    // Notify clients immediately — the status changed from whatever it was
    // (e.g., "Idle") to a waiting state because a task is now blocked.
    emit indexStatusChanged(currentIndexStatus(),
                            gradeToString(currentOrQueuedGrade().value_or(IndexTask::Grade::None)));
    return true;
}

void TaskManager::schedule()
{
    if (hasRunningTask() || currentTask) {
        qCDebug(logIndex) << "[TaskManager::schedule] Worker busy, skipping schedule";
        return;
    }

    if (taskQueue.isEmpty()) {
        qCDebug(logIndex) << "[TaskManager::schedule] No tasks in queue";
        return;
    }

    const EnvState env = EnvDetector::instance().currentState();

    int bestIdx = -1;
    int bestPri = -1;
    for (int i = 0; i < taskQueue.size(); ++i) {
        const auto &item = taskQueue[i];
        if (canRun(item.grade, item.forceBypass, env)) {
            int pri = gradePriority(item.grade);
            if (pri > bestPri) {
                bestPri = pri;
                bestIdx = i;
            }
        }
    }

    if (bestIdx < 0) {
        qCInfo(logIndex) << "[TaskManager::schedule] No runnable tasks in queue (blocked by environment)";
        return;
    }

    TaskQueueItem item = taskQueue.takeAt(bestIdx);
    qCInfo(logIndex) << "[TaskManager::schedule] Scheduling task - type:" << static_cast<int>(item.type)
             << "grade:" << static_cast<int>(item.grade) << "remaining:" << taskQueue.count();
    startQueuedTask(item);
}

void TaskManager::startQueuedTask(const TaskQueueItem &item)
{
    if (item.type == IndexTask::Type::CreateFileList
        || item.type == IndexTask::Type::UpdateFileList
        || item.type == IndexTask::Type::RemoveFileList) {
        startFileListTask(item.type, item.fileList);
    } else if (item.type == IndexTask::Type::MoveFileList) {
        startFileMoveTask(item.movedFiles);
    } else if (!item.pathList.isEmpty()) {
        startTask(item.type, item.pathList, item.grade, item.forceBypass);
    } else {
        startTask(item.type, QStringList { item.path }, item.grade, item.forceBypass);
    }
}

QString TaskManager::gradeToString(IndexTask::Grade grade)
{
    switch (grade) {
    case IndexTask::Grade::None:   return "none";
    case IndexTask::Grade::Light:  return "light";
    case IndexTask::Grade::Medium: return "medium";
    case IndexTask::Grade::Heavy:  return "heavy";
    case IndexTask::Grade::Manual: return "manual";
    default: return "unknown";
    }
}

int TaskManager::gradePriority(IndexTask::Grade grade)
{
    switch (grade) {
    case IndexTask::Grade::Manual: return 4;
    case IndexTask::Grade::Heavy:  return 3;
    case IndexTask::Grade::Medium: return 2;
    case IndexTask::Grade::Light:  return 1;
    default: return 0;
    }
}

std::optional<IndexTask::Grade> TaskManager::currentTaskGrade() const
{
    if (!hasRunningTask())
        return std::nullopt;
    return currentTask->grade();
}

std::optional<IndexTask::Grade> TaskManager::currentOrQueuedGrade() const
{
    if (hasRunningTask() && currentTask)
        return currentTask->grade();
    if (!taskQueue.isEmpty())
        return taskQueue.head().grade;
    return std::nullopt;
}

QString TaskManager::currentIndexStatus() const
{
    if (currentTask)
        return "Running";

    if (!hasRunningTask() && !currentTask && !taskQueue.isEmpty()) {
        // Tasks queued but not running → blocked by environment.
        const EnvState env = EnvDetector::instance().currentState();
        const IndexTask::Grade headGrade = taskQueue.head().grade;

        if (canRun(headGrade, taskQueue.head().forceBypass, env))
            return "Running";

        // Distinguish by the first unsatisfied condition.
        // The order matters: battery is the most restrictive, then power-save, then idle.
        // Light tasks only require !powerSaveMode, so they won't trigger WaitingPower/WaitingIdle.
        if (env.onBattery && headGrade != IndexTask::Grade::Light)
            return "WaitingPower";
        if (env.powerSaveMode)
            return "WaitingPowerSave";
        if (!env.idle && headGrade != IndexTask::Grade::Light)
            return "WaitingIdle";

        // Should not reach here: canRun returned false but no known condition matched.
        // This can only happen with an unknown grade (None) — treat as Idle.
        qCWarning(logIndex) << "[TaskManager::currentIndexStatus] Unreachable: canRun=false but no condition matched"
                    << "grade:" << static_cast<int>(headGrade)
                    << "battery:" << env.onBattery
                    << "powerSave:" << env.powerSaveMode
                    << "idle:" << env.idle;
        return "Idle";
    }

    // No running task, no queued tasks
    if (m_lastTaskFailed)
        return "Failed";

    // There's pending work when: the state is dirty (unsynced changes), a
    // create was interrupted (needs resuming), or the database doesn't exist
    // or its version is incompatible (needs creation or upgrade).
    //
    // Even a "clean" state needs an upgrade when the stored version doesn't
    // match the runtime version — the old status.json still says "clean" but
    // a rebuild is required.  Without this check the user would see "Idle"
    // until the silent-start timer fires, instead of "WaitingUpgrade".
    //
    // The status shown to the user depends on the *effective grade* of the
    // pending work, mirroring gradeUpdateTask() / handleSilentStart() logic:
    //
    //   isCreateInProgress() → Heavy (resume interrupted full build)
    //   DB doesn't exist      → Heavy (fresh Create / version mismatch)
    //   Otherwise             → Light  (开机全盘扫描对比 — incremental update)
    //
    // Display rules (per spec):
    //
    //   Heavy: always show "WaitingUpgrade" during the update interval —
    //   the user needs to know a major rebuild is pending.  When the timer
    //   fires and the task is blocked, it lands in the queue and the
    //   "queue not empty" branch above reports the specific waiting state
    //   (WaitingPower / WaitingPowerSave / WaitingIdle).
    //
    //   Light: show "Idle" (as if completed) — minor pending changes will be
    //   silently picked up when the update timer fires.  The only exception is
    //   power-save mode, which blocks even Light tasks and is worth telling
    //   the user about.
    if (m_context && m_context->stateStore()) {
        const bool createInProgress = m_context->stateStore()->isCreateInProgress();
        const bool dbExists = m_context->profile().isIndexAvailable()
                            && m_context->stateStore()->isCompatibleVersion()
                            && !m_context->stateStore()->getLastUpdateTime().isEmpty();
        const bool hasPendingWork = !m_context->stateStore()->isCleanState()
                                  || createInProgress || !dbExists;

        if (hasPendingWork) {
            const bool heavy = createInProgress || !dbExists;
            if (heavy) {
                return "WaitingUpgrade";
            } else {
                const EnvState env = EnvDetector::instance().currentState();
                if (env.powerSaveMode)
                    return "WaitingPowerSave";
                return "Idle";
            }
        }
    }

    return "Idle";
}

void TaskManager::onTaskFinished(IndexTask::Type type, HandlerResult result)
{
    if (!currentTask) {
        qCWarning(logIndex) << "[TaskManager::onTaskFinished] Received task finished signal but no current task exists";
        return;
    }

    const QString taskPath = currentTask->taskPath();
    qCInfo(logIndex) << "[TaskManager::onTaskFinished] Task finished - type:" << static_cast<int>(type)
             << "path:" << taskPath << "success:" << result.success << "interrupted:" << result.interrupted;

    // 在 handleCorruptedIndex / cleanupTask 置空 currentTask 之前捕获 forceBypass，
    // 供 handleCorruptedIndex 传递给重建任务。
    const bool wasForceBypass = currentTask->forceBypass();

    // forceBypass 全量任务覆盖了所有路径上的增量变更。任务执行期间（尤其是
    // 零文件场景下任务近乎瞬时完成），FS 事件触发的 FileList/MoveFileList
    // 增量任务会被入队（forceBypass=false），这些任务对全量扫描的结果是
    // 冗余的。必须在 handleCorruptedIndex 之前清除：handleCorruptedIndex
    // 可能启动重建任务并提前 return，导致后续的 finalizeIndexState 不可达。
    if (wasForceBypass && isFullScanTask(type) && !result.interrupted && !taskQueue.isEmpty()) {
        qCInfo(logIndex) << "[TaskManager::onTaskFinished] Clearing" << taskQueue.size()
                 << "task(s) enqueued during force-bypass full-scan - full scan supersedes all incremental work";
        taskQueue.clear();
        updateBacklogState();
    }

    // 处理索引损坏：若已启动重建任务则提前返回
    if (handleCorruptedIndex(type, result, taskPath, wasForceBypass))
        return;

    qCDebug(logIndex) << "[TaskManager::onTaskFinished] Task" << typeToString(type) << "for path" << taskPath
              << (result.success ? "completed successfully" : "failed");

    handleRootPathFailure(result.success, result.interrupted, taskPath);
    updateIndexStatusOnSuccess(type, result);

    // Track failure state for status reporting (ignore interrupted/paused)
    if (!result.interrupted && !result.paused)
        m_lastTaskFailed = !result.success;

    emit taskFinished(typeToString(type), taskPath, result.success);
    cleanupTask();

    // finalizeIndexState 必须先于 schedule()：若 schedule() 从队列拉起了后续
    // 任务，hasRunningTask() 变为 true，尾部的 finalize 会被整体跳过，状态
    // 文件将停留在本任务完成前的旧值。cleanupTask 已同步置空 currentTask，
    // 此处守卫恒为真，仅保留防御意义。
    if (!hasRunningTask()) {
        qCDebug(logIndex) << "[TaskManager::onTaskFinished] No more runnable tasks";
        finalizeIndexState(type, result);
    }

    // emit 随 finalize 后移，indexStatusChanged 反映 finalize 后的准确状态。
    emit indexStatusChanged(currentIndexStatus(), gradeToString(IndexTask::Grade::None));

    schedule();
    maybeTrimHeap();
}

bool TaskManager::handleCorruptedIndex(IndexTask::Type type, const HandlerResult &result, const QString &taskPath, bool forceBypass)
{
    if (result.success || type != IndexTask::Type::Update)
        return false;
    if (!currentTask->isIndexCorrupted()) {
        qCInfo(logIndex) << "[TaskManager::onTaskFinished] Update task failed but index is not corrupted, skipping rebuild - path:" << taskPath;
        return false;
    }

    qCWarning(logIndex) << "[TaskManager::onTaskFinished] Update task failed due to index corruption, attempting rebuild - path:" << taskPath;

    if (m_context && m_context->stateStore())
        m_context->stateStore()->clearIndexDirectory();

    cleanupTask();

    if (!taskQueue.isEmpty() && taskQueue.head().pathList.contains(taskPath)) {
        qCInfo(logIndex) << "[TaskManager::onTaskFinished] Found queued task containing corrupted path, letting queue handle rebuild";
    } else {
        qCInfo(logIndex) << "[TaskManager::onTaskFinished] Starting rebuild task for corrupted index - path:" << taskPath;
        if (startTask(IndexTask::Type::Create, QStringList { taskPath }, IndexTask::Grade::None, forceBypass))
            return true;   // 重建任务已启动
        qCCritical(logIndex) << "[TaskManager::onTaskFinished] Failed to start rebuild task for path:" << taskPath;
    }

    return false;
}

void TaskManager::handleRootPathFailure(bool success, bool interrupted, const QString &taskPath)
{
    if (success || interrupted)
        return;
    if (!m_context || !m_context->profile().isPathInScope(taskPath))
        return;

    qCWarning(logIndex) << "[TaskManager::onTaskFinished] Root indexing failed, clearing status - path:" << taskPath;
    if (m_context->stateStore())
        m_context->stateStore()->removeIndexStatusFile();
}

void TaskManager::updateIndexStatusOnSuccess(IndexTask::Type type, const HandlerResult &result)
{
    if (!result.success)
        return;
    if (result.interrupted && type != IndexTask::Type::Create)
        return;
    if (!result.indexChanged && !isFullScanTask(type)) {
        qCDebug(logIndex) << "[TaskManager::onTaskFinished] Task completed with no index changes, skipping status update";
        return;
    }

    qCDebug(logIndex) << "[TaskManager::onTaskFinished] Task completed with actual index changes, updating index status";
    if (!m_context || !m_context->stateStore())
        return;

    // Full-scan tasks (Create/Update) update version number;
    // Incremental tasks only update last update time to avoid version mismatch
    // when recovery from a previous interrupted full-scan task is pending.
    if (isFullScanTask(type)) {
        m_context->stateStore()->saveIndexStatus(QDateTime::currentDateTime());
    } else {
        m_context->stateStore()->saveLastUpdateTime(QDateTime::currentDateTime());
    }
}

void TaskManager::finalizeIndexState(IndexTask::Type type, const HandlerResult &result)
{
    // Only set Clean state when:
    // 1. Task completed successfully without interruption
    // 2. No recovery is pending (or this is the recovery task completing)
    // 3. No tasks are still queued (otherwise there's pending work)
    if (!result.success || result.interrupted)
        return;

    // 全量对比型 Update 或目录移动 MoveFileList 已成功完成：
    // 本次"索引滞后"窗口结束。无论队列中是否还有后续任务（后续 Update 会在
    // startTask 时重新置位，后续 MoveFileList 会在 startFileMoveTask 时重新置位），
    // 都立即清除 updateInProgress，避免搜索长期降级为 Realtime。
    if ((type == IndexTask::Type::Update || type == IndexTask::Type::MoveFileList)
        && m_context && m_context->stateStore()
        && m_context->stateStore()->isUpdateInProgress()) {
        m_context->stateStore()->setUpdateInProgress(false);
        qCInfo(logIndex) << "[TaskManager::onTaskFinished] Task completed, updateInProgress cleared";
    }

    // 全量任务（Create/Update）成功即事实终结：createInProgress 的语义是
    // "创建/恢复进行中"（startTask 在入队检查前就写入，以保证服务重启后的
    // 恢复判定），与队列是否还有后续任务无关，必须先于队列检查清除。否则
    // 期间入队的任务会让标记残留在 status.json 中，重启后被恢复逻辑误判为
    // 创建中断，触发不必要的 Heavy 全量重建。
    if (isFullScanTask(type)) {
        m_recoveryPending = false;
        if (m_context && m_context->stateStore()) {
            m_context->stateStore()->setCreateInProgress(false);
            m_context->stateStore()->setCreateFileListCache({});
            m_context->stateStore()->setCreateCheckpoint(0);
        }
    }

    // setIndexState(Clean) 仍要求队列已空：还有排队任务就意味着有未完成的
    // 索引工作，保持 Dirty，由最后一个完成的任务置 Clean。
    if (!taskQueue.isEmpty()) {
        qCInfo(logIndex) << "[TaskManager::onTaskFinished] Tasks still queued, keeping Dirty state";
        return;
    }

    if (isFullScanTask(type)) {
        if (m_context && m_context->stateStore())
            m_context->stateStore()->setIndexState(IndexUtility::IndexState::Clean);
        if (m_backlogTracker)
            m_backlogTracker->onFullScanFinished();
        qCInfo(logIndex) << "[TaskManager::onTaskFinished] Full-scan task completed, index state set to clean";
    } else if (!m_recoveryPending) {
        if (m_context && m_context->stateStore())
            m_context->stateStore()->setIndexState(IndexUtility::IndexState::Clean);
        qCInfo(logIndex) << "[TaskManager::onTaskFinished] Incremental task completed, index state set to clean";
    } else {
        qCInfo(logIndex) << "[TaskManager::onTaskFinished] Incremental task completed but recovery is pending, keeping Dirty state";
    }
}

bool TaskManager::hasRunningTask() const
{
    return currentTask && currentTask->isRunning();
}

bool TaskManager::hasQueuedTasks() const
{
    return !taskQueue.isEmpty();
}

void TaskManager::setRecoveryPending(bool pending)
{
    m_recoveryPending = pending;
    qCInfo(logIndex) << "[TaskManager] Recovery pending state set to:" << pending;
}

bool TaskManager::isRecoveryPending() const
{
    return m_recoveryPending;
}

void TaskManager::stopCurrentTask()
{
    if (currentTask) {
        qCInfo(logIndex) << "[TaskManager::stopCurrentTask] Stopping current task - type:" << static_cast<int>(currentTask->taskType())
                 << "path:" << currentTask->taskPath();
        currentTask->stop();
    } else {
        qCDebug(logIndex) << "[TaskManager::stopCurrentTask] No current task to stop";
    }
}

void TaskManager::onEnabledChanged(bool enabled)
{
    if (!enabled && !taskQueue.isEmpty()) {
        qCInfo(logIndex) << "[TaskManager::onEnabledChanged] Index disabled, clearing"
                 << taskQueue.size() << "queued tasks";
        taskQueue.clear();
    }
}

bool TaskManager::flushPendingTasks(int timeoutMs)
{
    if (!hasRunningTask() && !hasQueuedTasks())
        return true;

    // Give up early when the backlog is too large — flushing would block
    // shutdown for too long.  The threshold matches the default value of
    // DConfig key pending_events_trigger_updating (see
    // FilenameBacklogTracker::threshold()).
    constexpr qint64 kFlushThreshold = 5000;
    if (queuedIncrementalCount() > kFlushThreshold)
        return false;

    qCWarning(logIndex) << "[TaskManager::flushPendingTasks] Flushing pending tasks on service exit -"
               << "running:" << hasRunningTask()
               << "queued:" << taskQueue.size();

    QElapsedTimer timer;
    timer.start();

    // Drain loop: wait for each task to finish, then start the next queued
    // one, repeating until the queue is empty or the timeout expires.
    //
    // schedule() is a regular member-function call (not event-loop driven),
    // so it works even while the main thread is not running a QEventLoop.
    // After each wait() returns, we manually finalize the completed task
    // (onTaskFinished was a QueuedConnection and was NOT processed while the
    // main thread was blocked), then call schedule() to launch the next
    // queued task.  launchTask() restarts the worker thread via
    // workerThread.start(), so the thread lifecycle is managed correctly.
    while (hasRunningTask() || hasQueuedTasks()) {
        if (!hasRunningTask()) {
            // No task running — try to start the next queued one.
            // schedule() picks the best runnable task and calls
            // startQueuedTask() → launchTask() which restarts the worker
            // thread.  If no task can run (e.g., environment blocked or
            // index not ready), stop draining and let caller mark Dirty.
            schedule();
            if (!hasRunningTask())
                break;
        }

        const int remaining = static_cast<int>(timeoutMs - timer.elapsed());
        if (remaining <= 0) {
            qCWarning(logIndex) << "[TaskManager::flushPendingTasks] Timeout expired,"
                       << "queued tasks remain:" << taskQueue.size();
            return false;
        }

        // Let the currently running task finish naturally.  quit() posts a
        // quit event to the worker thread's event loop — the currently
        // executing handler (doTask → m_handler) completes first, then the
        // loop processes the quit event and the thread exits.  wait()
        // blocks the main thread with a plain blocking syscall (no
        // QEventLoop), so there is zero risk of re-entrancy from socket
        // notifiers, DBus events, or any other source.
        workerThread.quit();
        if (!workerThread.wait(remaining)) {
            qCWarning(logIndex) << "[TaskManager::flushPendingTasks] Timed out waiting"
                       << "for running task to finish, queued tasks remain:"
                       << taskQueue.size();
            return false;
        }

        // The task finished, but onTaskFinished (a QueuedConnection) was NOT
        // processed because the main thread was blocked in wait().  Manually
        // run the same success bookkeeping as onTaskFinished (status update +
        // finalize), then clean up via cleanupTask() which disconnects the
        // receiver-side startTaskInThread→start connection, posts
        // deleteLater, nulls currentTask, and updates backlog state —
        // preventing a stale onTaskFinished and avoiding connection leaks.
        if (currentTask) {
            const auto type = currentTask->taskType();
            const bool succeeded = (currentTask->status() == IndexTask::Status::Finished);

            if (succeeded) {
                HandlerResult result;
                result.success = true;
                result.indexChanged = true;
                updateIndexStatusOnSuccess(type, result);
                finalizeIndexState(type, result);
            }

            // Disconnect sender-side signals (progressChanged, finished,
            // paused) so the queued onTaskFinished never fires after the
            // main thread resumes event processing.
            currentTask->disconnect();
            // cleanupTask() handles the receiver-side startTaskInThread→start
            // disconnect, deleteLater, nulling currentTask, resetting
            // m_currentIncrementalPending, and updateBacklogState().
            cleanupTask();
        }
    }

    return !hasQueuedTasks();
}

std::optional<IndexTask::Type> TaskManager::currentTaskType() const
{
    if (!hasRunningTask()) {
        return std::nullopt;
    }

    return currentTask->taskType();
}

std::optional<QString> TaskManager::currentTaskPath() const
{
    if (!hasRunningTask()) {
        return std::nullopt;
    }

    return currentTask->taskPath();
}

void TaskManager::cleanupTask()
{
    if (currentTask) {
        qCDebug(logIndex) << "[TaskManager::cleanupTask] Cleaning up task resources - type:" << static_cast<int>(currentTask->taskType())
                  << "path:" << currentTask->taskPath();
        disconnect(this, &TaskManager::startTaskInThread, currentTask, &IndexTask::start);
        currentTask->deleteLater();
        currentTask = nullptr;
        m_currentIncrementalPending = 0;
        updateBacklogState();
        qCDebug(logIndex) << "[TaskManager::cleanupTask] Task cleanup completed";
    }
}

bool TaskManager::isFullScanTask(IndexTask::Type type) const
{
    return type == IndexTask::Type::Create || type == IndexTask::Type::Update;
}

void TaskManager::maybeTrimHeap()
{
    // 任务边界处的条件式回收：无任务在跑、且可回收空闲堆达到阈值时归还 OS。
    // 静默期口径在高频增量事件 + 长事务的环境下会被无限顺延（见常量注释），
    // 因此这里不等待"安静的 30 秒"，而是在每个任务结束时直接判断堆状态。
    if (hasRunningTask())
        return;

    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (m_lastTrimMsecs > 0 && now - m_lastTrimMsecs < kTrimMinIntervalMs)
        return;

    const HeapStats stats = heapStats();
    const qint64 rssBefore = selfRssKb();
    // 每次任务边界记录堆状态：用于区分"空闲堆滞留"（trim 可回收）与
    // "活对象占用"（trim 无效），是现场判断 RSS 归因最直接的一条线索。
    qCDebug(logIndex) << "[TaskManager] Post-task heap check - free:" << static_cast<qint64>(stats.freeBytes / 1024)
             << "kB, in-use:" << static_cast<qint64>(stats.usedBytes / 1024)
             << "kB, RSS:" << rssBefore << "kB";
    if (stats.freeBytes < kTrimFreeThresholdBytes)
        return;

    malloc_trim(0);
    m_lastTrimMsecs = now;

    qCDebug(logIndex) << "[TaskManager] Heap trim - free before:" << static_cast<qint64>(stats.freeBytes / 1024)
             << "kB, RSS:" << rssBefore << "->" << selfRssKb() << "kB";
}

qint64 TaskManager::queuedIncrementalCount() const
{
    qint64 count = 0;
    for (const auto &item : taskQueue) {
        switch (item.type) {
        case IndexTask::Type::CreateFileList:
        case IndexTask::Type::UpdateFileList:
        case IndexTask::Type::RemoveFileList:
            count += item.fileList.size();
            break;
        case IndexTask::Type::MoveFileList:
            count += item.movedFiles.size();
            break;
        default:
            break;
        }
    }
    return count;
}

void TaskManager::recordIngestedFiles(qint64 count)
{
    if (count <= 0)
        return;

    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (m_lastIngestMsecs > 0 && now - m_lastIngestMsecs > kBurstQuietMs)
        m_burstFiles = 0;

    m_burstFiles += count;
    m_lastIngestMsecs = now;
}

void TaskManager::updateBacklogState()
{
    if (!m_backlogTracker)
        return;

    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (m_burstFiles > 0 && m_lastIngestMsecs > 0
        && now - m_lastIngestMsecs > kBurstQuietMs) {
        m_burstFiles = 0;
    }

    // 口径取两者较大值：排队+运行是 task 层瞬时积压，burst 是静默期内的
    // 突发体量（含已入队部分），取 max 避免同一批文件被重复计入。
    const qint64 instantPending = queuedIncrementalCount() + m_currentIncrementalPending;
    const qint64 pending = qMax(instantPending, m_burstFiles);
    m_backlogTracker->update(pending, 0, hasRunningTask());

    // task 层已排空但突发静默期未满：之后没有任何任务事件会再触发评估，
    // 若不补一次复评，最后一轮任务完成后 backlogExceeded 将残留为 true。
    if (m_burstFiles > 0 && !hasRunningTask() && taskQueue.isEmpty()) {
        const qint64 remaining = kBurstQuietMs - (now - m_lastIngestMsecs) + 100;
        m_burstRecheckTimer->start(int(qMax<qint64>(100, remaining)));
    }
}

void TaskManager::removeDuplicateFullScanTasks(IndexTask::Type type, const QStringList &pathList)
{
    if (!isFullScanTask(type))
        return;

    const QSet<QString> newPathSet(pathList.begin(), pathList.end());
    for (int i = taskQueue.size() - 1; i >= 0; --i) {
        const auto &item = taskQueue[i];
        if (!isFullScanTask(item.type))
            continue;

        const QStringList itemPaths = item.pathList.isEmpty()
                ? QStringList { item.path }
                : item.pathList;
        const QSet<QString> itemPathSet(itemPaths.begin(), itemPaths.end());
        if (newPathSet == itemPathSet) {
            qCInfo(logIndex) << "[TaskManager] Removing duplicate full-scan task from queue - type:"
                     << static_cast<int>(item.type) << "path:" << item.path;
            taskQueue.removeAt(i);
        }
    }
}

IndexTask::Grade TaskManager::gradeFileListTask(const QStringList &fileList) const
{
    auto &config = TextIndexConfig::instance();
    // 阈值优先取 profile 声明（如 OCR 单文件提取成本高，阈值更小），
    // 未声明时回退全局配置；声明为函数式 provider，保持 dconfig 动态性
    int countThreshold = m_context ? m_context->profile().lightGradeFileCountThreshold() : 0;
    if (countThreshold <= 0)
        countThreshold = config.lightIncrementFileCountThreshold();

    if (fileList.size() > countThreshold)
        return IndexTask::Grade::Medium;

    qint64 sizeThreshold = config.lightIncrementSizeThresholdMB() * 1024 * 1024;
    qint64 totalSize = 0;
    for (const auto &filePath : fileList) {
        QFileInfo info(filePath);
        totalSize += info.size();
        if (totalSize > sizeThreshold)
            return IndexTask::Grade::Medium;
    }
    return IndexTask::Grade::Light;
}

IndexTask::Grade TaskManager::gradeUpdateTask() const
{
    if (m_context && m_context->stateStore() && m_context->stateStore()->isCreateInProgress())
        return IndexTask::Grade::Heavy;
    return IndexTask::Grade::Light;
}

bool TaskManager::enqueueCompensationTask(const QStringList &paths)
{
    if (paths.isEmpty()) {
        return false;
    }

    taskQueue.enqueue(createCompensationTaskItem(paths));
    qCInfo(logIndex) << "[TaskManager::enqueueCompensationTask] Queued directory compensation update for"
             << paths.size() << "path(s), primary:" << paths.first();

    recordIngestedFiles(paths.size());
    updateBacklogState();
    return true;
}

QStringList TaskManager::applyDirectoryMovePlans(const QHash<QString, QString> &movedFiles)
{
    const QList<TaskQueueUtils::DirectoryMovePlan> plans = TaskQueueUtils::buildDirectoryMovePlans(movedFiles);
    if (plans.isEmpty()) {
        return {};
    }

    QStringList compensationPaths;

    for (const TaskQueueUtils::DirectoryMovePlan &plan : plans) {
        const bool rewroteQueuedTasks = TaskQueueUtils::rewriteQueuedTasksForDirectoryMove(taskQueue,
                                                                                           plan.fromPath,
                                                                                           plan.toPath);
        if (rewroteQueuedTasks) {
            qCInfo(logIndex) << "[TaskManager::applyDirectoryMovePlans] Rewrote queued task paths for directory move:"
                     << plan.fromPath << "->" << plan.toPath;
        }

        if (!compensationPaths.contains(plan.toPath)) {
            compensationPaths.append(plan.toPath);
        }
    }

    return compensationPaths;
}
