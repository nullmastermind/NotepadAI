/*
 * This file is part of Notepad Next.
 * Copyright 2026 NotepadAI contributors
 *
 * Notepad Next is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#include "AcpTeamRouter.h"


#include <QMap>

#include <algorithm>
#include <utility>

namespace {

constexpr QLatin1String kOrchestrator(AcpTeam::kOrchestrator);
constexpr QLatin1String kNotepadAi(AcpTeam::kNotepadAi);

QString header(const AcpTeamRouter::Message &m)
{
    if (m.notice)
        return QStringLiteral("Note from `%1`:").arg(m.from);
    if (m.autoReply) {
        return QStringLiteral("Auto reply from `%1` (its turn ended without sending any message; this is its "
                              "last reply):")
            .arg(m.from);
    }
    return QStringLiteral("Message from `%1`:").arg(m.from);
}

QString rules(bool orchestrator)
{
    QString text = QStringLiteral(
        "How the team talks:\n"
        "- The only channel is the `send_message` tool of the `team` MCP server. Name one recipient in "
        "`to` and put everything they need in `body`: they cannot see your conversation.\n"
        "- A message never waits for an answer. It reaches its recipient as a new prompt between their "
        "turns. When you need replies, end your turn; each reply comes to you as a new prompt "
        "(\"Message from `x`\").\n"
        "- If a member ends a turn that team messages started without sending any message, its last reply "
        "is sent to `orchestrator` automatically (\"Auto reply\"). Nothing else is ever sent "
        "automatically.\n"
        "- Never wait inside a turn (no sleep or polling loops). Do not send a message only to thank or "
        "acknowledge.\n"
        "- Everyone works in the same folder: split work so two people never edit the same files at "
        "once.\n"
        "- Notes from `notepadai` are NotepadAI's own notices.\n"
        "- Claude Code's SendMessage and ListAgents reach other sessions, not this team.\n");
    if (orchestrator) {
        text += QStringLiteral(
            "- When a member's next job has nothing to do with its earlier work, send it with `fresh: true`: "
            "the member starts a new chat (no earlier context, cheaper), so the body must say everything "
            "it needs.\n");
    } else {
        text += QStringLiteral(
            "- You never talk to the user. When you need a decision, ask `orchestrator`. When you finish "
            "work someone gave you, tell them what you did with send_message.\n");
    }
    return text;
}

// A job's non-empty lines, each trimmed (a job can span lines).
QStringList jobLines(const QString &job)
{
    QStringList lines;
    for (const QStringView line : QStringView(job).split(QLatin1Char('\n'))) {
        const QStringView t = line.trimmed();
        if (!t.isEmpty())
            lines.append(t.toString());
    }
    return lines;
}

// "- `name`: first line", later lines indented under it.
QString jobLine(const QString &name, const QString &job)
{
    const QStringList lines = jobLines(job);
    QString text = QStringLiteral("- `%1`: %2\n").arg(name, lines.value(0));
    for (qsizetype i = 1; i < lines.size(); ++i)
        text += QStringLiteral("  ") + lines.at(i) + QLatin1Char('\n');
    return text;
}

// "Your job: x" for one line, else the lines under "Your job:".
QString ownJob(const QString &job)
{
    const QStringList lines = jobLines(job);
    if (lines.size() <= 1)
        return QStringLiteral("Your job: %1\n\n").arg(lines.value(0));
    return QStringLiteral("Your job:\n") + lines.join(QLatin1Char('\n')) + QStringLiteral("\n\n");
}

} // namespace

AcpTeamRouter::AcpTeamRouter(AcpTeam::Definition team)
    : m_team(std::move(team))
    , m_participants(AcpTeam::participants(m_team))
{
}

AcpTeamRouter::Message &AcpTeamRouter::record(Message m)
{
    m.serial = ++m_serial;
    m_log.append(std::move(m));
    // Trimmed in batches of kMaxLog / 4 so the shift is amortised O(1) per
    // message; the log holds kMaxLog..kMaxLog * 5 / 4 entries once full.
    if (m_log.size() > kMaxLog + kMaxLog / 4)
        m_log.remove(0, m_log.size() - kMaxLog);
    return m_log.last();
}

void AcpTeamRouter::deliverTo(const Message &m, Outcome *out)
{
    m_inbox[m.to].append(m);
    if (!m.passive && !out->wake.contains(m.to))
        out->wake.append(m.to);
}

AcpTeamRouter::Outcome AcpTeamRouter::send(const QString &from, const QString &to, const QString &body,
                                           qint64 nowMs, bool fresh)
{
    Outcome out;
    if (!isParticipant(from) && from != kNotepadAi) {
        out.error = QStringLiteral("`%1` is not in this team").arg(from);
        return out;
    }
    if (from == to) {
        out.error = QStringLiteral("you cannot message yourself");
        return out;
    }
    if (!isParticipant(to)) {
        out.error = QStringLiteral("no team member is named \"%1\"").arg(to);
        return out;
    }
    if (body.trimmed().isEmpty()) {
        out.error = QStringLiteral("the message is empty");
        return out;
    }
    if (fresh && from != kOrchestrator) {
        out.error = QStringLiteral("only `orchestrator` can start a member fresh");
        return out;
    }
    if (fresh && to == kOrchestrator) {
        out.error = QStringLiteral("the orchestrator cannot be started fresh");
        return out;
    }
    Message m;
    m.atMs = nowMs;
    m.from = from;
    m.to = to;
    m.body = body;
    m.notice = from == kNotepadAi;
    m.fresh = fresh;
    if (fresh) {
        m_resetDue.insert(to);
        out.reset.append(to);
    }
    deliverTo(record(m), &out);
    // Any message sent during the turn reports it: no auto reply.
    if (auto it = m_awaiting.find(from); it != m_awaiting.end())
        it->clear();

    if (!m.notice)
        countMessage(nowMs, &out);
    return out;
}

void AcpTeamRouter::addNote(const QString &to, const QString &text, qint64 nowMs)
{
    if (!isParticipant(to) || text.trimmed().isEmpty())
        return;
    Message m;
    m.atMs = nowMs;
    m.from = kNotepadAi;
    m.to = to;
    m.body = text;
    m.notice = true;
    m.passive = true;
    Outcome ignored;
    deliverTo(record(m), &ignored);
}

AcpTeamRouter::Outcome AcpTeamRouter::sendNotice(const QString &to, const QString &text, qint64 nowMs)
{
    Outcome out;
    if (!isParticipant(to) || text.trimmed().isEmpty()) {
        out.error = QStringLiteral("no such participant, or nothing to say");
        return out;
    }
    Message m;
    m.atMs = nowMs;
    m.from = kNotepadAi;
    m.to = to;
    m.body = text;
    m.notice = true;
    const Message &kept = record(m);
    deliverTo(kept, &out);
    out.sent.append(kept);
    return out;
}

bool AcpTeamRouter::requestReset(const QString &name)
{
    if (name == kOrchestrator || !isParticipant(name))
        return false;
    m_resetDue.insert(name);
    return true;
}

int AcpTeamRouter::startOver(qint64 nowMs)
{
    const int dropped = totalPending(); // passive notes are not messages anyone waits for
    m_inbox.clear();
    m_awaiting.clear();
    m_resetDue.clear();
    m_sinceUser = 0;
    Message m;
    m.atMs = nowMs;
    m.from = kNotepadAi;
    m.to = kOrchestrator;
    m.body = dropped == 0 ? QStringLiteral("The user started the team over in new chats.")
           : dropped == 1 ? QStringLiteral("The user started the team over in new chats; 1 undelivered message was "
                                           "dropped.")
                          : QStringLiteral("The user started the team over in new chats; %1 undelivered messages "
                                           "were dropped.")
                                .arg(dropped);
    m.notice = true;
    m.passive = true;
    record(m); // log only: the new sessions start clean
    return dropped;
}

bool AcpTeamRouter::hasDeliverable(const QString &name) const
{
    const auto it = m_inbox.constFind(name);
    if (it == m_inbox.constEnd())
        return false;
    return std::any_of(it->cbegin(), it->cend(), [](const Message &m) { return !m.passive; });
}

int AcpTeamRouter::pending(const QString &name) const
{
    const auto it = m_inbox.constFind(name);
    if (it == m_inbox.constEnd())
        return 0;
    return int(std::count_if(it->cbegin(), it->cend(), [](const Message &m) { return !m.passive; }));
}

QStringList AcpTeamRouter::pendingSenders(const QString &name) const
{
    QStringList senders;
    const auto it = m_inbox.constFind(name);
    if (it == m_inbox.constEnd())
        return senders;
    for (const Message &m : *it) {
        if (!m.notice && !senders.contains(m.from))
            senders.append(m.from);
    }
    return senders;
}

int AcpTeamRouter::totalPending() const
{
    int total = 0;
    for (auto it = m_inbox.cbegin(); it != m_inbox.cend(); ++it)
        total += pending(it.key());
    return total;
}

std::optional<AcpTeamRouter::Delivery> AcpTeamRouter::takeDelivery(const QString &name)
{
    if (!hasDeliverable(name))
        return std::nullopt;
    const QVector<Message> waiting = m_inbox.take(name);
    Delivery d;
    QStringList parts;
    parts.reserve(waiting.size());
    // Only a member's turn can owe an auto reply, and only to the orchestrator:
    // the orchestrator's reply text is for the user, and members never hear
    // from each other automatically. An auto reply owes nothing back (the
    // orchestrator owes nothing anyway), so two sessions never auto-reply to
    // each other forever.
    const bool toOrchestrator = name == kOrchestrator;
    QStringList answering; // senders of real messages this turn answers
    for (const Message &m : waiting) {
        parts.append(header(m) + QLatin1Char('\n') + m.body.trimmed());
        if (!m.passive)
            ++d.count;
        if (m.notice)
            continue;
        if (!d.senders.contains(m.from))
            d.senders.append(m.from);
        if (!toOrchestrator && !m.autoReply && !answering.contains(m.from))
            answering.append(m.from);
    }
    d.display = parts.join(QStringLiteral("\n\n"));
    QString footer;
    if (toOrchestrator) {
        footer = QStringLiteral("\n\n[NotepadAI note, not part of the messages] Your reply text here goes to the "
                                "user only. Members hear from you only through send_message.");
    } else if (!answering.isEmpty()) {
        QStringList quoted;
        for (const QString &s : std::as_const(answering))
            quoted.append(QLatin1Char('`') + s + QLatin1Char('`'));
        footer = QStringLiteral("\n\n[NotepadAI note, not part of the messages] Answer with send_message (to %1) "
                                "where an answer is needed. Your reply text here reaches nobody, unless you "
                                "end this turn without sending any message: then your last reply is sent to "
                                "`orchestrator`.")
                     .arg(quoted.join(QStringLiteral(", ")));
    }
    d.wire = d.display + footer;
    // The turn this delivery starts answers these senders. Senders of an
    // earlier turn that never ended (agent gone) are kept.
    QStringList &open = m_awaiting[name];
    for (const QString &s : std::as_const(answering)) {
        if (!open.contains(s))
            open.append(s);
    }
    return d;
}

QString AcpTeamRouter::autoReplyBody(TurnEnd end, const QString &lastReply)
{
    QString reply = lastReply.trimmed();
    if (reply.size() > kMaxAutoReplyChars)
        reply = reply.left(kMaxAutoReplyChars) + QStringLiteral("\n[… cut]");
    switch (end) {
    case TurnEnd::Cancelled:
        return reply.isEmpty() ? QStringLiteral("(The user cancelled the turn before any reply.)")
                               : QStringLiteral("(The user cancelled the turn.)\n") + reply;
    case TurnEnd::Failed:
        return reply.isEmpty() ? QStringLiteral("(The turn ended with an error.)")
                               : QStringLiteral("(The turn ended with an error.)\n") + reply;
    case TurnEnd::Exited:
        return reply.isEmpty() ? QStringLiteral("(The agent stopped before replying.)")
                               : QStringLiteral("(The agent stopped.)\n") + reply;
    case TurnEnd::Completed:
        break;
    }
    return reply.isEmpty() ? QStringLiteral("(The turn ended without a reply.)") : reply;
}

AcpTeamRouter::Outcome AcpTeamRouter::turnEnded(const QString &name, TurnEnd end, const QString &lastReply,
                                                qint64 nowMs)
{
    Outcome out;
    const auto it = m_awaiting.find(name);
    if (it == m_awaiting.end())
        return out;
    const QStringList answering = std::exchange(*it, {});
    m_awaiting.erase(it);
    // Empty: the orchestrator's turn, or the member sent a message this turn.
    if (answering.isEmpty() || name == kOrchestrator)
        return out;
    QString body = autoReplyBody(end, lastReply);
    // Tell the orchestrator whose messages went unanswered when they were
    // not (only) its own.
    if (answering != QStringList{QString(kOrchestrator)}) {
        QStringList quoted;
        quoted.reserve(answering.size());
        for (const QString &s : answering)
            quoted.append(QLatin1Char('`') + s + QLatin1Char('`'));
        body = QStringLiteral("(The turn answered messages from %1.)\n").arg(quoted.join(QStringLiteral(", "))) + body;
    }
    Message m;
    m.atMs = nowMs;
    m.from = name;
    m.to = QString(kOrchestrator);
    m.body = body;
    m.autoReply = true;
    const Message &kept = record(m);
    deliverTo(kept, &out);
    out.sent.append(kept);
    countMessage(nowMs, &out);
    return out;
}

bool AcpTeamRouter::setAgent(const QString &participant, const QString &agentId)
{
    if (participant == kOrchestrator) {
        m_team.orchestratorAgentId = agentId;
        return true;
    }
    for (AcpTeam::Member &member : m_team.members) {
        if (member.name == participant) {
            member.agentId = agentId;
            return true;
        }
    }
    return false;
}

AcpTeamRouter::Outcome AcpTeamRouter::sessionGone(const QString &name, qint64 nowMs)
{
    return turnEnded(name, TurnEnd::Exited, QString(), nowMs);
}

void AcpTeamRouter::countMessage(qint64 nowMs, Outcome *out)
{
    ++m_sinceUser;
    if (m_team.notifyEvery <= 0 || m_sinceUser % m_team.notifyEvery != 0)
        return;
    // The orchestrator is the one who can stop a loop (ADR 0008).
    Message notice;
    notice.atMs = nowMs;
    notice.from = kNotepadAi;
    notice.to = kOrchestrator;
    notice.body = loopNotice();
    notice.notice = true;
    const Message &kept = record(notice);
    deliverTo(kept, out);
    out->sent.append(kept);
}

QString AcpTeamRouter::loopNotice() const
{
    // Who talked to whom over the last notifyEvery counted messages.
    QMap<QString, int> pairs;
    int counted = 0;
    for (auto it = m_log.crbegin(); it != m_log.crend() && counted < m_team.notifyEvery; ++it) {
        if (it->notice)
            continue;
        ++counted;
        const QString a = std::min(it->from, it->to);
        const QString b = std::max(it->from, it->to);
        pairs[QStringLiteral("%1 ↔ %2").arg(a, b)] += 1;
    }
    QVector<std::pair<int, QString>> sorted;
    sorted.reserve(pairs.size());
    for (auto it = pairs.cbegin(); it != pairs.cend(); ++it)
        sorted.append({it.value(), it.key()});
    std::sort(sorted.begin(), sorted.end(), [](const auto &l, const auto &r) {
        return l.first != r.first ? l.first > r.first : l.second < r.second;
    });
    QString lines;
    for (const auto &p : std::as_const(sorted))
        lines += QStringLiteral("- %1: %2\n").arg(p.second).arg(p.first);
    return QStringLiteral("The team has sent %1 messages since the user last wrote. The last %2, by pair:\n%3"
                          "Check whether members are going around in circles. If they are, message them to "
                          "stop or wrap up, and tell the user where things stand.")
        .arg(m_sinceUser)
        .arg(counted)
        .arg(lines);
}

QString AcpTeamRouter::preamble(const QString &name) const
{
    return name == kOrchestrator ? orchestratorPreamble(m_team) : memberPreamble(m_team, name);
}

QString AcpTeamRouter::orchestratorPreamble(const AcpTeam::Definition &team)
{
    QString text = QStringLiteral("[NotepadAI team briefing, not part of the request]\n"
                                  "You are `orchestrator`, the orchestrator of the team \"%1\". The user talks "
                                  "to you; you hand work to the members and gather their results. Prefer "
                                  "giving work to members over doing it all yourself.\n\n")
                       .arg(team.name.simplified());
    if (!team.instructions.trimmed().isEmpty())
        text += QStringLiteral("Team instructions:\n%1\n\n").arg(team.instructions.trimmed());
    text += QStringLiteral("Members:\n");
    for (const AcpTeam::Member &m : team.members)
        text += jobLine(m.name, m.job);
    text += QLatin1Char('\n') + rules(true);
    return text;
}

QString AcpTeamRouter::memberPreamble(const AcpTeam::Definition &team, const QString &name)
{
    const AcpTeam::Member *self = AcpTeam::member(team, name);
    QString text = QStringLiteral("[NotepadAI team briefing, not part of the request]\n"
                                  "You are `%1`, a member of the team \"%2\". ")
                       .arg(name, team.name.simplified());
    text += ownJob(self ? self->job : QString());
    text += QStringLiteral("The team:\n");
    text += jobLine(kOrchestrator, QStringLiteral("hands out the work and talks to the user"));
    for (const AcpTeam::Member &m : team.members) {
        if (m.name != name)
            text += jobLine(m.name, m.job);
    }
    text += QLatin1Char('\n') + rules(false);
    return text;
}

