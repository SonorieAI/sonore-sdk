![Sonore SDK](.github/images/banner.jpg)

<p align="center">
  <a href="https://github.com/SonorieAI/sonore-sdk/actions/workflows/sdk.yml"><img src="https://github.com/SonorieAI/sonore-sdk/actions/workflows/sdk.yml/badge.svg?branch=main" alt="Tests"></a>
  <a href="https://github.com/SonorieAI/sonore-sdk/releases/latest"><img src="https://img.shields.io/github/v/release/SonorieAI/sonore-sdk?color=6e8bff" alt="Latest release"></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/licence-Apache%202.0-6e8bff" alt="Licence: Apache 2.0"></a>
  <img src="https://img.shields.io/badge/C%2B%2B-17-6e8bff" alt="C++17">
  <a href="https://discord.gg/4bvsn8r8CG"><img src="https://img.shields.io/badge/chat-Discord-6e8bff" alt="Chat on Discord"></a>
</p>

Sonore SDK is an open-source, header-only C++17 framework for audio plugins and
the applications around them. One source file builds CLAP, VST3, Audio Unit,
AUv3, LV2 and AAX plugins and a standalone application, on Windows, macOS,
Linux, iOS and Android. It has its own DSP library, native user interface
toolkit and plugin host, and it is free to use in commercial and closed-source
products under the [Apache License 2.0](LICENSE).

[Website](https://sonore.dev) ·
[Documentation](https://sonore.dev/docs/) ·
[Releases](https://github.com/SonorieAI/sonore-sdk/releases) ·
[Changelog](sdk/CHANGELOG.md) ·
[Discord](https://discord.gg/4bvsn8r8CG)

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: light)" srcset="sdk/docs/images/nightfall-light.png">
    <img src="sdk/docs/images/nightfall-dark.png" width="720" alt="A synthesiser's editor: a spectrum, a level meter, knobs, a fader and a keyboard holding a chord">
  </picture><br>
  <em>A synthesiser in 220 lines, window included. <a href="sdk/docs/guides/components.md#a-whole-editor">Here is its code.</a></em>
</p>

## A plugin in one file

This is a whole plugin. It builds in every format, with automation, presets,
saved sessions and undo in the host, and a window for its parameters:

<!-- test-run -->
```cpp
#define SONORE_NUM_PARAMS 2
#include <sonore/dsp.h>

struct SonoreDsp {
  sonore::Smooth drive, level;

  void prepare(const sonore::ProcessSpec& spec) {
    drive.setup((float) spec.sampleRate, 20.0f);
    level.setup((float) spec.sampleRate, 20.0f);
  }

  // p[] holds the parameters, in the order of the table below.
  void process(sonore::AudioBlock<float>& io, const float* p) {
    const float push = sonore::dbToGain(p[0]), out = sonore::dbToGain(p[1]);
    for (size_t i = 0; i < io.getNumSamples(); ++i) {
      const float d = drive.next(push), g = level.next(out);
      for (size_t c = 0; c < io.getNumChannels(); ++c) {
        float& x = io.getChannelPointer(c)[i];
        x = std::tanh(x * d) * g;
      }
    }
  }
};

#include <sonore/plugin.h>

static const sonore::ParamInfo kParams[] = {
    {"drive", "Drive", "dB", 0.0f, 36.0f, 12.0f, 0},
    {"level", "Level", "dB", -24.0f, 12.0f, -3.0f, 0},
};

static const sonore::PluginDescriptor kDesc = {
    "com.mycompany.warmth", "Warmth", "My Company", "1.0.0",
    "A soft clipper.", "https://mycompany.com", false, kParams, 2,
};

#include <sonore/formats.h>
```

<p align="center">
  <img src="sdk/docs/images/generic.png" width="520" alt="The window it opens: a slider for Drive and one for Level">
</p>

Define `createEditor()` and the window is yours, drawn with the
[components](#components) below, or give it a web page instead.

## Features

- **Plugin formats**: CLAP, VST3, AU, AUv3, LV2 and AAX from one source, with
  parameters, state, presets, sidechains, latency and MIDI handled the same way
  in each.
- **DSP**: filters, dynamics, equalisers, reverbs, delays, distortion, analogue
  circuit models, oversampling, convolution, FFT, metering, synthesis and
  sampling.
- **User interface**: native components with a dark and a light look, text
  shaping and accessibility, or a web page as the plugin's editor.
- **MIDI**: MPE, per-note expression, MIDI 2.0 and MIDI files.
- **Applications**: audio and MIDI devices, plugin hosting, audio graphs, audio
  files and networking.
- **Coding agents**: a plugin for Claude Code and Codex that lets them look the
  API up instead of guessing it.

## Components

The native toolkit draws its own controls, so they look the same on every system
and in every format. They come in a dark and a light look, and a subclass
gives them your own colours or your own drawing.

![Knobs, sliders, faders, a range slider, a progress bar and a level meter](sdk/docs/images/values.png)
![A waveform, a scope and a spectrum with an equaliser's response](sdk/docs/images/audio.png)
![A piano keyboard and an MPE keyboard](sdk/docs/images/keyboards.png)

There are also buttons, menus, toolbars, text and code editors, a colour
selector, lists, tables, trees, tabs, dialogs, a preset bar and a file browser.
The [components guide](sdk/docs/guides/components.md) shows each one with the
code that draws it.

## Getting Started

The [main](https://github.com/SonorieAI/sonore-sdk/tree/main) branch is always
the newest stable release. New work lands on
[develop](https://github.com/SonorieAI/sonore-sdk/tree/develop) and reaches
`main` in [tagged releases](https://github.com/SonorieAI/sonore-sdk/releases).

Clone the repository, and run the commands below from its root folder:

```
git clone https://github.com/SonorieAI/sonore-sdk
cd sonore-sdk
```

### Create a plugin

```
cmake -DNAME="My Filter" -DVENDOR="My Company" -P sdk/cmake/sonore_new_plugin.cmake
cmake -S MyFilter -B MyFilter/build
cmake --build MyFilter/build --config Release
ctest --test-dir MyFilter/build -C Release
```

This writes a complete project to `MyFilter/`, builds it in every format your
system has and runs its self-checks. Add `-DTYPE=instrument` to the first
command to start from a synthesiser. The
[getting started guide](sdk/docs/guides/getting-started.md) goes through
the plugin's code and how to load it into a DAW.

### Add the SDK to a CMake project

```cmake
include(FetchContent)
FetchContent_Declare(sonore_sdk_source
  GIT_REPOSITORY https://github.com/SonorieAI/sonore-sdk.git
  GIT_TAG        v1.0.0 # or any newer release
  GIT_SHALLOW    TRUE
  SOURCE_SUBDIR  sdk)
FetchContent_MakeAvailable(sonore_sdk_source)

sonore_add_plugin(MyPlugin SOURCES plugin.cpp
  CLAP MyPlugin  VST3 MyPluginVST3  LV2 MyPluginLV2
  BUNDLE_ID com.mycompany.myplugin  VERSION 1.0.0)
```

`add_subdirectory(sdk)` and `find_package(SonoreSDK)` work too. The CMake
functions and their options are described in the
[SDK reference](sdk/README.md#building).

### Build the examples

```
cmake -S sdk -B sdk/build
cmake --build sdk/build --config Release --target SonoreShowcaseApp
```

`SonoreShowcaseApp` runs the showcase without a DAW. Leave `--target` out to
build every example, in every format.

| | |
| :---: | :---: |
| <img src="sdk/docs/images/example-showcase.png" width="400" alt="The showcase example"><br>[**showcase**](sdk/examples/showcase): a waveshaper whose curve you type, with menus and presets | <img src="sdk/docs/images/example-synth.png" width="400" alt="The synth example"><br>[**synth**](sdk/examples/synth): eight voices, a modulation matrix and MPE |
| <img src="sdk/docs/images/example-ducker.png" width="400" alt="The ducker example"><br>[**ducker**](sdk/examples/ducker): a sidechain input | <img src="sdk/docs/images/example-reverb.png" width="400" alt="The reverb example"><br>[**reverb**](sdk/examples/reverb): convolution |
| <img src="sdk/docs/images/example-saturator.png" width="400" alt="The saturator example"><br>[**saturator**](sdk/examples/saturator): a web page as the editor | <img src="sdk/docs/images/example-three.png" width="400" alt="The three example"><br>[**three**](sdk/examples/three): an editor that is a three.js scene |

And [sampler](sdk/examples/sampler), an instrument that remembers its file;
[arp](sdk/examples/arp), which sends MIDI; [splitter](sdk/examples/splitter), with
auxiliary outputs; [trim](sdk/examples/trim), from mono to 7.1; and
[player](sdk/examples/player), a desktop application rather than a plugin. Most of
them share one editor, [`panel.h`](sdk/examples/panel.h), which lays out any
parameter table and is there to be copied.

## Documentation

Guides and the API reference are at [sonore.dev/docs](https://sonore.dev/docs/),
where each minor version keeps its own. The same guides are in this repository:

- [Getting started](sdk/docs/guides/getting-started.md)
- [Parameters and state](sdk/docs/guides/parameters-and-state.md) and
  [presets](sdk/docs/guides/presets.md)
- [The native editor](sdk/docs/guides/native-editor.md),
  [its components](sdk/docs/guides/components.md) and
  [the web editor](sdk/docs/guides/web-editor.md)
- [MIDI and MPE](sdk/docs/guides/midi-and-mpe.md)
- [Hosting plugins](sdk/docs/guides/hosting.md)
- [Testing your plugin](sdk/docs/guides/testing.md)
- [Platforms and formats](sdk/docs/guides/platforms-and-formats.md)
- [Coding agents](sdk/docs/guides/coding-agents.md)
- [Versions and compatibility](sdk/docs/guides/versions.md)

The [SDK reference](sdk/README.md) covers every part of the framework in depth,
and the headers in [`sdk/include/sonore`](sdk/include/sonore) document each class
where it is declared.

The SDK follows [Semantic Versioning](https://semver.org). Within 1.x, code that
builds keeps building and saved sessions keep loading. The
[changelog](sdk/CHANGELOG.md) lists what changed in each release.

## Writing plugins with a coding agent

Coding agents tend to invent names in a library they do not know. The SDK comes
with a plugin that gives them its rules and a local, read-only server to look up
every class, declaration and example. It answers from the version of the SDK
your project uses, and needs [Node.js](https://nodejs.org).

**Claude Code**

```
claude plugin marketplace add SonorieAI/sonore-sdk
claude plugin install sonore-sdk@sonorie
```

**Codex**

```
codex plugin marketplace add SonorieAI/sonore-sdk
codex plugin add sonore-sdk@sonorie
```

The [coding agents guide](sdk/docs/guides/coding-agents.md) covers updates,
Cursor, Antigravity and other agents. [`llms.txt`](llms.txt) and
[`llms-full.txt`](llms-full.txt) index the whole API for any other tool.

## System Requirements

#### Building

- **CMake** 3.21 or newer
- **Windows**: Visual Studio 2022 or newer, with MSVC or clang-cl
- **macOS and iOS**: Xcode
- **Linux**: GCC with C++17 support
- **Android**: the Android SDK and NDK, and a JDK

#### Deployment targets

- **macOS**: macOS 11 or later, on Apple silicon and Intel
- **Windows**: 64-bit Windows
- **Linux**: the distribution the plugin is built on, or a newer one
- **iOS and iPadOS**: 15 or later
- **Android**: Android 9 (API 28) or later

#### Tested with

Every change is built and tested on Windows, Linux, macOS, an iOS simulator and
an Android emulator, and checked with clap-validator, pluginval and Apple's
`auval`. The example plugins have also been run in:

- **Logic Pro 11** on macOS, as Audio Units
- **REAPER 7** on macOS, as Audio Units, VST3, CLAP and LV2
- **FL Studio 2025** on Windows, as VST3 and CLAP

## AAX Plugins

AAX plugins for Pro Tools are built with Avid's AAX SDK, which Avid gives to
[registered developers](https://developer.avid.com/aax/) and this repository does
not include. Point the build at your copy with `-DSONORE_AAX_SDK_ROOT=<folder>`.

Pro Tools Developer, available from your Avid account, loads unsigned plugins for
testing. Retail versions of Pro Tools load only plugins that Avid has approved
and that are signed with PACE's tools. To request them, write to
[audiosdk@avid.com](mailto:audiosdk@avid.com). See
[AAX, for Pro Tools](sdk/docs/guides/platforms-and-formats.md#aax-for-pro-tools)
for the details.

## Support

- **Questions**: ask on [Discord](https://discord.gg/4bvsn8r8CG).
- **Bugs and feature requests**: open an
  [issue](https://github.com/SonorieAI/sonore-sdk/issues).
- **Security**: report vulnerabilities privately, as described in
  [`SECURITY.md`](SECURITY.md).

## Contributing

Contributions are welcome. Please read the
[contribution guidelines](CONTRIBUTING.md) first. Pull requests go to `develop`.

## Licensing

Sonore SDK is licensed under the [Apache License 2.0](LICENSE). You can use it in
open-source, commercial and closed-source products, without fees or royalties.

Third-party components and their licences are listed in
[`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md), together with the notices a
plugin has to include and what each plugin format's owner asks of you.

Sonore SDK is developed by [Sonorie](https://sonorie.com). The names "Sonore" and
"Sonorie" are not part of the licence, so please give a fork a name of its own.
For licensing and naming questions, write to
[legal@sonorie.com](mailto:legal@sonorie.com).
