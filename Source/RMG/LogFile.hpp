/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 *  Copyright (C) 2020-2026 Rosalie Wanders <rosalie@mailbox.org>
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License version 3.
 *  You should have received a copy of the GNU General Public License
 *  along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#ifndef RMG_LOGFILE_HPP
#define RMG_LOGFILE_HPP

#include <QString>

// A log file for each run of RMG (Log/RMG-<date>_<time>.log), so the log is
// still there after RMG closes: the core's and plugins' messages and the
// netplay session's, each with the local time to the millisecond (to line it
// up with a recording). Only the newest few files are kept.

// Opens this run's file (once the directories exist); false if it can't
bool LogFileOpen(void);

// Writes one line, with the time in front; from any thread
void LogFileWrite(const QString& line);

// The folder the log files are in (the netplay's desync state dumps go there too)
QString LogFileDirectory(void);

void LogFileClose(void);

#endif // RMG_LOGFILE_HPP
