/*
 * This file is part of Notepad Next.
 * Copyright 2026 NotepadAI contributors
 *
 * Notepad Next is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#include <QtTest>
#include <QDir>

#include "UserEnvironment.h"

namespace {

QProcessEnvironment envOf(const QList<QPair<QString, QString>> &vars)
{
    QProcessEnvironment env;
    for (const auto &[name, value] : vars)
        env.insert(name, value);
    return env;
}

QString path(const QStringList &entries)
{
    return entries.join(QDir::listSeparator());
}

} // namespace

class TestUserEnvironment : public QObject
{
    Q_OBJECT

private slots:
    void changes_winOverTheProcess();
    void removed_goesUnlessTheProcessHasItsOwn();
    void unchanged_keepsWhatTheProcessHas();
    void path_replacedWhenStartedFromTheDesktop();
    void path_mergedByEntryOtherwise();
    void failedRead_changesNothing();
    void current_hasTheProcessVariables();
};

void TestUserEnvironment::changes_winOverTheProcess()
{
    const auto merged = UserEnvironment::merged(envOf({{"KEY", "old"}, {"HOME", "h"}}), envOf({{"KEY", "old"}}),
                                                envOf({{"KEY", "new"}, {"ADDED", "1"}}));
    QCOMPARE(merged.value("KEY"), QStringLiteral("new"));
    QCOMPARE(merged.value("ADDED"), QStringLiteral("1"));
    QCOMPARE(merged.value("HOME"), QStringLiteral("h"));
}

void TestUserEnvironment::removed_goesUnlessTheProcessHasItsOwn()
{
    const auto merged = UserEnvironment::merged(envOf({{"GONE", "x"}, {"MINE", "shell"}}),
                                                envOf({{"GONE", "x"}, {"MINE", "user"}, {"K", "1"}}), envOf({{"K", "1"}}));
    QVERIFY(!merged.contains("GONE"));
    QCOMPARE(merged.value("MINE"), QStringLiteral("shell"));
}

void TestUserEnvironment::unchanged_keepsWhatTheProcessHas()
{
    // A launching shell overrode it, and the user changed nothing since.
    const auto merged = UserEnvironment::merged(envOf({{"KEY", "shell"}}), envOf({{"KEY", "user"}}),
                                                envOf({{"KEY", "user"}}));
    QCOMPARE(merged.value("KEY"), QStringLiteral("shell"));
}

void TestUserEnvironment::path_replacedWhenStartedFromTheDesktop()
{
    const QString before = path({"a", "b"});
    const QString now = path({"new", "a", "b"});
    const auto merged = UserEnvironment::merged(envOf({{"PATH", before}}), envOf({{"PATH", before}}),
                                                envOf({{"PATH", now}}));
    QCOMPARE(merged.value("PATH"), now);
}

void TestUserEnvironment::path_mergedByEntryOtherwise()
{
    const auto merged = UserEnvironment::merged(envOf({{"PATH", path({"qt", "a", "b"})}}),
                                                envOf({{"PATH", path({"a", "b"})}}),
                                                envOf({{"PATH", path({"a", "c"})}}));
    QCOMPARE(merged.value("PATH"), path({"qt", "a", "c"}));
}

void TestUserEnvironment::failedRead_changesNothing()
{
    const auto process = envOf({{"KEY", "x"}});
    QCOMPARE(UserEnvironment::merged(process, envOf({{"KEY", "x"}}), {}).toStringList(), process.toStringList());
    QCOMPARE(UserEnvironment::merged(process, {}, envOf({{"KEY", "y"}})).toStringList(), process.toStringList());
}

void TestUserEnvironment::current_hasTheProcessVariables()
{
    qputenv("NOTEPADAI_TEST_ONLY_HERE", "1");
    UserEnvironment::captureBaseline();
    const QProcessEnvironment env = UserEnvironment::current();
    QCOMPARE(env.value("NOTEPADAI_TEST_ONLY_HERE"), QStringLiteral("1"));
    QCOMPARE(env.value("PATH"), qEnvironmentVariable("PATH")); // nothing changed meanwhile
}

QTEST_GUILESS_MAIN(TestUserEnvironment)
#include "test_user_environment.moc"
