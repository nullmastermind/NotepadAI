/*
 * This file is part of Notepad Next.
 * Copyright 2026 NotepadAI contributors
 *
 * Notepad Next is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#ifndef ACP_TEAM_MANAGER_H
#define ACP_TEAM_MANAGER_H

#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QMetaObject>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <QString>
#include <QStringList>

#include <memory>

#include "AcpTeam.h"
#include "AcpCommandWatch.h"
#include "AcpTeamRouter.h"

class AcpAgentManager;
class AcpSessionModel;
class AcpTeamRegistry;
class AiAgentDock;
class ApplicationSettings;
class QWidget;

namespace remote { class ExecutionContext; }

// Team runs (GLOSSARY "Teams", ADR 0008): starts them, binds their sessions
// (opened, restored, restarted) to the run, routes the team messages each
// session's completed send_message calls carry, opens members lazily, sends
// auto replies and the loop notice, and ends the run with its orchestrator.
// The routing itself is AcpTeamRouter; this is the glue to the sessions.
// Owned by the application, next to AcpAgentManager.
class AcpTeamManager : public QObject
{
    Q_OBJECT

public:
    AcpTeamManager(AcpAgentManager *agents, ApplicationSettings *settings, QObject *parent = nullptr);
    ~AcpTeamManager() override;

    AcpTeamRegistry *registry() const { return m_registry; }

    // A logged message as the Control API shows it (`team.message`,
    // ai.teamMessages); `run` only when given.
    static QJsonObject messageJson(const AcpTeamRouter::Message &m, const QString &runId = {});

    struct StartResult
    {
        QString error; // empty = started
        QString runId;
        QString orchestratorSession;
        AiAgentDock *dock = nullptr;
    };
    // Starts a run of `teamId` in `cwd` (`context` for an SSH workspace): its
    // orchestrator session opens in the project's AI panel and gets `prompt`
    // (empty = the user types it). Members open on their first message.
    StartResult startTeam(const QString &teamId, const QString &cwd, remote::ExecutionContext *context,
                          const QString &prompt);
    // Why `teamId` cannot start (empty = it can).
    QString startBlocker(const QString &teamId) const;

    QStringList runIds() const;
    const AcpTeamRouter *router(const QString &runId) const;
    // participant -> session id of the run's open sessions.
    QHash<QString, QString> runSessions(const QString &runId) const;
    QString runOfSession(const QString &sessionId) const;
    QString participantOf(const QString &sessionId) const;

    // Closing `sessionId` ends a run that still has member sessions: the user
    // says whether they close too.
    bool needsMembersDecision(const QString &sessionId) const;
    // The answer for the next close of `sessionId` (Control API `ai.close`).
    void setMembersDecision(const QString &sessionId, bool closeMembers);

    // New chat (GLOSSARY "Teams"): `member`'s session closes (kept in history)
    // and a new one opens in its place, with the team's start model / effort,
    // the orchestrator's mode and a new briefing. At once when the member is
    // idle, else at the end of its turn and that turn's background work. The
    // same path as send_message `fresh`, without a message.
    struct NewChatResult
    {
        int status = 200; // 400 orchestrator, 404 no run / member, 409 no open session
        QString error;
        QString sessionId; // the new session, or the old one while the reset waits
        bool waiting = false;
    };
    NewChatResult newChat(const QString &runId, const QString &member);
    // New chat on a run's orchestrator (the user's intent only: Ctrl+N,
    // ai.restart; never Restart after an exit). The members still working
    // (turn, permission, own background work, owed team turn); empty when
    // `orchestratorSession` is no live run's orchestrator.
    QStringList runningMembers(const QString &orchestratorSession) const;
    // Called just before the orchestrator restarts. `resetMembers`: the
    // router starts clean (AcpTeamRouter::startOver) and every member with an
    // open session has its turn cancelled and starts over at once; returns
    // their names. Otherwise nothing changes (members keep their chats).
    QStringList startOver(const QString &orchestratorSession, bool resetMembers);

signals:
    // A team message, auto reply or NotepadAI note entered a run's log.
    void messageLogged(const QString &runId, const AcpTeamRouter::Message &message);
    void runsChanged();
    // A member opened in a new project panel (its orchestrator's was closed):
    // the main window docks it.
    void dockOpened(AiAgentDock *dock);

private:
    struct Run
    {
        explicit Run(QString runId, AcpTeam::Definition team)
            : id(std::move(runId)), router(std::move(team))
        {
        }
        QString id;
        AcpTeamRouter router;
        QHash<QString, QString> sessionOf; // participant -> session id
        QSet<QString> started;              // participants that ever had a session
        QSet<QString> endWaitsForWork;      // team turns ended under background work
        QSet<QString> resetQueued;          // participants with a queued tryReset
        QSet<QString> userResets;           // due resets the user asked for (the orchestrator is told)
        QHash<QString, QString> turnError;  // participant -> requestFailed of the turn
        qint64 publishedSerial = 0;
        bool externalWork = false; // last answer the orchestrator's probe gave
    };
    struct Binding
    {
        QString runId;
        QString participant;
    };

    QJsonArray mcpServersFor(const AcpSessionModel &model, bool remote, bool *questionForms) const;
    bool beforeClose(const QString &sessionId, QWidget *parent);

    void onSessionAttached(const QString &sessionId);
    void onSessionClosing(const QString &sessionId);
    void onSessionReplaced(const QString &oldSessionId, const QString &newSessionId);
    void onConnectionReplaced(const QString &sessionId);
    // Switch agent on a participant: the run remembers it, so a new chat or a
    // reopened member runs the same agent. The saved team is not touched.
    void rememberAgent(Run &run, const QString &participant, const QString &agentId);

    Run *runOf(const QString &runId) const;
    Run *ensureRun(const QString &runId, const QJsonObject &team);
    void bind(Run &run, const QString &participant, const QString &sessionId);
    void wire(const QString &sessionId);
    void unwire(const QString &sessionId);
    void unbind(const QString &sessionId);

    void onToolCall(const QString &sessionId, const QString &toolCallId);
    void onTurnEnded(const QString &sessionId);
    void finishTurn(Run &run, const QString &participant);
    void onAgentExited(const QString &sessionId);
    void onPermissionRequested(const QString &sessionId, const QString &title);
    // A member's command outlived the checks (Command check): the
    // orchestrator is told, since the member's turn may never end by itself.
    void onCommandOverdue(const QString &sessionId, const AcpCommandWatch::Command &command);

    void apply(Run &run, const AcpTeamRouter::Outcome &outcome);
    void deliver(Run &run, const QString &participant);
    // `noteSenders`: tell the senders the member lost its conversation (not
    // when the orchestrator asked for that with `fresh`).
    void spawn(Run &run, const QString &participant, bool noteSenders = true);
    // New chat: resets `participant` now if it is idle (true), else leaves
    // the reset due for its next idle point. scheduleReset tries on the next
    // event-loop pass (never from inside the session's own call stack).
    bool tryReset(Run &run, const QString &participant);
    // Closes `participant`'s session and opens a new one; no waiting.
    bool resetNow(Run &run, const QString &participant);
    // Why `participant` could not open a new session now (empty = it can).
    QString spawnBlocker(const Run &run, const QString &participant) const;
    // Its session is working or holds something of the user's (unsent or
    // queued prompt, permission, form). `countWaiting` adds team messages
    // waiting for it and a running goal (what the start-over dialog names).
    bool memberBusy(const Run &run, const QString &participant, bool countWaiting) const;
    // A participant's session went: its per-session state and any reset due.
    void forgetSession(Run &run, const QString &participant);
    void scheduleReset(const QString &runId, const QString &participant);
    void publish(Run &run);
    void refreshExternalWork(Run &run);
    bool membersWorking(const Run &run) const;
    QString wireWithBriefing(const QString &runId, const QString &participant, const QString &wire);
    // The prompt plus a note naming the team members it "@"-mentions.
    QString wireWithMentions(const QString &runId, const QString &participant, const QString &wire) const;
    void endRun(const QString &runId, bool closeMembers);

    QPointer<AcpAgentManager> m_agents;
    AcpTeamRegistry *m_registry = nullptr;
    QHash<QString, std::shared_ptr<Run>> m_runs;
    QHash<QString, Binding> m_bindings;                       // session id -> run
    QHash<QString, QList<QMetaObject::Connection>> m_wires;  // session id -> its connections
    QHash<QString, QSet<QString>> m_routedCalls;             // session id -> send_message calls seen
    QHash<QString, bool> m_membersDecision;                  // session id -> close members?
};

#endif // ACP_TEAM_MANAGER_H
