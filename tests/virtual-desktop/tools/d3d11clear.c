/*
 * D3D11 clear/present fixture for the virtual desktop compositor.
 *
 * Creates a normal Win32 window (which becomes a virtual desktop child when
 * the prefix routes new processes to a Wine virtual desktop), a D3D11 device
 * and a DXGI swap chain, then clears the back buffer and presents it.
 *
 * The fixture is used by `case_d3d11_clear` in ../run.sh to verify that a
 * D3D11 client surface (DXMT/D3DMetal) is composited inside the virtual
 * desktop window:
 *
 *   - `--frames N`       number of presented frames (default 600)
 *   - `--width/--height` swap chain size (default 800x500)
 *   - `--red/green/blue/magenta`  use a constant clear color
 *   - `--resize WxH`     resize the window and the swap chain in the middle
 *                        of the run, exercising resize + drawable size
 *   - `--resize-at N`    frame at which the resize happens (default half)
 *   - `--shrink WxH`     shrink the window client at --shrink-at without
 *                        resizing the swap chain (stale drawable size)
 *   - `--shrink-at N`    frame at which the window is shrunk (default half)
 *   - `--borderless`     create the window without a frame (WS_POPUP) at the
 *                        swap chain size, the state a fullscreen game has
 *   - `--frame WxH`      at --frame-at switch the borderless window to a
 *                        normal WS_OVERLAPPEDWINDOW with this client size and
 *                        resize the swap chain with it (fullscreen -> windowed)
 *   - `--frame-at N`     frame at which the frame appears (default half)
 *   - `--pattern`        present a four-quadrant + border pattern instead of
 *                        a solid animated colour
 *
 * Output is line oriented and parsed by run.sh:
 *
 *   D3D11CLEAR: device created hr=0x0 feature_level=0xb100
 *   D3D11CLEAR: backbuffer 800x500 format=87
 *   D3D11CLEAR: presenting
 *   D3D11CLEAR: resized 640x400
 *   D3D11CLEAR: DONE frames=... presented=... fps=...
 *
 * Build with ../build-d3d11clear.sh.
 */
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <d3d11.h>

static HMODULE d3d11_module;
static HMODULE dxgi_module;

static void *get_proc(const char *name)
{
    void *proc;

    if (d3d11_module && (proc = (void *)GetProcAddress(d3d11_module, name))) return proc;
    if (dxgi_module && (proc = (void *)GetProcAddress(dxgi_module, name))) return proc;
    return NULL;
}

typedef HRESULT (WINAPI *create_device_and_swapchain_fn)(IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE, UINT,
        const D3D_FEATURE_LEVEL *, UINT, UINT, const DXGI_SWAP_CHAIN_DESC *, IDXGISwapChain **,
        ID3D11Device **, D3D_FEATURE_LEVEL *, ID3D11DeviceContext **);

static LRESULT CALLBACK wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg)
    {
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void pump_messages(void)
{
    MSG msg;
    while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE))
    {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

static BOOL create_rtv(ID3D11Device *device, IDXGISwapChain *swapchain, ID3D11RenderTargetView **rtv,
                       ID3D11Texture2D **backbuffer)
{
    HRESULT hr;

    *rtv = NULL;
    *backbuffer = NULL;
    hr = IDXGISwapChain_GetBuffer(swapchain, 0, &IID_ID3D11Texture2D, (void **)backbuffer);
    if (FAILED(hr))
    {
        printf("D3D11CLEAR: FAIL GetBuffer hr=%#lx\n", hr);
        return FALSE;
    }
    hr = ID3D11Device_CreateRenderTargetView(device, (ID3D11Resource *)*backbuffer, NULL, rtv);
    if (FAILED(hr))
    {
        printf("D3D11CLEAR: FAIL CreateRTV hr=%#lx\n", hr);
        ID3D11Texture2D_Release(*backbuffer);
        *backbuffer = NULL;
        return FALSE;
    }
    return TRUE;
}

static void print_backbuffer_size(ID3D11Texture2D *backbuffer)
{
    D3D11_TEXTURE2D_DESC desc;

    ID3D11Texture2D_GetDesc(backbuffer, &desc);
    printf("D3D11CLEAR: backbuffer %ux%u format=%u\n", desc.Width, desc.Height, desc.Format);
}

int wmain(int argc, WCHAR **argv)
{
    ID3D11Device *device = NULL;
    ID3D11DeviceContext *context = NULL;
    IDXGISwapChain *swapchain = NULL;
    ID3D11RenderTargetView *rtv = NULL;
    ID3D11Texture2D *backbuffer = NULL;
    D3D_FEATURE_LEVEL feature_level = 0;
    D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
                                   D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0 };
    create_device_and_swapchain_fn create_device_and_swapchain;
    WNDCLASSW wc = {0};
    DXGI_SWAP_CHAIN_DESC desc = {0};
    HWND hwnd;
    RECT rect = {0, 0, 800, 500};
    UINT frames = 600, width = 800, height = 500, i;
    UINT resize_width = 0, resize_height = 0, resize_at = 0;
    UINT shrink_width = 0, shrink_height = 0, shrink_at = 0;
    UINT frame_width = 0, frame_height = 0, frame_at = 0;
    BOOL borderless = FALSE;
    ID3D11Texture2D *pattern = NULL;
    BOOL pattern_mode = FALSE;
    UINT minimize_at = 0, restore_at = 0, move_at = 0;
    int move_x = 0, move_y = 0;
    BOOL have_move = FALSE;
    BOOL have_color = FALSE, presenting = FALSE, child_mode = FALSE;
    float r = 0.0f, g = 0.0f, b = 0.0f;
    LARGE_INTEGER freq, start, now;
    HRESULT hr;

    for (i = 1; i < (UINT)argc; i++)
    {
        if (!wcscmp(argv[i], L"--frames") && i + 1 < (UINT)argc) frames = wcstoul(argv[++i], NULL, 10);
        else if (!wcscmp(argv[i], L"--width") && i + 1 < (UINT)argc) width = wcstoul(argv[++i], NULL, 10);
        else if (!wcscmp(argv[i], L"--height") && i + 1 < (UINT)argc) height = wcstoul(argv[++i], NULL, 10);
        else if (!wcscmp(argv[i], L"--resize") && i + 1 < (UINT)argc)
        {
            WCHAR *end;

            resize_width = wcstoul(argv[++i], &end, 10);
            if (*end == L'x' || *end == L'X') resize_height = wcstoul(end + 1, NULL, 10);
            else if (i + 1 < (UINT)argc) resize_height = wcstoul(argv[++i], NULL, 10);
        }
        else if (!wcscmp(argv[i], L"--resize-at") && i + 1 < (UINT)argc) resize_at = wcstoul(argv[++i], NULL, 10);
        else if (!wcscmp(argv[i], L"--minimize-at") && i + 1 < (UINT)argc) minimize_at = wcstoul(argv[++i], NULL, 10);
        else if (!wcscmp(argv[i], L"--restore-at") && i + 1 < (UINT)argc) restore_at = wcstoul(argv[++i], NULL, 10);
        else if (!wcscmp(argv[i], L"--move") && i + 2 < (UINT)argc)
        {
            move_x = wcstol(argv[++i], NULL, 10);
            move_y = wcstol(argv[++i], NULL, 10);
            have_move = TRUE;
        }
        else if (!wcscmp(argv[i], L"--move-at") && i + 1 < (UINT)argc) move_at = wcstoul(argv[++i], NULL, 10);
        else if (!wcscmp(argv[i], L"--shrink") && i + 1 < (UINT)argc)
        {
            WCHAR *end;

            shrink_width = wcstoul(argv[++i], &end, 10);
            if (*end == L'x' || *end == L'X') shrink_height = wcstoul(end + 1, NULL, 10);
            else if (i + 1 < (UINT)argc) shrink_height = wcstoul(argv[++i], NULL, 10);
        }
        else if (!wcscmp(argv[i], L"--shrink-at") && i + 1 < (UINT)argc) shrink_at = wcstoul(argv[++i], NULL, 10);
        else if (!wcscmp(argv[i], L"--borderless")) borderless = TRUE;
        else if (!wcscmp(argv[i], L"--frame") && i + 1 < (UINT)argc)
        {
            WCHAR *end;

            frame_width = wcstoul(argv[++i], &end, 10);
            if (*end == L'x' || *end == L'X') frame_height = wcstoul(end + 1, NULL, 10);
            else if (i + 1 < (UINT)argc) frame_height = wcstoul(argv[++i], NULL, 10);
        }
        else if (!wcscmp(argv[i], L"--frame-at") && i + 1 < (UINT)argc) frame_at = wcstoul(argv[++i], NULL, 10);
        else if (!wcscmp(argv[i], L"--pattern")) pattern_mode = TRUE;
        else if (!wcscmp(argv[i], L"--red")) { r = 1.0f; g = b = 0.0f; have_color = TRUE; }
        else if (!wcscmp(argv[i], L"--green")) { g = 1.0f; r = b = 0.0f; have_color = TRUE; }
        else if (!wcscmp(argv[i], L"--blue")) { b = 1.0f; r = g = 0.0f; have_color = TRUE; }
        else if (!wcscmp(argv[i], L"--magenta")) { r = b = 1.0f; g = 0.0f; have_color = TRUE; }
        else if (!wcscmp(argv[i], L"--child")) child_mode = TRUE;
    }

    if (resize_width && !resize_at) resize_at = frames / 2;
    if (shrink_width && !shrink_at) shrink_at = frames / 2;
    if (frame_width && !frame_at) frame_at = frames / 2;
    if (have_move && !move_at) move_at = frames / 2;
    /* In child mode the toplevel is only the host for the child swap chain,
     * so give it enough room around the child. */
    rect.right = child_mode ? width + 200 : width;
    rect.bottom = child_mode ? height + 160 : height;

    d3d11_module = LoadLibraryW(L"d3d11.dll");
    dxgi_module = LoadLibraryW(L"dxgi.dll");
    printf("D3D11CLEAR: d3d11=%p dxgi=%p\n", d3d11_module, dxgi_module);
    if (!d3d11_module || !dxgi_module) { printf("D3D11CLEAR: FAIL load dlls\n"); return 1; }

    create_device_and_swapchain = (create_device_and_swapchain_fn)get_proc("D3D11CreateDeviceAndSwapChain");
    if (!create_device_and_swapchain)
    {
        printf("D3D11CLEAR: FAIL no D3D11CreateDeviceAndSwapChain\n");
        return 1;
    }

    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = L"D3D11ClearFixture";
    wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    /* A recognizable background colour makes a stale base surface (the
     * fullscreen window surface drawn behind a windowed client) visible in a
     * screenshot instead of looking like an empty frame. */
    wc.hbrBackground = CreateSolidBrush(RGB(40, 80, 200));
    RegisterClassW(&wc);

    if (!borderless) AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);
    hwnd = CreateWindowW(wc.lpszClassName, L"D3D11 Clear Fixture",
                         borderless ? WS_POPUP : WS_OVERLAPPEDWINDOW,
                         borderless ? 0 : 40, borderless ? 0 : 40,
                         rect.right - rect.left, rect.bottom - rect.top,
                         NULL, NULL, wc.hInstance, NULL);
    if (!hwnd) { printf("D3D11CLEAR: FAIL CreateWindow err=%lu\n", GetLastError()); return 1; }
    printf("D3D11CLEAR: window %s %ux%u\n", borderless ? "borderless" : "framed",
           (unsigned)(rect.right - rect.left), (unsigned)(rect.bottom - rect.top));
    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);

    desc.OutputWindow = hwnd;
    if (child_mode)
    {
        /* Exercise the child-HWND swap chain mapping: the client surface
         * must be placed at the child's position inside the toplevel. */
        desc.OutputWindow = CreateWindowExW(0, wc.lpszClassName, L"", WS_CHILD | WS_VISIBLE,
                                           60, 60, width, height, hwnd, NULL, wc.hInstance, NULL);
        if (!desc.OutputWindow)
        {
            printf("D3D11CLEAR: FAIL CreateChildWindow err=%lu\n", GetLastError());
            return 1;
        }
        printf("D3D11CLEAR: child hwnd=%p size=%ux%u\n", desc.OutputWindow, width, height);
    }
    else
        printf("D3D11CLEAR: hwnd=%p size=%ux%u\n", hwnd, width, height);
    fflush(stdout);

    desc.BufferCount = 2;
    desc.BufferDesc.Width = width;
    desc.BufferDesc.Height = height;
    desc.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.BufferDesc.RefreshRate.Numerator = 60;
    desc.BufferDesc.RefreshRate.Denominator = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.SampleDesc.Count = 1;
    desc.Windowed = TRUE;
    desc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    hr = create_device_and_swapchain(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, levels,
                                     ARRAYSIZE(levels), D3D11_SDK_VERSION, &desc, &swapchain,
                                     &device, &feature_level, &context);
    printf("D3D11CLEAR: device created hr=%#lx feature_level=%#x swapchain=%p\n",
           hr, feature_level, swapchain);
    if (FAILED(hr) || !swapchain || !device)
    {
        printf("D3D11CLEAR: FAIL device/swapchain\n");
        return 1;
    }
    fflush(stdout);

    if (!create_rtv(device, swapchain, &rtv, &backbuffer)) return 1;
    print_backbuffer_size(backbuffer);
    fflush(stdout);

    if (pattern_mode)
    {
        D3D11_TEXTURE2D_DESC pdesc = {0};
        D3D11_SUBRESOURCE_DATA init = {0};
        unsigned int *pixels;
        UINT x, y;

        pdesc.Width = width;
        pdesc.Height = height;
        pdesc.MipLevels = 1;
        pdesc.ArraySize = 1;
        pdesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        pdesc.SampleDesc.Count = 1;
        pdesc.Usage = D3D11_USAGE_DEFAULT;
        pdesc.BindFlags = 0;
        pixels = malloc((size_t)width * height * 4);
        if (!pixels) { printf("D3D11CLEAR: FAIL pattern malloc\n"); return 1; }
        for (y = 0; y < height; y++)
        {
            for (x = 0; x < width; x++)
            {
                unsigned int c;

                if (x < 20 || y < 20 || x >= width - 20 || y >= height - 20)
                    c = 0xffffffff;                  /* white border */
                else if (x < width / 2 && y < height / 2)
                    c = 0xffff0000;                  /* red top-left */
                else if (x >= width / 2 && y < height / 2)
                    c = 0xff00ff00;                  /* green top-right */
                else if (x < width / 2)
                    c = 0xff0000ff;                  /* blue bottom-left */
                else
                    c = 0xff00ffff;                  /* yellow bottom-right */
                if (abs((int)x - (int)width / 2) < 3 || abs((int)y - (int)height / 2) < 3)
                    c = 0xff000000;                  /* black cross */
                pixels[(size_t)y * width + x] = c;
            }
        }
        init.pSysMem = pixels;
        init.SysMemPitch = width * 4;
        hr = ID3D11Device_CreateTexture2D(device, &pdesc, &init, &pattern);
        free(pixels);
        printf("D3D11CLEAR: pattern %ux%u hr=%#lx\n", width, height, hr);
        if (FAILED(hr)) { printf("D3D11CLEAR: FAIL pattern texture\n"); return 1; }
        fflush(stdout);
    }

    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&start);

    for (i = 0; i < frames; i++)
    {
        float t = (float)i / 60.0f;
        float cr, cg, cb;
        FLOAT color[4];

        if (have_move && i == move_at)
        {
            printf("D3D11CLEAR: moving window to %d,%d\n", move_x, move_y);
            SetWindowPos(hwnd, NULL, move_x, move_y, 0, 0,
                         SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            printf("D3D11CLEAR: moved\n");
            fflush(stdout);
        }

        if (minimize_at && i == minimize_at)
        {
            printf("D3D11CLEAR: minimizing\n");
            ShowWindow(hwnd, SW_MINIMIZE);
            printf("D3D11CLEAR: minimized\n");
            fflush(stdout);
        }

        if (restore_at && i == restore_at)
        {
            printf("D3D11CLEAR: restoring\n");
            ShowWindow(hwnd, SW_RESTORE);
            printf("D3D11CLEAR: restored\n");
            fflush(stdout);
        }

        if (shrink_width && i == shrink_at)
        {
            RECT shrink_rect = { 0, 0, shrink_width, shrink_height };

            /* --shrink specifies the client area.  Deliberately do NOT call
             * ResizeBuffers: the swap chain keeps its old (larger) size while
             * the window client shrinks, which is the stale-drawable state a
             * fullscreen -> windowed switch can leave behind. */
            AdjustWindowRect(&shrink_rect, WS_OVERLAPPEDWINDOW, FALSE);
            printf("D3D11CLEAR: shrinking client to %ux%u (swapchain kept %ux%u)\n",
                   shrink_width, shrink_height, width, height);
            SetWindowPos(hwnd, NULL, 0, 0, shrink_rect.right - shrink_rect.left,
                         shrink_rect.bottom - shrink_rect.top,
                         SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
            printf("D3D11CLEAR: shrank\n");
            fflush(stdout);
        }

        if (frame_width && i == frame_at)
        {
            ID3D11RenderTargetView_Release(rtv);
            ID3D11Texture2D_Release(backbuffer);
            rtv = NULL;
            backbuffer = NULL;
            RECT frame_rect = { 0, 0, frame_width, frame_height };
            LONG new_style;

            /* The windowed switch a fullscreen game makes: add the non-client
             * frame, resize the window and the swap chain together.  The
             * non-client area has to be repainted by the window owner (the
             * compositor cannot infer a title bar from the old fullscreen
             * window surface). */
            new_style = (GetWindowLongW(hwnd, GWL_STYLE) & ~WS_POPUP) | WS_OVERLAPPEDWINDOW;
            printf("D3D11CLEAR: adding frame, client %ux%u (swapchain %ux%u)\n",
                   frame_width, frame_height, width, height);
            SetWindowLongW(hwnd, GWL_STYLE, new_style);
            AdjustWindowRect(&frame_rect, WS_OVERLAPPEDWINDOW, FALSE);
            SetWindowPos(hwnd, NULL, 40, 40, frame_rect.right - frame_rect.left,
                         frame_rect.bottom - frame_rect.top,
                         SWP_FRAMECHANGED | SWP_NOZORDER | SWP_NOACTIVATE);
            printf("D3D11CLEAR: frame window %ux%u\n",
                   (unsigned)(frame_rect.right - frame_rect.left),
                   (unsigned)(frame_rect.bottom - frame_rect.top));
            hr = IDXGISwapChain_ResizeBuffers(swapchain, 0, frame_width, frame_height,
                                              DXGI_FORMAT_UNKNOWN, 0);
            printf("D3D11CLEAR: ResizeBuffers hr=%#lx\n", hr);
            if (FAILED(hr)) { printf("D3D11CLEAR: FAIL ResizeBuffers\n"); break; }
            if (!create_rtv(device, swapchain, &rtv, &backbuffer)) break;
            print_backbuffer_size(backbuffer);
            width = frame_width;
            height = frame_height;
            printf("D3D11CLEAR: framed %ux%u\n", frame_width, frame_height);
            fflush(stdout);
        }

        if (resize_width && i == resize_at)
        {
            ID3D11RenderTargetView_Release(rtv);
            ID3D11Texture2D_Release(backbuffer);
            rtv = NULL;
            backbuffer = NULL;
            RECT resize_rect = { 0, 0, resize_width, resize_height };

            /* --resize specifies the client area, like --width/--height. */
            AdjustWindowRect(&resize_rect, WS_OVERLAPPEDWINDOW, FALSE);
            printf("D3D11CLEAR: resizing client to %ux%u\n", resize_width, resize_height);
            SetWindowPos(hwnd, NULL, 0, 0, resize_rect.right - resize_rect.left,
                         resize_rect.bottom - resize_rect.top,
                         SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
            hr = IDXGISwapChain_ResizeBuffers(swapchain, 0, resize_width, resize_height,
                                              DXGI_FORMAT_UNKNOWN, 0);
            printf("D3D11CLEAR: ResizeBuffers hr=%#lx\n", hr);
            if (FAILED(hr)) { printf("D3D11CLEAR: FAIL ResizeBuffers\n"); break; }
            if (!create_rtv(device, swapchain, &rtv, &backbuffer)) break;
            print_backbuffer_size(backbuffer);
            printf("D3D11CLEAR: resized %ux%u\n", resize_width, resize_height);
            fflush(stdout);
        }

        /* Animated color unless a constant one was requested; a constant
         * color lets the screenshot check look for exact pixels. */
        cr = 0.5f + 0.5f * (float)sin(t * 1.0);
        cg = 0.5f + 0.5f * (float)sin(t * 1.3 + 2.0);
        cb = 0.5f + 0.5f * (float)sin(t * 1.7 + 4.0);
        if (have_color) { cr = r; cg = g; cb = b; }
        color[0] = cr; color[1] = cg; color[2] = cb; color[3] = 1.0f;

        ID3D11DeviceContext_OMSetRenderTargets(context, 1, &rtv, NULL);
        if (pattern)
            ID3D11DeviceContext_CopyResource(context, (ID3D11Resource *)backbuffer,
                                             (ID3D11Resource *)pattern);
        else
            ID3D11DeviceContext_ClearRenderTargetView(context, rtv, color);
        hr = IDXGISwapChain_Present(swapchain, 1, 0);
        if (FAILED(hr)) { printf("D3D11CLEAR: FAIL Present frame %u hr=%#lx\n", i, hr); break; }
        pump_messages();

        if (!presenting)
        {
            presenting = TRUE;
            printf("D3D11CLEAR: presenting\n");
            fflush(stdout);
        }

        if ((i + 1) % 60 == 0)
        {
            LARGE_INTEGER tnow;
            QueryPerformanceCounter(&tnow);
            printf("D3D11CLEAR: frame %u/%u elapsed %.2fs color %.2f %.2f %.2f\n", i + 1, frames,
                   (double)(tnow.QuadPart - start.QuadPart) / freq.QuadPart, cr, cg, cb);
            fflush(stdout);
        }
    }

    QueryPerformanceCounter(&now);
    printf("D3D11CLEAR: DONE frames=%u presented=%u elapsed=%.3f fps=%.2f feature_level=%#x\n",
           frames, i, (double)(now.QuadPart - start.QuadPart) / freq.QuadPart,
           i / ((double)(now.QuadPart - start.QuadPart) / freq.QuadPart), feature_level);
    fflush(stdout);

    if (pattern) ID3D11Texture2D_Release(pattern);
    if (rtv) ID3D11RenderTargetView_Release(rtv);
    if (backbuffer) ID3D11Texture2D_Release(backbuffer);
    if (swapchain) IDXGISwapChain_Release(swapchain);
    if (context) ID3D11DeviceContext_Release(context);
    if (device) ID3D11Device_Release(device);
    DestroyWindow(hwnd);
    return 0;
}
