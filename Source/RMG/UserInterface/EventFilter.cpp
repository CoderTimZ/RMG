/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 *  Copyright (C) 2020-2026 Rosalie Wanders <rosalie@mailbox.org>
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License version 3.
 *  You should have received a copy of the GNU General Public License
 *  along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#include "EventFilter.hpp"
#include "OnScreenDisplay.hpp"
#include <RMG-Core/Lua.hpp>
#include <QWindow>
#include <QMouseEvent>
#include <cmath>

using namespace UserInterface;

EventFilter::EventFilter(QObject *parent) : QObject(parent)
{
}

EventFilter::~EventFilter(void)
{
}

bool EventFilter::eventFilter(QObject *object, QEvent *event)
{
    switch (event->type())
    {
    case QEvent::MouseMove:
    case QEvent::MouseButtonPress:
    case QEvent::MouseButtonDblClick:
    case QEvent::MouseButtonRelease:
        if (auto* window = qobject_cast<QWindow*>(object))
        {
            const auto* mouse = static_cast<QMouseEvent*>(event);
            const auto position = OnScreenDisplayLuaTransform(window->size()).inverted().map(mouse->position());
            CoreLuaSetMouse({int(std::floor(position.x())), int(std::floor(position.y())),
                             mouse->buttons().testFlag(Qt::LeftButton), mouse->buttons().testFlag(Qt::RightButton),
                             mouse->buttons().testFlag(Qt::MiddleButton)});
        }
        break;
    case QEvent::Leave:
    case QEvent::FocusOut:
        if (qobject_cast<QWindow*>(object))
            CoreLuaSetMouse({});
        break;
    case QEvent::Type::KeyPress:
        emit this->on_EventFilter_KeyPressed(static_cast<QKeyEvent*>(event));
        return true;
    case QEvent::Type::Drop:
        emit this->on_EventFilter_FileDropped(static_cast<QDropEvent*>(event));
        return true;
    case QEvent::Type::KeyRelease:
        emit this->on_EventFilter_KeyReleased(static_cast<QKeyEvent*>(event));
        return true;
    default:
        break;
    }

    return QObject::eventFilter(object, event);
}
