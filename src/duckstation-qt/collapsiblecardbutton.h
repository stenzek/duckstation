// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#pragma once

#include <QtWidgets/QAbstractButton>

/// Card which spans the whole row, and expands or collapses a content widget when clicked. The content
/// widget must have a layout, and should be placed directly below the card, with the same width.
class CollapsibleCardButton final : public QAbstractButton
{
  Q_OBJECT

public:
  CollapsibleCardButton(const QString& title, const QString& description, QWidget* content, QWidget* parent);
  ~CollapsibleCardButton() override;

protected:
  void paintEvent(QPaintEvent* event) override;
};
