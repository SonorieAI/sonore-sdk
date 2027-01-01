# Components

The controls a native editor is built from: what each one looks like, and the
code that makes it. Each picture on this page is drawn by the code under it, in
the SDK's own look, `LookAndFeel_Sonore`.

![A synthesiser's editor: spectrum, level meter, knobs, a fader and a keyboard](../images/nightfall-dark.png)

Everything here is a `sonore::gfx::Widget`. You keep it as a member, hand it to
`addChild()` and give it a place with `setBounds()`. A widget knows nothing about
parameters: `setValue()` and a callback such as `onValueChange` are all it has,
and an attachment ties one to a parameter.
[The native editor](native-editor.md) explains that, and how an editor opens in
a host. The [last section](components.md#a-whole-editor) here is the plugin in the picture
above, complete.

Every look draws every control, so these follow the one you
[choose](native-editor.md#choosing-a-look). This is the same window in the light
scheme:

![The same editor in the light scheme](../images/nightfall-light.png)

## Values

![Three knobs, two sliders, two faders, a range slider, a progress bar and a level meter](../images/values.png)

```cpp
// test-compile
#include <sonore/gfx/containers.h>
#include <sonore/gfx/level_meter.h>
#include <sonore/gfx/widgets.h>
#include <sonore/gfx/widgets2.h>

namespace gfx = sonore::gfx;

struct Values : gfx::Widget {
  using Style = gfx::Slider::Style;
  gfx::Slider knobs[3];
  gfx::Slider slider{Style::LinearHorizontal}, bar{Style::LinearBar};
  gfx::Slider fader{Style::LinearVertical}, barFader{Style::LinearBarVertical};
  gfx::RangeSlider range;
  gfx::ProgressBar progress;
  gfx::LevelMeter meter;
  sonore::LevelFeed level;    // in a plugin the DSP owns it, and process() feeds it
  std::atomic<double> done{0.62}; // a worker thread may write this

  Values() {
    for (int i = 0; i < 3; ++i) {
      addChild(&knobs[i]);
      knobs[i].setValue(0.3f + 0.28f * (float) i);
      knobs[i].setBounds({(float) i * 92.0f, 18.0f, 80.0f, 80.0f});
    }
    knobs[0].onValueChange = [](float value) { (void) value; }; // 0 to 1

    addChild(&slider);
    slider.setValue(0.65f);
    slider.setBounds({290.0f, 8.0f, 150.0f, 26.0f});
    addChild(&bar);
    bar.setValue(0.4f);
    bar.setBounds({290.0f, 50.0f, 150.0f, 22.0f});
    addChild(&range); // two thumbs: a low and a high
    range.setRange(0.25f, 0.7f);
    range.setBounds({290.0f, 88.0f, 150.0f, 26.0f});

    addChild(&fader);
    fader.setValue(0.7f);
    fader.setBounds({462.0f, 0.0f, 26.0f, 116.0f});
    addChild(&barFader);
    barFader.setValue(0.55f);
    barFader.setBounds({502.0f, 0.0f, 22.0f, 116.0f});

    addChild(&meter);
    meter.setFeed(&level); // then meter.update(seconds) on every editorTick()
    meter.setBounds({544.0f, 0.0f, 32.0f, 148.0f});

    addChild(&progress);
    progress.setSource(done);
    progress.setBounds({0.0f, 132.0f, 524.0f, 14.0f});
    setSize(576.0f, 148.0f);
  }
};
```

A `Slider` goes back to `setDefaultValue()` on a double click, moves finely with
Shift, and takes the wheel and the arrow keys. `LevelMeter` is described under
[Showing the level](native-editor.md#showing-the-level).

## Buttons and choices

![Buttons, a lit toggle, icon buttons, a combo box, a value box and a link](../images/buttons.png)

```cpp
// test-compile
#include <sonore/gfx/value_box.h>
#include <sonore/gfx/widgets.h>
#include <sonore/gfx/widgets2.h>

namespace gfx = sonore::gfx;

struct Choices : gfx::Widget {
  gfx::Button render{"Render"}, bypass{"Bypass"};
  gfx::IconButton play, stop;
  gfx::ComboBox filter;
  gfx::ValueBox tuning;
  gfx::Label label{"Filter"};
  gfx::HyperlinkButton link;

  Choices() {
    addChild(&render);
    render.onClick = []() { /* ... */ };
    render.setBounds({0.0f, 0.0f, 96.0f, 30.0f});
    addChild(&bypass);
    bypass.setToggleable(true);
    bypass.setToggled(true);
    bypass.onToggle = [](bool on) { (void) on; };
    bypass.setBounds({108.0f, 0.0f, 96.0f, 30.0f});

    addChild(&play); // an icon is SVG text, drawn in the look's colours
    play.setIcon("<svg viewBox='0 0 24 24' fill='currentColor'><path d='M6 4 L20 12 L6 20 Z'/></svg>");
    play.setBounds({222.0f, 0.0f, 30.0f, 30.0f});
    addChild(&stop);
    stop.setIcon("<svg viewBox='0 0 24 24' fill='currentColor'><rect x='5' y='5' width='14' height='14'/></svg>");
    stop.setBounds({260.0f, 0.0f, 30.0f, 30.0f});

    addChild(&label);
    label.setBounds({0.0f, 50.0f, 50.0f, 28.0f});
    addChild(&filter); // in an editor: filter.onOpenMenu, which opens the list
    filter.setItems({"Low pass", "High pass", "Band pass"});
    filter.setSelectedIndex(0);
    filter.setBounds({50.0f, 50.0f, 154.0f, 28.0f});
    addChild(&tuning); // a number to type, or to drag
    tuning.setText("440 Hz");
    tuning.setBounds({222.0f, 50.0f, 68.0f, 28.0f});

    addChild(&link);
    link.setText("sonore.dev");
    link.setUrl("https://sonore.dev");
    link.setBounds({320.0f, 0.0f, 90.0f, 30.0f});
    setSize(576.0f, 78.0f);
  }
};
```

In an editor, set `filter.onOpenMenu` to
`[this](gfx::ComboBox& box) { openComboMenu(box); }`: the window then opens the
list as a real menu, which may reach outside it.

## Text, code and colour

![A text field, a text area in several scripts, a code editor and a colour selector](../images/text.png)

```cpp
// test-compile
#include <sonore/gfx/code_editor.h>
#include <sonore/gfx/colour_selector.h>
#include <sonore/gfx/text_area.h>
#include <sonore/gfx/text_editor.h>

namespace gfx = sonore::gfx;

struct Text : gfx::Widget {
  gfx::TextEditor name, search;
  gfx::TextArea notes;
  gfx::CodeDocument document;
  gfx::CPlusPlusCodeTokeniser cpp;
  gfx::CodeEditorComponent code{document, &cpp};
  gfx::ColourSelector colour;

  Text() {
    addChild(&name);
    name.setText("Warm Pad 03");
    name.setBounds({0.0f, 0.0f, 160.0f, 30.0f});
    addChild(&search);
    search.setPlaceholder("Search presets");
    search.setBounds({0.0f, 40.0f, 160.0f, 30.0f});
    addChild(&notes);
    notes.setText("Several lines, which wrap by themselves, in any script: صوت, ध्वनि, Звук.");
    notes.setBounds({0.0f, 80.0f, 160.0f, 120.0f});

    addChild(&code);
    code.loadContent("// A one-pole low-pass.\n"
                     "float process(float x) {\n"
                     "  z += a * (x - z);\n"
                     "  return z;\n"
                     "}\n");
    code.setBounds({176.0f, 0.0f, 236.0f, 200.0f});

    addChild(&colour);
    colour.setCurrentColour(gfx::Colour::fromRGB(0x6e8bff));
    colour.onChange = [](gfx::Colour c) { (void) c; };
    colour.setBounds({428.0f, 0.0f, 148.0f, 200.0f});
    setSize(576.0f, 200.0f);
  }
};
```

## Audio

![A waveform with a selection, a scope, and a spectrum with an equaliser curve](../images/audio.png)

```cpp
// test-compile
#include <sonore/gfx/audio_display.h>

#include <cmath>
#include <vector>

namespace gfx = sonore::gfx;

struct Audio : gfx::Widget {
  sonore::AudioThumbnail picture; // a whole recording, measured once
  sonore::AudioScopeBuffer scope; // process() pushes each block into it
  gfx::WaveformView waveform;
  gfx::AudioVisualiser visualiser;
  gfx::SpectrumView spectrum; // setFeeds(): see "Showing the spectrum"

  /** `samples`: one channel of a recording. */
  explicit Audio(const std::vector<float>& samples) {
    const float* channels[1] = {samples.data()};
    picture.build(channels, 1, samples.size(), 900);
    addChild(&waveform);
    waveform.setThumbnail(&picture);
    waveform.setSelection(0.25f, 0.5f);
    waveform.setPlayhead(0.37f);
    waveform.onClick = [](float at) { (void) at; }; // 0 to 1, where in the file
    waveform.setBounds({0.0f, 0.0f, 280.0f, 110.0f});

    scope.setColumns(280);
    scope.setSamplesPerColumn(48);
    addChild(&visualiser);
    visualiser.setBuffer(&scope);
    visualiser.setBounds({296.0f, 0.0f, 280.0f, 110.0f});

    addChild(&spectrum);
    spectrum.setCurve( // an equaliser's response, in dB at each frequency
        [](double hz) {
          const double low = std::log2(hz / 90.0), high = std::log2(hz / 2500.0);
          return 6.0 * std::exp(-low * low) - 8.0 * std::exp(-high * high);
        },
        18.0f, gfx::Colour::fromRGB(0xffb454));
    spectrum.setBounds({0.0f, 126.0f, 576.0f, 170.0f});
    setSize(576.0f, 296.0f);
  }
};
```

[Showing the spectrum](native-editor.md#showing-the-spectrum) connects a
`SpectrumView` to what the plugin plays.

## Keyboards

![A piano keyboard holding a chord, and an MPE keyboard showing each note's pitch and pressure](../images/keyboards.png)

```cpp
// test-compile
#include <sonore/gfx/midi_keyboard.h>
#include <sonore/gfx/mpe_keyboard.h>

namespace gfx = sonore::gfx;

struct Keyboards : gfx::Widget {
  gfx::MidiKeyboard piano;
  gfx::MPEKeyboardComponent mpe;

  Keyboards() {
    addChild(&piano);
    piano.setRange(48, 84);
    piano.onNoteOn = [](int note, float velocity) { (void) note, (void) velocity; };
    piano.onNoteOff = [](int note) { (void) note; };
    for (int note : {60, 64, 67}) piano.setNoteHeld(note, true); // what the host plays
    piano.setBounds({0.0f, 0.0f, 576.0f, 90.0f});

    addChild(&mpe);
    mpe.setRange(48, 84);
    mpe.noteOn(2, 55, 0.8f); // a channel each, as MPE gives every finger
    mpe.noteOn(3, 64, 0.6f);
    mpe.setNoteExpression(2, 55, sonore::kExprPressure, 0.9f);
    mpe.setNoteExpression(3, 64, sonore::kExprTuning, 0.6f);
    mpe.setBounds({0.0f, 106.0f, 576.0f, 90.0f});
    setSize(576.0f, 196.0f);
  }
};
```

`EditorHost::noteOn` and `noteOff` are what the callbacks of an instrument's
keyboard call.

## Lists

![A list, a table with sortable columns and a tree](../images/lists.png)

```cpp
// test-compile
#include <sonore/gfx/containers.h>
#include <sonore/gfx/table.h>
#include <sonore/gfx/treeview.h>

#include <string>

namespace gfx = sonore::gfx;

struct Lists : gfx::Widget {
  gfx::ListBox presets;
  gfx::TableListBox files;
  gfx::TreeNode library;
  gfx::TreeView tree;

  Lists() {
    addChild(&presets);
    presets.setItems({"Init", "Glass Bells", "Warm Pad", "Sub Bass", "Pluck", "Strings"});
    presets.setSelectedRow(2);
    presets.setBounds({0.0f, 0.0f, 130.0f, 150.0f});

    static const char* const rows[][3] = {{"Kick 01.wav", "Drums", "214 KB"},
                                          {"Pad C3.flac", "Synth", "3.1 MB"},
                                          {"Snare.wav", "Drums", "180 KB"},
                                          {"Vox take 2.wav", "Voice", "9.4 MB"}};
    addChild(&files); // it asks for a cell's text when it draws it
    files.setColumns({{"Name", 120.0f}, {"Type", 70.0f}, {"Size", 70.0f}});
    files.getCellText = [](int row, int column) { return std::string(rows[row][column]); };
    files.setNumRows(4);
    files.setSelectedRow(1);
    files.setBounds({146.0f, 0.0f, 262.0f, 150.0f});

    library.isOpen = true; // the root itself is not shown
    gfx::TreeNode* drums = library.addChild("Drums", "", true);
    drums->addChild("Kick 01.wav");
    drums->addChild("Snare.wav");
    drums->isOpen = drums->childrenBuilt = true;
    library.addChild("Synths", "", true);
    library.childrenBuilt = true;
    addChild(&tree);
    tree.setRoot(&library);
    tree.setBounds({424.0f, 0.0f, 152.0f, 150.0f});
    setSize(576.0f, 150.0f);
  }
};
```

## Containers

![Tabs, a titled group and a stack of folding panels](../images/containers.png)

```cpp
// test-compile
#include <sonore/gfx/concertina.h>
#include <sonore/gfx/containers.h>
#include <sonore/gfx/group.h>
#include <sonore/gfx/widgets.h>

namespace gfx = sonore::gfx;

struct Containers : gfx::Widget {
  gfx::Widget filterPage, envelopePage;
  gfx::Slider cutoff, resonance;
  gfx::TabbedComponent tabs;
  gfx::GroupComponent oscillator{"Oscillator"};
  gfx::Slider detune{gfx::Slider::Style::LinearHorizontal};
  gfx::Label amp{"Attack, decay, release"}, lfo, voices;
  gfx::ConcertinaPanel sections;

  Containers() {
    cutoff.setValue(0.3f);
    cutoff.setBounds({14.0f, 16.0f, 70.0f, 70.0f});
    resonance.setValue(0.7f);
    resonance.setBounds({96.0f, 16.0f, 70.0f, 70.0f});
    filterPage.addChild(&cutoff);
    filterPage.addChild(&resonance);
    addChild(&tabs);
    tabs.addTab("Filter", &filterPage);
    tabs.addTab("Envelope", &envelopePage);
    tabs.setBounds({0.0f, 0.0f, 182.0f, 140.0f});

    addChild(&oscillator);
    detune.setValue(0.4f);
    detune.setBounds({16.0f, 56.0f, 150.0f, 26.0f});
    oscillator.addChild(&detune);
    oscillator.setBounds({198.0f, 0.0f, 182.0f, 140.0f});

    addChild(&sections);
    sections.addSection("Amp envelope", &amp, 46.0f, true); // open
    sections.addSection("LFO", &lfo, 60.0f);
    sections.addSection("Voices", &voices, 60.0f);
    sections.setBounds({396.0f, 0.0f, 180.0f, 140.0f});
    setSize(576.0f, 140.0f);
  }
};
```

There are more: `Viewport` scrolls something larger than itself, `SidePanel`
slides in from an edge, and `MultiDocumentPanel` holds documents as tabs or
windows.

## Menus and toolbars

![A menu bar with its File menu open, and a toolbar](../images/menus.png)

```cpp
// test-compile
#include <sonore/gfx/menu_bar.h>
#include <sonore/gfx/toolbar.h>

#include <memory>
#include <string>
#include <vector>

namespace gfx = sonore::gfx;

struct Menus : gfx::Widget, gfx::MenuBarModel, gfx::ToolbarItemFactory {
  gfx::MenuBarComponent bar{this};
  gfx::Toolbar toolbar;

  Menus() {
    addChild(&toolbar);
    toolbar.addDefaultItems(*this);
    toolbar.setBounds({330.0f, 0.0f, 180.0f, 52.0f});
    addChild(&bar);
    bar.setBounds({0.0f, 0.0f, 314.0f, 26.0f});
    setSize(576.0f, 180.0f);
  }

  // The menus, built each time one opens.
  std::vector<std::string> getMenuBarNames() override { return {"&File", "&Edit", "&View"}; }
  gfx::PopupMenu getMenuForIndex(int, const std::string&) override {
    gfx::PopupMenu menu;
    menu.addItem(1, "New preset");
    menu.addItem(2, "Open...");
    menu.addItem(3, "Show spectrum", true, true); // enabled, ticked
    menu.addSeparator();
    menu.addItem(4, "Revert", false);
    return menu;
  }
  void menuItemSelected(int id, int) override { (void) id; }

  // The toolbar's buttons: an id, a name and an icon.
  void getAllToolbarItemIds(std::vector<int>& ids) override { ids = {1, 2, 3}; }
  void getDefaultItemSet(std::vector<int>& ids) override { ids = {1, 2, separatorBarId, 3}; }
  std::unique_ptr<gfx::ToolbarItemComponent> createItem(int id) override {
    static const char* const names[] = {"Play", "Stop", "Mixer"};
    static const char* const icons[] = {
        "<svg viewBox='0 0 24 24' fill='currentColor'><path d='M6 4 L20 12 L6 20 Z'/></svg>",
        "<svg viewBox='0 0 24 24' fill='currentColor'><rect x='5' y='5' width='14' height='14'/></svg>",
        "<svg viewBox='0 0 24 24' fill='currentColor'><path d='M4 14h4v6H4zM10 8h4v12h-4zM16 4h4v16h-4z'/></svg>"};
    if (id < 1 || id > 3) return nullptr;
    return std::unique_ptr<gfx::ToolbarItemComponent>(new gfx::ToolbarButton(id, names[id - 1], icons[id - 1]));
  }
};
```

`BurgerMenuComponent` is the same menus behind one button, for a small window,
and `KeyMappingEditorComponent` lets the user change the shortcuts of a
`sonore::CommandManager`.

## Dialogs, presets and files

![An alert asking whether to replace a preset](../images/dialogs.png)

```cpp
// test-compile
#include <sonore/gfx/alert.h>

namespace gfx = sonore::gfx;

struct Dialogs : gfx::Widget {
  gfx::AlertOverlay alert;

  Dialogs() {
    setSize(576.0f, 220.0f);
    addChild(&alert); // hidden until it is shown, and then over all of this
  }

  void askToReplace() {
    alert.show("Replace preset?", "There is a preset called \"Warm Pad\" already.",
               {"Replace", "Cancel"}, [](int button) { (void) button; });
  }
};
```

An `AlertOverlay` covers the editor inside its own window, which every host
allows. `NativeMessageBox` is the system's own, for an application.

Three larger pieces come ready to use: `PresetBar`, which
[The native editor](native-editor.md#the-preset-bar) describes; `FileBrowser`,
for a browser of samples inside the editor; and `GenericEditor`, every parameter
in rows, which is what a plugin opens when it has no editor of its own.

## A whole editor

The plugin at the top of this page: a small polyphonic synthesiser and its
editor, in one file. The **Light** button switches the look.

```cpp
// test-run
#define SONORE_NUM_PARAMS 6
#define SONORE_UI_WIDTH 720
#define SONORE_UI_HEIGHT 520
#include <sonore/dsp.h>
#include <sonore/gfx/audio_display.h>
#include <sonore/gfx/level_meter.h>
#include <sonore/gfx/midi_keyboard.h>
#include <sonore/gfx/plugin_editor.h>

#include <cmath>
#include <memory>
#include <string>

namespace gfx = sonore::gfx;

enum { kWave, kCutoff, kResonance, kAttack, kRelease, kLevel };

struct Voice {
  sonore::Oscillator osc;
  sonore::LadderFilter filter;
  sonore::ADSR env;
  float note = 69.0f, bend = 0.0f, velocity = 1.0f;
  bool square = false;

  void tune() { osc.setFreq(440.0f * std::exp2((note + bend - 69.0f) / 12.0f)); }
  void setPitchBend(float semitones) { bend = semitones; tune(); } // the wheel
  void noteOn(int key, float vel) {
    note = (float) key;
    velocity = vel;
    osc.reset();
    tune();
    filter.reset();
    env.noteOn();
  }
  void noteOff() { env.noteOff(); }
  bool isActive() const { return env.isActive(); }
  float render() {
    return filter.process(square ? osc.square() : osc.saw()) * env.getNextSample() * velocity;
  }
};

struct SonoreDsp {
  sonore::VoiceManager<Voice, 8> voices;
  sonore::Smooth levelSm;
  sonore::SpectrumFeed spectrum; // what the editor shows, measured here
  sonore::LevelFeed peaks;
  double rate = 48000.0;

  void prepare(const sonore::ProcessSpec& spec) {
    rate = spec.sampleRate;
    voices.reset();
    voices.setSampleRate(rate);
    for (int i = 0; i < voices.kNumVoices; ++i) {
      voices.voice(i).osc.setSampleRate((float) rate);
      voices.voice(i).filter.setSampleRate((float) rate);
      voices.voice(i).env.setSampleRate((float) rate);
    }
    levelSm.setup((float) rate, 20.0f);
    levelSm.snap(0.0f);
  }

  void process(sonore::ProcessContext& ctx, const float* p) {
    sonore::ADSR::Parameters env;
    env.attack = p[kAttack] * 0.001f;
    env.decay = 0.3f;
    env.sustain = 0.7f;
    env.release = p[kRelease] * 0.001f;
    for (int i = 0; i < voices.kNumVoices; ++i) {
      Voice& v = voices.voice(i);
      v.square = p[kWave] >= 0.5f;
      v.filter.set(p[kCutoff], p[kResonance] * 0.01f);
      v.env.setParameters(env);
    }
    sonore::renderVoices(voices, ctx); // each note at its own sample

    sonore::AudioBlock<float>& io = ctx.main;
    const float level = sonore::dbToGain(p[kLevel]);
    for (size_t i = 0; i < io.getNumSamples(); ++i) {
      const float g = levelSm.next(level);
      for (size_t c = 0; c < io.getNumChannels(); ++c) io.getChannelPointer(c)[i] *= g;
    }
    const float* out[2] = {io.getChannelPointer(0), io.getChannelPointer(io.getNumChannels() > 1 ? 1 : 0)};
    spectrum.push(out, 2, (uint32_t) io.getNumSamples());
    peaks.push(out, 2, (uint32_t) io.getNumSamples());
  }

  std::unique_ptr<gfx::AudioProcessorEditor> createEditor(const gfx::EditorHost& host);
};

#include <sonore/plugin.h>

static const char* const kWaveNames[] = {"Saw", "Square"};

static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {
    {"wave", "Wave", "", 0.0f, 1.0f, 0.0f, 2, nullptr, kWaveNames, 2},
    {"cutoff", "Cutoff", "Hz", 40.0f, 16000.0f, 2400.0f, 0, nullptr, nullptr, 0, true, false, false,
     sonore::skewForCentre(40.0f, 16000.0f, 1000.0f)},
    {"resonance", "Resonance", "%", 0.0f, 90.0f, 25.0f},
    {"attack", "Attack", "ms", 1.0f, 1000.0f, 8.0f, 0, nullptr, nullptr, 0, true, false, false,
     sonore::skewForCentre(1.0f, 1000.0f, 80.0f)},
    {"release", "Release", "ms", 5.0f, 4000.0f, 420.0f, 0, nullptr, nullptr, 0, true, false, false,
     sonore::skewForCentre(5.0f, 4000.0f, 400.0f)},
    {"level", "Level", "dB", -48.0f, 6.0f, -12.0f},
};

class SynthEditor : public gfx::AudioProcessorEditor {
public:
  SynthEditor(SonoreDsp& dsp, const gfx::EditorHost& host)
      : waveBinding_(wave_, kParamTable[kWave], kWave, host),
        levelBinding_(level_, kParamTable[kLevel], kLevel, host) {
    setLookAndFeel(&look_); // every control inside inherits it

    wave_.onOpenMenu = [this](gfx::ComboBox& box) { openComboMenu(box); };
    light_.setToggleable(true);
    light_.onToggle = [this](bool on) {
      look_.setScheme(on ? gfx::LookAndFeel_Sonore::Light : gfx::LookAndFeel_Sonore::Dark);
      repaint();
    };

    spectrum_.setFeeds(&dsp.spectrum);
    spectrum_.setSampleRate(dsp.rate);
    meter_.setFeed(&dsp.peaks);

    keyboard_.setRange(48, 84);
    keyboard_.onNoteOn = host.noteOn;
    keyboard_.onNoteOff = host.noteOff;

    for (int i = 0; i < 4; ++i) {
      Knob& k = knobs_[i];
      const int param = kCutoff + i;
      k.name.setText(kParamTable[param].label);
      k.name.setJustify(gfx::Justify::Centred);
      k.value.setJustify(gfx::Justify::Centred);
      k.binding.reset(new gfx::SliderAttachment(k.slider, kParamTable[param], param, host));
      gfx::Label* value = &k.value;
      k.binding->onDisplayChanged = [value](const std::string& text) { value->setText(text); };
      addChild(&k.name);
      addChild(&k.slider);
      addChild(&k.value);
    }
    addChild(&wave_);
    addChild(&light_);
    addChild(&spectrum_);
    addChild(&level_);
    addChild(&meter_);
    addChild(&keyboard_);
    setSize(SONORE_UI_WIDTH, SONORE_UI_HEIGHT);
  }

  void editorTick(double now) override {
    for (Knob& k : knobs_) k.binding->sync(); // automation, and a preset the host loaded
    waveBinding_.sync();
    levelBinding_.sync();
    spectrum_.update(now - last_);
    meter_.update(now - last_);
    last_ = now;
  }

  void paint(gfx::Graphics& g) override {
    gfx::LookAndFeel& lf = lookAndFeel();
    g.fillAll(lf.background());
    g.setColour(lf.text());
    font().withHeight(20.0f).drawIn(g, "Nightfall", {24.0f, 16.0f, 200.0f, 32.0f}, gfx::Justify::Left);
  }

  void resized() override {
    const float w = localBounds().w, h = localBounds().h;
    wave_.setBounds({w - 234.0f, 17.0f, 120.0f, 30.0f});
    light_.setBounds({w - 104.0f, 17.0f, 80.0f, 30.0f});

    const float right = w - 120.0f, keys = h - 126.0f;
    spectrum_.setBounds({24.0f, 64.0f, right - 48.0f, keys - 216.0f});
    level_.setBounds({right, 64.0f, 36.0f, keys - 84.0f});
    meter_.setBounds({right + 56.0f, 64.0f, 40.0f, keys - 84.0f});

    const float each = (right - 48.0f) / 4.0f, top = keys - 138.0f;
    for (int i = 0; i < 4; ++i) {
      const float x = 24.0f + each * (float) i;
      knobs_[i].name.setBounds({x, top, each, 20.0f});
      knobs_[i].slider.setBounds({x + (each - 76.0f) * 0.5f, top + 22.0f, 76.0f, 76.0f});
      knobs_[i].value.setBounds({x, top + 98.0f, each, 20.0f});
    }
    keyboard_.setBounds({24.0f, keys, w - 48.0f, 102.0f});
  }

private:
  struct Knob {
    gfx::Label name, value;
    gfx::Slider slider{gfx::Slider::Style::Rotary};
    std::unique_ptr<gfx::SliderAttachment> binding;
  };
  gfx::LookAndFeel_Sonore look_; // declared first: everything below draws with it
  gfx::ComboBox wave_;
  gfx::Button light_{"Light"};
  gfx::SpectrumView spectrum_;
  gfx::Slider level_{gfx::Slider::Style::LinearVertical};
  gfx::LevelMeter meter_;
  gfx::MidiKeyboard keyboard_;
  Knob knobs_[4];
  gfx::ComboAttachment waveBinding_;
  gfx::SliderAttachment levelBinding_;
  double last_ = 0.0;
};

inline std::unique_ptr<gfx::AudioProcessorEditor> SonoreDsp::createEditor(const gfx::EditorHost& host) {
  return std::unique_ptr<gfx::AudioProcessorEditor>(new SynthEditor(*this, host));
}

static const sonore::PluginDescriptor kDesc = [] {
  sonore::PluginDescriptor d;
  d.id = "com.mycompany.nightfall";
  d.name = "Nightfall";
  d.vendor = "My Company";
  d.version = "1.0.0";
  d.isInstrument = true;
  d.params = kParamTable;
  d.numParams = SONORE_NUM_PARAMS;
  d.category = "synth";
  return d;
}();

#include <sonore/formats.h>
```

`sdk/examples` has larger ones. Most of its plugins share the editor in
`examples/panel.h`, which lays out any parameter table in cards, and
`examples/showcase` is an editor designed for one plugin, with menus, a code
editor and a colour of the user's choice.
