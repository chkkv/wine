/*
 * Small-area GDI repaint fixture for the virtual desktop dirty upload.
 *
 * The window paints a static background once and then only repaints a small
 * strip (a line of text which changes every frame).  Every repaint is a
 * window surface flush, so the producer's damage rectangle is just the strip
 * while the window surface itself is much larger.  The VD_LAYER_DEBUG pacing
 * line reports the resulting upload rate:
 *
 *   vd_layer_producer: pace: ... uploads/s (partial/full), ... MB/s, dirty N%
 *
 * Compare it with and without VD_DIRTY_UPLOAD=0: with partial uploads the
 * reported MB/s should be roughly the damage area of the window surface.
 *
 * Build (32-bit, like fixtures/cube32.exe):
 *
 *   i686-w64-mingw32-gcc -O2 -o build/vdtext.exe tools/vdtext.c -lgdi32 -luser32
 *
 * Usage:
 *
 *   vdtext.exe [seconds] [target-fps] [client-width] [client-height] [strip-height]
 *
 * Prints a single machine-readable result line:
 *
 *   VD_TEXT frames=300 seconds=5.000 fps=60.00 target=60 width=400 height=300
 */

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static LARGE_INTEGER qpc_freq;
static unsigned int frames;
static int client_width = 400;
static int client_height = 300;
static int strip_height = 28;
static RECT strip;

static LONGLONG now_ticks(void)
{
    LARGE_INTEGER value;
    QueryPerformanceCounter(&value);
    return value.QuadPart;
}

static void paint_static(HDC dc, const RECT *rect)
{
    HBRUSH brush = CreateSolidBrush(RGB(0xf0, 0xf0, 0xe8));
    HPEN pen = CreatePen(PS_SOLID, 1, RGB(0x40, 0x40, 0x40));
    HGDIOBJ old_pen, old_brush;
    int y;

    FillRect(dc, rect, brush);
    old_pen = SelectObject(dc, pen);
    for (y = strip.bottom + 16; y < client_height - 8; y += 12)
    {
        MoveToEx(dc, 8, y, NULL);
        LineTo(dc, client_width - 8, y);
    }
    SelectObject(dc, old_pen);
    old_brush = SelectObject(dc, GetStockObject(NULL_BRUSH));
    Rectangle(dc, 4, 4, client_width - 4, client_height - 4);
    SelectObject(dc, old_brush);

    DeleteObject(pen);
    DeleteObject(brush);
}

static void paint_strip(HDC dc)
{
    char text[64];
    HBRUSH brush = CreateSolidBrush(RGB(0x20, 0x20, 0x20));
    RECT text_rect = strip;

    FillRect(dc, &strip, brush);
    DeleteObject(brush);

    text_rect.left += 4;
    text_rect.top += 4;
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(0x30, 0xff, 0x60));
    snprintf(text, sizeof(text), "vdtext %05u  dirty upload", frames);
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

        if (getenv("VD_TEXT_DEBUG"))
            fprintf(stderr, "vdtext: paint frames=%u rc=%ld,%ld-%ld,%ld\n", frames,
                    (long)ps.rcPaint.left, (long)ps.rcPaint.top,
                    (long)ps.rcPaint.right, (long)ps.rcPaint.bottom);
        if (IsRectEmpty(&ps.rcPaint))
        {
            EndPaint(hwnd, &ps);
            return 0;
        }

        /* The first paint covers the whole client area; every later one only
         * invalidates the strip. */
        if (ps.rcPaint.left <= 4 && ps.rcPaint.top <= 4 &&
            ps.rcPaint.right >= client_width - 4 && ps.rcPaint.bottom >= client_height - 4)
            paint_static(dc, &ps.rcPaint);
        paint_strip(dc);

        frames++;
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, message, wparam, lparam);
}

int main(int argc, char **argv)
{
    WNDCLASSW wc = {0};
    HWND hwnd;
    MSG msg;
    double seconds = 5.0;
    double target_fps = 60.0;
    LONGLONG start, interval;
    double elapsed;

    if (argc > 1) seconds = atof(argv[1]);
    if (argc > 2) target_fps = atof(argv[2]);
    if (argc > 3) client_width = atoi(argv[3]);
    if (argc > 4) client_height = atoi(argv[4]);
    if (argc > 5) strip_height = atoi(argv[5]);
    if (seconds <= 0.0) seconds = 5.0;
    if (target_fps < 0.0) target_fps = 0.0;
    if (client_width < 160) client_width = 160;
    if (client_height < 120) client_height = 120;
    if (strip_height < 8) strip_height = 8;

    strip.left = 10;
    strip.top = 10;
    strip.right = strip.left + 152;
    strip.bottom = strip.top + strip_height;
    if (strip.right > client_width - 8) strip.right = client_width - 8;
    if (strip.bottom > client_height - 8) strip.bottom = client_height - 8;

    QueryPerformanceFrequency(&qpc_freq);
    interval = target_fps > 0.0 ? (LONGLONG)((double)qpc_freq.QuadPart / target_fps) : 0;

    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    wc.hbrBackground = NULL;
    wc.lpszClassName = L"VDTextWindow";
    if (!RegisterClassW(&wc)) return 1;

    hwnd = CreateWindowExW(0, wc.lpszClassName, L"vdtext",
                           WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                           40, 40, client_width, client_height,
                           NULL, NULL, wc.hInstance, NULL);
    if (!hwnd) return 1;

    ShowWindow(hwnd, SW_SHOW);
    {
        /* The requested window size includes the frame; the paint code and
         * the static pattern work in client coordinates. */
        RECT client;

        GetClientRect(hwnd, &client);
        client_width = (int)(client.right - client.left);
        client_height = (int)(client.bottom - client.top);
        if (strip.right > client_width - 8) strip.right = client_width - 8;
        if (strip.bottom > client_height - 8) strip.bottom = client_height - 8;
    }
    /* Force a whole-client first paint: the window may not have been
     * paintable at creation time, and the static pattern must be in the
     * surface before the small strip is invalidated for the first time. */
    InvalidateRect(hwnd, NULL, TRUE);
    UpdateWindow(hwnd);

    start = now_ticks();
    for (;;)
    {
        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE))
        {
            if (msg.message == WM_QUIT) goto done;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        /* The window surface of a virtual desktop child can be created after
         * the first paint, which would discard a one-shot background.  Paint
         * the whole client for the first few frames, then only the strip. */
        if (frames < 3) InvalidateRect(hwnd, NULL, FALSE);
        else InvalidateRect(hwnd, &strip, FALSE);
        UpdateWindow(hwnd);

        if ((double)(now_ticks() - start) / (double)qpc_freq.QuadPart >= seconds) break;

        if (interval > 0)
        {
            LONGLONG next = start + (LONGLONG)((double)frames * (double)interval);
            LONGLONG wait = next - now_ticks();

            if (wait > 0)
            {
                DWORD milliseconds = (DWORD)((wait * 1000) / qpc_freq.QuadPart);

                if (milliseconds) Sleep(milliseconds);
                if (now_ticks() < next) Sleep(0);
            }
        }
        else
            Sleep(0);
    }

done:
    elapsed = (double)(now_ticks() - start) / (double)qpc_freq.QuadPart;
    if (elapsed <= 0.0) elapsed = 0.000001;
    printf("VD_TEXT frames=%u seconds=%.3f fps=%.2f target=%.0f width=%d height=%d strip=%dx%d\n",
           frames, elapsed, (double)frames / elapsed, target_fps,
           client_width, client_height, (int)(strip.right - strip.left),
           (int)(strip.bottom - strip.top));
    fflush(stdout);
    DestroyWindow(hwnd);
    return 0;
}
