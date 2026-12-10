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

#include <QWidget>

#include "AcpTeam.h"

class AcpAgentRegistry;
class AcpTeamRegistry;
class QComboBox;
class QLabel;
class QLineEdit;
class QListWidget;
class QPlainTextEdit;
class QPushButton;
class QSpinBox;
class QTableWidget;
class QTimer;

// The "Teams" tab of the AI Agents dialog (GLOSSARY "Team"): the team list on
// the left (order = the Start team menu), the selected team on the right.
// Every edit is saved at once; a problem shows under the editor and keeps the
// team from starting (a duplicate team name is never saved).
class AcpTeamSettingsPage : public QWidget
{
    Q_OBJECT

public:
    AcpTeamSettingsPage(AcpTeamRegistry *teams, AcpAgentRegistry *agents, QWidget *parent = nullptr);
    ~AcpTeamSettingsPage() override;

    // The team the editor shows (empty = none).
    QString currentTeamId() const;
    void selectTeam(const QString &id);

protected:
    void changeEvent(QEvent *event) override;

private:
    void reloadList();
    void loadEditor();
    void commit();
    // Saves instructions typed since the last save, before the editor changes.
    void flushPendingEdit();
    void refreshProblem(const AcpTeam::Definition &team);
    void fillAgentCombo(QComboBox *combo, const QString &agentId) const;
    void addMemberRow(const AcpTeam::Member &member);
    void moveMember(int delta);
    void updateButtons();
    void applyMutedPalette();
    AcpTeam::Definition editedTeam() const;

    AcpTeamRegistry *m_teams;
    AcpAgentRegistry *m_agents;
    QLabel *m_hint = nullptr;
    QListWidget *m_list = nullptr;
    QPushButton *m_addTeam = nullptr;
    QPushButton *m_cloneTeam = nullptr;
    QPushButton *m_removeTeam = nullptr;
    QWidget *m_editor = nullptr;
    QLineEdit *m_name = nullptr;
    QComboBox *m_orchestrator = nullptr;
    QPlainTextEdit *m_instructions = nullptr;
    QSpinBox *m_notifyEvery = nullptr;
    QTableWidget *m_members = nullptr;
    QPushButton *m_addMember = nullptr;
    QPushButton *m_removeMember = nullptr;
    QPushButton *m_memberUp = nullptr;
    QPushButton *m_memberDown = nullptr;
    QLabel *m_problem = nullptr;
    QTimer *m_instructionsSave = nullptr;
    QString m_editorTeamId; // the team loadEditor showed
    bool m_loading = false;
    bool m_committing = false;
};

#endif // ACP_TEAM_SETTINGS_PAGE_H
