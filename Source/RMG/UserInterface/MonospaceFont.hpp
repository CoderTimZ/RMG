/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 *  Copyright (C) 2020-2026 Rosalie Wanders <rosalie@mailbox.org>
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License version 3.
 *  You should have received a copy of the GNU General Public License
 *  along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#ifndef MONOSPACEFONT_HPP
#define MONOSPACEFONT_HPP

#include <QFont>

namespace UserInterface
{
// the font with a monospaced family, for hashes, CRCs and game IDs, so their
// characters line up; its size and weight stay those of the font given
inline QFont MonospaceFont(QFont font)
{
    font.setFamilies({"Cascadia Mono", "Consolas", "monospace"});
    font.setStyleHint(QFont::TypeWriter);
    return font;
}
} // namespace UserInterface

#endif // MONOSPACEFONT_HPP
