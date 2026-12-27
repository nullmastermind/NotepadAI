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

#include "AcpConnection.h"

#include "AcpAgentBrand.h"
#include "AcpCatchUp.h"

#include "AcpTeamWire.h"
#include "GrillMeForm.h"

#include "IAcpProcessChannel.h"
#include "LocalAcpProcessChannel.h"
#include "remote/ExecutionContext.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcessEnvironment>
#include <QStandardPaths>
#include <QVersionNumber>
#include <QTextStream>
#include <QTime>
#include <QTimer>
#include <QUrl>
#include <QUuid>

#include <algorithm>
#include <limits>
#include <utility>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

#ifndef APP_VERSION
#define APP_VERSION "0.0.0"
#endif

Q_LOGGING_CATEGORY(lcAcp, "notepadnext.acp")

namespace {

QString rpcIdKey(const QJsonValue &id)
{
    if (id.isDouble())
        return QString::number(id.toInt());
    if (id.isString())
        return id.toString();
    return QString::number(id.toVariant().toInt());
}

constexpr int kJsonRpcInvalidParams = -32602;
constexpr int kJsonRpcMethodNotFound = -32601;
constexpr int kPromptIdleEndDelayMs = 250;
// stopAgent: how long the agent may take to exit after EOF, and then how long
// its kill may take to be reported.
constexpr int kStopGraceMs = 3000;
constexpr int kStopKillReportMs = 1000;
constexpr int kSessionBusyRetryInitialMs = 200;
constexpr int kSessionBusyRetryMaxDelayMs = 2000;
constexpr int kSessionBusyRetryGiveUpMs = 10000;

QJsonObject makeRpcEnvelope(const QJsonValue &id, const QString &method, const QJsonValue &params)
{
    QJsonObject obj;
    obj.insert(QStringLiteral("jsonrpc"), QStringLiteral("2.0"));
    if (!id.isUndefined()) {
        obj.insert(QStringLiteral("id"), id);
    }
    if (!method.isEmpty()) {
        obj.insert(QStringLiteral("method"), method);
    }
    if (!params.isUndefined() && !params.isNull()) {
        obj.insert(QStringLiteral("params"), params);
    }
    return obj;
}

QString rpcErrorMessage(const QJsonValue &error)
{
    if (error.isObject()) {
        const QJsonObject o = error.toObject();
        return o.value(QStringLiteral("message")).toString();
    }
    if (error.isString()) {
        return error.toString();
    }
    return QString();
}

QList<AcpProtocol::AcpConfigOption> parseConfigOptions(const QJsonArray &arr)
{
    QList<AcpProtocol::AcpConfigOption> out;
    for (const auto &v : arr) {
        const QJsonObject o = v.toObject();
        AcpProtocol::AcpConfigOption co;
        co.id = o.value(QStringLiteral("id")).toString();
        co.name = o.value(QStringLiteral("name")).toString();
        co.description = o.value(QStringLiteral("description")).toString();
        co.category = o.value(QStringLiteral("category")).toString();
        // Spec: `currentValue`. Tolerate legacy flat `value`.
        co.currentValue = o.contains(QStringLiteral("currentValue"))
            ? o.value(QStringLiteral("currentValue"))
            : o.value(QStringLiteral("value"));
        // Spec: `options` (array of {value, name}). Tolerate legacy
        // `choices` (array of strings).
        if (o.contains(QStringLiteral("options"))) {
            for (const auto &cv : o.value(QStringLiteral("options")).toArray()) {
                const QJsonObject co2 = cv.toObject();
                AcpProtocol::AcpConfigOptionChoice ch;
                ch.value = co2.value(QStringLiteral("value")).toString();
                ch.name = co2.value(QStringLiteral("name")).toString();
                ch.description = co2.value(QStringLiteral("description")).toString();
                if (ch.name.isEmpty()) ch.name = ch.value;
                if (!ch.value.isEmpty()) co.options.append(ch);
            }
        } else {
            for (const auto &cv : o.value(QStringLiteral("choices")).toArray()) {
                AcpProtocol::AcpConfigOptionChoice ch;
                ch.value = cv.toString();
                ch.name = cv.toString();
                if (!ch.value.isEmpty()) co.options.append(ch);
            }
        }
        out.append(co);
    }
    return out;
}

QString contentArrayText(const QJsonArray &arr)
{
    QString out;
    for (const auto &v : arr) {
        if (!v.isObject()) {
            continue;
        }
        const QJsonObject obj = v.toObject();
        const QString type = obj.value(QStringLiteral("type")).toString();
        QString text;
        if (type == QLatin1String("text")) {
            text = obj.value(QStringLiteral("text")).toString();
        } else if (type == QLatin1String("resource_link") || type == QLatin1String("resource")) {
            text = AcpProtocol::contentBlockToChunkText(obj);
        } else if (type == QLatin1String("content")) {
            const QJsonObject inner = obj.value(QStringLiteral("content")).toObject();
            const QString innerType = inner.value(QStringLiteral("type")).toString();
            if (innerType == QLatin1String("text")
                || innerType == QLatin1String("resource_link")
                || innerType == QLatin1String("resource")) {
                text = AcpProtocol::contentBlockToChunkText(inner);
            }
        }
        if (text.isEmpty()) {
            continue;
        }
        if (!out.isEmpty()) {
            out.append(QStringLiteral("\n\n"));
        }
        out.append(text.trimmed());
    }
    return out.trimmed();
}

// ACP `pending`: the call has not started (input still streaming, or waiting
// on the user). agy's ask_question sits here after printing its question and
// ending the turn; the user's next prompt is the answer. Never running work.
bool toolCallNotStarted(const QString &status)
{
    return status == QLatin1String("pending");
}

} // namespace

AcpConnection::AcpConnection(QObject *parent)
    : QObject(parent)
{
    m_promptIdleEndTimer = new QTimer(this);
    m_promptIdleEndTimer->setSingleShot(true);
    connect(m_promptIdleEndTimer, &QTimer::timeout, this, [this]() {
        if (m_openPrompts > 0 || m_busyRetryPending || hasOpenWork())
            return;
        endPrompt();
    });

    m_bgIdleTimer = new QTimer(this);
    m_bgIdleTimer->setSingleShot(true);
    connect(m_bgIdleTimer, &QTimer::timeout, this, [this]() {
        if (m_liveAsyncTasks.isEmpty() && !watchesLeftRunning() && !m_wakeReplyDue && !m_promptInFlight)
            emit backgroundIdle();
    });

    m_wakeReplyTimer = new QTimer(this);
    m_wakeReplyTimer->setSingleShot(true);
    connect(m_wakeReplyTimer, &QTimer::timeout, this, [this]() {
        if (!m_wakeReplyDue)
            return;
        m_wakeReplyDue = false;
        appendDebugLog(QStringLiteral("catch-up: no wake-up reply after the background command"));
        if (!hasPendingBackgroundWork() && !m_promptInFlight)
            emit backgroundIdle();
    });

    m_scheduledExpiryTimer = new QTimer(this);
    m_scheduledExpiryTimer->setSingleShot(true);
    connect(m_scheduledExpiryTimer, &QTimer::timeout, this, [this]() {
        if (m_scheduledJobs.expire(QDateTime::currentMSecsSinceEpoch()))
            emit scheduledJobsChanged();
        rearmScheduledJobExpiry();
    });

    m_catchUpTimer = new QTimer(this);
    m_catchUpTimer->setSingleShot(true);
    connect(m_catchUpTimer, &QTimer::timeout, this, &AcpConnection::pollCatchUp);

    // Fires only when a running command has something due; no polling.
    m_commandTimer = new QTimer(this);
    m_commandTimer->setSingleShot(true);
    connect(m_commandTimer, &QTimer::timeout, this, &AcpConnection::onCommandTimer);

    m_restartTimer = new QTimer(this);
    m_restartTimer->setSingleShot(true);
    connect(m_restartTimer, &QTimer::timeout, this, &AcpConnection::onRestartTimer);

    m_sessionBusyRetryTimer = new QTimer(this);
    m_sessionBusyRetryTimer->setSingleShot(true);
    connect(m_sessionBusyRetryTimer, &QTimer::timeout, this, [this]() {
        if (!m_busyRetryPending)
            return;
        dispatchSessionPrompt(m_busyRetryPrompt.text, m_busyRetryPrompt.images);
    });
}

AcpConnection::~AcpConnection()
{
    cancelAllPendingPermissions(/*notify=*/false);
    // Tear down terminals.
    for (auto it = m_terminals.begin(); it != m_terminals.end(); ++it) {
        if (it.value().proc) {
            it.value().proc->kill();
            it.value().proc->deleteLater();
        }
    }
    m_terminals.clear();

    // End the agent transport while this object is still whole, so a final
    // finished()/error chunk can't fire into a half-destroyed connection. The
    // channel is a child QObject and is deleted with us.
    if (m_channel) {
        m_channel->disconnect(this);
        // Let the agent end the session itself: session/close (agy stops the
        // session's subagents and background commands), then EOF, so it saves
        // its conversation before exiting. Written raw: nothing reads a reply,
        // and nothing may be logged or emitted from a dying connection.
        writeSessionClose();
        m_channel->shutdown();
    }
}

void AcpConnection::setRemoteSpawn(remote::ExecutionContext *ctx, RemoteChannelBuilder builder)
{
    m_execContext = ctx;
    m_remoteChannelBuilder = std::move(builder);
}

void AcpConnection::setAutoApprovePolicyProvider(std::function<QString()> provider)
{
    m_autoApproveProvider = std::move(provider);
}

namespace {
AcpConnection::EnvironmentProvider &environmentProvider()
{
    static AcpConnection::EnvironmentProvider provider;
    return provider;
}

AcpConnection::StartEffortProvider &startEffortProvider()
{
    static AcpConnection::StartEffortProvider provider;
    return provider;
}
} // namespace

void AcpConnection::setBaseEnvironmentProvider(EnvironmentProvider provider)
{
    environmentProvider() = std::move(provider);
}

QProcessEnvironment AcpConnection::baseEnvironment()
{
    const EnvironmentProvider &provider = environmentProvider();
    return provider ? provider() : QProcessEnvironment::systemEnvironment();
}

void AcpConnection::setStartEffortProvider(StartEffortProvider provider)
{
    startEffortProvider() = std::move(provider);
}

QList<AcpConnection::PendingPrompt> AcpConnection::takePendingPrompts()
{
    return std::exchange(m_pendingPrompts, {});
}

void AcpConnection::stopAgent()
{
    if (m_stopping)
        return;
    m_stopping = true;
    appendDebugLog(QStringLiteral("process: stopping the agent"));
    // A transport that reports no exit of its own (kill() on an SSH channel, a
    // process that never came up): report it here, once.
    const auto reportExit = [this]() {
        if (!m_processFinished)
            handleProcessFinished(-1, QProcess::CrashExit);
    };
    if (!m_channel || !m_channel->isRunning()) {
        m_processFinished = false; // it may have ended before: report again
        QTimer::singleShot(0, this, reportExit);
        return;
    }
    cancelPrompt();
    writeSessionClose();
    m_channel->closeInput();
    if (!m_channel->isRunning()) {
        QTimer::singleShot(0, this, reportExit);
        return;
    }
    QTimer::singleShot(kStopGraceMs, this, [this, reportExit]() {
        if (m_processFinished)
            return;
        m_channel->kill();
        QTimer::singleShot(kStopKillReportMs, this, reportExit);
    });
}

void AcpConnection::writeSessionClose()
{
    if (!m_capabilities.sessionClose || m_sessionId.isEmpty() || !m_channel || !m_channel->isRunning())
        return;
    const QJsonObject close = makeRpcEnvelope(
        QJsonValue(m_nextRequestId++), QString::fromLatin1(AcpProtocol::kMethodSessionClose),
        QJsonObject{{QStringLiteral("sessionId"), m_sessionId}});
    m_channel->write(QJsonDocument(close).toJson(QJsonDocument::Compact) + '\n');
}

void AcpConnection::setMcpServers(const QJsonArray &servers)
{
    m_mcpServers = servers;
}

bool AcpConnection::hasMcpServer(QLatin1String name) const
{
    return std::any_of(m_mcpServers.cbegin(), m_mcpServers.cend(), [name](const QJsonValue &server) {
        return server.toObject().value(QStringLiteral("name")).toString() == name;
    });
}

void AcpConnection::spawn(const AcpAgentDefinition &agent, const QString &workingDirectory)
{
    m_agent = agent;
    refreshAgentKind();
    m_workingDir = workingDirectory;
    m_dormant = false;
    m_resumePending = !m_resumeSessionId.isEmpty();

    // A new process: nothing said to or by the one before it counts.
    m_pending.clear();
    m_pendingMethod.clear();
    m_stdoutBuffer.clear();
    m_stderrBuffer.clear();
    m_toolCallInfo.clear();
    m_museUpdates = {};
    m_handshakeDone = false;
    m_authenticating = false;
    if (hostsEffort()) {
        if (!m_wantedEffort) {
            const StartEffortProvider &saved = startEffortProvider();
            const QString effort = saved ? saved(agent.id) : QString();
            m_wantedEffort = AcpMuse::isEffortTier(effort) ? effort : QString();
        }
        m_effort = *m_wantedEffort;
    }
    // m_agent stays what the user configured.
    const AcpAgentDefinition started = AcpMuse::isMuseAgent(agent) ? AcpMuse::withDefaults(agent) : agent;

    // Working-dir identity for the path sandbox. For a remote workspace the path
    // lives on another machine, so a local QFileInfo::canonicalFilePath would
    // return empty / a wrong local path — keep it lexical instead (the remote
    // agent enforces its own fs boundaries; our sandbox guards the local fs path
    // which is irrelevant remotely).
    const bool remote = m_execContext && m_execContext->isRemote() && m_remoteChannelBuilder;
    if (remote) {
        m_workingDirCanonical = QDir::cleanPath(workingDirectory);
    } else {
        m_workingDirCanonical = QFileInfo(workingDirectory).canonicalFilePath();
        if (m_workingDirCanonical.isEmpty()) {
            m_workingDirCanonical = QDir::cleanPath(workingDirectory);
        }
    }

    if (remote) {
        AcpAgentDefinition remoteAgent = started;
        remoteAgent.args += AcpMuse::effortArgs(m_effort, /*throughLauncher=*/false);
        spawnRemote(remoteAgent, workingDirectory);
    } else {
        spawnLocal(started, workingDirectory);
    }
}

void AcpConnection::spawnLocal(const AcpAgentDefinition &agent, const QString &workingDirectory)
{
    QProcessEnvironment env = baseEnvironment();
    m_startEnv = env;
    for (auto it = agent.env.constBegin(); it != agent.env.constEnd(); ++it) {
        env.insert(it.key(), it.value());
    }

#ifdef Q_OS_WIN
    const bool isPosix = false;
    // In the PATH the agent will get first: it may be newer than this process's.
    QString resolved = QStandardPaths::findExecutable(
        agent.command, env.value(QStringLiteral("PATH")).split(QDir::listSeparator(), Qt::SkipEmptyParts));
    if (resolved.isEmpty())
        resolved = QStandardPaths::findExecutable(agent.command);
    if (resolved.isEmpty()) {
        resolved = agent.command;
    }
    const bool throughLauncher = !resolved.endsWith(QLatin1String(".exe"), Qt::CaseInsensitive);
    const auto argv = AcpProtocol::buildSpawnArgv(
        agent.command, agent.args + AcpMuse::effortArgs(m_effort, throughLauncher), isPosix, resolved);
#else
    const bool isPosix = true;
    const auto argv = AcpProtocol::buildSpawnArgv(
        agent.command, agent.args + AcpMuse::effortArgs(m_effort, /*throughLauncher=*/false), isPosix);
#endif

    {
        QStringList envOverrides;
        envOverrides.reserve(agent.env.size());
        for (auto it = agent.env.constBegin(); it != agent.env.constEnd(); ++it) {
            envOverrides.append(it.key() + QStringLiteral("=") + it.value());
        }
        appendDebugLog(QStringLiteral("spawn: program=%1").arg(argv.program));
        if (!argv.nativeArgumentsLine.isEmpty()) {
            appendDebugLog(QStringLiteral("spawn: nativeArguments=%1").arg(argv.nativeArgumentsLine));
        } else {
            appendDebugLog(QStringLiteral("spawn: args=[%1]").arg(argv.arguments.join(QStringLiteral(", "))));
        }
        appendDebugLog(QStringLiteral("spawn: cwd=%1").arg(workingDirectory));
        if (!envOverrides.isEmpty()) {
            appendDebugLog(QStringLiteral("spawn: env-overrides=[%1]").arg(envOverrides.join(QStringLiteral(", "))));
        }
#ifdef Q_OS_WIN
        appendDebugLog(QStringLiteral("spawn: PATH-resolved-command=%1").arg(resolved));
#endif
    }

    adoptChannel(new LocalAcpProcessChannel(argv, env, workingDirectory, this));
    m_channel->start();
}

void AcpConnection::spawnRemote(const AcpAgentDefinition &agent, const QString &workingDirectory)
{
    appendDebugLog(QStringLiteral("spawn: remote host=%1 cwd=%2")
                       .arg(m_execContext->displayName(), workingDirectory));

    // Binary availability probe (D8/10.3): three-tier check over a one-shot exec.
    // 1. `command -v <cmd>` in the default remote shell (covers binaries in the
    //    system PATH — works even when bash is absent).
    // 2. `bash -lc` — login shell sources /etc/profile + ~/.bash_profile (or
    //    ~/.profile). Covers nvm/volta installs that went into profile files.
    // 3. `bash -ic` — interactive non-login shell sources ~/.bashrc directly.
    //    Covers the common case where nvm's install script wrote to ~/.bashrc
    //    (its first choice when $SHELL is bash) and .bashrc has a non-interactive
    //    early-return guard (`case $- in *i*) ;; *) return;; esac`) that blocks
    //    `bash -lc` from reaching the nvm init lines.
    // SSH exec channels run a non-interactive non-login shell by default (often
    // dash on Debian/Ubuntu) which doesn't source any user startup files.
    // The command name is single-quoted and passed as $0 to avoid nested quoting.
    // Stdout from the -ic probe is suppressed via fd3 save/restore so startup
    // noise doesn't pollute the probe output.
    const QString qcmd = QLatin1Char('\'')
        + QString(agent.command).replace(QLatin1Char('\''), QLatin1String("'\\''"))
        + QLatin1Char('\'');
    const QString probeCmd = QStringLiteral(
        "if command -v %1 >/dev/null 2>&1; then command -v %1; "
        "elif bash -lc 'command -v \"$0\"' %1 >/dev/null 2>&1; then "
            "bash -lc 'exec 1>&3 3>&-; command -v \"$0\"' %1 3>&1 1>/dev/null; "
        "elif bash -ic 'command -v \"$0\"' %1 </dev/null >/dev/null 2>&1; then "
            "bash -ic 'exec 0<&4 4<&- 1>&3 3>&-; command -v \"$0\"' %1 4<&0 3>&1 0</dev/null 1>/dev/null; "
        "else exit 127; fi").arg(qcmd);
    const QStringList probeArgv{QStringLiteral("sh"), QStringLiteral("-c"), probeCmd};
    appendDebugLog(QStringLiteral("spawn: probing remote binary: %1").arg(probeCmd));

    QPointer<AcpConnection> self(this);
    const QString host = m_execContext->displayName();
    const QString agentName = agent.name.isEmpty() ? agent.command : agent.name;

    m_execContext->exec(
        QString(), probeArgv, QByteArray(), /*timeoutMs=*/15000,
        [self, host, agentName, agent, workingDirectory](
            int exitCode, const QByteArray &out, const QByteArray &err) {
            if (!self) {
                return;
            }
            if (exitCode != 0) {
                self->appendDebugLog(
                    QStringLiteral("spawn: remote binary probe failed (exit=%1) err=%2")
                        .arg(exitCode)
                        .arg(QString::fromUtf8(err).trimmed()));
                const QString friendly =
                    QStringLiteral("Agent '%1' not found on remote host %2. "
                                   "Install it on the remote or open a local workspace.")
                        .arg(agentName, host);
                emit self->errorOccurred(AcpErrorClassifier::AcpErrorKind::SpawnFailed, friendly);
                if (self)
                    self->failResume(friendly);
                return;
            }
            self->appendDebugLog(
                QStringLiteral("spawn: remote binary found: %1").arg(QString::fromUtf8(out).trimmed()));

            IAcpProcessChannel *channel = self->m_remoteChannelBuilder(
                self->m_execContext, agent, workingDirectory, self.data());
            if (!channel) {
                const QString friendly =
                    QStringLiteral("Could not open an SSH exec channel for agent '%1' on %2.")
                        .arg(agentName, host);
                emit self->errorOccurred(AcpErrorClassifier::AcpErrorKind::SpawnFailed, friendly);
                if (self)
                    self->failResume(friendly);
                return;
            }
            self->adoptChannel(channel);
            self->m_channel->start();
        });
}

void AcpConnection::adoptChannel(IAcpProcessChannel *channel)
{
    m_channel = channel;
    connect(m_channel, &IAcpProcessChannel::readyReadStdout,
            this, &AcpConnection::handleStdoutReady);
    connect(m_channel, &IAcpProcessChannel::readyReadStderr,
            this, &AcpConnection::handleStderrReady);
    connect(m_channel, &IAcpProcessChannel::errorOccurred,
            this, &AcpConnection::handleProcessError);
    connect(m_channel, &IAcpProcessChannel::finished,
            this, &AcpConnection::handleProcessFinished);
    connect(m_channel, &IAcpProcessChannel::started, this, &AcpConnection::initializeHandshake);
    connect(m_channel, &IAcpProcessChannel::started, this,
            [this]() { appendDebugLog(QStringLiteral("process: started")); });
}

void AcpConnection::initializeHandshake()
{
    sendInitialize();
}

void AcpConnection::sendInitialize()
{
    QJsonObject client;
    client.insert(QStringLiteral("name"), QStringLiteral("NotepadADE"));
    client.insert(QStringLiteral("version"), QString::fromLatin1(APP_VERSION));

    QJsonObject fs;
    fs.insert(QStringLiteral("readTextFile"), true);
    fs.insert(QStringLiteral("writeTextFile"), true);

    QJsonObject caps;
    caps.insert(QStringLiteral("fs"), fs);
    caps.insert(QStringLiteral("terminal"), true);

    QJsonObject params;
    params.insert(QStringLiteral("protocolVersion"),
                  AcpProtocol::kProtocolVersion);
    params.insert(QStringLiteral("client"), client);
    params.insert(QStringLiteral("capabilities"), caps);
    // Spec field names (`clientInfo` / `clientCapabilities`). Only the opt-in
    // extension meta goes here: fs/terminal stay on the legacy keys above so
    // agents that already read those keep behaving exactly as before.
    params.insert(QStringLiteral("clientInfo"), client);
    QJsonObject specCaps;
    specCaps.insert(QStringLiteral("_meta"), AcpProtocol::clientCapabilitiesMeta());
    // No `elicitation` form: questions go through the grill_me MCP tool only,
    // and without it claude-agent-acp drops AskUserQuestion. muse sends its
    // sign-in link as a `url` one (handleElicitation).
    if (m_isMuse)
        specCaps.insert(QStringLiteral("elicitation"), QJsonObject{{QStringLiteral("url"), QJsonObject{}}});
    params.insert(QStringLiteral("clientCapabilities"), specCaps);

    sendRequest(AcpProtocol::kMethodInitialize, params,
                [this](const QJsonValue &result, const QJsonValue &error) {
                    if (!error.isUndefined() && !error.isNull()) {
                        emitClassifiedError(rpcErrorMessage(error));
                        return;
                    }
                    m_handshakeDone = true;
                    const QJsonObject r = result.toObject();
                    const QJsonObject agentObj = r.value(QStringLiteral("agentInfo")).toObject();
                    m_agentInfo.name = agentObj.value(QStringLiteral("name")).toString();
                    m_agentInfo.title = agentObj.value(QStringLiteral("title")).toString();
                    m_agentInfo.version = agentObj.value(QStringLiteral("version")).toString();
                    refreshAgentKind();
                    m_capabilities = AcpProtocol::parseAgentCapabilities(r);
                    m_authMethods = AcpProtocol::parseAuthMethods(r);
                    if (m_resumeSessionId.isEmpty())
                        sendNewSession();
                    else
                        sendResumeSession();
                });
}

void AcpConnection::sendNewSession()
{
    QJsonObject params;
    params.insert(QStringLiteral("cwd"), m_workingDir);
    // ACP requires `mcpServers` as an array — strict (Zod) agents reject the
    // request with "expected array, received undefined" if the key is absent.
    params.insert(QStringLiteral("mcpServers"), m_mcpServers);
    insertSessionMeta(params);

    sendRequest(AcpProtocol::kMethodSessionNew, params,
                [this](const QJsonValue &result, const QJsonValue &error) {
                    if (!error.isUndefined() && !error.isNull()) {
                        emitClassifiedError(rpcErrorMessage(error));
                        return;
                    }
                    const QJsonObject r = result.toObject();
                    m_sessionId = r.value(QStringLiteral("sessionId")).toString();
                    finishSessionSetup(r, "session/new");
                });
}

void AcpConnection::insertSessionMeta(QJsonObject &params) const
{
    // agy says it takes a system-prompt addition (initialize _meta): keep its
    // model off ask_question, and mark our host MCP servers eager so agy does
    // not hide grill_me / team behind deferred tool search. Sent on every
    // session/new, /resume and /load: each one sets it again, none adds a copy.
    if (m_capabilities.antigravitySystemPromptAppend) {
        QStringList eagerServers;
        eagerServers.reserve(m_mcpServers.size());
        for (const auto &v : m_mcpServers) {
            const QString name = v.toObject().value(QStringLiteral("name")).toString();
            if (!name.isEmpty())
                eagerServers.append(name);
        }
        params.insert(QStringLiteral("_meta"),
                      AcpProtocol::antigravitySessionMeta(
                          hasMcpServer(QLatin1String(GrillMeForm::kServerName)),
                          eagerServers));
        return;
    }
    // Other agents never see the Claude Code option.
    // Same detection as AcpSwitchAgent::isClaudeCodeAgent (not linked here).
    if (m_sessionName.isEmpty() || detectAcpAgentBrand(m_agent) != QLatin1String("claude-code"))
        return;
    const QJsonObject meta = AcpProtocol::sessionNameMeta(m_sessionName);
    if (!meta.isEmpty())
        params.insert(QStringLiteral("_meta"), meta);
}

void AcpConnection::sendResumeSession()
{
    if (!m_capabilities.sessionResume) {
        failResume(tr("%1 cannot resume sessions")
                       .arg(m_agent.name.isEmpty() ? m_agent.command : m_agent.name));
        return;
    }
    QJsonObject params;
    params.insert(QStringLiteral("sessionId"), m_resumeSessionId);
    params.insert(QStringLiteral("cwd"), m_workingDir);
    params.insert(QStringLiteral("mcpServers"), m_mcpServers);
    insertSessionMeta(params);

    sendRequest(AcpProtocol::kMethodSessionResume, params,
                [this](const QJsonValue &result, const QJsonValue &error) {
                    if (!error.isUndefined() && !error.isNull()) {
                        appendDebugLog(QStringLiteral("session/resume: failed %1")
                                           .arg(rpcErrorMessage(error)));
                        failResume(rpcErrorMessage(error));
                        return;
                    }
                    m_resumePending = false;
                    m_sessionId = m_resumeSessionId;
                    finishSessionSetup(result.toObject(), "session/resume");
                });
}

void AcpConnection::failResume(const QString &reason)
{
    if (!m_resumePending)
        return;
    m_resumePending = false;
    m_pendingPrompts.clear();
    if (m_restart != Restart::None) {
        // No process has the session open any more.
        m_restart = Restart::None;
        m_restartTimer->stop();
        m_afterRestart.clear();
        m_sessionId.clear();
    }
    emit resumeFailed(reason.trimmed().isEmpty() ? tr("The agent could not resume the session")
                                                 : reason.trimmed());
}

void AcpConnection::prepareDormant(const AcpAgentDefinition &agent, const QString &workingDirectory)
{
    m_agent = agent;
    m_workingDir = workingDirectory;
    m_dormant = true;
}

void AcpConnection::wake()
{
    if (!m_dormant)
        return;
    if (!m_cannotResumeReason.isEmpty()) {
        // Stay dormant (nothing to run); report on the next pass so the caller
        // has finished parking its prompt.
        if (m_resumePending)
            return;
        m_resumePending = true;
        m_pendingPrompts.clear();
        QTimer::singleShot(0, this, [this]() { failResume(m_cannotResumeReason); });
        return;
    }
    spawn(m_agent, m_workingDir);
}

void AcpConnection::reemitInitialized()
{
    emit initialized(m_agentInfo, m_availableCommands, m_modes, m_currentMode,
                     m_models, m_currentModel, m_configOptions);
}

void AcpConnection::finishSessionSetup(const QJsonObject &r, const char *method)
{
    // session/resume answers without commands; they come as an
    // available_commands_update, which keeps the list current.
    if (r.contains(QStringLiteral("availableCommands")))
        m_availableCommands.clear();
    for (const auto &v : r.value(QStringLiteral("availableCommands")).toArray()) {
        AcpProtocol::AcpCommandInfo cmd;
        if (v.isObject()) {
            const QJsonObject o = v.toObject();
            cmd.name = o.value(QStringLiteral("name")).toString();
            cmd.description = o.value(QStringLiteral("description")).toString();
            const QJsonValue inp = o.value(QStringLiteral("input"));
            if (inp.isObject())
                cmd.inputHint = inp.toObject().value(QStringLiteral("hint")).toString();
        } else {
            cmd.name = v.toString();
        }
        if (!cmd.name.isEmpty())
            m_availableCommands.append(cmd);
    }

    // ACP V1: modes/models are nested objects; older agents
    // (pre-spec) emitted them flat at the top level. Accept
    // either so we don't regress against existing agents.
    const QJsonObject modesObj = r.value(QStringLiteral("modes")).toObject();
    const QJsonArray modesArr = modesObj.contains(QStringLiteral("availableModes"))
        ? modesObj.value(QStringLiteral("availableModes")).toArray()
        : r.value(QStringLiteral("availableModes")).toArray();
    m_modes.clear();
    for (const auto &v : modesArr) {
        const QJsonObject o = v.toObject();
        AcpProtocol::AcpModeInfo m;
        m.id = o.value(QStringLiteral("id")).toString();
        m.name = o.value(QStringLiteral("name")).toString();
        m.description = o.value(QStringLiteral("description")).toString();
        m_modes.append(m);
    }
    const QString modeBefore = m_currentMode;
    m_currentMode = modesObj.contains(QStringLiteral("currentModeId"))
        ? modesObj.value(QStringLiteral("currentModeId")).toString()
        : r.value(QStringLiteral("currentMode")).toString();

    const QJsonObject modelsObj = r.value(QStringLiteral("models")).toObject();
    const QJsonArray modelsArr = modelsObj.contains(QStringLiteral("availableModels"))
        ? modelsObj.value(QStringLiteral("availableModels")).toArray()
        : r.value(QStringLiteral("availableModels")).toArray();
    m_models.clear();
    for (const auto &v : modelsArr) {
        const QJsonObject o = v.toObject();
        AcpProtocol::AcpModelInfo m;
        // Spec calls the field modelId; tolerate plain id.
        m.id = o.value(QStringLiteral("modelId")).toString();
        if (m.id.isEmpty()) m.id = o.value(QStringLiteral("id")).toString();
        m.name = o.value(QStringLiteral("name")).toString();
        m.description = o.value(QStringLiteral("description")).toString();
        m_models.append(m);
    }
    m_currentModel = modelsObj.contains(QStringLiteral("currentModelId"))
        ? modelsObj.value(QStringLiteral("currentModelId")).toString()
        : r.value(QStringLiteral("currentModel")).toString();

    m_configOptions = readConfigOptions(r.value(QStringLiteral("configOptions")).toArray());
    if (const auto tier = AcpProtocol::antigravityTierInfo(r.value(QStringLiteral("_meta")).toObject()))
        m_tierInfo = tier;

    if (m_restart != Restart::None) {
        // The same session in a new process (restartForEffort): not a session
        // setup, or the view would apply the agent's defaults over what the
        // user chose here.
        m_restart = Restart::None;
        emit configOptionsUpdated(m_configOptions);
        if (m_currentMode != modeBefore)
            emit currentModeChanged(m_currentMode);
        const auto changes = std::exchange(m_afterRestart, {});
        for (const auto &change : changes)
            change();
    } else {
        // Emit BEFORE flushing any prompts queued during session setup.
        // The view applies the user's saved per-agent preferences
        // (model/mode/effort) on this signal, dispatching the
        // corresponding set_* requests synchronously. Flushing the
        // pending prompts afterwards keeps those config requests
        // ahead of the prompt on the wire, so the deferred prompt
        // is processed with the user's saved selection rather than
        // the agent's session defaults.
        reemitInitialized();
    }

    // Flush any prompts the user queued while session/new was
    // still in flight. Move the queue aside first so a
    // re-entrant sendPrompt (shouldn't happen, but be safe)
    // doesn't infinite-loop.
    if (!m_pendingPrompts.isEmpty()) {
        const auto pending = std::move(m_pendingPrompts);
        m_pendingPrompts.clear();
        appendDebugLog(QStringLiteral("%1: flushing %2 deferred prompt(s)")
                           .arg(QLatin1String(method))
                           .arg(pending.size()));
        for (const auto &p : pending) {
            sendPrompt(p.text, p.images);
        }
    }
}

// ---------- Outbound -----------------------------------------------------

int AcpConnection::sendRequest(const char *method, const QJsonValue &params, const Callback &cb)
{
    if (!m_channel || !m_channel->isRunning()) {
        appendDebugLog(QStringLiteral("send-request: dropped (process not running) method=%1")
                           .arg(QString::fromLatin1(method)));
        if (cb) {
            QJsonObject err;
            err.insert(QStringLiteral("message"), QStringLiteral("Process not running"));
            cb(QJsonValue(), err);
        }
        return -1;
    }
    const int id = m_nextRequestId++;
    m_pending.insert(id, cb);
    m_pendingMethod.insert(id, QString::fromLatin1(method));

    QJsonObject obj = makeRpcEnvelope(QJsonValue(id), QString::fromLatin1(method), params);
    QByteArray bytes = QJsonDocument(obj).toJson(QJsonDocument::Compact);
    bytes.append('\n');
    appendDebugFrameLog("→", bytes);
    m_channel->write(bytes);
    return id;
}

void AcpConnection::sendNotification(const char *method, const QJsonValue &params)
{
    if (!m_channel || !m_channel->isRunning()) {
        return;
    }
    QJsonObject obj = makeRpcEnvelope(QJsonValue(QJsonValue::Undefined), QString::fromLatin1(method), params);
    QByteArray bytes = QJsonDocument(obj).toJson(QJsonDocument::Compact);
    bytes.append('\n');
    appendDebugFrameLog("→", bytes);
    m_channel->write(bytes);
}

void AcpConnection::sendResponse(const QJsonValue &id, const QJsonValue &result)
{
    if (!m_channel || !m_channel->isRunning()) {
        return;
    }
    QJsonObject obj;
    obj.insert(QStringLiteral("jsonrpc"), QStringLiteral("2.0"));
    obj.insert(QStringLiteral("id"), id);
    obj.insert(QStringLiteral("result"), result);
    QByteArray bytes = QJsonDocument(obj).toJson(QJsonDocument::Compact);
    bytes.append('\n');
    appendDebugFrameLog("→", bytes);
    m_channel->write(bytes);
}

void AcpConnection::sendErrorResponse(const QJsonValue &id, int code, const QString &message)
{
    if (!m_channel || !m_channel->isRunning()) {
        return;
    }
    QJsonObject err;
    err.insert(QStringLiteral("code"), code);
    err.insert(QStringLiteral("message"), message);
    QJsonObject obj;
    obj.insert(QStringLiteral("jsonrpc"), QStringLiteral("2.0"));
    obj.insert(QStringLiteral("id"), id);
    obj.insert(QStringLiteral("error"), err);
    QByteArray bytes = QJsonDocument(obj).toJson(QJsonDocument::Compact);
    bytes.append('\n');
    appendDebugFrameLog("→", bytes);
    m_channel->write(bytes);
}

void AcpConnection::sendPrompt(const QString &text, const QList<QPair<QByteArray, QString>> &images)
{
    // The user may submit before `session/new` has returned; in that case
    // m_sessionId is still empty and sending now would produce a "Session not
    // found" error. Queue and flush from the session/new callback instead.
    if (m_sessionId.isEmpty() || m_restart != Restart::None) {
        m_pendingPrompts.append({text, images});
        appendDebugLog(QStringLiteral("sendPrompt: deferred — session not yet established (queue=%1)")
                           .arg(m_pendingPrompts.size()));
        // A restored session's agent starts on its first prompt, whoever sends it.
        wake();
        return;
    }
    if (effortRestartDue()) {
        m_pendingPrompts.append({text, images});
        restartForEffort();
        return;
    }

    const bool wasIdle = !m_promptInFlight;
    notePromptOpened();
    // A turn may have run unseen since the last poll: fetch it before the new
    // prompt's stream starts, since that stream never carries it.
    if (m_catchUp.armed && wasIdle) {
        runCatchUpLoad([this, text, images]() { dispatchSessionPrompt(text, images); });
        return;
    }
    dispatchSessionPrompt(text, images);
}

void AcpConnection::sendSidePrompt(const QString &text)
{
    // Idle, or session not up yet: this is a normal turn. Only a prompt that
    // arrives while one is already in flight must not steal begin/end.
    if (!m_promptInFlight || m_sessionId.isEmpty()) {
        sendPrompt(text, {});
        return;
    }

    notePromptOpened();
    dispatchSessionPrompt(text, {});
}

void AcpConnection::dispatchSessionPrompt(const QString &text,
                                         const QList<QPair<QByteArray, QString>> &images)
{
    // The replay's latest turn starts at this prompt too. Older calls matter to
    // a catch-up only while they still run.
    m_turnText.clear();
    clearWakeReplyDue(); // this prompt's turn answers instead
    for (auto it = m_toolStatus.begin(); it != m_toolStatus.end();) {
        if (m_leftRunning.contains(it.key()))
            ++it;
        else
            it = m_toolStatus.erase(it);
    }
    QJsonArray content;
    {
        AcpProtocol::AcpContentBlock t;
        t.kind = AcpProtocol::AcpContentBlock::Kind::Text;
        t.text = text;
        content.append(AcpProtocol::contentBlockToJson(t));
    }
    for (const auto &img : images) {
        AcpProtocol::AcpContentBlock b;
        b.kind = AcpProtocol::AcpContentBlock::Kind::Image;
        b.imageData = img.first;
        b.mimeType = img.second;
        content.append(AcpProtocol::contentBlockToJson(b));
    }
    QJsonObject params;
    params.insert(QStringLiteral("sessionId"), m_sessionId);
    // Per the ACP schema PromptRequest requires `prompt` (array of
    // ContentBlock), not `content`.
    params.insert(QStringLiteral("prompt"), content);

    sendRequest(AcpProtocol::kMethodSessionPrompt, params,
                [this, text, images](const QJsonValue &result, const QJsonValue &error) {
                    bool keepPermissions = false;
                    if (!error.isUndefined() && !error.isNull()) {
                        if (AcpProtocol::rpcErrorIsSessionBusy(error)) {
                            startSessionBusyRetry(text, images);
                            return;
                        }
                        stopSessionBusyRetry();
                        if (AcpProtocol::rpcErrorIsIncompleteServerToolCall(error)) {
                            // Turn ended normally; only the adapter's bookkeeping
                            // for a server tool (advisor) is "incomplete".
                            appendDebugLog(QStringLiteral("session/prompt: ignoring %1")
                                               .arg(rpcErrorMessage(error)));
                        } else {
                            emit requestFailed(rpcErrorMessage(error));
                        }
                    } else if (result.isObject()) {
                        stopSessionBusyRetry();
                        const QJsonObject resObj = result.toObject();
                        const QString stopReason = resObj.value(QStringLiteral("stopReason")).toString();
                        AcpProtocol::AcpUsage usage;
                        const QJsonObject usageObj =
                            resObj.value(QStringLiteral("usage")).toObject();
                        if (!usageObj.isEmpty()) {
                            if (usageObj.contains(QStringLiteral("inputTokens"))) {
                                usage.inputTokens = usageObj.value(QStringLiteral("inputTokens")).toInt();
                            }
                            if (usageObj.contains(QStringLiteral("outputTokens"))) {
                                usage.outputTokens = usageObj.value(QStringLiteral("outputTokens")).toInt();
                            }
                            if (usageObj.contains(QStringLiteral("cachedReadTokens"))) {
                                usage.cachedReadTokens = usageObj.value(QStringLiteral("cachedReadTokens")).toInt();
                            }
                            if (usageObj.contains(QStringLiteral("cachedWriteTokens"))) {
                                usage.cachedWriteTokens = usageObj.value(QStringLiteral("cachedWriteTokens")).toInt();
                            }
                            if (usageObj.contains(QStringLiteral("thoughtTokens"))) {
                                usage.thoughtTokens = usageObj.value(QStringLiteral("thoughtTokens")).toInt();
                            }
                            if (usageObj.contains(QStringLiteral("totalTokens"))) {
                                usage.totalTokens = usageObj.value(QStringLiteral("totalTokens")).toInt();
                            }
                            emit usageUpdated(usage);
                        }
                        const bool hasUsage = usage.inputTokens.value_or(0) > 0
                            || usage.outputTokens.value_or(0) > 0
                            || usage.totalTokens.value_or(0) > 0;
                        const bool wasCancelled = stopReason == QLatin1String("cancelled");
                        // A prompt answered while another is still out was
                        // steered: agy ends it at once (end_turn, no usage) and
                        // the turn goes on under the newer prompt. An explicit
                        // cancel before the first token is also normal.
                        if (!m_promptProducedOutput && !hasUsage && m_openPrompts <= 1 && !wasCancelled) {
                            emit requestFailed(QStringLiteral("The agent ended the turn without a response. Open Debug for details."));
                        }
                        if (stopReason == QLatin1String("max_tokens")
                            || stopReason == QLatin1String("max_turn_requests")
                            || stopReason == QLatin1String("refusal")) {
                            emit turnStoppedAbnormally(stopReason);
                        }
                        // The turn's own end while a call it started is still
                        // open: the agent left it running (agy backgrounds a
                        // run_command past WaitMsBeforeAsync and reports it done
                        // only when the next prompt starts). A cancelled turn's
                        // open calls are not running work.
                        if (m_openPrompts <= 1 && !wasCancelled) {
                            if (m_isMuse) {
                                settleOpenToolCalls();
                                // A subagent that works on may be asking.
                                keepPermissions = true;
                            } else {
                                markOpenToolCallsBackgrounded();
                                if (!m_leftRunning.isEmpty())
                                    armCatchUp();
                            }
                            // Before promptEnded: the view decides on it whether
                            // the turn is over.
                            emitAsyncTasksIfChanged();
                        }
                    } else {
                        stopSessionBusyRetry();
                    }
                    // The turn's permission requests end with it: nothing reads
                    // their answer now (agy drops them itself). Requests of a
                    // later wake-up turn arrive after this reply.
                    if (m_openPrompts <= 1 && !keepPermissions)
                        cancelAllPendingPermissions();
                    // session/prompt response is one request finishing. The turn
                    // stays open while other prompts (native /goal) are still out.
                    notePromptClosed();
                });
}

void AcpConnection::startSessionBusyRetry(const QString &text,
                                         const QList<QPair<QByteArray, QString>> &images)
{
    if (m_openPrompts == 0) {
        stopSessionBusyRetry();
        return;
    }
    if (m_busyRetryElapsedMs >= kSessionBusyRetryGiveUpMs) {
        appendDebugLog(QStringLiteral("session/prompt: session_busy retry exhausted"));
        stopSessionBusyRetry();
        emit requestFailed(QStringLiteral(
            "Agent is already processing. Use steer() or followUp() to queue messages, or wait for completion."));
        notePromptClosed();
        return;
    }
    m_busyRetryPending = true;
    m_busyRetryPrompt = {text, images};
    if (m_promptIdleEndTimer)
        m_promptIdleEndTimer->stop();
    if (m_busyRetryDelayMs <= 0)
        m_busyRetryDelayMs = kSessionBusyRetryInitialMs;
    appendDebugLog(QStringLiteral("session/prompt: session_busy, retry in %1ms")
                       .arg(m_busyRetryDelayMs));
    m_sessionBusyRetryTimer->start(m_busyRetryDelayMs);
    m_busyRetryElapsedMs += m_busyRetryDelayMs;
    m_busyRetryDelayMs = qMin(m_busyRetryDelayMs * 2, kSessionBusyRetryMaxDelayMs);
}

void AcpConnection::stopSessionBusyRetry()
{
    if (m_sessionBusyRetryTimer)
        m_sessionBusyRetryTimer->stop();
    m_busyRetryPending = false;
    m_busyRetryElapsedMs = 0;
    m_busyRetryDelayMs = 0;
}

void AcpConnection::cancelPrompt()
{
    const bool hadBusyRetry = m_busyRetryPending;
    if (m_promptInFlight)
        m_turnCancelled = true;
    stopSessionBusyRetry();
    // A cancelled turn may never close its tool calls. Drop them so a wake-up
    // turn (no session/prompt to answer) can still end.
    m_openToolCalls.clear();
    m_nextStepDue = false;
    if (m_commandWatch.turnEnded()) // agy kills them with the turn
        emit runningCommandsChanged();
    QJsonObject params;
    params.insert(QStringLiteral("sessionId"), m_sessionId);
    sendNotification(AcpProtocol::kMethodSessionCancel, params);
    // Spec: a client that cancels a turn answers its pending permission
    // requests `cancelled`.
    cancelAllPendingPermissions();
    if (hadBusyRetry)
        notePromptClosed();
    else
        schedulePromptIdleEnd(kPromptIdleEndDelayMs);
}

void AcpConnection::setMode(const QString &id)
{
    if (m_restart != Restart::None) {
        m_afterRestart.append([this, id]() { setMode(id); });
        return;
    }
    QJsonObject params;
    params.insert(QStringLiteral("sessionId"), m_sessionId);
    params.insert(QStringLiteral("modeId"), id);
    sendRequest(AcpProtocol::kMethodSessionSetMode, params,
                [this](const QJsonValue &, const QJsonValue &error) {
                    if (!error.isUndefined() && !error.isNull()) {
                        emit requestFailed(rpcErrorMessage(error));
                    }
                });
}

void AcpConnection::setModel(const QString &id)
{
    if (m_restart != Restart::None) {
        m_afterRestart.append([this, id]() { setModel(id); });
        return;
    }
    QJsonObject params;
    params.insert(QStringLiteral("sessionId"), m_sessionId);
    params.insert(QStringLiteral("modelId"), id);
    sendRequest(AcpProtocol::kMethodSessionSetModel, params,
                [this](const QJsonValue &, const QJsonValue &error) {
                    if (!error.isUndefined() && !error.isNull()) {
                        emit requestFailed(rpcErrorMessage(error));
                    }
                });
}

void AcpConnection::setConfigOption(const QString &id, const QJsonValue &value)
{
    if (m_hostEffort && id == AcpMuse::kEffortOptionId) {
        setHostEffort(value.toString());
        return;
    }
    if (m_restart != Restart::None) {
        m_afterRestart.append([this, id, value]() { setConfigOption(id, value); });
        return;
    }
    QJsonObject params;
    params.insert(QStringLiteral("sessionId"), m_sessionId);
    // Spec: configId. (Old field was `optionId`; agents validating against
    // the spec reject the request as invalid params.)
    params.insert(QStringLiteral("configId"), id);
    params.insert(QStringLiteral("value"), value);
    sendRequest(AcpProtocol::kMethodSessionSetConfig, params,
                [this](const QJsonValue &result, const QJsonValue &error) {
                    if (!error.isUndefined() && !error.isNull()) {
                        emit requestFailed(rpcErrorMessage(error));
                        return;
                    }
                    // Agents (e.g. Claude Code) return the refreshed
                    // configOptions inside the result rather than firing a
                    // separate session/update notification. Apply the result
                    // payload through the same path as the notification so the
                    // model and UI see the new currentValue.
                    const QJsonObject obj = result.toObject();
                    const QJsonValue opts = obj.value(QStringLiteral("configOptions"));
                    if (opts.isArray()) {
                        m_configOptions = readConfigOptions(opts.toArray());
                        emit configOptionsUpdated(m_configOptions);
                    }
                });
}

std::optional<AcpProtocol::AcpAuthMethod> AcpConnection::preferredRpcAuthMethod() const
{
    for (const auto &m : m_authMethods) {
        if (m.id == QLatin1String("oauth-personal"))
            return m;
    }
    for (const auto &m : m_authMethods) {
        if (m.isRpcAuthenticable())
            return m;
    }
    return std::nullopt;
}

void AcpConnection::authenticate(const QString &methodId)
{
    if (methodId.isEmpty())
        return;
    QJsonObject params;
    params.insert(QStringLiteral("methodId"), methodId);
    m_authenticating = true;
    sendRequest(AcpProtocol::kMethodAuthenticate, params,
                [this](const QJsonValue &, const QJsonValue &error) {
                    m_authenticating = false;
                    if (!error.isUndefined() && !error.isNull()) {
                        const QString msg = rpcErrorMessage(error);
                        emit authenticationFinished(false, msg);
                        return;
                    }
                    emit authenticationFinished(true, QString());
                    if (m_sessionId.isEmpty()) {
                        if (m_resumeSessionId.isEmpty())
                            sendNewSession();
                        else
                            sendResumeSession();
                    }
                });
}

void AcpConnection::logout()
{
    if (!m_capabilities.authLogout)
        return;
    sendRequest(AcpProtocol::kMethodLogout, QJsonObject{},
                [this](const QJsonValue &, const QJsonValue &error) {
                    if (!error.isUndefined() && !error.isNull()) {
                        emit logoutFinished(false, rpcErrorMessage(error));
                        return;
                    }
                    m_sessionId.clear();
                    emit logoutFinished(true, QString());
                });
}

// ---------- Stdio dispatch ----------------------------------------------

void AcpConnection::handleStdoutReady(const QByteArray &chunk)
{
    m_stdoutBuffer.append(chunk);
    const QStringList frames = AcpProtocol::acpExtractFrames(m_stdoutBuffer);
    for (const QString &frame : frames) {
        appendDebugFrameLog("←", frame.toUtf8());
        dispatchFrame(frame);
    }
}

void AcpConnection::handleStderrReady(const QByteArray &chunk)
{
    m_stderrBuffer.append(chunk);
    // Emit per-line via qWarning, line-buffered.
    while (true) {
        const int nl = m_stderrBuffer.indexOf('\n');
        if (nl < 0) {
            break;
        }
        QByteArray line = m_stderrBuffer.left(nl);
        if (line.endsWith('\r')) {
            line.chop(1);
        }
        m_stderrBuffer.remove(0, nl + 1);
        const QString text = QString::fromUtf8(line);
        appendDebugLog(QStringLiteral("stderr: %1").arg(text));
        qWarning("[acp:%s] %s",
                 qUtf8Printable(m_sessionId.isEmpty() ? QStringLiteral("?") : m_sessionId),
                 qUtf8Printable(text));
    }
}

void AcpConnection::dispatchFrame(const QString &frame)
{
    QJsonParseError pe{};
    const QJsonDocument doc = QJsonDocument::fromJson(frame.toUtf8(), &pe);
    if (pe.error != QJsonParseError::NoError || !doc.isObject()) {
        qCDebug(lcAcp) << "dropping malformed frame:" << frame;
        return;
    }
    const QJsonObject obj = doc.object();
    const QJsonValue idV = obj.value(QStringLiteral("id"));
    const bool hasId = !idV.isUndefined() && !idV.isNull();
    const QJsonValue methodV = obj.value(QStringLiteral("method"));
    const bool hasMethod = !methodV.isUndefined() && methodV.isString();

    if (hasId && hasMethod) {
        // Inbound request from agent.
        handleInboundRequest(idV, methodV.toString(), obj.value(QStringLiteral("params")).toObject());
        return;
    }
    if (hasId && !hasMethod) {
        // Response to one of ours.
        const int id = idV.toInt();
        auto cb = m_pending.take(id);
        m_pendingMethod.remove(id);
        if (cb) {
            cb(obj.value(QStringLiteral("result")), obj.value(QStringLiteral("error")));
        }
        if (m_restart == Restart::Closing)
            closeInputForRestart(/*force=*/false);
        return;
    }
    if (!hasId && hasMethod) {
        handleInboundNotification(methodV.toString(), obj.value(QStringLiteral("params")).toObject());
        return;
    }
    qCDebug(lcAcp) << "dropping frame with neither id nor method:" << frame;
}

void AcpConnection::handleInboundRequest(const QJsonValue &id, const QString &method, const QJsonObject &params)
{
    if (method == QLatin1String(AcpProtocol::kMethodFsReadTextFile)) {
        handleFsReadTextFile(id, params);
    } else if (method == QLatin1String(AcpProtocol::kMethodFsWriteTextFile)) {
        handleFsWriteTextFile(id, params);
    } else if (method == QLatin1String(AcpProtocol::kMethodTerminalCreate)) {
        handleTerminalCreate(id, params);
    } else if (method == QLatin1String(AcpProtocol::kMethodTerminalOutput)) {
        handleTerminalOutput(id, params);
    } else if (method == QLatin1String(AcpProtocol::kMethodTerminalWaitForExit)) {
        handleTerminalWaitForExit(id, params);
    } else if (method == QLatin1String(AcpProtocol::kMethodTerminalKill)) {
        handleTerminalKill(id, params);
    } else if (method == QLatin1String(AcpProtocol::kMethodTerminalRelease)) {
        handleTerminalRelease(id, params);
    } else if (AcpProtocol::isPermissionRequestMethod(method)) {
        handleRequestPermission(id, params,
                                method == QLatin1String(AcpProtocol::kMethodSessionRequestPermission));
    } else if (method == QLatin1String(AcpProtocol::kMethodElicitationCreate)) {
        handleElicitation(id, params);
    } else {
        // ext_method passthrough (and any other unknown method).
        handleExtMethod(id, params);
    }
}

void AcpConnection::handleElicitation(const QJsonValue &id, const QJsonObject &params)
{
    // Only the link of a sign-in the user just started: any other question goes
    // through grill_me.
    if (m_authenticating && params.value(QStringLiteral("mode")).toString() == QLatin1String("url")) {
        const QUrl url(params.value(QStringLiteral("url")).toString(), QUrl::StrictMode);
        if (url.isValid() && url.scheme() == QLatin1String("https") && !url.host().isEmpty()) {
            sendResponse(id, QJsonObject{{QStringLiteral("action"), QStringLiteral("accept")}});
            emit signInLinkReceived(url, params.value(QStringLiteral("message")).toString());
            return;
        }
    }
    // An empty success would be a malformed elicitation result.
    sendErrorResponse(id, kJsonRpcMethodNotFound,
                      QStringLiteral("Method not found: %1")
                          .arg(QLatin1String(AcpProtocol::kMethodElicitationCreate)));
}

void AcpConnection::handleInboundNotification(const QString &method, const QJsonObject &params)
{
    if (method != QLatin1String(AcpProtocol::kMethodSessionUpdate)) {
        qCDebug(lcAcp) << "unknown notification:" << method;
        return;
    }
    const QJsonObject update = params.value(QStringLiteral("update")).toObject();
    if (m_catchUp.loadInFlight) {
        // A catch-up's session/load replays the whole session: keep it out of
        // the transcript; applyCatchUp takes only what is missing.
        m_catchUp.replay.append(update);
        return;
    }
    if (m_isMuse) {
        const AcpMuse::UpdateAdapter::Result adapted = m_museUpdates.adapt(update);
        for (const AcpMuse::UpdateAdapter::Step &step : adapted.steps)
            applySessionUpdate(step.update, step.background);
        for (const QJsonObject &job : adapted.jobs)
            noteScheduledJobUpdate(job);
        return;
    }
    applySessionUpdate(update, /*background=*/false);
}

void AcpConnection::applySessionUpdate(const QJsonObject &update, bool background)
{
    const QString kind = update.value(QStringLiteral("sessionUpdate")).toString();

    if (kind == QLatin1String("agent_message_chunk")) {
        const QString text = AcpProtocol::stripPiAcpQueueNotices(
            AcpProtocol::contentBlockToChunkText(
                update.value(QStringLiteral("content")).toObject()));
        if (text.isEmpty())
            return;
        m_promptProducedOutput = true;
        m_nextStepDue = false;
        noteStreamingActivity();
        // A subagent's narration is not the agent's answer: its result comes
        // back through the Agent tool call, and its chunks would interleave
        // with (and split) the main agent's bubble.
        if (!AcpProtocol::subagentParentToolCallId(update).isEmpty())
            return;
        noteWakeReplyArrived(update);
        if (catchUpSupported())
            m_turnText += text; // only a catch-up reads it
        emit messageChunk(text, update.value(QStringLiteral("messageId")).toString());
    } else if (kind == QLatin1String("agent_thought_chunk")) {
        const QString text = AcpProtocol::contentBlockToChunkText(
            update.value(QStringLiteral("content")).toObject());
        if (text.isEmpty())
            return;
        m_promptProducedOutput = true;
        m_nextStepDue = false;
        noteStreamingActivity();
        if (!AcpProtocol::subagentParentToolCallId(update).isEmpty())
            return; // same as a subagent's message chunk
        noteWakeReplyArrived(update);
        emit thoughtChunk(text, update.value(QStringLiteral("messageId")).toString());
    } else if (kind == QLatin1String("tool_call")) {
        m_promptProducedOutput = true;
        if (!background)
            noteStreamingActivity();
        noteToolCallInfo(update, /*started=*/true);
        AcpProtocol::AcpToolCall tc;
        tc.id = update.value(QStringLiteral("toolCallId")).toString();
        tc.title = update.value(QStringLiteral("title")).toString();
        tc.name = update.value(QStringLiteral("name")).toString();
        tc.kind = update.value(QStringLiteral("kind")).toString();
        tc.status = update.value(QStringLiteral("status")).toString();
        tc.content = update.value(QStringLiteral("content")).toArray();
        AcpProtocol::normalizeDiffPaths(tc.content);
        tc.rawInput = update.value(QStringLiteral("rawInput")).toObject();
        AcpProtocol::injectToolCallPath(
            tc.rawInput, update.value(QStringLiteral("locations")).toArray());
        AcpProtocol::normalizeAntigravityToolInput(tc.rawInput);
        tc.rawOutput = AcpProtocol::rawOutputToObject(update.value(QStringLiteral("rawOutput")));
        tc.groupId = update.value(QStringLiteral("groupId")).toInt(0);
        tc.parentToolCallId = AcpProtocol::subagentParentToolCallId(update);
        tc.autoReview = AcpProtocol::antigravityAutoReview(update.value(QStringLiteral("_meta")).toObject());
        noteWakeReplyArrived(update);
        if (tc.parentToolCallId.isEmpty()) {
            if (auto plan = AcpProtocol::antigravityPlanFromToolCall(tc.name, tc.rawInput)) {
                // agy's plan comes as its update_steps tool: the plan panel
                // shows it, no card. Recorded as done so it is neither open
                // work nor news to a catch-up.
                m_planToolCallIds.insert(tc.id);
                trackToolCallStatus(tc.id, QStringLiteral("completed"));
                emit planReceived(*plan);
                return;
            }
        }
        if (AcpProtocol::isAdvisorToolName(tc.name)) {
            m_advisorToolCallIds.insert(tc.id);
        }
        noteScheduledJobUpdate(update);
        watchCommand(tc.id, tc.name, tc.status, tc.rawInput);
        if (!background)
            trackToolCallStatus(tc.id, tc.status.isEmpty() ? QStringLiteral("pending") : tc.status);
        emit toolCallReceived(tc);
    } else if (kind == QLatin1String("tool_call_update")) {
        m_promptProducedOutput = true;
        if (!background)
            noteStreamingActivity();
        noteToolCallInfo(update, /*started=*/false);
        AcpProtocol::AcpToolCallUpdate u;
        u.id = update.value(QStringLiteral("toolCallId")).toString();
        if (m_planToolCallIds.contains(u.id)
            || (update.value(QStringLiteral("name")).toString() == QLatin1String("update_steps")
                && AcpProtocol::subagentParentToolCallId(update).isEmpty())) {
            // agy's plan tool (see tool_call): a newer step list replaces the plan.
            const QJsonObject input = update.value(QStringLiteral("rawInput")).toObject();
            if (auto plan = AcpProtocol::antigravityPlanFromToolCall(QStringLiteral("update_steps"), input))
                emit planReceived(*plan);
            if (AcpProtocol::toolCallStatusIsTerminal(update.value(QStringLiteral("status")).toString()))
                m_planToolCallIds.remove(u.id);
            else
                m_planToolCallIds.insert(u.id);
            trackToolCallStatus(u.id, QStringLiteral("completed"));
            return;
        }
        const QJsonValue title = update.value(QStringLiteral("title"));
        if (title.isString()) {
            u.title = title.toString();
        }
        const QJsonValue name = update.value(QStringLiteral("name"));
        if (name.isString()) {
            u.name = name.toString();
        }
        const QJsonValue toolKind = update.value(QStringLiteral("kind"));
        if (toolKind.isString()) {
            u.kind = toolKind.toString();
        }
        const QJsonValue st = update.value(QStringLiteral("status"));
        const bool advisorFailed = st.toString() == QLatin1String("failed")
            && m_advisorToolCallIds.remove(u.id);
        if (st.isString() && isAntigravity()) {
            QJsonObject input = update.value(QStringLiteral("rawInput")).toObject();
            AcpProtocol::normalizeAntigravityToolInput(input);
            watchCommand(u.id, name.toString(), st.toString(), input);
        }
        if (advisorFailed) {
            // The advisor ran (its answer is folded into the agent reply); only
            // the adapter lost the result block. Don't paint it as an error.
            u.status = QStringLiteral("completed");
            trackToolCallStatus(u.id, *u.status);
        } else if (st.isString()) {
            u.status = st.toString();
            if (!background) {
                m_nextStepDue = m_isMuse && !m_turnCancelled && AcpProtocol::toolCallStatusIsTerminal(*u.status);
                trackToolCallStatus(u.id, *u.status);
            }
            else if (m_openToolCalls.remove(u.id)) // it goes on beside the turn
                schedulePromptIdleEnd();
        }
        if (AcpProtocol::toolCallUpdateIsBackgrounded(update)
            || AcpProtocol::toolCallUpdateIsAsyncSubagentLaunch(update)
            || AcpProtocol::toolCallUpdateIsAntigravitySubagentLaunch(update)) {
            u.backgrounded = true;
        }
        if (QString parent = AcpProtocol::subagentParentToolCallId(update); !parent.isEmpty()) {
            u.parentToolCallId = std::move(parent);
        }
        u.autoReview = AcpProtocol::antigravityAutoReview(update.value(QStringLiteral("_meta")).toObject());
        noteScheduledJobUpdate(update);
        const QJsonValue c = update.value(QStringLiteral("content"));
        if (advisorFailed) {
            QJsonObject text;
            text.insert(QStringLiteral("type"), QStringLiteral("text"));
            text.insert(QStringLiteral("text"),
                        tr("Advisor consulted. The agent does not forward the advisor's "
                           "answer; it is reflected in the reply below."));
            QJsonObject block;
            block.insert(QStringLiteral("type"), QStringLiteral("content"));
            block.insert(QStringLiteral("content"), text);
            u.content = QJsonArray{block};
        } else if (c.isArray()) {
            u.content = c.toArray();
            AcpProtocol::normalizeDiffPaths(*u.content);
        }
        const QJsonArray locations = update.value(QStringLiteral("locations")).toArray();
        const QJsonValue ri = update.value(QStringLiteral("rawInput"));
        if (ri.isObject()) {
            u.rawInput = ri.toObject();
            AcpProtocol::injectToolCallPath(*u.rawInput, locations);
            AcpProtocol::normalizeAntigravityToolInput(*u.rawInput);
        } else if (!locations.isEmpty()) {
            u.locations = locations;
        }
        const QJsonValue ro = update.value(QStringLiteral("rawOutput"));
        if (ro.isObject() || ro.isString() || ro.isArray()) {
            u.rawOutput = AcpProtocol::rawOutputToObject(ro);
        }
        const QString termDelta = AcpProtocol::terminalOutputDeltaFromMeta(
            update.value(QStringLiteral("_meta")).toObject());
        if (!termDelta.isEmpty()) {
            u.terminalOutputDelta = termDelta;
        }
        emit toolCallUpdated(u);
    } else if (kind == QLatin1String("plan")) {
        m_promptProducedOutput = true;
        noteStreamingActivity();
        QList<AcpProtocol::AcpPlanEntry> plan;
        for (const auto &v : update.value(QStringLiteral("entries")).toArray()) {
            const QJsonObject o = v.toObject();
            AcpProtocol::AcpPlanEntry e;
            // Agents use varying field names for the entry label.
            // Fallback chain mirrors spec-ade: title > name > description > content > subject > text
            QString label = o.value(QStringLiteral("title")).toString();
            if (label.isEmpty()) label = o.value(QStringLiteral("name")).toString();
            if (label.isEmpty()) label = o.value(QStringLiteral("description")).toString();
            if (label.isEmpty()) label = o.value(QStringLiteral("content")).toString();
            if (label.isEmpty()) label = o.value(QStringLiteral("subject")).toString();
            if (label.isEmpty()) label = o.value(QStringLiteral("text")).toString();
            e.text = label;
            e.status = o.value(QStringLiteral("status")).toString();
            plan.append(e);
        }
        emit planReceived(plan);
    } else if (kind == QLatin1String("available_commands_update")) {
        QList<AcpProtocol::AcpCommandInfo> cmds;
        for (const auto &v : update.value(QStringLiteral("availableCommands")).toArray()) {
            AcpProtocol::AcpCommandInfo cmd;
            if (v.isObject()) {
                const QJsonObject o = v.toObject();
                cmd.name = o.value(QStringLiteral("name")).toString();
                cmd.description = o.value(QStringLiteral("description")).toString();
                const QJsonValue inp = o.value(QStringLiteral("input"));
                if (inp.isObject())
                    cmd.inputHint = inp.toObject().value(QStringLiteral("hint")).toString();
            } else {
                cmd.name = v.toString();
            }
            if (!cmd.name.isEmpty())
                cmds.append(cmd);
        }
        // Kept so reemitInitialized() carries commands that arrived before
        // a late-wired model (Switch agent) was listening.
        m_availableCommands = cmds;
        emit availableCommandsUpdated(cmds);
    } else if (kind == QLatin1String("current_mode_update")) {
        // Spec field: currentModeId. Pre-spec agents emitted currentMode.
        const QString id = update.contains(QStringLiteral("currentModeId"))
            ? update.value(QStringLiteral("currentModeId")).toString()
            : update.value(QStringLiteral("currentMode")).toString();
        m_currentMode = id;
        emit currentModeChanged(id);
    } else if (kind == QLatin1String("config_option_update")) {
        m_configOptions = readConfigOptions(update.value(QStringLiteral("configOptions")).toArray());
        emit configOptionsUpdated(m_configOptions);
    } else if (kind == QLatin1String("session_info_update")) {
        // Spec: `title` (a string, or null to clear it) and `updatedAt`. A key
        // the update leaves out keeps its value. agy titles the session after
        // its first prompt.
        const QJsonValue title = update.value(QStringLiteral("title"));
        if (title.isString() || title.isNull())
            emit sessionTitleChanged(AcpProtocol::cleanSessionTitle(title.toString()));
    } else if (kind == QLatin1String("usage_update")) {
        // Flat shape: { sessionUpdate: "usage_update", used: N, size: N, cost: {...} }
        // The agent treats this as the authoritative running total, so it
        // replaces the snapshot (see AcpConnection::usageReplaced docs).
        AcpProtocol::AcpUsage usage;
        if (update.contains(QStringLiteral("used"))) {
            usage.totalTokens = update.value(QStringLiteral("used")).toInt();
        }
        if (update.contains(QStringLiteral("size"))) {
            usage.maxTokens = update.value(QStringLiteral("size")).toInt();
        }
        const QJsonValue costVal = update.value(QStringLiteral("cost"));
        if (costVal.isObject()) {
            const QJsonObject costObj = costVal.toObject();
            const QJsonValue amount = costObj.value(QStringLiteral("amount"));
            if (amount.isDouble()) {
                usage.costAmount = amount.toDouble();
            }
            const QJsonValue currency = costObj.value(QStringLiteral("currency"));
            if (currency.isString()) {
                usage.costCurrency = currency.toString();
            }
        }
        if (const auto turnUsage = AcpProtocol::antigravityTurnUsage(
                update.value(QStringLiteral("_meta")).toObject())) {
            usage.inputTokens = turnUsage->inputTokens;
            usage.outputTokens = turnUsage->outputTokens;
            usage.cachedReadTokens = turnUsage->cachedReadTokens;
            usage.cachedWriteTokens = turnUsage->cachedWriteTokens;
            usage.thoughtTokens = turnUsage->thoughtTokens;
            if (!usage.totalTokens.has_value())
                usage.totalTokens = turnUsage->totalTokens;
        }
        emit usageReplaced(usage);
        // claude-agent-acp sends `cost` only from a cycle's SDK result.
        if (costVal.isObject())
            noteModelCycleResult();
    } else if (const auto asyncEv = AcpProtocol::asyncTaskEventFromUpdate(kind, update)) {
        // Task lifecycle is liveness info, not turn traffic: it must neither
        // start a turn nor delay the idle end of one.
        applyAsyncTaskEvent(*asyncEv);
    } else if (kind == QLatin1String("prompt_start")) {
        beginPrompt();
    } else if (kind == QLatin1String("prompt_end")) {
        endPrompt();
    } else {
        qCDebug(lcAcp) << "unknown session/update kind:" << kind;
    }
}

// ---------- Path sandbox -------------------------------------------------

bool AcpConnection::sandboxRead(const QString &rawPath, QString *canonicalOut, QString *errorOut) const
{
    const QString canonical = QFileInfo(rawPath).canonicalFilePath();
    if (canonical.isEmpty()) {
        if (errorOut) {
            *errorOut = QStringLiteral("Path outside working directory: ") + rawPath;
        }
        return false;
    }
    if (!AcpProtocol::pathIsInsideWorkingDir(canonical, m_workingDirCanonical)) {
        if (errorOut) {
            *errorOut = QStringLiteral("Path outside working directory: ") + rawPath;
        }
        return false;
    }
    if (canonicalOut) {
        *canonicalOut = canonical;
    }
    return true;
}

bool AcpConnection::sandboxWrite(const QString &rawPath, QString *canonicalOut, QString *errorOut) const
{
    QFileInfo fi(rawPath);
    QString canonicalDir = fi.dir().canonicalPath();
    if (canonicalDir.isEmpty()) {
        if (errorOut) {
            *errorOut = QStringLiteral("Path outside working directory: ") + rawPath;
        }
        return false;
    }
    const QString canonical = QDir::cleanPath(canonicalDir + QLatin1Char('/') + fi.fileName());
    if (!AcpProtocol::pathIsInsideWorkingDir(canonical, m_workingDirCanonical)) {
        if (errorOut) {
            *errorOut = QStringLiteral("Path outside working directory: ") + rawPath;
        }
        return false;
    }
    if (canonicalOut) {
        *canonicalOut = canonical;
    }
    return true;
}

// ---------- fs/* handlers ------------------------------------------------

void AcpConnection::handleFsReadTextFile(const QJsonValue &id, const QJsonObject &params)
{
    const QString rawPath = params.value(QStringLiteral("path")).toString();
    QString canonical;
    QString err;
    if (!sandboxRead(rawPath, &canonical, &err)) {
        sendErrorResponse(id, kJsonRpcInvalidParams, err);
        return;
    }
    QFile f(canonical);
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) {
        sendErrorResponse(id, kJsonRpcInvalidParams, f.errorString());
        return;
    }
    QTextStream in(&f);
    in.setEncoding(QStringConverter::Utf8);
    QString contents;
    const QJsonValue lineV = params.value(QStringLiteral("line"));
    const QJsonValue limitV = params.value(QStringLiteral("limit"));
    if (lineV.isDouble() || limitV.isDouble()) {
        int startLine = lineV.isDouble() ? lineV.toInt() : 1;
        if (startLine < 1) {
            startLine = 1;
        }
        const int limit = limitV.isDouble() ? limitV.toInt() : -1;
        int current = 1;
        int produced = 0;
        QString line;
        while (in.readLineInto(&line)) {
            if (current >= startLine) {
                if (!contents.isEmpty()) {
                    contents.append(QLatin1Char('\n'));
                }
                contents.append(line);
                ++produced;
                if (limit > 0 && produced >= limit) {
                    break;
                }
            }
            ++current;
        }
    } else {
        contents = in.readAll();
    }
    QJsonObject result;
    result.insert(QStringLiteral("content"), contents);
    sendResponse(id, result);
}

void AcpConnection::handleFsWriteTextFile(const QJsonValue &id, const QJsonObject &params)
{
    const QString rawPath = params.value(QStringLiteral("path")).toString();
    QString canonical;
    QString err;
    if (!sandboxWrite(rawPath, &canonical, &err)) {
        sendErrorResponse(id, kJsonRpcInvalidParams, err);
        return;
    }
    const QString content = params.value(QStringLiteral("content")).toString();
    QFile f(canonical);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        sendErrorResponse(id, kJsonRpcInvalidParams, f.errorString());
        return;
    }
    const QByteArray utf8 = content.toUtf8();
    if (f.write(utf8) != utf8.size()) {
        sendErrorResponse(id, kJsonRpcInvalidParams, f.errorString());
        return;
    }
    f.close();
    sendResponse(id, QJsonObject{});
    emit fileWrittenOnDisk(canonical);
}

// ---------- Terminal handlers --------------------------------------------

void AcpConnection::appendTerminalOutput(TerminalState &state, const QByteArray &chunk)
{
    state.buffer.append(chunk);
    if (state.buffer.size() > state.outputByteLimit) {
        const int overflow = state.buffer.size() - state.outputByteLimit;
        state.buffer.remove(0, overflow);
        state.truncated = true;
        // Trim incomplete leading multi-byte UTF-8 continuation bytes.
        while (!state.buffer.isEmpty()) {
            const unsigned char c = static_cast<unsigned char>(state.buffer.at(0));
            if ((c & 0xC0) == 0x80) {
                state.buffer.remove(0, 1);
            } else {
                break;
            }
        }
    }
}

void AcpConnection::handleTerminalCreate(const QJsonValue &id, const QJsonObject &params)
{
    const QString cmd = params.value(QStringLiteral("command")).toString();
    QStringList args;
    for (const auto &v : params.value(QStringLiteral("args")).toArray()) {
        args.append(v.toString());
    }
    QString cwd = params.value(QStringLiteral("cwd")).toString();
    if (cwd.isEmpty()) {
        cwd = m_workingDir;
    } else {
        QString canonical;
        QString err;
        if (!sandboxWrite(cwd, &canonical, &err)) {
            sendErrorResponse(id, kJsonRpcInvalidParams, err);
            return;
        }
        cwd = canonical;
    }

    const QString terminalId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    TerminalState state;
    state.proc = new QProcess(this);
    state.proc->setProcessChannelMode(QProcess::MergedChannels);
    state.proc->setWorkingDirectory(cwd);
    state.proc->setProgram(cmd);
    state.proc->setArguments(args);

    QProcess *proc = state.proc;
    QPointer<AcpConnection> self(this);

    connect(proc, &QProcess::readyReadStandardOutput, this, [self, termIdCopy = terminalId]() {
        if (!self) {
            return;
        }
        auto it = self->m_terminals.find(termIdCopy);
        if (it == self->m_terminals.end() || !it.value().proc) {
            return;
        }
        self->appendTerminalOutput(it.value(), it.value().proc->readAllStandardOutput());
    });
    connect(proc,
            static_cast<void (QProcess::*)(int, QProcess::ExitStatus)>(&QProcess::finished),
            this,
            [self, termIdCopy = terminalId](int exitCode, QProcess::ExitStatus status) {
                if (!self) {
                    return;
                }
                auto it = self->m_terminals.find(termIdCopy);
                if (it == self->m_terminals.end()) {
                    return;
                }
                const QString s = (status == QProcess::NormalExit)
                                      ? QStringLiteral("exited")
                                      : QStringLiteral("crashed");
                it.value().exitStatus = QPair<int, QString>(exitCode, s);
                // Flush waiters.
                for (auto &w : it.value().waiters) {
                    w();
                }
                it.value().waiters.clear();
            });

    m_terminals.insert(terminalId, state);
    proc->start();

    QJsonObject result;
    result.insert(QStringLiteral("terminalId"), terminalId);
    sendResponse(id, result);
}

void AcpConnection::handleTerminalOutput(const QJsonValue &id, const QJsonObject &params)
{
    const QString terminalId = params.value(QStringLiteral("terminalId")).toString();
    auto it = m_terminals.find(terminalId);
    if (it == m_terminals.end()) {
        sendErrorResponse(id, kJsonRpcInvalidParams,
                          QStringLiteral("Unknown terminal id: ") + terminalId);
        return;
    }
    QJsonObject result;
    result.insert(QStringLiteral("output"), QString::fromUtf8(it.value().buffer));
    result.insert(QStringLiteral("truncated"), it.value().truncated);
    if (it.value().exitStatus.has_value()) {
        // NOLINTNEXTLINE(bugprone-unchecked-optional-access) — guarded by has_value() one line up
        const auto &es0 = it.value().exitStatus.value();
        QJsonObject es;
        es.insert(QStringLiteral("exitCode"), es0.first);
        es.insert(QStringLiteral("status"), es0.second);
        result.insert(QStringLiteral("exitStatus"), es);
    } else {
        result.insert(QStringLiteral("exitStatus"), QJsonValue());
    }
    sendResponse(id, result);
}

void AcpConnection::handleTerminalWaitForExit(const QJsonValue &id, const QJsonObject &params)
{
    const QString terminalId = params.value(QStringLiteral("terminalId")).toString();
    auto it = m_terminals.find(terminalId);
    if (it == m_terminals.end()) {
        sendErrorResponse(id, kJsonRpcInvalidParams,
                          QStringLiteral("Unknown terminal id: ") + terminalId);
        return;
    }
    auto sendIt = [this, id, terminalId]() {
        auto it = m_terminals.find(terminalId);
        if (it == m_terminals.end() || !it.value().exitStatus.has_value()) {
            sendResponse(id, QJsonObject{});
            return;
        }
        QJsonObject es;
        // NOLINTNEXTLINE(bugprone-unchecked-optional-access) — guarded by has_value() above
        es.insert(QStringLiteral("exitCode"), it.value().exitStatus->first);
        // NOLINTNEXTLINE(bugprone-unchecked-optional-access) — guarded by has_value() above
        es.insert(QStringLiteral("status"), it.value().exitStatus->second);
        sendResponse(id, es);
    };
    if (it.value().exitStatus.has_value()) {
        sendIt();
    } else {
        it.value().waiters.append(sendIt);
    }
}

void AcpConnection::handleTerminalKill(const QJsonValue &id, const QJsonObject &params)
{
    const QString terminalId = params.value(QStringLiteral("terminalId")).toString();
    auto it = m_terminals.find(terminalId);
    if (it == m_terminals.end()) {
        sendResponse(id, QJsonObject{});
        return;
    }
    if (it.value().proc && it.value().proc->state() != QProcess::NotRunning) {
#ifdef Q_OS_WIN
        it.value().proc->kill();
#else
        it.value().proc->terminate();
#endif
    }
    sendResponse(id, QJsonObject{});
}

void AcpConnection::handleTerminalRelease(const QJsonValue &id, const QJsonObject &params)
{
    const QString terminalId = params.value(QStringLiteral("terminalId")).toString();
    auto it = m_terminals.find(terminalId);
    if (it == m_terminals.end()) {
        sendResponse(id, QJsonObject{});
        return;
    }
    if (it.value().proc) {
        if (it.value().proc->state() != QProcess::NotRunning) {
            it.value().proc->kill();
            it.value().proc->waitForFinished(500);
        }
        it.value().proc->deleteLater();
    }
    m_terminals.erase(it);
    sendResponse(id, QJsonObject{});
}

// ---------- Permission ---------------------------------------------------

void AcpConnection::handleRequestPermission(const QJsonValue &id,
                                            const QJsonObject &params,
                                            bool nestedOutcome)
{
    AcpProtocol::AcpPermissionRequest req;
    req.title = params.value(QStringLiteral("title")).toString();
    req.description = params.value(QStringLiteral("description")).toString();
    const QJsonObject toolCall = completedToolCall(params.value(QStringLiteral("toolCall")).toObject());
    if (m_isMuse)
        m_museUpdates.notePermissionAsked(toolCall.value(QStringLiteral("toolCallId")).toString());
    req.toolName = toolCall.value(QStringLiteral("name")).toString();
    req.toolKind = toolCall.value(QStringLiteral("kind")).toString();
    req.content = toolCall.value(QStringLiteral("content")).toArray();
    AcpProtocol::normalizeDiffPaths(req.content);
    req.rawInput = toolCall.value(QStringLiteral("rawInput")).toObject();
    AcpProtocol::injectToolCallPath(req.rawInput, toolCall.value(QStringLiteral("locations")).toArray());
    AcpProtocol::normalizeAntigravityToolInput(req.rawInput);
    if (req.title.isEmpty()) {
        req.title = toolCall.value(QStringLiteral("title")).toString();
    }
    if (req.description.isEmpty()) {
        req.description = contentArrayText(req.content);
    }
    if (req.description.isEmpty()) {
        const QString cmd = req.rawInput.value(QStringLiteral("command")).toString().trimmed();
        if (!cmd.isEmpty() && !req.title.contains(cmd))
            req.description = cmd;
    }
    for (const auto &v : params.value(QStringLiteral("options")).toArray()) {
        if (v.isObject()) {
            req.options.append(AcpProtocol::permissionOptionFromJson(v.toObject()));
        }
    }
    // agy puts its Auto review on the request's _meta; the tool call's is the
    // fallback in case a version moves it there.
    req.autoReview = AcpProtocol::antigravityAutoReview(params.value(QStringLiteral("_meta")).toObject());
    if (!req.autoReview)
        req.autoReview = AcpProtocol::antigravityAutoReview(toolCall.value(QStringLiteral("_meta")).toObject());
    // Use the JSON-RPC id (stringified) as the requestId we expose externally.
    const QString requestKey = rpcIdKey(id);
    req.requestId = requestKey;

    const QString policy = m_autoApproveProvider ? m_autoApproveProvider() : QStringLiteral("manual");
    // grill_me ask only shows a form and a team message only queues a prompt
    // (ADR 0008); asking permission first is pure friction.
    const QString &toolName = req.toolName;
    const QString toolTitle = toolCall.value(QStringLiteral("title")).toString();
    const QJsonObject toolInput = toolCall.value(QStringLiteral("rawInput")).toObject();
    const bool ownTool = GrillMeForm::isGrillMeToolCall(toolName, toolTitle, toolInput)
        || AcpTeamWire::isSendMessageCall(toolName, toolTitle, toolInput);
    if (policy == QLatin1String("allowAll") || ownTool) {
        const auto picked = AcpProtocol::pickAutoApproveOptionId(req.options);
        if (picked.has_value()) {
            sendResponse(id, AcpProtocol::permissionResponseToJson(QStringLiteral("selected"),
                                                                    picked.value(),
                                                                    nestedOutcome));
            return;
        }
        // No acceptable option — fall through to manual path.
    }

    const QJsonValue idCopy = id; // NOLINT(performance-unnecessary-copy-initialization) — captured by value in the resolver lambda below
    m_pendingPermissions.insert(requestKey,
        [this, idCopy, nestedOutcome](const QString &outcome, const QString &optionId) {
            sendResponse(idCopy, AcpProtocol::permissionResponseToJson(outcome,
                                                                        optionId,
                                                                        nestedOutcome));
        });
    emit pendingPermissionsChanged();
    emit permissionRequested(req);
}

void AcpConnection::respondToPermission(const QString &requestId, const QString &outcome, const QString &optionId)
{
    auto cb = m_pendingPermissions.take(requestId);
    if (!cb) {
        return;
    }
    cb(outcome, optionId);
    // A muse subagent asked after the turn's own end: nothing else may follow
    // that would end it.
    if (m_isMuse)
        schedulePromptIdleEnd();
    emit pendingPermissionsChanged();
}

void AcpConnection::cancelAllPendingPermissions(bool notify)
{
    if (m_pendingPermissions.isEmpty())
        return;
    const auto pending = std::exchange(m_pendingPermissions, {});
    for (auto it = pending.cbegin(); it != pending.cend(); ++it) {
        it.value()(QStringLiteral("cancelled"), QString());
        if (notify)
            emit permissionRequestClosed(it.key());
    }
    if (notify)
        emit pendingPermissionsChanged();
}

// ---------- ext_method passthrough --------------------------------------

void AcpConnection::handleExtMethod(const QJsonValue &id, const QJsonObject &params)
{
    Q_UNUSED(params);
    qCDebug(lcAcp) << "ext_method or unknown inbound — replying empty success";
    sendResponse(id, QJsonObject{});
}

// ---------- Process errors ----------------------------------------------

void AcpConnection::handleProcessError(QProcess::ProcessError err, const QString &message)
{
    QString raw;
    switch (err) {
    case QProcess::FailedToStart:
        raw = QStringLiteral("failed to spawn agent process");
        break;
    case QProcess::Crashed:
        raw = QStringLiteral("Agent process crashed");
        break;
    default:
        raw = message.isEmpty() ? QStringLiteral("Process error") : message;
        break;
    }
    appendDebugLog(QStringLiteral("process: errorOccurred kind=%1 raw=%2").arg(int(err)).arg(raw));
    emitClassifiedError(raw);
}

void AcpConnection::handleProcessFinished(int exitCode, QProcess::ExitStatus status)
{
    appendDebugLog(QStringLiteral("process: finished exitCode=%1 status=%2")
                       .arg(exitCode)
                       .arg(status == QProcess::NormalExit ? QStringLiteral("normal")
                                                           : QStringLiteral("crash")));
    if (!m_stopping && m_restart == Restart::Closing) {
        respawn();
        return;
    }
    if (!m_stopping && !m_handshakeDone && !m_effort.isEmpty() && !m_processFinished) {
        // A muse that does not know the settings the effort is passed with.
        appendDebugLog(QStringLiteral("effort: the agent did not start with it; starting without"));
        m_effortRefused = true;
        m_effort.clear();
        m_wantedEffort = QString();
        respawn();
        return;
    }
    m_restartTimer->stop();
    m_afterRestart.clear();
    cancelAllPendingPermissions();
    stopSessionBusyRetry();
    if (m_promptIdleEndTimer)
        m_promptIdleEndTimer->stop();
    m_openPrompts = 0;
    m_openToolCalls.clear();
    // Nothing more to catch up with: its pending callbacks never run (the
    // load's answer will not come), so drop them with the state.
    disarmCatchUp();
    m_catchUp.loadInFlight = false;
    m_catchUp.listInFlight = false;
    m_catchUp.replay.clear();
    m_catchUp.afterLoad.clear();
    m_leftRunning.clear();
    m_toolStatus.clear();
    m_commandTimer->stop();
    if (m_commandWatch.clear())
        emit runningCommandsChanged();
    // Background tasks die with their agent process.
    m_liveAsyncTasks.clear();
    emitAsyncTasksIfChanged();
    m_bgIdleTimer->stop(); // dead process: no wake-up will come
    // Wake-ups and cron jobs are session-only and die with the process.
    if (m_scheduledJobs.clear())
        emit scheduledJobsChanged();
    rearmScheduledJobExpiry();
    m_processFinished = true;
    m_exitCutTurn = m_promptInFlight;
    // If the process died mid-turn, close the turn so the UI re-enables Send.
    endPrompt();
    // Surface the exit so the dock can switch into the "Agent exited" state.
    // No auto-reconnect — the user must click Restart.
    emit agentExited(exitCode, status);
    failResume(tr("The agent exited (code %1) before it resumed the session").arg(exitCode));
}

void AcpConnection::emitClassifiedError(const QString &raw)
{
    const auto kind = AcpErrorClassifier::classify(raw);
    const QString hint = AcpErrorClassifier::loginHint(m_agent.command, m_agent.args);
    const QString friendly = AcpErrorClassifier::friendlyMessage(kind, raw, hint);
    appendDebugLog(QStringLiteral("error: kind=%1 raw=%2").arg(int(kind)).arg(raw));
    appendDebugLog(QStringLiteral("error: friendly=%1").arg(friendly));
    emit errorOccurred(kind, friendly);
    failResume(friendly);
}

void AcpConnection::beginPrompt()
{
    if (m_promptInFlight) {
        return;
    }
    m_promptInFlight = true;
    m_turnHadOpenPrompt = false;
    m_promptProducedOutput = false;
    m_turnEndConfirmed = false;
    m_nextStepDue = false;
    m_turnCancelled = false;
    m_processFinished = false;
    // A turn is running: its own promptEnded settles supervisors from here.
    m_bgIdleTimer->stop();
    emit promptStarted();
}

void AcpConnection::endPrompt()
{
    if (m_promptIdleEndTimer)
        m_promptIdleEndTimer->stop();
    if (!m_promptInFlight)
        return;
    if (m_openPrompts > 0)
        return;
    releaseOpenDaemons();
    m_promptInFlight = false;
    emit promptEnded();
}

void AcpConnection::notePromptOpened()
{
    if (m_promptIdleEndTimer)
        m_promptIdleEndTimer->stop();
    if (m_openPrompts == 0 && m_promptInFlight)
        m_openPrompts = 1;
    if (m_openPrompts++ == 0)
        beginPrompt();
    m_turnHadOpenPrompt = true;
}

void AcpConnection::notePromptClosed()
{
    if (m_openPrompts > 0)
        --m_openPrompts;
    if (m_openPrompts == 0) {
        // The session/prompt result is the agent's own end-of-turn verdict;
        // tool calls it left unclosed (cancelled, backgrounded) are stale.
        m_openToolCalls.clear();
        m_toolCallInfo.clear();
        if (m_commandWatch.turnEnded())
            emit runningCommandsChanged();
        schedulePromptIdleEnd();
    }
}

void AcpConnection::noteStreamingActivity()
{
    if (!m_commandWatch.isEmpty()) // its timer re-checks this when it fires
        m_commandWatch.noteActivity(QDateTime::currentMSecsSinceEpoch());
    if (!m_promptInFlight)
        beginPrompt();
    if (m_openPrompts == 0 && !m_busyRetryPending)
        schedulePromptIdleEnd();
}

// A session/prompt turn ends on its prompt result. A wake-up turn (Claude Code
// woke the model itself: a background task finished, a Monitor event) has no
// such frame, so the quiet-period guess ends it; its cycle result is the real
// end. Monitor events can come a second apart, faster than any guess settles.
// Open work keeps the guess in charge: the cycle may be held for it.
void AcpConnection::noteModelCycleResult()
{
    if (!m_promptInFlight || m_openPrompts > 0 || m_busyRetryPending || hasOpenWork())
        return;
    m_turnEndConfirmed = true;
    endPrompt();
}

void AcpConnection::schedulePromptIdleEnd(int delayMs)
{
    if (!m_promptInFlight || m_openPrompts > 0 || m_busyRetryPending || hasOpenWork())
        return;
    const int ms = delayMs >= 0
        ? delayMs
        : m_turnHadOpenPrompt ? kPromptIdleEndDelayMs
        : m_nextStepDue       ? m_nextStepDelayMs
                              : m_wakeIdleEndDelayMs;
    m_promptIdleEndTimer->start(ms);
}

int AcpConnection::liveTaskIndex(const QString &taskId) const
{
    for (int i = 0; i < m_liveAsyncTasks.size(); ++i) {
        if (m_liveAsyncTasks.at(i).taskId == taskId)
            return i;
    }
    return -1;
}

bool AcpConnection::hasStoppableBackgroundTask() const
{
    for (const auto &t : m_liveAsyncTasks) {
        if (t.canStop)
            return true;
    }
    return false;
}

void AcpConnection::stopBackgroundTask(const QString &taskId)
{
    const int idx = liveTaskIndex(taskId);
    if (idx < 0 || !m_liveAsyncTasks.at(idx).canStop || m_sessionId.isEmpty())
        return;
    QJsonObject params;
    params.insert(QStringLiteral("sessionId"), m_sessionId);
    params.insert(QStringLiteral("asyncTaskId"), taskId);
    sendRequest(AcpProtocol::kMethodAsyncTaskStop, params,
                [this, taskId](const QJsonValue &result, const QJsonValue &error) {
                    if (!error.isUndefined() && !error.isNull()) {
                        emit requestFailed(rpcErrorMessage(error));
                        return;
                    }
                    // `stopped:false` = already finished or not stoppable. The
                    // authoritative removal is the async_task_state_update.
                    appendDebugLog(QStringLiteral("async_task/stop %1: stopped=%2")
                                       .arg(taskId,
                                            result.toObject().value(QStringLiteral("stopped")).toBool()
                                                ? QStringLiteral("true") : QStringLiteral("false")));
                });
}

void AcpConnection::noteScheduledJobUpdate(const QJsonObject &update)
{
    if (!m_scheduledJobs.apply(update, QDateTime::currentMSecsSinceEpoch()))
        return;
    emit scheduledJobsChanged();
    rearmScheduledJobExpiry();
}

void AcpConnection::rearmScheduledJobExpiry()
{
    const qint64 next = m_scheduledJobs.nextExpiryMs();
    if (next == 0) {
        m_scheduledExpiryTimer->stop();
        return;
    }
    const qint64 delay = std::max<qint64>(next - QDateTime::currentMSecsSinceEpoch(), 0);
    // QTimer takes an int; the 7-day cap on recurring jobs fits with room to spare.
    m_scheduledExpiryTimer->start(static_cast<int>(std::min<qint64>(delay, (std::numeric_limits<int>::max)())));
}

bool AcpConnection::hasOwnBackgroundWork() const
{
    return !m_liveAsyncTasks.isEmpty() || watchesLeftRunning() || m_wakeReplyDue
        || (m_bgIdleTimer && m_bgIdleTimer->isActive());
}

bool AcpConnection::hasPendingBackgroundWork() const
{
    return hasOwnBackgroundWork() || (m_externalWorkProbe && m_externalWorkProbe());
}

void AcpConnection::notifyExternalWorkChanged()
{
    emit externalWorkChanged();
    // The external work just ended: supervisors waiting on backgroundIdle go on.
    if (!m_promptInFlight && !hasPendingBackgroundWork() && m_bgIdleTimer)
        m_bgIdleTimer->start(0);
}

bool AcpConnection::agentWorkPending() const
{
    return ownWorkPending() || hasPendingBackgroundWork();
}

bool AcpConnection::ownWorkPending() const
{
    if (hasOwnBackgroundWork())
        return true;
    const auto &jobs = m_scheduledJobs.jobs();
    return std::any_of(jobs.cbegin(), jobs.cend(), [](const AcpProtocol::AcpScheduledJob &job) {
        return job.kind == AcpProtocol::AcpScheduledJob::Kind::Monitor;
    });
}

bool AcpConnection::hasOpenWork() const
{
    if (!m_pendingPermissions.isEmpty())
        return true;
    for (auto it = m_openToolCalls.cbegin(); it != m_openToolCalls.cend(); ++it) {
        if (!m_commandWatch.isDaemon(it.key()))
            return true;
    }
    return false;
}

void AcpConnection::markOpenToolCallsBackgrounded()
{
    // Copy: a receiver may answer with traffic that touches the set.
    const QHash<QString, QString> open = m_openToolCalls;
    for (auto it = open.cbegin(); it != open.cend(); ++it) {
        if (toolCallNotStarted(it.value()))
            continue; // waits for the user's next prompt, nothing to watch
        const QString &id = it.key();
        // A daemon (agy's IsDaemon: a dev server) is meant to run on. Shown as
        // running, but nobody waits for it: a goal or a team turn that did
        // would wait for good.
        if (!m_commandWatch.isDaemon(id))
            m_leftRunning.insert(id);
        AcpProtocol::AcpToolCallUpdate u;
        u.id = id;
        u.backgrounded = true;
        emit toolCallUpdated(u);
    }
}

// A wake-up turn has no session/prompt result to mark what it leaves running,
// and a daemon it started does not hold it open (hasOpenWork).
void AcpConnection::releaseOpenDaemons()
{
    if (m_openToolCalls.isEmpty() || m_commandWatch.isEmpty())
        return;
    const QList<QString> open = m_openToolCalls.keys();
    for (const QString &id : open) {
        if (!m_commandWatch.isDaemon(id))
            continue;
        m_openToolCalls.remove(id);
        AcpProtocol::AcpToolCallUpdate u;
        u.id = id;
        u.backgrounded = true;
        emit toolCallUpdated(u);
    }
}

// ---------- Command check -------------------------------------------------

void AcpConnection::refreshAgentKind()
{
    m_isAntigravity = isAntigravityAgent(m_agent)
        || m_agentInfo.name.startsWith(QLatin1String("Antigravity"), Qt::CaseInsensitive);
    m_isMuse = AcpMuse::isMuseAgent(m_agent)
        || m_agentInfo.name.compare(QLatin1String("muse"), Qt::CaseInsensitive) == 0;
    m_streamsOutsidePrompts = m_isMuse
        || (m_isAntigravity
            && QVersionNumber::fromString(m_agentInfo.version) >= QVersionNumber(1, 6, 1));
}

// ---------- Reasoning effort on the command line --------------------------

bool AcpConnection::hostsEffort() const
{
    return !m_effortRefused && AcpMuse::isMuseAgent(m_agent);
}

QList<AcpProtocol::AcpConfigOption> AcpConnection::readConfigOptions(const QJsonArray &options)
{
    QList<AcpProtocol::AcpConfigOption> out = parseConfigOptions(options);
    m_hostEffort = hostsEffort() && m_capabilities.sessionResume
        && AcpMuse::addEffortOption(out, m_wantedEffort.value_or(QString()));
    return out;
}

void AcpConnection::setHostEffort(const QString &effort)
{
    m_wantedEffort = AcpMuse::isEffortTier(effort) ? effort : QString();
    for (AcpProtocol::AcpConfigOption &option : m_configOptions) {
        if (option.id == AcpMuse::kEffortOptionId)
            option.currentValue = m_wantedEffort->isEmpty() ? QString(AcpMuse::kEffortDefault) : *m_wantedEffort;
    }
    // Later, like an agent's answer: the caller may be handling initialized().
    QTimer::singleShot(0, this, [this]() { emit configOptionsUpdated(m_configOptions); });
}

bool AcpConnection::effortRestartDue() const
{
    // Everything the agent runs or scheduled would die with its process.
    return m_hostEffort && m_wantedEffort.value_or(QString()) != m_effort && !m_promptInFlight
        && !m_stopping && m_channel && m_channel->isRunning() && !ownWorkPending()
        && m_scheduledJobs.jobs().isEmpty() && m_pendingPermissions.isEmpty();
}

void AcpConnection::restartForEffort()
{
    appendDebugLog(QStringLiteral("effort: restarting the agent for \"%1\"")
                       .arg(m_wantedEffort->isEmpty() ? QString(AcpMuse::kEffortDefault) : *m_wantedEffort));
    m_restart = Restart::Closing;
    m_restartInputClosed = false;
    m_resumeSessionId = m_sessionId;
    m_restartTimer->start(kStopGraceMs);
    closeInputForRestart(/*force=*/false);
}

void AcpConnection::closeInputForRestart(bool force)
{
    // Answers still due (a model just set) come first: the agent saves what
    // they changed with the session.
    if (m_restartInputClosed || (!force && !m_pending.isEmpty()))
        return;
    m_restartInputClosed = true;
    m_channel->closeInput();
    if (!m_channel->isRunning()) // it reports no exit of its own
        m_restartTimer->start(0);
}

void AcpConnection::onRestartTimer()
{
    if (m_restart != Restart::Closing)
        return;
    if (!m_restartInputClosed) {
        m_restartTimer->start(kStopGraceMs);
        closeInputForRestart(/*force=*/true);
        return;
    }
    if (m_channel->isRunning()) {
        m_restartTimer->start(kStopKillReportMs);
        m_channel->kill();
        return;
    }
    respawn();
}

void AcpConnection::respawn()
{
    m_restartTimer->stop();
    if (m_restart == Restart::Closing)
        m_restart = Restart::Starting;
    if (IAcpProcessChannel *old = std::exchange(m_channel, nullptr)) {
        old->disconnect(this);
        old->deleteLater();
    }
    // By value: spawn() assigns both members.
    const AcpAgentDefinition agent = m_agent;
    const QString workingDir = m_workingDir;
    spawn(agent, workingDir);
}

// ---------- Tool call bookkeeping -----------------------------------------

void AcpConnection::noteToolCallInfo(const QJsonObject &update, bool started)
{
    const QString id = update.value(QStringLiteral("toolCallId")).toString();
    if (AcpProtocol::toolCallStatusIsTerminal(update.value(QStringLiteral("status")).toString())) {
        m_toolCallInfo.remove(id);
        return;
    }
    if (started) {
        m_toolCallInfo.insert(id, update); // shares the parsed frame
        return;
    }
    const auto it = m_toolCallInfo.find(id);
    if (it == m_toolCallInfo.end())
        return;
    static constexpr QLatin1String kKeys[] = {
        QLatin1String("title"), QLatin1String("name"), QLatin1String("kind"), QLatin1String("rawInput"),
        QLatin1String("locations"),
    };
    for (const QLatin1String key : kKeys) {
        if (const QJsonValue value = update.value(key); !value.isUndefined() && !value.isNull())
            it->insert(key, value);
    }
}

QJsonObject AcpConnection::completedToolCall(QJsonObject toolCall) const
{
    if (toolCall.contains(QStringLiteral("title")) || toolCall.contains(QStringLiteral("rawInput")))
        return toolCall;
    const QString id = m_museUpdates.cardId(toolCall.value(QStringLiteral("toolCallId")).toString());
    const QJsonObject known = m_toolCallInfo.value(id);
    for (auto it = known.begin(); it != known.end(); ++it) {
        if (!toolCall.contains(it.key()))
            toolCall.insert(it.key(), it.value());
    }
    return toolCall;
}

void AcpConnection::settleOpenToolCalls()
{
    // Copy: a receiver may answer with traffic that touches the set.
    const QHash<QString, QString> open = m_openToolCalls;
    for (auto it = open.cbegin(); it != open.cend(); ++it) {
        if (toolCallNotStarted(it.value()))
            continue; // still waits for the user's permission
        m_openToolCalls.remove(it.key());
        AcpProtocol::AcpToolCallUpdate u;
        u.id = it.key();
        u.status = QStringLiteral("completed");
        emit toolCallUpdated(u);
    }
}

void AcpConnection::setCommandCheckMinutes(int minutes)
{
    m_commandWatch.setIntervalMs(qint64(qBound(0, minutes, AcpCommandWatch::kMaxCheckMinutes))
                                 * AcpCommandWatch::kMinuteMs);
    rearmCommandTimer();
}

void AcpConnection::setCommandCheckIntervalMsForTest(qint64 ms)
{
    m_commandWatch.setIntervalMs(ms);
    rearmCommandTimer();
}

void AcpConnection::watchCommand(const QString &toolCallId, const QString &name, const QString &status,
                                 const QJsonObject &rawInput)
{
    if (!isAntigravity())
        return;
    if (m_commandWatch.note(toolCallId, name, status, rawInput, QDateTime::currentMSecsSinceEpoch()))
        emit runningCommandsChanged();
    rearmCommandTimer();
}

void AcpConnection::rearmCommandTimer()
{
    const qint64 next = m_commandWatch.nextDueMs();
    if (next == 0) {
        m_commandTimer->stop();
        return;
    }
    const qint64 delay = std::clamp<qint64>(next - QDateTime::currentMSecsSinceEpoch(), 0,
                                            (std::numeric_limits<int>::max)());
    // Activity only moves a check later, and is not followed here: the timer
    // fires at the old time, finds nothing due and is armed again.
    if (!m_commandTimer->isActive() || m_commandTimer->remainingTime() > delay)
        m_commandTimer->start(static_cast<int>(delay));
}

void AcpConnection::onCommandTimer()
{
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const AcpCommandWatch::Due due = m_commandWatch.due(now);
    // Receivers may drive this connection: copy what they are told about.
    QVector<AcpCommandWatch::Command> overdue;
    for (const QString &id : due.overdue) {
        if (const AcpCommandWatch::Command *c = m_commandWatch.find(id))
            overdue.append(*c);
    }
    if (due.listChanged)
        emit runningCommandsChanged();
    for (const AcpCommandWatch::Command &c : std::as_const(overdue))
        emit commandOverdue(c);
    if (!due.check.isEmpty()) {
        const bool held = !m_promptInFlight || (m_commandCheckHold && m_commandCheckHold());
        // Not now: the user has to answer something first. Look again after
        // another full silence.
        if (held || !checkCommands(due.check, /*byUser=*/false))
            m_commandWatch.noteActivity(now);
    }
    rearmCommandTimer();
}

bool AcpConnection::sendAgentNote(const QString &text)
{
    if (m_sessionId.isEmpty() || !m_channel || !m_channel->isRunning() || m_busyRetryPending
        || m_catchUp.loadInFlight || !m_pendingPermissions.isEmpty()) {
        return false;
    }
    if (!m_promptInFlight) {
        sendPrompt(text, {});
        return true;
    }
    if (m_openPrompts == 0) {
        // Into a wake-up turn: no prompt of ours is out, so this one's result
        // is the turn's end (notePromptOpened would count the turn as another).
        m_promptIdleEndTimer->stop();
        m_openPrompts = 1;
        m_turnHadOpenPrompt = true;
    } else {
        // agy answers the older prompt at once and goes on under this one.
        notePromptOpened();
    }
    dispatchSessionPrompt(text, {});
    return true;
}

bool AcpConnection::checkCommands(const QStringList &toolCallIds, bool byUser)
{
    QVector<AcpCommandWatch::Command> asked;
    QStringList ids;
    for (const AcpCommandWatch::Command &c : m_commandWatch.commands()) {
        if (c.startedAtMs == 0 || (toolCallIds.isEmpty() ? c.daemon : !toolCallIds.contains(c.toolCallId)))
            continue;
        asked.append(c);
        ids.append(c.toolCallId);
    }
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (asked.isEmpty() || !sendAgentNote(AcpCommandWatch::checkPrompt(asked, byUser, now)))
        return false;
    appendDebugLog(QStringLiteral("command check: asked about %1 command(s)%2")
                       .arg(asked.size())
                       .arg(byUser ? QStringLiteral(" for the user") : QString()));
    m_commandWatch.noteChecked(ids, !byUser, now);
    rearmCommandTimer();
    emit commandsChecked(asked, byUser);
    return true;
}

bool AcpConnection::stopCommand(const QString &toolCallId)
{
    const AcpCommandWatch::Command *found = m_commandWatch.find(toolCallId);
    if (!found || found->startedAtMs == 0)
        return false;
    const AcpCommandWatch::Command command = *found;
    if (!sendAgentNote(AcpCommandWatch::stopPrompt(command)))
        return false;
    appendDebugLog(QStringLiteral("command check: asked to stop a command"));
    emit commandStopRequested(command);
    return true;
}

bool AcpConnection::questionAwaitsAnswer() const
{
    // m_toolStatus holds only calls since the last prompt (plus ones left
    // running), a handful; this runs on a catch-up's load decision only.
    return std::any_of(m_toolStatus.cbegin(), m_toolStatus.cend(),
                       [](const QString &status) { return toolCallNotStarted(status); });
}

bool AcpConnection::catchUpSupported() const
{
    return m_capabilities.sessionLoad && m_capabilities.sessionList;
}

void AcpConnection::armCatchUp()
{
    // agy >= 1.6.1 streams its wake-up turns, so there is nothing to catch up
    // with, and a load would kill the commands that are running.
    if (!catchUpSupported() || m_streamsOutsidePrompts || m_sessionId.isEmpty())
        return;
    m_catchUp.settledSinceMs = 0;
    m_catchUp.pollDelayMs = m_catchUpPollMs;
    if (m_catchUp.armed)
        return; // keeps its baseline: a turn ended since only moves it
    m_catchUp.armed = true;
    m_catchUp.updatedAt.clear();
    appendDebugLog(QStringLiteral("catch-up: armed (%1 call(s) left running)").arg(m_leftRunning.size()));
    // The first answer is the baseline: take it at once (after the prompt
    // result that armed this is done), before a fast wake-up can move it.
    m_catchUpTimer->start(0);
}

void AcpConnection::disarmCatchUp()
{
    if (!m_catchUp.armed)
        return;
    // Calls nobody watches any more are not work anyone can wait for (a failed
    // session/list, or a process exit, which stops the idle timer after this).
    const bool wasPending = watchesLeftRunning() || m_wakeReplyDue;
    m_catchUp.armed = false;
    m_catchUpTimer->stop();
    clearWakeReplyDue();
    appendDebugLog(QStringLiteral("catch-up: settled"));
    emitAsyncTasksIfChanged();
    if (wasPending && m_liveAsyncTasks.isEmpty() && !m_promptInFlight)
        m_bgIdleTimer->start(0);
}

void AcpConnection::noteWakeReplyArrived(const QJsonObject &update)
{
    if (m_wakeReplyDue && AcpProtocol::subagentParentToolCallId(update).isEmpty())
        clearWakeReplyDue();
}

void AcpConnection::clearWakeReplyDue()
{
    if (!m_wakeReplyDue)
        return;
    m_wakeReplyDue = false;
    m_wakeReplyTimer->stop();
}

void AcpConnection::scheduleCatchUpPoll()
{
    if (!m_catchUp.armed)
        return;
    m_catchUpTimer->start(m_catchUp.pollDelayMs);
    m_catchUp.pollDelayMs = qMin(m_catchUp.pollDelayMs * 3 / 2, kCatchUpMaxPollMs);
}

void AcpConnection::pollCatchUp()
{
    if (!m_catchUp.armed || m_catchUp.listInFlight || m_catchUp.loadInFlight)
        return;
    // A session/prompt in flight streams by itself, and so does a turn with a
    // call open: a load now could kill what it is running.
    if (m_openPrompts > 0 || m_busyRetryPending || hasOpenWork()) {
        scheduleCatchUpPoll();
        return;
    }
    requestCatchUpList(QString(), 0);
}

void AcpConnection::requestCatchUpList(const QString &cursor, int page)
{
    // session/list answers every session of the cwd, a page at a time.
    constexpr int kMaxPages = 8;
    QJsonObject params;
    params.insert(QStringLiteral("cwd"), m_workingDir);
    if (!cursor.isEmpty())
        params.insert(QStringLiteral("cursor"), cursor);
    m_catchUp.listInFlight = true;
    sendRequest(AcpProtocol::kMethodSessionList, params,
                [this, page](const QJsonValue &result, const QJsonValue &error) {
                    m_catchUp.listInFlight = false;
                    if (!m_catchUp.armed)
                        return;
                    if (!error.isUndefined() && !error.isNull()) {
                        appendDebugLog(QStringLiteral("catch-up: session/list failed: %1")
                                           .arg(rpcErrorMessage(error)));
                        disarmCatchUp();
                        return;
                    }
                    const QJsonObject obj = result.toObject();
                    for (const auto &v : obj.value(QStringLiteral("sessions")).toArray()) {
                        const QJsonObject s = v.toObject();
                        if (s.value(QStringLiteral("sessionId")).toString() == m_sessionId) {
                            onCatchUpUpdatedAt(s.value(QStringLiteral("updatedAt")).toString());
                            return;
                        }
                    }
                    const QString next = obj.value(QStringLiteral("nextCursor")).toString();
                    if (!next.isEmpty() && page + 1 < kMaxPages) {
                        requestCatchUpList(next, page + 1);
                        return;
                    }
                    // Not listed: nothing to compare, so load at each poll is
                    // all that would be left. Stop instead.
                    appendDebugLog(QStringLiteral("catch-up: session not in session/list"));
                    disarmCatchUp();
                });
}

void AcpConnection::onCatchUpUpdatedAt(const QString &updatedAt)
{
    if (hasOpenWork()) { // since the poll went out; see pollCatchUp
        scheduleCatchUpPoll();
        return;
    }
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (m_catchUp.updatedAt.isEmpty()) {
        m_catchUp.updatedAt = updatedAt;
    } else if (updatedAt != m_catchUp.updatedAt) {
        m_catchUp.updatedAt = updatedAt;
        m_catchUp.settledSinceMs = 0;
        m_catchUp.pollDelayMs = m_catchUpPollMs;
        runCatchUpLoad([this]() { scheduleCatchUpPoll(); });
        return;
    } else if (m_leftRunning.isEmpty()) {
        if (m_catchUp.settledSinceMs == 0)
            m_catchUp.settledSinceMs = now;
        else if (now - m_catchUp.settledSinceMs >= m_catchUpSettleMs) {
            disarmCatchUp();
            return;
        }
    }
    scheduleCatchUpPoll();
}

void AcpConnection::runCatchUpLoad(std::function<void()> then)
{
    if (then)
        m_catchUp.afterLoad.append(std::move(then));
    if (m_catchUp.loadInFlight)
        return;
    if (questionAwaitsAnswer()) {
        // agy answers a pending ask_question only from the session state it
        // asked in: a session/load resets it, so the user's answer would arrive
        // as an ordinary message and the model would ask again. Nothing is
        // missed: agy does not wake the model while it waits, and the answer's
        // own turn streams what follows.
        appendDebugLog(QStringLiteral("catch-up: load skipped, a question awaits its answer"));
        const auto callbacks = std::exchange(m_catchUp.afterLoad, {});
        for (const auto &cb : callbacks)
            cb();
        return;
    }
    m_catchUp.loadInFlight = true;
    m_catchUp.replay.clear();
    QJsonObject params;
    params.insert(QStringLiteral("sessionId"), m_sessionId);
    params.insert(QStringLiteral("cwd"), m_workingDir);
    params.insert(QStringLiteral("mcpServers"), m_mcpServers);
    insertSessionMeta(params); // a load restarts agy's session from this request
    sendRequest(AcpProtocol::kMethodSessionLoad, params,
                [this](const QJsonValue &, const QJsonValue &error) {
                    m_catchUp.loadInFlight = false;
                    const QList<QJsonObject> replay = std::exchange(m_catchUp.replay, {});
                    if (!error.isUndefined() && !error.isNull()) {
                        appendDebugLog(QStringLiteral("catch-up: session/load failed: %1")
                                           .arg(rpcErrorMessage(error)));
                    } else {
                        applyCatchUp(replay);
                    }
                    const auto callbacks = std::exchange(m_catchUp.afterLoad, {});
                    for (const auto &cb : callbacks)
                        cb();
                });
}

void AcpConnection::applyCatchUp(const QList<QJsonObject> &replay)
{
    const AcpCatchUp::Seen seen{m_turnText, m_toolStatus};
    const QList<QJsonObject> missing = AcpCatchUp::missingUpdates(replay, seen);
    appendDebugLog(QStringLiteral("catch-up: replay %1 update(s), %2 missing")
                       .arg(replay.size())
                       .arg(missing.size()));
    if (missing.isEmpty())
        return;
    // Through the live path, so the model, the view and the turn bookkeeping
    // see a wake-up turn like any other.
    QStringList stillRunning;
    for (const QJsonObject &update : missing) {
        handleInboundNotification(QLatin1String(AcpProtocol::kMethodSessionUpdate),
                                  QJsonObject{{QStringLiteral("sessionId"), m_sessionId},
                                              {QStringLiteral("update"), update}});
        const QString id = update.value(QStringLiteral("toolCallId")).toString();
        if (!id.isEmpty()
            && !AcpProtocol::toolCallStatusIsTerminal(update.value(QStringLiteral("status")).toString()))
            stillRunning.append(id);
    }
    // A call the replay shows running is not this catch-up's to wait for: the
    // next one reports its end.
    for (const QString &id : std::as_const(stillRunning)) {
        const QString status = m_openToolCalls.take(id);
        // Not open, or a question waiting for the user's next prompt: it must
        // not hold the wake-up turn open, and no catch-up reports its end.
        if (status.isEmpty() || toolCallNotStarted(status))
            continue;
        m_leftRunning.insert(id);
        AcpProtocol::AcpToolCallUpdate u;
        u.id = id;
        u.backgrounded = true;
        emit toolCallUpdated(u);
    }
    emitAsyncTasksIfChanged();
    schedulePromptIdleEnd(kPromptIdleEndDelayMs);
}

void AcpConnection::trackToolCallStatus(const QString &toolCallId, const QString &status)
{
    if (toolCallId.isEmpty() || status.isEmpty())
        return;
    if (catchUpSupported())
        m_toolStatus.insert(toolCallId, status);
    if (AcpProtocol::toolCallStatusIsTerminal(status)) {
        if (m_leftRunning.remove(toolCallId)) {
            // The last command agy was running in the background ended with no
            // prompt open (a catch-up saw it): agy wakes the model now, and the
            // turn is not over until that reply.
            if (m_leftRunning.isEmpty() && m_catchUp.armed && m_openPrompts == 0 && !m_busyRetryPending) {
                m_wakeReplyDue = true;
                m_wakeReplyTimer->start(m_catchUpSettleMs);
            }
            emitAsyncTasksIfChanged();
        }
        // The last open tool just closed: the turn may now go quiet and end
        // (schedulePromptIdleEnd checks that nothing else is open).
        if (m_openToolCalls.remove(toolCallId))
            schedulePromptIdleEnd();
    } else {
        m_openToolCalls.insert(toolCallId, status);
    }
}

void AcpConnection::applyAsyncTaskEvent(const AcpProtocol::AcpAsyncTaskEvent &ev)
{
    using Kind = AcpProtocol::AcpAsyncTaskEvent::Kind;
    switch (ev.kind) {
    case Kind::Spawned: {
        AcpProtocol::AcpBackgroundTask task{ev.taskId, ev.name.isEmpty() ? ev.description : ev.name,
                                            ev.toolCallId, ev.canStop};
        const int idx = liveTaskIndex(ev.taskId);
        if (idx < 0)
            m_liveAsyncTasks.append(task);
        else
            m_liveAsyncTasks[idx] = task;
        break;
    }
    case Kind::Progress: {
        // The tool-call id can arrive late, on progress (air-extensions.md,
        // "Tool call of a task"). Never resurrect a task already finished.
        const int idx = liveTaskIndex(ev.taskId);
        if (idx >= 0 && !ev.toolCallId.isEmpty())
            m_liveAsyncTasks[idx].toolCallId = ev.toolCallId;
        break;
    }
    case Kind::StateChanged: {
        const int idx = liveTaskIndex(ev.taskId);
        if (AcpProtocol::asyncTaskStateIsLive(ev.state)) {
            if (idx < 0)
                m_liveAsyncTasks.append({ev.taskId, ev.name, ev.toolCallId, ev.canStop});
        } else if (idx >= 0) {
            m_liveAsyncTasks.removeAt(idx);
        }
        break;
    }
    }
    emitAsyncTasksIfChanged();
}

void AcpConnection::emitAsyncTasksIfChanged()
{
    // agy's commands left running count as tasks while a catch-up watches them.
    const qsizetype watched = watchesLeftRunning() ? m_leftRunning.size() : 0;
    QStringList ids;
    ids.reserve(m_liveAsyncTasks.size() + watched);
    for (const auto &task : std::as_const(m_liveAsyncTasks)) {
        if (!task.toolCallId.isEmpty())
            ids.append(task.toolCallId);
    }
    if (watched > 0) {
        for (const QString &id : std::as_const(m_leftRunning))
            ids.append(id);
    }
    ids.sort();
    const int live = int(m_liveAsyncTasks.size());
    const int count = live + int(watched);
    if (count == m_lastEmittedAsyncCount && ids == m_lastEmittedAsyncToolIds)
        return;
    const int previousLive = m_lastEmittedLiveTaskCount;
    m_lastEmittedAsyncCount = count;
    m_lastEmittedLiveTaskCount = live;
    m_lastEmittedAsyncToolIds = ids;
    if (count > 0) {
        m_bgIdleTimer->stop();
    } else if (previousLive > 0) {
        // Last task done: give the wake-up turn a window to begin. A watched
        // command's end waits for agy's reply instead (m_wakeReplyDue).
        m_bgIdleTimer->start(m_bgWakeGraceMs);
    }
    emit asyncTasksChanged(count, ids);
}

void AcpConnection::clearDebugLog()
{
    m_debugLog.clear();
}

void AcpConnection::appendDebugLog(QString line)
{
    if (line.size() > kDebugLogLineMaxChars) {
        line.truncate(kDebugLogLineMaxChars);
        line.append(QStringLiteral("… [truncated]"));
    }
    const QString prefixed =
        QStringLiteral("[%1] %2").arg(QTime::currentTime().toString(QStringLiteral("HH:mm:ss.zzz")), line);
    m_debugLog.append(prefixed);
    if (m_debugLog.size() > kDebugLogMaxLines) {
        m_debugLog.erase(m_debugLog.begin(),
                         m_debugLog.begin() + (m_debugLog.size() - kDebugLogMaxLines));
    }
    qCDebug(lcAcp).noquote() << prefixed;
    emit debugLogAppended(prefixed);
}

void AcpConnection::appendDebugFrameLog(const char *direction, const QByteArray &bytes)
{
    QString text = QString::fromUtf8(bytes);
    // Trim trailing newline so the log line stays single-line.
    while (text.endsWith(QLatin1Char('\n')) || text.endsWith(QLatin1Char('\r'))) {
        text.chop(1);
    }
    appendDebugLog(QStringLiteral("%1 %2").arg(QString::fromLatin1(direction), text));
}
