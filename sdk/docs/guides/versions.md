# Versions and compatibility

The SDK follows Semantic Versioning from 1.0.0, so a version number makes
promises about your code and your users' sessions:

- code that built keeps building within 1.x, and a web page that worked keeps
  working;
- nothing is removed without a deprecation first;
- what a user saved keeps loading.

The promises are written down once, in the SDK's [README](../../README.md),
section *Versions and compatibility*. What has changed, and which changes can
affect an existing plugin's sound or a saved session, is in `sdk/CHANGELOG.md`.

## Releases, `main` and `develop`

A release is a tag in the repository, `v1.0.0`, with its notes on the
[releases page](https://github.com/SonorieAI/sonore-sdk/releases). A published
tag never changes. Build a product against one. `main` is always the newest
release, and new work lands on `develop`.

| You have | It calls itself | What it is for |
| --- | --- | --- |
| a tag such as `v1.2.0` | `1.2.0` | shipping |
| a tag such as `v1.3.0-rc.1` | `1.3.0-rc.1` | trying the next release, and saying what is wrong with it |
| `develop` | `1.3.0-dev` | working on the SDK, or needing today's fix |

What moves in the number says what to expect from an update:

| From | To | What changed |
| --- | --- | --- |
| 1.2.0 | 1.2.1 | fixes, and nothing to change in your code |
| 1.2.1 | 1.3.0 | additions; your code still builds |
| 1.3.0 | 2.0.0 | what was deprecated is gone |

To have CMake fetch a release, name its tag (before 1.0.0 is out, `develop`):

```cmake
include(FetchContent)
FetchContent_Declare(sonore_sdk_source
  GIT_REPOSITORY https://github.com/SonorieAI/sonore-sdk.git
  GIT_TAG        v1.0.0
  GIT_SHALLOW    TRUE
  SOURCE_SUBDIR  sdk)
FetchContent_MakeAvailable(sonore_sdk_source)

sonore_add_clap(MyPlugin SOURCES plugin.cpp)
```

Updating is changing that one line. Before you do, read "Changes that can
affect an existing plugin" in every section of the changelog in between.

## Documentation for the version you have

The documentation at [sonore.dev/docs](https://sonore.dev/docs/) is the newest
release's. Each minor version keeps its own at an address of its own, such as
`sonore.dev/docs/1.2/`, and `sonore.dev/docs/next/` is `develop`'s; the version
in the page's header switches between them. Each release also carries its API
reference as a download, to read offline.

## In code

`<sonore/version.h>` says which SDK a build has: `SONORE_SDK_VERSION_MAJOR`,
`_MINOR`, `_PATCH`, `SONORE_SDK_VERSION_STRING`, and `SONORE_SDK_VERSION`, one
number to compare (major * 10000 + minor * 100 + patch). The string has the
`-dev` or `-rc.1` of a build that is not a release, which
`SONORE_SDK_VERSION_PRERELEASE` has on its own; the number does not.

`audio.h` includes it, so `dsp.h`, `plugin.h` and every plugin have it.
Anywhere else, include it yourself before testing the macros, as the example
below does: an `#if` reads a macro that was never defined as 0.

A part of the API on its way out is marked
`SONORE_DEPRECATED("<version>: use <replacement>")`. It keeps working, and
warns at every use, for at least one minor release; it is removed only in the
next major. A build that cannot act on the warnings yet defines
`SONORE_NO_DEPRECATION_WARNINGS`.

```cpp
// test-run
#include <sonore/version.h>

#include <cstdio>

#if SONORE_SDK_VERSION < 10000
#error "this plugin needs Sonore SDK 1.0 or later"
#endif

// How the SDK marks what is going away; a call to oldGain() warns at compile time.
SONORE_DEPRECATED("1.0: use gain()") inline float oldGain() { return 1.0f; }
inline float gain() { return 1.0f; }

int main() {
  std::printf("built against Sonore SDK %s (%d)\n", SONORE_SDK_VERSION_STRING, SONORE_SDK_VERSION);
  return gain() == 1.0f ? 0 : 1;
}
```

## What is not covered

Anything in a namespace whose name is or ends in `detail` (`detail`,
`eqdetail`); the format wrappers' own namespaces (`clapwrap`, `vst3`, `au`,
`auv3`, `aax`, `lv2`, `lv2ui`, `standalone`) and `wasm_abi.h`, beyond the hooks
and macros these guides describe; the namespaces around one system's own calls
(`win32`, `cocoa`, `gtk`, `android`, `apple`, and in `gfx` `cocoa`, `x11`,
`uikit`, `uia`, `nsax`); the tests, the scripts and the feature map, and
behaviour the documentation calls unspecified. The API reference leaves the
`detail` namespaces out for that reason.

Nor any macro but the ones named below; nor the options of the standalone
application other than `--verify`, `--render` and `--input`, and what it prints.

The audio devices are in `standalone` and are covered, as a program of your own
opens them too:

| System | Output | Input |
| --- | --- | --- |
| Windows | `WasapiOutput` | `WasapiInput` |
| macOS | `CoreAudioOutput` | `CoreAudioInput` |
| Linux | `LinuxOutput`, which takes JACK or ALSA; `JackOutput`, `AlsaOutput` | `AlsaInput` |
| iOS | `IosAudioOutput` | `IosAudioInput` |
| Android | `AAudioOutput` | `AAudioInput` |
| any other | | `NullAudioInput`, which never opens |

`PlatformAudioInput`, in `audio_input.h`, is the input of the system it is
compiled for. An ASIO driver is `asio::AsioOutput`, covered as every namespace
not named above is.

What a plugin writes for the wrappers is covered: `SONORE_NUM_PARAMS`, the
`SONORE_UI_*` macros, the descriptor named `kDesc`, and `SonoreDsp` with the
methods the wrappers look for in it. So are the version and deprecation macros
above, the other macros these guides name, and `SONORE_START_APPLICATION`,
`SONORE_LEAK_DETECTOR` and `SONORE_TRANS`.

What a web page uses is covered: the members of `window.sonore` in
`sonore/sonore.d.ts` and the `sonore:ready` event. A minor version may add
members, and fields to what they hand a page. Two kinds of member are not:

- those that begin with two underscores, which are the host's way in;
- `accent`, `assets`, `skins`, `skin()` and `skinFrame()`, the studio's skins,
  which are empty in a plugin.

What a script checks a plugin with is covered too: the standalone's `--verify`,
whose exit code is 0 for a pass, `--render <file> [seconds]`, and `--input <file>`
with either. A later `--verify` may find what this one does not.

## Your own plugin's versions

The SDK's promise covers the SDK. A plugin keeps its own sessions loading by the
rules in [parameters and state](parameters-and-state.md): append parameters,
never reorder them, and version the plugin's own `StateBag` keys. Factory presets
are appended too, and keep their names ([presets](presets.md)).
