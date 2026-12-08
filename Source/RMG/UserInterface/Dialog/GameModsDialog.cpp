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
#include <QFont>
#include <QFormLayout>
#include <QGroupBox>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPushButton>
#include <QScrollArea>
#include <QSpinBox>
#include <QTabBar>
#include <QTabWidget>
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

    // a scrolling page (its widget, and the layout to fill)
    auto newPage = [this](QWidget*& page, QVBoxLayout*& pageLayout) {
        QScrollArea* scrollArea = new QScrollArea(this);
        scrollArea->setWidgetResizable(true);
        // (only up and down: the page narrows to fit, with the vertical scroll bar)
        scrollArea->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        page = new QWidget(scrollArea);
        pageLayout = new QVBoxLayout(page);
        pageLayout->setSpacing(4);
        scrollArea->setWidget(page);
        return scrollArea;
    };

    if (manifest.sections.empty())
    {
        // one page: the features, then the package's own settings
        QWidget* content;
        QVBoxLayout* contentLayout;
        layout->addWidget(newPage(content, contentLayout));
        for (const GameMods::FeatureInfo& feature : manifest.features)
        {
            this->addFeature(content, contentLayout, feature);
        }
        if (!manifest.settings.empty())
        {
            QGroupBox* box = new QGroupBox("Settings", content);
            QFormLayout* form = new QFormLayout(box);
            form->setVerticalSpacing(2);
            this->addSettings(box, form, manifest.settings);
            contentLayout->addWidget(box);
        }
        contentLayout->addStretch(1);
    }
    else
    {
        // a tab per section, with its features and the package's settings in it, in its order
        QTabWidget* tabs = new QTabWidget(this);
        for (const GameMods::SectionInfo& section : manifest.sections)
        {
            QWidget* page;
            QVBoxLayout* pageLayout;
            const int index = tabs->addTab(newPage(page, pageLayout), qstring(section.name));
            tabs->setTabToolTip(index, tooltip_of(section.description));
            QFormLayout* form = nullptr; // (the package's settings next to each other share one)
            for (const std::string& id : section.items)
            {
                auto feature = std::find_if(manifest.features.begin(), manifest.features.end(),
                                            [&](const GameMods::FeatureInfo& f) { return f.id == id; });
                if (feature != manifest.features.end())
                {
                    this->addFeature(page, pageLayout, *feature);
                    form = nullptr;
                    continue;
                }
                auto setting = std::find_if(manifest.settings.begin(), manifest.settings.end(),
                                            [&](const GameMods::SettingInfo& s) { return s.id == id; });
                if (setting != manifest.settings.end())
                {
                    if (form == nullptr)
                    {
                        form = new QFormLayout();
                        form->setVerticalSpacing(2);
                        pageLayout->addLayout(form);
                    }
                    this->addSettings(page, form, {*setting});
                }
            }
            pageLayout->addStretch(1);
        }
        layout->addWidget(tabs);
        // (wide enough for every tab's name)
        const int width = tabs->tabBar()->sizeHint().width() + 2 * layout->contentsMargins().left() + 8;
        if (width > this->width())
        {
            this->resize(width, this->height());
        }
    }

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
        QPushButton* check = buttons->addButton("Check for Updates",QDialogButtonBox::ActionRole);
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

void GameModsDialog::addFeature(QWidget* parent, QVBoxLayout* layout, const GameMods::FeatureInfo& feature)
{
    // a line for the feature (its switch, its description as the tooltip), its settings indented under it
    QCheckBox* box = new QCheckBox(qstring(feature.name), parent);
    box->setToolTip(tooltip_of(feature.description));
    layout->addWidget(box);
    if (!feature.settings.empty())
    {
        QFormLayout* form = new QFormLayout();
        form->setContentsMargins(24, 0, 0, 4);
        form->setVerticalSpacing(2);
        layout->addLayout(form);
        this->addSettings(parent, form, feature.settings);
    }

    const std::string id = feature.id;
    if (this->hostReadOnly)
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
            // (a percentage shows the fraction times 100)
            const double scale = info.percent ? 100.0 : 1.0;
            QDoubleSpinBox* box = new QDoubleSpinBox(parent);
            box->setDecimals(info.percent && info.step <= 0 ? 1 : decimals_of(info.step * scale));
            box->setRange(info.min * scale, info.max * scale);
            if (info.step > 0)
            {
                box->setSingleStep(info.step * scale);
            }
            if (info.percent)
            {
                box->setSuffix("%");
            }
            widget = box;
            this->fields.push_back({id, [box, scale](const GameMods::Setting& value) { box->setValue(value.number * scale); },
                                    [box, scale]() {
                                        GameMods::Setting value;
                                        value.type   = GameMods::Setting::Type::Number;
                                        value.number = box->value() / scale;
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
            // a short scrolling list of check boxes (these lists can be long: every mini-game), with the options'
            // headings (in bold) where they change
            QListWidget* list = new QListWidget(parent);
            std::vector<std::pair<std::string, QListWidgetItem*>> items;
            std::string heading;
            for (size_t i = 0; i < info.options.size(); i++)
            {
                const std::string& option = info.options[i];
                if (i < info.headings.size() && info.headings[i] != heading)
                {
                    heading = info.headings[i];
                    QListWidgetItem* item = new QListWidgetItem(qstring(heading), list);
                    item->setFlags(Qt::ItemIsEnabled);
                    QFont font = item->font();
                    font.setBold(true);
                    item->setFont(font);
                }
                QListWidgetItem* item = new QListWidgetItem(qstring(option), list);
                item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
                item->setCheckState(Qt::Unchecked);
                items.push_back({option, item});
            }
            // (all of a short list's rows; a long one scrolls)
            const int rows = list->count() <= 10 ? std::max(1, list->count()) : (heading.empty() ? 6 : 10);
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

        const QString name = qstring(info.name);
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
        if (info.type == "toggle")
        {
            // (a check box with its name, as a feature's)
            static_cast<QCheckBox*>(widget)->setText(name);
            form->addRow(widget);
            continue;
        }
        QLabel* label = new QLabel(name, parent);
        label->setToolTip(tooltip);
        form->addRow(label, widget);
    }
}
