/*
 * This file is part of Notepad Next.
 * Copyright 2026 NotepadAI contributors
 *
 * Notepad Next is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

// Reload agent (AcpAgentManager::reloadSession) against real processes: this
// executable started with --fake-acp-agent is a small ACP agent that logs what
// it is asked into FAKE_AGENT_DIR.

#include <QtTest>
#include <QApplication>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QToolButton>

#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <string>

#include "AcpAgentDefinition.h"
#include "AcpAgentManager.h"
#include "AcpAgentRegistry.h"
#include "AcpConnection.h"
#include "AcpSessionModel.h"
#include "AcpSessionView.h"
#include "AiAgentDock.h"
#include "ApplicationSettings.h"
#include "DataPaths.h"
#include "widgets/AiDockTitleBar.h"

namespace {

constexpr char kFakeAgentFlag[] = "--fake-acp-agent";

// ---------- The fake agent process ------------------------------------------

QString env(const char *name)
{
    return qEnvironmentVariable(name);
}

void logLine(const QString &line)
{
    QFile f(env("FAKE_AGENT_DIR") + QStringLiteral("/log.txt"));
    if (f.open(QIODevice::Append))
        f.write(env("FAKE_TAG").toUtf8() + ' ' + line.toUtf8() + '\n');
}

void sendFrame(const QJsonObject &obj)
{
    std::cout << QJsonDocument(obj).toJson(QJsonDocument::Compact).toStdString() << std::endl;
}

void reply(const QJsonValue &id, const QJsonObject &result)
{
    sendFrame({{QStringLiteral("jsonrpc"), QStringLiteral("2.0")}, {QStringLiteral("id"), id},
               {QStringLiteral("result"), result}});
}

void replyError(const QJsonValue &id, const QString &message)
{
    sendFrame({{QStringLiteral("jsonrpc"), QStringLiteral("2.0")}, {QStringLiteral("id"), id},
               {QStringLiteral("error"), QJsonObject{{QStringLiteral("code"), -32603},
                                                     {QStringLiteral("message"), message}}}});
}

void say(const QString &sessionId, const QString &text)
{
    sendFrame({{QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
               {QStringLiteral("method"), QStringLiteral("session/update")},
               {QStringLiteral("params"),
                QJsonObject{{QStringLiteral("sessionId"), sessionId},
                            {QStringLiteral("update"),
                             QJsonObject{{QStringLiteral("sessionUpdate"), QStringLiteral("agent_message_chunk")},
                                         {QStringLiteral("content"),
                                          QJsonObject{{QStringLiteral("type"), QStringLiteral("text")},
                                                      {QStringLiteral("text"), text}}}}}}}});
}

// Claude Code's own transcript, when this agent plays Claude Code.
QString transcriptFile(const QString &sessionId)
{
    return env("CLAUDE_CONFIG_DIR") + QStringLiteral("/projects/p/") + sessionId + QStringLiteral(".jsonl");
}

void writeRecord(const QString &sessionId, const QDateTime &when)
{
    if (env("CLAUDE_CONFIG_DIR").isEmpty())
        return;
    QDir().mkpath(env("CLAUDE_CONFIG_DIR") + QStringLiteral("/projects/p"));
    QFile f(transcriptFile(sessionId));
    if (f.open(QIODevice::Append)) {
        f.write(QJsonDocument(QJsonObject{{QStringLiteral("type"), QStringLiteral("user")},
                                          {QStringLiteral("timestamp"), when.toUTC().toString(Qt::ISODateWithMs)}})
                    .toJson(QJsonDocument::Compact)
                + '\n');
    }
}

int runFakeAgent()
{
    logLine(QStringLiteral("start"));
    std::string raw;
    while (std::getline(std::cin, raw)) {
        const QJsonObject msg = QJsonDocument::fromJson(QByteArray::fromStdString(raw)).object();
        const QString method = msg.value(QStringLiteral("method")).toString();
        const QJsonValue id = msg.value(QStringLiteral("id"));
        const QJsonObject params = msg.value(QStringLiteral("params")).toObject();
        const QString sessionId = params.value(QStringLiteral("sessionId")).toString();
        const QJsonObject setup{
            {QStringLiteral("models"),
             QJsonObject{{QStringLiteral("currentModelId"), QStringLiteral("m1")},
                         {QStringLiteral("availableModels"),
                          QJsonArray{QJsonObject{{QStringLiteral("modelId"), QStringLiteral("m1")},
                                                 {QStringLiteral("name"), QStringLiteral("M1")}}}}}}};
        if (method == QLatin1String("initialize")) {
            QJsonObject caps{{QStringLiteral("close"), QJsonObject()}};
            if (env("FAKE_NO_RESUME").isEmpty())
                caps.insert(QStringLiteral("resume"), QJsonObject());
            reply(id, {{QStringLiteral("protocolVersion"), 1},
                       {QStringLiteral("agentInfo"), QJsonObject{{QStringLiteral("name"), QStringLiteral("fake")},
                                                                 {QStringLiteral("version"), env("FAKE_VERSION")}}},
                       {QStringLiteral("agentCapabilities"),
                        QJsonObject{{QStringLiteral("sessionCapabilities"), caps}}}});
        } else if (method == QLatin1String("session/new")) {
            logLine(QStringLiteral("new"));
            QJsonObject result = setup;
            result.insert(QStringLiteral("sessionId"), QStringLiteral("agent-") + env("FAKE_TAG"));
            reply(id, result);
        } else if (method == QLatin1String("session/resume")) {
            logLine(QStringLiteral("resume ") + sessionId);
            const bool lost = !env("CLAUDE_CONFIG_DIR").isEmpty() && !QFile::exists(transcriptFile(sessionId));
            if (lost || !env("FAKE_FAIL_RESUME").isEmpty())
                replyError(id, QStringLiteral("Resource not found"));
            else
                reply(id, setup);
        } else if (method == QLatin1String("session/prompt")) {
            const QString text =
                params.value(QStringLiteral("prompt")).toArray().at(0).toObject().value(QStringLiteral("text")).toString();
            logLine(QStringLiteral("prompt ") + text);
            if (text.startsWith(QLatin1String("DIE"))) {
                // The prompt was saved well before the reply that never was.
                writeRecord(sessionId, QDateTime::currentDateTimeUtc().addMSecs(-1500));
                say(sessionId, QStringLiteral("partial"));
                QThread::msleep(300);
                std::_Exit(3);
            }
            writeRecord(sessionId, QDateTime::currentDateTimeUtc());
            if (text.startsWith(QLatin1String("HANG"))) {
                say(sessionId, QStringLiteral("working on it"));
                continue; // the turn never ends, not even when cancelled
            }
            say(sessionId, QStringLiteral("reply from ") + env("FAKE_TAG"));
            writeRecord(sessionId, QDateTime::currentDateTimeUtc().addSecs(1));
            reply(id, {{QStringLiteral("stopReason"), QStringLiteral("end_turn")}});
        } else if (!id.isUndefined() && !method.isEmpty()) {
            reply(id, {});
        }
    }
    logLine(QStringLiteral("exit"));
    return 0;
}

} // namespace

class TestAcpReloadAgent : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase();
    void init();
    void cleanup();

    void idle_resumesTheSameSessionWithNewSettings();
    void failure_keepsTheOldAgentRunning();
    void working_isRefusedUnlessStoppedFirst();
    void agentWithoutResume_neverLosesTheConversation();
    void neverPrompted_startsANewAgentSession();
    void diedMidTurn_claudeConversationMovesToTheNewConfigDir();
    void restoredSession_takesNewSettingsWithoutStarting();
    void titleBarButton_reloadsTheOpenSession();
    void restart_usesNewSettings();
    void baseEnvironment_reachesTheAgent();

private:
    QMap<QString, QString> agentEnv(const QString &tag, const QString &version = QStringLiteral("1.0")) const;
    // Opens a session and waits for its agent.
    QString open(const QMap<QString, QString> &environment, const QString &name = QStringLiteral("Fake"));
    void setEnv(const QMap<QString, QString> &environment);
    bool sendAndWait(const QString &sessionId, const QString &text);
    QStringList log() const;
    QString transcript(const QString &sessionId) const;
    AcpSessionView *view(const QString &sessionId) const { return m_manager->dockOf(sessionId)->viewFor(sessionId); }

    QTemporaryDir m_settingsDir;
    std::unique_ptr<QTemporaryDir> m_dir;
    std::unique_ptr<ApplicationSettings> m_settings;
    std::unique_ptr<AcpAgentManager> m_manager;
};

void TestAcpReloadAgent::initTestCase()
{
    QVERIFY(m_settingsDir.isValid());
    QCoreApplication::setOrganizationName(QStringLiteral("NotepadNextTest"));
    QCoreApplication::setApplicationName(QStringLiteral("NotepadNextTest_ReloadAgent"));
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, m_settingsDir.path());
    DataPaths::init(m_settingsDir.path(), DataPaths::Source::Default);
}

void TestAcpReloadAgent::init()
{
    QSettings s;
    s.clear();
    s.sync();
    m_dir = std::make_unique<QTemporaryDir>();
    QVERIFY(m_dir->isValid());
    QVERIFY(QDir(m_dir->path()).mkpath(QStringLiteral("work")));
    m_settings = std::make_unique<ApplicationSettings>();
    m_manager = std::make_unique<AcpAgentManager>(m_settings.get());
}

void TestAcpReloadAgent::cleanup()
{
    AcpConnection::setBaseEnvironmentProvider({});
    m_manager->shutdown();
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    m_manager.reset();
    m_settings.reset();
}

QMap<QString, QString> TestAcpReloadAgent::agentEnv(const QString &tag, const QString &version) const
{
    return {{QStringLiteral("FAKE_AGENT_DIR"), m_dir->path()},
            {QStringLiteral("FAKE_TAG"), tag},
            {QStringLiteral("FAKE_VERSION"), version}};
}

QString TestAcpReloadAgent::open(const QMap<QString, QString> &environment, const QString &name)
{
    AcpAgentDefinition def;
    def.id = QStringLiteral("fake");
    def.name = name;
    def.command = QCoreApplication::applicationFilePath();
    def.args = QStringList{QString::fromLatin1(kFakeAgentFlag)};
    def.env = environment;
    def.interactiveQuestions = false;
    if (!m_manager->registry()->addAgent(def))
        return {};
    QSignalSpy attached(m_manager.get(), &AcpAgentManager::sessionAttached);
    if (!m_manager->openAgent(def.id, m_dir->path() + QStringLiteral("/work")))
        return {};
    const QString id = attached.at(0).at(0).toString();
    return QTest::qWaitFor([&]() { return m_manager->connectionFor(id)->isSessionReady(); }, 10000) ? id : QString();
}

void TestAcpReloadAgent::setEnv(const QMap<QString, QString> &environment)
{
    AcpAgentDefinition def = m_manager->registry()->agent(QStringLiteral("fake"));
    def.env = environment;
    QVERIFY(m_manager->registry()->updateAgent(def));
}

bool TestAcpReloadAgent::sendAndWait(const QString &sessionId, const QString &text)
{
    QSignalSpy ended(m_manager->connectionFor(sessionId), &AcpConnection::promptEnded);
    return view(sessionId)->sendFromComposer(text).isEmpty()
        && QTest::qWaitFor([&]() { return ended.count() > 0; }, 10000);
}

QStringList TestAcpReloadAgent::log() const
{
    QFile f(m_dir->path() + QStringLiteral("/log.txt"));
    if (!f.open(QIODevice::ReadOnly))
        return {};
    return QString::fromUtf8(f.readAll()).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
}

QString TestAcpReloadAgent::transcript(const QString &sessionId) const
{
    QStringList out;
    for (const AcpMessage &m : m_manager->modelFor(sessionId)->messages()) {
        QString text;
        for (const AcpProtocol::AcpContentBlock &block : m.content)
            text += block.text;
        out.append(m.role + QStringLiteral(": ") + text);
    }
    return out.join(QLatin1Char('\n'));
}

void TestAcpReloadAgent::idle_resumesTheSameSessionWithNewSettings()
{
    const QString id = open(agentEnv(QStringLiteral("one")));
    QVERIFY(!id.isEmpty());
    QVERIFY(sendAndWait(id, QStringLiteral("hello")));
    const AcpSessionModel *model = m_manager->modelFor(id);

    setEnv(agentEnv(QStringLiteral("two"), QStringLiteral("2.0")));
    QSignalSpy replaced(m_manager.get(), &AcpAgentManager::sessionConnectionReplaced);
    QCOMPARE(m_manager->reloadSession(id), QString());
    QVERIFY(m_manager->isReplacingAgent(id));
    QVERIFY(!m_manager->reloadSession(id).isEmpty()); // one at a time
    QVERIFY(!view(id)->sendFromComposer(QStringLiteral("too early")).isEmpty());
    QTRY_COMPARE_WITH_TIMEOUT(replaced.count(), 1, 10000);

    // Same session, same transcript, the agent's own session resumed.
    QCOMPARE(m_manager->modelFor(id), model);
    QVERIFY(log().contains(QStringLiteral("two resume agent-one")));
    QVERIFY(!log().contains(QStringLiteral("two new")));
    QVERIFY(transcript(id).contains(QStringLiteral("assistant: reply from one")));
    QTRY_VERIFY(transcript(id).contains(QStringLiteral("Reloaded Fake (1.0 → 2.0)")));
    QTRY_VERIFY_WITH_TIMEOUT(log().contains(QStringLiteral("one exit")), 5000);
    // The old agent stopped only once the new one had resumed.
    QVERIFY(log().indexOf(QStringLiteral("two resume agent-one")) < log().indexOf(QStringLiteral("one exit")));

    QVERIFY(sendAndWait(id, QStringLiteral("again")));
    QVERIFY(transcript(id).endsWith(QStringLiteral("assistant: reply from two")));
}

void TestAcpReloadAgent::failure_keepsTheOldAgentRunning()
{
    const QString id = open(agentEnv(QStringLiteral("one")));
    QVERIFY(!id.isEmpty());
    QVERIFY(sendAndWait(id, QStringLiteral("hello")));
    const AcpConnection *before = m_manager->connectionFor(id);

    QMap<QString, QString> broken = agentEnv(QStringLiteral("two"));
    broken.insert(QStringLiteral("FAKE_FAIL_RESUME"), QStringLiteral("1"));
    setEnv(broken);
    QSignalSpy failed(m_manager.get(), &AcpAgentManager::agentReplaceFailed);
    QCOMPARE(m_manager->reloadSession(id), QString());
    QTRY_COMPARE_WITH_TIMEOUT(failed.count(), 1, 10000);
    QVERIFY(!m_manager->isReplacingAgent(id));
    QCOMPARE(m_manager->connectionFor(id), before);
    QVERIFY(transcript(id).contains(QStringLiteral("Could not reload Fake: Resource not found")));
    QVERIFY(sendAndWait(id, QStringLiteral("still there?")));
    QVERIFY(transcript(id).endsWith(QStringLiteral("assistant: reply from one")));
}

void TestAcpReloadAgent::working_isRefusedUnlessStoppedFirst()
{
    const QString id = open(agentEnv(QStringLiteral("one")));
    QVERIFY(!id.isEmpty());
    QCOMPARE(view(id)->sendFromComposer(QStringLiteral("HANG")), QString());
    QTRY_VERIFY_WITH_TIMEOUT(transcript(id).contains(QStringLiteral("working on it")), 10000);
    QCOMPARE(m_manager->reloadBlock(id), AcpSwitchAgent::Block::TurnRunning);
    QVERIFY(!m_manager->reloadSession(id).isEmpty());
    QVERIFY(!m_manager->isReplacingAgent(id));
    QCOMPARE(view(id)->sendFromComposer(QStringLiteral("queued one")), QString()); // waits in the queue

    setEnv(agentEnv(QStringLiteral("two")));
    QSignalSpy replaced(m_manager.get(), &AcpAgentManager::sessionConnectionReplaced);
    QCOMPARE(m_manager->reloadSession(id, /*stopRunning=*/true), QString());
    QTRY_COMPARE_WITH_TIMEOUT(replaced.count(), 1, 15000);
    // Never two agents on one conversation mid-turn: the old one ended first.
    QVERIFY(log().indexOf(QStringLiteral("one exit")) >= 0);
    QVERIFY(log().indexOf(QStringLiteral("one exit")) < log().indexOf(QStringLiteral("two resume agent-one")));
    // The queued prompt went to the new agent, not to the dying one.
    QTRY_VERIFY_WITH_TIMEOUT(transcript(id).endsWith(QStringLiteral("assistant: reply from two")), 10000);
    QVERIFY(log().contains(QStringLiteral("two prompt queued one")));
    QVERIFY(!log().contains(QStringLiteral("one prompt queued one")));
    QVERIFY(!m_manager->dockOf(id)->hasAgentExited(id));
}

void TestAcpReloadAgent::agentWithoutResume_neverLosesTheConversation()
{
    QMap<QString, QString> environment = agentEnv(QStringLiteral("one"));
    environment.insert(QStringLiteral("FAKE_NO_RESUME"), QStringLiteral("1"));
    const QString id = open(environment);
    QVERIFY(!id.isEmpty());
    QVERIFY(sendAndWait(id, QStringLiteral("hello")));
    QSignalSpy failed(m_manager.get(), &AcpAgentManager::agentReplaceFailed);
    QCOMPARE(m_manager->reloadSession(id), QString());
    QTRY_COMPARE_WITH_TIMEOUT(failed.count(), 1, 10000);
    QVERIFY(sendAndWait(id, QStringLiteral("still there?")));

    // Working: refused before anything is stopped.
    QCOMPARE(view(id)->sendFromComposer(QStringLiteral("HANG")), QString());
    QTRY_VERIFY_WITH_TIMEOUT(transcript(id).contains(QStringLiteral("working on it")), 10000);
    QVERIFY(!m_manager->reloadSession(id, /*stopRunning=*/true).isEmpty());
    QVERIFY(m_manager->modelFor(id)->isProcessing());
    QVERIFY(!log().contains(QStringLiteral("one exit")) || log().count(QStringLiteral("one start")) > 1);
}

void TestAcpReloadAgent::neverPrompted_startsANewAgentSession()
{
    const QString id = open(agentEnv(QStringLiteral("one")));
    QVERIFY(!id.isEmpty());
    setEnv(agentEnv(QStringLiteral("two")));
    QSignalSpy replaced(m_manager.get(), &AcpAgentManager::sessionConnectionReplaced);
    QCOMPARE(m_manager->reloadSession(id), QString());
    QTRY_COMPARE_WITH_TIMEOUT(replaced.count(), 1, 10000);
    QVERIFY(log().contains(QStringLiteral("two new")));
    QCOMPARE(m_manager->modelFor(id)->acpSessionId(), QStringLiteral("agent-two"));
}

void TestAcpReloadAgent::diedMidTurn_claudeConversationMovesToTheNewConfigDir()
{
    QMap<QString, QString> environment = agentEnv(QStringLiteral("one"));
    environment.insert(QStringLiteral("CLAUDE_CONFIG_DIR"), m_dir->path() + QStringLiteral("/cfg-a"));
    const QString id = open(environment, QStringLiteral("My Claude"));
    QVERIFY(!id.isEmpty());
    QVERIFY(sendAndWait(id, QStringLiteral("hello")));
    QVERIFY(QTest::qWaitFor([&]() { return !m_manager->modelFor(id)->isProcessing(); }, 5000));
    QTest::qWait(1200); // the finished turn's last record lies 1 s ahead
    QCOMPARE(view(id)->sendFromComposer(QStringLiteral("DIE now")), QString());
    QTRY_VERIFY_WITH_TIMEOUT(m_manager->dockOf(id)->hasAgentExited(id), 10000);
    QVERIFY(m_manager->connectionFor(id)->exitCutTurn());

    environment = agentEnv(QStringLiteral("two"));
    environment.insert(QStringLiteral("CLAUDE_CONFIG_DIR"), m_dir->path() + QStringLiteral("/cfg-b"));
    setEnv(environment);
    // Through the banner: it offers Reload beside Restart.
    auto *banner = view(id)->findChild<QToolButton *>(QStringLiteral("chatBannerAction"));
    auto *second = view(id)->findChild<QToolButton *>(QStringLiteral("chatBannerSecondAction"));
    QVERIFY(banner && !banner->isHidden());
    QVERIFY(second && !second->isHidden());
    QSignalSpy replaced(m_manager.get(), &AcpAgentManager::sessionConnectionReplaced);
    banner->click();
    QTRY_COMPARE_WITH_TIMEOUT(replaced.count(), 1, 10000);
    QVERIFY(QFile::exists(m_dir->path() + QStringLiteral("/cfg-b/projects/p/agent-one.jsonl")));
    QVERIFY(banner->isHidden());
    QVERIFY(!m_manager->dockOf(id)->hasAgentExited(id));
    QVERIFY(sendAndWait(id, QStringLiteral("go on")));
    QVERIFY(transcript(id).endsWith(QStringLiteral("assistant: reply from two")));
}

void TestAcpReloadAgent::restoredSession_takesNewSettingsWithoutStarting()
{
    const QString id = open(agentEnv(QStringLiteral("one")));
    QVERIFY(!id.isEmpty());
    QVERIFY(sendAndWait(id, QStringLiteral("hello")));
    m_manager->freezeOpenSessions();
    m_manager->shutdown();
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    m_manager = std::make_unique<AcpAgentManager>(m_settings.get());
    QCOMPARE(m_manager->restoreOpenSessions({}).size(), 1);
    QVERIFY(m_manager->connectionFor(id)->isDormant());

    // Changed settings reach it without a reload...
    setEnv(agentEnv(QStringLiteral("two")));
    QCOMPARE(m_manager->connectionFor(id)->definition().env.value(QStringLiteral("FAKE_TAG")), QStringLiteral("two"));
    // ...and a reload still starts nothing.
    QCOMPARE(m_manager->reloadSession(id), QString());
    QVERIFY(m_manager->connectionFor(id)->isDormant());
    QVERIFY(!log().contains(QStringLiteral("two start")));
    QCOMPARE(view(id)->sendFromComposer(QStringLiteral("go on")), QString());
    QTRY_VERIFY_WITH_TIMEOUT(transcript(id).endsWith(QStringLiteral("assistant: reply from two")), 10000);
    QVERIFY(log().contains(QStringLiteral("two resume agent-one")));
}

void TestAcpReloadAgent::titleBarButton_reloadsTheOpenSession()
{
    const QString id = open(agentEnv(QStringLiteral("one")));
    QVERIFY(!id.isEmpty());
    setEnv(agentEnv(QStringLiteral("two")));
    auto *button = m_manager->dockOf(id)->findChild<QToolButton *>(QLatin1String(AiDockTitleBar::kReloadButtonName));
    QVERIFY(button);
    QSignalSpy replaced(m_manager.get(), &AcpAgentManager::sessionConnectionReplaced);
    button->click();
    QTRY_VERIFY_WITH_TIMEOUT(m_manager->isReplacingAgent(id), 5000);
    QVERIFY(!button->isEnabled());
    QTRY_COMPARE_WITH_TIMEOUT(replaced.count(), 1, 10000);
    QVERIFY(button->isEnabled());
    QCOMPARE(m_manager->sessionsOfAgent(QStringLiteral("fake")), QStringList{id});
}

void TestAcpReloadAgent::restart_usesNewSettings()
{
    const QString id = open(agentEnv(QStringLiteral("one")));
    QVERIFY(!id.isEmpty());
    setEnv(agentEnv(QStringLiteral("two")));
    const QString next = m_manager->restartSession(id);
    QVERIFY(!next.isEmpty());
    QTRY_VERIFY_WITH_TIMEOUT(m_manager->connectionFor(next)->isSessionReady(), 10000);
    QVERIFY(log().contains(QStringLiteral("two new")));
}

void TestAcpReloadAgent::baseEnvironment_reachesTheAgent()
{
    QString tag = QStringLiteral("one");
    AcpConnection::setBaseEnvironmentProvider([&tag]() {
        QProcessEnvironment e = QProcessEnvironment::systemEnvironment();
        e.insert(QStringLiteral("FAKE_TAG"), tag);
        return e;
    });
    QMap<QString, QString> environment = agentEnv(QString());
    environment.remove(QStringLiteral("FAKE_TAG"));
    const QString id = open(environment);
    QVERIFY(!id.isEmpty());
    tag = QStringLiteral("two"); // the user changed a Windows variable
    QSignalSpy replaced(m_manager.get(), &AcpAgentManager::sessionConnectionReplaced);
    QCOMPARE(m_manager->reloadSession(id), QString());
    QTRY_COMPARE_WITH_TIMEOUT(replaced.count(), 1, 10000);
    QVERIFY(log().contains(QStringLiteral("two new")));
}

int main(int argc, char *argv[])
{
    for (int i = 1; i < argc; ++i) {
        if (qstrcmp(argv[i], kFakeAgentFlag) == 0)
            return runFakeAgent();
    }
    QApplication app(argc, argv);
    TestAcpReloadAgent test;
    return QTest::qExec(&test, argc, argv);
}

#include "test_acp_reload_agent.moc"
