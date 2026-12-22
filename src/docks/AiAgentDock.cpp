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

#include "AiAgentDock.h"

#include "AcpAgentIcons.h"
#include "AcpAgentManager.h"
#include "AcpAgentRegistry.h"
#include "AcpConnection.h"
#include "AcpSessionModel.h"
#include "AcpTeam.h"
#include "AiDockGroup.h"
#include "ApplicationSettings.h"
#include "GoalActionParser.h"
#include "GoalAgent.h"
#include "ProjectGoalPresets.h"
#include "dialogs/GoalDraftDialog.h"
#include "dialogs/SendWithGoalDialog.h"
#include "widgets/AcpSessionView.h"
#include "widgets/AiDockSessionStrip.h"
#include "widgets/AiDockTitleBar.h"
#include "remote/ExecutionContext.h"

#include <QCloseEvent>
#include <QCoreApplication>
#include <QHBoxLayout>
#include <QIcon>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QPainter>
#include <QPixmap>
#include <QPointer>
#include <QPushButton>
#include <QSignalBlocker>
#include <QStackedWidget>
#include <QTabBar>
#include <QTimer>
#include <QVariant>
#include <QVBoxLayout>
#include <Qt>

#include <algorithm>

namespace {

QString lastUserPreviewFor(const AcpSessionModel *model)
{
    if (!model)
        return {};
    const auto &msgs = model->messages();
    for (int i = msgs.size() - 1; i >= 0; --i) {
        const AcpMessage &msg = msgs.at(i);
        if (msg.role != QLatin1String("user") || msg.fromGoalAgent)
            continue;
        QString text;
        for (const auto &block : msg.content) {
            if (block.kind == AcpProtocol::AcpContentBlock::Kind::Text)
                text += block.text;
        }
        return aiDockSessionTooltipPreview(text);
    }
    return {};
}

} // namespace

AiAgentDock::AiAgentDock(QString sessionId,
                         QString agentName,
                         QString workingDirectory,
                         AcpSessionModel *model,
                         AcpConnection *connection,
                         AcpAgentRegistry *registry,
                         AcpAgentManager *agentManager,
                         ApplicationSettings *appSettings,
                         QWidget *parent)
    : QDockWidget(parent)
    , m_workingDirectory(std::move(workingDirectory))
    , m_registry(registry)
    , m_agentManager(agentManager)
    , m_appSettings(appSettings)
{
    setAttribute(Qt::WA_DeleteOnClose, true);
    setObjectName(aiDockObjectName(aiDockGroupKey(m_workingDirectory, QString())));
    // Spec ("Default dock area"): dock is unrestricted — user may move it to
    // any side. defaultArea() is only consulted on first attach.
    setAllowedAreas(Qt::AllDockWidgetAreas);

    buildUi();
    // The agent button lives in the title bar, not on the tab (which only
    // has room for the project name and session numbers).
    m_titleBar = new AiDockTitleBar(this);
    setTitleBarWidget(m_titleBar);
    connect(m_titleBar, &AiDockTitleBar::agentMenuRequested, this, &AiAgentDock::onAgentMenuRequested);
    connect(m_titleBar, &AiDockTitleBar::reloadRequested, this, [this]() {
        if (const Slot *slot = currentSlot())
            requestReload({slot->sessionId});
    });
    addSlot(std::move(sessionId), std::move(agentName), model, connection, true);

    connect(this, &QDockWidget::topLevelChanged, this, [this](bool) {
        scheduleStripReinstall();
    });
    connect(this, &QDockWidget::dockLocationChanged, this, [this](Qt::DockWidgetArea) {
        scheduleStripReinstall();
    });
    connect(this, &QDockWidget::visibilityChanged, this, [this](bool visible) {
        m_onScreen = visible;
        // Hidden docks must reinstall too: tabify rebuilds the area bar and
        // the inactive project's [1][2] live on that bar, not on this widget.
        scheduleStripReinstall();
        // Whether the open session's red dot shows depends on being on screen.
        pushStripSnapshots();
        refreshActivityIcon();
    });
}

void AiAgentDock::buildUi()
{
    auto *container = new QWidget(this);
    auto *layout = new QVBoxLayout(container);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);

    m_header = new QWidget(container);
    m_headerLayout = new QHBoxLayout(m_header);
    constexpr int kHeaderOuterPaddingPx = 8;
    constexpr int kHeaderVerticalPaddingPx = 4;
    m_headerLayout->setContentsMargins(kHeaderOuterPaddingPx,
                                       kHeaderVerticalPaddingPx,
                                       kHeaderOuterPaddingPx,
                                       kHeaderVerticalPaddingPx);
    m_headerLayout->setSpacing(AiDockSessionStrip::kSpacingPx);
    m_header->setObjectName(QStringLiteral("nn_aiSessionStripHeader"));
    m_header->hide();

    // A team run on screen: one tab per participant (refreshTeamTabs).
    m_teamTabs = new QTabBar(container);
    m_teamTabs->setObjectName(QStringLiteral("nn_aiTeamTabs"));
    m_teamTabs->setDocumentMode(true);
    m_teamTabs->setDrawBase(true);
    m_teamTabs->setExpanding(false);
    m_teamTabs->setMovable(false);
    m_teamTabs->setUsesScrollButtons(true);
    m_teamTabs->setElideMode(Qt::ElideRight);
    m_teamTabs->hide();
    connect(m_teamTabs, &QTabBar::currentChanged, this, &AiAgentDock::onTeamTabChosen);
    // Right-click a participant's tab: Reload, Switch Agent, and for a member
    // New Chat (AcpTeamManager::newChat). Not on a member with no session (it
    // starts new anyway).
    m_teamTabs->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_teamTabs, &QWidget::customContextMenuRequested, this, [this](const QPoint &pos) {
        const int tab = m_teamTabs->tabAt(pos);
        if (tab < 0 || tab >= m_teamTabSlots.size() || tab >= m_teamTabParticipants.size())
            return;
        const bool member = m_teamTabParticipants.at(tab) != QLatin1String(AcpTeam::kOrchestrator);
        // By id, taken before the menu's nested loop can reorder or close sessions.
        const QString id = sessionIdAt(m_teamTabSlots.at(tab));
        const Slot *slot = slotById(id);
        if (!slot || !m_agentManager)
            return;
        auto *menu = new QMenu(this);
        menu->setAttribute(Qt::WA_DeleteOnClose);
        menu->setToolTipsVisible(true);
        QAction *reload = menu->addAction(acpReloadIcon(palette()), tr("Reload Agent"));
        reload->setEnabled(slot->switchingTo.isEmpty());
        connect(reload, &QAction::triggered, this, [this, id]() { requestReload({id}); });
        addSwitchActions(menu->addMenu(tr("Switch Agent")), *slot);
        if (!member) {
            menu->popup(m_teamTabs->mapToGlobal(pos));
            return;
        }
        menu->addSeparator();
        QAction *newChat = menu->addAction(tr("New Chat"));
        newChat->setToolTip(tr("Close this member's conversation and start it over without its earlier "
                               "context (after its current turn)"));
        connect(newChat, &QAction::triggered, this, [this, id]() {
            // Queued past the menu's close: the reset closes this session's slot.
            QMetaObject::invokeMethod(
                this,
                [agents = QPointer<AcpAgentManager>(m_agentManager), id]() {
                    if (agents)
                        agents->teamNewChat(id);
                },
                Qt::QueuedConnection);
        });
        menu->popup(m_teamTabs->mapToGlobal(pos));
    });

    m_pages = new QStackedWidget(container);
    m_stack = new QStackedWidget(m_pages);
    m_pages->addWidget(m_stack);

    // QDockAreaLayoutInfo::updateTabBar returns false when count() <= 1, so
    // Qt never shows a dock-area tab bar for a lone ACP dock. This South bar
    // is the singleton stand-in; hidden again once a real area bar exists.
    m_localTabBar = new QTabBar(container);
    m_localTabBar->setObjectName(QStringLiteral("nn_aiLocalTabBar"));
    m_localTabBar->setDrawBase(true);
    m_localTabBar->setElideMode(Qt::ElideRight);
    m_localTabBar->setExpanding(false);
    m_localTabBar->setMovable(false);
    m_localTabBar->setShape(QTabBar::RoundedSouth);
    m_localTabBar->hide();
    connect(m_localTabBar, &QTabBar::tabBarClicked, this, [this](int) { focusCurrentComposer(); });

    layout->addWidget(m_teamTabs);
    layout->addWidget(m_header);
    layout->addWidget(m_pages, 1);
    layout->addWidget(m_localTabBar);
    setWidget(container);
}

void AiAgentDock::addSlot(QString sessionId,
                          QString agentName,
                          AcpSessionModel *model,
                          AcpConnection *connection,
                          bool makeCurrent)
{
    Slot slot;
    slot.sessionId = std::move(sessionId);
    m_newestSessionId = slot.sessionId;
    slot.agentName = std::move(agentName);
    slot.model = model;
    slot.connection = connection;
    slot.view = new AcpSessionView(model, connection, m_registry, m_stack);
    m_stack->addWidget(slot.view);
    wireSlotSignals(slot);
    m_slots.append(std::move(slot));

    const int index = m_slots.size() - 1;
    if (makeCurrent) {
        switchTo(index);
    } else {
        m_slots[index].hasActivity = true;
        refreshActivityIcon();
        pushStripSnapshots();
    }
    refreshTitle();
    refreshProjectTooltip();
    scheduleStripReinstall();
    emit slotsChanged();
}

void AiAgentDock::wireSlotSignals(Slot &slot)
{
    if (slot.model) {
        connect(slot.model, &AcpSessionModel::metadataChanged,
                this, &AiAgentDock::onMetadataChanged);
        connect(slot.model, &AcpSessionModel::isProcessingChanged,
                this, &AiAgentDock::onProcessingChanged);
        // The strip shows the agent's title where the user gave no name.
        connect(slot.model, &AcpSessionModel::agentTitleChanged,
                this, &AiAgentDock::onMetadataChanged);
        // User prompts only — assistant messageAppended is the first chunk of
        // a turn, not a last-user change. Never connect messageChunkAppended.
        connect(slot.model, &AcpSessionModel::messageAppended,
                this, &AiAgentDock::onMessageAppended);
    }
    if (slot.connection) {
        connect(slot.connection, &AcpConnection::agentExited,
                this, &AiAgentDock::onAgentExited);
        connect(slot.connection, &AcpConnection::promptEnded,
                this, &AiAgentDock::onNativeGoalPromptEnded,
                Qt::UniqueConnection);
        connect(slot.connection, &AcpConnection::backgroundIdle,
                this, &AiAgentDock::onNativeGoalBackgroundIdle,
                Qt::UniqueConnection);
        // Background tasks and Monitor watches keep the session number's working fill.
        connect(slot.connection, &AcpConnection::backgroundIdle,
                this, &AiAgentDock::onWorkChanged, Qt::UniqueConnection);
        connect(slot.connection, &AcpConnection::scheduledJobsChanged,
                this, &AiAgentDock::onWorkChanged, Qt::UniqueConnection);
        connect(slot.connection, &AcpConnection::asyncTasksChanged,
                this, &AiAgentDock::onWorkChanged, Qt::UniqueConnection);
        // A team run's orchestrator works while its members do.
        connect(slot.connection, &AcpConnection::externalWorkChanged,
                this, &AiAgentDock::onWorkChanged, Qt::UniqueConnection);
    }
    if (slot.view) {
        connect(slot.view, &AcpSessionView::waitingChanged,
                this, &AiAgentDock::onWorkChanged, Qt::UniqueConnection);
        connect(slot.view, &AcpSessionView::overdueCommandChanged,
                this, &AiAgentDock::onWorkChanged, Qt::UniqueConnection);
    }
    if (slot.view) {
        connect(slot.view, &AcpSessionView::retryRequested,
                this, &AiAgentDock::onRetryFromView,
                Qt::UniqueConnection);
        connect(slot.view, &AcpSessionView::restartSessionRequested,
                this, &AiAgentDock::onRestartFromView,
                Qt::UniqueConnection);
        connect(slot.view, &AcpSessionView::restartAfterFailureRequested,
                this, &AiAgentDock::onRestartAfterFailure,
                Qt::UniqueConnection);
        connect(slot.view, &AcpSessionView::reloadRequested,
                this, &AiAgentDock::onReloadFromView,
                Qt::UniqueConnection);
        connect(slot.view, &AcpSessionView::sendWithGoalRequested,
                this, &AiAgentDock::sendWithGoal,
                Qt::UniqueConnection);
        connect(slot.view, &AcpSessionView::generatePromptWithGoalRequested,
                this, &AiAgentDock::generatePromptWithGoal,
                Qt::UniqueConnection);
        // NOTE: both of these MUST target a member-function slot, not a lambda.
        // Qt::UniqueConnection silently refuses functor/lambda slots
        // (QObject::connectImpl returns an empty Connection for them), so a
        // lambda here would never actually be wired up and the goal would keep
        // running. Route the goal-row Stop button and the composer Cancel
        // button into the same member slot.
        connect(slot.view, &AcpSessionView::goalStopRequested,
                this, &AiAgentDock::stopGoalAgentIfActive,
                Qt::UniqueConnection);
        connect(slot.view, &AcpSessionView::cancelRequested,
                this, &AiAgentDock::stopGoalAgentIfActive,
                Qt::UniqueConnection);
        connect(slot.view, &AcpSessionView::deferredGoalDispatched,
                this, &AiAgentDock::onDeferredGoalDispatched,
                Qt::UniqueConnection);
        connect(slot.view, &AcpSessionView::deferredGoalRemoved,
                this, &AiAgentDock::onDeferredGoalRemoved,
                Qt::UniqueConnection);
        connect(slot.view, &AcpSessionView::promptQueueChanged,
                this, &AiAgentDock::onPromptQueueChanged,
                Qt::UniqueConnection);
        connect(slot.view, &AcpSessionView::inputFocused,
                this, &AiAgentDock::inputFocused,
                Qt::UniqueConnection);
    }
}

void AiAgentDock::unwireSlot(Slot &slot)
{
    if (slot.model)
        disconnect(slot.model, nullptr, this, nullptr);
    if (slot.connection)
        disconnect(slot.connection, nullptr, this, nullptr);
    if (slot.view)
        disconnect(slot.view, nullptr, this, nullptr);
}

void AiAgentDock::destroySlotGoal(Slot &slot)
{
    // GoalAgent must die before its view: QWidget child order would otherwise
    // free the view first, then GoalAgent::~ emits statusChanged into UAF.
    if (slot.goal) {
        disconnect(slot.goal, nullptr, this, nullptr);
        delete slot.goal;
        slot.goal = nullptr;
    }
}

void AiAgentDock::stopGoalAgentIfActive()
{
    Slot *slot = slotForView(qobject_cast<AcpSessionView *>(sender()));
    if (!slot)
        slot = currentSlot();
    if (slot)
        slot->nativeAutoCompact = false;
    if (slot && slot->goal && slot->goal->status() == GoalAgent::Active)
        slot->goal->stop();
}

void AiAgentDock::onNativeGoalPromptEnded()
{
    maybeSendNativeAutoCompact(slotForConnection(sender()));
}

void AiAgentDock::onNativeGoalBackgroundIdle()
{
    maybeSendNativeAutoCompact(slotForConnection(sender()));
}

void AiAgentDock::onDeferredGoalDispatched()
{
    Slot *slot = slotForView(qobject_cast<AcpSessionView *>(sender()));
    if (slot && slot->goal)
        slot->goal->noteDeferredGoalDispatched();
}

void AiAgentDock::onDeferredGoalRemoved()
{
    Slot *slot = slotForView(qobject_cast<AcpSessionView *>(sender()));
    if (slot && slot->goal)
        slot->goal->noteDeferredGoalDropped();
}

void AiAgentDock::onPromptQueueChanged()
{
    maybeSendNativeAutoCompact(slotForView(qobject_cast<AcpSessionView *>(sender())));
}

void AiAgentDock::maybeSendNativeAutoCompact(Slot *slot)
{
    if (!slot || !slot->nativeAutoCompact || !slot->connection)
        return;
    if (slot->model && slot->model->isProcessing())
        return;
    // Never compact under a running background task or before the wake-up
    // turn that reads its result; backgroundIdle re-drives this.
    if (slot->connection->hasPendingBackgroundWork())
        return;
    if (slot->view && slot->view->queuedPromptCount() > 0)
        return;
    slot->nativeAutoCompact = false;
    GoalAgent::sendAutoCompactTo(slot->connection, slot->model);
}

void AiAgentDock::stopGoalForSession(const QString &sessionId)
{
    Slot *slot = slotById(sessionId);
    if (slot && slot->goal && slot->goal->status() == GoalAgent::Active)
        slot->goal->stop();
}

void AiAgentDock::generatePromptWithGoal()
{
    Slot *slot = slotForView(qobject_cast<AcpSessionView *>(sender()));
    if (!slot)
        slot = currentSlot();
    if (!slot || !slot->view)
        return;

    const QString id = slot->sessionId;
    GoalDraftDialog dlg(m_agentManager,
                        m_registry,
                        m_appSettings,
                        slot->model,
                        slot->connection ? slot->connection->workingDirectory() : m_workingDirectory,
                        slot->connection ? slot->connection->executionContext() : nullptr,
                        this);
    if (dlg.exec() != QDialog::Accepted)
        return;

    const QString generated = dlg.generatedText().trimmed();
    if (generated.isEmpty())
        return;
    slot = slotById(id);
    if (!slot || !slot->view)
        return;
    slot->view->insertTextToInput(generated);
}

void AiAgentDock::onAgentExited(int exitCode, QProcess::ExitStatus status)
{
    Q_UNUSED(status);
    Slot *slot = slotForConnection(sender());
    if (!slot)
        return;
    slot->agentExited = true;
    slot->exitCode = exitCode;
    // A reload stopped it: the new agent is on its way.
    if (slot->view && slot->switchingTo.isEmpty())
        slot->view->showAgentExited(exitCode);
}

void AiAgentDock::onReloadFromView()
{
    if (const Slot *slot = slotForView(qobject_cast<AcpSessionView *>(sender())))
        requestReload({slot->sessionId});
}

void AiAgentDock::onRetryFromView()
{
    Slot *slot = slotForView(qobject_cast<AcpSessionView *>(sender()));
    if (slot && slot->agentExited)
        emit restartRequested(slot->sessionId);
}

void AiAgentDock::onRestartFromView()
{
    if (m_restartDialogShowing)
        return;

    Slot *slot = slotForView(qobject_cast<AcpSessionView *>(sender()));
    if (!slot)
        slot = currentSlot();
    if (!slot)
        return;

    const QString id = slot->sessionId;
    slot = nullptr; // dialogs below run nested loops that may close or move sessions
    // The dock (WA_DeleteOnClose) can go while a dialog is open: the boxes are
    // heap children guarded by QPointer, and `self` is checked after each.
    const QPointer<AiAgentDock> self(this);
    const QPointer<AcpAgentManager> agents(m_agentManager);
    auto runningMembers = [&agents, &id]() {
        return agents ? agents->teamRunningMembers(id) : QStringList();
    };
    auto processing = [this, &id]() {
        const Slot *s = slotById(id);
        return s && s->model && s->model->isProcessing();
    };
    // Runs `box` modally and deletes it; the clicked button's role, InvalidRole
    // when closed without one or when the dock went meanwhile (then the box
    // went with it). Read before the delete: the buttons go with the box.
    auto ask = [this, &self](QMessageBox *box) {
        const QPointer<QMessageBox> guard(box);
        m_restartDialogShowing = true;
        box->exec();
        if (!self)
            return QMessageBox::InvalidRole;
        m_restartDialogShowing = false;
        QMessageBox::ButtonRole role = QMessageBox::InvalidRole;
        if (guard && guard->clickedButton())
            role = guard->buttonRole(guard->clickedButton());
        delete guard.data();
        return role;
    };

    // A team run's orchestrator starts its members over too (members that
    // are idle without asking); members still working are named in the one
    // dialog, which also covers the orchestrator's own running prompt.
    bool resetMembers = true;
    QStringList busy = runningMembers();
    // Mirror closeEvent's safety net: a restart is destructive to the running
    // turn, so confirm if the agent is mid-prompt. The manager tears down the
    // old connection during rebind, which would cancel the in-flight call.
    if (busy.isEmpty() && processing()) {
        auto *box = new QMessageBox(QMessageBox::Question, tr("AI Agent"),
                                    tr("A prompt is still running. Restart the session anyway?"),
                                    QMessageBox::Yes | QMessageBox::No, this);
        box->setDefaultButton(QMessageBox::No);
        if (ask(box) != QMessageBox::YesRole || !self)
            return;
        // A member may have started working while the box was open: it gets asked about.
        busy = runningMembers();
    }
    if (!busy.isEmpty()) {
        const QString names = busy.join(QStringLiteral(", "));
        auto *box = new QMessageBox(this);
        box->setIcon(QMessageBox::Question);
        box->setWindowTitle(tr("New Chat"));
        box->setText(processing() ? tr("The orchestrator and these team members are still working: %1.").arg(names)
                                  : tr("These team members are still working: %1.").arg(names));
        box->setInformativeText(tr("Start the whole team over in new chats, or only the orchestrator (the members "
                                   "keep their chats)?"));
        box->addButton(tr("Stop Members and Start Over"), QMessageBox::DestructiveRole);
        box->addButton(tr("Start Over Orchestrator Only"), QMessageBox::AcceptRole);
        box->setDefaultButton(box->addButton(QMessageBox::Cancel));
        const QMessageBox::ButtonRole role = ask(box);
        if (!self || (role != QMessageBox::DestructiveRole && role != QMessageBox::AcceptRole))
            return;
        resetMembers = role == QMessageBox::DestructiveRole;
    }
    if (!slotById(id))
        return;
    // Members first, while the orchestrator they open next to is still alive,
    // and before the orchestrator's cancel: the router is clean by then, so
    // that turn's end owes nobody an auto reply. No-op for a session that is
    // no team run's orchestrator.
    if (agents) {
        agents->teamStartOver(id, resetMembers);
        if (!self)
            return;
    }
    Slot *current = slotById(id);
    if (!current)
        return;
    if (current->connection && current->model && current->model->isProcessing())
        current->connection->cancelPrompt();
    emit restartRequested(id);
}

bool AiAgentDock::showsSession(const QString &sessionId) const
{
    if (!m_notStartedFor.isEmpty() || (m_pages && m_pages->currentWidget() != m_stack))
        return false;
    return sessionIdAt(m_current) == sessionId;
}

void AiAgentDock::clearActivity(const QString &sessionId)
{
    Slot *slot = slotById(sessionId);
    if (!slot || !slot->hasActivity)
        return;
    slot->hasActivity = false;
    refreshActivityIcon();
    pushStripSnapshots(); // refreshes the team tabs too
}

void AiAgentDock::onRestartAfterFailure()
{
    Slot *slot = slotForView(qobject_cast<AcpSessionView *>(sender()));
    if (slot)
        emit restartRequested(slot->sessionId);
}

void AiAgentDock::onProcessingChanged(bool processing)
{
    Q_UNUSED(processing);
    Slot *slot = slotForModel(sender());
    if (slot)
        syncSlotBusy(*slot);
}

void AiAgentDock::onMessageAppended(int idx)
{
    Slot *slot = slotForModel(sender());
    if (!slot || !slot->model)
        return;
    const auto &msgs = slot->model->messages();
    if (idx < 0 || idx >= msgs.size())
        return;
    const AcpMessage &msg = msgs.at(idx);
    if (msg.role != QLatin1String("user") || msg.fromGoalAgent)
        return;
    pushStripSnapshots();
}

void AiAgentDock::rebind(const QString &oldSessionId,
                         AcpConnection *connection,
                         AcpSessionModel *model,
                         QString newSessionId,
                         QString newAgentName)
{
    Slot *slot = slotById(oldSessionId);
    if (!slot)
        return;

    unwireSlot(*slot);

    if (m_newestSessionId == oldSessionId)
        m_newestSessionId = newSessionId;
    slot->sessionId = std::move(newSessionId);
    slot->agentName = std::move(newAgentName);
    slot->connection = connection;
    slot->model = model;
    slot->agentExited = false;

    if (slot->view) {
        slot->view->rebind(model, connection);
        // rebind() calls clearGoalStatus(). Goal-driven (and user) restart
        // keeps an Active GoalAgent on this slot — restore the banner.
        if (slot->goal && slot->goal->status() == GoalAgent::Active) {
            const int idx = slot->goal->currentCriterionIndex();
            const auto &crits = slot->goal->criteria();
            const int iter = (idx >= 0 && idx < crits.size()) ? crits.at(idx).iteration : 0;
            slot->view->setGoalActive(idx + 1, crits.size(), iter,
                                      slot->goal->maxIterations());
        }
    }

    wireSlotSignals(*slot);
    syncSlotBusy(*slot);
    refreshTitle();
    pushStripSnapshots();
    emit slotsChanged();
}

void AiAgentDock::rebindConnection(const QString &sessionId, AcpConnection *connection, QString agentName)
{
    Slot *slot = slotById(sessionId);
    if (!slot)
        return;
    unwireSlot(*slot);
    // A finished goal still points at the old connection; switching needs an
    // idle session, so it is never a running one.
    destroySlotGoal(*slot);
    slot->connection = connection;
    slot->agentName = std::move(agentName);
    slot->agentExited = false;
    slot->switchingTo.clear();
    slot->reloading = false;
    if (slot->view) {
        slot->view->setSwitching({});
        slot->view->rebindConnection(connection);
    }
    wireSlotSignals(*slot);
    syncSlotBusy(*slot);
    pushStripSnapshots();
    emit slotsChanged();
}

void AiAgentDock::setSessionSwitching(const QString &sessionId, const QString &targetName, bool reloading)
{
    Slot *slot = slotById(sessionId);
    if (!slot)
        return;
    slot->switchingTo = targetName;
    slot->reloading = reloading && !targetName.isEmpty();
    if (slot->view) {
        slot->view->setSwitching(targetName, reloading);
        // It failed after the old agent had been stopped.
        if (targetName.isEmpty() && slot->agentExited)
            slot->view->showAgentExited(slot->exitCode);
    }
    pushStripSnapshots();
}

void AiAgentDock::requestReload(const QStringList &sessionIds)
{
    using Block = AcpSwitchAgent::Block;
    if (!m_agentManager)
        return;
    const QPointer<AcpAgentManager> agents(m_agentManager);
    // Never inside the caller's menu or click: a reload may rebuild both.
    const auto start = [agents](const QStringList &ids, bool stopRunning) {
        for (const QString &id : ids) {
            if (!agents)
                return;
            const Block block = agents->reloadBlock(id);
            if (block == Block::Switching || (block != Block::None && !stopRunning))
                continue;
            const QString error = agents->reloadSession(id, stopRunning);
            AiAgentDock *dock = error.isEmpty() ? nullptr : agents->dockOf(id);
            if (AcpSessionView *view = dock ? dock->viewFor(id) : nullptr)
                view->showReloadError(error);
        }
    };
    QStringList working;
    Block firstBlock = Block::None;
    int backgroundTasks = 0;
    for (const QString &id : sessionIds) {
        const Block block = agents->reloadBlock(id);
        if (block == Block::None || block == Block::Switching)
            continue;
        if (working.isEmpty()) {
            firstBlock = block;
            if (const AcpConnection *conn = agents->connectionFor(id))
                backgroundTasks = conn->backgroundTaskCount();
        }
        working.append(agents->sessionLabel(id));
    }
    if (working.isEmpty()) {
        QTimer::singleShot(0, agents, [start, sessionIds]() { start(sessionIds, false); });
        return;
    }

    // Non-blocking: sessions may move or close while it is open, so what is
    // reloaded is decided again when it is answered.
    auto *box = new QMessageBox(QMessageBox::Question, tr("Reload Agent"), QString(), QMessageBox::NoButton, this);
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->setTextFormat(Qt::PlainText);
    const bool several = sessionIds.size() > 1;
    if (several) {
        box->setText(tr("These sessions are still working: %1.").arg(working.join(QStringLiteral(", "))));
        box->setInformativeText(tr("Stop their work and reload them too? Every conversation is kept."));
    } else {
        box->setText(AcpSwitchAgent::blockText(firstBlock, backgroundTasks) + QLatin1Char('.'));
        box->setInformativeText(tr("Stop it and reload the agent? The conversation is kept."));
    }
    const QAbstractButton *stop =
        box->addButton(several ? tr("Stop and Reload All") : tr("Stop and Reload"), QMessageBox::DestructiveRole);
    const QAbstractButton *idleOnly = nullptr;
    if (several && working.size() < sessionIds.size())
        idleOnly = box->addButton(tr("Reload Idle Only"), QMessageBox::AcceptRole);
    box->setDefaultButton(box->addButton(QMessageBox::Cancel));
    connect(box, &QMessageBox::buttonClicked, agents,
            [start, sessionIds, stop, idleOnly](const QAbstractButton *clicked) {
                if (clicked == stop || (idleOnly && clicked == idleOnly))
                    start(sessionIds, clicked == stop);
            });
    box->open();
}

AcpSwitchAgent::SessionState AiAgentDock::switchState(const QString &sessionId) const
{
    const Slot *slot = slotById(sessionId);
    return slot ? switchState(*slot) : AcpSwitchAgent::SessionState{};
}

AcpSwitchAgent::SessionState AiAgentDock::switchState(const Slot &slot) const
{
    AcpSwitchAgent::SessionState st;
    if (slot.connection) {
        const remote::ExecutionContext *ctx = slot.connection->executionContext();
        st.remote = ctx && ctx->isRemote();
        st.sourceIsClaudeCode = AcpSwitchAgent::isClaudeCodeAgent(slot.connection->definition());
        // Its own work only: a team's members keep working while their
        // orchestrator's agent is replaced.
        st.backgroundWork = slot.connection->ownWorkPending()
            || slot.connection->backgroundTaskCount() > 0;
        st.scheduledJobs = int(slot.connection->scheduledJobs().size());
    }
    st.switching = !slot.switchingTo.isEmpty();
    st.turnRunning = slot.model && slot.model->isProcessing();
    st.goalActive = slot.goal && slot.goal->status() == GoalAgent::Active;
    st.waitingForUser = slotWaiting(slot);
    st.queuedPrompts = slot.view ? slot.view->queuedPromptCount() : 0;
    return st;
}

AcpAgentDefinition AiAgentDock::slotAgent(const Slot &slot) const
{
    AcpAgentDefinition def = slot.connection ? slot.connection->definition() : AcpAgentDefinition{};
    if (m_registry && !def.id.isEmpty()) {
        const AcpAgentDefinition live = m_registry->agent(def.id);
        if (!live.id.isEmpty())
            def = live;
    }
    if (def.name.isEmpty())
        def.name = slot.agentName;
    return def;
}

QVector<AcpOpenSessions::Session> AiAgentDock::openSessions() const
{
    QVector<AcpOpenSessions::Session> out;
    out.reserve(m_slots.size());
    for (const Slot &slot : m_slots) {
        const AcpAgentDefinition def = slotAgent(slot);
        out.append({slot.sessionId, def.id, def.name});
    }
    return out;
}

void AiAgentDock::noteAppClosing()
{
    for (Slot &slot : m_slots) {
        if (slot.goal && slot.goal->status() == GoalAgent::Active && slot.model)
            slot.model->appendSystemMessage(tr("Goal stopped when NotepadAI closed"));
    }
}

void AiAgentDock::addSwitchActions(QMenu *menu, const Slot &slot)
{
    if (!slot.connection || !m_registry || !m_agentManager)
        return;
    const AcpSwitchAgent::Block block = AcpSwitchAgent::blockReason(switchState(slot));
    menu->setToolTipsVisible(true);
    // Why nothing can be picked comes first.
    if (block != AcpSwitchAgent::Block::None) {
        menu->addAction(AcpSwitchAgent::blockText(block, slot.connection->backgroundTaskCount()))
            ->setEnabled(false);
    }
    if (block == AcpSwitchAgent::Block::Remote || block == AcpSwitchAgent::Block::SourceNotClaudeCode)
        return;
    menu->addSection(tr("Continue this session with"));
    const QString tip = tr("Copies the conversation into this agent's Claude Code folder and resumes it "
                           "there.\nThinking from Sonnet / Haiku 5.5 does not carry across accounts, and "
                           "the first reply starts without a cache.");
    const QString currentId = slot.connection->definition().id;
    const QList<AcpAgentDefinition> targets = AcpSwitchAgent::claudeCodeAgents(m_registry->agents());
    for (const AcpAgentDefinition &agent : targets) {
        QAction *action = menu->addAction(acpAgentIcon(agent, palette()), agent.name);
        if (agent.id == currentId) {
            action->setCheckable(true);
            action->setChecked(true);
            action->setEnabled(false);
            continue;
        }
        action->setToolTip(tip);
        action->setEnabled(block == AcpSwitchAgent::Block::None);
        // Queued past the menu's close; the manager checks everything again.
        connect(action, &QAction::triggered, m_agentManager,
                [agents = m_agentManager, sessionId = slot.sessionId, targetId = agent.id]() {
                    agents->switchAgent(sessionId, targetId);
                },
                Qt::QueuedConnection);
    }
}

void AiAgentDock::onAgentMenuRequested(const QPoint &globalPos)
{
    const Slot *slot = currentSlot();
    if (!slot || !slot->connection || !m_registry || !m_agentManager)
        return;
    const QString sessionId = slot->sessionId;
    const AcpAgentDefinition agent = slotAgent(*slot);
    const QStringList sameAgent = m_agentManager->sessionsOfAgent(agent.id);

    auto *menu = new QMenu(this);
    menu->setAttribute(Qt::WA_DeleteOnClose);
    menu->setToolTipsVisible(true);
    QAction *reload = menu->addAction(acpReloadIcon(palette()), tr("Reload Agent"));
    reload->setToolTip(tr("Restarts the agent with its current settings, sign-in and version. "
                          "The conversation is kept."));
    reload->setEnabled(slot->switchingTo.isEmpty());
    connect(reload, &QAction::triggered, this, [this, sessionId]() { requestReload({sessionId}); });
    if (sameAgent.size() > 1) {
        const QString name = QString(agent.name).replace(QLatin1Char('&'), QLatin1String("&&"));
        QAction *all = menu->addAction(tr("Reload All Sessions of %1 (%2)").arg(name).arg(sameAgent.size()));
        connect(all, &QAction::triggered, this, [this, agentId = agent.id]() {
            if (m_agentManager)
                requestReload(m_agentManager->sessionsOfAgent(agentId));
        });
    }
    menu->addSeparator();
    addSwitchActions(menu, *slot);
    menu->popup(globalPos);
}

AiAgentDock::~AiAgentDock()
{
    // ~QWidget deletes the strip with our children after our members are
    // gone; its destroyed handler must not write them.
    if (m_strip)
        disconnect(m_strip, nullptr, this, nullptr);

    for (Slot &slot : m_slots)
        destroySlotGoal(slot);

    for (Slot &slot : m_slots)
        unwireSlot(slot);
}

void AiAgentDock::setActivityIndicator(bool active)
{
    if (active) {
        // The session added last, wherever the user has dragged it since.
        if (const int newest = indexOfSession(newestSessionId()); newest >= 0) {
            if (m_current != newest)
                m_slots[newest].hasActivity = true;
            else if (!m_onScreen)
                m_slots[m_current].hasActivity = true;
        }
    } else if (Slot *slot = currentSlot()) {
        slot->hasActivity = false;
    }
    refreshActivityIcon();
}

AiAgentDock::ProjectMark AiAgentDock::projectMark() const
{
    const bool raised = m_onScreen;
    bool activity = false;
    bool working = false;
    bool waiting = false;
    for (int i = 0; i < m_slots.size(); ++i) {
        const Slot &slot = m_slots.at(i);
        if (slot.hasActivity && (!raised || i != m_current))
            activity = true;
        // A raised dock already shows each number's own fill and dot.
        if (!raised && slotWorking(slot))
            working = true;
        if (!raised && slotNeedsLook(slot))
            waiting = true;
    }
    if (waiting)
        return ProjectMark::Waiting;
    if (working)
        return ProjectMark::Working;
    return activity ? ProjectMark::Activity : ProjectMark::None;
}

void AiAgentDock::refreshActivityIcon()
{
    constexpr int kSize = 8;
    const ProjectMark mark = projectMark();
    const QColor highlight = palette().color(QPalette::Highlight);
    // Called on every work/waiting/busy change: repaint (and make the tab bar
    // relayout) only when what the icon shows actually changed.
    if (mark == m_iconMark && highlight.rgba() == m_iconHighlight)
        return;
    m_iconMark = mark;
    m_iconHighlight = highlight.rgba();
    if (mark == ProjectMark::None) {
        setWindowIcon(QIcon());
        return;
    }
    QPixmap px(kSize, kSize);
    px.fill(Qt::transparent);
    QPainter painter(&px);
    painter.setRenderHint(QPainter::Antialiasing);
    if (mark == ProjectMark::Working) {
        // A ring, not a dot: still, so the tab never repaints on a timer.
        constexpr qreal kPen = 1.5;
        painter.setPen(QPen(highlight, kPen));
        painter.setBrush(Qt::NoBrush);
        painter.drawEllipse(QRectF(kPen / 2, kPen / 2, kSize - kPen, kSize - kPen));
    } else {
        painter.setPen(Qt::NoPen);
        painter.setBrush(mark == ProjectMark::Waiting ? AiDockSessionStrip::attentionColor() : highlight);
        painter.drawEllipse(0, 0, kSize, kSize);
    }
    painter.end();
    setWindowIcon(QIcon(px));
}

bool AiAgentDock::isBusy() const
{
    const Slot *slot = currentSlot();
    return slot && slotBusy(*slot);
}

bool AiAgentDock::isSessionBusy(const QString &sessionId) const
{
    const Slot *slot = slotById(sessionId);
    return slot && slotBusy(*slot);
}

bool AiAgentDock::isSessionWorking(const QString &sessionId) const
{
    const Slot *slot = slotById(sessionId);
    return slot && slotWorking(*slot);
}

bool AiAgentDock::isSessionWaiting(const QString &sessionId) const
{
    const Slot *slot = slotById(sessionId);
    return slot && slotWaiting(*slot);
}

bool AiAgentDock::slotWaiting(const Slot &slot) const
{
    return slot.view && slot.view->isWaitingForUser();
}

bool AiAgentDock::slotNeedsLook(const Slot &slot) const
{
    return slotWaiting(slot) || (slot.view && slot.view->hasUnseenOverdueCommand());
}

bool AiAgentDock::slotWorking(const Slot &slot) const
{
    if (slotBusy(slot))
        return true;
    if (slot.connection)
        return slot.connection->agentWorkPending();
    return slot.model && slot.model->backgroundTaskCount() > 0;
}

void AiAgentDock::onWorkChanged()
{
    pushStripSnapshots();
    refreshActivityIcon();
}

bool AiAgentDock::slotBusy(const Slot &slot) const
{
    if (slot.model && slot.model->isProcessing())
        return true;
    if (slot.goal && slot.goal->status() == GoalAgent::Active)
        return true;
    return false;
}

void AiAgentDock::syncSlotBusy(Slot &slot)
{
    const bool busy = slotBusy(slot);
    if (busy) {
        if (slot.busySinceMs == 0)
            slot.busySinceMs = aiDockMonotonicNowMs();
    } else {
        slot.busySinceMs = 0;
    }
    pushStripSnapshots();
    refreshActivityIcon();
}

QSize AiAgentDock::sizeHint() const
{
    return QSize(600, 400);
}

void AiAgentDock::closeEvent(QCloseEvent *event)
{
    if (m_acceptingWidgetClose) {
        QDockWidget::closeEvent(event);
        if (event->isAccepted())
            notifySiblingsRefreshStrip();
        return;
    }
    if (m_slots.size() <= 1) {
        Slot *slot = currentSlot();
        const QString id = slot ? slot->sessionId : QString();
        const bool running = slot && slot->model && slot->model->isProcessing();
        if (running && !confirmCloseWhileRunning()) {
            event->ignore();
            return;
        }
        // Asked last, so its recorded decision is always followed by the close.
        if (!id.isEmpty() && m_agentManager && !m_agentManager->confirmClose(id, this)) {
            event->ignore();
            return;
        }
        if (running) {
            slot = slotById(id);
            if (!slot) {
                event->accept();
                return;
            }
            if (slot->connection)
                slot->connection->cancelPrompt();
        }
        QDockWidget::closeEvent(event);
        if (event->isAccepted())
            notifySiblingsRefreshStrip();
        return;
    }

    // Several sessions: close the one on screen (a team, through its orchestrator).
    const QVector<StripEntry> entries = stripEntries();
    const int entry = entryIndexOfSlot(entries, m_current);
    tryCloseSlot(entry >= 0 ? entryCloseSlot(entries.at(entry)) : m_current);
    event->ignore();
}

void AiAgentDock::changeEvent(QEvent *event)
{
    QDockWidget::changeEvent(event);
    if (event->type() == QEvent::PaletteChange)
        pushStripSnapshots();
}

void AiAgentDock::refreshSessionStripPlacement()
{
    scheduleStripReinstall();
}

void AiAgentDock::closeGroup()
{
    bool anyBusy = false;
    for (const Slot &slot : m_slots) {
        if (slot.model && slot.model->isProcessing()) {
            anyBusy = true;
            break;
        }
    }
    if (anyBusy && !confirmCloseWhileRunning())
        return;
    closeAllSlots();
}

void AiAgentDock::closeAllSlots()
{
    for (Slot &slot : m_slots) {
        if (slot.connection)
            slot.connection->cancelPrompt();
    }

    m_acceptingWidgetClose = true;
    if (m_agentManager) {
        // By id: closing the orchestrator closes the members too (its run
        // ends unasked), so later ids may already be gone (a no-op).
        QStringList ids;
        ids.reserve(m_slots.size());
        for (const Slot &slot : m_slots)
            ids.append(slot.sessionId);
        for (const QString &id : ids)
            m_agentManager->closeSession(id);
    }
    close();
}

bool AiAgentDock::confirmCloseWhileRunning()
{
    const QMessageBox::StandardButton choice = QMessageBox::question(
        this,
        tr("AI Agent"),
        tr("A prompt is still running. Close anyway?"),
        QMessageBox::Yes | QMessageBox::No,
        QMessageBox::No);
    return choice == QMessageBox::Yes;
}

void AiAgentDock::onMetadataChanged()
{
    Slot *slot = slotForModel(sender());
    if (!slot)
        return;
    const QString name = resolvedAgentName(*slot);
    if (slot->agentName != name)
        slot->agentName = name;
    pushStripSnapshots();
}

void AiAgentDock::refreshTitle()
{
    // The colon introduces the numbers: one per session, one per team run.
    setWindowTitle(aiDockWindowTitle(aiDockProjectBasename(m_workingDirectory),
                                     static_cast<int>(stripEntries().size())));
    if (m_localTabBar && m_localTabBar->isVisible() && m_localTabBar->count() > 0)
        m_localTabBar->setTabText(0, windowTitle());
    // QDockAreaLayoutInfo::updateTabBar copies windowTitle into tabToolTip
    // on every title change. Clear it — the tab already shows the title.
    refreshProjectTooltip();
}

void AiAgentDock::refreshProjectTooltip()
{
    setToolTip(QString());
    // Qt's dock tab bar copies windowTitle into tabToolTip on every title
    // change (qdockarealayout.cpp). Hover on the project name is the tab
    // text, so keep the tooltip empty after that copy.
    int tabIndex = -1;
    if (QTabBar *bar = hostTabBar(&tabIndex); bar && tabIndex >= 0)
        bar->setTabToolTip(tabIndex, QString());
    else if (m_localTabBar && m_localTabBar->isVisible() && m_localTabBar->count() > 0)
        m_localTabBar->setTabToolTip(0, QString());
}

void AiAgentDock::insertTextToInput(const QString &text)
{
    if (Slot *slot = currentSlot(); slot && slot->view)
        slot->view->insertTextToInput(text);
}

QString AiAgentDock::sessionId() const
{
    const Slot *slot = currentSlot();
    return slot ? slot->sessionId : QString();
}

AcpSessionModel *AiAgentDock::model() const
{
    const Slot *slot = currentSlot();
    return slot ? slot->model : nullptr;
}

AcpConnection *AiAgentDock::connection() const
{
    const Slot *slot = currentSlot();
    return slot ? slot->connection : nullptr;
}

QString AiAgentDock::newestSessionId() const
{
    if (indexOfSession(m_newestSessionId) >= 0)
        return m_newestSessionId;
    return m_slots.isEmpty() ? QString() : m_slots.last().sessionId;
}

QString AiAgentDock::sessionIdAt(int index) const
{
    if (index < 0 || index >= m_slots.size())
        return {};
    return m_slots.at(index).sessionId;
}

bool AiAgentDock::moveSlot(int from, int to)
{
    const int count = m_slots.size();
    if (from == to || from < 0 || to < 0 || from >= count || to >= count)
        return false;

    // The open session is whoever it is, not whichever number it had.
    const QString openId = m_slots.at(m_current).sessionId;
    m_slots.move(from, to);
    if (AcpSessionView *view = m_slots.at(to).view) {
        m_stack->removeWidget(view);
        m_stack->insertWidget(to, view);
    }

    m_current = indexOfSession(openId);
    if (AcpSessionView *open = m_slots.at(m_current).view)
        m_stack->setCurrentWidget(open);
    pushStripSnapshots();
    refreshActivityIcon();
    emit slotsChanged();
    return true;
}

void AiAgentDock::switchTo(int index)
{
    if (index < 0 || index >= m_slots.size())
        return;
    const bool changed = m_current != index;
    m_current = index;
    m_stack->setCurrentIndex(index);
    m_notStartedFor.clear();
    m_pages->setCurrentWidget(m_stack);
    m_slots[index].hasActivity = false;
    if (const QString run = slotRunId(m_slots.at(index)); !run.isEmpty())
        m_runShown.insert(run, m_slots.at(index).sessionId);
    pushStripSnapshots();
    refreshActivityIcon();
    if (changed)
        emit slotsChanged();
}

void AiAgentDock::closeSlot(int index)
{
    tryCloseSlot(index);
}

bool AiAgentDock::renameSession(const QString &sessionId, const QString &name)
{
    Slot *slot = slotById(sessionId);
    if (!slot || !slot->model)
        return false;
    const QString clean = name.simplified();
    if (slot->model->sessionName() == clean)
        return true;
    // The model hands the name to the connection for the next session/new or
    // session/resume (AcpAgentManager::wireConnectionToModel).
    slot->model->setSessionName(clean);
    pushStripSnapshots();
    emit slotsChanged();

    // A live Claude Code session takes the name now. Dormant / not yet started
    // sessions get it as `--name`; clearing leaves the agent's current name
    // (Claude Code has no "unname").
    AcpConnection *conn = slot->connection;
    if (!clean.isEmpty() && conn && slot->view && !slot->agentExited && conn->isSessionReady()
        && !conn->isDormant() && AcpSwitchAgent::isClaudeCodeAgent(conn->definition())) {
        slot->view->sendSlashCommand(AcpProtocol::renameCommandText(clean));
    }
    return true;
}

void AiAgentDock::promptRenameSession(const QString &sessionId)
{
    const Slot *slot = slotById(sessionId);
    if (!slot || !slot->model)
        return;
    const QString current = slot->model->sessionName();
    const bool claude = slot->connection && AcpSwitchAgent::isClaudeCodeAgent(slot->connection->definition());
    const QString label = claude ? tr("Session name (other Claude Code sessions see it in ListAgents):")
                                 : tr("Session name:");
    bool ok = false;
    // Never keep the Slot across the dialog: a scheduled task can add or
    // detach slots in its nested loop. Re-fetched by id in renameSession.
    const QString name = QInputDialog::getText(this, tr("Rename Session"), label, QLineEdit::Normal,
                                               current, &ok);
    if (!ok)
        return;
    renameSession(sessionId, name);
}

bool AiAgentDock::tryCloseSlot(int index)
{
    if (index < 0 || index >= m_slots.size())
        return false;

    const QString id = m_slots[index].sessionId;
    const bool running = m_slots[index].model && m_slots[index].model->isProcessing();
    if (running && !confirmCloseWhileRunning())
        return false;
    // A team run's orchestrator asks what becomes of its members, last, so a
    // decision it records is always followed by the close. Dialogs ran:
    // re-fetch the slot by id.
    if (m_agentManager && !m_agentManager->confirmClose(id, this))
        return false;
    if (running) {
        Slot *slot = slotById(id);
        if (!slot)
            return true;
        if (slot->connection)
            slot->connection->cancelPrompt();
    }

    if (m_agentManager) {
        m_agentManager->closeSession(id);
        return true;
    }
    const int idx = indexOfSession(id);
    if (idx >= 0)
        detachSlotAt(idx);
    return true;
}

void AiAgentDock::detachSlot(const QString &sessionId)
{
    const int index = indexOfSession(sessionId);
    if (index >= 0)
        detachSlotAt(index);
}

void AiAgentDock::detachSlotAt(int index)
{
    if (index < 0 || index >= m_slots.size())
        return;

    const int nextCurrent = aiDockCompactAfterClose(m_current, index, m_slots.size());
    Slot slot = m_slots.takeAt(index);
    destroySlotGoal(slot);
    unwireSlot(slot);
    if (slot.view) {
        m_stack->removeWidget(slot.view);
        slot.view->deleteLater();
        slot.view = nullptr;
    }

    if (m_slots.isEmpty()) {
        emit slotsChanged();
        if (!m_acceptingWidgetClose) {
            m_acceptingWidgetClose = true;
            close();
        }
        return;
    }

    m_current = nextCurrent;
    m_stack->setCurrentIndex(m_current);
    refreshTitle();
    refreshProjectTooltip();
    pushStripSnapshots();
    scheduleStripReinstall();
    refreshActivityIcon();
    emit slotsChanged();
}

AiAgentDock::Slot *AiAgentDock::currentSlot()
{
    if (m_current < 0 || m_current >= m_slots.size())
        return nullptr;
    return &m_slots[m_current];
}

const AiAgentDock::Slot *AiAgentDock::currentSlot() const
{
    if (m_current < 0 || m_current >= m_slots.size())
        return nullptr;
    return &m_slots[m_current];
}

AiAgentDock::Slot *AiAgentDock::slotById(const QString &sessionId)
{
    const int index = indexOfSession(sessionId);
    return index < 0 ? nullptr : &m_slots[index];
}

const AiAgentDock::Slot *AiAgentDock::slotById(const QString &sessionId) const
{
    const int index = indexOfSession(sessionId);
    return index < 0 ? nullptr : &m_slots[index];
}

AcpSessionView *AiAgentDock::viewFor(const QString &sessionId) const
{
    const Slot *slot = slotById(sessionId);
    return slot ? slot->view : nullptr;
}

QString AiAgentDock::agentNameFor(const QString &sessionId) const
{
    const Slot *slot = slotById(sessionId);
    return slot ? slot->agentName : QString();
}

GoalAgent *AiAgentDock::goalFor(const QString &sessionId) const
{
    const Slot *slot = slotById(sessionId);
    return slot ? slot->goal : nullptr;
}

AcpConnection *AiAgentDock::connectionFor(const QString &sessionId) const
{
    const Slot *slot = slotById(sessionId);
    return slot ? slot->connection : nullptr;
}

bool AiAgentDock::isReplacingAgent(const QString &sessionId) const
{
    const Slot *slot = slotById(sessionId);
    return slot && !slot->switchingTo.isEmpty();
}

bool AiAgentDock::hasAgentExited(const QString &sessionId) const
{
    const Slot *slot = slotById(sessionId);
    return slot && slot->agentExited;
}

AcpSessionModel *AiAgentDock::modelFor(const QString &sessionId) const
{
    const Slot *slot = slotById(sessionId);
    return slot ? slot->model : nullptr;
}

AiAgentDock::Slot *AiAgentDock::slotForView(const AcpSessionView *view)
{
    if (!view)
        return nullptr;
    for (Slot &slot : m_slots) {
        if (slot.view == view)
            return &slot;
    }
    return nullptr;
}

AiAgentDock::Slot *AiAgentDock::slotForModel(const QObject *model)
{
    if (!model)
        return nullptr;
    for (Slot &slot : m_slots) {
        if (slot.model == model)
            return &slot;
    }
    return nullptr;
}

AiAgentDock::Slot *AiAgentDock::slotForConnection(const QObject *connection)
{
    if (!connection)
        return nullptr;
    for (Slot &slot : m_slots) {
        if (slot.connection == connection)
            return &slot;
    }
    return nullptr;
}

int AiAgentDock::indexOfSession(const QString &sessionId) const
{
    for (int i = 0; i < m_slots.size(); ++i) {
        if (m_slots.at(i).sessionId == sessionId)
            return i;
    }
    return -1;
}

QString AiAgentDock::resolvedAgentName(const Slot &slot) const
{
    if (slot.model) {
        const auto &info = slot.model->agentInfo();
        if (!info.title.isEmpty())
            return info.title;
        if (!info.name.isEmpty())
            return info.name;
    }
    return slot.agentName;
}

void AiAgentDock::ensureStrip()
{
    if (m_strip)
        return;
    m_strip = new AiDockSessionStrip(m_header);
    // Strip numbers are entries (stripEntries): a session, or a whole team run.
    connect(m_strip, &AiDockSessionStrip::activated, this, &AiAgentDock::activateEntry);
    connect(m_strip, &AiDockSessionStrip::closeRequested, this, &AiAgentDock::closeEntry);
    connect(m_strip, &AiDockSessionStrip::moveRequested, this, &AiAgentDock::moveEntry);
    connect(m_strip, &AiDockSessionStrip::contextMenuRequested, this, [this](int entry, const QPoint &globalPos) {
        // By id, taken before the menu's nested loop can reorder or close
        // sessions. Non-blocking popup: the strip may be rebuilt meanwhile.
        const QVector<StripEntry> entries = stripEntries();
        const QString id = entry >= 0 && entry < entries.size() ? sessionIdAt(entrySlot(entries.at(entry)))
                                                                 : QString();
        if (id.isEmpty())
            return;
        auto *menu = new QMenu(this);
        menu->setAttribute(Qt::WA_DeleteOnClose);
        connect(menu->addAction(tr("Rename…")), &QAction::triggered, this, [this, id]() {
            // Queued past the menu's close: the prompt is modal.
            QMetaObject::invokeMethod(this, [this, id]() { promptRenameSession(id); }, Qt::QueuedConnection);
        });
        // A team's number reloads every agent of the run.
        QStringList ids;
        for (const int i : entries.at(entry).slotIndexes)
            ids.append(sessionIdAt(i));
        const bool team = !entries.at(entry).runId.isEmpty();
        connect(menu->addAction(acpReloadIcon(palette()), team ? tr("Reload Team") : tr("Reload Agent")),
                &QAction::triggered, this, [this, ids]() { requestReload(ids); });
        menu->popup(globalPos);
    });
    connect(m_strip, &QObject::destroyed, this, [this]() {
        m_strip = nullptr;
        m_tabBarForStrip = nullptr;
        scheduleStripReinstall();
    });
    m_headerLayout->addWidget(m_strip);
}

void AiAgentDock::salvageStrip()
{
    if (!m_strip)
        return;
    if (m_tabBarForStrip) {
        // Scan, never a cached index: QDockAreaLayoutInfo::updateTabBar
        // inserts/removes tabs on the host bar, so the strip's tab moves. A
        // missed detach leaves the bar to hide() + deleteLater() the strip in
        // a later removeTab, after it has moved to another bar.
        for (int i = 0; i < m_tabBarForStrip->count(); ++i) {
            if (m_tabBarForStrip->tabButton(i, QTabBar::RightSide) == m_strip) {
                m_tabBarForStrip->setTabButton(i, QTabBar::RightSide, nullptr);
                break;
            }
        }
        m_tabBarForStrip = nullptr;
    }
    m_strip->setParent(m_header);
    if (m_headerLayout->indexOf(m_strip) < 0)
        m_headerLayout->addWidget(m_strip);
}

void AiAgentDock::scheduleStripReinstall()
{
    if (QCoreApplication::closingDown())
        return;
    if (m_stripReinstallQueued)
        return;
    m_stripReinstallQueued = true;
    QTimer::singleShot(0, this, [this]() {
        m_stripReinstallQueued = false;
        reinstallStrip();
    });
}

void AiAgentDock::showLocalTabBar()
{
    if (!m_localTabBar)
        return;
    if (m_localTabBar->count() == 0)
        m_localTabBar->addTab(windowTitle());
    else
        m_localTabBar->setTabText(0, windowTitle());
    m_localTabBar->setTabData(0, QVariant::fromValue(reinterpret_cast<quintptr>(this)));
    m_localTabBar->show();
}

void AiAgentDock::hideLocalTabBar()
{
    if (!m_localTabBar)
        return;
    if (m_tabBarForStrip == m_localTabBar)
        salvageStrip();
    while (m_localTabBar->count() > 0)
        m_localTabBar->removeTab(0);
    m_localTabBar->hide();
}

void AiAgentDock::notifySiblingsRefreshStrip()
{
    // Must not run from the destructor: QObjectPrivate::deleteChildren nulls
    // sibling slots before delete, so window()->findChildren recurses into
    // nullptr and hits Q_ASSERT(parent) (qobject.cpp:2149).
    if (QCoreApplication::closingDown())
        return;
    QWidget *win = window();
    if (!win)
        return;
    const auto siblings = win->findChildren<AiAgentDock *>();
    for (auto *d : siblings) {
        if (d == this)
            continue;
        QPointer<AiAgentDock> p(d);
        QTimer::singleShot(0, d, [p]() {
            if (p)
                p->refreshSessionStripPlacement();
        });
    }
}

void AiAgentDock::reinstallStrip()
{
    if (QCoreApplication::closingDown())
        return;
    if (m_slots.isEmpty()) {
        salvageStrip();
        if (m_strip)
            m_strip->hide();
        m_header->hide();
        hideLocalTabBar();
        refreshProjectTooltip();
        return;
    }

    ensureStrip();
    if (!m_strip)
        return;
    pushStripSnapshots();
    m_header->hide();

    int tabIndex = -1;
    QTabBar *bar = hostTabBar(&tabIndex);
    if (bar && tabIndex >= 0) {
        hideLocalTabBar();
        salvageStrip();
        m_headerLayout->removeWidget(m_strip);
        bar->setTabButton(tabIndex, QTabBar::RightSide, m_strip);
        m_tabBarForStrip = bar;
        connect(bar, &QTabBar::tabBarClicked, this, &AiAgentDock::onHostTabClicked, Qt::UniqueConnection);
        m_strip->show();
        refreshProjectTooltip();
        return;
    }

    showLocalTabBar();
    salvageStrip();
    m_headerLayout->removeWidget(m_strip);
    m_localTabBar->setTabButton(0, QTabBar::RightSide, m_strip);
    m_tabBarForStrip = m_localTabBar;
    m_strip->show();
    refreshProjectTooltip();
}

void AiAgentDock::pushStripSnapshots()
{
    refreshAgentButton();
    refreshTeamTabs();
    if (!m_strip || m_slots.isEmpty())
        return;
    const QVector<StripEntry> entries = stripEntries();
    QVector<AiDockSessionStrip::SlotSnapshot> snaps;
    snaps.reserve(entries.size());
    const bool raised = m_onScreen;
    for (const StripEntry &entry : entries) {
        AiDockSessionStrip::SlotSnapshot snap;
        // The open session of a dock on screen shows its own prompt: no dot.
        for (int i : entry.slotIndexes) {
            const Slot &slot = m_slots.at(i);
            if (slotWorking(slot)) {
                snap.busy = true;
                if (slot.busySinceMs > 0 && (snap.busySinceMs == 0 || slot.busySinceMs < snap.busySinceMs))
                    snap.busySinceMs = slot.busySinceMs;
            }
            snap.waiting = snap.waiting || (slotWaiting(slot) && !(raised && i == m_current));
            snap.stuckCommand = snap.stuckCommand || (slot.view && slot.view->hasUnseenOverdueCommand());
            snap.activity = snap.activity || slot.hasActivity;
        }
        // A team's number speaks for its orchestrator, named after the team.
        const int lead = entry.runId.isEmpty() ? entry.slotIndexes.first() : entryCloseSlot(entry);
        const Slot &slot = m_slots.at(lead);
        snap.agent = resolvedAgentName(slot);
        snap.lastUserPreview = lastUserPreviewFor(slot.model);
        const QString teamName = entry.runId.isEmpty()
            ? QString()
            : teamOfRun(entry.runId).value(QStringLiteral("name")).toString().simplified();
        snap.name = !teamName.isEmpty() ? tr("Team: %1").arg(teamName)
                    : slot.model            ? slot.model->displayName()
                                            : QString();
        snaps.append(std::move(snap));
    }
    m_strip->setSlots(static_cast<int>(entries.size()), entryIndexOfSlot(entries, m_current), snaps);
}

void AiAgentDock::refreshAgentButton()
{
    if (!m_titleBar || m_slots.isEmpty())
        return;
    // The open session's agent, by its configured name (adapters all report
    // "Claude Code", which cannot tell two accounts apart).
    const Slot &open = m_slots.at(qBound(0, m_current, int(m_slots.size()) - 1));
    const AcpAgentDefinition def = slotAgent(open);
    AiDockTitleBar::AgentButton button;
    button.name = def.name;
    button.icon = acpAgentIcon(def, palette());
    button.switchingTo = open.switchingTo;
    button.reloading = open.reloading;
    button.reloadIcon = acpReloadIcon(palette());
    QString tip = tr("Agent: %1").arg(def.name);
    if (open.model) {
        const AcpProtocol::AcpAgentInfo &info = open.model->agentInfo();
        const QString adapter = info.title.isEmpty() ? info.name : info.title;
        if (!adapter.isEmpty())
            tip += QLatin1Char('\n') + (info.version.isEmpty() ? adapter : adapter + QLatin1Char(' ') + info.version);
    }
    tip += QLatin1Char('\n') + tr("Click to reload it or continue this session with another agent");
    button.tooltip = tip;
    m_titleBar->setAgentButton(button);
}

QTabBar *AiAgentDock::hostTabBar(int *tabIndex) const
{
    if (tabIndex)
        *tabIndex = -1;
    QWidget *win = window();
    if (!win)
        return nullptr;
    const auto bars = win->findChildren<QTabBar *>();
    for (QTabBar *bar : bars) {
        // Skip the singleton stand-in; it lives inside this dock. Prefer the
        // QMainWindow / QDockWidgetGroupWindow bar when Qt actually shows one.
        if (bar == m_localTabBar || isAncestorOf(bar))
            continue;
        // Qt keeps a tabbed-area QTabBar at count==1 with 0 size
        // (updateTabBar returns false when count<=1). That bar still has
        // tabData pointing here — treating it as host hides the local South
        // stand-in and parks the strip on an invisible tab.
        if (!bar->isVisible() || bar->count() <= 1)
            continue;
        for (int i = 0; i < bar->count(); ++i) {
            const QVariant data = bar->tabData(i);
            if (!data.isValid())
                continue;
            auto *widget = reinterpret_cast<QWidget *>(qvariant_cast<quintptr>(data));
            if (widget == this) {
                if (tabIndex)
                    *tabIndex = i;
                return bar;
            }
        }
    }
    return nullptr;
}

// ---------- Teams in the session strip -----------------------------------------

QString AiAgentDock::slotRunId(const Slot &slot)
{
    return slot.model ? slot.model->teamInfo().runId : QString();
}

QVector<AiAgentDock::StripEntry> AiAgentDock::stripEntries() const
{
    // One number per ordinary session; a team run's sessions share one, placed
    // where its first session sits. O(slots), a team run is a handful of slots.
    QVector<StripEntry> entries;
    entries.reserve(m_slots.size());
    for (int i = 0; i < m_slots.size(); ++i) {
        const QString run = slotRunId(m_slots.at(i));
        if (!run.isEmpty()) {
            auto it = std::find_if(entries.begin(), entries.end(),
                                   [&run](const StripEntry &e) { return e.runId == run; });
            if (it != entries.end()) {
                it->slotIndexes.append(i);
                continue;
            }
        }
        entries.append({run, {i}});
    }
    return entries;
}

int AiAgentDock::entryIndexOfSlot(const QVector<StripEntry> &entries, int slot)
{
    for (int e = 0; e < entries.size(); ++e) {
        if (entries.at(e).slotIndexes.contains(slot))
            return e;
    }
    return -1;
}

int AiAgentDock::orchestratorSlot(const StripEntry &entry) const
{
    for (int i : entry.slotIndexes) {
        if (slotParticipant(m_slots.at(i)) == QLatin1String(AcpTeam::kOrchestrator))
            return i;
    }
    return -1;
}

int AiAgentDock::entrySlot(const StripEntry &entry) const
{
    if (entry.runId.isEmpty())
        return entry.slotIndexes.first();
    // The team member last looked at, else the orchestrator.
    const int shown = indexOfSession(m_runShown.value(entry.runId));
    if (entry.slotIndexes.contains(shown))
        return shown;
    const int orchestrator = orchestratorSlot(entry);
    return orchestrator >= 0 ? orchestrator : entry.slotIndexes.first();
}

int AiAgentDock::entryCloseSlot(const StripEntry &entry) const
{
    // A team closes through its orchestrator, whose close asks what becomes
    // of the members.
    const int orchestrator = entry.runId.isEmpty() ? -1 : orchestratorSlot(entry);
    return orchestrator >= 0 ? orchestrator : entrySlot(entry);
}

void AiAgentDock::activateEntry(int entry)
{
    const QVector<StripEntry> entries = stripEntries();
    if (entry < 0 || entry >= entries.size())
        return;
    switchTo(entrySlot(entries.at(entry)));
    raise();
    focusCurrentComposer();
}

void AiAgentDock::closeEntry(int entry)
{
    const QVector<StripEntry> entries = stripEntries();
    if (entry >= 0 && entry < entries.size())
        tryCloseSlot(entryCloseSlot(entries.at(entry)));
}

bool AiAgentDock::moveEntry(int from, int to)
{
    QVector<StripEntry> entries = stripEntries();
    if (from == to || from < 0 || to < 0 || from >= entries.size() || to >= entries.size())
        return false;
    entries.move(from, to);
    // The open session is whoever it is, not whichever number it had.
    const QString openId = m_slots.at(m_current).sessionId;
    QVector<Slot> ordered;
    ordered.reserve(m_slots.size());
    for (const StripEntry &e : std::as_const(entries)) {
        for (int i : e.slotIndexes)
            ordered.append(m_slots.at(i));
    }
    m_slots = std::move(ordered);
    for (int i = 0; i < m_slots.size(); ++i) {
        if (AcpSessionView *view = m_slots.at(i).view) {
            m_stack->removeWidget(view);
            m_stack->insertWidget(i, view);
        }
    }
    m_current = indexOfSession(openId);
    if (m_notStartedFor.isEmpty()) {
        if (AcpSessionView *open = m_slots.at(m_current).view)
            m_stack->setCurrentWidget(open);
    }
    pushStripSnapshots();
    refreshActivityIcon();
    emit slotsChanged();
    return true;
}

QString AiAgentDock::slotParticipant(const Slot &slot) const
{
    if (!slot.model)
        return slot.agentName;
    if (!slot.model->teamInfo().isEmpty())
        return slot.model->teamInfo().participant;
    // A member kept after its run ended: still the name it had.
    return slot.model->sessionName().isEmpty() ? slot.agentName : slot.model->sessionName();
}

QJsonObject AiAgentDock::teamOfRun(const QString &runId) const
{
    if (runId.isEmpty())
        return {};
    for (const Slot &slot : m_slots) {
        if (slot.model && slot.model->teamInfo().runId == runId && !slot.model->teamInfo().team.isEmpty())
            return slot.model->teamInfo().team;
    }
    return {};
}

QIcon AiAgentDock::teamTabIcon(const AcpAgentDefinition &agent, ProjectMark mark) const
{
    QIcon base = acpAgentIcon(agent, palette());
    if (mark == ProjectMark::None)
        return base;
    // The marks of the session numbers and project tab (ui-dna): red dot =
    // waiting on you, hollow Highlight ring = working, solid Highlight dot =
    // new activity. Static: nothing repaints on a timer.
    constexpr int kSize = 16;
    constexpr qreal kDot = 7.0;
    const qreal dpr = devicePixelRatioF();
    QPixmap pm = base.pixmap(QSize(kSize, kSize), dpr);
    if (pm.isNull()) {
        pm = QPixmap(QSize(kSize, kSize) * dpr);
        pm.setDevicePixelRatio(dpr);
        pm.fill(Qt::transparent);
    }
    QPainter p(&pm);
    p.setRenderHint(QPainter::Antialiasing);
    const QRectF dot(kSize - kDot - 0.5, kSize - kDot - 0.5, kDot, kDot);
    const QColor highlight = palette().color(QPalette::Highlight);
    const QColor rim = palette().color(QPalette::Window);
    if (mark == ProjectMark::Working) {
        p.setPen(QPen(rim, 3.0));
        p.setBrush(Qt::NoBrush);
        p.drawEllipse(dot.adjusted(1, 1, -1, -1));
        p.setPen(QPen(highlight, 1.6));
        p.drawEllipse(dot.adjusted(1, 1, -1, -1));
    } else {
        p.setPen(QPen(rim, 1.0));
        p.setBrush(mark == ProjectMark::Waiting ? AiDockSessionStrip::attentionColor() : highlight);
        p.drawEllipse(dot);
    }
    p.end();
    return QIcon(pm);
}

void AiAgentDock::refreshMentionCandidates()
{
    QStringList participantOf;
    QStringList runOf;
    QVector<AcpSessionView *> views;
    participantOf.reserve(m_slots.size());
    runOf.reserve(m_slots.size());
    views.reserve(m_slots.size());
    for (const Slot &slot : std::as_const(m_slots)) {
        participantOf.append(slotParticipant(slot));
        runOf.append(slotRunId(slot));
        views.append(slot.view);
    }
    // Rebuilt only when sessions, their runs or their views change: this
    // runs on every strip refresh.
    if (participantOf == m_mentionParticipants && runOf == m_mentionRuns && views == m_mentionViews)
        return;
    m_mentionParticipants = participantOf;
    m_mentionRuns = runOf;
    m_mentionViews = views;

    // "@" in a session of a run offers everyone else in it. A session outside
    // a run (a kept member's run ended: send_message reaches nobody) offers no one.
    const QString orchestrator = QLatin1String(AcpTeam::kOrchestrator);
    QHash<QString, QVector<AcpSessionView::MentionCandidate>> rosterOf;
    for (int i = 0; i < m_slots.size(); ++i) {
        AcpSessionView *view = views.at(i);
        if (!view)
            continue;
        const QString &run = runOf.at(i);
        if (run.isEmpty()) {
            view->setMentionCandidates({});
            continue;
        }
        auto roster = rosterOf.find(run);
        if (roster == rosterOf.end()) {
            const AcpTeam::Definition team = AcpTeam::fromJson(teamOfRun(run));
            QVector<AcpSessionView::MentionCandidate> list;
            for (const QString &name : AcpTeam::participants(team)) {
                QString detail;
                if (name == orchestrator) {
                    detail = tr("Orchestrator");
                } else if (const AcpTeam::Member *m = AcpTeam::member(team, name)) {
                    detail = m->job.trimmed().section(QLatin1Char('\n'), 0, 0).trimmed();
                    constexpr int kMaxDetail = 80;
                    if (detail.size() > kMaxDetail)
                        detail = detail.left(kMaxDetail - 1) + QChar(0x2026);
                }
                list.append({name, detail});
            }
            roster = rosterOf.insert(run, list);
        }
        QVector<AcpSessionView::MentionCandidate> others;
        others.reserve(roster->size());
        for (const AcpSessionView::MentionCandidate &c : std::as_const(*roster)) {
            if (c.name != participantOf.at(i))
                others.append(c);
        }
        view->setMentionCandidates(std::move(others));
    }
}

void AiAgentDock::refreshTeamTabs()
{
    if (!m_teamTabs)
        return;
    refreshMentionCandidates();

    // The tabs belong to the team run on screen; an ordinary session has none.
    const Slot *open = currentSlot();
    const QString run = !m_notStartedFor.isEmpty() ? m_teamTabRun : (open ? slotRunId(*open) : QString());
    const QSignalBlocker blocker(m_teamTabs);
    if (run.isEmpty()) {
        m_teamTabs->hide();
        m_teamTabRun.clear();
        m_teamTabParticipants.clear();
        m_teamTabSlots.clear();
        while (m_teamTabs->count() > 0)
            m_teamTabs->removeTab(m_teamTabs->count() - 1);
        return;
    }
    const AcpTeam::Definition team = AcpTeam::fromJson(teamOfRun(run));
    const QString orchestrator = QLatin1String(AcpTeam::kOrchestrator);

    QVector<int> runSlots;
    QStringList runParticipants;
    for (int i = 0; i < m_slots.size(); ++i) {
        if (slotRunId(m_slots.at(i)) == run) {
            runSlots.append(i);
            runParticipants.append(slotParticipant(m_slots.at(i)));
        }
    }
    // Members not started yet show only while the orchestrator is here; after
    // it closes nothing will start them.
    const bool runLive = runParticipants.contains(orchestrator);

    // Orchestrator first, then the roster's order; sessions outside the roster last.
    QStringList participants;
    QVector<int> tabSlots;
    QVector<bool> placed(runSlots.size(), false);
    for (const QString &name : AcpTeam::participants(team)) {
        const qsizetype at = runParticipants.indexOf(name);
        if (at >= 0) {
            participants.append(name);
            tabSlots.append(runSlots.at(at));
            placed[at] = true;
        } else if (runLive) {
            participants.append(name);
            tabSlots.append(-1);
        }
    }
    for (int k = 0; k < runSlots.size(); ++k) {
        if (!placed.at(k)) {
            participants.append(runParticipants.at(k));
            tabSlots.append(runSlots.at(k));
        }
    }

    // The not-started member on screen has started (or left): show its session.
    if (!m_notStartedFor.isEmpty()) {
        const qsizetype at = participants.indexOf(m_notStartedFor);
        const int started = at >= 0 ? tabSlots.at(at) : -1;
        if (at < 0 || started >= 0) {
            m_notStartedFor.clear();
            if (started >= 0) {
                m_current = started;
                m_stack->setCurrentIndex(started);
                m_slots[started].hasActivity = false;
                m_runShown.insert(run, m_slots.at(started).sessionId);
            }
            m_pages->setCurrentWidget(m_stack);
        }
    }

    if (run != m_teamTabRun || participants != m_teamTabParticipants || tabSlots != m_teamTabSlots) {
        while (m_teamTabs->count() > 0)
            m_teamTabs->removeTab(m_teamTabs->count() - 1);
        for (const QString &name : std::as_const(participants))
            m_teamTabs->addTab(name == orchestrator ? tr("Orchestrator") : name);
        m_teamTabRun = run;
        m_teamTabParticipants = participants;
        m_teamTabSlots = tabSlots;
    }
    m_teamTabs->setVisible(!participants.isEmpty());

    const QColor muted = palette().color(QPalette::PlaceholderText);
    const bool sessionOnScreen = m_onScreen && m_notStartedFor.isEmpty();
    for (int t = 0; t < participants.size(); ++t) {
        const int s = tabSlots.at(t);
        if (s < 0) {
            const AcpAgentDefinition agent = m_registry ? m_registry->agent(AcpTeam::agentIdOf(team, participants.at(t)))
                                                        : AcpAgentDefinition{};
            m_teamTabs->setTabIcon(t, teamTabIcon(agent, ProjectMark::None));
            m_teamTabs->setTabTextColor(t, muted);
            m_teamTabs->setTabToolTip(t, tr("Not started yet: it starts the first time the orchestrator sends it "
                                            "a message"));
            continue;
        }
        const Slot &slot = m_slots.at(s);
        // The open session of a panel on screen shows its own prompt: no dot.
        const bool waiting = slotNeedsLook(slot) && !(sessionOnScreen && s == m_current);
        const ProjectMark mark = waiting             ? ProjectMark::Waiting
                               : slotWorking(slot)   ? ProjectMark::Working
                               : slot.hasActivity    ? ProjectMark::Activity
                                                     : ProjectMark::None;
        const AcpAgentDefinition agent = slotAgent(slot);
        m_teamTabs->setTabIcon(t, teamTabIcon(agent, mark));
        m_teamTabs->setTabTextColor(t, QColor()); // the style's colour
        QString tip = agent.name;
        if (mark == ProjectMark::Waiting)
            tip += QLatin1Char('\n') + (slotWaiting(slot) ? tr("Waiting for your answer")
                                                          : tr("A command may be stuck"));
        else if (mark == ProjectMark::Working)
            tip += QLatin1Char('\n') + tr("Working");
        else if (mark == ProjectMark::Activity)
            tip += QLatin1Char('\n') + tr("New messages");
        m_teamTabs->setTabToolTip(t, tip);
    }
    m_teamTabs->setCurrentIndex(m_notStartedFor.isEmpty() ? static_cast<int>(tabSlots.indexOf(m_current))
                                                          : static_cast<int>(participants.indexOf(m_notStartedFor)));
}

void AiAgentDock::onTeamTabChosen(int tab)
{
    if (tab < 0 || tab >= m_teamTabSlots.size())
        return;
    const int slot = m_teamTabSlots.at(tab);
    if (slot >= 0) {
        switchTo(slot);
        focusCurrentComposer(); // only user clicks reach here (refreshes block signals)
    } else {
        showNotStarted(m_teamTabParticipants.at(tab));
    }
}

void AiAgentDock::focusCurrentComposer()
{
    if (m_pages && m_pages->currentWidget() != m_stack)
        return;
    if (Slot *slot = currentSlot(); slot && slot->view)
        slot->view->focusComposer();
}

void AiAgentDock::onHostTabClicked(int index)
{
    int mine = -1;
    if (hostTabBar(&mine) != sender() || index != mine)
        return;
    // The click switches the dock tab after this signal: focus once it shows.
    QTimer::singleShot(0, this, [this]() { focusCurrentComposer(); });
}

void AiAgentDock::showNotStarted(const QString &participant)
{
    if (!m_notStartedPage) {
        m_notStartedPage = new QWidget(m_pages);
        auto *layout = new QVBoxLayout(m_notStartedPage);
        layout->setContentsMargins(16, 16, 16, 16);
        layout->addStretch(1);
        m_notStartedText = new QLabel(m_notStartedPage);
        m_notStartedText->setWordWrap(true);
        m_notStartedText->setAlignment(Qt::AlignCenter);
        m_notStartedText->setTextFormat(Qt::PlainText);
        m_notStartedText->setTextInteractionFlags(Qt::TextSelectableByMouse);
        layout->addWidget(m_notStartedText);
        layout->addStretch(2);
        m_pages->addWidget(m_notStartedPage);
    }
    const AcpTeam::Definition team = AcpTeam::fromJson(teamOfRun(m_teamTabRun));
    QString text = tr("%1 has not started yet.").arg(participant) + QStringLiteral("\n\n")
        + tr("It starts the first time the orchestrator sends it a message.");
    if (const AcpTeam::Member *member = AcpTeam::member(team, participant); member && !member->job.trimmed().isEmpty())
        text += QStringLiteral("\n\n") + tr("Job:") + QLatin1Char('\n') + member->job.trimmed();
    m_notStartedText->setText(text);
    m_notStartedFor = participant;
    m_pages->setCurrentWidget(m_notStartedPage);
    pushStripSnapshots();
}

void AiAgentDock::markSessionUnattended(const QString &sessionId)
{
    if (Slot *slot = slotById(sessionId); slot && slot->view)
        slot->view->setScheduledUnattended(true);
}

bool AiAgentDock::attachGoalAgent(GoalAgent *goal, const QString &sessionId)
{
    if (!goal)
        return false;
    Slot *slot = sessionId.isEmpty() ? currentSlot() : slotById(sessionId);
    if (!slot)
        return false;
    if (slot->goal && slot->goal->status() == GoalAgent::Active)
        return false;

    if (slot->goal) {
        slot->goal->deleteLater();
        slot->goal = nullptr;
    }

    slot->goal = goal;
    goal->setParent(this);

    if (m_agentManager) {
        goal->setSessionRestarter([mgr = m_agentManager](const QString &oldId) {
            GoalAgent::RestartedSession out;
            out.sessionId = mgr->restartSession(oldId);
            if (out.sessionId.isEmpty())
                return out;
            out.connection = mgr->connectionFor(out.sessionId);
            out.model = mgr->modelFor(out.sessionId);
            return out;
        });
    }

    // View survives rebind(); QPointer drops if the slot is destroyed.
    QPointer<AcpSessionView> view = slot->view;
    goal->setTargetPromptDecorator([view](const QString &text) {
        if (!view)
            return text;
        return view->applyNewWorktreeInstruction(text);
    });
    goal->setTargetHoldProbe([view]() { return view && view->holdsGoalEvaluation(); });
    QPointer<GoalAgent> goalPtr = goal;
    connect(goal, &GoalAgent::goalFollowUpQueued, this, [view, goalPtr](const QString &text) {
        if (view) {
            view->enqueueFollowUp(text, true);
            return;
        }
        if (goalPtr)
            goalPtr->noteDeferredGoalDropped();
    });

    const QString sid = slot->sessionId;
    connect(slot->goal, &GoalAgent::debugLogEntry, this, [this](const QString &entry) {
        m_goalDebugLog.append(entry);
        emit goalDebugLogAppended(entry);
    });
    connect(slot->goal, &GoalAgent::statusChanged, this, [this, sid](GoalAgent::Status s) {
        Slot *target = slotById(sid);
        if (!target)
            return;
        switch (s) {
        case GoalAgent::Active:
            if (target->view && target->goal) {
                target->view->setGoalActive(
                    target->goal->currentCriterionIndex() + 1,
                    target->goal->criteria().size(),
                    0, target->goal->maxIterations());
            }
            if (target->model)
                target->model->appendSystemMessage(tr("⟡ Goal started"));
            break;
        case GoalAgent::Achieved:
            if (target->view)
                target->view->setGoalTerminal(tr("Goal achieved"));
            if (target->model) {
                target->model->appendSystemMessage(
                    tr("✓ Goal achieved: %1").arg(
                        target->goal ? target->goal->lastActionText() : QString()),
                    QLatin1String(kAcpMarkerGoalAchieved));
            }
            break;
        case GoalAgent::Cancelled: {
            const QString handback = target->goal ? target->goal->lastActionText() : QString();
            const bool unmet = GoalActionParser::isUnmetComplete(handback);
            if (target->view)
                target->view->setGoalTerminal(tr("Goal stopped"));
            if (target->model) {
                target->model->appendSystemMessage(unmet
                    ? tr("⊘ Goal stopped, criterion unmet: %1").arg(handback)
                    : tr("⊘ Goal cancelled"));
            }
            break;
        }
        case GoalAgent::Failed:
            if (target->view)
                target->view->setGoalTerminal(tr("Goal failed"));
            if (target->model) {
                const QString reason = target->goal ? target->goal->lastActionText() : QString();
                target->model->appendSystemMessage(reason.isEmpty()
                    ? tr("✗ Goal failed")
                    : tr("✗ Goal failed: %1").arg(reason));
            }
            break;
        default:
            break;
        }
        syncSlotBusy(*target);
    });
    connect(slot->goal, &GoalAgent::iterationChanged, this, [this, sid](int critIdx, int iter) {
        Slot *target = slotById(sid);
        if (!target || !target->model)
            return;
        target->model->appendSystemMessage(tr("⟡ Goal: criterion %1, iteration %2/%3")
            .arg(critIdx + 1).arg(iter).arg(target->goal ? target->goal->maxIterations() : 0));
        if (target->view && target->goal) {
            target->view->setGoalActive(
                critIdx + 1,
                target->goal->criteria().size(),
                iter, target->goal->maxIterations());
        }
    });
    connect(slot->goal, &GoalAgent::criterionAdvanced, this, [this, sid](int newIdx) {
        Slot *target = slotById(sid);
        if (!target || !target->model)
            return;
        target->model->appendSystemMessage(tr("⟡ Goal: advancing to criterion %1/%2")
            .arg(newIdx + 1).arg(target->goal ? target->goal->criteria().size() : 0));
        if (target->view && target->goal) {
            target->view->setGoalActive(
                newIdx + 1,
                target->goal->criteria().size(),
                0, target->goal->maxIterations());
        }
    });
    return true;
}

void AiAgentDock::sendWithGoal()
{
    Slot *slot = slotForView(qobject_cast<AcpSessionView *>(sender()));
    if (!slot)
        slot = currentSlot();
    if (!slot)
        return;

    const QString id = slot->sessionId;
    if (slot->goal && slot->goal->status() == GoalAgent::Active) {
        QMessageBox::information(this, tr("Send with Goal"),
                                 tr("A goal is already active on this session. "
                                    "Stop the current goal before starting a new one."));
        return;
    }

    SendWithGoalDialog dlg(m_registry, m_appSettings, this);
    const bool remote = slot->connection && slot->connection->executionContext()
        && slot->connection->executionContext()->isRemote();
    if (ProjectGoalPresets::projectScopeAvailable(m_workingDirectory, remote))
        dlg.setProjectRoot(m_workingDirectory);
    if (dlg.exec() != QDialog::Accepted)
        return;

    const auto res = dlg.goalResult();
    if (res.successCriteriaList.isEmpty())
        return;
    if (const QString error = startGoal(id, res); !error.isEmpty())
        QMessageBox::information(this, tr("Send with Goal"), error);
}

QString AiAgentDock::startGoal(const QString &id, const SendWithGoalResult &res)
{
    Slot *slot = slotById(id);
    if (!slot)
        return tr("The session is gone.");
    if (slot->goal && slot->goal->status() == GoalAgent::Active)
        return tr("A goal is already active on this session. Stop the current goal before starting a new one.");
    if (res.successCriteriaList.isEmpty())
        return tr("The goal has no success criteria.");

    // Peek first so Attach leaves the composer intact (no stacked send, no
    // dropped follow-up text/images while a turn is in flight).
    QString composerText;
    QVector<QPair<QByteArray, QString>> composerImages;
    if (slot->view) {
        composerText = slot->view->peekInputText();
        composerImages = slot->view->peekInputImages();
    }
    const bool hasComposer = !composerText.isEmpty() || !composerImages.isEmpty();
    const bool processing = slot->model && slot->model->isProcessing();
    const bool hasHistory = slot->model && !slot->model->isEmpty();
    const auto action = GoalAgent::launchAction(hasComposer, hasHistory, processing);
    if (action == GoalAgent::LaunchAction::NeedComposer)
        return tr("Type a message before sending with a goal.");

    const bool attach = action == GoalAgent::LaunchAction::Attach;
    if (res.useNativeGoal) {
        const QStringList goalCommands = GoalAgent::nativeGoalCommands(res.successCriteriaList);
        if (goalCommands.isEmpty())
            return tr("The goal has no success criteria.");
        if (!attach && slot->view) {
            composerText = slot->view->takeInputText();
            composerImages = slot->view->takeInputImages();
        }
        Slot *live = slotById(id);
        if (!live || !live->connection || !live->model) {
            if (!attach) {
                live = slotById(id);
                if (live && live->view)
                    live->view->insertTextToInput(composerText);
            }
            return tr("The session has no agent connection.");
        }
        live->nativeAutoCompact = res.autoCompact;
        if (!attach) {
            QList<QPair<QByteArray, QString>> imageList;
            imageList.reserve(composerImages.size());
            for (const auto &p : composerImages)
                imageList.append(p);
            if (live->view)
                live->view->noteUserSend();
            live->model->appendUserMessage(composerText, composerImages);
            const QString wireText = live->view
                                         ? live->view->applyNewWorktreeInstruction(composerText)
                                         : composerText;
            live->connection->sendPrompt(wireText, imageList);
        }
        // Re-read processing each command: SendNow opens a turn, so the next
        // /goal must queue instead of stopping that turn.
        for (const QString &goalCommand : goalCommands) {
            if (GoalAgent::mustQueueGoalFollowUp(live->model->isProcessing(),
                                                 live->model->agentAdvertisesGoalCommand(),
                                                 goalCommand)) {
                if (live->view)
                    live->view->enqueueFollowUp(goalCommand, false);
                continue;
            }
            live->model->appendUserMessage(goalCommand, {});
            const QString wireGoal = live->view
                                         ? live->view->applyNewWorktreeInstruction(goalCommand)
                                         : goalCommand;
            live->connection->sendSidePrompt(wireGoal);
        }
        emit inputFocused();
        return QString();
    }

    if (!attach && slot->view) {
        composerText = slot->view->takeInputText();
        composerImages = slot->view->takeInputImages();
    }

    auto *goal = new GoalAgent(m_agentManager, m_appSettings, this);
    goal->setTargetSession(slot->connection, slot->model);
    attachGoalAgent(goal, id);

    GoalAgent::StartRequest req;
    req.targetSessionId = id;
    req.successCriteriaList = res.successCriteriaList;
    req.agentId = res.agentId;
    req.maxIterations = res.maxIterations;
    req.promptTemplateId = res.promptTemplateId;
    req.autoCompact = res.autoCompact;
    req.prefixGoal = res.prefixGoal;
    req.originalUserMessage = attach ? QString() : composerText;
    req.attachToExistingConversation = attach;

    Slot *attached = slotById(id);
    if (!attached || !attached->goal || !attached->goal->start(req)) {
        attached = slotById(id);
        if (attached && attached->goal) {
            attached->goal->deleteLater();
            attached->goal = nullptr;
        }
        if (!attach) {
            attached = slotById(id);
            if (attached && attached->view)
                attached->view->insertTextToInput(composerText);
        }
        return tr("Failed to start goal. Check that the target session "
                  "is connected and the goal-agent is available.");
    }

    if (attach) {
        emit inputFocused();
        return QString();
    }

    QList<QPair<QByteArray, QString>> imageList;
    imageList.reserve(composerImages.size());
    for (const auto &p : composerImages)
        imageList.append(p);
    if (attached->view)
        attached->view->noteUserSend();
    attached->model->appendUserMessage(composerText, composerImages);
    const QString wireText = attached->view
                                 ? attached->view->applyNewWorktreeInstruction(composerText)
                                 : composerText;
    attached->connection->sendPrompt(wireText, imageList);
    if (res.prefixGoal && attached->goal)
        attached->goal->sendFirstCriterionGoal();
    emit inputFocused();
    return QString();
}
