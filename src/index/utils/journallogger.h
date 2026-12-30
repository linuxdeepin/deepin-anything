// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef JOURNALLOGGER_H
#define JOURNALLOGGER_H

#include <QByteArray>
#include <QMessageLogContext>
#include <QString>

namespace anything_index {

/**
 * @brief One structured journal entry, already split into its fields.
 *
 * The fields are kept as separate byte arrays (never one concatenated string)
 * so the consumer can hand them to libsystemd without any format parsing.
 */
struct JournalEntry
{
    QByteArray message;      // "MESSAGE=<utf8 log text, verbatim>"
    QByteArray priority;     // "PRIORITY=<n>"
    QByteArray file;         // "CODE_FILE=<path>"
    QByteArray line;         // "CODE_LINE=<n>"
    QByteArray funcName;     // bare function name (libsystemd adds CODE_FUNC=)
    QByteArray category;     // "CODE_CATEGORY=<category>"
    QByteArray identifier;   // "SYSLOG_IDENTIFIER=<name>"
};

/**
 * @brief Map a Qt message type onto a syslog priority value.
 */
int qtMsgTypeToJournalPriority(QtMsgType type);

/**
 * @brief Build the journal fields for one Qt log message.
 *
 * Pure function: no I/O, no systemd calls. The message text is copied
 * verbatim — no escaping and no format interpretation — because the result is
 * submitted through the iovec API, which treats every field as opaque bytes.
 */
JournalEntry buildJournalEntry(QtMsgType type, const QMessageLogContext &context,
                               const QString &msg);

/**
 * @brief Submit a prepared entry to the systemd journal.
 * @return 0 on success, negative errno-style value on failure.
 */
int sendJournalEntry(const JournalEntry &entry);

/**
 * @brief Qt message handler: build an entry and submit it.
 *
 * Falls back to stderr when the journal is unavailable (manual runs, tests).
 */
void journalMessageHandler(QtMsgType type, const QMessageLogContext &context,
                           const QString &msg);

}   // namespace anything_index

#endif   // JOURNALLOGGER_H
