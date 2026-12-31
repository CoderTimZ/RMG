/*
 * RMG-GameMods - installing downloaded Game Mods (see Updates.hpp)
 */
#include "Updates.hpp"
#include "Manifest.hpp"

#include <cstdlib>
#include <cstring>
#include <fstream>
#include <regex>
#include <sstream>
#include <system_error>

namespace fs = std::filesystem;

namespace GameMods
{
bool ReadModsInfo(const fs::path& folder, ModsInfo& info, std::string& error)
{
    info = ModsInfo();
    std::ifstream file(folder / "mods.json", std::ios::binary);
    if (!file)
    {
        error = "it has no mods.json";
        return false;
    }
    std::stringstream text;
    text << file.rdbuf();
    const std::string json = text.str();
    // (the release's own file, written by its workflow: a flat object)
    std::smatch m;
    if (std::regex_search(json, m, std::regex("\"version\"\\s*:\\s*\"([^\"]*)\"")))
        info.version = m[1];
    if (std::regex_search(json, m, std::regex("\"commit\"\\s*:\\s*\"([^\"]*)\"")))
        info.commit = m[1];
    if (std::regex_search(json, m, std::regex("\"api\"\\s*:\\s*([0-9]{1,7})\\b")))
        info.api = std::atoi(m[1].str().c_str());
    if (info.version.empty() || info.api < 1)
    {
        error = "its mods.json has no version or api";
        return false;
    }
    return true;
}

bool ReadRelease(const std::string& json, const std::string& file, std::string& tag, std::string& url)
{
    // (an asset's download URL ends with its name; only the release has a tag_name)
    std::string name;
    for (char c : file)
        name += std::string(std::strchr(".^$|()[]{}*+?\\", c) != nullptr && c != 0 ? "\\" : "") + c;
    std::smatch m;
    if (!std::regex_search(json, m, std::regex("\"tag_name\"\\s*:\\s*\"([^\"]+)\"")))
        return false;
    tag = m[1];
    if (!std::regex_search(json, m, std::regex("\"browser_download_url\"\\s*:\\s*\"(https://[^\"]*/" + name + ")\"")))
        return false;
    url = m[1];
    return true;
}

long long ReleaseNumber(const std::string& version)
{
    if (version.size() < 2 || version.size() > 12 || version[0] != 'r')
        return -1;
    long long n = 0;
    for (size_t i = 1; i < version.size(); ++i)
    {
        if (version[i] < '0' || version[i] > '9')
            return -1;
        n = n * 10 + (version[i] - '0');
    }
    return n;
}

RmgReleaseStatus CompareRmgRelease(const std::string& current, const std::string& latest)
{
    const auto release = ReleaseNumber(latest);
    if (release < 0)
        return RmgReleaseStatus::Unknown;
    // Manual checks on development builds can offer a release, but cannot confirm they are current.
    return ReleaseNumber(current) >= release ? RmgReleaseStatus::Current : RmgReleaseStatus::UpdateAvailable;
}

void RecoverMods(const fs::path& target)
{
    std::error_code e;
    fs::path old = target;
    old += ".old";
    if (!fs::exists(target, e) && fs::is_directory(old, e))
        fs::rename(old, target, e);
}

bool InstallMods(const fs::path& unpacked, const fs::path& target, ModsInfo& info, std::string& error)
{
    std::error_code e;
    auto fail = [&](const std::string& why) {
        fs::remove_all(unpacked, e);
        error = why;
        return false;
    };
    if (!ReadModsInfo(unpacked, info, error))
        return fail("the release isn't Game Mods: " + error);
    if (ReleaseNumber(info.version) < 0)
        return fail("the release isn't Game Mods: its mods.json's version isn't a release's (r<number>)");
    if (!fs::is_directory(unpacked / "lib", e))
        return fail("the release isn't Game Mods: it has no lib folder");
    if (info.api > GAME_MODS_API)
        return fail("the Game Mods " + info.version + " need a newer RMG (Game Mods API " + std::to_string(info.api) +
                    "; this RMG has " + std::to_string(GAME_MODS_API) + "): update RMG first");

    RecoverMods(target);
    fs::path old = target;
    old += ".old";
    fs::remove_all(old, e);
    bool had = fs::exists(target, e);
    if (had)
    {
        fs::rename(target, old, e);
        if (e)
            return fail("the installed Game Mods can't be moved aside (" + e.message() + "): are they in use?");
    }
    fs::rename(unpacked, target, e);
    if (e)
    {
        std::string why = e.message();
        if (had)
            fs::rename(old, target, e);
        return fail("the new Game Mods can't be put in place (" + why + ")");
    }
    fs::remove_all(old, e);
    return true;
}
} // namespace GameMods
