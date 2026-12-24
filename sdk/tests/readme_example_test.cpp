// SPDX-License-Identifier: Apache-2.0
// The README's plugin, as it stands there.
//
// CMakeLists.txt cuts the first C++ block out of README.md and this builds it
// and listens to it. Everybody starts from that text, and the template tests
// build the template, not the README: the two can drift apart, and the one a
// reader copies is the README's.
#include "readme_example.cpp"

#include <cmath>
#include <cstdio>
#include <vector>

int main() {
  int failures = 0;
  const auto check = [&](bool ok, const char* what) {
    std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++failures;
  };
  static SonoreDsp dsp;
  sonore::ProcessSpec spec;
  spec.sampleRate = 48000.0;
  spec.maximumBlockSize = 480;
  spec.numChannels = 2;

  // The level of each side for a tone in both, relative to the tone, over
  // the second half of two seconds.
  const auto play = [&](float hz, float cutoff, float gainDb, double (&rms)[2]) {
    dsp.prepare(spec);
    const float params[SONORE_NUM_PARAMS] = {cutoff, gainDb};
    std::vector<float> l(480), r(480);
    float* ch[2] = {l.data(), r.data()};
    rms[0] = rms[1] = 0.0;
    long at = 0;
    for (int b = 0; b < 200; ++b) {
      for (size_t i = 0; i < 480; ++i, ++at)
        l[i] = r[i] = 0.5f * (float) std::sin(6.283185307179586 * hz * (double) at / 48000.0);
      sonore::AudioBlock<float> block(ch, 2, 480);
      dsp.process(block, params);
      for (size_t i = 0; b >= 100 && i < 480; ++i) {
        rms[0] += (double) l[i] * l[i];
        rms[1] += (double) r[i] * r[i];
      }
    }
    for (double& x : rms) x = std::sqrt(x / (100.0 * 480.0)) / (0.5 / std::sqrt(2.0));
  };

  double level[2];
  play(100.0f, 1000.0f, 0.0f, level);
  check(std::fabs(level[0] - 1.0) < 0.02 && std::fabs(level[1] - 1.0) < 0.02,
        "what is under the cutoff stays, on both sides");
  play(8000.0f, 1000.0f, 0.0f, level);
  check(level[0] < 0.03 && level[1] < 0.03, "what is over it goes, on both sides");
  play(100.0f, 1000.0f, -12.0f, level);
  const double quarter = std::pow(10.0, -12.0 / 20.0);
  check(std::fabs(level[0] - quarter) < 0.01 && std::fabs(level[1] - quarter) < 0.01,
        "the gain is in dB, on both sides");
  if (failures == 0) std::printf("SONORE README EXAMPLE TEST PASSED\n");
  return failures == 0 ? 0 : 1;
}
