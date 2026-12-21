// macOS (Cocoa) platform layer for ugui apps (see svggui_platform.h for the platform API)
// - main() sets up NSApplication and calls app's appMain() on the main thread; platformProcessEvents() pumps
//   NSApp events, during which Cocoa calls our view and delegate handlers, which queue SDL events as tasks;
//   tasks are run after each native event is dispatched (not from within Cocoa callbacks), so event handlers
//   can run nested event loops
// - rendering: OpenGL 4.1 core profile (NSOpenGLContext) or SW (app draws to platformGetSWFramebuffer(), we set
//   as layer contents); window size and mouse coords are in pixels (backing store); window position
//   (platformGetWindowPos()) and display bounds are in points, relative to top left of display
// - Command key is reported as Ctrl (KMOD_CTRL, SDLK_LCTRL/RCTRL) so app's Ctrl shortcuts work as Cmd shortcuts
//   and Control key as GUI (KMOD_GUI); Control + click is reported as right click
// - mouse wheel and trackpad scroll are sent in 1/120 units (as Windows); trackpad pinch is sent as mouse
//   wheel and trackpad rotate as mouse wheel w/ Alt
// - tablet (pen) input from Write's macoshelper.m
// - no app-specific code here

// MacTypes.h types (Point, Rect, normal) conflict w/ usvg types
#define Point MacTypes_Point
#define Rect MacTypes_Rect
#define normal MacTypes_normal
#import <Cocoa/Cocoa.h>
#import <Carbon/Carbon.h>  // kVK_* key codes only
#import <QuartzCore/QuartzCore.h>
#undef Point
#undef Rect
#undef normal
#include <OpenGL/gl3.h>
#include <algorithm>
#include <atomic>
#include <climits>
#include <cmath>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "ugui/svggui_platform.h"
#include "usvg/image.h"
#include "ulib/platformutil.h"
#include "ulib/threadutil.h"

#define LOGE PLATFORM_LOG

// NSOpenGL* (and NSView GL methods) are deprecated since macOS 10.14, but remain the only way to use OpenGL
#pragma clang diagnostic ignored "-Wdeprecated-declarations"

@class MacView;

struct SDL_Window {
  NSWindow* win = nil;
  MacView* view = nil;
  NSOpenGLContext* glCtx = nil;
  NSOpenGLContext* auxCtx = nil;  // GL_SHARED_CTX
  int width = 0, height = 0;  // pixels
  // SW rendering
  std::vector<uint32_t> swPixels;
  int swWidth = 0, swHeight = 0;
};

static SDL_Window macContext;

// tasks and events pushed by app (possibly from other threads) via platformRunOnAppThread() and
//  SDL_PushEvent/SDL_PeepEvents and events from Cocoa handlers; events are queued as tasks so everything is run
//  in order
static ThreadSafeQueue< std::function<void()> > taskQueue;
static std::thread::id mainThreadId;
static void (*eventHandler)(SDL_Event*) = NULL;
// set when a wake event has been posted and not yet seen by platformProcessEvents(), to avoid flooding queue
static std::atomic<bool> wakePending{false};
static constexpr short WAKE_EVENT_SUBTYPE = 0x5547;  // "UG"
// set while in nextEventMatchingMask: (main thread only): Cocoa calls some handlers from there instead of from
//  sendEvent: (e.g. Apple Events such as Quit, Core Location updates, main dispatch queue blocks), so a task
//  queued by them needs a wake event, else it waits for the next unrelated event
static int inNextEvent = 0;

void platformSetEventHandler(void (*fn)(SDL_Event*)) { eventHandler = fn; }

// last non-maximized, non-fullscreen frame (top left in global top-left-origin points) and content size (points)
static struct { bool maximized = false; int x = 0, y = 0, w = 0, h = 0; } winGeom;

void PLATFORM_WakeEventLoop(void)
{
  if(!NSApp || wakePending.exchange(true)) { return; }
  // autoreleasepool needed because this can be called from a different thread
  @autoreleasepool {
    NSEvent* event = [NSEvent otherEventWithType:NSEventTypeApplicationDefined location:NSMakePoint(0,0)
        modifierFlags:0 timestamp:0.0 windowNumber:0 context:nil subtype:WAKE_EVENT_SUBTYPE data1:0 data2:0];
    [NSApp postEvent:event atStart:NO];
  }
}

// SDL

Uint32 SDL_GetTicks()
{
  static Timestamp t0 = mSecSinceEpoch();
  return mSecSinceEpoch() - t0;
}

int SDL_PeepEvents(SDL_Event* events, int numevents, SDL_eventaction action, Uint32 minType, Uint32 maxType)
{
  if(action != SDL_ADDEVENT) return 0;
  for(int ii = 0; ii < numevents; ++ii)
    taskQueue.push_back([event = events[ii]]() mutable { if(eventHandler) { eventHandler(&event); } });
  if(inNextEvent || std::this_thread::get_id() != mainThreadId)
    PLATFORM_WakeEventLoop();
  return numevents;
}

int SDL_PushEvent(SDL_Event* event)
{
  return SDL_PeepEvents(event, 1, SDL_ADDEVENT, 0, 0);
}

void platformRunOnAppThread(std::function<void()> fn)
{
  taskQueue.push_back(std::move(fn));
  if(inNextEvent || std::this_thread::get_id() != mainThreadId)
    PLATFORM_WakeEventLoop();
}

// run w/o holding lock (pop_front() releases it), since task may push events or enter nested event loop
static bool runQueuedTask()
{
  std::function<void()> task;
  if(!taskQueue.pop_front(task)) { return false; }
  task();
  return true;
}

static void pushWindowEvent(Uint8 type, int data1 = 0, int data2 = 0)
{
  SDL_Event event = {0};
  event.type = SDL_WINDOWEVENT;
  event.window.timestamp = SDL_GetTicks();
  event.window.event = type;
  event.window.data1 = data1;
  event.window.data2 = data2;
  SDL_PushEvent(&event);
}

char* SDL_GetClipboardText()
{
  @autoreleasepool {
    NSString* str = [[NSPasteboard generalPasteboard] stringForType:NSPasteboardTypeString];
    return strdup(str ? str.UTF8String : "");
  }
}

SDL_bool SDL_HasClipboardText()
{
  @autoreleasepool {
    NSString* str = [[NSPasteboard generalPasteboard] stringForType:NSPasteboardTypeString];
    return str && str.length > 0 ? SDL_TRUE : SDL_FALSE;
  }
}

int SDL_SetClipboardText(const char* text)
{
  @autoreleasepool {
    NSPasteboard* pb = [NSPasteboard generalPasteboard];
    [pb clearContents];
    [pb setString:@(text ? text : "") forType:NSPasteboardTypeString];
  }
  return 0;
}

void SDL_free(void* mem) { free(mem); }

static SDL_Keymod currKeymod = KMOD_NONE;
SDL_Keymod SDL_GetModState() { return currKeymod; }

// text input is active by default on desktop (as in SDL); while inactive, SDL_TEXTINPUT events are not sent and
//  key events are not passed to input method
static bool textInputActive = true;
static SDL_Rect textInputRect = {0, 0, 0, 0};  // pixels; for positioning IME candidate window

void SDL_SetTextInputRect(SDL_Rect* rect) { if(rect) { textInputRect = *rect; } }
SDL_bool SDL_IsTextInputActive() { return textInputActive ? SDL_TRUE : SDL_FALSE; }
void SDL_StartTextInput() { textInputActive = true; }
void SDL_StopTextInput()
{
  textInputActive = false;
  @autoreleasepool {
    if(macContext.view) { [[NSTextInputContext currentInputContext] discardMarkedText]; }
  }
}

void SDL_RaiseWindow(SDL_Window* window)
{
  @autoreleasepool { [macContext.win makeKeyAndOrderFront:nil]; }
}

void SDL_SetWindowTitle(SDL_Window* win, const char* title)
{
  @autoreleasepool { if(macContext.win) { macContext.win.title = @(title); } }
}

void SDL_GetWindowSize(SDL_Window* win, int* w, int* h)
{
  if(w) { *w = macContext.width; }
  if(h) { *h = macContext.height; }
}

// global coords w/ origin at top left of primary display (screens[0]), y down, in points
static NSRect toTopLeftCoords(NSRect r)
{
  NSArray<NSScreen*>* screens = [NSScreen screens];
  CGFloat primaryH = screens.count > 0 ? NSHeight(screens[0].frame) : 0;
  return NSMakeRect(NSMinX(r), primaryH - NSMaxY(r), NSWidth(r), NSHeight(r));
}

static NSRect fromTopLeftCoords(NSRect r)
{
  return toTopLeftCoords(r);  // the transformation is its own inverse
}

void SDL_GetWindowPosition(SDL_Window* win, int* x, int* y)
{
  @autoreleasepool {
    NSRect r = toTopLeftCoords([macContext.win contentRectForFrameRect:macContext.win.frame]);
    if(x) { *x = int(NSMinX(r)); }
    if(y) { *y = int(NSMinY(r)); }
  }
}

void SDL_DestroyWindow(SDL_Window* win) {}
SDL_Window* SDL_GetWindowFromID(Uint32 id) { return NULL; }

int SDL_GetDisplayBounds(int display, SDL_Rect* rect)
{
  @autoreleasepool {
    NSArray<NSScreen*>* screens = [NSScreen screens];
    if(display < 0 || display >= int(screens.count)) { return -1; }
    NSRect r = toTopLeftCoords(screens[display].frame);
    *rect = SDL_Rect{int(NSMinX(r)), int(NSMinY(r)), int(NSWidth(r)), int(NSHeight(r))};
  }
  return 0;
}

// nominal DPI: as Linux, assume 12 in display width (long side), applied to display size in pixels
int SDL_GetDisplayDPI(int displayIndex, float* ddpi, float* hdpi, float* vdpi)
{
  float dpi = 0;
  @autoreleasepool {
    NSArray<NSScreen*>* screens = [NSScreen screens];
    if(displayIndex < 0 || displayIndex >= int(screens.count)) { return -1; }
    NSScreen* screen = screens[displayIndex];
    NSRect r = screen.frame;
    dpi = std::max(NSWidth(r), NSHeight(r))*screen.backingScaleFactor/12.0f;
  }
  if(dpi <= 0) { return -1; }
  if(ddpi) { *ddpi = dpi; }
  if(hdpi) { *hdpi = dpi; }
  if(vdpi) { *vdpi = dpi; }
  return 0;
}

// index of screen containing (most of) window, or nearest to rect (top left coords) if not on any screen
static int screenForRect(NSRect r)
{
  NSArray<NSScreen*>* screens = [NSScreen screens];
  int best = 0;
  double bestScore = -1e30;
  double cx = NSMidX(r), cy = NSMidY(r);
  for(NSUInteger ii = 0; ii < screens.count; ++ii) {
    NSRect s = toTopLeftCoords(screens[ii].frame);
    NSRect isect = NSIntersectionRect(s, r);
    double area = NSWidth(isect)*NSHeight(isect);
    double dx = cx < NSMinX(s) ? NSMinX(s) - cx : (cx > NSMaxX(s) ? cx - NSMaxX(s) : 0);
    double dy = cy < NSMinY(s) ? NSMinY(s) - cy : (cy > NSMaxY(s) ? cy - NSMaxY(s) : 0);
    double score = area > 0 ? area : -(dx*dx + dy*dy);
    if(score > bestScore) { bestScore = score; best = int(ii); }
  }
  return best;
}

int SDL_GetWindowDisplayIndex(SDL_Window* win)
{
  @autoreleasepool {
    if(!macContext.win) { return 0; }
    return screenForRect(toTopLeftCoords(macContext.win.frame));
  }
}

void SDL_GL_SwapWindow(SDL_Window* win)
{
  [macContext.glCtx flushBuffer];
}

// input

static NSPoint eventPosPx(NSEvent* event)
{
  NSView* view = (NSView*)macContext.view;
  NSPoint p = [view convertPoint:event.locationInWindow fromView:nil];
  NSPoint px = [view convertPointToBacking:p];  // backing coords: y up
  return NSMakePoint(px.x, macContext.height - px.y);
}

static unsigned int penPointerType = PenPointerPen;
static unsigned int prevTabletButtons = 0;
static unsigned int prevMouseButtons = 0;
static bool ctrlClick = false;  // Control + left click reported as right click
static NSCursor* currCursor = nil;  // set by platformSetCursor(); nil for default (arrow)

// [event subtype] throws exception if event is not mouse event, so only check for mouse events
static void handleMouseEvent(NSEvent* event, bool isMouseEvt)
{
  NSEventType type = event.type;
  bool isTablet = type == NSEventTypeTabletPoint || (isMouseEvt && event.subtype == NSEventSubtypeTabletPoint);
  if(type == NSEventTypeTabletProximity || (isMouseEvt && event.subtype == NSEventSubtypeTabletProximity)) {
    NSEvent.mouseCoalescingEnabled = NO;  // reenabled by system sometimes, so set every time
    if(event.isEnteringProximity)
      penPointerType = event.pointingDeviceType == NSPointingDeviceTypeEraser ? PenPointerEraser : PenPointerPen;
    return;  // no event to send
  }

  NSPoint pos = eventPosPx(event);
  SDL_Event sdlevent = {0};
  sdlevent.tfinger.timestamp = SDL_GetTicks();
  sdlevent.tfinger.x = pos.x;
  sdlevent.tfinger.y = pos.y;
  if(isTablet) {
    NSEventButtonMask buttons = event.buttonMask;
    unsigned int sdlButtons = (buttons & NSEventButtonMaskPenTip) ? SDL_BUTTON_LMASK : 0;
    if(buttons & NSEventButtonMaskPenLowerSide) { sdlButtons |= SDL_BUTTON_RMASK; }
    if(buttons & NSEventButtonMaskPenUpperSide) { sdlButtons |= SDL_BUTTON_RMASK; }
    // as Linux: down/up determined by pen tip (left button)
    Uint32 evtype = SDL_FINGERMOTION;
    if((sdlButtons & SDL_BUTTON_LMASK) != (prevTabletButtons & SDL_BUTTON_LMASK))
      evtype = (sdlButtons & SDL_BUTTON_LMASK) ? SDL_FINGERDOWN : SDL_FINGERUP;
    sdlevent.type = evtype;
    sdlevent.tfinger.touchId = penPointerType;
    sdlevent.tfinger.pressure = event.pressure;
    sdlevent.tfinger.fingerId = evtype == SDL_FINGERMOTION ? sdlButtons : (sdlButtons ^ prevTabletButtons);
    NSPoint tilt = event.tilt;  // -1 to 1
    sdlevent.tfinger.dx = tilt.x;
    sdlevent.tfinger.dy = -tilt.y;
    prevTabletButtons = sdlButtons;
  }
  else {
    NSUInteger buttons = [NSEvent pressedMouseButtons];
    // Control + left click -> right click
    if(type == NSEventTypeLeftMouseDown)
      ctrlClick = (event.modifierFlags & NSEventModifierFlagControl) != 0;
    unsigned int sdlButtons = (buttons & 0x01) ? (ctrlClick ? SDL_BUTTON_RMASK : SDL_BUTTON_LMASK) : 0;
    if(buttons & 0x02) { sdlButtons |= SDL_BUTTON_RMASK; }
    if(buttons & 0x04) { sdlButtons |= SDL_BUTTON_MMASK; }
    if(buttons & 0x08) { sdlButtons |= SDL_BUTTON_X1MASK; }
    if(buttons & 0x10) { sdlButtons |= SDL_BUTTON_X2MASK; }
    if(!(buttons & 0x01)) { ctrlClick = false; }
    unsigned int changed = sdlButtons ^ prevMouseButtons;
    Uint32 evtype = SDL_FINGERMOTION;
    if(changed)
      evtype = (sdlButtons & changed) ? SDL_FINGERDOWN : SDL_FINGERUP;
    sdlevent.type = evtype;
    sdlevent.tfinger.touchId = SDL_TOUCH_MOUSEID;
    sdlevent.tfinger.pressure = 1;
    sdlevent.tfinger.fingerId = evtype == SDL_FINGERMOTION ? sdlButtons : changed;
    prevMouseButtons = sdlButtons;
  }
  // PeepEvents bypasses gesture recognizer and event filters
  SDL_PeepEvents(&sdlevent, 1, SDL_ADDEVENT, 0, 0);
}

static void pushWheelEvent(int x, int y, int mods)
{
  if(x == 0 && y == 0) { return; }
  SDL_Event event = {0};
  event.type = SDL_MOUSEWHEEL;
  event.wheel.timestamp = SDL_GetTicks();
  event.wheel.x = x;
  event.wheel.y = y;
  // as Linux: mods are passed in high bits of direction since mod state when event is processed may differ
  event.wheel.direction = SDL_MOUSEWHEEL_NORMAL | (mods << 16);
  SDL_PeepEvents(&event, 1, SDL_ADDEVENT, 0, 0);
}

// Map macOS virtual key code to SDL_Keycode; for character keys, the character for current layout w/o modifiers
//  is used (so shortcuts follow layout, as w/ X11 keysyms)
static SDL_Keycode keyCodeToSDLK(NSEvent* event)
{
  switch(event.keyCode) {
  case kVK_Return: return SDLK_RETURN;
  case kVK_ANSI_KeypadEnter: return SDLK_KP_ENTER;
  case kVK_Tab: return SDLK_TAB;
  case kVK_Space: return SDLK_SPACE;
  case kVK_Delete: return SDLK_BACKSPACE;
  case kVK_ForwardDelete: return SDLK_DELETE;
  case kVK_Escape: return SDLK_ESCAPE;
  // Command reported as Ctrl and Control as GUI (see top)
  case kVK_Command: return SDLK_LCTRL;
  case kVK_RightCommand: return SDLK_RCTRL;
  case kVK_Control: return SDLK_LGUI;
  case kVK_RightControl: return SDLK_RGUI;
  case kVK_Shift: return SDLK_LSHIFT;
  case kVK_RightShift: return SDLK_RSHIFT;
  case kVK_Option: return SDLK_LALT;
  case kVK_RightOption: return SDLK_RALT;
  case kVK_CapsLock: return SDLK_CAPSLOCK;
  case kVK_LeftArrow: return SDLK_LEFT;
  case kVK_RightArrow: return SDLK_RIGHT;
  case kVK_UpArrow: return SDLK_UP;
  case kVK_DownArrow: return SDLK_DOWN;
  case kVK_Home: return SDLK_HOME;
  case kVK_End: return SDLK_END;
  case kVK_PageUp: return SDLK_PAGEUP;
  case kVK_PageDown: return SDLK_PAGEDOWN;
  case kVK_Help: return SDLK_INSERT;
  case kVK_ANSI_KeypadClear: return SDLK_NUMLOCKCLEAR;
  case kVK_F1: return SDLK_F1;
  case kVK_F2: return SDLK_F2;
  case kVK_F3: return SDLK_F3;
  case kVK_F4: return SDLK_F4;
  case kVK_F5: return SDLK_F5;
  case kVK_F6: return SDLK_F6;
  case kVK_F7: return SDLK_F7;
  case kVK_F8: return SDLK_F8;
  case kVK_F9: return SDLK_F9;
  case kVK_F10: return SDLK_F10;
  case kVK_F11: return SDLK_F11;
  case kVK_F12: return SDLK_F12;
  default: break;
  }
  if(event.type != NSEventTypeKeyDown && event.type != NSEventTypeKeyUp) { return SDLK_UNKNOWN; }
  NSString* chars = [event charactersByApplyingModifiers:0];
  if(chars.length == 1) {
    unichar c = [chars characterAtIndex:0];
    if(c >= 'A' && c <= 'Z') { return SDL_Keycode(c - 'A' + 'a'); }
    if(c > ' ' && c <= '~') { return SDL_Keycode(c); }
  }
  return SDLK_UNKNOWN;
}

static SDL_Keymod keymodFromFlags(NSEventModifierFlags flags)
{
  int mod = KMOD_NONE;
  if(flags & NSEventModifierFlagShift) { mod |= KMOD_LSHIFT; }
  if(flags & NSEventModifierFlagCommand) { mod |= KMOD_LCTRL; }
  if(flags & NSEventModifierFlagControl) { mod |= KMOD_LGUI; }
  if(flags & NSEventModifierFlagOption) { mod |= KMOD_LALT; }
  if(flags & NSEventModifierFlagCapsLock) { mod |= KMOD_CAPS; }
  return SDL_Keymod(mod);
}

static void pushKeyEvent(NSEvent* event, bool down, SDL_Keycode sym)
{
  SDL_Event sdlevent = {0};
  sdlevent.key.type = down ? SDL_KEYDOWN : SDL_KEYUP;
  sdlevent.key.timestamp = SDL_GetTicks();
  sdlevent.key.state = down ? SDL_PRESSED : SDL_RELEASED;
  sdlevent.key.repeat = (down && event.type != NSEventTypeFlagsChanged && event.isARepeat) ? 1 : 0;
  sdlevent.key.keysym.scancode = (SDL_Scancode)event.keyCode;
  sdlevent.key.keysym.sym = sym;
  sdlevent.key.keysym.mod = currKeymod;
  SDL_PushEvent(&sdlevent);
}

static void pushTextInput(NSString* str)
{
  // split into events w/o splitting UTF-8 sequences (composed character sequences, actually)
  std::string buff;
  auto flush = [&](){
    if(buff.empty()) { return; }
    SDL_Event event = {0};
    event.text.type = SDL_TEXTINPUT;
    event.text.timestamp = SDL_GetTicks();
    strncpy(event.text.text, buff.c_str(), SDL_TEXTINPUTEVENT_TEXT_SIZE - 1);
    SDL_PushEvent(&event);
    buff.clear();
  };
  for(NSUInteger ii = 0; ii < str.length;) {
    NSRange r = [str rangeOfComposedCharacterSequenceAtIndex:ii];
    ii = NSMaxRange(r);
    const char* utf8 = [str substringWithRange:r].UTF8String;
    uint8_t c0 = uint8_t(utf8[0]);
    if(c0 < 0x20 || c0 == 0x7F) { continue; }  // control chars are sent as key events only
    if(strncmp(utf8, "\xEF\x9C", 2) == 0 || strncmp(utf8, "\xEF\x9D", 2) == 0) { continue; }  // NS*FunctionKey
    size_t len = strlen(utf8);
    if(buff.size() + len > SDL_TEXTINPUTEVENT_TEXT_SIZE - 1) { flush(); }
    if(len <= SDL_TEXTINPUTEVENT_TEXT_SIZE - 1) { buff.append(utf8); }
  }
  flush();
}

// view: GL surface (or layer for SW rendering) and input handling

@interface MacView : NSView <NSTextInputClient>
{
  NSTrackingArea* trackingArea;
  NSMutableAttributedString* markedText;
}
@end

@implementation MacView

- (instancetype)initWithFrame:(NSRect)frame
{
  if((self = [super initWithFrame:frame])) {
    markedText = [[NSMutableAttributedString alloc] init];
    [self registerForDraggedTypes:@[NSPasteboardTypeFileURL]];
  }
  return self;
}

- (BOOL)acceptsFirstResponder { return YES; }
- (BOOL)acceptsFirstMouse:(NSEvent*)event { return YES; }
- (BOOL)isOpaque { return YES; }
- (BOOL)wantsUpdateLayer { return macContext.glCtx == nil; }

- (void)updateTrackingAreas
{
  if(trackingArea) { [self removeTrackingArea:trackingArea]; }
  trackingArea = [[NSTrackingArea alloc] initWithRect:NSZeroRect options:(NSTrackingMouseEnteredAndExited |
      NSTrackingMouseMoved | NSTrackingActiveInKeyWindow | NSTrackingInVisibleRect | NSTrackingCursorUpdate)
      owner:self userInfo:nil];
  [self addTrackingArea:trackingArea];
  [super updateTrackingAreas];
}

- (void)updateSize
{
  NSRect px = [self convertRectToBacking:self.bounds];
  int w = int(NSWidth(px) + 0.5), h = int(NSHeight(px) + 0.5);
  if(macContext.glCtx) { [macContext.glCtx update]; }
  if(w != macContext.width || h != macContext.height) {
    macContext.width = w;
    macContext.height = h;
    pushWindowEvent(SDL_WINDOWEVENT_SIZE_CHANGED, w, h);
  }
}

- (void)setFrameSize:(NSSize)size { [super setFrameSize:size]; [self updateSize]; }
- (void)viewDidChangeBackingProperties { [super viewDidChangeBackingProperties]; [self updateSize]; }

- (void)drawRect:(NSRect)dirty { pushWindowEvent(SDL_WINDOWEVENT_EXPOSED); }
- (void)updateLayer { pushWindowEvent(SDL_WINDOWEVENT_EXPOSED); }

// mouse
- (void)mouseDown:(NSEvent*)event { handleMouseEvent(event, true); }
- (void)mouseUp:(NSEvent*)event { handleMouseEvent(event, true); }
- (void)mouseDragged:(NSEvent*)event { handleMouseEvent(event, true); }
- (void)mouseMoved:(NSEvent*)event { handleMouseEvent(event, true); }
- (void)rightMouseDown:(NSEvent*)event { handleMouseEvent(event, true); }
- (void)rightMouseUp:(NSEvent*)event { handleMouseEvent(event, true); }
- (void)rightMouseDragged:(NSEvent*)event { handleMouseEvent(event, true); }
- (void)otherMouseDown:(NSEvent*)event { handleMouseEvent(event, true); }
- (void)otherMouseUp:(NSEvent*)event { handleMouseEvent(event, true); }
- (void)otherMouseDragged:(NSEvent*)event { handleMouseEvent(event, true); }
// some drivers send NSEventTypeTabletPoint events instead of mouse events w/ NSEventSubtypeTabletPoint
- (void)tabletPoint:(NSEvent*)event { handleMouseEvent(event, false); }
- (void)tabletProximity:(NSEvent*)event { handleMouseEvent(event, false); }

- (void)mouseExited:(NSEvent*)event
{
  // clear hover state, unless button is held (we'll still get events until it is released)
  if([NSEvent pressedMouseButtons] == 0) { pushWindowEvent(SDL_WINDOWEVENT_LEAVE); }
}

- (void)cursorUpdate:(NSEvent*)event { [(currCursor ? currCursor : NSCursor.arrowCursor) set]; }

- (void)scrollWheel:(NSEvent*)event
{
  // report physical direction regardless of "natural scrolling" setting, so wheel away / fingers up is +y, as
  //  on other platforms
  double sign = event.isDirectionInvertedFromDevice ? -1 : 1;
  double dx = -event.scrollingDeltaX*sign, dy = event.scrollingDeltaY*sign;
  // precise (trackpad, Magic Mouse) deltas are in points; ~10 points per wheel line
  double scale = event.hasPreciseScrollingDeltas ? 12 : 120;
  pushWheelEvent(int(std::lround(dx*scale)), int(std::lround(dy*scale)), keymodFromFlags(event.modifierFlags));
}

- (void)magnifyWithEvent:(NSEvent*)event
{
  // app zooms by 1 + 0.05*y/120 per wheel event, so y = 2400*magnification gives zoom of 1 + magnification
  pushWheelEvent(0, int(std::lround(2400*event.magnification)), currKeymod & ~KMOD_ALT);
}

- (void)rotateWithEvent:(NSEvent*)event
{
  // app rotates by 0.05*y/120 radians per wheel event w/ Alt
  double y = -event.rotation*M_PI/180/0.05*120;
  pushWheelEvent(0, int(std::lround(y)), KMOD_LALT);
}

// keyboard
- (void)keyDown:(NSEvent*)event
{
  SDL_Keycode sym = keyCodeToSDLK(event);
  // while composing (marked text), keys go to input method only
  if(![self hasMarkedText])
    pushKeyEvent(event, true, sym);
  if(textInputActive && !(event.modifierFlags & NSEventModifierFlagCommand))
    [self interpretKeyEvents:@[event]];
}

- (void)keyUp:(NSEvent*)event
{
  pushKeyEvent(event, false, keyCodeToSDLK(event));
}

- (void)flagsChanged:(NSEvent*)event
{
  SDL_Keymod prev = currKeymod;
  currKeymod = keymodFromFlags(event.modifierFlags);
  SDL_Keycode sym = keyCodeToSDLK(event);
  if(sym == SDLK_UNKNOWN || currKeymod == prev) { return; }
  // key down if modifier bit for this key was set
  bool down = (currKeymod & ~prev) != 0;
  pushKeyEvent(event, down, sym);
}

// NSTextInputClient
- (void)insertText:(id)string replacementRange:(NSRange)replacementRange
{
  NSString* str = [string isKindOfClass:[NSAttributedString class]] ? [string string] : string;
  [markedText.mutableString setString:@""];
  if(textInputActive) { pushTextInput(str); }
}

// key events already sent for commands (Return, arrows, etc.), so nothing to do (and no beep)
- (void)doCommandBySelector:(SEL)selector {}

- (void)setMarkedText:(id)string selectedRange:(NSRange)selectedRange replacementRange:(NSRange)replacementRange
{
  if([string isKindOfClass:[NSAttributedString class]])
    [markedText setAttributedString:string];
  else
    [markedText.mutableString setString:string];
}

- (void)unmarkText { [markedText.mutableString setString:@""]; }
- (BOOL)hasMarkedText { return markedText.length > 0; }
- (NSRange)markedRange { return markedText.length > 0 ? NSMakeRange(0, markedText.length) : NSMakeRange(NSNotFound, 0); }
- (NSRange)selectedRange { return NSMakeRange(NSNotFound, 0); }
- (NSArray<NSAttributedStringKey>*)validAttributesForMarkedText { return @[]; }
- (NSAttributedString*)attributedSubstringForProposedRange:(NSRange)range actualRange:(NSRangePointer)actualRange { return nil; }
- (NSUInteger)characterIndexForPoint:(NSPoint)point { return NSNotFound; }

- (NSRect)firstRectForCharacterRange:(NSRange)range actualRange:(NSRangePointer)actualRange
{
  // textInputRect (pixels, y down) -> screen coords
  NSRect px = NSMakeRect(textInputRect.x, macContext.height - textInputRect.y - textInputRect.h,
      textInputRect.w, textInputRect.h);
  NSRect r = [self convertRectFromBacking:px];
  return [self.window convertRectToScreen:[self convertRect:r toView:nil]];
}

// drag and drop
- (NSDragOperation)draggingEntered:(id<NSDraggingInfo>)sender
{
  return [sender.draggingPasteboard canReadObjectForClasses:@[[NSURL class]]
      options:@{NSPasteboardURLReadingFileURLsOnlyKey: @YES}] ? NSDragOperationCopy : NSDragOperationNone;
}

- (BOOL)performDragOperation:(id<NSDraggingInfo>)sender
{
  NSArray<NSURL*>* urls = [sender.draggingPasteboard readObjectsForClasses:@[[NSURL class]]
      options:@{NSPasteboardURLReadingFileURLsOnlyKey: @YES}];
  if(!urls.count) { return NO; }
  // update mouse position for drop
  NSPoint p = [self convertPointToBacking:[self convertPoint:sender.draggingLocation fromView:nil]];
  SDL_Event event = {0};
  event.type = SDL_FINGERMOTION;
  event.tfinger.timestamp = SDL_GetTicks();
  event.tfinger.touchId = SDL_TOUCH_MOUSEID;
  event.tfinger.x = p.x;
  event.tfinger.y = macContext.height - p.y;
  SDL_PushEvent(&event);
  for(NSURL* url in urls) {
    event = {0};
    event.type = SDL_DROPFILE;
    event.drop.file = strdup(url.fileSystemRepresentation);
    SDL_PushEvent(&event);
  }
  return YES;
}

@end

// window delegate

static void updateWinGeom()
{
  NSWindow* win = macContext.win;
  if(!win) { return; }
  bool fullscreen = (win.styleMask & NSWindowStyleMaskFullScreen) != 0;
  if(fullscreen) { return; }
  winGeom.maximized = win.isZoomed;
  if(winGeom.maximized || win.isMiniaturized) { return; }  // keep previous normal geometry
  NSRect frame = toTopLeftCoords(win.frame);
  NSRect content = [win contentRectForFrameRect:win.frame];
  winGeom.x = int(NSMinX(frame));
  winGeom.y = int(NSMinY(frame));
  winGeom.w = int(NSWidth(content));
  winGeom.h = int(NSHeight(content));
}

@interface MacWindowDelegate : NSObject <NSWindowDelegate>
@end

@implementation MacWindowDelegate

- (BOOL)windowShouldClose:(NSWindow*)sender
{
  // app decides when to exit
  SDL_Event event = {0};
  event.type = SDL_QUIT;
  SDL_PushEvent(&event);
  return NO;
}

- (void)windowDidResize:(NSNotification*)notification { updateWinGeom(); }
- (void)windowDidMove:(NSNotification*)notification { updateWinGeom(); }

- (void)windowDidBecomeKey:(NSNotification*)notification
{
  currKeymod = keymodFromFlags([NSEvent modifierFlags]);
  pushWindowEvent(SDL_WINDOWEVENT_FOCUS_GAINED);
}

- (void)windowDidResignKey:(NSNotification*)notification
{
  currKeymod = KMOD_NONE;  // we won't get key events when not focused
  pushWindowEvent(SDL_WINDOWEVENT_FOCUS_LOST);
}

- (void)windowDidDeminiaturize:(NSNotification*)notification
{
  pushWindowEvent(SDL_WINDOWEVENT_RESTORED);
  pushWindowEvent(SDL_WINDOWEVENT_EXPOSED);
}

- (void)windowDidChangeOcclusionState:(NSNotification*)notification
{
  if(macContext.win.occlusionState & NSWindowOcclusionStateVisible)
    pushWindowEvent(SDL_WINDOWEVENT_EXPOSED);
}

@end

// app delegate

@interface MacAppDelegate : NSObject <NSApplicationDelegate>
@end

@implementation MacAppDelegate

// Quit menu item, Dock menu Quit, logout: app decides when to exit
- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication*)sender
{
  SDL_Event event = {0};
  event.type = SDL_QUIT;
  SDL_PushEvent(&event);
  return NSTerminateCancel;
}

// file opened from Finder (e.g. dropped on Dock icon)
- (void)application:(NSApplication*)sender openURLs:(NSArray<NSURL*>*)urls
{
  for(NSURL* url in urls) {
    if(!url.isFileURL) { continue; }
    SDL_Event event = {0};
    event.type = SDL_DROPFILE;
    event.drop.file = strdup(url.fileSystemRepresentation);
    SDL_PushEvent(&event);
  }
}

- (void)toggleFullScreen:(id)sender { [macContext.win toggleFullScreen:sender]; }

@end

static MacAppDelegate* appDelegate = nil;
static MacWindowDelegate* winDelegate = nil;

static void createMenus(NSString* appName)
{
  NSMenu* menubar = [[NSMenu alloc] init];
  NSMenuItem* appMenuItem = [[NSMenuItem alloc] init];
  [menubar addItem:appMenuItem];
  NSMenu* appMenu = [[NSMenu alloc] init];
  [appMenu addItemWithTitle:[@"About " stringByAppendingString:appName]
      action:@selector(orderFrontStandardAboutPanel:) keyEquivalent:@""];
  [appMenu addItem:[NSMenuItem separatorItem]];
  [appMenu addItemWithTitle:[@"Hide " stringByAppendingString:appName] action:@selector(hide:) keyEquivalent:@"h"];
  NSMenuItem* hideOthers = [appMenu addItemWithTitle:@"Hide Others"
      action:@selector(hideOtherApplications:) keyEquivalent:@"h"];
  hideOthers.keyEquivalentModifierMask = NSEventModifierFlagOption | NSEventModifierFlagCommand;
  [appMenu addItemWithTitle:@"Show All" action:@selector(unhideAllApplications:) keyEquivalent:@""];
  [appMenu addItem:[NSMenuItem separatorItem]];
  // no key equivalent: Cmd+Q is sent to app as Ctrl+Q (app's quit shortcut)
  [appMenu addItemWithTitle:[@"Quit " stringByAppendingString:appName] action:@selector(terminate:) keyEquivalent:@""];
  appMenuItem.submenu = appMenu;

  NSMenuItem* windowMenuItem = [[NSMenuItem alloc] init];
  [menubar addItem:windowMenuItem];
  NSMenu* windowMenu = [[NSMenu alloc] initWithTitle:@"Window"];
  [windowMenu addItemWithTitle:@"Minimize" action:@selector(performMiniaturize:) keyEquivalent:@"m"];
  [windowMenu addItemWithTitle:@"Zoom" action:@selector(performZoom:) keyEquivalent:@""];
  NSMenuItem* fs = [windowMenu addItemWithTitle:@"Enter Full Screen" action:@selector(toggleFullScreen:) keyEquivalent:@"f"];
  fs.keyEquivalentModifierMask = NSEventModifierFlagControl | NSEventModifierFlagCommand;
  windowMenuItem.submenu = windowMenu;

  NSApp.mainMenu = menubar;
  NSApp.windowsMenu = windowMenu;
}

// event loop

// reentrant: may be called from eventHandler (nested event loop)
bool platformProcessEvents(bool wait)
{
  for(;;) {
    bool any = false;
    // any wake event posted after this will cause wait to return
    wakePending = false;
    while(runQueuedTask()) { any = true; }
    for(;;) {
      @autoreleasepool {
        ++inNextEvent;
        NSEvent* event = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:(wait && !any ? NSDate.distantFuture : nil)
            inMode:NSDefaultRunLoopMode dequeue:YES];
        --inNextEvent;
        if(!event) { break; }
        any = true;
        wait = false;
        if(event.type == NSEventTypeApplicationDefined && event.subtype == WAKE_EVENT_SUBTYPE) {}
        // Cocoa doesn't send key up events to window while Command is pressed
        else if(event.type == NSEventTypeKeyUp && (event.modifierFlags & NSEventModifierFlagCommand))
          [event.window sendEvent:event];
        else
          [NSApp sendEvent:event];
      }
      while(runQueuedTask()) {}
    }
    if(any || !wait) { break; }
  }
  return true;
}

// rendering

PlatformFramebuffer platformGetSWFramebuffer()
{
  int w = macContext.width, h = macContext.height;
  if(w <= 0 || h <= 0) { return PlatformFramebuffer{}; }
  if(macContext.swWidth != w || macContext.swHeight != h) {
    macContext.swPixels.assign(size_t(w)*h, 0);
    macContext.swWidth = w;
    macContext.swHeight = h;
  }
  // RGBA bytes (little endian words: R in low byte)
  return PlatformFramebuffer{macContext.swPixels.data(), w, h, 0, 8, 16, 24};
}

void platformPresent()
{
  if(macContext.glCtx) {
    [macContext.glCtx flushBuffer];
    return;
  }
  if(macContext.swPixels.empty()) { return; }
  @autoreleasepool {
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGDataProviderRef provider = CGDataProviderCreateWithData(NULL, macContext.swPixels.data(),
        macContext.swPixels.size()*4, NULL);
    CGImageRef img = CGImageCreate(macContext.swWidth, macContext.swHeight, 8, 32, macContext.swWidth*4, cs,
        kCGImageAlphaNoneSkipLast | kCGBitmapByteOrderDefault, provider, NULL, false, kCGRenderingIntentDefault);
    // CGImage references pixels, which app may modify for next frame, so copy
    CGImageRef copy = CGImageCreateCopy(img);
    macContext.view.layer.contents = (__bridge id)copy;
    CGImageRelease(copy);
    CGImageRelease(img);
    CGDataProviderRelease(provider);
    CGColorSpaceRelease(cs);
  }
}

static NSOpenGLPixelFormat* createPixelFormat(int msaa)
{
  std::vector<NSOpenGLPixelFormatAttribute> attrs = {
    NSOpenGLPFAOpenGLProfile, NSOpenGLProfileVersion4_1Core,
    NSOpenGLPFADoubleBuffer,
    NSOpenGLPFAAccelerated,
    NSOpenGLPFAColorSize, 24,
#ifndef MAPS_TANGRAM_FBO
    NSOpenGLPFAAlphaSize, 8,
    NSOpenGLPFADepthSize, 24,
    NSOpenGLPFAStencilSize, 8,
#endif
  };
  if(msaa > 0) {
    attrs.insert(attrs.end(), {NSOpenGLPFAMultisample, NSOpenGLPFASampleBuffers, 1,
        NSOpenGLPFASamples, NSOpenGLPixelFormatAttribute(msaa)});
  }
  attrs.push_back(0);
  return [[NSOpenGLPixelFormat alloc] initWithAttributes:attrs.data()];
}

static bool initGL(PlatformConfig& cfg)
{
  NSOpenGLPixelFormat* pf = nil;
  // if requested MSAA samples aren't available, fall back to 4, 2, then no MSAA
  for(int msaa : {cfg.msaa, 4, 2, 0}) {
    if(msaa > cfg.msaa) { continue; }
    if((pf = createPixelFormat(msaa))) { break; }
  }
  if(!pf) { LOGE("NSOpenGLPixelFormat creation failed"); return false; }
  macContext.glCtx = [[NSOpenGLContext alloc] initWithFormat:pf shareContext:nil];
  if(!macContext.glCtx) { LOGE("NSOpenGLContext creation failed"); return false; }
  if(cfg.flags & PlatformConfig::GL_SHARED_CTX) {
    macContext.auxCtx = [[NSOpenGLContext alloc] initWithFormat:pf shareContext:macContext.glCtx];
    if(!macContext.auxCtx) {
      LOGE("NSOpenGLContext creation failed for offscreen context");
      cfg.flags &= ~PlatformConfig::GL_SHARED_CTX;
    }
  }
  return true;
}

PlatformWindow* platformInit(PlatformConfig& cfg)
{
  mainThreadId = std::this_thread::get_id();
  @autoreleasepool {
    createMenus(@(cfg.title));

    // window position is relative to display winrect.display; reset if it doesn't fit on display
    NSArray<NSScreen*>* screens = [NSScreen screens];
    WindowPos winrect = cfg.pos;
    int dispIdx = winrect.display >= 0 && winrect.display < int(screens.count) ? winrect.display : 0;
    NSRect mon = toTopLeftCoords(screens[dispIdx].frame);
    NSRect vis = toTopLeftCoords(screens[dispIdx].visibleFrame);  // excludes menu bar and Dock
    if(winrect.w <= 0 || winrect.h <= 0 || winrect.x < 0 || winrect.y < 0 || winrect.x >= NSWidth(mon)
        || winrect.y >= NSHeight(mon) || winrect.w > NSWidth(mon) || winrect.h > NSHeight(mon)) {
      int w = int(NSWidth(vis)/2), h = int(0.9*NSHeight(vis));
      winrect = { int(NSMinX(vis) - NSMinX(mon) + (NSWidth(vis) - w)/2),
          int(NSMinY(vis) - NSMinY(mon) + (NSHeight(vis) - h)/4), w, h, winrect.maximized, dispIdx };
    }

    NSWindowStyleMask style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
        | NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable;
    NSRect content = NSMakeRect(0, 0, winrect.w, winrect.h);
    NSRect frame = [NSWindow frameRectForContentRect:content styleMask:style];
    // top left of frame at (x, y) relative to top left of display
    frame.origin = fromTopLeftCoords(NSMakeRect(NSMinX(mon) + winrect.x, NSMinY(mon) + winrect.y,
        NSWidth(frame), NSHeight(frame))).origin;
    NSWindow* win = [[NSWindow alloc] initWithContentRect:[NSWindow contentRectForFrameRect:frame styleMask:style]
        styleMask:style backing:NSBackingStoreBuffered defer:NO];
    win.title = @(cfg.title);
    win.releasedWhenClosed = NO;
    win.collectionBehavior = NSWindowCollectionBehaviorFullScreenPrimary;
    winDelegate = [[MacWindowDelegate alloc] init];
    win.delegate = winDelegate;
    macContext.win = win;

    MacView* view = [[MacView alloc] initWithFrame:[win contentRectForFrameRect:win.frame]];
    macContext.view = view;
    if((cfg.flags & PlatformConfig::USE_GL) && initGL(cfg)) {
      view.wantsBestResolutionOpenGLSurface = YES;
    }
    else {
      if(cfg.flags & PlatformConfig::USE_GL) { LOGE("OpenGL setup failed - falling back to software rendering"); }
      cfg.flags &= ~(PlatformConfig::USE_GL | PlatformConfig::GL_VSYNC | PlatformConfig::GL_SHARED_CTX);
      view.wantsLayer = YES;
      view.layer.contentsGravity = kCAGravityTopLeft;
      view.layerContentsRedrawPolicy = NSViewLayerContentsRedrawNever;
    }
    win.contentView = view;
    [win makeFirstResponder:view];
    [win makeKeyAndOrderFront:nil];
    if(winrect.maximized && !win.isZoomed) { [win zoom:nil]; }
    updateWinGeom();
    if(winrect.maximized) { winGeom.maximized = true; }
    [NSApp activateIgnoringOtherApps:YES];

    if(macContext.glCtx) {
      macContext.glCtx.view = view;
      [macContext.glCtx makeCurrentContext];
      // vsync: no adaptive vsync on macOS, so any nonzero swap interval is 1
      GLint swapint = (cfg.flags & PlatformConfig::GL_VSYNC) ? 1 : 0;
      [macContext.glCtx setValues:&swapint forParameter:NSOpenGLContextParameterSwapInterval];
    }
    if(macContext.view.layer) {
      macContext.view.layer.contentsScale = win.backingScaleFactor;
    }
    [view updateSize];
  }
  return &macContext;
}

void platformShutdown()
{
  @autoreleasepool {
    [NSOpenGLContext clearCurrentContext];
    // shared context must have been released by its thread (platformMakeSharedGLContextCurrent(false))
    macContext.auxCtx = nil;
    if(macContext.glCtx) { [macContext.glCtx clearDrawable]; }
    macContext.glCtx = nil;
    [macContext.win orderOut:nil];
    macContext.win.delegate = nil;
    macContext.win = nil;
    macContext.view = nil;
  }
}

// shared context is only used for rendering to FBOs, so no drawable is needed
bool platformMakeSharedGLContextCurrent(bool current)
{
  if(!macContext.auxCtx) { return false; }
  if(current) { [macContext.auxCtx makeCurrentContext]; }
  else { [NSOpenGLContext clearCurrentContext]; }
  return true;
}

// returns normal (non-maximized) geometry relative to display containing it
WindowPos platformGetWindowPos()
{
  @autoreleasepool {
    updateWinGeom();
    NSRect r = NSMakeRect(winGeom.x, winGeom.y, winGeom.w, winGeom.h);
    int disp = screenForRect(r);
    NSRect mon = toTopLeftCoords([NSScreen screens][disp].frame);
    return WindowPos{winGeom.x - int(NSMinX(mon)), winGeom.y - int(NSMinY(mon)), winGeom.w, winGeom.h,
        winGeom.maximized, disp};
  }
}

// cursors

struct MacCursor : public PlatformCursor {
  MacCursor(NSCursor* c) : cursor(c) {}
  NSCursor* cursor;
};


void platformSetCursor(const PlatformCursor* cursor)
{
  @autoreleasepool {
    currCursor = cursor ? static_cast<const MacCursor*>(cursor)->cursor : nil;
    // only set if mouse is over view, else we'd change cursor for, e.g., window border
    NSWindow* win = macContext.win;
    NSPoint p = [macContext.view convertPoint:[win mouseLocationOutsideOfEventStream] fromView:nil];
    if(win.isKeyWindow && NSPointInRect(p, macContext.view.bounds))
      [(currCursor ? currCursor : NSCursor.arrowCursor) set];
  }
}

std::unique_ptr<PlatformCursor> platformCreateCursor(const Image* image, int hot_x, int hot_y)
{
  @autoreleasepool {
    // Image is RGBA bytes, not premultiplied
    NSBitmapImageRep* rep = [[NSBitmapImageRep alloc] initWithBitmapDataPlanes:NULL pixelsWide:image->width
        pixelsHigh:image->height bitsPerSample:8 samplesPerPixel:4 hasAlpha:YES isPlanar:NO
        colorSpaceName:NSDeviceRGBColorSpace bitmapFormat:NSBitmapFormatAlphaNonpremultiplied
        bytesPerRow:image->width*4 bitsPerPixel:32];
    if(!rep) { return {}; }
    memcpy(rep.bitmapData, image->constBytes(), size_t(image->width)*image->height*4);
    // image size is in pixels, so size in points depends on display scale
    CGFloat scale = macContext.win ? macContext.win.backingScaleFactor : 1;
    NSSize size = NSMakeSize(image->width/scale, image->height/scale);
    rep.size = size;
    NSImage* img = [[NSImage alloc] initWithSize:size];
    [img addRepresentation:rep];
    NSCursor* cursor = [[NSCursor alloc] initWithImage:img hotSpot:NSMakePoint(hot_x/scale, hot_y/scale)];
    return std::make_unique<MacCursor>(cursor);
  }
}

void platformSetFullscreen(bool enable)
{
  @autoreleasepool {
    NSWindow* win = macContext.win;
    bool isfs = (win.styleMask & NSWindowStyleMaskFullScreen) != 0;
    if(isfs != enable) { [win toggleFullScreen:nil]; }
  }
}

// for errors before GUI is available
void platformMessageBox(std::string title, std::string msg)
{
  @autoreleasepool {
    NSAlert* alert = [[NSAlert alloc] init];
    alert.messageText = @(title.c_str());
    alert.informativeText = @(msg.c_str());
    [alert addButtonWithTitle:@"OK"];
    [alert runModal];
  }
}

void platformKeepScreenOn(bool on) {}  // desktop: not supported
void platformGetSafeAreaInsets(float* top, float* bottom, float* left, float* right)
{
  if(top) { *top = 0; }
  if(bottom) { *bottom = 0; }
  if(left) { *left = 0; }
  if(right) { *right = 0; }
}
void platformSetStatusBarStyle(bool lightContent) {}

void* platformGetNativeWindow() { return (__bridge void*)macContext.win; }

// only needed for soft keyboard
void PLATFORM_setImeText(const char* text, int selStart, int selEnd) {}

bool platformOpenURL(const char* url)
{
  @autoreleasepool {
    NSURL* nsurl = strstr(url, "://") || strncmp(url, "mailto:", 7) == 0 || strncmp(url, "geo:", 4) == 0 ?
        [NSURL URLWithString:@(url)] : [NSURL fileURLWithPath:@(url)];
    return nsurl && [[NSWorkspace sharedWorkspace] openURL:nsurl];
  }
}

// from <mach-o/dyld.h>, which we don't include since it defines PLATFORM_IOS, etc. (via mach-o/loader.h)
extern "C" int _NSGetExecutablePath(char* buf, uint32_t* bufsize);

int main(int argc, char* argv[])
{
  @autoreleasepool {
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
    appDelegate = [[MacAppDelegate alloc] init];
    NSApp.delegate = appDelegate;
    [NSApp finishLaunching];
  }

  // app expects actual path of executable in argv[0] (e.g. to find resources), as SDL_GetBasePath() provided
  static char exepath[PATH_MAX], realexe[PATH_MAX];
  uint32_t len = sizeof(exepath);
  if(argc > 0 && _NSGetExecutablePath(exepath, &len) == 0 && realpath(exepath, realexe))
    argv[0] = realexe;
  // remove -psn_* arg added by Finder on old macOS versions
  std::vector<char*> args(argv, argv + argc);
  args.erase(std::remove_if(args.begin() + (argc > 0 ? 1 : 0), args.end(),
      [](char* a){ return strncmp(a, "-psn_", 5) == 0; }), args.end());
  args.push_back(NULL);
  int res = 0;
  @autoreleasepool {
    res = appMain(int(args.size()) - 1, args.data());
  }
  return res;
}
