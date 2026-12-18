/*
 * This file is part of Notepad Next.
 * Copyright 2026 NotepadAI contributors
 *
 * Notepad Next is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

// History journal: a session persists as a base snapshot plus appended
// records. Whatever the live model did, base + journal must load back into
// the same history (toHistoryJson equal), and the store's compaction,
// deletion and healing must keep that true.

#include <QtTest>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>
#include <QRandomGenerator>
#include <QSignalSpy>
#include <QTemporaryDir>

#include <memory>

#include "AcpHistoryStore.h"
#include "AcpProtocol.h"
#include "AcpSessionModel.h"
#include "DataPaths.h"

using AcpProtocol::AcpToolCall;
using AcpProtocol::AcpToolCallUpdate;
using AcpProtocol::AcpUsage;

namespace {

QJsonObject comparable(QJsonObject history)
{
    history.remove(QStringLiteral("updatedAt"));
    return history;
}

QJsonArray textContent(const QString &text)
{
    return QJsonArray{QJsonObject{
        {QStringLiteral("type"), QStringLiteral("content")},
        {QStringLiteral("content"),
         QJsonObject{{QStringLiteral("type"), QStringLiteral("text")}, {QStringLiteral("text"), text}}}}};
}

// One batch of model events, picked by `rng`, as the wire would drive them.
struct Driver
{
    AcpSessionModel &model;
    QRandomGenerator rng;
    int nextCall = 0;
    QStringList calls;       // main-agent calls
    QStringList agentCalls;  // calls that can have subagent children
    bool judgeOpen = false;

    QString word() { return QStringLiteral("w%1 ").arg(rng.bounded(1000)); }

    void step()
    {
        // A judge turn runs while the coding agent is idle; it ends removed
        // or kept (closed) before the agent streams again.
        if (judgeOpen) {
            switch (rng.bounded(4)) {
            case 0:
                model.removeGoalJudgeTurn();
                judgeOpen = false;
                return;
            case 1:
                model.closeGoalJudgeStreaming();
                judgeOpen = false;
                return;
            default:
                break;
            }
        }
        switch (judgeOpen ? 11 : rng.bounded(13)) {
        case 0:
        case 1:
            model.onMessageChunk(word());
            break;
        case 2:
            model.onThoughtChunk(word());
            break;
        case 3: {
            AcpToolCall tc;
            tc.id = QStringLiteral("call-%1").arg(nextCall++);
            tc.title = QStringLiteral("Bash ") + word();
            tc.kind = QStringLiteral("execute");
            tc.status = QStringLiteral("in_progress");
            tc.rawInput = QJsonObject{{QStringLiteral("command"), word()}};
            const bool agent = rng.bounded(4) == 0;
            if (agent) {
                tc.title = QStringLiteral("Agent");
                tc.rawInput = QJsonObject{{QStringLiteral("subagent_type"), QStringLiteral("explore")},
                                          {QStringLiteral("description"), word()},
                                          {QStringLiteral("prompt"), word()}};
                agentCalls.append(tc.id);
            } else if (!agentCalls.isEmpty() && rng.bounded(2) == 0) {
                tc.parentToolCallId = agentCalls.at(rng.bounded(agentCalls.size()));
            }
            calls.append(tc.id);
            model.onToolCallReceived(tc);
            break;
        }
        case 4:
        case 5: {
            if (calls.isEmpty())
                break;
            AcpToolCallUpdate u;
            u.id = calls.at(rng.bounded(calls.size()));
            u.status = rng.bounded(2) ? QStringLiteral("completed") : QStringLiteral("failed");
            u.content = textContent(word());
            u.rawOutput = QJsonObject{{QStringLiteral("stdout"), word()}};
            model.onToolCallUpdated(u);
            break;
        }
        case 6: {
            // Late subagent attribution on a refining update.
            if (calls.isEmpty() || agentCalls.isEmpty())
                break;
            AcpToolCallUpdate u;
            u.id = calls.last();
            if (agentCalls.contains(u.id))
                break;
            u.parentToolCallId = agentCalls.first();
            model.onToolCallUpdated(u);
            break;
        }
        case 7:
            model.appendUserMessage(QStringLiteral("user ") + word(), {});
            break;
        case 8:
            model.appendSystemMessage(QStringLiteral("notice ") + word(), QStringLiteral("bench-marker"));
            break;
        case 9: {
            AcpUsage usage;
            usage.totalTokens = rng.bounded(100000);
            usage.maxTokens = 200000;
            model.onUsageUpdated(usage);
            break;
        }
        case 10:
            if (rng.bounded(2))
                model.setSessionName(QStringLiteral("name ") + word());
            else
                model.onSessionTitleChanged(QStringLiteral("title ") + word());
            break;
        case 11:
            if (!judgeOpen) {
                // The judge runs once the agent's turn has ended.
                model.onPromptStarted();
                model.onPromptEnded();
                model.beginGoalJudgeTurn(QStringLiteral("Goal · judging"));
                judgeOpen = true;
            } else {
                model.appendGoalJudgeChunk(word());
                AcpToolCall tc;
                tc.id = QStringLiteral("judge-%1").arg(nextCall++);
                tc.title = QStringLiteral("Read");
                tc.status = QStringLiteral("completed");
                model.upsertGoalJudgeToolCall(tc);
            }
            break;
        case 12:
            if (judgeOpen) {
                model.removeGoalJudgeTurn();
                judgeOpen = false;
            }
            break;
        }
    }
};

void flushAndDeliver(AcpSessionModel &model)
{
    // onPromptEnded writes what is pending at once; the store (same thread)
    // takes it from the event queue.
    model.onPromptStarted();
    model.onPromptEnded();
    QCoreApplication::processEvents();
    QCoreApplication::processEvents();
}

} // namespace

class TestAcpHistoryJournal : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase();
    void randomEditsReloadExactly_data();
    void randomEditsReloadExactly();
    void laterWritesAreJournalNotSnapshots();
    void goalJudgeCutRemovesWrittenTail();
    void tornTailIsDroppedAndHealed();
    void unknownRecordHeals();
    void compactionFoldsJournalIntoBase();
    void deleteHistoryRemovesJournal();
    void scheduledSnapshotBeforeAppendIsWrittenFirst();

private:
    QTemporaryDir m_dataDir;
};

void TestAcpHistoryJournal::initTestCase()
{
    // The store's default directory comes from DataPaths; every test sets its own.
    DataPaths::init(m_dataDir.path(), DataPaths::Source::Default);
}

void TestAcpHistoryJournal::randomEditsReloadExactly_data()
{
    QTest::addColumn<quint32>("seed");
    for (quint32 seed = 1; seed <= 24; ++seed)
        QTest::newRow(qPrintable(QStringLiteral("seed %1").arg(seed))) << seed;
}

void TestAcpHistoryJournal::randomEditsReloadExactly()
{
    QFETCH(quint32, seed);
    QTemporaryDir tmp;
    AcpHistoryStore store;
    store.setHistoryDir(tmp.path());
    const QString sid = QStringLiteral("rand");

    AcpSessionModel live(sid, QStringLiteral("proj"), tmp.path());
    live.setHistoryStore(&store);
    Driver driver{live, QRandomGenerator(seed)};
    for (int round = 0; round < 30; ++round) {
        const int steps = 1 + static_cast<int>(driver.rng.bounded(12));
        for (int i = 0; i < steps; ++i)
            driver.step();
        flushAndDeliver(live);
        if (live.isEmpty())
            continue;
        const AcpSessionModel reloaded(sid, QStringLiteral("other"), tmp.path());
        QCOMPARE(comparable(reloaded.toHistoryJson()), comparable(live.toHistoryJson()));
    }
    QVERIFY2(QFileInfo::exists(store.journalPathForSession(sid)), "later writes go to the journal");
}

void TestAcpHistoryJournal::laterWritesAreJournalNotSnapshots()
{
    QTemporaryDir tmp;
    AcpHistoryStore store;
    store.setHistoryDir(tmp.path());
    const QString sid = QStringLiteral("journal");
    AcpSessionModel live(sid, QStringLiteral("proj"), tmp.path());
    live.setHistoryStore(&store);

    live.onMessageChunk(QStringLiteral("first"));
    flushAndDeliver(live);
    const QString base = store.filePathForSession(sid);
    QVERIFY(QFileInfo::exists(base));
    QVERIFY(!QFileInfo::exists(store.journalPathForSession(sid)));
    const QDateTime baseTime = QFileInfo(base).lastModified();
    const qint64 baseSize = QFileInfo(base).size();

    for (int i = 0; i < 5; ++i) {
        AcpToolCall tc;
        tc.id = QStringLiteral("c%1").arg(i);
        tc.title = QStringLiteral("Read");
        tc.status = QStringLiteral("completed");
        live.onToolCallReceived(tc);
        live.onMessageChunk(QStringLiteral(" more"));
        flushAndDeliver(live);
    }
    QCOMPARE(QFileInfo(base).size(), baseSize);
    QCOMPARE(QFileInfo(base).lastModified(), baseTime);
    QVERIFY(QFileInfo(store.journalPathForSession(sid)).size() > 0);

    // A write with nothing changed appends nothing.
    const qint64 journalSize = QFileInfo(store.journalPathForSession(sid)).size();
    flushAndDeliver(live);
    QCOMPARE(QFileInfo(store.journalPathForSession(sid)).size(), journalSize);

    const AcpSessionModel reloaded(sid, QString(), tmp.path());
    QCOMPARE(comparable(reloaded.toHistoryJson()), comparable(live.toHistoryJson()));
}

void TestAcpHistoryJournal::goalJudgeCutRemovesWrittenTail()
{
    QTemporaryDir tmp;
    AcpHistoryStore store;
    store.setHistoryDir(tmp.path());
    const QString sid = QStringLiteral("cut");
    AcpSessionModel live(sid, QStringLiteral("proj"), tmp.path());
    live.setHistoryStore(&store);

    live.onMessageChunk(QStringLiteral("kept"));
    flushAndDeliver(live);
    live.beginGoalJudgeTurn(QStringLiteral("Goal · judging"));
    live.appendGoalJudgeChunk(QStringLiteral("verdict"));
    AcpToolCall tc;
    tc.id = QStringLiteral("jr");
    tc.title = QStringLiteral("Read");
    tc.status = QStringLiteral("completed");
    live.upsertGoalJudgeToolCall(tc);
    flushAndDeliver(live); // the judge turn is on disk now
    {
        const AcpSessionModel mid(sid, QString(), tmp.path());
        QCOMPARE(mid.messages().size(), 3);
        QCOMPARE(mid.toolCalls().size(), 1);
    }
    live.removeGoalJudgeTurn();
    live.onMessageChunk(QStringLiteral("after"));
    flushAndDeliver(live);

    const AcpSessionModel reloaded(sid, QString(), tmp.path());
    QCOMPARE(reloaded.messages().size(), live.messages().size());
    QVERIFY(reloaded.toolCalls().isEmpty());
    QCOMPARE(comparable(reloaded.toHistoryJson()), comparable(live.toHistoryJson()));
}

void TestAcpHistoryJournal::tornTailIsDroppedAndHealed()
{
    QTemporaryDir tmp;
    AcpHistoryStore store;
    store.setHistoryDir(tmp.path());
    const QString sid = QStringLiteral("torn");
    QJsonObject expected;
    {
        AcpSessionModel live(sid, QStringLiteral("proj"), tmp.path());
        live.setHistoryStore(&store);
        live.onMessageChunk(QStringLiteral("one"));
        flushAndDeliver(live);
        live.appendUserMessage(QStringLiteral("two"), {});
        flushAndDeliver(live);
        expected = comparable(live.toHistoryJson());
        live.setHistoryStore(nullptr);
    }
    // A write that never finished: the last line has no newline.
    {
        QFile journal(store.journalPathForSession(sid));
        QVERIFY(journal.open(QIODevice::Append));
        journal.write(R"({"t":"m","i":2,"v":{"role":"user","con)");
    }

    AcpSessionModel healed(sid, QString(), tmp.path());
    QCOMPARE(comparable(healed.toHistoryJson()), expected);
    healed.setHistoryStore(&store);
    healed.onMessageChunk(QStringLiteral("three"));
    QSignalSpy spy(&store, &AcpHistoryStore::flushed);
    flushAndDeliver(healed);
    QVERIFY(spy.count() >= 1);
    // The next write was a snapshot: the torn journal is gone.
    QVERIFY(!QFileInfo::exists(store.journalPathForSession(sid)));
    const AcpSessionModel reloaded(sid, QString(), tmp.path());
    QCOMPARE(comparable(reloaded.toHistoryJson()), comparable(healed.toHistoryJson()));
}

void TestAcpHistoryJournal::unknownRecordHeals()
{
    QTemporaryDir tmp;
    AcpHistoryStore store;
    store.setHistoryDir(tmp.path());
    const QString sid = QStringLiteral("unknown");
    {
        AcpSessionModel live(sid, QStringLiteral("proj"), tmp.path());
        live.setHistoryStore(&store);
        live.onMessageChunk(QStringLiteral("one"));
        flushAndDeliver(live);
        live.setHistoryStore(nullptr);
    }
    {
        QFile journal(store.journalPathForSession(sid));
        QVERIFY(journal.open(QIODevice::Append));
        journal.write("{\"t\":\"future\",\"v\":1}\n");
    }
    AcpSessionModel healed(sid, QString(), tmp.path());
    QCOMPARE(healed.messages().size(), 1);
    healed.setHistoryStore(&store);
    healed.onMessageChunk(QStringLiteral(" more"));
    flushAndDeliver(healed);
    QVERIFY(!QFileInfo::exists(store.journalPathForSession(sid)));
}

void TestAcpHistoryJournal::compactionFoldsJournalIntoBase()
{
    QTemporaryDir tmp;
    AcpHistoryStore store;
    store.setHistoryDir(tmp.path());
    store.setCompactor(&AcpSessionModel::historyFromDisk);
    store.setCompactMinJournalBytes(4096);
    const QString sid = QStringLiteral("compact");
    AcpSessionModel live(sid, QStringLiteral("proj"), tmp.path());
    live.setHistoryStore(&store);
    live.onMessageChunk(QStringLiteral("start"));
    flushAndDeliver(live);

    bool compacted = false;
    for (int i = 0; i < 200 && !compacted; ++i) {
        AcpToolCall tc;
        tc.id = QStringLiteral("c%1").arg(i);
        tc.title = QStringLiteral("Read ") + QString(64, QLatin1Char('x'));
        tc.status = QStringLiteral("completed");
        live.onToolCallReceived(tc);
        const qint64 before = QFileInfo(store.journalPathForSession(sid)).size();
        flushAndDeliver(live);
        compacted = before > 0 && !QFileInfo::exists(store.journalPathForSession(sid));
    }
    QVERIFY2(compacted, "the journal was folded into the base");
    // Later records go on after the new base.
    live.onMessageChunk(QStringLiteral(" end"));
    flushAndDeliver(live);
    const AcpSessionModel reloaded(sid, QString(), tmp.path());
    QCOMPARE(comparable(reloaded.toHistoryJson()), comparable(live.toHistoryJson()));
}

void TestAcpHistoryJournal::deleteHistoryRemovesJournal()
{
    QTemporaryDir tmp;
    AcpHistoryStore store;
    store.setHistoryDir(tmp.path());
    const QString sid = QStringLiteral("del");
    {
        AcpSessionModel live(sid, QStringLiteral("proj"), tmp.path());
        live.setHistoryStore(&store);
        live.onMessageChunk(QStringLiteral("one"));
        flushAndDeliver(live);
        live.onMessageChunk(QStringLiteral(" two"));
        flushAndDeliver(live);
        live.setHistoryStore(nullptr);
    }
    QVERIFY(QFileInfo::exists(store.journalPathForSession(sid)));
    store.deleteHistory(sid);
    QVERIFY(!QFileInfo::exists(store.filePathForSession(sid)));
    QVERIFY(!QFileInfo::exists(store.journalPathForSession(sid)));
    const AcpSessionModel reloaded(sid, QString(), tmp.path());
    QVERIFY(reloaded.isEmpty());
}

void TestAcpHistoryJournal::scheduledSnapshotBeforeAppendIsWrittenFirst()
{
    QTemporaryDir tmp;
    AcpHistoryStore store;
    store.setHistoryDir(tmp.path());
    const QString sid = QStringLiteral("order");
    QJsonObject base{{QStringLiteral("projectId"), QStringLiteral("p")},
                     {QStringLiteral("messages"),
                      QJsonArray{QJsonObject{{QStringLiteral("role"), QStringLiteral("user")},
                                             {QStringLiteral("content"),
                                              QJsonArray{QJsonObject{{QStringLiteral("type"), QStringLiteral("text")},
                                                                     {QStringLiteral("text"), QStringLiteral("hi")}}}}}}},
                     {QStringLiteral("timeline"),
                      QJsonArray{QJsonObject{{QStringLiteral("type"), QStringLiteral("message")},
                                             {QStringLiteral("messageIndex"), 0}}}}};
    store.scheduleWrite(sid, base);
    store.appendJournal(sid, QByteArrayLiteral(
        R"({"t":"m","i":1,"v":{"role":"assistant","content":[{"type":"text","text":"yo"}]}})" "\n"
        R"({"t":"tl","i":1,"v":[{"type":"message","messageIndex":1}]})" "\n"));
    const AcpSessionModel reloaded(sid, QString(), tmp.path());
    QCOMPARE(reloaded.messages().size(), 2);
    QCOMPARE(reloaded.timeline().size(), 2);
    QCOMPARE(reloaded.messages().at(1).content.first().text, QStringLiteral("yo"));
}

QTEST_GUILESS_MAIN(TestAcpHistoryJournal)
#include "test_acp_history_journal.moc"
