// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "qtutils.h"
#include "qthost.h"

#include "core/core.h"
#include "core/game_list.h"
#include "core/host.h"
#include "core/settings.h"
#include "core/system.h"

#include "util/http_cache.h"
#include "util/input_manager.h"

#include "common/dynamic_library.h"
#include "common/error.h"
#include "common/file_system.h"
#include "common/log.h"
#include "common/path.h"
#include "common/small_string.h"
#include "common/threading.h"

#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QIODevice>
#include <QtCore/QMetaObject>
#include <QtCore/QPointer>
#include <QtCore/QRegularExpression>
#include <QtGui/QDesktopServices>
#include <QtGui/QGuiApplication>
#include <QtGui/QKeyEvent>
#include <QtGui/QPainter>
#include <QtGui/QScreen>
#include <QtWidgets/QComboBox>
#include <QtWidgets/QDialog>
#include <QtWidgets/QDialogButtonBox>
#include <QtWidgets/QFileDialog>
#include <QtWidgets/QGridLayout>
#include <QtWidgets/QHeaderView>
#include <QtWidgets/QInputDialog>
#include <QtWidgets/QLabel>
#include <QtWidgets/QLineEdit>
#include <QtWidgets/QMainWindow>
#include <QtWidgets/QMenu>
#include <QtWidgets/QMenuBar>
#include <QtWidgets/QMessageBox>
#include <QtWidgets/QSlider>
#include <QtWidgets/QStatusBar>
#include <QtWidgets/QStyle>
#include <QtWidgets/QTableView>
#include <QtWidgets/QTextBrowser>
#include <QtWidgets/QTreeView>
#include <QtWidgets/QVBoxLayout>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <map>

#if defined(__APPLE__)
#include "common/thirdparty/usb_key_code_data.h"
#endif

LOG_CHANNEL(Host);

using namespace Qt::StringLiterals;

namespace QtUtils {

static bool TryMigrateWindowGeometry(SettingsInterface* si, std::string_view window_name, QWidget* widget);
static void SetMessageBoxStyle(QMessageBox* const dlg);
static void SetIsMaskForMonochromeMenuBarActionIcons(QMenu* const menu);

static const char* const WINDOW_GEOMETRY_CONFIG_SECTION = Settings::UI_SECTION_NAME;

} // namespace QtUtils

bool QtUtils::ReadFileToByteArray(QIODevice* dev, DynamicHeapArray<u8, 0>& out_data)
{
  if (qint64 size; !dev->isSequential() && (size = dev->size()) > 0)
  {
    out_data.resize(static_cast<size_t>(
      (sizeof(size_t) == sizeof(qint64)) ? size : std::min<qint64>(size, std::numeric_limits<size_t>::max())));

    if (dev->read(reinterpret_cast<char*>(out_data.data()), size) != size)
    {
      out_data.deallocate();
      return false;
    }
  }
  else
  {
    constexpr size_t chunk_size = 1048576;
    size_t read_so_far = 0;
    for (;;)
    {
      const size_t prev_size = out_data.size();
      const size_t new_size =
        ((read_so_far + chunk_size) < read_so_far) ? std::numeric_limits<size_t>::max() : (read_so_far + chunk_size);
      const size_t space = (new_size - prev_size);
      if (space > 0)
        out_data.resize(new_size);
      const qint64 bytes_read =
        (space > 0) ? dev->read(reinterpret_cast<char*>(out_data.data() + read_so_far), static_cast<qint64>(space)) : 0;
      if (bytes_read < 0)
      {
        out_data.deallocate();
        return false;
      }
      else if (bytes_read == 0)
      {
        out_data.resize(prev_size);
        break;
      }

      read_so_far += static_cast<size_t>(bytes_read);
    }
  }

  return true;
}

QFrame* QtUtils::CreateHorizontalLine(QWidget* parent)
{
  QFrame* line = new QFrame(parent);
  line->setFrameShape(QFrame::HLine);
  line->setFrameShadow(QFrame::Sunken);
  return line;
}

void QtUtils::ShowOrRaiseWindow(QWidget* window, const QWidget* parent_window, bool restore_geometry)
{
  if (!window)
    return;

  if (!window->isVisible())
  {
    bool restored = false;
    if (restore_geometry)
      restored = RestoreWindowGeometry(window);

    // NOTE: Must be before centering the window, otherwise the size may not be correct.
    window->show();

    if (!restored && parent_window && parent_window->isVisible())
      CenterWindowRelativeToParent(window, parent_window);
  }
  else
  {
    window->raise();
    window->activateWindow();
    window->setFocus();
  }
}

void QtUtils::RaiseWindow(QWidget* window)
{
  if (!window->isVisible())
    return;

  window->raise();
  window->activateWindow();
  window->setFocus();
}

template<class T>
static void SetColumnWidthForView(T* const view, QHeaderView* const header, const std::initializer_list<int>& widths)
{
  int column_index = 0;
  for (const int width : widths)
  {
    if (width <= 0)
    {
      header->setSectionResizeMode(column_index, (width < 0) ? QHeaderView::Stretch : QHeaderView::ResizeToContents);
    }
    else
    {
      header->setSectionResizeMode(column_index, QHeaderView::Fixed);
      view->setColumnWidth(column_index, width);
    }

    column_index++;
  }

  header->setStretchLastSection(false);
}

void QtUtils::SetColumnWidthsForTableView(QTableView* view, const std::initializer_list<int>& widths)
{
  SetColumnWidthForView(view, view->horizontalHeader(), widths);
}

void QtUtils::SetColumnWidthsForTreeView(QTreeView* view, const std::initializer_list<int>& widths)
{
  SetColumnWidthForView(view, view->header(), widths);
}

bool QtUtils::DrawItemViewPlaceholderText(QAbstractItemView* view, const QString& text, const QIcon* icon)
{
  QAbstractItemModel* const model = view->model();
  if (!model || model->rowCount(view->rootIndex()) > 0)
    return false;

  PaintItemViewPlaceholderText(view->viewport(), text, icon);
  return true;
}

void QtUtils::PaintItemViewPlaceholderText(QPainter& painter, const QWidget* view, const QString& text,
                                           const QIcon* icon)
{
  painter.save();
  painter.setPen(view->palette().color(QPalette::PlaceholderText));
  QRect rect = view->rect().adjusted(16, 16, -16, -16);
  constexpr int flags = Qt::AlignCenter | Qt::TextWordWrap;
  if (icon)
  {
    constexpr int icon_size = 48;
    constexpr int spacing = 12;
    const int height = icon_size + spacing + painter.boundingRect(rect, flags, text).height();
    if (height <= rect.height() && icon_size <= rect.width())
    {
      const int top = rect.y() + (rect.height() - height) / 2;
      painter.setOpacity(0.5);
      icon->paint(&painter, rect.x() + (rect.width() - icon_size) / 2, top, icon_size, icon_size);
      painter.setOpacity(1.0);
      rect.setY(top + icon_size + spacing);
      rect.setBottom(top + height - 1);
    }
  }

  painter.drawText(rect, flags, text);
  painter.restore();
}

void QtUtils::PaintItemViewPlaceholderText(QWidget* view, const QString& text, const QIcon* icon)
{
  QPainter painter(view);
  PaintItemViewPlaceholderText(painter, view, text, icon);
}

void QtUtils::PaintPlaceholderBorder(QPainter& painter, const QWidget* view, bool highlight)
{
  const QColor color = view->palette().color(highlight ? QPalette::WindowText : QPalette::PlaceholderText);

  painter.save();
  painter.setRenderHint(QPainter::Antialiasing);
  painter.setPen(QPen(color, 1.5, Qt::DashLine));
  painter.drawRoundedRect(QRectF(view->rect()).adjusted(1.0, 1.0, -1.0, -1.0), 8.0, 8.0);
  painter.restore();
}

void QtUtils::PaintPlaceholderBorder(QWidget* view, bool highlight)
{
  QPainter painter(view);
  PaintPlaceholderBorder(painter, view, highlight);
}

void QtUtils::PaintPlaceholderTextWithBorder(QWidget* view, const QString& text, const QIcon* icon, bool highlight)
{
  QPainter painter(view);
  PaintPlaceholderBorder(painter, view, highlight);
  PaintItemViewPlaceholderText(painter, view, text, icon);
}

void QtUtils::OpenURL(QWidget* parent, const QUrl& qurl)
{
  if (!QDesktopServices::openUrl(qurl))
  {
    QtUtils::AsyncMessageBox(parent, QMessageBox::Critical, u"Failed to open URL"_s,
                             QStringLiteral("Failed to open URL.\n\nThe URL was: %1").arg(qurl.toString()));
  }
}

void QtUtils::OpenURL(QWidget* parent, const std::string_view url)
{
  return OpenURL(parent, QUrl::fromEncoded(QByteArray(url.data(), static_cast<int>(url.length()))));
}

void QtUtils::OpenTextFileDialog(QWidget* parent, const QString& title, const std::string& path, Qt::TextFormat format,
                                 bool fixed_font)
{
  QDialog* const dialog = new QDialog(parent);
  dialog->setAttribute(Qt::WA_DeleteOnClose);
  dialog->setMinimumSize(700, 400);
  dialog->setWindowTitle(title);

  QVBoxLayout* const layout = new QVBoxLayout(dialog);
  QTextBrowser* const browser = new QTextBrowser(dialog);
  browser->setOpenExternalLinks(true);
  if (fixed_font)
    browser->setFont(QtHost::GetFixedFont());

  if (const std::optional<std::string> contents = FileSystem::ReadFileToString(path.c_str()))
  {
    const QString text = QString::fromStdString(*contents);
    switch (format)
    {
      case Qt::MarkdownText:
        browser->setMarkdown(text);
        break;
      case Qt::RichText:
        browser->setHtml(text);
        break;
      case Qt::PlainText:
        browser->setPlainText(text);
        break;
      case Qt::AutoText:
        browser->setText(text);
        break;
    }
  }
  else
  {
    browser->setPlainText(
      QCoreApplication::translate("QtUtils", "Could not read %1.").arg(QString::fromStdString(path)));
  }
  layout->addWidget(browser, 1);

  QDialogButtonBox* const buttons = new QDialogButtonBox(QDialogButtonBox::Ok, dialog);
  QObject::connect(buttons, &QDialogButtonBox::accepted, dialog, &QDialog::accept);
  layout->addWidget(buttons);
  dialog->open();
}

QString QtUtils::GetSaveFileName(QWidget* parent, const QString& title, const QString& dir, const QString& filter,
                                 QString* selected_filter)
{
  QString local_selected_filter;
  if (!selected_filter)
    selected_filter = &local_selected_filter;

  QString path = QDir::toNativeSeparators(QFileDialog::getSaveFileName(parent, title, dir, filter, selected_filter));
  if (path.isEmpty())
    return path;

  // Leave the name alone if it already has an extension from any of the filters, not only the selected one.
  // Wildcard (*.*) and exact name filters do not have an extension to match.
  static const QRegularExpression extension_regex(u"\\*(\\.\\w+)"_s);
  for (const QRegularExpressionMatch& match : extension_regex.globalMatch(filter))
  {
    if (path.endsWith(match.capturedView(1), Qt::CaseInsensitive))
      return path;
  }

  const QRegularExpressionMatch match = extension_regex.match(selected_filter->isEmpty() ? filter : *selected_filter);
  if (!match.hasMatch())
    return path;

  // The dialog only confirmed overwriting the name without the extension.
  path.append(match.capturedView(1));
  if (QFile::exists(path) &&
      MessageBoxQuestion(parent, title,
                         QCoreApplication::translate("QtUtils", "%1 already exists.\nDo you want to replace it?")
                           .arg(QFileInfo(path).fileName())) != QMessageBox::Yes)
  {
    return QString();
  }

  return path;
}

std::optional<unsigned> QtUtils::PromptForHexValue(QWidget* parent, const QString& title, const QString& label,
                                                   std::optional<unsigned> initial_value)
{
  const QString value_str =
    QInputDialog::getText(parent, title, label, QLineEdit::Normal,
                          initial_value.has_value() ? QString::asprintf("0x%08X", initial_value.value()) : QString())
      .trimmed();
  if (value_str.isEmpty())
    return std::nullopt;

  bool ok;
  uint value;
  if (value_str.startsWith("0x"))
    value = value_str.mid(2).toUInt(&ok, 16);
  else
    value = value_str.toUInt(&ok, 16);

  if (!ok)
  {
    MessageBoxCritical(
      parent, title,
      QCoreApplication::translate("DebuggerWindow", "Invalid value. It should be in hex (0x12345678 or 12345678)"));
    return std::nullopt;
  }

  return value;
}

QString QtUtils::StringViewToQString(std::string_view str)
{
  return str.empty() ? QString() : QString::fromUtf8(str.data(), str.size());
}

QUtf8StringView QtUtils::StringViewToQStringView(std::string_view str)
{
  return str.empty() ? QUtf8StringView() : QUtf8StringView(str.data(), static_cast<qsizetype>(str.size()));
}

QString QtUtils::NormalizeLineEndings(QString str)
{
  str.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
  str.replace(QChar('\r'), QChar('\n'));
  return str;
}

template<class T>
ALWAYS_INLINE static T QStringToSmallStringT(const QString& str)
{
  T ret;

#ifdef _WIN32
  // Cheeky way to avoid heap allocations.
  static_assert(sizeof(*str.utf16()) == sizeof(wchar_t));
  ret.assign(std::wstring_view(reinterpret_cast<const wchar_t*>(str.utf16()), str.length()));
#else
  const QByteArray utf8 = str.toUtf8();
  ret.assign(utf8.constData(), utf8.length());
#endif

  return ret;
}

TinyString QtUtils::QStringToTinyString(const QString& str)
{
  return QStringToSmallStringT<TinyString>(str);
}

SmallString QtUtils::QStringToSmallString(const QString& str)
{
  return QStringToSmallStringT<SmallString>(str);
}

void QtUtils::SetWidgetFontForInheritedSetting(QWidget* widget, bool inherited)
{
  if (widget->font().italic() != inherited)
  {
    QFont new_font(widget->font());
    new_font.setItalic(inherited);
    widget->setFont(new_font);
  }
}

void QtUtils::RepolishWidget(QWidget* widget)
{
  widget->style()->unpolish(widget);
  widget->style()->polish(widget);

  QEvent style_change(QEvent::StyleChange);
  QCoreApplication::sendEvent(widget, &style_change);
}

void QtUtils::BindLabelToSlider(QSlider* slider, QLabel* label, float range /*= 1.0f*/,
                                const QString& format /*= QStringLiteral()*/)
{
  if (format.isEmpty())
  {
    auto update_label = [label, range](int new_value) {
      label->setText(QString::number(static_cast<int>(new_value) / range));
    };
    update_label(slider->value());
    QObject::connect(slider, &QSlider::valueChanged, label, std::move(update_label));
  }
  else
  {
    auto update_label = [label, range, format](int new_value) {
      label->setText(format.arg(static_cast<int>(new_value) / range));
    };
    update_label(slider->value());
    QObject::connect(slider, &QSlider::valueChanged, label, std::move(update_label));
  }
}

void QtUtils::SetWindowResizeable(QWidget* widget, bool resizeable)
{
  if (QMainWindow* window = qobject_cast<QMainWindow*>(widget); window)
  {
    // update status bar grip if present
    if (QStatusBar* sb = window->statusBar(); sb)
      sb->setSizeGripEnabled(resizeable);
  }

  if ((widget->sizePolicy().horizontalPolicy() == QSizePolicy::Preferred) != resizeable)
  {
    if (resizeable)
    {
      // Min/max numbers come from uic.
      widget->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);
      widget->setMinimumSize(1, 1);
      widget->setMaximumSize(QWIDGETSIZE_MAX, QWIDGETSIZE_MAX);
    }
    else
    {
      widget->setFixedSize(widget->size());
      widget->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    }
  }
}

void QtUtils::ResizePotentiallyFixedSizeWindow(QWidget* widget, int width, int height)
{
  width = std::max(width, 1);
  height = std::max(height, 1);
  if (widget->sizePolicy().horizontalPolicy() == QSizePolicy::Fixed)
    widget->setFixedSize(width, height);

  widget->resize(width, height);
}

void QtUtils::SetMessageBoxStyle(QMessageBox* const dlg)
{
#ifdef __APPLE__
  // Can't have a stylesheet set even if it doesn't affect the widget.
  if (QtHost::HasGlobalStylesheet())
  {
    dlg->setStyleSheet("");
    dlg->setAttribute(Qt::WA_StyleSheet, false);
  }
#endif
}

QMessageBox::StandardButton QtUtils::MessageBoxIcon(QWidget* parent, QMessageBox::Icon icon, const QString& title,
                                                    const QString& text, QMessageBox::StandardButtons buttons,
                                                    QMessageBox::StandardButton defaultButton)
{
#ifndef __APPLE__
  QMessageBox msgbox(icon, title, text, buttons, parent);
#else
  QMessageBox msgbox(icon, QString(), title, buttons, parent);
  msgbox.setInformativeText(text);
#endif

  // NOTE: Must be application modal, otherwise will lock up on MacOS.
  SetMessageBoxStyle(&msgbox);
  msgbox.setWindowModality(Qt::ApplicationModal);
  msgbox.setDefaultButton(defaultButton);
  return static_cast<QMessageBox::StandardButton>(msgbox.exec());
}

QMessageBox* QtUtils::NewMessageBox(QWidget* parent, QMessageBox::Icon icon, const QString& title, const QString& text,
                                    QMessageBox::StandardButtons buttons, QMessageBox::StandardButton defaultButton,
                                    bool delete_on_close)
{
#ifndef __APPLE__
  QMessageBox* msgbox = new QMessageBox(icon, title, text, buttons, parent);
#else
  QMessageBox* msgbox = new QMessageBox(icon, QString(), title, buttons, parent);
  msgbox->setInformativeText(text);
#endif
  if (delete_on_close)
    msgbox->setAttribute(Qt::WA_DeleteOnClose);
  msgbox->setIcon(icon);
  SetMessageBoxStyle(msgbox);
  return msgbox;
}

void QtUtils::AsyncMessageBox(QWidget* parent, QMessageBox::Icon icon, const QString& title, const QString& text,
                              QMessageBox::StandardButtons button /*= QMessageBox::Ok*/)
{
  QMessageBox* msgbox = NewMessageBox(parent, icon, title, text, button, QMessageBox::NoButton, true);
  msgbox->open();
}

void QtUtils::StylePopupMenu(QMenu* menu)
{
  if (QtHost::HasGlobalStylesheet())
  {
    menu->setWindowFlags(menu->windowFlags() | Qt::NoDropShadowWindowHint | Qt::FramelessWindowHint);
    menu->setAttribute(Qt::WA_TranslucentBackground, true);
  }
  else
  {
    if (!(menu->windowFlags() & Qt::NoDropShadowWindowHint))
      return;

    menu->setWindowFlags(menu->windowFlags() & ~(Qt::NoDropShadowWindowHint | Qt::FramelessWindowHint));
    menu->setAttribute(Qt::WA_TranslucentBackground, false);
  }
}

void QtUtils::StyleChildMenus(QWidget* widget)
{
  for (QMenu* menu : widget->findChildren<QMenu*>())
    StylePopupMenu(menu);
}

QMenu* QtUtils::NewPopupMenu(QWidget* parent, bool delete_on_close /*= true*/)
{
  QMenu* menu = new QMenu(parent);
  if (QtHost::HasGlobalStylesheet())
  {
    menu->setWindowFlags(menu->windowFlags() | Qt::NoDropShadowWindowHint | Qt::FramelessWindowHint);
    menu->setAttribute(Qt::WA_TranslucentBackground, true);
  }

  if (delete_on_close)
    menu->setAttribute(Qt::WA_DeleteOnClose, true);

  return menu;
}

void QtUtils::PopupMenuBelowWidget(QMenu* menu, const QWidget* widget)
{
  menu->popup(widget->mapToGlobal(QPoint(0, widget->height())));
}

void QtUtils::SetLabelPixmapPathOrURL(QLabel* label, std::string_view path_or_url, bool ignore_if_invalid)
{
  // Bump the generation so any loads still in flight for this label are discarded.
  static constexpr const char* GENERATION_PROPERTY = "pixmapLoadGeneration";
  const qulonglong generation = label->property(GENERATION_PROPERTY).toULongLong() + 1;
  label->setProperty(GENERATION_PROPERTY, generation);

  if (!HTTPCache::IsHTTPURL(path_or_url))
  {
    const QPixmap pm(StringViewToQString(path_or_url));
    if (!pm.isNull() || !ignore_if_invalid)
      label->setPixmap(pm);

    return;
  }

  Host::QueueAsyncTask([label = QPointer(label), url = std::string(path_or_url), ignore_if_invalid,
                        dpr = label->devicePixelRatio(), generation]() mutable {
    static constexpr auto finish_load = [](std::span<const u8> data, const QPointer<QLabel>& label,
                                           std::string_view url, bool ignore_if_invalid, qreal dpr,
                                           qulonglong generation) {
      QImage image;
      const TinyString extension(Path::GetExtension(HTTPCache::GetURLFilename(url)));
      if (!data.empty() && image.loadFromData(data.data(), static_cast<int>(data.size()),
                                              extension.empty() ? nullptr : extension.c_str()))
      {
        image.setDevicePixelRatio(dpr);
      }
      else
      {
        ERROR_LOG("Failed to load pixmap for URL '{}'", url);
        if (ignore_if_invalid)
          return;
      }

      Host::RunOnUIThread([label, image = std::move(image), generation]() {
        if (label && label->property(GENERATION_PROPERTY).toULongLong() == generation)
          label->setPixmap(QPixmap::fromImage(image));
      });
    };

    Error error;
    const HTTPCache::LookupResult result =
      HTTPCache::LookupOrFetch(url, &error, [label, url, ignore_if_invalid, dpr, generation](std::span<const u8> data) {
        finish_load(data, label, url, ignore_if_invalid, dpr, generation);
      });
    if (result.status() == HTTPCache::LookupStatus::Hit)
    {
      finish_load(result->cspan(), label, url, ignore_if_invalid, dpr, generation);
    }
    else if (result.status() == HTTPCache::LookupStatus::Error)
    {
      ERROR_LOG("Failed to lookup pixmap for URL '{}': {}", url, error.GetDescription());
      finish_load({}, label, url, ignore_if_invalid, dpr, generation);
    }
  });
}

QMessageBox::StandardButton QtUtils::MessageBoxInformation(QWidget* parent, const QString& title, const QString& text,
                                                           QMessageBox::StandardButtons buttons,
                                                           QMessageBox::StandardButton defaultButton)
{
  return MessageBoxIcon(parent, QMessageBox::Information, title, text, buttons, defaultButton);
}

QMessageBox::StandardButton QtUtils::MessageBoxWarning(QWidget* parent, const QString& title, const QString& text,
                                                       QMessageBox::StandardButtons buttons,
                                                       QMessageBox::StandardButton defaultButton)
{
  return MessageBoxIcon(parent, QMessageBox::Warning, title, text, buttons, defaultButton);
}

QMessageBox::StandardButton QtUtils::MessageBoxCritical(QWidget* parent, const QString& title, const QString& text,
                                                        QMessageBox::StandardButtons buttons,
                                                        QMessageBox::StandardButton defaultButton)
{
  return MessageBoxIcon(parent, QMessageBox::Critical, title, text, buttons, defaultButton);
}

QMessageBox::StandardButton QtUtils::MessageBoxQuestion(QWidget* parent, const QString& title, const QString& text,
                                                        QMessageBox::StandardButtons buttons,
                                                        QMessageBox::StandardButton defaultButton)
{
  return MessageBoxIcon(parent, QMessageBox::Question, title, text, buttons, defaultButton);
}

QIcon QtUtils::GetIconForTranslationLanguage(std::string_view language_name)
{
  QString icon_path;

  if (!language_name.empty())
  {
    const QLatin1StringView qlanguage_name(language_name.data(), language_name.length());
    icon_path = QStringLiteral(":/icons/flags/%1.png").arg(qlanguage_name);
    if (!QFile::exists(icon_path))
    {
      // try without the suffix (e.g. es-es -> es)
      const qsizetype index = qlanguage_name.indexOf('-');
      if (index >= 0)
        icon_path = QStringLiteral(":/icons/flags/%1.png").arg(qlanguage_name.left(index));
    }
  }
  else
  {
    // no language specified, use the default icon
    icon_path = QStringLiteral(":/icons/applications-system.png");
  }

  return QIcon(icon_path);
}

QIcon QtUtils::GetIconForRegion(ConsoleRegion region)
{
  switch (region)
  {
    case ConsoleRegion::NTSC_J:
      return QIcon(QtHost::GetResourceQPath("images/flags/NTSC-J.svg", true));

    case ConsoleRegion::NTSC_U:
      return QIcon(QtHost::GetResourceQPath("images/flags/NTSC-U.svg", true));

    case ConsoleRegion::PAL:
      return QIcon(QtHost::GetResourceQPath("images/flags/PAL.svg", true));

    case ConsoleRegion::Auto:
      return QIcon(u":/icons/system-search.png"_s);

    default:
      return QIcon(u":/icons/monochrome/svg/file-unknow-line.svg"_s);
  }
}

QIcon QtUtils::GetIconForRegion(DiscRegion region)
{
  switch (region)
  {
    case DiscRegion::NTSC_J:
      return QIcon(QtHost::GetResourceQPath("images/flags/NTSC-J.svg", true));

    case DiscRegion::NTSC_U:
      return QIcon(QtHost::GetResourceQPath("images/flags/NTSC-U.svg", true));

    case DiscRegion::PAL:
      return QIcon(QtHost::GetResourceQPath("images/flags/PAL.svg", true));

    case DiscRegion::Other:
    case DiscRegion::NonPS1:
    default:
      return QIcon(u":/icons/monochrome/svg/file-unknow-line.svg"_s);
  }
}

QIcon QtUtils::GetIconForEntryType(GameList::EntryType type)
{
  switch (type)
  {
    case GameList::EntryType::Disc:
      return QIcon(u":/icons/monochrome/svg/disc-line.svg"_s);
    case GameList::EntryType::Playlist:
      return QIcon(u":/icons/monochrome/svg/play-list-2-line.svg"_s);
    case GameList::EntryType::DiscSet:
      return QIcon(u":/icons/monochrome/svg/multi-discs.svg"_s);
    case GameList::EntryType::PSF:
      return QIcon(u":/icons/monochrome/svg/file-music-line.svg"_s);
    case GameList::EntryType::AudioCD:
      return QIcon(u":/icons/monochrome/svg/disc-audio-line.svg"_s);
    case GameList::EntryType::PSExe:
    default:
      return QIcon(u":/icons/monochrome/svg/settings-3-line.svg"_s);
  }
}

QIcon QtUtils::GetIconForCompatibility(GameDatabase::CompatibilityRating rating)
{
  return QIcon(QtHost::GetResourceQPath(TinyString::from_format("images/star-{}.svg", static_cast<u32>(rating)), true));
}

QIcon QtUtils::GetIconForLanguage(std::string_view language_name)
{
  return QIcon(QtHost::GetResourceQPath(GameDatabase::GetLanguageFlagResourceName(language_name), true));
}

template<typename T>
static void ResizeSharpBilinearT(T& pm, int size, int base_size)
{
  // Sharp Bilinear scaling
  // First, scale the icon by the next largest integer size using nearest-neighbor...
  const int integer_icon_size = static_cast<int>(std::ceil(static_cast<float>(size) / base_size) * base_size);
  if (pm.width() != integer_icon_size || pm.height() != integer_icon_size)
    pm = pm.scaled(integer_icon_size, integer_icon_size, Qt::IgnoreAspectRatio, Qt::FastTransformation);

  // ...then scale down any remainder using bilinear interpolation.
  if ((integer_icon_size - size) > 0)
    pm = pm.scaled(size, size, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
}

void QtUtils::ResizeSharpBilinear(QPixmap& pm, int size, int base_size)
{
  ResizeSharpBilinearT(pm, size, base_size);
}

void QtUtils::ResizeSharpBilinear(QImage& pm, int size, int base_size)
{
  ResizeSharpBilinearT(pm, size, base_size);
}

QSize QtUtils::ApplyDevicePixelRatioToSize(const QSize& size, qreal device_pixel_ratio)
{
  return QSize(static_cast<int>(std::ceil(static_cast<qreal>(size.width()) * device_pixel_ratio)),
               static_cast<int>(std::ceil(static_cast<qreal>(size.height()) * device_pixel_ratio)));
}

QSize QtUtils::GetDeviceIndependentSize(const QSize& size, qreal device_pixel_ratio)
{
  return QSize(std::max(static_cast<int>(std::ceil(static_cast<qreal>(size.width()) / device_pixel_ratio)), 1),
               std::max(static_cast<int>(std::ceil(static_cast<qreal>(size.height()) / device_pixel_ratio)), 1));
}

void QtUtils::SaveWindowGeometry(QWidget* widget, bool auto_commit_changes /* = true */)
{
  SaveWindowGeometry(widget->metaObject()->className(), widget, auto_commit_changes);
}

void QtUtils::SaveWindowGeometry(std::string_view window_name, QWidget* widget, bool auto_commit_changes)
{
  // don't touch minimized/fullscreen windows
  if (widget->windowState() & (Qt::WindowMinimized | Qt::WindowFullScreen) || !widget->isVisible())
    return;

  // save the unmaximized geometry if maximized
  const bool maximized = (widget->windowState() & Qt::WindowMaximized);
  const QRect geometry = maximized ? widget->normalGeometry() : widget->geometry();

  const TinyString maxkey = TinyString::from_format("{}Maximized", window_name);
  const TinyString xkey = TinyString::from_format("{}X", window_name);
  const TinyString ykey = TinyString::from_format("{}Y", window_name);
  const TinyString wkey = TinyString::from_format("{}Width", window_name);
  const TinyString hkey = TinyString::from_format("{}Height", window_name);

  const auto lock = Core::GetSettingsLock();
  SettingsInterface* si = Core::GetBaseSettingsLayer();

  bool changed = false;
  if (si->GetBoolValue(WINDOW_GEOMETRY_CONFIG_SECTION, maxkey.c_str(), false) != maximized)
  {
    si->SetBoolValue(WINDOW_GEOMETRY_CONFIG_SECTION, maxkey.c_str(), maximized);
    changed = true;
  }

  if (si->GetIntValue(WINDOW_GEOMETRY_CONFIG_SECTION, xkey.c_str(), std::numeric_limits<s32>::min()) != geometry.x())
  {
    si->SetIntValue(WINDOW_GEOMETRY_CONFIG_SECTION, xkey.c_str(), geometry.x());
    changed = true;
  }

  if (si->GetIntValue(WINDOW_GEOMETRY_CONFIG_SECTION, ykey.c_str(), std::numeric_limits<s32>::min()) != geometry.y())
  {
    si->SetIntValue(WINDOW_GEOMETRY_CONFIG_SECTION, ykey.c_str(), geometry.y());
    changed = true;
  }

  // only save position if maxi

  if (si->GetIntValue(WINDOW_GEOMETRY_CONFIG_SECTION, wkey.c_str(), std::numeric_limits<s32>::min()) !=
      geometry.width())
  {
    si->SetIntValue(WINDOW_GEOMETRY_CONFIG_SECTION, wkey.c_str(), geometry.width());
    changed = true;
  }

  if (si->GetIntValue(WINDOW_GEOMETRY_CONFIG_SECTION, hkey.c_str(), std::numeric_limits<s32>::min()) !=
      geometry.height())
  {
    si->SetIntValue(WINDOW_GEOMETRY_CONFIG_SECTION, hkey.c_str(), geometry.height());
    changed = true;
  }

  if (changed && auto_commit_changes)
    Host::CommitBaseSettingChanges();
}

bool QtUtils::RestoreWindowGeometry(QWidget* widget)
{
  return RestoreWindowGeometry(widget->metaObject()->className(), widget);
}

bool QtUtils::RestoreWindowGeometry(std::string_view window_name, QWidget* widget)
{
  const auto lock = Core::GetSettingsLock();
  SettingsInterface* si = Core::GetBaseSettingsLayer();

  s32 x = 0, y = 0, w = 0, h = 0;
  const bool maximized = si->GetBoolValue(WINDOW_GEOMETRY_CONFIG_SECTION,
                                          TinyString::from_format("{}Maximized", window_name).c_str(), false);
  if (!si->FindIntValue(WINDOW_GEOMETRY_CONFIG_SECTION, TinyString::from_format("{}X", window_name).c_str(), &x) ||
      !si->FindIntValue(WINDOW_GEOMETRY_CONFIG_SECTION, TinyString::from_format("{}Y", window_name).c_str(), &y) ||
      !si->FindIntValue(WINDOW_GEOMETRY_CONFIG_SECTION, TinyString::from_format("{}Width", window_name).c_str(), &w) ||
      !si->FindIntValue(WINDOW_GEOMETRY_CONFIG_SECTION, TinyString::from_format("{}Height", window_name).c_str(), &h))
  {
    return TryMigrateWindowGeometry(si, window_name, widget);
  }

  // Ensure that the geometry is not off-screen. This is quite painful to do, but better than spawning the
  // window off-screen. It also won't work on Wankland, and apparently doesn't support multiple monitors
  // on X11, but who cares. I'm just going to disable the whole thing on Linux, because I don't want to
  // deal with people moaning that their window manager's behavior is causing positions to revert to the
  // primary monitor, so just yolo it and hope for the best....
#ifndef __linux__
  bool window_is_offscreen = true;
  for (const QScreen* screen : qApp->screens())
  {
    const QRect screen_geometry = screen->geometry();
    if (screen_geometry.contains(x, y))
    {
      window_is_offscreen = false;
      break;
    }
  }
  if (window_is_offscreen)
  {
    // If the window is off-screen, we will just center it on the primary screen.
    const QScreen* primary_screen = QGuiApplication::primaryScreen();
    if (primary_screen)
    {
      // Might be a different monitor, clamp to size.
      const QRect screen_geometry = primary_screen->availableGeometry();
      w = std::min(w, screen_geometry.width());
      h = std::min(h, screen_geometry.height());
      x = screen_geometry.x() + (screen_geometry.width() - w) / 2;
      y = screen_geometry.y() + (screen_geometry.height() - h) / 2;
    }

    WARNING_LOG("Saved window position for {} is off-screen, centering to primary screen ({},{} w={},h={})",
                window_name, x, y, w, h);
  }
#endif // __linux__

  widget->setGeometry(x, y, w, h);
  if (maximized)
    widget->setWindowState(widget->windowState() | Qt::WindowMaximized);

  return true;
}

void QtUtils::CenterWindowRelativeToParent(QWidget* window, const QWidget* parent_window)
{
  // la la la, this won't work on fucking wankland, I don't care, it'll appear in the top-left
  // corner of the screen or whatever, shit experience is shit

  const QRect& parent_geometry = (parent_window && parent_window->isVisible()) ?
                                   parent_window->geometry() :
                                   QGuiApplication::primaryScreen()->availableGeometry();
  const QPoint parent_center_pos = parent_geometry.center();

  QRect window_geometry = window->frameGeometry();
  window_geometry.moveCenter(parent_center_pos);

  // A window larger than its parent can end up with its title bar off the top or left of the screen, where it can't be
  // moved, resized or closed. Keep the frame's top-left corner on the screen.
  if (const QScreen* screen = QGuiApplication::screenAt(parent_center_pos))
  {
    const QRect screen_geometry = screen->availableGeometry();
    window_geometry.moveTo(std::max(window_geometry.x(), screen_geometry.x()),
                           std::max(window_geometry.y(), screen_geometry.y()));
  }

  // move() positions the frame, unlike setGeometry().
  window->move(window_geometry.topLeft());
}

void QtUtils::SetIsMaskForMonochromeMenuBarActionIcons(QMenu* const menu)
{
  const QList<QAction*> actions = menu->actions();
  for (QAction* const action : actions)
  {
    if (QMenu* const submenu = action->menu())
      SetIsMaskForMonochromeMenuBarActionIcons(submenu);

    QIcon icon = action->icon();
    if (icon.isNull())
      continue;

    // Skip icons that aren't monochrome.
    const QString icon_name = icon.name();
    if (!icon_name.startsWith(u":/icons/monochrome/"_s))
      continue;

    // Annoyingly this creates a new icon, we can't modify the existing icon.
    icon.setIsMask(true);
    action->setIcon(icon);
  }
}

void QtUtils::SetIsMaskForMonochromeMenuBarActionIcons(QMenuBar* const menubar)
{
  const QList<QAction*> actions = menubar->actions();
  for (QAction* const action : actions)
  {
    if (QMenu* const menu = action->menu())
      SetIsMaskForMonochromeMenuBarActionIcons(menu);
  }
}

bool QtUtils::TryMigrateWindowGeometry(SettingsInterface* si, std::string_view window_name, QWidget* widget)
{
  // can we migrate old configuration?
  const TinyString config_key = TinyString::from_format("{}Geometry", window_name);
  std::string_view config_value;
  if (!si->FindStringValue(WINDOW_GEOMETRY_CONFIG_SECTION, config_key.c_str(), &config_value))
    return false;

  widget->restoreGeometry(QByteArray::fromBase64(QByteArray::fromRawData(config_value.data(), config_value.size())));

  // make sure we're not loading a dodgy config which had fullscreen set...
  widget->setWindowState(widget->windowState() & ~(Qt::WindowFullScreen | Qt::WindowActive));

  // save the new values, delete the old key
  const bool maximized = (widget->windowState() & Qt::WindowMaximized);
  const QRect geometry = maximized ? widget->normalGeometry() : widget->geometry();
  si->SetIntValue(WINDOW_GEOMETRY_CONFIG_SECTION, TinyString::from_format("{}X", window_name).c_str(), geometry.x());
  si->SetIntValue(WINDOW_GEOMETRY_CONFIG_SECTION, TinyString::from_format("{}Y", window_name).c_str(), geometry.y());
  si->SetIntValue(WINDOW_GEOMETRY_CONFIG_SECTION, TinyString::from_format("{}Width", window_name).c_str(),
                  geometry.width());
  si->SetIntValue(WINDOW_GEOMETRY_CONFIG_SECTION, TinyString::from_format("{}Height", window_name).c_str(),
                  geometry.height());
  si->SetBoolValue(WINDOW_GEOMETRY_CONFIG_SECTION, TinyString::from_format("{}Maximized", window_name).c_str(),
                   maximized);
  si->DeleteValue(WINDOW_GEOMETRY_CONFIG_SECTION, config_key.c_str());
  Host::CommitBaseSettingChanges();
  return true;
}

std::optional<u32> QtUtils::KeyEventToCode(const QKeyEvent* ev)
{
  u32 scancode = ev->nativeScanCode();

#if defined(_WIN32)
  // According to https://github.com/nyanpasu64/qkeycode/blob/master/src/qkeycode/qkeycode.cpp#L151,
  // we need to convert the bit flag here.
  if (scancode & 0x100)
    scancode = (scancode - 0x100) | 0xe000;

#elif defined(__APPLE__)
#if 0
  // On macOS, Qt applies the Keypad modifier regardless of whether the arrow keys, or numpad was pressed.
  // The only way to differentiate between the keypad and the arrow keys is by the text.
  // Hopefully some keyboard layouts don't change the numpad positioning...
  Qt::KeyboardModifiers modifiers = ev->modifiers();
  if (modifiers & Qt::KeypadModifier && key >= Qt::Key_Insert && key <= Qt::Key_PageDown)
  {
    if (ev->text().isEmpty())
    {
      // Drop the modifier, because it's probably not actually a numpad push.
      modifiers &= ~Qt::KeypadModifier;
    }
  }
#endif

  // Stored in virtual key not scancode.
  if (scancode == 0)
    scancode = ev->nativeVirtualKey();

  // Undo Qt swapping of control/meta.
  // It also can't differentiate between left and right control/meta keys...
  const int qt_key = ev->key();
  switch (qt_key)
  {
    case Qt::Key_Shift:
      return static_cast<u32>(USBKeyCode::ShiftLeft);
    case Qt::Key_Meta:
      return static_cast<u32>(USBKeyCode::ControlLeft);
    case Qt::Key_Control:
      return static_cast<u32>(USBKeyCode::MetaLeft);
    case Qt::Key_Alt:
      return static_cast<u32>(USBKeyCode::AltLeft);
    case Qt::Key_CapsLock:
      return static_cast<u32>(USBKeyCode::CapsLock);
    default:
      break;
  }
#else

#endif

  return InputManager::ConvertHostNativeKeyCodeToKeyCode(scancode);
}
