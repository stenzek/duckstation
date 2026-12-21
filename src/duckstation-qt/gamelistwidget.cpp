// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "gamelistwidget.h"
#include "mainwindow.h"
#include "qthost.h"
#include "qtprogresscallback.h"
#include "qtutils.h"
#include "settingswindow.h"

#include "core/achievements.h"
#include "core/core.h"
#include "core/fullscreenui.h"
#include "core/game_list.h"
#include "core/host.h"
#include "core/settings.h"
#include "core/system.h"

#include "util/animated_image.h"
#include "util/http_cache.h"
#include "util/translation.h"

#include "common/assert.h"
#include "common/error.h"
#include "common/file_system.h"
#include "common/log.h"
#include "common/path.h"
#include "common/string_util.h"
#include "common/threading.h"

#include "fmt/format.h"

#include <QtCore/QDate>
#include <QtCore/QDateTime>
#include <QtCore/QPointer>
#include <QtCore/QSortFilterProxyModel>
#include <QtCore/QTimeZone>
#include <QtGui/QActionGroup>
#include <QtGui/QGuiApplication>
#include <QtGui/QIcon>
#include <QtGui/QLinearGradient>
#include <QtGui/QPainter>
#include <QtGui/QPainterPath>
#include <QtGui/QPixmap>
#include <QtGui/QWheelEvent>
#include <QtWidgets/QHeaderView>
#include <QtWidgets/QMenu>
#include <QtWidgets/QScrollBar>
#include <QtWidgets/QStyledItemDelegate>
#include <QtWidgets/QToolTip>
#include <algorithm>
#include <cmath>
#include <limits>

#include "moc_gamelistwidget.cpp"
#include "ui_emptygamelistwidget.h"

LOG_CHANNEL(GameList);

using namespace Qt::StringLiterals;

static constexpr int VIEW_MODE_LIST = 0;
static constexpr int VIEW_MODE_GRID = 1;
static constexpr int VIEW_MODE_NO_GAMES = 2;

static constexpr int GAME_ICON_MIN_SIZE = 16;
static constexpr int GAME_ICON_DEFAULT_SIZE = 16;
static constexpr int GAME_ICON_MAX_SIZE = 80;
static constexpr int GAME_ICON_SIZE_STEP = 4;
static constexpr int GAME_ICON_PADDING = 12;
static constexpr int GAME_ICON_ANIMATION_LOOPS = 5;

static constexpr float MIN_COVER_SCALE = 0.1f;
static constexpr float DEFAULT_COVER_SCALE = 0.45f;
static constexpr float MAX_COVER_SCALE = 2.0f;
static constexpr float COVER_SCALE_STEP = 0.05f;
static constexpr int COVER_ART_SIZE = 512;
static constexpr int COVER_ART_SPACING = 32;
static constexpr int MIN_COVER_CACHE_SIZE = 256;
static constexpr int MIN_COVER_CACHE_ROW_BUFFER = 4;

static constexpr QSize FLAG_PIXMAP_SIZE(30, 20);
static constexpr QSize ACHIEVEMENT_PIXMAP_SIZE(16, 16);
static constexpr QSize COMPATIBILITY_PIXMAP_SIZE(96, 24);

static const char* SUPPORTED_FORMATS_STRING =
  QT_TRANSLATE_NOOP("GameListWidget", ".cue (Cue Sheets)\n"
                                      ".iso (Single Track Image)\n"
                                      ".ecm (Error Code Modeling Image)\n"
                                      ".mds (Media Descriptor Sidecar)\n"
                                      ".ccd (CloneCD Image)\n"
                                      ".chd (Compressed Hunks of Data)\n"
                                      ".pbp (PlayStation Portable, Only Decrypted)");

static_assert(static_cast<int>(GameList::Column::Type) == GameListModel::Column_Icon);
static_assert(static_cast<int>(GameList::Column::Serial) == GameListModel::Column_Serial);
static_assert(static_cast<int>(GameList::Column::Title) == GameListModel::Column_Title);
static_assert(static_cast<int>(GameList::Column::FileTitle) == GameListModel::Column_FileTitle);
static_assert(static_cast<int>(GameList::Column::Developer) == GameListModel::Column_Developer);
static_assert(static_cast<int>(GameList::Column::Publisher) == GameListModel::Column_Publisher);
static_assert(static_cast<int>(GameList::Column::Genre) == GameListModel::Column_Genre);
static_assert(static_cast<int>(GameList::Column::Year) == GameListModel::Column_Year);
static_assert(static_cast<int>(GameList::Column::Players) == GameListModel::Column_Players);
static_assert(static_cast<int>(GameList::Column::TimePlayed) == GameListModel::Column_TimePlayed);
static_assert(static_cast<int>(GameList::Column::LastPlayed) == GameListModel::Column_LastPlayed);
static_assert(static_cast<int>(GameList::Column::FileSize) == GameListModel::Column_FileSize);
static_assert(static_cast<int>(GameList::Column::DataSize) == GameListModel::Column_DataSize);
static_assert(static_cast<int>(GameList::Column::Region) == GameListModel::Column_Region);
static_assert(static_cast<int>(GameList::Column::Achievements) == GameListModel::Column_Achievements);

static void resizeImage(QImage* image, const QSize& expected_size)
{
  // Get source image in RGB32 format for QPainter.
  const QImage::Format original_format = image->format();
  const QImage::Format expected_format =
    image->hasAlphaChannel() ? QImage::Format_ARGB32_Premultiplied : QImage::Format_RGB32;
  if (original_format != expected_format)
    *image = image->convertToFormat(expected_format);

  if (image->size() == expected_size)
    return;

  if ((static_cast<float>(image->width()) / static_cast<float>(image->height())) >=
      (static_cast<float>(expected_size.width()) / static_cast<float>(expected_size.height())))
  {
    *image = image->scaledToWidth(expected_size.width(), Qt::SmoothTransformation);
  }
  else
  {
    *image = image->scaledToHeight(expected_size.height(), Qt::SmoothTransformation);
  }
}

static void resizeAndPadImage(QImage* image, const QSize& expected_size, bool fill_with_top_left, bool expand_to_fill)
{
  // Get source image in RGB32 format for QPainter.
  // fill_with_top_left is used for the game list background, which cannot be transparent.
  const QImage::Format original_format = image->format();
  const QImage::Format expected_format =
    (image->hasAlphaChannel() && !fill_with_top_left) ? QImage::Format_ARGB32_Premultiplied : QImage::Format_RGB32;
  if (original_format != expected_format)
    *image = image->convertToFormat(expected_format);

  if (image->size() == expected_size)
    return;

  if (((static_cast<float>(image->width()) / static_cast<float>(image->height())) >=
       (static_cast<float>(expected_size.width()) / static_cast<float>(expected_size.height()))) != expand_to_fill)
  {
    *image = image->scaledToWidth(expected_size.width(), Qt::SmoothTransformation);
  }
  else
  {
    *image = image->scaledToHeight(expected_size.height(), Qt::SmoothTransformation);
  }

  if (image->size() == expected_size)
    return;

  // QPainter works in unscaled coordinates.
  int xoffs = 0;
  int yoffs = 0;
  const int image_width = image->width();
  const int image_height = image->height();
  if ((image_width < expected_size.width()) != expand_to_fill)
  {
    xoffs = static_cast<int>(static_cast<qreal>((expected_size.width() - image_width) / 2) / image->devicePixelRatio());
  }
  if ((image_height < expected_size.height()) != expand_to_fill)
  {
    yoffs =
      static_cast<int>(static_cast<qreal>((expected_size.height() - image_height) / 2) / image->devicePixelRatio());
  }

  QImage padded_image(expected_size, fill_with_top_left ? expected_format : QImage::Format_ARGB32_Premultiplied);
  padded_image.setDevicePixelRatio(image->devicePixelRatio());
  if (fill_with_top_left)
    padded_image.fill(image->pixel(0, 0));
  else
    padded_image.fill(Qt::transparent);

  QPainter painter;
  if (painter.begin(&padded_image))
  {
    painter.setCompositionMode(QPainter::CompositionMode_Source);
    painter.drawImage(xoffs, yoffs, *image);
    painter.end();
  }

  *image = std::move(padded_image);
}

static void fastResizePixmap(QPixmap& pm, const QSize& expected_size)
{
  if (pm.size() == expected_size)
    return;

  if ((static_cast<float>(pm.width()) / static_cast<float>(pm.height())) >=
      (static_cast<float>(expected_size.width()) / static_cast<float>(expected_size.height())))
  {
    pm = pm.scaledToWidth(expected_size.width(), Qt::FastTransformation);
  }
  else
  {
    pm = pm.scaledToHeight(expected_size.height(), Qt::FastTransformation);
  }
}

// Draws an entry's artwork for when it has no cover image, filling the image. Covers have the title, and both have a
// badge if one is given and they're large enough. Only uses QImage and QFont, so it can be called from worker threads.
static void drawGeneratedArtwork(QImage* image, std::string_view title, const QImage& badge, bool icon_style)
{
  using namespace GameList::GeneratedArtwork;

  image->fill(Qt::transparent);

  QPainter painter;
  if (!painter.begin(image))
    return;

  painter.setRenderHint(QPainter::Antialiasing, true);
  painter.setRenderHint(QPainter::SmoothPixmapTransform, true);

  const QSize unscaled_size = QtUtils::GetDeviceIndependentSize(image->size(), image->devicePixelRatio());
  const qreal size = static_cast<qreal>(unscaled_size.width());
  const QRectF rect(0.0, 0.0, size, size);
  const qreal corner_radius = size * (icon_style ? ICON_CORNER_RADIUS : COVER_CORNER_RADIUS);
  const auto [start_color, end_color] = GetColors(title);
  constexpr auto to_qcolor = [](u32 rgba) {
    return QColor(static_cast<int>(rgba & 0xFF), static_cast<int>((rgba >> 8) & 0xFF),
                  static_cast<int>((rgba >> 16) & 0xFF));
  };
  QLinearGradient gradient(rect.topLeft(), rect.bottomRight());
  gradient.setColorAt(0.0, to_qcolor(start_color));
  gradient.setColorAt(1.0, to_qcolor(end_color));
  QPainterPath background;
  background.addRoundedRect(rect, corner_radius, corner_radius);
  painter.fillPath(background, gradient);

  // Everything else is only drawn where the background is, so it stays inside the rounded corners.
  painter.setCompositionMode(QPainter::CompositionMode_SourceAtop);

  QFont font;
  font.setFamilies(QtHost::GetRobotoFontFamilies());
  font.setBold(true);

  // Covers have a large faint monogram behind the title, which gives covers of different games distinct shapes.
  const QString monogram = QtUtils::StringViewToQString(GetMonogram(title).view());
  if (!monogram.isEmpty())
  {
    const qreal max_width = size * (icon_style ? ICON_MONOGRAM_MAX_WIDTH : COVER_MONOGRAM_MAX_WIDTH);
    int font_size = std::max(static_cast<int>(size * (icon_style ? ICON_MONOGRAM_SIZE : COVER_MONOGRAM_SIZE)), 1);
    font.setPixelSize(font_size);
    const qreal width = QFontMetricsF(font).horizontalAdvance(monogram);
    if (width > max_width)
    {
      font_size = std::max(static_cast<int>(static_cast<qreal>(font_size) * max_width / width), 1);
      font.setPixelSize(font_size);
    }

    // Centre the ascent and descent on the point.
    const QFontMetricsF fm(font);
    const qreal center_y = size * (icon_style ? 0.5 : COVER_MONOGRAM_CENTER_Y);
    painter.setFont(font);
    painter.setPen(QColor(255, 255, 255, icon_style ? 255 : COVER_MONOGRAM_ALPHA));
    painter.drawText(
      QPointF((size - fm.horizontalAdvance(monogram)) * 0.5, center_y + (fm.ascent() - fm.descent()) * 0.5), monogram);
  }

  if (!icon_style)
  {
    // Long titles shrink until they fit in the lower half, and are cut off after a few lines.
    const QString qtitle = QtUtils::StringViewToQString(title);
    const qreal margin = size * MARGIN;
    const qreal layout_width = size - margin * 2.0;
    const qreal min_font_size = size * MIN_TITLE_SIZE;
    int font_size = std::max(static_cast<int>(size * TITLE_SIZE), 1);
    const auto measure_title = [&font, &font_size, &qtitle, layout_width]() {
      font.setPixelSize(font_size);
      return QFontMetricsF(font).boundingRect(QRectF(0.0, 0.0, layout_width, 0.0), Qt::TextWordWrap, qtitle).height();
    };
    qreal title_height = measure_title();
    while (title_height > size * MAX_TITLE_HEIGHT && font_size > min_font_size && font_size > 1)
    {
      font_size = std::max(static_cast<int>(static_cast<qreal>(font_size) * TITLE_SHRINK_FACTOR), 1);
      title_height = measure_title();
    }

    title_height = std::min(title_height, QFontMetricsF(font).lineSpacing() * static_cast<qreal>(MAX_TITLE_LINES));
    painter.setFont(font);
    painter.setPen(Qt::white);
    painter.drawText(QRectF(margin, size - margin - title_height, layout_width, title_height),
                     Qt::AlignLeft | Qt::AlignTop | Qt::TextWordWrap, qtitle);
  }

  // Content that isn't a plain disc gets a badge with its type, top-right on covers and bottom-right on icons.
  if (!badge.isNull() && (!icon_style || size >= ICON_BADGE_MIN_SIZE))
  {
    const qreal radius = size * (icon_style ? ICON_BADGE_RADIUS : BADGE_RADIUS);
    const qreal offset = size * (icon_style ? ICON_BADGE_MARGIN : MARGIN) + radius;
    const qreal icon_size = radius * BADGE_ICON_SIZE;
    const QPointF center(size - offset, icon_style ? (size - offset) : offset);
    painter.setPen(Qt::NoPen);
    painter.setBrush(QColor(0, 0, 0, icon_style ? ICON_BADGE_ALPHA : BADGE_ALPHA));
    painter.drawEllipse(center, radius, radius);
    painter.drawImage(QRectF(center.x() - icon_size * 0.5, center.y() - icon_size * 0.5, icon_size, icon_size), badge);
  }

  painter.end();
}

template<class T>
static void resizeGameIcon(T& pm, int icon_size)
{
  const int pm_width = pm.width();
  const int pm_height = pm.height();

  // Manually transforms, we want to truncate this size, not round.
  const qreal scale = (static_cast<qreal>(icon_size) / static_cast<qreal>(pm_width)) * pm.devicePixelRatio();
  const int scaled_pm_width = static_cast<int>(static_cast<qreal>(pm_width) * scale);
  const int scaled_pm_height = static_cast<int>(static_cast<qreal>(pm_height) * scale);

  if (pm_width != scaled_pm_width || pm_height != scaled_pm_height)
    QtUtils::ResizeSharpBilinear(pm, std::max(scaled_pm_width, scaled_pm_height), pm_width);
}

// Draws the favorite star, if any, at the bottom-right of an icon in the list view.
static void drawFavoriteIconOverlay(QPainter* painter, const QModelIndex& index, const QRect& icon_rect)
{
  const QIcon star = qvariant_cast<QIcon>(index.data(GameListModel::FavoriteOverlayRole));
  if (star.isNull())
    return;

  const int star_size = std::max(icon_rect.width() * 2 / 5, 10);
  star.paint(painter,
             QRect(icon_rect.bottomRight() - QPoint(star_size - 1, star_size - 1), QSize(star_size, star_size)));
}

static QString sizeToString(s64 size)
{
  return (size >= 0) ? QtUtils::StringViewToQString(Host::FormatByteSize(static_cast<u64>(size))) :
                       QCoreApplication::translate("GameList", "Unknown");
}

GameListModel::GameListModel(GameListWidget* parent)
  : QAbstractTableModel(parent), m_device_pixel_ratio(parent->devicePixelRatio()),
    m_favorite_icon(QtHost::GetResourceQPath("images/favorite-star.svg", true)),
    m_icon_pixmap_cache(MIN_COVER_CACHE_SIZE)
{
  reloadSettings();

  loadCommonImages();
  loadCoverScaleDependentPixmaps();

  connect(g_core_thread, &CoreThread::gameListRowsChanged, this, &GameListModel::rowsChanged);
}

GameListModel::~GameListModel() = default;

void GameListModel::loadSettings()
{
  m_cover_scale =
    Core::GetBaseFloatSettingValue(GameList::UI_SECTION_NAME, "GameListCoverArtScale", DEFAULT_COVER_SCALE);
  m_icon_size = Core::GetBaseIntSettingValue(GameList::UI_SECTION_NAME, "GameListIconSize", GAME_ICON_DEFAULT_SIZE);
  m_show_localized_titles = Core::GetBaseBoolSettingValue(
    GameList::UI_SECTION_NAME, GameList::SETTING_KEY_LOCALIZED_TITLES, GameList::DEFAULT_LOCALIZED_TITLES);
  m_show_titles_for_covers = Core::GetBaseBoolSettingValue(
    GameList::UI_SECTION_NAME, GameList::SETTING_KEY_COVER_TITLES, GameList::DEFAULT_COVER_TITLES);
  m_icon_source = GameList::ParseIconSourceName(
                    Core::GetBaseTinyStringSettingValue(GameList::UI_SECTION_NAME, GameList::SETTING_KEY_ICON_SOURCE,
                                                        GameList::GetIconSourceName(GameList::DEFAULT_ICON_SOURCE)))
                    .value_or(GameList::DEFAULT_ICON_SOURCE);
}

void GameListModel::reloadSettings()
{
  setCoverScale(
    Core::GetBaseFloatSettingValue(GameList::UI_SECTION_NAME, "GameListCoverArtScale", DEFAULT_COVER_SCALE));
  setIconSize(Core::GetBaseIntSettingValue(GameList::UI_SECTION_NAME, "GameListIconSize", GAME_ICON_DEFAULT_SIZE));
  setShowLocalizedTitles(Core::GetBaseBoolSettingValue(
    GameList::UI_SECTION_NAME, GameList::SETTING_KEY_LOCALIZED_TITLES, GameList::DEFAULT_LOCALIZED_TITLES));
  setShowCoverTitles(Core::GetBaseBoolSettingValue(GameList::UI_SECTION_NAME, GameList::SETTING_KEY_COVER_TITLES,
                                                   GameList::DEFAULT_COVER_TITLES));
  setIconSource(GameList::ParseIconSourceName(
                  Core::GetBaseTinyStringSettingValue(GameList::UI_SECTION_NAME, GameList::SETTING_KEY_ICON_SOURCE,
                                                      GameList::GetIconSourceName(GameList::DEFAULT_ICON_SOURCE)))
                  .value_or(GameList::DEFAULT_ICON_SOURCE));
}

bool GameListModel::getShowLocalizedTitles() const
{
  return m_show_localized_titles;
}

void GameListModel::setShowLocalizedTitles(bool enabled)
{
  m_show_localized_titles = enabled;
  invalidateColumn(Column_Title);
}

bool GameListModel::getShowCoverTitles() const
{
  return m_show_titles_for_covers;
}

void GameListModel::setShowCoverTitles(bool enabled)
{
  m_show_titles_for_covers = enabled;
  emit dataChanged(index(0, Column_Cover), index(rowCount() - 1, Column_Cover), {Qt::DisplayRole});
}

int GameListModel::getRowHeight() const
{
  return getIconSizeWithPadding();
}

int GameListModel::getIconSize() const
{
  return m_icon_size;
}

int GameListModel::getIconSizeWithPadding() const
{
  return m_icon_size + GAME_ICON_PADDING;
}

void GameListModel::setIconSize(int size)
{
  if (m_icon_size == size)
    return;

  m_icon_size = size;

  emit iconSizeChanged(m_icon_size);

  // Might look odd, but this is needed to force the section sizes to invalidate
  // after we change them in the list view in the iconSizeChanged() handler.
  emit headerDataChanged(Qt::Vertical, 0, rowCount() - 1);

  loadSizeDependentPixmaps();
  invalidateColumn(Column_Icon);
}

float GameListModel::getCoverScale() const
{
  return m_cover_scale;
}

void GameListModel::setCoverScale(float scale)
{
  if (m_cover_scale == scale)
    return;

  m_cover_scale = scale;

  // Invalidate all pending loads. This stops the case where the user changes the scale,
  // then quickly changes back before the loads finish, resulting in the image never loading.
  m_cover_pixmap_cache.Apply(
    [](const std::string&, CoverPixmapCacheEntry& entry) { entry.scale = entry.is_loading ? 0.0f : entry.scale; });

  loadCoverScaleDependentPixmaps();
  emit coverScaleChanged(m_cover_scale);
  emit dataChanged(index(0, Column_Cover), index(rowCount() - 1, Column_Cover),
                   {Qt::DecorationRole, Qt::FontRole, Qt::SizeHintRole});
}

void GameListModel::loadCoverScaleDependentPixmaps()
{
  QImage loading_image;
  if (loading_image.load(QtHost::GetResourceQPath("images/placeholder.png", true)))
  {
    loading_image.setDevicePixelRatio(m_device_pixel_ratio);
    resizeImage(&loading_image, getDeviceScaledCoverArtSize());
  }
  else
  {
    loading_image = QImage(getDeviceScaledCoverArtSize(), QImage::Format_RGB32);
    loading_image.setDevicePixelRatio(m_device_pixel_ratio);
    loading_image.fill(QColor(0, 0, 0, 0));
  }
  m_loading_pixmap = QPixmap::fromImage(loading_image);

  // Badges of generated artwork are drawn in white. QIcon can't be used on the worker threads that generate it.
  using namespace GameList::GeneratedArtwork;
  const int badge_size = std::max(static_cast<int>(std::ceil(static_cast<qreal>(getCoverArtSize().width()) *
                                                             BADGE_RADIUS * BADGE_ICON_SIZE * m_device_pixel_ratio)),
                                  1);
  for (u32 i = 0; i < static_cast<u32>(GameList::EntryType::MaxCount); i++)
  {
    QImage& badge = m_cover_badge_images[i];
    if (static_cast<GameList::EntryType>(i) == GameList::EntryType::Disc)
    {
      badge = QImage();
      continue;
    }

    badge = QtUtils::GetIconForEntryType(static_cast<GameList::EntryType>(i))
              .pixmap(QSize(badge_size, badge_size), 1.0)
              .toImage()
              .convertToFormat(QImage::Format_ARGB32_Premultiplied);
    QPainter painter(&badge);
    painter.setCompositionMode(QPainter::CompositionMode_SourceIn);
    painter.fillRect(badge.rect(), Qt::white);
  }
}

void GameListModel::updateCacheSize(int num_rows, int num_columns, QSortFilterProxyModel* const sort_model,
                                    int top_left_row)
{
  // Add additional buffer zone to the rows, since Qt will grab them early when scrolling.
  const int num_items = (num_rows + MIN_COVER_CACHE_ROW_BUFFER) * num_columns;

  // This is a bit conversative, since it doesn't consider padding, but better to be over than under.
  const int cache_size = std::max(num_items, MIN_COVER_CACHE_SIZE);
  if (static_cast<u32>(cache_size) < m_cover_pixmap_cache.GetSize())
  {
    // If we're removing items, make sure we try to keep those currently in view in the cache.
    // Otherwise we'll have flicker of the loading pixmap as they get evicted and reloaded.
    const auto lock = GameList::GetLock();
    for (int row = 0; row < cache_size; row++)
    {
      const QModelIndex real_index = sort_model->mapToSource(sort_model->index(top_left_row + row, Column_Cover));
      if (!real_index.isValid())
        continue;

      const GameList::Entry* ge = GameList::GetEntryByIndex(static_cast<u32>(real_index.row()));
      if (ge)
        m_cover_pixmap_cache.Lookup(ge->path);
    }
  }

  m_cover_pixmap_cache.SetMaxCapacity(static_cast<u32>(cache_size));
}

qreal GameListModel::getDevicePixelRatio() const
{
  return m_device_pixel_ratio;
}

void GameListModel::setDevicePixelRatio(qreal dpr)
{
  if (m_device_pixel_ratio == dpr)
    return;

  m_device_pixel_ratio = dpr;
  m_loading_pixmap.setDevicePixelRatio(dpr);
  m_flag_pixmap_cache.clear();
  loadCommonImages();
  loadCoverScaleDependentPixmaps();
  invalidateColumn(Column_Icon);
  invalidateColumn(Column_Cover);
}

void GameListModel::reloadThemeSpecificImages()
{
  loadSizeDependentPixmaps();
  refresh();
}

void GameListModel::loadOrGenerateCover(const GameList::Entry* ge)
{
  Host::QueueAsyncTask([path = ge->path, serial = ge->serial, save_title = std::string(ge->GetSaveTitle()),
                        display_title = std::string(ge->GetDisplayTitle(m_show_localized_titles)),
                        badge = m_cover_badge_images[static_cast<u32>(ge->type)], list = QPointer(this),
                        size = getDeviceScaledCoverArtSize(), scale = m_cover_scale, dpr = m_device_pixel_ratio,
                        is_custom_title = ge->has_custom_title]() mutable {
    QImage image;

    const std::string cover_path = GameList::GetCoverImagePath(path, serial, save_title, is_custom_title);
    if (!cover_path.empty())
    {
      image.load(QString::fromStdString(cover_path));
      if (!image.isNull())
      {
        image.setDevicePixelRatio(dpr);
        resizeImage(&image, size);
      }
    }

    // generate cover if one doesn't exist
    if (image.isNull())
    {
      image = QImage(size, QImage::Format_ARGB32_Premultiplied);
      image.setDevicePixelRatio(dpr);
      drawGeneratedArtwork(&image, display_title, badge, false);
    }

    Host::RunOnUIThread([path = std::move(path), image = std::move(image), list = std::move(list), scale]() {
      // old request before cover scale change?
      CoverPixmapCacheEntry* pmp;
      if (!list || list->m_cover_scale != scale || !(pmp = list->m_cover_pixmap_cache.Lookup(path)))
        return;

      pmp->pixmap = QPixmap::fromImage(image);
      pmp->scale = scale;
      pmp->is_loading = false;

      list->invalidateColumnForPath(path, Column_Cover, false);
    });
  });
}

void GameListModel::loadOrGenerateIcon(const GameList::Entry* ge)
{
  Host::QueueAsyncTask([list = QPointer(this), path = ge->path, icon_source = m_icon_source, icon_size = m_icon_size,
                        badge = m_cover_badge_images[static_cast<u32>(ge->type)], dpr = m_device_pixel_ratio,
                        localized_titles = m_show_localized_titles]() mutable {
    static constexpr auto insert_image = [](QImage&& image, std::string&& path, std::string&& serial,
                                            const QPointer<GameListModel>& list, int icon_size,
                                            GameList::IconSource icon_source) {
      Host::RunOnUIThread([path = std::move(path), serial = std::move(serial), image = std::move(image), list,
                           icon_size, icon_source]() mutable {
        // old request before mode or icon size change?
        const bool keyed_by_path = (icon_source == GameList::IconSource::Cover || serial.empty());
        std::string& key = keyed_by_path ? path : serial;
        if (!list || list->m_icon_source != icon_source || list->m_icon_size != icon_size ||
            !list->m_icon_pixmap_cache.Lookup(key))
        {
          return;
        }

        // ughhhhh
        if (keyed_by_path)
        {
          list->invalidateColumnForPath(path, Column_Icon, false);
        }
        else
        {
          list->invalidateRowsMatchingFunc([&serial](const GameList::Entry* ge) { return ge->serial == serial; },
                                           Column_Icon, false);
        }

        list->m_icon_pixmap_cache.Insert(std::move(key), QPixmap::fromImage(image));
      });
    };
    static constexpr auto finish_load = [](const std::span<const u8> data, std::string&& path, std::string&& serial,
                                           const QPointer<GameListModel>& list, int icon_size,
                                           GameList::IconSource icon_source, bool is_memory_card_icon, qreal dpr,
                                           const TinyString& extension) {
      QImage image;
      if (!image.loadFromData(data.data(), static_cast<int>(data.size()), extension.c_str()))
        return;

      image.setDevicePixelRatio(dpr);
      if (is_memory_card_icon)
      {
        resizeGameIcon(image, icon_size);
      }
      else
      {
        const int device_size = static_cast<int>(static_cast<qreal>(icon_size) * dpr);
        resizeImage(&image, QSize(device_size, device_size));
      }

      insert_image(std::move(image), std::move(path), std::move(serial), list, icon_size, icon_source);
    };

    std::string serial;
    std::string cover_path;
    std::string title;
    {
      // need the lock because of memory card extraction
      const auto lock = GameList::GetLock();
      const GameList::Entry* ge = GameList::GetEntryForPath(path);
      if (!ge)
        return;

      // Games without an icon get generated artwork instead.
      cover_path = GameList::GetGameIconPath(ge, icon_source);
      if (cover_path.empty())
        title = ge->GetDisplayTitle(localized_titles);

      serial = ge->serial;
    }

    if (cover_path.empty())
    {
      const int device_size = static_cast<int>(static_cast<qreal>(icon_size) * dpr);
      QImage image(device_size, device_size, QImage::Format_ARGB32_Premultiplied);
      image.setDevicePixelRatio(dpr);
      drawGeneratedArtwork(&image, title, badge, true);
      insert_image(std::move(image), std::move(path), std::move(serial), list, icon_size, icon_source);
      return;
    }

    if (HTTPCache::IsHTTPURL(cover_path))
    {
      // if it's in the cache, we can load it immediately
      HTTPCache::LookupResult result = HTTPCache::Lookup(cover_path, nullptr);
      const TinyString extension(Path::GetExtension(HTTPCache::GetURLFilename(cover_path)));
      if (result.status() == HTTPCache::LookupStatus::Miss)
      {
        // gotta defer, but can still hit due to a race
        result = HTTPCache::LookupOrFetch(
          cover_path, nullptr,
          [path, serial, list, icon_size, icon_source, dpr, extension](std::span<const u8> data) mutable {
            if (data.empty())
              return;

            finish_load(data, std::move(path), std::move(serial), list, icon_size, icon_source, false, dpr, extension);
          });
      }

      if (result.status() == HTTPCache::LookupStatus::Hit)
        finish_load(result.value(), std::move(path), std::move(serial), list, icon_size, icon_source, false, dpr,
                    extension);
    }
    else
    {
      // load immediately, local files other than covers are memory card icons
      std::optional<DynamicHeapArray<u8>> data = FileSystem::ReadBinaryFile(cover_path.c_str());
      if (data.has_value())
      {
        finish_load(data->cspan(), std::move(path), std::move(serial), list, icon_size, icon_source,
                    icon_source != GameList::IconSource::Cover, dpr, TinyString(Path::GetExtension(cover_path)));
      }
    }
  });
}

void GameListModel::rowsChanged(const QList<int>& rows)
{
  QList<int> roles_changed{Qt::DisplayRole, Qt::ToolTipRole};
  if (m_icon_source != GameList::IconSource::None)
    roles_changed.append(Qt::DecorationRole);

  // try to collapse multiples
  size_t start = 0;
  size_t idx = 0;
  const size_t size = rows.size();
  for (; idx < size;)
  {
    if ((idx + 1) < size && rows[idx + 1] == (rows[idx] + 1))
    {
      idx++;
    }
    else
    {
      emit dataChanged(index(rows[start], 0), index(rows[idx], Column_Count - 1), roles_changed);
      start = ++idx;
    }
  }
}

QList<int> GameListModel::getRolesToInvalidate(int column)
{
  QList<int> ret;

  if (column == Column_Icon || column == Column_Cover || column == Column_Region)
    ret = {Qt::DecorationRole};
  else
    ret = {Qt::DisplayRole, Qt::ToolTipRole};

  return ret;
}

void GameListModel::invalidateColumn(int column, bool invalidate_cache /* = true */)
{
  if (invalidate_cache)
  {
    if (column == Column_Icon)
    {
      m_icon_pixmap_cache.Clear();
    }
    else if (column == Column_Cover)
    {
      m_cover_pixmap_cache.Clear();
      if (QtHost::IsFullscreenUIStarted())
        Host::RunOnCoreThread([]() { FullscreenUI::InvalidateCoverCache(); });

      // icons are covers too in this mode
      if (m_icon_source == GameList::IconSource::Cover)
        invalidateColumn(Column_Icon, invalidate_cache);
    }
    else if (column == Column_Title)
    {
      // if we're changing the title, the generated cover and icon could change
      invalidateColumn(Column_Cover, invalidate_cache);
      if (m_icon_source != GameList::IconSource::Cover)
        invalidateColumn(Column_Icon, invalidate_cache);
    }
  }

  emit dataChanged(index(0, column), index(rowCount() - 1, column), getRolesToInvalidate(column));
}

template<class F>
ALWAYS_INLINE_RELEASE void GameListModel::invalidateRowsMatchingFunc(F&& pred, int column, bool only_first)
{
  const auto remove_entry = [this, &column](const GameList::Entry* ge, int row) {
    const QModelIndex mi(index(row, column));
    emit dataChanged(mi, mi, getRolesToInvalidate(column));
  };

  if (hasTakenGameList())
  {
    for (u32 i = 0; i < static_cast<u32>(m_taken_entries->size()); i++)
    {
      if (pred(&m_taken_entries.value()[i]))
      {
        remove_entry(&m_taken_entries.value()[i], static_cast<int>(i));
        if (only_first)
          return;
      }
    }
  }
  else
  {
    // This isn't ideal, but not sure how else we can get the row, when it might change while scanning...
    auto lock = GameList::GetLock();
    const size_t count = GameList::GetEntryCount();
    for (size_t i = 0; i < count; i++)
    {
      const GameList::Entry* const entry = GameList::GetEntryByIndex(static_cast<u32>(i));
      if (pred(entry))
      {
        remove_entry(entry, static_cast<int>(i));
        if (only_first)
          return;
      }
    }
  }
}

void GameListModel::invalidateColumnForPath(const std::string& path, int column, bool invalidate_cache /* = true */)
{
  // if we're changing the title, the cover could change
  if (column == Column_Title)
  {
    invalidateColumnForPath(path, Column_Cover, invalidate_cache);

    // and so could the generated icon, which is shared by serial unless icons are covers
    if (m_icon_source != GameList::IconSource::Cover)
      invalidateColumn(Column_Icon, invalidate_cache);
  }

  if (invalidate_cache)
  {
    if (column == Column_Icon)
    {
      m_icon_pixmap_cache.Remove(path);
    }
    else if (column == Column_Cover)
    {
      m_cover_pixmap_cache.Remove(path);
      if (QtHost::IsFullscreenUIStarted())
        Host::RunOnCoreThread([path]() mutable { FullscreenUI::InvalidateCoverCache(std::move(path)); });

      // icons are covers too in this mode
      if (m_icon_source == GameList::IconSource::Cover)
        invalidateColumnForPath(path, Column_Icon, invalidate_cache);
    }
  }

  invalidateRowsMatchingFunc([path](const GameList::Entry* ge) { return ge->path == path; }, column, true);
}

const QPixmap& GameListModel::getCoverForEntry(const GameList::Entry* ge) const
{
  CoverPixmapCacheEntry* pm = m_cover_pixmap_cache.Lookup(ge->path);
  if (pm && pm->scale == m_cover_scale)
    return pm->pixmap;

  // We insert the placeholder into the cache, so that we don't repeatedly queue loading jobs for this game.
  const_cast<GameListModel*>(this)->loadOrGenerateCover(ge);
  if (pm)
  {
    // Use a fast resize so we don't block the main thread, it'll get fixed up soon.
    // But don't try to resize loading pixmaps.
    if (pm->is_loading)
      pm->pixmap = m_loading_pixmap;
    else
      fastResizePixmap(pm->pixmap, getDeviceScaledCoverArtSize());

    pm->scale = m_cover_scale;
  }
  else
  {
    pm = m_cover_pixmap_cache.Insert(ge->path, CoverPixmapCacheEntry{m_loading_pixmap, m_cover_scale, true});
  }

  return pm->pixmap;
}

const QIcon& GameListModel::getFavoriteIcon() const
{
  return m_favorite_icon;
}

const QPixmap* GameListModel::lookupIconPixmapForEntry(const GameList::Entry* ge) const
{
  if (m_icon_source == GameList::IconSource::None)
    return nullptr;

  // Covers are per-path, not per-serial, as are the generated icons of entries without a serial.
  const std::string& key = (m_icon_source == GameList::IconSource::Cover || ge->serial.empty()) ? ge->path : ge->serial;
  if (const QPixmap* item = m_icon_pixmap_cache.Lookup(key))
    return item->isNull() ? nullptr : item;

  // Insert an empty pixmap so we don't repeatedly queue loading jobs for this game.
  m_icon_pixmap_cache.Insert(key, {});
  const_cast<GameListModel*>(this)->loadOrGenerateIcon(ge);
  return nullptr;
}

const QPixmap& GameListModel::getIconPixmapForEntry(const GameList::Entry* ge) const
{
  if (const QPixmap* pm = lookupIconPixmapForEntry(ge))
    return *pm;

  // If we don't have a pixmap, we return the type pixmap.
  return m_type_pixmaps[static_cast<u32>(ge->type)];
}

const QPixmap& GameListModel::getFlagPixmapForEntry(const GameList::Entry* ge) const
{
  const std::string_view name = ge->GetLanguageIcon();
  auto it = m_flag_pixmap_cache.find(name);
  if (it != m_flag_pixmap_cache.end())
    return it->second;

  const QIcon icon(QtHost::GetResourceQPath(ge->GetLanguageIconName(), true));
  it = m_flag_pixmap_cache.emplace(name, icon.pixmap(FLAG_PIXMAP_SIZE, m_device_pixel_ratio)).first;
  return it->second;
}

GameList::IconSource GameListModel::getIconSource() const
{
  return m_icon_source;
}

void GameListModel::setIconSource(GameList::IconSource source)
{
  if (m_icon_source == source)
    return;

  m_icon_source = source;
  invalidateColumn(Column_Icon);
}

bool GameListModel::hasMemoryCardIcons() const
{
  return (m_icon_source == GameList::IconSource::Automatic || m_icon_source == GameList::IconSource::MemoryCard ||
          m_icon_source == GameList::IconSource::Achievements);
}

QIcon GameListModel::getIconForGame(const QString& path)
{
  if (m_icon_source == GameList::IconSource::None || path.isEmpty())
    return {};

  const auto lock = GameList::GetLock();
  const GameList::Entry* entry = GameList::GetEntryForPath(path.toStdString());
  if (!entry)
    return {};

  // Only use the cache if we're not using larger icons. Otherwise they'll get double scaled.
  // Provides a small performance boost when using default size icons.
  if (m_icon_size == GAME_ICON_DEFAULT_SIZE)
  {
    if (const QPixmap* pm = m_icon_pixmap_cache.Lookup(entry->serial))
    {
      // If we already have the icon cached, return it.
      return QIcon(*pm);
    }
  }

  // If it's not a HTTP URL, this is straightforward.
  const std::string icon_path = GameList::GetGameIconPath(entry, m_icon_source);
  if (icon_path.empty())
    return {};

  if (HTTPCache::IsHTTPURL(icon_path))
  {
    // Can't really download here since it's not asynchronous. But we can still check the cache.
    const HTTPCache::LookupResult result = HTTPCache::Lookup(icon_path, nullptr);
    if (!result.has_value())
      return {};

    QPixmap pm;
    const TinyString extension(Path::GetExtension(HTTPCache::GetURLFilename(icon_path)));
    if (pm.loadFromData(result->data(), static_cast<int>(result->size()), extension.c_str()))
      return QIcon(pm);
    else
      return {};
  }
  else
  {
    return QIcon(QString::fromStdString(icon_path));
  }
}

QSize GameListModel::getCoverArtSize() const
{
  const int size = std::max(static_cast<int>(static_cast<float>(COVER_ART_SIZE) * m_cover_scale), 1);
  return QSize(size, size);
}

QSize GameListModel::getCoverArtItemSize() const
{
  const int width = std::max(static_cast<int>(static_cast<float>(COVER_ART_SIZE) * m_cover_scale), 1);
  int height = width;

  if (m_show_titles_for_covers)
  {
    // Add some spacing underneath the cover for the caption.
    const QFontMetrics fm(getCoverCaptionFont());
    height += 4 + fm.height();
  }

  return QSize(width, height);
}

QSize GameListModel::getDeviceScaledCoverArtSize() const
{
  const int width = std::max(static_cast<int>(static_cast<float>(COVER_ART_SIZE) * m_cover_scale), 1);
  return QSize(static_cast<int>(static_cast<float>(width) * m_device_pixel_ratio),
               static_cast<int>(static_cast<float>(width) * m_device_pixel_ratio));
}

int GameListModel::getCoverArtSpacing() const
{
  return std::max(static_cast<int>(static_cast<float>(COVER_ART_SPACING) * m_cover_scale), 1);
}

QFont GameListModel::getCoverCaptionFont() const
{
  QFont font;
  font.setPixelSize(std::max(static_cast<int>(30.0f * m_cover_scale), 1));
  font.setFamilies(QtHost::GetRobotoFontFamilies());
  return font;
}

int GameListModel::rowCount(const QModelIndex& parent) const
{
  if (parent.isValid()) [[unlikely]]
    return 0;

  if (m_taken_entries.has_value())
    return static_cast<int>(m_taken_entries->size());

  const auto lock = GameList::GetLock();
  return static_cast<int>(GameList::GetEntryCount());
}

int GameListModel::columnCount(const QModelIndex& parent) const
{
  if (parent.isValid())
    return 0;

  return Column_Count;
}

std::pair<std::unique_lock<std::recursive_mutex>, const GameList::Entry*>
GameListModel::getEntryForIndex(const QModelIndex& index) const
{
  std::pair<std::unique_lock<std::recursive_mutex>, const GameList::Entry*> ret;

  if (index.isValid()) [[likely]]
  {
    const int row = index.row();
    DebugAssert(row >= 0);

    if (m_taken_entries.has_value()) [[unlikely]]
    {
      ret.second = (static_cast<u32>(row) < m_taken_entries->size()) ? &m_taken_entries.value()[row] : nullptr;
    }
    else
    {
      ret.first = GameList::GetLock();
      ret.second = GameList::GetEntryByIndex(static_cast<u32>(row));
    }
  }
  else
  {
    ret.second = nullptr;
  }

  return ret;
}

QVariant GameListModel::data(const QModelIndex& index, int role) const
{
  const auto& [lock, ge] = getEntryForIndex(index);
  if (!ge) [[unlikely]]
    return {};

  switch (role)
  {
    case Qt::DisplayRole:
    {
      switch (index.column())
      {
        case Column_Serial:
          return QtUtils::StringViewToQString(ge->serial);

        case Column_Title:
          return QtUtils::StringViewToQString(ge->GetDisplayTitle(m_show_localized_titles));

        case Column_FileTitle:
          return QtUtils::StringViewToQString(Path::GetFileTitle(ge->path));

        case Column_Developer:
          return ge->dbentry ? QtUtils::StringViewToQString(ge->dbentry->developer) : QString();

        case Column_Publisher:
          return ge->dbentry ? QtUtils::StringViewToQString(ge->dbentry->publisher) : QString();

        case Column_Genre:
          return ge->dbentry ? QtUtils::StringViewToQString(ge->dbentry->genre) : QString();

        case Column_Year:
        {
          if (!ge->dbentry || ge->dbentry->release_date == 0)
            return {};

          return QString::number(
            QDateTime::fromSecsSinceEpoch(static_cast<qint64>(ge->dbentry->release_date), QTimeZone::utc())
              .date()
              .year());
        }

        case Column_Players:
        {
          if (!ge->dbentry || ge->dbentry->min_players == 0)
            return {};
          else if (ge->dbentry->min_players == ge->dbentry->max_players)
            return QStringLiteral("%1").arg(ge->dbentry->min_players);
          else
            return QStringLiteral("%1-%2").arg(ge->dbentry->min_players).arg(ge->dbentry->max_players);
        }

        case Column_FileSize:
          return sizeToString(ge->file_size);

        case Column_DataSize:
          return sizeToString(ge->uncompressed_size);

        case Column_Achievements:
          return {};

        case Column_TimePlayed:
        {
          if (ge->total_played_time == 0)
            return {};
          else
            return QtUtils::StringViewToQString(Host::FormatTimespan(ge->total_played_time, true));
        }

        case Column_LastPlayed:
          return QtUtils::StringViewToQString(Host::FormatRelativeDate(ge->last_played_time, false, true));

        default:
          return {};
      }
    }

    case Qt::TextAlignmentRole:
    {
      switch (index.column())
      {
        case Column_FileSize:
        case Column_DataSize:
          return (Qt::AlignRight | Qt::AlignVCenter).toInt();

        case Column_Serial:
        case Column_Year:
        case Column_Players:
          return (Qt::AlignCenter | Qt::AlignVCenter).toInt();

        default:
          return {};
      }
    }

    case Qt::InitialSortOrderRole:
    {
      const int column = index.column();
      if (column == Column_TimePlayed || column == Column_LastPlayed)
        return Qt::DescendingOrder;
      else
        return Qt::AscendingOrder;
    }

    case Qt::SizeHintRole:
    {
      switch (index.column())
      {
        case Column_Icon:
        {
          const int sz = getIconSizeWithPadding();
          return QSize(sz, sz);
        }

        case Column_Cover:
          return getCoverArtItemSize();

        default:
          return {};
      }
    }

    case Qt::DecorationRole:
    {
      switch (index.column())
      {
        case Column_Icon:
          return getIconPixmapForEntry(ge);

        case Column_Region:
          return getFlagPixmapForEntry(ge);

        case Column_Compatibility:
          return m_compatibility_pixmaps[static_cast<u32>(ge->dbentry ? ge->dbentry->compatibility :
                                                                        GameDatabase::CompatibilityRating::Unknown)];

        default:
          return {};
      }
    }

    case Qt::ToolTipRole:
    {
      switch (index.column())
      {
        case Column_Serial:
          return QtUtils::StringViewToQString(ge->serial);

        case Column_Title:
        {
          if (!ge->has_custom_title && ge->dbentry && !ge->dbentry->localized_title.empty())
            return QString::fromStdString(fmt::format("{}\n{}", ge->dbentry->localized_title, ge->dbentry->title));
          else
            return QtUtils::StringViewToQString(ge->GetDisplayTitle(m_show_localized_titles));
        }

        case Column_FileTitle:
          return QtUtils::StringViewToQString(Path::GetFileTitle(ge->path));

        case Column_Developer:
          return ge->dbentry ? QtUtils::StringViewToQString(ge->dbentry->developer) : QString();

        case Column_Publisher:
          return ge->dbentry ? QtUtils::StringViewToQString(ge->dbentry->publisher) : QString();

        case Column_Genre:
          return ge->dbentry ? QtUtils::StringViewToQString(ge->dbentry->genre) : QString();

        case Column_TimePlayed:
        {
          if (ge->total_played_time == 0)
            return {};
          else
            return QtUtils::StringViewToQString(Host::FormatTimespan(ge->total_played_time, false));
        }

        case Column_LastPlayed:
        {
          if (ge->last_played_time == 0)
            return {};
          else
            return QtUtils::StringViewToQString(Host::FormatDateTime(static_cast<s64>(ge->last_played_time), true));
        }

        case Column_Achievements:
        {
          if (ge->num_achievements == 0)
            return tr("No Achievements");

          QString tooltip = tr("%1/%2 achievements unlocked").arg(ge->unlocked_achievements).arg(ge->num_achievements);
          if (ge->unlocked_achievements_hc > 0)
          {
            tooltip = QStringLiteral("%1\n%2").arg(tooltip).arg(
              tr("%1 unlocked in hardcore mode").arg(ge->unlocked_achievements_hc));
          }

          return tooltip;
        }

        default:
          return {};
      }
    }

    case FavoriteOverlayRole:
    {
      if (index.column() != Column_Icon || !ge->IsFavorite())
        return {};

      return m_favorite_icon;
    }
  }

  return {};
}

QVariant GameListModel::headerData(int section, Qt::Orientation orientation, int role) const
{
  if (orientation == Qt::Horizontal && role == Qt::DisplayRole && section >= 0 && section <= Column_LastVisible)
  {
    // need to special case type, it's shown as the icon
    const GameList::Column column = static_cast<GameList::Column>(section);
    return (column == GameList::Column::Type) ? tr("Icon") : QString::fromUtf8(GameList::GetColumnDisplayName(column));
  }

  return {};
}

const GameList::Entry* GameListModel::getTakenGameListEntry(u32 index) const
{
  return (m_taken_entries.has_value() && index < m_taken_entries->size()) ? &m_taken_entries.value()[index] : nullptr;
}

bool GameListModel::hasTakenGameList() const
{
  return m_taken_entries.has_value();
}

void GameListModel::takeGameList()
{
  const auto lock = GameList::GetLock();
  m_taken_entries = GameList::TakeEntryList();

  // If it's empty (e.g. first boot), don't use it.
  if (m_taken_entries->empty())
    m_taken_entries.reset();
}

void GameListModel::refresh()
{
  beginResetModel();

  m_taken_entries.reset();

  // Invalidate memcard LRU cache, forcing a re-query of the memcard timestamps.
  m_icon_pixmap_cache.Clear();

  endResetModel();
}

bool GameListModel::lessThan(const QModelIndex& left_index, const QModelIndex& right_index, int column,
                             bool favorites_first, Qt::SortOrder order) const
{
  if (!left_index.isValid() || !right_index.isValid())
    return false;

  const auto compare = [column, favorites_first, order](const GameList::Entry* left, const GameList::Entry* right) {
    // The view sorts in descending order by swapping the arguments. Swap them back and let the comparison reverse the
    // order instead, so that favorites stay at the top.
    if (order == Qt::DescendingOrder)
      return GameList::CompareEntryLessThan(right, left, static_cast<GameList::Column>(column), favorites_first, true);

    return GameList::CompareEntryLessThan(left, right, static_cast<GameList::Column>(column), favorites_first, false);
  };

  const size_t left_row = static_cast<u32>(left_index.row());
  const size_t right_row = static_cast<u32>(right_index.row());

  if (m_taken_entries.has_value()) [[unlikely]]
  {
    const GameList::Entry* left = (left_row < m_taken_entries->size()) ? &m_taken_entries.value()[left_row] : nullptr;
    const GameList::Entry* right =
      (right_row < m_taken_entries->size()) ? &m_taken_entries.value()[right_row] : nullptr;
    if (!left || !right)
      return false;

    return compare(left, right);
  }
  else
  {
    const auto lock = GameList::GetLock();
    const GameList::Entry* left = GameList::GetEntryByIndex(left_row);
    const GameList::Entry* right = GameList::GetEntryByIndex(right_row);
    if (!left || !right)
      return false;

    return compare(left, right);
  }
}

void GameListModel::loadSizeDependentPixmaps()
{
  const QSize icon_size = QSize(m_icon_size, m_icon_size);
  for (u32 i = 0; i < static_cast<u32>(GameList::EntryType::MaxCount); i++)
  {
    m_type_pixmaps[i] =
      QtUtils::GetIconForEntryType(static_cast<GameList::EntryType>(i)).pixmap(icon_size, m_device_pixel_ratio);
  }
}

void GameListModel::loadCommonImages()
{
  loadSizeDependentPixmaps();

  for (u32 i = 0; i < static_cast<u32>(GameDatabase::CompatibilityRating::Count); i++)
  {
    m_compatibility_pixmaps[i] = QtUtils::GetIconForCompatibility(static_cast<GameDatabase::CompatibilityRating>(i))
                                   .pixmap(COMPATIBILITY_PIXMAP_SIZE, m_device_pixel_ratio);
  }
}

class GameListSortModel final : public QSortFilterProxyModel
{
public:
  explicit GameListSortModel(GameListModel* parent) : QSortFilterProxyModel(parent), m_model(parent)
  {
    reloadSettings();
  }

  bool isMergingDiscSets() const { return m_merge_disc_sets; }

  bool isShowingFavoritesFirst() const { return m_favorites_first; }

  void reloadSettings()
  {
    setMergeDiscSets(Core::GetBaseBoolSettingValue(GameList::UI_SECTION_NAME, GameList::SETTING_KEY_MERGE_DISC_SETS,
                                                   GameList::DEFAULT_MERGE_DISC_SETS));
    setShowFavoritesFirst(Core::GetBaseBoolSettingValue(
      GameList::UI_SECTION_NAME, GameList::SETTING_KEY_FAVORITES_FIRST, GameList::DEFAULT_FAVORITES_FIRST));
  }

  void setShowFavoritesFirst(bool enabled)
  {
    if (m_favorites_first == enabled)
      return;

    m_favorites_first = enabled;
    invalidate();
  }

  void setMergeDiscSets(bool enabled)
  {
    beginFilterChange();
    m_merge_disc_sets = enabled;
    endFilterChange(Direction::Rows);
  }

  void setFilterType(GameList::EntryType type)
  {
    beginFilterChange();
    m_filter_type = type;
    endFilterChange(Direction::Rows);
  }

  void setFilterRegion(DiscRegion region)
  {
    beginFilterChange();
    m_filter_region = region;
    endFilterChange(Direction::Rows);
  }

  void setFilterCategory(u32 category)
  {
    beginFilterChange();
    m_filter_category = category;
    endFilterChange(Direction::Rows);
  }

  void setFilterName(std::string name)
  {
    beginFilterChange();
    m_filter_name = std::move(name);
    std::transform(m_filter_name.begin(), m_filter_name.end(), m_filter_name.begin(), StringUtil::ToLower);
    endFilterChange(Direction::Rows);
  }

  bool filterAcceptsRow(int source_row, const QModelIndex& source_parent) const override
  {
    const auto lock = GameList::GetLock();
    const GameList::Entry* entry = m_model->hasTakenGameList() ?
                                     m_model->getTakenGameListEntry(static_cast<u32>(source_row)) :
                                     GameList::GetEntryByIndex(static_cast<u32>(source_row));
    if (!entry)
      return false;

    if (m_merge_disc_sets)
    {
      if (entry->disc_set_member)
        return false;
    }
    else
    {
      if (entry->IsDiscSet())
        return false;
    }

    if (m_filter_type != GameList::EntryType::MaxCount && entry->type != m_filter_type)
      return false;

    if (m_filter_region != DiscRegion::Count && entry->region != m_filter_region)
      return false;

    if (m_filter_category != GameList::MAX_CATEGORIES && !entry->IsInCategory(m_filter_category))
      return false;

    if (!m_filter_name.empty())
    {
      if (!((!entry->IsDiscSet() && StringUtil::ContainsNoCase(entry->path, m_filter_name)) ||
            StringUtil::ContainsNoCase(entry->serial, m_filter_name) ||
            StringUtil::ContainsNoCase(entry->GetDisplayTitle(true), m_filter_name) ||
            StringUtil::ContainsNoCase(entry->GetDisplayTitle(false), m_filter_name)))
      {
        return false;
      }
    }

    return QSortFilterProxyModel::filterAcceptsRow(source_row, source_parent);
  }

  bool lessThan(const QModelIndex& source_left, const QModelIndex& source_right) const override
  {
    return m_model->lessThan(source_left, source_right, source_left.column(), m_favorites_first, sortOrder());
  }

private:
  GameListModel* m_model;
  GameList::EntryType m_filter_type = GameList::EntryType::MaxCount;
  DiscRegion m_filter_region = DiscRegion::Count;
  u32 m_filter_category = GameList::MAX_CATEGORIES;
  std::string m_filter_name;
  bool m_merge_disc_sets = true;
  bool m_favorites_first = GameList::DEFAULT_FAVORITES_FIRST;
};

namespace {
class GameListCenterIconStyleDelegate final : public QStyledItemDelegate
{
public:
  explicit GameListCenterIconStyleDelegate(QWidget* parent) : QStyledItemDelegate(parent) {}

  void paint(QPainter* painter, const QStyleOptionViewItem& option, const QModelIndex& index) const override
  {
    // https://stackoverflow.com/questions/32216568/how-to-set-icon-center-in-qtableview
    Q_ASSERT(index.isValid());

    const QRect& r = option.rect;
    const QPixmap pix = qvariant_cast<QPixmap>(index.data(Qt::DecorationRole));
    const QSize pix_size = QtUtils::GetDeviceIndependentSize(pix.size(), pix.devicePixelRatio());

    // draw pixmap at center of item
    const QPoint p((r.width() - pix_size.width()) / 2, (r.height() - pix_size.height()) / 2);
    painter->drawPixmap(r.topLeft() + p, pix);
    drawFavoriteIconOverlay(painter, index, QRect(r.topLeft() + p, pix_size));
  }
};

class GameListAchievementsStyleDelegate final : public QStyledItemDelegate
{
public:
  GameListAchievementsStyleDelegate(QWidget* parent, GameListModel* model, GameListSortModel* sort_model)
    : QStyledItemDelegate(parent), m_model(model), m_sort_model(sort_model)
  {
  }

  void paint(QPainter* painter, const QStyleOptionViewItem& option, const QModelIndex& index) const override
  {
    Q_ASSERT(index.isValid());

    u32 num_achievements = 0;
    u32 num_unlocked = 0;
    u32 num_unlocked_hardcore = 0;
    bool mastered = false;

    const auto get_data_from_entry = [&num_achievements, &num_unlocked, &num_unlocked_hardcore,
                                      &mastered](const GameList::Entry* entry) {
      if (!entry)
        return;

      num_achievements = entry->num_achievements;
      num_unlocked = entry->unlocked_achievements;
      num_unlocked_hardcore = entry->unlocked_achievements_hc;
      mastered = entry->AreAchievementsMastered();
    };

    const QModelIndex source_index = m_sort_model->mapToSource(index);
    if (m_model->hasTakenGameList()) [[unlikely]]
    {
      get_data_from_entry(m_model->getTakenGameListEntry(static_cast<u32>(source_index.row())));
    }
    else
    {
      const auto lock = GameList::GetLock();
      get_data_from_entry(GameList::GetEntryByIndex(static_cast<u32>(source_index.row())));
    }

    QRect r = option.rect;

    const QPalette& palette = static_cast<QWidget*>(parent())->palette();
    const bool selected = (option.state & QStyle::State_Selected);
    const QColor& text_color = palette.color(selected ? QPalette::HighlightedText : QPalette::Text);

    painter->save();

    // Left column is a progress ring, or a filled ring with a tick when mastered. The count follows it, and games
    // without achievements have a dashed ring and N/A.
    const QSize icon_size = ACHIEVEMENT_PIXMAP_SIZE;
    const QRect icon_rect(r.topLeft() + QPoint(5, (r.height() - icon_size.height() + 2) / 2), icon_size);
    r.setLeft(r.left() + 12 + icon_size.width());

    constexpr qreal ring_width = 2.5;
    const qreal radius = static_cast<qreal>(icon_size.width() - 2) * 0.5;
    const QPointF center = QRectF(icon_rect).center();
    const QRectF ring_rect(center.x() - radius + ring_width * 0.5, center.y() - radius + ring_width * 0.5,
                           radius * 2.0 - ring_width, radius * 2.0 - ring_width);
    QColor track_color = text_color;
    track_color.setAlpha(60);
    painter->setRenderHint(QPainter::Antialiasing, true);

    if (num_achievements == 0)
    {
      QPen dashed_pen(track_color, 1.5, Qt::CustomDashLine, Qt::FlatCap);
      dashed_pen.setDashPattern({2.0, 1.6});
      painter->setPen(dashed_pen);
      painter->drawEllipse(ring_rect);

      painter->setPen(text_color);
      painter->drawText(r, Qt::AlignVCenter, QStringLiteral("N/A"));
      painter->restore();
      return;
    }

    const QColor hc_color = QColor(44, 151, 250);
    const u32 total_unlocked = std::max(num_unlocked, num_unlocked_hardcore);
    if (mastered)
    {
      // Filled ring with a tick.
      painter->setPen(Qt::NoPen);
      painter->setBrush(QColor(248, 183, 5));
      painter->drawEllipse(center, radius, radius);
      painter->setPen(QPen(QColor(0, 0, 0, 170), 1.8, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
      painter->setBrush(Qt::NoBrush);
      const QPointF tick[] = {center + QPointF(-radius * 0.45, 0.0), center + QPointF(-radius * 0.1, radius * 0.35),
                              center + QPointF(radius * 0.45, -radius * 0.35)};
      painter->drawPolyline(tick, std::size(tick));
    }
    else
    {
      // Hardcore unlocks are the first part of the ring, clockwise from the top.
      const auto draw_arc = [painter, &ring_rect, num_achievements](u32 start, u32 end, const QColor& color) {
        if (end <= start)
          return;
        painter->setPen(QPen(color, ring_width, Qt::SolidLine, Qt::FlatCap));
        painter->drawArc(ring_rect, 90 * 16 - static_cast<int>(start * 360 * 16 / num_achievements),
                         -static_cast<int>((end - start) * 360 * 16 / num_achievements));
      };

      painter->setPen(QPen(track_color, ring_width));
      painter->drawEllipse(ring_rect);
      draw_arc(0, num_unlocked_hardcore, hc_color);
      draw_arc(num_unlocked_hardcore, total_unlocked, QColor(248, 183, 5));
    }

    // The tooltip has the hardcore breakdown, the count is only blue if everything was unlocked in hardcore.
    painter->setPen((total_unlocked > 0 && num_unlocked_hardcore == total_unlocked) ? hc_color : text_color);
    painter->drawText(r, Qt::AlignVCenter, QStringLiteral("%1/%2").arg(total_unlocked).arg(num_achievements));

    painter->restore();
  }

private:
  GameListModel* m_model;
  GameListSortModel* m_sort_model;
};

class GameListAnimatedIconDelegate final : public QStyledItemDelegate
{
public:
  GameListAnimatedIconDelegate(QObject* parent, GameListModel* model) : QStyledItemDelegate(parent), m_model(model)
  {
    connect(&m_animation_timer, &QTimer::timeout, this, &GameListAnimatedIconDelegate::nextAnimationFrame);
  }

  void paint(QPainter* painter, const QStyleOptionViewItem& option, const QModelIndex& index) const override
  {
    const int column = index.column();
    if (column != GameListModel::Column_Icon || m_frame_pixmaps.empty())
    {
      if (QAbstractItemDelegate* const delegate =
            static_cast<GameListListView*>(parent())->itemDelegateForColumn(index.column()))
      {
        delegate->paint(painter, option, index);
      }
      else
      {
        QStyledItemDelegate::paint(painter, option, index);
      }

      return;
    }

    const QRect& r = option.rect;
    const QPixmap pix = m_frame_pixmaps[m_current_frame];
    const QSize pix_size = QtUtils::GetDeviceIndependentSize(pix.size(), pix.devicePixelRatio());

    // draw pixmap at center of item
    const QPoint p((r.width() - pix_size.width()) / 2, (r.height() - pix_size.height()) / 2);
    painter->drawPixmap(r.topLeft() + p, pix);
    drawFavoriteIconOverlay(painter, index, QRect(r.topLeft() + p, pix_size));
  }

  bool setEntry(const GameList::Entry* entry, int source_row)
  {
    DebugAssert(source_row >= 0);

    const std::string icon_path = GameList::GetGameIconPath(entry, m_model->getIconSource());
    if (icon_path.empty() || HTTPCache::IsHTTPURL(icon_path))
    {
      clearEntry();
      return false;
    }

    AnimatedImage image;
    Error error;
    if (!image.LoadFromFile(icon_path.c_str(), &error))
    {
      ERROR_LOG("Failed to load animated icon '{}': {}", Path::GetFileName(icon_path), error.GetDescription());
      clearEntry();
      return false;
    }

    // don't use animated delegate if there's only one frame
    if (image.GetFrames() <= 1)
    {
      clearEntry();
      return false;
    }

    m_frame_pixmaps.clear();
    m_frame_pixmaps.reserve(image.GetFrames());
    for (u32 i = 0; i < image.GetFrames(); i++)
    {
      QPixmap pm = QPixmap::fromImage(QImage(reinterpret_cast<uchar*>(image.GetPixels(i)), image.GetWidth(),
                                             image.GetHeight(), QImage::Format::Format_RGBA8888));
      pm.setDevicePixelRatio(m_model->getDevicePixelRatio());
      resizeGameIcon(pm, m_model->getIconSize());
      m_frame_pixmaps.push_back(std::move(pm));
    }

    m_current_frame = 0;
    m_loops_remaining = GAME_ICON_ANIMATION_LOOPS;
    m_source_row = source_row;

    const AnimatedImage::FrameDelay& delay = image.GetFrameDelay(0);
    m_animation_timer.start(std::max((1000 * delay.numerator) / delay.denominator, 100));
    return true;
  }

  void clearEntry()
  {
    m_source_row = -1;
    m_loops_remaining = 0;
    m_current_frame = 0;
    m_frame_pixmaps.clear();
    m_animation_timer.stop();
  }

  void nextAnimationFrame()
  {
    m_current_frame = (m_current_frame + 1) % static_cast<u32>(m_frame_pixmaps.size());
    if (m_current_frame == 0)
    {
      m_loops_remaining--;
      if (m_loops_remaining == 0)
        m_animation_timer.stop();
    }

    const QModelIndex mi = m_model->index(m_source_row, GameListModel::Column_Icon);
    emit m_model->dataChanged(mi, mi, {Qt::DecorationRole});
  }

  void pauseAnimation()
  {
    if (!m_frame_pixmaps.empty() && m_loops_remaining > 0)
      m_animation_timer.stop();
  }

  void resumeAnimation()
  {
    if (!m_frame_pixmaps.empty() && m_loops_remaining > 0)
      m_animation_timer.start();
  }

private:
  GameListModel* m_model;

  std::vector<QPixmap> m_frame_pixmaps;
  u32 m_current_frame = 0;
  int m_loops_remaining = 0;
  int m_source_row = -1;

  QTimer m_animation_timer;
};

class GameListCoverDelegate : public QStyledItemDelegate
{
public:
  explicit GameListCoverDelegate(GameListGridView* const widget, GameListModel* const model,
                                 GameListSortModel* const sort_model)
    : QStyledItemDelegate(widget), m_model(model), m_sort_model(sort_model)
  {
  }

  void paint(QPainter* painter, const QStyleOptionViewItem& option, const QModelIndex& index) const override
  {
    Q_ASSERT(index.isValid());

    const auto& [lock, ge] = m_model->getEntryForIndex(m_sort_model->mapToSource(index));
    if (!ge) [[unlikely]]
      return;

    const QPixmap& pix = m_model->getCoverForEntry(ge);
    const QSize pix_size = QtUtils::GetDeviceIndependentSize(pix.size(), pix.devicePixelRatio());
    const QSize cover_size = m_model->getCoverArtSize();

    // draw pixmap at center of item
    const QPoint p((cover_size.width() - pix_size.width()) / 2, (cover_size.height() - pix_size.height()) / 2);
    painter->drawPixmap(option.rect.topLeft() + p, pix);

    // favorite star in the top-right corner of the cover
    if (ge->IsFavorite())
    {
      const int star_size = std::max(cover_size.width() / 8, 12);
      const int margin = star_size / 4;
      const QPoint star_pos(p.x() + pix_size.width() - star_size - margin, p.y() + margin);
      m_model->getFavoriteIcon().paint(painter, QRect(option.rect.topLeft() + star_pos, QSize(star_size, star_size)));
    }

    const bool show_caption = m_model->getShowCoverTitles();
    const bool show_selected = (option.state & QStyle::State_HasFocus && option.state & QStyle::State_Selected);
    if (!show_caption && !show_selected)
      return;

    painter->save();

    const QPalette::ColorGroup cg = (option.state & QStyle::State_Enabled) ?
                                      ((option.state & QStyle::State_Active) ? QPalette::Normal : QPalette::Inactive) :
                                      QPalette::Disabled;
    // draw title below cover if enabled
    if (show_caption)
    {
      // WE don't use HighlightedText here because on the Classic Windows theme, it makes the text unreadable.
      painter->setPen(option.palette.color(cg, QPalette::Text));

      const QString title = QtUtils::StringViewToQString(ge->GetDisplayTitle(m_model->getShowLocalizedTitles()));
      const QFont font = m_model->getCoverCaptionFont();
      const QFontMetrics fm(font);
      const int text_height = fm.size(Qt::TextSingleLine, title).height();
      const int text_width = option.rect.width();
      const QString elided_text = fm.elidedText(title, Qt::ElideRight, text_width);
      const QRect text_rect(option.rect.left(), option.rect.bottom() - text_height - 2, text_width, text_height);
      painter->setFont(font);
      painter->drawText(text_rect, Qt::AlignHCenter | Qt::AlignVCenter, elided_text);
    }

    // draw highlight and border if selected
    if (option.state & QStyle::State_Selected)
    {
      QStyleOptionFocusRect fo;
      fo.QStyleOption::operator=(option);
      fo.rect = option.rect;
      fo.state |= QStyle::State_KeyboardFocusChange;
      fo.state |= QStyle::State_Item;
      fo.backgroundColor = option.palette.color(cg, QPalette::Highlight);

      const GameListGridView* const widget = static_cast<GameListGridView*>(parent());
      widget->style()->drawPrimitive(QStyle::PE_FrameFocusRect, &fo, painter, widget);

      painter->setRenderHint(QPainter::Antialiasing, false);
      painter->setPen(QPen(QtHost::IsDarkApplicationTheme() ? QColor(180, 180, 180) : QColor(0, 0, 0), 2));
      painter->setBrush(Qt::NoBrush);

      // Draw border manually instead of with drawRect to avoid joins at corners.
      // Using the top-left pixel causes rendering issues at high-dpi.
      const QRect border_rect = option.rect.adjusted(1, 1, 0, 0);
      const std::array<QPoint, 4 * 2> line_points = {{
        border_rect.topLeft(),
        border_rect.topRight(),
        border_rect.topRight(),
        border_rect.bottomRight(),
        border_rect.bottomRight(),
        border_rect.bottomLeft(),
        border_rect.bottomLeft(),
        border_rect.topLeft(),
      }};
      painter->drawLines(line_points.data(), static_cast<int>(line_points.size()) / 2);
    }

    painter->restore();
  }

  QSize sizeHint(const QStyleOptionViewItem& option, const QModelIndex& index) const override
  {
    return m_model->getCoverArtItemSize();
  }

private:
  GameListModel* const m_model;
  GameListSortModel* const m_sort_model;
};

} // namespace

GameListWidget::GameListWidget(QWidget* parent, QAction* action_view_list, QAction* action_view_grid,
                               QAction* action_merge_disc_sets, QMenu* menu_icon_source,
                               QAction* action_animate_list_icons, QAction* action_show_grid_titles,
                               QAction* action_show_localized_titles)
  : QWidget(parent)
{
  m_model = new GameListModel(this);
  connect(m_model, &GameListModel::coverScaleChanged, this, &GameListWidget::onScaleChanged);
  connect(m_model, &GameListModel::iconSizeChanged, this, &GameListWidget::onIconSizeChanged);

  m_sort_model = new GameListSortModel(m_model);
  m_sort_model->setSourceModel(m_model);

  m_ui.setupUi(this);
  for (u32 type = 0; type < static_cast<u32>(GameList::EntryType::MaxCount); type++)
  {
    m_ui.filterType->addItem(
      QtUtils::GetIconForEntryType(static_cast<GameList::EntryType>(type)),
      QString::fromUtf8(GameList::GetEntryTypeDisplayName(static_cast<GameList::EntryType>(type))));
  }
  for (u32 region = 0; region < static_cast<u32>(DiscRegion::Count); region++)
  {
    m_ui.filterRegion->addItem(QtUtils::GetIconForRegion(static_cast<DiscRegion>(region)),
                               QString::fromUtf8(Settings::GetDiscRegionDisplayName(static_cast<DiscRegion>(region))));
  }

  m_list_view = new GameListListView(this, m_model, m_sort_model, m_ui.stack);
  m_list_view->setAnimateGameIcons(
    Core::GetBaseBoolSettingValue(Settings::UI_SECTION_NAME, "GameListAnimateGameIcons", false));
  m_ui.stack->insertWidget(0, m_list_view);

  m_grid_view = new GameListGridView(this, m_model, m_sort_model, m_ui.stack);
  m_grid_view->setItemDelegate(new GameListCoverDelegate(m_grid_view, m_model, m_sort_model));
  m_ui.stack->insertWidget(1, m_grid_view);

  m_empty_widget = new QWidget(m_ui.stack);
  Ui::EmptyGameListWidget empty_ui;
  empty_ui.setupUi(m_empty_widget);
  empty_ui.supportedFormats->setText(tr(SUPPORTED_FORMATS_STRING));
  empty_ui.icon->setSource(u":/icons/monochrome/svg/information-line.svg"_s);
  m_ui.stack->insertWidget(2, m_empty_widget);

  m_ui.viewGameList->setDefaultAction(action_view_list);
  m_ui.viewGameGrid->setDefaultAction(action_view_grid);
  m_ui.mergeDiscSets->setDefaultAction(action_merge_disc_sets);
  m_ui.showGridTitles->setDefaultAction(action_show_grid_titles);
  m_ui.showLocalizedTitles->setDefaultAction(action_show_localized_titles);

  connect(m_ui.scale, &QSlider::sliderPressed, this, &GameListWidget::showScaleToolTip);
  connect(m_ui.scale, &QSlider::sliderReleased, this, &QToolTip::hideText);
  connect(m_ui.scale, &QSlider::valueChanged, this, &GameListWidget::onScaleSliderChanged);
  connect(m_ui.filterType, &QComboBox::currentIndexChanged, this, [this](int index) {
    m_sort_model->setFilterType((index == 0) ? GameList::EntryType::MaxCount :
                                               static_cast<GameList::EntryType>(index - 1));
  });
  connect(m_ui.filterRegion, &QComboBox::currentIndexChanged, this, [this](int index) {
    m_sort_model->setFilterRegion((index == 0) ? DiscRegion::Count : static_cast<DiscRegion>(index - 1));
  });
  connect(m_ui.filterCategory, &QComboBox::currentIndexChanged, this, [this](int index) {
    m_sort_model->setFilterCategory((index <= 0) ? GameList::MAX_CATEGORIES :
                                                   m_ui.filterCategory->itemData(index).toUInt());
  });
  connect(m_ui.searchText, &QLineEdit::textChanged, this,
          [this](const QString& text) { m_sort_model->setFilterName(text.toStdString()); });
  connect(m_ui.searchText, &QLineEdit::returnPressed, this, &GameListWidget::onSearchReturnPressed);

  connect(m_list_view->selectionModel(), &QItemSelectionModel::currentChanged, this,
          &GameListWidget::onSelectionModelCurrentChanged);
  connect(m_list_view, &QTableView::activated, this, &GameListWidget::onListViewItemActivated);
  connect(m_list_view, &QTableView::customContextMenuRequested, this, &GameListWidget::onListViewContextMenuRequested);

  connect(m_grid_view->selectionModel(), &QItemSelectionModel::currentChanged, this,
          &GameListWidget::onSelectionModelCurrentChanged);
  connect(m_grid_view, &QListView::activated, this, &GameListWidget::onGridViewItemActivated);
  connect(m_grid_view, &QListView::customContextMenuRequested, this, &GameListWidget::onGridViewContextMenuRequested);

  connect(empty_ui.addGameDirectory, &QPushButton::clicked, this, [this]() { emit addGameDirectoryRequested(); });
  connect(empty_ui.scanForNewGames, &QPushButton::clicked, this, [this]() { refresh(false); });

  connect(g_main_window, &MainWindow::themeChanged, this, &GameListWidget::onThemeChanged);

  action_merge_disc_sets->setChecked(m_sort_model->isMergingDiscSets());
  updateCategoryFilter();
  action_show_localized_titles->setChecked(m_model->getShowLocalizedTitles());
  action_animate_list_icons->setChecked(m_list_view->isAnimatingGameIcons());
  populateIconSourceMenu(menu_icon_source);
  action_show_grid_titles->setChecked(m_model->getShowCoverTitles());
  onIconSizeChanged(m_model->getIconSize());

  reloadViewModeFromSettings(true);
  updateBackground(true);
}

GameListWidget::~GameListWidget() = default;

QString GameListWidget::getSupportedFormatsString()
{
  return tr(SUPPORTED_FORMATS_STRING);
}

void GameListWidget::reloadSettings()
{
  const GameList::IconSource prev_icon_source = m_model->getIconSource();
  const int prev_icon_size = m_model->getIconSize();

  m_model->reloadSettings();
  m_sort_model->reloadSettings();
  m_list_view->loadColumnSortSettings();
  m_ui.mergeDiscSets->defaultAction()->setChecked(m_sort_model->isMergingDiscSets());
  m_ui.showLocalizedTitles->defaultAction()->setChecked(m_model->getShowLocalizedTitles());
  m_ui.showGridTitles->defaultAction()->setChecked(m_model->getShowCoverTitles());

  // Big Picture can add categories.
  updateCategoryFilter();

  const bool source_changed = (prev_icon_source != m_model->getIconSource());
  if (source_changed)
    updateIconSourceMenu();

  m_grid_view->updateLayout(true);

  const bool view_updated = reloadViewModeFromSettings();
  if (!view_updated && isShowingGameList() && (source_changed || prev_icon_size != m_model->getIconSize()))
  {
    // model can't update this itself
    if (m_model->hasMemoryCardIcons())
      m_list_view->updateAnimatedGameIconDelegate();
    else
      m_list_view->clearAnimatedGameIconDelegate();
  }

  if (source_changed)
    emit iconSourceChanged(m_model->getIconSource());
}

bool GameListWidget::isShowingGameList() const
{
  return (m_ui.stack->currentIndex() == VIEW_MODE_LIST);
}

bool GameListWidget::isShowingGameGrid() const
{
  return (m_ui.stack->currentIndex() == VIEW_MODE_GRID);
}

void GameListWidget::zoomOut()
{
  if (isShowingGameList())
    m_list_view->adjustIconSize(-GAME_ICON_SIZE_STEP);
  else if (isShowingGameGrid())
    m_grid_view->adjustZoom(-COVER_SCALE_STEP);
}

void GameListWidget::zoomIn()
{
  if (isShowingGameList())
    m_list_view->adjustIconSize(GAME_ICON_SIZE_STEP);
  else if (isShowingGameGrid())
    m_grid_view->adjustZoom(COVER_SCALE_STEP);
}

void GameListWidget::refresh(bool invalidate_cache)
{
  cancelRefresh();

  if (!invalidate_cache)
    m_model->takeGameList();

  m_refresh_thread = new GameListRefreshThread(invalidate_cache);
  connect(m_refresh_thread, &GameListRefreshThread::refreshProgress, this, &GameListWidget::onRefreshProgress,
          Qt::QueuedConnection);
  connect(m_refresh_thread, &GameListRefreshThread::refreshComplete, this, &GameListWidget::onRefreshComplete,
          Qt::QueuedConnection);
  m_refresh_last_entry_count = std::numeric_limits<int>::max(); // force reset on first progress update
  m_refresh_thread->start();
}

void GameListWidget::cancelRefresh()
{
  if (!m_refresh_thread)
    return;

  m_refresh_thread->cancel();
  m_refresh_thread->wait();
  QApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
  AssertMsg(!m_refresh_thread, "Game list thread should be unreferenced by now");
}

void GameListWidget::onThemeChanged()
{
  m_model->reloadThemeSpecificImages();

  // Resize columns, since the text size can change with themes.
  m_list_view->updateFixedColumnWidths();

  // Hacks for background.
  updateBackground(false);
}

void GameListWidget::setBackgroundPath(const std::string_view path)
{
  if (!path.empty())
  {
    Core::SetBaseStringSettingValue(Settings::UI_SECTION_NAME, "GameListBackgroundPath",
                                    Path::MakeRelative(path, EmuFolders::DataRoot).c_str());
  }
  else
  {
    Core::DeleteBaseSettingValue(Settings::UI_SECTION_NAME, "GameListBackgroundPath");
  }

  Host::CommitBaseSettingChanges();
  updateBackground(true);
}

void GameListWidget::updateBackground(bool reload_image)
{
  const bool had_image = !m_background_image.isNull();
  if (reload_image)
  {
    m_background_image = QImage();

    if (std::string path = Core::GetBaseStringSettingValue(Settings::UI_SECTION_NAME, "GameListBackgroundPath");
        !path.empty())
    {
      if (!Path::IsAbsolute(path))
        path = Path::Combine(EmuFolders::DataRoot, path);

      if (m_background_image.load(path.c_str()))
        m_background_image.setDevicePixelRatio(devicePixelRatio());
    }
  }

  if (m_background_image.isNull())
  {
    if (had_image)
    {
      m_ui.stack->setPalette(qApp->palette(m_ui.stack));
      m_ui.stack->setAutoFillBackground(false);
      m_list_view->setAlternatingRowColors(true);
      m_list_view->setStyleSheet(QString());
      m_grid_view->setStyleSheet(QString());
    }

    return;
  }

  QImage scaled_image = m_background_image;
  resizeAndPadImage(&scaled_image,
                    QtUtils::ApplyDevicePixelRatioToSize(m_ui.stack->size(), m_model->getDevicePixelRatio()), true,
                    true);

  QPalette new_palette = qApp->palette(m_ui.stack);
  new_palette.setBrush(QPalette::Window, QPixmap::fromImage(scaled_image));
  new_palette.setBrush(QPalette::Base, Qt::transparent);
  m_ui.stack->setPalette(new_palette);
  m_ui.stack->setAutoFillBackground(true);
  m_list_view->setAlternatingRowColors(false);

  if (QtHost::HasGlobalStylesheet())
  {
    // Stylesheets override palette, so we need to set background: transparent on the grid and list view.
    const QString style_sheet = QStringLiteral("QAbstractScrollArea { background-color: transparent; }");
    m_list_view->setStyleSheet(style_sheet);
    m_grid_view->setStyleSheet(style_sheet);
  }
}

bool GameListWidget::hasBackground() const
{
  return !m_background_image.isNull();
}

void GameListWidget::onRefreshProgress(const QString& status, int current, int total, int entry_count, float time)
{
  // Avoid spamming the UI on very short refresh (e.g. game exit).
  static constexpr float SHORT_REFRESH_TIME = 0.5f;
  if (!m_model->hasTakenGameList())
  {
    if (entry_count > m_refresh_last_entry_count)
    {
      m_model->beginInsertRows(QModelIndex(), m_refresh_last_entry_count, entry_count - 1);
      m_model->endInsertRows();
    }
    else
    {
      m_model->beginResetModel();
      m_model->endResetModel();
    }

    m_refresh_last_entry_count = entry_count;
  }

  // switch away from the placeholder while we scan, in case we find anything
  if (m_ui.stack->currentIndex() == VIEW_MODE_NO_GAMES)
    setViewMode(Core::GetBaseBoolSettingValue(Settings::UI_SECTION_NAME, "GameListGridView", false) ? VIEW_MODE_GRID :
                                                                                                      VIEW_MODE_LIST);

  if (!m_model->hasTakenGameList() || time >= SHORT_REFRESH_TIME)
    emit refreshProgress(status, current, total);
}

void GameListWidget::onRefreshComplete()
{
  m_model->refresh();
  updateCategoryFilter();
  emit refreshComplete();

  AssertMsg(m_refresh_thread, "Has a refresh thread");
  m_refresh_thread->wait();
  delete m_refresh_thread;
  m_refresh_thread = nullptr;

  // if we still had no games, switch to the helper widget
  if (m_model->rowCount() == 0)
    setViewMode(VIEW_MODE_NO_GAMES);
  else
    reloadViewModeFromSettings(true);
}

void GameListWidget::onSelectionModelCurrentChanged(const QModelIndex& current, const QModelIndex& previous)
{
  const QModelIndex source_index = m_sort_model->mapToSource(current);
  if (!source_index.isValid() || source_index.row() >= static_cast<int>(GameList::GetEntryCount()))
  {
    m_list_view->clearAnimatedGameIconDelegate();
    return;
  }

  // selection model hasn't updated yet, so this has to be queued... ugh.
  QMetaObject::invokeMethod(m_list_view, &GameListListView::updateAnimatedGameIconDelegate, Qt::QueuedConnection);

  emit selectionChanged();
}

void GameListWidget::onListViewItemActivated(const QModelIndex& index)
{
  const QModelIndex source_index = m_sort_model->mapToSource(index);
  if (!source_index.isValid() || source_index.row() >= static_cast<int>(GameList::GetEntryCount()))
    return;

  if (qApp->keyboardModifiers().testFlag(Qt::AltModifier))
  {
    const auto lock = GameList::GetLock();
    const GameList::Entry* entry = GameList::GetEntryByIndex(static_cast<u32>(source_index.row()));
    if (entry)
      SettingsWindow::openGamePropertiesDialog(entry);
  }
  else
  {
    emit entryActivated();
  }
}

void GameListWidget::onListViewContextMenuRequested(const QPoint& point)
{
  emit entryContextMenuRequested(m_list_view->mapToGlobal(point));
}

void GameListWidget::onGridViewItemActivated(const QModelIndex& index)
{
  const QModelIndex source_index = m_sort_model->mapToSource(index);
  if (!source_index.isValid() || source_index.row() >= static_cast<int>(GameList::GetEntryCount()))
    return;

  emit entryActivated();
}

void GameListWidget::onGridViewContextMenuRequested(const QPoint& point)
{
  emit entryContextMenuRequested(m_grid_view->mapToGlobal(point));
}

void GameListWidget::focusSearchWidget()
{
  m_ui.searchText->setFocus(Qt::ShortcutFocusReason);
}

void GameListWidget::onSearchReturnPressed()
{
  // Anything to switch focus to?
  const int rows = m_sort_model->rowCount();
  if (rows == 0)
    return;

  QAbstractItemView* const target =
    isShowingGameGrid() ? static_cast<QAbstractItemView*>(m_grid_view) : static_cast<QAbstractItemView*>(m_list_view);
  target->setCurrentIndex(m_sort_model->index(0, 0));
  target->setFocus(Qt::ShortcutFocusReason);
}

void GameListWidget::showGameList()
{
  // keep showing the placeholder widget if we have no games
  if (isShowingGameList() || m_model->rowCount() == 0)
    return;

  Core::SetBaseBoolSettingValue(GameList::UI_SECTION_NAME, "GameListGridView", false);
  Host::CommitBaseSettingChanges();

  setViewMode(VIEW_MODE_LIST);
}

void GameListWidget::showGameGrid()
{
  // keep showing the placeholder widget if we have no games
  if (isShowingGameGrid() || m_model->rowCount() == 0)
    return;

  Core::SetBaseBoolSettingValue(GameList::UI_SECTION_NAME, "GameListGridView", true);
  Host::CommitBaseSettingChanges();

  setViewMode(VIEW_MODE_GRID);
}

bool GameListWidget::reloadViewModeFromSettings(bool force /* = false */)
{
  const bool grid_view = Core::GetBaseBoolSettingValue(GameList::UI_SECTION_NAME, GameList::SETTING_KEY_GRID_VIEW,
                                                       GameList::DEFAULT_GRID_VIEW);

  m_ui.viewGameList->defaultAction()->setChecked(!grid_view);
  m_ui.viewGameGrid->defaultAction()->setChecked(grid_view);

  if (m_ui.stack->currentWidget() == m_empty_widget && m_model->rowCount() == 0)
    return false;

  const int view_mode = grid_view ? VIEW_MODE_GRID : VIEW_MODE_LIST;
  if (!force && m_ui.stack->currentIndex() == view_mode)
    return false;

  setViewMode(view_mode);
  return true;
}

void GameListWidget::setMergeDiscSets(bool enabled)
{
  if (m_sort_model->isMergingDiscSets() == enabled)
    return;

  Core::SetBaseBoolSettingValue(GameList::UI_SECTION_NAME, GameList::SETTING_KEY_MERGE_DISC_SETS, enabled);
  Host::CommitBaseSettingChanges();
  m_sort_model->setMergeDiscSets(enabled);
}

bool GameListWidget::isShowingFavoritesFirst() const
{
  return m_sort_model->isShowingFavoritesFirst();
}

void GameListWidget::setShowFavoritesFirst(bool enabled)
{
  if (m_sort_model->isShowingFavoritesFirst() == enabled)
    return;

  Core::SetBaseBoolSettingValue(GameList::UI_SECTION_NAME, GameList::SETTING_KEY_FAVORITES_FIRST, enabled);
  Host::CommitBaseSettingChanges();
  m_sort_model->setShowFavoritesFirst(enabled);
}

void GameListWidget::updateCategoryFilter()
{
  // Category indices are reassigned when the list is refreshed, so the selection is kept by name.
  const QString selected_name =
    (m_ui.filterCategory->currentIndex() > 0) ? m_ui.filterCategory->currentText() : QString();

  QSignalBlocker sb(m_ui.filterCategory);
  while (m_ui.filterCategory->count() > 1)
    m_ui.filterCategory->removeItem(m_ui.filterCategory->count() - 1);

  int selected_index = 0;
  {
    const auto lock = GameList::GetLock();
    const u32 count = static_cast<u32>(GameList::GetCategoryNames().size());
    for (u32 i = 0; i < count; i++)
    {
      const QString name = QString::fromStdString(GameList::GetCategoryDisplayName(i));
      const QIcon icon = (i == GameList::FAVORITES_CATEGORY) ? QIcon(u":/icons/monochrome/svg/star-fill.svg"_s) :
                                                               QIcon(u":/icons/monochrome/svg/price-tag-3-line.svg"_s);
      m_ui.filterCategory->addItem(icon, name, i);
      if (name == selected_name)
        selected_index = m_ui.filterCategory->count() - 1;
    }
  }

  m_ui.filterCategory->setCurrentIndex(selected_index);
  m_sort_model->setFilterCategory((selected_index == 0) ? GameList::MAX_CATEGORIES :
                                                          m_ui.filterCategory->itemData(selected_index).toUInt());
}

void GameListWidget::setShowLocalizedTitles(bool enabled)
{
  if (m_model->getShowLocalizedTitles() == enabled)
    return;

  Core::SetBaseBoolSettingValue(GameList::UI_SECTION_NAME, GameList::SETTING_KEY_LOCALIZED_TITLES, enabled);
  Host::CommitBaseSettingChanges();
  m_model->setShowLocalizedTitles(enabled);
}

void GameListWidget::populateIconSourceMenu(QMenu* menu)
{
  // why this mess? because we need to use the same menu for menu bar and toolbar, and we want
  // to avoid duplicating the strings so we use the GameList translation function instead
  static constexpr std::array<const char*, static_cast<size_t>(GameList::IconSource::MaxCount)> icons = {{
    ":/icons/monochrome/svg/disc-line.svg",
    ":/icons/monochrome/svg/stack-line.svg",
    ":/icons/monochrome/svg/image-fill.svg",
    ":/icons/monochrome/svg/memcard-line.svg",
    ":/icons/monochrome/svg/trophy-line.svg",
  }};

  m_icon_source_menu = menu;

  QActionGroup* const group = new QActionGroup(menu);
  for (u32 i = 0; i < static_cast<u32>(GameList::IconSource::MaxCount); i++)
  {
    const GameList::IconSource source = static_cast<GameList::IconSource>(i);
    QAction* const action = new QAction(QIcon(QString::fromLatin1(icons[i])),
                                        QString::fromUtf8(GameList::GetIconSourceDisplayName(source)), group);
    action->setCheckable(true);
    action->setData(i);
    menu->addAction(action);
    connect(action, &QAction::triggered, this, [this, source]() { setIconSource(source); });
  }

  m_ui.iconSource->setMenu(menu);
  m_ui.iconSource->setPopupMode(QToolButton::InstantPopup);
  updateIconSourceMenu();
}

void GameListWidget::updateIconSourceMenu()
{
  const u32 source = static_cast<u32>(m_model->getIconSource());
  for (QAction* const action : m_icon_source_menu->actions())
  {
    if (action->data().toUInt() != source)
      continue;

    action->setChecked(true);
    m_ui.iconSource->setIcon(action->icon());
    m_ui.iconSource->setToolTip(tr("Game List Icons: %1").arg(action->text()));
    break;
  }
}

void GameListWidget::setIconSource(GameList::IconSource source)
{
  if (m_model->getIconSource() == source)
    return;

  Core::SetBaseStringSettingValue(GameList::UI_SECTION_NAME, GameList::SETTING_KEY_ICON_SOURCE,
                                  GameList::GetIconSourceName(source));
  Host::CommitBaseSettingChanges();
  m_model->setIconSource(source);
  updateIconSourceMenu();
  if (isShowingGameList() && m_list_view->isAnimatingGameIcons())
  {
    if (m_model->hasMemoryCardIcons())
      m_list_view->updateAnimatedGameIconDelegate();
    else
      m_list_view->clearAnimatedGameIconDelegate();
  }

  emit iconSourceChanged(source);
}

void GameListWidget::setAnimateGameIcons(bool enabled)
{
  if (m_list_view->isAnimatingGameIcons() == enabled)
    return;

  Core::SetBaseBoolSettingValue(GameList::UI_SECTION_NAME, "GameListAnimateGameIcons", enabled);
  Host::CommitBaseSettingChanges();
  m_list_view->setAnimateGameIcons(enabled);
  if (isShowingGameList())
    m_list_view->updateAnimatedGameIconDelegate();
}

void GameListWidget::setShowCoverTitles(bool enabled)
{
  if (m_model->getShowCoverTitles() == enabled)
    return;

  Core::SetBaseBoolSettingValue(GameList::UI_SECTION_NAME, GameList::SETTING_KEY_COVER_TITLES, enabled);
  Host::CommitBaseSettingChanges();
  m_model->setShowCoverTitles(enabled);
  m_grid_view->updateLayout(false);
}

void GameListWidget::setCoverScale(float scale)
{
  if (m_model->getCoverScale() == scale)
    return;

  Core::SetBaseFloatSettingValue(GameList::UI_SECTION_NAME, "GameListCoverArtScale", scale);
  Host::CommitBaseSettingChanges();

  m_model->setCoverScale(scale);
}

void GameListWidget::setIconSize(int size)
{
  if (m_model->getIconSize() == size)
    return;

  Core::SetBaseIntSettingValue(GameList::UI_SECTION_NAME, "GameListIconSize", size);
  Host::CommitBaseSettingChanges();

  m_model->setIconSize(size);

  m_list_view->updateAnimatedGameIconDelegate();
}

void GameListWidget::setViewMode(int stack_index)
{
  if (stack_index == VIEW_MODE_GRID && m_grid_view->isLayoutUpdatedDeferred())
    m_grid_view->updateLayout(true);

  const int prev_stack_index = m_ui.stack->currentIndex();
  m_ui.stack->setCurrentIndex(stack_index);
  setFocusProxy(m_ui.stack->currentWidget());

  // this is pretty yuck, because it's a "manual" toolbar we can't just disable the parent
  const bool has_games = (stack_index != VIEW_MODE_NO_GAMES);
  m_ui.viewGameList->setEnabled(has_games);
  m_ui.viewGameGrid->setEnabled(has_games);
  m_ui.mergeDiscSets->setEnabled(has_games);
  m_ui.showLocalizedTitles->setEnabled(has_games);
  m_ui.iconSource->setEnabled(has_games);
  m_ui.showGridTitles->setEnabled(has_games);
  m_ui.scale->setEnabled(has_games);
  m_ui.filterType->setEnabled(has_games);
  m_ui.filterRegion->setEnabled(has_games);
  m_ui.searchText->setEnabled(has_games);

  const bool is_grid_view = isShowingGameGrid();
  m_ui.iconSource->setVisible(!is_grid_view);
  m_ui.showGridTitles->setVisible(is_grid_view);

  QSignalBlocker sb(m_ui.scale);
  if (is_grid_view)
  {
    m_ui.scale->setMinimum(static_cast<int>(MIN_COVER_SCALE * 100.0f));
    m_ui.scale->setMaximum(static_cast<int>(MAX_COVER_SCALE * 100.0f));
    m_ui.scale->setValue(static_cast<int>(m_model->getCoverScale() * 100.0f));
  }
  else
  {
    m_ui.scale->setMinimum(GAME_ICON_MIN_SIZE / GAME_ICON_SIZE_STEP);
    m_ui.scale->setMaximum(GAME_ICON_MAX_SIZE / GAME_ICON_SIZE_STEP);
    m_ui.scale->setValue(m_model->getIconSize() / GAME_ICON_SIZE_STEP);
  }

  updateToolbarVisibility();

  // pause animation when list is not visible
  if (stack_index == VIEW_MODE_LIST)
    m_list_view->updateAnimatedGameIconDelegate();
  else if (prev_stack_index == VIEW_MODE_LIST)
    m_list_view->clearAnimatedGameIconDelegate();
}

static int GetToolbarWidgetWidth(const QWidget* widget)
{
  // Same as the layout, an explicit minimum overrides the hint.
  const int minimum_width = widget->minimumWidth();
  return (minimum_width > 0) ? minimum_width : widget->minimumSizeHint().width();
}

int GameListWidget::getMinimumToolbarWidth() const
{
  const QHBoxLayout* const layout = m_ui.horizontalLayout;
  const QMargins margins = layout->contentsMargins();
  int width = margins.left() + margins.right() - layout->spacing();
  for (const QWidget* const button : {m_ui.viewGameList, m_ui.viewGameGrid, m_ui.mergeDiscSets,
                                      m_ui.showLocalizedTitles, m_ui.iconSource, m_ui.showGridTitles})
  {
    if (!button->isHidden())
      width += GetToolbarWidgetWidth(button) + layout->spacing();
  }

  return width;
}

QSize GameListWidget::minimumSizeHint() const
{
  // Don't include the slider/filters/search, otherwise the window can't be made small enough to hide them.
  return QSize(std::max(getMinimumToolbarWidth(), m_ui.stack->minimumSizeHint().width()),
               QWidget::minimumSizeHint().height());
}

void GameListWidget::updateToolbarVisibility()
{
  int space = width() - getMinimumToolbarWidth();

  // Most important first, the last widgets in the list are the first to be hidden.
  for (QWidget* const widget : std::initializer_list<QWidget*>{m_ui.searchText, m_ui.scale, m_ui.filterRegion,
                                                               m_ui.filterType, m_ui.filterCategory})
  {
    space -= GetToolbarWidgetWidth(widget) + m_ui.horizontalLayout->spacing();
    widget->setVisible(space >= 0);
  }
}

void GameListWidget::showScaleToolTip()
{
  const int value = m_ui.scale->value();
  if (isShowingGameGrid())
    QToolTip::showText(QCursor::pos(), tr("Cover scale: %1%").arg(value));
  else if (isShowingGameList())
    QToolTip::showText(QCursor::pos(), tr("Icon size: %1%").arg((value * 100) / GAME_ICON_SIZE_STEP));
}

void GameListWidget::onScaleSliderChanged(int value)
{
  if (isShowingGameGrid())
    setCoverScale(static_cast<float>(value) / 100.0f);
  else if (isShowingGameList())
    setIconSize(value * GAME_ICON_SIZE_STEP);

  if (m_ui.scale->isSliderDown())
    showScaleToolTip();
}

void GameListWidget::onScaleChanged()
{
  int value = m_ui.scale->value();
  if (isShowingGameGrid())
    value = static_cast<int>(m_model->getCoverScale() * 100.0f);
  else if (isShowingGameList())
    value = m_model->getIconSize() / GAME_ICON_SIZE_STEP;

  QSignalBlocker sb(m_ui.scale);
  m_ui.scale->setValue(value);
}

void GameListWidget::onIconSizeChanged(int size)
{
  m_list_view->setFixedColumnWidth(m_list_view->fontMetricsForHorizontalHeader(), GameListModel::Column_Icon,
                                   m_model->getIconSizeWithPadding());
  m_list_view->verticalHeader()->setDefaultSectionSize(m_model->getRowHeight());
  onScaleChanged();
}

bool GameListWidget::event(QEvent* e)
{
  const QEvent::Type type = e->type();
  if (type == QEvent::Resize)
  {
    updateBackground(false);
    updateToolbarVisibility();
  }
  else if (type == QEvent::DevicePixelRatioChange)
  {
    m_model->setDevicePixelRatio(devicePixelRatio());
  }

  return QWidget::event(e);
}

const GameList::Entry* GameListWidget::getSelectedEntry() const
{
  if (isShowingGameList())
  {
    const QItemSelectionModel* selection_model = m_list_view->selectionModel();
    if (!selection_model->hasSelection())
      return nullptr;

    const QModelIndexList selected_rows = selection_model->selectedRows();
    if (selected_rows.empty())
      return nullptr;

    const QModelIndex source_index = m_sort_model->mapToSource(selected_rows[0]);
    if (!source_index.isValid())
      return nullptr;

    return GameList::GetEntryByIndex(static_cast<u32>(source_index.row()));
  }
  else
  {
    const QItemSelectionModel* selection_model = m_grid_view->selectionModel();
    if (!selection_model->hasSelection())
      return nullptr;

    const QModelIndex source_index = m_sort_model->mapToSource(selection_model->currentIndex());
    if (!source_index.isValid())
      return nullptr;

    return GameList::GetEntryByIndex(static_cast<u32>(source_index.row()));
  }
}

GameListListView::GameListListView(GameListWidget* widget, GameListModel* model, GameListSortModel* sort_model,
                                   QWidget* parent)
  : QTableView(parent), m_widget(widget), m_model(model), m_sort_model(sort_model)
{
  setModel(sort_model);
  setSortingEnabled(true);
  setSelectionMode(QAbstractItemView::SingleSelection);
  setSelectionBehavior(QAbstractItemView::SelectRows);
  setContextMenuPolicy(Qt::CustomContextMenu);
  setAlternatingRowColors(true);
  setShowGrid(false);
  setTabKeyNavigation(false);

  QHeaderView* const horizontal_header = horizontalHeader();
  horizontal_header->setHighlightSections(false);
  horizontal_header->setContextMenuPolicy(Qt::CustomContextMenu);
  updateFixedColumnWidths();

  horizontal_header->setSectionResizeMode(GameListModel::Column_Title, QHeaderView::Stretch);
  horizontal_header->setSectionResizeMode(GameListModel::Column_FileTitle, QHeaderView::Stretch);

  verticalHeader()->hide();

  setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
  setVerticalScrollMode(QAbstractItemView::ScrollMode::ScrollPerPixel);

  GameListCenterIconStyleDelegate* const center_icon_delegate = new GameListCenterIconStyleDelegate(this);
  setItemDelegateForColumn(GameListModel::Column_Icon, center_icon_delegate);
  setItemDelegateForColumn(GameListModel::Column_Region, center_icon_delegate);
  setItemDelegateForColumn(GameListModel::Column_Achievements,
                           new GameListAchievementsStyleDelegate(this, model, sort_model));

  loadColumnVisibilitySettings();
  loadColumnSortSettings();

  connect(horizontal_header, &QHeaderView::sortIndicatorChanged, this, &GameListListView::saveColumnSortSettings);
  connect(horizontal_header, &QHeaderView::customContextMenuRequested, this,
          &GameListListView::onHeaderContextMenuRequested);
}

GameListListView::~GameListListView() = default;

void GameListListView::wheelEvent(QWheelEvent* e)
{
  if (e->modifiers() & Qt::ControlModifier)
  {
    const int dy = e->angleDelta().y();
    if (dy != 0)
    {
      adjustIconSize((dy < 0) ? -GAME_ICON_SIZE_STEP : GAME_ICON_SIZE_STEP);
      return;
    }
  }

  QTableView::wheelEvent(e);
}

QFontMetrics GameListListView::fontMetricsForHorizontalHeader() const
{
  // https://github.com/qt/qtbase/blob/9cc32c2490813b81ce36fc97f959078bf5c2fbf5/src/widgets/itemviews/qheaderview.cpp#L3148
  QFont font = horizontalHeader()->font();
  font.setBold(true);
  return QFontMetrics(font);
}

void GameListListView::setFixedColumnWidth(const QFontMetrics& fm, int column, int str_width)
{
  horizontalHeader()->setSectionResizeMode(column, QHeaderView::Fixed);

  const int margin = style()->pixelMetric(QStyle::PM_HeaderMargin, nullptr, this);
  const int header_width = fm.size(0, m_model->headerData(column, Qt::Horizontal, Qt::DisplayRole).toString()).width() +
                           style()->pixelMetric(QStyle::PM_HeaderMarkSize, nullptr, this) + // sort indicator
                           3 * margin; // left/right margins + space between text and sort indicator
  setColumnWidth(column, std::max(header_width, str_width));
}

void GameListListView::updateFixedColumnWidths()
{
  const QFontMetrics fm = fontMetricsForHorizontalHeader();
  // See QCommonStylePrivate::viewItemSize()
  const int margins = 1 + 2 * (style()->pixelMetric(QStyle::PM_FocusFrameHMargin, nullptr, this) + 1);
  const auto width_for = [&](const QString& text) { return fm.size(0, text).width() + margins; };

  setFixedColumnWidth(fm, GameListModel::Column_Serial, width_for(QStringLiteral("SWWW-00000")));
  setFixedColumnWidth(fm, GameListModel::Column_Year,
                      std::max(width_for(QStringLiteral("1999")), width_for(QStringLiteral("2000"))));
  setFixedColumnWidth(fm, GameListModel::Column_Players, width_for(QStringLiteral("1-8")));

  // Played time is a little trickier, since some locales might have longer words for "hours" and "minutes".
  setFixedColumnWidth(fm, GameListModel::Column_TimePlayed,
                      std::max({width_for(QCoreApplication::translate("Host", "%n seconds", "", 59)),
                                width_for(QCoreApplication::translate("Host", "%n minutes", "", 59)),
                                width_for(QCoreApplication::translate("Host", "%n hours", "", 1000))}));

  // And this is a monstrosity.
  setFixedColumnWidth(
    fm, GameListModel::Column_LastPlayed,
    std::max({width_for(QCoreApplication::translate("Host", "Today")),
              width_for(QCoreApplication::translate("Host", "Yesterday")),
              width_for(QCoreApplication::translate("Host", "Never")),
              width_for(QtUtils::StringViewToQString(Host::FormatRelativeDate(std::time(nullptr), false, true)))}));

  // Assume 8 is the widest digit.
  const int size_width = std::max(width_for(sizeToString(888 * 1024 * 1024)),
                                  width_for(sizeToString(-1))); // Unknown size
  setFixedColumnWidth(fm, GameListModel::Column_FileSize, size_width);
  setFixedColumnWidth(fm, GameListModel::Column_DataSize, size_width);

  setFixedColumnWidth(fm, GameListModel::Column_Icon, m_model->getIconSizeWithPadding());
  setFixedColumnWidth(fm, GameListModel::Column_Region, FLAG_PIXMAP_SIZE.width());
  setFixedColumnWidth(fm, GameListModel::Column_Achievements, 100);
  setFixedColumnWidth(fm, GameListModel::Column_Compatibility, COMPATIBILITY_PIXMAP_SIZE.width());
  setColumnWidth(GameListModel::Column_Developer, 200);
  setColumnWidth(GameListModel::Column_Publisher, 200);
  setColumnWidth(GameListModel::Column_Genre, 200);
}

static TinyString getColumnVisibilitySettingsKeyName(int column)
{
  return TinyString::from_format("Show{}", GameList::GetColumnName(static_cast<GameList::Column>(column)));
}

void GameListListView::loadColumnVisibilitySettings()
{
  static constexpr std::array DEFAULT_VISIBILITY = {
    true,  // type
    true,  // serial
    true,  // title
    false, // file title
    false, // developer
    false, // publisher
    false, // genre
    false, // year
    false, // players
    true,  // time played
    true,  // last played
    true,  // file size
    false, // size
    true,  // region
    false, // achievements
    false, // compatibility
    false, // cover, unused
  };
  static_assert(std::size(DEFAULT_VISIBILITY) == GameListModel::Column_Count);

  for (int column = 0; column <= GameListModel::Column_LastVisible; column++)
  {
    const bool visible = Core::GetBaseBoolSettingValue(
      GameList::UI_SECTION_NAME, getColumnVisibilitySettingsKeyName(column), DEFAULT_VISIBILITY[column]);
    setColumnHidden(column, !visible);
  }
  setColumnHidden(GameListModel::Column_Cover, true);
}

void GameListListView::loadColumnSortSettings()
{
  const GameList::Column sort_column =
    GameList::ParseColumnName(
      Core::GetBaseStringSettingValue(GameList::UI_SECTION_NAME, GameList::SETTING_KEY_SORT_COLUMN))
      .value_or(GameList::DEFAULT_SORT_COLUMN);
  const bool sort_descending = Core::GetBaseBoolSettingValue(
    GameList::UI_SECTION_NAME, GameList::SETTING_KEY_SORT_REVERSED, GameList::DEFAULT_SORT_REVERSED);
  const int sort_column_index = static_cast<int>(sort_column);
  const Qt::SortOrder sort_order = sort_descending ? Qt::DescendingOrder : Qt::AscendingOrder;
  m_sort_model->sort(sort_column_index, sort_order);
  if (QHeaderView* hv = horizontalHeader())
  {
    const QSignalBlocker sb(hv);
    hv->setSortIndicator(sort_column_index, sort_order);
  }
}

void GameListListView::saveColumnSortSettings()
{
  const int sort_column = horizontalHeader()->sortIndicatorSection();
  const bool sort_descending = (horizontalHeader()->sortIndicatorOrder() == Qt::DescendingOrder);

  if (sort_column >= 0 && sort_column <= GameListModel::Column_LastVisible)
  {
    Core::SetBaseStringSettingValue(GameList::UI_SECTION_NAME, GameList::SETTING_KEY_SORT_COLUMN,
                                    GameList::GetColumnName(static_cast<GameList::Column>(sort_column)));
  }

  Core::SetBaseBoolSettingValue(GameList::UI_SECTION_NAME, GameList::SETTING_KEY_SORT_REVERSED, sort_descending);
  Host::CommitBaseSettingChanges();
}

void GameListListView::setAndSaveColumnHidden(int column, bool hidden)
{
  DebugAssert(column < GameListModel::Column_Count);
  if (isColumnHidden(column) == hidden)
    return;

  setColumnHidden(column, hidden);
  Core::SetBaseBoolSettingValue(GameList::UI_SECTION_NAME, getColumnVisibilitySettingsKeyName(column), !hidden);
  Host::CommitBaseSettingChanges();
}

void GameListListView::onHeaderContextMenuRequested(const QPoint& point)
{
  QMenu* const menu = QtUtils::NewPopupMenu(this);

  for (int column = 0; column < GameListModel::Column_Count; column++)
  {
    if (column == GameListModel::Column_Cover)
      continue;

    QAction* const action = menu->addAction(m_model->headerData(column, Qt::Horizontal, Qt::DisplayRole).toString(),
                                            [this, column](bool enabled) { setAndSaveColumnHidden(column, !enabled); });
    action->setCheckable(true);
    action->setChecked(!isColumnHidden(column));
  }

  menu->popup(mapToGlobal(point));
}

void GameListListView::adjustIconSize(int delta)
{
  const int new_size = std::clamp(m_model->getIconSize() + delta, GAME_ICON_MIN_SIZE, GAME_ICON_MAX_SIZE);
  m_widget->setIconSize(new_size);
}

bool GameListListView::isAnimatingGameIcons() const
{
  return (m_animated_game_icon_delegate != nullptr);
}

void GameListListView::setAnimateGameIcons(bool enabled)
{
  if (!enabled)
  {
    clearAnimatedGameIconDelegate();
    delete m_animated_game_icon_delegate;
    m_animated_game_icon_delegate = nullptr;
    return;
  }

  if (m_animated_game_icon_delegate)
    return;

  m_animated_game_icon_delegate = new GameListAnimatedIconDelegate(this, m_model);
}

void GameListListView::updateAnimatedGameIconDelegate()
{
  if (!m_animated_game_icon_delegate || !m_model->hasMemoryCardIcons())
    return;

  const QModelIndexList selected = selectionModel()->selectedIndexes();
  if (selected.isEmpty())
  {
    clearAnimatedGameIconDelegate();
    return;
  }

  // clear previous
  const int visible_row = selected.first().row();
  if (m_animated_icon_row >= 0)
  {
    setItemDelegateForRow(m_animated_icon_row, nullptr);
    m_animated_icon_row = -1;
  }

  const auto lock = GameList::GetLock();
  const QModelIndex source_index = m_sort_model->mapToSource(selected.first());
  const GameList::Entry* entry = m_model->hasTakenGameList() ?
                                   m_model->getTakenGameListEntry(static_cast<u32>(source_index.row())) :
                                   GameList::GetEntryByIndex(static_cast<u32>(source_index.row()));

  // don't try to load an animated icon if there is no icon
  if (!entry || !m_model->lookupIconPixmapForEntry(entry))
    return;

  if (static_cast<GameListAnimatedIconDelegate*>(m_animated_game_icon_delegate)->setEntry(entry, source_index.row()))
  {
    m_animated_icon_row = visible_row;
    setItemDelegateForRow(visible_row, m_animated_game_icon_delegate);
  }
}

void GameListListView::clearAnimatedGameIconDelegate()
{
  if (m_animated_icon_row < 0)
    return;

  static_cast<GameListAnimatedIconDelegate*>(m_animated_game_icon_delegate)->clearEntry();
  setItemDelegateForRow(m_animated_icon_row, nullptr);
  m_animated_icon_row = -1;
}

GameListGridView::GameListGridView(GameListWidget* widget, GameListModel* model, GameListSortModel* sort_model,
                                   QWidget* parent)
  : QListView(parent), m_widget(widget), m_model(model), m_sort_model(sort_model)
{
  setModel(sort_model);
  setModelColumn(GameListModel::Column_Cover);
  setSelectionMode(QAbstractItemView::SingleSelection);
  setViewMode(QListView::IconMode);
  setResizeMode(QListView::Adjust);
  setUniformItemSizes(true);
  setItemAlignment(Qt::AlignHCenter);
  setContextMenuPolicy(Qt::CustomContextMenu);
  setFrameStyle(QFrame::NoFrame);
  setVerticalScrollMode(QAbstractItemView::ScrollMode::ScrollPerPixel);
  setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
  verticalScrollBar()->setSingleStep(15);
  connect(m_model, &GameListModel::coverScaleChanged, this, &GameListGridView::updateLayout);
}

GameListGridView::~GameListGridView() = default;

void GameListGridView::wheelEvent(QWheelEvent* e)
{
  if (e->modifiers() & Qt::ControlModifier)
  {
    const int dy = e->angleDelta().y();
    if (dy != 0)
    {
      if (dy < 0)
        adjustZoom(-COVER_SCALE_STEP);
      else
        adjustZoom(COVER_SCALE_STEP);

      return;
    }
  }

  QListView::wheelEvent(e);
}

void GameListGridView::resizeEvent(QResizeEvent* e)
{
  QListView::resizeEvent(e);
  updateLayout(false);
}

void GameListGridView::adjustZoom(float delta)
{
  const float new_scale = std::clamp(m_model->getCoverScale() + delta, MIN_COVER_SCALE, MAX_COVER_SCALE);
  m_widget->setCoverScale(new_scale);
}

void GameListGridView::updateLayout(bool disable_defer)
{
  if (!disable_defer && m_layout_update_deferred)
    return;

  const QSize item_size = m_model->getCoverArtItemSize();
  const int item_spacing = m_model->getCoverArtSpacing();
  const int item_margin = style()->pixelMetric(QStyle::PM_DefaultFrameWidth, nullptr, this) * 2;
  const int item_width = item_size.width() + item_margin + item_spacing;
  const int item_height = item_size.height() + item_margin + item_spacing;

  // the -1 here seems to be necessary otherwise we calculate too many columns..
  // can't see where in qlistview.cpp it's coming from though.
  const int available_width = viewport()->width();
  const int num_columns = (available_width - 1) / item_width;
  const int num_rows = (viewport()->height() + (item_height - 1)) / item_height;
  const int margin = (available_width - (num_columns * item_width)) / 2;

  setGridSize(QSize(item_width, item_height));

  const int top_left_row = (verticalScrollBar()->value() / item_height) * num_columns;
  m_model->updateCacheSize(num_rows, num_columns, m_sort_model, top_left_row);

  m_horizontal_offset = margin;
  m_vertical_offset = item_spacing;
  m_layout_update_deferred = false;
}

int GameListGridView::horizontalOffset() const
{
  return QListView::horizontalOffset() - m_horizontal_offset;
}

int GameListGridView::verticalOffset() const
{
  return QListView::verticalOffset() - m_vertical_offset;
}

GameListRefreshThread::GameListRefreshThread(bool invalidate_cache)
  : QThread(), m_start_time(Timer::GetCurrentValue()), m_invalidate_cache(invalidate_cache)
{
}

GameListRefreshThread::~GameListRefreshThread() = default;

void GameListRefreshThread::cancel()
{
  // Not atomic, but we don't need to cancel immediately.
  m_cancelled = true;
}

void GameListRefreshThread::run()
{
  GameList::ScanDirectoryList dirs;
  {
    const auto settings_lock = Core::GetSettingsLock();
    dirs = GameList::GetScanDirectoryList(*Core::GetBaseSettingsLayer());
  }

  GameList::Refresh(dirs, m_invalidate_cache, false, this);
  emit refreshComplete();
}

void GameListRefreshThread::StateChanged(StateChange changed)
{
  if (changed & STATE_CHANGE_STATUS_TEXT)
    m_qstatus_text = QtUtils::StringViewToQString(m_status_text);
  else if (!(changed & (STATE_CHANGE_PROGRESS | STATE_CHANGE_STATUS_TEXT)))
    return;

  const float time_elapsed = static_cast<float>(Timer::ConvertValueToSeconds(Timer::GetCurrentValue() - m_start_time));
  emit refreshProgress(m_qstatus_text, static_cast<int>(m_progress_value), static_cast<int>(m_progress_range),
                       static_cast<int>(GameList::GetEntryCount()), time_elapsed);
}
