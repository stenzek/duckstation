// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "iconlabel.h"

#include <QtGui/QPainter>
#include <QtWidgets/QStyle>

#include <algorithm>

#include "moc_iconlabel.cpp"

using namespace Qt::StringLiterals;

static constexpr int ICON_SIZE = 16;
static constexpr int ICON_SPACING = 6;

IconLabel::IconLabel(QWidget* parent) : QFrame(parent)
{
  setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
}

IconLabel::IconLabel(const QString& icon_path, const QString& text, QWidget* parent) : IconLabel(parent)
{
  m_icon = QIcon(icon_path);
  m_text = text;
}

IconLabel::~IconLabel() = default;

void IconLabel::setIcon(const QString& icon_path)
{
  setIcon(QIcon(icon_path));
}

void IconLabel::setIcon(const QIcon& icon)
{
  m_icon = icon;
  update();
}

void IconLabel::setText(const QString& text)
{
  if (m_text == text)
    return;

  m_text = text;
  updateGeometry();
  update();
}

void IconLabel::clear()
{
  setText(QString());
}

void IconLabel::setMinimumTextWidth(const QString& sample_text)
{
  m_minimum_width_text = sample_text;
  updateGeometry();
}

void IconLabel::setPill(bool enabled)
{
  setProperty("class", enabled ? QVariant(u"pill-label"_s) : QVariant());

  // Dynamic property changes need a re-polish for the stylesheet to pick them up.
  style()->unpolish(this);
  style()->polish(this);
  updateGeometry();
  update();
}

QSize IconLabel::sizeHint() const
{
  const QFontMetrics fm = fontMetrics();
  const int text_width = std::max(fm.horizontalAdvance(m_text), fm.horizontalAdvance(m_minimum_width_text));
  const QMargins margins = contentsMargins();
  return QSize(ICON_SIZE + (text_width > 0 ? (ICON_SPACING + text_width) : 0) + margins.left() + margins.right(),
               std::max(ICON_SIZE, fm.height()) + margins.top() + margins.bottom());
}

QSize IconLabel::minimumSizeHint() const
{
  return sizeHint();
}

void IconLabel::paintEvent(QPaintEvent* event)
{
  // Draws the stylesheet background/frame, if any.
  QFrame::paintEvent(event);

  QPainter painter(this);
  const QRect rc = contentsRect();
  const int icon_y = rc.top() + (rc.height() - ICON_SIZE) / 2;
  m_icon.paint(&painter, QRect(rc.left(), icon_y, ICON_SIZE, ICON_SIZE), Qt::AlignCenter,
               isEnabled() ? QIcon::Normal : QIcon::Disabled);

  if (!m_text.isEmpty())
  {
    const QRect text_rc = rc.adjusted(ICON_SIZE + ICON_SPACING, 0, 0, 0);
    style()->drawItemText(&painter, text_rc, Qt::AlignLeft | Qt::AlignVCenter, palette(), isEnabled(), m_text,
                          foregroundRole());
  }
}
