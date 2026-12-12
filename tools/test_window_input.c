/* Exercise the live Windows input path without opening a window or using pads. */
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0601
#include <windows.h>
#include <xinput.h>
#include <stdio.h>
static HWND foreground;
static DWORD now_ms;
static WORD motors[2];
static DWORD WINAPI vibrate(DWORD player, XINPUT_VIBRATION *v)
{
    motors[player] = v->wLeftMotorSpeed | v->wRightMotorSpeed;
    return ERROR_SUCCESS;
}
#define GetForegroundWindow() foreground
#define IsIconic(hwnd) 0
#define GetTickCount() now_ms
#define GetProcAddress(module, name) ((FARPROC)vibrate)
#define FreeLibrary(module) ((void)0)
#include "../src/world_window.c"

void world_gpu_close(void) {}
int world_gpu_active(void) { return 0; }
int world_gpu_visible(void) { return 1; }
void world_gpu_wait_frame(void) {}
void world_gpu_show(int show) { (void)show; }
int world_gpu_open(void *p, char *e, size_t n) { return 0; }
int world_gpu_set_preset(const char *p, char *e, size_t n) { return 0; }
void world_gpu_set_options(int a, int b, int c) {}
void world_gpu_present(const uint32_t *p, int k, double t, unsigned w) {}

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #expr); ++errors; } } while (0)
int main(void)
{
    int errors = 0;
    unsigned toggle;
    controller_library = (HMODULE)1;
    foreground = window = (HWND)1;
    world_window_rumble(900, 160);
    CHECK(motors[0] && motors[1]);
    pad_buttons[1] = XINPUT_GAMEPAD_START;
    pad_lx[0] = 22000;
    keys['Z'] = 1;
    foreground = NULL;
    window_proc(window, WM_KILLFOCUS, 0, 0);
    CHECK(!world_window_menu_buttons(&toggle, NULL) && !toggle);
    CHECK(!motors[0] && !motors[1]);
    world_window_rumble(500, 160);
    CHECK(!motors[0] && !motors[1]);
    foreground = window;
    now_ms = 0u - 160u;
    world_window_rumble(900, 160);
    now_ms = 0xffffffffu;
    world_window_present(frame, 1, WIDTH);
    CHECK(motors[0] && motors[1]);
    now_ms = 0;
    world_window_present(frame, 1, WIDTH);
    CHECK(!motors[0] && !motors[1]);
    world_window_rumble(900, 160);
    window = NULL;
    world_window_close();
    CHECK(!motors[0] && !motors[1]);
    if (!errors) puts("PASS: focus, background, timer wrap and shutdown");
    return errors;
}
