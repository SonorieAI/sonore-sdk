# MIDI and MPE

Instruments that play notes, MPE (MIDI Polyphonic Expression, which bends and
shapes each note on its own), and plugins that send MIDI out.

## An instrument

Setting `isInstrument` in the descriptor does three things: it gives the plugin
a note input, drops its audio input bus, and files it with the instruments in
CLAP, VST3 and LV2 hosts.

An Audio Unit is filed by its CMake call instead. A project generated with
`-DTYPE=instrument` passes `AU_TYPE aumu` to `sonore_add_plugin`; a project
written by hand must pass it too, or the AU registers as an effect.

The DSP takes the notes in a third argument:

```
void process(sonore::AudioBlock<float>& io, const float* p, sonore::MidiBuffer& midi);
```

To have everything at once (MIDI in and out, per-note expression, aux outputs,
the sidechain), use the `sonore::ProcessContext` form instead:
`void process(sonore::ProcessContext& ctx, const float* p)`. The host is offered
a sidechain input when the DSP also declares the form that names one,
`void process(sonore::AudioBlock<float>& io, sonore::AudioBlock<float>& sidechain, const float* p)`;
with the `ProcessContext` form there, that one is never called.

An instrument's `ProcessContext` form gets the notes. An effect's gets them when
the plugin asks for a MIDI input; until it does, the host offers none and
`ctx.midi` is always empty. There are two ways to ask:

- `producesMidi` in the descriptor, for an effect that sends MIDI as well;
- for one that only reads it, the three-argument form above declared beside the
  `ProcessContext` form, which is then never called.

The browser preview does not know the descriptor and hands the notes to every
`ProcessContext` form, so an effect that forgot to ask gets them there and not
in a host.

A MIDI-taking effect written with the three-argument form alone has asked. As an
Audio Unit, either kind needs `AU_TYPE aumf` (a music effect): a host sends no
MIDI to an `aufx`.

Only one form is called for a block, so the three-argument form and the sidechain
form without a `ProcessContext` form do not compile. Nor does the plain 64-bit
form, `process(sonore::AudioBlock<double>& io, const float* p)`, beside any of
the three, as it is handed no MIDI, no sidechain and no aux outputs: declare
`process(sonore::ProcessContextT<double>& ctx, const float* p)`.

Each event in a `sonore::MidiBuffer` carries its frame within the block
(`samplePosition`). Apply it at that frame rather than at the block's start:
that is what keeps an instrument tight.

Channels are numbered two ways. `sonore::MidiMessage::getChannel()` answers 1
to 16, as MIDI is written, while `noteOn(channel, ...)` and the other
constructors take 0 to 15. So `noteOn(m.getChannel() - 1, ...)` is the round
trip.

`sonore::VoiceManager` does the bookkeeping for a polyphonic instrument:

- which voice a note gets, up to a limit you can lower at run time
  (`setPolyphony()`, a "Voices" control);
- which voice to steal when all are busy: a released voice first, then a repeat
  of the same key, then the oldest that is neither the lowest nor the highest
  note held;
- how it is stolen: the voice's next 2 ms are rendered and faded out under the
  new note, so a steal is not heard as a click (`setSampleRate()` times it);
- the sustain and sostenuto pedals;
- Poly, Mono and Legato (`setMode()`), below.

A voice type needs four methods: `noteOn(int note, float velocity)`,
`noteOff()`, `bool isActive()` and `float render()`. It may have more, and the
manager finds them at compile time:

| Method | What it gets |
| --- | --- |
| `void render(float& left, float& right)` | a stereo voice: panned, spread; it may replace `render()` |
| `void renderBlock(float* left, float* right, int numSamples)` | a stretch between two events, in the voice's own loop: added to both buffers (below) |
| `void legatoTo(int note, float velocity)` | in Legato, the next note without a new attack: where a glide starts |
| `void setPitchBend(float semitones)` | the pitch wheel of the voice's channel |
| `void setTuning(float semitones)` | this note's own bend (MPE) |
| `void setPressure(float)`, `void setBrightness(float)` | this note's pressure and timbre, 0 to 1 |
| `void setModWheel(float)` | CC 1, 0 to 1 |
| `void kill()` | silence now: All Sound Off (CC 120), a host's choke and `reset()` stop the voice outright |
| `void setParamMod(int param, float amount)`, `void setParamModWide(int param, float amount)` | a host's offset to a parameter for this note alone, and for every note (below) |

`sonore::renderVoices(voices, ctx)` is a whole instrument block. It applies every
MIDI event and every note expression at its frame and renders the voices
between them into `ctx.main`, stereo voices in stereo.

The stretch between two events goes through `VoiceManager::renderBlock()`. A
voice with only `render()` is run sample by sample, all the voices in turn at
each sample. That is the faster order for most voices: a filter or an envelope
is a chain of steps that each wait for the last, and eight voices' chains
interleaved keep the processor busy where one voice run to the end of the
block leaves it waiting. On the example synth's voice, one voice after another
took 1.7 times as long. A voice whose work does run better over a block, such
as a sample player or a SIMD wavetable read, takes the stretch itself through
`renderBlock()`.

The MIDI goes through `sonore::applyMidi()`, which also works on its own:

- notes, with their channel;
- the pedals, and All Notes Off and All Sound Off;
- the pitch wheel, at `setPitchBendRange()` (2 semitones by default);
- channel pressure, poly aftertouch and the mod wheel.

Call `reset()` from the DSP's `prepare()`, and from its `reset()` if it has one:
every voice is silenced, every key and both pedals are up. `allNotesOff()` is not
enough there. It leaves the pedals as the player has them, and a pedal whose
release the host never sends would hold every note played afterwards.

`drainEndedNotes()` reports each note that has finished sounding, release tail
included: its key, its channel and, where `noteOn()` was given one, the host's
id for it. `renderVoices()` passes those on to the host itself (below).

## Mono, legato and glide

`setMode(Mode::Mono)` plays one note at a time and starts the voice again for
each one. `setMode(Mode::Legato)` does the same, except that a note played
while another key is still down moves the voice there through its `legatoTo()`,
with no new attack. Either way the manager remembers the keys held:

- lifting the note that sounds returns to a key still down, which is what a
  trill needs;
- each key's own bend, pressure and brightness are kept with it, and the line
  plays with them when it comes back to that key;
- `setNotePriority()` picks which held key sounds: the last pressed (the
  default), the lowest (a bass line) or the highest (a lead).

The glide itself is the voice's: `sonore::Portamento` moves a pitch in
semitones, over a fixed time or at a rate per octave. `jumpTo()` the note in
`noteOn()`, `glideTo()` it in `legatoTo()`, and read `next()` every sample. The
new note's velocity is glided to as well, through a `sonore::Smooth`: the voice
is sounding, and a level that steps is heard as a click.

## A modulation matrix

`sonore::ModRouting` holds a patch's routes: which source moves which
destination, and how far. `sonore::ModMatrix` is one voice's side of it: the
voice sets its sources, its LFO and envelope, its velocity, and reads back
each destination's offset, the sum of every route into it. The plugin numbers
the sources and destinations itself, so the matrix knows nothing of what they
mean:

```cpp
// test-compile
#include <sonore/dsp.h>

// What the matrix can read, and what it can move: the plugin's own numbering.
enum Source { kLfo, kVelocity, kNumSources };
enum Destination { kCutoff, kPitch, kNumDestinations };

struct Voice {
  sonore::Lfo lfo;
  sonore::ModMatrix<kNumSources, kNumDestinations> mod;
  const sonore::ModRouting<4>* routing = nullptr; // the patch's, shared by every voice
  float cutoffOctaves = 0.0f, pitchSemitones = 0.0f;
  static constexpr int kEvery = 16; // samples from one modulate() to the next

  void prepare(double sampleRate) {
    lfo.setSampleRate((float) sampleRate / kEvery); // the rate next() is called at
    lfo.reset(); // its random shapes from the start, so two bounces are the same
  }
  void noteOn(int, float velocity) {
    mod.reset();
    mod.setSource(kVelocity, velocity);
    lfo.retrigger(); // each note's LFO from the top of its cycle
  }
  // Every kEvery samples: the control rate a filter's coefficients can afford.
  void modulate() {
    mod.setSource(kLfo, lfo.next());
    mod.process(*routing);
    cutoffOctaves = mod.offset(kCutoff); // in the units the amounts were set in
    pitchSemitones = mod.offset(kPitch);
  }
};

// Once per block, from the controls. set() leaves an unchanged route alone.
inline void route(sonore::ModRouting<4>& routing, float vibrato) {
  routing.set(0, kLfo, kPitch, 0.5f * vibrato);  // half a semitone at full depth
  routing.set(1, kVelocity, kCutoff, 2.0f);       // two octaves brighter at full velocity
}
```

A route can also take a second source that scales it (`via`), such as the mod
wheel opening an LFO's vibrato. The example synth has three routes, from an
LFO, an envelope, velocity, key, pressure or the mod wheel to cutoff, pitch,
pan or level, worked out every 16 samples.

## Notes the host names, and modulation

A CLAP or VST3 host gives each note it starts an id. `renderVoices()` hands
it to the voice manager with the note (from `ctx.noteIds`), so the note's
expression, its modulation and its end can all be addressed by that id, even
when one key is struck twice in a block.

A CLAP host can also modulate a parameter: its own LFO or envelope adds an
offset to the value, without moving the knob and without being saved. Two
fields of `sonore::ParamInfo` allow it:

- `modulatable`: the host may modulate the parameter for the whole plugin.
  The wrapper adds the offset to the values `process()` is handed, clamped to
  the range, so the DSP needs no code for it.
- `modulatablePerNote`: the host may also modulate it one note at a time.
  Every modulation of the parameter then goes to the voices, and none is
  added to what `process()` is handed. `renderVoices()` hands a note's own
  amount to its voices through `void setParamMod(int param, float amount)`,
  and the plugin-wide offset to every voice, sounding or not, through
  `void setParamModWide(int param, float amount)`.

A note's own amount replaces the plugin-wide one for that note, as CLAP
specifies, so the two are never counted twice. `sonore::NoteModulation` keeps
that for a voice: it holds both, `offset()` is what to add to the parameter's
value, in its own units, and `noteStarted()` -- called from `noteOn()` and
`legatoTo()` -- hands a new note back to the plugin-wide offsets. An offset
addressed by key or channel reaches the notes sounding when it arrives. In
Mono and Legato a key still held keeps its note's offsets, and the line brings
them back when it returns to that key.

A host keeps modulating a note until the plugin says the note has ended,
release tail included. `renderVoices()` reports that in `ctx.endedNotes`, and
the CLAP wrapper sends it to the host as NOTE_END. A DSP that renders its
voices by hand calls `sonore::reportEndedNotes(voices, *ctx.endedNotes, frame)`
once per block, when `ctx.endedNotes` is not null.

A CLAP host can also choke one note: a pad in a drum rack that cuts another,
a closed hi-hat over the open one. That is not a release, and a sustain pedal
does not hold it. MIDI has no message for it, so the note comes as a note-off
in `ctx.midi` and `ctx.chokes` says that it is a choke; `renderVoices()` then
stops the voice through its `kill()`, faded over 2 ms. A DSP that takes its
MIDI by hand calls `sonore::applyChoke(voices, event, ctx.chokes)` for each
event ahead of its own note-off, as the example sampler does.

A DSP with a Voices control also declares `int voiceCount() const` beside
`voiceCapacity()`, and a CLAP host is told when it moves. The example synth
(`sdk/examples/synth/plugin.cpp`) does all of this: its Cutoff and Resonance
are modulatable per note.

## MPE

An MPE controller bends, presses and brightens each finger on its own. Setting
`supportsMpe = true` in the descriptor does three things:

- it declares MPE to CLAP, VST3 and Audio Unit hosts, and tells a VST3 host which
  expression each movement of a finger drives;
- it decodes MPE's channel-per-note MIDI into expression events, in every
  format, and an ordinary keyboard's poly aftertouch into a pressure for its
  key;
- it fills `ctx.expression`.

It needs the `ProcessContext` form: the simpler signatures have nowhere to put
the expression. `renderVoices()` finds the voice each event belongs to. An event
with a `noteId` belongs to the note the host started with that id. One without,
which is what MIDI is decoded into, belongs to a key AND channel, since under
MPE two fingers on the same key are two notes. A DSP that reads the events
itself must look at `noteId` first, as `voices.forEachVoiceOf()` does: a CLAP or
VST3 host may go on sending expression for a note in its release, and by key and
channel alone that also moves a newer note on the same key.

Without `supportsMpe` a DSP is given one per-note expression: pressure, as the
poly aftertouch of the note's key in `ctx.midi`. A host's others (tuning,
brightness, volume, pan) have no MIDI message for a single note and are left
out; a VST3 host is not offered any.

Call `voices.setMpe(true)`: the wrapper has already folded the pitch wheel and
channel pressure into each note's expression, and the voice manager then
leaves the raw messages alone rather than bend every note twice. A keyboard
that is not MPE still has a wheel, which bends the notes a pedal holds along
with the keys that are down. It bends at two semitones, or at what the
DSP's `float pitchBendRange(const float* params) const` returns (a "Bend Range"
control). The wrapper asks before every block, with the values that block will
be handed. A range the keyboard announces itself (RPN 0) takes over for its
channel until the DSP's answer changes.

```cpp
// test-run
#define SONORE_NUM_PARAMS 2
#include <sonore/dsp.h>

#include <cmath>

struct Voice {
  sonore::Oscillator osc;
  sonore::ADSR env;
  sonore::Portamento glide;
  sonore::Smooth velocitySm;
  float velocity = 1.0f, bend = 0.0f, pressure = 0.0f;

  void setSampleRate(float sr) {
    osc.setSampleRate(sr);
    env.setSampleRate(sr);
    glide.setSampleRate(sr);
    glide.setTime(0.08f); // 80 ms from one legato note to the next
    velocitySm.setup(sr, 5.0f);
    sonore::ADSR::Parameters a;
    a.attack = 0.005f;
    a.decay = 0.2f;
    a.sustain = 0.7f;
    a.release = 0.3f;
    env.setParameters(a);
  }
  // The four methods VoiceManager calls.
  void noteOn(int note, float vel) {
    velocity = vel;
    velocitySm.snap(vel);
    bend = pressure = 0.0f;
    glide.jumpTo((float) note);
    osc.reset();
    env.noteOn();
  }
  void noteOff() { env.noteOff(); }
  bool isActive() const { return env.isActive(); }
  float render() {
    osc.setFreq(440.0f * std::exp2((glide.next() + bend - 69.0f) / 12.0f));
    return osc.saw() * env.getNextSample() * velocitySm.next(velocity) * (0.6f + 0.4f * pressure);
  }
  // Found at compile time, because they exist.
  void legatoTo(int note, float vel) { // Legato: the next note, no new attack
    velocity = vel; // where render() glides to
    glide.glideTo((float) note);
  }
  void setTuning(float semitones) { bend = semitones; } // this finger's bend
  void setPressure(float p) { pressure = p; }            // and its pressure, 0..1
  void kill() { env.reset(); }                           // silent now, no release
};

using Voices = sonore::VoiceManager<Voice, 8>;

struct SonoreDsp {
  Voices voices;
  sonore::Smooth levelSm;

  void prepare(const sonore::ProcessSpec& spec) {
    // Nothing from before is still sounding, and no pedal is down: a host
    // that prepares again, or resets, may never say that they were let go.
    voices.reset();
    for (int i = 0; i < voices.kNumVoices; ++i) voices.voice(i).setSampleRate((float) spec.sampleRate);
    voices.setSampleRate(spec.sampleRate); // times the 2 ms steal fade
    voices.setMpe(true);                   // bend and pressure arrive per note
    levelSm.setup((float) spec.sampleRate, 15.0f);
    levelSm.snap(0.25f);
  }

  // How far a keyboard that is not MPE bends: asked before every block, with
  // that block's parameter values. A fixed two semitones here.
  float pitchBendRange(const float*) const { return 2.0f; }

  void process(sonore::ProcessContext& ctx, const float* p) {
    voices.setMode(p[1] >= 0.5f ? Voices::Mode::Legato : Voices::Mode::Poly);
    // Notes, pedals and per-note expression, each at its own frame.
    sonore::renderVoices(voices, ctx);
    sonore::AudioBlock<float>& io = ctx.main;
    const float level = sonore::dbToGain(p[0]);
    for (size_t i = 0; i < io.getNumSamples(); ++i) {
      const float g = levelSm.next(level);
      for (size_t c = 0; c < io.getNumChannels(); ++c) io.getChannelPointer(c)[i] *= g;
    }
  }
};

#include <sonore/plugin.h>

static const char* const kModeNames[] = {"Poly", "Legato"};

static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {
    {"level", "Level", "dB", -40.0f, 6.0f, -12.0f},
    {"mode", "Mode", "", 0.0f, 1.0f, 0.0f, 2, nullptr, kModeNames, 2},
};

static const sonore::PluginDescriptor kDesc = [] {
  sonore::PluginDescriptor d;
  d.id = "com.mycompany.mpesaw";
  d.name = "MPE Saw";
  d.vendor = "My Company";
  d.version = "1.0.0";
  d.isInstrument = true; // note input, no audio input, filed as an instrument
  d.params = kParamTable;
  d.numParams = SONORE_NUM_PARAMS;
  d.category = "synth";
  d.supportsMpe = true; // fills ctx.expression; needs the ProcessContext form
  return d;
}();

#include <sonore/formats.h>
```

The descriptor here is built field by field in a lambda, as the showcase
example builds its own: easier to read than a positional list once it sets
fields far down the struct.

## MIDI out

A plugin whose output is notes, such as an arpeggiator or a chord generator,
sets `producesMidi` and takes the `ProcessContext` form. It adds events to
`ctx.midiOut` with their frames, the same way they arrive on the input side:

```
ctx.midiOut.addEvent(sonore::MidiMessage::noteOn(0, note, 100), (int) i);
```

Pass on what the plugin does not use itself, such as the sustain pedal, the mod
wheel or a clock, or everything after it in the chain stops working.
`sonore::forwardSysex(ctx.midi, ctx.midiOut)` does that for SysEx. The arp example
(`sdk/examples/arp/plugin.cpp`) is the whole pattern.

## The standalone build's MIDI input

With nothing chosen, it plays from the first MIDI input on Windows, and from
every keyboard that is plugged in on macOS and Linux, one plugged in later
among them. The picker, or `--midi-input`, chooses one. On Linux the app also
has a port of its own in ALSA's sequencer, which `aconnect` or a patchbay can
connect to another program.

## A sequencer's clock

In a DAW the host says the tempo. The standalone build says it too when a
sequencer or drum machine clocks its MIDI input: `setTransport()` gets the
tempo, whether it plays, and the beat it is at, from its Start, Continue, Stop
and song position. A synced delay follows it with nothing to write. MIDI clock
has no time signature, so bars are of four quarters.

To follow one yourself, `MidiClock` (`midi_clock.h`) reads the same from the
MIDI you give it. It needs each event at the frame it came, not all of them at
the start of the block.

## Beyond a plugin's notes

The *MIDI and OSC* area of the [API reference](../index.md) has the rest:
Standard MIDI Files (`midi_file.h`), MIDI 2.0's Universal MIDI Packets
(`ump.h`, `ump128.h`) and MIDI-CI (`midi_ci.h`), MIDI clock, live MIDI devices
for the standalone, and Open Sound Control (`osc.h`).
