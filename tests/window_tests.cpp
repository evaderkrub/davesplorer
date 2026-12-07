// Geometry/event regressions run headlessly under CTest. Running this binary
// without SDL_VIDEODRIVER=dummy also checks the native, hidden window frame.
#include "platform/WindowPlacement.h"

#include <cstdio>

namespace
{

int failures = 0;
int checks = 0;

#define CHECK(cond) do { ++checks; if (!(cond)) { ++failures; \
    std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

bool Equal(const SDL_Rect& a, const SDL_Rect& b)
{
    return a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h;
}

bool FrameFits(const SDL_Rect& client, const SDL_Rect& bounds, const platform::WindowBorders& borders)
{
    return client.x - borders.left >= bounds.x && client.y - borders.top >= bounds.y &&
           client.x + client.w + borders.right <= bounds.x + bounds.w &&
           client.y + client.h + borders.bottom <= bounds.y + bounds.h;
}

void TestGeometry()
{
    struct Case
    {
        const char* name;
        SDL_Rect client, bounds;
        platform::WindowBorders borders;
        SDL_Rect expected;
    };
    const Case cases[] = {
        {"saved 4K size on laptop", {0, 0, 3840, 2160}, {0, 0, 1366, 728}, {31, 8, 8, 8}, {8, 31, 1350, 689}},
        {"resolution reduced", {1200, 700, 1200, 900}, {0, 0, 800, 560}, {31, 8, 8, 8}, {8, 31, 784, 521}},
        {"disconnected right monitor", {3000, 800, 800, 600}, {0, 0, 1920, 1040}, {31, 8, 8, 8}, {1112, 432, 800, 600}},
        {"negative monitor coordinates", {-4000, -2000, 1000, 700}, {-1920, -1080, 1920, 1040}, {31, 8, 8, 8}, {-1912, -1049, 1000, 700}},
        {"top taskbar", {0, 0, 1200, 800}, {0, 48, 1920, 1032}, {31, 8, 8, 8}, {8, 79, 1200, 800}},
        {"left taskbar", {0, 0, 1200, 800}, {80, 0, 1840, 1080}, {31, 8, 8, 8}, {88, 31, 1200, 800}},
        {"larger DPI frame", {0, 0, 1920, 1080}, {0, 0, 1920, 1040}, {62, 16, 16, 16}, {16, 62, 1888, 962}},
        {"small remote desktop", {0, 0, 1000, 800}, {0, 0, 160, 120}, {31, 8, 8, 8}, {8, 31, 144, 81}},
        {"already visible", {240, 150, 1000, 700}, {0, 0, 1920, 1040}, {31, 8, 8, 8}, {240, 150, 1000, 700}},
        {"visible secondary monitor", {-1700, 100, 1000, 700}, {-1920, 0, 1920, 1040}, {31, 8, 8, 8}, {-1700, 100, 1000, 700}},
        {"borders unavailable", {-400, -200, 1920, 1080}, {0, 0, 1280, 720}, {}, {0, 0, 1280, 720}}
    };
    for (const Case& c : cases)
        {
        std::printf("Geometry: %s\n", c.name);
        const SDL_Rect fitted = platform::FitWindowToBounds(c.client, c.bounds, c.borders);
        CHECK(Equal(fitted, c.expected));
        CHECK(FrameFits(fitted, c.bounds, c.borders));
        CHECK(Equal(platform::FitWindowToBounds(fitted, c.bounds, c.borders), fitted));
        }
}

void TestEvents()
{
    constexpr SDL_WindowID window = 7;
    const SDL_EventType triggers[] = {
        SDL_EVENT_DISPLAY_ADDED, SDL_EVENT_DISPLAY_REMOVED, SDL_EVENT_DISPLAY_MOVED,
        SDL_EVENT_DISPLAY_DESKTOP_MODE_CHANGED, SDL_EVENT_DISPLAY_CURRENT_MODE_CHANGED,
        SDL_EVENT_DISPLAY_CONTENT_SCALE_CHANGED,
        SDL_EVENT_WINDOW_SHOWN, SDL_EVENT_WINDOW_RESTORED, SDL_EVENT_WINDOW_DISPLAY_CHANGED,
        SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED, SDL_EVENT_WINDOW_LEAVE_FULLSCREEN
    };
    for (SDL_EventType type : triggers)
        {
        SDL_Event event{};
        event.type = type;
        event.window.windowID = window;
        CHECK(platform::NeedsWindowScreenCheck(event, window));
        if (type >= SDL_EVENT_WINDOW_FIRST && type <= SDL_EVENT_WINDOW_LAST)
            CHECK(!platform::NeedsWindowScreenCheck(event, window + 1));
        }
    // A normal drag/resize must not make the application fight the user.
    const SDL_EventType ignored[] = {
        SDL_EVENT_WINDOW_MOVED, SDL_EVENT_WINDOW_RESIZED, SDL_EVENT_WINDOW_MINIMIZED,
        SDL_EVENT_WINDOW_MAXIMIZED, SDL_EVENT_MOUSE_MOTION, SDL_EVENT_QUIT
    };
    for (SDL_EventType type : ignored)
        {
        SDL_Event event{};
        event.type = type;
        event.window.windowID = window;
        CHECK(!platform::NeedsWindowScreenCheck(event, window));
        }
}

SDL_Rect WindowRect(SDL_Window* window)
{
    SDL_Rect rect{};
    CHECK(SDL_GetWindowSize(window, &rect.w, &rect.h));
    CHECK(SDL_GetWindowPosition(window, &rect.x, &rect.y));
    return rect;
}

void TestWindow()
{
    CHECK(SDL_Init(SDL_INIT_VIDEO));
    if (!SDL_WasInit(SDL_INIT_VIDEO)) return;
    std::printf("Window backend: %s\n", SDL_GetCurrentVideoDriver());
    SDL_Window* window = SDL_CreateWindow("Davesplorer placement test", 600, 400,
                                        SDL_WINDOW_HIDDEN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    CHECK(window != nullptr);
    if (window)
        {
        const SDL_Rect bounds = platform::UsableBoundsFor(window);
        CHECK(SDL_SetWindowSize(window, bounds.w * 2, bounds.h * 2));
        CHECK(SDL_SetWindowPosition(window, bounds.x + bounds.w + 500, bounds.y + bounds.h + 500));
        SDL_SyncWindow(window);
        platform::KeepWindowOnScreen(window);
        SDL_SyncWindow(window);
        platform::WindowBorders borders;
        SDL_GetWindowBordersSize(window, &borders.top, &borders.left, &borders.bottom, &borders.right);
        const SDL_Rect fitted = WindowRect(window);
        CHECK(FrameFits(fitted, platform::UsableBoundsFor(window), borders));
        CHECK(SDL_GetWindowFlags(window) & SDL_WINDOW_HIDDEN);
        platform::KeepWindowOnScreen(window);
        SDL_SyncWindow(window);
        CHECK(Equal(WindowRect(window), fitted));
        SDL_DestroyWindow(window);
        }
    SDL_Quit();
}

} // namespace

int main()
{
    TestGeometry();
    TestEvents();
    TestWindow();
    std::printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
