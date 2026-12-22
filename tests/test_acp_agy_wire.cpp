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
#include <QComboBox>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QPushButton>
#include <QTemporaryDir>
#include <QTextBrowser>
#include <QToolButton>

#include <memory>
#include <optional>

#include "AcpBackgroundTasksStrip.h"
#include "AcpCatchUp.h"
#include "AcpConnection.h"
#include "AcpPermissionPrompt.h"
#include "AcpPlanWidget.h"
#include "AcpProtocol.h"
#include "AcpSessionModel.h"
#include "AcpSessionView.h"
#include "AcpToolCallCard.h"
#include "IAcpProcessChannel.h"

// Antigravity CLI (`agy acp`, 1.5.9 - 1.5.28) wire, replayed through AcpConnection into
// AcpSessionModel. Frames are the captured ones with the workspace path
// shortened to D:\w; agy sends `locations` / diff paths as "/D:/w/..." once a
// call completes, PascalCase rawInput keys, and both `name` and `title`.

namespace {

class RecordingChannel : public IAcpProcessChannel
{
public:
    QByteArray written;
    // Outlive the connection (it deletes this channel): what its destructor wrote.
    QByteArray *sink = nullptr;
    bool *shutDown = nullptr;
    explicit RecordingChannel(QObject *parent = nullptr) : IAcpProcessChannel(parent) {}
    void start() override { m_running = true; }
    void write(const QByteArray &bytes) override
    {
        written.append(bytes);
        if (sink)
            sink->append(bytes);
    }
    void kill() override { m_running = false; }
    void shutdown() override
    {
        if (shutDown)
            *shutDown = true;
        m_running = false;
    }
    bool isRunning() const override { return m_running; }
    void pushStdout(const QByteArray &chunk) { emit readyReadStdout(chunk); }
    void emitStarted() { emit started(); } // the connection sends initialize

private:
    bool m_running = false;
};

QByteArray update(const char *json)
{
    return QByteArrayLiteral(R"({"jsonrpc":"2.0","method":"session/update","params":{"sessionId":"s1","update":)")
        + QByteArray(json) + QByteArrayLiteral("}}\n");
}

// read_file: in_progress with a Windows path, completed with "/D:/..." paths.
const char *kReadStart = R"({"sessionUpdate":"tool_call","toolCallId":"call_read","name":"read_file","args":{"Path":"D:\\w\\a.txt"},"status":"in_progress","kind":"read","title":"File a.txt","locations":[{"path":"D:\\w\\a.txt"}],"rawInput":{"Path":"D:\\w\\a.txt"}})";
const char *kReadDone = R"({"sessionUpdate":"tool_call_update","toolCallId":"call_read","name":"read_file","args":{"Path":"D:\\w\\a.txt"},"status":"completed","kind":"read","title":"File /D:/w/a.txt","locations":[{"path":"/D:/w/a.txt"}],"rawInput":{"Path":"D:\\w\\a.txt"}})";

const char *kEditStart = R"({"sessionUpdate":"tool_call","toolCallId":"call_edit","name":"edit_file","args":{"Path":"D:\\w\\a.txt","Replacement":"line 2","Target":"line two"},"status":"in_progress","kind":"edit","title":"File a.txt","locations":[{"path":"D:\\w\\a.txt"}],"rawInput":{"Path":"D:\\w\\a.txt","Replacement":"line 2","Target":"line two"}})";
const char *kEditDone = R"({"sessionUpdate":"tool_call_update","toolCallId":"call_edit","name":"edit_file","args":{"Path":"D:\\w\\a.txt","Replacement":"line 2","Target":"line two"},"status":"completed","kind":"edit","title":"File /D:/w/a.txt","locations":[{"path":"/D:/w/a.txt"}],"rawInput":{"Path":"D:\\w\\a.txt","Replacement":"line 2","Target":"line two"},"rawOutput":{},"content":[{"type":"diff","path":"/D:/w/a.txt","newText":"line one\nline 2\n","oldText":"line one\nline two\n"}]})";

const char *kWriteDone = R"({"sessionUpdate":"tool_call_update","toolCallId":"call_write","name":"write_file","args":{"Content":"# Tasks\n","Overwrite":true,"Path":"C:\\b\\task.md"},"status":"completed","kind":"edit","title":"File /C:/b/task.md","locations":[{"path":"/C:/b/task.md"}],"rawInput":{"Content":"# Tasks\n","Overwrite":true,"Path":"C:\\b\\task.md"},"rawOutput":{},"content":[{"type":"diff","path":"/C:/b/task.md","newText":"# Tasks\n"}]})";

const char *kEchoDone = R"({"sessionUpdate":"tool_call_update","toolCallId":"call_echo","name":"run_command","args":{"CommandLine":"echo hello","WaitMsBeforeAsync":5000,"toolSummary":"Echo hello command"},"status":"completed","kind":"execute","title":"echo hello","rawInput":{"CommandLine":"echo hello","WaitMsBeforeAsync":5000,"toolSummary":"Echo hello command"},"rawOutput":{"output":"Command exited with code 0.\n\nCommand output:\nhello\r\n","exit_code":0},"content":[{"type":"content","content":{"type":"text","text":"Command exited with code 0.\n\nCommand output:\nhello\r\n"}}]})";

const char *kSubagent = R"({"sessionUpdate":"tool_call","toolCallId":"call_sub","name":"invoke_subagent","args":{"Prompt":"Count the lines in a.txt and report back.","Role":"Line Counter","TypeName":"research"},"status":"in_progress","kind":"other","title":"Run invoke_subagent","rawInput":{"Prompt":"Count the lines in a.txt and report back.","Role":"Line Counter","TypeName":"research"}})";

// run_command past WaitMsBeforeAsync: agy ends the turn with the call still
// in_progress and sends its completion only when the next prompt starts.
const char *kPingStart = R"({"sessionUpdate":"tool_call","toolCallId":"call_ping","name":"run_command","args":{"CommandLine":"ping -n 8 127.0.0.1","WaitMsBeforeAsync":500,"toolSummary":"Background ping localhost"},"status":"in_progress","kind":"execute","title":"ping -n 8 127.0.0.1","rawInput":{"CommandLine":"ping -n 8 127.0.0.1","WaitMsBeforeAsync":500,"toolSummary":"Background ping localhost"}})";
const char *kPingDone = R"({"sessionUpdate":"tool_call_update","toolCallId":"call_ping","name":"run_command","args":{"CommandLine":"ping -n 8 127.0.0.1","WaitMsBeforeAsync":500,"toolSummary":"Background ping localhost"},"status":"completed","kind":"execute","title":"ping -n 8 127.0.0.1","rawInput":{"CommandLine":"ping -n 8 127.0.0.1","WaitMsBeforeAsync":500,"toolSummary":"Background ping localhost"},"rawOutput":{"output":"Command exited with code 0.\n","exit_code":0},"content":[{"type":"content","content":{"type":"text","text":"Command exited with code 0.\n"}}]})";

const char *kStartedText = R"({"sessionUpdate":"agent_message_chunk","content":{"type":"text","text":"Started ping in the background."}})";
const char *kPacketsText = R"j({"sessionUpdate":"agent_message_chunk","content":{"type":"text","text":"Packets: Sent = 8, Received = 8, Lost = 0 (0% loss)"}})j";
const char *kUserPrompt = R"({"sessionUpdate":"user_message_chunk","content":{"type":"text","text":"start ping in the background"}})";
// session/load replay of a finished background run, as agy 1.5.9 orders it.
const char *kPingReplayed = R"({"sessionUpdate":"tool_call","toolCallId":"call_ping","name":"run_command","status":"completed","kind":"execute","title":"ping -n 8 127.0.0.1","rawInput":{"CommandLine":"ping -n 8 127.0.0.1"},"rawOutput":{"output":"Command exited with code 0.\n","exit_code":0}})";
const char *kPingReplayedRunning = R"({"sessionUpdate":"tool_call","toolCallId":"call_ping","name":"run_command","status":"in_progress","kind":"execute","title":"ping -n 8 127.0.0.1","rawInput":{"CommandLine":"ping -n 8 127.0.0.1"}})";
const char *kOldCall = R"({"sessionUpdate":"tool_call","toolCallId":"call_old","name":"read_file","status":"completed","kind":"read","title":"File a.txt"})";

// ask_question (agy 1.5.10): the call goes `pending`, agy prints the question
// as message text and ends the turn; the user's next prompt is the answer
// (agy then moves the call in_progress -> completed and the model carries on).
const char *kAskStart = R"({"sessionUpdate":"tool_call","toolCallId":"call_ask","name":"ask_question","args":{"questions":[{"options":["red","blue"],"question":"Which colour do you prefer?"}]},"status":"in_progress","kind":"other","title":"Run ask_question","rawInput":{"questions":[{"options":["red","blue"],"question":"Which colour do you prefer?"}]}})";
const char *kAskPending = R"({"sessionUpdate":"tool_call_update","toolCallId":"call_ask","name":"ask_question","args":{"questions":[{"options":["red","blue"],"question":"Which colour do you prefer?"}]},"status":"pending","kind":"other","title":"Run ask_question","rawInput":{"questions":[{"options":["red","blue"],"question":"Which colour do you prefer?"}]}})";
const char *kAskReplayedPending = R"({"sessionUpdate":"tool_call","toolCallId":"call_ask","name":"ask_question","args":{"questions":[{"options":["red","blue"],"question":"Which colour do you prefer?"}]},"status":"pending","kind":"other","title":"Run ask_question","rawInput":{"questions":[{"options":["red","blue"],"question":"Which colour do you prefer?"}]}})";
const char *kAskText = R"({"sessionUpdate":"agent_message_chunk","content":{"type":"text","text":"\nWhich colour do you prefer?\n- [1] red\n- [2] blue\n"}})";
const char *kAskAnswering = R"({"sessionUpdate":"tool_call_update","toolCallId":"call_ask","name":"ask_question","status":"in_progress","kind":"other","title":"Run ask_question"})";
const char *kAskAnswered = R"({"sessionUpdate":"tool_call_update","toolCallId":"call_ask","name":"ask_question","status":"completed","kind":"other","title":"Run ask_question"})";
const char *kBlueText = R"({"sessionUpdate":"agent_message_chunk","content":{"type":"text","text":"Blue."}})";
const QString kAskQuestionText = QStringLiteral("\nWhich colour do you prefer?\n- [1] red\n- [2] blue\n");

// agy 1.5.28 initialize result (models, auth methods trimmed).
const char *kAgyInitialize = R"({"protocolVersion":1,"agentCapabilities":{"loadSession":true,"load_session":true,"promptCapabilities":{"image":true,"audio":true,"embeddedContext":true},"sessionCapabilities":{"resume":{},"close":{},"load":{},"list":{},"additionalDirectories":{},"fork":{}},"session_capabilities":{"resume":{},"close":{},"load":{},"list":{},"additionalDirectories":{},"fork":{}},"mcpCapabilities":{"http":true},"mcp_capabilities":{"http":true},"auth":{"logout":{}},"_meta":{"antigravity":{"tier":true,"systemPrompt":{"append":true},"autoReview":true}}},"agentInfo":{"name":"Antigravity ACP Server","version":"1.5.28"}})";

// agy 1.5.28: the session title right after the first prompt.
const char *kSessionTitle = R"({"sessionUpdate":"session_info_update","title":"Run Shell Command Echo Probe"})";

// agy 1.5.28's plan is its update_steps tool (it never sends `plan`).
const char *kStepsStart = R"({"sessionUpdate":"tool_call","toolCallId":"call_steps","name":"update_steps","args":{"steps":[{"status":"in_progress","title":"Run echo in subagent"},{"status":"pending","title":"Fetch example.com headers"},{"status":"pending","title":"Send one-line summary"}]},"status":"in_progress","kind":"other","title":"Run update_steps","rawInput":{"steps":[{"status":"in_progress","title":"Run echo in subagent"},{"status":"pending","title":"Fetch example.com headers"},{"status":"pending","title":"Send one-line summary"}]}})";
const char *kStepsDone = R"({"sessionUpdate":"tool_call_update","toolCallId":"call_steps","name":"update_steps","args":{"steps":[{"status":"in_progress","title":"Run echo in subagent"},{"status":"pending","title":"Fetch example.com headers"},{"status":"pending","title":"Send one-line summary"}]},"status":"completed","kind":"other","title":"Run update_steps","rawInput":{"steps":[{"status":"in_progress","title":"Run echo in subagent"},{"status":"pending","title":"Fetch example.com headers"},{"status":"pending","title":"Send one-line summary"}]}})";
// A later step list (a new call), its first step done.
const char *kStepsNext = R"({"sessionUpdate":"tool_call","toolCallId":"call_steps2","name":"update_steps","status":"in_progress","kind":"other","title":"Run update_steps","rawInput":{"steps":[{"status":"done","title":"Run echo in subagent"},{"status":"in_progress","title":"Fetch example.com headers"},{"status":"pending","title":"Send one-line summary"}]}})";

// agy 1.5.28: invoke_subagent reports `completed` ~40 ms after it starts, with
// no output; the subagent works on in the background and agy keeps the turn
// open until it reports. None of its own calls are streamed.
const char *kSubagentLaunched = R"({"sessionUpdate":"tool_call_update","toolCallId":"call_sub","name":"invoke_subagent","args":{"Prompt":"Count the lines in a.txt and report back.","Role":"Line Counter","TypeName":"research"},"status":"completed","kind":"other","title":"Run invoke_subagent","rawInput":{"Prompt":"Count the lines in a.txt and report back.","Role":"Line Counter","TypeName":"research"}})";

// Auto review, shaped from agy 1.5.28's types (`autoReview` on a call's
// `_meta.antigravity`; an escalated one on the permission request's `_meta`).
const char *kEditAutoApproved = R"({"sessionUpdate":"tool_call_update","toolCallId":"call_edit","status":"completed","_meta":{"antigravity":{"autoReview":{"decision":"approved","mode":"accept-edits"}}}})";
const char *kEscalatedPermission = R"({"jsonrpc":"2.0","id":41,"method":"session/request_permission","params":{"sessionId":"s1","toolCall":{"toolCallId":"call_rm","title":"rm -rf ../other","kind":"execute"},"options":[{"optionId":"allow_once","name":"Allow","kind":"allow_once"},{"optionId":"reject_once","name":"Deny","kind":"reject_once"}],"_meta":{"antigravity":{"autoReview":{"decision":"escalated","mode":"auto","trigger":{"type":"cross_project_isolation","detail":"../other"}}}}}})";
// agy 1.6.1: a command the model does not wait for (IsDaemon) and an ordinary
// one. The turn stays open for the second only, and each goes `pending` while
// its permission is asked.
const char *kDaemonStart = R"({"sessionUpdate":"tool_call","toolCallId":"call_dev","name":"run_command","status":"in_progress","kind":"execute","title":"npm run dev","rawInput":{"CommandLine":"npm run dev","IsDaemon":true,"WaitMsBeforeAsync":0,"toolSummary":"Start dev server"}})";
const char *kDaemonDone = R"({"sessionUpdate":"tool_call_update","toolCallId":"call_dev","name":"run_command","status":"completed","kind":"execute","title":"npm run dev","rawInput":{"CommandLine":"npm run dev","IsDaemon":true,"WaitMsBeforeAsync":0}})";
const char *kHangStart = R"({"sessionUpdate":"tool_call","toolCallId":"call_hang","name":"run_command","status":"in_progress","kind":"execute","title":"python remote_build.py pull-src","rawInput":{"CommandLine":"python remote_build.py pull-src","WaitMsBeforeAsync":0,"toolSummary":"Pull sources"}})";
const char *kHangKilled = R"({"sessionUpdate":"tool_call_update","toolCallId":"call_hang","name":"run_command","status":"failed","kind":"execute","title":"python remote_build.py pull-src","rawInput":{"CommandLine":"python remote_build.py pull-src","WaitMsBeforeAsync":0}})";

// An agent without agy's system-prompt addition.
const char *kPlainInitialize = R"({"protocolVersion":1,"agentCapabilities":{"loadSession":true,"sessionCapabilities":{"resume":{},"list":{}}},"agentInfo":{"name":"other","version":"1"}})";

// The session/new params a fresh connection sends after `initResult`.
QJsonObject sessionNewParams(const char *initResult, bool grillMe)
{
    AcpConnection conn;
    auto *channel = new RecordingChannel(&conn);
    conn.attachChannelForTest(channel);
    channel->start();
    if (grillMe)
        conn.setMcpServers(QJsonArray{QJsonObject{{QStringLiteral("name"), QStringLiteral("grill_me")}}});
    channel->emitStarted();
    const QJsonObject init = QJsonDocument::fromJson(channel->written.split('\n').value(0)).object();
    if (init.value(QStringLiteral("method")).toString() != QLatin1String("initialize"))
        return {};
    channel->written.clear();
    channel->pushStdout(QByteArrayLiteral(R"({"jsonrpc":"2.0","id":)")
                        + QByteArray::number(init.value(QStringLiteral("id")).toInt())
                        + QByteArrayLiteral(R"(,"result":)") + QByteArray(initResult) + "}\n");
    for (const QByteArray &line : channel->written.split('\n')) {
        const QJsonObject o = QJsonDocument::fromJson(line).object();
        if (o.value(QStringLiteral("method")).toString() == QLatin1String("session/new"))
            return o.value(QStringLiteral("params")).toObject();
    }
    return {};
}

QString agySystemPromptAppend(const QJsonObject &params)
{
    return params.value(QStringLiteral("_meta")).toObject().value(QStringLiteral("antigravity")).toObject()
        .value(QStringLiteral("systemPrompt")).toObject().value(QStringLiteral("append")).toString();
}

QJsonObject obj(const char *json)
{
    return QJsonDocument::fromJson(QByteArray(json)).object();
}

QString kindOf(const QJsonObject &u)
{
    return u.value(QStringLiteral("sessionUpdate")).toString();
}

QString textOf(const QJsonObject &u)
{
    return u.value(QStringLiteral("content")).toObject().value(QStringLiteral("text")).toString();
}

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
        conn.setSessionIdForTest(QStringLiteral("s1"));
        model = std::make_unique<AcpSessionModel>(QStringLiteral("s1"), QStringLiteral("p"), historyDir.path());
        QObject::connect(&conn, &AcpConnection::messageChunk, model.get(),
                         qOverload<const QString &, const QString &>(&AcpSessionModel::onMessageChunk));
        QObject::connect(&conn, &AcpConnection::toolCallReceived, model.get(), &AcpSessionModel::onToolCallReceived);
        QObject::connect(&conn, &AcpConnection::toolCallUpdated, model.get(), &AcpSessionModel::onToolCallUpdated);
        QObject::connect(&conn, &AcpConnection::promptStarted, model.get(), &AcpSessionModel::onPromptStarted);
        QObject::connect(&conn, &AcpConnection::promptEnded, model.get(), &AcpSessionModel::onPromptEnded);
        QObject::connect(&conn, &AcpConnection::sessionTitleChanged, model.get(),
                         &AcpSessionModel::onSessionTitleChanged);
    }

    // The agent is `agy acp` (no handshake, so no version).
    void beAntigravity()
    {
        AcpAgentDefinition agent;
        agent.id = QStringLiteral("agy");
        agent.command = QStringLiteral("agy");
        agent.args = {QStringLiteral("acp")};
        conn.setDefinitionForTest(agent);
    }

    // initialize + session/new against an agy of this version.
    void handshake(const QString &version)
    {
        channel->written.clear();
        m_readLines = 0;
        channel->emitStarted();
        QJsonObject init = obj(kAgyInitialize);
        init.insert(QStringLiteral("agentInfo"),
                    QJsonObject{{QStringLiteral("name"), QStringLiteral("Antigravity ACP Server")},
                                {QStringLiteral("version"), version}});
        answer(takeRequest("initialize"), init);
        answer(takeRequest("session/new"), {{QStringLiteral("sessionId"), QStringLiteral("s1")}});
    }

    QString promptTextOf(const QJsonObject &request) const
    {
        return request.value(QStringLiteral("params")).toObject().value(QStringLiteral("prompt")).toArray()
            .first().toObject().value(QStringLiteral("text")).toString();
    }

    QStringList systemTexts() const
    {
        QStringList out;
        for (const auto &m : model->messages()) {
            if (m.role == QLatin1String("system") && !m.content.isEmpty())
                out << m.content.first().text;
        }
        return out;
    }

    int prompt(const QString &text)
    {
        channel->written.clear();
        m_readLines = 0;
        conn.sendPrompt(text, {});
        return QJsonDocument::fromJson(channel->written.trimmed()).object().value(QStringLiteral("id")).toInt();
    }

    void endPrompt(int id, const char *stopReason = "end_turn")
    {
        channel->pushStdout(QStringLiteral(R"({"jsonrpc":"2.0","result":{"stopReason":"%1","usage":{"inputTokens":18216,"outputTokens":208,"totalTokens":32194}},"id":%2})")
                                .arg(QLatin1String(stopReason)).arg(id).toUtf8() + '\n');
    }

    void push(const char *updateJson) { channel->pushStdout(update(updateJson)); }

    // Agent that can be caught up with (agy advertises both).
    void enableCatchUp()
    {
        AcpProtocol::AcpCapabilities caps;
        caps.sessionLoad = true;
        caps.sessionList = true;
        conn.setCapabilitiesForTest(caps);
        conn.setCatchUpTimingForTest(10, 150);
    }

    // The next request with `method` written after the last one taken.
    QJsonObject takeRequest(const char *method)
    {
        const QList<QByteArray> lines = channel->written.split('\n');
        for (qsizetype i = m_readLines; i < lines.size(); ++i) {
            const QJsonObject o = QJsonDocument::fromJson(lines.at(i)).object();
            if (o.value(QStringLiteral("method")).toString() == QLatin1String(method)) {
                m_readLines = i + 1;
                return o;
            }
        }
        return {};
    }

    // takeRequest, waiting up to 2 s for it to be written.
    QJsonObject waitRequest(const char *method)
    {
        for (int i = 0; i < 400; ++i) {
            const QJsonObject r = takeRequest(method);
            if (!r.isEmpty())
                return r;
            QTest::qWait(5);
        }
        return {};
    }

    void answer(const QJsonObject &request, const QJsonObject &result)
    {
        channel->pushStdout(QJsonDocument(QJsonObject{{QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                                                      {QStringLiteral("id"), request.value(QStringLiteral("id"))},
                                                      {QStringLiteral("result"), result}})
                                .toJson(QJsonDocument::Compact)
                            + '\n');
    }

    QJsonObject listResult(const QString &updatedAt) const
    {
        return {{QStringLiteral("sessions"),
                 QJsonArray{QJsonObject{{QStringLiteral("sessionId"), QStringLiteral("other")},
                                        {QStringLiteral("updatedAt"), QStringLiteral("2026-11-15T20:06:32Z")}},
                            QJsonObject{{QStringLiteral("sessionId"), QStringLiteral("s1")},
                                        {QStringLiteral("updatedAt"), updatedAt}}}}};
    }

    QStringList assistantTexts() const
    {
        QStringList out;
        for (const auto &m : model->messages()) {
            if (m.role == QLatin1String("assistant") && !m.content.isEmpty())
                out << m.content.first().text;
        }
        return out;
    }

    qsizetype m_readLines = 0;

    AcpProtocol::AcpToolCall call(const char *id) const
    {
        return model->toolCalls().value(QString::fromLatin1(id));
    }
};

QString diffPath(const AcpProtocol::AcpToolCall &tc)
{
    for (const auto &v : tc.content) {
        const QJsonObject o = v.toObject();
        if (o.value(QStringLiteral("type")).toString() == QLatin1String("diff"))
            return o.value(QStringLiteral("path")).toString();
    }
    return {};
}

} // namespace

class TestAcpAgyWire : public QObject
{
    Q_OBJECT

private slots:
    void toolCards_titledByWhatTheyDid();
    void windowsDrivePaths_loseTheLeadingSlash();
    void invokeSubagent_isAnAgentCard();
    void commandLeftRunningAtTurnEnd_showsAsBackground_untilItsCompletionArrives();
    void cancelledTurn_doesNotMarkOpenCallsAsBackground();
    void catchUp_returnsTheUnseenReplyAndTheCompletion();
    void catchUp_runningCallReplayedBeforeItsPrompt_addsNothing();
    void catchUp_textCutInsideAChunk_andMismatchedText();
    void catchUp_olderTurnsCallsIgnored_newCallsAdded();
    void catchUp_wakeUpWithNoStream_isShownAfterUpdatedAtMoves();
    void catchUp_notArmedWithoutSessionList();
    void catchUp_listFails_commandNoLongerPendingWork();
    void askQuestion_pendingAtTurnEnd_isNotBackgroundWork_andTheNextPromptAnswersIt();
    void catchUp_replayedPendingQuestion_isNotLeftRunning();
    void catchUp_armedEarlier_neverLoadsWhileAQuestionAwaitsItsAnswer();
    void sessionNew_keepsAgyOffItsAskQuestionTool();
    void catchUpLoad_keepsAgyOffItsAskQuestionTool();
    void sessionInfoUpdate_titlesTheSession();
    void cleanSessionTitle_collapsesAndCaps();
    void updateSteps_isThePlan_notACard();
    void invokeSubagent_launchCompleted_runsUntilTheTurnEnds();
    void steeredPrompt_endingEmpty_isNotAnError();
    void cancel_answersPendingPermissionsAndClosesTheirPrompts();
    void turnEnd_answersPendingPermissions();
    void destructor_closesTheSessionThenShutsTheChannelDown();
    void autoReview_onCallsAndPermissionRequests();
    void autoReview_text();
    void earlyCancel_beforeOutput_isNotAnError();
    void abnormalStopReasons_emitSignal();
    void turnUsageAndCachedTokens_preservedAcrossUpdates();
    void permissionPrompt_rendersDiffAndEnrichedTitle();
    void toolCard_rendersResourceLinkAndFormattedTitlesAndPendingAskQuestion();
    void locationsOnlyUpdate_injectsPath();
    void planWidget_handlesSkippedAndFailedSteps();
    void configOptions_descriptionsAndDynamicModes();
    void authLogoutTierAndEagerMcp();
    void backgroundTasksStrip_showsAgyWorkflowAndScheduleAndClaudeStop();
    void commandCheck_asksInsideTheOpenTurn_untilTheCommandEnds();
    void commandCheck_heldWhileAPermissionWaits();
    void commandCheck_inAWakeUpTurn_endsWithItsOwnPrompt();
    void commandCheck_onlyForAntigravity();
    void commandCheck_stripButtonsAndNotices();
    void daemon_isNotWaitedFor();
    void catchUp_neverOnAgyThatStreamsWakeUps();
    void catchUp_noLoadWhileAWakeUpTurnRunsACommand();
};

void TestAcpAgyWire::sessionInfoUpdate_titlesTheSession()
{
    Session s;
    QSignalSpy titled(&s.conn, &AcpConnection::sessionTitleChanged);
    const int id = s.prompt(QStringLiteral("run echo"));
    s.push(kSessionTitle);
    QCOMPARE(titled.count(), 1);
    QCOMPARE(titled.at(0).at(0).toString(), QStringLiteral("Run Shell Command Echo Probe"));
    QCOMPARE(s.model->agentTitle(), QStringLiteral("Run Shell Command Echo Probe"));
    s.endPrompt(id);

    // A null title clears it (spec: `title` is `string | null`).
    s.push(R"({"sessionUpdate":"session_info_update","title":null})");
    QCOMPARE(titled.count(), 2);
    QVERIFY(s.model->agentTitle().isEmpty());
    // An update without `title` (only updatedAt / _meta) leaves it alone.
    s.push(kSessionTitle);
    s.push(R"({"sessionUpdate":"session_info_update","updatedAt":"2026-12-10T10:00:00Z"})");
    QCOMPARE(titled.count(), 3);
    QCOMPARE(s.model->agentTitle(), QStringLiteral("Run Shell Command Echo Probe"));
}

void TestAcpAgyWire::cleanSessionTitle_collapsesAndCaps()
{
    QCOMPARE(AcpProtocol::cleanSessionTitle(QStringLiteral("  Fix\n the\tbuild  ")), QStringLiteral("Fix the build"));
    QVERIFY(AcpProtocol::cleanSessionTitle(QString()).isEmpty());
    const QString capped = AcpProtocol::cleanSessionTitle(QString(500, QLatin1Char('x')));
    QCOMPARE(capped.size(), 200);
    QCOMPARE(capped.back(), QChar(0x2026));
    // Never cut a surrogate pair in half.
    QString emoji = QString(198, QLatin1Char('x')) + QString::fromUtf8("\xF0\x9F\x98\x80") + QStringLiteral("tail");
    const QString cut = AcpProtocol::cleanSessionTitle(emoji);
    QVERIFY(!cut.at(cut.size() - 2).isHighSurrogate());
}

void TestAcpAgyWire::updateSteps_isThePlan_notACard()
{
    Session s;
    QList<QList<AcpProtocol::AcpPlanEntry>> plans;
    QObject::connect(&s.conn, &AcpConnection::planReceived,
                     [&plans](const QList<AcpProtocol::AcpPlanEntry> &p) { plans.append(p); });
    QSignalSpy cards(&s.conn, &AcpConnection::toolCallReceived);
    QSignalSpy cardUpdates(&s.conn, &AcpConnection::toolCallUpdated);

    const int id = s.prompt(QStringLiteral("plan it"));
    s.push(kStepsStart);
    s.push(kStepsDone);
    s.push(kStepsNext);
    s.endPrompt(id);
    QTRY_VERIFY(!s.model->isProcessing());

    QCOMPARE(cards.count(), 0);
    QCOMPARE(cardUpdates.count(), 0);
    QVERIFY(s.model->toolCalls().isEmpty());
    QCOMPARE(plans.size(), 3);
    QCOMPARE(plans.first().size(), 3);
    QCOMPARE(plans.first().at(0).text, QStringLiteral("Run echo in subagent"));
    QCOMPARE(plans.first().at(0).status, QStringLiteral("in_progress"));
    QCOMPARE(plans.first().at(1).status, QStringLiteral("pending"));
    QCOMPARE(plans.last().at(0).status, QStringLiteral("completed")); // agy's "done"
    QCOMPARE(plans.last().at(1).status, QStringLiteral("in_progress"));
    // Not open work: the turn's end leaves nothing running.
    QVERIFY(!s.conn.agentWorkPending());

    // A subagent's update_steps is the subagent's, not the session plan.
    s.prompt(QStringLiteral("again"));
    s.push(R"({"sessionUpdate":"tool_call","toolCallId":"call_child_steps","name":"update_steps","status":"in_progress","rawInput":{"steps":[{"status":"pending","title":"x"}]},"_meta":{"parentToolCallId":"call_sub"}})");
    QCOMPARE(plans.size(), 3);
}

void TestAcpAgyWire::invokeSubagent_launchCompleted_runsUntilTheTurnEnds()
{
    Session s;
    const int id = s.prompt(QStringLiteral("delegate"));
    s.push(kSubagent);
    s.push(kSubagentLaunched);
    auto tc = s.call("call_sub");
    QCOMPARE(tc.status, QStringLiteral("completed"));
    QVERIFY(tc.backgrounded);
    QVERIFY2(tc.backgroundRunning, "agy's subagent works on after its launch call completes");

    s.endPrompt(id); // agy holds the turn until its subagents report
    QTRY_VERIFY(!s.model->isProcessing());
    QVERIFY(!s.call("call_sub").backgroundRunning);

    // A finished invoke_subagent with output is an ordinary completion.
    QJsonObject done = obj(kSubagentLaunched);
    done.insert(QStringLiteral("content"),
                QJsonArray{QJsonObject{{QStringLiteral("type"), QStringLiteral("content")},
                                       {QStringLiteral("content"),
                                        QJsonObject{{QStringLiteral("type"), QStringLiteral("text")},
                                                    {QStringLiteral("text"), QStringLiteral("3 lines")}}}}});
    QVERIFY(!AcpProtocol::toolCallUpdateIsAntigravitySubagentLaunch(done));
    QVERIFY(AcpProtocol::toolCallUpdateIsAntigravitySubagentLaunch(obj(kSubagentLaunched)));
}

void TestAcpAgyWire::steeredPrompt_endingEmpty_isNotAnError()
{
    // agy 1.5.28: a second session/prompt mid-turn makes the first return
    // end_turn at once, with no usage; the turn goes on under the second.
    Session s;
    QSignalSpy failed(&s.conn, &AcpConnection::requestFailed);
    const int first = s.prompt(QStringLiteral("count to 100"));
    s.conn.sendSidePrompt(QStringLiteral("actually stop at 10"));
    const QList<QByteArray> lines = s.channel->written.split('\n');
    int second = -1;
    for (const QByteArray &line : lines) {
        const QJsonObject o = QJsonDocument::fromJson(line).object();
        if (o.value(QStringLiteral("method")).toString() == QLatin1String("session/prompt")
            && o.value(QStringLiteral("id")).toInt() != first)
            second = o.value(QStringLiteral("id")).toInt();
    }
    QVERIFY(second > 0);
    s.channel->pushStdout(QStringLiteral(R"({"jsonrpc":"2.0","result":{"stopReason":"end_turn"},"id":%1})")
                              .arg(first).toUtf8() + '\n');
    QCOMPARE(failed.count(), 0);
    QVERIFY(s.model->isProcessing());
    s.push(kBlueText);
    s.endPrompt(second);
    QTRY_VERIFY(!s.model->isProcessing());
    QCOMPARE(failed.count(), 0);

    // A lone prompt that ends with nothing at all still says so.
    const int lone = s.prompt(QStringLiteral("hello?"));
    s.channel->pushStdout(QStringLiteral(R"({"jsonrpc":"2.0","result":{"stopReason":"end_turn"},"id":%1})")
                              .arg(lone).toUtf8() + '\n');
    QCOMPARE(failed.count(), 1);
}

namespace {

// The JSON-RPC response the connection wrote for request `id`, if any.
QJsonObject responseTo(const QByteArray &written, int id)
{
    for (const QByteArray &line : written.split('\n')) {
        const QJsonObject o = QJsonDocument::fromJson(line).object();
        if (!o.contains(QStringLiteral("method")) && o.value(QStringLiteral("id")).toInt(-1) == id)
            return o;
    }
    return {};
}

QString permissionOutcome(const QJsonObject &response)
{
    return response.value(QStringLiteral("result")).toObject().value(QStringLiteral("outcome")).toObject()
        .value(QStringLiteral("outcome")).toString();
}

} // namespace

void TestAcpAgyWire::cancel_answersPendingPermissionsAndClosesTheirPrompts()
{
    Session s;
    QSignalSpy closed(&s.conn, &AcpConnection::permissionRequestClosed);
    QString asked;
    QObject::connect(&s.conn, &AcpConnection::permissionRequested,
                     [&asked](const AcpProtocol::AcpPermissionRequest &r) { asked = r.requestId; });
    s.prompt(QStringLiteral("clean up"));
    s.channel->pushStdout(QByteArray(kEscalatedPermission) + '\n');
    QVERIFY(!asked.isEmpty());
    QVERIFY(responseTo(s.channel->written, 41).isEmpty());

    // Spec: on session/cancel the client MUST answer every pending request
    // `cancelled`. The prompt goes away with it.
    s.conn.cancelPrompt();
    QCOMPARE(permissionOutcome(responseTo(s.channel->written, 41)), QStringLiteral("cancelled"));
    QCOMPARE(closed.count(), 1);
    QCOMPARE(closed.at(0).at(0).toString(), asked);
    // Answering it again later is a no-op (nothing is pending any more).
    const qsizetype before = s.channel->written.size();
    s.conn.respondToPermission(asked, QStringLiteral("selected"), QStringLiteral("allow_once"));
    QCOMPARE(s.channel->written.size(), before);
}

void TestAcpAgyWire::turnEnd_answersPendingPermissions()
{
    Session s;
    QSignalSpy closed(&s.conn, &AcpConnection::permissionRequestClosed);
    const int id = s.prompt(QStringLiteral("clean up"));
    s.channel->pushStdout(QByteArray(kEscalatedPermission) + '\n');
    s.endPrompt(id);
    QCOMPARE(permissionOutcome(responseTo(s.channel->written, 41)), QStringLiteral("cancelled"));
    QCOMPARE(closed.count(), 1);
}

void TestAcpAgyWire::destructor_closesTheSessionThenShutsTheChannelDown()
{
    QVERIFY(AcpProtocol::parseAgentCapabilities(obj(kAgyInitialize)).sessionClose);
    QVERIFY(!AcpProtocol::parseAgentCapabilities(obj(kPlainInitialize)).sessionClose);

    QByteArray written;
    bool shutDown = false;
    {
        AcpConnection conn;
        auto *channel = new RecordingChannel(&conn);
        channel->sink = &written;
        channel->shutDown = &shutDown;
        conn.attachChannelForTest(channel);
        channel->start();
        conn.setSessionIdForTest(QStringLiteral("s1"));
        conn.setCapabilitiesForTest(AcpProtocol::parseAgentCapabilities(obj(kAgyInitialize)));
    }
    QVERIFY(shutDown);
    const QJsonObject close = QJsonDocument::fromJson(written.trimmed().split('\n').last()).object();
    QCOMPARE(close.value(QStringLiteral("method")).toString(), QStringLiteral("session/close"));
    QCOMPARE(close.value(QStringLiteral("params")).toObject().value(QStringLiteral("sessionId")).toString(),
             QStringLiteral("s1"));

    // An agent without session/close only gets the EOF.
    written.clear();
    shutDown = false;
    {
        AcpConnection conn;
        auto *channel = new RecordingChannel(&conn);
        channel->sink = &written;
        channel->shutDown = &shutDown;
        conn.attachChannelForTest(channel);
        channel->start();
        conn.setSessionIdForTest(QStringLiteral("s1"));
        conn.setCapabilitiesForTest(AcpProtocol::parseAgentCapabilities(obj(kPlainInitialize)));
    }
    QVERIFY(shutDown);
    QVERIFY(!written.contains("session/close"));
}

void TestAcpAgyWire::autoReview_onCallsAndPermissionRequests()
{
    Session s;
    std::optional<AcpProtocol::AcpPermissionRequest> asked;
    QObject::connect(&s.conn, &AcpConnection::permissionRequested,
                     [&asked](const AcpProtocol::AcpPermissionRequest &r) { asked = r; });
    const int id = s.prompt(QStringLiteral("go"));
    s.push(kEditStart);
    s.push(kEditAutoApproved);
    s.channel->pushStdout(QByteArray(kEscalatedPermission) + '\n');

    const auto tc = s.call("call_edit");
    QVERIFY(tc.autoReview.has_value());
    QVERIFY(tc.autoReview->approved());
    QCOMPARE(tc.autoReview->mode, QStringLiteral("accept-edits"));

    QVERIFY(asked.has_value());
    QVERIFY(asked->autoReview.has_value());
    QVERIFY(!asked->autoReview->approved());
    QCOMPARE(asked->autoReview->mode, QStringLiteral("auto"));
    QCOMPARE(asked->autoReview->triggerType, QStringLiteral("cross_project_isolation"));
    QCOMPARE(asked->autoReview->triggerDetail, QStringLiteral("../other"));
    {
        // The prompt says why it asks; the card says agy ran the edit unasked.
        AcpPermissionPrompt prompt(*asked);
        const auto *why = prompt.findChild<QLabel *>(QStringLiteral("autoReviewReason"));
        QVERIFY(why);
        QCOMPARE(why->text(),
                 QStringLiteral("Auto mode asks you because it reaches into another project (../other)."));
        AcpToolCallCard card(tc);
        bool marked = false;
        for (const QLabel *label : card.findChildren<QLabel *>())
            marked = marked || label->text().startsWith(QStringLiteral("Auto-approved"));
        QVERIFY(marked);
    }
    s.conn.respondToPermission(asked->requestId, QStringLiteral("selected"), QStringLiteral("reject_once"));
    s.endPrompt(id);
    QTRY_VERIFY(!s.model->isProcessing());

    // A later update without the meta keeps it; history keeps it.
    s.prompt(QStringLiteral("next"));
    s.push(R"({"sessionUpdate":"tool_call_update","toolCallId":"call_edit","status":"completed"})");
    QVERIFY(s.call("call_edit").autoReview.has_value());
    const AcpProtocol::AcpAutoReview review = *s.call("call_edit").autoReview;
    QVERIFY(AcpProtocol::autoReviewFromJson(AcpProtocol::autoReviewToJson(review)) == review);
    const AcpProtocol::AcpAutoReview escalated = *asked->autoReview;
    QVERIFY(AcpProtocol::autoReviewFromJson(AcpProtocol::autoReviewToJson(escalated)) == escalated);

    // Other agents: no autoReview.
    QVERIFY(!AcpProtocol::antigravityAutoReview(QJsonObject{}).has_value());
    QVERIFY(!AcpProtocol::antigravityAutoReview(
                 obj(R"({"antigravity":{"autoReview":{"mode":"auto"}}})")).has_value()); // no decision
}

void TestAcpAgyWire::autoReview_text()
{
    AcpProtocol::AcpAutoReview r;
    r.decision = QStringLiteral("escalated");
    r.mode = QStringLiteral("auto");
    r.triggerType = QStringLiteral("cross_project_isolation");
    QCOMPARE(AcpProtocol::autoReviewEscalationText(r),
             QStringLiteral("Auto mode asks you because it reaches into another project."));
    r.triggerDetail = QStringLiteral("  ../other\n");
    QCOMPARE(AcpProtocol::autoReviewEscalationText(r),
             QStringLiteral("Auto mode asks you because it reaches into another project (../other)."));
    r.mode = QStringLiteral("accept-edits");
    r.triggerType = QStringLiteral("force_ask_hook");
    r.triggerDetail.clear();
    QCOMPARE(AcpProtocol::autoReviewEscalationText(r),
             QStringLiteral("Accept edits mode asks you because a hook requires it."));
    r.triggerType = QStringLiteral("some_new_reason");
    QCOMPARE(AcpProtocol::autoReviewEscalationText(r),
             QStringLiteral("Accept edits mode asks you because some new reason."));
    r.triggerType.clear();
    QCOMPARE(AcpProtocol::autoReviewEscalationText(r), QStringLiteral("Accept edits mode asks you to confirm this."));
    r.mode = QStringLiteral("plan-only");
    QCOMPARE(AcpProtocol::autoReviewModeLabel(r), QStringLiteral("Plan only mode"));
}

void TestAcpAgyWire::sessionNew_keepsAgyOffItsAskQuestionTool()
{
    QVERIFY(AcpProtocol::parseAgentCapabilities(obj(kAgyInitialize)).antigravitySystemPromptAppend);
    QVERIFY(!AcpProtocol::parseAgentCapabilities(obj(kPlainInitialize)).antigravitySystemPromptAppend);

    // Default for agy: no grill_me, every question in plain text.
    QJsonObject params = sessionNewParams(kAgyInitialize, false);
    QVERIFY(!params.isEmpty());
    QString append = agySystemPromptAppend(params);
    QVERIFY2(append.contains(QStringLiteral("never call ask_question")), qPrintable(append));
    QVERIFY(append.contains(QStringLiteral("plain text")));
    QVERIFY(!append.contains(QStringLiteral("grill_me")));

    // grill_me turned on for agy: question rounds go there.
    params = sessionNewParams(kAgyInitialize, true);
    append = agySystemPromptAppend(params);
    QVERIFY(append.contains(QStringLiteral("never call ask_question")));
    QVERIFY(append.contains(QStringLiteral("grill_me")));

    // Agents that do not offer it get no antigravity _meta.
    params = sessionNewParams(kPlainInitialize, false);
    QVERIFY(!params.isEmpty());
    QVERIFY(!params.value(QStringLiteral("_meta")).toObject().contains(QStringLiteral("antigravity")));
}

void TestAcpAgyWire::catchUpLoad_keepsAgyOffItsAskQuestionTool()
{
    // A load restarts agy's session from its own params: they carry it too.
    Session s;
    s.enableCatchUp();
    AcpProtocol::AcpCapabilities caps = AcpProtocol::parseAgentCapabilities(obj(kAgyInitialize));
    s.conn.setCapabilitiesForTest(caps);
    const int id = s.prompt(QStringLiteral("start ping in the background"));
    s.push(kPingStart);
    s.endPrompt(id);
    QTRY_VERIFY(!s.model->isProcessing());
    QVERIFY(s.conn.catchUpArmed());
    s.conn.sendPrompt(QStringLiteral("next"), {});
    const QJsonObject load = s.waitRequest("session/load");
    QVERIFY(!load.isEmpty());
    QVERIFY(agySystemPromptAppend(load.value(QStringLiteral("params")).toObject())
                .contains(QStringLiteral("never call ask_question")));
}

void TestAcpAgyWire::catchUp_armedEarlier_neverLoadsWhileAQuestionAwaitsItsAnswer()
{
    // A command left running armed the catch-up; a later turn ends on a
    // question. agy answers a pending ask_question only from the session state
    // it asked in: a session/load resets it, so the user's answer would become
    // an ordinary message and the model would ask again (agy 1.5.10 log:
    // "Sending user message" instead of "Responding to pending ask_question").
    Session s;
    s.enableCatchUp();
    const int first = s.prompt(QStringLiteral("start ping in the background"));
    s.push(kPingStart);
    s.push(kStartedText);
    s.endPrompt(first);
    QTRY_VERIFY(!s.model->isProcessing());
    QVERIFY(s.conn.catchUpArmed());
    QJsonObject req = s.waitRequest("session/list");
    QVERIFY(!req.isEmpty());
    s.answer(req, s.listResult(QStringLiteral("2026-11-16T04:29:50Z"))); // baseline

    // Next prompt: the catch-up loads in front of it (nothing new yet).
    s.conn.sendPrompt(QStringLiteral("now ask me"), {});
    const QJsonObject load = s.waitRequest("session/load");
    QVERIFY(!load.isEmpty());
    for (const char *u : {kUserPrompt, kPingReplayedRunning, kStartedText})
        s.push(u);
    s.answer(load, QJsonObject{{QStringLiteral("sessionId"), QStringLiteral("s1")}});
    const QJsonObject second = s.waitRequest("session/prompt");
    QVERIFY(!second.isEmpty());
    s.push(kAskStart);
    s.push(kAskPending);
    s.push(kAskText);
    s.endPrompt(second.value(QStringLiteral("id")).toInt());
    QTRY_VERIFY(!s.model->isProcessing());
    QVERIFY(s.conn.catchUpArmed()); // the ping still runs

    // agy's update time moves (it recorded the question): no load.
    req = s.waitRequest("session/list");
    QVERIFY(!req.isEmpty());
    s.answer(req, s.listResult(QStringLiteral("2026-11-16T04:31:10Z")));
    QTest::qWait(50);
    QVERIFY2(s.takeRequest("session/load").isEmpty(), "no session/load while a question awaits its answer");

    // The answer goes out at once, with no load in front of it.
    s.conn.sendPrompt(QStringLiteral("2"), {});
    QVERIFY(s.takeRequest("session/load").isEmpty());
    const QJsonObject answer = s.takeRequest("session/prompt");
    QVERIFY(!answer.isEmpty());
    s.push(kAskAnswering);
    s.push(kAskAnswered);
    s.endPrompt(answer.value(QStringLiteral("id")).toInt());
    QTRY_VERIFY(!s.model->isProcessing());
    QCOMPARE(s.call("call_ask").status, QStringLiteral("completed"));
}

void TestAcpAgyWire::askQuestion_pendingAtTurnEnd_isNotBackgroundWork_andTheNextPromptAnswersIt()
{
    Session s;
    s.enableCatchUp();
    const int first = s.prompt(QStringLiteral("ask me which colour I prefer"));
    s.push(kAskStart);
    s.push(kAskPending);
    s.push(kAskText);
    s.endPrompt(first);
    QTRY_VERIFY(!s.model->isProcessing());

    // Waiting for the user, not running: no "Waiting background", no catch-up.
    QVERIFY2(!s.call("call_ask").backgroundRunning, "a question waiting for its answer is not background work");
    QVERIFY(!s.conn.catchUpArmed());
    QVERIFY(!s.conn.agentWorkPending());
    QTest::qWait(30);
    QVERIFY(s.takeRequest("session/list").isEmpty());

    // The answer goes out as the prompt itself. A session/load in front of it
    // makes agy restart its update stream (re-sending the question into the
    // new turn) and queue the answer as a message instead of answering.
    s.channel->written.clear();
    s.m_readLines = 0;
    s.conn.sendPrompt(QStringLiteral("blue"), {});
    QVERIFY(s.takeRequest("session/load").isEmpty());
    const QJsonObject answer = s.takeRequest("session/prompt");
    QVERIFY(!answer.isEmpty());
    s.push(kAskAnswering);
    s.push(kAskAnswered);
    s.push(kBlueText);
    s.endPrompt(answer.value(QStringLiteral("id")).toInt());
    QTRY_VERIFY(!s.model->isProcessing());

    QCOMPARE(s.call("call_ask").status, QStringLiteral("completed"));
    const QStringList texts = s.assistantTexts();
    QCOMPARE(texts.count(kAskQuestionText), 1);
    QVERIFY2(texts.contains(QStringLiteral("Blue.")), qPrintable(texts.join(" | ")));
}

void TestAcpAgyWire::catchUp_replayedPendingQuestion_isNotLeftRunning()
{
    // A wake-up turn (seen only through a catch-up) that ends on a question.
    Session s;
    s.enableCatchUp();
    const int id = s.prompt(QStringLiteral("start ping in the background"));
    s.push(kPingStart);
    s.push(kStartedText);
    s.endPrompt(id);
    QTRY_VERIFY(!s.model->isProcessing());
    QVERIFY(s.conn.catchUpArmed());

    QJsonObject req = s.waitRequest("session/list");
    QVERIFY(!req.isEmpty());
    s.answer(req, s.listResult(QStringLiteral("2026-11-16T04:29:50Z")));
    req = s.waitRequest("session/list");
    QVERIFY(!req.isEmpty());
    s.answer(req, s.listResult(QStringLiteral("2026-11-16T04:30:40Z")));
    const QJsonObject load = s.waitRequest("session/load");
    QVERIFY(!load.isEmpty());
    for (const char *u : {kUserPrompt, kPingReplayed, kStartedText, kAskReplayedPending, kAskText})
        s.push(u);
    s.answer(load, QJsonObject{{QStringLiteral("sessionId"), QStringLiteral("s1")}});

    QCOMPARE(s.call("call_ask").status, QStringLiteral("pending"));
    QVERIFY2(!s.call("call_ask").backgroundRunning, "a replayed question is waiting for the user, not running");
    QTRY_VERIFY(!s.model->isProcessing()); // the question does not hold the wake-up turn open
    QVERIFY(!s.conn.hasPendingBackgroundWork());
}

void TestAcpAgyWire::catchUp_returnsTheUnseenReplyAndTheCompletion()
{
    AcpCatchUp::Seen seen;
    seen.turnText = QStringLiteral("Started ping in the background.");
    seen.toolStatus.insert(QStringLiteral("call_ping"), QStringLiteral("in_progress"));
    const auto out = AcpCatchUp::missingUpdates(
        {obj(kUserPrompt), obj(kPingReplayed), obj(kStartedText), obj(kPacketsText)}, seen);
    QCOMPARE(out.size(), 2);
    QCOMPARE(kindOf(out.at(0)), QStringLiteral("tool_call_update"));
    QCOMPARE(out.at(0).value(QStringLiteral("status")).toString(), QStringLiteral("completed"));
    QCOMPARE(textOf(out.at(1)), QStringLiteral("Packets: Sent = 8, Received = 8, Lost = 0 (0% loss)"));
}

void TestAcpAgyWire::catchUp_runningCallReplayedBeforeItsPrompt_addsNothing()
{
    // A load while the command still runs: agy replays the call first.
    AcpCatchUp::Seen seen;
    seen.turnText = QStringLiteral("Started ping in the background.");
    seen.toolStatus.insert(QStringLiteral("call_ping"), QStringLiteral("in_progress"));
    QVERIFY(AcpCatchUp::missingUpdates({obj(kPingReplayedRunning), obj(kUserPrompt), obj(kStartedText)}, seen)
                .isEmpty());
}

void TestAcpAgyWire::catchUp_textCutInsideAChunk_andMismatchedText()
{
    AcpCatchUp::Seen seen;
    seen.turnText = QStringLiteral("Started ping");
    auto out = AcpCatchUp::missingUpdates({obj(kUserPrompt), obj(kStartedText)}, seen);
    QCOMPARE(out.size(), 1);
    QCOMPARE(textOf(out.first()), QStringLiteral(" in the background."));

    seen.turnText = QStringLiteral("Something else entirely");
    QVERIFY(AcpCatchUp::missingUpdates({obj(kUserPrompt), obj(kStartedText), obj(kPacketsText)}, seen).isEmpty());
}

void TestAcpAgyWire::catchUp_olderTurnsCallsIgnored_newCallsAdded()
{
    AcpCatchUp::Seen seen;
    const auto out = AcpCatchUp::missingUpdates({obj(kOldCall), obj(kUserPrompt), obj(kPingReplayed)}, seen);
    QCOMPARE(out.size(), 1);
    QCOMPARE(kindOf(out.first()), QStringLiteral("tool_call"));
    QCOMPARE(out.first().value(QStringLiteral("toolCallId")).toString(), QStringLiteral("call_ping"));
}

void TestAcpAgyWire::catchUp_wakeUpWithNoStream_isShownAfterUpdatedAtMoves()
{
    Session s;
    s.enableCatchUp();
    const int id = s.prompt(QStringLiteral("start ping in the background"));
    s.push(kPingStart);
    s.push(kStartedText);
    s.endPrompt(id);
    QTRY_VERIFY(!s.model->isProcessing());
    QVERIFY(s.conn.catchUpArmed());

    QJsonObject req;
    req = s.waitRequest("session/list");
    QVERIFY(!req.isEmpty());
    s.answer(req, s.listResult(QStringLiteral("2026-11-16T04:29:50Z"))); // baseline
    req = s.waitRequest("session/list");
    QVERIFY(!req.isEmpty());
    s.answer(req, s.listResult(QStringLiteral("2026-11-16T04:29:50Z"))); // nothing yet
    QVERIFY(s.takeRequest("session/load").isEmpty());

    // agy finished the command and replied with no stream open.
    req = s.waitRequest("session/list");
    QVERIFY(!req.isEmpty());
    s.answer(req, s.listResult(QStringLiteral("2026-11-16T04:30:40Z")));
    QJsonObject load;
    load = s.waitRequest("session/load");
    QVERIFY(!load.isEmpty());
    QCOMPARE(load.value(QStringLiteral("params")).toObject().value(QStringLiteral("sessionId")).toString(),
             QStringLiteral("s1"));
    for (const char *u : {kUserPrompt, kPingReplayed, kStartedText, kPacketsText})
        s.push(u);
    s.answer(load, QJsonObject{{QStringLiteral("sessionId"), QStringLiteral("s1")}});

    QCOMPARE(s.call("call_ping").status, QStringLiteral("completed"));
    QVERIFY(!s.call("call_ping").backgroundRunning);
    const QStringList texts = s.assistantTexts();
    QCOMPARE(texts.count(QStringLiteral("Started ping in the background.")), 1);
    QVERIFY2(texts.join(QLatin1Char('\n')).contains(QStringLiteral("0% loss")), qPrintable(texts.join(" | ")));
    QTRY_VERIFY(!s.model->isProcessing());

    // Nothing moves any more: the poll settles.
    for (int i = 0; i < 400 && s.conn.catchUpArmed(); ++i) {
        const QJsonObject list = s.takeRequest("session/list");
        if (!list.isEmpty())
            s.answer(list, s.listResult(QStringLiteral("2026-11-16T04:30:40Z")));
        QTest::qWait(5);
    }
    QVERIFY(!s.conn.catchUpArmed());
    QVERIFY(s.takeRequest("session/load").isEmpty());
}

void TestAcpAgyWire::catchUp_notArmedWithoutSessionList()
{
    Session s; // capabilities as Claude Code: no session/list
    const int id = s.prompt(QStringLiteral("go"));
    s.push(kPingStart);
    s.endPrompt(id);
    QTRY_VERIFY(!s.model->isProcessing());
    QVERIFY(!s.conn.catchUpArmed());
    QVERIFY(s.takeRequest("session/list").isEmpty());
    // Nothing would ever report its end: shown, never waited for.
    QVERIFY(!s.conn.agentWorkPending());
}

void TestAcpAgyWire::catchUp_listFails_commandNoLongerPendingWork()
{
    Session s;
    s.enableCatchUp();
    QSignalSpy idle(&s.conn, &AcpConnection::backgroundIdle);
    const int id = s.prompt(QStringLiteral("start ping in the background"));
    s.push(kPingStart);
    s.endPrompt(id);
    QTRY_VERIFY(!s.model->isProcessing());
    QVERIFY(s.conn.agentWorkPending());

    const QJsonObject req = s.waitRequest("session/list");
    QVERIFY(!req.isEmpty());
    s.channel->pushStdout(QJsonDocument(QJsonObject{{QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                                                    {QStringLiteral("id"), req.value(QStringLiteral("id"))},
                                                    {QStringLiteral("error"),
                                                     QJsonObject{{QStringLiteral("code"), -32601},
                                                                 {QStringLiteral("message"), QStringLiteral("nope")}}}})
                              .toJson(QJsonDocument::Compact)
                          + '\n');
    QTRY_VERIFY(!s.conn.catchUpArmed());
    QTRY_COMPARE(idle.count(), 1);
    QVERIFY(!s.conn.agentWorkPending());
    QVERIFY(s.call("call_ping").backgroundRunning); // still shown as running
}

void TestAcpAgyWire::toolCards_titledByWhatTheyDid()
{
    Session s;
    const int id = s.prompt(QStringLiteral("go"));
    s.push(kReadStart);
    s.push(kReadDone);
    s.push(kEditStart);
    s.push(kEditDone);
    s.push(kWriteDone);
    s.push(kEchoDone);
    s.endPrompt(id);

    QCOMPARE(AcpToolCallCard::enrichedTitle(s.call("call_read")), QStringLiteral("Read: D:/w/a.txt"));
    QCOMPARE(AcpToolCallCard::enrichedTitle(s.call("call_edit")), QStringLiteral("Edit: D:/w/a.txt"));
    QCOMPARE(AcpToolCallCard::enrichedTitle(s.call("call_write")), QStringLiteral("Write: C:/b/task.md"));
    QCOMPARE(AcpToolCallCard::enrichedTitle(s.call("call_echo")), QStringLiteral("Command: echo hello"));
}

void TestAcpAgyWire::windowsDrivePaths_loseTheLeadingSlash()
{
    Session s;
    const int id = s.prompt(QStringLiteral("go"));
    s.push(kEditStart);
    s.push(kEditDone);
    s.endPrompt(id);

    const auto tc = s.call("call_edit");
    QCOMPARE(tc.rawInput.value(QStringLiteral("path")).toString(), QStringLiteral("D:/w/a.txt"));
    QCOMPARE(diffPath(tc), QStringLiteral("D:/w/a.txt"));

    QCOMPARE(AcpProtocol::stripUriDriveSlash(QStringLiteral("/c:\\x")), QStringLiteral("c:\\x"));
    QCOMPARE(AcpProtocol::stripUriDriveSlash(QStringLiteral("/D:")), QStringLiteral("D:"));
    for (const char *kept : {"/usr/a.txt", "/D:x", "/1:/x", "D:/w", "/", ""})
        QCOMPARE(AcpProtocol::stripUriDriveSlash(QString::fromLatin1(kept)), QString::fromLatin1(kept));
}

void TestAcpAgyWire::invokeSubagent_isAnAgentCard()
{
    Session s;
    const int id = s.prompt(QStringLiteral("go"));
    s.push(kSubagent);
    s.endPrompt(id);

    const auto tc = s.call("call_sub");
    QVERIFY(AcpProtocol::isSubagentToolInput(tc.rawInput));
    QCOMPARE(AcpProtocol::subagentInstructions(tc.rawInput), QStringLiteral("Count the lines in a.txt and report back."));
    QCOMPARE(AcpToolCallCard::enrichedTitle(tc), QStringLiteral("Agent research: Line Counter"));
}

void TestAcpAgyWire::commandLeftRunningAtTurnEnd_showsAsBackground_untilItsCompletionArrives()
{
    Session s;
    const int first = s.prompt(QStringLiteral("start ping in the background"));
    s.push(kPingStart);
    s.endPrompt(first);
    QTRY_VERIFY(!s.model->isProcessing());

    auto tc = s.call("call_ping");
    QCOMPARE(tc.status, QStringLiteral("in_progress"));
    QVERIFY2(tc.backgroundRunning, "a call agy left running at end_turn must read as background work");

    s.prompt(QStringLiteral("is it done?"));
    s.push(kPingDone); // agy flushes it before echoing the new prompt
    tc = s.call("call_ping");
    QCOMPARE(tc.status, QStringLiteral("completed"));
    QVERIFY(!tc.backgroundRunning);
}

void TestAcpAgyWire::cancelledTurn_doesNotMarkOpenCallsAsBackground()
{
    Session s;
    const int id = s.prompt(QStringLiteral("go"));
    s.push(kPingStart);
    s.endPrompt(id, "cancelled");
    QTRY_VERIFY(!s.model->isProcessing());
    QVERIFY(!s.call("call_ping").backgroundRunning);
}

void TestAcpAgyWire::earlyCancel_beforeOutput_isNotAnError()
{
    Session s;
    QSignalSpy failed(&s.conn, &AcpConnection::requestFailed);
    const int id = s.prompt(QStringLiteral("hello"));
    // Cancelled before any chunk or usage arrived: must NOT emit an error banner.
    s.channel->pushStdout(QStringLiteral(R"({"jsonrpc":"2.0","result":{"stopReason":"cancelled"},"id":%1})")
                              .arg(id).toUtf8() + '\n');
    QTRY_VERIFY(!s.model->isProcessing());
    QCOMPARE(failed.count(), 0);
}

void TestAcpAgyWire::abnormalStopReasons_emitSignal()
{
    Session s;
    QSignalSpy stopped(&s.conn, &AcpConnection::turnStoppedAbnormally);
    for (const char *reason : {"max_tokens", "max_turn_requests", "refusal"}) {
        const int id = s.prompt(QStringLiteral("go"));
        s.push(kBlueText);
        s.endPrompt(id, reason);
        QTRY_VERIFY(!s.model->isProcessing());
    }
    QCOMPARE(stopped.count(), 3);
    QCOMPARE(stopped.at(0).at(0).toString(), QStringLiteral("max_tokens"));
    QCOMPARE(stopped.at(1).at(0).toString(), QStringLiteral("max_turn_requests"));
    QCOMPARE(stopped.at(2).at(0).toString(), QStringLiteral("refusal"));

    // Normal stopReasons stay quiet.
    const int normalId = s.prompt(QStringLiteral("ok"));
    s.push(kBlueText);
    s.endPrompt(normalId, "end_turn");
    QTRY_VERIFY(!s.model->isProcessing());
    QCOMPARE(stopped.count(), 3);
}

void TestAcpAgyWire::turnUsageAndCachedTokens_preservedAcrossUpdates()
{
    Session s;
    QObject::connect(&s.conn, &AcpConnection::usageUpdated, s.model.get(), &AcpSessionModel::onUsageUpdated);
    QObject::connect(&s.conn, &AcpConnection::usageReplaced, s.model.get(), &AcpSessionModel::onUsageReplaced);

    const int id = s.prompt(QStringLiteral("hi"));
    s.push(R"({"sessionUpdate":"usage_update","used":45000,"size":1000000,"_meta":{"antigravity":{"turnUsage":{"inputTokens":12000,"outputTokens":850,"cachedReadTokens":9500,"cachedWriteTokens":400,"thoughtTokens":320,"totalTokens":12850}}}})");
    QVERIFY(s.model->usage().has_value());
    QCOMPARE(s.model->usage()->totalTokens, std::optional<int>(45000));
    QCOMPARE(s.model->usage()->maxTokens, std::optional<int>(1000000));
    QCOMPARE(s.model->usage()->inputTokens, std::optional<int>(12000));
    QCOMPARE(s.model->usage()->outputTokens, std::optional<int>(850));
    QCOMPARE(s.model->usage()->cachedReadTokens, std::optional<int>(9500));
    QCOMPARE(s.model->usage()->cachedWriteTokens, std::optional<int>(400));
    QCOMPARE(s.model->usage()->thoughtTokens, std::optional<int>(320));

    // A follow-up context-only usage_update preserves the last turn breakdown.
    s.push(R"({"sessionUpdate":"usage_update","used":46000,"size":1000000})");
    QCOMPARE(s.model->usage()->totalTokens, std::optional<int>(46000));
    QCOMPARE(s.model->usage()->cachedReadTokens, std::optional<int>(9500));
    QCOMPARE(s.model->usage()->thoughtTokens, std::optional<int>(320));

    s.endPrompt(id);
    QTRY_VERIFY(!s.model->isProcessing());

    // Persists and reloads cleanly.
    const QJsonObject hist = s.model->toHistoryJson();
    const QJsonObject uo = hist.value(QStringLiteral("usage")).toObject();
    QCOMPARE(uo.value(QStringLiteral("cachedReadTokens")).toInt(), 9500);
    QCOMPARE(uo.value(QStringLiteral("cachedWriteTokens")).toInt(), 400);
    QCOMPARE(uo.value(QStringLiteral("thoughtTokens")).toInt(), 320);
}

void TestAcpAgyWire::permissionPrompt_rendersDiffAndEnrichedTitle()
{
    Session s;
    std::optional<AcpProtocol::AcpPermissionRequest> asked;
    QObject::connect(&s.conn, &AcpConnection::permissionRequested,
                     [&asked](const AcpProtocol::AcpPermissionRequest &r) { asked = r; });

    const char *kEditPerm = R"({"jsonrpc":"2.0","id":77,"method":"session/request_permission","params":{"sessionId":"s1","toolCall":{"toolCallId":"call_perm_edit","name":"edit_file","title":"File a.txt","kind":"edit","locations":[{"path":"/D:/w/a.txt"}],"rawInput":{"Path":"D:\\w\\a.txt"},"content":[{"type":"diff","path":"/D:/w/a.txt","oldText":"alpha\n","newText":"beta\n"}]},"options":[{"optionId":"allow","name":"Allow","kind":"allow_once"},{"optionId":"deny","name":"Deny","kind":"reject_once"}]}})";
    s.prompt(QStringLiteral("edit file"));
    s.channel->pushStdout(QByteArray(kEditPerm) + '\n');

    QVERIFY(asked.has_value());
    QCOMPARE(asked->toolName, QStringLiteral("edit_file"));
    QCOMPARE(asked->toolKind, QStringLiteral("edit"));
    QCOMPARE(asked->content.size(), 1);
    QCOMPARE(asked->content.first().toObject().value(QStringLiteral("path")).toString(),
             QStringLiteral("D:/w/a.txt"));

    AcpPermissionPrompt prompt(*asked);
    const auto *titleLbl = prompt.findChild<QLabel *>(QStringLiteral("permissionTitle"));
    QVERIFY(titleLbl);
    QCOMPARE(titleLbl->text(), QStringLiteral("Edit: D:/w/a.txt"));

    const auto *diffView = prompt.findChild<QTextBrowser *>(QStringLiteral("permissionDiffPreview"));
    QVERIFY(diffView);
    QVERIFY(diffView->toPlainText().contains(QStringLiteral("D:/w/a.txt")));
    QVERIFY(diffView->toPlainText().contains(QStringLiteral("alpha")));
    QVERIFY(diffView->toPlainText().contains(QStringLiteral("beta")));
}

void TestAcpAgyWire::toolCard_rendersResourceLinkAndFormattedTitlesAndPendingAskQuestion()
{
    // 1. Wrapped resource_link (agy MCP large output offload) renders as link, not raw JSON.
    AcpProtocol::AcpToolCall linkTc;
    linkTc.id = QStringLiteral("call_link");
    linkTc.name = QStringLiteral("mcp_tool");
    linkTc.title = QStringLiteral("Run mcp_tool");
    linkTc.status = QStringLiteral("completed");
    linkTc.content = QJsonArray{
        QJsonObject{{QStringLiteral("type"), QStringLiteral("content")},
                    {QStringLiteral("content"),
                     QJsonObject{{QStringLiteral("type"), QStringLiteral("resource_link")},
                                 {QStringLiteral("uri"), QStringLiteral("file:///D:/tmp/out.txt")},
                                 {QStringLiteral("name"), QStringLiteral("mcp_tool_output")},
                                 {QStringLiteral("title"), QStringLiteral("Output stored at D:/tmp/out.txt")}}}}};
    AcpToolCallCard linkCard(linkTc);
    linkCard.setCollapsed(false);
    const auto *body = linkCard.findChild<QTextBrowser *>();
    QVERIFY(body);
    QVERIFY(body->toHtml().contains(QStringLiteral("file:///D:/tmp/out.txt")));
    QVERIFY(body->toPlainText().contains(QStringLiteral("Output stored at D:/tmp/out.txt")));
    QVERIFY(!body->toPlainText().contains(QStringLiteral("\"resource_link\"")));

    // 2. agy stepview pre-formatted titles do not prepend snake_case tool names.
    AcpProtocol::AcpToolCall grepTc;
    grepTc.name = QStringLiteral("grep_search");
    grepTc.title = QStringLiteral("Grep \"foo\" in src");
    grepTc.kind = QStringLiteral("search");
    QCOMPARE(AcpToolCallCard::enrichedTitle(grepTc), QStringLiteral("Grep \"foo\" in src"));

    AcpProtocol::AcpToolCall dirTc;
    dirTc.name = QStringLiteral("list_dir");
    dirTc.title = QStringLiteral("Directory src");
    dirTc.kind = QStringLiteral("read");
    QCOMPARE(AcpToolCallCard::enrichedTitle(dirTc), QStringLiteral("Directory src"));

    AcpProtocol::AcpToolCall webTc;
    webTc.name = QStringLiteral("search_web");
    webTc.title = QStringLiteral("\"qt docs\" on Web");
    webTc.kind = QStringLiteral("fetch");
    QCOMPARE(AcpToolCallCard::enrichedTitle(webTc), QStringLiteral("\"qt docs\" on Web"));

    // Bare "File" placeholder resolves to Read: <path>.
    AcpProtocol::AcpToolCall bareFileTc;
    bareFileTc.name = QStringLiteral("read_file");
    bareFileTc.title = QStringLiteral("File");
    bareFileTc.kind = QStringLiteral("read");
    bareFileTc.rawInput = QJsonObject{{QStringLiteral("path"), QStringLiteral("D:/w/a.txt")}};
    QCOMPARE(AcpToolCallCard::enrichedTitle(bareFileTc), QStringLiteral("Read: D:/w/a.txt"));

    // 3. Pending ask_question shows waiting glyph instead of spinning gear, and
    // AcpSessionView reports isWaitingForUser() once the turn ends.
    // agy advertises loadSession + session/list, which is what makes the
    // connection track call statuses (questionAwaitsAnswer reads them).
    Session s;
    s.enableCatchUp();
    AcpSessionView view(s.model.get(), &s.conn, nullptr);
    const int id = s.prompt(QStringLiteral("ask me"));
    s.push(kAskStart);
    s.push(kAskPending);
    s.push(kAskText);
    QVERIFY(!view.isWaitingForUser()); // still mid-turn
    s.endPrompt(id);
    QTRY_VERIFY(!s.model->isProcessing());
    QVERIFY(view.isWaitingForUser());

    AcpToolCallCard askCard(s.call("call_ask"));
    bool hasWaitingGlyph = false;
    for (const QLabel *lbl : askCard.findChildren<QLabel *>()) {
        if (lbl->text() == QStringLiteral("⏳"))
            hasWaitingGlyph = true;
    }
    QVERIFY(hasWaitingGlyph);

    // Embedded resource + audio in contentBlockToChunkText.
    // Not a raw string: moc reads the "//" of file:/// inside one as a comment
    // and loses the closing parentheses ("missing ')' in macro usage").
    QCOMPARE(AcpProtocol::contentBlockToChunkText(
                 obj("{\"type\":\"resource\",\"resource\":{\"uri\":\"file:///x\",\"text\":\"hello\"}}")),
             QStringLiteral("hello"));
    QCOMPARE(AcpProtocol::contentBlockToChunkText(obj(R"({"type":"audio","mimeType":"audio/wav"})")),
             QStringLiteral("[audio]"));
}

void TestAcpAgyWire::locationsOnlyUpdate_injectsPath()
{
    Session s;
    const int id = s.prompt(QStringLiteral("read"));
    s.push(R"({"sessionUpdate":"tool_call","toolCallId":"call_loc","name":"read_file","status":"in_progress","kind":"read","title":"File"})");
    s.push(R"({"sessionUpdate":"tool_call_update","toolCallId":"call_loc","status":"completed","locations":[{"path":"/D:/w/only_loc.txt"}]})");
    s.endPrompt(id);
    QCOMPARE(s.call("call_loc").rawInput.value(QStringLiteral("path")).toString(),
             QStringLiteral("D:/w/only_loc.txt"));
    QCOMPARE(AcpToolCallCard::enrichedTitle(s.call("call_loc")),
             QStringLiteral("Read: D:/w/only_loc.txt"));
}

void TestAcpAgyWire::planWidget_handlesSkippedAndFailedSteps()
{
    const auto plan = AcpProtocol::antigravityPlanFromToolCall(
        QStringLiteral("update_steps"),
        obj(R"({"steps":[{"status":"done","title":"Step 1"},{"status":"skipped","title":"Step 2"},{"status":"failed","title":"Step 3"}]})"));
    QVERIFY(plan.has_value());
    QCOMPARE(plan->size(), 3);
    QCOMPARE(plan->at(0).status, QStringLiteral("completed"));
    QCOMPARE(plan->at(1).status, QStringLiteral("skipped"));
    QCOMPARE(plan->at(2).status, QStringLiteral("failed"));

    AcpPlanWidget widget;
    widget.setEntries(*plan);
    widget.setAgentIdle(true);

    // No pending/in_progress steps left -> Resume button stays hidden.
    auto *resumeBtn = widget.findChild<QPushButton *>();
    QVERIFY(resumeBtn);
    QVERIFY(resumeBtn->isHidden());

    bool foundFailedBadge = false;
    for (const QLabel *lbl : widget.findChildren<QLabel *>()) {
        if (lbl->text().contains(QStringLiteral("1/3")) && lbl->text().contains(QStringLiteral("1 failed")))
            foundFailedBadge = true;
    }
    QVERIFY(foundFailedBadge);

    // With a pending step alongside a skipped step, Resume shows and omits the skipped one.
    QList<AcpProtocol::AcpPlanEntry> mixed = *plan;
    mixed.append({QStringLiteral("Step 4"), QStringLiteral("pending")});
    widget.setEntries(mixed);
    QVERIFY(!resumeBtn->isHidden());
    QString resumedPrompt;
    QObject::connect(&widget, &AcpPlanWidget::resumeRequested,
                     [&resumedPrompt](const QString &p) { resumedPrompt = p; });
    resumeBtn->click();
    QVERIFY(resumedPrompt.contains(QStringLiteral("Step 4")));
    QVERIFY(!resumedPrompt.contains(QStringLiteral("Step 2")));
}

void TestAcpAgyWire::configOptions_descriptionsAndDynamicModes()
{
    Session s;
    QObject::connect(&s.conn, &AcpConnection::configOptionsUpdated,
                     s.model.get(), &AcpSessionModel::onConfigOptionsUpdated);
    AcpSessionView view(s.model.get(), &s.conn, nullptr);

    s.push(R"({"sessionUpdate":"config_option_update","configOptions":[{"id":"mode","name":"Mode","currentValue":"auto","options":[{"value":"ask","name":"Ask","description":"Prompt before edits"},{"value":"auto","name":"Auto","description":"Auto-approve safe edits"}]}]})");

    QCOMPARE(s.model->availableModes().size(), 2);
    QCOMPARE(s.model->availableModes().at(1).id, QStringLiteral("auto"));
    QCOMPARE(s.model->availableModes().at(1).description, QStringLiteral("Auto-approve safe edits"));
    QCOMPARE(s.model->currentModeId(), QStringLiteral("auto"));

    const auto *modeCombo = view.findChild<QComboBox *>(QStringLiteral("chatMode"));
    QVERIFY(modeCombo);
    QCOMPARE(modeCombo->count(), 2);
    QCOMPARE(modeCombo->itemData(1, Qt::ToolTipRole).toString(), QStringLiteral("Auto-approve safe edits"));
}

void TestAcpAgyWire::authLogoutTierAndEagerMcp()
{
    const char *kAgyInitWithAuth = R"({"protocolVersion":1,"authMethods":[{"id":"oauth-personal","name":"Continue with Google","description":"Sign in in your browser"},{"id":"terminal-login","name":"Terminal login","type":"terminal","args":["acp","--login"]}],"agentCapabilities":{"loadSession":true,"sessionCapabilities":{"resume":{},"close":{},"list":{}},"auth":{"logout":{}},"_meta":{"antigravity":{"tier":true,"systemPrompt":{"append":true},"autoReview":true}}},"agentInfo":{"name":"Antigravity ACP Server","version":"1.6.0"}})";

    const auto caps = AcpProtocol::parseAgentCapabilities(obj(kAgyInitWithAuth));
    QVERIFY(caps.authLogout);
    QVERIFY(caps.antigravityTier);
    QVERIFY(caps.antigravityAutoReview);

    const auto methods = AcpProtocol::parseAuthMethods(obj(kAgyInitWithAuth));
    QCOMPARE(methods.size(), 2);
    QVERIFY(methods.at(0).isRpcAuthenticable());
    QVERIFY(!methods.at(1).isRpcAuthenticable());

    // Eager MCP servers are included in session/new _meta.antigravity.
    const QJsonObject newParams = sessionNewParams(kAgyInitWithAuth, true);
    const QJsonArray eager = newParams.value(QStringLiteral("_meta")).toObject()
                                 .value(QStringLiteral("antigravity")).toObject()
                                 .value(QStringLiteral("eagerMcpServers")).toArray();
    QCOMPARE(eager.size(), 1);
    QCOMPARE(eager.first().toString(), QStringLiteral("grill_me"));

    // Authenticate -> auto-retries session/new -> parses tier -> logout clears session.
    AcpConnection conn;
    auto *channel = new RecordingChannel(&conn);
    conn.attachChannelForTest(channel);
    channel->start();
    channel->emitStarted();
    const QJsonObject initReq = QJsonDocument::fromJson(channel->written.split('\n').value(0)).object();
    channel->written.clear();
    channel->pushStdout(QByteArrayLiteral(R"({"jsonrpc":"2.0","id":)")
                        + QByteArray::number(initReq.value(QStringLiteral("id")).toInt())
                        + QByteArrayLiteral(R"(,"result":)") + QByteArray(kAgyInitWithAuth) + "}\n");
    QVERIFY(conn.preferredRpcAuthMethod().has_value());
    QCOMPARE(conn.preferredRpcAuthMethod()->id, QStringLiteral("oauth-personal"));

    // Simulate unauthenticated error on first session/new.
    const QJsonObject firstNew = QJsonDocument::fromJson(channel->written.trimmed().split('\n').last()).object();
    QCOMPARE(firstNew.value(QStringLiteral("method")).toString(), QStringLiteral("session/new"));
    channel->written.clear();
    channel->pushStdout(QByteArrayLiteral(R"({"jsonrpc":"2.0","id":)")
                        + QByteArray::number(firstNew.value(QStringLiteral("id")).toInt())
                        + QByteArrayLiteral(R"(,"error":{"code":-32000,"message":"Authentication required"}})") + '\n');
    QVERIFY(conn.sessionId().isEmpty());

    // Trigger authenticate("oauth-personal").
    QSignalSpy authDone(&conn, &AcpConnection::authenticationFinished);
    conn.authenticate(QStringLiteral("oauth-personal"));
    const QJsonObject authReq = QJsonDocument::fromJson(channel->written.trimmed().split('\n').last()).object();
    QCOMPARE(authReq.value(QStringLiteral("method")).toString(), QStringLiteral("authenticate"));
    QCOMPARE(authReq.value(QStringLiteral("params")).toObject().value(QStringLiteral("methodId")).toString(),
             QStringLiteral("oauth-personal"));
    channel->written.clear();
    channel->pushStdout(QByteArrayLiteral(R"({"jsonrpc":"2.0","id":)")
                        + QByteArray::number(authReq.value(QStringLiteral("id")).toInt())
                        + QByteArrayLiteral(R"(,"result":{}})") + '\n');
    QCOMPARE(authDone.count(), 1);
    QVERIFY(authDone.at(0).at(0).toBool());

    // session/new was automatically retried; answer with tier info.
    const QJsonObject retryNew = QJsonDocument::fromJson(channel->written.trimmed().split('\n').last()).object();
    QCOMPARE(retryNew.value(QStringLiteral("method")).toString(), QStringLiteral("session/new"));
    channel->written.clear();
    channel->pushStdout(QByteArrayLiteral(R"({"jsonrpc":"2.0","id":)")
                        + QByteArray::number(retryNew.value(QStringLiteral("id")).toInt())
                        // Not a raw string: moc reads the "//" of https:// inside one as a comment.
                        + QByteArrayLiteral(",\"result\":{\"sessionId\":\"s_auth\",\"_meta\":{\"antigravity\":{\"tier\":"
                                            "{\"id\":\"pro\",\"name\":\"Google AI Pro\",\"upgradeUri\":\"https://one.google.com\"}}}}}")
                        + '\n');
    QCOMPARE(conn.sessionId(), QStringLiteral("s_auth"));
    QVERIFY(conn.tierInfo().has_value());
    QCOMPARE(conn.tierInfo()->name, QStringLiteral("Google AI Pro"));

    // Logout sends RPC and clears sessionId.
    QSignalSpy logoutDone(&conn, &AcpConnection::logoutFinished);
    conn.logout();
    const QJsonObject logoutReq = QJsonDocument::fromJson(channel->written.trimmed().split('\n').last()).object();
    QCOMPARE(logoutReq.value(QStringLiteral("method")).toString(), QStringLiteral("logout"));
    channel->pushStdout(QByteArrayLiteral(R"({"jsonrpc":"2.0","id":)")
                        + QByteArray::number(logoutReq.value(QStringLiteral("id")).toInt())
                        + QByteArrayLiteral(R"(,"result":{}})") + '\n');
    QCOMPARE(logoutDone.count(), 1);
    QVERIFY(logoutDone.at(0).at(0).toBool());
    QVERIFY(conn.sessionId().isEmpty());
}

void TestAcpAgyWire::backgroundTasksStrip_showsAgyWorkflowAndScheduleAndClaudeStop()
{
    Session s;
    QObject::connect(&s.conn, &AcpConnection::asyncTasksChanged,
                     s.model.get(), &AcpSessionModel::onAsyncTasksChanged);
    AcpSessionView view(s.model.get(), &s.conn, nullptr);

    auto *strip = view.findChild<AcpBackgroundTasksStrip *>(QStringLiteral("acpBackgroundTasksStrip"));
    QVERIFY(strip);
    QVERIFY(strip->isHidden());

    // 1. agy background run_workflow stays in_progress past end_turn -> strip shows it with title & timestamp.
    const int id = s.prompt(QStringLiteral("run workflow"));
    s.push(R"({"sessionUpdate":"tool_call","toolCallId":"call_wf","name":"run_workflow","status":"in_progress","kind":"other","title":"Run run_workflow","rawInput":{"Description":"Lift and verify all 28 remaining < c076 UI packs","WaitMsBeforeAsync":0}})");
    s.endPrompt(id);
    QTRY_VERIFY(!s.model->isProcessing());

    QVERIFY(!strip->isHidden());
    QCOMPARE(strip->items().size(), 1);
    QCOMPARE(strip->items().first().title, QStringLiteral("Workflow: Lift and verify all 28 remaining < c076 UI packs"));
    QCOMPARE(strip->items().first().statusText, QStringLiteral("running"));
    QVERIFY(!strip->items().first().timeLabel.isEmpty());
    QVERIFY(!strip->items().first().canStop); // agy has no per-task stop RPC

    // 2. agy schedule cron also surfaces in the same strip.
    s.push(R"({"sessionUpdate":"tool_call_update","toolCallId":"call_sched","name":"schedule","status":"completed","rawInput":{"CronExpression":"*/5 * * * *","Prompt":"Check queue"},"rawOutput":{"output":"TaskId: cron_42"}})");
    QCOMPARE(strip->items().size(), 2);
    QCOMPARE(strip->items().at(1).kind, AcpBackgroundTasksStrip::Item::Kind::Scheduled);
    QCOMPARE(strip->items().at(1).title, QStringLiteral("Check queue"));

    // 3. When run_workflow completes and cron is killed, the strip hides again.
    s.push(R"({"sessionUpdate":"tool_call_update","toolCallId":"call_wf","name":"run_workflow","status":"completed"})");
    QCOMPARE(strip->items().size(), 1);
    s.push(R"({"sessionUpdate":"tool_call_update","toolCallId":"call_kill","name":"manage_task","status":"completed","rawInput":{"Action":"kill","TaskId":"cron_42"}})");
    QVERIFY(strip->items().isEmpty());
    QVERIFY(strip->isHidden());

    // 4. Multi-agent compatibility: Claude Code stoppable AIR task shows Stop button and emits stopRequested.
    AcpBackgroundTasksStrip standalone;
    AcpBackgroundTasksStrip::Item claudeItem;
    claudeItem.kind = AcpBackgroundTasksStrip::Item::Kind::Running;
    claudeItem.id = QStringLiteral("t_claude");
    claudeItem.stopTaskId = QStringLiteral("t_claude");
    claudeItem.title = QStringLiteral("npm test");
    claudeItem.statusText = QStringLiteral("running");
    claudeItem.canStop = true;
    standalone.setItems({claudeItem});
    QVERIFY(!standalone.isHidden());
    QSignalSpy stopSpy(&standalone, &AcpBackgroundTasksStrip::stopRequested);
    auto *stopBtn = standalone.findChild<QToolButton *>(QStringLiteral("bgTaskStop"));
    QVERIFY(stopBtn);
    stopBtn->click();
    QCOMPARE(stopSpy.count(), 1);
    QCOMPARE(stopSpy.at(0).at(0).toString(), QStringLiteral("t_claude"));
}

void TestAcpAgyWire::commandCheck_asksInsideTheOpenTurn_untilTheCommandEnds()
{
    Session s;
    s.beAntigravity();
    s.conn.setCommandCheckIntervalMsForTest(300);
    const int first = s.prompt(QStringLiteral("build it"));
    s.m_readLines = 1; // past that prompt
    s.push(kHangStart);

    // Silence: the agent is asked, with the first prompt still out.
    const QJsonObject nudge = s.waitRequest("session/prompt");
    QVERIFY(!nudge.isEmpty());
    QVERIFY(s.promptTextOf(nudge).contains(QStringLiteral("`python remote_build.py pull-src`")));
    QCOMPARE(s.conn.runningCommands().first().checks, 1);

    // agy answers the first prompt at once; the turn goes on under the second.
    s.endPrompt(first);
    QTest::qWait(400); // longer than the idle end
    QVERIFY(s.model->isProcessing());
    QVERIFY(!s.call("call_hang").backgroundRunning);
    s.push(kHangKilled);
    s.push(kStartedText);
    QVERIFY(s.conn.runningCommands().isEmpty());
    s.endPrompt(nudge.value(QStringLiteral("id")).toInt());
    QTRY_VERIFY(!s.model->isProcessing());
    QTest::qWait(700);
    QVERIFY(s.takeRequest("session/prompt").isEmpty()); // nothing left to ask about
}

void TestAcpAgyWire::commandCheck_heldWhileAPermissionWaits()
{
    Session s;
    s.beAntigravity();
    s.conn.setCommandCheckIntervalMsForTest(200);
    s.prompt(QStringLiteral("build it"));
    s.m_readLines = 1;
    s.push(kHangStart);
    s.channel->pushStdout(QByteArray(kEscalatedPermission) + '\n');
    QVERIFY(s.conn.hasPendingPermissions());
    QTest::qWait(1600);
    QVERIFY(s.takeRequest("session/prompt").isEmpty());
    QVERIFY(!s.conn.checkCommands({}, true));
    s.conn.respondToPermission(QStringLiteral("41"), QStringLiteral("selected"), QStringLiteral("allow_once"));
    QVERIFY(!s.waitRequest("session/prompt").isEmpty());
}

void TestAcpAgyWire::commandCheck_inAWakeUpTurn_endsWithItsOwnPrompt()
{
    Session s;
    s.beAntigravity();
    s.conn.setCommandCheckIntervalMsForTest(0);
    s.push(kHangStart); // no prompt of ours is out
    QVERIFY(s.model->isProcessing());
    QVERIFY(s.conn.checkCommands({}, true));
    const QJsonObject nudge = s.takeRequest("session/prompt");
    QVERIFY(!nudge.isEmpty());
    s.push(kHangKilled);
    s.endPrompt(nudge.value(QStringLiteral("id")).toInt());
    QTRY_VERIFY(!s.model->isProcessing());
}

void TestAcpAgyWire::commandCheck_onlyForAntigravity()
{
    Session s; // some other agent with a run_command tool
    s.conn.setCommandCheckIntervalMsForTest(50);
    s.prompt(QStringLiteral("build it"));
    s.push(kHangStart);
    QVERIFY(s.conn.runningCommands().isEmpty());
    QVERIFY(!s.conn.checkCommands({}, true));
}

void TestAcpAgyWire::commandCheck_stripButtonsAndNotices()
{
    Session s;
    s.beAntigravity();
    AcpSessionView view(s.model.get(), &s.conn, nullptr);
    s.conn.setCommandCheckIntervalMsForTest(0);
    auto *strip = view.findChild<AcpBackgroundTasksStrip *>(QStringLiteral("acpBackgroundTasksStrip"));
    QVERIFY(strip);
    s.prompt(QStringLiteral("build it"));
    s.m_readLines = 1;
    s.push(kHangStart);
    QVERIFY(strip->isHidden()); // still in the foreground
    QTRY_COMPARE(strip->items().size(), 1);
    QVERIFY(strip->items().first().viaAgent);
    QCOMPARE(strip->items().first().statusText, QStringLiteral("running"));

    auto *check = strip->findChild<QToolButton *>(QStringLiteral("bgTaskCheck"));
    QVERIFY(check);
    check->click();
    QVERIFY(s.promptTextOf(s.waitRequest("session/prompt")).contains(QStringLiteral("the user asked for this check")));
    auto *stop = strip->findChild<QToolButton *>(QStringLiteral("bgTaskStop"));
    QVERIFY(stop);
    stop->click();
    QVERIFY(s.promptTextOf(s.waitRequest("session/prompt")).contains(QStringLiteral("Stop this command now")));
    // Both show as notices, never as something the user typed.
    QCOMPARE(s.systemTexts().size(), 2);
    QVERIFY(s.systemTexts().last().contains(QStringLiteral("python remote_build.py pull-src")));

    s.push(kHangKilled);
    QVERIFY(strip->items().isEmpty());
    QVERIFY(!view.stopRunningCommand(QStringLiteral("call_hang")).isEmpty());
}

void TestAcpAgyWire::daemon_isNotWaitedFor()
{
    Session s;
    s.beAntigravity();
    s.enableCatchUp();
    const int id = s.prompt(QStringLiteral("start the dev server"));
    s.push(kDaemonStart);
    s.push(kStartedText);
    s.endPrompt(id);
    QTRY_VERIFY(!s.model->isProcessing());
    QVERIFY(s.call("call_dev").backgroundRunning); // shown
    QVERIFY(!s.conn.agentWorkPending());           // a goal or team turn goes on
    QVERIFY(!s.conn.catchUpArmed());

    // agy 1.6.1 reports its end with no prompt out: a wake-up turn that ends.
    s.conn.setWakeIdleEndDelayMsForTest(50);
    s.push(kDaemonDone);
    s.push(kPacketsText);
    QVERIFY(!s.call("call_dev").backgroundRunning);
    QTRY_VERIFY(!s.model->isProcessing());

    // A daemon started in a wake-up turn does not hold that turn open.
    s.push(kStartedText);
    s.push(kDaemonStart);
    QVERIFY(s.model->isProcessing());
    QTRY_VERIFY(!s.model->isProcessing());
    QVERIFY(s.call("call_dev").backgroundRunning);
}

void TestAcpAgyWire::catchUp_neverOnAgyThatStreamsWakeUps()
{
    for (const auto &[version, arms] : {std::pair{"1.5.28", true}, std::pair{"1.6.1", false}, std::pair{"1.10.0", false}}) {
        Session s;
        s.handshake(QLatin1String(version));
        s.conn.setCatchUpTimingForTest(10, 150);
        const int id = s.prompt(QStringLiteral("go"));
        QVERIFY(id > 0);
        s.push(kPingStart);
        s.endPrompt(id);
        QTRY_VERIFY(!s.model->isProcessing());
        QCOMPARE(s.conn.catchUpArmed(), arms);
    }
}

void TestAcpAgyWire::catchUp_noLoadWhileAWakeUpTurnRunsACommand()
{
    Session s;
    s.beAntigravity();
    s.enableCatchUp();
    const int id = s.prompt(QStringLiteral("start ping in the background"));
    s.push(kPingStart);
    s.endPrompt(id);
    QTRY_VERIFY(!s.model->isProcessing());
    QVERIFY(s.conn.catchUpArmed());
    s.answer(s.waitRequest("session/list"), s.listResult(QStringLiteral("2026-12-22T10:00:00Z"))); // baseline
    const QJsonObject list = s.waitRequest("session/list");
    QVERIFY(!list.isEmpty());
    // The agent runs another command by itself before the answer comes.
    s.push(kHangStart);
    s.answer(list, s.listResult(QStringLiteral("2026-12-22T10:00:09Z")));
    QTest::qWait(100);
    QVERIFY(s.takeRequest("session/load").isEmpty()); // it would kill that command
}

QTEST_MAIN(TestAcpAgyWire)
#include "test_acp_agy_wire.moc"
