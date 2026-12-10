/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 *  Copyright (C) 2020-2026 Rosalie Wanders <rosalie@mailbox.org>
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License version 3.
 *  You should have received a copy of the GNU General Public License
 *  along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#ifndef GAMEMODSDIALOG_HPP
#define GAMEMODSDIALOG_HPP

#include <RMG-GameMods/Manifest.hpp>

#include <QDialog>
#include <QWidget>

#include <functional>
#include <map>
#include <string>
#include <vector>

class QFormLayout;
class QVBoxLayout;

namespace UserInterface
{
namespace Dialog
{
// A game's Game Mods (RMG-Core/GameMods.hpp): a line per feature with its switch, its settings indented under it,
// then the packages' own settings (or all of them on a tab per section of the manifest), all from the packages'
// manifest (merged); the help texts are tooltips. With several packages, each feature says which one it's from.
class GameModsDialog : public QDialog
{
    Q_OBJECT

  public:
    // hostReadOnly: in a netplay session as a guest, where the host's settings are the host's (shown, not changed)
    // and only each player's own can change. game: the game's name, for the title (not the packages': those are their
    // authors')
    GameModsDialog(QWidget* parent, const std::string& game, const GameMods::Manifest& manifest,
                   const std::map<std::string, GameMods::Setting>& values, bool hostReadOnly = false);

    // the settings as the dialog has them
    std::map<std::string, GameMods::Setting> GetValues(void);

  private:
    GameMods::Manifest manifest;
    bool hostReadOnly = false;
    // each setting's widget: (id, writes the value into the widget, reads it from the widget)
    struct Field
    {
        std::string id;
        std::function<void(const GameMods::Setting&)> set;
        std::function<GameMods::Setting(void)> get;
    };
    std::vector<Field> fields;
    std::map<std::string, GameMods::Setting> values;

    // (label: whether a feature of several packages' shows its package next to it, not only in its tooltip)
    void addFeature(QWidget* parent, QVBoxLayout* layout, const GameMods::FeatureInfo& feature, bool label);
    // the name of the package an id (qualified) is from, if the dialog shows more than one package (else empty)
    std::string packageOf(const std::string& id) const;
    void addSettings(QWidget* parent, QFormLayout* layout, const std::vector<GameMods::SettingInfo>& settings);
    void showValues(const std::map<std::string, GameMods::Setting>& values);
};
} // namespace Dialog
} // namespace UserInterface

#endif // GAMEMODSDIALOG_HPP
