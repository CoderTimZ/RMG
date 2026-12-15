/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 *  Copyright (C) 2020-2026 Rosalie Wanders <rosalie@mailbox.org>
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License version 3.
 *  You should have received a copy of the GNU General Public License
 *  along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#ifndef RMG_NETPLAY_NEW_SESSION_HPP
#define RMG_NETPLAY_NEW_SESSION_HPP

#include "Md5.hpp"
#include "Nat.hpp"
#include "Packet.hpp"
#include "Transport.hpp"

#include <RMG-Core/m64p/api/m64p_types.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <thread>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace NetplayNew
{
// bump whenever messages change; machines with different versions can't play together
constexpr uint32_t ProtocolVersion = 19;
constexpr uint16_t DefaultPort     = 6420;
// players and spectators, including the host
constexpr int MaxPlayers = 8;
constexpr uint8_t NoPlayer = 0xFF;
constexpr uint8_t HostPlayer = 0;
// Maximum input delay in frames for Lockstep and Rollback
constexpr uint8_t MaxLag = 60;
// the biggest game the host sends to a guest who doesn't have it (the
// biggest N64 cartridge); a bigger one isn't sent, or accepted
constexpr uint32_t MaxGameBytes = 64 * 1024 * 1024;
// the biggest Game Mods package the host sends (RMG-Core caps a package's
// assets at 64 MB)
constexpr uint32_t MaxModsBytes = 96 * 1024 * 1024;

// Who writes each player's input frames
enum class Mode : uint8_t
{
    // every player writes their own input and waits for everyone else's;
    // one player lagging lags everyone
    Lockstep = 0,
    // one player writes everyone's input from what they send; only the
    // players who lag fall behind
    Authority = 1,
    // like Authority, but whoever starts playing becomes the authority
    Golf = 2,
    // like Lockstep, but instead of waiting for another player's input,
    // guess it (their last input) and go back to correct the game when the
    // guess was wrong.
    Rollback = 3,
};

// whether every player writes their own input (Lockstep and Rollback)
inline bool OwnersWrite(Mode mode)
{
    return mode == Mode::Lockstep || mode == Mode::Rollback;
}

// Rollback: how many frames ahead of the input that has arrived a game may
// run on guesses; past that it waits, as in Lockstep
constexpr uint32_t RollbackWindow = 8;
// Rollback: the most frames of the delay to the other players a machine
// covers by guessing instead of by lag (it covers as many as it can re-run
// in a frame's spare time, up to this). Rollbacks this short are hard to
// see; the rest is lag, as in Lockstep.
constexpr uint32_t RollbackHide = 3;
// Sync: how many reads of a player's input a margin needs before the lag and
// the time sync go by it (about half a second)
constexpr uint32_t MarginSamples = 30;
// Game Mods messages apply this many frames after the input frame
// that carries them. That's more than the Rollback window, so by the time a
// machine runs the frame a message applies at, the frame carrying it has
// arrived (nobody guesses that far ahead): a message never makes a guess wrong.
constexpr uint32_t MessageDelayFrames = RollbackWindow + 2;

// Games that are best played in golf mode, and which buttons count as
// "starting to play" in them (the rest, like looking around, don't).
// Returns false for other games.
bool IsGolfGame(const std::string& internalName, uint32_t& mask);

// The host's automatic lag for one player. The estimate keeps updating
// during a manual override so Auto can resume immediately.
struct LagState
{
    uint8_t automatic = 0;
    int lowerChecks = 0;
    bool justLowered = false;
    int retryChecks = 0;

    void Update(uint8_t needed, bool autoLockstep);
};

struct PlayerInfo
{
    uint8_t id = NoPlayer;
    std::string name;
    // bit i set: this player has N64 port i+1. No ports: spectator
    uint8_t ports = 0;
    // input delay in frames (VIs), used in Lockstep and Rollback modes
    uint8_t lag = 0;
    // round trip time to the host in milliseconds
    uint16_t ping = 0;
    // whether this player has the session's game (in their ROM browser, or
    // received from the host)
    bool hasGame = false;
    // while the host sends this player the game, or during a game a state
    // it loaded: how much of it they have, in percent; -1 otherwise
    int receiving = -1;
    std::string version;
    std::string rspPlugin;
    std::string gfxPlugin;
    // why this player's machine can't roll back, or empty
    std::string rollbackProblem;
};

// what Rollback mode did on this machine during the current game
struct RollbackStats
{
    // frames whose input was guessed (for at least one player)
    uint64_t guessedFrames = 0;
    // times the game went back, and the frames it re-ran
    uint64_t rollbacks = 0;
    uint64_t framesRerun = 0;
    // the most frames re-run at once
    uint32_t deepest = 0;
    // guesses that were wrong only about Game Mods messages (none are
    // expected: see MessageDelayFrames)
    uint64_t messageMisses = 0;
};

struct SessionInfo
{
    bool connected = false;
    bool isHost    = false;
    uint8_t myId   = NoPlayer;
    std::string gameName;
    std::string gameMD5;
    // the size of the game the host sends to players who don't have it, in
    // bytes (0: it can't send it)
    uint32_t gameSize = 0;
    // whether a game is being played
    bool playing = false;
    std::vector<PlayerInfo> players;

    Mode mode = Mode::Lockstep;
    // Host's session-wide setting. Guests receive the effective delays in PlayerInfo.
    std::optional<uint8_t> manualLag;
    // in Authority mode: who writes everyone's input
    uint8_t authorityPlayer = HostPlayer;
    // in Golf mode: input that hands the authority over (see IsGolfGame)
    uint32_t golfMask = 0xFFFFFFFF;

    bool paused = false;
    std::string pausedBy;

    // host: whether the router forwards the session's UDP port (see Session::MapPort)
    enum class PortMapping
    {
        Off,
        Pending,
        Mapped,
        Failed,
    };
    PortMapping portMapping = PortMapping::Off;
    uint16_t port = 0;
    // how it was mapped ("UPnP" or "NAT-PMP"), the router's public IPv4 address,
    // and why it failed or a warning
    std::string portMappingMethod;
    std::string publicAddress;
    std::string portMappingMessage;

    // during a game: who writes each player's input (player -> player)
    std::map<uint8_t, uint8_t> inputBy;

    // during a game: players whose game is apart from the host's now, and the
    // frame where it drifted apart (player -> frame); a player whose hashes
    // match the host's again is taken out
    std::map<uint8_t, uint32_t> desyncs;

    // during a game, on this machine (Rollback mode)
    RollbackStats rollback;

    // during a game, on the host: Game Mods messages it sent to a
    // stream's authority again because a player who wrote that stream left
    // (the messages may have gone with them)
    uint32_t messagesResent = 0;

#ifdef NETPLAY_NEW_TESTS
    // (tests) the largest Frames message this machine sent, in bytes
    size_t largestFrames = 0;
#endif // NETPLAY_NEW_TESTS

    const PlayerInfo* Find(uint8_t id) const
    {
        for (const PlayerInfo& player : this->players)
        {
            if (player.id == id)
            {
                return &player;
            }
        }
        return nullptr;
    }
};

// what this machine tells the others about itself
struct LocalInfo
{
    std::string name;
    std::string version;
    std::string rspPlugin;
    std::string gfxPlugin;
    // why this machine can't roll back (its video or RSP plugin), or empty
    std::string rollbackProblem;
};

enum class EventType
{
    // joined the host's session (guest)
    Connected,
    // the players, ports, lag, pings, mode or authorities changed
    StateChanged,
    // a game starts now; the cheats are the host's
    GameStarting,
    // the game ended for everyone; text says why
    GameEnded,
    // waiting for another player's input; text names them
    Waiting,
    // the game was paused or resumed; text names who did it
    Paused,
    Resumed,
    // a player's game drifted apart from the host's; text says who and where
    Desync,
    // a player's game is the same as the host's again; text says who and where
    Resync,
    // something to tell the user
    Message,
    // something for the log only (desync diagnostics)
    Log,
    // local performance sample for the log file, outside the session chat
    Timing,
    // (guest) the game the host sent arrived, and its MD5 is the session's
    // game's; TakeReceivedGame has it
    GameReceived,
    // (guest) the host's Game Mods package arrived (ModsData has it); text
    // says so, for the log
    ModsReceived,
    // the session is over; text says why
    Ended,
};

struct Event
{
    EventType type;
    std::string text;
    std::vector<uint8_t> cheats;
};

// A session of the new netplay, as the host or as a guest.
//
// The host relays everything between guests (star topology). Every player
// has a stream of input frames, one frame per VI. Each stream has exactly
// one authority, the only machine that writes its frames: its owner in
// Lockstep and Rollback modes, one player in Authority mode, whoever is playing in Golf
// mode. An authority that isn't the owner writes the owner's frames from
// the input updates the owner sends it. Handing a stream to another
// authority names the first frame the new authority writes, so every frame
// is still written exactly once.
//
// Input frames are kept for the whole game, indexed by frame number, and a
// frame is never written twice. In Rollback mode, GetInput guesses a frame
// that hasn't arrived instead of waiting for it, and records the guess; when
// the real frame arrives and differs, the core goes back to a state it saved
// at or before that frame and re-runs the frames since (see Rollback).
//
// Events are delivered on the network or emulation thread; the handler
// must not call back into the session synchronously.
class Session
{
  public:
    using EventHandler = std::function<void(const Event&)>;

    explicit Session(EventHandler handler);
    ~Session(void);

    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    // gameInternalName is the name in the ROM header; golf games start in Golf mode
    bool Host(uint16_t port, const LocalInfo& local, const std::string& gameName, const std::string& gameMD5,
              const std::string& gameInternalName, std::string& error);
    bool Join(const std::string& address, uint16_t port, const LocalInfo& local, std::string& error);

    // leaves the session (as the host: ends it for everyone). A guest who
    // leaves during a game hands their input to the host, which keeps their
    // controller idle, and the game goes on.
    void Leave(void);

    SessionInfo GetInfo(void);

    // guest: tells the host whether this machine has the session's game, and
    // which plugins it would play it with (a game can override the plugins)
    void SetHasGame(bool hasGame, const LocalInfo& plugins);

    // host: the game's bytes, as the core opens them (a zip's or 7z's ROM
    // unpacked), which it sends to the guests who say they don't have the
    // game (see SetHasGame), now and whenever one says so later; at most
    // MaxGameBytes. Setting them again sends the new ones from the start.
    void SetGameData(std::vector<uint8_t> data);
    // guest: the game the host sent, once it has arrived (see
    // EventType::GameReceived); the session lets go of it. Empty if none.
    std::vector<uint8_t> TakeReceivedGame(void);

    // host: the game's Game Mods package (RMG-Core's CoreGetGameModsPackage;
    // empty if the game has none), which every guest gets now, and whoever
    // joins later; a game starts once everyone has it. Not during a game.
    // Setting it again sends the new one.
    void SetModsData(std::vector<uint8_t> data);
    // the package everyone runs: the host's (on a guest, once it arrived);
    // empty if there's none
    std::vector<uint8_t> ModsData(void);
    // the game's random seed, the host's (from the game's start), the same
    // on every machine
    uint64_t GameSeed(void);

    // host: assigns N64 ports (a bitmask) to a player, taking them from anyone else
    void SetPorts(uint8_t player, uint8_t ports);
    // Host: fix everyone's delay in Lockstep and Rollback, or pass nullopt for Auto.
    void SetLag(std::optional<uint8_t> lag);
    // host: who writes input, also during a game; authorityPlayer is for
    // Authority mode: the host or a player with ports (a spectator who
    // closed their game would leave everyone waiting). Returns false, with
    // the reason, if the mode can't be used.
    bool SetMode(Mode mode, uint8_t authorityPlayer, std::string& error);
    // whether Rollback mode can be used with these players; reason says why not
    bool CanRollback(std::string& reason);
    // host: whether the game can start; reason says why not
    bool CanStart(std::string& reason);
    // host: starts the game for everyone
    bool Start(const std::vector<uint8_t>& cheats, std::string& error);

    // anyone: pauses or resumes the game for everyone
    void SetPaused(bool paused);

    // host: asks the router to forward the session's UDP port, in the
    // background (see SessionInfo::portMapping); the session renews the
    // mapping while it runs and removes it when it ends
    void MapPort(void);

    // the core callbacks for this session (the context is this session)
    const m64p_netplay_new_callbacks* GetCallbacks(void);

    // the game stopped on this machine (the user closed it or it failed)
    void GameStopped(void);

    // where this machine saves its state after a game's first desync (UTF-8;
    // empty: the current directory), see StateDumpPath
    void SetStateDumpDirectory(const std::string& directory);

  private:
    struct Stream
    {
        uint8_t player = NoPlayer;
        // the stream's N64 ports, in ascending order
        std::vector<int> ports;
        // ports.size() values per frame: the buttons, and an event (0: none,
        // otherwise the pak the port switches to on that frame, and on the
        // first port the state dump mark, see DumpMark);
        // known[f] says whether frame f arrived
        std::vector<uint32_t> frames;
        std::vector<uint8_t> events;
        std::vector<uint8_t> known;
        // frames 0..count-1 are all known
        uint32_t count = 0;
        // who writes this stream now
        uint8_t authority = NoPlayer;
        // who wrote which frames: each authority in turn and the first frame
        // they write, oldest first, kept from the one that wrote frame `count`
        // on (earlier ones can't matter anymore). The host uses it when a
        // player leaves: frames before their part may still be on the way
        // from an earlier authority who's still here.
        struct Handoff
        {
            uint32_t from;
            uint8_t authority;
        };
        std::vector<Handoff> handoffs;
        // when this machine is the authority: the next frame it writes
        uint32_t nextWrite = 0;
        // the owner's latest input: their local input on their machine,
        // and the input updates they send on the authority's
        std::vector<uint32_t> latest;
        uint32_t latestSequence = 0;
        // when this machine is the authority: events (per port) waiting for
        // the next frame it writes; each goes into exactly one frame
        std::vector<std::deque<uint8_t>> pendingEvents;
        // when this machine is the authority: the host asked for a state
        // dump, which marks the next frame it writes (see DumpMark)
        bool pendingMark = false;
        // the Game Mods' messages in each frame (only frames that
        // have some), and when this machine is the authority, the ones
        // waiting for the next frame it writes: their numbers (the host
        // numbers them), with their bytes in messageBodies. A frame doesn't
        // count as arrived until the bytes of all its messages have too.
        std::map<uint32_t, std::vector<uint32_t>> messages;
        std::deque<uint32_t> pendingMessages;
        // host: when it last asked the authority to hand this stream over
        uint64_t lastRequest = 0;
        // Rollback: the input this machine used for frames that weren't
        // final when it ran them (guesses, and frames past `count`), checked
        // when they become final. A frame keeps its value for the whole run.
        struct Used
        {
            std::vector<uint32_t> values;
            std::vector<uint8_t> events;
            // the messages delivered with it (their numbers), and whether the
            // plugin read them (see GetPluginMessage): a guess made for the
            // input alone is right if its input is
            std::vector<uint32_t> messages;
            bool messagesRead = false;
        };
        std::map<uint32_t, Used> used;
        // the last frame this machine measured the stream's margin at (see MeasureMarginLocked)
        int64_t measured = -1;
    };

    std::mutex mutex;
    std::condition_variable condition;
    EventHandler handler;
    Transport transport;
    m64p_netplay_new_callbacks callbacks;

    // session
    SessionInfo info;
    LocalInfo local;
    bool ended = false;
    uint8_t nextPlayerId = 1;
    PeerId hostPeer = InvalidPeer;                  // guest
    std::map<PeerId, uint8_t> peerPlayers;          // host: peer -> player (once said hello)
    std::map<uint8_t, PeerId> playerPeers;          // host: player -> peer
    uint64_t lastStateBroadcast = 0;

    // host: the automatic lag (see AdjustLagLocked)
    std::map<uint8_t, LagState> lagStates;

    // Sync: how early each player's input reaches each other player, which
    // the lag and Rollback's time sync both go by (see MeasureMarginLocked)
    struct Margin
    {
        // in frames, without the input's lag, averaged
        double value = 0.0;
        uint32_t samples = 0;
    };
    struct SyncReport
    {
        // how many frames the machine can re-run in a frame's spare time
        uint8_t hide = 0;
        // the part of a frame it spends idle, waiting for the next one
        double idle = 0.0;
        // its margin for each other player's input (player -> frames)
        std::map<uint8_t, double> margins;
    };
    // this machine's margins (player -> margin) and the others' reports
    // (on the host, the guests'; on a guest, everyone's, passed on by the host)
    std::map<uint8_t, Margin> margins;
    std::map<uint8_t, SyncReport> syncReports;
    // this machine's frames: how long they last without waiting for input,
    // and how long emulating them takes (recent ones, in microseconds)
    std::vector<uint32_t> frameSamples;
    std::vector<uint32_t> busySamples;
    size_t sampleNext = 0;
    uint64_t lastFrameEndUs = 0;
    uint64_t waitedUs = 0;
    // Local wall time per live VI. The core includes re-runs in the next
    // live VI's busy time. Count those separately without adding their time twice.
    struct Timing
    {
        Mode mode = Mode::Lockstep;
        unsigned frames = 0;
        unsigned reruns = 0;
        unsigned saves = 0;
        unsigned peakBusyUs = 0;
        uint64_t elapsedUs = 0;
        uint64_t busyUs = 0;
        uint64_t waitUs = 0;
    } timing;
    // how many frames this machine can re-run in a frame's spare time (Rollback)
    uint8_t hide = 0;
    // the part of a frame it spends idle, waiting for the next one (Lockstep)
    double idle = 0.0;

    // host: port mapping on the router. Talking to the router can take
    // seconds, so it happens on threads of its own that the session never
    // waits for: they share the link, which outlives the session if it has
    // to. Leaving clears `session`, and the mapping is removed in the
    // background, by the thread that's still mapping or by a new one.
    struct PortMappingLink
    {
        // held while the thread hands its result to the session (which locks
        // the session's mutex), so the session never takes it while holding
        // its own mutex
        std::mutex mutex;
        Session* session = nullptr;
        // a thread is mapping (only one uses the mapper at a time); it's
        // cleared under the mutex
        std::atomic<bool> running{false};
        PortMapper mapper;
    };
    std::shared_ptr<PortMappingLink> portMapping;
    uint64_t lastPortMapping = 0;

    // sending the game to guests who don't have it. On the host: its bytes,
    // their parts compressed (each once, when it's first sent), and for each
    // guest who said they don't have it, how far the sending got: the parts
    // sent (as fast as the link takes them) and the ones they said arrived
    // (for the progress). A new sending gets a new number, and the guest only
    // takes the parts of the latest.
    struct GamePart
    {
        bool ready = false;
        bool compressed = false;
        std::vector<uint8_t> bytes;
    };
    struct Upload
    {
        uint32_t id = 0;
        uint32_t sent = 0;
        uint32_t acked = 0;
    };
    std::vector<uint8_t> gameData;
    std::vector<GamePart> gameParts;
    std::set<uint8_t> lackingGame;
    std::map<uint8_t, Upload> uploads;
    uint32_t nextUpload = 1;
    // on a guest: whether it told the host it has the game, and the game
    // arriving (download: its sending's number, size, the parts that arrived
    // and their MD5 so far), then the game once it's whole and checked
    struct Download
    {
        bool active = false;
        uint32_t id = 0;
        std::string md5;
        uint32_t size = 0;
        uint32_t parts = 0;
        uint32_t received = 0;
        int percent = -1;
        std::vector<uint8_t> data;
        std::unique_ptr<RomMd5> hash;
    };
    bool hasGameHere = false;
    Download download;
    std::vector<uint8_t> receivedGame;

    // game
    bool gameRunning = false;
    // counts the games started, so a wait that outlives its game notices
    uint32_t gameNumber = 0;
    uint8_t owners[4] = {NoPlayer, NoPlayer, NoPlayer, NoPlayer};
    std::map<uint8_t, Stream> streams;
    // what the link partner has of each stream: on the host [guest][stream],
    // on a guest [HostPlayer][stream]
    std::map<uint8_t, std::map<uint8_t, uint32_t>> acks;
    std::map<PeerId, uint64_t> lastFramesSent;
    std::map<int, std::vector<uint8_t>> syncData;
    std::map<uint8_t, std::vector<uint8_t>> portPlugins; // host: player -> plugin per owned port
    bool hasPortTable = false;
    m64p_netplay_new_port portTable[4];
    // the last frame this machine sampled (-1: none yet)
    int64_t lastSampled = -1;
    uint32_t updateSequence = 0;

    // Rollback: the frames the core saved the machine at
    std::set<uint32_t> snapshots;
    // the first frame this machine ran with input that turned out wrong (-1: none)
    int64_t mismatch = -1;
    // hashes of frames that aren't final yet (frame -> hash)
    std::map<uint32_t, uint32_t> provisionalHashes;

    // messages: every message's bytes by number, kept for the whole game
    // (the host sends each to everyone once, on the reliable channel, and
    // frames carry only the numbers); on the host, the last number given to
    // a message and the messages that aren't in a final frame yet (number ->
    // stream), which it sends to the stream's authority again if a player
    // who wrote the stream leaves
    std::map<uint32_t, std::vector<uint8_t>> messageBodies;
    // the messages that are the host's pacing (u16 speed factor, u8 speed
    // limiter), which the core applies instead of the plugin getting them
    std::set<uint32_t> pacingMessages;
    uint32_t messageSeq = 0;
    std::map<uint32_t, uint8_t> inflightMessages;
    // the message get_message returned last
    std::vector<uint8_t> messageBuffer;
    // (host) the speed factor and the speed limiter it sent last
    int pacingSpeed    = 100;
    bool pacingLimiter = true;

    // Savestates the host loads during a game (see RequestLoadState). Each
    // gets a number, and goes to every guest in parts like the game. Once
    // they all have it, a message says at the end of which frame every
    // machine loads it (see LoadState). A new one replaces one still on its
    // way. On the host: the one on its way, the parts made of it so far, and
    // how far it got to each guest who doesn't have it all yet.
    struct StateUpload
    {
        uint32_t id = 0;
        std::vector<GamePart> parts;
        std::map<uint8_t, Upload> to;
        uint64_t started = 0;
        bool noticed = false;
    };
    StateUpload stateUpload;
    uint32_t stateSeq = 0;
    // on a guest: the one arriving
    struct StateDownload
    {
        bool active = false;
        uint32_t id = 0;
        uint32_t size = 0;
        uint32_t parts = 0;
        uint32_t received = 0;
        int percent = -1;
        std::string md5;
        std::vector<uint8_t> data;
        std::unique_ptr<Md5> hash;
        uint64_t started = 0;
        bool noticed = false;
    };
    StateDownload stateDownload;

    // The host's Game Mods package (see SetModsData), which every guest gets
    // before a game, in parts like the game. On the host: its bytes and MD5,
    // the parts made of it so far, how far it got to each guest, and who has
    // it all (or couldn't take it). On a guest: the one arriving, then the
    // package, in memory only.
    struct ModsUpload
    {
        uint32_t id = 0;
        std::vector<uint8_t> data;
        std::string md5;
        std::vector<GamePart> parts;
        std::map<uint8_t, Upload> to;
        std::set<uint8_t> done;
        std::set<uint8_t> failed;
    };
    ModsUpload modsUpload;
    uint32_t modsSeq = 0;
    StateDownload modsDownload;
    std::vector<uint8_t> modsData;
    // the game's seed (see GameSeed)
    uint64_t gameSeed = 0;
    // the states this machine has (number -> bytes), until its core loaded
    // them; the messages that load one (message -> state); the frames at
    // whose end one loads (frame -> state), from the final frames of the
    // stream that carries messages, until the core loaded it; and the one
    // the core is loading (load_state's bytes last until state_loaded)
    std::map<uint32_t, std::shared_ptr<const std::vector<uint8_t>>> states;
    std::map<uint32_t, uint32_t> stateMessages;
    std::map<uint32_t, uint32_t> stateLoads;
    std::shared_ptr<const std::vector<uint8_t>> loadingState;

    // desync detection: this machine's hashes, and on the host everyone's
    // hashes that it can't compare yet (player -> frame -> hash)
    std::map<uint32_t, uint32_t> myHashes;
    std::map<uint8_t, std::map<uint32_t, uint32_t>> otherHashes;
    uint32_t hashesSentThrough = 0;
    // on the host, for each player: the last frame compared (a hash sent
    // again for an earlier frame is ignored, so the order of drifting apart
    // and coming back together stays right), whether that frame differed,
    // and how many compared frames its core state has differed in (from
    // which frame) and then been the same for (see CompareHashLocked)
    struct Comparison
    {
        bool compared     = false;
        uint32_t last     = 0;
        bool differs      = false;
        uint32_t coreRun  = 0;
        uint32_t coreFrom = 0;
        uint32_t coreSame = 0;
        // the last frame whose hash parts every machine was asked to log
        bool partsLogged    = false;
        uint32_t partsFrame = 0;
    };
    std::map<uint8_t, Comparison> comparisons;
    // (host) how often this game's differences had their parts logged
    uint32_t partsLogged = 0;

    // desync diagnostics: the frames whose hash parts the core logs next
    // (see LogHashParts); on the host, whether it asked for this game's state
    // dump; and this machine's dump (see StateDumpPath): the marked frame
    // (-1: none yet), how often the core was asked to save it, whether the
    // core saves the latest run of it, whether that run is final, and the file
    std::deque<uint32_t> partsToLog;
    bool dumpRequested = false;
    int64_t dumpFrame = -1;
    uint32_t dumpRuns = 0;
    bool dumpSaved = false;
    bool dumpFinal = false;
    std::string dumpPath;
    std::string dumpDirectory;

    // network handlers (transport thread)
    void OnConnected(PeerId peer);
    void OnDisconnected(PeerId peer);
    void OnReceived(PeerId peer, Channel channel, const uint8_t* data, size_t size);
    void OnTick(void);
    void StartPortMappingLocked(void);
    // a mapping thread's result (called without the session's mutex)
    void PortMapped(uint16_t port, const PortMapper::Result& result);

    void HandleHostMessage(PeerId peer, uint8_t type, PacketReader& reader, std::vector<Event>& events);
    void HandleGuestMessage(uint8_t type, PacketReader& reader, std::vector<Event>& events);
    void HandleFrames(PeerId peer, PacketReader& reader);
    void HandleInputUpdate(PeerId peer, PacketReader& reader);
    void HandleHashes(PeerId peer, PacketReader& reader);
    // sending the game: (host) to a guest from the start, and its next parts
    // to everyone it's going to; (guest) a part that arrived
    void StartUploadLocked(uint8_t player, std::vector<Event>& events);
    void SendGamePartsLocked(void);
    void HandleGamePart(PacketReader& reader, std::vector<Event>& events);
    void DropDownloadLocked(const std::string& why, std::vector<Event>& events);
    // savestates: (host) sending the next parts of the one on its way, and
    // once every guest has it, the message that loads it; (guest) its start
    // and a part that arrived
    void SendStatePartsLocked(void);
    void CheckStateUploadLocked(std::vector<Event>& events);
    void HandleStateInfo(PacketReader& reader, std::vector<Event>& events);
    void HandleStatePart(PacketReader& reader, std::vector<Event>& events);
    // the Game Mods package: (host) to a guest from the start, and its next
    // parts to everyone, as the links take them; (guest) its start and parts
    void StartModsUploadLocked(uint8_t player);
    void SendModsPartsLocked(void);
    void HandleModsInfo(PacketReader& reader, std::vector<Event>& events);
    void HandleModsPart(PacketReader& reader, std::vector<Event>& events);
    // a state this machine couldn't receive or load: the game ends for
    // everyone (only here on a spectator, who tells the host it's done with it)
    void StateFailedLocked(const std::string& why, std::vector<Event>& events);
    // ends the game here, and for everyone if this machine plays or hosts
    void StopGameLocked(const std::string& reason, std::vector<Event>& events);
    void CompareHashLocked(uint8_t player, uint32_t frame, uint32_t hash, std::vector<Event>& events);
    void LogPartsLocked(uint8_t player, uint32_t frame, bool desync);
    void RecordHashLocked(uint32_t frame, uint32_t hash, std::vector<Event>& events);
    void FinalizeHashesLocked(std::vector<Event>& events);

    // helpers; the ones ending in Locked expect the mutex to be held
    void Emit(const std::vector<Event>& events);
    void Emit(EventType type, const std::string& text = "");
    std::vector<uint8_t> BuildStateLocked(void);
    void BroadcastLocked(const std::vector<uint8_t>& message, uint8_t exceptPlayer = NoPlayer);
    void SendToPlayerLocked(uint8_t player, Channel channel, const std::vector<uint8_t>& message);
    void StartGameLocked(Mode mode, const uint8_t owners[4], const std::map<uint8_t, uint8_t>& authorities);
    void EndGameLocked(std::vector<Event>& events);
    std::vector<uint8_t> BuildFramesLocked(uint8_t recipient);
    void SendFramesLocked(void);
    void SendFramesTo(PeerId peer, uint8_t recipient);
    PlayerInfo* FindPlayerLocked(uint8_t id);
    std::string PlayerNameLocked(uint8_t id);

    // authority
    uint32_t LagLocked(const Stream& stream);
    void ApplyLagLocked(void);
    void AdjustLagLocked(void);
    void MeasureMarginLocked(Stream& stream, uint32_t frame, bool present, uint64_t waited);
    void SampleFrameLocked(unsigned int busyUs);
    std::string TimingReportLocked(void) const;
    void SetFrameLocked(Stream& stream, uint32_t frame, const std::vector<uint32_t>& values, const std::vector<uint8_t>& events,
                        std::vector<uint32_t> messages = {});
    // moves the stream's `count` past the frames that arrived, if the bytes
    // of all their messages have too
    void AdvanceLocked(Stream& stream);
    bool HasBodiesLocked(const Stream& stream, uint32_t frame);
    void RouteEventLocked(Stream& stream, size_t port, uint8_t event);
    // messages: the stream they go into (the host's, or the first if the
    // host plays no port); (host) numbering a new one and sending its bytes
    // to everyone; and passing one on to its stream's authority
    Stream* MessageStreamLocked(void);
    // what a message is: the Game Mods', the host's pacing, or the
    // number of a state everyone loads (u32)
    enum class MessageKind : uint8_t
    {
        Plugin    = 0,
        Pacing    = 1,
        LoadState = 2,
    };
    void AddMessageLocked(Stream& stream, std::vector<uint8_t> data, MessageKind kind = MessageKind::Plugin);
    // (host) sends pacingSpeed and pacingLimiter to everyone, as a message
    void SendPacingLocked(void);
    // the messages (of any kind) that apply at the end of a frame, waited
    // for like its input; false if there are none, or the game ended
    bool MessagesAtLocked(std::unique_lock<std::mutex>& lock, uint32_t frame, std::vector<uint32_t>& messages);
    void RouteMessageLocked(Stream& stream, uint32_t seq);
    void ForgetFinalMessagesLocked(Stream& stream, uint32_t from, uint32_t to);
    // the messages a frame carries, without any whose number an earlier frame
    // (or the same one) carries already (a message sent to an authority again
    // after a player who wrote the stream left can turn up twice); the same
    // on every machine
    std::vector<uint32_t> MessagesOfLocked(const Stream& stream, uint32_t frame);
    void RequeueMessagesLocked(Stream& stream);
    void WriteAuthoredLocked(Stream& stream, int64_t throughFrame);
    void DelegateLocked(Stream& stream, uint8_t to);
    void ApplyDelegateLocked(Stream& stream, uint8_t to, uint32_t from);
    void NoteHandoffLocked(Stream& stream, uint8_t to, uint32_t from);
    void TakeOverLocked(Stream& stream, uint8_t player);
    uint8_t DesiredAuthorityLocked(const Stream& stream);
    void EnforceModeLocked(bool now);
    void ApplyPauseLocked(bool paused, const std::string& by, std::vector<Event>& events);

    // desync diagnostics: (host) asks for this game's state dump, once;
    // whether the input this machine used for a frame of a stream carries the
    // mark; and whether the latest run of the marked frame is final
    void RequestDumpLocked(void);
    bool MarkedLocked(const Stream& stream, uint32_t frame);
    void CheckDumpFinalLocked(void);

    // rollback
    bool CanRollbackLocked(std::string& reason);
    uint32_t ConfirmedLocked(void);
    bool SnapshotNeededLocked(uint32_t frame) const;
    bool CanGuessLocked(uint32_t frame);
    Stream::Used GuessLocked(const Stream& stream, uint32_t frame);
    void CheckUsedLocked(Stream& stream, uint32_t from, uint32_t to);
    bool AheadLocked(uint32_t frame);

    // waits for a frame of a stream (or guesses it in Rollback mode); returns
    // the frame's view while it isn't final (nullptr once it is), or sets
    // *ended if the game ended
    Stream::Used* FetchLocked(std::unique_lock<std::mutex>& lock, Stream& stream, uint32_t frame, bool* ended);

    // core callbacks (emulation thread)
    static int CoreSync(void* context, m64p_netplay_new_sync kind, void* data, unsigned int size);
    static int CoreConfigurePorts(void* context, const m64p_netplay_new_port local[4], m64p_netplay_new_port ports[4]);
    static void CoreSample(void* context, unsigned int frame, const m64p_netplay_new_input local[4]);
    static int CoreGetInput(void* context, unsigned int frame, int port, m64p_netplay_new_input* input);
    static int CoreFrameEnd(void* context, unsigned int frame, unsigned int busyUs, unsigned int frameUs, int flags);
    static void CoreFrameHash(void* context, unsigned int frame, uint32_t hash);
    static int CoreRollback(void* context, unsigned int nextFrame, unsigned int* confirmed, int* snapshot);
    static int CoreSnapshotNeeded(void* context, unsigned int frame);
    static void CoreSnapshot(void* context, unsigned int frame, int kept);
    static int CoreSendPluginMessage(void* context, const void* data, unsigned int size);
    static const void* CoreGetPluginMessage(void* context, unsigned int frame, unsigned int index, unsigned int* size);
    static int CoreSpeaker(void* context);
    static int CoreLogHashParts(void* context, unsigned int ready);
    static const char* CoreStateDumpPath(void* context, unsigned int frame);
    static int CoreRequestPacing(void* context, int speedFactor, int limiter);
    static int CorePacing(void* context, unsigned int frame, int* speedFactor, int* limiter);
    static int CoreRequestLoadState(void* context, const void* data, unsigned int size);
    static const void* CoreLoadState(void* context, unsigned int frame, unsigned int* size);
    static void CoreStateLoaded(void* context, unsigned int frame, int ok);

    int Sync(m64p_netplay_new_sync kind, void* data, unsigned int size);
    int ConfigurePorts(const m64p_netplay_new_port local[4], m64p_netplay_new_port ports[4]);
    void Sample(unsigned int frame, const m64p_netplay_new_input local[4]);
    int GetInput(unsigned int frame, int port, m64p_netplay_new_input* input);
    int FrameEnd(unsigned int frame, unsigned int busyUs, unsigned int frameUs, int flags);
    void FrameHash(unsigned int frame, uint32_t hash);
    int Rollback(unsigned int nextFrame, unsigned int* confirmed, int* snapshot);
    void Snapshot(unsigned int frame, int kept);
    int SendPluginMessage(const void* data, unsigned int size);
    const void* GetPluginMessage(unsigned int frame, unsigned int index, unsigned int* size);
    int Speaker(void);
    int LogHashParts(unsigned int ready);
    const char* StateDumpPath(unsigned int frame);
    int RequestPacing(int speedFactor, int limiter);
    int Pacing(unsigned int frame, int* speedFactor, int* limiter);
    int RequestLoadState(const void* data, unsigned int size);
    const void* LoadState(unsigned int frame, unsigned int* size);
    void StateLoaded(unsigned int frame, int ok);
};
} // namespace NetplayNew

#endif // RMG_NETPLAY_NEW_SESSION_HPP
