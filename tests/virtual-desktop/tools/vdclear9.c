/*
 * Minimal D3D9 clear/present fixture for the virtual desktop compositor.
 *
 * Creates a normal window, a windowed D3D9 device and presents magenta
 * frames for a few seconds.  Used to check that the D3D9 client surface is
 * composited through the virtual desktop (Metal shared surface) path in both
 * 32-bit and 64-bit processes, independently of the 32-bit cube32.exe smoke
 * fixture.
 *
 * Build:
 *
 *   i686-w64-mingw32-gcc    -O2 -o build/vdclear9-32.exe tools/vdclear9.c -ld3d9 -lgdi32 -luser32
 *   x86_64-w64-mingw32-gcc  -O2 -o build/vdclear9-64.exe tools/vdclear9.c -ld3d9 -lgdi32 -luser32
 *
 * Usage:
 *
 *   vdclear9-64.exe [seconds]
 *
 * Prints "VD_CLEAR9 ok frames=N" before tearing the device down.
 */

#include <windows.h>
#include <d3d9.h>
#include <stdio.h>
#include <stdlib.h>

static HWND window;
static unsigned int frames;

static LRESULT CALLBACK wndproc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam)
{
    switch (message)
    {
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, message, wparam, lparam);
}

static void pump(void)
{
    MSG msg;

    while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE))
    {
        if (msg.message == WM_QUIT) return;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

int main(int argc, char **argv)
{
    WNDCLASSW wc = {0};
    IDirect3D9 *d3d = NULL;
    IDirect3DDevice9 *device = NULL;
    D3DPRESENT_PARAMETERS present = {0};
    double seconds = argc > 1 ? atof(argv[1]) : 5.0;
    DWORD start;
    int ok = 0;

    if (seconds <= 0.0) seconds = 5.0;

    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    wc.hbrBackground = NULL;
    wc.lpszClassName = L"VDClear9Window";
    if (!RegisterClassW(&wc)) return 1;

    window = CreateWindowExW(0, wc.lpszClassName, L"vdclear9",
                             WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                             60, 60, 400, 300, NULL, NULL, wc.hInstance, NULL);
    if (!window) return 1;
    ShowWindow(window, SW_SHOW);
    UpdateWindow(window);

    present.hDeviceWindow = window;
    present.Windowed = TRUE;
    present.SwapEffect = D3DSWAPEFFECT_DISCARD;
    present.BackBufferFormat = D3DFMT_X8R8G8B8;
    present.BackBufferWidth = 400;
    present.BackBufferHeight = 300;
    present.BackBufferCount = 1;
    present.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;

    if (!(d3d = Direct3DCreate9(D3D_SDK_VERSION)))
    {
        fprintf(stderr, "vdclear9: Direct3DCreate9 failed\n");
        goto done;
    }
    if (FAILED(IDirect3D9_CreateDevice(d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window,
                                       D3DCREATE_SOFTWARE_VERTEXPROCESSING,
                                       &present, &device)))
    {
        fprintf(stderr, "vdclear9: CreateDevice failed\n");
        goto done;
    }

    start = GetTickCount();
    while ((GetTickCount() - start) < (DWORD)(seconds * 1000.0))
    {
        IDirect3DDevice9_Clear(device, 0, NULL, D3DCLEAR_TARGET,
                               D3DCOLOR_XRGB(255, 0, 255), 1.0f, 0);
        IDirect3DDevice9_Present(device, NULL, NULL, NULL, NULL);
        frames++;
        pump();
        Sleep(16);
    }
    ok = 1;

done:
    if (device) IDirect3DDevice9_Release(device);
    if (d3d) IDirect3D9_Release(d3d);
    if (window) DestroyWindow(window);

    if (ok)
        printf("VD_CLEAR9 ok frames=%u\n", frames);
    fflush(stdout);
    return ok ? 0 : 1;
}
