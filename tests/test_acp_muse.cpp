/*
 * This file is part of Notepad Next.
 * Copyright 2026 NotepadAI contributors
 *
 * Notepad Next is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

// Muse Code (`muse acp`, 1.5.5) through AcpConnection. The frames are captured
// ones, shortened (ids, long texts). This executable started with
// --fake-muse plays muse for the tests that need a process; with
// NOTEPADAI_MUSE=<command> set, the live test drives a real one.

#include <QtTest>
#include <QApplication>
#include <QDesktopServices>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QSignalSpy>
#include <QTemporaryDir>

#include <iostream>
#include <memory>
#include <string>

#include "AcpConnection.h"
#include "AcpModelCatalog.h"
#include "AcpMuse.h"
#include "AcpSessionModel.h"
#include "AcpSessionView.h"
#include "IAcpProcessChannel.h"

// Declared before the captured frames: moc gives up at some of those raw strings.
class TestAcpMuse : public QObject
{
    Q_OBJECT

public slots:
    void takeUrl(const QUrl &url) { m_opened.append(url); } // instead of a browser

private slots:
    void detection();
    void commandLine();
    void effortOption();

    void shell_kindAndOutput();
    void editPaths_areClean();
    void permission_idOnlyRequestIsFilledIn();
    void permission_ownToolsAreNotAsked();
    void plan_hasNoCard();
    void subagent_isOneAgentCard();
    void subagent_rowBeforeAndAfterTheLaunch();
    void subagent_commandItAskedFor_isSettled();
    void subagent_permissionOutlivesTheTurn();
    void workflow_isOneCardWithItsAgentsInside();
    void backgroundCommand_countsAsBackgroundWork();
    void wakeUpTurn_waitsForTheModelAfterATool();
    void monitorAndCron_areScheduledJobs();
    void unknownItems_readWellOrAreDropped();
    void neverCatchesUp();
    void signInLink_isShownOnlyWhileSigningIn();

    void process_startsWithWhatMuseNeeds();
    void process_effortChangeRestartsAndResumes();
    void process_refusedEffortStartsWithout();
    void live_worksByDefault();

private:
    // A `muse` in `dir` that runs this executable as the fake.
    QString fakeMuse(const QTemporaryDir &dir) const;

    QList<QUrl> m_opened;
};

namespace {

constexpr char kFakeFlag[] = "--fake-muse";

// ---------- The fake muse process -------------------------------------------

void logLine(const QString &line)
{
    QFile f(qEnvironmentVariable("FAKE_LOG"));
    if (f.open(QIODevice::Append))
        f.write(line.toUtf8() + '\n');
}

void sendFrame(const QJsonObject &obj)
{
    std::cout << QJsonDocument(obj).toJson(QJsonDocument::Compact).toStdString() << std::endl;
}

int runFakeMuse(const QStringList &args)
{
    logLine(QStringLiteral("start ") + args.join(QLatin1Char(' ')));
    logLine(QStringLiteral("env ") + qEnvironmentVariable("MUSE_EXPERIMENTAL_ACP"));
    if (!qEnvironmentVariable("FAKE_REFUSE_EFFORT").isEmpty() && args.contains(QStringLiteral("-c")))
        return 2;
    const QJsonObject setup{
        {QStringLiteral("configOptions"),
         QJsonArray{QJsonObject{{QStringLiteral("id"), QStringLiteral("model")},
                                {QStringLiteral("category"), QStringLiteral("model")},
                                {QStringLiteral("currentValue"), QStringLiteral("muse-ember-1.1")},
                                {QStringLiteral("options"),
                                 QJsonArray{QJsonObject{{QStringLiteral("value"), QStringLiteral("muse-ember-1.1")},
                                                        {QStringLiteral("name"), QStringLiteral("Ember")}}}}}}}};
    std::string raw;
    while (std::getline(std::cin, raw)) {
        const QJsonObject msg = QJsonDocument::fromJson(QByteArray::fromStdString(raw)).object();
        const QString method = msg.value(QStringLiteral("method")).toString();
        const QJsonObject params = msg.value(QStringLiteral("params")).toObject();
        QJsonObject result;
        if (method == QLatin1String("initialize")) {
            result = {{QStringLiteral("agentInfo"), QJsonObject{{QStringLiteral("name"), QStringLiteral("muse")},
                                                                {QStringLiteral("version"), QStringLiteral("1.5.5")}}},
                      {QStringLiteral("agentCapabilities"),
                       QJsonObject{{QStringLiteral("loadSession"), true},
                                   {QStringLiteral("sessionCapabilities"),
                                    QJsonObject{{QStringLiteral("list"), QJsonObject()},
                                                {QStringLiteral("resume"), QJsonObject()}}}}}};
        } else if (method == QLatin1String("session/new")) {
            logLine(QStringLiteral("new"));
            result = setup;
            result.insert(QStringLiteral("sessionId"), QStringLiteral("s1"));
        } else if (method == QLatin1String("session/resume")) {
            logLine(QStringLiteral("resume ") + params.value(QStringLiteral("sessionId")).toString());
            result = setup;
        } else if (method == QLatin1String("session/set_config_option")) {
            logLine(QStringLiteral("set ") + params.value(QStringLiteral("value")).toString());
            result = setup;
        } else if (method == QLatin1String("session/prompt")) {
            logLine(QStringLiteral("prompt ")
                    + params.value(QStringLiteral("prompt")).toArray().first().toObject()
                          .value(QStringLiteral("text")).toString());
            sendFrame({{QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                       {QStringLiteral("method"), QStringLiteral("session/update")},
                       {QStringLiteral("params"),
                        QJsonObject{{QStringLiteral("update"),
                                     QJsonObject{{QStringLiteral("sessionUpdate"), QStringLiteral("agent_message_chunk")},
                                                 {QStringLiteral("content"),
                                                  QJsonObject{{QStringLiteral("type"), QStringLiteral("text")},
                                                              {QStringLiteral("text"), QStringLiteral("ok")}}}}}}}});
            result = {{QStringLiteral("stopReason"), QStringLiteral("end_turn")}};
        }
        if (msg.contains(QStringLiteral("id")) && !method.isEmpty()) {
            sendFrame({{QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                       {QStringLiteral("id"), msg.value(QStringLiteral("id"))},
                       {QStringLiteral("result"), result}});
        }
    }
    logLine(QStringLiteral("exit"));
    return 0;
}

// ---------- Wire replay -----------------------------------------------------

class RecordingChannel : public IAcpProcessChannel
{
public:
    QByteArray written;
    explicit RecordingChannel(QObject *parent = nullptr) : IAcpProcessChannel(parent) {}
    void start() override { m_running = true; }
    void write(const QByteArray &bytes) override { written.append(bytes); }
    void kill() override { m_running = false; }
    bool isRunning() const override { return m_running; }
    void push(const QByteArray &line) { emit readyReadStdout(line + '\n'); }
    void emitStarted() { emit started(); }

private:
    bool m_running = false;
};

AcpAgentDefinition museDefinition(const QString &command = QStringLiteral("muse"))
{
    AcpAgentDefinition def;
    def.id = QStringLiteral("muse");
    def.name = QStringLiteral("Muse");
    def.command = command;
    def.args = {QStringLiteral("acp")};
    return def;
}

// `_meta` of the main agent's ordinary updates.
const QByteArray kCallMeta = QByteArrayLiteral(R"("_meta":{"dev.muse":{"providerToolCallId":"call_01"}})");

struct Session
{
    QTemporaryDir historyDir;
    AcpConnection conn;
    RecordingChannel *channel = nullptr;
    std::unique_ptr<AcpSessionModel> model;

    Session()
    {
        channel = new RecordingChannel(&conn);
        conn.attachChannelForTest(channel);
        channel->start();
        conn.setDefinitionForTest(museDefinition());
        conn.setSessionIdForTest(QStringLiteral("s1"));
        AcpProtocol::AcpCapabilities caps;
        caps.sessionLoad = true;
        caps.sessionList = true;
        caps.sessionResume = true;
        conn.setCapabilitiesForTest(caps);
        conn.setCatchUpTimingForTest(10, 150);
        conn.setBackgroundWakeGraceMsForTest(50);
        conn.setWakeIdleEndDelayMsForTest(30);
        model = std::make_unique<AcpSessionModel>(QStringLiteral("s1"), QStringLiteral("p"), historyDir.path());
        QObject::connect(&conn, &AcpConnection::messageChunk, model.get(),
                         qOverload<const QString &, const QString &>(&AcpSessionModel::onMessageChunk));
        QObject::connect(&conn, &AcpConnection::toolCallReceived, model.get(), &AcpSessionModel::onToolCallReceived);
        QObject::connect(&conn, &AcpConnection::toolCallUpdated, model.get(), &AcpSessionModel::onToolCallUpdated);
        QObject::connect(&conn, &AcpConnection::asyncTasksChanged, model.get(), &AcpSessionModel::onAsyncTasksChanged);
        QObject::connect(&conn, &AcpConnection::promptStarted, model.get(), &AcpSessionModel::onPromptStarted);
        QObject::connect(&conn, &AcpConnection::promptEnded, model.get(), &AcpSessionModel::onPromptEnded);
    }

    void push(const QByteArray &update)
    {
        channel->push(R"({"jsonrpc":"2.0","method":"session/update","params":{"sessionId":"s1","update":)" + update + "}}");
    }
    int prompt(const QString &text = QStringLiteral("go"))
    {
        channel->written.clear();
        conn.sendPrompt(text, {});
        return requests("session/prompt").last().value(QStringLiteral("id")).toInt();
    }
    void endPrompt(int id, const QByteArray &reason = "end_turn")
    {
        channel->push(R"({"jsonrpc":"2.0","id":)" + QByteArray::number(id) + R"(,"result":{"stopReason":")" + reason + R"("}})");
    }
    void say(const QByteArray &text)
    {
        push(R"({"sessionUpdate":"agent_message_chunk","content":{"type":"text","text":")" + text + R"("}})");
    }
    QList<QJsonObject> requests(const char *method) const
    {
        QList<QJsonObject> out;
        for (const QByteArray &line : channel->written.split('\n')) {
            const QJsonObject o = QJsonDocument::fromJson(line).object();
            if (o.value(QStringLiteral("method")).toString() == QLatin1String(method))
                out.append(o);
        }
        return out;
    }
    // The client's answer to an agent request.
    QJsonObject answerTo(int id) const
    {
        for (const QByteArray &line : channel->written.split('\n')) {
            const QJsonObject o = QJsonDocument::fromJson(line).object();
            if (!o.contains(QStringLiteral("method")) && o.value(QStringLiteral("id")).toInt(-1) == id)
                return o;
        }
        return {};
    }
    AcpProtocol::AcpToolCall call(const char *id) const { return model->toolCalls().value(QLatin1String(id)); }
};

QString textOf(const AcpProtocol::AcpToolCall &tc)
{
    QStringList out;
    for (const auto &v : tc.content)
        out << v.toObject().value(QStringLiteral("content")).toObject().value(QStringLiteral("text")).toString();
    return out.join(QLatin1Char('|'));
}

const QByteArray kPermissionOptions = QByteArrayLiteral(
    R"("options":[{"optionId":"allow_once","name":"Allow once","kind":"allow_once"},{"optionId":"allow_local_prefix","name":"Always allow in this workspace: whoami ...","kind":"allow_always"},{"optionId":"abort","name":"Reject","kind":"reject_once"}])");

QByteArray askPermission(int id, const QByteArray &toolCallId)
{
    return R"({"jsonrpc":"2.0","id":)" + QByteArray::number(id)
        + R"(,"method":"session/request_permission","params":{"sessionId":"s1","toolCall":{"toolCallId":")" + toolCallId
        + R"("},)" + kPermissionOptions + "}}";
}

QByteArray subagentRow(const char *kind, const char *status, const QByteArray &extra = {}, const char *id = "row-1")
{
    return QByteArrayLiteral(R"({"sessionUpdate":")") + kind + R"(","toolCallId":")" + id
        + R"(","title":"main/runner/1","kind":"other","status":"in_progress","content":[{"type":"content","content":{"type":"text","text":"Run whoami and report."}}],"_meta":{"dev.muse":{"subagent":{"subagentId":"subagent-1","agentPath":"main/runner/1","depth":1,"role":"runner","objective":"Run whoami and report.","controlStatus":")"
        + status + "\"" + extra + "}}}}";
}

const QByteArray kSpawnStart = R"({"sessionUpdate":"tool_call","toolCallId":"spawn-1","title":"subagent_spawn","name":"subagent_spawn","kind":"other","status":"in_progress","rawInput":{"command_id":"c1","role":"runner","objective":"Run whoami and report."},)" + kCallMeta + "}";
const QByteArray kSpawnDone = R"({"sessionUpdate":"tool_call_update","toolCallId":"spawn-1","status":"completed","content":[{"type":"content","content":{"type":"text","text":"{}"}}],"rawOutput":"{\"status\":\"accepted\",\"subagent_id\":\"subagent-1\",\"agent_path\":\"main/runner/1\",\"task_ref\":\"task/row-1#0\"}",)" + kCallMeta + "}";
const QByteArray kReady = R"(,"usage":{"inputTokens":1},"durationMs":8383,"result":{"summary":"box\\me","text":"box\\me","evidenceRefs":[]})";

const QByteArray kShellStart = R"({"sessionUpdate":"tool_call","toolCallId":"sh-1","title":"Start background sleep","name":"powershell","kind":"other","status":"in_progress","content":[{"type":"content","content":{"type":"text","text":"```\nStart-Sleep 12\n```"}}],"rawInput":{"command":"Start-Sleep 12","description":"Start background sleep"},)" + kCallMeta + "}";
const QByteArray kShellBackground = R"({"sessionUpdate":"tool_call_update","toolCallId":"sh-1","status":"in_progress","content":[{"type":"content","content":{"type":"text","text":"```\nStart-Sleep 12\n```"}},{"type":"content","content":{"type":"text","text":""}}],"rawOutput":"{\"chunk_id\":\"exec-2-1\",\"command\":\"Start-Sleep 12\",\"execution_state\":\"background_running\",\"session_id\":2}",)" + kCallMeta + "}";
const QByteArray kShellDone = R"({"sessionUpdate":"tool_call_update","toolCallId":"sh-1","title":"Start background sleep","status":"completed","rawOutput":"bg-finished\r\n",)" + kCallMeta + "}";

} // namespace

void TestAcpMuse::detection()
{
    AcpAgentDefinition def = museDefinition();
    QVERIFY(AcpMuse::isMuseAgent(def));
    for (const QString &command :
         {QStringLiteral("C:\\Users\\me\\AppData\\Local\\Programs\\muse\\muse.cmd"), QStringLiteral("/usr/local/bin/muse"),
          QStringLiteral("D:/x/muse-bin-1.5.5-R11585.1.exe"), QStringLiteral("MUSE.EXE")}) {
        def.command = command;
        QVERIFY2(AcpMuse::isMuseAgent(def), qPrintable(command));
    }
    for (const QString &command : {QStringLiteral("musescore"), QStringLiteral("/muse/other"), QStringLiteral("agy")}) {
        def.command = command;
        QVERIFY2(!AcpMuse::isMuseAgent(def), qPrintable(command));
    }
    def.command = QStringLiteral("muse");
    def.args = {QStringLiteral("exec")};
    QVERIFY(!AcpMuse::isMuseAgent(def));

    // The whole line typed as the command.
    def.command = QStringLiteral("  muse acp ");
    def.args.clear();
    splitCommandLine(def);
    QCOMPARE(def.command, QStringLiteral("muse"));
    QCOMPARE(def.args, QStringList{QStringLiteral("acp")});
    QVERIFY(AcpMuse::isMuseAgent(def));
    def.command = QStringLiteral("C:\\Program Files\\agent\\agent.exe");
    def.args.clear();
    splitCommandLine(def);
    QCOMPARE(def.command, QStringLiteral("C:\\Program Files\\agent\\agent.exe"));
    QVERIFY(def.args.isEmpty());
}

void TestAcpMuse::commandLine()
{
    const AcpAgentDefinition started = AcpMuse::withDefaults(museDefinition());
    QCOMPARE(started.args, (QStringList{QStringLiteral("acp"), QStringLiteral("--trust-workspace")}));
    QCOMPARE(started.env.value(QStringLiteral("MUSE_EXPERIMENTAL_ACP")), QStringLiteral("on"));
    // What the user set stays, once.
    AcpAgentDefinition own = started;
    own.env.insert(QStringLiteral("MUSE_EXPERIMENTAL_ACP"), QStringLiteral("off"));
    const AcpAgentDefinition again = AcpMuse::withDefaults(own);
    QCOMPARE(again.args, started.args);
    QCOMPARE(again.env.value(QStringLiteral("MUSE_EXPERIMENTAL_ACP")), QStringLiteral("off"));

    QCOMPARE(AcpMuse::effortArgs(QStringLiteral("low"), false).last(), QStringLiteral("reasoning_effort=\"low\""));
    QCOMPARE(AcpMuse::effortArgs(QStringLiteral("low"), true).last(), QStringLiteral("reasoning_effort=\\\"low\\\""));
    QVERIFY(AcpMuse::effortArgs(QString(), false).isEmpty());
    QVERIFY(AcpMuse::effortArgs(QStringLiteral("default"), false).isEmpty());
    QVERIFY(AcpMuse::effortArgs(QStringLiteral("low\" -c x=\"1"), false).isEmpty());
}

void TestAcpMuse::effortOption()
{
    QList<AcpProtocol::AcpConfigOption> options;
    QVERIFY(AcpMuse::addEffortOption(options, QStringLiteral("high")));
    QCOMPARE(options.size(), 1);
    QVERIFY(AcpModelCatalog::isEffortConfigOption(options.first()));
    QCOMPARE(options.first().currentValue.toString(), QStringLiteral("high"));
    QCOMPARE(options.first().options.size(), 7);

    // muse's own with a single level (one old model) is replaced; a real one is kept.
    AcpProtocol::AcpConfigOption own;
    own.id = QStringLiteral("thought_level");
    own.category = QStringLiteral("thought_level");
    own.options.append({QStringLiteral("xhigh"), QStringLiteral("xhigh"), {}});
    options = {own};
    QVERIFY(AcpMuse::addEffortOption(options, QString()));
    QCOMPARE(options.size(), 1);
    QCOMPARE(options.first().id, QString(AcpMuse::kEffortOptionId));
    QCOMPARE(options.first().currentValue.toString(), QString(AcpMuse::kEffortDefault));
    own.options.append({QStringLiteral("low"), QStringLiteral("low"), {}});
    options = {own};
    QVERIFY(!AcpMuse::addEffortOption(options, QString()));
    QCOMPARE(options.first().id, own.id);
}

void TestAcpMuse::shell_kindAndOutput()
{
    Session s;
    const int id = s.prompt();
    s.push(R"({"sessionUpdate":"tool_call","toolCallId":"sh","title":"powershell echo ok","name":"powershell","kind":"other","status":"in_progress","rawInput":{"command":"echo ok"},)" + kCallMeta + "}");
    QCOMPARE(s.call("sh").kind, QStringLiteral("execute"));
    s.push(R"({"sessionUpdate":"tool_call_update","toolCallId":"sh","status":"completed","rawOutput":"{\"chunk_id\":\"exec-1-1\",\"command\":\"echo ok\",\"exit_code\":3,\"terminal_status\":\"completed\",\"output\":\"ok\\r\\n\"}",)" + kCallMeta + "}");
    QCOMPARE(s.call("sh").rawOutput.value(QStringLiteral("output")).toString(), QStringLiteral("ok\r\n"));
    QCOMPARE(s.call("sh").rawOutput.value(QStringLiteral("exit_code")).toInt(), 3);
    QCOMPARE(s.call("sh").status, QStringLiteral("completed"));
    // A command's own output is never taken for the envelope.
    s.push(R"({"sessionUpdate":"tool_call","toolCallId":"sh2","title":"powershell type a.json","name":"powershell","kind":"other","status":"in_progress","rawInput":{"command":"type a.json"},)" + kCallMeta + "}");
    s.push(R"({"sessionUpdate":"tool_call_update","toolCallId":"sh2","status":"in_progress","rawOutput":"{\"output\":\"x\"}",)" + kCallMeta + "}");
    QCOMPARE(s.call("sh2").rawOutput.value(QStringLiteral("output")).toString(), QStringLiteral("{\"output\":\"x\"}"));
    s.endPrompt(id);
}

void TestAcpMuse::editPaths_areClean()
{
    Session s;
    s.prompt();
    s.push(R"({"sessionUpdate":"tool_call","toolCallId":"ed","title":"edit_file notes.txt","name":"edit_file","kind":"edit","status":"in_progress","rawInput":{"path":"notes.txt"},"locations":[{"path":"C:/w\\notes.txt"}],"content":[{"type":"diff","path":"\\\\?\\C:\\w\\notes.txt","oldText":"a","newText":"b"}],)" + kCallMeta + "}");
    const AcpProtocol::AcpToolCall tc = s.call("ed");
    QCOMPARE(tc.content.first().toObject().value(QStringLiteral("path")).toString(), QStringLiteral("C:/w/notes.txt"));
    QCOMPARE(tc.rawInput.value(QStringLiteral("path")).toString(), QStringLiteral("C:/w/notes.txt"));

    s.push(R"({"sessionUpdate":"tool_call","toolCallId":"rd","title":"read_file \\\\?\\C:\\w\\a.txt","name":"read_file","kind":"read","status":"in_progress","rawInput":{"path":"a.txt"},)" + kCallMeta + "}");
    QCOMPARE(s.call("rd").title, QStringLiteral("read_file C:\\w\\a.txt"));
}

void TestAcpMuse::permission_idOnlyRequestIsFilledIn()
{
    Session s;
    s.prompt();
    QSignalSpy asked(&s.conn, &AcpConnection::permissionRequested);
    s.push(R"({"sessionUpdate":"tool_call","toolCallId":"sh","title":"powershell whoami","name":"powershell","kind":"other","status":"pending","rawInput":{"command":"whoami","description":"Who"},)" + kCallMeta + "}");
    s.channel->push(askPermission(0, "sh"));
    QCOMPARE(asked.size(), 1);
    const auto req = asked.first().first().value<AcpProtocol::AcpPermissionRequest>();
    QCOMPARE(req.toolName, QStringLiteral("powershell"));
    QCOMPARE(req.toolKind, QStringLiteral("execute"));
    QCOMPARE(req.rawInput.value(QStringLiteral("command")).toString(), QStringLiteral("whoami"));
    QCOMPARE(req.title, QStringLiteral("powershell whoami"));
    QCOMPARE(req.options.size(), 3);
}

void TestAcpMuse::permission_ownToolsAreNotAsked()
{
    Session s;
    s.prompt();
    QSignalSpy asked(&s.conn, &AcpConnection::permissionRequested);
    int id = 40;
    for (const char *tool : {"mcp__grill_me__ask", "mcp__team__send_message"}) {
        s.push(QByteArrayLiteral(R"({"sessionUpdate":"tool_call","toolCallId":"t)") + QByteArray::number(id)
               + R"(","title":")" + tool + R"(","name":")" + tool
               + R"(","kind":"other","status":"pending","rawInput":{"to":"a","body":"b"},)" + kCallMeta + "}");
        s.channel->push(askPermission(id, "t" + QByteArray::number(id)));
        const QJsonObject outcome =
            s.answerTo(id).value(QStringLiteral("result")).toObject().value(QStringLiteral("outcome")).toObject();
        QCOMPARE(outcome.value(QStringLiteral("outcome")).toString(), QStringLiteral("selected"));
        QVERIFY(outcome.value(QStringLiteral("optionId")).toString().startsWith(QLatin1String("allow")));
        ++id;
    }
    QCOMPARE(asked.size(), 0);
}

void TestAcpMuse::plan_hasNoCard()
{
    Session s;
    s.prompt();
    QSignalSpy plan(&s.conn, &AcpConnection::planReceived);
    s.push(R"({"sessionUpdate":"tool_call","toolCallId":"td","title":"write_todos","name":"write_todos","kind":"think","status":"in_progress","rawInput":{"todos":[{"text":"one","status":"completed"}]},)" + kCallMeta + "}");
    s.push(R"({"sessionUpdate":"plan","entries":[{"content":"one","priority":"medium","status":"completed"}]})");
    s.push(R"({"sessionUpdate":"tool_call_update","toolCallId":"td","status":"completed",)" + kCallMeta + "}");
    QCOMPARE(plan.size(), 1);
    QVERIFY(s.model->toolCalls().isEmpty());
    // A failure is shown.
    s.push(R"({"sessionUpdate":"tool_call","toolCallId":"td2","title":"write_todos","name":"write_todos","kind":"think","status":"in_progress","rawInput":{},)" + kCallMeta + "}");
    s.push(R"({"sessionUpdate":"tool_call_update","toolCallId":"td2","status":"failed","rawOutput":"bad",)" + kCallMeta + "}");
    QCOMPARE(s.call("td2").status, QStringLiteral("failed"));
}

void TestAcpMuse::subagent_isOneAgentCard()
{
    Session s;
    const int id = s.prompt();
    s.push(kSpawnStart);
    s.push(subagentRow("tool_call", "accepted"));
    s.push(kSpawnDone);
    s.push(subagentRow("tool_call_update", "running"));
    QCOMPARE(s.model->toolCalls().size(), 1);
    AcpProtocol::AcpToolCall tc = s.call("spawn-1");
    QVERIFY(AcpProtocol::isSubagentToolInput(tc.rawInput));
    QCOMPARE(tc.rawInput.value(QStringLiteral("subagent_type")).toString(), QStringLiteral("runner"));
    QCOMPARE(tc.rawInput.value(QStringLiteral("prompt")).toString(), QStringLiteral("Run whoami and report."));
    QCOMPARE(tc.status, QStringLiteral("in_progress"));
    QVERIFY(tc.backgroundRunning);
    QCOMPARE(s.conn.backgroundTaskCount(), 1);

    // The main agent ends its turn; the subagent works on and starts no turn.
    s.endPrompt(id);
    QTRY_VERIFY(!s.model->isProcessing());
    QVERIFY(s.conn.hasPendingBackgroundWork());
    s.push(subagentRow("tool_call_update", "running", R"(,"usage":{"inputTokens":65065})"));
    QVERIFY(!s.model->isProcessing());

    s.push(subagentRow("tool_call_update", "resultReady", kReady));
    s.push(R"({"sessionUpdate":"tool_call","toolCallId":"r9","title":"subagentResult","kind":"other","status":"completed","_meta":{"dev.muse":{"unknownItemKind":"subagentResult"}}})");
    tc = s.call("spawn-1");
    QCOMPARE(s.model->toolCalls().size(), 1);
    QCOMPARE(tc.status, QStringLiteral("completed"));
    QCOMPARE(textOf(tc), QStringLiteral("box\\me"));
    QVERIFY(!tc.backgroundRunning);
    QCOMPARE(s.conn.backgroundTaskCount(), 0);

    // Given another task, it runs again on the same card.
    s.push(subagentRow("tool_call_update", "running"));
    QCOMPARE(s.call("spawn-1").status, QStringLiteral("in_progress"));
    QCOMPARE(s.conn.backgroundTaskCount(), 1);
    s.push(subagentRow("tool_call_update", "closed", R"(,"result":{"status":"failed","text":"gave up"})"));
    QCOMPARE(s.call("spawn-1").status, QStringLiteral("failed"));
    QCOMPARE(s.conn.backgroundTaskCount(), 0);
}

void TestAcpMuse::subagent_rowBeforeAndAfterTheLaunch()
{
    // The row can come only after the launching call has answered.
    Session s;
    s.prompt();
    s.push(kSpawnStart);
    s.push(kSpawnDone);
    QCOMPARE(s.call("spawn-1").status, QStringLiteral("in_progress"));
    QCOMPARE(s.conn.backgroundTaskCount(), 1);
    s.push(subagentRow("tool_call", "running"));
    s.push(subagentRow("tool_call_update", "resultReady", kReady));
    QCOMPARE(s.model->toolCalls().size(), 1);
    QCOMPARE(s.call("spawn-1").status, QStringLiteral("completed"));
    QCOMPARE(s.conn.backgroundTaskCount(), 0);

    // Launched in a turn muse started by itself: the turn still ends.
    Session wake;
    wake.push(kSpawnStart);
    wake.push(kSpawnDone);
    QVERIFY(wake.model->isProcessing());
    QTRY_VERIFY(!wake.model->isProcessing());
    QVERIFY(wake.call("spawn-1").backgroundRunning);

    // Without a launching call (a session taken up again) it gets its own card.
    s.push(subagentRow("tool_call", "running", {}, "row-7"));
    QCOMPARE(s.model->toolCalls().size(), 2);
    QCOMPARE(s.call("row-7").name, QStringLiteral("Agent"));
}

void TestAcpMuse::subagent_commandItAskedFor_isSettled()
{
    Session s;
    const int id = s.prompt();
    s.push(kSpawnStart);
    s.push(subagentRow("tool_call", "running"));
    s.push(kSpawnDone);
    // Its command reaches the client only to ask, then gets one bare update.
    s.push(R"({"sessionUpdate":"tool_call","toolCallId":"sub-sh","title":"powershell whoami","name":"powershell","kind":"other","status":"pending","rawInput":{"command":"whoami"},)" + kCallMeta + "}");
    QSignalSpy asked(&s.conn, &AcpConnection::permissionRequested);
    s.channel->push(askPermission(3, "sub-sh"));
    QCOMPARE(asked.size(), 1);
    s.conn.respondToPermission(asked.first().first().value<AcpProtocol::AcpPermissionRequest>().requestId,
                               QStringLiteral("selected"), QStringLiteral("allow_once"));
    s.push(R"({"sessionUpdate":"tool_call_update","toolCallId":"sub-sh","status":"in_progress"})");
    QCOMPARE(s.call("sub-sh").status, QStringLiteral("in_progress"));
    s.push(subagentRow("tool_call_update", "resultReady", kReady));
    QCOMPARE(s.call("sub-sh").status, QStringLiteral("completed"));
    s.endPrompt(id);
    QTRY_VERIFY(!s.model->isProcessing());
}

void TestAcpMuse::subagent_permissionOutlivesTheTurn()
{
    Session s;
    const int id = s.prompt();
    s.push(kSpawnStart);
    s.push(subagentRow("tool_call", "running"));
    s.push(kSpawnDone);
    s.push(R"({"sessionUpdate":"tool_call","toolCallId":"sub-sh","title":"powershell whoami","name":"powershell","kind":"other","status":"pending","rawInput":{"command":"whoami"},)" + kCallMeta + "}");
    QSignalSpy asked(&s.conn, &AcpConnection::permissionRequested);
    s.channel->push(askPermission(3, "sub-sh"));
    s.endPrompt(id);
    QVERIFY(s.conn.hasPendingPermissions());
    QVERIFY(s.answerTo(3).isEmpty());
    s.conn.respondToPermission(asked.first().first().value<AcpProtocol::AcpPermissionRequest>().requestId,
                               QStringLiteral("selected"), QStringLiteral("allow_once"));
    QVERIFY(!s.answerTo(3).isEmpty());
    s.push(R"({"sessionUpdate":"tool_call_update","toolCallId":"sub-sh","status":"in_progress"})");
    s.push(subagentRow("tool_call_update", "resultReady", kReady));
    QTRY_VERIFY(!s.model->isProcessing());
    QCOMPARE(s.call("sub-sh").status, QStringLiteral("completed"));

    // A cancelled turn still answers them.
    const int second = s.prompt();
    s.push(R"({"sessionUpdate":"tool_call","toolCallId":"sh","title":"powershell dir","name":"powershell","kind":"other","status":"pending","rawInput":{"command":"dir"},)" + kCallMeta + "}");
    s.channel->push(askPermission(4, "sh"));
    s.conn.cancelPrompt();
    QVERIFY(!s.conn.hasPendingPermissions());
    s.endPrompt(second, "cancelled");
}

void TestAcpMuse::workflow_isOneCardWithItsAgentsInside()
{
    const QByteArray run = "workflow-run-model-tool-call_77";
    const auto row = [&run](const char *kind, const char *status, const QByteArray &children, const QByteArray &text) {
        return QByteArrayLiteral(R"({"sessionUpdate":")") + kind
            + R"(","toolCallId":"wf-row","title":"Workflow Echo","kind":"other","status":")" + status
            + R"(","content":[{"type":"content","content":{"type":"text","text":")" + text
            + R"("}}],"_meta":{"dev.muse":{"workflow":{"workflowRunId":")" + run
            + R"(","entryId":"Echo","children":[)" + children + "]}}}}";
    };
    const auto child = [&run](const char *kind, const char *status, const QByteArray &extra) {
        return QByteArrayLiteral(R"({"sessionUpdate":")") + kind
            + R"(","toolCallId":"wf-child","title":"main/workflow-agent/1","kind":"other","status":"in_progress","content":[],"_meta":{"dev.muse":{"subagent":{"subagentId":"ch1","agentPath":"main/workflow-agent/1","depth":1,"role":"workflow-agent","objective":"Run echo.","controlStatus":")"
            + status + R"(","workflowRunId":")" + run + "\"" + extra + "}}}}";
    };
    Session s;
    const int id = s.prompt();
    s.push(R"({"sessionUpdate":"tool_call","toolCallId":"wf","title":"workflow","name":"workflow","kind":"other","status":"in_progress","rawInput":{"name":"Echo","script":"x"},"_meta":{"dev.muse":{"providerToolCallId":"call_77"}}})");
    s.push(R"({"sessionUpdate":"tool_call_update","toolCallId":"wf","status":"completed","rawOutput":"{\"status\":\"launched\",\"workflowRunId\":\"workflow-run-model-tool-call_77\"}","_meta":{"dev.muse":{"providerToolCallId":"call_77"}}})");
    s.push(row("tool_call", "in_progress", {}, "Workflow: Echo"));
    s.push(row("tool_call_update", "in_progress", R"({"childId":"ch1","attempt":1,"status":"scheduled","label":"echo-from-sub"})", "echo-from-sub: scheduled"));
    s.push(child("tool_call", "accepted", {}));
    s.push(child("tool_call_update", "running", {}));
    s.push(row("tool_call_update", "in_progress", R"({"childId":"ch1","attempt":1,"status":"started","label":"echo-from-sub"})", "echo-from-sub: started"));

    QCOMPARE(s.model->toolCalls().size(), 2);
    QCOMPARE(s.call("wf").title, QStringLiteral("Workflow: Echo"));
    QCOMPARE(s.call("wf").status, QStringLiteral("in_progress"));
    QCOMPARE(textOf(s.call("wf")), QStringLiteral("- echo-from-sub: running"));
    QCOMPARE(s.call("wf-child").parentToolCallId, QStringLiteral("wf"));
    QCOMPARE(s.call("wf-child").rawInput.value(QStringLiteral("description")).toString(), QStringLiteral("echo-from-sub"));
    QCOMPARE(s.conn.backgroundTaskCount(), 1); // the workflow, not its agents too

    s.push(child("tool_call_update", "resultReady", kReady));
    s.push(row("tool_call_update", "completed", R"({"childId":"ch1","attempt":1,"status":"terminal","label":"echo-from-sub","terminal":"completed"})",
               "<workflow-launch-reconciled>{}"));
    QCOMPARE(s.call("wf-child").status, QStringLiteral("completed"));
    QCOMPARE(s.call("wf").status, QStringLiteral("completed"));
    QCOMPARE(textOf(s.call("wf")), QStringLiteral("- echo-from-sub: completed"));
    QVERIFY(s.model->isProcessing());
    QVERIFY(!s.call("wf").backgroundRunning); // over now, not at the turn's end
    QCOMPARE(s.conn.backgroundTaskCount(), 0);
    s.endPrompt(id);
    QTRY_VERIFY(!s.model->isProcessing());
}

void TestAcpMuse::backgroundCommand_countsAsBackgroundWork()
{
    Session s;
    QSignalSpy idle(&s.conn, &AcpConnection::backgroundIdle);
    const int id = s.prompt();
    s.push(kShellStart);
    s.push(kShellBackground);
    s.say("Started.");
    s.endPrompt(id);
    QTRY_VERIFY(!s.model->isProcessing());
    QVERIFY(s.call("sh-1").backgroundRunning);
    QCOMPARE(s.call("sh-1").status, QStringLiteral("in_progress"));
    QVERIFY(s.conn.hasPendingBackgroundWork());

    s.push(kShellDone);
    QVERIFY(!s.model->isProcessing()); // its end is no turn
    QCOMPARE(s.call("sh-1").status, QStringLiteral("completed"));
    QVERIFY(!s.call("sh-1").backgroundRunning);
    QVERIFY(s.conn.hasPendingBackgroundWork()); // muse wakes the model now
    s.say("It finished.");
    QVERIFY(s.model->isProcessing());
    QTRY_VERIFY(!s.model->isProcessing());
    QVERIFY(!s.conn.hasPendingBackgroundWork());
    QCOMPARE(idle.size(), 0); // the wake-up turn settled it
}

void TestAcpMuse::wakeUpTurn_waitsForTheModelAfterATool()
{
    // No session/prompt answer ends such a turn: it must not look over while
    // the model thinks about a tool's result (a goal would be judged then).
    Session s;
    s.conn.setNextStepDelayMsForTest(400);
    QSignalSpy ended(&s.conn, &AcpConnection::promptEnded);
    const QByteArray start = R"({"sessionUpdate":"tool_call","toolCallId":"rd","title":"read_file a.txt","name":"read_file","kind":"read","status":"in_progress","rawInput":{"path":"a.txt"},)" + kCallMeta + "}";
    const QByteArray done = R"({"sessionUpdate":"tool_call_update","toolCallId":"rd","status":"completed","content":[],)" + kCallMeta + "}";
    s.push(start);
    s.push(done);
    QTest::qWait(150);
    QCOMPARE(ended.count(), 0);
    s.say("The answer.");
    QTRY_COMPARE_WITH_TIMEOUT(ended.count(), 1, 300); // text ends it after the usual pause

    s.push(start);
    s.push(done);
    QTRY_COMPARE_WITH_TIMEOUT(ended.count(), 2, 3000); // a model that never goes on does not hold it for good

    s.conn.setNextStepDelayMsForTest(60000);
    s.push(start);
    s.push(done);
    s.conn.cancelPrompt();
    QTRY_COMPARE_WITH_TIMEOUT(ended.count(), 3, 3000);
}

void TestAcpMuse::monitorAndCron_areScheduledJobs()
{
    Session s;
    const int id = s.prompt();
    s.push(R"({"sessionUpdate":"tool_call","toolCallId":"mo","title":"monitor tick","name":"monitor","kind":"other","status":"in_progress","rawInput":{"description":"tick","command":"tick.ps1","timeout_ms":15000},)" + kCallMeta + "}");
    s.push(R"({"sessionUpdate":"tool_call_update","toolCallId":"mo","status":"in_progress","rawOutput":"{\"work_id\":\"work.v1.monitor.x\",\"timeout_ms\":15000,\"persistent\":false,\"message\":\"Monitor started\"}",)" + kCallMeta + "}");
    QCOMPARE(s.call("mo").status, QStringLiteral("completed"));
    QCOMPARE(textOf(s.call("mo")), QStringLiteral("Monitor started"));
    QCOMPARE(s.conn.scheduledJobs().size(), 1);
    QCOMPARE(s.conn.scheduledJobs().first().kind, AcpProtocol::AcpScheduledJob::Kind::Monitor);
    QCOMPARE(s.conn.scheduledJobs().first().command, QStringLiteral("tick.ps1"));
    // Later frames of the same call neither reopen nor repeat it.
    s.push(R"({"sessionUpdate":"tool_call_update","toolCallId":"mo","status":"in_progress",)" + kCallMeta + "}");
    QCOMPARE(s.call("mo").status, QStringLiteral("completed"));
    s.endPrompt(id);
    QTRY_VERIFY(!s.model->isProcessing());
    s.push(R"({"sessionUpdate":"tool_call_update","toolCallId":"mo","status":"completed","rawOutput":"{\"work_id\":\"work.v1.monitor.x\"}",)" + kCallMeta + "}");
    QCOMPARE(s.conn.scheduledJobs().size(), 0);

    s.prompt();
    s.push(R"({"sessionUpdate":"tool_call","toolCallId":"cc","title":"cron_create","name":"cron_create","kind":"other","status":"in_progress","rawInput":{"cron":"27 3 28 12 *","prompt":"say hi","recurring":false},)" + kCallMeta + "}");
    QCOMPARE(s.call("cc").title, QStringLiteral("cron_create 27 3 28 12 * say hi"));
    s.push(R"j({"sessionUpdate":"tool_call_update","toolCallId":"cc","status":"completed","rawOutput":"Scheduled 84d751df (27 3 28 12 *, once)",)j" + kCallMeta + "}");
    QCOMPARE(s.conn.scheduledJobs().size(), 1);
    QCOMPARE(s.conn.scheduledJobs().first().id, QStringLiteral("84d751df"));
    QVERIFY(!s.conn.scheduledJobs().first().recurring);
    s.push(R"({"sessionUpdate":"tool_call","toolCallId":"cd","title":"cron_delete","name":"cron_delete","kind":"other","status":"in_progress","rawInput":{"id":"84d751df"},)" + kCallMeta + "}");
    s.push(R"({"sessionUpdate":"tool_call_update","toolCallId":"cd","status":"completed","rawOutput":"Removed scheduled job 84d751df.",)" + kCallMeta + "}");
    QCOMPARE(s.conn.scheduledJobs().size(), 0);
}

void TestAcpMuse::unknownItems_readWellOrAreDropped()
{
    Session s;
    s.prompt();
    const auto item = [](const QByteArray &id, const QByteArray &kind) {
        return R"({"sessionUpdate":"tool_call","toolCallId":")" + id + R"(","title":")" + kind
            + R"(","kind":"other","status":"completed","_meta":{"dev.muse":{"unknownItemKind":")" + kind + R"("}}})";
    };
    s.push(item("a", "backgroundTerminalCompletion"));
    s.push(item("b", "subagentResult"));
    QVERIFY(s.model->toolCalls().isEmpty());
    s.push(item("c", "scheduledFire"));
    s.push(item("d", "someNewThing"));
    QCOMPARE(s.call("c").title, QStringLiteral("Scheduled task"));
    QCOMPARE(s.call("d").title, QStringLiteral("Some new thing"));

    s.push(R"({"sessionUpdate":"tool_call","toolCallId":"cp","title":"Context compacted","kind":"other","status":"in_progress","_meta":{"dev.muse":{"compaction":{"trigger":"manual"}}}})");
    QCOMPARE(s.call("cp").title, QStringLiteral("Compacting context"));
    s.push(R"({"sessionUpdate":"tool_call_update","toolCallId":"cp","title":"Context compacted","status":"completed","_meta":{"dev.muse":{"compaction":{"outcome":"compacted"}}}})");
    QCOMPARE(s.call("cp").title, QStringLiteral("Context compacted"));
}

void TestAcpMuse::neverCatchesUp()
{
    // muse streams its wake-up turns: a session/load would only repeat them.
    Session s;
    const int id = s.prompt();
    s.push(R"({"sessionUpdate":"tool_call","toolCallId":"x","title":"tool","name":"tool","kind":"other","status":"in_progress","rawInput":{},)" + kCallMeta + "}");
    s.endPrompt(id);
    QTRY_VERIFY(!s.model->isProcessing());
    QTest::qWait(60);
    QVERIFY(!s.conn.catchUpArmed());
    QVERIFY(s.requests("session/list").isEmpty());
    QCOMPARE(s.call("x").status, QStringLiteral("completed")); // never left spinning
    QVERIFY(!s.call("x").backgroundRunning);
}

void TestAcpMuse::signInLink_isShownOnlyWhileSigningIn()
{
    Session s;
    AcpSessionView view(s.model.get(), &s.conn, nullptr);
    QSignalSpy link(&s.conn, &AcpConnection::signInLinkReceived);
    const auto elicit = [&s](int id, const QByteArray &url) {
        s.channel->push(R"({"jsonrpc":"2.0","id":)" + QByteArray::number(id)
                        + R"(,"method":"elicitation/create","params":{"mode":"url","elicitationId":"e","url":")" + url
                        + R"(","requestId":3,"message":"Open the link to log in to Muse, and enter the code ABCD-EFGH there."}})");
    };
    elicit(1, "https://auth.example/device/?code=ABCD-EFGH");
    QCOMPARE(link.size(), 0); // nobody is signing in
    QCOMPARE(s.answerTo(1).value(QStringLiteral("error")).toObject().value(QStringLiteral("code")).toInt(), -32601);

    const auto disarm = qScopeGuard([]() { QDesktopServices::unsetUrlHandler(QStringLiteral("https")); });
    QDesktopServices::setUrlHandler(QStringLiteral("https"), this, "takeUrl");
    s.conn.authenticate(QStringLiteral("muse-login"));
    elicit(2, "file:///c:/windows/system32/calc.exe");
    QCOMPARE(link.size(), 0);
    QVERIFY(s.answerTo(2).contains(QStringLiteral("error")));
    elicit(3, "https://auth.example/device/?code=ABCD-EFGH");
    QCOMPARE(link.size(), 1);
    QCOMPARE(m_opened, QList<QUrl>{QUrl(QStringLiteral("https://auth.example/device/?code=ABCD-EFGH"))});
    QCOMPARE(s.answerTo(3).value(QStringLiteral("result")).toObject().value(QStringLiteral("action")).toString(),
             QStringLiteral("accept"));
    bool shown = false;
    for (const QLabel *label : view.findChildren<QLabel *>())
        shown = shown || label->text().contains(QStringLiteral("ABCD-EFGH"));
    QVERIFY(shown);

    QCOMPARE(AcpErrorClassifier::classify(QStringLiteral("log in to Muse before opening a session")),
             AcpErrorClassifier::AcpErrorKind::AuthRequired);
}

// ---------- With a process --------------------------------------------------

QString TestAcpMuse::fakeMuse(const QTemporaryDir &dir) const
{
#ifdef Q_OS_WIN
    const QString path = dir.filePath(QStringLiteral("muse.cmd"));
    const QByteArray script = "@echo off\r\n\"" + QCoreApplication::applicationFilePath().toLocal8Bit() + "\" "
        + kFakeFlag + " %*\r\n";
#else
    const QString path = dir.filePath(QStringLiteral("muse"));
    const QByteArray script =
        "#!/bin/sh\nexec \"" + QCoreApplication::applicationFilePath().toLocal8Bit() + "\" " + kFakeFlag + " \"$@\"\n";
#endif
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly) || f.write(script) < 0)
        return {};
    f.close();
    f.setPermissions(f.permissions() | QFileDevice::ExeOwner);
    return path;
}

namespace {
// The process holds its working directory (the test's temporary one).
void stopAndWait(AcpConnection &conn)
{
    QSignalSpy exited(&conn, &AcpConnection::agentExited);
    conn.stopAgent();
    if (exited.isEmpty())
        exited.wait(10000);
}

QStringList linesOf(const QString &path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()).split(QLatin1Char('\n'), Qt::SkipEmptyParts)
                                       : QStringList();
}

QJsonValue effortOf(const QList<AcpProtocol::AcpConfigOption> &options)
{
    for (const auto &o : options) {
        if (o.id == AcpMuse::kEffortOptionId)
            return o.currentValue;
    }
    return {};
}
} // namespace

void TestAcpMuse::process_startsWithWhatMuseNeeds()
{
    QTemporaryDir dir;
    const QString log = dir.filePath(QStringLiteral("log.txt"));
    AcpAgentDefinition def = museDefinition(fakeMuse(dir));
    def.env.insert(QStringLiteral("FAKE_LOG"), log);
    AcpConnection conn;
    const auto stop = qScopeGuard([&conn]() { stopAndWait(conn); });
    QSignalSpy ready(&conn, &AcpConnection::initialized);
    conn.spawn(def, dir.path());
    QVERIFY(ready.wait(15000));
    const QStringList lines = linesOf(log);
    QVERIFY(lines.contains(QStringLiteral("env on")));
    QCOMPARE(lines.first(), QStringLiteral("start --fake-muse acp --trust-workspace"));
    QCOMPARE(conn.definition().args, def.args); // what the user configured is not rewritten
    QCOMPARE(effortOf(ready.first().at(6).value<QList<AcpProtocol::AcpConfigOption>>()).toString(),
             QStringLiteral("default"));
}

void TestAcpMuse::process_effortChangeRestartsAndResumes()
{
    QTemporaryDir dir;
    const QString log = dir.filePath(QStringLiteral("log.txt"));
    AcpAgentDefinition def = museDefinition(fakeMuse(dir));
    def.env.insert(QStringLiteral("FAKE_LOG"), log);
    const auto reset = qScopeGuard([]() { AcpConnection::setStartEffortProvider({}); });
    AcpConnection::setStartEffortProvider([](const QString &) { return QStringLiteral("high"); });

    AcpConnection conn;
    const auto stop = qScopeGuard([&conn]() { stopAndWait(conn); });
    QSignalSpy ready(&conn, &AcpConnection::initialized);
    QSignalSpy exited(&conn, &AcpConnection::agentExited);
    QSignalSpy ended(&conn, &AcpConnection::promptEnded);
    QSignalSpy options(&conn, &AcpConnection::configOptionsUpdated);
    conn.spawn(def, dir.path());
    QVERIFY(ready.wait(15000));
    QVERIFY(linesOf(log).first().contains(QStringLiteral("high"))); // the saved one, from the start

    conn.sendPrompt(QStringLiteral("one"), {});
    QVERIFY(ended.wait(10000));
    conn.setConfigOption(AcpMuse::kEffortOptionId, QStringLiteral("low"));
    QVERIFY(options.wait(1000));
    QCOMPARE(effortOf(options.last().first().value<QList<AcpProtocol::AcpConfigOption>>()).toString(), QStringLiteral("low"));
    QCOMPARE(linesOf(log).filter(QStringLiteral("start ")).size(), 1); // nothing restarts before it is needed

    // A model set right before the prompt still reaches the old process first;
    // one set while it restarts reaches the new one.
    conn.setConfigOption(QStringLiteral("model"), QStringLiteral("m-before"));
    conn.sendPrompt(QStringLiteral("two"), {});
    conn.sendPrompt(QStringLiteral("three"), {});
    conn.setConfigOption(QStringLiteral("model"), QStringLiteral("m-after"));
    QTRY_VERIFY_WITH_TIMEOUT(linesOf(log).contains(QStringLiteral("prompt three")), 20000);
    QTRY_VERIFY(ended.count() >= 2);

    QStringList lines = linesOf(log);
    lines.removeAll(QStringLiteral("env on"));
    QCOMPARE(lines.size(), 10);
    QVERIFY(lines.at(4).startsWith(QLatin1String("exit")));
    QCOMPARE(lines.at(3), QStringLiteral("set m-before"));
    QVERIFY(lines.at(5).startsWith(QLatin1String("start ")));
    QVERIFY(lines.at(5).contains(QStringLiteral("low")));
    QCOMPARE(lines.mid(6), (QStringList{QStringLiteral("resume s1"), QStringLiteral("set m-after"),
                                        QStringLiteral("prompt two"), QStringLiteral("prompt three")}));
    QCOMPARE(exited.count(), 0); // not an exit the user hears about
    QCOMPARE(ready.count(), 1);  // nor a new session to the view
    QVERIFY(conn.isSessionReady());
}

void TestAcpMuse::process_refusedEffortStartsWithout()
{
    QTemporaryDir dir;
    const QString log = dir.filePath(QStringLiteral("log.txt"));
    AcpAgentDefinition def = museDefinition(fakeMuse(dir));
    def.env.insert(QStringLiteral("FAKE_LOG"), log);
    def.env.insert(QStringLiteral("FAKE_REFUSE_EFFORT"), QStringLiteral("1"));
    const auto reset = qScopeGuard([]() { AcpConnection::setStartEffortProvider({}); });
    AcpConnection::setStartEffortProvider([](const QString &) { return QStringLiteral("high"); });
    AcpConnection conn;
    const auto stop = qScopeGuard([&conn]() { stopAndWait(conn); });
    QSignalSpy ready(&conn, &AcpConnection::initialized);
    QSignalSpy exited(&conn, &AcpConnection::agentExited);
    conn.spawn(def, dir.path());
    QVERIFY(ready.wait(20000));
    QCOMPARE(exited.count(), 0);
    QCOMPARE(linesOf(log).filter(QStringLiteral("start ")).size(), 2);
    QVERIFY(effortOf(ready.first().at(6).value<QList<AcpProtocol::AcpConfigOption>>()).isNull()); // not offered
}

void TestAcpMuse::live_worksByDefault()
{
    const QString command = qEnvironmentVariable("NOTEPADAI_MUSE");
    if (command.isEmpty())
        QSKIP("set NOTEPADAI_MUSE=muse to run against a signed-in Muse Code (uses its account)");
    QTemporaryDir dir;
    const auto reset = qScopeGuard([]() { AcpConnection::setStartEffortProvider({}); });
    AcpConnection::setStartEffortProvider([](const QString &) { return QStringLiteral("low"); });
    AcpConnection conn;
    AcpSessionModel model(QStringLiteral("live"), QStringLiteral("p"), dir.path());
    connect(&conn, &AcpConnection::toolCallReceived, &model, &AcpSessionModel::onToolCallReceived);
    connect(&conn, &AcpConnection::toolCallUpdated, &model, &AcpSessionModel::onToolCallUpdated);
    connect(&conn, &AcpConnection::asyncTasksChanged, &model, &AcpSessionModel::onAsyncTasksChanged);
    connect(&conn, &AcpConnection::promptStarted, &model, &AcpSessionModel::onPromptStarted);
    connect(&conn, &AcpConnection::promptEnded, &model, &AcpSessionModel::onPromptEnded);
    const auto stop = qScopeGuard([&conn]() { stopAndWait(conn); });
    const auto dump = qScopeGuard([&conn]() {
        if (QTest::currentTestFailed())
            qInfo().noquote() << conn.debugLog().mid(qMax<qsizetype>(0, conn.debugLog().size() - 40)).join(QLatin1Char('\n'));
    });
    QSignalSpy ready(&conn, &AcpConnection::initialized);
    QSignalSpy ended(&conn, &AcpConnection::promptEnded);
    conn.spawn(museDefinition(command), dir.path());
    QVERIFY(ready.wait(30000));
    QCOMPARE(effortOf(ready.first().at(6).value<QList<AcpProtocol::AcpConfigOption>>()).toString(), QStringLiteral("low"));

    conn.sendPrompt(QStringLiteral("Spawn one subagent whose task is: reply with the word pong, using no tools. "
                                   "Wait for its result, then remember the word KIWI and reply done."), {});
    QVERIFY(ended.wait(120000));
    int agents = 0;
    for (const auto &tc : model.toolCalls()) {
        QVERIFY2(AcpProtocol::toolCallStatusIsTerminal(tc.status), qPrintable(tc.title + QLatin1Char(' ') + tc.status));
        QVERIFY(!tc.backgroundRunning);
        agents += tc.name == QLatin1String("Agent") ? 1 : 0;
    }
    QCOMPARE(agents, 1);

    // The effort change restarts the process; the conversation goes on.
    QString reply;
    connect(&conn, &AcpConnection::messageChunk, this, [&reply](const QString &chunk) { reply += chunk; });
    conn.setConfigOption(AcpMuse::kEffortOptionId, QStringLiteral("minimal"));
    QTRY_VERIFY_WITH_TIMEOUT(!conn.agentWorkPending(), 20000);
    ended.clear();
    conn.sendPrompt(QStringLiteral("Which word did I ask you to remember? Reply with only that word."), {});
    QVERIFY(ended.wait(120000));
    QVERIFY2(reply.contains(QStringLiteral("KIWI")), qPrintable(reply));
    const QStringList starts = conn.debugLog().filter(QStringLiteral("process: started"));
    QCOMPARE(starts.size(), 2);
}

int main(int argc, char *argv[])
{
    for (int i = 1; i < argc; ++i) {
        if (qstrcmp(argv[i], kFakeFlag) == 0) {
            QCoreApplication app(argc, argv);
            return runFakeMuse(app.arguments().mid(1));
        }
    }
    QApplication app(argc, argv);
    TestAcpMuse test;
    return QTest::qExec(&test, argc, argv);
}

#include "test_acp_muse.moc"
