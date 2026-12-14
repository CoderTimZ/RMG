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

#include <QByteArray>
#include <QMap>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QUrl>
#include <QWebSocket>

namespace Utilities
{
// One connection to a game's server: a WebSocket on the GUI thread, opened again 5 seconds after it closes or fails,
// until it's closed. What the scripts send while it isn't connected waits, and goes in order once it is: a server can
// restart while the game plays on, and loses nothing
class GameModsServerConnection : public QObject
{
  public:
    GameModsServerConnection(QObject* parent, const QString& url, int generation);
    ~GameModsServerConnection();

    void send(const QString& text);
    // a screenshot for the server (see CoreGameModsServer::sendScreenshot): rgb is the frame as the core read it
    void sendScreenshot(const QString& text, int maxWidth, int width, int height, const QByteArray& rgb);

  private:
    QWebSocket socket;
    QTimer retry;
    QStringList waiting;      // (sent while not connected, oldest first)
    qsizetype waitingSize = 0; // (their characters)
    bool overflowed = false;  // (more came than may wait: the rest was dropped, and the log says so once)
    QUrl url;
    int generation;
};

// The connections to a game's servers for its Game Mods (see CoreGameModsServer in RMG-Core's GameMods.hpp), each by
// its generation
class GameModsServer : public QObject
{
    Q_OBJECT

  public:
    explicit GameModsServer(QObject* parent);
    ~GameModsServer();

  private:
    QMap<int, GameModsServerConnection*> connections;

    void connectTo(const QString& url, int generation);
    void disconnectFrom(int generation);
    GameModsServerConnection* connection(int generation) const;
};
} // namespace Utilities

#endif // GAMEMODSSERVER_HPP
