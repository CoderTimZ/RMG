/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 *  Copyright (C) 2020-2026 Rosalie Wanders <rosalie@mailbox.org>
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License version 3.
 *  You should have received a copy of the GNU General Public License
 *  along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#ifndef GAMEMODSUPDATER_HPP
#define GAMEMODSUPDATER_HPP

#include <QNetworkAccessManager>
#include <QObject>
#include <QWidget>

namespace Utilities
{
// Updates the Game Mods release in N64GameMods (RMG-Core's CoreGetN64GameModsDirectory) from the latest release of the mods'
// repository, CoderTimZ/N64-Game-Mods (its N64-Game-Mods.zip), asking first. Apart from RMG's own updater: RMG ships no
// mods, so every build has this one.
class GameModsUpdater : public QObject
{
    Q_OBJECT

  public:
    explicit GameModsUpdater(QWidget* parent);

    // silent: says nothing unless there's an update (as at startup); force: whatever the setting, and however
    // recently it checked (at most hourly otherwise)
    bool IsBusy() const { return this->busy; }
    void Check(bool silent, bool force);

  private:
    QWidget* parent;
    QNetworkAccessManager network;
    bool busy = false;

    void released(QNetworkReply* reply, bool silent);
    void download(const QString& version, const QString& url);
    void downloaded(QNetworkReply* reply, const QString& version);
};
} // namespace Utilities

#endif // GAMEMODSUPDATER_HPP
