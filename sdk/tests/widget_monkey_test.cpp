// SPDX-License-Identifier: Apache-2.0
// Sonore SDK — every widget there is, and somebody who will not leave it alone.
//
// The other tests ask a widget whether it does what it is for. This one presses,
// drags, scrolls, types and resizes at random, changes the data underneath in
// the middle of it, and takes widgets away from inside each other's callbacks,
// which is what a preset load during a drag is. It is worth most under the
// address and undefined-behaviour sanitizers.
//
// Besides not falling over: a value is a number from 0 to 1, a selection is a
// row there is, and a drag or a note that began has ended once nothing is held
// down. A host that is never told a drag ended leaves the parameter latched and
// ignores its automation from there on.
//
//   widget_monkey_test [seed] [steps]
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <typeinfo>
#include <vector>

#include "temp_path.h"
#include <sonore/gfx/alert.h>
#include <sonore/gfx/audio_display.h>
#include <sonore/gfx/level_meter.h>
#include <sonore/gfx/backing.h>
#include <sonore/gfx/concertina.h>
#include <sonore/gfx/containers.h>
#include <sonore/gfx/file_browser.h>
#include <sonore/gfx/group.h>
#include <sonore/gfx/midi_keyboard.h>
#include <sonore/gfx/plugin_editor.h>
#include <sonore/gfx/popup.h>
#include <sonore/gfx/resizer.h>
#include <sonore/gfx/selection.h>
#include <sonore/gfx/splitter.h>
#include <sonore/gfx/system_font.h>
#include <sonore/gfx/table.h>
#include <sonore/gfx/text_editor.h>
#include <sonore/gfx/tooltip.h>
#include <sonore/gfx/treeview.h>
#include <sonore/gfx/value_box.h>
#include <sonore/gfx/viewport.h>
#include <sonore/gfx/widgets2.h>

using namespace sonore;
using namespace sonore::gfx;

static uint32_t g_seed = 1;
static uint32_t rnd() {
  g_seed ^= g_seed << 13;
  g_seed ^= g_seed >> 17;
  g_seed ^= g_seed << 5;
  return g_seed;
}
static int upTo(int n) { return n > 0 ? (int) (rnd() % (uint32_t) n) : 0; }
static bool oneIn(int n) { return upTo(n) == 0; }
static float real(float lo, float hi) { return lo + (hi - lo) * (float) (rnd() % 100001) / 100000.0f; }
/** Mostly sensible, now and then not. */
static float size(float usual) {
  static const float odd[] = {0.0f, 1.0f, 0.4f, -5.0f, 3000.0f, 13.99f};
  return oneIn(6) ? odd[upTo(6)] : real(1.0f, usual);
}
static float number() {
  static const float odd[] = {0.0f, 1.0f, -1.0f, 1e30f, std::numeric_limits<float>::infinity(), std::nanf("")};
  return oneIn(4) ? odd[upTo(6)] : real(-0.2f, 1.2f);
}
static std::string words() {
  static const char* const some[] = {"", "a", "Filter cutoff", "\xc3\xa9t\xc3\xa9", "\xff\xfe broken", "\xe2\x82",
                                     "a line\nand another", "  ", "0.5", "-12.5 dB", "a very long label that does not fit in anything here"};
  return some[upTo(11)];
}

static int g_checks = 0, g_failures = 0;
static std::map<std::string, int> g_said;
static void expect(bool ok, const char* what) {
  ++g_checks;
  if (ok) return;
  ++g_failures;
  if (g_said[what]++ == 0) std::printf("  FAIL %s\n", what);
}

static const char* const kModes[] = {"Low", "Band", "High"};
static const ParamInfo kParams[] = {
    {"gain", "Gain", "dB", -60.0f, 12.0f, 0.0f, 0, nullptr},
    {"cut", "Cutoff", "Hz", 20.0f, 20000.0f, 1000.0f, 0, "Filter"},
    {"mode", "Mode", "", 0.0f, 2.0f, 0.0f, 3, "Filter", kModes, 3},
    {"on", "On", "", 0.0f, 1.0f, 1.0f, 2, "Amp"},
};
static constexpr int kNumParams = 4;

/** A small library to browse, the same for everybody. */
static std::string someFiles() {
  static const std::string root = [] {
    const std::string dir = sonoretest::tempPath("library");
    for (const char* folder : {"/Drums/Kicks", "/Drums/Snares", "/Empty"}) std::filesystem::create_directories(dir + folder);
    for (const char* file : {"/a.wav", "/Drums/b.wav", "/Drums/Kicks/c.wav", "/Drums/Kicks/d.txt"})
      if (std::FILE* f = std::fopen((dir + file).c_str(), "wb")) std::fclose(f);
    return dir;
  }();
  return root;
}

/** The plugin's own component, which is allowed to be the end of itself: a panel
 *  that closes on a click, a card that goes when it is dropped on. */
struct Fragile : Component {
  std::function<void(Fragile*)> happened;
  void any() {
    // Out of the member first, since the member goes with it.
    const auto tell = happened;
    if (tell) tell(this);
  }
  void mouseDown(const MouseEvent&) override { any(); }
  void mouseUp(const MouseEvent&) override { any(); }
  void mouseMove(const MouseEvent&) override { any(); }
  void mouseEnter(const MouseEvent&) override { any(); }
  void mouseExit(const MouseEvent&) override { any(); }
  bool mouseWheel(const MouseEvent&, float) override { const bool taken = oneIn(2); any(); return taken; }
  bool keyPressed(const KeyPress&) override { const bool taken = oneIn(2); any(); return taken; }
  void focusGained() override { any(); }
  void focusLost() override { any(); }
  void contextMenu(const MouseEvent&) override { any(); }
  void mouseDrag(const MouseEvent& e) override {
    if (oneIn(3))
      if (MouseRouter* r = routerFor(this))
        if (!r->isDragging()) r->startDrag("card", this, e.rootPosition);
    any();
  }
  bool isInterestedInDrag(const DragSource&) override { return true; }
  int aimed = 0;
  void itemDragEnter(const DragSource&) override { ++aimed; any(); }
  void itemDragMove(const DragSource&, Point) override { any(); }
  void itemDragExit(const DragSource&) override { --aimed; any(); }
  void itemDropped(const DragSource& s, Point) override {
    if (s.source) s.source->repaint(); // it is there, or it is null
    any();
  }
  bool isInterestedInFileDrag(const std::vector<std::string>&) override { return true; }
  void fileDragEnter(const std::vector<std::string>&, Point) override { any(); }
  void fileDragExit() override { any(); }
  void filesDropped(const std::vector<std::string>&, Point) override { any(); }
};

/** One editor's worth, torn down and built again every few thousand steps. */
struct Room {
  Widget root;
  MouseRouter router{root};
  Font font;
  AudioScopeBuffer scope;
  LookAndFeel_Sonore daylight{LookAndFeel_Sonore::Light};
  LookAndFeel classic;
  AudioThumbnail thumbnail;
  Bitmap picture{16, 16};
  double loading = 0.3;
  std::unique_ptr<TreeNode> nodes{new TreeNode};
  StretchableLayoutManager layout;
  PopupMenu menu;

  std::vector<std::unique_ptr<Component>> all;
  std::vector<std::function<void()>> meddle; // something the plugin does to one of them
  std::vector<std::function<void()>> settled; // what has to be so when nothing is held
  std::vector<std::unique_ptr<Fragile>> cards;
  std::unique_ptr<GenericEditor> generic;
  std::unique_ptr<Slider> bound;
  std::unique_ptr<SliderAttachment> binding;

  int open[kNumParams] = {};
  float params[kNumParams] = {};
  int notes[128] = {};
  int depth = 0;
  double clock = 0.0;

  template <typename T, typename... A>
  T* add(Component* to, A&&... a) {
    auto made = std::make_unique<T>(std::forward<A>(a)...);
    T* raw = made.get();
    all.push_back(std::move(made));
    to->addChild(raw);
    raw->setBounds({real(0, 300), real(0, 200), size(200), size(120)});
    return raw;
  }

  /** What every callback does: now and then, something to somebody else. */
  void busy() {
    if (depth > 3 || !oneIn(3)) return;
    ++depth;
    if (!meddle.empty()) meddle[(size_t) upTo((int) meddle.size())]();
    --depth;
  }

  explicit Room(const Font& f) : font(f) {
    root.setBounds({0, 0, 480, 320});
    nodes->isOpen = nodes->mightHaveChildren = true;
    for (int i = 0; i < 3; ++i) nodes->addChild(words(), "n", oneIn(2));

    EditorHost host;
    host.getParameter = [this](int i) { return params[i]; };
    host.setParameter = [this](int i, float v) {
      expect(std::isfinite(v) && v >= kParams[i].minValue && v <= kParams[i].maxValue, "a parameter is set to something in its range");
      expect(open[i] > 0, "and inside a gesture");
      params[i] = v;
      busy();
    };
    host.beginGesture = [this](int i) { expect(++open[i] == 1, "a gesture begins once"); busy(); };
    host.endGesture = [this](int i) { expect(--open[i] == 0, "and ends once"); busy(); };
    host.noteOn = [this](int n, float v) { expect(n >= 0 && n < 128 && v > 0.0f && v <= 1.0f, "a note is a note"); if (n >= 0 && n < 128) ++notes[n]; };
    host.noteOff = [this](int n) { if (n >= 0 && n < 128) --notes[n]; };

    const auto makeBound = [this, host] {
      binding.reset();
      bound = std::make_unique<Slider>((Slider::Style) upTo(5));
      root.addChild(bound.get());
      bound->setBounds({real(0, 300), real(0, 200), size(120), size(120)});
      binding = std::make_unique<SliderAttachment>(*bound, kParams[1], 1, host);
    };
    const auto makeGeneric = [this, host] {
      generic = std::make_unique<GenericEditor>(kParams, kNumParams, host, font);
      root.addChild(generic.get());
      generic->setBounds({real(0, 200), real(0, 100), size(300), size(250)});
    };
    params[1] = 1000.0f;
    makeBound();
    makeGeneric();
    // A preset load that rebuilds the page, whatever is being held at the time.
    meddle.push_back([this, makeBound] { if (oneIn(20) && depth == 0) { binding.reset(); bound.reset(); makeBound(); } });
    meddle.push_back([this, makeGeneric] { if (oneIn(20) && depth == 0) { generic.reset(); makeGeneric(); } });
    meddle.push_back([this] { for (float& p : params) if (oneIn(3)) p = (&p == params + 1) ? real(20, 20000) : real(0, 1); generic->sync(); binding->sync(); });
    meddle.push_back([this] { root.removeChild(bound.get()); root.addChild(bound.get()); });
    settled.push_back([this] { for (int n : open) expect(n == 0, "no gesture is left open when nothing is held"); });
    settled.push_back([this] { expect(bound->value() >= 0.0f && bound->value() <= 1.0f, "a slider's value is a number from 0 to 1"); });

    auto* slider = add<Slider>(&root, (Slider::Style) upTo(5));
    slider->setRotaryDrag((Slider::RotaryDrag) upTo(3));
    slider->onValueChange = [this](float v) { expect(v >= 0.0f && v <= 1.0f, "a slider's value is a number from 0 to 1"); busy(); };
    meddle.push_back([slider] { slider->setValue(number(), oneIn(2)); slider->setDefaultValue(number()); slider->setStyle((Slider::Style) upTo(5)); });

    auto* range = add<RangeSlider>(&root);
    range->onRangeChange = [this](float a, float b) { expect(a >= 0.0f && b <= 1.0f && a <= b, "a range is the right way round"); busy(); };
    auto held = std::make_shared<int>(0);
    range->onDragStart = [held] { ++*held; };
    range->onDragEnd = [held] { --*held; };
    settled.push_back([held] { expect(*held == 0, "a range that was dragged has been let go of"); });
    meddle.push_back([range] { range->setRange(number(), number(), oneIn(2)); });

    auto* button = add<Button>(&root, words());
    button->onClick = [this] { busy(); };
    meddle.push_back([button] { button->setToggleable(oneIn(2)); button->setLabel(words()); button->setToggled(oneIn(2)); });
    auto* icon = add<IconButton>(&root);
    icon->onClick = [this] { busy(); };
    meddle.push_back([icon] { icon->setIcon(oneIn(2) ? "<svg viewBox='0 0 8 8'><path d='M0 0L8 4L0 8z'/></svg>" : words()); icon->setIconInset(size(9)); });
    auto* link = add<HyperlinkButton>(&root);
    link->onFollow = [this](const std::string&) { busy(); };
    meddle.push_back([link] { link->setText(words()); link->setUrl(words()); });
    auto* label = add<Label>(&root, words());
    meddle.push_back([label] { label->setText(words()); label->setJustify((Justify) upTo(3)); });
    auto* image = add<ImageComponent>(&root);
    meddle.push_back([this, image] { image->setImage(oneIn(3) ? nullptr : &picture); });
    auto* bar = add<ProgressBar>(&root);
    meddle.push_back([this, bar] { loading = number(); bar->setSource(oneIn(4) ? nullptr : &loading); bar->setText(words()); bar->tick(); });
    add<GroupComponent>(&root, words())->setInterceptsMouse(false);

    auto* combo = add<ComboBox>(&root);
    combo->onChange = [this, combo](int i) { expect(i >= 0 && i < (int) combo->items().size(), "a choice is one of the choices"); busy(); };
    meddle.push_back([combo] { combo->setItems(std::vector<std::string>((size_t) upTo(5), words())); combo->setSelectedIndex(upTo(9) - 2); });

    auto* list = add<ListBox>(&root);
    auto rows = std::make_shared<int>(40);
    if (oneIn(2)) list->setItems(std::vector<std::string>(30, "row"));
    else {
      list->getNumRows = [rows] { return *rows; };
      list->drawRow = [rows](Graphics& g, int row, const Rect& r, bool) { expect(row >= 0 && row < *rows, "a row that is drawn exists"); g.fillRect(r); };
      meddle.push_back([rows, list] { *rows = upTo(50); if (oneIn(2)) list->updateContent(); else list->repaint(); });
    }
    list->withKeyboardFocus();
    list->onSelectionChange = [this, list](int r) { expect(r >= -1 && r < list->numRows(), "a selected row exists"); busy(); };
    list->onRowChosen = [this, list](int r) { expect(r >= 0 && r < list->numRows(), "a chosen row exists"); busy(); };
    meddle.push_back([list] { list->setRowHeight(size(40)); list->setSelectedRow(upTo(60) - 5); list->scrollToShow(upTo(60)); });

    auto* table = add<TableListBox>(&root);
    const auto columns = [table] {
      std::vector<TableColumn> c((size_t) upTo(5));
      for (TableColumn& one : c) { one.title = words(); one.width = size(120); }
      table->setColumns(std::move(c));
    };
    columns();
    table->setNumRows(30);
    table->getCellText = [table](int r, int c) { expect(r >= 0 && r < table->numRows() && c >= 0, "a cell that is drawn exists"); return "cell " + std::to_string(r * 7 + c); };
    table->onSortChanged = [this](int, bool) { busy(); };
    table->onSelectionChange = [this](int) { busy(); };
    table->onRowChosen = [this, table](int r) { expect(r >= 0 && r < table->numRows(), "a chosen table row exists"); busy(); };
    meddle.push_back(columns);
    meddle.push_back([table] { table->setNumRows(upTo(80) - 5); table->setRowHeight(size(40)); table->setHeaderHeight(size(40)); table->setScrollPosition(number() * 300.0f); });

    auto* tree = add<TreeView>(&root);
    tree->setRoot(nodes.get());
    tree->onNeedChildren = [](TreeNode& n) { for (int i = upTo(4); i > 0; --i) n.addChild(words(), "", oneIn(3)); };
    tree->onSelectionChange = [this](TreeNode* n) { if (n) expect(n->text.size() < 100, "a selected node is there to be read"); busy(); };
    tree->onItemChosen = [this](TreeNode* n) { if (n) expect(n->text.size() < 100, "a chosen node is there to be read"); busy(); };
    meddle.push_back([this, tree] {
      tree->setRoot(nullptr);
      nodes->clearChildren();
      for (int i = upTo(12); i > 0; --i) nodes->addChild(words(), "", oneIn(2));
      tree->setRoot(nodes.get());
    });
    meddle.push_back([tree] { tree->setRowHeight(size(40)); tree->setIndent(size(30)); tree->setScrollPosition(number() * 200.0f); tree->setOpen(tree->nodeAtRow(upTo(9)), oneIn(2)); });

    auto* files = add<FileBrowser>(&root);
    files->setRootPath(someFiles());
    files->onSelectionChange = [this](const std::string&) { busy(); };
    files->onFileChosen = [files](const std::string& path) { files->refresh(); expect(!path.empty(), "a chosen file has a name, still"); };
    meddle.push_back([files] { if (oneIn(8)) files->refresh(); if (oneIn(8)) files->setDirectoriesOnly(oneIn(2)); files->selectPath(files->selectedPath()); });

    auto* text = add<TextEditor>(&root);
    text->onTextChange = [this](const std::string&) { busy(); };
    text->onReturn = [this](const std::string&) { busy(); };
    text->onFocusLost = [this](const std::string&) { busy(); };
    settled.push_back([text] { expect(text->selectionStart() <= text->selectionEnd() && text->caretPosition() >= 0, "a selection is the right way round"); });
    meddle.push_back([text] { text->setText(words(), oneIn(2)); text->setMaxLength(upTo(20) - 2); text->setAllowedCharacters(oneIn(3) ? "0123456789.-" : ""); text->setReadOnly(oneIn(5)); });

    auto* box = add<ValueBox>(&root);
    box->onTextEntered = [this](const std::string&) { busy(); return oneIn(2); };
    meddle.push_back([box] { box->setText(words()); if (oneIn(3)) box->beginEditing(); if (oneIn(3)) box->cancel(); box->setEditable(!oneIn(5)); });

    auto* keys = add<MidiKeyboard>(&root);
    auto sounding = std::make_shared<std::map<int, int>>();
    keys->onNoteOn = [this, sounding](int n, float v) { expect(n >= 0 && n < 128 && v > 0.0f && v <= 1.0f, "a note is a note"); ++(*sounding)[n]; busy(); };
    keys->onNoteOff = [this, sounding](int n) { --(*sounding)[n]; busy(); };
    settled.push_back([sounding] { for (auto& n : *sounding) expect(n.second == 0, "no note is left sounding when nothing is held"); });
    meddle.push_back([keys] { keys->setRange(upTo(140) - 6, upTo(140) - 6); keys->setNoteHeld(upTo(140) - 6, oneIn(2)); });

    auto* view = add<Viewport>(&root);
    auto* inside = add<Widget>(&root);
    add<Slider>(inside)->onValueChange = [this](float) { busy(); };
    inside->setSize(500, 400);
    view->setViewedComponent(inside);
    meddle.push_back([view, inside] { inside->setSize(size(900), size(900)); view->contentResized(); view->setViewPosition(number() * 500, number() * 500); view->scrollToShow({real(0, 500), real(0, 500), size(50), size(50)}); });
    meddle.push_back([view, inside] { view->setViewedComponent(oneIn(3) ? nullptr : inside); });

    auto* tabs = add<TabbedComponent>(&root);
    for (int i = 0; i < 3; ++i) tabs->addTab(words(), oneIn(4) ? nullptr : add<Slider>(&root));
    tabs->onTabChanged = [this](int) { busy(); };
    meddle.push_back([tabs] { tabs->setCurrentTab(upTo(6) - 1); });

    auto* sections = add<ConcertinaPanel>(&root);
    for (int i = 0; i < 4; ++i) sections->addSection(words(), add<Button>(&root, "in here"), size(60), oneIn(2));
    sections->onSectionToggled = [this](int, bool) { busy(); };
    meddle.push_back([this, sections] { sections->setMaximumOpen(upTo(5) - 1); sections->setSectionOpen(upTo(6) - 1, oneIn(2), oneIn(2), clock); sections->setHeaderHeight(size(40)); });

    for (int i = 0; i < 3; ++i) layout.setItemLayout(i, i == 1 ? 6.0 : real(0, 50), i == 1 ? 6.0 : -1.0, i == 1 ? 6.0 : -0.5);
    auto* splitter = add<StretchableLayoutResizerBar>(&root, &layout, 1, oneIn(2));
    splitter->onMoved = [this] { layout.layOut((double) size(400)); busy(); };
    meddle.push_back([this] { layout.setBoundaryPosition(1, (double) number() * 300.0, (double) size(400)); });

    auto* corner = add<ResizableCorner>(&root);
    auto* border = add<ResizableBorder>(&root);
    border->constrainer.setSizeLimits(50, 40, 900, 700);
    corner->onResize = [this, corner](float w, float h) { expect(std::isfinite(w) && std::isfinite(h), "a window has a size"); corner->setCurrentSize(w, h); busy(); };
    border->onResize = [this, border](float, float, float w, float h) { expect(w >= 50 && h >= 40, "a window is no smaller than it may be"); border->setCurrentSize(w, h); busy(); };

    auto* lasso = add<LassoComponent>(&root);
    lasso->onLassoChanged = [this](const Rect& r, bool) { expect(r.w >= 0.0f && r.h >= 0.0f, "a lasso has an inside"); busy(); };
    lasso->onLassoEnded = [this] { busy(); };

    auto* scopeView = add<AudioVisualiser>(&root);
    auto* wave = add<WaveformView>(&root);
    std::vector<float> sound(3000);
    for (float& v : sound) v = real(-1, 1);
    const float* one[] = {sound.data()};
    thumbnail.build(one, 1, sound.size(), 200);
    wave->onClick = [this](float p) { expect(p >= 0.0f && p <= 1.0f, "a click on a waveform is in it"); busy(); };
    wave->onSelectionChange = [this](float a, float b) { expect(a >= 0.0f && b <= 1.0f && a <= b, "a selection of sound is the right way round"); busy(); };
    meddle.push_back([this, scopeView, wave] { scopeView->setBuffer(oneIn(3) ? nullptr : &scope); wave->setThumbnail(oneIn(3) ? nullptr : &thumbnail); wave->setPlayhead(number()); wave->setSelection(number(), number()); });

    auto* meter = add<LevelMeter>(&root);
    meddle.push_back([this, meter] {
      switch (upTo(5)) {
        case 0: meter->setNumChannels(upTo(20)); break;
        case 1: meter->setVertical(oneIn(2)); break;
        case 2: meter->setPeakHold(number()); break;
        case 3: meter->setRange(number(), number()); break;
        default: meter->setLevel(upTo(18), number()); meter->update(oneIn(5) ? number() : 0.03); break;
      }
    });

    // And the whole window in another look, for a while.
    meddle.push_back([this] {
      if (oneIn(8)) root.setLookAndFeel(oneIn(3) ? nullptr : oneIn(2) ? (LookAndFeel*) &daylight : &classic);
    });

    auto* alert = add<AlertOverlay>(&root);
    meddle.push_back([this, alert] {
      if (!oneIn(15)) return;
      alert->show(words(), words(), std::vector<std::string>((size_t) upTo(4), words()), [this](int) { busy(); });
      alert->setDefaultButton(upTo(5) - 1);
      alert->setCancelButton(upTo(5) - 1);
    });
    auto* call = add<CallOutBox>(&root);
    call->onDismissed = [this] { busy(); };
    auto* content = add<Slider>(&root);
    meddle.push_back([call, content] { if (oneIn(15)) call->show(content, {real(0, 400), real(0, 300), size(50), size(30)}, size(200), size(100)); });
    meddle.push_back([call] { if (oneIn(3)) call->dismiss(); });
    for (int i = 0; i < 9; ++i) {
      if (oneIn(4)) menu.addSeparator();
      else if (oneIn(5)) menu.addSectionHeader(words());
      else menu.addItem(i, words(), !oneIn(4), oneIn(3));
    }
    add<PopupContent>(&root, menu, font)->onDismiss = [this](int) { busy(); };

    // Ones that go, themselves or each other, whatever is going on. Half of them
    // stand on another, which then goes from under them.
    cards.resize(6);
    meddle.push_back([this] {
      for (auto& card : cards) {
        if (card) continue;
        card = std::make_unique<Fragile>();
        card->happened = [this](Fragile*) {
          if (oneIn(6)) cards[(size_t) upTo((int) cards.size())].reset();
          busy();
        };
        card->setWantsKeyboardFocus(true);
        Component* on = oneIn(2) ? cards[(size_t) upTo((int) cards.size())].get() : nullptr;
        if (on == card.get()) on = nullptr;
        (on ? on : (Component*) &root)->addChild(card.get());
        card->setBounds({real(0, on ? 40.0f : 400.0f), real(0, on ? 40.0f : 260.0f), real(20, 120), real(20, 120)});
        if (oneIn(4)) router.setFocus(card.get());
        return;
      }
    });

    settled.push_back([this] { for (auto& card : cards) expect(!card || card->aimed == 0, "what a drag was over is told when it has gone"); });

    // And to any of them: moved, hidden, turned off, brought forward, taken out.
    for (auto& c : all) if (auto* w = dynamic_cast<Widget*>(c.get())) w->setFont(font);
    for (int i = 0; i < 12; ++i) meddle.push_back([this] {
      Component* c = all[(size_t) upTo((int) all.size())].get();
      if (c == nullptr) return;
      switch (upTo(7)) {
        case 0: c->setBounds({real(-20, 400), real(-20, 260), size(200), size(120)}); break;
        case 1: c->setVisible(!c->isVisible()); break;
        case 2: c->toFront(); break;
        case 3: if (c->parent()) c->parent()->moveChildToBack(c); break;
        case 4: if (auto* w = dynamic_cast<Widget*>(c)) w->setEnabled(oneIn(3) ? !w->isEnabled() : true); break;
        case 5: if (c->parent() == &root) { root.removeChild(c); root.addChild(c); } break;
        default: router.setFocus(c); break;
      }
    });
  }

  ~Room() {
    // The window closed, whatever was going on in it.
    for (auto& card : cards) card.reset();
    generic.reset();
    binding.reset();
    bound.reset();
    for (int n : notes) expect(n == 0, "an editor closed with a key down has let go of it");
    for (int n : open) expect(n == 0, "an editor closed in the middle of a drag has ended it");
    while (!all.empty()) {
      const size_t i = (size_t) upTo((int) all.size());
      all.erase(all.begin() + (long) i);
    }
  }

  void check() { for (auto& s : settled) s(); }
};

/** What is deepest at `at`, for a message. */
static std::string whatIsAt(Component& c, Point at) {
  for (int i = c.numChildren() - 1; i >= 0; --i) {
    Component* child = c.child(i);
    if (child->isVisible() && child->bounds().contains(at))
      return whatIsAt(*child, {at.x - child->bounds().x, at.y - child->bounds().y});
  }
  return typeid(c).name();
}

/**
 * The window, drawn a piece at a time as things changed, is the window.
 *
 * Every pixel of it is what painting all of it now would put there. One that is
 * not is a control that changed and did not say so, or one that something
 * beside it was drawn over: it shows when the window is brought back from the
 * task bar, and not before.
 */
static void sameAsWhole(Backing& window, Component& root) {
  window.render();
  const Bitmap& shown = window.bitmap();
  Bitmap whole(shown.width(), shown.height());
  {
    Graphics g(whole);
    g.fillAll(palette::ground());
    g.addTransform(Transform::scaling(window.scale(), window.scale()));
    root.paintTree(g);
  }
  if (std::memcmp(whole.data(), shown.data(), whole.sizeInBytes()) == 0) return expect(true, "");
  size_t at = 0;
  while (whole.data()[at] == shown.data()[at]) ++at;
  const int x = (int) (at / 4) % whole.width(), y = (int) (at / 4) / whole.width();
  const std::string what = "a window drawn as it changed is not the window: " +
                           whatIsAt(root, window.toLogical(x, y));
  expect(false, what.c_str());
}

int main(int argc, char** argv) {
  const uint32_t seed = argc > 1 ? (uint32_t) std::strtoul(argv[1], nullptr, 10) : 1;
  const int steps = argc > 2 ? std::atoi(argv[2]) : 60000;
  const bool say = argc > 3;
  std::printf("── every widget, and somebody who will not leave it alone (seed %u) ──\n", seed);

  Font font;
  if (std::shared_ptr<Typeface> face = systemTypeface()) font = Font(face, 13.0f);
  Bitmap page(480, 320);
  static const int codes[] = {KeyPress::Backspace, KeyPress::Tab, KeyPress::Return, KeyPress::Escape, KeyPress::Delete, KeyPress::Left, KeyPress::Right,
                              KeyPress::Up, KeyPress::Down, KeyPress::Home, KeyPress::End, KeyPress::PageUp, KeyPress::PageDown};

  Backing window;
  std::unique_ptr<Room> room;
  TooltipManager tips;
  Point at{100, 100};
  bool down = false;
  for (int i = 0; i < steps; ++i) {
    // Said again for every room, so that one that fails can be asked for alone.
    if (i % 2500 == 0) {
      tips.clear();
      window.setContent(nullptr);
      room.reset();
      g_seed = seed * 7919u + (uint32_t) (i / 2500) * 104729u + 1u;
      if (say) std::printf("  room %d\n", i / 2500);
      room = std::make_unique<Room>(font);
      window.setContent(&room->root);
      static const float scales[] = {1.0f, 1.25f, 1.5f, 2.0f};
      window.setScale(scales[upTo(4)]);
      window.setDeviceSize(Backing::toDevice(480.0f, window.scale()), Backing::toDevice(320.0f, window.scale()));
      down = false;
    }
    MouseRouter& r = room->router;
    const bool shift = oneIn(6), ctrl = oneIn(6), alt = oneIn(12);
    if (!down || oneIn(3)) at = oneIn(12) ? Point{real(-300, 900), real(-300, 700)} : Point{real(0, 480), real(0, 320)};
    else at = {at.x + real(-25, 25), at.y + real(-25, 25)};
    switch (upTo(12)) {
      case 0: case 1:
        // Now and then without the release having been heard, which is what a
        // second button or a lost window message is.
        if (!down || oneIn(10)) { r.mouseDown(at, oneIn(4) ? 2 : 1, shift, ctrl, alt); down = true; }
        break;
      case 2: case 3: r.mouseUp(at, shift, ctrl, alt); down = false; break;
      case 4: case 5: case 6: r.mouseMove(at, shift, ctrl, alt); break;
      case 7: r.mouseWheel(at, oneIn(2) ? real(-3, 3) : (oneIn(2) ? 1.0f : -1.0f), shift, ctrl, alt); break;
      case 8: case 9: {
        KeyPress k;
        if (oneIn(2)) k.keyCode = codes[upTo(13)];
        else k.character = oneIn(5) ? rnd() % 0x120000u : 32u + rnd() % 95u;
        // Not copy, cut or paste: the clipboard is that of whoever runs this.
        const uint32_t letter = k.character | 0x20u;
        k.shiftDown = shift; k.ctrlDown = ctrl && letter != 'v' && letter != 'c' && letter != 'x'; k.altDown = alt;
        if (k.keyCode == KeyPress::Tab) r.focusNext(shift);
        else r.keyPressed(k);
        break;
      }
      case 10:
        switch (upTo(4)) {
          case 0: r.mouseDown(at, 1, shift, ctrl, alt, true); break;
          case 1: r.mouseExitWindow(); break;
          case 2: r.fileDragMove({"a.wav"}, at); break;
          default: r.filesDropped({"a.wav"}, at); break;
        }
        break;
      default:
        room->meddle[(size_t) upTo((int) room->meddle.size())]();
        break;
    }
    room->clock += 0.016;
    tips.update(r.hovered(), at, room->clock);
    room->generic->tickAnimations(room->clock);
    for (auto& c : room->all) if (auto* p = dynamic_cast<ConcertinaPanel*>(c.get())) p->tick(room->clock);
    if (oneIn(40)) {
      Graphics g(page);
      room->root.paintTree(g);
    }
    if (oneIn(40)) window.render();
    if (oneIn(20)) sameAsWhole(window, room->root);
    if (oneIn(40)) for (auto& c : room->all) { const AccessibleInfo info = c->accessibleInfo(); expect(!info.hasRange || std::isfinite(info.currentValue), "a reader is told a number"); }
    if (!down) room->check();
  }
  tips.clear();
  window.setContent(nullptr);
  room.reset();
  std::printf("%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
