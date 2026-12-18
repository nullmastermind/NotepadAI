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

#include "AcpUsageIndicator.h"

#include <QHBoxLayout>
#include <QLabel>
#include <QLocale>
#include <QProgressBar>
#include <QStringList>
#include <QStyle>

namespace {
constexpr const char *kStyleSheet =
    "QProgressBar { border: 1px solid palette(mid); border-radius: 2px; background: palette(base); text-align: center; }"
    "QProgressBar::chunk { background-color: #4caf50; }"
    "QProgressBar[level=\"warning\"]::chunk { background-color: #f0ad4e; }"
    "QProgressBar[level=\"error\"]::chunk { background-color: #d9534f; }";
}

AcpUsageIndicator::AcpUsageIndicator(QWidget *parent)
    : QWidget(parent)
{
    auto *layout = new QHBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(4);

    layout->addStretch();

    m_label = new QLabel(this);
    m_label->setAccessibleName(tr("Token usage"));
    m_label->setAccessibleDescription(tr("Total tokens used in the latest turn"));
    // Fixed sizePolicy so the label always shrinks back when the optional
    // cost suffix is dropped — otherwise the cached wider sizeHint leaves an
    // empty slot between label and bar.
    m_label->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Preferred);
    m_label->hide();

    m_bar = new QProgressBar(this);
    m_bar->setTextVisible(false);
    m_bar->setFixedHeight(6);
    m_bar->setMinimumWidth(40);
    m_bar->setMaximumWidth(70);
    m_bar->setAccessibleName(tr("Context window usage"));
    m_bar->setAccessibleDescription(tr("Fraction of the model's context window consumed"));
    m_bar->setStyleSheet(QString::fromLatin1(kStyleSheet));
    m_bar->hide();

    m_percentLabel = new QLabel(this);
    m_percentLabel->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Preferred);
    m_percentLabel->hide();

    layout->addWidget(m_label);
    layout->addWidget(m_bar);
    layout->addWidget(m_percentLabel);
}

QString AcpUsageIndicator::formatThousands(int value)
{
    return QString::number(value / 1000.0, 'f', 1) + QStringLiteral("k");
}

void AcpUsageIndicator::setUsage(const std::optional<AcpProtocol::AcpUsage> &usage)
{
    auto applyTooltip = [this](const QString &tip) {
        setToolTip(tip);
        m_label->setToolTip(tip);
        m_bar->setToolTip(tip);
        m_percentLabel->setToolTip(tip);
    };

    if (!usage.has_value()) {
        m_label->hide();
        m_bar->hide();
        m_percentLabel->hide();
        applyTooltip(QString());
        return;
    }

    const AcpProtocol::AcpUsage &u = *usage;

    // Prefer totalTokens (authoritative end-of-turn / running session total).
    // Fall back to inputTokens + outputTokens if the agent didn't send a total.
    std::optional<int> total = u.totalTokens;
    if (!total.has_value() && (u.inputTokens.has_value() || u.outputTokens.has_value())) {
        total = u.inputTokens.value_or(0) + u.outputTokens.value_or(0);
    }

    if (total.has_value()) {
        QString text = formatThousands(*total);
        if (u.costAmount.has_value()) {
            const QString currency = u.costCurrency.value_or(QStringLiteral("USD")).toLower();
            text += QStringLiteral(" (") + QString::number(*u.costAmount, 'f', 1)
                  + currency + QStringLiteral(")");
        }
        m_label->setText(text);
        m_label->adjustSize();
        m_label->show();
    } else {
        m_label->hide();
    }

    int pct = -1;
    if (u.maxTokens.has_value() && *u.maxTokens > 0 && total.has_value()) {
        const int used = *total;
        const int maxTok = *u.maxTokens;
        m_bar->setRange(0, maxTok);
        m_bar->setValue(qMin(used, maxTok));
        const double frac = static_cast<double>(used) / static_cast<double>(maxTok);
        QString level;
        if (frac >= 1.0) {
            level = QStringLiteral("error");
        } else if (frac >= 0.8) {
            level = QStringLiteral("warning");
        }
        m_bar->setProperty("level", level);
        // Re-polish so the new property triggers a stylesheet recomputation.
        m_bar->style()->unpolish(m_bar);
        m_bar->style()->polish(m_bar);
        m_bar->show();
        pct = static_cast<int>(frac * 100.0);
        m_percentLabel->setText(QString::number(pct) + QStringLiteral("%"));
        m_percentLabel->show();
    } else {
        m_bar->hide();
        m_percentLabel->hide();
    }

    // Build detailed hover tooltip with context occupancy and turn breakdown.
    const QLocale loc;
    QStringList tipLines;
    if (total.has_value() && u.maxTokens.has_value() && *u.maxTokens > 0) {
        tipLines.append(tr("Context: %1 / %2 (%3%)")
                            .arg(loc.toString(*total), loc.toString(*u.maxTokens))
                            .arg(pct));
    } else if (total.has_value()) {
        tipLines.append(tr("Tokens: %1").arg(loc.toString(*total)));
    }
    if (u.inputTokens.has_value())
        tipLines.append(tr("Input: %1").arg(loc.toString(*u.inputTokens)));
    if (u.outputTokens.has_value())
        tipLines.append(tr("Output: %1").arg(loc.toString(*u.outputTokens)));
    if (u.cachedReadTokens.has_value() && *u.cachedReadTokens > 0)
        tipLines.append(tr("Cached read: %1").arg(loc.toString(*u.cachedReadTokens)));
    if (u.cachedWriteTokens.has_value() && *u.cachedWriteTokens > 0)
        tipLines.append(tr("Cached write: %1").arg(loc.toString(*u.cachedWriteTokens)));
    if (u.thoughtTokens.has_value() && *u.thoughtTokens > 0)
        tipLines.append(tr("Thought: %1").arg(loc.toString(*u.thoughtTokens)));
    if (u.costAmount.has_value()) {
        const QString currency = u.costCurrency.value_or(QStringLiteral("USD"));
        tipLines.append(tr("Cost: %1 %2").arg(QString::number(*u.costAmount, 'f', 4), currency));
    }
    applyTooltip(tipLines.join(QLatin1Char('\n')));
}
