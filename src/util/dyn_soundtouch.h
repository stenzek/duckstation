// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#pragma once

#include <soundtouch/SoundTouchDLL.h>

class Error;

#define DYN_SOUNDTOUCH_FUNCTIONS(X)                                                                                    \
  X(createInstance)                                                                                                    \
  X(destroyInstance)                                                                                                   \
  X(setSampleRate)                                                                                                     \
  X(setChannels)                                                                                                       \
  X(setSetting)                                                                                                        \
  X(getSetting)                                                                                                        \
  X(setRate)                                                                                                           \
  X(setTempo)                                                                                                          \
  X(clear)                                                                                                             \
  X(putSamples)                                                                                                        \
  X(receiveSamples)                                                                                                    \
  X(numSamples)

struct DynSoundTouch
{
#define ADD_FUNC(F) decltype(&::soundtouch_##F) F;
  DYN_SOUNDTOUCH_FUNCTIONS(ADD_FUNC)
#undef ADD_FUNC

  bool Open(Error* error);
};

extern DynSoundTouch g_dyn_soundtouch;
