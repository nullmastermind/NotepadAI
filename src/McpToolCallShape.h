/*
 * This file is part of Notepad Next.
 * Copyright 2026 NotepadAI contributors
 *
 * Notepad Next is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#ifndef MCP_TOOL_CALL_SHAPE_H
#define MCP_TOOL_CALL_SHAPE_H

#include <QJsonDocument>
#include <QJsonObject>
#include <QLatin1String>
#include <QString>

// Agents that call MCP tools through one generic tool of their own, naming
// the server and tool in its input. Antigravity (agy): tool `call_mcp_tool`,
// titled "MCP Tool <tool>", rawInput {ServerName, ToolName, Arguments}
// (Arguments an object or a JSON string; camelCase / snake_case accepted
// too). Header-only: the team wire and grill_me both read it. Only runs on
// tool calls that already matched nothing cheaper.
namespace McpToolCallShape {

inline constexpr QLatin1String kAntigravityWrapper("call_mcp_tool");

namespace detail {

inline QJsonValue firstOf(const QJsonObject &o, QLatin1String a, QLatin1String b, QLatin1String c)
{
    if (const auto it = o.constFind(a); it != o.constEnd())
        return *it;
    if (const auto it = o.constFind(b); it != o.constEnd())
        return *it;
    return o.value(c);
}

} // namespace detail

inline QString serverName(const QJsonObject &rawInput)
{
    return detail::firstOf(rawInput, QLatin1String("ServerName"), QLatin1String("serverName"),
                           QLatin1String("server_name"))
        .toString()
        .trimmed();
}

inline QString toolName(const QJsonObject &rawInput)
{
    return detail::firstOf(rawInput, QLatin1String("ToolName"), QLatin1String("toolName"),
                           QLatin1String("tool_name"))
        .toString()
        .trimmed();
}

// The wrapped call's arguments ({} when there are none).
inline QJsonObject arguments(const QJsonObject &rawInput)
{
    const QJsonValue v = detail::firstOf(rawInput, QLatin1String("Arguments"), QLatin1String("arguments"),
                                         QLatin1String("args"));
    if (v.isObject())
        return v.toObject();
    if (v.isString()) {
        const QJsonDocument doc = QJsonDocument::fromJson(v.toString().toUtf8());
        if (doc.isObject())
            return doc.object();
    }
    return {};
}

// `rawInput` wraps a call of `server`'s `tool`. A wrapper that leaves the
// server out counts when the tool name matches and `name` is the wrapper.
inline bool wraps(const QString &name, const QJsonObject &rawInput, QLatin1String server, QLatin1String tool)
{
    const QString wrappedTool = toolName(rawInput);
    if (wrappedTool.compare(tool, Qt::CaseInsensitive) != 0)
        return false;
    const QString wrappedServer = serverName(rawInput);
    if (!wrappedServer.isEmpty())
        return wrappedServer.compare(server, Qt::CaseInsensitive) == 0;
    return name == kAntigravityWrapper;
}

} // namespace McpToolCallShape

#endif // MCP_TOOL_CALL_SHAPE_H
