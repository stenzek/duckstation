// SPDX-FileCopyrightText: 2019-2024 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#pragma once

#include "lightgun_controller.h"
#include "timing_event.h"

#include <memory>

class TimingEvent;

class Justifier final : public LightgunController
{
public:
  enum class Binding : u8
  {
    Trigger = 0,
    Start = 1,
    Back = 2,
    ShootOffscreen = 3,
    ButtonCount = 4,

    RelativeLeft = 4,
    RelativeRight = 5,
    RelativeUp = 6,
    RelativeDown = 7,
    BindingCount = 8,
  };

  static const Controller::ControllerInfo INFO;

  Justifier(u32 index);
  ~Justifier() override;

  static std::unique_ptr<Justifier> Create(u32 index);

  void Reset() override;
  bool DoState(StateWrapper& sw, bool apply_input_state) override;

  void LoadSettings(const SettingsInterface& si, const char* section, bool initial) override;

private:
  u8 GetIDByte() const override;
  bool BeginCommand(u8 command) override;
  void ProcessCommandByte(u32 step, u8 data_in) override;

  void SetShootOffscreen(bool pressed) override;
  void UpdatePosition();
  void UpdateIRQEvent();
  void IRQEvent();

  static constexpr s8 DEFAULT_LINE_OFFSET = -12;
  static constexpr s16 DEFAULT_TICK_OFFSET = 50;

  // Number of lines that the IRQ triggers on.
  static constexpr s32 NUM_IRQ_LINES = 7;

  // For an off-screen shot, the gun is out of bounds for the first 5 frames, then the trigger is held for 5 frames, and
  // released for the last 5 frames. These are the number of frames left at the start of each.
  static constexpr u8 OFFSCREEN_OOB_FRAMES = 15;
  static constexpr u8 OFFSCREEN_TRIGGER_FRAMES = 10;
  static constexpr u8 OFFSCREEN_RELEASE_FRAMES = 5;

  s8 m_line_offset = 0;
  s16 m_tick_offset = 0;

  u16 m_irq_first_line = 0;
  u16 m_irq_last_line = 0;
  u32 m_irq_tick = 0; // in CPU ticks, scales with overclocking

  u8 m_shoot_offscreen = 0;
  bool m_position_valid = false;
  bool m_irq_enabled = false;

  TimingEvent m_irq_event;
};
