/*
 * This file is part of Notepad Next.
 * Copyright 2026 NotepadAI contributors
 *
 * Notepad Next is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#ifndef ACP_TEAM_SETTINGS_PAGE_H
#define ACP_TEAM_SETTINGS_PAGE_H

#include <QHash>
#include <QIcon>
#include <QSet>
#include <QVector>
#include <QWidget>

#include "AcpTeam.h"

class AcpAgentManager;
class AcpAgentRegistry;
class AcpTeamRegistry;
class QComboBox;
class QFrame;
class QLabel;
class QLineEdit;
class QListWidget;
class QListWidgetItem;
class QPlainTextEdit;
class QPushButton;
class QScrollArea;
class QSpinBox;
class QStackedWidget;
class QTimer;
class QToolButton;
class QVBoxLayout;

// The "Teams" tab of the AI Agents dialog (GLOSSARY "Team"): the team list on
// the left (order = the Start team menu; each row says whether the team can
// start), the selected team on the right in three sections (team, members as
// editable cards, advanced). With no team it shows a "Create a team" page.
// Every edit is saved (typing once it pauses); a problem shows in a banner
// under the editor and keeps the team from starting (a duplicate team name is
// never saved). Each participant can start on a chosen model and effort; the
// choices come from Fetch models (AcpAgentManager::fetchModelCatalog), which
// starts the agent briefly with no session of the user's.
class AcpTeamSettingsPage : public QWidget
{
    Q_OBJECT

public:
    // `models` lists what an agent offers (null: only "Agent default" and saved values).
    AcpTeamSettingsPage(AcpTeamRegistry *teams, AcpAgentRegistry *agents, AcpAgentManager *models = nullptr,
                        QWidget *parent = nullptr);
    ~AcpTeamSettingsPage() override;

    // The team the editor shows (empty = none).
    QString currentTeamId() const;
    void selectTeam(const QString &id);

protected:
    void changeEvent(QEvent *event) override;

private:
    // Model + effort a participant starts on, for the agent in `agent`.
    struct ModelPicker
    {
        QComboBox *agent = nullptr;
        QComboBox *model = nullptr;
        QComboBox *effort = nullptr;
        QPushButton *fetch = nullptr;
        QLabel *status = nullptr; // fetching / why it failed; hidden otherwise
    };

    struct MemberCard
    {
        QFrame *frame = nullptr;
        QLineEdit *name = nullptr;
        QComboBox *agent = nullptr;
        ModelPicker picker;
        QPlainTextEdit *job = nullptr; // several lines
        QToolButton *up = nullptr;
        QToolButton *down = nullptr;
        QToolButton *remove = nullptr;
    };

    QWidget *buildEmptyPage();
    QWidget *buildEditor();
    void addTeam();
    void removeTeam();
    // Rebuilds the list (selecting `selectId`, else the first team) and the editor.
    void reloadList(const QString &selectId);
    void refreshListItem(QListWidgetItem *item, const AcpTeam::Definition &team) const;
    void loadEditor();
    void commit();
    void scheduleSave();
    // Saves text typed since the last save, before the editor changes.
    void flushPendingEdit();
    void showProblem(const QString &problem);
    QString problemOf(const AcpTeam::Definition &team) const;
    void fillAgentCombo(QComboBox *combo, const QString &agentId) const;
    ModelPicker makeModelPicker(QComboBox *agent, QWidget *parent);
    // Fills the combos for the picker's agent, selecting `model` / `effort`.
    void fillModelPicker(const ModelPicker &picker, const QString &model, const QString &effort) const;
    // Re-fills every picker showing `agentId`, keeping its selection.
    void refreshModelPickers(const QString &agentId);
    void fetchModels(const QString &agentId);
    QVector<ModelPicker> modelPickers() const;
    void clearMemberCards();
    void addMemberCard(const AcpTeam::Member &member);
    void addMember();
    void removeMember(QFrame *card);
    void moveMember(QFrame *card, int delta);
    int cardIndex(const QFrame *card) const;
    void updateCardButtons();
    void updateButtons();
    void applyPalette();
    void fitInstructions();
    AcpTeam::Definition editedTeam() const;

    AcpTeamRegistry *m_teams;
    AcpAgentRegistry *m_agents;
    AcpAgentManager *m_models;
    QSet<QString> m_fetching;              // agent ids whose catalog is being fetched
    QHash<QString, QString> m_fetchErrors; // agent id -> why its last fetch failed
    QList<QLabel *> m_mutedLabels;
    QList<QLabel *> m_headings;
    QLabel *m_hint = nullptr;
    QWidget *m_listPane = nullptr;
    QListWidget *m_list = nullptr;
    QPushButton *m_addTeam = nullptr;
    QPushButton *m_cloneTeam = nullptr;
    QPushButton *m_removeTeam = nullptr;
    QStackedWidget *m_stack = nullptr;
    QWidget *m_emptyPage = nullptr;
    QPushButton *m_emptyCreate = nullptr;
    QWidget *m_editorPage = nullptr;
    QScrollArea *m_scroll = nullptr;
    // Event filter: the wheel over a combo or spin box scrolls the page instead.
    QObject *m_wheelGuard = nullptr;
    QLineEdit *m_name = nullptr;
    QComboBox *m_orchestrator = nullptr;
    ModelPicker m_orchestratorPicker;
    QPlainTextEdit *m_instructions = nullptr;
    QSpinBox *m_notifyEvery = nullptr;
    QVBoxLayout *m_cardLayout = nullptr;
    QVector<MemberCard> m_cards;
    QLabel *m_noMembers = nullptr;
    QPushButton *m_addMember = nullptr;
    QLabel *m_problem = nullptr;
    QTimer *m_saveTimer = nullptr;
    // Tinted with ButtonText; rebuilt on PaletteChange.
    QIcon m_iconUp;
    QIcon m_iconDown;
    QIcon m_iconRemove;
    QIcon m_iconAdd;
    QString m_editorTeamId; // the team loadEditor showed
    bool m_loading = false;
    bool m_committing = false;
};

#endif // ACP_TEAM_SETTINGS_PAGE_H
