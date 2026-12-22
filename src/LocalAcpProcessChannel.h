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

#ifndef LOCAL_ACP_PROCESS_CHANNEL_H
#define LOCAL_ACP_PROCESS_CHANNEL_H

#include <QByteArray>
#include <QProcessEnvironment>
#include <QString>
#include <QStringList>

#include "AcpProtocol.h"
#include "IAcpProcessChannel.h"

class QProcess;

// Local IAcpProcessChannel — a thin wrapper around the exact QProcess usage
// AcpConnection had before the D8 refactor. Behavior-IDENTICAL to the prior code:
// same QProcessEnvironment, same program/arguments (or nativeArgumentsLine on
// Windows), same CREATE_NEW_PROCESS_GROUP modifier, same kill-on-destroy. The
// only change is that AcpConnection now reaches the process through this object
// instead of owning the QProcess directly — so a local agent session is
// byte-for-byte unchanged. shutdown() hands the process to a reaper owned by
// the application, which outlives the channel until the process exits.
class LocalAcpProcessChannel : public IAcpProcessChannel
{
    Q_OBJECT

public:
    // Takes the already-resolved spawn descriptor + environment + cwd that
    // AcpConnection computed (so all spawn logging stays in AcpConnection,
    // unchanged). On Windows, argv.nativeArgumentsLine (when non-empty) is
    // applied via setNativeArguments, mirroring the prior inline code.
    LocalAcpProcessChannel(AcpProtocol::SpawnArgv argv,
                           const QProcessEnvironment &env,
                           QString workingDirectory,
                           QObject *parent = nullptr);
    ~LocalAcpProcessChannel() override;

    void start() override;
    void write(const QByteArray &bytes) override;
    void kill() override;
    void shutdown() override;
    void closeInput() override;
    bool isRunning() const override;

    // How long a process whose stdin closed may take to exit before it is
    // killed (agy acp 1.5.28 exits ~1.1 s after EOF).
    static constexpr int kShutdownGraceMs = 3000;
    // At application exit the agents still exiting share this much waiting,
    // then are killed.
    static constexpr int kExitWaitMs = 1500;

private:
    QProcess *m_process = nullptr;
    AcpProtocol::SpawnArgv m_argv;
    QProcessEnvironment m_env;
    QString m_workingDirectory;
};

#endif // LOCAL_ACP_PROCESS_CHANNEL_H
