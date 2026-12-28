// SPDX-License-Identifier: Apache-2.0
// A DSP that asks for what the full context promises and says what it got.
// Built for the browser by wasm_build_test.mjs, which is where it is judged.
#include <sonore/dsp.h>

struct SonoreDsp {
  void prepare(const sonore::ProcessSpec&) {}
  void process(sonore::ProcessContext& ctx, const float*) {
    float* out = ctx.main.getChannelPointer(0);
    sonore::AudioBlock<float>& extra = ctx.auxOut(3);
    extra.clear();
    out[0] = (float) extra.getNumChannels();
    out[1] = ctx.expression ? (float) ctx.expression->getNumEvents() : -1.0f;
    out[2] = (float) (int) ctx.roleOf(0);
    out[3] = (float) (int) ctx.roleOf(1);
  }
};

#define SONORE_NUM_PARAMS 1
