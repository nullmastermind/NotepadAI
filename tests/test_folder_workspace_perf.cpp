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

#include <QtTest>
#include <QApplication>
#include <QColor>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QHeaderView>
#include <QIcon>
#include <QMetaObject>
#include <QMimeData>
#include <QScrollBar>
#include <QTemporaryDir>
#include <QTreeView>
#include <QUrl>

#include <atomic>
#include <chrono>
#include <memory>
#include <thread>

#include "docks/FolderAsWorkspaceFsModel.h"
#include "docks/FolderAsWorkspaceProxyModel.h"
#include "git/GitStatusEntry.h"
#include "git/PathStatusIndex.h"

namespace {

// Measures the longest continuous block of the GUI event loop while active.
class UiStallProbe
{
public:
    explicit UiStallProbe(QObject *target) : m_target(target) {}
    ~UiStallProbe() { stop(); }

    void start()
    {
        m_stop.store(false, std::memory_order_release);
        m_maxLatencyMs.store(0, std::memory_order_release);
        m_thread = std::thread([this]() {
            using clock = std::chrono::steady_clock;
            while (!m_stop.load(std::memory_order_acquire)) {
                auto sentAt = clock::now();
                auto done = std::make_shared<std::atomic<bool>>(false);
                QMetaObject::invokeMethod(m_target, [this, sentAt, done]() {
                    const qint64 ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                          clock::now() - sentAt)
                                          .count();
                    qint64 prev = m_maxLatencyMs.load(std::memory_order_relaxed);
                    while (ms > prev && !m_maxLatencyMs.compare_exchange_weak(
                                            prev, ms, std::memory_order_relaxed)) {
                    }
                    done->store(true, std::memory_order_release);
                }, Qt::QueuedConnection);

                while (!done->load(std::memory_order_acquire) &&
                       !m_stop.load(std::memory_order_acquire)) {
                    const qint64 elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                               clock::now() - sentAt)
                                               .count();
                    qint64 prev = m_maxLatencyMs.load(std::memory_order_relaxed);
                    while (elapsed > prev && !m_maxLatencyMs.compare_exchange_weak(
                                                 prev, elapsed, std::memory_order_relaxed)) {
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        });
    }

    void stop()
    {
        m_stop.store(true, std::memory_order_release);
        if (m_thread.joinable()) {
            m_thread.join();
        }
    }

    qint64 maxLatencyMs() const { return m_maxLatencyMs.load(std::memory_order_acquire); }

private:
    QObject *m_target = nullptr;
    std::atomic<bool> m_stop{false};
    std::atomic<qint64> m_maxLatencyMs{0};
    std::thread m_thread;
};

void populateFlatDir(const QString &dirPath, int fileCount, int subdirCount)
{
    QDir d(dirPath);
    QVERIFY(d.mkpath(QStringLiteral(".")));
    for (int i = 0; i < subdirCount; ++i) {
        QVERIFY(d.mkpath(QStringLiteral("sub_%1").arg(i, 3, 10, QLatin1Char('0'))));
    }
    static const char *kExts[] = {".cpp", ".h", ".txt", ".json", ".js", ".ts", ".png", ".md"};
    constexpr int kExtCount = static_cast<int>(sizeof(kExts) / sizeof(kExts[0]));
    for (int i = 0; i < fileCount; ++i) {
        const QString path = dirPath + QStringLiteral("/file_%1%2")
                                           .arg(i, 6, 10, QLatin1Char('0'))
                                           .arg(QLatin1String(kExts[i % kExtCount]));
        QFile f(path);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.close();
    }
}

int configuredFileCount(int defaultCount)
{
    if (const QByteArray env = qgetenv("PERF_FILE_COUNT"); !env.isEmpty()) {
        bool ok = false;
        const int v = env.toInt(&ok);
        if (ok && v > 0) return v;
    }
    return defaultCount;
}

} // namespace

class TestFolderWorkspacePerf : public QObject
{
    Q_OBJECT

private slots:
    void expandLargeFlatDirectory_noUiFreeze();
    void notifyPathsChanged_bulkDeltaFast();
    void removePath_unwatchesAndUpdatesModel();
    void dragMimeData_preservesLocalFileUrls();
};

void TestFolderWorkspacePerf::expandLargeFlatDirectory_noUiFreeze()
{
    const int fileCount = configuredFileCount(5000);
    constexpr int kSubdirCount = 3;

    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    const QString root = QDir::cleanPath(tmp.path());
    const QString targetDir = root + QStringLiteral("/many_files");
    populateFlatDir(targetDir, fileCount, kSubdirCount);

    FolderAsWorkspaceFsModel model;
    FolderAsWorkspaceProxyModel proxy;
    PathStatusIndex statusIndex;

    GitStatusEntries entries;
    entries.reserve(200);
    for (int i = 0; i < 200; ++i) {
        GitStatusEntry e;
        e.relPath = QStringLiteral("many_files/file_%1.cpp").arg(i * 8, 6, 10, QLatin1Char('0'));
        e.section = (i % 2 == 0) ? GitStatusEntry::Tracked : GitStatusEntry::Untracked;
        e.change = (i % 2 == 0) ? GitStatusEntry::Modified : GitStatusEntry::Untracked_;
        entries.append(e);
    }
    statusIndex.rebuild(entries, root);
    model.setStatusIndex(&statusIndex);
    model.setColorsEnabled(true);
    model.setDarkPalette(true);
    proxy.setSourceModel(&model);

    QTreeView view;
    view.setFrameShape(QFrame::NoFrame);
    view.setModel(&proxy);
    view.setUniformRowHeights(true);
    view.header()->setVisible(false);
    view.setSelectionMode(QAbstractItemView::ExtendedSelection);
    view.setDragEnabled(true);
    view.setDragDropMode(QAbstractItemView::DragOnly);
    view.resize(293, 575);
    view.show();
    QVERIFY(QTest::qWaitForWindowExposed(&view, 5000));

    model.setRootPath(root);
    proxy.setRootSourcePath(root);

    const QModelIndex pr = proxy.index(0, 0, QModelIndex());
    QVERIFY(pr.isValid());
    view.setExpanded(pr, true);
    QVERIFY(QTest::qWaitFor([&]() { return proxy.rowCount(pr) > 0; }, 5000));

    const QModelIndex targetIdx = proxy.mapFromSource(model.indexForPath(targetDir));
    QVERIFY(targetIdx.isValid());

    bool dirLoaded = false;
    QObject::connect(&model, &FolderAsWorkspaceFsModel::directoryLoaded, &view,
                     [&](const QString &path) {
                         if (QDir::cleanPath(path) == targetDir) {
                             dirLoaded = true;
                         }
                     });

    UiStallProbe probe(&view);
    probe.start();

    QElapsedTimer totalTimer;
    totalTimer.start();
    view.expand(targetIdx);

    int rowsAtEnd = 0;
    while (totalTimer.elapsed() < 15000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents);
        rowsAtEnd = proxy.rowCount(targetIdx);
        if (dirLoaded && rowsAtEnd == fileCount + kSubdirCount) {
            view.viewport()->repaint();
            QCoreApplication::processEvents(QEventLoop::AllEvents);
            break;
        }
        QThread::msleep(2);
    }

    const qint64 totalMs = totalTimer.elapsed();
    probe.stop();
    const qint64 maxStallMs = probe.maxLatencyMs();

    // Also verify collapse + re-expand + scroll latency.
    view.collapse(targetIdx);
    QCoreApplication::processEvents();
    QElapsedTimer reexpandTimer;
    reexpandTimer.start();
    view.expand(targetIdx);
    QCoreApplication::processEvents();
    view.viewport()->repaint();
    const qint64 reexpandMs = reexpandTimer.elapsed();

    QElapsedTimer scrollTimer;
    scrollTimer.start();
    if (QScrollBar *sb = view.verticalScrollBar()) {
        sb->setValue(sb->maximum() / 2);
        QCoreApplication::processEvents();
        view.viewport()->repaint();
        sb->setValue(sb->maximum());
        QCoreApplication::processEvents();
        view.viewport()->repaint();
        sb->setValue(0);
        QCoreApplication::processEvents();
        view.viewport()->repaint();
    }
    const qint64 scrollMs = scrollTimer.elapsed();

    qInfo("[FolderWorkspacePerf] rows=%d totalMs=%lld maxUiStallMs=%lld reexpandMs=%lld scroll3xMs=%lld",
          rowsAtEnd, static_cast<long long>(totalMs), static_cast<long long>(maxStallMs),
          static_cast<long long>(reexpandMs), static_cast<long long>(scrollMs));

    QVERIFY2(dirLoaded, "directoryLoaded never fired");
    QCOMPARE(rowsAtEnd, fileCount + kSubdirCount);
    QCOMPARE(proxy.directoryChildCount(targetIdx), kSubdirCount);

    // Verify native icons and git status colors are intact.
    const QModelIndex firstDir = proxy.index(0, 0, targetIdx);
    QVERIFY(proxy.isDir(firstDir));
    QVERIFY(!proxy.data(firstDir, Qt::DecorationRole).value<QIcon>().isNull());

    const QModelIndex firstFile = proxy.index(kSubdirCount, 0, targetIdx);
    QVERIFY(!proxy.isDir(firstFile));
    QVERIFY(!proxy.data(firstFile, Qt::DecorationRole).value<QIcon>().isNull());
    const QColor fg = proxy.data(firstFile, Qt::ForegroundRole).value<QColor>();
    QVERIFY2(fg.isValid(), "expected git decoration ForegroundRole on file_000000.cpp");

    // Before the fix, 5,000 files stalled the UI thread for ~2,350 ms (total ~3,240 ms).
    const qint64 stallBudgetMs = (fileCount <= 5000) ? 200 : 400;
    const qint64 totalBudgetMs = (fileCount <= 5000) ? 1000 : 3000;
    QVERIFY2(maxStallMs <= stallBudgetMs,
             qPrintable(QStringLiteral("UI thread stalled for %1 ms (budget <= %2 ms)")
                            .arg(maxStallMs).arg(stallBudgetMs)));
    QVERIFY2(totalMs <= totalBudgetMs,
             qPrintable(QStringLiteral("Expand took %1 ms (budget <= %2 ms)")
                            .arg(totalMs).arg(totalBudgetMs)));
    QVERIFY2(reexpandMs <= 200,
             qPrintable(QStringLiteral("Re-expand took %1 ms (budget <= 200 ms)").arg(reexpandMs)));
    QVERIFY2(scrollMs <= 200,
             qPrintable(QStringLiteral("3x scroll took %1 ms (budget <= 200 ms)").arg(scrollMs)));
}

void TestFolderWorkspacePerf::notifyPathsChanged_bulkDeltaFast()
{
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    const QString root = QDir::cleanPath(tmp.path());
    const QString targetDir = root + QStringLiteral("/many_files");
    populateFlatDir(targetDir, 5000, 2);

    FolderAsWorkspaceFsModel model;
    FolderAsWorkspaceProxyModel proxy;
    proxy.setSourceModel(&model);
    model.setRootPath(root);
    proxy.setRootSourcePath(root);

    const QModelIndex pr = proxy.index(0, 0, QModelIndex());
    QVERIFY(QTest::qWaitFor([&]() { return proxy.rowCount(pr) > 0; }, 5000));

    const QModelIndex targetIdx = proxy.mapFromSource(model.indexForPath(targetDir));
    QVERIFY(targetIdx.isValid());
    if (proxy.canFetchMore(targetIdx)) {
        proxy.fetchMore(targetIdx);
    }
    QVERIFY(QTest::qWaitFor([&]() { return proxy.rowCount(targetIdx) == 5002; }, 5000));

    QSet<QString> dirty;
    dirty.reserve(2000);
    for (int i = 0; i < 2000; ++i) {
        dirty.insert(targetDir + QStringLiteral("/file_%1.cpp").arg(i * 2, 6, 10, QLatin1Char('0')));
    }

    QSignalSpy dcSpy(&proxy, &QAbstractItemModel::dataChanged);
    QElapsedTimer t;
    t.start();
    model.notifyPathsChanged(dirty);
    const qint64 notifyMs = t.elapsed();

    qInfo("[FolderWorkspacePerf] notify2kMs=%lld dataChangedEmissions=%lld",
          static_cast<long long>(notifyMs), static_cast<long long>(dcSpy.count()));

    // Before the fix, 2,000 dirty paths took ~943 ms and emitted 2,000 signals.
    QVERIFY2(notifyMs <= 50,
             qPrintable(QStringLiteral("notifyPathsChanged(2000) took %1 ms (budget <= 50 ms)").arg(notifyMs)));
    QVERIFY2(dcSpy.count() >= 1 && dcSpy.count() <= 4,
             qPrintable(QStringLiteral("expected coalesced dataChanged, got %1 emissions").arg(dcSpy.count())));
}

void TestFolderWorkspacePerf::removePath_unwatchesAndUpdatesModel()
{
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    const QString root = QDir::cleanPath(tmp.path());
    const QString sub = root + QStringLiteral("/watched_dir");
    QVERIFY(QDir().mkpath(sub));
    QFile f(sub + QStringLiteral("/a.txt"));
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.close();

    FolderAsWorkspaceFsModel model;
    model.setRootPath(root);
    QVERIFY(QTest::qWaitFor([&]() { return model.rowCount(model.indexForPath(root)) == 1; }, 5000));

    const QModelIndex subIdx = model.indexForPath(sub);
    QVERIFY(subIdx.isValid());
    if (model.canFetchMore(subIdx)) {
        model.fetchMore(subIdx);
    }
    QVERIFY(QTest::qWaitFor([&]() { return model.rowCount(subIdx) == 1; }, 5000));

    QVERIFY(model.removePath(sub, true));
    QVERIFY(!QFileInfo::exists(sub));
    QCOMPARE(model.rowCount(model.indexForPath(root)), 0);
}

void TestFolderWorkspacePerf::dragMimeData_preservesLocalFileUrls()
{
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    const QString root = QDir::cleanPath(tmp.path());
    const QString filePath = root + QStringLiteral("/hello.txt");
    QFile f(filePath);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.close();

    FolderAsWorkspaceFsModel model;
    FolderAsWorkspaceProxyModel proxy;
    proxy.setSourceModel(&model);
    model.setRootPath(root);
    proxy.setRootSourcePath(root);

    const QModelIndex pr = proxy.index(0, 0, QModelIndex());
    QVERIFY(QTest::qWaitFor([&]() { return proxy.rowCount(pr) == 1; }, 5000));

    const QModelIndex fileIdx = proxy.index(0, 0, pr);
    QVERIFY(proxy.flags(fileIdx).testFlag(Qt::ItemIsDragEnabled));
    std::unique_ptr<QMimeData> mime(proxy.mimeData({fileIdx}));
    QVERIFY(mime != nullptr);
    QVERIFY(mime->hasUrls());
    QCOMPARE(mime->urls().size(), 1);
    QCOMPARE(QDir::cleanPath(mime->urls().first().toLocalFile()), filePath);
}

QTEST_MAIN(TestFolderWorkspacePerf)
#include "test_folder_workspace_perf.moc"
