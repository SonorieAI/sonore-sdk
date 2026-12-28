// SPDX-License-Identifier: Apache-2.0
// Sonore SDK test fixture: a Windows library that needs another beside it.
//
// Built twice. With SONORE_FIXTURE_BESIDE it is the one that is needed; without,
// the one system_test opens, which loads only when the other is found.
#if defined(SONORE_FIXTURE_BESIDE)
extern "C" __declspec(dllexport) int sonoreFixtureBeside() { return 42; }
#else
extern "C" __declspec(dllimport) int sonoreFixtureBeside();
extern "C" __declspec(dllexport) int sonoreFixtureAnswer() { return sonoreFixtureBeside(); }
#endif
