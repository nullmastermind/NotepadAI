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

#include "FolderAsWorkspaceFsModel.h"

#include "../git/GitDiffPalette.h"
#include "../git/GitStatusEntry.h"
#include "../git/PathStatusIndex.h"

#include <QAbstractFileIconProvider>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QMetaObject>
#include <QMimeData>
#include <QPixmap>
#include <QRunnable>
#include <QThreadPool>
#include <QUrl>

#include <algorithm>
#include <atomic>
#include <functional>
#include <mutex>
#include <numeric>
#include <utility>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>
#ifdef _MSC_VER
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "user32.lib")
#endif
#else
#include <QMimeDatabase>
#include <dirent.h>
#include <sys/stat.h>
#endif

namespace {

constexpr int kMaxCachedExtensions = 512;

QColor colourForChange(GitStatusEntry::Change c, const GitDiffPalette &p)
{
    switch (c) {
    case GitStatusEntry::Unmerged:    return p.fgConflict;
    case GitStatusEntry::Deleted:     return p.fgDeleted;
    case GitStatusEntry::Modified:    return p.fgModified;
    case GitStatusEntry::TypeChanged: return p.fgModified;
    case GitStatusEntry::Added:       return p.fgAdded;
    case GitStatusEntry::Renamed:     return p.fgRenamed;
    case GitStatusEntry::Copied:      return p.fgRenamed;
    case GitStatusEntry::Untracked_:  return p.fgUntracked;
    }
    return {};
}

// Fast inline case-insensitive name comparison: stays in registers for pure ASCII
// (99.9% of codebases) and falls back to QString::compare for any non-ASCII char.
int compareNamesCaseInsensitive(const QString &a, const QString &b)
{
    const int na = a.size();
    const int nb = b.size();
    const int n = (na < nb) ? na : nb;
    const QChar *pa = a.constData();
    const QChar *pb = b.constData();
    for (int i = 0; i < n; ++i) {
        const char16_t ca = pa[i].unicode();
        const char16_t cb = pb[i].unicode();
        if ((ca | cb) >= 0x80) {
            return a.compare(b, Qt::CaseInsensitive);
        }
        const char16_t fa = (ca >= u'A' && ca <= u'Z') ? static_cast<char16_t>(ca | 0x20) : ca;
        const char16_t fb = (cb >= u'A' && cb <= u'Z') ? static_cast<char16_t>(cb | 0x20) : cb;
        if (fa != fb) {
            return (fa < fb) ? -1 : 1;
        }
    }
    if (na != nb) {
        return (na < nb) ? -1 : 1;
    }
    return 0;
}

// Split a QDir::cleanPath()-normalized absolute path into (parentPath, leafName).
// Handles Windows drive roots ("C:/foo" -> "C:/", "foo") and POSIX root ("/foo" -> "/", "foo").
bool splitParentAndName(const QString &cleanPath, QString &outParent, QString &outName)
{
    const int slash = cleanPath.lastIndexOf(QLatin1Char('/'));
    if (slash < 0 || slash == cleanPath.size() - 1) {
        return false;
    }
    if (slash == 0) {
        outParent = QStringLiteral("/");
    } else if (slash == 2 && cleanPath.size() > 2 && cleanPath[1] == QLatin1Char(':')) {
        outParent = cleanPath.left(3);
    } else {
        outParent = cleanPath.left(slash);
    }
    outName = cleanPath.mid(slash + 1);
    return !outName.isEmpty();
}

#ifdef Q_OS_WIN
QIcon loadWindowsShellIcon(const wchar_t *pseudoName, DWORD fileAttrs)
{
    QIcon icon;
    SHFILEINFOW sfiSmall{};
    if (SHGetFileInfoW(pseudoName, fileAttrs, &sfiSmall, sizeof(sfiSmall),
                       SHGFI_ICON | SHGFI_SMALLICON | SHGFI_USEFILEATTRIBUTES)
        && sfiSmall.hIcon) {
        const QImage img = QImage::fromHICON(sfiSmall.hIcon);
        DestroyIcon(sfiSmall.hIcon);
        if (!img.isNull()) {
            icon.addPixmap(QPixmap::fromImage(img));
        }
    }
    SHFILEINFOW sfiLarge{};
    if (SHGetFileInfoW(pseudoName, fileAttrs, &sfiLarge, sizeof(sfiLarge),
                       SHGFI_ICON | SHGFI_LARGEICON | SHGFI_USEFILEATTRIBUTES)
        && sfiLarge.hIcon) {
        const QImage img = QImage::fromHICON(sfiLarge.hIcon);
        DestroyIcon(sfiLarge.hIcon);
        if (!img.isNull()) {
            icon.addPixmap(QPixmap::fromImage(img));
        }
    }
    return icon;
}
#endif

} // namespace

struct FolderAsWorkspaceFsModel::AsyncBridge
{
    std::mutex mu;
    FolderAsWorkspaceFsModel *owner = nullptr;
    std::atomic<std::uint64_t> generation{0};
};

void FolderAsWorkspaceFsModel::IconCache::ensureBaseIcons()
{
    if (initialized) {
        return;
    }
    initialized = true;
#ifdef Q_OS_WIN
    folderIcon = loadWindowsShellIcon(L"folder", FILE_ATTRIBUTE_DIRECTORY);
    genericFileIcon = loadWindowsShellIcon(L"file", FILE_ATTRIBUTE_NORMAL);
#endif
    if (folderIcon.isNull() || genericFileIcon.isNull()) {
        QAbstractFileIconProvider fallback;
        if (folderIcon.isNull()) {
            folderIcon = fallback.icon(QAbstractFileIconProvider::Folder);
        }
        if (genericFileIcon.isNull()) {
            genericFileIcon = fallback.icon(QAbstractFileIconProvider::File);
        }
    }
}

const QIcon &FolderAsWorkspaceFsModel::IconCache::iconFor(const QString &name, bool isDir)
{
    ensureBaseIcons();
    if (isDir) {
        return folderIcon;
    }

    const int dot = name.lastIndexOf(QLatin1Char('.'));
    if (dot < 0 || dot >= name.size() - 1) {
        return genericFileIcon;
    }
    const int extLen = name.size() - dot;
    if (extLen > 32) {
        return genericFileIcon;
    }

    const QString ext = name.mid(dot).toLower();
    auto it = extIcons.constFind(ext);
    if (it != extIcons.constEnd()) {
        return it.value();
    }
    if (extIcons.size() >= kMaxCachedExtensions) {
        return genericFileIcon;
    }

    QIcon icon;
#ifdef Q_OS_WIN
    wchar_t pseudo[40];
    pseudo[0] = L'a';
    const int copyLen = std::min<int>(static_cast<int>(ext.size()), 38);
    const QChar *src = ext.constData();
    for (int i = 0; i < copyLen; ++i) {
        pseudo[1 + i] = static_cast<wchar_t>(src[i].unicode());
    }
    pseudo[1 + copyLen] = L'\0';
    icon = loadWindowsShellIcon(pseudo, FILE_ATTRIBUTE_NORMAL);
#else
    static const QMimeDatabase mimeDb;
    const QMimeType mime = mimeDb.mimeTypeForFile(name, QMimeDatabase::MatchExtension);
    if (mime.isValid()) {
        icon = QIcon::fromTheme(mime.iconName());
        if (icon.isNull()) {
            icon = QIcon::fromTheme(mime.genericIconName());
        }
    }
#endif
    if (icon.isNull()) {
        icon = genericFileIcon;
    }
    return extIcons.insert(ext, std::move(icon)).value();
}

FolderAsWorkspaceFsModel::FolderAsWorkspaceFsModel(QObject *parent)
    : QAbstractItemModel(parent)
    , m_bridge(std::make_shared<AsyncBridge>())
{
    m_bridge->owner = this;

    m_watchCoalesceTimer.setSingleShot(true);
    m_watchCoalesceTimer.setInterval(kWatchCoalesceMs);
    connect(&m_watchCoalesceTimer, &QTimer::timeout,
            this, &FolderAsWorkspaceFsModel::flushWatchRefreshes);
    connect(&m_watcher, &QFileSystemWatcher::directoryChanged,
            this, &FolderAsWorkspaceFsModel::onWatcherDirectoryChanged);
}

FolderAsWorkspaceFsModel::~FolderAsWorkspaceFsModel()
{
    m_bridge->generation.fetch_add(1, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(m_bridge->mu);
        m_bridge->owner = nullptr;
    }
    m_watchCoalesceTimer.stop();
    const QStringList watched = m_watcher.directories();
    if (!watched.isEmpty()) {
        m_watcher.removePaths(watched);
    }
}

QString FolderAsWorkspaceFsModel::makePathKey(const QString &cleanPath)
{
#ifdef Q_OS_WIN
    return cleanPath.toLower();
#else
    return cleanPath;
#endif
}

bool FolderAsWorkspaceFsModel::entryLess(bool aDir, const QString &aName,
                                         bool bDir, const QString &bName,
                                         Qt::SortOrder order)
{
    if (aDir != bDir) {
        return aDir;
    }
    const int ci = compareNamesCaseInsensitive(aName, bName);
    if (ci != 0) {
        return (order == Qt::AscendingOrder) ? (ci < 0) : (ci > 0);
    }
    const int cs = aName.compare(bName, Qt::CaseSensitive);
    return (order == Qt::AscendingOrder) ? (cs < 0) : (cs > 0);
}

void FolderAsWorkspaceFsModel::sortRawEntries(std::vector<RawEntry> &entries, Qt::SortOrder order)
{
    std::sort(entries.begin(), entries.end(),
              [order](const RawEntry &a, const RawEntry &b) {
                  return entryLess(a.isDir, a.name, b.isDir, b.name, order);
              });
}

FolderAsWorkspaceFsModel::DirNode *
FolderAsWorkspaceFsModel::dirNodeFor(const QModelIndex &idx) const
{
    if (!idx.isValid() || idx.column() != 0) {
        return nullptr;
    }
    const auto *anchor = static_cast<const ChildAnchor *>(idx.internalPointer());
    if (!anchor) {
        return nullptr;
    }
    if (anchor == &m_topAnchor) {
        return (idx.row() == 0) ? m_root.get() : nullptr;
    }
    DirNode *p = anchor->owner;
    if (!p || idx.row() < 0 || idx.row() >= static_cast<int>(p->entries.size())) {
        return nullptr;
    }
    return p->entries[idx.row()].dirNode.get();
}

FolderAsWorkspaceFsModel::DirNode *
FolderAsWorkspaceFsModel::ensureDirNodeFor(const QModelIndex &idx)
{
    if (!idx.isValid() || idx.column() != 0) {
        return nullptr;
    }
    const auto *anchor = static_cast<const ChildAnchor *>(idx.internalPointer());
    if (!anchor) {
        return nullptr;
    }
    if (anchor == &m_topAnchor) {
        return (idx.row() == 0) ? m_root.get() : nullptr;
    }
    DirNode *p = anchor->owner;
    if (!p || idx.row() < 0 || idx.row() >= static_cast<int>(p->entries.size())) {
        return nullptr;
    }
    Entry &e = p->entries[idx.row()];
    if (!e.isDir) {
        return nullptr;
    }
    if (!e.dirNode) {
        auto node = std::make_unique<DirNode>();
        node->name = e.name;
        node->fullPath = entryFullPath(p, e.name);
        node->pathKey = makePathKey(node->fullPath);
        node->parent = p;
        node->rowInParent = idx.row();
        DirNode *raw = node.get();
        e.dirNode = std::move(node);
        m_loadedDirs.insert(raw->pathKey, raw);
    }
    return e.dirNode.get();
}

QModelIndex FolderAsWorkspaceFsModel::indexOfDirNode(const DirNode *dir) const
{
    if (!dir) {
        return {};
    }
    if (!dir->parent) {
        return createIndex(0, 0, const_cast<ChildAnchor *>(&m_topAnchor));
    }
    return createIndex(dir->rowInParent, 0, &dir->parent->anchor);
}

const FolderAsWorkspaceFsModel::Entry *
FolderAsWorkspaceFsModel::entryFor(const QModelIndex &idx, const DirNode **outParent) const
{
    if (!idx.isValid() || idx.column() != 0) {
        return nullptr;
    }
    const auto *anchor = static_cast<const ChildAnchor *>(idx.internalPointer());
    if (!anchor || anchor == &m_topAnchor) {
        return nullptr;
    }
    const DirNode *p = anchor->owner;
    if (!p || idx.row() < 0 || idx.row() >= static_cast<int>(p->entries.size())) {
        return nullptr;
    }
    if (outParent) {
        *outParent = p;
    }
    return &p->entries[idx.row()];
}

QString FolderAsWorkspaceFsModel::entryFullPath(const DirNode *parentDir, const QString &name) const
{
    if (!parentDir) {
        return name;
    }
    if (parentDir->fullPath.endsWith(QLatin1Char('/'))) {
        return parentDir->fullPath + name;
    }
    return parentDir->fullPath + QLatin1Char('/') + name;
}

int FolderAsWorkspaceFsModel::findChildRow(const DirNode *parentDir, const QString &name) const
{
    if (!parentDir || parentDir->entries.empty()) {
        return -1;
    }
    const auto &entries = parentDir->entries;
    const int total = static_cast<int>(entries.size());
    const int dc = parentDir->dirCount;
    const Qt::SortOrder order = m_sortOrder;

    auto searchRange = [&](int beginIdx, int endIdx) -> int {
        if (beginIdx >= endIdx) {
            return -1;
        }
        auto first = entries.begin() + beginIdx;
        auto last = entries.begin() + endIdx;
        auto it = std::lower_bound(first, last, name,
                                   [order](const Entry &e, const QString &target) {
                                       const int ci = compareNamesCaseInsensitive(e.name, target);
                                       return (order == Qt::AscendingOrder) ? (ci < 0) : (ci > 0);
                                   });
        int ciFallback = -1;
        for (; it != last && compareNamesCaseInsensitive(it->name, name) == 0; ++it) {
            const int row = static_cast<int>(it - entries.begin());
            if (it->name == name) {
                return row;
            }
#ifdef Q_OS_WIN
            if (ciFallback < 0) {
                ciFallback = row;
            }
#endif
        }
        return ciFallback;
    };

    const int inDirs = searchRange(0, dc);
    if (inDirs >= 0) {
        return inDirs;
    }
    return searchRange(dc, total);
}

QModelIndex FolderAsWorkspaceFsModel::index(int row, int column, const QModelIndex &parent) const
{
    if (column != 0 || row < 0) {
        return {};
    }
    if (!parent.isValid()) {
        return (row == 0 && m_root)
                   ? createIndex(0, 0, const_cast<ChildAnchor *>(&m_topAnchor))
                   : QModelIndex();
    }
    DirNode *dir = dirNodeFor(parent);
    if (!dir || row >= static_cast<int>(dir->entries.size())) {
        return {};
    }
    return createIndex(row, 0, &dir->anchor);
}

QModelIndex FolderAsWorkspaceFsModel::index(const QString &path, int column) const
{
    return (column == 0) ? indexForPath(path) : QModelIndex();
}

QModelIndex FolderAsWorkspaceFsModel::parent(const QModelIndex &child) const
{
    if (!child.isValid()) {
        return {};
    }
    const auto *anchor = static_cast<const ChildAnchor *>(child.internalPointer());
    if (!anchor || anchor == &m_topAnchor) {
        return {};
    }
    return indexOfDirNode(anchor->owner);
}

int FolderAsWorkspaceFsModel::rowCount(const QModelIndex &parent) const
{
    if (!parent.isValid()) {
        return m_root ? 1 : 0;
    }
    if (parent.column() != 0) {
        return 0;
    }
    const DirNode *dir = dirNodeFor(parent);
    return dir ? static_cast<int>(dir->entries.size()) : 0;
}

int FolderAsWorkspaceFsModel::columnCount(const QModelIndex & /*parent*/) const
{
    return 1;
}

QVariant FolderAsWorkspaceFsModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.column() != 0) {
        return {};
    }
    const auto *anchor = static_cast<const ChildAnchor *>(index.internalPointer());
    if (!anchor) {
        return {};
    }
    const bool isRoot = (anchor == &m_topAnchor);
    const DirNode *parentDir = nullptr;
    const Entry *entry = nullptr;
    if (isRoot) {
        if (index.row() != 0 || !m_root) {
            return {};
        }
    } else {
        parentDir = anchor->owner;
        if (!parentDir || index.row() < 0 || index.row() >= static_cast<int>(parentDir->entries.size())) {
            return {};
        }
        entry = &parentDir->entries[index.row()];
    }

    switch (role) {
    case Qt::DisplayRole:
    case Qt::EditRole:
        return isRoot ? m_rootDisplayName : entry->name;
    case Qt::DecorationRole:
        return isRoot ? m_iconCache.iconFor(m_rootDisplayName, true)
                      : m_iconCache.iconFor(entry->name, entry->isDir);
    case Qt::ToolTipRole: {
        const QString full = isRoot ? m_rootPath : entryFullPath(parentDir, entry->name);
        return QDir::toNativeSeparators(full);
    }
    case Qt::ForegroundRole:
        if (m_colorsEnabled && m_statusIndex != nullptr && !m_statusIndex->isEmpty()) {
            const QString full = isRoot ? m_rootPath : entryFullPath(parentDir, entry->name);
            const bool dirFlag = isRoot ? true : entry->isDir;
            const auto change = dirFlag
                                    ? m_statusIndex->folderChangeClean(full)
                                    : m_statusIndex->fileChangeClean(full);
            if (change.has_value()) {
                const QColor c = colourForChange(*change, GitDiffPalette::current(m_isDark));
                if (c.isValid()) {
                    return c;
                }
            }
        }
        return {};
    default:
        return {};
    }
}

Qt::ItemFlags FolderAsWorkspaceFsModel::flags(const QModelIndex &index) const
{
    if (!index.isValid()) {
        return Qt::NoItemFlags;
    }
    return Qt::ItemIsEnabled | Qt::ItemIsSelectable | Qt::ItemIsDragEnabled;
}

bool FolderAsWorkspaceFsModel::hasChildren(const QModelIndex &parent) const
{
    if (!parent.isValid()) {
        return m_root != nullptr;
    }
    if (parent.column() != 0) {
        return false;
    }
    const auto *anchor = static_cast<const ChildAnchor *>(parent.internalPointer());
    if (!anchor) {
        return false;
    }
    if (anchor == &m_topAnchor) {
        if (parent.row() != 0 || !m_root) {
            return false;
        }
        return !m_root->listed || !m_root->entries.empty();
    }
    const DirNode *p = anchor->owner;
    if (!p || parent.row() < 0 || parent.row() >= static_cast<int>(p->entries.size())) {
        return false;
    }
    const Entry &e = p->entries[parent.row()];
    if (!e.isDir) {
        return false;
    }
    if (!e.dirNode || !e.dirNode->listed) {
        return true;
    }
    return !e.dirNode->entries.empty();
}

bool FolderAsWorkspaceFsModel::canFetchMore(const QModelIndex &parent) const
{
    if (!parent.isValid() || parent.column() != 0) {
        return false;
    }
    const auto *anchor = static_cast<const ChildAnchor *>(parent.internalPointer());
    if (!anchor) {
        return false;
    }
    if (anchor == &m_topAnchor) {
        return m_root && parent.row() == 0 && !m_root->listed && !m_root->listing;
    }
    const DirNode *p = anchor->owner;
    if (!p || parent.row() < 0 || parent.row() >= static_cast<int>(p->entries.size())) {
        return false;
    }
    const Entry &e = p->entries[parent.row()];
    if (!e.isDir) {
        return false;
    }
    return !e.dirNode || (!e.dirNode->listed && !e.dirNode->listing);
}

void FolderAsWorkspaceFsModel::fetchMore(const QModelIndex &parent)
{
    if (!canFetchMore(parent)) {
        return;
    }
    DirNode *dir = ensureDirNodeFor(parent);
    if (dir && !dir->listed && !dir->listing) {
        beginFetch(dir);
    }
}

void FolderAsWorkspaceFsModel::sort(int column, Qt::SortOrder order)
{
    if (column != 0 || order == m_sortOrder) {
        return;
    }
    m_sortOrder = order;
    if (!m_root) {
        return;
    }

    // Emit layoutAboutToBeChanged BEFORE snapshotting persistentIndexList():
    // connected proxies (e.g. FolderAsWorkspaceProxyModel) create their source
    // QPersistentModelIndexes inside their layoutAboutToBeChanged slot and rely
    // on our changePersistentIndexList() call to track the new rows.
    emit layoutAboutToBeChanged();

    const QModelIndexList oldPersistent = persistentIndexList();
    QSet<const DirNode *> dirsWithPersistent;
    for (const QModelIndex &idx : oldPersistent) {
        if (!idx.isValid()) continue;
        const auto *anchor = static_cast<const ChildAnchor *>(idx.internalPointer());
        if (anchor && anchor != &m_topAnchor && anchor->owner) {
            dirsWithPersistent.insert(anchor->owner);
        }
    }

    QHash<const DirNode *, std::vector<int>> remapByDir;
    for (DirNode *dir : std::as_const(m_loadedDirs)) {
        const int n = static_cast<int>(dir->entries.size());
        if (n <= 1) {
            continue;
        }
        std::vector<int> perm(static_cast<std::size_t>(n));
        std::iota(perm.begin(), perm.end(), 0);
        const auto &entries = dir->entries;
        std::sort(perm.begin(), perm.end(),
                  [&entries, order](int a, int b) {
                      return entryLess(entries[a].isDir, entries[a].name,
                                       entries[b].isDir, entries[b].name, order);
                  });

        const bool needRemap = dirsWithPersistent.contains(dir);
        std::vector<int> oldToNew;
        if (needRemap) {
            oldToNew.resize(static_cast<std::size_t>(n));
        }

        std::vector<Entry> reordered;
        reordered.reserve(static_cast<std::size_t>(n));
        for (int newRow = 0; newRow < n; ++newRow) {
            const int oldRow = perm[static_cast<std::size_t>(newRow)];
            if (needRemap) {
                oldToNew[static_cast<std::size_t>(oldRow)] = newRow;
            }
            reordered.push_back(std::move(dir->entries[static_cast<std::size_t>(oldRow)]));
        }
        dir->entries.swap(reordered);
        for (int r = 0; r < dir->dirCount; ++r) {
            if (dir->entries[static_cast<std::size_t>(r)].dirNode) {
                dir->entries[static_cast<std::size_t>(r)].dirNode->rowInParent = r;
            }
        }
        if (needRemap) {
            remapByDir.insert(dir, std::move(oldToNew));
        }
    }

    if (!oldPersistent.isEmpty()) {
        QModelIndexList newPersistent;
        newPersistent.reserve(oldPersistent.size());
        for (const QModelIndex &oldIdx : oldPersistent) {
            if (!oldIdx.isValid()) {
                newPersistent.append(QModelIndex());
                continue;
            }
            const auto *anchor = static_cast<const ChildAnchor *>(oldIdx.internalPointer());
            if (!anchor || anchor == &m_topAnchor) {
                newPersistent.append(oldIdx);
                continue;
            }
            const auto it = remapByDir.constFind(anchor->owner);
            if (it == remapByDir.constEnd()
                || oldIdx.row() < 0
                || oldIdx.row() >= static_cast<int>(it->size())) {
                newPersistent.append(oldIdx);
                continue;
            }
            const int newRow = (*it)[static_cast<std::size_t>(oldIdx.row())];
            newPersistent.append(createIndex(newRow, oldIdx.column(), oldIdx.internalPointer()));
        }
        changePersistentIndexList(oldPersistent, newPersistent);
    }

    emit layoutChanged();
}

QStringList FolderAsWorkspaceFsModel::mimeTypes() const
{
    return { QStringLiteral("text/uri-list") };
}

QMimeData *FolderAsWorkspaceFsModel::mimeData(const QModelIndexList &indexes) const
{
    QList<QUrl> urls;
    urls.reserve(indexes.size());
    for (const QModelIndex &idx : indexes) {
        if (!idx.isValid() || idx.column() != 0) {
            continue;
        }
        const QString path = filePath(idx);
        if (!path.isEmpty()) {
            urls.append(QUrl::fromLocalFile(path));
        }
    }
    auto *data = new QMimeData();
    data->setUrls(urls);
    return data;
}

QModelIndex FolderAsWorkspaceFsModel::indexForPath(const QString &path) const
{
    if (!m_root || path.isEmpty()) {
        return {};
    }
    const QString cleaned = QDir::cleanPath(path);
    const QString key = makePathKey(cleaned);

    if (DirNode *dir = m_loadedDirs.value(key, nullptr)) {
        return indexOfDirNode(dir);
    }

    QString parentPath;
    QString leafName;
    if (!splitParentAndName(cleaned, parentPath, leafName)) {
        return {};
    }
    DirNode *parentDir = m_loadedDirs.value(makePathKey(parentPath), nullptr);
    if (!parentDir || !parentDir->listed) {
        return {};
    }
    const int row = findChildRow(parentDir, leafName);
    if (row < 0) {
        return {};
    }
    return createIndex(row, 0, &parentDir->anchor);
}

QString FolderAsWorkspaceFsModel::filePath(const QModelIndex &index) const
{
    if (!index.isValid() || index.column() != 0) {
        return {};
    }
    const auto *anchor = static_cast<const ChildAnchor *>(index.internalPointer());
    if (!anchor) {
        return {};
    }
    if (anchor == &m_topAnchor) {
        return (index.row() == 0 && m_root) ? m_rootPath : QString();
    }
    const DirNode *p = anchor->owner;
    if (!p || index.row() < 0 || index.row() >= static_cast<int>(p->entries.size())) {
        return {};
    }
    return entryFullPath(p, p->entries[index.row()].name);
}

bool FolderAsWorkspaceFsModel::isDir(const QModelIndex &index) const
{
    if (!index.isValid() || index.column() != 0) {
        return false;
    }
    const auto *anchor = static_cast<const ChildAnchor *>(index.internalPointer());
    if (!anchor) {
        return false;
    }
    if (anchor == &m_topAnchor) {
        return index.row() == 0 && m_root != nullptr;
    }
    const DirNode *p = anchor->owner;
    if (!p || index.row() < 0 || index.row() >= static_cast<int>(p->entries.size())) {
        return false;
    }
    return p->entries[index.row()].isDir;
}

int FolderAsWorkspaceFsModel::directoryChildCount(const QModelIndex &parent) const
{
    if (!parent.isValid()) {
        return m_root ? 1 : 0;
    }
    const DirNode *dir = dirNodeFor(parent);
    return dir ? dir->dirCount : 0;
}

void FolderAsWorkspaceFsModel::setRootPath(const QString &path)
{
    m_bridge->generation.fetch_add(1, std::memory_order_release);
    m_watchCoalesceTimer.stop();
    m_pendingWatchKeys.clear();
    const QStringList watched = m_watcher.directories();
    if (!watched.isEmpty()) {
        m_watcher.removePaths(watched);
    }
    m_watchedOrder.clear();
    m_watchedKeys.clear();

    const QString cleaned = path.isEmpty() ? QString() : QDir::cleanPath(path);
    const QFileInfo fi(cleaned);
    const bool valid = !cleaned.isEmpty() && fi.exists() && fi.isDir();

    beginResetModel();
    m_loadedDirs.clear();
    m_root.reset();
    m_rootPath.clear();
    m_rootDisplayName.clear();

    if (valid) {
        m_rootPath = cleaned;
        m_rootDisplayName = fi.fileName();
        if (m_rootDisplayName.isEmpty()) {
            m_rootDisplayName = cleaned;
        }
        m_root = std::make_unique<DirNode>();
        m_root->fullPath = cleaned;
        m_root->pathKey = makePathKey(cleaned);
        m_loadedDirs.insert(m_root->pathKey, m_root.get());
    }
    endResetModel();

    if (m_root) {
        beginFetch(m_root.get());
    }
}

QString FolderAsWorkspaceFsModel::rootPath() const
{
    return m_rootPath;
}

namespace {

class EnumerateDirRunnable : public QRunnable
{
public:
    using RawPair = std::pair<QString, bool>;

    EnumerateDirRunnable(QString dirPath,
                         Qt::SortOrder order,
                         std::function<bool()> isCancelled,
                         std::function<void(bool, std::vector<RawPair> &&)> onDone)
        : m_dirPath(std::move(dirPath))
        , m_order(order)
        , m_isCancelled(std::move(isCancelled))
        , m_onDone(std::move(onDone))
    {
        setAutoDelete(true);
    }

    void run() override
    {
        if (m_isCancelled()) {
            return;
        }

        std::vector<RawPair> entries;
        entries.reserve(128);
        bool ok = false;

#ifdef Q_OS_WIN
        QString pattern = QDir::toNativeSeparators(m_dirPath);
        if (!pattern.endsWith(QLatin1Char('\\'))) {
            pattern.append(QLatin1Char('\\'));
        }
        pattern.append(QLatin1Char('*'));

        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileExW(reinterpret_cast<const wchar_t *>(pattern.utf16()),
                                    FindExInfoBasic,
                                    &fd,
                                    FindExSearchNameMatch,
                                    nullptr,
                                    FIND_FIRST_EX_LARGE_FETCH);
        if (h != INVALID_HANDLE_VALUE) {
            ok = true;
            int iter = 0;
            do {
                if ((++iter & 511) == 0 && m_isCancelled()) {
                    FindClose(h);
                    return;
                }
                const wchar_t *fn = fd.cFileName;
                if (fn[0] == L'.'
                    && (fn[1] == L'\0' || (fn[1] == L'.' && fn[2] == L'\0'))) {
                    continue;
                }
                if ((fd.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) != 0) {
                    continue;
                }
                const bool isDir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                entries.emplace_back(
                    QString::fromUtf16(reinterpret_cast<const char16_t *>(fn)),
                    isDir);
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        } else {
            const DWORD err = GetLastError();
            if (err == ERROR_FILE_NOT_FOUND || err == ERROR_NO_MORE_FILES) {
                ok = true;
            }
        }
#else
        const QByteArray encoded = QFile::encodeName(m_dirPath);
        DIR *d = opendir(encoded.constData());
        if (d) {
            ok = true;
            int iter = 0;
            const QByteArray prefix = encoded.endsWith('/') ? encoded : (encoded + '/');
            while (struct dirent *ent = readdir(d)) {
                if ((++iter & 511) == 0 && m_isCancelled()) {
                    closedir(d);
                    return;
                }
                const char *fn = ent->d_name;
                if (fn[0] == '.' && (fn[1] == '\0' || (fn[1] == '.' && fn[2] == '\0'))) {
                    continue;
                }
                bool isDir = false;
#ifdef _DIRENT_HAVE_D_TYPE
                if (ent->d_type == DT_DIR) {
                    isDir = true;
                } else if (ent->d_type == DT_REG) {
                    isDir = false;
                } else {
                    struct stat st{};
                    const QByteArray full = prefix + fn;
                    if (stat(full.constData(), &st) == 0) {
                        isDir = S_ISDIR(st.st_mode);
                    }
                }
#else
                struct stat st{};
                const QByteArray full = prefix + fn;
                if (stat(full.constData(), &st) == 0) {
                    isDir = S_ISDIR(st.st_mode);
                }
#endif
                entries.emplace_back(QFile::decodeName(fn), isDir);
            }
            closedir(d);
        }
#endif

        if (m_isCancelled()) {
            return;
        }

        const Qt::SortOrder order = m_order;
        std::sort(entries.begin(), entries.end(),
                  [order](const RawPair &a, const RawPair &b) {
                      if (a.second != b.second) {
                          return a.second;
                      }
                      const int ci = compareNamesCaseInsensitive(a.first, b.first);
                      if (ci != 0) {
                          return (order == Qt::AscendingOrder) ? (ci < 0) : (ci > 0);
                      }
                      const int cs = a.first.compare(b.first, Qt::CaseSensitive);
                      return (order == Qt::AscendingOrder) ? (cs < 0) : (cs > 0);
                  });

        if (m_isCancelled()) {
            return;
        }
        m_onDone(ok, std::move(entries));
    }

private:
    QString m_dirPath;
    Qt::SortOrder m_order;
    std::function<bool()> m_isCancelled;
    std::function<void(bool, std::vector<RawPair> &&)> m_onDone;
};

} // namespace

void FolderAsWorkspaceFsModel::beginFetch(DirNode *dir)
{
    if (!dir || dir->listing) {
        return;
    }
    dir->listing = true;
    dir->dirtyWhileInFlight = false;

    const std::uint64_t gen = m_bridge->generation.load(std::memory_order_acquire);
    const Qt::SortOrder order = m_sortOrder;
    const QString dirPath = dir->fullPath;
    const QString dirKey = dir->pathKey;
    auto bridge = m_bridge;

    auto *job = new EnumerateDirRunnable(
        dirPath, order,
        [bridge, gen]() {
            return bridge->generation.load(std::memory_order_acquire) != gen;
        },
        [bridge, gen, dirKey, order](bool ok, std::vector<std::pair<QString, bool>> &&pairs) {
            auto raw = std::make_shared<std::vector<RawEntry>>();
            raw->reserve(pairs.size());
            for (auto &p : pairs) {
                raw->push_back(RawEntry{std::move(p.first), p.second});
            }
            std::lock_guard<std::mutex> lock(bridge->mu);
            if (!bridge->owner || bridge->generation.load(std::memory_order_acquire) != gen) {
                return;
            }
            QMetaObject::invokeMethod(
                bridge->owner,
                [bridge, gen, dirKey, order, ok, raw]() {
                    if (!bridge->owner || bridge->generation.load(std::memory_order_acquire) != gen) {
                        return;
                    }
                    bridge->owner->onListingReady(gen, dirKey, order, ok, std::move(*raw));
                },
                Qt::QueuedConnection);
        });

    QThreadPool::globalInstance()->start(job);
}

void FolderAsWorkspaceFsModel::onListingReady(std::uint64_t gen,
                                              const QString &dirKey,
                                              Qt::SortOrder sortedOrder,
                                              bool ok,
                                              std::vector<RawEntry> &&rawEntries)
{
    if (gen != m_bridge->generation.load(std::memory_order_acquire)) {
        return;
    }
    DirNode *dir = m_loadedDirs.value(dirKey, nullptr);
    if (!dir) {
        return;
    }
    dir->listing = false;

    if (ok) {
        if (sortedOrder != m_sortOrder) {
            sortRawEntries(rawEntries, m_sortOrder);
        }
        if (!dir->listed) {
            populate(dir, std::move(rawEntries));
        } else {
            applyDiff(dir, rawEntries);
        }
        watchDirectory(dir->fullPath);
    } else if (!dir->listed) {
        dir->listed = true;
        const QModelIndex dirIdx = indexOfDirNode(dir);
        if (dirIdx.isValid()) {
            emit dataChanged(dirIdx, dirIdx);
        }
    }

    const QString loadedPath = dir->fullPath;
    const bool rerun = dir->dirtyWhileInFlight;
    dir->dirtyWhileInFlight = false;

    emit directoryLoaded(loadedPath);

    if (rerun && gen == m_bridge->generation.load(std::memory_order_acquire)) {
        if (DirNode *still = m_loadedDirs.value(dirKey, nullptr)) {
            beginFetch(still);
        }
    }
}

void FolderAsWorkspaceFsModel::populate(DirNode *dir, std::vector<RawEntry> &&rawEntries)
{
    dir->listed = true;
    const QModelIndex parentIdx = indexOfDirNode(dir);
    if (rawEntries.empty()) {
        dir->dirCount = 0;
        if (parentIdx.isValid()) {
            emit dataChanged(parentIdx, parentIdx);
        }
        return;
    }

    const int n = static_cast<int>(rawEntries.size());
    int dc = 0;
    while (dc < n && rawEntries[static_cast<std::size_t>(dc)].isDir) {
        ++dc;
    }

    beginInsertRows(parentIdx, 0, n - 1);
    dir->entries.clear();
    dir->entries.reserve(static_cast<std::size_t>(n));
    for (RawEntry &r : rawEntries) {
        Entry e;
        e.name = std::move(r.name);
        e.isDir = r.isDir;
        dir->entries.push_back(std::move(e));
    }
    dir->dirCount = dc;
    endInsertRows();
}

void FolderAsWorkspaceFsModel::applyDiff(DirNode *dir, const std::vector<RawEntry> &fresh)
{
    if (dir->entries.size() == fresh.size()) {
        bool same = true;
        for (std::size_t i = 0; i < fresh.size(); ++i) {
            if (dir->entries[i].isDir != fresh[i].isDir || dir->entries[i].name != fresh[i].name) {
                same = false;
                break;
            }
        }
        if (same) {
            return;
        }
    }

    const QModelIndex parentIdx = indexOfDirNode(dir);
    const Qt::SortOrder order = m_sortOrder;

    std::vector<int> removedRows;
    std::size_t i = 0;
    std::size_t j = 0;
    while (i < dir->entries.size() && j < fresh.size()) {
        const Entry &oe = dir->entries[i];
        const RawEntry &ne = fresh[j];
        if (oe.isDir == ne.isDir && oe.name == ne.name) {
            ++i;
            ++j;
        } else if (entryLess(oe.isDir, oe.name, ne.isDir, ne.name, order)) {
            removedRows.push_back(static_cast<int>(i));
            ++i;
        } else {
            ++j;
        }
    }
    while (i < dir->entries.size()) {
        removedRows.push_back(static_cast<int>(i));
        ++i;
    }

    for (int k = static_cast<int>(removedRows.size()) - 1; k >= 0; ) {
        const int last = removedRows[static_cast<std::size_t>(k)];
        int first = last;
        while (k > 0 && removedRows[static_cast<std::size_t>(k - 1)] == first - 1) {
            --k;
            first = removedRows[static_cast<std::size_t>(k)];
        }
        --k;

        for (int r = first; r <= last; ++r) {
            if (dir->entries[static_cast<std::size_t>(r)].dirNode) {
                unregisterSubtree(dir->entries[static_cast<std::size_t>(r)].dirNode.get());
            }
        }
        beginRemoveRows(parentIdx, first, last);
        dir->entries.erase(dir->entries.begin() + first, dir->entries.begin() + last + 1);
        endRemoveRows();
    }

    std::size_t cur = 0;
    std::size_t fj = 0;
    while (fj < fresh.size()) {
        if (cur < dir->entries.size()
            && dir->entries[cur].isDir == fresh[fj].isDir
            && dir->entries[cur].name == fresh[fj].name) {
            ++cur;
            ++fj;
            continue;
        }
        std::size_t runEnd = fj + 1;
        while (runEnd < fresh.size()
               && (cur >= dir->entries.size()
                   || dir->entries[cur].isDir != fresh[runEnd].isDir
                   || dir->entries[cur].name != fresh[runEnd].name)) {
            ++runEnd;
        }
        const int insertPos = static_cast<int>(cur);
        const int count = static_cast<int>(runEnd - fj);
        beginInsertRows(parentIdx, insertPos, insertPos + count - 1);
        std::vector<Entry> batch;
        batch.reserve(static_cast<std::size_t>(count));
        for (std::size_t r = fj; r < runEnd; ++r) {
            Entry e;
            e.name = fresh[r].name;
            e.isDir = fresh[r].isDir;
            batch.push_back(std::move(e));
        }
        dir->entries.insert(dir->entries.begin() + insertPos,
                            std::make_move_iterator(batch.begin()),
                            std::make_move_iterator(batch.end()));
        endInsertRows();
        cur += static_cast<std::size_t>(count);
        fj = runEnd;
    }

    int dc = 0;
    const int total = static_cast<int>(dir->entries.size());
    while (dc < total && dir->entries[static_cast<std::size_t>(dc)].isDir) {
        if (dir->entries[static_cast<std::size_t>(dc)].dirNode) {
            dir->entries[static_cast<std::size_t>(dc)].dirNode->rowInParent = dc;
        }
        ++dc;
    }
    dir->dirCount = dc;
}

void FolderAsWorkspaceFsModel::watchDirectory(const QString &cleanPath)
{
    if (cleanPath.isEmpty()) {
        return;
    }
    const QString key = makePathKey(cleanPath);
    if (m_watchedKeys.contains(key)) {
        for (int i = 0; i < m_watchedOrder.size(); ++i) {
            if (makePathKey(m_watchedOrder[i]) == key) {
                m_watchedOrder.move(i, m_watchedOrder.size() - 1);
                break;
            }
        }
        return;
    }
    while (m_watchedOrder.size() >= kMaxWatchedDirs) {
        int evictIdx = 0;
        if (m_root && makePathKey(m_watchedOrder[0]) == m_root->pathKey && m_watchedOrder.size() > 1) {
            evictIdx = 1;
        }
        const QString victim = m_watchedOrder.takeAt(evictIdx);
        m_watchedKeys.remove(makePathKey(victim));
        m_watcher.removePath(victim);
    }
    if (m_watcher.addPath(cleanPath)) {
        m_watchedOrder.append(cleanPath);
        m_watchedKeys.insert(key);
    }
}

void FolderAsWorkspaceFsModel::unwatchDirectory(const QString &path)
{
    if (path.isEmpty()) {
        return;
    }
    const QString key = makePathKey(QDir::cleanPath(path));
    if (!m_watchedKeys.remove(key)) {
        return;
    }
    for (int i = 0; i < m_watchedOrder.size(); ++i) {
        if (makePathKey(m_watchedOrder[i]) == key) {
            const QString removed = m_watchedOrder.takeAt(i);
            m_watcher.removePath(removed);
            break;
        }
    }
}

void FolderAsWorkspaceFsModel::watchAndRefreshDirectory(const QString &path)
{
    if (path.isEmpty()) {
        return;
    }
    const QString cleaned = QDir::cleanPath(path);
    DirNode *dir = m_loadedDirs.value(makePathKey(cleaned), nullptr);
    if (!dir || !dir->listed) {
        return;
    }
    watchDirectory(dir->fullPath);
    if (dir->listing) {
        dir->dirtyWhileInFlight = true;
    } else {
        beginFetch(dir);
    }
}

void FolderAsWorkspaceFsModel::unwatchSubtree(const QString &cleanPath)
{
    if (cleanPath.isEmpty() || m_watchedOrder.isEmpty()) {
        return;
    }
    const QString key = makePathKey(cleanPath);
    const QString prefix = key.endsWith(QLatin1Char('/')) ? key : (key + QLatin1Char('/'));
    QStringList toRemove;
    for (int i = m_watchedOrder.size() - 1; i >= 0; --i) {
        const QString wk = makePathKey(m_watchedOrder[i]);
        if (wk == key || wk.startsWith(prefix)) {
            toRemove.append(m_watchedOrder.takeAt(i));
            m_watchedKeys.remove(wk);
        }
    }
    if (!toRemove.isEmpty()) {
        m_watcher.removePaths(toRemove);
    }
}

void FolderAsWorkspaceFsModel::unregisterSubtree(DirNode *dir)
{
    if (!dir) {
        return;
    }
    for (int r = 0; r < dir->dirCount; ++r) {
        if (dir->entries[static_cast<std::size_t>(r)].dirNode) {
            unregisterSubtree(dir->entries[static_cast<std::size_t>(r)].dirNode.get());
        }
    }
    m_loadedDirs.remove(dir->pathKey);
    m_pendingWatchKeys.remove(dir->pathKey);
    unwatchDirectory(dir->fullPath);
}

bool FolderAsWorkspaceFsModel::removePath(const QString &path, bool isDir)
{
    const QString cleaned = QDir::cleanPath(path);
    if (cleaned.isEmpty()) {
        return false;
    }
    unwatchSubtree(cleaned);

    const bool ok = isDir ? QDir(cleaned).removeRecursively() : QFile::remove(cleaned);
    if (!ok) {
        return false;
    }

    QString parentPath;
    QString leafName;
    if (splitParentAndName(cleaned, parentPath, leafName)) {
        if (DirNode *parentDir = m_loadedDirs.value(makePathKey(parentPath), nullptr)) {
            const int row = findChildRow(parentDir, leafName);
            if (row >= 0) {
                if (parentDir->entries[static_cast<std::size_t>(row)].dirNode) {
                    unregisterSubtree(parentDir->entries[static_cast<std::size_t>(row)].dirNode.get());
                }
                const bool wasDir = parentDir->entries[static_cast<std::size_t>(row)].isDir;
                const QModelIndex parentIdx = indexOfDirNode(parentDir);
                beginRemoveRows(parentIdx, row, row);
                parentDir->entries.erase(parentDir->entries.begin() + row);
                if (wasDir && parentDir->dirCount > 0) {
                    --parentDir->dirCount;
                }
                endRemoveRows();
                for (int r = row; r < parentDir->dirCount; ++r) {
                    if (parentDir->entries[static_cast<std::size_t>(r)].dirNode) {
                        parentDir->entries[static_cast<std::size_t>(r)].dirNode->rowInParent = r;
                    }
                }
            }
        }
    }
    return true;
}

void FolderAsWorkspaceFsModel::onWatcherDirectoryChanged(const QString &path)
{
    const QString key = makePathKey(QDir::cleanPath(path));
    if (!m_loadedDirs.contains(key)) {
        return;
    }
    m_pendingWatchKeys.insert(key);
    if (!m_watchCoalesceTimer.isActive()) {
        m_watchCoalesceTimer.start();
    }
}

void FolderAsWorkspaceFsModel::flushWatchRefreshes()
{
    if (m_pendingWatchKeys.isEmpty()) {
        return;
    }
    const QSet<QString> keys = std::move(m_pendingWatchKeys);
    m_pendingWatchKeys.clear();
    for (const QString &key : keys) {
        DirNode *dir = m_loadedDirs.value(key, nullptr);
        if (!dir || !dir->listed) {
            continue;
        }
        if (dir->listing) {
            dir->dirtyWhileInFlight = true;
        } else {
            beginFetch(dir);
        }
    }
}

void FolderAsWorkspaceFsModel::setStatusIndex(const PathStatusIndex *idx)
{
    m_statusIndex = idx;
}

void FolderAsWorkspaceFsModel::setColorsEnabled(bool enabled)
{
    if (m_colorsEnabled == enabled) {
        return;
    }
    m_colorsEnabled = enabled;
    if (m_statusIndex != nullptr) {
        notifyAllLoadedDirsForeground();
    }
}

void FolderAsWorkspaceFsModel::setDarkPalette(bool isDark)
{
    if (m_isDark == isDark) {
        return;
    }
    m_isDark = isDark;
    if (m_colorsEnabled && m_statusIndex != nullptr) {
        notifyAllLoadedDirsForeground();
    }
}

void FolderAsWorkspaceFsModel::notifyAllLoadedDirsForeground()
{
    if (!m_root) {
        return;
    }
    const QList<int> roles{ Qt::ForegroundRole };
    const QModelIndex rootIdx = indexOfDirNode(m_root.get());
    emit dataChanged(rootIdx, rootIdx, roles);
    for (DirNode *dir : std::as_const(m_loadedDirs)) {
        if (dir && !dir->entries.empty()) {
            const int last = static_cast<int>(dir->entries.size()) - 1;
            emit dataChanged(createIndex(0, 0, &dir->anchor),
                             createIndex(last, 0, &dir->anchor),
                             roles);
        }
    }
}

void FolderAsWorkspaceFsModel::notifyPathsChanged(const QSet<QString> &cleanPaths)
{
    if (cleanPaths.isEmpty() || !m_root || m_loadedDirs.isEmpty()) {
        return;
    }
    const QList<int> roles{ Qt::ForegroundRole };

    constexpr int kSmallDeltaLimit = 64;
    if (cleanPaths.size() <= kSmallDeltaLimit) {
        bool rootDirty = false;
        QHash<DirNode *, std::pair<int, int>> spans;
        QString parentPath;
        QString leafName;
        for (const QString &p : cleanPaths) {
            if (makePathKey(p) == m_root->pathKey) {
                rootDirty = true;
                continue;
            }
            if (!splitParentAndName(p, parentPath, leafName)) {
                continue;
            }
            DirNode *parentDir = m_loadedDirs.value(makePathKey(parentPath), nullptr);
            if (!parentDir || !parentDir->listed || parentDir->entries.empty()) {
                continue;
            }
            const int row = findChildRow(parentDir, leafName);
            if (row < 0) {
                continue;
            }
            auto it = spans.find(parentDir);
            if (it == spans.end()) {
                spans.insert(parentDir, {row, row});
            } else {
                if (row < it->first) it->first = row;
                if (row > it->second) it->second = row;
            }
        }
        if (rootDirty) {
            const QModelIndex rIdx = indexOfDirNode(m_root.get());
            emit dataChanged(rIdx, rIdx, roles);
        }
        for (auto it = spans.constBegin(); it != spans.constEnd(); ++it) {
            DirNode *dir = it.key();
            emit dataChanged(createIndex(it->first, 0, &dir->anchor),
                             createIndex(it->second, 0, &dir->anchor),
                             roles);
        }
        return;
    }

    // When the dirty delta vastly exceeds the number of loaded directories,
    // notifying each loaded dir directly is O(loadedDirs) (~0.05 ms) and avoids
    // hashing thousands of unloaded paths; QTreeView with uniformRowHeights only
    // repaints the visible viewport rows.
    if (cleanPaths.size() > m_loadedDirs.size() * 8) {
        notifyAllLoadedDirsForeground();
        return;
    }

    bool rootDirty = false;
    QSet<DirNode *> touchedDirs;
    QString lastParent;
    DirNode *lastParentDir = nullptr;
    for (const QString &p : cleanPaths) {
        const int slash = p.lastIndexOf(QLatin1Char('/'));
        if (slash < 0 || slash == p.size() - 1) {
            continue;
        }
        const QString parentPath = (slash == 0)
                                       ? QStringLiteral("/")
                                       : ((slash == 2 && p.size() > 2 && p[1] == QLatin1Char(':'))
                                              ? p.left(3)
                                              : p.left(slash));
        if (parentPath != lastParent) {
            lastParent = parentPath;
            lastParentDir = m_loadedDirs.value(makePathKey(parentPath), nullptr);
        }
        if (lastParentDir && lastParentDir->listed && !lastParentDir->entries.empty()) {
            touchedDirs.insert(lastParentDir);
        } else if (makePathKey(p) == m_root->pathKey) {
            rootDirty = true;
        }
    }
    if (rootDirty) {
        const QModelIndex rIdx = indexOfDirNode(m_root.get());
        emit dataChanged(rIdx, rIdx, roles);
    }
    for (DirNode *dir : touchedDirs) {
        const int last = static_cast<int>(dir->entries.size()) - 1;
        emit dataChanged(createIndex(0, 0, &dir->anchor),
                         createIndex(last, 0, &dir->anchor),
                         roles);
    }
}

