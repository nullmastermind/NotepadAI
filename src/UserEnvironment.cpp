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

#include "UserEnvironment.h"

#include <QDir>
#include <QStringList>

#ifdef Q_OS_WIN
#include <future>

#include <windows.h>

#include <userenv.h>

#pragma comment(lib, "userenv.lib")
#pragma comment(lib, "advapi32.lib")
#endif

namespace UserEnvironment {

namespace {

const QString &pathName()
{
    static const QString name = QStringLiteral("PATH");
    return name;
}

QStringList pathEntries(const QString &path)
{
    return path.split(QDir::listSeparator(), Qt::SkipEmptyParts);
}

bool hasEntry(const QStringList &entries, const QString &entry)
{
    return entries.contains(entry, Qt::CaseInsensitive);
}

QString mergedPath(const QString &process, const QString &baseline, const QString &now)
{
    if (process.compare(baseline, Qt::CaseInsensitive) == 0)
        return now; // started from the desktop: the new order counts too
    const QStringList before = pathEntries(baseline);
    const QStringList after = pathEntries(now);
    QStringList out;
    for (const QString &entry : pathEntries(process)) {
        if (!hasEntry(before, entry) || hasEntry(after, entry))
            out.append(entry);
    }
    for (const QString &entry : after) {
        if (!hasEntry(before, entry) && !hasEntry(out, entry))
            out.append(entry);
    }
    return out.join(QDir::listSeparator());
}

#ifdef Q_OS_WIN
// The variables a program started from the desktop would get now. Empty when
// Windows refuses.
QProcessEnvironment readUserVariables()
{
    QProcessEnvironment env;
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_DUPLICATE, &token))
        return env;
    void *block = nullptr;
    if (CreateEnvironmentBlock(&block, token, FALSE)) {
        // NAME=value strings, each null-terminated, ended by an empty one. A
        // name may start with '=' (per-drive folders): those are not variables.
        for (const wchar_t *p = static_cast<const wchar_t *>(block); *p != L'\0';) {
            const QString line = QString::fromWCharArray(p);
            p += line.size() + 1;
            const qsizetype eq = line.indexOf(QLatin1Char('='));
            if (eq > 0)
                env.insert(line.left(eq), line.mid(eq + 1));
        }
        DestroyEnvironmentBlock(block);
    }
    CloseHandle(token);
    return env;
}

std::shared_future<QProcessEnvironment> &baselineFuture()
{
    static std::shared_future<QProcessEnvironment> future =
        std::async(std::launch::async, &readUserVariables).share();
    return future;
}
#endif

} // namespace

QProcessEnvironment merged(const QProcessEnvironment &process, const QProcessEnvironment &baseline,
                           const QProcessEnvironment &now)
{
    // A failed read must not look like the user removed everything.
    if (now.isEmpty() || baseline.isEmpty())
        return process;
    QProcessEnvironment out = process;
    const QStringList nowNames = now.keys();
    for (const QString &name : nowNames) {
        const QString value = now.value(name);
        if (baseline.contains(name) && baseline.value(name) == value)
            continue;
        if (name.compare(pathName(), Qt::CaseInsensitive) == 0)
            out.insert(name, mergedPath(process.value(name), baseline.value(name), value));
        else
            out.insert(name, value);
    }
    const QStringList baselineNames = baseline.keys();
    for (const QString &name : baselineNames) {
        if (!now.contains(name) && process.value(name) == baseline.value(name))
            out.remove(name);
    }
    return out;
}

void captureBaseline()
{
#ifdef Q_OS_WIN
    baselineFuture();
#endif
}

QProcessEnvironment current()
{
    const QProcessEnvironment process = QProcessEnvironment::systemEnvironment();
#ifdef Q_OS_WIN
    const QProcessEnvironment baseline = baselineFuture().get();
    return merged(process, baseline, readUserVariables());
#else
    return process;
#endif
}

} // namespace UserEnvironment
