// SPDX-FileCopyrightText: 2019-2025 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#pragma once

#include <QtCore/QPropertyAnimation>
#include <QtWidgets/QAbstractButton>

/// Switch-style check box. If text is set, the whole widget is a clickable row, with a word-wrapped title, an optional
/// description below it, and the switch to the right of the text, or to the left with switchOnLeft.
class ToggleButton : public QAbstractButton
{
  Q_OBJECT
  Q_PROPERTY(int offset READ offset WRITE setOffset)
  Q_PROPERTY(bool tristate READ isTristate WRITE setTristate)
  Q_PROPERTY(QString description READ description WRITE setDescription)
  Q_PROPERTY(bool compact READ isCompact WRITE setCompact)
  Q_PROPERTY(bool switchOnLeft READ isSwitchOnLeft WRITE setSwitchOnLeft)

public:
  explicit ToggleButton(QWidget* parent = nullptr);
  ~ToggleButton() override;

  void setTristate(bool y = true);
  bool isTristate() const;

  Qt::CheckState checkState() const;
  void setCheckState(Qt::CheckState state);

  QString description() const;
  void setDescription(const QString& description);

  bool isCompact() const { return m_compact; }
  void setCompact(bool compact);

  bool isSwitchOnLeft() const;
  void setSwitchOnLeft(bool on_left);

  QSize sizeHint() const override;
  QSize minimumSizeHint() const override;
  bool hasHeightForWidth() const override;
  int heightForWidth(int width) const override;

Q_SIGNALS:
  void checkStateChanged(Qt::CheckState state);

protected:
  void checkStateSet() override;
  void nextCheckState() override;

  void paintEvent(QPaintEvent* event) override;
  void enterEvent(QEnterEvent* event) override;
  void leaveEvent(QEvent* event) override;
  void keyPressEvent(QKeyEvent* event) override;
  void showEvent(QShowEvent* event) override;
  void resizeEvent(QResizeEvent* event) override;

private:
  void animateToggle(Qt::CheckState state);
  void updateTogglePosition();
  int switchHeight() const { return m_compact ? 18 : 25; }
  int switchWidth() const { return switchHeight() * 2; }
  int textSpacing() const { return m_compact ? 6 : 10; }
  QRect switchRect() const;
  int titleHeight(int width) const;

  int offset() const;
  void setOffset(int value);

  QString m_description;
  int m_offset = 0;
  bool m_hovered = false;
  bool m_tristate = false;
  bool m_partially_checked = false;
  bool m_compact = false;
  bool m_switch_on_left = false;

  QPropertyAnimation m_offset_animation;
  QPropertyAnimation m_background_animation;
};
