/*
 * Small Win32 helper for the virtual desktop input tests.
 *
 * It only uses public USER32 APIs, so it can inspect and drive the
 * notepad process from a separate Wine process on the same desktop.
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>

static HWND parse_hwnd(const char *s)
{
    HWND hwnd = 0;
    sscanf(s, "%llx", (unsigned long long *)&hwnd);
    return hwnd;
}

static HWND find_notepad(void)
{
    HWND hwnd = FindWindowW(L"Notepad", NULL);
    if (!hwnd) hwnd = FindWindowW(L"Notepad", L"*");
    return hwnd;
}

static HWND find_child(HWND parent, const char *cls)
{
    HWND hwnd = FindWindowExW(parent, NULL, NULL, NULL);
    WCHAR classW[128];
    while (hwnd)
    {
        GetClassNameW(hwnd, classW, 128);
        if (!strcmp(cls, "Edit") && !wcscmp(classW, L"Edit")) return hwnd;
        hwnd = FindWindowExW(parent, hwnd, NULL, NULL);
    }
    return NULL;
}

static void print_rect(HWND hwnd)
{
    RECT wr, cr;
    GetWindowRect(hwnd, &wr);
    GetClientRect(hwnd, &cr);
    printf("hwnd=%p winrect=%ld,%ld-%ld,%ld client=%ldx%ld\n",
           hwnd, wr.left, wr.top, wr.right, wr.bottom, cr.right, cr.bottom);
}

static void print_state(void)
{
    HWND fg = GetForegroundWindow();
    DWORD tid = 0, pid = 0;
    GUITHREADINFO info;
    char fgtitle[256] = "";

    if (fg) {
        pid = GetWindowThreadProcessId(fg, &tid);
        if (!tid) tid = pid;
        GetWindowTextA(fg, fgtitle, sizeof(fgtitle));
    }
    memset(&info, 0, sizeof(info));
    info.cbSize = sizeof(info);
    if (tid) GetGUIThreadInfo(tid, &info);
    printf("foreground=%p tid=%lu pid=%lu\n", fg, (unsigned long)tid, (unsigned long)pid);
    fflush(stdout);
    printf("title=%s\n", fgtitle);
    fflush(stdout);
    printf("active=%p focus=%p capture=%p caret=%p flags=%x\n",
           info.hwndActive, info.hwndFocus, info.hwndCapture, info.hwndCaret, info.flags);
}

static BOOL CALLBACK enum_proc(HWND hwnd, LPARAM lp)
{
    char cls[128], title[256];
    RECT wr;
    HWND parent = GetAncestor(hwnd, GA_PARENT);
    GetClassNameA(hwnd, cls, sizeof(cls));
    GetWindowTextA(hwnd, title, sizeof(title));
    GetWindowRect(hwnd, &wr);
    printf("hwnd=%p parent=%p root=%p vis=%d cls=%s title=%s rect=%ld,%ld-%ld,%ld\n",
           hwnd, parent, GetAncestor(hwnd, GA_ROOT), IsWindowVisible(hwnd), cls, title,
           wr.left, wr.top, wr.right, wr.bottom);
    return TRUE;
}

int main(int argc, char **argv)
{
    if (argc >= 2 && !strcmp(argv[1], "state")) { print_state(); return 0; }
    if (argc >= 2 && !strcmp(argv[1], "list")) { EnumWindows(enum_proc, 0); return 0; }
    if (argc >= 2 && !strcmp(argv[1], "cursor")) {
        POINT p; GetCursorPos(&p);
        printf("cursor=%ld,%ld screen=%dx%d\n", p.x, p.y, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN));
        return 0;
    }
    if (argc >= 2 && !strcmp(argv[1], "msgpos")) {
        DWORD pos = GetMessagePos();
        printf("msgpos=%d,%d\n", (short)LOWORD(pos), (short)HIWORD(pos));
        return 0;
    }
    if (argc >= 2 && !strcmp(argv[1], "desktop")) {
        RECT dr; HWND d = GetDesktopWindow();
        GetWindowRect(d, &dr);
        printf("desktop=%p fg=%p screen=%dx%d rect=%ld,%ld-%ld,%ld\n", d, GetForegroundWindow(),
               GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN),
               dr.left, dr.top, dr.right, dr.bottom);
        return 0;
    }
    if (argc >= 3 && !strcmp(argv[1], "ready")) {
        DWORD_PTR result = 0;
        LRESULT ret = SendMessageTimeoutW(parse_hwnd(argv[2]), WM_NULL, 0, 0,
                                          SMTO_ABORTIFHUNG | SMTO_BLOCK, 500, &result);
        printf("ready=%d\n", ret != 0);
        return ret ? 0 : 1;
    }
    if (argc >= 3 && !strcmp(argv[1], "rect")) { print_rect(parse_hwnd(argv[2])); return 0; }
    if (argc >= 3 && !strcmp(argv[1], "children")) {
        HWND parent = parse_hwnd(argv[2]), child;
        int i;
        for (i = 0; i < 64 && (child = FindWindowExW(parent, i ? child : NULL, NULL, NULL)); i++) {
            WCHAR cls[128], text[256];
            RECT wr;
            GetClassNameW(child, cls, 128);
            GetWindowTextW(child, text, 256);
            GetWindowRect(child, &wr);
            printf("child=%p cls=%ls text=%ls rect=%ld,%ld-%ld,%ld\n", child, cls, text,
                   wr.left, wr.top, wr.right, wr.bottom);
        }
        return 0;
    }
    if (argc >= 3 && !strcmp(argv[1], "sel")) {
        HWND edit = parse_hwnd(argv[2]);
        DWORD sel = (DWORD)SendMessageW(edit, EM_GETSEL, 0, 0);
        printf("sel=%u,%u\n", (unsigned)LOWORD(sel), (unsigned)HIWORD(sel));
        return 0;
    }
    if (argc >= 3 && !strcmp(argv[1], "line")) {
        HWND edit = parse_hwnd(argv[2]);
        printf("firstvisible=%ld\n", (long)SendMessageW(edit, EM_GETFIRSTVISIBLELINE, 0, 0));
        return 0;
    }
    if (argc >= 3 && !strcmp(argv[1], "textlen")) {
        HWND edit = parse_hwnd(argv[2]);
        printf("textlen=%ld\n", (long)SendMessageW(edit, WM_GETTEXTLENGTH, 0, 0));
        return 0;
    }
    if (argc >= 4 && !strcmp(argv[1], "at")) {
        POINT pt; HWND hit;
        pt.x = atoi(argv[2]); pt.y = atoi(argv[3]);
        hit = WindowFromPoint(pt);
        if (hit) {
            char cls[128] = "", title[256] = "";
            HWND root = GetAncestor(hit, GA_ROOT);
            LRESULT ht = SendMessageW(hit, WM_NCHITTEST, 0, MAKELPARAM(pt.x, pt.y));
            GetClassNameA(hit, cls, sizeof(cls));
            GetWindowTextA(hit, title, sizeof(title));
            printf("at %ld,%ld hit=%p root=%p ht=%ld cls=%s title=%s\n", pt.x, pt.y, hit, root, (long)ht, cls, title);
        } else printf("at %ld,%ld hit=0\n", pt.x, pt.y);
        return 0;
    }
    if (argc >= 5 && !strcmp(argv[1], "move")) {
        HWND hwnd = parse_hwnd(argv[2]);
        int x = atoi(argv[3]), y = atoi(argv[4]);
        SetWindowPos(hwnd, NULL, x, y, 0, 0, SWP_NOSIZE|SWP_NOZORDER|SWP_NOACTIVATE);
        printf("moved %p to %d,%d\n", hwnd, x, y);
        return 0;
    }
    if (argc >= 2 && !strcmp(argv[1], "notepad")) {
        HWND np = find_notepad();
        printf("notepad=%p edit=%p\n", np, np ? find_child(np, "Edit") : NULL);
        return 0;
    }
    if (argc >= 2 && !strcmp(argv[1], "fixture")) {
        HWND win = FindWindowW(L"VDInputTest", NULL);
        printf("fixture=%p edit=%p\n", win, win ? FindWindowExW(win, NULL, L"Edit", NULL) : NULL);
        return 0;
    }
    fprintf(stderr, "usage: winctl state|list|desktop|cursor|msgpos|rect H|children H|sel H|line H|textlen H|at X Y|move H X Y|notepad\n");
    return 2;
}
