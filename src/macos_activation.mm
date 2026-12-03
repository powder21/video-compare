#include "macos_activation.h"
#include <SDL2/SDL.h>
#include <SDL2/SDL_syswm.h>
#import <AppKit/AppKit.h>

void macos_activate_window(SDL_Window* window) {
  SDL_SysWMinfo info;
  SDL_VERSION(&info.version);

  // The dummy video driver used by the tests has no Cocoa window
  if (!SDL_GetWindowWMInfo(window, &info) || info.subsystem != SDL_SYSWM_COCOA) {
    return;
  }

  // Launched from a terminal, the terminal stays the active application and
  // keeps the keyboard; SDL's own activation request at startup is not always
  // honored. Ask again now that the window exists, and make it the key window.
  if (@available(macOS 14.0, *)) {
    [NSApp activate];
  } else {
    [NSApp activateIgnoringOtherApps:YES];
  }
  [info.info.cocoa.window makeKeyAndOrderFront:nil];
}
