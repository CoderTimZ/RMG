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
#include <limits>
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

    // calls each(name, text, where) for each name = "text" of the table at key, by name (none if it's missing)
    template <typename F> void names(const char* key, F each) const
    {
        int type = get(key);
        if (type == LUA_TNIL)
        {
            lua_pop(L, 1);
            return;
        }
        if (type != LUA_TTABLE)
            throw Error(where + "." + key + ": not a table of names");
        int table = lua_gettop(L);
        std::map<std::string, std::string> found;
        lua_pushnil(L);
        while (lua_next(L, table) != 0)
        {
            if (lua_type(L, -2) != LUA_TSTRING || lua_type(L, -1) != LUA_TSTRING)
                throw Error(where + "." + key + ": not a table of name = \"text\"");
            size_t nameLength = 0, textLength = 0;
            const char* name = lua_tolstring(L, -2, &nameLength);
            const char* text = lua_tolstring(L, -1, &textLength);
            found[std::string(name, nameLength)] = std::string(text, textLength);
            lua_pop(L, 1);
        }
        lua_pop(L, 1);
        for (const auto& [name, text] : found)
            each(name, text, where + "." + key + "." + name);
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

} // namespace

namespace GameMods
{
bool ValidServerName(const std::string& name)
{
    return !name.empty() && name.size() <= 32 && std::all_of(name.begin(), name.end(), [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
    });
}
} // namespace GameMods

namespace
{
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

GameMods::SettingInfo readSetting(lua_State* L, int index, const std::string& where, std::set<std::string>& ids,
                                  const std::vector<GameMods::SettingInfo>& siblings = {})
{
    using Type = GameMods::Setting::Type;
    Table t = tableAt(L, index, where);
    GameMods::SettingInfo s;
    s.type = t.text("type", true);
    s.name = t.text("name");
    s.description = t.text("description");
    s.host = t.flag("host", true);
    s.sensitive = t.flag("sensitive", false);
    s.showIf = t.text("show_if");
    if (!s.showIf.empty())
    {
        auto source = std::find_if(siblings.begin(), siblings.end(), [&](const auto& other) {
            return other.id == s.showIf && (other.type == "toggle" || other.type == "choice");
        });
        if (source == siblings.end())
            throw Error(where + ".show_if: expected an earlier toggle or choice in this group");
        t.list("show_values", [&](int i, const std::string& at) {
            auto value = textAt(L, i, at);
            if (std::find(source->options.begin(), source->options.end(), value) == source->options.end())
                throw Error(at + ": unknown choice");
            s.showValues.push_back(value);
        });
        if (source->type == "choice" && s.showValues.empty())
            throw Error(where + ".show_values: expected at least one choice");
    }
    if (s.sensitive && s.type != "text")
        throw Error(where + ".sensitive: only text settings can be masked");
    if (s.type == "group")
    {
        // (an id only places it in a section)
        s.id = t.text("id");
        if (!s.id.empty())
            checkId(s.id, where, ids);
        t.list("settings", [&](int i, const std::string& w) { s.settings.push_back(readSetting(L, i, w, ids, s.settings)); });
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
        {
            s.headings.clear();
            auto labels = [&](const Table& source) {
                std::vector<std::string> names;
                source.list("labels", [&](int j, const std::string& at) {
                    auto label = textAt(L, j, at);
                    if (label.empty() || std::find(names.begin(), names.end(), label) != names.end())
                        throw Error(at + ": empty or duplicate label");
                    names.push_back(label);
                });
                if (names.size() != s.options.size())
                    throw Error(source.where + ".labels: expected one label per option");
                return names;
            };
            bool hasLabels = t.get("labels") != LUA_TNIL;
            lua_pop(L, 1);
            if (hasLabels) s.labels = labels(t);
            s.labelsBy = t.text("labels_by");
            if (!s.labelsBy.empty())
            {
                auto ref = std::find_if(siblings.begin(), siblings.end(), [&](const auto& other) {
                    return other.id == s.labelsBy && other.type == "choice";
                });
                if (ref == siblings.end())
                    throw Error(where + ".labels_by: expected an earlier choice in this group");
                t.list("variants", [&](int j, const std::string& at) {
                    Table v = tableAt(L, j, at);
                    auto value = v.text("value", true);
                    if (std::find(ref->options.begin(), ref->options.end(), value) == ref->options.end() ||
                        !s.variants.emplace(value, labels(v)).second)
                        throw Error(at + ".value: unknown or duplicate choice");
                });
                if (s.variants.empty()) throw Error(where + ".variants: missing label variants");
            }
        }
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
        s.percent = t.flag("percent", false);
        if (integer && s.percent)
            throw Error(where + ": a whole number can't be a percentage");
        // (min and max are each optional: without one, there's no limit on that side. A percentage's min, max, step
        // and default are in percent in the manifest; the scripts get fractions: 25% is 0.25)
        const double infinity = std::numeric_limits<double>::infinity();
        if (!t.number("min", s.min))
            s.min = -infinity;
        if (!t.number("max", s.max))
            s.max = infinity;
        if (std::isnan(s.min) || std::isnan(s.max) || !(s.min <= s.max))
            throw Error(where + ": a number setting needs min <= max");
        t.number("step", s.step);
        if (type != LUA_TNIL && type != LUA_TNUMBER)
            throw Error(w + ": not a number");
        // (the default's default: 0, or the limit nearest it)
        s.value.number = type == LUA_TNIL ? std::min(std::max(0.0, s.min), s.max) : lua_tonumber(L, -1);
        if (!std::isfinite(s.value.number))
            throw Error(w + ": not a finite number");
        if (s.percent)
        {
            s.min /= 100;
            s.max /= 100;
            s.step /= 100;
            s.value.number /= 100;
        }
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
        double version = 1;
        if (m.number("version", version) && (version < 1 || version != std::floor(version) || version > 1000000))
            throw Error("manifest.version: the package's version (a whole number, 1 or more)");
        manifest.version = static_cast<int>(version);
        m.list("games", [&](int i, const std::string& w) {
            Table g = tableAt(L, i, w);
            GameMatch match{upper(g.text("md5")), upper(g.text("crc")), g.text("name")};
            if (match.md5.empty() + match.crc.empty() + match.name.empty() != 2)
                throw Error(w + ": one of md5, crc or name");
            manifest.games.push_back(match);
        });
        m.list("requires", [&](int i, const std::string& w) {
            // (a package's folder, or {folder, version = N})
            if (lua_type(L, i) != LUA_TTABLE)
            {
                manifest.required.push_back(textAt(L, i, w));
                return;
            }
            Table r = tableAt(L, i, w);
            lua_rawgeti(L, i, 1);
            const std::string folder = textAt(L, -1, w + "[1]");
            lua_pop(L, 1);
            double needed = 1;
            if (!r.number("version", needed) || needed < 1 || needed != std::floor(needed) || needed > 1000000)
                throw Error(w + ".version: the version it needs at least (a whole number, 1 or more)");
            manifest.required.push_back(folder);
            manifest.requiredVersion[folder] = static_cast<int>(needed);
        });
        std::set<std::string> ids;
        m.list("features", [&](int i, const std::string& w) {
            Table f = tableAt(L, i, w);
            FeatureInfo feature;
            feature.id = f.text("id", true);
            checkId(feature.id, w, ids);
            feature.name = f.text("name", false, feature.id);
            feature.description = f.text("description");
            feature.on = f.flag("on", false);
            f.list("children", [&](int j, const std::string& cw) { feature.children.push_back(textAt(L, j, cw)); });
            f.list("settings", [&](int j, const std::string& sw) { feature.settings.push_back(readSetting(L, j, sw, ids)); });
            manifest.features.push_back(feature);
        });
        m.list("settings", [&](int i, const std::string& w) { manifest.settings.push_back(readSetting(L, i, w, ids)); });
        std::map<std::string, FeatureInfo*> features;
        for (auto& f : manifest.features)
            features.emplace(f.id, &f);
        for (const auto& f : manifest.features)
            for (const auto& id : f.children)
            {
                if (!features.count(id) || !features.at(id)->parent.empty())
                    throw Error("manifest.features: unknown or repeated child " + id);
                features.at(id)->parent = f.id;
            }
        for (const auto& f : manifest.features)
        {
            std::set<std::string> seen;
            for (auto p = &f; !p->parent.empty(); p = features.at(p->parent))
                if (!seen.insert(p->id).second)
                    throw Error("manifest.features: circular dependency at " + p->id);
        }
        manifest.server = m.text("server");
        if (!manifest.server.empty())
        {
            const std::map<std::string, SettingInfo> settings = SettingsOf(manifest);
            auto server = settings.find(manifest.server);
            if (server == settings.end() || server->second.type != "text")
                throw Error("manifest.server: " + manifest.server + " isn't one of its text settings");
        }
        m.names("servers", [&](const std::string& name, const std::string& id, const std::string& w) {
            if (!ValidServerName(name))
                throw Error(w + ": a server's name is letters, digits and _ (up to 32)");
            const std::map<std::string, SettingInfo> settings = SettingsOf(manifest);
            std::string feature, field = id;
            if (SplitId(id, feature, field) &&
                std::none_of(manifest.features.begin(), manifest.features.end(),
                             [&](const FeatureInfo& f) { return f.id == feature; }))
                throw Error(w + ": unknown feature " + feature);
            auto server = settings.find(field);
            if (server == settings.end() || server->second.type != "text")
                throw Error(w + ": " + field + " isn't one of its text settings");
            if (server->second.sensitive)
                throw Error(w + ": a sensitive setting cannot be a server address");
            manifest.servers[name] = id;
        });
        // the sections: every feature and package setting in one of them
        std::set<std::string> unplaced;
        for (const FeatureInfo& f : manifest.features)
            if (f.parent.empty())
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

static void rawDefaults(const Manifest& manifest, Game& game)
{
    game.features.clear();
    game.featuresOff.clear();
    game.config.clear();
    for (const FeatureInfo& f : manifest.features)
    {
        Setting on;
        on.on = f.on;
        game.config[f.id] = on;
        addDefaults(f.settings, game);
    }
    addDefaults(manifest.settings, game);
}

static void applyFeatures(const Manifest& manifest, std::map<std::string, Setting>& config, Game& game,
                          const std::string& prefix)
{
    // Resolve switches only after applying user and host settings. Preserve the manifest's hook order.
    std::map<std::string, const FeatureInfo*> features;
    for (const auto& f : manifest.features)
        features.emplace(f.id, &f);
    for (const auto& f : manifest.features)
    {
        auto& enabled = config.at(f.id).on;
        for (auto p = &f; enabled && !p->parent.empty(); p = features.at(p->parent))
            enabled = config.at(p->parent).on;
        if (enabled)
            game.features.push_back(prefix + f.id);
        else
            game.featuresOff.insert(prefix + f.id);
    }
}

void DefaultConfig(const Manifest& manifest, Game& game)
{
    rawDefaults(manifest, game);
    applyFeatures(manifest, game.config, game, "");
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
// (the first API whose packages are bytes of this kind, with several packages)
constexpr int PACKAGE_API = 3;

std::vector<uint8_t> WritePackage(const Package& package)
{
    std::vector<uint8_t> out;
    Serializer::PutBytes(out, PACKAGE_MAGIC);
    Serializer::PutU32(out, static_cast<uint32_t>(std::max(package.api, PACKAGE_API)));
    Serializer::PutLength(out, package.manifests.size());
    for (const PackageManifest& m : package.manifests)
    {
        Serializer::PutBytes(out, m.folder);
        Serializer::PutBytes(out, m.manifest);
    }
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
    bool ok = in.Length(n) && n <= static_cast<uint64_t>(in.end - in.at);
    for (uint64_t i = 0; ok && i < n; ++i)
    {
        PackageManifest m;
        ok = in.Bytes(m.folder) && in.Bytes(m.manifest) && !m.folder.empty() &&
             std::none_of(package.manifests.begin(), package.manifests.end(),
                          [&](const PackageManifest& other) { return other.folder == m.folder; });
        package.manifests.push_back(std::move(m));
    }
    ok = ok && getFiles(in, package.modules) && getFiles(in, package.assets) && getFiles(in, package.packages) &&
         in.Length(n) && n <= static_cast<uint64_t>(in.end - in.at);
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

std::string QualifiedId(const std::string& folder, const std::string& id)
{
    return folder + "/" + id;
}

bool SplitId(const std::string& qualified, std::string& folder, std::string& id)
{
    size_t slash = qualified.find('/');
    if (slash == std::string::npos || slash == 0)
        return false;
    folder = qualified.substr(0, slash);
    id = qualified.substr(slash + 1);
    return true;
}

namespace
{
void qualifySettings(const std::string& folder, std::vector<SettingInfo>& settings, int& groups)
{
    for (SettingInfo& s : settings)
    {
        // (a group without an id gets one, to be placed in a section)
        if (s.type == "group" && s.id.empty())
            s.id = "#group" + std::to_string(++groups);
        s.id = QualifiedId(folder, s.id);
        if (!s.labelsBy.empty()) s.labelsBy = QualifiedId(folder, s.labelsBy);
        if (!s.showIf.empty()) s.showIf = QualifiedId(folder, s.showIf);
        qualifySettings(folder, s.settings, groups);
    }
}
} // namespace

Manifest MergeManifests(const std::vector<std::pair<std::string, Manifest>>& packages)
{
    Manifest merged;
    // (sections when more than one package has something to show, or one has its own)
    int shown = 0;
    bool anySections = false;
    for (const auto& [folder, m] : packages)
    {
        shown += (!m.features.empty() || !m.settings.empty()) ? 1 : 0;
        anySections = anySections || !m.sections.empty();
    }
    const bool sections = shown > 1 || anySections;
    for (const auto& [folder, original] : packages)
    {
        Manifest m = original;
        int groups = 0;
        for (FeatureInfo& f : m.features)
        {
            f.id = QualifiedId(folder, f.id);
            if (!f.parent.empty())
                f.parent = QualifiedId(folder, f.parent);
            for (auto& child : f.children)
                child = QualifiedId(folder, child);
            qualifySettings(folder, f.settings, groups);
        }
        qualifySettings(folder, m.settings, groups);
        if (!m.features.empty() || !m.settings.empty())
        {
            merged.name += (merged.name.empty() ? "" : " + ") + m.name;
            merged.packageNames[folder] = m.name;
        }
        merged.api = std::max(merged.api, m.api);
        merged.games.insert(merged.games.end(), m.games.begin(), m.games.end());
        for (const std::string& r : m.required)
            if (std::find(merged.required.begin(), merged.required.end(), r) == merged.required.end())
                merged.required.push_back(r);
        if (merged.server.empty() && !m.server.empty())
            merged.server = QualifiedId(folder, m.server);
        for (const auto& [name, id] : m.servers)
            merged.servers.emplace(name, QualifiedId(folder, id));
        if (sections)
        {
            std::vector<SectionInfo> own = m.sections;
            for (SectionInfo& s : own)
                for (std::string& item : s.items)
                    item = QualifiedId(folder, item);
            if (own.empty() && (!m.features.empty() || !m.settings.empty()))
            {
                SectionInfo s;
                s.name = m.name;
                for (const FeatureInfo& f : m.features)
                    if (f.parent.empty())
                        s.items.push_back(f.id);
                for (const SettingInfo& setting : m.settings)
                    s.items.push_back(setting.id);
                own.push_back(s);
            }
            for (const SectionInfo& s : own)
            {
                auto same = std::find_if(merged.sections.begin(), merged.sections.end(),
                                         [&](const SectionInfo& other) { return other.name == s.name; });
                if (same == merged.sections.end())
                {
                    merged.sections.push_back(s);
                    continue;
                }
                if (same->description.empty())
                    same->description = s.description;
                same->items.insert(same->items.end(), s.items.begin(), s.items.end());
            }
        }
        merged.features.insert(merged.features.end(), m.features.begin(), m.features.end());
        merged.settings.insert(merged.settings.end(), m.settings.begin(), m.settings.end());
    }
    return merged;
}

bool ManifestOfPackage(const Package& package, Manifest& merged, std::string& error)
{
    std::vector<std::pair<std::string, Manifest>> manifests;
    for (const PackageManifest& p : package.manifests)
    {
        Manifest m;
        if (!ReadManifest(p.manifest, m, error))
        {
            error = p.folder + "'s manifest: " + error;
            return false;
        }
        manifests.emplace_back(p.folder, std::move(m));
    }
    merged = MergeManifests(manifests);
    return true;
}

bool GameOfPackage(const Package& package, const std::map<std::string, Setting>& local, Game& game, std::string& error,
                   std::vector<std::string>* warnings)
{
    game.features.clear();
    game.featuresOff.clear();
    game.config.clear();
    game.packageConfig.clear();
    game.package.clear();
    game.server.clear();
    game.servers.clear();
    std::string serverPackage;
    std::map<std::string, std::string> serverPackages; // (each named server's package)
    for (const PackageManifest& p : package.manifests)
    {
        Manifest manifest;
        if (!ReadManifest(p.manifest, manifest, error))
        {
            error = p.folder + "'s manifest: " + error;
            return false;
        }
        // (its own settings: the defaults, the package's over them, then this computer's own over those)
        Game own;
        rawDefaults(manifest, own);
        const std::map<std::string, SettingInfo> infos = SettingsOf(manifest);
        for (const auto& [qualified, setting] : package.settings)
        {
            std::string folder, id;
            if (!SplitId(qualified, folder, id) || folder != p.folder)
                continue;
            auto info = infos.find(id);
            if (info != infos.end())
                own.config[id] = CheckedSetting(info->second, setting);
        }
        for (const auto& [qualified, setting] : local)
        {
            std::string folder, id;
            if (!SplitId(qualified, folder, id) || folder != p.folder)
                continue;
            auto info = infos.find(id);
            if (info != infos.end() && !info->second.host)
                own.config[id] = CheckedSetting(info->second, setting);
        }
        applyFeatures(manifest, own.config, game, p.folder + ".");
        if (!manifest.features.empty() || !manifest.settings.empty())
            game.package += (game.package.empty() ? "" : " + ") + manifest.name;
        // the server: a feature's address only while the feature is on, and one package's only
        std::function<bool(const std::vector<SettingInfo>&, const std::string&)> hasServer =
            [&](const std::vector<SettingInfo>& settings, const std::string& id) {
                return std::any_of(settings.begin(), settings.end(), [&](const SettingInfo& s) {
                    return s.id == id || hasServer(s.settings, id);
                });
            };
        auto serverOn = [&](const std::string& id) {
            return std::none_of(manifest.features.begin(), manifest.features.end(), [&](const FeatureInfo& f) {
                return !own.config[f.id].on && hasServer(f.settings, id);
            });
        };
        // (named servers: each package can have several, and a name is the game's: the first package's)
        for (const auto& [name, id] : manifest.servers)
        {
            auto taken = serverPackages.find(name);
            if (taken != serverPackages.end())
            {
                if (warnings != nullptr)
                    warnings->push_back(p.folder + " doesn't talk to its server " + name + ": " + taken->second +
                                        " has a server of that name");
                continue;
            }
            serverPackages[name] = p.folder;
            std::string feature, field = id;
            const bool routed = SplitId(id, feature, field);
            auto& url = game.servers[name];
            if (!serverOn(field) || (routed && !own.config.at(feature).on))
                continue;
            url = own.config.at(field).text;
            if (!routed)
                continue;
            while (!url.empty() && url.back() == '/')
                url.pop_back();
            if (url.empty())
                continue;
            if (url.find("://") == std::string::npos)
                url = "ws://" + url;
            if (url.rfind("http://", 0) == 0 || url.rfind("https://", 0) == 0)
                url.replace(0, 4, "ws");
            url += "/" + name;
        }
        if (!manifest.server.empty() && serverOn(manifest.server))
        {
            if (serverPackage.empty())
            {
                serverPackage = p.folder;
                game.server = own.config[manifest.server].text;
            }
            else if (warnings != nullptr)
            {
                warnings->push_back(p.folder + " doesn't talk to its server: " + serverPackage + " talks to one, and " +
                                    "only one package of a game can");
            }
        }
        game.packageConfig[p.folder] = std::move(own.config);
    }
    game.modules = package.modules;
    game.assets  = package.assets;
    game.packages = package.packages;
    return true;
}
} // namespace GameMods
