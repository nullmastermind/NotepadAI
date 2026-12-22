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

class QLabel;
class QTimer;
class QToolButton;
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
        // Commands the agent itself is asked about (agy): ACP has no call to
        // stop one, so Check and Stop send it a prompt instead.
        bool viaAgent = false;
        bool attention = false;  // needs a look: the status reads in full text colour
        qint64 startedAtMs = 0;  // epoch ms; > 0 shows the elapsed time after the status

        bool operator==(const Item &) const = default;
    };

    explicit AcpBackgroundTasksStrip(QWidget *parent = nullptr);

    void setItems(const QVector<Item> &items);
    const QVector<Item> &items() const { return m_items; }
    bool containsToolCall(const QString &toolCallId) const;

signals:
    void stopRequested(const QString &taskId);
    // `viaAgent` rows, by tool call id.
    void agentCheckRequested(const QString &toolCallId);
    void agentStopRequested(const QString &toolCallId);
    void toolCallActivated(const QString &toolCallId);

protected:
    void showEvent(QShowEvent *event) override;
    void hideEvent(QHideEvent *event) override;

private:
    struct ElapsedLabel
    {
        QLabel *label = nullptr;
        QString statusText;
        qint64 startedAtMs = 0;
    };

    void clearRows();
    QToolButton *addButton(QWidget *row, const char *objectName, const QString &text, const QString &toolTip);
    // Minutes are the finest unit shown, so the labels tick twice a minute and
    // only while the strip is on screen.
    void refreshElapsed();
    void updateTicking();

    QVector<Item> m_items;
    QVector<ElapsedLabel> m_elapsed; // visible rows with a start time
    QTimer *m_tick = nullptr;
    QVBoxLayout *m_listLayout = nullptr;
};

#endif // ACP_BACKGROUND_TASKS_STRIP_H
