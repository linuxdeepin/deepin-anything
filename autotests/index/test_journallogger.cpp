// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_journallogger.cpp
 * @brief Regression tests for the journal message handler.
 *
 * The service crashed (SIGSEGV) whenever a log line contained bare '%'
 * characters, e.g. URL-encoded file names such as %E7%9F%B3%E9%BC%93%E5%AF%BA.bmp:
 * the handler passed the message as the printf format argument of
 * sd_journal_send_with_location, so '%E7' and friends were parsed as
 * conversions and non-existent variadic arguments were dereferenced.
 *
 * These tests pin the invariant that fixes the class: the message text is
 * carried as opaque bytes, neither escaped nor interpreted.
 */

#include <gtest/gtest.h>

#include <QByteArray>
#include <QString>
#include <QStringList>

#include <cstring>

#include "dfm_test_main.h"
#include "index_global.h"
#include "utils/journallogger.h"

using namespace anything_index;

namespace {

QStringList crashPayloads()
{
    return {
        // The real-world trigger: URL-encoded file name from an extractor report.
        QStringLiteral("/home/test/Pictures/%E7%9F%B3%E9%BC%93%E5%AF%BA.bmp"),
        QStringLiteral("%s%s%s%s"),
        QStringLiteral("%d%d%d%d"),
        QStringLiteral("%n"),
        QStringLiteral("%hhn"),
        QStringLiteral("%p%p%p%p"),
        QStringLiteral("%1000000d"),
        QStringLiteral("%1$s%2$s%3$s"),
        QStringLiteral("100%"),
        QStringLiteral("%"),
        QStringLiteral("%%"),
    };
}

const char kSampleFile[] = "controllerpipe.cpp";
const char kSampleFunc[] = "handleStatusMessage";
constexpr int kSampleLine = 196;

JournalEntry entryFor(const QString &msg)
{
    QMessageLogContext context(kSampleFile, kSampleLine, kSampleFunc, "default");
    return buildJournalEntry(QtDebugMsg, context, msg);
}

}   // namespace

TEST(JournalLoggerTest, MessageIsCarriedVerbatimWithoutEscaping)
{
    // A '%' must survive byte-for-byte: escaping would change what lands in the
    // journal (the previous workaround turned one '%' into '%%' before
    // libsystemd re-collapsed it, which is fragile and unnecessary here).
    const QString payload = QStringLiteral("/home/test/Pictures/%E7%9F%B3%E9%BC%93%E5%AF%BA.bmp");
    const JournalEntry entry = entryFor(payload);

    EXPECT_EQ(entry.message, QByteArray("MESSAGE=/home/test/Pictures/%E7%9F%B3%E9%BC%93%E5%AF%BA.bmp"));
    EXPECT_FALSE(entry.message.contains("%%"));
}

TEST(JournalLoggerTest, DangerousConversionsAreNotExpanded)
{
    // Each payload used to segfault or abort the process when interpreted as a
    // printf format string. Carried as data they must all arrive unchanged.
    for (const QString &payload : crashPayloads()) {
        const JournalEntry entry = entryFor(payload);
        EXPECT_EQ(entry.message, QByteArray("MESSAGE=") + payload.toUtf8())
            << "payload was altered: " << payload.toStdString();
    }
}

TEST(JournalLoggerTest, PercentPayloadDoesNotAliasOriginalString)
{
    // Guards against a regression to "escape then send as format": if someone
    // reintroduces sd_journal_send_with_location with msgField.constData(), the
    // text would be parsed again. The entry must expose the raw text only.
    const QString payload = QStringLiteral("%s%s%s%s");
    const JournalEntry entry = entryFor(payload);

    ASSERT_TRUE(entry.message.startsWith("MESSAGE="));
    const QByteArray text = entry.message.mid(strlen("MESSAGE="));
    EXPECT_EQ(text, QByteArray("%s%s%s%s"));
    EXPECT_EQ(text.count('%'), 4);
}

TEST(JournalLoggerTest, FuncFieldIsBareFunctionName)
{
    // libsystemd prepends "CODE_FUNC=" itself; pre-prefixing produced the
    // journal field "CODE_FUNC=CODE_FUNC=handleStatusMessage".
    const JournalEntry entry = entryFor(QStringLiteral("x"));
    EXPECT_EQ(entry.funcName, QByteArray("handleStatusMessage"));
    EXPECT_FALSE(entry.funcName.startsWith("CODE_FUNC="));
}

TEST(JournalLoggerTest, LocationAndPriorityFieldsAreWellFormed)
{
    const JournalEntry debugEntry = entryFor(QStringLiteral("x"));
    EXPECT_EQ(debugEntry.file, QByteArray("CODE_FILE=controllerpipe.cpp"));
    EXPECT_EQ(debugEntry.line, QByteArray("CODE_LINE=196"));
    EXPECT_EQ(debugEntry.priority, QByteArray("PRIORITY=7"));   // LOG_DEBUG
    EXPECT_EQ(debugEntry.identifier, QByteArray("SYSLOG_IDENTIFIER=deepin-anything-index"));

    QMessageLogContext ctx(kSampleFile, kSampleLine, kSampleFunc, "default");
    EXPECT_EQ(buildJournalEntry(QtWarningMsg, ctx, QStringLiteral("x")).priority,
              QByteArray("PRIORITY=4"));   // LOG_WARNING
    EXPECT_EQ(buildJournalEntry(QtCriticalMsg, ctx, QStringLiteral("x")).priority,
              QByteArray("PRIORITY=2"));   // LOG_CRIT
    EXPECT_EQ(buildJournalEntry(QtInfoMsg, ctx, QStringLiteral("x")).priority,
              QByteArray("PRIORITY=6"));   // LOG_INFO
}

TEST(JournalLoggerTest, MissingContextFieldsDoNotProduceGarbage)
{
    // Qt may hand over a context with null file/function (e.g. messages logged
    // from code compiled without QT_MESSAGELOGCONTEXT).
    QMessageLogContext emptyContext;
    const JournalEntry entry = buildJournalEntry(QtWarningMsg, emptyContext, QStringLiteral("msg"));

    EXPECT_EQ(entry.file, QByteArray("CODE_FILE="));
    EXPECT_TRUE(entry.funcName.isEmpty());
    EXPECT_EQ(entry.message, QByteArray("MESSAGE=msg"));
}

TEST(JournalLoggerTest, EmbeddedNulKeepsItsLength)
{
    // The iovec path submits explicit lengths, so a NUL inside the text does
    // not truncate the field (a %s-based submission would stop there).
    QByteArray text("before");
    text.append('\0');
    text.append("after");

    const JournalEntry entry =
        buildJournalEntry(QtWarningMsg, QMessageLogContext(), QString::fromUtf8(text));
    EXPECT_EQ(entry.message.size(), QByteArray("MESSAGE=").size() + text.size());
    EXPECT_EQ(entry.message, QByteArray("MESSAGE=") + text);
}

TEST(JournalLoggerTest, SubmissionDoesNotCrashOnDangerousPayload)
{
    // End-to-end smoke test through the real submission path. On a machine
    // without a systemd journal the call returns an error, which is fine; what
    // matters is that no payload reaches printf parsing and aborts the process.
    for (const QString &payload : crashPayloads()) {
        const JournalEntry entry = entryFor(payload);
        const int rc = sendJournalEntry(entry);
        EXPECT_TRUE(rc == 0 || rc < 0) << "unexpected return: " << rc;
    }
}

TEST(JournalLoggerTest, CategoryFieldComesFromLogContext)
{
    // Matches DTK's JournalAppender field name so journalctl can filter index
    // logs by logging category.
    QMessageLogContext ctx(kSampleFile, kSampleLine, kSampleFunc, "org.deepin.anything.index");
    const JournalEntry entry = buildJournalEntry(QtInfoMsg, ctx, QStringLiteral("x"));
    EXPECT_EQ(entry.category, QByteArray("CODE_CATEGORY=org.deepin.anything.index"));
}

TEST(JournalLoggerTest, MissingCategoryFallsBackToDefault)
{
    const JournalEntry entry =
        buildJournalEntry(QtWarningMsg, QMessageLogContext(), QStringLiteral("msg"));
    EXPECT_EQ(entry.category, QByteArray("CODE_CATEGORY=default"));
}
