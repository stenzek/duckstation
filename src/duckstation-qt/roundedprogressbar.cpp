// SPDX-FileCopyrightText: 2019-2027 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#include "roundedprogressbar.h"

#include <QtGui/QPainterPath>
#include <QtGui/QPixmap>
#include <QtWidgets/QStyleOption>
#include <QtWidgets/QStylePainter>

#include <algorithm>

#include "moc_roundedprogressbar.cpp"

RoundedProgressBar::RoundedProgressBar(QWidget* parent) : QProgressBar(parent)
{
}

RoundedProgressBar::~RoundedProgressBar() = default;

void RoundedProgressBar::paintEvent(QPaintEvent* event)
{
  // Only set when the stylesheet has an accent-color for this widget.
  const bool has_accent_color = palette().isBrushSet(QPalette::Active, QPalette::Accent);
  if (!has_accent_color)
  {
    QProgressBar::paintEvent(event);
    return;
  }

  QStyleOptionProgressBar opt;
  initStyleOption(&opt);

  QStylePainter painter(this);
  painter.setRenderHint(QPainter::Antialiasing);

  const QRectF track_rect = rect();
  const qreal radius = std::min(4.0, track_rect.height() / 2.0);
  QPainterPath track_path;
  track_path.addRoundedRect(track_rect, radius, radius);
  painter.fillPath(track_path, opt.palette.color(backgroundRole()));

  // The style animates busy indicators when it draws them, and only stops when it next draws a regular bar.
  // So it always has to draw, but the result is only used for busy indicators, trimmed to the track's outline.
  QPixmap pixmap(size() * devicePixelRatio());
  pixmap.setDevicePixelRatio(devicePixelRatio());
  pixmap.fill(Qt::transparent);
  QPainter pixmap_painter(&pixmap);
  style()->drawControl(QStyle::CE_ProgressBarContents, &opt, &pixmap_painter, this);
  pixmap_painter.end();
  if (opt.minimum == opt.maximum)
  {
    painter.fillPath(track_path, QBrush(pixmap));
    return;
  }

  // The fill is the same shape as the track, slid in from the side and trimmed to the track's outline.
  // Progress is below the minimum when the bar has been reset.
  const double range = static_cast<double>(opt.maximum) - opt.minimum;
  const double fraction = std::max((static_cast<double>(opt.progress) - opt.minimum) / range, 0.0);
  const double empty_width = track_rect.width() * (1.0 - fraction);
  const double offset = (opt.direction == Qt::RightToLeft) ? empty_width : -empty_width;
  painter.fillPath(track_path.intersected(track_path.translated(offset, 0.0)), opt.palette.accent());

  if (opt.textVisible)
  {
    // The stylesheet's text-align isn't applied when drawing only the label.
    opt.textAlignment = Qt::AlignCenter;
    painter.drawControl(QStyle::CE_ProgressBarLabel, opt);
  }
}
