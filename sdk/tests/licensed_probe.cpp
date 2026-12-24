// SPDX-License-Identifier: Apache-2.0
// Sonore SDK test fixture: a plugin that has to be paid for.
//
// Its page does what a user would when asked for a code -- types one in and
// presses the button -- and says over the bridge what came of it, on a
// parameter a host can read. licensed_editor_test drives it.
//
// The key has 1 for its exponent, which makes a signature nothing but the hash
// it signs, so that the test can write a licence of its own. No real key may.
#include "licensed_probe.h"

#include <sonore/dsp.h>
#include <sonore/plugin.h>

/** Half of full scale, which a demo hisses over and now and then takes away. */
struct SonoreDsp {
  void prepare(const sonore::ProcessSpec&) {}
  void process(sonore::AudioBlock<float>& io, const float*) {
    for (size_t c = 0; c < io.getNumChannels(); ++c)
      for (size_t i = 0; i < io.getNumSamples(); ++i) io.getChannelPointer(c)[i] = 0.5f;
  }
};

#define SONORE_NUM_PARAMS 3
static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {
    {"gain", "Gain", "dB", -60.0f, 6.0f, 0.0f, 0},
    {"probe", "Probe", "", 0.0f, 1.0f, 0.0f, 0},
    {"analyzer", "Analyzer", "", 0.0f, 1.0f, 0.0f, 0},
};
static const sonore::PluginDescriptor kDesc = [] {
  sonore::PluginDescriptor d = {
      "com.sonorie.test.licensedprobe", "Sonore Licensed Probe", "Sonorie", "1.0.0",
      "Test fixture: its page asks to be activated.", "https://sonorie.com",
      false, kParamTable, SONORE_NUM_PARAMS,
  };
#if defined(SONORE_PROBE_NATIVE)
  d.editor = sonore::EditorKind::Native; // and the page only to be activated in
#endif
  return d;
}();

// The page also asks for its spectrum, and says on the third parameter when it
// has been sent one: another thing only CLAP's editor used to answer.
//
// 0.25 once it has been asked for a code and told that this one is none; 0.5 if
// half a second after loading nobody has asked it for anything.
#define SONORE_UI_HTML                                                                    \
  R"HTML(<!doctype html><html><head><meta charset="utf-8"></head><body><script>
window.addEventListener('sonore:ready', function () {
  var pressed = false, done = false, since = Date.now();
  function say(v) { done = true; sonore.begin('probe'); sonore.set('probe', v); sonore.end('probe'); }
  var heard = false;
  sonore.onSpectrum(function (out) {
    if (heard || !out || out.length !== 256) return;
    heard = true; sonore.begin('analyzer'); sonore.set('analyzer', 1); sonore.end('analyzer');
  });
  setInterval(function () {
    if (done) return;
    var page = window.__sonoreLicense && window.__sonoreLicense.el;
    if (!page) { if (Date.now() - since > 500) say(0.5); return; }
    if (!pressed) {
      pressed = true;
      page.querySelector('textarea').value = 'SNRA1-nonsense';
      page.querySelector('button').click();
    } else if (page.textContent.indexOf('does not look like a Sonorie') >= 0) say(0.25);
  }, 20);
});
</script></body></html>)HTML"

#include <sonore/formats.h>
