// SPDX-License-Identifier: Apache-2.0
// What a test and its stand-in for winmm.dll both know. See fake_winmm.cpp.
#pragma once

#include <cstddef>
#include <cstdint>

struct FakeWinmm {
  const wchar_t* inputs[4] = {nullptr, nullptr, nullptr, nullptr};
  int numInputs = 0;
  int inputOpen = 0, openedInput = -1;
  uint32_t lastShort = 0;
  int longSent = 0, longBytes = 0, outputResets = 0;
};
