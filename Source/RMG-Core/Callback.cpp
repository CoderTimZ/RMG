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
#include "Callback.hpp"
#include "Lua.hpp"
#include "Library.hpp"

#include <iostream>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>

//
// Local Structs
//

struct l_DebugCallbackMessage
{
    std::string Context;
    int         Level = 0;
    std::string Message;
};

//
// Local Variables
//

static bool l_SetupCallbacks = false;
static std::function<void(enum CoreDebugMessageType, std::string, std::string)> l_DebugCallbackFunc;
static std::function<void(enum CoreStateCallbackType, int)> l_StateCallbackFunc;
static bool l_PrintCallbacks = false;
static std::vector<l_DebugCallbackMessage> l_PendingCallbacks;


//
// Internal Functions
//

void CoreDebugCallback(void* context, int level, const char* message)
{
    std::string contextString(static_cast<char*>(context));
    std::string messageString(message);

    if (!l_SetupCallbacks)
    {
        l_PendingCallbacks.push_back({contextString, level, message});
        return;
    }

    if (l_PrintCallbacks)
    {
        // the local date and time to the millisecond, with the offset from UTC
        // (2026-11-28 14:03:07.412-08:00), to line the output up with a recording
        auto now = std::chrono::system_clock::now();
        std::time_t seconds = std::chrono::system_clock::to_time_t(now);
        int milliseconds = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000);
        std::tm local = *std::localtime(&seconds);
        // the local fields read as if they were UTC, minus the real time, is the offset
        std::tm asUtc = local;
#ifdef _WIN32
        long offset = static_cast<long>(_mkgmtime(&asUtc) - seconds) / 60;
#else
        long offset = static_cast<long>(timegm(&asUtc) - seconds) / 60;
#endif // _WIN32
        char time[40];
        std::snprintf(time, sizeof(time), "%04d-%02d-%02d %02d:%02d:%02d.%03d%c%02ld:%02ld ",
                      local.tm_year + 1900, local.tm_mon + 1, local.tm_mday, local.tm_hour, local.tm_min,
                      local.tm_sec, milliseconds, offset < 0 ? '-' : '+', std::labs(offset) / 60, std::labs(offset) % 60);
        std::cout << time << contextString << messageString << std::endl;
    }

    // convert string encoding accordingly
    if (messageString.starts_with("IS64:"))
    {
        messageString = CoreConvertStringEncoding(message, CoreStringEncoding::EUC_JP);
    }
    else if (contextString.starts_with("[CORE]"))
    {
        messageString = CoreConvertStringEncoding(message, CoreStringEncoding::Shift_JIS);
    }

    l_DebugCallbackFunc((CoreDebugMessageType)level, contextString, messageString);
}

void CoreStateCallback(void*, m64p_core_param param, int value)
{
    // the Lua scripts' event.onloadstate and onsavestate
    if ((param == M64CORE_STATE_LOADCOMPLETE || param == M64CORE_STATE_SAVECOMPLETE) && value != 0)
    {
        CoreLuaStateEvent(param == M64CORE_STATE_LOADCOMPLETE);
    }

    if (!l_SetupCallbacks)
    {
        return;
    }

    l_StateCallbackFunc((CoreStateCallbackType)param, value);
}

//
// Exported Functions
//

CORE_EXPORT bool CoreSetupCallbacks(std::function<void(enum CoreDebugMessageType, std::string, std::string)> debugCallbackFunc,
                        std::function<void(enum CoreStateCallbackType, int)> stateCallbackFunc)
{
    l_DebugCallbackFunc = debugCallbackFunc;
    l_StateCallbackFunc = stateCallbackFunc;
    l_SetupCallbacks = true;
    
    // send pending messages
    for (const auto& callback : l_PendingCallbacks)
    {
        CoreDebugCallback(const_cast<char*>(callback.Context.c_str()), callback.Level, callback.Message.c_str());
    }
    l_PendingCallbacks.clear();

    return true;
}

CORE_EXPORT void CoreSetPrintDebugCallback(bool enabled)
{
    l_PrintCallbacks = enabled;
}

CORE_EXPORT void CoreAddCallbackMessage(CoreDebugMessageType type, std::string message)
{
    CoreDebugCallback(const_cast<char*>("[GUI]   "), static_cast<int>(type), message.c_str());
}
