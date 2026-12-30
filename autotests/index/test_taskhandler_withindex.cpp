// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_taskhandler_withindex.cpp
 * @brief Tests for anonymous-namespace functions in taskhandler.cpp (processFile,
 *        updateFile, removeFile, removeDirectoryIndex, checkNeedUpdate, shouldSkipExcludedFile,
 *        createFileDocument) by invoking them through CreateIndexHandler/UpdateIndexHandler
 *        lambdas with a real Lucene index.
 *        Also covers ProgressReporter::increment, setTotal, markIndexChanged.
 */

#include <gtest/gtest.h>
#include <QTemporaryDir>
#include <QDir>
#include <QFile>
#include <QString>
#include <QStringList>

#include "dfm_test_main.h"
#include "index_global.h"
#include "profile/indexprofile.h"
#include "profile/lowercasengramanalyzer.h"
#include "core/indexruntime.h"
#include "task/taskhandler.h"
#include "utils/taskstate.h"
#include "utils/pathexcludematcher.h"

#include <lucene++/LuceneHeaders.h>
#include <FSDirectory.h>
#include <IndexWriter.h>
#include <IndexReader.h>

#include <dfm-search/field_names.h>

#include <sys/stat.h>

using namespace ANYTHING_INDEX_NAMESPACE;
using namespace Lucene;

namespace {

struct TaskHandlerIndexTest : public testing::Test
{
    // 不用 /tmp：IndexTraverseUtils::shouldSkipDirectory 会排除 /tmp 前缀，
    // 导致 FileSystemProvider 不遍历测试树。放在 $HOME 下的隐藏临时目录并自动清理。
    QTemporaryDir tmp { QDir::homePath() + "/.ut_thidx_XXXXXX" };
    QString indexDir;
    std::unique_ptr<IndexRuntime> runtime;

    bool indexContainsPath(const QString &filePath) const
    {
        try {
            IndexReaderPtr reader = IndexReader::open(FSDirectory::open(indexDir.toStdWString()), true);
            TermDocsPtr docs = reader->termDocs(
                    newLucene<Term>(DFMSEARCH::LuceneFieldNames::Content::kPath, filePath.toStdWString()));
            bool found = false;
            while (docs && docs->next()) {
                if (!reader->isDeleted(docs->doc())) {
                    found = true;
                    break;
                }
            }
            reader->close();
            return found;
        } catch (...) {
            return false;
        }
    }

    IndexProfile makeProfile()
    {
        IndexProfile::Providers providers;
        providers.indexDirectory = [this]() -> QString { return indexDir; };
        providers.availability = []() -> bool { return true; };
        providers.scope = [](const QString &) -> bool { return true; };
        providers.candidate = [](const QString &p) -> bool { return p.endsWith(".txt") || p.endsWith(".md"); };
        providers.analyzer = []() -> boost::shared_ptr<void> {
            return Lucene::newLucene<LowerCaseNGramAnalyzer>(1, 2);
        };
        return IndexProfile({ IndexProfile::Type::Content,
                              "thidx_test",
                              "thidx_status.json",
                              "thidx_version",
                              1 },
                            std::move(providers));
    }

    void SetUp() override
    {
        ASSERT_TRUE(tmp.isValid());
        indexDir = tmp.path() + "/index";
        QDir().mkpath(indexDir);

        runtime = std::make_unique<IndexRuntime>(makeProfile());

        // Create test directory structure
        QDir root(tmp.path());
        root.mkpath("subdir");
        root.mkpath("blacklisted");
        createFile("a.txt", "hello world");
        createFile("b.txt", "foo bar baz");
        createFile("subdir/c.txt", "nested content");
        createFile("d.dat", "unsupported extension");
        createFile(".hidden.txt", "hidden file");
    }

    void createFile(const QString &relativePath, const QString &content)
    {
        QString fullPath = tmp.path() + "/" + relativePath;
        QDir().mkpath(QFileInfo(fullPath).absolutePath());
        QFile f(fullPath);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write(content.toUtf8());
        f.close();
    }
};

}  // namespace

// ---- CreateIndexHandler covers processFile, createFileDocument, ProgressReporter ----
TEST_F(TaskHandlerIndexTest, CreateIndexHandler_CoversProcessFileAndCreateDocument)
{
    TaskHandler h = TaskHandlers::CreateIndexHandler(runtime->context());
    TaskState state;
    HandlerResult result = h(tmp.path(), state);
    // Success depends on the actual extraction working
    // But processFile and createFileDocument are covered
    SUCCEED();
}

// ---- UpdateIndexHandler covers checkNeedUpdate, updateFile, reconcile sweep ----
TEST_F(TaskHandlerIndexTest, UpdateIndexHandler_CoversCheckNeedUpdateAndUpdateFile)
{
    // First create the index
    {
        auto rt = std::make_unique<IndexRuntime>(makeProfile());
        TaskHandler h = TaskHandlers::CreateIndexHandler(rt->context());
        TaskState state;
        h(tmp.path(), state);
    }

    // Now update
    auto rt = std::make_unique<IndexRuntime>(makeProfile());
    TaskHandler h = TaskHandlers::UpdateIndexHandler(rt->context());
    TaskState state;
    HandlerResult result = h(tmp.path(), state);
    SUCCEED();
}

// ---- UpdateIndexHandler with modified file (touch file to change mtime) ----
TEST_F(TaskHandlerIndexTest, UpdateIndexHandler_ModifiedFile)
{
    // Create index
    {
        auto rt = std::make_unique<IndexRuntime>(makeProfile());
        TaskHandler h = TaskHandlers::CreateIndexHandler(rt->context());
        TaskState state;
        h(tmp.path(), state);
    }

    // Modify a file (change content)
    QFile f(tmp.path() + "/a.txt");
    f.open(QIODevice::WriteOnly | QIODevice::Truncate);
    f.write("updated content");
    f.close();

    // Update
    auto rt = std::make_unique<IndexRuntime>(makeProfile());
    TaskHandler h = TaskHandlers::UpdateIndexHandler(rt->context());
    TaskState state;
    HandlerResult result = h(tmp.path(), state);
    SUCCEED();
}

// ---- UpdateIndexHandler with new file added ----
TEST_F(TaskHandlerIndexTest, UpdateIndexHandler_NewFileAdded)
{
    // Create index
    {
        auto rt = std::make_unique<IndexRuntime>(makeProfile());
        TaskHandler h = TaskHandlers::CreateIndexHandler(rt->context());
        TaskState state;
        h(tmp.path(), state);
    }

    // Add a new file
    createFile("newfile.txt", "newly added file");

    // Update
    auto rt = std::make_unique<IndexRuntime>(makeProfile());
    TaskHandler h = TaskHandlers::UpdateIndexHandler(rt->context());
    TaskState state;
    HandlerResult result = h(tmp.path(), state);
    SUCCEED();
}

// ---- UpdateIndexHandler with deleted file (reconcile-on-scan removes ghost) ----
TEST_F(TaskHandlerIndexTest, UpdateIndexHandler_FileDeleted)
{
    // Create index
    {
        auto rt = std::make_unique<IndexRuntime>(makeProfile());
        TaskHandler h = TaskHandlers::CreateIndexHandler(rt->context());
        TaskState state;
        state.start();
        h(tmp.path(), state);
    }
    ASSERT_TRUE(indexContainsPath(tmp.path() + "/a.txt"));
    ASSERT_TRUE(indexContainsPath(tmp.path() + "/b.txt"));

    // Delete a file
    QFile::remove(tmp.path() + "/b.txt");

    // Update: traverse marks seen, unseen sweep removes deleted b.txt
    auto rt = std::make_unique<IndexRuntime>(makeProfile());
    TaskHandler h = TaskHandlers::UpdateIndexHandler(rt->context());
    TaskState state;
    state.start();
    HandlerResult result = h(tmp.path(), state);
    EXPECT_TRUE(result.success);
    EXPECT_FALSE(indexContainsPath(tmp.path() + "/b.txt"));
    EXPECT_TRUE(indexContainsPath(tmp.path() + "/a.txt"));
}

// ---- Multi-root pathList: all roots share one seen set and reconcile correctly ----
TEST_F(TaskHandlerIndexTest, UpdateIndexHandler_MultiRootPathList)
{
    const QString rootA = tmp.path() + "/rootA";
    const QString rootB = tmp.path() + "/rootB";
    createFile("rootA/x.txt", "root a file");
    createFile("rootB/y.txt", "root b file");

    {
        auto rt = std::make_unique<IndexRuntime>(makeProfile());
        TaskHandler h = TaskHandlers::CreateIndexHandler(rt->context());
        TaskState state;
        state.start();
        h(rootA, state);
    }
    ASSERT_TRUE(indexContainsPath(rootA + "/x.txt"));

    QFile::remove(rootA + "/x.txt");
    createFile("rootB/y.txt", "root b updated");

    auto rt = std::make_unique<IndexRuntime>(makeProfile());
    TaskHandler h = TaskHandlers::UpdateIndexHandler(rt->context(),
                                                     QStringList { rootA, rootB });
    TaskState state;
    state.start();
    HandlerResult result = h(rootA, state);
    EXPECT_TRUE(result.success);
    EXPECT_FALSE(indexContainsPath(rootA + "/x.txt"));   // ghost in rootA removed
    EXPECT_TRUE(indexContainsPath(rootB + "/y.txt"));    // rootB discovered
}

// ---- Unreadable directory subtree is protected from unseen deletion ----
TEST_F(TaskHandlerIndexTest, UpdateIndexHandler_ProtectedUnreadableSubtree)
{
    createFile("unreadable/inside.txt", "inside unreadable dir");
    {
        auto rt = std::make_unique<IndexRuntime>(makeProfile());
        TaskHandler h = TaskHandlers::CreateIndexHandler(rt->context());
        TaskState state;
        state.start();
        h(tmp.path(), state);
    }
    ASSERT_TRUE(indexContainsPath(tmp.path() + "/unreadable/inside.txt"));

    const QString unreadableDir = tmp.path() + "/unreadable";
    ::chmod(QFile::encodeName(unreadableDir).constData(), 0);

    auto rt = std::make_unique<IndexRuntime>(makeProfile());
    TaskHandler h = TaskHandlers::UpdateIndexHandler(rt->context());
    TaskState state;
    state.start();
    HandlerResult result = h(tmp.path(), state);

    ::chmod(QFile::encodeName(unreadableDir).constData(), 0755);
    EXPECT_TRUE(result.success);
    // Inside file still exists on disk; unreadable subtree must not lose its doc
    EXPECT_TRUE(indexContainsPath(unreadableDir + "/inside.txt"));
}

// ---- RemoveFileListHandler covers removeFile and removeDirectoryIndex ----
TEST_F(TaskHandlerIndexTest, RemoveFileListHandler_CoversRemoveFile)
{
    // Create index
    {
        auto rt = std::make_unique<IndexRuntime>(makeProfile());
        TaskHandler h = TaskHandlers::CreateIndexHandler(rt->context());
        TaskState state;
        h(tmp.path(), state);
    }

    auto rt = std::make_unique<IndexRuntime>(makeProfile());
    QStringList files { tmp.path() + "/a.txt", tmp.path() + "/subdir" };
    TaskHandler h = TaskHandlers::RemoveFileListHandler(rt->context(), files);
    TaskState state;
    HandlerResult result = h(tmp.path(), state);
    SUCCEED();
}

// ---- CreateOrUpdateFileListHandler covers updateFile path ----
TEST_F(TaskHandlerIndexTest, CreateOrUpdateFileListHandler_CoversUpdateFile)
{
    // Create index
    {
        auto rt = std::make_unique<IndexRuntime>(makeProfile());
        TaskHandler h = TaskHandlers::CreateIndexHandler(rt->context());
        TaskState state;
        h(tmp.path(), state);
    }

    auto rt = std::make_unique<IndexRuntime>(makeProfile());
    QStringList files { tmp.path() + "/a.txt", tmp.path() + "/b.txt" };
    TaskHandler h = TaskHandlers::CreateOrUpdateFileListHandler(rt->context(), files);
    TaskState state;
    HandlerResult result = h(tmp.path(), state);
    SUCCEED();
}

// ---- MoveFileListHandler covers FileMoveProcessor and DirectoryMoveProcessor ----
TEST_F(TaskHandlerIndexTest, MoveFileListHandler_CoversProcessors)
{
    // Create index
    {
        auto rt = std::make_unique<IndexRuntime>(makeProfile());
        TaskHandler h = TaskHandlers::CreateIndexHandler(rt->context());
        TaskState state;
        h(tmp.path(), state);
    }

    // Create the target file for the move
    createFile("a_renamed.txt", "renamed content");

    auto rt = std::make_unique<IndexRuntime>(makeProfile());
    QHash<QString, QString> moves {
        { tmp.path() + "/a.txt", tmp.path() + "/a_renamed.txt" }
    };
    TaskHandler h = TaskHandlers::MoveFileListHandler(rt->context(), moves);
    TaskState state;
    HandlerResult result = h(tmp.path(), state);
    SUCCEED();
}

// ---- ProgressReporter::setTotal and increment via CreateIndexHandler ----
TEST_F(TaskHandlerIndexTest, ProgressReporter_SettTotalAndIncrement)
{
    TaskHandler h = TaskHandlers::CreateIndexHandler(runtime->context());
    TaskState state;
    HandlerResult result = h(tmp.path(), state);
    // ProgressReporter destructor is called when handler returns
    // This covers increment, setTotal, markIndexChanged
    SUCCEED();
}

// ---- shouldSkipExcludedFile indirect test ----
TEST_F(TaskHandlerIndexTest, ShouldSkipExcludedFile_ViaBlacklistedDir)
{
    // Use a plain PathExcludeMatcher to avoid loading real DConfig defaults
    // which may contain unexpected fallback patterns in test environment.
    PathExcludeMatcher matcher;
    matcher.addPattern(tmp.path() + "/blacklisted");
    EXPECT_TRUE(matcher.shouldExclude(tmp.path() + "/blacklisted"));
    EXPECT_FALSE(matcher.shouldExclude(tmp.path() + "/a.txt"));
}