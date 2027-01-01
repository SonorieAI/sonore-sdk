# The native editor

The interface the SDK draws itself, with no browser behind it, so it looks and
behaves the same on every machine.

## The one you get for free

A plugin that supplies no web page (no `SONORE_UI_HTML`) opens the generic
native editor: a row per parameter, folded into sections by each parameter's
`group`, a keyboard along the bottom for an instrument, and the preset bar
along the top where the host gives the plugin its presets. Nothing to write.

`PluginDescriptor::editor` overrides that choice: `sonore::EditorKind::Native`
uses the native editor even when the plugin has a page, and
`sonore::EditorKind::Web` asks for a webview without one. `PluginDescriptor::editorLimits` sets the smallest and largest
size (`minWidth`, `minHeight`, `maxWidth`, `maxHeight`) and whether either
direction resizes.

The size it opens at is `SONORE_UI_WIDTH` by `SONORE_UI_HEIGHT`, two macros your
source defines before `<sonore/formats.h>`: 700 by 420 when left out. That holds
for an editor of your own too.

On Linux the native editor needs the X11 development headers at build time
(`libx11-dev` or your distribution's equivalent); a build without them uses
the webview instead.

A source file that includes X11's headers itself, or one that brings them in
such as `GL/glx.h`, includes the SDK's first: `Xlib.h` defines `None`, `Bool`
and `KeyPress` as macros, the SDK uses them as names, and the errors point into
`X.h`. `gfx/native_editor.h`, which `formats.h` includes, brings `Xlib.h` in
itself and undefines those macros, so an X11 header that needs them does not
compile after it. Code that uses one goes in a source file of its own, without
`formats.h`; `gfx/plugin_editor.h` first is fine there.

## One of your own

Declare `createEditor` in `SonoreDsp` and return a
`sonore::gfx::AudioProcessorEditor`. Its life:

- `createEditor` is called on the main thread each time the host opens the
  editor.
- The window that holds the editor runs a 33 ms clock, and calls
  `editorTick()` before each repaint.
- When the host closes the window, the editor is destroyed.

A host asks for the size of the window before there is an editor, so it is
`SONORE_UI_WIDTH` by `SONORE_UI_HEIGHT` whatever the editor says, and the editor
is then laid out to the window (`resized()`). A `setSize()` in the constructor
is the size where there is no window: a test, or a picture of the editor.

The DSP outlives every editor it makes, so an editor may keep a reference to
it. Anything the editor hands to the audio thread still goes through atomics.

The widgets work in 0..1 and know nothing about parameters. An attachment binds
one to a parameter, through the `sonore::gfx::EditorHost` the wrapper passes
in. It also gives the control the host's own menu for that parameter on a right
click, and lets a host ask which parameter the control shows; a control you bind
by hand says that with `setParameterIndex()`.

- `sonore::gfx::SliderAttachment` binds a slider or a knob,
- `sonore::gfx::ButtonAttachment` binds a button to a two-state parameter,
- `sonore::gfx::ComboAttachment` binds a combo box to a stepped one.

A drag is one gesture: one automation edit and one undo step in the host.
`sync()` pulls the host's value back, so the knob follows automation and preset
loads.

```cpp
// test-run
#define SONORE_NUM_PARAMS 2
#define SONORE_UI_WIDTH 360 // the window a host opens
#define SONORE_UI_HEIGHT 240
#include <sonore/dsp.h>
#include <sonore/gfx/lookandfeel_versions.h>
#include <sonore/gfx/plugin_editor.h>
#include <sonore/gfx/preset_bar.h>

#include <memory>
#include <string>

namespace gfx = sonore::gfx;

struct SonoreDsp {
  sonore::Smooth gainSm, panSm;

  void prepare(const sonore::ProcessSpec& spec) {
    gainSm.setup((float) spec.sampleRate, 20.0f);
    panSm.setup((float) spec.sampleRate, 20.0f);
    gainSm.snap(1.0f);
    panSm.snap(0.0f);
  }

  void process(sonore::AudioBlock<float>& io, const float* p) {
    if (io.getNumChannels() < 2) return;
    float* L = io.getChannelPointer(0);
    float* R = io.getChannelPointer(1);
    const float gain = sonore::dbToGain(p[0]);
    for (size_t i = 0; i < io.getNumSamples(); ++i) {
      const float g = gainSm.next(gain), pan = panSm.next(p[1]);
      L[i] *= g * (pan > 0.0f ? 1.0f - pan : 1.0f);
      R[i] *= g * (pan < 0.0f ? 1.0f + pan : 1.0f);
    }
  }

  // [main thread] The editor; defined below, once the parameter table exists.
  std::unique_ptr<gfx::AudioProcessorEditor> createEditor(const gfx::EditorHost& host);
};

#include <sonore/plugin.h>

static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {
    {"gain", "Gain", "dB", -24.0f, 12.0f, 0.0f},
    {"pan", "Pan", "", -1.0f, 1.0f, 0.0f},
};

class TrimEditor : public gfx::AudioProcessorEditor {
public:
  explicit TrimEditor(const gfx::EditorHost& host) : presets_(host.presets) {
    // Set once here, inherited by every child: a scheme change is one call.
    look_.setColourScheme(gfx::LookAndFeel_V4::getMidnightColourScheme());
    setLookAndFeel(&look_);

    for (int i = 0; i < SONORE_NUM_PARAMS; ++i) {
      Knob& k = knobs_[i];
      k.name.setText(kParamTable[i].label);
      k.name.setJustify(gfx::Justify::Centred);
      k.value.setJustify(gfx::Justify::Centred);
      addChild(&k.name);
      addChild(&k.slider);
      addChild(&k.value);
      k.binding.reset(new gfx::SliderAttachment(k.slider, kParamTable[i], i, host));
      // The text under the knob is the host's own text for the value.
      gfx::Label* value = &k.value;
      k.binding->onDisplayChanged = [value](const std::string& text) { value->setText(text); };
      k.binding->sync();
    }
    // Null where the format offers no presets: then there is no bar.
    if (presets_.manager()) addChild(&presets_);
    setSize(SONORE_UI_WIDTH, SONORE_UI_HEIGHT); // with no window; in a host, the window's size
  }

  void editorTick(double) override {
    for (Knob& k : knobs_) k.binding->sync(); // automation, a preset the host loaded
    presets_.tick();
  }

  void paint(gfx::Graphics& g) override { g.fillAll(lookAndFeel().background()); }

  void resized() override {
    const gfx::Rect r = localBounds();
    float top = 0.0f;
    if (presets_.manager()) {
      presets_.setBounds({0.0f, 0.0f, r.w, gfx::PresetBar::kHeight});
      top = gfx::PresetBar::kHeight;
    }
    const float w = r.w / SONORE_NUM_PARAMS;
    for (int i = 0; i < SONORE_NUM_PARAMS; ++i) {
      const float x = w * (float) i;
      knobs_[i].name.setBounds({x, top + 8.0f, w, 20.0f});
      knobs_[i].slider.setBounds({x + 16.0f, top + 32.0f, w - 32.0f, r.h - top - 72.0f});
      knobs_[i].value.setBounds({x, r.h - 36.0f, w, 20.0f});
    }
  }

private:
  struct Knob {
    gfx::Label name, value;
    gfx::Slider slider{gfx::Slider::Style::Rotary};
    std::unique_ptr<gfx::SliderAttachment> binding;
  };
  // Declared first, destroyed last: the children draw with it.
  gfx::LookAndFeel_V4 look_;
  gfx::PresetBar presets_;
  Knob knobs_[SONORE_NUM_PARAMS];
};

inline std::unique_ptr<gfx::AudioProcessorEditor> SonoreDsp::createEditor(const gfx::EditorHost& host) {
  return std::unique_ptr<gfx::AudioProcessorEditor>(new TrimEditor(host));
}

static const sonore::PluginDescriptor kDesc = {
    "com.mycompany.trimeditor", "Trim Editor", "My Company", "1.0.0",
    "A gain and pan with an editor of its own.", "",
    false, kParamTable, SONORE_NUM_PARAMS,
};

#include <sonore/formats.h>
```

## Widgets

`gfx/widgets.h` has the basics: `sonore::gfx::Slider` (rotary, linear and bar
styles), `sonore::gfx::Button`, `sonore::gfx::Label` and
`sonore::gfx::ComboBox`. The other headers under `gfx/` add:

- text fields, tables and tree views,
- menus, a menu bar and toolbars,
- a colour selector, a code editor and on-screen keyboards, one of them for MPE:
  `keyboard.onMpeMessage = host.sendMidi` plays it (`sendMidi`, in the
  `EditorHost` your editor is given, takes any channel message: a pitch or
  modulation wheel's too),
- images: PNG, JPEG, GIF, and SVG through `sonore::gfx::Drawable`,
- layout helpers: `sonore::gfx::FlexBox` and `sonore::gfx::Grid`,
- a level meter, `sonore::gfx::LevelMeter` in `gfx/level_meter.h`,
- audio displays in `gfx/audio_display.h`: `sonore::gfx::AudioVisualiser` (a
  scope), `sonore::gfx::WaveformView` (a recording with a playhead) and
  `sonore::gfx::SpectrumView` (an analyzer).

Each header's comment says what it is for, and the
[API reference](../index.md) lists them under *Native GUI*.

A `ComboBox` opens its list through the editor: set
`box.onOpenMenu = [this](gfx::ComboBox& b) { openComboMenu(b); };`, and the
window drops it down as a real menu.

## Choosing a look

Every control is drawn by a `LookAndFeel`, and everything inside a component
inherits the one set on it. Until you set one, that is `LookAndFeel_Sonore`, the
look of the controls on sonore.dev, in its dark scheme. For the light one:

```cpp
// In the editor: a member, declared before the controls that use it.
gfx::LookAndFeel_Sonore look_{gfx::LookAndFeel_Sonore::Light};

// In its constructor:
setLookAndFeel(&look_);
```

`look_.setScheme(...)` switches it while the editor is open; repaint the editor
after. Paint the editor's ground with `lookAndFeel().background()` and it
follows.

For your own colour, subclass it and override `accent()` and `glow()`. For your
own knob, override `drawRotarySlider`. The same goes for every other control.
`LookAndFeel_V1` to `LookAndFeel_V4` are four classic looks, and a plain
`LookAndFeel` is the one 1.0 had.

## Showing the level

`LevelMeter` draws one bar per channel from the peaks a `sonore::LevelFeed`
carries out of `process()`:

```cpp
// In SonoreDsp: a member, and the end of process() feeds it.
sonore::LevelFeed level;
// ...
const float* ch[2] = {io.getChannelPointer(0),
                      io.getNumChannels() > 1 ? io.getChannelPointer(1) : nullptr};
level.push(ch, 2, (uint32_t) io.getNumSamples());

// In the editor: gfx::LevelMeter meter_; then, in the constructor:
meter_.setFeed(&dsp.level);
addChild(&meter_);

// And in editorTick(double now):
meter_.update(now - last_);  // double last_ = 0.0; is a member
last_ = now;
```

A bar rises at once and falls 24 dB a second (`setFallRate`), its highest level
stays marked (`setPeakHold`), and a channel that reached full scale keeps its
clip light on until the meter is clicked. Each meter needs a feed of its own.

## Showing the spectrum

`SpectrumView` draws what a `sonore::SpectrumFeed` measured. The feed belongs
to whatever owns the audio, as a scope's buffer does: `process()` pushes each
block into it, and the view only points at it. The plugin wrappers already
keep one for the output and one for the input, for the web bridge. A native
editor can keep its own:

```cpp
// In SonoreDsp: a member, and the end of process() feeds it.
sonore::SpectrumFeed spectrum;
double rate = 48000.0; // set in prepare()
// ...
const float* ch[2] = {io.getChannelPointer(0),
                      io.getNumChannels() > 1 ? io.getChannelPointer(1) : nullptr};
spectrum.push(ch, 2, (uint32_t) io.getNumSamples()); // a null channel is skipped

// createEditor() is a member of the DSP, so it can hand the editor the feed
// and the rate. In the editor's constructor:
view_.setFeeds(feed);       // an input feed, if you keep one, as a second argument
view_.setSampleRate(rate);
view_.setStyle(gfx::SpectrumView::Style::Curve);
addChild(&view_);

// And in editorTick(double now), whose time is in seconds and only goes up:
view_.update(now - last_);  // double last_ = 0.0; is a member
last_ = now;
```

`setFeeds` turns the feeds on (`setActive(true)`). It runs on the main thread,
which is where a feed allocates its ring; until something turns a feed on,
`push()` returns at once. The view draws a curve, a line, bars or LED ladders.
It can smooth by a fraction of an octave, tilt the display in dB per octave,
hold peaks, show the input faint behind the output, and draw an equaliser's
response over the top (`setCurve`). Every colour defaults to the look and
feel's.

## OpenGL, Metal and native views

`sonore::gfx::OpenGLContext` (`gfx/opengl.h`: Windows, macOS, Linux) and
`sonore::gfx::MetalContext` (`gfx/metal.h`: macOS) draw over one component of
an editor. `HWNDComponent`, `NSViewComponent` and `XEmbedComponent`
(`gfx/native_embed.h`) are components that hold somebody else's window. All of
them need the window that your editor is in, and `nativeWindow()` names it: an
`HWND`, an `NSView` or an X window, in every format and in the standalone.

It is null in the editor's constructor and destructor, when there is no window,
and in a test without one. So attach from `editorTick()`, the first time that
it is not null:

```cpp
// test-run
#define SONORE_NUM_PARAMS 1
#define SONORE_UI_WIDTH 320
#define SONORE_UI_HEIGHT 240
#include <sonore/dsp.h>
#include <sonore/gfx/opengl.h>
#include <sonore/gfx/plugin_editor.h>

#include <atomic>
#include <memory>

namespace gfx = sonore::gfx;

struct SonoreDsp {
  sonore::Smooth gainSm;

  void prepare(const sonore::ProcessSpec& spec) {
    gainSm.setup((float) spec.sampleRate, 20.0f);
    gainSm.snap(1.0f);
  }

  void process(sonore::AudioBlock<float>& io, const float* p) {
    for (size_t i = 0; i < io.getNumSamples(); ++i) {
      const float g = gainSm.next(p[0]);
      for (size_t c = 0; c < io.getNumChannels(); ++c) io.getChannelPointer(c)[i] *= g;
    }
  }

  std::unique_ptr<gfx::AudioProcessorEditor> createEditor(const gfx::EditorHost& host);
};

#include <sonore/plugin.h>

static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {
    {"gain", "Gain", "", 0.0f, 1.0f, 1.0f},
};

class GlowEditor : public gfx::AudioProcessorEditor, private gfx::OpenGLRenderer {
public:
  explicit GlowEditor(const gfx::EditorHost& host) : gain_(slider_, kParamTable[0], 0, host) {
    addChild(&glow_);
    addChild(&slider_);
    gl_.setRenderer(this);
    setSize(SONORE_UI_WIDTH, SONORE_UI_HEIGHT);
  }
  ~GlowEditor() override { gl_.detach(); }

  void editorTick(double) override {
    gain_.sync();
    level_ = slider_.value();
    if (!attached_ && nativeWindow()) {
      attached_ = true; // once: a machine with no OpenGL says no every time
      if (!gl_.attachTo(glow_, nativeWindow())) glow_.setText(gl_.lastError());
    }
    gl_.triggerRepaint();
    gl_.tick(); // the clock on Linux; Windows and macOS have their own as well
  }

  void paint(gfx::Graphics& g) override { g.fillAll(lookAndFeel().background()); }

  void resized() override {
    const gfx::Rect r = localBounds();
    glow_.setBounds({10.0f, 10.0f, r.w - 20.0f, r.h - 60.0f});
    slider_.setBounds({10.0f, r.h - 40.0f, r.w - 20.0f, 30.0f});
  }

private:
  // On the context's own thread, so what they read is atomic.
  void newOpenGLContextCreated() override {}
  void renderOpenGL() override {
    gfx::OpenGLHelpers::clear(gfx::Colour((uint8_t) (255.0f * level_), 60, 20));
  }
  void openGLContextClosing() override {}

  gfx::Label glow_;
  gfx::Slider slider_{gfx::Slider::Style::LinearHorizontal};
  gfx::SliderAttachment gain_;
  std::atomic<float> level_{1.0f};
  bool attached_ = false;
  gfx::OpenGLContext gl_;
};

inline std::unique_ptr<gfx::AudioProcessorEditor> SonoreDsp::createEditor(const gfx::EditorHost& host) {
  return std::unique_ptr<gfx::AudioProcessorEditor>(new GlowEditor(host));
}

static const sonore::PluginDescriptor kDesc = {
    "com.mycompany.glow", "Glow", "My Company", "1.0.0",
    "A gain whose editor lights up with it, in OpenGL.", "",
    false, kParamTable, SONORE_NUM_PARAMS,
};

#include <sonore/formats.h>
```

What the component paints itself, and its children, are drawn over the OpenGL
picture; where the context could not be made, they are all there is. The
picture lies over everything else of the editor's in that rectangle, so a panel
that opens across it has to hide the component first.

A window of somebody else's needs a line in every tick rather than one attach.
Name the window, then bring what you embed into line with its component:

```cpp
void editorTick(double) override {
  embedded_.setParentWindow(nativeWindow()); // NSViewComponent: setParentView()
  embedded_.updateBounds();
}
```

None of these has to be taken out before the window closes: an OpenGL or Metal
context ends with it, and an embedded window is handed back.

## LookAndFeel

Appearance lives in a `sonore::gfx::LookAndFeel`, separately from behaviour.
`setLookAndFeel()` on a widget applies to it and everything inside it.
`sonore::gfx::LookAndFeel_V4` draws from nine colours, with four built-in
schemes: `getDarkColourScheme()`, `getMidnightColourScheme()`,
`getGreyColourScheme()` and `getLightColourScheme()`. For a look of your own,
derive from `LookAndFeel` and override the `draw...` methods you want, such as
`drawRotarySlider`, `drawButton` and `drawLinearSlider`.

## The preset bar

`sonore::gfx::PresetBar` is the strip the generic editor shows: the preset's
name (marked when the sound has changed since it was loaded), previous and
next, Save, and a menu with Save As, Rename, Delete, Import, Export and Show
Folder. Construct it with `host.presets` and call `tick()` each frame, as above.
An editor with an undo history can make each load one undo step through
`wrapLoad`. [Presets](presets.md) covers what it manages.

## Where it appears

- **CLAP, VST3 and AU** open the editor inside the host's window.
- **The standalone application** opens it under a bar
  whose Audio settings panel picks the output, the input and the MIDI keyboard
  (`gfx/standalone_shell.h`). The editor has the size and the limits it has in a
  host; the window is the bar's height taller. On Linux it needs X11 (or XWayland) and
  neither GTK nor WebKitGTK. A build with a licence gate shows the webview
  instead.
- **LV2** shows the webview on Windows. On Linux it shows the webview or the
  native editor, chosen as in CLAP and VST3 -- though never an editor of the
  plugin's own (`createEditor`), which its DSP would have to make and an LV2
  interface may not reach. On macOS an LV2 build promises no interface, and the
  host shows its generic controls.

The showcase example (`sdk/examples/showcase/`) is a larger editor: menus, a
code editor, an SVG logo, a colour selector and the APVTS attachments.
`sdk/tests/showcase_test.cpp` drives it with no window at all: an editor is a
widget, and it renders into a bitmap. The font comes from the window, so a test
without one sets its own (`setFont()`) before it draws, or there is no text.
