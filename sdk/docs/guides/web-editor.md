# The web editor

A plugin's face as an HTML page, shown in the operating system's webview and
wired to the plugin through `window.sonore`. The bridge is the same one the
browser preview in [Sonorie](https://sonorie.com)'s studio provides, so a page
approved there opens unchanged in a DAW.

## Supplying the page

Before the last include, define `SONORE_UI_HTML` as the whole HTML document,
and `SONORE_UI_WIDTH` and `SONORE_UI_HEIGHT` as its size (700 by 420 when left
out). A plugin with a page opens it in the webview, as long as
`PluginDescriptor::editor` is left at `sonore::EditorKind::Auto`.

Visual Studio refuses a string literal longer than about 16 KB (error C2026),
which a real page soon is. Keep such a page as a file in a folder of its own and
compile the folder in, with no `SONORE_UI_HTML` at all (see *A folder beside the
page* below), or cut the string into adjacent ones, which the compiler joins:
`R"HTML(...)HTML" R"HTML(...)HTML"`, each opened on the line the last one closed.

```cpp
// test-run
#define SONORE_NUM_PARAMS 2
#include <sonore/dsp.h>

struct SonoreDsp {
  sonore::Smooth driveSm;

  void prepare(const sonore::ProcessSpec& spec) {
    driveSm.setup((float) spec.sampleRate, 12.0f);
    driveSm.snap(1.0f);
  }

  void process(sonore::AudioBlock<float>& io, const float* p) {
    const float out = sonore::dbToGain(p[1]);
    for (size_t i = 0; i < io.getNumSamples(); ++i) {
      const float drive = driveSm.next(p[0]);
      for (size_t c = 0; c < io.getNumChannels(); ++c) {
        float& x = io.getChannelPointer(c)[i];
        x = std::tanh(x * drive) * out;
      }
    }
  }
};

#include <sonore/plugin.h>

static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {
    {"drive", "Drive", "x", 1.0f, 20.0f, 2.0f},
    {"output", "Output", "dB", -24.0f, 12.0f, 0.0f},
};

static const sonore::PluginDescriptor kDesc = {
    "com.mycompany.webdrive", "Web Drive", "My Company", "1.0.0",
    "A drive with a page for a face.", "",
    false, kParamTable, SONORE_NUM_PARAMS,
};

#define SONORE_UI_WIDTH 420
#define SONORE_UI_HEIGHT 160
#define SONORE_UI_HTML R"HTML(<!doctype html><html><head><meta charset="utf-8">
<style>body{margin:0;font:13px system-ui,sans-serif;background:#16181c;color:#e6e6e6}
#rows{padding:16px;box-sizing:border-box}
label{display:flex;gap:12px;align-items:center;margin:8px 0}input{flex:1}</style></head>
<body><div id="rows"></div><script>
window.addEventListener('sonore:ready', function () {
  var rows = document.getElementById('rows');
  sonore.params.forEach(function (p, i) {
    var label = document.createElement('label');
    var name = document.createElement('span'); name.textContent = p.label;
    var input = document.createElement('input');
    input.type = 'range'; input.min = 0; input.max = 1; input.step = 0.001;
    var text = document.createElement('span');
    var show = function (v) {
      input.value = sonore.toNormalised(i, v);
      text.textContent = sonore.format(i, v); // the host's own text
    };
    // A drag is one gesture: one automation pass, one undo step in the host.
    // It ends when the pointer lets go, not on 'change', which never comes when
    // the slider is back where it was: the host would go on holding it.
    input.addEventListener('pointerdown', function () { sonore.begin(i); });
    input.addEventListener('input', function () {
      sonore.set(i, sonore.fromNormalised(i, Number(input.value)));
      text.textContent = sonore.format(i);
    });
    ['pointerup', 'pointercancel'].forEach(function (up) {
      input.addEventListener(up, function () { sonore.end(i); });
    });
    label.appendChild(name); label.appendChild(input); label.appendChild(text);
    rows.appendChild(label);
    show(p.value);
    // Every change, from this page or from the host's automation.
    sonore.on(function (values, index, value) { if (index === i) show(value); });
  });
});
</script></body></html>)HTML"

#include <sonore/formats.h>
```

In a plugin window the page reaches the frame: the SDK takes the margin and the
padding off `html` and `body`. Put the space around your controls on an element
inside the body, as `#rows` does here.

The page starts work on the `sonore:ready` event, which fires once the bridge
exists. A knob turned on the page sends the same parameter and gesture events a
host's own control does, so the host records it as automation. Values reach the
audio thread through a lock-free queue.

## What the page gets

| Member | |
| --- | --- |
| `sonore.name`, `sonore.vendor`, `sonore.params` | identity, and every parameter in the plugin's order: `id`, `label`, `unit`, `min`, `max`, `default`, `step`, `skew`, `readOnly`, `value`, `names`, `options` (a stepped control's positions; null for a continuous one), `curve` (`'log'` or `'linear'`), `group` |
| `get(p)`, `set(p, v)` | plain values; a parameter is named by index, id, label or the object itself |
| `begin(p)`, `end(p)` | a gesture around a drag |
| `on(cb)` | `cb(values, index, value)` on any change |
| `format(p, v)`, `toNormalised(p, v)`, `fromNormalised(p, n)` | the host's text, and its automation curve |
| `onLevel(cb)`, `onVU(cb)` | meters, up to about thirty times a second while the level moves (not a clock) |
| `onGR(cb)`, `gr` | gain reduction in positive dB, from a DSP that declares `float gainReduction() const`; 0 from one that does not |
| `onSpectrum(cb, {input})`, `spectrumFrame`, `sampleRate` | the output's spectrum, and the input's when `input` is true: `cb(out, input, sampleRate)`, 256 dBFS values each (`input` is null unless asked for) on a fixed log grid from 20 Hz to 20 kHz, up to about thirty times a second; see *A spectrum on the page* below |
| `noteOn(note, velocity)`, `noteOff(note)`, `onNotes(cb)` | on-screen keyboards for an instrument |
| `midi(status, data1, data2)` | any other channel message: a modulation wheel is `midi(0xB0, 1, value)`, a pitch wheel `midi(0xE0, v & 127, v >> 7)` with `v` at rest at 8192; an MPE keyboard gives each note a channel |
| `presets`, `loadPreset(i)` | factory presets by name, applied in the plugin |
| `onPresets(cb)`, `userPresets`, `currentPreset` | the user's own presets, and the preset the sound is on; see *The user's presets* below |
| `loadUserPreset(id)`, `saveUserPreset(name, replace)`, `renameUserPreset(id, name)`, `deleteUserPreset(id, forever)`, `duplicateUserPreset(id)`, `onPresetError(cb)` | what a preset menu does |
| `importPreset()`, `exportPreset()`, `showPresetFolder()` | a preset file in from anywhere, and loaded; the sound out to one; the folder in Explorer or Finder. The user picks the file in a native dialog, never the page |
| `chooseFile(purpose)`, `onFile(cb)` | a native file dialog; the path also reaches the DSP's `loadFile(purpose, path)` |
| `loadDropped(event, purpose)` | in a `drop` listener: the dropped file, as if chosen in that dialog; a list of purposes takes one file each |
| `state`, `onState(cb)` | the plugin's state beyond its parameters, as strings |
| `contextMenu(p, x, y)` | the HOST's menu for a control: MIDI learn, automation |
| `captureKeys(on)` | take the keyboard for something that reads keys and is not a text field; a focused text field takes it by itself |

Audio Units have no way to ask their host for a menu, so `contextMenu` does
nothing there, and in an AUv3 `chooseFile` and `loadDropped` do nothing either.
CLAP and VST3 do all of them.

`alert()`, `confirm()` and `prompt()` ask in a dialog over the editor. The page
waits for the answer; the host and the sound do not. On macOS, iOS and Android,
one still up when the editor closes answers as Cancel does. An
`<input type="file">` opens nothing on macOS and Android: call `chooseFile`,
which on a phone does nothing either.

### The user's presets

A preset menu of the page's own, over the files the native preset bar uses
([presets](presets.md)):

```js
sonore.onPresets((presets, current) => {   // now, and whenever either changes
  menu.replaceChildren(...presets.map((p) => new Option(p.name, p.id)));
  menu.value = current.id;
  title.textContent = current.name + (current.modified ? ' *' : '');
});
sonore.onPresetError((why) => { message.textContent = why; });
menu.onchange = () => sonore.loadUserPreset(menu.value);
save.onclick = () => sonore.saveUserPreset(nameField.value); // no argument: over the current one
```

Nothing is read until a page calls `onPresets`. In LV2 it is never answered:
that interface has the plugin's ports and not its state.

### A dropped sample

A sample dropped on a pad:

```js
pad.addEventListener('dragover', (e) => e.preventDefault()); // or there is no drop
pad.addEventListener('drop', (e) => sonore.loadDropped(e, 'sample'));
sonore.onFile((purpose, path) => { if (path) name.textContent = path.split(/[\\/]/).pop(); });
```

The complete list, with types, is `sonore/sonore.d.ts`, installed with the
headers: reference it from TypeScript and the compiler checks the page against
it. `npm run verify:bridge-types` checks that file against the bridge `gui.h`
generates, member for member.

## A spectrum on the page

The plugin measures its spectrum only after the page asks. The first
`sonore.onSpectrum(cb)` turns on the output's feed (`sonore::SpectrumFeed` in
`spectrum_feed.h`), and `{input: true}` turns on the input's as well. A page
that never calls it costs the audio thread nothing.

Each frame has 256 values in dBFS. Point `i` is at
`20 * 1000^(i / 255)` Hz, from 20 Hz to 20 kHz. A full-scale sine that sits on a
bin reads 0 dBFS, and silence reads -140. The rule is fixed: the mono average
of the channels, a Blackman window about 170 ms long at every rate (8192
samples at 44.1 or 48 kHz), and each point shows the loudest bin inside its
band. The Sonorie studio's browser preview measures by the same rule, so an
analyzer looks the same there and in a DAW.

```js
const c = document.querySelector('canvas'), g = c.getContext('2d');
sonore.onSpectrum((out) => {
  g.clearRect(0, 0, c.width, c.height);
  g.beginPath();
  out.forEach((db, i) => {
    const x = i / 255 * c.width;
    const y = (12 - Math.max(-96, Math.min(12, db))) / 108 * c.height;
    i ? g.lineTo(x, y) : g.moveTo(x, y);
  });
  g.stroke();
});
```

The frames arrive only when the spectrum changes, so do not use them as a
clock. `sonore.spectrumFrame` holds the newest frame as `{out, in, sr}`. LV2 does not feed a
spectrum yet, because its interface is a separate module that sees only ports.

## A folder beside the page

A page can bring files: ES modules, a 3D library and its models, textures,
HDRIs, fonts, wasm. Put them in a folder next to the page and compile the
folder into the plugin. Every backend serves it at the page's own address, so
the page loads its files by relative URL, as it would from a web server:

```cmake
sonore_add_plugin(Orbit SOURCES plugin.cpp
  CLAP Orbit VST3 OrbitVST3
  UI_DIR ui UI_ENTRY index.html)
sonore_add_standalone(OrbitApp SOURCES plugin.cpp UI_DIR ui UI_ENTRY index.html)
```

With `UI_ENTRY` the page itself comes from the folder, so the source needs no
`SONORE_UI_HTML`; the entry has to sit at the top of the folder. For a target
made by one of the single-format helpers, call `sonore_add_ui(<target> DIR ui
ENTRY index.html)`. The folder is read at build time, so an edited file is
rebuilt in; a file added or taken away is picked up on the next configure, which
the build starts by itself. Only a file replaced by one of the same name and an
older date is not noticed: run CMake again after that.

```html
<script type="importmap">
  { "imports": { "three": "./vendor/three.module.js" } }
</script>
<script type="module">
  import * as THREE from "three";
  addEventListener("sonore:ready", async () => {
    const bytes = await (await fetch("models/knob.glb")).arrayBuffer();
    /* build the scene, bind sonore.on */
  });
</script>
```

A module runs before `sonore:ready` fires, so a module can listen for it, but
only up to its first `await`: the event does not wait for the rest, and fires
once. Add the listener before anything is awaited, or await inside it, as here.
What the folder holds is answered from memory with its MIME type (a module as
JavaScript, wasm as `application/wasm`); anything else under the page's
address is a 404. A sound or a video in the folder plays and can be sought in.
Set its `src` and leave it at that: on macOS, calling `load()` straight after
makes WebKit drop the sound now and then.

Put everything the page needs in the folder. The page and its frames cannot
navigate away, but a script, a style, an image or a `fetch` from another address
is not a navigation: the webview gets it from the network as any browser does. A
library left on a CDN is missing when the user is offline, and whatever that
server answers runs in your page, with `window.sonore` to set parameters. Hidden files
(`.DS_Store`) stay out. The folder ends up in the binary: about 1.3 MB of
three.js and an HDRI embeds in two seconds and compiles in one.

WebGL works in every webview, on the GPU (Direct3D on Windows, Metal on
macOS). Draw when something changed, or at most 30 frames a second while an
animation runs, and stop while `document.hidden` is true: an editor left open
in a DAW otherwise keeps a GPU busy all session. The first frame compiles the
scene's shaders, which on Direct3D takes a second or two for a lit scene;
WebView2 keeps them for the next open. A page should still work if
`getContext("webgl2")` returns null.

## The keyboard

A key the page does not use goes on to the DAW, so the spacebar still starts
the transport after a click on the page. A key the page does use stays: call
`preventDefault()` on its `keydown`. On Windows, what is pressed with Ctrl or
Alt goes to the DAW without the page being asked, unless a text field or
`captureKeys` has the keyboard. A text field keeps what is typed in it, and
`sonore.captureKeys(true)` keeps everything until it is given back. Copy, paste
and undo work in a text field on every platform. For a button that copies, select
the text and call `document.execCommand('copy')`: `navigator.clipboard` is there
only when the page has an address (see "Per platform" below).

The arrow keys, Page Up, Page Down, Home and End move a focused slider or radio
button, and the DAW does not get those. On Windows every other control passes
them on, a list that scrolls too, unless its `keydown` keeps them; Linux and
macOS send an arrow on only when the page has nothing to do with it. Tab and
Enter stay in the page on Windows, and so does what is pressed in an `<iframe>`
without Ctrl or Alt.

## Per platform

- **Windows**: Edge WebView2. Its SDK (BSD-3-Clause) is fetched from nuget.org
  when CMake configures, and linked statically. `SONORE_WEBVIEW2_DIR` (a CMake
  or environment variable) keeps the download where it survives the build, and
  `-DSONORE_GUI=OFF` leaves the webview out. Without it, or on a machine without
  the Edge runtime, a CLAP or VST3 opens the native editor instead. An LV2 has
  only the page there, and built without it has no interface of its own.
- **Linux**: GTK3 and WebKitGTK, loaded at run time, newest WebKit first. The
  plugin loads on distributions with either version, and builds with no GTK
  development packages installed.
- **macOS**: WKWebView, driven through the Objective-C runtime, so a project
  stays plain C++.

On Windows the page is served from memory at an address of the plugin's own,
`https://<plugin id>-<hash>.sonore.invalid/editor.html`, which never leaves the
process. It reloads like any page, and `localStorage` and IndexedDB work: kept
per plugin (shared by its instances, not by other plugins) and across sessions.
On Linux and macOS a page with a folder is served the same way, under
`sonore-ui://<plugin id>-<hash>/editor.html`, and on Android under
`https://appassets.sonore.local/`. A page without a folder is loaded there as a
string, with no address of its own, so a page that has to run on every
platform should not depend on `localStorage` or on reloading itself.

Either way, keep anything the session must restore in a parameter or in the
plugin's own state (what its `saveState` writes; the page reads it as
`sonore.state` and cannot write it), not in the page's storage: a project moved
to another machine does not carry that.

Only embedded windows are supported: the page lives inside the host's plugin
window, never in a floating one.
