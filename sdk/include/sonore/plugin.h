// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: what a plugin declares about itself. The generated project fills
// this in once (identity + parameter table) and every format wrapper reads it:
// CLAP today, VST3/AU/standalone off the same descriptor.
//
// The parameter table is the CONTRACT that Sonorie already freezes at generation
// time: index order IS p[] order in the DSP, and the labels are what the UI
// binds to. Keeping it as plain data (no virtuals, no allocation) means a
// wrapper can read it before any instance exists, which is exactly what a host
// does when it scans.
#pragma once
#include <cmath> // the skew curve is a power law
#include <cstdint>
#include <cstdio>
#include <cstdlib> // std::strtod: MSVC leaks it via other headers, gcc does not
#include <cctype>
#include <string>
#include <cstring>
#include "audio.h"
#include "number_text.h"

namespace sonore {

/**
 * Which kind of editor a plugin opens.
 *
 * Auto is what almost everything should use, and it means: a plugin that
 * supplies `uihtml` has ASKED for a web interface and gets one; a plugin that
 * supplies none gets the native editor.
 *
 * That rule makes native the default without taking anything away. Before it,
 * a plugin with no interface of its own got a generated HTML page inside a
 * browser process -- 100 to 300 MB of it, and nothing at all on a machine
 * whose webview runtime is missing. Now it gets controls drawn by the SDK, in
 * about two megabytes, on every machine.
 *
 * The explicit values are for the two plugins in a hundred that want the other
 * one: a bespoke web face forced to native for a session with thirty
 * instances, or a plugin with no HTML that still wants a webview because it is
 * about to load some.
 */
enum class EditorKind {
  Auto,   ///< the web editor when the plugin supplies `uihtml`, the native one otherwise
  Native, ///< the SDK's native editor, even when a page is supplied
  Web     ///< a webview: the supplied page, or one generated from the parameter table
};

/** What a plugin ACTUALLY opened, which is not always what it asked for. */
enum class EditorBackend {
  Native, ///< the SDK's native editor
  Web,    ///< an OS webview showing the plugin's page
  None    ///< no editor: this build has neither backend
};

/** chooseEditorBackend's answer: the editor that will open, None when neither
 *  is in this build, and the reason whenever that is not what was asked for.
 *  `reason` points at a string literal or at the caller's own reason string,
 *  so it lives as long as that does; nothing here owns memory. */
struct EditorChoice {
  /** The editor that will open; None when the build has neither backend. */
  EditorBackend backend = EditorBackend::None;
  /** Empty when the plugin got what it asked for. Otherwise why not -- and
   *  never a generic "unavailable", because a user reporting "my plugin has
   *  the wrong interface" deserves an answer in the first reply. */
  const char* reason = "";
};

/**
 * Decide which editor to open, and say so out loud when it is not the one
 * that was wanted.
 *
 * A pure function of four facts, deliberately: every branch here is a
 * degradation path, degradation paths are the ones nobody exercises by hand,
 * and this way all of them can be checked without a window, a webview runtime
 * or an operating system.
 *
 * `webAvailable` is whether this BUILD has a webview backend compiled in. A
 * runtime failure -- WebView2 not installed, WebKitGTK missing -- cannot be
 * known until create() is called, and is handled where that happens.
 */
inline EditorChoice chooseEditorBackend(EditorKind wanted, bool hasWebPage, bool nativeAvailable,
                                        bool webAvailable, const char* nativeUnavailableReason) {
  // Auto: a plugin that supplied a page asked for a web interface. A plugin
  // that supplied none never asked for a browser process, and used to get one
  // anyway.
  EditorBackend prefer = wanted == EditorKind::Web    ? EditorBackend::Web
                         : wanted == EditorKind::Native ? EditorBackend::Native
                         : hasWebPage                 ? EditorBackend::Web
                                                      : EditorBackend::Native;

  EditorChoice out;
  if (prefer == EditorBackend::Native) {
    if (nativeAvailable) {
      out.backend = EditorBackend::Native;
    } else if (webAvailable) {
      out.backend = EditorBackend::Web;
      out.reason = nativeUnavailableReason && *nativeUnavailableReason
                       ? nativeUnavailableReason
                       : "no native window backend for this platform";
    } else {
      out.reason = "neither a native window nor a webview backend in this build";
    }
    return out;
  }

  if (webAvailable) {
    out.backend = EditorBackend::Web;
  } else if (nativeAvailable) {
    out.backend = EditorBackend::Native;
    out.reason = "no webview backend in this build";
  } else {
    out.reason = "neither a webview nor a native window backend in this build";
  }
  return out;
}

/** One automatable control. Ranges are plain values (not normalised): the host
 *  sees the same numbers the user sees, which is what CLAP wants and what makes
 *  automation survive a range change. */
struct ParamInfo {
  const char* id = "";        ///< stable machine id, never shown; unique in the table and never empty
  const char* label = "";     ///< display name, e.g. "Drive"; never empty
  const char* unit = "";      ///< e.g. "dB", "Hz", "%" -- may be empty; "Hz" prints as kHz from 1000 up
  float minValue = 0.0f;      ///< lowest plain value, finite and below maxValue
  float maxValue = 1.0f;      ///< highest plain value, finite
  float defaultValue = 0.0f;  ///< plain value at load and reset, inside the range and on a step if stepped
  /** >0 marks a stepped/enum control with this many discrete positions
   *  (a 4-way ratio switch is stepCount 4); 0 = continuous. */
  int stepCount = 0;
  /** Optional display group, e.g. "Filter" or "Envelope". Null or empty keeps
   *  the parameter at the top level, exactly as before. With forty controls a
   *  host's generic UI is unreadable without these; every format has a place
   *  to put them (CLAP module path, VST3 unit, AU clump, LV2 port group). */
  const char* group = nullptr;
  /**
   * What each step of a stepped control is CALLED.
   *
   * A stepped parameter without these renders as its index: a filter-type
   * switch shows "0", "1", "2" in the host's generic editor, in its automation
   * lane, and in every readout a user has when the plugin's own face is
   * closed. Which is not a display detail -- automation is the place people
   * work on a parameter they cannot see, and "2" tells them nothing about
   * whether the filter is a highpass.
   *
   * In order, index 0 first. Null means fall back to the number, which is
   * right for a control whose steps genuinely are numbers -- a 4-pole switch
   * is 2, 4, 6, 8 and naming those would be worse.
   *
   * `numValueNames` is not redundant with stepCount and cannot be inferred:
   * this is a bare pointer and there is no length in it. Bounds-checking
   * against stepCount instead LOOKS right and reads past the end of any table
   * with fewer entries than the control has steps -- which is a mistake
   * somebody will make, and did, in the first version of this.
   */
  const char* const* valueNames = nullptr;
  /** How many entries `valueNames` holds. With a table it must equal
   *  stepCount (descriptorProblem() reports any other count); 0 without. */
  int numValueNames = 0;

  /**
   * Whether a host may RECORD and replay this control.
   *
   * True for almost everything, and a plugin that says false about the wrong
   * knob has taken away the reason people buy plugins. It is the right answer
   * for a handful: an oversampling switch that reallocates buffers, a
   * quality mode that changes latency, anything whose change is a
   * reconfiguration rather than a movement. Automating one of those is not a
   * sweep -- it is a rebuild, thirty times a second.
   *
   * A host told nothing assumes yes, which is why this defaults to true.
   */
  bool automatable = true;

  /**
   * Whether the host should show it at all.
   *
   * For a value that must live in the parameter list because a host has to
   * save and restore it, but that means nothing to a user reading a generic
   * panel -- an internal mode, a compatibility switch. Not a way to hide a
   * control from an interface: it is still automatable, still saved, still
   * everything else.
   */
  bool hidden = false;

  /**
   * Whether the plugin OWNS the value and the host may only read it.
   *
   * A gain-reduction readout on a compressor, a detected pitch, a load
   * meter: things a host can usefully display next to the plugin and can no
   * more set than it could set the output signal. A read-only parameter is
   * never automatable regardless of the flag above, because there is nothing
   * to record.
   *
   * The DSP says what it is, by declaring
   *
   *     float readout(int index) const;
   *
   * which is asked for every read-only parameter after each block, on the
   * audio thread, in the parameter's own units. Hosts and the plugin's own
   * editor then show it as it moves, nothing a host, a page or a preset sends
   * can change it, and a session or a preset does not keep it: it is a
   * reading, not a setting, and process() is always handed its default. In LV2
   * it is an OUTPUT control port, that format's word for the same thing.
   *
   * Without readout() the flag is only the label: the parameter stays at
   * whatever it was last given, and LV2, which has no such label, shows an
   * ordinary control.
   */
  bool readOnly = false;

  /**
   * How the range is spread across a knob's travel.
   *
   * 1.0 is linear, and linear is wrong for most of the controls a plugin
   * actually has. A cutoff from 20 Hz to 20 kHz puts 1 kHz at five per cent
   * of the sweep: everything musical is crushed into the bottom of the knob
   * and the top half is all hiss. The same is true of an attack from 0.1 ms
   * to 2 s, and of any delay time worth the name.
   *
   * Below 1.0 stretches the LOW end of the range across more of the travel,
   * which is what a frequency or a time control wants. Above 1.0 does the
   * opposite. The value is an exponent, so nothing here is guesswork -- but
   * an exponent is a bad thing to ask somebody to choose, which is what
   * skewForCentre() is for: say where the middle of the knob should land and
   * the exponent follows.
   *
   * Applies wherever a format has a normalised 0..1 value -- VST3's whole
   * parameter API, our own UI -- and is a display HINT in LV2 and AU. CLAP
   * has no notion of it: its parameters are plain values with a min and a
   * max, and a CLAP host draws a linear slider whatever we say. That is the
   * format, and a plugin's own interface is where it matters most anyway.
   */
  float skew = 1.0f;
  /**
   * Whether a host may MODULATE it: move it by an offset that is never
   * written into the value, as an LFO or an envelope in the host does.
   *
   * Automation sets the value, and the value is what a session saves and a
   * knob shows. Modulation leaves both alone and offsets what the DSP is
   * handed, so a host's LFO on the cutoff wobbles the sound without dragging
   * the knob and without being saved in its place. CLAP is the format that
   * says so (CLAP_PARAM_IS_MODULATABLE); the wrapper adds the offset, clamped
   * to the range, before every block, so a DSP needs nothing to support it
   * (a parameter also modulatablePerNote takes it through its voices
   * instead; see there). Other formats have no such event and ignore the flag.
   *
   * Off by default: a control whose change is a reconfiguration (an
   * oversampling switch, a voice count) moved by an LFO is a rebuild a block.
   */
  bool modulatable = false;
  /**
   * Whether a host may modulate it for ONE note at a time (CLAP's polyphonic
   * modulation): each voice's own envelope on its own cutoff. Implies
   * modulatable. Every modulation of such a parameter -- a note's own and
   * the plugin-wide one alike -- reaches a DSP as ctx.paramMods, and through
   * renderVoices() a voice's `setParamMod(int param, float amount)`, which
   * adds the amount, in the parameter's own units, to the value for that
   * voice alone; the value process() is handed carries no modulation. That
   * is what lets a note's own amount replace the plugin-wide one, as CLAP
   * has it, rather than be added to it. A DSP that does not read them should
   * not claim this.
   */
  bool modulatablePerNote = false;
};

/**
 * The exponent that puts `centre` at the middle of the knob.
 *
 * The way a plugin actually wants to specify this: "1 kHz should be halfway"
 * rather than "the exponent is 0.3". Derived from the definition -- at
 * halfway the normalised position is 0.5, so skew = log(0.5) / log(fraction),
 * where fraction is where the centre sits linearly.
 *
 * Returns 1.0 (linear) for a centre that is not strictly inside the range,
 * because a centre AT an end has no exponent that puts it in the middle and
 * the honest answer is to change nothing.
 */
inline float skewForCentre(float minValue, float maxValue, float centre) {
  const float span = maxValue - minValue;
  if (!(span > 0.0f)) return 1.0f;
  const float fraction = (centre - minValue) / span;
  if (!(fraction > 0.0f) || !(fraction < 1.0f)) return 1.0f;
  return (float) (std::log(0.5) / std::log((double) fraction));
}

/** Plain value -> 0..1, honouring the skew. The one place this curve is
 *  written: a plugin's own knob and the host's automation lane have to agree
 *  about where a value sits, and two implementations of a power law do not. */
inline double toNormalisedValue(const ParamInfo& p, double plain) {
  const double span = (double) p.maxValue - (double) p.minValue;
  if (span <= 0.0) return 0.0;
  // A NaN passes both clamps below, and went to the host as one. Where the
  // default is instead, which is what toPlainValue and clampToRange make of it.
  if (!(plain == plain)) plain = (double) p.defaultValue;
  double n = (plain - (double) p.minValue) / span;
  if (n < 0.0) n = 0.0;
  if (n > 1.0) n = 1.0;
  // A stepped control is stepped EVENLY: a host offers its positions at
  // k / (positions - 1), and a curve applied before the snap bunched them
  // until one could not be reached at all.
  if (p.stepCount > 0 || p.skew == 1.0f || !(p.skew > 0.0f)) return n;
  return std::pow(n, (double) p.skew);
}

/** 0..1 -> plain value. The exact inverse of the above; a stepped control is
 *  snapped by the caller, not here, because snapping is about what a value
 *  MEANS and this is about where it sits. */
inline double toPlainValue(const ParamInfo& p, double normalised) {
  // Same hole as clampToRange: a NaN normalised value survives both clamps
  // and a VST3 host handing one over would reach the DSP with it.
  if (!(normalised == normalised)) return (double) p.defaultValue;
  double n = normalised < 0.0 ? 0.0 : (normalised > 1.0 ? 1.0 : normalised);
  if (p.stepCount <= 0 && p.skew != 1.0f && p.skew > 0.0f) n = std::pow(n, 1.0 / (double) p.skew);
  return (double) p.minValue + n * ((double) p.maxValue - (double) p.minValue);
}

/** The name of one step, or null if this parameter does not name its steps.
 *  Bounds-checked, because a table shorter than stepCount is a mistake that
 *  would otherwise read past the end of somebody's static array. */
inline const char* paramValueName(const ParamInfo& p, int index) {
  if (!p.valueNames || p.stepCount <= 0) return nullptr;
  // BOTH bounds. stepCount says how many positions the control has;
  // numValueNames says how many of them were given names, and a table with
  // fewer entries than the control has steps is a mistake that must read as
  // "no name" rather than as whatever follows the array.
  if (index < 0 || index >= p.stepCount || index >= p.numValueNames) return nullptr;
  return p.valueNames[index];
}

/**
 * Where a stepped control's positions sit, and the ONE place that decides.
 *
 * Step i of a control with stepCount positions is
 *
 *     minValue + i * (maxValue - minValue) / (stepCount - 1)
 *
 * so the positions are spread evenly from the minimum to the maximum, and
 * for the common table -- minimum 0, maximum stepCount - 1 -- the value IS
 * the index. That common case is how this rule came to be written five
 * times before it was written once: the value formatter, the LV2 scale
 * points and the VST3 snap all assumed value == index, the native editor's
 * list spread the steps across the range, and the web bridge rounded the
 * value and never saw a name. A control declared 2..8 in four steps ("2, 4,
 * 6, 8 poles") was formatted, listed and snapped three different ways while
 * its own test passed, because it had no names to disagree about. Every
 * caller goes through these now, so there is nothing left to disagree.
 */
inline float stepSize(const ParamInfo& p) {
  if (p.stepCount < 2) return 0.0f;
  return (p.maxValue - p.minValue) / (float) (p.stepCount - 1);
}

/** The value at step `index`, clamped into the control's positions. The top
 *  step is the maximum EXACTLY rather than min + (n-1)*size, so float
 *  rounding can never leave the last position a hair under the range. */
inline float stepValueOf(const ParamInfo& p, int index) {
  if (p.stepCount <= 0 || index <= 0) return p.minValue;
  if (index >= p.stepCount - 1) return p.maxValue;
  return p.minValue + (float) index * stepSize(p);
}

/** The nearest step to a plain value, 0..stepCount-1. */
inline int stepIndexOf(const ParamInfo& p, float plain) {
  if (p.stepCount < 2) return 0;
  const float size = stepSize(p);
  if (!(size > 0.0f)) return 0;
  int index = (int) std::floor((plain - p.minValue) / size + 0.5f);
  if (index < 0) index = 0;
  if (index > p.stepCount - 1) index = p.stepCount - 1;
  return index;
}

/** A plain value moved onto its nearest step; a continuous control passes
 *  through untouched. */
inline float snapToStep(const ParamInfo& p, float plain) {
  return p.stepCount > 0 ? stepValueOf(p, stepIndexOf(p, plain)) : plain;
}

/** Whether every step lands on a whole number -- what LV2's integer property
 *  promises a host, so it is only claimed when true. A control stepping 0,
 *  0.5, 1 is stepped and not integer. */
inline bool stepsAreIntegers(const ParamInfo& p) {
  if (p.stepCount <= 0) return false;
  if (std::floor(p.minValue) != p.minValue) return false;
  if (p.stepCount == 1) return true;
  const float size = stepSize(p);
  return size >= 1.0f && std::floor(size) == size;
}

/** Whether the steps are the CONSECUTIVE integers min..max -- the stronger
 *  promise CLAP's stepped flag makes (a host steps such a control by one), so
 *  a control stepping 2, 4, 6, 8 is integer but not consecutive and is left
 *  continuous there; the parameter path snaps whatever arrives. */
inline bool stepsAreConsecutiveIntegers(const ParamInfo& p) {
  return stepsAreIntegers(p) && (p.stepCount == 1 || stepSize(p) == 1.0f);
}

/** The distinct group names in table order, so every format can number them
 *  the same way. Index 0 is reserved for "no group" in the formats that need
 *  a root, so a group's id is its index here PLUS ONE. */
struct GroupTable {
  /** Groups past this many are not collected: their parameters show at the
   *  top level, as if they declared no group. */
  static constexpr int kMaxGroups = 32;
  /** The first `count` entries are the group names, pointing into the
   *  parameter table's own strings (nothing is copied). */
  const char* names[kMaxGroups] = {};
  int count = 0; ///< how many of `names` are in use, 0..kMaxGroups

  /** The 0-based index of `name` (compared exactly, case and all), or -1 for
   *  a null or empty name or one not in the table. */
  int indexOf(const char* name) const {
    if (!name || !name[0]) return -1;
    for (int i = 0; i < count; ++i)
      if (std::strcmp(names[i], name) == 0) return i;
    return -1;
  }
};

/** Collect the groups a parameter table declares, first-seen order. */
inline GroupTable collectGroups(const ParamInfo* params, int numParams) {
  GroupTable t;
  for (int i = 0; i < numParams; ++i) {
    const char* g = params[i].group;
    if (!g || !g[0]) continue;
    if (t.indexOf(g) >= 0) continue;
    if (t.count >= GroupTable::kMaxGroups) break;
    t.names[t.count++] = g;
  }
  return t;
}

/**
 * What sizes this plugin's editor may be.
 *
 * -- Why this is not four numbers in the wrapper --------------------------
 *
 * It was. kMinEditorWidth/Height were 320x200 for EVERY plugin, the maximum
 * was 8192 for every plugin, and preserve_aspect_ratio was hardcoded false.
 * Which means a synth whose interface has a five-octave keyboard along the
 * bottom could be resized to 320 pixels wide by any host, and a plugin drawn
 * as a fixed-proportion skin could be stretched to any shape at all -- both of
 * them silently, because nothing in the plugin had a way to say otherwise.
 *
 * Every format has somewhere to put this and all of them were being told the
 * same invented answer: CLAP's gui_get_resize_hints and adjust_size, VST3's
 * canResize and checkSizeConstraint, AU's view size, the standalone window.
 * The equivalent is conventionally called a bounds constrainer.
 *
 * -- The defaults are the old constants -----------------------------------
 *
 * 320x200 to 8192x8192, freely resizable, no aspect ratio. A plugin that
 * declares nothing behaves exactly as every plugin did before this existed,
 * which is the only version of this change that cannot break a shipped
 * product.
 *
 * -- When the box and the aspect ratio disagree ---------------------------
 *
 * They can be made to: 16:9 inside a 400..500 by 100..120 box has no solution.
 * The BOX wins, and the aspect is best-effort -- a window a few pixels off its
 * intended proportions is ugly, and a window outside the range its host will
 * give it is one the user cannot see all of. Stated because it is a real
 * choice and the opposite one is defensible.
 */
struct EditorConstraints {
  static constexpr uint32_t kDefaultMinWidth = 320, kDefaultMinHeight = 200;
  /** Inclusive, in LOGICAL pixels -- the size before any HiDPI scale, which is
   *  what a layout is written in and what every format's size call means.
   *
   *  An editor designed smaller than this DEFAULT has the size it was designed
   *  at for its minimum. One declared here holds. */
  uint32_t minWidth = kDefaultMinWidth;
  uint32_t minHeight = kDefaultMinHeight; ///< inclusive, logical pixels; raised to kEditorSizeFloor if below it
  uint32_t maxWidth = 8192;  ///< inclusive, logical pixels; lowered to kEditorSizeCeiling if above it
  uint32_t maxHeight = 8192; ///< inclusive, logical pixels; lowered to kEditorSizeCeiling if above it

  /**
   * A fixed interface says false, and says it per axis.
   *
   * A bitmap skin is not resizable in either direction; a rack-style effect is
   * often resizable in width and fixed in height. An axis that cannot resize
   * is pinned to the editor's natural size rather than to its minimum -- being
   * told "you may not resize" and then being given the smallest allowed window
   * is the behaviour nobody wants.
   */
  bool resizableHorizontally = true;
  bool resizableVertically = true; ///< as above, for the height

  /**
   * width / height the editor keeps, or 0 for free.
   *
   * 0 rather than a bool plus a ratio: one field cannot say "keep the aspect"
   * and "the aspect is 0" at once, and a plugin that sets a ratio has by
   * definition asked for it to be kept.
   */
  float aspectRatio = 0.0f;
};

/** The floor and ceiling no descriptor may cross. A declared minimum below
 *  this is a typo or a mistake, and a window of a few pixels is one nobody can
 *  find the edge of to fix. */
constexpr uint32_t kEditorSizeFloor = 64;
constexpr uint32_t kEditorSizeCeiling = 8192; ///< the largest width or height, in logical pixels

/** The minimum of an editor designed at `natural`, 0 where that is not known:
 *  a default gives way to it and a declared one does not. */
constexpr uint32_t editorMinimum(uint32_t minimum, uint32_t standard, uint32_t natural) {
  return minimum == standard && natural >= kEditorSizeFloor && natural < minimum ? natural : minimum;
}

#if defined(_MSC_VER)
// Given limits it knows, the optimiser warns that the ratio divided by may be 0,
// on the far side of the test that says it is not. It warns wherever this is
// inlined, and only a pragma around the function is heard.
#pragma warning(push)
#pragma warning(disable : 4723)
#endif
/**
 * Bring a size inside what the plugin declared. The ONE place that decides.
 *
 * `naturalWidth`/`naturalHeight` are the editor's designed size, used for an
 * axis that cannot be resized. Passed in rather than read from a macro so this
 * is a pure function -- which is what lets every rule in it be a test rather
 * than something checked by resizing a window in a host and looking.
 */
inline void applyEditorConstraints(const EditorConstraints& limits, uint32_t naturalWidth,
                                   uint32_t naturalHeight, uint32_t* width, uint32_t* height) {
  if (!width || !height) return;

  // The declared box, itself brought inside the absolute one. A descriptor
  // asking for a 4-pixel minimum or a 40000-pixel maximum is answered rather
  // than obeyed.
  uint32_t minW = limits.minWidth < kEditorSizeFloor ? kEditorSizeFloor : limits.minWidth;
  uint32_t minH = limits.minHeight < kEditorSizeFloor ? kEditorSizeFloor : limits.minHeight;
  // A strip 160 pixels high opened as one, and was 200 once its session was
  // opened again or its host asked about a size.
  minW = editorMinimum(minW, EditorConstraints::kDefaultMinWidth, naturalWidth);
  minH = editorMinimum(minH, EditorConstraints::kDefaultMinHeight, naturalHeight);
  uint32_t maxW = limits.maxWidth > kEditorSizeCeiling ? kEditorSizeCeiling : limits.maxWidth;
  uint32_t maxH = limits.maxHeight > kEditorSizeCeiling ? kEditorSizeCeiling : limits.maxHeight;
  // A descriptor with its maximum below its minimum describes no size at all.
  // The minimum wins: it is the one with a stated reason behind it.
  if (maxW < minW) maxW = minW;
  if (maxH < minH) maxH = minH;

  // A fixed axis is pinned to the NATURAL size, not to the minimum.
  if (!limits.resizableHorizontally) *width = naturalWidth;
  if (!limits.resizableVertically) *height = naturalHeight;

  if (*width < minW) *width = minW;
  if (*height < minH) *height = minH;
  if (*width > maxW) *width = maxW;
  if (*height > maxH) *height = maxH;

  if (limits.aspectRatio > 0.0f && limits.resizableHorizontally && limits.resizableVertically) {
    // Height follows width. If that lands outside the box, height is clamped
    // and WIDTH follows instead -- and if that is outside the box too, the box
    // wins and the ratio is not met. See the struct comment.
    uint32_t h = (uint32_t) ((float) *width / limits.aspectRatio + 0.5f);
    if (h < minH || h > maxH) {
      if (h < minH) h = minH;
      if (h > maxH) h = maxH;
      uint32_t w = (uint32_t) ((float) h * limits.aspectRatio + 0.5f);
      if (w < minW) w = minW;
      if (w > maxW) w = maxW;
      *width = w;
    }
    *height = h;
  }
}
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

struct Preset; // presets.h

/** One extra output bus. A drum sampler routes pads to their own channels, a
 *  splitter emits bands, a synth emits stems -- all of it is aux OUTPUT buses,
 *  which every format models as ports the host routes separately from the
 *  main out. Declared in the descriptor and handed to the DSP through
 *  ProcessContext::auxOut(). */
struct AuxBusInfo {
  const char* name = "Aux"; ///< the port name a host shows; never empty
  int channels = 2;         ///< the bus width, 1..8
};

/** Identity + capabilities. `isInstrument` flips the note input and drops the
 *  audio input bus, as a generated instrument project must. */
struct PluginDescriptor {
  // id, name and vendor start empty, which descriptorProblem() refuses. They
  // were Sonorie's own, and a plugin that forgot one passed every check and
  // shipped under the ids of everybody else who had.
  /** Reverse-URI, unique per product, never empty. It is CLAP's plugin id as
   *  written, the seed VST3's class ids are derived from, the end of the LV2
   *  URI (`urn:sonorie:` + id) and the key preset files carry, so changing it
   *  after release orphans every saved session and preset. */
  const char* id = "";
  /** The product name hosts list; never empty. With `vendor` it also names
   *  the preset folders. */
  const char* name = "";
  /** The maker's name, never empty: shown by hosts, the author of the factory
   *  presets, and the outer preset folder. */
  const char* vendor = "";
  /** Dotted "major.minor.patch", never empty. Hosts are given the text as is;
   *  LV2 gets minor and micro versions computed from the three numbers. */
  const char* version = "1.0.0";
  const char* description = ""; ///< one line for CLAP's descriptor; may be empty
  /** The product's web page, or empty. Given to CLAP and VST3, written as the
   *  LV2 maintainer's homepage, and the LV2 licence when `license` is unset. */
  const char* url = "";
  bool isInstrument = false; ///< takes notes, has no audio input bus and no host bypass parameter
  /** The parameter table, `numParams` entries; index i is p[i] in the DSP.
   *  Not copied: it must outlive every instance, so it is a static array. */
  const ParamInfo* params = nullptr;
  int numParams = 0; ///< entries in `params`, 0..kMaxParams
  /** Optional factory presets, compiled in. See presets.h. */
  const Preset* presets = nullptr;
  int numPresets = 0; ///< entries in `presets`; 0 for none
  /** Optional metadata, emitted only where a format has a slot for it (LV2
   *  TTL today; CLAP feature lists next). Absent fields are simply omitted --
   *  never invented. */
  const char* category = nullptr; // "distortion", "reverb", "synth", ...
  const char* license = nullptr;  ///< URI of the licence terms; falls back to `url`
  const char* email = nullptr;    ///< maintainer contact, a bare address (LV2 adds the `mailto:`)
  /** Main-bus width the DSP genuinely handles, inclusive. The default keeps
   *  every existing plugin exactly as it was: fixed stereo. A DSP that loops
   *  over block.getNumChannels() instead of assuming two can widen the range
   *  (1..8) and every wrapper negotiates mono/surround from it -- effects are
   *  symmetric (in width == out width), instruments are output-only. */
  int minChannels = 2;
  int maxChannels = 2; ///< the widest main bus, minChannels..8
  /** Extra output buses, beyond the main one. Empty by default: a plugin that
   *  declares none exposes exactly one output port, as before. A DSP with aux
   *  buses must take the ProcessContext form of process(). */
  const AuxBusInfo* auxOutputs = nullptr;
  int numAuxOutputs = 0; ///< entries in `auxOutputs`
  /** Does this plugin EMIT MIDI? An arpeggiator, a chord generator, any note
   *  effect does. It costs an output note port / event bus in every format,
   *  so it is opt-in; a DSP that says yes writes into ctx.midiOut. */
  bool producesMidi = false;
  /** Does this instrument play EXPRESSIVELY -- per-note bend, pressure and
   *  timbre? Opting in declares MPE to the hosts that ask, translates MPE's
   *  channel-per-note MIDI into expression events, and fills
   *  ProcessContext::expression. Off by default: a DSP that also reads pitch
   *  bend from the MIDI stream would otherwise apply it twice.
   *
   *  REQUIRES the ProcessContext form of process(): the simple signatures have
   *  no expression parameter, so a DSP using one while setting this makes a
   *  promise it cannot keep, and a host routes a whole expressive controller
   *  into a plugin that silently ignores every nuance of it. There is no
   *  compile-time check because the descriptor is not constexpr, so the host
   *  tests enforce it instead -- and they caught exactly this in the sampler
   *  example, one test run after it was written. */
  bool supportsMpe = false;
  /** Native, web, or decided by whether `uihtml` was supplied. See
   *  EditorKind: Auto is right for almost everything. */
  EditorKind editor = EditorKind::Auto;
  /** How big the editor may be, and whether it may be resized at all. The
   *  defaults are the constants every wrapper used to hardcode, so a plugin
   *  that says nothing behaves exactly as it did. */
  EditorConstraints editorLimits{};
  /** The output guard (output_guard.h). On, a block whose output holds a NaN
   *  or an infinity on any port -- a filter that blew up, a division by
   *  zero -- leaves as silence instead of reaching the host's mix bus and the
   *  speakers, the DSP keeps its state and plays the next finite block as
   *  normal, and the first such block is reported once: in the host's log,
   *  or on stderr where there is none. It costs an integer test per sample
   *  of output, vectorised: 12 ns for a stereo block of 32, 83 ns for 512 --
   *  under 3% of the cheapest example's process() and 0.3% of a waveshaper's.
   *  Off skips the check entirely, for a plugin that wants its NaN to reach
   *  the host. Last in the struct, so a descriptor written positionally
   *  before it existed still compiles and gets the guard. */
  bool guardOutput = true;
  /** Sample-accurate automation.
   *
   *  0, the default: a host's parameter changes take effect once per block,
   *  each parameter at the last value the block gave it, and the toolkit's
   *  smoothers make the step inaudible. For a gain or a mix that is enough.
   *
   *  N > 0: where a host's automation moves a parameter inside a block, the
   *  CLAP, VST3 and AUv3 wrappers split the block there and run the DSP once
   *  per piece, each with the values set in its first N frames. A change lands
   *  up to N frames early and never late, and splits are at least N frames
   *  apart, so a host that writes a point every sample costs one process()
   *  call per N frames at most, and so does a fade in VST3, a straight line
   *  between two points, or in AUv3, a ramp. What it is for: a filter sweep
   *  or a gate drawn against the grid that has to hit the beat it was drawn
   *  on, at any buffer size, and an offline bounce that sounds the same at 64
   *  frames as at 4096. 16 to 64 is the usual choice.
   *
   *  The DSP needs nothing for it: it is handed shorter blocks, as a host may
   *  hand it at any time. AUv2, LV2 and AAX deliver parameters per block and
   *  ignore it. After guardOutput, so a positional descriptor written before
   *  it existed still compiles, with it off. */
  int automationGranularity = 0;
};

/** Whether an INTERFACE may write parameter `index` or open a gesture on it:
 *  in range, and not one the plugin reports rather than takes -- readOnly, a
 *  meter or a gain reduction. Every editor path and every page bridge goes
 *  through this; a host's own writes do not, and are the host's business.
 *  None did: the native editor dragged a read-only row like any other and a
 *  page's sonore.set reached one, and both told the host -- beginEdit and
 *  performEdit, a CLAP gesture and value -- on a parameter it was told it
 *  could not set. */
inline bool uiMayWrite(const PluginDescriptor& d, int index) {
  return index >= 0 && index < d.numParams && d.params && !d.params[index].readOnly;
}

/** Clamp a plain value into a parameter's declared range. A NaN is not a
 *  value at all, and it fails BOTH comparisons, so the first version of this
 *  passed it straight through to the DSP -- where a reverb turned it into a
 *  buffer index and crashed. Every wrapper's parameter path ends here, so this
 *  is the one place the promise "a DSP only ever sees an in-range value" is
 *  kept. A NaN becomes the declared default: the only in-range value that
 *  needs no guess. Infinities clamp like any other out-of-range number. */
inline float clampToRange(const ParamInfo& p, float v) {
  if (!(v == v)) return snapToStep(p, p.defaultValue);
  v = v < p.minValue ? p.minValue : (v > p.maxValue ? p.maxValue : v);
  // A stepped control lands ON a step. A host automating between two
  // positions, or a session that stored 0.4 for a switch, would otherwise
  // hand the DSP a value the control cannot show and the user cannot reach.
  return snapToStep(p, v);
}

/** The most parameters a descriptor may declare: the state blob's loader
 *  refuses a count above this (a corrupt header claiming four billion would
 *  spin the read loop for as long as the stream fed it), so a table larger
 *  than it could never be restored. */
constexpr int kMaxParams = 4096;

/**
 * The first thing wrong with one parameter's declaration, or null.
 *
 * None of these fails to compile and none of them crashes. A default that is
 * not on one of its control's steps, a table naming half the positions, a
 * minimum above the maximum: each is shown to a host as something slightly
 * different by every format, and found by a user rather than a build. The
 * descriptor is not constexpr, so this cannot be a static_assert; it is what
 * the real-time audit runs against every plugin instead.
 */
inline const char* paramInfoProblem(const ParamInfo& p) {
  if (!p.id || !p.id[0]) return "an empty id";
  if (!p.label || !p.label[0]) return "an empty label";
  const bool finite = p.minValue == p.minValue && p.maxValue == p.maxValue &&
                      p.defaultValue == p.defaultValue && std::fabs(p.minValue) < 1e30f &&
                      std::fabs(p.maxValue) < 1e30f;
  if (!finite) return "a range that is not a finite number";
  if (!(p.minValue < p.maxValue)) return "a minimum that is not below the maximum";
  if (p.defaultValue < p.minValue || p.defaultValue > p.maxValue)
    return "a default outside the range";
  if (!(p.skew > 0.0f) || !(p.skew < 1e6f)) return "a skew that is not a positive finite exponent";
  if (p.stepCount < 0) return "a negative stepCount";
  if (p.stepCount == 1) return "one step: a control that cannot move";
  if (p.stepCount > 0 && snapToStep(p, p.defaultValue) != p.defaultValue)
    return "a default that is not on one of the steps";
  if (p.numValueNames < 0) return "a negative numValueNames";
  if (p.valueNames && p.stepCount <= 0) return "value names on a continuous control";
  if (!p.valueNames && p.numValueNames > 0) return "numValueNames without a table";
  if (p.valueNames && p.numValueNames != p.stepCount) return "names for some steps but not all";
  for (int i = 0; p.valueNames && i < p.numValueNames; ++i)
    if (!p.valueNames[i] || !p.valueNames[i][0]) return "an empty step name";
  // 0 to 4 for four choices: they sit at 0, 1.33, 2.67 and 4, and a DSP that
  // rounds the value to an index reads past its fourth.
  if (p.valueNames && p.stepCount > 1 && !stepsAreIntegers(p) && std::floor(p.minValue) == p.minValue &&
      p.maxValue - p.minValue == (float) p.stepCount)
    return "one named step too few for its range: N choices from 0 end at N - 1";
  return nullptr;
}

/** The first thing wrong with a whole descriptor, or null. `badParam` names
 *  the offending parameter when the problem is in the table (-1 otherwise),
 *  because "a default outside the range" is only useful with a number. */
inline const char* descriptorProblem(const PluginDescriptor& d, int* badParam = nullptr) {
  if (badParam) *badParam = -1;
  if (!d.id || !d.id[0]) return "an empty plugin id";
  if (!d.name || !d.name[0]) return "an empty plugin name";
  if (!d.vendor || !d.vendor[0]) return "an empty vendor";
  if (!d.version || !d.version[0]) return "an empty version";
  if (d.numParams < 0) return "a negative numParams";
  if (d.numParams > kMaxParams) return "more parameters than the state format carries";
  if (d.numParams > 0 && !d.params) return "numParams without a parameter table";
  for (int i = 0; i < d.numParams; ++i) {
    if (const char* why = paramInfoProblem(d.params[i])) {
      if (badParam) *badParam = i;
      return why;
    }
    // Hosts and the web bridge key on the id; two controls sharing one are
    // one control as far as a session file is concerned.
    for (int j = 0; j < i; ++j)
      if (std::strcmp(d.params[i].id, d.params[j].id) == 0) {
        if (badParam) *badParam = i;
        return "a duplicate parameter id";
      }
  }
  // 8 is kMaxAudioChannels, the width every wrapper's buffers are sized for.
  if (d.minChannels < 1 || d.maxChannels < d.minChannels || d.maxChannels > 8)
    return "a main-bus channel range outside 1..8, or inverted";
  if (d.numAuxOutputs < 0) return "a negative numAuxOutputs";
  if (d.numAuxOutputs > 0 && !d.auxOutputs) return "numAuxOutputs without a bus table";
  for (int i = 0; i < d.numAuxOutputs; ++i) {
    if (!d.auxOutputs[i].name || !d.auxOutputs[i].name[0]) return "an aux bus with an empty name";
    if (d.auxOutputs[i].channels < 1 || d.auxOutputs[i].channels > 8)
      return "an aux bus outside 1..8 channels";
  }
  if (d.numPresets < 0) return "a negative numPresets";
  if (d.numPresets > 0 && !d.presets) return "numPresets without a preset table";
  return nullptr;
}

/** How many of the first `room` bytes of `text`, which has `size`, to keep of
 *  it: all of it when it fits, else no more than ends on a whole UTF-8
 *  character. Names and units are the developer's and in any language, and a
 *  host given half a character draws rubbish or refuses the text. Bytes that
 *  are not UTF-8 are cut where the count says. */
inline size_t utf8Cut(const char* text, size_t size, size_t room) {
  if (size <= room) return size;
  // The byte at `cut` is the first one dropped. A continuation byte there
  // means the character it belongs to began before the cut.
  const auto inside = [text](size_t at) { return ((unsigned char) text[at] & 0xC0u) == 0x80u; };
  size_t cut = room;
  for (int back = 0; back < 3 && cut > 0 && inside(cut); ++back) --cut;
  return inside(cut) ? room : cut;
}

/** `text` into a field of `capacity` bytes, the terminator among them, cut as
 *  utf8Cut() cuts. Returns how many bytes of it went in. */
inline size_t copyUtf8(char* out, size_t capacity, const char* text) {
  if (!out || capacity == 0) return 0;
  const size_t n = text ? utf8Cut(text, std::strlen(text), capacity - 1) : 0;
  if (n) std::memcpy(out, text, n);
  out[n] = '\0';
  return n;
}

/** Render a value the way a host should display it ("2.30 kHz", "-6.0 dB").
 *  Writes at most `capacity` bytes including the terminator, and never half a
 *  character of a name or a unit. What it adds itself is ASCII only:
 *  sellers build with stock MSVC, which mangles UTF-8 literals without /utf-8. */
inline void formatParamValue(const ParamInfo& p, float value, char* out, size_t capacity) {
  if (!out || capacity == 0) return;
  // Already ON a step for a stepped control: the clamp snaps.
  float v = clampToRange(p, value);
  // Within float noise of zero IS zero. A VST3 host hands the value back as
  // a normalised position, and REAPER keeps that position in single
  // precision: 0 dB on a -60..12 dB control comes back as 0.83333331, which
  // is -0.0000014 dB -- and the decimals rule below, seeing a value under
  // 0.1, printed it as "-0.000 dB" where the CLAP build of the same plugin
  // in the same DAW said "0.0 dB". A millionth of the range is far below
  // anything a control can mean, and far above that rounding.
  if (std::fabs(v) <= (p.maxValue - p.minValue) * 1e-6f) v = 0.0f;
  // After `written` bytes of number, in what room there is.
  const auto addUnit = [&](int written) {
    if (written > 0 && (size_t) written < capacity) copyUtf8(out + written, capacity - (size_t) written, p.unit);
  };
  if (p.stepCount > 0) {
    if (const char* name = paramValueName(p, stepIndexOf(p, v))) {
      copyUtf8(out, capacity, name);
      return;
    }
    // Whole-number steps print as the whole number, with the unit if there is
    // one; 0, 0.5, 1 falls through and prints like any other value.
    if (stepsAreIntegers(p)) {
      const int whole = (int) std::lround((double) v);
      if (p.unit && p.unit[0]) addUnit(std::snprintf(out, capacity, "%d ", whole));
      else std::snprintf(out, capacity, "%d", whole);
      return;
    }
  }
  // Always with '.', whatever the C locale: a host that sets a comma locale
  // made this "-3,5 dB", which the parser below -- and any host reading our
  // text back -- then took for -3.
  char number[48];
  // Hz reads better as kHz past 1000: the one unit where the raw number is
  // genuinely harder to read than the scaled one.
  if (p.unit && std::strcmp(p.unit, "Hz") == 0 && v >= 1000.0f) {
    numtext::format(number, sizeof(number), (double) v / 1000.0, "%.2f");
    std::snprintf(out, capacity, "%s kHz", number);
    return;
  }
  // As many decimals as the range calls for, and never so few that the value
  // reads as nothing: from the range alone, an attack of 0.1 to 2000 ms showed
  // every setting below half a millisecond as "0 ms". Two significant figures
  // at least.
  const float span = p.maxValue - p.minValue;
  int decimals = span >= 100.0f ? 0 : (span >= 10.0f ? 1 : 2);
  const float magnitude = std::fabs(v);
  const int needed = (magnitude == 0.0f || magnitude >= 10.0f) ? 0
                     : magnitude >= 1.0f                       ? 1
                     : magnitude >= 0.1f                       ? 2
                                                               : 3;
  if (needed > decimals) decimals = needed;
  char conversion[8];
  std::snprintf(conversion, sizeof(conversion), "%%.%df", decimals);
  numtext::format(number, sizeof(number), (double) v, conversion);
  // What rounds to nothing has no sign: "-0.000 dB" is not a value.
  if (number[0] == '-' && std::strspn(number + 1, "0.") == std::strlen(number + 1))
    std::memmove(number, number + 1, std::strlen(number));
  if (p.unit && p.unit[0])
    addUnit(std::snprintf(out, capacity, "%s ", number));
  else
    std::snprintf(out, capacity, "%s", number);
}

/** ASCII case folding. Deliberately not tolower(): that one is locale-dependent
 *  and in a Turkish locale maps 'I' to a dotless `\u0131`, which would stop
 *  "Highpass" matching itself on a machine whose owner did nothing wrong. */
inline char asciiLower(char c) { return (c >= 'A' && c <= 'Z') ? (char) (c - 'A' + 'a') : c; }

/** Equal ignoring ASCII case and surrounding spaces. */
inline bool looseEquals(const char* a, const char* b) {
  if (!a || !b) return false;
  while (*a == ' ' || *a == '\t') ++a;
  while (*b == ' ' || *b == '\t') ++b;
  const char* aEnd = a + std::strlen(a);
  const char* bEnd = b + std::strlen(b);
  while (aEnd > a && (aEnd[-1] == ' ' || aEnd[-1] == '\t')) --aEnd;
  while (bEnd > b && (bEnd[-1] == ' ' || bEnd[-1] == '\t')) --bEnd;
  if (aEnd - a != bEnd - b) return false;
  for (; a < aEnd; ++a, ++b)
    if (asciiLower(*a) != asciiLower(*b)) return false;
  return true;
}

/** A choice rather than a count: whole-number steps, every one of them
 *  named. What a host can offer as a menu -- CLAP's IS_ENUM, AU's Indexed
 *  unit with its value strings. */
inline bool isNamedChoice(const ParamInfo& p) {
  return stepsAreConsecutiveIntegers(p) && p.valueNames && p.numValueNames >= p.stepCount;
}

/** A switch typed as text -- the host's bypass, which prints "On" and "Off".
 *  On, off, 1, 0, true, false, yes, no, in any case, spaces around allowed.
 *  Anything else is not a switch position and is refused: it was read as
 *  "off", so "Onn", "bypassed" or a stray "10" turned a bypass off and said
 *  the text had been understood. */
inline bool parseSwitchText(const char* text, bool* on) {
  if (!text || !on) return false;
  static const char* const kOn[] = {"on", "1", "true", "yes"};
  static const char* const kOff[] = {"off", "0", "false", "no"};
  for (const char* word : kOn)
    if (looseEquals(text, word)) {
      *on = true;
      return true;
    }
  for (const char* word : kOff)
    if (looseEquals(text, word)) {
      *on = false;
      return true;
    }
  return false;
}

/** Parse a host-supplied string back to a plain value. Returns false when the
 *  text isn't a number at all, so the wrapper can decline rather than guess. */
inline bool parseParamValue(const ParamInfo& p, const char* text, float* out) {
  if (!text || !out) return false;
  // A named step is matched by NAME first. A host that reads a value back out
  // of us and then types it in again -- which is what every "enter a value"
  // box does -- would otherwise get "Bandpass" and fail to parse it, and the
  // parameter would silently stay where it was.
  //
  // Loosely, because the other caller is now a PERSON typing into the editor's
  // own value box, and a person types "sine" and " Saw ". A host echoing our
  // own string back still matches exactly, so nothing about the strict case
  // got worse.
  if (p.stepCount > 0 && p.valueNames) {
    for (int i = 0; i < p.numValueNames && i < p.stepCount; ++i) {
      if (looseEquals(p.valueNames[i], text)) {
        *out = stepValueOf(p, i);
        return true;
      }
    }
  }
  // The number, read the same whatever the process's C locale says. strtod
  // follows it: once a host set a comma locale, "-3.5" read as -3 and "0.5"
  // as 0. Written with '.', as this SDK prints it, or with ',', as a person
  // in a comma locale types it.
  const char* s = text;
  while (*s == ' ' || *s == '	') ++s;
  char number[64];
  size_t n = 0;
  while (n + 1 < sizeof(number) && s[n] &&
         ((s[n] >= '0' && s[n] <= '9') || s[n] == '.' || s[n] == ',' || s[n] == '-' ||
          s[n] == '+' || s[n] == 'e' || s[n] == 'E')) {
    number[n] = s[n] == ',' ? '.' : s[n];
    ++n;
  }
  double parsed = 0.0;
  const size_t used = numtext::parse(number, n, &parsed);
  if (used == 0) return false;
  // "nan" and "inf" never get this far -- they are not digits -- and a
  // finite-looking string that overflows is refused like them: silently
  // landing on the default would leave someone staring at a knob that
  // ignored what they typed.
  if (!std::isfinite(parsed)) return false;
  float v = (float) parsed;
  const char* rest = s + used;
  while (*rest == ' ' || *rest == '	') ++rest;
  // Accept what we print: "2.3 kHz" must come back as 2300.
  const bool hz = p.unit && std::strcmp(p.unit, "Hz") == 0;
  if (hz && (*rest == 'k' || *rest == 'K')) {
    v *= 1000.0f;
    ++rest;
  }
  // After the number, nothing but the unit. Whatever else followed was
  // ignored, so "12abc" set 12 and "5 s" on a millisecond control set 5 ms:
  // text that is not a value of this control is refused, not guessed at.
  if (*rest && !(p.unit && p.unit[0] && looseEquals(rest, p.unit))) return false;
  *out = clampToRange(p, v);
  return true;
}

} // namespace sonore
