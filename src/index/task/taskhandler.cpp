// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "taskhandler.h"
#include "document/builderoptions.h"
#include "fileprovider.h"
#include "indexcontentmigrator.h"
#include "progressnotifier.h"
#include "moveprocessor.h"
#include "utils/scopeguard.h"
#include "utils/indexutility.h"
#include "utils/textindexconfig.h"
#include "utils/pathexcludematcher.h"

#include <dfm-search/searchfactory.h>
#include <dfm-search/filenamesearchapi.h>

#include <lucene++/LuceneHeaders.h>
#include <FileUtils.h>
#include <FilterIndexReader.h>
#include <FuzzyQuery.h>
#include <MapFieldSelector.h>
#include <QueryWrapperFilter.h>

#include <QDir>
#include <QDateTime>
#include <QDebug>
#include "utils/loggerrules.h"

ANYTHING_INDEX_USE_NAMESPACE

using namespace Lucene;
DFM_SEARCH_USE_NS
namespace {

std::unique_ptr<FileProvider> createAnythingFileProvider(const IndexContext &context, const QString &path)
{
    if (!IndexUtility::isIndexWithAnything(path) || !context.profile().supportsAnything()) {
        return nullptr;
    }

    const auto anythingOptions = context.profile().anythingSearchOptions();

    qCDebug(logIndex) << "[TaskHandlers::createAnythingFileProvider] Attempting to use ANYTHING for profile:"
              << context.profile().id() << "path:" << path
              << "file types:" << anythingOptions.fileTypes
              << "file extensions:" << anythingOptions.fileExtensions;

    // Prefer CLI process for file listing; fallback to SearchEngine API on failure
    QStringList cliArgs = { "--type=filename", "--method=indexed", "--json", "", "/" };
    if (!anythingOptions.fileTypes.isEmpty()) {
        cliArgs << QString("--file-types=%1").arg(anythingOptions.fileTypes.join(","));
    }
    if (!anythingOptions.fileExtensions.isEmpty()) {
        cliArgs << QString("--file-extensions=%1").arg(anythingOptions.fileExtensions.join(","));
    }
    if (TextIndexConfig::instance().indexHiddenFiles()) {
        cliArgs << "--include-hidden";
    }

    const QStringList cliPaths = SearchUtility::runCli(cliArgs);
    if (!cliPaths.isEmpty()) {
        SearchResultList cliResults;
        cliResults.reserve(cliPaths.size());
        for (const QString &p : cliPaths) {
            cliResults.append(SearchResult(p));
        }
        qCInfo(logIndex) << "[TaskHandlers::createAnythingFileProvider] CLI succeeded, obtained"
                 << cliResults.size() << "file listings for profile:" << context.profile().id();
        return std::make_unique<DirectFileListProvider>(cliResults);
    }

    qCInfo(logIndex) << "[TaskHandlers::createAnythingFileProvider] CLI scan empty/failed,"
             << "falling back to SearchEngine API for profile:" << context.profile().id();

    QObject holder;
    SearchEngine *engine = SearchFactory::createEngine(SearchType::FileName, &holder);
    if (!engine) {
        qCWarning(logIndex) << "[TaskHandlers::createAnythingFileProvider] Failed to create ANYTHING search engine for profile:"
                    << context.profile().id();
        return nullptr;
    }

    SearchOptions options;
    options.setSyncSearchTimeout(120);
    options.setSearchPath(QDir::rootPath());
    options.setSearchMethod(SearchMethod::Indexed);
    options.setIncludeHidden(TextIndexConfig::instance().indexHiddenFiles());

    FileNameOptionsAPI fileNameOptions(options);
    if (!anythingOptions.fileTypes.isEmpty()) {
        fileNameOptions.setFileTypes(anythingOptions.fileTypes);
    }
    if (!anythingOptions.fileExtensions.isEmpty()) {
        fileNameOptions.setFileExtensions(anythingOptions.fileExtensions);
    }
    engine->setSearchOptions(options);

    SearchQuery query = SearchFactory::createQuery("", SearchQuery::Type::Simple);
    const SearchResultExpected &result = engine->searchSync(query);
    if (!result.hasValue() || result->isEmpty()) {
        qCWarning(logIndex) << "[TaskHandlers::createAnythingFileProvider] ANYTHING returned no results for profile:"
                    << context.profile().id();
        return nullptr;
    }

    qCInfo(logIndex) << "[TaskHandlers::createAnythingFileProvider] Successfully obtained file listings from ANYTHING for profile:"
             << context.profile().id() << "count:" << result.value().count();
    return std::make_unique<DirectFileListProvider>(result.value());
}

PathExcludeMatcher createExcludeMatcherForProfile(const IndexProfile &profile)
{
    const auto &filterPolicy = profile.filterPolicy();
    if (filterPolicy.blacklistProvider) {
        return PathExcludeMatcher(filterPolicy.blacklistProvider());
    }
    return PathExcludeMatcher::createForIndex();
}   // namespace

class ProgressReporter
{
public:
    explicit ProgressReporter(IndexWriterPtr writer = nullptr)
        : processedCount(0),
          totalCount(0),
          lastReportTime(QDateTime::currentDateTime()),
          m_writer(writer),
          m_batchCommitInterval(TextIndexConfig::instance().batchCommitInterval()),
          m_lastCommitCount(0)
    {
        qCDebug(logIndex) << "[ProgressReporter] Initialized progress reporter with batch commit interval:" << m_batchCommitInterval;
    }

    ~ProgressReporter()
    {
        // 确保最后一次进度能够显示
        emit ProgressNotifier::instance()->progressChanged(processedCount, totalCount);
        qCDebug(logIndex) << "[ProgressReporter] Final progress report - processed:" << processedCount
                  << "total:" << totalCount << "indexChanged:" << m_indexChanged;

        // 如果有未提交的更改，进行最后一次提交
        if (m_writer && processedCount > m_lastCommitCount) {
            try {
                m_writer->commit();
                qCDebug(logIndex) << "[ProgressReporter] Final batch commit completed - processed:" << processedCount;
            } catch (const std::exception &e) {
                qCWarning(logIndex) << "[ProgressReporter] Final batch commit failed:" << e.what();
            } catch (...) {
                qCWarning(logIndex) << "[ProgressReporter] Final batch commit failed with unknown exception";
            }
        }
    }

    void setTotal(qint64 count)
    {
        totalCount = count;
        qCInfo(logIndex) << "[ProgressReporter::setTotal] Total count set to:" << count;
    }

    void setProcessedCount(qint64 count)
    {
        processedCount = count;
        m_lastCommitCount = count;
    }

    void increment()
    {
        ++processedCount;

        // Commit using the existing file-count boundary. The destructor provides
        // the final commit for small incremental tasks.
        const bool countThresholdReached = (processedCount - m_lastCommitCount) >= m_batchCommitInterval;

        if (m_writer && countThresholdReached) {
            try {
                m_writer->commit();
                m_lastCommitCount = processedCount;
                qCDebug(logIndex) << "[ProgressReporter::increment] Batch commit completed at count:" << processedCount;
            } catch (const std::exception &e) {
                qCWarning(logIndex) << "[ProgressReporter::increment] Batch commit failed at count:" << processedCount
                            << "error:" << e.what();
            } catch (...) {
                qCWarning(logIndex) << "[ProgressReporter::increment] Batch commit failed with unknown exception at count:" << processedCount;
            }
        }

        // 检查是否经过了足够的时间间隔(1秒)
        QDateTime now = QDateTime::currentDateTime();
        if (lastReportTime.msecsTo(now) >= 1000) {   // 1000ms = 1s
            emit ProgressNotifier::instance()->progressChanged(processedCount, totalCount);
            lastReportTime = now;
            // 避免高频日志，只在特定间隔打印
            if (processedCount % 1000 == 0 || processedCount == totalCount) {
                qCDebug(logIndex) << "[ProgressReporter::increment] Progress update - processed:" << processedCount
                          << "total:" << totalCount;
            }
        }
    }

    void markIndexChanged()
    {
        m_indexChanged = true;
    }

    bool indexChanged() const
    {
        return m_indexChanged;
    }

private:
    qint64 processedCount;
    qint64 totalCount;
    QDateTime lastReportTime;
    IndexWriterPtr m_writer;
    int m_batchCommitInterval;
    qint64 m_lastCommitCount;
    bool m_indexChanged { false };
};

// 目录遍历相关函数
using FileHandler = std::function<void(const QString &path)>;

DocumentPtr createFileDocument(const IndexContext &context, const QString &file,
                               const IndexContentMigrator *migrator = nullptr)
{
    try {
        if (!context.documentBuilder()) {
            qCCritical(logIndex) << "[createFileDocument] Missing document builder for profile:" << context.profile().id();
            return nullptr;
        }

        // filename profile 无内容提取（extractor() == nullptr）：直接用空文本构建文档，
        // 跳过 ProcessExtractor::extract（避免全盘遍历逐文件读内容）。FileNameDocumentBuilder
        // 忽略 text 参数，仅依据文件元数据构建。
        if (!context.extractor()) {
            BuilderOptions options;
            return context.documentBuilder()->build(file, QString(), options);
        }

        const int truncationSizeMB = context.profile().maxFileTruncationSizeMB();
        const size_t maxBytes = static_cast<size_t>(truncationSizeMB) * 1024 * 1024;

        BuilderOptions options;
        IndexExtractionResult extraction;

        // Checksum-based deduplication (profile decides whether to support it)
        options.checksum = context.profile().computeChecksum(file);
        if (!options.checksum.isEmpty()) {
            const QString cachedText = context.profile().lookupCachedText(options.checksum);
            if (!cachedText.isEmpty()) {
                qCInfo(logIndex) << "[createFileDocument] Text cache hit for:" << file
                         << "profile:" << context.profile().id()
                         << "checksum:" << options.checksum;
                extraction = { .success = true,
                               .text = cachedText,
                               .error = {},
                               .checksum = options.checksum,
                               .deduplicated = true };
            }
        }

        // If cache did not provide text, try content migration from old index
        if (!extraction.deduplicated && migrator && migrator->isActive()) {
            const auto migratedContent = migrator->lookupContent(file);
            if (migratedContent.has_value()) {
                extraction = { .success = true,
                               .text = *migratedContent,
                               .error = {},
                               .checksum = options.checksum,
                               .deduplicated = true };
            }
        }

        // If neither cache nor migration provided text, perform normal extraction
        if (!extraction.deduplicated) {
            extraction = context.extractor()->extract(file, maxBytes);
            if (!extraction.success) {
                qCInfo(logIndex) << "[createFileDocument] Failed to extract content from file:" << file
                         << "profile:" << context.profile().id()
                         << "error:" << extraction.error;
            }
            extraction.checksum = options.checksum;
        }

        return context.documentBuilder()->build(file, extraction.text, options);
    } catch (const LuceneException &e) {
        qCWarning(logIndex) << "[createFileDocument] Create document failed with Lucene exception:" << file
                    << "error:" << QString::fromStdWString(e.getError());
    } catch (const std::exception &e) {
        qCWarning(logIndex) << "[createFileDocument] Create document failed with exception:" << file
                    << "error:" << e.what();
    } catch (...) {
        qCWarning(logIndex) << "[createFileDocument] Create document failed with unknown exception:" << file;
    }

    // 发生异常时返回一个空的基本文档，防止调用方受到影响
    try {
        DocumentPtr basicDoc = context.documentBuilder()->build(file, QString());
        qCDebug(logIndex) << "[createFileDocument] Created basic document without content for:" << file;
        return basicDoc;
    } catch (...) {
        qCCritical(logIndex) << "[createFileDocument] Failed to create even a basic document for:" << file;
        return nullptr;   // 最坏情况，返回空指针，调用方需要检查
    }
}

FieldSelectorPtr createModifyTimeSelector(const IndexProfile &profile)
{
    Collection<String> fieldsToLoad = Collection<String>::newInstance();
    fieldsToLoad.add(profile.modifyTimeField());
    return newLucene<MapFieldSelector>(fieldsToLoad);
}

bool checkNeedUpdate(const IndexContext &context, const QString &file, const IndexReaderPtr &reader,
                     const FieldSelectorPtr &mtimeSelector, bool *needAdd, int32_t *existingDocId,
                     bool *fileExistsOut = nullptr)
{
    if (existingDocId)
        *existingDocId = -1;
    if (fileExistsOut)
        *fileExistsOut = false;
    try {
        TermPtr pathTerm = newLucene<Term>(context.profile().pathField(), file.toStdWString());
        TermDocsPtr termDocs = reader->termDocs(pathTerm);
        int32_t docId = -1;
        while (termDocs && termDocs->next()) {
            const int32_t d = termDocs->doc();
            if (!reader->isDeleted(d)) {
                docId = d;
                break;
            }
        }
        if (docId < 0) {
            if (needAdd)
                *needAdd = true;
            return true;
        }
        if (existingDocId)
            *existingDocId = docId;

        DocumentPtr doc = reader->document(docId, mtimeSelector);
        if (!doc)
            return false;

        QFileInfo fileInfo(file);
        const bool exists = fileInfo.exists();
        if (fileExistsOut)
            *fileExistsOut = exists;
        if (!exists) {
            qCDebug(logIndex) << "[checkNeedUpdate] File no longer exists:" << file;
            return false;
        }

        if (!context.profile().supportsModifiedTimestampCheck()) {
            return true;
        }

        const QDateTime modifyTime = fileInfo.lastModified();
        const QString modifyEpoch = QString::number(modifyTime.toSecsSinceEpoch());
        const String &storeTime = doc->get(context.profile().modifyTimeField());

        bool needsUpdate = modifyEpoch.toStdWString() != storeTime;
        if (needsUpdate) {
            qCDebug(logIndex) << "[checkNeedUpdate] File needs update:" << file
                      << "stored time:" << QString::fromStdWString(storeTime)
                      << "current time:" << modifyEpoch;
        }
        return needsUpdate;
    } catch (const LuceneException &e) {
        qCWarning(logIndex) << "[checkNeedUpdate] Check update failed with Lucene exception:" << file
                    << "error:" << QString::fromStdWString(e.getError());
        return false;
    } catch (const std::exception &e) {
        qCWarning(logIndex) << "[checkNeedUpdate] Check update failed with exception:" << file
                    << "error:" << e.what();
        return false;
    } catch (...) {
        qCWarning(logIndex) << "[checkNeedUpdate] Check update failed with unknown exception:" << file;
        return false;
    }
}

bool shouldSkipExcludedFile(const QString &path, const PathExcludeMatcher &excludeMatcher)
{
    const QFileInfo fileInfo(path);
    const QString fileDir = fileInfo.absolutePath();
    if (excludeMatcher.shouldExclude(fileDir)) {
        qCDebug(logIndex) << "[shouldSkipExcludedFile] Skipping blacklisted file:" << path
                  << "(directory:" << fileDir << "matches blacklist)";
        return true;
    }

    return false;
}

void processFile(const IndexContext &context, const QString &path, const PathExcludeMatcher &excludeMatcher,
                 const IndexWriterPtr &writer, ProgressReporter *reporter,
                 const IndexContentMigrator *migrator = nullptr)
{
    try {
        if (!context.profile().isCandidateFile(path))
            return;
        if (shouldSkipExcludedFile(path, excludeMatcher))
            return;
#ifdef QT_DEBUG
        qCDebug(logIndex) << "Adding [" << path << "]";
#endif
        DocumentPtr doc = createFileDocument(context, path, migrator);
        if (!doc) {
            qCWarning(logIndex) << "[processFile] Failed to create document for:" << path;
            return;
        }
        writer->addDocument(doc);
        if (reporter) {
            reporter->markIndexChanged();
            reporter->increment();
        }
    } catch (const LuceneException &e) {
        qCWarning(logIndex) << "[processFile] Process file failed with Lucene exception:" << path
                    << "error:" << QString::fromStdWString(e.getError());
    } catch (const std::exception &e) {
        qCWarning(logIndex) << "[processFile] Process file failed with exception:" << path
                    << "error:" << e.what();
    } catch (...) {
        qCWarning(logIndex) << "[processFile] Process file failed with unknown exception:" << path;
    }
}

void updateFile(const IndexContext &context, const QString &path, const PathExcludeMatcher &excludeMatcher,
                const IndexReaderPtr &reader,
                const IndexWriterPtr &writer, ProgressReporter *reporter,
                const IndexContentMigrator *migrator = nullptr,
                const OpenBitSetPtr &seen = nullptr,
                bool authoritativeTraversal = true,
                const FieldSelectorPtr &mtimeSelector = nullptr)
{
    try {
        if (!context.profile().isCandidateFile(path))
            return;
        if (shouldSkipExcludedFile(path, excludeMatcher))
            return;

        FieldSelectorPtr selector = mtimeSelector;
        if (!selector)
            selector = createModifyTimeSelector(context.profile());

        bool needAdd = false;
        int32_t existingDocId = -1;
        bool fileExists = false;
        const bool needsUpdate = checkNeedUpdate(context, path, reader, selector, &needAdd, &existingDocId, &fileExists);

        if (seen && existingDocId >= 0) {
            // 权威遍历（BFS）以 lstat 看到的条目为准，dangling symlink 等也要标记 seen；
            // 非权威列表（DirectFileList）中的 ghost 路径不能保护对应旧文档。
            if (authoritativeTraversal || fileExists)
                seen->fastSet(existingDocId);
        }

        if (needsUpdate) {
            if (needAdd && !authoritativeTraversal && !QFileInfo(path).exists()) {
                // 非权威文件列表可能包含 filename 索引的 ghost 路径，禁止为其新建文档
                qCDebug(logIndex) << "[updateFile] Skipping add for nonexistent path from non-authoritative provider:" << path;
                if (reporter) {
                    reporter->increment();
                }
                return;
            }

            DocumentPtr doc = createFileDocument(context, path, migrator);
            if (!doc) {
                qCWarning(logIndex) << "[updateFile] Failed to create document for:" << path;
                return;
            }

            if (needAdd) {
#ifdef QT_DEBUG
                qCDebug(logIndex) << "Adding [" << path << "]";
#endif
                writer->addDocument(doc);
            } else {
                qCDebug(logIndex) << "[updateFile] Updating existing file:" << path;
                TermPtr term = newLucene<Term>(context.profile().pathField(), path.toStdWString());
                writer->updateDocument(term, doc);
            }

            if (reporter) {
                reporter->markIndexChanged();
                reporter->increment();
            }
        } else {
            if (reporter) {
                reporter->increment();
            }
        }
    } catch (const LuceneException &e) {
        qCWarning(logIndex) << "[updateFile] Update file failed with Lucene exception:" << path
                    << "error:" << QString::fromStdWString(e.getError());
    } catch (const std::exception &e) {
        qCWarning(logIndex) << "[updateFile] Update file failed with exception:" << path
                    << "error:" << e.what();
    } catch (...) {
        qCWarning(logIndex) << "[updateFile] Update file failed with unknown exception:" << path;
    }
}

void removeFile(const IndexContext &context, const QString &path, const IndexWriterPtr &writer, ProgressReporter *reporter)
{
    try {
#ifdef QT_DEBUG
        qCDebug(logIndex) << "Remove [" << path << "]";
#endif
        TermPtr term = newLucene<Term>(context.profile().pathField(), path.toStdWString());
        writer->deleteDocuments(term);
        if (reporter) {
            reporter->markIndexChanged();
            reporter->increment();
        }
    } catch (const LuceneException &e) {
        qCWarning(logIndex) << "[removeFile] Remove file failed with Lucene exception:" << path
                    << "error:" << QString::fromStdWString(e.getError());
    } catch (const std::exception &e) {
        qCWarning(logIndex) << "[removeFile] Remove file failed with exception:" << path
                    << "error:" << e.what();
    } catch (...) {
        qCWarning(logIndex) << "[removeFile] Remove file failed with unknown exception:" << path;
    }
}

bool isPathUnderAnyPrefix(const QString &path, const QStringList &prefixes)
{
    for (const QString &prefix : prefixes) {
        if (path == prefix)
            return true;
        if (prefix == QLatin1String("/")) {
            if (path.startsWith(QLatin1Char('/')))
                return true;
        } else if (path.startsWith(prefix + QLatin1Char('/'))) {
            return true;
        }
    }
    return false;
}

// 扫描完成后，对未在本次遍历中出现（seen 未置位）的 live 文档逐条按原 cleanup 口径验证：
// 文件不存在、不在 scope、非候选文件、命中黑名单目录才删除；不可确认的遍历前缀保护保留。
int reconcileUnseenDocuments(const IndexContext &context, const IndexReaderPtr &reader,
                             const IndexWriterPtr &writer, const OpenBitSetPtr &seen,
                             const IndexProfile::ScopeChecker &scopeChecker,
                             const PathExcludeMatcher &excludeMatcher,
                             const QStringList &protectedPrefixes,
                             TaskState &running, ProgressReporter *reporter)
{
    int removedCount = 0;
    try {
        if (!reader || !writer || !seen) {
            qCWarning(logIndex) << "[reconcileUnseenDocuments] Invalid reader/writer/seen set";
            return 0;
        }

        Collection<String> fieldsToLoad = Collection<String>::newInstance();
        fieldsToLoad.add(context.profile().pathField());
        FieldSelectorPtr pathSelector = newLucene<MapFieldSelector>(fieldsToLoad);

        const int32_t maxDoc = reader->maxDoc();
        for (int32_t docId = 0; docId < maxDoc; ++docId) {
            if ((docId & 0xFFF) == 0 && (!running.isRunning() || running.isPauseRequested()))
                break;
            if (reader->isDeleted(docId))
                continue;
            if (seen->get(docId))
                continue;

            DocumentPtr doc = reader->document(docId, pathSelector);
            if (!doc) {
                qCWarning(logIndex) << "[reconcileUnseenDocuments] Null document at docId:" << docId;
                continue;
            }
            String pathValue = doc->get(context.profile().pathField());
            if (pathValue.empty()) {
                qCWarning(logIndex) << "[reconcileUnseenDocuments] Empty path at docId:" << docId;
                continue;
            }

            QString filePath = QString::fromStdWString(pathValue);
            if (isPathUnderAnyPrefix(filePath, protectedPrefixes)) {
                qCDebug(logIndex) << "[reconcileUnseenDocuments] Keeping doc under unverified prefix:" << filePath;
                continue;
            }

            bool shouldDelete = false;
            QFileInfo fileInfo(filePath);
            if (!fileInfo.exists()) {
                shouldDelete = true;
            } else if (!scopeChecker || !scopeChecker(filePath)
                       || !context.profile().isCandidateFile(filePath)) {
                shouldDelete = true;
            } else if (excludeMatcher.shouldExclude(fileInfo.absolutePath())) {
                qCDebug(logIndex) << "[reconcileUnseenDocuments] Removing blacklisted file from index:" << filePath;
                shouldDelete = true;
            }

            if (!shouldDelete)
                continue;

            try {
                TermPtr term = newLucene<Term>(context.profile().pathField(), pathValue);
                writer->deleteDocuments(term);
                removedCount++;
            } catch (const std::exception &e) {
                qCWarning(logIndex) << "[reconcileUnseenDocuments] Failed to delete document:" << filePath
                                    << "error:" << e.what();
            } catch (...) {
                qCWarning(logIndex) << "[reconcileUnseenDocuments] Failed to delete document with unknown exception:"
                                    << filePath;
            }
        }

        if (removedCount > 0) {
            qCInfo(logIndex) << "[reconcileUnseenDocuments] Removed" << removedCount
                             << "stale entries from index";
            if (reporter) {
                reporter->markIndexChanged();
            }
        }
    } catch (const LuceneException &e) {
        qCWarning(logIndex) << "[reconcileUnseenDocuments] Failed with Lucene exception:"
                            << QString::fromStdWString(e.getError());
    } catch (const std::exception &e) {
        qCWarning(logIndex) << "[reconcileUnseenDocuments] Failed with exception:" << e.what();
    } catch (...) {
        qCWarning(logIndex) << "[reconcileUnseenDocuments] Failed with unknown exception";
    }
    return removedCount;
}

// 移除目录下所有文件的索引
void removeDirectoryIndex(const IndexContext &context, const QString &dirPath, const IndexWriterPtr &writer,
                          const IndexReaderPtr &reader, ProgressReporter *reporter)
{
    try {
        qCInfo(logIndex) << "[removeDirectoryIndex] Removing directory index for:" << dirPath;

        SearcherPtr searcher = newLucene<IndexSearcher>(reader);

        // 使用 TermQuery 在 ancestor_paths 字段上进行精确匹配
        // ancestor_paths 字段存储了文件的所有祖先路径（不带尾部斜杠）
        // 利用此字段可以避免 PrefixQuery 的字典树扫描，显著提升性能
        TermQueryPtr ancestorQuery = newLucene<TermQuery>(
                newLucene<Term>(context.profile().ancestorPathsField(), dirPath.toStdWString()));

        TopDocsPtr allDocs = searcher->search(ancestorQuery, reader->maxDoc());

        // 检查allDocs是否有效
        if (!allDocs) {
            qCWarning(logIndex) << "[removeDirectoryIndex] Search returned null result for directory:" << dirPath;
            return;
        }

        if (allDocs->totalHits > 0) {
            qCInfo(logIndex) << "[removeDirectoryIndex] Found" << allDocs->totalHits
                     << "documents to remove from directory:" << dirPath;
        } else {
            qCDebug(logIndex) << "[removeDirectoryIndex] No documents found for directory:" << dirPath;
            return;
        }

        // 直接批量删除所有匹配的文档
        // writer->deleteDocuments(Query) 会删除所有匹配该查询的文档
        // 相比逐个删除，这种方式性能更高且原子性更好
        int32_t deleteCount = allDocs->totalHits;
        writer->deleteDocuments(ancestorQuery);

        if (reporter) {
            reporter->markIndexChanged();
        }

        // 更新进度报告
        if (reporter) {
            for (int32_t i = 0; i < deleteCount; ++i) {
                reporter->increment();
            }
        }

        qCDebug(logIndex) << "[removeDirectoryIndex] Successfully removed" << deleteCount
                  << "documents from index for directory:" << dirPath;
    } catch (const LuceneException &e) {
        qCWarning(logIndex) << "[removeDirectoryIndex] Remove directory index failed with Lucene exception:" << dirPath
                    << "error:" << QString::fromStdWString(e.getError());
    } catch (const std::exception &e) {
        qCWarning(logIndex) << "[removeDirectoryIndex] Remove directory index failed with exception:" << dirPath
                    << "error:" << e.what();
    } catch (...) {
        qCWarning(logIndex) << "[removeDirectoryIndex] Remove directory index failed with unknown exception:" << dirPath;
    }
}

/// RAII wrapper that opens IndexReader + IndexWriter on construction and closes them on destruction.
/// Eliminates duplicated ScopeGuard boilerplate across handler lambdas.
struct IndexAccessor
{
    IndexReaderPtr reader;
    IndexWriterPtr writer;

    IndexAccessor(const QString &indexDir, const IndexContext &context)
    {
        reader = IndexReader::open(FSDirectory::open(indexDir.toStdWString()), true);
        writer = newLucene<IndexWriter>(
                FSDirectory::open(indexDir.toStdWString()),
                boost::static_pointer_cast<Lucene::Analyzer>(context.profile().createAnalyzer()),
                false,
                IndexWriter::MaxFieldLengthUNLIMITED);
    }

    ~IndexAccessor()
    {
        try {
            if (reader) reader->close();
        } catch (...) {
            qCWarning(logIndex) << "[IndexAccessor] Exception closing index reader";
        }
        try {
            if (writer) writer->close();
        } catch (...) {
            qCWarning(logIndex) << "[IndexAccessor] Exception closing index writer";
        }
    }
};

/// Result of resolving the file list for a Create-resume task.
struct CreateResumeFileList
{
    QStringList fileList;
    int checkpoint { 0 };
    bool useAnything { false };
    bool hasFileList { false };   // true = fileList 可直接迭代; false = 需走 BFS traverse
};

/**
 * @brief 为 Create 续建任务解析文件列表和检查点
 * @param context 索引上下文
 * @param path 索引根路径
 * @param running 任务运行状态（用于 provider traverse 中的暂停检查）
 * @param createInProgress 是否处于 Create 续建模式
 * @return 解析结果，包含文件列表、检查点偏移和来源标记
 *
 * 解析优先级：
 * 1. 若 createInProgress 且 stateStore 中已有缓存列表，直接使用缓存 + checkpoint
 * 2. 否则通过 createFileProvider 获取文件列表
 *    - DirectFileListProvider (ANYTHING)：提取路径列表并缓存到 stateStore
 *    - FileSystemProvider (BFS)：返回 hasFileList=false，调用方需自行 traverse
 */
CreateResumeFileList resolveFileListForCreateResume(const IndexContext &context, const QString &path,
                                                    bool createInProgress)
{
    CreateResumeFileList resolved;

    if (createInProgress && context.stateStore()) {
        resolved.fileList = context.stateStore()->createFileListCache();
        resolved.checkpoint = context.stateStore()->createCheckpoint();
    }

    if (!resolved.fileList.isEmpty()) {
        resolved.useAnything = true;
        resolved.hasFileList = true;
        return resolved;
    }

    auto provider = TaskHandlers::createFileProvider(context, path);
    if (!provider) {
        qCCritical(logIndex) << "[resolveFileListForCreateResume] Failed to create file provider for path:" << path;
        return resolved;
    }

    if (provider->name() == "DirectFileListProvider") {
        resolved.useAnything = true;
        resolved.hasFileList = true;
        auto *directProvider = static_cast<DirectFileListProvider *>(provider.get());
        resolved.fileList = directProvider->filePaths();
        if (createInProgress && context.stateStore()) {
            context.stateStore()->setCreateFileListCache(resolved.fileList);
            context.stateStore()->setCreateCheckpoint(0);
            qCInfo(logIndex) << "[resolveFileListForCreateResume] Cached" << resolved.fileList.size()
                     << "files from ANYTHING for Create resume";
        }
    }

    return resolved;
}

/**
 * @brief 使用检查点偏移迭代处理文件列表，每个文件调用 updateFile
 * @param context 索引上下文
 * @param fileList 待处理的文件路径列表
 * @param checkpoint 起始偏移（跳过前 checkpoint 个文件）
 * @param createInProgress 是否处于 Create 续建模式（决定是否更新 checkpoint）
 * @param excludeMatcher 黑名单匹配器
 * @param reader 索引读取器
 * @param writer 索引写入器
 * @param reporter 进度报告器
 * @param migrator 旧索引内容迁移器
 * @param running 任务运行状态（用于暂停/中断检查）
 *
 * 遍历 fileList[checkpoint..end)，逐文件调用 updateFile。
 * 若 createInProgress，每处理一个文件更新 stateStore 中的 checkpoint。
 * 遇到暂停请求或中断时立即退出循环。
 */
void processFileListWithCheckpoint(const IndexContext &context, const QStringList &fileList,
                                   int checkpoint, bool createInProgress,
                                   const PathExcludeMatcher &excludeMatcher,
                                   const IndexReaderPtr &reader, const IndexWriterPtr &writer,
                                   ProgressReporter &reporter, const IndexContentMigrator &migrator,
                                   TaskState &running)
{
    int fileIndex = checkpoint;
    for (int i = checkpoint; i < fileList.size(); ++i) {
        if (!running.isRunning() || running.isPauseRequested()) {
            qCInfo(logIndex) << "[processFileListWithCheckpoint] Processing interrupted at index" << i;
            break;
        }
        updateFile(context, fileList[i], excludeMatcher, reader, writer, &reporter,
                   migrator.isActive() ? &migrator : nullptr);
        if (createInProgress && context.stateStore())
            context.stateStore()->setCreateCheckpoint(++fileIndex);
    }
}

}   // namespace

// 创建文件提供者
std::unique_ptr<FileProvider> TaskHandlers::createFileProvider(const IndexContext &context, const QString &path)
{
    if (auto provider = createAnythingFileProvider(context, path)) {
        return provider;
    }

    qCInfo(logIndex) << "[TaskHandlers::createFileProvider] Using FileSystemProvider for path:" << path;
    return std::make_unique<FileSystemProvider>(context.profile(), path);
}

// 创建文件列表提供者
std::unique_ptr<FileProvider> TaskHandlers::createFileListProvider(const IndexContext &context, const QStringList &fileList)
{
    qCInfo(logIndex) << "[TaskHandlers::createFileListProvider] Creating file list provider with" << fileList.size() << "files";
    return std::make_unique<MixedPathListProvider>(context.profile(), fileList);
}

// 公开的任务处理函数实现
TaskHandler TaskHandlers::CreateIndexHandler(const IndexContext &context)
{
    return [context](const QString &path, TaskState &running) -> HandlerResult {
        qCInfo(logIndex) << "[CreateIndexHandler] Starting index creation for path:" << path;

        HandlerResult result { false, false, false };
        QDir dir;
        if (!dir.exists(path)) {
            qCCritical(logIndex) << "[CreateIndexHandler] Source directory doesn't exist:" << path;
            return result;
        }

        QString indexDir = context.profile().indexDirectory();

        try {
            // 尝试从旧索引迁移内容（版本升级时避免重新提取）
            IndexContentMigrator migrator;
            migrator.prepare(indexDir, context.profile());

            // ensure index directory exists (prepare() may have renamed it away)
            if (!dir.exists(indexDir)) {
                if (!dir.mkpath(indexDir)) {
                    qCCritical(logIndex) << "[CreateIndexHandler] Unable to create index directory:" << indexDir;
                    return result;
                }
                qCInfo(logIndex) << "[CreateIndexHandler] Created index directory:" << indexDir;
            }

            // prepare() 可能将旧索引目录重命名为 .old，导致 status 文件随旧目录被移走。
            // 在新目录确认存在后重新保存 status（含 createInProgress），防止进程中途退出后
            // 重启误判为 Light 级 Update。
            if (migrator.isActive() && context.stateStore()) {
                context.stateStore()->saveIndexStatus(QDateTime::currentDateTime());
                context.stateStore()->setCreateInProgress(true);
                qCInfo(logIndex) << "[CreateIndexHandler] Re-saved index status (with createInProgress) after migration rename";
            }

            IndexWriterPtr writer = newLucene<IndexWriter>(
                    FSDirectory::open(indexDir.toStdWString()),
                    boost::static_pointer_cast<Lucene::Analyzer>(context.profile().createAnalyzer()),
                    true,
                    IndexWriter::MaxFieldLengthUNLIMITED);

            // 添加 writer 的 ScopeGuard
            ScopeGuard writerCloser([&writer]() {
                try {
                    if (writer) {
                        writer->close();
                        qCDebug(logIndex) << "[CreateIndexHandler] Index writer closed successfully";
                    }
                } catch (...) {
                    qCWarning(logIndex) << "[CreateIndexHandler] Exception occurred while closing index writer";
                }
            });

            qCInfo(logIndex) << "[CreateIndexHandler] Index writer initialized, target directory:" << indexDir;

            writer->deleteAll();
            qCInfo(logIndex) << "[CreateIndexHandler] Cleared existing index data";

            // 使用文件提供者遍历文件
            auto provider = createFileProvider(context, path);
            if (!provider) {
                qCCritical(logIndex) << "[CreateIndexHandler] Failed to create file provider for path:" << path;
                return result;
            }

            if (provider->name() == "DirectFileListProvider") {
                result.useAnything = true;
                qCInfo(logIndex) << "[CreateIndexHandler] Using ANYTHING for file discovery";
                if (context.stateStore()) {
                    auto *directProvider = static_cast<DirectFileListProvider *>(provider.get());
                    context.stateStore()->setCreateFileListCache(directProvider->filePaths());
                    context.stateStore()->setCreateCheckpoint(0);
                    qCInfo(logIndex) << "[CreateIndexHandler] Cached" << directProvider->totalCount() << "files from ANYTHING";
                }
            }

            ProgressReporter reporter(writer);
            const PathExcludeMatcher excludeMatcher = createExcludeMatcherForProfile(context.profile());
            qint64 totalCount = provider->totalCount();
            reporter.setTotal(totalCount);
            qCInfo(logIndex) << "[CreateIndexHandler] Starting file processing, estimated total files:" << totalCount;

            int fileIndex = 0;
            provider->traverse(running, [&](const QString &file) {
                processFile(context, file, excludeMatcher, writer, &reporter,
                            migrator.isActive() ? &migrator : nullptr);
                if (context.stateStore())
                    context.stateStore()->setCreateCheckpoint(++fileIndex);
            });

            if (running.isPauseRequested()) {
                qCInfo(logIndex) << "[CreateIndexHandler] Index creation paused by scheduler request";
                writer->commit();
                result.paused = true;
                result.success = false;
                return result;
            }

            // Only the creation of an index that is interrupted is also considered a failure
            // Created indexes must be guaranteed to be complete
            if (!running.isRunning()) {
                qCWarning(logIndex) << "[CreateIndexHandler] Index creation was interrupted by user request";
                result.interrupted = true;
                result.success = false;   // 创建被打断若不失败索引是不完整的
                return result;
            }

            // ProgressReporter的析构函数会处理最后的commit，但为了确保在optimize前所有更改都已提交
            // 我们显式调用一次commit
            qCDebug(logIndex) << "[CreateIndexHandler] Ensuring all changes are committed before optimization";
            writer->commit();

            qCDebug(logIndex) << "[CreateIndexHandler] Starting index optimization";
            writer->optimize();
            qCDebug(logIndex) << "[CreateIndexHandler] Index optimization completed";

            // 索引完整创建成功，清理旧索引数据
            migrator.cleanup();

            result.success = true;
            result.indexChanged = reporter.indexChanged();
            qCDebug(logIndex) << "[CreateIndexHandler] Index creation completed successfully for path:" << path;

            return result;
        } catch (const LuceneException &e) {
            qCCritical(logIndex) << "[CreateIndexHandler] Index creation failed with Lucene exception:"
                         << QString::fromStdWString(e.getError());
        } catch (const std::exception &e) {
            qCCritical(logIndex) << "[CreateIndexHandler] Index creation failed with exception:" << e.what();
        }

        return result;
    };
}

namespace {
HandlerResult updateIndexReconcileImpl(const IndexContext &context, const QStringList &paths,
                                       TaskState &running)
{
    qCInfo(logIndex) << "[UpdateIndexHandler] Starting index update for" << paths.size() << "path(s)";
    HandlerResult result { false, false, false };

    const QString indexDir = context.profile().indexDirectory();

    // 若存在 .old 残留（上次 Create 崩溃），从中复用内容，避免重新提取
    IndexContentMigrator migrator;
    if (IndexContentMigrator::hasResidue(indexDir)) {
        migrator.prepare(indexDir, context.profile());
    }

    try {
        IndexAccessor accessor(indexDir, context);
        ProgressReporter reporter(accessor.writer);

        const PathExcludeMatcher excludeMatcher = createExcludeMatcherForProfile(context.profile());
        const FieldSelectorPtr mtimeSelector = createModifyTimeSelector(context.profile());

        OpenBitSetPtr seen = newLucene<OpenBitSet>(accessor.reader->maxDoc());
        const IndexProfile::ScopeChecker scopeChecker = context.profile().createScopeChecker();

        QStringList protectedPrefixes;

        for (const QString &path : paths) {
            if (!running.isRunning() || running.isPauseRequested())
                break;

            auto provider = TaskHandlers::createFileProvider(context, path);
            if (!provider) {
                qCCritical(logIndex) << "[UpdateIndexHandler] Failed to create file provider for path:" << path;
                result.success = false;
                return result;
            }

            const bool authoritativeTraversal = (provider->name() == "FileSystemProvider");
            if (provider->name() == "DirectFileListProvider") {
                result.useAnything = true;
                qCInfo(logIndex) << "[UpdateIndexHandler] Using ANYTHING for file discovery";
            }

            reporter.setTotal(provider->totalCount());
            qCDebug(logIndex) << "[UpdateIndexHandler] Starting file update processing for path:" << path
                              << "estimated total files:" << provider->totalCount();

            provider->traverse(running, [&](const QString &file) {
                updateFile(context, file, excludeMatcher, accessor.reader, accessor.writer, &reporter,
                           migrator.isActive() ? &migrator : nullptr,
                           seen, authoritativeTraversal, mtimeSelector);
            });
            protectedPrefixes.append(provider->protectedPrefixes());

            // anything 返回的全局文件列表已覆盖所有根目录，跳过剩余 path
            if (result.useAnything)
                break;
            if (!running.isRunning() || running.isPauseRequested())
                break;
        }

        if (running.isPauseRequested()) {
            qCInfo(logIndex) << "[UpdateIndexHandler] Index update paused by scheduler request";
            accessor.writer->commit();
            result.paused = true;
            result.success = false;
            return result;
        }

        if (!running.isRunning()) {
            qCWarning(logIndex) << "[UpdateIndexHandler] Index update was interrupted by user request";
            result.interrupted = true;
        }

        if (!result.interrupted) {
            reconcileUnseenDocuments(context, accessor.reader, accessor.writer, seen,
                                     scopeChecker, excludeMatcher, protectedPrefixes,
                                     running, &reporter);
        }

        if (running.isPauseRequested()) {
            qCInfo(logIndex) << "[UpdateIndexHandler] Index update paused during reconciliation";
            accessor.writer->commit();
            result.paused = true;
            result.success = false;
            return result;
        }

        if (!running.isRunning()) {
            qCWarning(logIndex) << "[UpdateIndexHandler] Index update was interrupted during reconciliation";
            result.interrupted = true;
        }

        accessor.writer->commit();
        if (!result.interrupted)
            migrator.cleanup();

        result.success = true;
        result.indexChanged = reporter.indexChanged();
        qCInfo(logIndex) << "[UpdateIndexHandler] Index update completed successfully - paths:" << paths.size()
                         << "indexChanged:" << result.indexChanged;
        return result;
    } catch (const LuceneException &e) {
        qCCritical(logIndex) << "[UpdateIndexHandler] Index update failed with Lucene exception, index may be corrupted:"
                     << QString::fromStdWString(e.getError());
        throw;
    } catch (const std::exception &e) {
        qCCritical(logIndex) << "[UpdateIndexHandler] Index update failed with exception:" << e.what();
    }

    return result;
}
}   // namespace

TaskHandler TaskHandlers::UpdateIndexHandler(const IndexContext &context)
{
    return [context](const QString &path, TaskState &running) -> HandlerResult {
        return updateIndexReconcileImpl(context, QStringList { path }, running);
    };
}

TaskHandler TaskHandlers::UpdateIndexHandler(const IndexContext &context, const QStringList &paths)
{
    return [context, paths](const QString &, TaskState &running) -> HandlerResult {
        return updateIndexReconcileImpl(context, paths, running);
    };
}

TaskHandler TaskHandlers::CreateResumeHandler(const IndexContext &context)
{
    return [context](const QString &path, TaskState &running) -> HandlerResult {
        qCInfo(logIndex) << "[CreateResumeHandler] Resuming index creation for path:" << path;
        HandlerResult result { false, false, false };

        QString indexDir = context.profile().indexDirectory();

        IndexContentMigrator migrator;
        if (IndexContentMigrator::hasResidue(indexDir)) {
            migrator.prepare(indexDir, context.profile());
        }

        try {
            IndexAccessor accessor(indexDir, context);
            ProgressReporter reporter(accessor.writer);
            const PathExcludeMatcher excludeMatcher = createExcludeMatcherForProfile(context.profile());

            qCInfo(logIndex) << "[CreateResumeHandler] Create in progress, skipping cleanup";

            auto resolved = resolveFileListForCreateResume(context, path, true);

            if (!resolved.hasFileList) {
                auto provider = createFileProvider(context, path);
                if (!provider) {
                    qCCritical(logIndex) << "[CreateResumeHandler] Failed to create file provider for path:" << path;
                    return result;
                }

                reporter.setTotal(provider->totalCount());
                qCDebug(logIndex) << "[CreateResumeHandler] Starting BFS file update processing";

                int bfsIndex = 0;
                provider->traverse(running, [&](const QString &file) {
                    updateFile(context, file, excludeMatcher, accessor.reader, accessor.writer, &reporter,
                               migrator.isActive() ? &migrator : nullptr);
                    if (context.stateStore())
                        context.stateStore()->setCreateCheckpoint(++bfsIndex);
                });

                if (running.isPauseRequested()) {
                    qCInfo(logIndex) << "[CreateResumeHandler] Paused by scheduler request";
                    accessor.writer->commit();
                    result.paused = true;
                    result.success = false;
                    return result;
                }
                if (!running.isRunning()) {
                    qCWarning(logIndex) << "[CreateResumeHandler] Interrupted by user request";
                    result.interrupted = true;
                }
                accessor.writer->commit();
                if (!result.interrupted)
                    migrator.cleanup();
                result.success = true;
                result.indexChanged = reporter.indexChanged();
                return result;
            }

            result.useAnything = resolved.useAnything;
            reporter.setTotal(resolved.fileList.size());
            reporter.setProcessedCount(resolved.checkpoint);
            qCInfo(logIndex) << "[CreateResumeHandler] Processing" << resolved.fileList.size()
                     << "files from checkpoint" << resolved.checkpoint;

            processFileListWithCheckpoint(context, resolved.fileList, resolved.checkpoint,
                                          true, excludeMatcher,
                                          accessor.reader, accessor.writer, reporter, migrator, running);

            if (running.isPauseRequested()) {
                qCInfo(logIndex) << "[CreateResumeHandler] Paused by scheduler request";
                accessor.writer->commit();
                result.paused = true;
                result.success = false;
                return result;
            }

            if (!running.isRunning()) {
                qCWarning(logIndex) << "[CreateResumeHandler] Interrupted by user request";
                result.interrupted = true;
            }

            accessor.writer->commit();
            if (!result.interrupted)
                migrator.cleanup();

            result.success = true;
            result.indexChanged = reporter.indexChanged();
            qCDebug(logIndex) << "[CreateResumeHandler] Completed successfully for path:" << path;
            return result;
        } catch (const LuceneException &e) {
            qCCritical(logIndex) << "[CreateResumeHandler] Failed with Lucene exception, index may be corrupted:"
                         << QString::fromStdWString(e.getError());
            throw;
        } catch (const std::exception &e) {
            qCCritical(logIndex) << "[CreateResumeHandler] Failed with exception:" << e.what();
        }

        return result;
    };
}

// 基于文件列表更新索引
TaskHandler TaskHandlers::CreateOrUpdateFileListHandler(const IndexContext &context, const QStringList &fileList)
{
    return [context, fileList](const QString &path, TaskState &running) -> HandlerResult {
        Q_UNUSED(path)
        qCInfo(logIndex) << "[CreateOrUpdateFileListHandler] Creating/Updating index for file list with" << fileList.size() << "entries";
        HandlerResult result { false, false, false };

        QString indexDir = context.profile().indexDirectory();

        try {
            IndexReaderPtr reader = IndexReader::open(
                    FSDirectory::open(indexDir.toStdWString()), true);

            // 添加 reader 的 ScopeGuard
            ScopeGuard readerCloser([&reader]() {
                try {
                    if (reader) {
                        reader->close();
                        qCDebug(logIndex) << "[CreateOrUpdateFileListHandler] Index reader closed successfully";
                    }
                } catch (...) {
                    qCWarning(logIndex) << "[CreateOrUpdateFileListHandler] Exception occurred while closing index reader";
                }
            });

            IndexWriterPtr writer = newLucene<IndexWriter>(
                    FSDirectory::open(indexDir.toStdWString()),
                    boost::static_pointer_cast<Lucene::Analyzer>(context.profile().createAnalyzer()),
                    false,
                    IndexWriter::MaxFieldLengthUNLIMITED);

            // 添加 writer 的 ScopeGuard
            ScopeGuard writerCloser([&writer]() {
                try {
                    if (writer) {
                        writer->close();
                        qCDebug(logIndex) << "[CreateOrUpdateFileListHandler] Index writer closed successfully";
                    }
                } catch (...) {
                    qCWarning(logIndex) << "[CreateOrUpdateFileListHandler] Exception occurred while closing index writer";
                }
            });

            qCDebug(logIndex) << "[CreateOrUpdateFileListHandler] Index reader and writer initialized for directory:" << indexDir;

            // 使用文件列表提供者遍历文件
            auto provider = createFileListProvider(context, fileList);
            if (!provider) {
                qCCritical(logIndex) << "[CreateOrUpdateFileListHandler] Failed to create file list provider";
                return result;
            }

            ProgressReporter reporter(writer);
            const PathExcludeMatcher excludeMatcher = createExcludeMatcherForProfile(context.profile());
            qint64 totalCount = provider->totalCount();
            reporter.setTotal(totalCount);
            qCInfo(logIndex) << "[CreateOrUpdateFileListHandler] Starting file list processing, total files:" << totalCount;

            provider->traverse(running, [&](const QString &file) {
                updateFile(context, file, excludeMatcher, reader, writer, &reporter);
            });

            if (running.isPauseRequested()) {
                qCInfo(logIndex) << "[CreateOrUpdateFileListHandler] File list update paused by scheduler request";
                writer->commit();
                result.paused = true;
                result.success = false;
                result.remainingFiles = fileList;
                return result;
            }

            if (!running.isRunning()) {
                qCWarning(logIndex) << "[CreateOrUpdateFileListHandler] File list update was interrupted by user request";
                result.interrupted = true;
            }

            // ProgressReporter的析构函数会处理最后的commit
            result.success = true;
            result.indexChanged = reporter.indexChanged();
            qCDebug(logIndex) << "[CreateOrUpdateFileListHandler] File list index update completed successfully";

            return result;
        } catch (const LuceneException &e) {
            // Lucene异常表示索引损坏
            qCCritical(logIndex) << "[CreateOrUpdateFileListHandler] File list update failed with Lucene exception, index may be corrupted:"
                         << QString::fromStdWString(e.getError());
            throw;   // 重新抛出异常，让 IndexTask 捕获并处理
        } catch (const std::exception &e) {
            // 其他异常不需要重建
            qCCritical(logIndex) << "[CreateOrUpdateFileListHandler] File list update failed with exception:" << e.what();
        }

        return result;
    };
}

// 基于文件列表删除索引
TaskHandler TaskHandlers::RemoveFileListHandler(const IndexContext &context, const QStringList &fileList)
{
    return [context, fileList](const QString &path, TaskState &running) -> HandlerResult {
        Q_UNUSED(path)
        qCInfo(logIndex) << "[RemoveFileListHandler] Removing index for" << fileList.size() << "files/directories";
        HandlerResult result { false, false, false };

        QString indexDir = context.profile().indexDirectory();

        try {
            // 打开索引读取器，用于目录前缀查询
            IndexReaderPtr reader = IndexReader::open(
                    FSDirectory::open(indexDir.toStdWString()), true);

            // 添加 reader 的 ScopeGuard
            ScopeGuard readerCloser([&reader]() {
                try {
                    if (reader) {
                        reader->close();
                        qCDebug(logIndex) << "[RemoveFileListHandler] Index reader closed successfully";
                    }
                } catch (...) {
                    qCWarning(logIndex) << "[RemoveFileListHandler] Exception occurred while closing index reader";
                }
            });

            // 打开索引写入器
            IndexWriterPtr writer = newLucene<IndexWriter>(
                    FSDirectory::open(indexDir.toStdWString()),
                    boost::static_pointer_cast<Lucene::Analyzer>(context.profile().createAnalyzer()),
                    false,
                    IndexWriter::MaxFieldLengthUNLIMITED);

            // 添加 writer 的 ScopeGuard
            ScopeGuard writerCloser([&writer]() {
                try {
                    if (writer) {
                        writer->close();
                        qCDebug(logIndex) << "[RemoveFileListHandler] Index writer closed successfully";
                    }
                } catch (...) {
                    qCWarning(logIndex) << "[RemoveFileListHandler] Exception occurred while closing index writer";
                }
            });

            qCDebug(logIndex) << "[RemoveFileListHandler] Index reader and writer initialized for directory:" << indexDir;

            ProgressReporter reporter(writer);
            reporter.setTotal(fileList.size());
            qCInfo(logIndex) << "[RemoveFileListHandler] Starting file removal processing, total items:" << fileList.size();

            SearcherPtr searcher = newLucene<IndexSearcher>(reader);

            int filesRemoved = 0;
            int directoriesRemoved = 0;

            // 遍历文件列表，通过索引查询判断是文件还是目录
            for (const QString &itemPath : fileList) {
                if (!running.isRunning()) {
                    qCInfo(logIndex) << "[RemoveFileListHandler] File removal was interrupted by user request";
                    break;
                }

                // 通过 ancestor_paths 查询判断是否为目录
                TermQueryPtr ancestorQuery = newLucene<TermQuery>(
                        newLucene<Term>(context.profile().ancestorPathsField(), itemPath.toStdWString()));
                TopDocsPtr result = searcher->search(ancestorQuery, 1);

                if (result->totalHits > 0) {
                    // 有子文件，是目录
                    removeDirectoryIndex(context, itemPath, writer, reader, &reporter);
                    // 目录自身的文档（ancestor_paths 不含自身，上面的查询覆盖不到）；
                    // 对不存在的路径 deleteDocuments 是幂等 no-op
                    removeFile(context, itemPath, writer, &reporter);
                    directoriesRemoved++;
                    qCDebug(logIndex) << "[RemoveFileListHandler] Processed directory removal:" << itemPath;
                } else {
                    // 无子文件，直接删除；deleteDocuments 是幂等的，不存在的路径是安全 no-op
                    removeFile(context, itemPath, writer, &reporter);
                    filesRemoved++;
                    qCDebug(logIndex) << "[RemoveFileListHandler] Removed file from index:" << itemPath;
                }
            }

            if (!running.isRunning()) {
                qCWarning(logIndex) << "[RemoveFileListHandler] File removal task was interrupted by user request";
                result.interrupted = true;
            }

            // ProgressReporter的析构函数会处理最后的commit
            result.success = true;
            result.indexChanged = reporter.indexChanged();
            qCDebug(logIndex) << "[RemoveFileListHandler] File removal completed successfully - files:" << filesRemoved
                      << "directories:" << directoriesRemoved;
            return result;
        } catch (const LuceneException &e) {
            qCCritical(logIndex) << "[RemoveFileListHandler] File removal failed with Lucene exception:"
                         << QString::fromStdWString(e.getError());
        } catch (const std::exception &e) {
            qCCritical(logIndex) << "[RemoveFileListHandler] File removal failed with exception:" << e.what();
        }

        return result;
    };
}

// 基于文件移动列表高效更新索引路径
TaskHandler TaskHandlers::MoveFileListHandler(const IndexContext &context, const QHash<QString, QString> &movedFiles)
{
    return [context, movedFiles](const QString &path, TaskState &running) -> HandlerResult {
        Q_UNUSED(path)
        qCInfo(logIndex) << "[MoveFileListHandler] Processing file moves for" << movedFiles.size() << "entries";
        HandlerResult result { false, false, false };

        QString indexDir = context.profile().indexDirectory();

        try {
            IndexReaderPtr reader = IndexReader::open(
                    FSDirectory::open(indexDir.toStdWString()), true);

            // 添加 reader 的 ScopeGuard
            ScopeGuard readerCloser([&reader]() {
                try {
                    if (reader) {
                        reader->close();
                        qCDebug(logIndex) << "[MoveFileListHandler] Index reader closed successfully";
                    }
                } catch (...) {
                    qCWarning(logIndex) << "[MoveFileListHandler] Exception occurred while closing index reader";
                }
            });

            IndexWriterPtr writer = newLucene<IndexWriter>(
                    FSDirectory::open(indexDir.toStdWString()),
                    boost::static_pointer_cast<Lucene::Analyzer>(context.profile().createAnalyzer()),
                    false,
                    IndexWriter::MaxFieldLengthUNLIMITED);

            // 添加 writer 的 ScopeGuard
            ScopeGuard writerCloser([&writer]() {
                try {
                    if (writer) {
                        writer->close();
                        qCDebug(logIndex) << "[MoveFileListHandler] Index writer closed successfully";
                    }
                } catch (...) {
                    qCWarning(logIndex) << "[MoveFileListHandler] Exception occurred while closing index writer";
                }
            });

            qCDebug(logIndex) << "[MoveFileListHandler] Index reader and writer initialized for directory:" << indexDir;

            ProgressReporter reporter(writer);
            reporter.setTotal(movedFiles.size());
            qCInfo(logIndex) << "[MoveFileListHandler] Starting file move processing, total moves:" << movedFiles.size();

            SearcherPtr searcher = newLucene<IndexSearcher>(reader);

            // Create processors for different move types using the new separate classes
            FileMoveProcessor fileMoveProcessor(context, searcher, writer);
            DirectoryMoveProcessor directoryMoveProcessor(context, searcher, writer, reader);

            int fileMoves = 0;
            int directoryMoves = 0;
            int failedMoves = 0;

            // Process each move operation
            for (auto it = movedFiles.constBegin(); it != movedFiles.constEnd(); ++it) {
                if (!running.isRunning()) {
                    qCInfo(logIndex) << "[MoveFileListHandler] File move processing was interrupted by user request";
                    result.interrupted = true;
                    break;
                }

                const QString &fromPath = it.key();
                const QString &toPath = it.value();

                bool success = false;
                if (PathCalculator::isDirectoryMove(toPath)) {
                    success = directoryMoveProcessor.processDirectoryMove(fromPath, toPath, running);
                    // 目录自身的文档随路径同步（ancestor 查询覆盖不到目录自身）；
                    // 仅对索引目录的 profile（filename）处理，避免 Content/Ocr
                    // 走 fallback 路径把目录误建为内容文档
                    if (context.profile().filterPolicy().indexDirectories)
                        fileMoveProcessor.processFileMove(fromPath, toPath);
                    if (success) {
                        directoryMoves++;
                        if (directoryMoveProcessor.hasChanges() || fileMoveProcessor.hasChanges())
                            reporter.markIndexChanged();
                    } else {
                        failedMoves++;
                    }
                } else {
                    success = fileMoveProcessor.processFileMove(fromPath, toPath);
                    if (success) {
                        fileMoves++;
                        if (fileMoveProcessor.hasChanges())
                            reporter.markIndexChanged();
                    } else {
                        failedMoves++;
                    }
                }

                if (!success && !running.isRunning()) {
                    result.interrupted = true;
                    break;
                }

                reporter.increment();
            }

            if (!running.isRunning()) {
                qCWarning(logIndex) << "[MoveFileListHandler] File move task was interrupted by user request";
                result.interrupted = true;
            }

            // ProgressReporter的析构函数会处理最后的commit
            result.success = true;
            result.indexChanged = reporter.indexChanged();
            qCDebug(logIndex) << "[MoveFileListHandler] File move processing completed successfully - file moves:" << fileMoves
                      << "directory moves:" << directoryMoves << "failed moves:" << failedMoves;
            return result;
        } catch (const LuceneException &e) {
            qCCritical(logIndex) << "[MoveFileListHandler] File move processing failed with Lucene exception:"
                         << QString::fromStdWString(e.getError());
        } catch (const std::exception &e) {
            qCCritical(logIndex) << "[MoveFileListHandler] File move processing failed with exception:" << e.what();
        }

        return result;
    };
}
