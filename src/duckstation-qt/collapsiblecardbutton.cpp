// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#include "collapsiblecardbutton.h"

#include <QtCore/QPropertyAnimation>
#include <QtGui/QPainter>
#include <QtWidgets/QLabel>
#include <QtWidgets/QStyleOption>
#include <QtWidgets/QStylePainter>
#include <QtWidgets/QVBoxLayout>

#include "moc_collapsiblecardbutton.cpp"

using namespace Qt::StringLiterals;

CollapsibleCardButton::CollapsibleCardButton(const QString& title, const QString& description, QWidget* content,
                                             QWidget* parent)
  : QAbstractButton(parent)
{
  setProperty("class", u"card"_s);
  setAccessibleName(title);
  setAccessibleDescription(description);
  setCheckable(true);
  setIcon(QIcon(u":/icons/monochrome/svg/arrow-down-s-line.svg"_s));
  setCursor(Qt::PointingHandCursor);
  setFocusPolicy(Qt::TabFocus);
  setAttribute(Qt::WA_Hover);
  setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Minimum);

  // right margin leaves room for the chevron
  QVBoxLayout* const layout = new QVBoxLayout(this);
  layout->setContentsMargins(12, 12, 44, 12);
  layout->setSpacing(4);

  QLabel* const title_label = new QLabel(title, this);
  QFont title_font(title_label->font());
  title_font.setPixelSize(14);
  title_font.setBold(true);
  title_label->setFont(title_font);
  layout->addWidget(title_label);

  QLabel* const description_label = new QLabel(description, this);
  description_label->setWordWrap(true);
  description_label->setEnabled(false);
  layout->addWidget(description_label);

  content->hide();

  QPropertyAnimation* const animation = new QPropertyAnimation(content, "maximumHeight", this);
  animation->setDuration(300);
  animation->setEasingCurve(QEasingCurve::InOutCubic);

  connect(this, &QAbstractButton::toggled, content, [this, content, animation](bool expanded) {
    animation->stop();
    setIcon(QIcon(expanded ? u":/icons/monochrome/svg/arrow-up-s-line.svg"_s :
                             u":/icons/monochrome/svg/arrow-down-s-line.svg"_s));

    const int start_height = content->isHidden() ? 0 : content->height();
    content->setMaximumHeight(start_height);
    content->show();

    // keep the contents at their full size while animating, so they are clipped instead of squashed
    QLayout* const content_layout = content->layout();
    const int full_height = content_layout->hasHeightForWidth() ? content_layout->totalHeightForWidth(width()) :
                                                                  content_layout->totalSizeHint().height();
    content_layout->setEnabled(false);
    content_layout->setGeometry(QRect(0, 0, width(), full_height));

    animation->setStartValue(start_height);
    animation->setEndValue(expanded ? full_height : 0);
    animation->start();
  });
  connect(animation, &QPropertyAnimation::finished, content, [this, content]() {
    content->layout()->setEnabled(true);
    if (isChecked())
    {
      content->setMaximumHeight(QWIDGETSIZE_MAX);
      content->layout()->update();
    }
    else
    {
      content->hide();
    }
  });
}

CollapsibleCardButton::~CollapsibleCardButton() = default;

void CollapsibleCardButton::paintEvent(QPaintEvent* event)
{
  QStylePainter painter(this);
  QStyleOption option;
  option.initFrom(this);

  // card background from the theme
  painter.drawPrimitive(QStyle::PE_Widget, option);

  if (option.state.testFlag(QStyle::State_MouseOver) || hasFocus())
  {
    QColor hover_color = option.palette.windowText().color();
    hover_color.setAlpha(20);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(Qt::NoPen);
    painter.setBrush(hover_color);
    painter.drawRoundedRect(rect(), 8.0, 8.0);
  }

  icon().paint(&painter, QRect(width() - 36, (height() - 24) / 2, 24, 24));
}
