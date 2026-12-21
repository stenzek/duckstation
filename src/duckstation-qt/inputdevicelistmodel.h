// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#pragma once

#include "util/input_manager.h"

#include <QtCore/QAbstractListModel>
#include <QtCore/QList>
#include <QtCore/QString>
#include <QtGui/QIcon>

#include <string>

class InputDeviceListModel final : public QAbstractListModel
{
  Q_OBJECT

public:
  struct Device
  {
    InputBindingKey key;
    QString identifier;
    QString display_name;
  };

  struct Effect
  {
    InputBindingType type;
    InputBindingKey key;
    std::string name;
    std::string display_name;
  };

  using DeviceList = QList<Device>;
  using EffectList = QList<Effect>;

  explicit InputDeviceListModel(QObject* parent = nullptr);
  ~InputDeviceListModel() override;

  // Safe to access on UI thread.
  ALWAYS_INLINE const DeviceList& getDeviceList() const { return m_devices; }
  ALWAYS_INLINE const EffectList& getEffectList() const { return m_effects; }

  /// Returns the device name for the specified key, or an empty string if not found.
  QString getDeviceName(const InputBindingKey& key);

  /// Returns whether any effects are available for the specified type.
  bool hasEffectsOfType(InputBindingType type);

  int rowCount(const QModelIndex& parent = QModelIndex()) const override;
  QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;

  // NOTE: Should only be called on core thread.
  void enumerateDevices();

  void onDeviceConnected(const InputBindingKey& key, const QString& identifier, const QString& device_name,
                         const EffectList& effects);
  void onDeviceDisconnected(const InputBindingKey& key, const QString& identifier);

  static QIcon getIconForKey(const InputBindingKey& key);

private:
  void resetLists(const DeviceList& devices, const EffectList& motors);

  DeviceList m_devices;
  EffectList m_effects;
};
