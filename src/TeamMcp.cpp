/*
 * This file is part of Notepad Next.
 * Copyright 2026 NotepadAI contributors
 *
 * Notepad Next is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#include "TeamMcp.h"

#include "AcpTeam.h"
#include "AcpTeamWire.h"
#include "McpStdio.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>

namespace {

// McpStdio servers are plain function pointers: the process serves one
// session, so its roster lives here.
TeamMcp::Config g_config;

constexpr char kDescription[] =
    "Send a team message to another member of your team, by name in `to`. It never waits for an "
    "answer: the message reaches them as a new prompt between their turns. When you need their "
    "reply, end your turn now; the reply comes to you as a new prompt. Never wait inside a turn "
    "(no sleep or polling loops), and do not send a message only to thank or acknowledge. This "
    "is the only way to reach your team: Claude Code's SendMessage and ListAgents talk to other "
    "sessions, not to your team.";

QString errorFor(const TeamMcp::Config &config, const QJsonObject &args)
{
    const QString to = AcpTeamWire::recipient(args);
    if (to.isEmpty())
        return QStringLiteral("`to` is missing");
    if (to == config.self)
        return QStringLiteral("you cannot message yourself");
    if (!config.recipients.contains(to)) {
        return QStringLiteral("no team member is named \"%1\"; send to one of: %2")
            .arg(to, config.recipients.join(QStringLiteral(", ")));
    }
    if (AcpTeamWire::body(args).trimmed().isEmpty())
        return QStringLiteral("`body` is empty");
    if (AcpTeamWire::fresh(args)) {
        if (config.self != QLatin1String(AcpTeam::kOrchestrator))
            return QStringLiteral("only `orchestrator` can use `fresh`; send without it");
        if (to == QLatin1String(AcpTeam::kOrchestrator))
            return QStringLiteral("the orchestrator cannot be started fresh");
    }
    return QString();
}

QJsonArray tools()
{
    return QJsonArray{TeamMcp::toolDefinition(g_config)};
}

QJsonObject call(const QJsonObject &params)
{
    const QString name = params.value(QStringLiteral("name")).toString();
    if (name != QLatin1String(AcpTeamWire::kToolName))
        return McpStdio::textResult(QStringLiteral("Unknown tool: %1").arg(name), true);
    QJsonValue argsValue = params.value(QStringLiteral("arguments"));
    if (argsValue.isString())
        argsValue = QJsonDocument::fromJson(argsValue.toString().toUtf8()).object();
    const QJsonObject args = argsValue.toObject();
    if (const QString error = errorFor(g_config, args); !error.isEmpty())
        return McpStdio::textResult(QStringLiteral("Not sent: %1.").arg(error), true);
    return McpStdio::textResult(TeamMcp::sentText(AcpTeamWire::recipient(args)), false);
}

const McpStdio::Server kServer{AcpTeamWire::kServerName, &tools, &call};

// Same checks as errorFor; the app checks again before delivering.
constexpr char kNodeBody[] = R"JS(
function check(a) {
  if (typeof a === "string") { try { a = JSON.parse(a); } catch (e) { a = {}; } }
  a = a || {};
  const to = typeof a.to === "string" ? a.to.trim() : "";
  if (!to) return ["`to` is missing", ""];
  if (to === CFG.self) return ["you cannot message yourself", ""];
  if (CFG.recipients.indexOf(to) < 0)
    return ['no team member is named "' + to + '"; send to one of: ' + CFG.recipients.join(", "), ""];
  if (typeof a.body !== "string" || !a.body.trim()) return ["`body` is empty", ""];
  const fresh = a.fresh === true || (typeof a.fresh === "string" && a.fresh.trim().toLowerCase() === "true");
  if (fresh && CFG.self !== "orchestrator") return ["only `orchestrator` can use `fresh`; send without it", ""];
  if (fresh && to === "orchestrator") return ["the orchestrator cannot be started fresh", ""];
  return ["", to];
}
function text(t, isError) { return { content: [{ type: "text", text: t }], isError: isError }; }
function reply(id, result) { return { jsonrpc: "2.0", id: id, result: result }; }
function handle(m) {
  const id = m.id;
  const p = m.params || {};
  switch (m.method) {
  case "initialize":
    return reply(id, { protocolVersion: p.protocolVersion || "2025-11-25", capabilities: { tools: {} },
                       serverInfo: { name: CFG.name, version: "1" } });
  case "tools/list": return reply(id, { tools: [CFG.tool] });
  case "tools/call": {
    if (p.name !== CFG.tool.name) return reply(id, text("Unknown tool: " + p.name, true));
    const r = check(p.arguments);
    return reply(id, r[0] ? text("Not sent: " + r[0] + ".", true) : text(CFG.sent.replace("%1", r[1]), false));
  }
  case "ping": return reply(id, {});
  }
  if (id === undefined || id === null) return null;
  return { jsonrpc: "2.0", id: id, error: { code: -32601, message: "Method not found" } };
}
let buf = "";
process.stdin.setEncoding("utf8");
process.stdin.on("data", function (chunk) {
  buf += chunk;
  let nl;
  while ((nl = buf.indexOf("\n")) >= 0) {
    const line = buf.slice(0, nl).trim();
    buf = buf.slice(nl + 1);
    if (!line) continue;
    let msg;
    try { msg = JSON.parse(line); } catch (e) { continue; }
    const out = handle(msg);
    if (out) process.stdout.write(JSON.stringify(out) + "\n");
  }
});
)JS";

} // namespace

QString TeamMcp::sentText(const QString &to)
{
    return QStringLiteral("Sent to `%1`. If you need the reply, end your turn now: it comes to you as a new "
                          "prompt.")
        .arg(to);
}

TeamMcp::Config TeamMcp::configFromArgs(const char *self, const char *recipients)
{
    Config config;
    config.self = QString::fromUtf8(self ? self : "");
    config.recipients = QString::fromUtf8(recipients ? recipients : "").split(QLatin1Char(','), Qt::SkipEmptyParts);
    config.recipients.removeAll(config.self);
    return config;
}

QJsonObject TeamMcp::toolDefinition(const Config &config)
{
    const QJsonObject to{{QStringLiteral("type"), QStringLiteral("string")},
                         {QStringLiteral("enum"), QJsonArray::fromStringList(config.recipients)},
                         {QStringLiteral("description"),
                          QStringLiteral("Who gets it: a member of your team, or `orchestrator`.")}};
    const QJsonObject body{{QStringLiteral("type"), QStringLiteral("string")},
                           {QStringLiteral("description"),
                            QStringLiteral("The message: everything they need, since they cannot see your "
                                           "conversation.")}};
    QJsonObject properties{{QStringLiteral("to"), to}, {QStringLiteral("body"), body}};
    // Only the orchestrator sees `fresh`: members cannot start anyone over.
    if (config.self == QLatin1String(AcpTeam::kOrchestrator)) {
        properties.insert(
            QStringLiteral("fresh"),
            QJsonObject{{QStringLiteral("type"), QStringLiteral("boolean")},
                        {QStringLiteral("description"),
                         QStringLiteral("true = the member starts a new chat before reading this message: its "
                                        "earlier conversation is gone (less context, lower cost). Use it when "
                                        "the job has nothing to do with the member's earlier work, and make "
                                        "`body` say everything it needs. It waits for the member's current turn "
                                        "to end.")}});
    }
    return {{QStringLiteral("name"), QLatin1String(AcpTeamWire::kToolName)},
            {QStringLiteral("description"), QLatin1String(kDescription)},
            {QStringLiteral("inputSchema"),
             QJsonObject{{QStringLiteral("type"), QStringLiteral("object")},
                         {QStringLiteral("properties"), properties},
                         {QStringLiteral("required"),
                          QJsonArray{QStringLiteral("to"), QStringLiteral("body")}},
                         {QStringLiteral("additionalProperties"), false}}}};
}

QJsonObject TeamMcp::handle(const Config &config, const QJsonObject &msg)
{
    g_config = config;
    return McpStdio::dispatch(kServer, msg);
}

int TeamMcp::run(const Config &config)
{
    g_config = config;
    return McpStdio::run(kServer);
}

QString TeamMcp::nodeScript(const Config &config)
{
    const QJsonObject cfg{
        {QStringLiteral("name"), QLatin1String(AcpTeamWire::kServerName)},
        {QStringLiteral("tool"), toolDefinition(config)},
        {QStringLiteral("self"), config.self},
        {QStringLiteral("recipients"), QJsonArray::fromStringList(config.recipients)},
        {QStringLiteral("sent"), sentText(QStringLiteral("%1"))},
    };
    return QStringLiteral("\"use strict\";\nconst CFG = ")
        + QString::fromUtf8(QJsonDocument(cfg).toJson(QJsonDocument::Compact))
        + QStringLiteral(";") + QString::fromUtf8(kNodeBody);
}

QJsonObject TeamMcp::serverEntry(const Config &config, bool remote)
{
    QJsonObject entry{
        {QStringLiteral("name"), QLatin1String(AcpTeamWire::kServerName)},
        // ACP requires an array here; strict agents reject a missing env.
        {QStringLiteral("env"), QJsonArray{}},
    };
    if (remote) {
        entry.insert(QStringLiteral("command"), QStringLiteral("/bin/sh"));
        entry.insert(QStringLiteral("args"), QJsonArray{
            QStringLiteral("-c"),
            QStringLiteral("command -v node >/dev/null 2>&1 || exit 127; exec node -e \"$0\""),
            nodeScript(config),
        });
    } else {
        entry.insert(QStringLiteral("command"), QCoreApplication::applicationFilePath());
        entry.insert(QStringLiteral("args"), QJsonArray{QLatin1String(kCliFlag), config.self,
                                                         config.recipients.join(QLatin1Char(','))});
    }
    return entry;
}
