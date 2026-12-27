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

#ifndef ACP_CONNECTION_H
#define ACP_CONNECTION_H

#include <QByteArray>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QList>
#include <QLoggingCategory>
#include <QObject>
#include <QPair>
#include <QPointer>
#include <QSet>
#include <QVector>
#include <QProcess>
#include <QProcessEnvironment>
#include <QString>
#include <QStringList>

#include <functional>
#include <optional>

#include "AcpAgentDefinition.h"
#include "AcpCommandWatch.h"
#include "AcpErrorClassifier.h"
#include "AcpMuse.h"
#include "AcpProtocol.h"
#include "AcpScheduledJobs.h"

Q_DECLARE_LOGGING_CATEGORY(lcAcp)

class QTimer;
class QUrl;
class IAcpProcessChannel;

namespace remote { class ExecutionContext; }

class AcpConnection : public QObject
{
    Q_OBJECT

public:
    explicit AcpConnection(QObject *parent = nullptr);
    ~AcpConnection() override;

    // Spawn the agent child process. Asynchronous — the `initialized()` signal
    // fires after `initialize` + `session/new` (or `session/resume`) complete.
    void spawn(const AcpAgentDefinition &agent, const QString &workingDirectory);

    // Resume this agent session id (`session/resume`, no replay) instead of
    // opening a new one on the next spawn()/wake(). Failure — the agent lacks
    // `sessionCapabilities.resume`, the request errors, or the process dies
    // first — emits resumeFailed() once (errorOccurred/agentExited still fire).
    void setResumeSessionId(const QString &sessionId) { m_resumeSessionId = sessionId; }
    QString resumeSessionId() const { return m_resumeSessionId; }

    // Record what to run without starting it: a restored session's agent
    // starts only when the user sends something (wake()).
    void prepareDormant(const AcpAgentDefinition &agent, const QString &workingDirectory);
    bool isDormant() const { return m_dormant; }
    void wake();
    // A restored conversation that cannot be resumed (agent removed, no saved
    // agent session id): wake() then fails with `reason` instead of spawning,
    // never silently starting a new session under the old transcript.
    void setCannotResume(const QString &reason) { m_cannotResumeReason = reason; }
    // Dormant and its first prompt must wait for a resume (or its failure).
    bool needsResume() const
    {
        return m_dormant && (!m_resumeSessionId.isEmpty() || !m_cannotResumeReason.isEmpty());
    }
    // session/new or session/resume has answered.
    bool isSessionReady() const { return !m_sessionId.isEmpty(); }
    // initialized() again with the last session setup, for a model wired after
    // the fact (Switch agent wires it only once the resume succeeded).
    void reemitInitialized();

    // Factory for the SSH exec-channel transport (D8). It builds an
    // IAcpProcessChannel that runs the agent on the remote host (cwd = the
    // remote workspace root). Injected by the app layer so AcpConnection never
    // links the SSH stack directly — the parameter is the abstract
    // ExecutionContext; the builder downcasts and pulls the connection out.
    using RemoteChannelBuilder = std::function<IAcpProcessChannel *(
        remote::ExecutionContext *ctx, const AcpAgentDefinition &agent,
        const QString &remoteCwd, QObject *parent)>;

    // Mark this connection's NEXT spawn() as remote: probe the binary on `ctx`'s
    // host and, if present, build the agent's transport via `builder` (cwd =
    // workingDirectory passed to spawn, captured at spawn — not re-resolved). A
    // null ctx / builder leaves the connection on the local QProcess path.
    void setRemoteSpawn(remote::ExecutionContext *ctx, RemoteChannelBuilder builder);

    // Auto-approve policy provider — Group 4 will hand a lambda that queries
    // the registry at request time so the latest policy is always observed.
    void setAutoApprovePolicyProvider(std::function<QString()> provider);
    void setMcpServers(const QJsonArray &servers);
    // The environment local agents start from, before their own `env` (default:
    // this process's). The app injects one that follows the user's Windows
    // variables (UserEnvironment::current). Set once at startup.
    using EnvironmentProvider = std::function<QProcessEnvironment()>;
    static void setBaseEnvironmentProvider(EnvironmentProvider provider);
    static QProcessEnvironment baseEnvironment();
    // The reasoning effort saved for an agent id, for one that takes it when it
    // starts (muse, AcpMuse::effortArgs). Set once at startup.
    using StartEffortProvider = std::function<QString(const QString &agentId)>;
    static void setStartEffortProvider(StartEffortProvider provider);
    // The base environment this connection's local agent was started from;
    // baseEnvironment() when it was never started.
    QProcessEnvironment startEnvironment() const { return m_startEnv.value_or(baseEnvironment()); }

    // Reload agent: end the agent process for good while this object still
    // reports it. Cancels the turn, closes the session and stdin, kills it past
    // kStopGraceMs; agentExited always follows, never from inside this call.
    void stopAgent();
    bool isStopping() const { return m_stopping; }
    // The process ended while a turn was open: what the agent was writing then
    // never reached its own transcript.
    bool exitCutTurn() const { return m_exitCutTurn; }
    // Prompts sent before the session was set up, for the connection that
    // replaces this one. This connection no longer sends them.
    struct PendingPrompt
    {
        QString text;
        QList<QPair<QByteArray, QString>> images;
    };
    QList<PendingPrompt> takePendingPrompts();
    // Session name sent with the next session/new or session/resume (Claude
    // Code only: `_meta.claudeCode.options.extraArgs.name` -> `--name`, the
    // name ListAgents shows). A live session is renamed with `/rename`.
    void setSessionName(const QString &name) { m_sessionName = name; }
    // An MCP server named `name` is among those set for new sessions.
    bool hasMcpServer(QLatin1String name) const;

    QString sessionId() const { return m_sessionId; }
    AcpProtocol::AcpAgentInfo agentInfo() const { return m_agentInfo; }
    AcpProtocol::AcpCapabilities capabilities() const { return m_capabilities; }
    QList<AcpProtocol::AcpAuthMethod> authMethods() const { return m_authMethods; }
    // First advertised auth method invocable via JSON-RPC `authenticate`
    // (e.g. agy's `oauth-personal`), or nullopt when none.
    std::optional<AcpProtocol::AcpAuthMethod> preferredRpcAuthMethod() const;
    std::optional<AcpProtocol::AcpTierInfo> tierInfo() const { return m_tierInfo; }
    AcpAgentDefinition definition() const { return m_agent; }
    QString workingDirectory() const { return m_workingDir; }
    remote::ExecutionContext *executionContext() const { return m_execContext; }

    // In-memory ring-buffered debug log of every spawn/stdin/stdout/stderr/error
    // event seen by this connection. Each entry is a single timestamped line.
    // Capped at kDebugLogMaxLines — oldest entries are dropped. Exposed for the
    // dock's "Debug" popup so users can self-diagnose connection failures.
    QStringList debugLog() const { return m_debugLog; }
    void clearDebugLog();

    // Test seam — invokes handleProcessFinished as if the underlying transport
    // (QProcess locally, the SSH exec channel remotely) had exited with the given
    // code/status. Used by exit/restart tests so the suite doesn't need to spawn
    // a real subprocess.
    void simulateProcessFinished(int exitCode, QProcess::ExitStatus status)
    {
        handleProcessFinished(exitCode, status);
    }

    // Test seam — adopt a process channel without spawn() so tests can observe
    // outbound JSON-RPC (e.g. session/cancel) without a real subprocess.
    // Caller must start() the channel afterwards if writes should be delivered.
    void attachChannelForTest(IAcpProcessChannel *channel)
    {
        adoptChannel(channel);
    }

    void setSessionIdForTest(const QString &id) { m_sessionId = id; }
    void setDefinitionForTest(const AcpAgentDefinition &agent)
    {
        m_agent = agent;
        refreshAgentKind();
    }

    // The last promptEnded was the agent's own end of a model cycle (a cycle
    // result), not the quiet-period guess a wake-up turn otherwise ends on.
    // Valid until the next promptStarted.
    bool turnEndConfirmed() const { return m_turnEndConfirmed; }

    // Live background (async) tasks the agent reported via AIR `async_task_*`.
    int backgroundTaskCount() const { return m_liveAsyncTasks.size(); }
    // Live background tasks in spawn order (for a "stop which one?" picker).
    QList<AcpProtocol::AcpBackgroundTask> backgroundTasks() const
    {
        return QList<AcpProtocol::AcpBackgroundTask>(m_liveAsyncTasks.cbegin(), m_liveAsyncTasks.cend());
    }
    bool hasStoppableBackgroundTask() const;
    // Wake-ups / cron jobs the agent scheduled for itself, in creation order.
    const QVector<AcpProtocol::AcpScheduledJob> &scheduledJobs() const { return m_scheduledJobs.jobs(); }
    // Lets one-shot cron jobs expire at their next fire time (default: 7 days).
    void setScheduledNextFireProvider(AcpProtocol::ScheduledJobTracker::NextFireFn fn)
    {
        m_scheduledJobs.setNextFireProvider(std::move(fn));
    }
    // True while background tasks are alive, and for a short grace after the
    // last one finished: Claude Code wakes the model to read the result, and
    // that wake-up turn starts a moment after the task's final state update.
    // agy's backgrounded commands count too while a catch-up watches them, and
    // after the last one ends until agy's wake-up reply arrives.
    // Supervisors (goal judge, auto-compact) must not act before it settles.
    // Includes the external work probe (a team run's members, ADR 0008).
    bool hasPendingBackgroundWork() const;
    // The agent's own background work only (no external probe).
    bool hasOwnBackgroundWork() const;
    // Work outside this agent that its supervisors must wait for, e.g. the
    // members of the team run an orchestrator leads. Call
    // notifyExternalWorkChanged when its answer may have changed.
    void setExternalWorkProbe(std::function<bool()> probe) { m_externalWorkProbe = std::move(probe); }
    void notifyExternalWorkChanged();
    // The current (or last) turn was cancelled by cancelPrompt.
    bool turnCancelled() const { return m_turnCancelled; }
    // The agent process ended; promptEnded for a turn it cut short fires
    // before agentExited, so a promptEnded handler asks this.
    bool processFinished() const { return m_processFinished; }
    // Prompts sent before session/new returned; they go out once it does.
    int pendingPromptCount() const { return int(m_pendingPrompts.size()); }
    // Background work that will wake the agent again: tasks (and the grace
    // after the last one) or a live Monitor watch. Scheduled wake-ups and cron
    // jobs are not counted.
    bool agentWorkPending() const;
    // The same without the external work probe: what would be lost if this
    // agent's process stopped.
    bool ownWorkPending() const;
    // A permission request the user has not answered yet.
    bool hasPendingPermissions() const { return !m_pendingPermissions.isEmpty(); }
    // A call since the last prompt whose last status is `pending` (agy's
    // ask_question waiting for the user's next prompt after end_turn).
    bool questionAwaitsAnswer() const;
    // Command check (GLOSSARY; agy only): commands the agent runs, and asking
    // it about them. `minutes` of silence before the first automatic check;
    // 0 = never on its own.
    void setCommandCheckMinutes(int minutes);
    void setCommandCheckIntervalMsForTest(qint64 ms);
    const QVector<AcpCommandWatch::Command> &runningCommands() const { return m_commandWatch.commands(); }
    const AcpCommandWatch::Command *runningCommand(const QString &toolCallId) const
    {
        return m_commandWatch.find(toolCallId);
    }
    // Something the user must answer first (a question form): no automatic
    // check while it says true.
    void setCommandCheckHold(std::function<bool()> hold) { m_commandCheckHold = std::move(hold); }
    // Asks the agent to look at these running commands (all of them when
    // empty). Steers an open turn, else starts one. False when nothing fits or
    // the agent cannot take a prompt now (a permission waits, exited).
    bool checkCommands(const QStringList &toolCallIds, bool byUser);
    // Asks the agent to stop one command. ACP has no call for it, and
    // cancelling the turn would kill all of them.
    bool stopCommand(const QString &toolCallId);

    void setBackgroundWakeGraceMsForTest(int ms) { m_bgWakeGraceMs = ms; }
    void setWakeIdleEndDelayMsForTest(int ms) { m_wakeIdleEndDelayMs = ms; }
    void setNextStepDelayMsForTest(int ms) { m_nextStepDelayMs = ms; }
    // Catch-up (AcpCatchUp): polling session/list for a turn no stream showed.
    bool catchUpArmed() const { return m_catchUp.armed; }
    void setCatchUpTimingForTest(int pollMs, int settleMs)
    {
        m_catchUpPollMs = pollMs;
        m_catchUpSettleMs = settleMs;
    }
    void setCapabilitiesForTest(const AcpProtocol::AcpCapabilities &caps) { m_capabilities = caps; }
    QJsonArray mcpServersForTest() const { return m_mcpServers; }

public slots:
    // Outbound request slots — wrappers that build params and dispatch.
    void sendPrompt(const QString &text, const QList<QPair<QByteArray, QString>> &images);
    void sendSidePrompt(const QString &text);
    void cancelPrompt();
    // Ask the agent to stop one background task (claude-agent-acp
    // `_session/async_task/stop`). No-op for an unknown task or one the agent
    // did not mark stoppable. The task leaves the live list when the agent
    // reports `stopped`, not here.
    void stopBackgroundTask(const QString &taskId);
    void setMode(const QString &id);
    void setModel(const QString &id);
    void setConfigOption(const QString &id, const QJsonValue &value);
    // ACP `authenticate {methodId}`: runs agent-managed sign-in (e.g. agy's
    // browser OAuth via `oauth-personal`) and automatically resumes session
    // setup when no session is open yet.
    void authenticate(const QString &methodId);
    // ACP `logout`: signs out when `capabilities().authLogout` is true.
    void logout();

    // User-facing reply to an inbound permission request.
    // `outcome` is "selected" or "cancelled".
    void respondToPermission(const QString &requestId, const QString &outcome, const QString &optionId);

signals:
    void initialized(const AcpProtocol::AcpAgentInfo &info,
                     const QList<AcpProtocol::AcpCommandInfo> &availableCommands,
                     const QList<AcpProtocol::AcpModeInfo> &modes,
                     const QString &currentMode,
                     const QList<AcpProtocol::AcpModelInfo> &models,
                     const QString &currentModel,
                     const QList<AcpProtocol::AcpConfigOption> &configOptions);

    // Inbound notification fan-out (typed Qt signals).
    void messageChunk(const QString &chunk, const QString &messageId);
    void thoughtChunk(const QString &chunk, const QString &messageId);
    void toolCallReceived(const AcpProtocol::AcpToolCall &call);
    void toolCallUpdated(const AcpProtocol::AcpToolCallUpdate &update);
    void planReceived(const QList<AcpProtocol::AcpPlanEntry> &plan);
    // The agent's own title for the session (`session_info_update`); empty when
    // the agent cleared it.
    void sessionTitleChanged(const QString &title);
    void availableCommandsUpdated(const QList<AcpProtocol::AcpCommandInfo> &commands);
    void currentModeChanged(const QString &id);
    void configOptionsUpdated(const QList<AcpProtocol::AcpConfigOption> &options);
    void usageUpdated(const AcpProtocol::AcpUsage &usage);
    // Emitted for live `usage_update` notifications, which the agent treats
    // as the authoritative running total — receivers should overwrite their
    // usage snapshot rather than merging.
    void usageReplaced(const AcpProtocol::AcpUsage &usage);
    void promptStarted();
    void promptEnded();

    // Snapshot of live background tasks: how many, and the tool-call ids that
    // started them (tasks whose tool call is not known yet only count). Emitted
    // only when the snapshot changes.
    void asyncTasksChanged(int liveCount, const QStringList &liveToolCallIds);
    // All background tasks finished and no wake-up turn followed within the
    // grace window. If a wake-up turn did start, its promptEnded is the settle
    // signal instead and this stays silent.
    void backgroundIdle();
    // notifyExternalWorkChanged was called (the probe may answer differently).
    void externalWorkChanged();
    // Live ScheduleWakeup / CronCreate jobs changed (display only: the agent
    // offers no host-side way to cancel them). Emitted only on a real change.
    void scheduledJobsChanged();
    // runningCommands() changed in what the user sees: one went to the
    // background, ended, or is overdue.
    void runningCommandsChanged();
    // The agent was asked to check these commands.
    void commandsChecked(const QVector<AcpCommandWatch::Command> &commands, bool byUser);
    void commandStopRequested(const AcpCommandWatch::Command &command);
    // Still running after kChecksBeforeAlert automatic checks.
    void commandOverdue(const AcpCommandWatch::Command &command);
    // A permission request arrived, was answered, or was dropped (agent exit):
    // hasPendingPermissions() may have flipped.
    void pendingPermissionsChanged();

    void permissionRequested(const AcpProtocol::AcpPermissionRequest &req);
    // A pending permission request was answered `cancelled` by the client, not
    // the user (turn cancelled or ended, agent exited): its prompt goes away.
    void permissionRequestClosed(const QString &requestId);

    void requestFailed(const QString &message);
    void errorOccurred(AcpErrorClassifier::AcpErrorKind kind, const QString &friendly);
    // PromptResult returned a non-normal stopReason (`max_tokens`,
    // `max_turn_requests`, `refusal`).
    void turnStoppedAbnormally(const QString &stopReason);
    // authenticate() needs the user in a browser: `message` says what to do
    // there (it may hold a code to enter).
    void signInLinkReceived(const QUrl &url, const QString &message);
    // Outcome of authenticate() / logout() RPC calls.
    void authenticationFinished(bool ok, const QString &error);
    void logoutFinished(bool ok, const QString &error);
    // The session set with setResumeSessionId() could not be resumed.
    void resumeFailed(const QString &reason);
    void debugLogAppended(const QString &line);

    // Emitted when the agent child process exits mid-session. Listeners
    // (AcpSessionView) surface an "Agent exited" banner with a Restart
    // affordance. No auto-reconnect is attempted; the user must click Restart.
    void agentExited(int exitCode, QProcess::ExitStatus exitStatus);

    void fileWrittenOnDisk(const QString &canonicalPath);

private slots:
    void handleStdoutReady(const QByteArray &chunk);
    void handleStderrReady(const QByteArray &chunk);
    void handleProcessError(QProcess::ProcessError err, const QString &message);
    void handleProcessFinished(int exitCode, QProcess::ExitStatus status);

private:
    using Callback = std::function<void(const QJsonValue &result, const QJsonValue &error)>;

    // Build the local QProcess transport for `agent`/`workingDirectory` and start
    // it (the prior spawn() body, now behind the IAcpProcessChannel seam). Does
    // all the spawn debug logging so a local session logs exactly as before.
    void spawnLocal(const AcpAgentDefinition &agent, const QString &workingDirectory);
    // Probe the agent binary on the remote host (`command -v <binary>`); present →
    // build the SSH transport via m_remoteChannelBuilder and start it; absent →
    // emit a clear error and STOP (no local fallback). cwd captured at spawn.
    void spawnRemote(const AcpAgentDefinition &agent, const QString &workingDirectory);
    // Wire an IAcpProcessChannel's signals into this connection and adopt it as
    // m_channel. Shared by the local and remote paths.
    void adoptChannel(IAcpProcessChannel *channel);

    void initializeHandshake();
    void sendInitialize();
    void sendNewSession();
    void sendResumeSession();
    // `_meta` for session/new, /resume and the catch-up's /load: the Claude
    // Code session name, or agy's system-prompt addition (antigravitySessionMeta).
    void insertSessionMeta(QJsonObject &params) const;
    // Shared tail of session/new and session/resume: catalogs, initialized(),
    // flush of prompts queued meanwhile.
    void finishSessionSetup(const QJsonObject &result, const char *method);
    // Raw session/close (when the agent takes it): nothing reads a reply.
    void writeSessionClose();
    void failResume(const QString &reason);

    int sendRequest(const char *method, const QJsonValue &params, const Callback &cb);
    void sendNotification(const char *method, const QJsonValue &params);
    void sendResponse(const QJsonValue &id, const QJsonValue &result);
    void sendErrorResponse(const QJsonValue &id, int code, const QString &message);

    void dispatchFrame(const QString &frame);
    void handleInboundRequest(const QJsonValue &id, const QString &method, const QJsonObject &params);
    void handleInboundNotification(const QString &method, const QJsonObject &params);
    // One session/update. `background`: progress of work beside the turn, which
    // neither starts a turn nor holds one open (AcpMuse).
    void applySessionUpdate(const QJsonObject &update, bool background);
    void handleElicitation(const QJsonValue &id, const QJsonObject &params);

    // Inbound request handlers.
    void handleFsReadTextFile(const QJsonValue &id, const QJsonObject &params);
    void handleFsWriteTextFile(const QJsonValue &id, const QJsonObject &params);
    void handleTerminalCreate(const QJsonValue &id, const QJsonObject &params);
    void handleTerminalOutput(const QJsonValue &id, const QJsonObject &params);
    void handleTerminalWaitForExit(const QJsonValue &id, const QJsonObject &params);
    void handleTerminalKill(const QJsonValue &id, const QJsonObject &params);
    void handleTerminalRelease(const QJsonValue &id, const QJsonObject &params);
    void handleRequestPermission(const QJsonValue &id, const QJsonObject &params, bool nestedOutcome);
    void handleExtMethod(const QJsonValue &id, const QJsonObject &params);

    // Path sandbox: canonicalize + check against the working dir.
    bool sandboxRead(const QString &rawPath, QString *canonicalOut, QString *errorOut) const;
    bool sandboxWrite(const QString &rawPath, QString *canonicalOut, QString *errorOut) const;

    void cancelAllPendingPermissions(bool notify = true);
    void emitClassifiedError(const QString &raw);

    // Idempotent prompt-lifecycle wrappers. The agent may also signal these via
    // session/update (prompt_start / prompt_end) — both code paths route
    // through these helpers so listeners (model + view) see exactly one
    // promptStarted/promptEnded per turn regardless of which agent emits what.
    void beginPrompt();
    void endPrompt();
    void notePromptOpened();
    void notePromptClosed();
    void noteStreamingActivity();
    void schedulePromptIdleEnd(int delayMs = -1);
    // A model cycle reached its SDK result (usage_update with `cost`): ends a
    // wake-up turn now instead of on the quiet-period guess.
    void noteModelCycleResult();
    // True while the agent still has unfinished work the idle timer cannot
    // see as traffic: an open tool call or a permission waiting on the user.
    // Daemon commands do not count: the agent does not wait for them.
    bool hasOpenWork() const;
    void trackToolCallStatus(const QString &toolCallId, const QString &status);
    // A permission request may name its call by id only (muse): what the call
    // itself said, for the prompt and the own-tool check.
    void noteToolCallInfo(const QJsonObject &update, bool started);
    QJsonObject completedToolCall(QJsonObject toolCall) const;
    // muse: calls still open at a turn's end are a subagent's it lost track of.
    void settleOpenToolCalls();
    // Tells the model that each still-open tool call outlived its turn (see the
    // session/prompt result): emits a `backgrounded` update per call.
    void markOpenToolCallsBackgrounded();
    // The same for daemons a wake-up turn leaves behind.
    void releaseOpenDaemons();

    // Command check (AcpCommandWatch).
    bool isAntigravity() const { return m_isAntigravity; }
    void refreshAgentKind();

    // Reasoning effort of an agent that takes it on its command line (muse):
    // offered as a config option of ours. A new choice restarts the process
    // (session/resume) before the next prompt that finds nothing running.
    bool hostsEffort() const;
    QList<AcpProtocol::AcpConfigOption> readConfigOptions(const QJsonArray &options);
    void setHostEffort(const QString &effort);
    bool effortRestartDue() const;
    void restartForEffort();
    void closeInputForRestart(bool force);
    void onRestartTimer();
    void respawn();
    void watchCommand(const QString &toolCallId, const QString &name, const QString &status,
                      const QJsonObject &rawInput);
    void rearmCommandTimer();
    void onCommandTimer();
    // A host note for the agent, now: into the open turn, or as a new one.
    bool sendAgentNote(const QString &text);

    // Catch-up for turns the agent runs with no stream open (agy: a background
    // command that ends after `end_turn` wakes the model, and only a
    // session/load replay shows it). While calls left running exist, poll
    // session/list; when the session's `updatedAt` moves, load it, capture the
    // replay (never rendered) and feed only what is missing (AcpCatchUp) as a
    // wake-up turn. Settles once those calls are final and `updatedAt` holds
    // for m_catchUpSettleMs. Needs loadSession + sessionCapabilities.list.
    // Never on agy >= 1.6.1: it streams those turns itself, and a session/load
    // kills the commands it is running.
    bool catchUpSupported() const;
    void armCatchUp();
    void disarmCatchUp();
    void scheduleCatchUpPoll();
    void pollCatchUp();
    void requestCatchUpList(const QString &cursor, int page);
    void onCatchUpUpdatedAt(const QString &updatedAt);
    // Loads the session and applies the missing part; `then` runs afterwards
    // (also on failure). Calls during a load queue behind it.
    void runCatchUpLoad(std::function<void()> then = {});
    void applyCatchUp(const QList<QJsonObject> &replay);
    void applyAsyncTaskEvent(const AcpProtocol::AcpAsyncTaskEvent &ev);
    void emitAsyncTasksIfChanged();
    // Feed a tool_call / tool_call_update payload to the scheduled-job tracker.
    void noteScheduledJobUpdate(const QJsonObject &update);
    // Re-arm the single-shot expiry timer for the earliest job, or stop it.
    void rearmScheduledJobExpiry();
    void dispatchSessionPrompt(const QString &text, const QList<QPair<QByteArray, QString>> &images);
    void startSessionBusyRetry(const QString &text, const QList<QPair<QByteArray, QString>> &images);
    void stopSessionBusyRetry();

    // Append a single line to the debug ring buffer and also forward to the
    // lcAcp logging category. Safe to call from anywhere on the owning thread.
    void appendDebugLog(QString line);
    void appendDebugFrameLog(const char *direction, const QByteArray &bytes);

    struct TerminalState {
        QProcess *proc = nullptr;
        QByteArray buffer;
        bool truncated = false;
        int outputByteLimit = 256 * 1024;
        std::optional<QPair<int, QString>> exitStatus;
        QList<std::function<void()>> waiters;
    };

    void appendTerminalOutput(TerminalState &state, const QByteArray &chunk);

    IAcpProcessChannel *m_channel = nullptr; // owned (child); local or SSH transport
    remote::ExecutionContext *m_execContext = nullptr; // not owned; set for remote spawn
    RemoteChannelBuilder m_remoteChannelBuilder;       // app-injected; SSH transport factory
    QByteArray m_stdoutBuffer;
    QByteArray m_stderrBuffer;

    int m_nextRequestId = 1;
    QHash<int, Callback> m_pending;
    QHash<int, QString> m_pendingMethod;

    AcpAgentDefinition m_agent;
    QString m_workingDir;
    QString m_workingDirCanonical;

    QString m_sessionId;
    QString m_resumeSessionId;
    bool m_resumePending = false; // spawned with a resume id, not answered yet
    bool m_dormant = false;
    QString m_cannotResumeReason;
    AcpProtocol::AcpAgentInfo m_agentInfo;
    AcpProtocol::AcpCapabilities m_capabilities;
    QList<AcpProtocol::AcpAuthMethod> m_authMethods;
    std::optional<AcpProtocol::AcpTierInfo> m_tierInfo;
    QList<AcpProtocol::AcpCommandInfo> m_availableCommands;
    QList<AcpProtocol::AcpModeInfo> m_modes;
    QString m_currentMode;
    QList<AcpProtocol::AcpModelInfo> m_models;
    QString m_currentModel;
    QList<AcpProtocol::AcpConfigOption> m_configOptions;
    QJsonArray m_mcpServers;
    QString m_sessionName;

    QHash<QString, std::function<void(const QString &outcome, const QString &optionId)>> m_pendingPermissions;
    // Tool calls reported but not yet in a final state. Wake-up turns have no
    // session/prompt to bound them, so this is what keeps the turn open while
    // a long tool runs silently. id -> last status.
    QHash<QString, QString> m_openToolCalls;
    // Advisor is a server tool whose result the adapter drops; its trailing
    // "failed" update is normalized to completed (see tool_call_update).
    QSet<QString> m_advisorToolCallIds;
    // agy update_steps calls still open: shown as the plan, never as cards.
    QSet<QString> m_planToolCallIds;
    // Catch-up state (see armCatchUp).
    struct CatchUp
    {
        bool armed = false;
        bool listInFlight = false;
        bool loadInFlight = false;
        QString updatedAt;        // baseline; empty until the first list answer
        qint64 settledSinceMs = 0; // calls final and updatedAt unchanged since
        int pollDelayMs = 0;
        QList<QJsonObject> replay; // session/update objects captured during a load
        QList<std::function<void()>> afterLoad;
    } m_catchUp;
    QTimer *m_catchUpTimer = nullptr;
    // First poll interval; it backs off x1.5 to kCatchUpMaxPollMs while
    // nothing moves.
    int m_catchUpPollMs = 3000;
    static constexpr int kCatchUpMaxPollMs = 15000;
    // agy's reply to a finished command came 36 s after its completion was
    // recorded (gemini-4, 2026-11-16): wait well past that before settling.
    int m_catchUpSettleMs = 90000;
    bool m_isAntigravity = false;
    bool m_isMuse = false;
    // agy >= 1.6.1 and muse send what happens outside a session/prompt as it
    // happens.
    bool m_streamsOutsidePrompts = false;
    AcpMuse::UpdateAdapter m_museUpdates;
    QHash<QString, QJsonObject> m_toolCallInfo; // open calls, see completedToolCall
    bool m_authenticating = false;

    enum class Restart { None, Closing, Starting };
    Restart m_restart = Restart::None;
    bool m_restartInputClosed = false;
    QTimer *m_restartTimer = nullptr;
    QList<std::function<void()>> m_afterRestart; // settings changed meanwhile
    bool m_hostEffort = false;    // the effort option shown is ours
    bool m_effortRefused = false; // the agent does not start with one
    bool m_handshakeDone = false; // this process answered `initialize`
    QString m_effort;                      // this process's
    std::optional<QString> m_wantedEffort; // the user's; "" = the agent's default
    AcpCommandWatch m_commandWatch;
    QTimer *m_commandTimer = nullptr;
    std::function<bool()> m_commandCheckHold;
    // What the client has seen, for AcpCatchUp::missingUpdates.
    QString m_turnText;                  // main-agent text since the last prompt
    QHash<QString, QString> m_toolStatus; // every tool call: id -> last status
    QSet<QString> m_leftRunning;          // calls open at a turn's end, not final yet
    // A watched left-running call ended outside any session/prompt (seen by a
    // catch-up): agy now wakes the model, and its reply can come tens of
    // seconds later. Pending work until a main-agent update of that reply
    // arrives, a prompt goes out, or m_catchUpSettleMs passes.
    bool m_wakeReplyDue = false;
    QTimer *m_wakeReplyTimer = nullptr;
    // Left-running calls count as background work only while a catch-up
    // watches them: nothing else would ever report their end.
    bool watchesLeftRunning() const { return m_catchUp.armed && !m_leftRunning.isEmpty(); }
    void noteWakeReplyArrived(const QJsonObject &update);
    void clearWakeReplyDue();
    QVector<AcpProtocol::AcpBackgroundTask> m_liveAsyncTasks; // spawn order; a handful at most
    int liveTaskIndex(const QString &taskId) const;
    QStringList m_lastEmittedAsyncToolIds;
    int m_lastEmittedAsyncCount = 0;
    int m_lastEmittedLiveTaskCount = 0; // m_liveAsyncTasks part of the count above
    QTimer *m_bgIdleTimer = nullptr;
    AcpProtocol::ScheduledJobTracker m_scheduledJobs;
    QTimer *m_scheduledExpiryTimer = nullptr; // fires at the earliest job expiry, no polling
    // Observed gap task-completed -> wake-up turn: ~1.4 s (claude-agent-acp
    // 0.89.1). Generous margin for a slow model start.
    static constexpr int kBackgroundWakeGraceMs = 8000;
    int m_bgWakeGraceMs = kBackgroundWakeGraceMs;
    std::function<QString()> m_autoApproveProvider;
    std::function<bool()> m_externalWorkProbe;
    bool m_turnCancelled = false;
    bool m_processFinished = false;
    bool m_stopping = false;    // stopAgent() called
    bool m_exitCutTurn = false; // see exitCutTurn()
    std::optional<QProcessEnvironment> m_startEnv; // set by spawnLocal

    QHash<QString, TerminalState> m_terminals;
    int m_nextTerminalSeq = 1;

    // Prompts submitted by the user before `session/new` returned. We enqueue
    // here when m_sessionId is still empty and flush the queue in the
    // session/new success callback — otherwise the prompt goes out with an
    // empty sessionId and the agent rejects it with "Session not found".
    QList<PendingPrompt> m_pendingPrompts;
    bool m_promptInFlight = false;
    int m_openPrompts = 0;
    bool m_turnHadOpenPrompt = false;
    bool m_promptProducedOutput = false;
    bool m_turnEndConfirmed = false;
    // Observed pauses between thinking deltas in a wake-up turn (no open
    // session/prompt): p50 ~2.0 s, p95 ~2.9 s. Confirmed cycle ends arrive
    // immediately via noteModelCycleResult(); this fallback only closes
    // unconfirmed wake-up turns without splitting normal streaming pauses.
    static constexpr int kWakePromptIdleEndDelayMs = 3000;
    int m_wakeIdleEndDelayMs = kWakePromptIdleEndDelayMs;
    // muse never confirms the end of a wake-up turn, but after a tool result
    // its model always goes on, often later than the pause above (seen: 4.2 s
    // for a short answer). Until it does, only this long silence ends the turn.
    static constexpr int kMuseNextStepDelayMs = 30000;
    int m_nextStepDelayMs = kMuseNextStepDelayMs;
    bool m_nextStepDue = false;
    QTimer *m_promptIdleEndTimer = nullptr;
    QTimer *m_sessionBusyRetryTimer = nullptr;
    PendingPrompt m_busyRetryPrompt;
    bool m_busyRetryPending = false;
    int m_busyRetryElapsedMs = 0;
    int m_busyRetryDelayMs = 0;

    static constexpr int kDebugLogMaxLines = 2000;
    static constexpr int kDebugLogLineMaxChars = 4096;
    QStringList m_debugLog;
};

#endif // ACP_CONNECTION_H
