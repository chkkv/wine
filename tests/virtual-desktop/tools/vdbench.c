/*
 * Virtual desktop rendering benchmark.
 *
 * Creates a normal Win32 window and repaints it at a fixed target rate for a
 * number of seconds.  When the window is routed into a Wine virtual desktop,
 * every repaint exercises the winemac layer producer path (the window surface
 * flush), so the achieved frame rate and the CPU time of the application and
 * desktop processes measure the compositor overhead.
 *
 * Build (32-bit, matching fixtures/cube32.exe):
 *
 *   i686-w64-mingw32-gcc -O2 -o build/vdbench.exe tools/vdbench.c -lgdi32 -luser32
 *
 * Usage:
 *
 *   vdbench.exe [seconds] [target-fps] [width] [height]
 *
 * Prints a single machine-readable result line:
 *
 *   VD_BENCH frames=600 seconds=10.000 fps=60.00 target=60
 */

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static LARGE_INTEGER qpc_freq;
static unsigned int frames;
static int client_width = 800;
static int client_height = 600;

static LONGLONG now_ticks(void)
{
    LARGE_INTEGER value;
    QueryPerformanceCounter(&value);
    return value.QuadPart;
}

static void paint(HDC dc, const RECT *rect)
{
    static const COLORREF palette[] =
    {
        RGB(0x1e, 0x40, 0x70), RGB(0x20, 0x60, 0x90), RGB(0x1a, 0x50, 0x80),
        RGB(0x30, 0x50, 0x70), RGB(0x10, 0x70, 0x90), RGB(0x40, 0x40, 0x80),
    };
    HBRUSH brush;
    RECT bar;
    unsigned int i;
    unsigned int phase = frames % 240;
    int x = (int)((phase * (unsigned int)(client_width + 160)) / 240) - 160;

    brush = CreateSolidBrush(palette[(frames / 7) % (sizeof(palette) / sizeof(palette[0]))]);
    FillRect(dc, rect, brush);
    DeleteObject(brush);

    for (i = 0; i < 8; i++)
    {
        bar.left = x + (int)i * 60;
        bar.top = 40 + (int)i * 60;
        bar.right = bar.left + 120;
        bar.bottom = bar.top + 90;
        brush = CreateSolidBrush(palette[(frames / 3 + i) % (sizeof(palette) / sizeof(palette[0]))]);
        FillRect(dc, &bar, brush);
        DeleteObject(brush);
    }

    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(255, 255, 255));
    TextOutA(dc, 12, 10, "vdbench", 7);
}

static LRESULT CALLBACK wndproc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam)
{
    switch (message)
    {
    case WM_PAINT:
    {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        RECT rect;

        GetClientRect(hwnd, &rect);
        paint(dc, &rect);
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
    double seconds = 10.0;
    double target_fps = 60.0;
    LONGLONG start, end, interval;
    double elapsed;
    int i;
    const char *mode = argc > 5 ? argv[5] : NULL;

    if (argc > 1) seconds = atof(argv[1]);
    if (argc > 2) target_fps = atof(argv[2]);
    if (argc > 3) client_width = atoi(argv[3]);
    if (argc > 4) client_height = atoi(argv[4]);
    if (seconds <= 0.0) seconds = 10.0;
    if (target_fps < 0.0) target_fps = 0.0;
    if (client_width < 64) client_width = 64;
    if (client_height < 64) client_height = 64;

    QueryPerformanceFrequency(&qpc_freq);
    interval = target_fps > 0.0 ? (LONGLONG)((double)qpc_freq.QuadPart / target_fps) : 0;

    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    wc.hbrBackground = NULL;
    wc.lpszClassName = L"VDBenchWindow";
    if (!RegisterClassW(&wc)) return 1;

    hwnd = CreateWindowExW(0, wc.lpszClassName, L"vdbench",
                           WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                           20, 20, client_width, client_height,
                           NULL, NULL, wc.hInstance, NULL);
    if (!hwnd) return 1;

    if (mode && !strcmp(mode, "shape"))
    {
        HRGN region = CreateEllipticRgn(40, 40, client_width - 40, client_height - 40);
        if (region) SetWindowRgn(hwnd, region, TRUE);
    }
    else if (mode && !strcmp(mode, "alpha"))
    {
        LONG_PTR ex_style = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
        SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex_style | WS_EX_LAYERED);
        SetLayeredWindowAttributes(hwnd, 0, 150, LWA_ALPHA);
    }

    ShowWindow(hwnd, SW_SHOW);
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

        InvalidateRect(hwnd, NULL, FALSE);
        UpdateWindow(hwnd);

        end = now_ticks();
        elapsed = (double)(end - start) / (double)qpc_freq.QuadPart;
        if (elapsed >= seconds) break;

        if (interval > 0)
        {
            LONGLONG next = start + (LONGLONG)((double)frames * (double)interval / 1.0);
            LONGLONG wait = next - now_ticks();

            if (wait > 0)
            {
                DWORD milliseconds = (DWORD)((wait * 1000) / qpc_freq.QuadPart);

                /* Sleep for the bulk of the interval.  Do not spin: busy
                 * waiting would be counted as rendering CPU time. */
                if (milliseconds) Sleep(milliseconds);
                if (now_ticks() < next) Sleep(0);
            }
        }
        else
        {
            /* Unthrottled: still yield so Wine can deliver input/events. */
            Sleep(0);
        }
    }

done:
    end = now_ticks();
    elapsed = (double)(end - start) / (double)qpc_freq.QuadPart;
    if (elapsed <= 0.0) elapsed = 0.000001;
    {
        FILETIME creation, exit_time, kernel_time, user_time;
        ULARGE_INTEGER kernel, user;
        double cpu = 0.0;

        if (GetProcessTimes(GetCurrentProcess(), &creation, &exit_time, &kernel_time, &user_time))
        {
            kernel.LowPart = kernel_time.dwLowDateTime;
            kernel.HighPart = kernel_time.dwHighDateTime;
            user.LowPart = user_time.dwLowDateTime;
            user.HighPart = user_time.dwHighDateTime;
            cpu = (double)(kernel.QuadPart + user.QuadPart) / 1e7;
        }
        printf("VD_BENCH frames=%u seconds=%.3f fps=%.2f target=%.0f width=%d height=%d cpu=%.3f\n",
               frames, elapsed, (double)frames / elapsed, target_fps, client_width, client_height, cpu);
    }
    fflush(stdout);
    DestroyWindow(hwnd);
    (void)i;
    return 0;
}
