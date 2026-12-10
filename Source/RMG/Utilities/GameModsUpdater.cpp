/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 *  Copyright (C) 2020-2026 Rosalie Wanders <rosalie@mailbox.org>
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License version 3.
 *  You should have received a copy of the GNU General Public License
 *  along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#include "GameModsUpdater.hpp"
#include "QtMessageBox.hpp"

#include <RMG-Core/GameMods.hpp>
#include <RMG-Core/Settings.hpp>
#include <RMG-GameMods/Updates.hpp>

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMessageBox>
#include <QNetworkReply>
#include <QProgressDialog>

using namespace Utilities;

namespace
{
const char* const RELEASE_URL = "https://api.github.com/repos/CoderTimZ/N64-Game-Mods/releases/latest";
const char* const ZIP_NAME    = "N64-Game-Mods.zip";
} // namespace

GameModsUpdater::GameModsUpdater(QWidget* parent) : QObject(parent), parent(parent)
{
    this->network.setTransferTimeout(15000);
}

void GameModsUpdater::Check(bool silent, bool force)
{
    // (not on its own while N64GameMods has a build of the mods' repository rather than a release, as when the mods are
    // worked on: an update would replace it)
    if (this->busy)
    {
        return;
    }
    if (!force)
    {
        const std::string installed = CoreGetN64GameModsVersion();
        if (!CoreSettingsGetBoolValue(SettingsID::GUI_CheckForGameModsUpdates) ||
            (!installed.empty() && GameMods::ReleaseNumber(installed) < 0))
        {
            return;
        }
    }

    // (at most hourly, unless forced)
    const QString format = "dd-MM-yyyy_hh:mm";
    QDateTime last = QDateTime::fromString(
        QString::fromStdString(CoreSettingsGetStringValue(SettingsID::GUI_LastGameModsUpdateCheck)), format);
    QDateTime now = QDateTime::currentDateTime();
    if (!force && last.isValid() && last.addSecs(3600) > now)
    {
        return;
    }
    CoreSettingsSetValue(SettingsID::GUI_LastGameModsUpdateCheck, now.toString(format).toStdString());

    this->busy = true;
    QNetworkReply* reply = this->network.get(QNetworkRequest(QUrl(RELEASE_URL)));
    connect(reply, &QNetworkReply::finished, this, [this, reply, silent]() { this->released(reply, silent); });
}

void GameModsUpdater::released(QNetworkReply* reply, bool silent)
{
    reply->deleteLater();
    if (reply->error())
    {
        this->busy = false;
        if (!silent)
        {
            QtMessageBox::Error(this->parent, "Couldn't check for Game Mods updates", reply->errorString());
        }
        return;
    }

    const QByteArray json = reply->readAll();
    std::string tag, url;
    if (!GameMods::ReadRelease(json.toStdString(), ZIP_NAME, tag, url) || GameMods::ReleaseNumber(tag) < 0)
    {
        this->busy = false;
        if (!silent)
        {
            QtMessageBox::Error(this->parent, "Couldn't check for Game Mods updates",
                                "The latest release of the Game Mods has no " + QString(ZIP_NAME) + ".");
        }
        return;
    }

    const std::string installed = CoreGetN64GameModsVersion();
    const QString version = QString::fromStdString(tag);
    // (the release's title is its full version, e.g. "r12 • 2026-12-08 • 6a9f19df")
    QString fullVersion = QJsonDocument::fromJson(json).object().value("name").toString();
    if (fullVersion.isEmpty())
    {
        fullVersion = version;
    }
    if (GameMods::ReleaseNumber(tag) <= GameMods::ReleaseNumber(installed))
    {
        this->busy = false;
        if (!silent)
        {
            QtMessageBox::Info(this->parent, "The Game Mods are up to date (" + fullVersion + ")");
        }
        return;
    }

    const QString have = installed.empty() ? "You have none downloaded yet."
                                           : "You have " + QString::fromStdString(installed) + ".";
    if (QMessageBox::question(this->parent, "Game Mods update",
                              "The Game Mods " + fullVersion + " are out. " + have + "\n\nInstall them?") !=
        QMessageBox::Yes)
    {
        this->busy = false;
        return;
    }
    this->download(version, QString::fromStdString(url));
}

void GameModsUpdater::download(const QString& version, const QString& url)
{
    QNetworkRequest request((QUrl(url)));
    request.setTransferTimeout(60000);
    QNetworkReply* reply = this->network.get(request);

    QProgressDialog* progress = new QProgressDialog("Downloading the Game Mods " + version + "...", "Cancel", 0, 0,
                                                    this->parent);
    progress->setWindowTitle("Game Mods update");
    progress->setMinimumDuration(500);
    progress->setAttribute(Qt::WA_DeleteOnClose);
    connect(reply, &QNetworkReply::downloadProgress, progress, [progress](qint64 received, qint64 total) {
        if (total > 0)
        {
            progress->setMaximum(static_cast<int>(total / 1024));
            progress->setValue(static_cast<int>(received / 1024));
        }
    });
    connect(progress, &QProgressDialog::canceled, reply, &QNetworkReply::abort);
    connect(reply, &QNetworkReply::finished, this, [this, reply, progress, version]() {
        progress->close();
        this->downloaded(reply, version);
    });
}

void GameModsUpdater::downloaded(QNetworkReply* reply, const QString& version)
{
    reply->deleteLater();
    this->busy = false;
    if (reply->error() == QNetworkReply::OperationCanceledError)
    {
        return;
    }
    if (reply->error())
    {
        QtMessageBox::Error(this->parent, "Couldn't download the Game Mods " + version, reply->errorString());
        return;
    }

    const QString zip = QDir::temp().filePath("RMG-" + QString(ZIP_NAME));
    QFile file(zip);
    if (!file.open(QIODevice::WriteOnly) || file.write(reply->readAll()) < 0)
    {
        QtMessageBox::Error(this->parent, "Couldn't download the Game Mods " + version, file.errorString());
        return;
    }
    file.close();

    std::string installed, error;
    const bool ok = CoreInstallGameModsZip(zip.toStdU32String(), installed, error);
    QFile::remove(zip);
    if (!ok)
    {
        // (the API: the release needs a newer RMG)
        QtMessageBox::Error(this->parent, "Couldn't install the Game Mods " + version,
                            QString::fromStdString(error) + ". Your Game Mods stay as they were.");
        return;
    }
    QtMessageBox::Info(this->parent, "The Game Mods " + QString::fromStdString(installed) + " are installed",
                       "They apply from the next game on.");
}
