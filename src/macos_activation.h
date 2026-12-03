#pragma once

struct SDL_Window;

// Bring the application to the front and give the window keyboard focus, so
// shortcuts work without first clicking the window. No-op off macOS.
#ifdef __APPLE__
void macos_activate_window(SDL_Window* window);
#else
inline void macos_activate_window(SDL_Window*) {}
#endif
