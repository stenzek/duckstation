// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#include "linkexpansionsettingswidget.h"
#include "settingswindow.h"
#include "settingwidgetbinder.h"

#include "core/settings.h"

#include <QtCore/QDir>
#include <QtWidgets/QFileDialog>

#include "moc_linkexpansionsettingswidget.cpp"

using namespace Qt::StringLiterals;

static constexpr const u16 LINK_LATENCY_PRESETS[] = {10, 20, 30, 60, 120, 250, 500, 1000, 2000, 5000, 10000};

LinkExpansionSettingsWidget::LinkExpansionSettingsWidget(SettingsWindow* dialog, QWidget* parent)
  : QWidget(parent), m_dialog(dialog)
{
  SettingsInterface* sif = dialog->getSettingsInterface();

  m_ui.setupUi(this);

  SettingWidgetBinder::BindWidgetToEnumSetting(sif, m_ui.sioLinkMode, Settings::SIO_SECTION_NAME, "LinkMode",
                                               &Settings::ParseSIOLinkModeName, &Settings::GetSIOLinkModeName,
                                               &Settings::GetSIOLinkModeDisplayName, Settings::DEFAULT_SIO_LINK_MODE,
                                               SIOLinkMode::MaxCount);
  SettingWidgetBinder::BindWidgetToStringSetting(sif, m_ui.sioLinkAddress, Settings::SIO_SECTION_NAME, "LinkAddress",
                                                 Settings::DEFAULT_SIO_LINK_ADDRESS);
  SettingWidgetBinder::BindWidgetToIntSetting(sif, m_ui.sioLinkPort, Settings::SIO_SECTION_NAME, "LinkPort",
                                              Settings::DEFAULT_SIO_LINK_PORT);
  m_ui.sioLinkLatency->setRange(Settings::MIN_SIO_LINK_LATENCY, Settings::MAX_SIO_LINK_LATENCY);
  m_ui.sioLinkLatency->setStep(10);
  m_ui.sioLinkLatency->setSuffix(u" \u00B5s"_s);
  for (const u16 latency : LINK_LATENCY_PRESETS)
  {
    m_ui.sioLinkLatency->addPreset(
      latency, (latency == Settings::DEFAULT_SIO_LINK_LATENCY) ? tr("%1 \u00B5s (Default)").arg(latency) : QString());
  }
  SettingWidgetBinder::BindWidgetToIntSetting(sif, m_ui.sioLinkLatency, Settings::SIO_SECTION_NAME, "LinkLatency",
                                              Settings::DEFAULT_SIO_LINK_LATENCY);
  connect(m_ui.sioLinkMode, &QComboBox::currentIndexChanged, this, &LinkExpansionSettingsWidget::onSIOLinkModeChanged);
  onSIOLinkModeChanged();

  SettingWidgetBinder::BindWidgetToEnumSetting(sif, m_ui.pioDeviceType, Settings::PIO_SECTION_NAME, "DeviceType",
                                               &Settings::ParsePIODeviceTypeName, &Settings::GetPIODeviceTypeModeName,
                                               &Settings::GetPIODeviceTypeModeDisplayName,
                                               Settings::DEFAULT_PIO_DEVICE_TYPE, PIODeviceType::MaxCount);
  SettingWidgetBinder::BindWidgetToStringSetting(sif, m_ui.pioImagePath, Settings::PIO_SECTION_NAME, "FlashImagePath");
  SettingWidgetBinder::BindWidgetToBoolSetting(sif, m_ui.pioSwitchActive, Settings::PIO_SECTION_NAME, "SwitchActive",
                                               true);
  SettingWidgetBinder::BindWidgetToBoolSetting(sif, m_ui.pioImageWrites, Settings::PIO_SECTION_NAME,
                                               "FlashImageWriteEnable", false);
  connect(m_ui.pioDeviceType, &QComboBox::currentIndexChanged, this,
          &LinkExpansionSettingsWidget::onPIODeviceTypeChanged);
  connect(m_ui.pioImagePathBrowse, &QPushButton::clicked, this,
          &LinkExpansionSettingsWidget::onPIOImagePathBrowseClicked);
  onPIODeviceTypeChanged();

  dialog->registerWidgetHelp(
    m_ui.sioLinkMode, tr("Serial Port Device Type"), tr("On Demand"),
    tr(
      "Connects a link cable to another instance of DuckStation for two-player games, with this instance as either "
      "the server or the client. On Demand leaves the port unconnected until a session is started from the Tools menu. "
      "The loopback plug connects the port to itself, which is only useful for testing. "
      "TTY Console writes any text sent to the port to the log. "
      "Raw TCP Server connects the port to any program which can open a TCP connection, such as a terminal."));
  dialog->registerWidgetHelp(m_ui.sioLinkAddress, tr("Serial Port Address"),
                             QString::fromUtf8(Settings::DEFAULT_SIO_LINK_ADDRESS),
                             tr("The address the server listens on, or the client connects to. There is no password, "
                                "so anyone who can reach the server's address can connect to it."));
  dialog->registerWidgetHelp(
    m_ui.sioLinkLatency, tr("Link Cable Server Latency"), tr("%1 \u00B5s").arg(Settings::DEFAULT_SIO_LINK_LATENCY),
    tr("How long data takes to cross the cable. Increase it if emulation slows down while connected over a network. "
       "Higher values can lower the frame rate of some games, so games which are known to need a lower value will use "
       "that instead. Only the server's setting is used, and it can be changed while connected."));
  dialog->registerWidgetHelp(m_ui.pioDeviceType, tr("Device Type"), tr("None"),
                             tr("Simulates a device plugged into the console's parallel port. Usually these are flash "
                                "cartridges, and require some sort of image dump to function."));
  dialog->registerWidgetHelp(m_ui.pioImagePath, tr("Image Path"), tr("Empty"),
                             tr("Sets the path to the image used for flash cartridges."));
  dialog->registerWidgetHelp(m_ui.pioSwitchActive, tr("Cartridge Switch On"), tr("Checked"),
                             tr("Simulates the position of the switch on the cartridge. Most cartridges require the "
                                "switch to be on for it to activate on startup."));
  dialog->registerWidgetHelp(
    m_ui.pioImageWrites, tr("Allow Image Writes"), tr("Unchecked"),
    tr("Stores any images made to the cartridge's flash storage back to the host's file system. <strong>This will "
       "overwrite your cartridge dump,</strong> you should ensure you have a backup first."));
}

LinkExpansionSettingsWidget::~LinkExpansionSettingsWidget() = default;

void LinkExpansionSettingsWidget::onSIOLinkModeChanged()
{
  const SIOLinkMode mode = Settings::ParseSIOLinkModeName(
                             m_dialog
                               ->getEffectiveStringValue(Settings::SIO_SECTION_NAME, "LinkMode",
                                                         Settings::GetSIOLinkModeName(Settings::DEFAULT_SIO_LINK_MODE))
                               .c_str())
                             .value_or(Settings::DEFAULT_SIO_LINK_MODE);
  const bool has_address = (mode != SIOLinkMode::Loopback && mode != SIOLinkMode::TTY);
  const bool has_latency = (mode == SIOLinkMode::OnDemand || mode == SIOLinkMode::Server);
  m_ui.sioLinkAddressLabel->setEnabled(has_address);
  m_ui.sioLinkAddress->setEnabled(has_address);
  m_ui.sioLinkPortLabel->setEnabled(has_address);
  m_ui.sioLinkPort->setEnabled(has_address);
  m_ui.sioLinkLatencyLabel->setEnabled(has_latency);
  m_ui.sioLinkLatency->setEnabled(has_latency);
}

void LinkExpansionSettingsWidget::onPIODeviceTypeChanged()
{
  const PIODeviceType type =
    Settings::ParsePIODeviceTypeName(
      m_dialog
        ->getEffectiveStringValue(Settings::PIO_SECTION_NAME, "DeviceType",
                                  Settings::GetPIODeviceTypeModeName(Settings::DEFAULT_PIO_DEVICE_TYPE))
        .c_str())
      .value_or(Settings::DEFAULT_PIO_DEVICE_TYPE);
  const bool has_image = (type == PIODeviceType::XplorerCart);
  const bool has_switch = (type == PIODeviceType::XplorerCart);
  m_ui.pioImagePathLabel->setEnabled(has_image);
  m_ui.pioImagePath->setEnabled(has_image);
  m_ui.pioImagePathBrowse->setEnabled(has_image);
  m_ui.pioImageWrites->setEnabled(has_image);
  m_ui.pioSwitchActive->setEnabled(has_switch);
}

void LinkExpansionSettingsWidget::onPIOImagePathBrowseClicked()
{
  const QString path =
    QDir::toNativeSeparators(QFileDialog::getOpenFileName(this, tr("Select PIO Image"), m_ui.pioImagePath->text()));
  if (path.isEmpty())
    return;

  m_ui.pioImagePath->setText(path);
}
