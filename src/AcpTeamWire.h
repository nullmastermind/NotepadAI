/*
 * This file is part of Notepad Next.
 * Copyright 2026 NotepadAI contributors
 *
 * Notepad Next is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#ifndef ACP_TEAM_WIRE_H
#define ACP_TEAM_WIRE_H

#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QString>
#include <QStringList>
#include <QStringView>

#include "McpToolCallShape.h"

// How a team message looks on the wire (ADR 0008): the `send_message` tool of
// the `team` MCP server, as each agent reports the call. Header-only so the
// tool card can name the call without linking the team code.
namespace AcpTeamWire {

inline constexpr char kServerName[] = "team";
inline constexpr char kToolName[] = "send_message";

namespace detail {

// "<anything><sep>team<sep>send_message", sep one of the joiners agents use
// (Claude mcp__team__send_message, Codex team.send_message, omp
// mcp__team_send_message ...).
inline bool nameMatches(QStringView s)
{
    // Built once; this runs for every tool card title and permission request.
    static const QString kTails[] = {
        QStringLiteral("team__send_message"), QStringLiteral("team_send_message"),
        QStringLiteral("team/send_message"), QStringLiteral("team.send_message"),
        QStringLiteral("team: send_message"), QStringLiteral("team:send_message"),
    };
    s = s.trimmed();
    if (s.size() < kTails[1].size())
        return false;
    for (const QString &tail : kTails) {
        if (!s.endsWith(tail, Qt::CaseInsensitive))
            continue;
        const qsizetype before = s.size() - tail.size() - 1;
        if (before < 0 || !s.at(before).isLetterOrNumber())
            return true;
    }
    return false;
}

inline constexpr QLatin1String kDevicePrefix("xd://");

// omp calls MCP tools as devices through its `write` tool; a `read` of the
// device (its schema) has no content and is not a call.
inline bool isDeviceCall(const QJsonObject &rawInput)
{
    if (!rawInput.contains(QStringLiteral("content")))
        return false;
    const QString path = rawInput.value(QStringLiteral("path")).toString().trimmed();
    return path.startsWith(kDevicePrefix, Qt::CaseInsensitive)
        && nameMatches(QStringView(path).mid(kDevicePrefix.size()));
}

inline QJsonObject objectFrom(const QJsonValue &v)
{
    if (v.isObject())
        return v.toObject();
    if (v.isString()) {
        const QJsonDocument doc = QJsonDocument::fromJson(v.toString().toUtf8());
        if (doc.isObject())
            return doc.object();
    }
    return {};
}

} // namespace detail

inline bool isSendMessageCall(const QString &name, const QString &title, const QJsonObject &rawInput)
{
    if (detail::nameMatches(name) || detail::nameMatches(title) || detail::isDeviceCall(rawInput))
        return true;
    if (rawInput.value(QStringLiteral("server")).toString() == QLatin1String(kServerName)
        && rawInput.value(QStringLiteral("tool")).toString() == QLatin1String(kToolName)) {
        return true;
    }
    // agy: call_mcp_tool {ServerName, ToolName, Arguments}.
    return McpToolCallShape::wraps(name, rawInput, QLatin1String(kServerName), QLatin1String(kToolName));
}

// The call's {to, body}, wherever the agent put them.
inline QJsonObject arguments(const QJsonObject &rawInput, const QJsonObject &rawOutput = {})
{
    if (rawInput.contains(QStringLiteral("to")))
        return rawInput;
    if (detail::isDeviceCall(rawInput)) {
        QJsonObject args = detail::objectFrom(rawInput.value(QStringLiteral("content")));
        if (args.isEmpty()) {
            args = rawOutput.value(QStringLiteral("details")).toObject()
                       .value(QStringLiteral("xdev")).toObject()
                       .value(QStringLiteral("args")).toObject();
        }
        return args;
    }
    if (rawInput.contains(QStringLiteral("tool"))) {
        const QJsonObject args = detail::objectFrom(rawInput.value(QStringLiteral("arguments")));
        if (!args.isEmpty())
            return args;
    }
    if (!McpToolCallShape::toolName(rawInput).isEmpty()) {
        const QJsonObject args = McpToolCallShape::arguments(rawInput);
        if (!args.isEmpty())
            return args;
    }
    return rawInput;
}

inline QString recipient(const QJsonObject &args)
{
    return args.value(QStringLiteral("to")).toString().trimmed();
}

inline QString body(const QJsonObject &args)
{
    return args.value(QStringLiteral("body")).toString();
}

// `fresh: true` (the orchestrator starts the member over); weak models may
// send the string "true".
inline bool fresh(const QJsonObject &args)
{
    const QJsonValue v = args.value(QStringLiteral("fresh"));
    return v.isBool() ? v.toBool() : v.toString().trimmed().compare(QLatin1String("true"), Qt::CaseInsensitive) == 0;
}

// Marker of the user-role message that carries delivered team messages.
inline constexpr char kMarker[] = "team-message";

// Collapsed bubble summary of a delivery: "Message from backend" /
// "3 messages from backend, qa".
inline QString summaryOf(const QString &display)
{
    static const QRegularExpression kHeader(
        QStringLiteral("^(?:Message|Auto reply|Note) from `([^`]+)`"), QRegularExpression::MultilineOption);
    QStringList from;
    int count = 0;
    auto it = kHeader.globalMatch(display);
    while (it.hasNext()) {
        const QString name = it.next().captured(1);
        ++count;
        if (!from.contains(name))
            from.append(name);
    }
    if (count <= 1)
        return from.isEmpty() ? QStringLiteral("Team message") : QStringLiteral("Message from %1").arg(from.first());
    return QStringLiteral("%1 messages from %2").arg(count).arg(from.join(QStringLiteral(", ")));
}

} // namespace AcpTeamWire

#endif // ACP_TEAM_WIRE_H
