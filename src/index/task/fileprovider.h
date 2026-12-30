// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef FILEPROVIDER_H
#define FILEPROVIDER_H

#include "index_global.h"
#include "profile/indexprofile.h"
#include "utils/pathexcludematcher.h"
#include "utils/taskstate.h"

#include <dfm-search/searchresult.h>

#include <QString>
#include <QStringList>
#include <functional>

ANYTHING_INDEX_BEGIN_NAMESPACE

// 文件处理回调函数类型
using FileHandler = std::function<void(const QString &path)>;

// 文件提供者接口，用于抽象不同的文件获取方式
class FileProvider
{
public:
    virtual ~FileProvider() = default;

    // 遍历文件并处理
    virtual void traverse(TaskState &state, const FileHandler &handler) = 0;
    virtual qint64 totalCount() { return 0; }
    virtual QString name() { return ""; }
    // 遍历过程中无法确认存在性的目录/路径前缀（权限不足、跳过子树等），
    // 对账删除阶段必须跳过这些前缀下的条目，避免误删有效文档。
    virtual QStringList protectedPrefixes() const { return {}; }
};

// 文件系统遍历提供者
class FileSystemProvider : public FileProvider
{
public:
    FileSystemProvider(IndexProfile profile, const QString &rootPath);
    void traverse(TaskState &state, const FileHandler &handler) override;
    QString name() override { return "FileSystemProvider"; }
    QStringList protectedPrefixes() const override { return m_protectedPrefixes; }

private:
    void recordProtectedPrefix(const QString &path);

    IndexProfile m_profile;
    IndexProfile::ScopeChecker m_scopeChecker;
    QString m_rootPath;
    PathExcludeMatcher m_excludeMatcher;   // per-profile 黑名单（filename: anything + 索引目录），无 pattern 时不过滤
    QStringList m_protectedPrefixes;   // 本次遍历中未能确认的目录/路径前缀
};

// 直接文件列表提供者
class DirectFileListProvider : public FileProvider
{
public:
    explicit DirectFileListProvider(const DFMSEARCH::SearchResultList &files);
    void traverse(TaskState &state, const FileHandler &handler) override;
    qint64 totalCount() override;
    QString name() override { return "DirectFileListProvider"; }

    /// Extract all file paths as a QStringList without traversing.
    QStringList filePaths() const;

private:
    DFMSEARCH::SearchResultList m_fileList;
};

// 混合文件和目录列表提供者
class MixedPathListProvider : public FileProvider
{
public:
    MixedPathListProvider(IndexProfile profile, const QStringList &pathList);
    void traverse(TaskState &state, const FileHandler &handler) override;
    QString name() override { return "MixedPathListProvider"; }

private:
    IndexProfile m_profile;
    IndexProfile::ScopeChecker m_scopeChecker;
    QStringList m_pathList;
    PathExcludeMatcher m_excludeMatcher;   // per-profile 黑名单（filename: anything + 索引目录），无 pattern 时不过滤
};

ANYTHING_INDEX_END_NAMESPACE

#endif   // FILEPROVIDER_H
