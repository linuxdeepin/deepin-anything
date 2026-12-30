// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef TASKHANDLER_H
#define TASKHANDLER_H

#include "index_global.h"
#include "core/indexcontext.h"
#include "fileprovider.h"

#include "utils/taskstate.h"

#include <QString>
#include <functional>
#include <QMetaType>
#include <memory>

ANYTHING_INDEX_BEGIN_NAMESPACE

struct HandlerResult
{
    bool success { false };
    bool interrupted { false };
    bool paused { false };
    bool useAnything { false };
    bool fatal { false };
    bool indexChanged { false };
    QStringList remainingFiles {};
};

using TaskHandler = std::function<HandlerResult(const QString &path, TaskState &state)>;

// 工厂函数，返回具体的任务处理器
namespace TaskHandlers {
TaskHandler CreateIndexHandler(const IndexContext &context);

/// 所有 Update 统一执行 reconcile-on-scan：遍历时用 seen 位图标记已见文档，
/// 完整遍历成功后清理未 seen 条目（不存在/策略失效/超出 scope/黑名单）。
TaskHandler UpdateIndexHandler(const IndexContext &context);

/// 多根路径版本：一次任务内共享 reader/writer 与 seen 位图，所有根遍历完成后统一
/// 执行未 seen 条目清理（避免按根重复遍历索引/错误清理其他根）。
TaskHandler UpdateIndexHandler(const IndexContext &context, const QStringList &paths);

/// Handler for resuming an interrupted Create task. Skips stale-entry reconciliation (create incomplete), uses cached
/// file list + checkpoint from IndexStateStore when available, or falls back to BFS.
/// Only selected by TaskManager when createInProgress is true.
TaskHandler CreateResumeHandler(const IndexContext &context);

// 文件列表任务处理器
TaskHandler CreateOrUpdateFileListHandler(const IndexContext &context, const QStringList &fileList);
TaskHandler RemoveFileListHandler(const IndexContext &context, const QStringList &fileList);   // 待实现的删除索引接口

// 创建文件提供者
std::unique_ptr<FileProvider> createFileProvider(const IndexContext &context, const QString &path);
std::unique_ptr<FileProvider> createFileListProvider(const IndexContext &context, const QStringList &fileList);
TaskHandler MoveFileListHandler(const IndexContext &context, const QHash<QString, QString> &movedFiles);
}

ANYTHING_INDEX_END_NAMESPACE

Q_DECLARE_METATYPE(ANYTHING_INDEX_NAMESPACE::HandlerResult)

#endif   // TASKHANDLER_H
