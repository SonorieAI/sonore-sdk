# Parameters and state

How a plugin declares its parameters, the controls a host can automate, and
what a saved session brings back.

## The parameter table

A plugin's parameters are a `sonore::ParamInfo` table that the descriptor points
at. Its fields, in the order an aggregate initialiser fills them:

| Field | |
| --- | --- |
| `id`, `label`, `unit` | a stable machine id (never shown), the name a user reads, a unit such as `"dB"` |
| `minValue`, `maxValue`, `defaultValue` | the range and default, in PLAIN units: the numbers the user sees |
| `stepCount` | above 0, a stepped control with that many positions; 0 is continuous |
| `group` | a display group such as `"Filter"`; each format has a place for it |
| `valueNames`, `numValueNames` | what each step is called, so automation reads "Highpass" rather than "2" |
| `automatable`, `hidden`, `readOnly` | whether a host may record it, show it, or write it |
| `skew` | how the range spreads over a knob's travel; `sonore::skewForCentre(min, max, centre)` computes it |
| `modulatable`, `modulatablePerNote` | whether a CLAP host may modulate it, for the whole plugin or note by note ([MIDI and MPE](midi-and-mpe.md)) |

**The table is positional.** A parameter's index is its identity to every host
and in every saved session. A shipped plugin only ever appends rows: reordering
or removing one makes old sessions load values into the wrong controls.

Values become text through `sonore::formatParamValue`, and typed text becomes a
value again through `sonore::parseParamValue`. The wrappers and the native
editor both use them, and a web page's `sonore.format` follows the same rule,
so the host's readout, the knob and the page never disagree.

**Do not add a bypass of your own.** An effect has one in every format already:
it is the host's own bypass button, it fades instead of clicking, it keeps the
plugin's latency, and it is saved with the session. A parameter called "Bypass"
beside it is a second one in the host's list. Add a control like it only when it
means something else, such as leaving one stage out, and name it after that. An
instrument has none; hosts switch a track off themselves.

## A latency or a tail that follows a control

A host opens a session, prepares the plugin and asks how late it is and how long
it rings on, all before the first `process()`. A look-ahead or a decay that
follows a parameter is therefore worked out in `prepare()` as well. It is handed
the settings in `spec.params`: plain values in the table's order, as `process()`
gets them, valid only during the call, and null when whoever calls it has none to
give.

```cpp
// test-run
#define SONORE_NUM_PARAMS 1
#include <sonore/dsp.h>

struct SonoreDsp {
  sonore::DelayLine<2048> delay[2]; // 10 ms at up to 192 kHz
  double sampleRate = 48000.0;
  int lookahead = 0;

  void setLookahead(float ms) { lookahead = (int) (0.001 * ms * sampleRate + 0.5); }

  void prepare(const sonore::ProcessSpec& spec) {
    sampleRate = spec.sampleRate;
    for (auto& d : delay) d.reset();
    if (spec.params) setLookahead(spec.params[0]);
  }
  void process(sonore::AudioBlock<float>& io, const float* p) {
    setLookahead(p[0]); // it may move while the plugin runs
    for (size_t c = 0; c < io.getNumChannels() && c < 2; ++c)
      for (size_t i = 0; i < io.getNumSamples(); ++i) {
        float& x = io.getChannelPointer(c)[i];
        delay[c].write(x);
        x = delay[c].read((float) (lookahead + 1));
      }
  }
  int latencySamples() const { return lookahead; }
};

#include <sonore/plugin.h>

static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {
    {"lookahead", "Look-ahead", "ms", 0.0f, 10.0f, 2.0f},
};
static const sonore::PluginDescriptor kDesc = {
    "com.mycompany.lookahead", "Look-ahead", "My Company", "1.0.0", "", "",
    false, kParamTable, SONORE_NUM_PARAMS,
};

#include <sonore/formats.h>
```

A DSP that works them out in `process()` alone opens a saved session with the
latency of the defaults: the track is out of line until the host has restarted
the plugin, and a bounce made at once stays so. In LV2 and AAX `prepare()` may
still see the defaults: an LV2 host hands a plugin its parameters with the first
block and reads the latency after it, and Pro Tools restores a session after the
plugin was prepared and is told the latency once a block has run.

## Automation inside a block

By default a host's parameter changes take effect once per block, each at the
last value the block gave it, and the toolkit's smoothers (`sonore::Smooth`)
make the step inaudible. A plugin whose controls must land on their frame, such
as a filter sweep or a gate drawn against the grid, sets the descriptor's
`automationGranularity` to a number of frames, 16 to 64:

- where a host's automation moves a parameter inside a block, the CLAP, VST3
  and AUv3 wrappers split the block there and run `process()` once per piece;
- each piece runs with the values set in its first N frames, so a change lands
  up to N frames early and never late, at any buffer size;
- splits are at least N frames apart, so automation written every sample costs
  at most one call per N frames.

The DSP needs nothing for it: it is handed shorter blocks, which a host may do
at any time anyway. AUv2, LV2 and AAX deliver parameters per block and ignore
the setting. The example synth sets 16.

## State beyond the parameters

The state every format saves holds the parameter values, the bypass, a few
things of the SDK's own (the preset the user is on, the editor's size) and
whatever the DSP adds.

A DSP with more to remember, such as which file it loaded or a curve the user
drew, declares `saveState` and `loadState`. Both work on a `sonore::StateBag`,
a list of keys and values. Include `<sonore/state_bag.h>` before the struct, and
make `saveState` `const`: the wrappers look for it on a const DSP.

A host only knows a session changed when the host changed something itself. A
plugin that changes its own state where the wrapper cannot see it (a file
opened from its native editor, a choice the DSP makes by itself) must say so,
or the DAW closes without offering to save. It does that by declaring
`consumeStateDirty()`, which returns true once per change. It is asked on the
audio thread, after each block, so a change made on another thread goes through
an atomic, as below. A file a web page
picks with `sonore.chooseFile` already marks the session in CLAP and VST3; the
example declares the hook anyway, which costs nothing.

```cpp
// test-run
#define SONORE_NUM_PARAMS 3
#include <sonore/dsp.h>
#include <sonore/state_bag.h>

#include <atomic>
#include <string>

struct SonoreDsp {
  sonore::SVF filter[2];
  sonore::Smooth cutoffSm, outSm;
  bool fresh = true;

  // Main-thread state: the file the user picked, remembered with the session.
  // process() never touches it.
  std::string curvePath;
  std::atomic<bool> stateDirty{false};

  void prepare(const sonore::ProcessSpec& spec) {
    for (auto& f : filter) {
      f.setSampleRate((float) spec.sampleRate);
      f.reset();
    }
    cutoffSm.setup((float) spec.sampleRate, 20.0f);
    outSm.setup((float) spec.sampleRate, 20.0f);
    fresh = true;
  }

  void process(sonore::AudioBlock<float>& io, const float* p) {
    const int mode = (int) (p[1] + 0.5f); // a stepped parameter arrives on a step
    const float out = sonore::dbToGain(p[2]);
    if (fresh) {
      cutoffSm.snap(p[0]);
      outSm.snap(out);
      fresh = false;
    }
    const size_t channels = io.getNumChannels() < 2 ? io.getNumChannels() : 2;
    for (size_t i = 0; i < io.getNumSamples(); ++i) {
      const float hz = cutoffSm.next(p[0]), g = outSm.next(out);
      for (size_t c = 0; c < channels; ++c) {
        float& x = io.getChannelPointer(c)[i];
        filter[c].set(hz, 0.707f);
        filter[c].process(x);
        x = (mode == 0 ? filter[c].lp : mode == 1 ? filter[c].bp : filter[c].hp) * g;
      }
    }
  }

  // [main thread] The file a web page asked for with sonore.chooseFile("curve");
  // an empty path is a cancel.
  void loadFile(const char* purpose, const char* path) {
    if (std::string(purpose) != "curve" || !*path) return;
    curvePath = path;
    stateDirty.store(true);
  }
  bool consumeStateDirty() { return stateDirty.exchange(false); }

  // The bag is versioned by the plugin itself. A key that was never written
  // reads as the fallback, so a new key needs no migration at all; a key that
  // CHANGED meaning is read by the version that wrote it.
  void saveState(sonore::StateBag& bag) const {
    bag.setInt("stateVersion", 2);
    bag.setFile("curvePath", curvePath);
  }
  void loadState(const sonore::StateBag& bag) {
    const int64_t version = bag.getInt("stateVersion", 1);
    // Version 1 called the same thing "file".
    curvePath = version >= 2 ? bag.getString("curvePath") : bag.getString("file");
  }
};

#include <sonore/plugin.h>

static const char* const kModeNames[] = {"Lowpass", "Bandpass", "Highpass"};

static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {
    // A skewed control in a group: 1 kHz sits at the middle of the knob.
    {"cutoff", "Cutoff", "Hz", 20.0f, 20000.0f, 1000.0f, 0, "Filter", nullptr, 0, true, false, false,
     sonore::skewForCentre(20.0f, 20000.0f, 1000.0f)},
    // A stepped control with named steps: 0, 1, 2 are Lowpass, Bandpass, Highpass.
    {"mode", "Mode", "", 0.0f, 2.0f, 0.0f, 3, "Filter", kModeNames, 3},
    {"output", "Output", "dB", -24.0f, 12.0f, 0.0f, 0, "Output"},
};

static const sonore::PluginDescriptor kDesc = {
    "com.mycompany.statefilter", "State Filter", "My Company", "1.0.0",
    "A filter that remembers a file.", "",
    false, kParamTable, SONORE_NUM_PARAMS,
};

#include <sonore/formats.h>
```

## Versioning state

What a later version of the plugin can rely on when it opens an older session:

- **Parameters.** A session saved with fewer parameters loads the ones both
  sides share and leaves the rest at their defaults, so appending a parameter
  never orphans a session. A value out of range is clamped, and a NaN becomes
  the default.
- **The bag.** A missing key reads as the fallback you pass to `getString`,
  `getInt`, `getDouble` or `getBool`. Store a version key of your own, as
  above, for the day a key has to change meaning.
- **The SDK's own blob** is versioned too, and a blob written by a NEWER build
  is refused rather than half-read.

A path goes in with `setFile()` and comes out with `getString()`. The bag then
knows it for a file, and an LV2 host keeps the file itself with a session or a
preset: `loadState` gets the path it has there, on another machine too. A
session saved with `setString()` still opens.

The other formats keep the path alone, and the file may have moved or the
project come from another computer. `sonore::findMovedFile(path, folders)` in
`files.h` answers where it is now: at the path, or under one of the folders you
give it, such as `sonore::homeDirectory()`. When it finds nothing, keep the
saved path and save it again, so the session still opens where the file is, and
tell the user which file is missing. The sampler example does both.

`loadState()` is not only for opening a session. Many hosts restore the whole
state to undo one turn of a knob, with notes sounding. Return early when the
file it names is the one you already have loaded; reading it again takes time
and stops what is playing.

A session can be damaged, so check a number out of the bag before sizing
anything by it. If `saveState()` or `loadState()` throws, the host is told that
the session was not saved or not loaded, and after a failed load the parameters
are what they were. The DSP's own members are its business: build the new table
first and swap it in at the end, and a load that fails half way changes nothing.

`sonore::StateBag::has()` tells a key that was saved empty from one that was
never saved.

## The other shape: AudioProcessorValueTreeState

Code ported from another framework often declares its parameters as an
AudioProcessorValueTreeState (APVTS): a `ParameterLayout` of
`AudioParameterFloat`, `AudioParameterChoice` and `AudioParameterBool`.
`sonore::AudioProcessorValueTreeState` keeps that shape and turns it into the
same `ParamInfo` table. `parameterInfos()` is what the descriptor points at, in
layout order, so the DSP's `p[i]` is layout entry `i`. The showcase example
(`sdk/examples/showcase/plugin.cpp`) is built this way, and its editor binds
widgets with the APVTS attachments.

A listener may set other parameters, as a mode that resets a gain does. A
session or a preset still keeps every value it was saved with, whatever the
listeners answer: an editor connected with `gfx::hostLinkFrom(host)` is told
that a state was loaded, and `replaceState()` in your `loadState()`, with what
`copyState()` saved, does the same. If you call `dispatchPendingChanges()` with
no host connected, or fill in a `HostLink` of your own without `stateLoads`, use
`replaceState()`. An LV2 editor sees only the control ports and cannot be told:
there a listener may still reset a value that the load left where it was.

```cpp
// test-run
#include <sonore/value_tree_state.h>

#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

sonore::AudioProcessorValueTreeState::ParameterLayout createLayout() {
  using namespace sonore;
  NormalisableRange<float> cutoff(20.0f, 20000.0f);
  cutoff.setSkewForCentre(1000.0f);
  return AudioProcessorValueTreeState::ParameterLayout(
      std::make_unique<AudioParameterFloat>("cutoff", "Cutoff", cutoff, 1000.0f,
                                            RangedAudioParameter::Attributes().withLabel("Hz")),
      std::make_unique<AudioParameterChoice>(
          "mode", "Mode", std::vector<std::string>{"Lowpass", "Bandpass", "Highpass"}, 0),
      std::make_unique<AudioParameterBool>("invert", "Invert", false));
}

int main() {
  // No undo history here; an editor passes one (UndoHistory) to get undo.
  const sonore::AudioProcessorValueTreeState table(nullptr, "Filter", createLayout());
  const sonore::ParamInfo* infos = table.parameterInfos();
  const bool ok = table.numParameters() == 3 && std::strcmp(infos[0].id, "cutoff") == 0 &&
                  infos[0].defaultValue == 1000.0f && infos[1].stepCount == 3;
  for (int i = 0; i < table.numParameters(); ++i)
    std::printf("%d  %-8s %g..%g\n", i, infos[i].id, infos[i].minValue, infos[i].maxValue);
  return ok ? 0 : 1;
}
```
