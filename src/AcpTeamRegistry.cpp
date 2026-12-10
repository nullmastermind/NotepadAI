/*
 * This file is part of Notepad Next.
 * Copyright 2026 NotepadAI contributors
 *
 * Notepad Next is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#include "AcpTeamRegistry.h"

#include "ApplicationSettings.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QUuid>

namespace {
constexpr int kVersion = 1;
}

AcpTeamRegistry::AcpTeamRegistry(ApplicationSettings *settings, QObject *parent)
    : QObject(parent)
    , m_settings(settings)
{
    load();
}

void AcpTeamRegistry::load()
{
    m_teams.clear();
    if (!m_settings)
        return;
    const QByteArray json = m_settings->value(QLatin1String(kSettingsKey)).toString().toUtf8();
    const QJsonObject root = QJsonDocument::fromJson(json).object();
    for (const auto &v : root.value(QStringLiteral("teams")).toArray()) {
        AcpTeam::Definition team = AcpTeam::fromJson(v.toObject());
        if (!team.id.isEmpty() && indexOf(team.id) < 0)
            m_teams.append(std::move(team));
    }
}

void AcpTeamRegistry::persist()
{
    if (m_settings) {
        QJsonArray teams;
        for (const AcpTeam::Definition &team : std::as_const(m_teams))
            teams.append(AcpTeam::toJson(team));
        const QJsonObject root{{QStringLiteral("version"), kVersion}, {QStringLiteral("teams"), teams}};
        m_settings->setValue(QLatin1String(kSettingsKey),
                             QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Compact)));
    }
    emit changed();
}

int AcpTeamRegistry::indexOf(const QString &id) const
{
    if (id.isEmpty())
        return -1;
    for (int i = 0; i < m_teams.size(); ++i) {
        if (m_teams.at(i).id == id)
            return i;
    }
    return -1;
}

AcpTeam::Definition AcpTeamRegistry::team(const QString &id) const
{
    const int i = indexOf(id);
    return i < 0 ? AcpTeam::Definition{} : m_teams.at(i);
}

bool AcpTeamRegistry::nameTaken(const QString &name, const QString &exceptId) const
{
    const QString wanted = name.trimmed();
    for (const AcpTeam::Definition &team : m_teams) {
        if (team.id != exceptId && team.name.trimmed().compare(wanted, Qt::CaseInsensitive) == 0)
            return true;
    }
    return false;
}

QString AcpTeamRegistry::addTeam(AcpTeam::Definition team)
{
    if (team.id.isEmpty())
        team.id = QStringLiteral("team:") + QUuid::createUuid().toString(QUuid::WithoutBraces);
    if (indexOf(team.id) >= 0)
        return QString();
    const QString id = team.id;
    m_teams.append(std::move(team));
    persist();
    return id;
}

bool AcpTeamRegistry::updateTeam(const AcpTeam::Definition &team)
{
    const int i = indexOf(team.id);
    if (i < 0)
        return false;
    m_teams[i] = team;
    persist();
    return true;
}

bool AcpTeamRegistry::removeTeam(const QString &id)
{
    const int i = indexOf(id);
    if (i < 0)
        return false;
    m_teams.removeAt(i);
    persist();
    return true;
}

QString AcpTeamRegistry::cloneTeam(const QString &id)
{
    const int i = indexOf(id);
    if (i < 0)
        return QString();
    AcpTeam::Definition copy = m_teams.at(i);
    copy.id = QStringLiteral("team:") + QUuid::createUuid().toString(QUuid::WithoutBraces);
    const QString base = copy.name.trimmed();
    for (int n = 1;; ++n) {
        const QString candidate = n == 1 ? tr("%1 (copy)").arg(base) : tr("%1 (copy %2)").arg(base).arg(n);
        if (!nameTaken(candidate)) {
            copy.name = candidate;
            break;
        }
    }
    m_teams.insert(i + 1, copy);
    persist();
    return copy.id;
}

bool AcpTeamRegistry::moveTeam(const QString &id, int toIndex)
{
    const int from = indexOf(id);
    if (from < 0 || toIndex < 0 || toIndex >= m_teams.size() || from == toIndex)
        return false;
    m_teams.move(from, toIndex);
    persist();
    return true;
}
