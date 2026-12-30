// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "fsmonitorworker.h"

#include <dfm-search/searchengine.h>
#include <dfm-search/searchfactory.h>
#include <dfm-search/filenamesearchapi.h>

#include <QDir>
#include <QFileInfo>
#include <QCoreApplication>
#include <QMetaObject>
#include <QtConcurrent>
#include <QFuture>
#include "utils/indexutility.h"

#include <algorithm>
#include <QDebug>
#include "utils/loggerrules.h"

DFM_SEARCH_USE_NS

ANYTHING_INDEX_BEGIN_NAMESPACE

FSMonitorWorker::FSMonitorWorker(QObject *parent)
    : QObject(parent)
{
    // Default exclusion checker (excludes nothing)
    exclusionChecker = [](const QString &) { return false; };

    // Initialize future watcher
    futureWatcher = new QFutureWatcher<QStringList>(this);
    connect(futureWatcher, &QFutureWatcher<QStringList>::finished,
            this, &FSMonitorWorker::handleFastScanResult);
}

FSMonitorWorker::~FSMonitorWorker()
{
    if (futureWatcher && futureWatcher->isRunning()) {
        futureWatcher->cancel();
        futureWatcher->waitForFinished();
    }
}

void FSMonitorWorker::processDirectory(const QString &path)
{
    if (path.isEmpty() || !QFileInfo(path).isDir()) {
        return;
    }

    // Skip excluded directories
    if (exclusionChecker(path)) {
        return;
    }

    // Emit signal to add this directory to watch
    emit directoryToWatch(path);

    // Find subdirectories
    QDir dir(path);
    QFileInfoList entries = dir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot);

    if (!entries.isEmpty()) {
        QStringList subDirs;
        subDirs.reserve(entries.size());

        // Collect valid subdirectories
        for (const QFileInfo &info : std::as_const(entries)) {
            const QString &subPath = info.absoluteFilePath();
            if (info.isDir() && !info.isSymLink() && !exclusionChecker(subPath)) {
                subDirs << subPath;
            }
        }

        // Emit signal with found subdirectories
        if (!subDirs.isEmpty()) {
            emit subdirectoriesFound(subDirs);
        }
    }
}

void FSMonitorWorker::tryFastDirectoryScan()
{
    // Only allow one fast scan at a time
    if (fastScanInProgress) {
        qCWarning(logIndex) << "FSMonitorWorker: Fast directory scan already in progress, ignoring request";
        return;
    }

    qCInfo(logIndex) << "FSMonitorWorker: Starting fast directory scan (CLI-preferred)";
    fastScanInProgress = true;

    // Capture by value to avoid accessing destroyed object
    auto capturedMaxResults = maxResultsCount;
    auto capturedExclusionChecker = exclusionChecker;

    auto scanOperation = [capturedMaxResults, capturedExclusionChecker]() -> QStringList {
        // 旧逻辑为 status == "closed"（anything-daemon 未运行）时回退遍历。
        // watch 播种只要求索引"可作为数据源"（见
        // IndexUtility::isFileNameIndexUsableAsDataSource）：createInProgress /
        // disabled / 从未建成时回退遍历；恢复/重建 Update（updateInProgress）与
        // 事件积压（backlogExceeded）期间索引仅少量滞后，放行以免误入全盘遍历。
        // 上次 commit 之后新建的目录不在索引中，其 watch 缺口由全量任务对账，
        // 此处接受该近似以换取启动性能。
        if (!IndexUtility::isFileNameIndexUsableAsDataSource()) {
            qCWarning(logIndex) << "FSMonitorWorker: Cannot use fast directory scan, filename index not usable as data source";
            return {};
        }

        // Prefer CLI process; fallback to SearchEngine API on failure
        QStringList directories = fetchDirectoriesViaCli();
        if (directories.isEmpty()) {
            qCInfo(logIndex) << "FSMonitorWorker: CLI scan empty/failed, falling back to SearchEngine API";
            directories = fetchDirectoriesViaApi();
        }

        if (directories.isEmpty()) {
            return {};
        }

        // Shared post-processing: filter, sort by path length, truncate
        QStringList filtered;
        filtered.reserve(directories.size());
        for (const QString &path : std::as_const(directories)) {
            if (!capturedExclusionChecker(path)) {
                filtered << path;
            }
        }

        std::sort(filtered.begin(), filtered.end(),
                  [](const QString &a, const QString &b) {
                      return a.length() < b.length();
                  });

        if (filtered.size() > capturedMaxResults) {
            filtered = filtered.mid(0, capturedMaxResults);
        }

        return filtered;
    };

    // Start async operation
    QFuture<QStringList> future = QtConcurrent::run(scanOperation);
    futureWatcher->setFuture(future);
}

QStringList FSMonitorWorker::fetchDirectoriesViaCli()
{
    return SearchUtility::runCli({ "--type=filename",
                                   "--file-types=dir",
                                   "--max-results=500000",
                                   "--json",
                                   "",
                                   "/" });
}

QStringList FSMonitorWorker::fetchDirectoriesViaApi()
{
    constexpr int kQueryLimit = 500000;

    QObject holder;
    SearchEngine *engine = SearchFactory::createEngine(SearchType::FileName, &holder);
    SearchOptions options;
    options.setMaxResults(kQueryLimit);
    options.setSyncSearchTimeout(120);
    options.setSearchPath(QDir::rootPath());
    options.setSearchMethod(SearchMethod::Indexed);
    FileNameOptionsAPI fileNameOptions(options);
    fileNameOptions.setFileTypes({ Defines::kAnythingDirType });
    engine->setSearchOptions(options);
    SearchQuery query = SearchFactory::createQuery("", SearchQuery::Type::Simple);
    const SearchResultExpected &result = engine->searchSync(query);

    if (!result.hasValue() || result->isEmpty()) {
        return {};
    }

    QStringList directories;
    const auto &searchResults = result.value();
    directories.reserve(searchResults.size());
    for (const auto &dir : searchResults) {
        directories << dir.path();
    }

    qCInfo(logIndex) << "FSMonitorWorker: API scan found" << directories.size() << "directories";
    return directories;
}

void FSMonitorWorker::handleFastScanResult()
{
    const QStringList &directories = futureWatcher->result();
    bool success = !directories.isEmpty();

    if (success) {
        // Fast scan succeeded
        qCInfo(logIndex) << "FSMonitorWorker: Fast directory scan succeeded, found" << directories.size() << "directories";

        // Emit directories in batches to avoid overwhelming the main thread
        const int kBatchSize = 200;
        for (int i = 0; i < directories.size(); i += kBatchSize) {
            QStringList batch = directories.mid(i, kBatchSize);
            emit directoriesBatchToWatch(batch);
            QThread::msleep(100);
        }
    } else {
        // Fast scan failed
        qCInfo(logIndex) << "FSMonitorWorker: Fast directory scan failed, system will fall back to traditional scanning";
    }

    // Reset flag and signal completion
    fastScanInProgress = false;
    emit fastScanCompleted(success);
}

void FSMonitorWorker::setExclusionChecker(const std::function<bool(const QString &)> &checker)
{
    if (checker) {
        exclusionChecker = checker;
    }
}

void FSMonitorWorker::setMaxFastScanResults(int max)
{
    if (max > 0) {
        maxResultsCount = max;
    }
}

ANYTHING_INDEX_END_NAMESPACE
