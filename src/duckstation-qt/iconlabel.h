// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#pragma once

#include <QtGui/QIcon>
#include <QtWidgets/QFrame>

/// Label that draws a small icon followed by a single line of text.
/// Monochrome icons follow the palette, so they do not need to be recreated when the theme changes.
class IconLabel : public QFrame
{
  Q_OBJECT

public:
  explicit IconLabel(QWidget* parent = nullptr);
  IconLabel(const QString& icon_path, const QString& text, QWidget* parent = nullptr);
  ~IconLabel() override;

  void setIcon(const QString& icon_path);
  void setIcon(const QIcon& icon);

  const QString& text() const { return m_text; }
  void setText(const QString& text);
  void clear();

  /// Reserves enough width for the sample text, so the widget doesn't resize as the text changes.
  void setMinimumTextWidth(const QString& sample_text);

  /// Styles the label with the theme's pill-label class.
  void setPill(bool enabled);

  QSize sizeHint() const override;
  QSize minimumSizeHint() const override;

protected:
  void paintEvent(QPaintEvent* event) override;

private:
  QIcon m_icon;
  QString m_text;
  QString m_minimum_width_text;
};
