// Keep the native window's complete frame inside a display's usable area.
#pragma once

#include <SDL3/SDL.h>

namespace platform
{

struct WindowBorders
{
    int top = 0;
    int left = 0;
    int bottom = 0;
    int right = 0;
};

SDL_Rect UsableBoundsFor(SDL_Window* window);
SDL_Rect FitWindowToBounds(SDL_Rect client, const SDL_Rect& bounds, const WindowBorders& borders);
void KeepWindowOnScreen(SDL_Window* window);

// Coalesce these events, then check after the window manager finishes the batch.
bool NeedsWindowScreenCheck(const SDL_Event& event, SDL_WindowID window);

} // namespace platform
