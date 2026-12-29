// SPDX-License-Identifier: Apache-2.0
// An AAX with everything a plugin may ask Pro Tools for: notes in and out, a
// key input, extra outputs and the timeline. What it says of itself when it
// is scanned, and what its DSP is then handed. See aax_test.cpp.
#include <sonore/dsp.h>
#include <sonore/plugin.h>

struct SonoreDsp {
  sonore::TransportInfo seen;
  float key = 0.0f;
  bool keyInUse = false;
  size_t numAux = 0;
  void prepare(const sonore::ProcessSpec&) {}
  void setTransport(const sonore::TransportInfo& t) { seen = t; }
  void process(sonore::AudioBlock<float>&, sonore::AudioBlock<float>&, const float*) {}
  void process(sonore::ProcessContext& ctx, const float*) {
    key = ctx.sidechain.getNumChannels() ? ctx.sidechain.getChannelPointer(1)[0] : -1.0f;
    keyInUse = ctx.sidechainActive;
    numAux = ctx.numAux;
    for (size_t b = 0; b < ctx.numAux; ++b)
      for (size_t c = 0; c < ctx.aux[b].getNumChannels(); ++c)
        for (size_t i = 0; i < ctx.aux[b].getNumSamples(); ++i) ctx.aux[b].getChannelPointer(c)[i] = 10.0f * (float) (b + 1);
    for (const auto& e : ctx.midi)
      if (e.message.isNoteOn())
        ctx.midiOut.addEvent(sonore::MidiMessage::noteOn(0, e.message.getNoteNumber() + 12, 90), e.samplePosition + 1);
  }
};

#define SONORE_NUM_PARAMS 1
static const sonore::ParamInfo kParamTable[] = {{"gain", "Gain", "\xC2\xB0", 0.0f, 1.0f, 1.0f, 0}};
static const sonore::AuxBusInfo kAux[] = {{"Low", 1}, {"High", 2}};
static sonore::PluginDescriptor describe() {
  sonore::PluginDescriptor d;
  d.id = "com.sonorie.test.aaxlayout";
  // Longer than any short form, and each of them ends inside a character.
  d.name = "\xE3\x82\xB3\xE3\x83\xBC\xE3\x83\xA9\xE3\x82\xB9\xE3\x82\xB3\xE3\x83\xBC"
           "\xE3\x83\xA9\xE3\x82\xB9\xE3\x82\xB3\xE3\x83\xBC\xE3\x83\xA9\xE3\x82\xB9";
  d.vendor = "Sonorie";
  d.params = kParamTable;
  d.numParams = 1;
  d.auxOutputs = kAux;
  d.numAuxOutputs = 2;
  d.producesMidi = true;
  d.minChannels = 1;
  return d;
}
static const sonore::PluginDescriptor kDesc = describe();

#include <sonore/clap_wrapper.h>
#include <sonore/aax_wrapper.h>

#include "aax_host.h"

using namespace aaxhost;

namespace {
/** A MIDI node: what Pro Tools has for the plugin, and what it was given. */
struct Node : AAX_IMIDINode {
  std::vector<AAX_CMidiPacket> packets;
  AAX_CMidiStream stream{};
  AAX_CMidiStream* GetNodeBuffer() override {
    stream.mBufferSize = (uint32_t) packets.size();
    stream.mBuffer = packets.data();
    return &stream;
  }
  AAX_Result PostMIDIPacket(AAX_CMidiPacket* p) override { packets.push_back(*p); return AAX_SUCCESS; }
  AAX_ITransport* GetTransport() override { return nullptr; }
};
std::string joined(const std::vector<std::string>& all) {
  std::string s;
  for (const std::string& one : all) s += (s.empty() ? "" : ", ") + one;
  return s;
}
} // namespace

int main() {
  std::printf("scanned\n");
  {
    Scan scan;
    check(scan.result == AAX_SUCCESS && scan.collection.effects.size() == 1, "it registers");
    if (scan.collection.effects.empty()) return 1;
    const EffectSeen& effect = *scan.collection.effects[0];
    check(scan.collection.id == kDesc.id && scan.collection.manufacturer == "Sonorie", "under its id and vendor");
    check(effect.names.size() == 5 && effect.names[4] == "\xE3\x82\xB3", "with names for narrow places");
    bool whole = true;
    for (const std::string& name : effect.names)
      whole = whole && sonore::StateBag::isUtf8Text((const uint8_t*) name.data(), name.size());
    check(whole && effect.names[1].size() == 30 && effect.names[2].size() == 15 && effect.names[3].size() == 6,
          "each ending on a whole character");
    check(effect.components.size() == 2, "as mono and as stereo");
    std::vector<AAX_CPropertyValue> ids;
    for (const Component* c : effect.components) {
      const char* wanted[] = {"in", "out", "length", "clock", "midi in", "midi out", "key", "data"};
      bool all = c->fields.size() == 8;
      for (int i = 0; i < 8; ++i) all = all && c->fields.count(i) && c->fields.at(i) == wanted[i];
      check(all, "every field of the algorithm's context is described");
      check(joined(c->stems) == "Low (mono)/1, High (stereo)/2", "with its extra outputs");
      check(c->process != nullptr && c->properties, "and an algorithm");
      if (!c->properties) continue;
      check(c->properties->values.count((int) AAX_eProperty_SideChainStemFormat) &&
                c->properties->values.count((int) AAX_eProperty_UsesTransport),
            "that takes a key and the timeline");
      ids.push_back(c->properties->values[(int) AAX_eProperty_PlugInID_Native]);
    }
    check(ids.size() == 2 && ids[0] != ids[1], "each width under an id of its own");
  }

  {
    const sonore::aax::Display display(0);
    const auto shown = [&](int32_t room) {
      AAX_CString text;
      display.ValueToString(1.0f, room, &text);
      return std::string(text.Get());
    };
    check(shown(4) == "1.00" && shown(6) == "1.00 " && shown(7) == "1.00 \xC2\xB0" && shown(64) == shown(7),
          "a value for a narrow readout ends on a whole character");
  }

  Controller controller;
  sonore::aax::Effect e;
  check(e.Initialize(&controller) == AAX_SUCCESS, "the data model starts");
  const int32_t frames = 64;
  std::vector<std::vector<float>> buffers(8, std::vector<float>(64, 0.0f));
  for (float& v : buffers[2]) v = 0.5f; // the key
  float* in[] = {buffers[0].data(), buffers[1].data(), buffers[2].data()};
  float* out[] = {buffers[3].data(), buffers[4].data(), buffers[5].data(), buffers[6].data(), buffers[7].data()};
  Node notesIn, notesOut;
  sonore::aax::PrivateData data{};
  e.ResetFieldData(sonore::aax::kFieldData, &data, sizeof(data));
  int32_t length = frames, keyAt = 2;
  sonore::aax::RenderContext ctx{};
  ctx.inputs = in;
  ctx.outputs = out;
  ctx.numSamples = &length;
  ctx.midiIn = &notesIn;
  ctx.midiOut = &notesOut;
  ctx.sideChain = &keyAt;
  ctx.data = &data;
  sonore::aax::RenderContext* const all[] = {&ctx};
  const auto play = [&] {
    notesOut.packets.clear();
    sonore::aax::renderAudio(all, all + 1);
  };

  std::printf("the key, the extra outputs and the notes\n");
  AAX_CMidiPacket note{};
  note.mTimestamp = 20;
  note.mLength = 3;
  note.mData[0] = 0x90;
  note.mData[1] = 60;
  note.mData[2] = 100;
  notesIn.packets.push_back(note);
  play();
  const SonoreDsp& dsp = e.shared.dsp;
  check(dsp.key == 0.5f && dsp.keyInUse, "the key input arrives, on both channels");
  check(buffers[5][63] == 10.0f && buffers[6][0] == 20.0f && buffers[7][63] == 20.0f, "the extra outputs leave");
  check(notesOut.packets.size() == 1 && notesOut.packets[0].mTimestamp == 21 && notesOut.packets[0].mLength == 3 &&
            notesOut.packets[0].mData[1] == 72,
        "a note in, a note out, at its sample");
  notesIn.packets.clear();
  e.NotificationReceived(AAX_eNotificationEvent_SideChainBeingDisconnected, nullptr, 0);
  play();
  check(dsp.key == 0.0f && !dsp.keyInUse, "a key input taken away is silence, and said to be unused");
  e.NotificationReceived(AAX_eNotificationEvent_SideChainBeingConnected, nullptr, 0);

  std::printf("the timeline\n");
  const auto stands = [&](double beats, double bar, int number) {
    const sonore::TransportInfo& t = dsp.seen;
    const bool ok = std::fabs(t.positionBeats - beats) < 1e-6 && std::fabs(t.barStartBeats - bar) < 1e-6 && t.barNumber == number;
    if (!ok) std::printf("  ---- beat %.4f, bar %d from %.4f; wanted %.4f, %d from %.4f\n", t.positionBeats, (int) t.barNumber, t.barStartBeats, beats, number, bar);
    return ok;
  };
  for (const bool display : {true, false}) {
    g_timeline.displayTicks = display;
    bool ok = true;
    for (int64_t at = 0; at < 24000 * 14; at += 1117) {
      g_timeline.sample = at;
      play();
      const double beats = (double) at / 24000.0, bar = std::floor(beats / 3.0);
      ok = ok && stands(beats, bar * 3.0, (int) bar);
    }
    check(ok, display ? "the bar is right all through it, in display ticks" : "and in fine ones");
  }
  g_timeline.sample = 24000 * 4;
  g_timeline.uncompensated = 480000;
  play();
  check(stands(4.0, 3.0, 1), "the position is the audio's, not the playhead's");
  g_timeline.uncompensated = 0;
  g_timeline.playing = false;
  g_timeline.selection = 24000 * 7;
  play();
  check(!dsp.seen.isPlaying && stands(7.0, 6.0, 2), "stopped, it is where the cursor stands");
  check(dsp.seen.hasSeconds && std::fabs(dsp.seen.positionSeconds - 3.5) < 1e-9, "in seconds too");

  // Last: a host says it once, for every instance.
  std::printf("a host without extra outputs\n");
  g_takesAuxStems = false;
  {
    Scan scan;
    check(scan.result == AAX_SUCCESS && scan.collection.effects.size() == 1, "still loads the plugin");
  }
  std::vector<float> untouched(64, 7.0f); // past the end of what this host gives
  float* two[] = {buffers[3].data(), buffers[4].data(), untouched.data(), untouched.data(), untouched.data()};
  ctx.outputs = two;
  play();
  check(untouched[0] == 7.0f && dsp.numAux == 0, "and nothing is written to outputs it does not have");

  e.Uninitialize();
  std::printf("%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures ? 1 : 0;
}
