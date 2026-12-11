/*
 * This file is part of Notepad Next.
 * Copyright 2026 NotepadAI contributors
 *
 * Notepad Next is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#include "AcpTeamSettingsPage.h"

#include "AcpAgentIcons.h"
#include "AcpAgentManager.h"
#include "AcpAgentRegistry.h"
#include "AcpModelCatalog.h"
#include "AcpTeamRegistry.h"
#include "UsageStyle.h"

#include <QAbstractTextDocumentLayout>
#include <QApplication>
#include <QComboBox>
#include <QDir>
#include <QEvent>
#include <QFormLayout>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPainter>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStackedWidget>
#include <QStyledItemDelegate>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>
#include <QtMath>

#include <algorithm>

namespace {

constexpr int kIdRole = Qt::UserRole;
constexpr int kSubtitleRole = Qt::UserRole + 1;
constexpr int kAttentionRole = Qt::UserRole + 2;

constexpr int kRowPadH = 8;
constexpr int kRowPadV = 6;
constexpr int kRowIconSize = 20;
constexpr int kIconTextGap = 8;
constexpr int kLineGap = 2;
constexpr int kCardRadius = 6;
constexpr int kSectionGap = 8; // on top of the form's 6 px row spacing
constexpr int kInstructionLines = 5;
constexpr int kJobMinLines = 2;
constexpr int kJobMaxLines = 8;
constexpr int kSaveDelayMs = 400;

QPushButton *makeButton(const QString &text, const QString &tip, QWidget *parent)
{
    auto *b = new QPushButton(text, parent);
    b->setToolTip(tip);
    b->setAutoDefault(false);
    return b;
}

QToolButton *makeToolButton(const QString &tip, QWidget *parent)
{
    auto *b = new QToolButton(parent);
    b->setAutoRaise(true);
    b->setToolTip(tip);
    b->setAccessibleName(tip);
    return b;
}

// Two-line team row: the orchestrator's agent icon, the team name, and under
// it the member count, or "Not ready to start" in the warning colour.
// Selection, hover and focus come from the style.
class TeamItemDelegate : public QStyledItemDelegate
{
public:
    using QStyledItemDelegate::QStyledItemDelegate;

    QSize sizeHint(const QStyleOptionViewItem &option, const QModelIndex &) const override
    {
        const QFontMetrics fm(option.font);
        return {kRowIconSize + kIconTextGap + fm.averageCharWidth() * 14,
                std::max(kRowIconSize, fm.height() * 2 + kLineGap) + 2 * kRowPadV};
    }

    void paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const override
    {
        QStyleOptionViewItem opt = option;
        initStyleOption(&opt, index);
        const QWidget *widget = opt.widget;
        QStyle *style = widget ? widget->style() : QApplication::style();
        const QString name = opt.text;
        const QIcon icon = opt.icon;
        opt.text.clear();
        opt.icon = QIcon();
        style->drawControl(QStyle::CE_ItemViewItem, &opt, painter, widget);

        const bool enabled = opt.state.testFlag(QStyle::State_Enabled);
        const bool selected = opt.state.testFlag(QStyle::State_Selected);
        const QPalette::ColorGroup group = !enabled ? QPalette::Disabled
            : opt.state.testFlag(QStyle::State_Active) ? QPalette::Normal
                                                       : QPalette::Inactive;
        const QColor textColor = opt.palette.color(group, selected ? QPalette::HighlightedText : QPalette::Text);
        QColor subColor = opt.palette.color(group, QPalette::PlaceholderText);
        if (index.data(kAttentionRole).toBool())
            subColor = usagestyle::warningColor();
        if (selected) {
            subColor = textColor;
            subColor.setAlphaF(0.75F);
        }

        const QRect content = opt.rect.adjusted(kRowPadH, kRowPadV, -kRowPadH, -kRowPadV);
        int textLeft = content.left();
        if (!icon.isNull()) {
            const QRect iconRect(content.left(), content.center().y() - kRowIconSize / 2 + 1, kRowIconSize,
                                 kRowIconSize);
            icon.paint(painter, iconRect, Qt::AlignCenter, enabled ? QIcon::Normal : QIcon::Disabled);
            textLeft = iconRect.right() + 1 + kIconTextGap;
        }
        const int textWidth = content.right() - textLeft + 1;
        if (textWidth <= 0)
            return;
        const QFontMetrics fm(opt.font);
        const int lineHeight = fm.height();
        const int top = content.top() + (content.height() - (lineHeight * 2 + kLineGap)) / 2;

        painter->save();
        QFont nameFont = opt.font;
        nameFont.setWeight(QFont::DemiBold);
        painter->setFont(nameFont);
        painter->setPen(textColor);
        painter->drawText(QRect(textLeft, top, textWidth, lineHeight), Qt::AlignLeft | Qt::AlignVCenter,
                          QFontMetrics(nameFont).elidedText(name, Qt::ElideRight, textWidth));
        painter->setFont(opt.font);
        painter->setPen(subColor);
        painter->drawText(QRect(textLeft, top + lineHeight + kLineGap, textWidth, lineHeight),
                          Qt::AlignLeft | Qt::AlignVCenter,
                          fm.elidedText(index.data(kSubtitleRole).toString(), Qt::ElideRight, textWidth));
        painter->restore();
    }
};

// A member's box: a rounded 1 px border in the palette's Mid (ui-dna: Mid is
// for borders), no fill, so it reads on light and dark.
class MemberCardFrame : public QFrame
{
public:
    using QFrame::QFrame;

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        p.setPen(QPen(palette().color(QPalette::Mid), 1.0));
        p.setBrush(Qt::NoBrush);
        p.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), kCardRadius, kCardRadius);
    }
};

// Installed on value widgets (combos, spin boxes) inside the page's scroll
// area: the wheel scrolls the page and never changes the value under the
// pointer. Clicks and keys still change it.
class WheelScrollsPage : public QObject
{
public:
    explicit WheelScrollsPage(QAbstractScrollArea *scroll)
        : QObject(scroll)
        , m_scroll(scroll)
    {
    }

protected:
    bool eventFilter(QObject *, QEvent *event) override
    {
        if (event->type() != QEvent::Wheel)
            return false;
        QCoreApplication::sendEvent(m_scroll->verticalScrollBar(), event);
        return true;
    }

private:
    QAbstractScrollArea *m_scroll;
};

void wheelScrollsPage(QWidget *w, QObject *filter)
{
    w->setFocusPolicy(Qt::StrongFocus); // the wheel does not take focus either
    w->installEventFilter(filter);
}

// A member's job: plain text over several lines. Its height follows the
// wrapped text, from kJobMinLines up to kJobMaxLines, then it scrolls. The
// scroll bar only shows past the cap, where a narrower wrap keeps it past the
// cap, so the fit cannot flip back and forth (ui-dna).
class JobEdit : public QPlainTextEdit
{
public:
    JobEdit(const QString &text, QWidget *parent)
        : QPlainTextEdit(text, parent)
    {
        setTabChangesFocus(true);
        setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        connect(document(), &QTextDocument::contentsChanged, this, [this]() { fit(); });
        fit();
    }

protected:
    void resizeEvent(QResizeEvent *event) override
    {
        QPlainTextEdit::resizeEvent(event); // relays the document out for the new width
        fit();
    }

    void changeEvent(QEvent *event) override
    {
        QPlainTextEdit::changeEvent(event);
        if (event->type() == QEvent::FontChange)
            fit();
    }

private:
    void fit()
    {
        // QPlainTextDocumentLayout measures its height in wrapped lines.
        const int lines = std::max(1, qCeil(document()->documentLayout()->documentSize().height()));
        setVerticalScrollBarPolicy(lines > kJobMaxLines ? Qt::ScrollBarAsNeeded : Qt::ScrollBarAlwaysOff);
        const int shown = std::clamp(lines, kJobMinLines, kJobMaxLines);
        const int h = fontMetrics().lineSpacing() * shown
            + 2 * (frameWidth() + qRound(document()->documentMargin()));
        if (h != height())
            setFixedHeight(h);
    }
};

} // namespace

AcpTeamSettingsPage::AcpTeamSettingsPage(AcpTeamRegistry *teams, AcpAgentRegistry *agents, AcpAgentManager *models,
                                         QWidget *parent)
    : QWidget(parent)
    , m_teams(teams)
    , m_agents(agents)
    , m_models(models)
{
    auto *root = new QVBoxLayout(this);
    root->setSpacing(8);

    m_hint = new QLabel(tr("Teams appear in AI ▸ Start Team in Workspace, in this order. Drag a team to "
                           "reorder."),
                        this);
    m_hint->setWordWrap(true);
    m_mutedLabels.append(m_hint);
    root->addWidget(m_hint);

    auto *row = new QHBoxLayout;
    row->setSpacing(8);
    root->addLayout(row, 1);

    // Team list + its buttons; hidden while there is no team (the empty page
    // has its own Create button).
    m_listPane = new QWidget(this);
    auto *listColumn = new QVBoxLayout(m_listPane);
    listColumn->setContentsMargins(0, 0, 0, 0);
    listColumn->setSpacing(6);
    m_list = new QListWidget(m_listPane);
    m_list->setObjectName(QStringLiteral("teamList"));
    m_list->setSelectionMode(QAbstractItemView::SingleSelection);
    m_list->setDragDropMode(QAbstractItemView::InternalMove);
    m_list->setDefaultDropAction(Qt::MoveAction);
    m_list->setItemDelegate(new TeamItemDelegate(m_list));
    m_list->setMinimumWidth(180);
    m_list->setMaximumWidth(240);
    listColumn->addWidget(m_list, 1);
    auto *listButtons = new QHBoxLayout;
    listButtons->setSpacing(4);
    m_addTeam = makeButton(tr("Add"), tr("Add a team"), m_listPane);
    m_cloneTeam = makeButton(tr("Clone"), tr("Make a copy of the selected team"), m_listPane);
    m_removeTeam = makeButton(tr("Remove"), tr("Remove the selected team"), m_listPane);
    listButtons->addWidget(m_addTeam);
    listButtons->addWidget(m_cloneTeam);
    listButtons->addWidget(m_removeTeam);
    listColumn->addLayout(listButtons);
    row->addWidget(m_listPane);

    m_stack = new QStackedWidget(this);
    m_emptyPage = buildEmptyPage();
    m_editorPage = buildEditor();
    m_stack->addWidget(m_emptyPage);
    m_stack->addWidget(m_editorPage);
    row->addWidget(m_stack, 1);

    connect(m_list, &QListWidget::currentRowChanged, this, [this]() {
        if (m_loading)
            return;
        flushPendingEdit(); // the editor still shows the team being left
        loadEditor();
        updateButtons();
    });
    connect(m_list->model(), &QAbstractItemModel::rowsMoved, this,
            [this](const QModelIndex &, int start, int, const QModelIndex &, int destination) {
                if (m_loading || start < 0 || start >= m_teams->teams().size())
                    return;
                const QString id = m_teams->teams().at(start).id;
                m_committing = true;
                m_teams->moveTeam(id, destination > start ? destination - 1 : destination);
                m_committing = false;
            });
    connect(m_addTeam, &QPushButton::clicked, this, &AcpTeamSettingsPage::addTeam);
    connect(m_cloneTeam, &QPushButton::clicked, this, [this]() {
        flushPendingEdit();
        m_committing = true;
        const QString id = m_teams->cloneTeam(currentTeamId());
        m_committing = false;
        reloadList(id);
    });
    connect(m_removeTeam, &QPushButton::clicked, this, &AcpTeamSettingsPage::removeTeam);

    // Saving re-serialises every team: typing saves once it pauses.
    m_saveTimer = new QTimer(this);
    m_saveTimer->setSingleShot(true);
    m_saveTimer->setInterval(kSaveDelayMs);
    connect(m_saveTimer, &QTimer::timeout, this, &AcpTeamSettingsPage::commit);

    if (m_teams) {
        connect(m_teams, &AcpTeamRegistry::changed, this, [this]() {
            if (m_committing)
                return;
            flushPendingEdit();
            reloadList(currentTeamId());
        });
    }
    if (m_agents) {
        // Agent combos and list icons follow the agents; a removed one shows up as a problem.
        connect(m_agents, &AcpAgentRegistry::changed, this, [this]() {
            flushPendingEdit();
            reloadList(currentTeamId());
        });
    }

    applyPalette();
    fitInstructions();
    reloadList(QString());
}

AcpTeamSettingsPage::~AcpTeamSettingsPage()
{
    flushPendingEdit(); // the dialog closed while typing pauses
}

QWidget *AcpTeamSettingsPage::buildEmptyPage()
{
    auto *page = new QWidget(this);
    auto *outer = new QHBoxLayout(page);
    // A centred column: a word-wrapped label given an alignment in its layout
    // gets a height for the wrong width and clips, so the column sets the width.
    auto *column = new QWidget(page);
    column->setMaximumWidth(420);
    outer->addStretch(1);
    outer->addWidget(column, 4);
    outer->addStretch(1);
    auto *layout = new QVBoxLayout(column);
    layout->setSpacing(8);
    layout->addStretch(1);
    auto *title = new QLabel(tr("No teams yet"), column);
    title->setAlignment(Qt::AlignCenter);
    m_headings.append(title);
    layout->addWidget(title);
    auto *text = new QLabel(tr("A team is a group of agents that work on one task together. You talk to the "
                               "orchestrator; it hands parts of the work to the members and they report back."),
                            column);
    text->setWordWrap(true);
    text->setAlignment(Qt::AlignCenter);
    m_mutedLabels.append(text);
    layout->addWidget(text);
    auto *create = makeButton(tr("Create a team"), tr("Add a team"), column);
    m_emptyCreate = create;
    connect(create, &QPushButton::clicked, this, &AcpTeamSettingsPage::addTeam);
    auto *buttonRow = new QHBoxLayout;
    buttonRow->addStretch(1);
    buttonRow->addWidget(create);
    buttonRow->addStretch(1);
    layout->addLayout(buttonRow);
    layout->addStretch(2);
    return page;
}

QWidget *AcpTeamSettingsPage::buildEditor()
{
    auto *page = new QWidget(this);
    auto *pageLayout = new QVBoxLayout(page);
    pageLayout->setContentsMargins(0, 0, 0, 0);
    pageLayout->setSpacing(6);

    m_scroll = new QScrollArea(page);
    m_scroll->setFrameShape(QFrame::NoFrame);
    m_scroll->setWidgetResizable(true);
    m_scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    auto *content = new QWidget(m_scroll);
    m_scroll->setWidget(content);
    // Same background as the rest of the tab, not a darker panel.
    m_scroll->viewport()->setAutoFillBackground(false);
    content->setAutoFillBackground(false);
    m_wheelGuard = new WheelScrollsPage(m_scroll);
    pageLayout->addWidget(m_scroll, 1);

    // One form for every section, so the fields line up across them.
    auto *form = new QFormLayout(content);
    form->setContentsMargins(0, 0, 8, 0); // room before the scroll bar
    form->setHorizontalSpacing(8);
    form->setVerticalSpacing(6);
    form->setLabelAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    form->setRowWrapPolicy(QFormLayout::DontWrapRows);

    const auto heading = [this, content, form](const QString &text, bool first) {
        auto *label = new QLabel(text, content);
        if (!first)
            label->setContentsMargins(0, kSectionGap, 0, 0);
        m_headings.append(label);
        form->addRow(label);
    };
    const auto help = [this, content](const QString &text) {
        auto *label = new QLabel(text, content);
        label->setWordWrap(true);
        m_mutedLabels.append(label);
        return label;
    };

    heading(tr("Team"), true);
    m_name = new QLineEdit(content);
    m_name->setPlaceholderText(tr("e.g. Web app team"));
    m_name->setToolTip(tr("Shown in the Start Team menu and as the orchestrator's session name"));
    form->addRow(tr("Name:"), m_name);
    m_orchestrator = new QComboBox(content);
    m_orchestrator->setToolTip(tr("The agent that runs the orchestrator, the session you talk to"));
    wheelScrollsPage(m_orchestrator, m_wheelGuard);
    form->addRow(tr("Orchestrator:"), m_orchestrator);
    m_orchestratorPicker = makeModelPicker(m_orchestrator, content);
    form->addRow(tr("Model:"), m_orchestratorPicker.model);
    form->addRow(tr("Effort:"), m_orchestratorPicker.effort);
    auto *fetchRow = new QHBoxLayout;
    fetchRow->addWidget(m_orchestratorPicker.fetch);
    fetchRow->addWidget(m_orchestratorPicker.status, 1);
    form->addRow(QString(), fetchRow);
    form->addRow(QString(), help(tr("The orchestrator is the agent you talk to. It plans the work and hands "
                                    "parts of it to the members.")));
    m_instructions = new QPlainTextEdit(content);
    m_instructions->setPlaceholderText(tr("e.g. planner splits the task, dev writes the code, test checks it. "
                                          "Ask me before deleting files."));
    m_instructions->setTabChangesFocus(true);
    form->addRow(tr("Instructions:"), m_instructions);
    form->addRow(QString(), help(tr("How the team works: who does what and when to check with you. The "
                                    "orchestrator gets this when the team starts.")));

    heading(tr("Members"), false);
    form->addRow(help(tr("Each member is an agent the orchestrator can hand work to. A member opens in its "
                         "own session the first time it gets a message, with the orchestrator's permission "
                         "mode. Agent default leaves the model and effort to the agent.")));
    auto *cards = new QWidget(content);
    m_cardLayout = new QVBoxLayout(cards);
    m_cardLayout->setContentsMargins(0, 0, 0, 0);
    m_cardLayout->setSpacing(6);
    form->addRow(cards);
    m_noMembers = help(tr("No members yet. Add one so the orchestrator has someone to work with."));
    form->addRow(m_noMembers);
    m_addMember = makeButton(tr("Add member"), tr("Add a member to this team"), content);
    auto *addRow = new QHBoxLayout;
    addRow->addWidget(m_addMember);
    addRow->addStretch(1);
    form->addRow(addRow);

    heading(tr("Advanced"), false);
    m_notifyEvery = new QSpinBox(content);
    m_notifyEvery->setRange(0, AcpTeam::kMaxNotifyEvery);
    m_notifyEvery->setSpecialValueText(tr("Off"));
    m_notifyEvery->setPrefix(tr("Every "));
    m_notifyEvery->setSuffix(tr(" messages"));
    m_notifyEvery->setToolTip(tr("0 turns it off. Nothing is paused."));
    wheelScrollsPage(m_notifyEvery, m_wheelGuard);
    auto *notifyRow = new QHBoxLayout;
    notifyRow->addWidget(m_notifyEvery);
    notifyRow->addStretch(1);
    form->addRow(tr("Loop check:"), notifyRow);
    form->addRow(QString(), help(tr("After this many messages between agents since you last wrote, the "
                                    "orchestrator gets a summary of who messaged whom, so it can stop them "
                                    "going in circles.")));

    // Says why the team cannot start; hidden while there is nothing to say.
    m_problem = new QLabel(page);
    m_problem->setWordWrap(true);
    m_problem->setTextFormat(Qt::PlainText);
    // ui-dna status accent: the soft warning banner colours.
    m_problem->setStyleSheet(QStringLiteral("QLabel { background: #fff3cd; border: 1px solid #ffeeba; "
                                            "border-radius: 4px; color: #664d03; padding: 6px 8px; }"));
    m_problem->hide();
    pageLayout->addWidget(m_problem);

    connect(m_name, &QLineEdit::textEdited, this, &AcpTeamSettingsPage::scheduleSave);
    connect(m_instructions, &QPlainTextEdit::textChanged, this, &AcpTeamSettingsPage::scheduleSave);
    connect(m_notifyEvery, qOverload<int>(&QSpinBox::valueChanged), this, &AcpTeamSettingsPage::commit);
    connect(m_addMember, &QPushButton::clicked, this, &AcpTeamSettingsPage::addMember);
    return page;
}

QString AcpTeamSettingsPage::currentTeamId() const
{
    const QListWidgetItem *item = m_list->currentItem();
    return item ? item->data(kIdRole).toString() : QString();
}

void AcpTeamSettingsPage::selectTeam(const QString &id)
{
    for (int i = 0; i < m_list->count(); ++i) {
        if (m_list->item(i)->data(kIdRole).toString() == id) {
            m_list->setCurrentRow(i);
            return;
        }
    }
}

void AcpTeamSettingsPage::changeEvent(QEvent *event)
{
    QWidget::changeEvent(event);
    if (!m_saveTimer)
        return; // still constructing
    if (event->type() == QEvent::PaletteChange) {
        // Re-tints the button glyphs and the agent icons (combos, list).
        applyPalette();
        flushPendingEdit();
        reloadList(currentTeamId());
    } else if (event->type() == QEvent::FontChange) {
        applyPalette();
        fitInstructions();
    }
}

void AcpTeamSettingsPage::applyPalette()
{
    // A per-label style sheet, not setPalette: under the app's style sheet the
    // labels re-polished inside the scroll area lose a palette colour.
    const QString mutedSheet = QStringLiteral("QLabel { color: %1; }")
                                   .arg(palette().color(QPalette::PlaceholderText).name(QColor::HexArgb));
    for (QLabel *label : std::as_const(m_mutedLabels))
        label->setStyleSheet(mutedSheet);
    QFont headingFont = font();
    headingFont.setWeight(QFont::DemiBold);
    for (QLabel *label : std::as_const(m_headings))
        label->setFont(headingFont);

    const QColor glyph = palette().color(QPalette::ButtonText);
    const qreal dpr = devicePixelRatioF();
    const auto tinted = [&](const char *path) {
        return QIcon(usagestyle::tintedPixmap(QString::fromLatin1(path), glyph, 16, dpr));
    };
    m_iconUp = tinted(":/icons/chevron-up.svg");
    m_iconDown = tinted(":/icons/chevron-down.svg");
    m_iconRemove = tinted(":/icons/cross.svg");
    m_iconAdd = tinted(":/icons/plus.svg");
    m_addTeam->setIcon(m_iconAdd);
    m_emptyCreate->setIcon(m_iconAdd);
    m_addMember->setIcon(m_iconAdd);
    for (const MemberCard &card : std::as_const(m_cards)) {
        card.up->setIcon(m_iconUp);
        card.down->setIcon(m_iconDown);
        card.remove->setIcon(m_iconRemove);
    }
}

void AcpTeamSettingsPage::fitInstructions()
{
    // Five lines of the current font; the frame and document margins on top.
    const int margins = 2 * (m_instructions->frameWidth()
                             + qRound(m_instructions->document()->documentMargin()));
    m_instructions->setFixedHeight(m_instructions->fontMetrics().lineSpacing() * kInstructionLines + margins);
}

QString AcpTeamSettingsPage::problemOf(const AcpTeam::Definition &team) const
{
    AcpAgentRegistry *agents = m_agents;
    return AcpTeam::validate(team, [agents](const QString &id) { return !agents || agents->contains(id); });
}

void AcpTeamSettingsPage::refreshListItem(QListWidgetItem *item, const AcpTeam::Definition &team) const
{
    item->setText(team.name);
    item->setData(kIdRole, team.id);
    const QString problem = problemOf(team);
    const int n = static_cast<int>(team.members.size());
    item->setData(kSubtitleRole, !problem.isEmpty() ? tr("Not ready to start")
                                 : n == 1           ? tr("1 member")
                                                    : tr("%1 members").arg(n));
    item->setData(kAttentionRole, !problem.isEmpty());
    item->setToolTip(problem);
    QIcon icon;
    if (m_agents && m_agents->contains(team.orchestratorAgentId))
        icon = acpAgentIcon(m_agents->agent(team.orchestratorAgentId), palette());
    item->setIcon(icon);
}

void AcpTeamSettingsPage::reloadList(const QString &selectId)
{
    m_loading = true;
    {
        const QSignalBlocker blocker(m_list);
        m_list->clear();
        int select = -1;
        for (const AcpTeam::Definition &team : m_teams->teams()) {
            auto *item = new QListWidgetItem(m_list);
            refreshListItem(item, team);
            if (team.id == selectId)
                select = m_list->count() - 1;
        }
        if (select < 0 && m_list->count() > 0)
            select = 0;
        m_list->setCurrentRow(select);
    }
    m_loading = false;
    loadEditor();
    updateButtons();
}

void AcpTeamSettingsPage::fillAgentCombo(QComboBox *combo, const QString &agentId) const
{
    const QSignalBlocker blocker(combo);
    combo->clear();
    if (m_agents) {
        const QPalette pal = palette();
        for (const AcpAgentDefinition &agent : m_agents->agents())
            combo->addItem(acpAgentIcon(agent, pal), agent.name, agent.id);
    }
    int index = combo->findData(agentId);
    if (index < 0 && !agentId.isEmpty()) {
        combo->addItem(tr("%1 (removed)").arg(agentId), agentId);
        index = combo->count() - 1;
    }
    combo->setCurrentIndex(index);
}

void AcpTeamSettingsPage::clearMemberCards()
{
    for (const MemberCard &card : std::as_const(m_cards)) {
        m_cardLayout->removeWidget(card.frame);
        card.frame->hide();
        card.frame->deleteLater(); // may be running one of its own buttons' clicks
    }
    m_cards.clear();
}

void AcpTeamSettingsPage::addMemberCard(const AcpTeam::Member &member)
{
    MemberCard card;
    auto *frame = new MemberCardFrame(m_cardLayout->parentWidget());
    card.frame = frame;
    auto *grid = new QGridLayout(frame);
    grid->setContentsMargins(8, 6, 6, 8);
    grid->setHorizontalSpacing(8);
    grid->setVerticalSpacing(4);

    card.name = new QLineEdit(member.name, frame);
    card.name->setMaxLength(AcpTeam::kMaxNameLength);
    card.name->setPlaceholderText(tr("e.g. tester"));
    card.name->setToolTip(tr("Other agents use this name to message this member: lowercase letters, numbers, "
                             "- and _. What you type is converted."));
    card.agent = new QComboBox(frame);
    card.agent->setToolTip(tr("The agent that runs this member"));
    fillAgentCombo(card.agent, member.agentId);
    wheelScrollsPage(card.agent, m_wheelGuard);
    card.picker = makeModelPicker(card.agent, frame);
    fillModelPicker(card.picker, member.model, member.effort);
    card.job = new JobEdit(member.job, frame);
    card.job->setPlaceholderText(tr("What this member does, e.g. writes and runs the tests. Enter starts a new "
                                    "line."));
    card.job->setToolTip(tr("Everyone in the team sees it, so they know whom to ask"));

    const auto label = [frame](const QString &text, QWidget *buddy) {
        auto *l = new QLabel(text, frame);
        l->setBuddy(buddy);
        return l;
    };
    grid->addWidget(label(tr("Name"), card.name), 0, 0);
    grid->addWidget(label(tr("Agent"), card.agent), 0, 1);
    grid->addWidget(card.name, 1, 0);
    grid->addWidget(card.agent, 1, 1);
    grid->addWidget(label(tr("Model"), card.picker.model), 2, 0);
    grid->addWidget(label(tr("Effort"), card.picker.effort), 2, 1);
    grid->addWidget(card.picker.model, 3, 0);
    grid->addWidget(card.picker.effort, 3, 1);
    auto *fetchRow = new QHBoxLayout;
    fetchRow->addWidget(card.picker.fetch);
    fetchRow->addWidget(card.picker.status, 1);
    grid->addLayout(fetchRow, 4, 0, 1, 3);
    grid->addWidget(label(tr("Job"), card.job), 5, 0, 1, 2);
    grid->addWidget(card.job, 6, 0, 1, 3);
    grid->setColumnStretch(0, 1);
    grid->setColumnStretch(1, 1);

    auto *buttons = new QHBoxLayout;
    buttons->setSpacing(0);
    card.up = makeToolButton(tr("Move up"), frame);
    card.down = makeToolButton(tr("Move down"), frame);
    card.remove = makeToolButton(tr("Remove member"), frame);
    card.up->setIcon(m_iconUp);
    card.down->setIcon(m_iconDown);
    card.remove->setIcon(m_iconRemove);
    buttons->addWidget(card.up);
    buttons->addWidget(card.down);
    buttons->addWidget(card.remove);
    grid->addLayout(buttons, 1, 2);

    connect(card.name, &QLineEdit::textEdited, this, [this, edit = card.name](const QString &typed) {
        const QString normalized = AcpTeam::normalizeMemberName(typed);
        if (normalized != typed) {
            // Dropped characters sit before the cursor, so it moves back by as many.
            const int cursor = edit->cursorPosition() - static_cast<int>(typed.size() - normalized.size());
            edit->setText(normalized);
            edit->setCursorPosition(std::clamp(cursor, 0, static_cast<int>(normalized.size())));
        }
        scheduleSave();
    });
    connect(card.job, &QPlainTextEdit::textChanged, this, &AcpTeamSettingsPage::scheduleSave);
    connect(card.up, &QToolButton::clicked, this, [this, frame]() { moveMember(frame, -1); });
    connect(card.down, &QToolButton::clicked, this, [this, frame]() { moveMember(frame, 1); });
    connect(card.remove, &QToolButton::clicked, this, [this, frame]() { removeMember(frame); });

    m_cardLayout->addWidget(frame);
    m_cards.append(card);
}

AcpTeamSettingsPage::ModelPicker AcpTeamSettingsPage::makeModelPicker(QComboBox *agent, QWidget *parent)
{
    ModelPicker picker;
    picker.agent = agent;
    picker.model = new QComboBox(parent);
    picker.model->setToolTip(tr("The model this session starts on. Agent default leaves it to the agent."));
    picker.effort = new QComboBox(parent);
    picker.effort->setToolTip(tr("How much the model thinks before it answers. Agent default leaves it to the "
                                 "agent."));
    for (QComboBox *combo : {picker.model, picker.effort}) {
        combo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        combo->setMinimumContentsLength(12);
        wheelScrollsPage(combo, m_wheelGuard);
        connect(combo, qOverload<int>(&QComboBox::activated), this, &AcpTeamSettingsPage::commit);
    }
    picker.fetch = makeButton(tr("Fetch models"),
                              tr("Start the agent for a moment to list the models and effort levels it offers"),
                              parent);
    picker.fetch->setVisible(m_models != nullptr);
    picker.status = new QLabel(parent);
    picker.status->setWordWrap(true);
    picker.status->setTextFormat(Qt::PlainText);
    picker.status->hide();
    connect(picker.fetch, &QPushButton::clicked, this,
            [this, agent]() { fetchModels(agent->currentData().toString()); });
    // Another agent offers other models: back to its defaults.
    connect(agent, qOverload<int>(&QComboBox::activated), this, [this, picker]() {
        fillModelPicker(picker, QString(), QString());
        commit();
    });
    return picker;
}

void AcpTeamSettingsPage::fillModelPicker(const ModelPicker &picker, const QString &model,
                                          const QString &effort) const
{
    const QString agentId = picker.agent->currentData().toString();
    const bool known = m_agents && m_agents->contains(agentId);
    const std::optional<AcpModelCatalog::Catalog> catalog =
        m_models && known ? m_models->cachedModelCatalog(agentId) : std::nullopt;
    const auto fill = [this, &catalog](QComboBox *combo, const QList<AcpModelCatalog::Choice> *choices,
                                       const QString &agentDefault, const QString &current) {
        const QSignalBlocker blocker(combo);
        combo->clear();
        QString defaultName;
        if (choices) {
            for (const AcpModelCatalog::Choice &c : *choices) {
                if (c.value == agentDefault)
                    defaultName = c.name;
            }
        }
        combo->addItem(defaultName.isEmpty() ? tr("Agent default") : tr("Agent default (%1)").arg(defaultName),
                       QString());
        if (choices) {
            for (const AcpModelCatalog::Choice &c : *choices)
                combo->addItem(c.name, c.value);
        }
        int index = current.isEmpty() ? 0 : combo->findData(current);
        if (index < 0) { // saved before, or the agent stopped offering it
            combo->addItem(catalog ? tr("%1 (not offered)").arg(current) : current, current);
            index = combo->count() - 1;
        }
        combo->setCurrentIndex(index);
        // A fetched agent with nothing to choose: only its default.
        combo->setEnabled(!catalog || combo->count() > 1);
    };
    fill(picker.model, catalog ? &catalog->models : nullptr, catalog ? catalog->currentModel : QString(), model);
    fill(picker.effort, catalog ? &catalog->efforts : nullptr, catalog ? catalog->currentEffort : QString(),
         effort);

    const bool fetching = m_fetching.contains(agentId);
    picker.fetch->setEnabled(known && !fetching);
    picker.fetch->setText(fetching ? tr("Fetching…") : tr("Fetch models"));
    const QString error = m_fetchErrors.value(agentId);
    QString status;
    QColor color = palette().color(QPalette::PlaceholderText);
    if (fetching) {
        status = tr("Starting the agent to ask what it offers…");
    } else if (!error.isEmpty()) {
        status = tr("Could not list the models: %1").arg(error);
        color = usagestyle::warningColor();
    } else if (m_models && known && !catalog) {
        status = tr("Fetch models to choose one.");
    }
    picker.status->setText(status);
    picker.status->setStyleSheet(QStringLiteral("QLabel { color: %1; }").arg(color.name(QColor::HexArgb)));
    picker.status->setVisible(!status.isEmpty());
}

QVector<AcpTeamSettingsPage::ModelPicker> AcpTeamSettingsPage::modelPickers() const
{
    QVector<ModelPicker> pickers;
    pickers.reserve(m_cards.size() + 1);
    pickers.append(m_orchestratorPicker);
    for (const MemberCard &card : m_cards)
        pickers.append(card.picker);
    return pickers;
}

void AcpTeamSettingsPage::refreshModelPickers(const QString &agentId)
{
    for (const ModelPicker &picker : modelPickers()) {
        if (picker.agent->currentData().toString() == agentId)
            fillModelPicker(picker, picker.model->currentData().toString(), picker.effort->currentData().toString());
    }
}

void AcpTeamSettingsPage::fetchModels(const QString &agentId)
{
    if (!m_models || agentId.isEmpty() || m_fetching.contains(agentId))
        return;
    m_fetching.insert(agentId);
    m_fetchErrors.remove(agentId);
    refreshModelPickers(agentId);
    // `this` as the context: a page closed meanwhile is not called back.
    m_models->fetchModelCatalog(agentId, QDir::homePath(), this,
                                [this, agentId](const AcpModelCatalog::Catalog &, const QString &error) {
                                    m_fetching.remove(agentId);
                                    if (!error.isEmpty())
                                        m_fetchErrors.insert(agentId, error);
                                    refreshModelPickers(agentId);
                                });
}

int AcpTeamSettingsPage::cardIndex(const QFrame *card) const
{
    for (int i = 0; i < m_cards.size(); ++i) {
        if (m_cards.at(i).frame == card)
            return i;
    }
    return -1;
}

void AcpTeamSettingsPage::updateCardButtons()
{
    const int n = static_cast<int>(m_cards.size());
    for (int i = 0; i < n; ++i) {
        m_cards.at(i).up->setEnabled(i > 0);
        m_cards.at(i).down->setEnabled(i + 1 < n);
    }
    m_noMembers->setVisible(n == 0);
}

void AcpTeamSettingsPage::loadEditor()
{
    m_saveTimer->stop();
    const QString id = currentTeamId();
    if (id != m_editorTeamId)
        m_scroll->verticalScrollBar()->setValue(0); // another team starts at its top
    m_editorTeamId = id;
    m_stack->setCurrentWidget(id.isEmpty() ? m_emptyPage : m_editorPage);
    const bool anyTeam = m_list->count() > 0;
    m_listPane->setVisible(anyTeam);
    m_hint->setVisible(anyTeam);
    const AcpTeam::Definition team = m_teams->team(id);
    m_loading = true;
    {
        const QSignalBlocker b1(m_name);
        const QSignalBlocker b2(m_instructions);
        const QSignalBlocker b3(m_notifyEvery);
        m_name->setText(team.name);
        fillAgentCombo(m_orchestrator, team.orchestratorAgentId);
        fillModelPicker(m_orchestratorPicker, team.orchestratorModel, team.orchestratorEffort);
        if (m_instructions->toPlainText() != team.instructions)
            m_instructions->setPlainText(team.instructions);
        m_notifyEvery->setValue(id.isEmpty() ? AcpTeam::kDefaultNotifyEvery : team.notifyEvery);
        clearMemberCards();
        for (const AcpTeam::Member &member : team.members)
            addMemberCard(member);
        updateCardButtons();
    }
    m_loading = false;
    showProblem(id.isEmpty() ? QString() : problemOf(team));
}

AcpTeam::Definition AcpTeamSettingsPage::editedTeam() const
{
    AcpTeam::Definition team = m_teams->team(m_editorTeamId);
    team.name = m_name->text().trimmed();
    team.orchestratorAgentId = m_orchestrator->currentData().toString();
    team.orchestratorModel = m_orchestratorPicker.model->currentData().toString();
    team.orchestratorEffort = m_orchestratorPicker.effort->currentData().toString();
    team.instructions = m_instructions->toPlainText();
    team.notifyEvery = m_notifyEvery->value();
    team.members.clear();
    team.members.reserve(m_cards.size());
    for (const MemberCard &card : m_cards)
        team.members.append({card.name->text().trimmed(), card.job->toPlainText(), card.agent->currentData().toString(),
                             card.picker.model->currentData().toString(),
                             card.picker.effort->currentData().toString()});
    return team;
}

void AcpTeamSettingsPage::scheduleSave()
{
    if (!m_loading)
        m_saveTimer->start();
}

void AcpTeamSettingsPage::flushPendingEdit()
{
    if (m_saveTimer && m_saveTimer->isActive())
        commit();
}

void AcpTeamSettingsPage::commit()
{
    m_saveTimer->stop();
    if (m_loading || m_editorTeamId.isEmpty() || !m_teams->contains(m_editorTeamId))
        return;
    AcpTeam::Definition team = editedTeam();
    QString nameProblem;
    if (team.name.isEmpty())
        nameProblem = tr("Give the team a name.");
    else if (m_teams->nameTaken(team.name, team.id))
        nameProblem = tr("Another team is already named \"%1\". Choose another name.").arg(team.name);
    if (!nameProblem.isEmpty())
        team.name = m_teams->team(team.id).name; // keep the saved name
    m_committing = true;
    m_teams->updateTeam(team);
    m_committing = false;
    for (int i = 0; i < m_list->count(); ++i) {
        if (m_list->item(i)->data(kIdRole).toString() == team.id) {
            refreshListItem(m_list->item(i), team);
            break;
        }
    }
    showProblem(nameProblem.isEmpty() ? problemOf(team) : nameProblem);
}

void AcpTeamSettingsPage::showProblem(const QString &problem)
{
    m_problem->setText(problem);
    m_problem->setVisible(!problem.isEmpty());
}

void AcpTeamSettingsPage::addTeam()
{
    flushPendingEdit();
    AcpTeam::Definition team;
    int n = 1;
    do {
        team.name = n == 1 ? tr("New team") : tr("New team %1").arg(n);
        ++n;
    } while (m_teams->nameTaken(team.name));
    team.orchestratorAgentId = m_agents ? m_agents->defaultAgentId() : QString();
    m_committing = true;
    const QString id = m_teams->addTeam(team);
    m_committing = false;
    reloadList(id);
    m_name->setFocus();
    m_name->selectAll();
}

void AcpTeamSettingsPage::removeTeam()
{
    const QString id = currentTeamId();
    if (id.isEmpty())
        return;
    flushPendingEdit();
    const QString name = m_teams->team(id).name;
    const auto answer = QMessageBox::question(
        this, tr("Remove team"),
        tr("Remove the team \"%1\"? If it is running, it keeps working until you close it.").arg(name),
        QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Cancel);
    if (answer != QMessageBox::Yes || !m_teams->contains(id))
        return;
    const int row = m_list->currentRow();
    m_committing = true;
    m_teams->removeTeam(id);
    m_committing = false;
    const QVector<AcpTeam::Definition> &rest = m_teams->teams();
    reloadList(rest.isEmpty() ? QString() : rest.at(std::min(row, static_cast<int>(rest.size()) - 1)).id);
}

void AcpTeamSettingsPage::addMember()
{
    QStringList taken;
    for (const MemberCard &card : std::as_const(m_cards))
        taken.append(card.name->text().trimmed());
    AcpTeam::Member member;
    int n = static_cast<int>(m_cards.size()) + 1;
    do {
        member.name = QStringLiteral("member%1").arg(n++);
    } while (taken.contains(member.name));
    member.agentId = m_agents ? m_agents->defaultAgentId() : QString();
    addMemberCard(member);
    updateCardButtons();
    commit();
    const MemberCard &card = m_cards.constLast();
    card.name->setFocus();
    card.name->selectAll();
    // Bring the new card into view once the layout has placed it.
    QTimer::singleShot(0, m_scroll, [scroll = m_scroll, frame = QPointer<QFrame>(card.frame)]() {
        if (frame)
            scroll->ensureWidgetVisible(frame);
    });
}

void AcpTeamSettingsPage::removeMember(QFrame *card)
{
    const int i = cardIndex(card);
    if (i < 0)
        return;
    m_cardLayout->removeWidget(card);
    card->hide();
    card->deleteLater(); // its own Remove button is still on the stack
    m_cards.removeAt(i);
    updateCardButtons();
    commit();
}

void AcpTeamSettingsPage::moveMember(QFrame *card, int delta)
{
    const int i = cardIndex(card);
    const int target = i + delta;
    if (i < 0 || target < 0 || target >= m_cards.size())
        return;
    m_cardLayout->removeWidget(card);
    m_cardLayout->insertWidget(target, card);
    m_cards.move(i, target);
    // Tab order follows the cards (setTabOrder moves one widget, so chain them all).
    QWidget *previous = m_instructions;
    for (const MemberCard &c : std::as_const(m_cards)) {
        for (QWidget *w : {static_cast<QWidget *>(c.name), static_cast<QWidget *>(c.agent),
                           static_cast<QWidget *>(c.up), static_cast<QWidget *>(c.down),
                           static_cast<QWidget *>(c.remove), static_cast<QWidget *>(c.picker.model),
                           static_cast<QWidget *>(c.picker.effort), static_cast<QWidget *>(c.picker.fetch),
                           static_cast<QWidget *>(c.job)}) {
            QWidget::setTabOrder(previous, w);
            previous = w;
        }
    }
    QWidget::setTabOrder(previous, m_addMember);
    updateCardButtons();
    commit();
}

void AcpTeamSettingsPage::updateButtons()
{
    const bool hasTeam = !currentTeamId().isEmpty();
    m_cloneTeam->setEnabled(hasTeam);
    m_removeTeam->setEnabled(hasTeam);
}
