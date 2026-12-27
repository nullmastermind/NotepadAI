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

#include "AcpSessionModel.h"

#include "GrillMeForm.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QLoggingCategory>
#include <QMetaObject>
#include <QTimer>
#include <algorithm>
#include <utility>

#include "AcpHistoryStore.h"
#include "DataPaths.h"

using namespace AcpProtocol;

namespace {

constexpr int kPersistSnapshotDebounceMs = 500;

QString defaultHistoryDir()
{
    return DataPaths::appDataLocation() + QStringLiteral("/acp-history");
}

QJsonArray contentBlocksToJson(const QVector<AcpContentBlock> &blocks)
{
    QJsonArray arr;
    for (const auto &b : blocks) {
        arr.append(contentBlockToJson(b));
    }
    return arr;
}

QVector<AcpContentBlock> contentBlocksFromJson(const QJsonArray &arr)
{
    QVector<AcpContentBlock> out;
    out.reserve(arr.size());
    for (const auto v : arr) {
        if (v.isObject()) {
            out.append(contentBlockFromJson(v.toObject()));
        }
    }
    return out;
}

QJsonObject usageToJson(const AcpUsage &u)
{
    QJsonObject obj;
    obj.insert(QStringLiteral("inputTokens"),
               u.inputTokens.has_value() ? QJsonValue(*u.inputTokens) : QJsonValue());
    obj.insert(QStringLiteral("outputTokens"),
               u.outputTokens.has_value() ? QJsonValue(*u.outputTokens) : QJsonValue());
    if (u.cachedReadTokens.has_value())
        obj.insert(QStringLiteral("cachedReadTokens"), *u.cachedReadTokens);
    if (u.cachedWriteTokens.has_value())
        obj.insert(QStringLiteral("cachedWriteTokens"), *u.cachedWriteTokens);
    if (u.thoughtTokens.has_value())
        obj.insert(QStringLiteral("thoughtTokens"), *u.thoughtTokens);
    obj.insert(QStringLiteral("totalTokens"),
               u.totalTokens.has_value() ? QJsonValue(*u.totalTokens) : QJsonValue());
    obj.insert(QStringLiteral("maxTokens"),
               u.maxTokens.has_value() ? QJsonValue(*u.maxTokens) : QJsonValue());
    obj.insert(QStringLiteral("costAmount"),
               u.costAmount.has_value() ? QJsonValue(*u.costAmount) : QJsonValue());
    obj.insert(QStringLiteral("costCurrency"),
               u.costCurrency.has_value() ? QJsonValue(*u.costCurrency) : QJsonValue());
    return obj;
}

AcpUsage usageFromJson(const QJsonObject &obj)
{
    AcpUsage u;
    const auto in = obj.value(QStringLiteral("inputTokens"));
    if (in.isDouble()) {
        u.inputTokens = in.toInt();
    }
    const auto out = obj.value(QStringLiteral("outputTokens"));
    if (out.isDouble()) {
        u.outputTokens = out.toInt();
    }
    const auto cr = obj.value(QStringLiteral("cachedReadTokens"));
    if (cr.isDouble()) {
        u.cachedReadTokens = cr.toInt();
    }
    const auto cw = obj.value(QStringLiteral("cachedWriteTokens"));
    if (cw.isDouble()) {
        u.cachedWriteTokens = cw.toInt();
    }
    const auto th = obj.value(QStringLiteral("thoughtTokens"));
    if (th.isDouble()) {
        u.thoughtTokens = th.toInt();
    }
    const auto tot = obj.value(QStringLiteral("totalTokens"));
    if (tot.isDouble()) {
        u.totalTokens = tot.toInt();
    }
    const auto mx = obj.value(QStringLiteral("maxTokens"));
    if (mx.isDouble()) {
        u.maxTokens = mx.toInt();
    }
    const auto amt = obj.value(QStringLiteral("costAmount"));
    if (amt.isDouble()) {
        u.costAmount = amt.toDouble();
    }
    const auto cur = obj.value(QStringLiteral("costCurrency"));
    if (cur.isString()) {
        u.costCurrency = cur.toString();
    }
    return u;
}

// The agent's catalogs, so a restored session shows its commands and
// model / mode / effort pickers before its agent starts.
QJsonObject agentMetaToJson(const QList<AcpCommandInfo> &commands, bool advertisesGoal,
                            const QList<AcpModeInfo> &modes, const QString &currentMode,
                            const QList<AcpModelInfo> &models, const QString &currentModel,
                            const QList<AcpConfigOption> &options)
{
    QJsonArray cmds;
    for (const AcpCommandInfo &c : commands) {
        QJsonObject o;
        o.insert(QStringLiteral("name"), c.name);
        if (!c.description.isEmpty())
            o.insert(QStringLiteral("description"), c.description);
        if (!c.inputHint.isEmpty())
            o.insert(QStringLiteral("hint"), c.inputHint);
        cmds.append(o);
    }
    QJsonArray modeArr;
    for (const AcpModeInfo &m : modes) {
        modeArr.append(QJsonObject{{QStringLiteral("id"), m.id},
                                   {QStringLiteral("name"), m.name},
                                   {QStringLiteral("description"), m.description}});
    }
    QJsonArray modelArr;
    for (const AcpModelInfo &m : models) {
        modelArr.append(QJsonObject{{QStringLiteral("id"), m.id},
                                    {QStringLiteral("name"), m.name},
                                    {QStringLiteral("description"), m.description}});
    }
    QJsonArray optArr;
    for (const AcpConfigOption &opt : options) {
        QJsonArray choices;
        for (const AcpConfigOptionChoice &ch : opt.options) {
            QJsonObject cho{{QStringLiteral("value"), ch.value}, {QStringLiteral("name"), ch.name}};
            if (!ch.description.isEmpty())
                cho.insert(QStringLiteral("description"), ch.description);
            choices.append(cho);
        }
        QJsonObject o;
        o.insert(QStringLiteral("id"), opt.id);
        o.insert(QStringLiteral("name"), opt.name);
        if (!opt.description.isEmpty())
            o.insert(QStringLiteral("description"), opt.description);
        if (!opt.category.isEmpty())
            o.insert(QStringLiteral("category"), opt.category);
        o.insert(QStringLiteral("currentValue"), opt.currentValue);
        o.insert(QStringLiteral("options"), choices);
        optArr.append(o);
    }
    QJsonObject meta;
    meta.insert(QStringLiteral("commands"), cmds);
    if (advertisesGoal)
        meta.insert(QStringLiteral("advertisesGoal"), true);
    meta.insert(QStringLiteral("modes"), modeArr);
    meta.insert(QStringLiteral("currentMode"), currentMode);
    meta.insert(QStringLiteral("models"), modelArr);
    meta.insert(QStringLiteral("currentModel"), currentModel);
    meta.insert(QStringLiteral("configOptions"), optArr);
    return meta;
}

QJsonObject messageToJson(const AcpMessage &m)
{
    QJsonObject mo;
    mo.insert(QStringLiteral("role"), m.role);
    mo.insert(QStringLiteral("content"), contentBlocksToJson(m.content));
    mo.insert(QStringLiteral("timestamp"), QJsonValue(static_cast<double>(m.timestamp)));
    if (m.command.has_value()) {
        mo.insert(QStringLiteral("command"), *m.command);
    }
    if (m.exitCode.has_value()) {
        mo.insert(QStringLiteral("exitCode"), *m.exitCode);
    }
    if (m.fromGoalAgent) {
        mo.insert(QStringLiteral("fromGoalAgent"), true);
    }
    if (m.fromGoalJudge) {
        mo.insert(QStringLiteral("fromGoalJudge"), true);
    }
    if (!m.marker.isEmpty()) {
        mo.insert(QStringLiteral("marker"), m.marker);
    }
    return mo;
}

AcpMessage messageFromJson(const QJsonObject &mo)
{
    AcpMessage msg;
    msg.role = mo.value(QStringLiteral("role")).toString();
    msg.content = contentBlocksFromJson(mo.value(QStringLiteral("content")).toArray());
    msg.timestamp = static_cast<qint64>(mo.value(QStringLiteral("timestamp")).toDouble());
    const QJsonValue cmd = mo.value(QStringLiteral("command"));
    if (cmd.isString()) {
        msg.command = cmd.toString();
    }
    const QJsonValue ec = mo.value(QStringLiteral("exitCode"));
    if (ec.isDouble()) {
        msg.exitCode = ec.toInt();
    }
    msg.fromGoalAgent = mo.value(QStringLiteral("fromGoalAgent")).toBool(false);
    msg.fromGoalJudge = mo.value(QStringLiteral("fromGoalJudge")).toBool(false);
    msg.marker = mo.value(QStringLiteral("marker")).toString();
    return msg;
}

QJsonObject timelineEntryToJson(const AcpTimelineEntry &e)
{
    QJsonObject eo;
    if (e.kind == AcpTimelineEntry::Kind::ToolCall) {
        eo.insert(QStringLiteral("type"), QStringLiteral("tool_call"));
        eo.insert(QStringLiteral("toolCallId"), e.toolCallId);
    } else {
        eo.insert(QStringLiteral("type"), QStringLiteral("message"));
        eo.insert(QStringLiteral("messageIndex"), e.messageIndex);
    }
    return eo;
}

// The group of a tool-call entry is its call's; finishLoad fills it in.
AcpTimelineEntry timelineEntryFromJson(const QJsonObject &eo)
{
    AcpTimelineEntry entry;
    if (eo.value(QStringLiteral("type")).toString() == QLatin1String("tool_call")) {
        entry.kind = AcpTimelineEntry::Kind::ToolCall;
        entry.toolCallId = eo.value(QStringLiteral("toolCallId")).toString();
    } else {
        entry.kind = AcpTimelineEntry::Kind::Message;
        entry.messageIndex = eo.value(QStringLiteral("messageIndex")).toInt(-1);
    }
    return entry;
}

QJsonValue usageJsonValue(const std::optional<AcpUsage> &usage)
{
    return usage.has_value() ? QJsonValue(usageToJson(*usage)) : QJsonValue();
}

// One journal record: compact JSON on one line.
void appendJournalLine(QByteArray &out, const QJsonObject &record)
{
    out += QJsonDocument(record).toJson(QJsonDocument::Compact);
    out += '\n';
}

// Places `value` at `index` of a vector rebuilt in order: replaces an existing
// item, appends the next one; a gap means the journal does not fit its base.
template <typename T>
bool placeAt(QVector<T> &items, int index, T value)
{
    if (index < 0 || index > items.size())
        return false;
    if (index == items.size())
        items.append(std::move(value));
    else
        items[index] = std::move(value);
    return true;
}

} // namespace

AcpSessionModel::AcpSessionModel(QString sessionId, QString projectId, QObject *parent)
    : AcpSessionModel(std::move(sessionId), std::move(projectId), QString(), parent)
{
}

AcpSessionModel::AcpSessionModel(QString sessionId,
                                 QString projectId,
                                 QString historyDirOverride,
                                 QObject *parent)
    : QObject(parent)
    , m_sessionId(std::move(sessionId))
    , m_projectId(std::move(projectId))
    , m_historyDirOverride(std::move(historyDirOverride))
{
    // History journal: what the view is told about is what changed on disk.
    // Tracked only while journaling: a snapshot covers everything anyway.
    connect(this, &AcpSessionModel::toolCallAddedOrUpdated, this, [this](const QString &id) {
        if (m_historyStore && !m_snapshotDue)
            m_dirtyToolCalls.insert(id);
    });
    connect(this, &AcpSessionModel::messageAppended, this, &AcpSessionModel::noteMessageChanged);
    connect(this, &AcpSessionModel::thoughtAppended, this, &AcpSessionModel::noteMessageChanged);
    connect(this, &AcpSessionModel::messageChunkAppended, this,
            [this](int idx, const QString &) { noteMessageChanged(idx); });
    connect(this, &AcpSessionModel::thoughtChunkAppended, this,
            [this](int idx, const QString &) { noteMessageChanged(idx); });
    connect(this, &AcpSessionModel::messageReplaced, this,
            [this](int idx, const QString &) { noteMessageChanged(idx); });
    loadFromDisk();
}

AcpSessionModel::~AcpSessionModel()
{
    flushPendingPersist();
}

void AcpSessionModel::setHistoryStore(AcpHistoryStore *store)
{
    if (m_historyStore && m_historyStore != store) {
        flushPendingPersist();
        // Another store may write elsewhere: start it from a full snapshot.
        if (store)
            m_snapshotDue = true;
    }
    m_historyStore = store;
}

QJsonObject AcpSessionModel::historyFromDisk(const QString &historyDir, const QString &sessionId)
{
    const AcpSessionModel model(sessionId, QString(), historyDir);
    return model.toHistoryJson();
}

void AcpSessionModel::noteMessageChanged(int idx)
{
    // Messages at or past the watermark are written as new ones anyway.
    if (m_historyStore && !m_snapshotDue && idx >= 0 && idx < m_journalMessages)
        m_dirtyMessages.insert(idx);
}

void AcpSessionModel::setAcpSessionId(const QString &id)
{
    if (m_acpSessionId == id)
        return;
    m_acpSessionId = id;
    schedulePersistIfNeeded();
}

void AcpSessionModel::setUserSent()
{
    if (m_userSent)
        return;
    m_userSent = true;
    schedulePersistIfNeeded();
}

void AcpSessionModel::setSessionName(const QString &name)
{
    const QString trimmed = name.simplified();
    if (m_sessionName == trimmed)
        return;
    m_sessionName = trimmed;
    schedulePersistIfNeeded();
    emit sessionNameChanged(m_sessionName);
}

void AcpSessionModel::onSessionTitleChanged(const QString &title)
{
    if (m_agentTitle == title)
        return;
    m_agentTitle = title;
    schedulePersistIfNeeded();
    emit agentTitleChanged(m_agentTitle);
}

void AcpSessionModel::setPrewalkModel(const QString &model)
{
    if (m_prewalkModel == model)
        return;
    m_prewalkModel = model;
    schedulePersistIfNeeded();
}

void AcpSessionModel::setTeamInfo(const TeamInfo &info)
{
    m_teamInfo = info;
    schedulePersistIfNeeded();
}

void AcpSessionModel::setTeamBriefed()
{
    if (m_teamInfo.isEmpty() || m_teamInfo.briefed)
        return;
    m_teamInfo.briefed = true;
    schedulePersistIfNeeded();
}

void AcpSessionModel::setSelectionOverride(std::optional<SelectionOverride> selection)
{
    const bool had = m_selectionOverride.has_value();
    m_selectionOverride = std::move(selection);
    if (had || m_selectionOverride)
        schedulePersistIfNeeded();
}

QString AcpSessionModel::resolveHistoryDir() const
{
    return m_historyDirOverride.isEmpty() ? defaultHistoryDir() : m_historyDirOverride;
}

QString AcpSessionModel::resolveHistoryFilePath() const
{
    return resolveHistoryDir() + QStringLiteral("/") + m_sessionId
           + QStringLiteral(".json");
}

QString AcpSessionModel::resolveJournalFilePath() const
{
    return resolveHistoryDir() + QStringLiteral("/") + m_sessionId
           + QStringLiteral(".journal");
}

void AcpSessionModel::loadFromDisk()
{
    if (m_sessionId.isEmpty()) {
        return;
    }
    bool haveBase = false;
    const QString path = resolveHistoryFilePath();
    QFile f(path);
    if (f.exists()) {
        if (!f.open(QIODevice::ReadOnly)) {
            qWarning() << "[acp-history] load open failed:" << path << f.errorString();
        } else {
            const QByteArray bytes = f.readAll();
            f.close();
            QJsonParseError err{};
            const QJsonDocument doc = QJsonDocument::fromJson(bytes, &err);
            if (err.error != QJsonParseError::NoError || !doc.isObject()) {
                qWarning() << "[acp-history] load parse failed:" << path << err.errorString();
            } else {
                applyHistoryJson(doc.object());
                haveBase = true;
            }
        }
    }

    bool journalClean = true;
    bool haveJournal = false;
    QFile journal(resolveJournalFilePath());
    if (journal.exists() && journal.open(QIODevice::ReadOnly)) {
        haveJournal = true;
        journalClean = replayJournal(journal.readAll());
        if (!journalClean)
            qWarning() << "[acp-history] journal did not replay cleanly, rewriting:" << journal.fileName();
    }
    if (haveBase || haveJournal)
        finishLoad();
    // In step with the disk: later changes are journal records. Otherwise
    // (nothing on disk yet, or a journal to heal) the next write is a snapshot.
    m_snapshotDue = !haveBase || !journalClean;
    markJournalSynced();
}

void AcpSessionModel::applyHistoryJson(const QJsonObject &obj)
{
    applyMetaJson(obj);
    const QJsonObject meta = obj.value(QStringLiteral("agentMeta")).toObject();
    if (!meta.isEmpty())
        applyAgentMetaJson(meta);

    const QJsonArray msgs = obj.value(QStringLiteral("messages")).toArray();
    m_messages.reserve(m_messages.size() + msgs.size());
    for (const auto mv : msgs) {
        if (mv.isObject())
            m_messages.append(messageFromJson(mv.toObject()));
    }

    const QJsonArray tcs = obj.value(QStringLiteral("toolCalls")).toArray();
    m_toolCalls.reserve(m_toolCalls.size() + tcs.size());
    for (const auto tv : tcs) {
        if (tv.isObject())
            applyToolCallJson(tv.toObject());
    }

    const QJsonArray tl = obj.value(QStringLiteral("timeline")).toArray();
    m_timeline.reserve(m_timeline.size() + tl.size());
    for (const auto ev : tl) {
        if (ev.isObject())
            m_timeline.append(timelineEntryFromJson(ev.toObject()));
    }

    const QJsonValue uv = obj.value(QStringLiteral("usage"));
    if (uv.isObject()) {
        m_usage = usageFromJson(uv.toObject());
    }
}

// The top-level session fields (a base snapshot, or a journal "meta" record,
// which carries all of them: an absent field is an empty one).
void AcpSessionModel::applyMetaJson(const QJsonObject &obj)
{
    // projectId — keep ctor value if null/missing.
    const QJsonValue pid = obj.value(QStringLiteral("projectId"));
    if (pid.isString()) {
        m_projectId = pid.toString();
    }
    m_acpSessionId = obj.value(QStringLiteral("acpSessionId")).toString();
    m_userSent = obj.value(QStringLiteral("userSent")).toBool(false);
    m_sessionName = obj.value(QStringLiteral("sessionName")).toString();
    m_agentTitle = obj.value(QStringLiteral("agentTitle")).toString();
    m_prewalkModel.reset();
    if (const QJsonValue prewalk = obj.value(QStringLiteral("prewalkModel")); prewalk.isString())
        m_prewalkModel = prewalk.toString();
    m_teamInfo = {};
    if (const QJsonObject team = obj.value(QStringLiteral("team")).toObject(); !team.isEmpty()) {
        m_teamInfo.runId = team.value(QStringLiteral("run")).toString();
        m_teamInfo.participant = team.value(QStringLiteral("participant")).toString();
        m_teamInfo.team = team.value(QStringLiteral("definition")).toObject();
        m_teamInfo.briefed = team.value(QStringLiteral("briefed")).toBool();
    }
}

void AcpSessionModel::applyAgentMetaJson(const QJsonObject &meta)
{
    m_availableCommands.clear();
    m_availableModes.clear();
    m_availableModels.clear();
    m_configOptions.clear();
    for (const auto cv : meta.value(QStringLiteral("commands")).toArray()) {
        const QJsonObject o = cv.toObject();
        AcpCommandInfo c;
        c.name = o.value(QStringLiteral("name")).toString();
        c.description = o.value(QStringLiteral("description")).toString();
        c.inputHint = o.value(QStringLiteral("hint")).toString();
        if (!c.name.isEmpty())
            m_availableCommands.append(c);
    }
    m_agentAdvertisesGoalCommand = meta.value(QStringLiteral("advertisesGoal")).toBool(false);
    for (const auto mv : meta.value(QStringLiteral("modes")).toArray()) {
        const QJsonObject o = mv.toObject();
        m_availableModes.append({o.value(QStringLiteral("id")).toString(),
                                 o.value(QStringLiteral("name")).toString(),
                                 o.value(QStringLiteral("description")).toString()});
    }
    m_currentModeId = meta.value(QStringLiteral("currentMode")).toString();
    for (const auto mv : meta.value(QStringLiteral("models")).toArray()) {
        const QJsonObject o = mv.toObject();
        m_availableModels.append({o.value(QStringLiteral("id")).toString(),
                                  o.value(QStringLiteral("name")).toString(),
                                  o.value(QStringLiteral("description")).toString()});
    }
    m_currentModelId = meta.value(QStringLiteral("currentModel")).toString();
    for (const auto ov : meta.value(QStringLiteral("configOptions")).toArray()) {
        const QJsonObject o = ov.toObject();
        AcpConfigOption opt;
        opt.id = o.value(QStringLiteral("id")).toString();
        opt.name = o.value(QStringLiteral("name")).toString();
        opt.description = o.value(QStringLiteral("description")).toString();
        opt.category = o.value(QStringLiteral("category")).toString();
        opt.currentValue = o.value(QStringLiteral("currentValue"));
        for (const auto chv : o.value(QStringLiteral("options")).toArray()) {
            const QJsonObject co = chv.toObject();
            AcpConfigOptionChoice ch;
            ch.value = co.value(QStringLiteral("value")).toString();
            ch.name = co.value(QStringLiteral("name")).toString();
            ch.description = co.value(QStringLiteral("description")).toString();
            if (!ch.value.isEmpty())
                opt.options.append(ch);
        }
        if (!opt.id.isEmpty())
            m_configOptions.append(opt);
    }
}

// Inserts or replaces one tool call (a base snapshot entry or a journal
// "tc" record). False when it has no id.
bool AcpSessionModel::applyToolCallJson(const QJsonObject &to)
{
    AcpToolCall tc;
    tc.id = to.value(QStringLiteral("toolCallId")).toString();
    if (tc.id.isEmpty())
        return false;
    tc.title = to.value(QStringLiteral("title")).toString();
    tc.name = to.value(QStringLiteral("name")).toString();
    tc.kind = to.value(QStringLiteral("kind")).toString();
    tc.status = to.value(QStringLiteral("status")).toString();
    tc.content = to.value(QStringLiteral("content")).toArray();
    tc.rawInput = to.value(QStringLiteral("rawInput")).toObject();
    tc.rawOutput = to.value(QStringLiteral("rawOutput")).toObject();
    tc.groupId = to.value(QStringLiteral("groupId")).toInt();
    tc.backgrounded = to.value(QStringLiteral("backgrounded")).toBool(false);
    tc.durationMs = static_cast<qint64>(to.value(QStringLiteral("durationMs")).toDouble(-1));
    tc.parentToolCallId = to.value(QStringLiteral("parentToolCallId")).toString();
    if (const QJsonValue review = to.value(QStringLiteral("autoReview")); review.isObject())
        tc.autoReview = AcpProtocol::autoReviewFromJson(review.toObject());
    if (tc.groupId > m_currentGroupId) {
        m_currentGroupId = tc.groupId;
    }
    // Arrival order lives on the parent (m_toolCalls is unordered).
    const QJsonArray children = to.value(QStringLiteral("subagentChildren")).toArray();
    if (!children.isEmpty()) {
        QStringList ids;
        ids.reserve(children.size());
        for (const auto cv : children) {
            if (QString id = cv.toString(); !id.isEmpty())
                ids.append(std::move(id));
        }
        m_subagentChildren.emplace(tc.id, std::move(ids)); // replaces, like insert
    }
    const QString id = tc.id;
    m_toolCalls.emplace(id, std::move(tc));
    return true;
}

// Replays journal lines in order. False when it did not apply cleanly: a torn
// last line (a write that never finished), a record that does not parse or
// does not fit; the model then rewrites the session from a snapshot.
bool AcpSessionModel::replayJournal(const QByteArray &data)
{
    bool clean = true;
    qsizetype pos = 0;
    while (pos < data.size()) {
        const qsizetype nl = data.indexOf('\n', pos);
        if (nl < 0)
            return false; // torn tail
        const QByteArray line = QByteArray::fromRawData(data.constData() + pos, nl - pos);
        pos = nl + 1;
        if (line.trimmed().isEmpty())
            continue;
        QJsonParseError err{};
        const QJsonDocument doc = QJsonDocument::fromJson(line, &err);
        if (err.error != QJsonParseError::NoError || !doc.isObject()
            || !applyJournalRecord(doc.object())) {
            clean = false;
        }
    }
    return clean;
}

bool AcpSessionModel::applyJournalRecord(const QJsonObject &rec)
{
    const QString type = rec.value(QStringLiteral("t")).toString();
    const QJsonValue value = rec.value(QStringLiteral("v"));
    if (type == QLatin1String("tc"))
        return applyToolCallJson(value.toObject());
    if (type == QLatin1String("m")) {
        return placeAt(m_messages, rec.value(QStringLiteral("i")).toInt(-1),
                       messageFromJson(value.toObject()));
    }
    if (type == QLatin1String("tl")) {
        const int first = rec.value(QStringLiteral("i")).toInt(-1);
        const QJsonArray entries = value.toArray();
        for (int k = 0; k < entries.size(); ++k) {
            if (!placeAt(m_timeline, first + k, timelineEntryFromJson(entries.at(k).toObject())))
                return false;
        }
        return true;
    }
    if (type == QLatin1String("cut")) {
        // A goal-judge turn removed from the tail (removeGoalJudgeTurn).
        const int messages = rec.value(QStringLiteral("m")).toInt(-1);
        const int timeline = rec.value(QStringLiteral("tl")).toInt(-1);
        if (messages >= 0 && messages < m_messages.size())
            m_messages.resize(messages);
        if (timeline >= 0 && timeline < m_timeline.size())
            m_timeline.resize(timeline);
        for (const auto id : rec.value(QStringLiteral("drop")).toArray()) {
            m_toolCalls.remove(id.toString());
            m_subagentChildren.remove(id.toString());
        }
        return true;
    }
    if (type == QLatin1String("meta")) {
        applyMetaJson(value.toObject());
        return true;
    }
    if (type == QLatin1String("agentMeta")) {
        applyAgentMetaJson(value.toObject());
        return true;
    }
    if (type == QLatin1String("usage")) {
        if (value.isObject())
            m_usage = usageFromJson(value.toObject());
        else
            m_usage.reset();
        return true;
    }
    return false; // a record this version does not know
}

// After the base and the journal: derived state the files do not carry.
void AcpSessionModel::finishLoad()
{
    // Children whose id the parent's list lacks (hand-edited or older file).
    for (auto it = m_toolCalls.cbegin(); it != m_toolCalls.cend(); ++it) {
        const QString &parent = it.value().parentToolCallId;
        if (!parent.isEmpty() && !m_subagentChildren.value(parent).contains(it.key()))
            m_subagentChildren[parent].append(it.key());
    }
    for (AcpTimelineEntry &entry : m_timeline) {
        if (entry.kind != AcpTimelineEntry::Kind::ToolCall)
            continue;
        const auto it = m_toolCalls.constFind(entry.toolCallId);
        if (it != m_toolCalls.constEnd())
            entry.groupId = it.value().groupId;
    }
}

QJsonObject AcpSessionModel::metaJson() const
{
    QJsonObject obj;
    obj.insert(QStringLiteral("projectId"),
               m_projectId.isEmpty() ? QJsonValue() : QJsonValue(m_projectId));
    if (!m_acpSessionId.isEmpty()) {
        obj.insert(QStringLiteral("acpSessionId"), m_acpSessionId);
    }
    if (m_userSent) {
        obj.insert(QStringLiteral("userSent"), true);
    }
    if (!m_sessionName.isEmpty())
        obj.insert(QStringLiteral("sessionName"), m_sessionName);
    if (!m_agentTitle.isEmpty())
        obj.insert(QStringLiteral("agentTitle"), m_agentTitle);
    if (m_prewalkModel)
        obj.insert(QStringLiteral("prewalkModel"), *m_prewalkModel);
    if (!m_teamInfo.isEmpty()) {
        obj.insert(QStringLiteral("team"),
                   QJsonObject{{QStringLiteral("run"), m_teamInfo.runId},
                               {QStringLiteral("participant"), m_teamInfo.participant},
                               {QStringLiteral("definition"), m_teamInfo.team},
                               {QStringLiteral("briefed"), m_teamInfo.briefed}});
    }
    return obj;
}

QJsonObject AcpSessionModel::agentMetaJson() const
{
    // Prewalk switched: record the selection the session goes back to. Copies
    // the options only then.
    const QString *model = &m_currentModelId;
    const QList<AcpConfigOption> *options = &m_configOptions;
    QList<AcpConfigOption> ownOptions;
    if (m_selectionOverride) {
        ownOptions = m_configOptions;
        for (AcpConfigOption &opt : ownOptions) {
            const auto v = m_selectionOverride->configValues.constFind(opt.id);
            if (v != m_selectionOverride->configValues.constEnd())
                opt.currentValue = v.value();
        }
        options = &ownOptions;
        if (!m_selectionOverride->currentModel.isEmpty())
            model = &m_selectionOverride->currentModel;
    }
    return agentMetaToJson(m_availableCommands, m_agentAdvertisesGoalCommand, m_availableModes,
                               m_currentModeId, m_availableModels, *model, *options);
}

QJsonObject AcpSessionModel::toolCallJson(const AcpToolCall &tc) const
{
    QJsonObject to;
    to.insert(QStringLiteral("toolCallId"), tc.id);
    to.insert(QStringLiteral("title"), tc.title);
    if (!tc.name.isEmpty()) {
        to.insert(QStringLiteral("name"), tc.name);
    }
    if (!tc.kind.isEmpty()) {
        to.insert(QStringLiteral("kind"), tc.kind);
    }
    to.insert(QStringLiteral("status"), tc.status);
    to.insert(QStringLiteral("content"), tc.content);
    to.insert(QStringLiteral("groupId"), tc.groupId);
    if (tc.backgrounded) {
        to.insert(QStringLiteral("backgrounded"), true);
    }
    if (tc.durationMs >= 0) {
        to.insert(QStringLiteral("durationMs"), static_cast<double>(tc.durationMs));
    }
    if (!tc.parentToolCallId.isEmpty()) {
        to.insert(QStringLiteral("parentToolCallId"), tc.parentToolCallId);
    }
    if (tc.autoReview) {
        to.insert(QStringLiteral("autoReview"), AcpProtocol::autoReviewToJson(*tc.autoReview));
    }
    if (const auto children = m_subagentChildren.constFind(tc.id);
        children != m_subagentChildren.constEnd() && !children->isEmpty()) {
        to.insert(QStringLiteral("subagentChildren"), QJsonArray::fromStringList(*children));
    }
    if (GrillMeForm::isGrillMeToolCall(tc.name, tc.title, tc.rawInput)) {
        // Small (validated: <= 30 questions) and needed to restore the form.
        to.insert(QStringLiteral("rawInput"), tc.rawInput);
    } else if (!tc.rawInput.isEmpty()) {
        QJsonObject slim;
        auto copyField = [&](const QLatin1String &key) {
            if (tc.rawInput.contains(key))
                slim.insert(key, tc.rawInput.value(key));
        };
        copyField(QLatin1String("file_path"));
        copyField(QLatin1String("path"));
        copyField(QLatin1String("pattern"));
        copyField(QLatin1String("query"));
        copyField(QLatin1String("url"));
        copyField(QLatin1String("information_request"));
        copyField(QLatin1String("skill"));
        copyField(QLatin1String("subagent_type"));
        // A subagent call's instructions: its card shows them above the
        // subagent's calls, and they mark the card as a subagent's.
        if (AcpProtocol::isSubagentToolInput(tc.rawInput)) {
            const QJsonObject kept = AcpProtocol::subagentInputForHistory(tc.rawInput);
            for (auto it = kept.constBegin(); it != kept.constEnd(); ++it)
                slim.insert(it.key(), it.value());
        }
        if (tc.rawInput.contains(QLatin1String("command"))) {
            QString cmd = tc.rawInput.value(QLatin1String("command")).toString();
            if (cmd.isEmpty() && tc.rawInput.value(QLatin1String("command")).isArray()) {
                QStringList parts;
                const QJsonArray command = tc.rawInput.value(QLatin1String("command")).toArray();
                parts.reserve(command.size());
                for (const auto &part : command) {
                    const QString text = part.toString();
                    if (!text.isEmpty()) {
                        parts.append(text);
                    }
                }
                cmd = parts.join(QLatin1Char(' '));
            }
            const int nl = cmd.indexOf(QLatin1Char('\n'));
            if (nl >= 0) cmd.truncate(nl);
            if (cmd.size() > 200) cmd.truncate(200);
            if (!cmd.isEmpty()) {
                slim.insert(QStringLiteral("command"), cmd);
            }
        }
        if (tc.rawInput.contains(QLatin1String("description"))) {
            QString desc = tc.rawInput.value(QLatin1String("description")).toString();
            if (desc.size() > 200) desc.truncate(200);
            slim.insert(QStringLiteral("description"), desc);
        }
        if (!slim.isEmpty()) {
            to.insert(QStringLiteral("rawInput"), slim);
        }
    }
    if (!tc.rawOutput.isEmpty()) {
        QJsonObject slim;
        auto copyField = [&](const QLatin1String &key) {
            if (tc.rawOutput.contains(key)) {
                QJsonValue value = tc.rawOutput.value(key);
                if (value.isString()) {
                    QString text = value.toString();
                    if (text.size() > 4000) {
                        text.truncate(4000);
                    }
                    value = QJsonValue(text);
                } else if (value.isArray() || value.isObject()) {
                    QString text = QString::fromUtf8(QJsonDocument(value.isArray()
                        ? QJsonDocument(value.toArray())
                        : QJsonDocument(value.toObject()))
                            .toJson(QJsonDocument::Compact));
                    if (text.size() > 4000) {
                        text.truncate(4000);
                    }
                    value = QJsonValue(text);
                }
                slim.insert(key, value);
            }
        };
        copyField(QLatin1String("stdout"));
        copyField(QLatin1String("stderr"));
        copyField(QLatin1String("aggregated_output"));
        copyField(QLatin1String("formatted_output"));
        copyField(QLatin1String("output"));
        copyField(QLatin1String("content"));
        copyField(QLatin1String("result"));
        copyField(QLatin1String("results"));
        copyField(QLatin1String("exit_code"));
        copyField(QLatin1String("status"));
        if (!slim.isEmpty()) {
            to.insert(QStringLiteral("rawOutput"), slim);
        }
    }
    return to;
}

QJsonObject AcpSessionModel::toHistoryJson() const
{
    QJsonObject obj = metaJson();
    obj.insert(QStringLiteral("agentMeta"), agentMetaJson());

    QJsonArray msgs;
    for (const AcpMessage &m : m_messages)
        msgs.append(messageToJson(m));
    obj.insert(QStringLiteral("messages"), msgs);

    QJsonArray tcs;
    for (auto it = m_toolCalls.cbegin(); it != m_toolCalls.cend(); ++it)
        tcs.append(toolCallJson(it.value()));
    obj.insert(QStringLiteral("toolCalls"), tcs);

    QJsonArray timeline;
    for (const AcpTimelineEntry &e : m_timeline)
        timeline.append(timelineEntryToJson(e));
    obj.insert(QStringLiteral("timeline"), timeline);

    obj.insert(QStringLiteral("usage"), usageJsonValue(m_usage));
    obj.insert(QStringLiteral("updatedAt"),
               QJsonValue(static_cast<double>(QDateTime::currentMSecsSinceEpoch())));
    return obj;
}

// The records for everything changed since the last write: tool calls and
// messages marked dirty, messages and timeline entries past the watermarks,
// and the small state when its record differs from the last one written.
void AcpSessionModel::appendJournalDelta(QByteArray &out)
{
    for (const QString &id : std::as_const(m_dirtyToolCalls)) {
        const auto it = m_toolCalls.constFind(id);
        if (it != m_toolCalls.constEnd()) {
            appendJournalLine(out, {{QStringLiteral("t"), QStringLiteral("tc")},
                                    {QStringLiteral("v"), toolCallJson(it.value())}});
        }
    }
    m_dirtyToolCalls.clear();

    QList<int> changed(m_dirtyMessages.cbegin(), m_dirtyMessages.cend());
    std::sort(changed.begin(), changed.end());
    for (int i : std::as_const(changed)) {
        if (i < m_journalMessages && i < m_messages.size()) {
            appendJournalLine(out, {{QStringLiteral("t"), QStringLiteral("m")},
                                    {QStringLiteral("i"), i},
                                    {QStringLiteral("v"), messageToJson(m_messages.at(i))}});
        }
    }
    for (int i = m_journalMessages; i < m_messages.size(); ++i) {
        appendJournalLine(out, {{QStringLiteral("t"), QStringLiteral("m")},
                                {QStringLiteral("i"), i},
                                {QStringLiteral("v"), messageToJson(m_messages.at(i))}});
    }
    m_dirtyMessages.clear();
    m_journalMessages = static_cast<int>(m_messages.size());

    if (m_timeline.size() > m_journalTimeline) {
        QJsonArray entries;
        for (int i = m_journalTimeline; i < m_timeline.size(); ++i)
            entries.append(timelineEntryToJson(m_timeline.at(i)));
        appendJournalLine(out, {{QStringLiteral("t"), QStringLiteral("tl")},
                                {QStringLiteral("i"), m_journalTimeline},
                                {QStringLiteral("v"), entries}});
    }
    m_journalTimeline = static_cast<int>(m_timeline.size());

    const auto writeIfChanged = [&out](QByteArray &last, const QJsonObject &record) {
        QByteArray bytes = QJsonDocument(record).toJson(QJsonDocument::Compact);
        if (bytes == last)
            return;
        out += bytes;
        out += '\n';
        last = std::move(bytes);
    };
    writeIfChanged(m_journalMeta, {{QStringLiteral("t"), QStringLiteral("meta")},
                                   {QStringLiteral("v"), metaJson()}});
    writeIfChanged(m_journalAgentMeta, {{QStringLiteral("t"), QStringLiteral("agentMeta")},
                                        {QStringLiteral("v"), agentMetaJson()}});
    writeIfChanged(m_journalUsage, {{QStringLiteral("t"), QStringLiteral("usage")},
                                    {QStringLiteral("v"), usageJsonValue(m_usage)}});
}

// The disk holds the whole model now (loaded, or a snapshot just went out).
void AcpSessionModel::markJournalSynced()
{
    m_journalMessages = static_cast<int>(m_messages.size());
    m_journalTimeline = static_cast<int>(m_timeline.size());
    m_dirtyMessages.clear();
    m_dirtyToolCalls.clear();
    m_pendingJournal.clear();
    const auto bytes = [](const char *type, const QJsonValue &value) {
        return QJsonDocument(QJsonObject{{QStringLiteral("t"), QLatin1String(type)},
                                         {QStringLiteral("v"), value}})
            .toJson(QJsonDocument::Compact);
    };
    m_journalMeta = bytes("meta", metaJson());
    m_journalAgentMeta = bytes("agentMeta", agentMetaJson());
    m_journalUsage = bytes("usage", usageJsonValue(m_usage));
}

void AcpSessionModel::schedulePersistIfNeeded()
{
    if (m_historyStore == nullptr) {
        // The disk falls behind: whatever store comes next starts from a snapshot.
        m_snapshotDue = true;
        return;
    }
    if (isEmpty() && m_pendingJournal.isEmpty()) {
        return;
    }
    m_persistDirty = true;
    if (!m_persistTimer) {
        m_persistTimer = new QTimer(this);
        m_persistTimer->setSingleShot(true);
        m_persistTimer->setInterval(kPersistSnapshotDebounceMs);
        connect(m_persistTimer, &QTimer::timeout,
                this, &AcpSessionModel::flushPendingPersist);
    }
    if (!m_persistTimer->isActive()) {
        m_persistTimer->start();
    }
}

void AcpSessionModel::flushPendingPersist()
{
    if (!m_persistDirty) {
        return;
    }
    if (m_persistTimer && m_persistTimer->isActive()) {
        m_persistTimer->stop();
    }
    m_persistDirty = false;
    if (m_historyStore == nullptr) {
        return;
    }
    if (m_snapshotDue) {
        if (isEmpty())
            return;
        const QJsonObject payload = toHistoryJson();
        markJournalSynced();
        m_snapshotDue = false;
        QMetaObject::invokeMethod(m_historyStore,
                                  "writeSnapshot",
                                  Qt::QueuedConnection,
                                  Q_ARG(QString, m_sessionId),
                                  Q_ARG(QJsonObject, payload));
        return;
    }
    QByteArray records = std::exchange(m_pendingJournal, {});
    appendJournalDelta(records);
    if (records.isEmpty())
        return;
    QMetaObject::invokeMethod(m_historyStore,
                              "appendJournal",
                              Qt::QueuedConnection,
                              Q_ARG(QString, m_sessionId),
                              Q_ARG(QByteArray, records));
}

void AcpSessionModel::onInitialized(const AcpAgentInfo &info,
                                    const QList<AcpCommandInfo> &availableCommands,
                                    const QList<AcpModeInfo> &modes,
                                    const QString &currentMode,
                                    const QList<AcpModelInfo> &models,
                                    const QString &currentModel,
                                    const QList<AcpConfigOption> &configOptions)
{
    m_agentInfo = info;
    m_availableCommands = availableCommands;
    m_agentAdvertisesGoalCommand = commandsIncludeGoal(availableCommands);
    ensureHostGoalCommand(m_availableCommands);
    m_availableModes = modes;
    m_currentModeId = currentMode;
    m_availableModels = models;
    m_currentModelId = currentModel;
    m_configOptions = configOptions;
    emit metadataChanged();
    // Catalogs persist so a restored session shows them before its agent
    // starts; the snapshot write is debounced and skipped while empty.
    schedulePersistIfNeeded();
}

void AcpSessionModel::onMessageChunk(const QString &text, const QString &messageId)
{
    if (m_streamingAssistantMessageIndex < 0 && !messageId.isEmpty()
        && messageId == m_resumableAssistantMessageId) {
        // Only when nothing landed after the bubble (user message, tool call, thought).
        const int idx = m_resumableAssistantMessageIndex;
        if (idx >= 0 && idx == m_messages.size() - 1 && !m_timeline.isEmpty()
            && m_timeline.last().kind == AcpTimelineEntry::Kind::Message
            && m_timeline.last().messageIndex == idx) {
            m_streamingAssistantMessageIndex = idx;
            m_streamingAssistantMessageId = messageId;
        }
    }
    m_resumableAssistantMessageId.clear();
    m_resumableAssistantMessageIndex = -1;
    if (!messageId.isEmpty() && messageId != m_streamingAssistantMessageId)
        m_streamingAssistantMessageIndex = -1;
    if (!messageId.isEmpty())
        m_streamingAssistantMessageId = messageId;
    onMessageChunk(text);
}

void AcpSessionModel::onMessageChunk(const QString &text)
{
    // Auto-close any active streaming thought.
    m_streamingThoughtMessageIndex = -1;

    if (m_streamingAssistantMessageIndex < 0) {
        // An empty chunk must not open a blank bubble. Agents (omp) emit
        // whitespace-only agent_message_chunk around tool calls.
        if (text.trimmed().isEmpty())
            return;
        AcpMessage msg;
        msg.role = QStringLiteral("assistant");
        msg.timestamp = QDateTime::currentMSecsSinceEpoch();
        AcpContentBlock block;
        block.kind = AcpContentBlock::Kind::Text;
        block.text = text;
        msg.content.append(block);
        m_messages.append(msg);
        const int idx = m_messages.size() - 1;
        m_streamingAssistantMessageIndex = idx;

        AcpTimelineEntry entry;
        entry.kind = AcpTimelineEntry::Kind::Message;
        entry.messageIndex = idx;
        entry.groupId = m_currentGroupId;
        m_timeline.append(entry);

        emit messageAppended(idx);
    } else {
        const int idx = m_streamingAssistantMessageIndex;
        AcpMessage &msg = m_messages[idx];
        if (msg.content.isEmpty()
            || msg.content.first().kind != AcpContentBlock::Kind::Text) {
            AcpContentBlock block;
            block.kind = AcpContentBlock::Kind::Text;
            block.text = text;
            msg.content.prepend(block);
            emit messageChunkAppended(idx, text);
        } else {
            // Compaction transition: the agent emits "Compacting..." as a
            // placeholder bubble, performs context compaction, then sends a
            // follow-up chunk starting with "\n\nCompacting completed." into
            // the same assistant message. Treat that as an in-place rewrite
            // so the bubble shows only the completion text instead of both
            // lines stacked.
            //
            // Codex CLI variant: first chunk is "Context compacted\n", second
            // chunk is a warning. Rewrite the bubble to show both lines
            // cleanly without the trailing \n on the first.
            const QString &existing = msg.content.first().text;
            const QLatin1String kPlaceholder("Compacting...");
            const QLatin1String kCompletionPrefix("\n\nCompacting completed.");
            const QLatin1String kCodexCompacted("Context compacted\n");
            if (existing == kPlaceholder && text.startsWith(kCompletionPrefix)) {
                msg.content.first().text = text.mid(2); // strip leading "\n\n"
                emit messageReplaced(idx, msg.content.first().text);
            } else if (existing == kCodexCompacted) {
                msg.content.first().text = QStringLiteral("Context compacted\n\n") + text;
                emit messageReplaced(idx, msg.content.first().text);
            } else {
                msg.content.first().text.append(text);
                emit messageChunkAppended(idx, text);
            }
        }
    }
    schedulePersistIfNeeded();
}

void AcpSessionModel::onThoughtChunk(const QString &text, const QString &messageId)
{
    if (m_streamingThoughtMessageIndex < 0 && !messageId.isEmpty()
        && messageId == m_resumableThoughtMessageId) {
        // Only when nothing landed after the thought (user message, tool call, assistant text).
        const int idx = m_resumableThoughtMessageIndex;
        if (idx >= 0 && idx == m_messages.size() - 1 && !m_timeline.isEmpty()
            && m_timeline.last().kind == AcpTimelineEntry::Kind::Message
            && m_timeline.last().messageIndex == idx) {
            m_streamingThoughtMessageIndex = idx;
            m_streamingThoughtMessageId = messageId;
        }
    }
    m_resumableThoughtMessageId.clear();
    m_resumableThoughtMessageIndex = -1;
    if (!messageId.isEmpty() && messageId != m_streamingThoughtMessageId)
        m_streamingThoughtMessageIndex = -1;
    if (!messageId.isEmpty())
        m_streamingThoughtMessageId = messageId;
    onThoughtChunk(text);
}

void AcpSessionModel::onThoughtChunk(const QString &text)
{
    if (m_streamingThoughtMessageIndex < 0) {
        if (text.trimmed().isEmpty())
            return;
        // Symmetric to onMessageChunk closing any active thought: when a new
        // thought stream begins, close any active assistant text stream so the
        // next text chunk opens a fresh bubble below this thought.
        m_streamingAssistantMessageIndex = -1;

        AcpMessage msg;
        msg.role = QStringLiteral("thought");
        msg.timestamp = QDateTime::currentMSecsSinceEpoch();
        AcpContentBlock block;
        block.kind = AcpContentBlock::Kind::Text;
        block.text = text;
        msg.content.append(block);
        m_messages.append(msg);
        const int idx = m_messages.size() - 1;
        m_streamingThoughtMessageIndex = idx;

        AcpTimelineEntry entry;
        entry.kind = AcpTimelineEntry::Kind::Message;
        entry.messageIndex = idx;
        entry.groupId = m_currentGroupId;
        m_timeline.append(entry);

        emit thoughtAppended(idx);
    } else {
        const int idx = m_streamingThoughtMessageIndex;
        AcpMessage &msg = m_messages[idx];
        if (msg.content.isEmpty()
            || msg.content.first().kind != AcpContentBlock::Kind::Text) {
            AcpContentBlock block;
            block.kind = AcpContentBlock::Kind::Text;
            block.text = text;
            msg.content.prepend(block);
        } else {
            msg.content.first().text.append(text);
        }
        emit thoughtChunkAppended(idx, text);
    }
    schedulePersistIfNeeded();
}

void AcpSessionModel::attachSubagentChild(const QString &parentToolCallId, const QString &childId)
{
    QStringList &ids = m_subagentChildren[parentToolCallId];
    if (!ids.contains(childId)) {
        ids.append(childId);
        if (m_historyStore && !m_snapshotDue)
            m_dirtyToolCalls.insert(parentToolCallId); // the list lives on the parent
    }
}

bool AcpSessionModel::isBackgroundRunning(const QString &toolCallId) const
{
    return m_backgroundToolCallIds.contains(toolCallId) || m_liveAsyncSubagents.contains(toolCallId)
        || m_leftRunningToolCallIds.contains(toolCallId);
}

bool AcpSessionModel::isAsyncSubagentLaunch(const AcpToolCall &tc) const
{
    return tc.backgrounded
        && (AcpProtocol::isSubagentToolInput(tc.rawInput) || m_subagentChildren.contains(tc.id));
}

// A subagent's running call proves its async Agent call is still at work, also
// past the turn end that settled it (a wake-up turn can run it on).
void AcpSessionModel::noteSubagentActivity(const QString &parentToolCallId)
{
    if (!m_isProcessing || m_liveAsyncSubagents.contains(parentToolCallId))
        return;
    auto it = m_toolCalls.find(parentToolCallId);
    if (it == m_toolCalls.end() || !isAsyncSubagentLaunch(it.value()))
        return;
    // Still open: its own end is to come (muse reports it) and settles it.
    if (!AcpProtocol::toolCallStatusIsTerminal(it.value().status))
        return;
    m_liveAsyncSubagents.insert(parentToolCallId);
    it.value().backgroundRunning = true;
    emit toolCallAddedOrUpdated(parentToolCallId);
}

void AcpSessionModel::settleAsyncSubagents()
{
    if (m_liveAsyncSubagents.isEmpty())
        return;
    const QSet<QString> settled = std::exchange(m_liveAsyncSubagents, {});
    for (const QString &id : settled) {
        auto it = m_toolCalls.find(id);
        if (it == m_toolCalls.end())
            continue;
        it.value().backgroundRunning = isBackgroundRunning(id);
        emit toolCallAddedOrUpdated(id);
    }
}

QVector<AcpProtocol::AcpToolCall> AcpSessionModel::backgroundRunningToolCalls() const
{
    QSet<QString> ids = m_backgroundToolCallIds;
    ids.unite(m_liveAsyncSubagents);
    ids.unite(m_leftRunningToolCallIds);
    if (ids.isEmpty())
        return {};

    QVector<AcpProtocol::AcpToolCall> out;
    out.reserve(ids.size());
    for (const QString &id : std::as_const(ids)) {
        const auto it = m_toolCalls.constFind(id);
        if (it != m_toolCalls.constEnd() && it.value().backgroundRunning)
            out.append(it.value());
    }
    std::sort(out.begin(), out.end(), [](const AcpProtocol::AcpToolCall &a, const AcpProtocol::AcpToolCall &b) {
        if (a.startedAtMs != b.startedAtMs)
            return a.startedAtMs < b.startedAtMs;
        return a.id < b.id;
    });
    return out;
}

void AcpSessionModel::onToolCallReceived(const AcpToolCall &tc)
{
    // A re-sent tool_call without the meta keeps the attribution (and the
    // Auto review) it had.
    QString parentToolCallId = tc.parentToolCallId;
    std::optional<AcpProtocol::AcpAutoReview> autoReview = tc.autoReview;
    if (parentToolCallId.isEmpty() || !autoReview) {
        const auto prior = m_toolCalls.constFind(tc.id);
        if (prior != m_toolCalls.constEnd()) {
            if (parentToolCallId.isEmpty())
                parentToolCallId = prior->parentToolCallId;
            if (!autoReview)
                autoReview = prior->autoReview;
        }
    }
    const bool subagentChild = !parentToolCallId.isEmpty();
    // A tool-call card is a new timeline peer — close any active streaming
    // assistant text or thought so a subsequent text/thought chunk opens a
    // fresh bubble below the card instead of merging into the previous one.
    // A subagent's call nests under its Agent card instead: not a peer.
    if (!subagentChild) {
        m_streamingAssistantMessageIndex = -1;
        m_streamingThoughtMessageIndex = -1;
    }

    AcpToolCall copy = tc;
    copy.parentToolCallId = parentToolCallId;
    copy.autoReview = std::move(autoReview);
    copy.groupId = m_currentGroupId;
    if (!AcpProtocol::toolCallStatusIsTerminal(copy.status)) {
        copy.startedAtMs = QDateTime::currentMSecsSinceEpoch();
    }
    AcpProtocol::injectToolCallPath(copy.rawInput, QJsonArray{});
    AcpProtocol::stripTerminalContentBlocks(copy.content);
    copy.content = AcpProtocol::ensureDiffContent(copy.content, copy.rawInput, copy.rawOutput);
    const bool known = m_toolCalls.contains(copy.id);
    m_toolCalls.insert(copy.id, copy);

    if (subagentChild) {
        attachSubagentChild(copy.parentToolCallId, copy.id);
        if (!AcpProtocol::toolCallStatusIsTerminal(copy.status))
            noteSubagentActivity(copy.parentToolCallId);
    } else if (!known) {
        AcpTimelineEntry entry;
        entry.kind = AcpTimelineEntry::Kind::ToolCall;
        entry.toolCallId = copy.id;
        entry.groupId = m_currentGroupId;
        m_timeline.append(entry);
    }

    emit toolCallAddedOrUpdated(copy.id);
    schedulePersistIfNeeded();
}

void AcpSessionModel::onToolCallUpdated(const AcpToolCallUpdate &update)
{
    auto it = m_toolCalls.find(update.id);
    if (it == m_toolCalls.end()) {
        // Treat as a new entry — defensive in case updates outrun the
        // initial tool_call. We still want it in the timeline.
        // Also close any active streaming text/thought, since this branch
        // adds a fresh timeline peer (same rule as onToolCallReceived).
        const bool subagentChild = update.parentToolCallId.has_value();
        if (!subagentChild) {
            m_streamingAssistantMessageIndex = -1;
            m_streamingThoughtMessageIndex = -1;
        }

        AcpToolCall tc;
        tc.id = update.id;
        if (subagentChild) {
            tc.parentToolCallId = *update.parentToolCallId;
        }
        if (update.title.has_value()) {
            tc.title = *update.title;
        }
        if (update.name.has_value()) {
            tc.name = *update.name;
        }
        if (update.kind.has_value()) {
            tc.kind = *update.kind;
        }
        if (update.status.has_value()) {
            tc.status = *update.status;
        }
        if (update.content.has_value()) {
            tc.content = *update.content;
            AcpProtocol::stripTerminalContentBlocks(tc.content);
        }
        if (update.rawInput.has_value()) {
            tc.rawInput = *update.rawInput;
        }
        AcpProtocol::injectToolCallPath(tc.rawInput, update.locations.value_or(QJsonArray{}));
        if (update.rawOutput.has_value()) {
            tc.rawOutput = *update.rawOutput;
        }
        tc.autoReview = update.autoReview;
        tc.content = AcpProtocol::ensureDiffContent(tc.content, tc.rawInput, tc.rawOutput);
        if (update.terminalOutputDelta.has_value()) {
            AcpProtocol::appendToolCallTextDelta(tc.content, *update.terminalOutputDelta);
        }
        tc.groupId = m_currentGroupId;
        if (!AcpProtocol::toolCallStatusIsTerminal(tc.status)) {
            tc.startedAtMs = QDateTime::currentMSecsSinceEpoch();
        }
        m_toolCalls.insert(update.id, tc);

        if (subagentChild) {
            attachSubagentChild(tc.parentToolCallId, tc.id);
        } else {
            AcpTimelineEntry entry;
            entry.kind = AcpTimelineEntry::Kind::ToolCall;
            entry.toolCallId = update.id;
            entry.groupId = m_currentGroupId;
            m_timeline.append(entry);
        }
    } else {
        // Late attribution: an eager (permission) tool_call can arrive before
        // the adapter knows its subagent. The call keeps its timeline entry;
        // every reader skips entries whose call has a parent.
        if (update.parentToolCallId.has_value() && it.value().parentToolCallId.isEmpty()) {
            it.value().parentToolCallId = *update.parentToolCallId;
            attachSubagentChild(*update.parentToolCallId, update.id);
        }
        const QJsonArray previousContent = it.value().content;
        if (update.title.has_value()) {
            it.value().title = *update.title;
        }
        if (update.name.has_value()) {
            it.value().name = *update.name;
        }
        if (update.kind.has_value()) {
            it.value().kind = *update.kind;
        }
        if (update.status.has_value()) {
            it.value().status = *update.status;
            AcpToolCall &cur = it.value();
            if (AcpProtocol::toolCallStatusIsTerminal(cur.status)) {
                if (cur.durationMs < 0 && cur.startedAtMs > 0)
                    cur.durationMs = qMax<qint64>(0, QDateTime::currentMSecsSinceEpoch() - cur.startedAtMs);
                if (m_leftRunningToolCallIds.remove(update.id))
                    cur.backgroundRunning = isBackgroundRunning(update.id);
            }
        }
        if (update.content.has_value()) {
            it.value().content = *update.content;
            AcpProtocol::stripTerminalContentBlocks(it.value().content);
        }
        if (update.rawInput.has_value()) {
            it.value().rawInput = *update.rawInput;
        }
        AcpProtocol::injectToolCallPath(it.value().rawInput, update.locations.value_or(QJsonArray{}));
        if (update.rawOutput.has_value()) {
            it.value().rawOutput = *update.rawOutput;
        }
        if (update.autoReview.has_value()) {
            it.value().autoReview = update.autoReview;
        }
        it.value().content = AcpProtocol::ensureDiffContent(
            it.value().content, it.value().rawInput, it.value().rawOutput);
        if (update.content.has_value()) {
            it.value().content = AcpProtocol::preserveDiffBlocks(
                it.value().content, previousContent);
        }
        if (update.terminalOutputDelta.has_value()) {
            AcpProtocol::appendToolCallTextDelta(it.value().content, *update.terminalOutputDelta);
        }
        if (update.backgrounded.has_value()) {
            it.value().backgrounded = *update.backgrounded;
            // An async Agent call: `completed` on launch, its subagent works on.
            if (m_isProcessing && isAsyncSubagentLaunch(it.value()))
                m_liveAsyncSubagents.insert(update.id);
            // Still open when its turn ended: the agent runs it on.
            if (*update.backgrounded && !AcpProtocol::toolCallStatusIsTerminal(it.value().status))
                m_leftRunningToolCallIds.insert(update.id);
            it.value().backgroundRunning = isBackgroundRunning(update.id);
        }
    }
    emit toolCallAddedOrUpdated(update.id);
    if (const auto cur = m_toolCalls.constFind(update.id);
        !cur->parentToolCallId.isEmpty() && !AcpProtocol::toolCallStatusIsTerminal(cur->status)) {
        noteSubagentActivity(cur->parentToolCallId);
    }
    schedulePersistIfNeeded();
}

void AcpSessionModel::onPlanReceived(const QList<AcpPlanEntry> &plan)
{
    m_plan = plan;
    emit planUpdated();
    schedulePersistIfNeeded();
}

void AcpSessionModel::onAvailableCommandsUpdated(const QList<AcpCommandInfo> &commands)
{
    m_availableCommands = commands;
    m_agentAdvertisesGoalCommand = commandsIncludeGoal(commands);
    ensureHostGoalCommand(m_availableCommands);
    emit availableCommandsChanged();
    schedulePersistIfNeeded();
}

void AcpSessionModel::onCurrentModeChanged(const QString &modeId)
{
    m_currentModeId = modeId;
    emit currentModeChanged(modeId);
    schedulePersistIfNeeded();
}

void AcpSessionModel::onConfigOptionsUpdated(const QList<AcpConfigOption> &options)
{
    m_configOptions = options;

    // Agents (e.g. Claude Code) signal a model or mode change via a
    // config_option_update notification rather than the dedicated
    // session/set_model or current_mode_update channels. Without syncing the
    // single-field current* state, the next metadata-driven re-hydration
    // would snap the combo back to whatever was set at session creation.
    for (const auto &opt : options) {
        if (opt.id == QLatin1String("model")) {
            const QString v = opt.currentValue.toString();
            if (!v.isEmpty()) m_currentModelId = v;
        } else if (opt.id == QLatin1String("mode")) {
            if (!opt.options.isEmpty()) {
                QList<AcpModeInfo> modes;
                modes.reserve(opt.options.size());
                for (const auto &ch : opt.options)
                    modes.append({ch.value, ch.name, ch.description});
                m_availableModes = std::move(modes);
            }
            const QString v = opt.currentValue.toString();
            if (!v.isEmpty() && v != m_currentModeId) {
                m_currentModeId = v;
                emit currentModeChanged(v);
            }
        }
    }

    emit metadataChanged();
    schedulePersistIfNeeded();
}

void AcpSessionModel::onUsageUpdated(const AcpUsage &usage)
{
    // Merge into existing snapshot: different wire events (usage_update vs.
    // session_info_update vs. session/prompt response) carry overlapping but
    // not identical fields. Replacing wholesale would drop e.g. maxTokens
    // when a later event only reports totalTokens.
    AcpUsage merged = m_usage.value_or(AcpUsage{});
    // session/prompt usage is turn accounting and never carries maxTokens.
    // Once usage_update has established context occupancy, that total is what
    // the bar shows — a later turn sum must not replace it.
    const bool turnAccountingOnly = !usage.maxTokens.has_value();
    const bool contextOccupancyKnown = merged.maxTokens.has_value() && *merged.maxTokens > 0
        && merged.totalTokens.has_value();
    if (usage.inputTokens.has_value())       merged.inputTokens       = usage.inputTokens;
    if (usage.outputTokens.has_value())      merged.outputTokens      = usage.outputTokens;
    if (usage.cachedReadTokens.has_value())  merged.cachedReadTokens  = usage.cachedReadTokens;
    if (usage.cachedWriteTokens.has_value()) merged.cachedWriteTokens = usage.cachedWriteTokens;
    if (usage.thoughtTokens.has_value())     merged.thoughtTokens     = usage.thoughtTokens;
    if (usage.totalTokens.has_value() && !(turnAccountingOnly && contextOccupancyKnown))
        merged.totalTokens = usage.totalTokens;
    if (usage.maxTokens.has_value())    merged.maxTokens    = usage.maxTokens;
    if (usage.costAmount.has_value())   merged.costAmount   = usage.costAmount;
    if (usage.costCurrency.has_value()) merged.costCurrency = usage.costCurrency;
    m_usage = merged;
    emit usageChanged();
    schedulePersistIfNeeded();
}

void AcpSessionModel::onUsageReplaced(const AcpUsage &usage)
{
    // claude-agent-acp emits usage_update {used:0, size:<unchanged>} at each
    // assistant message_start, before that message's usage snapshot exists.
    // The next delta corrects it. Applying the zero mid-turn flashes the
    // context bar to 0%. A real clear while idle, a size change, or a
    // non-zero compaction still replaces.
    if (m_isProcessing
        && m_usage.has_value()
        && usage.totalTokens.has_value() && *usage.totalTokens == 0
        && m_usage->totalTokens.value_or(0) > 0
        && usage.maxTokens.has_value()
        && m_usage->maxTokens == usage.maxTokens) {
        return;
    }
    AcpUsage next = usage;
    // Preserve last-known turn token breakdown when an authoritative context
    // usage_update omits per-turn counters (unless the session was reset to 0).
    const bool cleared = next.totalTokens.has_value() && *next.totalTokens == 0;
    if (!cleared && m_usage.has_value()) {
        if (!next.inputTokens.has_value())       next.inputTokens       = m_usage->inputTokens;
        if (!next.outputTokens.has_value())      next.outputTokens      = m_usage->outputTokens;
        if (!next.cachedReadTokens.has_value())  next.cachedReadTokens  = m_usage->cachedReadTokens;
        if (!next.cachedWriteTokens.has_value()) next.cachedWriteTokens = m_usage->cachedWriteTokens;
        if (!next.thoughtTokens.has_value())     next.thoughtTokens     = m_usage->thoughtTokens;
    }
    m_usage = next;
    emit usageChanged();
    schedulePersistIfNeeded();
}

void AcpSessionModel::onAsyncTasksChanged(int liveCount, const QStringList &liveToolCallIds)
{
    const QSet<QString> next(liveToolCallIds.cbegin(), liveToolCallIds.cend());
    if (liveCount == m_backgroundTaskCount && next == m_backgroundToolCallIds)
        return;

    // Only cards whose membership flipped repaint: O(changed), not O(all).
    QSet<QString> flipped = m_backgroundToolCallIds;
    flipped.unite(next);
    QSet<QString> unchanged = m_backgroundToolCallIds;
    unchanged.intersect(next);
    flipped.subtract(unchanged);
    m_backgroundToolCallIds = next;

    for (const QString &id : std::as_const(flipped)) {
        auto it = m_toolCalls.find(id);
        if (it == m_toolCalls.end())
            continue; // task spawned before its tool call arrived; applied on update
        it.value().backgroundRunning = isBackgroundRunning(id);
        // A running task proves the call was backgrounded even if the marker
        // update was missed (or arrives after the spawn).
        if (it.value().backgroundRunning)
            it.value().backgrounded = true;
        emit toolCallAddedOrUpdated(id);
    }

    if (liveCount != m_backgroundTaskCount) {
        m_backgroundTaskCount = liveCount;
        emit backgroundTaskCountChanged(liveCount);
    }
}

void AcpSessionModel::onPromptStarted()
{
    m_isProcessing = true;
    ++m_currentGroupId;
    emit isProcessingChanged(true);
    schedulePersistIfNeeded();
}

void AcpSessionModel::onPromptEnded()
{
    m_isProcessing = false;
    // Before turnEnded folds the turn: its Agent cards are settled by then.
    settleAsyncSubagents();
    m_resumableAssistantMessageId = m_streamingAssistantMessageIndex >= 0
        ? m_streamingAssistantMessageId : QString();
    m_resumableAssistantMessageIndex = m_streamingAssistantMessageIndex;
    m_resumableThoughtMessageId = m_streamingThoughtMessageIndex >= 0
        ? m_streamingThoughtMessageId : QString();
    m_resumableThoughtMessageIndex = m_streamingThoughtMessageIndex;
    m_streamingAssistantMessageId.clear();
    m_streamingThoughtMessageId.clear();
    const int turnGroup = m_currentGroupId;
    m_streamingAssistantMessageIndex = -1;
    m_streamingThoughtMessageIndex = -1;
    emit isProcessingChanged(false);
    emit turnEnded(turnGroup);
    schedulePersistIfNeeded();
    flushPendingPersist();
}

void AcpSessionModel::appendUserMessage(const QString &text,
                                       const QVector<QPair<QByteArray, QString>> &images,
                                       bool fromGoalAgent,
                                       const QString &marker)
{
    AcpMessage msg;
    msg.role = QStringLiteral("user");
    msg.timestamp = QDateTime::currentMSecsSinceEpoch();
    msg.fromGoalAgent = fromGoalAgent;
    msg.marker = marker;
    if (!text.isEmpty()) {
        AcpContentBlock tb;
        tb.kind = AcpContentBlock::Kind::Text;
        tb.text = text;
        msg.content.append(tb);
    }
    for (const auto &img : images) {
        AcpContentBlock ib;
        ib.kind = AcpContentBlock::Kind::Image;
        ib.imageData = img.first;
        ib.mimeType = img.second;
        msg.content.append(ib);
    }
    m_messages.append(msg);
    const int idx = m_messages.size() - 1;

    AcpTimelineEntry entry;
    entry.kind = AcpTimelineEntry::Kind::Message;
    entry.messageIndex = idx;
    entry.groupId = m_currentGroupId;
    m_timeline.append(entry);

    // A user-initiated message also closes any streaming assistant/thought.
    m_streamingAssistantMessageIndex = -1;
    m_streamingThoughtMessageIndex = -1;

    emit messageAppended(idx);
    schedulePersistIfNeeded();
}

void AcpSessionModel::appendSystemMessage(const QString &text, const QString &marker)
{
    AcpMessage msg;
    msg.role = QStringLiteral("system");
    msg.timestamp = QDateTime::currentMSecsSinceEpoch();
    msg.marker = marker;
    AcpContentBlock tb;
    tb.kind = AcpContentBlock::Kind::Text;
    tb.text = text;
    msg.content.append(tb);
    m_messages.append(msg);
    const int idx = m_messages.size() - 1;

    AcpTimelineEntry entry;
    entry.kind = AcpTimelineEntry::Kind::Message;
    entry.messageIndex = idx;
    entry.groupId = m_currentGroupId;
    m_timeline.append(entry);

    emit messageAppended(idx);
    schedulePersistIfNeeded();
}

namespace {

QString namespacedGoalJudgeToolId(const QString &id)
{
    if (id.startsWith(QLatin1String(kGoalJudgeToolIdPrefix)))
        return id;
    return QString(QLatin1String(kGoalJudgeToolIdPrefix)) + id;
}

} // namespace

void AcpSessionModel::beginGoalJudgeTurn(const QString &text)
{
    ++m_currentGroupId;
    closeGoalJudgeStreaming();
    if (m_goalJudgeTurnMessageBegin < 0) {
        m_goalJudgeTurnMessageBegin = m_messages.size();
        m_goalJudgeTurnTimelineBegin = m_timeline.size();
        appendSystemMessage(text, QLatin1String(kAcpMarkerGoalJudging));
    }
}

void AcpSessionModel::closeGoalJudgeStreaming()
{
    m_streamingGoalJudgeAssistantIndex = -1;
    m_streamingGoalJudgeThoughtIndex = -1;
}

void AcpSessionModel::appendGoalJudgeChunk(const QString &text)
{
    m_streamingGoalJudgeThoughtIndex = -1;

    if (m_streamingGoalJudgeAssistantIndex < 0) {
        if (text.trimmed().isEmpty())
            return;
        AcpMessage msg;
        msg.role = QStringLiteral("assistant");
        msg.timestamp = QDateTime::currentMSecsSinceEpoch();
        msg.fromGoalJudge = true;
        AcpContentBlock block;
        block.kind = AcpContentBlock::Kind::Text;
        block.text = text;
        msg.content.append(block);
        m_messages.append(msg);
        const int idx = m_messages.size() - 1;
        m_streamingGoalJudgeAssistantIndex = idx;

        AcpTimelineEntry entry;
        entry.kind = AcpTimelineEntry::Kind::Message;
        entry.messageIndex = idx;
        entry.groupId = m_currentGroupId;
        m_timeline.append(entry);

        emit messageAppended(idx);
    } else {
        const int idx = m_streamingGoalJudgeAssistantIndex;
        AcpMessage &msg = m_messages[idx];
        if (msg.content.isEmpty()
            || msg.content.first().kind != AcpContentBlock::Kind::Text) {
            AcpContentBlock block;
            block.kind = AcpContentBlock::Kind::Text;
            block.text = text;
            msg.content.prepend(block);
            emit messageChunkAppended(idx, text);
        } else {
            msg.content.first().text.append(text);
            emit messageChunkAppended(idx, text);
        }
    }
    schedulePersistIfNeeded();
}

void AcpSessionModel::appendGoalJudgeThoughtChunk(const QString &text)
{
    if (m_streamingGoalJudgeThoughtIndex < 0) {
        if (text.trimmed().isEmpty())
            return;
        m_streamingGoalJudgeAssistantIndex = -1;

        AcpMessage msg;
        msg.role = QStringLiteral("thought");
        msg.timestamp = QDateTime::currentMSecsSinceEpoch();
        msg.fromGoalJudge = true;
        AcpContentBlock block;
        block.kind = AcpContentBlock::Kind::Text;
        block.text = text;
        msg.content.append(block);
        m_messages.append(msg);
        const int idx = m_messages.size() - 1;
        m_streamingGoalJudgeThoughtIndex = idx;

        AcpTimelineEntry entry;
        entry.kind = AcpTimelineEntry::Kind::Message;
        entry.messageIndex = idx;
        entry.groupId = m_currentGroupId;
        m_timeline.append(entry);

        emit thoughtAppended(idx);
    } else {
        const int idx = m_streamingGoalJudgeThoughtIndex;
        AcpMessage &msg = m_messages[idx];
        if (msg.content.isEmpty()
            || msg.content.first().kind != AcpContentBlock::Kind::Text) {
            AcpContentBlock block;
            block.kind = AcpContentBlock::Kind::Text;
            block.text = text;
            msg.content.prepend(block);
        } else {
            msg.content.first().text.append(text);
        }
        emit thoughtChunkAppended(idx, text);
    }
    schedulePersistIfNeeded();
}

void AcpSessionModel::upsertGoalJudgeToolCall(const AcpToolCall &tc)
{
    AcpToolCall copy = tc;
    copy.id = namespacedGoalJudgeToolId(tc.id);
    if (!copy.parentToolCallId.isEmpty())
        copy.parentToolCallId = namespacedGoalJudgeToolId(copy.parentToolCallId);
    closeGoalJudgeStreaming();
    const int assistantIdx = m_streamingAssistantMessageIndex;
    const int thoughtIdx = m_streamingThoughtMessageIndex;
    const QString assistantId = m_streamingAssistantMessageId;
    const QString thoughtId = m_streamingThoughtMessageId;
    onToolCallReceived(copy);
    m_streamingAssistantMessageIndex = assistantIdx;
    m_streamingThoughtMessageIndex = thoughtIdx;
    m_streamingAssistantMessageId = assistantId;
    m_streamingThoughtMessageId = thoughtId;
}

void AcpSessionModel::applyGoalJudgeToolCallUpdate(const AcpToolCallUpdate &update)
{
    AcpToolCallUpdate u = update;
    u.id = namespacedGoalJudgeToolId(update.id);
    if (u.parentToolCallId.has_value())
        u.parentToolCallId = namespacedGoalJudgeToolId(*u.parentToolCallId);
    const bool existed = m_toolCalls.contains(u.id);
    if (!existed)
        closeGoalJudgeStreaming();
    const int assistantIdx = m_streamingAssistantMessageIndex;
    const int thoughtIdx = m_streamingThoughtMessageIndex;
    const QString assistantId = m_streamingAssistantMessageId;
    const QString thoughtId = m_streamingThoughtMessageId;
    onToolCallUpdated(u);
    m_streamingAssistantMessageIndex = assistantIdx;
    m_streamingThoughtMessageIndex = thoughtIdx;
    m_streamingAssistantMessageId = assistantId;
    m_streamingThoughtMessageId = thoughtId;
}

void AcpSessionModel::replaceGoalJudgeText(const QString &fullText)
{
    int idx = m_streamingGoalJudgeAssistantIndex;
    if (idx < 0) {
        for (int i = m_messages.size() - 1; i >= 0; --i) {
            if (m_messages.at(i).fromGoalJudge
                && m_messages.at(i).role == QLatin1String("assistant")) {
                idx = i;
                break;
            }
        }
    }
    if (idx < 0) {
        appendGoalJudgeChunk(fullText);
        return;
    }
    AcpMessage &msg = m_messages[idx];
    if (msg.content.isEmpty()
        || msg.content.first().kind != AcpContentBlock::Kind::Text) {
        msg.content.clear();
        AcpContentBlock block;
        block.kind = AcpContentBlock::Kind::Text;
        block.text = fullText;
        msg.content.append(block);
    } else {
        msg.content.first().text = fullText;
    }
    m_streamingGoalJudgeAssistantIndex = idx;
    emit messageReplaced(idx, fullText);
    schedulePersistIfNeeded();
}

void AcpSessionModel::removeGoalJudgeTurn()
{
    if (m_goalJudgeTurnMessageBegin < 0)
        return;
    const int tlBegin = m_goalJudgeTurnTimelineBegin;
    const int msgBegin = m_goalJudgeTurnMessageBegin;
    QVector<int> removedMsg;
    QStringList removedTools;
    if (tlBegin >= 0 && tlBegin < m_timeline.size()) {
        removedMsg.reserve(m_timeline.size() - tlBegin);
        for (int i = tlBegin; i < m_timeline.size(); ++i) {
            const AcpTimelineEntry &e = m_timeline.at(i);
            if (e.kind == AcpTimelineEntry::Kind::ToolCall) {
                removedTools.append(e.toolCallId);
                m_toolCalls.remove(e.toolCallId);
                // Its subagent's calls have no timeline entries of their own.
                const QStringList children = m_subagentChildren.take(e.toolCallId);
                for (const QString &child : children) {
                    if (m_toolCalls.remove(child))
                        removedTools.append(child);
                }
            } else if (e.messageIndex >= 0) {
                removedMsg.append(e.messageIndex);
            }
        }
        m_timeline.resize(tlBegin);
    }
    if (msgBegin >= 0 && msgBegin < m_messages.size())
        m_messages.resize(msgBegin);
    closeGoalJudgeStreaming();
    m_goalJudgeTurnMessageBegin = -1;
    m_goalJudgeTurnTimelineBegin = -1;
    // History journal: the disk may hold part of the removed tail. A cut
    // record ahead of the next delta truncates it; nothing removed is written.
    const int msgCount = static_cast<int>(m_messages.size());
    const int tlCount = static_cast<int>(m_timeline.size());
    if (m_historyStore && !m_snapshotDue
        && (m_journalMessages > msgCount || m_journalTimeline > tlCount || !removedTools.isEmpty())) {
        appendJournalLine(m_pendingJournal,
                          {{QStringLiteral("t"), QStringLiteral("cut")},
                           {QStringLiteral("m"), msgCount},
                           {QStringLiteral("tl"), tlCount},
                           {QStringLiteral("drop"), QJsonArray::fromStringList(removedTools)}});
    }
    m_journalMessages = std::min(m_journalMessages, msgCount);
    m_journalTimeline = std::min(m_journalTimeline, tlCount);
    m_dirtyMessages.removeIf([msgCount](int i) { return i >= msgCount; });
    for (const QString &id : std::as_const(removedTools))
        m_dirtyToolCalls.remove(id);
    if (!removedMsg.isEmpty() || !removedTools.isEmpty())
        emit goalJudgeTurnRemoved(removedMsg, removedTools);
    schedulePersistIfNeeded();
}
