/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 *  Copyright (C) 2020-2026 Rosalie Wanders <rosalie@mailbox.org>
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License version 3.
 *  You should have received a copy of the GNU General Public License
 *  along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#ifndef GAMEMODSSERVER_HPP
#define GAMEMODSSERVER_HPP

#include <QObject>
#include <QString>
#include <QTimer>
#include <QUrl>
#include <QWebSocket>

namespace Utilities
{
// The connection to a game's server for its Game Mods (see CoreGameModsServer in RMG-Core's GameMods.hpp): a
// WebSocket on the GUI thread, opened again 5 seconds after it closes or fails, for as long as the core wants it
class GameModsServer : public QObject
{
    Q_OBJECT

  public:
    explicit GameModsServer(QObject* parent);
    ~GameModsServer();

  private:
    QWebSocket socket;
    QTimer retry;
    QUrl url;
    int generation = 0;
    bool wanted = false;

    void connectTo(const QString& url, int generation);
    void disconnectFrom(void);
    void send(const QString& text);
};
} // namespace Utilities

#endif // GAMEMODSSERVER_HPP
