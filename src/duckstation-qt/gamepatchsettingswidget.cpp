// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "gamepatchsettingswidget.h"
#include "flowlayout.h"
#include "gamecheatsettingswidget.h"
#include "iconlabel.h"
#include "mainwindow.h"
#include "qthost.h"
#include "qtutils.h"
#include "settingswindow.h"

#include "core/cheats.h"

#include "common/assert.h"

#include <QtWidgets/QComboBox>
#include <QtWidgets/QSpinBox>

#include <algorithm>

#include "moc_gamepatchsettingswidget.cpp"

using namespace Qt::StringLiterals;

GamePatchDetailsWidget::GamePatchDetailsWidget(const Cheats::CodeInfo& info, bool enabled, SettingsWindow* dialog,
                                               QWidget* parent)
  : QFrame(parent), m_dialog(dialog), m_name(info.name)
{
  m_ui.setupUi(this);

  QFont title_font(m_ui.name->font());
  title_font.setPixelSize(17);
  title_font.setBold(true);
  m_ui.name->setFont(title_font);
  m_ui.name->setText(QString::fromStdString(m_name));
  m_ui.author->setText(
    tr("<strong>Author: </strong>%1").arg(info.author.empty() ? tr("Unknown") : QString::fromStdString(info.author)));
  m_ui.author->setEnabled(false);
  m_ui.description->setText(info.description.empty() ? tr("No description provided.") :
                                                       QString::fromStdString(info.description));
  m_ui.description->setEnabled(false);

  FlowLayout* const pill_layout = new FlowLayout(0, 6, 6);
  const auto add_pill = [this, pill_layout](const QString& icon_path, const QString& text, const QString& tooltip) {
    IconLabel* const pill = new IconLabel(icon_path, text, this);
    pill->setPill(true);
    pill->setToolTip(tooltip);
    pill_layout->addWidget(pill);
  };
  if (info.override_aspect_ratio.has_value())
  {
    const QString ar = QtUtils::StringViewToQString(
      Settings::GetDisplayAspectRatioDisplayName(info.override_aspect_ratio.value()).view());
    add_pill(u":/icons/monochrome/svg/fullscreen-line.svg"_s, tr("Used for %1 Aspect Ratio").arg(ar),
             tr("Automatically enabled when widescreen rendering is enabled and the aspect ratio is %1.").arg(ar));
  }
  if (info.enable_with_pgxp)
  {
    add_pill(u":/icons/monochrome/svg/shapes-line.svg"_s, tr("Enabled by PGXP"),
             tr("Automatically enabled when PGXP geometry correction is enabled."));
  }
  if (info.override_ram_size.has_value())
  {
    add_pill(
      u":/icons/monochrome/svg/ram-2-line.svg"_s,
      tr("Enables %1 RAM").arg(QString::fromUtf8(Settings::GetCPURAMSizeDisplayName(info.override_ram_size.value()))),
      tr("Increases the console RAM size when enabled."));
  }
  if (info.override_vram_size.has_value())
  {
    add_pill(u":/icons/monochrome/svg/chip-2-line.svg"_s,
             tr("Enables %1 VRAM")
               .arg(QString::fromUtf8(Settings::GetGPUVRAMSizeDisplayName(info.override_vram_size.value()))),
             tr("Increases the video RAM size when enabled."));
  }
  if (info.override_cpu_overclock.has_value())
  {
    add_pill(u":/icons/monochrome/svg/dashboard-3-line.svg"_s, tr("%1% CPU").arg(info.override_cpu_overclock.value()),
             tr("Overclocks the emulated CPU when enabled, unless an overclock is already set."));
  }
  if (info.disable_widescreen_rendering)
  {
    add_pill(u":/icons/monochrome/svg/crop-line.svg"_s, tr("Replaces Widescreen Rendering"),
             tr("Disables built-in widescreen rendering when enabled."));
  }
  if (info.force_pgxp_preserve_projection_precision)
  {
    add_pill(u":/icons/monochrome/svg/ruler-line.svg"_s, tr("Enables PGXP Projection Precision"),
             tr("Enables PGXP preserve projection floating point precision when enabled."));
  }
  if (info.force_vsync_timeout_scaling)
  {
    add_pill(u":/icons/monochrome/svg/timer-line.svg"_s, tr("Enables Idle Timeout Scaling"),
             tr("Enables idle fast forwarding and idle timeout scaling when enabled."));
  }
  if (info.disallow_for_achievements)
  {
    add_pill(u":/icons/monochrome/svg/trophy-line.svg"_s, tr("Restricted in Hardcore Mode"),
             tr("This patch cannot be used in RetroAchievements hardcore mode."));
  }
  if (pill_layout->count() > 0)
    m_ui.gridLayout->addLayout(pill_layout, 1, 0);
  else
    delete pill_layout;

  m_ui.edit->setVisible(!info.from_database);
  m_ui.remove->setVisible(!info.from_database);

  DebugAssert(dialog->getSettingsInterface());
  const SettingsInterface* si = dialog->getSettingsInterface();
  QWidget* option_widget = nullptr;
  if (info.HasOptionChoices())
  {
    // unset values default to the first option
    const u32 value = si->GetUIntValue(Cheats::PATCHES_CONFIG_SECTION, m_name.c_str(), info.options.front().second);
    QComboBox* cb = new QComboBox(this);
    for (const Cheats::CodeOption& opt : info.options)
    {
      cb->addItem(QString::fromStdString(opt.first), QVariant(static_cast<uint>(opt.second)));
      if (opt.second == value)
        cb->setCurrentIndex(cb->count() - 1);
    }
    connect(cb, &QComboBox::currentIndexChanged, this,
            [this, cb](int index) { setOptionValue(cb->itemData(index).toUInt()); });
    option_widget = cb;
  }
  else if (info.HasOptionRange())
  {
    QSpinBox* sb = new QSpinBox(this);
    sb->setRange(info.option_range_start, info.option_range_end);
    sb->setValue(
      static_cast<int>(si->GetUIntValue(Cheats::PATCHES_CONFIG_SECTION, m_name.c_str(), info.option_range_start)));
    connect(sb, &QSpinBox::valueChanged, this, [this](int value) { setOptionValue(static_cast<u32>(value)); });
    option_widget = sb;
  }

  if (option_widget)
  {
    QHBoxLayout* option_layout = new QHBoxLayout();
    option_layout->addWidget(new QLabel(tr("Option:"), this));
    option_layout->addWidget(option_widget);
    option_layout->addStretch(1);
    m_ui.gridLayout->addLayout(option_layout, 4, 0);
  }

  m_ui.enabled->setChecked(enabled);
  connect(m_ui.enabled, &ToggleButton::checkStateChanged, this, &GamePatchDetailsWidget::onEnabledStateChanged);
  connect(m_ui.edit, &QToolButton::clicked, this, &GamePatchDetailsWidget::editRequested);
  connect(m_ui.remove, &QToolButton::clicked, this, &GamePatchDetailsWidget::removeRequested);

  this->setFrameShape(QFrame::WinPanel);
}

GamePatchDetailsWidget::~GamePatchDetailsWidget() = default;

void GamePatchDetailsWidget::onEnabledStateChanged(Qt::CheckState state)
{
  INISettingsInterface* si = m_dialog->getSettingsInterface();
  if (state == Qt::Checked)
    si->AddToStringList(Cheats::PATCHES_CONFIG_SECTION, "Enable", m_name.c_str());
  else
    si->RemoveFromStringList(Cheats::PATCHES_CONFIG_SECTION, "Enable", m_name.c_str());

  QtHost::SaveSettingsInterface(si, true, true);
}

void GamePatchDetailsWidget::setOptionValue(u32 value)
{
  m_dialog->getSettingsInterface()->SetUIntValue(Cheats::PATCHES_CONFIG_SECTION, m_name.c_str(), value);
  m_dialog->saveGameSettings();
}

GamePatchSettingsWidget::GamePatchSettingsWidget(SettingsWindow* dialog, QWidget* parent) : m_dialog(dialog)
{
  m_ui.setupUi(this);

  connect(m_ui.reload, &QPushButton::clicked, this, &GamePatchSettingsWidget::onReloadClicked);
  connect(m_ui.add, &QPushButton::clicked, this, &GamePatchSettingsWidget::onAddClicked);
  connect(m_ui.disableAllPatches, &QPushButton::clicked, this, &GamePatchSettingsWidget::disableAllPatches);

  reloadList();
}

GamePatchSettingsWidget::~GamePatchSettingsWidget() = default;

void GamePatchSettingsWidget::onReloadClicked()
{
  reloadList();

  // reload it on the emu thread too, so it picks up any changes
  QtHost::ReloadCheatFiles(m_dialog->getGameSerial(), false, true);
}

void GamePatchSettingsWidget::onAddClicked()
{
  editPatch(std::string());
}

void GamePatchSettingsWidget::editPatch(const std::string& name)
{
  const Cheats::CodeInfo* code = name.empty() ? nullptr : Cheats::FindCodeInInfoList(m_patches, name);
  if (!name.empty() && !code)
    return;

  CheatCodeEditorDialog* const dlg =
    new CheatCodeEditorDialog(this, m_dialog, false, m_patches, code ? *code : Cheats::CodeInfo());
  dlg->setAttribute(Qt::WA_DeleteOnClose);

  connect(dlg, &QDialog::accepted, this, [this] {
    reloadList();
    QtHost::ReloadCheatFiles(m_dialog->getGameSerial(), false, true);
  });

  dlg->open();
}

void GamePatchSettingsWidget::removePatch(const std::string& name)
{
  if (!GameCheatSettingsWidget::removeCodeFromFile(this, m_dialog, false, name))
    return;

  reloadList();
  QtHost::ReloadCheatFiles(m_dialog->getGameSerial(), false, true);
}

void GamePatchSettingsWidget::disableAllPatches()
{
  SettingsInterface* sif = m_dialog->getSettingsInterface();
  sif->RemoveSection(Cheats::PATCHES_CONFIG_SECTION);
  m_dialog->saveGameSettings();
  reloadList();
}

bool GamePatchSettingsWidget::eventFilter(QObject* watched, QEvent* event)
{
  if (event->type() == QEvent::Paint && watched == m_patches_container)
  {
    QtUtils::PaintItemViewPlaceholderText(static_cast<QWidget*>(watched),
                                          tr("No patches are available for this game."));
    return true;
  }

  return QWidget::eventFilter(watched, event);
}

void GamePatchSettingsWidget::reloadList()
{
  m_patches = Cheats::GetCodeInfoList(m_dialog->getGameSerial(), m_dialog->getGameHash(), false, true, true);
  std::vector<std::string> enabled_list =
    m_dialog->getSettingsInterface()->GetStringList(Cheats::PATCHES_CONFIG_SECTION, Cheats::PATCH_ENABLE_CONFIG_KEY);

  m_patches_container = new QWidget(m_ui.scrollArea);
  //m_patches_container->setObjectName(u"patches_container"_s);
  QVBoxLayout* const layout = new QVBoxLayout(m_patches_container);
  m_ui.scrollArea->setWidget(m_patches_container);

  // for some reason, has to happen after the setWidget()...
  m_patches_container->setAutoFillBackground(false);

  if (!m_patches.empty())
  {
    layout->setContentsMargins(0, 0, 0, 0);

    for (const Cheats::CodeInfo& pi : m_patches)
    {
      const bool enabled = (std::find(enabled_list.begin(), enabled_list.end(), pi.name) != enabled_list.end());
      GamePatchDetailsWidget* const it = new GamePatchDetailsWidget(pi, enabled, m_dialog, m_patches_container);
      layout->addWidget(it);

      // queued, because reloading the list destroys the widget that sent the signal
      connect(
        it, &GamePatchDetailsWidget::editRequested, this, [this, name = pi.name]() { editPatch(name); },
        Qt::QueuedConnection);
      connect(
        it, &GamePatchDetailsWidget::removeRequested, this, [this, name = pi.name]() { removePatch(name); },
        Qt::QueuedConnection);
    }
  }
  else
  {
    m_patches_container->installEventFilter(this);
  }

  layout->addStretch();
}
