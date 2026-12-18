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

#include "AcpPermissionPrompt.h"
#include "AcpToolCallCard.h"

#include <QAbstractTextDocumentLayout>
#include <QEvent>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QResizeEvent>
#include <QSet>
#include <QTextBrowser>
#include <QTextDocument>
#include <QTimer>
#include <QVBoxLayout>

#include <cmath>

namespace {
constexpr int kMaxDiffPreviewHeightPx = 240;

QString resolvePermissionTitle(const AcpProtocol::AcpPermissionRequest &request)
{
    if (!request.toolName.isEmpty() || !request.toolKind.isEmpty()) {
        const bool placeholder = request.title.isEmpty()
            || AcpProtocol::isAntigravityPlaceholderTitle(request.toolName, request.title, request.toolKind);
        if (placeholder) {
            AcpProtocol::AcpToolCall tc;
            tc.name = request.toolName;
            tc.kind = request.toolKind;
            tc.title = request.title;
            tc.content = request.content;
            tc.rawInput = request.rawInput;
            const QString enriched = AcpToolCallCard::enrichedTitle(tc);
            if (!enriched.isEmpty())
                return enriched;
        } else if (AcpProtocol::isAntigravityFormattedTitle(request.toolName, request.title)) {
            return request.title;
        }
    }
    return request.title;
}
} // namespace

AcpPermissionPrompt::AcpPermissionPrompt(const AcpProtocol::AcpPermissionRequest &request,
                                         QWidget *parent)
    : QFrame(parent)
    , m_requestId(request.requestId)
    , m_request(request)
{
    setObjectName(QStringLiteral("permissionPrompt"));
    setFrameShape(QFrame::StyledPanel);
    setStyleSheet(QStringLiteral(
        "AcpPermissionPrompt { background: palette(alternate-base); "
        "border: 1px solid palette(highlight); border-radius: 4px; }"));

    auto *outer = new QVBoxLayout(this);
    outer->setContentsMargins(8, 6, 8, 6);
    outer->setSpacing(4);

    const QString resolvedTitle = resolvePermissionTitle(request);
    auto *title = new QLabel(resolvedTitle.isEmpty()
                                 ? tr("Agent requests permission")
                                 : resolvedTitle,
                             this);
    title->setObjectName(QStringLiteral("permissionTitle"));
    QFont tf = title->font();
    tf.setBold(true);
    title->setFont(tf);
    title->setWordWrap(true);
    title->setTextInteractionFlags(Qt::TextSelectableByMouse);
    outer->addWidget(title);

    if (!request.description.isEmpty()) {
        auto *desc = new QLabel(request.description, this);
        desc->setWordWrap(true);
        desc->setTextInteractionFlags(Qt::TextSelectableByMouse);
        desc->setStyleSheet(QStringLiteral("color: palette(placeholder-text);"));
        outer->addWidget(desc);
    }

    // Diff preview for file edits / writes (agy's permissionDiffContent).
    const QString diffHtml = AcpToolCallCard::renderDiffBlocksHtml(request.content, palette());
    if (!diffHtml.isEmpty()) {
        m_diffPreview = new QTextBrowser(this);
        m_diffPreview->setObjectName(QStringLiteral("permissionDiffPreview"));
        m_diffPreview->setReadOnly(true);
        m_diffPreview->setFrameShape(QFrame::NoFrame);
        m_diffPreview->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        m_diffPreview->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
        m_diffPreview->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        m_diffPreview->setStyleSheet(QStringLiteral("QTextBrowser { background: transparent; border: none; }"));
        m_diffPreview->document()->setDocumentMargin(0);
        m_diffPreview->setHtml(diffHtml);
        outer->addWidget(m_diffPreview);
        refitDiffPreview();
        QTimer::singleShot(0, this, &AcpPermissionPrompt::refitDiffPreview);
    }

    // agy's Auto review handed this call to the user: say why.
    if (request.autoReview && !request.autoReview->approved()) {
        auto *why = new QLabel(AcpProtocol::autoReviewEscalationText(*request.autoReview), this);
        why->setObjectName(QStringLiteral("autoReviewReason"));
        why->setWordWrap(true);
        why->setTextInteractionFlags(Qt::TextSelectableByMouse);
        why->setStyleSheet(QStringLiteral("color: palette(placeholder-text);"));
        outer->addWidget(why);
    }

    auto *btnRow = new QHBoxLayout();
    btnRow->setContentsMargins(0, 0, 0, 0);
    btnRow->setSpacing(6);
    btnRow->addStretch();

    QSet<QString> names;
    for (const auto &opt : request.options) {
        auto *btn = new QPushButton(opt.label.isEmpty() ? opt.id : opt.label, this);
        // The ACP kind (allow_once, allow_always, reject_once...) reads the same
        // for every agent; the option id when two options share a kind.
        const QString name = !opt.kind.isEmpty() && !names.contains(opt.kind) ? opt.kind : opt.id;
        names.insert(name);
        btn->setObjectName(name);
        if (opt.kind == QLatin1String("allow_always")) {
            btn->setStyleSheet(QStringLiteral(
                "QPushButton { background: palette(highlight); "
                "color: palette(highlighted-text); }"));
        }
        m_buttons.insert(opt.id, btn);
        if (!opt.kind.isEmpty() && !m_buttons.contains(opt.kind))
            m_buttons.insert(opt.kind, btn);
        const QString optionId = opt.id;
        const QString outcome = (opt.kind == QLatin1String("deny"))
                                    ? QStringLiteral("cancelled")
                                    : QStringLiteral("selected");
        connect(btn, &QPushButton::clicked, this, [this, optionId, outcome]() {
            emit choiceMade(m_requestId, outcome, optionId);
        });
        btnRow->addWidget(btn);
    }

    outer->addLayout(btnRow);
}

bool AcpPermissionPrompt::choose(const QString &optionIdOrKind)
{
    QPushButton *btn = m_buttons.value(optionIdOrKind);
    if (!btn)
        return false;
    btn->click();
    return true;
}

void AcpPermissionPrompt::resizeEvent(QResizeEvent *event)
{
    QFrame::resizeEvent(event);
    refitDiffPreview();
}

void AcpPermissionPrompt::changeEvent(QEvent *event)
{
    QFrame::changeEvent(event);
    if (event && event->type() == QEvent::PaletteChange && m_diffPreview) {
        renderDiffPreview();
    }
}

void AcpPermissionPrompt::renderDiffPreview()
{
    if (!m_diffPreview)
        return;
    const QString html = AcpToolCallCard::renderDiffBlocksHtml(m_request.content, palette());
    m_diffPreview->setHtml(html);
    refitDiffPreview();
}

void AcpPermissionPrompt::refitDiffPreview()
{
    if (!m_diffPreview)
        return;
    int availW = contentsRect().width() - 16; // outer layout left+right margins (8+8)
    if (availW < 64)
        availW = 280;
    QTextDocument *doc = m_diffPreview->document();
    doc->setTextWidth(availW);
    const int docH = static_cast<int>(std::ceil(doc->documentLayout()->documentSize().height())) + 4;
    const bool capped = docH > kMaxDiffPreviewHeightPx;
    m_diffPreview->setVerticalScrollBarPolicy(capped ? Qt::ScrollBarAsNeeded : Qt::ScrollBarAlwaysOff);
    m_diffPreview->setFixedHeight(qBound(24, docH, kMaxDiffPreviewHeightPx));
}
