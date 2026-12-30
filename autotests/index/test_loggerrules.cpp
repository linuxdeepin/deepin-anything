// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_loggerrules.cpp
 * @brief Tests for the rule merging helper used by LoggerRules.
 *
 * Qt requires newline-separated rules for QLoggingCategory::setFilterRules()
 * and applies later matching rules on top of earlier ones, so the merge order
 * (environment baseline first, DConfig overrides last) is load-bearing.
 */

#include <gtest/gtest.h>

#include <QByteArray>
#include <QString>

#include "index_global.h"
#include "utils/loggerrules.h"

using namespace anything_index;

TEST(LoggerRulesTest, SemicolonsBecomeNewlineSeparatedRules)
{
    const QString merged = LoggerRules::mergeRules(
        QStringLiteral("*.debug=false;*.info=false"),
        QStringLiteral("*.debug=false;*.info=false;*anything*.debug=true"));

    EXPECT_EQ(merged, QStringLiteral("*.debug=false\n*.info=false\n*anything*.debug=true"));
}

TEST(LoggerRulesTest, DuplicateAndBlankRulesAreDropped)
{
    const QString merged = LoggerRules::mergeRules(
        QStringLiteral(" *.debug=false ;\n*.info=false ; "),
        QStringLiteral("*.info=false; *.debug=false; *anything*.debug=true ;"));

    EXPECT_EQ(merged, QStringLiteral("*.debug=false\n*.info=false\n*anything*.debug=true"));
}

TEST(LoggerRulesTest, OverridesAreAppendedAfterBaseline)
{
    // Later matching rules win, so a DConfig override such as
    // "*anything*.debug=true" must come after the session baseline.
    const QString merged = LoggerRules::mergeRules(
        QStringLiteral("*.debug=false;*.info=false"),
        QStringLiteral("*anything*.debug=true"));

    EXPECT_EQ(merged, QStringLiteral("*.debug=false\n*.info=false\n*anything*.debug=true"));
}

TEST(LoggerRulesTest, EmptyInputsProduceNoRules)
{
    EXPECT_EQ(LoggerRules::mergeRules(QString(), QString()), QString());
}

TEST(LoggerRulesTest, EmptyBaselineUsesDConfigRules)
{
    const QString merged = LoggerRules::mergeRules(
        QString(),
        QStringLiteral("*.debug=false;*.info=false;*.warning=true"));

    EXPECT_EQ(merged, QStringLiteral("*.debug=false\n*.info=false\n*.warning=true"));
}
