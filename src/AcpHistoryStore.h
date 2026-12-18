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

#ifndef ACP_HISTORY_STORE_H
#define ACP_HISTORY_STORE_H

#include <QHash>
#include <QJsonObject>
#include <QLoggingCategory>
#include <QObject>
#include <QString>

#include <functional>

class QTimer;

Q_DECLARE_LOGGING_CATEGORY(lcAcpHistory)

// Worker object that persists per-session ACP transcripts to disk.
//
// Designed to live on its own QThread (owned by AcpAgentManager in Group 4),
// but works on any thread provided callers respect Qt thread-affinity by
// invoking the public slots via QMetaObject::invokeMethod or queued signals.
//
// A session is `<sessionId>.json` (the base snapshot) plus
// `<sessionId>.journal` (JSON lines AcpSessionModel appended since; the model
// owns the record format and replays it on load). Writing a base removes the
// journal. `writeSnapshot` / `appendJournal` write at once (the model already
// coalesces); `scheduleWrite` is debounced per session (500 ms single-shot
// timer) and REPLACES any pending payload for the session. A journal that
// grows past max(64 MB, base / 2) is compacted on this thread through the
// compactor (base + journal -> new base), so load time stays bounded.
//
// On successful flush the store emits `flushed(sessionId)`. This signal is
// part of the public API — callers (notably tests) use QSignalSpy to wait
// for write completion deterministically.
class AcpHistoryStore : public QObject
{
    Q_OBJECT

public:
    explicit AcpHistoryStore(QObject *parent = nullptr);
    ~AcpHistoryStore() override;

    // Returns the directory where session JSON files are written.
    // Default: <QStandardPaths::AppDataLocation>/acp-history.
    QString historyDir() const;

    // Override the history directory. Intended for tests using a
    // QTemporaryDir. Must be called from the thread that owns the store —
    // tests using a worker-thread store should invoke via QMetaObject
    // (hence Q_INVOKABLE) with a BlockingQueuedConnection.
    Q_INVOKABLE void setHistoryDir(const QString &dir);

    // Builds the on-disk path for a given sessionId — exposed for tests
    // that want to assert file existence/contents.
    QString filePathForSession(const QString &sessionId) const;
    QString journalPathForSession(const QString &sessionId) const;

    // Reads a session's base + journal into one snapshot (runs on the
    // store's thread). Set before the store moves to its thread. Without
    // one, journals are never compacted.
    using Compactor = std::function<QJsonObject(const QString &historyDir, const QString &sessionId)>;
    void setCompactor(Compactor compactor);
    // Smallest journal compacted (default 64 MB). Tests lower it.
    void setCompactMinJournalBytes(qint64 bytes) { m_compactMinJournalBytes = bytes; }

public slots:
    // Schedule (or reschedule) a persistence write for `sessionId`. The
    // payload replaces any pending payload for the same session — only the
    // last one wins. Safe to call repeatedly in tight loops.
    void scheduleWrite(const QString &sessionId, const QJsonObject &payload);

    // Write `payload` as the session's base now and drop its journal. Cancels
    // a pending scheduleWrite for the session (this payload is newer).
    void writeSnapshot(const QString &sessionId, const QJsonObject &payload);

    // Append journal lines (complete, newline-terminated records) after the
    // session's base. A pending scheduleWrite is written first, since the
    // lines describe changes made after it.
    void appendJournal(const QString &sessionId, const QByteArray &lines);

    // Delete the on-disk history (base and journal) for `sessionId` and any
    // pending in-memory payload. Missing-file is treated as success.
    void deleteHistory(const QString &sessionId);

    // Synchronously flush every pending payload to disk. Used at
    // manager-shutdown to drain outstanding writes before the worker
    // thread quits.
    void flushAll();

signals:
    // Emitted after a session payload (base or journal lines) has been
    // successfully written to disk. Public API (not debug-only): tests use this with QSignalSpy
    // to observe write completion deterministically.
    void flushed(const QString &sessionId);

    // Emitted after deleteHistory completes (whether or not a file existed
    // on disk — missing-file counts as success per the deleteHistory
    // contract). Used by tests to observe queued deletions deterministically.
    void historyDeleted(const QString &sessionId);

private:
    void flushOne(const QString &sessionId);
    bool writeBase(const QString &sessionId, const QJsonObject &payload);
    void cancelPending(const QString &sessionId);
    void maybeCompact(const QString &sessionId, qint64 journalSize);
    QTimer *ensureTimer(const QString &sessionId);

    Compactor m_compactor;
    qint64 m_compactMinJournalBytes = 64LL * 1024 * 1024;

    QString m_historyDir;
    QHash<QString, QTimer *> m_debounceTimers;
    QHash<QString, QJsonObject> m_pendingPayloads;
};

#endif // ACP_HISTORY_STORE_H
