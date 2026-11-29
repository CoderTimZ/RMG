/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 *  Copyright (C) 2020-2026 Rosalie Wanders <rosalie@mailbox.org>
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License version 3.
 *  You should have received a copy of the GNU General Public License
 *  along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#include "LuaScriptsDialog.hpp"

#include <QDialogButtonBox>
#include <QFontDatabase>
#include <QHeaderView>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QFileDialog>
#include <QFileInfo>
#include <QPointer>
#include <QLabel>
#include <QDir>

#include <algorithm>

#include <RMG-Core/Settings.hpp>
#include <RMG-Core/Lua.hpp>

using namespace UserInterface::Dialog;

//
// Local Defines
//

#define ID_ROLE       (Qt::UserRole)
#define STATE_ROLE    (Qt::UserRole + 1)
#define FILE_ROLE     (Qt::UserRole + 2)
#define RECENT_SCRIPTS_MAX 10

//
// Local Functions
//

static QString state_text(CoreLuaScriptState state, QString message)
{
    switch (state)
    {
    default:
    case CoreLuaScriptState::Waiting:
        return message == "netplay" ? "Off during netplay" : "Starts with the next game";
    case CoreLuaScriptState::Running:
        return "Running";
    case CoreLuaScriptState::Stopped:
        return "Stopped";
    case CoreLuaScriptState::Error:
        return "Stopped with an error";
    }
}

//
// Exported Functions
//

LuaScriptsDialog::LuaScriptsDialog(QWidget* parent) : QDialog(parent)
{
    this->setWindowTitle("Lua Scripts");
    this->setWindowFlags(this->windowFlags() & ~Qt::WindowContextHelpButtonHint);
    this->resize(640, 440);

    this->scriptList = new QTreeWidget(this);
    this->scriptList->setColumnCount(2);
    this->scriptList->setHeaderLabels({"Script", "Status"});
    this->scriptList->setRootIsDecorated(false);
    this->scriptList->setUniformRowHeights(true);
    this->scriptList->header()->setStretchLastSection(false);
    this->scriptList->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    this->scriptList->header()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    this->scriptList->setMaximumHeight(150);

    this->openButton = new QToolButton(this);
    this->openButton->setText("Open...");
    this->openButton->setToolTip("Opens a Lua script, which starts with the game");
    this->openButton->setPopupMode(QToolButton::MenuButtonPopup);
    this->openButton->setToolButtonStyle(Qt::ToolButtonTextOnly);
    this->recentMenu = new QMenu(this);
    this->openButton->setMenu(this->recentMenu);
    this->startButton  = new QPushButton("Start", this);
    this->stopButton   = new QPushButton("Stop", this);
    this->removeButton = new QPushButton("Remove", this);

    QHBoxLayout* scriptButtons = new QHBoxLayout();
    scriptButtons->addWidget(this->openButton);
    scriptButtons->addWidget(this->startButton);
    scriptButtons->addWidget(this->stopButton);
    scriptButtons->addWidget(this->removeButton);
    scriptButtons->addStretch();

    this->outputText = new QPlainTextEdit(this);
    this->outputText->setReadOnly(true);
    this->outputText->setMaximumBlockCount(5000);
    this->outputText->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));

    QDialogButtonBox* buttonBox = new QDialogButtonBox(QDialogButtonBox::Close, this);
    QPushButton* clearButton = buttonBox->addButton("Clear Output", QDialogButtonBox::ResetRole);
    connect(clearButton, &QPushButton::clicked, this->outputText, &QPlainTextEdit::clear);
    connect(buttonBox, &QDialogButtonBox::rejected, this, &QDialog::hide);

    QVBoxLayout* layout = new QVBoxLayout(this);
    layout->addWidget(this->scriptList);
    layout->addLayout(scriptButtons);
    layout->addWidget(new QLabel("Output:", this));
    layout->addWidget(this->outputText, 1);
    layout->addWidget(buttonBox);

    connect(this->openButton, &QToolButton::clicked, this, &LuaScriptsDialog::on_OpenButton_clicked);
    connect(this->startButton, &QPushButton::clicked, this, &LuaScriptsDialog::on_StartButton_clicked);
    connect(this->stopButton, &QPushButton::clicked, this, &LuaScriptsDialog::on_StopButton_clicked);
    connect(this->removeButton, &QPushButton::clicked, this, &LuaScriptsDialog::on_RemoveButton_clicked);
    connect(this->scriptList, &QTreeWidget::itemDoubleClicked, this, &LuaScriptsDialog::on_ScriptList_itemDoubleClicked);
    connect(this->scriptList, &QTreeWidget::itemSelectionChanged, this, &LuaScriptsDialog::updateButtons);

    // the core calls these on the emulation thread (and on this one): they're
    // always queued, so they reach the window after the call that caused them
    QPointer<LuaScriptsDialog> dialog(this);
    CoreLuaSetCallbacks(
        [dialog](int id, std::string text)
        {
            if (dialog != nullptr)
            {
                QMetaObject::invokeMethod(dialog, "on_Core_Output", Qt::QueuedConnection,
                                          Q_ARG(int, id), Q_ARG(QString, QString::fromStdString(text)));
            }
        },
        [dialog](int id, CoreLuaScriptState state, std::string message)
        {
            if (dialog != nullptr)
            {
                QMetaObject::invokeMethod(dialog, "on_Core_State", Qt::QueuedConnection,
                                          Q_ARG(int, id), Q_ARG(int, static_cast<int>(state)),
                                          Q_ARG(QString, QString::fromStdString(message)));
            }
        },
        [dialog](std::string message)
        {
            if (dialog != nullptr)
            {
                QMetaObject::invokeMethod(dialog, "ShowMessage", Qt::QueuedConnection,
                                          Q_ARG(QString, QString::fromStdString(message)));
            }
        });

    this->updateRecentMenu();
    this->updateButtons();
}

void LuaScriptsDialog::AddScript(QString file)
{
    file = QDir::cleanPath(QFileInfo(file).absoluteFilePath());
    this->addRecentScript(file);

    QTreeWidgetItem* item = this->findItem(file);
    if (item != nullptr)
    {
        if (!this->isRunning(item))
        {
            CoreLuaStartScript(item->data(0, ID_ROLE).toInt());
        }
        return;
    }

    int id = CoreLuaAddScript(file.toStdU16String(), true);

    item = new QTreeWidgetItem(this->scriptList);
    item->setText(0, QFileInfo(file).fileName());
    item->setToolTip(0, QDir::toNativeSeparators(file));
    item->setData(0, ID_ROLE, id);
    item->setData(0, FILE_ROLE, file);
    item->setData(0, STATE_ROLE, static_cast<int>(CoreLuaScriptState::Waiting));
    item->setText(1, state_text(CoreLuaScriptState::Waiting, this->netplay ? "netplay" : ""));
    this->scriptList->setCurrentItem(item);
    this->updateButtons();
}

void LuaScriptsDialog::SetNetplay(bool netplay)
{
    if (this->netplay == netplay)
    {
        return;
    }
    this->netplay = netplay;
    this->warnedNetplay = false;
    this->updateButtons();
}

QTreeWidgetItem* LuaScriptsDialog::findItem(int id)
{
    for (int i = 0; i < this->scriptList->topLevelItemCount(); i++)
    {
        QTreeWidgetItem* item = this->scriptList->topLevelItem(i);
        if (item->data(0, ID_ROLE).toInt() == id)
        {
            return item;
        }
    }
    return nullptr;
}

QTreeWidgetItem* LuaScriptsDialog::findItem(QString file)
{
    for (int i = 0; i < this->scriptList->topLevelItemCount(); i++)
    {
        QTreeWidgetItem* item = this->scriptList->topLevelItem(i);
        if (QString::compare(item->data(0, FILE_ROLE).toString(), file,
#ifdef _WIN32
                             Qt::CaseInsensitive
#else
                             Qt::CaseSensitive
#endif // _WIN32
                             ) == 0)
        {
            return item;
        }
    }
    return nullptr;
}

int LuaScriptsDialog::selectedId(void)
{
    QTreeWidgetItem* item = this->scriptList->currentItem();
    return item == nullptr ? -1 : item->data(0, ID_ROLE).toInt();
}

bool LuaScriptsDialog::isRunning(QTreeWidgetItem* item)
{
    CoreLuaScriptState state = static_cast<CoreLuaScriptState>(item->data(0, STATE_ROLE).toInt());
    return state == CoreLuaScriptState::Running || state == CoreLuaScriptState::Waiting;
}

void LuaScriptsDialog::addRecentScript(QString file)
{
    std::vector<std::string> recent = CoreSettingsGetStringListValue(SettingsID::GUI_LuaRecentScripts);
    std::string path = file.toStdString();

    recent.erase(std::remove(recent.begin(), recent.end(), path), recent.end());
    recent.insert(recent.begin(), path);
    if (recent.size() > RECENT_SCRIPTS_MAX)
    {
        recent.resize(RECENT_SCRIPTS_MAX);
    }

    CoreSettingsSetValue(SettingsID::GUI_LuaRecentScripts, recent);
    CoreSettingsSave();
    this->updateRecentMenu();
}

void LuaScriptsDialog::updateRecentMenu(void)
{
    this->recentMenu->clear();

    std::vector<std::string> recent = CoreSettingsGetStringListValue(SettingsID::GUI_LuaRecentScripts);
    for (const std::string& path : recent)
    {
        QString file = QString::fromStdString(path);
        QAction* action = this->recentMenu->addAction(QDir::toNativeSeparators(file));
        connect(action, &QAction::triggered, this, [this, file]()
        {
            this->AddScript(file);
        });
    }

    if (recent.empty())
    {
        this->recentMenu->addAction("No recent scripts")->setEnabled(false);
    }
    else
    {
        this->recentMenu->addSeparator();
        connect(this->recentMenu->addAction("Clear Recent Scripts"), &QAction::triggered, this, [this]()
        {
            CoreSettingsSetValue(SettingsID::GUI_LuaRecentScripts, std::vector<std::string>());
            CoreSettingsSave();
            this->updateRecentMenu();
        });
    }
}

void LuaScriptsDialog::updateButtons(void)
{
    QTreeWidgetItem* item = this->scriptList->currentItem();
    bool running = item != nullptr && this->isRunning(item);

    this->openButton->setEnabled(!this->netplay);
    this->startButton->setEnabled(item != nullptr && !this->netplay);
    this->startButton->setText(running ? "Restart" : "Start");
    this->stopButton->setEnabled(item != nullptr && running);
    this->removeButton->setEnabled(item != nullptr);
}

void LuaScriptsDialog::on_OpenButton_clicked(void)
{
    QString file = QFileDialog::getOpenFileName(this, "Open Lua Script", "", "Lua scripts (*.lua);;All files (*)");
    if (!file.isEmpty())
    {
        this->AddScript(file);
    }
}

void LuaScriptsDialog::on_StartButton_clicked(void)
{
    int id = this->selectedId();
    if (id != -1)
    {
        CoreLuaStartScript(id);
    }
}

void LuaScriptsDialog::on_StopButton_clicked(void)
{
    int id = this->selectedId();
    if (id != -1)
    {
        CoreLuaStopScript(id);
    }
}

void LuaScriptsDialog::on_RemoveButton_clicked(void)
{
    QTreeWidgetItem* item = this->scriptList->currentItem();
    if (item == nullptr)
    {
        return;
    }
    CoreLuaRemoveScript(item->data(0, ID_ROLE).toInt());
    delete item;
    this->updateButtons();
}

void LuaScriptsDialog::on_ScriptList_itemDoubleClicked(QTreeWidgetItem* item, int column)
{
    int id = item->data(0, ID_ROLE).toInt();
    if (this->isRunning(item))
    {
        CoreLuaStopScript(id);
    }
    else if (!this->netplay)
    {
        CoreLuaStartScript(id);
    }
}

void LuaScriptsDialog::on_Core_Output(int id, QString text)
{
    // console.clear()
    if (text == "\f")
    {
        this->outputText->clear();
        return;
    }

    QTreeWidgetItem* item = this->findItem(id);
    QString name = item != nullptr ? item->text(0) : "?";
    this->outputText->appendPlainText("[" + name + "] " + text);
}

void LuaScriptsDialog::on_Core_State(int id, int state, QString message)
{
    QTreeWidgetItem* item = this->findItem(id);
    if (item == nullptr)
    {
        return;
    }

    CoreLuaScriptState scriptState = static_cast<CoreLuaScriptState>(state);
    item->setData(0, STATE_ROLE, state);
    item->setText(1, state_text(scriptState, message));
    this->updateButtons();

    if (scriptState == CoreLuaScriptState::Error)
    {
        emit this->ScriptFailed(item->text(0));
    }
    else if (scriptState == CoreLuaScriptState::Waiting && message == "netplay" && !this->warnedNetplay)
    {
        this->warnedNetplay = true;
        emit this->ScriptsOffForNetplay();
    }
}
