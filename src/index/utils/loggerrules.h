// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef LOGGERRULES_H
#define LOGGERRULES_H

#include <QLoggingCategory>
#include <QString>

// Single logging category shared by the whole index service. Keep the
// "anything" segment so that DConfig rules such as "*anything*.debug=true"
// match it.
Q_DECLARE_LOGGING_CATEGORY(logIndex)

namespace anything_index {

class LoggerRules
{
public:
    LoggerRules() = delete;

    // Must run at the very start of main(), before any Qt logging call and
    // before QApplication/QGuiApplication is constructed, because Qt caches
    // QT_LOGGING_RULES during logging-registry initialization and gives those
    // environment rules precedence over QLoggingCategory::setFilterRules().
    static void initLoggerRules();

    // Combines the environment baseline with the DConfig log_rules string
    // (semicolon separated, overrides appended last). Exposed for unit tests.
    static QString mergeRules(const QString &baseline, const QString &rules);
};

}   // namespace anything_index

#endif   // LOGGERRULES_H
