// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "percentselector.h"

#include <QtCore/QCoreApplication>
#include <QtWidgets/QComboBox>
#include <QtWidgets/QHBoxLayout>
#include <QtWidgets/QLineEdit>
#include <QtWidgets/QPushButton>

#include <algorithm>

#include "moc_percentselector.cpp"

PercentSelector::PercentSelector(QWidget* parent /* = nullptr */) : QWidget(parent)
{
  QHBoxLayout* const layout = new QHBoxLayout(this);
  layout->setContentsMargins(0, 0, 0, 0);

  m_decrease = new QPushButton(QIcon(QStringLiteral(":/icons/monochrome/svg/subtract-line.svg")), QString(), this);
  layout->addWidget(m_decrease);

  m_combo = new QComboBox(this);
  m_combo->setEditable(true);
  m_combo->setInsertPolicy(QComboBox::NoInsert);
  layout->addWidget(m_combo, 1);

  m_increase = new QPushButton(QIcon(QStringLiteral(":/icons/monochrome/svg/add-line.svg")), QString(), this);
  layout->addWidget(m_increase);

  // Typed values are committed on enter or focus loss, dropdown selections immediately.
  connect(m_combo, &QComboBox::textActivated, this, &PercentSelector::onTextCommitted);
  connect(m_combo->lineEdit(), &QLineEdit::editingFinished, this, &PercentSelector::onTextCommitted);
  connect(m_decrease, &QPushButton::clicked, this, [this]() { onStepClicked(-1); });
  connect(m_increase, &QPushButton::clicked, this, [this]() { onStepClicked(1); });

  updateDisplay();
}

PercentSelector::~PercentSelector() = default;

void PercentSelector::setRange(int minimum, int maximum)
{
  m_minimum = minimum;
  m_maximum = maximum;
  updateDisplay();
}

void PercentSelector::setStep(int step)
{
  m_step = step;
}

void PercentSelector::setStepOrigin(int value)
{
  m_step_origin = value;
}

void PercentSelector::addPreset(int value, const QString& text /* = {} */)
{
  m_combo->addItem(text.isEmpty() ? QStringLiteral("%1%").arg(value) : text, value);
  updateDisplay();
}

void PercentSelector::setGlobalValue(int value)
{
  const QString text =
    QCoreApplication::translate("SettingWidgetBinder", "Use Global Setting [%1]").arg(getValueText(value));
  if (m_global_value.has_value())
    m_combo->setItemText(0, text);
  else
    m_combo->insertItem(0, text);

  m_global_value = value;
  updateDisplay();
}

int PercentSelector::effectiveValue() const
{
  return m_value.value_or(m_global_value.value_or(m_minimum));
}

void PercentSelector::setValue(std::optional<int> value)
{
  m_value = value;
  updateDisplay();
}

QString PercentSelector::getValueText(int value) const
{
  const int index = m_combo->findData(value);
  return (index >= 0) ? m_combo->itemText(index) : QStringLiteral("%1%").arg(value);
}

void PercentSelector::onTextCommitted()
{
  const QString text = m_combo->currentText().trimmed();
  if (m_global_value.has_value() && text == m_combo->itemText(0))
  {
    commitValue(std::nullopt);
    return;
  }

  // Preset text, e.g. "Unlimited".
  if (const int index = m_combo->findText(text, Qt::MatchFixedString); index >= 0)
  {
    if (const QVariant item_data = m_combo->itemData(index); item_data.isValid())
    {
      commitValue(item_data.toInt());
      return;
    }
  }

  QStringView number(text);
  if (number.endsWith(QLatin1Char('%')))
    number.chop(1);

  bool ok;
  const int value = number.trimmed().toInt(&ok);
  if (!ok)
  {
    // Not a number, revert to the current value.
    updateDisplay();
    return;
  }

  commitValue(std::clamp(value, m_minimum, m_maximum));
}

void PercentSelector::onStepClicked(int direction)
{
  const int value = effectiveValue();
  if (value < m_minimum || value > m_maximum)
  {
    commitValue(std::clamp(m_step_origin, m_minimum, m_maximum));
    return;
  }

  // Snap values that are not a multiple of the step to the next multiple in that direction.
  const int new_value =
    (direction > 0) ? (((value / m_step) + 1) * m_step) : (((value + m_step - 1) / m_step - 1) * m_step);
  commitValue(std::clamp(new_value, m_minimum, m_maximum));
}

void PercentSelector::commitValue(std::optional<int> value)
{
  if (m_value == value)
  {
    updateDisplay();
    return;
  }

  m_value = value;
  updateDisplay();
  emit valueChanged(value);
}

void PercentSelector::updateDisplay()
{
  const int value = effectiveValue();
  {
    const QSignalBlocker sb(m_combo);
    if (!m_value.has_value() && m_global_value.has_value())
    {
      m_combo->setCurrentIndex(0);
      m_combo->setEditText(m_combo->itemText(0));
    }
    else
    {
      m_combo->setCurrentIndex(m_combo->findData(value));
      m_combo->setEditText(getValueText(value));
    }
  }

  m_decrease->setEnabled(value > m_minimum && value <= m_maximum);
  m_increase->setEnabled(value < m_maximum);
}
