/*
 * RMG-GameMods - installing downloaded Game Mods: a release of the mods' repository (CoderTimZ/N64-Game-Mods) is a zip
 * of its packages, the standard library (lib) and a mods.json, {"version": "r<number>", "commit": "...", "api": N}
 * (api: the Game Mods API its packages need, their highest). RMG keeps the downloaded ones in a folder of their own,
 * which an update replaces whole: the release is unpacked next to it, checked, then swapped in, so the folder is always
 * one release or the other, never a mix.
 */
#ifndef RMG_GAMEMODS_UPDATES_HPP
#define RMG_GAMEMODS_UPDATES_HPP
#include <filesystem>
#include <string>

namespace GameMods
{
struct ModsInfo
{
    std::string version; // "r<number>" for a release; anything else (like "dev") for a build of the repository
    std::string commit;
    int api = 0;
};

// A folder's mods.json; false, with why, if it has none or it isn't one
bool ReadModsInfo(const std::filesystem::path& folder, ModsInfo& info, std::string& error);

// A GitHub release (the JSON of the API's releases/latest): its tag, and the download URL of its asset named file;
// false if it has no such asset
bool ReadRelease(const std::string& json, const std::string& file, std::string& tag, std::string& url);

// A release's number ("r142": 142); -1 if it isn't a release's version (a development build's "dev", say)
long long ReleaseNumber(const std::string& version);

enum class RmgReleaseStatus { Unknown, Current, UpdateAvailable };
RmgReleaseStatus CompareRmgRelease(const std::string& current, const std::string& latest);

// Puts the unpacked release (a folder next to target, on the same drive) in target's place, once it has a valid
// mods.json and lib and needs no later API than this RMG's: target is either the old release or the new one, whatever
// fails. False, with why, if it isn't installed (unpacked is removed either way); info: the release's mods.json.
bool InstallMods(const std::filesystem::path& unpacked, const std::filesystem::path& target, ModsInfo& info,
                 std::string& error);

// Puts back a target that an install stopped partway left without its folder (only target.old there)
void RecoverMods(const std::filesystem::path& target);
} // namespace GameMods

#endif // RMG_GAMEMODS_UPDATES_HPP
