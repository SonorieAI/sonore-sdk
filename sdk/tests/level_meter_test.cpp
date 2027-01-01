// SPDX-License-Identifier: Apache-2.0
// Sonore SDK -- a level meter: LevelFeed (audio thread to interface),
// LevelMeter (what the bars do with it) and LookAndFeel_Sonore (the look it was
// drawn for, over every control it restyles).
#include <sonore/gfx/code_editor.h>
#include <sonore/gfx/level_meter.h>
#include <sonore/gfx/lookandfeel_sonore.h>
#include <sonore/gfx/lookandfeel_versions.h>
#include <sonore/gfx/midi_keyboard.h>
#include <sonore/gfx/mpe_keyboard.h>
#include <sonore/gfx/system_font.h>
#include <sonore/level_feed.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <limits>
#include <new>
#include <string>
#include <thread>
#include <vector>

using namespace sonore;
using namespace sonore::gfx;

static std::atomic<bool> g_armed{false};
static std::atomic<long> g_allocations{0};

void* operator new(std::size_t n) {
  if (g_armed.load(std::memory_order_relaxed)) g_allocations.fetch_add(1);
  void* p = std::malloc(n ? n : 1);
  if (!p) throw std::bad_alloc();
  return p;
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %-4s %s\n", ok ? "ok" : "FAIL", what);
}
static bool within(float a, float b, float by) { return std::fabs(a - b) <= by; }

static void testFeed() {
  std::printf("LevelFeed: the highest peak since it was last read\n");
  LevelFeed feed;
  std::vector<float> quiet(64, 0.1f), loud(64, 0.1f), none(64, 0.0f);
  loud[37] = -0.8f;
  const float* a[] = {loud.data(), quiet.data()};
  const float* b[] = {none.data(), nullptr};
  g_allocations = 0;
  g_armed = true;
  feed.push(a, 2, 64);
  feed.push(b, 2, 64);
  g_armed = false;
  check(g_allocations.load() == 0, "push() allocates nothing");
  check(feed.takePeak(0) == 0.8f, "a click in an earlier block is still there, negative or not");
  check(feed.takePeak(1) == 0.1f, "a null channel is skipped and keeps what it had");
  check(feed.takePeak(0) == 0.0f, "reading starts the next measurement");
  check(feed.takePeak(LevelFeed::kMaxChannels) == 0.0f, "a channel out of range reads silence");

  std::vector<double> wide(63, 0.25);
  wide[62] = -0.5;
  const double* d[] = {wide.data()};
  feed.push(d, 1, 63);
  check(feed.takePeak(0) == 0.5f, "64-bit audio, to its last sample");

  std::vector<float> nan(64, std::numeric_limits<float>::quiet_NaN());
  const float* bad[] = {nan.data()};
  feed.push(bad, 1, 64);
  feed.push(a, 1, 64);
  check(feed.takePeak(0) == 0.8f, "a NaN is never kept, and does not hide the peak after it");

  std::vector<const float*> many(40, quiet.data());
  feed.push(many.data(), 40, 64);
  feed.push((const float* const*) nullptr, 2, 64);
  check(feed.takePeak(15) == 0.1f, "more channels than it measures are ignored");

  // Nothing is lost between a writer and a reader that empties it.
  LevelFeed shared;
  std::atomic<bool> done{false};
  float seen = 0.0f;
  std::thread audio([&] {
    for (int i = 1; i <= 20000; ++i) {
      const float s = i == 12345 ? 0.9f : 0.3f;
      const float* ch[] = {&s};
      shared.push(ch, 1, 1);
    }
    done = true;
  });
  while (!done) seen = (std::max)(seen, shared.takePeak(0));
  audio.join();
  seen = (std::max)(seen, shared.takePeak(0));
  check(seen == 0.9f, "one sample among 20000 reaches a reader on another thread");
}

static void testMeter() {
  std::printf("LevelMeter: up at once, down slowly\n");
  LevelFeed feed;
  const auto push = [&](float l, float r) {
    const float* ch[] = {&l, &r};
    feed.push(ch, 2, 1);
  };
  push(1.0f, 1.0f);
  LevelMeter m;
  m.setBounds({0, 0, 20, 120});
  m.setFeed(&feed);
  m.update(0.01);
  check(m.levelDb(0) == LevelMeter::kFloorDb && !m.isClipped(0), "peaks from before the meter was opened are dropped");

  push(0.5f, 0.1f);
  m.update(0.02);
  check(within(m.levelDb(0), -6.0206f, 0.001f) && within(m.levelDb(1), -20.0f, 0.001f), "each bar reads its channel in dBFS at once");
  for (int i = 0; i < 50; ++i) m.update(0.02);
  check(within(m.levelDb(0), -30.02f, 0.02f), "and falls 24 dB in a second");
  check(within(m.peakDb(0), -6.0206f, 0.001f), "its highest level stays marked");
  for (int i = 0; i < 50; ++i) m.update(0.02);
  check(m.peakDb(0) < -15.0f && m.peakDb(0) > -20.0f, "...for a second and a half, and then falls too");

  LevelMeter steady, slow;
  for (int i = 0; i < 60; ++i) { steady.setLevel(0, 0.5f); steady.update(1.0 / 60); }
  for (int i = 0; i < 10; ++i) { slow.setLevel(0, 0.5f); slow.update(1.0 / 10); }
  check(within(steady.levelDb(0), slow.levelDb(0), 0.001f), "a steady level reads the same at 60 and at 10 updates a second");

  push(0.999f, 1.0f);
  m.update(0.02);
  check(!m.isClipped(0) && m.isClipped(1), "the clip light comes on at full scale, and only there");
  for (int i = 0; i < 500; ++i) m.update(0.02);
  check(m.isClipped(1) && m.levelDb(1) == LevelMeter::kFloorDb, "it stays on after the level has gone");
  check(m.accessibleInfo().value == "silent, clipped", "a reader is told both");
  m.mouseDown(MouseEvent());
  check(!m.isClipped(1), "a click puts it out");

  push(std::numeric_limits<float>::infinity(), 0.0f);
  m.update(0.02);
  check(m.levelDb(0) == 80.0f, "an infinite sample pegs the bar");
  for (int i = 0; i < 300; ++i) m.update(0.05);
  check(m.levelDb(0) == LevelMeter::kFloorDb, "...and does not hold it there");

  push(0.5f, 0.0f);
  m.update(30.0);
  check(m.levelDb(0) < -60.0f, "a peak gathered while the editor was hidden half a minute is not news");
  m.update(std::numeric_limits<double>::quiet_NaN());
  m.update(-1.0);
  check(m.levelDb(0) == m.levelDb(0), "a clock that misbehaves leaves the levels finite");

  LevelMeter range(99);
  check(range.numChannels() == 16, "channels are held to what the feed has");
  range.setNumChannels(0);
  check(range.numChannels() == 1, "and never none");
  range.setRange(-20.0f, -20.0f);
  check(range.minDb() == -60.0f && range.maxDb() == 0.0f, "an empty range is refused");

  for (int n : {1, 2, 6, 16}) {
    LevelMeter w(n);
    w.setBounds({0, 0, 51, 100});
    bool inside = true;
    float right = -1.0f;
    for (int c = 0; c < n; ++c) {
      const Rect r = w.boundsForChannel(c);
      inside = inside && r.x > right && r.w > 0.0f && r.right() <= 51.0f && r.w == w.boundsForChannel(0).w;
      right = r.right();
    }
    check(inside, (std::to_string(n) + " bars: one width, apart, inside the meter").c_str());
  }
}

static Bitmap drawn(Widget& w, int width, int height) {
  Bitmap bmp(width, height);
  Graphics g(bmp);
  g.fillAll(Colour(0, 0, 0));
  w.setBounds({0, 0, (float) width, (float) height});
  w.paintTree(g);
  return bmp;
}
static long difference(const Bitmap& a, const Bitmap& b) {
  long n = 0;
  for (int y = 0; y < a.height(); ++y)
    for (int x = 0; x < a.width(); ++x) {
      const auto p = a.pixelAt(x, y), q = b.pixelAt(x, y);
      if (p.r != q.r || p.g != q.g || p.b != q.b) ++n;
    }
  return n;
}

static void testLook() {
  std::printf("LookAndFeel_Sonore: the controls on sonore.dev\n");
  LookAndFeel_Sonore look;
  LevelMeter m(1);
  m.setLookAndFeel(&look);
  m.setPeakHold(0.0f);
  m.setLevel(0, 0.0316228f); // -30 dBFS: half way up
  m.update(0.0);
  const Bitmap half = drawn(m, 10, 120);
  const Colour low = half.pixelAt(5, 118).toStraight(), dark = half.pixelAt(5, 20).toStraight();
  check(low.b > 200 && low.b > low.r, "half way up, the foot of the bar is lit blue");
  check(dark.b < 40, "...and the top is not");
  m.setLevel(0, 0.99f);
  m.update(0.0);
  const Bitmap full = drawn(m, 10, 120);
  const Colour tip = full.pixelAt(5, 2).toStraight();
  check(tip.r > 200 && tip.g > 200 && tip.b > 200, "full, its tip is white");
  const auto p = half.pixelAt(5, 110), q = full.pixelAt(5, 110);
  check(p.r == q.r && p.g == q.g && p.b == q.b, "a level keeps its colour however long the bar is");
  m.setLevel(0, 1.0f);
  m.update(0.0);
  const Colour over = drawn(m, 10, 120).pixelAt(5, 2).toStraight();
  check(over.r > 200 && over.b < 140, "a clip turns the tip red");

  // Held keys light the keys beside them, on both sides.
  for (int kind = 0; kind < 2; ++kind) {
    MidiKeyboard plain;
    MPEKeyboardComponent mpe;
    MidiKeyboard& k = kind ? (MidiKeyboard&) mpe : plain;
    k.setLookAndFeel(&look);
    k.setRange(60, 71);
    const Bitmap rest = drawn(k, 280, 100);
    k.setNoteHeld(65, true); // F, between E and G
    const Bitmap lit = drawn(k, 280, 100);
    const Rect f = k.boundsForNote(65);
    const int y = 85, l = (int) f.x - 5, r = (int) f.right() + 5;
    const int dl = lit.pixelAt(l, y).b - rest.pixelAt(l, y).b, dr = lit.pixelAt(r, y).b - rest.pixelAt(r, y).b;
    check(dl > 8 && dr > 8 && std::abs(dl - dr) <= 4,
          kind ? "MPE keyboard: a held key's light falls evenly on both neighbours"
               : "keyboard: a held key's light falls evenly on both neighbours");
  }

  // Every call the look restyles draws, at a size a plugin uses, at sizes
  // with no room, disabled, and differently from the default look.
  LookAndFeel plain;
  const Font none;
  struct Call { const char* name; std::function<void(LookAndFeel&, Graphics&, const Rect&, const WidgetState&)> draw; };
  const Call calls[] = {
      {"knob", [](LookAndFeel& l, Graphics& g, const Rect& r, const WidgetState& s) { l.drawRotarySlider(g, r, 0.6f, s); }},
      {"fader", [](LookAndFeel& l, Graphics& g, const Rect& r, const WidgetState& s) { l.drawLinearSlider(g, r, 0.6f, true, s); }},
      {"slider", [](LookAndFeel& l, Graphics& g, const Rect& r, const WidgetState& s) { l.drawLinearSlider(g, r, 0.6f, false, s); }},
      {"bar", [](LookAndFeel& l, Graphics& g, const Rect& r, const WidgetState& s) { l.drawLinearBar(g, r, 0.6f, false, s); }},
      {"range slider", [](LookAndFeel& l, Graphics& g, const Rect& r, const WidgetState& s) { l.drawRangeSlider(g, r, 0.2f, 0.6f, s); }},
      {"level meter", [](LookAndFeel& l, Graphics& g, const Rect& r, const WidgetState& s) { l.drawLevelMeter(g, r, 0.6f, 0.8f, true, false, s); }},
      {"progress bar", [&](LookAndFeel& l, Graphics& g, const Rect& r, const WidgetState&) { l.drawProgressBar(g, r, 0.4, "", none); }},
      {"progress of unknown length", [&](LookAndFeel& l, Graphics& g, const Rect& r, const WidgetState&) { l.drawProgressBar(g, r, -1.0, "", none); }},
      {"white key", [](LookAndFeel& l, Graphics& g, const Rect& r, const WidgetState&) { l.drawMidiKeyboardKey(g, r, 60, false, true, false); }},
      {"black key", [](LookAndFeel& l, Graphics& g, const Rect& r, const WidgetState&) { l.drawMidiKeyboardKey(g, r, 61, true, true, false); }},
      {"button", [&](LookAndFeel& l, Graphics& g, const Rect& r, const WidgetState& s) { l.drawButton(g, r, "Go", none, s); }},
      {"icon button", [](LookAndFeel& l, Graphics& g, const Rect& r, const WidgetState& s) { l.drawIconButtonBackground(g, r, s, true); }},
      {"combo box", [&](LookAndFeel& l, Graphics& g, const Rect& r, const WidgetState& s) { l.drawComboBox(g, r, "Saw", none, s); }},
      {"text field", [](LookAndFeel& l, Graphics& g, const Rect& r, const WidgetState& s) { l.drawTextEditorBackground(g, r, true, s.enabled); }},
      {"list row", [&](LookAndFeel& l, Graphics& g, const Rect& r, const WidgetState&) { l.drawListRow(g, r, "Row", none, true); }},
      {"tab", [&](LookAndFeel& l, Graphics& g, const Rect& r, const WidgetState&) { l.drawTab(g, r, "Tab", none, true, false); }},
      {"popup", [](LookAndFeel& l, Graphics& g, const Rect& r, const WidgetState&) { l.drawPopupBackground(g, r); }},
      {"tooltip", [&](LookAndFeel& l, Graphics& g, const Rect& r, const WidgetState&) { l.drawTooltip(g, r, "Tip", none); }},
      {"scroll bar", [](LookAndFeel& l, Graphics& g, const Rect& r, const WidgetState&) { l.drawScrollBar(g, r, r, false, true); }},
      {"focus ring", [](LookAndFeel& l, Graphics& g, const Rect& r, const WidgetState&) { l.drawFocusRing(g, r); }},
  };
  const Colour dusk(20, 20, 24), day(0xF4, 0xF4, 0xF7);
  const auto render = [](LookAndFeel& l, const Call& c, const Rect& r, const WidgetState& s, Colour ground) {
    Bitmap bmp(140, 80);
    Graphics g(bmp);
    g.fillAll(ground);
    c.draw(l, g, r, s);
    return bmp;
  };
  const Call nothing{"nothing", [](LookAndFeel&, Graphics&, const Rect&, const WidgetState&) {}};
  WidgetState off;
  off.enabled = false;
  LookAndFeel_Sonore light(LookAndFeel_Sonore::Light);
  for (const Call& c : calls) {
    const Rect room(20, 20, 100, 40);
    const WidgetState on;
    bool draws = true, kept = true; // kept: nothing far outside, whatever the size
    for (LookAndFeel_Sonore* l : {&look, &light}) {
      const Colour ground = l == &light ? day : dusk;
      const Bitmap empty = render(*l, nothing, room, on, ground);
      const Bitmap mine = render(*l, c, room, on, ground);
      draws = draws && difference(mine, empty) > 50 && difference(mine, render(plain, c, room, on, ground)) > 50 &&
              difference(render(*l, c, room, off, ground), empty) > 50;
      for (const Rect& r : {Rect(60, 40, 0, 0), Rect(60, 40, 1, 1), Rect(60, 40, 3, 20), Rect(50, 40, 30, 2)}) {
        const Bitmap tiny = render(*l, c, r, on, ground);
        for (int y = 0; y < 80 && kept; ++y)
          for (int x = 0; x < 140 && kept; ++x)
            if ((x < 10 || x > 125 || y < 5 || y > 76) && tiny.pixelAt(x, y).b != empty.pixelAt(x, y).b) kept = false;
      }
    }
    check(draws && kept, (std::string("the ") + c.name + " draws, dark and light, enabled or not, and with no room").c_str());
  }

  // Text is readable on every surface it is put on, in both schemes: 4.5 to 1,
  // and the dimmer text too.
  const auto luminance = [](Colour c) {
    const auto lin = [](uint8_t v) { const double x = v / 255.0; return x <= 0.04045 ? x / 12.92 : std::pow((x + 0.055) / 1.055, 2.4); };
    return 0.2126 * lin(c.r) + 0.7152 * lin(c.g) + 0.0722 * lin(c.b);
  };
  const auto contrast = [&](Colour a, Colour b) {
    const double x = luminance(a), y = luminance(b);
    return ((std::max)(x, y) + 0.05) / ((std::min)(x, y) + 0.05);
  };
  for (LookAndFeel_Sonore* l : {&look, &light}) {
    double least = 99.0;
    for (Colour ink : {l->text(), l->dimText()})
      for (Colour under : {l->background(), l->panel()}) least = (std::min)(least, contrast(ink, under));
    char msg[120];
    std::snprintf(msg, sizeof(msg), "%s: text stands out from its ground by %.1f to 1 or more", l == &light ? "light" : "dark", least);
    check(least >= 4.5, msg);
    check(contrast(l->accent(), l->background()) >= 3.0, "...and a value's blue by 3 or more");
  }

  // What a picture of every state showed, and must not come back: a disabled
  // fader that looked like a live one, and a bar at 1 % that looked like 10.
  for (LookAndFeel_Sonore* l : {&look, &light}) {
    const Colour ground = l == &light ? day : dusk;
    const std::string name = l == &light ? "light" : "dark";
    bool tells = true;
    for (int i = 0; i < 9; ++i) { // the controls that take a state, up to the progress bars
      const Call& c = calls[i < 6 ? i : i + 4];
      tells = tells && difference(render(*l, c, Rect(20, 20, 100, 40), WidgetState(), ground),
                                  render(*l, c, Rect(20, 20, 100, 40), off, ground)) > 200;
    }
    check(tells, (name + ": a disabled control does not look like a live one").c_str());

    const auto blue = [&](double progress) { // columns of the bar's middle row in the value's blue
      Bitmap bmp(204, 24);
      Graphics g(bmp);
      g.fillAll(ground);
      l->drawProgressBar(g, Rect(0, 0, 204, 24), progress, "", none);
      int n = 0;
      for (int x = 3; x < 201; ++x) {
        const Colour p = bmp.pixelAt(x, 12).toStraight();
        if (p.b > 150 && p.r < 130) ++n;
      }
      return n;
    };
    check(blue(0.01) <= 3 && std::abs(blue(0.5) - 99) <= 3 && blue(1.0) >= 196,
          (name + ": a progress bar is as long as the progress").c_str());

    const Font words(systemTypeface(), 15.0f);
    if (words.isValid()) { // over the blue a label is the ground's colour or white, and it reads
      const auto inks = [&](const char* label) {
        Bitmap bmp(204, 24);
        Graphics g(bmp);
        l->drawProgressBar(g, Rect(0, 0, 204, 24), 1.0, label, words);
        return bmp;
      };
      const Bitmap bare = inks(""), written = inks("HHHH");
      double most = 0.0;
      for (int y = 4; y < 20; ++y)
        for (int x = 70; x < 134; ++x) most = (std::max)(most, contrast(written.pixelAt(x, y).toStraight(), bare.pixelAt(x, y).toStraight()));
      check(most >= 4.0, (name + ": and the words over it can be read").c_str());
    }
  }

  // A held white key lights the keys beside it, and nothing below the keyboard.
  for (LookAndFeel_Sonore* l : {&look, &light}) {
    const Colour ground = l == &light ? day : dusk;
    Bitmap bmp(120, 100);
    Graphics g(bmp);
    g.fillAll(ground);
    l->drawMidiKeyboardKey(g, Rect(48, 10, 24, 80), 64, false, true, false);
    const Colour bare = PremulColour::from(ground).toStraight();
    const auto off = [&](int x, int y) {
      const Colour p = bmp.pixelAt(x, y).toStraight();
      return std::abs(p.r - bare.r) + std::abs(p.g - bare.g) + std::abs(p.b - bare.b);
    };
    int below = 0;
    for (int y = 88; y < 100; ++y)
      for (int x = 0; x < 120; ++x)
        if (x < 47 || x > 72 || y > 90) below += off(x, y);
    check(below == 0 && off(43, 60) > 10 && off(77, 60) > 10,
          l == &light ? "light: a held key's glow stays on the keyboard" : "dark: a held key's glow stays on the keyboard");
  }

  // Nobody chose: this is what they get.
  Slider chosen, left;
  chosen.setLookAndFeel(&look);
  check(difference(drawn(chosen, 80, 80), drawn(left, 80, 80)) == 0, "it is the default look, dark");
  check(LookAndFeel::defaultLookAndFeel().background() == palette::ground(), "over the ground a bare window has");
  light.setScheme(LookAndFeel_Sonore::Dark);
  chosen.setLookAndFeel(&light);
  check(difference(drawn(chosen, 80, 80), drawn(left, 80, 80)) == 0, "a scheme can be changed in place");
  light.setScheme(LookAndFeel_Sonore::Light);

  // The code editor wears the look until it is given colours of its own.
  CodeDocument doc;
  CPlusPlusCodeTokeniser cpp;
  CodeEditorComponent code(doc, &cpp);
  code.loadContent("int x;\n");
  const auto page = [&] { return drawn(code, 200, 100).pixelAt(150, 80).toStraight().b; };
  check(page() < 40, "a code editor is a dark page in the default look");
  code.setLookAndFeel(&light);
  check(page() > 240, "a light one in the light scheme");
  code.setLookAndFeel(&plain);
  check(page() == 255, "and the white one it was in any other look");
  code.setLookAndFeel(nullptr);
  code.setColours(CodeEditorComponent::Colours());
  check(page() == 255, "colours it was given are kept");

  // The meter is drawn by every look, not by this one alone.
  LookAndFeel_V4 v4;
  for (LookAndFeel* l : {&plain, (LookAndFeel*) &v4}) {
    LevelMeter d(2, false);
    d.setLookAndFeel(l);
    const Bitmap silent = drawn(d, 120, 16);
    d.setLevel(0, 0.5f);
    d.update(0.0);
    check(difference(silent, drawn(d, 120, 16)) > 200, l == &v4 ? "a level shows in LookAndFeel_V4" : "a level shows in the default look");
  }
}

int main() {
  testFeed();
  testMeter();
  testLook();
  std::printf("\n%d checks, %d failed\n", g_checks, g_failures);
  if (g_failures) std::printf("LEVEL METER TESTS FAILED\n");
  return g_failures ? 1 : 0;
}
