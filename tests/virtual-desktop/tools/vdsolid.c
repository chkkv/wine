/*
 * Solid-colour window fixture for the virtual desktop compositor tests.
 *
 * Paints the whole client area in one saturated colour and, when a strip
 * height is given, repaints only a small strip at the top at a fixed rate.
 * That makes the window surface damage tiny (the producer's partial upload
 * path) while the window itself stays large, and every window can be given a
 * unique colour so a screenshot can prove which window's pixels actually
 * reached the desktop window.
 *
 * Build (64-bit, matching the test prefix):
 *
 *   x86_64-w64-mingw32-gcc -O2 -o build/vdsolid.exe tools/vdsolid.c -lgdi32 -luser32
 *
 * Usage:
 *
 *   vdsolid.exe [seconds] [repaint-fps] [width] [height] [r] [g] [b] [strip-height] [x] [y]
 *               [resize-amplitude] [resize-interval-ms]
 *
 * Prints one machine-readable result line:
 *
 *   VD_SOLID frames=120 color=40,200,60 width=400 height=300 strip=8
 */

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static LARGE_INTEGER qpc_freq;
static unsigned int frames;
static int client_width = 400;
static int client_height = 300;
static int strip_height;
static int resize_amplitude;
static int resize_step = 1;
static int base_window_width, base_window_height;
static BOOL need_static_paint;
static COLORREF color = RGB(0xc8, 0x1e, 0x28);
static RECT strip;
static char title[64];
static int printed;

static void paint_static(HDC dc)
{
    HBRUSH brush = CreateSolidBrush(color);
    HPEN pen = CreatePen(PS_SOLID, 2, RGB(255, 255, 255));
    HGDIOBJ old_pen, old_brush;
    char text[128];
    RECT client = { 0, 0, client_width, client_height };
    RECT text_rect = { 12, 12, client_width - 8, client_height - 8 };

    FillRect(dc, &client, brush);
    text_rect.top = strip_height + 24;
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(255, 255, 255));
    snprintf(text, sizeof(text), "vdsolid %02x%02x%02x %d",
             GetRValue(color), GetGValue(color), GetBValue(color), (int)frames);
    DrawTextA(dc, text, -1, &text_rect, DT_LEFT | DT_TOP | DT_NOPREFIX);

    old_pen = SelectObject(dc, pen);
    old_brush = SelectObject(dc, GetStockObject(NULL_BRUSH));
    Rectangle(dc, 4, 4, client_width - 4, client_height - 4);
    SelectObject(dc, old_brush);
    SelectObject(dc, old_pen);
    DeleteObject(pen);
    DeleteObject(brush);
}

static void paint_strip(HDC dc)
{
    char text[64];
    HBRUSH brush = CreateSolidBrush(color);
    RECT text_rect = strip;

    FillRect(dc, &text_rect, brush);
    DeleteObject(brush);

    text_rect.left += 4;
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(255, 255, 255));
    snprintf(text, sizeof(text), "vdsolid %06u", frames);
    DrawTextA(dc, text, -1, &text_rect, DT_LEFT | DT_SINGLELINE | DT_NOPREFIX);
}

static LRESULT CALLBACK wndproc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam)
{
    switch (message)
    {
    case WM_PAINT:
    {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        if (frames < 2 || need_static_paint)
        {
            paint_static(dc);
            need_static_paint = FALSE;
        }
        else
            paint_strip(dc);
        frames++;
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_TIMER:
        if (wparam == 2 && resize_amplitude > 0)
        {
            RECT rc;
            int width, height;

            GetWindowRect(hwnd, &rc);
            width = rc.right - rc.left;
            height = rc.bottom - rc.top;
            if (resize_step > 0)
            {
                width += 8;
                height += 6;
            }
            else
            {
                width -= 8;
                height -= 6;
            }
            if (width > base_window_width + resize_amplitude ||
                height > base_window_height + resize_amplitude)
                resize_step = -1;
            else if (width < base_window_width - resize_amplitude ||
                     height < base_window_height - resize_amplitude)
                resize_step = 1;
            SetWindowPos(hwnd, NULL, 0, 0, width, height,
                         SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
            return 0;
        }
        InvalidateRect(hwnd, &strip, FALSE);
        return 0;
    case WM_SIZE:
        if (wparam != SIZE_MINIMIZED)
        {
            RECT client;

            GetClientRect(hwnd, &client);
            client_width = client.right;
            client_height = client.bottom;
            strip.left = 4;
            strip.top = 4;
            strip.right = client_width - 4;
            strip.bottom = strip.top + strip_height;
            need_static_paint = TRUE;
            InvalidateRect(hwnd, NULL, FALSE);
        }
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcA(hwnd, message, wparam, lparam);
}

int main(int argc, char **argv)
{
    WNDCLASSA wc = {0};
    HWND hwnd;
    MSG msg;
    int seconds = 5;
    int fps = 0;
    int r = 0xc8, g = 0x1e, b = 0x28;
    int pos_x = 0, pos_y = 0;
    int resize_interval = 80;
    DWORD start, target;

    if (argc > 1) seconds = atoi(argv[1]);
    if (argc > 2) fps = atoi(argv[2]);
    if (argc > 3) client_width = atoi(argv[3]);
    if (argc > 4) client_height = atoi(argv[4]);
    if (argc > 5) r = atoi(argv[5]);
    if (argc > 6) g = atoi(argv[6]);
    if (argc > 7) b = atoi(argv[7]);
    if (argc > 8) strip_height = atoi(argv[8]);
    if (argc > 9) pos_x = atoi(argv[9]);
    if (argc > 10) pos_y = atoi(argv[10]);
    if (argc > 11) resize_amplitude = atoi(argv[11]);
    if (argc > 12) resize_interval = atoi(argv[12]);
    if (resize_amplitude < 0) resize_amplitude = -resize_amplitude;
    if (resize_interval < 16) resize_interval = 16;
    if (client_width < 40) client_width = 40;
    if (client_height < 40) client_height = 40;
    if (strip_height < 0) strip_height = 0;
    if (strip_height > client_height / 3) strip_height = client_height / 3;
    if (seconds <= 0) seconds = 5;

    color = RGB(r & 0xff, g & 0xff, b & 0xff);
    snprintf(title, sizeof(title), "vdsolid %02x%02x%02x", r & 0xff, g & 0xff, b & 0xff);
    strip.left = 4;
    strip.top = 4;
    strip.right = client_width - 4;
    strip.bottom = strip.top + strip_height;

    QueryPerformanceFrequency(&qpc_freq);

    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.hCursor = LoadCursorA(NULL, (LPCSTR)IDC_ARROW);
    wc.lpszClassName = "VDSolid";
    RegisterClassA(&wc);

    hwnd = CreateWindowExA(0, "VDSolid", title, WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                           pos_x, pos_y, client_width, client_height, NULL, NULL,
                           wc.hInstance, NULL);
    if (!hwnd)
    {
        fprintf(stderr, "vdsolid: CreateWindow failed\n");
        return 1;
    }
    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);

    if (fps > 0 && strip_height > 0)
        SetTimer(hwnd, 1, fps > 1000 ? 1 : 1000 / fps, NULL);
    if (resize_amplitude > 0)
    {
        RECT rc;

        GetWindowRect(hwnd, &rc);
        base_window_width = rc.right - rc.left;
        base_window_height = rc.bottom - rc.top;
        SetTimer(hwnd, 2, resize_interval, NULL);
    }

    start = GetTickCount();
    target = (DWORD)seconds * 1000;
    while (!printed)
    {
        while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE))
        {
            if (msg.message == WM_QUIT)
            {
                printed = 1;
                break;
            }
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
        if (printed) break;
        if (GetTickCount() - start >= target) break;
        MsgWaitForMultipleObjects(0, NULL, FALSE, 20, QS_ALLINPUT);
    }

    printf("VD_SOLID frames=%u color=%d,%d,%d width=%d height=%d strip=%d resize=%d\n",
           frames, r & 0xff, g & 0xff, b & 0xff, client_width, client_height, strip_height,
           resize_amplitude);
    fflush(stdout);
    DestroyWindow(hwnd);
    return 0;
}
