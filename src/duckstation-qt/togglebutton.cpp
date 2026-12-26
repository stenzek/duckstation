// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#include "togglebutton.h"

#include <QtGui/QKeyEvent>
#include <QtGui/QPainter>
#include <QtGui/QPainterPath>
#include <QtWidgets/QStyleOption>

#include "moc_togglebutton.cpp"

static constexpr int TITLE_FLAGS = Qt::TextWordWrap | Qt::TextShowMnemonic;

ToggleButton::ToggleButton(QWidget* parent) : QAbstractButton(parent), m_offset_animation(this, "offset")
{
  setCheckable(true);
  setCursor(Qt::PointingHandCursor);
  setFocusPolicy(Qt::StrongFocus);
  setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);

  // Color of the unchecked track, which stylesheets can override with background-color.
  setBackgroundRole(QPalette::Dark);

  m_offset_animation.setDuration(150);
  m_offset_animation.setEasingCurve(QEasingCurve::OutCubic);
}

ToggleButton::~ToggleButton() = default;

void ToggleButton::setTristate(bool y /*= true*/)
{
  m_tristate = y;
}

bool ToggleButton::isTristate() const
{
  return m_tristate;
}

Qt::CheckState ToggleButton::checkState() const
{
  return m_partially_checked ? Qt::PartiallyChecked : (isChecked() ? Qt::Checked : Qt::Unchecked);
}

void ToggleButton::setCheckState(Qt::CheckState state)
{
  if (state == checkState())
    return;

  if (m_tristate)
  {
    // prevent checkStateSet() from doing anything
    const bool was_checked = isChecked();
    const bool was_blocked = blockSignals(true);

    if (state != Qt::PartiallyChecked)
    {
      m_partially_checked = false;
      setChecked(state != Qt::Unchecked);
    }
    else
    {
      setChecked(false);
      m_partially_checked = true;
    }

    blockSignals(was_blocked);
    animateToggle(state);
    if (isChecked() != was_checked)
      emit toggled(isChecked());
    emit checkStateChanged(state);
  }
  else
  {
    setChecked(state != Qt::Unchecked);
  }

  update();
}

QString ToggleButton::description() const
{
  return m_description;
}

void ToggleButton::setDescription(const QString& description)
{
  m_description = description;
  updateGeometry();
  update();
}

void ToggleButton::setCompact(bool compact)
{
  m_compact = compact;
  updateTogglePosition();
  updateGeometry();
}

bool ToggleButton::isSwitchOnLeft() const
{
  return m_switch_on_left;
}

void ToggleButton::setSwitchOnLeft(bool on_left)
{
  m_switch_on_left = on_left;
  updateGeometry();
  update();
}

QSize ToggleButton::sizeHint() const
{
  if (text().isEmpty())
    return QSize(switchWidth(), switchHeight());

  const QFontMetrics fm = fontMetrics();
  const int title_width = fm.size(Qt::TextShowMnemonic, text()).width() + textSpacing() + switchWidth();
  const int description_width =
    fm.horizontalAdvance(m_description) + (m_switch_on_left ? (switchWidth() + textSpacing()) : 0);
  const int width = std::max(title_width, description_width);
  return QSize(width, heightForWidth(width));
}

QSize ToggleButton::minimumSizeHint() const
{
  if (text().isEmpty())
    return sizeHint();

  // The title can wrap down to its longest word, the description does not wrap.
  const QFontMetrics fm = fontMetrics();
  const int title_width =
    fm.boundingRect(QRect(0, 0, 1, QWIDGETSIZE_MAX), TITLE_FLAGS, text()).width() + textSpacing() + switchWidth();
  const int description_width =
    fm.horizontalAdvance(m_description) + (m_switch_on_left ? (switchWidth() + textSpacing()) : 0);
  return QSize(std::max(title_width, description_width), sizeHint().height());
}

bool ToggleButton::hasHeightForWidth() const
{
  return !text().isEmpty();
}

int ToggleButton::heightForWidth(int width) const
{
  return titleHeight(width) + (m_description.isEmpty() ? 0 : fontMetrics().height());
}

int ToggleButton::titleHeight(int width) const
{
  const QRect available(0, 0, width - switchWidth() - textSpacing(), QWIDGETSIZE_MAX);
  return std::max(switchHeight(), fontMetrics().boundingRect(available, TITLE_FLAGS, text()).height());
}

QRect ToggleButton::switchRect() const
{
  const int x = m_switch_on_left ? 0 : (width() - switchWidth());
  return QStyle::visualRect(layoutDirection(), rect(), QRect(x, 0, switchWidth(), switchHeight()));
}

void ToggleButton::showEvent(QShowEvent* event)
{
  QAbstractButton::showEvent(event);

  // Make sure the toggle position matches the current state when first shown
  updateTogglePosition();
}

void ToggleButton::resizeEvent(QResizeEvent* event)
{
  QAbstractButton::resizeEvent(event);

  // Update position when resized since it depends on widget dimensions
  updateTogglePosition();
}

void ToggleButton::updateTogglePosition()
{
  // Immediately set the toggle to the correct position without animation
  if (width() > 0)
  {
    const QRect switch_rect = switchRect();
    const int travel = switch_rect.width() - switch_rect.height();

    m_offset_animation.stop();
    if (m_partially_checked)
      m_offset = travel / 2;
    else
      m_offset = isChecked() ? travel : 0;
    update();
  }
}

void ToggleButton::paintEvent(QPaintEvent* event)
{
  Q_UNUSED(event);

  QPainter painter(this);
  painter.setRenderHint(QPainter::Antialiasing);

  QStyleOption opt;
  opt.initFrom(this);

  // Get colors from the current style, the same as what QSlider uses for its groove and filled part.
  const QColor off_color = opt.palette.color(backgroundRole());
  QColor background_color = m_partially_checked ? opt.palette.base().color().lighter(150) :
                                                  (isChecked() ? opt.palette.highlight().color() : off_color);

  if (!isEnabled())
    background_color = off_color;
  else if (m_hovered || hasFocus())
    background_color = background_color.lighter(120);

  // Track colors vary a lot between themes, so pick a thumb which stands out against it.
  QColor thumb_color = (qGray(background_color.rgb()) > 150) ? QColor(32, 32, 32) : QColor(Qt::white);
  if (!isEnabled())
    thumb_color.setAlpha(100);

  // Draw background
  constexpr int track_margin = 1;
  const QRect switch_rect = switchRect();
  const int track_width = switch_rect.width() - (track_margin * 2);
  const int track_height = switch_rect.height() - (track_margin * 2);
  const int corner_radius = track_height / 2;

  QPainterPath path;
  path.addRoundedRect(switch_rect.x() + track_margin, switch_rect.y() + track_margin, track_width, track_height,
                      corner_radius, corner_radius);

  painter.fillPath(path, background_color);

  // Draw thumb
  constexpr int thumb_margin = 2;
  const int thumb_size = track_height - (thumb_margin * 2);
  const int thumb_x = switch_rect.x() + m_offset + track_margin + thumb_margin;
  const int thumb_y = switch_rect.y() + track_margin + thumb_margin;

  QPainterPath thumbPath;
  thumbPath.addEllipse(thumb_x, thumb_y, thumb_size, thumb_size);

  painter.fillPath(thumbPath, thumb_color);

  // Text goes beside the switch, the description only needs to be indented when the switch is on the left.
  const int text_x = m_switch_on_left ? (switchWidth() + textSpacing()) : 0;
  const int title_height = titleHeight(width());
  painter.setPen(opt.palette.windowText().color());
  painter.drawText(QStyle::visualRect(layoutDirection(), rect(),
                                      QRect(text_x, 0, width() - switchWidth() - textSpacing(), title_height)),
                   Qt::AlignLeft | Qt::AlignVCenter | TITLE_FLAGS, text());

  painter.setOpacity(0.7);
  painter.drawText(QStyle::visualRect(layoutDirection(), rect(),
                                      QRect(text_x, title_height, width() - text_x, fontMetrics().height())),
                   Qt::AlignLeft | Qt::AlignVCenter, m_description);
}

void ToggleButton::enterEvent(QEnterEvent* event)
{
  Q_UNUSED(event);
  m_hovered = true;
  update();
}

void ToggleButton::leaveEvent(QEvent* event)
{
  Q_UNUSED(event);
  m_hovered = false;
  update();
}

void ToggleButton::checkStateSet()
{
  QAbstractButton::checkStateSet();
  const Qt::CheckState new_state = isChecked() ? Qt::Checked : Qt::Unchecked;

  // isChecked() has already changed by this point, so the comparison below only catches leaving the partial state.
  animateToggle(new_state);

  if (checkState() != new_state)
  {
    m_partially_checked = false;
    emit checkStateChanged(new_state);
  }
}

void ToggleButton::animateToggle(Qt::CheckState state)
{
  m_offset_animation.stop();
  m_offset_animation.setStartValue(m_offset);

  const QRect switch_rect = switchRect();
  const int travel = switch_rect.width() - switch_rect.height();
  const int end_value = ((state == Qt::PartiallyChecked) ? (travel / 2) : ((state == Qt::Checked) ? travel : 0));
  m_offset_animation.setEndValue(end_value);
  m_offset_animation.start();
}

void ToggleButton::nextCheckState()
{
  if (m_tristate)
  {
    if (m_partially_checked)
      setCheckState(Qt::Checked);
    else if (isChecked())
      setCheckState(Qt::Unchecked);
    else
      setCheckState(Qt::PartiallyChecked);

    return;
  }

  QAbstractButton::nextCheckState();
  emit checkStateChanged(checkState());
  animateToggle(checkState());
  update();
}

void ToggleButton::keyPressEvent(QKeyEvent* event)
{
  if (event->key() == Qt::Key_Space || event->key() == Qt::Key_Return)
  {
    // Holding the key down shouldn't keep toggling the state.
    if (!event->isAutoRepeat())
      nextCheckState();

    event->accept();
  }
  else
  {
    QAbstractButton::keyPressEvent(event);
  }
}

int ToggleButton::offset() const
{
  return m_offset;
}

void ToggleButton::setOffset(int value)
{
  m_offset = value;
  update();
}
