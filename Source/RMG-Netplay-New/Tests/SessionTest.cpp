// Loopback tests for RMG-Netplay-New's Session: a host, a guest player and a
// guest spectator in one process, each driving the core callbacks the way
// mupen64plus-core does, with jitter. Every scenario checks that all
// machines see exactly the same input on every port at every frame (the
// game would desync otherwise), plus what that scenario is about. In
// Rollback mode the stand-in core saves its state, goes back and re-runs
// frames like mupen64plus-core, and what counts is the input every frame
// ended up with.
//
//   RMG_NETPLAY_NEW_TEST_ADDRESS  address to join (default 127.0.0.1; try ::1 or localhost)
//   RMG_NETPLAY_NEW_DROP_PERCENT  drop this many percent of input packets (a scenario may set its own)
//   RMG_NETPLAY_NEW_TEST_ONLY     run only the scenarios whose names contain this
#include <RMG-Netplay-New/Session.hpp>
#include <RMG-Core/m64p/api/m64p_plugin.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <set>
#include <thread>
#include <vector>

using namespace NetplayNew;
using namespace std::chrono_literals;

constexpr unsigned Frames = 900;
constexpr uint32_t NotRead = 0xFFFFFFFF;
constexpr uint32_t EmptyPort = 0xDEADBEEF;
// the most bytes the session puts into one Frames message (MaxFramesBytes)
constexpr size_t MaxFramesBytes = 1200;

static std::string g_address = "127.0.0.1";
// RMG_NETPLAY_NEW_DROP_PERCENT as the test was started with
static std::string g_dropPercent;

using InputFunction = std::function<uint32_t(uint8_t player, unsigned frame)>;

struct Machine
{
    const char* label;
    std::unique_ptr<Session> session;
    std::atomic<bool> starting{false};
    std::atomic<bool> ended{false};
    std::thread emu;
    uint8_t id = NoPlayer;
    // seen[frame][port]
    std::vector<std::array<uint32_t, 4>> seen;
    std::vector<uint8_t> syncedSram;
    int64_t clock = 0;
    m64p_netplay_new_port ports[4];
    bool ok = true;
    int caughtUp = 0;
    unsigned framesRun = 0;
    // leave the session at this frame (0: don't)
    std::atomic<unsigned> leaveAt{0};
    // how long each frame takes to emulate, as the core would report it
    unsigned busyUs = 3000;
    // who wrote this player's own stream, frame by frame (sampled from GetInfo)
    std::set<uint8_t> authoritiesSeen;
    int authorityChanges = 0;
    std::atomic<int> pausedEvents{0};
    std::atomic<int> desyncEvents{0};
    std::atomic<int> resyncEvents{0};
    // pretend this machine's game drifts apart at this frame, for ApartFrames
    // frames, then is the same again (0: it doesn't)
    unsigned desyncAt = 0;
    // pretend this machine's game drifts apart for good from this frame on (0: it doesn't)
    unsigned desyncFrom = 0;
    // pretend this machine's core state differs for this one frame only, like
    // a game drawing by a pixel that differs (0: it doesn't)
    unsigned blipAt = 0;
    // desync diagnostics, as the stand-in core got them: the frames whose
    // hash parts it logged, and the state dumps it saved (every frame asked
    // for, how often, and the last one: its frame, file and state)
    std::vector<int> partsLogged;
    std::set<unsigned> dumpFrames;
    unsigned dumpSaves = 0;
    unsigned dumpFrame = 0;
    std::string dumpPath;
    uint64_t dumpState = 0;
    // the state at the end of each frame (in the end, after re-runs)
    std::vector<uint64_t> stateAt;
    // who wrote the host's stream, as this machine saw it at the end of each frame
    std::vector<uint8_t> hostStreamBy;
    std::atomic<int> logEvents{0};
    std::atomic<int> timingReports{0};
    // pak switches as the core gets them: (frame fetched, port, pak)
    std::vector<std::array<int, 3>> paks;
    // rollback, as the stand-in core saw it
    unsigned rollbacks = 0;
    unsigned deepest = 0;
    unsigned slowDowns = 0;
    // frames below this were final when the machine stopped
    unsigned finalFrames = 0;
    // Game Mods messages: the ones this machine's stand-in mods
    // sent, and the ones each frame delivered (in the end, after re-runs)
    std::vector<std::string> sent;
    std::vector<std::vector<std::string>> delivered;
    // the host's pacing as the core applied it: (frame, speed factor, limiter)
    std::vector<std::array<int, 3>> pacing;
    bool speaker = false;
    // send a message on every frame from this one for 30 frames (0: don't)
    unsigned messageBurstAt = 0;
    // also send the big messages and the many small ones of large_messages_of
    bool largeMessages = false;
    // the game the host sent: how often it started sending it here, whether
    // it arrived whole, and how often this machine refused it
    std::atomic<int> gameOffers{0};
    std::atomic<bool> gameReceived{false};
    std::atomic<int> gameRefused{0};
    // savestates the host loaded, as the stand-in core loaded them: the frame
    // at whose end, and the state (a hash of its bytes); whether it fails to
    // load them; the messages that said one was loaded; and why the game ended
    std::vector<std::pair<unsigned, uint64_t>> loads;
    bool failLoads = false;
    unsigned failedLoadAt = 0;
    std::atomic<int> loadedMessages{0};
    std::mutex endedMutex;
    std::vector<std::string> gameEnded;
    // the next frame it runs live
    std::atomic<unsigned> liveFrame{0};
};

// the session's events, as a test machine notes them
static void on_event(Machine& m, const Event& event)
{
    switch (event.type)
    {
    case EventType::GameStarting:
        m.starting = true;
        break;
    case EventType::Ended:
        m.ended = true;
        break;
    case EventType::Paused:
        m.pausedEvents++;
        break;
    case EventType::Desync:
        m.desyncEvents++;
        std::printf("  [%s] desync: %s\n", m.label, event.text.c_str());
        break;
    case EventType::Resync:
        m.resyncEvents++;
        std::printf("  [%s] back in sync: %s\n", m.label, event.text.c_str());
        break;
    case EventType::Timing:
        m.timingReports++;
        std::printf("  [%s] %s\n", m.label, event.text.c_str());
        break;
    case EventType::Log:
    case EventType::ModsReceived:
        m.logEvents++;
        std::printf("  [%s] log: %s\n", m.label, event.text.c_str());
        break;
    case EventType::GameReceived:
        m.gameReceived = true;
        std::printf("  [%s] received the game (%s)\n", m.label, event.text.c_str());
        break;
    case EventType::Message:
        if (event.text.rfind("Receiving the game", 0) == 0)
        {
            m.gameOffers++;
        }
        if (event.text.rfind("Couldn't use the game", 0) == 0 || event.text.rfind("Refused the game", 0) == 0)
        {
            m.gameRefused++;
        }
        if (event.text == "The host loaded a state" || event.text == "Loaded the state for everyone")
        {
            m.loadedMessages++;
        }
        std::printf("  [%s] %s\n", m.label, event.text.c_str());
        break;
    case EventType::GameEnded:
    {
        std::lock_guard<std::mutex> lock(m.endedMutex);
        m.gameEnded.push_back(event.text);
        std::printf("  [%s] %s\n", m.label, event.text.c_str());
        break;
    }
    default:
        break;
    }
}

// A stand-in for a game: a .z64 ROM's first bytes, then a third zeros (which
// compress) and the rest noise (which doesn't)
static std::vector<uint8_t> fake_rom(size_t size, uint32_t seed)
{
    std::vector<uint8_t> rom(size);
    std::mt19937 rng(seed);
    for (size_t i = 0; i < size; i++)
    {
        rom[i] = (i / 4096) % 3 == 0 ? 0 : static_cast<uint8_t>(rng());
    }
    const uint8_t z64[4] = {0x80, 0x37, 0x12, 0x40};
    std::memcpy(rom.data(), z64, sizeof(z64));
    return rom;
}

static std::string rom_md5(const std::vector<uint8_t>& rom)
{
    RomMd5 md5;
    md5.Update(rom.data(), rom.size());
    return md5.Final();
}

// A stand-in for a savestate: `size` bytes, made from a seed, mostly zeros
// (which compress) or all noise (which doesn't)
static std::vector<uint8_t> fake_state(uint32_t seed, size_t size, bool noise)
{
    std::vector<uint8_t> state(size);
    std::mt19937 rng(seed);
    for (size_t i = 0; i < size; i++)
    {
        state[i] = (noise || (i / 4096) % 8 == 0) ? static_cast<uint8_t>(rng()) : 0;
    }
    return state;
}

static uint64_t fnv64(const uint8_t* data, size_t size)
{
    uint64_t hash = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < size; i++)
    {
        hash = (hash ^ data[i]) * 0x100000001b3ull;
    }
    return hash;
}

// the host's user loads a state (on the UI thread, like RMG's)
static bool load_state(Machine& host, const std::vector<uint8_t>& state)
{
    const m64p_netplay_new_callbacks* cb = host.session->GetCallbacks();
    return cb->request_load_state(cb->context, state.data(), static_cast<unsigned int>(state.size())) != 0;
}

// waits up to `seconds` for a condition, checking every 10 ms
static bool wait_for(double seconds, const std::function<bool(void)>& condition)
{
    for (int i = 0; i < int(seconds * 100) && !condition(); i++)
    {
        std::this_thread::sleep_for(10ms);
    }
    return condition();
}

// waits until a machine runs a frame live
static bool wait_frame(Machine& m, unsigned frame)
{
    return wait_for(60, [&]() { return m.liveFrame >= frame; });
}

// what a machine's stand-in plugin broadcasts, on frames it samples (like a
// server's messages, which arrive in real time, not again when re-running):
// the host often (one of them big, to cross several packets), the others now and then
static std::string message_of(bool isHost, uint8_t id, unsigned frame)
{
    if (frame + 150 >= Frames)
    {
        return std::string();
    }
    if (isHost && frame % 37 == 5)
    {
        std::string message = "h" + std::to_string(frame) + ":";
        message.append(frame == 301 ? 20000 : frame % 300, char('a' + frame % 26));
        return message;
    }
    if (!isHost && frame % 53 == 7 + id)
    {
        return "g" + std::to_string(id) + ":" + std::to_string(frame);
    }
    return std::string();
}

// more of them: the host sends messages of 8 KB, 16 KB and the most a plugin
// may send on three frames in a row, and 40 small ones on one frame (more
// than a frame holds); each guest sends one of 6 KB
static std::vector<std::string> large_messages_of(bool isHost, uint8_t id, unsigned frame)
{
    std::vector<std::string> messages;
    auto padded = [](std::string message, size_t size) {
        message.resize(size, '#');
        return message;
    };
    if (isHost && frame >= 100 && frame <= 102)
    {
        size_t size = frame == 100 ? 8000 : frame == 101 ? 16000 : M64P_NETPLAY_NEW_MAX_MESSAGE;
        messages.push_back(padded("h" + std::to_string(frame) + ":", size));
    }
    if (isHost && frame == 300)
    {
        for (int i = 0; i < 40; i++)
        {
            messages.push_back("h300:many" + std::to_string(i));
        }
    }
    if (!isHost && frame == 250u + id)
    {
        messages.push_back(padded("g" + std::to_string(id) + ":" + std::to_string(frame), 6000));
    }
    return messages;
}

// SetMode, saying why it refused
static void set_mode(Session& session, Mode mode, uint8_t authorityPlayer = HostPlayer)
{
    std::string error;
    if (!session.SetMode(mode, authorityPlayer, error))
    {
        std::printf("  SetMode refused: %s\n", error.c_str());
    }
}

static void set_env(const char* name, const char* value)
{
#ifdef _WIN32
    _putenv_s(name, value != nullptr ? value : "");
#else
    if (value != nullptr)
    {
        setenv(name, value, 1);
    }
    else
    {
        unsetenv(name);
    }
#endif
}

// Pak switches the players make: (player is the host?, frame, pak). The
// player's come in a burst, one of them on a frame the game doesn't read.
struct PakSwitch
{
    bool host;
    unsigned frame;
    int pak;
};
static const PakSwitch PakSwitches[] = {
    {false, 200, PLUGIN_MEMPAK},
    {false, 201, PLUGIN_NONE},
    {false, 213, PLUGIN_RUMBLE_PAK}, // 213 % 7 == 3: the game doesn't read the controllers then
    {true, 450, PLUGIN_RUMBLE_PAK},
};

static int pak_switch_of(bool host, unsigned frame)
{
    for (const PakSwitch& s : PakSwitches)
    {
        if (s.host == host && s.frame == frame)
        {
            return s.pak;
        }
    }
    return -1;
}

// how long a game that drifts apart and back (desyncAt) differs: longer than
// an episode the session calls a desync (CoreApartFrames, 30)
constexpr unsigned ApartFrames = 60;

// whether the pretend game's core state differs from everyone else's at a frame
static bool CoreDiffers(const Machine& m, unsigned frame)
{
    return (m.desyncAt != 0 && frame >= m.desyncAt && frame < m.desyncAt + ApartFrames) ||
           (m.desyncFrom != 0 && frame >= m.desyncFrom) || (m.blipAt != 0 && frame == m.blipAt);
}

static void emulate(Machine& m, bool isHost, InputFunction inputOf)
{
    const m64p_netplay_new_callbacks* cb = m.session->GetCallbacks();
    std::mt19937 rng(m.id * 7 + 1);

    m64p_netplay_new_settings settings{};
    settings.count_per_op = isHost ? 2 : 99;
    if (!cb->sync(cb->context, M64P_NETPLAY_NEW_SYNC_SETTINGS, &settings, sizeof(settings)) || settings.count_per_op != 2)
    {
        std::printf("  [%s] settings sync failed\n", m.label);
        m.ok = false;
        return;
    }
    m.clock = isHost ? 1700000000 : 0;
    cb->sync(cb->context, M64P_NETPLAY_NEW_SYNC_CLOCK, &m.clock, sizeof(m.clock));

    std::vector<uint8_t> sram(0x8000);
    for (size_t i = 0; i < sram.size(); i++)
    {
        sram[i] = isHost ? uint8_t(i * 31) : 0;
    }
    if (!cb->sync(cb->context, M64P_NETPLAY_NEW_SYNC_SRAM, sram.data(), unsigned(sram.size())))
    {
        std::printf("  [%s] sram sync failed\n", m.label);
        m.ok = false;
        return;
    }
    m.syncedSram = sram;

    m64p_netplay_new_port local[4] = {};
    local[0].present = 1;
    local[0].plugin  = PLUGIN_MEMPAK;
    if (!cb->configure_ports(cb->context, local, m.ports))
    {
        std::printf("  [%s] configure_ports failed\n", m.label);
        m.ok = false;
        return;
    }

    m.seen.assign(Frames, {NotRead, NotRead, NotRead, NotRead});
    m.delivered.assign(Frames, {});
    m.stateAt.assign(Frames, 0);
    m.hostStreamBy.assign(Frames, NoPlayer);
    uint8_t lastAuthority = NoPlayer;
    m.speaker = cb->speaker(cb->context) != 0;

    // a machine that fails stops the game for everyone, or they'd wait for it forever
    struct StopOnFailure
    {
        Machine& m;
        ~StopOnFailure()
        {
            if (!m.ok)
            {
                m.session->GameStopped();
            }
        }
    } stopOnFailure{m};
    // stands in for the emulated machine's state: a running hash of all the input it saw
    uint64_t state = 0xcbf29ce484222325ull;

    // Rollback, as mupen64plus-core does it: snapshots of the state at the
    // start of frames the session asks for, going back to one when it says
    // so, and re-running the frames from there (never sampling them again)
    struct Snapshot
    {
        unsigned frame;
        uint64_t state;
        size_t paks;
    };
    std::vector<Snapshot> snapshots;
    unsigned nextSample = 0;
    unsigned rerunUntil = 0;
    unsigned confirmed = 0;
    int speedFactor = 100;
    bool limiter    = true;
    // the host's state that loads after the end of loadFrame (nullptr: none)
    const uint8_t* loadData = nullptr;
    unsigned loadSize  = 0;
    unsigned loadFrame = 0;

    // at a frame boundary; returns true if the game went back (frame is the
    // frame to run next)
    auto boundary = [&](unsigned& frame) -> bool {
        int want = 0;
        int target = cb->rollback(cb->context, frame, &confirmed, &want);

        if (target >= 0)
        {
            // (a state to load after a frame that runs again is asked for again)
            loadData = nullptr;
            auto it = std::find_if(snapshots.begin(), snapshots.end(), [&](const Snapshot& snapshot) { return snapshot.frame == unsigned(target); });
            if (it == snapshots.end())
            {
                std::printf("  [%s] FAIL: told to go back to frame %d, which wasn't saved\n", m.label, target);
                m.ok = false;
                return false;
            }
            state = it->state;
            m.paks.resize(it->paks);
            snapshots.erase(std::remove_if(snapshots.begin(), snapshots.end(), [&](const Snapshot& snapshot) { return snapshot.frame > unsigned(target); }),
                            snapshots.end());
            rerunUntil = std::max(rerunUntil, frame);
            m.rollbacks++;
            m.deepest = std::max(m.deepest, frame - unsigned(target));
            frame = unsigned(target);
            return true;
        }

        // like the core: the hash parts of the frames the session asks for,
        // once this machine has a final hash for them (it hashes every frame
        // at its end here)
        for (int f; (f = cb->log_hash_parts(cb->context, std::min(frame, confirmed))) >= 0;)
        {
            if (unsigned(f) >= std::min(frame, confirmed))
            {
                std::printf("  [%s] FAIL: asked to log the hash parts of frame %d, which isn't final here\n", m.label, f);
                m.ok = false;
            }
            m.partsLogged.push_back(f);
        }

        // the newest snapshot of a final frame is as far back as a rollback goes
        const Snapshot* base = nullptr;
        for (const Snapshot& snapshot : snapshots)
        {
            if (snapshot.frame <= confirmed && (base == nullptr || snapshot.frame > base->frame))
            {
                base = &snapshot;
            }
        }
        if (base != nullptr)
        {
            unsigned keep = base->frame;
            for (auto it = snapshots.begin(); it != snapshots.end();)
            {
                if (it->frame < keep)
                {
                    cb->snapshot(cb->context, it->frame, 0);
                    it = snapshots.erase(it);
                }
                else
                {
                    ++it;
                }
            }
        }

        // like the core: the host's state, before the snapshot of the frame
        // that starts; the snapshots are of the game before it
        if (loadData != nullptr)
        {
            bool loaded = !m.failLoads;
            if (loaded)
            {
                state = fnv64(loadData, loadSize);
                m.loads.push_back({loadFrame, state});
            }
            else
            {
                m.failedLoadAt = loadFrame;
            }
            loadData = nullptr;
            for (const Snapshot& snapshot : snapshots)
            {
                cb->snapshot(cb->context, snapshot.frame, 0);
            }
            snapshots.clear();
            cb->state_loaded(cb->context, loadFrame, loaded ? 1 : 0);
        }

        // like the core, a frame sometimes can't be saved before the game
        // reads its input (an RSP task was running); it gets no snapshot
        if (want && frame % 11 != 5 && cb->snapshot_needed(cb->context, frame))
        {
            snapshots.push_back({frame, state, m.paks.size()});
            cb->snapshot(cb->context, frame, 1);
        }
        return false;
    };

    unsigned frame = 0;
    while (m.ok)
    {
        if (frame == Frames)
        {
            // the game is over, but some of its last frames may still turn
            // out to have been guessed wrong
            if (confirmed >= Frames)
            {
                break;
            }
            if (!boundary(frame))
            {
                std::this_thread::sleep_for(2ms);
            }
            continue;
        }

        bool rerun = frame < rerunUntil;
        if (m.leaveAt != 0 && frame == m.leaveAt && !rerun)
        {
            m.finalFrames = confirmed;
            m.session->Leave();
            return;
        }

        // the game reads the controllers on most frames; sampling happens on
        // the first read, once per frame, even if the frame is re-run
        bool reads = (frame % 7) != 3;
        if (frame >= nextSample)
        {
            m64p_netplay_new_input localInput[4] = {{inputOf(m.id, frame), pak_switch_of(isHost, frame)},
                                                    {0, -1}, {0, -1}, {0, -1}};
            cb->sample(cb->context, frame, localInput);
            nextSample = frame + 1;

            std::vector<std::string> messages;
            std::string message = message_of(isHost, m.id, frame);
            if (message.empty() && m.messageBurstAt != 0 && frame >= m.messageBurstAt && frame < m.messageBurstAt + 30)
            {
                message = "h" + std::to_string(frame) + ":burst";
            }
            if (!message.empty())
            {
                messages.push_back(message);
            }
            if (m.largeMessages)
            {
                for (const std::string& large : large_messages_of(isHost, m.id, frame))
                {
                    messages.push_back(large);
                }
            }
            for (const std::string& each : messages)
            {
                if (!cb->send_message(cb->context, each.data(), unsigned(each.size())))
                {
                    std::printf("  [%s] FAIL: couldn't send a message at frame %u\n", m.label, frame);
                    m.ok = false;
                }
                m.sent.push_back(each);
            }
        }

        // like the core: every frame's pak switch is taken once per port, at
        // the first read or at the end of the frame when the game doesn't read
        auto read = [&](int port, uint32_t& buttons) -> bool {
            m64p_netplay_new_input value;
            if (!cb->get_input(cb->context, frame, port, &value))
            {
                std::printf("  [%s] get_input failed at frame %u\n", m.label, frame);
                m.ok = false;
                return false;
            }
            buttons = value.buttons;
            if (value.pak >= 0)
            {
                m.paks.push_back({int(frame), port, value.pak});
            }
            return true;
        };

        if (reads)
        {
            for (int port = 0; port < 4; port++)
            {
                uint32_t value = EmptyPort;
                if (m.ports[port].present && !read(port, value))
                {
                    return;
                }
                m.seen[frame][port] = value;
            }
        }
        else
        {
            for (int port = 0; port < 4; port++)
            {
                uint32_t ignored;
                if (m.ports[port].present && !read(port, ignored))
                {
                    return;
                }
            }
        }

        // the messages put into this frame, after its input (like the core)
        m.delivered[frame].clear();
        for (unsigned index = 0;; index++)
        {
            unsigned size = 0;
            const void* data = cb->get_message(cb->context, frame, index, &size);
            if (data == nullptr)
            {
                break;
            }
            std::string message(static_cast<const char*>(data), size);
            m.delivered[frame].push_back(message);
            for (char c : message)
            {
                state = (state ^ uint8_t(c)) * 0x100000001b3ull;
            }
        }

        // like the core: the host's speed, after the messages (a re-run
        // frame applied it when it ran live); it isn't part of the state
        int newSpeed = 0, newLimiter = 0;
        if (!rerun && cb->pacing(cb->context, frame, &newSpeed, &newLimiter))
        {
            m.pacing.push_back({int(frame), newSpeed, newLimiter});
            speedFactor = newSpeed;
            limiter     = newLimiter != 0;
        }

        for (int port = 0; port < 4; port++)
        {
            state = (state ^ m.seen[frame][port]) * 0x100000001b3ull;
        }
        // (only the hash reported for that frame differs, not the state carried
        // into the next)
        uint32_t hash = uint32_t(state ^ (state >> 32));
        if (CoreDiffers(m, frame))
        {
            hash ^= 1;
        }
        cb->frame_hash(cb->context, frame, hash);

        int r = cb->frame_end(cb->context, frame, m.busyUs, 1000000 / 60, rerun ? M64P_NETPLAY_NEW_RERUN : 0);
        if (r < 0)
        {
            std::printf("  [%s] frame_end says the session ended at %u\n", m.label, frame);
            m.ok = false;
            return;
        }

        // like the core: the state at the end of the frame, if the session
        // wants it (the core saves it a moment later, at a safe point)
        m.stateAt[frame] = state;
        if (const char* path = cb->state_dump_path(cb->context, frame))
        {
            m.dumpFrames.insert(frame);
            m.dumpSaves++;
            m.dumpFrame = frame;
            m.dumpPath  = path;
            m.dumpState = state;
        }

        // like the core: the host's state, if one loads after this frame
        // (loaded a moment later, at the boundary)
        unsigned size = 0;
        if (const void* data = cb->load_state(cb->context, frame, &size))
        {
            loadData  = static_cast<const uint8_t*>(data);
            loadSize  = size;
            loadFrame = frame;
        }

        if (!rerun)
        {
            m.liveFrame = frame + 1;
            m.caughtUp += (r & M64P_NETPLAY_NEW_SKIP_LIMITER) ? 1 : 0;
            m.slowDowns += (r & M64P_NETPLAY_NEW_SLOW_DOWN) ? 1 : 0;
            m.framesRun = frame + 1;

            SessionInfo info = m.session->GetInfo();
            auto it = info.inputBy.find(HostPlayer);
            if (it != info.inputBy.end())
            {
                m.hostStreamBy[frame] = it->second;
                m.authoritiesSeen.insert(it->second);
                if (lastAuthority != NoPlayer && it->second != lastAuthority)
                {
                    m.authorityChanges++;
                }
                lastAuthority = it->second;
            }
        }

        frame++;

        // a frame takes about 16 ms at 100%, with jitter (unless catching up
        // or re-run); without the speed limiter, as long as emulating it. Like
        // the core's speed limiter, a frame a rollback follows takes as long
        // as any other (going back doesn't make the game run ahead).
        if (!rerun && !(r & M64P_NETPLAY_NEW_SKIP_LIMITER))
        {
            unsigned us = 14000 + rng() % 5000 + ((r & M64P_NETPLAY_NEW_SLOW_DOWN) ? 1000 : 0);
            std::this_thread::sleep_for(std::chrono::microseconds(limiter ? us * 100 / unsigned(speedFactor) : m.busyUs));
        }

        boundary(frame);
    }
    m.finalFrames = confirmed;
}

struct Scenario
{
    const char* name;
    uint16_t port;
    std::string internalName;
    Mode mode = Mode::Lockstep;
    bool playerIsAuthority = false;
    uint8_t lag = 2;
    // leave the lag to the host's automatic lag instead of fixing it
    bool autoLag = false;
    // how long the player's frames take to emulate
    unsigned playerBusyUs = 3000;
    InputFunction inputOf;
    unsigned playerLeavesAt = 0;
    // the spectator's game drifts apart at this frame, and is the same again
    // ApartFrames later
    unsigned spectatorDesyncsAt = 0;
    // the spectator's game drifts apart for good from this frame on
    unsigned spectatorDesyncsFrom = 0;
    // the spectator's core state differs for this one frame only (no desync)
    unsigned spectatorBlipAt = 0;
    // RMG_NETPLAY_NEW_DELAY_MS for this scenario (0: none)
    unsigned delayMs = 0;
    // the host sends a message every frame for 30 frames from this one (0: it doesn't)
    unsigned hostMessageBurstAt = 0;
    // everyone sends the messages of large_messages_of too
    bool largeMessages = false;
    // RMG_NETPLAY_NEW_DROP_PERCENT for this scenario (-1: as the test was started)
    int dropPercent = -1;
    // the guests don't have the game, so the host sends it to them (otherwise
    // they have it, and it sends nothing)
    bool sendGame = false;
    // the player's stand-in core can't load the host's states, which ends the
    // game for everyone (then only `check` checks anything)
    bool playerFailsLoads = false;
    // runs on the test thread once the game is going
    std::function<void(Machine& host, Machine& player, Machine& spectator)> during;
    // extra checks
    std::function<bool(Machine& host, Machine& player, Machine& spectator)> check;
};

static uint32_t default_input(uint8_t player, unsigned frame)
{
    return (uint32_t(player) << 24) ^ (frame * 2654435761u);
}

// input that changes every few frames, like a player's: a guess (the last
// input) is right most of the time and wrong whenever it changes
static uint32_t changing_input(uint8_t player, unsigned frame)
{
    return (uint32_t(player) << 24) ^ ((frame / 6) * 2654435761u);
}

static bool run(const Scenario& scenario)
{
    std::printf("=== %s\n", scenario.name);

    Machine host{"host"}, player{"player"}, spectator{"spectator"};

    // the transports read the test delay when they start
    if (scenario.delayMs != 0)
    {
        set_env("RMG_NETPLAY_NEW_DELAY_MS", std::to_string(scenario.delayMs).c_str());
    }
    if (scenario.dropPercent >= 0)
    {
        set_env("RMG_NETPLAY_NEW_DROP_PERCENT", std::to_string(scenario.dropPercent).c_str());
    }
    auto make = [](Machine& m) {
        m.session = std::make_unique<Session>([&m](const Event& event) { on_event(m, event); });
    };
    make(host);
    make(player);
    make(spectator);
    // (the stand-in core writes no files)
    for (Machine* m : {&host, &player, &spectator})
    {
        m->session->SetStateDumpDirectory("Log");
    }

    std::string error;
    LocalInfo info{"Host", "v1", "rsp", "gfx", ""};
    // the host can always send the game: guests who have it get nothing
    std::vector<uint8_t> game = fake_rom(scenario.sendGame ? 6 * 1024 * 1024 + 1000 : 256 * 1024, scenario.port);
    if (!host.session->Host(scenario.port, info, "Test Game", scenario.sendGame ? rom_md5(game) : "ABC", scenario.internalName, error))
    {
        std::printf("  host failed: %s\n", error.c_str());
        return false;
    }
    host.session->SetGameData(game);
    if (!scenario.autoLag)
    {
        // Set the room delay before the guests arrive.
        host.session->SetLag(scenario.lag);
    }
    info.name = "Player";
    if (!player.session->Join(g_address, scenario.port, info, error))
    {
        std::printf("  join failed: %s\n", error.c_str());
        return false;
    }
    std::this_thread::sleep_for(50ms); // the player joins first, so it gets port 3 below either way
    info.name = "Watcher";
    if (!spectator.session->Join(g_address, scenario.port, info, error))
    {
        std::printf("  join failed: %s\n", error.c_str());
        return false;
    }

    // (with a test delay, a guest learns its id a moment after the host has it)
    for (int i = 0; i < 300 && (host.session->GetInfo().players.size() < 3 || player.session->GetInfo().myId == NoPlayer ||
                                spectator.session->GetInfo().myId == NoPlayer); i++)
    {
        std::this_thread::sleep_for(10ms);
    }
    if (host.session->GetInfo().players.size() != 3)
    {
        std::printf("  not everyone joined\n");
        return false;
    }

    host.id      = HostPlayer;
    player.id    = player.session->GetInfo().myId;
    spectator.id = spectator.session->GetInfo().myId;
    player.leaveAt = scenario.playerLeavesAt;
    host.messageBurstAt = scenario.hostMessageBurstAt;
    for (Machine* m : {&host, &player, &spectator})
    {
        m->largeMessages = scenario.largeMessages;
    }
    player.busyUs = scenario.playerBusyUs;
    player.failLoads = scenario.playerFailsLoads;
    spectator.desyncAt   = scenario.spectatorDesyncsAt;
    spectator.desyncFrom = scenario.spectatorDesyncsFrom;
    spectator.blipAt     = scenario.spectatorBlipAt;

    if (scenario.sendGame)
    {
        // the guests don't have the game: the host sends it to both at once,
        // and they say they have it once it's here (it's only in memory)
        player.session->SetHasGame(false, info);
        spectator.session->SetHasGame(false, info);
        std::string reason;
        int sawReceiving = -1;
        auto start = std::chrono::steady_clock::now();
        wait_for(60, [&]() {
            for (const PlayerInfo& p : host.session->GetInfo().players)
            {
                sawReceiving = std::max(sawReceiving, p.receiving);
            }
            if (!host.session->CanStart(reason) && reason.find("receiving the game") != std::string::npos)
            {
                sawReceiving = std::max(sawReceiving, 0);
            }
            return player.gameReceived && spectator.gameReceived;
        });
        double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        std::printf("  the game (%zu bytes) arrived in %.2f s; the host saw it %s\n", game.size(), seconds,
                    sawReceiving >= 0 ? "on the way" : "only once it was there");
        for (Machine* m : {&player, &spectator})
        {
            std::vector<uint8_t> received = m->session->TakeReceivedGame();
            if (!m->gameReceived || received != game || m->gameOffers != 1 || m->gameRefused != 0)
            {
                std::printf("  FAIL: [%s] didn't receive the game whole, once (%zu bytes, %d times, %d refused)\n", m->label,
                            received.size(), m->gameOffers.load(), m->gameRefused.load());
                return false;
            }
            if (!m->session->TakeReceivedGame().empty())
            {
                std::printf("  FAIL: [%s] the session kept the game after giving it away\n", m->label);
                return false;
            }
            m->session->SetHasGame(true, info);
        }
    }
    else
    {
        player.session->SetHasGame(true, info);
        spectator.session->SetHasGame(true, info);
    }

    host.session->SetPorts(HostPlayer, 0x1);
    host.session->SetPorts(player.id, 0x4); // port 3
    host.session->SetPorts(spectator.id, 0x0);
    if (scenario.autoLag)
    {
        // the host sets the lag about once a second, from what it measures
        std::this_thread::sleep_for(1500ms);
    }
    if (scenario.internalName.empty() || scenario.mode != Mode::Golf)
    {
        set_mode(*host.session, scenario.mode, scenario.playerIsAuthority ? player.id : HostPlayer);
    }

    std::string reason;
    for (int i = 0; i < 300 && !host.session->CanStart(reason); i++)
    {
        std::this_thread::sleep_for(10ms);
    }
    if (!host.session->CanStart(reason))
    {
        std::printf("  can't start: %s\n", reason.c_str());
        return false;
    }
    std::this_thread::sleep_for(100ms); // let the guests see the final state

    if (host.session->GetInfo().mode != scenario.mode)
    {
        std::printf("  FAIL: the session is in mode %d, not %d\n", int(host.session->GetInfo().mode), int(scenario.mode));
        return false;
    }

    if (!host.session->Start({1, 2, 3}, error))
    {
        std::printf("  start failed: %s\n", error.c_str());
        return false;
    }

    for (int i = 0; i < 300 && !(player.starting && spectator.starting); i++)
    {
        std::this_thread::sleep_for(5ms);
    }

    InputFunction inputOf = scenario.inputOf ? scenario.inputOf : InputFunction(default_input);
    host.emu = std::thread(emulate, std::ref(host), true, inputOf);
    std::this_thread::sleep_for(40ms);
    player.emu = std::thread(emulate, std::ref(player), false, inputOf);
    std::this_thread::sleep_for(150ms); // the spectator starts late
    spectator.emu = std::thread(emulate, std::ref(spectator), false, inputOf);

    if (scenario.during)
    {
        scenario.during(host, player, spectator);
    }

    host.emu.join();
    player.emu.join();
    spectator.emu.join();

    set_env("RMG_NETPLAY_NEW_DELAY_MS", nullptr);
    set_env("RMG_NETPLAY_NEW_DROP_PERCENT", g_dropPercent.empty() ? nullptr : g_dropPercent.c_str());

    // a game that ends early: only the scenario knows what to check
    if (scenario.playerFailsLoads)
    {
        bool ok = scenario.check(host, player, spectator);
        host.session->Leave();
        player.session.reset();
        spectator.session.reset();
        host.session.reset();
        std::printf(ok ? "  PASS\n" : "  FAIL\n");
        return ok;
    }

    bool ok = host.ok && spectator.ok && (scenario.playerLeavesAt != 0 || player.ok);

    // every machine saw the same input on every frame it ran (in the end:
    // after correcting its wrong guesses)
    unsigned playerFrames = scenario.playerLeavesAt != 0 ? player.finalFrames : player.framesRun;
    for (unsigned f = 0; ok && f < Frames; f++)
    {
        for (int p = 0; p < 4; p++)
        {
            uint32_t h = host.seen[f][p], s = spectator.seen[f][p];
            uint32_t g = f < playerFrames ? player.seen[f][p] : h;
            if (h != g || h != s)
            {
                std::printf("  MISMATCH frame %u port %d: host %08x player %08x spectator %08x\n", f, p, h, g, s);
                ok = false;
                break;
            }
        }
    }

    // every pak switch reached every machine exactly once, on the same frame
    {
        auto expect = [&](const std::vector<std::array<int, 3>>& all, const char* label, unsigned framesRun) {
            std::vector<std::array<int, 3>> wanted, paks;
            for (const auto& p : host.paks)
            {
                if (unsigned(p[0]) < framesRun)
                {
                    wanted.push_back(p);
                }
            }
            for (const auto& p : all)
            {
                if (unsigned(p[0]) < framesRun)
                {
                    paks.push_back(p);
                }
            }
            if (paks != wanted)
            {
                std::printf("  PAK SWITCH MISMATCH on %s (%zu vs the host's %zu)\n", label, paks.size(), wanted.size());
                return false;
            }
            return true;
        };
        ok = expect(spectator.paks, "spectator", Frames) && ok;
        ok = expect(player.paks, "player", playerFrames) && ok;

        // the host saw the player's three (port 3), in order, and its own (port 1)
        std::vector<int> playerPaks, hostPaks;
        for (const auto& p : host.paks)
        {
            (p[1] == 2 ? playerPaks : hostPaks).push_back(p[2]);
        }
        if (playerPaks != std::vector<int>{PLUGIN_MEMPAK, PLUGIN_NONE, PLUGIN_RUMBLE_PAK} ||
            hostPaks != std::vector<int>{PLUGIN_RUMBLE_PAK})
        {
            std::printf("  FAIL: pak switches lost or repeated (player's %zu, host's %zu)\n", playerPaks.size(), hostPaks.size());
            ok = false;
        }
        std::printf("  pak switches at frames:");
        for (const auto& p : host.paks)
        {
            std::printf(" %d(port %d)", p[0], p[1] + 1);
        }
        std::printf("\n");
    }

    // every machine got the same messages on the same frames; every message
    // the host's or the spectator's plugin sent arrived exactly once (and the
    // player's, unless it left), and the host's no earlier than it was sent
    {
        bool same = true;
        for (unsigned f = 0; same && f < Frames; f++)
        {
            bool playerSame = f >= playerFrames || player.delivered[f] == host.delivered[f];
            if (!playerSame || spectator.delivered[f] != host.delivered[f])
            {
                std::printf("  MESSAGE MISMATCH at frame %u: host %zu, player %zu, spectator %zu\n", f,
                            host.delivered[f].size(), f < playerFrames ? player.delivered[f].size() : 0,
                            spectator.delivered[f].size());
                same = false;
            }
        }
        std::map<std::string, std::vector<unsigned>> at;
        for (unsigned f = 0; f < Frames; f++)
        {
            for (const std::string& message : host.delivered[f])
            {
                at[message].push_back(f);
            }
        }
        unsigned delivered = 0, lost = 0, repeated = 0, early = 0, delay = 0;
        for (Machine* m : {&host, &player, &spectator})
        {
            for (const std::string& message : m->sent)
            {
                auto it = at.find(message);
                unsigned sentAt = unsigned(std::stoul(message.substr(m == &host ? 1 : message.find(':') + 1)));
                if (it == at.end())
                {
                    lost += (m == &player && scenario.playerLeavesAt != 0) ? 0 : 1;
                    continue;
                }
                delivered++;
                repeated += it->second.size() > 1 ? 1 : 0;
                // (a guest's can land on an earlier frame: in Rollback it runs ahead of the host, which writes it)
                early += (m == &host && it->second[0] < sentAt) ? 1 : 0;
                delay = std::max(delay, it->second[0] - std::min(it->second[0], sentAt));
            }
        }
        std::printf("  messages: %u delivered (at most %u frames after they were sent), %u lost, %u repeated, %u early\n",
                    delivered, delay, lost, repeated, early);
        // a message never makes a guess wrong (they apply MessageDelayFrames late)
        uint64_t misses = 0;
        for (Machine* m : {&host, &player, &spectator})
        {
            if (m->session != nullptr)
            {
                misses += m->session->GetInfo().rollback.messageMisses;
            }
        }
        if (!same || lost != 0 || repeated != 0 || early != 0 || delivered == 0 || misses != 0)
        {
            std::printf("  FAIL: messages (%llu guesses wrong only about messages)\n", (unsigned long long)misses);
            ok = false;
        }

        // the host is the speaker
        if (!host.speaker || player.speaker || spectator.speaker)
        {
            std::printf("  FAIL: the speaker isn't the host alone\n");
            ok = false;
        }
    }

    // no Frames message got bigger than the session allows (bigger ones would
    // be split, and wait for all their parts)
    for (Machine* m : {&host, &player, &spectator})
    {
        if (m->session != nullptr && m->session->GetInfo().largestFrames > MaxFramesBytes)
        {
            std::printf("  FAIL: %s sent a Frames message of %zu bytes\n", m->label, m->session->GetInfo().largestFrames);
            ok = false;
        }
    }

    // synced data
    for (Machine* m : {&player, &spectator})
    {
        if (m->syncedSram != host.syncedSram || m->clock != host.clock)
        {
            std::printf("  SYNC MISMATCH on %s\n", m->label);
            ok = false;
        }
    }

    // every machine loaded the host's states at the end of the same frames,
    // and every frame ended in the same state everywhere
    {
        auto before = [](const std::vector<std::pair<unsigned, uint64_t>>& loads, unsigned frames) {
            std::vector<std::pair<unsigned, uint64_t>> result;
            for (const auto& load : loads)
            {
                if (load.first < frames)
                {
                    result.push_back(load);
                }
            }
            return result;
        };
        if (spectator.loads != host.loads || before(player.loads, playerFrames) != before(host.loads, playerFrames))
        {
            std::printf("  FAIL: states loaded at different frames (host %zu, player %zu, spectator %zu)\n", host.loads.size(),
                        player.loads.size(), spectator.loads.size());
            ok = false;
        }
        for (unsigned f = 0; f < Frames; f++)
        {
            if (spectator.stateAt[f] != host.stateAt[f] || (f < playerFrames && player.stateAt[f] != host.stateAt[f]))
            {
                std::printf("  FAIL: STATE MISMATCH at the end of frame %u\n", f);
                ok = false;
                break;
            }
        }
        if (!host.loads.empty())
        {
            std::printf("  states loaded at the end of frames:");
            for (const auto& load : host.loads)
            {
                std::printf(" %u", load.first);
            }
            std::printf("\n");
        }
    }

    // guests who have the game play their own: the host sent them nothing
    if (!scenario.sendGame && (player.gameOffers != 0 || player.gameReceived || spectator.gameOffers != 0 || spectator.gameReceived))
    {
        std::printf("  FAIL: the host sent the game to a guest who has it\n");
        ok = false;
    }

    if (ok && scenario.check)
    {
        ok = scenario.check(host, player, spectator);
    }

    // the host compared everyone's game with its own
    {
        SessionInfo info = host.session->GetInfo();
        if (scenario.spectatorDesyncsAt == 0 && scenario.spectatorDesyncsFrom == 0 &&
            (!info.desyncs.empty() || host.desyncEvents != 0))
        {
            std::printf("  FAIL: the host reported a desync that didn't happen\n");
            ok = false;
        }
        // everyone hears of each time the spectator's game drifts apart and
        // comes back together; at the end it's apart only if it drifted for good
        int apart    = (scenario.spectatorDesyncsAt != 0) + (scenario.spectatorDesyncsFrom != 0);
        int together = scenario.spectatorDesyncsAt != 0;
        for (Machine* m : {&host, &player, &spectator})
        {
            if (m->desyncEvents != apart || m->resyncEvents != together)
            {
                std::printf("  FAIL: [%s] heard of %d desyncs and %d returns, not %d and %d\n", m->label,
                            m->desyncEvents.load(), m->resyncEvents.load(), apart, together);
                ok = false;
            }
        }
        if (scenario.spectatorDesyncsFrom != 0)
        {
            auto it = info.desyncs.find(spectator.id);
            if (it == info.desyncs.end() || it->second != scenario.spectatorDesyncsFrom || info.desyncs.size() != 1)
            {
                std::printf("  FAIL: the spectator's desync from frame %u wasn't kept (%zu desyncs shown", scenario.spectatorDesyncsFrom, info.desyncs.size());
                for (auto& [who, at] : info.desyncs)
                {
                    std::printf(", player %u at %u", unsigned(who), unsigned(at));
                }
                std::printf(")\n");
                ok = false;
            }
        }
        else if (!info.desyncs.empty())
        {
            std::printf("  FAIL: a desync that healed is still shown\n");
            ok = false;
        }
    }

    // Desync diagnostics: every machine logged the hash parts of each frame
    // where the spectator's game started to differ in any way and where it
    // drifted apart (not where it came back), and after the first desync saved
    // its state once, at the end of the same frame as everyone else, from the
    // final run of that frame
    {
        std::vector<int> logged;
        std::vector<int> drifts;
        for (unsigned f = 1; f < spectator.stateAt.size(); f++)
        {
            if (CoreDiffers(spectator, f) && !CoreDiffers(spectator, f - 1))
            {
                logged.push_back(int(f));
            }
        }
        for (unsigned f : {scenario.spectatorDesyncsAt, scenario.spectatorDesyncsFrom})
        {
            if (f != 0)
            {
                drifts.push_back(int(f));
                if (std::find(logged.begin(), logged.end(), int(f)) == logged.end())
                {
                    logged.push_back(int(f));
                }
            }
        }
        std::sort(logged.begin(), logged.end());
        std::vector<Machine*> machines = {&host, &spectator};
        if (scenario.playerLeavesAt == 0)
        {
            machines.push_back(&player);
        }
        for (Machine* m : machines)
        {
            if (m->partsLogged != logged)
            {
                std::printf("  FAIL: [%s] logged the hash parts of %zu frames, not of the %zu where a game started to differ\n",
                            m->label, m->partsLogged.size(), logged.size());
                ok = false;
            }
            if (drifts.empty())
            {
                if (m->dumpSaves != 0)
                {
                    std::printf("  FAIL: [%s] saved its state without a desync\n", m->label);
                    ok = false;
                }
                continue;
            }
            std::string name = m == &host ? "Host" : m == &player ? "Player" : "Watcher";
            std::string ending = "-frame" + std::to_string(host.dumpFrame) + "-" + name + ".st";
            if (m->dumpFrames.size() != 1 || m->dumpFrame != host.dumpFrame || m->dumpFrame <= unsigned(drifts[0]))
            {
                std::printf("  FAIL: [%s] saved its state at the end of %zu frames (the last %u), not once after frame %d, like the host (%u)\n",
                            m->label, m->dumpFrames.size(), m->dumpFrame, drifts[0], host.dumpFrame);
                ok = false;
            }
            else if (m->dumpState != m->stateAt[m->dumpFrame] || m->dumpState != host.stateAt[m->dumpFrame])
            {
                std::printf("  FAIL: [%s] the state it saved last isn't the one frame %u ended with\n", m->label, m->dumpFrame);
                ok = false;
            }
            else if (m->dumpPath.rfind("Log/RMG-desync-", 0) != 0 || m->dumpPath.size() < ending.size() ||
                     m->dumpPath.compare(m->dumpPath.size() - ending.size(), ending.size(), ending) != 0)
            {
                std::printf("  FAIL: [%s] the state's file is %s\n", m->label, m->dumpPath.c_str());
                ok = false;
            }
        }
        if (!drifts.empty())
        {
            std::printf("  state dumps at the end of frame %u, saved by the host %u, the player %u and the spectator %u times (more: a rollback ran it again)\n",
                        host.dumpFrame, host.dumpSaves, player.dumpSaves, spectator.dumpSaves);
        }
    }

    std::printf("  catch-up frames: host %d player %d spectator %d; authority changes seen by the host: %d\n",
                host.caughtUp, player.caughtUp, spectator.caughtUp, host.authorityChanges);
    for (Machine* m : {&host, &player, &spectator})
    {
        if (m->session == nullptr)
        {
            continue;
        }
        RollbackStats stats = m->session->GetInfo().rollback;
        if (stats.guessedFrames != 0 || m->rollbacks != 0)
        {
            std::printf("  [%s] guessed %llu, rolled back %u times (%llu frames re-run, deepest %u), slowed down %u times\n",
                        m->label, (unsigned long long)stats.guessedFrames, m->rollbacks,
                        (unsigned long long)stats.framesRerun, m->deepest, m->slowDowns);
        }
    }

    // a game ending on the host ends it for everyone, but the session stays
    if (scenario.playerLeavesAt == 0)
    {
        host.session->GameStopped();
        std::this_thread::sleep_for(200ms);
        if (player.session->GetInfo().playing || spectator.session->GetInfo().playing)
        {
            std::printf("  FAIL: the game still runs on a guest after the host stopped it\n");
            ok = false;
        }
    }

    // the host leaving ends the session for the guests
    host.session->Leave();
    for (int i = 0; i < 300 && !(spectator.ended && (player.ended || scenario.playerLeavesAt != 0)); i++)
    {
        std::this_thread::sleep_for(10ms);
    }
    if (!spectator.ended)
    {
        std::printf("  FAIL: the spectator didn't notice the host leaving\n");
        ok = false;
    }

    player.session.reset();
    spectator.session.reset();
    host.session.reset();

    std::printf(ok ? "  PASS\n" : "  FAIL\n");
    return ok;
}

int main()
{
    // progress shows up as it happens, also when the output goes to a file
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    if (const char* drop = std::getenv("RMG_NETPLAY_NEW_DROP_PERCENT"))
    {
        g_dropPercent = drop;
    }
    if (const char* address = std::getenv("RMG_NETPLAY_NEW_TEST_ADDRESS"))
    {
        g_address = address;
    }
    std::printf("joining %s\n", g_address.c_str());
    for (const LocalAddress& local : Transport::GetLocalAddresses())
    {
        std::printf("local address: %s%s\n", local.WithPort(DefaultPort).c_str(), local.global ? " (global)" : "");
    }

    std::vector<Scenario> scenarios;

    // Lockstep: every player writes their own input `lag` frames ahead.
    // The host pauses the game for a moment in the middle.
    {
        Scenario s;
        s.name = "Lockstep, with a pause, and the spectator apart at frame 500 only, then for good from 700";
        s.port = 47123;
        s.spectatorDesyncsAt   = 500;
        s.spectatorDesyncsFrom = 700;
        s.during = [](Machine& host, Machine&, Machine&) {
            std::this_thread::sleep_for(5s);
            host.session->SetPaused(true);
            std::this_thread::sleep_for(700ms);
            host.session->SetPaused(false);
        };
        s.check = [](Machine& host, Machine& player, Machine& spectator) {
            auto expected = [](uint8_t id, unsigned lag, unsigned f) { return default_input(id, f >= lag ? f - lag : 0); };
            for (unsigned f = 0; f < Frames; f++)
            {
                if (host.seen[f][0] == NotRead)
                {
                    continue;
                }
                if (host.seen[f][0] != expected(HostPlayer, 2, f) || host.seen[f][2] != expected(player.id, 2, f))
                {
                    std::printf("  WRONG INPUT frame %u\n", f);
                    return false;
                }
                if (host.seen[f][1] != EmptyPort || host.seen[f][3] != EmptyPort)
                {
                    std::printf("  EMPTY PORT READ frame %u\n", f);
                    return false;
                }
            }
            if (player.pausedEvents == 0 || spectator.pausedEvents == 0)
            {
                std::printf("  FAIL: not everyone heard about the pause\n");
                return false;
            }
            return true;
        };
        scenarios.push_back(s);
    }

    // Golf (Mario Golf turns it on): the host and the player take turns
    // "shooting" (pressing A); in between they only aim with the D-pad and
    // look around with the C buttons, which Mario Golf's mask ignores.
    {
        Scenario s;
        s.name = "Golf, taking turns, the spectator apart at frame 150 for a moment, and its core state different at 400 alone";
        s.spectatorDesyncsAt = 150;
        s.spectatorBlipAt    = 400;
        s.port = 47124;
        s.internalName = "MarioGolf64";
        s.mode = Mode::Golf;
        s.inputOf = [](uint8_t player, unsigned frame) -> uint32_t {
            unsigned turn = frame / 120;
            bool myTurn = (player == HostPlayer) == (turn % 2 == 0);
            if (myTurn && frame % 120 >= 20 && frame % 120 < 40)
            {
                return 0x80; // A: a shot
            }
            return (frame % 17 == 0) ? 0x0101 : 0; // D-pad right + C right: aiming, ignored
        };
        s.check = [](Machine& host, Machine& player, Machine&) {
            if (host.authorityChanges < 4 || host.authoritiesSeen.count(player.id) == 0)
            {
                std::printf("  FAIL: the authority didn't change hands enough (%d changes)\n", host.authorityChanges);
                return false;
            }
            // every shot reached the game
            for (unsigned turn = 0; turn < Frames / 120; turn++)
            {
                int port = (turn % 2 == 0) ? 0 : 2;
                bool shot = false;
                for (unsigned f = turn * 120; f < std::min(Frames, turn * 120 + 120); f++)
                {
                    shot = shot || (host.seen[f][port] != NotRead && (host.seen[f][port] & 0x80));
                }
                if (!shot)
                {
                    std::printf("  FAIL: the shot in turn %u never reached the game\n", turn);
                    return false;
                }
            }
            return true;
        };
        scenarios.push_back(s);
    }

    // Authority: the player writes everyone's input, then the host switches
    // to Lockstep in the middle of the game.
    {
        Scenario s;
        s.name = "Authority (the player), then Lockstep, and the spectator apart at frame 150 only";
        s.spectatorDesyncsAt = 150;
        s.port = 47125;
        s.mode = Mode::Authority;
        s.playerIsAuthority = true;
        s.during = [](Machine& host, Machine&, Machine&) {
            std::this_thread::sleep_for(6s);
            set_mode(*host.session, Mode::Lockstep);
        };
        s.check = [](Machine& host, Machine& player, Machine&) {
            if (host.authoritiesSeen.count(player.id) == 0 || host.authoritiesSeen.count(HostPlayer) == 0)
            {
                std::printf("  FAIL: the host's input wasn't written by the player and then the host\n");
                return false;
            }
            // the state dump mark goes into the host's stream, which the player writes then
            if (host.hostStreamBy[host.dumpFrame] != player.id)
            {
                std::printf("  FAIL: the player didn't write the host's stream at frame %u, which has the state dump mark\n",
                            host.dumpFrame);
                return false;
            }
            return true;
        };
        scenarios.push_back(s);
    }

    // A player leaves in the middle: the host takes over their input and
    // the game goes on with their controller idle.
    {
        Scenario s;
        s.name = "A player leaves mid-game";
        s.port = 47126;
        s.playerLeavesAt = 400;
        s.check = [](Machine& host, Machine& player, Machine&) {
            if (host.framesRun != Frames)
            {
                std::printf("  FAIL: the host stopped at frame %u\n", host.framesRun);
                return false;
            }
            // near the end, the player's port is idle
            for (unsigned f = Frames - 100; f < Frames; f++)
            {
                if (host.seen[f][2] != NotRead && host.seen[f][2] != 0)
                {
                    std::printf("  FAIL: the player's port isn't idle at frame %u (%08x)\n", f, host.seen[f][2]);
                    return false;
                }
            }
            return true;
        };
        scenarios.push_back(s);
    }

    // The player writes everyone's input (the host's too, so the messages the
    // host sends go into frames the player writes), then leaves: the host
    // takes over, and the messages it sent them that no frame had yet go into
    // its own frames (the message check below covers that none get lost)
    {
        Scenario s;
        s.name = "Authority (the player), who leaves mid-game";
        s.port = 47135;
        s.mode = Mode::Authority;
        s.playerIsAuthority = true;
        s.playerLeavesAt = 400;
        s.hostMessageBurstAt = 385;
        s.check = [](Machine& host, Machine& player, Machine&) {
            if (host.authoritiesSeen.count(player.id) == 0 || host.authoritiesSeen.count(HostPlayer) == 0 ||
                host.framesRun != Frames)
            {
                std::printf("  FAIL: the player didn't write the host's input and then the host\n");
                return false;
            }
            std::printf("  the host sent %u messages to the stream's authority again\n", host.session->GetInfo().messagesResent);
            return true;
        };
        scenarios.push_back(s);
    }

    // Change everyone's lag during play, then return to the loopback
    // estimate without waiting for a manual delay to decay one frame at a time.
    {
        Scenario s;
        s.name = "Lockstep with manual lag and a return to Auto";
        s.port = 47151;
        s.autoLag = true;
        s.during = [](Machine& host, Machine& player, Machine&) {
            wait_frame(host, 150);
            host.session->SetLag(7);
            wait_frame(host, 300);
            player.session->SetLag(1); // only the host can change it
            wait_frame(host, 500);
            host.session->SetLag(std::nullopt);
        };
        s.check = [](Machine& host, Machine& player, Machine&) {
            SessionInfo info = host.session->GetInfo();
            if (info.manualLag || info.Find(HostPlayer)->lag != 0 || info.Find(player.id)->lag != 0)
            {
                std::printf("  FAIL: both players should be back on Auto\n");
                return false;
            }
            if (!host.timingReports || !player.timingReports)
            {
                std::printf("  FAIL: missing local frame timing reports\n");
                return false;
            }
            for (unsigned f = 350; f < 700; f++)
            {
                if ((f >= 480 && f < 550) || host.seen[f][0] == NotRead)
                {
                    continue;
                }
                unsigned lag = f < 500 ? 7 : 0;
                if (host.seen[f][0] != default_input(HostPlayer, f - lag) || host.seen[f][2] != default_input(player.id, f - lag))
                {
                    std::printf("  FAIL: expected %u frames of shared lag at frame %u\n", lag, f);
                    return false;
                }
            }
            return true;
        };
        scenarios.push_back(s);
    }

    // Lockstep with the automatic lag: on loopback the delay fits in the
    // spare time of every frame, so nobody needs any lag.
    {
        Scenario s;
        s.name = "Lockstep with the automatic lag";
        s.port = 47127;
        s.autoLag = true;
        s.check = [](Machine& host, Machine& player, Machine&) {
            SessionInfo info = host.session->GetInfo();
            uint8_t hostLag = info.Find(HostPlayer)->lag, playerLag = info.Find(player.id)->lag;
            std::printf("  automatic lag: host %u, player %u\n", hostLag, playerLag);
            if (hostLag != 0 || playerLag != 0)
            {
                std::printf("  FAIL: on loopback the automatic lag should be 0\n");
                return false;
            }
            return true;
        };
        scenarios.push_back(s);
    }

    // The same, but the player's machine is slow: its frames take nearly a
    // whole frame to emulate. Lockstep has one lag for everyone, still small
    // on loopback.
    {
        Scenario s;
        s.name = "Lockstep with the automatic lag and a slow player";
        s.port = 47128;
        s.autoLag = true;
        s.playerBusyUs = 16500;
        s.check = [](Machine& host, Machine& player, Machine&) {
            SessionInfo info = host.session->GetInfo();
            uint8_t hostLag = info.Find(HostPlayer)->lag, playerLag = info.Find(player.id)->lag;
            std::printf("  automatic lag: host %u, player %u (player's ping %u ms)\n", hostLag, playerLag,
                        info.Find(player.id)->ping);
            if (hostLag != playerLag || hostLag > 1)
            {
                std::printf("  FAIL: Lockstep should give everyone the same small lag\n");
                return false;
            }
            return true;
        };
        scenarios.push_back(s);
    }

    // what every Rollback scenario checks: the players guessed, guessed
    // wrong and went back, never further than the window allows; the
    // spectator never guessed
    auto rolledBack = [](Machine& host, Machine& player, Machine& spectator) {
        for (Machine* m : {&host, &player})
        {
            if (m->session == nullptr)
            {
                continue;
            }
            RollbackStats stats = m->session->GetInfo().rollback;
            if (stats.guessedFrames == 0 || m->rollbacks == 0)
            {
                std::printf("  FAIL: %s didn't guess and roll back (%llu guesses, %u rollbacks)\n", m->label,
                            (unsigned long long)stats.guessedFrames, m->rollbacks);
                return false;
            }
            // (one more than the window: a frame may have no snapshot)
            if (m->deepest > RollbackWindow + 2)
            {
                std::printf("  FAIL: %s rolled back %u frames, past the window\n", m->label, m->deepest);
                return false;
            }
        }
        if (spectator.session->GetInfo().rollback.guessedFrames != 0 || spectator.rollbacks != 0)
        {
            std::printf("  FAIL: the spectator guessed\n");
            return false;
        }
        return true;
    };

    // Rollback at lag 0: on loopback a frame often isn't there yet when
    // it's needed, so it's guessed, and input that changes every few frames
    // makes some guesses wrong. The host pauses in the middle.
    {
        Scenario s;
        s.name = "Rollback at lag 0, with a pause, the spectator apart at frame 300 for a moment, and its core state different at 900 alone";
        s.spectatorDesyncsAt = 300;
        s.spectatorBlipAt    = 900;
        s.port = 47129;
        s.mode = Mode::Rollback;
        s.lag = 0;
        s.inputOf = changing_input;
        s.during = [](Machine& host, Machine&, Machine&) {
            std::this_thread::sleep_for(5s);
            host.session->SetPaused(true);
            std::this_thread::sleep_for(700ms);
            host.session->SetPaused(false);
        };
        s.check = [rolledBack](Machine& host, Machine& player, Machine& spectator) {
            if (player.pausedEvents == 0 || spectator.pausedEvents == 0)
            {
                std::printf("  FAIL: not everyone heard about the pause\n");
                return false;
            }
            return rolledBack(host, player, spectator);
        };
        scenarios.push_back(s);
    }

    // Rollback over a slower network (25 ms each way) with the automatic
    // lag: the lag covers what guessing doesn't (what each machine can re-run
    // in its spare time, up to RollbackHide frames)
    {
        Scenario s;
        s.name = "Rollback with 25 ms of delay each way and the automatic lag, and the spectator apart from frame 400";
        s.spectatorDesyncsFrom = 400;
        s.port = 47130;
        s.mode = Mode::Rollback;
        s.autoLag = true;
        s.delayMs = 25;
        s.inputOf = changing_input;
        s.check = [rolledBack](Machine& host, Machine& player, Machine& spectator) {
            SessionInfo info = host.session->GetInfo();
            uint8_t hostLag = info.Find(HostPlayer)->lag, playerLag = info.Find(player.id)->lag;
            std::printf("  automatic lag: host %u, player %u (player's ping %u ms)\n", hostLag, playerLag,
                        info.Find(player.id)->ping);
            if (hostLag > 2 || playerLag > 2)
            {
                std::printf("  FAIL: Rollback should need less lag here\n");
                return false;
            }
            return rolledBack(host, player, spectator);
        };
        scenarios.push_back(s);
    }

    // Rollback when a player leaves: the host writes their input from then
    // on (idle), which everyone guessed differently
    {
        Scenario s;
        s.name = "Rollback, a player leaves mid-game";
        s.port = 47131;
        s.mode = Mode::Rollback;
        s.lag = 0;
        s.inputOf = changing_input;
        s.playerLeavesAt = 400;
        s.check = [rolledBack](Machine& host, Machine& player, Machine& spectator) {
            if (host.framesRun != Frames)
            {
                std::printf("  FAIL: the host stopped at frame %u\n", host.framesRun);
                return false;
            }
            for (unsigned f = Frames - 100; f < Frames; f++)
            {
                if (host.seen[f][2] != NotRead && host.seen[f][2] != 0)
                {
                    std::printf("  FAIL: the player's port isn't idle at frame %u (%08x)\n", f, host.seen[f][2]);
                    return false;
                }
            }
            return rolledBack(host, player, spectator);
        };
        scenarios.push_back(s);
    }

    // Switching modes mid-game: Rollback, Lockstep, Authority, Rollback
    {
        Scenario s;
        s.name = "Rollback, then Lockstep, Authority and Rollback again";
        s.port = 47132;
        s.mode = Mode::Rollback;
        s.lag = 0;
        s.inputOf = changing_input;
        s.during = [](Machine& host, Machine& player, Machine&) {
            std::this_thread::sleep_for(3s);
            set_mode(*host.session, Mode::Lockstep);
            std::this_thread::sleep_for(2s);
            set_mode(*host.session, Mode::Authority, player.id);
            std::this_thread::sleep_for(2s);
            set_mode(*host.session, Mode::Rollback);
        };
        s.check = rolledBack;
        scenarios.push_back(s);
    }

    // The host changes the speed in Authority mode: the session switches to
    // Lockstep, and every machine gets the speed factor, then the speed
    // limiter off, at the same frames. A guest can't change them. Switching
    // to Golf puts them back to 100% and on, everywhere.
    {
        Scenario s;
        s.name = "The host changes the speed in Authority (to Lockstep), then Golf puts it back";
        s.port = 47138;
        s.mode = Mode::Authority;
        s.playerIsAuthority = true;
        auto problems = std::make_shared<std::string>();
        s.during = [problems](Machine& host, Machine& player, Machine&) {
            std::this_thread::sleep_for(3s);
            const m64p_netplay_new_callbacks* cb = host.session->GetCallbacks();
            if (!cb->request_pacing(cb->context, 200, -1))
            {
                *problems += "  FAIL: the host couldn't change the speed\n";
            }
            if (host.session->GetInfo().mode != Mode::Lockstep)
            {
                *problems += "  FAIL: changing the speed didn't switch to Lockstep\n";
            }
            const m64p_netplay_new_callbacks* guest = player.session->GetCallbacks();
            if (guest->request_pacing(guest->context, 50, -1))
            {
                *problems += "  FAIL: a guest changed the speed\n";
            }
            std::this_thread::sleep_for(1s);
            cb->request_pacing(cb->context, -1, 0);
            std::this_thread::sleep_for(500ms);
            set_mode(*host.session, Mode::Golf);
        };
        s.check = [problems](Machine& host, Machine& player, Machine& spectator) {
            std::printf("%s", problems->c_str());
            if (!problems->empty())
            {
                return false;
            }
            for (Machine* m : {&host, &player, &spectator})
            {
                std::printf("  [%s] pacing:", m->label);
                for (const auto& [frame, speed, limiter] : m->pacing)
                {
                    std::printf(" frame %d %d%% limiter %s;", frame, speed, limiter ? "on" : "off");
                }
                std::printf("\n");
            }
            if (host.pacing.size() != 3 || host.pacing[0][1] != 200 || host.pacing[0][2] != 1 ||
                host.pacing[1][1] != 200 || host.pacing[1][2] != 0 || host.pacing[2][1] != 100 || host.pacing[2][2] != 1)
            {
                std::printf("  FAIL: the host's pacing wasn't 200%% on, 200%% off, then 100%% on\n");
                return false;
            }
            if (player.pacing != host.pacing || spectator.pacing != host.pacing)
            {
                std::printf("  FAIL: the pacing changed at different frames, or to different values\n");
                return false;
            }
            if (host.session->GetInfo().mode != Mode::Golf)
            {
                std::printf("  FAIL: the session isn't in Golf in the end\n");
                return false;
            }
            return true;
        };
        scenarios.push_back(s);
    }

    // Big messages (up to the most a plugin may send), many small ones on
    // one frame, and a guest's: the player writes the host's frames, so the
    // frames that carry the host's messages go from the player through the
    // host to the spectator, with a fifth of the input packets lost. Each
    // message's bytes go once, on the reliable channel; the frames carry
    // only the numbers, and nobody uses a frame before it has the bytes. The
    // message check below covers that every message arrives exactly once, on
    // the same frame everywhere.
    {
        Scenario s;
        s.name = "Large messages, relayed, with 20% of input packets lost";
        s.port = 47136;
        s.mode = Mode::Authority;
        s.playerIsAuthority = true;
        s.largeMessages = true;
        s.dropPercent = 20;
        s.check = [](Machine& host, Machine&, Machine&) {
            size_t largest = 0;
            unsigned onOneFrame = 0;
            for (unsigned f = 0; f < Frames; f++)
            {
                unsigned many = 0;
                for (const std::string& message : host.delivered[f])
                {
                    largest = std::max(largest, message.size());
                    many += message.rfind("h300:many", 0) == 0 ? 1 : 0;
                }
                onOneFrame = std::max(onOneFrame, many);
            }
            std::printf("  largest message %zu bytes; at most %u of the 40 small ones on one frame\n", largest, onOneFrame);
            if (largest != M64P_NETPLAY_NEW_MAX_MESSAGE || onOneFrame == 0 || onOneFrame >= 40)
            {
                std::printf("  FAIL: the big message, or the small ones spread over frames, didn't arrive\n");
                return false;
            }
            return true;
        };
        scenarios.push_back(s);
    }

    // Only the host has the game: it sends it to the player and the spectator
    // at once (in memory), they play it, and the game runs as with their own
    {
        Scenario s;
        s.name = "The guests don't have the game: the host sends it, and they play it";
        s.port = 47140;
        s.sendGame = true;
        scenarios.push_back(s);
    }
    // the same in Rollback, with a fifth of the input packets lost
    {
        Scenario s;
        s.name = "The host sends the game, then Rollback with 20% of input packets lost";
        s.port = 47141;
        s.sendGame = true;
        s.mode = Mode::Rollback;
        s.lag = 0;
        s.inputOf = changing_input;
        s.dropPercent = 20;
        scenarios.push_back(s);
    }

    // Savestates: the host loads states during the game, which every machine
    // loads at the end of the same frame (the general checks compare them,
    // and every frame's state). Some are as big as an m64p savestate (16 MB,
    // mostly zeros, or noise), some small.
    struct States
    {
        std::vector<uint8_t> small1 = fake_state(1, 64 * 1024, false);
        std::vector<uint8_t> small2 = fake_state(2, 64 * 1024, true);
        std::vector<uint8_t> full   = fake_state(3, 16 * 1024 * 1024, false);
        std::vector<uint8_t> noise  = fake_state(4, 16 * 1024 * 1024, true);
        std::vector<uint8_t> noise1 = fake_state(5, 1024 * 1024, true);
        std::vector<uint8_t> noise4 = fake_state(6, 4 * 1024 * 1024, true);
    };
    auto states = std::make_shared<States>();
    auto hash = [](const std::vector<uint8_t>& state) { return fnv64(state.data(), state.size()); };
    // the host loaded these, in this order, and everyone heard of each
    auto loaded = [](std::vector<uint64_t> expected) {
        return [expected](Machine& host, Machine& player, Machine& spectator) {
            std::vector<uint64_t> got;
            for (const auto& load : host.loads)
            {
                got.push_back(load.second);
            }
            if (got != expected)
            {
                std::printf("  FAIL: the host loaded %zu states, not the %zu expected (or others)\n", got.size(), expected.size());
                return false;
            }
            for (Machine* m : {&host, &player, &spectator})
            {
                if (m->loadedMessages != static_cast<int>(expected.size()))
                {
                    std::printf("  FAIL: [%s] heard of %d loaded states\n", m->label, m->loadedMessages.load());
                    return false;
                }
            }
            return true;
        };
    };

    // Lockstep: a state; then one replaced by another before it arrived; then
    // one loaded while the game is paused, which loads once it runs again
    {
        Scenario s;
        s.name = "Lockstep, the host loads states (one replaced before it arrived, one while paused)";
        s.port = 47144;
        auto pausedAt = std::make_shared<std::atomic<unsigned>>(0);
        s.during = [states, pausedAt](Machine& host, Machine&, Machine&) {
            wait_frame(host, 150);
            load_state(host, states->small1);
            wait_frame(host, 350);
            load_state(host, states->noise);
            load_state(host, states->small2);
            wait_frame(host, 550);
            host.session->SetPaused(true);
            std::this_thread::sleep_for(300ms);
            *pausedAt = host.liveFrame.load();
            load_state(host, states->noise1);
            std::this_thread::sleep_for(1s);
            host.session->SetPaused(false);
        };
        auto check = loaded({hash(states->small1), hash(states->small2), hash(states->noise1)});
        s.check = [check, pausedAt](Machine& host, Machine& player, Machine& spectator) {
            if (!check(host, player, spectator))
            {
                return false;
            }
            if (host.loads[2].first < *pausedAt)
            {
                std::printf("  FAIL: the state loaded while paused at frame %u loaded at frame %u\n", pausedAt->load(), host.loads[2].first);
                return false;
            }
            return true;
        };
        scenarios.push_back(s);
    }
    // Golf and Authority: the player writes the host's stream, which carries
    // the message that says when it loads
    {
        Scenario s;
        s.name = "Golf, the host loads a state of 16 MB";
        s.port = 47145;
        s.internalName = "MarioGolf64";
        s.mode = Mode::Golf;
        s.inputOf = [](uint8_t player, unsigned frame) -> uint32_t {
            bool myTurn = (player == HostPlayer) == ((frame / 120) % 2 == 0);
            return (myTurn && frame % 120 >= 20 && frame % 120 < 40) ? 0x80 : 0;
        };
        s.during = [states](Machine& host, Machine&, Machine&) {
            wait_frame(host, 130);
            load_state(host, states->full);
        };
        s.check = loaded({hash(states->full)});
        scenarios.push_back(s);
    }
    {
        Scenario s;
        s.name = "Authority (the player), the host loads two states";
        s.port = 47146;
        s.mode = Mode::Authority;
        s.playerIsAuthority = true;
        s.during = [states](Machine& host, Machine&, Machine&) {
            wait_frame(host, 200);
            load_state(host, states->small1);
            wait_frame(host, 500);
            load_state(host, states->noise1);
        };
        s.check = loaded({hash(states->small1), hash(states->noise1)});
        scenarios.push_back(s);
    }
    // Rollback: nobody guesses past the frame a state loads after, the
    // snapshots before it are dropped, and a wrong guess before it is
    // corrected before it loads
    {
        Scenario s;
        s.name = "Rollback with 25 ms of delay each way, the host loads states";
        s.port = 47147;
        s.mode = Mode::Rollback;
        s.lag = 0;
        s.delayMs = 25;
        s.inputOf = changing_input;
        s.during = [states](Machine& host, Machine&, Machine&) {
            wait_frame(host, 200);
            load_state(host, states->full);
            wait_frame(host, 500);
            load_state(host, states->small1);
        };
        auto check = loaded({hash(states->full), hash(states->small1)});
        s.check = [check, rolledBack](Machine& host, Machine& player, Machine& spectator) {
            return check(host, player, spectator) && rolledBack(host, player, spectator);
        };
        scenarios.push_back(s);
    }
    {
        Scenario s;
        s.name = "Rollback with 25 ms of delay and 20% of input packets lost, the host loads states";
        s.port = 47148;
        s.mode = Mode::Rollback;
        s.lag = 0;
        s.delayMs = 25;
        s.dropPercent = 20;
        s.inputOf = changing_input;
        s.during = [states](Machine& host, Machine&, Machine&) {
            wait_frame(host, 200);
            load_state(host, states->full);
            wait_frame(host, 450);
            load_state(host, states->noise1);
            load_state(host, states->small2);
        };
        auto check = loaded({hash(states->full), hash(states->small2)});
        s.check = [check, rolledBack](Machine& host, Machine& player, Machine& spectator) {
            return check(host, player, spectator) && rolledBack(host, player, spectator);
        };
        scenarios.push_back(s);
    }
    // a player leaves while the state is on its way: the others load it
    {
        Scenario s;
        s.name = "Rollback, a player leaves while a state is on its way";
        s.port = 47149;
        s.mode = Mode::Rollback;
        s.lag = 0;
        s.inputOf = changing_input;
        // (they leave once part of it arrived, see below)
        s.playerLeavesAt = Frames - 1;
        auto leftAt = std::make_shared<std::atomic<int>>(-1);
        s.during = [states, leftAt](Machine& host, Machine& player, Machine&) {
            wait_frame(host, 400);
            load_state(host, states->noise);
            // the player leaves once the host saw some of it arrive
            wait_for(30, [&]() {
                const PlayerInfo* p = host.session->GetInfo().Find(player.id);
                *leftAt = p != nullptr ? p->receiving : -1;
                return *leftAt > 0;
            });
            player.leaveAt = player.liveFrame + 5;
            wait_for(30, [&]() { return host.session->GetInfo().Find(player.id) == nullptr; });
        };
        s.check = [states, hash, leftAt](Machine& host, Machine& player, Machine& spectator) {
            std::printf("  the player left with %d%% of the state\n", leftAt->load());
            if (*leftAt <= 0 || *leftAt >= 100)
            {
                std::printf("  FAIL: the player didn't leave while the state was on its way\n");
                return false;
            }
            if (host.loads.size() != 1 || host.loads[0].second != hash(states->noise) || !player.loads.empty() ||
                host.loadedMessages != 1 || spectator.loadedMessages != 1)
            {
                std::printf("  FAIL: the state didn't load once for the host and the spectator only\n");
                return false;
            }
            return true;
        };
        scenarios.push_back(s);
    }
    // A machine that can't load the state ends the game for everyone (it
    // never runs on, apart from the others)
    {
        Scenario s;
        s.name = "The player can't load the host's state: the game ends for everyone";
        s.port = 47150;
        s.playerFailsLoads = true;
        s.during = [states](Machine& host, Machine&, Machine&) {
            wait_frame(host, 200);
            load_state(host, states->small1);
        };
        s.check = [](Machine& host, Machine& player, Machine& spectator) {
            // (the others load it there too if they get there before they hear)
            unsigned at = player.failedLoadAt;
            std::printf("  the player couldn't load the state after frame %u; the host loaded it %zu times, the spectator %zu\n",
                        at, host.loads.size(), spectator.loads.size());
            for (Machine* m : {&host, &spectator})
            {
                if (m->loads.size() > 1 || (m->loads.size() == 1 && m->loads[0].first != at))
                {
                    std::printf("  FAIL: [%s] loaded the state elsewhere\n", m->label);
                    return false;
                }
            }
            for (Machine* m : {&host, &player, &spectator})
            {
                std::lock_guard<std::mutex> lock(m->endedMutex);
                bool told = std::find(m->gameEnded.begin(), m->gameEnded.end(), "Player couldn't load the host's state") !=
                            m->gameEnded.end();
                if (at == 0 || !told || m->framesRun > at + 30)
                {
                    std::printf("  FAIL: [%s] %s, and ran to frame %u (the state loaded after %u)\n", m->label,
                                told ? "heard why the game ended" : "didn't hear why the game ended", m->framesRun, at);
                    return false;
                }
            }
            return true;
        };
        scenarios.push_back(s);
    }

    bool ok = true;

    // The host can change the shared override only in the two modes
    // that delay input. Keep it for the next switch back, including zero.
    {
        Session session({});
        std::string error;
        if (!session.Host(47152, {"Host", "v1", "rsp", "gfx", ""}, "Test Game", "ABC", "", error))
        {
            std::printf("  FAIL: lag test host: %s\n", error.c_str());
            return 1;
        }
        session.SetLag(255);
        bool valid = session.GetInfo().Find(HostPlayer)->lag == MaxLag;
        for (Mode mode : {Mode::Authority, Mode::Golf})
        {
            set_mode(session, mode, HostPlayer);
            session.SetLag(3);
            SessionInfo info = session.GetInfo();
            valid &= info.manualLag == MaxLag && info.Find(HostPlayer)->lag == 0;
        }
        set_mode(session, Mode::Rollback, HostPlayer);
        valid &= session.GetInfo().Find(HostPlayer)->lag == MaxLag;
        session.SetPorts(HostPlayer, 0);
        valid &= session.GetInfo().Find(HostPlayer)->lag == 0;
        session.SetPorts(HostPlayer, 1);
        valid &= session.GetInfo().Find(HostPlayer)->lag == MaxLag;
        session.SetLag(0);
        valid &= session.GetInfo().manualLag == 0;
        session.SetLag(std::nullopt);
        valid &= !session.GetInfo().manualLag;
        if (!valid)
        {
            std::printf("  FAIL: session lag across mode and port changes\n");
            ok = false;
        }
        session.Leave();
    }

    // Hold back the guest's input until after the host requests a snapshot.
    // The host hasn't sampled its own zero-lag input at the safe point.
    {
        std::printf("=== Rollback input arrives before the snapshot\n");
        Session host({}), guest({});
        std::string error;
        LocalInfo player{"Guest", "v1", "rsp", "gfx", ""};
        if (!host.Host(47153, {"Host", "v1", "rsp", "gfx", ""}, "Test Game", "ABC", "", error) ||
            !guest.Join(g_address, 47153, player, error) ||
            !wait_for(5, [&]() { return guest.GetInfo().myId != NoPlayer && host.GetInfo().players.size() == 2; }))
        {
            std::printf("  FAIL: snapshot test join: %s\n", error.c_str());
            return 1;
        }
        guest.SetHasGame(true, player);
        host.SetPorts(HostPlayer, 1);
        host.SetPorts(guest.GetInfo().myId, 2);
        set_mode(host, Mode::Rollback, HostPlayer);
        host.SetLag(0);
        if (!wait_for(5, [&]() { return host.CanStart(error); }) || !host.Start({}, error) ||
            !wait_for(5, [&]() { return guest.GetInfo().playing; }))
        {
            std::printf("  FAIL: snapshot test start: %s\n", error.c_str());
            return 1;
        }

        const auto* local = host.GetCallbacks();
        const auto* remote = guest.GetCallbacks();
        unsigned confirmed = 0;
        int want = 0;
        bool valid = local->rollback(local->context, 0, &confirmed, &want) == -1 && want &&
                     local->snapshot_needed(local->context, 0);
        m64p_netplay_new_input input[4]{};
        remote->sample(remote->context, 0, input);
        valid &= wait_for(5, [&]() { return !local->snapshot_needed(local->context, 0); });
        // The next remote frame is still missing. Once it arrives ahead of
        // the boundary, the host shouldn't request a snapshot at all.
        local->sample(local->context, 0, input);
        valid &= local->snapshot_needed(local->context, 1);
        remote->sample(remote->context, 1, input);
        valid &= wait_for(5, [&]() { return !local->snapshot_needed(local->context, 1); });
        valid &= local->rollback(local->context, 1, &confirmed, &want) == -1 && !want && confirmed == 1;
        std::printf("  %s\n", valid ? "PASS" : "FAIL");
        ok = valid && ok;
    }

    // A delay Auto had to restore immediately shouldn't be tried again
    // every few seconds. Increases and larger improvements still get through.
    {
        std::printf("=== Lockstep retries a failed lag reduction less often\n");
        LagState lag{2};
        auto checks = [&lag](int count, uint8_t needed) {
            for (int i = 0; i < count; i++)
            {
                lag.Update(needed, true);
            }
            return lag.automatic;
        };
        bool good = checks(2, 1) == 2 && checks(1, 1) == 1 && checks(1, 2) == 2 &&
                    checks(14, 1) == 2 && checks(1, 1) == 1 && checks(1, 2) == 2 &&
                    checks(3, 0) == 1 && checks(1, 2) == 2 && checks(1, 3) == 3;
        std::printf("  %s\n", good ? "PASS" : "FAIL");
        ok = good && ok;
    }

    // The MD5 the host's game is checked with: the standard's, over the N64's
    // byte order (a .v64 or .n64 ROM hashes like its .z64, as in the core)
    {
        std::printf("=== MD5\n");
        auto md5 = [](const std::string& text) {
            Md5 hash;
            hash.Update(reinterpret_cast<const uint8_t*>(text.data()), text.size());
            return hash.Final();
        };
        bool right = md5("") == "D41D8CD98F00B204E9800998ECF8427E" && md5("abc") == "900150983CD24FB0D6963F7D28E17F72" &&
                     md5("The quick brown fox jumps over the lazy dog") == "9E107D9D372BB6826BD81D3542A419D6" &&
                     md5(std::string(1000, 'x')) == md5(std::string(1000, 'x'));
        std::vector<uint8_t> z64 = fake_rom(100000, 1), v64 = z64, n64 = z64;
        for (size_t i = 0; i < z64.size(); i += 4)
        {
            std::swap(v64[i], v64[i + 1]);
            std::swap(v64[i + 2], v64[i + 3]);
            std::swap(n64[i], n64[i + 3]);
            std::swap(n64[i + 1], n64[i + 2]);
        }
        // (in parts, as the game arrives)
        RomMd5 parts;
        for (size_t i = 0; i < v64.size(); i += 32768)
        {
            parts.Update(v64.data() + i, std::min<size_t>(32768, v64.size() - i));
        }
        bool swapped = rom_md5(v64) == rom_md5(z64) && rom_md5(n64) == rom_md5(z64) && parts.Final() == rom_md5(z64);
        std::printf("  %s\n", right && swapped ? "PASS" : "FAIL");
        ok = right && swapped && ok;
    }

    // Sending the game to two guests at once, with 20 ms of delay each way so
    // it takes a while: one leaves halfway, and the other still gets all of
    // it. A game that isn't the one the host named, or too big, isn't used.
    {
        std::printf("=== A guest leaves while the host sends the game\n");
        set_env("RMG_NETPLAY_NEW_DELAY_MS", "20");
        Machine host{"host"}, leaver{"leaver"}, stayer{"stayer"};
        for (Machine* m : {&host, &leaver, &stayer})
        {
            m->session = std::make_unique<Session>([m](const Event& event) { on_event(*m, event); });
        }
        std::vector<uint8_t> game = fake_rom(4 * 1024 * 1024, 7);
        LocalInfo info{"Host", "v1", "rsp", "gfx", ""};
        std::string error;
        bool good = host.session->Host(47142, info, "Test Game", rom_md5(game), "", error);
        host.session->SetGameData(game);
        info.name = "Leaver";
        good = good && leaver.session->Join(g_address, 47142, info, error);
        info.name = "Stayer";
        good = good && stayer.session->Join(g_address, 47142, info, error);
        good = good && wait_for(5, [&]() {
                   return host.session->GetInfo().players.size() == 3 && leaver.session->GetInfo().myId != NoPlayer &&
                          stayer.session->GetInfo().myId != NoPlayer && !stayer.session->GetInfo().gameMD5.empty() &&
                          !leaver.session->GetInfo().gameMD5.empty();
               });
        uint8_t leaverId = leaver.session->GetInfo().myId;
        leaver.session->SetHasGame(false, info);
        stayer.session->SetHasGame(false, info);

        // the leaver leaves once a part of the game is there
        int leftAt = -1;
        good = good && wait_for(30, [&]() {
                   const SessionInfo mine = leaver.session->GetInfo();
                   const PlayerInfo* me = mine.Find(leaverId);
                   leftAt = me != nullptr ? me->receiving : -1;
                   return leftAt >= 20;
               });
        bool midway = good && leftAt < 100 && !leaver.gameReceived;
        leaver.session->Leave();
        bool forgot = leaver.session->TakeReceivedGame().empty();
        bool gone = wait_for(10, [&]() { return host.session->GetInfo().players.size() == 2; });

        // the stayer gets all of it
        bool arrived = wait_for(60, [&]() { return stayer.gameReceived.load(); });
        std::vector<uint8_t> received = stayer.session->TakeReceivedGame();
        bool whole = arrived && received == game && stayer.gameOffers == 1 && stayer.gameRefused == 0;
        stayer.session->SetHasGame(true, info);
        std::string reason;
        bool canStart = wait_for(5, [&]() { return host.session->CanStart(reason); });
        std::printf("  the leaver left at %d%%%s; the stayer got %zu of %zu bytes%s\n", leftAt, midway ? "" : " (not midway)",
                    received.size(), game.size(), canStart ? ", and the game can start" : (", but: " + reason).c_str());
        good = good && midway && forgot && gone && whole && canStart;
        stayer.session->Leave();
        host.session->Leave();
        set_env("RMG_NETPLAY_NEW_DELAY_MS", nullptr);

        // a game whose MD5 isn't the one the host named is refused
        Machine host2{"host"}, guest{"guest"};
        for (Machine* m : {&host2, &guest})
        {
            m->session = std::make_unique<Session>([m](const Event& event) { on_event(*m, event); });
        }
        info.name = "Host";
        bool refused = host2.session->Host(47143, info, "Test Game", "0123456789ABCDEF0123456789ABCDEF", "", error);
        host2.session->SetGameData(fake_rom(100000, 3));
        info.name = "Guest";
        refused = refused && guest.session->Join(g_address, 47143, info, error) &&
                  wait_for(5, [&]() { return !guest.session->GetInfo().gameMD5.empty(); });
        guest.session->SetHasGame(false, info);
        refused = refused && wait_for(10, [&]() { return guest.gameRefused != 0; }) && !guest.gameReceived &&
                  guest.session->TakeReceivedGame().empty();
        // and one too big isn't sent
        host2.session->SetGameData(std::vector<uint8_t>(MaxGameBytes + 1));
        bool tooBig = host2.session->GetInfo().gameSize == 0;
        std::printf("  a damaged game %s; one too big %s\n", refused ? "was refused" : "WASN'T REFUSED",
                    tooBig ? "isn't sent" : "IS SENT");
        guest.session->Leave();
        host2.session->Leave();

        good = good && refused && tooBig;
        std::printf("  %s\n", good ? "PASS" : "FAIL");
        ok = good && ok;
    }

    // Everyone gets the host's Game Mods package before a game, also a guest
    // who joins later, and the game waits for it; everyone gets the host's
    // seed with the game; a new package (or none) replaces the one there was
    {
        std::printf("=== Everyone gets the host's Game Mods\n");
        set_env("RMG_NETPLAY_NEW_DELAY_MS", "20");
        Machine host{"host"}, early{"early"}, late{"late"};
        for (Machine* m : {&host, &early, &late})
        {
            m->session = std::make_unique<Session>([m](const Event& event) { on_event(*m, event); });
        }
        // (half of it compresses, half doesn't)
        std::vector<uint8_t> mods = fake_rom(600 * 1024, 11);
        LocalInfo info{"Host", "v1", "rsp", "gfx", ""};
        std::string error, reason;
        bool good = host.session->Host(47144, info, "Test Game", "ABC", "", error);
        host.session->SetModsData(mods);
        info.name = "Early";
        good = good && early.session->Join(g_address, 47144, info, error) &&
               wait_for(5, [&]() { return early.session->GetInfo().myId != NoPlayer; });
        early.session->SetHasGame(true, info);
        // the game waits until the package is there
        bool waited = good && wait_for(5, [&]() {
                          return !host.session->CanStart(reason) && reason.find("Game Mods") != std::string::npos;
                      });
        std::printf("  while it arrives: %s\n", reason.c_str());
        bool first = wait_for(30, [&]() { return host.session->CanStart(reason); }) && early.session->ModsData() == mods;

        // one who joins later gets it too
        info.name = "Late";
        good = good && late.session->Join(g_address, 47144, info, error) &&
               wait_for(5, [&]() { return late.session->GetInfo().myId != NoPlayer; });
        late.session->SetHasGame(true, info);
        bool second = wait_for(30, [&]() { return host.session->CanStart(reason); }) && late.session->ModsData() == mods;

        // the seed is the host's everywhere
        bool started = host.session->Start({}, error) &&
                       wait_for(5, [&]() { return early.starting.load() && late.starting.load(); });
        uint64_t seed = host.session->GameSeed();
        bool seeds = started && seed != 0 && early.session->GameSeed() == seed && late.session->GameSeed() == seed;
        host.session->GameStopped();
        bool stopped = wait_for(5, [&]() {
            return !early.session->GetInfo().playing && !late.session->GetInfo().playing && !host.session->GetInfo().playing;
        });

        // none replaces it
        host.session->SetModsData({});
        bool none = stopped && wait_for(10, [&]() {
                        return host.session->CanStart(reason) && early.session->ModsData().empty() &&
                               late.session->ModsData().empty();
                    });
        // and a new one replaces that
        std::vector<uint8_t> other = fake_rom(40 * 1024, 12);
        host.session->SetModsData(other);
        bool replaced = none && wait_for(10, [&]() {
                            return host.session->CanStart(reason) && early.session->ModsData() == other &&
                                   late.session->ModsData() == other;
                        });
        std::printf("  waited %d, early %d, late %d, seed %016llx the same %d, none %d, replaced %d\n", waited, first,
                    second, static_cast<unsigned long long>(seed), seeds, none, replaced);
        late.session->Leave();
        early.session->Leave();
        host.session->Leave();
        set_env("RMG_NETPLAY_NEW_DELAY_MS", nullptr);
        good = good && waited && first && second && seeds && none && replaced;
        std::printf("  %s\n", good ? "PASS" : "FAIL");
        ok = good && ok;
    }

    // Rollback isn't available with a plugin that can't save its state
    {
        std::printf("=== Rollback refused with a plugin that can't save its state\n");
        Scenario s;
        s.port = 47133;
        Session host([](const Event&) {});
        LocalInfo info{"Host", "v1", "rsp", "gfx", "video plugin can't save its state for rollback"};
        std::string error;
        bool refused = host.Host(s.port, info, "Test Game", "ABC", "", error) &&
                       !host.SetMode(Mode::Rollback, HostPlayer, error) && !error.empty() &&
                       host.GetInfo().mode == Mode::Lockstep;
        std::printf("  %s\n  %s\n", error.c_str(), refused ? "PASS" : "FAIL");
        ok = refused && ok;
        host.Leave();
    }

    // A spectator can't be the authority: closing their game would leave
    // everyone waiting for the frames they write
    {
        std::printf("=== A spectator can't be the authority\n");
        Session host([](const Event&) {});
        Session watcher([](const Event&) {});
        LocalInfo info{"Host", "v1", "rsp", "gfx", ""};
        std::string error;
        bool refused = host.Host(47137, info, "Test Game", "ABC", "", error);
        info.name = "Watcher";
        refused = refused && watcher.Join(g_address, 47137, info, error);
        for (int i = 0; refused && i < 300 && (host.GetInfo().players.size() < 2 || watcher.GetInfo().myId == NoPlayer); i++)
        {
            std::this_thread::sleep_for(10ms);
        }
        uint8_t id = watcher.GetInfo().myId;
        host.SetPorts(id, 0x0);
        refused = refused && host.GetInfo().players.size() == 2 && !host.SetMode(Mode::Authority, id, error) &&
                  !error.empty() && host.GetInfo().mode != Mode::Authority;
        std::printf("  %s\n", error.c_str());
        // with a port, they can
        host.SetPorts(id, 0x2);
        std::string unused;
        bool allowed = host.SetMode(Mode::Authority, id, unused) && host.GetInfo().authorityPlayer == id;
        // and when the host takes their ports away, the host is the authority again
        host.SetPorts(id, 0x0);
        bool reset = host.GetInfo().authorityPlayer == HostPlayer;
        std::printf("  %s\n", refused && allowed && reset ? "PASS" : "FAIL");
        ok = refused && allowed && reset && ok;
        watcher.Leave();
        host.Leave();
    }

    // RMG_NETPLAY_NEW_TEST_ONLY=text runs only the scenarios whose names contain it
    const char* only = std::getenv("RMG_NETPLAY_NEW_TEST_ONLY");
    for (const Scenario& scenario : scenarios)
    {
        if (only == nullptr || std::strstr(scenario.name, only) != nullptr)
        {
            ok = run(scenario) && ok;
        }
    }

    std::printf(ok ? "ALL PASS\n" : "SOME FAILED\n");
    return ok ? 0 : 1;
}
