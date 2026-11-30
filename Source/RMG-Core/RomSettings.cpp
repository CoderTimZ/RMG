/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 *  Copyright (C) 2020-2026 Rosalie Wanders <rosalie@mailbox.org>
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License version 3.
 *  You should have received a copy of the GNU General Public License
 *  along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#define CORE_INTERNAL
#include "ConvertStringEncoding.hpp"
#include "RomSettings.hpp"
#include "Settings.hpp"
#include "Library.hpp"
#include "Error.hpp"
#include "Rom.hpp"

#include "m64p/Api.hpp"

#include <cstring>
#include <format>

//
// Local Variables
//

static CoreRomSettings l_DefaultRomSettings;
static bool            l_HasDefaultRomSettings = false;

//
// Exported Functions
//

CORE_EXPORT bool CoreGetCurrentRomSettings(CoreRomSettings& settings)
{
    std::string       error;
    m64p_error        ret;
    m64p_rom_settings m64p_settings;
    m64p_rom_header   m64p_header;

    if (!m64p::Core.IsHooked())
    {
        return false;
    }

    ret = m64p::Core.DoCommand(M64CMD_ROM_GET_SETTINGS, sizeof(m64p_rom_settings), &m64p_settings);
    if (ret != M64ERR_SUCCESS)
    {
        error = "CoreGetCurrentRomSettings m64p::Core.DoCommand(M64CMD_ROM_GET_SETTINGS) Failed: ";
        error += m64p::Core.ErrorMessage(ret);
        CoreSetError(error);
        return false;
    }

    ret = m64p::Core.DoCommand(M64CMD_ROM_GET_HEADER, sizeof(m64p_header), &m64p_header);
    if (ret != M64ERR_SUCCESS)
    {
        error = "CoreGetCurrentRomSettings m64p::Core.DoCommand(M64CMD_ROM_GET_HEADER) Failed: ";
        error += m64p::Core.ErrorMessage(ret);
        CoreSetError(error);
        return false;
    }

    settings.GoodName = CoreConvertStringEncoding(m64p_settings.goodname, CoreStringEncoding::Shift_JIS);
    // the core trims the name, but it's only NUL-terminated when it's shorter than 20 characters
    settings.InternalName = CoreConvertStringEncoding(std::string(reinterpret_cast<char*>(m64p_header.Name),
                                strnlen(reinterpret_cast<char*>(m64p_header.Name), sizeof(m64p_header.Name))),
                                CoreStringEncoding::Shift_JIS);
    settings.MD5 = std::string(m64p_settings.MD5);
    settings.SaveType = m64p_settings.savetype;
    settings.DisableExtraMem = m64p_settings.disableextramem;
    settings.TransferPak = m64p_settings.transferpak;
    settings.CountPerOp = m64p_settings.countperop;
    settings.SiDMADuration = m64p_settings.sidmaduration;
    return true;
}

CORE_EXPORT bool CoreStoreCurrentDefaultRomSettings(void)
{
    CoreRomSettings settings;

    if (!CoreGetCurrentRomSettings(settings))
    {
        return false;
    }

    l_DefaultRomSettings = settings;
    l_HasDefaultRomSettings = true;
    return true;
}

CORE_EXPORT bool CoreClearCurrentDefaultRomSettings(void)
{
    l_HasDefaultRomSettings = false;
    return true;
}

CORE_EXPORT bool CoreGetCurrentDefaultRomSettings(CoreRomSettings& settings)
{
    std::string error;

    if (!l_HasDefaultRomSettings)
    {
        error = "CoreGetCurrentDefaultRomSettings Failed: ";
        error += "cannot retreive default ROM settings when no defaults have been stored!";
        CoreSetError(error);
        return false;
    }

    settings = l_DefaultRomSettings;
    return true;
}

CORE_EXPORT bool CoreApplyRomSettings(CoreRomSettings settings)
{
    std::string       error;
    m64p_error        ret;
    m64p_rom_settings m64p_settings;

    if (!m64p::Core.IsHooked())
    {
        return false;
    }

    if (!CoreHasRomOpen())
    {
        error = "CoreApplyRomSettings Failed: ";
        error += "cannot apply rom settings when no ROM has been opened!";
        CoreSetError(error);
        return false;
    }

    // retrieve ROM settings
    ret = m64p::Core.DoCommand(M64CMD_ROM_GET_SETTINGS, sizeof(m64p_rom_settings), &m64p_settings);
    if (ret != M64ERR_SUCCESS)
    {
        CoreCloseRom();
        error = "CoreApplyRomSettings m64p::Core.DoCommand(M64CMD_ROM_GET_SETTINGS) Failed: ";
        error += m64p::Core.ErrorMessage(ret);
        CoreSetError(error);
        return false;
    }

    // overide a few settings
    m64p_settings.savetype = settings.SaveType;
    m64p_settings.disableextramem = settings.DisableExtraMem;
    m64p_settings.transferpak = settings.TransferPak;
    m64p_settings.countperop = settings.CountPerOp;
    m64p_settings.sidmaduration = settings.SiDMADuration;

    // apply ROM settings
    ret = m64p::Core.DoCommand(M64CMD_ROM_SET_SETTINGS, sizeof(m64p_rom_settings), &m64p_settings);
    if (ret != M64ERR_SUCCESS)
    {
        CoreCloseRom();
        error = "CoreApplyRomSettings m64p::Core.DoCommand(M64CMD_ROM_SET_SETTINGS) Failed: ";
        error += m64p::Core.ErrorMessage(ret);
        CoreSetError(error);
    }

    return ret == M64ERR_SUCCESS;
}

CORE_EXPORT bool CoreApplyRomSettingsOverlay(void)
{
    CoreRomSettings settings;

    if (!CoreGetCurrentDefaultRomSettings(settings))
    {
        return false;
    }

    std::string section = CoreGetRomSettingsSection(settings);

    // don't do anything when we don't override the settings
    // (which is also the case when the section doesn't exist)
    if (!CoreSettingsGetBoolValue(SettingsID::Game_OverrideSettings, section))
    {
        return false;
    }

    settings.SaveType = CoreSettingsGetIntValue(SettingsID::Game_SaveType, section);
    settings.DisableExtraMem = CoreSettingsGetBoolValue(SettingsID::Game_DisableExtraMem, section);
    settings.TransferPak = CoreSettingsGetBoolValue(SettingsID::Game_TransferPak, section);
    settings.CountPerOp = CoreSettingsGetIntValue(SettingsID::Game_CountPerOp, section);
    settings.SiDMADuration = CoreSettingsGetIntValue(SettingsID::Game_SiDmaDuration, section);

    return CoreApplyRomSettings(settings);
}

CORE_EXPORT bool CoreGetRomSharesVersions(const CoreRomSettings& settings)
{
    // the flag lives in the internal name's section, so every
    // ROM with that name (a hack, a randomizer seed) reads the same one
    return !settings.InternalName.empty() &&
            CoreSettingsGetBoolValue(SettingsID::Game_ShareVersions, settings.InternalName);
}

CORE_EXPORT std::string CoreGetRomSettingsSection(const CoreRomSettings& settings)
{
    if (CoreGetRomSharesVersions(settings))
    {
        return settings.InternalName;
    }

    // a ROM of its own: what its section doesn't set comes from the
    // internal name's section (and then from the global settings)
    CoreSettingsSetSectionFallback(settings.MD5, settings.InternalName);
    return settings.MD5;
}

CORE_EXPORT std::string CoreGetRomExecutionPluginSection(const CoreRomHeader& header, const CoreRomSettings& settings, int shareVersions)
{
    // an execution plugin hooks the code of the releases it was made for: ROMs that
    // share their versions share it per region, and a ROM of its own only gets one
    // chosen for it (its section's fallback doesn't apply to the execution plugin)
    const bool shares = shareVersions < 0 ? CoreGetRomSharesVersions(settings) :
                                            (shareVersions != 0 && !settings.InternalName.empty());
    if (shares)
    {
        return std::format("{}-{:02X}", settings.InternalName, header.CountryCode & 0xFF);
    }

    return settings.MD5;
}

CORE_EXPORT std::string CoreGetRomCropSettingsSection(const CoreRomHeader& header, const CoreRomSettings& settings)
{
    // the cartridge's game ID, which ROM hacks and revisions of a game keep (and
    // its last letter is the region, so the crop's units are the same for all)
    bool validGameID = header.GameID.size() == 4;
    for (const char c : header.GameID)
    {
        validGameID = validGameID && ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'));
    }
    // except "ED" in its middle: the placeholder homebrew and some hacks use
    // (with the save type in the header), which unrelated ROMs share
    validGameID = validGameID && header.GameID.substr(1, 2) != "ED";

    if (validGameID)
    {
        return "Rosalie's Mupen GUI Crop " + header.GameID;
    }

    // homebrew often has no game ID
    return CoreGetRomSettingsSection(settings);
}
