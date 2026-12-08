/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 *  Copyright (C) 2020-2026 Rosalie Wanders <rosalie@mailbox.org>
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License version 3.
 *  You should have received a copy of the GNU General Public License
 *  along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#include "GameModsServer.hpp"

#include <RMG-Core/GameMods.hpp>

using namespace Utilities;

// (the core calls on the emulation thread: what it asks for is done on the GUI thread)
static GameModsServer* l_Instance = nullptr;

GameModsServer::GameModsServer(QObject* parent) : QObject(parent)
{
    this->retry.setSingleShot(true);
    this->retry.setInterval(5000);
    connect(&this->retry, &QTimer::timeout, this, [this]() {
        if (this->wanted)
        {
            this->socket.open(this->url);
        }
    });
    connect(&this->socket, &QWebSocket::connected, this, [this]() {
        CoreGameModsServerStatus(this->generation, true, {});
    });
    // (a connection that closes or fails is tried again; some failures, like an address it can't use, are only an
    // error, with no change of state)
    auto failed = [this]() {
        if (this->socket.state() != QAbstractSocket::UnconnectedState || !this->wanted || this->retry.isActive())
        {
            return;
        }
        QString why = this->socket.closeReason();
        if (why.isEmpty())
        {
            why = this->socket.errorString();
        }
        CoreGameModsServerStatus(this->generation, false, why.toStdString());
        this->retry.start();
    };
    connect(&this->socket, &QWebSocket::stateChanged, this, failed);
#if QT_VERSION >= QT_VERSION_CHECK(6, 5, 0)
    connect(&this->socket, &QWebSocket::errorOccurred, this, failed);
#else // (Qt 6.4, as Ubuntu 24.04 has: the signal's earlier name)
    connect(&this->socket, qOverload<QAbstractSocket::SocketError>(&QWebSocket::error), this, failed);
#endif
    connect(&this->socket, &QWebSocket::textMessageReceived, this, [this](const QString& text) {
        if (this->wanted)
        {
            CoreGameModsServerReceived(this->generation, text.toStdString());
        }
    });

    l_Instance = this;
    CoreGameModsServer server;
    server.connect = [](const std::string& url, int generation) {
        QString text = QString::fromStdString(url);
        QMetaObject::invokeMethod(l_Instance, [text, generation]() { l_Instance->connectTo(text, generation); },
                                  Qt::QueuedConnection);
    };
    server.disconnect = []() {
        QMetaObject::invokeMethod(l_Instance, []() { l_Instance->disconnectFrom(); }, Qt::QueuedConnection);
    };
    server.send = [](const std::string& text) {
        QString message = QString::fromStdString(text);
        QMetaObject::invokeMethod(l_Instance, [message]() { l_Instance->send(message); }, Qt::QueuedConnection);
    };
    CoreSetGameModsServer(server);
}

GameModsServer::~GameModsServer()
{
    CoreSetGameModsServer({});
    l_Instance = nullptr;
    this->wanted = false;
    this->socket.abort();
}

void GameModsServer::connectTo(const QString& url, int generation)
{
    this->wanted = false;
    this->retry.stop();
    this->socket.abort();
    this->wanted     = true;
    this->generation = generation;
    // (a site's address, as the site shows it: its WebSocket is at the same address, wss:// for https://, ws:// for
    // http://, and wss:// without one)
    this->url = QUrl(url.contains("://") ? url : "wss://" + url);
    if (this->url.scheme() == "https")
    {
        this->url.setScheme("wss");
    }
    else if (this->url.scheme() == "http")
    {
        this->url.setScheme("ws");
    }
    this->socket.open(this->url);
}

void GameModsServer::disconnectFrom(void)
{
    this->wanted = false;
    this->retry.stop();
    this->socket.close();
}

void GameModsServer::send(const QString& text)
{
    if (this->wanted && this->socket.state() == QAbstractSocket::ConnectedState)
    {
        this->socket.sendTextMessage(text);
    }
}
