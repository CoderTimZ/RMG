/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 *  Copyright (C) 2020-2026 Rosalie Wanders <rosalie@mailbox.org>
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License version 3.
 *  You should have received a copy of the GNU General Public License
 *  along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#include "OnScreenDisplay.hpp"

#include <RMG-Core/Settings.hpp>
#include <RMG-Core/Osd.hpp>
#include <RMG-Core/Lua.hpp>
#include <RMG-Core/GameMods.hpp>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPainter>
#include <QFontDatabase>
#include <algorithm>
#include <mutex>

#include <backends/imgui_impl_opengl3.h>
#include <imgui.h>
#include <chrono>

//
// Local Variables
//

static bool l_Initialized     = false;
static bool l_Enabled         = false;
static bool l_RenderingPaused = false;
static bool l_Vulkan = false;
static std::mutex l_Mutex;
static QImage l_Overlay;
static bool l_Dirty = true;
static QSize l_SurfaceSize;
static CoreLuaGraphics l_LuaGraphics;
static QImage l_LuaOverlay;
static std::uint64_t l_LuaMessageKey = 0;

static std::chrono::time_point<std::chrono::high_resolution_clock> l_MessageTime;
static std::string l_Message;
static int         l_MessagePosition = 1;
static float       l_MessagePaddingX = 20.0f;
static float       l_MessagePaddingY = 20.0f;
static float       l_BackgroundRed   = 1.0f;
static float       l_BackgroundGreen = 1.0f;
static float       l_BackgroundBlue  = 1.0f;
static float       l_BackgroundAlpha = 1.0f;
static float       l_TextRed         = 1.0f;
static float       l_TextGreen       = 1.0f;
static float       l_TextBlue        = 1.0f;
static float       l_TextAlpha       = 1.0f;
static int         l_MessageDuration = 3;

//
// Exported Functions
//

static bool message_visible()
{
    return l_Initialized && l_Enabled && !l_RenderingPaused && !l_Message.empty() &&
        std::chrono::high_resolution_clock::now() - l_MessageTime < std::chrono::seconds(l_MessageDuration);
}

// N64TEST_OSD optionally maps test names to {heading, title} in UTF-8 JSON.
// Test captions last for the whole test, independent of notification settings.
static QJsonObject l_Captions;
static QString l_CaptionName;
static QImage l_Caption;
static QSize l_CaptionSize;

static bool test_caption(QSize size, RmgOsdImage* image)
{
    if (l_Captions.isEmpty())
        return false;
    const QString name = QString::fromStdString(CoreGameModsTestName());
    if (name.isEmpty() || !l_Captions.contains(name))
        return false;
    if (name != l_CaptionName || size != l_CaptionSize)
    {
        const QJsonObject caption = l_Captions.value(name).toObject();
        const QString heading = caption.value("heading").toString(name);
        const QString title = caption.value("title").toString();
        const int margin = std::max(1, std::min(size.width() / 23, size.height() / 16));
        const int unit = qRound(0.6 * margin);
        const int width = std::max(1, size.width() - 2 * margin - unit);
        QFont small, large;
        small.setFamilies({QStringLiteral("Cascadia Mono"), QStringLiteral("Consolas"),
                           QFontDatabase::systemFont(QFontDatabase::FixedFont).family()});
        small.setPixelSize(std::max(1, unit * 3 / 4));
        small.setWeight(QFont::DemiBold);
        large.setPixelSize(unit);
        large.setBold(true);
        const int flags = Qt::AlignCenter | Qt::TextWordWrap;
        const auto measure = [&](const QFont& font, const QString& text) {
            return QFontMetrics(font).boundingRect(QRect(0, 0, width, size.height()), flags, text).height();
        };
        const int top = measure(small, heading);
        // Leave space for gameplay even on a narrow window with a long title.
        while (large.pixelSize() > 1 && measure(large, title) > size.height() / 5)
            large.setPixelSize(large.pixelSize() - 1);
        const int bottom = measure(large, title);
        l_Caption = QImage(QSize(width + unit, top + bottom + unit).boundedTo(size),
                           QImage::Format_RGBA8888_Premultiplied);
        if (l_Caption.isNull())
            return false;
        l_Caption.fill(Qt::transparent);
        QPainter painter(&l_Caption);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(Qt::NoPen);
        painter.setBrush(QColor(9, 16, 32, 222));
        painter.drawRoundedRect(l_Caption.rect(), unit / 2, unit / 2);
        painter.setFont(small);
        painter.setPen(QColor(116, 231, 255));
        painter.drawText(QRect(unit / 2, unit / 3, width, top), flags, heading);
        painter.setFont(large);
        painter.setPen(Qt::white);
        painter.drawText(QRect(unit / 2, unit / 2 + top, width, bottom), flags, title);
        l_CaptionSize = size;
        l_CaptionName = name;
    }
    image->pixels = l_Caption.constBits();
    image->key = l_Caption.cacheKey();
    image->width = l_Caption.width();
    image->height = l_Caption.height();
    image->x = (size.width() - l_Caption.width()) / 2;
    image->y = std::max(0, size.height() - l_Caption.height() - size.height() / 28);
    return true;
}

QTransform OnScreenDisplayLuaTransform(QSizeF size)
{
    const qreal scale = std::min(size.width() / 640, size.height() / 480);
    return QTransform(scale, 0, 0, scale, (size.width() - 640 * scale) / 2, (size.height() - 480 * scale) / 2);
}

static void message_overlay(unsigned width, unsigned height, RmgOsdImage* image)
{
    // Only the render thread modifies the image, so the plugin can upload
    // its pixels after releasing the message lock.
    const QSize size(width, height);
    if (l_Dirty || l_SurfaceSize != size)
    {
        QFont font;
        font.setPixelSize(13);
        const QString text = QString::fromStdString(l_Message);
        const int flags = Qt::AlignLeft | Qt::AlignTop | Qt::TextWrapAnywhere;
        const QSize bounds = QFontMetrics(font).boundingRect(
            QRect(0, 0, std::max(1, int(width) - 16), height), flags, text).size();
        l_Overlay = QImage((bounds + QSize(16, 16)).boundedTo(size), QImage::Format_RGBA8888_Premultiplied);
        if (l_Overlay.isNull())
            return;
        l_Overlay.fill(QColor::fromRgbF(l_BackgroundRed, l_BackgroundGreen, l_BackgroundBlue, l_BackgroundAlpha));
        QPainter painter(&l_Overlay);
        painter.setFont(font);
        painter.setPen(QColor::fromRgbF(l_TextRed, l_TextGreen, l_TextBlue, l_TextAlpha));
        painter.drawText(l_Overlay.rect().adjusted(8, 8, -8, -8), flags, text);
        l_SurfaceSize = size;
        l_Dirty = false;
    }

    const int maxX = size.width() - l_Overlay.width();
    const int maxY = size.height() - l_Overlay.height();
    const bool right = l_MessagePosition == 2 || l_MessagePosition == 3;
    const bool bottom = l_MessagePosition == 0 || l_MessagePosition == 3;
    image->pixels = l_Overlay.constBits();
    image->key = l_Overlay.cacheKey();
    image->width = l_Overlay.width();
    image->height = l_Overlay.height();
    image->x = std::clamp(int(right ? maxX - l_MessagePaddingX : l_MessagePaddingX), 0, maxX);
    image->y = std::clamp(int(bottom ? maxY - l_MessagePaddingY : l_MessagePaddingY), 0, maxY);
}

static void get_overlay(unsigned width, unsigned height, RmgOsdImage* image)
{
    std::lock_guard lock(l_Mutex);
    *image = {};
    const QSize size(width, height);
    if (!width || !height || test_caption(size, image))
        return;
    if (message_visible())
        message_overlay(width, height, image);

    // Vulkan accepts one image. Reuse it while the script and notification
    // are unchanged, even if the script draws the same controls every frame.
    const auto graphics = CoreLuaGetGraphics();
    if (!graphics)
    {
        l_LuaOverlay = {};
        l_LuaGraphics.reset();
        return;
    }
    if (graphics != l_LuaGraphics || size != l_LuaOverlay.size() || image->key != l_LuaMessageKey)
    {
        l_LuaOverlay = QImage(size, QImage::Format_RGBA8888_Premultiplied);
        if (l_LuaOverlay.isNull())
            return;
        l_LuaOverlay.fill(Qt::transparent);
        QPainter painter(&l_LuaOverlay);
        if (image->pixels)
            painter.drawImage(image->x, image->y, l_Overlay);
        painter.setTransform(OnScreenDisplayLuaTransform(size));
        for (const auto& draw : *graphics)
        {
            painter.setPen(QColor(QString::fromStdString(draw.Foreground)));
            const QColor background(QString::fromStdString(draw.Background));
            if (draw.FontSize == 0)
            {
                painter.setBrush(background);
                painter.drawRect(draw.X, draw.Y, draw.Width, draw.Height);
                continue;
            }
            QFont font;
            font.setPixelSize(draw.FontSize);
            painter.setFont(font);
            const QString text = QString::fromStdString(draw.Text);
            const QFontMetrics metrics(font);
            const QRect rect(draw.X, draw.Y, metrics.horizontalAdvance(text), draw.FontSize);
            painter.fillRect(rect, background);
            painter.drawText(rect, Qt::AlignVCenter | Qt::AlignLeft | Qt::TextDontClip, text);
        }
        l_LuaGraphics = graphics;
        l_LuaMessageKey = image->key;
    }
    *image = {l_LuaOverlay.constBits(), std::uint64_t(l_LuaOverlay.cacheKey()), width, height, 0, 0};
}

bool OnScreenDisplayInit(bool vulkan)
{
    std::lock_guard lock(l_Mutex);
    if (l_Initialized)
    {
        return false;
    }

    l_Vulkan = vulkan;
    if (vulkan)
    {
        if (qEnvironmentVariableIsSet("N64TEST") && qEnvironmentVariableIsSet("N64TEST_OSD"))
        {
            QFile file(qEnvironmentVariable("N64TEST_OSD"));
            if (file.open(QIODevice::ReadOnly))
                l_Captions = QJsonDocument::fromJson(file.readAll()).object();
        }
        l_Initialized = CorePluginsSetOsdCallback(get_overlay);
        return l_Initialized;
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::StyleColorsDark();

    if (!ImGui_ImplOpenGL3_Init())
    {
        return false;
    }

    l_Initialized = true;
    return true;
}

void OnScreenDisplayShutdown(void)
{
    std::lock_guard lock(l_Mutex);
    if (!l_Initialized)
    {
        return;
    }

    if (l_Vulkan)
    {
        CorePluginsSetOsdCallback(nullptr);
        l_Overlay = {};
        l_LuaOverlay = {};
        l_LuaGraphics.reset();
        l_Caption = {};
        l_CaptionName.clear();
        l_Captions = {};
    }
    else
    {
        ImGui_ImplOpenGL3_Shutdown();
        ImGui::DestroyContext();
    }

    l_Message         = "";
    l_Initialized     = false;
    l_RenderingPaused = false;
}

void OnScreenDisplayLoadSettings(void)
{
    std::lock_guard lock(l_Mutex);
    l_Dirty = true;
    l_Enabled         = CoreSettingsGetBoolValue(SettingsID::GUI_OnScreenDisplayEnabled);
    l_MessagePosition = CoreSettingsGetIntValue(SettingsID::GUI_OnScreenDisplayLocation);
    l_MessagePaddingX = CoreSettingsGetIntValue(SettingsID::GUI_OnScreenDisplayPaddingX);
    l_MessagePaddingY = CoreSettingsGetIntValue(SettingsID::GUI_OnScreenDisplayPaddingY);
    l_MessageDuration = CoreSettingsGetIntValue(SettingsID::GUI_OnScreenDisplayDuration);

    std::vector<int> backgroundColor = CoreSettingsGetIntListValue(SettingsID::GUI_OnScreenDisplayBackgroundColor);
    std::vector<int> textColor       = CoreSettingsGetIntListValue(SettingsID::GUI_OnScreenDisplayTextColor);
    if (backgroundColor.size() == 4)
    {
        l_BackgroundRed   = backgroundColor.at(0) / 255.0f;
        l_BackgroundGreen = backgroundColor.at(1) / 255.0f;
        l_BackgroundBlue  = backgroundColor.at(2) / 255.0f;
        l_BackgroundAlpha = backgroundColor.at(3) / 255.0f;
    }
    if (textColor.size() == 4)
    {
        l_TextRed   = textColor.at(0) / 255.0f;
        l_TextGreen = textColor.at(1) / 255.0f;
        l_TextBlue  = textColor.at(2) / 255.0f;
        l_TextAlpha = textColor.at(3) / 255.0f;
    }
}

bool OnScreenDisplaySetDisplaySize(int width, int height)
{
    if (!l_Initialized || l_Vulkan)
    {
        return false;
    }

    ImGuiIO& io    = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = ImVec2((float)width, (float)height);
    return true;
}

void OnScreenDisplaySetMessage(std::string message)
{
    std::lock_guard lock(l_Mutex);
    if (!l_Initialized)
    {
        return;
    }

    l_Dirty |= l_Message != message;
    l_Message     = std::move(message);
    l_MessageTime = std::chrono::high_resolution_clock::now();
}

static void draw_lua_graphics(const CoreLuaGraphics& graphics, ImVec2 size)
{
    const auto transform = OnScreenDisplayLuaTransform(QSizeF(size.x, size.y));
    const float scale = transform.m11();
    auto* list = ImGui::GetForegroundDrawList();
    auto* font = ImGui::GetFont();
    auto color = [](const std::string& name) {
        const QColor c(QString::fromStdString(name));
        return IM_COL32(c.red(), c.green(), c.blue(), c.alpha());
    };
    for (const auto& draw : *graphics)
    {
        const QPointF point = transform.map(QPointF(draw.X, draw.Y));
        const ImVec2 pos(point.x(), point.y());
        const float pixels = draw.FontSize * scale;
        const ImVec2 extent = draw.FontSize == 0 ? ImVec2(draw.Width * scale, draw.Height * scale)
            : font->CalcTextSizeA(pixels, FLT_MAX, 0, draw.Text.c_str());
        const ImVec2 end(pos.x + extent.x, pos.y + extent.y);
        list->AddRectFilled(pos, end, color(draw.Background));
        if (draw.FontSize == 0)
            list->AddRect(pos, end, color(draw.Foreground), 0, 0, std::max(1.f, scale));
        else
            list->AddText(font, pixels, pos, color(draw.Foreground), draw.Text.c_str());
    }
}

static void draw_message()
{
    ImGuiIO& io = ImGui::GetIO();

    // right bottom = ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x - 20.0f, io.DisplaySize.y - 20.0f), ImGuiCond_Always, ImVec2(1.0f, 1.0f));
    // right top    = ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x - 20.0f, 20.0f), ImGuiCond_Always, ImVec2(1.0f, 0));
    // left  bottom = ImGui::SetNextWindowPos(ImVec2(20.0f, io.DisplaySize.y - 20.0f), ImGuiCond_Always, ImVec2(0.0f, 1.0f));
    // left  top    = ImGui::SetNextWindowPos(ImVec2(20.0f, 20.0f), ImGuiCond_Always, ImVec2(0.0f, 0.0f));
    switch (l_MessagePosition)
    {
    default:
    case 0: // left bottom
        ImGui::SetNextWindowPos(ImVec2(l_MessagePaddingX, io.DisplaySize.y - l_MessagePaddingY), ImGuiCond_Always, ImVec2(0.0f, 1.0f));
        break;
    case 1: // left top
        ImGui::SetNextWindowPos(ImVec2(l_MessagePaddingX, l_MessagePaddingY), ImGuiCond_Always, ImVec2(0.0f, 0.0f));
        break;
    case 2: // right top
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x - l_MessagePaddingX, l_MessagePaddingY), ImGuiCond_Always, ImVec2(1.0f, 0));
        break;
    case 3: // right bottom
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x - l_MessagePaddingX, io.DisplaySize.y - l_MessagePaddingY), ImGuiCond_Always, ImVec2(1.0f, 1.0f));
        break;
    }

    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(l_BackgroundRed, l_BackgroundGreen, l_BackgroundBlue, l_BackgroundAlpha));
    ImGui::PushStyleColor(ImGuiCol_Text,     ImVec4(l_TextRed, l_TextGreen, l_TextBlue, l_TextAlpha));

    ImGui::Begin("Message", nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoFocusOnAppearing);
    ImGui::Text("%s", l_Message.c_str());
    ImGui::End();

    ImGui::PopStyleColor(2);
}

void OnScreenDisplayRender(void)
{
    std::lock_guard lock(l_Mutex);
    if (l_Vulkan || !l_Initialized)
        return;
    const auto graphics = CoreLuaGetGraphics();
    const bool message = message_visible();
    if (!graphics && !message)
        return;

    ImGui_ImplOpenGL3_NewFrame();
    ImGui::NewFrame();
    if (message)
        draw_message();
    if (graphics)
        draw_lua_graphics(graphics, ImGui::GetIO().DisplaySize);

    ImGui::Render();

    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
}

void OnScreenDisplayPause(void)
{
    std::lock_guard lock(l_Mutex);
    l_RenderingPaused = true;
}

void OnScreenDisplayResume(void)
{
    std::lock_guard lock(l_Mutex);
    l_RenderingPaused = false;
}
