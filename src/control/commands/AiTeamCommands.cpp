/*
 * This file is part of Notepad Next.
 * Copyright 2026 NotepadAI contributors
 *
 * Notepad Next is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

// Teams (GLOSSARY "Teams", ADR 0008): what AI > Agents... > Teams edits and
// AI > Start Team in Workspace starts, plus the runs and their messages.

#include "Registrar.h"

#include "AcpAgentManager.h"
#include "AcpAgentRegistry.h"
#include "AcpTeam.h"
#include "AcpTeamManager.h"
#include "AcpTeamRegistry.h"
#include "NotepadNextApplication.h"
#include "dialogs/MainWindow.h"
#include "docks/AiAgentDock.h"
#include "widgets/AcpSessionView.h"

#include <QDir>
#include <QJsonArray>

namespace control::commands {

namespace {

QJsonObject teamJson(const AcpTeam::Definition &team, const QString &problem)
{
    QJsonArray members;
    for (const AcpTeam::Member &m : team.members) {
        members.append(QJsonObject{{QStringLiteral("name"), m.name},
                                   {QStringLiteral("agent"), m.agentId},
                                   {QStringLiteral("job"), m.job},
                                   {QStringLiteral("model"), m.model},
                                   {QStringLiteral("effort"), m.effort}});
    }
    QJsonObject o{{QStringLiteral("id"), team.id},
                  {QStringLiteral("name"), team.name},
                  {QStringLiteral("orchestratorAgent"), team.orchestratorAgentId},
                  {QStringLiteral("orchestratorModel"), team.orchestratorModel},
                  {QStringLiteral("orchestratorEffort"), team.orchestratorEffort},
                  {QStringLiteral("instructions"), team.instructions},
                  {QStringLiteral("notifyEvery"), team.notifyEvery},
                  {QStringLiteral("members"), members},
                  {QStringLiteral("startable"), problem.isEmpty()}};
    if (!problem.isEmpty())
        o.insert(QStringLiteral("problem"), problem);
    return o;
}

// `members` argument: [{name, agent, job, model?, effort?}].
QString membersFromArg(const QJsonArray &array, QVector<AcpTeam::Member> *out)
{
    out->clear();
    for (const auto &v : array) {
        if (!v.isObject())
            return QStringLiteral("each member is an object {name, agent, job}");
        const QJsonObject o = v.toObject();
        AcpTeam::Member m;
        m.name = o.value(QStringLiteral("name")).toString().trimmed();
        m.agentId = o.value(QStringLiteral("agent")).toString().trimmed();
        m.job = o.value(QStringLiteral("job")).toString();
        m.model = o.value(QStringLiteral("model")).toString().trimmed();
        m.effort = o.value(QStringLiteral("effort")).toString().trimmed();
        out->append(m);
    }
    return QString();
}

} // namespace

void Registrar::aiTeams()
{
    auto teamsOf = [w = w](const CommandContext &ctx) -> AcpTeamManager * {
        AcpTeamManager *teams = w->app->getAiTeamManager();
        if (!teams)
            ctx.fail(409, QStringLiteral("AI teams are not available"));
        return teams;
    };
    // The team `team` names (id or name).
    auto teamArg = [](const CommandContext &ctx, AcpTeamManager *teams, AcpTeam::Definition *out) {
        const QString key = ctx.str(QStringLiteral("team"));
        for (const AcpTeam::Definition &t : teams->registry()->teams()) {
            if (t.id == key || t.name == key) {
                *out = t;
                return true;
            }
        }
        ctx.fail(404, QStringLiteral("no team '%1'; ai.teams lists them").arg(key));
        return false;
    };
    // Applies the field arguments to `team`; an error (400) when the result
    // cannot start (a team saved through the API is always startable).
    auto applyFields = [](const CommandContext &ctx, AcpTeamManager *teams, AcpTeam::Definition *team) -> QString {
        if (ctx.has(QStringLiteral("name")))
            team->name = ctx.str(QStringLiteral("name")).trimmed();
        if (ctx.has(QStringLiteral("orchestratorAgent")))
            team->orchestratorAgentId = ctx.str(QStringLiteral("orchestratorAgent")).trimmed();
        if (ctx.has(QStringLiteral("orchestratorModel")))
            team->orchestratorModel = ctx.str(QStringLiteral("orchestratorModel")).trimmed();
        if (ctx.has(QStringLiteral("orchestratorEffort")))
            team->orchestratorEffort = ctx.str(QStringLiteral("orchestratorEffort")).trimmed();
        if (ctx.has(QStringLiteral("instructions")))
            team->instructions = ctx.str(QStringLiteral("instructions"));
        if (ctx.has(QStringLiteral("notifyEvery")))
            team->notifyEvery = int(ctx.integer(QStringLiteral("notifyEvery")));
        if (ctx.has(QStringLiteral("members"))) {
            if (const QString error = membersFromArg(ctx.array(QStringLiteral("members")), &team->members);
                !error.isEmpty()) {
                return error;
            }
        }
        if (teams->registry()->nameTaken(team->name, team->id))
            return QStringLiteral("another team is named \"%1\"").arg(team->name);
        return QString();
    };
    auto agentsCheck = [w = w](const AcpTeam::Definition &team) {
        AcpAgentRegistry *agents = w->app->getAiAgentManager() ? w->app->getAiAgentManager()->registry() : nullptr;
        return AcpTeam::validate(team, [agents](const QString &id) { return !agents || agents->contains(id); });
    };
    auto teamResult = [](AcpTeamManager *teams, const QString &id) {
        return teamJson(teams->registry()->team(id), teams->startBlocker(id));
    };

    const Arg teamId = required(QStringLiteral("team"), ArgType::String, QStringLiteral("team id or name from ai.teams"));
    auto fieldArgs = [](bool adding) {
        auto field = [adding](const QString &name, ArgType type, const QString &description) {
            return adding && (name == QLatin1String("name") || name == QLatin1String("orchestratorAgent")
                              || name == QLatin1String("members"))
                ? required(name, type, description)
                : optional(name, type, description);
        };
        return QList<Arg>{
            field(QStringLiteral("name"), ArgType::String, QStringLiteral("team name, unique")),
            field(QStringLiteral("orchestratorAgent"), ArgType::String,
                  QStringLiteral("agent id (ai.agents) that runs the orchestrator, the session the user talks to")),
            field(QStringLiteral("orchestratorModel"), ArgType::String,
                  QStringLiteral("model id (ai.agentModels) the orchestrator starts on; empty = the agent's default")),
            field(QStringLiteral("orchestratorEffort"), ArgType::String,
                  QStringLiteral("effort id (ai.agentModels) the orchestrator starts on; empty = the agent's default")),
            field(QStringLiteral("instructions"), ArgType::String,
                  QStringLiteral("how the team works; the orchestrator's briefing")),
            field(QStringLiteral("notifyEvery"), ArgType::Int,
                  QStringLiteral("the orchestrator gets a loop notice every this many team messages since the user "
                                 "last typed; 0 = off (default 100)")),
            field(QStringLiteral("members"), ArgType::Array,
                  QStringLiteral("[{name, agent, job, model, effort}]: name a-z 0-9 _ - (max 32; not orchestrator, "
                                 "user or notepadai), agent id from ai.agents, job what it does (may span lines), "
                                 "model / effort ids from ai.agentModels (optional; empty = the agent's default); "
                                 "a member starts in the orchestrator's permission mode; replaces the list")),
        };
    };

    add(QStringLiteral("ai.teams"),
        QStringLiteral("List the teams (AI > Agents... > Teams), in Start Team order, and whether each can start"),
        false, {}, [teamsOf](const CommandContext &ctx) {
            AcpTeamManager *teams = teamsOf(ctx);
            if (!teams)
                return;
            QJsonArray list;
            for (const AcpTeam::Definition &t : teams->registry()->teams())
                list.append(teamJson(t, teams->startBlocker(t.id)));
            ctx.ok({{QStringLiteral("teams"), list}});
        });

    add(QStringLiteral("ai.agentModels"),
        QStringLiteral("The models and effort levels an agent offers a new session (Teams tab > Fetch models): "
                       "starts the agent briefly with no session of yours, unless already fetched"),
        false,
        {required(QStringLiteral("agent"), ArgType::String, QStringLiteral("agent id from ai.agents")),
         optional(QStringLiteral("refresh"), ArgType::Bool, QStringLiteral("fetch again even when already fetched"))},
        [w = w](const CommandContext &ctx) {
            AcpAgentManager *agents = w->app->getAiAgentManager();
            if (!agents) {
                ctx.fail(409, QStringLiteral("AI agents are not available"));
                return;
            }
            const QString agentId = ctx.str(QStringLiteral("agent"));
            if (!agents->registry() || agents->registry()->agent(agentId).id.isEmpty()) {
                ctx.fail(404, QStringLiteral("no agent '%1'; ai.agents lists them").arg(agentId));
                return;
            }
            if (!ctx.flag(QStringLiteral("refresh"))) {
                if (const auto cached = agents->cachedModelCatalog(agentId)) {
                    ctx.ok(AcpModelCatalog::toJson(*cached));
                    return;
                }
            }
            agents->fetchModelCatalog(agentId, QDir::homePath(), w,
                                      [ctx](const AcpModelCatalog::Catalog &catalog, const QString &error) {
                                          if (!error.isEmpty())
                                              ctx.fail(422, error);
                                          else
                                              ctx.ok(AcpModelCatalog::toJson(catalog));
                                      });
        });

    add(QStringLiteral("ai.addTeam"), QStringLiteral("Add a team: an orchestrator and members (AI > Agents... > Teams > Add)"),
        true, fieldArgs(true), [teamsOf, applyFields, agentsCheck, teamResult](const CommandContext &ctx) {
            AcpTeamManager *teams = teamsOf(ctx);
            if (!teams)
                return;
            AcpTeam::Definition team;
            QString error = applyFields(ctx, teams, &team);
            if (error.isEmpty())
                error = agentsCheck(team);
            if (!error.isEmpty()) {
                ctx.fail(400, error);
                return;
            }
            const QString id = teams->registry()->addTeam(team);
            ctx.ok(teamResult(teams, id));
        });

    QList<Arg> updateArgs{teamId};
    updateArgs.append(fieldArgs(false));
    add(QStringLiteral("ai.updateTeam"),
        QStringLiteral("Change a team; unnamed fields keep their value (runs already started keep their snapshot)"), true,
        updateArgs, [teamsOf, teamArg, applyFields, agentsCheck, teamResult](const CommandContext &ctx) {
            AcpTeamManager *teams = teamsOf(ctx);
            AcpTeam::Definition team;
            if (!teams || !teamArg(ctx, teams, &team))
                return;
            QString error = applyFields(ctx, teams, &team);
            if (error.isEmpty())
                error = agentsCheck(team);
            if (!error.isEmpty()) {
                ctx.fail(400, error);
                return;
            }
            teams->registry()->updateTeam(team);
            ctx.ok(teamResult(teams, team.id));
        });

    add(QStringLiteral("ai.cloneTeam"), QStringLiteral("Copy a team, right after it, as \"<name> (copy)\""), true, {teamId},
        [teamsOf, teamArg, teamResult](const CommandContext &ctx) {
            AcpTeamManager *teams = teamsOf(ctx);
            AcpTeam::Definition team;
            if (!teams || !teamArg(ctx, teams, &team))
                return;
            const QString copy = teams->registry()->cloneTeam(team.id);
            if (copy.isEmpty()) {
                ctx.fail(422, QStringLiteral("the team could not be copied"));
                return;
            }
            ctx.ok(teamResult(teams, copy));
        });

    add(QStringLiteral("ai.removeTeam"), QStringLiteral("Delete a team (runs already started go on)"), true, {teamId},
        [teamsOf, teamArg](const CommandContext &ctx) {
            AcpTeamManager *teams = teamsOf(ctx);
            AcpTeam::Definition team;
            if (!teams || !teamArg(ctx, teams, &team))
                return;
            teams->registry()->removeTeam(team.id);
            ctx.ok({{QStringLiteral("removed"), team.id}});
        });

    add(QStringLiteral("ai.moveTeam"), QStringLiteral("Move a team to a position in the team list (and Start Team menu)"),
        true, {teamId, required(QStringLiteral("index"), ArgType::Int, QStringLiteral("new 0-based position"))},
        [teamsOf, teamArg](const CommandContext &ctx) {
            AcpTeamManager *teams = teamsOf(ctx);
            AcpTeam::Definition team;
            if (!teams || !teamArg(ctx, teams, &team))
                return;
            const qint64 index = ctx.integer(QStringLiteral("index"));
            const qsizetype count = teams->registry()->teams().size();
            if (index < 0 || index >= count) {
                ctx.fail(400, QStringLiteral("index must be 0..%1").arg(count - 1));
                return;
            }
            teams->registry()->moveTeam(team.id, int(index));
            QJsonArray order;
            for (const AcpTeam::Definition &t : teams->registry()->teams())
                order.append(t.id);
            ctx.ok({{QStringLiteral("order"), order}});
        });

    add(QStringLiteral("ai.startTeam"),
        QStringLiteral("Start a team run in a workspace: its orchestrator session opens (and gets `prompt`); members "
                       "open on their first team message"),
        true,
        {teamId, workspaceArgSpec(),
         optional(QStringLiteral("cwd"), ArgType::String,
                  QStringLiteral("folder instead of the workspace root (relative to the workspace)")),
         optional(QStringLiteral("prompt"), ArgType::String, QStringLiteral("first prompt for the orchestrator"))},
        [w = w, teamsOf, teamArg](const CommandContext &ctx) {
            AcpTeamManager *teams = teamsOf(ctx);
            AcpTeam::Definition team;
            if (!teams || !teamArg(ctx, teams, &team))
                return;
            if (const QString blocker = teams->startBlocker(team.id); !blocker.isEmpty()) {
                ctx.fail(409, blocker);
                return;
            }
            remote::ExecutionContext *context = nullptr;
            const QString cwd = aiCwdArg(ctx, w, &context);
            if (cwd.isEmpty())
                return;
            const AcpTeamManager::StartResult started =
                teams->startTeam(team.id, cwd, context, ctx.str(QStringLiteral("prompt")));
            if (started.dock) {
                w->attachAiAgentDock(started.dock);
                if (AcpSessionView *view = started.dock->viewFor(started.orchestratorSession))
                    ctx.reveal(view);
            }
            if (started.runId.isEmpty()) {
                ctx.fail(422, started.error);
                return;
            }
            QJsonObject result = aiSessionJson(w, started.orchestratorSession);
            result.insert(QStringLiteral("run"), started.runId);
            result.insert(QStringLiteral("orchestratorSession"), started.orchestratorSession);
            if (!started.error.isEmpty()) {
                ctx.fail(422, started.error, result);
                return;
            }
            ctx.ok(result);
        });

    auto runJson = [w = w](AcpTeamManager *teams, const QString &runId, bool detail) {
        const AcpTeamRouter *router = teams->router(runId);
        const QHash<QString, QString> sessions = teams->runSessions(runId);
        QJsonObject o{{QStringLiteral("run"), runId},
                      {QStringLiteral("team"), router->team().name},
                      {QStringLiteral("teamId"), router->team().id},
                      {QStringLiteral("orchestratorSession"), sessions.value(QString::fromLatin1(AcpTeam::kOrchestrator))},
                      {QStringLiteral("messages"), router->lastSerial()},
                      {QStringLiteral("sinceUser"), router->sinceUser()}};
        if (!detail)
            return o;
        QJsonArray participants;
        for (const QString &name : router->participants()) {
            QJsonObject p{{QStringLiteral("name"), name},
                          {QStringLiteral("pending"), router->pending(name)},
                          {QStringLiteral("inTeamTurn"), router->inTurn(name)}};
            if (const AcpTeam::Member *member = AcpTeam::member(router->team(), name))
                p.insert(QStringLiteral("job"), member->job);
            const QString session = sessions.value(name);
            if (!session.isEmpty())
                p.insert(QStringLiteral("session"), aiSessionJson(w, session));
            participants.append(p);
        }
        o.insert(QStringLiteral("participants"), participants);
        return o;
    };
    auto runArg = [](const CommandContext &ctx, AcpTeamManager *teams) {
        QString run = ctx.str(QStringLiteral("run"));
        if (!teams->router(run)) {
            ctx.fail(404, QStringLiteral("no team run '%1'; ai.teamRuns lists them").arg(run));
            return QString();
        }
        return run;
    };
    const Arg runId = required(QStringLiteral("run"), ArgType::String, QStringLiteral("run id from ai.teamRuns"));

    add(QStringLiteral("ai.teamRuns"), QStringLiteral("List the running team runs"), false, {},
        [teamsOf, runJson](const CommandContext &ctx) {
            AcpTeamManager *teams = teamsOf(ctx);
            if (!teams)
                return;
            QJsonArray list;
            for (const QString &run : teams->runIds())
                list.append(runJson(teams, run, false));
            ctx.ok({{QStringLiteral("runs"), list}});
        });

    add(QStringLiteral("ai.teamRun"),
        QStringLiteral("Read a team run: each participant's session and state, undelivered messages, team turns"),
        false, {runId}, [teamsOf, runJson, runArg](const CommandContext &ctx) {
            AcpTeamManager *teams = teamsOf(ctx);
            if (!teams)
                return;
            const QString run = runArg(ctx, teams);
            if (!run.isEmpty())
                ctx.ok(runJson(teams, run, true));
        });

    add(QStringLiteral("ai.teamMessages"),
        QStringLiteral("Read a team run's messages (team messages, auto replies, NotepadAI notes), oldest first"),
        false,
        {runId, optional(QStringLiteral("since"), ArgType::Int,
                         QStringLiteral("only messages with a serial above this (the last one you read); "
                                        "past the last serial (the app restarted) reads from the start"))},
        [teamsOf, runArg](const CommandContext &ctx) {
            AcpTeamManager *teams = teamsOf(ctx);
            if (!teams)
                return;
            const QString run = runArg(ctx, teams);
            if (run.isEmpty())
                return;
            const AcpTeamRouter *router = teams->router(run);
            qint64 since = ctx.integer(QStringLiteral("since"));
            // Past the last serial: the log restarted with the app (the router
            // is not persisted), so everything in it is new to the caller.
            if (since > router->lastSerial())
                since = 0;
            QJsonArray list;
            for (const AcpTeamRouter::Message &m : router->log()) {
                if (m.serial > since)
                    list.append(AcpTeamManager::messageJson(m));
            }
            ctx.ok({{QStringLiteral("messages"), list}, {QStringLiteral("last"), router->lastSerial()}});
        });

    // What right-click > New Chat on a member's team tab does.
    add(QStringLiteral("ai.teamNewChat"),
        QStringLiteral("Start a team member over in a new chat: its session closes (kept in history) and a new one "
                       "opens in the same team tab with a new briefing, without the earlier conversation. Happens "
                       "at once when the member is idle, else when its current turn and that turn's background "
                       "work end (`waiting` true). Messages waiting for it go to the new session"),
        true,
        {optional(QStringLiteral("run"), ArgType::String, QStringLiteral("run id from ai.teamRuns")),
         optional(QStringLiteral("session"), ArgType::String,
                  QStringLiteral("instead of `run`: any session of the run (e.g. the orchestrator's) from "
                                 "ai.sessions")),
         required(QStringLiteral("member"), ArgType::String,
                  QStringLiteral("the member's name (ai.teamRun participants); never `orchestrator`"))},
        [w = w, teamsOf](const CommandContext &ctx) {
            AcpTeamManager *teams = teamsOf(ctx);
            if (!teams)
                return;
            QString run = ctx.str(QStringLiteral("run"));
            if (run.isEmpty()) {
                const QString session = ctx.str(QStringLiteral("session"));
                if (session.isEmpty()) {
                    ctx.fail(400, QStringLiteral("give `run` or `session`"));
                    return;
                }
                run = teams->runOfSession(session);
                if (run.isEmpty()) {
                    ctx.fail(404, QStringLiteral("session '%1' is in no team run; ai.teamRuns lists them")
                                      .arg(session));
                    return;
                }
            }
            const QString member = ctx.str(QStringLiteral("member"));
            const AcpTeamManager::NewChatResult r = teams->newChat(run, member);
            if (!r.error.isEmpty()) {
                ctx.fail(r.status, r.error);
                return;
            }
            AcpAgentManager *agents = w->app->getAiAgentManager();
            // The member's tab, current in its panel (the new session, or the old one while it waits).
            if (AiAgentDock *dock = agents ? agents->dockOf(r.sessionId) : nullptr) {
                w->attachAiAgentDock(dock, false);
                for (int i = 0; i < dock->slotCount(); ++i) {
                    // Also when it is current: a "not started" member page may be on screen.
                    if (dock->sessionIdAt(i) == r.sessionId && !dock->showsSession(r.sessionId))
                        dock->switchTo(i);
                }
                dock->setVisible(true);
                dock->raise();
                if (AcpSessionView *view = dock->viewFor(r.sessionId))
                    ctx.reveal(view);
            }
            QJsonObject result = aiSessionJson(w, r.sessionId);
            result.insert(QStringLiteral("run"), run);
            result.insert(QStringLiteral("member"), member);
            result.insert(QStringLiteral("waiting"), r.waiting);
            ctx.ok(result);
        });
}

} // namespace control::commands
