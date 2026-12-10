/*
 * This file is part of Notepad Next.
 * Copyright 2026 NotepadAI contributors
 *
 * Notepad Next is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#ifndef ACP_TEAM_REGISTRY_H
#define ACP_TEAM_REGISTRY_H

#include <QObject>
#include <QVector>

#include "AcpTeam.h"

class ApplicationSettings;

// The saved teams (AI Agents > Teams), in menu order. Persisted as
// `Ai/Teams` = {"version": 1, "teams": [...]}. A running team run keeps its
// own snapshot, so edits here never reach it.
class AcpTeamRegistry : public QObject
{
    Q_OBJECT

public:
    static constexpr const char *kSettingsKey = "Ai/Teams";

    explicit AcpTeamRegistry(ApplicationSettings *settings, QObject *parent = nullptr);

    const QVector<AcpTeam::Definition> &teams() const { return m_teams; }
    bool contains(const QString &id) const { return indexOf(id) >= 0; }
    // Empty id when unknown.
    AcpTeam::Definition team(const QString &id) const;
    // A team whose name is `name` (case-insensitive), other than `exceptId`.
    bool nameTaken(const QString &name, const QString &exceptId = QString()) const;

    // `team.id` empty: a fresh id is assigned. Returns the id, empty when the
    // id exists already. No validation: callers check AcpTeam::validate.
    QString addTeam(AcpTeam::Definition team);
    bool updateTeam(const AcpTeam::Definition &team);
    bool removeTeam(const QString &id);
    // Inserts a copy right after `id` named "<name> (copy N)". New id or empty.
    QString cloneTeam(const QString &id);
    // Moves `id` to `toIndex`; false for an unknown id, an index out of range
    // or no move.
    bool moveTeam(const QString &id, int toIndex);

signals:
    void changed();

private:
    void load();
    void persist();
    int indexOf(const QString &id) const;

    ApplicationSettings *m_settings;
    QVector<AcpTeam::Definition> m_teams;
};

#endif // ACP_TEAM_REGISTRY_H
