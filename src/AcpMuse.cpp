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

#include "AcpMuse.h"

#include "AcpModelCatalog.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QStringView>

#include <algorithm>
#include <array>
#include <utility>

namespace AcpMuse {

namespace {

constexpr QLatin1String kUpdateKind("sessionUpdate");
constexpr QLatin1String kToolCall("tool_call");
constexpr QLatin1String kToolCallUpdate("tool_call_update");
constexpr QLatin1String kToolCallId("toolCallId");
constexpr QLatin1String kStatus("status");
constexpr QLatin1String kRunning("in_progress");
constexpr QLatin1String kCompleted("completed");
constexpr QLatin1String kFailed("failed");
constexpr QLatin1String kRawInput("rawInput");
constexpr QLatin1String kRawOutput("rawOutput");
constexpr QLatin1String kContent("content");
constexpr QLatin1String kTitle("title");
constexpr QLatin1String kName("name");
constexpr QLatin1String kKind("kind");
constexpr QLatin1String kMeta("_meta");

constexpr QLatin1String kTrustFlag("--trust-workspace");

constexpr int kLabelMaxChars = 80;

struct Tier
{
    QLatin1String id;
    QLatin1String name;
};
constexpr std::array<Tier, 6> kTiers{{
    {QLatin1String("minimal"), QLatin1String("Minimal")},
    {QLatin1String("low"), QLatin1String("Low")},
    {QLatin1String("medium"), QLatin1String("Medium")},
    {QLatin1String("high"), QLatin1String("High")},
    {QLatin1String("xhigh"), QLatin1String("Extra high")},
    {QLatin1String("max"), QLatin1String("Max")},
}};

QString str(const QJsonObject &o, QLatin1String key)
{
    return o.value(key).toString();
}

bool isFinal(const QString &status)
{
    return status == kCompleted || status == kFailed || status == QLatin1String("cancelled");
}

bool isShell(const QString &tool)
{
    return tool == QLatin1String("powershell") || tool == QLatin1String("bash")
        || tool == QLatin1String("shell") || tool == QLatin1String("exec");
}

bool isPlanTool(const QString &tool)
{
    return tool == QLatin1String("write_todos") || tool == QLatin1String("update_plan");
}

QString firstLine(const QString &text)
{
    QString line = text.trimmed().section(QLatin1Char('\n'), 0, 0).trimmed();
    if (line.size() > kLabelMaxChars)
        line = line.left(kLabelMaxChars - 1) + QChar(0x2026);
    return line;
}

// "C:/work\\a.txt" and "\\\\?\\C:\\work\\a.txt" -> "C:/work/a.txt".
QString cleanPath(QString path)
{
    const bool verbatim = path.startsWith(QLatin1String("\\\\?\\"));
    if (verbatim)
        path.remove(0, 4);
    if (verbatim || (path.size() > 2 && path.at(1) == QLatin1Char(':') && path.at(0).isLetter()))
        path.replace(QLatin1Char('\\'), QLatin1Char('/'));
    return path;
}

QJsonArray textContent(const QString &text)
{
    const QJsonObject inner{{QStringLiteral("type"), QStringLiteral("text")}, {QStringLiteral("text"), text}};
    return QJsonArray{QJsonObject{{QStringLiteral("type"), QStringLiteral("content")}, {kContent, inner}}};
}

QString contentText(const QJsonObject &update)
{
    return str(update.value(kContent).toArray().first().toObject().value(kContent).toObject(),
               QLatin1String("text"));
}

// The answer of a tool that reports one JSON object, else {}. Not parsed for
// other tools (a file they read may be JSON), nor for a command's own output,
// which streams through here: only the shell tool's envelope is.
QJsonObject jsonAnswer(const QString &tool, const QJsonObject &update)
{
    const QString raw = str(update, kRawOutput);
    const bool wanted = isShell(tool)
        ? raw.startsWith(QLatin1String("{\"chunk_id\""))
        : raw.startsWith(QLatin1String("{\""))
            && (tool == QLatin1String("workflow") || tool == QLatin1String("monitor")
                || tool == QLatin1String("cron_list") || tool.startsWith(QLatin1String("subagent_")));
    if (!wanted)
        return {};
    return QJsonDocument::fromJson(raw.toUtf8()).object();
}

QJsonObject withParent(QJsonObject update, const QString &parent)
{
    if (!parent.isEmpty())
        update.insert(kMeta, QJsonObject{{QStringLiteral("parentToolCallId"), parent}});
    return update;
}

// An Agent call as the cards know it (AcpProtocol::isSubagentToolInput).
QJsonObject agentInput(const QString &role, const QString &label, const QString &objective)
{
    return QJsonObject{{QStringLiteral("subagent_type"), role},
                       {QStringLiteral("description"), label.isEmpty() ? firstLine(objective) : label},
                       {QStringLiteral("prompt"), objective}};
}

// "scheduled" / "running" / how the child ended.
QString childState(const QJsonObject &child)
{
    const QString terminal = str(child, QLatin1String("terminal"));
    if (!terminal.isEmpty())
        return terminal;
    const QString status = str(child, kStatus);
    if (status == QLatin1String("started") || status == QLatin1String("usage"))
        return QStringLiteral("running");
    return status;
}

QString childLines(const QJsonArray &children)
{
    QStringList lines;
    lines.reserve(children.size());
    for (const auto &v : children) {
        const QJsonObject child = v.toObject();
        QString label = str(child, QLatin1String("label"));
        if (label.isEmpty())
            label = str(child, QLatin1String("childId"));
        QString line = QStringLiteral("- %1: %2").arg(label, childState(child)); // shown as markdown
        const QString reason = str(child, QLatin1String("failureReason"));
        if (!reason.isEmpty())
            line += QStringLiteral(" (%1)").arg(firstLine(reason));
        lines.append(line);
    }
    return lines.join(QLatin1Char('\n'));
}

// Rows the adapter has no mapping for come titled with the item kind.
QString unknownItemTitle(const QString &kind)
{
    static const QHash<QString, QString> titles{
        {QStringLiteral("webSearch"), QStringLiteral("Web search")},
        {QStringLiteral("monitorFeed"), QStringLiteral("Monitor event")},
        {QStringLiteral("scheduledFire"), QStringLiteral("Scheduled task")},
        {QStringLiteral("systemNotice"), QStringLiteral("Notice")},
        {QStringLiteral("overdueNotice"), QStringLiteral("Overdue")},
        {QStringLiteral("peerMessage"), QStringLiteral("Message from another session")},
        {QStringLiteral("bodyCompletion"), QStringLiteral("Background task finished")},
        {QStringLiteral("skillRead"), QStringLiteral("Skill")},
        {QStringLiteral("hookRun"), QStringLiteral("Hook")},
        {QStringLiteral("damagedRange"), QStringLiteral("Damaged history")},
    };
    const auto known = titles.constFind(kind);
    if (known != titles.constEnd())
        return *known;
    // "sideChat" -> "Side chat": a kind a later muse adds still reads well.
    QString out;
    out.reserve(kind.size() + 4);
    for (const QChar c : kind) {
        if (out.isEmpty())
            out += c.toUpper();
        else if (c.isUpper())
            out += QLatin1Char(' ') + c.toLower();
        else
            out += c;
    }
    return out;
}

// They repeat what another card already shows: the command's own card, or the
// subagent's.
bool isRepeatedItem(const QString &kind)
{
    return kind == QLatin1String("backgroundTerminalCompletion") || kind == QLatin1String("subagentResult")
        || kind == QLatin1String("subagentInput");
}

} // namespace

// ---------- Command line --------------------------------------------------

bool isMuseAgent(const AcpAgentDefinition &def)
{
    if (!def.args.contains(QLatin1String("acp")))
        return false;
    // Not QFileInfo: a definition may name a path of another platform (SSH).
    const QString command = def.command.trimmed().toLower();
    const qsizetype slash = std::max(command.lastIndexOf(QLatin1Char('/')), command.lastIndexOf(QLatin1Char('\\')));
    const QStringView base = QStringView(command).mid(slash + 1);
    return base == QLatin1String("muse") || base.startsWith(QLatin1String("muse."))
        || base.startsWith(QLatin1String("muse-bin"));
}

AcpAgentDefinition withDefaults(AcpAgentDefinition def)
{
    if (!def.env.contains(kAcpEnv))
        def.env.insert(kAcpEnv, kAcpEnvValue);
    if (!def.args.contains(kTrustFlag))
        def.args.append(kTrustFlag);
    return def;
}

bool isEffortTier(const QString &effort)
{
    return std::any_of(kTiers.cbegin(), kTiers.cend(), [&effort](const Tier &t) { return effort == t.id; });
}

QStringList effortArgs(const QString &effort, bool throughLauncher)
{
    if (!isEffortTier(effort))
        return {};
    // Tiers saved per model beat reasoning_effort: empty them for this process.
    const QString quote = throughLauncher ? QStringLiteral("\\\"") : QStringLiteral("\"");
    return {QStringLiteral("-c"), QStringLiteral("model_reasoning_efforts={}"),
            QStringLiteral("-c"), QStringLiteral("reasoning_effort=") + quote + effort + quote};
}

bool addEffortOption(QList<AcpProtocol::AcpConfigOption> &options, const QString &current)
{
    const auto own = std::find_if(options.begin(), options.end(), [](const AcpProtocol::AcpConfigOption &o) {
        return AcpModelCatalog::isEffortConfigOption(o);
    });
    if (own != options.end()) {
        if (own->options.size() > 1)
            return false;
        options.erase(own);
    }
    AcpProtocol::AcpConfigOption option;
    option.id = kEffortOptionId;
    option.name = QStringLiteral("Reasoning effort");
    option.description = QStringLiteral("Takes effect with your next message, once no background work is running");
    option.category = QStringLiteral("thought_level");
    option.currentValue = isEffortTier(current) ? current : QString(kEffortDefault);
    option.options.append({kEffortDefault, QStringLiteral("Default"), {}});
    for (const Tier &tier : kTiers)
        option.options.append({tier.id, tier.name, {}});
    options.append(option);
    return true;
}

// ---------- session/update ------------------------------------------------

UpdateAdapter::Result UpdateAdapter::adapt(const QJsonObject &update)
{
    Result out;
    const QString kind = str(update, kUpdateKind);
    if (kind != kToolCall && kind != kToolCallUpdate) {
        out.steps.append({update});
        return out;
    }
    const QJsonObject meta = update.value(kMeta).toObject().value(QLatin1String("dev.muse")).toObject();

    if (const QString item = str(meta, QLatin1String("unknownItemKind")); !item.isEmpty()) {
        if (isRepeatedItem(item))
            return out;
        QJsonObject row = update;
        if (str(update, kTitle) == item)
            row.insert(kTitle, unknownItemTitle(item));
        out.steps.append({row});
        return out;
    }
    if (const QJsonValue subagent = meta.value(QLatin1String("subagent")); subagent.isObject()) {
        adaptSubagent(update, subagent.toObject(), out);
        return out;
    }
    if (const QJsonValue workflow = meta.value(QLatin1String("workflow")); workflow.isObject()) {
        adaptWorkflow(update, workflow.toObject(), out);
        return out;
    }
    if (meta.value(QLatin1String("compaction")).isObject()) {
        QJsonObject row = update;
        if (str(update, kStatus) == kRunning)
            row.insert(kTitle, QStringLiteral("Compacting context"));
        out.steps.append({row});
        return out;
    }
    adaptToolCall(update, meta, out);
    return out;
}

void UpdateAdapter::adaptToolCall(const QJsonObject &update, const QJsonObject &meta, Result &out)
{
    const QString id = str(update, kToolCallId);
    const bool started = str(update, kUpdateKind) == kToolCall;
    const QString status = str(update, kStatus);
    const bool final = isFinal(status);

    if (const auto asked = m_asked.find(id); asked != m_asked.end()) {
        // The main agent's calls go on with updates that name the provider's
        // call; a subagent's gets one bare in_progress and then nothing.
        if (final || !str(meta, QLatin1String("providerToolCallId")).isEmpty())
            m_asked.erase(asked);
        else if (status == kRunning)
            asked->answered = true;
    }

    if (started) {
        m_calls.insert(id, {str(update, kName), str(meta, QLatin1String("providerToolCallId")),
                            update.value(kRawInput).toObject(), false});
    }
    // By value: the helpers below may touch m_calls.
    const Call call = final ? m_calls.take(id) : m_calls.value(id);
    const QString &tool = call.name;

    if (isPlanTool(tool)) {
        // The plan panel shows it (`plan` follows); only a failure is news.
        if (status != kFailed)
            return;
        QJsonObject row = update;
        row.insert(kUpdateKind, kToolCall);
        row.insert(kName, tool);
        row.insert(kTitle, tool);
        out.steps.append({row});
        return;
    }

    const QJsonObject answer = jsonAnswer(tool, update);
    if ((tool == QLatin1String("subagent_spawn") || tool == QLatin1String("workflow"))
        && status == kCompleted && adaptLaunch(id, call, answer, out)) {
        return;
    }
    if (tool == QLatin1String("monitor") && (call.background || !answer.isEmpty() || final)) {
        adaptMonitor(id, call, update, answer, out);
        return;
    }
    if (tool.startsWith(QLatin1String("cron_")) && status == kCompleted)
        adaptCron(id, call, update, out);

    QJsonObject row = update;
    if (QString title = str(update, kTitle); title.contains(QLatin1String("\\\\?\\"))) // "read_file \\?\C:\a.txt"
        row.insert(kTitle, title.remove(QLatin1String("\\\\?\\")));
    if (started) {
        QJsonObject input = call.rawInput;
        const QString kind = str(update, kKind);
        if (isShell(tool) && (kind.isEmpty() || kind == QLatin1String("other")))
            row.insert(kKind, QStringLiteral("execute"));
        if (tool == QLatin1String("subagent_spawn")) {
            input = agentInput(str(input, QLatin1String("role")), {}, str(input, QLatin1String("objective")));
            row.insert(kName, QStringLiteral("Agent"));
            row.insert(kTitle, QStringLiteral("Agent"));
            row.insert(kRawInput, input);
        } else if (tool == QLatin1String("workflow")) {
            row.remove(kName);
            row.insert(kTitle, QStringLiteral("Workflow: %1").arg(firstLine(str(input, kName))));
        } else if (tool == QLatin1String("cron_create")) {
            row.insert(kTitle, QStringLiteral("cron_create %1 %2")
                                   .arg(str(input, QLatin1String("cron")),
                                        firstLine(str(input, QLatin1String("prompt")))));
        }
    }

    if (QJsonArray locations = update.value(QLatin1String("locations")).toArray(); !locations.isEmpty()) {
        for (qsizetype i = 0; i < locations.size(); ++i) {
            QJsonObject location = locations.at(i).toObject();
            location.insert(QStringLiteral("path"), cleanPath(str(location, QLatin1String("path"))));
            locations.replace(i, location);
        }
        row.insert(QStringLiteral("locations"), locations);
        // rawInput names the file relative to the workspace.
        if (QJsonObject input = row.value(kRawInput).toObject(); input.contains(QLatin1String("path"))) {
            input.insert(QStringLiteral("path"), locations.first().toObject().value(QLatin1String("path")));
            row.insert(kRawInput, input);
        }
    }
    if (QJsonArray content = update.value(kContent).toArray(); !content.isEmpty()) {
        bool changed = false;
        for (qsizetype i = 0; i < content.size(); ++i) {
            QJsonObject block = content.at(i).toObject();
            if (str(block, QLatin1String("type")) != QLatin1String("diff"))
                continue;
            block.insert(QStringLiteral("path"), cleanPath(str(block, QLatin1String("path"))));
            content.replace(i, block);
            changed = true;
        }
        if (changed)
            row.insert(kContent, content);
    }

    bool background = call.background;
    if (!answer.isEmpty()) {
        if (isShell(tool)) {
            // The final frame wraps the output in the tool's own envelope.
            QJsonObject output{{QStringLiteral("output"), str(answer, QLatin1String("output"))}};
            if (answer.contains(QLatin1String("exit_code")))
                output.insert(QStringLiteral("exit_code"), answer.value(QLatin1String("exit_code")));
            row.insert(kRawOutput, output);
            if (!final && str(answer, QLatin1String("execution_state")) == QLatin1String("background_running")) {
                background = true;
                if (const auto it = m_calls.find(id); it != m_calls.end())
                    it->background = true;
            }
        } else if (tool.startsWith(QLatin1String("subagent_"))) {
            // subagent_wait / _read_result / _status: the report, not its JSON.
            QString text = str(answer, QLatin1String("summary"));
            if (text.isEmpty())
                text = str(answer, kStatus);
            if (!text.isEmpty()) {
                row.insert(kContent, textContent(text));
                row.insert(kRawOutput, text);
            }
        }
    }
    out.steps.append({row, background});
    if (background) {
        QString name = str(call.rawInput, QLatin1String("description"));
        if (name.isEmpty())
            name = firstLine(str(call.rawInput, QLatin1String("command")));
        setTaskLive(id, name, !final, out);
    }
}

// subagent_spawn and workflow answer at launch; the row that follows (or came
// just before) is the work itself. One card: the launching call's.
bool UpdateAdapter::adaptLaunch(const QString &id, const Call &call, const QJsonObject &answer, Result &out)
{
    // The launching call is over, its card is not.
    const Step goesOn{{{kUpdateKind, kToolCallUpdate}, {kToolCallId, id}, {kStatus, kRunning}}, true};
    if (call.name == QLatin1String("workflow")) {
        const QString run = str(answer, QLatin1String("workflowRunId"));
        if (run.isEmpty() || str(answer, kStatus) != QLatin1String("launched"))
            return false;
        m_workflowCards.insert(run, id);
        if (!m_workflows.contains(id)) {
            m_workflows.insert(id, {kRunning, {}});
            out.steps.append(goesOn);
            setTaskLive(id, str(call.rawInput, kName), true, out);
        }
        return true;
    }
    // task_ref: "task/<toolCallId of the subagent's row>#<n>".
    const QString row = str(answer, QLatin1String("task_ref")).section(QLatin1Char('/'), 1).section(QLatin1Char('#'), 0, 0);
    if (row.isEmpty() || str(answer, kStatus) != QLatin1String("accepted"))
        return false;
    if (m_subagents.contains(id))
        return true; // its row came first and is on this card
    // Shown on a card of its own already (its objective did not match): the
    // launching call is then just a finished call.
    if (m_alias.value(row, id) != id)
        return false;
    m_alias.insert(row, id);
    Subagent subagent;
    subagent.path = str(answer, QLatin1String("agent_path"));
    subagent.status = kRunning;
    subagent.described = true;
    m_subagents.insert(id, subagent);
    out.steps.append(goesOn);
    setTaskLive(id, firstLine(str(call.rawInput, QLatin1String("objective"))), true, out);
    return true;
}

void UpdateAdapter::adaptSubagent(const QJsonObject &update, const QJsonObject &subagent, Result &out)
{
    const QString rowId = str(update, kToolCallId);
    const QString run = str(subagent, QLatin1String("workflowRunId"));
    const QString objective = str(subagent, QLatin1String("objective"));

    QString card = m_alias.value(rowId);
    if (card.isEmpty()) {
        if (run.isEmpty()) {
            // The open subagent_spawn that asked for it.
            for (auto it = m_calls.cbegin(); it != m_calls.cend(); ++it) {
                if (it->name == QLatin1String("subagent_spawn") && !m_subagents.contains(it.key())
                    && str(it->rawInput, QLatin1String("objective")) == objective) {
                    card = it.key();
                    break;
                }
            }
        }
        if (card.isEmpty())
            card = rowId;
        m_alias.insert(rowId, card);
    }

    const bool fresh = !m_subagents.contains(card);
    const QString path = str(subagent, QLatin1String("agentPath"));
    const QString parent = run.isEmpty() ? subagentParent(path) : m_workflowCards.value(run);
    Subagent &state = m_subagents[card];
    if (fresh) {
        state.path = path;
        state.nested = !parent.isEmpty();
    }

    // The row's own status stays in_progress for as long as the subagent could
    // take another message; its work is over once a result is ready.
    QString status = str(update, kStatus);
    const QJsonObject result = subagent.value(QLatin1String("result")).toObject();
    if (!isFinal(status)) {
        const QString control = str(subagent, QLatin1String("controlStatus"));
        const bool over = control == QLatin1String("resultReady") || control == QLatin1String("closing")
            || control == QLatin1String("closed");
        const QString outcome = str(result, kStatus);
        status = !over ? QString(kRunning)
            : (outcome == kFailed || outcome == QLatin1String("cancelled")) ? QString(kFailed)
                                                                            : QString(kCompleted);
    }
    QString text;
    if (isFinal(status)) {
        text = str(result, QLatin1String("text"));
        if (text.isEmpty())
            text = str(result, QLatin1String("summary"));
        if (text.isEmpty() && contentText(update) != objective)
            text = contentText(update);
    }
    const QString label = m_childLabels.value(str(subagent, QLatin1String("subagentId")));
    const QString name = label.isEmpty() ? firstLine(objective) : label;
    const bool nested = state.nested;
    const bool ended = isFinal(status) && !isFinal(state.status);

    // Usage ticks change nothing a card shows.
    if (!state.described || status != state.status || text != state.text) {
        QJsonObject row{{kUpdateKind, fresh && card == rowId ? kToolCall : kToolCallUpdate},
                        {kToolCallId, card},
                        {kStatus, status}};
        if (!state.described) {
            row.insert(kName, QStringLiteral("Agent"));
            row.insert(kTitle, QStringLiteral("Agent"));
            row.insert(kKind, QStringLiteral("other"));
            row.insert(kRawInput, agentInput(str(subagent, QLatin1String("role")), label, objective));
        }
        if (!text.isEmpty())
            row.insert(kContent, textContent(text));
        out.steps.append({withParent(row, parent), true});
        state.described = true;
        state.status = status;
        state.text = text;
    }
    // `state` may dangle past here: nothing below reads it.
    if (!nested)
        setTaskLive(card, name, !isFinal(status), out);
    if (ended)
        settleSubagentCalls(card, out);
}

void UpdateAdapter::adaptWorkflow(const QJsonObject &update, const QJsonObject &workflow, Result &out)
{
    const QString rowId = str(update, kToolCallId);
    const QString run = str(workflow, QLatin1String("workflowRunId"));
    const QJsonArray children = workflow.value(QLatin1String("children")).toArray();
    for (const auto &v : children) {
        const QJsonObject child = v.toObject();
        if (const QString label = str(child, QLatin1String("label")); !label.isEmpty())
            m_childLabels.insert(str(child, QLatin1String("childId")), label);
    }

    QString card = m_workflowCards.value(run);
    if (card.isEmpty()) {
        // "workflow-run-model-tool-call_<id>": the launching call, still open.
        for (auto it = m_calls.cbegin(); it != m_calls.cend(); ++it) {
            if (it->name == QLatin1String("workflow") && !it->callId.isEmpty() && run.endsWith(it->callId)) {
                card = it.key();
                break;
            }
        }
        if (card.isEmpty())
            card = rowId; // started some other way
        m_workflowCards.insert(run, card);
    }
    m_alias.insert(rowId, card);

    const bool fresh = card == rowId && !m_workflows.contains(card);
    const QString entry = str(workflow, QLatin1String("entryId"));
    QString status = str(update, kStatus);
    if (status.isEmpty())
        status = kRunning;
    // At its end the row carries a note to the model, not to a reader.
    QString text = childLines(children);
    if (text.isEmpty() && !contentText(update).startsWith(QLatin1String("<workflow")))
        text = contentText(update);

    Workflow &state = m_workflows[card];
    if (fresh || status != state.status || text != state.text) {
        QJsonObject row{{kUpdateKind, fresh ? kToolCall : kToolCallUpdate},
                        {kToolCallId, card},
                        {kStatus, status},
                        {kContent, textContent(text)}};
        if (fresh) {
            row.insert(kTitle, QStringLiteral("Workflow: %1").arg(firstLine(entry)));
            row.insert(kKind, QStringLiteral("other"));
        }
        out.steps.append({row, true});
        state = {status, text};
    }
    setTaskLive(card, entry, !isFinal(status), out);
}

// The call stays open for as long as the watch lives. Shown like Claude Code's
// Monitor: a finished call, and the watch in the list of scheduled jobs.
void UpdateAdapter::adaptMonitor(const QString &id, const Call &call, const QJsonObject &update,
                                 const QJsonObject &answer, Result &out)
{
    const bool final = isFinal(str(update, kStatus));
    if (call.background) {
        if (final) {
            out.jobs.append(QJsonObject{{kUpdateKind, kToolCallUpdate},
                                        {kToolCallId, id + QLatin1String(":end")},
                                        {kName, QStringLiteral("TaskStop")},
                                        {kStatus, kCompleted},
                                        {kRawInput, QJsonObject{{QStringLiteral("task_id"), id}}}});
        }
        return;
    }
    QJsonObject row = update;
    if (const QString message = str(answer, QLatin1String("message")); !message.isEmpty()) {
        row.insert(kContent, textContent(message));
        row.insert(kRawOutput, message);
    }
    if (final || str(answer, QLatin1String("work_id")).isEmpty()) {
        out.steps.append({row}); // refused, or over before it was reported
        return;
    }
    if (const auto it = m_calls.find(id); it != m_calls.end())
        it->background = true;
    row.insert(kStatus, kCompleted);
    out.steps.append({row});
    const QJsonObject response{{QStringLiteral("taskId"), id},
                               {QStringLiteral("timeoutMs"), answer.value(QLatin1String("timeout_ms"))},
                               {QStringLiteral("persistent"), answer.value(QLatin1String("persistent"))}};
    out.jobs.append(QJsonObject{
        {kUpdateKind, kToolCallUpdate},
        {kToolCallId, id},
        {kName, QStringLiteral("Monitor")},
        {kStatus, kCompleted},
        {kRawInput, call.rawInput},
        {kMeta, QJsonObject{{QStringLiteral("claudeCode"),
                             QJsonObject{{QStringLiteral("toolResponse"), response}}}}}});
}

void UpdateAdapter::adaptCron(const QString &id, const Call &call, const QJsonObject &update, Result &out)
{
    const auto job = [&](const QString &tool, const QJsonObject &response) {
        out.jobs.append(QJsonObject{
            {kUpdateKind, kToolCallUpdate},
            {kToolCallId, id},
            {kName, tool},
            {kStatus, kCompleted},
            {kRawInput, call.rawInput},
            {kMeta, QJsonObject{{QStringLiteral("claudeCode"),
                                 QJsonObject{{QStringLiteral("toolResponse"), response}}}}}});
    };
    if (call.name == QLatin1String("cron_create")) {
        // "Scheduled 84d751df (27 3 28 12 *, once)"
        static const QRegularExpression idRe(QStringLiteral("^Scheduled (\\S+) \\("));
        const QString jobId = idRe.match(str(update, kRawOutput)).captured(1);
        if (!jobId.isEmpty())
            job(QStringLiteral("CronCreate"), {{QStringLiteral("id"), jobId}});
    } else if (call.name == QLatin1String("cron_delete")) {
        job(QStringLiteral("CronDelete"), {});
    } else if (call.name == QLatin1String("cron_list")) {
        const QJsonObject answer = jsonAnswer(call.name, update);
        if (answer.value(QLatin1String("jobs")).isArray())
            job(QStringLiteral("CronList"), answer);
    }
}

// As a background task of the session (AcpProtocol::asyncTaskEventFromUpdate).
void UpdateAdapter::setTaskLive(const QString &card, const QString &name, bool live, Result &out)
{
    if (live == m_liveTasks.contains(card))
        return;
    QJsonObject event{{QStringLiteral("asyncTaskId"), card}, {kToolCallId, card}, {kName, name}};
    if (live) {
        m_liveTasks.insert(card, name);
        event.insert(kUpdateKind, QStringLiteral("async_task_spawned"));
    } else {
        m_liveTasks.remove(card);
        event.insert(kUpdateKind, QStringLiteral("async_task_state_update"));
        event.insert(QStringLiteral("state"), kCompleted);
    }
    out.steps.append({event, true});
}

QStringList UpdateAdapter::liveSubagents() const
{
    QStringList live;
    for (auto it = m_subagents.cbegin(); it != m_subagents.cend(); ++it) {
        if (!isFinal(it->status))
            live.append(it.key());
    }
    return live;
}

QString UpdateAdapter::subagentParent(const QString &path) const
{
    QString parent;
    qsizetype best = 0;
    for (auto it = m_subagents.cbegin(); it != m_subagents.cend(); ++it) {
        if (it->path.size() > best && path.size() > it->path.size() && path.startsWith(it->path)
            && path.at(it->path.size()) == QLatin1Char('/')) {
            best = it->path.size();
            parent = it.key();
        }
    }
    return parent;
}

void UpdateAdapter::notePermissionAsked(const QString &toolCallId)
{
    const QStringList live = liveSubagents();
    if (!live.isEmpty())
        m_asked.insert(toolCallId, {live.size() == 1 ? live.first() : QString(), false});
}

void UpdateAdapter::settleSubagentCalls(const QString &finished, Result &out)
{
    const bool noneLeft = liveSubagents().isEmpty();
    for (auto it = m_asked.begin(); it != m_asked.end();) {
        if (!it->answered || (it->onlySubagent != finished && !noneLeft)) {
            ++it;
            continue;
        }
        // Not nested under the subagent: the main agent may have asked while
        // it ran, and nothing on the wire tells the two apart.
        out.steps.append({QJsonObject{{kUpdateKind, kToolCallUpdate}, {kToolCallId, it.key()}, {kStatus, kCompleted}}});
        m_calls.remove(it.key());
        it = m_asked.erase(it);
    }
}

} // namespace AcpMuse
