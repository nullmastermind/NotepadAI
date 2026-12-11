/*
 * This file is part of Notepad Next.
 * Copyright 2026 NotepadAI contributors
 *
 * Notepad Next is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#include "AcpTeamManager.h"

#include "AcpAgentManager.h"
#include "AcpAgentRegistry.h"
#include "AcpConnection.h"
#include "AcpSessionModel.h"
#include "AcpTeamRegistry.h"
#include "AcpTeamWire.h"
#include "ComposerMention.h"
#include "TeamMcp.h"
#include "control/ControlEvents.h"
#include "docks/AiAgentDock.h"
#include "widgets/AcpSessionView.h"

#include <QDateTime>
#include <QJsonArray>
#include <QLoggingCategory>
#include <QMessageBox>
#include <QPushButton>
#include <QUuid>

#include <utility>

Q_LOGGING_CATEGORY(lcAcpTeam, "notepadai.acp.team")

namespace {

constexpr QLatin1String kOrchestrator(AcpTeam::kOrchestrator);
constexpr char kMarkerTeamPermission[] = "team-permission";

qint64 nowMs()
{
    return QDateTime::currentMSecsSinceEpoch();
}

// The turn's last reply: the newest main-agent message after the prompt that
// started it.
QString lastReply(const AcpSessionModel *model)
{
    if (!model)
        return {};
    const QVector<AcpMessage> &messages = model->messages();
    for (qsizetype i = messages.size() - 1; i >= 0; --i) {
        const AcpMessage &m = messages.at(i);
        if (m.role == QLatin1String("user"))
            break;
        if (m.role != QLatin1String("assistant") || m.fromGoalJudge)
            continue;
        QString text;
        for (const AcpProtocol::AcpContentBlock &block : m.content) {
            if (block.kind == AcpProtocol::AcpContentBlock::Kind::Text)
                text += block.text;
        }
        if (!text.trimmed().isEmpty())
            return text;
    }
    return {};
}


} // namespace

AcpTeamManager::AcpTeamManager(AcpAgentManager *agents, ApplicationSettings *settings, QObject *parent)
    : QObject(parent)
    , m_agents(agents)
    , m_registry(new AcpTeamRegistry(settings, this))
{
    if (!agents)
        return;
    agents->setMcpServersHook([this](const AcpSessionModel &model, bool remote, bool *questionForms) {
        return mcpServersFor(model, remote, questionForms);
    });
    agents->setBeforeCloseHook([this](const QString &sessionId, QWidget *parentWidget) {
        return beforeClose(sessionId, parentWidget);
    });
    connect(agents, &AcpAgentManager::sessionAttached, this, &AcpTeamManager::onSessionAttached);
    connect(agents, &AcpAgentManager::sessionClosing, this, &AcpTeamManager::onSessionClosing);
    connect(agents, &AcpAgentManager::sessionReplaced, this, &AcpTeamManager::onSessionReplaced);
    connect(agents, &AcpAgentManager::sessionConnectionReplaced, this, &AcpTeamManager::onConnectionReplaced);
}

AcpTeamManager::~AcpTeamManager()
{
    const QStringList sessions = m_bindings.keys();
    for (const QString &sessionId : sessions)
        unwire(sessionId);
    if (m_agents) {
        m_agents->setMcpServersHook({});
        m_agents->setBeforeCloseHook({});
    }
}

// ---------- Queries -----------------------------------------------------------

QString AcpTeamManager::startBlocker(const QString &teamId) const
{
    const AcpTeam::Definition team = m_registry->team(teamId);
    if (team.id.isEmpty())
        return tr("There is no such team.");
    AcpAgentRegistry *agents = m_agents ? m_agents->registry() : nullptr;
    if (!agents)
        return tr("AI agents are not available.");
    return AcpTeam::validate(team, [agents](const QString &id) { return agents->contains(id); });
}

QStringList AcpTeamManager::runIds() const
{
    return m_runs.keys();
}

const AcpTeamRouter *AcpTeamManager::router(const QString &runId) const
{
    const Run *run = runOf(runId);
    return run ? &run->router : nullptr;
}

QHash<QString, QString> AcpTeamManager::runSessions(const QString &runId) const
{
    const Run *run = runOf(runId);
    return run ? run->sessionOf : QHash<QString, QString>();
}

QString AcpTeamManager::runOfSession(const QString &sessionId) const
{
    return m_bindings.value(sessionId).runId;
}

QString AcpTeamManager::participantOf(const QString &sessionId) const
{
    return m_bindings.value(sessionId).participant;
}

bool AcpTeamManager::needsMembersDecision(const QString &sessionId) const
{
    const Binding b = m_bindings.value(sessionId);
    if (b.participant != kOrchestrator)
        return false;
    const Run *run = runOf(b.runId);
    if (!run || !m_agents)
        return false;
    for (auto it = run->sessionOf.cbegin(); it != run->sessionOf.cend(); ++it) {
        if (it.key() != kOrchestrator && m_agents->modelFor(it.value()))
            return true;
    }
    return false;
}

void AcpTeamManager::setMembersDecision(const QString &sessionId, bool closeMembers)
{
    m_membersDecision.insert(sessionId, closeMembers);
}

AcpTeamManager::Run *AcpTeamManager::runOf(const QString &runId) const
{
    const auto it = m_runs.constFind(runId);
    return it == m_runs.constEnd() ? nullptr : it->get();
}

// ---------- Start ---------------------------------------------------------------

AcpTeamManager::StartResult AcpTeamManager::startTeam(const QString &teamId, const QString &cwd,
                                                      remote::ExecutionContext *context, const QString &prompt)
{
    StartResult result;
    result.error = startBlocker(teamId);
    if (!result.error.isEmpty())
        return result;
    if (cwd.isEmpty()) {
        result.error = tr("A team runs in a folder: open a workspace first.");
        return result;
    }
    const AcpTeam::Definition team = m_registry->team(teamId);
    const QString runId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    const QJsonObject snapshot = AcpTeam::toJson(team);
    ensureRun(runId, snapshot);

    AcpAgentManager::OpenOptions options;
    options.sessionName = team.name;
    options.team = {runId, kOrchestrator, snapshot, false};
    AiAgentDock *dock = m_agents->openAgent(team.orchestratorAgentId, cwd, true, context, true, &options);
    Run *run = runOf(runId);
    const QString sessionId = run ? run->sessionOf.value(kOrchestrator) : QString();
    if (!dock || sessionId.isEmpty()) {
        m_runs.remove(runId);
        emit runsChanged();
        result.error = tr("The orchestrator's agent could not be started.");
        return result;
    }
    if (AcpSessionView *view = dock->viewFor(sessionId)) {
        AcpSessionView::SpawnSelection selection; // the mode: the user's default
        selection.model = team.orchestratorModel;
        selection.effort = team.orchestratorEffort;
        view->setSpawnSelection(selection);
    }
    result.runId = runId;
    result.orchestratorSession = sessionId;
    result.dock = dock;
    qCInfo(lcAcpTeam) << "started run" << runId << "of team" << team.name << "session" << sessionId;
    if (!prompt.trimmed().isEmpty()) {
        if (AcpSessionView *view = dock->viewFor(sessionId))
            result.error = view->sendFromComposer(prompt);
    }
    return result;
}

AcpTeamManager::Run *AcpTeamManager::ensureRun(const QString &runId, const QJsonObject &team)
{
    if (Run *run = runOf(runId))
        return run;
    auto run = std::make_shared<Run>(runId, AcpTeam::fromJson(team));
    Run *raw = run.get();
    m_runs.emplace(runId, std::move(run));
    emit runsChanged();
    return raw;
}

// ---------- Hooks the agent manager asks --------------------------------------

QJsonArray AcpTeamManager::mcpServersFor(const AcpSessionModel &model, bool remote, bool *questionForms) const
{
    const AcpSessionModel::TeamInfo &info = model.teamInfo();
    if (info.isEmpty())
        return {};
    const AcpTeam::Definition team = AcpTeam::fromJson(info.team);
    TeamMcp::Config config;
    config.self = info.participant;
    config.recipients = AcpTeam::participants(team);
    config.recipients.removeAll(info.participant);
    // Members never talk to the user: no question forms (GLOSSARY "Member").
    if (info.participant != kOrchestrator && questionForms)
        *questionForms = false;
    return QJsonArray{TeamMcp::serverEntry(config, remote)};
}

bool AcpTeamManager::beforeClose(const QString &sessionId, QWidget *parent)
{
    if (!needsMembersDecision(sessionId) || m_membersDecision.contains(sessionId))
        return true;
    const Run *run = runOf(m_bindings.value(sessionId).runId);
    QMessageBox box(parent);
    box.setIcon(QMessageBox::Question);
    box.setWindowTitle(tr("Close orchestrator"));
    box.setText(tr("Closing the orchestrator ends the team run of \"%1\".")
                    .arg(run ? run->router.team().name : QString()));
    box.setInformativeText(tr("Close its member sessions too, or keep them open as ordinary sessions?"));
    QPushButton *closeMembers = box.addButton(tr("Close members"), QMessageBox::DestructiveRole);
    QPushButton *keepMembers = box.addButton(tr("Keep members"), QMessageBox::AcceptRole);
    box.addButton(QMessageBox::Cancel);
    box.setDefaultButton(keepMembers);
    box.exec();
    if (box.clickedButton() == closeMembers) {
        m_membersDecision.insert(sessionId, true);
        return true;
    }
    if (box.clickedButton() == keepMembers) {
        m_membersDecision.insert(sessionId, false);
        return true;
    }
    return false;
}

// ---------- Session lifecycle -------------------------------------------------

void AcpTeamManager::onSessionAttached(const QString &sessionId)
{
    AcpSessionModel *model = m_agents ? m_agents->modelFor(sessionId) : nullptr;
    if (!model || model->teamInfo().isEmpty())
        return;
    const AcpSessionModel::TeamInfo info = model->teamInfo();
    Run *run = ensureRun(info.runId, info.team);
    if (!run->router.isParticipant(info.participant))
        return;
    const QString existing = run->sessionOf.value(info.participant);
    if (!existing.isEmpty() && existing != sessionId && m_agents->modelFor(existing))
        return; // the participant already has a session; this one stays out of the run
    bind(*run, info.participant, sessionId);
}

void AcpTeamManager::bind(Run &run, const QString &participant, const QString &sessionId)
{
    run.sessionOf.insert(participant, sessionId);
    run.started.insert(participant);
    m_bindings.insert(sessionId, {run.id, participant});
    // Calls already in the transcript (a restored session) were routed before.
    QSet<QString> &seen = m_routedCalls[sessionId];
    if (const AcpSessionModel *model = m_agents->modelFor(sessionId)) {
        const auto &calls = model->toolCalls();
        for (auto it = calls.cbegin(); it != calls.cend(); ++it) {
            if (AcpTeamWire::isSendMessageCall(it->name, it->title, it->rawInput))
                seen.insert(it.key());
        }
    }
    wire(sessionId);
    refreshExternalWork(run);
    if (run.router.hasDeliverable(participant))
        deliver(run, participant);
}

void AcpTeamManager::wire(const QString &sessionId)
{
    unwire(sessionId);
    const Binding b = m_bindings.value(sessionId);
    AcpConnection *conn = m_agents->connectionFor(sessionId);
    AcpSessionModel *model = m_agents->modelFor(sessionId);
    if (!conn || !model)
        return;
    QList<QMetaObject::Connection> &wires = m_wires[sessionId];
    auto withRun = [this, sessionId](auto fn) {
        return [this, sessionId, fn](auto &&...args) {
            const Binding bound = m_bindings.value(sessionId);
            if (Run *run = runOf(bound.runId))
                fn(*run, bound.participant, args...);
        };
    };
    wires << connect(model, &AcpSessionModel::toolCallAddedOrUpdated, this,
                     [this, sessionId](const QString &toolCallId) { onToolCall(sessionId, toolCallId); });
    wires << connect(model, &AcpSessionModel::isProcessingChanged, this,
                     withRun([this](Run &run, const QString &, bool) { refreshExternalWork(run); }));
    wires << connect(conn, &AcpConnection::promptStarted, this,
                     withRun([](Run &run, const QString &participant) { run.turnError.remove(participant); }));
    wires << connect(conn, &AcpConnection::requestFailed, this,
                     withRun([](Run &run, const QString &participant, const QString &message) {
                         run.turnError.insert(participant, message);
                     }));
    wires << connect(conn, &AcpConnection::promptEnded, this, [this, sessionId]() { onTurnEnded(sessionId); });
    wires << connect(conn, &AcpConnection::backgroundIdle, this,
                     withRun([this, conn](Run &run, const QString &participant) {
                         if (run.endWaitsForWork.contains(participant) && !conn->hasOwnBackgroundWork())
                             finishTurn(run, participant);
                     }));
    wires << connect(conn, &AcpConnection::agentExited, this, [this, sessionId]() { onAgentExited(sessionId); });
    wires << connect(conn, &AcpConnection::resumeFailed, this,
                     withRun([this](Run &run, const QString &participant, const QString &reason) {
                         run.turnError.insert(participant, reason);
                         if (run.router.inTurn(participant))
                             finishTurn(run, participant);
                     }));
    wires << connect(conn, &AcpConnection::permissionRequested, this,
                     [this, sessionId](const AcpProtocol::AcpPermissionRequest &req) {
                         onPermissionRequested(sessionId, req.title);
                     });

    QPointer<AcpTeamManager> guard(this);
    const QString runId = b.runId;
    const QString participant = b.participant;
    if (participant == kOrchestrator) {
        // The orchestrator is working while its members are (ADR 0008).
        conn->setExternalWorkProbe([guard, runId]() {
            const Run *run = guard ? guard->runOf(runId) : nullptr;
            return run && run->externalWork;
        });
    }
    AiAgentDock *dock = m_agents->dockOf(sessionId);
    AcpSessionView *view = dock ? dock->viewFor(sessionId) : nullptr;
    if (!view)
        return;
    view->setIdlePromptSupplier([guard, runId, participant, sessionId]() -> std::optional<AcpSessionView::IdlePrompt> {
        Run *run = guard ? guard->runOf(runId) : nullptr;
        if (!run || run->sessionOf.value(participant) != sessionId)
            return std::nullopt;
        // An exited agent would lose the prompt; deliver() restarts it first.
        if (AiAgentDock *d = guard->m_agents ? guard->m_agents->dockOf(sessionId) : nullptr;
            d && d->hasAgentExited(sessionId)) {
            return std::nullopt;
        }
        std::optional<AcpTeamRouter::Delivery> delivery = run->router.takeDelivery(participant);
        if (!delivery)
            return std::nullopt;
        guard->refreshExternalWork(*run);
        return AcpSessionView::IdlePrompt{delivery->display, QString::fromLatin1(AcpTeamWire::kMarker),
                                          delivery->wire};
    });
    view->setWireDecorator([guard, runId, participant](const QString &wireText, const QString &marker) {
        if (!guard)
            return wireText;
        // Team messages already say who wrote what: only other prompts get the mention note.
        const QString wire = marker.isEmpty() ? guard->wireWithMentions(runId, participant, wireText) : wireText;
        return guard->wireWithBriefing(runId, participant, wire);
    });
    wires << connect(view, &AcpSessionView::promptDispatched, this,
                     withRun([](Run &run, const QString &, const QString &marker, bool fromGoalAgent) {
                         // The user typed in a session of the run: the loop count restarts.
                         if (marker.isEmpty() && !fromGoalAgent)
                             run.router.noteUserPrompt();
                     }));
}

void AcpTeamManager::unwire(const QString &sessionId)
{
    const QList<QMetaObject::Connection> wires = m_wires.take(sessionId);
    for (const QMetaObject::Connection &c : wires)
        disconnect(c);
    if (!m_agents)
        return;
    if (AcpConnection *conn = m_agents->connectionFor(sessionId))
        conn->setExternalWorkProbe({});
    AiAgentDock *dock = m_agents->dockOf(sessionId);
    if (AcpSessionView *view = dock ? dock->viewFor(sessionId) : nullptr) {
        view->setIdlePromptSupplier({});
        view->setWireDecorator({});
    }
}

void AcpTeamManager::unbind(const QString &sessionId)
{
    unwire(sessionId);
    m_bindings.remove(sessionId);
    m_routedCalls.remove(sessionId);
}

void AcpTeamManager::onSessionClosing(const QString &sessionId)
{
    const bool decided = m_membersDecision.contains(sessionId);
    const bool closeMembers = m_membersDecision.take(sessionId);
    if (!m_bindings.contains(sessionId))
        return;
    const Binding b = m_bindings.value(sessionId);
    if (b.participant == kOrchestrator) {
        // Unasked (a panel closed with all its sessions): members go too.
        endRun(b.runId, decided ? closeMembers : true);
        return;
    }
    const std::shared_ptr<Run> run = m_runs.value(b.runId);
    if (!run)
        return;
    if (run->sessionOf.value(b.participant) == sessionId)
        run->sessionOf.remove(b.participant);
    run->endWaitsForWork.remove(b.participant);
    unbind(sessionId);
    apply(*run, run->router.sessionGone(b.participant, nowMs()));
}

void AcpTeamManager::onSessionReplaced(const QString &oldSessionId, const QString &newSessionId)
{
    Q_UNUSED(newSessionId); // sessionAttached binds it
    if (!m_bindings.contains(oldSessionId))
        return;
    const Binding b = m_bindings.value(oldSessionId);
    const std::shared_ptr<Run> run = m_runs.value(b.runId);
    unbind(oldSessionId);
    if (!run)
        return;
    if (run->sessionOf.value(b.participant) == oldSessionId)
        run->sessionOf.remove(b.participant);
    run->endWaitsForWork.remove(b.participant);
    apply(*run, run->router.sessionGone(b.participant, nowMs()));
}

void AcpTeamManager::onConnectionReplaced(const QString &sessionId)
{
    if (m_bindings.contains(sessionId))
        wire(sessionId);
}

void AcpTeamManager::endRun(const QString &runId, bool closeMembers)
{
    const std::shared_ptr<Run> run = m_runs.take(runId);
    if (!run)
        return;
    qCInfo(lcAcpTeam) << "run" << runId << "ended; members" << (closeMembers ? "closed" : "kept");
    const QHash<QString, QString> sessions = run->sessionOf;
    for (auto it = sessions.cbegin(); it != sessions.cend(); ++it)
        unbind(it.value());
    for (auto it = sessions.cbegin(); it != sessions.cend(); ++it) {
        if (it.key() == kOrchestrator)
            continue;
        if (closeMembers) {
            m_agents->closeSession(it.value());
        } else if (AcpSessionModel *model = m_agents->modelFor(it.value())) {
            model->setTeamInfo({}); // an ordinary session from now on
            // Its team server stays attached until the agent restarts: tell the
            // agent once, on its next prompt, that send_message reaches nobody.
            AiAgentDock *dock = m_agents->dockOf(it.value());
            if (AcpSessionView *view = dock ? dock->viewFor(it.value()) : nullptr) {
                auto told = std::make_shared<bool>(false);
                view->setWireDecorator([told](const QString &wireText, const QString &) {
                    if (std::exchange(*told, true))
                        return wireText;
                    return wireText
                         + QStringLiteral("\n\n[NotepadAI note, not part of the request] The team run has ended: "
                                          "send_message no longer reaches anyone.");
                });
            }
        }
    }
    if (AcpConnection *orchestrator = m_agents->connectionFor(sessions.value(kOrchestrator)))
        orchestrator->notifyExternalWorkChanged();
    emit runsChanged();
}

// ---------- Messages -------------------------------------------------------------

void AcpTeamManager::onToolCall(const QString &sessionId, const QString &toolCallId)
{
    const Binding b = m_bindings.value(sessionId);
    const std::shared_ptr<Run> run = m_runs.value(b.runId);
    AcpSessionModel *model = m_agents ? m_agents->modelFor(sessionId) : nullptr;
    if (!run || !model)
        return;
    const auto it = model->toolCalls().constFind(toolCallId);
    if (it == model->toolCalls().constEnd() || it->status != QLatin1String("completed")
        || isGoalJudgeToolId(it->id) || !AcpTeamWire::isSendMessageCall(it->name, it->title, it->rawInput)) {
        return;
    }
    QSet<QString> &seen = m_routedCalls[sessionId];
    if (seen.contains(toolCallId))
        return;
    seen.insert(toolCallId);
    const QJsonObject args = AcpTeamWire::arguments(it->rawInput, it->rawOutput);
    const AcpTeamRouter::Outcome outcome =
        run->router.send(b.participant, AcpTeamWire::recipient(args), AcpTeamWire::body(args), nowMs());
    if (!outcome.error.isEmpty()) {
        qCInfo(lcAcpTeam) << "not routed:" << b.participant << outcome.error;
        return;
    }
    apply(*run, outcome);
}

void AcpTeamManager::apply(Run &run, const AcpTeamRouter::Outcome &outcome)
{
    // Delivering may restart or open sessions, which re-enters this manager:
    // keep the run alive and work on a copy of the wake list.
    const std::shared_ptr<Run> keep = m_runs.value(run.id);
    publish(run);
    const QStringList wake = outcome.wake;
    for (const QString &participant : wake) {
        if (!m_runs.contains(run.id))
            return;
        deliver(run, participant);
    }
    refreshExternalWork(run);
}

void AcpTeamManager::deliver(Run &run, const QString &participant)
{
    const QString sessionId = run.sessionOf.value(participant);
    if (sessionId.isEmpty() || !m_agents->modelFor(sessionId)) {
        spawn(run, participant);
        return;
    }
    AiAgentDock *dock = m_agents->dockOf(sessionId);
    if (dock && dock->hasAgentExited(sessionId)) {
        // The user's own session restarts only when they click Restart; its
        // its messages wait and go out once the restarted session binds.
        if (participant == kOrchestrator)
            return;
        const QStringList senders = run.router.pendingSenders(participant);
        for (const QString &sender : senders) {
            run.router.addNote(sender,
                               QStringLiteral("`%1`'s agent had exited; a new session started, without its "
                                              "earlier conversation.")
                                   .arg(participant),
                               nowMs());
        }
        m_agents->restartSession(sessionId); // sessionReplaced + sessionAttached rebind it
        return;
    }
    if (AcpSessionView *view = dock ? dock->viewFor(sessionId) : nullptr)
        view->offerIdlePrompt();
}

void AcpTeamManager::spawn(Run &run, const QString &participant)
{
    if (participant == kOrchestrator)
        return; // the run ends with its orchestrator
    const QString orchestratorSession = run.sessionOf.value(kOrchestrator);
    AcpConnection *orchestrator = m_agents->connectionFor(orchestratorSession);
    if (!orchestrator)
        return;
    auto fail = [this, &run, &participant](const QString &reason) {
        if (run.router.takeDelivery(participant))
            apply(run, run.router.turnEnded(participant, AcpTeamRouter::TurnEnd::Failed, reason, nowMs()));
    };
    const QString agentId = AcpTeam::agentIdOf(run.router.team(), participant);
    if (!m_agents->registry() || !m_agents->registry()->contains(agentId)) {
        fail(QStringLiteral("Its agent no longer exists."));
        return;
    }
    if (run.started.contains(participant)) {
        const QStringList senders = run.router.pendingSenders(participant);
        for (const QString &sender : senders) {
            run.router.addNote(sender,
                               QStringLiteral("`%1`'s session had been closed; a new one started, without its "
                                              "earlier conversation.")
                                   .arg(participant),
                               nowMs());
        }
    }
    QString cwd = orchestrator->workingDirectory();
    if (cwd.isEmpty()) {
        if (AiAgentDock *dock = m_agents->dockOf(orchestratorSession))
            cwd = dock->workingDirectory();
    }
    AcpAgentManager::OpenOptions options;
    options.sessionName = participant;
    options.team = {run.id, participant, AcpTeam::toJson(run.router.team()), false};
    qCInfo(lcAcpTeam) << "run" << run.id << "opens" << participant;
    AiAgentDock *dock = m_agents->openAgent(agentId, cwd, false, orchestrator->executionContext(),
                                            /*raiseNewSession=*/false, &options);
    if (!dock) {
        fail(QStringLiteral("Its agent could not be started."));
        return;
    }
    // The member starts on the team's model / effort and on the permission
    // mode the orchestrator is in now.
    AcpSessionView::SpawnSelection selection;
    selection.model = AcpTeam::modelOf(run.router.team(), participant);
    selection.effort = AcpTeam::effortOf(run.router.team(), participant);
    if (const AcpSessionModel *lead = m_agents->modelFor(orchestratorSession)) {
        selection.mode = lead->currentModeId();
        for (const AcpProtocol::AcpModeInfo &mode : lead->availableModes()) {
            if (mode.id == selection.mode) {
                selection.modeName = mode.name;
                break;
            }
        }
    }
    if (AcpSessionView *view = dock->viewFor(run.sessionOf.value(participant)))
        view->setSpawnSelection(selection);
    if (!dock->parentWidget())
        emit dockOpened(dock);
}

void AcpTeamManager::onTurnEnded(const QString &sessionId)
{
    const Binding b = m_bindings.value(sessionId);
    const std::shared_ptr<Run> run = m_runs.value(b.runId);
    if (!run)
        return;
    if (!run->router.inTurn(b.participant)) {
        refreshExternalWork(*run);
        return;
    }
    // Background work the turn started reports back in a wake-up turn: its
    // reply is the one the senders are owed.
    AcpConnection *conn = m_agents->connectionFor(sessionId);
    if (conn && !conn->turnCancelled() && !conn->processFinished() && conn->hasOwnBackgroundWork()) {
        run->endWaitsForWork.insert(b.participant);
        refreshExternalWork(*run);
        return;
    }
    finishTurn(*run, b.participant);
}

void AcpTeamManager::finishTurn(Run &run, const QString &participant)
{
    const QString sessionId = run.sessionOf.value(participant);
    AcpConnection *conn = m_agents->connectionFor(sessionId);
    AcpTeamRouter::TurnEnd end = AcpTeamRouter::TurnEnd::Completed;
    QString reply;
    if (!conn || conn->processFinished()) {
        end = AcpTeamRouter::TurnEnd::Exited; // agentExited follows promptEnded
        reply = lastReply(m_agents->modelFor(sessionId));
    } else if (conn->turnCancelled()) {
        end = AcpTeamRouter::TurnEnd::Cancelled;
    } else if (run.turnError.contains(participant)) {
        end = AcpTeamRouter::TurnEnd::Failed;
        reply = run.turnError.value(participant);
    } else {
        reply = lastReply(m_agents->modelFor(sessionId));
    }
    run.endWaitsForWork.remove(participant);
    run.turnError.remove(participant);
    apply(run, run.router.turnEnded(participant, end, reply, nowMs()));
    if (m_runs.contains(run.id) && run.router.hasDeliverable(participant))
        deliver(run, participant);
}

void AcpTeamManager::onAgentExited(const QString &sessionId)
{
    const Binding b = m_bindings.value(sessionId);
    const std::shared_ptr<Run> run = m_runs.value(b.runId);
    if (!run)
        return;
    run->endWaitsForWork.remove(b.participant);
    apply(*run, run->router.sessionGone(b.participant, nowMs()));
    // Messages already waiting start it again (deliver restarts an exited agent).
    if (m_runs.contains(run->id) && run->router.hasDeliverable(b.participant))
        deliver(*run, b.participant);
}

void AcpTeamManager::onPermissionRequested(const QString &sessionId, const QString &title)
{
    const Binding b = m_bindings.value(sessionId);
    const Run *run = runOf(b.runId);
    if (!run || b.participant == kOrchestrator)
        return;
    AcpSessionModel *orchestrator = m_agents->modelFor(run->sessionOf.value(kOrchestrator));
    if (!orchestrator)
        return;
    orchestrator->appendSystemMessage(
        title.isEmpty() ? tr("%1 is waiting for permission").arg(b.participant)
                        : tr("%1 is waiting for permission: %2").arg(b.participant, title),
        QLatin1String(kMarkerTeamPermission));
}

void AcpTeamManager::publish(Run &run)
{
    const QVector<AcpTeamRouter::Message> &log = run.router.log();
    qsizetype first = log.size();
    while (first > 0 && log.at(first - 1).serial > run.publishedSerial)
        --first;
    if (first == log.size())
        return;
    const bool wanted = control::events::wanted();
    for (qsizetype i = first; i < log.size(); ++i) {
        const AcpTeamRouter::Message &m = log.at(i);
        emit messageLogged(run.id, m);
        if (wanted)
            control::events::publish(QStringLiteral("team.message"), messageJson(m, run.id));
    }
    run.publishedSerial = log.constLast().serial;
}

bool AcpTeamManager::membersWorking(const Run &run) const
{
    if (!run.endWaitsForWork.isEmpty())
        return true;
    for (const QString &participant : run.router.participants()) {
        if (run.router.hasDeliverable(participant) || run.router.inTurn(participant))
            return true;
        if (participant == kOrchestrator)
            continue;
        const AcpSessionModel *model = m_agents->modelFor(run.sessionOf.value(participant));
        if (model && model->isProcessing())
            return true;
    }
    return false;
}

void AcpTeamManager::refreshExternalWork(Run &run)
{
    if (!m_agents)
        return;
    const bool work = membersWorking(run);
    if (work == run.externalWork)
        return;
    run.externalWork = work;
    if (AcpConnection *orchestrator = m_agents->connectionFor(run.sessionOf.value(kOrchestrator)))
        orchestrator->notifyExternalWorkChanged();
}

QString AcpTeamManager::wireWithBriefing(const QString &runId, const QString &participant, const QString &wire)
{
    const Run *run = runOf(runId);
    AcpSessionModel *model = run && m_agents ? m_agents->modelFor(run->sessionOf.value(participant)) : nullptr;
    if (!model || model->teamInfo().isEmpty() || model->teamInfo().briefed)
        return wire;
    model->setTeamBriefed();
    const QString briefing = run->router.preamble(participant);
    // A slash command must stay first or the agent stops expanding it.
    if (wire.startsWith(QLatin1Char('/')))
        return wire + QStringLiteral("\n\n") + briefing;
    return briefing + QStringLiteral("\n\n") + wire;
}

QString AcpTeamManager::wireWithMentions(const QString &runId, const QString &participant, const QString &wire) const
{
    const Run *run = runOf(runId);
    if (!run)
        return wire;
    QStringList others = run->router.participants();
    others.removeAll(participant);
    const QString note = AcpTeam::mentionNote(ComposerMention::mentioned(wire, others));
    return note.isEmpty() ? wire : wire + QStringLiteral("\n\n") + note;
}

QJsonObject AcpTeamManager::messageJson(const AcpTeamRouter::Message &m, const QString &runId)
{
    QJsonObject o{{QStringLiteral("serial"), m.serial},
                  {QStringLiteral("at"), m.atMs},
                  {QStringLiteral("from"), m.from},
                  {QStringLiteral("to"), m.to},
                  {QStringLiteral("body"), m.body}};
    if (!runId.isEmpty())
        o.insert(QStringLiteral("run"), runId);
    if (m.autoReply)
        o.insert(QStringLiteral("autoReply"), true);
    if (m.notice)
        o.insert(QStringLiteral("notice"), true);
    return o;
}
