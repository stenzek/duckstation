// SPDX-FileCopyrightText: 2019-2027 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#pragma once

#include "ui_coverimagedialog.h"

#include "common/types.h"

#include <QtCore/QByteArray>
#include <QtGui/QIcon>
#include <QtWidgets/QDialog>

#include <string>
#include <vector>

class QImage;
class QMimeData;

class Error;

class AsyncHTTPRequest;

namespace GameList {
struct Entry;
}

class CoverImageDialog final : public QDialog
{
  Q_OBJECT

public:
  CoverImageDialog(const GameList::Entry* entry, bool localized_titles, QWidget* parent);
  ~CoverImageDialog();

Q_SIGNALS:
  /// Emitted when the cover file is written or removed.
  void coverChanged();

protected:
  void dragEnterEvent(QDragEnterEvent* event) override;
  void dragLeaveEvent(QDragLeaveEvent* event) override;
  void dropEvent(QDropEvent* event) override;
  bool eventFilter(QObject* watched, QEvent* event) override;

private:
  void loadCurrentCover();
  void setPreview(const QImage& image);
  void setDragActive(bool active);
  void updateState();
  void showError(const QString& message);

  void setNewImageFromMimeData(const QMimeData* md);
  void setNewImageFromFile(const QString& path);
  void setNewImageFromData(const QByteArray& image_data);
  void setNewImage(const QImage& image, const QByteArray& image_data, const char* extension);

  void startDownload(std::string url);
  void cancelDownload();
  void onDownloadComplete(s32 status_code, const std::string& error_message, const std::vector<u8>& data);

  void onBrowseClicked();
  void onPasteTriggered();
  void onRemoveClicked();
  void onOpenDirectoryClicked();
  void onSaveClicked();

  bool writeNewCover(Error* error);

  Ui::CoverImageDialog m_ui;
  QIcon m_placeholder_icon;
  QSize m_image_size; // empty if there is no image
  bool m_drag_active = false;
  bool m_remove_cover = false;

  std::string m_entry_path;
  std::string m_cover_path; // empty if there is no cover

  // Changes to make when saving.
  QByteArray m_new_data;
  const char* m_new_extension = nullptr;

  AsyncHTTPRequest* m_download_request = nullptr;
};
