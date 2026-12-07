// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#pragma once

#include <QtWidgets/QScrollArea>

/// Wraps a page in a frame-less scroll area that shows a vertical scroll bar only when the page doesn't fit,
/// leaving a gap between the page and the scroll bar while it's shown.
class VerticalScrollArea final : public QScrollArea
{
  Q_OBJECT

public:
  explicit VerticalScrollArea(QWidget* parent = nullptr);
  VerticalScrollArea(QWidget* page, QWidget* parent);
  ~VerticalScrollArea();

protected:
  bool event(QEvent* event) override;
};
