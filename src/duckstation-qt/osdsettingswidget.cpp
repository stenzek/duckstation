// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "osdsettingswidget.h"
#include "qtutils.h"
#include "settingswindow.h"
#include "settingwidgetbinder.h"

#include "core/fullscreenui_widgets.h"
#include "core/settings.h"
#include "core/video_thread.h"

#include "util/imgui_manager.h"

#include "common/error.h"

#include "moc_osdsettingswidget.cpp"

OSDSettingsWidget::OSDSettingsWidget(SettingsWindow* dialog, QWidget* parent) : QWidget(parent), m_dialog(dialog)
{
  SettingsInterface* sif = dialog->getSettingsInterface();

  m_ui.setupUi(this);
  setupAdditionalUi();

  SettingWidgetBinder::BindWidgetToIntSetting(sif, m_ui.osdScale, Settings::DISPLAY_SECTION_NAME, "OSDScale",
                                              static_cast<int>(GPUSettings::DEFAULT_OSD_SCALE));
  SettingWidgetBinder::BindWidgetToFloatSetting(sif, m_ui.osdMargin, Settings::DISPLAY_SECTION_NAME, "OSDMargin",
                                                ImGuiManager::DEFAULT_SCREEN_MARGIN);
  if (!m_dialog->isPerGameSettings())
  {
    SettingWidgetBinder::BindWidgetToStringSetting(sif, m_ui.fullscreenUITheme, Settings::UI_SECTION_NAME,
                                                   "FullscreenUITheme");
    SettingWidgetBinder::BindWidgetToStringSetting(sif, m_ui.imguiFont, Settings::INTERFACE_SECTION_NAME,
                                                   "ImGuiTextFont", ImGuiManager::GetDefaultTextFontName());
    SettingWidgetBinder::BindWidgetToStringSetting(sif, m_ui.imguiFixedFont, Settings::INTERFACE_SECTION_NAME,
                                                   "ImGuiFixedFont", ImGuiManager::GetDefaultFixedFontName());
    connect(m_ui.fullscreenUITheme, &QComboBox::currentIndexChanged, g_core_thread,
            &CoreThread::updateFullscreenUITheme);
    connect(m_ui.imguiFont, &QComboBox::currentIndexChanged, g_core_thread, []() {
      // don't bother if nothing is running
      if (VideoThread::IsFullscreenUIRequested() || VideoThread::IsGPUBackendRequested())
        VideoThread::RunOnThread(&ImGuiManager::UpdateTextFont);
    });
    connect(m_ui.imguiFixedFont, &QComboBox::currentIndexChanged, g_core_thread, []() {
      // don't bother if nothing is running
      if (VideoThread::IsFullscreenUIRequested() || VideoThread::IsGPUBackendRequested())
        VideoThread::RunOnThread(&ImGuiManager::UpdateFixedFont);
    });
  }
  else
  {
    QtUtils::SafeDeleteWidget(m_ui.fullscreenUITheme);
    QtUtils::SafeDeleteWidget(m_ui.fullscreenUIThemeLabel);
    QtUtils::SafeDeleteWidget(m_ui.imguiFont);
    QtUtils::SafeDeleteWidget(m_ui.imguiFontLabel);
    QtUtils::SafeDeleteWidget(m_ui.imguiFixedFont);
    QtUtils::SafeDeleteWidget(m_ui.imguiFixedFontLabel);
  }

  SettingWidgetBinder::BindWidgetToEnumSetting(sif, m_ui.osdMessageLocation, Settings::DISPLAY_SECTION_NAME,
                                               "OSDMessageLocation", &Settings::ParseNotificationLocation,
                                               &Settings::GetNotificationLocationName,
                                               &Settings::GetNotificationLocationDisplayName,
                                               Settings::DEFAULT_OSD_MESSAGE_LOCATION, NotificationLocation::MaxCount);
  SettingWidgetBinder::BindWidgetToBoolSetting(sif, m_ui.showMessages, Settings::DISPLAY_SECTION_NAME,
                                               "ShowOSDMessages", true);
  SettingWidgetBinder::BindWidgetToBoolSetting(sif, m_ui.showStatusIndicators, Settings::DISPLAY_SECTION_NAME,
                                               "ShowStatusIndicators", true);
  SettingWidgetBinder::BindWidgetToBoolSetting(sif, m_ui.animateMessages, Settings::DISPLAY_SECTION_NAME,
                                               "AnimateOSDMessages", true);
  SettingWidgetBinder::BindWidgetToBoolSetting(sif, m_ui.blurMessageBackgrounds, Settings::DISPLAY_SECTION_NAME,
                                               "BlurOSDMessageBackgrounds", true);
  SettingWidgetBinder::BindWidgetToBoolSetting(sif, m_ui.showFPS, Settings::DISPLAY_SECTION_NAME, "ShowFPS", false);
  SettingWidgetBinder::BindWidgetToBoolSetting(sif, m_ui.showSpeed, Settings::DISPLAY_SECTION_NAME, "ShowSpeed", false);
  SettingWidgetBinder::BindWidgetToBoolSetting(sif, m_ui.showResolution, Settings::DISPLAY_SECTION_NAME,
                                               "ShowResolution", false);
  SettingWidgetBinder::BindWidgetToBoolSetting(sif, m_ui.showCPU, Settings::DISPLAY_SECTION_NAME, "ShowCPU", false);
  SettingWidgetBinder::BindWidgetToBoolSetting(sif, m_ui.showGPU, Settings::DISPLAY_SECTION_NAME, "ShowGPU", false);
  SettingWidgetBinder::BindWidgetToBoolSetting(sif, m_ui.showInput, Settings::DISPLAY_SECTION_NAME, "ShowInputs",
                                               false);
  SettingWidgetBinder::BindWidgetToBoolSetting(sif, m_ui.showGPUStatistics, Settings::DISPLAY_SECTION_NAME,
                                               "ShowGPUStatistics", false);
  SettingWidgetBinder::BindWidgetToBoolSetting(sif, m_ui.showLatencyStatistics, Settings::DISPLAY_SECTION_NAME,
                                               "ShowLatencyStatistics", false);
  SettingWidgetBinder::BindWidgetToBoolSetting(sif, m_ui.showSIOStatistics, Settings::DISPLAY_SECTION_NAME,
                                               "ShowSIOStatistics", false);
  SettingWidgetBinder::BindWidgetToBoolSetting(sif, m_ui.showFrameTimes, Settings::DISPLAY_SECTION_NAME,
                                               "ShowFrameTimes", false);
  SettingWidgetBinder::BindWidgetToBoolSetting(sif, m_ui.showSettings, Settings::DISPLAY_SECTION_NAME,
                                               "ShowEnhancements", false);
  SettingWidgetBinder::BindWidgetToBoolSetting(sif, m_ui.showFrameNumber, Settings::DISPLAY_SECTION_NAME,
                                               "ShowFrameNumber", false);

  SettingWidgetBinder::BindWidgetToFloatSetting(
    sif, m_ui.osdErrorDuration, Settings::DISPLAY_SECTION_NAME, "OSDErrorDuration",
    Settings::DEFAULT_DISPLAY_OSD_MESSAGE_DURATIONS[static_cast<size_t>(OSDMessageType::Error)]);
  SettingWidgetBinder::BindWidgetToFloatSetting(
    sif, m_ui.osdWarningDuration, Settings::DISPLAY_SECTION_NAME, "OSDWarningDuration",
    Settings::DEFAULT_DISPLAY_OSD_MESSAGE_DURATIONS[static_cast<size_t>(OSDMessageType::Warning)]);
  SettingWidgetBinder::BindWidgetToFloatSetting(
    sif, m_ui.osdInformationDuration, Settings::DISPLAY_SECTION_NAME, "OSDInfoDuration",
    Settings::DEFAULT_DISPLAY_OSD_MESSAGE_DURATIONS[static_cast<size_t>(OSDMessageType::Info)]);
  SettingWidgetBinder::BindWidgetToFloatSetting(
    sif, m_ui.osdQuickDuration, Settings::DISPLAY_SECTION_NAME, "OSDQuickDuration",
    Settings::DEFAULT_DISPLAY_OSD_MESSAGE_DURATIONS[static_cast<size_t>(OSDMessageType::Quick)]);

  connect(m_ui.showMessages, &QCheckBox::checkStateChanged, this, &OSDSettingsWidget::onOSDShowMessagesChanged);
  onOSDShowMessagesChanged();

  dialog->registerWidgetHelp(
    m_ui.osdScale, tr("Display Scale"), QStringLiteral("%1%").arg(static_cast<int>(GPUSettings::DEFAULT_OSD_SCALE)),
    tr("Changes the size at which on-screen elements, including status and messages are displayed."));
  dialog->registerWidgetHelp(m_ui.osdMargin, tr("Display Margins"),
                             QStringLiteral("%1px").arg(static_cast<int>(ImGuiManager::DEFAULT_SCREEN_MARGIN)),
                             tr("Determines the margin between the edge of the screen and on-screen messages."));
  if (!m_dialog->isPerGameSettings())
  {
    dialog->registerWidgetHelp(
      m_ui.fullscreenUITheme, tr("Theme"), tr("Automatic"),
      tr("Determines the theme to use for on-screen display elements and the Big Picture UI."));
    dialog->registerWidgetHelp(
      m_ui.imguiFont, tr("Font"),
      m_ui.imguiFont->itemText(m_ui.imguiFont->findData(QString::fromUtf8(ImGuiManager::GetDefaultTextFontName()))),
      tr("Determines the font to use for on-screen display elements and the Big Picture UI."));
    dialog->registerWidgetHelp(m_ui.imguiFixedFont, tr("Overlay Font"),
                               m_ui.imguiFixedFont->itemText(m_ui.imguiFixedFont->findData(
                                 QString::fromUtf8(ImGuiManager::GetDefaultFixedFontName()))),
                               tr("Determines the font to use for the performance overlay."));
  }
  dialog->registerWidgetHelp(
    m_ui.showMessages, tr("Show Messages"), tr("Checked"),
    tr("Shows on-screen-display messages when events occur such as save states being created/loaded, screenshots being "
       "taken, etc. Errors and warnings are still displayed regardless of this setting."));
  dialog->registerWidgetHelp(m_ui.showStatusIndicators, tr("Show Status Indicators"), tr("Checked"),
                             tr("Shows indicators on screen when the system is not running in its \"normal\" state. "
                                "For example, fast forwarding, or being paused."));
  dialog->registerWidgetHelp(m_ui.animateMessages, tr("Animate Messages"), tr("Checked"),
                             tr("Enables animation for on-screen messages when they appear and disappear."));
  dialog->registerWidgetHelp(
    m_ui.blurMessageBackgrounds, tr("Blur Message Backgrounds"), tr("Checked"),
    tr("Enables a blur effect on the background behind on-screen messages to improve readability."));
  dialog->registerWidgetHelp(
    m_ui.osdMessageLocation, tr("Message Location"),
    QString::fromStdString(Settings::GetNotificationLocationDisplayName(Settings::DEFAULT_OSD_MESSAGE_LOCATION)),
    tr("Selects which location on the screen messages are displayed."));
  dialog->registerWidgetHelp(m_ui.showResolution, tr("Show Resolution"), tr("Unchecked"),
                             tr("Shows the resolution of the game in the top-right corner of the display."));
  dialog->registerWidgetHelp(
    m_ui.showSpeed, tr("Show Emulation Speed"), tr("Unchecked"),
    tr("Shows the current emulation speed of the system in the top-right corner of the display as a percentage."));
  dialog->registerWidgetHelp(m_ui.showFPS, tr("Show FPS"), tr("Unchecked"),
                             tr("Shows the internal frame rate of the game in the top-right corner of the display."));
  dialog->registerWidgetHelp(
    m_ui.showCPU, tr("Show CPU Usage"), tr("Unchecked"),
    tr("Shows the host's CPU usage of each system thread in the top-right corner of the display."));
  dialog->registerWidgetHelp(m_ui.showGPU, tr("Show GPU Usage"), tr("Unchecked"),
                             tr("Shows the host's GPU usage in the top-right corner of the display."));
  dialog->registerWidgetHelp(m_ui.showGPUStatistics, tr("Show GPU Statistics"), tr("Unchecked"),
                             tr("Shows information about the emulated GPU in the top-right corner of the display."));
  dialog->registerWidgetHelp(
    m_ui.showLatencyStatistics, tr("Show Latency Statistics"), tr("Unchecked"),
    tr("Shows information about input and audio latency in the top-right corner of the display."));
  dialog->registerWidgetHelp(
    m_ui.showSIOStatistics, tr("Show SIO Statistics"), tr("Unchecked"),
    tr("Shows serial port transfer rates in the top-right corner of the display. Link cable connections also show the "
       "emulated latency and time spent waiting for the other system."));
  dialog->registerWidgetHelp(
    m_ui.showFrameTimes, tr("Show Frame Times"), tr("Unchecked"),
    tr("Shows the history of frame rendering times as a graph in the top-right corner of the display."));
  dialog->registerWidgetHelp(
    m_ui.showInput, tr("Show Controller Input"), tr("Unchecked"),
    tr("Shows the current controller state of the system in the bottom-left corner of the display."));
  dialog->registerWidgetHelp(m_ui.showSettings, tr("Show Settings"), tr("Unchecked"),
                             tr("Shows a summary of current settings in the bottom-right corner of the display."));
  dialog->registerWidgetHelp(m_ui.showFrameNumber, tr("Show Frame Number"), tr("Unchecked"),
                             tr("Shows the number of the current frame in the top-right corner of the display."));
}

OSDSettingsWidget::~OSDSettingsWidget() = default;

void OSDSettingsWidget::setupAdditionalUi()
{
  if (!m_dialog->isPerGameSettings())
  {
    auto populate_combobox = [](QComboBox* cb, std::span<const char* const> values, const auto& display_names) {
      for (size_t i = 0; i < values.size(); i++)
        cb->addItem(QString::fromUtf8(QByteArrayView(display_names[i])), QString::fromUtf8(values[i]));
    };
    populate_combobox(m_ui.fullscreenUITheme, FullscreenUI::GetThemeNames(),
                      FullscreenUI::GetLocalizedThemeDisplayNames());
    populate_combobox(m_ui.imguiFont, ImGuiManager::GetTextFontNames(), ImGuiManager::GetTextFontDisplayNames());
    populate_combobox(m_ui.imguiFixedFont, ImGuiManager::GetFixedFontNames(), ImGuiManager::GetFixedFontDisplayNames());
  }
}

void OSDSettingsWidget::onOSDShowMessagesChanged()
{
  const bool enabled = m_dialog->getEffectiveBoolValue(Settings::DISPLAY_SECTION_NAME, "ShowOSDMessages", true);

  // Errors/warnings are always shown.

  m_ui.osdInformationDurationLabel->setEnabled(enabled);
  m_ui.osdInformationDuration->setEnabled(enabled);
  m_ui.osdQuickDurationLabel->setEnabled(enabled);
  m_ui.osdQuickDuration->setEnabled(enabled);
}
