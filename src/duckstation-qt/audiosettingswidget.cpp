// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "audiosettingswidget.h"
#include "qthost.h"
#include "qtutils.h"
#include "settingswindow.h"
#include "settingwidgetbinder.h"

#include "core/core.h"
#include "core/spu.h"

#include "util/audio_stream.h"

#include <cmath>

#include <QtCore/QPointer>

#include "moc_audiosettingswidget.cpp"

AudioSettingsWidget::AudioSettingsWidget(SettingsWindow* dialog, QWidget* parent) : QWidget(parent), m_dialog(dialog)
{
  SettingsInterface* sif = dialog->getSettingsInterface();

  m_ui.setupUi(this);

  SettingWidgetBinder::BindSliderAndLabelToIntSetting(sif, m_ui.volume, m_ui.volumeLabel, m_ui.resetVolume,
                                                      Settings::AUDIO_SECTION_NAME, "OutputVolume", 100, tr("%"));
  SettingWidgetBinder::BindSliderAndLabelToIntSetting(sif, m_ui.fastForwardVolume, m_ui.fastForwardVolumeLabel,
                                                      m_ui.resetFastForwardVolume, Settings::AUDIO_SECTION_NAME,
                                                      "FastForwardVolume", 100, tr("%"));
  SettingWidgetBinder::BindSliderAndLabelToIntSetting(sif, m_ui.soundEffectVolume, m_ui.soundEffectVolumeLabel,
                                                      m_ui.resetSoundEffectVolume, Settings::AUDIO_SECTION_NAME,
                                                      "SoundEffectVolume", 100, tr("%"));
  SettingWidgetBinder::BindSliderAndLabelToIntSetting(sif, m_ui.cdAudioVolume, m_ui.cdAudioVolumeLabel,
                                                      m_ui.resetCDAudioVolume, Settings::CDROM_SECTION_NAME,
                                                      "CDAudioVolume", 100, tr("%"));
  SettingWidgetBinder::BindWidgetToBoolSetting(sif, m_ui.muted, Settings::AUDIO_SECTION_NAME, "OutputMuted", false);
  SettingWidgetBinder::BindWidgetToEnumSetting(sif, m_ui.audioBackend, Settings::AUDIO_SECTION_NAME, "Backend",
                                               &AudioStream::ParseBackendName, &AudioStream::GetBackendName,
                                               &AudioStream::GetBackendDisplayName, AudioStream::DEFAULT_BACKEND,
                                               AudioBackend::Count);
  SettingWidgetBinder::BindWidgetToEnumSetting(sif, m_ui.stretchMode, Settings::AUDIO_SECTION_NAME, "StretchMode",
                                               &CoreAudioStream::ParseStretchMode, &CoreAudioStream::GetStretchModeName,
                                               &CoreAudioStream::GetStretchModeLongDisplayName,
                                               AudioStreamParameters::DEFAULT_STRETCH_MODE, AudioStretchMode::Count);
  SettingWidgetBinder::BindWidgetToEnumSetting(sif, m_ui.surroundMode, Settings::AUDIO_SECTION_NAME, "SurroundMode",
                                               &AudioMatrixDecoder::ParseMode, &AudioMatrixDecoder::GetModeName,
                                               &AudioMatrixDecoder::GetModeDisplayName,
                                               AudioStreamParameters::DEFAULT_SURROUND_MODE, AudioSurroundMode::Count);
  SettingWidgetBinder::BindWidgetToBoolSetting(sif, m_ui.surroundLFE, Settings::AUDIO_SECTION_NAME, "SurroundLFE",
                                               AudioStreamParameters::DEFAULT_SURROUND_LFE);
  SettingWidgetBinder::BindWidgetToBoolSetting(sif, m_ui.surroundRearAmbience, Settings::AUDIO_SECTION_NAME,
                                               "SurroundRearAmbience",
                                               AudioStreamParameters::DEFAULT_SURROUND_REAR_AMBIENCE);
  SettingWidgetBinder::BindWidgetToBoolSetting(sif, m_ui.surroundMultiBand, Settings::AUDIO_SECTION_NAME,
                                               "SurroundMultiBand", AudioStreamParameters::DEFAULT_SURROUND_MULTIBAND);
  SettingWidgetBinder::BindSliderAndLabelToIntSetting(sif, m_ui.bufferMS, m_ui.bufferMSLabel, m_ui.resetBufferSize,
                                                      Settings::AUDIO_SECTION_NAME, "BufferMS",
                                                      AudioStreamParameters::DEFAULT_BUFFER_MS, tr(" ms"));
  SettingWidgetBinder::BindSliderAndLabelToIntSetting(
    sif, m_ui.outputLatencyMS, m_ui.outputLatencyLabel, m_ui.resetOutputLatency, Settings::AUDIO_SECTION_NAME,
    "OutputLatencyMS", AudioStreamParameters::DEFAULT_OUTPUT_LATENCY_MS, tr(" ms"));
  SettingWidgetBinder::BindWidgetToBoolSetting(sif, m_ui.outputLatencyMinimal, Settings::AUDIO_SECTION_NAME,
                                               "OutputLatencyMinimal",
                                               AudioStreamParameters::DEFAULT_OUTPUT_LATENCY_MINIMAL);
  SettingWidgetBinder::BindSliderAndLabelToIntSetting(
    sif, m_ui.sequenceLength, m_ui.sequenceLengthLabel, m_ui.resetSequenceLength, Settings::AUDIO_SECTION_NAME,
    "StretchSequenceLengthMS", AudioStreamParameters::DEFAULT_STRETCH_SEQUENCE_LENGTH, tr(" ms"));
  SettingWidgetBinder::BindSliderAndLabelToIntSetting(
    sif, m_ui.seekWindowSize, m_ui.seekWindowSizeLabel, m_ui.resetSeekWindowSize, Settings::AUDIO_SECTION_NAME,
    "StretchSeekWindowMS", AudioStreamParameters::DEFAULT_STRETCH_SEEKWINDOW, tr(" ms"));
  SettingWidgetBinder::BindSliderAndLabelToIntSetting(sif, m_ui.overlap, m_ui.overlapLabel, m_ui.resetOverlap,
                                                      Settings::AUDIO_SECTION_NAME, "StretchOverlapMS",
                                                      AudioStreamParameters::DEFAULT_STRETCH_OVERLAP, tr(" ms"));
  SettingWidgetBinder::BindWidgetToBoolSetting(sif, m_ui.useQuickSeek, Settings::AUDIO_SECTION_NAME,
                                               "StretchUseQuickSeek",
                                               AudioStreamParameters::DEFAULT_STRETCH_USE_QUICKSEEK);
  SettingWidgetBinder::BindWidgetToBoolSetting(sif, m_ui.useAAFilter, Settings::AUDIO_SECTION_NAME,
                                               "StretchUseAAFilter",
                                               AudioStreamParameters::DEFAULT_STRETCH_USE_AA_FILTER);
  SettingWidgetBinder::BindWidgetToBoolSetting(sif, m_ui.muteCDAudio, Settings::CDROM_SECTION_NAME, "MuteCDAudio",
                                               false);

  connect(m_ui.audioBackend, &QComboBox::currentIndexChanged, this, &AudioSettingsWidget::updateDriverNames);
  connect(m_ui.stretchMode, &QComboBox::currentIndexChanged, this, &AudioSettingsWidget::onStretchModeChanged);
  connect(m_ui.surroundMode, &QComboBox::currentIndexChanged, this, &AudioSettingsWidget::onSurroundModeChanged);
  connect(m_ui.outputLatencyMS, &QSlider::valueChanged, this, &AudioSettingsWidget::updateMinimumLatencyLabel);
  connect(m_ui.outputLatencyMinimal, &QCheckBox::checkStateChanged, this,
          &AudioSettingsWidget::onMinimalOutputLatencyToggled);
  connect(m_ui.bufferMS, &QSlider::valueChanged, this, &AudioSettingsWidget::updateMinimumLatencyLabel);
  connect(m_ui.resetOutputLatency, &QPushButton::clicked, this, &AudioSettingsWidget::updateMinimumLatencyLabel);
  connect(m_ui.sequenceLength, &QSlider::valueChanged, this, &AudioSettingsWidget::updateMinimumLatencyLabel);
  connect(m_ui.resetBufferSize, &QPushButton::clicked, this, &AudioSettingsWidget::updateMinimumLatencyLabel);
  connect(m_ui.resetSequenceLength, &QPushButton::clicked, this, &AudioSettingsWidget::updateMinimumLatencyLabel);

  updateDriverNames();
  onStretchModeChanged();
  onSurroundModeChanged();
  onMinimalOutputLatencyToggled(); // also calls updateLatencyLabel()

  dialog->registerWidgetHelp(
    m_ui.audioBackend, tr("Audio Backend"), QStringLiteral("Cubeb"),
    tr("The audio backend determines how frames produced by the emulator are submitted to the host. Cubeb provides the "
       "lowest latency, if you encounter issues, try the SDL backend. The null backend disables all host audio "
       "output."));
  dialog->registerWidgetHelp(
    m_ui.bufferMS, tr("Buffer Size"), tr("%1 ms").arg(AudioStreamParameters::DEFAULT_BUFFER_MS),
    tr("The buffer size determines the size of the chunks of audio which will be pulled by the "
       "host. Smaller values reduce the output latency, but may cause hitches if the emulation "
       "speed is inconsistent. Note that the Cubeb backend uses smaller chunks regardless of "
       "this value, so using a low value here may not significantly change latency."));
  dialog->registerWidgetHelp(
    m_ui.outputLatencyMS, tr("Output Latency"), tr("%1 ms").arg(AudioStreamParameters::DEFAULT_OUTPUT_LATENCY_MS),
    tr("Determines how much latency there is between the audio being picked up by the host API, and "
       "played through speakers."));
  dialog->registerWidgetHelp(m_ui.outputLatencyMinimal, tr("Minimal Output Latency"), tr("Unchecked"),
                             tr("When enabled, the minimum supported output latency will be used for the host API."));
  dialog->registerWidgetHelp(m_ui.volume, tr("Output Volume"), "100%",
                             tr("Controls the volume of the audio played on the host."));
  dialog->registerWidgetHelp(m_ui.fastForwardVolume, tr("Fast Forward Volume"), "100%",
                             tr("Controls the volume of the audio played on the host when fast forwarding."));
  dialog->registerWidgetHelp(m_ui.soundEffectVolume, tr("Menu Volume"), "100%",
                             tr("Controls the volume of sound effects played by the Big Picture UI and "
                                "achievement notifications."));
  dialog->registerWidgetHelp(m_ui.cdAudioVolume, tr("CD Audio Volume"), "100%",
                             tr("Controls the volume of CD-DA and XA audio from the CD-ROM, relative to the rest of "
                                "the game's audio."));
  dialog->registerWidgetHelp(m_ui.muted, tr("Mute Game Audio"), tr("Unchecked"),
                             tr("Prevents the game from producing any audible sound."));
  dialog->registerWidgetHelp(m_ui.muteCDAudio, tr("Mute CD Audio"), tr("Unchecked"),
                             tr("Forcibly mutes both CD-DA and XA audio from the CD-ROM. Can be used to disable "
                                "background music in some games."));
  dialog->registerWidgetHelp(
    m_ui.stretchMode, tr("Stretch Mode"), tr("Time Stretching"),
    tr("When running outside of 100% speed, adjusts the tempo on audio instead of dropping frames. Produces "
       "much nicer fast forward/slowdown audio at a small cost to performance."));
  dialog->registerWidgetHelp(
    m_ui.surroundMode, tr("Surround Decoding"),
    QString::fromUtf8(AudioMatrixDecoder::GetModeDisplayName(AudioStreamParameters::DEFAULT_SURROUND_MODE)),
    tr("Decodes matrix-encoded surround from the stereo output to quadraphonic or "
       "5.1 speakers, without adding latency. Games which do not encode surround will mostly play from the front "
       "speakers."));
  dialog->registerWidgetHelp(
    m_ui.surroundLFE, tr("Enable LFE Channel"),
    AudioStreamParameters::DEFAULT_SURROUND_LFE ? tr("Checked") : tr("Unchecked"),
    tr("Sends low frequencies to the LFE (subwoofer) channel. Not needed if your receiver already redirects bass from "
       "the main speakers."));
  dialog->registerWidgetHelp(
    m_ui.surroundRearAmbience, tr("Send Ambience to Rear Channels"),
    AudioStreamParameters::DEFAULT_SURROUND_REAR_AMBIENCE ? tr("Checked") : tr("Unchecked"),
    tr("Sends the diffuse stereo component of the audio to the rear speakers at a reduced volume, for a more "
       "enveloping sound with music."));
  dialog->registerWidgetHelp(
    m_ui.surroundMultiBand, tr("Multi-Band Steering"),
    AudioStreamParameters::DEFAULT_SURROUND_MULTIBAND ? tr("Checked") : tr("Unchecked"),
    tr("Steers low, mid and high frequencies separately, so that simultaneous sounds in different directions are "
       "separated slightly better, at the cost of a less stable image for ambient sounds."));
  dialog->registerWidgetHelp(m_ui.resetVolume, tr("Reset Volume"), tr("N/A"),
                             m_dialog->isPerGameSettings() ? tr("Resets volume back to the global/inherited setting.") :
                                                             tr("Resets volume back to the default, i.e. full."));
  dialog->registerWidgetHelp(m_ui.resetFastForwardVolume, tr("Reset Fast Forward Volume"), tr("N/A"),
                             m_dialog->isPerGameSettings() ? tr("Resets volume back to the global/inherited setting.") :
                                                             tr("Resets volume back to the default, i.e. full."));
  dialog->registerWidgetHelp(m_ui.resetSoundEffectVolume, tr("Reset Menu Volume"), tr("N/A"),
                             m_dialog->isPerGameSettings() ? tr("Resets volume back to the global/inherited setting.") :
                                                             tr("Resets volume back to the default, i.e. full."));
  dialog->registerWidgetHelp(m_ui.resetCDAudioVolume, tr("Reset CD Audio Volume"), tr("N/A"),
                             m_dialog->isPerGameSettings() ? tr("Resets volume back to the global/inherited setting.") :
                                                             tr("Resets volume back to the default, i.e. full."));
  dialog->registerWidgetHelp(m_ui.sequenceLength, tr("Stretch Sequence Length"),
                             tr("%1 ms").arg(AudioStreamParameters::DEFAULT_STRETCH_SEQUENCE_LENGTH),
                             tr("Determines how long individual sequences are when the time-stretch algorithm chops "
                                "the audio. Longer sequences can improve quality but increase latency."));
  dialog->registerWidgetHelp(
    m_ui.seekWindowSize, tr("Stretch Seek Window"), tr("%1 ms").arg(AudioStreamParameters::DEFAULT_STRETCH_SEEKWINDOW),
    tr("Controls how wide a window the algorithm searches for the best overlap position when joining "
       "consecutive sequences. Larger windows may yield better joins at the cost of increased CPU work."));
  dialog->registerWidgetHelp(m_ui.overlap, tr("Stretch Overlap Length"),
                             tr("%1 ms").arg(AudioStreamParameters::DEFAULT_STRETCH_OVERLAP),
                             tr("Specifies how long two consecutive sequences are overlapped when mixed back together. "
                                "Greater overlap can make transitions smoother but increases latency."));
  dialog->registerWidgetHelp(m_ui.useQuickSeek, tr("Enable Quick Seek"),
                             AudioStreamParameters::DEFAULT_STRETCH_USE_QUICKSEEK ? tr("Checked") : tr("Unchecked"),
                             tr("Enables the quick seeking algorithm in the time-stretch routine. Reduces CPU usage at "
                                "a minor cost to audio quality."));
  dialog->registerWidgetHelp(m_ui.useAAFilter, tr("Enable Anti-Alias Filter"),
                             AudioStreamParameters::DEFAULT_STRETCH_USE_AA_FILTER ? tr("Checked") : tr("Unchecked"),
                             tr("Enables an anti-aliasing filter used by the pitch transposer. Disabling it may reduce "
                                "quality when pitch shifting but can slightly reduce CPU usage."));
  dialog->registerWidgetHelp(m_ui.resetSequenceLength, tr("Reset Sequence Length"), tr("N/A"),
                             m_dialog->isPerGameSettings() ? tr("Resets value back to the global/inherited setting.") :
                                                             tr("Resets value back to the default."));
  dialog->registerWidgetHelp(m_ui.resetSeekWindowSize, tr("Reset Seek Window"), tr("N/A"),
                             m_dialog->isPerGameSettings() ? tr("Resets value back to the global/inherited setting.") :
                                                             tr("Resets value back to the default."));
  dialog->registerWidgetHelp(m_ui.resetOverlap, tr("Reset Overlap"), tr("N/A"),
                             m_dialog->isPerGameSettings() ? tr("Resets value back to the global/inherited setting.") :
                                                             tr("Resets value back to the default."));
}

AudioSettingsWidget::~AudioSettingsWidget() = default;

void AudioSettingsWidget::onStretchModeChanged()
{
  const AudioStretchMode stretch_mode =
    CoreAudioStream::ParseStretchMode(m_dialog->getEffectiveStringValue(Settings::AUDIO_SECTION_NAME, "StretchMode"))
      .value_or(AudioStreamParameters::DEFAULT_STRETCH_MODE);
  m_ui.timeStretchGroup->setEnabled(stretch_mode == AudioStretchMode::TimeStretch);
  updateMinimumLatencyLabel();
}

void AudioSettingsWidget::onSurroundModeChanged()
{
  const bool enabled =
    (AudioMatrixDecoder::ParseMode(m_dialog->getEffectiveStringValue(Settings::AUDIO_SECTION_NAME, "SurroundMode"))
       .value_or(AudioStreamParameters::DEFAULT_SURROUND_MODE) != AudioSurroundMode::Disabled);
  m_ui.surroundLFE->setEnabled(enabled);
  m_ui.surroundRearAmbience->setEnabled(enabled);
  m_ui.surroundMultiBand->setEnabled(enabled);
}

AudioBackend AudioSettingsWidget::getEffectiveBackend() const
{
  return AudioStream::ParseBackendName(m_dialog->getEffectiveStringValue(Settings::AUDIO_SECTION_NAME, "Backend"))
    .value_or(AudioStream::DEFAULT_BACKEND);
}

void AudioSettingsWidget::updateDriverNames()
{
  const AudioBackend backend = getEffectiveBackend();
  std::vector<std::pair<std::string, std::string>> names = AudioStream::GetDriverNames(backend);

  SettingWidgetBinder::DisconnectWidget(m_ui.driver);
  m_ui.driver->clear();
  if (names.empty())
  {
    m_ui.driver->addItem(tr("Default"));
    m_ui.driver->setVisible(false);

    // I hate this so much but it's the only way to stop Qt leaving a gap on the edge.
    // Of course could use a nested layout, but that breaks on MacOS.
    m_ui.configurationLayout->removeWidget(m_ui.driver);
    m_ui.configurationLayout->removeWidget(m_ui.audioBackend);
    m_ui.configurationLayout->addWidget(m_ui.audioBackend, 0, 1, 1, 2);
  }
  else
  {
    m_ui.driver->setVisible(true);
    m_ui.configurationLayout->removeWidget(m_ui.audioBackend);
    m_ui.configurationLayout->removeWidget(m_ui.driver);
    m_ui.configurationLayout->addWidget(m_ui.audioBackend, 0, 1, 1, 1);
    m_ui.configurationLayout->addWidget(m_ui.driver, 0, 2, 1, 1);

    for (const auto& [name, display_name] : names)
      m_ui.driver->addItem(QString::fromStdString(display_name), QString::fromStdString(name));

    SettingWidgetBinder::BindWidgetToStringSetting(m_dialog->getSettingsInterface(), m_ui.driver,
                                                   Settings::AUDIO_SECTION_NAME, "Driver",
                                                   std::move(names.front().first));
    connect(m_ui.driver, &QComboBox::currentIndexChanged, this, &AudioSettingsWidget::queueUpdateDeviceNames);
  }

  queueUpdateDeviceNames();
}

void AudioSettingsWidget::queueUpdateDeviceNames()
{
  SettingWidgetBinder::DisconnectWidget(m_ui.outputDevice);
  m_ui.outputDevice->clear();
  m_ui.outputDevice->setEnabled(false);
  m_output_device_latency = 0;

  const AudioBackend backend = getEffectiveBackend();
  std::string driver_name = m_dialog->getEffectiveStringValue(Settings::AUDIO_SECTION_NAME, "Driver");
  Host::QueueAsyncTask([widget = QPointer(this), driver_name = std::move(driver_name), backend]() {
    std::vector<AudioStream::DeviceInfo> devices =
      AudioStream::GetOutputDevices(backend, driver_name, SPU::SAMPLE_RATE);
    Host::RunOnUIThread([widget = std::move(widget), devices = std::move(devices), driver_name = std::move(driver_name),
                         backend]() {
      // just in case we executed out of order...
      if (!widget || backend != widget->getEffectiveBackend() ||
          driver_name != widget->m_dialog->getEffectiveStringValue(Settings::AUDIO_SECTION_NAME, "Driver"))
      {
        return;
      }

      if (devices.empty())
      {
        widget->m_ui.outputDevice->addItem(tr("Default"));
      }
      else
      {
        const std::string current_device =
          widget->m_dialog->getEffectiveStringValue(Settings::AUDIO_SECTION_NAME, "OutputDevice");

        widget->m_ui.outputDevice->setEnabled(true);

        bool is_known_device = false;
        for (const AudioStream::DeviceInfo& di : devices)
        {
          widget->m_ui.outputDevice->addItem(QString::fromStdString(di.display_name), QString::fromStdString(di.name));
          if (di.name == current_device)
          {
            widget->m_output_device_latency = di.minimum_latency_frames;
            is_known_device = true;
          }
        }

        if (!is_known_device)
        {
          widget->m_ui.outputDevice->addItem(tr("%1 [Unavailable]").arg(QString::fromStdString(current_device)),
                                             QString::fromStdString(current_device));
        }

        SettingWidgetBinder::BindWidgetToStringSetting(widget->m_dialog->getSettingsInterface(),
                                                       widget->m_ui.outputDevice, Settings::AUDIO_SECTION_NAME,
                                                       "OutputDevice", std::move(devices.front().name));
      }

      widget->updateMinimumLatencyLabel();
    });
  });
}

void AudioSettingsWidget::updateMinimumLatencyLabel()
{
  const AudioStretchMode stretch_mode =
    CoreAudioStream::ParseStretchMode(m_dialog->getEffectiveStringValue(Settings::AUDIO_SECTION_NAME, "StretchMode"))
      .value_or(AudioStreamParameters::DEFAULT_STRETCH_MODE);
  const bool minimal_output_latency = m_dialog->getEffectiveBoolValue(
    Settings::AUDIO_SECTION_NAME, "OutputLatencyMinimal", AudioStreamParameters::DEFAULT_OUTPUT_LATENCY_MINIMAL);
  const int config_buffer_ms =
    m_dialog->getEffectiveIntValue(Settings::AUDIO_SECTION_NAME, "BufferMS", AudioStreamParameters::DEFAULT_BUFFER_MS);
  const int config_output_latency_ms =
    minimal_output_latency ? 0 :
                             m_dialog->getEffectiveIntValue(Settings::AUDIO_SECTION_NAME, "OutputLatencyMS",
                                                            AudioStreamParameters::DEFAULT_OUTPUT_LATENCY_MS);
  const int stretch_sequence_length_ms =
    (stretch_mode == AudioStretchMode::TimeStretch) ?
      m_dialog->getEffectiveIntValue(Settings::AUDIO_SECTION_NAME, "StretchSequenceLengthMS",
                                     AudioStreamParameters::DEFAULT_STRETCH_SEQUENCE_LENGTH) :
      0;

  const int output_latency_ms =
    minimal_output_latency ?
      static_cast<int>(CoreAudioStream::GetMSForBufferSize(SPU::SAMPLE_RATE, m_output_device_latency)) :
      config_output_latency_ms;
  const int total_latency_ms = stretch_sequence_length_ms + config_buffer_ms + output_latency_ms;
  if (output_latency_ms > 0)
  {
    if (stretch_sequence_length_ms > 0)
    {
      m_ui.bufferingLabel->setText(tr("Maximum Latency: %1 ms (%2 ms stretch + %3 ms buffer + %4 ms output)")
                                     .arg(total_latency_ms)
                                     .arg(stretch_sequence_length_ms)
                                     .arg(config_buffer_ms)
                                     .arg(output_latency_ms));
    }
    else
    {
      m_ui.bufferingLabel->setText(tr("Maximum Latency: %1 ms (%2 ms buffer + %3 ms output)")
                                     .arg(total_latency_ms)
                                     .arg(config_buffer_ms)
                                     .arg(output_latency_ms));
    }
  }
  else
  {
    if (stretch_sequence_length_ms > 0)
    {
      m_ui.bufferingLabel->setText(
        tr("Maximum Latency: %1 ms (%2 ms stretch + %3 ms buffer, minimum output latency unknown)")
          .arg(total_latency_ms)
          .arg(stretch_sequence_length_ms)
          .arg(config_buffer_ms));
    }
    else
    {
      m_ui.bufferingLabel->setText(tr("Maximum Latency: %1 ms (minimum output latency unknown)").arg(config_buffer_ms));
    }
  }
}

void AudioSettingsWidget::onMinimalOutputLatencyToggled()
{
  const bool minimal = m_dialog->getEffectiveBoolValue(Settings::AUDIO_SECTION_NAME, "OutputLatencyMinimal",
                                                       AudioStreamParameters::DEFAULT_OUTPUT_LATENCY_MINIMAL);
  m_ui.outputLatencyMS->setEnabled(!minimal);
  m_ui.outputLatencyLabel->setEnabled(!minimal);
  m_ui.resetOutputLatency->setEnabled(!minimal);

  updateMinimumLatencyLabel();
}
