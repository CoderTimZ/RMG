/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 *  Copyright (C) 2020-2026 Rosalie Wanders <rosalie@mailbox.org>
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License version 3.
 *  You should have received a copy of the GNU General Public License
 *  along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#include "NetplaySessionWindow.hpp"

#include "Utilities/QtMessageBox.hpp"
#include "UserInterface/Dialog/GameModsDialog.hpp"
#include "LogFile.hpp"

#include <RMG-Core/Archive.hpp>
#include <RMG-Core/CachedRomHeaderAndSettings.hpp>
#include <RMG-Core/Cheats.hpp>
#include <RMG-Core/Emulation.hpp>
#include <RMG-Core/File.hpp>
#include <RMG-Core/GameMods.hpp>
#include <RMG-Core/NetplayNew.hpp>
#include <RMG-Core/Plugins.hpp>
#include <RMG-Core/Rom.hpp>
#include <RMG-Core/Settings.hpp>
#include <RMG-Core/Version.hpp>
#include <RMG-Netplay-New/Packet.hpp>

#include <QAbstractItemView>
#include <QApplication>
#include <QCheckBox>
#include <QCloseEvent>
#include <QDateTime>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QHostAddress>
#include <QIcon>
#include <QMessageBox>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPointer>
#include <QRegularExpression>
#include <QSignalBlocker>
#include <QStandardItemModel>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>
#include <cstdio>

using namespace UserInterface::Dialog;
using namespace Utilities;

namespace
{
enum Column
{
    ColumnPlayer = 0,
    ColumnPort1,
    ColumnPort2,
    ColumnPort3,
    ColumnPort4,
    ColumnLag,
    ColumnPing,
    ColumnInputBy,
    ColumnStatus,
    ColumnCount
};

//
// Cheats travel as the host's enabled cheats, each with its chosen option
//

std::vector<CoreCheat> get_enabled_cheats(QString romFile)
{
    std::vector<CoreCheat> cheats;
    std::vector<CoreCheat> enabled;
    std::filesystem::path file = romFile.toStdU32String();

    if (!CoreGetCurrentCheats(file, cheats))
    {
        return enabled;
    }

    for (CoreCheat cheat : cheats)
    {
        if (!CoreIsCheatEnabled(file, cheat))
        {
            continue;
        }

        if (cheat.HasOptions)
        {
            CoreCheatOption option;
            if (!CoreGetCheatOption(file, cheat, option))
            {
                continue;
            }
            cheat.CheatOptions = {option};
        }
        else
        {
            cheat.CheatOptions.clear();
        }

        enabled.push_back(cheat);
    }

    return enabled;
}

std::vector<uint8_t> serialize_cheats(const std::vector<CoreCheat>& cheats)
{
    NetplayNew::PacketWriter writer;
    writer.U32(static_cast<uint32_t>(cheats.size()));
    for (const CoreCheat& cheat : cheats)
    {
        writer.String(cheat.Name).U8(cheat.HasOptions ? 1 : 0);
        writer.U32(static_cast<uint32_t>(cheat.CheatOptions.size()));
        for (const CoreCheatOption& option : cheat.CheatOptions)
        {
            writer.String(option.Name).U32(option.Value).U32(static_cast<uint32_t>(option.Size));
        }
        writer.U32(static_cast<uint32_t>(cheat.CheatCodes.size()));
        for (const CoreCheatCode& code : cheat.CheatCodes)
        {
            writer.U32(code.Address)
                .U32(static_cast<uint32_t>(code.Value))
                .U8(code.UseOptions ? 1 : 0)
                .U32(static_cast<uint32_t>(code.OptionIndex))
                .U32(static_cast<uint32_t>(code.OptionSize));
        }
    }
    return writer.Data();
}

bool deserialize_cheats(const std::vector<uint8_t>& data, std::vector<CoreCheat>& cheats)
{
    try
    {
        NetplayNew::PacketReader reader(data.data(), data.size());
        uint32_t count = reader.U32();
        for (uint32_t i = 0; i < count; i++)
        {
            CoreCheat cheat;
            cheat.Name       = reader.String();
            cheat.HasOptions = reader.U8() != 0;
            uint32_t options = reader.U32();
            for (uint32_t j = 0; j < options; j++)
            {
                CoreCheatOption option;
                option.Name  = reader.String();
                option.Value = reader.U32();
                option.Size  = static_cast<int32_t>(reader.U32());
                cheat.CheatOptions.push_back(option);
            }
            uint32_t codes = reader.U32();
            for (uint32_t j = 0; j < codes; j++)
            {
                CoreCheatCode code;
                code.Address     = reader.U32();
                code.Value       = static_cast<int32_t>(reader.U32());
                code.UseOptions  = reader.U8() != 0;
                code.OptionIndex = static_cast<int>(reader.U32());
                code.OptionSize  = static_cast<int>(reader.U32());
                cheat.CheatCodes.push_back(code);
            }
            cheats.push_back(cheat);
        }
        return true;
    }
    catch (const std::exception&)
    {
        return false;
    }
}

//
// The game goes to guests who don't have it as the core opens it: a zip's or
// 7z's ROM unpacked (like CoreOpenRom does)
//

bool read_game(QString romFile, std::vector<uint8_t>& data)
{
    std::filesystem::path file = romFile.toStdU32String();
    std::vector<char> buffer;
    const QString extension = QFileInfo(romFile).suffix().toLower();
    if (extension == "zip" || extension == "7z")
    {
        std::filesystem::path extractedFile;
        bool isDisk = false;
        if (!CoreReadArchiveFile(file, extractedFile, isDisk, buffer) || isDisk)
        {
            return false;
        }
    }
    else if (!CoreReadFile(file, buffer))
    {
        return false;
    }

    if (buffer.empty() || buffer.size() > NetplayNew::MaxGameBytes)
    {
        return false;
    }
    data.assign(buffer.begin(), buffer.end());
    return true;
}
} // namespace

NetplaySessionWindow::NetplaySessionWindow(QWidget* parent, const QMap<QString, CoreRomSettings>& roms)
    : QDialog(parent), roms(roms)
{
    this->setWindowTitle("Netplay Session");
    // (it has no parent to take the main window's icon from)
    this->setWindowIcon(QIcon(":Resource/RMG.png"));
    this->setWindowFlag(Qt::WindowMinimizeButtonHint, true);
    this->resize(760, 460);

    QPointer<NetplaySessionWindow> self(this);
    this->session = std::make_unique<NetplayNew::Session>([self](const NetplayNew::Event& event) {
        // session events arrive on the network and emulation threads
        QMetaObject::invokeMethod(self.data(), [self, event]() {
            if (self)
            {
                self->handleEvent(event);
            }
        }, Qt::QueuedConnection);
    });

    this->gameLabel = new QLabel(this);
    this->gameLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);

    this->addressLabel = new QLabel(this);
    this->addressLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
    this->addressLabel->setWordWrap(true);

    this->playerTable = new QTableWidget(0, ColumnCount, this);
    this->playerTable->setHorizontalHeaderLabels({"Player", "P1", "P2", "P3", "P4", "Lag", "Ping", "Input By", "Status"});
    this->playerTable->verticalHeader()->setVisible(false);
    this->playerTable->setSelectionMode(QAbstractItemView::NoSelection);
    auto* header = this->playerTable->horizontalHeader();
    header->setSectionResizeMode(QHeaderView::Interactive);
    this->playerTable->resizeColumnsToContents();
    const auto metrics = this->playerTable->fontMetrics();
    header->resizeSection(ColumnPlayer, metrics.horizontalAdvance("Player Name (host) (you)") + 24);
    header->resizeSection(ColumnInputBy, std::max(header->sectionSize(ColumnInputBy), metrics.horizontalAdvance("Player Name") + 24));
    header->resizeSection(ColumnPing, metrics.horizontalAdvance("999 ms") + 20);
    header->resizeSection(ColumnStatus, metrics.horizontalAdvance("Waiting for Players") + 24);
    this->playerTable->horizontalHeaderItem(ColumnLag)->setToolTip(
        "Current input delay in frames. Auto can use different delays in Rollback.");
    this->playerTable->horizontalHeaderItem(ColumnPing)->setToolTip("Round trip time to the host");
    this->playerTable->horizontalHeaderItem(ColumnInputBy)->setToolTip("Whose computer writes this player's input during the game");

    this->modeComboBox = new QComboBox(this);
    this->modeComboBox->setToolTip("Lockstep: everyone sends their own input, and one player lagging lags everyone.\n"
                                   "Rollback: like Lockstep, but other players' input is guessed instead of waited for, and the\n"
                                   "game goes back to correct a wrong guess, so there's less input delay.\n"
                                   "Authority: one player sends everyone's input; only players who lag fall behind.\n"
                                   "Golf: like Authority, but whoever starts playing becomes the authority.");
    this->lagLabel = new QLabel("&Lag:", this);
    this->lagSpinBox = new QSpinBox(this);
    this->lagLabel->setBuddy(this->lagSpinBox);
    this->lagSpinBox->setRange(-1, NetplayNew::MaxLag);
    this->lagSpinBox->setSpecialValueText("Auto");
    this->lagSpinBox->setValue(-1);
    this->lagSpinBox->setKeyboardTracking(false);
    this->lagSpinBox->setToolTip("Set the input delay in frames for everyone. Step down from 0 for Auto.");
    this->gameModsButton = new QPushButton("Game Mods...", this);
    this->gameModsButton->setToolTip("Everyone plays with the host's Game Mods and settings; the settings that are "
                                     "each player's own stay with each player");
    this->pauseButton = new QPushButton("Pause", this);
    this->pauseButton->setToolTip("Pauses the game for everyone");

    this->startReasonLabel = new QLabel(this);
    this->startReasonLabel->setWordWrap(true);

    this->startButton = new QPushButton("Start", this);
    this->leaveButton = new QPushButton("Leave", this);

    this->logList = new QListWidget(this);
    this->logList->setMaximumHeight(110);

    QHBoxLayout* buttons = new QHBoxLayout();
    buttons->addWidget(new QLabel("Mode:", this));
    buttons->addWidget(this->modeComboBox);
    buttons->addWidget(this->lagLabel);
    buttons->addWidget(this->lagSpinBox);
    buttons->addWidget(this->startReasonLabel, 1);
    buttons->addWidget(this->gameModsButton);
    buttons->addWidget(this->pauseButton);
    buttons->addWidget(this->startButton);
    buttons->addWidget(this->leaveButton);

    QVBoxLayout* layout = new QVBoxLayout(this);
    layout->addWidget(this->gameLabel);
    layout->addWidget(this->addressLabel);
    layout->addWidget(this->playerTable, 1);
    layout->addLayout(buttons);
    layout->addWidget(this->logList);

    connect(this->modeComboBox, &QComboBox::activated, this, &NetplaySessionWindow::on_modeComboBox_activated);
    connect(this->lagSpinBox, &QSpinBox::valueChanged, this, [this](int value) {
        this->session->SetLag(value < 0 ? std::nullopt : std::optional<uint8_t>(value));
    });
    connect(this->gameModsButton, &QPushButton::clicked, this, &NetplaySessionWindow::on_gameModsButton_clicked);
    connect(this->pauseButton, &QPushButton::clicked, this, &NetplaySessionWindow::on_pauseButton_clicked);
    connect(this->startButton, &QPushButton::clicked, this, &NetplaySessionWindow::on_startButton_clicked);
    connect(this->leaveButton, &QPushButton::clicked, this, &NetplaySessionWindow::on_leaveButton_clicked);

    connect(this->playerTable, &QTableWidget::itemChanged, this, [this](QTableWidgetItem* item) {
        if (this->updatingTable || item->column() < ColumnPort1 || item->column() > ColumnPort4)
        {
            return;
        }
        int row = item->row();
        uint8_t player = static_cast<uint8_t>(this->playerTable->item(row, ColumnPlayer)->data(Qt::UserRole).toUInt());
        uint8_t ports  = 0;
        for (int i = 0; i < 4; i++)
        {
            QTableWidgetItem* portItem = this->playerTable->item(row, ColumnPort1 + i);
            if (portItem != nullptr && portItem->checkState() == Qt::Checked)
            {
                ports |= static_cast<uint8_t>(1 << i);
            }
        }
        this->session->SetPorts(player, ports);
    });

    // pings change all the time
    QTimer* timer = new QTimer(this);
    connect(timer, &QTimer::timeout, this, &NetplaySessionWindow::refresh);
    timer->start(1000);
}

NetplaySessionWindow::~NetplaySessionWindow(void)
{
    // a lookup that's still running ends without calling back: the window is
    // half gone by the time QWidget deletes its children
    if (this->ipv4Reply != nullptr)
    {
        disconnect(this->ipv4Reply, nullptr, this, nullptr);
        this->ipv4Reply->abort();
    }

    // leaving joins the network thread, so no event arrives after this
    this->session->Leave();

    // the game the host sent goes too (no game runs by now), and its Game Mods
    if (!this->memoryRomFile.isEmpty())
    {
        CoreSetMemoryRom({}, {});
    }
    CoreSetNetplayGameMods({}, 0, false);
}

NetplayNew::LocalInfo NetplaySessionWindow::localInfo(QString nickname, QString romFile)
{
    if (romFile.isEmpty() || !this->roms.contains(romFile))
    {
        return this->localInfo(nickname, nullptr);
    }

    const CoreRomSettings romSettings = this->roms.value(romFile);
    return this->localInfo(nickname, &romSettings);
}

NetplayNew::LocalInfo NetplaySessionWindow::localInfo(QString nickname, const CoreRomSettings* romSettingsOrNull)
{
    NetplayNew::LocalInfo info;
    info.name            = nickname.toStdString();
    info.version         = CoreGetVersion();
    info.rspPlugin       = CoreSettingsGetStringValue(SettingsID::Core_RSP_Plugin);
    info.gfxPlugin       = CoreSettingsGetStringValue(SettingsID::Core_GFX_Plugin);

    // a game can override the plugins
    if (romSettingsOrNull != nullptr)
    {
        const CoreRomSettings& romSettings = *romSettingsOrNull;
        const std::string section = CoreGetRomSettingsSection(romSettings);
        auto override_with = [&](SettingsID id, std::string& plugin) {
            std::string value = CoreSettingsGetStringValue(id, section);
            if (!value.empty())
            {
                plugin = value;
            }
        };
        override_with(SettingsID::Game_RSP_Plugin, info.rspPlugin);
        override_with(SettingsID::Game_GFX_Plugin, info.gfxPlugin);
    }

    info.rollbackProblem = CoreGetNetplayNewRollbackProblem(info.rspPlugin, info.gfxPlugin);
    return info;
}

bool NetplaySessionWindow::Host(QString nickname, QString romFile, QString gameName, QString gameMD5, QString gameInternalName,
                                uint16_t port, bool mapPort, QString& error)
{
    std::string errorString;
    this->romFile = romFile;

    // (the core refuses them too; the guests find the same file by its MD5)
    CoreRomType type = CoreRomType::Cartridge;
    if (CoreGetCachedRomHeaderAndSettings(romFile.toStdU32String(), &type, nullptr, nullptr, nullptr) &&
        type == CoreRomType::Disk)
    {
        error = "64DD disks aren't supported in netplay";
        return false;
    }

    if (!this->session->Host(port, this->localInfo(nickname, romFile), gameName.toStdString(), gameMD5.toStdString(),
                             gameInternalName.toStdString(), errorString))
    {
        error = QString::fromStdString(errorString);
        return false;
    }

    // only the first of each kind, to keep the window short
    for (const NetplayNew::LocalAddress& address : NetplayNew::Transport::GetLocalAddresses())
    {
        QString& first = address.global ? this->ipv6Address : this->lanAddress;
        if (first.isEmpty())
        {
            first = QString::fromStdString(address.WithPort(port));
        }
    }
    this->addressLabel->setToolTip(
        QString("Players elsewhere join with the Internet address, or with the IPv6 one if they have IPv6 too\n"
                "(your router's firewall may need to allow UDP port %1 for IPv6).\n"
                "Players on your network join with the local one.").arg(port));
    this->lookUpPublicIPv4();

    if (mapPort)
    {
        this->session->MapPort();
    }

    this->log("Hosting " + gameName + " on UDP port " + QString::number(port));

    // players who don't have the game get it from this computer
    std::vector<uint8_t> game;
    if (read_game(romFile, game))
    {
        this->session->SetGameData(std::move(game));
    }
    else
    {
        this->log("Couldn't read the game, so players who don't have it can't get it from you");
    }

    // everyone plays with this computer's Game Mods for the game, if it has some
    this->sendGameMods();
    if (!this->session->ModsData().empty())
    {
        this->log("Everyone plays with your Game Mods for the game");
    }
    if (this->session->GetInfo().mode == NetplayNew::Mode::Golf)
    {
        this->log("This is a golf game, so the session starts in Golf mode");
    }
    this->refresh();
    return true;
}

bool NetplaySessionWindow::Join(QString nickname, QString address, uint16_t port, QString& error)
{
    std::string errorString;
    this->nickname = nickname;
    if (!this->session->Join(address.toStdString(), port, this->localInfo(nickname, QString()), errorString))
    {
        error = QString::fromStdString(errorString);
        return false;
    }

    this->addressLabel->setText("Host: " + (address.contains(':') ? "[" + address + "]" : address) + ":" + QString::number(port));
    this->log("Connecting to " + (address.contains(':') ? "[" + address + "]" : address) + ":" + QString::number(port) + "...");
    this->refresh();
    return true;
}

bool NetplaySessionWindow::HasEnded(void) const
{
    return this->ended;
}

#ifdef NETPLAY_NEW_TESTS
void NetplaySessionWindow::SetAutoStart(int players, int mode, int authority)
{
    this->autoStartPlayers   = players;
    this->autoStartMode      = mode;
    this->autoStartAuthority = authority;
}
#endif // NETPLAY_NEW_TESTS

void NetplaySessionWindow::OnGameStopped(void)
{
    CoreSetNetplayNewCallbacks(nullptr);
    this->session->GameStopped();
    this->refresh();
}

void NetplaySessionWindow::reject(void)
{
    this->close();
}

void NetplaySessionWindow::closeEvent(QCloseEvent* event)
{
    if (!this->ended)
    {
        NetplayNew::SessionInfo info = this->session->GetInfo();
        if (info.playing)
        {
            const NetplayNew::PlayerInfo* me = info.Find(info.myId);
            QString question = info.isHost ? "Leaving ends the game for everyone. Leave the session?"
                             : (me != nullptr && me->ports != 0)
                                 ? "The others keep playing, with your controller idle. Leave the session?"
                                 : "Stop watching and leave the session?";
            QMessageBox::StandardButton answer = QMessageBox::question(this, "Leave Netplay Session", question);
            if (answer != QMessageBox::Yes)
            {
                event->ignore();
                return;
            }
        }
        this->leave();
    }
    else
    {
        emit this->Left();
    }

    event->accept();
}

void NetplaySessionWindow::handleEvent(const NetplayNew::Event& event)
{
    QString text = QString::fromStdString(event.text);

    switch (event.type)
    {
    case NetplayNew::EventType::Connected:
        this->log("Connected to the host");
        break;

    case NetplayNew::EventType::StateChanged:
        break;

    case NetplayNew::EventType::GameStarting:
    {
        NetplayNew::SessionInfo info = this->session->GetInfo();
        QString file = info.isHost ? this->romFile : this->findRom(QString::fromStdString(info.gameMD5));
        if (file.isEmpty())
        {
            // (the game the host sent, see useReceivedGame)
            file = this->memoryRomFile;
        }

        std::vector<CoreCheat> cheats;
        if (file.isEmpty() || !deserialize_cheats(event.cheats, cheats))
        {
            this->log(file.isEmpty() ? "Couldn't find the game on this computer" : "Couldn't read the host's cheats");
            this->session->GameStopped();
            QApplication::alert(this);
            break;
        }

        // (a guest whose RMG is too old for the host's Game Mods can't play the host's game)
        std::string modsError;
        if (!info.isHost && !this->session->ModsData().empty() &&
            !CoreCheckGameModsPackage(this->session->ModsData(), modsError))
        {
            this->log("Can't play with the host's Game Mods: " + QString::fromStdString(modsError) +
                      (modsError.find("newer RMG") != std::string::npos ? ". Update RMG to play this session." : ""));
            this->session->GameStopped();
            QApplication::alert(this);
            break;
        }

        CoreSetNetplayCheats(cheats);
        // everyone runs the host's Game Mods, with the host's seed
        CoreSetNetplayGameMods(this->session->ModsData(), this->session->GameSeed(), info.isHost);
        // (next to the log file, which says where it saved one)
        this->session->SetStateDumpDirectory(LogFileDirectory().toStdString());
        if (!CoreSetNetplayNewCallbacks(this->session->GetCallbacks()))
        {
            this->log("Couldn't attach the session to the emulator");
            this->session->GameStopped();
            QApplication::alert(this);
            break;
        }

        this->log("Starting the game" + (cheats.empty() ? QString() : QString(" with %1 cheat(s)").arg(cheats.size())));
        emit this->PlayGame(file);
        break;
    }

    case NetplayNew::EventType::GameEnded:
        this->log("The game ended: " + text);
        emit this->ShowMessage("Netplay: " + text);
        // (only another player ends it this way: stopping the game here
        // doesn't send this event here)
        QApplication::alert(this);
        break;

    case NetplayNew::EventType::Waiting:
        emit this->ShowMessage("Waiting for " + text + "...");
        break;

    case NetplayNew::EventType::Paused:
        this->log(text + " paused the game");
        emit this->ShowMessage("Paused by " + text);
        break;

    case NetplayNew::EventType::Resumed:
        this->log(text + " resumed the game");
        break;

    case NetplayNew::EventType::Desync:
        this->log("Desync: " + text);
        emit this->ShowMessage("Netplay desync: " + text);
        // blink the window's taskbar button until it's looked at
        QApplication::alert(this);
        break;

    case NetplayNew::EventType::Resync:
        this->log("Back in sync: " + text);
        emit this->ShowMessage("Netplay: " + text);
        break;

    case NetplayNew::EventType::Message:
        this->log(text);
        if (this->session->GetInfo().playing)
        {
            emit this->ShowMessage("Netplay: " + text);
        }
        break;

    case NetplayNew::EventType::Log:
        this->log(text);
        break;

    case NetplayNew::EventType::Timing:
        LogFileWrite("[NETPLAY] " + text);
        return;

    case NetplayNew::EventType::GameReceived:
        this->useReceivedGame(text);
        break;

    case NetplayNew::EventType::ModsReceived:
    {
        this->log(text);
        std::string modsError;
        if (!CoreCheckGameModsPackage(this->session->ModsData(), modsError) &&
            modsError.find("newer RMG") != std::string::npos)
        {
            this->log("The host's Game Mods need a newer RMG (" + QString::fromStdString(modsError) +
                      "): update RMG to play this session");
            QApplication::alert(this);
        }
        break;
    }

    case NetplayNew::EventType::Ended:
        this->ended = true;
        this->log("The session ended: " + text);
        emit this->ShowMessage("Netplay: " + text);
        if (!this->isVisible())
        {
            this->show();
        }
        QApplication::alert(this);
        break;
    }

    // blink the taskbar button when a player leaves (or drops) mid-game, or
    // joins before a game; every machine sees that in the session's players
    {
        NetplayNew::SessionInfo info = this->session->GetInfo();
        std::vector<uint8_t> players;
        for (const NetplayNew::PlayerInfo& player : info.players)
        {
            players.push_back(player.id);
        }
        auto missing = [](const std::vector<uint8_t>& from, const std::vector<uint8_t>& in) {
            return std::any_of(from.begin(), from.end(),
                               [&in](uint8_t id) { return std::find(in.begin(), in.end(), id) == in.end(); });
        };
        if (this->playersKnown && !this->ended &&
            (info.playing ? missing(this->lastPlayers, players) : missing(players, this->lastPlayers)))
        {
            QApplication::alert(this);
        }
        // (a guest knows the players once the host's first state arrives)
        if (info.isHost || !players.empty())
        {
            this->lastPlayers  = players;
            this->playersKnown = true;
        }
    }

    this->refresh();
}

void NetplaySessionWindow::refresh(void)
{
    NetplayNew::SessionInfo info = this->session->GetInfo();
    bool isHost = info.isHost && !this->ended;

    // the host's addresses, with what the router said
    if (info.isHost && !this->ended)
    {
        QString port = QString::number(info.port);
        QString routerAddress = QString::fromStdString(info.publicAddress);

        QString internet = !this->publicIPv4.isEmpty() ? this->publicIPv4 + ":" + port
                         : !routerAddress.isEmpty()    ? routerAddress + ":" + port
                         : this->lookingUpIPv4         ? QString("looking up...")
                                                       : "your public IPv4 address, port " + port;
        switch (info.portMapping)
        {
        case NetplayNew::SessionInfo::PortMapping::Off:
            internet += " (forward UDP port " + port + " to this computer)";
            break;
        case NetplayNew::SessionInfo::PortMapping::Pending:
            internet += " (asking your router to forward the port...)";
            break;
        case NetplayNew::SessionInfo::PortMapping::Mapped:
            internet += " (forwarded by " + QString::fromStdString(info.portMappingMethod) + ")";
            if (!info.portMappingMessage.empty())
            {
                internet += ", note: " + QString::fromStdString(info.portMappingMessage);
            }
            // the router is behind another NAT (often the provider's), which the forward doesn't get through
            if (!this->publicIPv4.isEmpty() && !routerAddress.isEmpty() && routerAddress != this->publicIPv4)
            {
                internet += ", but your router's own address is " + routerAddress + ", so it may not be reachable";
            }
            break;
        case NetplayNew::SessionInfo::PortMapping::Failed:
            // (the reason is in the log)
            internet += " (forward UDP port " + port + " in your router's settings)";
            break;
        }

        QString text = "Internet: " + internet;
        if (!this->ipv6Address.isEmpty())
        {
            text += "\nIPv6: " + this->ipv6Address;
        }
        text += "\nLocal network: " + (this->lanAddress.isEmpty() ? "your IP address, port " + port : this->lanAddress);
        this->addressLabel->setText(text);
    }

    this->gameLabel->setText(info.gameName.empty() ? QString("Game: waiting for the host...")
                                                   : "Game: " + QString::fromStdString(info.gameName) +
                                                         (info.playing ? "  (playing)" : ""));

    // guests tell the host whether they have the game, once they know which it is
    if (!info.isHost && !this->sentHasGame && !info.gameMD5.empty() && info.connected)
    {
        QString file = this->findRom(QString::fromStdString(info.gameMD5));
        bool hasGame = !file.isEmpty();
        this->session->SetHasGame(hasGame, this->localInfo(this->nickname, file));
        this->sentHasGame = true;
        if (!hasGame)
        {
            this->log("You don't have " + QString::fromStdString(info.gameName) + " in your ROM browser" +
                      (info.gameSize > 0 ? QString(", so the host is sending it to you")
                                         : QString(", so you can't play this session")));
        }
    }

    const NetplayNew::PlayerInfo* host = info.Find(NetplayNew::HostPlayer);

    this->updatingTable = true;

    // rebuild the rows only when players come or go, so editing isn't interrupted
    bool sameRows = this->playerTable->rowCount() == static_cast<int>(info.players.size());
    for (int row = 0; sameRows && row < this->playerTable->rowCount(); row++)
    {
        QTableWidgetItem* item = this->playerTable->item(row, ColumnPlayer);
        sameRows = item != nullptr && item->data(Qt::UserRole).toUInt() == info.players[row].id;
    }
    if (!sameRows)
    {
        this->playerTable->setRowCount(0);
        this->playerTable->setRowCount(static_cast<int>(info.players.size()));
    }

    // ports only change between games
    bool editable = isHost && !info.playing;

    for (int row = 0; row < static_cast<int>(info.players.size()); row++)
    {
        const NetplayNew::PlayerInfo& player = info.players[row];

        QString name = QString::fromStdString(player.name);
        if (player.id == NetplayNew::HostPlayer)
        {
            name += " (host)";
        }
        if (player.id == info.myId)
        {
            name += " (you)";
        }
        if (player.ports == 0)
        {
            name += " - spectating";
        }

        QTableWidgetItem* nameItem = this->playerTable->item(row, ColumnPlayer);
        if (nameItem == nullptr)
        {
            nameItem = new QTableWidgetItem();
            nameItem->setFlags(Qt::ItemIsEnabled);
            this->playerTable->setItem(row, ColumnPlayer, nameItem);
        }
        nameItem->setText(name);
        nameItem->setData(Qt::UserRole, player.id);

        for (int i = 0; i < 4; i++)
        {
            QTableWidgetItem* portItem = this->playerTable->item(row, ColumnPort1 + i);
            if (portItem == nullptr)
            {
                portItem = new QTableWidgetItem();
                this->playerTable->setItem(row, ColumnPort1 + i, portItem);
            }
            Qt::ItemFlags flags = Qt::ItemIsUserCheckable;
            if (editable)
            {
                flags |= Qt::ItemIsEnabled;
            }
            portItem->setFlags(flags);
            portItem->setCheckState((player.ports & (1 << i)) ? Qt::Checked : Qt::Unchecked);
            portItem->setToolTip(QString("N64 controller port %1").arg(i + 1));
        }

        QTableWidgetItem* lagItem = this->playerTable->item(row, ColumnLag);
        if (lagItem == nullptr)
        {
            lagItem = new QTableWidgetItem();
            lagItem->setFlags(Qt::ItemIsEnabled);
            this->playerTable->setItem(row, ColumnLag, lagItem);
        }
        bool lagMatters = player.ports != 0 && NetplayNew::OwnersWrite(info.mode);
        lagItem->setText(lagMatters ? QString::number(player.lag) : QString("-"));

        QTableWidgetItem* pingItem = this->playerTable->item(row, ColumnPing);
        if (pingItem == nullptr)
        {
            pingItem = new QTableWidgetItem();
            pingItem->setFlags(Qt::ItemIsEnabled);
            this->playerTable->setItem(row, ColumnPing, pingItem);
        }
        pingItem->setText(player.id == NetplayNew::HostPlayer ? QString("-") : QString("%1 ms").arg(player.ping));
        // Keep a wider user setting. Only grow when the current value would be clipped.
        const int pingWidth = this->playerTable->fontMetrics().horizontalAdvance(pingItem->text()) + 16;
        if (this->playerTable->columnWidth(ColumnPing) < pingWidth)
        {
            this->playerTable->setColumnWidth(ColumnPing, pingWidth);
        }

        QString inputBy = "-";
        auto authority = info.inputBy.find(player.id);
        if (authority != info.inputBy.end())
        {
            const NetplayNew::PlayerInfo* writer = info.Find(authority->second);
            inputBy = writer != nullptr ? QString::fromStdString(writer->name) : QString("?");
        }
        QTableWidgetItem* inputByItem = this->playerTable->item(row, ColumnInputBy);
        if (inputByItem == nullptr)
        {
            inputByItem = new QTableWidgetItem();
            inputByItem->setFlags(Qt::ItemIsEnabled);
            this->playerTable->setItem(row, ColumnInputBy, inputByItem);
        }
        inputByItem->setText(inputBy);

        // compared with the host
        QString status = "✓ Ready";
        QString statusTip;
        auto desync = info.desyncs.find(player.id);
        if (desync != info.desyncs.end())
        {
            status = QString("⚠ Desynced at frame %1").arg(desync->second);
            statusTip = "This player's game drifted apart from the host's: what happens on their screen no longer "
                        "matches. Different plugins or settings are the usual cause.";
        }
        else if (!player.hasGame && player.receiving >= 0)
        {
            status = QString("Receiving the game: %1%").arg(player.receiving);
            statusTip = "The host is sending the game to this player for this session.";
        }
        else if (player.receiving >= 0)
        {
            status = QString("Receiving a state: %1%").arg(player.receiving);
            statusTip = "The host loaded a state, which everyone loads once they all have it.";
        }
        else if (!player.hasGame)
        {
            status = "✗ Doesn't have the game";
            statusTip = "The game has to be in this player's ROM browser, with the same MD5 as the host's,\n"
                        "or the host sends it to them.";
        }
        else if (host != nullptr && player.version != host->version)
        {
            status = "✗ Different RMG version";
            statusTip = "Host: " + QString::fromStdString(host->version) + "\nThis player: " + QString::fromStdString(player.version);
        }
        else if (host != nullptr && (player.rspPlugin != host->rspPlugin || player.gfxPlugin != host->gfxPlugin))
        {
            status = "⚠ Different plugins";
            statusTip = "Different RSP or video plugins can make the game run differently for this player (a desync).\n"
                        "Host: " + QString::fromStdString(host->rspPlugin) + ", " + QString::fromStdString(host->gfxPlugin) +
                        "\nThis player: " + QString::fromStdString(player.rspPlugin) + ", " + QString::fromStdString(player.gfxPlugin);
        }
        QTableWidgetItem* statusItem = this->playerTable->item(row, ColumnStatus);
        if (statusItem == nullptr)
        {
            statusItem = new QTableWidgetItem();
            statusItem->setFlags(Qt::ItemIsEnabled);
            this->playerTable->setItem(row, ColumnStatus, statusItem);
        }
        statusItem->setText(status);
        statusItem->setToolTip(statusTip);
    }

    this->updatingTable = false;

    bool showLag = isHost && NetplayNew::OwnersWrite(info.mode);
    this->lagLabel->setVisible(showLag);
    this->lagSpinBox->setVisible(showLag);
    int lag = info.manualLag ? *info.manualLag : -1;
    if (showLag && this->lagSpinBox->value() != lag)
    {
        QSignalBlocker blocker(this->lagSpinBox);
        this->lagSpinBox->setValue(lag);
    }

    // mode: the host can change it at any time, also during a game
    // (not rebuilt while its list is open, which the refresh timer would close)
    if (!this->modeComboBox->view()->isVisible())
    {
        QSignalBlocker blocker(this->modeComboBox);
        this->modeComboBox->clear();
        this->modeComboBox->addItem("Lockstep", QVariant::fromValue(QPair<int, int>(int(NetplayNew::Mode::Lockstep), NetplayNew::HostPlayer)));
        this->modeComboBox->addItem("Rollback", QVariant::fromValue(QPair<int, int>(int(NetplayNew::Mode::Rollback), NetplayNew::HostPlayer)));
        {
            // (unavailable, with the reason, when a player's setup can't roll back)
            std::string rollbackReason;
            if (!this->session->CanRollback(rollbackReason))
            {
                int index = this->modeComboBox->count() - 1;
                QStandardItemModel* model = qobject_cast<QStandardItemModel*>(this->modeComboBox->model());
                if (model != nullptr && info.mode != NetplayNew::Mode::Rollback)
                {
                    model->item(index)->setEnabled(false);
                }
                this->modeComboBox->setItemText(index, "Rollback (unavailable)");
                this->modeComboBox->setItemData(index, QString::fromStdString(rollbackReason), Qt::ToolTipRole);
            }
        }
        this->modeComboBox->addItem("Golf", QVariant::fromValue(QPair<int, int>(int(NetplayNew::Mode::Golf), NetplayNew::HostPlayer)));
        for (const NetplayNew::PlayerInfo& player : info.players)
        {
            // not a spectator: they can close their game at any time, and
            // everyone would wait for them (the host's closing it ends it anyway)
            if (player.ports == 0 && player.id != NetplayNew::HostPlayer)
            {
                continue;
            }
            this->modeComboBox->addItem("Authority: " + QString::fromStdString(player.name),
                                        QVariant::fromValue(QPair<int, int>(int(NetplayNew::Mode::Authority), player.id)));
        }
        for (int i = 0; i < this->modeComboBox->count(); i++)
        {
            auto [mode, player] = this->modeComboBox->itemData(i).value<QPair<int, int>>();
            if (mode == int(info.mode) && (info.mode != NetplayNew::Mode::Authority || player == info.authorityPlayer))
            {
                this->modeComboBox->setCurrentIndex(i);
                break;
            }
        }
        this->modeComboBox->setEnabled(isHost);
    }

    this->pauseButton->setVisible(info.playing && !this->ended);
    this->pauseButton->setText(info.paused ? "Resume" : "Pause");

    // buttons
    std::string reason;
    bool canStart = isHost && this->session->CanStart(reason);
    this->startButton->setVisible(info.isHost);
    this->startButton->setEnabled(canStart);
    if (this->startWhenReady && (!isHost || info.playing || this->ended))
    {
        this->startWhenReady = false;
    }
    else if (this->startWhenReady && canStart)
    {
        this->startWhenReady = false;
        QTimer::singleShot(0, this, &NetplaySessionWindow::on_startButton_clicked);
    }
    this->leaveButton->setText(this->ended ? "Close" : (info.isHost ? "End Session" : "Leave"));

    if (this->ended)
    {
        this->startReasonLabel->setText("The session is over.");
    }
    else if (info.playing)
    {
        QString text = info.paused ? "Paused by " + QString::fromStdString(info.pausedBy) + "." : QString("Playing.");
        if (info.mode == NetplayNew::Mode::Rollback && info.rollback.rollbacks > 0)
        {
            text += QString(" Rolled back %1 times (up to %2 frames).").arg(info.rollback.rollbacks).arg(info.rollback.deepest);
        }
        this->startReasonLabel->setText(text);
    }
    else if (info.isHost)
    {
        this->startReasonLabel->setText(canStart ? QString() : QString::fromStdString(reason));
    }
    else
    {
        this->startReasonLabel->setText(info.connected ? "Waiting for the host to start the game." : "Connecting...");
    }

#ifdef NETPLAY_NEW_TESTS
    // (tests, see SetAutoStart)
    if (isHost && !info.playing && !this->autoStarted && this->autoStartPlayers > 0 &&
        static_cast<int>(info.players.size()) >= this->autoStartPlayers &&
        std::all_of(info.players.begin(), info.players.end(), [](const NetplayNew::PlayerInfo& p) { return p.hasGame; }))
    {
        std::vector<NetplayNew::PlayerInfo> players = info.players;
        std::sort(players.begin(), players.end(), [](const auto& a, const auto& b) { return a.id < b.id; });
        for (size_t i = 0; i < players.size(); i++)
        {
            uint8_t ports = i < 4 ? static_cast<uint8_t>(1 << i) : 0;
            if (players[i].ports != ports)
            {
                this->session->SetPorts(players[i].id, ports);
            }
        }
        std::string error;
        uint8_t authority = this->autoStartAuthority >= 0 && this->autoStartAuthority < static_cast<int>(players.size())
                                ? players[this->autoStartAuthority].id
                                : NetplayNew::HostPlayer;
        NetplayNew::SessionInfo now = this->session->GetInfo();
        if (now.mode != static_cast<NetplayNew::Mode>(this->autoStartMode) || now.authorityPlayer != authority)
        {
            this->session->SetMode(static_cast<NetplayNew::Mode>(this->autoStartMode), authority, error);
        }
        if (this->session->CanStart(error))
        {
            this->autoStarted = true;
            this->log("Starting the game for the test");
            this->on_startButton_clicked();
        }
    }
#endif // NETPLAY_NEW_TESTS
}

void NetplaySessionWindow::lookUpPublicIPv4(void)
{
    // the router's own answer can't be trusted for this (it may be behind the
    // provider's NAT, or not answer at all), so ask a server what it sees
    QNetworkAccessManager* manager = new QNetworkAccessManager(this);
    QNetworkRequest request(QUrl("https://ipv4.icanhazip.com"));
    request.setTransferTimeout(5000);
    this->lookingUpIPv4 = true;

    QNetworkReply* reply = manager->get(request);
    this->ipv4Reply = reply;
    connect(reply, &QNetworkReply::finished, this, [this, manager, reply]() {
        this->ipv4Reply = nullptr;
        QHostAddress address(QString::fromLatin1(reply->readAll()).trimmed());
        if (reply->error() == QNetworkReply::NoError && address.protocol() == QAbstractSocket::IPv4Protocol)
        {
            this->publicIPv4 = address.toString();
        }
        this->lookingUpIPv4 = false;
        reply->deleteLater();
        manager->deleteLater();
        this->refresh();
    });
}

void NetplaySessionWindow::log(QString message)
{
    // the time to the millisecond, to line the log up with a recording
    this->logList->addItem(QDateTime::currentDateTime().toString("HH:mm:ss.zzz") + "  " + message);
    this->logList->scrollToBottom();
    LogFileWrite("[NETPLAY] " + message);

#ifdef NETPLAY_NEW_TESTS
    // (tests, see SetAutoStart: the log is read from the output)
    if (qEnvironmentVariableIsSet("RMG_NETPLAY_NEW_AUTO"))
    {
        std::printf("[NETPLAY] %s\n", message.toUtf8().constData());
        std::fflush(stdout);
    }
#endif // NETPLAY_NEW_TESTS
}

QString NetplaySessionWindow::findRom(QString md5)
{
    for (auto it = this->roms.cbegin(); it != this->roms.cend(); ++it)
    {
        if (QString::fromStdString(it.value().MD5).compare(md5, Qt::CaseInsensitive) == 0)
        {
            return it.key();
        }
    }
    return QString();
}

void NetplaySessionWindow::useReceivedGame(QString size)
{
    std::vector<uint8_t> game = this->session->TakeReceivedGame();
    if (game.empty() || CoreIsEmulationRunning())
    {
        return;
    }

    // the core opens it from memory under a name that's no file (the window
    // title shows it for a game the core doesn't know)
    QString name = QString::fromStdString(this->session->GetInfo().gameName);
    name.replace(QRegularExpression("[/\\\\:]"), "-");
    name += " (from the host)";
    const std::filesystem::path path = name.toStdU32String();
    CoreSetMemoryRom(path, std::move(game));
    this->memoryRomFile = name;

    // the plugins this computer would play it with (a game can override
    // them), from its settings, as for a game in the ROM browser
    CoreRomSettings romSettings;
    bool opened = CoreOpenRom(path);
    bool known  = opened && CoreGetCurrentRomSettings(romSettings);
    if (opened)
    {
        CoreCloseRom();
    }
    if (!known)
    {
        this->log("Couldn't read the game's settings, so it's played with your usual plugins");
    }

    this->session->SetHasGame(true, this->localInfo(this->nickname, known ? &romSettings : nullptr));
    this->log("Received the game (" + size + ")");
}

void NetplaySessionWindow::leave(void)
{
    this->session->Leave();
    this->ended = true;
    emit this->Left();
}

void NetplaySessionWindow::on_modeComboBox_activated(int index)
{
    auto [mode, player] = this->modeComboBox->itemData(index).value<QPair<int, int>>();
    std::string error;
    if (!this->session->SetMode(static_cast<NetplayNew::Mode>(mode), static_cast<uint8_t>(player), error))
    {
        this->log(QString::fromStdString(error));
    }
    this->refresh();
}

void NetplaySessionWindow::on_pauseButton_clicked(void)
{
    this->session->SetPaused(!this->session->GetInfo().paused);
}

bool NetplaySessionWindow::sendGameMods(void)
{
    CoreRomHeader romHeader;
    CoreRomSettings romSettings;
    std::vector<uint8_t> mods;
    if (!CoreGetCachedRomHeaderAndSettings(this->romFile.toStdU32String(), nullptr, &romHeader, nullptr, &romSettings) ||
        !CoreGetGameModsPackage(romHeader, romSettings, mods))
    {
        this->log("Couldn't read the game's Game Mods (the log file says why), so the game is played without them");
        mods.clear();
    }
    // (the first time, even none: the guests then know there are none)
    std::vector<uint8_t> sent = this->session->ModsData();
    if (mods == sent && !(mods.empty() && !this->sentGameMods))
    {
        return false;
    }
    this->sentGameMods = true;
    this->session->SetModsData(std::move(mods));
    return true;
}

void NetplaySessionWindow::on_gameModsButton_clicked(void)
{
    NetplayNew::SessionInfo info = this->session->GetInfo();
    GameMods::Manifest manifest;
    std::map<std::string, GameMods::Setting> values;
    if (info.isHost)
    {
        CoreRomHeader romHeader;
        CoreRomSettings romSettings;
        if (!CoreGetCachedRomHeaderAndSettings(this->romFile.toStdU32String(), nullptr, &romHeader, nullptr, &romSettings) ||
            !CoreGetGameModsManifest(romHeader, romSettings, manifest))
        {
            QtMessageBox::Info(this, "This game has no Game Mods");
            return;
        }
        values = CoreGetGameModsSettings(manifest);
    }
    else
    {
        // the host's settings, and this computer's own where they're each player's own
        std::vector<uint8_t> mods = this->session->ModsData();
        std::string modsError;
        if (!mods.empty() && !CoreCheckGameModsPackage(mods, modsError))
        {
            QtMessageBox::Info(this, "The host's Game Mods need a newer RMG",
                               "Update RMG to play this session (" + QString::fromStdString(modsError) + ").");
            return;
        }
        if (mods.empty() || !CoreReadGameModsPackage(mods, manifest, values))
        {
            QtMessageBox::Info(this, "The host plays this game without Game Mods");
            return;
        }
        const std::map<std::string, GameMods::Setting> mine = CoreGetGameModsSettings(manifest);
        for (const auto& [id, setting] : GameMods::SettingsOf(manifest))
        {
            if (!setting.host)
            {
                values[id] = mine.at(id);
            }
        }
    }

    // (the title: the session's game, by this computer's name for it)
    std::string game;
    CoreRomSettings gameSettings;
    if (CoreGetCachedRomHeaderAndSettings(this->romFile.toStdU32String(), nullptr, nullptr, nullptr, &gameSettings))
    {
        game = gameSettings.GoodName.empty() ? gameSettings.InternalName : gameSettings.GoodName;
    }
    Dialog::GameModsDialog dialog(this, game, manifest, values, !info.isHost);
    if (dialog.exec() != QDialog::Accepted)
    {
        return;
    }
    std::map<std::string, GameMods::Setting> changed = dialog.GetValues();
    if (!info.isHost)
    {
        // (a guest keeps its own values of the host's settings, for when it plays the game itself)
        for (const auto& [id, setting] : GameMods::SettingsOf(manifest))
        {
            if (setting.host)
            {
                changed.erase(id);
            }
        }
    }
    if (!CoreSetGameModsSettings(manifest, changed))
    {
        this->log("Couldn't save the Game Mods settings");
    }
    // (during a game, they go to everyone at the next start)
    if (info.isHost && !this->session->GetInfo().playing && this->sendGameMods())
    {
        this->log("Sent everyone your changed Game Mods settings");
    }
    this->refresh();
}

void NetplaySessionWindow::on_startButton_clicked(void)
{
    // the settings may have changed since they were sent (on the Game Mods page of the ROM browser, or during the
    // last game): then the game starts once everyone has the new ones
    if (this->sendGameMods())
    {
        this->log("Sending everyone your changed Game Mods settings first");
        this->startWhenReady = true;
        this->refresh();
        return;
    }
    this->startWhenReady = false;

    std::string error;
    std::vector<uint8_t> cheats = serialize_cheats(get_enabled_cheats(this->romFile));
    if (!this->session->Start(cheats, error))
    {
        QtMessageBox::Error(this, "Couldn't start the game", QString::fromStdString(error));
    }
    this->refresh();
}

void NetplaySessionWindow::on_leaveButton_clicked(void)
{
    this->close();
}
