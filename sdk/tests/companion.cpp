// SPDX-License-Identifier: Apache-2.0
// Two libraries: one that a plugin brings along, and the plugin that needs it.
#if defined(SONORE_TEST_COMPANION)
extern "C" __declspec(dllexport) int companionAnswer() { return 42; }
#else
extern "C" __declspec(dllimport) int companionAnswer();
extern "C" __declspec(dllexport) int needyAnswer() { return companionAnswer(); }
#endif
