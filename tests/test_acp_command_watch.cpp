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

#include "AcpCommandWatch.h"

namespace {

constexpr qint64 kT0 = 1'700'000'000'000;
constexpr qint64 kMin = AcpCommandWatch::kMinuteMs;

QJsonObject command(const char *line, QJsonObject extra = {})
{
    extra.insert(QStringLiteral("command"), QLatin1String(line));
    if (!extra.contains(QStringLiteral("WaitMsBeforeAsync")))
        extra.insert(QStringLiteral("WaitMsBeforeAsync"), 1000);
    return extra;
}

void start(AcpCommandWatch &w, const char *id, const QJsonObject &input, qint64 at)
{
    w.noteActivity(at);
    w.note(QLatin1String(id), QStringLiteral("run_command"), QStringLiteral("in_progress"), input, at);
}

// Runs the timer's part: every due time up to `until`; the times checks went out.
QVector<qint64> checksUntil(AcpCommandWatch &w, qint64 until, QVector<qint64> *overdueAt = nullptr)
{
    QVector<qint64> out;
    for (qint64 next = w.nextDueMs(); next > 0 && next <= until; next = w.nextDueMs()) {
        const AcpCommandWatch::Due due = w.due(next);
        if (overdueAt && !due.overdue.isEmpty())
            overdueAt->append(next);
        if (!due.check.isEmpty()) {
            out.append(next);
            w.noteChecked(due.check, /*automatic=*/true, next);
        }
    }
    return out;
}

} // namespace

class TestAcpCommandWatch : public QObject
{
    Q_OBJECT

private slots:
    void silentCommand_isCheckedWithBackoff_thenOverdue();
    void activity_postponesTheCheck();
    void notificationTimeout_isWaitedForFirst();
    void daemon_isListedButNeverChecked();
    void permissionWait_doesNotCount();
    void off_neverChecks_butStillLists();
    void oneCheck_coversEveryQuietCommand();
    void userCheck_doesNotCountTowardsOverdue();
    void turnEnd_keepsOnlyDaemons();
    void otherTools_areIgnored();
    void prompts_nameTheCommands();
};

void TestAcpCommandWatch::silentCommand_isCheckedWithBackoff_thenOverdue()
{
    AcpCommandWatch w;
    start(w, "a", command("python remote_build.py pull-src"), kT0);
    QVector<qint64> overdue;
    const QVector<qint64> checks = checksUntil(w, kT0 + 5 * 60 * kMin, &overdue);
    // 15 min of silence, then 30, 60 and 60 after the previous check.
    QCOMPARE(checks, (QVector<qint64>{kT0 + 15 * kMin, kT0 + 45 * kMin, kT0 + 105 * kMin, kT0 + 165 * kMin,
                                      kT0 + 225 * kMin, kT0 + 285 * kMin}));
    QCOMPARE(overdue, (QVector<qint64>{kT0 + 50 * kMin})); // once, 5 min after the second check
    QVERIFY(w.find(QStringLiteral("a"))->overdue);
    // Its end takes it off the list.
    QVERIFY(w.note(QStringLiteral("a"), {}, QStringLiteral("failed"), {}, kT0 + 300 * kMin));
    QVERIFY(w.isEmpty());
    QCOMPARE(w.nextDueMs(), 0);
}

void TestAcpCommandWatch::activity_postponesTheCheck()
{
    AcpCommandWatch w;
    start(w, "a", command("npm run build"), kT0);
    w.noteActivity(kT0 + 10 * kMin);
    QCOMPARE(checksUntil(w, kT0 + 24 * kMin), QVector<qint64>{});
    QCOMPARE(checksUntil(w, kT0 + 25 * kMin), QVector<qint64>{kT0 + 25 * kMin});
}

void TestAcpCommandWatch::notificationTimeout_isWaitedForFirst()
{
    AcpCommandWatch w;
    start(w, "a", command("train.py", {{QStringLiteral("NotificationTimeoutSeconds"), 3600}}), kT0);
    // agy wakes the model itself after an hour; it gets 5 minutes to act.
    QCOMPARE(checksUntil(w, kT0 + 65 * kMin), QVector<qint64>{kT0 + 65 * kMin});
    // The notification comes once: from here on the silence counts as usual.
    QCOMPARE(checksUntil(w, kT0 + 95 * kMin), QVector<qint64>{kT0 + 95 * kMin});
}

void TestAcpCommandWatch::daemon_isListedButNeverChecked()
{
    AcpCommandWatch w;
    start(w, "d", command("npm run dev", {{QStringLiteral("IsDaemon"), true}}), kT0);
    QVERIFY(w.isDaemon(QStringLiteral("d")));
    QCOMPARE(checksUntil(w, kT0 + 600 * kMin), QVector<qint64>{});
    QVERIFY(w.find(QStringLiteral("d"))->listed);
}

void TestAcpCommandWatch::permissionWait_doesNotCount()
{
    AcpCommandWatch w;
    const QJsonObject input = command("rm x");
    // agy 1.6.1: in_progress, then pending while it asks, then in_progress.
    start(w, "a", input, kT0);
    w.note(QStringLiteral("a"), QStringLiteral("run_command"), QStringLiteral("pending"), input, kT0);
    QCOMPARE(w.nextDueMs(), 0);
    start(w, "a", input, kT0 + 40 * kMin);
    QCOMPARE(w.find(QStringLiteral("a"))->startedAtMs, kT0 + 40 * kMin);
    QCOMPARE(checksUntil(w, kT0 + 55 * kMin), QVector<qint64>{kT0 + 55 * kMin});
}

void TestAcpCommandWatch::off_neverChecks_butStillLists()
{
    AcpCommandWatch w;
    w.setIntervalMs(0);
    start(w, "a", command("sleep 1000", {{QStringLiteral("WaitMsBeforeAsync"), 60000}}), kT0);
    QCOMPARE(w.nextDueMs(), kT0 + AcpCommandWatch::kMaxForegroundMs + AcpCommandWatch::kBackgroundSlackMs);
    QVERIFY(w.due(w.nextDueMs()).listChanged);
    QCOMPARE(w.nextDueMs(), 0);
}

void TestAcpCommandWatch::oneCheck_coversEveryQuietCommand()
{
    AcpCommandWatch w;
    start(w, "a", command("a"), kT0);
    start(w, "b", command("b"), kT0 + kMin);
    start(w, "timed", command("c", {{QStringLiteral("NotificationTimeoutSeconds"), 7200}}), kT0 + 2 * kMin);
    start(w, "server", command("d", {{QStringLiteral("IsDaemon"), true}}), kT0 + 2 * kMin);
    qint64 at = w.nextDueMs();
    AcpCommandWatch::Due due = w.due(at);
    while (due.check.isEmpty()) {
        at = w.nextDueMs();
        due = w.due(at);
    }
    QCOMPARE(at, kT0 + 17 * kMin);
    QCOMPARE(due.check, (QStringList{QStringLiteral("a"), QStringLiteral("b")}));
}

void TestAcpCommandWatch::userCheck_doesNotCountTowardsOverdue()
{
    AcpCommandWatch w;
    w.setIntervalMs(0);
    start(w, "a", command("a"), kT0);
    w.due(kT0 + kMin);
    for (int i = 1; i <= 4; ++i)
        w.noteChecked({QStringLiteral("a")}, /*automatic=*/false, kT0 + i * kMin);
    QCOMPARE(w.nextDueMs(), 0);
    QVERIFY(!w.find(QStringLiteral("a"))->overdue);
}

void TestAcpCommandWatch::turnEnd_keepsOnlyDaemons()
{
    AcpCommandWatch w;
    start(w, "a", command("a"), kT0);
    start(w, "d", command("d", {{QStringLiteral("IsDaemon"), true}}), kT0);
    w.due(kT0 + kMin);
    QVERIFY(w.turnEnded());
    QCOMPARE(w.commands().size(), 1);
    QVERIFY(w.isDaemon(QStringLiteral("d")));
    QVERIFY(!w.turnEnded());
    QVERIFY(w.clear());
}

void TestAcpCommandWatch::otherTools_areIgnored()
{
    AcpCommandWatch w;
    w.note(QStringLiteral("x"), QStringLiteral("read_file"), QStringLiteral("in_progress"),
           QJsonObject{{QStringLiteral("path"), QStringLiteral("a.txt")}}, kT0);
    w.note(QStringLiteral("y"), QStringLiteral("invoke_subagent"), QStringLiteral("in_progress"),
           QJsonObject{{QStringLiteral("prompt"), QStringLiteral("go")}}, kT0);
    QVERIFY(w.isEmpty());
}

void TestAcpCommandWatch::prompts_nameTheCommands()
{
    AcpCommandWatch w;
    start(w, "a", command("python  build.py\n --all %1"), kT0);
    const QString check = AcpCommandWatch::checkPrompt(w.commands(), false, kT0 + 75 * kMin);
    QVERIFY(check.startsWith(QStringLiteral("[NotepadAI note, not from the user]")));
    QVERIFY(check.contains(QStringLiteral("- `python build.py --all %1` (running for 1h15m)\n")));
    QVERIFY(AcpCommandWatch::stopPrompt(w.commands().first()).contains(QStringLiteral("`python build.py --all %1`")));
    QCOMPARE(AcpCommandWatch::durationLabel(20'000), QStringLiteral("<1m"));
    QCOMPARE(AcpCommandWatch::durationLabel(16 * kMin), QStringLiteral("16m"));
}

QTEST_GUILESS_MAIN(TestAcpCommandWatch)
#include "test_acp_command_watch.moc"
