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

#ifndef ACP_MUSE_H
#define ACP_MUSE_H

#include "AcpAgentDefinition.h"
#include "AcpProtocol.h"

#include <QHash>
#include <QJsonObject>
#include <QLatin1String>
#include <QList>
#include <QString>
#include <QStringList>
#include <QVector>

// Muse Code (`muse acp`), probed with 1.5.5 and read from its binary (the ACP
// adapter's mapping table and `muse schema generate-ts`). Pure Qt Core: what
// NotepadAI adds to its command line, and a translation of its updates into
// the shapes the model and the cards already know.
namespace AcpMuse {

// `muse acp ...`: the command itself is muse, whatever the entry is called.
bool isMuseAgent(const AcpAgentDefinition &def);

inline constexpr QLatin1String kAcpEnv("MUSE_EXPERIMENTAL_ACP");
inline constexpr QLatin1String kAcpEnvValue("on");

// What plain `muse acp` lacks to work in NotepadAI. MUSE_EXPERIMENTAL_ACP=on:
// without it the binary refuses to serve ACP. --trust-workspace: in an
// untrusted workspace muse silently drops the client's MCP servers (grill_me,
// team), its skills and its rules. Values the user set win.
AcpAgentDefinition withDefaults(AcpAgentDefinition def);

// --- reasoning effort -------------------------------------------------------
//
// muse 1.5.5 offers its own "thought_level" option only for a model whose
// catalog describes its tiers, and then only the described ones (one tier, for
// one old model). The tier can be set for a whole process, so NotepadAI offers
// the option itself and restarts the process (session/resume) to change it.
inline constexpr QLatin1String kEffortOptionId("reasoning_effort");
inline constexpr QLatin1String kEffortDefault("default"); // muse decides

bool isEffortTier(const QString &effort);
// `-c` settings that make `effort` win over the tiers saved in muse's
// settings.json. Empty for "" / "default" / an unknown tier. `throughLauncher`:
// the Windows launcher is PowerShell 5.1, which drops the quotes of an argument
// it passes on unless they are escaped once more.
QStringList effortArgs(const QString &effort, bool throughLauncher);
// Puts the effort option in `options` (replacing a one-level one of the
// agent's). False when the agent offers a real choice itself: then nothing
// changes and effort is the agent's business.
bool addEffortOption(QList<AcpProtocol::AcpConfigOption> &options, const QString &current);

// --- session/update ---------------------------------------------------------

// Per-session translator. muse reports every item of its transcript as a tool
// call and puts what matters in `_meta["dev.muse"]`; some of those rows never
// end, or repeat another row.
class UpdateAdapter
{
public:
    struct Step
    {
        QJsonObject update;
        // Progress of work that runs beside the turn (a backgrounded command,
        // a subagent): neither starts a turn nor keeps one open.
        bool background = false;
    };
    struct Result
    {
        QVector<Step> steps;
        // Cron jobs and monitor watches in the shape ScheduledJobTracker reads.
        QVector<QJsonObject> jobs;
    };

    Result adapt(const QJsonObject &update);

    // The card a wire toolCallId is shown on: a subagent or workflow row shares
    // the card of the call that launched it.
    QString cardId(const QString &toolCallId) const { return m_alias.value(toolCallId, toolCallId); }

    // session/request_permission named this call. A subagent's call reaches the
    // client only this way, unattributed, and muse never reports its end: it is
    // settled with the subagent.
    void notePermissionAsked(const QString &toolCallId);

private:
    struct Call
    {
        QString name;
        QString callId; // the provider's, which a workflow run id ends with
        QJsonObject rawInput;
        bool background = false;
    };
    struct Subagent
    {
        QString path; // "main/<role>/<n>", nested ones below their parent's
        QString status;
        QString text;
        bool nested = false; // shown inside a workflow or another subagent
        bool described = false;
    };
    struct Workflow
    {
        QString status;
        QString text;
    };
    struct Asked
    {
        QString onlySubagent; // the one subagent running when it was asked
        bool answered = false;
    };

    void adaptToolCall(const QJsonObject &update, const QJsonObject &meta, Result &out);
    void adaptSubagent(const QJsonObject &update, const QJsonObject &subagent, Result &out);
    void adaptWorkflow(const QJsonObject &update, const QJsonObject &workflow, Result &out);
    bool adaptLaunch(const QString &id, const Call &call, const QJsonObject &answer, Result &out);
    void adaptMonitor(const QString &id, const Call &call, const QJsonObject &update,
                      const QJsonObject &answer, Result &out);
    void adaptCron(const QString &id, const Call &call, const QJsonObject &update, Result &out);
    void setTaskLive(const QString &card, const QString &name, bool live, Result &out);
    void settleSubagentCalls(const QString &finished, Result &out);
    QStringList liveSubagents() const;
    QString subagentParent(const QString &path) const;

    QHash<QString, Call> m_calls;         // open calls
    QHash<QString, QString> m_alias;      // subagent / workflow row -> card
    QHash<QString, Subagent> m_subagents; // by card
    QHash<QString, Workflow> m_workflows; // by card
    QHash<QString, QString> m_workflowCards; // workflow run id -> card
    QHash<QString, QString> m_childLabels;   // subagent id -> label given by its workflow
    QHash<QString, QString> m_liveTasks;     // card -> name
    QHash<QString, Asked> m_asked;
};

} // namespace AcpMuse

#endif // ACP_MUSE_H
