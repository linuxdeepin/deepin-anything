// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "journallogger.h"

#include <QDebug>

#include <cstdio>
#include <cstring>
#include <sys/uio.h>
#include <systemd/sd-journal.h>

namespace anything_index {

namespace {

constexpr char kIdentifierField[] = "SYSLOG_IDENTIFIER=deepin-anything-index";

QByteArray prefixed(const char *prefix, const QByteArray &value)
{
    QByteArray field(prefix);
    field.append(value);
    return field;
}

}   // namespace

int qtMsgTypeToJournalPriority(QtMsgType type)
{
    switch (type) {
    case QtDebugMsg:    return LOG_DEBUG;
    case QtInfoMsg:     return LOG_INFO;
    case QtWarningMsg:  return LOG_WARNING;
    case QtCriticalMsg: return LOG_CRIT;
    case QtFatalMsg:    return LOG_ALERT;
    default:            return LOG_INFO;
    }
}

JournalEntry buildJournalEntry(QtMsgType type, const QMessageLogContext &context,
                               const QString &msg)
{
    JournalEntry entry;
    // The log text goes in verbatim: the iovec submission path never parses it
    // for printf conversions, so '%' needs no escaping and embedded NULs keep
    // their length via QByteArray::size().
    entry.message = prefixed("MESSAGE=", msg.toUtf8());
    entry.priority = prefixed("PRIORITY=", QByteArray::number(qtMsgTypeToJournalPriority(type)));
    entry.file = prefixed("CODE_FILE=", context.file ? QByteArray(context.file) : QByteArray());
    entry.line = prefixed("CODE_LINE=", QByteArray::number(context.line));
    // Bare function name only: libsystemd prepends "CODE_FUNC=" itself.
    entry.funcName = context.function ? QByteArray(context.function) : QByteArray();
    // Same field name as DTK's JournalAppender so log tools/tests see the
    // category uniformly across deepin services; plain qDebug()/qInfo() calls
    // arrive here with the "default" category.
    entry.category = prefixed("CODE_CATEGORY=", context.category ? QByteArray(context.category)
                                                                 : QByteArrayLiteral("default"));
    entry.identifier = QByteArray(kIdentifierField);
    return entry;
}

int sendJournalEntry(const JournalEntry &entry)
{
    // sd_journal_send_with_location treats its format argument as a printf
    // format string, so log text containing bare '%' characters (URL-encoded
    // file names, SQL fragments, format-like user data) is read as conversion
    // specifiers and the missing variadic arguments are dereferenced as
    // pointers — an out-of-bounds read that segfaults the whole service.
    // sd_journal_sendv_with_location takes explicit (pointer, length) pairs
    // and does no format parsing, which removes the entire class of bug
    // regardless of what the message contains.
    const struct iovec iov[] = {
        { const_cast<char *>(entry.message.constData()),
          static_cast<size_t>(entry.message.size()) },
        { const_cast<char *>(entry.priority.constData()),
          static_cast<size_t>(entry.priority.size()) },
        { const_cast<char *>(entry.identifier.constData()),
          static_cast<size_t>(entry.identifier.size()) },
        { const_cast<char *>(entry.category.constData()),
          static_cast<size_t>(entry.category.size()) },
    };

    return sd_journal_sendv_with_location(entry.file.constData(), entry.line.constData(),
                                          entry.funcName.constData(), iov,
                                          static_cast<int>(sizeof(iov) / sizeof(iov[0])));
}

void journalMessageHandler(QtMsgType type, const QMessageLogContext &context,
                           const QString &msg)
{
    const JournalEntry entry = buildJournalEntry(type, context, msg);
    if (sendJournalEntry(entry) < 0) {
        // Fallback for non-systemd environments (manual runs, tests).
        fprintf(stderr, "deepin-anything-index[%d]: %s\n",
                qtMsgTypeToJournalPriority(type), msg.toUtf8().constData());
        fflush(stderr);
    }
}

}   // namespace anything_index
