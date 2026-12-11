/*
 * This file is part of Notepad Next.
 * Copyright 2026 NotepadAI contributors
 *
 * Notepad Next is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#include "AcpTeam.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QSet>

#include <algorithm>

namespace AcpTeam {

namespace {

QString tr(const char *text)
{
    return QCoreApplication::translate("AcpTeam", text);
}

} // namespace

QJsonObject toJson(const Definition &team)
{
    QJsonArray members;
    for (const Member &m : team.members) {
        QJsonObject o{{QStringLiteral("name"), m.name},
                      {QStringLiteral("job"), m.job},
                      {QStringLiteral("agent"), m.agentId}};
        if (!m.model.isEmpty())
            o.insert(QStringLiteral("model"), m.model);
        if (!m.effort.isEmpty())
            o.insert(QStringLiteral("effort"), m.effort);
        members.append(o);
    }
    QJsonObject obj{{QStringLiteral("id"), team.id},
                    {QStringLiteral("name"), team.name},
                    {QStringLiteral("instructions"), team.instructions},
                    {QStringLiteral("orchestratorAgent"), team.orchestratorAgentId},
                    {QStringLiteral("notifyEvery"), team.notifyEvery},
                    {QStringLiteral("members"), members}};
    if (!team.orchestratorModel.isEmpty())
        obj.insert(QStringLiteral("orchestratorModel"), team.orchestratorModel);
    if (!team.orchestratorEffort.isEmpty())
        obj.insert(QStringLiteral("orchestratorEffort"), team.orchestratorEffort);
    return obj;
}

Definition fromJson(const QJsonObject &obj)
{
    Definition team;
    team.id = obj.value(QStringLiteral("id")).toString();
    team.name = obj.value(QStringLiteral("name")).toString();
    team.instructions = obj.value(QStringLiteral("instructions")).toString();
    team.orchestratorAgentId = obj.value(QStringLiteral("orchestratorAgent")).toString();
    team.orchestratorModel = obj.value(QStringLiteral("orchestratorModel")).toString();
    team.orchestratorEffort = obj.value(QStringLiteral("orchestratorEffort")).toString();
    team.notifyEvery = std::clamp(obj.value(QStringLiteral("notifyEvery")).toInt(kDefaultNotifyEvery), 0,
                                  kMaxNotifyEvery);
    const QJsonArray members = obj.value(QStringLiteral("members")).toArray();
    team.members.reserve(members.size());
    for (const auto &v : members) {
        const QJsonObject o = v.toObject();
        team.members.append({o.value(QStringLiteral("name")).toString(),
                             o.value(QStringLiteral("job")).toString(),
                             o.value(QStringLiteral("agent")).toString(),
                             o.value(QStringLiteral("model")).toString(),
                             o.value(QStringLiteral("effort")).toString()});
    }
    return team;
}

bool isReservedName(const QString &name)
{
    return name == QLatin1String(kOrchestrator) || name == QLatin1String(kUser)
        || name == QLatin1String(kNotepadAi);
}

bool isValidMemberName(const QString &name)
{
    if (name.isEmpty() || name.size() > kMaxNameLength || isReservedName(name))
        return false;
    return std::all_of(name.cbegin(), name.cend(), [](QChar c) {
        const char16_t u = c.unicode();
        return (u >= 'a' && u <= 'z') || (u >= '0' && u <= '9') || u == '_' || u == '-';
    });
}

QString normalizeMemberName(const QString &typed)
{
    // NFD splits "ậ" into "a" + combining marks, which then fall out below.
    const QString decomposed = typed.normalized(QString::NormalizationForm_D);
    QString out;
    out.reserve(std::min<qsizetype>(decomposed.size(), kMaxNameLength));
    for (const QChar c : decomposed) {
        if (out.size() >= kMaxNameLength)
            break;
        char16_t u = c.toLower().unicode();
        if (u == u'đ') // đ has no decomposition
            u = 'd';
        if ((u >= 'a' && u <= 'z') || (u >= '0' && u <= '9') || u == '_' || u == '-')
            out.append(QChar(u));
        else if (c.isSpace())
            out.append(QLatin1Char('-'));
    }
    return out;
}

QStringList participants(const Definition &team)
{
    QStringList names;
    names.reserve(team.members.size() + 1);
    names.append(QLatin1String(kOrchestrator));
    for (const Member &m : team.members)
        names.append(m.name);
    return names;
}

const Member *member(const Definition &team, const QString &name)
{
    for (const Member &m : team.members) {
        if (m.name == name)
            return &m;
    }
    return nullptr;
}

QString agentIdOf(const Definition &team, const QString &participant)
{
    if (participant == QLatin1String(kOrchestrator))
        return team.orchestratorAgentId;
    const Member *m = member(team, participant);
    return m ? m->agentId : QString();
}

QString modelOf(const Definition &team, const QString &participant)
{
    if (participant == QLatin1String(kOrchestrator))
        return team.orchestratorModel;
    const Member *m = member(team, participant);
    return m ? m->model : QString();
}

QString effortOf(const Definition &team, const QString &participant)
{
    if (participant == QLatin1String(kOrchestrator))
        return team.orchestratorEffort;
    const Member *m = member(team, participant);
    return m ? m->effort : QString();
}

QString mentionNote(const QStringList &mentioned)
{
    if (mentioned.isEmpty())
        return {};
    QStringList at;
    at.reserve(mentioned.size());
    for (const QString &name : mentioned)
        at.append(QLatin1Char('@') + name);
    const QString who = at.join(QStringLiteral(", "));
    return QStringLiteral("[NotepadAI note, not part of the request] %1 %2 your team; send_message reaches %3 "
                          "(`to`: the name without \"@\").")
        .arg(who, mentioned.size() == 1 ? QStringLiteral("is in") : QStringLiteral("are in"),
             mentioned.size() == 1 ? QStringLiteral("them") : QStringLiteral("each of them"));
}

QString validate(const Definition &team, const std::function<bool(const QString &)> &agentExists)
{
    if (team.name.trimmed().isEmpty())
        return tr("The team has no name.");
    if (team.orchestratorAgentId.isEmpty())
        return tr("Choose the agent that runs the orchestrator.");
    if (agentExists && !agentExists(team.orchestratorAgentId))
        return tr("The orchestrator's agent no longer exists.");
    if (team.members.isEmpty())
        return tr("Add at least one member.");
    if (team.notifyEvery < 0 || team.notifyEvery > kMaxNotifyEvery)
        return tr("The loop notice interval must be 0..%1.").arg(kMaxNotifyEvery);
    QSet<QString> seen;
    for (const Member &m : team.members) {
        if (isReservedName(m.name))
            return tr("\"%1\" is reserved; choose another member name.").arg(m.name);
        if (!isValidMemberName(m.name)) {
            return tr("Member name \"%1\" must be 1-%2 characters of a-z, 0-9, _ or -.")
                .arg(m.name)
                .arg(kMaxNameLength);
        }
        if (seen.contains(m.name))
            return tr("Two members are named \"%1\".").arg(m.name);
        seen.insert(m.name);
        if (m.job.trimmed().isEmpty())
            return tr("Member \"%1\" has no job.").arg(m.name);
        if (m.agentId.isEmpty())
            return tr("Choose the agent that runs member \"%1\".").arg(m.name);
        if (agentExists && !agentExists(m.agentId))
            return tr("The agent of member \"%1\" no longer exists.").arg(m.name);
    }
    return QString();
}

} // namespace AcpTeam
