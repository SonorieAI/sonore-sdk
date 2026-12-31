# Hosting plugins

The other direction: an application of your own that loads other people's
plugins, as a DAW does. `sonore/host.h` scans folders, describes what it finds,
loads a plugin and drives it with audio, MIDI, parameters and state.

Which formats it can load:

| Format | |
| --- | --- |
| CLAP | always compiled in |
| VST3, LV2 | compiled in where their C headers are on the include path: `sonore_enable_hosting(<target>)` in CMake arranges it |
| LADSPA | always compiled in: audio and control ports, which is all the format has |
| Audio Units (v2 and v3) | macOS, through `host_au.h`; tested in CI on macOS (`sdk/tests/mac_host_selftest.cpp`, and the hosting tests with the example AUs) |
| VST2 | never |

Without `sonore_enable_hosting` a host still builds and hosts CLAP, but finds no
VST3 or LV2 plugin at all. Call it for every program that hosts.

## Scan, load, run

Scanning means running each plugin file's own code, which is slow and can crash
the host. `sonore::host::scanDirectoryCached` keeps a
`sonore::host::PluginCache` so that neither happens twice:

- a file that has not changed is not opened again;
- before a file is opened, its path is written to the cache file and flushed to
  disk, so a plugin that kills the process is blacklisted on the next run
  instead of killing it again.

A plugin that does not load, or refuses to start, is not one that "has not
changed": a library it needs may be installed later, or the user may allow it.
The next scan tries it again. A file that is no library at all, or holds no
plugin, is left alone until it changes.

Several hosts may use one cache file at the same time: what one blacklists or
forgives reaches the others. They take turns at writing it by a lock on an empty
file beside it, `plugins.cache.lock` here, which stays there. The list of plugins
found is that of the host that saved last: files only another had scanned are
opened again at a later scan.

Which files: `sonore::host::installedPluginFiles()` lists every plugin installed
on the machine, or those of one format, `"CLAP"`, `"VST3"`, `"LV2"`, `"AU"` or
`"LADSPA"`. It looks in the folders each format's specification names
(`standardPluginFolders()`) and in the folders inside them, where many makers
install, and opens nothing. Hand the list to `scanFilesCached()`. The example
below scans one folder it is given.

```cpp
// test-compile
#include <sonore/plugin_cache.h>

#include <cstdio>
#include <memory>
#include <vector>

int main(int argc, char** argv) {
  if (argc < 2) {
    std::printf("usage: scan <plugin folder>\n");
    return 0;
  }
  using namespace sonore::host;

  // [main thread] Scan, remembering what was found and what crashed.
  PluginCache cache;
  cache.load("plugins.cache"); // false the first time: there is nothing yet
  const std::vector<PluginDescription> found = scanDirectoryCached(argv[1], cache, "plugins.cache");
  for (const PluginDescription& d : found)
    std::printf("%-5s %s by %s%s\n", d.format.c_str(), d.name.c_str(), d.vendor.c_str(),
                d.isInstrument ? " (instrument)" : "");
  if (found.empty()) return 0;

  // Load the first, and give it its buffers. Null when the file moved, the id
  // is gone or the plugin refused to start.
  std::unique_ptr<HostedPlugin> plugin = loadPlugin(found[0]);
  if (!plugin || !plugin->prepare(48000.0, 512, 2)) return 1;
  for (int i = 0; i < plugin->numParameters(); ++i)
    std::printf("  %s = %s\n", plugin->parameter(i).name.c_str(),
                plugin->parameterText(i, plugin->parameterValue(i)).c_str());

  // [audio thread, in a real host] One block, in place. process() allocates
  // nothing: prepare() sized every buffer.
  std::vector<float> left(512, 0.0f), right(512, 0.0f);
  float* channels[2] = {left.data(), right.data()};
  sonore::AudioBlock<float> block(channels, 2, 512);
  plugin->process(block);

  // A session: the plugin's own state, to hand back to loadState() later.
  std::vector<uint8_t> state;
  plugin->saveState(state);
  std::printf("latency %u samples, state %zu bytes\n", (unsigned) plugin->latencySamples(), state.size());
  return 0;
}
```

`sonore::host::HostedPlugin` is the same interface whatever the format:

- parameters: `numParameters`, `parameterValue`, `setParameterValue`,
  `parameterText`. A plugin may rename them while it runs: poll
  `takeParameterInfoChanged()` where you poll `drainParameterEdits()`, and draw
  the names again when it is true, starting from `numParameters()`;
- settings that are no parameter, such as the file a sampler plays: `numProperties`,
  `property` for the name and type, `propertyValue`, `setPropertyValue`, and
  `drainPropertyChanges` for the ones the plugin changed. LV2 plugins have them; in
  the other formats the list is empty;
- state: `saveState`, `loadState`. With audio stopped, the state has what was just set;
- a preset in a file: `loadPresetFile()` and `savePresetFile()` (`plugin_cache.h`), or
  `loadPresetState()` for bytes read some other way, which tells a VST3 plugin the file;
- presets, and which one it is on (`currentPreset()`); latency and tail, MIDI in and
  out, and bypass;
- the song: `setTransport` takes the tempo, position, time signature and loop as a
  `sonore::TransportInfo`, and tells the plugin in its format's own way;
- what a plugin logs: `sonore::host::setPluginLog()`, called before loading, gets the
  messages of CLAP and LV2 plugins;
- a restart: when `takeRestartRequest()` is true, call `release()`, look at `buses()`
  and the parameters again, and `prepare()`. A plugin asks for one when its latency,
  its buses or its parameter list changes. Read `latencySamples()` after every
  `prepare()`: a plugin that has another latency from then on need not ask;
- an export: `setOffline(true)` before `prepare()` says it is not in real time, and
  `setOffline(false)` that it plays again;
- its track: `setTrackInfo()` with the name and colour, again whenever they change;
- the other buses: `buses` lists them, `setBusActive` asks for one, `feedBus` gives
  a sidechain its audio and `busOutput` reads an extra output;
- the plugin's editor: `hasEditor`, and `openEditor` into a native parent
  window.

The threading follows the plugin side's rules. Scanning, loading, `prepare()`,
state and parameter reads run on the main thread; `process()` runs on the audio
thread.

Call `setTransport()` on the audio thread before each `process()`, or once, for a
song that neither jumps nor changes tempo: a block with no call of its own carries
on from the last. A plugin that is never told where the song is runs a synced delay
at a tempo of its own.

A sidechain or an extra output is off until it is asked for, and a plugin that can
be told so knows that nothing is connected. Ask with `setBusActive()` before
`prepare()`; then, on the audio thread, call `feedBus()` before each `process()` and
`busOutput()` after it. Bus 0 is the main one, which `process()` itself takes. A
sidechain that is not fed for a block hears silence.

## More than one plugin

`sonore::host::PluginGraph` (`graph.h`) runs hosted plugins as a graph:

- `addNode()` takes a loaded plugin;
- `connect()` routes audio, from any output bus to any input bus: a kick into a
  compressor's sidechain is `connect(kick, 0, compressor, 1)`;
- `connectMidi()` routes the notes one plugin emits into another;
- `disconnect()`, `disconnectMidi()` and `removeNode()` undo those, and hand the plugin
  back; with audio stopped, and `update()` after;
- `update()` takes up what was rewired, with audio stopped, and prepares only the plugins
  that need it, so held notes and reverb tails in the others go on. `prepare()` starts
  them all from silence. To put an effect into a chain that is playing:

  ```cpp
  graph.prepareFor(*effect); // audio still runs: this is the slow part
  // Audio stopped, for a moment:
  const auto id = graph.addNode(std::move(effect));
  graph.disconnect(synth, reverb);
  graph.connect(synth, id);
  graph.connect(id, reverb);
  graph.setBypassed(id, true);
  graph.update();
  // Audio runs again:
  graph.setBypassed(id, false); // it fades in
  ```
- `process()` runs the graph in dependency order;
- `latencySamples()` is how late the graph is and `tailSamples()` how long it rings on,
  which is what an export renders past the end;
- `saveState()` writes the whole graph into a session and `loadState()` brings it back:

  ```cpp
  sonore::host::PluginGraph::Restored restored;
  graph.loadState(data, size, [&](const sonore::host::PluginDescription& saved) {
    const auto* here = sonore::host::findPlugin(cache.plugins(), saved);
    return here ? sonore::host::loadPlugin(*here) : nullptr;
  }, &restored);
  ```

  `restored.missing` names the plugins that are not installed. They stay in the session,
  settings and connections, when it is saved again. `restored.refused` has the plugins
  that are installed and would not take their settings, as an older version than the
  session's may not. Those settings are **not** in the session when it is saved again:
  each entry holds them, in `state`, so keep them beside it, or ask the user before
  saving over the file. The same goes for `restored.disconnected`, the connections to a
  bus the installed version has not got;
- `automate()` moves a parameter on a given sample of the next block, later by as much as
  the audio reaching that plugin is. Ask for room with `setAutomationRoom()` before
  `prepare()`, as many moves as you send one plugin before a block. Blocks may be
  shorter than the prepared size, down to 16 samples:

  ```cpp
  graph.setAutomationRoom(256);
  graph.prepare(48000.0, 512, 2);
  // On the audio thread, before process():
  graph.automate(filter, cutoffIndex, 0.8, 137);
  ```

  Audio Units, LV2 and LADSPA plugins are run once more for each sample something moves
  on, so send a curve as the points it needs and not one per sample.

- `setBypassed()` switches one plugin off while audio runs, whether or not it has a bypass
  of its own: its input comes out instead, as late as the plugin is, with a short fade.
  The plugin goes on running, so this saves no processor time;
- `setOffline()` tells every plugin in it of an export;
- `setTransport()` tells every plugin in it, one behind a latency the time of the
  music that reaches it: the turn of a loop, a change of tempo and a stop get there
  as late as the audio does.

`gfx/plugin_list.h` is the table a host shows of the plugins it knows about.

## Building a host

```
add_executable(MyHost main.cpp)
target_link_libraries(MyHost PRIVATE sonore_sdk)   # SonoreSDK::sonore_sdk from find_package
sonore_enable_hosting(MyHost)
```

The SDK's own host tests are built on this header (`sdk/tests/host_test.cpp`,
`sdk/tests/render_tool.cpp`): they load the plugins the SDK builds, as a DAW
would, on every run.
