#pragma once
#include "widgets.h"

#define STB_TEXTEDIT_CHARTYPE   char32_t
#define STB_TEXTEDIT_STRING     TextEdit

// get the base type
#include "stb/stb_textedit.h"


class TextEdit : public TextBox
{
public:
  TextEdit(SvgNode* n);
  void setText(const char* s) override;
  std::string text() const override;
  const char* typeName() const override { return "textedit"; }
  const std::u32string& u32string() const { return currText; }
  bool isEditable() const override { return true; }
  void selectAll();
  // editing actions, as for Ctrl+Z, Y, X, C, V; cut and copy w/ all = true use all text if no selection
  void undo();
  void redo();
  void cut(bool all = false);
  bool copy(bool all = false);  // returns false if no selection
  void paste();
  void setEmptyText(const char* s) { emptyTextNode->setText(s); }
  int getCursorPos() const { return cursorPos; }
  void setCursorPos(int pos);
  // selection anchor and end (end == cursor pos; equal if no selection), as char (UTF-32) indices
  int selectionStart() const { return selStart; }
  int selectionEnd() const { return selEnd; }
  // caret (insertion point) before char idx, in global coords (as Widget::node->bounds()); for tests, etc.
  Rect caretRect(int idx) const;

  // multi-line mode: Return inserts newline (Ctrl+Return and Esc are passed on, e.g. to dialog), text is
  //  wrapped to width, Home/End move to start/end of row, Up/Down/PageUp/PageDown move between rows; height
  //  grows w/ number of rows from minRows up to maxRows (0 for no limit), after which text scrolls vertically;
  //  maxRows < 0 to fill available height (sets box-anchor to fill; minRows sets min height);
  //  call before setting text (clears undo history); not supported w/ password mode
  void setMultiline(int minRows = 3, int maxRows = 0);
  bool isMultiline() const { return !stbState.single_line; }
  int numRows() const { return int(rows.size()); }  // displayed rows (incl. wrapped rows)

  static void stbLayout(StbTexteditRow* row, TextEdit* self, int start_i);
  static float stbCharWidth(TextEdit* self, int line_start_idx, int char_idx);
  static int stbInsertText(TextEdit* self, int pos, STB_TEXTEDIT_CHARTYPE* newtext, int num);
  static int stbDeleteText(TextEdit* self, int pos, int num);

  std::function<void(const char*)> onChanged;
  std::function<void()> onSelectionChanged;  // cursor position or selection changed (incl. due to text change)

  int maxLength = defaultMaxLength;
  enum {NORMAL=0, READ_ONLY=1, PASSWORD=2, PASSWORD_SHOWLAST=3} editMode = NORMAL;
  const char* passChar = u8"\u2022";
  bool clearFocusOnDone = true;  // Enter (single-line only) or Esc keys

  static int defaultMaxLength;
  static int defaultMultilineMaxLength;

private:
  // displayed row: chars [start, end) of currText, incl. trailing '\n' if any; x0 is x position of row in
  //  glyphPos (non-zero for rows after a soft (wrapping) line break)
  struct Row {
    int start, end;
    real x0;
    bool operator==(const Row& o) const { return start == o.start && end == o.end && x0 == o.x0; }
  };

  void doUpdate();
  bool sdlEventFn(SvgGui* gui, SDL_Event* event);
  bool isReadOnly() const { return editMode == READ_ONLY; }
  bool isPassword() const { return editMode == PASSWORD || editMode == PASSWORD_SHOWLAST; }
  void showMenu(SvgGui* gui);
  std::u32string displayText() const;

  // layout of text, in "text coords": origin at left edge of first row's line box, row r spans
  //  [r*lineHeight, (r+1)*lineHeight) vertically
  void measureText();
  static std::vector<Row> wrapRows(const std::u32string& text, const std::vector<GlyphPosition>& gpos, real wrapw);
  bool layoutRows();
  void buildTextNodes();
  int rowOf(int idx) const;
  int rowTextEnd(int r) const;
  real rowCaretX(int r, int idx) const;
  Point caretPos(int idx) const;
  Point textOrigin() const;  // origin of text coords in global coords
  void clickAt(Point global, bool drag);
  void moveToRowEdge(bool end, bool shift);
  void moveRows(int dr, bool shift);
  real handleOffsetY() const { return 8 + lineHeight/2; }  // finger on handle (below caret) to middle of row
  Point textOffset() const;
  int visibleRows() const;
  void updateScroll();
  void requestRelayout();

  Menu* contextMenu;
  Button* ctxPaste;
  Button* ctxSelAll;
  Button* ctxCut;
  Button* ctxCopy;
  Widget* cursor;
  Widget* textBody;
  Widget* contents;
  AbsPosWidget* cursorHandle;
  AbsPosWidget* selStartHandle;
  SvgPath* selectionBG;
  SvgRect* anchorRect;
  SvgRect* sizeRect;
  SvgText* emptyTextNode;
  std::u32string currText;
  std::vector<GlyphPosition> glyphPos;
  std::vector<Row> rows;
  int textChanged = 0;
  int selStart = 0;
  int selEnd = 0;
  int cursorPos = 0;
  int ensureVisibleIdx = -1;  // char index to scroll into view at next updateScroll()
  bool noScrollToCursor = false;  // don't scroll to cursor on next update (e.g. for selectAll())
  bool inLayout = false;
  int appliedRows = 1;  // visibleRows() for last layout
  bool rowsDirty = false;  // rows changed (by rewrap) since last doUpdate()
  Timer* relayoutTimer = NULL;
  int minRows = 1;
  int maxRows = 1;
  real ascent = 0;
  real fontSampleW = 0;  // see SvgPainter::textMetrics(); detects font changes that don't change ascent, etc.
  real lineHeight = 0;
  real baseHeight = 36;  // height of single-line edit
  real padY = 0;  // padding above and below text (padX is constant)
  Point scroll;  // scroll offset in text coords
  Rect viewRect;  // size of visible area (container)
  Point prevPos;
  bool showLastChar = false;  // for password edit
  STB_TexteditState stbState;

  enum { NO_TEXT_CHANGE = 0, LAYOUT_TEXT_CHANGE, SET_TEXT_CHANGE, USER_TEXT_CHANGE, IME_TEXT_CHANGE };
};

SvgNode* textEditInnerNode();
TextEdit* createTextEdit(int width=0);
SpinBox* createTextSpinBox(real val=0, real inc=1,
    real min=-INFINITY, real max=INFINITY, const char* format="", real minwidth=0, bool stepdigits=false);
ComboBox* createTextComboBox(const std::vector<std::string>& items);
