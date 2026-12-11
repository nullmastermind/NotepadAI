/*
 * This file is part of Notepad Next.
 * Copyright 2026 NotepadAI contributors
 *
 * Notepad Next is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#ifndef TEAM_MCP_H
#define TEAM_MCP_H

#include <QJsonObject>
#include <QString>
#include <QStringList>

// The `team` MCP server with one tool, `send_message {to, body, fresh}` (ADR
// 0008; `fresh` only for the orchestrator, never to itself or the
// orchestrator). It only checks the call against the roster it was started
// with and returns:
// NotepadAI reads the completed call from the sender's session and delivers
// the message, so the call never blocks and needs no way back to the app.
//
// Local: `NotepadAI --team-mcp <self> <recipient,recipient,...>`, served
// before QApplication exists. Remote: the Node script through /bin/sh.
class TeamMcp
{
public:
    static constexpr const char *kCliFlag = "--team-mcp";

    struct Config
    {
        QString self;          // the session's own name in the team
        QStringList recipients; // everyone it may message (never itself)
    };

    static int run(const Config &config);
    // `argv` after the flag: self, comma-separated recipients.
    static Config configFromArgs(const char *self, const char *recipients);
    // One request or notification. Empty object = no response.
    static QJsonObject handle(const Config &config, const QJsonObject &msg);
    // The tool definition shown to the agent (roster in the `to` enum).
    static QJsonObject toolDefinition(const Config &config);
    // ACP `session/new` mcpServers entry.
    static QJsonObject serverEntry(const Config &config, bool remote);
    static QString nodeScript(const Config &config);
    // Text the tool returns for a message it accepted.
    static QString sentText(const QString &to);
};

#endif // TEAM_MCP_H
