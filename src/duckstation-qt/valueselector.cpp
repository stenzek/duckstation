// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#include "valueselector.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QRegularExpression>
#include <QtWidgets/QComboBox>
#include <QtWidgets/QHBoxLayout>
#include <QtWidgets/QLineEdit>
#include <QtWidgets/QPushButton>

#include <algorithm>

#include "moc_valueselector.cpp"

// Time between steps in milliseconds when a button is held.
static constexpr int MAX_REPEAT_INTERVAL = 100;
static constexpr int MIN_REPEAT_INTERVAL = 30;

ValueSelector::ValueSelector(QWidget* parent /* = nullptr */) : QWidget(parent), m_suffix(QStringLiteral("%"))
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
  connect(m_combo, &QComboBox::textActivated, this, &ValueSelector::onTextCommitted);
  connect(m_combo->lineEdit(), &QLineEdit::editingFinished, this, &ValueSelector::onTextCommitted);
  connect(m_decrease, &QPushButton::pressed, this, [this]() { onStepPressed(-1); });
  connect(m_increase, &QPushButton::pressed, this, [this]() { onStepPressed(1); });

  // Repeat while held, getting faster over time. The released signal is also sent for each repeat.
  for (QPushButton* const button : {m_decrease, m_increase})
  {
    button->setAutoRepeat(true);
    button->setAutoRepeatInterval(MAX_REPEAT_INTERVAL);
    connect(button, &QPushButton::released, this, [button]() {
      button->setAutoRepeatInterval(button->isDown() ?
                                      std::max(button->autoRepeatInterval() * 95 / 100, MIN_REPEAT_INTERVAL) :
                                      MAX_REPEAT_INTERVAL);
    });
  }

  updateDisplay();
}

ValueSelector::~ValueSelector() = default;

void ValueSelector::setRange(int minimum, int maximum)
{
  m_minimum = minimum;
  m_maximum = maximum;
  updateDisplay();
}

void ValueSelector::setSuffix(const QString& suffix)
{
  m_suffix = suffix;
  updateDisplay();
}

void ValueSelector::setStep(int step)
{
  m_step = step;
}

void ValueSelector::setStepOrigin(int value)
{
  m_step_origin = value;
}

void ValueSelector::addPreset(int value, const QString& text /* = {} */)
{
  m_combo->addItem(text.isEmpty() ? (QString::number(value) + m_suffix) : text, value);
  updateDisplay();
}

void ValueSelector::setGlobalValue(int value)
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

int ValueSelector::effectiveValue() const
{
  return m_value.value_or(m_global_value.value_or(m_minimum));
}

void ValueSelector::setValue(std::optional<int> value)
{
  m_value = value;
  updateDisplay();
}

QString ValueSelector::getValueText(int value) const
{
  const int index = m_combo->findData(value);
  return (index >= 0) ? m_combo->itemText(index) : (QString::number(value) + m_suffix);
}

void ValueSelector::onTextCommitted()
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

  // Ignore the suffix, or anything else that isn't a digit.
  bool ok;
  const int value = QString(text).remove(QRegularExpression(QStringLiteral("\\D"))).toInt(&ok);
  if (!ok)
  {
    // Not a number, revert to the current value.
    updateDisplay();
    return;
  }

  commitValue(std::clamp(value, m_minimum, m_maximum));
}

void ValueSelector::onStepPressed(int direction)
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

void ValueSelector::commitValue(std::optional<int> value)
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

void ValueSelector::updateDisplay()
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
