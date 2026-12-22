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

#ifndef USER_ENVIRONMENT_H
#define USER_ENVIRONMENT_H

#include <QProcessEnvironment>

// The environment new child processes should start from. A Windows process
// keeps the variables it was started with, so a PATH or key the user changes
// in System Properties (or with setx) reaches nothing NotepadAI starts until
// NotepadAI itself restarts. current() adds what changed since startup. Other
// systems have no such per-user store: current() is this process's environment.
namespace UserEnvironment {

// Reads the user's variables on a worker thread: what current() compares
// with. Call once at startup.
void captureBaseline();

// This process's environment plus the user's changes since captureBaseline().
// Reads the variables again on each call (1-5 ms); any thread.
QProcessEnvironment current();

// Pure rules behind current(). `baseline` and `now` are the user's variables
// at startup and now. A variable added or changed since wins over the
// process's; one removed goes when the process still has the startup value;
// everything else the process has (what a launching shell added) stays. PATH
// is merged by entry, so entries only the process has survive.
QProcessEnvironment merged(const QProcessEnvironment &process, const QProcessEnvironment &baseline,
                           const QProcessEnvironment &now);

} // namespace UserEnvironment

#endif // USER_ENVIRONMENT_H
