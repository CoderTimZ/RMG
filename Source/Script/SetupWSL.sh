#!/usr/bin/env bash
# Installs what building RMG for Linux needs, in WSL's Debian 13 (or Ubuntu 24.04), for Source/Script/BuildAll.ps1:
# the packages the GitHub workflow installs (under Debian's names where they differ), and SDL3 and SDL3_net built
# from source (the versions the workflow builds) into /usr/local. Safe to run again: it skips what's there.
set -euo pipefail

SDL_VERSION="release-3.4.10"
SDL_NET_VERSION="release-3.2.0"

sudo apt-get -y -qq update
sudo apt-get -y -qq install \
    build-essential cmake ninja-build ccache pkg-config git nasm zip xvfb rsync \
    libusb-1.0-0-dev libhidapi-dev libsamplerate0-dev libspeex-dev libspeexdsp-dev libminizip-dev libfreetype-dev \
    libgl1-mesa-dev libglu1-mesa-dev zlib1g-dev binutils-dev libzstd-dev libvulkan-dev mesa-vulkan-drivers \
    qt6-base-dev qt6-svg-dev qt6-websockets-dev \
    libasound2-dev libpulse-dev libaudio-dev libjack-dev libsndio-dev libx11-dev libxext-dev libxrandr-dev \
    libxcursor-dev libxfixes-dev libxi-dev libxss-dev libxtst-dev libxkbcommon-dev libdrm-dev libgbm-dev \
    libgles2-mesa-dev libegl1-mesa-dev libdbus-1-dev libibus-1.0-dev libudev-dev libwayland-dev wayland-protocols

# builds and installs a library from its git tag into /usr/local, unless pkg-config already has that version
build_library() {
    local name="$1" repository="$2" tag="$3" package="$4"
    local wanted="${tag#release-}"
    if [[ "$(pkg-config --modversion "$package" 2>/dev/null || true)" == "$wanted" ]]; then
        echo "$name $wanted is installed"
        return
    fi
    local dir="$HOME/.cache/rmg-deps/$name"
    rm -rf "$dir"
    git clone -q "$repository" "$dir" -b "$tag" --depth=1
    cmake -S "$dir" -B "$dir/build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/usr/local
    cmake --build "$dir/build"
    sudo cmake --install "$dir/build"
    sudo ldconfig
}

# a locale with a decimal comma, for the Game Mods unit tests that check numbers don't follow the computer's language
sudo apt-get -y -qq install locales
if ! locale -a | grep -qi '^de_DE\.utf-\?8$'; then
    sudo sed -i 's/^# *de_DE.UTF-8 UTF-8/de_DE.UTF-8 UTF-8/' /etc/locale.gen
    sudo locale-gen
fi

build_library SDL3 https://github.com/libsdl-org/SDL.git "$SDL_VERSION" sdl3
build_library SDL3_net https://github.com/libsdl-org/SDL_net.git "$SDL_NET_VERSION" sdl3-net

echo "ready to build RMG"
