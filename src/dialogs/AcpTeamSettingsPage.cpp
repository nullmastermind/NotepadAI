/*
 * This file is part of Notepad Next.
 * Copyright 2026 NotepadAI contributors
 *
 * Notepad Next is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#include "AcpTeamSettingsPage.h"

#include "AcpAgentRegistry.h"
#include "AcpTeamRegistry.h"

#include <QComboBox>
#include <QEvent>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QTableWidget>
#include <QTimer>
#include <QVBoxLayout>

namespace {

enum MemberColumn : int { ColName = 0, ColAgent = 1, ColJob = 2 };

QPushButton *makeButton(const QString &text, const QString &tip, QWidget *parent)
{
    auto *b = new QPushButton(text, parent);
    b->setToolTip(tip);
    b->setAutoDefault(false);
    return b;
}

} // namespace

AcpTeamSettingsPage::AcpTeamSettingsPage(AcpTeamRegistry *teams, AcpAgentRegistry *agents, QWidget *parent)
    : QWidget(parent)
    , m_teams(teams)
    , m_agents(agents)
{
    auto *root = new QVBoxLayout(this);
    root->setSpacing(8);

    m_hint = new QLabel(tr("A team is an orchestrator and members that message each other. Members open when "
                           "they get their first message. Teams appear in this order in Start Team; drag a row "
                           "to reorder."),
                        this);
    m_hint->setWordWrap(true);
    root->addWidget(m_hint);

    auto *row = new QHBoxLayout;
    row->setSpacing(8);
    root->addLayout(row, 1);

    // Team list + its buttons.
    auto *listColumn = new QVBoxLayout;
    listColumn->setSpacing(6);
    m_list = new QListWidget(this);
    m_list->setObjectName(QStringLiteral("teamList"));
    m_list->setSelectionMode(QAbstractItemView::SingleSelection);
    m_list->setDragDropMode(QAbstractItemView::InternalMove);
    m_list->setDefaultDropAction(Qt::MoveAction);
    m_list->setMaximumWidth(220);
    listColumn->addWidget(m_list, 1);
    auto *listButtons = new QHBoxLayout;
    listButtons->setSpacing(4);
    m_addTeam = makeButton(tr("Add"), tr("Add a team"), this);
    m_cloneTeam = makeButton(tr("Clone"), tr("Duplicate the selected team"), this);
    m_removeTeam = makeButton(tr("Remove"), tr("Remove the selected team"), this);
    listButtons->addWidget(m_addTeam);
    listButtons->addWidget(m_cloneTeam);
    listButtons->addWidget(m_removeTeam);
    listColumn->addLayout(listButtons);
    row->addLayout(listColumn);

    // Editor.
    m_editor = new QWidget(this);
    auto *editorLayout = new QVBoxLayout(m_editor);
    editorLayout->setContentsMargins(0, 0, 0, 0);
    editorLayout->setSpacing(6);
    auto *form = new QFormLayout;
    form->setHorizontalSpacing(8);
    form->setVerticalSpacing(6);
    m_name = new QLineEdit(m_editor);
    m_orchestrator = new QComboBox(m_editor);
    m_orchestrator->setToolTip(tr("The agent that runs the orchestrator, the session you talk to"));
    m_instructions = new QPlainTextEdit(m_editor);
    m_instructions->setPlaceholderText(
        tr("How the team works, for the orchestrator: who does what, when to check with you…"));
    m_instructions->setTabChangesFocus(true);
    m_instructions->setMinimumHeight(70);
    m_notifyEvery = new QSpinBox(m_editor);
    m_notifyEvery->setRange(0, AcpTeam::kMaxNotifyEvery);
    m_notifyEvery->setSpecialValueText(tr("Off"));
    m_notifyEvery->setSuffix(tr(" messages"));
    m_notifyEvery->setToolTip(tr("Every this many team messages since you last typed, the orchestrator gets a "
                                 "note with who messaged whom (0 = off). Nothing is paused."));
    form->addRow(tr("Name:"), m_name);
    form->addRow(tr("Orchestrator:"), m_orchestrator);
    form->addRow(tr("Instructions:"), m_instructions);
    form->addRow(tr("Notify orchestrator every:"), m_notifyEvery);
    editorLayout->addLayout(form);

    auto *membersLabel = new QLabel(tr("Members:"), m_editor);
    editorLayout->addWidget(membersLabel);
    auto *membersRow = new QHBoxLayout;
    membersRow->setSpacing(8);
    m_members = new QTableWidget(0, 3, m_editor);
    m_members->setHorizontalHeaderLabels({tr("Name"), tr("Agent"), tr("Job")});
    m_members->horizontalHeader()->setSectionResizeMode(ColName, QHeaderView::Interactive);
    m_members->horizontalHeader()->setSectionResizeMode(ColAgent, QHeaderView::Interactive);
    m_members->horizontalHeader()->setSectionResizeMode(ColJob, QHeaderView::Stretch);
    m_members->setColumnWidth(ColName, 110);
    m_members->setColumnWidth(ColAgent, 150);
    m_members->verticalHeader()->hide();
    m_members->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_members->setSelectionMode(QAbstractItemView::SingleSelection);
    m_members->setToolTip(tr("Name: a-z, 0-9, _ or -, at most %1 characters. Job: what the member does; "
                             "everyone in the team sees it.")
                              .arg(AcpTeam::kMaxNameLength));
    membersRow->addWidget(m_members, 1);
    auto *memberButtons = new QVBoxLayout;
    memberButtons->setSpacing(6);
    m_addMember = makeButton(tr("Add"), tr("Add a member"), m_editor);
    m_removeMember = makeButton(tr("Remove"), tr("Remove the selected member"), m_editor);
    m_memberUp = makeButton(tr("Move up"), tr("Move the selected member up"), m_editor);
    m_memberDown = makeButton(tr("Move down"), tr("Move the selected member down"), m_editor);
    memberButtons->addWidget(m_addMember);
    memberButtons->addWidget(m_removeMember);
    memberButtons->addWidget(m_memberUp);
    memberButtons->addWidget(m_memberDown);
    memberButtons->addStretch(1);
    membersRow->addLayout(memberButtons);
    editorLayout->addLayout(membersRow, 1);

    m_problem = new QLabel(m_editor);
    m_problem->setWordWrap(true);
    editorLayout->addWidget(m_problem);
    row->addWidget(m_editor, 1);

    connect(m_list, &QListWidget::currentRowChanged, this, [this]() {
        flushPendingEdit(); // the editor still shows the team being left
        loadEditor();
        updateButtons();
    });
    connect(m_list->model(), &QAbstractItemModel::rowsMoved, this,
            [this](const QModelIndex &, int start, int, const QModelIndex &, int destination) {
                if (m_loading || start < 0 || start >= m_teams->teams().size())
                    return;
                const QString id = m_teams->teams().at(start).id;
                m_committing = true;
                m_teams->moveTeam(id, destination > start ? destination - 1 : destination);
                m_committing = false;
            });
    connect(m_addTeam, &QPushButton::clicked, this, [this]() {
        AcpTeam::Definition team;
        int n = 1;
        do {
            team.name = n == 1 ? tr("New team") : tr("New team %1").arg(n);
            ++n;
        } while (m_teams->nameTaken(team.name));
        team.orchestratorAgentId = m_agents ? m_agents->defaultAgentId() : QString();
        m_committing = true;
        const QString id = m_teams->addTeam(team);
        m_committing = false;
        reloadList();
        selectTeam(id);
        m_name->setFocus();
        m_name->selectAll();
    });
    connect(m_cloneTeam, &QPushButton::clicked, this, [this]() {
        m_committing = true;
        const QString id = m_teams->cloneTeam(currentTeamId());
        m_committing = false;
        reloadList();
        selectTeam(id);
    });
    connect(m_removeTeam, &QPushButton::clicked, this, [this]() {
        const int row = m_list->currentRow();
        m_committing = true;
        m_teams->removeTeam(currentTeamId());
        m_committing = false;
        reloadList();
        if (m_list->count() > 0)
            m_list->setCurrentRow(qMin(row, m_list->count() - 1));
    });

    connect(m_name, &QLineEdit::textEdited, this, &AcpTeamSettingsPage::commit);
    connect(m_orchestrator, qOverload<int>(&QComboBox::activated), this, &AcpTeamSettingsPage::commit);
    // Saving re-serialises every team: typing saves once it pauses.
    m_instructionsSave = new QTimer(this);
    m_instructionsSave->setSingleShot(true);
    m_instructionsSave->setInterval(400);
    connect(m_instructionsSave, &QTimer::timeout, this, &AcpTeamSettingsPage::commit);
    connect(m_instructions, &QPlainTextEdit::textChanged, this, [this]() {
        if (!m_loading)
            m_instructionsSave->start();
    });
    connect(m_notifyEvery, qOverload<int>(&QSpinBox::valueChanged), this, &AcpTeamSettingsPage::commit);
    connect(m_members, &QTableWidget::itemChanged, this, &AcpTeamSettingsPage::commit);
    connect(m_members, &QTableWidget::itemSelectionChanged, this, &AcpTeamSettingsPage::updateButtons);
    connect(m_addMember, &QPushButton::clicked, this, [this]() {
        AcpTeam::Member member;
        const QStringList taken = [this]() {
            QStringList names;
            for (const AcpTeam::Member &m : editedTeam().members)
                names.append(m.name);
            return names;
        }();
        int n = m_members->rowCount() + 1;
        do {
            member.name = QStringLiteral("member%1").arg(n++);
        } while (taken.contains(member.name));
        member.agentId = m_agents ? m_agents->defaultAgentId() : QString();
        m_loading = true;
        addMemberRow(member);
        m_loading = false;
        commit();
        m_members->setCurrentCell(m_members->rowCount() - 1, ColName);
        m_members->editItem(m_members->item(m_members->rowCount() - 1, ColName));
    });
    connect(m_removeMember, &QPushButton::clicked, this, [this]() {
        const int row = m_members->currentRow();
        if (row < 0)
            return;
        m_members->removeRow(row);
        commit();
        updateButtons();
    });
    connect(m_memberUp, &QPushButton::clicked, this, [this]() { moveMember(-1); });
    connect(m_memberDown, &QPushButton::clicked, this, [this]() { moveMember(1); });

    if (m_teams) {
        connect(m_teams, &AcpTeamRegistry::changed, this, [this]() {
            if (m_committing)
                return;
            flushPendingEdit();
            const QString id = currentTeamId();
            reloadList();
            selectTeam(id);
        });
    }
    if (m_agents) {
        // Agent combos list the agents; a removed one shows up as a problem.
        connect(m_agents, &AcpAgentRegistry::changed, this, [this]() { loadEditor(); });
    }

    applyMutedPalette();
    reloadList();
    if (m_list->count() > 0)
        m_list->setCurrentRow(0);
    loadEditor();
    updateButtons();
}

AcpTeamSettingsPage::~AcpTeamSettingsPage()
{
    flushPendingEdit(); // the dialog closed while typing pauses
}

QString AcpTeamSettingsPage::currentTeamId() const
{
    const QListWidgetItem *item = m_list->currentItem();
    return item ? item->data(Qt::UserRole).toString() : QString();
}

void AcpTeamSettingsPage::selectTeam(const QString &id)
{
    for (int i = 0; i < m_list->count(); ++i) {
        if (m_list->item(i)->data(Qt::UserRole).toString() == id) {
            m_list->setCurrentRow(i);
            return;
        }
    }
}

void AcpTeamSettingsPage::changeEvent(QEvent *event)
{
    QWidget::changeEvent(event);
    if (event->type() == QEvent::PaletteChange)
        applyMutedPalette();
}

void AcpTeamSettingsPage::applyMutedPalette()
{
    QPalette pal = m_hint->palette();
    pal.setColor(QPalette::WindowText, palette().color(QPalette::PlaceholderText));
    m_hint->setPalette(pal);
}

void AcpTeamSettingsPage::reloadList()
{
    m_loading = true;
    const QSignalBlocker blocker(m_list);
    m_list->clear();
    for (const AcpTeam::Definition &team : m_teams->teams()) {
        auto *item = new QListWidgetItem(team.name, m_list);
        item->setData(Qt::UserRole, team.id);
    }
    m_loading = false;
    loadEditor();
    updateButtons();
}

void AcpTeamSettingsPage::fillAgentCombo(QComboBox *combo, const QString &agentId) const
{
    const QSignalBlocker blocker(combo);
    combo->clear();
    if (m_agents) {
        for (const AcpAgentDefinition &agent : m_agents->agents())
            combo->addItem(agent.name, agent.id);
    }
    int index = combo->findData(agentId);
    if (index < 0 && !agentId.isEmpty()) {
        combo->addItem(tr("%1 (removed)").arg(agentId), agentId);
        index = combo->count() - 1;
    }
    combo->setCurrentIndex(index);
}

void AcpTeamSettingsPage::addMemberRow(const AcpTeam::Member &member)
{
    const int row = m_members->rowCount();
    m_members->insertRow(row);
    m_members->setItem(row, ColName, new QTableWidgetItem(member.name));
    m_members->setItem(row, ColJob, new QTableWidgetItem(member.job));
    auto *combo = new QComboBox(m_members);
    fillAgentCombo(combo, member.agentId);
    connect(combo, qOverload<int>(&QComboBox::activated), this, &AcpTeamSettingsPage::commit);
    m_members->setCellWidget(row, ColAgent, combo);
}

void AcpTeamSettingsPage::loadEditor()
{
    if (m_instructionsSave)
        m_instructionsSave->stop();
    const QString id = currentTeamId();
    m_editorTeamId = id;
    m_editor->setEnabled(!id.isEmpty());
    const AcpTeam::Definition team = m_teams->team(id);
    m_loading = true;
    {
        const QSignalBlocker b1(m_name);
        const QSignalBlocker b2(m_instructions);
        const QSignalBlocker b3(m_notifyEvery);
        const QSignalBlocker b4(m_members);
        m_name->setText(team.name);
        fillAgentCombo(m_orchestrator, team.orchestratorAgentId);
        if (m_instructions->toPlainText() != team.instructions)
            m_instructions->setPlainText(team.instructions);
        m_notifyEvery->setValue(id.isEmpty() ? AcpTeam::kDefaultNotifyEvery : team.notifyEvery);
        m_members->setRowCount(0);
        for (const AcpTeam::Member &member : team.members)
            addMemberRow(member);
    }
    m_loading = false;
    if (id.isEmpty())
        m_problem->clear();
    else
        refreshProblem(team);
}

AcpTeam::Definition AcpTeamSettingsPage::editedTeam() const
{
    AcpTeam::Definition team = m_teams->team(m_editorTeamId);
    team.name = m_name->text().trimmed();
    team.orchestratorAgentId = m_orchestrator->currentData().toString();
    team.instructions = m_instructions->toPlainText();
    team.notifyEvery = m_notifyEvery->value();
    team.members.clear();
    for (int row = 0; row < m_members->rowCount(); ++row) {
        AcpTeam::Member member;
        if (const QTableWidgetItem *name = m_members->item(row, ColName))
            member.name = name->text().trimmed();
        if (const QTableWidgetItem *job = m_members->item(row, ColJob))
            member.job = job->text();
        if (const auto *combo = qobject_cast<QComboBox *>(m_members->cellWidget(row, ColAgent)))
            member.agentId = combo->currentData().toString();
        team.members.append(member);
    }
    return team;
}

void AcpTeamSettingsPage::flushPendingEdit()
{
    if (m_instructionsSave && m_instructionsSave->isActive())
        commit();
}

void AcpTeamSettingsPage::commit()
{
    if (m_instructionsSave)
        m_instructionsSave->stop();
    if (m_loading || m_editorTeamId.isEmpty() || !m_teams->contains(m_editorTeamId))
        return;
    AcpTeam::Definition team = editedTeam();
    if (team.name.isEmpty() || m_teams->nameTaken(team.name, team.id)) {
        // Keep the saved name; say why.
        const AcpTeam::Definition saved = m_teams->team(team.id);
        m_problem->setText(team.name.isEmpty() ? tr("The team has no name.")
                                               : tr("Another team is named \"%1\".").arg(team.name));
        team.name = saved.name;
    }
    m_committing = true;
    m_teams->updateTeam(team);
    m_committing = false;
    for (int i = 0; i < m_list->count(); ++i) {
        if (m_list->item(i)->data(Qt::UserRole).toString() == team.id) {
            m_list->item(i)->setText(team.name);
            break;
        }
    }
    const QString typed = m_name->text().trimmed();
    if (!typed.isEmpty() && !m_teams->nameTaken(typed, team.id))
        refreshProblem(team);
}

void AcpTeamSettingsPage::refreshProblem(const AcpTeam::Definition &team)
{
    AcpAgentRegistry *agents = m_agents;
    const QString problem = AcpTeam::validate(team, [agents](const QString &id) {
        return !agents || agents->contains(id);
    });
    m_problem->setText(problem.isEmpty() ? QString() : tr("Cannot start: %1").arg(problem));
}

void AcpTeamSettingsPage::moveMember(int delta)
{
    const int row = m_members->currentRow();
    const int target = row + delta;
    if (row < 0 || target < 0 || target >= m_members->rowCount())
        return;
    AcpTeam::Definition team = editedTeam();
    team.members.move(row, target);
    m_committing = true;
    m_teams->updateTeam(team);
    m_committing = false;
    loadEditor();
    m_members->setCurrentCell(target, ColName);
}

void AcpTeamSettingsPage::updateButtons()
{
    const bool hasTeam = !currentTeamId().isEmpty();
    m_cloneTeam->setEnabled(hasTeam);
    m_removeTeam->setEnabled(hasTeam);
    const int row = m_members->currentRow();
    m_removeMember->setEnabled(row >= 0);
    m_memberUp->setEnabled(row > 0);
    m_memberDown->setEnabled(row >= 0 && row + 1 < m_members->rowCount());
}
