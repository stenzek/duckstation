// SPDX-FileCopyrightText: 2019-2024 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#pragma once

#include <QtWidgets/QWidget>

#include "ui_consolesettingswidget.h"

class SettingsWindow;

class ConsoleSettingsWidget : public QWidget
{
  Q_OBJECT

public:
  explicit ConsoleSettingsWidget(SettingsWindow* dialog, QWidget* parent);
  ~ConsoleSettingsWidget();

private:
  void calculateCPUClockValue();

  void onFastBootChanged();
  void onExecutionModeChanged();
  void onEnableCPUClockSpeedControlChecked(int state);
  void onCPUClockSpeedEdited();
  void onCPUClockSpeedStepClicked(int direction);
  void setCPUClockSpeedPercent(u32 percent);
  u32 getCPUClockSpeedPercent() const;
  void updateCPUClockSpeedControls();

  Ui::ConsoleSettingsWidget m_ui;

  SettingsWindow* m_dialog;
};
