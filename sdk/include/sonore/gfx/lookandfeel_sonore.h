// SPDX-License-Identifier: Apache-2.0
//
// The Sonore look: the controls on sonore.dev, and what a control looks like
// when nobody chose. Dark unless told otherwise, and light when told.
//
// ── How it is lit ───────────────────────────────────────────────────────────
//
// Surfaces that barely lift off the ground, and one light from above.
// Everything that can be pressed or dragged -- a knob, a fader's cap, a button,
// a piano key -- is the same object: a face, a thin light along its top edge, a
// line round it and a soft dark under it. Blue is kept for what the control
// SAYS: a value, a level, a held note, the focus. The light scheme is the same
// objects in daylight: what stands out does it with its shadow, not its rim.
#pragma once

#include <algorithm>
#include <cmath>
#include <string>

#include "effects2d.h"
#include "lookandfeel.h"

namespace sonore {
namespace gfx {

/**
 * The look of sonore.dev: lit from above, blue for values, near-black or
 * light. The dark one is what every control wears until it is given another
 * look; for the light one, keep a LookAndFeel_Sonore(LookAndFeel_Sonore::Light)
 * in the editor and hand it to setLookAndFeel. Everything inside inherits it,
 * and it must outlive them, as any LookAndFeel must.
 *
 * To keep the look in another colour, subclass it and override accent() and
 * glow(): the arcs, the meters, the held keys and the toggled buttons follow.
 */
class LookAndFeel_Sonore : public LookAndFeel {
public:
  /** The two it comes in. */
  enum Scheme {
    Dark,  ///< near-black, as on sonore.dev
    Light  ///< white surfaces on a pale ground
  };

  /** Dark unless `scheme` says otherwise. */
  explicit LookAndFeel_Sonore(Scheme scheme = Dark) : scheme_(scheme) {}

  /** Change the scheme. Nothing repaints by itself: repaint the editor after. */
  void setScheme(Scheme scheme) { scheme_ = scheme; }
  /** The scheme in use. */
  Scheme scheme() const { return scheme_; }

  Colour background() const override { return tone(0x050507, 0xF4F4F7); }
  Colour panel() const override { return tone(0x15151A, 0xFFFFFF); }
  Colour outline() const override { return tone(0x2A2A31, 0xD2D2DA); }
  Colour text() const override { return tone(0xFFFFFF, 0x1C1C1F); }
  Colour dimText() const override { return tone(0xA1A1AA, 0x62626B); }
  Colour accent() const override { return tone(0x6E8BFF, 0x4F6BF0); }
  /** White in Light, as a table and a tree are. */
  Colour listBackground() const override { return isLight() ? panel() : LookAndFeel::listBackground(); }

  /** The second colour of light: what a meter's blue turns into on the way
   *  up, and the far end of a progress bar. */
  virtual Colour glow() const { return tone(0x56C2FF, 0x1E9BEB); }
  /** A clip light. */
  virtual Colour clip() const { return tone(0xFF5C6C, 0xE5344A); }

  /** The code editor wears the look too, until it is given colours. */
  bool coloursCodeEditors() const override { return true; }

  void drawFocusRing(Graphics& g, const Rect& area) const override {
    g.setColour(accent().withMultipliedAlpha(0.9f));
    g.drawRoundedRect(area.reduced(0.75f), (std::min)(8.0f, area.h * 0.3f), 1.5f);
  }

  // ── Knobs and faders ─────────────────────────────────────────────────────

  void drawRotarySlider(Graphics& g, const Rect& area, float normalised,
                        const WidgetState& st) override {
    const Rect dial = area.withAspect(1.0f).reduced(1.0f);
    if (dial.isEmpty()) return;
    const Point c = dial.centre();
    const float from = rotaryStart(), to = rotaryEnd();
    const float at = from + (to - from) * clamp01(normalised);
    const float arc = (std::max)(1.5f, dial.w * 0.036f);
    const Rect ring = dial.reduced(arc * 0.5f);
    const float fade = st.enabled ? 1.0f : 0.4f;

    // What is left of the travel, barely there: enough to see where the knob
    // stops, not enough to be read as a value.
    Path rest;
    rest.addArc(ring, from, to);
    g.setColour(line(0.09f * fade));
    g.strokePath(rest, StrokeStyle{arc, LineJoin::Round, LineCap::Round});
    if (normalised > 0.0f) {
      Path value;
      value.addArc(ring, from, at);
      g.setColour(live(st).withMultipliedAlpha(fade));
      g.strokePath(value, StrokeStyle{arc, LineJoin::Round, LineCap::Round});
    }

    const float r = dial.w * 0.5f * 0.79f;
    const Rect body(c.x - r, c.y - r, r * 2.0f, r * 2.0f);
    const float lift = (std::max)(1.0f, r * 0.05f);
    g.setColour(shade().withMultipliedAlpha(st.enabled ? 1.0f : 0.3f));
    g.fillEllipse(Rect(body.x - lift, body.y, body.w + lift * 2.0f, body.h + lift * 2.0f));
    g.setColour(seam().withMultipliedAlpha(fade));
    g.fillEllipse(body.reduced(-1.0f));
    g.setGradient(ColourGradient::radial(face(tone(0x26262C, 0xFFFFFF), st), Point(c.x, body.y + body.h * 0.35f),
                                         body.h * 0.62f, face(tone(0x111115, 0xE9E9EE), st)));
    g.fillEllipse(body);
    g.setGradient(ColourGradient::vertical(rim(0.24f * fade), body.y, rim(0.05f * fade), body.bottom()));
    g.drawEllipse(body.reduced(0.5f), 1.0f);

    Path pointer;
    pointer.moveTo(c.x + std::sin(at) * r * 0.26f, c.y - std::cos(at) * r * 0.26f);
    pointer.lineTo(c.x + std::sin(at) * r * 0.74f, c.y - std::cos(at) * r * 0.74f);
    g.setColour(st.enabled ? text() : dimText().withMultipliedAlpha(0.6f));
    g.strokePath(pointer, StrokeStyle{(std::max)(1.5f, r * 0.087f), LineJoin::Round, LineCap::Round});
  }

  void drawLinearSlider(Graphics& g, const Rect& area, float normalised, bool vertical,
                        const WidgetState& st) override {
    const float across = vertical ? area.w : area.h;
    const float width = (std::min)(10.0f, across * 0.42f);
    // 14 is the thumb length Slider's mouse arithmetic shortens the travel by.
    const float travel = (vertical ? area.h : area.w) - 14.0f;
    if (travel <= 0.0f || width <= 0.0f) return;
    const Point c = area.centre();
    drawSlot(g, vertical ? Rect(c.x - width * 0.5f, area.y + 1.0f, width, area.h - 2.0f)
                         : Rect(area.x + 1.0f, c.y - width * 0.5f, area.w - 2.0f, width), st.enabled);
    const float v = clamp01(normalised);
    drawCap(g, vertical ? Point(c.x, area.bottom() - 7.0f - travel * v)
                        : Point(area.x + 7.0f + travel * v, c.y),
            vertical, across, st);
  }

  void drawLinearBar(Graphics& g, const Rect& area, float normalised, bool vertical,
                     const WidgetState& st) override {
    const float v = clamp01(normalised);
    const float radius = (std::min)(6.0f, (std::min)(area.w, area.h) * 0.5f);
    drawWell(g, area, radius, false, st.enabled);
    const Rect inner = area.reduced(2.0f);
    const Rect fill = vertical ? Rect(inner.x, inner.bottom() - inner.h * v, inner.w, inner.h * v)
                               : Rect(inner.x, inner.y, inner.w * v, inner.h);
    if (fill.isEmpty()) return;
    fillLit(g, fill, (std::max)(1.0f, radius - 2.0f), live(st).withMultipliedAlpha(st.enabled ? 1.0f : 0.35f));
  }

  void drawRangeSlider(Graphics& g, const Rect& area, float low, float high,
                       const WidgetState& st) override {
    const float width = (std::min)(10.0f, area.h * 0.42f);
    const float start = area.x + 6.0f, travel = area.w - 12.0f;
    if (travel <= 0.0f || width <= 0.0f) return;
    const float y = area.centre().y;
    drawSlot(g, Rect(area.x + 1.0f, y - width * 0.5f, area.w - 2.0f, width), st.enabled);
    const float x0 = start + clamp01(low) * travel, x1 = start + clamp01(high) * travel;
    const float half = (std::max)(0.5f, width * 0.5f - 3.0f);
    if (x1 > x0) {
      g.setColour(live(st).withMultipliedAlpha(st.enabled ? 1.0f : 0.35f));
      g.fillRoundedRect(Rect(x0, y - half, x1 - x0, half * 2.0f), half);
    }
    for (float x : {x0, x1}) drawCap(g, Point(x, y), false, area.h, st);
  }

  // ── Meters ───────────────────────────────────────────────────────────────

  /** Segments, three pixels on and one off, blue at the bottom and white at
   *  the top (deep blue in the light scheme). The colours belong to the SCALE
   *  and not to the bar's length, so the top one always means the same level. */
  void drawLevelMeter(Graphics& g, const Rect& area, float level, float held, bool clipped,
                      bool vertical, const WidgetState& st) override {
    const float length = vertical ? area.h : area.w;
    const int count = (int) ((length + 1.0f) / 4.0f);
    if (count <= 0 || area.isEmpty()) return;
    const int lit = (int) std::lround(clamp01(level) * (float) count);
    const int mark = (int) std::lround(clamp01(held) * (float) count) - 1;
    Path on, off;
    for (int i = 0; i < count; ++i) {
      const float at = (float) i * 4.0f;
      const Rect seg = vertical ? Rect(area.x, area.bottom() - at - 3.0f, area.w, 3.0f)
                                : Rect(area.x + at, area.y, 3.0f, area.h);
      if (clipped && i == count - 1) {
        g.setColour(clip());
        g.fillRect(seg);
      } else {
        (i < lit || i == mark ? on : off).addRect(seg);
      }
    }
    g.setColour(line(0.07f));
    g.fillPath(off);
    const float fade = st.enabled ? 1.0f : 0.4f;
    const Point a = vertical ? Point(0.0f, area.bottom()) : Point(area.x, 0.0f);
    const Point b = vertical ? Point(0.0f, area.y) : Point(area.right(), 0.0f);
    ColourGradient light(accent().withMultipliedAlpha(fade), a,
                         tone(0xEEF1FF, 0x16246B).withMultipliedAlpha(fade), b);
    light.addStop(0.72f, glow().withMultipliedAlpha(fade));
    g.setGradient(light);
    g.fillPath(on);
  }

  void drawProgressBar(Graphics& g, const Rect& area, double progress, const std::string& label,
                       const Font& font) override {
    const float radius = area.h * 0.5f;
    drawWell(g, area, radius, false);
    const Rect inner = area.reduced(2.0f);
    if (inner.isEmpty()) return;
    const bool known = progress >= 0.0;
    const float v = known ? clamp01((float) progress) : 0.5f;
    const Rect done = known ? Rect(inner.x, inner.y, inner.w * v, inner.h) : inner.reduced(inner.w * 0.25f, 0.0f);
    // The far end a shade deeper on a light ground, where the label over it is
    // white.
    const Colour end = isLight() ? glow().darkened(0.12f) : glow();
    if (done.w > 0.0f) {
      const float fade = known ? 1.0f : 0.5f;
      g.setGradient(ColourGradient::horizontal(accent().withMultipliedAlpha(fade), inner.x,
                                               end.withMultipliedAlpha(fade), inner.right()));
      // Round at both ends, and no longer than the progress made: under one
      // round end's width, what shows is that much of it.
      Graphics::ScopedState scope(g);
      if (done.w < done.h) g.clipTo(done);
      g.fillRoundedRect(Rect(done.x, done.y, (std::max)(done.w, done.h), done.h), done.h * 0.5f);
    }
    if (label.empty()) return;
    // Written twice, each where it reads: in the text colour over the well, and
    // in the ground's over the blue.
    g.setColour(text());
    font.drawIn(g, label, area, Justify::Centred);
    if (!known || done.w <= 0.0f) return;
    Graphics::ScopedState scope(g);
    g.clipTo(done);
    g.setGradient(ColourGradient::horizontal(accent(), inner.x, end, inner.right()));
    g.fillRoundedRect(Rect(done.x, done.y, (std::max)(done.w, done.h), done.h), done.h * 0.5f);
    g.setColour(isLight() ? Colour(255, 255, 255) : background());
    font.drawIn(g, label, area, Justify::Centred);
  }

  // ── Keyboards ────────────────────────────────────────────────────────────

  /** A held key's light falls on its neighbours, so held keys come last. */
  bool drawsHeldMidiKeysLast() const override { return true; }

  void drawMidiKeyboardKey(Graphics& g, const Rect& key, int note, bool isBlack, bool held,
                           bool hovered) override {
    if (key.isEmpty()) return;
    const float gap = isBlack ? 0.5f : (std::min)(1.5f, key.w * 0.07f);
    Rect r(key.x + gap, key.y, key.w - gap * 2.0f, key.h - 2.0f);
    if (r.isEmpty()) return;
    // Struck: a hair lower, which is what the eye takes for movement.
    if (held) r = r.translated(0.0f, 1.0f);
    const float radius = (std::min)(5.0f, r.w * 0.24f);
    const float side = r.h - radius - 1.0f; // straight down to here, and round below
    if (side <= 0.0f) return;

    if (held) {
      Graphics::ScopedState scope(g);
      // The light falls on the keys beside it. Below the white ones there is no
      // more keyboard, and it ended there in a hard blue strip.
      const float reach = glowRadius(r.w) * 3.0f;
      if (!isBlack) g.clipTo(Rect(r.x - reach, r.y - reach, r.w + reach * 2.0f, key.bottom() - 2.0f - r.y + reach));
      DropShadow(accent().withAlpha(isLight() ? 130 : 190), glowRadius(r.w), Point(0.0f, 0.0f))
          .drawForPath(g, keyShape(r, radius));
    }

    // In rectangles, with a curve only where there is one: a keyboard is a
    // hundred keys, redrawn at every note.
    g.setColour(seam());
    g.fillRect(Rect(r.x - 1.0f, r.y, 1.0f, side));
    g.fillRect(Rect(r.right(), r.y, 1.0f, side));
    g.fillPath(keyShape(Rect(r.x - 1.0f, r.y + side, r.w + 2.0f, radius + 2.0f), radius + 1.0f));

    const WidgetState st{hovered && !held, false, false, true};
    Colour top = face(isBlack ? tone(0x0C0C10, 0x3A3A42) : tone(0x1D1D23, 0xFFFFFF), st);
    Colour foot = face(isBlack ? tone(0x050507, 0x17171B) : tone(0x141418, 0xF1F1F5), st);
    if (held) {
      const Colour lit = isLight() ? accent() : accent().brightened(0.09f);
      top = top.interpolatedTo(lit, isBlack ? 0.95f : isLight() ? 0.85f : 0.72f);
      foot = foot.interpolatedTo(accent(), isBlack ? (isLight() ? 0.8f : 0.45f) : isLight() ? 0.35f : 0.18f);
    }
    g.setGradient(ColourGradient::vertical(top, r.y, foot, r.bottom()));
    g.fillRect(Rect(r.x, r.y, r.w, side));
    // Up by one, over the rectangle and in its colours: no line where they meet.
    g.fillPath(keyShape(Rect(r.x, r.y + side - 1.0f, r.w, radius + 2.0f), radius));

    const Colour above = white(held ? 0.45f : 0.17f), below = white(held ? 0.16f : 0.07f);
    g.setColour(above);
    g.fillRect(Rect(r.x, r.y, r.w, 1.0f));
    g.setGradient(ColourGradient::vertical(above, r.y, below, r.bottom()));
    g.fillRect(Rect(r.x, r.y + 1.0f, 1.0f, side - 1.0f));
    g.fillRect(Rect(r.right() - 1.0f, r.y + 1.0f, 1.0f, side - 1.0f));
    Path edge;
    const float l = r.x + 0.5f, e = r.right() - 0.5f, u = r.bottom() - 0.5f, from = r.y + side;
    edge.moveTo(l, from);
    edge.lineTo(l, u - radius + 0.5f);
    edge.quadTo(l, u, l + radius - 0.5f, u);
    edge.lineTo(e - radius + 0.5f, u);
    edge.quadTo(e, u, e, u - radius + 0.5f);
    edge.lineTo(e, from);
    g.setColour(below);
    g.strokePath(edge, 1.0f);

    // C, so middle C can be found.
    if (!isBlack && note % 12 == 0) {
      const float w = (std::max)(2.0f, r.w * 0.16f);
      g.setColour(held ? white(0.8f) : line(0.28f));
      g.fillEllipse(Rect(r.centre().x - w * 0.5f, r.bottom() - w - 5.0f, w, w));
    }
  }

  // ── Buttons and boxes ────────────────────────────────────────────────────

  void drawButton(Graphics& g, const Rect& area, const std::string& label, const Font& font,
                  const WidgetState& st) override {
    const Rect r = drawPlate(g, area, st, st.toggled);
    if (label.empty() || r.isEmpty()) return;
    g.setColour(ink(st, true));
    font.drawIn(g, label, r, Justify::Centred);
  }

  void drawIconButtonBackground(Graphics& g, const Rect& area, const WidgetState& st,
                                bool toggled) override {
    drawPlate(g, area, st, toggled);
  }

  Colour iconButtonColour(const WidgetState& st, bool toggled) override {
    if (!st.enabled) return dimText().withMultipliedAlpha(0.45f);
    return toggled ? (isLight() ? accent() : accent().brightened(0.14f)) : dimText().interpolatedTo(text(), st.hovered ? 1.0f : 0.5f);
  }

  void drawComboBox(Graphics& g, const Rect& area, const std::string& label, const Font& font,
                    const WidgetState& st) override {
    const Rect r = drawPlate(g, area, st, false);
    if (r.isEmpty()) return;
    const Rect words(r.x + 9.0f, r.y, r.w - 34.0f, r.h);
    g.setColour(ink(st, true));
    font.drawIn(g, font.fitted(label, words.w), words, Justify::Left);
    const float cx = r.right() - 14.0f, cy = r.centre().y;
    Path chevron;
    chevron.moveTo(cx - 3.5f, cy - 1.75f);
    chevron.lineTo(cx, cy + 1.75f);
    chevron.lineTo(cx + 3.5f, cy - 1.75f);
    g.setColour(dimText().withMultipliedAlpha(st.enabled ? 1.0f : 0.45f));
    g.strokePath(chevron, StrokeStyle{1.5f, LineJoin::Round, LineCap::Round});
  }

  void drawTextEditorBackground(Graphics& g, const Rect& area, bool focused, bool enabled) override {
    drawWell(g, area, (std::min)(8.0f, area.h * 0.3f), focused && enabled, enabled);
  }

  // ── Lists, tabs, menus ───────────────────────────────────────────────────

  void drawListRow(Graphics& g, const Rect& row, const std::string& label, const Font& font,
                   bool selected) override {
    if (selected) {
      g.setColour(accent().withMultipliedAlpha(0.22f));
      g.fillRoundedRect(row.reduced(2.0f, 1.0f), 5.0f);
    }
    g.setColour(selected ? text() : dimText().interpolatedTo(text(), 0.4f));
    font.drawIn(g, label, Rect(row.x + 10.0f, row.y, row.w - 20.0f, row.h), Justify::Left);
  }

  void drawTab(Graphics& g, const Rect& area, const std::string& name, const Font& font,
               bool current, bool hovered) override {
    if (current || hovered) {
      g.setColour(line(current ? 0.09f : 0.04f));
      g.fillRoundedRect(area.reduced(2.0f, 3.0f), 6.0f);
    }
    g.setColour(current || hovered ? text() : dimText());
    font.drawIn(g, name, area, Justify::Centred);
  }

  void drawPopupBackground(Graphics& g, const Rect& area) override {
    g.setColour(tone(0x111115, 0xFFFFFF));
    g.fillRoundedRect(area, 8.0f);
    g.setColour(line(0.14f));
    g.drawRoundedRect(area.reduced(0.5f), 7.5f, 1.0f);
  }

  void drawTooltip(Graphics& g, const Rect& area, const std::string& message,
                   const Font& font) override {
    g.setColour(tone(0x1B1B20, 0xFFFFFF));
    g.fillRoundedRect(area, 6.0f);
    g.setColour(line(0.16f));
    g.drawRoundedRect(area.reduced(0.5f), 5.5f, 1.0f);
    g.setColour(text());
    font.drawIn(g, message, area, Justify::Centred);
  }

  void drawScrollBar(Graphics& g, const Rect& track, const Rect& thumb, bool vertical,
                     bool active) override {
    (void) track;
    const Rect t = vertical ? thumb.reduced(thumb.w * 0.25f, 2.0f) : thumb.reduced(2.0f, thumb.h * 0.25f);
    g.setColour(line(active ? 0.34f : 0.18f));
    g.fillRoundedRect(t, (std::min)(t.w, t.h) * 0.5f);
  }

protected:
  /** Whether the light scheme is in use. */
  bool isLight() const { return scheme_ == Light; }
  /** One colour in each scheme, as 0xRRGGBB. */
  Colour tone(uint32_t dark, uint32_t light) const { return Colour::fromRGB(isLight() ? light : dark); }
  /** An edge or a faint fill at `opacity`: light on the dark ground and dark
   *  on the light one, and never a grey, so it sits right on whatever is under
   *  it. */
  Colour line(float opacity) const {
    return isLight() ? Colour(20, 20, 40).withMultipliedAlpha(opacity * 1.2f) : white(opacity);
  }

  /** The accent under the pointer: a step further from the ground when
   *  hovered, and another when held. */
  Colour live(const WidgetState& st) const {
    const float step = !st.enabled ? 0.0f : st.pressed ? 0.10f : st.hovered ? 0.05f : 0.0f;
    return accent().brightened(isLight() ? -step : step);
  }

  /** One pressable surface: the dark under it, the line round it, the face,
   *  the light along its top edge. `lit` gives it the accent's rim. */
  void drawRaised(Graphics& g, const Rect& r, float radius, const WidgetState& st, bool lit,
                  Colour top, Colour bottom) const {
    const float fade = st.enabled ? 1.0f : 0.45f;
    const float drop = st.pressed ? 0.5f : 1.5f;
    g.setColour(shade().withMultipliedAlpha(st.enabled ? 1.0f : 0.3f));
    g.fillRoundedRect(Rect(r.x - 1.5f, r.y - 1.0f + drop, r.w + 3.0f, r.h + 2.5f), radius + 1.5f);
    g.setColour(seam().withMultipliedAlpha(fade));
    g.fillRoundedRect(r.reduced(-1.0f), radius + 1.0f);
    // Held down, the light comes off the top: the face tips away from it.
    const Colour a = face(st.pressed ? bottom : top, st), b = face(st.pressed ? top : bottom, st);
    g.setGradient(ColourGradient::vertical(a, r.y, b, r.bottom()));
    g.fillRoundedRect(r, radius);
    if (lit) {
      g.setColour(accent().withMultipliedAlpha(0.16f * fade));
      g.fillRoundedRect(r, radius);
      g.setColour(accent().withMultipliedAlpha(0.75f * fade));
    } else {
      g.setGradient(ColourGradient::vertical(rim((st.pressed ? 0.10f : 0.20f) * fade), r.y,
                                             rim(0.05f * fade), r.bottom()));
    }
    g.drawRoundedRect(r.reduced(0.5f), (std::max)(0.0f, radius - 0.5f), 1.0f);
  }

private:
  static Colour white(float opacity) { return Colour(255, 255, 255).withMultipliedAlpha(opacity); }
  /** The light along a top edge, at the strength the dark scheme has it. */
  Colour rim(float opacity) const { return white(isLight() ? opacity * 4.0f : opacity); }
  /** The line round a raised thing, and the soft dark under it. */
  Colour seam() const { return isLight() ? Colour(20, 20, 40, 62) : Colour(0, 0, 0); }
  Colour shade() const { return isLight() ? Colour(20, 20, 40, 24) : Colour(0, 0, 0, 102); }

  Colour face(Colour c, const WidgetState& st) const {
    // Disabled, it sinks into the ground: a fader has no words to dim.
    if (!st.enabled) return c.interpolatedTo(background(), 0.6f);
    if (!st.hovered && !st.pressed) return c;
    const float step = st.pressed ? 0.02f : 0.035f;
    return c.brightened(isLight() ? -step : step);
  }

  Colour ink(const WidgetState& st, bool strong) const {
    if (!st.enabled) return dimText().withMultipliedAlpha(0.45f);
    return strong || st.hovered || st.toggled ? text() : dimText();
  }

  /** A button's plate inside `area`, leaving room for what is under it.
   *  Returns the plate. */
  Rect drawPlate(Graphics& g, const Rect& area, const WidgetState& st, bool lit) const {
    const Rect r(area.x + 2.0f, area.y + 1.5f, area.w - 4.0f, area.h - 4.0f);
    if (r.isEmpty()) return {};
    drawRaised(g, r, (std::min)(7.0f, r.h * 0.28f), st, lit, tone(0x1D1D22, 0xFFFFFF), tone(0x121216, 0xF0F0F4));
    return r;
  }

  /** A hollow: a field, a bar's empty part. */
  void drawWell(Graphics& g, const Rect& area, float radius, bool focused, bool enabled = true) const {
    const Colour ground = tone(0x0A0A0D, 0xFFFFFF);
    g.setColour(enabled ? ground : ground.interpolatedTo(background(), 0.6f));
    g.fillRoundedRect(area, radius);
    g.setColour(focused ? accent() : line(enabled ? 0.13f : 0.07f));
    g.drawRoundedRect(area.reduced(0.5f), (std::max)(0.0f, radius - 0.5f), focused ? 1.5f : 1.0f);
  }

  /** What a fader's cap runs in. */
  void drawSlot(Graphics& g, const Rect& r, bool enabled) const {
    const float radius = (std::min)(r.w, r.h) * 0.5f;
    const Colour ground = tone(0x0F0F13, 0xE4E4EA);
    g.setColour(enabled ? ground : ground.interpolatedTo(background(), 0.6f));
    g.fillRoundedRect(r, radius);
    g.setColour(line(enabled ? 0.12f : 0.06f));
    g.drawRoundedRect(r.reduced(0.5f), (std::max)(0.0f, radius - 0.5f), 1.0f);
  }

  /** A fader's cap, wider than its slot and centred on `c`. */
  void drawCap(Graphics& g, Point c, bool vertical, float across, const WidgetState& st) const {
    const float wide = (std::min)(24.0f, across - 3.0f), deep = 12.0f;
    if (wide <= 0.0f) return;
    const Rect cap = vertical ? Rect(c.x - wide * 0.5f, c.y - deep * 0.5f, wide, deep)
                              : Rect(c.x - deep * 0.5f, c.y - wide * 0.5f, deep, wide);
    drawRaised(g, cap, 4.0f, st, false, tone(0x2A2A31, 0xFFFFFF), tone(0x18181D, 0xE9E9EE));
  }

  void fillLit(Graphics& g, const Rect& r, float radius, Colour c) const {
    g.setGradient(ColourGradient::vertical(c.brightened(0.05f), r.y, c.darkened(0.05f), r.bottom()));
    g.fillRoundedRect(r, (std::min)(radius, (std::min)(r.w, r.h) * 0.5f));
  }

  static int glowRadius(float keyWidth) {
    return (std::max)(3, (std::min)(12, (int) std::lround(keyWidth * 0.4f)));
  }

  /** Square at the top, where a key goes under the case, and round below. */
  static Path keyShape(const Rect& r, float radius) {
    Path p;
    p.moveTo(r.x, r.y);
    p.lineTo(r.right(), r.y);
    p.lineTo(r.right(), r.bottom() - radius);
    p.quadTo(r.right(), r.bottom(), r.right() - radius, r.bottom());
    p.lineTo(r.x + radius, r.bottom());
    p.quadTo(r.x, r.bottom(), r.x, r.bottom() - radius);
    p.close();
    return p;
  }

  Scheme scheme_;
};

inline LookAndFeel& LookAndFeel::defaultLookAndFeel() {
  static LookAndFeel_Sonore instance;
  return instance;
}

} // namespace gfx
} // namespace sonore
