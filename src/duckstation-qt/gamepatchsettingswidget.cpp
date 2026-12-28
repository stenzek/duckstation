// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "gamepatchsettingswidget.h"
#include "collapsiblecardbutton.h"
#include "flowlayout.h"
#include "gamecheatsettingswidget.h"
#include "iconlabel.h"
#include "mainwindow.h"
#include "qthost.h"
#include "qtutils.h"
#include "settingswindow.h"
#include "togglebutton.h"

#include "core/cheats.h"
#include "core/settings.h"

#include "common/assert.h"

#include <QtWidgets/QComboBox>
#include <QtWidgets/QGridLayout>
#include <QtWidgets/QLabel>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QSpinBox>

#include <algorithm>

#include "moc_gamepatchsettingswidget.cpp"

using namespace Qt::StringLiterals;

GamePatchDetailsWidget::GamePatchDetailsWidget(const Cheats::CodeInfo& info, bool enabled, SettingsWindow* dialog,
                                               QWidget* parent)
  : QFrame(parent), m_dialog(dialog), m_name(info.name)
{
  setProperty("class", u"card"_s);
  setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Minimum);

  QGridLayout* const layout = new QGridLayout(this);
  layout->setContentsMargins(12, 12, 12, 12);
  layout->setColumnStretch(0, 1);

  m_toggle = new ToggleButton(this);
  QFont title_font(m_toggle->font());
  title_font.setPixelSize(17);
  title_font.setBold(true);
  m_toggle->setFont(title_font);
  m_toggle->setText(QtUtils::StringViewToQString(info.GetNamePart()).replace("&"_L1, "&&"_L1));
  m_toggle->setChecked(enabled);
  if (info.CanBeEnabledAutomatically() &&
      dialog->getEffectiveBoolValue(Settings::INTERFACE_SECTION_NAME, "AutoEnablePatches", true))
  {
    m_toggle->setEnabled(false);
    m_toggle->setToolTip(tr("This patch is enabled automatically when it is needed."));
  }
  layout->addWidget(m_toggle, 0, 0, 1, 2);
  connect(m_toggle, &ToggleButton::checkStateChanged, this, &GamePatchDetailsWidget::onEnabledStateChanged);

  FlowLayout* pill_layout = nullptr;
  const auto add_pill = [this, &pill_layout](const QString& icon_path, const QString& text, const QString& tooltip) {
    if (!pill_layout)
      pill_layout = new FlowLayout(0, 6, 6);

    IconLabel* const pill = new IconLabel(icon_path, text, this);
    pill->setPill(true);
    pill->setToolTip(tooltip);
    pill_layout->addWidget(pill);
  };
  if (info.override_aspect_ratio.has_value() && info.disable_widescreen_rendering)
  {
    const QString ar = QtUtils::StringViewToQString(
      Settings::GetDisplayAspectRatioDisplayName(info.override_aspect_ratio.value()).view());
    add_pill(u":/icons/monochrome/svg/fullscreen-line.svg"_s, tr("Enhanced %1 Widescreen Rendering").arg(ar),
             tr("Automatically enabled when widescreen rendering is enabled and the aspect ratio is %1.").arg(ar));
  }
  else if (info.override_aspect_ratio.has_value())
  {
    const QString ar = QtUtils::StringViewToQString(
      Settings::GetDisplayAspectRatioDisplayName(info.override_aspect_ratio.value()).view());
    add_pill(u":/icons/monochrome/svg/fullscreen-line.svg"_s, tr("%1 Aspect Ratio").arg(ar),
             tr("Sets the aspect ratio to %1 when enabled.").arg(ar));
  }
  else if (info.disable_widescreen_rendering)
  {
    add_pill(u":/icons/monochrome/svg/crop-line.svg"_s, tr("Enhanced Widescreen Rendering"),
             tr("Disables built-in widescreen rendering when enabled."));
  }
  else if (info.enable_with_pgxp)
  {
    add_pill(u":/icons/monochrome/svg/shapes-line.svg"_s, tr("Enabled by PGXP"),
             tr("Automatically enabled when PGXP geometry correction is enabled."));
  }
  else if (info.enable_with_pgxp_depth)
  {
    add_pill(u":/icons/monochrome/svg/shapes-line.svg"_s, tr("Enabled by PGXP Depth Buffer"),
             tr("Automatically enabled when the PGXP depth buffer is enabled."));
  }
  if (info.enable_with_widescreen)
  {
    add_pill(u":/icons/monochrome/svg/fullscreen-line.svg"_s, tr("Enabled by Widescreen"),
             tr("Automatically enabled when widescreen rendering or a widescreen patch is enabled."));
  }
  if (const ForceVideoTimingMode mode = info.override_video_timing.value_or(ForceVideoTimingMode::Disabled);
      mode != ForceVideoTimingMode::Disabled)
  {
    const QString override_mode = QString::fromUtf8(Settings::GetForceVideoTimingDisplayName(mode));
    add_pill(u":/icons/monochrome/svg/tv-2-line.svg"_s, override_mode,
             tr("Uses %1 when Frame Rate is set to %2.")
               .arg(override_mode)
               .arg(QString::fromUtf8(Settings::GetForceVideoTimingDisplayName(ForceVideoTimingMode::Disabled))));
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
    add_pill(u":/icons/monochrome/svg/dashboard-3-line.svg"_s,
             tr("At Least %1% Overclock").arg(info.override_cpu_overclock.value()),
             tr("Overclocks the emulated CPU when enabled. Your settings or other patches can raise it further."));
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
  if (info.force_spu_immediate_key_on_off)
  {
    add_pill(
      u":/icons/monochrome/svg/volume-up-line.svg"_s, tr("Enables Immediate Key On/Off"),
      tr("Starts and stops SPU voices immediately when enabled, which can fix missing sounds when overclocking."));
  }
  if (info.draw_oversized_polygons)
  {
    add_pill(
      u":/icons/monochrome/svg/shapes-line.svg"_s, tr("Draws Oversized Polygons"),
      tr("Draws polygons which are too large for the console's GPU when enabled, which can fill in missing walls or "
         "floors near the camera."));
  }
  if (info.override_cdrom_max_read_speedup_cycles.has_value())
  {
    add_pill(u":/icons/monochrome/svg/disc-line.svg"_s, tr("Enables CD-ROM Read Speedup"),
             tr("Uses maximum CD-ROM read speedup when enabled, unless you have selected a specific speed."));
  }
  if (!info.exclusive_group.empty())
  {
    add_pill(u":/icons/monochrome/svg/swap-line.svg"_s, QString::fromStdString(info.exclusive_group),
             tr("Only one of these patches can be enabled at a time. Enabling this patch disables the others."));
  }
  if (info.requires_restart)
  {
    add_pill(u":/icons/monochrome/svg/restart-line.svg"_s, tr("Requires Restart"),
             tr("Enabling or disabling this patch takes effect when the game is restarted."));
  }
  if (info.disallow_for_achievements)
  {
    add_pill(u":/icons/monochrome/svg/trophy-line.svg"_s, tr("Restricted in Hardcore Mode"),
             tr("This patch cannot be used in RetroAchievements hardcore mode."));
  }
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

  // Right column holds the option and/or edit/remove buttons, next to the pills when present.
  const bool has_buttons = !info.from_database;
  const bool buttons_below_option = (pill_layout && option_widget);
  if (pill_layout)
  {
    layout->addLayout(pill_layout, 1, 0, (buttons_below_option && has_buttons) ? 2 : 1,
                      (option_widget || has_buttons) ? 1 : 2);
  }

  if (option_widget)
  {
    QHBoxLayout* const option_layout = new QHBoxLayout();
    option_layout->addWidget(new QLabel(tr("Option:"), this));
    option_layout->addWidget(option_widget);
    if (pill_layout)
      layout->addLayout(option_layout, 1, 1, Qt::AlignRight | Qt::AlignTop);
    else
      layout->addLayout(option_layout, 1, 0, 1, has_buttons ? 1 : 2, Qt::AlignLeft);
  }

  const int details_row = (pill_layout || option_widget) ? ((buttons_below_option && has_buttons) ? 3 : 2) : 1;
  QLabel* const author = new QLabel(
    tr("<strong>Author: </strong>%1").arg(info.author.empty() ? tr("Unknown") : QString::fromStdString(info.author)),
    this);
  author->setWordWrap(true);
  author->setEnabled(false);
  layout->addWidget(author, details_row, 0, 1, (has_buttons && details_row == 1) ? 1 : 2);

  if (has_buttons)
  {
    QHBoxLayout* const button_layout = new QHBoxLayout();
    QPushButton* const edit = new QPushButton(this);
    edit->setIcon(QIcon(u":/icons/monochrome/svg/edit-box-line.svg"_s));
    edit->setToolTip(tr("Edit Patch"));
    button_layout->addWidget(edit);
    connect(edit, &QPushButton::clicked, this, &GamePatchDetailsWidget::editRequested);

    QPushButton* const remove = new QPushButton(this);
    remove->setIcon(QIcon(u":/icons/monochrome/svg/trash-fill.svg"_s));
    remove->setToolTip(tr("Remove Patch"));
    button_layout->addWidget(remove);
    connect(remove, &QPushButton::clicked, this, &GamePatchDetailsWidget::removeRequested);

    const int button_row = (pill_layout || option_widget) ? (buttons_below_option ? 2 : 1) : details_row;
    layout->addLayout(button_layout, button_row, 1, Qt::AlignRight | Qt::AlignTop);
  }

  QLabel* const description = new QLabel(
    info.description.empty() ? tr("No description provided.") : QString::fromStdString(info.description), this);
  description->setWordWrap(true);
  description->setEnabled(false);
  layout->addWidget(description, details_row + 1, 0, 1, 2);
}

GamePatchDetailsWidget::~GamePatchDetailsWidget() = default;

const std::string& GamePatchDetailsWidget::getName() const
{
  return m_name;
}

bool GamePatchDetailsWidget::isChecked() const
{
  return m_toggle->isChecked();
}

void GamePatchDetailsWidget::onEnabledStateChanged(Qt::CheckState state)
{
  INISettingsInterface* si = m_dialog->getSettingsInterface();
  if (state == Qt::Checked)
    si->AddToStringList(Cheats::PATCHES_CONFIG_SECTION, "Enable", m_name.c_str());
  else
    si->RemoveFromStringList(Cheats::PATCHES_CONFIG_SECTION, "Enable", m_name.c_str());

  QtHost::SaveSettingsInterface(si, true, true);
  emit enabledChanged(state == Qt::Checked);
}

void GamePatchDetailsWidget::setOptionValue(u32 value)
{
  m_dialog->getSettingsInterface()->SetUIntValue(Cheats::PATCHES_CONFIG_SECTION, m_name.c_str(), value);
  m_dialog->saveGameSettings();
}

GamePatchSettingsWidget::GamePatchSettingsWidget(SettingsWindow* dialog, QWidget* parent)
  : QWidget(parent), m_dialog(dialog), m_placeholder_icon(u":/icons/monochrome/svg/search-close-line.svg"_s)
{
  m_ui.setupUi(this);

  m_ui.patchesScrollArea->viewport()->setAutoFillBackground(false);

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
    QtUtils::PaintItemViewPlaceholderText(static_cast<QWidget*>(watched), tr("No patches are available for this game."),
                                          &m_placeholder_icon);
    return true;
  }

  return QWidget::eventFilter(watched, event);
}

void GamePatchSettingsWidget::reloadList()
{
  m_patches = Cheats::GetCodeInfoList(m_dialog->getGameSerial(), m_dialog->getGameHash(), false, true, true);
  std::vector<std::string> enabled_list =
    m_dialog->getSettingsInterface()->GetStringList(Cheats::PATCHES_CONFIG_SECTION, Cheats::PATCH_ENABLE_CONFIG_KEY);

  const bool has_visible_patches =
    std::ranges::any_of(m_patches, [](const Cheats::CodeInfo& pi) { return !pi.hidden; });
  m_patches_container = new QWidget(m_ui.patchesScrollArea);
  if (!has_visible_patches)
    m_patches_container->setProperty("class", u"card"_s);

  QVBoxLayout* const layout = new QVBoxLayout(m_patches_container);
  layout->setContentsMargins(0, 0, 6, 0);
  layout->setSpacing(8);
  m_ui.patchesScrollArea->setWidget(m_patches_container);

  // QScrollArea enables auto-fill when installing its contents.
  m_patches_container->setAutoFillBackground(false);

  // The minimum size hint overestimates wrapped text, which would leave a gap after the last patch.
  m_patches_container->setMinimumHeight(1);

  // Patches that can be enabled automatically are tucked away in a collapsed section at the bottom.
  CollapsibleCardButton* compat_header = nullptr;
  QWidget* compat_container = nullptr;
  QVBoxLayout* compat_layout = nullptr;

  // Patches named "Group\Name" are placed in a collapsed section per group, after the ungrouped patches.
  // The list is sorted with ungrouped patches first, so sections can be added as they are found.
  std::vector<std::pair<std::string_view, QVBoxLayout*>> group_layouts;
  bool has_exclusive_groups = false;

  if (has_visible_patches)
  {
    for (const Cheats::CodeInfo& pi : m_patches)
    {
      if (pi.hidden)
        continue;

      const bool enabled = (std::find(enabled_list.begin(), enabled_list.end(), pi.name) != enabled_list.end());
      const bool is_compat_patch = pi.CanBeEnabledAutomatically();
      if (is_compat_patch && !compat_container)
      {
        compat_container = new QWidget(m_patches_container);
        compat_layout = new QVBoxLayout(compat_container);
        compat_layout->setContentsMargins(0, 0, 0, 0);
        compat_layout->setSpacing(8);

        compat_header = new CollapsibleCardButton(
          tr("Compatibility Patches"),
          m_dialog->getEffectiveBoolValue(Settings::INTERFACE_SECTION_NAME, "AutoEnablePatches", true) ?
            tr("These patches are enabled automatically when needed.") :
            tr("Automatic enabling is turned off, so these patches must be enabled manually."),
          compat_container, m_patches_container);
      }

      QVBoxLayout* item_layout = is_compat_patch ? compat_layout : layout;
      if (const std::string_view group = pi.GetNameParentPart(); !is_compat_patch && !group.empty())
      {
        const auto it = std::ranges::find(group_layouts, group, &std::pair<std::string_view, QVBoxLayout*>::first);
        if (it != group_layouts.end())
        {
          item_layout = it->second;
        }
        else
        {
          QWidget* const group_container = new QWidget(m_patches_container);
          item_layout = new QVBoxLayout(group_container);
          item_layout->setContentsMargins(0, 0, 0, 0);
          item_layout->setSpacing(8);

          const int count = static_cast<int>(std::ranges::count_if(m_patches, [group](const Cheats::CodeInfo& other) {
            return (!other.hidden && !other.CanBeEnabledAutomatically() && other.GetNameParentPart() == group);
          }));
          layout->addWidget(new CollapsibleCardButton(QtUtils::StringViewToQString(group),
                                                      tr("%n patches", nullptr, count), group_container,
                                                      m_patches_container));
          layout->addWidget(group_container);
          group_layouts.emplace_back(group, item_layout);
        }
      }

      GamePatchDetailsWidget* const it = new GamePatchDetailsWidget(pi, enabled, m_dialog, item_layout->parentWidget());
      item_layout->addWidget(it);

      // queued, because reloading the list destroys the widget that sent the signal
      connect(
        it, &GamePatchDetailsWidget::editRequested, this, [this, name = pi.name]() { editPatch(name); },
        Qt::QueuedConnection);
      connect(
        it, &GamePatchDetailsWidget::removeRequested, this, [this, name = pi.name]() { removePatch(name); },
        Qt::QueuedConnection);

      if (!pi.exclusive_group.empty())
      {
        has_exclusive_groups = true;
        connect(it, &GamePatchDetailsWidget::enabledChanged, this, &GamePatchSettingsWidget::updateExclusiveGroups);
      }
    }

    if (has_exclusive_groups)
      updateExclusiveGroups();
  }
  else
  {
    m_patches_container->installEventFilter(this);
  }

  if (compat_container)
  {
    layout->addWidget(compat_header);
    layout->addWidget(compat_container);
  }

  layout->addStretch();
}

void GamePatchSettingsWidget::updateExclusiveGroups()
{
  const auto widgets = m_patches_container->findChildren<GamePatchDetailsWidget*>();
  for (GamePatchDetailsWidget* widget : widgets)
  {
    const Cheats::CodeInfo* info = Cheats::FindCodeInInfoList(m_patches, widget->getName());
    if (!info || info->exclusive_group.empty() || widget->isChecked())
      continue;

    const bool group_enabled = std::ranges::any_of(widgets, [this, info](GamePatchDetailsWidget* other) {
      if (!other->isChecked())
        return false;

      const Cheats::CodeInfo* other_info = Cheats::FindCodeInInfoList(m_patches, other->getName());
      return (other_info && other_info->exclusive_group == info->exclusive_group);
    });
    widget->setEnabled(!group_enabled);
  }
}
