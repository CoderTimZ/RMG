/*
 * RMG-GameMods - a package's manifest.lua (see Manifest.hpp)
 */
#include "Manifest.hpp"
#include "ScriptLocale.hpp"
#include "Serializer.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <set>
#include <stdexcept>

#include "lauxlib.h"
#include "lua.h"

namespace
{
constexpr size_t MEMORY_LIMIT = 16u << 20;
constexpr int STEP_LIMIT = 1000000;

struct Limits
{
    size_t memory = 0;
};

void* allocate(void* ud, void* ptr, size_t oldSize, size_t newSize)
{
    Limits* limits = static_cast<Limits*>(ud);
    size_t old = ptr != nullptr ? oldSize : 0;
    if (newSize == 0)
    {
        limits->memory -= old;
        std::free(ptr);
        return nullptr;
    }
    if (newSize > old && limits->memory + (newSize - old) > MEMORY_LIMIT)
        return nullptr;
    void* p = std::realloc(ptr, newSize);
    if (p != nullptr)
        limits->memory = limits->memory - old + newSize;
    return p;
}

void stepLimit(lua_State* L, lua_Debug*)
{
    luaL_error(L, "it runs too long (a manifest only returns a table)");
}

struct Error : std::runtime_error
{
    using std::runtime_error::runtime_error;
};

std::string upper(std::string s)
{
    for (char& c : s)
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

// The fields of the table at index t (read with these, which raise an Error naming where)
struct Table
{
    lua_State* L;
    int t;
    std::string where;

    int get(const char* key) const
    {
        lua_getfield(L, t, key);
        return lua_type(L, -1);
    }

    std::string text(const char* key, bool required = false, const std::string& fallback = "") const
    {
        int type = get(key);
        if (type == LUA_TNIL && !required)
        {
            lua_pop(L, 1);
            return fallback;
        }
        if (type != LUA_TSTRING)
            throw Error(where + "." + key + ": " + (type == LUA_TNIL ? "missing (a text)" : "not a text"));
        size_t length = 0;
        const char* s = lua_tolstring(L, -1, &length);
        std::string value(s, length);
        lua_pop(L, 1);
        return value;
    }

    bool flag(const char* key, bool fallback) const
    {
        int type = get(key);
        bool value = type == LUA_TNIL ? fallback : lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);
        if (type != LUA_TNIL && type != LUA_TBOOLEAN)
            throw Error(where + "." + key + ": not true or false");
        return value;
    }

    bool number(const char* key, double& value) const
    {
        int type = get(key);
        if (type == LUA_TNIL)
        {
            lua_pop(L, 1);
            return false;
        }
        if (type != LUA_TNUMBER)
            throw Error(where + "." + key + ": not a number");
        value = lua_tonumber(L, -1);
        lua_pop(L, 1);
        return true;
    }

    // calls each(index, where) for each item of the list at key (none if it's missing)
    template <typename F> void list(const char* key, F each) const
    {
        int type = get(key);
        if (type == LUA_TNIL)
        {
            lua_pop(L, 1);
            return;
        }
        if (type != LUA_TTABLE)
            throw Error(where + "." + key + ": not a list");
        int list = lua_gettop(L);
        lua_Integer n = static_cast<lua_Integer>(lua_rawlen(L, list));
        for (lua_Integer i = 1; i <= n; ++i)
        {
            lua_rawgeti(L, list, i);
            each(lua_gettop(L), where + "." + key + "[" + std::to_string(i) + "]");
            lua_settop(L, list);
        }
        lua_pop(L, 1);
    }
};

std::string textAt(lua_State* L, int index, const std::string& where)
{
    if (lua_type(L, index) != LUA_TSTRING)
        throw Error(where + ": not a text");
    size_t length = 0;
    const char* s = lua_tolstring(L, index, &length);
    return std::string(s, length);
}

Table tableAt(lua_State* L, int index, const std::string& where)
{
    if (!lua_istable(L, index))
        throw Error(where + ": not a table");
    return Table{L, index, where};
}

void checkId(const std::string& id, const std::string& where, std::set<std::string>& ids)
{
    if (id.empty() || std::isdigit(static_cast<unsigned char>(id[0])) ||
        !std::all_of(id.begin(), id.end(), [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }))
        throw Error(where + ".id: \"" + id + "\" isn't a name (letters, digits and _)");
    if (!ids.insert(id).second)
        throw Error(where + ".id: \"" + id + "\" is used twice");
}

GameMods::SettingInfo readSetting(lua_State* L, int index, const std::string& where, std::set<std::string>& ids)
{
    using Type = GameMods::Setting::Type;
    Table t = tableAt(L, index, where);
    GameMods::SettingInfo s;
    s.type = t.text("type", true);
    s.name = t.text("name");
    s.description = t.text("description");
    s.host = t.flag("host", true);
    if (s.type == "group")
    {
        // (an id only places it in a section)
        s.id = t.text("id");
        if (!s.id.empty())
            checkId(s.id, where, ids);
        t.list("settings", [&](int i, const std::string& w) { s.settings.push_back(readSetting(L, i, w, ids)); });
        return s;
    }
    s.id = t.text("id", true);
    checkId(s.id, where, ids);
    if (s.name.empty())
        s.name = s.id;
    if (s.type == "choice" || s.type == "choices")
    {
        // (an option is kept with the others in one line of mupen64plus.cfg, separated by ;)
        auto addOption = [&](int i, const std::string& w, const std::string& heading) {
            std::string option = textAt(L, i, w);
            if (option.empty() || option.find_first_of(";\n") != std::string::npos)
                throw Error(w + ": empty, or has a ; or a line break");
            if (std::find(s.options.begin(), s.options.end(), option) != s.options.end())
                throw Error(w + ": \"" + option + "\" is there twice");
            s.options.push_back(option);
            s.headings.push_back(heading);
        };
        t.list("options", [&](int i, const std::string& w) {
            if (lua_type(L, i) != LUA_TTABLE)
            {
                addOption(i, w, "");
                return;
            }
            // options under a heading (a choices setting's)
            if (s.type != "choices")
                throw Error(w + ": not a text (only a choices setting's options can be under headings)");
            Table h = tableAt(L, i, w);
            const std::string heading = h.text("name", true);
            h.list("options", [&](int j, const std::string& hw) { addOption(j, hw, heading); });
        });
        if (s.options.empty())
            throw Error(where + ".options: missing (a list of texts)");
        if (s.type == "choice")
            s.headings.clear();
    }
    int type = t.get("default");
    std::string w = where + ".default";
    if (s.type == "toggle")
    {
        s.value.type = Type::Bool;
        if (type != LUA_TNIL && type != LUA_TBOOLEAN)
            throw Error(w + ": not true or false");
        s.value.on = lua_toboolean(L, -1) != 0;
    }
    else if (s.type == "number")
    {
        bool integer = t.flag("integer", false);
        s.value.type = integer ? Type::Integer : Type::Number;
        if (!t.number("min", s.min) || !t.number("max", s.max) || !(s.min <= s.max))
            throw Error(where + ": a number setting needs min and max (min <= max)");
        t.number("step", s.step);
        s.percent = t.flag("percent", false);
        if (integer && s.percent)
            throw Error(where + ": a whole number can't be a percentage");
        if (type != LUA_TNIL && type != LUA_TNUMBER)
            throw Error(w + ": not a number");
        s.value.number = type == LUA_TNIL ? s.min : lua_tonumber(L, -1);
        if (!(s.value.number >= s.min && s.value.number <= s.max) || (integer && std::floor(s.value.number) != s.value.number))
            throw Error(w + ": not one of the setting's numbers");
    }
    else if (s.type == "text")
    {
        s.value.type = Type::Text;
        s.value.text = type == LUA_TNIL ? std::string() : textAt(L, -1, w);
    }
    else if (s.type == "choice")
    {
        s.value.type = Type::Text;
        s.value.text = type == LUA_TNIL ? s.options[0] : textAt(L, -1, w);
        if (std::find(s.options.begin(), s.options.end(), s.value.text) == s.options.end())
            throw Error(w + ": not one of the options");
    }
    else if (s.type == "choices")
    {
        s.value.type = Type::List;
        if (type != LUA_TNIL)
        {
            Table d = tableAt(L, -1, w);
            lua_Integer n = static_cast<lua_Integer>(lua_rawlen(L, d.t));
            for (lua_Integer i = 1; i <= n; ++i)
            {
                lua_rawgeti(L, d.t, i);
                std::string option = textAt(L, -1, w + "[" + std::to_string(i) + "]");
                lua_pop(L, 1);
                if (std::find(s.options.begin(), s.options.end(), option) == s.options.end())
                    throw Error(w + ": \"" + option + "\" isn't one of the options");
                s.value.list.push_back(option);
            }
        }
    }
    else
    {
        throw Error(where + ".type: \"" + s.type + "\" isn't a type of setting (toggle, number, text, choice, choices, group)");
    }
    lua_pop(L, 1);
    return s;
}

void addDefaults(const std::vector<GameMods::SettingInfo>& settings, GameMods::Game& game)
{
    for (const GameMods::SettingInfo& s : settings)
    {
        if (s.type == "group")
            addDefaults(s.settings, game);
        else
            game.config[s.id] = s.value;
    }
}
} // namespace

namespace GameMods
{
bool ReadManifest(const std::string& text, Manifest& manifest, std::string& error)
{
    ScriptLocale locale;
    Limits limits;
    lua_State* L = lua_newstate(allocate, &limits);
    if (L == nullptr)
    {
        error = "out of memory";
        return false;
    }
    manifest = Manifest();
    try
    {
        lua_sethook(L, stepLimit, LUA_MASKCOUNT, STEP_LIMIT);
        if (luaL_loadbufferx(L, text.data(), text.size(), "=manifest.lua", "t") != LUA_OK ||
            lua_pcall(L, 0, 1, 0) != LUA_OK)
            throw Error(lua_tostring(L, -1) != nullptr ? lua_tostring(L, -1) : "it doesn't run");
        lua_sethook(L, nullptr, 0, 0);
        Table m = tableAt(L, -1, "the manifest (what it returns)");
        m.where = "manifest";
        manifest.name = m.text("name", true);
        double api = 0;
        if (!m.number("api", api) || api < 1 || api != std::floor(api) || api > 1000000)
            throw Error("manifest.api: the Game Mods API it needs (a whole number, 1 or more)");
        manifest.api = static_cast<int>(api);
        m.list("games", [&](int i, const std::string& w) {
            Table g = tableAt(L, i, w);
            GameMatch match{upper(g.text("md5")), upper(g.text("crc")), g.text("name")};
            if (match.md5.empty() + match.crc.empty() + match.name.empty() != 2)
                throw Error(w + ": one of md5, crc or name");
            manifest.games.push_back(match);
        });
        m.list("requires", [&](int i, const std::string& w) { manifest.required.push_back(textAt(L, i, w)); });
        std::set<std::string> ids;
        m.list("features", [&](int i, const std::string& w) {
            Table f = tableAt(L, i, w);
            FeatureInfo feature;
            feature.id = f.text("id", true);
            checkId(feature.id, w, ids);
            feature.name = f.text("name", false, feature.id);
            feature.description = f.text("description");
            feature.on = f.flag("on", false);
            f.list("settings", [&](int j, const std::string& sw) { feature.settings.push_back(readSetting(L, j, sw, ids)); });
            manifest.features.push_back(feature);
        });
        m.list("settings", [&](int i, const std::string& w) { manifest.settings.push_back(readSetting(L, i, w, ids)); });
        manifest.server = m.text("server");
        if (!manifest.server.empty())
        {
            const std::map<std::string, SettingInfo> settings = SettingsOf(manifest);
            auto server = settings.find(manifest.server);
            if (server == settings.end() || server->second.type != "text")
                throw Error("manifest.server: " + manifest.server + " isn't one of its text settings");
        }
        // the sections: every feature and package setting in one of them
        std::set<std::string> unplaced;
        for (const FeatureInfo& f : manifest.features)
            unplaced.insert(f.id);
        bool groupWithoutId = false;
        for (const SettingInfo& s : manifest.settings)
        {
            if (s.id.empty())
                groupWithoutId = true;
            else
                unplaced.insert(s.id);
        }
        m.list("sections", [&](int i, const std::string& w) {
            Table s = tableAt(L, i, w);
            SectionInfo section;
            section.name = s.text("name", true);
            section.description = s.text("description");
            s.list("items", [&](int j, const std::string& iw) {
                const std::string id = textAt(L, j, iw);
                if (unplaced.erase(id) == 0)
                    throw Error(iw + ": \"" + id + "\" isn't a feature or one of the package's settings, or is " +
                                "in a section already");
                section.items.push_back(id);
            });
            manifest.sections.push_back(section);
        });
        if (!manifest.sections.empty() && groupWithoutId)
            throw Error("manifest.settings: a group needs an id to be placed in a section");
        if (!manifest.sections.empty() && !unplaced.empty())
            throw Error("manifest.sections: \"" + *unplaced.begin() + "\" isn't in a section");
    }
    catch (const Error& e)
    {
        error = e.what();
        lua_close(L);
        return false;
    }
    lua_close(L);
    return true;
}

bool ManifestMatches(const Manifest& manifest, const std::string& md5, const std::string& crc, const std::string& name)
{
    for (const GameMatch& g : manifest.games)
    {
        if ((!g.md5.empty() && g.md5 == upper(md5)) || (!g.crc.empty() && g.crc == upper(crc)) ||
            (!g.name.empty() && g.name == name))
            return true;
    }
    return false;
}

void DefaultConfig(const Manifest& manifest, Game& game)
{
    game.features.clear();
    game.featuresOff.clear();
    game.config.clear();
    for (const FeatureInfo& f : manifest.features)
    {
        Setting on;
        on.on = f.on;
        game.config[f.id] = on;
        if (f.on)
            game.features.push_back(f.id);
        else
            game.featuresOff.insert(f.id);
        addDefaults(f.settings, game);
    }
    addDefaults(manifest.settings, game);
}
} // namespace GameMods

namespace
{
using GameMods::Setting;

const char* const PACKAGE_MAGIC = "RMG Game Mods package 3";

void putSetting(std::vector<uint8_t>& out, const Setting& s)
{
    Serializer::PutLength(out, static_cast<uint64_t>(s.type));
    switch (s.type)
    {
    case Setting::Type::Bool:
        Serializer::PutLength(out, s.on ? 1 : 0);
        break;
    case Setting::Type::Integer:
    case Setting::Type::Number:
    {
        uint64_t bits;
        std::memcpy(&bits, &s.number, sizeof(bits));
        Serializer::PutU64(out, bits);
        break;
    }
    case Setting::Type::Text:
        Serializer::PutBytes(out, s.text);
        break;
    case Setting::Type::List:
        Serializer::PutLength(out, s.list.size());
        for (const std::string& item : s.list)
            Serializer::PutBytes(out, item);
        break;
    }
}

bool getSetting(Serializer::Reader& in, Setting& s)
{
    uint64_t type = 0, n = 0;
    if (!in.Length(type) || type > static_cast<uint64_t>(Setting::Type::List))
        return false;
    s = Setting();
    s.type = static_cast<Setting::Type>(type);
    switch (s.type)
    {
    case Setting::Type::Bool:
        if (!in.Length(n) || n > 1)
            return false;
        s.on = n == 1;
        return true;
    case Setting::Type::Integer:
    case Setting::Type::Number:
    {
        uint64_t bits = 0;
        if (!in.U64(bits))
            return false;
        std::memcpy(&s.number, &bits, sizeof(bits));
        return std::isfinite(s.number) && (s.type == Setting::Type::Number || std::floor(s.number) == s.number);
    }
    case Setting::Type::Text:
        return in.Bytes(s.text);
    case Setting::Type::List:
        if (!in.Length(n) || n > static_cast<uint64_t>(in.end - in.at))
            return false;
        s.list.resize(static_cast<size_t>(n));
        for (std::string& item : s.list)
            if (!in.Bytes(item))
                return false;
        return true;
    }
    return false;
}

void putFiles(std::vector<uint8_t>& out, const std::map<std::string, std::string>& files)
{
    Serializer::PutLength(out, files.size());
    for (const auto& [name, bytes] : files)
    {
        Serializer::PutBytes(out, name);
        Serializer::PutBytes(out, bytes);
    }
}

bool getFiles(Serializer::Reader& in, std::map<std::string, std::string>& files)
{
    uint64_t n = 0;
    if (!in.Length(n) || n > static_cast<uint64_t>(in.end - in.at))
        return false;
    for (uint64_t i = 0; i < n; ++i)
    {
        std::string name, bytes;
        if (!in.Bytes(name) || !in.Bytes(bytes) || !files.emplace(std::move(name), std::move(bytes)).second)
            return false;
    }
    return true;
}
} // namespace

namespace GameMods
{
std::vector<uint8_t> WritePackage(const Package& package)
{
    std::vector<uint8_t> out;
    Serializer::PutBytes(out, PACKAGE_MAGIC);
    Serializer::PutU32(out, static_cast<uint32_t>(package.api));
    Serializer::PutBytes(out, package.manifest);
    putFiles(out, package.modules);
    putFiles(out, package.assets);
    putFiles(out, package.packages);
    Serializer::PutLength(out, package.settings.size());
    for (const auto& [id, setting] : package.settings)
    {
        Serializer::PutBytes(out, id);
        putSetting(out, setting);
    }
    return out;
}

bool ReadPackage(const uint8_t* data, size_t size, Package& package, std::string& error)
{
    package = Package();
    Serializer::Reader in(data, size);
    std::string magic;
    if (!in.Bytes(magic) || magic != PACKAGE_MAGIC)
    {
        error = "it isn't a Game Mods package";
        return false;
    }
    uint32_t api = 0;
    if (!in.U32(api))
    {
        error = "the package is damaged";
        return false;
    }
    if (api > static_cast<uint32_t>(GAME_MODS_API))
    {
        package.api = static_cast<int>(api);
        error = "it needs a newer RMG (Game Mods API " + std::to_string(api) + "; this RMG has " +
                std::to_string(GAME_MODS_API) + ")";
        return false;
    }
    package.api = static_cast<int>(api);
    uint64_t n = 0;
    bool ok = in.Bytes(package.manifest) && getFiles(in, package.modules) && getFiles(in, package.assets) &&
              getFiles(in, package.packages) && in.Length(n) && n <= static_cast<uint64_t>(in.end - in.at);
    for (uint64_t i = 0; ok && i < n; ++i)
    {
        std::string id;
        Setting setting;
        ok = in.Bytes(id) && getSetting(in, setting) && package.settings.emplace(std::move(id), std::move(setting)).second;
    }
    if (!ok || !in.Done())
    {
        package = Package();
        error = "the package is damaged";
        return false;
    }
    return true;
}

namespace
{
void addInfos(const std::vector<SettingInfo>& settings, std::map<std::string, SettingInfo>& infos)
{
    for (const SettingInfo& s : settings)
    {
        if (s.type == "group")
            addInfos(s.settings, infos);
        else
            infos[s.id] = s;
    }
}
} // namespace

std::map<std::string, SettingInfo> SettingsOf(const Manifest& manifest)
{
    std::map<std::string, SettingInfo> infos;
    for (const FeatureInfo& f : manifest.features)
    {
        SettingInfo on;
        on.id = f.id;
        on.name = f.name;
        on.description = f.description;
        on.type = "toggle";
        on.value.on = f.on;
        infos[f.id] = on;
        addInfos(f.settings, infos);
    }
    addInfos(manifest.settings, infos);
    return infos;
}

Setting CheckedSetting(const SettingInfo& info, const Setting& value)
{
    if (value.type != info.value.type)
        return info.value;
    Setting checked = value;
    switch (value.type)
    {
    case Setting::Type::Bool:
        break;
    case Setting::Type::Integer:
    case Setting::Type::Number:
        if (!std::isfinite(value.number))
            return info.value;
        checked.number = std::min(std::max(value.number, info.min), info.max);
        if (value.type == Setting::Type::Integer)
            checked.number = std::round(checked.number);
        break;
    case Setting::Type::Text:
        if (info.type == "choice" && std::find(info.options.begin(), info.options.end(), value.text) == info.options.end())
            return info.value;
        break;
    case Setting::Type::List:
        // (the options it has, in the manifest's order)
        checked.list.clear();
        for (const std::string& option : info.options)
            if (std::find(value.list.begin(), value.list.end(), option) != value.list.end())
                checked.list.push_back(option);
        break;
    }
    return checked;
}

bool GameOfPackage(const Package& package, const std::map<std::string, Setting>& local, Game& game, std::string& error)
{
    Manifest manifest;
    if (!ReadManifest(package.manifest, manifest, error))
        return false;
    DefaultConfig(manifest, game);
    const std::map<std::string, SettingInfo> infos = SettingsOf(manifest);
    for (const auto& [id, setting] : package.settings)
    {
        auto info = infos.find(id);
        if (info != infos.end())
            game.config[id] = CheckedSetting(info->second, setting);
    }
    for (const auto& [id, setting] : local)
    {
        auto info = infos.find(id);
        if (info != infos.end() && !info->second.host)
            game.config[id] = CheckedSetting(info->second, setting);
    }
    game.features.clear();
    game.featuresOff.clear();
    for (const FeatureInfo& f : manifest.features)
    {
        if (game.config[f.id].on)
            game.features.push_back(f.id);
        else
            game.featuresOff.insert(f.id);
    }
    game.package = manifest.name;
    // (a feature's address only while the feature is on)
    std::function<bool(const std::vector<SettingInfo>&)> hasServer = [&](const std::vector<SettingInfo>& settings) {
        return std::any_of(settings.begin(), settings.end(), [&](const SettingInfo& s) {
            return s.id == manifest.server || hasServer(s.settings);
        });
    };
    game.server.clear();
    if (!manifest.server.empty() &&
        std::none_of(manifest.features.begin(), manifest.features.end(), [&](const FeatureInfo& f) {
            return game.featuresOff.count(f.id) && hasServer(f.settings);
        }))
    {
        game.server = game.config[manifest.server].text;
    }
    game.modules = package.modules;
    game.assets  = package.assets;
    game.packages = package.packages;
    return true;
}
} // namespace GameMods
