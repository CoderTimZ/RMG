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
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QTabBar>
#include <QTabWidget>
#include <QTreeWidget>
#include <QVBoxLayout>

#include <algorithm>
#include <set>
#include <limits>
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

GameModsDialog::GameModsDialog(QWidget* parent, const std::string& game, const GameMods::Manifest& manifest,
                               const std::map<std::string, GameMods::Setting>& values, bool hostReadOnly)
    : QDialog(parent), manifest(manifest), hostReadOnly(hostReadOnly), values(values)
{
    this->setWindowTitle(game.empty() ? QString("Game Mods") : "Game Mods: " + qstring(game));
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
            if (feature.parent.empty())
                this->addFeature(content, contentLayout, feature, true);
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
            // (a tab with features from more than one package labels them with their packages)
            std::set<std::string> packages;
            for (const std::string& id : section.items)
            {
                if (std::any_of(manifest.features.begin(), manifest.features.end(),
                                [&](const GameMods::FeatureInfo& f) { return f.id == id; }))
                {
                    packages.insert(this->packageOf(id));
                }
            }
            for (const std::string& id : section.items)
            {
                auto feature = std::find_if(manifest.features.begin(), manifest.features.end(),
                                            [&](const GameMods::FeatureInfo& f) { return f.id == id; });
                if (feature != manifest.features.end())
                {
                    this->addFeature(page, pageLayout, *feature, packages.size() > 1);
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

void GameModsDialog::addFeature(QWidget* parent, QVBoxLayout* layout, const GameMods::FeatureInfo& feature, bool label)
{
    // a line for the feature (its switch, its description as the tooltip, and the package it's from, if there are
    // several: in its tooltip, and as a label if label), its settings indented under it
    QCheckBox* box = new QCheckBox(qstring(feature.name), parent);
    const std::string package = this->packageOf(feature.id);
    const std::string from = package.empty() ? std::string() : "From " + package + ".";
    if (package.empty())
    {
        box->setToolTip(tooltip_of(feature.description));
    }
    else
    {
        box->setToolTip(tooltip_of(feature.description.empty() ? from : feature.description + "\n\n" + from));
    }
    if (package.empty() || !label)
    {
        layout->addWidget(box);
    }
    else
    {
        QHBoxLayout* line = new QHBoxLayout();
        line->addWidget(box);
        line->addStretch(1);
        QLabel* note = new QLabel(qstring(package), parent);
        note->setEnabled(false); // (greyed: a note, not a control)
        QFont font = note->font();
        font.setPointSizeF(font.pointSizeF() * 0.85);
        note->setFont(font);
        note->setToolTip(tooltip_of(from));
        line->addWidget(note);
        layout->addLayout(line);
    }
    if (!feature.settings.empty() || !feature.children.empty())
    {
        // Disable the whole form so labels follow the switch and netplay locks survive re-enabling.
        auto* controls = new QWidget(parent);
        auto* nested = new QVBoxLayout(controls);
        nested->setContentsMargins(24, 0, 0, 4);
        layout->addWidget(controls);
        if (!feature.settings.empty())
        {
            auto* form = new QFormLayout();
            form->setVerticalSpacing(2);
            nested->addLayout(form);
            this->addSettings(controls, form, feature.settings);
        }
        for (const auto& id : feature.children)
        {
            auto child = std::find_if(manifest.features.begin(), manifest.features.end(),
                                      [&](const GameMods::FeatureInfo& f) { return f.id == id; });
            if (child != manifest.features.end())
                this->addFeature(controls, nested, *child, false);
        }
        controls->setEnabled(box->isChecked());
        connect(box, &QCheckBox::toggled, controls, &QWidget::setEnabled);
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

std::string GameModsDialog::packageOf(const std::string& id) const
{
    std::string folder, own;
    if (this->manifest.packageNames.size() < 2 || !GameMods::SplitId(id, folder, own))
    {
        return std::string();
    }
    auto name = this->manifest.packageNames.find(folder);
    return name != this->manifest.packageNames.end() ? name->second : folder;
}

void GameModsDialog::addSettings(QWidget* parent, QFormLayout* form, const std::vector<GameMods::SettingInfo>& settings)
{
    std::map<std::string, QComboBox*> choices;
    std::map<std::string, QCheckBox*> toggles;
    auto visibility = [&](const GameMods::SettingInfo& info, QWidget* row) {
        if (info.showIf.empty()) return;
        if (info.showValues.empty())
        {
            auto* source = toggles.at(info.showIf);
            auto refresh = [form, row](bool show) { form->setRowVisible(row, show); };
            connect(source, &QCheckBox::toggled, row, refresh);
            refresh(source->isChecked());
        }
        else
        {
            auto* source = choices.at(info.showIf);
            auto refresh = [form, row, source, values = info.showValues]() {
                const auto value = source->currentData().toString().toStdString();
                form->setRowVisible(row, std::find(values.begin(), values.end(), value) != values.end());
            };
            connect(source, &QComboBox::currentIndexChanged, row, refresh);
            refresh();
        }
    };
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
            visibility(info, group);
            continue;
        }

        const std::string id = info.id;
        QWidget* widget = nullptr;
        // (a label as tall as this, to center it on the widget's first row instead of its middle; 0: its own)
        int labelHeight = 0;
        if (info.type == "toggle")
        {
            QCheckBox* box = new QCheckBox(parent);
            toggles[id] = box;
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
            // (no min or max: no limit, as far as the box goes)
            const auto toInt = [](double v) {
                return static_cast<int>(std::clamp(v, static_cast<double>(std::numeric_limits<int>::min()),
                                                   static_cast<double>(std::numeric_limits<int>::max())));
            };
            box->setRange(toInt(info.min), toInt(info.max));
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
            // (no min or max: no limit, as far as the box goes)
            const double limit = 1e12;
            box->setRange(std::clamp(info.min * scale, -limit, limit), std::clamp(info.max * scale, -limit, limit));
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
            if (info.sensitive)
            {
                edit->setEchoMode(QLineEdit::Password);
                widget = new QWidget(parent);
                auto* row = new QHBoxLayout(widget);
                row->setContentsMargins(0, 0, 0, 0);
                row->addWidget(edit);
                auto* show = new QPushButton(tr("Show"), widget);
                show->setToolTip(tr("Press and hold to reveal the value."));
                show->setAutoDefault(false);
                connect(show, &QPushButton::pressed, edit, [edit]() { edit->setEchoMode(QLineEdit::Normal); });
                connect(show, &QPushButton::released, edit, [edit]() { edit->setEchoMode(QLineEdit::Password); });
                row->addWidget(show);
            }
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
                box->addItem(qstring(option), qstring(option));
            }
            choices[id] = box;
            if (!info.labels.empty() || !info.labelsBy.empty())
            {
                auto* source = info.labelsBy.empty() ? nullptr : choices.at(info.labelsBy);
                auto refresh = [box, source, labels = info.labels.empty() ? info.options : info.labels,
                                variants = info.variants]() {
                    auto it = variants.find(source ? source->currentData().toString().toStdString() : "");
                    const auto& names = it == variants.end() ? labels : it->second;
                    for (int i = 0; i < box->count(); ++i)
                        box->setItemText(i, qstring(names[i]));
                };
                if (source) connect(source, &QComboBox::currentIndexChanged, box, refresh);
                refresh();
            }
            widget = box;
            this->fields.push_back({id,
                                    [box](const GameMods::Setting& value) {
                                        int index = box->findData(qstring(value.text));
                                        box->setCurrentIndex(index >= 0 ? index : 0);
                                    },
                                    [box]() {
                                        GameMods::Setting value;
                                        value.type = GameMods::Setting::Type::Text;
                                        value.text = box->currentData().toString().toStdString();
                                        return value;
                                    }});
        }
        else if (info.type == "choices")
        {
            // check boxes (these lists can be long: every mini-game), grouped under their options' headings (in
            // bold), which expand and collapse and count their checked options; a long list also names its checked
            // options below it, so they can be seen with the groups collapsed
            QWidget* box = new QWidget(parent);
            QVBoxLayout* boxLayout = new QVBoxLayout(box);
            boxLayout->setContentsMargins(0, 0, 0, 0);
            QTreeWidget* tree = new QTreeWidget(box);
            tree->setHeaderHidden(true);
            tree->setColumnCount(1);
            boxLayout->addWidget(tree);
            std::vector<std::pair<std::string, QTreeWidgetItem*>> items;
            // (each heading, its name and its options' indexes in items)
            struct Heading
            {
                QTreeWidgetItem* item;
                QString name;
                std::vector<size_t> options;
            };
            std::vector<Heading> headings;
            std::string heading;
            for (size_t i = 0; i < info.options.size(); i++)
            {
                const std::string& option = info.options[i];
                if (i < info.headings.size() && info.headings[i] != heading)
                {
                    heading = info.headings[i];
                    QTreeWidgetItem* item = new QTreeWidgetItem(tree, QStringList(qstring(heading)));
                    item->setFlags(Qt::ItemIsEnabled);
                    QFont font = item->font(0);
                    font.setBold(true);
                    item->setFont(0, font);
                    headings.push_back({item, qstring(heading), {}});
                }
                QTreeWidgetItem* item = headings.empty() ? new QTreeWidgetItem(tree, QStringList(qstring(option)))
                                                         : new QTreeWidgetItem(headings.back().item,
                                                                               QStringList(qstring(option)));
                if (!headings.empty())
                {
                    headings.back().options.push_back(items.size());
                }
                item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
                item->setCheckState(0, Qt::Unchecked);
                items.push_back({option, item});
            }
            tree->setRootIsDecorated(!headings.empty());
            // (clicking a heading expands or collapses it too)
            connect(tree, &QTreeWidget::itemClicked, tree, [](QTreeWidgetItem* item, int) {
                if (item->childCount() > 0)
                {
                    item->setExpanded(!item->isExpanded());
                }
            });
            // (a fixed height: as tall as all its rows with every group expanded, up to a limit past which it
            // scrolls; headings and check boxes can differ in height)
            tree->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
            const int maxRows = headings.empty() ? 6 : 12;
            tree->expandAll();
            int height = 0;
            int rows   = 0;
            for (QTreeWidgetItem* item = tree->topLevelItem(0); item != nullptr && rows < maxRows;
                 item = tree->itemBelow(item), rows++)
            {
                height += tree->visualItemRect(item).height();
            }
            tree->collapseAll();
            tree->setFixedHeight(height + 2 * tree->frameWidth() + 2);
            if (tree->topLevelItemCount() > 0)
            {
                labelHeight = tree->visualItemRect(tree->topLevelItem(0)).height() + 2 * tree->frameWidth();
            }
            QLabel* summary = nullptr;
            if (items.size() > 10)
            {
                summary = new QLabel(box);
                summary->setWordWrap(true);
                summary->setTextFormat(Qt::RichText);
                boxLayout->addWidget(summary);
            }
            auto update = [items, headings, tree, summary]() {
                const QSignalBlocker blocker(tree);
                for (const Heading& h : headings)
                {
                    size_t checked = 0;
                    for (size_t index : h.options)
                    {
                        checked += items[index].second->checkState(0) == Qt::Checked ? 1 : 0;
                    }
                    h.item->setText(0, QString("%1 (%2/%3)").arg(h.name).arg(checked).arg(h.options.size()));
                }
                if (summary != nullptr)
                {
                    QStringList names;
                    for (auto& [option, item] : items)
                    {
                        if (item->checkState(0) == Qt::Checked)
                        {
                            names.append(item->text(0));
                        }
                    }
                    // (alphabetically, not by heading)
                    names.sort(Qt::CaseInsensitive);
                    // (the checked ones in red, so they stand out. A line only breaks between them, and after a
                    // bullet: each name and the bullet after it stay together.)
                    for (QString& name : names)
                    {
                        name = name.toHtmlEscaped();
                    }
                    for (qsizetype i = 0; i + 1 < names.size(); i++)
                    {
                        names[i] += "&nbsp;&bull;";
                    }
                    for (QString& name : names)
                    {
                        name = "<span style=\"white-space: nowrap\">" + name + "</span>";
                    }
                    summary->setText(names.isEmpty() ? QString("(None)") : names.join(" "));
                    summary->setStyleSheet(names.isEmpty() ? QString() : QString("color: #e05555;"));
                }
            };
            update();
            connect(tree, &QTreeWidget::itemChanged, box, [update](QTreeWidgetItem*, int) { update(); });
            widget = box;
            this->fields.push_back({id,
                                    [items](const GameMods::Setting& value) {
                                        for (auto& [option, item] : items)
                                        {
                                            const bool on = std::find(value.list.begin(), value.list.end(), option) !=
                                                            value.list.end();
                                            item->setCheckState(0, on ? Qt::Checked : Qt::Unchecked);
                                        }
                                    },
                                    [items]() {
                                        GameMods::Setting value;
                                        value.type = GameMods::Setting::Type::List;
                                        for (auto& [option, item] : items)
                                        {
                                            if (item->checkState(0) == Qt::Checked)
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
        const std::string package = this->packageOf(id);
        if (!package.empty())
        {
            help += std::string(help.empty() ? "" : "\n\n") + "From " + package + ".";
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
            visibility(info, widget);
            continue;
        }
        QLabel* label = new QLabel(name, parent);
        label->setToolTip(tooltip);
        if (labelHeight > 0)
        {
            label->setFixedHeight(labelHeight);
        }
        form->addRow(label, widget);
        visibility(info, widget);
    }
}
