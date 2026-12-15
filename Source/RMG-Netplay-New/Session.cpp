/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 *  Copyright (C) 2020-2026 Rosalie Wanders <rosalie@mailbox.org>
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License version 3.
 *  You should have received a copy of the GNU General Public License
 *  along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#include "Session.hpp"

#include <RMG-Core/m64p/api/m64p_plugin.h>

#include <zlib.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <random>

using namespace NetplayNew;

//
// Protocol
//

namespace
{
enum MessageType : uint8_t
{
    // guest -> host: u32 protocol, string name, version, rsp, gfx, rollback problem
    MsgHello = 1,
    // host -> guest: u8 your player id
    MsgWelcome,
    // host -> guest: string reason (the host disconnects afterwards)
    MsgReject,
    // host -> all: the session (see BuildStateLocked)
    MsgState,
    // guest -> host: u8 has game, string rsp, gfx, rollback problem (for that game)
    MsgStatus,
    // host -> all: bytes cheats, u8 mode, u8 owner[4], u8 streams, streams * (u8 player, u8 authority), u32 seed's
    // low half, u32 its high half
    MsgStart,
    // host -> all: u8 kind, bytes data
    MsgSync,
    // guest -> host: u8 count, count * u8 plugin (one per owned port, ascending)
    MsgPortInfo,
    // host -> all: 4 * (u8 present, u8 plugin)
    MsgPortTable,
    // any -> host -> all: string reason; the game ended, the session continues
    MsgGameEnded,
    // host -> all: string reason; the session is over
    MsgEnd,
    // input channel: see BuildFramesLocked
    MsgFrames,
    // input channel, owner -> (host ->) authority: u8 stream, u32 sequence, u8 count, count * u32
    MsgInputUpdate,
    // host -> authority: u8 stream, u8 new authority; asks to hand the stream over
    MsgRequestAuthority,
    // authority -> host -> all: u8 stream, u8 new authority, u32 first frame the new authority writes
    MsgDelegate,
    // guest -> host: u8 paused; host -> all: u8 paused, string who
    MsgPause,
    // input channel, guest -> host: u32 first frame, u8 count, count * u32 state hash
    MsgHashes,
    // host -> all: u8 player, u32 frame, u8 apart; the player's game drifted
    // apart from the host's at that frame (apart 1), or is the same again (0),
    // or only differs there in a way that's logged (DesyncLogOnly)
    MsgDesync,
    // owner -> (host ->) authority: u8 stream, u8 port index, u8 event (a pak
    // switch, or from the host the state dump mark, see DumpMark); for the
    // authority to put into the next frame it writes (an authority that just
    // handed the stream over sends it back to the host, which passes it on)
    MsgEvent,
    // any -> host -> authority: u8 stream, u32 number; a Game Mods
    // message, for the stream's authority to put into the next frame it
    // writes (an authority that just handed the stream over sends it back,
    // and the host sends it again when a player who wrote the stream leaves)
    MsgMessage,
    // guest -> host: bytes data; the guest's Game Mods sent a message,
    // which the host numbers
    MsgNewMessage,
    // host -> all: u32 number, u8 kind, bytes data; a message's bytes, sent
    // once to everyone (frames carry only its number), before the number goes
    // anywhere. kind is a MessageKind: a Game Mods message, the
    // host's speed factor and speed limiter (see SendPacingLocked), or the
    // u32 number of a state everyone loads (see CheckStateUploadLocked).
    MsgMessageBody,
    // host -> guest, game channel: u32 sending, string MD5, u32 size, u32 part
    // size; the host starts sending the game, which the guest doesn't have
    // (a new sending replaces an earlier one)
    MsgGameInfo,
    // host -> guest, game channel: u32 sending, u32 part, u8 compressed, bytes
    // data; the game's parts, in order
    MsgGamePart,
    // guest -> host: u32 sending, u32 parts that arrived
    MsgGameAck,
    // host -> guest, game channel: u32 state, u32 size, string MD5; the host
    // loaded a savestate, which it sends in parts of GamePartBytes (a new
    // one replaces an earlier one that hasn't all arrived)
    MsgStateInfo,
    // host -> guest, game channel: u32 state, u32 part, u8 compressed, bytes
    // data; the state's parts, in order
    MsgStatePart,
    // guest -> host: u32 state, u32 parts that arrived (all of them at once
    // from a guest whose game isn't running)
    MsgStateAck,
    // host -> guest, game channel: u32 sending, u32 size, string MD5; the
    // host's Game Mods package (none if size is 0), which it sends in parts
    // of GamePartBytes (a new one replaces an earlier one)
    MsgModsInfo,
    // host -> guest, game channel: u32 sending, u32 part, u8 compressed,
    // bytes data; the package's parts, in order
    MsgModsPart,
    // guest -> host: u32 sending, u32 parts that arrived (ModsFailed if the
    // guest couldn't take them)
    MsgModsAck,
};

constexpr uint32_t ModsFailed = 0xFFFFFFFF;

// The top bit of a frame's event on the stream's first port: the host asks
// every machine to save its state at the end of this frame, after the game's
// first desync. It's the earliest frame nobody has run yet (nobody runs a
// frame before the frame has arrived, except as a guess, which never has
// the mark), so every machine sees it on the same frame, and the dumps can
// be compared. The bits below it are a pak switch (pak values are small).
// It goes to a stream's authority like a pak switch (MsgEvent), in the
// stream Game Mods messages use (see MessageStreamLocked).
constexpr uint8_t DumpMark = 0x80;

// the most message bytes an authority puts into one frame (more wait for the
// next); a message as big as a plugin may send goes into a frame by itself
constexpr size_t MaxMessageBytesPerFrame = M64P_NETPLAY_NEW_MAX_MESSAGE;

// the most messages in one frame (more wait for the next), so that a frame
// of every stream always fits into one Frames message
constexpr size_t MaxMessagesPerFrame = 32;

// frames per stream per message; with redundancy, a message carries every
// frame the receiver hasn't acknowledged yet, up to this many, and up to
// MaxFramesBytes in all
constexpr uint32_t MaxFramesPerMessage = 64;

// the most bytes in one Frames message: below the network's MTU, so ENet
// never splits it (it would send the parts reliably, holding up the other
// messages, or lose the whole message with any part). A frame of each of the
// 4 streams with the most messages, and the rest of the message, take less.
constexpr size_t MaxFramesBytes = 1200;

// The game goes to a guest who doesn't have it in parts of this many bytes
// (each compressed on its own), as fast as the link takes them: ENet's window
// and its packet throttle decide how much is on the way, and the session
// keeps only GameQueuedBytes waiting behind that, so its other messages to
// the guest, which queue up behind the parts, wait for little more than what
// is already on the way (and ENet sends input packets past them).
constexpr uint32_t GamePartBytes   = 32 * 1024;
constexpr size_t   GameQueuedBytes = 2 * GamePartBytes;

// the biggest savestate the host sends (an m64p savestate is 16 MB)
constexpr uint32_t MaxStateBytes = 32 * 1024 * 1024;

// a savestate on its way for longer than this says so on screen
constexpr uint64_t StateNoticeMs = 1000;

// resend unacknowledged frames this often while a game runs
constexpr uint64_t ResendIntervalMs = 15;

// how long to wait for input before telling the user who we're waiting for
constexpr uint64_t WaitingNoticeMs = 300;

// how often the host asks an authority again to hand a stream over
constexpr uint64_t RequestIntervalMs = 500;

// a port mapping lasts 2 hours; renew it well before
constexpr uint64_t PortMappingRenewMs = 50 * 60 * 1000;

// frames further ahead than this are refused (a broken or hostile peer)
constexpr uint32_t MaxFramesAhead = 60 * 60;

// a guest sends its state hashes this many frames at a time, each one
// HashCopies times (in that many messages, in case some are lost)
constexpr uint32_t HashBatch  = 10;
constexpr uint32_t HashCopies = 3;

// hashes older than this many frames are forgotten
constexpr uint32_t HashWindow = 60 * 60;

// The desync check (see CompareHashLocked): a player's game drifted apart
// once its core state has differed in CoreApartFrames compared frames, with
// gaps of fewer than CoreGapFrames frames where it's the same, and is back
// together once it has been the same for CoreTogetherFrames in a row.
// - A real split never heals: the games hold different values, and the
//   branches they take on them differ in every game frame they're used, so
//   the core state keeps differing.
// - A cosmetic difference (pixels from the GPU) can reach the core state only
//   where the game branches on a pixel: part of drawing one picture, over
//   with it. Separate blips like that never add up, since a run ends at the
//   first gap of CoreGapFrames.
// - Half a second (30 frames at 60 VI/s) is far longer than such a moment,
//   and short enough that a split is reported long before players notice it.
// - A game updates every 2 or 3 VIs at 30 or 20 fps, and a split can show in
//   only those frames, so gaps under 10 VIs don't end a run.
// - Back together takes four times as long as drifting apart, so a split
//   game that happens to be the same for a moment doesn't flap.
constexpr uint32_t CoreApartFrames    = 30;
constexpr uint32_t CoreGapFrames      = 10;
constexpr uint32_t CoreTogetherFrames = 120;
// differences that aren't desyncs have their hash parts logged this many
// times a game at most
constexpr uint32_t MaxPartsLogged = 8;
// MsgDesync's third field when the others are only to log their hash parts
constexpr uint8_t DesyncLogOnly = 2;

uint32_t game_parts(size_t size)
{
    return static_cast<uint32_t>((size + GamePartBytes - 1) / GamePartBytes);
}

// a part of the game or of a savestate as it's sent: compressed, unless
// that doesn't make it smaller
bool pack_part(const uint8_t* data, size_t size, std::vector<uint8_t>& bytes)
{
    uLongf length = compressBound(static_cast<uLong>(size));
    bytes.resize(length);
    bool compressed = compress2(bytes.data(), &length, data, static_cast<uLong>(size), Z_DEFAULT_COMPRESSION) == Z_OK &&
                      length < size;
    if (compressed)
    {
        bytes.resize(length);
    }
    else
    {
        bytes.assign(data, data + size);
    }
    bytes.shrink_to_fit();
    return compressed;
}

// and back, into the `size` bytes at `part`; false if it arrived damaged
bool unpack_part(const std::vector<uint8_t>& bytes, bool compressed, uint8_t* part, size_t size)
{
    if (!compressed)
    {
        if (bytes.size() != size)
        {
            return false;
        }
        std::memcpy(part, bytes.data(), size);
        return true;
    }
    uLongf length = static_cast<uLongf>(size);
    return bytes.size() <= compressBound(GamePartBytes) &&
           uncompress(part, &length, bytes.data(), static_cast<uLong>(bytes.size())) == Z_OK && length == size;
}

bool same_md5(const std::string& a, const std::string& b)
{
    return !a.empty() && a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
               return std::toupper(static_cast<unsigned char>(x)) == std::toupper(static_cast<unsigned char>(y));
           });
}

std::string megabytes(size_t size)
{
    char text[32];
    std::snprintf(text, sizeof(text), "%.1f MB", static_cast<double>(size) / (1024 * 1024));
    return text;
}

uint64_t now_ms(void)
{
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

uint64_t now_us(void)
{
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

// a margin (in frames) as sent: 1/64 frames, offset to fit in 16 bits
uint16_t encode_margin(double margin)
{
    return static_cast<uint16_t>(std::clamp(std::round(margin * 64.0) + 32768.0, 0.0, 65535.0));
}

double decode_margin(uint16_t value)
{
    return (static_cast<double>(value) - 32768.0) / 64.0;
}

std::vector<int> ports_of(uint8_t mask)
{
    std::vector<int> ports;
    for (int i = 0; i < 4; i++)
    {
        if (mask & (1 << i))
        {
            ports.push_back(i);
        }
    }
    return ports;
}

// the BUTTONS bits: 0-3 D-pad, 4 Start, 5 Z, 6 B, 7 A, 8-11 C buttons, 12 R, 13 L, 16-31 the stick
uint32_t masked(const std::vector<uint32_t>& values, uint32_t mask)
{
    uint32_t any = 0;
    for (uint32_t value : values)
    {
        any |= value & mask;
    }
    return any;
}
} // namespace

bool NetplayNew::IsGolfGame(const std::string& internalName, uint32_t& mask)
{
    // Mario Golf: aiming with the D-pad and looking around with the C buttons
    // isn't taking a shot, so those don't hand the authority over
    if (internalName == "MarioGolf64")
    {
        mask = 0xFFFFF0F0;
        return true;
    }

    mask = 0xFFFFFFFF;
    return false;
}

//
// Session
//

Session::Session(EventHandler handler) : handler(std::move(handler))
{
    std::memset(&this->callbacks, 0, sizeof(this->callbacks));
    this->callbacks.api_version     = M64P_NETPLAY_NEW_API_VERSION;
    this->callbacks.context         = this;
    this->callbacks.sync            = &Session::CoreSync;
    this->callbacks.configure_ports = &Session::CoreConfigurePorts;
    this->callbacks.sample          = &Session::CoreSample;
    this->callbacks.get_input       = &Session::CoreGetInput;
    this->callbacks.frame_end       = &Session::CoreFrameEnd;
    this->callbacks.frame_hash      = &Session::CoreFrameHash;
    this->callbacks.rollback        = &Session::CoreRollback;
    this->callbacks.snapshot_needed = &Session::CoreSnapshotNeeded;
    this->callbacks.snapshot        = &Session::CoreSnapshot;
    this->callbacks.send_message    = &Session::CoreSendPluginMessage;
    this->callbacks.get_message     = &Session::CoreGetPluginMessage;
    this->callbacks.speaker         = &Session::CoreSpeaker;
    this->callbacks.log_hash_parts  = &Session::CoreLogHashParts;
    this->callbacks.state_dump_path = &Session::CoreStateDumpPath;
    this->callbacks.request_pacing  = &Session::CoreRequestPacing;
    this->callbacks.pacing          = &Session::CorePacing;
    this->callbacks.request_load_state = &Session::CoreRequestLoadState;
    this->callbacks.load_state         = &Session::CoreLoadState;
    this->callbacks.state_loaded       = &Session::CoreStateLoaded;
    std::memset(this->portTable, 0, sizeof(this->portTable));
}

Session::~Session(void)
{
    this->Leave();
}

bool Session::Host(uint16_t port, const LocalInfo& local, const std::string& gameName, const std::string& gameMD5,
                   const std::string& gameInternalName, std::string& error)
{
    {
        std::lock_guard<std::mutex> lock(this->mutex);
        this->local = local;
        this->info  = SessionInfo();
        this->info.connected = true;
        this->info.isHost    = true;
        this->info.myId      = HostPlayer;
        this->info.gameName  = gameName;
        this->info.gameMD5   = gameMD5;
        this->info.port      = port;

        uint32_t mask = 0xFFFFFFFF;
        if (IsGolfGame(gameInternalName, mask))
        {
            this->info.mode = Mode::Golf;
        }
        this->info.golfMask = mask;

        PlayerInfo host;
        host.id              = HostPlayer;
        host.name            = local.name;
        host.ports           = 0x1;
        host.hasGame         = true;
        host.version         = local.version;
        host.rspPlugin       = local.rspPlugin;
        host.gfxPlugin       = local.gfxPlugin;
        host.rollbackProblem = local.rollbackProblem;
        this->info.players.push_back(host);

        this->callbacks.is_host = 1;
    }

    Transport::Handlers handlers;
    handlers.connected    = [this](PeerId peer) { this->OnConnected(peer); };
    handlers.disconnected = [this](PeerId peer) { this->OnDisconnected(peer); };
    handlers.received     = [this](PeerId peer, Channel channel, const uint8_t* data, size_t size) {
        this->OnReceived(peer, channel, data, size);
    };
    handlers.tick = [this]() { this->OnTick(); };

    return this->transport.Listen(port, MaxPlayers - 1, std::move(handlers), error);
}

bool Session::Join(const std::string& address, uint16_t port, const LocalInfo& local, std::string& error)
{
    {
        std::lock_guard<std::mutex> lock(this->mutex);
        this->local = local;
        this->info  = SessionInfo();
        this->info.isHost = false;
        this->callbacks.is_host = 0;
    }

    Transport::Handlers handlers;
    handlers.connected    = [this](PeerId peer) { this->OnConnected(peer); };
    handlers.disconnected = [this](PeerId peer) { this->OnDisconnected(peer); };
    handlers.received     = [this](PeerId peer, Channel channel, const uint8_t* data, size_t size) {
        this->OnReceived(peer, channel, data, size);
    };
    handlers.tick = [this]() { this->OnTick(); };

    return this->transport.Connect(address, port, std::move(handlers), error);
}

void Session::Leave(void)
{
    {
        std::lock_guard<std::mutex> lock(this->mutex);
        if (this->info.isHost && !this->ended)
        {
            PacketWriter message;
            message.U8(MsgEnd).String("The host ended the session");
            this->BroadcastLocked(message.Data());
        }
        this->ended = true;
        this->gameRunning = false;
    }
    this->condition.notify_all();

    // closing joins the network thread, so the mutex can't be held here
    this->transport.Close();

    // the game's bytes, sent or received, only last as long as the session
    {
        std::lock_guard<std::mutex> lock(this->mutex);
        std::vector<uint8_t>().swap(this->gameData);
        std::vector<GamePart>().swap(this->gameParts);
        this->uploads.clear();
        this->download = Download();
        std::vector<uint8_t>().swap(this->receivedGame);
        // (and the states, except one the core may be loading right now)
        this->stateUpload   = StateUpload();
        this->stateDownload = StateDownload();
        this->states.clear();
        // (and the Game Mods package)
        this->modsUpload   = ModsUpload();
        this->modsDownload = StateDownload();
        std::vector<uint8_t>().swap(this->modsData);
    }

    // the router stops forwarding the port, in the background: a thread that's
    // still mapping removes it when it's done, otherwise a new one does
    std::shared_ptr<PortMappingLink> link = std::move(this->portMapping);
    if (link)
    {
        std::lock_guard<std::mutex> lock(link->mutex);
        link->session = nullptr;
        if (!link->running)
        {
            std::thread([link]() { link->mapper.Unmap(); }).detach();
        }
    }
}

void Session::MapPort(void)
{
    std::lock_guard<std::mutex> lock(this->mutex);
    if (!this->info.isHost || this->ended || this->portMapping)
    {
        return;
    }
    this->portMapping = std::make_shared<PortMappingLink>();
    this->portMapping->session = this;
    this->info.portMapping = SessionInfo::PortMapping::Pending;
    this->StartPortMappingLocked();
}

void Session::StartPortMappingLocked(void)
{
    std::shared_ptr<PortMappingLink> link = this->portMapping;
    bool idle = false;
    if (!link || !link->running.compare_exchange_strong(idle, true))
    {
        return;
    }
    this->lastPortMapping = now_ms();
    uint16_t port = this->info.port;

    std::thread([link, port]() {
        PortMapper::Result result = link->mapper.Map(port);

        // Leave clears the link's session under its mutex, so while it's held
        // the session either is still here or has let the mapping go
        std::unique_lock<std::mutex> linkLock(link->mutex);
        Session* session = link->session;
        if (session == nullptr)
        {
            link->running = false;
            linkLock.unlock();
            link->mapper.Unmap();
            return;
        }
        session->PortMapped(port, result);
        link->running = false;
    }).detach();
}

void Session::PortMapped(uint16_t port, const PortMapper::Result& result)
{
    std::vector<Event> events;
    {
        std::lock_guard<std::mutex> lock(this->mutex);
        bool wasMapped = this->info.portMapping == SessionInfo::PortMapping::Mapped;
        this->info.portMapping        = result.mapped ? SessionInfo::PortMapping::Mapped : SessionInfo::PortMapping::Failed;
        this->info.portMappingMethod  = result.method;
        this->info.publicAddress      = result.publicAddress;
        this->info.portMappingMessage = result.message;
        if (result.mapped && !wasMapped)
        {
            events.push_back({EventType::Message, "The router forwards UDP port " + std::to_string(port) + " (" + result.method + ")", {}});
        }
        else if (!result.mapped)
        {
            events.push_back({EventType::Message, "Couldn't get the router to forward the port: " + result.message, {}});
        }
        events.push_back({EventType::StateChanged, "", {}});
    }
    this->Emit(events);
}

SessionInfo Session::GetInfo(void)
{
    std::lock_guard<std::mutex> lock(this->mutex);
    SessionInfo info = this->info;
    info.inputBy.clear();
    if (this->gameRunning)
    {
        for (auto& [player, stream] : this->streams)
        {
            info.inputBy[player] = stream.authority;
        }
    }
    // (a guest knows how much of the game, or of a state, it has before the host does)
    if (!info.isHost && (this->download.active || this->stateDownload.active))
    {
        for (PlayerInfo& player : info.players)
        {
            if (player.id == info.myId)
            {
                player.receiving = std::max(this->download.active ? this->download.percent : this->stateDownload.percent, 0);
            }
        }
    }
    return info;
}

void Session::SetGameData(std::vector<uint8_t> data)
{
    std::vector<Event> events;
    {
        std::lock_guard<std::mutex> lock(this->mutex);
        if (!this->info.isHost || this->ended)
        {
            return;
        }

        this->gameData = data.size() <= MaxGameBytes ? std::move(data) : std::vector<uint8_t>();
        this->gameParts.assign(game_parts(this->gameData.size()), GamePart());
        this->info.gameSize = static_cast<uint32_t>(this->gameData.size());

        // the guests who are waiting for the game get these from the start
        this->uploads.clear();
        for (PlayerInfo& player : this->info.players)
        {
            player.receiving = -1;
        }
        for (uint8_t player : this->lackingGame)
        {
            this->StartUploadLocked(player, events);
        }
        this->BroadcastLocked(this->BuildStateLocked());
    }
    this->Emit(events);
}

std::vector<uint8_t> Session::TakeReceivedGame(void)
{
    std::lock_guard<std::mutex> lock(this->mutex);
    return std::move(this->receivedGame);
}

void Session::SetModsData(std::vector<uint8_t> data)
{
    // (an MD5 of a big package takes a moment; it's worked out before taking the lock)
    if (data.size() > MaxModsBytes)
    {
        data.clear();
    }
    Md5 md5;
    md5.Update(data.data(), data.size());
    std::string hash = md5.Final();

    {
        std::lock_guard<std::mutex> lock(this->mutex);
        if (!this->info.isHost || this->ended || this->info.playing)
        {
            return;
        }
        this->modsUpload      = ModsUpload();
        this->modsUpload.id   = ++this->modsSeq;
        this->modsUpload.data = std::move(data);
        this->modsUpload.md5  = hash;
        this->modsUpload.parts.assign(game_parts(this->modsUpload.data.size()), GamePart());
        for (auto& [player, peer] : this->playerPeers)
        {
            this->StartModsUploadLocked(player);
        }
        this->SendModsPartsLocked();
    }
    this->Emit(EventType::StateChanged);
}

std::vector<uint8_t> Session::ModsData(void)
{
    std::lock_guard<std::mutex> lock(this->mutex);
    return this->info.isHost ? this->modsUpload.data : this->modsData;
}

uint64_t Session::GameSeed(void)
{
    std::lock_guard<std::mutex> lock(this->mutex);
    return this->gameSeed;
}

void Session::SetHasGame(bool hasGame, const LocalInfo& plugins)
{
    std::lock_guard<std::mutex> lock(this->mutex);
    if (this->info.isHost || this->hostPeer == InvalidPeer)
    {
        return;
    }

    this->hasGameHere = hasGame;
    if (hasGame)
    {
        this->download = Download();
    }

    PacketWriter message;
    message.U8(MsgStatus)
        .U8(hasGame ? 1 : 0)
        .String(plugins.rspPlugin)
        .String(plugins.gfxPlugin)
        .String(plugins.rollbackProblem);
    this->transport.Send(this->hostPeer, Channel::Control, message.Data());
}

void Session::SetPorts(uint8_t player, uint8_t ports)
{
    {
        std::lock_guard<std::mutex> lock(this->mutex);
        if (!this->info.isHost || this->info.playing)
        {
            return;
        }

        PlayerInfo* target = this->FindPlayerLocked(player);
        if (target == nullptr)
        {
            return;
        }

        ports &= 0x0F;
        for (PlayerInfo& other : this->info.players)
        {
            if (other.id != player)
            {
                other.ports &= ~ports;
            }
        }
        target->ports = ports;
        this->ApplyLagLocked();

        // a spectator can't be the authority (see SetMode)
        const PlayerInfo* authority = this->info.Find(this->info.authorityPlayer);
        if (this->info.authorityPlayer != HostPlayer && (authority == nullptr || authority->ports == 0))
        {
            this->info.authorityPlayer = HostPlayer;
        }

        this->BroadcastLocked(this->BuildStateLocked());
    }
    this->Emit(EventType::StateChanged);
}

void Session::SetLag(std::optional<uint8_t> lag)
{
    {
        std::lock_guard<std::mutex> lock(this->mutex);
        if (!this->info.isHost || this->ended || !OwnersWrite(this->info.mode))
        {
            return;
        }
        if (lag)
        {
            *lag = std::min(*lag, MaxLag);
        }
        this->info.manualLag = lag;
        this->ApplyLagLocked();
        this->BroadcastLocked(this->BuildStateLocked());
    }
    this->Emit(EventType::StateChanged);
}

// Keep the setting across mode and port changes. Only the effective delay
// of each controller owner goes on the wire, as it did before.
void Session::ApplyLagLocked(void)
{
    for (PlayerInfo& player : this->info.players)
    {
        player.lag = OwnersWrite(this->info.mode) && player.ports != 0
                         ? this->info.manualLag.value_or(this->lagStates[player.id].automatic)
                         : 0;
    }
}

void LagState::Update(uint8_t needed, bool autoLockstep)
{
    // An uneven workload can run smoothly at two frames yet stall every
    // other VI at one. If a reduction is reversed at the very next check,
    // wait about 15 seconds before trying that same delay again.
    if (needed > automatic)
    {
        retryChecks = autoLockstep && justLowered && needed == automatic + 1 ? 15 : 0;
        automatic = needed;
        lowerChecks = 0;
        justLowered = false;
        return;
    }

    justLowered = false;
    if (!autoLockstep || needed + 1 < automatic)
    {
        retryChecks = 0;
    }
    else if (retryChecks > 0)
    {
        retryChecks--;
    }

    lowerChecks = needed < automatic ? lowerChecks + 1 : 0;
    if (lowerChecks >= 3 && retryChecks == 0)
    {
        automatic--;
        lowerChecks = 0;
        justLowered = autoLockstep;
    }
}

void Session::AdjustLagLocked(void)
{
    // The host sets every player's lag (their input delay in Lockstep and
    // Rollback) about once a second, from how early each player's input
    // actually reaches each other player (see MeasureMarginLocked), so it
    // doesn't depend on the ping, the frame rate or the speed limiter.
    //
    // Between two players A and B, A's margin for B's input plus B's margin
    // for A's input (both without the lag) is minus the round trip between
    // them in frames: running ahead of the other moves one margin down by as
    // much as it moves the other up, and a connection slower one way than
    // the other only shifts where they meet.
    //
    // - Lockstep: one lag for everyone. Input that arrives while a machine
    //   would have been idle anyway, waiting for its next frame, costs it
    //   nothing, so each pair needs half its round trip minus both machines'
    //   idle part of a frame (see SampleFrameLocked); the lag is what the
    //   pair that needs the most needs. (Without the speed limiter there's
    //   no idle time.)
    // - Rollback: every player's base lag is half the largest round trip
    //   between two players, less as many frames of the others' input as
    //   their machine can guess, which is as many as it can re-run in a
    //   frame's spare time: a faster machine gets a lower lag.
    //
    // The lag goes up at once when the network gets slower, and down one
    // frame at a time, only after a few checks in a row say it can, so it
    // doesn't flap. Each step costs a repeated or skipped input frame.

    if (!OwnersWrite(this->info.mode))
    {
        return;
    }

    auto hideOf = [this](uint8_t id) -> uint8_t {
        if (id == this->info.myId)
        {
            return this->hide;
        }
        auto it = this->syncReports.find(id);
        return it != this->syncReports.end() ? it->second.hide : 0;
    };
    auto idleOf = [this](uint8_t id) -> double {
        if (id == this->info.myId)
        {
            return this->idle;
        }
        auto it = this->syncReports.find(id);
        return it != this->syncReports.end() ? it->second.idle : 0.0;
    };
    // a player's margin for another's input, if it's been measured
    auto marginOf = [this](uint8_t of, uint8_t player, double* margin) {
        if (of == this->info.myId)
        {
            auto it = this->margins.find(player);
            if (it == this->margins.end() || it->second.samples < MarginSamples)
            {
                return false;
            }
            *margin = it->second.value;
            return true;
        }
        auto it = this->syncReports.find(of);
        if (it == this->syncReports.end())
        {
            return false;
        }
        auto m = it->second.margins.find(player);
        if (m == it->second.margins.end())
        {
            return false;
        }
        *margin = m->second;
        return true;
    };

    // the largest round trip between two players with controllers, in
    // frames, and the lag the pair that needs the most needs in Lockstep
    bool measured = false;
    double roundTrip = 0.0;
    double lockstepFrames = 0.0;
    for (const PlayerInfo& a : this->info.players)
    {
        for (const PlayerInfo& b : this->info.players)
        {
            double ab, ba;
            if (a.id < b.id && a.ports != 0 && b.ports != 0 && marginOf(a.id, b.id, &ab) && marginOf(b.id, a.id, &ba))
            {
                double trip  = -(ab + ba);
                double lock  = (trip - idleOf(a.id) - idleOf(b.id)) / 2.0;
                roundTrip      = measured ? std::max(roundTrip, trip) : trip;
                lockstepFrames = measured ? std::max(lockstepFrames, lock) : lock;
                measured = true;
            }
        }
    }
    if (!measured || !this->gameRunning)
    {
        return;
    }

    for (PlayerInfo& player : this->info.players)
    {
        LagState& state = this->lagStates[player.id];
        if (player.ports == 0)
        {
            state = LagState{state.automatic};
            continue;
        }

        double frames = this->info.mode == Mode::Rollback ? roundTrip / 2.0 - hideOf(player.id) : lockstepFrames;
        uint8_t needed = static_cast<uint8_t>(std::clamp<double>(std::ceil(frames - 0.1), 0.0, MaxLag));

        state.Update(needed, this->info.mode == Mode::Lockstep && !this->info.manualLag);
    }
    this->ApplyLagLocked();

    // players who left
    for (auto it = this->lagStates.begin(); it != this->lagStates.end();)
    {
        it = this->info.Find(it->first) == nullptr ? this->lagStates.erase(it) : std::next(it);
    }
}

bool Session::CanRollback(std::string& reason)
{
    std::lock_guard<std::mutex> lock(this->mutex);
    return this->CanRollbackLocked(reason);
}

bool Session::CanRollbackLocked(std::string& reason)
{
    for (const PlayerInfo& player : this->info.players)
    {
        if (!player.rollbackProblem.empty())
        {
            reason = "Rollback isn't available: " + player.name + "'s " + player.rollbackProblem;
            return false;
        }
    }
    return true;
}

bool Session::SetMode(Mode mode, uint8_t authorityPlayer, std::string& error)
{
    {
        std::lock_guard<std::mutex> lock(this->mutex);
        if (!this->info.isHost)
        {
            error = "Only the host can change the mode";
            return false;
        }
        if (mode == Mode::Rollback && !this->CanRollbackLocked(error))
        {
            return false;
        }

        const PlayerInfo* authority = this->FindPlayerLocked(authorityPlayer);
        if (authority == nullptr)
        {
            authorityPlayer = HostPlayer;
        }
        else if (authorityPlayer != HostPlayer && authority->ports == 0)
        {
            // a spectator can close their game at any time (it only ends the
            // game for them), and everyone would wait for the frames they write
            if (mode == Mode::Authority)
            {
                error = authority->name + " is spectating, so they can't write everyone's input";
                return false;
            }
            authorityPlayer = HostPlayer;
        }

        bool golfStarts = mode == Mode::Golf && this->info.mode != Mode::Golf;
        this->info.mode            = mode;
        this->info.authorityPlayer = authorityPlayer;
        this->ApplyLagLocked();

        if (this->gameRunning)
        {
            // the host changes the speed only in Lockstep (see RequestPacing);
            // the other modes run at 100% with the speed limiter on
            if (mode != Mode::Lockstep && (this->pacingSpeed != 100 || !this->pacingLimiter))
            {
                this->pacingSpeed   = 100;
                this->pacingLimiter = true;
                this->SendPacingLocked();
            }
            if (golfStarts)
            {
                // golf starts with the host holding every stream; from then on,
                // whoever plays takes it
                for (auto& [player, stream] : this->streams)
                {
                    if (stream.authority == HostPlayer)
                    {
                        continue;
                    }
                    PacketWriter request;
                    request.U8(MsgRequestAuthority).U8(player).U8(HostPlayer);
                    this->SendToPlayerLocked(stream.authority, Channel::Control, request.Data());
                }
            }
            this->EnforceModeLocked(true);
        }

        this->BroadcastLocked(this->BuildStateLocked());
    }
    this->condition.notify_all();
    this->Emit(EventType::StateChanged);
    return true;
}

bool Session::CanStart(std::string& reason)
{
    std::lock_guard<std::mutex> lock(this->mutex);

    if (!this->info.isHost)
    {
        reason = "Only the host can start the game";
        return false;
    }
    if (this->info.playing)
    {
        reason = "The game is already running";
        return false;
    }

    const PlayerInfo* host = this->info.Find(HostPlayer);
    bool anyPorts = false;
    for (const PlayerInfo& player : this->info.players)
    {
        anyPorts = anyPorts || player.ports != 0;
        if (!player.hasGame)
        {
            reason = player.name + (player.receiving >= 0 ? " is still receiving the game" : " doesn't have the game");
            return false;
        }
        if (player.version != host->version)
        {
            reason = player.name + " runs a different version of RMG (" + player.version + ")";
            return false;
        }
        // everyone runs the host's Game Mods
        if (this->modsUpload.id != 0 && player.id != HostPlayer && this->modsUpload.done.count(player.id) == 0)
        {
            reason = player.name + (this->modsUpload.failed.count(player.id) != 0 ? " couldn't receive the game's Game Mods"
                                                                                    : " is still receiving the game's Game Mods");
            return false;
        }
    }

    if (!anyPorts)
    {
        reason = "No one has a controller port";
        return false;
    }

    if (this->info.mode == Mode::Rollback && !this->CanRollbackLocked(reason))
    {
        return false;
    }

    return true;
}

bool Session::Start(const std::vector<uint8_t>& cheats, std::string& error)
{
    if (!this->CanStart(error))
    {
        return false;
    }

    Event event{EventType::GameStarting, "", cheats};
    {
        std::lock_guard<std::mutex> lock(this->mutex);

        uint8_t owners[4] = {NoPlayer, NoPlayer, NoPlayer, NoPlayer};
        for (const PlayerInfo& player : this->info.players)
        {
            for (int port : ports_of(player.ports))
            {
                owners[port] = player.id;
            }
        }

        // who writes each stream at first
        std::map<uint8_t, uint8_t> authorities;
        for (int i = 0; i < 4; i++)
        {
            if (owners[i] == NoPlayer)
            {
                continue;
            }
            switch (this->info.mode)
            {
            case Mode::Lockstep:
            case Mode::Rollback:
                authorities[owners[i]] = owners[i];
                break;
            case Mode::Authority:
                authorities[owners[i]] = this->info.authorityPlayer;
                break;
            case Mode::Golf:
                authorities[owners[i]] = HostPlayer;
                break;
            }
        }


        this->info.paused = false;
        this->StartGameLocked(this->info.mode, owners, authorities);
        std::random_device device;
        this->gameSeed = (static_cast<uint64_t>(device()) << 32) ^ device();

        PacketWriter message;
        message.U8(MsgStart).Bytes(cheats).U8(static_cast<uint8_t>(this->info.mode));
        for (int i = 0; i < 4; i++)
        {
            message.U8(owners[i]);
        }
        message.U8(static_cast<uint8_t>(authorities.size()));
        for (auto& [player, authority] : authorities)
        {
            message.U8(player).U8(authority);
        }
        message.U32(static_cast<uint32_t>(this->gameSeed)).U32(static_cast<uint32_t>(this->gameSeed >> 32));
        this->BroadcastLocked(message.Data());
        this->BroadcastLocked(this->BuildStateLocked());
    }

    this->Emit({event});
    return true;
}

void Session::SetPaused(bool paused)
{
    std::vector<Event> events;
    {
        std::lock_guard<std::mutex> lock(this->mutex);
        if (this->ended || !this->info.playing || this->info.paused == paused)
        {
            return;
        }

        if (this->info.isHost)
        {
            std::string by = this->PlayerNameLocked(HostPlayer);
            PacketWriter message;
            message.U8(MsgPause).U8(paused ? 1 : 0).String(by);
            this->BroadcastLocked(message.Data());
            this->ApplyPauseLocked(paused, by, events);
        }
        else if (this->hostPeer != InvalidPeer)
        {
            PacketWriter message;
            message.U8(MsgPause).U8(paused ? 1 : 0);
            this->transport.Send(this->hostPeer, Channel::Control, message.Data());
        }
    }
    this->condition.notify_all();
    this->Emit(events);
}

const m64p_netplay_new_callbacks* Session::GetCallbacks(void)
{
    return &this->callbacks;
}

void Session::GameStopped(void)
{
    std::vector<Event> events;
    {
        std::lock_guard<std::mutex> lock(this->mutex);
        if (!this->info.playing)
        {
            return;
        }
        this->StopGameLocked(this->PlayerNameLocked(this->info.myId) + " stopped the game", events);
    }
    this->condition.notify_all();
    events.push_back({EventType::StateChanged, "", {}});
    this->Emit(events);
}

void Session::StopGameLocked(const std::string& reason, std::vector<Event>& events)
{
    const PlayerInfo* me = this->info.Find(this->info.myId);
    bool hasPorts = me != nullptr && me->ports != 0 && this->streams.count(this->info.myId) != 0;

    // a spectator closing their game only affects them
    if (hasPorts || this->info.isHost)
    {
        PacketWriter message;
        message.U8(MsgGameEnded).String(reason);
        if (this->info.isHost)
        {
            this->BroadcastLocked(message.Data());
        }
        else if (this->hostPeer != InvalidPeer)
        {
            this->transport.Send(this->hostPeer, Channel::Control, message.Data());
        }
    }

    this->EndGameLocked(events);
    if (this->info.isHost)
    {
        this->BroadcastLocked(this->BuildStateLocked());
    }
}

void Session::SetStateDumpDirectory(const std::string& directory)
{
    std::lock_guard<std::mutex> lock(this->mutex);
    this->dumpDirectory = directory;
}

//
// Network handlers
//

void Session::OnConnected(PeerId peer)
{
    std::lock_guard<std::mutex> lock(this->mutex);

    if (this->info.isHost)
    {
        // wait for the guest to say hello
        return;
    }

    this->hostPeer = peer;

    PacketWriter message;
    message.U8(MsgHello)
        .U32(ProtocolVersion)
        .String(this->local.name)
        .String(this->local.version)
        .String(this->local.rspPlugin)
        .String(this->local.gfxPlugin)
        .String(this->local.rollbackProblem);
    this->transport.Send(peer, Channel::Control, message.Data());
}

void Session::OnDisconnected(PeerId peer)
{
    std::vector<Event> events;
    {
        std::lock_guard<std::mutex> lock(this->mutex);
        if (this->ended)
        {
            return;
        }

        if (!this->info.isHost)
        {
            // lost the host (or never reached it)
            this->ended = true;
            this->EndGameLocked(events);
            events.push_back({EventType::Ended,
                              this->info.connected ? "Lost the connection to the host" : "Couldn't connect to the host", {}});
        }
        else
        {
            auto it = this->peerPlayers.find(peer);
            if (it == this->peerPlayers.end())
            {
                return;
            }

            uint8_t player = it->second;
            std::string name = this->PlayerNameLocked(player);
            this->peerPlayers.erase(it);
            this->playerPeers.erase(player);
            this->acks.erase(player);
            this->lastFramesSent.erase(peer);
            // (sending them the game stops)
            this->uploads.erase(player);
            this->lackingGame.erase(player);

            if (this->info.authorityPlayer == player)
            {
                this->info.authorityPlayer = HostPlayer;
            }

            bool hadStream = this->gameRunning && this->streams.count(player) != 0;
            if (this->gameRunning)
            {
                // the host takes over whatever the player was writing
                for (auto& [streamPlayer, stream] : this->streams)
                {
                    if (stream.player == player)
                    {
                        // their controller stays plugged in, idle
                        std::fill(stream.latest.begin(), stream.latest.end(), 0);
                    }
                    this->TakeOverLocked(stream, player);
                }
            }

            this->info.players.erase(std::remove_if(this->info.players.begin(), this->info.players.end(),
                                                    [player](const PlayerInfo& p) { return p.id == player; }),
                                     this->info.players.end());
            // a state on its way doesn't wait for them anymore
            this->stateUpload.to.erase(player);
            this->modsUpload.to.erase(player);
            this->modsUpload.done.erase(player);
            this->modsUpload.failed.erase(player);
            this->CheckStateUploadLocked(events);
            this->BroadcastLocked(this->BuildStateLocked());
            if (this->gameRunning)
            {
                this->SendFramesLocked();
            }

            events.push_back({EventType::Message, hadStream ? name + " left; their controller is idle now" : name + " left", {}});
            events.push_back({EventType::StateChanged, "", {}});
        }
    }
    this->condition.notify_all();
    this->Emit(events);
}

void Session::OnReceived(PeerId peer, Channel channel, const uint8_t* data, size_t size)
{
    std::vector<Event> events;

    try
    {
        PacketReader reader(data, size);
        uint8_t type = reader.U8();

        if (type == MsgFrames)
        {
            this->HandleFrames(peer, reader);
            return;
        }
        if (type == MsgInputUpdate)
        {
            this->HandleInputUpdate(peer, reader);
            return;
        }
        if (type == MsgHashes)
        {
            this->HandleHashes(peer, reader);
            return;
        }

        std::lock_guard<std::mutex> lock(this->mutex);
        if (this->ended)
        {
            return;
        }

        if (this->info.isHost)
        {
            this->HandleHostMessage(peer, type, reader, events);
        }
        else if (peer == this->hostPeer)
        {
            this->HandleGuestMessage(type, reader, events);
        }
    }
    catch (const std::exception&)
    {
        // a malformed message; ignore it
    }

    this->condition.notify_all();
    this->Emit(events);
}

void Session::HandleHostMessage(PeerId peer, uint8_t type, PacketReader& reader, std::vector<Event>& events)
{
    auto known = this->peerPlayers.find(peer);

    if (type == MsgHello)
    {
        if (known != this->peerPlayers.end())
        {
            return;
        }

        uint32_t protocol = reader.U32();

        auto reject = [&](const std::string& reason) {
            PacketWriter message;
            message.U8(MsgReject).String(reason);
            this->transport.Send(peer, Channel::Control, message.Data());
            this->transport.Disconnect(peer);
        };

        // check the version before reading anything else, since the rest can differ
        if (protocol != ProtocolVersion)
        {
            reject("The host runs a different version of netplay (protocol " + std::to_string(ProtocolVersion) +
                   ", yours is " + std::to_string(protocol) + ")");
            return;
        }

        PlayerInfo player;
        player.name            = reader.String();
        player.version         = reader.String();
        player.rspPlugin       = reader.String();
        player.gfxPlugin       = reader.String();
        player.rollbackProblem = reader.String();

        if (this->info.playing)
        {
            reject("The game has already started");
            return;
        }
        if (static_cast<int>(this->info.players.size()) >= MaxPlayers || this->nextPlayerId == NoPlayer)
        {
            reject("The session is full");
            return;
        }

        player.id = this->nextPlayerId++;
        if (player.name.empty())
        {
            player.name = "Player " + std::to_string(player.id + 1);
        }

        // the first free port, or spectate
        uint8_t used = 0;
        for (const PlayerInfo& other : this->info.players)
        {
            used |= other.ports;
        }
        for (int i = 0; i < 4; i++)
        {
            if (!(used & (1 << i)))
            {
                player.ports = static_cast<uint8_t>(1 << i);
                break;
            }
        }

        // Start with the host's automatic estimate, even if the host chose a fixed lag.
        this->lagStates[player.id] = LagState{this->lagStates[HostPlayer].automatic};
        this->info.players.push_back(player);
        this->ApplyLagLocked();
        this->peerPlayers[peer]      = player.id;
        this->playerPeers[player.id] = peer;

        PacketWriter welcome;
        welcome.U8(MsgWelcome).U8(player.id);
        this->transport.Send(peer, Channel::Control, welcome.Data());
        // everyone gets the host's Game Mods
        if (this->modsUpload.id != 0)
        {
            this->StartModsUploadLocked(player.id);
            this->SendModsPartsLocked();
        }

        this->BroadcastLocked(this->BuildStateLocked());
        events.push_back({EventType::Message, player.name + " joined", {}});
        events.push_back({EventType::StateChanged, "", {}});
        return;
    }

    if (known == this->peerPlayers.end())
    {
        return;
    }
    uint8_t playerId = known->second;
    PlayerInfo* player = this->FindPlayerLocked(playerId);
    if (player == nullptr)
    {
        return;
    }

    switch (type)
    {
    case MsgStatus:
        player->hasGame         = reader.U8() != 0;
        player->rspPlugin       = reader.String();
        player->gfxPlugin       = reader.String();
        player->rollbackProblem = reader.String();
        // a guest who doesn't have the game gets it now (once)
        if (player->hasGame)
        {
            this->lackingGame.erase(playerId);
            this->uploads.erase(playerId);
            player->receiving = -1;
        }
        else if (this->lackingGame.insert(playerId).second)
        {
            this->StartUploadLocked(playerId, events);
        }
        this->BroadcastLocked(this->BuildStateLocked());
        events.push_back({EventType::StateChanged, "", {}});
        break;

    case MsgGameAck:
    {
        uint32_t id    = reader.U32();
        uint32_t count = reader.U32();
        auto it = this->uploads.find(playerId);
        if (it == this->uploads.end() || it->second.id != id || count <= it->second.acked || count > it->second.sent)
        {
            break;
        }
        it->second.acked = count;
        uint32_t parts = static_cast<uint32_t>(this->gameParts.size());
        player->receiving = static_cast<int>(static_cast<uint64_t>(count) * 100 / parts);
        if (count == parts)
        {
            events.push_back({EventType::Message, "Sent the game to " + player->name, {}});
        }
        this->SendGamePartsLocked();
        break;
    }

    case MsgModsAck:
    {
        uint32_t id    = reader.U32();
        uint32_t count = reader.U32();
        auto it = this->modsUpload.to.find(playerId);
        uint32_t parts = static_cast<uint32_t>(this->modsUpload.parts.size());
        if (id != this->modsUpload.id || it == this->modsUpload.to.end())
        {
            break;
        }
        if (count == ModsFailed)
        {
            this->modsUpload.to.erase(it);
            this->modsUpload.failed.insert(playerId);
            events.push_back({EventType::Message, player->name + " couldn't receive the game's Game Mods", {}});
            events.push_back({EventType::StateChanged, "", {}});
            break;
        }
        if (count > it->second.sent || count < it->second.acked)
        {
            break;
        }
        it->second.acked = count;
        if (count == parts)
        {
            this->modsUpload.to.erase(it);
            this->modsUpload.done.insert(playerId);
            events.push_back({EventType::StateChanged, "", {}});
        }
        this->SendModsPartsLocked();
        break;
    }

    case MsgStateAck:
    {
        uint32_t id    = reader.U32();
        uint32_t count = reader.U32();
        auto it = this->stateUpload.to.find(playerId);
        uint32_t parts = static_cast<uint32_t>(this->stateUpload.parts.size());
        if (id != this->stateUpload.id || it == this->stateUpload.to.end() || count <= it->second.acked || count > parts)
        {
            break;
        }
        it->second.acked  = count;
        player->receiving = static_cast<int>(static_cast<uint64_t>(count) * 100 / parts);
        if (count == parts)
        {
            this->stateUpload.to.erase(it);
            player->receiving = -1;
        }
        this->SendStatePartsLocked();
        this->CheckStateUploadLocked(events);
        break;
    }

    case MsgPortInfo:
    {
        uint8_t count = reader.U8();
        std::vector<uint8_t> plugins;
        for (uint8_t i = 0; i < count; i++)
        {
            plugins.push_back(reader.U8());
        }
        this->portPlugins[playerId] = plugins;
        break;
    }

    case MsgGameEnded:
    {
        std::string reason = reader.String();
        if (this->info.playing)
        {
            PacketWriter message;
            message.U8(MsgGameEnded).String(reason);
            this->BroadcastLocked(message.Data());
            this->EndGameLocked(events);
            this->BroadcastLocked(this->BuildStateLocked());
            events.push_back({EventType::GameEnded, reason, {}});
            events.push_back({EventType::StateChanged, "", {}});
        }
        break;
    }

    case MsgDelegate:
    {
        uint8_t streamPlayer = reader.U8();
        uint8_t to           = reader.U8();
        uint32_t from        = reader.U32();
        auto it = this->streams.find(streamPlayer);
        // only the current authority can hand a stream over; anything else is stale
        if (!this->gameRunning || it == this->streams.end() || it->second.authority != playerId)
        {
            break;
        }
        if (to != HostPlayer && this->playerPeers.count(to) == 0)
        {
            to = HostPlayer; // handed to someone who just left
        }
        PacketWriter message;
        message.U8(MsgDelegate).U8(streamPlayer).U8(to).U32(from);
        this->BroadcastLocked(message.Data(), playerId);
        this->ApplyDelegateLocked(it->second, to, from);
        // the sender learns about a replacement authority too
        if (to == HostPlayer)
        {
            this->SendToPlayerLocked(playerId, Channel::Control, message.Data());
        }
        events.push_back({EventType::StateChanged, "", {}});
        break;
    }

    case MsgEvent:
    {
        uint8_t streamPlayer = reader.U8();
        uint8_t port         = reader.U8();
        uint8_t event        = reader.U8();
        auto it = this->streams.find(streamPlayer);
        if (this->gameRunning && it != this->streams.end() && port < it->second.ports.size() && event != 0)
        {
            this->RouteEventLocked(it->second, port, event);
        }
        break;
    }

    case MsgNewMessage:
    {
        // a guest's plugin sent it: the host numbers it
        std::vector<uint8_t> data = reader.Bytes();
        Stream* stream = this->MessageStreamLocked();
        if (this->gameRunning && stream != nullptr && data.size() <= M64P_NETPLAY_NEW_MAX_MESSAGE)
        {
            this->AddMessageLocked(*stream, std::move(data));
        }
        break;
    }

    case MsgMessage:
    {
        // an authority that handed the stream over sent it back (one that's
        // in a final frame already is done with)
        uint8_t streamPlayer = reader.U8();
        uint32_t seq         = reader.U32();
        auto it = this->streams.find(streamPlayer);
        if (this->gameRunning && it != this->streams.end() && this->inflightMessages.count(seq) != 0)
        {
            this->RouteMessageLocked(it->second, seq);
        }
        break;
    }


    case MsgPause:
    {
        bool paused = reader.U8() != 0;
        if (this->info.playing && this->info.paused != paused)
        {
            PacketWriter message;
            message.U8(MsgPause).U8(paused ? 1 : 0).String(player->name);
            this->BroadcastLocked(message.Data());
            this->ApplyPauseLocked(paused, player->name, events);
        }
        break;
    }

    default:
        break;
    }
}

void Session::HandleGuestMessage(uint8_t type, PacketReader& reader, std::vector<Event>& events)
{
    switch (type)
    {
    case MsgWelcome:
        this->info.myId      = reader.U8();
        this->info.connected = true;
        events.push_back({EventType::Connected, "", {}});
        break;

    case MsgReject:
        this->ended = true;
        events.push_back({EventType::Ended, reader.String(), {}});
        break;

    case MsgState:
    {
        SessionInfo state;
        state.connected       = this->info.connected;
        state.isHost          = false;
        state.myId            = this->info.myId;
        state.gameName        = reader.String();
        state.gameMD5         = reader.String();
        state.gameSize        = reader.U32();
        state.playing         = reader.U8() != 0;
        state.mode            = static_cast<Mode>(reader.U8());
        state.authorityPlayer = reader.U8();
        state.golfMask        = reader.U32();
        uint8_t count         = reader.U8();
        for (uint8_t i = 0; i < count; i++)
        {
            PlayerInfo player;
            player.id              = reader.U8();
            player.name            = reader.String();
            player.ports           = reader.U8();
            player.lag             = reader.U8();
            player.ping            = reader.U16();
            player.hasGame         = reader.U8() != 0;
            uint8_t receiving      = reader.U8();
            player.receiving       = receiving <= 100 ? receiving : -1;
            player.version         = reader.String();
            player.rspPlugin       = reader.String();
            player.gfxPlugin       = reader.String();
            player.rollbackProblem = reader.String();
            state.players.push_back(player);
        }

        // whether a game runs here, and whether it's paused, is decided by
        // the Start, GameEnded and Pause messages
        state.playing  = this->info.playing;
        state.paused   = this->info.paused;
        state.pausedBy = this->info.pausedBy;
        state.desyncs  = this->info.desyncs;
        state.rollback = this->info.rollback;

        // a player who left keeps their controller plugged in, idle
        if (this->gameRunning)
        {
            for (auto& [player, stream] : this->streams)
            {
                if (state.Find(player) == nullptr)
                {
                    std::fill(stream.latest.begin(), stream.latest.end(), 0);
                }
            }
        }

        this->info = state;
        events.push_back({EventType::StateChanged, "", {}});
        break;
    }

    case MsgStart:
    {
        std::vector<uint8_t> cheats = reader.Bytes();
        Mode mode = static_cast<Mode>(reader.U8());
        uint8_t owners[4];
        for (int i = 0; i < 4; i++)
        {
            owners[i] = reader.U8();
        }
        std::map<uint8_t, uint8_t> authorities;
        uint8_t count = reader.U8();
        for (uint8_t i = 0; i < count; i++)
        {
            uint8_t player = reader.U8();
            authorities[player] = reader.U8();
        }
        uint64_t seed  = reader.U32();
        this->gameSeed = seed | static_cast<uint64_t>(reader.U32()) << 32;
        this->info.paused = false;
        this->StartGameLocked(mode, owners, authorities);
        events.push_back({EventType::GameStarting, "", cheats});
        break;
    }

    case MsgSync:
    {
        int kind = reader.U8();
        this->syncData[kind] = reader.Bytes();
        break;
    }

    case MsgPortTable:
        for (int i = 0; i < 4; i++)
        {
            this->portTable[i].present = reader.U8();
            this->portTable[i].plugin  = reader.U8();
        }
        this->hasPortTable = true;
        break;

    case MsgGameEnded:
    {
        std::string reason = reader.String();
        if (this->info.playing)
        {
            this->EndGameLocked(events);
            events.push_back({EventType::GameEnded, reason, {}});
        }
        break;
    }

    case MsgEnd:
        this->ended = true;
        this->EndGameLocked(events);
        events.push_back({EventType::Ended, reader.String(), {}});
        break;

    case MsgRequestAuthority:
    {
        uint8_t streamPlayer = reader.U8();
        uint8_t to           = reader.U8();
        auto it = this->streams.find(streamPlayer);
        if (this->gameRunning && it != this->streams.end() && it->second.authority == this->info.myId && to != this->info.myId)
        {
            this->DelegateLocked(it->second, to);
            events.push_back({EventType::StateChanged, "", {}});
        }
        break;
    }

    case MsgDelegate:
    {
        uint8_t streamPlayer = reader.U8();
        uint8_t to           = reader.U8();
        uint32_t from        = reader.U32();
        auto it = this->streams.find(streamPlayer);
        if (this->gameRunning && it != this->streams.end())
        {
            this->ApplyDelegateLocked(it->second, to, from);
            events.push_back({EventType::StateChanged, "", {}});
        }
        break;
    }

    case MsgPause:
    {
        bool paused = reader.U8() != 0;
        std::string by = reader.String();
        if (this->info.playing)
        {
            this->ApplyPauseLocked(paused, by, events);
        }
        break;
    }

    case MsgEvent:
    {
        uint8_t streamPlayer = reader.U8();
        uint8_t port         = reader.U8();
        uint8_t event        = reader.U8();
        auto it = this->streams.find(streamPlayer);
        if (this->gameRunning && it != this->streams.end() && port < it->second.ports.size() && event != 0)
        {
            this->RouteEventLocked(it->second, port, event);
        }
        break;
    }

    case MsgMessage:
    {
        uint8_t streamPlayer = reader.U8();
        uint32_t seq         = reader.U32();
        auto it = this->streams.find(streamPlayer);
        if (this->gameRunning && it != this->streams.end() && seq != 0)
        {
            this->RouteMessageLocked(it->second, seq);
        }
        break;
    }

    case MsgMessageBody:
    {
        uint32_t seq              = reader.U32();
        auto kind                 = static_cast<MessageKind>(reader.U8());
        std::vector<uint8_t> data = reader.Bytes();
        if (this->gameRunning && seq != 0 && data.size() <= M64P_NETPLAY_NEW_MAX_MESSAGE)
        {
            if (kind == MessageKind::Pacing)
            {
                this->pacingMessages.insert(seq);
            }
            else if (kind == MessageKind::LoadState && data.size() == 4)
            {
                this->stateMessages[seq] = PacketReader(data.data(), data.size()).U32();
            }
            this->messageBodies[seq] = std::move(data);
            // frames that arrived before it are complete now
            for (auto& [player, stream] : this->streams)
            {
                this->AdvanceLocked(stream);
            }
        }
        break;
    }

    case MsgGameInfo:
    {
        uint32_t id      = reader.U32();
        std::string md5  = reader.String();
        uint32_t size    = reader.U32();
        uint32_t partSize = reader.U32();
        // only the session's game, of an N64 game's size, when this machine
        // doesn't have it
        if (this->hasGameHere)
        {
            break;
        }
        this->download = Download();
        std::vector<uint8_t>().swap(this->receivedGame);
        if (!same_md5(md5, this->info.gameMD5) || size == 0 || size > MaxGameBytes || partSize != GamePartBytes)
        {
            events.push_back({EventType::Message, "Refused the game the host sent: it isn't the session's game, or too big", {}});
            break;
        }
        this->download.active = true;
        this->download.id     = id;
        this->download.md5    = md5;
        this->download.size   = size;
        this->download.parts  = game_parts(size);
        this->download.data.reserve(size);
        this->download.hash   = std::make_unique<RomMd5>();
        events.push_back({EventType::Message, "Receiving the game from the host (" + megabytes(size) + ")", {}});
        events.push_back({EventType::StateChanged, "", {}});
        break;
    }

    case MsgGamePart:
        this->HandleGamePart(reader, events);
        break;

    case MsgStateInfo:
        this->HandleStateInfo(reader, events);
        break;

    case MsgStatePart:
        this->HandleStatePart(reader, events);
        break;

    case MsgModsInfo:
        this->HandleModsInfo(reader, events);
        break;

    case MsgModsPart:
        this->HandleModsPart(reader, events);
        break;

    case MsgDesync:
    {
        uint8_t player = reader.U8();
        uint32_t frame = reader.U32();
        uint8_t kind   = reader.U8();
        bool apart     = kind == 1;
        if (kind == DesyncLogOnly)
        {
            // only for the logs: every machine logs its hash's parts for that frame
            if (std::find(this->partsToLog.begin(), this->partsToLog.end(), frame) == this->partsToLog.end())
            {
                this->partsToLog.push_back(frame);
            }
            break;
        }
        if (this->info.playing && apart != (this->info.desyncs.count(player) != 0))
        {
            std::string who = player == this->info.myId ? std::string("Your game") : this->PlayerNameLocked(player) + "'s game";
            if (apart)
            {
                // (the host has every machine log its hash's parts for that frame, see LogPartsLocked)
                this->info.desyncs[player] = frame;
                events.push_back({EventType::Desync, who + " drifted apart from the host's at frame " + std::to_string(frame), {}});
            }
            else
            {
                this->info.desyncs.erase(player);
                events.push_back({EventType::Resync, who + " is the same as the host's again at frame " + std::to_string(frame), {}});
            }
            events.push_back({EventType::StateChanged, "", {}});
        }
        break;
    }

    default:
        break;
    }
}

void Session::HandleFrames(PeerId peer, PacketReader& reader)
{
    bool newFrames = false;
    uint8_t sender = NoPlayer;

    {
        std::lock_guard<std::mutex> lock(this->mutex);
        if (this->ended || !this->gameRunning)
        {
            return;
        }

        if (this->info.isHost)
        {
            auto it = this->peerPlayers.find(peer);
            if (it == this->peerPlayers.end())
            {
                return;
            }
            sender = it->second;
        }
        else
        {
            if (peer != this->hostPeer)
            {
                return;
            }
            sender = HostPlayer;
        }

        uint8_t streamCount = reader.U8();
        for (uint8_t i = 0; i < streamCount; i++)
        {
            uint8_t player = reader.U8();
            uint32_t first = reader.U32();
            uint16_t count = reader.U16();

            auto it = this->streams.find(player);
            if (it == this->streams.end())
            {
                return; // can't know the frame size; drop the message
            }
            Stream& stream = it->second;
            size_t width = stream.ports.size();

            std::vector<uint32_t> values(static_cast<size_t>(count) * width);
            std::vector<uint8_t> events(values.size());
            for (size_t k = 0; k < values.size(); k++)
            {
                values[k] = reader.U32();
                events[k] = reader.U8();
            }
            std::map<uint32_t, std::vector<uint32_t>> messages;
            uint8_t messageCount = reader.U8();
            for (uint8_t m = 0; m < messageCount; m++)
            {
                uint8_t offset = reader.U8();
                uint32_t seq   = reader.U32();
                if (offset < count)
                {
                    messages[first + offset].push_back(seq);
                }
            }

            for (uint32_t i = 0; i < count; i++)
            {
                uint32_t f = first + i;

                // Frames never change once written, so a frame is taken from
                // whoever has it. Only frames this machine writes itself, and
                // frames absurdly far ahead, are refused.
                bool mine = stream.authority == this->info.myId && f >= stream.nextWrite;
                if (mine || f >= stream.count + MaxFramesAhead)
                {
                    continue;
                }
                if (f < stream.known.size() && stream.known[f])
                {
                    continue;
                }

                uint32_t before = stream.count;
                std::vector<uint32_t> frameValues(values.begin() + static_cast<std::ptrdiff_t>(i * width),
                                                  values.begin() + static_cast<std::ptrdiff_t>((i + 1) * width));
                std::vector<uint8_t> frameEvents(events.begin() + static_cast<std::ptrdiff_t>(i * width),
                                                 events.begin() + static_cast<std::ptrdiff_t>((i + 1) * width));
                auto frameMessages = messages.find(f);
                this->SetFrameLocked(stream, f, frameValues, frameEvents,
                                     frameMessages != messages.end() ? std::move(frameMessages->second) : std::vector<uint32_t>());
                newFrames = newFrames || stream.count != before;
            }
        }

        uint8_t ackCount = reader.U8();
        for (uint8_t i = 0; i < ackCount; i++)
        {
            uint8_t player = reader.U8();
            uint32_t have  = reader.U32();
            uint32_t& ack  = this->acks[sender][player];
            ack = std::max(ack, have);
        }

        // sync reports: each machine's hide and margins (see MeasureMarginLocked)
        uint8_t reportCount = reader.U8();
        for (uint8_t i = 0; i < reportCount; i++)
        {
            uint8_t of = reader.U8();
            SyncReport report;
            report.hide = reader.U8();
            report.idle = reader.U8() / 255.0;
            uint8_t marginCount = reader.U8();
            for (uint8_t j = 0; j < marginCount; j++)
            {
                uint8_t player = reader.U8();
                report.margins[player] = decode_margin(reader.U16());
            }
            // (a guest reports only for itself; nobody's report of this machine is news)
            if (of != this->info.myId && (!this->info.isHost || of == sender))
            {
                this->syncReports[of] = std::move(report);
            }
        }

        // the host passes new frames on right away
        if (newFrames && this->info.isHost)
        {
            for (auto& [player, guestPeer] : this->playerPeers)
            {
                if (player != sender)
                {
                    this->SendFramesTo(guestPeer, player);
                }
            }
        }
    }

    if (newFrames)
    {
        this->condition.notify_all();
    }
}

void Session::HandleInputUpdate(PeerId peer, PacketReader& reader)
{
    std::vector<Event> events;
    {
        std::lock_guard<std::mutex> lock(this->mutex);
        if (this->ended || !this->gameRunning)
        {
            return;
        }

        uint8_t streamPlayer = reader.U8();
        uint32_t sequence    = reader.U32();
        uint8_t count        = reader.U8();
        std::vector<uint32_t> values;
        for (uint8_t i = 0; i < count; i++)
        {
            values.push_back(reader.U32());
        }

        auto it = this->streams.find(streamPlayer);
        if (it == this->streams.end() || values.size() != it->second.ports.size())
        {
            return;
        }
        Stream& stream = it->second;

        if (this->info.isHost)
        {
            auto sender = this->peerPlayers.find(peer);
            if (sender == this->peerPlayers.end() || sender->second != streamPlayer)
            {
                return;
            }

            // pass it on to the stream's authority
            if (stream.authority != HostPlayer)
            {
                if (stream.authority != streamPlayer)
                {
                    PacketWriter message;
                    message.U8(MsgInputUpdate).U8(streamPlayer).U32(sequence).U8(count);
                    for (uint32_t value : values)
                    {
                        message.U32(value);
                    }
                    this->SendToPlayerLocked(stream.authority, Channel::Input, message.Data());
                }
                return;
            }
        }

        if (stream.authority != this->info.myId)
        {
            return;
        }

        // updates may arrive out of order; keep the newest
        if (sequence <= stream.latestSequence && stream.latestSequence != 0)
        {
            return;
        }
        stream.latestSequence = sequence;
        stream.latest = values;

        // Golf: the owner started playing, so they take over every stream this
        // machine writes. Their input so far is in their stream already, so
        // nothing they pressed gets lost, only delayed until the handover.
        if (this->info.mode == Mode::Golf && masked(values, this->info.golfMask) != 0)
        {
            for (auto& [player, other] : this->streams)
            {
                if (other.authority == this->info.myId)
                {
                    this->DelegateLocked(other, streamPlayer);
                }
            }
            events.push_back({EventType::StateChanged, "", {}});
        }
    }
    this->condition.notify_all();
    this->Emit(events);
}

void Session::HandleHashes(PeerId peer, PacketReader& reader)
{
    std::vector<Event> events;
    {
        std::lock_guard<std::mutex> lock(this->mutex);
        if (this->ended || !this->gameRunning || !this->info.isHost)
        {
            return;
        }

        auto sender = this->peerPlayers.find(peer);
        if (sender == this->peerPlayers.end())
        {
            return;
        }

        uint32_t first = reader.U32();
        uint8_t count  = reader.U8();
        for (uint8_t i = 0; i < count; i++)
        {
            this->CompareHashLocked(sender->second, first + i, reader.U32(), events);
        }
    }
    this->Emit(events);
}

void Session::CompareHashLocked(uint8_t player, uint32_t frame, uint32_t hash, std::vector<Event>& events)
{
    // The host compares everyone's game with its own, frame after frame, by
    // the hash of the core state at the end of the frame (see frame_hash in
    // m64p_types.h: the CPU's registers, CP0 with where the frame's interrupt
    // found the CPU, the event queue, the input path, the Game Mods'
    // state). Memory isn't hashed.
    //
    // A real split in the game spreads to the core state and stays: other
    // values make the game take other branches, which moves where the CPU is
    // and when what it starts finishes. A cosmetic difference, pixels a video
    // plugin copied from the GPU (they differ between graphics cards and
    // resolutions, and in frames re-run after a rollback), stays in memory,
    // or reaches the core state only for a moment (while the game copies them,
    // or draws by them). So only a core state that differs in CoreApartFrames
    // compared frames, with gaps of fewer than CoreGapFrames, counts as
    // drifting apart; a shorter difference is only logged (with the hash
    // parts on every machine, to compare by hand).
    auto& c = this->comparisons[player];
    if (c.compared && frame <= c.last)
    {
        // (a hash sent again for an earlier frame, which would put drifting
        // apart and coming back together out of order)
        return;
    }

    auto mine = this->myHashes.find(frame);
    if (mine == this->myHashes.end())
    {
        // the host hasn't run this frame yet
        // (within reach: hashes for frames far ahead would never be pruned)
        uint32_t latest = this->myHashes.empty() ? 0 : this->myHashes.rbegin()->first;
        if ((this->myHashes.empty() || frame > latest) && frame <= latest + MaxFramesAhead)
        {
            this->otherHashes[player][frame] = hash;
        }
        return;
    }

    c.compared = true;
    c.last     = frame;
    const bool differs    = mine->second != hash;
    const bool apart      = this->info.desyncs.count(player) != 0;
    const std::string who = this->PlayerNameLocked(player);

    // the log: where any difference starts and ends
    if (differs != c.differs)
    {
        c.differs = differs;
        if (differs)
        {
            events.push_back({EventType::Log, who + "'s game differs from yours from frame " + std::to_string(frame), {}});
            this->LogPartsLocked(player, frame, false);
        }
        else
        {
            events.push_back({EventType::Log, who + "'s game is the same as yours again at frame " + std::to_string(frame), {}});
        }
    }

    // (a run of differing core states goes on over a few frames where they
    // happen to be the same: a game that updates every 2nd or 3rd frame can
    // differ only in those)
    if (differs)
    {
        if (c.coreRun++ == 0)
        {
            c.coreFrom = frame;
        }
        c.coreSame = 0;
    }
    else if (++c.coreSame >= CoreGapFrames)
    {
        c.coreRun = 0;
    }

    if (!apart && c.coreRun >= CoreApartFrames)
    {
        // drifted apart, from the first frame its core state differed
        this->info.desyncs[player] = c.coreFrom;
        events.push_back({EventType::Desync, who + "'s game drifted apart from yours at frame " + std::to_string(c.coreFrom), {}});
        // the hash's parts for that frame go into every machine's log (the
        // others' once the message below arrives), and the first desync of
        // the game has every machine save its state
        this->LogPartsLocked(player, c.coreFrom, true);
        this->RequestDumpLocked();
    }
    else if (apart && c.coreSame >= CoreTogetherFrames)
    {
        // back together: the core state has been the same for a while
        this->info.desyncs.erase(player);
        events.push_back({EventType::Resync, who + "'s game is the same as yours again at frame " +
                                                 std::to_string(frame + 1 - CoreTogetherFrames), {}});
    }
    else
    {
        return;
    }

    bool nowApart = this->info.desyncs.count(player) != 0;
    PacketWriter message;
    message.U8(MsgDesync).U8(player).U32(nowApart ? c.coreFrom : frame + 1 - CoreTogetherFrames).U8(nowApart ? 1 : 0);
    this->BroadcastLocked(message.Data());
    events.push_back({EventType::StateChanged, "", {}});
}

void Session::LogPartsLocked(uint8_t player, uint32_t frame, bool desync)
{
    // (host) Every machine logs its hash's parts of the frame, to compare. A
    // difference that isn't a desync is logged a few times a game at most,
    // since a game that branches on pixels from the GPU can blip all game long.
    auto& c = this->comparisons[player];
    if ((c.partsLogged && c.partsFrame == frame) || (!desync && this->partsLogged >= MaxPartsLogged))
    {
        return;
    }
    c.partsLogged = true;
    c.partsFrame  = frame;
    this->partsLogged++;
    if (std::find(this->partsToLog.begin(), this->partsToLog.end(), frame) == this->partsToLog.end())
    {
        this->partsToLog.push_back(frame);
    }
    PacketWriter message;
    message.U8(MsgDesync).U8(player).U32(frame).U8(DesyncLogOnly);
    this->BroadcastLocked(message.Data());
}

void Session::OnTick(void)
{
    std::unique_lock<std::mutex> lock(this->mutex);
    if (this->ended)
    {
        return;
    }

    uint64_t now = now_ms();
    std::vector<Event> noticed;

    if (this->info.isHost)
    {
        // pings change all the time; share them once a second
        if (now - this->lastStateBroadcast >= 1000)
        {
            for (PlayerInfo& player : this->info.players)
            {
                auto it = this->playerPeers.find(player.id);
                if (it != this->playerPeers.end())
                {
                    player.ping = static_cast<uint16_t>(std::min<uint32_t>(this->transport.GetRoundTripTime(it->second), 0xFFFF));
                }
            }
            this->AdjustLagLocked();
            this->BroadcastLocked(this->BuildStateLocked());
            this->lastStateBroadcast = now;
        }

        if (this->gameRunning)
        {
            this->EnforceModeLocked(false);
        }

        this->SendGamePartsLocked();
        this->SendStatePartsLocked();
        this->SendModsPartsLocked();
        if (this->stateUpload.id != 0 && !this->stateUpload.noticed && now - this->stateUpload.started >= StateNoticeMs)
        {
            this->stateUpload.noticed = true;
            noticed.push_back({EventType::Message, "Sending the state to everyone...", {}});
        }

        // keep the router forwarding the port
        if (this->portMapping && !this->portMapping->running && this->info.portMapping == SessionInfo::PortMapping::Mapped &&
            now - this->lastPortMapping >= PortMappingRenewMs)
        {
            this->StartPortMappingLocked();
        }
    }

    // resend what may have been lost, and acknowledge what arrived
    if (this->gameRunning)
    {
        if (this->timing.elapsedUs >= 5000000)
        {
            noticed.push_back({EventType::Timing, this->TimingReportLocked(), {}});
            this->timing = Timing{this->info.mode};
        }

        if (this->info.isHost)
        {
            for (auto& [player, peer] : this->playerPeers)
            {
                if (now - this->lastFramesSent[peer] >= ResendIntervalMs)
                {
                    this->SendFramesTo(peer, player);
                }
            }
        }
        else if (this->hostPeer != InvalidPeer && now - this->lastFramesSent[this->hostPeer] >= ResendIntervalMs)
        {
            this->SendFramesTo(this->hostPeer, HostPlayer);
        }
    }

    // a state that takes a moment to arrive says so
    if (!this->info.isHost && this->stateDownload.active && !this->stateDownload.noticed &&
        now - this->stateDownload.started >= StateNoticeMs)
    {
        this->stateDownload.noticed = true;
        noticed.push_back({EventType::Message, "Receiving the host's state...", {}});
    }

    lock.unlock();
    this->Emit(noticed);
}

//
// Sending the game to guests who don't have it
//

void Session::StartUploadLocked(uint8_t player, std::vector<Event>& events)
{
    PlayerInfo* target = this->FindPlayerLocked(player);
    if (this->gameData.empty() || target == nullptr || this->playerPeers.count(player) == 0)
    {
        return;
    }

    Upload& upload = this->uploads[player];
    upload    = Upload();
    upload.id = this->nextUpload++;
    target->receiving = 0;

    PacketWriter message;
    message.U8(MsgGameInfo)
        .U32(upload.id)
        .String(this->info.gameMD5)
        .U32(static_cast<uint32_t>(this->gameData.size()))
        .U32(GamePartBytes);
    this->SendToPlayerLocked(player, Channel::Game, message.Data());
    events.push_back({EventType::Message, "Sending the game to " + target->name + " (" + megabytes(this->gameData.size()) + ")", {}});

    this->SendGamePartsLocked();
}

void Session::SendGamePartsLocked(void)
{
    const uint32_t parts = static_cast<uint32_t>(this->gameParts.size());
    for (auto& [player, upload] : this->uploads)
    {
        auto peer = this->playerPeers.find(player);
        if (peer == this->playerPeers.end())
        {
            continue;
        }
        while (upload.sent < parts && this->transport.GetUnsentReliableBytes(peer->second) < GameQueuedBytes)
        {
            GamePart& part = this->gameParts[upload.sent];
            if (!part.ready)
            {
                size_t offset   = static_cast<size_t>(upload.sent) * GamePartBytes;
                size_t size     = std::min<size_t>(GamePartBytes, this->gameData.size() - offset);
                part.compressed = pack_part(this->gameData.data() + offset, size, part.bytes);
                part.ready      = true;
            }

            PacketWriter message;
            message.U8(MsgGamePart).U32(upload.id).U32(upload.sent).U8(part.compressed ? 1 : 0).Bytes(part.bytes);
            this->SendToPlayerLocked(player, Channel::Game, message.Data());
            upload.sent++;
        }
    }
}

void Session::HandleGamePart(PacketReader& reader, std::vector<Event>& events)
{
    uint32_t id     = reader.U32();
    uint32_t index  = reader.U32();
    bool compressed = reader.U8() != 0;
    std::vector<uint8_t> bytes = reader.Bytes();

    Download& download = this->download;
    if (!download.active || id != download.id)
    {
        return;
    }
    // (the channel is reliable and ordered)
    if (index != download.received || index >= download.parts)
    {
        this->DropDownloadLocked("its parts arrived out of order", events);
        return;
    }

    size_t offset   = static_cast<size_t>(index) * GamePartBytes;
    size_t expected = std::min<size_t>(GamePartBytes, download.size - offset);
    download.data.resize(offset + expected);
    uint8_t* part = download.data.data() + offset;
    if (!unpack_part(bytes, compressed, part, expected))
    {
        this->DropDownloadLocked("it arrived damaged", events);
        return;
    }
    download.hash->Update(part, expected);
    download.received++;

    PacketWriter ack;
    ack.U8(MsgGameAck).U32(id).U32(download.received);
    this->transport.Send(this->hostPeer, Channel::Control, ack.Data());

    int percent = static_cast<int>(static_cast<uint64_t>(download.received) * 100 / download.parts);
    if (percent != download.percent)
    {
        download.percent = percent;
        events.push_back({EventType::StateChanged, "", {}});
    }

    if (download.received < download.parts)
    {
        return;
    }

    // the game is whole: it's the session's game only if its MD5 is
    if (!same_md5(download.hash->Final(), download.md5))
    {
        this->DropDownloadLocked("its MD5 isn't the game's", events);
        return;
    }
    size_t size = download.size;
    this->receivedGame = std::move(download.data);
    this->download = Download();
    events.push_back({EventType::GameReceived, megabytes(size), {}});
    events.push_back({EventType::StateChanged, "", {}});
}

void Session::DropDownloadLocked(const std::string& why, std::vector<Event>& events)
{
    this->download = Download();
    events.push_back({EventType::Message, "Couldn't use the game the host sent: " + why, {}});
    events.push_back({EventType::StateChanged, "", {}});
}

//
// Sending the host's Game Mods package to everyone
//

void Session::StartModsUploadLocked(uint8_t player)
{
    if (this->modsUpload.id == 0 || this->playerPeers.count(player) == 0)
    {
        return;
    }
    this->modsUpload.to[player] = Upload();
    this->modsUpload.done.erase(player);
    this->modsUpload.failed.erase(player);
    PacketWriter message;
    message.U8(MsgModsInfo)
        .U32(this->modsUpload.id)
        .U32(static_cast<uint32_t>(this->modsUpload.data.size()))
        .String(this->modsUpload.md5);
    this->SendToPlayerLocked(player, Channel::Game, message.Data());
}

void Session::SendModsPartsLocked(void)
{
    // like the game's parts (see SendGamePartsLocked)
    const std::vector<uint8_t>& data = this->modsUpload.data;
    const uint32_t parts = static_cast<uint32_t>(this->modsUpload.parts.size());
    for (auto& [player, upload] : this->modsUpload.to)
    {
        auto peer = this->playerPeers.find(player);
        if (peer == this->playerPeers.end())
        {
            continue;
        }
        while (upload.sent < parts && this->transport.GetUnsentReliableBytes(peer->second) < GameQueuedBytes)
        {
            GamePart& part = this->modsUpload.parts[upload.sent];
            if (!part.ready)
            {
                size_t offset   = static_cast<size_t>(upload.sent) * GamePartBytes;
                size_t size     = std::min<size_t>(GamePartBytes, data.size() - offset);
                part.compressed = pack_part(data.data() + offset, size, part.bytes);
                part.ready      = true;
            }

            PacketWriter message;
            message.U8(MsgModsPart).U32(this->modsUpload.id).U32(upload.sent).U8(part.compressed ? 1 : 0).Bytes(part.bytes);
            this->transport.Send(peer->second, Channel::Game, message.Data());
            upload.sent++;
        }
    }
}

void Session::HandleModsInfo(PacketReader& reader, std::vector<Event>& events)
{
    uint32_t id     = reader.U32();
    uint32_t size   = reader.U32();
    std::string md5 = reader.String();

    // (this one replaces the one there was, or one still arriving)
    this->modsDownload = StateDownload();
    std::vector<uint8_t>().swap(this->modsData);

    PacketWriter ack;
    if (size == 0 || size > MaxModsBytes)
    {
        if (size != 0)
        {
            events.push_back({EventType::Message, "Couldn't receive the game's Game Mods: they're too big", {}});
        }
        ack.U8(MsgModsAck).U32(id).U32(size == 0 ? 0 : ModsFailed);
        this->transport.Send(this->hostPeer, Channel::Control, ack.Data());
        return;
    }

    StateDownload& download = this->modsDownload;
    download.active = true;
    download.id     = id;
    download.size   = size;
    download.parts  = game_parts(size);
    download.md5    = md5;
    download.hash   = std::make_unique<Md5>();
    download.data.resize(size);
}

void Session::HandleModsPart(PacketReader& reader, std::vector<Event>& events)
{
    uint32_t id     = reader.U32();
    uint32_t index  = reader.U32();
    bool compressed = reader.U8() != 0;
    std::vector<uint8_t> bytes = reader.Bytes();

    StateDownload& download = this->modsDownload;
    if (!download.active || id != download.id)
    {
        return;
    }

    // (the channel is reliable and ordered, so nothing is missing or out of order)
    size_t offset   = static_cast<size_t>(index) * GamePartBytes;
    size_t expected = index < download.parts ? std::min<size_t>(GamePartBytes, download.size - offset) : 0;
    bool ok         = index == download.received && index < download.parts &&
              unpack_part(bytes, compressed, download.data.data() + offset, expected);
    if (ok)
    {
        download.hash->Update(download.data.data() + offset, expected);
        download.received++;
        ok = download.received < download.parts || same_md5(download.hash->Final(), download.md5);
    }

    PacketWriter ack;
    ack.U8(MsgModsAck).U32(id).U32(ok ? download.received : ModsFailed);
    this->transport.Send(this->hostPeer, Channel::Control, ack.Data());

    if (!ok)
    {
        this->modsDownload = StateDownload();
        events.push_back({EventType::Message, "Couldn't receive the game's Game Mods: they arrived damaged", {}});
        return;
    }
    if (download.received == download.parts)
    {
        // only in memory: they're never written to disk
        size_t size    = download.size;
        this->modsData = std::move(download.data);
        this->modsDownload = StateDownload();
        events.push_back({EventType::ModsReceived, "Received the game's Game Mods from the host (" + megabytes(size) + ")", {}});
    }
}

//
// Savestates the host loads during a game
//

int Session::CoreRequestLoadState(void* context, const void* data, unsigned int size)
{
    return static_cast<Session*>(context)->RequestLoadState(data, size);
}

const void* Session::CoreLoadState(void* context, unsigned int frame, unsigned int* size)
{
    return static_cast<Session*>(context)->LoadState(frame, size);
}

void Session::CoreStateLoaded(void* context, unsigned int frame, int ok)
{
    static_cast<Session*>(context)->StateLoaded(frame, ok);
}

int Session::RequestLoadState(const void* data, unsigned int size)
{
    // (an MD5 of 16 MB takes a moment; it's worked out before taking the lock)
    if (data == nullptr || size == 0 || size > MaxStateBytes)
    {
        return 0;
    }
    const uint8_t* bytes = static_cast<const uint8_t*>(data);
    auto state = std::make_shared<const std::vector<uint8_t>>(bytes, bytes + size);
    Md5 md5;
    md5.Update(state->data(), state->size());
    std::string hash = md5.Final();

    std::vector<Event> events;
    {
        std::lock_guard<std::mutex> lock(this->mutex);
        if (!this->info.isHost || this->ended || !this->gameRunning || this->MessageStreamLocked() == nullptr)
        {
            return 0;
        }

        // one still on its way gives way to this one (a guest drops what it
        // has of it when this one's start arrives)
        if (this->stateUpload.id != 0)
        {
            this->states.erase(this->stateUpload.id);
            for (auto& [player, upload] : this->stateUpload.to)
            {
                if (PlayerInfo* p = this->FindPlayerLocked(player))
                {
                    p->receiving = -1;
                }
            }
        }

        StateUpload& upload = this->stateUpload;
        upload         = StateUpload();
        upload.id      = ++this->stateSeq;
        upload.parts.assign(game_parts(size), GamePart());
        upload.started = now_ms();
        this->states[upload.id] = state;

        PacketWriter message;
        message.U8(MsgStateInfo).U32(upload.id).U32(size).String(hash);
        for (auto& [player, peer] : this->playerPeers)
        {
            upload.to[player] = Upload();
            if (PlayerInfo* p = this->FindPlayerLocked(player))
            {
                p->receiving = 0;
            }
            this->transport.Send(peer, Channel::Game, message.Data());
        }

        // (the frame that says when it loads is written once the game runs again)
        if (this->info.paused)
        {
            events.push_back({EventType::Message, "The state loads when the game resumes", {}});
        }
        this->SendStatePartsLocked();
        this->CheckStateUploadLocked(events);
        this->BroadcastLocked(this->BuildStateLocked());
        events.push_back({EventType::StateChanged, "", {}});
    }
    this->Emit(events);
    return 1;
}

void Session::SendStatePartsLocked(void)
{
    // like the game's parts (see SendGamePartsLocked)
    auto state = this->states.find(this->stateUpload.id);
    if (this->stateUpload.id == 0 || state == this->states.end())
    {
        return;
    }
    const std::vector<uint8_t>& data = *state->second;
    const uint32_t parts = static_cast<uint32_t>(this->stateUpload.parts.size());
    for (auto& [player, upload] : this->stateUpload.to)
    {
        auto peer = this->playerPeers.find(player);
        if (peer == this->playerPeers.end())
        {
            continue;
        }
        while (upload.sent < parts && this->transport.GetUnsentReliableBytes(peer->second) < GameQueuedBytes)
        {
            GamePart& part = this->stateUpload.parts[upload.sent];
            if (!part.ready)
            {
                size_t offset   = static_cast<size_t>(upload.sent) * GamePartBytes;
                size_t size     = std::min<size_t>(GamePartBytes, data.size() - offset);
                part.compressed = pack_part(data.data() + offset, size, part.bytes);
                part.ready      = true;
            }

            PacketWriter message;
            message.U8(MsgStatePart).U32(this->stateUpload.id).U32(upload.sent).U8(part.compressed ? 1 : 0).Bytes(part.bytes);
            this->transport.Send(peer->second, Channel::Game, message.Data());
            upload.sent++;
        }
    }
}

void Session::CheckStateUploadLocked(std::vector<Event>& events)
{
    // (host) once every guest has it, every machine loads it at the end of
    // the same frame: the one MessageDelayFrames after the frame carrying
    // the message, which comes after the frames written so far, so it's
    // later than anything anyone has guessed or run
    if (this->stateUpload.id == 0 || !this->stateUpload.to.empty())
    {
        return;
    }
    Stream* stream = this->MessageStreamLocked();
    if (this->gameRunning && stream != nullptr)
    {
        uint32_t id = this->stateUpload.id;
        this->AddMessageLocked(*stream,
                               {static_cast<uint8_t>(id), static_cast<uint8_t>(id >> 8), static_cast<uint8_t>(id >> 16),
                                static_cast<uint8_t>(id >> 24)},
                               MessageKind::LoadState);
    }
    if (this->stateUpload.noticed)
    {
        events.push_back({EventType::Message, "Everyone has the state", {}});
    }
    this->stateUpload = StateUpload();
}

void Session::HandleStateInfo(PacketReader& reader, std::vector<Event>& events)
{
    uint32_t id      = reader.U32();
    uint32_t size    = reader.U32();
    std::string md5  = reader.String();

    // (this one replaces any earlier one still arriving)
    this->stateDownload = StateDownload();

    // a game that isn't running here (a spectator closed it) doesn't need it
    if (!this->gameRunning)
    {
        PacketWriter ack;
        ack.U8(MsgStateAck).U32(id).U32(game_parts(size));
        this->transport.Send(this->hostPeer, Channel::Control, ack.Data());
        return;
    }
    if (size == 0 || size > MaxStateBytes)
    {
        this->StateFailedLocked("couldn't receive the host's state", events);
        PacketWriter ack;
        ack.U8(MsgStateAck).U32(id).U32(game_parts(size));
        this->transport.Send(this->hostPeer, Channel::Control, ack.Data());
        return;
    }

    StateDownload& download = this->stateDownload;
    download.active  = true;
    download.id      = id;
    download.size    = size;
    download.parts   = game_parts(size);
    download.md5     = md5;
    download.hash    = std::make_unique<Md5>();
    download.started = now_ms();
    download.data.resize(size);
}

void Session::HandleStatePart(PacketReader& reader, std::vector<Event>& events)
{
    uint32_t id     = reader.U32();
    uint32_t index  = reader.U32();
    bool compressed = reader.U8() != 0;
    std::vector<uint8_t> bytes = reader.Bytes();

    StateDownload& download = this->stateDownload;
    if (!download.active || id != download.id)
    {
        return;
    }

    // (the channel is reliable and ordered, so nothing is missing or out of order)
    size_t offset   = static_cast<size_t>(index) * GamePartBytes;
    size_t expected = index < download.parts ? std::min<size_t>(GamePartBytes, download.size - offset) : 0;
    bool ok         = index == download.received && index < download.parts &&
              unpack_part(bytes, compressed, download.data.data() + offset, expected);
    if (ok)
    {
        download.hash->Update(download.data.data() + offset, expected);
        download.received++;
        ok = download.received < download.parts || same_md5(download.hash->Final(), download.md5);
    }

    // the host goes on once it hears everyone is done with it
    PacketWriter ack;
    ack.U8(MsgStateAck).U32(id).U32(ok ? download.received : download.parts);
    this->transport.Send(this->hostPeer, Channel::Control, ack.Data());

    if (!ok)
    {
        this->stateDownload = StateDownload();
        this->StateFailedLocked("couldn't receive the host's state", events);
        return;
    }

    int percent = static_cast<int>(static_cast<uint64_t>(download.received) * 100 / download.parts);
    if (percent != download.percent)
    {
        download.percent = percent;
        events.push_back({EventType::StateChanged, "", {}});
    }
    if (download.received == download.parts)
    {
        // only in memory, until the core loaded it
        this->states[id] = std::make_shared<const std::vector<uint8_t>>(std::move(download.data));
        this->stateDownload = StateDownload();
        events.push_back({EventType::StateChanged, "", {}});
    }
}

void Session::StateFailedLocked(const std::string& why, std::vector<Event>& events)
{
    if (!this->info.playing)
    {
        return;
    }
    std::string reason = this->PlayerNameLocked(this->info.myId) + " " + why;
    this->StopGameLocked(reason, events);
    events.push_back({EventType::GameEnded, reason, {}});
    events.push_back({EventType::StateChanged, "", {}});
}

const void* Session::LoadState(unsigned int frame, unsigned int* size)
{
    std::vector<Event> events;
    const void* result = nullptr;
    {
        std::unique_lock<std::mutex> lock(this->mutex);
        *size = 0;

        // a state loads at the end of the frame a message says, like the
        // host's pacing (the last one, if a frame carries several)
        std::vector<uint32_t> messages;
        if (!this->MessagesAtLocked(lock, frame, messages))
        {
            return nullptr;
        }
        uint32_t id = 0;
        for (uint32_t seq : messages)
        {
            auto it = this->stateMessages.find(seq);
            if (it != this->stateMessages.end())
            {
                id = it->second;
            }
        }
        if (id == 0)
        {
            return nullptr;
        }

        // Only once every frame up to it is final, so no rollback goes back
        // past it. (In Rollback mode nobody guesses past it meanwhile, see
        // CanGuessLocked, so this waits for the others to get here.)
        const uint32_t game = this->gameNumber;
        auto sameGame = [&]() { return !this->ended && this->gameRunning && this->gameNumber == game; };
        while (sameGame() && this->ConfirmedLocked() <= frame)
        {
            this->condition.wait_for(lock, std::chrono::milliseconds(50));
        }
        if (!sameGame())
        {
            return nullptr;
        }
        // a frame up to it ran on a wrong guess: it runs again, and asks again
        if (this->mismatch >= 0 && this->mismatch <= static_cast<int64_t>(frame))
        {
            return nullptr;
        }

        auto state = this->states.find(id);
        if (state == this->states.end())
        {
            // (can't happen: the host waits until everyone has it)
            this->StateFailedLocked("doesn't have the host's state", events);
        }
        else
        {
            this->loadingState = state->second;
            *size  = static_cast<unsigned int>(this->loadingState->size());
            result = this->loadingState->data();
        }
    }
    this->condition.notify_all();
    this->Emit(events);
    return result;
}

void Session::StateLoaded(unsigned int frame, int ok)
{
    std::vector<Event> events;
    {
        std::lock_guard<std::mutex> lock(this->mutex);

        // it, and any before it, are done here (they load in order)
        uint32_t id = 0;
        auto load = this->stateLoads.find(frame);
        if (load != this->stateLoads.end())
        {
            id = load->second;
        }
        this->stateLoads.erase(this->stateLoads.begin(), this->stateLoads.upper_bound(frame));
        this->states.erase(this->states.begin(), this->states.upper_bound(id));
        this->loadingState.reset();

        if (!ok)
        {
            this->StateFailedLocked("couldn't load the host's state", events);
        }
        else if (this->gameRunning)
        {
            events.push_back({EventType::Message, this->info.isHost ? "Loaded the state for everyone" : "The host loaded a state", {}});
        }
    }
    // (guessing goes on past it)
    this->condition.notify_all();
    this->Emit(events);
}

//
// Helpers
//

void Session::Emit(const std::vector<Event>& events)
{
    if (!this->handler)
    {
        return;
    }
    for (const Event& event : events)
    {
        this->handler(event);
    }
}

void Session::Emit(EventType type, const std::string& text)
{
    this->Emit(std::vector<Event>{{type, text, {}}});
}

std::vector<uint8_t> Session::BuildStateLocked(void)
{
    PacketWriter message;
    message.U8(MsgState)
        .String(this->info.gameName)
        .String(this->info.gameMD5)
        .U32(this->info.gameSize)
        .U8(this->info.playing ? 1 : 0)
        .U8(static_cast<uint8_t>(this->info.mode))
        .U8(this->info.authorityPlayer)
        .U32(this->info.golfMask)
        .U8(static_cast<uint8_t>(this->info.players.size()));
    for (const PlayerInfo& player : this->info.players)
    {
        message.U8(player.id)
            .String(player.name)
            .U8(player.ports)
            .U8(player.lag)
            .U16(player.ping)
            .U8(player.hasGame ? 1 : 0)
            .U8(player.receiving >= 0 ? static_cast<uint8_t>(player.receiving) : 0xFF)
            .String(player.version)
            .String(player.rspPlugin)
            .String(player.gfxPlugin)
            .String(player.rollbackProblem);
    }
    return message.Data();
}

void Session::BroadcastLocked(const std::vector<uint8_t>& message, uint8_t exceptPlayer)
{
    if (!this->info.isHost)
    {
        return;
    }
    for (auto& [player, peer] : this->playerPeers)
    {
        if (player != exceptPlayer)
        {
            this->transport.Send(peer, Channel::Control, message);
        }
    }
}

void Session::SendToPlayerLocked(uint8_t player, Channel channel, const std::vector<uint8_t>& message)
{
    if (this->info.isHost)
    {
        auto it = this->playerPeers.find(player);
        if (it != this->playerPeers.end())
        {
            this->transport.Send(it->second, channel, message);
        }
    }
    else if (this->hostPeer != InvalidPeer)
    {
        // guests only talk to the host
        this->transport.Send(this->hostPeer, channel, message);
    }
}

void Session::StartGameLocked(Mode mode, const uint8_t owners[4], const std::map<uint8_t, uint8_t>& authorities)
{
    this->gameRunning    = true;
    this->gameNumber++;
    for (auto& [id, state] : this->lagStates)
    {
        state = LagState{state.automatic};
    }
    this->margins.clear();
    this->syncReports.clear();
    this->frameSamples.clear();
    this->busySamples.clear();
    this->sampleNext     = 0;
    this->lastFrameEndUs = 0;
    this->waitedUs       = 0;
    this->timing         = Timing{mode};
    this->info.playing   = true;
    this->info.mode      = mode;
    this->streams.clear();
    this->acks.clear();
    this->syncData.clear();
    this->portPlugins.clear();
    this->hasPortTable   = false;
    this->lastSampled    = -1;
    this->updateSequence = 0;
    this->myHashes.clear();
    this->otherHashes.clear();
    this->hashesSentThrough = 0;
    this->comparisons.clear();
    this->partsLogged = 0;
    this->info.desyncs.clear();
    this->partsToLog.clear();
    this->dumpRequested = false;
    this->dumpFrame     = -1;
    this->dumpRuns      = 0;
    this->dumpSaved     = false;
    this->dumpFinal     = false;
    this->dumpPath.clear();
    this->snapshots.clear();
    this->mismatch = -1;
    this->provisionalHashes.clear();
    this->info.rollback = RollbackStats();
    std::memset(this->portTable, 0, sizeof(this->portTable));
    this->messageSeq = 0;
    this->info.messagesResent = 0;
    this->messageBodies.clear();
    this->pacingMessages.clear();
    this->inflightMessages.clear();
    this->messageBuffer.clear();
    this->pacingSpeed   = 100;
    this->pacingLimiter = true;
    this->stateUpload   = StateUpload();
    this->stateDownload = StateDownload();
    this->states.clear();
    this->stateMessages.clear();
    this->stateLoads.clear();
    this->loadingState.reset();

    for (int i = 0; i < 4; i++)
    {
        this->owners[i] = owners[i];
        if (owners[i] != NoPlayer)
        {
            Stream& stream = this->streams[owners[i]];
            stream.player = owners[i];
            stream.ports.push_back(i);
        }
    }

    for (auto& [player, stream] : this->streams)
    {
        stream.latest.assign(stream.ports.size(), 0);
        stream.pendingEvents.assign(stream.ports.size(), {});
        auto it = authorities.find(player);
        stream.authority = it != authorities.end() ? it->second : player;
        stream.handoffs  = {{0, stream.authority}};
    }
}

void Session::EndGameLocked(std::vector<Event>& events)
{
    // a state dump whose frame never became final here (the game ended
    // first) is kept, but may be from a run that guessed wrong
    if (this->gameRunning && this->dumpFrame >= 0 && !this->dumpFinal)
    {
        events.push_back({EventType::Log, "The game ended before frame " + std::to_string(this->dumpFrame) +
                                              " was final here, so the state saved to " + this->dumpPath +
                                              " may not be the final one", {}});
    }

    this->gameRunning  = false;
    this->info.playing = false;
    this->info.paused  = false;

    // the states, which only last as long as the game (but the core may be
    // loading one right now: its bytes stay until the next game)
    if (this->stateUpload.id != 0)
    {
        for (PlayerInfo& player : this->info.players)
        {
            player.receiving = -1;
        }
    }
    this->stateUpload   = StateUpload();
    this->stateDownload = StateDownload();
    this->states.clear();
    this->stateMessages.clear();
    this->stateLoads.clear();
}

std::vector<uint8_t> Session::BuildFramesLocked(uint8_t recipient)
{
    // message: u8 MsgFrames,
    //          u8 streams, streams * (u8 player, u32 first, u16 count,
    //                                 count * ports * (u32 buttons, u8 event),
    //                                 u8 messages, messages * (u8 frame - first, u32 number)),
    //          u8 acks, acks * (u8 player, u32 frames received),
    //          u8 players, players * (u8 player, u32 frame it's at)
    //
    // Both ends of a link send each other whatever frames the other doesn't
    // have yet, for every stream, and acknowledge everything they have. That
    // way it doesn't matter who wrote a frame or where it came from.
    //
    // Frames carry only the numbers of the Game Mods messages in
    // them; their bytes went to everyone once, on the reliable channel (see
    // AddMessageLocked). A receiver doesn't count a frame as arrived until it
    // has the bytes of all its messages, so it doesn't acknowledge it either,
    // and gets it again until then.
    //
    // A message stays under MaxFramesBytes: the streams take turns adding
    // their next frame while it fits (the first frame of each always does),
    // so one stream's long backlog doesn't keep the others out.

    // sync reports (see MeasureMarginLocked): this machine's, and on the
    // host everyone else's but the recipient's
    std::vector<std::pair<uint8_t, SyncReport>> reports;
    {
        SyncReport mine;
        mine.hide = this->hide;
        mine.idle = this->idle;
        for (auto& [player, margin] : this->margins)
        {
            if (margin.samples >= MarginSamples)
            {
                mine.margins[player] = margin.value;
            }
        }
        reports.push_back({this->info.myId, std::move(mine)});
    }
    if (this->info.isHost)
    {
        for (auto& [player, report] : this->syncReports)
        {
            if (player != recipient)
            {
                reports.push_back({player, report});
            }
        }
    }
    size_t reportsSize = 0;
    for (auto& [player, report] : reports)
    {
        reportsSize += 4 + 3 * report.margins.size();
    }

    std::map<uint8_t, uint32_t>& recipientAcks = this->acks[recipient];

    // which frames of each stream go in
    struct Part
    {
        uint8_t player;
        const Stream* stream;
        uint32_t first;
        uint32_t available;
        uint32_t count = 0;
        size_t messages = 0;
        bool full = false;
    };
    std::vector<Part> parts;
    for (auto& [player, stream] : this->streams)
    {
        uint32_t first = std::min(recipientAcks[player], stream.count);
        uint32_t available = std::min(stream.count - first, MaxFramesPerMessage);
        if (available != 0)
        {
            parts.push_back({player, &stream, first, available});
        }
    }

    // the type, the stream count, the acknowledgements and the sync reports
    size_t size = 2 + 1 + 5 * this->streams.size() + 1 + reportsSize;
    for (bool added = true; added;)
    {
        added = false;
        for (Part& part : parts)
        {
            if (part.full || part.count == part.available)
            {
                continue;
            }
            auto messages = part.stream->messages.find(part.first + part.count);
            size_t count = messages != part.stream->messages.end() ? messages->second.size() : 0;
            size_t bytes = part.stream->ports.size() * 5 + count * 5 + (part.count == 0 ? 8 : 0);
            if (part.count != 0 && (size + bytes > MaxFramesBytes || part.messages + count > 255))
            {
                part.full = true;
                continue;
            }
            size += bytes;
            part.count++;
            part.messages += count;
            added = true;
        }
    }

    PacketWriter message;
    message.U8(MsgFrames).U8(static_cast<uint8_t>(parts.size()));
    for (const Part& part : parts)
    {
        const Stream& stream = *part.stream;
        size_t width = stream.ports.size();
        message.U8(part.player).U32(part.first).U16(static_cast<uint16_t>(part.count));
        for (uint32_t f = part.first; f < part.first + part.count; f++)
        {
            for (size_t k = 0; k < width; k++)
            {
                message.U32(stream.frames[static_cast<size_t>(f) * width + k]);
                message.U8(stream.events[static_cast<size_t>(f) * width + k]);
            }
        }
        message.U8(static_cast<uint8_t>(part.messages));
        for (auto it = stream.messages.lower_bound(part.first); it != stream.messages.end() && it->first < part.first + part.count; ++it)
        {
            for (uint32_t seq : it->second)
            {
                message.U8(static_cast<uint8_t>(it->first - part.first)).U32(seq);
            }
        }
    }

    message.U8(static_cast<uint8_t>(this->streams.size()));
    for (auto& [player, stream] : this->streams)
    {
        message.U8(player).U32(stream.count);
    }

    message.U8(static_cast<uint8_t>(reports.size()));
    for (auto& [player, report] : reports)
    {
        message.U8(player).U8(report.hide).U8(static_cast<uint8_t>(std::lround(std::clamp(report.idle, 0.0, 1.0) * 255.0)));
        message.U8(static_cast<uint8_t>(report.margins.size()));
        for (auto& [of, margin] : report.margins)
        {
            message.U8(of).U16(encode_margin(margin));
        }
    }

    return message.Data();
}

void Session::SendFramesTo(PeerId peer, uint8_t recipient)
{
    std::vector<uint8_t> message = this->BuildFramesLocked(recipient);
#ifdef NETPLAY_NEW_TESTS
    this->info.largestFrames = std::max(this->info.largestFrames, message.size());
#endif // NETPLAY_NEW_TESTS
    this->transport.Send(peer, Channel::Input, message);
    this->lastFramesSent[peer] = now_ms();
}

void Session::SendFramesLocked(void)
{
    if (this->info.isHost)
    {
        for (auto& [player, peer] : this->playerPeers)
        {
            this->SendFramesTo(peer, player);
        }
    }
    else if (this->hostPeer != InvalidPeer)
    {
        this->SendFramesTo(this->hostPeer, HostPlayer);
    }
}

PlayerInfo* Session::FindPlayerLocked(uint8_t id)
{
    for (PlayerInfo& player : this->info.players)
    {
        if (player.id == id)
        {
            return &player;
        }
    }
    return nullptr;
}

std::string Session::PlayerNameLocked(uint8_t id)
{
    PlayerInfo* player = this->FindPlayerLocked(id);
    return player != nullptr ? player->name : "Player " + std::to_string(id + 1);
}

//
// Authority
//

void Session::MeasureMarginLocked(Stream& stream, uint32_t frame, bool present, uint64_t waited)
{
    // How early another player's input reached this machine, in frames: at
    // the first read of each frame's input, how many of the frames after it
    // were there already (half a frame more, for how far into the frame
    // after them the newest one arrived), or, when it wasn't there yet, how
    // many frames this machine guessed (Rollback), or how long it waited (in
    // Lockstep, in frames of this machine's speed: a frame's duration when
    // it doesn't wait). The input's lag is taken out: the margins are about
    // the network and the machines alone, so changing the lag doesn't change
    // them. AdjustLagLocked and AheadLocked go by them.
    //
    // Only frames read for the first time count: a re-run after a rollback
    // reads old frames again.
    if (static_cast<int64_t>(frame) <= stream.measured || stream.player == this->info.myId ||
        !OwnersWrite(this->info.mode))
    {
        return;
    }
    stream.measured = frame;

    double margin;
    if (present || stream.count <= frame)
    {
        // (negative when guessing)
        margin = static_cast<double>(stream.count) - frame - 1 + 0.5;
    }
    else
    {
        if (this->frameSamples.size() < MarginSamples)
        {
            return;
        }
        std::vector<uint32_t> sorted = this->frameSamples;
        std::nth_element(sorted.begin(), sorted.begin() + static_cast<std::ptrdiff_t>(sorted.size() / 2), sorted.end());
        double frameUs = std::max<uint32_t>(sorted[sorted.size() / 2], 1);
        margin = -static_cast<double>(waited) / frameUs;
    }
    margin -= this->LagLocked(stream);

    // (an average of about the last 16 reads: quick enough for the time
    // sync not to overshoot, see AheadLocked)
    Margin& m = this->margins[stream.player];
    m.value   = m.samples == 0 ? margin : m.value + (margin - m.value) / 16.0;
    m.samples = std::min<uint32_t>(m.samples + 1, 1000000);
}

std::string Session::TimingReportLocked(void) const
{
    const Timing& t = this->timing;
    const char* mode = t.mode == Mode::Lockstep ? "Lockstep" : t.mode == Mode::Rollback ? "Rollback" :
                       t.mode == Mode::Authority ? "Authority" : "Golf";
    char text[256];
    std::snprintf(text, sizeof(text),
                  "Timing through VI %lld (%s): %.1f VI/s over %u VIs, per VI %.2f ms busy (peak %.2f), "
                  "%.2f ms input wait, %u snapshots, %u re-runs",
                  static_cast<long long>(this->lastSampled), mode, 1000000.0 * t.frames / t.elapsedUs, t.frames,
                  t.busyUs / (1000.0 * t.frames), t.peakBusyUs / 1000.0, t.waitUs / (1000.0 * t.frames), t.saves, t.reruns);
    std::string line = text;
    for (const PlayerInfo& player : this->info.players)
    {
        if (player.ports != 0)
        {
            line += ", id " + std::to_string(player.id);
            if (player.id == this->info.myId)
                line += " (local)";
            if (OwnersWrite(t.mode))
                line += " lag " + std::to_string(player.lag);
            if (player.id != HostPlayer)
                line += " ping " + std::to_string(player.ping) + " ms";
        }
    }
    return line;
}

void Session::SampleFrameLocked(unsigned int busyUs)
{
    // How long this machine's frames last when it doesn't wait for input,
    // and how long emulating them takes; the spare time in between is where
    // it re-runs frames after a rollback without slowing down. How many
    // frames fit is how many it guesses instead of using lag (up to
    // RollbackHide). Medians of the last couple of seconds: a frame with a
    // rollback in it takes longer, but most don't.
    constexpr size_t Samples = 120;
    uint64_t now = now_us();
    if (this->lastFrameEndUs != 0)
    {
        uint64_t elapsed = now - this->lastFrameEndUs;
        if (this->timing.mode != this->info.mode)
        {
            this->timing = Timing{this->info.mode};
        }
        this->timing.frames++;
        this->timing.elapsedUs += elapsed;
        this->timing.busyUs += busyUs;
        this->timing.peakBusyUs = std::max(this->timing.peakBusyUs, busyUs);
        this->timing.waitUs += this->waitedUs;
        uint32_t frameUs = static_cast<uint32_t>(std::min<uint64_t>(elapsed > this->waitedUs ? elapsed - this->waitedUs : 0, 1000000));
        busyUs = std::min<unsigned int>(busyUs, 1000000);
        if (this->frameSamples.size() < Samples)
        {
            this->frameSamples.push_back(frameUs);
            this->busySamples.push_back(busyUs);
        }
        else
        {
            this->frameSamples[this->sampleNext] = frameUs;
            this->busySamples[this->sampleNext]  = busyUs;
            this->sampleNext = (this->sampleNext + 1) % Samples;
        }
    }
    this->lastFrameEndUs = now;
    this->waitedUs       = 0;

    if (this->frameSamples.size() >= MarginSamples)
    {
        auto median = [](std::vector<uint32_t> values) {
            std::nth_element(values.begin(), values.begin() + static_cast<std::ptrdiff_t>(values.size() / 2), values.end());
            return static_cast<double>(values[values.size() / 2]);
        };
        double frameUs = median(this->frameSamples);
        double busy    = std::max(median(this->busySamples), 1.0);
        double fit     = std::floor((frameUs - busy) / busy);
        this->hide     = static_cast<uint8_t>(std::clamp(fit, 0.0, static_cast<double>(RollbackHide)));
        this->idle     = std::clamp((frameUs - busy) / std::max(frameUs, 1.0), 0.0, 1.0);
    }
}

uint32_t Session::LagLocked(const Stream& stream)
{
    // the lag only exists to give the other players' frames time to arrive in
    // Lockstep and Rollback; an authority waits for no one, so its frames
    // apply at once
    if (!OwnersWrite(this->info.mode))
    {
        return 0;
    }
    const PlayerInfo* owner = this->info.Find(stream.player);
    return owner != nullptr ? owner->lag : 0;
}

void Session::SetFrameLocked(Stream& stream, uint32_t frame, const std::vector<uint32_t>& values,
                             const std::vector<uint8_t>& events, std::vector<uint32_t> messages)
{
    size_t width = stream.ports.size();
    if (stream.known.size() <= frame)
    {
        stream.known.resize(static_cast<size_t>(frame) + 1, 0);
        stream.frames.resize((static_cast<size_t>(frame) + 1) * width, 0);
        stream.events.resize((static_cast<size_t>(frame) + 1) * width, 0);
    }
    for (size_t k = 0; k < width; k++)
    {
        stream.frames[static_cast<size_t>(frame) * width + k] = values[k];
        stream.events[static_cast<size_t>(frame) * width + k] = events[k];
    }
    stream.known[frame] = 1;
    if (!messages.empty())
    {
        stream.messages[frame] = std::move(messages);
    }

    this->AdvanceLocked(stream);
}

void Session::AdvanceLocked(Stream& stream)
{
    uint32_t before = stream.count;
    while (stream.count < stream.known.size() && stream.known[stream.count] && this->HasBodiesLocked(stream, stream.count))
    {
        stream.count++;
    }

    if (stream.count != before && !stream.used.empty())
    {
        this->CheckUsedLocked(stream, before, stream.count);
    }
    if (stream.count != before && !this->inflightMessages.empty())
    {
        this->ForgetFinalMessagesLocked(stream, before, stream.count);
    }

    // the states that load at the end of a frame, once the frame carrying
    // the message is final here (before anyone could guess past it, see
    // CanGuessLocked)
    if (stream.count != before && !this->stateMessages.empty() && &stream == this->MessageStreamLocked())
    {
        for (auto it = stream.messages.lower_bound(before); it != stream.messages.end() && it->first < stream.count; ++it)
        {
            for (uint32_t seq : this->MessagesOfLocked(stream, it->first))
            {
                auto state = this->stateMessages.find(seq);
                if (state != this->stateMessages.end())
                {
                    this->stateLoads[it->first + MessageDelayFrames] = state->second;
                }
            }
        }
    }
}

bool Session::HasBodiesLocked(const Stream& stream, uint32_t frame)
{
    // (the host has every message's bytes: it numbers them)
    auto it = stream.messages.find(frame);
    if (it == stream.messages.end())
    {
        return true;
    }
    return std::all_of(it->second.begin(), it->second.end(),
                       [this](uint32_t seq) { return this->messageBodies.count(seq) != 0; });
}

void Session::WriteAuthoredLocked(Stream& stream, int64_t throughFrame)
{
    // An authority writes frames up to `throughFrame`. When the lag went down,
    // those frames may already be written, so nothing happens; when it went
    // up, or the authority just took the stream over, the frames in between
    // get the owner's latest input.
    if (stream.authority != this->info.myId || throughFrame < static_cast<int64_t>(stream.nextWrite))
    {
        return;
    }
    std::vector<uint8_t> events(stream.ports.size());
    for (int64_t f = stream.nextWrite; f <= throughFrame; f++)
    {
        // one waiting event per port goes into this frame, and only this one
        for (size_t k = 0; k < events.size(); k++)
        {
            events[k] = 0;
            if (!stream.pendingEvents[k].empty())
            {
                events[k] = stream.pendingEvents[k].front();
                stream.pendingEvents[k].pop_front();
            }
        }
        // the state dump mark, on the first port, alongside any pak switch
        if (stream.pendingMark && !events.empty())
        {
            events[0] |= DumpMark;
            stream.pendingMark = false;
        }
        // the messages waiting, as many as fit (at least one)
        std::vector<uint32_t> messages;
        size_t bytes = 0;
        while (!stream.pendingMessages.empty() && messages.size() < MaxMessagesPerFrame)
        {
            auto body = this->messageBodies.find(stream.pendingMessages.front());
            size_t size = body != this->messageBodies.end() ? body->second.size() : 0;
            if (!messages.empty() && bytes + size > MaxMessageBytesPerFrame)
            {
                break;
            }
            bytes += size;
            messages.push_back(stream.pendingMessages.front());
            stream.pendingMessages.pop_front();
        }
        this->SetFrameLocked(stream, static_cast<uint32_t>(f), stream.latest, events, std::move(messages));
    }
    stream.nextWrite = static_cast<uint32_t>(throughFrame + 1);
}

void Session::DelegateLocked(Stream& stream, uint8_t to)
{
    // Only the authority hands a stream over: it stops writing and names the
    // first frame the next authority writes, so no frame is written twice.
    if (stream.authority != this->info.myId || to == this->info.myId)
    {
        return;
    }

    uint32_t from = stream.nextWrite;
    stream.authority = to;
    this->NoteHandoffLocked(stream, to, from);

    PacketWriter message;
    message.U8(MsgDelegate).U8(stream.player).U8(to).U32(from);
    if (this->info.isHost)
    {
        this->BroadcastLocked(message.Data());
    }
    else if (this->hostPeer != InvalidPeer)
    {
        this->transport.Send(this->hostPeer, Channel::Control, message.Data());
    }

    // events this machine didn't get to write follow the stream (after the
    // handover, on the same ordered channel, so they arrive in order)
    for (size_t k = 0; k < stream.pendingEvents.size(); k++)
    {
        std::deque<uint8_t> pending;
        pending.swap(stream.pendingEvents[k]);
        for (uint8_t event : pending)
        {
            this->RouteEventLocked(stream, k, event);
        }
    }
    if (stream.pendingMark)
    {
        stream.pendingMark = false;
        this->RouteEventLocked(stream, 0, DumpMark);
    }
    std::deque<uint32_t> messages;
    messages.swap(stream.pendingMessages);
    for (uint32_t seq : messages)
    {
        this->RouteMessageLocked(stream, seq);
    }
}

void Session::RouteEventLocked(Stream& stream, size_t port, uint8_t event)
{
    // the authority writes it into its next frame; anyone else passes it on,
    // guests through the host (which knows who the authority is)
    if (stream.authority == this->info.myId)
    {
        if (event & DumpMark)
        {
            stream.pendingMark = true;
        }
        if (event & ~DumpMark)
        {
            stream.pendingEvents[port].push_back(static_cast<uint8_t>(event & ~DumpMark));
        }
        return;
    }

    PacketWriter message;
    message.U8(MsgEvent).U8(stream.player).U8(static_cast<uint8_t>(port)).U8(event);
    if (this->info.isHost)
    {
        this->SendToPlayerLocked(stream.authority, Channel::Control, message.Data());
    }
    else if (this->hostPeer != InvalidPeer)
    {
        this->transport.Send(this->hostPeer, Channel::Control, message.Data());
    }
}

Session::Stream* Session::MessageStreamLocked(void)
{
    // The host's own stream, so the messages it sends usually go straight
    // into its own frames. A host who plays no port uses the first stream.
    // Every machine has the same streams, so it's the same one everywhere.
    auto it = this->streams.find(HostPlayer);
    if (it != this->streams.end())
    {
        return &it->second;
    }
    return this->streams.empty() ? nullptr : &this->streams.begin()->second;
}

void Session::AddMessageLocked(Stream& stream, std::vector<uint8_t> data, MessageKind kind)
{
    // (host) Every message gets a number, and its bytes go to everyone now,
    // once, on the reliable channel; frames carry only the number. They go
    // out before the number goes anywhere, on the same ordered channel, so
    // an authority that gets a number has the bytes. The host keeps the
    // message in mind until it's in a final frame (see RequeueMessagesLocked).
    uint32_t seq = ++this->messageSeq;
    PacketWriter packet;
    packet.U8(MsgMessageBody).U32(seq).U8(static_cast<uint8_t>(kind)).Bytes(data);
    this->BroadcastLocked(packet.Data());
    if (kind == MessageKind::Pacing)
    {
        this->pacingMessages.insert(seq);
    }
    else if (kind == MessageKind::LoadState)
    {
        this->stateMessages[seq] = this->stateUpload.id;
    }
    this->messageBodies[seq]    = std::move(data);
    this->inflightMessages[seq] = stream.player;
    this->RouteMessageLocked(stream, seq);
}

void Session::RouteMessageLocked(Stream& stream, uint32_t seq)
{
    // like an event: the authority writes it into its next frame (once: the
    // host may send it again, see RequeueMessagesLocked); anyone else passes
    // it on, guests through the host
    if (stream.authority == this->info.myId)
    {
        bool have = std::find(stream.pendingMessages.begin(), stream.pendingMessages.end(), seq) != stream.pendingMessages.end();
        for (auto it = stream.messages.begin(); !have && it != stream.messages.end(); ++it)
        {
            have = std::find(it->second.begin(), it->second.end(), seq) != it->second.end();
        }
        if (!have)
        {
            stream.pendingMessages.push_back(seq);
        }
        return;
    }

    PacketWriter packet;
    packet.U8(MsgMessage).U8(stream.player).U32(seq);
    if (this->info.isHost)
    {
        this->SendToPlayerLocked(stream.authority, Channel::Control, packet.Data());
    }
    else if (this->hostPeer != InvalidPeer)
    {
        this->transport.Send(this->hostPeer, Channel::Control, packet.Data());
    }
}

void Session::ForgetFinalMessagesLocked(Stream& stream, uint32_t from, uint32_t to)
{
    // (host) messages in frames that became final can't get lost anymore
    for (auto it = stream.messages.lower_bound(from); it != stream.messages.end() && it->first < to; ++it)
    {
        for (uint32_t seq : it->second)
        {
            this->inflightMessages.erase(seq);
        }
    }
}

std::vector<uint32_t> Session::MessagesOfLocked(const Stream& stream, uint32_t frame)
{
    std::vector<uint32_t> result;
    auto it = stream.messages.find(frame);
    if (it == stream.messages.end())
    {
        return result;
    }
    for (uint32_t seq : it->second)
    {
        bool earlier = std::find(result.begin(), result.end(), seq) != result.end();
        for (auto e = stream.messages.begin(); e != it && !earlier; ++e)
        {
            earlier = std::find(e->second.begin(), e->second.end(), seq) != e->second.end();
        }
        if (!earlier)
        {
            result.push_back(seq);
        }
    }
    return result;
}

void Session::RequeueMessagesLocked(Stream& stream)
{
    // (host) A player who wrote this stream left: the messages it sent
    // them, or that were on their way to them, that aren't in any frame the
    // host has may have gone with them. They go to the stream's authority
    // again, which skips the ones it has; one that two authorities wrote
    // counts in the earlier frame only (see MessagesOfLocked).
    if (!this->info.isHost)
    {
        return;
    }
    std::set<uint32_t> have(stream.pendingMessages.begin(), stream.pendingMessages.end());
    for (auto& [frame, messages] : stream.messages)
    {
        have.insert(messages.begin(), messages.end());
    }
    for (auto& [seq, streamPlayer] : this->inflightMessages)
    {
        if (streamPlayer == stream.player && have.count(seq) == 0)
        {
            this->RouteMessageLocked(stream, seq);
            this->info.messagesResent++;
        }
    }

    // So may the state dump mark. A mark that turns up twice does no harm:
    // only the game's first one counts (see StateDumpPath).
    if (this->dumpRequested && &stream == this->MessageStreamLocked() && !stream.pendingMark)
    {
        size_t width = stream.ports.size();
        bool marked  = false;
        for (size_t f = 0; f < stream.known.size() && !marked; f++)
        {
            marked = stream.known[f] && (stream.events[f * width] & DumpMark);
        }
        if (!marked)
        {
            this->RouteEventLocked(stream, 0, DumpMark);
        }
    }
}

void Session::NoteHandoffLocked(Stream& stream, uint8_t to, uint32_t from)
{
    // handoffs come in order; one from the same frame replaces the last
    // (the host notes its own handoffs twice)
    while (!stream.handoffs.empty() && stream.handoffs.back().from >= from)
    {
        stream.handoffs.pop_back();
    }
    stream.handoffs.push_back({from, to});

    // the ones whose frames have all arrived can't matter anymore
    while (stream.handoffs.size() >= 2 && stream.handoffs[1].from <= stream.count)
    {
        stream.handoffs.erase(stream.handoffs.begin());
    }
}

void Session::TakeOverLocked(Stream& stream, uint8_t player)
{
    // The host takes over what a player who left was writing. It relays only
    // unbroken runs of frames, so frames from them it doesn't have reached
    // no one else either, and it can write those itself.
    while (stream.handoffs.size() >= 2 && stream.handoffs[1].from <= stream.count)
    {
        stream.handoffs.erase(stream.handoffs.begin());
    }

    size_t width = stream.ports.size();

    // an earlier part they wrote, whose last frames never arrived: they're
    // written idle (the frames before and after it come from others)
    std::vector<uint32_t> idle(width, 0);
    std::vector<uint8_t> noEvents(width, 0);
    for (size_t i = 0; i + 1 < stream.handoffs.size(); i++)
    {
        if (stream.handoffs[i].authority != player)
        {
            continue;
        }
        for (uint32_t f = std::max(stream.count, stream.handoffs[i].from); f < stream.handoffs[i + 1].from; f++)
        {
            if (f >= stream.known.size() || !stream.known[f])
            {
                this->SetFrameLocked(stream, f, idle, noEvents);
            }
        }
        stream.handoffs[i].authority = HostPlayer;
    }

    if (stream.authority != player)
    {
        // what they wrote that never arrived may have held messages, and
        // messages may have been on their way to them: those go to the
        // stream's authority again
        this->RequeueMessagesLocked(stream);
        return;
    }

    // their own part: what the host has of it past `count` never left the
    // host, so it's dropped and the host writes it from there on. Frames
    // before their part may still be on the way from an earlier authority;
    // those are kept and still accepted.
    uint32_t start = std::max(stream.count, stream.handoffs.empty() ? 0u : stream.handoffs.back().from);
    if (stream.known.size() > start)
    {
        stream.frames.resize(static_cast<size_t>(start) * width);
        stream.events.resize(static_cast<size_t>(start) * width);
        stream.known.resize(start);
        stream.messages.erase(stream.messages.lower_bound(start), stream.messages.end());
    }
    stream.authority = HostPlayer;
    stream.nextWrite = start;
    this->NoteHandoffLocked(stream, HostPlayer, start);

    // the messages sent to them that no frame here has go into the host's next frames
    this->RequeueMessagesLocked(stream);

    PacketWriter message;
    message.U8(MsgDelegate).U8(stream.player).U8(HostPlayer).U32(start);
    this->BroadcastLocked(message.Data());

    this->WriteAuthoredLocked(stream, this->lastSampled + this->LagLocked(stream));
}

void Session::ApplyDelegateLocked(Stream& stream, uint8_t to, uint32_t from)
{
    this->NoteHandoffLocked(stream, to, from);
    stream.authority = to;
    if (to != this->info.myId)
    {
        return;
    }

    // this machine writes the stream from `from` on; it may not have the
    // frames before it yet, but they're on their way
    stream.nextWrite = from;
    if (stream.player == this->info.myId)
    {
        stream.latestSequence = 0;
    }

    // catch up to where this machine's emulation is, so it doesn't wait on itself
    if (this->lastSampled >= 0)
    {
        this->WriteAuthoredLocked(stream, this->lastSampled + this->LagLocked(stream));
    }
    this->SendFramesLocked();
}

uint8_t Session::DesiredAuthorityLocked(const Stream& stream)
{
    auto present = [&](uint8_t player) { return player == HostPlayer || this->playerPeers.count(player) != 0; };

    switch (this->info.mode)
    {
    case Mode::Lockstep:
    case Mode::Rollback:
        return present(stream.player) ? stream.player : HostPlayer;
    case Mode::Authority:
        return present(this->info.authorityPlayer) ? this->info.authorityPlayer : HostPlayer;
    case Mode::Golf:
    default:
        // whoever is playing; the authorities sort it out among themselves
        return NoPlayer;
    }
}

void Session::EnforceModeLocked(bool now)
{
    // The host makes the authorities match the mode: it hands over the
    // streams it writes itself and asks the other authorities to hand over
    // theirs (again, if a request crossed a handover).
    uint64_t time = now_ms();
    for (auto& [player, stream] : this->streams)
    {
        uint8_t desired = this->DesiredAuthorityLocked(stream);
        if (desired == NoPlayer || stream.authority == desired)
        {
            continue;
        }

        if (stream.authority == HostPlayer)
        {
            this->DelegateLocked(stream, desired);
            this->ApplyDelegateLocked(stream, desired, stream.nextWrite);
        }
        else if (now || time - stream.lastRequest >= RequestIntervalMs)
        {
            PacketWriter request;
            request.U8(MsgRequestAuthority).U8(player).U8(desired);
            this->SendToPlayerLocked(stream.authority, Channel::Control, request.Data());
            stream.lastRequest = time;
        }
    }
}

void Session::ApplyPauseLocked(bool paused, const std::string& by, std::vector<Event>& events)
{
    if (this->info.paused == paused)
    {
        return;
    }
    this->info.paused   = paused;
    this->info.pausedBy = by;
    events.push_back({paused ? EventType::Paused : EventType::Resumed, by, {}});
    events.push_back({EventType::StateChanged, "", {}});
}

//
// Core callbacks
//

int Session::CoreSync(void* context, m64p_netplay_new_sync kind, void* data, unsigned int size)
{
    return static_cast<Session*>(context)->Sync(kind, data, size);
}

int Session::CoreConfigurePorts(void* context, const m64p_netplay_new_port local[4], m64p_netplay_new_port ports[4])
{
    return static_cast<Session*>(context)->ConfigurePorts(local, ports);
}

void Session::CoreSample(void* context, unsigned int frame, const m64p_netplay_new_input local[4])
{
    static_cast<Session*>(context)->Sample(frame, local);
}

int Session::CoreGetInput(void* context, unsigned int frame, int port, m64p_netplay_new_input* input)
{
    return static_cast<Session*>(context)->GetInput(frame, port, input);
}

int Session::CoreFrameEnd(void* context, unsigned int frame, unsigned int busyUs, unsigned int frameUs, int flags)
{
    return static_cast<Session*>(context)->FrameEnd(frame, busyUs, frameUs, flags);
}

void Session::CoreFrameHash(void* context, unsigned int frame, uint32_t hash)
{
    static_cast<Session*>(context)->FrameHash(frame, hash);
}

int Session::CoreRollback(void* context, unsigned int nextFrame, unsigned int* confirmed, int* snapshot)
{
    return static_cast<Session*>(context)->Rollback(nextFrame, confirmed, snapshot);
}

int Session::CoreSnapshotNeeded(void* context, unsigned int frame)
{
    auto* session = static_cast<Session*>(context);
    std::lock_guard<std::mutex> lock(session->mutex);
    return session->SnapshotNeededLocked(frame);
}

int Session::CoreSendPluginMessage(void* context, const void* data, unsigned int size)
{
    return static_cast<Session*>(context)->SendPluginMessage(data, size);
}

const void* Session::CoreGetPluginMessage(void* context, unsigned int frame, unsigned int index, unsigned int* size)
{
    return static_cast<Session*>(context)->GetPluginMessage(frame, index, size);
}

int Session::CoreSpeaker(void* context)
{
    return static_cast<Session*>(context)->Speaker();
}

void Session::CoreSnapshot(void* context, unsigned int frame, int kept)
{
    static_cast<Session*>(context)->Snapshot(frame, kept);
}

void Session::FrameHash(unsigned int frame, uint32_t hash)
{
    std::vector<Event> events;
    {
        std::lock_guard<std::mutex> lock(this->mutex);
        if (this->ended || !this->gameRunning)
        {
            return;
        }

        // A hash is only shared once the input it depends on (up to its
        // frame) is final: a guessed game may be undone
        this->provisionalHashes[frame] = hash;
        this->FinalizeHashesLocked(events);
    }
    this->Emit(events);
}

void Session::FinalizeHashesLocked(std::vector<Event>& events)
{
    uint32_t confirmed = this->ConfirmedLocked();
    while (!this->provisionalHashes.empty())
    {
        auto it = this->provisionalHashes.begin();
        if (it->first >= confirmed || (this->mismatch >= 0 && it->first >= this->mismatch))
        {
            break;
        }
        this->RecordHashLocked(it->first, it->second, events);
        this->provisionalHashes.erase(it);
    }
}

void Session::RecordHashLocked(uint32_t frame, uint32_t hash, std::vector<Event>& events)
{
    {
        this->myHashes[frame] = hash;
        while (!this->myHashes.empty() && this->myHashes.begin()->first + HashWindow < frame)
        {
            this->myHashes.erase(this->myHashes.begin());
        }

        if (this->info.isHost)
        {
            // compare with the hashes that arrived before the host got here
            for (auto& [player, hashes] : this->otherHashes)
            {
                auto it = hashes.find(frame);
                if (it != hashes.end())
                {
                    uint32_t theirs = it->second;
                    hashes.erase(it);
                    this->CompareHashLocked(player, frame, theirs, events);
                }
                while (!hashes.empty() && hashes.begin()->first + HashWindow < frame)
                {
                    hashes.erase(hashes.begin());
                }
            }
        }
        else if (frame + 1 >= this->hashesSentThrough + HashBatch && this->hostPeer != InvalidPeer)
        {
            // the last few batches: each hash goes out HashCopies times
            uint32_t first = frame + 1 >= HashCopies * HashBatch ? frame + 1 - HashCopies * HashBatch : 0;
            PacketWriter message;
            size_t countOffset;
            message.U8(MsgHashes).U32(first);
            countOffset = message.Size();
            message.U8(0);
            uint8_t count = 0;
            for (uint32_t f = first; f <= frame; f++)
            {
                auto it = this->myHashes.find(f);
                if (it == this->myHashes.end())
                {
                    break;
                }
                message.U32(it->second);
                count++;
            }
            message.Patch(countOffset, count);
            this->transport.Send(this->hostPeer, Channel::Input, message.Data());
            this->hashesSentThrough = frame + 1;
        }
    }
}

int Session::Sync(m64p_netplay_new_sync kind, void* data, unsigned int size)
{
    std::unique_lock<std::mutex> lock(this->mutex);

    if (this->info.isHost)
    {
        if (!this->gameRunning)
        {
            return 0;
        }

        PacketWriter message;
        message.U8(MsgSync).U8(static_cast<uint8_t>(kind)).Bytes(data, size);
        this->BroadcastLocked(message.Data());
        return 1;
    }

    this->condition.wait(lock, [&] {
        return this->ended || !this->gameRunning || this->syncData.count(kind) != 0;
    });

    auto it = this->syncData.find(kind);
    if (it == this->syncData.end() || it->second.size() != size)
    {
        return 0;
    }

    if (size > 0)
    {
        std::memcpy(data, it->second.data(), size);
    }
    return 1;
}

int Session::ConfigurePorts(const m64p_netplay_new_port local[4], m64p_netplay_new_port ports[4])
{
    std::unique_lock<std::mutex> lock(this->mutex);

    if (!this->gameRunning)
    {
        return 0;
    }

    uint8_t me = this->info.myId;

    // this machine's first controller drives its first port, the second its second, ...
    std::vector<int> myPorts;
    auto mine = this->streams.find(me);
    if (mine != this->streams.end())
    {
        myPorts = mine->second.ports;
    }

    std::vector<uint8_t> myPlugins;
    for (size_t k = 0; k < myPorts.size(); k++)
    {
        myPlugins.push_back(static_cast<uint8_t>(local[k].present ? local[k].plugin : PLUGIN_NONE));
    }

    if (this->info.isHost)
    {
        this->portPlugins[me] = myPlugins;

        // wait until every player with ports told us their paks
        this->condition.wait(lock, [&] {
            if (this->ended || !this->gameRunning)
            {
                return true;
            }
            for (auto& [player, stream] : this->streams)
            {
                if (this->portPlugins.count(player) == 0 && (player == HostPlayer || this->playerPeers.count(player) != 0))
                {
                    return false;
                }
            }
            return true;
        });

        if (this->ended || !this->gameRunning)
        {
            return 0;
        }

        for (int i = 0; i < 4; i++)
        {
            this->portTable[i].present = 0;
            this->portTable[i].plugin  = PLUGIN_NONE;
        }
        for (auto& [player, stream] : this->streams)
        {
            const std::vector<uint8_t>& plugins = this->portPlugins[player];
            for (size_t k = 0; k < stream.ports.size(); k++)
            {
                int port = stream.ports[k];
                this->portTable[port].present = 1;
                this->portTable[port].plugin  = k < plugins.size() ? plugins[k] : PLUGIN_NONE;
            }
        }
        this->hasPortTable = true;

        PacketWriter message;
        message.U8(MsgPortTable);
        for (int i = 0; i < 4; i++)
        {
            message.U8(static_cast<uint8_t>(this->portTable[i].present)).U8(static_cast<uint8_t>(this->portTable[i].plugin));
        }
        this->BroadcastLocked(message.Data());
    }
    else
    {
        if (this->hostPeer == InvalidPeer)
        {
            return 0;
        }

        if (!myPorts.empty())
        {
            PacketWriter message;
            message.U8(MsgPortInfo).U8(static_cast<uint8_t>(myPlugins.size()));
            for (uint8_t plugin : myPlugins)
            {
                message.U8(plugin);
            }
            this->transport.Send(this->hostPeer, Channel::Control, message.Data());
        }

        this->condition.wait(lock, [&] { return this->ended || !this->gameRunning || this->hasPortTable; });
        if (!this->hasPortTable || this->ended || !this->gameRunning)
        {
            return 0;
        }
    }

    for (int i = 0; i < 4; i++)
    {
        ports[i].present          = this->portTable[i].present;
        ports[i].plugin           = this->portTable[i].plugin;
        ports[i].local_controller = -1;
    }
    for (size_t k = 0; k < myPorts.size(); k++)
    {
        ports[myPorts[k]].local_controller = static_cast<int>(k);
    }

    return 1;
}

void Session::Sample(unsigned int frame, const m64p_netplay_new_input local[4])
{
    {
        std::lock_guard<std::mutex> lock(this->mutex);
        if (!this->gameRunning)
        {
            return;
        }

        this->lastSampled = frame;
        uint8_t me = this->info.myId;

        // this machine's controllers drive its own stream
        auto mine = this->streams.find(me);
        if (mine != this->streams.end())
        {
            Stream& stream = mine->second;
            for (size_t k = 0; k < stream.ports.size(); k++)
            {
                stream.latest[k] = local[k].buttons;
                // a pak switch goes into exactly one frame, wherever this stream is written
                if (local[k].pak >= 0)
                {
                    this->RouteEventLocked(stream, k, static_cast<uint8_t>(local[k].pak));
                }
            }

            // another machine writes this stream: send it the input
            if (stream.authority != me)
            {
                PacketWriter message;
                message.U8(MsgInputUpdate).U8(me).U32(++this->updateSequence).U8(static_cast<uint8_t>(stream.latest.size()));
                for (uint32_t value : stream.latest)
                {
                    message.U32(value);
                }
                this->SendToPlayerLocked(stream.authority, Channel::Input, message.Data());
            }
        }

        // write every stream this machine is the authority of
        for (auto& [player, stream] : this->streams)
        {
            this->WriteAuthoredLocked(stream, static_cast<int64_t>(frame) + this->LagLocked(stream));
        }

        this->SendFramesLocked();
    }

    this->condition.notify_all();
}

int Session::GetInput(unsigned int frame, int port, m64p_netplay_new_input* input)
{
    std::unique_lock<std::mutex> lock(this->mutex);

    input->buttons = 0;
    input->pak     = -1;

    if (port < 0 || port > 3 || this->owners[port] == NoPlayer)
    {
        return this->gameRunning ? 1 : 0;
    }

    auto it = this->streams.find(this->owners[port]);
    if (it == this->streams.end())
    {
        return 0;
    }
    Stream& stream = it->second;

    size_t k = std::find(stream.ports.begin(), stream.ports.end(), port) - stream.ports.begin();
    auto answer = [&](const std::vector<uint32_t>& values, const std::vector<uint8_t>& events) {
        // (the state dump mark is for the session, see StateDumpPath)
        uint8_t pak    = static_cast<uint8_t>(events[k] & ~DumpMark);
        input->buttons = values[k];
        input->pak     = pak != 0 ? pak : -1;
        return 1;
    };

    bool ended = false;
    const Stream::Used* used = this->FetchLocked(lock, stream, frame, &ended);
    if (ended)
    {
        return 0;
    }
    if (used != nullptr)
    {
        return answer(used->values, used->events);
    }

    std::vector<uint32_t> values(stream.ports.size());
    std::vector<uint8_t> events(stream.ports.size());
    for (size_t i = 0; i < stream.ports.size(); i++)
    {
        values[i] = stream.frames[static_cast<size_t>(frame) * stream.ports.size() + i];
        events[i] = stream.events[static_cast<size_t>(frame) * stream.ports.size() + i];
    }
    return answer(values, events);
}

Session::Stream::Used* Session::FetchLocked(std::unique_lock<std::mutex>& lock, Stream& stream, uint32_t frame,
                                                  bool* ended)
{
    *ended = false;

    // a frame this machine already used and that isn't final yet: the same
    // input for every read during this run of the frame
    auto used = stream.used.find(frame);
    if (used != stream.used.end())
    {
        return &used->second;
    }

    // the lock is let go while waiting; if the game ended and another one
    // started meanwhile, the streams were replaced, so stream isn't valid
    const uint32_t game = this->gameNumber;
    auto sameGame = [&]() { return !this->ended && this->gameRunning && this->gameNumber == game; };

    // (the "Waiting for" notice goes away by itself on screen a few seconds
    // later, so nothing says when the wait is over)
    uint64_t waitStart = now_ms();
    bool noticed = false;

    // (for the margin, see MeasureMarginLocked)
    const bool present = stream.count > frame;
    const uint64_t waitStartUs = now_us();
    bool pausedMeanwhile = false;

    // Rollback guesses instead, as long as it can go back far enough
    while (sameGame() && stream.count <= frame && !this->CanGuessLocked(frame))
    {
        this->condition.wait_for(lock, std::chrono::milliseconds(50));

        // while paused, everyone waits on purpose
        if (this->info.paused)
        {
            waitStart = now_ms();
            pausedMeanwhile = true;
        }

        if (!noticed && sameGame() && now_ms() - waitStart >= WaitingNoticeMs && stream.count <= frame)
        {
            noticed = true;
            std::string name = this->PlayerNameLocked(stream.authority);
            lock.unlock();
            this->Emit(EventType::Waiting, name);
            lock.lock();
        }
    }

    if (!sameGame())
    {
        *ended = true;
        return nullptr;
    }

    const uint64_t waited = now_us() - waitStartUs;
    this->waitedUs += waited;
    if (!pausedMeanwhile)
    {
        this->MeasureMarginLocked(stream, frame, present, waited);
    }

    if (stream.count <= frame)
    {
        Stream::Used guess = this->GuessLocked(stream, frame);
        this->info.rollback.guessedFrames++;
        auto it = stream.used.emplace(frame, std::move(guess)).first;
        return &it->second;
    }

    // final
    return nullptr;
}

int Session::FrameEnd(unsigned int frame, unsigned int busyUs, unsigned int frameUs, int flags)
{
    std::unique_lock<std::mutex> lock(this->mutex);

    // a frame re-run after a rollback: nothing waits for it, and it isn't timed
    if (flags & M64P_NETPLAY_NEW_RERUN)
    {
        this->timing.reruns++;
        return (this->ended || !this->gameRunning) ? -1 : 0;
    }

    // (the frame's duration at full speed doesn't matter: everything is in frames)
    (void)frameUs;
    this->SampleFrameLocked(busyUs);

    // a paused game waits here, at the end of a frame (which doesn't make
    // the frame after it look slow)
    if (this->info.paused)
    {
        while (this->info.paused && !this->ended && this->gameRunning)
        {
            this->condition.wait_for(lock, std::chrono::milliseconds(50));
        }
        this->lastFrameEndUs = now_us();
    }

    if (this->ended || !this->gameRunning)
    {
        return -1;
    }

    // Catching up: if the frames this machine waits for are further ahead
    // than their lag explains, it fell behind, so it runs without the speed
    // limiter until it's back. A machine that writes no frames (a spectator,
    // or anyone but the authority) keeps a small buffer instead.
    bool writesAny = false;
    for (auto& [player, stream] : this->streams)
    {
        writesAny = writesAny || stream.authority == this->info.myId;
    }

    int64_t leastAhead = INT64_MAX;
    for (auto& [player, stream] : this->streams)
    {
        if (stream.authority == this->info.myId)
        {
            continue;
        }
        int64_t ahead = static_cast<int64_t>(stream.count) - static_cast<int64_t>(frame) - 1;
        if (writesAny)
        {
            ahead -= this->LagLocked(stream);
        }
        leastAhead = std::min(leastAhead, ahead);
    }

    int result = 0;
    if (leastAhead != INT64_MAX && (writesAny ? (leastAhead >= 2) : (leastAhead >= 4)))
    {
        result |= M64P_NETPLAY_NEW_SKIP_LIMITER;
    }
    if (this->AheadLocked(frame))
    {
        result |= M64P_NETPLAY_NEW_SLOW_DOWN;
    }
    return result;
}

//
// Rollback
//

uint32_t Session::ConfirmedLocked(void)
{
    // the first frame some stream doesn't have yet
    uint32_t confirmed = UINT32_MAX;
    for (auto& [player, stream] : this->streams)
    {
        confirmed = std::min(confirmed, stream.count);
    }
    return confirmed;
}

bool Session::SnapshotNeededLocked(uint32_t frame) const
{
    if (!this->gameRunning || this->ended || this->info.mode != Mode::Rollback || !this->streams.count(this->info.myId))
    {
        return false;
    }

    for (const auto& [player, stream] : this->streams)
    {
        // count includes only consecutive frames with all message bodies.
        if (stream.count > frame)
        {
            continue;
        }

        // At zero lag our input isn't written yet. Sample writes it before
        // the core asks for input. Never assume that for a gap, a handoff
        // to another writer, or a re-run (which won't sample again).
        if (player == this->info.myId && stream.authority == player && stream.count == frame &&
            stream.nextWrite == frame && this->lastSampled < frame)
        {
            continue;
        }
        return true;
    }
    return false;
}

bool Session::CanGuessLocked(uint32_t frame)
{
    // spectators have no input to feel late, so they wait
    if (this->info.mode != Mode::Rollback || this->streams.count(this->info.myId) == 0)
    {
        return false;
    }

    // nor past the end of a frame where a state loads, until it's loaded:
    // nothing goes back past a loaded state (see LoadState)
    if (!this->stateLoads.empty() && frame > this->stateLoads.begin()->first)
    {
        return false;
    }

    // The core must be able to go back to a frame at or before the first
    // one that isn't final, and not too far: a rollback re-runs every frame
    // from there. (A frame whose input had all arrived gets no snapshot, so
    // the newest one can be old, from before the game was last in Rollback.)
    uint32_t confirmed = this->ConfirmedLocked();
    auto newest = this->snapshots.upper_bound(confirmed);
    if (newest == this->snapshots.begin())
    {
        return false;
    }
    return frame < *std::prev(newest) + RollbackWindow;
}

Session::Stream::Used Session::GuessLocked(const Stream& stream, uint32_t frame)
{
    // the frame itself if it arrived (it isn't final while frames before it
    // are missing), otherwise the player's latest input; never a pak switch
    size_t width = stream.ports.size();
    Stream::Used guess;
    guess.values.assign(width, 0);
    guess.events.assign(width, 0);

    int64_t from = -1;
    if (frame < stream.known.size() && stream.known[frame])
    {
        from = frame;
    }
    else
    {
        for (int64_t f = std::min<int64_t>(frame, stream.known.size()) - 1; f >= 0; f--)
        {
            if (stream.known[static_cast<size_t>(f)])
            {
                from = f;
                break;
            }
        }
    }

    if (from >= 0)
    {
        for (size_t k = 0; k < width; k++)
        {
            guess.values[k] = stream.frames[static_cast<size_t>(from) * width + k];
            if (from == frame)
            {
                guess.events[k] = stream.events[static_cast<size_t>(from) * width + k];
            }
        }
        // a frame that arrived has its messages (once their bytes have
        // arrived too, or the plugin couldn't read them); a guess has none
        if (from == frame && this->HasBodiesLocked(stream, frame))
        {
            guess.messages = this->MessagesOfLocked(stream, frame);
        }
    }
    return guess;
}

void Session::CheckUsedLocked(Stream& stream, uint32_t from, uint32_t to)
{
    // frames from..to-1 became final: was the input used for them right?
    size_t width = stream.ports.size();
    auto it = stream.used.lower_bound(from);
    while (it != stream.used.end() && it->first < to)
    {
        uint32_t frame = it->first;
        bool same = true;
        for (size_t k = 0; k < width; k++)
        {
            same = same && it->second.values[k] == stream.frames[static_cast<size_t>(frame) * width + k] &&
                   it->second.events[k] == stream.events[static_cast<size_t>(frame) * width + k];
        }
        // and the same messages (a guess has none), if the plugin read them:
        // it reads a frame's messages MessageDelayFrames later, which is
        // after the frame is final, except on a machine that fell behind
        bool sameMessages = !it->second.messagesRead || it->second.messages == this->MessagesOfLocked(stream, frame);
        if (same && !sameMessages)
        {
            this->info.rollback.messageMisses++;
        }
        same = same && sameMessages;
        if (!same && (this->mismatch < 0 || frame < this->mismatch))
        {
            this->mismatch = frame;
        }
        it = stream.used.erase(it);
    }
}

bool Session::AheadLocked(uint32_t frame)
{
    // Rollback's time sync. Nothing makes a machine wait for the others
    // while it can guess, so a slightly faster one drifts ahead and ends up
    // guessing all the time (and rolling back the most). Between this
    // machine and each other player, how many frames each guesses is minus
    // its margin with the lag (see MeasureMarginLocked); running ahead of
    // the other makes this machine guess more by as much as the other
    // guesses less. Each should guess as many frames as it can re-run in a
    // frame's spare time (its hide, which its lag is lowered by), so the one
    // that guesses more than that, compared to the other, by more than a
    // frame holds itself back a little until it's level. Only that one: it
    // goes by both machines' margins, so they can't both think they're ahead.
    (void)frame;
    if (this->info.mode != Mode::Rollback || this->streams.count(this->info.myId) == 0)
    {
        return false;
    }
    const PlayerInfo* me = this->info.Find(this->info.myId);
    if (me == nullptr || me->ports == 0)
    {
        return false;
    }

    for (const PlayerInfo& other : this->info.players)
    {
        auto mine   = this->margins.find(other.id);
        auto report = this->syncReports.find(other.id);
        if (other.id == me->id || other.ports == 0 || mine == this->margins.end() ||
            mine->second.samples < MarginSamples || report == this->syncReports.end())
        {
            continue;
        }
        auto theirs = report->second.margins.find(me->id);
        if (theirs == report->second.margins.end())
        {
            continue;
        }
        double myGuesses    = -(mine->second.value + other.lag);
        double theirGuesses = -(theirs->second + me->lag);
        double over = (myGuesses - this->hide) - (theirGuesses - report->second.hide);
        if (over / 2.0 > 0.5)
        {
            return true;
        }
    }
    return false;
}

int Session::Rollback(unsigned int nextFrame, unsigned int* confirmed, int* snapshot)
{
    std::vector<Event> events;
    int target = -1;
    {
        std::lock_guard<std::mutex> lock(this->mutex);
        *snapshot = 0;
        *confirmed = nextFrame;
        if (this->ended || !this->gameRunning)
        {
            return -1;
        }

        *confirmed = std::min<uint32_t>(this->ConfirmedLocked(), nextFrame);

        if (this->mismatch >= 0)
        {
            // back to the newest saved frame at or before the wrong one
            auto it = this->snapshots.upper_bound(static_cast<uint32_t>(this->mismatch));
            if (it == this->snapshots.begin())
            {
                // (can't happen: nothing is guessed without a saved frame before it;
                // a desync, as this game keeps the wrong guess)
                events.push_back({EventType::Desync, "Couldn't go back to frame " + std::to_string(this->mismatch) +
                                                      " to correct a wrong guess", {}});
            }
            else
            {
                target = static_cast<int>(*std::prev(it));
                uint32_t to = static_cast<uint32_t>(target);

                // what happened after it is undone: the core's saves, the
                // input used and the hashes taken
                this->snapshots.erase(this->snapshots.upper_bound(to), this->snapshots.end());
                for (auto& [player, stream] : this->streams)
                {
                    stream.used.erase(stream.used.lower_bound(to), stream.used.end());
                }
                this->provisionalHashes.erase(this->provisionalHashes.lower_bound(to), this->provisionalHashes.end());

                RollbackStats& stats = this->info.rollback;
                stats.rollbacks++;
                stats.framesRerun += nextFrame - to;
                stats.deepest = std::max(stats.deepest, nextFrame - to);

                // the marked frame is run again: so is its state dump
                if (!this->dumpFinal && this->dumpFrame >= to)
                {
                    this->dumpSaved = false;
                }
            }
            this->mismatch = -1;
        }
        this->CheckDumpFinalLocked();

        *snapshot = target < 0 && this->SnapshotNeededLocked(nextFrame);

        this->FinalizeHashesLocked(events);
    }
    this->Emit(events);
    return target;
}

void Session::Snapshot(unsigned int frame, int kept)
{
    std::lock_guard<std::mutex> lock(this->mutex);
    if (kept)
    {
        this->timing.saves++;
        this->snapshots.insert(frame);
    }
    else
    {
        this->snapshots.erase(frame);
    }
}

//
// Game Mods messages
//

int Session::SendPluginMessage(const void* data, unsigned int size)
{
    std::lock_guard<std::mutex> lock(this->mutex);
    if (this->ended || !this->gameRunning || size > M64P_NETPLAY_NEW_MAX_MESSAGE || (data == nullptr && size > 0))
    {
        return 0;
    }
    const uint8_t* bytes = static_cast<const uint8_t*>(data);
    std::vector<uint8_t> message(bytes, bytes + size);

    if (!this->info.isHost)
    {
        // the host numbers it and passes it on
        if (this->hostPeer == InvalidPeer)
        {
            return 0;
        }
        PacketWriter packet;
        packet.U8(MsgNewMessage).Bytes(message);
        this->transport.Send(this->hostPeer, Channel::Control, packet.Data());
        return 1;
    }

    Stream* stream = this->MessageStreamLocked();
    if (stream == nullptr)
    {
        return 0;
    }
    this->AddMessageLocked(*stream, std::move(message));
    return 1;
}

bool Session::MessagesAtLocked(std::unique_lock<std::mutex>& lock, uint32_t frame, std::vector<uint32_t>& messages)
{
    messages.clear();
    Stream* stream = this->MessageStreamLocked();
    if (stream == nullptr || !this->gameRunning || frame < MessageDelayFrames)
    {
        return false;
    }

    // the messages the frame MessageDelayFrames back carries, waited for like
    // its input (it has arrived by now, except on a machine that fell behind)
    uint32_t carrier = frame - MessageDelayFrames;
    bool ended = false;
    Stream::Used* used = this->FetchLocked(lock, *stream, carrier, &ended);
    if (ended)
    {
        return false;
    }
    if (used != nullptr)
    {
        used->messagesRead = true;
    }

    messages = used != nullptr ? used->messages : this->MessagesOfLocked(*stream, carrier);
    return !messages.empty();
}

const void* Session::GetPluginMessage(unsigned int frame, unsigned int index, unsigned int* size)
{
    std::unique_lock<std::mutex> lock(this->mutex);
    *size = 0;

    // (the host's pacing and states aren't the plugin's: the core gets them
    // from Pacing and LoadState)
    std::vector<uint32_t> messages;
    this->MessagesAtLocked(lock, frame, messages);
    std::erase_if(messages, [this](uint32_t seq) {
        return this->pacingMessages.count(seq) != 0 || this->stateMessages.count(seq) != 0;
    });
    if (index >= messages.size())
    {
        return nullptr;
    }

    // (always there: a frame isn't final, or guessed with its messages,
    // without their bytes) a copy, which stays valid until the next call
    auto body = this->messageBodies.find(messages[index]);
    if (body == this->messageBodies.end())
    {
        return nullptr;
    }
    this->messageBuffer = body->second;
    *size = static_cast<unsigned int>(this->messageBuffer.size());
    static const uint8_t empty = 0;
    return this->messageBuffer.empty() ? &empty : this->messageBuffer.data();
}

int Session::Speaker(void)
{
    // the host talks to the outside for everyone (a session without its host
    // is over, so this doesn't change during a game)
    std::lock_guard<std::mutex> lock(this->mutex);
    return this->gameRunning && this->info.isHost ? 1 : 0;
}

//
// Pacing: the speed factor and the speed limiter
//

int Session::CoreRequestPacing(void* context, int speedFactor, int limiter)
{
    return static_cast<Session*>(context)->RequestPacing(speedFactor, limiter);
}

int Session::CorePacing(void* context, unsigned int frame, int* speedFactor, int* limiter)
{
    return static_cast<Session*>(context)->Pacing(frame, speedFactor, limiter);
}

int Session::RequestPacing(int speedFactor, int limiter)
{
    // Only the host changes them, for everyone, and only in Lockstep: in the
    // other modes a machine runs on without waiting for the others (on
    // guesses in Rollback, on one writer's frames in Authority and Golf), so
    // a faster one would leave the rest behind. The session switches to
    // Lockstep first.
    Mode mode;
    uint8_t authorityPlayer;
    {
        std::lock_guard<std::mutex> lock(this->mutex);
        if (!this->info.isHost || this->ended || !this->gameRunning)
        {
            return 0;
        }
        mode            = this->info.mode;
        authorityPlayer = this->info.authorityPlayer;
    }
    std::string error;
    if (mode != Mode::Lockstep && !this->SetMode(Mode::Lockstep, authorityPlayer, error))
    {
        return 0;
    }

    std::lock_guard<std::mutex> lock(this->mutex);
    if (this->ended || !this->gameRunning)
    {
        return 0;
    }
    if (speedFactor > 0)
    {
        this->pacingSpeed = speedFactor;
    }
    if (limiter >= 0)
    {
        this->pacingLimiter = limiter != 0;
    }
    this->SendPacingLocked();
    return 1;
}

void Session::SendPacingLocked(void)
{
    // (host) a message like the Game Mods', so it applies at the same
    // frame on every machine, MessageDelayFrames after the frame carrying it
    Stream* stream = this->MessageStreamLocked();
    if (stream == nullptr)
    {
        return;
    }
    uint16_t speed = static_cast<uint16_t>(this->pacingSpeed);
    this->AddMessageLocked(*stream,
                           {static_cast<uint8_t>(speed & 0xFF), static_cast<uint8_t>(speed >> 8),
                            static_cast<uint8_t>(this->pacingLimiter ? 1 : 0)},
                           MessageKind::Pacing);
}

int Session::Pacing(unsigned int frame, int* speedFactor, int* limiter)
{
    std::unique_lock<std::mutex> lock(this->mutex);
    std::vector<uint32_t> messages;
    if (!this->MessagesAtLocked(lock, frame, messages))
    {
        return 0;
    }
    // the last one, if a frame carries several
    int found = 0;
    for (uint32_t seq : messages)
    {
        auto body = this->messageBodies.find(seq);
        if (this->pacingMessages.count(seq) == 0 || body == this->messageBodies.end() || body->second.size() != 3)
        {
            continue;
        }
        *speedFactor = body->second[0] | (body->second[1] << 8);
        *limiter     = body->second[2];
        found        = 1;
    }
    return found;
}


//
// Desync diagnostics
//

int Session::CoreLogHashParts(void* context, unsigned int ready)
{
    return static_cast<Session*>(context)->LogHashParts(ready);
}

const char* Session::CoreStateDumpPath(void* context, unsigned int frame)
{
    return static_cast<Session*>(context)->StateDumpPath(frame);
}

void Session::RequestDumpLocked(void)
{
    // (host) Once per game, however often the games drift apart and back:
    // the mark goes into the next frame the stream's authority writes, the
    // host's own next frame when it writes its stream
    if (!this->info.isHost || this->dumpRequested)
    {
        return;
    }
    Stream* stream = this->MessageStreamLocked();
    if (stream == nullptr)
    {
        return;
    }
    this->dumpRequested = true;
    this->RouteEventLocked(*stream, 0, DumpMark);
}

bool Session::MarkedLocked(const Stream& stream, uint32_t frame)
{
    // a frame that wasn't final when this machine ran it has the input it ran
    // with (a guess never has the mark); a final one has its own
    auto used = stream.used.find(frame);
    if (used != stream.used.end())
    {
        return !used->second.events.empty() && (used->second.events[0] & DumpMark) != 0;
    }
    return frame < stream.count && (stream.events[static_cast<size_t>(frame) * stream.ports.size()] & DumpMark) != 0;
}

void Session::CheckDumpFinalLocked(void)
{
    // the run of the marked frame the core saved is final once every frame
    // up to it is, unless one of them was guessed wrong (then it's run again)
    if (this->dumpSaved && !this->dumpFinal && this->ConfirmedLocked() > this->dumpFrame &&
        (this->mismatch < 0 || this->mismatch > this->dumpFrame))
    {
        this->dumpFinal = true;
    }
}

int Session::LogHashParts(unsigned int ready)
{
    std::lock_guard<std::mutex> lock(this->mutex);
    if (!this->gameRunning)
    {
        this->partsToLog.clear();
        return -1;
    }
    // in order; a frame this machine hasn't got a final hash for yet waits
    if (this->partsToLog.empty() || this->partsToLog.front() >= ready)
    {
        return -1;
    }
    uint32_t frame = this->partsToLog.front();
    this->partsToLog.pop_front();
    return static_cast<int>(frame);
}

const char* Session::StateDumpPath(unsigned int frame)
{
    std::vector<Event> events;
    const char* path = nullptr;
    {
        std::lock_guard<std::mutex> lock(this->mutex);
        Stream* stream = this->MessageStreamLocked();
        if (this->ended || !this->gameRunning || this->dumpFinal || stream == nullptr || !this->MarkedLocked(*stream, frame))
        {
            return nullptr;
        }

        // Only the game's first mark counts. One on an earlier frame than
        // the one seen so far can turn up after a rollback, when the host sent
        // the mark again (see RequeueMessagesLocked).
        if (this->dumpFrame >= 0 && frame > this->dumpFrame)
        {
            return nullptr;
        }
        if (frame != this->dumpFrame)
        {
            // named so that every machine's file of the same desync pairs up
            // with the others' (the frame, and who saved it)
            std::string name = this->local.name;
            for (char& c : name)
            {
                if (!std::isalnum(static_cast<unsigned char>(c)) && c != '-' && c != '_')
                {
                    c = '_';
                }
            }
            if (name.empty())
            {
                name = "Player" + std::to_string(this->info.myId + 1);
            }
            std::time_t now = std::time(nullptr);
            char time[32] = "";
            std::strftime(time, sizeof(time), "%Y-%m-%d_%H-%M-%S", std::localtime(&now));
            std::string directory = this->dumpDirectory;
            if (!directory.empty() && directory.back() != '/' && directory.back() != '\\')
            {
                directory += '/';
            }
            this->dumpFrame = frame;
            this->dumpRuns  = 0;
            this->dumpPath  = directory + "RMG-desync-" + time + "-frame" + std::to_string(frame) + "-" + name + ".st";
        }

        // Every run of the frame is saved, over the last one, so the file
        // is from the final run
        this->dumpRuns++;
        this->dumpSaved = true;
        this->CheckDumpFinalLocked();
        events.push_back({EventType::Log, (this->dumpRuns == 1 ? "Saving this machine's state at the end of frame " :
                                                                 "Saving this machine's state again (a rollback ran it again) at the end of frame ") +
                                              std::to_string(frame) + ", to compare with the other players', to " + this->dumpPath, {}});
        path = this->dumpPath.c_str();
    }
    this->Emit(events);
    return path;
}
