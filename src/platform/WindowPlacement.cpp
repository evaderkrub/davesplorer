#include "platform/WindowPlacement.h"

#include <algorithm>

namespace platform
{

SDL_Rect FitWindowToBounds(SDL_Rect client, const SDL_Rect& bounds, const WindowBorders& borders)
{
    if (bounds.w <= 0 || bounds.h <= 0) return client;

    // Even a very small work area must take precedence over our preferred
    // minimum size. Keep the title bar reachable if the frame alone won't fit.
    client.w = std::clamp(client.w, 1, std::max(1, bounds.w - borders.left - borders.right));
    client.h = std::clamp(client.h, 1, std::max(1, bounds.h - borders.top - borders.bottom));
    const int minX = bounds.x + borders.left;
    const int minY = bounds.y + borders.top;
    const int maxX = std::max(minX, bounds.x + bounds.w - borders.right - client.w);
    const int maxY = std::max(minY, bounds.y + bounds.h - borders.bottom - client.h);
    client.x = std::clamp(client.x, minX, maxX);
    client.y = std::clamp(client.y, minY, maxY);
    return client;
}

SDL_Rect UsableBoundsFor(SDL_Window* window)
{
    SDL_DisplayID display = window ? SDL_GetDisplayForWindow(window) : 0;
    if (display == 0) display = SDL_GetPrimaryDisplay();
    SDL_Rect bounds{0, 0, 0, 0};
    if (!SDL_GetDisplayUsableBounds(display, &bounds) || bounds.w <= 0 || bounds.h <= 0)
        {
        if (!SDL_GetDisplayBounds(display, &bounds) || bounds.w <= 0 || bounds.h <= 0)
            bounds = SDL_Rect{0, 0, 1280, 800};
        }
    return bounds;
}

void KeepWindowOnScreen(SDL_Window* window)
{
    const SDL_WindowFlags flags = SDL_GetWindowFlags(window);
    // The window manager owns these states. Check again on restore, when
    // the normal rectangle may still refer to a previous display layout.
    if (flags & (SDL_WINDOW_MAXIMIZED | SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MINIMIZED)) return;

    WindowBorders borders;
    if (!SDL_GetWindowBordersSize(window, &borders.top, &borders.left, &borders.bottom, &borders.right))
        borders = {};

    SDL_Rect client{};
    if (!SDL_GetWindowSize(window, &client.w, &client.h) ||
        !SDL_GetWindowPosition(window, &client.x, &client.y)) return;
    SDL_Rect fitted = FitWindowToBounds(client, UsableBoundsFor(window), borders);
    if (fitted.w != client.w || fitted.h != client.h)
        {
        SDL_SetWindowSize(window, fitted.w, fitted.h);
        // Resizing can also move the window. On asynchronous backends the
        // request must finish before we calculate the final position.
        SDL_SyncWindow(window);
        if (!SDL_GetWindowSize(window, &client.w, &client.h) ||
            !SDL_GetWindowPosition(window, &client.x, &client.y)) return;
        fitted = FitWindowToBounds(client, UsableBoundsFor(window), borders);
        }
    if (fitted.x != client.x || fitted.y != client.y)
        SDL_SetWindowPosition(window, fitted.x, fitted.y);
}

bool NeedsWindowScreenCheck(const SDL_Event& event, SDL_WindowID window)
{
    if (event.type >= SDL_EVENT_DISPLAY_FIRST && event.type <= SDL_EVENT_DISPLAY_LAST) return true;
    switch (event.type)
        {
        case SDL_EVENT_WINDOW_SHOWN:
        case SDL_EVENT_WINDOW_RESTORED:
        case SDL_EVENT_WINDOW_DISPLAY_CHANGED:
        case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED:
        case SDL_EVENT_WINDOW_LEAVE_FULLSCREEN:
            return event.window.windowID == window;
        default:
            return false;
        }
}

} // namespace platform
