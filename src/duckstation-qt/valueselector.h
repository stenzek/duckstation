// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#pragma once

#include <QtWidgets/QWidget>

#include <optional>

class QComboBox;
class QPushButton;

/// Editable number combo with preset values, and decrease/increase buttons either side.
class ValueSelector : public QWidget
{
  Q_OBJECT

public:
  explicit ValueSelector(QWidget* parent = nullptr);
  ~ValueSelector() override;

  /// Typed and stepped values are clamped to this range.
  void setRange(int minimum, int maximum);

  /// Text displayed after values, a percent sign by default. Call before addPreset().
  void setSuffix(const QString& suffix);

  /// Amount the buttons step by. Values not a multiple of the step snap to the next multiple.
  void setStep(int step);

  /// Value the increase button moves to when the current value is outside the range (e.g. unlimited).
  void setStepOrigin(int value);

  /// Adds a preset to the dropdown. Values outside the range can only be selected from the dropdown, or by typing
  /// their text. When the value is selected, the text is shown instead of the number.
  void addPreset(int value, const QString& text = {});

  /// Adds a "Use Global Setting" entry for per-game settings, selected when the value is null. Call after addPreset().
  void setGlobalValue(int value);

  std::optional<int> value() const { return m_value; }
  int effectiveValue() const;

  /// Sets the value without emitting valueChanged().
  void setValue(std::optional<int> value);

Q_SIGNALS:
  void valueChanged(std::optional<int> value);

private:
  QString getValueText(int value) const;
  void onTextCommitted();
  void onStepClicked(int direction);
  void commitValue(std::optional<int> value);
  void updateDisplay();

  QPushButton* m_decrease;
  QComboBox* m_combo;
  QPushButton* m_increase;

  int m_minimum = 0;
  int m_maximum = 100;
  int m_step = 1;
  int m_step_origin = 100;

  QString m_suffix;

  std::optional<int> m_value;
  std::optional<int> m_global_value;
};
