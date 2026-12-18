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

#include "AcpBackgroundTasksStrip.h"

#include <QFontMetrics>
#include <QHBoxLayout>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QResizeEvent>
#include <QToolButton>
#include <QVBoxLayout>

#include <functional>

namespace {

constexpr int kMaxVisibleRows = 4;
constexpr int kDotSizePx = 8;

// Static palette-derived indicator dot (ui-dna.md: no timer repaints, palette
// roles only so light and dark themes both read clearly).
class TaskDot final : public QWidget
{
public:
    explicit TaskDot(AcpBackgroundTasksStrip::Item::Kind kind, QWidget *parent)
        : QWidget(parent)
        , m_kind(kind)
    {
        setFixedSize(kDotSizePx, kDotSizePx);
        setAttribute(Qt::WA_TransparentForMouseEvents);
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        p.setPen(Qt::NoPen);
        const QPalette::ColorRole role = (m_kind == AcpBackgroundTasksStrip::Item::Kind::Running)
            ? QPalette::Highlight
            : QPalette::PlaceholderText;
        p.setBrush(palette().color(role));
        p.drawEllipse(QRectF(1.0, 1.0, width() - 2.0, height() - 2.0));
    }

private:
    AcpBackgroundTasksStrip::Item::Kind m_kind;
};

// Single-line eliding label so narrow side docks never overflow horizontally.
class ElidingTaskLabel final : public QLabel
{
public:
    explicit ElidingTaskLabel(const QString &fullText, QWidget *parent)
        : QLabel(parent)
        , m_fullText(fullText)
    {
        setTextFormat(Qt::PlainText);
        setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        setMinimumWidth(0);
        setWordWrap(false);
        updateElided();
    }

    QSize sizeHint() const override
    {
        const QFontMetrics fm(font());
        return QSize(qMin(fm.horizontalAdvance(m_fullText), 240), fm.height());
    }

protected:
    void resizeEvent(QResizeEvent *event) override
    {
        QLabel::resizeEvent(event);
        updateElided();
    }

private:
    void updateElided()
    {
        const int w = width();
        if (w <= 0) {
            setText(m_fullText);
            return;
        }
        const QFontMetrics fm(font());
        setText(fm.elidedText(m_fullText, Qt::ElideRight, w));
    }

    QString m_fullText;
};

class ClickableTaskRow final : public QWidget
{
public:
    explicit ClickableTaskRow(QWidget *parent)
        : QWidget(parent)
    {
    }

    std::function<void()> onClicked;

protected:
    void mouseReleaseEvent(QMouseEvent *event) override
    {
        if (event && event->button() == Qt::LeftButton && onClicked && rect().contains(event->pos())) {
            onClicked();
            event->accept();
            return;
        }
        QWidget::mouseReleaseEvent(event);
    }
};

} // namespace

AcpBackgroundTasksStrip::AcpBackgroundTasksStrip(QWidget *parent)
    : QWidget(parent)
{
    setObjectName(QStringLiteral("acpBackgroundTasksStrip"));
    setStyleSheet(QStringLiteral(
        "QWidget#acpBackgroundTasksStrip { background: palette(alternate-base); "
        "border: 1px solid palette(mid); border-radius: 4px; }"
        "QLabel#bgTaskTime { color: palette(placeholder-text); background: transparent; border: none; }"
        "QLabel#bgTaskTitle { color: palette(text); background: transparent; border: none; }"
        "QLabel#bgTaskStatus { color: palette(placeholder-text); background: transparent; border: none; }"
        "QLabel#bgTaskMore { color: palette(placeholder-text); background: transparent; border: none; }"
        "QToolButton#bgTaskStop { color: palette(placeholder-text); background: transparent; "
        "border: none; padding: 1px 4px; border-radius: 3px; }"
        "QToolButton#bgTaskStop:hover { color: palette(text); background: palette(midlight); }"));

    m_listLayout = new QVBoxLayout(this);
    m_listLayout->setContentsMargins(8, 5, 8, 5);
    m_listLayout->setSpacing(4);

    hide();
}

void AcpBackgroundTasksStrip::clearRows()
{
    if (!m_listLayout)
        return;
    while (m_listLayout->count() > 0) {
        QLayoutItem *item = m_listLayout->takeAt(0);
        if (!item)
            break;
        if (QWidget *w = item->widget()) {
            w->hide();
            w->setParent(nullptr);
            w->deleteLater();
        }
        delete item;
    }
}

bool AcpBackgroundTasksStrip::containsToolCall(const QString &toolCallId) const
{
    if (toolCallId.isEmpty())
        return false;
    for (const Item &item : m_items) {
        if (item.toolCallId == toolCallId)
            return true;
    }
    return false;
}

void AcpBackgroundTasksStrip::setItems(const QVector<Item> &items)
{
    if (items == m_items)
        return;
    m_items = items;
    clearRows();
    if (m_items.isEmpty()) {
        hide();
        return;
    }

    const int visibleCount = qMin(static_cast<int>(m_items.size()), kMaxVisibleRows);
    for (int i = 0; i < visibleCount; ++i) {
        const Item &item = m_items.at(i);
        auto *row = new ClickableTaskRow(this);
        row->setObjectName(QStringLiteral("bgTaskRow"));
        if (!item.tooltip.isEmpty())
            row->setToolTip(item.tooltip);
        if (!item.toolCallId.isEmpty()) {
            row->setCursor(Qt::PointingHandCursor);
            const QString tcId = item.toolCallId;
            row->onClicked = [this, tcId]() { emit toolCallActivated(tcId); };
        }

        auto *hl = new QHBoxLayout(row);
        hl->setContentsMargins(0, 0, 0, 0);
        hl->setSpacing(6);

        hl->addWidget(new TaskDot(item.kind, row), 0, Qt::AlignVCenter);

        if (!item.timeLabel.isEmpty()) {
            auto *timeLbl = new QLabel(item.timeLabel, row);
            timeLbl->setObjectName(QStringLiteral("bgTaskTime"));
            timeLbl->setTextFormat(Qt::PlainText);
            timeLbl->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Preferred);
            hl->addWidget(timeLbl, 0, Qt::AlignVCenter);
        }

        auto *titleLbl = new ElidingTaskLabel(item.title, row);
        titleLbl->setObjectName(QStringLiteral("bgTaskTitle"));
        if (!item.tooltip.isEmpty())
            titleLbl->setToolTip(item.tooltip);
        hl->addWidget(titleLbl, 1, Qt::AlignVCenter);

        if (!item.statusText.isEmpty()) {
            auto *statusLbl = new QLabel(item.statusText, row);
            statusLbl->setObjectName(QStringLiteral("bgTaskStatus"));
            statusLbl->setTextFormat(Qt::PlainText);
            statusLbl->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Preferred);
            hl->addWidget(statusLbl, 0, Qt::AlignVCenter);
        }

        if (item.canStop && !item.stopTaskId.isEmpty()) {
            auto *stopBtn = new QToolButton(row);
            stopBtn->setObjectName(QStringLiteral("bgTaskStop"));
            stopBtn->setAutoRaise(true);
            stopBtn->setText(QStringLiteral("×"));
            stopBtn->setToolTip(tr("Stop background task"));
            stopBtn->setAccessibleName(tr("Stop background task"));
            const QString taskId = item.stopTaskId;
            connect(stopBtn, &QToolButton::clicked, this, [this, taskId]() {
                emit stopRequested(taskId);
            });
            hl->addWidget(stopBtn, 0, Qt::AlignVCenter);
        }

        m_listLayout->addWidget(row);
    }

    if (m_items.size() > kMaxVisibleRows) {
        auto *more = new QLabel(tr("+%1 more background tasks").arg(m_items.size() - kMaxVisibleRows), this);
        more->setObjectName(QStringLiteral("bgTaskMore"));
        more->setTextFormat(Qt::PlainText);
        m_listLayout->addWidget(more);
    }

    show();
}
