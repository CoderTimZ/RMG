# RMG (CoderTimZ fork)

This is a fork of [Rosalie's Mupen GUI](https://github.com/Rosalie241/RMG), a free and open-source mupen64plus front-end written in C++. It keeps RMG's simple interface and adds Game Mods, a new peer-to-peer netplay with Rollback, and Archipelago support.

Everything RMG does upstream still works the same way; this page covers what the fork adds.

## Download

Builds of this fork are on [GitHub Releases](https://github.com/CoderTimZ/RMG/releases):

* **Windows:** the installer or the portable zip
* **Linux:** the AppImage

A release, `r<number>`, is made by hand: **Run workflow** on the Actions tab, on `master` (pushes don't build anything). Release builds check this fork's releases for updates at startup, and can be checked by hand with Help > **Check for RMG Updates**.

## What's Different From Upstream

### Game Mods

Game Mods are Lua mods that RMG runs while a game plays, with the dynamic recompiler. Each mod package has a manifest that describes its features and settings, and RMG builds a per-game settings dialog from it (tabs, check boxes, drop-downs, numbers and percentages), opened by right-clicking a game in the ROM list and choosing **Edit Mod Settings**.

* The packages live in [CoderTimZ/N64-Game-Mods](https://github.com/CoderTimZ/N64-Game-Mods): Mario Party 1, 2 and 3, and Mario Golf.
* RMG downloads them and offers updates when a new release is out (Help > **Check for Mod Updates**). RMG keeps them in `Data/N64GameMods`. Packages of your own, or other people's, go in `Data/UserGameMods`, which RMG never changes (a package's folder name must be unique across both folders).
* Mods can connect to a server set in their settings, such as a bingo board.
* Game Mods run deterministically (fixed Lua settings and correctly rounded math), so they stay in sync in netplay.

### New Netplay

A new netplay modeled on [AQZ's](https://github.com/CoderTimZ/NetplayInputPlugin), built by default. It replaces RMG's server-based netplay.

* **No server needed:** players connect straight to the host over UDP (port 6420 by default). The host's router can be asked to forward the port with UPnP or NAT-PMP.
* **Four modes,** switchable mid-game: **Lockstep**, **Rollback** (runs ahead on predicted input and rewinds when a guess was wrong), **Authority** (one player writes everyone's input, so only the players who lag fall behind) and **Golf** (like Authority, but whoever starts playing becomes the authority).
* **Input lag** defaults to Auto, which measures round trips in frames and works with the speed limiter off. In Lockstep and Rollback, the host can set a shared delay of 0–60 frames next to **Mode**, even during play. Step down from 0 to return to **Auto**. The player table shows each player's effective delay.
* **Troubleshooting slow games** — Each PC writes a `[NETPLAY] Timing` line to its RMG log about every five seconds. Compare the same VI range on both PCs. High busy time points to local work, while input wait can come from the connection or a slower peer. An NTSC game normally runs at about 60 VI/s even when it draws fewer frames.
* **The host sends what guests are missing:** the game itself and its Game Mods go to guests who don't have them, kept in memory, never written to their disk.
* **The host is in charge:** its settings apply to everyone, and it can load save states, change the speed and turn the frame limiter on or off for everyone during a game.
* **Desync detection:** players are told when the games really disagree (not just cosmetic pixels), and the details are logged for debugging.

Rollback works with GLideN64 and Parallel RDP, and with the HLE, Parallel and cxd4 RSP plugins.

The legacy netplay is still in the source, but only built with the CMake option `NETPLAY` (off by default, and off in this fork's releases).

### Archipelago

RMG can run BizHawk Lua scripts, so [Archipelago's](https://archipelago.gg) N64 connectors work with it unchanged. Open them from **Lua Scripts...** or pass `--lua=<path>` on the command line, which is what Archipelago's launcher does.

### Smaller Changes

* **ROM versions:** a per-game choice of whether ROM hacks and other versions of a game share its saves, settings and cheats (off by default, so an Archipelago seed doesn't overwrite your save).
* **Crop:** cut off the picture's edges, set per game in RMG and applied by the video plugins.
* **Input:** preset profiles, the input device kept per player, and XInput controllers in a stable order.
* **Cheats:** cheat files can be named after the ROM instead of its CRC.
* **Status bar:** shows VI/s.
* Fixes in GLideN64 and Parallel RDP.

## Support

Report issues with this fork on [its GitHub issues](https://github.com/CoderTimZ/RMG/issues). For issues that also happen in upstream RMG, see [Rosalie241/RMG](https://github.com/Rosalie241/RMG).

## License

Rosalie's Mupen GUI, and this fork, are licensed under the [GNU General Public License v3.0](https://www.gnu.org/licenses/gpl-3.0.en.html).

## Showcase

![RomBrowser](Package/Screenshots/RomBrowser.png)
![InGame](Package/Screenshots/InGame.png)
![InputSettings](Package/Screenshots/InputSettings.png)

## Building

#### Linux
* Portable Debian/Ubuntu

  ```bash
  sudo apt-get -y install cmake libusb-1.0-0-dev libhidapi-dev libsamplerate0-dev libspeex-dev libminizip-dev libsdl3-dev libfreetype6-dev libgl1-mesa-dev libglu1-mesa-dev pkg-config zlib1g-dev binutils-dev libspeexdsp-dev qt6-base-dev qt6-websockets-dev libqt6svg6-dev libvulkan-dev build-essential nasm git zip ninja-build
  ./Source/Script/Build.sh Release
  ```

* Portable Fedora
  ```bash
  sudo dnf install libusb1-devel hidapi-devel libsamplerate-devel minizip-compat-devel SDL3-devel freetype-devel mesa-libGL-devel mesa-libGLU-devel pkgconfig zlib-ng-devel binutils-devel speexdsp-devel qt6-qtbase-devel qt6-qtsvg-devel qt6-qtwebsockets-devel vulkan-devel gcc-c++ nasm git ninja-build
  ./Source/Script/Build.sh Release
  ```

* Portable Arch Linux
  ```bash
  sudo pacman -S --needed make cmake gcc libusb hidapi freetype2 libpng qt6 sdl3 libsamplerate nasm minizip pkgconf vulkan-headers git
  ./Source/Script/Build.sh Release
  ```

* Portable OpenSUSE Tumbleweed
  ```bash
  sudo zypper install SDL3-devel cmake freetype2-devel gcc gcc-c++ libusb-1_0-devel libhidapi-devel libhidapi-hidraw0 libpng16-devel libsamplerate-devel make nasm ninja pkgconf-pkg-config speex-devel vulkan-devel zlib-devel qt6-tools-devel qt6-opengl-devel qt6-widgets-devel qt6-svg-devel minizip-devel git
  ./Source/Script/Build.sh Release
  ```

When it's done building, executables can be found in `Bin/Release`

* Installation/Packaging
```bash
export src_dir="$(pwd)"
export build_dir="$(pwd)/build"
mkdir -p "$build_dir"
cmake -S "$src_dir" -B "$build_dir" -DCMAKE_BUILD_TYPE="Release" -DPORTABLE_INSTALL="OFF" -DCMAKE_INSTALL_PREFIX="/usr" -G "Ninja"
cmake --build "$build_dir"
cmake --install "$build_dir" --prefix="/usr"
```

#### Windows
* Download & Install [MSYS2](https://www.msys2.org/) (UCRT64)
```bash
pacman -S --needed make mingw-w64-ucrt-x86_64-cmake mingw-w64-ucrt-x86_64-gcc mingw-w64-ucrt-x86_64-libatomic mingw-w64-ucrt-x86_64-libusb mingw-w64-ucrt-x86_64-hidapi mingw-w64-ucrt-x86_64-freetype mingw-w64-ucrt-x86_64-libpng mingw-w64-ucrt-x86_64-qt6 mingw-w64-ucrt-x86_64-sdl3 mingw-w64-ucrt-x86_64-sdl3-net mingw-w64-ucrt-x86_64-speexdsp mingw-w64-ucrt-x86_64-libsamplerate mingw-w64-ucrt-x86_64-libusb mingw-w64-ucrt-x86_64-nasm mingw-w64-ucrt-x86_64-minizip mingw-w64-ucrt-x86_64-vulkan-headers git
./Source/Script/Build.sh Release
```

When it's done building, executables can be found in `Bin/Release`

#### Build Options

Options that differ from upstream, passed to CMake as `-D<OPTION>=ON` or `OFF`:

| Option | Default | What it does |
| --- | --- | --- |
| `NETPLAY_NEW` | `ON` | The new netplay |
| `NETPLAY` | `OFF` | The legacy, server-based netplay |
| `UPDATER` | `OFF` | Checks this fork's releases for updates (on in release builds) |
| `NETPLAY_NEW_TESTS` | `OFF` | The new netplay's loopback test, and hooks for testing it with several copies of RMG |
| `GAME_MODS_TESTS` | `OFF` | The Game Mods' unit tests (`RMG-GameMods-Tests`) |

Without `RMG_RELEASE_VERSION` set, the version shown is the commit hash. Netplay requires every player to have the same version.

#### Building Every Way

GitHub only builds what a release has (Windows and Linux x86_64, Release, with the optional features on). `Source/Script/BuildAll.ps1` builds the rest on a Windows computer: Windows (MSYS2) and Linux (WSL), each with the optional features (`VRU`, `USE_ANGRYLION`, `UPDATER`, `NETPLAY`, and on Linux `APPIMAGE_UPDATER`) on and off, in Release and Debug, and runs the Game Mods unit tests in each (with the [N64-Game-Mods](https://github.com/CoderTimZ/N64-Game-Mods) checkout next to RMG's, if there is one). Once, in WSL (Debian 13 or Ubuntu 24.04), install what the Linux builds need:

```bash
./Source/Script/SetupWSL.sh
```

Then, in PowerShell:

```powershell
powershell -File Source\Script\BuildAll.ps1
```

It prints a table of the builds (built or not, and the unit tests' results) and exits with 1 if one fails. `-Platform Windows` or `Linux`, `-Configuration Release` and `-Features ON` build fewer; `-Clean` starts the builds over. The Windows builds are in `Build/All`, the Linux ones in WSL's `~/rmg-all` (the sources are copied there first, since building from `/mnt/c` is slow), and the logs in `Build/All/logs`.
