![Sonore SDK](.github/images/banner.jpg)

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

## Features

- **Plugin formats**: CLAP, VST3, AU, AUv3, LV2 and AAX from one source, with
  parameters, state, presets, sidechains, latency and MIDI handled the same way
  in each.
- **DSP**: filters, dynamics, equalisers, reverbs, delays, distortion, analogue
  circuit models, oversampling, convolution, FFT, metering, synthesis and
  sampling.
- **User interface**: native widgets with look-and-feel themes, text shaping and
  accessibility, or a web page as the plugin's editor.
- **MIDI**: MPE, per-note expression, MIDI 2.0 and MIDI files.
- **Applications**: audio and MIDI devices, plugin hosting, audio graphs, audio
  files and networking.
- **Coding agents**: a plugin for Claude Code and Codex that lets them look the
  API up instead of guessing it.

<p align="center">
  <img src=".github/images/showcase.png" width="700" alt="The showcase example's native editor"><br>
  <em>The <a href="sdk/examples/showcase">showcase example</a>, drawn with the SDK's own widgets.</em>
</p>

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

| Example | What it shows |
| --- | --- |
| [showcase](sdk/examples/showcase) | a waveshaper with a native editor, menus and presets |
| [saturator](sdk/examples/saturator) | an effect with a web page as its editor |
| [three](sdk/examples/three) | an editor that is a three.js scene |
| [synth](sdk/examples/synth), [sampler](sdk/examples/sampler) | instruments |
| [arp](sdk/examples/arp) | MIDI output |
| [ducker](sdk/examples/ducker), [splitter](sdk/examples/splitter) | a sidechain input, and auxiliary outputs |
| [reverb](sdk/examples/reverb), [trim](sdk/examples/trim) | convolution, and flexible channel layouts |
| [player](sdk/examples/player) | a desktop application rather than a plugin |

## Documentation

Guides and the API reference are at [sonore.dev/docs](https://sonore.dev/docs/),
where each minor version keeps its own. The same guides are in this repository:

- [Getting started](sdk/docs/guides/getting-started.md)
- [Parameters and state](sdk/docs/guides/parameters-and-state.md) and
  [presets](sdk/docs/guides/presets.md)
- [The native editor](sdk/docs/guides/native-editor.md) and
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
