#include <unistd.h>
#include <sys/wait.h>
#include "ugui/svggui_platform.h"
#include "usvg/image.h"
#include "ulib/fileutil.h"
#include "ulib/stringutil.h"
#include "ulib/platformutil.h"
#include "ulib/threadutil.h"

#include <GL/glx.h>
#include <GL/glext.h>

#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/extensions/XInput2.h>
#include <X11/extensions/Xrandr.h>
#include <climits>
#include <clocale>
#include <algorithm>
#include <mutex>
#include <deque>
#include <thread>

// XShm
#include <X11/Xutil.h>
#include <X11/extensions/XShm.h>
#include <sys/ipc.h>
#include <sys/shm.h>

#include <X11/Xcursor/Xcursor.h>

#define LOGE PLATFORM_LOG

struct SDL_Window {
  Display* dpy = NULL;
  Window win;
  XIC ic;  // input context
  GC gc;
  Visual* vis = NULL;
  XImage* img = NULL;
  GLXContext auxCtx = NULL;  // GL_SHARED_CTX
  int width = 0, height = 0;
};

static SDL_Window xContext;

// tasks and events pushed by app (possibly from other threads) via platformRunOnAppThread() and
//  SDL_PushEvent/SDL_PeepEvents; events are queued as tasks so everything is run in order
static ThreadSafeQueue< std::function<void()> > taskQueue;
static std::thread::id mainThreadId;
static void (*eventHandler)(SDL_Event*) = NULL;

void platformSetEventHandler(void (*fn)(SDL_Event*)) { eventHandler = fn; }

static struct {
  Atom absX, absY, absP, tiltX, tiltY,
      clipboard, PRIMARY, sdlSel, Incr, UTF8_STRING, STRING, COMPOUND_TEXT, C_STRING, TARGETS,
      xdndEnter, xdndPosition, xdndStatus, xdndActionCopy, xdndDrop, xdndFinished, xdndSelection, textUriList;
} XAtoms;

static struct {
  Atom NET_WM_STATE, NET_WM_STATE_MAXIMIZED_VERT, NET_WM_STATE_MAXIMIZED_HORZ, NET_WM_STATE_FULLSCREEN,
      NET_FRAME_EXTENTS;
} WinStateAtoms;

// last non-maximized, non-fullscreen geometry (frame position, client size; absolute coords), for saving
static struct { bool dirty = false; bool maximized = false; int x = 0, y = 0, w = 0, h = 0; } winGeom;

static std::vector<SDL_Rect> getMonitors(Display* dpy, int* primary = NULL)
{
  std::vector<SDL_Rect> mons;
  if(primary) { *primary = 0; }
  int nmons = 0;
  XRRMonitorInfo* info = XRRGetMonitors(dpy, DefaultRootWindow(dpy), True, &nmons);
  for(int ii = 0; info && ii < nmons; ++ii) {
    mons.push_back(SDL_Rect{info[ii].x, info[ii].y, info[ii].width, info[ii].height});
    if(primary && info[ii].primary) { *primary = ii; }
  }
  if(info) { XRRFreeMonitors(info); }
  if(mons.empty()) {
    int scr = DefaultScreen(dpy);
    mons.push_back(SDL_Rect{0, 0, DisplayWidth(dpy, scr), DisplayHeight(dpy, scr)});
  }
  return mons;
}

// index of monitor containing point, or monitor nearest to it
static int monitorForPoint(const std::vector<SDL_Rect>& mons, int px, int py)
{
  int best = 0;
  long bestdist = LONG_MAX;
  for(size_t ii = 0; ii < mons.size(); ++ii) {
    const SDL_Rect& m = mons[ii];
    long dx = px < m.x ? m.x - px : (px >= m.x + m.w ? px - (m.x + m.w - 1) : 0);
    long dy = py < m.y ? m.y - py : (py >= m.y + m.h ? py - (m.y + m.h - 1) : 0);
    long dist = dx*dx + dy*dy;
    if(dist < bestdist) { bestdist = dist; best = int(ii); }
  }
  return best;
}

static bool getWindowProperty(Atom prop, Atom type, long maxlen, std::vector<long>& out)
{
  Atom actualType; int actualFormat; unsigned long nitems = 0, after = 0;
  unsigned char* data = NULL;
  out.clear();
  if(XGetWindowProperty(xContext.dpy, xContext.win, prop, 0, maxlen, False, type,
      &actualType, &actualFormat, &nitems, &after, &data) != Success || !data) { return false; }
  // format 32 properties are returned as arrays of long
  if(actualFormat == 32) { out.assign((long*)data, (long*)data + nitems); }
  XFree(data);
  return actualFormat == 32;
}

static void updateWinGeom()
{
  winGeom.dirty = false;
  std::vector<long> state;
  bool maxv = false, maxh = false, fullscreen = false;
  getWindowProperty(WinStateAtoms.NET_WM_STATE, XA_ATOM, 64, state);
  for(long a : state) {
    if(Atom(a) == WinStateAtoms.NET_WM_STATE_MAXIMIZED_VERT) { maxv = true; }
    else if(Atom(a) == WinStateAtoms.NET_WM_STATE_MAXIMIZED_HORZ) { maxh = true; }
    else if(Atom(a) == WinStateAtoms.NET_WM_STATE_FULLSCREEN) { fullscreen = true; }
  }
  winGeom.maximized = maxv && maxh;
  if(maxv || maxh || fullscreen) { return; }  // keep previous normal geometry
  int absx = 0, absy = 0;
  Window child;
  XTranslateCoordinates(xContext.dpy, xContext.win, DefaultRootWindow(xContext.dpy), 0, 0, &absx, &absy, &child);
  std::vector<long> ext;  // left, right, top, bottom
  if(!getWindowProperty(WinStateAtoms.NET_FRAME_EXTENTS, XA_CARDINAL, 4, ext) || ext.size() < 4)
    ext.assign(4, 0);
  winGeom.x = absx - int(ext[0]);
  winGeom.y = absy - int(ext[2]);
  winGeom.w = xContext.width;
  winGeom.h = xContext.height;
}

void PLATFORM_WakeEventLoop(void)
{
  if(!xContext.dpy || !xContext.win) { return; }  // before platformInit(): tasks wait for main loop
  XEvent event = { ClientMessage };
  event.xclient.window = xContext.win;
  event.xclient.format = 32; // Data is 32-bit longs
  event.xclient.message_type = 0;  //XInternAtom(xDpy, "NULL", False);
  XSendEvent(xContext.dpy, xContext.win, False, 0, &event);
  XFlush(xContext.dpy);
}

// SDL
static std::string currClipboard;
// formats besides text set by platformSetClipboard(); data is generated on first request and cached
struct X11ClipboardFormat { Atom atom; std::function<std::string()> data; std::string cache; bool cached; };
static std::vector<X11ClipboardFormat> clipboardFormats;

Uint32 SDL_GetTicks()
{
  static Timestamp t0 = mSecSinceEpoch();
  return mSecSinceEpoch() - t0;
}

char* SDL_GetClipboardText()
{
  return strndup(currClipboard.data(), currClipboard.size());
}

SDL_bool SDL_HasClipboardText()
{
  return !currClipboard.empty() ? SDL_TRUE : SDL_FALSE;
}

int SDL_SetClipboardText(const char* text)
{
  currClipboard = text;
  clipboardFormats.clear();
  XSetSelectionOwner(xContext.dpy, XAtoms.clipboard, xContext.win, CurrentTime);
  return 0;
}

void platformSetClipboard(const char* text, std::vector<PlatformClipboardFormat> formats)
{
  SDL_SetClipboardText(text);
  for(PlatformClipboardFormat& fmt : formats)
    clipboardFormats.push_back({XInternAtom(xContext.dpy, fmt.mimeType.c_str(), False), std::move(fmt.data), "", false});
}

void SDL_free(void* mem) { free(mem); }

static SDL_Keymod currKeymod = KMOD_NONE;
SDL_Keymod SDL_GetModState() { return currKeymod; }

// text input is active by default on desktop (as in SDL); while inactive, SDL_TEXTINPUT events are not sent
//  and the input context is unfocused so the input method doesn't intercept key events (e.g. shortcuts)
static bool textInputActive = true;

// IC uses XIMPreeditNothing, so input method positions its own preedit/candidate window and ignores spot
//  location; to support positioning, we'd need XIMPreeditPosition (over-the-spot) w/ XNSpotLocation
void SDL_SetTextInputRect(SDL_Rect* rect) {}
SDL_bool SDL_IsTextInputActive() { return textInputActive ? SDL_TRUE : SDL_FALSE; }

void SDL_StartTextInput()
{
  textInputActive = true;
  if(xContext.ic) { XSetICFocus(xContext.ic); }
}

void SDL_StopTextInput()
{
  textInputActive = false;
  if(xContext.ic) { XUnsetICFocus(xContext.ic); }
}

void SDL_RaiseWindow(SDL_Window* window) {}
// sets WM_NAME, WM_ICON_NAME (compound text) and _NET_WM_NAME, _NET_WM_ICON_NAME (UTF-8, used by modern WMs)
static void setXWindowTitle(Display* dpy, Window xwin, const char* title)
{
  XTextProperty textprop;
  if(Xutf8TextListToTextProperty(dpy, (char**)&title, 1, XStdICCTextStyle, &textprop) >= Success) {
    XSetWMName(dpy, xwin, &textprop);
    XSetWMIconName(dpy, xwin, &textprop);
    XFree(textprop.value);
  }
  Atom utf8 = XInternAtom(dpy, "UTF8_STRING", False);
  int len = int(strlen(title));
  XChangeProperty(dpy, xwin, XInternAtom(dpy, "_NET_WM_NAME", False), utf8, 8, PropModeReplace,
      (const unsigned char*)title, len);
  XChangeProperty(dpy, xwin, XInternAtom(dpy, "_NET_WM_ICON_NAME", False), utf8, 8, PropModeReplace,
      (const unsigned char*)title, len);
}

void SDL_SetWindowTitle(SDL_Window* win, const char* title)
{
  if(!xContext.dpy || !xContext.win) { return; }
  setXWindowTitle(xContext.dpy, xContext.win, title);
  XFlush(xContext.dpy);
}
void SDL_GetWindowSize(SDL_Window* win, int* w, int* h)
{
  if(w) { *w = xContext.width; }
  if(h) { *h = xContext.height; }
}
void SDL_GetWindowPosition(SDL_Window* win, int* x, int* y)
{
  Window child;
  XTranslateCoordinates(xContext.dpy, xContext.win, DefaultRootWindow(xContext.dpy), 0, 0, x, y, &child);
}
void SDL_DestroyWindow(SDL_Window* win) {}
SDL_Window* SDL_GetWindowFromID(Uint32 id) { return NULL; }

int SDL_GetDisplayBounds(int display, SDL_Rect* rect)
{
  auto mons = getMonitors(xContext.dpy);
  if(display < 0 || display >= int(mons.size())) { return -1; }
  *rect = mons[display];
  return 0;
}

// nominal DPI: physical size from XRandR is often wrong (e.g. faked as 96 dpi) and Xft.dpi is often unset;
//  in any case, desktop displays are viewed from further away than mobile devices, so we assume 12 in display
//  width (long side)
int SDL_GetDisplayDPI(int displayIndex, float* ddpi, float* hdpi, float* vdpi)
{
  SDL_Rect r = {0, 0, 0, 0};
  if(SDL_GetDisplayBounds(displayIndex, &r) != 0 || r.w <= 0) { return -1; }
  float dpi = std::max(r.w, r.h)/12.0f;
  if(ddpi) { *ddpi = dpi; }
  if(hdpi) { *hdpi = dpi; }
  if(vdpi) { *vdpi = dpi; }
  return 0;
}

int SDL_GetWindowDisplayIndex(SDL_Window* win)
{
  int absx = 0, absy = 0;
  Window child;
  XTranslateCoordinates(xContext.dpy, xContext.win, DefaultRootWindow(xContext.dpy),
      xContext.width/2, xContext.height/2, &absx, &absy, &child);
  return monitorForPoint(getMonitors(xContext.dpy), absx, absy);
}

void SDL_GL_SwapWindow(SDL_Window* win)
{
  glXSwapBuffers(xContext.dpy, xContext.win);
}

int SDL_PeepEvents(SDL_Event* events, int numevents, SDL_eventaction action, Uint32 minType, Uint32 maxType)
{
  if(action != SDL_ADDEVENT) return 0;
  for(int ii = 0; ii < numevents; ++ii)
    taskQueue.push_back([event = events[ii]]() mutable { if(eventHandler) { eventHandler(&event); } });
  if(std::this_thread::get_id() != mainThreadId)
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
  if(std::this_thread::get_id() != mainThreadId)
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

// https://github.com/H-M-H/Weylus can be used to send pen input from browser supporting pointer events to
//  Linux (note that the xinput device won't appear until a client connects to web server)

enum {XI2_MOUSE, XI2_DIR_TOUCH, XI2_DEP_TOUCH, XI2_PEN, XI2_ERASER};

typedef struct { float min; float max; int idx; } ValInfo;
typedef struct {
  unsigned int buttons, prevButtons;
  ValInfo X, Y, P, tiltX, tiltY;
  //float minX, maxX, minY, maxY, minP, maxP, minTiltX, maxTiltX, minTiltY, maxTiltY;
  //int idxX, idxY, idxP, idxTiltX, idxTiltY;
  int deviceId;
  int type;
} TabletData;

// we now keep track of every slave pointer, not just tablets
#define MAX_TABLETS 32
static TabletData tabletData[MAX_TABLETS];
static size_t nTablets = 0;
static TabletData* mouseData = NULL;

static int xinput2_opcode;


static TabletData* findDevice(int sourceid)
{
  for(size_t ii = 0; ii < nTablets; ++ii) {
    if(tabletData[ii].deviceId == sourceid)
      return &tabletData[ii];
  }
  return NULL;
}

static int xi2ValuatorOffset(const unsigned char *maskPtr, int maskLen, int number)
{
  int offset = 0;
  for(int i = 0; i < maskLen; i++) {
    if(number < 8) {
      if((maskPtr[i] & (1 << number)) == 0)
        return -1;
    }
    for(int j = 0; j < 8; j++) {
      if(j == number)
        return offset;
      if(maskPtr[i] & (1 << j))
        offset++;
    }
    number -= 8;
  }
  return -1;
}

static int xi2GetValuatorValueIfSet(XIDeviceEvent* event, int valuatorNum, double *value)
{
  int offset = xi2ValuatorOffset(event->valuators.mask, event->valuators.mask_len, valuatorNum);
  if(offset >= 0)
    *value = event->valuators.values[offset];
  return offset >= 0;
}

// used for tablet input and dependent touch input
static int xi2ReadValuatorsXYP(XIDeviceEvent* xevent, TabletData* device, SDL_Event* event)
{
  // When screen size changes while app is running, size of DefaultScreenOfDisplay doesn't seem to change,
  //  only root window size changes (xrandr docs say it changes root window size)
  static XWindowAttributes rootAttr = {0};

  double currX = 0, currY = 0, currP = 0;
  // abort if we can't read x or y, to avoid invalid points
  if(!xi2GetValuatorValueIfSet(xevent, device->X.idx, &currX))
    return 0;
  float nx = (currX - device->X.min)/(device->X.max - device->X.min);
  if(!xi2GetValuatorValueIfSet(xevent, device->Y.idx, &currY))
    return 0;
  float ny = (currY - device->Y.min)/(device->Y.max - device->Y.min);
  xi2GetValuatorValueIfSet(xevent, device->P.idx, &currP);
  float np = (currP - device->P.min)/(device->P.max - device->P.min);

  float dx = xevent->event_x - xevent->root_x;
  float dy = xevent->event_y - xevent->root_y;
  // I don't know how expensive XGetWindowAttributes is, so don't call for every point
  if(event->type == SDL_FINGERDOWN || !rootAttr.width)
    XGetWindowAttributes(xevent->display, DefaultRootWindow(xevent->display), &rootAttr);

  event->tfinger.x = nx*rootAttr.width + dx;
  event->tfinger.y = ny*rootAttr.height + dy;
  event->tfinger.pressure = np;
  return 1;
}

// event_x,y (and root_x,y) in XIDeviceEvent are corrupted for tablet input, so we instead use AbsX and AbsY
//  "valuators"; Qt uses xXIDeviceEvent (the "wire" protocol in XI2Proto.h, somehow obtained directly from
//  xcb struct) where event_x,y are 16.16 fixed point values - these might not be corrupt
// - see bugreports.qt.io/browse/QTBUG-48151 and links there, esp. bugs.freedesktop.org/show_bug.cgi?id=92186
// We could also try using XI_RawMotion events, for which order of values seem to be fixed - see, e.g.,
//  https://github.com/glfw/glfw/pull/1445/files
static void xi2ReportTabletEvent(XIDeviceEvent* xevent, TabletData* device)
{
  unsigned int button = device->buttons ^ device->prevButtons;
  unsigned int eventtype = SDL_FINGERMOTION;
  if((device->buttons & SDL_BUTTON_LMASK) != (device->prevButtons & SDL_BUTTON_LMASK))
    eventtype = (device->buttons & SDL_BUTTON_LMASK) ? SDL_FINGERDOWN : SDL_FINGERUP;

  SDL_Event event = {0};
  event.type = eventtype;
  event.tfinger.timestamp = xevent->time;  //SDL_GetTicks()
  event.tfinger.touchId = device->type == XI2_ERASER ? PenPointerEraser : PenPointerPen;
  //event.tfinger.fingerId = 0; // if SDL sees more than one finger id for a touch id, that's multitouch
  // POINTER_FLAGS >> 4 == SDL_BUTTON_LMASK for pen down w/ no barrel buttons pressed, as desired
  event.tfinger.fingerId = eventtype == SDL_FINGERMOTION ? device->buttons : button;
  // PeepEvents bypasses gesture recognizer and event filters
  if(xi2ReadValuatorsXYP(xevent, device, &event)) {
    // get tilt
    double tiltX = 0, tiltY = 0;
    if(xi2GetValuatorValueIfSet(xevent, device->tiltX.idx, &tiltX))
      event.tfinger.dx = 2*tiltX/(device->tiltX.max - device->tiltY.min);  // scale to -1 .. +1
    if(xi2GetValuatorValueIfSet(xevent, device->tiltY.idx, &tiltY))
      event.tfinger.dy = 2*tiltY/(device->tiltY.max - device->tiltY.min);

    SDL_PeepEvents(&event, 1, SDL_ADDEVENT, 0, 0); //SDL_PushEvent(&event);
    device->prevButtons = device->buttons;
  }

  //fprintf(stderr, "Tablet event: raw (%f, %f); xevent delta x,y: (%f, %f), rel: (%f, %f, %f) w/ buttons %d"
  //    " from device %d; root win: %d x %d\n", event.tfinger.x, event.tfinger.y,  //currX, currY,
  //    xevent->event_x - event.tfinger.x, xevent->event_y - event.tfinger.y,
  //    event.tfinger.x, event.tfinger.y, event.tfinger.pressure, device->buttons, device->deviceId,
  //    0, 0);  //rootAttr.width, rootAttr.height);
}

static void xi2ReportMouseEvent(XIDeviceEvent* xevent, TabletData* device)
{
  constexpr bool simulateTouch = false;
  if(simulateTouch && !device->buttons && !device->prevButtons) { return; }  // discard hover events

  unsigned int button = device->buttons ^ device->prevButtons;
  unsigned int eventtype = SDL_FINGERMOTION;
  if(device->buttons != device->prevButtons)
    eventtype = (device->buttons & button) ? SDL_FINGERDOWN : SDL_FINGERUP;
  device->prevButtons = device->buttons;

  SDL_Event event = {0};
  event.type = eventtype;
  event.tfinger.timestamp = SDL_GetTicks(); // normally done by SDL_PushEvent()
  event.tfinger.touchId = simulateTouch ? 0 : SDL_TOUCH_MOUSEID;
  event.tfinger.fingerId = eventtype == SDL_FINGERMOTION ? device->buttons : button;
  event.tfinger.x = xevent->event_x;
  event.tfinger.y = xevent->event_y;
  // stick buttons in dx, dy for now
  //event.tfinger.dx = button;
  //event.tfinger.dy = device->buttons;
  event.tfinger.pressure = 1;
  SDL_PeepEvents(&event, 1, SDL_ADDEVENT, 0, 0); //SDL_PushEvent(&event);
}

static void xi2ReportWheelEvent(XIDeviceEvent* xevent, TabletData* device)
{
  int b = xevent->detail;
  SDL_Event event = {0};
  event.type = SDL_MOUSEWHEEL;
  event.wheel.timestamp = SDL_GetTicks();
  //event.wheel.windowID = 0;
  //event.wheel.which = 0;  //SDL_TOUCH_MOUSEID;
  event.wheel.x = b == 6 ? 1 : (b == 7 ? -1 : 0);
  event.wheel.y = b == 4 ? 1 : (b == 5 ? -1 : 0);
  // SDL mod state is updates when sending events, not processing, so checking when processing wheel event
  //  fails for Wacom tablet pinch-zoom which sends Ctrl press + wheel event + Ctrl release
  event.wheel.direction = SDL_MOUSEWHEEL_NORMAL | (SDL_GetModState() << 16);
  SDL_PeepEvents(&event, 1, SDL_ADDEVENT, 0, 0);
}

void xi2ReportTouchEvent(XIDeviceEvent* xevent, uint32_t evtype)
{
  SDL_Event event = {0};
  event.type = evtype;
  event.tfinger.timestamp = SDL_GetTicks();  // normally done by SDL_PushEvent()
  event.tfinger.touchId = 0;  //xev->sourceid
  event.tfinger.fingerId = xevent->detail;
  event.tfinger.x = xevent->event_x;
  event.tfinger.y = xevent->event_y;
  TabletData* devinfo = findDevice(xevent->sourceid);
  if(devinfo && devinfo->type == XI2_DEP_TOUCH)
    xi2ReadValuatorsXYP(xevent, devinfo, &event);
  event.tfinger.pressure = 1;
  SDL_PeepEvents(&event, 1, SDL_ADDEVENT, 0, 0);  //SDL_PushEvent(&event);
}

// I guess we could just use XIValuatorClassInfo instead of making ValInfo...
static void initValInfo(ValInfo* val, XIValuatorClassInfo* vci)
{
  val->min = vci->min;
  val->max = vci->max;
  val->idx = vci->number;
}

static void enumerateDevices(Display* xDisplay)
{
  memset(tabletData, 0, sizeof(tabletData));
  mouseData = NULL;
  nTablets = 0;
  int deviceCount = 0;
  XIDeviceInfo* devices = XIQueryDevice(xDisplay, XIAllDevices, &deviceCount);
  for (int ii = 0; ii < deviceCount && nTablets < MAX_TABLETS; ++ii) {
    // Only non-master pointing devices are relevant here.
    if(devices[ii].use != XISlavePointer)
      continue;
    int isTouch = 0;
    TabletData* devinfo = &tabletData[nTablets];
    devinfo->X.idx = -1;  devinfo->Y.idx = -1;  devinfo->P.idx = -1;
    for (int c = 0; c < devices[ii].num_classes; ++c) {
      if(devices[ii].classes[c]->type == XITouchClass) {
        XITouchClassInfo* tci = (XITouchClassInfo*)(devices[ii].classes[c]);
        isTouch = tci->mode == XIDependentTouch ? XI2_DEP_TOUCH : XI2_DIR_TOUCH;
      }
      else if(devices[ii].classes[c]->type == XIValuatorClass) {
        XIValuatorClassInfo* vci = (XIValuatorClassInfo*)(devices[ii].classes[c]);
        if(vci->label == XAtoms.absX)
          initValInfo(&devinfo->X, vci);
        else if(vci->label == XAtoms.absY)
          initValInfo(&devinfo->Y, vci);
        else if(vci->label == XAtoms.absP)
          initValInfo(&devinfo->P, vci);
        else if(vci->label == XAtoms.tiltX)
          initValInfo(&devinfo->tiltX, vci);
        else if(vci->label == XAtoms.tiltY)
          initValInfo(&devinfo->tiltY, vci);
      }
    }

    if(devinfo->X.idx >= 0 && devinfo->Y.idx >= 0 && devinfo->P.idx >= 0 && !isTouch) {
      char devname[256];
      size_t jj = 0;
      for(; jj < 255 && devices[ii].name[jj]; ++jj)
        devname[jj] = tolower(devices[ii].name[jj]);
      devname[jj] = '\0';
      devinfo->type = strstr(devname, "eraser") ? XI2_ERASER : XI2_PEN;
      //PLATFORM_LOG("Tablet bounds: %f %f %f %f\n", device->minX, device->minY, device->maxX, device->maxY);
    }
    else
      devinfo->type = isTouch ? isTouch : XI2_MOUSE;

    if(devinfo->type == XI2_MOUSE) { mouseData = devinfo; }
    //PLATFORM_LOG("Device %s is type %d\n", devices[ii].name, device->type);
    devinfo->deviceId = devices[ii].deviceid;
    ++nTablets;
  }
  XIFreeDeviceInfo(devices);
}

static int xiToSDLButton(uint32_t b)
{
  switch (b) {
    case 1: return SDL_BUTTON_LMASK;
    case 2: return SDL_BUTTON_MMASK;
    case 3: return SDL_BUTTON_RMASK;
    default: return 0;
  }
}

static void processXinput2Event(XGenericEventCookie* cookie)
{
  XIDeviceEvent* xiDeviceEvent = (XIDeviceEvent*)cookie->data;
  if(cookie->evtype == XI_TouchUpdate) xi2ReportTouchEvent(xiDeviceEvent, SDL_FINGERMOTION);
  else if(cookie->evtype == XI_TouchBegin) xi2ReportTouchEvent(xiDeviceEvent, SDL_FINGERDOWN);
  else if(cookie->evtype == XI_TouchEnd) xi2ReportTouchEvent(xiDeviceEvent, SDL_FINGERUP);
  else if(cookie->evtype == XI_Motion || cookie->evtype == XI_ButtonPress || cookie->evtype == XI_ButtonRelease) {
    TabletData* devinfo = findDevice(xiDeviceEvent->sourceid);
    if(!devinfo) {
      enumerateDevices(cookie->display);  // "hotplug" support
      return;  // we'll just wait for next event
    }
    // Dependent touch devices may send wheel events for scroll and zoom gestures
    if(devinfo->type == XI2_DIR_TOUCH)
      return;
    // buttons 4,5,6,7 are for +y,-y,+x,-x scrolling
    if(xiDeviceEvent->detail >= 4 && xiDeviceEvent->detail <= 7) {  //&& devinfo->type == XI2_MOUSE) {
      if(cookie->evtype == XI_ButtonPress)
        xi2ReportWheelEvent(xiDeviceEvent, devinfo);
      return;
    }
    if(devinfo->type == XI2_DEP_TOUCH)
      return;
    // XWayland sends motion events and button events on different slave pointers, so force single state
    if(devinfo->type == XI2_MOUSE && mouseData) { devinfo = mouseData; }
    // we could maybe use xiDeviceEvent->buttons.mask >> 1 instead of tracking button state ourselves
    if(cookie->evtype == XI_ButtonPress)
      devinfo->buttons |= xiToSDLButton(xiDeviceEvent->detail);
    else if(cookie->evtype == XI_ButtonRelease)
      devinfo->buttons ^= xiToSDLButton(xiDeviceEvent->detail);
    // AbsX, AbsY don't seem to be set for pen press/release events, so wait for next motion event if pen
    if(devinfo->type == XI2_MOUSE)
      xi2ReportMouseEvent(xiDeviceEvent, devinfo);
    else if(cookie->evtype == XI_Motion)
      xi2ReportTabletEvent(xiDeviceEvent, devinfo);
  }
}

// clipboard request (platformRequestClipboard()): targets (MIME types; UTF8_STRING for "text/plain") are tried in
//  order; reqTargetIdx is index of current request, or -1 if none in progress
static std::vector<std::string> reqMimeTypes;
static std::vector<Atom> reqTargets;
static int reqTargetIdx = -1;
static std::string recvMimeType;  // MIME type of INCR transfer in progress
static PlatformClipboardCallback clipboardCallback;

static void clipboardFromBuffer(const unsigned char* buff, size_t len, const std::string& mimeType)
{
  if(mimeType == "text/plain")
    currClipboard.assign((const char*)buff, len);  // for SDL_GetClipboardText()
  if(clipboardCallback)
    clipboardCallback(buff, len, mimeType.c_str());
}

// MIME type for data type returned by clipboard owner, or empty if not one of the requested types - note that
//  some owners (e.g. xclip) return what they have regardless of the requested target, so we can't assume the
//  data is the type requested
static std::string requestedMimeType(Atom type)
{
  if(type == XAtoms.STRING) { type = XAtoms.UTF8_STRING; }
  for(size_t ii = 0; ii < reqTargets.size(); ++ii) {
    if(reqTargets[ii] == type)
      return reqMimeTypes[ii];
  }
  return "";
}

// request next target in reqTargets if any; returns false if no more
static bool requestNextTarget(Display* display, Window window)
{
  if(reqTargetIdx < 0 || reqTargetIdx + 1 >= int(reqTargets.size()))
    return false;
  ++reqTargetIdx;
  XConvertSelection(display, XAtoms.clipboard, reqTargets[reqTargetIdx], XAtoms.sdlSel, window, CurrentTime);
  return true;
}

// This should be moved to a separate file and std::vector used instead of our manual attempt
static void processClipboardXEvent(XEvent* xevent)
{
  static unsigned char* buff = NULL;
  static size_t cbuff = 0;
  static size_t nbuff = 0;

  Atom seln_type;
  int seln_format;
  unsigned long nbytes;
  unsigned long overflow;
  unsigned char* src;

  if(xevent->type == SelectionNotify) {
    Display* display = xevent->xselection.display;
    Window window = xevent->xselection.requestor;
    // if request failed, try next target ... some applications (e.g. SDL!) don't copy requested target type
    //  to reply, so we track the request ourselves
    if(xevent->xselection.property == None && requestNextTarget(display, window))
      return;
    if(xevent->xselection.property == XAtoms.sdlSel) {
      // delete property = True needed for INCR to send next chunk
      if(XGetWindowProperty(display, window, XAtoms.sdlSel, 0, INT_MAX/4, True,
          AnyPropertyType, &seln_type, &seln_format, &nbytes, &overflow, &src) == Success) {
        if(seln_type == XAtoms.Incr) {
          if(buff)
            free(buff);
          nbuff = 0;
          cbuff = 1<<20;
          buff = (unsigned char*)malloc(cbuff);
          // type of data is given by chunks
          recvMimeType = reqTargetIdx >= 0 ? reqMimeTypes[reqTargetIdx] : "";
        }
        else {
          std::string mimeType = requestedMimeType(seln_type);
          if(mimeType.empty() && requestNextTarget(display, window)) {  // got data of unwanted type
            XFree(src);
            return;
          }
          if(!mimeType.empty() && nbytes && src)
            clipboardFromBuffer(src, nbytes, mimeType);  // does not require null term.
        }
        XFree(src);
      }
    }
    reqTargetIdx = -1;
  }
  else if(buff && xevent->type == PropertyNotify && xevent->xproperty.atom == XAtoms.sdlSel
      && xevent->xproperty.state == PropertyNewValue) {
    // this event preceeds SelectionNotify, so we need to ignore unless we get INCR so we don't delete
    //  property in non-INCR case
    Display* display = xevent->xproperty.display;
    Window window = xevent->xproperty.window;
    if(XGetWindowProperty(display, window, XAtoms.sdlSel, 0, INT_MAX/4, True,
        AnyPropertyType, &seln_type, &seln_format, &nbytes, &overflow, &src) == Success) {
      if(nbytes > 0) {
        if(nbytes + nbuff > cbuff) {
          cbuff = nbytes > cbuff ? cbuff + nbytes : 2*cbuff;
          buff = (unsigned char*)realloc(buff, cbuff);
        }
        memcpy(buff + nbuff, src, nbytes);
        nbuff += nbytes;
      }
      else if(nbuff) {
        // use type of final (empty) chunk if it is a requested type
        std::string mimeType = requestedMimeType(seln_type);
        if(!mimeType.empty() || !recvMimeType.empty())
          clipboardFromBuffer(buff, nbuff, mimeType.empty() ? recvMimeType : mimeType);
        free(buff);
        buff = NULL;
        nbuff = 0;
        cbuff = 0;
      }
      XFree(src);
    }
  }
}

static int linuxInitTablet(Display* xDisplay, Window xWindow)
{
  XAtoms.clipboard = XInternAtom(xDisplay, "CLIPBOARD", 0);
  XAtoms.PRIMARY = XInternAtom(xDisplay, "PRIMARY", 0);
  XAtoms.sdlSel = XInternAtom(xDisplay, "IMAGE_SELECTION", 0);
  XAtoms.Incr = XInternAtom(xDisplay, "INCR", 0);
  XAtoms.UTF8_STRING = XInternAtom(xDisplay, "UTF8_STRING", 0);
  XAtoms.STRING = XInternAtom(xDisplay, "STRING", 0);
  XAtoms.COMPOUND_TEXT = XInternAtom(xDisplay, "COMPOUND_TEXT", 0);
  XAtoms.C_STRING = XInternAtom(xDisplay, "C_STRING", 0);
  XAtoms.TARGETS = XInternAtom(xDisplay, "TARGETS", 0);

  int event, err;
  if(!XQueryExtension(xDisplay, "XInputExtension", &xinput2_opcode, &event, &err))
    return 0;

  XAtoms.absX = XInternAtom(xDisplay, "Abs X", 1);
  XAtoms.absY = XInternAtom(xDisplay, "Abs Y", 1);
  XAtoms.absP = XInternAtom(xDisplay, "Abs Pressure", 1);
  XAtoms.tiltX = XInternAtom(xDisplay, "Abs Tilt X", 1);
  XAtoms.tiltY = XInternAtom(xDisplay, "Abs Tilt Y", 1);

  enumerateDevices(xDisplay);

  // disable the events enabled by SDL
  XIEventMask eventmask;
  unsigned char mask[3] = { 0,0,0 };
  eventmask.deviceid = XIAllMasterDevices;
  eventmask.mask_len = sizeof(mask);
  eventmask.mask = mask;
  XISelectEvents(xDisplay, DefaultRootWindow(xDisplay), &eventmask, 1);  // != Success ...
  // ... and enable the events we want
  XISetMask(mask, XI_TouchBegin);
  XISetMask(mask, XI_TouchEnd);
  XISetMask(mask, XI_TouchUpdate);
  XISetMask(mask, XI_ButtonPress);
  XISetMask(mask, XI_ButtonRelease);
  XISetMask(mask, XI_Motion);
  XISelectEvents(xDisplay, xWindow, &eventmask, 1);

  return nTablets;
}

// read image from X11 clipboard
// Refs:
// * https://stackoverflow.com/questions/27378318/c-get-string-from-clipboard-on-linux/44992938#44992938
// * https://github.com/glfw/glfw/blob/master/src/x11_window.c

// request clipboard from owner w/ types set by platformRequestClipboard() - also called when window gains focus
static void requestClipboard()
{
  if(reqTargets.empty())
    return;
  Window owner = XGetSelectionOwner(xContext.dpy, XAtoms.clipboard);
  if(owner == None || owner == xContext.win)
    return;
  reqTargetIdx = 0;
  // XConvertSelection is asynchronous - we have to wait for SelectionNotify message
  XConvertSelection(xContext.dpy, XAtoms.clipboard, reqTargets[0], XAtoms.sdlSel, xContext.win, CurrentTime);
}

void platformRequestClipboard(std::vector<std::string> mimeTypes, PlatformClipboardCallback callback)
{
  clipboardCallback = std::move(callback);
  reqMimeTypes = std::move(mimeTypes);
  reqTargets.clear();
  for(const std::string& type : reqMimeTypes)
    reqTargets.push_back(type == "text/plain" ? XAtoms.UTF8_STRING : XInternAtom(xContext.dpy, type.c_str(), False));
  requestClipboard();
}

void processSelectionRequest(XSelectionRequestEvent* xse)
{
  const Atom textAtoms[] = {XAtoms.UTF8_STRING, XAtoms.STRING, XAtoms.COMPOUND_TEXT, XAtoms.C_STRING};
  std::vector<Atom> selAtoms = {XAtoms.TARGETS};
  for(const X11ClipboardFormat& fmt : clipboardFormats)
    selAtoms.push_back(fmt.atom);
  selAtoms.insert(selAtoms.end(), std::begin(textAtoms), std::end(textAtoms));
  auto fmtIt = std::find_if(clipboardFormats.begin(), clipboardFormats.end(),
      [&](const X11ClipboardFormat& fmt){ return fmt.atom == xse->target; });

  if(xse->property == None) { xse->property = xse->target; }

  XEvent nxe;
  nxe.xselection.type = SelectionNotify;
  nxe.xselection.requestor = xse->requestor;
  nxe.xselection.property = xse->property;
  nxe.xselection.display = xse->display;
  nxe.xselection.selection = xse->selection;
  nxe.xselection.target = xse->target;
  nxe.xselection.time = xse->time;

  // max data we can send in a single property (we don't support INCR for sending)
  long maxreq = XExtendedMaxRequestSize(xContext.dpy);
  size_t maxbytes = size_t(maxreq > 0 ? maxreq : XMaxRequestSize(xContext.dpy))*4 - 1024;
  auto sendData = [&](const std::string& data) {
    if(data.empty() || data.size() > maxbytes) {
      nxe.xselection.property = None;
      return;
    }
    XChangeProperty(xContext.dpy, xse->requestor, xse->property, xse->target,
        8, PropModeReplace, (const uint8_t*)data.data(), int(data.size()));
  };

  if(xse->selection != XAtoms.clipboard)  // XAtoms.PRIMARY not supported
    nxe.xselection.property = None;
  else if(xse->target == XAtoms.TARGETS) {
    XChangeProperty(xContext.dpy, xse->requestor, xse->property, XA_ATOM,
        32, PropModeReplace, (const uint8_t *)selAtoms.data(), int(selAtoms.size()));
  }
  else if(fmtIt != clipboardFormats.end()) {
    if(!fmtIt->cached) {  // generate on first request
      fmtIt->cache = fmtIt->data ? fmtIt->data() : std::string();
      fmtIt->cached = true;
    }
    sendData(fmtIt->cache);
  }
  else if(std::find(std::begin(textAtoms), std::end(textAtoms), xse->target) != std::end(textAtoms))
    sendData(currClipboard);
  else
    nxe.xselection.property = None;  // not a supported target
  XSendEvent(xContext.dpy, xse->requestor, 0, 0, &nxe);
  XFlush(xContext.dpy);
}

// Drag and drop
static Window dragSource = None;

static bool processXDnD(const XClientMessageEvent& cm)
{
  static bool canAccept = false;
  static long dropX = 0, dropY = 0;

  if(cm.message_type == XAtoms.xdndEnter) {
    dragSource = cm.data.l[0];
    //int version = cm.data.l[1] >> 24; // XDND version protocol
    // Check if text/uri-list is supported
    canAccept = false;
    if(cm.data.l[1] & 1) { // More than 3 types, read from property instead
      Atom actualType; int actualFormat; unsigned long nItems, bytesAfter;
      unsigned char* data = nullptr;
      XGetWindowProperty(xContext.dpy, dragSource, XInternAtom(xContext.dpy, "XdndTypeList", False),
                         0, 100, False, XA_ATOM, &actualType, &actualFormat, &nItems, &bytesAfter, &data);
      Atom* types = (Atom*)data;
      for(unsigned long i = 0; i < nItems; ++i) {
        if(types[i] == XAtoms.textUriList) canAccept = true;
      }
      if(data) { XFree(data); }
    }
    else { // 3 or fewer types are packed directly into data.l[2], l[3], l[4]
      if(cm.data.l[2] == XAtoms.textUriList || cm.data.l[3] == XAtoms.textUriList || cm.data.l[4] == XAtoms.textUriList) {
        canAccept = true;
      }
    }
  }
  else if(cm.message_type == XAtoms.xdndPosition) {
    // save coords
    dropX = (cm.data.l[2] >> 16) & 0xFFFF;
    dropY = cm.data.l[2] & 0xFFFF;
    // reply to XDND Position with an XdndStatus message
    XEvent reply;
    reply.type = ClientMessage;
    reply.xclient.window = dragSource;
    reply.xclient.message_type = XAtoms.xdndStatus;
    reply.xclient.format = 32;
    reply.xclient.data.l[0] = xContext.win;
    reply.xclient.data.l[1] = canAccept ? 1 : 0; // 1 = accept, 0 = reject
    reply.xclient.data.l[2] = 0; // Specify rectangle bounding box if wanted
    reply.xclient.data.l[3] = 0;
    reply.xclient.data.l[4] = XAtoms.xdndActionCopy;
    XSendEvent(xContext.dpy, dragSource, False, NoEventMask, &reply);
  }
  else if(cm.message_type == XAtoms.xdndDrop) {
    if(canAccept) {
      // update mouse position for drop
      Window childReturn;
      int localX = 0, localY = 0;
      XTranslateCoordinates(xContext.dpy, DefaultRootWindow(xContext.dpy),
          xContext.win, dropX, dropY, &localX, &localY, &childReturn);
      SDL_Event event = {0};
      event.type = SDL_FINGERMOTION;
      event.tfinger.timestamp = SDL_GetTicks();
      event.tfinger.touchId = SDL_TOUCH_MOUSEID;
      event.tfinger.fingerId = 0;
      event.tfinger.x = localX;
      event.tfinger.y = localY;
      SDL_PushEvent(&event);
      // get the file paths
      Time time = cm.data.l[2];
      XConvertSelection(xContext.dpy, XAtoms.xdndSelection,
          XAtoms.textUriList, XAtoms.PRIMARY, xContext.win, time);
    }
    else {  // Reject drop
      XEvent reply;
      reply.type = ClientMessage;
      reply.xclient.window = dragSource;
      reply.xclient.message_type = XAtoms.xdndFinished;
      reply.xclient.format = 32;
      reply.xclient.data.l[0] = xContext.win;
      reply.xclient.data.l[1] = 0;
      reply.xclient.data.l[2] = None;
      XSendEvent(xContext.dpy, dragSource, False, NoEventMask, &reply);
    }
  }
  else { return false; }
  return true;
}

// Map X11 KeySym to SDL_Keycode
static SDL_Keycode keySymToSDLK(KeySym keysym)
{
  switch(keysym) {
  case XK_0: return SDLK_0;
  case XK_1: return SDLK_1;
  case XK_2: return SDLK_2;
  case XK_3: return SDLK_3;
  case XK_4: return SDLK_4;
  case XK_5: return SDLK_5;
  case XK_6: return SDLK_6;
  case XK_7: return SDLK_7;
  case XK_8: return SDLK_8;
  case XK_9: return SDLK_9;
  case XK_a: case XK_A: return SDLK_a;
  case XK_b: case XK_B: return SDLK_b;
  case XK_c: case XK_C: return SDLK_c;
  case XK_d: case XK_D: return SDLK_d;
  case XK_e: case XK_E: return SDLK_e;
  case XK_f: case XK_F: return SDLK_f;
  case XK_g: case XK_G: return SDLK_g;
  case XK_h: case XK_H: return SDLK_h;
  case XK_i: case XK_I: return SDLK_i;
  case XK_j: case XK_J: return SDLK_j;
  case XK_k: case XK_K: return SDLK_k;
  case XK_l: case XK_L: return SDLK_l;
  case XK_m: case XK_M: return SDLK_m;
  case XK_n: case XK_N: return SDLK_n;
  case XK_o: case XK_O: return SDLK_o;
  case XK_p: case XK_P: return SDLK_p;
  case XK_q: case XK_Q: return SDLK_q;
  case XK_r: case XK_R: return SDLK_r;
  case XK_s: case XK_S: return SDLK_s;
  case XK_t: case XK_T: return SDLK_t;
  case XK_u: case XK_U: return SDLK_u;
  case XK_v: case XK_V: return SDLK_v;
  case XK_w: case XK_W: return SDLK_w;
  case XK_x: case XK_X: return SDLK_x;
  case XK_y: case XK_Y: return SDLK_y;
  case XK_z: case XK_Z: return SDLK_z;
  case XK_Return: return SDLK_RETURN;
  case XK_space: return SDLK_SPACE;
  case XK_Escape: return SDLK_ESCAPE;
  case XK_Tab: return SDLK_TAB;
  case XK_BackSpace: return SDLK_BACKSPACE;
  case XK_Shift_L: return SDLK_LSHIFT;
  case XK_Shift_R: return SDLK_RSHIFT;
  case XK_Control_L: return SDLK_LCTRL;
  case XK_Control_R: return SDLK_RCTRL;
  case XK_Alt_L: return SDLK_LALT;
  case XK_Alt_R: return SDLK_RALT;
  case XK_Super_L: return SDLK_LGUI;
  case XK_Super_R: return SDLK_RGUI;
  case XK_Left: return SDLK_LEFT;
  case XK_Right: return SDLK_RIGHT;
  case XK_Up: return SDLK_UP;
  case XK_Down: return SDLK_DOWN;
  case XK_F1: return SDLK_F1;
  case XK_F2: return SDLK_F2;
  case XK_F3: return SDLK_F3;
  case XK_F4: return SDLK_F4;
  case XK_F5: return SDLK_F5;
  case XK_F6: return SDLK_F6;
  case XK_F7: return SDLK_F7;
  case XK_F8: return SDLK_F8;
  case XK_F9: return SDLK_F9;
  case XK_F10: return SDLK_F10;
  case XK_F11: return SDLK_F11;
  case XK_F12: return SDLK_F12;
  case XK_Delete: return SDLK_DELETE;
  case XK_Caps_Lock: return SDLK_CAPSLOCK;
  case XK_Home: return SDLK_HOME;
  case XK_End: return SDLK_END;
  case XK_Page_Up: return SDLK_PAGEUP;
  case XK_Page_Down: return SDLK_PAGEDOWN;
  case XK_Insert: return SDLK_INSERT;
  case XK_Print: return SDLK_PRINTSCREEN;
  default:
    // Try to handle printable ASCII range
    if (keysym >= XK_space && keysym <= XK_asciitilde)
        return (SDL_Keycode)keysym;
    return SDLK_UNKNOWN;
  }
}

static SDL_Keycode keycodeToSDLK[256] = {0};  // not necessary - static var defaults to zero init

static void initKeycodeToSDLK()
{
  int dummy;
  for(int keycode = 8; keycode < 256; ++keycode) {
    KeySym* keySyms = XGetKeyboardMapping(xContext.dpy, keycode, 1, &dummy);
    keycodeToSDLK[keycode] = keySymToSDLK(keySyms[0]);
    XFree(keySyms);
  }
}

static void updateKeymods(SDL_Keycode key, bool down)
{
  int mask = 0;
  if(key == SDLK_RSHIFT || key == SDLK_LSHIFT) { mask = KMOD_SHIFT; }
  else if(key == SDLK_RCTRL || key == SDLK_LCTRL) { mask = KMOD_CTRL; }
  else if(key == SDLK_RALT || key == SDLK_LALT) { mask = KMOD_ALT; }
  else if(key == SDLK_RGUI || key == SDLK_LGUI) { mask = KMOD_GUI; }
  else { return; }
  currKeymod = (SDL_Keymod)(down ? (currKeymod | mask) : (currKeymod & ~mask));
}

static struct {
  Atom WM_PROTOCOLS, WM_DELETE_WINDOW, NET_WM_PING;
} WMAtoms;

static void processX11Event(XEvent* xevent)
{
  KeySym keycode = 0;
  if(xevent->type == KeyPress || xevent->type == KeyRelease)
    keycode = xevent->xkey.keycode;

  bool filtered = XFilterEvent(xevent, None);

  switch (xevent->type) {
  case ClientMessage:
    if(xevent->xclient.message_type == WMAtoms.WM_PROTOCOLS) {
      const Atom protocol = xevent->xclient.data.l[0];
      if (protocol == WMAtoms.WM_DELETE_WINDOW) {
        SDL_Event event = {0};
        event.type = SDL_QUIT;
        SDL_PushEvent(&event);
      }
      else if(protocol == WMAtoms.NET_WM_PING) {
        XEvent reply = *xevent;
        reply.xclient.window = XDefaultRootWindow(xContext.dpy);
        XSendEvent(xContext.dpy, reply.xclient.window,
            False, SubstructureNotifyMask | SubstructureRedirectMask, &reply);
      }
    }
    else
      processXDnD(xevent->xclient);
    break;
  case ConfigureNotify:
    winGeom.dirty = true;
    if(xContext.width != xevent->xconfigure.width || xContext.height != xevent->xconfigure.height) {
      xContext.width = xevent->xconfigure.width;
      xContext.height = xevent->xconfigure.height;
      SDL_Event event = {0};
      event.type = SDL_WINDOWEVENT;
      event.window.event = SDL_WINDOWEVENT_SIZE_CHANGED;
      event.window.data1 = xevent->xconfigure.width;
      event.window.data2 = xevent->xconfigure.height;
      SDL_PushEvent(&event);
    }
    break;
  case Expose:
  {
    SDL_Event event = {0};
    event.type = SDL_WINDOWEVENT;
    event.window.event = SDL_WINDOWEVENT_EXPOSED;
    SDL_PushEvent(&event);
    break;
  }
  case LeaveNotify:
  {
    // clear hover state; while a button is held, wait for NotifyUngrab (sent on release outside window)
    const XCrossingEvent& xc = xevent->xcrossing;
    const unsigned int btnmask = Button1Mask | Button2Mask | Button3Mask | Button4Mask | Button5Mask;
    if(xc.detail != NotifyInferior && (xc.mode == NotifyUngrab || !(xc.state & btnmask))) {
      SDL_Event event = {0};
      event.type = SDL_WINDOWEVENT;
      event.window.event = SDL_WINDOWEVENT_LEAVE;
      SDL_PushEvent(&event);
    }
    break;
  }
  case FocusIn:
    requestClipboard();  // X11 clipboard request is async, so load immediately
  case FocusOut:
  {
    static bool hasFocus = false;
    currKeymod = KMOD_NONE;  // reset mod state because we don't get key events when not focused
    // as SDL: ignore focus changes for keyboard grabs (global hotkeys, e.g. Alt+Tab) and to/from child windows
    if(xevent->xfocus.mode == NotifyGrab || xevent->xfocus.mode == NotifyUngrab
        || xevent->xfocus.detail == NotifyInferior || hasFocus == (xevent->type == FocusIn)) { break; }
    hasFocus = xevent->type == FocusIn;
    SDL_Event event = {0};
    event.type = SDL_WINDOWEVENT;
    event.window.event = hasFocus ? SDL_WINDOWEVENT_FOCUS_GAINED : SDL_WINDOWEVENT_FOCUS_LOST;
    SDL_PushEvent(&event);
    break;
  }
  case KeyPress:
  case KeyRelease:
  {
    SDL_Keycode sdlk = keycode > 0 && keycode < 256 ? keycodeToSDLK[keycode] : 0;
    bool down = xevent->type == KeyPress;
    updateKeymods(sdlk, down);  // xevent->xkey.state reflects state before this key event
    SDL_Event event = {0};
    event.key.type = !down ? SDL_KEYUP : SDL_KEYDOWN;
    event.key.state = !down ? SDL_RELEASED : SDL_PRESSED;
    //event.key.repeat = LOWORD(lParam);
    event.key.keysym.scancode = (SDL_Scancode)keycode;
    event.key.keysym.sym = sdlk;
    event.key.keysym.mod = currKeymod;
    event.key.windowID = 0;  //keyboard->focus ? keyboard->focus->id : 0;
    SDL_PushEvent(&event);
    if (xevent->type != KeyPress || filtered || !textInputActive) { break; }
    std::string buff(32, '\0');
    Status status;
    int count = Xutf8LookupString(xContext.ic, &xevent->xkey, (char*)buff.data(), buff.size(), NULL, &status);
    if(status == XBufferOverflow) {
      buff.resize(count + 1, '\0');
      count = Xutf8LookupString(xContext.ic, &xevent->xkey, (char*)buff.data(), buff.size(), NULL, &status);
    }
    // char is signed on x86, so cast for the control char check, else UTF-8 lead bytes (>= 0x80) are dropped
    uint8_t c0 = uint8_t(buff[0]);
    if((status != XLookupChars && status != XLookupBoth) || c0 < 0x20 || c0 == 0x7F) { break; }
    // can't blindly split UTF-8 string, so just print error for now
    if(count > SDL_TEXTINPUTEVENT_TEXT_SIZE - 1)
      LOGE("Input string too long!!!");
    event = {0};
    event.text.type = SDL_TEXTINPUT;
    event.text.windowID = 0;  //keyboard->focus ? keyboard->focus->id : 0;
    char* out = (char*)event.text.text;
    int nbytes = std::min(size_t(SDL_TEXTINPUTEVENT_TEXT_SIZE - 1), buff.size());
    strncpy(out, buff.c_str(), nbytes);
    out[nbytes] = '\0';
    SDL_PushEvent(&event);
    break;
  }
  case GenericEvent:
  {
    XGenericEventCookie* cookie = &xevent->xcookie;
    XGetEventData(cookie->display, cookie);
    if(cookie->data) {
      if(cookie->extension == xinput2_opcode)
        processXinput2Event(cookie);
      XFreeEventData(cookie->display, cookie);
    }
    break;
  }
  case SelectionRequest:
    processSelectionRequest(&xevent->xselectionrequest);
    break;
  case SelectionClear:  // another application took ownership of clipboard
    if(xevent->xselectionclear.selection == XAtoms.clipboard) {
      SDL_Event event = {0};
      event.type = SDL_CLIPBOARDUPDATE;
      SDL_PushEvent(&event);
    }
    break;
  case SelectionNotify:
    if(xevent->xselection.selection == XAtoms.xdndSelection) {
      if (xevent->xselection.property == None) { break; }
      Atom actualType; int actualFormat; unsigned long nItems, bytesAfter;
      unsigned char* data = nullptr;
      XGetWindowProperty(xContext.dpy, xContext.win, xevent->xselection.property, 0, LONG_MAX, False,
                         AnyPropertyType, &actualType, &actualFormat, &nItems, &bytesAfter, &data);
      if (data) {
        auto lines = splitStr<std::vector>(std::string((char*)data, nItems), "\r\n", true);
        for(const std::string& line : lines) {
          if(line.front() == '#') { continue; }
          // as SDL: convert file:// URI to path
          std::string path = line.compare(0, 7, "file://") == 0 ? line.substr(7) : line;
          for(size_t ii = 0; ii + 2 < path.size(); ++ii) {
            if(path[ii] == '%' && isxdigit(path[ii+1]) && isxdigit(path[ii+2]))
              path.replace(ii, 3, 1, char(std::stoi(path.substr(ii+1, 2), NULL, 16)));
          }
          SDL_Event event = {0};
          event.type = SDL_DROPFILE;
          event.drop.file = strdup(path.c_str());
          SDL_PushEvent(&event);
        }
        XFree(data);
      }
      XDeleteProperty(xContext.dpy, xContext.win, xevent->xselection.property);

      // Step 4: Tell the source we are officially finished processing the drop
      XEvent reply;
      reply.type = ClientMessage;
      reply.xclient.window = dragSource;
      reply.xclient.message_type = XAtoms.xdndFinished;
      reply.xclient.format = 32;
      reply.xclient.data.l[0] = xContext.win;
      reply.xclient.data.l[1] = 1; // Success flag
      reply.xclient.data.l[2] = XAtoms.xdndActionCopy;
      XSendEvent(xContext.dpy, dragSource, False, NoEventMask, &reply);
      break;
    }
    processClipboardXEvent(xevent);  // clipboard contents requested by requestClipboard()
    break;
  case PropertyNotify:
    if(xevent->xproperty.window == xContext.win && (xevent->xproperty.atom == WinStateAtoms.NET_WM_STATE
        || xevent->xproperty.atom == WinStateAtoms.NET_FRAME_EXTENTS)) {
      winGeom.dirty = true;
      break;
    }
    processClipboardXEvent(xevent);
    break;
  }
}

static XImage* createShmImage(Display *dpy, Visual *vis, int depth, int width, int height, XShmSegmentInfo *shminfo)
{
  XImage *img = XShmCreateImage(dpy, vis, depth, ZPixmap, NULL, shminfo, width, height);
  shminfo->shmid = shmget(IPC_PRIVATE, img->bytes_per_line * img->height, IPC_CREAT | 0777);
  shminfo->shmaddr = img->data = (char*)shmat(shminfo->shmid, 0, 0);
  shminfo->readOnly = False;
  XShmAttach(dpy, shminfo);
  return img;
}

static void deleteShmImage(Display *dpy, XImage *img, XShmSegmentInfo *shminfo)
{
  if(!img) { return; }
  XShmDetach(dpy, shminfo);
  shmdt(shminfo->shmaddr);
  shmctl(shminfo->shmid, IPC_RMID, 0);
  XDestroyImage(img);
}

// Refs:
// - https://hereket.com/posts/x11_window_with_shaders/
// - https://www.khronos.org/opengl/wiki/Tutorial:_OpenGL_3.0_Context_Creation_(GLX)
// - https://gist.github.com/baines/5a49f1334281b2685af5dcae81a6fa8a - XIM, XIC
// - https://github.com/blender/blender/blob/main/intern/ghost/intern/GHOST_SystemX11.cc

static int glxFbAttribs[] = {
  GLX_X_RENDERABLE    , True,
  GLX_DOUBLEBUFFER    , True,
  GLX_DRAWABLE_TYPE   , GLX_WINDOW_BIT,
  GLX_RENDER_TYPE     , GLX_RGBA_BIT,
  GLX_X_VISUAL_TYPE   , GLX_TRUE_COLOR,
  GLX_RED_SIZE        , 8,
  GLX_GREEN_SIZE      , 8,
  GLX_BLUE_SIZE       , 8,
#ifndef MAPS_TANGRAM_FBO
  GLX_ALPHA_SIZE      , 8,
  GLX_DEPTH_SIZE      , 24,
  GLX_STENCIL_SIZE    , 8,
#endif
  GLX_SAMPLE_BUFFERS  , False,  // set by platformInit() from PlatformConfig::msaa
  GLX_SAMPLES         , 0,
  None
};

static int glxCtxAttribs[] = {
  GLX_CONTEXT_MAJOR_VERSION_ARB, 3,
  GLX_CONTEXT_MINOR_VERSION_ARB, 3,
  //GLX_CONTEXT_PROFILE_MASK_ARB, GLX_CONTEXT_ES2_PROFILE_BIT_EXT, // GLX_CONTEXT_CORE_PROFILE_BIT_ARB
  None
};

// reentrant: may be called from eventHandler (nested event loop)
bool platformProcessEvents(bool wait)
{
  for(;;) {
    bool any = false;
    // as before: each X event is handled before the next is read (so, e.g., SDL_GetModState() is current)
    while(runQueuedTask()) { any = true; }
    while(XPending(xContext.dpy)) {
      XEvent xevent = {};
      XNextEvent(xContext.dpy, &xevent);
      processX11Event(&xevent);
      while(runQueuedTask()) {}
      any = true;
    }
    // done here (instead of on every ConfigureNotify) so window state and size are consistent
    if(winGeom.dirty) { updateWinGeom(); }
    if(any || !wait) { break; }
    // block until next X event (PLATFORM_WakeEventLoop sends one when events are pushed from other threads)
    XEvent xevent = {};
    XNextEvent(xContext.dpy, &xevent);
    processX11Event(&xevent);
    wait = false;  // got an event; drain anything else pending and return
  }
  return true;
}

static XShmSegmentInfo shminfo;

PlatformFramebuffer platformGetSWFramebuffer()
{
  int w = xContext.width, h = xContext.height;
  if(w <= 0 || h <= 0) { return PlatformFramebuffer{}; }
  if(!xContext.img || xContext.img->width != w || xContext.img->height != h) {
    if(xContext.img) { deleteShmImage(xContext.dpy, xContext.img, &shminfo); }
    int depth = DefaultDepth(xContext.dpy, DefaultScreen(xContext.dpy));
    xContext.img = createShmImage(xContext.dpy, xContext.vis, depth, w, h, &shminfo);
  }
  return PlatformFramebuffer{xContext.img->data, w, h, 16, 8, 0, 24};
}

void platformPresent()
{
  if(!xContext.img)  // GL
    glXSwapBuffers(xContext.dpy, xContext.win);
  else {
    XShmPutImage(xContext.dpy, xContext.win, xContext.gc, xContext.img,
        0, 0, 0, 0, xContext.img->width, xContext.img->height, False);
    XSync(xContext.dpy, False);
  }
}

// GL setup; returns visual info for window creation or NULL on failure
static XVisualInfo* initGLX(Display* xDpy, int mainScr, PlatformConfig& cfg, GLXContext* ctxOut, GLXContext* auxOut)
{
  if(!glXQueryExtension(xDpy, NULL, NULL)) { LOGE("glXQueryExtension() failed."); return NULL; }

  // don't bother with GLAD GLX loader for just a few fns
  auto glXCreateContextAttribsARB =
      (PFNGLXCREATECONTEXTATTRIBSARBPROC)glXGetProcAddress((const GLubyte*)"glXCreateContextAttribsARB");
  if(!glXCreateContextAttribsARB) { LOGE("glXGetProcAddress() failed"); return NULL; }

  int nattribs = sizeof(glxFbAttribs)/sizeof(glxFbAttribs[0]);
  int fbcount = 0;
  GLXFBConfig* fbConfigs = NULL;
  // if requested MSAA samples aren't available, fall back to 4, 2, then no MSAA
  for(int msaa : {cfg.msaa, 4, 2, 0}) {
    if(msaa > cfg.msaa) { continue; }
    glxFbAttribs[nattribs - 4] = msaa > 0 ? True : False;  // GLX_SAMPLE_BUFFERS
    glxFbAttribs[nattribs - 2] = msaa > 0 ? msaa : 0;  // GLX_SAMPLES
    fbConfigs = glXChooseFBConfig(xDpy, mainScr, glxFbAttribs, &fbcount);  //glXChooseVisual
    if(fbConfigs && fbcount > 0) { break; }
    if(fbConfigs) { XFree(fbConfigs); fbConfigs = NULL; }
  }
  if(!fbConfigs || fbcount < 1) { LOGE("glXChooseFBConfig() failed"); return NULL; }
  XVisualInfo* xVisInfo = glXGetVisualFromFBConfig(xDpy, fbConfigs[0]);
  if(!xVisInfo) { LOGE("glXGetVisualFromFBConfig() failed"); XFree(fbConfigs); return NULL; }
  GLXContext mainCtx = glXCreateContextAttribsARB(xDpy, fbConfigs[0], NULL, true, glxCtxAttribs);
  if(!mainCtx) { LOGE("glXCreateContextAttribsARB() failed"); XFree(fbConfigs); XFree(xVisInfo); return NULL; }
  if(cfg.flags & PlatformConfig::GL_SHARED_CTX) {
    *auxOut = glXCreateContextAttribsARB(xDpy, fbConfigs[0], mainCtx, true, glxCtxAttribs);
    if(!*auxOut) {
      LOGE("glXCreateContext() failed for offscreen context");
      cfg.flags &= ~PlatformConfig::GL_SHARED_CTX;
    }
  }
  XFree(fbConfigs);
  *ctxOut = mainCtx;
  return xVisInfo;
}

PlatformWindow* platformInit(PlatformConfig& cfg)
{
  mainThreadId = std::this_thread::get_id();
  const char* wintitle = cfg.title;
  const char* winclass = cfg.winClass;
  WindowPos winrect = cfg.pos;

  XInitThreads();  // required since PLATFORM_WakeEventLoop() can be called from other threads
  // window setup
  Display* xDpy = XOpenDisplay(0);
  if(!xDpy) { LOGE("XOpenDisplay() failed"); return NULL; }
  xContext.dpy = xDpy;
  int mainScr = XDefaultScreen(xDpy);
  Window rootWin = XDefaultRootWindow(xDpy);

  Screen* scrInfo = DefaultScreenOfDisplay(xDpy);

  // window position is relative to display (monitor) winrect.display; reset if it doesn't fit on display
  int primaryMon = 0;
  auto mons = getMonitors(xDpy, &primaryMon);
  int dispIdx = winrect.display >= 0 && winrect.display < int(mons.size()) ? winrect.display : primaryMon;
  const SDL_Rect& mon = mons[dispIdx];
  if(winrect.w <= 0 || winrect.h <= 0 || winrect.x < 0 || winrect.y < 0 || winrect.x >= mon.w
      || winrect.y >= mon.h || winrect.w > mon.w || winrect.h > mon.h) {
    int w = mon.w/2, h = int(0.9f*mon.h);
    winrect = { (mon.w - w)/2, (mon.h - h)/2, w, h, winrect.maximized, dispIdx };
  }
  XSizeHints winSize = {};
  winSize.flags = USPosition | USSize;  // US* = user specified, so WM should respect
  winSize.x = mon.x + winrect.x;
  winSize.y = mon.y + winrect.y;
  winSize.width = winrect.w;
  winSize.height = winrect.h;
  winGeom.x = winSize.x;  winGeom.y = winSize.y;  winGeom.w = winrect.w;  winGeom.h = winrect.h;

  Visual* xVis = NULL;
  int visdepth = CopyFromParent;
  GLXContext mainCtx = NULL;
  XVisualInfo* xVisInfo = (cfg.flags & PlatformConfig::USE_GL) ?
      initGLX(xDpy, mainScr, cfg, &mainCtx, &xContext.auxCtx) : NULL;
  if(xVisInfo) {
    xVis = xVisInfo->visual;
    visdepth = xVisInfo->depth;
    XFree(xVisInfo);
  }
  else {
    if(cfg.flags & PlatformConfig::USE_GL) { LOGE("OpenGL setup failed - falling back to software rendering"); }
    cfg.flags &= ~(PlatformConfig::USE_GL | PlatformConfig::GL_VSYNC | PlatformConfig::GL_SHARED_CTX);
    xContext.gc = DefaultGC(xDpy, mainScr);
    xVis = xContext.vis = DefaultVisual(xDpy, mainScr);
  }

  XSetWindowAttributes winSetAttrs = {};
  winSetAttrs.colormap = XCreateColormap(xDpy, rootWin, xVis, AllocNone);
  winSetAttrs.background_pixel = scrInfo->black_pixel;
  winSetAttrs.event_mask = ExposureMask | StructureNotifyMask | KeyPressMask | KeyReleaseMask |
                           EnterWindowMask | LeaveWindowMask | ButtonPressMask |
                           ButtonReleaseMask | PointerMotionMask | FocusChangeMask |
                           PropertyChangeMask | KeymapStateMask;
  Window xWin = XCreateWindow(xDpy, rootWin, winSize.x, winSize.y, winSize.width, winSize.height, 0,
      visdepth, InputOutput, xVis, CWBackPixel | CWEventMask | CWColormap, &winSetAttrs);
  xContext.win = xWin;

  // drag and drop support
  Atom xdndVersion = 5;
  XChangeProperty(xDpy, xWin, XInternAtom(xDpy, "XdndAware", False),
      XA_ATOM, 32, PropModeReplace, (unsigned char*)&xdndVersion, 1);
  XAtoms.xdndEnter      = XInternAtom(xDpy, "XdndEnter", False);
  XAtoms.xdndPosition   = XInternAtom(xDpy, "XdndPosition", False);
  XAtoms.xdndStatus     = XInternAtom(xDpy, "XdndStatus", False);
  XAtoms.xdndActionCopy = XInternAtom(xDpy, "XdndActionCopy", False);
  XAtoms.xdndDrop       = XInternAtom(xDpy, "XdndDrop", False);
  XAtoms.xdndFinished   = XInternAtom(xDpy, "XdndFinished", False);
  XAtoms.xdndSelection  = XInternAtom(xDpy, "XdndSelection", False);
  XAtoms.textUriList    = XInternAtom(xDpy, "text/uri-list", False);

  // set WM_CLASS so window is associated with correct launcher icon
  const char* res_name = winclass;  //"Ascend";
  const char* res_class = winclass;  //"Ascend";
  XClassHint classHint;
  classHint.res_name = (char*)res_name;  // don't cast string directly to avoid warning
  classHint.res_class = (char*)res_class;
  XSetClassHint(xDpy, xWin, &classHint);

  // set _NET_WM_PID and _NET_WM_WINDOW_TYPE
  pid_t pid = getpid();
  XChangeProperty(xDpy, xWin, XInternAtom(xDpy, "_NET_WM_PID", False),
      XInternAtom(xDpy, "CARDINAL", False), 32, PropModeReplace, (unsigned char*)&pid, 1);
  Atom NET_WM_WINDOW_TYPE_NORMAL = XInternAtom(xDpy, "_NET_WM_WINDOW_TYPE_NORMAL", False);
  XChangeProperty(xDpy, xWin, XInternAtom(xDpy, "_NET_WM_WINDOW_TYPE", False),
      XA_ATOM, 32, PropModeReplace, (unsigned char*)&NET_WM_WINDOW_TYPE_NORMAL, 1);

  // window title; WM_NORMAL_HINTS (position and size)
  setXWindowTitle(xDpy, xWin, wintitle);
  XSetWMNormalHints(xDpy, xWin, &winSize);
  // WM_CLASS lets desktop match window to .desktop file (for launcher icon); app can also set _NET_WM_ICON
  //  w/ platformSetWindowIcon() for taskbars that only use that (e.g. XFCE) or if no .desktop file is installed

  WinStateAtoms.NET_WM_STATE = XInternAtom(xDpy, "_NET_WM_STATE", False);
  WinStateAtoms.NET_WM_STATE_MAXIMIZED_VERT = XInternAtom(xDpy, "_NET_WM_STATE_MAXIMIZED_VERT", False);
  WinStateAtoms.NET_WM_STATE_MAXIMIZED_HORZ = XInternAtom(xDpy, "_NET_WM_STATE_MAXIMIZED_HORZ", False);
  WinStateAtoms.NET_WM_STATE_FULLSCREEN = XInternAtom(xDpy, "_NET_WM_STATE_FULLSCREEN", False);
  WinStateAtoms.NET_FRAME_EXTENTS = XInternAtom(xDpy, "_NET_FRAME_EXTENTS", False);
  // initial state can be set via _NET_WM_STATE property before window is mapped
  if(winrect.maximized) {
    Atom maxstate[2] = {WinStateAtoms.NET_WM_STATE_MAXIMIZED_VERT, WinStateAtoms.NET_WM_STATE_MAXIMIZED_HORZ};
    XChangeProperty(xDpy, xWin, WinStateAtoms.NET_WM_STATE, XA_ATOM, 32, PropModeReplace,
        (unsigned char*)maxstate, 2);
    winGeom.maximized = true;
  }
  XMapWindow(xDpy, xWin);

  WMAtoms.WM_PROTOCOLS = XInternAtom(xDpy, "WM_PROTOCOLS", False);
  WMAtoms.NET_WM_PING = XInternAtom(xDpy, "_NET_WM_PING", False);
  WMAtoms.WM_DELETE_WINDOW = XInternAtom(xDpy, "WM_DELETE_WINDOW", False);
  if(!XSetWMProtocols(xDpy, xWin, &WMAtoms.WM_DELETE_WINDOW, 1))
    LOGE("Couldn't register WM_DELETE_WINDOW\n");

  if(mainCtx) {
    glXMakeCurrent(xDpy, xWin, mainCtx);
    //gladLoadGL();
    const char* glXexts = glXQueryExtensionsString(xDpy, DefaultScreen(xDpy));

    if(cfg.flags & PlatformConfig::GL_VSYNC) {
      auto glXSwapIntervalEXT =
          (PFNGLXSWAPINTERVALEXTPROC) glXGetProcAddress((const GLubyte*)"glXSwapIntervalEXT");
      if(!glXSwapIntervalEXT) {
        LOGE("glXSwapIntervalEXT not available - vsync disabled");
        cfg.flags &= ~PlatformConfig::GL_VSYNC;
      }
      else {
        int dfltswap = strstr(glXexts, "GLX_EXT_swap_control_tear") ? -1 : 1;
        glXSwapIntervalEXT(xDpy, xWin, cfg.swapInterval ? cfg.swapInterval : dfltswap);
      }
    }
  }

  // setup input context for keyboard input; use the user's locale (not the default "C") for XIM, so input
  //  method servers (ibus, fcitx) and locale specific Compose files can be used (as done by GLFW)
  if(strcmp(setlocale(LC_CTYPE, NULL), "C") == 0) { setlocale(LC_CTYPE, ""); }
  XSetLocaleModifiers("");
  XIM xIM = XOpenIM(xDpy, 0, 0, 0);
  if(!xIM) {
    XSetLocaleModifiers("@im=none");  // fallback to internal input method
    xIM = XOpenIM(xDpy, 0, 0, 0);
  }
  xContext.ic = XCreateIC(xIM, XNInputStyle,
      XIMPreeditNothing | XIMStatusNothing, XNClientWindow, xWin, XNFocusWindow, xWin, NULL);
  if(textInputActive) { XSetICFocus(xContext.ic); }

  initKeycodeToSDLK();

  // mouse/pen/touch input setup
  linuxInitTablet(xDpy, xWin);
  // XGetWindowAttributes is slow, so don't call every frame
  XWindowAttributes winAttrs;
  XGetWindowAttributes(xDpy, xWin, &winAttrs);
  xContext.width = winAttrs.width;
  xContext.height = winAttrs.height;

  return &xContext;
}

void platformShutdown()
{
  auto xDpy = xContext.dpy;
  auto xWin = xContext.win;
  glXMakeCurrent(xDpy, None, NULL);
  // shared context must have been released by its thread (platformMakeSharedGLContextCurrent(false))
  if(xContext.auxCtx) { glXDestroyContext(xDpy, xContext.auxCtx); }
  xContext.auxCtx = NULL;
  if(xContext.img)
    deleteShmImage(xDpy, xContext.img, &shminfo);

  xContext.img = NULL;
  XCloseDisplay(xDpy);
  xContext.dpy = NULL;
}

// window is used as drawable since context is only used for rendering to FBOs
bool platformMakeSharedGLContextCurrent(bool current)
{
  if(!xContext.auxCtx) { return false; }
  return glXMakeCurrent(xContext.dpy, current ? xContext.win : None, current ? xContext.auxCtx : NULL);
}

// returns normal (non-maximized) geometry relative to display containing it
WindowPos platformGetWindowPos()
{
  updateWinGeom();
  auto mons = getMonitors(xContext.dpy);
  int disp = monitorForPoint(mons, winGeom.x + winGeom.w/2, winGeom.y + winGeom.h/2);
  const SDL_Rect& mon = mons[disp];
  return WindowPos{winGeom.x - mon.x, winGeom.y - mon.y, winGeom.w, winGeom.h, winGeom.maximized, disp};
}

struct X11Cursor : public PlatformCursor {
  X11Cursor(Cursor c) : cursor(c) {} //PlatformCursor(const Image* image, int hot_x, int hot_y);
  ~X11Cursor() override { XFreeCursor(xContext.dpy, cursor); }
  Cursor cursor;
};

void platformSetCursor(const PlatformCursor* cursor)
{
  //XUndefineCursor(dpy, win) or XDefineCursor(dpy, win, None) to restore system cursor
  XDefineCursor(xContext.dpy, xContext.win, cursor ? static_cast<const X11Cursor*>(cursor)->cursor : None);
  XFlush(xContext.dpy);
}

std::unique_ptr<PlatformCursor> platformCreateCursor(const Image* image, int hot_x, int hot_y)
{
  XcursorImage* cursorImage = XcursorImageCreate(image->width, image->height);
  if(!cursorImage) { return {}; }
  cursorImage->xhot = hot_x;
  cursorImage->yhot = hot_y;
  cursorImage->delay = 0; // Only used for animated cursors
  // Image is RGBA bytes, not premultiplied; Xcursor expects premultiplied ARGB words
  const unsigned char* px = image->constBytes();
  for(int ii = 0; ii < image->width*image->height; ++ii, px += 4) {
    unsigned int a = px[3];
    cursorImage->pixels[ii] = a << 24 | (px[0]*a + 127)/255 << 16 | (px[1]*a + 127)/255 << 8 | (px[2]*a + 127)/255;
  }
  Cursor cursor = XcursorImageLoadCursor(xContext.dpy, cursorImage);
  XcursorImageDestroy(cursorImage);
  return std::make_unique<X11Cursor>(cursor);
}

void platformSetWindowIcon(const Image* images, int count)
{
  // _NET_WM_ICON: for each image, width, height, then width*height ARGB pixels (not premultiplied); format 32
  //  property data is passed to Xlib as an array of long (64 bits on LP64), one value per element
  std::vector<long> data;
  for(int ii = 0; ii < count; ++ii) {
    const Image& img = images[ii];
    const unsigned char* px = img.constBytes();
    if(!px) { continue; }
    data.push_back(img.width);
    data.push_back(img.height);
    for(int jj = 0; jj < img.width*img.height; ++jj, px += 4)  // RGBA bytes -> ARGB
      data.push_back((unsigned long)px[3] << 24 | px[0] << 16 | px[1] << 8 | px[2]);
  }
  Atom netWmIcon = XInternAtom(xContext.dpy, "_NET_WM_ICON", False);
  if(data.empty())
    XDeleteProperty(xContext.dpy, xContext.win, netWmIcon);
  else
    XChangeProperty(xContext.dpy, xContext.win, netWmIcon, XA_CARDINAL, 32, PropModeReplace,
        (const unsigned char*)data.data(), int(data.size()));
  XFlush(xContext.dpy);
}

#define _NET_WM_STATE_REMOVE        0
#define _NET_WM_STATE_ADD           1
#define _NET_WM_STATE_TOGGLE        2

// Helper function to send the EWMH state message
static bool SendWMStateMessage(Display* display, Window window, long action)
{
  if(!display || window == None) { return false; }
  Atom wmState = XInternAtom(display, "_NET_WM_STATE", False);
  Atom wmFullscreen = XInternAtom(display, "_NET_WM_STATE_FULLSCREEN", False);
  if(wmState == None || wmFullscreen == None) { return false; }

  XEvent xev;
  memset(&xev, 0, sizeof(xev));
  xev.type = ClientMessage;
  xev.xclient.window = window;
  xev.xclient.message_type = wmState;
  xev.xclient.format = 32;
  xev.xclient.data.l[0] = action;         // Remove, Add, or Toggle
  xev.xclient.data.l[1] = wmFullscreen;   // Target state
  xev.xclient.data.l[3] = 1;              // Source indication

  Status status = XSendEvent(display, DefaultRootWindow(display),
      False, SubstructureRedirectMask | SubstructureNotifyMask, &xev);

  XFlush(display);
  return status != 0;
}

void platformSetFullscreen(bool enable)
{
  SendWMStateMessage(xContext.dpy, xContext.win, enable ? _NET_WM_STATE_ADD : _NET_WM_STATE_REMOVE);
}

// no simple X11 API to show a message box; only needed for errors initializing OpenGL or ugui
void platformMessageBox(std::string title, std::string msg)
{
  // exec directly (not via shell) so title and msg don't need quoting
  pid_t pid = fork();
  if(pid == 0) {
    execlp("xmessage", "xmessage", "-center", "-title", title.c_str(), msg.c_str(), (char*)NULL);
    _exit(127);
  }
  if(pid > 0) { waitpid(pid, NULL, 0); }
  else { LOGE("%s: %s", title.c_str(), msg.c_str()); }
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

void* platformGetNativeWindow() { return (void*)xContext.win; }

// only needed for soft keyboard
void PLATFORM_setImeText(const char* text, int selStart, int selEnd) {}

bool platformOpenURL(const char* url)
{
  return system(fstring("xdg-open '%s' || x-www-browser '%s' &", url, url).c_str()) == 0;
}

int main(int argc, char* argv[])
{
  // argv[0] may be relative, a symlink, or just the name if found via PATH; app expects actual path (e.g. to
  //  find resources next to executable), as SDL_GetBasePath() provided
  static char exepath[PATH_MAX];
  ssize_t len = readlink("/proc/self/exe", exepath, sizeof(exepath) - 1);
  if(argc > 0 && len > 0) {
    exepath[len] = '\0';
    argv[0] = exepath;
  }
  return appMain(argc, argv);
}
