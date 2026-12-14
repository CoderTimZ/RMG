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

#include <RMG-Core/Callback.hpp>
#include <RMG-Core/GameMods.hpp>

#include <QBuffer>
#include <QImage>
#include <QJsonDocument>
#include <QJsonObject>

using namespace Utilities;

// (the core calls on the emulation thread, or the video plugin's: what it asks for is done on the GUI thread)
static GameModsServer* l_Instance = nullptr;

// (the most text that waits for a connection: a server away for minutes, at a log's pace; more is dropped)
static constexpr qsizetype MaxWaiting = 64 * 1024 * 1024;

GameModsServerConnection::GameModsServerConnection(QObject* parent, const QString& address, int generation)
    : QObject(parent), generation(generation)
{
    this->retry.setSingleShot(true);
    this->retry.setInterval(5000);
    connect(&this->retry, &QTimer::timeout, this, [this]() { this->socket.open(this->url); });
    connect(&this->socket, &QWebSocket::connected, this, [this]() {
        // (what waited goes first, in order, before anything the scripts send once they hear it's connected)
        for (const QString& text : this->waiting)
        {
            this->socket.sendTextMessage(text);
        }
        this->waiting.clear();
        this->waitingSize = 0;
        this->overflowed  = false;
        CoreGameModsServerStatus(this->generation, true, {});
    });
    // (a connection that closes or fails is tried again; some failures, like an address it can't use, are only an
    // error, with no change of state)
    auto failed = [this]() {
        if (this->socket.state() != QAbstractSocket::UnconnectedState || this->retry.isActive())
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
        CoreGameModsServerReceived(this->generation, text.toStdString());
    });

    // (a site's address, as the site shows it: its WebSocket is at the same address, wss:// for https://, ws:// for
    // http://, and wss:// without one)
    this->url = QUrl(address.contains("://") ? address : "wss://" + address);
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

GameModsServerConnection::~GameModsServerConnection()
{
    this->retry.stop();
    // (no more of its signals: it's going)
    this->socket.disconnect(this);
    this->socket.close();
}

void GameModsServerConnection::send(const QString& text)
{
    if (this->socket.state() == QAbstractSocket::ConnectedState)
    {
        this->socket.sendTextMessage(text);
        return;
    }
    if (this->waitingSize + text.size() > MaxWaiting)
    {
        if (!this->overflowed)
        {
            this->overflowed = true;
            CoreAddCallbackMessage(CoreDebugMessageType::Warning,
                                   "Game Mods: a server has been away too long: what the scripts send it is dropped until it's back");
        }
        return;
    }
    this->waiting.append(text);
    this->waitingSize += text.size();
}

GameModsServer::GameModsServer(QObject* parent) : QObject(parent)
{
    l_Instance = this;
    CoreGameModsServer server;
    server.connect = [](const std::string& url, int generation) {
        QString text = QString::fromStdString(url);
        QMetaObject::invokeMethod(l_Instance, [text, generation]() { l_Instance->connectTo(text, generation); },
                                  Qt::QueuedConnection);
    };
    server.disconnect = [](int generation) {
        QMetaObject::invokeMethod(l_Instance, [generation]() { l_Instance->disconnectFrom(generation); },
                                  Qt::QueuedConnection);
    };
    server.send = [](int generation, const std::string& text) {
        QString message = QString::fromStdString(text);
        QMetaObject::invokeMethod(
            l_Instance,
            [generation, message]() {
                if (GameModsServerConnection* c = l_Instance->connection(generation))
                {
                    c->send(message);
                }
            },
            Qt::QueuedConnection);
    };
    // (on the video plugin's render thread: the frame is copied, and encoded on the GUI thread)
    server.sendScreenshot = [](int generation, const std::string& text, int maxWidth, int width, int height,
                               const std::string& rgb) {
        QString caption = QString::fromStdString(text);
        QByteArray pixels(rgb.data(), static_cast<qsizetype>(rgb.size()));
        QMetaObject::invokeMethod(
            l_Instance,
            [generation, caption, maxWidth, width, height, pixels]() {
                if (GameModsServerConnection* c = l_Instance->connection(generation))
                {
                    c->sendScreenshot(caption, maxWidth, width, height, pixels);
                }
            },
            Qt::QueuedConnection);
    };
    CoreSetGameModsServer(server);
}

GameModsServer::~GameModsServer()
{
    CoreSetGameModsServer({});
    l_Instance = nullptr;
    qDeleteAll(this->connections);
    this->connections.clear();
}

void GameModsServer::connectTo(const QString& url, int generation)
{
    this->disconnectFrom(generation);
    this->connections.insert(generation, new GameModsServerConnection(this, url, generation));
}

void GameModsServer::disconnectFrom(int generation)
{
    if (GameModsServerConnection* c = this->connections.take(generation))
    {
        delete c;
    }
}

GameModsServerConnection* GameModsServer::connection(int generation) const
{
    return this->connections.value(generation, nullptr);
}

// one text message: {"screenshot": text, "width": w, "height": h, "png": base64}, the frame turned the right way up
// (the core reads it from the bottom row up) and made maxWidth wide (the height to match) if that's given
void GameModsServerConnection::sendScreenshot(const QString& text, int maxWidth, int width, int height, const QByteArray& rgb)
{
    if (this->socket.state() != QAbstractSocket::ConnectedState || width <= 0 || height <= 0 ||
        rgb.size() < static_cast<qsizetype>(width) * height * 3)
    {
        return;
    }
    const QImage drawn(reinterpret_cast<const uchar*>(rgb.constData()), width, height, width * 3,
                       QImage::Format_RGB888);
#if QT_VERSION >= QT_VERSION_CHECK(6, 9, 0)
    QImage image = drawn.flipped(Qt::Vertical);
#else // (Qt 6.4, as Ubuntu 24.04 has: flipped came later)
    QImage image = drawn.mirrored(false, true);
#endif
    if (maxWidth > 0 && maxWidth != width)
    {
        const int scaledHeight = qMax(1, qRound(static_cast<double>(height) * maxWidth / width));
        image = image.scaled(maxWidth, scaledHeight, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    }
    QByteArray png;
    QBuffer buffer(&png);
    buffer.open(QIODevice::WriteOnly);
    if (!image.save(&buffer, "PNG"))
    {
        return;
    }
    QJsonObject json;
    json["screenshot"] = text;
    json["width"]      = image.width();
    json["height"]     = image.height();
    json["png"]        = QString::fromLatin1(png.toBase64());
    this->socket.sendTextMessage(QString::fromUtf8(QJsonDocument(json).toJson(QJsonDocument::Compact)));
}
