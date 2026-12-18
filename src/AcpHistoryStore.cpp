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

#include "AcpHistoryStore.h"
#include "DataPaths.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QSaveFile>
#include <QTimer>

Q_LOGGING_CATEGORY(lcAcpHistory, "notepadnext.acp.history")

namespace {
constexpr int kDebounceMs = 500;
} // namespace

AcpHistoryStore::AcpHistoryStore(QObject *parent)
    : QObject(parent)
    , m_historyDir(DataPaths::appDataLocation() + QStringLiteral("/acp-history"))
{
}

AcpHistoryStore::~AcpHistoryStore() = default;

QString AcpHistoryStore::historyDir() const
{
    return m_historyDir;
}

void AcpHistoryStore::setHistoryDir(const QString &dir)
{
    m_historyDir = dir;
}

QString AcpHistoryStore::filePathForSession(const QString &sessionId) const
{
    return m_historyDir + QStringLiteral("/") + sessionId + QStringLiteral(".json");
}

QString AcpHistoryStore::journalPathForSession(const QString &sessionId) const
{
    return m_historyDir + QStringLiteral("/") + sessionId + QStringLiteral(".journal");
}

void AcpHistoryStore::setCompactor(Compactor compactor)
{
    m_compactor = std::move(compactor);
}

QTimer *AcpHistoryStore::ensureTimer(const QString &sessionId)
{
    auto it = m_debounceTimers.find(sessionId);
    if (it != m_debounceTimers.end()) {
        return it.value();
    }
    auto *timer = new QTimer(this);
    timer->setSingleShot(true);
    timer->setInterval(kDebounceMs);
    QObject::connect(timer, &QTimer::timeout, this, [this, sessionId]() {
        flushOne(sessionId);
    });
    m_debounceTimers.insert(sessionId, timer);
    return timer;
}

void AcpHistoryStore::scheduleWrite(const QString &sessionId, const QJsonObject &payload)
{
    if (sessionId.isEmpty()) {
        qCWarning(lcAcpHistory) << "scheduleWrite called with empty sessionId — ignoring";
        return;
    }
    m_pendingPayloads.insert(sessionId, payload);
    QTimer *timer = ensureTimer(sessionId);
    // start() on an already-running single-shot timer resets the interval.
    timer->start(kDebounceMs);
}

void AcpHistoryStore::cancelPending(const QString &sessionId)
{
    auto it = m_debounceTimers.find(sessionId);
    if (it != m_debounceTimers.end()) {
        it.value()->stop();
    }
    m_pendingPayloads.remove(sessionId);
}

void AcpHistoryStore::writeSnapshot(const QString &sessionId, const QJsonObject &payload)
{
    if (sessionId.isEmpty()) {
        qCWarning(lcAcpHistory) << "writeSnapshot called with empty sessionId — ignoring";
        return;
    }
    cancelPending(sessionId);
    if (writeBase(sessionId, payload)) {
        emit flushed(sessionId);
    }
}

void AcpHistoryStore::appendJournal(const QString &sessionId, const QByteArray &lines)
{
    if (sessionId.isEmpty() || lines.isEmpty()) {
        return;
    }
    if (m_historyDir.isEmpty()) {
        qCWarning(lcAcpHistory) << "historyDir is empty — skipping journal for" << sessionId;
        return;
    }
    if (m_pendingPayloads.contains(sessionId)) {
        auto it = m_debounceTimers.find(sessionId);
        if (it != m_debounceTimers.end()) {
            it.value()->stop();
        }
        flushOne(sessionId);
    }
    QDir().mkpath(m_historyDir);
    const QString path = journalPathForSession(sessionId);
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Append)) {
        qCWarning(lcAcpHistory) << "[acp-history] journal open failed:" << path << f.errorString();
        return;
    }
    const qint64 written = f.write(lines);
    const qint64 size = f.size();
    f.close();
    if (written != lines.size()) {
        // A torn last line is dropped on load and the model then rewrites the
        // base, so nothing after it is trusted.
        qCWarning(lcAcpHistory) << "[acp-history] journal short write:" << path
                                << written << "/" << lines.size();
        return;
    }
    emit flushed(sessionId);
    maybeCompact(sessionId, size);
}

void AcpHistoryStore::maybeCompact(const QString &sessionId, qint64 journalSize)
{
    // Compacted once it is at least m_compactMinJournalBytes and half the
    // base: load replays it record by record, and the base rewrite costs
    // O(history), so compaction stays rare (amortised O(1) per record).
    if (!m_compactor || journalSize < m_compactMinJournalBytes) {
        return;
    }
    const qint64 baseSize = QFileInfo(filePathForSession(sessionId)).size();
    if (journalSize < baseSize / 2) {
        return;
    }
    const QJsonObject merged = m_compactor(m_historyDir, sessionId);
    if (merged.isEmpty()) {
        return;
    }
    // Records are idempotent, so a crash between the base commit and the
    // journal removal replays the old journal over the new base harmlessly.
    writeBase(sessionId, merged);
}

void AcpHistoryStore::deleteHistory(const QString &sessionId)
{
    if (sessionId.isEmpty()) {
        return;
    }
    auto it = m_debounceTimers.find(sessionId);
    if (it != m_debounceTimers.end()) {
        it.value()->stop();
        it.value()->deleteLater();
        m_debounceTimers.erase(it);
    }
    m_pendingPayloads.remove(sessionId);
    for (const QString &path : {filePathForSession(sessionId), journalPathForSession(sessionId)}) {
        QFile f(path);
        if (f.exists() && !f.remove()) {
            qCWarning(lcAcpHistory) << "failed to delete history file:" << path
                                    << f.errorString();
        }
    }
    emit historyDeleted(sessionId);
}

void AcpHistoryStore::flushAll()
{
    // Snapshot keys — flushOne mutates m_pendingPayloads.
    const QStringList sessions = m_pendingPayloads.keys();
    for (const QString &sid : sessions) {
        auto it = m_debounceTimers.find(sid);
        if (it != m_debounceTimers.end()) {
            it.value()->stop();
        }
        flushOne(sid);
    }
}

void AcpHistoryStore::flushOne(const QString &sessionId)
{
    auto it = m_pendingPayloads.find(sessionId);
    if (it == m_pendingPayloads.end()) {
        return;
    }
    // Copy required: the map slot is erased on the next line, so a const
    // reference into it.value() would dangle before the write below.
    // NOLINTNEXTLINE(performance-unnecessary-copy-initialization)
    const QJsonObject payload = it.value();
    m_pendingPayloads.erase(it);
    if (writeBase(sessionId, payload)) {
        emit flushed(sessionId);
    }
}

bool AcpHistoryStore::writeBase(const QString &sessionId, const QJsonObject &payload)
{
    if (m_historyDir.isEmpty()) {
        qCWarning(lcAcpHistory) << "historyDir is empty — skipping flush for" << sessionId;
        return false;
    }

    QDir().mkpath(m_historyDir);

    const QString target = filePathForSession(sessionId);
    QSaveFile saveFile(target);
    if (!saveFile.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        qCWarning(lcAcpHistory) << "[acp-history] open failed:" << target
                                << saveFile.errorString();
        return false;
    }
    // Compact: a long session's base is hundreds of MB; indenting it took
    // ~2x the serialisation time and ~1.5x the bytes.
    const QByteArray bytes = QJsonDocument(payload).toJson(QJsonDocument::Compact);
    const qint64 written = saveFile.write(bytes);
    if (written != bytes.size()) {
        qCWarning(lcAcpHistory) << "[acp-history] short write:" << target
                                << written << "/" << bytes.size();
        // Fall through to commit which will fail; let it report.
    }
    if (!saveFile.commit()) {
        qCWarning(lcAcpHistory) << "[acp-history] write failed:" << target
                                << saveFile.errorString();
        return false;
    }
    // The base now holds everything the journal described.
    const QString journal = journalPathForSession(sessionId);
    if (QFile::exists(journal) && !QFile::remove(journal)) {
        qCWarning(lcAcpHistory) << "[acp-history] journal remove failed:" << journal;
    }
    return true;
}
