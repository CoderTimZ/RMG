/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 *  Copyright (C) 2020-2026 Rosalie Wanders <rosalie@mailbox.org>
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License version 3.
 *  You should have received a copy of the GNU General Public License
 *  along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#include "LogFile.hpp"

#include <RMG-Core/Directories.hpp>

#include <QDateTime>
#include <QDir>
#include <QMutex>

#include <cstdio>
#include <cstdlib>
#include <filesystem>

//
// Local Variables
//

// how many log files to keep, this run's included
static constexpr int l_KeepFiles = 10;

static QMutex    l_Mutex;
static std::FILE* l_File = nullptr;

//
// Local Functions
//

static std::filesystem::path get_log_directory(void)
{
#ifdef PORTABLE_INSTALL
    // next to Save and Screenshots
    if (CoreGetPortableDirectoryMode())
    {
        return std::filesystem::path("Log");
    }
#endif // PORTABLE_INSTALL
    return CoreGetUserDataDirectory() / "Log";
}

//
// Exported Functions
//

bool LogFileOpen(void)
{
    QMutexLocker lock(&l_Mutex);
    if (l_File != nullptr)
    {
        return true;
    }

    std::filesystem::path directory = get_log_directory();
    std::error_code errorCode;
    std::filesystem::create_directories(directory, errorCode);
    QDir dir(QString::fromStdWString(directory.wstring()));
    if (!dir.exists())
    {
        return false;
    }

    // keep the newest ones (the names sort by date and time)
    QStringList old = dir.entryList({"RMG-*.log"}, QDir::Files, QDir::Name);
    for (int i = 0; i + l_KeepFiles - 1 < old.size(); i++)
    {
        dir.remove(old[i]);
    }

    QString name = "RMG-" + QDateTime::currentDateTime().toString("yyyy-MM-dd_HH-mm-ss") + ".log";
    std::filesystem::path path = directory / name.toStdWString();
#ifdef _WIN32
    l_File = _wfopen(path.wstring().c_str(), L"w");
#else
    l_File = std::fopen(path.string().c_str(), "w");
#endif // _WIN32
    return l_File != nullptr;
}

void LogFileWrite(const QString& line)
{
    QMutexLocker lock(&l_Mutex);
    if (l_File == nullptr)
    {
        return;
    }

    // the local date and time to the millisecond, with the offset from UTC
    // (2026-11-28 14:03:07.412-08:00), so two players' logs line up
    QDateTime now = QDateTime::currentDateTime();
    int offset = now.offsetFromUtc() / 60;
    QString zone = QString("%1%2:%3")
                       .arg(offset < 0 ? '-' : '+')
                       .arg(std::abs(offset) / 60, 2, 10, QChar('0'))
                       .arg(std::abs(offset) % 60, 2, 10, QChar('0'));
    QByteArray text = (now.toString("yyyy-MM-dd HH:mm:ss.zzz") + zone + " " + line + "\n").toUtf8();
    std::fwrite(text.constData(), 1, static_cast<size_t>(text.size()), l_File);
    // right away, so a crash doesn't lose the last lines
    std::fflush(l_File);
}

QString LogFileDirectory(void)
{
    return QDir(QString::fromStdWString(get_log_directory().wstring())).absolutePath();
}

void LogFileClose(void)
{
    QMutexLocker lock(&l_Mutex);
    if (l_File != nullptr)
    {
        std::fclose(l_File);
        l_File = nullptr;
    }
}
