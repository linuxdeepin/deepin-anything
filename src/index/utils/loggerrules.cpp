// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#include "loggerrules.h"

#include "index_global.h"

#include <DConfig>

#include <QByteArray>
#include <QStringList>
#include <QVariant>

#include <cstdlib>

Q_LOGGING_CATEGORY(logIndex, "org.deepin.anything.index")

ANYTHING_INDEX_BEGIN_NAMESPACE

namespace {

constexpr char kAnythingAppId[] = "org.deepin.anything";
constexpr char kAnythingConfigId[] = "org.deepin.anything";
constexpr char kLogRulesKey[] = "log_rules";
constexpr char kDefaultLogRules[] = "*.debug=false;*.info=false;*.warning=true";

// Baseline copied from QT_LOGGING_RULES before Qt reads it. Kept as the base
// for every later DConfig update so a partial DConfig value such as
// "*anything*.info=true" only enables that override instead of dropping the
// session-wide debug/info suppression.
QString g_baselineRules;

// Intentionally leaked, following the existing DConfig watcher pattern in
// this service: destroying DConfig after QCoreApplication teardown is unsafe
// because of DTK's DConfigGlobalThread shutdown race.
Dtk::Core::DConfig *g_config = nullptr;

void applyRulesFromConfig()
{
    QString rules = QString::fromLatin1(kDefaultLogRules);
    if (g_config && g_config->isValid()) {
        const QVariant value = g_config->value(QString::fromLatin1(kLogRulesKey),
                                                QString::fromLatin1(kDefaultLogRules));
        if (value.isValid())
            rules = value.toString();
    }
    QLoggingCategory::setFilterRules(LoggerRules::mergeRules(g_baselineRules, rules));
}

}   // namespace

QString LoggerRules::mergeRules(const QString &baseline, const QString &rules)
{
    QStringList merged;
    const auto appendNormalized = [&merged](const QString &input) {
        QString normalized = input;
        normalized.replace(QLatin1Char(';'), QLatin1Char('\n'));
        const QStringList lines = normalized.split(QLatin1Char('\n'));
        for (const QString &rawLine : lines) {
            const QString line = rawLine.trimmed();
            if (line.isEmpty() || merged.contains(line))
                continue;
            merged.append(line);
        }
    };
    appendNormalized(baseline);
    appendNormalized(rules);
    return merged.join(QLatin1Char('\n'));
}

void LoggerRules::initLoggerRules()
{
    const bool hadEnvironmentRules = qEnvironmentVariableIsSet("QT_LOGGING_RULES");
    const QByteArray environmentRules = qgetenv("QT_LOGGING_RULES");
    g_baselineRules = QString::fromUtf8(environmentRules);
    qunsetenv("QT_LOGGING_RULES");

    g_config = Dtk::Core::DConfig::create(QString::fromLatin1(kAnythingAppId),
                                          QString::fromLatin1(kAnythingConfigId));
    if (g_config && g_config->isValid()) {
        QObject::connect(g_config, &Dtk::Core::DConfig::valueChanged, g_config,
                         [](const QString &key) {
                             if (key == QLatin1String(kLogRulesKey))
                                 applyRulesFromConfig();
                         });
    } else {
        qCWarning(logIndex) << "LoggerRules: failed to create DConfig" << kAnythingAppId
                            << kAnythingConfigId << ", using default log rules";
    }

    applyRulesFromConfig();

    // Qt has already read an empty environment rule set above, so restoring
    // the variable no longer overrides setFilterRules() in this process, while
    // child processes (e.g. the extractor) keep the session's default rules.
    if (hadEnvironmentRules)
        qputenv("QT_LOGGING_RULES", environmentRules);
}

ANYTHING_INDEX_END_NAMESPACE
