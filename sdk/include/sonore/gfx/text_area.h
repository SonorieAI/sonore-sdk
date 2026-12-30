// SPDX-License-Identifier: Apache-2.0
//
// A text field of several lines.
//
// ── Why a second class ──────────────────────────────────────────────────────
//
// text_editor.h keeps to one line and says why: up and down between lines, a
// vertical scroll and a selection that spans lines make a different object,
// and one class pretending to be both does neither job well. This is the
// other object -- the notes a user keeps with a preset, a patch's
// description, a comment saved with a session.
//
// Lines wrap where Font::wrapText wraps them, at the breaks Unicode's line
// breaking algorithm allows, and break where the text has a line break. The
// text is kept as UTF-32 for the reason TextEditor keeps it so: every caret
// operation is on characters. Line breaks are stored as LF whatever the
// clipboard or setText brought -- CR LF and a lone CR become one LF, and so
// do VT, FF, NEL and the line and paragraph separators -- so a caret never
// stands between the two halves of a Windows line ending, and every break a
// line can end at is one a triple click and Return agree on.
//
// An input method's composition is shown and laid out as TextEditor's is (see
// text_editor.h): every path that lays lines out or places the caret reads the
// SHOWN text -- the value with the composition in it -- and every path that
// edits commits the composition first.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "clipboard.h"
#include "text_input.h"
#include "widgets.h"

namespace sonore {
namespace gfx {

/**
 * An editable text field of several wrapped lines, where Return is a new
 * line; TextEditor is the single-line one. See the file comment for why they
 * are two classes and how line breaks are stored.
 *
 * Text goes in and out as UTF-8 (setText, getText); every break comes back as
 * LF. setText does not notify unless asked. With no Return to commit a value,
 * onFocusLost is where a typed value is taken, and onTextChange fires on
 * every keystroke. Message thread only.
 */
class TextArea : public Widget, public TextInputTarget {
public:
  /** Empty and focusable, with an I-beam cursor. */
  TextArea() {
    setWantsKeyboardFocus(true);
    setCursor(MouseCursor::Text);
  }

  /** Fired on every change, including each typed character. */
  std::function<void(const std::string&)> onTextChange;
  /** Fired when the field loses focus: where a value typed into it is
   *  committed, there being no Return to commit it with -- Return is a new
   *  line here. */
  std::function<void(const std::string&)> onFocusLost;

  /** Replace the text with `utf8`, the caret after it and nothing selected; a
   *  CR LF or a lone CR is stored as LF, and a composition in progress is
   *  dropped. onTextChange fires only when `notify` is true. */
  void setText(const std::string& utf8, bool notify = false) {
    clearComposition();
    text_ = decode(utf8);
    caret_ = anchor_ = (int) text_.size();
    desiredX_ = -1.0f;
    ++version_;
    dragUnit_ = 1;
    scrollToCaret();
    repaint();
    history_.textSet(text_);
    if (notify && onTextChange) onTextChange(getText());
  }

  /** The text as UTF-8, every line break as LF. */
  std::string getText() const { return encode(text_.begin(), text_.end()); }
  /** Whether there is no text (a composition in progress does not count). */
  bool isEmpty() const { return text_.empty(); }

  AccessibleInfo accessibleInfo() const override {
    AccessibleInfo info = baseInfo(AccessibleRole::TextField);
    info.value = getText();
    if (info.name.empty()) info.name = placeholder_;
    info.valueSettable = isEnabled() && !readOnly_;
    return info;
  }

  /** A reader typing the whole value, through the paste rules. */
  bool setAccessibleText(const std::string& utf8) override {
    if (!isEnabled() || readOnly_) return false;
    detail::DeletionWatch here(this); // the commit calls onTextChange, which may delete the field
    commitComposition();
    if (here.deleted) return true;
    return replaceInputRange(0, text_.size(), decode(utf8));
  }

  // ── TextInputTarget ──────────────────────────────────────────────────────

  TextInputTarget* textInputTarget() override { return this; }
  const std::vector<uint32_t>& inputText() const override { return text_; }
  size_t inputSelectionStart() const override { return (size_t) selectionStart(); }
  size_t inputSelectionEnd() const override { return (size_t) selectionEnd(); }
  bool isInputReadOnly() const override { return readOnly_ || !isEnabled(); }

  void setInputSelection(size_t start, size_t end) override {
    anchor_ = (int) (std::min)(start, text_.size());
    caret_ = (int) (std::min)(end, text_.size());
    desiredX_ = -1.0f;
    atLineEnd_ = false;
    scrollToCaret();
    repaint();
  }

  /** The paste rules: line breaks kept as LF, a tab as a space, other
   *  control characters dropped, the length limit applied. */
  bool replaceInputRange(size_t start, size_t end, const std::vector<uint32_t>& with) override {
    if (isInputReadOnly()) return false;
    start = (std::min)(start, text_.size());
    end = (std::max)(start, (std::min)(end, text_.size()));
    const bool erased = end > start;
    text_.erase(text_.begin() + (std::ptrdiff_t) start, text_.begin() + (std::ptrdiff_t) end);
    caret_ = anchor_ = (int) start;
    if (insertAtCaret(accepted(with)) || erased) changed();
    return true;
  }

  Rect inputCharacterBounds(size_t index) const override {
    const std::vector<Line>& all = lines();
    const std::vector<uint32_t>& text = shown();
    index = (std::min)(index, text.size());
    const size_t k = lineOf((int) index);
    const Line& line = all[k];
    const Rect inner = innerBounds();
    if (index >= line.begin && index < line.end) {
      const CharacterLayout& chars = layoutOf(k);
      const size_t at = index - line.begin;
      if (at < chars.size()) {
        const float left = (std::min)(chars.left[at], chars.right[at]);
        const float right = (std::max)(chars.left[at], chars.right[at]);
        return Rect(inner.x + left, lineTop(k), right - left, lineHeight());
      }
    }
    // Past what the line draws -- a hanging space, a break, the end -- where a
    // caret there would stand.
    return Rect(inner.x + caretXOn(k, (int) index), lineTop(k), 0.0f, lineHeight());
  }

  size_t inputIndexAt(Point local) const override { return (size_t) indexAt(local, nullptr); }

  /** Shown greyed while the field is empty and has no focus. */
  void setPlaceholder(const std::string& utf8) {
    placeholder_ = utf8;
    repaint();
  }

  /** In characters, a line break counting as one; 0 means no limit. */
  void setMaxLength(int chars) { maxLength_ = chars; }

  /** A read-only area can still be focused, selected and copied from, but not
   *  changed by typing, pasting or an input method. */
  void setReadOnly(bool readOnly) {
    readOnly_ = readOnly;
    repaint();
  }
  /** Whether setReadOnly(true) is in force. */
  bool isReadOnly() const { return readOnly_; }

  /** The caret as a 0-based code point index, a line break counting as one. */
  int caretPosition() const { return caret_; }
  /** How far the text is scrolled up, in pixels: zero whenever it fits. */
  float scrollOffset() const { return scrollY_; }
  /** How many lines the text makes at the field's width. */
  int numLines() const { return (int) lines().size(); }
  /** The line the caret is on, from 0. */
  int caretLine() const { return (int) caretLineIndex(); }

  bool caretBounds(Rect* out) const override {
    if (!out) return false;
    const size_t k = caretLineIndex();
    const Rect inner = innerBounds();
    *out = Rect(inner.x + caretXOn(k, shownCaret()), lineTop(k), 1.0f, lineHeight());
    return true;
  }

  /** Whether a range is selected rather than just a caret. */
  bool hasSelection() const { return caret_ != anchor_; }
  /** The selection's first code point index; the caret when none is selected. */
  int selectionStart() const { return (std::min)(caret_, anchor_); }
  /** One past the selection's last code point; the caret when none is
   *  selected. */
  int selectionEnd() const { return (std::max)(caret_, anchor_); }

  /** Select the whole text, the caret at its end. No callback. */
  void selectAll() {
    anchor_ = 0;
    caret_ = (int) text_.size();
    desiredX_ = -1.0f;
    repaint();
  }

  /** The selected text, line breaks as LF, or empty. */
  std::string selectedText() const {
    return encode(text_.begin() + selectionStart(), text_.begin() + selectionEnd());
  }

  /** Copies the selection, not the whole field. */
  bool copyToClipboard() const {
    if (!hasSelection()) return false;
    return Clipboard::setText(selectedText());
  }

  /** Paste, replacing the selection: line breaks kept, as LF; a tab as a
   *  space, which is what a field without tab stops can show; other
   *  control characters dropped; no more than the length limit allows. */
  bool pasteFromClipboard() {
    if (readOnly_) return false;
    std::string incoming;
    if (!Clipboard::getText(&incoming) || incoming.empty()) return false;
    const std::vector<uint32_t> pasted = accepted(decode(incoming));
    if (pasted.empty()) return false;
    const bool replaced = hasSelection();
    if (replaced) eraseSelection();
    const bool any = insertAtCaret(pasted);
    if (any || replaced) changed();
    return any;
  }

  // ── Undo ─────────────────────────────────────────────────────────────────

  /** Take back the last edit the user made, or the last word typed, and put
   *  the caret there; Ctrl+Z. setText with another text clears what can be
   *  undone. Reported by onTextChange. False when there is nothing to take
   *  back or the field is read-only. */
  bool undo() { return stepHistory(true); }
  /** Put back what undo() took; Ctrl+Shift+Z or Ctrl+Y. */
  bool redo() { return stepHistory(false); }
  /** Whether undo() has an edit to take back. */
  bool canUndo() const { return history_.canUndo(); }
  /** Whether redo() has an edit to put back. */
  bool canRedo() const { return history_.canRedo(); }

  // ── Keyboard ─────────────────────────────────────────────────────────────

  bool keyPressed(const KeyPress& pressed) override {
    if (!isEnabled()) return false;
    const KeyPress key = detail::textFieldKey(pressed);
    // A key that reaches the field mid-composition commits it first.
    detail::DeletionWatch alive(this); // the commit calls onTextChange, which may delete the field
    commitComposition();
    if (alive.deleted) return true;
    const size_t line = caretLineIndex();
    switch (key.keyCode) {
      case KeyPress::Left:
        if (hasSelection() && !key.shiftDown && !key.ctrlDown) collapse(true);
        else moveTo((int) (key.ctrlDown ? previousWord(caret_) : previousStop(caret_)), key.shiftDown);
        return true;
      case KeyPress::Right:
        if (hasSelection() && !key.shiftDown && !key.ctrlDown) collapse(false);
        else moveTo((int) (key.ctrlDown ? nextWord(caret_) : nextStop(caret_)), key.shiftDown);
        return true;
      case KeyPress::Up:
        moveVertically((int) line - 1, key.shiftDown);
        return true;
      case KeyPress::Down:
        moveVertically((int) line + 1, key.shiftDown);
        return true;
      case KeyPress::PageUp:
        moveVertically((int) line - linesPerPage(), key.shiftDown);
        return true;
      case KeyPress::PageDown:
        moveVertically((int) line + linesPerPage(), key.shiftDown);
        return true;
      case KeyPress::Home:
        moveTo(key.ctrlDown ? 0 : (int) lines()[line].begin, key.shiftDown);
        return true;
      case KeyPress::End: {
        // The text's end on its last line; before a line break, after any
        // spaces in front of it; where a line wraps, after what it draws --
        // and the end of THIS line, though a line wrapped with nothing
        // hanging ends at the index the next begins at.
        const std::vector<Line>& all = lines();
        int to = (int) text_.size();
        bool wrapped = false;
        if (!key.ctrlDown && line + 1 < all.size()) {
          const Line& here = all[line];
          const bool broken = here.next > here.end && text_[here.next - 1] == '\n';
          to = broken ? (int) here.next - 1 : (int) here.end;
          wrapped = !broken && softEnd(line);
        }
        moveTo(to, key.shiftDown);
        atLineEnd_ = wrapped;
        return true;
      }
      case KeyPress::Backspace:
        if (readOnly_) return true;
        if (hasSelection()) eraseSelection();
        else if (caret_ > 0) {
          // One character back, so a mark typed by mistake goes alone -- but
          // an emoji goes whole, as in TextEditor.
          int from = caret_ - 1;
          const int start = (int) previousStop(caret_);
          for (int i = start; i < caret_; ++i)
            if (detail::shaping::isEmojiPart(text_[(size_t) i])) from = start;
          if (key.ctrlDown) from = (int) previousWord(caret_);
          text_.erase(text_.begin() + from, text_.begin() + caret_);
          caret_ = anchor_ = from;
        } else return true; // nothing before the caret, so nothing changed
        changed();
        return true;
      case KeyPress::Delete:
        if (readOnly_) return true;
        if (hasSelection()) eraseSelection();
        // Forward, a whole cluster goes, or the line break.
        else if (caret_ < (int) text_.size())
          text_.erase(text_.begin() + caret_,
                      text_.begin() + (std::ptrdiff_t) (key.ctrlDown ? nextWord(caret_) : nextStop(caret_)));
        else return true;
        changed();
        return true;
      case KeyPress::Return:
        if (readOnly_) return true;
        insert('\n');
        return true;
      case KeyPress::Escape:
      case KeyPress::Tab:
        // Neither is the field's: Escape closes what is around it, Tab moves
        // the focus on.
        return false;
      default:
        break;
    }
    // Not with Alt as well, which types a character: as in TextEditor.
    if (key.ctrlDown && !key.altDown) {
      switch (key.character) {
        case 'a':
        case 'A':
          selectAll();
          return true;
        case 'c':
        case 'C':
          copyToClipboard();
          return true;
        case 'x':
        case 'X':
          if (!readOnly_ && copyToClipboard()) {
            eraseSelection();
            changed();
          }
          return true;
        case 'v':
        case 'V':
          if (!readOnly_) pasteFromClipboard();
          return true;
        case 'z':
        case 'Z':
        case 'y':
        case 'Y': {
          // With nothing of the field's own to undo, or redo, the key is the
          // editor's or the host's, as it was; after a last step back it is
          // still the field's, or one press too many undid a knob.
          if (readOnly_ || !(canUndo() || canRedo())) return false;
          const bool forward = key.shiftDown || key.character == 'y' || key.character == 'Y';
          stepHistory(!forward);
          return true;
        }
        default:
          break;
      }
    }
    if (key.ctrlDown || key.altDown) return false;
    if (!key.isCharacter() || readOnly_) return false;
    // The CR that follows Return as a character on Windows is refused here
    // with the other control characters, C1's among them: Return above made
    // the line break. So is what no character is: a surrogate, or past
    // U+10FFFF.
    const uint32_t c = key.character;
    if (c < 0x20 || (c >= 0x7f && c < 0xa0) || (c >= 0xD800 && c <= 0xDFFF) || c > 0x10FFFF) return false;
    insert(lineBreakAsLf(c));
    return true;
  }

  void focusGained() override { repaint(); }

  void focusLost() override {
    detail::DeletionWatch here(this); // the commit calls onTextChange, which may delete the field
    commitComposition();
    if (here.deleted) return;
    // The handler last, as TextEditor's is: it is the owner's code, and
    // committing a note or a description may close the panel this area is
    // in -- the repaint after it was a write into the deleted area.
    repaint();
    if (onFocusLost) onFocusLost(getText());
  }

  // ── Mouse ────────────────────────────────────────────────────────────────

  void mouseDown(const MouseEvent& e) override {
    if (!isEnabled()) return;
    detail::DeletionWatch here(this); // the commit calls onTextChange, which may delete the field
    commitComposition();
    if (here.deleted) return;
    history_.endRun();
    bool atEnd = false;
    const int at = indexAt(e.position, &atEnd);
    desiredX_ = -1.0f;
    atLineEnd_ = false;
    dragUnit_ = (std::max)(1, (std::min)(3, e.clickCount));
    if (dragUnit_ > 1) {
      unitAt(at, &unitFrom_, &unitTo_);
      anchor_ = unitFrom_;
      caret_ = unitTo_;
    } else {
      caret_ = at;
      atLineEnd_ = atEnd;
      if (!e.shiftDown) anchor_ = at;
    }
    scrollToCaret();
    repaint();
  }

  void mouseDrag(const MouseEvent& e) override {
    if (!isEnabled()) return;
    bool atEnd = false;
    const int at = indexAt(e.position, &atEnd);
    if (dragUnit_ > 1) {
      // After a double click a word at a time, after a triple one a
      // paragraph, and never less than the one clicked: the hand is not still
      // between the press and the release, and the least movement cut the
      // word down to where the pointer was.
      int from = 0, to = 0;
      unitAt(at, &from, &to);
      const int size = (int) text_.size();
      const bool back = at < unitFrom_;
      anchor_ = (std::min)(back ? unitTo_ : unitFrom_, size);
      caret_ = (std::min)(back ? from : (std::max)(to, unitTo_), size);
      atLineEnd_ = false;
      desiredX_ = -1.0f;
      scrollToCaret();
      repaint();
      return;
    }
    if (at == caret_ && atEnd == atLineEnd_) return;
    caret_ = at;
    atLineEnd_ = atEnd;
    desiredX_ = -1.0f;
    scrollToCaret();
    repaint();
  }

  bool mouseWheel(const MouseEvent&, float delta) override {
    const float before = scrollY_;
    scrollY_ = clampScroll(scrollY_ - delta * kWheelStep);
    if (scrollY_ == before) return false; // nothing to scroll: the parent's turn
    repaint();
    return true;
  }

  // ── Painting ─────────────────────────────────────────────────────────────

  void paint(Graphics& g) override {
    LookAndFeel& lf = lookAndFeel();
    const Rect area = localBounds();
    lf.drawTextEditorBackground(g, area, hasKeyboardFocus(), isEnabled());
    const Rect inner = innerBounds();
    if (inner.isEmpty()) return;
    Graphics::ScopedState clip(g);
    g.clipTo(inner);

    const float lh = lineHeight();
    if (shown().empty() && !hasKeyboardFocus() && !placeholder_.empty()) {
      g.setColour(lf.dimText());
      font().drawWrapped(g, placeholder_, inner, Justify::Left);
      return;
    }

    const std::vector<Line>& all = lines();
    const size_t first = (size_t) (std::max)(0.0f, std::floor(scrollY_ / lh));
    const size_t last = (std::min)(all.size(), (size_t) std::ceil((scrollY_ + inner.h) / lh) + 1);
    const TextComposition& composing = composition();
    // No selection is drawn while composing: the composition replaced it.
    const int s = composing.isActive() ? 0 : selectionStart();
    const int e = composing.isActive() ? 0 : selectionEnd();
    for (size_t k = first; k < last; ++k) {
      const Line& line = all[k];
      const float top = lineTop(k);
      if (s < e && s < (int) line.next && e > (int) line.begin) {
        const CharacterLayout& chars = layoutOf(k);
        std::vector<std::pair<float, float>> spans;
        for (int i = (std::max)(s, (int) line.begin); i < (std::min)(e, (int) line.end); ++i) {
          const size_t at = (size_t) i - line.begin;
          if (at < chars.size()) spans.push_back({chars.left[at], chars.right[at]});
        }
        // The line's break or its hanging spaces selected: a sliver past its
        // end, so a selection running on to the next line shows that it does.
        if (e > (int) line.end && line.next > line.end) spans.push_back({chars.width, chars.width + lh * 0.3f});
        std::sort(spans.begin(), spans.end());
        for (size_t a = 0; a < spans.size();) {
          float x0 = spans[a].first, x1 = spans[a].second;
          size_t b = a + 1;
          while (b < spans.size() && spans[b].first <= x1 + 0.01f) x1 = (std::max)(x1, spans[b++].second);
          lf.drawTextEditorSelection(g, Rect(inner.x + x0, top, x1 - x0, lh));
          a = b;
        }
      }
    }
    g.setColour(isEnabled() ? lf.text() : lf.dimText());
    for (size_t k = first; k < last; ++k)
      if (!lineText(k).empty())
        font().draw(g, lineText(k), inner.x, lineTop(k) + baselineOffset(), all[k].direction);
    // The composition, underlined character by character -- it may wrap --
    // with the clause being converted heavier.
    if (composing.isActive()) {
      const size_t from = (size_t) selectionStart();
      for (size_t i = 0; i < composing.text.size(); ++i) {
        const Rect box = inputCharacterBounds(from + i);
        const bool clause = i >= composing.clauseStart && i < composing.clauseEnd;
        const float y = (std::min)(box.y + baselineOffset() + 2.0f, box.bottom() - 2.0f);
        g.fillRect(Rect(box.x, y, (std::max)(box.w, 1.0f), clause ? 2.0f : 1.0f));
      }
    }
    // Not while a clause is being converted: the clause is where the input
    // method is.
    const bool converting = composing.isActive() && composing.clauseEnd > composing.clauseStart;
    if (hasKeyboardFocus() && !readOnly_ && !converting) {
      const size_t k = caretLineIndex();
      lf.drawTextEditorCaret(g, Rect(inner.x + caretXOn(k, shownCaret()), lineTop(k) + 1.0f, 1.0f, lh - 2.0f));
    }
  }

  void resized() override { scrollToCaret(); }

  /** The inset of the text from the left and right edges, logical pixels (4 at
   *  the top and bottom). */
  static constexpr float kPadding = 6.0f;
  /** Logical pixels scrolled per wheel notch. */
  static constexpr float kWheelStep = 48.0f;

protected:
  void compositionChanged() override {
    // The lines are laid out from the shown text, which just changed.
    ++version_;
    scrollToCaret();
    repaint();
  }

private:
  /** The value with any composition in it: what the lines are made of. The
   *  value itself while nothing is being composed, so nothing is copied. */
  const std::vector<uint32_t>& shown() const {
    if (!composition().isActive()) return text_;
    if (!shownValid_ || shownVersion_ != version_) {
      shown_ = TextInputSession::shownText(*this);
      shownVersion_ = version_;
      shownValid_ = true;
    }
    return shown_;
  }

  int shownCaret() const { return (int) TextInputSession::shownCaret(*this, (size_t) caret_); }

  /** A line of the wrapped text, in characters: where it begins, where what
   *  it draws ends -- before the spaces and the break it ends with -- and
   *  where the next begins. */
  struct Line {
    size_t begin = 0, end = 0, next = 0;
    BidiDirection direction = BidiDirection::Auto; // its paragraph's
  };

  Rect innerBounds() const { return localBounds().reduced(kPadding, 4.0f); }
  float lineHeight() const {
    const float lh = font().lineHeight();
    return lh > 0.0f ? lh : 16.0f;
  }
  float baselineOffset() const { return (lineHeight() - font().ascent() - font().descent()) * 0.5f + font().ascent(); }
  float lineTop(size_t k) const { return innerBounds().y + (float) k * lineHeight() - scrollY_; }
  int linesPerPage() const { return (std::max)(1, (int) (innerBounds().h / lineHeight())); }

  /** The lines at the field's width, made again only when the text, the
   *  width or the font has changed since. */
  const std::vector<Line>& lines() const {
    const Font& f = font();
    const float width = innerBounds().w;
    if (built_ && builtVersion_ == version_ && builtWidth_ == width && builtFace_ == f.typeface().get() &&
        builtHeight_ == f.height())
      return lines_;
    built_ = true;
    builtVersion_ = version_;
    builtWidth_ = width;
    builtFace_ = f.typeface().get();
    builtHeight_ = f.height();
    lines_.clear();
    const std::vector<uint32_t>& text = shown();
    const size_t n = text.size();
    for (const Font::WrappedLine& l : f.wrapLines(encode(text.begin(), text.end()), (std::max)(width, 1.0f)))
      lines_.push_back({l.begin, l.end, l.next, l.direction});
    if (lines_.empty()) lines_.push_back({0, 0, 0});
    // Text that ends with a line break has an empty line after it, where the
    // caret goes.
    if (n > 0 && text[n - 1] == '\n') lines_.push_back({n, n, n});
    texts_.assign(lines_.size(), std::string());
    layouts_.assign(lines_.size(), CharacterLayout());
    laidOut_.assign(lines_.size(), 0);
    return lines_;
  }

  const std::string& lineText(size_t k) const {
    const Line& line = lines()[k];
    if (!laidOut_[k]) {
      texts_[k] = encode(shown().begin() + (long) line.begin, shown().begin() + (long) line.end);
      layouts_[k] = font().layoutCharacters(texts_[k], line.direction);
      laidOut_[k] = 1;
    }
    return texts_[k];
  }

  const CharacterLayout& layoutOf(size_t k) const {
    lineText(k);
    return layouts_[k];
  }

  /** The line a caret index is on: the last that begins at or before it. */
  size_t lineOf(int index) const {
    const std::vector<Line>& all = lines();
    size_t lo = 0, hi = all.size();
    while (hi - lo > 1) {
      const size_t mid = (lo + hi) / 2;
      if ((int) all[mid].begin <= index) lo = mid;
      else hi = mid;
    }
    return lo;
  }

  /** Whether line k wraps with nothing hanging at its end: its end is then
   *  the index the next line begins at, and a caret there may be on either. */
  bool softEnd(size_t k) const {
    const std::vector<Line>& all = lines();
    return k + 1 < all.size() && all[k].end == all[k].next;
  }

  /** The line the caret is on: the next line's start, unless End, a click or
   *  a move up or down put it at the end of a line that wraps there. */
  size_t caretLineIndex() const {
    const int caret = shownCaret();
    const size_t k = lineOf(caret);
    if (atLineEnd_ && k > 0 && softEnd(k - 1) && lines()[k - 1].next == (size_t) caret) return k - 1;
    return k;
  }

  float spaceWidth() const { return font().stringWidth(" "); }

  /** The caret's x before character `index` on line k: on what the line
   *  draws, or past it, in its hanging spaces -- a space's width each, kept
   *  inside the field. A right-to-left line ends at the field's left edge,
   *  with no room past it, so the caret stays there. */
  float caretXOn(size_t k, int index) const {
    const Line& line = lines()[k];
    const CharacterLayout& chars = layoutOf(k);
    const size_t at = (size_t) (std::max)(index, (int) line.begin);
    if (at <= line.end) return chars.caretX(at - line.begin);
    if (line.direction == BidiDirection::RightToLeft) return 0.0f;
    float x = chars.width;
    const float space = spaceWidth();
    const std::vector<uint32_t>& text = shown();
    for (size_t i = line.end; i < at && i < text.size(); ++i)
      if (text[i] == ' ') x += space;
    return (std::min)(x, (std::max)(chars.width, innerBounds().w - 1.0f));
  }

  /** The caret index nearest x on line k: on what it draws, or in its
   *  hanging spaces past it, never on the next line. `atEnd` says whether
   *  that is the end of a line that wraps with nothing hanging. */
  int indexOnLine(size_t k, float x, bool* atEnd) const {
    const Line& line = lines()[k];
    const CharacterLayout& chars = layoutOf(k);
    size_t at = line.begin + (std::min)(chars.indexAt(x), line.end - line.begin);
    if (at == line.end && x > chars.width && line.next > line.end) {
      const float space = spaceWidth();
      size_t spaces = 0;
      const std::vector<uint32_t>& text = shown();
      for (size_t i = line.end; i < line.next && text[i] == ' '; ++i) ++spaces;
      if (space > 0.0f) at += (std::min)(spaces, (size_t) ((x - chars.width) / space + 0.5f));
      // Nothing follows the last line, whose spaces may be the text's end.
      if (k + 1 < lines().size()) at = (std::min)(at, line.next - 1);
    }
    if (atEnd) *atEnd = at == line.end && softEnd(k);
    return (int) at;
  }

  int indexAt(Point p, bool* atEnd) const {
    const Rect inner = innerBounds();
    const float row = std::floor((p.y - inner.y + scrollY_) / lineHeight());
    const size_t count = lines().size();
    const size_t k = row < 0.0f ? 0 : (std::min)((size_t) row, count - 1);
    return indexOnLine(k, p.x - inner.x, atEnd);
  }

  /** The next place a caret may stand: past a cluster, a hanging space or a
   *  line break. With no font nothing is laid out to ask, and it goes a
   *  character at a time. */
  size_t nextStop(int index) const {
    if (index >= (int) text_.size()) return text_.size();
    const size_t k = lineOf(index);
    const Line& line = lines()[k];
    if ((size_t) index >= line.end || layoutOf(k).size() == 0) return (size_t) index + 1;
    return (std::min)(line.begin + layoutOf(k).nextStop((size_t) index - line.begin), line.end);
  }

  size_t previousStop(int index) const {
    if (index <= 0) return 0;
    size_t k = lineOf(index);
    if ((size_t) index == lines()[k].begin) --k; // back across the line's start
    const Line& line = lines()[k];
    if ((size_t) index > line.end || layoutOf(k).size() == 0) return (size_t) index - 1;
    return line.begin + layoutOf(k).previousStop((size_t) index - line.begin);
  }

  size_t nextWord(int index) const {
    return detail::nextWordStop(text_, (size_t) index, [this](size_t i) { return nextStop((int) i); });
  }
  size_t previousWord(int index) const {
    return detail::previousWordStop(text_, (size_t) index, [this](size_t i) { return previousStop((int) i); });
  }

  /** What a double click at `at` selects, the word, or a triple one: the
   *  paragraph, from the line break before to the one after. */
  void unitAt(int at, int* from, int* to) const {
    const auto inside = [this](int i) {
      const uint32_t c = text_[(size_t) i];
      return dragUnit_ >= 3 ? c != '\n' : detail::isTextWordCharacter(c);
    };
    *from = *to = at;
    while (*from > 0 && inside(*from - 1)) --*from;
    while (*to < (int) text_.size() && inside(*to)) ++*to;
  }

  bool stepHistory(bool back) {
    if (readOnly_) return false;
    detail::DeletionWatch here(this); // the commit calls onTextChange, which may delete the field
    commitComposition();
    if (here.deleted) return true;
    if (!history_.step(back, text_, &caret_)) return false;
    anchor_ = caret_;
    report();
    return true;
  }

  void moveTo(int to, bool extend) {
    history_.endRun();
    caret_ = (std::max)(0, (std::min)(to, (int) text_.size()));
    if (!extend) anchor_ = caret_;
    desiredX_ = -1.0f;
    atLineEnd_ = false;
    scrollToCaret();
    repaint();
  }

  /** To line `target`, at the x the caret had when vertical movement began
   *  -- so moving down through a short line and on does not drift left.
   *  Past the first line is the start of the text, past the last its end. */
  void moveVertically(int target, bool extend) {
    history_.endRun();
    if (desiredX_ < 0.0f) desiredX_ = caretXOn(caretLineIndex(), caret_);
    const float x = desiredX_;
    atLineEnd_ = false;
    if (target < 0) caret_ = 0;
    else if (target >= (int) lines().size()) caret_ = (int) text_.size();
    else caret_ = indexOnLine((size_t) target, x, &atLineEnd_);
    if (!extend) anchor_ = caret_;
    scrollToCaret();
    repaint();
  }

  void collapse(bool toStart) {
    history_.endRun();
    caret_ = anchor_ = toStart ? selectionStart() : selectionEnd();
    desiredX_ = -1.0f;
    atLineEnd_ = false;
    scrollToCaret();
    repaint();
  }

  /** What the field takes of a text put into it: line breaks as LF, a tab as
   *  a space, no other control character. */
  static std::vector<uint32_t> accepted(const std::vector<uint32_t>& text) {
    std::vector<uint32_t> out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
      uint32_t c = text[i];
      if (c == '\r') {
        if (i + 1 < text.size() && text[i + 1] == '\n') ++i;
        c = '\n';
      }
      if (c == '\t') c = ' ';
      c = lineBreakAsLf(c);
      if ((c < 0x20 && c != '\n') || (c >= 0x7f && c < 0xa0)) continue;
      out.push_back(c);
    }
    return out;
  }

  /** As much of `with` as the length limit leaves room for, in one piece: a
   *  character at a time moved everything after it for each. Whether any
   *  went in. */
  bool insertAtCaret(const std::vector<uint32_t>& with) {
    size_t count = with.size();
    if (maxLength_ > 0) {
      const size_t limit = (size_t) maxLength_;
      count = (std::min)(count, limit > text_.size() ? limit - text_.size() : (size_t) 0);
    }
    text_.insert(text_.begin() + caret_, with.begin(), with.begin() + (std::ptrdiff_t) count);
    caret_ += (int) count;
    anchor_ = caret_;
    return count > 0;
  }

  void insert(uint32_t c) {
    const bool erased = hasSelection();
    if (erased) eraseSelection();
    if (maxLength_ > 0 && (int) text_.size() >= maxLength_) {
      // Full: the selection typed over is gone, and that is the change.
      if (erased) changed();
      return;
    }
    text_.insert(text_.begin() + caret_, c);
    anchor_ = ++caret_;
    changed();
  }

  void eraseSelection() {
    const int from = selectionStart(), to = selectionEnd();
    if (from == to) return;
    text_.erase(text_.begin() + from, text_.begin() + to);
    caret_ = anchor_ = from;
  }

  void changed() {
    history_.edited(text_);
    report();
  }

  void report() {
    ++version_;
    desiredX_ = -1.0f;
    atLineEnd_ = false;
    scrollToCaret();
    repaint();
    if (onTextChange) onTextChange(getText());
  }

  float clampScroll(float y) const {
    const float most = (float) lines().size() * lineHeight() - innerBounds().h;
    return (std::max)(0.0f, (std::min)(y, (std::max)(0.0f, most)));
  }

  /** The caret's line brought into view, and the scroll kept within the
   *  text: a text that shrank does not leave the field scrolled past it. */
  void scrollToCaret() {
    const Rect inner = innerBounds();
    if (inner.h <= 0.0f) return;
    const float lh = lineHeight();
    const float top = (float) caretLineIndex() * lh;
    if (top < scrollY_) scrollY_ = top;
    if (top + lh > scrollY_ + inner.h) scrollY_ = top + lh - inner.h;
    scrollY_ = clampScroll(scrollY_);
  }

  /** A mandatory break -- VT, FF, NEL, the line and paragraph separators
   *  -- as the LF every break is stored as; anything else as it is. */
  static uint32_t lineBreakAsLf(uint32_t c) {
    return (c == 0x0B || c == 0x0C || c == 0x85 || c == 0x2028 || c == 0x2029) ? (uint32_t) '\n' : c;
  }

  /** UTF-8 in, line breaks as LF: CR LF and a lone CR are one LF, and so is
   *  every other mandatory break. What decodes to no character -- a
   *  surrogate, or past U+10FFFF -- is U+FFFD. */
  static std::vector<uint32_t> decode(const std::string& utf8) {
    std::vector<uint32_t> out;
    out.reserve(utf8.size());
    for (size_t i = 0; i < utf8.size();) {
      uint32_t c = Font::nextCodepoint(utf8, i);
      if (c == '\r') {
        if (i < utf8.size() && utf8[i] == '\n') ++i;
        out.push_back('\n');
        continue;
      }
      if ((c >= 0xD800 && c <= 0xDFFF) || c > 0x10FFFF) c = 0xFFFD;
      out.push_back(lineBreakAsLf(c));
    }
    return out;
  }

  static std::string encode(std::vector<uint32_t>::const_iterator from, std::vector<uint32_t>::const_iterator to) {
    std::string out;
    for (; from != to; ++from) {
      const uint32_t cp = *from;
      if (cp < 0x80) {
        out.push_back((char) cp);
      } else if (cp < 0x800) {
        out.push_back((char) (0xc0 | (cp >> 6)));
        out.push_back((char) (0x80 | (cp & 0x3f)));
      } else if (cp < 0x10000) {
        out.push_back((char) (0xe0 | (cp >> 12)));
        out.push_back((char) (0x80 | ((cp >> 6) & 0x3f)));
        out.push_back((char) (0x80 | (cp & 0x3f)));
      } else {
        out.push_back((char) (0xf0 | (cp >> 18)));
        out.push_back((char) (0x80 | ((cp >> 12) & 0x3f)));
        out.push_back((char) (0x80 | ((cp >> 6) & 0x3f)));
        out.push_back((char) (0x80 | (cp & 0x3f)));
      }
    }
    return out;
  }

  std::vector<uint32_t> text_;
  std::string placeholder_;
  int caret_ = 0;
  int anchor_ = 0;
  int maxLength_ = 0;
  bool readOnly_ = false;
  float scrollY_ = 0.0f;
  float desiredX_ = -1.0f; // the x up and down keep to, or none
  bool atLineEnd_ = false;  // at the end of a line that wraps there, not the next's start
  int dragUnit_ = 1;        // what a drag selects by: 1 characters, 2 words, 3 paragraphs
  int unitFrom_ = 0, unitTo_ = 0; // the word or paragraph the press selected
  detail::TextFieldHistory history_;
  uint64_t version_ = 0;   // which text the lines below were made from

  mutable std::vector<Line> lines_;
  mutable std::vector<uint32_t> shown_; // the shown text, while composing
  mutable uint64_t shownVersion_ = 0;
  mutable bool shownValid_ = false;
  mutable std::vector<std::string> texts_;
  mutable std::vector<CharacterLayout> layouts_;
  mutable std::vector<uint8_t> laidOut_;
  mutable bool built_ = false;
  mutable uint64_t builtVersion_ = 0;
  mutable float builtWidth_ = 0.0f, builtHeight_ = 0.0f;
  mutable const Typeface* builtFace_ = nullptr;
};

} // namespace gfx
} // namespace sonore
