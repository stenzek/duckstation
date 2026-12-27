// SPDX-FileCopyrightText: 2019-2025 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "displaywidget.h"
#include "mainwindow.h"
#include "qthost.h"
#include "qtutils.h"
#include "qtwindowinfo.h"

#include "core/core.h"
#include "core/fullscreenui.h"
#include "core/settings.h"

#include "util/imgui_manager.h"
#include "util/input_manager.h"

#include "common/assert.h"
#include "common/bitutils.h"
#include "common/log.h"

#include <QtCore/QDebug>
#include <QtGui/QGuiApplication>
#include <QtGui/QKeyEvent>
#include <QtGui/QScreen>
#include <QtGui/QWindow>
#include <QtGui/QWindowStateChangeEvent>
#include <QtWidgets/QStyle>
#include <cmath>

#include "moc_displaywidget.cpp"

#if !defined(_WIN32) && !defined(APPLE)
#include <qpa/qplatformnativeinterface.h>
#endif

#ifdef _WIN32
#include "common/windows_headers.h"
#elifdef __linux__
#include <xcb/xcb.h>
#endif

using namespace Qt::StringLiterals;

LOG_CHANNEL(Host);

DisplayWidget::DisplayWidget(QWidget* parent) : QWidget(parent)
{
  // We want a native window for both D3D and OpenGL.
  setAutoFillBackground(false);
  setAttribute(Qt::WA_NativeWindow, true);
  setAttribute(Qt::WA_DontCreateNativeAncestors, true);
  setAttribute(Qt::WA_NoSystemBackground, true);
  setAttribute(Qt::WA_PaintOnScreen, true);
  setAttribute(Qt::WA_KeyCompression, false);
  setFocusPolicy(Qt::StrongFocus);
  setMouseTracking(true);

#if defined(_WIN32) || defined(__linux__)
  connect(qApp, &QGuiApplication::applicationStateChanged, this, &DisplayWidget::onApplicationStateChanged);
#endif
}

DisplayWidget::~DisplayWidget()
{
  if (m_relative_mouse_enabled)
    updateRelativeMode(false);
}

void DisplayWidget::connectScreenChangedEvent()
{
  DebugAssert(!m_screen_change_registered);

  QWidget* parent_widget = qobject_cast<QWidget*>(parent());
  if (!parent_widget)
    parent_widget = this;
  QWindow* parent_window_handle = parent_widget->windowHandle();
  if (parent_window_handle)
    connect(parent_window_handle, &QWindow::screenChanged, this, &DisplayWidget::onScreenChanged);

  m_screen_change_registered = true;
  connectScreenRefreshRateChangedEvent();
}

void DisplayWidget::connectScreenRefreshRateChangedEvent()
{
  if (m_screen_refresh_rate_changed_connection)
  {
    disconnect(m_screen_refresh_rate_changed_connection);
    m_screen_refresh_rate_changed_connection = {};
  }

  if (QScreen* const widget_screen = screen())
  {
    m_screen_refresh_rate_changed_connection =
      connect(widget_screen, &QScreen::refreshRateChanged, this, &DisplayWidget::onScreenRefreshRateChanged);
  }
}

void DisplayWidget::onScreenChanged()
{
  connectScreenRefreshRateChangedEvent();
  checkForSizeChange(true);
}

void DisplayWidget::onScreenRefreshRateChanged()
{
  checkForSizeChange(true);
}

const std::optional<WindowInfo>& DisplayWidget::getWindowInfo(RenderAPI render_api, Error* error)
{
  if (!m_window_info.has_value())
  {
    m_window_info = QtUtils::GetWindowInfoForWidget(this, render_api, error);

    if (m_window_info.has_value() && !m_screen_change_registered)
      connectScreenChangedEvent();
  }

  m_render_api = m_window_info.has_value() ? render_api : RenderAPI::None;
  return m_window_info;
}

void DisplayWidget::clearWindowInfo()
{
  m_render_api = RenderAPI::None;
  m_window_info.reset();
}

void DisplayWidget::setIgnoreDoubleClick(bool enabled)
{
  m_ignore_double_click = enabled;
}

void DisplayWidget::checkForSizeChange(bool update_refresh_rate)
{
  if (!m_window_info.has_value())
  {
    DEV_LOG("Ignoring display widget size change to Qt {}x{} without window info", width(), height());
    return;
  }

  // avoid spamming resize events for paint events (sent on move on windows)
  const u16 prev_width = m_window_info->surface_width;
  const u16 prev_height = m_window_info->surface_height;
  const float prev_scale = m_window_info->surface_scale;
  const float prev_refresh_rate = m_window_info->surface_refresh_rate;

  QtUtils::UpdateSurfaceSize(this, m_render_api, &m_window_info.value());

  if (update_refresh_rate)
    QtUtils::UpdateSurfaceRefreshRate(this, &m_window_info.value());

  if (prev_width != m_window_info->surface_width || prev_height != m_window_info->surface_height ||
      prev_scale != m_window_info->surface_scale || prev_refresh_rate != m_window_info->surface_refresh_rate)
  {
    DEV_LOG("Display widget resized to {}x{} (Qt {}x{}) DPR={}", m_window_info->surface_width,
            m_window_info->surface_height, width(), height(), m_window_info->surface_scale);
    emit windowResizedEvent(m_window_info->surface_width, m_window_info->surface_height, m_window_info->surface_scale,
                            m_window_info->surface_refresh_rate);
  }

  updateCenterPos();
}

#ifndef __APPLE__

void DisplayWidget::updateRelativeMode(bool enabled)
{
  // Relative mode remains enabled while capture is temporarily inactive because another top-level window has focus.
  const bool request_changed = (m_relative_mouse_enabled != enabled);
  if (request_changed)
  {
    if (enabled)
    {
      connect(qApp, &QGuiApplication::focusWindowChanged, this, &DisplayWidget::onFocusWindowChanged);
      m_relative_mouse_enabled = true;
    }
    else
    {
      disconnect(qApp, &QGuiApplication::focusWindowChanged, this, &DisplayWidget::onFocusWindowChanged);
    }
  }

  const bool activate = enabled && window()->isActiveWindow();
#ifdef _WIN32
  // prefer ClipCursor() over warping movement when we're using raw input
  const bool clip_cursor = activate && InputManager::IsUsingRawInput();
  if (m_relative_mouse_active == activate && m_clip_mouse_enabled == clip_cursor)
  {
    m_relative_mouse_enabled = enabled;
    return;
  }

  INFO_LOG("updateRelativeMode(): enabled={}, active={}, clip={}", enabled, activate, clip_cursor);

  if (!clip_cursor && m_clip_mouse_enabled)
  {
    m_clip_mouse_enabled = false;
    ClipCursor(nullptr);
  }
#else
  if (m_relative_mouse_active == activate)
  {
    m_relative_mouse_enabled = enabled;
    return;
  }

  INFO_LOG("updateRelativeMode(): enabled={}, relative={}", enabled, activate);
#endif

  if (activate)
  {
    m_relative_mouse_active = true;
#ifdef _WIN32
    m_clip_mouse_enabled = clip_cursor;
#endif
    m_relative_mouse_start_pos = QCursor::pos();
    updateCenterPos();
    grabMouse();
  }
  else if (m_relative_mouse_active)
  {
    QCursor::setPos(m_relative_mouse_start_pos);
    m_relative_mouse_active = false;

    // releaseMouse() clears Qt's grabber even if it's another widget, orphaning that widget's window grab.
    if (mouseGrabber() == this)
      releaseMouse();
  }

  m_relative_mouse_enabled = enabled;
}

#endif

void DisplayWidget::onFocusWindowChanged(QWindow* window)
{
  Q_UNUSED(window);
  updateRelativeMode(m_relative_mouse_enabled);
}

#if defined(_WIN32) || defined(__linux__)

void DisplayWidget::onApplicationStateChanged(Qt::ApplicationState state)
{
  // Releases for keys held when the application loses focus go to other applications, and keyboard binds are cleared.
  if (state != Qt::ApplicationActive)
    m_pressed_keys.clear();
}

#endif

void DisplayWidget::updateCursor(bool hidden)
{
  if (m_cursor_hidden == hidden)
    return;

  m_cursor_hidden = hidden;
  if (hidden)
  {
    DEV_LOG("updateCursor(): Cursor is now hidden");
    setCursor(Qt::BlankCursor);
  }
  else
  {
    DEV_LOG("updateCursor(): Cursor is now shown");
    unsetCursor();
  }
}

void DisplayWidget::handleCloseEvent(QCloseEvent* event)
{
  event->ignore();

  // Closing the separate widget will either cancel the close, or trigger shutdown.
  // In the latter case, it's going to destroy us, so don't let Qt do it first.
  // Treat a close event while fullscreen as an exit, that way ALT+F4 closes DuckStation,
  // rather than just the game.
  if ((QtHost::IsSystemValidOrStarting() || QtHost::IsFullscreenUIStarted()) && !isActuallyFullscreen())
  {
    QMetaObject::invokeMethod(g_main_window, &MainWindow::requestShutdown, Qt::QueuedConnection, true, true, false,
                              true, true, true, MainWindow::ExitAction::None);
  }
  else
  {
    QMetaObject::invokeMethod(g_main_window, &MainWindow::requestExit, Qt::QueuedConnection, true);
  }
}

void DisplayWidget::destroy()
{
  m_destroying = true;

  // Release before the replacement widget grabs, otherwise our deferred release clears its grab.
  if (m_relative_mouse_enabled)
    updateRelativeMode(false);

#ifdef __APPLE__
  // See Qt documentation, entire application is in full screen state, and the main
  // window will get reopened fullscreen instead of windowed if we don't close the
  // fullscreen window first.
  if (isActuallyFullscreen())
    close();
#endif
  deleteLater();
}

#ifdef _WIN32

void DisplayWidget::updateWindowRoundedCornerState()
{
  // Only applies to top-level windows (i.e. not render-to-main-window).
  if (!isWindow())
    return;

  // We only need to change this if the user toggled the option, or we're on the win11 theme.
  std::optional<bool> wanted_value;
  const bool is_fullscreen = isFullScreen();
  if (style()->name() == u"windows11"_s)
  {
    // windows11 theme explicitly enables/disables rounding.
    wanted_value = (!is_fullscreen && !QtHost::AreWindowRoundedCornersDisabled());
  }
  else
  {
    // leave value alone unless we explicitly disabled rounding
    if (QtHost::AreWindowRoundedCornersDisabled())
      wanted_value = false;
  }

  QtUtils::SetWindowRoundedCornerState(this, wanted_value);
}

#endif

bool DisplayWidget::isActuallyFullscreen() const
{
  // I hate you QtWayland... have to check the parent, not ourselves.
  QWidget* container = qobject_cast<QWidget*>(parent());
  return container ? container->isFullScreen() : isFullScreen();
}

void DisplayWidget::updateCenterPos()
{
#ifdef _WIN32
  if (m_clip_mouse_enabled)
  {
    RECT rc;
    if (GetWindowRect(reinterpret_cast<HWND>(winId()), &rc))
      ClipCursor(&rc);
  }
  else if (m_relative_mouse_active)
  {
    RECT rc;
    if (GetWindowRect(reinterpret_cast<HWND>(winId()), &rc))
    {
      m_relative_mouse_center_pos.setX(((rc.right - rc.left) / 2) + rc.left);
      m_relative_mouse_center_pos.setY(((rc.bottom - rc.top) / 2) + rc.top);
      SetCursorPos(m_relative_mouse_center_pos.x(), m_relative_mouse_center_pos.y());
    }
  }
#elif defined(__APPLE__)
  // Relative movement is supplied by the native event filter without repeatedly warping the cursor.
#else
  if (m_relative_mouse_active)
  {
    // we do a round trip here because these coordinates are dpi-unscaled
    m_relative_mouse_center_pos = mapToGlobal(QPoint((width() + 1) / 2, (height() + 1) / 2));
    QCursor::setPos(m_relative_mouse_center_pos);
    m_relative_mouse_center_pos = QCursor::pos();
  }
#endif
}

QPaintEngine* DisplayWidget::paintEngine() const
{
  return nullptr;
}

bool DisplayWidget::event(QEvent* event)
{
  switch (event->type())
  {
    case QEvent::KeyPress:
    case QEvent::KeyRelease:
    {
      const QKeyEvent* key_event = static_cast<QKeyEvent*>(event);

      if (ImGuiManager::WantsTextInput() && key_event->type() == QEvent::KeyPress)
      {
        // Don't forward backspace characters. We send the backspace as a normal key event,
        // so if we send the character too, it double-deletes.
        QString text(key_event->text());
        text.remove(QChar('\b'));
        if (!text.isEmpty())
          emit windowTextEntered(text);
      }

      if (key_event->isAutoRepeat())
        return true;

      const std::optional<u32> key = QtUtils::KeyEventToCode(key_event);
      if (!key.has_value())
        return true;

      const bool pressed = (key_event->type() == QEvent::KeyPress);

#if defined(_WIN32) || defined(__linux__)
      // Some repeated presses are not flagged as auto-repeat, so drop presses for keys which are already held.
      // On Windows, Qt reports the next repeat as a new press when the modifiers change while a key is held.
      // On X11, we enable detectable auto-repeat, and Qt only flags repeats when there is a release before them.
      const auto it = std::find(m_pressed_keys.begin(), m_pressed_keys.end(), key.value());
      if (it != m_pressed_keys.end())
      {
        if (pressed)
          return true;
        else
          m_pressed_keys.erase(it);
      }
      else if (pressed)
      {
        m_pressed_keys.push_back(key.value());
      }
#endif

      emit windowKeyEvent(key.value(), pressed);

      return true;
    }

    case QEvent::MouseMove:
    {
      if (!m_relative_mouse_active)
      {
        const float surface_scale =
          m_window_info.has_value() ? m_window_info->surface_scale : static_cast<float>(devicePixelRatio());
        const QPoint mouse_pos = static_cast<QMouseEvent*>(event)->pos();
        const float scaled_x = static_cast<float>(mouse_pos.x()) * surface_scale;
        const float scaled_y = static_cast<float>(mouse_pos.y()) * surface_scale;
        emit windowMouseMoveAbsoluteEvent(scaled_x, scaled_y);
      }
      else
      {
        // On macos, relative movement is emitted directly from the native event filter.
#ifndef __APPLE__
        // On windows, we use winapi here. The reason being that the coordinates in QCursor
        // are un-dpi-scaled, so we lose precision at higher desktop scalings.
        float dx = 0.0f, dy = 0.0f;
#ifndef _WIN32
        const QPoint mouse_pos = QCursor::pos();
        if (mouse_pos != m_relative_mouse_center_pos)
        {
          dx = static_cast<float>(mouse_pos.x() - m_relative_mouse_center_pos.x());
          dy = static_cast<float>(mouse_pos.y() - m_relative_mouse_center_pos.y());
          QCursor::setPos(m_relative_mouse_center_pos);
        }
#else
        POINT mouse_pos;
        if (GetCursorPos(&mouse_pos))
        {
          dx = static_cast<float>(mouse_pos.x - m_relative_mouse_center_pos.x());
          dy = static_cast<float>(mouse_pos.y - m_relative_mouse_center_pos.y());
          SetCursorPos(m_relative_mouse_center_pos.x(), m_relative_mouse_center_pos.y());
        }
#endif // _WIN32

        if ((dx != 0.0f || dy != 0.0f) && !InputManager::IsUsingRawInput())
          emit windowMouseMoveRelativeEvent(dx, dy);
#endif // __APPLE__
      }

      return true;
    }

    case QEvent::MouseButtonPress:
    case QEvent::MouseButtonRelease:
    {
      if (!m_relative_mouse_active || !InputManager::IsUsingRawInput())
      {
        const u32 button_index = CountTrailingZeros(static_cast<u32>(static_cast<const QMouseEvent*>(event)->button()));
        emit windowMouseButtonEvent(static_cast<int>(button_index), event->type() != QEvent::MouseButtonRelease);
      }

      return true;
    }

    case QEvent::MouseButtonDblClick:
    {
      // we don't get press events for double-click, the dblclick event is substituted instead
      if (!m_relative_mouse_active || !InputManager::IsUsingRawInput())
      {
        const u32 button_index = CountTrailingZeros(static_cast<u32>(static_cast<const QMouseEvent*>(event)->button()));
        emit windowMouseButtonEvent(static_cast<int>(button_index), true);
      }

      // don't toggle fullscreen when we're bound.. that wouldn't end well.
      if (static_cast<const QMouseEvent*>(event)->button() == Qt::LeftButton && QtHost::IsSystemValid() &&
          ((!QtHost::IsSystemPaused() && !m_relative_mouse_active && !m_ignore_double_click) ||
           (QtHost::IsSystemPaused() && !ImGuiManager::WantsMouseInput())) &&
          Core::GetBoolSettingValue(Settings::INTERFACE_SECTION_NAME, "DoubleClickTogglesFullscreen", true))
      {
        g_core_thread->toggleFullscreen();

        // when swapping fullscreen, the window is going to get recreated, and we won't get the release event.
        // therefore we need to trigger it here instead, otherwise it gets lost and imgui is confused.
        // skip this if we're not running on wankland or using render-to-main, since the window is preserved.
        if (QtHost::IsDisplayWidgetContainerNeeded() || g_main_window->canRenderToMainWindow())
          Host::RunOnCoreThread(&ImGuiManager::ClearMouseButtonState);
      }

      return true;
    }

    case QEvent::Wheel:
    {
      const QWheelEvent* wheel_event = static_cast<QWheelEvent*>(event);
      const QPoint angle_delta = wheel_event->angleDelta();
      const float dx = static_cast<float>(angle_delta.x()) / static_cast<float>(QWheelEvent::DefaultDeltasPerStep);
      const float dy = (static_cast<float>(angle_delta.y()) / static_cast<float>(QWheelEvent::DefaultDeltasPerStep)) *
                       static_cast<float>(QApplication::wheelScrollLines());
      emit windowMouseWheelEvent(dx, dy);
      return true;
    }

    case QEvent::Show:
    {
#if defined(_WIN32)
      // Thankfully this executes after the event filter, where the bug is.
      updateWindowRoundedCornerState();
#endif
    }
      [[fallthrough]];

    case QEvent::Resize:
    case QEvent::DevicePixelRatioChange:
    {
      QWidget::event(event);

      checkForSizeChange(false);
      return true;
    }

    case QEvent::Move:
    {
      QWidget::event(event);

      updateCenterPos();
      return true;
    }

    case QEvent::Close:
    {
      if (m_destroying)
        return QWidget::event(event);

      handleCloseEvent(static_cast<QCloseEvent*>(event));
      return true;
    }

    case QEvent::Paint:
      return true;

    case QEvent::WindowStateChange:
    {
      QWidget::event(event);

      const QWindowStateChangeEvent* ws_event = static_cast<const QWindowStateChangeEvent*>(event);
      if (ws_event->oldState() & Qt::WindowMinimized)
      {
        // The client area is 0x0 while minimized, and Qt doesn't send a resize on restore if its size didn't change.
        checkForSizeChange(false);
        emit windowRestoredEvent();
      }

#if defined(_WIN32)
      // Work around incorrect rounded windows11 theme bug.
      if ((ws_event->oldState() ^ windowState()) & Qt::WindowFullScreen)
        updateWindowRoundedCornerState();
#elif defined(__APPLE__)
      // On MacOS, the user can "cancel" fullscreen by unmaximizing the window.
      if (ws_event->oldState() & Qt::WindowFullScreen && !(windowState() & Qt::WindowFullScreen))
        g_core_thread->setFullscreen(false);
#endif

      return true;
    }

    case QEvent::WinIdChange:
    {
      QWidget::event(event);

      if (m_window_info.has_value())
      {
        ERROR_LOG("Window ID changed while we had a valid WindowInfo. This is NOT expected, please report.");
        clearWindowInfo();
      }

      return true;
    }

    default:
      return QWidget::event(event);
  }
}

#ifdef __linux__

bool DisplayWidget::nativeEvent(const QByteArray& event_type, void* message, qintptr* result)
{
  // On X11, the window info has the server's size, see QtUtils::UpdateSurfaceSize(). The window manager can change it
  // at any time, e.g. some time after leaving fullscreen. Qt doesn't send a resize event if its own size doesn't
  // change, because it already assumed the new size, or it rounds to the same logical size with fractional scaling.
  if (event_type == "xcb_generic_event_t"_ba &&
      (static_cast<const xcb_generic_event_t*>(message)->response_type & 0x7f) == XCB_CONFIGURE_NOTIFY)
  {
    const xcb_configure_notify_event_t* const ev = static_cast<const xcb_configure_notify_event_t*>(message);
    if (m_window_info.has_value() &&
        (ev->width != m_window_info->surface_width || ev->height != m_window_info->surface_height))
    {
      DEV_LOG("X11 window resized to {}x{}", ev->width, ev->height);
      m_window_info->surface_width = ev->width;
      m_window_info->surface_height = ev->height;
      emit windowResizedEvent(m_window_info->surface_width, m_window_info->surface_height, m_window_info->surface_scale,
                              m_window_info->surface_refresh_rate);
    }
  }

  return QWidget::nativeEvent(event_type, message, result);
}

#endif // __linux__

DisplayContainer::DisplayContainer() : QStackedWidget(nullptr)
{
}

DisplayContainer::~DisplayContainer() = default;

void DisplayContainer::setDisplayWidget(DisplayWidget* widget)
{
  Assert(!m_display_widget);
  m_display_widget = widget;
  addWidget(widget);
}

DisplayWidget* DisplayContainer::removeDisplayWidget()
{
  DisplayWidget* widget = m_display_widget;
  Assert(widget);
  m_display_widget = nullptr;
  removeWidget(widget);
  return widget;
}

bool DisplayContainer::event(QEvent* event)
{
  if (event->type() == QEvent::Close && m_display_widget)
  {
    m_display_widget->handleCloseEvent(static_cast<QCloseEvent*>(event));
    return true;
  }

  const bool res = QStackedWidget::event(event);
  if (!m_display_widget)
    return res;

  switch (event->type())
  {
    case QEvent::WindowStateChange:
    {
      if (static_cast<QWindowStateChangeEvent*>(event)->oldState() & Qt::WindowMinimized)
      {
        m_display_widget->checkForSizeChange(false);
        emit m_display_widget->windowRestoredEvent();
      }
    }
    break;

    default:
      break;
  }

  return res;
}

AuxiliaryDisplayWidget::AuxiliaryDisplayWidget(QWidget* parent, u32 width, u32 height, const QString& title,
                                               void* userdata)
  : QWidget(parent), m_userdata(userdata)
{
  // We want a native window for both D3D and OpenGL.
  setAutoFillBackground(false);
  setAttribute(Qt::WA_NativeWindow, true);
  setAttribute(Qt::WA_DontCreateNativeAncestors, true);
  setAttribute(Qt::WA_NoSystemBackground, true);
  setAttribute(Qt::WA_PaintOnScreen, true);
  setAttribute(Qt::WA_KeyCompression, false);
  setFocusPolicy(Qt::StrongFocus);
  setMouseTracking(true);
  setWindowTitle(title);
  resize(width, height);
}

AuxiliaryDisplayWidget::~AuxiliaryDisplayWidget() = default;

QPaintEngine* AuxiliaryDisplayWidget::paintEngine() const
{
  return nullptr;
}

const std::optional<WindowInfo>& AuxiliaryDisplayWidget::getWindowInfo(RenderAPI render_api, Error* error)
{
  if (!m_window_info.has_value())
    m_window_info = QtUtils::GetWindowInfoForWidget(this, render_api, error);

  m_render_api = m_window_info.has_value() ? render_api : RenderAPI::None;
  return m_window_info;
}

void AuxiliaryDisplayWidget::checkForSizeChange()
{
  if (!m_window_info.has_value())
    return;

  // avoid spamming resize events for paint events (sent on move on windows)
  const u16 prev_width = m_window_info->surface_width;
  const u16 prev_height = m_window_info->surface_height;
  const float prev_scale = m_window_info->surface_scale;
  QtUtils::UpdateSurfaceSize(this, m_render_api, &m_window_info.value());
  if (prev_width != m_window_info->surface_width || prev_height != m_window_info->surface_height ||
      prev_scale != m_window_info->surface_scale)
  {
    DEV_LOG("Auxiliary display widget resized to {}x{} (Qt {}x{}) DPR={}", m_window_info->surface_width,
            m_window_info->surface_height, width(), height(), m_window_info->surface_scale);

    g_core_thread->queueAuxiliaryRenderWindowInputEvent(
      m_userdata, Host::AuxiliaryRenderWindowEvent::Resized,
      Host::AuxiliaryRenderWindowEventParam{.uint_param = static_cast<u32>(m_window_info->surface_width)},
      Host::AuxiliaryRenderWindowEventParam{.uint_param = static_cast<u32>(m_window_info->surface_height)},
      Host::AuxiliaryRenderWindowEventParam{.float_param = static_cast<float>(m_window_info->surface_scale)});
  }
}

bool AuxiliaryDisplayWidget::event(QEvent* event)
{
  const QEvent::Type type = event->type();
  switch (type)
  {
    case QEvent::KeyPress:
    case QEvent::KeyRelease:
    {
      const QKeyEvent* key_event = static_cast<const QKeyEvent*>(event);

      if (type == QEvent::KeyPress)
      {
        // note this won't work for emojis.. deal with that if it's ever needed
        for (const QChar& ch : key_event->text())
        {
          // Don't forward backspace characters. We send the backspace as a normal key event,
          // so if we send the character too, it double-deletes.
          if (ch == QChar('\b'))
            break;

          g_core_thread->queueAuxiliaryRenderWindowInputEvent(
            m_userdata, Host::AuxiliaryRenderWindowEvent::TextEntered,
            Host::AuxiliaryRenderWindowEventParam{.uint_param = static_cast<u32>(ch.unicode())}, {}, {});
        }
      }

      if (key_event->isAutoRepeat())
        return true;

      g_core_thread->queueAuxiliaryRenderWindowInputEvent(
        m_userdata,
        (type == QEvent::KeyPress) ? Host::AuxiliaryRenderWindowEvent::KeyPressed :
                                     Host::AuxiliaryRenderWindowEvent::KeyReleased,
        Host::AuxiliaryRenderWindowEventParam{.uint_param = static_cast<u32>(key_event->key())}, {}, {});

      return true;
    }

    case QEvent::MouseMove:
    {
      const QPoint mouse_pos = static_cast<QMouseEvent*>(event)->pos();
      const float surface_scale =
        m_window_info.has_value() ? m_window_info->surface_scale : static_cast<float>(devicePixelRatio());
      const float scaled_x = static_cast<float>(mouse_pos.x()) * surface_scale;
      const float scaled_y = static_cast<float>(mouse_pos.y()) * surface_scale;

      g_core_thread->queueAuxiliaryRenderWindowInputEvent(
        m_userdata, Host::AuxiliaryRenderWindowEvent::MouseMoved,
        Host::AuxiliaryRenderWindowEventParam{.float_param = scaled_x},
        Host::AuxiliaryRenderWindowEventParam{.float_param = scaled_y}, {});

      return true;
    }

    case QEvent::MouseButtonPress:
    case QEvent::MouseButtonDblClick:
    case QEvent::MouseButtonRelease:
    {
      const u32 button_index = CountTrailingZeros(static_cast<u32>(static_cast<const QMouseEvent*>(event)->button()));
      g_core_thread->queueAuxiliaryRenderWindowInputEvent(
        m_userdata,
        (type == QEvent::MouseButtonRelease) ? Host::AuxiliaryRenderWindowEvent::MouseReleased :
                                               Host::AuxiliaryRenderWindowEvent::MousePressed,
        Host::AuxiliaryRenderWindowEventParam{.uint_param = button_index},
        Host::AuxiliaryRenderWindowEventParam{.uint_param = BoolToUInt32(type == QEvent::MouseButtonRelease)}, {});

      return true;
    }

    case QEvent::Wheel:
    {
      const QWheelEvent* wheel_event = static_cast<QWheelEvent*>(event);
      const QPoint delta = wheel_event->angleDelta();
      if (delta.x() != 0 || delta.y())
      {
        g_core_thread->queueAuxiliaryRenderWindowInputEvent(
          m_userdata, Host::AuxiliaryRenderWindowEvent::MouseWheel,
          Host::AuxiliaryRenderWindowEventParam{.float_param = static_cast<float>(delta.x())},
          Host::AuxiliaryRenderWindowEventParam{.float_param = static_cast<float>(delta.y())}, {});
      }

      return true;
    }

    case QEvent::Close:
    {
      if (m_destroying)
        return QWidget::event(event);

      g_core_thread->queueAuxiliaryRenderWindowInputEvent(m_userdata, Host::AuxiliaryRenderWindowEvent::CloseRequest,
                                                          {}, {}, {});
      event->ignore();
      return true;
    }

    case QEvent::Show:
    case QEvent::Resize:
    case QEvent::DevicePixelRatioChange:
    {
      QWidget::event(event);

      checkForSizeChange();
      return true;
    }

    case QEvent::WinIdChange:
    {
      QWidget::event(event);

      if (m_window_info.has_value())
      {
        ERROR_LOG("Auxiliary display widget window ID changed while we had a valid WindowInfo. This is NOT expected, "
                  "please report.");
        m_window_info.reset();
      }

      return true;
    }

    case QEvent::Paint:
      return true;

    default:
      return QWidget::event(event);
  }
}

AuxiliaryDisplayWidget* AuxiliaryDisplayWidget::create(s32 pos_x, s32 pos_y, u32 width, u32 height,
                                                       const QString& title, const QString& icon_name, void* userdata)
{
  QStackedWidget* parent = nullptr;
  if (QtHost::IsDisplayWidgetContainerNeeded())
  {
    parent = new QStackedWidget(nullptr);
    parent->resize(width, height);
    parent->setWindowTitle(title);
  }

  AuxiliaryDisplayWidget* widget = new AuxiliaryDisplayWidget(parent, width, height, title, userdata);
  if (parent)
    parent->addWidget(widget);

  QWidget* window = parent ? static_cast<QWidget*>(parent) : static_cast<QWidget*>(widget);
  if (!icon_name.isEmpty())
  {
    if (const QIcon icon(icon_name); !icon.isNull())
      window->setWindowIcon(icon);
    else
      window->setWindowIcon(QtHost::GetAppIcon());
  }
  else
  {
    window->setWindowIcon(QtHost::GetAppIcon());
  }

  if (pos_x != std::numeric_limits<s32>::min() && pos_y != std::numeric_limits<s32>::min())
    window->move(pos_x, pos_y);

  window->show();
  return widget;
}

void AuxiliaryDisplayWidget::destroy()
{
  m_destroying = true;
  m_window_info.reset();

  QWidget* container = static_cast<QWidget*>(parent());
  if (!container)
    container = this;
  container->close();
  container->deleteLater();
}
