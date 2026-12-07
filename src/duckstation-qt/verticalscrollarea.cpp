// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#include "verticalscrollarea.h"

#include <QtCore/QEvent>
#include <QtGui/QPalette>
#include <QtWidgets/QScrollBar>
#include <QtWidgets/QStyle>

#include "moc_verticalscrollarea.cpp"

VerticalScrollArea::VerticalScrollArea(QWidget* parent) : QScrollArea(parent)
{
  setFrameShape(QFrame::NoFrame);
  setWidgetResizable(true);
  setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
  viewport()->setBackgroundRole(QPalette::Window);

  // Only leave a gap between the page and the scroll bar while it's shown, so cards aren't drawn against it.
  connect(verticalScrollBar(), &QScrollBar::rangeChanged, this, [this](int min, int max) {
    setViewportMargins(0, 0, (max > min) ? style()->pixelMetric(QStyle::PM_LayoutHorizontalSpacing, nullptr, this) : 0,
                       0);
  });
}

VerticalScrollArea::VerticalScrollArea(QWidget* page, QWidget* parent) : VerticalScrollArea(parent)
{
  setWidget(page);
}

VerticalScrollArea::~VerticalScrollArea() = default;

bool VerticalScrollArea::event(QEvent* event)
{
  // The page isn't set yet at construction time when created from a .ui file, so set it up here.
  if (event->type() == QEvent::Polish)
  {
    if (QWidget* const page = widget())
    {
      page->setBackgroundRole(QPalette::Window);

      // Squash the page to the viewport width like a page outside a scroll area would be, rather than clipping it at
      // its minimum width, since there's no horizontal scroll bar.
      page->setMinimumWidth(1);
    }
  }

  return QScrollArea::event(event);
}
