/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 *  Copyright (C) 2020-2026 Rosalie Wanders <rosalie@mailbox.org>
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License version 3.
 *  You should have received a copy of the GNU General Public License
 *  along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#include "GameModsDialog.hpp"

#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPushButton>
#include <QScrollArea>
#include <QSpinBox>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>

using namespace UserInterface::Dialog;

//
// Local Functions
//

static QString qstring(const std::string& text)
{
    return QString::fromStdString(text);
}

// the decimals a number setting shows: as many as its step has (3 without a step)
static int decimals_of(double step)
{
    if (step <= 0)
    {
        return 3;
    }
    int decimals = 0;
    while (decimals < 6 && std::fabs(step * std::pow(10.0, decimals) - std::round(step * std::pow(10.0, decimals))) > 1e-9)
    {
        decimals++;
    }
    return decimals;
}

// a help text as a tooltip (rich text, so it wraps)
static QString tooltip_of(const std::string& text)
{
    if (text.empty())
    {
        return QString();
    }
    return "<p>" + qstring(text).toHtmlEscaped().replace("\n", "<br>") + "</p>";
}

//
// Exported Functions
//

GameModsDialog::GameModsDialog(QWidget* parent, const GameMods::Manifest& manifest,
                               const std::map<std::string, GameMods::Setting>& values, bool hostReadOnly,
                               const std::string& newer, std::function<void(void)> checkForUpdates)
    : QDialog(parent), manifest(manifest), hostReadOnly(hostReadOnly), values(values)
{
    this->setWindowTitle("Game Mods: " + qstring(manifest.name));
    this->setWindowIcon(QIcon(":Resource/RMG.png"));
    this->resize(480, 560);

    QVBoxLayout* layout = new QVBoxLayout(this);
    if (hostReadOnly)
    {
        QLabel* note = new QLabel("Netplay: the host's settings (only yours can change)");
        note->setToolTip(tooltip_of("In this netplay session everyone plays with the host's Game Mods and settings; "
                                    "only the settings that are each player's own can change here."));
        layout->addWidget(note);
    }
    if (!newer.empty())
    {
        QLabel* note = new QLabel("<b>These Game Mods need a newer RMG, so they're off.</b> Update RMG to use them.");
        note->setWordWrap(true);
        note->setToolTip(tooltip_of(newer));
        layout->addWidget(note);
    }

    QScrollArea* scrollArea = new QScrollArea(this);
    scrollArea->setWidgetResizable(true);
    QWidget* content = new QWidget(scrollArea);
    QVBoxLayout* contentLayout = new QVBoxLayout(content);
    contentLayout->setSpacing(4);

    // a line per feature (its switch, its description as the tooltip), its settings indented under it
    for (const GameMods::FeatureInfo& feature : manifest.features)
    {
        QCheckBox* box = new QCheckBox(qstring(feature.name), content);
        box->setToolTip(tooltip_of(feature.description));
        contentLayout->addWidget(box);
        if (!feature.settings.empty())
        {
            QFormLayout* form = new QFormLayout();
            form->setContentsMargins(24, 0, 0, 4);
            form->setVerticalSpacing(2);
            contentLayout->addLayout(form);
            this->addSettings(content, form, feature.settings);
        }

        const std::string id = feature.id;
        if (hostReadOnly)
        {
            // (a switch that can't change still lets its own settings change)
            box->setEnabled(false);
            this->fields.push_back({id, [box](const GameMods::Setting& value) { box->setChecked(value.on); },
                                    [this, id]() { return this->values[id]; }});
        }
        else
        {
            this->fields.push_back({id, [box](const GameMods::Setting& value) { box->setChecked(value.on); },
                                    [box]() {
                                        GameMods::Setting value;
                                        value.on = box->isChecked();
                                        return value;
                                    }});
        }
    }

    // the package's own settings
    if (!manifest.settings.empty())
    {
        QGroupBox* box = new QGroupBox("Settings", content);
        QFormLayout* form = new QFormLayout(box);
        form->setVerticalSpacing(2);
        this->addSettings(box, form, manifest.settings);
        contentLayout->addWidget(box);
    }
    contentLayout->addStretch(1);
    scrollArea->setWidget(content);
    layout->addWidget(scrollArea);

    QDialogButtonBox* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel |
                                                     QDialogButtonBox::RestoreDefaults, this);
    buttons->button(QDialogButtonBox::Ok)->setToolTip("Changes apply from the next game on.");
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    connect(buttons->button(QDialogButtonBox::RestoreDefaults), &QPushButton::clicked, this, [this]() {
        std::map<std::string, GameMods::Setting> defaults = this->GetValues();
        for (const auto& [id, info] : GameMods::SettingsOf(this->manifest))
        {
            if (!this->hostReadOnly || !info.host)
            {
                defaults[id] = info.value;
            }
        }
        this->showValues(defaults);
    });
    if (checkForUpdates)
    {
        QPushButton* check = buttons->addButton("Check for updates", QDialogButtonBox::ActionRole);
        check->setToolTip("Checks for a new release of the Game Mods (and asks before installing it).");
        connect(check, &QPushButton::clicked, this, [checkForUpdates]() { checkForUpdates(); });
    }
    layout->addWidget(buttons);

    this->showValues(values);
}

std::map<std::string, GameMods::Setting> GameModsDialog::GetValues(void)
{
    std::map<std::string, GameMods::Setting> result = this->values;
    for (const Field& field : this->fields)
    {
        result[field.id] = field.get();
    }
    return result;
}

void GameModsDialog::showValues(const std::map<std::string, GameMods::Setting>& values)
{
    for (const Field& field : this->fields)
    {
        auto it = values.find(field.id);
        if (it != values.end())
        {
            field.set(it->second);
        }
    }
}

void GameModsDialog::addSettings(QWidget* parent, QFormLayout* form, const std::vector<GameMods::SettingInfo>& settings)
{
    for (const GameMods::SettingInfo& info : settings)
    {
        if (info.type == "group")
        {
            QGroupBox* group = new QGroupBox(qstring(info.name), parent);
            group->setToolTip(tooltip_of(info.description));
            QFormLayout* groupForm = new QFormLayout(group);
            groupForm->setVerticalSpacing(2);
            this->addSettings(group, groupForm, info.settings);
            form->addRow(group);
            continue;
        }

        const std::string id = info.id;
        QWidget* widget = nullptr;
        if (info.type == "toggle")
        {
            QCheckBox* box = new QCheckBox(parent);
            widget = box;
            this->fields.push_back({id, [box](const GameMods::Setting& value) { box->setChecked(value.on); },
                                    [box]() {
                                        GameMods::Setting value;
                                        value.on = box->isChecked();
                                        return value;
                                    }});
        }
        else if (info.type == "number" && info.value.type == GameMods::Setting::Type::Integer)
        {
            QSpinBox* box = new QSpinBox(parent);
            box->setRange(static_cast<int>(info.min), static_cast<int>(info.max));
            box->setSingleStep(info.step > 0 ? static_cast<int>(info.step) : 1);
            widget = box;
            this->fields.push_back({id, [box](const GameMods::Setting& value) { box->setValue(static_cast<int>(value.number)); },
                                    [box]() {
                                        GameMods::Setting value;
                                        value.type   = GameMods::Setting::Type::Integer;
                                        value.number = box->value();
                                        return value;
                                    }});
        }
        else if (info.type == "number")
        {
            QDoubleSpinBox* box = new QDoubleSpinBox(parent);
            box->setDecimals(decimals_of(info.step));
            box->setRange(info.min, info.max);
            if (info.step > 0)
            {
                box->setSingleStep(info.step);
            }
            widget = box;
            this->fields.push_back({id, [box](const GameMods::Setting& value) { box->setValue(value.number); },
                                    [box]() {
                                        GameMods::Setting value;
                                        value.type   = GameMods::Setting::Type::Number;
                                        value.number = box->value();
                                        return value;
                                    }});
        }
        else if (info.type == "text")
        {
            QLineEdit* edit = new QLineEdit(parent);
            widget = edit;
            this->fields.push_back({id, [edit](const GameMods::Setting& value) { edit->setText(qstring(value.text)); },
                                    [edit]() {
                                        GameMods::Setting value;
                                        value.type = GameMods::Setting::Type::Text;
                                        value.text = edit->text().toStdString();
                                        return value;
                                    }});
        }
        else if (info.type == "choice")
        {
            QComboBox* box = new QComboBox(parent);
            for (const std::string& option : info.options)
            {
                box->addItem(qstring(option));
            }
            widget = box;
            this->fields.push_back({id,
                                    [box](const GameMods::Setting& value) {
                                        int index = box->findText(qstring(value.text));
                                        box->setCurrentIndex(index >= 0 ? index : 0);
                                    },
                                    [box]() {
                                        GameMods::Setting value;
                                        value.type = GameMods::Setting::Type::Text;
                                        value.text = box->currentText().toStdString();
                                        return value;
                                    }});
        }
        else if (info.type == "choices")
        {
            // a short scrolling list of check boxes (these lists can be long: every mini-game)
            QListWidget* list = new QListWidget(parent);
            std::vector<std::pair<std::string, QListWidgetItem*>> items;
            for (const std::string& option : info.options)
            {
                QListWidgetItem* item = new QListWidgetItem(qstring(option), list);
                item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
                item->setCheckState(Qt::Unchecked);
                items.push_back({option, item});
            }
            const int rows = std::min<int>(6, std::max<int>(1, static_cast<int>(info.options.size())));
            list->setFixedHeight(list->sizeHintForRow(0) * rows + 2 * list->frameWidth() + 2);
            widget = list;
            this->fields.push_back({id,
                                    [items](const GameMods::Setting& value) {
                                        for (auto& [option, item] : items)
                                        {
                                            const bool on = std::find(value.list.begin(), value.list.end(), option) !=
                                                            value.list.end();
                                            item->setCheckState(on ? Qt::Checked : Qt::Unchecked);
                                        }
                                    },
                                    [items]() {
                                        GameMods::Setting value;
                                        value.type = GameMods::Setting::Type::List;
                                        for (auto& [option, item] : items)
                                        {
                                            if (item->checkState() == Qt::Checked)
                                            {
                                                value.list.push_back(option);
                                            }
                                        }
                                        return value;
                                    }});
        }
        else
        {
            continue;
        }

        QString name = qstring(info.name);
        if (!info.host)
        {
            name += " (yours)";
        }
        std::string help = info.description;
        if (!info.host)
        {
            help += std::string(help.empty() ? "" : "\n") + "In netplay, each player has their own.";
        }
        const QString tooltip = tooltip_of(help);
        widget->setToolTip(tooltip);
        if (this->hostReadOnly && info.host)
        {
            widget->setEnabled(false);
        }
        QLabel* label = new QLabel(name, parent);
        label->setToolTip(tooltip);
        form->addRow(label, widget);
    }
}
