// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#pragma once

#include <QtWidgets/QWidget>

#include "ui_linkexpansionsettingswidget.h"

class SettingsWindow;

class LinkExpansionSettingsWidget : public QWidget
{
  Q_OBJECT

public:
  LinkExpansionSettingsWidget(SettingsWindow* dialog, QWidget* parent);
  ~LinkExpansionSettingsWidget();

private:
  void onSIOLinkModeChanged();
  void onPIODeviceTypeChanged();
  void onPIOImagePathBrowseClicked();

  Ui::LinkExpansionSettingsWidget m_ui;

  SettingsWindow* m_dialog;
};
