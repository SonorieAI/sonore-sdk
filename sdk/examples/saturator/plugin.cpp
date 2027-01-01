// SPDX-License-Identifier: Apache-2.0
// Sonore SDK example: a stereo saturator built exactly the way a GENERATED
// plugin is: a `SonoreDsp` against the toolkit, a parameter table, a descriptor,
// then the format wrapper. Nothing here is special-cased for being an example.
#define SONORE_NUM_PARAMS 4

#include <sonore/dsp.h>

struct SonoreDsp {
  sonore::Smooth driveSm, toneSm, mixSm, outSm;
  sonore::Biquad toneL, toneR;
  sonore::DcBlocker dcL, dcR;
  sonore::Oversampler2x osL, osR;
  // The nonlinearity runs oversampled, so the wet path comes out late. At the
  // default 100% mix that is invisible; anywhere in between it combs the dry
  // against the wet. The reverb example is where this was found.
  sonore::CompensatedDryWetMixer<2, 64> mixer;
  float lastTone = -1.0f;
  float sampleRate = 48000.0f;
  // Put on the controls in the first block after a (re)start, rather than
  // gliding to them from unity: a host prepares or resets at every start of
  // play, and a track turned down was heard at full level for that glide.
  bool arrived = false;

  void prepare(const sonore::ProcessSpec& spec) {
    const float sr = (float) spec.sampleRate;
    sampleRate = sr;
    driveSm.setup(sr, 12.0f); driveSm.snap(1.0f);
    toneSm.setup(sr, 20.0f);  toneSm.snap(6000.0f);
    mixSm.setup(sr, 12.0f);   mixSm.snap(1.0f);
    outSm.setup(sr, 12.0f);   outSm.snap(1.0f);
    toneL.setSampleRate(sr); toneR.setSampleRate(sr);
    toneL.reset(); toneR.reset();
    dcL.setSampleRate(sr); dcR.setSampleRate(sr);
    dcL.reset(); dcR.reset();
    osL.reset(); osR.reset();
    mixer.setSampleRate(sr);
    mixer.setWetLatency(sonore::Oversampler2x::latencySamples());
    lastTone = -1.0f;
    arrived = false;
  }

  /** The oversampler delays the signal, so the plugin says so. Without this
   *  the host cannot time-align it and every parallel mix it sits in is
   *  smeared, silently, which is the worst kind. (A saturator that would
   *  rather have none can use sonore::OversamplerIir instead: minimum phase,
   *  no latency to report, and a quarter of the multiplies.) */
  int latencySamples() const { return sonore::Oversampler2x::latencySamples(); }

  /** This plugin declared NO tail until the host test stopped assuming and
   *  started measuring: it found 2964 samples still coming out after the input
   *  went silent. The DC blocker is the reason: a 10 Hz corner takes over a
   *  hundred milliseconds to settle, and everything else in the chain is fast.
   *  A host told there is no tail cuts all of it on stop and on export. */
  int tailSamples() const { return sonore::DcBlocker::tailSamples(sampleRate); }

  void process(sonore::AudioBlock<float>& io, const float* p) {
    const size_t n = io.getNumSamples();
    float* L = io.getChannelPointer(0);
    float* R = io.getNumChannels() > 1 ? io.getChannelPointer(1) : L;

    // Coefficients are rebuilt only when the control actually moved: a filter
    // factory called every block is what the real-time lint flags.
    const float toneTarget = p[1];
    if (std::fabs(toneTarget - lastTone) > 0.5f) {
      toneL.lowpass(toneTarget, 0.707f);
      toneR.lowpass(toneTarget, 0.707f);
      lastTone = toneTarget;
    }
    mixer.setMix(p[2] * 0.01f); // the control is a percentage

    // Once per block: the control is constant across it, and the smoother
    // does the ramp, so the dB-to-gain power need not run per sample.
    const float outTarget = sonore::dbToGain(p[3]);
    if (!arrived) {
      driveSm.snap(p[0]);
      outSm.snap(outTarget);
      arrived = true;
    }
    for (size_t i = 0; i < n; ++i) {
      const float drive = driveSm.next(p[0]);
      const float outGain = outSm.next(outTarget);
      const float dryL = L[i], dryR = R[i];

      // The nonlinearity runs oversampled: that is what keeps the aliasing
      // probe clean at high drive.
      float wetL = osL.process(dryL, [drive](float x) { return std::tanh(x * drive); });
      float wetR = osR.process(dryR, [drive](float x) { return std::tanh(x * drive); });

      wetL = dcL.process(toneL.process(wetL));
      wetR = dcR.process(toneR.process(wetR));

      L[i] = mixer.process(0, dryL, wetL) * outGain;
      R[i] = mixer.process(1, dryR, wetR) * outGain;
    }
  }
};

#include <sonore/plugin.h>

static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {
    {"drive", "Drive", "x", 1.0f, 20.0f, 2.0f, 0},
    {"tone", "Tone", "Hz", 500.0f, 18000.0f, 6000.0f, 0},
    {"mix", "Mix", "%", 0.0f, 100.0f, 100.0f, 0},
    {"output", "Output", "dB", -24.0f, 12.0f, 0.0f, 0},
};

// Factory presets: drive, tone, mix, output, in the contract's index order.
// Compiled in, so they can never go missing or drift from the parameter set
// that shipped with them.
#include <sonore/presets.h>

static const float kPresetWarm[SONORE_NUM_PARAMS] = {2.5f, 5000.0f, 60.0f, 0.0f};
static const float kPresetCrunch[SONORE_NUM_PARAMS] = {8.0f, 8000.0f, 100.0f, -3.0f};
static const float kPresetDestroy[SONORE_NUM_PARAMS] = {18.0f, 12000.0f, 100.0f, -6.0f};

static const sonore::Preset kPresets[] = {
    {"Warm Glue", kPresetWarm, SONORE_NUM_PARAMS},
    {"Crunch", kPresetCrunch, SONORE_NUM_PARAMS},
    {"Destroy", kPresetDestroy, SONORE_NUM_PARAMS},
};

static const sonore::PluginDescriptor kDesc = {
    "com.sonorie.example.saturator",
    "Sonore Saturator",
    "Sonorie",
    "1.0.0",
    "Oversampled stereo saturation with tone and mix.",
    "https://sonorie.com",
    false, // effect
    kParamTable,
    SONORE_NUM_PARAMS,
    kPresets,
    (int) (sizeof(kPresets) / sizeof(kPresets[0])),
    "distortion", // -> lv2:DistortionPlugin and friends per format
};

// The faceplate, as a web page rather than native controls: one self-contained
// HTML document, bound to the parameters through `window.sonore`, the same
// bridge and the same markup as the studio preview. It is drawn to match the
// SDK's own look (gfx/lookandfeel_sonore.h), dark and light; the colours are
// the variables at the top.
#define SONORE_UI_WIDTH 620
#define SONORE_UI_HEIGHT 300
#define SONORE_UI_HTML                                                                     \
  R"HTML(<!doctype html><html lang="en"><head><meta charset="utf-8"><style>
  :root{--bg:#050507;--card:#0d0d11;--line:#212127;--ink:#fff;--dim:#a1a1aa;--accent:#6e8bff;--glow:#56c2ff;
        --rest:rgba(255,255,255,.09);--top:#26262c;--low:#111115;--rim:rgba(255,255,255,.2);--shade:rgba(0,0,0,.7)}
  .light{--bg:#f4f4f7;--card:#fbfbfd;--line:#dcdce3;--ink:#1c1c1f;--dim:#62626b;--accent:#4f6bf0;--glow:#1e9beb;
         --rest:rgba(0,0,0,.1);--top:#fff;--low:#e9e9ee;--rim:#b4b4be;--shade:rgba(20,20,40,.18)}
  *{box-sizing:border-box}
  /* A border and not padding: in a plugin window the page reaches the frame, so the body's padding is taken off. */
  body{margin:0;height:100vh;border:solid var(--bg);border-width:14px 18px 18px;display:flex;flex-direction:column;gap:12px;overflow:hidden;
       background:var(--bg);color:var(--ink);font:13px/1.4 "Segoe UI",system-ui,sans-serif;user-select:none}
  header{display:flex;align-items:center;justify-content:space-between}
  h1{margin:0;font-size:18px;font-weight:400}
  button{height:26px;width:72px;border:1px solid var(--line);border-radius:7px;font:inherit;color:inherit;
         background:linear-gradient(var(--top),var(--low));box-shadow:0 1px 3px var(--shade)}
  .light button{border-color:var(--accent)}
  .card{flex:1;display:flex;align-items:center;background:var(--card);border:1px solid var(--line);border-radius:12px}
  .knob{flex:1;text-align:center}
  .dial{position:relative;width:84px;height:84px;margin:6px auto;border-radius:50%;cursor:ns-resize;touch-action:none}
  .dial svg{position:absolute;inset:0}
  .dial path{fill:none;stroke:var(--rest);stroke-width:3;stroke-linecap:round}
  .dial path+path{stroke:var(--accent)}
  .cap{position:absolute;inset:10px;border-radius:50%;border:1px solid var(--rim);
       background:radial-gradient(circle at 50% 35%,var(--top),var(--low));box-shadow:0 2px 5px var(--shade)}
  .cap i{position:absolute;left:50%;top:8px;width:2.5px;height:15px;margin-left:-1.25px;border-radius:2px;
         background:var(--ink);transform-origin:50% 23px}
  :focus{outline:none} :focus-visible{outline:1.5px solid var(--accent);outline-offset:2px}
  .meter{height:14px;position:relative;
         background:linear-gradient(90deg,var(--accent) 35%,var(--glow) 75%,var(--ink))}
  .meter span{position:absolute;inset:0 0 0 auto;width:100%;background:var(--bg)}
  .meter span::before{content:"";position:absolute;inset:0;background:var(--rest)}
  .meter::after{content:"";position:absolute;inset:0;
                background:repeating-linear-gradient(90deg,transparent 0 3px,var(--bg) 3px 4px)}
  </style></head><body>
  <header><h1>Sonore Saturator</h1><button id="light" aria-pressed="false">Light</button></header>
  <div class="card" id="row"></div>
  <div class="meter" aria-hidden="true"><span id="off"></span></div>
  <script>
  document.getElementById('light').onclick = function () {
    this.setAttribute('aria-pressed', document.documentElement.classList.toggle('light'));
  };
  window.addEventListener('sonore:ready', function () {
    var row = document.getElementById('row');
    // Three quarters of a circle, as long as 100 to the dash pattern below.
    var arc = '<path pathLength="100" d="M14.4 69.6A39 39 0 1 1 69.6 69.6"/>';
    sonore.params.forEach(function (p, i) {
      var wrap = document.createElement('div'); wrap.className = 'knob';
      wrap.innerHTML = '<div class="name"></div><div class="dial" tabindex="0" role="slider"><svg viewBox="0 0 84 84">' +
                       arc + arc + '</svg><div class="cap"><i></i></div></div><div class="val"></div>';
      row.appendChild(wrap);
      var dial = wrap.querySelector('.dial'), value = wrap.querySelectorAll('path')[1];
      var pointer = wrap.querySelector('i'), val = wrap.querySelector('.val');
      wrap.querySelector('.name').textContent = p.label;
      dial.setAttribute('aria-label', p.label);
      dial.setAttribute('aria-valuemin', p.min);
      dial.setAttribute('aria-valuemax', p.max);

      var show = function (v) {
        var at = (v - p.min) / (p.max - p.min);
        pointer.style.transform = 'rotate(' + (-135 + at * 270) + 'deg)';
        value.style.strokeDasharray = at * 100 + ' 200';
        value.style.visibility = at > 0 ? 'visible' : 'hidden'; // a round cap is a dot at nothing
        val.textContent = sonore.format(i, v); // same text the host shows
        dial.setAttribute('aria-valuenow', v);
        dial.setAttribute('aria-valuetext', val.textContent);
      };
      var put = function (v) {
        v = Math.max(p.min, Math.min(p.max, v));
        sonore.set(i, v); show(v);
      };
      // One edit of its own, which the host records as one: a key, a reset.
      var step = function (v) { sonore.begin(i); put(v); sonore.end(i); };
      show(p.value);

      // Vertical drag, the hardware convention. Shift = fine.
      var dragging = false, lastY = 0;
      dial.addEventListener('pointerdown', function (e) {
        dragging = true; lastY = e.clientY; dial.setPointerCapture(e.pointerId);
        sonore.begin(i);
      });
      dial.addEventListener('pointermove', function (e) {
        if (!dragging) return;
        var travel = (p.max - p.min) / (e.shiftKey ? 900 : 180);
        put(sonore.get(i) + (lastY - e.clientY) * travel);
        lastY = e.clientY;
      });
      var release = function (e) {
        if (!dragging) return;
        dragging = false; sonore.end(i);
        try { dial.releasePointerCapture(e.pointerId); } catch (err) {}
      };
      dial.addEventListener('pointerup', release);
      dial.addEventListener('pointercancel', release);
      dial.addEventListener('dblclick', function () { step(p.default); });
      dial.addEventListener('keydown', function (e) {
        var way = { ArrowUp: 1, ArrowRight: 1, ArrowDown: -1, ArrowLeft: -1 }[e.key];
        if (!way) return;
        e.preventDefault();
        step(sonore.get(i) + way * (p.max - p.min) / 100);
      });

      // (values, index, value), as the bridge calls it. Read as (index,
      // value), j was the values object and never i: no knob here moved when
      // the host automated, loaded a preset or restored a session.
      sonore.on(function (values, j, v) { if (j === i) show(v); });
    });

    var off = document.getElementById('off');
    sonore.onLevel(function (level) { off.style.width = 100 - Math.min(100, level * 100) + '%'; });
  });
  </script></body></html>)HTML"

#include <sonore/formats.h> // CLAP, and every format this target is built as
