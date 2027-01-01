// SPDX-FileCopyrightText: 2019-2025 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "mainwindow.h"
#include "aboutdialog.h"
#include "achievementlogindialog.h"
#include "autoupdaterdialog.h"
#include "controllersettingswindow.h"
#include "coverdownloadwindow.h"
#include "debuggerwindow.h"
#include "displaywidget.h"
#include "gamelistsettingswidget.h"
#include "gamelistwidget.h"
#include "iconlabel.h"
#include "interfacesettingswidget.h"
#include "isobrowserwindow.h"
#include "logwindow.h"
#include "memorycardeditorwindow.h"
#include "memoryeditorwindow.h"
#include "memoryscannerwindow.h"
#include "qthost.h"
#include "qtprogresscallback.h"
#include "qtutils.h"
#include "qtwindowinfo.h"
#include "roundedprogressbar.h"
#include "selectdiscdialog.h"
#include "settingswindow.h"
#include "settingwidgetbinder.h"

#include "core/achievements.h"
#include "core/cheats.h"
#include "core/core.h"
#include "core/game_list.h"
#include "core/host.h"
#include "core/memory_card.h"
#include "core/settings.h"
#include "core/system.h"

#include "util/cd_image.h"
#include "util/gpu_device.h"
#include "util/http_cache.h"
#include "util/media_capture.h"
#include "util/translation.h"

#include "common/assert.h"
#include "common/error.h"
#include "common/file_system.h"
#include "common/log.h"
#include "common/path.h"
#include "common/string_util.h"

#include <QtCore/QDeadlineTimer>
#include <QtCore/QDebug>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QMimeData>
#include <QtCore/QUrl>
#include <QtGui/QActionGroup>
#include <QtGui/QCursor>
#include <QtGui/QGuiApplication>
#include <QtGui/QShortcut>
#include <QtGui/QWindow>
#include <QtGui/QWindowStateChangeEvent>
#include <QtWidgets/QFileDialog>
#include <QtWidgets/QInputDialog>
#include <QtWidgets/QStyleFactory>
#include <cmath>

#include "moc_mainwindow.cpp"

using namespace Qt::StringLiterals;

LOG_CHANNEL(Host);

static constexpr std::array<std::pair<Qt::ToolBarArea, const char*>, 4> s_toolbar_areas = {{
  {Qt::TopToolBarArea, QT_TRANSLATE_NOOP("MainWindow", "Top")},
  {Qt::BottomToolBarArea, QT_TRANSLATE_NOOP("MainWindow", "Bottom")},
  {Qt::LeftToolBarArea, QT_TRANSLATE_NOOP("MainWindow", "Left")},
  {Qt::RightToolBarArea, QT_TRANSLATE_NOOP("MainWindow", "Right")},
}};

static constexpr std::pair<const char*, QAction * Ui::MainWindow::*> s_toolbar_actions[] = {
  {"StartFile", &Ui::MainWindow::actionStartFile},
  {"StartBIOS", &Ui::MainWindow::actionStartBios},
  {"StartDisc", &Ui::MainWindow::actionStartDisc},
  {"FullscreenUI", &Ui::MainWindow::actionToolbarStartFullscreenUI},
  {nullptr, nullptr},
  {"PowerOff", &Ui::MainWindow::actionCloseGame},
  {"PowerOffWithoutSaving", &Ui::MainWindow::actionCloseGameWithoutSaving},
  {"Reset", &Ui::MainWindow::actionRestartGame},
  {"Pause", &Ui::MainWindow::actionPause},
  {"ChangeDisc", &Ui::MainWindow::actionChangeDisc},
  {"Cheats", &Ui::MainWindow::actionToolbarCheats},
  {"Screenshot", &Ui::MainWindow::actionScreenshot},
  {"MediaCapture", &Ui::MainWindow::actionMediaCapture},
  {nullptr, nullptr},
  {"LoadState", &Ui::MainWindow::actionLoadState},
  {"SaveState", &Ui::MainWindow::actionSaveState},
  {nullptr, nullptr},
  {"Debugger", &Ui::MainWindow::actionCPUDebugger},
  {"MemoryScanner", &Ui::MainWindow::actionMemoryScanner},
  {"MemoryEditor", &Ui::MainWindow::actionMemoryEditor},
  {nullptr, nullptr},
  {"Fullscreen", &Ui::MainWindow::actionFullscreen},
  {"Settings", &Ui::MainWindow::actionToolbarSettings},
  {"ControllerSettings", &Ui::MainWindow::actionControllerSettings},
  {"ControllerPresets", &Ui::MainWindow::actionControllerProfiles},
  {nullptr, nullptr},
  {"Exit", &Ui::MainWindow::actionExit},
};

static constexpr const char* DEFAULT_TOOLBAR_ACTIONS =
  "StartFile,StartBIOS,FullscreenUI,PowerOff,Reset,Pause,ChangeDisc,Screenshot,LoadState,SaveState,Fullscreen,Settings,"
  "ControllerSettings";

static constexpr char DISC_IMAGE_FILTER[] = QT_TRANSLATE_NOOP(
  "MainWindow", "All File Types (*.bin *.img *.iso *.cue *.chd *.cpe *.ecm *.mds *.pbp *.ccd *.elf *.exe *.psexe "
                "*.ps-exe *.psx *.psf *.minipsf *.m3u *.psxgpu);;Single-Track Raw Images (*.bin *.img *.iso);;Cue "
                "Sheets (*.cue);;MAME CHD Images (*.chd);;Error Code Modeler Images (*.ecm);;Media Descriptor Sidecar "
                "Images (*.mds);;CloneCD Images (*.ccd);;PlayStation EBOOTs (*.pbp *.PBP);;PlayStation Executables "
                "(*.cpe *.elf *.exe *.psexe *.ps-exe, *.psx);;Portable Sound Format Files (*.psf *.minipsf);;Playlists "
                "(*.m3u);;PSX GPU Dumps (*.psxgpu *.psxgpu.zst *.psxgpu.xz)");

static constexpr char IMAGE_FILTER[] = QT_TRANSLATE_NOOP("MainWindow", "Images (*.jpg *.jpeg *.png *.webp)");

MainWindow* g_main_window = nullptr;

// UI thread VM validity.
namespace {
struct MainWindowLocals
{
  QString current_game_title;
  QString current_game_serial;
  QString current_game_path;
  QString current_exe_override;
  QIcon current_game_icon;
  GameHash current_game_hash;
  std::optional<std::time_t> undo_state_timestamp;
  std::atomic_uint32_t system_locked{false};
  bool system_starting = false;
  bool system_valid = false;
  bool system_paused = false;
  bool achievements_hardcore_mode = false;
  bool fullscreen_ui_started = false;

#ifdef _WIN32
  bool disable_window_rounded_corners = false;
#endif
};
} // namespace

ALIGN_TO_CACHE_LINE static MainWindowLocals s_locals;

bool QtHost::IsSystemPaused()
{
  return s_locals.system_paused;
}

bool QtHost::IsSystemValid()
{
  return s_locals.system_valid;
}

bool QtHost::IsSystemValidOrStarting()
{
  return (s_locals.system_starting || s_locals.system_valid);
}

bool QtHost::IsFullscreenUIStarted()
{
  return s_locals.fullscreen_ui_started;
}

const QString& QtHost::GetCurrentGameTitle()
{
  return s_locals.current_game_title;
}

const QString& QtHost::GetCurrentGameSerial()
{
  return s_locals.current_game_serial;
}

const QString& QtHost::GetCurrentGamePath()
{
  return s_locals.current_game_path;
}

const QString& QtHost::GetCurrentExeOverride()
{
  return s_locals.current_exe_override;
}

GameHash QtHost::GetCurrentGameHash()
{
  return s_locals.current_game_hash;
}

#ifdef _WIN32

bool QtHost::AreWindowRoundedCornersDisabled()
{
  return s_locals.disable_window_rounded_corners;
}

#endif

MainWindow::MainWindow() : QMainWindow(nullptr)
{
  Assert(!g_main_window);
  g_main_window = this;
  initialize();
}

MainWindow::~MainWindow()
{
  Assert(!m_display_widget);
  Assert(!m_debugger_window);
  cancelGameListRefresh();

  // we compare here, since recreate destroys the window later
  if (g_main_window == this)
    g_main_window = nullptr;
}

void MainWindow::initialize()
{
  m_ui.setupUi(this);
  setupAdditionalUi();
  updateToolbarActions();
  updateToolbarIconStyle();
  updateToolbarArea();
  updateEmulationActions();
  updateMediaCaptureActions(MediaCaptureMode::MaxCount);
  updateWindowTitle();
  connectSignals();

  switchToGameListView();
}

QMenu* MainWindow::createPopupMenu()
{
  return nullptr;
}

void MainWindow::reportError(const QString& title, const QString& message)
{
  QtUtils::AsyncMessageBox(this, QMessageBox::Critical, title, message);
}

void MainWindow::onStatusMessage(const QString& message)
{
  // display as OSD message if fullscreen
  if (isRenderingFullscreen())
    Host::AddOSDMessage(OSDMessageType::Info, message.toStdString());
  else
    m_ui.statusBar->showMessage(message);
}

std::optional<WindowInfo> MainWindow::acquireRenderWindow(RenderAPI render_api, bool fullscreen,
                                                          bool exclusive_fullscreen, Error* error)
{
  const bool render_to_main =
    canRenderToMainWindow() && !fullscreen && (s_locals.system_locked.load(std::memory_order_relaxed) == 0);

  DEV_LOG("acquireRenderWindow() fullscreen={} exclusive_fullscreen={}, render_to_main={}", fullscreen,
          exclusive_fullscreen, render_to_main);

  QWidget* const container = getDisplayContainer();
  const bool is_fullscreen = isRenderingFullscreen();
  const bool is_rendering_to_main = isRenderingToMain();

  // Always update exclusive fullscreen state, it controls main window visibility
  m_exclusive_fullscreen_requested = exclusive_fullscreen;

  // Skip recreating the surface if we're just transitioning between fullscreen and windowed with render-to-main off.
  // We also need to unparent the display widget from the container when switching to fullscreen on Wayland.
  const bool needs_container = (QtHost::IsDisplayWidgetContainerNeeded() && !fullscreen && !is_rendering_to_main);
  if (container && !is_rendering_to_main && !render_to_main && (m_display_container != nullptr) == needs_container)
  {
    DEV_LOG("Toggling to {} without recreating surface", (fullscreen ? "fullscreen" : "windowed"));
    m_exclusive_fullscreen_requested = exclusive_fullscreen;

    // in case it gets a new native handle
    m_display_widget->clearWindowInfo();

    // ensure it's resizable when changing size, we'll fix it up later in updateWindowState()
    QtUtils::SetWindowResizeable(container, true);

    // since we don't destroy the display widget, we need to save it here
    if (!is_fullscreen && !is_rendering_to_main)
      saveRenderWindowGeometryToConfig();

    if (fullscreen)
    {
      container->showFullScreen();
    }
    else
    {
      container->showNormal();
      restoreRenderWindowGeometryFromConfig();
    }

    updateDisplayRelatedActions();
    updateDisplayWidgetCursor();
    m_display_widget->setFocus();
    updateWindowState();

    return m_display_widget->getWindowInfo(render_api, error);
  }

  destroyDisplayWidget();
  createDisplayWidget(fullscreen, render_to_main);

  // Need to fix up the main window title if we were previously rendering to a separate window.
  if (render_to_main != is_rendering_to_main)
    updateWindowTitle();

#ifdef __linux__
  // Wayland surfaces can't be presented to until the compositor's initial configure has been acknowledged, and show()
  // doesn't wait for it. Vulkan presents a blank frame as soon as the swap chain is created, which would be a protocol
  // error. Qt only reports the window as exposed once it has acknowledged the configure.
  if (QtHost::IsRunningOnWayland())
  {
    QWindow* const window = m_display_widget->window()->windowHandle();
    const QDeadlineTimer deadline(1000);
    QtUtils::ProcessEventsWithSleep(QEventLoop::ExcludeUserInputEvents,
                                    [window, &deadline]() { return (!window->isExposed() && !deadline.hasExpired()); });
    if (!window->isExposed())
      WARNING_LOG("Timed out waiting for render window to be exposed.");
  }
#endif

  const std::optional<WindowInfo>& wi = m_display_widget->getWindowInfo(render_api, error);
  if (!wi.has_value())
  {
    destroyDisplayWidget();
    return std::nullopt;
  }

  g_core_thread->connectRenderWindowSignals(m_display_widget);

  updateWindowState();
  updateLogWidget();

  return wi;
}

bool MainWindow::canRenderToMainWindow() const
{
  return !Core::GetBoolSettingValue(Settings::INTERFACE_SECTION_NAME, "RenderToSeparateWindow", false) &&
         !QtHost::InNoGUIMode();
}

bool MainWindow::useMainWindowGeometryForRenderWindow() const
{
  // nogui _or_ main window mode, since we want to use it for temporary unfullscreens
  return !Core::GetBoolSettingValue(Settings::INTERFACE_SECTION_NAME, "RenderToSeparateWindow", false) ||
         QtHost::InNoGUIMode();
}

bool MainWindow::wantsLogWidget() const
{
  return (wantsDisplayWidget() &&
          Core::GetBoolSettingValue(Settings::INTERFACE_SECTION_NAME, "RenderToSeparateWindow", false) &&
          !Core::GetBaseBoolSettingValue(Settings::INTERFACE_SECTION_NAME, "HideMainWindowWhenRunning", false) &&
          Core::GetBoolSettingValue(Settings::INTERFACE_SECTION_NAME, "DisplayLogInMainWindow", false));
}

bool MainWindow::wantsDisplayWidget() const
{
  // big picture or system created
  return (QtHost::IsSystemValidOrStarting() || s_locals.fullscreen_ui_started);
}

bool MainWindow::hasDisplayWidget() const
{
  return (m_display_widget != nullptr);
}

void MainWindow::createDisplayWidget(bool fullscreen, bool render_to_main)
{
  // If we're rendering to main and were hidden (e.g. coming back from fullscreen),
  // make sure we're visible before trying to add ourselves. Otherwise Wayland breaks.
  if (!fullscreen && render_to_main && !isVisible())
    setVisible(true);

  QWidget* container;
  if (!fullscreen && !render_to_main && QtHost::IsDisplayWidgetContainerNeeded())
  {
    m_display_container = new DisplayContainer();
    m_display_widget = new DisplayWidget(m_display_container);
    m_display_container->setDisplayWidget(m_display_widget);
    container = m_display_container;
  }
  else
  {
    m_display_widget = new DisplayWidget((!fullscreen && render_to_main) ? m_ui.mainContainer : nullptr);
    container = m_display_widget;
  }

  if (fullscreen || !render_to_main)
    updateDisplayWindowTitle();

  if (fullscreen)
  {
    if (isVisible() && canRenderToMainWindow())
      container->move(pos());
    else
      restoreRenderWindowGeometryFromConfig();

    container->showFullScreen();
  }
  else if (!render_to_main)
  {
    restoreRenderWindowGeometryFromConfig();
    container->showNormal();
  }
  else
  {
    AssertMsg(m_ui.mainContainer->indexOf(m_display_widget) < 0, "Has no display widget");
    m_ui.mainContainer->addWidget(m_display_widget);
    m_ui.mainContainer->setCurrentWidget(m_display_widget);
    m_ui.actionViewSystemDisplay->setChecked(true);
  }

  updateDisplayRelatedActions();
  updateShortcutActions();
  updateDisplayWidgetCursor();

  if (!render_to_main)
    QtUtils::ShowOrRaiseWindow(m_display_widget->window());
  m_display_widget->setFocus();
}

void MainWindow::displayResizeRequested(qint32 width, qint32 height)
{
  if (!m_display_widget || isRenderingFullscreen())
    return;

  // unapply the pixel scaling factor for hidpi
  const qreal dpr = devicePixelRatioF();
  width = static_cast<qint32>(std::max(static_cast<int>(std::lround(static_cast<qreal>(width) / dpr)), 1));
  height = static_cast<qint32>(std::max(static_cast<int>(std::lround(static_cast<qreal>(height) / dpr)), 1));

  if (m_display_container || !m_display_widget->parent())
  {
    // no parent - rendering to separate window. easy.
    QtUtils::ResizePotentiallyFixedSizeWindow(getDisplayContainer(), width, height);
    return;
  }

  // we are rendering to the main window. we have to add in the extra height from the toolbar/status bar.
  const s32 extra_height = this->height() - m_display_widget->height();
  QtUtils::ResizePotentiallyFixedSizeWindow(this, width, height + extra_height);
}

void MainWindow::releaseRenderWindow()
{
  // Now we can safely destroy the display window.
  destroyDisplayWidget();
  updateWindowState();
  updateLogWidget();
}

void MainWindow::destroyDisplayWidget()
{
  if (m_display_widget)
  {
    m_display_widget->clearWindowInfo();

    if (!isRenderingFullscreen() && !isRenderingToMain())
      saveRenderWindowGeometryToConfig();

    if (m_display_container)
      m_display_container->removeDisplayWidget();

    if (isRenderingToMain())
    {
      AssertMsg(m_ui.mainContainer->indexOf(m_display_widget) >= 0, "Display widget in stack");
      m_ui.mainContainer->removeWidget(m_display_widget);
      m_ui.mainContainer->setCurrentWidget(m_game_list_widget);
      if (m_game_list_widget->isShowingGameGrid())
        m_ui.actionViewGameGrid->setChecked(true);
      else
        m_ui.actionViewGameList->setChecked(true);
      m_game_list_widget->setFocus();
    }

    if (m_display_widget)
    {
      m_display_widget->destroy();
      m_display_widget = nullptr;
    }

    if (m_display_container)
    {
      m_display_container->deleteLater();
      m_display_container = nullptr;
    }
  }

  m_exclusive_fullscreen_requested = false;

  updateDisplayRelatedActions();
  updateShortcutActions();
}

void MainWindow::updateDisplayWidgetCursor()
{
  // may be temporarily surfaceless
  if (!m_display_widget)
    return;

  m_display_widget->updateRelativeMode(s_locals.system_valid && !s_locals.system_paused && m_relative_mouse_mode);
  m_display_widget->updateCursor(s_locals.system_valid && !s_locals.system_paused && shouldHideMouseCursor());
  m_display_widget->setIgnoreDoubleClick(m_ignore_double_click);
}

void MainWindow::updateDisplayRelatedActions()
{
  const bool fullscreen = isRenderingFullscreen();

  // rendering to main, or switched to gamelist/grid
  m_ui.actionViewSystemDisplay->setEnabled(isRenderingToMain());
  m_ui.actionViewSystemLog->setEnabled(m_log_widget != nullptr);
  m_ui.menuWindowSize->setEnabled(s_locals.system_valid && !s_locals.system_starting && m_display_widget &&
                                  !fullscreen);
  m_ui.actionFullscreen->setEnabled(m_display_widget && !s_locals.system_starting);
  m_ui.actionFullscreen->setChecked(fullscreen);

  updateGameListRelatedActions();
}

void MainWindow::updateGameListRelatedActions()
{
  const bool running = !isShowingGameList();
  const bool disable = (s_locals.system_starting || (running && isRenderingToMain()));

  const bool game_grid = m_game_list_widget->isShowingGameGrid();
  const bool game_list = m_game_list_widget->isShowingGameList();
  const bool has_background = m_game_list_widget->hasBackground();

  m_ui.menuSortBy->setDisabled(disable);
  m_ui.actionMergeDiscSets->setDisabled(disable);
  m_ui.actionShowLocalizedTitles->setDisabled(disable);
  m_ui.menuGameListIcons->setDisabled(disable || !game_list);
  m_ui.actionAnimateGameIcons->setDisabled(disable || !game_list ||
                                           !m_game_list_widget->getModel()->hasMemoryCardIcons());
  m_ui.actionGridViewShowTitles->setDisabled(disable || !game_grid);
  m_ui.actionViewZoomIn->setDisabled(disable);
  m_ui.actionViewZoomOut->setDisabled(disable);
  m_ui.actionGridViewRefreshCovers->setDisabled(disable || !game_grid);
  m_ui.actionChangeGameListBackground->setDisabled(disable);
  m_ui.actionClearGameListBackground->setDisabled(disable || !has_background);
}

void MainWindow::updateLogWidget()
{
  const bool has_log_widget = (m_log_widget != nullptr);
  const bool wants_log_widget = wantsLogWidget();
  if (has_log_widget == wants_log_widget)
    return;

  m_ui.actionViewSystemLog->setEnabled(wants_log_widget);

  if (has_log_widget && !wants_log_widget)
  {
    // avoid focusing log widget
    if (!isRenderingToMain())
      switchToGameListView(false);

    DEV_COLOR_LOG(StrongMagenta, "Removing main window log widget");
    m_ui.mainContainer->removeWidget(m_log_widget);
    QtUtils::SafeDeleteWidget(m_log_widget);
  }
  else if (!has_log_widget && wants_log_widget)
  {
    DEV_COLOR_LOG(StrongMagenta, "Creating main window log widget");
    m_log_widget = new LogWidget(this);
    m_ui.mainContainer->addWidget(m_log_widget);
    DebugAssert(m_ui.mainContainer->indexOf(m_log_widget) >= 0);
    switchToEmulationView();
  }
}

QWidget* MainWindow::getDisplayContainer() const
{
  return (m_display_container ? static_cast<QWidget*>(m_display_container) : static_cast<QWidget*>(m_display_widget));
}

void MainWindow::onMouseModeRequested(bool relative_mode, bool hide_cursor, bool ignore_double_click)
{
  m_relative_mouse_mode = relative_mode;
  m_hide_mouse_cursor = hide_cursor;
  m_ignore_double_click = ignore_double_click;
  updateDisplayWidgetCursor();
}

void MainWindow::onSystemStarting()
{
  s_locals.system_starting = true;
  s_locals.system_valid = false;
  s_locals.system_paused = false;
  m_ui.actionCDROMLidStateAutomatic->setChecked(true);

  updateLogWidget();
  switchToEmulationView();
  updateEmulationActions();
  updateDisplayRelatedActions();
}

void MainWindow::onSystemStarted(const QString& path, const QString& game_serial, const QString& game_title,
                                 GameHash hash, const QString& exe_override)
{
  m_was_disc_change_request = false;
  s_locals.system_starting = false;
  s_locals.system_valid = true;

  s_locals.current_game_path = path;
  s_locals.current_game_title = game_title;
  s_locals.current_game_serial = game_serial;
  s_locals.current_game_icon = getIconForGame(path);
  s_locals.current_game_hash = hash;
  s_locals.current_exe_override = exe_override;

  updateEmulationActions();
  updateDisplayRelatedActions();
  updateWindowTitle();
  updateStatusBarWidgetVisibility();
  updateDisplayWidgetCursor();
}

void MainWindow::onSystemPaused()
{
  m_ui.actionPause->setChecked(true);
  s_locals.system_paused = true;
  updateStatusBarWidgetVisibility();
  m_ui.statusBar->showMessage(tr("Paused"));
  updateDisplayWidgetCursor();
}

void MainWindow::onSystemResumed()
{
  m_ui.actionPause->setChecked(false);
  s_locals.system_paused = false;
  m_was_disc_change_request = false;
  m_ui.statusBar->clearMessage();
  updateStatusBarWidgetVisibility();
  updateDisplayWidgetCursor();
  if (m_display_widget)
    m_display_widget->setFocus();
}

void MainWindow::onSystemStopping()
{
  m_ui.actionPause->setChecked(false);
  s_locals.system_starting = false;
  s_locals.system_valid = false;
  s_locals.system_paused = false;
  s_locals.undo_state_timestamp.reset();

  updateEmulationActions();
  updateDisplayRelatedActions();
  updateStatusBarWidgetVisibility();
}

void MainWindow::onSystemDestroyed()
{
  Assert(!QtHost::IsSystemValidOrStarting());

  s_locals.current_game_path = {};
  s_locals.current_exe_override = {};
  s_locals.current_game_title = {};
  s_locals.current_game_serial = {};
  s_locals.current_game_icon = {};
  s_locals.current_game_hash = 0;
  updateWindowTitle();
  updateDisplayWindowTitle();

  // Keeps the status bar hidden until the first update from the next system.
  m_status_fps_widget->clear();

  updateLogWidget();

  // If we're closing or in batch mode, quit the whole application now.
  if (m_pending_exit_action != ExitAction::None || QtHost::InBatchMode())
  {
    destroySubWindows();
    quit();
    return;
  }

  if (m_display_widget)
    updateDisplayWidgetCursor();
  else
    switchToGameListView();
}

void MainWindow::onSystemGameChanged(const QString& path, const QString& game_serial, const QString& game_title,
                                     GameHash hash, const QString& exe_override)
{
  s_locals.current_exe_override = exe_override;
  s_locals.current_game_path = path;
  s_locals.current_game_title = game_title;
  s_locals.current_game_serial = game_serial;
  s_locals.current_game_icon = getIconForGame(path);
  s_locals.current_game_hash = hash;

  updateWindowTitle();
  updateDisplayWindowTitle();
  updateEmulationActions();
}

void MainWindow::onSystemUndoStateAvailabilityChanged(bool available, quint64 timestamp)
{
  if (!available)
    s_locals.undo_state_timestamp.reset();
  else
    s_locals.undo_state_timestamp = timestamp;
}

void MainWindow::onMediaCaptureStarted(MediaCaptureMode mode)
{
  updateMediaCaptureActions(mode);
}

void MainWindow::onMediaCaptureStopped()
{
  updateMediaCaptureActions(MediaCaptureMode::MaxCount);
}

void MainWindow::updateMediaCaptureActions(MediaCaptureMode mode)
{
  m_ui.actionStartMediaCapture->setChecked(mode == MediaCaptureMode::AudioAndVideo);
  m_ui.actionStartMediaCapture->setEnabled(mode == MediaCaptureMode::MaxCount);
  m_ui.actionCaptureAudioOnly->setChecked(mode == MediaCaptureMode::AudioOnly);
  m_ui.actionCaptureAudioOnly->setEnabled(mode == MediaCaptureMode::MaxCount);
  m_ui.actionCaptureVideoOnly->setChecked(mode == MediaCaptureMode::VideoOnly);
  m_ui.actionCaptureVideoOnly->setEnabled(mode == MediaCaptureMode::MaxCount);
  m_ui.actionStopMediaCapture->setEnabled(mode != MediaCaptureMode::MaxCount);
}

void MainWindow::onLinkCableStarted(SIOLinkMode mode)
{
  updateLinkCableActions(mode);
}

void MainWindow::onLinkCableStopped()
{
  updateLinkCableActions(SIOLinkMode::OnDemand);
}

void MainWindow::updateLinkCableActions(SIOLinkMode mode)
{
  m_ui.actionLinkCableStartServer->setChecked(mode == SIOLinkMode::Server);
  m_ui.actionLinkCableStartServer->setEnabled(mode == SIOLinkMode::OnDemand);
  m_ui.actionLinkCableConnect->setChecked(mode == SIOLinkMode::Client);
  m_ui.actionLinkCableConnect->setEnabled(mode == SIOLinkMode::OnDemand);
  m_ui.actionLinkCableStartRawServer->setChecked(mode == SIOLinkMode::RawServer);
  m_ui.actionLinkCableStartRawServer->setEnabled(mode == SIOLinkMode::OnDemand);
  m_ui.actionLinkCableDisconnect->setEnabled(mode != SIOLinkMode::OnDemand);
}

void MainWindow::onStartFileActionTriggered()
{
  QString filename = QDir::toNativeSeparators(
    QFileDialog::getOpenFileName(this, tr("Select Disc Image"), QString(), tr(DISC_IMAGE_FILTER), nullptr));
  if (filename.isEmpty())
    return;

  startFileOrChangeDisc(filename);
}

void MainWindow::openSelectDiscDialog(const QString& title, MoveOnlyFunction<void(std::string)> callback)
{
  std::vector<std::pair<std::string, std::string>> devices = CDImage::GetDeviceList();
  if (devices.empty())
  {
    QtUtils::AsyncMessageBox(
      this, QMessageBox::Critical, title,
      tr("Could not find any CD-ROM devices. Please ensure you have a CD-ROM drive connected and "
         "sufficient permissions to access it."));
    return;
  }

  // if there's only one, select it automatically
  if (devices.size() == 1)
  {
    callback(std::move(devices.front().first));
    return;
  }

  QStringList input_options;
  for (const auto& [path, name] : devices)
    input_options.append(tr("%1 (%2)").arg(QString::fromStdString(name), QString::fromStdString(path)));

  QInputDialog* input_dialog = new QInputDialog(this);
  input_dialog->setWindowTitle(title);
  input_dialog->setLabelText(tr("Select disc drive:"));
  input_dialog->setInputMode(QInputDialog::TextInput);
  input_dialog->setOptions(QInputDialog::UseListViewForComboBoxItems);
  input_dialog->setComboBoxEditable(false);
  input_dialog->setComboBoxItems(std::move(input_options));
  input_dialog->connect(input_dialog, &QInputDialog::accepted, this,
                        [input_dialog, callback = std::move(callback), devices = std::move(devices)]() mutable {
                          const qsizetype selected_index =
                            input_dialog->comboBoxItems().indexOf(input_dialog->textValue());
                          if (selected_index < 0 || static_cast<u32>(selected_index) >= devices.size())
                            return;

                          callback(std::move(devices[selected_index].first));
                        });
  input_dialog->open();
}

void MainWindow::quit()
{
  // Make sure VM is gone. It really should be if we're here.
  if (QtHost::IsSystemValidOrStarting())
  {
    g_core_thread->shutdownSystem(false, false);
    QtUtils::ProcessEventsWithSleep(QEventLoop::ExcludeUserInputEvents, &QtHost::IsSystemValidOrStarting);
  }

  // Big picture might still be active.
  if (s_locals.fullscreen_ui_started)
    g_core_thread->stopFullscreenUI();

  // Ensure subwindows are removed before quitting. That way the log window cancelling
  // the close event won't cancel the quit process.
  destroySubWindows();
  QGuiApplication::quit();
}

void MainWindow::recreate()
{
  std::optional<QPoint> settings_window_pos;
  int settings_window_row = 0;
  std::optional<QPoint> controller_settings_window_pos;
  int controller_settings_window_row = 0;
  if (m_settings_window && m_settings_window->isVisible())
  {
    settings_window_pos = m_settings_window->pos();
    settings_window_row = m_settings_window->getCategoryRow();
  }
  if (m_controller_settings_window && m_controller_settings_window->isVisible())
  {
    controller_settings_window_pos = m_controller_settings_window->pos();
    controller_settings_window_row = m_controller_settings_window->getCategoryRow();
  }

  // Remove subwindows before switching to surfaceless, because otherwise e.g. the debugger can cause funkyness.
  destroySubWindows();

  // Ensure the main window is visible, otherwise last-window-closed terminates the application.
  const bool was_visible = isVisible();
  if (!was_visible)
    show();

  // We need to close input sources, because e.g. DInput uses our window handle.
  Host::RunOnCoreThread(&InputManager::CloseSources);

  // Ensure we don't get a display widget creation sent to us.
  const bool was_display_created = hasDisplayWidget();
  QObject::disconnect(g_core_thread, nullptr, this, nullptr);

  // Create new window.
  g_main_window = nullptr;
  MainWindow* new_main_window = new MainWindow();
  DebugAssert(g_main_window == new_main_window);
  new_main_window->setGeometry(geometry());

  // Recreate log window as well. Then make sure we're still on top.
  LogWindow::updateSettings(true);
  TTYWindow::updateSettings(true);

  // Qt+XCB will ignore the raise request of the settings window if we raise the main window.
  // So skip that if we're going to be re-opening the settings window.
  if (was_visible)
  {
    if (!settings_window_pos.has_value())
      QtUtils::ShowOrRaiseWindow(new_main_window);
    else
      new_main_window->show();
  }

  LogWindow::deferredShow();
  TTYWindow::deferredShow();

  if (was_display_created)
  {
    g_core_thread->recreateRenderWindow();
    QtUtils::ProcessEventsWithSleep(QEventLoop::ExcludeUserInputEvents,
                                    []() { return !g_main_window->hasDisplayWidget(); });
    g_main_window->updateEmulationActions();
    g_main_window->onFullscreenUIStartedOrStopped(s_locals.fullscreen_ui_started);
  }

  // New window ready to go, close out the old one.
  destroyDisplayWidget();
  close();
  deleteLater();

  // Reload the sources we just closed.
  Host::RunOnCoreThread(&System::ReloadInputSources);

  if (controller_settings_window_pos.has_value())
  {
    ControllerSettingsWindow* dlg = g_main_window->getControllerSettingsWindow();
    dlg->move(controller_settings_window_pos.value());
    dlg->setCategoryRow(controller_settings_window_row);
    dlg->show();
  }
  if (settings_window_pos.has_value())
  {
    SettingsWindow* dlg = g_main_window->getSettingsWindow();
    dlg->move(settings_window_pos.value());
    dlg->setCategoryRow(settings_window_row);
    QtUtils::ShowOrRaiseWindow(dlg);
  }
  else if (was_visible)
  {
    QtUtils::RaiseWindow(new_main_window);
  }

  notifyRAIntegrationOfWindowChange();
}

void MainWindow::destroySubWindows()
{
  QtUtils::CloseAndDeleteWindow(m_cover_download_window);
  QtUtils::CloseAndDeleteWindow(m_memory_editor_window);
  QtUtils::CloseAndDeleteWindow(m_memory_scanner_window);
  QtUtils::CloseAndDeleteWindow(m_debugger_window);
  QtUtils::CloseAndDeleteWindow(m_memory_card_editor_window);
  QtUtils::CloseAndDeleteWindow(m_auto_updater_dialog);
  QtUtils::CloseAndDeleteWindow(m_controller_settings_window);
  QtUtils::CloseAndDeleteWindow(m_input_profile_editor_window);
  QtUtils::CloseAndDeleteWindow(m_settings_window);

  SettingsWindow::closeGamePropertiesDialogs();

  LogWindow::destroy();
  TTYWindow::destroy();
}

void MainWindow::populateGameListContextMenu(const GameList::Entry* entry, QWidget* parent_window, QMenu* menu)
{
  QAction* resume_action = nullptr;
  QMenu* load_state_menu = nullptr;
  const bool is_game = entry->IsGame();

  if (!entry->IsDiscSet() && is_game)
  {
    resume_action = menu->addAction(QIcon(u":/icons/monochrome/svg/play-circle-line.svg"_s), tr("Resume"));
    resume_action->setEnabled(false);

    load_state_menu = menu->addMenu(QIcon(u":/icons/monochrome/svg/folder-open-line.svg"_s), tr("Load State"));
    load_state_menu->setEnabled(false);
    QtUtils::StylePopupMenu(load_state_menu);

    std::vector<SaveStateInfo> available_states(System::GetAvailableSaveStates(entry->serial));
    for (SaveStateInfo& ssi : available_states)
    {
      if (ssi.global)
        continue;

      const s32 slot = ssi.slot;
      const TinyString timestamp_str = Host::FormatRelativeDateTime(ssi.timestamp, false, true);

      QAction* action;
      if (slot < 0)
      {
        resume_action->setText(tr("Resume (%1)").arg(QtUtils::StringViewToQStringView(timestamp_str)));
        action = resume_action;
      }
      else
      {
        load_state_menu->setEnabled(true);
        action = load_state_menu->addAction(
          tr("Game Save %1 (%2)").arg(slot).arg(QtUtils::StringViewToQStringView(timestamp_str)));
      }

      action->setDisabled(s_locals.achievements_hardcore_mode);
      connect(action, &QAction::triggered, [this, game_path = entry->path, path = std::move(ssi.path)]() mutable {
        startFile(std::move(game_path), std::move(path), std::nullopt);
      });
    }
  }

  if (is_game)
  {
    menu->addAction(
      QIcon(u":/icons/monochrome/svg/memcard-line.svg"_s), tr("Edit Memory Cards..."), [path = entry->path]() {
        const auto lock = GameList::GetLock();
        const GameList::Entry* entry = GameList::GetEntryForPath(path);
        if (!entry)
          return;

        QString paths[2];
        for (u32 i = 0; i < 2; i++)
          paths[i] = QString::fromStdString(System::GetGameMemoryCardPath(entry->title, entry->serial, entry->path, i));

        g_main_window->openMemoryCardEditor(paths[0], paths[1]);
      });
  }

  if (!entry->IsDiscSet() && is_game)
  {
    const bool has_any_states = resume_action->isEnabled() || load_state_menu->isEnabled();
    QAction* delete_save_states_action =
      menu->addAction(QIcon(u":/icons/monochrome/svg/trash-fill.svg"_s), tr("Delete Save States"));
    delete_save_states_action->setEnabled(has_any_states);
    if (has_any_states)
    {
      connect(delete_save_states_action, &QAction::triggered, [parent_window, serial = entry->serial]() mutable {
        QMessageBox* const msgbox = QtUtils::NewMessageBox(
          parent_window, QMessageBox::Warning, tr("Confirm Save State Deletion"),
          tr("Are you sure you want to delete all save states for %1?\n\nThe saves will not be recoverable.")
            .arg(QString::fromStdString(serial)),
          QMessageBox::Yes | QMessageBox::No);
        connect(msgbox, &QMessageBox::accepted,
                [serial = std::move(serial)]() { System::DeleteSaveStates(serial, true); });
        msgbox->open();
      });
    }
  }
}

void MainWindow::populateLoadStateMenu(std::string_view game_serial, QMenu* menu)
{
  auto add_slot = [this, menu](const QString& title, const QString& empty_title, const std::string_view& serial,
                               s32 slot) {
    std::optional<SaveStateInfo> ssi = System::GetSaveStateInfo(serial, slot);

    const QString menu_title = ssi.has_value() ? title.arg(slot).arg(QtUtils::StringViewToQStringView(
                                                   Host::FormatRelativeDateTime(ssi->timestamp, false, true))) :
                                                 empty_title.arg(slot);

    QAction* load_action = menu->addAction(menu_title);
    load_action->setEnabled(ssi.has_value());
    if (ssi.has_value())
    {
      const QString path(QString::fromStdString(ssi->path));
      connect(load_action, &QAction::triggered, this, [path]() { g_core_thread->loadState(path); });
    }
  };

  menu->clear();

  connect(menu->addAction(tr("Load From File...")), &QAction::triggered, []() {
    const QString path = QDir::toNativeSeparators(
      QFileDialog::getOpenFileName(g_main_window, tr("Select Save State File"), QString(), tr("Save States (*.sav)")));
    if (path.isEmpty())
      return;

    g_core_thread->loadState(path);
  });
  QAction* load_from_state = menu->addAction(s_locals.undo_state_timestamp.has_value() ?
                                               tr("Undo Load State (%1)")
                                                 .arg(QtUtils::StringViewToQStringView(Host::FormatRelativeDateTime(
                                                   s_locals.undo_state_timestamp.value(), false, true))) :
                                               tr("Undo Load State"));
  load_from_state->setEnabled(s_locals.undo_state_timestamp.has_value());
  connect(load_from_state, &QAction::triggered, g_core_thread, &CoreThread::undoLoadState);

  if (!game_serial.empty())
  {
    menu->addSeparator();

    for (u32 slot = 1; slot <= System::PER_GAME_SAVE_STATE_SLOTS; slot++)
      add_slot(tr("Game Save %1 (%2)"), tr("Game Save %1 (Empty)"), game_serial, static_cast<s32>(slot));
  }

  if (System::AreGlobalSaveStatesEnabled())
  {
    menu->addSeparator();

    std::string_view empty_serial;
    for (u32 slot = 1; slot <= System::GLOBAL_SAVE_STATE_SLOTS; slot++)
      add_slot(tr("Global Save %1 (%2)"), tr("Global Save %1 (Empty)"), empty_serial, static_cast<s32>(slot));
  }
}

void MainWindow::populateSaveStateMenu(std::string_view game_serial, QMenu* menu)
{
  auto add_slot = [menu](const QString& title, const QString& empty_title, const std::string_view& serial, s32 slot) {
    std::optional<SaveStateInfo> ssi = System::GetSaveStateInfo(serial, slot);

    const QString menu_title = ssi.has_value() ? title.arg(slot).arg(QtUtils::StringViewToQStringView(
                                                   Host::FormatRelativeDateTime(ssi->timestamp, false, true))) :
                                                 empty_title.arg(slot);

    QAction* save_action = menu->addAction(menu_title);
    connect(save_action, &QAction::triggered,
            [global = serial.empty(), slot]() { g_core_thread->saveState(global, slot); });
  };

  menu->clear();

  connect(menu->addAction(tr("Save To File...")), &QAction::triggered, []() {
    if (!System::IsValid())
      return;

    const QString path =
      QtUtils::GetSaveFileName(g_main_window, tr("Select Save State File"), QString(), tr("Save States (*.sav)"));
    if (path.isEmpty())
      return;

    g_core_thread->saveState(path);
  });

  if (!game_serial.empty())
  {
    menu->addSeparator();

    for (u32 slot = 1; slot <= System::PER_GAME_SAVE_STATE_SLOTS; slot++)
      add_slot(tr("Game Save %1 (%2)"), tr("Game Save %1 (Empty)"), game_serial, static_cast<s32>(slot));
  }

  if (System::AreGlobalSaveStatesEnabled())
  {
    menu->addSeparator();

    std::string_view empty_serial;
    for (u32 slot = 1; slot <= System::GLOBAL_SAVE_STATE_SLOTS; slot++)
      add_slot(tr("Global Save %1 (%2)"), tr("Global Save %1 (Empty)"), empty_serial, static_cast<s32>(slot));
  }
}

void MainWindow::onCheatsMenuAboutToShow()
{
  m_ui.menuCheats->clear();
  connect(m_ui.menuCheats->addAction(tr("Select Cheats...")), &QAction::triggered, this,
          [this]() { openGamePropertiesForCurrentGame("Cheats"); });
  m_ui.menuCheats->addSeparator();

  Host::RunOnCoreThread([menu = m_ui.menuCheats]() {
    if (!System::IsValid())
      return;

    QStringList names;
    Cheats::EnumerateManualCodes([&names](const std::string& name) {
      names.append(QString::fromStdString(name));
      return true;
    });
    if (Cheats::AreCheatsEnabled() && names.empty())
      return;

    Host::RunOnUIThread([menu, names = std::move(names)]() {
      if (names.empty())
      {
        QAction* action = menu->addAction(tr("Cheats are not enabled."));
        action->setEnabled(false);
        return;
      }

      QMenu* const apply_submenu = menu->addMenu(tr("&Apply Cheat"));
      QtUtils::StylePopupMenu(apply_submenu);
      for (const QString& name : names)
      {
        apply_submenu->addAction(name, [name]() {
          Host::RunOnCoreThread([name = name.toStdString()]() {
            if (System::IsValid())
              Cheats::ApplyManualCode(name);
          });
        });
      }
    });
  });
}

const GameList::Entry* MainWindow::resolveDiscSetEntry(const GameList::Entry* entry,
                                                       std::unique_lock<std::recursive_mutex>& lock)
{
  if (!entry || !entry->IsDiscSet())
    return entry;

  // disc set... need to figure out the disc we want
  SelectDiscDialog dlg(entry->GetDiscSetEntry(), m_game_list_widget->getModel()->getShowLocalizedTitles(), this);

  lock.unlock();
  const int res = dlg.exec();
  lock.lock();

  return res == QDialog::Accepted ? GameList::GetEntryForPath(dlg.getSelectedDiscPath()) : nullptr;
}

std::shared_ptr<SystemBootParameters> MainWindow::getSystemBootParameters(std::string file)
{
  std::shared_ptr<SystemBootParameters> ret = std::make_shared<SystemBootParameters>(std::move(file));
  if (m_ui.actionStartMediaCapture->isChecked())
    ret->start_media_capture = MediaCaptureMode::AudioAndVideo;
  else if (m_ui.actionCaptureAudioOnly->isChecked())
    ret->start_media_capture = MediaCaptureMode::AudioOnly;
  else if (m_ui.actionCaptureVideoOnly->isChecked())
    ret->start_media_capture = MediaCaptureMode::VideoOnly;
  return ret;
}

bool MainWindow::openResumeStateDialogForSerial(const std::string& path, const std::string& serial)
{
  System::FlushSaveStates();

  std::string save_state_path = System::GetGameSaveStatePath(serial, -1);
  if (save_state_path.empty() || !FileSystem::FileExists(save_state_path.c_str()))
    return false;

  return openResumeStateDialog(path, std::move(save_state_path));
}

bool MainWindow::openResumeStateDialog(const std::string& path, std::string save_state_path)
{
  if (s_locals.system_valid)
    return false;

  Error error;
  bool exists;
  std::optional<ExtendedSaveStateInfo> ssi = System::GetExtendedSaveStateInfo(save_state_path.c_str(), &error, &exists);
  if (!ssi.has_value())
  {
    // Can't delete and boot without a game path
    if (!exists || path.empty())
      return false;

    QMessageBox* const msgbox = QtUtils::NewMessageBox(
      this, QMessageBox::Critical, tr("Load Resume State"),
      tr("A resume save state was found for this game, but it is corrupted and cannot be loaded:\n\n%1\n\n"
         "Do you want to delete the save state and boot the game anyway?")
        .arg(QString::fromStdString(error.GetDescription())),
      QMessageBox::NoButton);

    QPushButton* const boot = msgbox->addButton(tr("Fresh Boot"), QMessageBox::AcceptRole);
    boot->setIcon(QIcon(u":/icons/monochrome/svg/play-line.svg"_s));
    QPushButton* const delboot = msgbox->addButton(tr("Delete And Boot"), QMessageBox::AcceptRole);
    delboot->setIcon(QIcon(u":/icons/monochrome/svg/trash-fill.svg"_s));
    msgbox->addButton(QMessageBox::Cancel)->setIcon(QIcon(u":/icons/monochrome/svg/close-line.svg"_s));

    connect(msgbox, &QMessageBox::finished, this,
            [this, path, save_state_path = std::move(save_state_path), msgbox, boot, delboot]() mutable {
              const QAbstractButton* const clicked = msgbox->clickedButton();
              if (clicked == delboot)
              {
                if (!FileSystem::DeleteFile(save_state_path.c_str()))
                {
                  QtUtils::MessageBoxCritical(
                    this, tr("Error"),
                    tr("Failed to delete save state file '%1'.").arg(QString::fromStdString(save_state_path)));
                }

                startFile(std::move(path), std::nullopt, std::nullopt);
              }
              else if (clicked == boot)
              {
                startFile(std::move(path), std::nullopt, std::nullopt);
              }
            });

    msgbox->open();
    return true;
  }

  QDialog* const dlg = new QDialog(this);
  dlg->setWindowTitle(tr("Load Resume State"));
  dlg->setAttribute(Qt::WA_DeleteOnClose);

  QVBoxLayout* const main_layout = new QVBoxLayout(dlg);
  main_layout->setSpacing(10);

  QHBoxLayout* const heading_layout = new QHBoxLayout();
  heading_layout->setSpacing(10);
  QLabel* const heading_icon = new QLabel(dlg);
  heading_icon->setPixmap(style()->standardIcon(QStyle::SP_MessageBoxQuestion).pixmap(32, 32));
  heading_layout->addWidget(heading_icon, 0, Qt::AlignTop);

  QLabel* const heading_text = new QLabel(dlg);
  heading_text->setText(
    tr("<strong>Resume Game</strong><br>Do you want to load this state, or start from a fresh boot?"));
  heading_layout->addWidget(heading_text, 1, Qt::AlignTop);
  main_layout->addLayout(heading_layout);

  QLabel* const timestamp_label = new QLabel(dlg);
  timestamp_label->setText(
    tr("Save was created %1.")
      .arg(QtUtils::StringViewToQStringView(Host::FormatRelativeDateTime(ssi->timestamp, false, false))));
  timestamp_label->setWordWrap(true);
  timestamp_label->setAlignment(Qt::AlignHCenter);
  main_layout->addWidget(timestamp_label);

  if (ssi->screenshot.IsValid())
  {
    std::optional<Image> image;
    if (ssi->screenshot.GetFormat() != ImageFormat::RGBA8)
      image = ssi->screenshot.ConvertToRGBA8();
    else
      image = std::move(ssi->screenshot);

    if (image.has_value())
    {
      // Convert the screenshot to a QImage, then to a QPixmap, then scale it down to something reasonable.
      const QPixmap pixmap =
        QPixmap::fromImage(QImage(static_cast<uchar*>(image->GetPixels()), static_cast<int>(image->GetWidth()),
                                  static_cast<int>(image->GetHeight()), QImage::Format_RGBA8888))
          .scaled(256, 256, Qt::KeepAspectRatio, Qt::SmoothTransformation);
      QLabel* const image_label = new QLabel(dlg);
      image_label->setPixmap(pixmap);
      image_label->setAlignment(Qt::AlignHCenter);
      main_layout->addWidget(image_label);
    }
  }

  // Prefer using the supplied path in case it's been moved.
  std::string media_path = path.empty() ? ssi->GetBootPath() : std::string(path);

  QDialogButtonBox* const bbox = new QDialogButtonBox(Qt::Horizontal, dlg);

  QPushButton* const load = bbox->addButton(tr("Load State"), QDialogButtonBox::AcceptRole);
  load->setIcon(QIcon(u":/icons/monochrome/svg/folder-open-line.svg"_s));
  QPushButton* const boot = bbox->addButton(tr("Fresh Boot"), QDialogButtonBox::RejectRole);
  boot->setIcon(QIcon(u":/icons/monochrome/svg/play-line.svg"_s));
  QPushButton* const delboot = bbox->addButton(tr("Delete And Boot"), QDialogButtonBox::RejectRole);
  delboot->setIcon(QIcon(u":/icons/monochrome/svg/trash-fill.svg"_s));
  QPushButton* const cancel = bbox->addButton(QDialogButtonBox::Cancel);
  cancel->setIcon(QIcon(u":/icons/monochrome/svg/close-line.svg"_s));
  load->setDefault(true);

  connect(load, &QPushButton::clicked, [this, dlg, path = media_path, save_state_path]() mutable {
    startFile(std::move(path), std::move(save_state_path), std::nullopt);
    dlg->accept();
  });
  connect(boot, &QPushButton::clicked, [this, dlg, path = media_path]() mutable {
    startFile(std::move(path), std::nullopt, std::nullopt);
    dlg->accept();
  });
  connect(delboot, &QPushButton::clicked,
          [this, dlg, path = std::move(media_path), save_state_path = std::move(save_state_path)]() mutable {
            if (!FileSystem::DeleteFile(save_state_path.c_str()))
            {
              QtUtils::MessageBoxCritical(
                this, tr("Error"),
                tr("Failed to delete save state file '%1'.").arg(QString::fromStdString(save_state_path)));
            }
            startFile(std::move(path), std::nullopt, std::nullopt);
            dlg->accept();
          });
  connect(cancel, &QPushButton::clicked, dlg, &QDialog::reject);

  main_layout->addWidget(bbox);

  dlg->open();
  return true;
}

void MainWindow::startFile(std::string path, std::optional<std::string> save_path, std::optional<bool> fast_boot)
{
  std::shared_ptr<SystemBootParameters> params = getSystemBootParameters(std::move(path));
  params->override_fast_boot = fast_boot;
  if (save_path.has_value())
    params->save_state = std::move(save_path.value());

  g_core_thread->bootSystem(std::move(params));
}

void MainWindow::startFileOrChangeDisc(const QString& qpath)
{
  if (s_locals.system_valid)
  {
    // this is a disc change
    promptForDiscChange(qpath);
    return;
  }

  std::string path = qpath.toStdString();
  {
    const auto lock = GameList::GetLock();
    const GameList::Entry* entry = GameList::GetEntryForPath(path);
    if (entry && !entry->serial.empty() && openResumeStateDialogForSerial(entry->path, entry->serial))
      return;
  }

  startFile(std::move(path), std::nullopt, std::nullopt);
}

void MainWindow::promptForDiscChange(const QString& path)
{
  if (m_was_disc_change_request)
  {
    switchToEmulationView();
    g_core_thread->changeDisc(path, false, true);
    return;
  }

  SystemLock lock(pauseAndLockSystem());

  QMessageBox* const mb =
    QtUtils::NewMessageBox(lock.getDialogParent(), QMessageBox::Question, tr("Confirm Disc Change"),
                           tr("Do you want to swap discs or boot the new image via system restart?"),
                           QMessageBox::NoButton, QMessageBox::NoButton);

  /*const QAbstractButton* const swap_button = */ mb->addButton(tr("Swap Disc"), QMessageBox::YesRole);
  const QAbstractButton* const restart_button = mb->addButton(tr("Restart"), QMessageBox::NoRole);
  const QAbstractButton* const cancel_button =
    mb->addButton(qApp->translate("QPlatformTheme", "Cancel"), QMessageBox::RejectRole);

  connect(mb, &QMessageBox::finished, this, [this, mb, restart_button, cancel_button, path, lock = std::move(lock)]() {
    const QAbstractButton* const clicked_button = mb->clickedButton();
    if (!clicked_button || clicked_button == cancel_button)
      return;

    const bool restart_system = (clicked_button == restart_button);
    switchToEmulationView();

    g_core_thread->changeDisc(path, restart_system, true);
  });

  mb->open();
}

void MainWindow::onStartDiscActionTriggered()
{
  openSelectDiscDialog(tr("Start Disc"), [](std::string path) mutable {
    g_core_thread->bootSystem(g_main_window->getSystemBootParameters(std::move(path)));
  });
}

void MainWindow::onStartBIOSActionTriggered()
{
  g_core_thread->bootSystem(getSystemBootParameters(std::string()));
}

void MainWindow::onResumeLastStateActionTriggered()
{
  std::string state_path = System::GetMostRecentResumeSaveStatePath();
  if (state_path.empty())
  {
    reportError(tr("Error"), tr("No resume save state found."));
    return;
  }

  openResumeStateDialog({}, std::move(state_path));
}

void MainWindow::onChangeDiscFromFileActionTriggered()
{
  QString filename = QDir::toNativeSeparators(
    QFileDialog::getOpenFileName(this, tr("Select Disc Image"), QString(), tr(DISC_IMAGE_FILTER), nullptr));
  if (filename.isEmpty())
    return;

  g_core_thread->changeDisc(filename, false, true);
}

void MainWindow::onChangeDiscFromGameListActionTriggered()
{
  m_was_disc_change_request = true;
  switchToGameListView();
}

void MainWindow::onChangeDiscFromDeviceActionTriggered()
{
  openSelectDiscDialog(tr("Change Disc"),
                       [](std::string path) { g_core_thread->changeDisc(QString::fromStdString(path), false, true); });
}

void MainWindow::onChangeDiscMenuAboutToShow()
{
  // clean up temporary menu items, they're owned by the QMenu so they get deleted here. the main QActions do not
  m_ui.menuChangeDisc->clear();

  m_ui.menuChangeDisc->addAction(m_ui.actionChangeDiscFromFile);
  m_ui.menuChangeDisc->addAction(m_ui.actionChangeDiscFromDevice);
  m_ui.menuChangeDisc->addAction(m_ui.actionChangeDiscFromGameList);
  m_ui.menuChangeDisc->addAction(m_ui.actionRemoveDisc);
  m_ui.menuChangeDisc->addSeparator();

  if (!s_locals.system_valid)
    return;

  // The media state is owned by the core thread, so the list has to be queried there.
  Host::RunOnCoreThread([localized_titles = m_game_list_widget->getModel()->getShowLocalizedTitles()]() {
    if (!System::IsValid())
      return;

    std::vector<MediaChangeEntry> entries = System::GetMediaChangeList(localized_titles);
    if (entries.empty())
      return;

    Host::RunOnUIThread([entries = std::move(entries)]() {
      if (!g_main_window)
        return;

      for (const MediaChangeEntry& entry : entries)
      {
        // Infrequently used and the menu is already delayed by the core thread round trip, so load icons inline.
        QIcon icon;
        if (HTTPCache::IsHTTPURL(entry.icon_path))
        {
          // Only check the cache, the game list will have downloaded it if it's available.
          if (const HTTPCache::LookupResult result = HTTPCache::Lookup(entry.icon_path, nullptr))
          {
            QPixmap pm;
            if (pm.loadFromData(result->data(), static_cast<int>(result->size()),
                                TinyString(Path::GetExtension(HTTPCache::GetURLFilename(entry.icon_path))).c_str()))
            {
              icon = QIcon(pm);
            }
          }
        }
        else if (!entry.icon_path.empty() && !HTTPCache::IsHTTPURL(entry.icon_path))
        {
          icon = QIcon(QString::fromStdString(entry.icon_path));
        }

        QAction* action = g_main_window->m_ui.menuChangeDisc->addAction(icon, QString::fromStdString(entry.title));
        action->setCheckable(true);
        action->setChecked(entry.is_current);
        QObject::connect(action, &QAction::triggered,
                         [path = QString::fromStdString(entry.path), subimage_index = entry.subimage_index]() {
                           g_core_thread->changeDisc(path, false, true, subimage_index);
                         });
      }
    });
  });
}

void MainWindow::onLoadStateMenuAboutToShow()
{
  populateLoadStateMenu(s_locals.current_game_serial.toStdString(), m_ui.menuLoadState);
}

void MainWindow::onSaveStateMenuAboutToShow()
{
  populateSaveStateMenu(s_locals.current_game_serial.toStdString(), m_ui.menuSaveState);
}

void MainWindow::onStartFullscreenUITriggered()
{
  if (m_display_widget)
    g_core_thread->stopFullscreenUI();
  else
    g_core_thread->startFullscreenUI();
}

void MainWindow::onFullscreenUIStartedOrStopped(bool running)
{
  s_locals.fullscreen_ui_started = running;
  m_ui.actionStartFullscreenUI->setText(running ? tr("Stop Big Picture Mode") : tr("Start Big Picture Mode"));
  m_ui.actionToolbarStartFullscreenUI->setText(running ? tr("Exit Big Picture") : tr("Big Picture"));

  // If big picture was exited, then we should refresh the game list settings because they may have changed.
  if (!running && m_pending_exit_action == ExitAction::None && !QtHost::InBatchMode())
  {
    m_game_list_widget->reloadSettings();
    m_ui.actionFavoritesFirst->setChecked(m_game_list_widget->isShowingFavoritesFirst());
  }
}

void MainWindow::onCloseGameActionTriggered()
{
  requestShutdown(true, true, g_settings.save_state_on_exit, true, true, false, ExitAction::None);
}

void MainWindow::onCloseGameWithoutSavingActionTriggered()
{
  requestShutdown(false, false, false, true, false, false, ExitAction::None);
}

void MainWindow::onRestartGameActionTriggered()
{
  g_core_thread->resetSystem(true);
}

void MainWindow::onPauseActionTriggered(bool checked)
{
  if (s_locals.system_paused == checked)
    return;

  if (checked && s_locals.achievements_hardcore_mode)
  {
    // Need to check restrictions.
    Host::RunOnCoreThread([]() {
      if (System::CanPauseSystem(true))
      {
        g_core_thread->setSystemPaused(true);
      }
      else
      {
        // Restore action state.
        Host::RunOnUIThread([]() { g_main_window->m_ui.actionPause->setChecked(false); });
      }
    });
  }
  else
  {
    g_core_thread->setSystemPaused(checked);
  }
}

void MainWindow::onRemoveDiscActionTriggered()
{
  g_core_thread->changeDisc(QString(), false, true);
}

void MainWindow::onScanForNewGamesTriggered()
{
  refreshGameList(false);
}

void MainWindow::onViewShowToolbarActionTriggered(bool checked)
{
  Core::SetBaseBoolSettingValue(Settings::UI_SECTION_NAME, "ShowToolbar", checked);
  Host::CommitBaseSettingChanges();
  m_ui.toolBar->setVisible(checked);
  updateToolbarIconStyle();
}

void MainWindow::onViewLockToolbarActionTriggered(bool checked)
{
  Core::SetBaseBoolSettingValue(Settings::UI_SECTION_NAME, "LockToolbar", checked);
  Host::CommitBaseSettingChanges();
  m_ui.toolBar->setMovable(!checked);

  // ensure synced
  m_ui.actionViewLockToolbar->setChecked(checked);
}

void MainWindow::onViewToolbarSmallIconsActionTriggered(bool checked)
{
  Core::SetBaseBoolSettingValue(Settings::UI_SECTION_NAME, "ToolbarSmallIcons", checked);
  Host::CommitBaseSettingChanges();
  updateToolbarIconStyle();

  // ensure synced
  m_ui.actionViewSmallToolbarIcons->setChecked(checked);
}

void MainWindow::onViewToolbarLabelsActionTriggered(bool checked)
{
  Core::SetBaseBoolSettingValue(Settings::UI_SECTION_NAME, "ToolbarLabels", checked);
  Host::CommitBaseSettingChanges();
  updateToolbarIconStyle();

  // ensure synced
  m_ui.actionViewToolbarLabels->setChecked(checked);
}

void MainWindow::onViewToolbarLabelsBesideIconsActionTriggered(bool checked)
{
  Core::SetBaseBoolSettingValue(Settings::UI_SECTION_NAME, "ToolbarLabelsBesideIcons", checked);
  Host::CommitBaseSettingChanges();
  updateToolbarIconStyle();

  // ensure synced
  m_ui.actionViewToolbarLabelsBesideIcons->setChecked(checked);
}

void MainWindow::onViewStatusBarActionTriggered(bool checked)
{
  Core::SetBaseBoolSettingValue(Settings::UI_SECTION_NAME, "ShowStatusBar", checked);
  Host::CommitBaseSettingChanges();
  m_ui.statusBar->setVisible(checked);
}

void MainWindow::onViewGameListActionTriggered()
{
  m_game_list_widget->showGameList();
  updateGameListRelatedActions();
  switchToGameListView();
}

void MainWindow::onViewGameGridActionTriggered()
{
  m_game_list_widget->showGameGrid();
  updateGameListRelatedActions();
  switchToGameListView();
}

void MainWindow::onViewSystemDisplayTriggered()
{
  switchToEmulationView();
}

void MainWindow::onViewZoomInActionTriggered()
{
  if (!isShowingGameList())
    return;

  m_game_list_widget->zoomIn();
}

void MainWindow::onViewZoomOutActionTriggered()
{
  if (!isShowingGameList())
    return;

  m_game_list_widget->zoomOut();
}

void MainWindow::onGitHubRepositoryActionTriggered()
{
  QtUtils::OpenURL(this, "https://github.com/stenzek/duckstation/");
}

void MainWindow::onDiscordServerActionTriggered()
{
  QtUtils::OpenURL(this, "https://www.duckstation.org/discord.html");
}

void MainWindow::onAboutActionTriggered()
{
  QDialog* const about = new AboutDialog(this);
  about->setAttribute(Qt::WA_DeleteOnClose);
  about->open();
}

void MainWindow::onGameListRefreshProgress(const QString& status, int current, int total)
{
  m_ui.statusBar->showMessage(status);
  setProgressBar(current, total);
}

void MainWindow::onGameListRefreshComplete()
{
  m_ui.statusBar->clearMessage();
  clearProgressBar();
}

void MainWindow::onGameListSelectionChanged()
{
  auto lock = GameList::GetLock();
  const GameList::Entry* entry = m_game_list_widget->getSelectedEntry();
  if (!entry)
    return;

  m_ui.statusBar->showMessage(QString::fromStdString(entry->path));
}

void MainWindow::onGameListEntryActivated()
{
  auto lock = GameList::GetLock();
  const GameList::Entry* entry = resolveDiscSetEntry(m_game_list_widget->getSelectedEntry(), lock);
  if (!entry)
    return;

  if (s_locals.system_valid)
  {
    // change disc on double click
    if (!entry->IsDisc())
    {
      QtUtils::AsyncMessageBox(this, QMessageBox::Critical, tr("Error"), tr("You must select a disc to change discs."));
      return;
    }

    promptForDiscChange(QString::fromStdString(entry->path));
    return;
  }

  if (!entry->serial.empty() && openResumeStateDialogForSerial(entry->path, entry->serial))
    return;

  // only resume if the option is enabled, and we have one for this game
  startFile(entry->path, std::nullopt, std::nullopt);
}

void MainWindow::onGameListEntryContextMenuRequested(const QPoint& point)
{
  QMenu* const menu = QtUtils::NewPopupMenu(this);

  const auto lock = GameList::GetLock();
  const GameList::Entry* entry = m_game_list_widget->getSelectedEntry();

  if (entry)
  {
    const QString qpath = QString::fromStdString(entry->path); // QString is CoW

    if (!entry->IsDiscSet())
    {
      if (entry->IsGame())
      {
        menu->addAction(QIcon(u":/icons/monochrome/svg/file-settings-line.svg"_s), tr("Properties..."), [qpath]() {
          const auto lock = GameList::GetLock();
          const GameList::Entry* entry = GameList::GetEntryForPath(qpath.toStdString());
          if (!entry || !g_main_window)
            return;

          SettingsWindow::openGamePropertiesDialog(entry);
        });
      }

      menu->addAction(QIcon(u":/icons/monochrome/svg/folder-open-line.svg"_s), tr("Open Containing Directory..."),
                      [this, qpath]() {
                        const QFileInfo fi(qpath);
                        QtUtils::OpenURL(this, QUrl::fromLocalFile(fi.absolutePath()));
                      });

      if (entry->IsDisc())
      {
        menu->addAction(QIcon(u":/icons/monochrome/svg/disc-line.svg"_s), tr("Browse ISO..."), [this, qpath]() {
          ISOBrowserWindow* ib = ISOBrowserWindow::createAndOpenFile(this, qpath);
          if (ib)
          {
            ib->setAttribute(Qt::WA_DeleteOnClose);
            ib->show();
            QtUtils::CenterWindowRelativeToParent(ib, this);
          }
        });
      }

      menu->addAction(QIcon(u":/icons/monochrome/svg/image-fill.svg"_s), tr("Set Cover Image..."), [this, qpath]() {
        const auto lock = GameList::GetLock();
        const GameList::Entry* entry = GameList::GetEntryForPath(qpath.toStdString());
        if (entry)
          setGameListEntryCoverImage(entry);
      });

      menu->addSeparator();

      if (!s_locals.system_valid)
      {
        populateGameListContextMenu(entry, this, menu);
        menu->addSeparator();

        menu->addAction(QIcon(u":/icons/monochrome/svg/play-line.svg"_s), tr("Default Boot"), [this, qpath]() mutable {
          g_core_thread->bootSystem(getSystemBootParameters(qpath.toStdString()));
        });

        menu->addAction(
          QIcon(u":/icons/monochrome/svg/flashlight-line.svg"_s), tr("Fast Boot"), [this, qpath]() mutable {
            std::shared_ptr<SystemBootParameters> boot_params = getSystemBootParameters(qpath.toStdString());
            boot_params->override_fast_boot = true;
            g_core_thread->bootSystem(std::move(boot_params));
          });

        menu->addAction(QIcon(u":/icons/monochrome/svg/chip-line.svg"_s), tr("Full Boot"), [this, qpath]() mutable {
          std::shared_ptr<SystemBootParameters> boot_params = getSystemBootParameters(qpath.toStdString());
          boot_params->override_fast_boot = false;
          g_core_thread->bootSystem(std::move(boot_params));
        });

        if (m_ui.menuDebug->menuAction()->isVisible())
        {
          menu->addAction(
            QIcon(u":/icons/monochrome/svg/bug-line.svg"_s), tr("Boot and Debug"), [this, qpath]() mutable {
              openCPUDebugger();

              std::shared_ptr<SystemBootParameters> boot_params = getSystemBootParameters(qpath.toStdString());
              boot_params->override_start_paused = true;
              boot_params->disable_achievements_hardcore_mode = true;
              g_core_thread->bootSystem(std::move(boot_params));
            });
        }
      }
      else
      {
        menu->addAction(QIcon(u":/icons/monochrome/svg/disc-line.svg"_s), tr("Change Disc"), [this, qpath]() {
          g_core_thread->changeDisc(qpath, false, true);
          g_core_thread->setSystemPaused(false);
          switchToEmulationView();
        });
      }
    }
    else
    {
      menu->addAction(QIcon(u":/icons/monochrome/svg/file-settings-line.svg"_s), tr("Properties..."),
                      [dsentry = entry->GetDiscSetEntry()]() {
                        // resolve path first
                        auto lock = GameList::GetLock();
                        const GameList::Entry* first_disc = GameList::GetFirstDiscSetMember(dsentry);
                        if (first_disc && g_main_window)
                          SettingsWindow::openGamePropertiesDialog(first_disc);
                      });

      menu->addAction(QIcon(u":/icons/monochrome/svg/image-fill.svg"_s), tr("Set Cover Image..."), [this, qpath]() {
        const auto lock = GameList::GetLock();
        const GameList::Entry* entry = GameList::GetEntryForPath(qpath.toStdString());
        if (!entry)
          return;

        setGameListEntryCoverImage(entry);
      });

      menu->addSeparator();

      populateGameListContextMenu(entry, this, menu);

      menu->addSeparator();

      menu->addAction(QIcon(u":/icons/monochrome/svg/multi-discs.svg"_s), tr("Select Disc..."), this,
                      &MainWindow::onGameListEntryActivated);
    }

    menu->addSeparator();

    const bool is_favorite = entry->IsFavorite();
    menu->addAction(
      QIcon(is_favorite ? u":/icons/monochrome/svg/star-fill.svg"_s : u":/icons/monochrome/svg/star-line.svg"_s),
      is_favorite ? tr("Remove From Favorites") : tr("Add To Favorites"), [qpath, is_favorite]() {
        GameList::SetCategoryForPath(qpath.toStdString(), GameList::FAVORITES_CATEGORY, !is_favorite);
      });

    QMenu* const categories_menu =
      menu->addMenu(QIcon(u":/icons/monochrome/svg/price-tag-3-line.svg"_s), tr("Categories"));
    QtUtils::StylePopupMenu(categories_menu);
    const std::vector<std::string>& categories = GameList::GetCategoryNames();
    for (u32 i = 0; i < static_cast<u32>(categories.size()); i++)
    {
      if (i == GameList::FAVORITES_CATEGORY)
        continue;

      const bool member = entry->IsInCategory(i);
      QAction* const action = categories_menu->addAction(QString::fromStdString(categories[i]));
      action->setCheckable(true);
      action->setChecked(member);
      connect(action, &QAction::triggered, [qpath, name = categories[i], member]() {
        GameList::SetCategoryForPath(qpath.toStdString(), name, !member);
      });
    }
    if (!categories_menu->isEmpty())
      categories_menu->addSeparator();
    categories_menu->addAction(QIcon(u":/icons/monochrome/svg/add-line.svg"_s), tr("New Category..."), [this, qpath]() {
      const QString name =
        QInputDialog::getText(this, tr("New Category"), tr("Enter the name of the new category:")).trimmed();
      if (name.isEmpty())
        return;

      if (GameList::SetCategoryForPath(qpath.toStdString(), name.toStdString(), true))
        m_game_list_widget->updateCategoryFilter();
    });

    menu->addSeparator();

    menu->addAction(QIcon(u":/icons/monochrome/svg/file-forbid-line.svg"_s), tr("Exclude From List"),
                    [this, qpath]() { getSettingsWindow()->getGameListSettingsWidget()->addExcludedPath(qpath); });

    if (entry->IsGame())
    {
      menu->addAction(QIcon(u":/icons/monochrome/svg/restart-line.svg"_s), tr("Reset Play Time"), [this, qpath]() {
        const auto lock = GameList::GetLock();
        const GameList::Entry* entry = GameList::GetEntryForPath(qpath.toStdString());
        if (!entry)
          return;

        clearGameListEntryPlayTime(entry);
      });
    }
  }

  menu->addSeparator();

  menu->addAction(QIcon(u":/icons/monochrome/svg/folder-add-line.svg"_s), tr("Add Search Directory..."),
                  [this]() { getSettingsWindow()->getGameListSettingsWidget()->addSearchDirectory(this); });

  menu->popup(point);
}

void MainWindow::setGameListEntryCoverImage(const GameList::Entry* entry)
{
  const QString filename =
    QDir::toNativeSeparators(QFileDialog::getOpenFileName(this, tr("Select Cover Image"), QString(), tr(IMAGE_FILTER)));
  if (filename.isEmpty())
    return;

  const QString old_filename = QString::fromStdString(GameList::GetCoverImagePathForEntry(entry));
  const QString new_filename =
    QString::fromStdString(GameList::GetNewCoverImagePathForEntry(entry, filename.toUtf8().constData(), false));
  if (new_filename.isEmpty())
    return;

  if (!old_filename.isEmpty())
  {
    if (QFileInfo(old_filename) == QFileInfo(filename))
    {
      QtUtils::AsyncMessageBox(this, QMessageBox::Critical, tr("Copy Error"),
                               tr("You must select a different file to the current cover image."));
      return;
    }

    if (QtUtils::MessageBoxQuestion(this, tr("Cover Already Exists"),
                                    tr("A cover image for this game already exists, do you wish to replace it?"),
                                    QMessageBox::Yes | QMessageBox::No) != QMessageBox::Yes)
    {
      return;
    }
  }

  if (QFile::exists(new_filename) && !QFile::remove(new_filename))
  {
    QtUtils::AsyncMessageBox(this, QMessageBox::Critical, tr("Copy Error"),
                             tr("Failed to remove existing cover '%1'").arg(new_filename));
    return;
  }
  if (!QFile::copy(filename, new_filename))
  {
    QtUtils::AsyncMessageBox(this, QMessageBox::Critical, tr("Copy Error"),
                             tr("Failed to copy '%1' to '%2'").arg(filename, new_filename));
    return;
  }
  if (!old_filename.isEmpty() && old_filename != new_filename && !QFile::remove(old_filename))
  {
    QtUtils::AsyncMessageBox(this, QMessageBox::Critical, tr("Copy Error"),
                             tr("Failed to remove '%1'").arg(old_filename));
    return;
  }

  m_game_list_widget->getModel()->invalidateColumnForPath(entry->path, GameListModel::Column_Cover);
}

void MainWindow::clearGameListEntryPlayTime(const GameList::Entry* entry)
{
  if (QtUtils::MessageBoxQuestion(
        this, tr("Confirm Reset"),
        tr("Are you sure you want to reset the play time for '%1'?\n\nThis action cannot be undone.")
          .arg(QtUtils::StringViewToQString(
            entry->GetDisplayTitle(m_game_list_widget->getModel()->getShowLocalizedTitles())))) != QMessageBox::Yes)
  {
    return;
  }

  GameList::ClearPlayedTimeForEntry(entry);
  m_game_list_widget->refresh(false);
}

void MainWindow::setupAdditionalUi()
{
  const bool status_bar_visible = Core::GetBaseBoolSettingValue(Settings::UI_SECTION_NAME, "ShowStatusBar", true);
  m_ui.actionViewStatusBar->setChecked(status_bar_visible);
  m_ui.statusBar->setVisible(status_bar_visible);

  const bool toolbar_visible = Core::GetBaseBoolSettingValue(Settings::UI_SECTION_NAME, "ShowToolbar", false);
  m_ui.actionViewShowToolbar->setChecked(toolbar_visible);
  m_ui.toolBar->setVisible(toolbar_visible);

  const bool toolbars_locked = Core::GetBaseBoolSettingValue(Settings::UI_SECTION_NAME, "LockToolbar", false);
  m_ui.actionViewLockToolbar->setChecked(toolbars_locked);
  m_ui.toolBar->setMovable(!toolbars_locked);

  m_ui.actionViewSmallToolbarIcons->setChecked(
    Core::GetBaseBoolSettingValue(Settings::UI_SECTION_NAME, "ToolbarSmallIcons", false));
  m_ui.actionViewToolbarLabels->setChecked(
    Core::GetBaseBoolSettingValue(Settings::UI_SECTION_NAME, "ToolbarLabels", true));
  m_ui.actionViewToolbarLabelsBesideIcons->setChecked(
    Core::GetBaseBoolSettingValue(Settings::UI_SECTION_NAME, "ToolbarLabelsBesideIcons", false));

  // mutually exclusive actions
  QActionGroup* group = new QActionGroup(this);
  group->addAction(m_ui.actionViewGameList);
  group->addAction(m_ui.actionViewGameGrid);
  group->addAction(m_ui.actionViewSystemDisplay);
  group->addAction(m_ui.actionViewSystemLog);

  m_game_list_widget = new GameListWidget(m_ui.mainContainer, m_ui.actionViewGameList, m_ui.actionViewGameGrid,
                                          m_ui.actionMergeDiscSets, m_ui.menuGameListIcons, m_ui.actionAnimateGameIcons,
                                          m_ui.actionGridViewShowTitles, m_ui.actionShowLocalizedTitles);
  m_ui.mainContainer->addWidget(m_game_list_widget);

  m_status_progress_widget = new RoundedProgressBar(m_ui.statusBar);
  m_status_progress_widget->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
  m_status_progress_widget->setFixedSize(140, 16);
  m_status_progress_widget->setMinimum(0);
  m_status_progress_widget->setMaximum(100);
  m_status_progress_widget->hide();

  m_status_performance_widget = new QWidget(m_ui.statusBar);
  m_status_performance_widget->hide();
  m_ui.statusBar->addPermanentWidget(m_status_performance_widget);

  QHBoxLayout* const status_layout = new QHBoxLayout(m_status_performance_widget);
  status_layout->setContentsMargins(0, 0, 6, 0);

  const auto add_status_label = [this, status_layout](const QString& icon_path, const QString& min_width_text,
                                                      const QString& tooltip = QString()) {
    if (status_layout->count() > 0)
      status_layout->addSpacing(8);

    IconLabel* const label = new IconLabel(icon_path, QString(), m_status_performance_widget);
    label->setMinimumTextWidth(min_width_text);
    label->setToolTip(tooltip);
    status_layout->addWidget(label);
    return label;
  };

  // Leave room for the usual range of values, including fast forwarding, so that the labels don't move around.
  m_status_renderer_widget = add_status_label(u":/icons/monochrome/svg/chip-line.svg"_s, QString());
  status_layout->addSpacing(12);
  m_status_resolution_widget = add_status_label(u":/icons/monochrome/svg/fullscreen-line.svg"_s, u"00000x00000"_s);
  m_status_fps_widget =
    add_status_label(u":/icons/monochrome/svg/film-line.svg"_s, tr("%1 FPS").arg(88888), tr("Game frames per second"));
  m_status_vps_widget =
    add_status_label(u":/icons/monochrome/svg/tv-2-line.svg"_s, tr("%1 VPS").arg(88888), tr("Video frames per second"));
  m_status_speed_widget = add_status_label(u":/icons/monochrome/svg/dashboard-3-line.svg"_s, tr("%1%").arg(88888));

  m_ui.actionAbout->setIcon(QtHost::GetAppIcon());

  m_settings_toolbar_menu = new QMenu(m_ui.toolBar);
  QtUtils::StylePopupMenu(m_settings_toolbar_menu);
  m_settings_toolbar_menu->addAction(m_ui.actionSettings);
  m_settings_toolbar_menu->addAction(m_ui.actionViewGameProperties);

  // View > Sort By
  {
    const int current_sort_column = m_game_list_widget->getListView()->horizontalHeader()->sortIndicatorSection();
    const Qt::SortOrder current_sort_order =
      m_game_list_widget->getListView()->horizontalHeader()->sortIndicatorOrder();

    // Columns come from the model, so they're added before the fixed actions from the .ui file.
    QActionGroup* const column_group = new QActionGroup(m_ui.menuSortBy);
    QAction* const first_fixed_action = m_ui.menuSortBy->actions().front();

    for (int i = 0; i <= GameListModel::Column_LastVisible; i++)
    {
      QAction* const action = new QAction(
        m_game_list_widget->getModel()->headerData(i, Qt::Horizontal, Qt::DisplayRole).toString(), column_group);
      action->setCheckable(true);
      action->setChecked(current_sort_column == i);
      action->setData(i);
      m_ui.menuSortBy->insertAction(first_fixed_action, action);
      connect(action, &QAction::triggered, this, &MainWindow::onViewSortByActionTriggered);
    }

    m_ui.actionSortAscending->setChecked(current_sort_order == Qt::AscendingOrder);
    m_ui.actionSortDescending->setChecked(current_sort_order == Qt::DescendingOrder);
    m_ui.actionFavoritesFirst->setChecked(m_game_list_widget->isShowingFavoritesFirst());
  }

  for (u32 scale = 1; scale <= 10; scale++)
  {
    QAction* const action = m_ui.menuWindowSize->addAction(tr("%1x Scale").arg(scale));
    connect(action, &QAction::triggered,
            [scale = static_cast<float>(scale)]() { g_core_thread->requestDisplaySize(scale); });
  }

  updateDebugMenuVisibility();

  m_shortcuts.open_file = new QShortcut(QKeySequence::Open, this, this, &MainWindow::onStartFileActionTriggered);
  m_shortcuts.game_list_refresh =
    new QShortcut(QKeySequence::Refresh, this, this, &MainWindow::onScanForNewGamesTriggered);
  m_shortcuts.game_list_search = new QShortcut(this);
  m_shortcuts.game_list_search->setKeys(QKeySequence::keyBindings(QKeySequence::Find) +
                                        QKeySequence::keyBindings(QKeySequence::FindNext));
  connect(m_shortcuts.game_list_search, &QShortcut::activated, m_game_list_widget, &GameListWidget::focusSearchWidget);
  m_shortcuts.game_list_zoom_in =
    new QShortcut(QKeySequence::ZoomIn, this, this, &MainWindow::onViewZoomInActionTriggered);
  m_shortcuts.game_list_zoom_out =
    new QShortcut(QKeySequence::ZoomOut, this, this, &MainWindow::onViewZoomOutActionTriggered);
  m_shortcuts.settings = new QShortcut(QKeySequence::Preferences, this, [this] { doSettings(); });

#ifdef _WIN32
  s_locals.disable_window_rounded_corners =
    Core::GetBaseBoolSettingValue(Settings::INTERFACE_SECTION_NAME, "DisableWindowRoundedCorners", false);
  if (s_locals.disable_window_rounded_corners)
    QtUtils::SetWindowRoundedCornerState(this, false);
#endif

  QtUtils::StyleChildMenus(this);

#ifdef __APPLE__
  QtUtils::SetIsMaskForMonochromeMenuBarActionIcons(menuBar());
#endif
}

void MainWindow::onGameListSortIndicatorOrderChanged(int column, Qt::SortOrder order)
{
  // yuck, allocations
  for (QAction* const action : m_ui.menuSortBy->actions())
  {
    if (action->data() == column)
      action->setChecked(true);
  }

  m_ui.actionSortAscending->setChecked(order == Qt::AscendingOrder);
  m_ui.actionSortDescending->setChecked(order == Qt::DescendingOrder);
}

void MainWindow::onViewSortByActionTriggered()
{
  const QAction* const action = qobject_cast<const QAction*>(sender());
  if (!action)
    return;

  QHeaderView* const hh = m_game_list_widget->getListView()->horizontalHeader();
  hh->setSortIndicator(action->data().toInt(), hh->sortIndicatorOrder());
}

void MainWindow::onViewSortOrderActionTriggered()
{
  const Qt::SortOrder order = (sender() == m_ui.actionSortAscending) ? Qt::AscendingOrder : Qt::DescendingOrder;

  QHeaderView* const hh = m_game_list_widget->getListView()->horizontalHeader();
  hh->setSortIndicator(hh->sortIndicatorSection(), order);
}

void MainWindow::updateToolbarActions()
{
  const std::string active_buttons_str =
    Core::GetBaseStringSettingValue(Settings::UI_SECTION_NAME, "ToolbarButtons", DEFAULT_TOOLBAR_ACTIONS);
  const std::vector<std::string_view> active_buttons = StringUtil::SplitString(active_buttons_str, ',');

  m_ui.toolBar->clear();

  bool any_items_before_separator = false;
  for (const auto& [name, action_ptr] : s_toolbar_actions)
  {
    if (!name)
    {
      // separator, but don't insert empty space between them
      if (any_items_before_separator)
      {
        any_items_before_separator = false;
        m_ui.toolBar->addSeparator();
      }

      continue;
    }

    // enabled?
    if (!StringUtil::IsInStringList(active_buttons, name))
      continue;

    // only one of resume/poweroff should be present depending on system state
    QAction* action = (m_ui.*action_ptr);
    if (action == m_ui.actionCloseGame && !s_locals.system_valid)
      action = m_ui.actionResumeLastState;

    m_ui.toolBar->addAction(action);
    any_items_before_separator = true;
  }
}

void MainWindow::updateToolbarIconStyle()
{
  const bool show_toolbar = Core::GetBaseBoolSettingValue(Settings::UI_SECTION_NAME, "ShowToolbar", false);
  const bool show_labels = Core::GetBaseBoolSettingValue(Settings::UI_SECTION_NAME, "ToolbarLabels", true);
  const bool small_icons = Core::GetBaseBoolSettingValue(Settings::UI_SECTION_NAME, "ToolbarSmallIcons", false);
  const bool labels_beside_icons =
    Core::GetBaseBoolSettingValue(Settings::UI_SECTION_NAME, "ToolbarLabelsBesideIcons", false);

  Qt::ToolButtonStyle style;
  if (!show_labels)
    style = Qt::ToolButtonIconOnly;
  else if (labels_beside_icons)
    style = Qt::ToolButtonTextBesideIcon;
  else
    style = Qt::ToolButtonTextUnderIcon;
  if (m_ui.toolBar->toolButtonStyle() != style)
    m_ui.toolBar->setToolButtonStyle(style);

  const QSize icon_size = QSize(small_icons ? 16 : 32, small_icons ? 16 : 32);
  if (m_ui.toolBar->iconSize() != icon_size)
    m_ui.toolBar->setIconSize(icon_size);

  m_ui.actionViewLockToolbar->setEnabled(show_toolbar);
  m_ui.actionViewSmallToolbarIcons->setEnabled(show_toolbar);
  m_ui.actionViewToolbarLabels->setEnabled(show_toolbar);
  m_ui.actionViewToolbarLabelsBesideIcons->setEnabled(show_toolbar && show_labels);
}

void MainWindow::updateToolbarArea()
{
  const TinyString cfg_name = Core::GetBaseTinyStringSettingValue(Settings::UI_SECTION_NAME, "ToolbarArea", "Top");
  Qt::ToolBarArea cfg_area = Qt::TopToolBarArea;
  for (const auto& [area, name] : s_toolbar_areas)
  {
    if (cfg_name == name)
    {
      cfg_area = area;
      break;
    }
  }

  if (toolBarArea(m_ui.toolBar) == cfg_area)
    return;

  removeToolBar(m_ui.toolBar);
  addToolBar(cfg_area, m_ui.toolBar);

  // need to explicitly make it visible again
  if (Core::GetBaseBoolSettingValue(Settings::UI_SECTION_NAME, "ShowToolbar", false))
    m_ui.toolBar->show();
}

void MainWindow::onToolbarContextMenuRequested(const QPoint& pos)
{
  {
    const bool show_labels = Core::GetBaseBoolSettingValue(Settings::UI_SECTION_NAME, "ToolbarLabels", true);

    const std::string active_buttons_str =
      Core::GetBaseStringSettingValue(Settings::UI_SECTION_NAME, "ToolbarButtons", DEFAULT_TOOLBAR_ACTIONS);
    std::vector<std::string_view> active_buttons = StringUtil::SplitString(active_buttons_str, ',');

    QMenu* const menu = QtUtils::NewPopupMenu(this);

    QAction* action = menu->addAction(tr("Lock Toolbar"));
    action->setCheckable(true);
    action->setChecked(!m_ui.toolBar->isMovable());
    connect(action, &QAction::triggered, this, &MainWindow::onViewLockToolbarActionTriggered);

    action = menu->addAction(tr("Small Icons"));
    action->setCheckable(true);
    action->setChecked(Core::GetBaseBoolSettingValue(Settings::UI_SECTION_NAME, "ToolbarSmallIcons", false));
    connect(action, &QAction::triggered, this, &MainWindow::onViewToolbarSmallIconsActionTriggered);

    action = menu->addAction(tr("Show Labels"));
    action->setCheckable(true);
    action->setChecked(Core::GetBaseBoolSettingValue(Settings::UI_SECTION_NAME, "ToolbarLabels", true));
    connect(action, &QAction::triggered, this, &MainWindow::onViewToolbarLabelsActionTriggered);

    action = menu->addAction(tr("Labels Beside Icons"));
    action->setCheckable(true);
    action->setChecked(Core::GetBaseBoolSettingValue(Settings::UI_SECTION_NAME, "ToolbarLabelsBesideIcons", false));
    action->setEnabled(show_labels);
    connect(action, &QAction::triggered, this, &MainWindow::onViewToolbarLabelsBesideIconsActionTriggered);

    QMenu* const position_menu = menu->addMenu(tr("Position"));
    QtUtils::StylePopupMenu(position_menu);
    for (const auto& [area, name] : s_toolbar_areas)
    {
      QAction* const position_action = position_menu->addAction(tr(name), [this, name]() {
        Core::SetBaseStringSettingValue(Settings::UI_SECTION_NAME, "ToolbarArea", name);
        Host::CommitBaseSettingChanges();
        updateToolbarArea();
      });
      position_action->setCheckable(true);
      position_action->setChecked(toolBarArea(m_ui.toolBar) == area);
    }

    menu->addSeparator();

    for (const auto& [name, action_ptr] : s_toolbar_actions)
    {
      if (!name)
      {
        menu->addSeparator();
        continue;
      }

      QAction* const menu_action = menu->addAction((m_ui.*action_ptr)->iconText());
      menu_action->setCheckable(true);
      menu_action->setChecked(StringUtil::IsInStringList(active_buttons, name));
      connect(menu_action, &QAction::triggered, this, [this, name](bool checked) {
        const std::string active_buttons_str =
          Core::GetBaseStringSettingValue(Settings::UI_SECTION_NAME, "ToolbarButtons", DEFAULT_TOOLBAR_ACTIONS);
        std::vector<std::string_view> active_buttons = StringUtil::SplitString(active_buttons_str, ',');
        if (checked ? StringUtil::AddToStringList(active_buttons, name) :
                      StringUtil::RemoveFromStringList(active_buttons, name))
        {
          Core::SetBaseStringSettingValue(Settings::UI_SECTION_NAME, "ToolbarButtons",
                                          StringUtil::JoinString(active_buttons, ',').c_str());
          Host::CommitBaseSettingChanges();
          updateToolbarActions();
        }
      });
    }

    menu->popup(m_ui.toolBar->mapToGlobal(pos));
  }
}

void MainWindow::onToolbarTopLevelChanged(bool top_level)
{
  // ignore while floating
  if (top_level)
    return;

  // update config
  const Qt::ToolBarArea current_area = toolBarArea(m_ui.toolBar);
  for (const auto& [area, name] : s_toolbar_areas)
  {
    if (current_area == area)
    {
      Core::SetBaseStringSettingValue(Settings::UI_SECTION_NAME, "ToolbarArea", name);
      Host::CommitBaseSettingChanges();
      break;
    }
  }
}

void MainWindow::updateEmulationActions()
{
  const bool starting = s_locals.system_starting;
  const bool starting_or_running = (starting || s_locals.system_valid);
  const bool starting_or_not_running = (starting || !s_locals.system_valid);
  const bool achievements_hardcore_mode = s_locals.achievements_hardcore_mode;
  m_ui.actionStartFile->setDisabled(starting_or_running);
  m_ui.actionStartDisc->setDisabled(starting_or_running);
  m_ui.actionStartBios->setDisabled(starting_or_running);
  m_ui.actionResumeLastState->setDisabled(starting_or_running || achievements_hardcore_mode);
  m_ui.actionStartFullscreenUI->setDisabled(starting_or_running);
  m_ui.actionToolbarStartFullscreenUI->setDisabled(starting_or_running);

  m_ui.actionCloseGame->setDisabled(starting_or_not_running);
  m_ui.actionCloseGameWithoutSaving->setDisabled(starting_or_not_running);
  m_ui.actionRestartGame->setDisabled(starting_or_not_running);
  m_ui.actionPause->setDisabled(starting_or_not_running);
  m_ui.actionChangeDisc->setDisabled(starting_or_not_running);
  m_ui.actionToolbarCheats->setDisabled(starting_or_not_running || achievements_hardcore_mode);
  m_ui.actionScreenshot->setDisabled(starting_or_not_running);
  m_ui.menuChangeDisc->menuAction()->setDisabled(starting_or_not_running);
  m_ui.menuChangeDisc->setDisabled(starting_or_not_running);
  m_ui.menuCheats->menuAction()->setDisabled(starting_or_not_running || achievements_hardcore_mode);
  m_ui.menuCheats->setDisabled(starting_or_not_running || achievements_hardcore_mode);
  m_ui.actionCPUDebugger->setDisabled(achievements_hardcore_mode);
  m_ui.actionMemoryEditor->setDisabled(achievements_hardcore_mode);
  m_ui.actionMemoryScanner->setDisabled(achievements_hardcore_mode);
  m_ui.actionFreeCamera->setDisabled(achievements_hardcore_mode);
  m_ui.actionReloadTextureReplacements->setDisabled(starting_or_not_running);
  m_ui.menuCDROMLidState->setDisabled(starting_or_not_running);
  m_ui.actionCDROMLidState->setDisabled(starting_or_not_running);
  m_ui.actionDumpRAM->setDisabled(starting_or_not_running || achievements_hardcore_mode);
  m_ui.actionDumpVRAM->setDisabled(starting_or_not_running || achievements_hardcore_mode);
  m_ui.actionDumpSPURAM->setDisabled(starting_or_not_running || achievements_hardcore_mode);
  m_ui.actionCaptureGPUFrame->setDisabled(starting_or_not_running);

  m_ui.actionLoadState->setDisabled(starting);
  m_ui.menuLoadState->menuAction()->setDisabled(starting);
  m_ui.menuLoadState->setDisabled(starting);
  m_ui.actionSaveState->setDisabled(starting_or_not_running);
  m_ui.menuSaveState->menuAction()->setDisabled(starting_or_not_running);
  m_ui.menuSaveState->setDisabled(starting_or_not_running);
  m_ui.menuWindowSize->setDisabled(starting_or_not_running);
  m_ui.actionViewGameList->setDisabled(starting);
  m_ui.actionViewGameGrid->setDisabled(starting);

  m_ui.actionViewGameProperties->setDisabled(starting_or_not_running);

  m_ui.actionControllerTest->setDisabled(starting_or_running);

  m_game_list_widget->setDisabled(starting);

  updateShortcutActions();

  if (starting_or_running)
  {
    if (m_ui.toolBar->widgetForAction(m_ui.actionResumeLastState))
    {
      m_ui.toolBar->insertAction(m_ui.actionResumeLastState, m_ui.actionCloseGame);
      m_ui.toolBar->removeAction(m_ui.actionResumeLastState);
    }

    m_ui.actionViewGameProperties->setEnabled(
      !s_locals.current_game_path.isEmpty() && !s_locals.current_game_serial.isEmpty() &&
      GameList::CanEditGameSettingsForPath(s_locals.current_game_path.toStdString(),
                                           s_locals.current_game_serial.toStdString()));
  }
  else
  {
    if (m_ui.toolBar->widgetForAction(m_ui.actionCloseGame))
    {
      m_ui.toolBar->insertAction(m_ui.actionCloseGame, m_ui.actionResumeLastState);
      m_ui.toolBar->removeAction(m_ui.actionCloseGame);
    }

    m_ui.actionViewGameProperties->setEnabled(false);
  }

  m_ui.statusBar->clearMessage();
}

void MainWindow::updateShortcutActions()
{
  const bool starting_or_running = s_locals.system_starting || s_locals.system_valid;
  const bool is_showing_game_list = isShowingGameList();

  m_shortcuts.open_file->setEnabled(!starting_or_running);
  m_shortcuts.game_list_refresh->setEnabled(is_showing_game_list);
  m_shortcuts.game_list_search->setEnabled(is_showing_game_list);
  m_shortcuts.game_list_zoom_in->setEnabled(is_showing_game_list);
  m_shortcuts.game_list_zoom_out->setEnabled(is_showing_game_list);
}

void MainWindow::onPerformanceCountersUpdated(RenderAPI render_api, bool hardware_renderer, bool use_video_thread,
                                              quint32 render_width, quint32 render_height, float fps, float vps,
                                              float speed)
{
  m_status_renderer_widget->setText(QStringLiteral("%1%2 %3")
                                      .arg(QLatin1StringView(GPUDevice::RenderAPIToString(render_api)))
                                      .arg(use_video_thread ? "-MT"_L1 : ""_L1)
                                      .arg(hardware_renderer ? "HW"_L1 : "SW"_L1));
  m_status_resolution_widget->setText(
    (render_width != 0 && render_height != 0) ? tr("%1x%2").arg(render_width).arg(render_height) : tr("No Image"));
  m_status_fps_widget->setText(tr("%1 FPS").arg(fps, 0, 'f', 0));
  m_status_vps_widget->setText(tr("%1 VPS").arg(vps, 0, 'f', 0));
  m_status_speed_widget->setText(tr("%1%").arg(speed, 0, 'f', 0));
  updateStatusBarWidgetVisibility();
}

void MainWindow::updateStatusBarWidgetVisibility()
{
  // Don't show icons without text before the first performance counter update.
  m_status_performance_widget->setVisible(s_locals.system_valid && !s_locals.system_paused &&
                                          !m_status_fps_widget->text().isEmpty());
}

void MainWindow::updateWindowTitle()
{
  const QString suffix = QtHost::GetAppConfigSuffix();
  QString main_title = QtHost::GetAppNameAndVersion() + suffix;
  QString display_title = s_locals.current_game_title + suffix;

  if (!s_locals.system_valid || s_locals.current_game_title.isEmpty())
    display_title = main_title;
  else if (isRenderingToMain())
    main_title = display_title;

  if (windowTitle() != main_title)
    setWindowTitle(main_title);
  setWindowIcon(s_locals.current_game_icon.isNull() ? QtHost::GetAppIcon() : s_locals.current_game_icon);

  if (m_display_widget && !isRenderingToMain())
  {
    QWidget* const container = getDisplayContainer();
    if (container->windowTitle() != display_title)
      container->setWindowTitle(display_title);
    container->setWindowIcon(s_locals.current_game_icon.isNull() ? QtHost::GetAppIcon() : s_locals.current_game_icon);
  }

  if (g_log_window)
    g_log_window->updateWindowTitle();
  if (g_tty_window)
    g_tty_window->updateWindowTitle();
}

void MainWindow::updateDisplayWindowTitle()
{
  if (!m_display_widget || isRenderingToMain())
    return;

  const QString suffix = QtHost::GetAppConfigSuffix();
  QString title;
  if (!s_locals.system_valid || s_locals.current_game_title.isEmpty())
    title = QtHost::GetAppNameAndVersion() + suffix;
  else
    title = s_locals.current_game_title + suffix;

  QWidget* const container = getDisplayContainer();
  if (container->windowTitle() != title)
    container->setWindowTitle(title);
  container->setWindowIcon(s_locals.current_game_icon.isNull() ? QtHost::GetAppIcon() : s_locals.current_game_icon);
}

void MainWindow::updateWindowState()
{
  // Skip all of this when we're closing, since we don't want to make ourselves visible and cancel it.
  if (m_pending_exit_action != ExitAction::None)
    return;

  const bool visible = !shouldHideMainWindow();
  const bool resizeable = (!Core::GetBoolSettingValue(Settings::INTERFACE_SECTION_NAME, "DisableWindowResize", false) ||
                           !wantsDisplayWidget() || isRenderingFullscreen());

  if (isVisible() != visible)
    setVisible(visible);

  // No point changing realizability if we're not visible.
  if (visible)
    QtUtils::SetWindowResizeable(this, resizeable);

  // Update the display widget too if rendering separately.
  if (m_display_widget && !isRenderingToMain())
    QtUtils::SetWindowResizeable(getDisplayContainer(), resizeable);
}

void MainWindow::setProgressBar(int current, int total)
{
  // avoid frequent updates by normalizing value first
  const int maximum = (total != 0) ? 100 : 0;
  const int value = (total != 0) ? ((current * 100) / total) : 0;
  if (m_status_progress_widget->maximum() != maximum)
    m_status_progress_widget->setMaximum(maximum);
  if (m_status_progress_widget->value() != value)
    m_status_progress_widget->setValue(value);

  if (m_status_progress_widget->isVisible())
    return;

  m_status_progress_widget->show();
  m_ui.statusBar->addPermanentWidget(m_status_progress_widget);
}

void MainWindow::clearProgressBar()
{
  if (!m_status_progress_widget->isVisible())
    return;

  m_status_progress_widget->hide();
  m_ui.statusBar->removeWidget(m_status_progress_widget);
}

bool MainWindow::isShowingGameList() const
{
  return (m_ui.mainContainer->currentWidget() == m_game_list_widget);
}

bool MainWindow::isRenderingFullscreen() const
{
  return m_display_widget && (m_exclusive_fullscreen_requested || getDisplayContainer()->isFullScreen());
}

bool MainWindow::isRenderingToMain() const
{
  return (m_display_widget && m_ui.mainContainer->indexOf(m_display_widget) >= 0);
}

bool MainWindow::shouldHideMouseCursor() const
{
  return m_hide_mouse_cursor || (isRenderingFullscreen() && Core::GetBoolSettingValue(Settings::INTERFACE_SECTION_NAME,
                                                                                      "HideCursorInFullscreen", true));
}

bool MainWindow::shouldHideMainWindow() const
{
  // CanRenderToMain check is for temporary unfullscreens.
  return (!isRenderingToMain() && wantsDisplayWidget() &&
          ((Core::GetBoolSettingValue(Settings::INTERFACE_SECTION_NAME, "RenderToSeparateWindow", false) &&
            Core::GetBoolSettingValue(Settings::INTERFACE_SECTION_NAME, "HideMainWindowWhenRunning", false)) ||
           (canRenderToMainWindow() &&
            (isRenderingFullscreen() || s_locals.system_locked.load(std::memory_order_relaxed))))) ||
         QtHost::InNoGUIMode();
}

void MainWindow::switchToGameListView(bool pause_system /* = true */)
{
  // Normally, we'd never end up here. But on MacOS, the global menu is accessible while fullscreen.
  if (canRenderToMainWindow() && isRenderingFullscreen())
  {
    g_core_thread->setFullscreenWithCompletionHandler(false, []() { g_main_window->switchToGameListView(); });
    return;
  }

  if (isShowingGameList())
    return;

  m_was_paused_on_game_list_switch = s_locals.system_paused;
  if (!s_locals.system_paused && pause_system)
    g_core_thread->setSystemPaused(true);

  m_ui.mainContainer->setCurrentWidget(m_game_list_widget);
  if (m_game_list_widget->isShowingGameGrid())
    m_ui.actionViewGameGrid->setChecked(true);
  else
    m_ui.actionViewGameList->setChecked(true);
  m_game_list_widget->setFocus();

  updateShortcutActions();
}

void MainWindow::switchToEmulationView()
{
  if (isRenderingToMain())
  {
    if (!m_display_widget || m_ui.mainContainer->currentWidget() == m_display_widget)
      return;

    m_ui.mainContainer->setCurrentWidget(m_display_widget);
    m_ui.actionViewSystemDisplay->setChecked(true);

    // size of the widget might have changed, let it check itself
    m_display_widget->checkForSizeChange(false);
    m_display_widget->setFocus();
  }
  else
  {
    if (!m_log_widget || m_ui.mainContainer->currentWidget() == m_log_widget)
      return;

    m_ui.mainContainer->setCurrentWidget(m_log_widget);
    m_ui.actionViewSystemLog->setChecked(true);

    m_log_widget->setFocus();
  }

  // resume if we weren't paused at switch time
  if (s_locals.system_paused && !m_was_paused_on_game_list_switch)
    g_core_thread->setSystemPaused(false);

  updateShortcutActions();
}

void MainWindow::connectSignals()
{
  connect(m_ui.toolBar, &QToolBar::customContextMenuRequested, this, &MainWindow::onToolbarContextMenuRequested);
  connect(m_ui.toolBar, &QToolBar::topLevelChanged, this, &MainWindow::onToolbarTopLevelChanged);

  connect(m_ui.actionStartFile, &QAction::triggered, this, &MainWindow::onStartFileActionTriggered);
  connect(m_ui.actionStartDisc, &QAction::triggered, this, &MainWindow::onStartDiscActionTriggered);
  connect(m_ui.actionStartBios, &QAction::triggered, this, &MainWindow::onStartBIOSActionTriggered);
  connect(m_ui.actionResumeLastState, &QAction::triggered, this, &MainWindow::onResumeLastStateActionTriggered);
  connect(m_ui.actionChangeDisc, &QAction::triggered, [this] { m_ui.menuChangeDisc->popup(QCursor::pos()); });
  connect(m_ui.actionChangeDiscFromFile, &QAction::triggered, this, &MainWindow::onChangeDiscFromFileActionTriggered);
  connect(m_ui.actionChangeDiscFromDevice, &QAction::triggered, this,
          &MainWindow::onChangeDiscFromDeviceActionTriggered);
  connect(m_ui.actionChangeDiscFromGameList, &QAction::triggered, this,
          &MainWindow::onChangeDiscFromGameListActionTriggered);
  connect(m_ui.menuChangeDisc, &QMenu::aboutToShow, this, &MainWindow::onChangeDiscMenuAboutToShow);
  connect(m_ui.menuLoadState, &QMenu::aboutToShow, this, &MainWindow::onLoadStateMenuAboutToShow);
  connect(m_ui.menuSaveState, &QMenu::aboutToShow, this, &MainWindow::onSaveStateMenuAboutToShow);
  connect(m_ui.menuCheats, &QMenu::aboutToShow, this, &MainWindow::onCheatsMenuAboutToShow);
  connect(m_ui.menuTools, &QMenu::aboutToShow, this, &MainWindow::onToolsMenuAboutToShow);
  connect(m_ui.actionToolbarCheats, &QAction::triggered, [this] { m_ui.menuCheats->popup(QCursor::pos()); });
  connect(m_ui.actionStartFullscreenUI, &QAction::triggered, this, &MainWindow::onStartFullscreenUITriggered);
  connect(m_ui.actionToolbarStartFullscreenUI, &QAction::triggered, this, &MainWindow::onStartFullscreenUITriggered);
  connect(m_ui.actionRemoveDisc, &QAction::triggered, this, &MainWindow::onRemoveDiscActionTriggered);
  connect(m_ui.actionAddGameDirectory, &QAction::triggered,
          [this]() { getSettingsWindow()->getGameListSettingsWidget()->addSearchDirectory(this); });
  connect(m_ui.actionCloseGame, &QAction::triggered, this, &MainWindow::onCloseGameActionTriggered);
  connect(m_ui.actionCloseGameWithoutSaving, &QAction::triggered, this,
          &MainWindow::onCloseGameWithoutSavingActionTriggered);
  connect(m_ui.actionRestartGame, &QAction::triggered, this, &MainWindow::onRestartGameActionTriggered);
  connect(m_ui.actionPause, &QAction::triggered, this, &MainWindow::onPauseActionTriggered);
  connect(m_ui.actionScreenshot, &QAction::triggered, g_core_thread, &CoreThread::saveScreenshot);
  connect(m_ui.actionScanForNewGames, &QAction::triggered, this, &MainWindow::onScanForNewGamesTriggered);
  connect(m_ui.actionRescanAllGames, &QAction::triggered, this, [this]() { refreshGameList(true); });
  connect(m_ui.actionLoadState, &QAction::triggered, this, [this]() { m_ui.menuLoadState->popup(QCursor::pos()); });
  connect(m_ui.actionSaveState, &QAction::triggered, this, [this]() { m_ui.menuSaveState->popup(QCursor::pos()); });
  connect(m_ui.actionExit, &QAction::triggered, this, &MainWindow::close);
  connect(m_ui.actionFullscreen, &QAction::triggered, g_core_thread, &CoreThread::toggleFullscreen);
  connect(m_ui.actionSettings, &QAction::triggered, [this]() { doSettings(); });
  connect(m_ui.actionToolbarSettings, &QAction::triggered, this, &MainWindow::onSettingsTriggeredFromToolbar);
  connect(m_ui.actionInterfaceSettings, &QAction::triggered, [this]() { doSettings("Interface"); });
  connect(m_ui.actionBIOSSettings, &QAction::triggered, [this]() { doSettings("BIOS"); });
  connect(m_ui.actionConsoleSettings, &QAction::triggered, [this]() { doSettings("Console"); });
  connect(m_ui.actionLinkExpansionSettings, &QAction::triggered, [this]() { doSettings("Link & Expansion"); });
  connect(m_ui.actionEmulationSettings, &QAction::triggered, [this]() { doSettings("Emulation"); });
  connect(m_ui.actionGameListSettings, &QAction::triggered, [this]() { doSettings("Game List"); });
  connect(m_ui.actionHotkeySettings, &QAction::triggered,
          [this]() { doControllerSettings(ControllerSettingsWindow::CATEGORY_HOTKEY_SETTINGS); });
  connect(m_ui.actionControllerSettings, &QAction::triggered,
          [this]() { doControllerSettings(ControllerSettingsWindow::CATEGORY_GLOBAL_SETTINGS); });
  connect(m_ui.actionMemoryCardSettings, &QAction::triggered, [this]() { doSettings("Memory Cards"); });
  connect(m_ui.actionGraphicsSettings, &QAction::triggered, [this]() { doSettings("Graphics"); });
  connect(m_ui.actionOSDSettings, &QAction::triggered, [this]() { doSettings("On-Screen Display"); });
  connect(m_ui.actionPostProcessingSettings, &QAction::triggered, [this]() { doSettings("Post-Processing"); });
  connect(m_ui.actionAudioSettings, &QAction::triggered, [this]() { doSettings("Audio"); });
  connect(m_ui.actionAchievementSettings, &QAction::triggered, [this]() { doSettings("Achievements"); });
  connect(m_ui.actionCaptureSettings, &QAction::triggered, [this]() { doSettings("Capture"); });
  connect(m_ui.actionFoldersSettings, &QAction::triggered, [this]() { doSettings("Folders"); });
  connect(m_ui.actionAdvancedSettings, &QAction::triggered, [this]() { doSettings("Advanced"); });
  connect(m_ui.actionDebuggingSettings, &QAction::triggered, [this]() { doSettings("Debugging"); });
  connect(m_ui.actionControllerProfiles, &QAction::triggered, this, &MainWindow::onSettingsControllerProfilesTriggered);
  connect(m_ui.actionViewShowToolbar, &QAction::triggered, this, &MainWindow::onViewShowToolbarActionTriggered);
  connect(m_ui.actionViewLockToolbar, &QAction::triggered, this, &MainWindow::onViewLockToolbarActionTriggered);
  connect(m_ui.actionViewSmallToolbarIcons, &QAction::triggered, this,
          &MainWindow::onViewToolbarSmallIconsActionTriggered);
  connect(m_ui.actionViewToolbarLabels, &QAction::triggered, this, &MainWindow::onViewToolbarLabelsActionTriggered);
  connect(m_ui.actionViewToolbarLabelsBesideIcons, &QAction::triggered, this,
          &MainWindow::onViewToolbarLabelsBesideIconsActionTriggered);
  connect(m_ui.actionViewStatusBar, &QAction::triggered, this, &MainWindow::onViewStatusBarActionTriggered);
  connect(m_ui.actionViewGameList, &QAction::triggered, this, &MainWindow::onViewGameListActionTriggered);
  connect(m_ui.actionViewGameGrid, &QAction::triggered, this, &MainWindow::onViewGameGridActionTriggered);
  connect(m_ui.actionViewSystemDisplay, &QAction::triggered, this, &MainWindow::onViewSystemDisplayTriggered);
  connect(m_ui.actionViewSystemLog, &QAction::triggered, this, &MainWindow::onViewSystemDisplayTriggered);
  connect(m_ui.actionViewGameProperties, &QAction::triggered, this, [this]() { openGamePropertiesForCurrentGame(); });
  connect(m_ui.actionGitHubRepository, &QAction::triggered, this, &MainWindow::onGitHubRepositoryActionTriggered);
  connect(m_ui.actionDiscordServer, &QAction::triggered, this, &MainWindow::onDiscordServerActionTriggered);
  connect(m_ui.actionViewThirdPartyNotices, &QAction::triggered, this,
          [this]() { AboutDialog::openThirdPartyNotices(this); });
  connect(m_ui.actionAboutQt, &QAction::triggered, qApp, &QApplication::aboutQt);
  connect(m_ui.actionAbout, &QAction::triggered, this, &MainWindow::onAboutActionTriggered);
  connect(m_ui.actionCheckForUpdates, &QAction::triggered, this, [this]() { checkForUpdates(true, true); });
  connect(m_ui.actionMemoryCardEditor, &QAction::triggered, this, &MainWindow::onToolsMemoryCardEditorTriggered);
  connect(m_ui.actionMemoryEditor, &QAction::triggered, this, &MainWindow::onToolsMemoryEditorTriggered);
  connect(m_ui.actionMemoryScanner, &QAction::triggered, this, &MainWindow::onToolsMemoryScannerTriggered);
  connect(m_ui.actionISOBrowser, &QAction::triggered, this, &MainWindow::onToolsISOBrowserTriggered);
  connect(m_ui.actionControllerTest, &QAction::triggered, g_core_thread, &CoreThread::startControllerTest);
  connect(m_ui.actionCoverDownloader, &QAction::triggered, this, &MainWindow::onToolsCoverDownloaderTriggered);
  connect(m_ui.actionToolsRefreshAchievementDatabase, &QAction::triggered, g_main_window,
          &MainWindow::onToolsRefreshAchievementDatabaseTriggered);
  connect(m_ui.actionToolsRefreshAchievementProgress, &QAction::triggered, g_main_window,
          &MainWindow::refreshAchievementProgress);
  connect(m_ui.actionMediaCapture, &QAction::triggered, this,
          [this]() { m_ui.menuMediaCapture->popup(QCursor::pos()); });
  connect(m_ui.actionStartMediaCapture, &QAction::triggered, this,
          [this]() { onToolsStartMediaCaptureTriggered(true, true); });
  connect(m_ui.actionCaptureAudioOnly, &QAction::triggered, this,
          [this]() { onToolsStartMediaCaptureTriggered(true, false); });
  connect(m_ui.actionCaptureVideoOnly, &QAction::triggered, this,
          [this]() { onToolsStartMediaCaptureTriggered(false, true); });
  connect(m_ui.actionStopMediaCapture, &QAction::triggered, this, &MainWindow::onToolsStopMediaCaptureTriggered);
  connect(m_ui.actionLinkCableStartServer, &QAction::triggered, this,
          []() { Host::RunOnCoreThread([]() { System::StartLinkCableSession(SIOLinkMode::Server); }); });
  connect(m_ui.actionLinkCableConnect, &QAction::triggered, this, &MainWindow::onToolsLinkCableConnectTriggered);
  connect(m_ui.actionLinkCableStartRawServer, &QAction::triggered, this,
          []() { Host::RunOnCoreThread([]() { System::StartLinkCableSession(SIOLinkMode::RawServer); }); });
  connect(m_ui.actionLinkCableDisconnect, &QAction::triggered, this,
          []() { Host::RunOnCoreThread([]() { System::StopLinkCableSession(); }); });
  connect(m_ui.actionCaptureGPUFrame, &QAction::triggered, g_core_thread, &CoreThread::captureGPUFrameDump);
  connect(m_ui.actionCPUDebugger, &QAction::triggered, this, &MainWindow::openCPUDebugger);
  connect(m_ui.actionOpenDataDirectory, &QAction::triggered, this, &MainWindow::onToolsOpenDataDirectoryTriggered);
  connect(m_ui.actionOpenTextureDirectory, &QAction::triggered, this,
          &MainWindow::onToolsOpenTextureDirectoryTriggered);
  connect(m_ui.actionReloadTextureReplacements, &QAction::triggered, g_core_thread,
          &CoreThread::reloadTextureReplacements);
  connect(m_ui.actionMergeDiscSets, &QAction::triggered, m_game_list_widget, &GameListWidget::setMergeDiscSets);
  connect(m_ui.actionSortAscending, &QAction::triggered, this, &MainWindow::onViewSortOrderActionTriggered);
  connect(m_ui.actionSortDescending, &QAction::triggered, this, &MainWindow::onViewSortOrderActionTriggered);
  connect(m_ui.actionFavoritesFirst, &QAction::triggered, m_game_list_widget, &GameListWidget::setShowFavoritesFirst);
  connect(m_ui.actionShowLocalizedTitles, &QAction::triggered, m_game_list_widget,
          &GameListWidget::setShowLocalizedTitles);
  connect(m_game_list_widget, &GameListWidget::iconSourceChanged, this, &MainWindow::updateGameListRelatedActions);
  connect(m_ui.actionAnimateGameIcons, &QAction::triggered, m_game_list_widget, &GameListWidget::setAnimateGameIcons);
  connect(m_ui.actionGridViewShowTitles, &QAction::triggered, m_game_list_widget, &GameListWidget::setShowCoverTitles);
  connect(m_ui.actionGridViewShowTitles, &QAction::triggered, m_game_list_widget, &GameListWidget::setShowCoverTitles);
  connect(m_ui.actionViewZoomIn, &QAction::triggered, this, &MainWindow::onViewZoomInActionTriggered);
  connect(m_ui.actionViewZoomOut, &QAction::triggered, this, &MainWindow::onViewZoomOutActionTriggered);
  connect(m_ui.actionGridViewRefreshCovers, &QAction::triggered, this,
          [this]() { m_game_list_widget->getModel()->invalidateColumn(GameListModel::Column_Cover); });
  connect(m_ui.actionChangeGameListBackground, &QAction::triggered, this,
          &MainWindow::onViewChangeGameListBackgroundTriggered);
  connect(m_ui.actionClearGameListBackground, &QAction::triggered, this,
          &MainWindow::onViewClearGameListBackgroundTriggered);

  connect(g_core_thread, &CoreThread::settingsResetToDefault, this, &MainWindow::onSettingsResetToDefault,
          Qt::QueuedConnection);
  connect(g_core_thread, &CoreThread::errorReported, this, &MainWindow::reportError);
  connect(g_core_thread, &CoreThread::statusMessage, this, &MainWindow::onStatusMessage);
  connect(g_core_thread, &CoreThread::onAcquireRenderWindowRequested, this, &MainWindow::acquireRenderWindow,
          Qt::BlockingQueuedConnection);
  connect(g_core_thread, &CoreThread::onReleaseRenderWindowRequested, this, &MainWindow::releaseRenderWindow);
  connect(g_core_thread, &CoreThread::onResizeRenderWindowRequested, this, &MainWindow::displayResizeRequested,
          Qt::BlockingQueuedConnection);
  connect(g_core_thread, &CoreThread::settingsReloaded, this, &MainWindow::onSettingsReloaded);
  connect(g_core_thread, &CoreThread::systemStarting, this, &MainWindow::onSystemStarting);
  connect(g_core_thread, &CoreThread::systemStarted, this, &MainWindow::onSystemStarted);
  connect(g_core_thread, &CoreThread::systemStopping, this, &MainWindow::onSystemStopping);
  connect(g_core_thread, &CoreThread::systemDestroyed, this, &MainWindow::onSystemDestroyed);
  connect(g_core_thread, &CoreThread::systemPaused, this, &MainWindow::onSystemPaused);
  connect(g_core_thread, &CoreThread::systemResumed, this, &MainWindow::onSystemResumed);
  connect(g_core_thread, &CoreThread::systemGameChanged, this, &MainWindow::onSystemGameChanged);
  connect(g_core_thread, &CoreThread::systemUndoStateAvailabilityChanged, this,
          &MainWindow::onSystemUndoStateAvailabilityChanged);
  connect(g_core_thread, &CoreThread::mediaCaptureStarted, this, &MainWindow::onMediaCaptureStarted);
  connect(g_core_thread, &CoreThread::mediaCaptureStopped, this, &MainWindow::onMediaCaptureStopped);
  connect(g_core_thread, &CoreThread::linkCableStarted, this, &MainWindow::onLinkCableStarted);
  connect(g_core_thread, &CoreThread::linkCableStopped, this, &MainWindow::onLinkCableStopped);
  connect(g_core_thread, &CoreThread::mouseModeRequested, this, &MainWindow::onMouseModeRequested);
  connect(g_core_thread, &CoreThread::fullscreenUIStartedOrStopped, this, &MainWindow::onFullscreenUIStartedOrStopped);
  connect(g_core_thread, &CoreThread::achievementsLoginRequested, this, &MainWindow::onAchievementsLoginRequested);
  connect(g_core_thread, &CoreThread::achievementsLoginSuccess, this, &MainWindow::onAchievementsLoginSuccess);
  connect(g_core_thread, &CoreThread::achievementsActiveChanged, this, &MainWindow::onAchievementsActiveChanged);
  connect(g_core_thread, &CoreThread::achievementsHardcoreModeChanged, this,
          &MainWindow::onAchievementsHardcoreModeChanged);
  connect(g_core_thread, &CoreThread::onCreateAuxiliaryRenderWindow, this, &MainWindow::onCreateAuxiliaryRenderWindow,
          Qt::BlockingQueuedConnection);
  connect(g_core_thread, &CoreThread::onDestroyAuxiliaryRenderWindow, this, &MainWindow::onDestroyAuxiliaryRenderWindow,
          Qt::BlockingQueuedConnection);
  connect(g_core_thread, &CoreThread::performanceCountersUpdated, this, &MainWindow::onPerformanceCountersUpdated);
  connect(this, &MainWindow::themeChanged, g_core_thread, &CoreThread::updateFullscreenUITheme);

  // These need to be queued connections to stop crashing due to menus opening/closing and switching focus.
  connect(m_game_list_widget, &GameListWidget::refreshProgress, this, &MainWindow::onGameListRefreshProgress);
  connect(m_game_list_widget, &GameListWidget::refreshComplete, this, &MainWindow::onGameListRefreshComplete);
  connect(m_game_list_widget, &GameListWidget::selectionChanged, this, &MainWindow::onGameListSelectionChanged,
          Qt::QueuedConnection);
  connect(m_game_list_widget, &GameListWidget::entryActivated, this, &MainWindow::onGameListEntryActivated,
          Qt::QueuedConnection);
  connect(m_game_list_widget, &GameListWidget::entryContextMenuRequested, this,
          &MainWindow::onGameListEntryContextMenuRequested, Qt::QueuedConnection);
  connect(m_game_list_widget, &GameListWidget::addGameDirectoryRequested, this,
          [this]() { getSettingsWindow()->getGameListSettingsWidget()->addSearchDirectory(this); });
  connect(m_game_list_widget->getListView()->horizontalHeader(), &QHeaderView::sortIndicatorChanged, this,
          &MainWindow::onGameListSortIndicatorOrderChanged);

  SettingWidgetBinder::BindMenuToEnumSetting(m_ui.menuCPUExecutionMode, Settings::CPU_SECTION_NAME, "ExecutionMode",
                                             &Settings::ParseCPUExecutionMode, &Settings::GetCPUExecutionModeName,
                                             &Settings::GetCPUExecutionModeDisplayName,
                                             Settings::DEFAULT_CPU_EXECUTION_MODE, CPUExecutionMode::Count);
  SettingWidgetBinder::BindMenuToEnumSetting(
    m_ui.menuRenderer, Settings::GPU_SECTION_NAME, "Renderer", &Settings::ParseRendererName, &Settings::GetRendererName,
    &Settings::GetRendererDisplayName, Settings::DEFAULT_GPU_RENDERER, GPURenderer::VisibleCount);
  SettingWidgetBinder::BindMenuToEnumSetting(m_ui.menuCropMode, Settings::DISPLAY_SECTION_NAME, "CropMode",
                                             &Settings::ParseDisplayCropMode, &Settings::GetDisplayCropModeName,
                                             &Settings::GetDisplayCropModeDisplayName,
                                             Settings::DEFAULT_DISPLAY_CROP_MODE, DisplayCropMode::MaxCount);
  SettingWidgetBinder::BindMenuToEnumSetting(
    m_ui.menuLogLevel, Settings::LOGGING_SECTION_NAME, "LogLevel", &Settings::ParseLogLevelName,
    &Settings::GetLogLevelName, &Settings::GetLogLevelDisplayName, Log::DEFAULT_LOG_LEVEL, Log::Level::MaxCount);
  connect(m_ui.menuLogChannels, &QMenu::aboutToShow, this, &MainWindow::onDebugLogChannelsMenuAboutToShow);
  connect(m_ui.actionCDROMLidStateAutomatic, &QAction::triggered, this, &MainWindow::onDebugCDROMLidStateChanged);
  connect(m_ui.actionCDROMLidStateOpen, &QAction::triggered, this, &MainWindow::onDebugCDROMLidStateChanged);
  connect(m_ui.actionCDROMLidStateClosed, &QAction::triggered, this, &MainWindow::onDebugCDROMLidStateChanged);
  SettingWidgetBinder::BindWidgetToBoolSetting(nullptr, m_ui.actionLogToSystemConsole, Settings::LOGGING_SECTION_NAME,
                                               "LogToConsole", Log::IsConsoleOutputEnabledByDefault());
  SettingWidgetBinder::BindWidgetToBoolSetting(nullptr, m_ui.actionLogToFile, Settings::LOGGING_SECTION_NAME,
                                               "LogToFile", false);
  SettingWidgetBinder::BindWidgetToBoolSetting(nullptr, m_ui.actionLogToWindow, Settings::LOGGING_SECTION_NAME,
                                               "LogToWindow", false);
  SettingWidgetBinder::BindWidgetToBoolSetting(nullptr, m_ui.actionLogTimestamps, Settings::LOGGING_SECTION_NAME,
                                               "LogTimestamps", true);
  SettingWidgetBinder::BindWidgetToBoolSetting(nullptr, m_ui.actionLogFileTimestamps, Settings::LOGGING_SECTION_NAME,
                                               "LogFileTimestamps", false);
  SettingWidgetBinder::BindWidgetToBoolSetting(nullptr, m_ui.actionTTYWindow, Settings::LOGGING_SECTION_NAME,
                                               "ShowTTYWindow", false);

  SettingWidgetBinder::BindWidgetToBoolSetting(nullptr, m_ui.actionEnableSafeMode, Settings::INTERFACE_SECTION_NAME,
                                               "DisableAllEnhancements", false);
  SettingWidgetBinder::BindWidgetToBoolSetting(nullptr, m_ui.actionDebugDumpCPUtoVRAMCopies,
                                               Settings::DEBUG_SECTION_NAME, "DumpCPUToVRAMCopies", false);
  SettingWidgetBinder::BindWidgetToBoolSetting(nullptr, m_ui.actionDebugDumpVRAMtoCPUCopies,
                                               Settings::DEBUG_SECTION_NAME, "DumpVRAMToCPUCopies", false);
  SettingWidgetBinder::BindWidgetToBoolSetting(nullptr, m_ui.actionDebugDumpSPUVoices, Settings::DEBUG_SECTION_NAME,
                                               "DumpSPUVoices", false);
  connect(m_ui.actionDumpRAM, &QAction::triggered, [this]() {
    const QString filename =
      QtUtils::GetSaveFileName(this, tr("Destination File"), QString(), tr("Binary Files (*.bin)"));
    if (filename.isEmpty())
      return;

    g_core_thread->dumpRAM(filename);
  });
  connect(m_ui.actionDumpVRAM, &QAction::triggered, [this]() {
    const QString filename =
      QtUtils::GetSaveFileName(this, tr("Destination File"), QString(), tr("Binary Files (*.bin);;PNG Images (*.png)"));
    if (filename.isEmpty())
      return;

    g_core_thread->dumpVRAM(filename);
  });
  connect(m_ui.actionDumpSPURAM, &QAction::triggered, [this]() {
    const QString filename =
      QtUtils::GetSaveFileName(this, tr("Destination File"), QString(), tr("Binary Files (*.bin)"));
    if (filename.isEmpty())
      return;

    g_core_thread->dumpSPURAM(filename);
  });
  SettingWidgetBinder::BindWidgetToBoolSetting(nullptr, m_ui.actionDebugShowVRAM, Settings::DEBUG_SECTION_NAME,
                                               "ShowVRAM", false);
  SettingWidgetBinder::BindWidgetToBoolSetting(nullptr, m_ui.actionFreeCamera, Settings::DEBUG_WINDOWS_SECTION_NAME,
                                               "Freecam", false);
  SettingWidgetBinder::BindWidgetToBoolSetting(nullptr, m_ui.actionDebugShowGPUState,
                                               Settings::DEBUG_WINDOWS_SECTION_NAME, "GPU", false);
  SettingWidgetBinder::BindWidgetToBoolSetting(nullptr, m_ui.actionDebugShowCDROMState,
                                               Settings::DEBUG_WINDOWS_SECTION_NAME, "CDROM", false);
  SettingWidgetBinder::BindWidgetToBoolSetting(nullptr, m_ui.actionDebugShowSPUState,
                                               Settings::DEBUG_WINDOWS_SECTION_NAME, "SPU", false);
  SettingWidgetBinder::BindWidgetToBoolSetting(nullptr, m_ui.actionDebugShowTimersState,
                                               Settings::DEBUG_WINDOWS_SECTION_NAME, "Timers", false);
  SettingWidgetBinder::BindWidgetToBoolSetting(nullptr, m_ui.actionDebugShowMDECState,
                                               Settings::DEBUG_WINDOWS_SECTION_NAME, "MDEC", false);
  SettingWidgetBinder::BindWidgetToBoolSetting(nullptr, m_ui.actionDebugShowDMAState,
                                               Settings::DEBUG_WINDOWS_SECTION_NAME, "DMA", false);
  SettingWidgetBinder::BindWidgetToBoolSetting(nullptr, m_ui.actionDebugShowSIOState,
                                               Settings::DEBUG_WINDOWS_SECTION_NAME, "SIO", false);

  // Set status tip to the same as tooltip for accessibility.
  for (QAction* action : findChildren<QAction*>())
  {
    if (action->menu())
      continue;

    if (const QString tip = action->toolTip(); !tip.isEmpty())
      action->setStatusTip(tip);
  }
}

void MainWindow::onSettingsResetToDefault(bool system, bool controller)
{
  if (system && m_settings_window)
  {
    const bool had_settings_window = m_settings_window->isVisible();
    m_settings_window->close();
    m_settings_window->deleteLater();
    m_settings_window = nullptr;

    if (had_settings_window)
      doSettings();
  }

  if (controller && m_controller_settings_window)
  {
    const bool had_controller_settings_window = m_controller_settings_window->isVisible();
    m_controller_settings_window->close();
    m_controller_settings_window->deleteLater();
    m_controller_settings_window = nullptr;

    if (had_controller_settings_window)
      doControllerSettings(0);
  }

  updateDebugMenuVisibility();
}

void MainWindow::saveRenderWindowGeometryToConfig()
{
  QWidget* const container = getDisplayContainer();
  if (container->windowState() & Qt::WindowFullScreen)
  {
    // if we somehow ended up here, don't save the fullscreen state to the config
    return;
  }

  const char* key = m_display_widget->windowPositionKey();
  if (key)
    QtUtils::SaveWindowGeometry(key, container);
}

void MainWindow::restoreRenderWindowGeometryFromConfig()
{
  QWidget* const container = getDisplayContainer();
  DebugAssert(m_display_widget);

  // just sync it with the main window if we're not using nogui modem, config will be stale
  if (canRenderToMainWindow())
  {
    container->setGeometry(geometry());
    return;
  }

  // we don't want the temporary windowed window to be positioned on a different monitor, so use the main window
  // coordinates... unless you're on wayland, too fucking bad, broken by design.
  const bool use_main_window_pos = useMainWindowGeometryForRenderWindow();
  m_display_widget->setWindowPositionKey(use_main_window_pos ? "MainWindow" : "DisplayWindow");

  if (!QtUtils::RestoreWindowGeometry(m_display_widget->windowPositionKey(), container))
  {
    // default size
    container->resize(640, 480);
  }
}

SettingsWindow* MainWindow::getSettingsWindow()
{
  if (!m_settings_window)
  {
    m_settings_window = new SettingsWindow();
    connect(m_settings_window, &SettingsWindow::debugOptionsVisibilityChanged, this,
            &MainWindow::updateDebugMenuVisibility);

    if (m_controller_settings_window)
    {
      connect(m_controller_settings_window, &ControllerSettingsWindow::multitapModeChanged, m_settings_window,
              &SettingsWindow::onMultitapModeChanged);
    }
  }

  return m_settings_window;
}

void MainWindow::doSettings(const char* category /* = nullptr */)
{
  SettingsWindow* window = getSettingsWindow();
  QtUtils::ShowOrRaiseWindow(window, this, true);
  if (category)
    window->setCategory(category);
}

void MainWindow::openGamePropertiesForCurrentGame(const char* category /* = nullptr */)
{
  if (!s_locals.system_valid)
    return;

  auto lock = GameList::GetLock();
  const std::string game_path = s_locals.current_game_path.toStdString();
  const GameList::Entry* entry = GameList::GetEntryForPath(game_path);
  if (entry && entry->disc_set_member && !entry->dbentry->IsFirstDiscInSet() &&
      !System::ShouldUseSeparateDiscSettingsForSerial(entry->serial))
  {
    // show for first disc instead
    entry = GameList::GetFirstDiscSetMember(entry->dbentry->disc_set);
  }

  // playlists will always contain the first disc's serial, so use the current game instead
  if (entry && entry->type != GameList::EntryType::Playlist)
    SettingsWindow::openGamePropertiesDialog(entry, category);
  else
    g_core_thread->openGamePropertiesForCurrentGame(category ? QString::fromUtf8(category) : QString());
}

ControllerSettingsWindow* MainWindow::getControllerSettingsWindow()
{
  if (!m_controller_settings_window)
  {
    m_controller_settings_window = new ControllerSettingsWindow();

    // What a pain in the butt to sync...
    if (m_settings_window)
    {
      connect(m_controller_settings_window, &ControllerSettingsWindow::multitapModeChanged, m_settings_window,
              &SettingsWindow::onMultitapModeChanged);
    }
  }

  return m_controller_settings_window;
}

MemoryEditorWindow* MainWindow::getMemoryEditorWindow()
{
  if (!m_memory_editor_window)
  {
    m_memory_editor_window = new MemoryEditorWindow();
    connect(m_memory_editor_window, &MemoryEditorWindow::closed, this, [this]() {
      m_memory_editor_window->deleteLater();
      m_memory_editor_window = nullptr;
    });
  }

  return m_memory_editor_window;
}

void MainWindow::doControllerSettings(u32 category /* = 0 */)
{
  ControllerSettingsWindow* window = getControllerSettingsWindow();
  QtUtils::ShowOrRaiseWindow(window, this, true);
  window->setCategory(category);
}

void MainWindow::onViewChangeGameListBackgroundTriggered()
{
  const QString path = QDir::toNativeSeparators(
    QFileDialog::getOpenFileName(this, tr("Select Background Image"), QString(), tr(IMAGE_FILTER)));
  if (path.isEmpty())
    return;

  m_game_list_widget->setBackgroundPath(QDir::toNativeSeparators(path).toStdString());
  m_ui.actionClearGameListBackground->setEnabled(true);
}

void MainWindow::onViewClearGameListBackgroundTriggered()
{
  m_game_list_widget->setBackgroundPath({});
  m_ui.actionClearGameListBackground->setEnabled(false);
}

void MainWindow::onSettingsTriggeredFromToolbar()
{
  if (s_locals.system_valid)
    m_settings_toolbar_menu->popup(QCursor::pos());
  else
    doSettings();
}

void MainWindow::onSettingsControllerProfilesTriggered()
{
  if (!m_input_profile_editor_window)
    m_input_profile_editor_window = new ControllerSettingsWindow(nullptr, true);

  QtUtils::ShowOrRaiseWindow(m_input_profile_editor_window, this);
}

ControllerSettingsWindow* MainWindow::openInputProfileEditor(const std::string_view name)
{
  if (!m_input_profile_editor_window)
    m_input_profile_editor_window = new ControllerSettingsWindow(nullptr, true);

  QtUtils::ShowOrRaiseWindow(m_input_profile_editor_window, this);
  m_input_profile_editor_window->switchProfile(name);
  return m_input_profile_editor_window;
}

void MainWindow::closeEvent(QCloseEvent* event)
{
  // If there's no VM, we can just exit as normal.
  // When recreating, g_main_window will be the new window at this point.
  if (!QtHost::IsSystemValidOrStarting() || g_main_window != this)
  {
    if (!QtHost::InNoGUIMode())
      QtUtils::SaveWindowGeometry(this);

    if (s_locals.fullscreen_ui_started && g_main_window == this)
      g_core_thread->stopFullscreenUI();

    destroySubWindows();
    QMainWindow::closeEvent(event);
    return;
  }

  // But if there is, we have to cancel the action, regardless of whether we ended exiting
  // or not. The window still needs to be visible while the system shuts down.
  event->ignore();

  requestShutdown(true, true, g_settings.save_state_on_exit, true, true, true, ExitAction::Exit);
}

void MainWindow::changeEvent(QEvent* event)
{
  const QEvent::Type type = event->type();
  if (type == QEvent::WindowStateChange &&
      static_cast<QWindowStateChangeEvent*>(event)->oldState() & Qt::WindowMinimized)
  {
    // TODO: This should check the render-to-main option.
    if (isRenderingToMain())
      g_core_thread->redrawRenderWindow();
  }

  if (type == QEvent::StyleChange)
  {
#ifdef __APPLE__
    // objectName() is empty once the stylesheet is applied; don't update while the old style is being cleared.
    if (QApplication::style()->objectName().isEmpty())
      QtHost::UpdateNativeApplicationTheme();
#endif

    QtUtils::StyleChildMenus(this);
  }

  // Fusion/native themes set the style before the palette, so the colours may not be updated until PaletteChange.
  if (type == QEvent::StyleChange || type == QEvent::PaletteChange)
    emit themeChanged(QtHost::IsDarkApplicationTheme());

  QMainWindow::changeEvent(event);
}

static QString getPathFromMimeData(const QMimeData* md)
{
  QString path;
  if (md->hasUrls())
  {
    // only one url accepted
    const QList<QUrl> urls(md->urls());
    if (urls.size() == 1)
      path = QDir::toNativeSeparators(urls.front().toLocalFile());
  }

  return path;
}

void MainWindow::dragEnterEvent(QDragEnterEvent* event)
{
  const std::string path = getPathFromMimeData(event->mimeData()).toStdString();
  if (!System::IsLoadablePath(path) && !System::IsSaveStatePath(path))
    return;

  event->acceptProposedAction();
}

void MainWindow::dropEvent(QDropEvent* event)
{
  const QString qpath(getPathFromMimeData(event->mimeData()));
  const std::string path(qpath.toStdString());
  if (!System::IsLoadablePath(path) && !System::IsSaveStatePath(path))
    return;

  event->acceptProposedAction();

  if (System::IsSaveStatePath(path))
  {
    g_core_thread->loadState(qpath);
    return;
  }
  else if (System::IsExePath(path) || System::IsPsfPath(path) || System::IsGPUDumpPath(path))
  {
    g_core_thread->bootOrSwitchNonDisc(qpath);
    return;
  }

  if (s_locals.system_valid)
    promptForDiscChange(qpath);
  else
    startFileOrChangeDisc(qpath);
}

void MainWindow::moveEvent(QMoveEvent* event)
{
  QMainWindow::moveEvent(event);

  if (g_log_window && g_log_window->isAttachedToMainWindow())
    g_log_window->reattachToMainWindow();
}

void MainWindow::resizeEvent(QResizeEvent* event)
{
  QMainWindow::resizeEvent(event);

  if (g_log_window && g_log_window->isAttachedToMainWindow())
    g_log_window->reattachToMainWindow();
}

void MainWindow::startupUpdateCheck()
{
  if (!Core::GetBaseBoolSettingValue(AutoUpdaterDialog::CONFIG_SECTION_NAME, "CheckAtStartup", true))
    return;

  checkForUpdates(false, false);
}

void MainWindow::updateDebugMenuVisibility()
{
  const bool visible = QtHost::ShouldShowDebugOptions();
  m_ui.menuDebug->menuAction()->setVisible(visible);
  m_ui.actionDebuggingSettings->setVisible(visible);
  m_ui.actionCPUDebugger->setVisible(visible); // so it doesn't appear in the toolbar
}

void MainWindow::refreshGameList(bool invalidate_cache)
{
  m_game_list_widget->refresh(invalidate_cache);
}

void MainWindow::cancelGameListRefresh()
{
  m_game_list_widget->cancelRefresh();
}

QIcon MainWindow::getIconForGame(const QString& path)
{
  return m_game_list_widget->getModel()->getIconForGame(path);
}

void MainWindow::requestShutdown(bool allow_confirm, bool allow_save_to_state, bool save_state, bool check_safety,
                                 bool check_pause, bool exit_fullscreen_ui, ExitAction exit_action)
{
  if (!QtHost::IsSystemValidOrStarting())
  {
    if (exit_fullscreen_ui && s_locals.fullscreen_ui_started)
      g_core_thread->stopFullscreenUI();

    if (exit_action != ExitAction::None)
    {
      m_pending_exit_action = exit_action;
      quit();
    }

    return;
  }

  // If we don't have a serial, we can't save state.
  allow_save_to_state &= !s_locals.current_game_serial.isEmpty();
  save_state &= allow_save_to_state;

  // Only confirm on UI thread because we need to display a msgbox.
  if (m_pending_exit_action == ExitAction::None && s_locals.system_valid && allow_confirm &&
      Core::GetBoolSettingValue(Settings::INTERFACE_SECTION_NAME, "ConfirmPowerOff", true))
  {
    // Hardcore mode restrictions.
    if (check_pause && !s_locals.system_paused && s_locals.achievements_hardcore_mode && allow_confirm)
    {
      Host::RunOnCoreThread(
        [allow_confirm, allow_save_to_state, save_state, check_safety, exit_fullscreen_ui, exit_action]() {
          if (!System::CanPauseSystem(true))
            return;

          Host::RunOnUIThread(
            [allow_confirm, allow_save_to_state, save_state, check_safety, exit_fullscreen_ui, exit_action]() {
              g_main_window->requestShutdown(allow_confirm, allow_save_to_state, save_state, check_safety, false,
                                             exit_fullscreen_ui, exit_action);
            });
        });

      return;
    }

    SystemLock lock(pauseAndLockSystem());

    QMessageBox* const msgbox =
      QtUtils::NewMessageBox(lock.getDialogParent(), QMessageBox::Question,
                             (exit_action != ExitAction::None) ? tr("Confirm Exit") : tr("Confirm Close"),
                             (exit_action != ExitAction::None) ? tr("Are you sure you want to exit the application?") :
                                                                 tr("Are you sure you want to close the current game?"),
                             QMessageBox::Yes | QMessageBox::No, QMessageBox::Yes);

    QCheckBox* const save_cb = new QCheckBox(tr("Save State For Resume"), msgbox);
    save_cb->setChecked(allow_save_to_state && save_state);
    save_cb->setEnabled(allow_save_to_state);
    msgbox->setCheckBox(save_cb);
    connect(msgbox, &QMessageBox::finished, this,
            [this, lock = std::move(lock), save_cb, allow_save_to_state, check_safety, check_pause, exit_fullscreen_ui,
             exit_action](int result) mutable {
              if (result != QMessageBox::Yes)
                return;

              // Don't switch back to fullscreen when we're shutting down anyway.
              if (!QtHost::IsFullscreenUIStarted())
                lock.cancelResume();

              const bool save_state = save_cb->isChecked();
              requestShutdown(false, allow_save_to_state, save_state, check_safety, check_pause, exit_fullscreen_ui,
                              exit_action);
            });
    msgbox->open();
    return;
  }

  // If we're running in batch mode, don't show the main window after shutting down.
  if (exit_action != ExitAction::None || QtHost::InBatchMode())
  {
    INFO_LOG("Setting pending main window close flag.");
    m_pending_exit_action = (exit_action != ExitAction::None) ? exit_action : ExitAction::Exit;
  }

  // If we're still starting, shut down first. Otherwise the FSUI shutdown will block until it finishes.
  if (s_locals.system_starting)
    System::CancelPendingStartup();

  // Stop fullscreen UI from reopening if requested.
  if (exit_fullscreen_ui && s_locals.fullscreen_ui_started)
    g_core_thread->stopFullscreenUI();

  // Now we can actually shut down the VM.
  g_core_thread->shutdownSystem(save_state, check_safety);
}

void MainWindow::requestExit(bool allow_confirm /* = true */)
{
  // this is block, because otherwise closeEvent() will also prompt
  requestShutdown(allow_confirm, true, g_settings.save_state_on_exit, true, true, true, ExitAction::Exit);
}

void MainWindow::requestRestart()
{
  requestShutdown(true, true, g_settings.save_state_on_exit, true, true, true, ExitAction::Restart);
}

void MainWindow::cancelPendingExit()
{
  m_pending_exit_action = ExitAction::None;
}

void MainWindow::onSettingsReloaded()
{
#ifdef _WIN32
  if (const bool disable_window_rounded_corners =
        Core::GetBaseBoolSettingValue(Settings::INTERFACE_SECTION_NAME, "DisableWindowRoundedCorners", false);
      disable_window_rounded_corners != s_locals.disable_window_rounded_corners)
  {
    s_locals.disable_window_rounded_corners = disable_window_rounded_corners;
    QtUtils::SetWindowRoundedCornerState(this, s_locals.disable_window_rounded_corners ? std::make_optional(false) :
                                                                                         std::nullopt);
    if (m_display_widget)
      m_display_widget->updateWindowRoundedCornerState();
  }
#endif

  // don't change state if temporary unfullscreened
  if (m_display_widget && !QtHost::IsSystemLocked() && !isRenderingFullscreen())
  {
    if (canRenderToMainWindow() != isRenderingToMain())
      g_core_thread->recreateRenderWindow();
    else
      updateLogWidget();
  }
  else
  {
    // log widget update must be deferred because updateRenderWindow() is asynchronous
    updateLogWidget();
  }

  LogWindow::updateSettings(false);
  TTYWindow::updateSettings(false);

  // don't refresh window state while setup wizard is running, i.e. no game and hidden
  if (isVisible() || s_locals.system_valid || s_locals.system_starting)
    updateWindowState();
}

std::optional<WindowInfo> MainWindow::getWindowInfo()
{
  if (!m_display_widget || isRenderingToMain())
    return QtUtils::GetWindowInfoForWidget(this, RenderAPI::None);
  else if (QWidget* widget = getDisplayContainer())
    return QtUtils::GetWindowInfoForWidget(widget, RenderAPI::None);
  else
    return std::nullopt;
}

void MainWindow::openMemoryCardEditor(const QString& card_a_path, const QString& card_b_path)
{
  bool any_cards_exist = false;

  for (const QString& card_path : {card_a_path, card_b_path})
  {
    if (!card_path.isEmpty())
    {
      if (QFile::exists(card_path))
      {
        any_cards_exist = true;
      }
      else if (QtUtils::MessageBoxQuestion(
                 this, tr("Memory Card Not Found"),
                 tr("Memory card '%1' does not exist. Do you want to create an empty memory card?").arg(card_path),
                 QMessageBox::Yes | QMessageBox::No) == QMessageBox::Yes)
      {
        Error error;
        if (MemoryCardEditorWindow::createMemoryCard(card_path, &error))
        {
          any_cards_exist = true;
        }
        else
        {
          QtUtils::AsyncMessageBox(this, QMessageBox::Critical, tr("Memory Card Not Found"),
                                   tr("Failed to create memory card '%1': %2")
                                     .arg(card_path)
                                     .arg(QString::fromStdString(error.GetDescription())));
          return;
        }
      }
    }
  }

  // don't open the editor if no cards exist and we requested one
  if (!any_cards_exist && (!card_a_path.isEmpty() || !card_b_path.isEmpty()))
    return;

  if (!m_memory_card_editor_window)
    m_memory_card_editor_window = new MemoryCardEditorWindow();

  QtUtils::ShowOrRaiseWindow(m_memory_card_editor_window, this);

  if (!card_a_path.isEmpty())
  {
    if (!m_memory_card_editor_window->setCardA(card_a_path))
    {
      QtUtils::AsyncMessageBox(
        m_memory_card_editor_window, QMessageBox::Critical, tr("Memory Card Not Found"),
        tr("Memory card '%1' could not be found. Try starting the game and saving to create it.").arg(card_a_path));
    }
  }
  if (!card_b_path.isEmpty())
  {
    if (!m_memory_card_editor_window->setCardB(card_b_path))
    {
      QtUtils::AsyncMessageBox(
        m_memory_card_editor_window, QMessageBox::Critical, tr("Memory Card Not Found"),
        tr("Memory card '%1' could not be found. Try starting the game and saving to create it.").arg(card_b_path));
    }
  }
}

void MainWindow::onAchievementsLoginRequested(Achievements::LoginRequestReason reason)
{
  auto lock = pauseAndLockSystem();

  AchievementLoginDialog* dlg = new AchievementLoginDialog(lock.getDialogParent(), reason);
  connect(dlg, &AchievementLoginDialog::finished, this, [lock = std::move(lock)]() {});
  dlg->open();
}

void MainWindow::onAchievementsLoginSuccess(const QString& username, quint32 points, quint32 casual_points,
                                            quint32 unread_messages)
{
  m_ui.statusBar->showMessage(tr("RA: Logged in as %1 (%2 points, %3 casual). %4 unread messages.")
                                .arg(username)
                                .arg(points)
                                .arg(casual_points)
                                .arg(unread_messages));

  // Automatically show the achievements column after first login. If the user has manually hidden it,
  // it will not be automatically shown again.
  if (!Core::GetBaseBoolSettingValue(GameList::UI_SECTION_NAME, "TriedShowingAchievementsColumn", false))
  {
    Core::SetBaseBoolSettingValue(GameList::UI_SECTION_NAME, "TriedShowingAchievementsColumn", true);
    m_game_list_widget->getListView()->setAndSaveColumnHidden(GameListModel::Column_Achievements, false);
  }
}

void MainWindow::onAchievementsActiveChanged(bool active)
{
  m_ui.actionToolsRefreshAchievementDatabase->setEnabled(active);
  m_ui.actionToolsRefreshAchievementProgress->setEnabled(active);
}

void MainWindow::onAchievementsHardcoreModeChanged(bool enabled)
{
  if (enabled)
  {
    QtUtils::CloseAndDeleteWindow(m_debugger_window);
    QtUtils::CloseAndDeleteWindow(m_memory_editor_window);
    QtUtils::CloseAndDeleteWindow(m_memory_scanner_window);
  }

  s_locals.achievements_hardcore_mode = enabled;
  updateEmulationActions();
}

bool MainWindow::onCreateAuxiliaryRenderWindow(RenderAPI render_api, qint32 x, qint32 y, quint32 width, quint32 height,
                                               const QString& title, const QString& icon_name,
                                               Host::AuxiliaryRenderWindowUserData userdata,
                                               Host::AuxiliaryRenderWindowHandle* handle, WindowInfo* wi, Error* error)
{
  AuxiliaryDisplayWidget* widget = AuxiliaryDisplayWidget::create(x, y, width, height, title, icon_name, userdata);
  if (!widget)
    return false;

#ifdef _WIN32
  if (s_locals.disable_window_rounded_corners)
    QtUtils::SetWindowRoundedCornerState(widget, false);
#endif

  const std::optional<WindowInfo>& owi = widget->getWindowInfo(render_api, error);
  if (!owi.has_value())
  {
    widget->destroy();
    return false;
  }

  *handle = widget;
  *wi = owi.value();
  return true;
}

void MainWindow::onDestroyAuxiliaryRenderWindow(Host::AuxiliaryRenderWindowHandle handle, QPoint* pos, QSize* size)
{
  AuxiliaryDisplayWidget* widget = static_cast<AuxiliaryDisplayWidget*>(handle);
  DebugAssert(widget);

  *pos = widget->pos();
  *size = widget->size();
  widget->destroy();
}

void MainWindow::onToolsMemoryCardEditorTriggered()
{
  openMemoryCardEditor(QString(), QString());
}

void MainWindow::onToolsCoverDownloaderTriggered()
{
  if (!m_cover_download_window)
  {
    m_cover_download_window = new CoverDownloadWindow();
    connect(m_cover_download_window, &CoverDownloadWindow::closed, this, [this]() {
      m_cover_download_window->deleteLater();
      m_cover_download_window = nullptr;
    });
  }

  QtUtils::ShowOrRaiseWindow(m_cover_download_window, this, true);
}

void MainWindow::onToolsRefreshAchievementDatabaseTriggered()
{
  QtAsyncTaskWithProgressDialog::create(
    this, TRANSLATE_STR("MainWindow", "Refresh Achievement Progress"), {}, false, true, 0, 0, 0.0f, true,
    [](ProgressCallback* progress) {
      Error error;
      const bool result = Achievements::RefreshGameList(progress, &error);
      return [error = std::move(error), result]() {
        if (!result)
          g_main_window->reportError(tr("Error"), QString::fromStdString(error.GetDescription()));

        g_main_window->m_ui.statusBar->showMessage(tr("RA: Updated achievement game database."));
        g_main_window->m_game_list_widget->getModel()->invalidateColumn(GameListModel::Column_Achievements);
      };
    });
}

void MainWindow::refreshAchievementProgress()
{
  QtAsyncTaskWithProgressDialog::create(
    this, TRANSLATE_STR("MainWindow", "Refresh Achievement Progress"), {}, false, true, 0, 0, 0.0f, true,
    [](ProgressCallback* progress) {
      Error error;
      const bool result = Achievements::RefreshAllProgressDatabase(progress, &error);
      return [error = std::move(error), result]() {
        if (!result)
          g_main_window->reportError(tr("Error"), QString::fromStdString(error.GetDescription()));

        g_main_window->m_ui.statusBar->showMessage(tr("RA: Updated achievement progress database."));
        g_main_window->m_game_list_widget->getModel()->invalidateColumn(GameListModel::Column_Achievements);
      };
    });
}

void MainWindow::onToolsStartMediaCaptureTriggered(bool audio, bool video)
{
  // uncheck those apart from the current
  m_ui.actionCaptureAudioOnly->setChecked(audio && !video);
  m_ui.actionCaptureVideoOnly->setChecked(video && !audio);
  m_ui.actionStartMediaCapture->setChecked(audio && video);

  if (!s_locals.system_valid)
  {
    // leave it for later, we'll fill in the boot params
    return;
  }

  const MediaCaptureMode mode =
    video ? (audio ? MediaCaptureMode::AudioAndVideo : MediaCaptureMode::VideoOnly) : MediaCaptureMode::AudioOnly;
  const MediaCaptureBackend backend = System::GetConfiguredMediaCaptureBackend();
  const MediaCapture::ContainerList containers =
    video ? MediaCapture::GetVideoContainerList(backend) : MediaCapture::GetAudioContainerList(backend);
  if (containers.empty())
  {
    updateMediaCaptureActions(MediaCaptureMode::MaxCount);
    QtUtils::AsyncMessageBox(this, QMessageBox::Critical, windowTitle(),
                             tr("No containers are available for the current backend."));
    return;
  }

  // configured container might be invalid
  std::string container = System::GetConfiguredMediaCaptureContainerForMode(mode);
  if (std::ranges::none_of(containers, [&](const auto& it) { return (it.first == container); }))
  {
    container =
      video ? Settings::DEFAULT_MEDIA_CAPTURE_VIDEO_CONTAINER : Settings::DEFAULT_MEDIA_CAPTURE_AUDIO_CONTAINER;
  }

  QString filter;
  QString selected_filter;
  for (const auto& [container_name, container_desc] : containers)
  {
    const QString this_filter =
      tr("%1 Files (*.%2)").arg(QString::fromStdString(container_desc), QString::fromStdString(container_name));
    if (container_name == container)
      selected_filter = this_filter;

    if (filter.length() > 0)
      filter.append(u";;"_s);
    filter.append(this_filter);
  }

  QString path =
    QString::fromStdString(System::GetNewMediaCapturePath(QtHost::GetCurrentGameTitle().toStdString(), container));
  path = QtUtils::GetSaveFileName(this, tr("Media Capture"), path, filter, &selected_filter);
  if (path.isEmpty())
  {
    updateMediaCaptureActions(MediaCaptureMode::MaxCount);
    return;
  }

  Host::RunOnCoreThread([path = path.toStdString(), mode]() { System::StartMediaCapture(mode, path); });
}

void MainWindow::onToolsStopMediaCaptureTriggered()
{
  m_ui.actionCaptureAudioOnly->setChecked(false);
  m_ui.actionCaptureVideoOnly->setChecked(false);
  m_ui.actionStartMediaCapture->setChecked(false);
  Host::RunOnCoreThread([]() { System::StopMediaCapture(); });
}

void MainWindow::onToolsMenuAboutToShow()
{
  // Sessions can only be started when the config doesn't already connect something to the port.
  const SIOLinkMode mode =
    Settings::ParseSIOLinkModeName(Core::GetTinyStringSettingValue(Settings::SIO_SECTION_NAME, "LinkMode"))
      .value_or(Settings::DEFAULT_SIO_LINK_MODE);
  const bool enabled = (s_locals.system_valid && mode == SIOLinkMode::OnDemand);
  m_ui.menuLinkCable->menuAction()->setEnabled(enabled);
  m_ui.menuLinkCable->setEnabled(enabled);
}

void MainWindow::onToolsLinkCableConnectTriggered()
{
  const int default_port = static_cast<int>(
    Core::GetUIntSettingValue(Settings::SIO_SECTION_NAME, "LinkPort", Settings::DEFAULT_SIO_LINK_PORT));

  // QUrl takes care of splitting the port.
  QUrl default_url;
  default_url.setHost(QString::fromStdString(
    Core::GetStringSettingValue(Settings::SIO_SECTION_NAME, "LinkAddress", Settings::DEFAULT_SIO_LINK_ADDRESS)));
  default_url.setPort(default_port);

  const QString text = QInputDialog::getText(this, tr("Connect Link Cable"), tr("Server address and port:"),
                                             QLineEdit::Normal, default_url.authority())
                         .trimmed();
  if (text.isEmpty())
  {
    updateLinkCableActions(SIOLinkMode::OnDemand);
    return;
  }

  const QUrl url(u"tcp://"_s + text);
  const int port = url.port(default_port);
  if (!url.isValid() || url.host().isEmpty() || port <= 0)
  {
    QtUtils::MessageBoxCritical(this, tr("Connect Link Cable"), tr("'%1' is not a valid address.").arg(text));
    updateLinkCableActions(SIOLinkMode::OnDemand);
    return;
  }

  Host::RunOnCoreThread([address = url.host().toStdString(), port = static_cast<u16>(port)]() mutable {
    System::StartLinkCableSession(SIOLinkMode::Client, std::move(address), port);
  });
}

void MainWindow::onToolsMemoryEditorTriggered()
{
  if (s_locals.achievements_hardcore_mode)
    return;

  QtUtils::ShowOrRaiseWindow(getMemoryEditorWindow(), this, true);
}

void MainWindow::onToolsMemoryScannerTriggered()
{
  if (s_locals.achievements_hardcore_mode)
    return;

  if (!m_memory_scanner_window)
  {
    m_memory_scanner_window = new MemoryScannerWindow();
    connect(m_memory_scanner_window, &MemoryScannerWindow::closed, this, [this]() {
      m_memory_scanner_window->deleteLater();
      m_memory_scanner_window = nullptr;
    });
  }

  QtUtils::ShowOrRaiseWindow(m_memory_scanner_window, this, true);
}

void MainWindow::onToolsISOBrowserTriggered()
{
  ISOBrowserWindow* ib = new ISOBrowserWindow();
  ib->setAttribute(Qt::WA_DeleteOnClose);
  ib->show();
  QtUtils::CenterWindowRelativeToParent(ib, this);
}

void MainWindow::openCPUDebugger()
{
  if (s_locals.achievements_hardcore_mode)
    return;

  if (!m_debugger_window)
  {
    m_debugger_window = new DebuggerWindow();
    connect(m_debugger_window, &DebuggerWindow::closed, this, [this]() {
      m_debugger_window->deleteLater();
      m_debugger_window = nullptr;
    });
  }

  QtUtils::ShowOrRaiseWindow(m_debugger_window, this, true);
}

void MainWindow::onToolsOpenDataDirectoryTriggered()
{
  QtUtils::OpenURL(this, QUrl::fromLocalFile(QString::fromStdString(EmuFolders::DataRoot)));
}

void MainWindow::onToolsOpenTextureDirectoryTriggered()
{
  QString dir = QString::fromStdString(EmuFolders::Textures);
  if (s_locals.system_valid && !s_locals.current_game_serial.isEmpty())
    dir = QStringLiteral("%1" FS_OSPATH_SEPARATOR_STR "%2").arg(dir, s_locals.current_game_serial);

  QtUtils::OpenURL(this, QUrl::fromLocalFile(dir));
}

AutoUpdaterDialog* MainWindow::createAutoUpdaterDialog(QWidget* parent, bool display_message)
{
  DebugAssert(parent);

  // The user could click Check for Updates while an update check is in progress.
  // Don't show an incomplete dialog in this case.
  if (m_auto_updater_dialog)
  {
    // Only raise it if it is waiting.
    if (m_auto_updater_dialog && m_auto_updater_dialog->areUpdatesAvailable())
      showAutoUpdaterWindow();

    return nullptr;
  }

  m_auto_updater_dialog = new AutoUpdaterDialog(parent);

  // display status message indicating check is in progress
  // technically this could conflict with the game list refresh, but this is only for manual update checks.
  // by that point the game list refresh should have completed anyway
  if (display_message && parent == this)
  {
    setProgressBar(0, 0);
    m_ui.statusBar->showMessage(tr("Checking for updates..."));

    connect(m_auto_updater_dialog, &AutoUpdaterDialog::updateCheckCompleted, this, [this](bool) {
      clearProgressBar();
      m_ui.statusBar->clearMessage();
    });
  }

  connect(m_auto_updater_dialog, &AutoUpdaterDialog::closed, this, [this]() {
    if (!m_auto_updater_dialog)
      return;

    m_auto_updater_dialog->deleteLater();
    m_auto_updater_dialog = nullptr;
  });

  connect(m_auto_updater_dialog, &AutoUpdaterDialog::updateCheckCompleted, this, [this](bool update_available) {
    if (!m_auto_updater_dialog)
      return;

    if (update_available)
    {
      showAutoUpdaterWindow();
    }
    else
    {
      // NOTE: Looks terrifying, but it uses deleteLater() so it's okay.
      m_auto_updater_dialog->disconnect(m_auto_updater_dialog, &AutoUpdaterDialog::closed, this, nullptr);
      QtUtils::CloseAndDeleteWindow(m_auto_updater_dialog);
    }
  });

  return m_auto_updater_dialog;
}

void MainWindow::checkForUpdates(bool display_message, bool ignore_skipped_updates)
{
  AutoUpdaterDialog* const dialog = createAutoUpdaterDialog(this, display_message);
  if (!dialog)
    return;

  m_auto_updater_dialog->queueUpdateCheck(display_message, ignore_skipped_updates);
}

void MainWindow::showAutoUpdaterWindow()
{
  if (isRenderingFullscreen())
  {
    // Gotta get out of fullscreen first.
    g_core_thread->setFullscreenWithCompletionHandler(false, []() { g_main_window->showAutoUpdaterWindow(); });
    return;
  }

  if (m_auto_updater_dialog->isVisible())
  {
    QtUtils::ShowOrRaiseWindow(m_auto_updater_dialog);
    return;
  }

  // If the main window cannot be shown (e.g. render to separate), then don't make it window-modal.
  // Otherwise it ends as a sheet on MacOS, and leaves an empty main window behind.
  if (!isVisible())
    m_auto_updater_dialog->show();
  else
    m_auto_updater_dialog->open();
}

void* MainWindow::getNativeWindowId()
{
  return (void*)winId();
}

void MainWindow::onDebugLogChannelsMenuAboutToShow()
{
  m_ui.menuLogChannels->clear();
  LogWindow::populateFilterMenu(m_ui.menuLogChannels);
}

void MainWindow::onDebugCDROMLidStateChanged()
{
  const bool manual_control = !m_ui.actionCDROMLidStateAutomatic->isChecked();
  const bool manual_open = (manual_control && m_ui.actionCDROMLidStateOpen->isChecked());
  Host::RunOnCoreThread([manual_control, manual_open]() { System::SetCDROMLidState(manual_control, manual_open); });
}

MainWindow::SystemLock MainWindow::pauseAndLockSystem()
{
  // To switch out of fullscreen when displaying a popup, or not to?
  // For Windows, with driver's direct scanout, what renders behind tends to be hit and miss.
  // We can't draw anything over exclusive fullscreen, so get out of it in that case.
  // Wayland's a pain as usual, we need to recreate the window, which means there'll be a brief
  // period when there's no window, and Qt might shut us down. So avoid it there.
  // On MacOS, it forces a workspace switch, which is kinda jarring.

#ifndef __APPLE__
  const bool was_fullscreen = isRenderingFullscreen();
#else
  const bool was_fullscreen = false;
#endif
  const bool was_paused = !s_locals.system_valid || s_locals.system_paused;

  // Have to do this early to avoid making the main window visible.
  s_locals.system_locked.fetch_add(1, std::memory_order_release);

  // We need to switch out of exclusive fullscreen before we can display our popup.
  // However, we do not want to switch back to render-to-main, the window might have generated this event.
  if (was_fullscreen)
  {
    g_core_thread->setFullscreen(false);

    // Container could change... thanks Wayland.
    QtUtils::ProcessEventsWithSleep(QEventLoop::ExcludeUserInputEvents, [this]() { return isRenderingFullscreen(); });
  }

  if (!was_paused)
  {
    g_core_thread->setSystemPaused(true);

    // Need to wait for the pause to go through, and make the main window visible if needed.
    QtUtils::ProcessEventsWithSleep(QEventLoop::ExcludeUserInputEvents, []() { return !s_locals.system_paused; });
  }

  // Now we'll either have a borderless window, or a regular window (if we were exclusive fullscreen).
  QWidget* dialog_parent = getDisplayContainer();
  if (!dialog_parent || dialog_parent->parent())
    dialog_parent = this;

  return SystemLock(dialog_parent, was_paused, was_fullscreen);
}

MainWindow::SystemLock::SystemLock(QWidget* dialog_parent, bool was_paused, bool was_fullscreen)
  : m_dialog_parent(dialog_parent), m_was_paused(was_paused), m_was_fullscreen(was_fullscreen), m_valid(true)
{
}

MainWindow::SystemLock::SystemLock(SystemLock&& lock)
  : m_dialog_parent(lock.m_dialog_parent), m_was_paused(lock.m_was_paused), m_was_fullscreen(lock.m_was_fullscreen),
    m_valid(true)
{
  Assert(lock.m_valid);
  lock.m_dialog_parent = nullptr;
  lock.m_was_paused = true;
  lock.m_was_fullscreen = false;
  lock.m_valid = false;
}

MainWindow::SystemLock::~SystemLock()
{
  if (!m_valid)
    return;

  DebugAssert(s_locals.system_locked.load(std::memory_order_relaxed) > 0);
  s_locals.system_locked.fetch_sub(1, std::memory_order_release);
  if (m_was_fullscreen)
    g_core_thread->setFullscreen(true);
  if (!m_was_paused)
    g_core_thread->setSystemPaused(false);
}

void MainWindow::SystemLock::cancelResume()
{
  m_was_paused = true;
  m_was_fullscreen = false;
}

bool QtHost::IsSystemLocked()
{
  return (s_locals.system_locked.load(std::memory_order_acquire) > 0);
}

#ifdef RC_CLIENT_SUPPORTS_RAINTEGRATION

#include "core/achievements.h"
#include "core/achievements_private.h"

#include "rc_client_raintegration.h"

void MainWindow::onRAIntegrationMenuChanged()
{
  const auto lock = Achievements::GetLock();

  if (!Achievements::IsUsingRAIntegration())
  {
    if (m_raintegration_menu)
    {
      m_ui.menuBar->removeAction(m_raintegration_menu->menuAction());
      m_raintegration_menu->deleteLater();
      m_raintegration_menu = nullptr;
    }

    return;
  }

  if (!m_raintegration_menu)
  {
    m_raintegration_menu = new QMenu(QStringLiteral("&RAIntegration"));
    QtUtils::StylePopupMenu(m_raintegration_menu);
    m_ui.menuBar->insertMenu(m_ui.menuDebug->menuAction(), m_raintegration_menu);
  }

  m_raintegration_menu->clear();

  const rc_client_raintegration_menu_t* menu = rc_client_raintegration_get_menu(Achievements::GetClient());
  if (!menu)
    return;

  for (const rc_client_raintegration_menu_item_t& item :
       std::span<const rc_client_raintegration_menu_item_t>(menu->items, menu->num_items))
  {
    if (item.id == 0)
    {
      m_raintegration_menu->addSeparator();
      continue;
    }

    QAction* action = m_raintegration_menu->addAction(QString::fromUtf8(item.label));
    action->setEnabled(item.enabled != 0);
    action->setCheckable(item.checked != 0);
    action->setChecked(item.checked != 0);
    connect(action, &QAction::triggered, this, [id = item.id]() {
      const auto lock = Achievements::GetLock();
      if (!Achievements::IsUsingRAIntegration())
        return;

      rc_client_raintegration_activate_menu_item(Achievements::GetClient(), id);
    });
  }
}

void MainWindow::notifyRAIntegrationOfWindowChange()
{
  HWND hwnd = static_cast<HWND>((void*)winId());

  {
    const auto lock = Achievements::GetLock();
    if (!Achievements::IsUsingRAIntegration())
      return;

    rc_client_raintegration_update_main_window_handle(Achievements::GetClient(), hwnd);
  }

  onRAIntegrationMenuChanged();
}

void Host::OnRAIntegrationMenuChanged()
{
  QMetaObject::invokeMethod(g_main_window, &MainWindow::onRAIntegrationMenuChanged, Qt::QueuedConnection);
}

#else // RC_CLIENT_SUPPORTS_RAINTEGRATION

void MainWindow::onRAIntegrationMenuChanged()
{
  // has to be stubbed out because otherwise moc won't find it
}

void MainWindow::notifyRAIntegrationOfWindowChange()
{
}

#endif // RC_CLIENT_SUPPORTS_RAINTEGRATION
