/*
 * This file is part of Notepad Next.
 * Copyright 2026 NotepadAI contributors
 *
 * Notepad Next is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#ifndef ACP_TEAM_ROUTER_H
#define ACP_TEAM_ROUTER_H

#include <QHash>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVector>

#include <cstdint>
#include <optional>

#include "AcpTeam.h"

// The team messages of one team run (GLOSSARY, ADR 0008), without sessions:
// one mailbox per participant, the turns team messages started (for auto
// replies), the loop notice, and the text each prompt carries. Pure; the
// team manager feeds it what the sessions do. Participants are named as in
// the snapshot: `orchestrator` and the member names.
class AcpTeamRouter
{
public:
    struct Message
    {
        qint64 serial = 0;
        qint64 atMs = 0;
        QString from;
        QString to;
        QString body;
        bool autoReply = false;
        // From NotepadAI (loop notice, "started fresh"); never counted.
        bool notice = false;
        // Travels only with the next delivery; never starts a turn by itself.
        bool passive = false;
        // Sent with `fresh`: the recipient's session was due a reset first.
        bool fresh = false;
    };

    // What a change made deliverable: participants whose sessions should be
    // offered their waiting messages now.
    struct Outcome
    {
        QString error; // send() refused it; nothing changed
        QStringList wake;
        QVector<Message> sent; // auto replies and notices it produced
        // Members whose session starts over (new chat) before their next
        // delivery; the manager resets it at their next idle point.
        QStringList reset;
    };

    enum class TurnEnd : std::uint8_t { Completed, Cancelled, Failed, Exited };

    struct Delivery
    {
        QString display; // the bubble
        QString wire;    // what the agent receives
        QStringList senders;
        int count = 0;
    };

    static constexpr int kMaxLog = 2000; // kept at least; see record()
    static constexpr int kMaxAutoReplyChars = 12000;

    explicit AcpTeamRouter(AcpTeam::Definition team);

    const AcpTeam::Definition &team() const { return m_team; }
    // The agent that runs `participant` from now on, in this run only (the
    // user switched its session). False for a participant the run lacks.
    bool setAgent(const QString &participant, const QString &agentId);
    const QStringList &participants() const { return m_participants; }
    bool isParticipant(const QString &name) const { return m_participants.contains(name); }

    // A participant sent a team message (its send_message call completed).
    // `fresh` (orchestrator only, never to itself or to the orchestrator):
    // the recipient's session starts over before this message reaches it;
    // messages already waiting go to the new session, in order.
    Outcome send(const QString &from, const QString &to, const QString &body, qint64 nowMs, bool fresh = false);
    // New chat without a message (the user, ai.teamNewChat): false when
    // `name` is not a member.
    bool requestReset(const QString &name);
    // A reset waits for `name`'s next idle point (turn and its work ended).
    bool resetDue(const QString &name) const { return m_resetDue.contains(name); }
    // The manager is resetting (or opening) the session: clears the flag.
    bool takeReset(const QString &name) { return m_resetDue.remove(name); }
    // The user started the whole team over (new chat on the orchestrator,
    // members reset): every mailbox, owed auto reply, pending reset and the
    // loop count go; a notice records it in the log only (never delivered).
    // Returns how many undelivered messages were dropped.
    int startOver(qint64 nowMs);
    // A NotepadAI note for `to` that rides on its next delivery.
    void addNote(const QString &to, const QString &text, qint64 nowMs);
    // A NotepadAI notice that starts a turn of its own when `to` is idle (a
    // member's command may be stuck: nobody else would move the run on).
    Outcome sendNotice(const QString &to, const QString &text, qint64 nowMs);

    // Waiting messages that should start a turn (passive notes do not).
    bool hasDeliverable(const QString &name) const;
    int pending(const QString &name) const;
    int totalPending() const;
    // Who `name`'s undelivered messages are from (NotepadAI notes excluded),
    // first-seen order.
    QStringList pendingSenders(const QString &name) const;
    // Takes all of `name`'s waiting messages as one prompt and opens its turn. A
    // member turn that ends without sending any message auto-replies to the
    // orchestrator; the orchestrator's turn never does (its text is for the user).
    std::optional<Delivery> takeDelivery(const QString &name);
    bool inTurn(const QString &name) const { return m_awaiting.contains(name); }
    // The turn takeDelivery opened is over. `lastReply` is its last agent
    // message (or the error). Ignored when no such turn is open.
    Outcome turnEnded(const QString &name, TurnEnd end, const QString &lastReply, qint64 nowMs);
    // The participant's session is gone: its open turn ends as Exited and its
    // undelivered messages stay for the session that replaces it.
    Outcome sessionGone(const QString &name, qint64 nowMs);

    // The user typed in a session of the run: the loop counter restarts.
    void noteUserPrompt() { m_sinceUser = 0; }
    int sinceUser() const { return m_sinceUser; }
    const QVector<Message> &log() const { return m_log; }
    qint64 lastSerial() const { return m_serial; }

    // The briefing that leads a participant's first prompt.
    QString preamble(const QString &name) const;
    static QString orchestratorPreamble(const AcpTeam::Definition &team);
    static QString memberPreamble(const AcpTeam::Definition &team, const QString &name);
    static QString autoReplyBody(TurnEnd end, const QString &lastReply);

private:
    Message &record(Message m);
    void deliverTo(const Message &m, Outcome *out);
    // Counts a sent message; every notifyEvery-th sends the loop notice.
    void countMessage(qint64 nowMs, Outcome *out);
    QString loopNotice() const;

    AcpTeam::Definition m_team;
    QStringList m_participants;
    QHash<QString, QVector<Message>> m_inbox; // undelivered team messages per recipient
    // name -> senders its open turn answers, in delivery order; cleared once it
    // sends any message (always empty for the orchestrator).
    QHash<QString, QStringList> m_awaiting;
    QSet<QString> m_resetDue; // members whose session starts over before the next delivery
    QVector<Message> m_log;
    qint64 m_serial = 0;
    int m_sinceUser = 0;
};

#endif // ACP_TEAM_ROUTER_H
