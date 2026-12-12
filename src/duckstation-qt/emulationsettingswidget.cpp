// SPDX-FileCopyrightText: 2019-2025 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "emulationsettingswidget.h"
#include "core/system.h"
#include "qtutils.h"
#include "settingswindow.h"
#include "settingwidgetbinder.h"

#include "util/translation.h"

#include <QtCore/QPointer>
#include <QtCore/QSignalBlocker>
#include <algorithm>
#include <cmath>
#include <limits>

#include "moc_emulationsettingswidget.cpp"

static void BindSpeedControl(SettingsInterface* sif, PercentSelector* selector, const char* setting_name,
                             float default_value)
{
  static constexpr const u16 SPEED_PRESETS[] = {10,  25,  50,  75,  100, 125, 150, 175, 200, 250,
                                                300, 350, 400, 450, 500, 600, 700, 800, 900, 1000};

  // Zero is unlimited, which is below the range so the step buttons go from 100% instead.
  selector->setRange(1, 2000);
  selector->setStep(10);
  selector->setStepOrigin(100);
  selector->addPreset(0, QCoreApplication::translate("EmulationSettingsWidget", "Unlimited"));
  for (const u16 percent : SPEED_PRESETS)
  {
    selector->addPreset(percent, (percent == 100) ?
                                   QCoreApplication::translate("EmulationSettingsWidget", "100% (Normal Speed)") :
                                   QString());
  }

  SettingWidgetBinder::BindWidgetToNormalizedSetting(sif, selector, Settings::INTERFACE_SECTION_NAME, setting_name,
                                                     100.0f, default_value);
}

EmulationSettingsWidget::EmulationSettingsWidget(SettingsWindow* dialog, QWidget* parent)
  : QWidget(parent), m_dialog(dialog)
{
  SettingsInterface* sif = dialog->getSettingsInterface();

  m_ui.setupUi(this);

  SettingWidgetBinder::BindWidgetToBoolSetting(sif, m_ui.vsync, Settings::DISPLAY_SECTION_NAME, "VSync", false);
  SettingWidgetBinder::BindWidgetToBoolSetting(sif, m_ui.syncToHostRefreshRate, Settings::INTERFACE_SECTION_NAME,
                                               "SyncToHostRefreshRate", false);
  SettingWidgetBinder::BindWidgetToBoolSetting(sif, m_ui.optimalFramePacing, Settings::DISPLAY_SECTION_NAME,
                                               "OptimalFramePacing", Settings::DEFAULT_OPTIMAL_FRAME_PACING);
  SettingWidgetBinder::BindWidgetToBoolSetting(sif, m_ui.preFrameSleep, Settings::DISPLAY_SECTION_NAME, "PreFrameSleep",
                                               false);
  SettingWidgetBinder::BindWidgetToBoolSetting(sif, m_ui.skipPresentingDuplicateFrames, Settings::DISPLAY_SECTION_NAME,
                                               "SkipPresentingDuplicateFrames", false);
  SettingWidgetBinder::BindWidgetToFloatSetting(sif, m_ui.preFrameSleepBuffer, Settings::DISPLAY_SECTION_NAME,
                                                "PreFrameSleepBuffer",
                                                Settings::DEFAULT_DISPLAY_PRE_FRAME_SLEEP_BUFFER);
  SettingWidgetBinder::BindWidgetToEnumSetting(
    sif, m_ui.mailboxPresentation, Settings::DISPLAY_SECTION_NAME, "MailboxPresentation",
    &Settings::ParseSettingOverrideModeName, &Settings::GetSettingOverrideModeName,
    &Settings::GetSettingOverrideModeDisplayName, SettingOverrideMode::Automatic, SettingOverrideMode::Count);
  SettingWidgetBinder::BindWidgetToBoolSetting(sif, m_ui.rewindEnable, Settings::INTERFACE_SECTION_NAME, "RewindEnable",
                                               false);
  SettingWidgetBinder::BindWidgetToBoolSetting(sif, m_ui.useSoftwareRendererForMemoryStates, Settings::GPU_SECTION_NAME,
                                               "UseSoftwareRendererForMemoryStates", false);
  SettingWidgetBinder::BindWidgetToFloatSetting(sif, m_ui.rewindSaveFrequency, Settings::INTERFACE_SECTION_NAME,
                                                "RewindFrequency", 10.0f);
  SettingWidgetBinder::BindWidgetToIntSetting(sif, m_ui.rewindSaveSlots, Settings::INTERFACE_SECTION_NAME,
                                              "RewindSaveSlots", 10);
  SettingWidgetBinder::BindWidgetToIntSetting(sif, m_ui.runaheadFrames, Settings::INTERFACE_SECTION_NAME,
                                              "RunaheadFrameCount", 0);
  SettingWidgetBinder::BindWidgetToBoolSetting(sif, m_ui.runaheadForAnalogInput, Settings::INTERFACE_SECTION_NAME,
                                               "RunaheadForAnalogInput", false);

  BindSpeedControl(sif, m_ui.normalSpeed, "EmulationSpeed", 1.0f);
  BindSpeedControl(sif, m_ui.fastForwardSpeed, "FastForwardSpeed", 0.0f);
  BindSpeedControl(sif, m_ui.turboSpeed, "TurboSpeed", 0.0f);
  connect(m_ui.vsync, &QCheckBox::checkStateChanged, this, &EmulationSettingsWidget::onVSyncChanged);
  connect(m_ui.syncToHostRefreshRate, &QCheckBox::checkStateChanged, this,
          &EmulationSettingsWidget::updateSkipDuplicateFramesEnabled);
  connect(m_ui.optimalFramePacing, &QCheckBox::checkStateChanged, this,
          &EmulationSettingsWidget::onOptimalFramePacingChanged);
  connect(m_ui.preFrameSleep, &QCheckBox::checkStateChanged, this, &EmulationSettingsWidget::onPreFrameSleepChanged);

  connect(m_ui.rewindEnable, &QCheckBox::checkStateChanged, this, &EmulationSettingsWidget::updateRewind);
  connect(m_ui.useSoftwareRendererForMemoryStates, &QCheckBox::checkStateChanged, this,
          &EmulationSettingsWidget::updateRewind);
  connect(m_ui.rewindSaveFrequency, &QDoubleSpinBox::valueChanged, this, &EmulationSettingsWidget::updateRewind);
  connect(m_ui.rewindSaveSlots, &QSpinBox::valueChanged, this, &EmulationSettingsWidget::updateRewind);
  connect(m_ui.runaheadFrames, &QComboBox::currentIndexChanged, this, &EmulationSettingsWidget::updateRewind);

  dialog->registerWidgetHelp(
    m_ui.normalSpeed, tr("Emulation Speed"), "100%",
    tr("Sets the target emulation speed. It is not guaranteed that this speed will be reached, "
       "and if not, the emulator will run as fast as it can manage."));
  dialog->registerWidgetHelp(
    m_ui.fastForwardSpeed, tr("Fast Forward Speed"), tr("User Preference"),
    tr("Sets the fast forward speed. This speed will be used when the fast forward hotkey is pressed/toggled."));
  dialog->registerWidgetHelp(
    m_ui.turboSpeed, tr("Turbo Speed"), tr("User Preference"),
    tr("Sets the turbo speed. This speed will be used when the turbo hotkey is pressed/toggled. Turboing will take "
       "priority over fast forwarding if both hotkeys are pressed/toggled."));
  dialog->registerWidgetHelp(
    m_ui.vsync, tr("Vertical Sync (VSync)"), tr("Unchecked"),
    tr("Waits for your display to refresh before showing each frame. This stops tearing, where the top and bottom of "
       "the screen show different frames. <strong>Leave this on if you have a GSync/FreeSync display, or you can still "
       "get tearing.</strong>"));
  dialog->registerWidgetHelp(
    m_ui.syncToHostRefreshRate, tr("Sync To Host Refresh Rate"), tr("Unchecked"),
    tr("Runs the game very slightly faster or slower so its frame rate exactly matches your display's refresh rate. "
       "With VSync on, this gives the smoothest motion, but the game may run up to 1% faster than it should. It has no "
       "effect if the two rates are too far apart. <strong>Turn this off if you have a GSync/FreeSync display, since "
       "the display already changes its refresh rate to match the game.</strong>"));
  dialog->registerWidgetHelp(
    m_ui.optimalFramePacing, tr("Optimal Frame Pacing"),
    Settings::DEFAULT_OPTIMAL_FRAME_PACING ? tr("Checked") : tr("Unchecked"),
    tr("Shows every frame the game draws, evenly spaced, for the smoothest motion. Only turn this off if your computer "
       "can't keep the game at full speed. With it off, an occasional slow frame is less likely to cause stuttering or "
       "crackling sound, but motion won't be as even."));
  dialog->registerWidgetHelp(
    m_ui.preFrameSleep, tr("Reduce Input Latency"), tr("Unchecked"),
    tr("Reduces input latency by delaying the start of frame until closer to the presentation time. This may cause "
       "dropped frames on slower systems with higher frame time variance, if the buffer size is not sufficient."));
  dialog->registerWidgetHelp(m_ui.preFrameSleepBuffer, tr("Frame Time Buffer"),
                             tr("%1 ms").arg(Settings::DEFAULT_DISPLAY_PRE_FRAME_SLEEP_BUFFER),
                             tr("Specifies the amount of buffer time added, which reduces the additional sleep time "
                                "introduced. Higher values increase input latency, but decrease the risk of overrun, "
                                "or missed frames. Lower values require faster hardware."));
  dialog->registerWidgetHelp(
    m_ui.skipPresentingDuplicateFrames, tr("Skip Duplicate Frame Display"), tr("Unchecked"),
    tr("Skips the presentation/display of frames that are not unique. Can be combined with driver-level frame "
       "generation to increase perceptible frame rate. Can result in worse frame pacing, and is not compatible with "
       "syncing to host refresh."));
  dialog->registerWidgetHelp(
    m_ui.mailboxPresentation, tr("Mailbox Presentation"), tr("Automatic"),
    tr("Controls whether Mailbox (triple-buffered) or FIFO (double-buffered) presentation is used when VSync is "
       "enabled. Automatic uses FIFO when syncing to the host refresh rate, and Mailbox otherwise. Enabling Mailbox "
       "can avoid frame rate drops on slower GPUs, while disabling it always uses FIFO."));
  dialog->registerWidgetHelp(
    m_ui.rewindEnable, tr("Rewinding"), tr("Unchecked"),
    tr("<b>Enable Rewinding:</b> Saves state periodically so you can rewind any mistakes while playing.<br> "
       "<b>Rewind Save Frequency:</b> How often a rewind state will be created. Higher frequencies have greater system "
       "requirements.<br> "
       "<b>Rewind Buffer Size:</b> How many saves will be kept for rewinding. Higher values have greater memory "
       "requirements."));
  dialog->registerWidgetHelp(m_ui.useSoftwareRendererForMemoryStates, tr("Use Software Renderer (Low VRAM Mode)"),
                             tr("Unchecked"),
                             tr("Uses the software renderer when creating rewind states to prevent additional VRAM "
                                "usage. Especially useful when upscaling, as this will significantly reduce the system "
                                "requirements for rewinding."));

  dialog->registerWidgetHelp(
    m_ui.runaheadFrames, tr("Runahead"), tr("Disabled"),
    tr(
      "Simulates the system ahead of time and rolls back/replays to reduce input lag. Very high system requirements."));
  dialog->registerWidgetHelp(
    m_ui.runaheadForAnalogInput, tr("Enable for Analog Input"), tr("Unchecked"),
    tr("Activates runahead when analog input changes, which significantly increases system requirements."));

  onOptimalFramePacingChanged();
  updateSkipDuplicateFramesEnabled();
  updateRewind();

  // Memory state size depends on the running system, so has to be queried on the core thread.
  Host::RunOnCoreThread([widget = QPointer(this)]() mutable {
    Host::RunOnUIThread([widget = std::move(widget), size = System::GetMaxSaveStateSize(true)]() {
      if (!widget)
        return;

      widget->m_rewind_state_size = size;
      widget->updateRewind();
    });
  });
}

EmulationSettingsWidget::~EmulationSettingsWidget() = default;

void EmulationSettingsWidget::onVSyncChanged()
{
  const bool vsync = m_dialog->getEffectiveBoolValue(Settings::DISPLAY_SECTION_NAME, "VSync", false);
  m_ui.mailboxPresentationLabel->setEnabled(vsync);
  m_ui.mailboxPresentation->setEnabled(vsync);
  updateSkipDuplicateFramesEnabled();
}

void EmulationSettingsWidget::onOptimalFramePacingChanged()
{
  const bool optimal_frame_pacing_enabled = m_dialog->getEffectiveBoolValue(
    Settings::DISPLAY_SECTION_NAME, "OptimalFramePacing", Settings::DEFAULT_OPTIMAL_FRAME_PACING);
  m_ui.preFrameSleep->setEnabled(optimal_frame_pacing_enabled);
  onPreFrameSleepChanged();
}

void EmulationSettingsWidget::onPreFrameSleepChanged()
{
  const bool pre_frame_sleep_enabled =
    m_dialog->getEffectiveBoolValue(Settings::DISPLAY_SECTION_NAME, "PreFrameSleep", false);
  const bool show_buffer_size = (m_ui.preFrameSleep->isEnabled() && pre_frame_sleep_enabled);
  m_ui.preFrameSleepBuffer->setVisible(show_buffer_size);
  m_ui.preFrameSleepBufferLabel->setVisible(show_buffer_size);
}

void EmulationSettingsWidget::updateSkipDuplicateFramesEnabled()
{
  const bool vsync = m_dialog->getEffectiveBoolValue(Settings::DISPLAY_SECTION_NAME, "VSync", false);
  const bool sync_to_host =
    m_dialog->getEffectiveBoolValue(Settings::INTERFACE_SECTION_NAME, "SyncToHostRefreshRate", false) && vsync;
  m_ui.skipPresentingDuplicateFrames->setEnabled(!sync_to_host);
}

void EmulationSettingsWidget::updateRewind()
{
  const bool rewind_enabled = m_dialog->getEffectiveBoolValue(Settings::INTERFACE_SECTION_NAME, "RewindEnable", false);
  const bool runahead_enabled = m_dialog->getIntValue(Settings::INTERFACE_SECTION_NAME, "RunaheadFrameCount", 0) > 0;
  const bool rewind_active = (!runahead_enabled && rewind_enabled);
  m_ui.rewindEnable->setEnabled(!runahead_enabled);
  m_ui.runaheadForAnalogInput->setEnabled(runahead_enabled);
  m_ui.useSoftwareRendererForMemoryStates->setEnabled(rewind_active);
  m_ui.rewindSaveFrequencyLabel->setEnabled(rewind_active);
  m_ui.rewindSaveFrequency->setEnabled(rewind_active);
  m_ui.rewindSaveSlotsLabel->setEnabled(rewind_active);
  m_ui.rewindSaveSlots->setEnabled(rewind_active);
  m_ui.rewindSummary->setEnabled(rewind_active);

  if (rewind_active)
  {
    const u32 resolution_scale =
      static_cast<u32>(m_dialog->getEffectiveIntValue(Settings::GPU_SECTION_NAME, "ResolutionScale", 1));
    const u32 multisamples = m_dialog->getEffectiveIntValue(Settings::GPU_SECTION_NAME, "Multisamples", 1);
    const GPURenderer renderer =
      Settings::ParseRendererName(m_dialog
                                    ->getEffectiveStringValue(Settings::GPU_SECTION_NAME, "Renderer",
                                                              Settings::GetRendererName(Settings::DEFAULT_GPU_RENDERER))
                                    .c_str())
        .value_or(Settings::DEFAULT_GPU_RENDERER);
    const bool use_software_renderer_for_memory_states =
      m_dialog->getEffectiveBoolValue(Settings::GPU_SECTION_NAME, "UseSoftwareRendererForMemoryStates", false);
    const bool use_software_renderer_for_readbacks =
      m_dialog->getEffectiveBoolValue(Settings::GPU_SECTION_NAME, "UseSoftwareRendererForReadbacks", false);
    const bool vram_2mb =
      Settings::ParseGPUVRAMSize(m_dialog->getEffectiveStringValue(Settings::CONSOLE_SECTION_NAME, "VRAMSize"))
        .value_or(Settings::DEFAULT_GPU_VRAM_SIZE) != GPUVRAMSize::Default;
    const bool enable_texture_cache =
      m_dialog->getEffectiveBoolValue(Settings::GPU_SECTION_NAME, "EnableTextureCache", false);
    const u32 frames = static_cast<u32>(m_ui.rewindSaveSlots->value());
    const float frequency = static_cast<float>(m_ui.rewindSaveFrequency->value());
    const float duration =
      ((frequency <= std::numeric_limits<float>::epsilon()) ? (1.0f / 60.0f) : frequency) * static_cast<float>(frames);

    u64 ram_usage, vram_usage;
    System::CalculateRewindMemoryUsage(frames, m_rewind_state_size, renderer, resolution_scale, multisamples,
                                       use_software_renderer_for_memory_states, use_software_renderer_for_readbacks,
                                       vram_2mb, enable_texture_cache, &ram_usage, &vram_usage);

    m_ui.rewindSummary->setText(
      (vram_usage > 0) ?
        tr("Rewind for %n frame(s), lasting %1 second(s) will require %2 of RAM and %3 of VRAM.", "", frames)
          .arg(duration)
          .arg(QtUtils::StringViewToQString(Host::FormatByteSize(ram_usage)))
          .arg(QtUtils::StringViewToQString(Host::FormatByteSize(vram_usage))) :
        tr("Rewind for %n frame(s), lasting %1 second(s) will require %2 of RAM.", "", frames)
          .arg(duration)
          .arg(QtUtils::StringViewToQString(Host::FormatByteSize(ram_usage))));
  }
  else
  {
    if (runahead_enabled)
    {
      m_ui.rewindSummary->setText(tr(
        "Rewind is disabled because runahead is enabled. Runahead will significantly increase system requirements."));
    }
    else
    {
      m_ui.rewindSummary->setText(
        tr("Rewind is not enabled. Please note that enabling rewind may significantly increase system requirements."));
    }
  }
}
