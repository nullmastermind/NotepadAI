/*
 * This file is part of Notepad Next.
 * Copyright 2026 NotepadAI contributors
 *
 * Notepad Next is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

// Teams (GLOSSARY, ADR 0008): definitions, the saved list, the `team` MCP
// server and the team-message router.

#include <QtTest>
#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QSettings>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTemporaryDir>

#include "AcpModelCatalog.h"
#include "AcpTeam.h"
#include "AcpTeamRegistry.h"
#include "AcpTeamRouter.h"
#include "AcpTeamWire.h"
#include "ComposerMention.h"
#include "ApplicationSettings.h"
#include "TeamMcp.h"

namespace {

AcpTeam::Definition sampleTeam(int notifyEvery = AcpTeam::kDefaultNotifyEvery)
{
    AcpTeam::Definition team;
    team.id = QStringLiteral("team:1");
    team.name = QStringLiteral("Web");
    team.instructions = QStringLiteral("Ship small changes.");
    team.orchestratorAgentId = QStringLiteral("agent:cc");
    team.notifyEvery = notifyEvery;
    team.members = {{QStringLiteral("backend"), QStringLiteral("Writes the server code"), QStringLiteral("agent:cc")},
                    {QStringLiteral("tester"), QStringLiteral("Writes and runs tests"), QStringLiteral("agent:omp")}};
    return team;
}

QJsonObject callMsg(const QJsonObject &args)
{
    return {{QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
            {QStringLiteral("id"), 7},
            {QStringLiteral("method"), QStringLiteral("tools/call")},
            {QStringLiteral("params"),
             QJsonObject{{QStringLiteral("name"), QStringLiteral("send_message")}, {QStringLiteral("arguments"), args}}}};
}

bool isError(const QJsonObject &reply)
{
    return reply.value(QStringLiteral("result")).toObject().value(QStringLiteral("isError")).toBool();
}

QString replyText(const QJsonObject &reply)
{
    return reply.value(QStringLiteral("result")).toObject().value(QStringLiteral("content")).toArray()
        .first().toObject().value(QStringLiteral("text")).toString();
}

constexpr qint64 kNow = 1000;

} // namespace

class TestAcpTeam : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase();
    void init();

    void definition_roundTripsJson();
    void definition_modelAndEffort();
    void setAgent_changesOnlyThatParticipantOfTheRun();
    void modelCatalog_fromSession();
    void validate_acceptsSampleTeam();
    void validate_rejectsBadMembers_data();
    void validate_rejectsBadMembers();
    void validate_checksAgents();
    void normalizeMemberName_data();
    void normalizeMemberName();
    void mention_tokenAt_data();
    void mention_tokenAt();
    void mention_mentioned();
    void mention_note();

    void registry_addUpdateRemovePersist();
    void registry_cloneAndMove();

    void mcp_listsRosterAsEnum();
    void mcp_acceptsKnownRecipient();
    void mcp_refusesUnknownSelfAndEmpty();
    void mcp_serverEntryLocal();
    void mcp_freshOnlyForOrchestrator();
    void mcp_freshNodeScriptParity();
    void wire_detectsEveryAgentShape();
    void wire_freshAcrossAgentShapes();

    void router_deliversBatchAndOwesReply();
    void router_replyCancelsAutoReply();
    void router_autoReplyWhenNoMessageBack();
    void router_autoReplyOnCancelAndExit();
    void router_autoReplyOwesNothingBack();
    void router_orchestratorNeverAutoReplies();
    void router_turnEndedWithoutTurnDoesNothing();
    void router_passiveNoteRidesNextDelivery();
    void router_pendingSenders();
    void router_loopNoticeEveryN();
    void router_loopNoticeOffAndUserReset();
    void router_sendNoticeStartsATurnAndCountsNothing();
    void router_refusesBadSends();
    void router_preambles();
    void router_preamblesKeepMultiLineJobs();
    void router_summary();
    void router_freshMarksResetAndLogs();
    void router_freshWaitsForTurnAndKeepsOrder();
    void router_freshRefused();
    void router_freshEdgeCases();
    void router_startOverClearsEverything();
    void router_startOverThenNewMessagesFlow();
    void router_startOverIgnoresPassiveNotes();
    void wire_agyCallMcpTool();

private:
    QTemporaryDir m_dir;
};

void TestAcpTeam::initTestCase()
{
    QVERIFY(m_dir.isValid());
    QCoreApplication::setOrganizationName("NotepadNextTest");
    QCoreApplication::setApplicationName("NotepadNextTeamTest");
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, m_dir.path());
}

void TestAcpTeam::init()
{
    ApplicationSettings s;
    s.clear();
    s.sync();
}

void TestAcpTeam::definition_roundTripsJson()
{
    const AcpTeam::Definition team = sampleTeam(25);
    const AcpTeam::Definition back = AcpTeam::fromJson(AcpTeam::toJson(team));
    QCOMPARE(back.id, team.id);
    QCOMPARE(back.name, team.name);
    QCOMPARE(back.instructions, team.instructions);
    QCOMPARE(back.orchestratorAgentId, team.orchestratorAgentId);
    QCOMPARE(back.notifyEvery, 25);
    QCOMPARE(back.members.size(), 2);
    QCOMPARE(back.members.at(1).name, QStringLiteral("tester"));
    QCOMPARE(back.members.at(1).agentId, QStringLiteral("agent:omp"));
    QCOMPARE(AcpTeam::participants(team),
             (QStringList{QStringLiteral("orchestrator"), QStringLiteral("backend"), QStringLiteral("tester")}));
    QCOMPARE(AcpTeam::agentIdOf(team, QStringLiteral("tester")), QStringLiteral("agent:omp"));
    QCOMPARE(AcpTeam::agentIdOf(team, QStringLiteral("orchestrator")), QStringLiteral("agent:cc"));
    // Missing notifyEvery takes the default.
    QJsonObject o = AcpTeam::toJson(team);
    o.remove(QStringLiteral("notifyEvery"));
    QCOMPARE(AcpTeam::fromJson(o).notifyEvery, AcpTeam::kDefaultNotifyEvery);
}

void TestAcpTeam::definition_modelAndEffort()
{
    AcpTeam::Definition team = sampleTeam();
    team.orchestratorModel = QStringLiteral("opus");
    team.orchestratorEffort = QStringLiteral("high");
    team.members[1].model = QStringLiteral("sonnet");
    const QJsonObject o = AcpTeam::toJson(team);
    // Empty choices are not written: an older build reads the team unchanged.
    const QJsonArray members = o.value(QStringLiteral("members")).toArray();
    QVERIFY(!members.at(0).toObject().contains(QStringLiteral("model")));
    QVERIFY(!members.at(1).toObject().contains(QStringLiteral("effort")));
    const AcpTeam::Definition back = AcpTeam::fromJson(o);
    QCOMPARE(back.orchestratorModel, QStringLiteral("opus"));
    QCOMPARE(back.orchestratorEffort, QStringLiteral("high"));
    QCOMPARE(back.members.at(1).model, QStringLiteral("sonnet"));
    QVERIFY(back.members.at(1).effort.isEmpty());
    QCOMPARE(AcpTeam::modelOf(back, QStringLiteral("orchestrator")), QStringLiteral("opus"));
    QCOMPARE(AcpTeam::effortOf(back, QStringLiteral("orchestrator")), QStringLiteral("high"));
    QCOMPARE(AcpTeam::modelOf(back, QStringLiteral("tester")), QStringLiteral("sonnet"));
    QVERIFY(AcpTeam::modelOf(back, QStringLiteral("backend")).isEmpty());
    QVERIFY(AcpTeam::modelOf(back, QStringLiteral("nobody")).isEmpty());
}

void TestAcpTeam::modelCatalog_fromSession()
{
    using AcpProtocol::AcpConfigOption;
    const QList<AcpProtocol::AcpModelInfo> models{{QStringLiteral("m1"), QStringLiteral("Model one"), {}},
                                                  {QStringLiteral("m2"), QString(), {}}};
    AcpConfigOption effort;
    effort.id = QStringLiteral("effort");
    effort.category = QStringLiteral("thought_level");
    effort.currentValue = QStringLiteral("medium");
    effort.options = {{QStringLiteral("low"), QStringLiteral("Low")}, {QStringLiteral("medium"), QString()}};

    // No model config option: the ACP model list.
    AcpModelCatalog::Catalog c = AcpModelCatalog::fromSession(models, QStringLiteral("m2"), {effort});
    QCOMPARE(c.models.size(), 2);
    QCOMPARE(c.models.at(0).name, QStringLiteral("Model one"));
    QCOMPARE(c.models.at(1).name, QStringLiteral("m2")); // no name: its id
    QCOMPARE(c.currentModel, QStringLiteral("m2"));
    QCOMPARE(c.efforts.size(), 2);
    QCOMPARE(c.efforts.at(1).name, QStringLiteral("medium"));
    QCOMPARE(c.currentEffort, QStringLiteral("medium"));

    // A model config option wins over the list.
    AcpConfigOption model;
    model.id = QStringLiteral("model");
    model.category = QStringLiteral("model");
    model.currentValue = QStringLiteral("opus");
    model.options = {{QStringLiteral("opus"), QStringLiteral("Opus")}, {QStringLiteral("sonnet"), QStringLiteral("Sonnet")}};
    c = AcpModelCatalog::fromSession(models, QStringLiteral("m2"), {model, effort});
    QCOMPARE(c.models.size(), 2);
    QCOMPARE(c.models.at(1).value, QStringLiteral("sonnet"));
    QCOMPARE(c.currentModel, QStringLiteral("opus"));

    QVERIFY(AcpModelCatalog::fromSession({}, QString(), {}).isEmpty());
    const QJsonObject json = AcpModelCatalog::toJson(c);
    QCOMPARE(json.value(QStringLiteral("defaultModel")).toString(), QStringLiteral("opus"));
    QCOMPARE(json.value(QStringLiteral("efforts")).toArray().size(), 2);
}

void TestAcpTeam::validate_acceptsSampleTeam()
{
    QVERIFY(AcpTeam::validate(sampleTeam()).isEmpty());
}

void TestAcpTeam::validate_rejectsBadMembers_data()
{
    QTest::addColumn<QString>("name");
    QTest::addColumn<QString>("job");
    QTest::newRow("reserved orchestrator") << QStringLiteral("orchestrator") << QStringLiteral("x");
    QTest::newRow("reserved user") << QStringLiteral("user") << QStringLiteral("x");
    QTest::newRow("reserved notepadai") << QStringLiteral("notepadai") << QStringLiteral("x");
    QTest::newRow("uppercase") << QStringLiteral("Backend") << QStringLiteral("x");
    QTest::newRow("space") << QStringLiteral("back end") << QStringLiteral("x");
    QTest::newRow("empty") << QString() << QStringLiteral("x");
    QTest::newRow("too long") << QString(33, QLatin1Char('a')) << QStringLiteral("x");
    QTest::newRow("duplicate") << QStringLiteral("backend") << QStringLiteral("x");
    QTest::newRow("no job") << QStringLiteral("docs") << QStringLiteral("  ");
}

void TestAcpTeam::validate_rejectsBadMembers()
{
    QFETCH(QString, name);
    QFETCH(QString, job);
    AcpTeam::Definition team = sampleTeam();
    team.members.append({name, job, QStringLiteral("agent:cc")});
    QVERIFY(!AcpTeam::validate(team).isEmpty());
}

void TestAcpTeam::normalizeMemberName_data()
{
    QTest::addColumn<QString>("typed");
    QTest::addColumn<QString>("expected");
    QTest::newRow("already valid") << QStringLiteral("back_end-2") << QStringLiteral("back_end-2");
    QTest::newRow("uppercase") << QStringLiteral("Tester") << QStringLiteral("tester");
    QTest::newRow("spaces") << QStringLiteral("Code Reviewer") << QStringLiteral("code-reviewer");
    QTest::newRow("accents") << QStringLiteral("Lập trình viên") << QStringLiteral("lap-trinh-vien");
    QTest::newRow("d with stroke") << QStringLiteral("Đội") << QStringLiteral("doi");
    QTest::newRow("punctuation dropped") << QStringLiteral("q.a!") << QStringLiteral("qa");
    QTest::newRow("trailing space kept while typing") << QStringLiteral("code ") << QStringLiteral("code-");
    QTest::newRow("capped") << QString(40, QLatin1Char('a')) << QString(AcpTeam::kMaxNameLength, QLatin1Char('a'));
}

void TestAcpTeam::normalizeMemberName()
{
    QFETCH(QString, typed);
    QFETCH(QString, expected);
    QCOMPARE(AcpTeam::normalizeMemberName(typed), expected);
    QVERIFY(expected.isEmpty() || AcpTeam::isValidMemberName(expected));
}

void TestAcpTeam::mention_tokenAt_data()
{
    QTest::addColumn<QString>("text");
    QTest::addColumn<int>("cursor");
    QTest::addColumn<int>("at"); // -1: no mention being typed
    QTest::addColumn<QString>("prefix");
    QTest::newRow("bare at") << QStringLiteral("@") << 1 << 0 << QString();
    QTest::newRow("typing a name") << QStringLiteral("ask @de") << 7 << 4 << QStringLiteral("de");
    QTest::newRow("cursor inside the name") << QStringLiteral("@dev later") << 3 << 0 << QStringLiteral("de");
    QTest::newRow("after a newline") << QStringLiteral("hi\n@q") << 5 << 3 << QStringLiteral("q");
    QTest::newRow("after a command") << QStringLiteral("/review @b") << 10 << 8 << QStringLiteral("b");
    QTest::newRow("after punctuation") << QStringLiteral("(@qa") << 4 << 1 << QStringLiteral("qa");
    QTest::newRow("email is no mention") << QStringLiteral("me@home") << 7 << -1 << QString();
    QTest::newRow("dotted is no mention") << QStringLiteral("x.@a") << 4 << -1 << QString();
    QTest::newRow("double at") << QStringLiteral("@@a") << 3 << -1 << QString();
    QTest::newRow("space ends it") << QStringLiteral("@dev ") << 5 << -1 << QString();
    QTest::newRow("cursor at start") << QStringLiteral("@dev") << 0 << -1 << QString();
}

void TestAcpTeam::mention_tokenAt()
{
    QFETCH(QString, text);
    QFETCH(int, cursor);
    QFETCH(int, at);
    QFETCH(QString, prefix);
    const std::optional<ComposerMention::Token> token = ComposerMention::tokenAt(text, cursor);
    QCOMPARE(token.has_value(), at >= 0);
    if (token) {
        QCOMPARE(token->at, static_cast<qsizetype>(at));
        QCOMPARE(token->prefix, prefix);
    }
}

void TestAcpTeam::mention_mentioned()
{
    const QStringList names{QStringLiteral("orchestrator"), QStringLiteral("dev"), QStringLiteral("qa")};
    // Whole names only, case-insensitive, each once, in order of first mention.
    QCOMPARE(ComposerMention::mentioned(QStringLiteral("@QA and @dev, then @qa again; @developer, a@dev.io"), names),
             (QStringList{QStringLiteral("qa"), QStringLiteral("dev")}));
    QVERIFY(ComposerMention::mentioned(QStringLiteral("no mentions @ all"), names).isEmpty());
    QVERIFY(ComposerMention::mentioned(QStringLiteral("@dev"), {}).isEmpty());
}

void TestAcpTeam::mention_note()
{
    QVERIFY(AcpTeam::mentionNote({}).isEmpty());
    const QString one = AcpTeam::mentionNote({QStringLiteral("dev")});
    QVERIFY(one.startsWith(QStringLiteral("[NotepadAI note, not part of the request] @dev is in your team")));
    QVERIFY(one.contains(QStringLiteral("send_message")));
    QVERIFY(AcpTeam::mentionNote({QStringLiteral("dev"), QStringLiteral("qa")})
                .contains(QStringLiteral("@dev, @qa are in your team")));
}

void TestAcpTeam::validate_checksAgents()
{
    AcpTeam::Definition team = sampleTeam();
    const auto onlyCc = [](const QString &id) { return id == QLatin1String("agent:cc"); };
    QVERIFY(AcpTeam::validate(team, onlyCc).contains(QStringLiteral("tester")));
    team.members.removeLast();
    QVERIFY(AcpTeam::validate(team, onlyCc).isEmpty());
    team.members.clear();
    QVERIFY(!AcpTeam::validate(team).isEmpty());
    team = sampleTeam();
    team.name = QStringLiteral(" ");
    QVERIFY(!AcpTeam::validate(team).isEmpty());
    team = sampleTeam();
    team.orchestratorAgentId.clear();
    QVERIFY(!AcpTeam::validate(team).isEmpty());
}

void TestAcpTeam::registry_addUpdateRemovePersist()
{
    ApplicationSettings s;
    QString id;
    {
        AcpTeamRegistry registry(&s);
        QSignalSpy changed(&registry, &AcpTeamRegistry::changed);
        AcpTeam::Definition team = sampleTeam();
        team.id.clear();
        id = registry.addTeam(team);
        QVERIFY(id.startsWith(QStringLiteral("team:")));
        QCOMPARE(changed.count(), 1);
        QVERIFY(registry.nameTaken(QStringLiteral("web")));
        QVERIFY(!registry.nameTaken(QStringLiteral("web"), id));
        AcpTeam::Definition edited = registry.team(id);
        edited.instructions = QStringLiteral("Changed");
        QVERIFY(registry.updateTeam(edited));
        QVERIFY(registry.addTeam(registry.team(id)).isEmpty()); // same id refused
    }
    {
        AcpTeamRegistry reloaded(&s);
        QCOMPARE(reloaded.teams().size(), 1);
        QCOMPARE(reloaded.team(id).instructions, QStringLiteral("Changed"));
        QCOMPARE(reloaded.team(id).members.size(), 2);
        QVERIFY(reloaded.removeTeam(id));
        QVERIFY(!reloaded.removeTeam(id));
    }
    AcpTeamRegistry empty(&s);
    QVERIFY(empty.teams().isEmpty());
}

void TestAcpTeam::registry_cloneAndMove()
{
    ApplicationSettings s;
    AcpTeamRegistry registry(&s);
    const QString a = registry.addTeam(sampleTeam());
    const QString copy = registry.cloneTeam(a);
    QVERIFY(!copy.isEmpty());
    QCOMPARE(registry.teams().at(1).id, copy);
    QCOMPARE(registry.team(copy).name, QStringLiteral("Web (copy)"));
    const QString copy2 = registry.cloneTeam(a);
    QCOMPARE(registry.team(copy2).name, QStringLiteral("Web (copy 2)"));
    QVERIFY(registry.moveTeam(a, 2));
    QCOMPARE(registry.teams().last().id, a);
    QVERIFY(!registry.moveTeam(a, 2));
    QVERIFY(!registry.moveTeam(a, 3));
    QVERIFY(registry.cloneTeam(QStringLiteral("nope")).isEmpty());
}

void TestAcpTeam::mcp_listsRosterAsEnum()
{
    const TeamMcp::Config config = TeamMcp::configFromArgs("backend", "orchestrator,backend,tester");
    QCOMPARE(config.self, QStringLiteral("backend"));
    QCOMPARE(config.recipients, (QStringList{QStringLiteral("orchestrator"), QStringLiteral("tester")}));
    const QJsonObject reply = TeamMcp::handle(config, {{QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                                                       {QStringLiteral("id"), 1},
                                                       {QStringLiteral("method"), QStringLiteral("tools/list")}});
    const QJsonArray tools = reply.value(QStringLiteral("result")).toObject().value(QStringLiteral("tools")).toArray();
    QCOMPARE(tools.size(), 1);
    const QJsonObject tool = tools.first().toObject();
    QCOMPARE(tool.value(QStringLiteral("name")).toString(), QStringLiteral("send_message"));
    const QJsonArray enumValues = tool.value(QStringLiteral("inputSchema")).toObject()
                                      .value(QStringLiteral("properties")).toObject()
                                      .value(QStringLiteral("to")).toObject()
                                      .value(QStringLiteral("enum")).toArray();
    QCOMPARE(enumValues.size(), 2);
}

void TestAcpTeam::mcp_acceptsKnownRecipient()
{
    const TeamMcp::Config config = TeamMcp::configFromArgs("orchestrator", "backend,tester");
    const QJsonObject reply = TeamMcp::handle(
        config, callMsg({{QStringLiteral("to"), QStringLiteral("tester")}, {QStringLiteral("body"), QStringLiteral("Run it")}}));
    QVERIFY(!isError(reply));
    QVERIFY(replyText(reply).contains(QStringLiteral("`tester`")));
}

void TestAcpTeam::mcp_refusesUnknownSelfAndEmpty()
{
    const TeamMcp::Config config = TeamMcp::configFromArgs("backend", "orchestrator,tester");
    QJsonObject reply = TeamMcp::handle(
        config, callMsg({{QStringLiteral("to"), QStringLiteral("docs")}, {QStringLiteral("body"), QStringLiteral("x")}}));
    QVERIFY(isError(reply));
    QVERIFY(replyText(reply).contains(QStringLiteral("orchestrator, tester")));
    reply = TeamMcp::handle(
        config, callMsg({{QStringLiteral("to"), QStringLiteral("backend")}, {QStringLiteral("body"), QStringLiteral("x")}}));
    QVERIFY(isError(reply));
    QVERIFY(replyText(reply).contains(QStringLiteral("yourself")));
    reply = TeamMcp::handle(
        config, callMsg({{QStringLiteral("to"), QStringLiteral("tester")}, {QStringLiteral("body"), QStringLiteral("  ")}}));
    QVERIFY(isError(reply));
}

void TestAcpTeam::mcp_serverEntryLocal()
{
    const TeamMcp::Config config = TeamMcp::configFromArgs("backend", "orchestrator,tester");
    const QJsonObject entry = TeamMcp::serverEntry(config, false);
    QCOMPARE(entry.value(QStringLiteral("name")).toString(), QStringLiteral("team"));
    const QJsonArray args = entry.value(QStringLiteral("args")).toArray();
    QCOMPARE(args.size(), 3);
    QCOMPARE(args.at(0).toString(), QStringLiteral("--team-mcp"));
    QCOMPARE(args.at(1).toString(), QStringLiteral("backend"));
    QCOMPARE(args.at(2).toString(), QStringLiteral("orchestrator,tester"));
    QVERIFY(entry.value(QStringLiteral("env")).isArray());
    const QJsonObject remote = TeamMcp::serverEntry(config, true);
    QCOMPARE(remote.value(QStringLiteral("command")).toString(), QStringLiteral("/bin/sh"));
    QVERIFY(remote.value(QStringLiteral("args")).toArray().at(2).toString().contains(QStringLiteral("\"self\":\"backend\"")));
}

void TestAcpTeam::mcp_freshOnlyForOrchestrator()
{
    auto schemaHasFresh = [](const TeamMcp::Config &config) {
        return TeamMcp::toolDefinition(config).value(QStringLiteral("inputSchema")).toObject()
            .value(QStringLiteral("properties")).toObject().contains(QStringLiteral("fresh"));
    };
    const TeamMcp::Config orch = TeamMcp::configFromArgs("orchestrator", "backend,tester");
    const TeamMcp::Config member = TeamMcp::configFromArgs("backend", "orchestrator,tester");
    QVERIFY(schemaHasFresh(orch));
    QVERIFY(!schemaHasFresh(member));

    QJsonObject reply = TeamMcp::handle(orch, callMsg({{QStringLiteral("to"), QStringLiteral("tester")},
                                                       {QStringLiteral("body"), QStringLiteral("New job")},
                                                       {QStringLiteral("fresh"), true}}));
    QVERIFY(!isError(reply));
    reply = TeamMcp::handle(member, callMsg({{QStringLiteral("to"), QStringLiteral("tester")},
                                             {QStringLiteral("body"), QStringLiteral("x")},
                                             {QStringLiteral("fresh"), true}}));
    QVERIFY(isError(reply));
    QVERIFY(replyText(reply).contains(QStringLiteral("only `orchestrator`")));
    // Member sending fresh to orchestrator, or string " TRUE ", is refused too.
    reply = TeamMcp::handle(member, callMsg({{QStringLiteral("to"), QStringLiteral("orchestrator")},
                                             {QStringLiteral("body"), QStringLiteral("x")},
                                             {QStringLiteral("fresh"), true}}));
    QVERIFY(isError(reply));
    QVERIFY(replyText(reply).contains(QStringLiteral("only `orchestrator`")));
    reply = TeamMcp::handle(member, callMsg({{QStringLiteral("to"), QStringLiteral("tester")},
                                             {QStringLiteral("body"), QStringLiteral("x")},
                                             {QStringLiteral("fresh"), QStringLiteral(" TRUE ")}}));
    QVERIFY(isError(reply));
    QVERIFY(replyText(reply).contains(QStringLiteral("only `orchestrator`")));
    // Orchestrator sending fresh to itself is refused; string "true" to a member works.
    reply = TeamMcp::handle(orch, callMsg({{QStringLiteral("to"), QStringLiteral("orchestrator")},
                                           {QStringLiteral("body"), QStringLiteral("x")},
                                           {QStringLiteral("fresh"), true}}));
    QVERIFY(isError(reply));
    QVERIFY(replyText(reply).contains(QStringLiteral("yourself")));
    reply = TeamMcp::handle(orch, callMsg({{QStringLiteral("to"), QStringLiteral("tester")},
                                           {QStringLiteral("body"), QStringLiteral("New job")},
                                           {QStringLiteral("fresh"), QStringLiteral("true")}}));
    QVERIFY(!isError(reply));
    // fresh: false (or a weak model's "false") is an ordinary message.
    reply = TeamMcp::handle(member, callMsg({{QStringLiteral("to"), QStringLiteral("tester")},
                                             {QStringLiteral("body"), QStringLiteral("x")},
                                             {QStringLiteral("fresh"), QStringLiteral("false")}}));
    QVERIFY(!isError(reply));
    // The remote script carries the same check.
    QVERIFY(TeamMcp::nodeScript(member).contains(QStringLiteral("only `orchestrator` can use `fresh`")));

    QVERIFY(AcpTeamWire::fresh({{QStringLiteral("fresh"), true}}));
    QVERIFY(AcpTeamWire::fresh({{QStringLiteral("fresh"), QStringLiteral(" True")}}));
    QVERIFY(!AcpTeamWire::fresh({{QStringLiteral("fresh"), false}}));
    QVERIFY(!AcpTeamWire::fresh({}));
}

void TestAcpTeam::mcp_freshNodeScriptParity()
{
    const QString node = QStandardPaths::findExecutable(QStringLiteral("node"));
    if (node.isEmpty())
        QSKIP("node is not on PATH");
    auto runScript = [&node](const TeamMcp::Config &cfg, const QList<QJsonObject> &reqs) {
        QHash<int, QJsonObject> replies;
        QProcess proc;
        proc.start(node, {QStringLiteral("-e"), TeamMcp::nodeScript(cfg)});
        if (!proc.waitForStarted(10000))
            return replies;
        for (const QJsonObject &r : reqs)
            proc.write(QJsonDocument(r).toJson(QJsonDocument::Compact) + '\n');
        proc.closeWriteChannel();
        if (!proc.waitForFinished(10000))
            return replies;
        for (const QByteArray &line : proc.readAllStandardOutput().trimmed().split('\n')) {
            if (line.trimmed().isEmpty())
                continue;
            const QJsonObject o = QJsonDocument::fromJson(line).object();
            replies.insert(o.value(QStringLiteral("id")).toInt(), o);
        }
        return replies;
    };
    auto req = [](int id, const QString &method, const QJsonObject &params = {}) {
        return QJsonObject{{QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                           {QStringLiteral("id"), id},
                           {QStringLiteral("method"), method},
                           {QStringLiteral("params"), params}};
    };
    auto callParams = [](const QJsonValue &args) {
        return QJsonObject{{QStringLiteral("name"), QStringLiteral("send_message")},
                           {QStringLiteral("arguments"), args}};
    };

    const TeamMcp::Config orch = TeamMcp::configFromArgs("orchestrator", "backend,tester");
    const auto orchOut = runScript(
        orch,
        {req(1, QStringLiteral("tools/list")),
         req(2, QStringLiteral("tools/call"),
             callParams(QJsonObject{{QStringLiteral("to"), QStringLiteral("tester")},
                                    {QStringLiteral("body"), QStringLiteral("New")},
                                    {QStringLiteral("fresh"), true}})),
         req(3, QStringLiteral("tools/call"),
             callParams(QJsonObject{{QStringLiteral("to"), QStringLiteral("tester")},
                                    {QStringLiteral("body"), QStringLiteral("New")},
                                    {QStringLiteral("fresh"), QStringLiteral(" True ")}})),
         req(4, QStringLiteral("tools/call"),
             callParams(QJsonObject{{QStringLiteral("to"), QStringLiteral("orchestrator")},
                                    {QStringLiteral("body"), QStringLiteral("x")},
                                    {QStringLiteral("fresh"), true}}))});
    QCOMPARE(orchOut.size(), 4);
    QVERIFY(orchOut.value(1).value(QStringLiteral("result")).toObject().value(QStringLiteral("tools")).toArray()
                .first().toObject().value(QStringLiteral("inputSchema")).toObject()
                .value(QStringLiteral("properties")).toObject().contains(QStringLiteral("fresh")));
    QVERIFY(!isError(orchOut.value(2)));
    QVERIFY(!isError(orchOut.value(3)));
    QVERIFY(isError(orchOut.value(4)));
    QVERIFY(replyText(orchOut.value(4)).contains(QStringLiteral("yourself")));

    const TeamMcp::Config member = TeamMcp::configFromArgs("backend", "orchestrator,tester");
    const auto memberOut = runScript(
        member,
        {req(1, QStringLiteral("tools/list")),
         req(2, QStringLiteral("tools/call"),
             callParams(QJsonObject{{QStringLiteral("to"), QStringLiteral("tester")},
                                    {QStringLiteral("body"), QStringLiteral("x")},
                                    {QStringLiteral("fresh"), true}})),
         req(3, QStringLiteral("tools/call"),
             callParams(QJsonObject{{QStringLiteral("to"), QStringLiteral("orchestrator")},
                                    {QStringLiteral("body"), QStringLiteral("x")},
                                    {QStringLiteral("fresh"), QStringLiteral(" TRUE ")}})),
         req(4, QStringLiteral("tools/call"),
             callParams(QStringLiteral("{\"to\":\"tester\",\"body\":\"x\",\"fresh\":true}"))),
         req(5, QStringLiteral("tools/call"),
             callParams(QJsonObject{{QStringLiteral("to"), QStringLiteral("tester")},
                                    {QStringLiteral("body"), QStringLiteral("x")},
                                    {QStringLiteral("fresh"), QStringLiteral("false")}}))});
    QCOMPARE(memberOut.size(), 5);
    QVERIFY(!memberOut.value(1).value(QStringLiteral("result")).toObject().value(QStringLiteral("tools")).toArray()
                 .first().toObject().value(QStringLiteral("inputSchema")).toObject()
                 .value(QStringLiteral("properties")).toObject().contains(QStringLiteral("fresh")));
    QVERIFY(isError(memberOut.value(2)));
    QVERIFY(replyText(memberOut.value(2)).contains(QStringLiteral("only `orchestrator`")));
    QVERIFY(isError(memberOut.value(3)));
    QVERIFY(replyText(memberOut.value(3)).contains(QStringLiteral("only `orchestrator`")));
    QVERIFY(isError(memberOut.value(4)));
    QVERIFY(replyText(memberOut.value(4)).contains(QStringLiteral("only `orchestrator`")));
    QVERIFY(!isError(memberOut.value(5)));
}

void TestAcpTeam::wire_detectsEveryAgentShape()
{
    const QJsonObject args{{QStringLiteral("to"), QStringLiteral("tester")}, {QStringLiteral("body"), QStringLiteral("hi")}};
    // Claude Code.
    QVERIFY(AcpTeamWire::isSendMessageCall(QString(), QStringLiteral("mcp__team__send_message"), args));
    // Codex.
    const QJsonObject codex{{QStringLiteral("server"), QStringLiteral("team")},
                            {QStringLiteral("tool"), QStringLiteral("send_message")},
                            {QStringLiteral("arguments"), args}};
    QVERIFY(AcpTeamWire::isSendMessageCall(QString(), QStringLiteral("team.send_message"), codex));
    QCOMPARE(AcpTeamWire::recipient(AcpTeamWire::arguments(codex)), QStringLiteral("tester"));
    // omp device write.
    const QJsonObject omp{{QStringLiteral("path"), QStringLiteral("xd://mcp__team_send_message")},
                          {QStringLiteral("content"), QStringLiteral("{\"to\":\"backend\",\"body\":\"x\"}")}};
    QVERIFY(AcpTeamWire::isSendMessageCall(QStringLiteral("write"), QStringLiteral("Write"), omp));
    QCOMPARE(AcpTeamWire::recipient(AcpTeamWire::arguments(omp)), QStringLiteral("backend"));
    // Not ours.
    QVERIFY(!AcpTeamWire::isSendMessageCall(QStringLiteral("SendMessage"), QStringLiteral("SendMessage"), args));
    QVERIFY(!AcpTeamWire::isSendMessageCall(QString(), QStringLiteral("mcp__myteam__send_message"), args));
    QVERIFY(!AcpTeamWire::isSendMessageCall(QStringLiteral("read"), QStringLiteral("Read"),
                                            {{QStringLiteral("path"), QStringLiteral("xd://mcp__team_send_message")}}));
}

void TestAcpTeam::wire_freshAcrossAgentShapes()
{
    // Claude Code: direct rawInput.
    const QJsonObject claude{{QStringLiteral("to"), QStringLiteral("tester")},
                             {QStringLiteral("body"), QStringLiteral("Fresh job")},
                             {QStringLiteral("fresh"), true}};
    QVERIFY(AcpTeamWire::fresh(AcpTeamWire::arguments(claude)));
    // Codex: nested arguments object.
    const QJsonObject codex{{QStringLiteral("server"), QStringLiteral("team")},
                            {QStringLiteral("tool"), QStringLiteral("send_message")},
                            {QStringLiteral("arguments"), claude}};
    QVERIFY(AcpTeamWire::fresh(AcpTeamWire::arguments(codex)));
    // omp: JSON string inside `content`.
    const QJsonObject omp{{QStringLiteral("path"), QStringLiteral("xd://mcp__team_send_message")},
                          {QStringLiteral("content"),
                           QStringLiteral("{\"to\":\"backend\",\"body\":\"Fresh\",\"fresh\":true}")}};
    QVERIFY(AcpTeamWire::fresh(AcpTeamWire::arguments(omp)));
}

void TestAcpTeam::router_deliversBatchAndOwesReply()
{
    AcpTeamRouter r(sampleTeam());
    auto out = r.send(QStringLiteral("orchestrator"), QStringLiteral("backend"), QStringLiteral("Build the API"), kNow);
    QVERIFY(out.error.isEmpty());
    QCOMPARE(out.wake, QStringList{QStringLiteral("backend")});
    r.send(QStringLiteral("tester"), QStringLiteral("backend"), QStringLiteral("Which port?"), kNow);
    QVERIFY(r.hasDeliverable(QStringLiteral("backend")));
    QCOMPARE(r.pending(QStringLiteral("backend")), 2);
    QCOMPARE(r.totalPending(), 2);

    const auto d = r.takeDelivery(QStringLiteral("backend"));
    QVERIFY(d);
    QCOMPARE(d->count, 2);
    QCOMPARE(d->senders, (QStringList{QStringLiteral("orchestrator"), QStringLiteral("tester")}));
    QVERIFY(d->display.contains(QStringLiteral("Message from `orchestrator`:\nBuild the API")));
    QVERIFY(d->display.contains(QStringLiteral("Message from `tester`:\nWhich port?")));
    QVERIFY(!d->display.contains(QStringLiteral("NotepadAI note")));
    QVERIFY(d->wire.startsWith(d->display));
    QVERIFY(d->wire.contains(QStringLiteral("NotepadAI note")));
    QVERIFY(r.inTurn(QStringLiteral("backend")));
    QVERIFY(!r.hasDeliverable(QStringLiteral("backend")));
    QVERIFY(!r.takeDelivery(QStringLiteral("backend")));
}

void TestAcpTeam::router_replyCancelsAutoReply()
{
    AcpTeamRouter r(sampleTeam());
    r.send(QStringLiteral("orchestrator"), QStringLiteral("backend"), QStringLiteral("Build"), kNow);
    r.takeDelivery(QStringLiteral("backend"));
    r.send(QStringLiteral("backend"), QStringLiteral("orchestrator"), QStringLiteral("Done"), kNow);
    const auto out = r.turnEnded(QStringLiteral("backend"), AcpTeamRouter::TurnEnd::Completed,
                                 QStringLiteral("All good"), kNow);
    QVERIFY(out.sent.isEmpty());
    QVERIFY(!r.inTurn(QStringLiteral("backend")));
    QCOMPARE(r.pending(QStringLiteral("orchestrator")), 1);
}

void TestAcpTeam::router_autoReplyWhenNoMessageBack()
{
    // Only the orchestrator hears automatically, even about a member's message.
    AcpTeamRouter r(sampleTeam());
    r.send(QStringLiteral("orchestrator"), QStringLiteral("backend"), QStringLiteral("Build"), kNow);
    r.send(QStringLiteral("tester"), QStringLiteral("backend"), QStringLiteral("Port?"), kNow);
    const auto delivered = r.takeDelivery(QStringLiteral("backend"));
    QVERIFY(delivered->wire.contains(QStringLiteral("then your last reply is sent to `orchestrator`")));
    auto out = r.turnEnded(QStringLiteral("backend"), AcpTeamRouter::TurnEnd::Completed,
                           QStringLiteral("Built the API on 8080."), kNow);
    QCOMPARE(out.sent.size(), 1);
    QCOMPARE(out.sent.first().to, QStringLiteral("orchestrator"));
    QVERIFY(out.sent.first().autoReply);
    QCOMPARE(out.sent.first().body, QStringLiteral("(The turn answered messages from `orchestrator`, `tester`.)\n"
                                                   "Built the API on 8080."));
    QCOMPARE(out.wake, QStringList{QStringLiteral("orchestrator")});
    QVERIFY(!r.hasDeliverable(QStringLiteral("tester")));
    const auto d = r.takeDelivery(QStringLiteral("orchestrator"));
    QVERIFY(d->display.startsWith(QStringLiteral("Auto reply from `backend`")));

    // A member-only turn reports to the orchestrator too.
    r.send(QStringLiteral("tester"), QStringLiteral("backend"), QStringLiteral("Port?"), kNow);
    r.takeDelivery(QStringLiteral("backend"));
    out = r.turnEnded(QStringLiteral("backend"), AcpTeamRouter::TurnEnd::Completed, QStringLiteral("8080"), kNow);
    QCOMPARE(out.sent.size(), 1);
    QCOMPARE(out.sent.first().to, QStringLiteral("orchestrator"));
    QVERIFY(!r.hasDeliverable(QStringLiteral("tester")));

    // Any message sent during the turn, to anyone, counts as reporting.
    r.send(QStringLiteral("orchestrator"), QStringLiteral("backend"), QStringLiteral("Build more"), kNow);
    r.takeDelivery(QStringLiteral("backend"));
    r.send(QStringLiteral("backend"), QStringLiteral("tester"), QStringLiteral("Please test"), kNow);
    out = r.turnEnded(QStringLiteral("backend"), AcpTeamRouter::TurnEnd::Completed, QStringLiteral("x"), kNow);
    QVERIFY(out.sent.isEmpty());
    QVERIFY(!r.inTurn(QStringLiteral("backend")));
}

void TestAcpTeam::router_autoReplyOnCancelAndExit()
{
    AcpTeamRouter r(sampleTeam());
    r.send(QStringLiteral("orchestrator"), QStringLiteral("backend"), QStringLiteral("Build"), kNow);
    r.takeDelivery(QStringLiteral("backend"));
    auto out = r.turnEnded(QStringLiteral("backend"), AcpTeamRouter::TurnEnd::Cancelled, QString(), kNow);
    QCOMPARE(out.sent.size(), 1);
    QVERIFY(out.sent.first().body.contains(QStringLiteral("cancelled")));

    r.send(QStringLiteral("orchestrator"), QStringLiteral("tester"), QStringLiteral("Test"), kNow);
    r.takeDelivery(QStringLiteral("tester"));
    out = r.sessionGone(QStringLiteral("tester"), kNow);
    QCOMPARE(out.sent.size(), 1);
    QVERIFY(out.sent.first().body.contains(QStringLiteral("stopped")));
}

void TestAcpTeam::router_autoReplyOwesNothingBack()
{
    // backend asks tester, whose turn ends without sending anything: the auto
    // reply goes to the orchestrator (never to backend), and owes nothing back.
    AcpTeamRouter r(sampleTeam(0));
    r.send(QStringLiteral("backend"), QStringLiteral("tester"), QStringLiteral("Port?"), kNow);
    r.takeDelivery(QStringLiteral("tester"));
    auto out = r.turnEnded(QStringLiteral("tester"), AcpTeamRouter::TurnEnd::Completed, QStringLiteral("8080"), kNow);
    QCOMPARE(out.sent.size(), 1);
    QCOMPARE(out.sent.first().to, QStringLiteral("orchestrator"));
    QCOMPARE(out.sent.first().body, QStringLiteral("(The turn answered messages from `backend`.)\n8080"));
    QVERIFY(!r.hasDeliverable(QStringLiteral("backend")));
    const auto d = r.takeDelivery(QStringLiteral("orchestrator"));
    QVERIFY(d);
    QCOMPARE(d->senders, QStringList{QStringLiteral("tester")});
    QVERIFY(!d->wire.contains(QStringLiteral("Answer with send_message")));
    out = r.turnEnded(QStringLiteral("orchestrator"), AcpTeamRouter::TurnEnd::Completed, QStringLiteral("OK."), kNow);
    QVERIFY(out.sent.isEmpty());
    QVERIFY(out.wake.isEmpty());
    QVERIFY(!r.hasDeliverable(QStringLiteral("tester")));
}

void TestAcpTeam::router_orchestratorNeverAutoReplies()
{
    // A member reports to the orchestrator, whose turn answers only the user:
    // the member gets nothing back automatically, for any kind of turn end.
    AcpTeamRouter r(sampleTeam(0));
    for (const auto end : {AcpTeamRouter::TurnEnd::Completed, AcpTeamRouter::TurnEnd::Cancelled,
                           AcpTeamRouter::TurnEnd::Failed}) {
        r.send(QStringLiteral("backend"), QStringLiteral("orchestrator"), QStringLiteral("Done."), kNow);
        const auto d = r.takeDelivery(QStringLiteral("orchestrator"));
        QVERIFY(d);
        QCOMPARE(d->senders, QStringList{QStringLiteral("backend")});
        QVERIFY(!d->wire.contains(QStringLiteral("Answer with send_message")));
        QVERIFY(d->wire.contains(QStringLiteral("goes to the user only")));
        QVERIFY(r.inTurn(QStringLiteral("orchestrator")));
        const auto out = r.turnEnded(QStringLiteral("orchestrator"), end, QStringLiteral("Thanks, user."), kNow);
        QVERIFY(out.sent.isEmpty());
        QVERIFY(out.wake.isEmpty());
        QVERIFY(!r.inTurn(QStringLiteral("orchestrator")));
        QVERIFY(!r.hasDeliverable(QStringLiteral("backend")));
    }
    r.send(QStringLiteral("backend"), QStringLiteral("orchestrator"), QStringLiteral("Done."), kNow);
    r.takeDelivery(QStringLiteral("orchestrator"));
    QVERIFY(r.sessionGone(QStringLiteral("orchestrator"), kNow).sent.isEmpty());

    // The briefing says so to both sides.
    QVERIFY(r.preamble(QStringLiteral("backend")).contains(QStringLiteral("Nothing else is ever sent automatically")));
    QVERIFY(r.preamble(QStringLiteral("orchestrator")).contains(QStringLiteral("is sent to `orchestrator`")));
}

void TestAcpTeam::router_turnEndedWithoutTurnDoesNothing()
{
    AcpTeamRouter r(sampleTeam());
    const auto out = r.turnEnded(QStringLiteral("backend"), AcpTeamRouter::TurnEnd::Completed, QStringLiteral("x"), kNow);
    QVERIFY(out.sent.isEmpty());
    QVERIFY(out.wake.isEmpty());
}

void TestAcpTeam::router_passiveNoteRidesNextDelivery()
{
    AcpTeamRouter r(sampleTeam());
    r.addNote(QStringLiteral("orchestrator"), QStringLiteral("`backend` started fresh."), kNow);
    QVERIFY(!r.hasDeliverable(QStringLiteral("orchestrator")));
    QVERIFY(!r.takeDelivery(QStringLiteral("orchestrator")));
    r.send(QStringLiteral("backend"), QStringLiteral("orchestrator"), QStringLiteral("Hi"), kNow);
    const auto d = r.takeDelivery(QStringLiteral("orchestrator"));
    QVERIFY(d);
    QCOMPARE(d->count, 1);
    QVERIFY(d->display.contains(QStringLiteral("Note from `notepadai`:\n`backend` started fresh.")));
    QCOMPARE(d->senders, QStringList{QStringLiteral("backend")});
}

void TestAcpTeam::router_pendingSenders()
{
    AcpTeamRouter r(sampleTeam());
    QVERIFY(r.pendingSenders(QStringLiteral("backend")).isEmpty());
    r.send(QStringLiteral("orchestrator"), QStringLiteral("backend"), QStringLiteral("a"), kNow);
    r.send(QStringLiteral("tester"), QStringLiteral("backend"), QStringLiteral("b"), kNow);
    r.send(QStringLiteral("orchestrator"), QStringLiteral("backend"), QStringLiteral("c"), kNow);
    r.addNote(QStringLiteral("backend"), QStringLiteral("note"), kNow);
    QCOMPARE(r.pendingSenders(QStringLiteral("backend")),
             (QStringList{QStringLiteral("orchestrator"), QStringLiteral("tester")}));
}

void TestAcpTeam::router_loopNoticeEveryN()
{
    AcpTeamRouter r(sampleTeam(3));
    r.send(QStringLiteral("backend"), QStringLiteral("tester"), QStringLiteral("1"), kNow);
    r.send(QStringLiteral("tester"), QStringLiteral("backend"), QStringLiteral("2"), kNow);
    const auto out = r.send(QStringLiteral("backend"), QStringLiteral("tester"), QStringLiteral("3"), kNow);
    QCOMPARE(out.sent.size(), 1);
    QCOMPARE(out.sent.first().from, QStringLiteral("notepadai"));
    QCOMPARE(out.sent.first().to, QStringLiteral("orchestrator"));
    QVERIFY(out.sent.first().body.contains(QStringLiteral("backend ↔ tester: 3")));
    QVERIFY(out.wake.contains(QStringLiteral("orchestrator")));
    QCOMPARE(r.sinceUser(), 3);
    // The notice itself is not counted.
    r.send(QStringLiteral("backend"), QStringLiteral("tester"), QStringLiteral("4"), kNow);
    r.send(QStringLiteral("backend"), QStringLiteral("tester"), QStringLiteral("5"), kNow);
    QCOMPARE(r.send(QStringLiteral("backend"), QStringLiteral("tester"), QStringLiteral("6"), kNow).sent.size(), 1);
}

void TestAcpTeam::router_sendNoticeStartsATurnAndCountsNothing()
{
    AcpTeamRouter r(sampleTeam());
    const auto out = r.sendNotice(QStringLiteral("orchestrator"), QStringLiteral("a command may be stuck"), kNow);
    QCOMPARE(out.wake, QStringList{QStringLiteral("orchestrator")});
    QVERIFY(r.hasDeliverable(QStringLiteral("orchestrator")));
    QCOMPARE(r.sinceUser(), 0);
    const auto delivery = r.takeDelivery(QStringLiteral("orchestrator"));
    QVERIFY(delivery);
    QVERIFY(delivery->wire.contains(QStringLiteral("a command may be stuck")));
    QVERIFY(!r.sendNotice(QStringLiteral("nobody"), QStringLiteral("x"), kNow).error.isEmpty());
}

void TestAcpTeam::router_loopNoticeOffAndUserReset()
{
    AcpTeamRouter off(sampleTeam(0));
    for (int i = 0; i < 10; ++i)
        QVERIFY(off.send(QStringLiteral("backend"), QStringLiteral("tester"), QStringLiteral("x"), kNow).sent.isEmpty());

    AcpTeamRouter r(sampleTeam(2));
    r.send(QStringLiteral("backend"), QStringLiteral("tester"), QStringLiteral("1"), kNow);
    r.noteUserPrompt();
    QVERIFY(r.send(QStringLiteral("backend"), QStringLiteral("tester"), QStringLiteral("2"), kNow).sent.isEmpty());
    QCOMPARE(r.send(QStringLiteral("backend"), QStringLiteral("tester"), QStringLiteral("3"), kNow).sent.size(), 1);
}

void TestAcpTeam::router_refusesBadSends()
{
    AcpTeamRouter r(sampleTeam());
    QVERIFY(!r.send(QStringLiteral("backend"), QStringLiteral("backend"), QStringLiteral("x"), kNow).error.isEmpty());
    QVERIFY(!r.send(QStringLiteral("backend"), QStringLiteral("docs"), QStringLiteral("x"), kNow).error.isEmpty());
    QVERIFY(!r.send(QStringLiteral("stranger"), QStringLiteral("backend"), QStringLiteral("x"), kNow).error.isEmpty());
    QVERIFY(!r.send(QStringLiteral("backend"), QStringLiteral("tester"), QStringLiteral(" "), kNow).error.isEmpty());
    QCOMPARE(r.totalPending(), 0);
    QVERIFY(r.log().isEmpty());
}

void TestAcpTeam::router_preambles()
{
    const AcpTeam::Definition team = sampleTeam();
    const QString orch = AcpTeamRouter::orchestratorPreamble(team);
    QVERIFY(orch.contains(QStringLiteral("orchestrator of the team \"Web\"")));
    QVERIFY(orch.contains(QStringLiteral("Ship small changes.")));
    QVERIFY(orch.contains(QStringLiteral("- `backend`: Writes the server code")));
    QVERIFY(orch.contains(QStringLiteral("send_message")));
    const QString member = AcpTeamRouter::memberPreamble(team, QStringLiteral("tester"));
    QVERIFY(member.contains(QStringLiteral("You are `tester`")));
    QVERIFY(member.contains(QStringLiteral("Writes and runs tests")));
    QVERIFY(member.contains(QStringLiteral("- `backend`:")));
    QVERIFY(!member.contains(QStringLiteral("- `tester`:")));
    QVERIFY(!member.contains(QStringLiteral("Ship small changes."))); // the orchestrator's briefing
    QVERIFY(member.contains(QStringLiteral("never talk to the user")));
}

void TestAcpTeam::router_preamblesKeepMultiLineJobs()
{
    AcpTeam::Definition team = sampleTeam();
    team.members[0].job = QStringLiteral("Writes the server code.\n- owns /api\n\n- reviews SQL  \n");
    const QString orch = AcpTeamRouter::orchestratorPreamble(team);
    QVERIFY2(orch.contains(QStringLiteral("- `backend`: Writes the server code.\n  - owns /api\n  - reviews SQL\n- `tester`:")),
             qPrintable(orch));
    const QString self = AcpTeamRouter::memberPreamble(team, QStringLiteral("backend"));
    QVERIFY2(self.contains(QStringLiteral("Your job:\nWrites the server code.\n- owns /api\n- reviews SQL\n\n")),
             qPrintable(self));
    // A one-line job stays on the "Your job:" line.
    QVERIFY(AcpTeamRouter::memberPreamble(team, QStringLiteral("tester"))
                .contains(QStringLiteral("Your job: Writes and runs tests")));
}

void TestAcpTeam::router_summary()
{
    QCOMPARE(AcpTeamWire::summaryOf(QStringLiteral("Message from `backend`:\nhi")),
             QStringLiteral("Message from backend"));
    QCOMPARE(AcpTeamWire::summaryOf(QStringLiteral("Message from `a`:\nx\n\nAuto reply from `b` (its turn…):\ny\n\n"
                                                     "Message from `a`:\nz")),
             QStringLiteral("3 messages from a, b"));
}

void TestAcpTeam::router_freshMarksResetAndLogs()
{
    AcpTeamRouter r(sampleTeam());
    const auto out = r.send(QStringLiteral("orchestrator"), QStringLiteral("backend"), QStringLiteral("Unrelated job"),
                            kNow, /*fresh=*/true);
    QVERIFY(out.error.isEmpty());
    QCOMPARE(out.reset, QStringList{QStringLiteral("backend")});
    QCOMPARE(out.wake, QStringList{QStringLiteral("backend")});
    QVERIFY(r.resetDue(QStringLiteral("backend")));
    QVERIFY(r.log().constLast().fresh);
    QVERIFY(r.hasDeliverable(QStringLiteral("backend")));
    QVERIFY(r.takeReset(QStringLiteral("backend")));
    QVERIFY(!r.resetDue(QStringLiteral("backend")));
    QVERIFY(!r.takeReset(QStringLiteral("backend")));
    // An ordinary message neither flags nor resets.
    const auto plain = r.send(QStringLiteral("orchestrator"), QStringLiteral("tester"), QStringLiteral("x"), kNow);
    QVERIFY(plain.reset.isEmpty());
    QVERIFY(!r.resetDue(QStringLiteral("tester")));
    QVERIFY(!r.log().constLast().fresh);
    // The orchestrator's briefing tells it about `fresh`; members' do not.
    QVERIFY(AcpTeamRouter::orchestratorPreamble(sampleTeam()).contains(QStringLiteral("`fresh: true`")));
    QVERIFY(!AcpTeamRouter::memberPreamble(sampleTeam(), QStringLiteral("backend")).contains(QStringLiteral("fresh")));
}

void TestAcpTeam::router_freshWaitsForTurnAndKeepsOrder()
{
    AcpTeamRouter r(sampleTeam());
    // backend is in a team turn the orchestrator started.
    r.send(QStringLiteral("orchestrator"), QStringLiteral("backend"), QStringLiteral("Old job"), kNow);
    QVERIFY(r.takeDelivery(QStringLiteral("backend")));
    QVERIFY(r.inTurn(QStringLiteral("backend")));
    // Mid-turn: a tester message, then the orchestrator's fresh job.
    r.send(QStringLiteral("tester"), QStringLiteral("backend"), QStringLiteral("First"), kNow);
    r.send(QStringLiteral("orchestrator"), QStringLiteral("backend"), QStringLiteral("Second"), kNow, true);
    QVERIFY(r.resetDue(QStringLiteral("backend")));
    QVERIFY(r.inTurn(QStringLiteral("backend"))); // the reset waits for the turn
    // The old turn still owes the orchestrator its auto reply.
    const auto ended = r.turnEnded(QStringLiteral("backend"), AcpTeamRouter::TurnEnd::Completed,
                                   QStringLiteral("Old job done"), kNow);
    QCOMPARE(ended.sent.size(), 1);
    QVERIFY(ended.sent.first().autoReply);
    QCOMPARE(ended.sent.first().to, QStringLiteral("orchestrator"));
    // The reset is still due, and the session closing loses nothing.
    QVERIFY(r.resetDue(QStringLiteral("backend")));
    r.sessionGone(QStringLiteral("backend"), kNow);
    QVERIFY(r.takeReset(QStringLiteral("backend")));
    QCOMPARE(r.pending(QStringLiteral("backend")), 2);
    const auto d = r.takeDelivery(QStringLiteral("backend"));
    QVERIFY(d);
    const qsizetype first = d->display.indexOf(QStringLiteral("First"));
    const qsizetype second = d->display.indexOf(QStringLiteral("Second"));
    QVERIFY(first >= 0 && second > first);
}

void TestAcpTeam::router_freshRefused()
{
    AcpTeamRouter r(sampleTeam());
    QVERIFY(!r.send(QStringLiteral("tester"), QStringLiteral("backend"), QStringLiteral("x"), kNow, true).error.isEmpty());
    QVERIFY(!r.send(QStringLiteral("backend"), QStringLiteral("orchestrator"), QStringLiteral("x"), kNow, true)
                 .error.isEmpty());
    QVERIFY(!r.resetDue(QStringLiteral("backend")));
    QCOMPARE(r.totalPending(), 0);
    QVERIFY(r.log().isEmpty());
    // New chat without a message: members only.
    QVERIFY(!r.requestReset(QStringLiteral("orchestrator")));
    QVERIFY(!r.requestReset(QStringLiteral("docs")));
    QVERIFY(r.requestReset(QStringLiteral("tester")));
    QVERIFY(r.resetDue(QStringLiteral("tester")));
    QVERIFY(!r.hasDeliverable(QStringLiteral("tester")));
}

void TestAcpTeam::router_freshEdgeCases()
{
    AcpTeamRouter r(sampleTeam());
    // Orchestrator fresh to self, and notepadai fresh to anyone, are refused.
    QVERIFY(!r.send(QStringLiteral("orchestrator"), QStringLiteral("orchestrator"), QStringLiteral("x"), kNow, true)
                 .error.isEmpty());
    QVERIFY(!r.send(QStringLiteral("notepadai"), QStringLiteral("backend"), QStringLiteral("x"), kNow, true)
                 .error.isEmpty());
    QVERIFY(!r.send(QStringLiteral("notepadai"), QStringLiteral("orchestrator"), QStringLiteral("x"), kNow, true)
                 .error.isEmpty());
    QVERIFY(!r.resetDue(QStringLiteral("backend")));
    QVERIFY(r.log().isEmpty());

    // Two fresh messages + a normal follow-up before reset: one reset, order kept.
    QVERIFY(r.send(QStringLiteral("orchestrator"), QStringLiteral("backend"), QStringLiteral("M1"), kNow, true)
                .error.isEmpty());
    QVERIFY(r.send(QStringLiteral("orchestrator"), QStringLiteral("backend"), QStringLiteral("M2"), kNow, true)
                .error.isEmpty());
    QVERIFY(r.send(QStringLiteral("tester"), QStringLiteral("backend"), QStringLiteral("M3"), kNow)
                .error.isEmpty());
    QVERIFY(r.resetDue(QStringLiteral("backend")));
    QCOMPARE(r.log().size(), 3);
    QVERIFY(r.log().at(0).fresh);
    QVERIFY(r.log().at(1).fresh);
    QVERIFY(!r.log().at(2).fresh);
    QCOMPARE(r.sinceUser(), 3);
    QVERIFY(r.takeReset(QStringLiteral("backend")));
    QVERIFY(!r.resetDue(QStringLiteral("backend")));
    const auto d = r.takeDelivery(QStringLiteral("backend"));
    QVERIFY(d);
    QCOMPARE(d->count, 3);
    const qsizetype m1 = d->display.indexOf(QStringLiteral("M1"));
    const qsizetype m2 = d->display.indexOf(QStringLiteral("M2"));
    const qsizetype m3 = d->display.indexOf(QStringLiteral("M3"));
    QVERIFY(m1 >= 0 && m2 > m1 && m3 > m2);

    // Cancelled / failed old turn with fresh pending: auto reply still goes out and reset stays due.
    QVERIFY(r.send(QStringLiteral("orchestrator"), QStringLiteral("backend"), QStringLiteral("AfterCancel"), kNow, true)
                .error.isEmpty());
    const auto cancelled = r.turnEnded(QStringLiteral("backend"), AcpTeamRouter::TurnEnd::Cancelled, QString(), kNow);
    QCOMPARE(cancelled.sent.size(), 1); // only the orchestrator, naming both senders
    QCOMPARE(cancelled.sent.first().to, QStringLiteral("orchestrator"));
    QVERIFY(cancelled.sent.first().body.startsWith(
        QStringLiteral("(The turn answered messages from `orchestrator`, `tester`.)\n")));
    QVERIFY(r.resetDue(QStringLiteral("backend")));
    QVERIFY(r.takeReset(QStringLiteral("backend")));
    const auto afterCancel = r.takeDelivery(QStringLiteral("backend"));
    QVERIFY(afterCancel);
    QVERIFY(afterCancel->display.contains(QStringLiteral("AfterCancel")));

    // Failed old turn with fresh pending: auto reply still carries error and reset stays due.
    QVERIFY(r.send(QStringLiteral("orchestrator"), QStringLiteral("backend"), QStringLiteral("AfterFail"), kNow, true)
                .error.isEmpty());
    const auto failed = r.turnEnded(QStringLiteral("backend"), AcpTeamRouter::TurnEnd::Failed,
                                    QStringLiteral("boom"), kNow);
    QCOMPARE(failed.sent.size(), 1);
    QCOMPARE(failed.sent.first().to, QStringLiteral("orchestrator"));
    QVERIFY(failed.sent.first().body.contains(QStringLiteral("boom")));
    QVERIFY(r.resetDue(QStringLiteral("backend")));
    QVERIFY(r.takeReset(QStringLiteral("backend")));
    const auto afterFail = r.takeDelivery(QStringLiteral("backend"));
    QVERIFY(afterFail);
    QVERIFY(afterFail->display.contains(QStringLiteral("AfterFail")));

    // requestReset twice is idempotent and preserves subsequent messages.
    AcpTeamRouter r2(sampleTeam());
    QVERIFY(r2.requestReset(QStringLiteral("tester")));
    QVERIFY(r2.requestReset(QStringLiteral("tester")));
    QVERIFY(r2.resetDue(QStringLiteral("tester")));
    QVERIFY(!r2.hasDeliverable(QStringLiteral("tester")));
    QVERIFY(r2.send(QStringLiteral("orchestrator"), QStringLiteral("tester"), QStringLiteral("Go"), kNow)
                .error.isEmpty());
    QVERIFY(r2.resetDue(QStringLiteral("tester")));
    QVERIFY(r2.hasDeliverable(QStringLiteral("tester")));
    QVERIFY(r2.takeReset(QStringLiteral("tester")));
    QVERIFY(!r2.resetDue(QStringLiteral("tester")));
    const auto go = r2.takeDelivery(QStringLiteral("tester"));
    QVERIFY(go);
    QVERIFY(go->display.contains(QStringLiteral("Go")));
}

void TestAcpTeam::router_startOverClearsEverything()
{
    AcpTeamRouter r(sampleTeam());
    // Put backend in a team turn that owes orchestrator an auto reply.
    r.send(QStringLiteral("orchestrator"), QStringLiteral("backend"), QStringLiteral("Old task"), kNow);
    QVERIFY(r.takeDelivery(QStringLiteral("backend")));
    QVERIFY(r.inTurn(QStringLiteral("backend")));

    // Queue waiting messages for both a member and orchestrator, plus pending resets.
    r.send(QStringLiteral("tester"), QStringLiteral("orchestrator"), QStringLiteral("Status"), kNow);
    r.send(QStringLiteral("orchestrator"), QStringLiteral("backend"), QStringLiteral("Next fresh"), kNow, true);
    r.send(QStringLiteral("backend"), QStringLiteral("tester"), QStringLiteral("Check"), kNow);
    QVERIFY(r.requestReset(QStringLiteral("tester")));
    QCOMPARE(r.totalPending(), 3);
    QVERIFY(r.sinceUser() > 0);
    QVERIFY(r.resetDue(QStringLiteral("backend")));
    QVERIFY(r.resetDue(QStringLiteral("tester")));

    const int dropped = r.startOver(kNow + 50);
    QCOMPARE(dropped, 3);
    QCOMPARE(r.totalPending(), 0);
    QCOMPARE(r.pending(QStringLiteral("orchestrator")), 0);
    QCOMPARE(r.pending(QStringLiteral("backend")), 0);
    QCOMPARE(r.pending(QStringLiteral("tester")), 0);
    QVERIFY(!r.inTurn(QStringLiteral("backend")));
    QVERIFY(!r.inTurn(QStringLiteral("orchestrator")));
    QVERIFY(!r.resetDue(QStringLiteral("backend")));
    QVERIFY(!r.resetDue(QStringLiteral("tester")));
    QCOMPARE(r.sinceUser(), 0);

    // Late turnEnded / sessionGone from the old turn must not produce auto replies.
    const auto lateEnd = r.turnEnded(QStringLiteral("backend"), AcpTeamRouter::TurnEnd::Completed,
                                     QStringLiteral("Late reply"), kNow + 60);
    QVERIFY(lateEnd.sent.isEmpty());
    QVERIFY(lateEnd.wake.isEmpty());
    const auto lateGone = r.sessionGone(QStringLiteral("backend"), kNow + 60);
    QVERIFY(lateGone.sent.isEmpty());
    QVERIFY(lateGone.wake.isEmpty());

    // Last log entry is a passive NotepadAI notice to orchestrator (log only, not deliverable).
    QVERIFY(!r.log().isEmpty());
    const AcpTeamRouter::Message &last = r.log().constLast();
    QVERIFY(last.notice);
    QVERIFY(last.passive);
    QCOMPARE(last.from, QStringLiteral("notepadai"));
    QCOMPARE(last.to, QStringLiteral("orchestrator"));
    QCOMPARE(last.atMs, kNow + 50);
    QVERIFY(last.body.contains(QStringLiteral("3")));
    QVERIFY(!r.hasDeliverable(QStringLiteral("orchestrator")));
    QVERIFY(!r.takeDelivery(QStringLiteral("orchestrator")));

    // Starting over when nothing is waiting drops 0 and logs without a dropped count.
    QCOMPARE(r.startOver(kNow + 70), 0);
    QVERIFY(r.log().constLast().notice);
    QVERIFY(r.log().constLast().passive);
    QVERIFY(!r.log().constLast().body.contains(QStringLiteral("dropped")));
}

void TestAcpTeam::router_startOverThenNewMessagesFlow()
{
    AcpTeamRouter r(sampleTeam(/*notifyEvery=*/2));
    // Old activity: 2 messages since user (triggers loop notice in orchestrator's inbox),
    // open turn, and queued mail for backend.
    r.send(QStringLiteral("orchestrator"), QStringLiteral("backend"), QStringLiteral("Old"), kNow);
    QVERIFY(r.takeDelivery(QStringLiteral("backend")));
    r.send(QStringLiteral("tester"), QStringLiteral("backend"), QStringLiteral("Queued old"), kNow);
    QCOMPARE(r.startOver(kNow + 10), 2); // Queued old + loop notice

    // New conversation works normally: delivers without old mail or the startOver notice,
    // opens a turn, owes auto reply, and counts loop threshold cleanly from 0.
    const auto out1 = r.send(QStringLiteral("orchestrator"), QStringLiteral("backend"), QStringLiteral("Fresh start"),
                             kNow + 20);
    QVERIFY(out1.error.isEmpty());
    QCOMPARE(out1.wake, QStringList{QStringLiteral("backend")});
    QVERIFY(out1.sent.isEmpty()); // sinceUser == 1, below notifyEvery == 2
    QCOMPARE(r.sinceUser(), 1);

    const auto d = r.takeDelivery(QStringLiteral("backend"));
    QVERIFY(d);
    QCOMPARE(d->count, 1);
    QVERIFY(d->display.contains(QStringLiteral("Fresh start")));
    QVERIFY(!d->display.contains(QStringLiteral("Old")));
    QVERIFY(!d->display.contains(QStringLiteral("started the team over")));
    QVERIFY(r.inTurn(QStringLiteral("backend")));

    const auto ended = r.turnEnded(QStringLiteral("backend"), AcpTeamRouter::TurnEnd::Completed,
                                   QStringLiteral("All done"), kNow + 30);
    QCOMPARE(ended.sent.size(), 2); // auto reply (msg #2) + loop notice at notifyEvery == 2
    QVERIFY(ended.sent.at(0).autoReply);
    QCOMPARE(ended.sent.at(0).to, QStringLiteral("orchestrator"));
    QCOMPARE(ended.sent.at(0).body, QStringLiteral("All done"));
    QVERIFY(ended.sent.at(1).notice);
    QCOMPARE(ended.sent.at(1).to, QStringLiteral("orchestrator"));
    QVERIFY(!r.inTurn(QStringLiteral("backend")));

    const auto orchDelivery = r.takeDelivery(QStringLiteral("orchestrator"));
    QVERIFY(orchDelivery);
    QVERIFY(orchDelivery->display.contains(QStringLiteral("All done")));
    QVERIFY(!orchDelivery->display.contains(QStringLiteral("started the team over")));
}

void TestAcpTeam::router_startOverIgnoresPassiveNotes()
{
    AcpTeamRouter r(sampleTeam());
    // A NotepadAI note (e.g. "the user started `backend` over") is no message anyone waits for.
    r.addNote(QStringLiteral("orchestrator"), QStringLiteral("note"), kNow);
    QCOMPARE(r.totalPending(), 0);
    QCOMPARE(r.startOver(kNow + 1), 0);
    QVERIFY(!r.log().constLast().body.contains(QStringLiteral("dropped")));
    // One waiting message: singular wording.
    r.send(QStringLiteral("orchestrator"), QStringLiteral("backend"), QStringLiteral("x"), kNow + 2);
    QCOMPARE(r.startOver(kNow + 3), 1);
    QVERIFY2(r.log().constLast().body.contains(QStringLiteral("1 undelivered message was dropped")),
             qPrintable(r.log().constLast().body));
}

void TestAcpTeam::wire_agyCallMcpTool()
{
    // agy (Antigravity) calls MCP tools through call_mcp_tool {ServerName, ToolName, Arguments}.
    const QJsonObject agy{{QStringLiteral("ServerName"), QStringLiteral("team")},
                          {QStringLiteral("ToolName"), QStringLiteral("send_message")},
                          {QStringLiteral("Arguments"),
                           QJsonObject{{QStringLiteral("to"), QStringLiteral("orchestrator")},
                                       {QStringLiteral("body"), QStringLiteral("Done")},
                                       {QStringLiteral("fresh"), false}}}};
    QVERIFY(AcpTeamWire::isSendMessageCall(QStringLiteral("call_mcp_tool"), QStringLiteral("MCP Tool send_message"), agy));
    const QJsonObject args = AcpTeamWire::arguments(agy);
    QCOMPARE(AcpTeamWire::recipient(args), QStringLiteral("orchestrator"));
    QCOMPARE(AcpTeamWire::body(args), QStringLiteral("Done"));
    QVERIFY(!AcpTeamWire::fresh(args));

    // Arguments as a JSON string, camelCase keys, and the server left out.
    const QJsonObject stringArgs{{QStringLiteral("serverName"), QStringLiteral("team")},
                                 {QStringLiteral("toolName"), QStringLiteral("send_message")},
                                 {QStringLiteral("arguments"),
                                  QStringLiteral("{\"to\":\"tester\",\"body\":\"go\",\"fresh\":true}")}};
    QVERIFY(AcpTeamWire::isSendMessageCall(QStringLiteral("call_mcp_tool"), QString(), stringArgs));
    QCOMPARE(AcpTeamWire::recipient(AcpTeamWire::arguments(stringArgs)), QStringLiteral("tester"));
    QVERIFY(AcpTeamWire::fresh(AcpTeamWire::arguments(stringArgs)));
    const QJsonObject noServer{{QStringLiteral("ToolName"), QStringLiteral("send_message")},
                               {QStringLiteral("Arguments"), QJsonObject{{QStringLiteral("to"), QStringLiteral("x")}}}};
    QVERIFY(AcpTeamWire::isSendMessageCall(QStringLiteral("call_mcp_tool"), QString(), noServer));

    // Not ours: another server's send_message, our server's other tool, a
    // ToolName on some other tool's input.
    QVERIFY(!AcpTeamWire::isSendMessageCall(
        QStringLiteral("call_mcp_tool"), QStringLiteral("MCP Tool send_message"),
        {{QStringLiteral("ServerName"), QStringLiteral("slack")}, {QStringLiteral("ToolName"), QStringLiteral("send_message")}}));
    QVERIFY(!AcpTeamWire::isSendMessageCall(
        QStringLiteral("call_mcp_tool"), QString(),
        {{QStringLiteral("ServerName"), QStringLiteral("team")}, {QStringLiteral("ToolName"), QStringLiteral("ask")}}));
    QVERIFY(!AcpTeamWire::isSendMessageCall(QStringLiteral("other_tool"), QString(), noServer));
}

void TestAcpTeam::setAgent_changesOnlyThatParticipantOfTheRun()
{
    const AcpTeam::Definition team = sampleTeam();
    AcpTeamRouter router(team);
    const QString member = team.members.at(0).name;
    QVERIFY(router.setAgent(member, QStringLiteral("other")));
    QCOMPARE(AcpTeam::agentIdOf(router.team(), member), QStringLiteral("other"));
    QCOMPARE(router.team().members.at(1).agentId, team.members.at(1).agentId);
    QCOMPARE(router.team().orchestratorAgentId, team.orchestratorAgentId);
    QVERIFY(router.setAgent(QStringLiteral("orchestrator"), QStringLiteral("lead")));
    QCOMPARE(router.team().orchestratorAgentId, QStringLiteral("lead"));
    QVERIFY(!router.setAgent(QStringLiteral("nobody"), QStringLiteral("x")));
}

QTEST_MAIN(TestAcpTeam)
#include "test_acp_team.moc"
