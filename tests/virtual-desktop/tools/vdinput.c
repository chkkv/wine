/*
 * Virtual desktop input test fixture.
 *
 * A self-contained window with a multiline edit control (so mouse routing,
 * text selection, wheel scrolling and the I-beam cursor can be checked), a
 * context menu with a "Select All" item, and a status line showing the
 * current selection.  It exists because notepad's window setup occasionally
 * crashes during the display mode change which follows a virtual desktop
 * creation (an unrelated Wine race), which would make the input test flaky.
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>

#define ID_EDIT 100
#define ID_SELECT_ALL 200

static HWND edit;
static HWND status;

static void update_status(void)
{
    DWORD sel = (DWORD)SendMessageW(edit, EM_GETSEL, 0, 0);
    WCHAR buf[128];
    wsprintfW(buf, L"sel=%u,%u  first=%ld  len=%ld",
              LOWORD(sel), HIWORD(sel),
              (long)SendMessageW(edit, EM_GETFIRSTVISIBLELINE, 0, 0),
              (long)SendMessageW(edit, WM_GETTEXTLENGTH, 0, 0));
    SetWindowTextW(status, buf);
}

static void fill_edit(void)
{
    WCHAR *text = HeapAlloc(GetProcessHeap(), 0, 140 * 80 * sizeof(WCHAR));
    int i, len = 0;
    if (!text) return;
    for (i = 1; i <= 140; i++)
        len += wsprintfW(text + len, L"Line %02d: the quick brown fox jumps over the lazy dog.\r\n", i);
    SetWindowTextW(edit, text);
    HeapFree(GetProcessHeap(), 0, text);
}

static LRESULT CALLBACK wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg)
    {
    case WM_CREATE:
        edit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", NULL,
                               WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_HSCROLL |
                               ES_MULTILINE | ES_AUTOVSCROLL | ES_AUTOHSCROLL | ES_NOHIDESEL,
                               10, 10, 600, 400, hwnd, (HMENU)ID_EDIT, NULL, NULL);
        status = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_LEFT,
                                 10, 420, 600, 24, hwnd, NULL, NULL, NULL);
        fill_edit();
        update_status();
        return 0;
    case WM_SIZE:
        if (edit && status)
        {
            MoveWindow(edit, 10, 10, LOWORD(lp) - 20, HIWORD(lp) - 60, TRUE);
            MoveWindow(status, 10, HIWORD(lp) - 40, LOWORD(lp) - 20, 24, TRUE);
        }
        return 0;
    case WM_SETFOCUS:
        if (edit) SetFocus(edit);
        return 0;
    case WM_COMMAND:
        if (LOWORD(wp) == ID_SELECT_ALL)
        {
            SendMessageW(edit, EM_SETSEL, 0, -1);
            update_status();
        }
        return 0;
    case WM_CONTEXTMENU:
    {
        POINT pt;
        HMENU menu;
        GetCursorPos(&pt);
        menu = CreatePopupMenu();
        AppendMenuW(menu, MF_STRING, ID_SELECT_ALL, L"Select All");
        TrackPopupMenu(menu, TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RIGHTBUTTON,
                       pt.x, pt.y, 0, hwnd, NULL);
        DestroyMenu(menu);
        return 0;
    }
    case WM_TIMER:
        update_status();
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int main(void)
{
    WNDCLASSW wc = {0};
    HWND hwnd;
    MSG msg;
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.lpszClassName = L"VDInputTest";
    RegisterClassW(&wc);
    hwnd = CreateWindowExW(0, L"VDInputTest", L"VD input test",
                           WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                           50, 50, 640, 500, NULL, NULL, wc.hInstance, NULL);
    if (!hwnd) return 1;
    SetTimer(hwnd, 1, 200, NULL);
    while (GetMessageW(&msg, NULL, 0, 0) > 0)
    {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}
