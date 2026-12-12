/*
 * Deterministic virtual desktop focus/keyboard test fixture.
 *
 * Runs inside a virtual desktop.  "host" starts two target processes, each
 * with two edit controls, injects real Win32 mouse/keyboard input with
 * SendInput, and asserts that the server focus, foreground window and
 * capture belong to the child window of the target process rather than to
 * the desktop window.  All observations use Win32 APIs; no screen capture,
 * window enumeration by title of the desktop, or GUI input is involved.
 *
 * Usage:
 *   vdfocus host
 *   vdfocus target TITLE X Y
 *   vdfocus query TITLE
 *
 * The target publishes its counters as window properties so the host can
 * read them from another process without relying on cross-process text
 * marshalling.
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(x) (sizeof(x) / sizeof((x)[0]))
#endif

#define ID_EDIT1 100
#define ID_EDIT2 101
#define WM_VD_RESET   (WM_APP + 10)
#define WM_VD_CLICK1  (WM_APP + 11)
#define WM_VD_MINIMIZE (WM_APP + 12)
#define WM_VD_RESTORE  (WM_APP + 13)

static HWND root, edit1, edit2, last_focus;
static WNDPROC old_edit_proc;
static unsigned int keydown_count, keyup_count, char_count, syskey_count;
static unsigned int lbutton_count, last_message;
static WPARAM last_key;

static void publish(void)
{
    SetPropW(root, L"edit1", (HANDLE)edit1);
    SetPropW(root, L"edit2", (HANDLE)edit2);
    SetPropW(root, L"focus", (HANDLE)GetFocus());
    SetPropW(root, L"keydown", (HANDLE)(ULONG_PTR)keydown_count);
    SetPropW(root, L"keyup", (HANDLE)(ULONG_PTR)keyup_count);
    SetPropW(root, L"char", (HANDLE)(ULONG_PTR)char_count);
    SetPropW(root, L"syskey", (HANDLE)(ULONG_PTR)syskey_count);
    SetPropW(root, L"lbutton", (HANDLE)(ULONG_PTR)lbutton_count);
    SetPropW(root, L"lastmsg", (HANDLE)(ULONG_PTR)last_message);
    SetPropW(root, L"lastkey", (HANDLE)(ULONG_PTR)last_key);
}

static LRESULT CALLBACK edit_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg)
    {
    case WM_KEYDOWN:
        keydown_count++;
        last_message = msg;
        last_key = wp;
        /* Wine's built-in edit control does not implement Ctrl+A itself
         * (notepad provides it), so provide the select-all behaviour here
         * to verify that the modifier state reached this process. */
        if (wp == 'A' && (GetKeyState(VK_CONTROL) & 0x8000))
        {
            SendMessageW(hwnd, EM_SETSEL, 0, -1);
            return 0;
        }
        break;
    case WM_KEYUP:
        keyup_count++;
        break;
    case WM_SYSKEYDOWN:
        syskey_count++;
        last_message = msg;
        last_key = wp;
        break;
    case WM_CHAR:
        char_count++;
        break;
    case WM_LBUTTONDOWN:
        lbutton_count++;
        break;
    case WM_SETFOCUS:
        last_focus = hwnd;
        break;
    }
    publish();
    return CallWindowProcW(old_edit_proc, hwnd, msg, wp, lp);
}

static LRESULT CALLBACK target_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg)
    {
    case WM_CREATE:
        root = hwnd;
        edit1 = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
                                WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                                10, 10, 260, 32, hwnd, (HMENU)ID_EDIT1, NULL, NULL);
        edit2 = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
                                WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                                10, 60, 260, 32, hwnd, (HMENU)ID_EDIT2, NULL, NULL);
        old_edit_proc = (WNDPROC)SetWindowLongPtrW(edit1, GWLP_WNDPROC, (LONG_PTR)edit_proc);
        SetWindowLongPtrW(edit2, GWLP_WNDPROC, (LONG_PTR)edit_proc);
        last_focus = edit1;
        publish();
        printf("TARGET hwnd=%p edit1=%p edit2=%p tid=%lu\n", hwnd, edit1, edit2,
               (unsigned long)GetCurrentThreadId());
        fflush(stdout);
        return 0;
    case WM_SETFOCUS:
        SetFocus(last_focus ? last_focus : edit1);
        return 0;
    case WM_ACTIVATE:
        if (LOWORD(wp) != WA_INACTIVE)
            SetFocus(last_focus ? last_focus : edit1);
        publish();
        return 0;
    case WM_LBUTTONDOWN:
        lbutton_count++;
        publish();
        return 0;
    case WM_VD_RESET:
        keydown_count = keyup_count = char_count = syskey_count = lbutton_count = 0;
        last_message = 0;
        last_key = 0;
        publish();
        return 0;
    case WM_VD_CLICK1:
        SetFocus(edit1);
        publish();
        return 0;
    case WM_VD_MINIMIZE:
        ShowWindow(hwnd, SW_MINIMIZE);
        publish();
        return 0;
    case WM_VD_RESTORE:
        ShowWindow(hwnd, SW_RESTORE);
        SetForegroundWindow(hwnd);
        SetFocus(last_focus ? last_focus : edit1);
        publish();
        return 0;
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    publish();
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static int run_target(const char *title, int x, int y, int foreground)
{
    WNDCLASSW wc = {0};
    MSG msg;
    WCHAR titleW[128];
    int length;

    MultiByteToWideChar(CP_ACP, 0, title, -1, titleW, ARRAY_SIZE(titleW));
    wc.lpfnWndProc = target_proc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.lpszClassName = L"VDFocusTarget";
    if (!RegisterClassW(&wc)) return 1;

    root = CreateWindowExW(WS_EX_CONTROLPARENT, L"VDFocusTarget", titleW,
                           WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                           x, y, 300, 130, NULL, NULL, wc.hInstance, NULL);
    if (!root) return 1;

    if (foreground)
    {
        SetForegroundWindow(root);
        SetFocus(edit1);
        publish();
    }

    while (GetMessageW(&msg, NULL, 0, 0) > 0)
    {
        if (!IsDialogMessageW(root, &msg))
        {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    return 0;
}

static ULONG_PTR prop(HWND hwnd, const WCHAR *name)
{
    return (ULONG_PTR)GetPropW(hwnd, name);
}

static void reset_target(HWND hwnd)
{
    PostMessageW(hwnd, WM_VD_RESET, 0, 0);
    Sleep(150);
}

static void publish_result(int *failures, int condition, const char *what)
{
    if (condition)
        printf("PASS: %s\n", what);
    else
    {
        printf("FAIL: %s\n", what);
        (*failures)++;
    }
    fflush(stdout);
}

static void send_key(WORD vk, BOOL down)
{
    INPUT input = {0};
    input.type = INPUT_KEYBOARD;
    input.ki.wVk = vk;
    input.ki.dwFlags = down ? 0 : KEYEVENTF_KEYUP;
    SendInput(1, &input, sizeof(input));
}

static void tap_key(WORD vk)
{
    send_key(vk, TRUE);
    Sleep(30);
    send_key(vk, FALSE);
    Sleep(30);
}

static void send_mouse(DWORD flags)
{
    INPUT input = {0};
    input.type = INPUT_MOUSE;
    input.mi.dwFlags = flags;
    SendInput(1, &input, sizeof(input));
}

static void click_edit(HWND edit, BOOL press, BOOL release)
{
    RECT rect;
    GetWindowRect(edit, &rect);
    SetCursorPos((rect.left + rect.right) / 2, (rect.top + rect.bottom) / 2);
    Sleep(80);
    if (press) send_mouse(MOUSEEVENTF_LEFTDOWN);
    Sleep(250);
    if (release) send_mouse(MOUSEEVENTF_LEFTUP);
    Sleep(250);
}

static HWND find_target(const char *title)
{
    WCHAR titleW[128];
    MultiByteToWideChar(CP_ACP, 0, title, -1, titleW, ARRAY_SIZE(titleW));
    return FindWindowW(L"VDFocusTarget", titleW);
}

static BOOL wait_target(const char *title, HWND *hwnd, DWORD *tid)
{
    int i;
    for (i = 0; i < 80; i++)
    {
        *hwnd = find_target(title);
        if (*hwnd && (*tid = GetWindowThreadProcessId(*hwnd, NULL))) return TRUE;
        Sleep(100);
    }
    return FALSE;
}

static int run_host(void)
{
    WCHAR exe[MAX_PATH], cmdA[MAX_PATH + 128], cmdB[MAX_PATH + 128];
    STARTUPINFOW si = {sizeof(si)};
    PROCESS_INFORMATION piA = {0}, piB = {0};
    HWND a = NULL, b = NULL;
    HWND a_edit1, a_edit2, b_edit1;
    DWORD a_tid = 0, b_tid = 0;
    GUITHREADINFO info;
    int failures = 0, i;
    unsigned int a_keydown, a_char, b_keydown, b_char;
    DWORD sel;

    GetModuleFileNameW(NULL, exe, ARRAY_SIZE(exe));
    _snwprintf(cmdA, ARRAY_SIZE(cmdA), L"\"%ls\" target \"VDFocus A\" 40 40", exe);
    _snwprintf(cmdB, ARRAY_SIZE(cmdB), L"\"%ls\" target \"VDFocus B\" 400 40", exe);

    if (!CreateProcessW(NULL, cmdA, NULL, NULL, FALSE, 0, NULL, NULL, &si, &piA))
    {
        printf("FAIL: start target A (%lu)\n", GetLastError());
        return 1;
    }
    if (!CreateProcessW(NULL, cmdB, NULL, NULL, FALSE, 0, NULL, NULL, &si, &piB))
    {
        printf("FAIL: start target B (%lu)\n", GetLastError());
        TerminateProcess(piA.hProcess, 1);
        return 1;
    }

    publish_result(&failures, wait_target("VDFocus A", &a, &a_tid), "target A window exists");
    publish_result(&failures, wait_target("VDFocus B", &b, &b_tid), "target B window exists");
    if (!a || !b)
    {
        TerminateProcess(piA.hProcess, 1);
        TerminateProcess(piB.hProcess, 1);
        return 1;
    }
    a_edit1 = (HWND)prop(a, L"edit1");
    a_edit2 = (HWND)prop(a, L"edit2");
    b_edit1 = (HWND)prop(b, L"edit1");
    printf("INFO: A=%p edit1=%p edit2=%p tid=%lu; B=%p edit1=%p tid=%lu\n",
           a, a_edit1, a_edit2, (unsigned long)a_tid, b, b_edit1, (unsigned long)b_tid);

    /* Press on A's first edit: the child process must take the capture. */
    click_edit(a_edit1, TRUE, FALSE);
    memset(&info, 0, sizeof(info));
    info.cbSize = sizeof(info);
    GetGUIThreadInfo(a_tid, &info);
    publish_result(&failures, info.hwndCapture != 0, "mouse press is captured by the child thread");
    click_edit(a_edit1, FALSE, TRUE);
    memset(&info, 0, sizeof(info));
    info.cbSize = sizeof(info);
    GetGUIThreadInfo(a_tid, &info);
    publish_result(&failures, info.hwndCapture == 0, "mouse release clears the capture");

    /* Click A and check the cross-process focus/foreground semantics. */
    click_edit(a_edit1, TRUE, TRUE);
    memset(&info, 0, sizeof(info));
    info.cbSize = sizeof(info);
    GetGUIThreadInfo(a_tid, &info);
    publish_result(&failures, GetForegroundWindow() == a, "clicking A makes it the foreground window");
    publish_result(&failures, info.hwndActive == a, "server active window is A");
    publish_result(&failures, info.hwndFocus == a_edit1 || info.hwndFocus == a_edit2,
                   "server focus is a child of A");

    /* Keyboard input must reach A's focused edit. */
    reset_target(a);
    tap_key('A'); tap_key('B'); tap_key('C');
    Sleep(300);
    a_keydown = (unsigned int)prop(a, L"keydown");
    a_char = (unsigned int)prop(a, L"char");
    publish_result(&failures, a_keydown >= 3, "three WM_KEYDOWNs reach target A");
    publish_result(&failures, a_char >= 3, "three WM_CHARs reach target A");

    /* Ctrl+A must reach the same edit and select its text. */
    send_key(VK_CONTROL, TRUE);
    tap_key('A');
    send_key(VK_CONTROL, FALSE);
    Sleep(300);
    sel = (DWORD)SendMessageW(a_edit1, EM_GETSEL, 0, 0);
    printf("INFO: Ctrl+A sel=%u,%u a_edit1=%p a_edit2=%p focus=%p\n",
           (unsigned)LOWORD(sel), (unsigned)HIWORD(sel), a_edit1, a_edit2,
           (HWND)prop(a, L"focus"));
    publish_result(&failures, LOWORD(sel) == 0 && HIWORD(sel) == 3,
                   "Ctrl+A reaches the child edit (selection 0,3)");

    /* Click B: focus and keyboard must move to B's process. */
    click_edit(b_edit1, TRUE, TRUE);
    memset(&info, 0, sizeof(info));
    info.cbSize = sizeof(info);
    GetGUIThreadInfo(b_tid, &info);
    publish_result(&failures, GetForegroundWindow() == b, "clicking B makes it the foreground window");
    publish_result(&failures, info.hwndActive == b, "server active window moves to B");
    publish_result(&failures, info.hwndFocus == b_edit1, "server focus moves to B's edit");
    reset_target(b);
    tap_key('D');
    Sleep(300);
    b_keydown = (unsigned int)prop(b, L"keydown");
    b_char = (unsigned int)prop(b, L"char");
    publish_result(&failures, b_keydown >= 1, "WM_KEYDOWN reaches target B");
    publish_result(&failures, b_char >= 1, "WM_CHAR reaches target B");

    /* Tab traversal inside A: send Tab and check the second edit gets focus. */
    click_edit(a_edit1, TRUE, TRUE);
    PostMessageW(a, WM_VD_CLICK1, 0, 0);
    Sleep(200);
    reset_target(a);
    tap_key(VK_TAB);
    Sleep(300);
    memset(&info, 0, sizeof(info));
    info.cbSize = sizeof(info);
    GetGUIThreadInfo(a_tid, &info);
    publish_result(&failures, info.hwndFocus == a_edit2, "Tab moves focus to A's second edit");
    reset_target(a);
    tap_key('E');
    Sleep(300);
    a_char = (unsigned int)prop(a, L"char");
    publish_result(&failures, a_char >= 1, "typing after Tab reaches the second edit");

    /* Alt+F and Alt+Tab are system key combinations and must reach the
     * focused child rather than being handled by the desktop window. */
    reset_target(a);
    send_key(VK_MENU, TRUE);
    tap_key('F');
    send_key(VK_MENU, FALSE);
    Sleep(300);
    i = (int)prop(a, L"syskey");
    publish_result(&failures, i >= 1, "Alt+F reaches the focused child as WM_SYSKEYDOWN");

    reset_target(a);
    send_key(VK_MENU, TRUE);
    tap_key(VK_TAB);
    send_key(VK_MENU, FALSE);
    Sleep(300);
    i = (int)prop(a, L"syskey");
    publish_result(&failures, i >= 1 && (WPARAM)prop(a, L"lastkey") == VK_TAB,
                   "Alt+Tab reaches the focused child as WM_SYSKEYDOWN");

    /* Minimise and restore the focused child window.  The target restores
     * its own foreground/focus and the next key must still reach it. */
    click_edit(a_edit1, TRUE, TRUE);
    PostMessageW(a, WM_VD_MINIMIZE, 0, 0);
    Sleep(800);
    PostMessageW(a, WM_VD_RESTORE, 0, 0);
    Sleep(800);
    reset_target(a);
    tap_key('G');
    Sleep(300);
    a_keydown = (unsigned int)prop(a, L"keydown");
    publish_result(&failures, GetForegroundWindow() == a, "A is foreground after minimise/restore");
    publish_result(&failures, a_keydown >= 1, "keyboard reaches A after minimise/restore");

    PostMessageW(a, WM_CLOSE, 0, 0);
    PostMessageW(b, WM_CLOSE, 0, 0);
    WaitForSingleObject(piA.hProcess, 2000);
    WaitForSingleObject(piB.hProcess, 2000);
    CloseHandle(piA.hProcess); CloseHandle(piA.hThread);
    CloseHandle(piB.hProcess); CloseHandle(piB.hThread);

    printf("RESULT: %s (%d failures)\n", failures ? "FAIL" : "PASS", failures);
    fflush(stdout);
    return failures ? 1 : 0;
}

static int run_query(const char *title)
{
    HWND hwnd = find_target(title);
    if (!hwnd)
    {
        printf("window=0\n");
        return 1;
    }
    printf("window=%p edit1=%p edit2=%p focus=%p keydown=%llu char=%llu syskey=%llu lbutton=%llu lastmsg=%llu lastkey=%llu\n",
           hwnd, (HWND)prop(hwnd, L"edit1"), (HWND)prop(hwnd, L"edit2"),
           (HWND)prop(hwnd, L"focus"),
           (unsigned long long)prop(hwnd, L"keydown"),
           (unsigned long long)prop(hwnd, L"char"),
           (unsigned long long)prop(hwnd, L"syskey"),
           (unsigned long long)prop(hwnd, L"lbutton"),
           (unsigned long long)prop(hwnd, L"lastmsg"),
           (unsigned long long)prop(hwnd, L"lastkey"));
    return 0;
}

int main(int argc, char **argv)
{
    SetConsoleOutputCP(CP_UTF8);

    if (argc >= 2 && !strcmp(argv[1], "host")) return run_host();
    if (argc >= 5 && !strcmp(argv[1], "target"))
        return run_target(argv[2], atoi(argv[3]), atoi(argv[4]),
                          argc >= 6 && !strcmp(argv[5], "fg"));
    if (argc >= 3 && !strcmp(argv[1], "query")) return run_query(argv[2]);
    fprintf(stderr, "usage: vdfocus host | target TITLE X Y | query TITLE\n");
    return 2;
}
