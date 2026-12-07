/*
 * RMG-GameMods - the "C" locale while Lua runs. Lua writes and reads numbers with the C library (tostring,
 * string.format, tonumber), which follow the process's locale: on Linux and macOS Qt sets it from the system, so a
 * German player's tostring(1.5) would be "1,5", and netplay players' scripts would make different text. Only the
 * scripts' thread is switched, and only while a script runs: the rest of RMG keeps the system's locale.
 */
#ifndef RMG_GAMEMODS_SCRIPTLOCALE_HPP
#define RMG_GAMEMODS_SCRIPTLOCALE_HPP

#include <string>

namespace GameMods
{
// The "C" locale on this thread while it lives (scopes can nest)
class ScriptLocale
{
  public:
    ScriptLocale();
    ~ScriptLocale();
    ScriptLocale(const ScriptLocale&) = delete;
    ScriptLocale& operator=(const ScriptLocale&) = delete;

  private:
    void* m_Previous = nullptr; // (POSIX: the thread's locale before)
    int m_Mode = 0;             // (Windows: the thread's locale mode before, or 0 if nothing changed)
    std::string m_Saved;        // (Windows: the thread's own locale before, if it had one)
};
} // namespace GameMods

#endif // RMG_GAMEMODS_SCRIPTLOCALE_HPP
