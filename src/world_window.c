#define WIN32_LEAN_AND_MEAN
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#include <windows.h>
#include <xinput.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "world_window.h"
#include "world_gpu.h"

enum { WIDTH = 320, HEIGHT = 240, WIDE_WIDTH = 428, MAX_WIDTH = 568 };
static const wchar_t window_class[] = L"InTheHuntNativeViewport";
static HWND window;
static BITMAPINFO bitmap;
enum { MAX_K = 4 };
static uint32_t frame[MAX_WIDTH * HEIGHT * MAX_K * MAX_K];   /* the picture, frame_k times source_w x 240 */
static int frame_k = 1;
static unsigned source_w = WIDTH;         /* columns of the presented raster */
static unsigned char keys[256];
static HMODULE controller_library;
typedef DWORD (WINAPI *ControllerState)(DWORD, XINPUT_STATE *);
static ControllerState controller_state;
static DWORD retry_at[2];
static volatile LONG discovered[2];
static HANDLE discovery_stop, discovery_thread;
static WORD pad_buttons[2];
static SHORT pad_lx[2], pad_ly[2];
static int last_device_pad;
static int button_activity;
static int rumble_active;
static DWORD rumble_until;

static void clear_pad_input(void)
{
    memset(pad_buttons, 0, sizeof pad_buttons);
    memset(pad_lx, 0, sizeof pad_lx);
    memset(pad_ly, 0, sizeof pad_ly);
}
static int fullscreen;
static RECT windowed_rect;

static int smaller(int x, int y) { return x < y ? x : y; }

/* WORLD_OFFSCREEN: pacing tests on the real display without showing the window. */
static int offscreen(void) { return getenv("WORLD_OFFSCREEN") != NULL; }

static int view_scaling, view_vsync;
static HDC back_dc;                     /* off-screen copy of the client area */
static HBITMAP back_bitmap;
static HGDIOBJ back_previous;
static int back_width, back_height;

/* Border, then the picture: whole-number scale, largest aspect fit, or the
 * whole client area. A widescreen source is cropped to its 16:9 aperture
 * (2/3 of a raster column of overscan each side, rounded per k). */
static void paint_area(HDC dc, RECT rect)
{
    int crop = source_w == (unsigned)WIDE_WIDTH ? (2 * frame_k + 1) / 3 : 0;
    int src_x0 = crop, src_w = (int)source_w * frame_k - 2 * crop, src_h = HEIGHT * frame_k;
    int scale = smaller(rect.right / (src_w / frame_k), rect.bottom / HEIGHT);
    if (scale < 1) scale = 1;
    int w = src_w / frame_k * scale, h = HEIGHT * scale;
    if (view_scaling == 1) {
        h = rect.bottom;
        w = h * src_w / src_h;
        if (w > rect.right) { w = rect.right; h = w * src_h / src_w; }
    } else if (view_scaling == 2) {
        w = rect.right;
        h = rect.bottom;
    }
    int x = (rect.right - w) / 2, y = (rect.bottom - h) / 2;
    PatBlt(dc, 0, 0, rect.right, rect.bottom, BLACKNESS);
    SetStretchBltMode(dc, COLORONCOLOR);
    {
        BITMAPINFO info = bitmap;
        info.bmiHeader.biWidth = (int)source_w * frame_k;
        info.bmiHeader.biHeight = -HEIGHT * frame_k;
        StretchDIBits(dc, x, y, w, h, src_x0, 0, src_w, src_h, frame, &info,
                      DIB_RGB_COLORS, SRCCOPY);
    }
}

/* The window is composed off screen and copied in one blit. Painting the
 * border and then the picture straight to the window showed the border
 * through the picture for part of every frame. */
static void paint(HWND hwnd, HDC dc)
{
    RECT rect;
    GetClientRect(hwnd, &rect);
    if (rect.right <= 0 || rect.bottom <= 0) return;
    if (!back_dc) back_dc = CreateCompatibleDC(dc);
    if (back_dc && (rect.right != back_width || rect.bottom != back_height)) {
        if (back_bitmap) { SelectObject(back_dc, back_previous); DeleteObject(back_bitmap); }
        back_bitmap = CreateCompatibleBitmap(dc, rect.right, rect.bottom);
        if (back_bitmap) back_previous = SelectObject(back_dc, back_bitmap);
        back_width = back_bitmap ? rect.right : 0;
        back_height = back_bitmap ? rect.bottom : 0;
    }
    if (!back_dc || !back_bitmap) { paint_area(dc, rect); return; }
    paint_area(back_dc, rect);
    BitBlt(dc, 0, 0, rect.right, rect.bottom, back_dc, 0, 0, SRCCOPY);
}

static char crt_preset[1024];
static int crt_beam;
static double source_time;

/* A CRT preset (full .slangp path, "" for none) and the beam simulator use
 * the Direct3D 12 view; with neither, the window paints itself with GDI.
 * Returns 0 with a reason when the shader view cannot be used. */
int world_window_set_crt(const char *preset, int beam, int flip, char *error, size_t error_size)
{
    int wanted = (preset && *preset) || beam || flip;
    if (!wanted) {
        /* The Direct3D view is hidden, never destroyed: re-creating the
           device during a session could lose it (DXGI_ERROR_DEVICE_REMOVED). */
        if (world_gpu_active()) {
            world_gpu_set_preset("", NULL, 0);
            world_gpu_show(0);
        }
        crt_preset[0] = 0;
        crt_beam = 0;
        if (window) InvalidateRect(window, NULL, FALSE);
        return 1;
    }
    if (!window) return 0;
    if (!world_gpu_active() && !world_gpu_open(window, error, error_size)) return 0;
    world_gpu_show(1);
    if (strcmp(preset ? preset : "", crt_preset)) {
        if (!world_gpu_set_preset(preset ? preset : "", error, error_size)) {
            if (!crt_preset[0] && !crt_beam) world_gpu_close();
            return 0;
        }
        snprintf(crt_preset, sizeof crt_preset, "%s", preset ? preset : "");
    }
    crt_beam = beam;
    world_gpu_set_options(view_scaling, beam, view_vsync != 0);
    return 1;
}

void world_window_set_source_time(double time) { source_time = time; }
int world_window_gpu(void) { return world_gpu_visible(); }

void world_window_set_view(int scaling, int vsync)
{
    view_scaling = scaling;
    view_vsync = vsync;
    if (world_gpu_active()) world_gpu_set_options(scaling, crt_beam, vsync != 0);
    if (window) InvalidateRect(window, NULL, FALSE);
}

int world_window_focused(void) { return window && GetForegroundWindow() == window; }

/* DWM's composition timing: the display refresh the window is shown at. */
typedef struct { UINT32 cbSize; UINT32 numerator, denominator; } DwmRatio;
typedef struct {
    UINT32 cbSize;
    struct { UINT32 uiNumerator, uiDenominator; } rateRefresh;
    UINT64 qpcRefreshPeriod;
    struct { UINT32 uiNumerator, uiDenominator; } rateCompose;
    UINT64 qpcVBlank, cRefresh;
    UINT cDXRefresh;
    UINT64 qpcCompose, cFrame;
    UINT cDXPresent;
    UINT64 cRefreshFrame, cFrameSubmitted;
    UINT cDXPresentSubmitted;
    UINT64 cFrameConfirmed;
    UINT cDXPresentConfirmed;
    UINT64 cRefreshConfirmed;
    UINT cDXRefreshConfirmed;
    UINT64 cFramesLate, cFramesOutstanding, cFrameDisplayed, qpcFrameDisplayed, cRefreshFrameDisplayed,
           cFrameComplete, qpcFrameComplete, cFramePending, qpcFramePending, cFramesDisplayed, cFramesComplete,
           cFramesPending, cFramesAvailable, cFramesDropped, cFramesMissed, cRefreshNextDisplayed,
           cRefreshNextPresented, cRefreshesDisplayed, cRefreshesPresented, cRefreshStarted, cPixelsReceived,
           cPixelsDrawn, cBuffersEmpty;
} DwmTiming;
static HRESULT (WINAPI *dwm_flush)(void);
static HRESULT (WINAPI *dwm_timing)(HWND, DwmTiming *);

static void load_dwm(void)
{
    static int looked;
    if (looked) return;
    looked = 1;
    HMODULE library = LoadLibraryW(L"dwmapi.dll");
    if (!library) return;
    dwm_flush = (HRESULT (WINAPI *)(void))(void *)GetProcAddress(library, "DwmFlush");
    dwm_timing = (HRESULT (WINAPI *)(HWND, DwmTiming *))(void *)GetProcAddress(library, "DwmGetCompositionTimingInfo");
}

/* The display refresh in Hz, or 0 when it is unknown or the window is hidden. */
static double cached_refresh_hz;
double world_window_refresh_hz(void)
{
    if (!window || IsIconic(window)) return 0.0;
    if (cached_refresh_hz > 0) return cached_refresh_hz;
    load_dwm();
    if (dwm_timing) {
        DwmTiming t;
        memset(&t, 0, sizeof t);
        t.cbSize = sizeof t;
        if (SUCCEEDED(dwm_timing(NULL, &t)) && t.rateRefresh.uiDenominator && t.rateRefresh.uiNumerator)
            return cached_refresh_hz = (double)t.rateRefresh.uiNumerator / (double)t.rateRefresh.uiDenominator;
    }
    DEVMODEW mode;
    memset(&mode, 0, sizeof mode);
    mode.dmSize = sizeof mode;
    if (EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS, &mode) && mode.dmDisplayFrequency > 1)
        return cached_refresh_hz = (double)mode.dmDisplayFrequency;
    return 0.0;
}

/* Block until the next display refresh has taken the last presented frame. */
void world_window_wait_vblank(void)
{
    if (world_gpu_visible()) {
        world_gpu_wait_frame();
        return;
    }
    load_dwm();
    if (dwm_flush) dwm_flush();
    else Sleep(1);
}

/* Headless check of the window picture: the same border and centred
 * integer-scaled frame, painted into an off-screen width x height bitmap. */
int world_window_compose_bmp(const uint32_t *pixels, unsigned src_width, int width, int height, const char *path)
{
    if (!pixels || width < WIDTH || height < HEIGHT || width > 8192 || height > 8192) return 0;
    source_w = src_width;
    memcpy(frame, pixels, sizeof(uint32_t) * source_w * HEIGHT);
    frame_k = 1;
    bitmap.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bitmap.bmiHeader.biWidth = (int)source_w;
    bitmap.bmiHeader.biHeight = -HEIGHT;
    bitmap.bmiHeader.biPlanes = 1;
    bitmap.bmiHeader.biBitCount = 32;
    bitmap.bmiHeader.biCompression = BI_RGB;
    BITMAPINFO info = bitmap;
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;
    void *bits = NULL;
    HDC dc = CreateCompatibleDC(NULL);
    HBITMAP target = dc ? CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, NULL, 0) : NULL;
    int ok = 0;
    if (target) {
        HGDIOBJ previous = SelectObject(dc, target);
        RECT rect = {0, 0, width, height};
        paint_area(dc, rect);
        GdiFlush();
        FILE *f = fopen(path, "wb");
        if (f) {
            BITMAPFILEHEADER file = {0};
            size_t size = (size_t)width * height * 4;
            file.bfType = 0x4d42;
            file.bfOffBits = sizeof file + sizeof info.bmiHeader;
            file.bfSize = (DWORD)(file.bfOffBits + size);
            ok = fwrite(&file, sizeof file, 1, f) == 1 &&
                 fwrite(&info.bmiHeader, sizeof info.bmiHeader, 1, f) == 1 &&
                 fwrite(bits, size, 1, f) == 1;
            ok = (fclose(f) == 0) && ok;
        }
        SelectObject(dc, previous);
        DeleteObject(target);
    }
    if (dc) DeleteDC(dc);
    return ok;
}

static LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM wp, LPARAM lp)
{
    switch (message) {
    case WM_DISPLAYCHANGE:
    case WM_MOVE:
        cached_refresh_hz = 0;
        return DefWindowProcW(hwnd, message, wp, lp);
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        if (!world_gpu_visible()) paint(hwnd, dc);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_PRINTCLIENT:
        paint(hwnd, (HDC)wp);
        return 0;
    case WM_SIZE:
        InvalidateRect(hwnd, NULL, FALSE);
        return 0;
    case WM_GETMINMAXINFO: {
        RECT minimum = { 0, 0, WIDTH, HEIGHT };
        AdjustWindowRect(&minimum, WS_OVERLAPPEDWINDOW, FALSE);
        MINMAXINFO *info = (MINMAXINFO *)lp;
        info->ptMinTrackSize.x = minimum.right - minimum.left;
        info->ptMinTrackSize.y = minimum.bottom - minimum.top;
        return 0;
    }
    case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_MBUTTONDOWN: case WM_XBUTTONDOWN:
        button_activity = 1;
        return DefWindowProcW(hwnd, message, wp, lp);
    case WM_KEYDOWN:
    case WM_KEYUP:
        if (message == WM_KEYDOWN) button_activity = 1;
        if (wp < sizeof keys) {
            if (message == WM_KEYDOWN && !keys[wp]) last_device_pad = 0;
            keys[wp] = message == WM_KEYDOWN;
        }
        return 0;
    case WM_SYSKEYDOWN:
    case WM_SYSKEYUP:
        if (message == WM_SYSKEYDOWN) button_activity = 1;
        /* A key released while Alt is held arrives here, not as WM_KEYUP. */
        else if (wp < sizeof keys) keys[wp] = 0;
        /* F10 and Alt arrive as system keys; keep them out of the menu bar. */
        if (wp == VK_F10 && wp < sizeof keys) { keys[wp] = message == WM_SYSKEYDOWN; return 0; }
        return DefWindowProcW(hwnd, message, wp, lp);
    case WM_KILLFOCUS:
        memset(keys, 0, sizeof keys);
        clear_pad_input();
        if (rumble_active) world_window_rumble(0, 0);
        return 0;
    case 0x02e0: { /* WM_DPICHANGED, including builds with older SDK headers. */
        const RECT *bounds = (const RECT *)lp;
        SetWindowPos(hwnd, NULL, bounds->left, bounds->top,
                     bounds->right - bounds->left, bounds->bottom - bounds->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        InvalidateRect(hwnd, NULL, FALSE);
        return 0;
    }
    case WM_DESTROY:
        window = NULL;
        return 0;
    default:
        return DefWindowProcW(hwnd, message, wp, lp);
    }
}

/* Probing an empty XInput slot may enter device enumeration. Keep discovery
 * off the display thread. Connected pads are still sampled at the board tick. */
static DWORD WINAPI discover_controllers(void *unused)
{
    (void)unused;
    do {
        for (unsigned i=0;i<2;++i) {
            if (InterlockedCompareExchange(&discovered[i],0,0)) continue;
            XINPUT_STATE state;
            if (controller_state(i,&state)==ERROR_SUCCESS)
                InterlockedExchange(&discovered[i],1);
        }
    } while (WaitForSingleObject(discovery_stop,750)==WAIT_TIMEOUT);
    return 0;
}

static void open_controllers(void)
{
    static const wchar_t *const names[] = { L"\\xinput1_4.dll", L"\\xinput9_1_0.dll" };
    wchar_t path[MAX_PATH];
    UINT prefix = GetSystemDirectoryW(path, MAX_PATH);
    if (!prefix || prefix >= MAX_PATH - 20) return;
    for (unsigned i = 0; i < sizeof names / sizeof names[0]; ++i) {
        lstrcpyW(path + prefix, names[i]);
        controller_library = LoadLibraryW(path);
        if (!controller_library) continue;
        controller_state = (ControllerState)(void *)GetProcAddress(controller_library, "XInputGetState");
        if (controller_state) {
            /* Prime once during startup, so already-connected controllers
             * work on the very first interactive frame. */
            for (unsigned player=0;player<2;++player) {
                XINPUT_STATE state;
                discovered[player]=controller_state(player,&state)==ERROR_SUCCESS;
            }
            discovery_stop=CreateEventW(NULL,TRUE,FALSE,NULL);
            if (discovery_stop)
                discovery_thread=CreateThread(NULL,0,discover_controllers,NULL,0,NULL);
            return;
        }
        FreeLibrary(controller_library);
        controller_library = NULL;
    }
}

int world_window_open(void)
{
    if (window) return 1;
    typedef BOOL (WINAPI *SetDpiContext)(HANDLE);
    SetDpiContext set_dpi_context = (SetDpiContext)(void *)GetProcAddress(
        GetModuleHandleW(L"user32.dll"), "SetProcessDpiAwarenessContext");
    typedef BOOL (WINAPI *SetDpiAware)(void);
    SetDpiAware set_dpi_aware = (SetDpiAware)(void *)GetProcAddress(
        GetModuleHandleW(L"user32.dll"), "SetProcessDPIAware");
    if ((!set_dpi_context || !set_dpi_context((HANDLE)(INT_PTR)-4)) && set_dpi_aware)
        set_dpi_aware();
    WNDCLASSW wc;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = window_proc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.hCursor = LoadCursorW(NULL, MAKEINTRESOURCEW(32512));
    wc.hIcon = LoadIconW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(1));
    wc.lpszClassName = window_class;
    if (!RegisterClassW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return 0;

    memset(frame, 0, sizeof frame);
    memset(keys, 0, sizeof keys);
    bitmap.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bitmap.bmiHeader.biWidth = WIDTH;
    bitmap.bmiHeader.biHeight = -HEIGHT;
    bitmap.bmiHeader.biPlanes = 1;
    bitmap.bmiHeader.biBitCount = 32;
    bitmap.bmiHeader.biCompression = BI_RGB;

    RECT work;
    if (!SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0))
        SetRect(&work, 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN));
    RECT decoration = { 0, 0, 0, 0 };
    AdjustWindowRect(&decoration, WS_OVERLAPPEDWINDOW, FALSE);
    int dw = decoration.right - decoration.left, dh = decoration.bottom - decoration.top;
    int scale = smaller(3, smaller((work.right - work.left - dw) / WIDTH,
                                   (work.bottom - work.top - dh) / HEIGHT));
    if (scale < 1) scale = 1;
    int w = WIDTH * scale + dw, h = HEIGHT * scale + dh;
    window = CreateWindowExW(0, window_class, L"In the Hunt", WS_OVERLAPPEDWINDOW,
                             (work.left + work.right - w) / 2, (work.top + work.bottom - h) / 2,
                             w, h, NULL, NULL, wc.hInstance, NULL);
    if (!window) return 0;
    open_controllers();
    ShowWindow(window, offscreen() ? SW_SHOWNOACTIVATE : SW_SHOWNORMAL);
    UpdateWindow(window);
    return 1;
}

static void poll_controller(unsigned player, uint16_t *held, uint16_t *buttons)
{
    if (!controller_state) return;
    if (discovery_thread && !InterlockedCompareExchange(&discovered[player],0,0)) return;
    DWORD now = GetTickCount();
    if (!discovery_thread && retry_at[player] && (LONG)(now - retry_at[player]) < 0) return;
    XINPUT_STATE state;
    if (controller_state(player, &state) != ERROR_SUCCESS) {
        /* Menu navigation also consumes these cached levels. Do not leave a
           held direction or Start behind when the controller disconnects. */
        pad_buttons[player] = 0;
        pad_lx[player] = pad_ly[player] = 0;
        InterlockedExchange(&discovered[player],0);
        retry_at[player] = now + 1000;
        return;
    }
    retry_at[player] = 0;
    XINPUT_GAMEPAD *pad = &state.Gamepad;
    if (pad->wButtons || pad->bLeftTrigger > XINPUT_GAMEPAD_TRIGGER_THRESHOLD ||
        pad->bRightTrigger > XINPUT_GAMEPAD_TRIGGER_THRESHOLD) button_activity = 1;
    WORD pressed = pad->wButtons;
    if ((pressed & ~pad_buttons[player]) || (pad->sThumbLX > 12000 && pad_lx[player] <= 12000) ||
        (pad->sThumbLX < -12000 && pad_lx[player] >= -12000) ||
        (pad->sThumbLY > 12000 && pad_ly[player] <= 12000) ||
        (pad->sThumbLY < -12000 && pad_ly[player] >= -12000)) last_device_pad = 1;
    pad_buttons[player] = pressed;
    pad_lx[player] = pad->sThumbLX;
    pad_ly[player] = pad->sThumbLY;
    unsigned value = 0;
    if ((pressed & XINPUT_GAMEPAD_DPAD_RIGHT) || pad->sThumbLX > 12000) value |= 1;
    if ((pressed & XINPUT_GAMEPAD_DPAD_LEFT) || pad->sThumbLX < -12000) value |= 2;
    if ((pressed & XINPUT_GAMEPAD_DPAD_DOWN) || pad->sThumbLY < -12000) value |= 4;
    if ((pressed & XINPUT_GAMEPAD_DPAD_UP) || pad->sThumbLY > 12000) value |= 8;
    if (pressed & XINPUT_GAMEPAD_A) value |= 0x80;
    if (pressed & XINPUT_GAMEPAD_B) value |= 0x40;
    *held |= (uint16_t)(value << (player * 8));
    /* A is also the cabinet's start button (start, join, continue); the
       pad's own Start button opens the pause menu instead. */
    if (pressed & XINPUT_GAMEPAD_A) *buttons |= (uint16_t)(1 << player);
    if (pressed & XINPUT_GAMEPAD_BACK) *buttons |= (uint16_t)(4 << player);
}

int world_window_button_activity(void)
{
    return button_activity;
}

int world_window_poll(uint16_t *pads, uint16_t *system)
{
    button_activity = 0;
    *pads = *system = 0xffff;
    if (!window) return 0;
    MSG msg;
    while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) { world_window_close(); return 0; }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (!window) return 0;
    uint16_t held = keys[VK_RIGHT] | keys[VK_LEFT] << 1 | keys[VK_DOWN] << 2 |
                    keys[VK_UP] << 3 | keys['X'] << 6 | keys['Z'] << 7;
    held |= (uint16_t)((keys['D'] | keys['A'] << 1 | keys['S'] << 2 |
                       keys['W'] << 3 | keys['H'] << 6 | keys['G'] << 7) << 8);
    uint16_t buttons = keys['1'] | keys['2'] << 1 | keys['5'] << 2 | keys['6'] << 3;
    if (GetForegroundWindow() == window)
        for (unsigned player = 0; player < 2; ++player) poll_controller(player, &held, &buttons);
    else
        clear_pad_input();
    *pads = (uint16_t)~held;
    *system = (uint16_t)~buttons;
    return 1;
}

/* The whole-number scale the picture is shown at (1 when unknown). */
int world_window_scale(void)
{
    if (!window) return 1;
    RECT rect;
    GetClientRect(window, &rect);
    int scale = smaller(rect.right / (int)source_w, rect.bottom / HEIGHT);
    return scale < 1 ? 1 : scale;
}

typedef DWORD (WINAPI *ControllerRumble)(DWORD, XINPUT_VIBRATION *);

/* Shake both pads for a moment; strength 0..65535. */
void world_window_rumble(unsigned strength, unsigned milliseconds)
{
    if (!controller_library || (strength && !world_window_focused())) return;
    ControllerRumble set = (ControllerRumble)(void *)GetProcAddress(controller_library, "XInputSetState");
    if (!set) return;
    XINPUT_VIBRATION v;
    v.wLeftMotorSpeed = (WORD)(strength > 65535 ? 65535 : strength);
    v.wRightMotorSpeed = (WORD)(strength > 65535 ? 65535 : strength) / 2;
    for (DWORD player = 0; player < 2; ++player) set(player, &v);
    /* Zero is a valid deadline when the millisecond counter wraps. */
    rumble_active = strength != 0;
    rumble_until = GetTickCount() + milliseconds;
}

void world_window_present(const uint32_t *pixels, int k, unsigned src_width)
{
    if (!window || !pixels) return;
    if (k < 1 || k > MAX_K) k = 1;
    source_w = src_width;
    if (rumble_active && (LONG)(GetTickCount() - rumble_until) >= 0) world_window_rumble(0, 0);
    if (world_gpu_visible()) {
        if (IsIconic(window)) return;
        world_gpu_present(pixels, k, source_time, source_w);
        return;
    }
    memcpy(frame, pixels, sizeof(uint32_t) * source_w * HEIGHT * (size_t)k * (size_t)k);
    frame_k = k;
    if (!IsIconic(window)) {
        InvalidateRect(window, NULL, FALSE);
        UpdateWindow(window);
        if (view_vsync == 1) {
            /* Timer pacing with v-sync: wait for the compositor's next refresh. */
            load_dwm();
            if (dwm_flush) dwm_flush();
        }
    }
}

void world_window_close(void)
{
    if (rumble_active) world_window_rumble(0, 0);
    clear_pad_input();
    world_gpu_close();
    if (window) DestroyWindow(window);
    if (discovery_thread) {
        SetEvent(discovery_stop);
        WaitForSingleObject(discovery_thread,INFINITE);
        CloseHandle(discovery_thread);
        discovery_thread=NULL;
    }
    if (discovery_stop) { CloseHandle(discovery_stop); discovery_stop=NULL; }
    if (controller_library) FreeLibrary(controller_library);
    controller_state = NULL;
    controller_library = NULL;
    memset(retry_at, 0, sizeof retry_at);
    if (back_bitmap) { SelectObject(back_dc, back_previous); DeleteObject(back_bitmap); back_bitmap = NULL; }
    if (back_dc) { DeleteDC(back_dc); back_dc = NULL; }
    back_width = back_height = 0;
}

/* Menu navigation from either keyboard or any pad, as held levels:
 * up 1, down 2, left 4, right 8, accept 16, back 32, page back 64, page on 128,
 * preview 256 (P or pad Y).
 * The toggle level is F1, Esc, a pad's Start, or L3 and R3 held together. */
unsigned world_window_menu_buttons(unsigned *toggle, int *gamepad)
{
    unsigned held = 0;
    held |= (keys[VK_UP] | keys['W']) ? 1 : 0;
    held |= (keys[VK_DOWN] | keys['S']) ? 2 : 0;
    held |= (keys[VK_LEFT] | keys['A']) ? 4 : 0;
    held |= (keys[VK_RIGHT] | keys['D']) ? 8 : 0;
    held |= (keys[VK_RETURN] | keys[VK_SPACE] | keys['Z']) ? 16 : 0;
    held |= (keys[VK_BACK] | keys['X']) ? 32 : 0;
    held |= (keys['Q'] | keys[VK_PRIOR]) ? 64 : 0;
    held |= (keys['E'] | keys[VK_NEXT] | keys[VK_TAB]) ? 128 : 0;
    held |= keys['P'] ? 256 : 0;
    unsigned toggle_level = keys[VK_F1] ? 1 : 0;
    unsigned escape = keys[VK_ESCAPE] ? 1 : 0;
    for (unsigned player = 0; player < 2; ++player) {
        WORD b = pad_buttons[player];
        held |= ((b & XINPUT_GAMEPAD_DPAD_UP) || pad_ly[player] > 12000) ? 1 : 0;
        held |= ((b & XINPUT_GAMEPAD_DPAD_DOWN) || pad_ly[player] < -12000) ? 2 : 0;
        held |= ((b & XINPUT_GAMEPAD_DPAD_LEFT) || pad_lx[player] < -12000) ? 4 : 0;
        held |= ((b & XINPUT_GAMEPAD_DPAD_RIGHT) || pad_lx[player] > 12000) ? 8 : 0;
        held |= (b & XINPUT_GAMEPAD_A) ? 16 : 0;
        held |= (b & XINPUT_GAMEPAD_B) ? 32 : 0;
        held |= (b & XINPUT_GAMEPAD_LEFT_SHOULDER) ? 64 : 0;
        held |= (b & XINPUT_GAMEPAD_RIGHT_SHOULDER) ? 128 : 0;
        held |= (b & XINPUT_GAMEPAD_Y) ? 256 : 0;
        if ((b & XINPUT_GAMEPAD_START) ||
            ((b & XINPUT_GAMEPAD_LEFT_THUMB) && (b & XINPUT_GAMEPAD_RIGHT_THUMB))) toggle_level = 1;
    }
    if (toggle) *toggle = toggle_level | escape << 1;
    if (gamepad) *gamepad = last_device_pad;
    return held;
}

/* Borderless full screen on the window's monitor, or a window whose client
 * area is scale times the content aperture (320x240 arcade, 426 2/3 x240
 * widescreen, rounded to 1280/3 columns), clamped to the work area. */
void world_window_set_display(int full, unsigned scale, unsigned session_width)
{
    if (!window) return;
    if (offscreen()) {
        /* Test runs: a normal window far off the desktop that never takes focus. */
        SetWindowPos(window, HWND_BOTTOM, -20000, -20000, WIDTH * 3, HEIGHT * 3, SWP_NOACTIVATE);
        return;
    }
    if (full && !fullscreen) GetWindowRect(window, &windowed_rect);
    fullscreen = full;
    if (full) {
        MONITORINFO info;
        info.cbSize = sizeof info;
        GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &info);
        SetWindowLongPtrW(window, GWL_STYLE, WS_POPUP | WS_VISIBLE);
        SetWindowPos(window, HWND_TOP, info.rcMonitor.left, info.rcMonitor.top,
                     info.rcMonitor.right - info.rcMonitor.left, info.rcMonitor.bottom - info.rcMonitor.top,
                     SWP_FRAMECHANGED | SWP_SHOWWINDOW);
        return;
    }
    SetWindowLongPtrW(window, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE);
    MONITORINFO info;
    info.cbSize = sizeof info;
    GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &info);
    RECT work = info.rcWork, frame_rect = {0, 0, 0, 0};
    AdjustWindowRect(&frame_rect, WS_OVERLAPPEDWINDOW, FALSE);
    int dw = frame_rect.right - frame_rect.left, dh = frame_rect.bottom - frame_rect.top;
    int aperture_thirds = session_width == (unsigned)WIDE_WIDTH ? 1280
                        : session_width == (unsigned)MAX_WIDTH ? 3 * MAX_WIDTH : 3 * WIDTH;
    int fit = smaller(3 * (work.right - work.left - dw) / aperture_thirds, (work.bottom - work.top - dh) / HEIGHT);
    if (scale < 1) scale = 1;
    if ((int)scale > fit && fit >= 1) scale = (unsigned)fit;
    int w = (aperture_thirds * (int)scale + 2) / 3 + dw, h = HEIGHT * (int)scale + dh;
    SetWindowPos(window, HWND_NOTOPMOST, (work.left + work.right - w) / 2, (work.top + work.bottom - h) / 2,
                 w, h, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
}
