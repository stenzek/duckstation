// SPDX-FileCopyrightText: 2019-2027 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#pragma once

#include <QtWidgets/QProgressBar>

/// Progress bar which keeps its rounded corners at low values. Qt drops the border-radius of a stylesheet's ::chunk
/// when the filled part is narrower than both of its corners, leaving it square. The stylesheet has to provide the fill
/// color with accent-color, otherwise this is drawn as a regular QProgressBar.
class RoundedProgressBar final : public QProgressBar
{
  Q_OBJECT

public:
  explicit RoundedProgressBar(QWidget* parent = nullptr);
  ~RoundedProgressBar() override;

protected:
  void paintEvent(QPaintEvent* event) override;
};
