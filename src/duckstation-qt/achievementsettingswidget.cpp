// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "achievementsettingswidget.h"
#include "achievementlogindialog.h"
#include "mainwindow.h"
#include "qtutils.h"
#include "settingswindow.h"
#include "settingwidgetbinder.h"

#include "core/achievements.h"
#include "core/core.h"
#include "core/system.h"

#include "util/translation.h"

#include "common/bitutils.h"
#include "common/string_util.h"
#include "common/threading.h"

#include <QtCore/QDateTime>
#include <QtCore/QPointer>

#include "moc_achievementsettingswidget.cpp"

using namespace Qt::StringLiterals;

AchievementSettingsWidget::AchievementSettingsWidget(SettingsWindow* dialog, QWidget* parent)
  : QWidget(parent), m_dialog(dialog)
{
  SettingsInterface* sif = dialog->getSettingsInterface();

  m_ui.setupUi(this);
  setupAdditionalUi();

  SettingWidgetBinder::BindWidgetToBoolSetting(sif, m_ui.enable, Settings::ACHIEVEMENTS_SECTION_NAME, "Enabled", false);
  SettingWidgetBinder::BindWidgetToBoolSetting(sif, m_ui.hardcoreMode, Settings::ACHIEVEMENTS_SECTION_NAME,
                                               "ChallengeMode", false);
  SettingWidgetBinder::BindWidgetToBoolSetting(sif, m_ui.encoreMode, Settings::ACHIEVEMENTS_SECTION_NAME, "EncoreMode",
                                               false);
  SettingWidgetBinder::BindWidgetToBoolSetting(sif, m_ui.spectatorMode, Settings::ACHIEVEMENTS_SECTION_NAME,
                                               "SpectatorMode", false);
  SettingWidgetBinder::BindWidgetToBoolSetting(sif, m_ui.unpromotedAchievements, Settings::ACHIEVEMENTS_SECTION_NAME,
                                               "UnofficialTestMode", false);
  SettingWidgetBinder::BindWidgetToBoolSetting(sif, m_ui.achievementNotifications, Settings::ACHIEVEMENTS_SECTION_NAME,
                                               "Notifications", true);
  SettingWidgetBinder::BindSliderAndLabelToIntSetting(
    sif, m_ui.achievementNotificationsDuration, m_ui.achievementNotificationsDurationLabel,
    m_ui.resetAchievementNotificationsDuration, Settings::ACHIEVEMENTS_SECTION_NAME, "NotificationsDuration",
    Settings::DEFAULT_ACHIEVEMENT_NOTIFICATION_TIME, tr(" seconds"));
  SettingWidgetBinder::BindWidgetToBoolSetting(sif, m_ui.leaderboardNotifications, Settings::ACHIEVEMENTS_SECTION_NAME,
                                               "LeaderboardNotifications", true);
  SettingWidgetBinder::BindSliderAndLabelToIntSetting(
    sif, m_ui.leaderboardNotificationsDuration, m_ui.leaderboardNotificationsDurationLabel,
    m_ui.resetLeaderboardNotificationsDuration, Settings::ACHIEVEMENTS_SECTION_NAME, "LeaderboardsDuration",
    Settings::DEFAULT_LEADERBOARD_NOTIFICATION_TIME, tr(" seconds"));
  SettingWidgetBinder::BindWidgetToEnumSetting(
    sif, m_ui.notificationLocation, Settings::ACHIEVEMENTS_SECTION_NAME, "NotificationLocation",
    &Settings::ParseNotificationLocation, &Settings::GetNotificationLocationName,
    &Settings::GetNotificationLocationDisplayName, Settings::DEFAULT_ACHIEVEMENT_NOTIFICATION_LOCATION,
    NotificationLocation::MaxCount);
  SettingWidgetBinder::BindWidgetToBoolSetting(sif, m_ui.leaderboardTrackers, Settings::ACHIEVEMENTS_SECTION_NAME,
                                               "LeaderboardTrackers", true);
  SettingWidgetBinder::BindWidgetToBoolSetting(sif, m_ui.soundEffects, Settings::ACHIEVEMENTS_SECTION_NAME,
                                               "SoundEffects", true);
  SettingWidgetBinder::BindWidgetToBoolSetting(sif, m_ui.prefetchBadges, Settings::ACHIEVEMENTS_SECTION_NAME,
                                               "PrefetchBadges", Settings::DEFAULT_ACHIEVEMENT_BADGE_PREFETCH);
  SettingWidgetBinder::BindWidgetToEnumSetting(
    sif, m_ui.challengeIndicatorMode, Settings::ACHIEVEMENTS_SECTION_NAME, "ChallengeIndicatorMode",
    &Settings::ParseAchievementChallengeIndicatorMode, &Settings::GetAchievementChallengeIndicatorModeName,
    &Settings::GetAchievementChallengeIndicatorModeDisplayName, Settings::DEFAULT_ACHIEVEMENT_CHALLENGE_INDICATOR_MODE,
    AchievementChallengeIndicatorMode::MaxCount);
  SettingWidgetBinder::BindWidgetToEnumSetting(
    sif, m_ui.progressIndicatorMode, Settings::ACHIEVEMENTS_SECTION_NAME, "ProgressIndicatorMode",
    &Settings::ParseAchievementProgressIndicatorMode, &Settings::GetAchievementProgressIndicatorModeName,
    &Settings::GetAchievementProgressIndicatorModeDisplayName, Settings::DEFAULT_ACHIEVEMENT_PROGRESS_INDICATOR_MODE,
    AchievementProgressIndicatorMode::MaxCount);
  SettingWidgetBinder::BindWidgetToEnumSetting(
    sif, m_ui.indicatorLocation, Settings::ACHIEVEMENTS_SECTION_NAME, "IndicatorLocation",
    &Settings::ParseNotificationLocation, &Settings::GetNotificationLocationName,
    &Settings::GetNotificationLocationDisplayName, Settings::DEFAULT_ACHIEVEMENT_INDICATOR_LOCATION,
    NotificationLocation::MaxCount);
  SettingWidgetBinder::BindWidgetToBoolSetting(sif, m_ui.richPresenceMonitor, Settings::ACHIEVEMENTS_SECTION_NAME,
                                               "RichPresenceMonitor", false);

  m_ui.changeSoundsLink->setText(
    QStringLiteral("<a href=\"https://github.com/stenzek/duckstation/wiki/Resource-Overrides\"><span "
                   "style=\"text-decoration: none;\">&nbsp;%1</span></a>")
      .arg(tr("(Customize)")));

  dialog->registerWidgetHelp(m_ui.enable, tr("Enable Achievement Tracking"), tr("Unchecked"),
                             tr("When enabled and logged in, DuckStation will scan for achievements when starting a "
                                "game, and track your progress."));
  dialog->registerWidgetHelp(m_ui.hardcoreMode, tr("Enable Hardcore Mode"), tr("Unchecked"),
                             tr("\"Challenge\" mode for achievements, including leaderboard tracking. Disables save "
                                "state, cheats, and slowdown functions."));
  dialog->registerWidgetHelp(m_ui.encoreMode, tr("Enable Encore Mode"), tr("Unchecked"),
                             tr("When enabled, each session will behave as if no achievements have been unlocked."));
  dialog->registerWidgetHelp(m_ui.spectatorMode, tr("Enable Spectator Mode"), tr("Unchecked"),
                             tr("When enabled, DuckStation will assume all achievements are locked and not send any "
                                "unlock notifications to the server."));
  dialog->registerWidgetHelp(m_ui.unpromotedAchievements, tr("Test Unpromoted Achievements"), tr("Unchecked"),
                             tr("When enabled, DuckStation will track unpromoted achievements. Unlocks will be saved "
                                "locally and not sent to RetroAchievements."));
  dialog->registerWidgetHelp(m_ui.achievementNotifications, tr("Show Achievement Notifications"), tr("Checked"),
                             tr("Displays popup messages on events such as achievement unlocks and game completion."));
  dialog->registerWidgetHelp(m_ui.resetAchievementNotificationsDuration, tr("Reset Achievement Notification Duration"),
                             tr("N/A"),
                             dialog->isPerGameSettings() ? tr("Resets the duration to the global setting.") :
                                                           tr("Resets the duration to the default."));
  dialog->registerWidgetHelp(
    m_ui.leaderboardNotifications, tr("Show Leaderboard Notifications"), tr("Checked"),
    tr("Displays popup messages when starting, submitting, or failing a leaderboard challenge."));
  dialog->registerWidgetHelp(m_ui.resetLeaderboardNotificationsDuration, tr("Reset Leaderboard Notification Duration"),
                             tr("N/A"),
                             dialog->isPerGameSettings() ? tr("Resets the duration to the global setting.") :
                                                           tr("Resets the duration to the default."));
  dialog->registerWidgetHelp(m_ui.leaderboardTrackers, tr("Show Leaderboard Trackers"), tr("Checked"),
                             tr("Shows a timer in the selected location when leaderboard challenges are active."));
  dialog->registerWidgetHelp(
    m_ui.soundEffects, tr("Enable Sound Effects"), tr("Checked"),
    tr("Plays sound effects for events such as achievement unlocks and leaderboard submissions."));
  dialog->registerWidgetHelp(m_ui.prefetchBadges, tr("Prefetch Badges"), tr("Checked"),
                             tr("Downloads all locked achievement badges while starting the game. This will reduce "
                                "delays in the images being shown when unlocking achievements."));
  dialog->registerWidgetHelp(m_ui.notificationLocation, tr("Notification Location"), tr("Top Left"),
                             tr("Selects the screen location for achievement and leaderboard notifications."));
  dialog->registerWidgetHelp(m_ui.notificationScale, tr("Notification Size"), tr("Automatic"),
                             tr("Determines the size of achievement notification popups. Automatic will use the same "
                                "scaling as the Big Picture UI."));
  dialog->registerWidgetHelp(m_ui.notificationScaleCustom, tr("Custom Notification Scale"), tr("100%"),
                             tr("Sets the custom scale percentage for achievement notifications."));
  dialog->registerWidgetHelp(
    m_ui.challengeIndicatorMode, tr("Challenge Indicators"), tr("Show Notifications"),
    tr("Shows a notification or icons in the selected location when a challenge/primed achievement is active."));
  dialog->registerWidgetHelp(
    m_ui.indicatorLocation, tr("Indicator Location"), tr("Bottom Right"),
    tr("Selects the screen location for challenge/progress indicators, and leaderboard trackers."));
  dialog->registerWidgetHelp(m_ui.indicatorScale, tr("Indicator Size"), tr("Automatic"),
                             tr("Determines the size of challenge/progress indicators. Automatic will use the same "
                                "scaling as the Big Picture UI."));
  dialog->registerWidgetHelp(m_ui.indicatorScaleCustom, tr("Custom Indicator Scale"), tr("100%"),
                             tr("Sets the custom scale percentage for challenge/progress indicators."));
  dialog->registerWidgetHelp(
    m_ui.progressIndicatorMode, tr("Progress Indicators"), tr("Checked"),
    tr("Shows a popup in the selected location when progress towards a measured achievement changes."));
  dialog->registerWidgetHelp(
    m_ui.richPresenceMonitor, tr("Rich Presence Monitor"), tr("Unchecked"),
    tr("Always displays the current RetroAchievements rich presence string in the indicator area."));

  connect(m_ui.enable, &ToggleButton::checkStateChanged, this, &AchievementSettingsWidget::updateEnableState);
  connect(m_ui.hardcoreMode, &QCheckBox::checkStateChanged, this,
          &AchievementSettingsWidget::onHardcoreModeStateChanged);
  connect(m_ui.spectatorMode, &QCheckBox::checkStateChanged, this, &AchievementSettingsWidget::updateEnableState);
  connect(m_ui.achievementNotifications, &QCheckBox::checkStateChanged, this,
          &AchievementSettingsWidget::updateEnableState);
  connect(m_ui.leaderboardNotifications, &QCheckBox::checkStateChanged, this,
          &AchievementSettingsWidget::updateEnableState);

  if (!m_dialog->isPerGameSettings())
  {
    connect(m_ui.login, &QPushButton::clicked, this, &AchievementSettingsWidget::onLoginPressed);
    connect(m_ui.logout, &QPushButton::clicked, this, &AchievementSettingsWidget::onLogoutPressed);
    connect(m_ui.registerUser, &QPushButton::clicked, this, &AchievementSettingsWidget::onRegisterUserPressed);
    connect(m_ui.viewProfile, &QPushButton::clicked, this, &AchievementSettingsWidget::onViewProfilePressed);
    connect(g_core_thread, &CoreThread::achievementsLoginSuccess, this, &AchievementSettingsWidget::updateLoginState);
    updateLoginState();
  }
  else
  {
    // remove login, not relevant for per-game
    m_ui.verticalLayout->removeWidget(m_ui.loginBox);
    delete m_ui.loginBox;
    m_ui.loginBox = nullptr;
    m_ui.userBadge = nullptr;
    m_ui.loginStatus = nullptr;
    m_ui.login = nullptr;
    m_ui.logout = nullptr;
    m_ui.viewProfile = nullptr;
    m_ui.registerUser = nullptr;
  }

  updateEnableState();
}

AchievementSettingsWidget::~AchievementSettingsWidget() = default;

void AchievementSettingsWidget::setupAdditionalUi()
{
  QFont title_font(m_ui.enable->font());
  title_font.setPixelSize(14);
  m_ui.enable->setFont(title_font);
  m_ui.iconLabel->setPixmap(QPixmap(QtHost::GetResourceQPath(Achievements::RA_LOGO_SVG_ICON_NAME, true)));

  const auto setup_scale_option = [this](const char* key, QComboBox* cb, QSpinBox* sb) {
    if (m_dialog->isPerGameSettings())
    {
      const int global_value = Core::GetIntSettingValue(Settings::ACHIEVEMENTS_SECTION_NAME, key,
                                                        Settings::ACHIEVEMENT_NOTIFICATION_SCALE_AUTO);
      cb->addItem(
        QCoreApplication::translate("SettingWidgetBinder", "Use Global Setting [%1]")
          .arg((global_value < 0) ? tr("Use OSD Scale") : ((global_value == 0) ? tr("Automatic") : tr("Custom"))));
    }

    cb->addItem(tr("Automatic"));
    cb->addItem(tr("Use OSD Scale"));
    cb->addItem(tr("Custom"));

    const int option_offset = static_cast<int>(BoolToUInt32(m_dialog->isPerGameSettings()));
    if (const std::optional<int> custom_scale = m_dialog->getIntValue(
          Settings::ACHIEVEMENTS_SECTION_NAME, key,
          m_dialog->isPerGameSettings() ? std::nullopt :
                                          std::optional<int>(Settings::ACHIEVEMENT_NOTIFICATION_SCALE_AUTO));
        custom_scale.has_value())
    {
      if (custom_scale.value() <= 0.0f)
      {
        cb->setCurrentIndex(((custom_scale.value() < 0.0f) ? 1 : 0) + option_offset);
        sb->setVisible(false);
        sb->setValue(100); // good initial value for custom scale if the user switches to it
      }
      else
      {
        cb->setCurrentIndex(2 + option_offset);
        sb->setVisible(true);
        sb->setValue(custom_scale.value());
      }
    }
    else
    {
      cb->setCurrentIndex(0);
      sb->setVisible(false);
      sb->setValue(100);
    }

    connect(cb, &QComboBox::currentIndexChanged, this, [this, key, sb, option_offset](int index) {
      if (index == option_offset + 0)
      {
        m_dialog->setIntSettingValue(Settings::ACHIEVEMENTS_SECTION_NAME, key,
                                     Settings::ACHIEVEMENT_NOTIFICATION_SCALE_AUTO);
        sb->setVisible(false);
      }
      else if (index == option_offset + 1)
      {
        m_dialog->setIntSettingValue(Settings::ACHIEVEMENTS_SECTION_NAME, key,
                                     Settings::ACHIEVEMENT_NOTIFICATION_SCALE_OSD_SCALE);
        sb->setVisible(false);
      }
      else if (index == option_offset + 2)
      {
        m_dialog->setIntSettingValue(Settings::ACHIEVEMENTS_SECTION_NAME, key, sb->value());
        sb->setVisible(true);
      }
      else
      {
        m_dialog->removeSettingValue(Settings::ACHIEVEMENTS_SECTION_NAME, key);
        sb->setVisible(false);
      }
    });

    connect(sb, &QSpinBox::valueChanged, this,
            [this, key](int value) { m_dialog->setIntSettingValue(Settings::ACHIEVEMENTS_SECTION_NAME, key, value); });
  };

  setup_scale_option("NotificationScale", m_ui.notificationScale, m_ui.notificationScaleCustom);
  setup_scale_option("IndicatorScale", m_ui.indicatorScale, m_ui.indicatorScaleCustom);
}

void AchievementSettingsWidget::updateEnableState()
{
  const bool enabled = m_dialog->getEffectiveBoolValue(Settings::ACHIEVEMENTS_SECTION_NAME, "Enabled", false);
  const bool spectator_enabled =
    m_dialog->getEffectiveBoolValue(Settings::ACHIEVEMENTS_SECTION_NAME, "SpectatorMode", false);
  if (m_ui.userBadge)
    m_ui.userBadge->setEnabled(enabled);
  if (m_ui.loginStatus)
    m_ui.loginStatus->setEnabled(enabled);
  m_ui.settingsGroup->setEnabled(enabled);
  m_ui.encoreMode->setEnabled(enabled && !spectator_enabled);
  m_ui.notificationsGroup->setEnabled(enabled);
  m_ui.progressTrackingGroup->setEnabled(enabled);

  const bool notifications =
    enabled && m_dialog->getEffectiveBoolValue(Settings::ACHIEVEMENTS_SECTION_NAME, "Notifications", true);
  const bool lb_notifications =
    enabled && m_dialog->getEffectiveBoolValue(Settings::ACHIEVEMENTS_SECTION_NAME, "LeaderboardNotifications", true);
  m_ui.achievementNotificationsDuration->setEnabled(notifications);
  m_ui.achievementNotificationsDurationLabel->setEnabled(notifications);
  m_ui.resetAchievementNotificationsDuration->setEnabled(notifications);
  m_ui.leaderboardNotificationsDuration->setEnabled(lb_notifications);
  m_ui.leaderboardNotificationsDurationLabel->setEnabled(lb_notifications);
  m_ui.resetLeaderboardNotificationsDuration->setEnabled(lb_notifications);
}

void AchievementSettingsWidget::onHardcoreModeStateChanged()
{
  if (!QtHost::IsSystemValid())
    return;

  const bool enabled = m_dialog->getEffectiveBoolValue(Settings::ACHIEVEMENTS_SECTION_NAME, "Enabled", false);
  const bool challenge = m_dialog->getEffectiveBoolValue(Settings::ACHIEVEMENTS_SECTION_NAME, "ChallengeMode", false);
  if (!enabled || !challenge)
    return;

  // don't bother prompting if the game doesn't have achievements
  {
    auto lock = Achievements::GetLock();
    if (!Achievements::HasActiveGame())
      return;
  }

  QMessageBox* const msgbox = QtUtils::NewMessageBox(
    this, QMessageBox::Question, tr("Restart Game"),
    tr("Hardcore mode will not be enabled until the game is restarted. Do you want to restart the game now?"),
    QMessageBox::Yes | QMessageBox::No, QMessageBox::NoButton);
  msgbox->connect(msgbox, &QMessageBox::accepted, this, []() { g_core_thread->resetSystem(true); });
  msgbox->open();
}

void AchievementSettingsWidget::updateLoginState()
{
  m_ui.userBadge->setPixmap(QPixmap(QtHost::GetResourceQPath("images/ra-generic-user.png", true)));
  QtUtils::SetLabelPixmapPathOrURL(
    m_ui.userBadge, Core::GetBaseStringSettingValue(Settings::ACHIEVEMENTS_SECTION_NAME, "AvatarURL"), true);

  const std::string username = Core::GetBaseStringSettingValue(Settings::ACHIEVEMENTS_SECTION_NAME, "Username");
  const bool logged_in = !username.empty();

  if (logged_in)
  {
    const u64 login_unix_timestamp =
      StringUtil::FromCharsExact<u64>(
        Core::GetBaseStringSettingValue(Settings::ACHIEVEMENTS_SECTION_NAME, "LoginTimestamp", "0"))
        .value_or(0);
    const TinyString login_timestamp =
      Host::FormatRelativeDateTime(static_cast<std::time_t>(login_unix_timestamp), false, false);
    m_ui.loginStatus->setText(tr("Logged in as %1").arg(QtUtils::StringViewToQStringView(username)));
    m_ui.loginTime->setText(tr("Token generated %1").arg(QtUtils::StringViewToQStringView(login_timestamp)));
  }
  else
  {
    m_ui.loginStatus->setText(tr("Not Logged In."));
    m_ui.loginTime->setText(tr("Create an account or log in to use RetroAchievements."));
  }

  m_ui.viewProfile->setVisible(logged_in);
  m_ui.viewProfile->setEnabled(logged_in);
  m_ui.logout->setVisible(logged_in);
  m_ui.logout->setEnabled(logged_in);
  m_ui.registerUser->setVisible(!logged_in);
  m_ui.registerUser->setEnabled(!logged_in);
  m_ui.login->setVisible(!logged_in);
  m_ui.login->setEnabled(!logged_in);
}

void AchievementSettingsWidget::onLoginPressed()
{
  AchievementLoginDialog* login = new AchievementLoginDialog(this, Achievements::LoginRequestReason::UserInitiated);
  connect(login, &AchievementLoginDialog::accepted, this, &AchievementSettingsWidget::onLoginCompleted);
  login->open();
}

void AchievementSettingsWidget::onLogoutPressed()
{
  if (Core::GetBaseStringSettingValue(Settings::ACHIEVEMENTS_SECTION_NAME, "Username").empty())
    return;

  Host::RunOnCoreThread([widget = QPointer<AchievementSettingsWidget>(this)]() mutable {
    Achievements::Logout();
    Host::RunOnUIThread([widget = std::move(widget)]() mutable {
      if (widget)
        widget->updateLoginState();
    });
  });
}

void AchievementSettingsWidget::onLoginCompleted()
{
  updateLoginState();

  // Login can enable achievements/hardcore.
  if (!m_ui.enable->isChecked() && Core::GetBaseBoolSettingValue(Settings::ACHIEVEMENTS_SECTION_NAME, "Enabled", false))
  {
    m_ui.enable->setChecked(true);
    updateEnableState();
  }
  if (!m_ui.hardcoreMode->isChecked() &&
      Core::GetBaseBoolSettingValue(Settings::ACHIEVEMENTS_SECTION_NAME, "ChallengeMode", false))
    m_ui.hardcoreMode->setChecked(true);
}

void AchievementSettingsWidget::onRegisterUserPressed()
{
  QtUtils::OpenURL(this, QUrl(QString::fromLatin1(Achievements::RA_REGISTER_URL)));
}

void AchievementSettingsWidget::onViewProfilePressed()
{
  const std::string username(Core::GetBaseStringSettingValue(Settings::ACHIEVEMENTS_SECTION_NAME, "Username"));
  if (username.empty())
    return;

  QtUtils::OpenURL(this, QUrl(QString::fromStdString(Achievements::GetProfileURL(username))));
}
