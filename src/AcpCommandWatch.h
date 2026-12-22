/*
 * This file is part of Notepad Next.
 * Copyright 2026 NotepadAI contributors
 *
 * Notepad Next is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#ifndef ACP_COMMAND_WATCH_H
#define ACP_COMMAND_WATCH_H

#include <QJsonObject>
#include <QString>
#include <QStringList>
#include <QVector>

#include <algorithm> // (std::max) below: windows.h defines max and min as macros
#include <utility>

// The shell commands an Antigravity agent (`agy acp`) is running, and when to
// ask it about them (GLOSSARY: Command check). agy moves a run_command to the
// background after WaitMsBeforeAsync and then waits for it with the turn open:
// a command that hangs keeps the session waiting for good, unless the model
// set NotificationTimeoutSeconds (which wakes it once). So after a silence
// with commands running, the host asks the agent to look at them.
// Pure state over caller-supplied times; the connection owns the timer.
class AcpCommandWatch
{
public:
    struct Command
    {
        QString toolCallId;
        QString command;           // one line, capped
        qint64 startedAtMs = 0;    // 0 while it waits for permission
        qint64 backgroundAtMs = 0; // from here on it is background work
        qint64 notifyAtMs = 0;     // agy wakes the model then; 0 = never
        qint64 lastCheckMs = 0;
        int checks = 0;            // automatic checks sent about it
        bool daemon = false;       // meant to run on (a server): listed, never checked
        bool listed = false;       // past backgroundAtMs, so shown to the user
        bool overdue = false;      // still running after kChecksBeforeAlert checks
    };

    struct Due
    {
        bool listChanged = false;
        QStringList check;   // calls to ask the agent about now
        QStringList overdue; // calls that just became overdue
    };

    static constexpr int kDefaultCheckMinutes = 15;
    static constexpr int kMaxCheckMinutes = 24 * 60;
    static constexpr qint64 kMinuteMs = 60 * 1000;
    static constexpr qint64 kMaxBackoffMs = 60 * kMinuteMs;
    // After agy's own notification: time for the woken model to act on it.
    static constexpr qint64 kNotifyGraceMs = 5 * kMinuteMs;
    static constexpr int kChecksBeforeAlert = 2;
    static constexpr qint64 kAlertDelayMs = 5 * kMinuteMs;
    // agy clamps WaitMsBeforeAsync to this (measured on 1.6.1).
    static constexpr qint64 kMaxForegroundMs = 10 * 1000;
    static constexpr qint64 kBackgroundSlackMs = 1000;
    static constexpr int kMaxCommandChars = 400;

    // Silence before the first check; 0 turns the checks off.
    void setIntervalMs(qint64 ms) { m_intervalMs = (std::max<qint64>)(ms, 0); }

    bool isEmpty() const { return m_commands.isEmpty(); }
    const QVector<Command> &commands() const { return m_commands; }
    const Command *find(const QString &toolCallId) const
    {
        const auto it = std::find_if(m_commands.cbegin(), m_commands.cend(),
                                     [&toolCallId](const Command &c) { return c.toolCallId == toolCallId; });
        return it == m_commands.cend() ? nullptr : &*it;
    }
    bool isDaemon(const QString &toolCallId) const
    {
        const Command *c = find(toolCallId);
        return c && c->daemon;
    }

    // Any tool_call / tool_call_update; `input` is its normalized rawInput
    // (empty when the frame has none). True when a listed command went away.
    bool note(const QString &toolCallId, const QString &name, const QString &status, const QJsonObject &input,
              qint64 nowMs)
    {
        if (toolCallId.isEmpty() || status.isEmpty())
            return false;
        auto it = std::find_if(m_commands.begin(), m_commands.end(),
                               [&toolCallId](const Command &c) { return c.toolCallId == toolCallId; });
        if (status != QLatin1String("pending") && status != QLatin1String("in_progress")) {
            if (it == m_commands.end())
                return false;
            const bool listed = it->listed;
            m_commands.erase(it);
            return listed;
        }
        if (it == m_commands.end()) {
            const QString command = input.value(QLatin1String("command")).toString().simplified();
            if (name != QLatin1String("run_command") || command.isEmpty())
                return false;
            Command c;
            c.toolCallId = toolCallId;
            c.command = command.size() > kMaxCommandChars
                ? command.left(kMaxCommandChars) + QChar(0x2026) : command;
            c.daemon = input.value(QLatin1String("IsDaemon")).toBool();
            c.backgroundAtMs = std::clamp<qint64>(input.value(QLatin1String("WaitMsBeforeAsync")).toInteger(),
                                                  0, kMaxForegroundMs) + kBackgroundSlackMs;
            c.notifyAtMs = (std::max<qint64>)(input.value(QLatin1String("NotificationTimeoutSeconds")).toInteger(), 0)
                * 1000;
            m_commands.append(c); // both times are still relative: set when it starts
            it = m_commands.end() - 1;
        }
        // `pending`: it waits for the user's permission, then goes in_progress
        // (again). Its clock starts when it runs.
        if (it->startedAtMs == 0 && status == QLatin1String("in_progress")) {
            it->startedAtMs = nowMs;
            it->backgroundAtMs += nowMs;
            if (it->notifyAtMs > 0)
                it->notifyAtMs += nowMs;
        } else if (it->startedAtMs > 0 && status == QLatin1String("pending")) {
            it->backgroundAtMs -= it->startedAtMs;
            if (it->notifyAtMs > 0)
                it->notifyAtMs -= it->startedAtMs;
            it->startedAtMs = 0;
        }
        return false;
    }

    // The agent showed any sign of life (text, thought, tool call).
    void noteActivity(qint64 nowMs) { m_lastActivityMs = nowMs; }

    // The turn is over: agy ends it only once its commands have, or kills them
    // (cancel). Daemons run on. True when a listed command went away.
    bool turnEnded()
    {
        const bool listed = std::any_of(m_commands.cbegin(), m_commands.cend(),
                                        [](const Command &c) { return c.listed && !c.daemon; });
        m_commands.removeIf([](const Command &c) { return !c.daemon; });
        return listed;
    }

    bool clear()
    {
        const bool listed = std::any_of(m_commands.cbegin(), m_commands.cend(),
                                        [](const Command &c) { return c.listed; });
        m_commands.clear();
        return listed;
    }

    // When due() has something to say next; 0 = never.
    qint64 nextDueMs() const
    {
        qint64 next = 0;
        const auto take = [&next](qint64 at) {
            if (at > 0 && (next == 0 || at < next))
                next = at;
        };
        for (const Command &c : m_commands) {
            if (c.startedAtMs == 0)
                continue;
            if (!c.listed)
                take(c.backgroundAtMs);
            take(checkAtMs(c));
            take(overdueAtMs(c));
        }
        return next;
    }

    Due due(qint64 nowMs)
    {
        Due out;
        bool check = false;
        for (Command &c : m_commands) {
            if (c.startedAtMs == 0)
                continue;
            if (!c.listed && c.backgroundAtMs <= nowMs) {
                c.listed = true;
                out.listChanged = true;
            }
            const qint64 overdueAt = overdueAtMs(c);
            if (overdueAt > 0 && overdueAt <= nowMs) {
                c.overdue = true;
                out.listChanged = true;
                out.overdue.append(c.toolCallId);
            }
            const qint64 checkAt = checkAtMs(c);
            check = check || (checkAt > 0 && checkAt <= nowMs);
        }
        if (!check)
            return out;
        // One question covers every command agy itself will not report on soon.
        for (const Command &c : std::as_const(m_commands)) {
            if (c.startedAtMs > 0 && c.listed && !c.daemon && readyAtMs(c) <= nowMs)
                out.check.append(c.toolCallId);
        }
        return out;
    }

    // The agent was asked about these. Only automatic checks count towards
    // "overdue": a user who asks already knows.
    void noteChecked(const QStringList &toolCallIds, bool automatic, qint64 nowMs)
    {
        for (Command &c : m_commands) {
            if (!toolCallIds.contains(c.toolCallId))
                continue;
            c.lastCheckMs = nowMs;
            if (automatic)
                ++c.checks;
        }
        m_lastActivityMs = nowMs;
    }

    static QString durationLabel(qint64 ms)
    {
        const qint64 minutes = (std::max<qint64>)(ms, 0) / kMinuteMs;
        if (minutes < 1)
            return QStringLiteral("<1m");
        if (minutes < 60)
            return QStringLiteral("%1m").arg(minutes);
        return QStringLiteral("%1h%2m").arg(minutes / 60).arg(minutes % 60, 2, 10, QLatin1Char('0'));
    }

    // What the agent receives. English on purpose, like every host note.
    static QString checkPrompt(const QVector<Command> &commands, bool byUser, qint64 nowMs)
    {
        QString list;
        for (const Command &c : commands) {
            list += QStringLiteral("- `%1` (running for %2)\n")
                        .arg(c.command, durationLabel(nowMs - c.startedAtMs));
        }
        return (byUser ? QStringLiteral("[NotepadAI note: the user asked for this check] These commands are still "
                                        "running:\n")
                       : QStringLiteral("[NotepadAI note, not from the user] These commands have been running for a "
                                        "while with no news from you, and nothing would report a hang:\n"))
            + list
            + QStringLiteral("Check the status and log of each once. If one shows no progress, kill it with "
                             "manage_task and say so (if a subagent runs it, tell that subagent to stop it); if it is "
                             "progressing, leave it running and keep waiting. Then go on with your task.");
    }

    static QString stopPrompt(const Command &command)
    {
        return QStringLiteral("[NotepadAI note: the user asked for this] Stop this command now and leave every other "
                              "one running:\n- `%1`\nKill it with manage_task (if a subagent runs it, tell that "
                              "subagent to stop it) and do not start it again unless the user asks. Then go on with "
                              "your task.")
            .arg(command.command);
    }

private:
    static qint64 readyAtMs(const Command &c)
    {
        return c.notifyAtMs > 0 ? c.notifyAtMs + kNotifyGraceMs : c.backgroundAtMs;
    }

    qint64 checkAtMs(const Command &c) const
    {
        if (m_intervalMs <= 0 || c.daemon)
            return 0;
        // Doubles per check about this command, up to an hour (or the setting).
        const qint64 wait = (std::max)(m_intervalMs,
                                     (std::min)(m_intervalMs << (std::min)(c.checks, 6), kMaxBackoffMs));
        const qint64 quietSince = (std::max)({m_lastActivityMs, c.lastCheckMs, c.startedAtMs});
        return (std::max)(quietSince + wait, readyAtMs(c));
    }

    static qint64 overdueAtMs(const Command &c)
    {
        return c.overdue || c.checks < kChecksBeforeAlert ? 0 : c.lastCheckMs + kAlertDelayMs;
    }

    QVector<Command> m_commands; // start order; a handful at most
    qint64 m_intervalMs = qint64(kDefaultCheckMinutes) * kMinuteMs;
    qint64 m_lastActivityMs = 0;
};

#endif // ACP_COMMAND_WATCH_H
