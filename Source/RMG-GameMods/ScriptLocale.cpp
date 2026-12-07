/*
 * RMG-GameMods - the "C" locale while Lua runs (see ScriptLocale.hpp)
 */
#include "ScriptLocale.hpp"

#include <clocale>
#ifndef _WIN32
#include <locale.h>
#endif

namespace GameMods
{
#ifdef _WIN32
// Windows starts in "C", and Qt leaves it so: only when something changed it (its decimal point isn't ".") does the
// thread get a locale of its own, "C", until the scope ends
ScriptLocale::ScriptLocale()
{
    if (std::localeconv()->decimal_point[0] == '.')
        return;
    m_Mode = _configthreadlocale(_ENABLE_PER_THREAD_LOCALE);
    if (m_Mode == _ENABLE_PER_THREAD_LOCALE)
    {
        const char* current = std::setlocale(LC_ALL, nullptr);
        m_Saved = current != nullptr ? current : "C";
    }
    std::setlocale(LC_ALL, "C");
}

ScriptLocale::~ScriptLocale()
{
    if (m_Mode == 0)
        return;
    if (m_Mode == _ENABLE_PER_THREAD_LOCALE)
        std::setlocale(LC_ALL, m_Saved.c_str());
    else
        _configthreadlocale(m_Mode); // (back to the process's locale)
}
#else
// POSIX: a "C" locale made once, used on this thread (uselocale is per thread and cheap)
static locale_t cLocale()
{
    static locale_t locale = newlocale(LC_ALL_MASK, "C", static_cast<locale_t>(0));
    return locale;
}

ScriptLocale::ScriptLocale()
{
    locale_t c = cLocale();
    if (c != static_cast<locale_t>(0))
        m_Previous = uselocale(c);
}

ScriptLocale::~ScriptLocale()
{
    if (m_Previous != nullptr)
        uselocale(static_cast<locale_t>(m_Previous));
}
#endif
} // namespace GameMods
