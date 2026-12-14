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

#ifndef FOLDER_AS_WORKSPACE_FS_MODEL_H
#define FOLDER_AS_WORKSPACE_FS_MODEL_H

#include <QAbstractItemModel>
#include <QFileSystemWatcher>
#include <QHash>
#include <QIcon>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QTimer>

#include <cstdint>
#include <memory>
#include <vector>

#include "../remote/IWorkspaceFsModel.h"

class PathStatusIndex;

// High-performance, non-blocking local filesystem model powering the Files tab
// of FolderAsWorkspaceDock (implements remote::IWorkspaceFsModel).
//
// Architecture (replaces QFileSystemModel to eliminate multi-second UI freezes
// on large directories):
//   1) Off-thread enumeration + sorting on QThreadPool using Win32
//      FindFirstFileExW(FindExInfoBasic, FIND_FIRST_EX_LARGE_FETCH) on Windows
//      and opendir/readdir (d_type fast path) on POSIX — zero per-file stat()
//      or QFileInfo syscalls, ~2 ms for 5,000 files.
//   2) Flat contiguous std::vector<Entry> per listed DirNode, with lazy DirNode
//      allocation ONLY for directories that are actually fetched/expanded —
//      zero per-file and zero per-unexpanded-subdir heap allocations.
//   3) O(1) index/parent/rowCount/isDir/data via a per-DirNode ChildAnchor
//      (internalPointer = &parentDir->anchor) and maintained DirNode::rowInParent.
//   4) Lazy extension-keyed icon cache queried ONLY for visible viewport rows
//      on paint (SHGetFileInfoW with SHGFI_USEFILEATTRIBUTES on Windows — zero
//      disk touches and zero shell icon-overlay COM hooks).
//   5) Bounded QFileSystemWatcher (<= 60 watched dirs = 1 Windows watcher thread
//      max) with 50 ms per-directory coalescing, rerun-after while in flight,
//      and O(N) linear two-pointer sorted diff emitting contiguous row runs.
//   6) Coalesced O(loadedDirs) git-decoration refresh (notifyPathsChanged).
//
// The model never owns the PathStatusIndex — the dock owns it and must call
// setStatusIndex(nullptr) before the index is destroyed.
class FolderAsWorkspaceFsModel : public QAbstractItemModel, public remote::IWorkspaceFsModel
{
    Q_OBJECT

public:
    explicit FolderAsWorkspaceFsModel(QObject *parent = nullptr);
    ~FolderAsWorkspaceFsModel() override;

    // --- QAbstractItemModel --------------------------------------------------
    QModelIndex index(int row, int column, const QModelIndex &parent = QModelIndex()) const override;
    QModelIndex parent(const QModelIndex &child) const override;
    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    int columnCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    Qt::ItemFlags flags(const QModelIndex &index) const override;
    bool hasChildren(const QModelIndex &parent = QModelIndex()) const override;
    bool canFetchMore(const QModelIndex &parent) const override;
    void fetchMore(const QModelIndex &parent) override;
    void sort(int column, Qt::SortOrder order = Qt::AscendingOrder) override;
    QStringList mimeTypes() const override;
    QMimeData *mimeData(const QModelIndexList &indexes) const override;

    // Convenience path-lookup overload matching QFileSystemModel::index(path).
    QModelIndex index(const QString &path, int column = 0) const;

    // --- remote::IWorkspaceFsModel -------------------------------------------
    QModelIndex indexForPath(const QString &path) const override;
    QString filePath(const QModelIndex &index) const override;
    bool isDir(const QModelIndex &index) const override;
    int directoryChildCount(const QModelIndex &parent) const override;
    void setRootPath(const QString &path) override;
    QString rootPath() const override;
    QAbstractItemModel *asModel() override { return this; }

    // --- Local watcher & deletion helpers ------------------------------------
    // Drop the OS watch on a collapsed directory (releases Windows handles).
    void unwatchDirectory(const QString &path);
    // Re-arm the watch and run an async refresh+diff on a re-expanded directory.
    void watchAndRefreshDirectory(const QString &path);
    // Unwatch `path` and any watched descendants before unlinking on disk
    // (avoids Windows ERROR_ACCESS_DENIED / FindNextChangeNotification warnings),
    // then remove from disk and refresh the parent.
    bool removePath(const QString &path, bool isDir);

    // --- Git decoration plumbing ---------------------------------------------
    void setStatusIndex(const PathStatusIndex *idx);
    void setColorsEnabled(bool enabled);
    void setDarkPalette(bool isDark);

    bool colorsEnabled() const { return m_colorsEnabled; }
    bool isDarkPalette() const { return m_isDark; }

    // Emit coalesced dataChanged(ForegroundRole) for loaded rows affected by
    // `cleanPaths`. Unloaded paths are skipped with zero filesystem I/O.
    void notifyPathsChanged(const QSet<QString> &cleanPaths);

signals:
    // Contract required by remote::IWorkspaceFsModel — fired once a directory's
    // async enumeration has landed in the model.
    void directoryLoaded(const QString &path);

private:
    struct DirNode;
    struct RawEntry {
        QString name;
        bool isDir = false;
    };
    struct Entry {
        QString name;
        std::unique_ptr<DirNode> dirNode; // null for files & unexpanded subdirs
        bool isDir = false;
    };
    struct ChildAnchor {
        DirNode *owner = nullptr; // nullptr ONLY for m_topAnchor (root R's anchor)
    };
    struct DirNode {
        QString name;            // basename ("" for root R)
        QString fullPath;        // QDir::cleanPath() absolute path
        QString pathKey;         // canonical lookup key (lowercased on Windows)
        DirNode *parent = nullptr;
        int rowInParent = 0;
        int dirCount = 0;        // contiguous count of isDir==true at [0, dirCount)
        bool listed = false;
        bool listing = false;
        bool dirtyWhileInFlight = false;
        ChildAnchor anchor{this};
        std::vector<Entry> entries;
    };

    struct AsyncBridge;

    struct IconCache {
        QIcon folderIcon;
        QIcon genericFileIcon;
        QHash<QString, QIcon> extIcons; // lowercased extension -> cached QIcon
        bool initialized = false;

        const QIcon &iconFor(const QString &name, bool isDir);
        void ensureBaseIcons();
    };

    // Index / node resolution (all O(1)).
    DirNode *dirNodeFor(const QModelIndex &idx) const;
    DirNode *ensureDirNodeFor(const QModelIndex &idx);
    QModelIndex indexOfDirNode(const DirNode *dir) const;
    const Entry *entryFor(const QModelIndex &idx, const DirNode **outParent = nullptr) const;
    int findChildRow(const DirNode *parentDir, const QString &name) const;
    QString entryFullPath(const DirNode *parentDir, const QString &name) const;

    // Async listing lifecycle.
    void beginFetch(DirNode *dir);
    void onListingReady(std::uint64_t gen,
                        const QString &dirKey,
                        Qt::SortOrder sortedOrder,
                        bool ok,
                        std::vector<RawEntry> &&rawEntries);
    void populate(DirNode *dir, std::vector<RawEntry> &&rawEntries);
    void applyDiff(DirNode *dir, const std::vector<RawEntry> &fresh);

    // Watcher & subtree bookkeeping.
    void watchDirectory(const QString &cleanPath);
    void unwatchSubtree(const QString &cleanPath);
    void unregisterSubtree(DirNode *dir);
    void onWatcherDirectoryChanged(const QString &path);
    void flushWatchRefreshes();
    void notifyAllLoadedDirsForeground();

    static QString makePathKey(const QString &cleanPath);
    static void sortRawEntries(std::vector<RawEntry> &entries, Qt::SortOrder order);
    static bool entryLess(bool aDir, const QString &aName,
                          bool bDir, const QString &bName,
                          Qt::SortOrder order);

    static constexpr int kMaxWatchedDirs = 60;
    static constexpr int kWatchCoalesceMs = 50;

    ChildAnchor m_topAnchor{nullptr};
    std::unique_ptr<DirNode> m_root;
    QString m_rootPath;
    QString m_rootDisplayName;
    Qt::SortOrder m_sortOrder = Qt::AscendingOrder;

    // pathKey -> DirNode* for m_root and every allocated child DirNode.
    QHash<QString, DirNode *> m_loadedDirs;

    // Bounded live directory watcher.
    QFileSystemWatcher m_watcher;
    QStringList m_watchedOrder; // LRU front, MRU back (clean paths)
    QSet<QString> m_watchedKeys;
    QSet<QString> m_pendingWatchKeys;
    QTimer m_watchCoalesceTimer;

    std::shared_ptr<AsyncBridge> m_bridge;
    mutable IconCache m_iconCache;

    const PathStatusIndex *m_statusIndex = nullptr;
    bool m_colorsEnabled = true;
    bool m_isDark = false;
};

#endif // FOLDER_AS_WORKSPACE_FS_MODEL_H
