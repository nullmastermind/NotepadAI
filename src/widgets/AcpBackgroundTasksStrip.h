/*
 * This file is part of Notepad Next.
 * Copyright 2026 NotepadAI contributors
 *
 * Notepad Next is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * Notepad Next is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with Notepad Next.  If not, see <https://www.gnu.org/licenses/>.
 */

#ifndef ACP_BACKGROUND_TASKS_STRIP_H
#define ACP_BACKGROUND_TASKS_STRIP_H

#include <QString>
#include <QVector>
#include <QWidget>

#include <cstdint>

class QVBoxLayout;

// Compact composer-adjacent strip listing live background work across all ACP
// agents (agy background workflows/commands/schedules, Claude Code async tasks
// and Monitor watches, etc.). Hidden with zero height when empty.
class AcpBackgroundTasksStrip : public QWidget
{
    Q_OBJECT

public:
    struct Item
    {
        enum class Kind : std::uint8_t { Running, Scheduled };

        Kind kind = Kind::Running;
        QString id;          // stable dedup key (toolCallId / taskId / jobId)
        QString toolCallId;  // optional card id to reveal when clicked
        QString stopTaskId;  // non-empty when the agent supports stopping this task
        QString timeLabel;   // e.g. "[10:19:39]" or cron schedule; empty if unknown
        QString title;       // concise single-line description
        QString statusText;  // e.g. "running", "watching", "scheduled", "recurring"
        QString tooltip;     // full untruncated detail on hover
        bool canStop = false;

        bool operator==(const Item &) const = default;
    };

    explicit AcpBackgroundTasksStrip(QWidget *parent = nullptr);

    void setItems(const QVector<Item> &items);
    const QVector<Item> &items() const { return m_items; }
    bool containsToolCall(const QString &toolCallId) const;

signals:
    void stopRequested(const QString &taskId);
    void toolCallActivated(const QString &toolCallId);

private:
    void clearRows();

    QVector<Item> m_items;
    QVBoxLayout *m_listLayout = nullptr;
};

#endif // ACP_BACKGROUND_TASKS_STRIP_H
