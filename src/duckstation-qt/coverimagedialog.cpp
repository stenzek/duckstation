// SPDX-FileCopyrightText: 2019-2027 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#include "coverimagedialog.h"
#include "asynchttprequest.h"
#include "qtutils.h"

#include "core/game_list.h"
#include "core/settings.h"

#include "util/http_cache.h"
#include "util/http_downloader.h"

#include "common/error.h"
#include "common/file_system.h"
#include "common/path.h"

#include "IconsEmoji.h"

#include <QtCore/QBuffer>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QMimeData>
#include <QtCore/QUrl>
#include <QtGui/QClipboard>
#include <QtGui/QDragEnterEvent>
#include <QtGui/QDropEvent>
#include <QtGui/QGuiApplication>
#include <QtGui/QImage>
#include <QtGui/QImageReader>
#include <QtGui/QShortcut>
#include <QtWidgets/QFileDialog>

#include "moc_coverimagedialog.cpp"

using namespace Qt::StringLiterals;

CoverImageDialog::CoverImageDialog(const GameList::Entry* entry, bool localized_titles, QWidget* parent)
  : QDialog(parent), m_placeholder_icon(u":/icons/monochrome/svg/image-line.svg"_s), m_entry_path(entry->path)
{
  m_ui.setupUi(this);
  setAcceptDrops(true);
  m_ui.preview->installEventFilter(this);
  m_ui.details->setForegroundRole(QPalette::PlaceholderText);
  setWindowTitle(tr("Cover Image - %1").arg(QtUtils::StringViewToQString(entry->GetDisplayTitle(localized_titles))));

  connect(m_ui.browse, &QPushButton::clicked, this, &CoverImageDialog::onBrowseClicked);
  connect(m_ui.paste, &QPushButton::clicked, this, &CoverImageDialog::onPasteTriggered);
  connect(m_ui.remove, &QPushButton::clicked, this, &CoverImageDialog::onRemoveClicked);
  connect(m_ui.openDirectory, &QPushButton::clicked, this, &CoverImageDialog::onOpenDirectoryClicked);
  connect(m_ui.save, &QPushButton::clicked, this, &CoverImageDialog::onSaveClicked);
  connect(m_ui.cancel, &QPushButton::clicked, this, &CoverImageDialog::reject);
  connect(new QShortcut(QKeySequence::Paste, this), &QShortcut::activated, this, &CoverImageDialog::onPasteTriggered);

  loadCurrentCover();
}

CoverImageDialog::~CoverImageDialog()
{
  cancelDownload();
}

void CoverImageDialog::loadCurrentCover()
{
  m_cover_path = {};
  m_new_data = {};
  m_new_extension = nullptr;
  m_remove_cover = false;

  {
    const auto lock = GameList::GetLock();
    const GameList::Entry* entry = GameList::GetEntryForPath(m_entry_path);
    if (entry)
      m_cover_path = GameList::GetCoverImagePathForEntry(entry);
  }

  const QString path = QString::fromStdString(m_cover_path);
  setPreview(path.isEmpty() ? QImage() : QImage(path));
  updateState();
}

void CoverImageDialog::setPreview(const QImage& image)
{
  m_image_size = image.size();
  if (image.isNull())
  {
    // Placeholder is drawn in eventFilter().
    m_ui.preview->clear();
    return;
  }

  const qreal dpr = devicePixelRatio();
  QPixmap pixmap = QPixmap::fromImage(image.scaled(QtUtils::ApplyDevicePixelRatioToSize(m_ui.preview->size(), dpr),
                                                   Qt::KeepAspectRatio, Qt::SmoothTransformation));
  pixmap.setDevicePixelRatio(dpr);
  m_ui.preview->setPixmap(pixmap);
}

void CoverImageDialog::setDragActive(bool active)
{
  m_drag_active = active;
  m_ui.preview->update();
}

void CoverImageDialog::updateState()
{
  const bool has_changes = (m_remove_cover || !m_new_data.isEmpty());

  QStringList details;
  if (!m_cover_path.empty() && !has_changes)
  {
    const QString filename = QtUtils::StringViewToQString(Path::GetFileName(m_cover_path));
    details.append(m_ui.details->fontMetrics().elidedText(filename, Qt::ElideMiddle, m_ui.preview->width() * 2 / 3));
  }
  if (!m_image_size.isEmpty())
    details.append(tr("%1 x %2").arg(m_image_size.width()).arg(m_image_size.height()));
  if (m_download_request)
    details.append(tr("Downloading..."));
  else if (has_changes)
    details.append(tr("Not saved"));

  m_ui.details->setText(details.isEmpty() ? tr("No cover image") :
                                            details.join(QString::fromUtf8(" " ICON_EMOJI_MIDDLE_DOT " ")));

  m_ui.remove->setEnabled(!m_cover_path.empty() && !m_remove_cover);
  m_ui.save->setEnabled(has_changes && !m_download_request);
}

void CoverImageDialog::showError(const QString& message)
{
  QtUtils::AsyncMessageBox(this, QMessageBox::Critical, tr("Cover Image Error"), message);
}

void CoverImageDialog::dragEnterEvent(QDragEnterEvent* event)
{
  const QMimeData* const md = event->mimeData();
  if (md->hasImage() || md->urls().size() == 1)
  {
    event->acceptProposedAction();
    setDragActive(true);
  }
}

void CoverImageDialog::dragLeaveEvent(QDragLeaveEvent* event)
{
  setDragActive(false);
}

bool CoverImageDialog::eventFilter(QObject* watched, QEvent* event)
{
  if (watched != m_ui.preview || event->type() != QEvent::Paint)
    return QDialog::eventFilter(watched, event);

  // The label draws the image, but show the drop area in its place while dragging.
  const bool has_image = !m_image_size.isEmpty();
  if (has_image && !m_drag_active)
    return false;

  QtUtils::PaintPlaceholderTextWithBorder(m_ui.preview, tr("Drop or paste an image here."), &m_placeholder_icon,
                                          m_drag_active);
  return true;
}

void CoverImageDialog::dropEvent(QDropEvent* event)
{
  setDragActive(false);
  event->acceptProposedAction();
  setNewImageFromMimeData(event->mimeData());
}

void CoverImageDialog::setNewImageFromMimeData(const QMimeData* md)
{
  const QList<QUrl> urls = md->urls();
  const QUrl url = (urls.size() == 1) ? urls.front() : QUrl();
  if (url.isLocalFile())
  {
    setNewImageFromFile(url.toLocalFile());
    return;
  }

  if (md->hasImage())
  {
    const QImage image = qvariant_cast<QImage>(md->imageData());
    if (!image.isNull())
    {
      setNewImage(image, {}, nullptr);
      return;
    }
  }

  std::string url_string = url.toString(QUrl::FullyEncoded).toStdString();
  if (HTTPCache::IsHTTPURL(url_string))
  {
    startDownload(std::move(url_string));
    return;
  }

  showError(tr("No image was found."));
}

void CoverImageDialog::setNewImageFromFile(const QString& path)
{
  QFile file(path);
  if (!file.open(QIODevice::ReadOnly))
  {
    showError(tr("Failed to open '%1': %2").arg(QDir::toNativeSeparators(path)).arg(file.errorString()));
    return;
  }

  setNewImageFromData(file.readAll());
}

void CoverImageDialog::setNewImageFromData(const QByteArray& image_data)
{
  QBuffer buffer;
  buffer.setData(image_data);
  buffer.open(QIODevice::ReadOnly);

  // Use the format of the data, not the filename, since either can be wrong for images from the web.
  QImageReader reader(&buffer);
  const QByteArray format = reader.format();
  const QImage image = reader.read();
  if (image.isNull())
  {
    showError(tr("The file is not a supported image."));
    return;
  }

  if (format == "jpeg")
    setNewImage(image, image_data, "jpg");
  else if (format == "png")
    setNewImage(image, image_data, "png");
  else if (format == "webp")
    setNewImage(image, image_data, "webp");
  else
    setNewImage(image, {}, nullptr);
}

void CoverImageDialog::setNewImage(const QImage& image, const QByteArray& image_data, const char* extension)
{
  cancelDownload();

  m_new_data = image_data;
  m_new_extension = extension;
  m_remove_cover = false;

  // Images without data in a format which can be used for covers are saved as PNG.
  if (m_new_data.isEmpty())
  {
    QBuffer buffer(&m_new_data);
    buffer.open(QIODevice::WriteOnly);
    image.save(&buffer, "PNG");
    m_new_extension = "png";
  }

  setPreview(image);
  updateState();
}

void CoverImageDialog::startDownload(std::string url)
{
  cancelDownload();

  m_download_request = new AsyncHTTPRequest();
  connect(m_download_request, &AsyncHTTPRequest::requestComplete, this,
          [this](s32 status_code, const std::string& error_message, const std::string& content_type,
                 const std::vector<u8>& image_data) { onDownloadComplete(status_code, error_message, image_data); });
  m_download_request->get(std::move(url), this);
  updateState();
}

void CoverImageDialog::cancelDownload()
{
  if (!m_download_request)
    return;

  // The request deletes itself once it has been cancelled.
  m_download_request->disconnect(this);
  m_download_request = nullptr;
  HTTPDownloader::CancelRequestsForOwnerAsync(this);
}

void CoverImageDialog::onDownloadComplete(s32 status_code, const std::string& error_message,
                                          const std::vector<u8>& image_data)
{
  m_download_request = nullptr;
  updateState();

  if (status_code != HTTPDownloader::HTTP_STATUS_OK)
  {
    showError(
      tr("Failed to download image: %1")
        .arg(error_message.empty() ? tr("HTTP status %1").arg(status_code) : QString::fromStdString(error_message)));
    return;
  }

  setNewImageFromData(
    QByteArray(reinterpret_cast<const char*>(image_data.data()), static_cast<qsizetype>(image_data.size())));
}

void CoverImageDialog::onBrowseClicked()
{
  const QString path =
    QFileDialog::getOpenFileName(this, tr("Select Cover Image"), QString(), tr("Images (*.jpg *.jpeg *.png *.webp)"));
  if (!path.isEmpty())
    setNewImageFromFile(path);
}

void CoverImageDialog::onPasteTriggered()
{
  const QMimeData* const md = QGuiApplication::clipboard()->mimeData();
  if (md)
    setNewImageFromMimeData(md);
}

void CoverImageDialog::onRemoveClicked()
{
  cancelDownload();

  m_new_data = {};
  m_new_extension = nullptr;
  m_remove_cover = true;

  setPreview(QImage());
  updateState();
}

void CoverImageDialog::onOpenDirectoryClicked()
{
  QtUtils::OpenURL(this, QUrl::fromLocalFile(QString::fromStdString(EmuFolders::Covers)));
}

void CoverImageDialog::onSaveClicked()
{
  Error error;

  if (!m_remove_cover)
  {
    if (!writeNewCover(&error))
    {
      showError(tr("Failed to save cover: %1").arg(QString::fromStdString(error.GetDescription())));
      return;
    }

    accept();
    return;
  }

  if (!FileSystem::DeleteFile(m_cover_path.c_str(), &error))
  {
    showError(tr("Failed to remove cover: %1").arg(QString::fromStdString(error.GetDescription())));
    return;
  }

  emit coverChanged();

  // There can be another cover with a different name, in which case it's now being used.
  loadCurrentCover();
  if (m_cover_path.empty())
    accept();
}

bool CoverImageDialog::writeNewCover(Error* error)
{
  std::string old_path, new_path;
  {
    const auto lock = GameList::GetLock();
    const GameList::Entry* entry = GameList::GetEntryForPath(m_entry_path);
    if (!entry)
    {
      Error::SetStringView(error, "Game is no longer in the game list.");
      return false;
    }

    const std::string filename = std::string("cover.") + m_new_extension;
    old_path = GameList::GetCoverImagePathForEntry(entry);
    new_path = GameList::GetNewCoverImagePathForEntry(entry, filename.c_str(), false);
  }

  if (!FileSystem::WriteAtomicRenamedFile(new_path, m_new_data.constData(), static_cast<size_t>(m_new_data.size()),
                                          error))
  {
    return false;
  }

  const bool result = (old_path.empty() || old_path == new_path || FileSystem::DeleteFile(old_path.c_str(), error));
  emit coverChanged();
  return result;
}
