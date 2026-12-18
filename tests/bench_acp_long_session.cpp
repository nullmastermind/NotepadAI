/*
 * This file is part of Notepad Next.
 * Copyright 2026 NotepadAI contributors
 *
 * Notepad Next is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

// bench_acp_long_session: manual timing of the UI-thread cost of a long ACP
// session (days of tool calls and subagents). Not a ctest. Run through
// `just bench-acp [args]` (Release build in NotepadADE/build-bench).
//
// The session is either a real history file (copied into a temp dir: the
// original is never written) or a synthetic one with the same shape as the
// 391 MB session that froze the app (2026-12-18: 127,649 tool calls of which
// ~56% subagent children, 73,335 timeline entries, 17,162 messages, ~2.2 KB
// of output per call). Then:
//
//   1. Static costs on that session: model load, toHistoryJson (what the UI
//      thread runs 500 ms after any change), its serialisation (the history
//      thread, per flush), AcpTranscriptTruncation::compute (run per new
//      main-agent card), building the view.
//   2. A live stream replayed as claude-agent-acp wire frames through
//      AcpConnection -> AcpSessionModel -> AcpSessionView, the way
//      AcpAgentManager wires them (minus the git refresh hook), at a fixed
//      offered rate. Frames due are delivered on each 4 ms tick, as a pipe
//      backlog would be. Configs:
//        model          no view
//        visible        view shown
//        hidden         view hidden (a session tab that is not current)
//        hidden+store   hidden, history store attached (the real app)
//        visible+store  shown, history store attached
//      Measured: UI-thread CPU, other threads' CPU (history store), event
//      loop stalls (a 5 ms probe timer: a stall is what typing feels), frames
//      the UI thread could not take in time (backlog), history flushes, and
//      the synchronous handling time per frame kind.
//
// Debug builds of the bench link Qt's debug DLLs: their numbers are several
// times slower and only good for relative comparison.

#include <QApplication>
#include <QCommandLineParser>
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRandomGenerator>
#include <QSettings>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <memory>
#include <vector>

#include "AcpConnection.h"
#include "AcpHistoryStore.h"
#include "AcpSessionModel.h"
#include "AcpSessionView.h"
#include "AcpTranscriptTruncation.h"
#include "IAcpProcessChannel.h"

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#else
#include <ctime>
#endif

namespace {

// ---------------------------------------------------------------------------
// Process / thread measurements

struct CpuTimes
{
    double threadS = 0;  // calling (UI) thread
    double processS = 0; // all threads
};

CpuTimes cpuNow()
{
    CpuTimes t;
#ifdef Q_OS_WIN
    auto seconds = [](const FILETIME &f) {
        ULARGE_INTEGER v;
        v.LowPart = f.dwLowDateTime;
        v.HighPart = f.dwHighDateTime;
        return static_cast<double>(v.QuadPart) / 1e7;
    };
    FILETIME created, exited, kernel, user;
    if (GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user))
        t.threadS = seconds(kernel) + seconds(user);
    if (GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user))
        t.processS = seconds(kernel) + seconds(user);
#else
    timespec ts{};
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0)
        t.threadS = static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) / 1e9;
    if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts) == 0)
        t.processS = static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) / 1e9;
#endif
    return t;
}

// Private bytes in MB, -1 where not measured.
double privateMb()
{
#ifdef Q_OS_WIN
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&pmc),
                             sizeof(pmc)))
        return static_cast<double>(pmc.PrivateUsage) / (1024.0 * 1024.0);
#endif
    return -1;
}

double msSince(const QElapsedTimer &t)
{
    return static_cast<double>(t.nsecsElapsed()) / 1e6;
}

class Samples
{
public:
    void add(qint64 ns) { m_ns.push_back(ns); }
    qsizetype count() const { return static_cast<qsizetype>(m_ns.size()); }
    double totalMs() const
    {
        qint64 sum = 0;
        for (qint64 v : m_ns)
            sum += v;
        return static_cast<double>(sum) / 1e6;
    }
    // q in [0, 1], in microseconds.
    double percentileUs(double q) const
    {
        if (m_ns.empty())
            return 0;
        std::vector<qint64> sorted = m_ns;
        const auto k = static_cast<size_t>(q * static_cast<double>(sorted.size() - 1) + 0.5);
        std::nth_element(sorted.begin(), sorted.begin() + static_cast<std::ptrdiff_t>(k), sorted.end());
        return static_cast<double>(sorted[k]) / 1e3;
    }
    double maxUs() const
    {
        return m_ns.empty() ? 0 : static_cast<double>(*std::max_element(m_ns.begin(), m_ns.end())) / 1e3;
    }
    const std::vector<qint64> &raw() const { return m_ns; }

private:
    std::vector<qint64> m_ns;
};

// ---------------------------------------------------------------------------
// Text that looks like tool output and model prose (deterministic).

class Text
{
public:
    QString prose(int chars)
    {
        static const char *const kWords[] = {
            "the", "session", "agent", "call", "output", "file", "reading", "grouped", "spilled",
            "rule", "misses", "folder", "checking", "why", "fix", "stray", "logs", "shape",
            "before", "after", "handoff", "known", "brain", "update", "stream", "result"};
        constexpr int kCount = static_cast<int>(sizeof(kWords) / sizeof(kWords[0]));
        QString s;
        s.reserve(chars + 16);
        while (s.size() < chars) {
            if (!s.isEmpty())
                s += QLatin1Char(' ');
            s += QLatin1String(kWords[m_rng.bounded(kCount)]);
        }
        return s;
    }

    QString lines(int chars)
    {
        QString s;
        s.reserve(chars + 160);
        while (s.size() < chars) {
            s += QStringLiteral("src/module_%1/file_%2.cpp:%3: ")
                     .arg(m_rng.bounded(40))
                     .arg(m_rng.bounded(400))
                     .arg(m_rng.bounded(2000));
            s += prose(60 + m_rng.bounded(40));
            s += QLatin1Char('\n');
        }
        return s;
    }

    int bounded(int n) { return m_rng.bounded(n); }

private:
    QRandomGenerator m_rng{0x5eed1234u};
};

// Sizes taken from the real session (see the header comment).
constexpr int kOutputChars = 2200;
constexpr int kThoughtChunkChars = 140;
constexpr int kMessageChunkChars = 90;
constexpr int kSubagentEvery = 10;   // one Agent call every N steps
constexpr int kSubagentChildren = 12; // calls per subagent (56% of all calls)
constexpr int kMessageEvery = 4;     // an assistant message every N steps
constexpr int kUsageEvery = 8;
constexpr int kStepsPerTurn = 40;    // synthetic history only

const char *const kMainTools[] = {"Bash", "Read", "Grep", "Read", "Bash", "Edit"};
constexpr int kMainToolCount = static_cast<int>(sizeof(kMainTools) / sizeof(kMainTools[0]));

QString kindOf(const QString &tool)
{
    if (tool == QLatin1String("Bash"))
        return QStringLiteral("execute");
    if (tool == QLatin1String("Read"))
        return QStringLiteral("read");
    if (tool == QLatin1String("Grep"))
        return QStringLiteral("search");
    if (tool == QLatin1String("Edit"))
        return QStringLiteral("edit");
    return QStringLiteral("other");
}

QJsonObject inputFor(const QString &tool, Text &text)
{
    if (tool == QLatin1String("Bash"))
        return {{QStringLiteral("command"), QStringLiteral("cd /e/logs && grep -n '%1' %2.jsonl | head -40")
                                                .arg(text.prose(20), text.prose(12))},
                {QStringLiteral("description"), text.prose(50)}};
    if (tool == QLatin1String("Grep"))
        return {{QStringLiteral("pattern"), text.prose(30)}, {QStringLiteral("path"), QStringLiteral("internal/agent")}};
    return {{QStringLiteral("file_path"),
             QStringLiteral("D:/projects/acp-proxy/internal/agent/file_%1.go").arg(text.bounded(500))}};
}

QJsonArray textContent(const QString &text)
{
    return QJsonArray{QJsonObject{
        {QStringLiteral("type"), QStringLiteral("content")},
        {QStringLiteral("content"),
         QJsonObject{{QStringLiteral("type"), QStringLiteral("text")}, {QStringLiteral("text"), text}}}}};
}

// An ACP diff block of ~40 changed lines (the card's line counts run xdiff on it).
QJsonArray diffContent(Text &text)
{
    const QString base = text.lines(1800);
    QString changed = base;
    for (int i = 0; i < 20; ++i) {
        const int at = text.bounded(static_cast<int>(changed.size()) - 1);
        changed.insert(at, QStringLiteral("\n// edited %1\n").arg(i));
    }
    return QJsonArray{QJsonObject{{QStringLiteral("type"), QStringLiteral("diff")},
                                  {QStringLiteral("path"), QStringLiteral("D:/projects/acp-proxy/internal/agent/spilled.go")},
                                  {QStringLiteral("oldText"), base},
                                  {QStringLiteral("newText"), changed}}};
}

// ---------------------------------------------------------------------------
// Synthetic history: the model's own slots, no wire, no view, no store.

AcpProtocol::AcpToolCall startedCall(const QString &id, const QString &tool, const QString &parent)
{
    AcpProtocol::AcpToolCall tc;
    tc.id = id;
    tc.name = tool;
    tc.title = tool;
    tc.kind = kindOf(tool);
    tc.status = QStringLiteral("in_progress");
    tc.parentToolCallId = parent;
    return tc;
}

AcpProtocol::AcpToolCallUpdate finishedUpdate(const QString &id, const QJsonObject &input, const QJsonArray &content)
{
    AcpProtocol::AcpToolCallUpdate u;
    u.id = id;
    u.status = QStringLiteral("completed");
    u.rawInput = input;
    u.content = content;
    u.durationMs = 900;
    return u;
}

void populateSynthetic(AcpSessionModel &model, int totalCalls, Text &text)
{
    std::printf("synthetic history: %d tool calls\n", totalCalls);
    QElapsedTimer all;
    all.start();
    QElapsedTimer bucket;
    bucket.start();
    const int bucketSize = qMax(1, totalCalls / 10);
    int made = 0;
    int nextReport = bucketSize;
    int step = 0;
    while (made < totalCalls) {
        if (step % kStepsPerTurn == 0) {
            if (step > 0)
                model.onPromptEnded();
            model.appendUserMessage(text.prose(200), {});
            model.onPromptStarted();
        }
        model.onThoughtChunk(text.prose(3 * kThoughtChunkChars), QStringLiteral("th-%1").arg(step));
        if (step % kSubagentEvery == kSubagentEvery - 1) {
            const QString agentId = QStringLiteral("agent-%1").arg(made);
            const QJsonObject agentInput{{QStringLiteral("subagent_type"), QStringLiteral("general-purpose")},
                                         {QStringLiteral("description"), text.prose(40)},
                                         {QStringLiteral("prompt"), text.prose(900)}};
            model.onToolCallReceived(startedCall(agentId, QStringLiteral("Agent"), {}));
            ++made;
            for (int c = 0; c < kSubagentChildren && made < totalCalls; ++c, ++made) {
                const QString tool = QLatin1String(kMainTools[c % kMainToolCount]);
                const QString id = QStringLiteral("child-%1").arg(made);
                model.onToolCallReceived(startedCall(id, tool, agentId));
                model.onToolCallUpdated(finishedUpdate(id, inputFor(tool, text), textContent(text.lines(kOutputChars))));
            }
            model.onToolCallUpdated(finishedUpdate(agentId, agentInput, textContent(text.lines(1500))));
        } else {
            const QString tool = QLatin1String(kMainTools[step % kMainToolCount]);
            const QString id = QStringLiteral("call-%1").arg(made);
            model.onToolCallReceived(startedCall(id, tool, {}));
            model.onToolCallUpdated(finishedUpdate(
                id, inputFor(tool, text),
                tool == QLatin1String("Edit") ? diffContent(text) : textContent(text.lines(kOutputChars))));
            ++made;
        }
        if (step % kMessageEvery == 0)
            model.onMessageChunk(text.prose(3 * kMessageChunkChars), QStringLiteral("msg-%1").arg(step));
        ++step;
        if (made >= nextReport) {
            std::printf("  ingest up to %7d calls: %8.1f us per call\n", made,
                        static_cast<double>(bucket.nsecsElapsed()) / 1e3 / bucketSize);
            bucket.restart();
            nextReport += bucketSize;
        }
    }
    model.onPromptEnded();
    std::printf("  built in %.0f ms\n", msSince(all));
}

// ---------------------------------------------------------------------------
// Wire frames, shaped like claude-agent-acp's (see test_acp_session_view_wake).

const QString kAcpSessionId = QStringLiteral("bench-acp");

enum class Cat : std::uint8_t {
    Thought,
    Message,
    ToolStart,
    ToolInput,
    ToolDone,
    AgentStart,
    AgentInput,
    AgentDone,
    ChildStart,
    ChildInput,
    ChildDone,
    Usage,
    Count
};

const char *catName(Cat c)
{
    static const char *const kNames[] = {"thought chunk", "message chunk", "tool start", "tool input",
                                         "tool done", "agent start", "agent input", "agent done",
                                         "child start", "child input", "child done", "usage"};
    return kNames[static_cast<int>(c)];
}

struct Frame
{
    QByteArray bytes;
    Cat cat;
};

QByteArray frameBytes(const QJsonObject &obj)
{
    return QJsonDocument(obj).toJson(QJsonDocument::Compact) + '\n';
}

QByteArray update(const QString &kind, QJsonObject extra)
{
    extra.insert(QStringLiteral("sessionUpdate"), kind);
    return frameBytes({{QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                       {QStringLiteral("method"), QStringLiteral("session/update")},
                       {QStringLiteral("params"), QJsonObject{{QStringLiteral("sessionId"), kAcpSessionId},
                                                              {QStringLiteral("update"), extra}}}});
}

QByteArray chunkFrame(const QString &kind, const QString &text, const QString &messageId)
{
    return update(kind, {{QStringLiteral("content"), QJsonObject{{QStringLiteral("type"), QStringLiteral("text")},
                                                                 {QStringLiteral("text"), text}}},
                         {QStringLiteral("messageId"), messageId}});
}

// With the AIR capability only the first frame names the tool (and the parent).
QByteArray toolStartFrame(const QString &tool, const QString &id, const QString &parent)
{
    QJsonObject claudeCode{{QStringLiteral("toolName"), tool}};
    if (!parent.isEmpty())
        claudeCode.insert(QStringLiteral("parentToolUseId"), parent);
    return update(QStringLiteral("tool_call"),
                  {{QStringLiteral("_meta"), QJsonObject{{QStringLiteral("claudeCode"), claudeCode}}},
                   {QStringLiteral("toolCallId"), id},
                   {QStringLiteral("name"), tool},
                   {QStringLiteral("title"), tool},
                   {QStringLiteral("kind"), kindOf(tool)},
                   {QStringLiteral("status"), QStringLiteral("pending")},
                   {QStringLiteral("content"), QJsonArray{}}});
}

QByteArray toolInputFrame(const QString &id, const QJsonObject &rawInput)
{
    return update(QStringLiteral("tool_call_update"),
                  {{QStringLiteral("toolCallId"), id},
                   {QStringLiteral("status"), QStringLiteral("in_progress")},
                   {QStringLiteral("rawInput"), rawInput}});
}

QByteArray toolDoneFrame(const QString &id, const QJsonArray &content)
{
    return update(QStringLiteral("tool_call_update"),
                  {{QStringLiteral("toolCallId"), id},
                   {QStringLiteral("status"), QStringLiteral("completed")},
                   {QStringLiteral("content"), content}});
}

QByteArray usageFrame(int used)
{
    return update(QStringLiteral("usage_update"),
                  {{QStringLiteral("used"), used}, {QStringLiteral("size"), 1000000}});
}

// An endless agent turn: thoughts, main calls, an Agent call with its
// children every kSubagentEvery steps, assistant text, usage.
class WireScript
{
public:
    explicit WireScript(Text &text) : m_text(text) {}

    std::vector<Frame> take(size_t n)
    {
        std::vector<Frame> out;
        out.reserve(n);
        while (out.size() < n) {
            if (m_pending.empty())
                step();
            out.push_back(std::move(m_pending.front()));
            m_pending.pop_front();
        }
        return out;
    }

private:
    void push(Cat cat, QByteArray bytes) { m_pending.push_back({std::move(bytes), cat}); }

    void step()
    {
        ++m_step;
        const QString thoughtId = QStringLiteral("bench-thought-%1").arg(m_step);
        for (int i = 0; i < 2; ++i)
            push(Cat::Thought, chunkFrame(QStringLiteral("agent_thought_chunk"), m_text.prose(kThoughtChunkChars), thoughtId));
        if (m_step % kSubagentEvery == 0)
            subagent();
        else
            mainCall();
        if (m_step % kMessageEvery == 0) {
            const QString messageId = QStringLiteral("bench-msg-%1").arg(m_step);
            for (int i = 0; i < 3; ++i)
                push(Cat::Message, chunkFrame(QStringLiteral("agent_message_chunk"), m_text.prose(kMessageChunkChars), messageId));
        }
        if (m_step % kUsageEvery == 0)
            push(Cat::Usage, usageFrame(100000 + m_step));
    }

    void mainCall()
    {
        const QString tool = QLatin1String(kMainTools[m_step % kMainToolCount]);
        const QString id = QStringLiteral("bench-call-%1").arg(++m_seq);
        push(Cat::ToolStart, toolStartFrame(tool, id, {}));
        push(Cat::ToolInput, toolInputFrame(id, inputFor(tool, m_text)));
        push(Cat::ToolDone, toolDoneFrame(id, tool == QLatin1String("Edit") ? diffContent(m_text)
                                                                            : textContent(m_text.lines(kOutputChars))));
    }

    void subagent()
    {
        const QString agentId = QStringLiteral("bench-agent-%1").arg(++m_seq);
        push(Cat::AgentStart, toolStartFrame(QStringLiteral("Agent"), agentId, {}));
        push(Cat::AgentInput, toolInputFrame(agentId, {{QStringLiteral("subagent_type"), QStringLiteral("general-purpose")},
                                                       {QStringLiteral("description"), m_text.prose(40)},
                                                       {QStringLiteral("prompt"), m_text.prose(900)}}));
        for (int c = 0; c < kSubagentChildren; ++c) {
            const QString tool = QLatin1String(kMainTools[c % kMainToolCount]);
            const QString id = QStringLiteral("bench-child-%1").arg(++m_seq);
            push(Cat::ChildStart, toolStartFrame(tool, id, agentId));
            push(Cat::ChildInput, toolInputFrame(id, inputFor(tool, m_text)));
            push(Cat::ChildDone, toolDoneFrame(id, textContent(m_text.lines(kOutputChars))));
        }
        push(Cat::AgentDone, toolDoneFrame(agentId, textContent(m_text.lines(1500))));
    }

    Text &m_text;
    std::deque<Frame> m_pending;
    int m_step = 0;
    int m_seq = 0;
};

// ---------------------------------------------------------------------------
// The session under test.

class BenchChannel : public IAcpProcessChannel
{
public:
    explicit BenchChannel(QObject *parent = nullptr) : IAcpProcessChannel(parent) {}
    void start() override { m_running = true; }
    void write(const QByteArray &) override {}
    void kill() override { m_running = false; }
    bool isRunning() const override { return m_running; }
    void pushStdout(const QByteArray &chunk) { emit readyReadStdout(chunk); }

private:
    bool m_running = false;
};

// As AcpAgentManager::wireConnectionToModel, minus the git refresh hooks.
void wire(AcpConnection *conn, AcpSessionModel *model)
{
    QObject::connect(conn, &AcpConnection::messageChunk, model,
                     qOverload<const QString &, const QString &>(&AcpSessionModel::onMessageChunk));
    QObject::connect(conn, &AcpConnection::thoughtChunk, model,
                     qOverload<const QString &, const QString &>(&AcpSessionModel::onThoughtChunk));
    QObject::connect(conn, &AcpConnection::toolCallReceived, model, &AcpSessionModel::onToolCallReceived);
    QObject::connect(conn, &AcpConnection::toolCallUpdated, model, &AcpSessionModel::onToolCallUpdated);
    QObject::connect(conn, &AcpConnection::planReceived, model, &AcpSessionModel::onPlanReceived);
    QObject::connect(conn, &AcpConnection::usageUpdated, model, &AcpSessionModel::onUsageUpdated);
    QObject::connect(conn, &AcpConnection::usageReplaced, model, &AcpSessionModel::onUsageReplaced);
    QObject::connect(conn, &AcpConnection::promptStarted, model, &AcpSessionModel::onPromptStarted);
    QObject::connect(conn, &AcpConnection::promptEnded, model, &AcpSessionModel::onPromptEnded);
    QObject::connect(conn, &AcpConnection::asyncTasksChanged, model, &AcpSessionModel::onAsyncTasksChanged);
}

void describeSession(const AcpSessionModel &model)
{
    int children = 0;
    for (auto it = model.toolCalls().constBegin(); it != model.toolCalls().constEnd(); ++it) {
        if (!it->parentToolCallId.isEmpty())
            ++children;
    }
    std::printf("session: %lld tool calls (%d subagent children), %lld timeline entries, %lld messages\n",
                static_cast<long long>(model.toolCalls().size()), children,
                static_cast<long long>(model.timeline().size()), static_cast<long long>(model.messages().size()));
}

void staticCosts(const AcpSessionModel &model, bool serialize)
{
    std::printf("\n== static costs on this session ==\n");
    QJsonObject payload;
    for (int i = 0; i < 3; ++i) {
        QElapsedTimer t;
        t.start();
        payload = model.toHistoryJson();
        std::printf("  toHistoryJson (UI thread, 500 ms after a change) run %d: %8.1f ms\n", i + 1, msSince(t));
    }
    if (serialize) {
        QElapsedTimer t;
        t.start();
        const QByteArray bytes = QJsonDocument(payload).toJson(QJsonDocument::Indented);
        std::printf("  toJson(Indented) (history thread, per flush):       %8.1f ms, %.1f MB written\n",
                    msSince(t), static_cast<double>(bytes.size()) / (1024.0 * 1024.0));
    }
    payload = {};

    Samples truncation;
    for (int i = 0; i < 5; ++i) {
        QElapsedTimer t;
        t.start();
        const auto plan = AcpTranscriptTruncation::compute(model.timeline(), model.messages());
        truncation.add(t.nsecsElapsed());
        Q_UNUSED(plan);
    }
    std::printf("  AcpTranscriptTruncation::compute (per new card): p50 %8.1f ms (+ a loop over every entry)\n",
                truncation.percentileUs(0.5) / 1e3);
}

// ---------------------------------------------------------------------------
// Live replay

struct LiveResult
{
    QString config;
    double wallS = 0;
    double uiCpuS = 0;
    double otherCpuS = 0;
    size_t planned = 0;
    size_t delivered = 0;
    int flushes = 0;
    Samples probeGaps;
    std::array<Samples, static_cast<size_t>(Cat::Count)> perCat;
};

constexpr qint64 kProbeMs = 5;

LiveResult runLive(const QString &config, BenchChannel *channel, const std::vector<Frame> &frames,
                   int rate, double seconds, const int *flushCounter)
{
    LiveResult r;
    r.config = config;
    r.planned = frames.size();
    const int flushesBefore = flushCounter ? *flushCounter : 0;

    QEventLoop loop;
    QElapsedTimer clock;
    size_t next = 0;
    const double nsPerFrame = 1e9 / rate;

    QTimer feeder;
    feeder.setTimerType(Qt::PreciseTimer);
    feeder.setInterval(4);
    QObject::connect(&feeder, &QTimer::timeout, &loop, [&]() {
        const qint64 now = clock.nsecsElapsed();
        while (next < frames.size() && static_cast<double>(next) * nsPerFrame <= static_cast<double>(now)) {
            const Frame &f = frames[next++];
            QElapsedTimer t;
            t.start();
            channel->pushStdout(f.bytes);
            r.perCat[static_cast<size_t>(f.cat)].add(t.nsecsElapsed());
        }
    });

    QTimer probe;
    probe.setTimerType(Qt::PreciseTimer);
    probe.setInterval(static_cast<int>(kProbeMs));
    qint64 lastProbe = 0;
    QObject::connect(&probe, &QTimer::timeout, &loop, [&]() {
        const qint64 now = clock.nsecsElapsed();
        r.probeGaps.add(now - lastProbe);
        lastProbe = now;
    });

    QTimer::singleShot(static_cast<int>(seconds * 1000), &loop, &QEventLoop::quit);

    const CpuTimes cpu0 = cpuNow();
    clock.start();
    feeder.start();
    probe.start();
    loop.exec();
    feeder.stop();
    probe.stop();
    const CpuTimes cpu1 = cpuNow();

    r.wallS = static_cast<double>(clock.nsecsElapsed()) / 1e9;
    r.uiCpuS = cpu1.threadS - cpu0.threadS;
    r.otherCpuS = (cpu1.processS - cpu0.processS) - r.uiCpuS;
    r.delivered = next;
    r.flushes = flushCounter ? *flushCounter - flushesBefore : -1; // -1: no store attached
    return r;
}

void printLive(const LiveResult &r, int rate)
{
    const auto &gaps = r.probeGaps.raw();
    int stalls50 = 0;
    int stalls100 = 0;
    double frozenMs = 0;
    for (qint64 g : gaps) {
        const double ms = static_cast<double>(g) / 1e6;
        if (ms >= 50)
            ++stalls50;
        if (ms >= 100) {
            ++stalls100;
            frozenMs += ms;
        }
    }
    size_t offeredByEnd = static_cast<size_t>(r.wallS * rate);
    offeredByEnd = std::min(offeredByEnd, r.planned);
    const size_t backlog = offeredByEnd > r.delivered ? offeredByEnd - r.delivered : 0;

    std::printf("\n== live: %s (%.1f s, %d frames/s offered) ==\n", qPrintable(r.config), r.wallS, rate);
    std::printf("  UI thread CPU:      %6.1f%%  (%.2f s; %.0f us per frame delivered)\n",
                100.0 * r.uiCpuS / r.wallS, r.uiCpuS,
                r.delivered ? 1e6 * r.uiCpuS / static_cast<double>(r.delivered) : 0.0);
    std::printf("  other threads CPU:  %6.1f%%  (%.2f s)\n", 100.0 * r.otherCpuS / r.wallS, r.otherCpuS);
    std::printf("  event loop (5 ms probe): gap p50 %.1f ms, p99 %.1f ms, max %.1f ms; stalls >=50 ms: %d, "
                ">=100 ms: %d (%.0f ms frozen)\n",
                r.probeGaps.percentileUs(0.5) / 1e3, r.probeGaps.percentileUs(0.99) / 1e3,
                r.probeGaps.maxUs() / 1e3, stalls50, stalls100, frozenMs);
    std::printf("  frames delivered %zu of %zu offered by the end (backlog %zu)", r.delivered, offeredByEnd, backlog);
    if (r.flushes >= 0)
        std::printf(", history flushes %d", r.flushes);
    std::printf("\n");
    std::printf("  %-14s %7s %10s %9s %9s %9s %9s\n", "frame", "count", "total ms", "mean us", "p50 us",
                "p99 us", "max us");
    for (size_t i = 0; i < r.perCat.size(); ++i) {
        const Samples &s = r.perCat[i];
        if (s.count() == 0)
            continue;
        std::printf("  %-14s %7lld %10.1f %9.0f %9.0f %9.0f %9.0f\n", catName(static_cast<Cat>(i)),
                    static_cast<long long>(s.count()), s.totalMs(), 1e3 * s.totalMs() / static_cast<double>(s.count()),
                    s.percentileUs(0.5), s.percentileUs(0.99), s.maxUs());
    }
    std::fflush(stdout);
}

// Lets deferred work of the previous config (timers, layout, a pending
// history write) run before the next one is measured.
void settle(int ms)
{
    QEventLoop loop;
    QTimer::singleShot(ms, &loop, &QEventLoop::quit);
    loop.exec();
}

} // namespace

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    QCoreApplication::setOrganizationName(QStringLiteral("NotepadAIBench"));
    QCoreApplication::setApplicationName(QStringLiteral("bench_acp_long_session"));

    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("UI-thread cost of a long ACP session (manual bench)."));
    parser.addHelpOption();
    const QCommandLineOption historyOpt(QStringLiteral("history"),
        QStringLiteral("Real history file (<AppData>/NotepadAI/acp-history/<id>.json). Copied; never written."),
        QStringLiteral("file"));
    const QCommandLineOption syntheticOpt(QStringLiteral("synthetic"),
        QStringLiteral("Synthetic session with this many tool calls (default 20000 when no --history)."),
        QStringLiteral("calls"), QStringLiteral("20000"));
    const QCommandLineOption secondsOpt(QStringLiteral("seconds"), QStringLiteral("Seconds per live config (default 15)."),
                                        QStringLiteral("s"), QStringLiteral("15"));
    const QCommandLineOption rateOpt(QStringLiteral("rate"), QStringLiteral("Wire frames per second offered (default 60)."),
                                     QStringLiteral("n"), QStringLiteral("60"));
    const QCommandLineOption configsOpt(QStringLiteral("configs"),
        QStringLiteral("Comma list of model,visible,hidden,hidden+store,visible+store, or none (default all)."),
        QStringLiteral("list"), QStringLiteral("model,visible,hidden,hidden+store,visible+store"));
    const QCommandLineOption noSerializeOpt(QStringLiteral("no-serialize"),
        QStringLiteral("Skip timing toJson(Indented) of the whole payload (saves memory)."));
    parser.addOptions({historyOpt, syntheticOpt, secondsOpt, rateOpt, configsOpt, noSerializeOpt});
    parser.process(app);

    const int rate = qMax(1, parser.value(rateOpt).toInt());
    const double seconds = qMax(1.0, parser.value(secondsOpt).toDouble());
    const QStringList configs = parser.value(configsOpt).split(QLatin1Char(','), Qt::SkipEmptyParts);
    const auto wants = [&](const char *name) { return configs.contains(QLatin1String(name)); };

    // Everything the bench writes stays in this temp dir: settings, history.
    QStandardPaths::setTestModeEnabled(true);
    QTemporaryDir temp;
    if (!temp.isValid()) {
        std::fprintf(stderr, "cannot create a temp dir\n");
        return 1;
    }
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, temp.filePath(QStringLiteral("settings")));
    const QString historyDir = temp.filePath(QStringLiteral("acp-history"));
    QDir().mkpath(historyDir);

#ifdef NDEBUG
    std::printf("build: Release");
#else
    std::printf("build: Debug (Qt debug DLLs: numbers several times slower; compare only relatively)");
#endif
    std::printf(", platform %s, temp %s\n", qPrintable(QGuiApplication::platformName()), qPrintable(temp.path()));

    QString sessionId = QStringLiteral("bench-synthetic");
    Text text;
    const double memBefore = privateMb();
    std::unique_ptr<AcpSessionModel> model;
    if (parser.isSet(historyOpt)) {
        const QFileInfo source(parser.value(historyOpt));
        if (!source.isFile()) {
            std::fprintf(stderr, "no such history file: %s\n", qPrintable(source.filePath()));
            return 1;
        }
        sessionId = source.completeBaseName();
        const QString copy = QDir(historyDir).filePath(sessionId + QStringLiteral(".json"));
        std::printf("copying %s (%.1f MB) into the temp dir...\n", qPrintable(source.filePath()),
                    static_cast<double>(source.size()) / (1024.0 * 1024.0));
        if (!QFile::copy(source.filePath(), copy)) {
            std::fprintf(stderr, "copy failed\n");
            return 1;
        }
        QElapsedTimer t;
        t.start();
        {
            QFile f(copy);
            if (f.open(QIODevice::ReadOnly)) {
                const QByteArray bytes = f.readAll();
                const double readMs = msSince(t);
                const QJsonDocument doc = QJsonDocument::fromJson(bytes);
                std::printf("history read: %.0f ms, JSON parse: %.0f ms (%s)\n", readMs, msSince(t) - readMs,
                            doc.isObject() ? "object" : "not an object");
            }
        }
        t.restart();
        model = std::make_unique<AcpSessionModel>(sessionId, QStringLiteral("bench"), historyDir);
        std::printf("model load from disk: %.0f ms\n", msSince(t));
    } else {
        model = std::make_unique<AcpSessionModel>(sessionId, QStringLiteral("bench"), historyDir);
        populateSynthetic(*model, qMax(1, parser.value(syntheticOpt).toInt()), text);
    }
    const double memAfter = privateMb();
    describeSession(*model);
    if (memBefore >= 0)
        std::printf("private memory: +%.0f MB for the session (%.0f MB total)\n", memAfter - memBefore, memAfter);
    std::fflush(stdout);

    staticCosts(*model, !parser.isSet(noSerializeOpt));
    std::fflush(stdout);

    // Connection in an open prompt: the whole replay is one long live turn.
    AcpConnection conn;
    auto *channel = new BenchChannel(&conn);
    conn.attachChannelForTest(channel);
    channel->start();
    conn.setSessionIdForTest(kAcpSessionId);
    wire(&conn, model.get());
    model->appendUserMessage(QStringLiteral("bench: keep working"), {});
    conn.sendPrompt(QStringLiteral("bench: keep working"), {});

    const size_t framesPerRun = static_cast<size_t>(seconds * rate) + static_cast<size_t>(rate);
    WireScript script(text);
    std::vector<LiveResult> results;

    if (wants("model")) {
        const auto frames = script.take(framesPerRun);
        results.push_back(runLive(QStringLiteral("model (no view)"), channel, frames, rate, seconds, nullptr));
        printLive(results.back(), rate);
        settle(1000);
    }

    std::unique_ptr<AcpSessionView> view;
    const bool needView = wants("visible") || wants("hidden") || wants("hidden+store") || wants("visible+store");
    if (needView) {
        QElapsedTimer t;
        t.start();
        view = std::make_unique<AcpSessionView>(model.get(), &conn, nullptr);
        const double constructMs = msSince(t);
        t.restart();
        view->resize(560, 900);
        view->show();
        QCoreApplication::processEvents();
        std::printf("\nview: constructed in %.0f ms, first show + layout %.0f ms\n", constructMs, msSince(t));
        std::fflush(stdout);
        settle(500);
    }

    if (wants("visible")) {
        view->show();
        const auto frames = script.take(framesPerRun);
        results.push_back(runLive(QStringLiteral("visible"), channel, frames, rate, seconds, nullptr));
        printLive(results.back(), rate);
        settle(1000);
    }
    if (wants("hidden")) {
        view->hide();
        const auto frames = script.take(framesPerRun);
        results.push_back(runLive(QStringLiteral("hidden"), channel, frames, rate, seconds, nullptr));
        printLive(results.back(), rate);
        settle(1000);
    }

    QThread storeThread;
    AcpHistoryStore *store = nullptr;
    int flushes = 0;
    if (wants("hidden+store") || wants("visible+store")) {
        store = new AcpHistoryStore(nullptr);
        store->setCompactor(&AcpSessionModel::historyFromDisk);
        store->moveToThread(&storeThread);
        QObject::connect(&storeThread, &QThread::finished, store, &QObject::deleteLater);
        storeThread.start();
        QMetaObject::invokeMethod(store, "setHistoryDir", Qt::BlockingQueuedConnection, Q_ARG(QString, historyDir));
        QObject::connect(store, &AcpHistoryStore::flushed, &app, [&flushes]() { ++flushes; });

        // As in the app: a long session is restored from its files with the
        // store attached from the start. Write the session as it is now, then
        // reload it (base on disk: later changes are journal records).
        view.reset();
        QElapsedTimer t;
        t.start();
        QMetaObject::invokeMethod(store, "writeSnapshot", Qt::BlockingQueuedConnection,
                                  Q_ARG(QString, sessionId), Q_ARG(QJsonObject, model->toHistoryJson()));
        std::printf("\nstore setup: base written in %.0f ms (%.1f MB)\n", msSince(t),
                    static_cast<double>(QFileInfo(store->filePathForSession(sessionId)).size()) / (1024.0 * 1024.0));
        model.reset();
        t.restart();
        model = std::make_unique<AcpSessionModel>(sessionId, QStringLiteral("bench"), historyDir);
        model->setHistoryStore(store);
        std::printf("store setup: session reloaded in %.0f ms\n", msSince(t));
        wire(&conn, model.get());
        // A restored session continues with a new prompt (the connection's
        // prompt is still open, so the model is told directly).
        model->appendUserMessage(QStringLiteral("bench: keep working"), {});
        model->onPromptStarted();
        t.restart();
        view = std::make_unique<AcpSessionView>(model.get(), &conn, nullptr);
        view->resize(560, 900);
        view->show();
        QCoreApplication::processEvents();
        std::printf("store setup: view rebuilt in %.0f ms\n", msSince(t));
        std::fflush(stdout);
        settle(1000);
        flushes = 0;

        const auto journalMb = [&]() {
            return static_cast<double>(QFileInfo(store->journalPathForSession(sessionId)).size()) / (1024.0 * 1024.0);
        };
        if (wants("hidden+store")) {
            view->hide();
            const auto frames = script.take(framesPerRun);
            results.push_back(runLive(QStringLiteral("hidden+store (background session in the app)"), channel,
                                      frames, rate, seconds, &flushes));
            printLive(results.back(), rate);
            settle(1000);
            std::printf("  journal on disk: %.2f MB\n", journalMb());
        }
        if (wants("visible+store")) {
            view->show();
            const auto frames = script.take(framesPerRun);
            results.push_back(runLive(QStringLiteral("visible+store"), channel, frames, rate, seconds, &flushes));
            printLive(results.back(), rate);
            settle(1000);
            std::printf("  journal on disk: %.2f MB\n", journalMb());
        }
        std::fflush(stdout);
    }

    if (!results.empty()) {
        std::printf("\n== summary ==\n  %-46s %8s %8s %10s %10s %8s\n", "config", "UI CPU", "other", "stall p99",
                    "stall max", "backlog");
        for (const LiveResult &r : results) {
            const size_t offered = std::min(static_cast<size_t>(r.wallS * rate), r.planned);
            std::printf("  %-46s %7.0f%% %7.0f%% %8.1f ms %8.1f ms %8zu\n", qPrintable(r.config),
                        100.0 * r.uiCpuS / r.wallS, 100.0 * r.otherCpuS / r.wallS,
                        r.probeGaps.percentileUs(0.99) / 1e3, r.probeGaps.maxUs() / 1e3,
                        offered > r.delivered ? offered - r.delivered : size_t{0});
        }
    }
    std::fflush(stdout);

    // Detaching posts the last pending snapshot; the store writes it before its
    // thread stops (into the temp dir, which is removed on exit).
    view.reset();
    if (store) {
        model->setHistoryStore(nullptr);
        QMetaObject::invokeMethod(store, "flushAll", Qt::BlockingQueuedConnection);
        storeThread.quit();
        storeThread.wait();
    }
    model.reset();
    return 0;
}
