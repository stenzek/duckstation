// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#pragma once

#include "percentselector.h"
#include "qthost.h"
#include "qtutils.h"
#include "togglebutton.h"

#include "core/core.h"
#include "core/host.h"
#include "core/settings.h"

#include "common/assert.h"
#include "common/file_system.h"
#include "common/path.h"
#include "common/settings_interface.h"
#include "common/small_string.h"

#include <QtCore/QSignalBlocker>
#include <QtCore/QtCore>
#include <QtGui/QAction>
#include <QtGui/QActionGroup>
#include <QtWidgets/QAbstractButton>
#include <QtWidgets/QCheckBox>
#include <QtWidgets/QComboBox>
#include <QtWidgets/QDoubleSpinBox>
#include <QtWidgets/QFileDialog>
#include <QtWidgets/QLabel>
#include <QtWidgets/QLineEdit>
#include <QtWidgets/QMenu>
#include <QtWidgets/QSlider>
#include <QtWidgets/QSpinBox>

#include <memory>
#include <optional>
#include <span>
#include <type_traits>

namespace SettingWidgetBinder {

using namespace Qt::StringLiterals;

inline constexpr const char* NULLABLE_PROPERTY = "SettingWidgetBinder_isNullable";
inline constexpr const char* IS_NULL_PROPERTY = "SettingWidgetBinder_isNull";
inline constexpr const char* GLOBAL_VALUE_PROPERTY = "SettingWidgetBinder_globalValue";

template<typename T>
struct SettingAccessor
{
  static void addOption(T* widget, const char* value_name);
  static void addOption(T* widget, const char* value_name, const QIcon& icon);

  static bool getBoolValue(const T* widget);
  static void setBoolValue(T* widget, bool value);
  static void makeNullableBool(T* widget, bool globalValue);
  static std::optional<bool> getNullableBoolValue(const T* widget);
  static void setNullableBoolValue(T* widget, std::optional<bool> value);

  static int getIntValue(const T* widget);
  static void setIntValue(T* widget, bool nullable, int value);
  static void makeNullableInt(T* widget, int globalValue);
  static std::optional<int> getNullableIntValue(const T* widget);
  static void setNullableIntValue(T* widget, std::optional<int> value);

  static int getFloatValue(const T* widget);
  static void setFloatValue(T* widget, int value);
  static void makeNullableFloat(T* widget, float globalValue);
  static std::optional<float> getNullableFloatValue(const T* widget);
  static void setNullableFloatValue(T* widget, std::optional<float> value);

  static QString getStringValue(const T* widget);
  static void setStringValue(T* widget, const QString& value);
  static void makeNullableString(T* widget, const QString& globalValue);
  static std::optional<QString> getNullableStringValue(const T* widget);
  static void setNullableFloatValue(T* widget, std::optional<QString> value);

  template<typename F>
  static void connectValueChanged(T* widget, F func);

  static void disconnect(T* widget);
};

template<>
struct SettingAccessor<QLineEdit>
{
  static bool getBoolValue(const QLineEdit* widget) { return widget->text().toInt() != 0; }
  static void setBoolValue(QLineEdit* widget, bool value) { widget->setText(value ? u"1"_s : u"0"_s); }
  static void makeNullableBool(QLineEdit* widget, bool globalValue) { widget->setEnabled(false); }
  static std::optional<bool> getNullableBoolValue(const QLineEdit* widget) { return getBoolValue(widget); }
  static void setNullableBoolValue(QLineEdit* widget, std::optional<bool> value)
  {
    setBoolValue(widget, value.value_or(false));
  }

  static int getIntValue(const QLineEdit* widget) { return widget->text().toInt(); }
  static void setIntValue(QLineEdit* widget, int value) { widget->setText(QString::number(value)); }
  static void makeNullableInt(QLineEdit* widget, int globalValue) { widget->setEnabled(false); }
  static std::optional<int> getNullableIntValue(const QLineEdit* widget) { return getIntValue(widget); }
  static void setNullableIntValue(QLineEdit* widget, std::optional<int> value)
  {
    setIntValue(widget, value.value_or(0));
  }

  static float getFloatValue(const QLineEdit* widget) { return widget->text().toFloat(); }
  static void setFloatValue(QLineEdit* widget, float value) { widget->setText(QString::number(value)); }
  static void makeNullableFloat(QLineEdit* widget, float globalValue) { widget->setEnabled(false); }
  static std::optional<float> getNullableFloatValue(const QLineEdit* widget) { return getFloatValue(widget); }
  static void setNullableFloatValue(QLineEdit* widget, std::optional<float> value)
  {
    setFloatValue(widget, value.value_or(0.0f));
  }

  static QString getStringValue(const QLineEdit* widget) { return widget->text(); }
  static void setStringValue(QLineEdit* widget, const QString& value) { widget->setText(value); }
  static void makeNullableString(QLineEdit* widget, const QString& globalValue) { widget->setEnabled(false); }
  static std::optional<QString> getNullableStringValue(const QLineEdit* widget) { return getStringValue(widget); }
  static void setNullableStringValue(QLineEdit* widget, std::optional<QString> value)
  {
    setStringValue(widget, value.value_or(QString()));
  }

  template<typename F>
  static void connectValueChanged(QLineEdit* widget, F func)
  {
    widget->connect(widget, &QLineEdit::textChanged, func);
  }

  static void disconnect(QLineEdit* widget) { QObject::disconnect(widget, &QLineEdit::textChanged, nullptr, nullptr); }
};

template<>
struct SettingAccessor<QComboBox>
{
  static void addOption(QComboBox* widget, const char* value_name) { widget->addItem(QString::fromUtf8(value_name)); }
  static void addOption(QComboBox* widget, const char* value_name, const QIcon& icon)
  {
    widget->addItem(icon, QString::fromUtf8(value_name));
  }

  static bool isNullValue(const QComboBox* widget) { return (widget->currentIndex() == 0); }

  static bool getBoolValue(const QComboBox* widget) { return widget->currentIndex() > 0; }
  static void setBoolValue(QComboBox* widget, bool value) { widget->setCurrentIndex(value ? 1 : 0); }
  static void makeNullableBool(QComboBox* widget, bool globalValue)
  {
    widget->insertItem(0, QCoreApplication::translate("SettingWidgetBinder", "Use Global Setting [%1]")
                            .arg(widget->itemText(static_cast<int>(globalValue))));
  }
  static std::optional<bool> getNullableBoolValue(const QComboBox* widget)
  {
    const int index = widget->currentIndex();
    return (index == 0) ? std::nullopt : std::optional<bool>(index > 1);
  }
  static void setNullableBoolValue(QComboBox* widget, std::optional<bool> value)
  {
    widget->setCurrentIndex(value.has_value() ? (value.value() ? 1 : 2) : 0);
  }

  static int getIntValue(const QComboBox* widget) { return widget->currentIndex(); }
  static void setIntValue(QComboBox* widget, int value) { widget->setCurrentIndex(value); }
  static void makeNullableInt(QComboBox* widget, int globalValue)
  {
    widget->insertItem(
      0, QCoreApplication::translate("SettingWidgetBinder", "Use Global Setting [%1]")
           .arg((globalValue >= 0 && globalValue < widget->count()) ? widget->itemText(globalValue) : QString()));
  }
  static std::optional<int> getNullableIntValue(const QComboBox* widget)
  {
    return isNullValue(widget) ? std::nullopt : std::optional<int>(widget->currentIndex() - 1);
  }
  static void setNullableIntValue(QComboBox* widget, std::optional<int> value)
  {
    widget->setCurrentIndex(value.has_value() ? (value.value() + 1) : 0);
  }

  static float getFloatValue(const QComboBox* widget) { return static_cast<float>(widget->currentIndex()); }
  static void setFloatValue(QComboBox* widget, float value) { widget->setCurrentIndex(static_cast<int>(value)); }
  static void makeNullableFloat(QComboBox* widget, float globalValue)
  {
    widget->insertItem(0, QCoreApplication::translate("SettingWidgetBinder", "Use Global Setting [%1]")
                            .arg((globalValue >= 0.0f && static_cast<int>(globalValue) < widget->count()) ?
                                   widget->itemText(static_cast<int>(globalValue)) :
                                   QString()));
  }
  static std::optional<float> getNullableFloatValue(const QComboBox* widget)
  {
    return isNullValue(widget) ? std::nullopt : std::optional<float>(static_cast<float>(widget->currentIndex() + 1));
  }
  static void setNullableFloatValue(QComboBox* widget, std::optional<float> value)
  {
    widget->setCurrentIndex(value.has_value() ? static_cast<int>(value.value() + 1.0f) : 0);
  }

  static QString getStringValue(const QComboBox* widget)
  {
    const QVariant currentData(widget->currentData());
    if (currentData.metaType().id() == QMetaType::QString)
      return currentData.toString();

    return widget->currentText();
  }
  static void setStringValue(QComboBox* widget, const QString& value)
  {
    const int index = widget->findData(value);
    if (index >= 0)
    {
      widget->setCurrentIndex(index);
      return;
    }

    widget->setCurrentText(value);
  }
  static void makeNullableString(QComboBox* widget, const QString& globalValue)
  {
    makeNullableInt(widget, widget->findData(globalValue));
  }
  static std::optional<QString> getNullableStringValue(const QComboBox* widget)
  {
    return isNullValue(widget) ? std::nullopt : std::optional<QString>(getStringValue(widget));
  }
  static void setNullableStringValue(QComboBox* widget, std::optional<QString> value)
  {
    value.has_value() ? setStringValue(widget, value.value()) : widget->setCurrentIndex(0);
  }

  template<typename F>
  static void connectValueChanged(QComboBox* widget, F func)
  {
    widget->connect(widget, static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged), func);
  }

  static void disconnect(QComboBox* widget)
  {
    QObject::disconnect(widget, static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged), nullptr,
                        nullptr);
  }
};

template<>
struct SettingAccessor<QCheckBox>
{
  static bool getBoolValue(const QCheckBox* widget) { return widget->isChecked(); }
  static void setBoolValue(QCheckBox* widget, bool value) { widget->setChecked(value); }
  static void makeNullableBool(QCheckBox* widget, bool globalValue) { widget->setTristate(true); }
  static std::optional<bool> getNullableBoolValue(const QCheckBox* widget)
  {
    return (widget->checkState() == Qt::PartiallyChecked) ? std::nullopt : std::optional<bool>(widget->isChecked());
  }
  static void setNullableBoolValue(QCheckBox* widget, std::optional<bool> value)
  {
    widget->setCheckState(value.has_value() ? (value.value() ? Qt::Checked : Qt::Unchecked) : Qt::PartiallyChecked);
  }

  static int getIntValue(const QCheckBox* widget) { return widget->isChecked() ? 1 : 0; }
  static void setIntValue(QCheckBox* widget, int value) { widget->setChecked(value != 0); }
  static void makeNullableInt(QCheckBox* widget, int globalValue) { widget->setTristate(true); }
  static std::optional<int> getNullableIntValue(const QCheckBox* widget)
  {
    return (widget->checkState() == Qt::PartiallyChecked) ? std::nullopt :
                                                            std::optional<int>(widget->isChecked() ? 1 : 0);
  }
  static void setNullableIntValue(QCheckBox* widget, std::optional<int> value)
  {
    widget->setCheckState(value.has_value() ? ((value.value() != 0) ? Qt::Checked : Qt::Unchecked) :
                                              Qt::PartiallyChecked);
  }

  static float getFloatValue(const QCheckBox* widget) { return widget->isChecked() ? 1.0f : 0.0f; }
  static void setFloatValue(QCheckBox* widget, float value) { widget->setChecked(value != 0.0f); }
  static void makeNullableFloat(QCheckBox* widget, float globalValue) { widget->setTristate(true); }
  static std::optional<float> getNullableFloatValue(const QCheckBox* widget)
  {
    return (widget->checkState() == Qt::PartiallyChecked) ? std::nullopt :
                                                            std::optional<float>(widget->isChecked() ? 1.0f : 0.0f);
  }
  static void setNullableFloatValue(QCheckBox* widget, std::optional<float> value)
  {
    widget->setCheckState(value.has_value() ? ((value.value() != 0.0f) ? Qt::Checked : Qt::Unchecked) :
                                              Qt::PartiallyChecked);
  }

  static QString getStringValue(const QCheckBox* widget) { return widget->isChecked() ? u"1"_s : u"0"_s; }
  static void setStringValue(QCheckBox* widget, const QString& value) { widget->setChecked(value.toInt() != 0); }
  static void makeNullableString(QCheckBox* widget, const QString& globalValue) { widget->setTristate(true); }
  static std::optional<QString> getNullableStringValue(const QCheckBox* widget)
  {
    return (widget->checkState() == Qt::PartiallyChecked) ?
             std::nullopt :
             std::optional<QString>(widget->isChecked() ? u"1"_s : u"0"_s);
  }
  static void setNullableStringValue(QCheckBox* widget, std::optional<QString> value)
  {
    widget->setCheckState(value.has_value() ? ((value->toInt() != 0) ? Qt::Checked : Qt::Unchecked) :
                                              Qt::PartiallyChecked);
  }

  template<typename F>
  static void connectValueChanged(QCheckBox* widget, F func)
  {
    widget->connect(widget, &QCheckBox::checkStateChanged, func);
  }

  static void disconnect(QCheckBox* widget)
  {
    QObject::disconnect(widget, &QCheckBox::checkStateChanged, nullptr, nullptr);
  }
};

template<>
struct SettingAccessor<ToggleButton>
{
  static bool getBoolValue(const ToggleButton* widget) { return widget->isChecked(); }
  static void setBoolValue(ToggleButton* widget, bool value) { widget->setChecked(value); }
  static void makeNullableBool(ToggleButton* widget, bool globalValue) { widget->setTristate(true); }
  static std::optional<bool> getNullableBoolValue(const ToggleButton* widget)
  {
    return (widget->checkState() == Qt::PartiallyChecked) ? std::nullopt : std::optional<bool>(widget->isChecked());
  }
  static void setNullableBoolValue(ToggleButton* widget, std::optional<bool> value)
  {
    widget->setCheckState(value.has_value() ? (value.value() ? Qt::Checked : Qt::Unchecked) : Qt::PartiallyChecked);
  }

  static int getIntValue(const ToggleButton* widget) { return widget->isChecked() ? 1 : 0; }
  static void setIntValue(ToggleButton* widget, int value) { widget->setChecked(value != 0); }
  static void makeNullableInt(ToggleButton* widget, int globalValue) { widget->setTristate(true); }
  static std::optional<int> getNullableIntValue(const ToggleButton* widget)
  {
    return (widget->checkState() == Qt::PartiallyChecked) ? std::nullopt :
                                                            std::optional<int>(widget->isChecked() ? 1 : 0);
  }
  static void setNullableIntValue(ToggleButton* widget, std::optional<int> value)
  {
    widget->setCheckState(value.has_value() ? ((value.value() != 0) ? Qt::Checked : Qt::Unchecked) :
                                              Qt::PartiallyChecked);
  }

  static float getFloatValue(const ToggleButton* widget) { return widget->isChecked() ? 1.0f : 0.0f; }
  static void setFloatValue(ToggleButton* widget, float value) { widget->setChecked(value != 0.0f); }
  static void makeNullableFloat(ToggleButton* widget, float globalValue) { widget->setTristate(true); }
  static std::optional<float> getNullableFloatValue(const ToggleButton* widget)
  {
    return (widget->checkState() == Qt::PartiallyChecked) ? std::nullopt :
                                                            std::optional<float>(widget->isChecked() ? 1.0f : 0.0f);
  }
  static void setNullableFloatValue(ToggleButton* widget, std::optional<float> value)
  {
    widget->setCheckState(value.has_value() ? ((value.value() != 0.0f) ? Qt::Checked : Qt::Unchecked) :
                                              Qt::PartiallyChecked);
  }

  static QString getStringValue(const ToggleButton* widget)
  {
    return widget->isChecked() ? QStringLiteral("1") : QStringLiteral("0");
  }
  static void setStringValue(ToggleButton* widget, const QString& value) { widget->setChecked(value.toInt() != 0); }
  static void makeNullableString(ToggleButton* widget, const QString& globalValue) { widget->setTristate(true); }
  static std::optional<QString> getNullableStringValue(const ToggleButton* widget)
  {
    return (widget->checkState() == Qt::PartiallyChecked) ?
             std::nullopt :
             std::optional<QString>(widget->isChecked() ? QStringLiteral("1") : QStringLiteral("0"));
  }
  static void setNullableStringValue(ToggleButton* widget, std::optional<QString> value)
  {
    widget->setCheckState(value.has_value() ? ((value->toInt() != 0) ? Qt::Checked : Qt::Unchecked) :
                                              Qt::PartiallyChecked);
  }

  template<typename F>
  static void connectValueChanged(ToggleButton* widget, F func)
  {
    widget->connect(widget, &ToggleButton::checkStateChanged, func);
  }

  static void disconnect(ToggleButton* widget)
  {
    QObject::disconnect(widget, &ToggleButton::checkStateChanged, nullptr, nullptr);
  }
};

template<>
struct SettingAccessor<QSlider>
{
  static bool isNullable(const QSlider* widget) { return widget->property(NULLABLE_PROPERTY).toBool(); }

  static bool getBoolValue(const QSlider* widget) { return widget->value() > 0; }
  static void setBoolValue(QSlider* widget, bool value) { widget->setValue(value ? 1 : 0); }
  static void makeNullableBool(QSlider* widget, bool globalSetting)
  {
    widget->setProperty(NULLABLE_PROPERTY, QVariant(true));
    widget->setProperty(GLOBAL_VALUE_PROPERTY, QVariant(globalSetting));
  }
  static std::optional<bool> getNullableBoolValue(const QSlider* widget)
  {
    if (widget->property(IS_NULL_PROPERTY).toBool())
      return std::nullopt;

    return getBoolValue(widget);
  }
  static void setNullableBoolValue(QSlider* widget, std::optional<bool> value)
  {
    widget->setProperty(IS_NULL_PROPERTY, QVariant(!value.has_value()));
    setBoolValue(widget, value.has_value() ? value.value() : widget->property(GLOBAL_VALUE_PROPERTY).toBool());
  }

  static int getIntValue(const QSlider* widget) { return widget->value(); }
  static void setIntValue(QSlider* widget, int value) { widget->setValue(value); }
  static void makeNullableInt(QSlider* widget, int globalValue)
  {
    widget->setProperty(NULLABLE_PROPERTY, QVariant(true));
    widget->setProperty(GLOBAL_VALUE_PROPERTY, QVariant(globalValue));
  }
  static std::optional<int> getNullableIntValue(const QSlider* widget)
  {
    if (widget->property(IS_NULL_PROPERTY).toBool())
      return std::nullopt;

    return getIntValue(widget);
  }
  static void setNullableIntValue(QSlider* widget, std::optional<int> value)
  {
    widget->setProperty(IS_NULL_PROPERTY, QVariant(!value.has_value()));
    setIntValue(widget, value.has_value() ? value.value() : widget->property(GLOBAL_VALUE_PROPERTY).toInt());
  }

  static float getFloatValue(const QSlider* widget) { return static_cast<float>(widget->value()); }
  static void setFloatValue(QSlider* widget, float value) { widget->setValue(static_cast<int>(value)); }
  static void makeNullableFloat(QSlider* widget, float globalValue) { widget->setEnabled(false); }
  static std::optional<float> getNullableFloatValue(const QSlider* widget)
  {
    if (widget->property(IS_NULL_PROPERTY).toBool())
      return std::nullopt;

    return getFloatValue(widget);
  }
  static void setNullableFloatValue(QSlider* widget, std::optional<float> value)
  {
    widget->setProperty(IS_NULL_PROPERTY, QVariant(!value.has_value()));
    setFloatValue(widget, value.has_value() ? value.value() : widget->property(GLOBAL_VALUE_PROPERTY).toFloat());
  }

  static QString getStringValue(const QSlider* widget) { return QString::number(widget->value()); }
  static void setStringValue(QSlider* widget, const QString& value) { widget->setValue(value.toInt()); }
  static void makeNullableString(QSlider* widget, const QString& globalValue) { widget->setEnabled(false); }
  static std::optional<QString> getNullableStringValue(const QSlider* widget)
  {
    if (widget->property(IS_NULL_PROPERTY).toBool())
      return std::nullopt;

    return getStringValue(widget);
  }
  static void setNullableStringValue(QSlider* widget, std::optional<QString> value)
  {
    widget->setProperty(IS_NULL_PROPERTY, QVariant(!value.has_value()));
    setStringValue(widget, value.has_value() ? value.value() : widget->property(GLOBAL_VALUE_PROPERTY).toString());
  }

  template<typename F>
  static void connectValueChanged(QSlider* widget, F func)
  {
    if (!isNullable(widget))
    {
      widget->connect(widget, &QSlider::valueChanged, func);
    }
    else
    {
      widget->setContextMenuPolicy(Qt::CustomContextMenu);
      widget->connect(widget, &QSlider::customContextMenuRequested, widget, [widget, func](const QPoint& pt) {
        QMenu* const menu = QtUtils::NewPopupMenu(widget);
        menu->addAction(qApp->translate("QPlatformTheme", "Reset"), [widget, func = std::move(func)]() {
          const bool old = widget->blockSignals(true);
          setNullableIntValue(widget, std::nullopt);
          widget->blockSignals(old);
          func();
        });
        menu->popup(widget->mapToGlobal(pt));
      });
      widget->connect(widget, &QSlider::valueChanged, widget, [widget, func = std::move(func)]() {
        if (widget->property(IS_NULL_PROPERTY).toBool())
          widget->setProperty(IS_NULL_PROPERTY, QVariant(false));
        func();
      });
    }
  }

  static void disconnect(QSlider* widget)
  {
    QObject::disconnect(widget, &QSlider::valueChanged, nullptr, nullptr);
    if (isNullable(widget))
      QObject::disconnect(widget, &QSlider::customContextMenuRequested, nullptr, nullptr);
  }
};

template<>
struct SettingAccessor<QSpinBox>
{
  static bool isNullable(const QSpinBox* widget) { return widget->property(NULLABLE_PROPERTY).toBool(); }

  static void updateFont(QSpinBox* widget, bool isNull)
  {
    // We should be able to use QFont here.. but it doesn't update on change.
    widget->setStyleSheet(isNull ? u"font-style: italic;"_s : QString());
    widget->setPrefix(isNull ? QCoreApplication::translate("SettingWidgetBinder", "Global: ") : QString());
  }

  static bool getBoolValue(const QSpinBox* widget) { return widget->value() > 0; }
  static void setBoolValue(QSpinBox* widget, bool value) { widget->setValue(value ? 1 : 0); }
  static void makeNullableBool(QSpinBox* widget, bool globalSetting)
  {
    widget->setProperty(NULLABLE_PROPERTY, QVariant(true));
    widget->setProperty(GLOBAL_VALUE_PROPERTY, QVariant(globalSetting));
  }
  static std::optional<bool> getNullableBoolValue(const QSpinBox* widget)
  {
    if (widget->property(IS_NULL_PROPERTY).toBool())
      return std::nullopt;

    return getBoolValue(widget);
  }
  static void setNullableBoolValue(QSpinBox* widget, std::optional<bool> value)
  {
    widget->setProperty(IS_NULL_PROPERTY, QVariant(!value.has_value()));
    setBoolValue(widget, value.has_value() ? value.value() : widget->property(GLOBAL_VALUE_PROPERTY).toBool());
    updateFont(widget, !value.has_value());
  }

  static int getIntValue(const QSpinBox* widget) { return widget->value(); }
  static void setIntValue(QSpinBox* widget, int value) { widget->setValue(value); }
  static void makeNullableInt(QSpinBox* widget, int globalValue)
  {
    widget->setProperty(NULLABLE_PROPERTY, QVariant(true));
    widget->setProperty(GLOBAL_VALUE_PROPERTY, QVariant(globalValue));
  }
  static std::optional<int> getNullableIntValue(const QSpinBox* widget)
  {
    if (widget->property(IS_NULL_PROPERTY).toBool())
      return std::nullopt;

    return getIntValue(widget);
  }
  static void setNullableIntValue(QSpinBox* widget, std::optional<int> value)
  {
    widget->setProperty(IS_NULL_PROPERTY, QVariant(!value.has_value()));
    setIntValue(widget, value.has_value() ? value.value() : widget->property(GLOBAL_VALUE_PROPERTY).toInt());
    updateFont(widget, !value.has_value());
  }

  static float getFloatValue(const QSpinBox* widget) { return static_cast<float>(widget->value()); }
  static void setFloatValue(QSpinBox* widget, float value) { widget->setValue(static_cast<int>(value)); }
  static void makeNullableFloat(QSpinBox* widget, float globalValue)
  {
    widget->setProperty(NULLABLE_PROPERTY, QVariant(true));
    widget->setProperty(GLOBAL_VALUE_PROPERTY, QVariant(globalValue));
  }
  static std::optional<float> getNullableFloatValue(const QSpinBox* widget)
  {
    if (widget->property(IS_NULL_PROPERTY).toBool())
      return std::nullopt;

    return getFloatValue(widget);
  }
  static void setNullableFloatValue(QSpinBox* widget, std::optional<float> value)
  {
    widget->setProperty(IS_NULL_PROPERTY, QVariant(!value.has_value()));
    setFloatValue(widget, value.has_value() ? value.value() : widget->property(GLOBAL_VALUE_PROPERTY).toFloat());
    updateFont(widget, !value.has_value());
  }

  static QString getStringValue(const QSpinBox* widget) { return QString::number(widget->value()); }
  static void setStringValue(QSpinBox* widget, const QString& value) { widget->setValue(value.toInt()); }
  static void makeNullableString(QSpinBox* widget, const QString& globalValue)
  {
    widget->setProperty(NULLABLE_PROPERTY, QVariant(true));
    widget->setProperty(GLOBAL_VALUE_PROPERTY, QVariant(globalValue));
  }
  static std::optional<QString> getNullableStringValue(const QSpinBox* widget)
  {
    if (widget->property(IS_NULL_PROPERTY).toBool())
      return std::nullopt;

    return getStringValue(widget);
  }
  static void setNullableStringValue(QSpinBox* widget, std::optional<QString> value)
  {
    widget->setProperty(IS_NULL_PROPERTY, QVariant(!value.has_value()));
    setStringValue(widget, value.has_value() ? value.value() : widget->property(GLOBAL_VALUE_PROPERTY).toString());
    updateFont(widget, !value.has_value());
  }

  template<typename F>
  static void connectValueChanged(QSpinBox* widget, F func)
  {
    // Don't save/apply intermediate values while the user is typing.
    widget->setKeyboardTracking(false);

    if (!isNullable(widget))
    {
      widget->connect(widget, &QSpinBox::valueChanged, func);
    }
    else
    {
      widget->setContextMenuPolicy(Qt::CustomContextMenu);
      widget->connect(widget, &QSpinBox::customContextMenuRequested, widget, [widget, func](const QPoint& pt) mutable {
        QMenu* const menu = QtUtils::NewPopupMenu(widget);
        menu->addAction(qApp->translate("QPlatformTheme", "Reset"), [widget, func = std::move(func)]() {
          const bool old = widget->blockSignals(true);
          setNullableIntValue(widget, std::nullopt);
          widget->blockSignals(old);
          updateFont(widget, true);
          func();
        });
        menu->popup(widget->mapToGlobal(pt));
      });
      widget->connect(widget, &QSpinBox::valueChanged, widget, [widget, func = std::move(func)]() {
        if (widget->property(IS_NULL_PROPERTY).toBool())
        {
          widget->setProperty(IS_NULL_PROPERTY, QVariant(false));
          updateFont(widget, false);
        }
        func();
      });
    }
  }

  static void disconnect(QSpinBox* widget)
  {
    QObject::disconnect(widget, &QSpinBox::valueChanged, nullptr, nullptr);
    if (isNullable(widget))
      QObject::disconnect(widget, &QSpinBox::customContextMenuRequested, nullptr, nullptr);
  }
};

template<>
struct SettingAccessor<QDoubleSpinBox>
{
  static bool isNullable(const QDoubleSpinBox* widget) { return widget->property(NULLABLE_PROPERTY).toBool(); }

  static void updateFont(QDoubleSpinBox* widget, bool isNull)
  {
    // We should be able to use QFont here.. but it doesn't update on change.
    widget->setStyleSheet(isNull ? QStringLiteral("font-style: italic;") : QString());
    widget->setPrefix(isNull ? QCoreApplication::translate("SettingWidgetBinder", "Global: ") : QString());
  }

  static bool getBoolValue(const QDoubleSpinBox* widget) { return widget->value() > 0.0; }
  static void setBoolValue(QDoubleSpinBox* widget, bool value) { widget->setValue(value ? 1.0 : 0.0); }
  static void makeNullableBool(QDoubleSpinBox* widget, bool globalSetting)
  {
    widget->setProperty(NULLABLE_PROPERTY, QVariant(true));
    widget->setProperty(GLOBAL_VALUE_PROPERTY, QVariant(globalSetting));
  }
  static std::optional<bool> getNullableBoolValue(const QDoubleSpinBox* widget)
  {
    if (widget->property(IS_NULL_PROPERTY).toBool())
      return std::nullopt;

    return getBoolValue(widget);
  }
  static void setNullableBoolValue(QDoubleSpinBox* widget, std::optional<bool> value)
  {
    widget->setProperty(IS_NULL_PROPERTY, QVariant(!value.has_value()));
    setBoolValue(widget, value.has_value() ? value.value() : widget->property(GLOBAL_VALUE_PROPERTY).toBool());
    updateFont(widget, !value.has_value());
  }

  static int getIntValue(const QDoubleSpinBox* widget) { return static_cast<int>(widget->value()); }
  static void setIntValue(QDoubleSpinBox* widget, int value) { widget->setValue(static_cast<double>(value)); }
  static void makeNullableInt(QDoubleSpinBox* widget, int globalValue)
  {
    widget->setProperty(NULLABLE_PROPERTY, QVariant(true));
    widget->setProperty(GLOBAL_VALUE_PROPERTY, QVariant(globalValue));
  }
  static std::optional<int> getNullableIntValue(const QDoubleSpinBox* widget)
  {
    if (widget->property(IS_NULL_PROPERTY).toBool())
      return std::nullopt;

    return getIntValue(widget);
  }
  static void setNullableIntValue(QDoubleSpinBox* widget, std::optional<int> value)
  {
    widget->setProperty(IS_NULL_PROPERTY, QVariant(!value.has_value()));
    setIntValue(widget, value.has_value() ? value.value() : widget->property(GLOBAL_VALUE_PROPERTY).toInt());
    updateFont(widget, !value.has_value());
  }

  static float getFloatValue(const QDoubleSpinBox* widget) { return static_cast<float>(widget->value()); }
  static void setFloatValue(QDoubleSpinBox* widget, float value) { widget->setValue(static_cast<double>(value)); }
  static void makeNullableFloat(QDoubleSpinBox* widget, float globalValue)
  {
    widget->setProperty(NULLABLE_PROPERTY, QVariant(true));
    widget->setProperty(GLOBAL_VALUE_PROPERTY, QVariant(globalValue));
  }
  static std::optional<float> getNullableFloatValue(const QDoubleSpinBox* widget)
  {
    if (widget->property(IS_NULL_PROPERTY).toBool())
      return std::nullopt;

    return getFloatValue(widget);
  }
  static void setNullableFloatValue(QDoubleSpinBox* widget, std::optional<float> value)
  {
    widget->setProperty(IS_NULL_PROPERTY, QVariant(!value.has_value()));
    setFloatValue(widget, value.has_value() ? value.value() : widget->property(GLOBAL_VALUE_PROPERTY).toFloat());
    updateFont(widget, !value.has_value());
  }

  static QString getStringValue(const QDoubleSpinBox* widget) { return QString::number(widget->value()); }
  static void setStringValue(QDoubleSpinBox* widget, const QString& value) { widget->setValue(value.toDouble()); }
  static void makeNullableString(QDoubleSpinBox* widget, const QString& globalValue)
  {
    widget->setProperty(NULLABLE_PROPERTY, QVariant(true));
    widget->setProperty(GLOBAL_VALUE_PROPERTY, QVariant(globalValue));
  }
  static std::optional<QString> getNullableStringValue(const QDoubleSpinBox* widget)
  {
    if (widget->property(IS_NULL_PROPERTY).toBool())
      return std::nullopt;

    return getStringValue(widget);
  }
  static void setNullableStringValue(QDoubleSpinBox* widget, std::optional<QString> value)
  {
    widget->setProperty(IS_NULL_PROPERTY, QVariant(!value.has_value()));
    setStringValue(widget, value.has_value() ? value.value() : widget->property(GLOBAL_VALUE_PROPERTY).toString());
    updateFont(widget, !value.has_value());
  }

  template<typename F>
  static void connectValueChanged(QDoubleSpinBox* widget, F func)
  {
    // Don't save/apply intermediate values while the user is typing.
    widget->setKeyboardTracking(false);

    if (!isNullable(widget))
    {
      widget->connect(widget, &QDoubleSpinBox::valueChanged, func);
    }
    else
    {
      widget->setContextMenuPolicy(Qt::CustomContextMenu);
      widget->connect(widget, &QDoubleSpinBox::customContextMenuRequested, widget, [widget, func](const QPoint& pt) {
        QMenu* const menu = QtUtils::NewPopupMenu(widget);
        menu->addAction(qApp->translate("QPlatformTheme", "Reset"), [widget, func = std::move(func)]() {
          const bool old = widget->blockSignals(true);
          setNullableFloatValue(widget, std::nullopt);
          widget->blockSignals(old);
          updateFont(widget, true);
          func();
        });
        menu->popup(widget->mapToGlobal(pt));
      });
      widget->connect(widget, &QDoubleSpinBox::valueChanged, widget, [widget, func = std::move(func)]() {
        if (widget->property(IS_NULL_PROPERTY).toBool())
        {
          widget->setProperty(IS_NULL_PROPERTY, QVariant(false));
          updateFont(widget, false);
        }
        func();
      });
    }
  }

  static void disconnect(QDoubleSpinBox* widget)
  {
    QObject::disconnect(widget, &QDoubleSpinBox::valueChanged, nullptr, nullptr);
    if (isNullable(widget))
      QObject::disconnect(widget, &QDoubleSpinBox::customContextMenuRequested, nullptr, nullptr);
  }
};

template<>
struct SettingAccessor<PercentSelector>
{
  static int getIntValue(const PercentSelector* widget) { return widget->effectiveValue(); }
  static void setIntValue(PercentSelector* widget, int value) { widget->setValue(value); }
  static void makeNullableInt(PercentSelector* widget, int globalValue) { widget->setGlobalValue(globalValue); }
  static std::optional<int> getNullableIntValue(const PercentSelector* widget) { return widget->value(); }
  static void setNullableIntValue(PercentSelector* widget, std::optional<int> value) { widget->setValue(value); }

  template<typename F>
  static void connectValueChanged(PercentSelector* widget, F func)
  {
    widget->connect(widget, &PercentSelector::valueChanged, func);
  }

  static void disconnect(PercentSelector* widget)
  {
    QObject::disconnect(widget, &PercentSelector::valueChanged, nullptr, nullptr);
  }
};

template<>
struct SettingAccessor<QAction>
{
  static bool getBoolValue(const QAction* widget) { return widget->isChecked(); }
  static void setBoolValue(QAction* widget, bool value) { widget->setChecked(value); }
  static void makeNullableBool(QAction* widget, bool globalSetting) { widget->setEnabled(false); }
  static std::optional<bool> getNullableBoolValue(const QAction* widget) { return getBoolValue(widget); }
  static void setNullableBoolValue(QAction* widget, std::optional<bool> value)
  {
    setBoolValue(widget, value.value_or(false));
  }

  static int getIntValue(const QAction* widget) { return widget->isChecked() ? 1 : 0; }
  static void setIntValue(QAction* widget, int value) { widget->setChecked(value != 0); }
  static void makeNullableInt(QAction* widget, int globalValue) { widget->setEnabled(false); }
  static std::optional<int> getNullableIntValue(const QAction* widget) { return getIntValue(widget); }
  static void setNullableIntValue(QAction* widget, std::optional<int> value) { setIntValue(widget, value.value_or(0)); }

  static float getFloatValue(const QAction* widget) { return widget->isChecked() ? 1.0f : 0.0f; }
  static void setFloatValue(QAction* widget, float value) { widget->setChecked(value != 0.0f); }
  static void makeNullableFloat(QAction* widget, float globalValue) { widget->setEnabled(false); }
  static std::optional<float> getNullableFloatValue(const QAction* widget) { return getFloatValue(widget); }
  static void setNullableFloatValue(QAction* widget, std::optional<float> value)
  {
    setFloatValue(widget, value.value_or(0.0f));
  }

  static QString getStringValue(const QAction* widget) { return widget->isChecked() ? u"1"_s : u"0"_s; }
  static void setStringValue(QAction* widget, const QString& value) { widget->setChecked(value.toInt() != 0); }
  static void makeNullableString(QAction* widget, const QString& globalValue) { widget->setEnabled(false); }
  static std::optional<QString> getNullableStringValue(const QAction* widget) { return getStringValue(widget); }
  static void setNullableStringValue(QAction* widget, std::optional<QString> value)
  {
    setStringValue(widget, value.value_or(QString()));
  }

  template<typename F>
  static void connectValueChanged(QAction* widget, F func)
  {
    widget->connect(widget, &QAction::triggered, func);
  }

  static void disconnect(QAction* widget) { QObject::disconnect(widget, &QAction::triggered, nullptr, nullptr); }
};

/// Binds a widget's value to a setting, updating it when the value changes.

template<typename WidgetType>
inline void BindWidgetToBoolSetting(SettingsInterface* sif, WidgetType* widget, std::string section, std::string key,
                                    bool default_value)
{
  using Accessor = SettingAccessor<WidgetType>;

  const bool value = Core::GetBaseBoolSettingValue(section.c_str(), key.c_str(), default_value);

  if (sif)
  {
    Accessor::makeNullableBool(widget, value);

    bool sif_value;
    if (sif->FindBoolValue(section.c_str(), key.c_str(), &sif_value))
      Accessor::setNullableBoolValue(widget, sif_value);
    else
      Accessor::setNullableBoolValue(widget, std::nullopt);

    Accessor::connectValueChanged(widget, [sif, widget, section = std::move(section), key = std::move(key)]() {
      if (std::optional<bool> new_value = Accessor::getNullableBoolValue(widget); new_value.has_value())
        sif->SetBoolValue(section.c_str(), key.c_str(), new_value.value());
      else
        sif->DeleteValue(section.c_str(), key.c_str());

      QtHost::SaveSettingsInterface(sif, true, true);
    });
  }
  else
  {
    Accessor::setBoolValue(widget, value);

    Accessor::connectValueChanged(widget, [widget, section = std::move(section), key = std::move(key)]() {
      const bool new_value = Accessor::getBoolValue(widget);
      Core::SetBaseBoolSettingValue(section.c_str(), key.c_str(), new_value);
      Host::CommitBaseSettingChanges();
      g_core_thread->applySettings();
    });
  }
}

template<typename WidgetType>
inline void BindWidgetToIntSetting(SettingsInterface* sif, WidgetType* widget, std::string section, std::string key,
                                   int default_value, int option_offset = 0)
{
  using Accessor = SettingAccessor<WidgetType>;

  const s32 value =
    Core::GetBaseIntSettingValue(section.c_str(), key.c_str(), static_cast<s32>(default_value)) - option_offset;

  if (sif)
  {
    Accessor::makeNullableInt(widget, value);

    int sif_value;
    if (sif->FindIntValue(section.c_str(), key.c_str(), &sif_value))
      Accessor::setNullableIntValue(widget, sif_value - option_offset);
    else
      Accessor::setNullableIntValue(widget, std::nullopt);

    Accessor::connectValueChanged(
      widget, [sif, widget, section = std::move(section), key = std::move(key), option_offset]() {
        if (std::optional<int> new_value = Accessor::getNullableIntValue(widget); new_value.has_value())
          sif->SetIntValue(section.c_str(), key.c_str(), new_value.value() + option_offset);
        else
          sif->DeleteValue(section.c_str(), key.c_str());

        QtHost::SaveSettingsInterface(sif, true, true);
      });
  }
  else
  {
    Accessor::setIntValue(widget, static_cast<int>(value));

    Accessor::connectValueChanged(
      widget, [widget, section = std::move(section), key = std::move(key), option_offset]() {
        const int new_value = Accessor::getIntValue(widget);
        Core::SetBaseIntSettingValue(section.c_str(), key.c_str(), new_value + option_offset);
        Host::CommitBaseSettingChanges();
        g_core_thread->applySettings();
      });
  }
}

template<typename WidgetType, typename SpanT>
inline void BindWidgetToIntSetting(SettingsInterface* sif, WidgetType* widget, std::string section, std::string key,
                                   int default_value, std::span<const SpanT> values)
{
  using Accessor = SettingAccessor<WidgetType>;

  static constexpr auto value_to_index = [](s32 value, const std::span<const SpanT> values) {
    for (size_t i = 0; i < values.size(); i++)
    {
      if (static_cast<s32>(values[i]) == value)
        return static_cast<int>(i);
    }

    return -1;
  };

  const s32 value = Core::GetBaseIntSettingValue(section.c_str(), key.c_str(), static_cast<s32>(default_value));

  if (sif)
  {
    Accessor::makeNullableInt(widget, value_to_index(value, values));

    int sif_value;
    if (sif->FindIntValue(section.c_str(), key.c_str(), &sif_value))
      Accessor::setNullableIntValue(widget, value_to_index(sif_value, values));
    else
      Accessor::setNullableIntValue(widget, std::nullopt);

    Accessor::connectValueChanged(widget, [sif, widget, section = std::move(section), key = std::move(key), values]() {
      if (std::optional<int> new_value = Accessor::getNullableIntValue(widget); new_value.has_value())
        sif->SetIntValue(section.c_str(), key.c_str(), values[new_value.value()]);
      else
        sif->DeleteValue(section.c_str(), key.c_str());

      QtHost::SaveSettingsInterface(sif, true, true);
    });
  }
  else
  {
    Accessor::setIntValue(widget, value_to_index(value, values));

    Accessor::connectValueChanged(widget, [widget, section = std::move(section), key = std::move(key), values]() {
      const int new_value = Accessor::getIntValue(widget);
      Core::SetBaseIntSettingValue(section.c_str(), key.c_str(), values[new_value]);
      Host::CommitBaseSettingChanges();
      g_core_thread->applySettings();
    });
  }
}

template<typename WidgetType, typename SpanT>
inline void BindWidgetToIntSetting(SettingsInterface* sif, WidgetType* widget, std::string section, std::string key,
                                   int default_value, std::span<const SpanT> values,
                                   const char* (*to_display_name_function)(SpanT value),
                                   QIcon (*item_icon_function)(SpanT value) = nullptr)
{
  using Accessor = SettingAccessor<WidgetType>;

  if (item_icon_function)
  {
    for (const SpanT value : values)
      Accessor::addOption(widget, to_display_name_function(value), item_icon_function(value));
  }
  else
  {
    for (const SpanT value : values)
      Accessor::addOption(widget, to_display_name_function(value));
  }

  BindWidgetToIntSetting(sif, widget, std::move(section), std::move(key), default_value, values);
}

template<typename WidgetType>
inline void BindWidgetAndLabelToIntSetting(SettingsInterface* sif, WidgetType* widget, QLabel* label,
                                           const QString& label_suffix, std::string section, std::string key,
                                           int default_value, int option_offset = 0)
{
  using Accessor = SettingAccessor<WidgetType>;

  const s32 global_value =
    Core::GetBaseIntSettingValue(section.c_str(), key.c_str(), static_cast<s32>(default_value)) - option_offset;

  if (sif)
  {
    QFont orig_font(label->font());
    QFont bold_font(orig_font);
    bold_font.setBold(true);

    Accessor::makeNullableInt(widget, global_value);

    int sif_value;
    if (sif->FindIntValue(section.c_str(), key.c_str(), &sif_value))
    {
      Accessor::setNullableIntValue(widget, sif_value - option_offset);
      if (label)
      {
        label->setText(QStringLiteral("%1%2").arg(sif_value).arg(label_suffix));
        label->setFont(bold_font);
      }
    }
    else
    {
      Accessor::setNullableIntValue(widget, std::nullopt);
      if (label)
        label->setText(QStringLiteral("%1%2").arg(global_value).arg(label_suffix));
    }

    Accessor::connectValueChanged(widget, [sif, widget, label, label_suffix, section = std::move(section),
                                           key = std::move(key), option_offset, global_value,
                                           bold_font = std::move(bold_font), orig_font = std::move(orig_font)]() {
      if (std::optional<int> new_value = Accessor::getNullableIntValue(widget); new_value.has_value())
      {
        sif->SetIntValue(section.c_str(), key.c_str(), new_value.value() + option_offset);
        if (label)
        {
          label->setFont(bold_font);
          label->setText(QStringLiteral("%1%2").arg(new_value.value()).arg(label_suffix));
        }
      }
      else
      {
        sif->DeleteValue(section.c_str(), key.c_str());
        if (label)
        {
          label->setFont(orig_font);
          label->setText(QStringLiteral("%1%2").arg(global_value).arg(label_suffix));
        }
      }

      QtHost::SaveSettingsInterface(sif, true, true);
    });
  }
  else
  {
    Accessor::setIntValue(widget, static_cast<int>(global_value));

    if (label)
      label->setText(QStringLiteral("%1%2").arg(global_value).arg(label_suffix));

    Accessor::connectValueChanged(
      widget, [widget, label, label_suffix, section = std::move(section), key = std::move(key), option_offset]() {
        const int new_value = Accessor::getIntValue(widget);
        Core::SetBaseIntSettingValue(section.c_str(), key.c_str(), new_value + option_offset);
        Host::CommitBaseSettingChanges();
        g_core_thread->applySettings();

        if (label)
          label->setText(QStringLiteral("%1%2").arg(new_value).arg(label_suffix));
      });
  }
}

inline void BindSliderAndLabelToIntSetting(SettingsInterface* sif, QSlider* slider, QLabel* label,
                                           QAbstractButton* reset_button, std::string section, std::string key,
                                           int default_value, const QString& label_suffix = QString())
{
  const QFont original_font = label->font();
  QFont override_font(original_font);
  override_font.setBold(true);

  static constexpr auto update_overridable_label = [](QLabel* const label, const QString& label_suffix, int value,
                                                      bool overridden) {
    QFont override_font(label->font());
    override_font.setBold(overridden);
    label->setFont(override_font);
    label->setText(QStringLiteral("%1%2").arg(value).arg(label_suffix));
  };

  if (sif)
  {
    const int global_value = Core::GetBaseIntSettingValue(section.c_str(), key.c_str(), default_value);
    SettingAccessor<QSlider>::makeNullableInt(slider, global_value);

    int game_value;
    const bool overridden = sif->FindIntValue(section.c_str(), key.c_str(), &game_value);
    {
      const QSignalBlocker blocker(slider);
      SettingAccessor<QSlider>::setNullableIntValue(slider, overridden ? std::optional<int>(game_value) : std::nullopt);
    }
    update_overridable_label(label, label_suffix, slider->value(), overridden);

    QObject::connect(slider, &QSlider::valueChanged, slider,
                     [sif, slider, label, label_suffix, section, key](int value) {
                       slider->setProperty(IS_NULL_PROPERTY, false);
                       sif->SetIntValue(section.c_str(), key.c_str(), value);
                       QtHost::SaveSettingsInterface(sif, true, true);
                       update_overridable_label(label, label_suffix, value, true);
                     });
    QObject::connect(
      reset_button, &QAbstractButton::clicked, slider,
      [sif, slider, label, label_suffix, section = std::move(section), key = std::move(key), default_value]() {
        const int global_value = Core::GetBaseIntSettingValue(section.c_str(), key.c_str(), default_value);
        slider->setProperty(GLOBAL_VALUE_PROPERTY, global_value);
        {
          const QSignalBlocker blocker(slider);
          SettingAccessor<QSlider>::setNullableIntValue(slider, std::nullopt);
        }
        sif->DeleteValue(section.c_str(), key.c_str());
        QtHost::SaveSettingsInterface(sif, true, true);
        update_overridable_label(label, label_suffix, global_value, false);
      });
  }
  else
  {
    const int value = Core::GetBaseIntSettingValue(section.c_str(), key.c_str(), default_value);
    {
      const QSignalBlocker blocker(slider);
      slider->setValue(value);
    }
    label->setText(QStringLiteral("%1%2").arg(value).arg(label_suffix));

    QObject::connect(slider, &QSlider::valueChanged, slider, [label, label_suffix, section, key](int value) {
      Core::SetBaseIntSettingValue(section.c_str(), key.c_str(), value);
      Host::CommitBaseSettingChanges();
      g_core_thread->applySettings();
      label->setText(QStringLiteral("%1%2").arg(value).arg(label_suffix));
    });
    QObject::connect(
      reset_button, &QAbstractButton::clicked, slider,
      [slider, label, label_suffix, section = std::move(section), key = std::move(key), default_value]() {
        {
          const QSignalBlocker blocker(slider);
          slider->setValue(default_value);
        }
        Core::SetBaseIntSettingValue(section.c_str(), key.c_str(), default_value);
        Host::CommitBaseSettingChanges();
        g_core_thread->applySettings();
        label->setText(QStringLiteral("%1%2").arg(slider->value()).arg(label_suffix));
      });
  }
}

template<typename WidgetType>
inline void BindWidgetToFloatSetting(SettingsInterface* sif, WidgetType* widget, std::string section, std::string key,
                                     float default_value)
{
  using Accessor = SettingAccessor<WidgetType>;

  const float value = Core::GetBaseFloatSettingValue(section.c_str(), key.c_str(), default_value);

  if (sif)
  {
    Accessor::makeNullableFloat(widget, value);

    float sif_value;
    if (sif->FindFloatValue(section.c_str(), key.c_str(), &sif_value))
      Accessor::setNullableFloatValue(widget, sif_value);
    else
      Accessor::setNullableFloatValue(widget, std::nullopt);

    Accessor::connectValueChanged(widget, [sif, widget, section = std::move(section), key = std::move(key)]() {
      if (std::optional<float> new_value = Accessor::getNullableFloatValue(widget); new_value.has_value())
        sif->SetFloatValue(section.c_str(), key.c_str(), new_value.value());
      else
        sif->DeleteValue(section.c_str(), key.c_str());

      QtHost::SaveSettingsInterface(sif, true, true);
    });
  }
  else
  {
    Accessor::setFloatValue(widget, value);

    Accessor::connectValueChanged(widget, [widget, section = std::move(section), key = std::move(key)]() {
      const float new_value = Accessor::getFloatValue(widget);
      Core::SetBaseFloatSettingValue(section.c_str(), key.c_str(), new_value);
      Host::CommitBaseSettingChanges();
      g_core_thread->applySettings();
    });
  }
}

template<typename WidgetType>
inline void BindWidgetToNormalizedSetting(SettingsInterface* sif, WidgetType* widget, std::string section,
                                          std::string key, float range, float default_value)
{
  using Accessor = SettingAccessor<WidgetType>;

  const float value = Core::GetBaseFloatSettingValue(section.c_str(), key.c_str(), default_value);

  if (sif)
  {
    Accessor::makeNullableInt(widget, static_cast<int>(value * range));

    float sif_value;
    if (sif->FindFloatValue(section.c_str(), key.c_str(), &sif_value))
      Accessor::setNullableIntValue(widget, static_cast<int>(sif_value * range));
    else
      Accessor::setNullableIntValue(widget, std::nullopt);

    Accessor::connectValueChanged(widget, [sif, widget, section = std::move(section), key = std::move(key), range]() {
      if (std::optional<int> new_value = Accessor::getNullableIntValue(widget); new_value.has_value())
        sif->SetFloatValue(section.c_str(), key.c_str(), static_cast<float>(new_value.value()) / range);
      else
        sif->DeleteValue(section.c_str(), key.c_str());

      QtHost::SaveSettingsInterface(sif, true, true);
    });
  }
  else
  {
    Accessor::setIntValue(widget, static_cast<int>(value * range));

    Accessor::connectValueChanged(widget, [widget, section = std::move(section), key = std::move(key), range]() {
      const float new_value = (static_cast<float>(Accessor::getIntValue(widget)) / range);
      Core::SetBaseFloatSettingValue(section.c_str(), key.c_str(), new_value);
      Host::CommitBaseSettingChanges();
      g_core_thread->applySettings();
    });
  }
}

template<typename WidgetType>
inline void BindWidgetToStringSetting(SettingsInterface* sif, WidgetType* widget, std::string section, std::string key,
                                      std::string default_value = std::string())
{
  using Accessor = SettingAccessor<WidgetType>;

  const QString value(
    QString::fromStdString(Core::GetBaseStringSettingValue(section.c_str(), key.c_str(), default_value.c_str())));

  if (sif)
  {
    Accessor::makeNullableString(widget, value);

    std::string_view sif_value;
    if (sif->FindStringValue(section.c_str(), key.c_str(), &sif_value))
      Accessor::setNullableStringValue(widget, QtUtils::StringViewToQString(sif_value));
    else
      Accessor::setNullableStringValue(widget, std::nullopt);

    Accessor::connectValueChanged(widget, [widget, sif, section = std::move(section), key = std::move(key)]() {
      if (std::optional<QString> new_value = Accessor::getNullableStringValue(widget); new_value.has_value())
        sif->SetStringValue(section.c_str(), key.c_str(), new_value->toUtf8().constData());
      else
        sif->DeleteValue(section.c_str(), key.c_str());

      QtHost::SaveSettingsInterface(sif, true, true);
    });
  }
  else
  {
    Accessor::setStringValue(widget, value);

    Accessor::connectValueChanged(widget, [widget, section = std::move(section), key = std::move(key)]() {
      Core::SetBaseStringSettingValue(section.c_str(), key.c_str(),
                                      Accessor::getStringValue(widget).toUtf8().constData());
      Host::CommitBaseSettingChanges();
      g_core_thread->applySettings();
    });
  }
}

template<typename WidgetType, typename DataType>
inline void BindWidgetToEnumSetting(SettingsInterface* sif, WidgetType* widget, std::string section, std::string key,
                                    std::optional<DataType> (*from_string_function)(std::string_view str),
                                    const char* (*to_string_function)(DataType value), DataType default_value)
{
  using Accessor = SettingAccessor<WidgetType>;
  using UnderlyingType = std::underlying_type_t<DataType>;

  const std::string value(
    Core::GetBaseStringSettingValue(section.c_str(), key.c_str(), to_string_function(default_value)));
  const std::optional<DataType> typed_value = from_string_function(value.c_str());

  if (sif)
  {
    Accessor::makeNullableInt(
      widget, typed_value.has_value() ? static_cast<int>(static_cast<UnderlyingType>(typed_value.value())) : 0);

    std::string_view sif_value;
    if (sif->FindStringValue(section.c_str(), key.c_str(), &sif_value))
    {
      const std::optional<DataType> old_setting_value = from_string_function(sif_value);
      if (old_setting_value.has_value())
        Accessor::setNullableIntValue(widget, static_cast<int>(static_cast<UnderlyingType>(old_setting_value.value())));
      else
        Accessor::setNullableIntValue(widget, std::nullopt);
    }
    else
    {
      Accessor::setNullableIntValue(widget, std::nullopt);
    }

    Accessor::connectValueChanged(
      widget, [sif, widget, section = std::move(section), key = std::move(key), to_string_function]() {
        if (std::optional<int> new_value = Accessor::getNullableIntValue(widget); new_value.has_value())
        {
          const char* string_value =
            to_string_function(static_cast<DataType>(static_cast<UnderlyingType>(new_value.value())));
          sif->SetStringValue(section.c_str(), key.c_str(), string_value);
        }
        else
        {
          sif->DeleteValue(section.c_str(), key.c_str());
        }

        QtHost::SaveSettingsInterface(sif, true, true);
      });
  }
  else
  {
    if (typed_value.has_value())
      Accessor::setIntValue(widget, static_cast<int>(static_cast<UnderlyingType>(typed_value.value())));
    else
      Accessor::setIntValue(widget, static_cast<int>(static_cast<UnderlyingType>(default_value)));

    Accessor::connectValueChanged(
      widget, [widget, section = std::move(section), key = std::move(key), to_string_function]() {
        const DataType value = static_cast<DataType>(static_cast<UnderlyingType>(Accessor::getIntValue(widget)));
        const char* string_value = to_string_function(value);
        Core::SetBaseStringSettingValue(section.c_str(), key.c_str(), string_value);
        Host::CommitBaseSettingChanges();
        g_core_thread->applySettings();
      });
  }
}

template<typename WidgetType, typename DataType, typename ValueCountType>
inline void BindWidgetToEnumSetting(SettingsInterface* sif, WidgetType* widget, std::string section, std::string key,
                                    std::optional<DataType> (*from_string_function)(std::string_view str),
                                    const char* (*to_string_function)(DataType value),
                                    const char* (*to_display_name_function)(DataType value), DataType default_value,
                                    ValueCountType value_count, QIcon (*item_icon_function)(DataType value) = nullptr)
{
  using Accessor = SettingAccessor<WidgetType>;
  using UnderlyingType = std::underlying_type_t<DataType>;

  if (item_icon_function)
  {
    for (UnderlyingType i = 0; i < static_cast<UnderlyingType>(value_count); i++)
    {
      Accessor::addOption(widget, to_display_name_function(static_cast<DataType>(i)),
                          item_icon_function(static_cast<DataType>(i)));
    }
  }
  else
  {
    for (UnderlyingType i = 0; i < static_cast<UnderlyingType>(value_count); i++)
      Accessor::addOption(widget, to_display_name_function(static_cast<DataType>(i)));
  }

  const std::string value(
    Core::GetBaseStringSettingValue(section.c_str(), key.c_str(), to_string_function(default_value)));
  const std::optional<DataType> typed_value = from_string_function(value.c_str());

  if (sif)
  {
    Accessor::makeNullableInt(
      widget, typed_value.has_value() ? static_cast<int>(static_cast<UnderlyingType>(typed_value.value())) : 0);

    std::string_view sif_value;
    if (sif->FindStringValue(section.c_str(), key.c_str(), &sif_value))
    {
      const std::optional<DataType> old_setting_value = from_string_function(sif_value);
      if (old_setting_value.has_value())
        Accessor::setNullableIntValue(widget, static_cast<int>(static_cast<UnderlyingType>(old_setting_value.value())));
      else
        Accessor::setNullableIntValue(widget, std::nullopt);
    }
    else
    {
      Accessor::setNullableIntValue(widget, std::nullopt);
    }

    Accessor::connectValueChanged(
      widget, [sif, widget, section = std::move(section), key = std::move(key), to_string_function]() {
        if (std::optional<int> new_value = Accessor::getNullableIntValue(widget); new_value.has_value())
        {
          const char* string_value =
            to_string_function(static_cast<DataType>(static_cast<UnderlyingType>(new_value.value())));
          sif->SetStringValue(section.c_str(), key.c_str(), string_value);
        }
        else
        {
          sif->DeleteValue(section.c_str(), key.c_str());
        }

        QtHost::SaveSettingsInterface(sif, true, true);
      });
  }
  else
  {
    if (typed_value.has_value())
      Accessor::setIntValue(widget, static_cast<int>(static_cast<UnderlyingType>(typed_value.value())));
    else
      Accessor::setIntValue(widget, static_cast<int>(static_cast<UnderlyingType>(default_value)));

    Accessor::connectValueChanged(
      widget, [widget, section = std::move(section), key = std::move(key), to_string_function]() {
        const DataType value = static_cast<DataType>(static_cast<UnderlyingType>(Accessor::getIntValue(widget)));
        const char* string_value = to_string_function(value);
        Core::SetBaseStringSettingValue(section.c_str(), key.c_str(), string_value);
        Host::CommitBaseSettingChanges();
        g_core_thread->applySettings();
      });
  }
}

template<typename DataType, typename ValueCountType>
inline void BindMenuToEnumSetting(QMenu* menu, std::string section, std::string key,
                                  std::optional<DataType> (*from_string_function)(std::string_view str),
                                  const char* (*to_string_function)(DataType value),
                                  const char* (*to_display_name_function)(DataType value), DataType default_value,
                                  ValueCountType value_count)
{
  QActionGroup* group = new QActionGroup(menu);

  const std::optional<DataType> typed_value = from_string_function(
    Core::GetBaseSmallStringSettingValue(section.c_str(), key.c_str(), to_string_function(default_value)));

  // need a shared pointer, otherwise we dupe it a ton...
  struct CallbackData
  {
    std::string section;
    std::string key;
  };
  std::shared_ptr<CallbackData> data = std::make_shared<CallbackData>();
  data->section = std::move(section);
  data->key = std::move(key);

  for (u32 i = 0; i < static_cast<u32>(value_count); i++)
  {
    QAction* action = group->addAction(QString::fromUtf8(to_display_name_function(static_cast<DataType>(i))));
    action->setCheckable(true);
    action->setChecked(typed_value.has_value() && typed_value.value() == static_cast<DataType>(i));
    menu->addAction(action);
    QObject::connect(action, &QAction::triggered, menu, [data, to_string_function, i]() {
      Core::SetBaseStringSettingValue(data->section.c_str(), data->key.c_str(),
                                      to_string_function(static_cast<DataType>(i)));
      Host::CommitBaseSettingChanges();
      g_core_thread->applySettings();
    });
  }
}

inline void BindWidgetToFolderSetting(SettingsInterface* sif, QLineEdit* widget, QAbstractButton* browse_button,
                                      QString browse_title, QAbstractButton* menu_button, std::string section,
                                      std::string key, std::string default_value, bool use_relative = true)
{
  using Accessor = SettingAccessor<QLineEdit>;

  std::string current_path(Core::GetBaseStringSettingValue(section.c_str(), key.c_str(), default_value.c_str()));
  if (current_path.empty())
    current_path = default_value;
  else if (use_relative && !Path::IsAbsolute(current_path))
    current_path = Path::Canonicalize(Path::Combine(EmuFolders::DataRoot, current_path));
  const QString value(QString::fromStdString(current_path));
  Accessor::setStringValue(widget, value);

  // menu button pops up a menu with the less common actions
  QAction* reset_action = nullptr;
  if (menu_button)
  {
    QMenu* const menu = QtUtils::NewPopupMenu(menu_button, false);
    menu->addAction(QIcon(u":/icons/monochrome/svg/open-folder-line.svg"_s),
                    QCoreApplication::translate("SettingWidgetBinder", "Open Folder"), widget, [widget]() {
                      QString path(Accessor::getStringValue(widget));
                      if (!path.isEmpty())
                        QtUtils::OpenURL(widget, QUrl::fromLocalFile(path));
                    });
    reset_action = menu->addAction(QIcon(u":/icons/monochrome/svg/delete-back-2-line.svg"_s),
                                   QCoreApplication::translate("SettingWidgetBinder", "Reset to Default"));
    QObject::connect(menu_button, &QAbstractButton::clicked, menu, [menu_button, menu]() {
      menu->popup(menu_button->mapToGlobal(QPoint(0, menu_button->height())));
    });
  }

  // if we're doing per-game settings, disable editing, we only allow folder changes in the base config
  if (sif)
  {
    widget->setReadOnly(true);
    if (browse_button)
      browse_button->setEnabled(false);
    if (reset_action)
      reset_action->setEnabled(false);
    return;
  }

  auto value_changed = [widget, section = std::move(section), key = std::move(key), default_value, use_relative]() {
    const std::string new_value(widget->text().toStdString());
    if (!new_value.empty())
    {
      if (FileSystem::DirectoryExists(new_value.c_str()) ||
          QtUtils::MessageBoxQuestion(
            widget, QCoreApplication::translate("SettingWidgetBinder", "Confirm Folder"),
            QCoreApplication::translate(
              "SettingWidgetBinder",
              "The chosen directory does not currently exist:\n\n%1\n\nDo you want to create this directory?")
              .arg(QString::fromStdString(new_value))) == QMessageBox::Yes)
      {
        if (use_relative)
        {
          const std::string relative_path(Path::MakeRelative(new_value, EmuFolders::DataRoot));
          Core::SetBaseStringSettingValue(section.c_str(), key.c_str(), relative_path.c_str());
        }
        else
        {
          Core::SetBaseStringSettingValue(section.c_str(), key.c_str(), new_value.c_str());
        }

        Host::CommitBaseSettingChanges();
        QtHost::UpdateFolderPaths();
        return;
      }
    }
    else
    {
      QtUtils::AsyncMessageBox(widget, QMessageBox::Critical,
                               QCoreApplication::translate("SettingWidgetBinder", "Error"),
                               QCoreApplication::translate("SettingWidgetBinder", "Folder path cannot be empty."));
    }

    // reset to old value
    std::string current_path(Core::GetBaseStringSettingValue(section.c_str(), key.c_str(), default_value.c_str()));
    if (current_path.empty())
      current_path = default_value;
    else if (use_relative && !Path::IsAbsolute(current_path))
      current_path = Path::Canonicalize(Path::Combine(EmuFolders::DataRoot, current_path));

    widget->setText(QString::fromStdString(current_path));
  };

  if (browse_button)
  {
    QObject::connect(browse_button, &QAbstractButton::clicked, browse_button,
                     [widget, browse_title = std::move(browse_title), value_changed]() {
                       const QString path = QDir::toNativeSeparators(QDir::cleanPath(
                         QDir::fromNativeSeparators(QFileDialog::getExistingDirectory(widget, browse_title))));
                       if (path.isEmpty())
                         return;

                       widget->setText(path);
                       value_changed();
                     });
  }
  if (reset_action)
  {
    QObject::connect(reset_action, &QAction::triggered, widget,
                     [widget, default_value = std::move(default_value), value_changed]() {
                       widget->setText(QString::fromStdString(default_value));
                       value_changed();
                     });
  }

  widget->connect(widget, &QLineEdit::editingFinished, widget, std::move(value_changed));
}

template<typename WidgetType>
inline void DisconnectWidget(WidgetType* widget)
{
  using Accessor = SettingAccessor<WidgetType>;
  Accessor::disconnect(widget);
}

template<typename WidgetType>
inline void SetAvailability(WidgetType* widget, bool available, QLabel* widget_label = nullptr)
{
  if (available)
    return;

  if (widget_label)
    widget_label->setEnabled(false);

  DisconnectWidget(widget);

  if constexpr (std::is_same_v<WidgetType, QComboBox>)
  {
    widget->clear();
    widget->addItem(QCoreApplication::translate("SettingWidgetBinder", "Incompatible with this game"));
  }
  else if constexpr (std::is_same_v<WidgetType, QLineEdit>)
  {
    widget->setText(QCoreApplication::translate("SettingWidgetBinder", "Incompatible with this game"));
  }
  else if constexpr (std::is_same_v<WidgetType, QCheckBox>)
  {
    widget->setText(QCoreApplication::translate("SettingWidgetBinder", "%1 [incompatible]").arg(widget->text()));
    widget->setCheckState(Qt::Unchecked);
  }
  else if constexpr (std::is_same_v<WidgetType, QSlider>)
  {
    widget->setTickPosition(0);
  }
  else if constexpr (std::is_same_v<WidgetType, QSpinBox> || std::is_same_v<WidgetType, QDoubleSpinBox>)
  {
    widget->setValue(0);
  }

  widget->setEnabled(false);
}

inline void SetForceEnabled(QCheckBox* widget, bool forced)
{
  if (!forced)
    return;

  DisconnectWidget(widget);

  widget->setText(QCoreApplication::translate("SettingWidgetBinder", "%1 [forced]").arg(widget->text()));
  widget->setCheckState(Qt::Checked);
  widget->setEnabled(false);
}

} // namespace SettingWidgetBinder
