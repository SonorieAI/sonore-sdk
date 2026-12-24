// SPDX-License-Identifier: Apache-2.0
// What a test and its stand-in for winmm.dll both know. See fake_winmm.cpp.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

struct FakeWinmm {
  const wchar_t* inputs[4] = {nullptr, nullptr, nullptr, nullptr};
  int numInputs = 0;
  int inputOpen = 0, openedInput = -1;
  uint32_t lastShort = 0;
  int longSent = 0, outputResets = 0;
  std::vector<uint8_t> longBytes; ///< the last one, as it was when the cable had taken it
  bool slowCable = false;         ///< long messages stay queued until fakeSent() or a reset
  int touched = 0;                ///< headers prepared or unprepared while still queued
};
