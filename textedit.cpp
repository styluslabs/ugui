// Text editing widget using stb_textedit
// Because stb_textedit assumes one char in text string corresponds to one visual char, we use UTF-32 chars
//  (in std::u32string) with stb_textedit, converting to/from UTF-8 as needed.
// - some options for direct UTF-8 support: https://github.com/nothings/stb/issues/188
// - refs: https://github.com/ocornut/imgui/blob/master/imgui_widgets.cpp
// Layout: text is split into rows (Row): one for single-line edit; for multi-line, one per line, w/ lines
//  wider than the edit wrapped at spaces (or anywhere, if no spaces).  Glyph positions are measured w/ hard
//  line breaks only (measureText()), then rows are determined from them (layoutRows()), and each row (split
//  at selection bounds) is rendered as <tspan>s w/ explicit x, y (buildTextNodes()).  Selection background,
//  text, and cursor are all in "text coords" (see textedit.h) in .textedit-body, which TextEdit positions
//  itself; .textbox-content is translated to scroll.
// stb_textedit handles editing, undo, and mouse clicks (via stbLayout() and stbCharWidth(), which describe
//  rows); for multi-line, Home/End/Up/Down/PageUp/PageDown are handled here, since stb_textedit treats each
//  line (between '\n's) as a row for some of these

#include <stdlib.h>
#include <ctype.h>  // isspace
#include <cmath>
#include <algorithm>
#include <locale>         // std::wstring_convert
#include <codecvt>        // std::codecvt_utf8

#include "textedit.h"
#include "usvg/svgpainter.h"

// defines for stb_textedit impl ... some SDLK_* have bit 30 set, so we can't use that bit ourselves!
#define STB_TEXTEDIT_KEYTYPE           unsigned int  // android clang complains about int since we use bit 31
#define KEYDOWN_BIT                    0x80000000
#define STB_TEXTEDIT_K_SHIFT           0x20000000
#define STB_TEXTEDIT_K_CONTROL         0x10000000

#define STB_TEXTEDIT_STRINGLEN(tc)     ((int)(tc)->u32string().size())
#define STB_TEXTEDIT_LAYOUTROW         TextEdit::stbLayout
#define STB_TEXTEDIT_GETWIDTH          TextEdit::stbCharWidth  // can just set to (1) for monospaced
#define STB_TEXTEDIT_KEYTOTEXT(key)    (((key) & KEYDOWN_BIT) ? 0 : (key))
#define STB_TEXTEDIT_GETCHAR(tc,i)     ((tc)->u32string()[i])
#define STB_TEXTEDIT_NEWLINE           '\n'
#define STB_TEXTEDIT_IS_SPACE(ch)      isspace(ch)  // only needed for default move word-left/word-right fns
#define STB_TEXTEDIT_DELETECHARS       TextEdit::stbDeleteText
#define STB_TEXTEDIT_INSERTCHARS       TextEdit::stbInsertText

#define STB_TEXTEDIT_K_LEFT            (KEYDOWN_BIT | SDLK_LEFT)
#define STB_TEXTEDIT_K_RIGHT           (KEYDOWN_BIT | SDLK_RIGHT)
#define STB_TEXTEDIT_K_UP              (KEYDOWN_BIT | SDLK_UP)
#define STB_TEXTEDIT_K_DOWN            (KEYDOWN_BIT | SDLK_DOWN)
#define STB_TEXTEDIT_K_LINESTART       (KEYDOWN_BIT | SDLK_HOME)
#define STB_TEXTEDIT_K_LINEEND         (KEYDOWN_BIT | SDLK_END)
#define STB_TEXTEDIT_K_TEXTSTART       (STB_TEXTEDIT_K_LINESTART | STB_TEXTEDIT_K_CONTROL)
#define STB_TEXTEDIT_K_TEXTEND         (STB_TEXTEDIT_K_LINEEND   | STB_TEXTEDIT_K_CONTROL)
#define STB_TEXTEDIT_K_DELETE          (KEYDOWN_BIT | SDLK_DELETE)
#define STB_TEXTEDIT_K_BACKSPACE       (KEYDOWN_BIT | SDLK_BACKSPACE)
#define STB_TEXTEDIT_K_UNDO            (KEYDOWN_BIT | STB_TEXTEDIT_K_CONTROL | 'z')
#define STB_TEXTEDIT_K_REDO            (KEYDOWN_BIT | STB_TEXTEDIT_K_CONTROL | 'y')
#define STB_TEXTEDIT_K_INSERT          (KEYDOWN_BIT | SDLK_INSERT)
#define STB_TEXTEDIT_K_WORDLEFT        (STB_TEXTEDIT_K_LEFT  | STB_TEXTEDIT_K_CONTROL)
#define STB_TEXTEDIT_K_WORDRIGHT       (STB_TEXTEDIT_K_RIGHT | STB_TEXTEDIT_K_CONTROL)
#define STB_TEXTEDIT_K_PGUP            (KEYDOWN_BIT | SDLK_PAGEUP)
#define STB_TEXTEDIT_K_PGDOWN          (KEYDOWN_BIT | SDLK_PAGEDOWN)

#define STB_TEXTEDIT_IMPLEMENTATION
#include "stb/stb_textedit.h"

int TextEdit::defaultMaxLength = 256;
// selection is passed to IME as 16 bit values (see IME_TEXT_UPDATE)
int TextEdit::defaultMultilineMaxLength = 65535;

static constexpr real cursorWidth = 2;  // space reserved for cursor at end of text
static constexpr real vInset = 2;  // see docext->onApplyLayout
static constexpr real padX = 6;  // padding left and right of text

TextEdit::TextEdit(SvgNode* n) : TextBox(n)
{
  //isFocusable = true;  -- handled by setupFocusable() in create...() fns
  textNode = static_cast<SvgText*>(containerNode()->selectFirst(".textedit-text"));
  cursor = new Widget(containerNode()->selectFirst(".text-cursor"));
  cursorHandle = new AbsPosWidget(containerNode()->selectFirst(".selend-handle"));
  selStartHandle = new AbsPosWidget(containerNode()->selectFirst(".selstart-handle"));
  selectionBG = static_cast<SvgPath*>(containerNode()->selectFirst(".text-selection-bg"));
  emptyTextNode = static_cast<SvgText*>(containerNode()->selectFirst(".textedit-empty-text"));
  anchorRect = static_cast<SvgRect*>(containerNode()->selectFirst(".textedit-anchor"));
  sizeRect = static_cast<SvgRect*>(containerNode()->selectFirst(".textedit-size-rect"));
  baseHeight = sizeRect->getRect().height();
  rows.push_back(Row{0, 0, 0});

  stb_textedit_initialize_state(&stbState, true);  // single line = true
  addHandler([this](SvgGui* gui, SDL_Event* event){ return sdlEventFn(gui, event); });

  // context menu
  contextMenu = createMenu(Menu::FLOATING, false);
  SvgNode* menunode = contextMenu->selectFirst(".child-container")->node;
  menunode->addClass("toolbar");
  menunode->addClass("graybar");
  menunode->setAttribute("flex-direction", "row");

  ctxSelAll = createToolbutton(NULL, "Select All", true);
  ctxSelAll->onClicked = [this](){ selectAll(); showMenu(window()->gui()); };
  ctxCut = createToolbutton(NULL, "Cut", true);
  ctxCut->onClicked = [this](){ cut(true); };
  ctxCopy = createToolbutton(NULL, "Copy", true);
  ctxCopy->onClicked = [this](){ copy(true); };
  ctxPaste = createToolbutton(NULL, "Paste", true);
  ctxPaste->onClicked = [this](){ paste(); };
  contextMenu->addItem(ctxSelAll);
  contextMenu->addItem(ctxCut);
  contextMenu->addItem(ctxCopy);
  contextMenu->addItem(ctxPaste);

  // code for scrolling text larger than box - taken from ScrollWidget
  contents = selectFirst(".textbox-content");
  Widget* docext = selectFirst(".textbox-container");
  contents->setLayoutIsolate(true);
  ASSERT(docext->node->type() == SvgNode::DOC);
  SvgDocument* doc = static_cast<SvgDocument*>(docext->node);
  docext->addWidget(contextMenu);

  docext->onPrepareLayout = [this, doc](){
    inLayout = true;
    // font may have changed
    real a = 0, h = 0, sw = 0;
    SvgDocument::sharedBoundsCalc->textMetrics(textNode, &a, NULL, &h, &sw);
    if(a != ascent || h != lineHeight || sw != fontSampleW) {
      textChanged = std::max(textChanged, int(LAYOUT_TEXT_CHANGE));
      doUpdate();
    }

    // container fits contents horizontally
    bool hfit = doc->width().isPercent() && (layBehave & LAY_HFILL) != LAY_HFILL;
    contents->setLayoutTransform(Transform2D());
    // prevent use of child bounds for doc ... doc width and height will be set anyway in onApplyLayout
    if(doc->width().isPercent() || doc->height().isPercent()) {
      if(doc->width().isPercent())  doc->setWidth(100);
      if(doc->height().isPercent())  doc->setHeight(100);
      Point origin = doc->bounds().origin();
      window()->gui()->layoutWidget(contents, Rect::ltwh(origin.x, origin.y, 0, 0));
    }

    Rect bbox = contents->node->bounds();
    inLayout = false;
    // multi-line: container is not vfill unless maxRows < 0 (see setMultiline()), so this sets (min) height
    appliedRows = maxRows < 0 ? minRows : visibleRows();
    real viewh = isMultiline() ? appliedRows*lineHeight + 2*padY : baseHeight;
    if(sizeRect->getRect().height() != viewh)
      sizeRect->setRect(Rect::wh(sizeRect->getRect().width(), viewh));
    return Rect::wh(hfit ? bbox.width() : 0, viewh + (isMultiline() ? 2*vInset : 0));
  };

  docext->onApplyLayout = [this, doc, docext](const Rect& src, const Rect& dest0){
    inLayout = true;
    // multi-line: inset vertically so text scrolled out of view isn't drawn over .inputbox-bg stroke (CSS sets
    //  horizontal margin of .textbox-container for this, but we can't override CSS w/ margin attribute)
    Rect dest = isMultiline() ? Rect(dest0).pad(0, -vInset) : dest0;
    Rect desttfd = doc->totalTransform().inverse().mapRect(dest);
    doc->setWidth(desttfd.width());
    doc->setHeight(desttfd.height());
    real prevw = viewRect.width();
    viewRect = desttfd.toSize();
    // rewrap if width changed; text nodes, etc. are updated by doUpdate() from contents layout
    if(isMultiline() && viewRect.width() != prevw)
      rowsDirty = layoutRows() || rowsDirty;
    Point origin = doc->bounds().origin();
    window()->gui()->layoutWidget(contents, Rect::ltwh(origin.x, origin.y, 0, 0));
    docext->setLayoutTransform(Transform2D().translate(dest.origin() - origin) * docext->layoutTransform());
    inLayout = false;
    if(isMultiline() && maxRows >= 0 && visibleRows() != appliedRows)
      requestRelayout();  // number of rows changed due to rewrap
    return true;
  };

  contents->onApplyLayout = [this](const Rect& src, const Rect& dest){
    bool wasInLayout = inLayout;
    inLayout = true;
    doUpdate();  // updates scroll (sets layout transform of contents)
    inLayout = wasInLayout;
    return true;
  };

  // text body is positioned so that origin of text coords (anchorRect) is at dest (i.e., after margins)
  textBody = new Widget(containerNode()->selectFirst(".textedit-body"));
  textBody->onPrepareLayout = [this](){
    real w = 0;
    for(int r = 0; r < int(rows.size()); ++r)
      w = std::max(w, rowCaretX(r, rowTextEnd(r)));
    return Rect::wh(w + cursorWidth, std::max(real(1), rows.size()*lineHeight));
  };
  textBody->onApplyLayout = [this](const Rect& src, const Rect& dest){
    // margins of textBody are padY, padX; single-line text is centered vertically
    real dy = textOffset().y - padY;
    Rect anchor = anchorRect->bounds();
    // contents is only reset to unscrolled position (identity layout transform) for full layout of container
    //  (see docext->onPrepareLayout); dest is always for unscrolled position
    const Transform2D& ctf = contents->layoutTransform();
    Point scrolled(ctf.xoffset(), ctf.yoffset());
    if(anchor.isValid())
      textBody->setLayoutTransform(Transform2D::translating(
          dest.origin() + Point(0, dy) - (anchor.origin() - scrolled)) * textBody->layoutTransform());
    return true;
  };

  cursorHandle->addHandler([this, hasSel = false](SvgGui* gui, SDL_Event* event) mutable {
    if(event->type == SDL_FINGERDOWN && event->tfinger.fingerId == SDL_BUTTON_LMASK) {
      gui->setPressed(cursorHandle);
      cursor->node->setAttr("opacity", 1.0);
      hasSel = selStart != selEnd;
    }
    else if(event->type == SDL_FINGERMOTION && gui->pressedWidget == cursorHandle) {
      // handle is below the text
      Point p = Point(event->tfinger.x, event->tfinger.y - handleOffsetY());
      clickAt(p, hasSel);  //selStart != selEnd || selStartHandle->isVisible())
      doUpdate();
    }
    else if(event->type == SDL_FINGERUP || event->type == SvgGui::OUTSIDE_PRESSED) {
      if(selStart != selEnd)
        showMenu(gui);
    }
    else
      return false;
    return true;
  });

  selStartHandle->addHandler([this](SvgGui* gui, SDL_Event* event){
    if(event->type == SDL_FINGERDOWN && event->tfinger.fingerId == SDL_BUTTON_LMASK)
      gui->setPressed(selStartHandle);
    else if(event->type == SDL_FINGERMOTION && gui->pressedWidget == selStartHandle) {
      Point p = Point(event->tfinger.x, event->tfinger.y - handleOffsetY());
      clickAt(p, false);
      stbState.select_end = stbState.cursor = selEnd;
      ensureVisibleIdx = stbState.select_start;
      doUpdate();
    }
    else if(event->type == SDL_FINGERUP || event->type == SvgGui::OUTSIDE_PRESSED) {
      if(selStart != selEnd)
        showMenu(gui);
    }
    else
      return false;
    return true;
  });
}

// MSVC bug
#if (!_DLL) && (_MSC_VER >= 1900 /* VS 2015 */)
std::locale::id std::codecvt<char32_t, char, _Mbstatet>::id;
#endif

// note these are not thread-safe because wstring_convert is static; try thread_local!
static std::string utf32_to_utf8(const std::u32string& str32)
{
  static std::wstring_convert<std::codecvt_utf8<char32_t>, char32_t> cv;
  return cv.to_bytes(str32);
}

static std::u32string utf8_to_utf32(const char* str8)
{
  static std::wstring_convert<std::codecvt_utf8<char32_t>, char32_t> cv;
  return cv.from_bytes(str8);
}

// if we want to return const char*, we'll need to add a std::string member to store the utf8
std::string TextEdit::text() const
{
  return utf32_to_utf8(currText);
}

// single-line: tabs and newlines -> spaces; multi-line: \r\n and \r -> \n, tabs -> spaces
static std::u32string cleanText(const char* s, bool multiline)
{
  std::u32string s32 = utf8_to_utf32(s);
  std::u32string res;
  res.reserve(s32.size());
  for(size_t ii = 0; ii < s32.size(); ++ii) {
    char32_t c = s32[ii];
    if(c == '\t')
      res.push_back(' ');
    else if(c == '\r' || c == '\n') {
      if(!multiline)
        res.push_back(' ');
      else if(c == '\n' || ii + 1 >= s32.size() || s32[ii+1] != '\n')  // \r\n -> \n
        res.push_back('\n');
    }
    else
      res.push_back(c);
  }
  return res;
}

void TextEdit::setText(const char* s)
{
  stbState.select_end = currText.size();
  stbState.select_start = 0;
  std::u32string text32 = cleanText(s, isMultiline());
  stb_textedit_paste(this, &stbState, text32.data(), text32.size());
  // move cursor to beginning so beginning of string is visible
  stb_textedit_key(this, &stbState, STB_TEXTEDIT_K_TEXTSTART);
  textChanged = SET_TEXT_CHANGE;
  doUpdate();
}

void TextEdit::setCursorPos(int pos)
{
  pos = std::max(0, std::min(pos, int(currText.size())));
  stbState.cursor = stbState.select_start = stbState.select_end = pos;
  stbState.has_preferred_x = 0;
  doUpdate();
}

void TextEdit::selectAll()
{
  stbState.select_start = 0;
  stbState.cursor = stbState.select_end = currText.size();
  stbState.has_preferred_x = 0;
  noScrollToCursor = true;  // don't scroll to end of text
  doUpdate();
}

void TextEdit::setMultiline(int _minRows, int _maxRows)
{
  if(isPassword()) return;  // not supported
  minRows = std::max(1, _minRows);
  maxRows = _maxRows > 0 ? std::max(minRows, _maxRows) : std::min(0, _maxRows);
  maxLength = std::max(maxLength, defaultMultilineMaxLength);
  stb_textedit_initialize_state(&stbState, false);
  // container height is set by onPrepareLayout (from number of rows) unless filling available height
  if(maxRows < 0)
    node->setAttribute("box-anchor", "fill");
  selectFirst(".textbox-container")->node->setAttribute("box-anchor", maxRows < 0 ? "fill" : "hfill top");
  textChanged = SET_TEXT_CHANGE;
  doUpdate();
}

void TextEdit::undo()
{
  if(isReadOnly()) return;
  stb_textedit_key(this, &stbState, STB_TEXTEDIT_K_UNDO);
  doUpdate();
}

void TextEdit::redo()
{
  if(isReadOnly()) return;
  stb_textedit_key(this, &stbState, STB_TEXTEDIT_K_REDO);
  doUpdate();
}

void TextEdit::paste()
{
  if(isReadOnly()) return;
  char* cb = SDL_GetClipboardText();
  if(cb) {
    std::u32string text32 = cleanText(cb, isMultiline());
    int n = maxLength - int(currText.size()) + std::abs(stbState.select_end - stbState.select_start);
    if(n > 0 && text32.size() > 0)
      stb_textedit_paste(this, &stbState, text32.data(), std::min(n, int(text32.size())));
    SDL_free(cb);
  }
  doUpdate();
}

bool TextEdit::copy(bool all)
{
  if(stbState.select_start != stbState.select_end) {
    int selmin = std::min(stbState.select_start, stbState.select_end);
    int selmax = std::max(stbState.select_start, stbState.select_end);
    SDL_SetClipboardText(utf32_to_utf8(currText.substr(selmin, selmax - selmin)).c_str());
    return true;
  }
  // all = copy all text if no selection - used for context menu
  if(all)
    SDL_SetClipboardText(utf32_to_utf8(currText).c_str());
  return false;
}

void TextEdit::cut(bool all)
{
  if(isReadOnly())
    copy(all);
  else if(copy(all))
    stb_textedit_cut(this, &stbState);
  else if(all) {
    stbState.select_end = currText.size();
    stbState.select_start = 0;
    stb_textedit_cut(this, &stbState);
  }
  doUpdate();
}

void TextEdit::showMenu(SvgGui* gui)
{
  Rect b = selStart != selEnd ? selectionBG->bounds().rectIntersect(node->bounds()) : Rect();
  if(!b.isValid()) b = cursor->node->bounds();
  ctxSelAll->setVisible(selStart == selEnd);
  ctxCut->setVisible(!isReadOnly() && selStart != selEnd);
  ctxCopy->setVisible(selStart != selEnd);
  ctxPaste->setVisible(!isReadOnly() && SDL_HasClipboardText());
  Rect menubounds = contextMenu->node->bounds();
  real w = std::max(100.0, menubounds.width());
  gui->showContextMenu(contextMenu, Point(b.center().x - w/2, b.bottom + 30), this, false);
  // place menu above text if room
  real y = b.top - 10;  //- menubounds.height()
  if(y > 0) {
    Rect pbounds = contextMenu->parent()->node->bounds();
    contextMenu->node->removeAttr("top");
    contextMenu->node->setAttribute("bottom", std::to_string(pbounds.bottom - y).c_str());
  }
}

// move cursor to start or end of row (multi-line Home/End)
void TextEdit::moveToRowEdge(bool end, bool shift)
{
  int r = rowOf(stbState.cursor);
  int target = end ? rowTextEnd(r) : rows[r].start;
  // end of row ending w/ soft line break is start of next row, so stop before break (i.e. before space)
  if(end && target == rows[r].end && r + 1 < int(rows.size()) && target > rows[r].start)
    --target;
  if(shift && stbState.select_start == stbState.select_end)
    stbState.select_start = stbState.cursor;
  stbState.cursor = stbState.select_end = target;
  if(!shift)
    stbState.select_start = target;
  stbState.has_preferred_x = 0;
}

// move cursor up (dr < 0) or down by dr rows, keeping x position (multi-line Up/Down/PageUp/PageDown)
void TextEdit::moveRows(int dr, bool shift)
{
  int c = stbState.cursor;
  bool hadSel = stbState.select_start != stbState.select_end;
  if(!shift && hadSel)
    c = dr < 0 ? std::min(stbState.select_start, stbState.select_end) : std::max(stbState.select_start, stbState.select_end);
  int r = rowOf(c);
  real goalx = stbState.has_preferred_x && (shift || !hadSel) ? stbState.preferred_x : caretPos(c).x;
  int r2 = std::max(0, std::min(r + dr, int(rows.size()) - 1));
  int target = c;
  if(r2 != r) {
    // find position in row r2 closest to goalx; for soft wrapped row, can't be at end (= start of next row)
    int last = rowTextEnd(r2);
    if(last == rows[r2].end && r2 + 1 < int(rows.size()) && last > rows[r2].start)
      --last;
    target = rows[r2].start;
    real bestdx = std::abs(rowCaretX(r2, target) - goalx);
    for(int ii = target + 1; ii <= last; ++ii) {
      real dx = std::abs(rowCaretX(r2, ii) - goalx);
      if(dx >= bestdx) break;  // x increases monotonically w/ ii
      bestdx = dx;
      target = ii;
    }
  }
  if(shift && !hadSel)
    stbState.select_start = stbState.cursor;
  stbState.cursor = stbState.select_end = target;
  if(!shift)
    stbState.select_start = target;
  stbState.preferred_x = goalx;
  stbState.has_preferred_x = 1;
}

// stb_textedit click or drag at point p (global coords)
void TextEdit::clickAt(Point p, bool drag)
{
  Point t = p - textOrigin();
  if(!drag && isMultiline())
    t.y = std::max(real(0), t.y);  // stb_textedit puts cursor at start of text if click is above first row
  if(drag)
    stb_textedit_drag(this, &stbState, t.x, t.y);
  else
    stb_textedit_click(this, &stbState, t.x, t.y);
  // for click past end of row w/ soft line break, stb_textedit returns end of row, which is start of next row,
  //  so use position before break instead (i.e. before space)
  if(isMultiline() && rows.size() > 1 && lineHeight > 0) {
    int r = std::max(0, std::min(int(std::floor(t.y/lineHeight)), int(rows.size()) - 1));
    int c = stbState.cursor;
    if(r + 1 < int(rows.size()) && c == rows[r].end && c > rows[r].start && currText[c-1] != '\n') {
      stbState.cursor = stbState.select_end = c - 1;
      if(!drag)
        stbState.select_start = c - 1;
    }
  }
}

// note we adjust/expect coordinates for stb_textedit to be relative to text origin (see textOrigin())!
bool TextEdit::sdlEventFn(SvgGui* gui, SDL_Event* event)
{
  if(event->type == SvgGui::TIMER) {
    // if visibility attr was implemented properly, we could use that instead of opacity
    if(gui->pressedWidget != cursorHandle)
      cursor->node->setAttr("opacity", cursor->node->getFloatAttr("opacity", 1.0) ? 0.0 : 1.0);
    return true;
  }
  if(event->type == SDL_MOUSEWHEEL) {
    // multi-line only; wheel.x,y are in 1/120 notch units (see SvgGui); scroll 3 rows per notch (y > 0 to
    //  scroll up); if already at scroll limit, pass on so parent can scroll
    if(!isMultiline()) return false;
    Point prev = scroll;
    scroll += Point(event->wheel.x, -event->wheel.y)*(3*lineHeight/120);
    doUpdate();  // clamps scroll and applies
    return scroll != prev;
  }
  // all other events (except text input of course) will hide last char for password field
  showLastChar = false;
  if(event->type == SDL_FINGERDOWN && event->tfinger.fingerId == SDL_BUTTON_LMASK) {
    Point p = Point(event->tfinger.x, event->tfinger.y);
    // finger down on selection allows dragging to scroll (otherwise selection cleared and dragging moves cursor)
    clickAt(p, false);
    if(event->tfinger.touchId == SDL_TOUCH_MOUSEID) {}
    else if((stbState.cursor >= selStart && stbState.cursor < selEnd)  //selStart != selEnd is implied
        || (stbState.cursor <= selStart && stbState.cursor > selEnd)) {
      stbState.select_end = stbState.cursor = selEnd;
      stbState.select_start = selStart;
    }
    // double click to select word, triple click to select whole line (and 4th click clears selection)
    if(gui->fingerClicks <= 0) {}  // mouse events synthesized for touch may have clicks == 0
    else if(gui->fingerClicks % 3 == 2) {
      stb_textedit_key(this, &stbState, STB_TEXTEDIT_K_WORDLEFT);
      stb_textedit_key(this, &stbState, STB_TEXTEDIT_K_WORDRIGHT | STB_TEXTEDIT_K_SHIFT);
    }
    else if(gui->fingerClicks % 3 == 0) {
      stb_textedit_key(this, &stbState, STB_TEXTEDIT_K_LINESTART);
      stb_textedit_key(this, &stbState, STB_TEXTEDIT_K_LINEEND | STB_TEXTEDIT_K_SHIFT);
    }
    gui->setPressed(this);  // this will set class=focused
    prevPos = Point(event->tfinger.x, event->tfinger.y);
  }
  // accept LONGPRESSALTID since widget under press point could have changed (to cursor widget)
  else if(event->type == SvgGui::LONG_PRESS || isLongPressOrRightClick(event)) {
    gui->setFocused(this, SvgGui::REASON_TAB);  // no-op if already focused, otherwise select all
    showMenu(gui);
  }
  else if(event->type == SDL_FINGERMOTION && event->tfinger.fingerId == SDL_BUTTON_LMASK) {
    Point p = Point(event->tfinger.x, event->tfinger.y);
    if(event->tfinger.touchId == SDL_TOUCH_MOUSEID)
      clickAt(p, true);
    else if(selStart != selEnd) {
      // drag to scroll
      scroll -= Point(p.x - prevPos.x, isMultiline() ? p.y - prevPos.y : 0);
      updateScroll();
    }
    else
      clickAt(p, false);
    prevPos = p;
  }
  else if(event->type == SDL_FINGERUP) {
    if(selStart != selEnd) {
      if(gui->fingerClicks == 1)
        clickAt(prevPos, false);
      else
        showMenu(gui);
    }
  }
  else if(event->type == SDL_KEYDOWN) {
    SDL_Keycode key = event->key.keysym.sym;
    Uint16 mods = event->key.keysym.mod;
    bool ctrl = mods & KMOD_CTRL, shift = mods & KMOD_SHIFT;
    // Return inserts newline in multi-line edit; Ctrl+Return is passed on, as Return is for single-line
    bool isDone = key == SDLK_ESCAPE || key == SDLK_AC_BACK || (key == SDLK_RETURN && (!isMultiline() || ctrl));
    if(clearFocusOnDone && isDone) {
      Widget* fw = window()->focusedWidget;
      gui->setFocused(fw ? fw->parent() : window());
    }
    // we should probably modify stb_textedit_key to return false if key ignored
    if(isDone || key == SDLK_TAB || key == SDLK_PRINTSCREEN)
      return false;
    if(isReadOnly() && (key == SDLK_DELETE || key == SDLK_BACKSPACE || key == SDLK_RETURN))
      return true;
    if(ctrl && key == SDLK_v)
      paste();
    else if(ctrl && key == SDLK_c)
      copy();
    else if(ctrl && key == SDLK_x)
      cut();
    else if(ctrl && key == SDLK_a)
      selectAll();
    else if(key == SDLK_RETURN) {
      // multi-line only (see isDone)
      int n = maxLength - int(currText.size()) + std::abs(stbState.select_end - stbState.select_start);
      if(n > 0)
        stb_textedit_key(this, &stbState, '\n');
    }
    else if(isMultiline() && !ctrl && (key == SDLK_HOME || key == SDLK_END))
      moveToRowEdge(key == SDLK_END, shift);
    else if(isMultiline() && !ctrl && (key == SDLK_UP || key == SDLK_DOWN))
      moveRows(key == SDLK_UP ? -1 : 1, shift);
    else if(isMultiline() && !ctrl && (key == SDLK_PAGEUP || key == SDLK_PAGEDOWN))
      moveRows(key == SDLK_PAGEUP ? -visibleRows() : visibleRows(), shift);
    else {
      if(ctrl)
        key |= STB_TEXTEDIT_K_CONTROL;
      if(shift)
        key |= STB_TEXTEDIT_K_SHIFT;

      stb_textedit_key(this, &stbState, key | KEYDOWN_BIT);
    }
  }
  else if(event->type == SDL_TEXTINPUT) {
    if(isReadOnly()) return true;
    // on Linux (but not Windows), SDL seems to erroneously send text input with Ctrl or Alt pressed for some
    //  keys - e.g. Ctrl+- but not Ctrl+x
    // SDL provides UTF-8 - convert to UTF-32
    std::u32string text32 = cleanText(event->text.text, isMultiline());
    int n = maxLength - int(currText.size()) + std::abs(stbState.select_end - stbState.select_start);
    text32.resize(std::min(int(text32.size()), std::max(n, 0)));
    for(char32_t c : text32)
      stb_textedit_key(this, &stbState, c);
    showLastChar = true;
  }
  else if(event->type == SvgGui::IME_TEXT_UPDATE) {
    // for mobile (i.e. soft keyboard), easier to just send entire contents when changed
    std::u32string text32 = cleanText((const char*)event->user.data1, isMultiline());
    if(text32 != currText) {
      // use stb_textedit API so undo information is saved
      size_t ii = 0;
      while(ii < text32.size() && ii < currText.size() && text32[ii] == currText[ii]) ++ii;
      stbState.select_start = ii;
      stbState.select_end = currText.size();
      stbState.cursor = stbState.select_end;
      if(ii < text32.size())
        stb_textedit_paste(this, &stbState, &text32[ii], text32.size() - ii);
      else
        stb_textedit_key(this, &stbState, STB_TEXTEDIT_K_DELETE);
    }
    uintptr_t packedSel = (uintptr_t)event->user.data2;
    stbState.select_start = std::min(text32.size(), packedSel & 0xFFFF);
    stbState.cursor = stbState.select_end = std::min(text32.size(), packedSel >> 16);
    //PLATFORM_LOG("TextEdit IME_TEXT_CHANGE with text = %s\n", (const char*)event->user.data1);
    textChanged = IME_TEXT_CHANGE;
  }
  else if(event->type == SvgGui::FOCUS_GAINED) {
    if(event->user.code == SvgGui::REASON_TAB)
      selectAll();
    if(!isReadOnly() && (gui->currInputWidget != this || gui->nextInputWidget != this)) {
      //PLATFORM_LOG("FOCUS_GAINED (reason %d) is calling setImeText() with text = %s\n", event->user.code, utf32_to_utf8(currText).c_str());
      gui->setImeText(utf32_to_utf8(currText).c_str(), stbState.select_start, stbState.select_end);
      gui->startTextInput(this);
    }
    cursor->setVisible(true);
    gui->setTimer(700, this);
    return true;
  }
  else if(event->type == SvgGui::FOCUS_LOST) {
    if(contextMenu->isVisible())
      gui->closeMenus();
    if(!isReadOnly() && event->user.code != SvgGui::REASON_WINDOW)
      gui->stopTextInput();  // hide keyboard on mobile
    cursor->setVisible(false);
    gui->removeTimer(this);
    // force update for password edit to hide char
    if(editMode == PASSWORD_SHOWLAST)
      textChanged = SET_TEXT_CHANGE;
    // clear selection if focus lost to another widget (but not if due to window focus lost)
    if(event->user.data1) {
      stbState.select_start = stbState.cursor;
      stbState.select_end = stbState.cursor;
      doUpdate();
    }
    selStartHandle->setVisible(false);
    cursorHandle->setVisible(false);
    return true;
  }
  else if(event->type == SvgGui::KEYBOARD_HIDDEN) {
    Widget* fw = window()->focusedWidget;  // should never be NULL, but check just in case
    gui->setFocused(fw ? fw->parent() : window());  // unfocus so that user can tap again to show keyboard
  }
  else
    return false;

  // Every program seems to have slightly different cursor behavior: we show cursor whenever it moves, incl.
  //  typing, and on click.  We keep cursor visible when selection exists, so user can see effect of, e.g.,
  //  Shift+LArrow/RArrow
  if(event->type == SDL_FINGERDOWN || (stbState.cursor != cursorPos && textChanged != SET_TEXT_CHANGE)) {
    cursor->node->setAttr("opacity", 1.0);  //cursor->setVisible(true);
    gui->setTimer(700, this);
  }

  doUpdate();
  return true;
}

std::u32string TextEdit::displayText() const
{
  if(!isPassword() || currText.empty())
    return currText;
  char32_t passchar32 = utf8_to_utf32(passChar).front();
  std::u32string passText(currText.size() - 1, passchar32);
  passText.push_back(editMode == PASSWORD_SHOWLAST && showLastChar ? currText.back() : passchar32);
  return passText;
}

// font metrics and glyph positions of display text (w/ hard line breaks only)
void TextEdit::measureText()
{
  SvgPainter* boundsCalc = SvgDocument::sharedBoundsCalc;
  real a = 0, h = 0;
  boundsCalc->textMetrics(textNode, &a, NULL, &h, &fontSampleW);
  if(a != ascent || h != lineHeight) {
    ascent = a;
    lineHeight = h > 0 ? h : 20;
    padY = std::max(real(2), (baseHeight - lineHeight)/2);
    textBody->setMargins(padY, padX);
    static_cast<SvgRect*>(cursor->node)->setRect(Rect::ltwh(-1, 0, 1.5, lineHeight));
    emptyTextNode->setTransform(Transform2D::translating(0, ascent));
  }
  textNode->clearText();
  textNode->addText(utf32_to_utf8(displayText()).c_str());
  glyphPos = boundsCalc->glyphPositions(textNode);
  // would it be better to just use the actual glyph "positions" instead of glyph bboxes (would need to
  //  change Painter::glyphPositions)?
  if(glyphPos.size() != currText.size())
    ASSERT(0 && "Number of glyphs does not equal number of characters - bad unicode?");
}

// split text into rows at newlines and, if wrapw > 0, wrap rows wider than wrapw (at spaces if possible)
std::vector<TextEdit::Row> TextEdit::wrapRows(const std::u32string& text,
    const std::vector<GlyphPosition>& gpos, real wrapw)
{
  std::vector<Row> res;
  int n = int(text.size());
  bool canwrap = wrapw > 0 && int(gpos.size()) == n;
  int linestart = 0;
  for(;;) {
    int lineend = linestart;
    while(lineend < n && text[lineend] != '\n') ++lineend;
    int rowstart = linestart, brk = -1;
    real x0 = 0;
    if(canwrap) {
      for(int ii = linestart; ii < lineend; ++ii) {
        char32_t c = text[ii];
        if(c == ' ' || c == '\t')
          brk = ii + 1;  // break after space
        else if(ii > rowstart && gpos[ii].right - x0 > wrapw) {
          int b = brk > rowstart ? brk : ii;
          res.push_back(Row{rowstart, b, x0});
          rowstart = b;
          x0 = gpos[b].x;
          brk = -1;
        }
      }
    }
    res.push_back(Row{rowstart, lineend < n ? lineend + 1 : lineend, x0});
    if(lineend >= n) break;
    linestart = lineend + 1;
  }
  return res;
}

// split text into rows; returns true if rows changed
bool TextEdit::layoutRows()
{
  real wrapw = isMultiline() && viewRect.isValid() ? std::max(real(10), viewRect.width() - 2*padX - cursorWidth) : 0;
  std::vector<Row> newrows = wrapRows(currText, glyphPos, wrapw);
  if(newrows == rows) return false;
  rows.swap(newrows);
  return true;
}

// text and selection tspans for each row
void TextEdit::buildTextNodes()
{
  std::u32string disp = displayText();
  textNode->clearText();
  emptyTextNode->setDisplayMode(disp.empty() ? SvgNode::BlockMode : SvgNode::NoneMode);
  if(glyphPos.size() != disp.size()) {
    textNode->addText(utf32_to_utf8(disp).c_str());
    return;
  }
  int selmin = std::min(selStart, selEnd), selmax = std::max(selStart, selEnd);
  for(int r = 0; r < int(rows.size()); ++r) {
    int start = rows[r].start, end = rowTextEnd(r);
    int splits[4] = {start, std::max(start, std::min(selmin, end)), std::max(start, std::min(selmax, end)), end};
    for(int ii = 0; ii < 3; ++ii) {
      int a = splits[ii], b = splits[ii+1];
      if(b <= a) continue;
      bool sel = ii == 1;
      SvgTspan* tspan = new SvgTspan(sel);
      if(sel)
        tspan->addClass("text-selection");
      tspan->m_x.push_back(glyphPos[a].x - rows[r].x0);
      tspan->m_y.push_back(r*lineHeight + ascent);
      tspan->addText(utf32_to_utf8(disp.substr(a, b - a)).c_str());
      textNode->addTspan(tspan);
    }
  }
}

// row containing char idx; idx at end of row w/ soft break is in next row (where caret is shown)
int TextEdit::rowOf(int idx) const
{
  auto it = std::upper_bound(rows.begin(), rows.end(), idx, [](int i, const Row& row){ return i < row.start; });
  return std::max(0, int(it - rows.begin()) - 1);
}

// end of row r, excluding trailing newline
int TextEdit::rowTextEnd(int r) const
{
  int end = rows[r].end;
  return end > rows[r].start && currText[end-1] == '\n' ? end - 1 : end;
}

// x position of caret before char idx in row r (idx in [rows[r].start, rowTextEnd(r)])
real TextEdit::rowCaretX(int r, int idx) const
{
  if(glyphPos.size() != currText.size()) return 0;
  const Row& row = rows[r];
  real pos0 = idx > row.start ? glyphPos[idx - 1].right - row.x0 : 0;
  real pos1 = idx < rowTextEnd(r) ? std::max(real(0), glyphPos[idx].left - row.x0) : pos0;
  return (pos0 + pos1)/2;
}

// caret position (top left) before char idx in text coords
Point TextEdit::caretPos(int idx) const
{
  int r = rowOf(idx);
  return Point(rowCaretX(r, std::min(idx, rowTextEnd(r))), r*lineHeight);
}

Point TextEdit::textOrigin() const
{
  return anchorRect->bounds().origin();
}

Rect TextEdit::caretRect(int idx) const
{
  idx = std::max(0, std::min(idx, int(currText.size())));
  Point p = textOrigin() + caretPos(idx);
  return Rect::ltwh(p.x, p.y, 1, lineHeight);
}

// position of text origin in container when not scrolled
Point TextEdit::textOffset() const
{
  // single-line text is centered vertically
  real dy = isMultiline() ? 0 : std::max(real(0), (viewRect.height() - lineHeight)/2 - padY);
  return Point(padX, padY + dy);
}

int TextEdit::visibleRows() const
{
  if(!isMultiline()) return 1;
  if(maxRows < 0)
    return viewRect.isValid() && lineHeight > 0 ? std::max(1, int((viewRect.height() - 2*padY)/lineHeight)) : minRows;
  int n = std::max(minRows, int(rows.size()));
  return maxRows > 0 ? std::min(n, maxRows) : n;
}

// clamp scroll offset, scroll ensureVisibleIdx into view, and apply to contents
void TextEdit::updateScroll()
{
  if(!viewRect.isValid() || lineHeight <= 0) return;
  real vieww = viewRect.width() - 2*padX;
  real viewh = isMultiline() ? viewRect.height() - 2*padY : lineHeight;
  real textw = 0;
  for(int r = 0; r < int(rows.size()); ++r)
    textw = std::max(textw, rowCaretX(r, rowTextEnd(r)));
  if(ensureVisibleIdx >= 0 && ensureVisibleIdx <= int(currText.size())) {
    Point p = caretPos(ensureVisibleIdx);
    if(p.x + cursorWidth > scroll.x + vieww)
      scroll.x = p.x + cursorWidth - vieww;
    if(p.x < scroll.x)
      scroll.x = p.x;
    if(p.y + lineHeight > scroll.y + viewh)
      scroll.y = p.y + lineHeight - viewh;
    if(p.y < scroll.y)
      scroll.y = p.y;
  }
  ensureVisibleIdx = -1;
  scroll.x = std::max(real(0), std::min(scroll.x, textw + cursorWidth - vieww));
  scroll.y = isMultiline() ? std::max(real(0), std::min(scroll.y, rows.size()*lineHeight - viewh)) : 0;
  contents->setLayoutTransform(Transform2D::translating(-scroll.x, -scroll.y));
}

// layout of window (or isolated ancestor) is needed, e.g. because height has changed; layout is limited to
//  contents of TextEdit otherwise
void TextEdit::requestRelayout()
{
  Window* win = window();
  SvgGui* gui = win ? win->gui() : NULL;
  if(!gui) return;
  // changes made during layout are lost (dirty flags are cleared after drawing), so do it later
  if(inLayout) {
    if(!relayoutTimer)
      relayoutTimer = gui->setTimer(1, this, [this](){ relayoutTimer = NULL; requestRelayout(); return 0; });
  }
  else {
    layoutVarsValid = false;
    node->setDirty(SvgNode::CHILD_DIRTY);
  }
}

// handles are shown below caret; offset from finger position on handle to middle of caret

// a single action, e.g. paste over selection, may trigger multiple delete/insert calls; furthermore,
//  cursor and select_start/_end are not updated until after delete/insert call - so we defer all updates
//  to end of event handler
void TextEdit::doUpdate()
{
  Window* win = window();
  SvgGui* gui = win ? win->gui() : NULL;
  bool selChanged = selStart != stbState.select_start || selEnd != stbState.select_end;
  bool hasOrHadSel = selStart != selEnd || stbState.select_start != stbState.select_end;
  // keep select_start/_end valid even when no selection present (stb_textedit does not always do so)
  if(stbState.select_start == stbState.select_end) {
    stbState.select_start = stbState.cursor;
    stbState.select_end = stbState.cursor;
  }
  selStart = stbState.select_start;
  selEnd = stbState.select_end;
  bool cursorMoved = stbState.cursor != cursorPos && textChanged != SET_TEXT_CHANGE;

  bool rowsChanged = rowsDirty;
  rowsDirty = false;
  if(textChanged) {
    measureText();
    rowsChanged = layoutRows() || rowsChanged;
  }
  if(textChanged || rowsChanged || (selChanged && hasOrHadSel))
    buildTextNodes();

  if(textChanged || rowsChanged || selChanged) {
    Path2D path;
    if(selStart != selEnd) {
      int selmin = std::min(selStart, selEnd), selmax = std::max(selStart, selEnd);
      int r0 = rowOf(selmin), r1 = rowOf(selmax);
      for(int r = r0; r <= r1; ++r) {
        real x0 = r == r0 ? caretPos(selmin).x : 0;
        real x1 = r == r1 ? caretPos(selmax).x : rowCaretX(r, rowTextEnd(r));
        // show selected newline
        if(r != r1 && rows[r].end > rowTextEnd(r))
          x1 += lineHeight/4;
        if(x1 > x0)
          path.addRect(Rect::ltrb(x0, r*lineHeight, x1, (r+1)*lineHeight));
      }
    }
    *selectionBG->path() = path;
    selectionBG->invalidate(false);
  }

  // multi-line: height depends on number of rows
  if(isMultiline() && maxRows >= 0 && visibleRows() != appliedRows)
    requestRelayout();

  // scrolling
  if((cursorMoved || textChanged >= SET_TEXT_CHANGE) && !noScrollToCursor)
    ensureVisibleIdx = stbState.cursor;
  noScrollToCursor = false;
  updateScroll();

  Point caret = caretPos(stbState.cursor);
  cursor->node->setTransform(Transform2D().translate(caret));

  // selection handles (touch input); position is relative to container
  if(glyphPos.size() == currText.size()) {
    real vieww = viewRect.width(), viewh = viewRect.height();
    Point offset = textOffset() - scroll;
    auto inView = [&](Point p){ return p.x >= 0 && p.x <= vieww && p.y >= 0 && p.y + lineHeight <= viewh + 0.5; };
    auto placeHandle = [&](AbsPosWidget* handle, Point p){
      handle->node->setAttribute("left", std::to_string(p.x - 8).c_str());
      if(isMultiline())
        handle->node->setAttribute("top", std::to_string(p.y + lineHeight + 2).c_str());
    };

    // start handle
    Point sp = caretPos(selStart) + offset;
    if(gui && gui->pressedWidget != selStartHandle) {
      bool draggingEnd = selStartHandle->isVisible() && gui->pressedWidget == cursorHandle;
      selStartHandle->setVisible((selStart != selEnd || draggingEnd) && inView(sp));
    }
    placeHandle(selStartHandle, sp);

    // cursor/end handle
    Point hp = caret + offset;
    // show handle if selection present or cursor moved; hide when user starts typing
    if(selStart != selEnd)
      cursorHandle->setVisible(inView(hp));
    else if(textChanged > LAYOUT_TEXT_CHANGE)
      cursorHandle->setVisible(false);
    else if(cursorMoved && stbState.cursor < int(glyphPos.size()))  //&& cursor->isVisible())
      cursorHandle->setVisible(true);
    placeHandle(cursorHandle, hp);
  }
  stbState.row_count_per_page = visibleRows();

  // menu center aligned w/ center of visible part of selection (typical behavior on Android and iOS)
  if(gui) {
    /*if(selStart != selEnd && !contextMenu->isVisible() && !gui->pressedWidget)
      showMenu(gui);
    else*/ if(selChanged && selStart == selEnd && contextMenu->isVisible()) // e.g. after cut to clipboard
      gui->closeMenus();

    if(gui->currInputWidget == this && gui->nextInputWidget == this
        && (textChanged > LAYOUT_TEXT_CHANGE || selChanged) && textChanged < IME_TEXT_CHANGE) {
      //PLATFORM_LOG("doUpdate() is calling setImeText() with text = %s, textChanged = %d and selChanged = %d\n",
      //             utf32_to_utf8(currText).c_str(), textChanged, selChanged);
      gui->setImeText(utf32_to_utf8(currText).c_str(), selStart, selEnd);
    }
  }

  bool notifySel = onSelectionChanged && (selChanged || stbState.cursor != cursorPos);
  if(textChanged >= USER_TEXT_CHANGE && onChanged)
    onChanged(text().c_str());
  textChanged = NO_TEXT_CHANGE;
  cursorPos = stbState.cursor;
  if(notifySel)
    onSelectionChanged();
}

/// Static methods ///

// stb_textedit only calls this w/ start_i = start of a row
void TextEdit::stbLayout(StbTexteditRow* row, TextEdit* self, int start_i)
{
  int r = self->rowOf(start_i);
  row->num_chars = self->rows[r].end - start_i;
  row->x0 = self->rowCaretX(r, start_i);
  row->x1 = self->rowCaretX(r, self->rowTextEnd(r));
  row->baseline_y_delta = self->lineHeight;
  row->ymin = 0;
  row->ymax = self->lineHeight;
}

// width of char, as distance between caret positions before and after it
float TextEdit::stbCharWidth(TextEdit* self, int line_start_idx, int char_idx)
{
  int r = self->rowOf(line_start_idx);
  int idx = line_start_idx + char_idx;
  if(idx >= self->rowTextEnd(r)) return 0;  // newline
  return self->rowCaretX(r, idx + 1) - self->rowCaretX(r, idx);
}

int TextEdit::stbDeleteText(TextEdit* self, int pos, int num)
{
  self->currText.erase(pos, num);
  self->textChanged = USER_TEXT_CHANGE;
  return 1;  // true for success
}

int TextEdit::stbInsertText(TextEdit* self, int pos, STB_TEXTEDIT_CHARTYPE* newtext, int num)
{
  self->currText.insert(pos, newtext, num);
  self->textChanged = USER_TEXT_CHANGE;
  return 1;  // true for success
}

SvgNode* textEditInnerNode()
{
  static const char* textEditInnerSVG = R"#(
    <svg class="textbox-container" box-anchor="fill">
      <g class="textbox-content" box-anchor="fill" layout="box">
        <!-- invisible rect to ensure we get mouse events past end of <text>; also sets height -->
        <rect class="textedit-size-rect" box-anchor="hfill" fill="none" width="20" height="36"/>
        <!-- selection, text, and cursor in text coords, positioned by TextEdit (not layout) -->
        <g class="textedit-body" box-anchor="left top">
          <!-- invisible rect marking origin of text coords -->
          <rect class="textedit-anchor" fill="none" width="1" height="1"/>
          <path class="text-selection-bg" d=""/>
          <text class="textedit-empty-text weak"></text>
          <text class="textedit-text"></text>
          <rect class="text-cursor" display="none" x="-1" y="0" width="1.5" height="20"/>
        </g>
      </g>

      <g class="selend-handle cursor-handle" display="none" position="absolute" top="100%" left="0">
        <rect fill="none" width="16" height="28"/>
        <circle cx="8" cy="8" r="8"/>
      </g>
      <g class="selstart-handle cursor-handle" display="none" position="absolute" top="100%" left="0">
        <rect fill="none" width="16" height="28"/>
        <circle cx="8" cy="8" r="8"/>
      </g>

    </svg>
  )#";
  static std::unique_ptr<SvgNode> proto;
  if(!proto)
    proto.reset(loadSVGFragment(textEditInnerSVG));

  return proto->clone();
}

TextEdit* createTextEdit(int width)
{
  SvgNode* textEditNode = widgetNode("#textedit");
  textEditNode->asContainerNode()->addChild(textEditInnerNode());
  if(width < 0)
    textEditNode->setAttribute("box-anchor", "hfill");
  else if(width > 0) {
    SvgRect* node = static_cast<SvgRect*>(textEditNode->selectFirst(".min-width-rect"));
    node->setRect(Rect::wh(width, node->getRect().height()));
  }
  TextEdit* widget = new TextEdit(textEditNode);
  setupFocusable(widget);
  return widget;
}

// SpinBox with editable text
// - if stepdigits is true, up/down arrow keys will inc/dec the digit ahead of the cursor
SpinBox* createTextSpinBox(real val, real inc, real min, real max, const char* format, real minwidth, bool stepdigits)
{
  SvgG* spinBoxNode = static_cast<SvgG*>(widgetNode("#spinbox"));
  SvgG* textEditNode = static_cast<SvgG*>(spinBoxNode->selectFirst(".textbox"));
  textEditNode->addChild(textEditInnerNode());

  TextEdit* textEdit = new TextEdit(textEditNode);
  SpinBox* spinBox = new SpinBox(spinBoxNode, val, inc, min, max, format);
  setupFocusable(spinBox);
  spinBox->addHandler([=](SvgGui* gui, SDL_Event* event){
    if(event->type == SDL_KEYDOWN && event->key.keysym.sym == SDLK_RETURN) {
      spinBox->updateValueFromText(textEdit->text().c_str());
      textEdit->sdlEvent(gui, event);  // forward event to clear focus
      return true;
    }
    // apply typed value when focus is lost (e.g. by tapping another field - on mobile, Enter is rarely used);
    //  SpinBox's handler (which runs after this one) then resets text to value, so invalid text is reverted
    if(event->type == SvgGui::FOCUS_LOST)
      spinBox->updateValueFromText(textEdit->text().c_str());  // and continue to other handlers
    else if(stepdigits && event->type == SDL_KEYDOWN &&
        (event->key.keysym.sym == SDLK_UP || event->key.keysym.sym == SDLK_DOWN)) {
      // find units of digit in front of cursor
      std::string s = textEdit->text();
      auto decimal = s.find_first_of('.');
      int curpos = textEdit->getCursorPos();
      if(decimal == std::string::npos) { decimal = s.size(); }
      else if(curpos == decimal+1) { --curpos; }  // jump over decimal point
      else if(curpos > decimal) { ++decimal; }
      real step = std::pow(10., int(decimal) - curpos);
      spinBox->updateValueFromText(s.c_str());  // ensure value matches string
      spinBox->updateValue(spinBox->value() + (event->key.keysym.sym == SDLK_UP ? step : -step));
      curpos += int(textEdit->text().size()) - int(s.size());  // maintain cursor pos if digit added or removed
      textEdit->setCursorPos(curpos);  // need to restore cursor pos after updateValue()
      return true;
    }
    //else if(event->type == SvgGui::FOCUS_GAINED && event->user.code == SvgGui::REASON_PRESSED) {
    //  // select all when tapped ... not sure if this is desireable or not
    //  textEdit->selectAll();
    //  if(gui->pressedWidget == textEdit)
    //    gui->pressedWidget = NULL;  // to prevent finger up from clearing selection
    //}
    return false;
  });

  if(minwidth > 0)
    setMinWidth(spinBox, minwidth);
  return spinBox;
}

ComboBox* createTextComboBox(const std::vector<std::string>& items)
{
  SvgG* comboBoxNode = static_cast<SvgG*>(widgetNode("#combobox"));
  SvgG* textEditNode = static_cast<SvgG*>(comboBoxNode->selectFirst(".textbox"));
  textEditNode->addChild(textEditInnerNode());

  TextEdit* textEdit = new TextEdit(textEditNode);
  ComboBox* comboBox = new ComboBox(comboBoxNode, items);
  setupFocusable(comboBox);  //comboBox->isFocusable = true; textEdit->isFocusable = false;
  textEdit->onChanged = [comboBox](const char* s){ comboBox->updateFromText(s); };
  return comboBox;
}
