/*
 * This file is part of Notepad Next.
 * Copyright 2026 NotepadAI contributors
 *
 * Notepad Next is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#ifndef ACP_TEAM_H
#define ACP_TEAM_H

#include <QJsonObject>
#include <QString>
#include <QStringList>
#include <QVector>

#include <functional>

// A team (GLOSSARY): one orchestrator and its members, each run by an agent.
// Pure data + checks; QtCore only. ADR 0008.
namespace AcpTeam {

// Names a team message can come from or go to besides the members.
inline constexpr char kOrchestrator[] = "orchestrator";
inline constexpr char kUser[] = "user";
// NotepadAI's own notices (loop notice, "started fresh").
inline constexpr char kNotepadAi[] = "notepadai";

inline constexpr int kDefaultNotifyEvery = 100;
inline constexpr int kMaxNameLength = 32;
inline constexpr int kMaxNotifyEvery = 100000;

struct Member
{
    QString name;    // [a-z0-9_-]{1,32}, unique, not reserved
    QString job;     // what it does; in its preamble and in everyone's roster
    QString agentId; // the agent that runs it
    // What its session starts on; empty = the agent's own default.
    QString model;
    QString effort;
};

struct Definition
{
    QString id;
    QString name;
    QString instructions;        // how the team works; the orchestrator's briefing
    QString orchestratorAgentId; // the agent that runs the orchestrator
    QString orchestratorModel;   // empty = the agent's own default
    QString orchestratorEffort;  // empty = the agent's own default
    // Every this many team messages since the user last typed in a run, the
    // orchestrator gets a notice to look for loops. 0 = off.
    int notifyEvery = kDefaultNotifyEvery;
    QVector<Member> members;
};

QJsonObject toJson(const Definition &team);
Definition fromJson(const QJsonObject &obj);

bool isReservedName(const QString &name);
// [a-z0-9_-]{1,32} and not reserved.
bool isValidMemberName(const QString &name);
// What a typed member name becomes as the user types: lowercase, accents and
// "đ" folded to ASCII, whitespace to "-", anything else outside a-z0-9_- dropped,
// cut to kMaxNameLength. Not a reserved-name check.
QString normalizeMemberName(const QString &typed);
// The orchestrator and every member, orchestrator first.
QStringList participants(const Definition &team);
const Member *member(const Definition &team, const QString &name);
// The agent that runs `participant` (orchestrator or member); empty if unknown.
QString agentIdOf(const Definition &team, const QString &participant);
// The model / effort `participant` starts on (empty = the agent's default).
QString modelOf(const Definition &team, const QString &participant);
QString effortOf(const Definition &team, const QString &participant);
// The hidden note a prompt that "@"-mentions these participants carries: who
// they are and how to reach them. Empty when none.
QString mentionNote(const QStringList &mentioned);

// Why the team cannot be saved or started; empty when it can. `agentExists`
// (optional) checks the orchestrator's and members' agent ids.
QString validate(const Definition &team, const std::function<bool(const QString &)> &agentExists = {});

} // namespace AcpTeam

#endif // ACP_TEAM_H
