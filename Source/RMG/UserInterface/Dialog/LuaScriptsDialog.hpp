/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 *  Copyright (C) 2020-2026 Rosalie Wanders <rosalie@mailbox.org>
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License version 3.
 *  You should have received a copy of the GNU General Public License
 *  along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#ifndef LUASCRIPTSDIALOG_HPP
#define LUASCRIPTSDIALOG_HPP

#include <QPlainTextEdit>
#include <QPushButton>
#include <QToolButton>
#include <QTreeWidget>
#include <QDialog>
#include <QMenu>

namespace UserInterface
{
namespace Dialog
{
// the Lua scripts (RMG-Core/Lua.hpp): a non-modal window that never opens
// by itself, the scripts run in the background whether it's open or not
class LuaScriptsDialog : public QDialog
{
    Q_OBJECT

  public:
    LuaScriptsDialog(QWidget* parent = nullptr);

    // adds a script (or turns on the one with that file), which starts with the game
    void AddScript(QString file);

    // during the new netplay scripts don't run, and none can be started
    void SetNetplay(bool netplay);

  signals:
    // a script stopped with an error
    void ScriptFailed(QString name);
    // a netplay game started while scripts were on
    void ScriptsOffForNetplay(void);
    // gui.addmessage
    void ShowMessage(QString message);

  private:
    QTreeWidget* scriptList    = nullptr;
    QToolButton* openButton    = nullptr;
    QMenu* recentMenu          = nullptr;
    QPushButton* startButton   = nullptr;
    QPushButton* stopButton    = nullptr;
    QPushButton* removeButton  = nullptr;
    QPlainTextEdit* outputText = nullptr;

    bool netplay = false;
    bool warnedNetplay = false;

    QTreeWidgetItem* findItem(int id);
    QTreeWidgetItem* findItem(QString file);
    int selectedId(void);
    bool isRunning(QTreeWidgetItem* item);

    void addRecentScript(QString file);
    void updateRecentMenu(void);
    void updateButtons(void);

  private slots:
    void on_OpenButton_clicked(void);
    void on_StartButton_clicked(void);
    void on_StopButton_clicked(void);
    void on_RemoveButton_clicked(void);
    void on_ScriptList_itemDoubleClicked(QTreeWidgetItem* item, int column);

    void on_Core_Output(int id, QString text);
    void on_Core_State(int id, int state, QString message);
};
} // namespace Dialog
} // namespace UserInterface

#endif // LUASCRIPTSDIALOG_HPP
