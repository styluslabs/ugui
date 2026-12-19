#ifndef SVGGUI_PLATFORM_H
#define SVGGUI_PLATFORM_H

#ifdef SVGGUI_NO_SDL
#include "svggui_sdl.h"

#ifdef __cplusplus
#include <memory>
#include <string>
#include <functional>
#include <vector>
class Image;

// Platform layer API - implemented by single-file platform layers (linuxmain.cpp, platforms/winmain.cpp, etc.)
// The application defines appMain(); platform owns the real OS entry point and calls appMain()
int appMain(int argc, char* argv[]);

typedef SDL_Window PlatformWindow;
struct WindowPos { int x, y, w, h, maximized, display; };
struct PlatformConfig {
  // NO_TOUCH_HISTORY: don't send historical (Android, Windows pen) or coalesced (iOS) touch/stylus points, only
  //  current
  enum Flags { USE_GL = 1, GL_VSYNC = 1<<1, GL_SHARED_CTX = 1<<2, SRGB = 1<<3, NO_TOUCH_HISTORY = 1<<4 };
  const char* title;
  const char* winClass;
  WindowPos pos;  // w == 0 or h == 0 to use platform default
  int flags;  // on return, USE_GL is cleared if GL could not be setup (platform falls back to SW)
  int msaa;  // GL samples; 0 for none
  int swapInterval;  // with GL_VSYNC: swap interval (e.g. -1 for adaptive vsync); 0 for default (adaptive if available)
};
struct PlatformFramebuffer { void* pixels; int width, height, rshift, gshift, bshift, ashift; };

// returns NULL on failure
PlatformWindow* platformInit(PlatformConfig& cfg);
// fn is called for every event; until set, events are dropped
void platformSetEventHandler(void (*fn)(SDL_Event*));
// translate and dispatch pending native events; if wait is true, block until at least one is available
// - must be reentrant: may be called from within the event handler (i.e. nested event loop for modal dialogs)
// - returns false if platform requests exit (app is responsible for its own quit flag)
bool platformProcessEvents(bool wait);
// for SW rendering: get framebuffer to draw into for next frame (resized as needed to match window)
PlatformFramebuffer platformGetSWFramebuffer();
// swap buffers (GL) or blit SW framebuffer to window
void platformPresent();
WindowPos platformGetWindowPos();
void platformShutdown();
// GL_SHARED_CTX: make the shared context (created by platformInit()) current on the calling thread, e.g. a worker
//  thread for offscreen rendering, or release it if current is false; returns false if there is no shared context
bool platformMakeSharedGLContextCurrent(bool current = true);

struct PlatformCursor { virtual ~PlatformCursor() = 0; };
inline PlatformCursor::~PlatformCursor() {}
std::unique_ptr<PlatformCursor> platformCreateCursor(const Image* image, int hot_x, int hot_y);
void platformSetCursor(const PlatformCursor* cursor);
void platformSetFullscreen(bool enable);
// for errors before GUI is available
void platformMessageBox(std::string title, std::string msg);
bool platformOpenURL(const char* url);
void platformKeepScreenOn(bool on);
// safe area insets (status bar, navigation bar, display cutout) in pixels; 0 on desktop and wasm, left and right
//  are 0 on Android; any pointer can be NULL
void platformGetSafeAreaInsets(float* top, float* bottom, float* left, float* right);
// status bar text and icon color: light (for dark background) if lightContent is true, else dark; no-op on
//  desktop and wasm
void platformSetStatusBarStyle(bool lightContent);
// native window: HWND (Windows), X11 Window cast to void* (Linux), UIView* (iOS), ANativeWindow* (Android; NULL
//  when no surface, changes when surface is recreated); for app-specific platform code, e.g. Wintab on Windows
void* platformGetNativeWindow();
// run fn on the thread running appMain() (for calls from other threads, e.g. Android UI thread)
void platformRunOnAppThread(std::function<void()> fn);

#ifdef __EMSCRIPTEN__
// wasmmain.cpp (requires JSPI): suspend for ms, returning to browser so async results (e.g. HTTP responses) are
//  delivered; queued events are not processed
void platformSleep(int ms);
// SvgGui timers: push event of eventType at time when (mSecSinceEpoch()); MAX_TIMESTAMP to cancel
void platformSetTimer(int64_t when, uint32_t eventType);
#endif

#if defined(__linux__) && !defined(__ANDROID__)
// linuxmain.cpp: window icon (X11 _NET_WM_ICON) for taskbars that don't use .desktop file icon (or if no .desktop
//  file is installed); one image per size, RGBA, not premultiplied.  Other platforms use the app/exe icon
void platformSetWindowIcon(const Image* images, int count);

// clipboard w/ formats besides text, identified by MIME type (e.g. "image/png"; backends map to native names);
//  text is offered as w/ SDL_SetClipboardText() (which offers only text).  Implemented by linuxmain.cpp only so far
// - data() is called only when another app requests the format and returns empty string if not available; result
//  is cached until clipboard is set again.  It may be called at any time while we own the clipboard (including at
//  shutdown on some platforms) and possibly from a thread other than the app thread, so it must be thread-safe and
//  should not reference app state that can change (e.g. capture a copy of the content to be rendered)
struct PlatformClipboardFormat { std::string mimeType; std::function<std::string()> data; };
void platformSetClipboard(const char* text, std::vector<PlatformClipboardFormat> formats);
// request clipboard contents from another app, w/ mimeTypes in order of preference ("text/plain" for text); callback
//  is called w/ the data and its MIME type, either before this returns or later (e.g. X11, where the request is
//  async; linuxmain.cpp also repeats the request each time the window gains focus); callback is not called if no
//  other app owns the clipboard or none of the types are available; callback is called on the app thread
typedef std::function<void(const unsigned char* data, size_t len, const char* mimeType)> PlatformClipboardCallback;
void platformRequestClipboard(std::vector<std::string> mimeTypes, PlatformClipboardCallback callback);
#endif

#ifdef __ANDROID__
// SDL-compatible accessors (androidApp.cpp); SDL_AndroidGetActivity returns local ref, caller must delete
void* SDL_AndroidGetJNIEnv();
void* SDL_AndroidGetActivity();
const char* SDL_AndroidGetExternalStoragePath();
// move app to background (as Home button)
void android_sendToBack();
#endif
#endif

#else
// must explicitly include SDL_config.h to support generated SDL_config.h on Linux
#include "SDL_config.h"
#include "SDL.h"

#ifdef main
#undef main
#else
#define SDL_main main
#endif

#endif

enum SvgGui_Events { SVGGUI_FINGERCANCEL=0x9F01, SVGGUI_KEYBOARD_HIDDEN, SVGGUI_IME_TEXT_UPDATE };

// random numbers for SDL_TouchID - hopefully won't collide with a real touch device id
// - originally I cut and pasted these into several files ... that was a mistake
#define PenPointerPen 0x7e401a9c
#define PenPointerEraser 0x7e401a9d

// this is a hack related to our workarounds for poll+sleep insanity in SDL_WaitEvent()
extern void PLATFORM_WakeEventLoop();
// some soft keyboard functionality depends on knowing TextEdit contents
extern void PLATFORM_setImeText(const char* text, int selStart, int selEnd);

#endif
