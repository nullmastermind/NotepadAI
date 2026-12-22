/*
 * This file is part of Notepad Next.
 * Copyright 2026 NotepadAI contributors
 *
 * Notepad Next is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * Notepad Next is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with Notepad Next.  If not, see <https://www.gnu.org/licenses/>.
 */

#ifndef ACP_AGENT_MANAGER_H
#define ACP_AGENT_MANAGER_H

#include <QHash>
#include <QJsonArray>
#include <QList>
#include <QLoggingCategory>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QThreadPool>
#include <QVector>

#include <functional>
#include <optional>

#include "AcpConnection.h" // AcpConnection::RemoteChannelBuilder
#include "AcpModelCatalog.h"
#include "AcpSessionModel.h" // AcpSessionModel::TeamInfo
#include "AcpSwitchAgent.h"

class QThread;
class QTimer;
class QWidget;

class AcpAgentRegistry;
class AcpHistoryStore;
class AiAgentDock;
class ApplicationSettings;

namespace remote { class ExecutionContext; }

Q_DECLARE_LOGGING_CATEGORY(lcAcpManager)

// Top-level owner of the ACP subsystem. Owned by NotepadNextApplication.
//
// Responsibilities:
//   - Owns the single AcpAgentRegistry instance (so settings dialog + spawn
//     paths share the same registry).
//   - Owns the AcpHistoryStore worker thread.
//   - Tracks live sessions (connection + model + dock) keyed by sessionId.
//   - Provides the entry point used by MainWindow to spawn a new agent
//     instance against a given working directory.
//   - Runs an idle reaper that destroys connection+model for sessions whose
//     dock has been closed for more than 1 hour.
//   - Provides a synchronous shutdown() that flushes the history worker and
//     joins its thread.
class AcpAgentManager : public QObject
{
    Q_OBJECT

public:
    explicit AcpAgentManager(ApplicationSettings *settings, QObject *parent = nullptr);
    ~AcpAgentManager() override;

    // Applied to every connection wired afterwards so one-shot cron jobs drop
    // off the session's "Scheduled" label at their next fire time. Set by the
    // app (CronExpression stays out of this translation unit).
    void setScheduledNextFireProvider(AcpProtocol::ScheduledJobTracker::NextFireFn fn)
    {
        m_scheduledNextFire = std::move(fn);
    }

    AcpAgentRegistry *registry() const { return m_registry; }
    AcpHistoryStore *historyStore() const { return m_historyStore; }

    // For tests — returns the QThread that owns the history store. Lets the
    // suite verify the store has been correctly moved off the main thread.
    QThread *historyStoreThread() const { return m_historyThread; }

    // Spawn a new agent session against workingDirectory. Returns the dock
    // for that project group (still parentless on first create — caller
    // addDockWidget()s it). A later session with the same group key is
    // appended as a slot on the existing dock. Returns nullptr if the agent
    // cannot be resolved at all.
    // When recordAsLastUsed is true, the resolved agent id is persisted as the
    // "last used" AI agent (the single chokepoint for that record).
    //
    // `context` is the workspace's ExecutionContext (D8/D9): when remote, the
    // agent is spawned on that host over an SSH exec channel with workingDirectory
    // as the remote cwd (captured at spawn, never re-resolved); when null or
    // local, the agent spawns locally exactly as before.
    //
    // raiseNewSession: true (user open) switches the dock to the new slot;
    // false (scheduled/background) leaves the current slot and marks activity.
    // The project dock for an aiDockGroupKey (cwd + SSH profile), if open.
    // Out of line: QPointer<AiAgentDock>::data() needs the complete type,
    // which most includers of this header do not have.
    AiAgentDock *dockForGroup(const QString &groupKey) const;

    // What a new session starts with besides its agent: its name and, for a
    // team run's session, the run it belongs to (set before the spawn, so the
    // team MCP server rides on session/new).
    struct OpenOptions
    {
        QString sessionName;
        AcpSessionModel::TeamInfo team;
    };
    AiAgentDock *openAgent(const QString &agentId, const QString &workingDirectory,
                           bool recordAsLastUsed = false,
                           remote::ExecutionContext *context = nullptr,
                           bool raiseNewSession = true,
                           const OpenOptions *options = nullptr);

    // Fetch models (Teams tab, Control API ai.agentModels): starts `agentId`
    // locally in an empty folder of the app with no session of the user's, reads
    // the models and effort levels its new session offers, then stops it (90 s
    // at most). One fetch per agent at a time: later callers join it. `done`
    // runs once, unless `context` is gone by then. A fetched catalog is cached.
    using ModelCatalogDone = std::function<void(const AcpModelCatalog::Catalog &catalog, const QString &error)>;
    void fetchModelCatalog(const QString &agentId, QObject *context, ModelCatalogDone done);
    // The catalog last fetched for `agentId`, if any.
    std::optional<AcpModelCatalog::Catalog> cachedModelCatalog(const QString &agentId) const;

    // Spawn an agent with no dock (no chat UI). After initialize, sends `prompt`
    // and tears the session down when the turn ends, the process exits, or an
    // error occurs — so the child process does not linger and hold RAM.
    // Permissions are auto-approved (there is no UI to confirm them). Does not
    // record last-used and does not persist history. Returns the session id, or
    // empty if the agent cannot be resolved.
    QString runHeadlessPrompt(const QString &agentId, const QString &workingDirectory,
                              const QString &prompt,
                              remote::ExecutionContext *context = nullptr);

    // Inject the SSH exec-channel transport factory (D8). Set once by the app
    // layer (which links the SSH stack); the manager forwards it to every remote
    // AcpConnection so the connection never references SSH symbols directly. When
    // unset, a remote context falls back to local spawning.
    void setRemoteChannelBuilder(AcpConnection::RemoteChannelBuilder builder)
    {
        m_remoteChannelBuilder = std::move(builder);
    }
    const AcpConnection::RemoteChannelBuilder &remoteChannelBuilder() const
    {
        return m_remoteChannelBuilder;
    }

    // Cancel + tear down the session keyed by sessionId. Safe to call with an
    // unknown id (no-op).
    void closeSession(const QString &sessionId);

    // Delete the on-disk history file for `sessionId`. Forwarded to
    // AcpHistoryStore::deleteHistory via a queued connection (the store lives
    // on its own worker thread). Safe to call with an unknown id. This is
    // intentionally NOT called from closeSession — closing the dock keeps
    // history. Used by restartSession (W4) and exposed for callers that need
    // explicit history teardown.
    void deleteSessionHistory(const QString &sessionId);

    // Allocate a fresh session id and connection for the existing dock that
    // owns `oldSessionId`. The dock widget itself survives — only the inner
    // model + connection swap. The previous session's history file is
    // deleted. Returns the new session id, or an empty string when
    // oldSessionId is unknown / the dock is already gone.
    QString restartSession(const QString &oldSessionId);

    // Switch agent (GLOSSARY, ADR 0003): continue `sessionId` under another
    // Claude Code agent. Copies Claude Code's session file into the target's
    // config dir (pool thread), starts the target with session/resume, and
    // only once it resumed rebinds the session and stops the old agent. Any
    // failure leaves the old agent running and appends an error notice. No-op
    // unless AcpSwitchAgent::blockReason() allows it.
    void switchAgent(const QString &sessionId, const QString &targetAgentId);

    // Reload agent (GLOSSARY, ADR 0003): restart the agent of `sessionId` with
    // its current settings, environment, sign-in and binary, and continue the
    // same conversation through session/resume. An idle session's new agent
    // resumes before the old one stops, so a failure leaves the old one
    // running. Work reloadBlock() names is only cut short with `stopRunning`:
    // the old agent then ends first. A restored session not started yet just
    // takes the new settings. Returns why it did not start, empty when it did;
    // the outcome arrives as a notice in the chat.
    QString reloadSession(const QString &sessionId, bool stopRunning = false);
    // What a reload of `sessionId` would cut short now.
    AcpSwitchAgent::Block reloadBlock(const QString &sessionId) const;
    // Every session with a chat that runs `agentId`, in panel order.
    QStringList sessionsOfAgent(const QString &agentId) const;
    // How a dialog names a session: its name, else "folder number".
    QString sessionLabel(const QString &sessionId) const;
    // A Switch agent or a reload is on its way.
    bool isReplacingAgent(const QString &sessionId) const { return m_switching.contains(sessionId); }

    // Restored sessions: rebuild every session open at the last exit
    // (`Ai/OpenSessions`) with its transcript and a dormant connection that
    // resumes on the first prompt. Returns the new docks (parentless, for the
    // caller to attach). `resolve` maps an SSH profile id to its context.
    using ContextResolver = std::function<remote::ExecutionContext *(const QString &sshProfileId)>;
    QList<AiAgentDock *> restoreOpenSessions(const ContextResolver &resolve);
    // The main window is closing: write the open-session list now and ignore
    // the teardown that follows, so it is not emptied.
    void freezeOpenSessions();
    // --new-window instances never restore nor write the list.
    void disableOpenSessions() { m_openSessionsFrozen = true; }

    AcpConnection *connectionFor(const QString &sessionId) const;
    AcpSessionModel *modelFor(const QString &sessionId) const;
    // The project dock showing `sessionId`, if any.
    AiAgentDock *dockOf(const QString &sessionId) const;

    // Team runs (ADR 0008), set by the team manager. `servers` gives a
    // session's extra MCP servers (the team server) and may turn its question
    // forms off (members never ask the user).
    using McpServersHook = std::function<QJsonArray(const AcpSessionModel &model, bool remote, bool *questionForms)>;
    void setMcpServersHook(McpServersHook hook) { m_mcpServersHook = std::move(hook); }
    // Asked before a session the user closes goes; false keeps it open.
    using BeforeCloseHook = std::function<bool(const QString &sessionId, QWidget *parent)>;
    void setBeforeCloseHook(BeforeCloseHook hook) { m_beforeCloseHook = std::move(hook); }
    bool confirmClose(const QString &sessionId, QWidget *parent) const
    {
        return !m_beforeCloseHook || m_beforeCloseHook(sessionId, parent);
    }
    // New chat for a team member's session (AcpTeamManager::newChat): the
    // error, empty when it reset or will at the member's next idle point.
    using TeamNewChatHook = std::function<QString(const QString &sessionId)>;
    void setTeamNewChatHook(TeamNewChatHook hook) { m_teamNewChatHook = std::move(hook); }
    QString teamNewChat(const QString &sessionId) const
    {
        return m_teamNewChatHook ? m_teamNewChatHook(sessionId) : QStringLiteral("teams are not available");
    }
    // The user's new chat on a team run's orchestrator (Ctrl+N, ai.restart),
    // never an exited / failed session's Restart. `running`: the members
    // still working (empty for any other session). `startOver`: called just
    // before the orchestrator restarts; with `resetMembers` every open
    // member starts over too (returns their names), else nothing changes.
    struct TeamRestartHooks
    {
        std::function<QStringList(const QString &sessionId)> running;
        std::function<QStringList(const QString &sessionId, bool resetMembers)> startOver;
    };
    void setTeamRestartHooks(TeamRestartHooks hooks) { m_teamRestartHooks = std::move(hooks); }
    QStringList teamRunningMembers(const QString &sessionId) const
    {
        return m_teamRestartHooks.running ? m_teamRestartHooks.running(sessionId) : QStringList();
    }
    QStringList teamStartOver(const QString &sessionId, bool resetMembers) const
    {
        return m_teamRestartHooks.startOver ? m_teamRestartHooks.startOver(sessionId, resetMembers) : QStringList();
    }
    bool sessionIsBusy(const QString &sessionId) const;

    // Flush the history worker and quit its thread. Called from
    // NotepadNextApplication's aboutToQuit handler.
    void shutdown();

signals:
    // Informational — emitted right before openAgent() returns. The dock is
    // still parentless at this point; the receiver (MainWindow) docks it.
    void agentOpened(const QString &sessionId, AiAgentDock *dock);

    // Fired once when a runHeadlessPrompt session ends, immediately before
    // closeSession. `ok` is true only for a completed prompt turn.
    void headlessSessionFinished(const QString &sessionId, bool ok);

    // Any session's prompt turn ended. Fires for every connection wired through
    // wireConnectionToModel (local, SSH, headless), so listeners must be cheap
    // or gate themselves (the usage chip does).
    void agentTurnEnded();

    // A session has its model, connection and dock slot (opened, restored or
    // the new half of a restart).
    void sessionAttached(const QString &sessionId);
    // closeSession is about to tear `sessionId` down (never at shutdown).
    void sessionClosing(const QString &sessionId);
    // restartSession replaced `oldSessionId` (gone) by `newSessionId`.
    void sessionReplaced(const QString &oldSessionId, const QString &newSessionId);
    // Switch agent or a reload moved `sessionId` to a new connection.
    void sessionConnectionReplaced(const QString &sessionId);
    // A Switch agent or a reload failed; the session kept its old connection.
    void agentReplaceFailed(const QString &sessionId);

private slots:
    void onIdleReaperTick();
    void onDockDestroyed(QObject *obj);

private:
    struct CatalogWaiter
    {
        QPointer<QObject> context;
        ModelCatalogDone done;
    };
    QHash<QString, QVector<CatalogWaiter>> m_catalogWaiters; // agent id -> callers of the fetch running
    QHash<QString, AcpModelCatalog::Catalog> m_modelCatalogs; // agent id -> last fetched
    void finishModelCatalogFetch(const QString &agentId, const AcpModelCatalog::Catalog &catalog,
                                 const QString &error);

    struct Session
    {
        AcpConnection *connection = nullptr;
        AcpSessionModel *model = nullptr;
        QPointer<AiAgentDock> dock;
        qint64 lastDockDetachedAtMs = 0;
        bool headless = false;
        bool headlessFinished = false;
    };

    void wireConnectionToModel(AcpConnection *conn, AcpSessionModel *model);
    void teardownSession(Session &session);
    void finishHeadlessSession(const QString &sessionId, bool ok);
    AcpConnection *newConnection(const AcpAgentDefinition &agent, remote::ExecutionContext *remoteContext,
                                 const AcpSessionModel *model);
    void configureMcpServers(AcpConnection *conn, bool questionForms, bool remote,
                             const AcpSessionModel *model) const;
    AiAgentDock *newDock(const QString &sessionId, const QString &agentName, const QString &projectId,
                         const QString &sshProfileId, AcpSessionModel *model, AcpConnection *conn);

    // Switch agent and reload steps (see switchAgent, reloadSession).
    struct SwitchOp
    {
        bool reload = false;
        bool stopping = false; // reload: waiting for the old agent to end
        QPointer<AcpConnection> target; // null while the session file is copied
        QPointer<AcpConnection> source;
        AcpAgentDefinition targetAgent;
        QString sourceName;
    };
    void startSwitchTarget(const QString &sessionId, bool resume, const QString &acpSessionId,
                           const QString &cwd);
    void commitSwitch(const QString &sessionId, AcpConnection *target);
    void failSwitch(const QString &sessionId, const QString &reason, const AcpConnection *target = nullptr);
    void abortSwitch(const QString &sessionId);
    // Copy / check Claude Code's session file when there is one, then
    // startSwitchTarget.
    void launchSwitchTarget(const QString &sessionId);
    // Hand `sessionId` over to `conn`: model, dock and view wired, prompts the
    // old connection never sent moved along, the old connection deleted.
    void adoptConnection(const QString &sessionId, AcpConnection *conn, const QString &agentName);
    // Tells a restored session's connection how its first prompt starts the
    // agent: resume, a new session, or why it cannot continue.
    static void prepareRestored(AcpConnection *conn, const AcpAgentDefinition &agent, bool agentMissing,
                                const AcpSessionModel &model, const QString &cwd);
    // Agent settings changed: sessions whose agent has not started yet take them.
    void refreshDormantAgents();
    QHash<QString, SwitchOp> m_switching;
    // Session-file copies; owned so shutdown can wait for them.
    QThreadPool m_switchPool;

    // Open-session list (restored sessions).
    void schedulePersistOpenSessions();
    void persistOpenSessions();
    QVector<QPointer<AiAgentDock>> m_dockOrder; // creation order, for a stable list
    bool m_persistQueued = false;
    bool m_openSessionsFrozen = false;
    bool m_restoring = false;

    AcpAgentRegistry *m_registry = nullptr;
    ApplicationSettings *m_settings = nullptr;
    AcpProtocol::ScheduledJobTracker::NextFireFn m_scheduledNextFire;
    McpServersHook m_mcpServersHook;
    BeforeCloseHook m_beforeCloseHook;
    TeamNewChatHook m_teamNewChatHook;
    TeamRestartHooks m_teamRestartHooks;
    AcpHistoryStore *m_historyStore = nullptr;
    QThread *m_historyThread = nullptr;
    QTimer *m_idleReaperTimer = nullptr;
    AcpConnection::RemoteChannelBuilder m_remoteChannelBuilder; // app-injected (D8)

    QHash<QString, Session> m_sessions;
    QHash<QString, QPointer<AiAgentDock>> m_docksByGroup;
};

#endif // ACP_AGENT_MANAGER_H
