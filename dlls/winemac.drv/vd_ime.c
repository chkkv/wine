/*
 * MACDRV virtual desktop IME forwarding
 *
 * Copyright 2026 the Wine project authors
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

/*
 * A virtual desktop has a single Cocoa window, owned by the desktop
 * (explorer) process, so the desktop process is the only one which can talk
 * to the native input method.  The focused window, however, usually lives in
 * another process.  The composition and committed text are therefore
 * forwarded through a named shared memory section:
 *
 *   - the desktop process publishes the full composition string or the
 *     committed result string, plus the target HWND, in the section and posts
 *     WM_MACDRV_VD_IME_UPDATE to that HWND;
 *   - win32u dispatches that driver message in the target process, where the
 *     driver copies the text out of the section and calls
 *     WINE_IME_POST_UPDATE for the window.  imm32 then generates the normal
 *     WM_IME_STARTCOMPOSITION / WM_IME_COMPOSITION / WM_IME_ENDCOMPOSITION
 *     messages for the focused window.
 *
 * Only the latest state matters: an update always carries the complete
 * composition string, so coalescing updates is harmless.  A named mutex
 * serializes access to the section, exactly like the custom cursor bitmap
 * channel.  The caret rectangle is published as window properties instead,
 * because it is also just a small scalar state which the desktop process
 * reads while answering -firstRectForCharacterRange:.
 */

#if 0
#pragma makedep unix
#endif

#include "config.h"

#include <pthread.h>
#include <stdio.h>
#include <wchar.h>
#include <CoreFoundation/CoreFoundation.h>

#include "macdrv.h"
#include "winternl.h"
#include "wine/server.h"

WINE_DEFAULT_DEBUG_CHANNEL(macdrv);
WINE_DECLARE_DEBUG_CHANNEL(imm);

#define VD_IME_SECTION_SUFFIX  "WineVirtualDesktopIME"
#define VD_IME_MUTEX_SUFFIX    "WineVirtualDesktopIMEMutex"
#define VD_IME_TEXT_MAX        512

struct vd_ime_shared
{
    UINT32    seq;
    UINT32    complete;
    ULONG_PTR target_hwnd;
    UINT32    target_pid;
    INT32     cursor_begin;
    INT32     cursor_end;
    UINT32    text_len;
    UINT32    reserved[7];
    WCHAR     text[VD_IME_TEXT_MAX];
};

/* Window properties set by imm32 in the process which owns the focused
 * child, and by macdrv_SetIMECompositionRect() for the caret.  They are
 * read by the desktop process, which owns the Cocoa window. */
enum
{
    VD_IME_PROP_STATE,
    VD_IME_PROP_FOCUS,
    VD_IME_PROP_OWNER,
    VD_IME_PROP_CARET_HWND,
    VD_IME_PROP_CARET_LEFT,
    VD_IME_PROP_CARET_TOP,
    VD_IME_PROP_CARET_RIGHT,
    VD_IME_PROP_CARET_BOTTOM,
};

static const WCHAR vd_ime_propW[][32] =
{
    {'_','_','w','i','n','e','_','v','d','_','i','m','e','_','s','t','a','t','e',0},
    {'_','_','w','i','n','e','_','v','d','_','i','m','e','_','f','o','c','u','s',0},
    {'_','_','w','i','n','e','_','v','d','_','i','m','e','_','o','w','n','e','r',0},
    {'_','_','w','i','n','e','_','v','d','_','i','m','e','_','c','a','r','e','t','_','h','w','n','d',0},
    {'_','_','w','i','n','e','_','v','d','_','i','m','e','_','c','a','r','e','t','_','l',0},
    {'_','_','w','i','n','e','_','v','d','_','i','m','e','_','c','a','r','e','t','_','t',0},
    {'_','_','w','i','n','e','_','v','d','_','i','m','e','_','c','a','r','e','t','_','r',0},
    {'_','_','w','i','n','e','_','v','d','_','i','m','e','_','c','a','r','e','t','_','b',0},
};

#define VD_IME_STATE_VALID    0x1
#define VD_IME_STATE_DISABLED 0x2
#define VD_IME_STATE_CLOSED   0x4

static const WCHAR vd_propW[] =
    {'_','_','w','i','n','e','_','v','i','r','t','u','a','l','_','d','e','s','k','t','o','p',0};

static pthread_mutex_t vd_ime_init_mutex = PTHREAD_MUTEX_INITIALIZER;
static HANDLE vd_ime_section;
static HANDLE vd_ime_shared_mutex;
static struct vd_ime_shared *vd_ime_shared;
static BOOL vd_ime_mapping_failed;
static UINT32 vd_ime_last_seq;

static BOOL init_vd_ime_name(UNICODE_STRING *name, WCHAR *buffer, const char *suffix)
{
    char ascii[160];
    int len = snprintf(ascii, sizeof(ascii), "\\Sessions\\%u\\BaseNamedObjects\\%s",
                       NtCurrentTeb()->Peb->SessionId, suffix);

    if (len < 0 || len >= sizeof(ascii)) return FALSE;
    name->Buffer = buffer;
    name->Length = len * sizeof(WCHAR);
    name->MaximumLength = (len + 1) * sizeof(WCHAR);
    asciiz_to_unicode(buffer, ascii);
    return TRUE;
}

static BOOL is_virtual_desktop_window(HWND desktop)
{
    return desktop && NtUserGetProp(desktop, vd_propW) != 0;
}

static BOOL is_virtual_desktop_child(HWND hwnd)
{
    HWND desktop, root;

    if (!hwnd || !(desktop = NtUserGetDesktopWindow()) || hwnd == desktop)
        return FALSE;
    if (!is_virtual_desktop_window(desktop)) return FALSE;
    root = NtUserGetAncestor(hwnd, GA_ROOT);
    return root && root != desktop && NtUserGetAncestor(root, GA_PARENT) == desktop;
}

static BOOL ensure_vd_ime_mapping(void)
{
    WCHAR mutex_nameW[160], section_nameW[160];
    UNICODE_STRING name;
    OBJECT_ATTRIBUTES attr;
    LARGE_INTEGER size;
    SIZE_T view_size = 0;
    NTSTATUS status;

    pthread_mutex_lock(&vd_ime_init_mutex);
    if (vd_ime_shared)
    {
        pthread_mutex_unlock(&vd_ime_init_mutex);
        return TRUE;
    }
    if (vd_ime_mapping_failed)
    {
        pthread_mutex_unlock(&vd_ime_init_mutex);
        return FALSE;
    }

    if (!init_vd_ime_name(&name, mutex_nameW, VD_IME_MUTEX_SUFFIX))
    {
        vd_ime_mapping_failed = TRUE;
        goto done;
    }
    InitializeObjectAttributes(&attr, &name, OBJ_OPENIF | OBJ_CASE_INSENSITIVE, NULL, NULL);
    status = NtCreateMutant(&vd_ime_shared_mutex, MUTEX_ALL_ACCESS, &attr, FALSE);
    if (!NT_SUCCESS(status))
    {
        WARN("failed to create IME mutex, status %#x\n", status);
        vd_ime_mapping_failed = TRUE;
        goto done;
    }

    if (!init_vd_ime_name(&name, section_nameW, VD_IME_SECTION_SUFFIX))
    {
        NtClose(vd_ime_shared_mutex);
        vd_ime_shared_mutex = 0;
        vd_ime_mapping_failed = TRUE;
        goto done;
    }
    InitializeObjectAttributes(&attr, &name, OBJ_OPENIF | OBJ_CASE_INSENSITIVE, NULL, NULL);
    size.QuadPart = sizeof(*vd_ime_shared);
    status = NtCreateSection(&vd_ime_section, SECTION_ALL_ACCESS, &attr, &size,
                             PAGE_READWRITE, SEC_COMMIT, 0);
    if (!NT_SUCCESS(status))
    {
        WARN("failed to create IME section, status %#x\n", status);
        NtClose(vd_ime_shared_mutex);
        vd_ime_shared_mutex = 0;
        vd_ime_mapping_failed = TRUE;
        goto done;
    }

    status = NtMapViewOfSection(vd_ime_section, GetCurrentProcess(),
                                (void **)&vd_ime_shared, 0, 0, NULL, &view_size,
                                ViewUnmap, 0, PAGE_READWRITE);
    if (!NT_SUCCESS(status) || view_size < sizeof(*vd_ime_shared))
    {
        WARN("failed to map IME section, status %#x size %lu\n",
             status, (unsigned long)view_size);
        NtClose(vd_ime_section);
        NtClose(vd_ime_shared_mutex);
        vd_ime_section = 0;
        vd_ime_shared_mutex = 0;
        vd_ime_shared = NULL;
        vd_ime_mapping_failed = TRUE;
    }

done:
    pthread_mutex_unlock(&vd_ime_init_mutex);
    return vd_ime_shared != NULL;
}

static BOOL lock_vd_ime_shared(void)
{
    LARGE_INTEGER timeout;

    timeout.QuadPart = -1000000; /* 100 ms */
    return NtWaitForSingleObject(vd_ime_shared_mutex, FALSE, &timeout) == STATUS_SUCCESS;
}

static void unlock_vd_ime_shared(void)
{
    NtReleaseMutant(vd_ime_shared_mutex, NULL);
}

/* Return the focused window if it is a child of the virtual desktop.  This is
 * the window which receives the IME messages and which owns the input context. */
static HWND vd_ime_focus(void)
{
    GUITHREADINFO info;
    HWND desktop, hwnd;

    if (!(desktop = NtUserGetDesktopWindow()) || !is_virtual_desktop_window(desktop))
        return 0;

    info.cbSize = sizeof(info);
    if (!NtUserGetGUIThreadInfo(0, &info)) return 0;
    hwnd = info.hwndFocus;
    if (!hwnd || hwnd == desktop) return 0;
    if (!is_virtual_desktop_child(hwnd)) return 0;
    return hwnd;
}

/* True when the focused window still wants the native input method to run. */
static BOOL vd_ime_enabled(HWND hwnd)
{
    HWND desktop, published;
    DWORD owner, pid;
    UINT state;

    if (!hwnd || !(desktop = NtUserGetDesktopWindow()) || !is_virtual_desktop_window(desktop))
        return TRUE;

    state = (UINT)(ULONG_PTR)NtUserGetProp(desktop, vd_ime_propW[VD_IME_PROP_STATE]);
    if (!(state & VD_IME_STATE_VALID)) return TRUE;

    published = (HWND)(ULONG_PTR)NtUserGetProp(desktop, vd_ime_propW[VD_IME_PROP_FOCUS]);
    owner = (DWORD)(ULONG_PTR)NtUserGetProp(desktop, vd_ime_propW[VD_IME_PROP_OWNER]);

    if (!published)
    {
        pid = 0;
        NtUserGetWindowThread(hwnd, &pid);
        if (!pid || pid != owner) return TRUE;
    }
    else if (published != hwnd && NtUserGetAncestor(hwnd, GA_ROOT) != published)
        return TRUE;

    return !(state & (VD_IME_STATE_DISABLED | VD_IME_STATE_CLOSED));
}

/* The native input method callbacks run on the Cocoa main thread, which must
 * not make Wine calls (the thread is not a normal Win32 thread and a server
 * request there deadlocks the desktop).  They only store the latest update
 * here; the Win32 thread which asked for the key processing publishes it. */
static struct
{
    BOOL   valid;
    HWND   target;
    BOOL   complete;
    LONG   cursor_begin;
    LONG   cursor_end;
    UINT32 text_len;
    WCHAR  text[VD_IME_TEXT_MAX];
} vd_ime_pending;
static pthread_mutex_t vd_ime_pending_mutex = PTHREAD_MUTEX_INITIALIZER;
static HWND vd_ime_composition_target;
static unsigned int vd_ime_consumed_keycode;
static BOOL vd_ime_consumed_key_valid;
static BOOL vd_ime_caret_valid;
static RECT vd_ime_caret_guest;

/* Publish a composition (complete == FALSE) or a committed result string and
 * wake the target process with a driver message.  An empty composition cancels
 * the composition in the target process.  Runs in the Win32 thread. */
static void vd_ime_publish_text(HWND hwnd, const WCHAR *text, BOOL complete,
                                LONG cursor_begin, LONG cursor_end)
{
    struct vd_ime_shared *shared;
    UINT32 length = 0, seq;

    if (!hwnd || !NtUserIsWindow(hwnd)) return;
    if (!ensure_vd_ime_mapping()) return;

    if (text)
    {
        length = (UINT32)wcslen(text);
        if (length > VD_IME_TEXT_MAX - 1) length = VD_IME_TEXT_MAX - 1;
    }

    if (!lock_vd_ime_shared())
    {
        WARN("timed out locking IME section\n");
        return;
    }
    shared = vd_ime_shared;
    seq = shared->seq + 1;
    if (!seq) seq = 1;
    shared->seq = seq;
    shared->complete = complete && length > 0;
    shared->target_hwnd = (ULONG_PTR)hwnd;
    shared->target_pid = GetCurrentProcessId();
    shared->cursor_begin = cursor_begin;
    shared->cursor_end = cursor_end;
    shared->text_len = length;
    if (length) memcpy(shared->text, text, length * sizeof(WCHAR));
    shared->text[length] = 0;
    unlock_vd_ime_shared();

    TRACE_(imm)("posting IME update %u to hwnd %p: %s (complete %d, cursor %d-%d)\n",
                seq, hwnd, text ? debugstr_w(text) : "", complete, cursor_begin, cursor_end);

    NtUserPostMessage(hwnd, WM_MACDRV_VD_IME_UPDATE, seq, 0);
}

/* Called on the Cocoa main thread from the NSTextInputClient callbacks.  No
 * Wine call is allowed here. */
void macdrv_virtual_desktop_ime_store(CFStringRef text, int complete, int cursor_begin, int cursor_end)
{
    CFIndex length = 0;

    pthread_mutex_lock(&vd_ime_pending_mutex);
    if (!vd_ime_pending.target)
    {
        pthread_mutex_unlock(&vd_ime_pending_mutex);
        return;  /* not driven by a forwarded key */
    }
    if (text)
    {
        length = CFStringGetLength(text);
        if (length < 0) length = 0;
        if (length > VD_IME_TEXT_MAX - 1) length = VD_IME_TEXT_MAX - 1;
        if (length) CFStringGetCharacters(text, CFRangeMake(0, length), vd_ime_pending.text);
    }
    vd_ime_pending.text[length] = 0;
    vd_ime_pending.text_len = length;
    vd_ime_pending.complete = complete && length > 0;
    vd_ime_pending.cursor_begin = cursor_begin;
    vd_ime_pending.cursor_end = cursor_end;
    vd_ime_pending.valid = TRUE;
    pthread_mutex_unlock(&vd_ime_pending_mutex);
}

/* Called in the target process when the desktop process posted
 * WM_MACDRV_VD_IME_UPDATE.  Copy the published text and hand it to the IME
 * update machinery of this process, which will generate the WM_IME_* messages
 * for the window. */
void macdrv_virtual_desktop_ime_apply(HWND hwnd)
{
    struct vd_ime_shared *shared;
    WCHAR text[VD_IME_TEXT_MAX];
    WCHAR empty = 0;
    UINT32 seq, length, complete;
    INT32 cursor_begin, cursor_end;
    ULONG_PTR target;

    if (!hwnd || !NtUserIsWindow(hwnd)) return;
    if (!ensure_vd_ime_mapping()) return;

    if (!lock_vd_ime_shared())
    {
        WARN("timed out locking IME section\n");
        return;
    }
    shared = vd_ime_shared;
    seq = shared->seq;
    if (!seq || seq == vd_ime_last_seq)
    {
        unlock_vd_ime_shared();
        return;
    }
    length = shared->text_len;
    if (length >= VD_IME_TEXT_MAX) length = VD_IME_TEXT_MAX - 1;
    memcpy(text, shared->text, length * sizeof(WCHAR));
    text[length] = 0;
    complete = shared->complete;
    cursor_begin = shared->cursor_begin;
    cursor_end = shared->cursor_end;
    target = shared->target_hwnd;
    vd_ime_last_seq = seq;
    unlock_vd_ime_shared();

    if (target && target != (ULONG_PTR)hwnd)
        TRACE_(imm)("IME update %u for %p delivered to %p\n", seq, (HWND)target, hwnd);

    TRACE_(imm)("applying IME update %u: %s (complete %u, cursor %d-%d)\n",
                seq, debugstr_w(text), complete, cursor_begin, cursor_end);

    if (complete)
        NtUserMessageCall(hwnd, WINE_IME_POST_UPDATE, -1, 0, text,
                          NtUserImeDriverCall, FALSE);
    else if (length)
        NtUserMessageCall(hwnd, WINE_IME_POST_UPDATE, MAKELONG(cursor_begin, cursor_end),
                          (LPARAM)text, 0, NtUserImeDriverCall, FALSE);
    else
        NtUserMessageCall(hwnd, WINE_IME_POST_UPDATE, 0, (LPARAM)&empty, 0,
                          NtUserImeDriverCall, FALSE);
}

/* Publish the caret rectangle (Wine screen coordinates) of the focused window
 * so that the desktop process can position the native candidate window. */
void macdrv_virtual_desktop_publish_caret(HWND hwnd, const RECT *rect)
{
    HWND desktop, root;

    if (!rect || !(desktop = NtUserGetDesktopWindow()) || !is_virtual_desktop_window(desktop))
        return;
    if (!hwnd || !(root = NtUserGetAncestor(hwnd, GA_ROOT)) || root == desktop) return;
    if (NtUserGetAncestor(root, GA_PARENT) != desktop) return;

    NtUserSetProp(desktop, vd_ime_propW[VD_IME_PROP_CARET_HWND], (HANDLE)(ULONG_PTR)root);
    NtUserSetProp(desktop, vd_ime_propW[VD_IME_PROP_CARET_LEFT], (HANDLE)(ULONG_PTR)(ULONG)rect->left);
    NtUserSetProp(desktop, vd_ime_propW[VD_IME_PROP_CARET_TOP], (HANDLE)(ULONG_PTR)(ULONG)rect->top);
    NtUserSetProp(desktop, vd_ime_propW[VD_IME_PROP_CARET_RIGHT], (HANDLE)(ULONG_PTR)(ULONG)rect->right);
    NtUserSetProp(desktop, vd_ime_propW[VD_IME_PROP_CARET_BOTTOM], (HANDLE)(ULONG_PTR)(ULONG)rect->bottom);

    TRACE_(imm)("published caret for hwnd %p: %s\n", root, wine_dbgstr_rect(rect));
}

static BOOL query_focus_caret(RECT *rect)
{
    GUITHREADINFO info;
    HWND hwnd;

    info.cbSize = sizeof(info);
    if (!NtUserGetGUIThreadInfo(0, &info) || !(hwnd = info.hwndCaret)) return FALSE;
    if (!is_virtual_desktop_child(hwnd)) return FALSE;

    *rect = info.rcCaret;
    /* rcCaret is client-relative in the window DPI; convert it to Wine screen
     * coordinates the same way the default IME path did. */
    NtUserMapWindowPoints(hwnd, 0, (POINT *)rect, 2, NtUserGetDpiForWindow(hwnd));
    NtUserLogicalToPerMonitorDPIPhysicalPoint(hwnd, (POINT *)&rect->left);
    NtUserLogicalToPerMonitorDPIPhysicalPoint(hwnd, (POINT *)&rect->right);
    if (rect->right <= rect->left) rect->right = rect->left + 1;
    if (rect->bottom <= rect->top) rect->bottom = rect->top + 1;
    return TRUE;
}

/* Refresh the caret cache used by the Cocoa main thread.  Runs in the Win32
 * thread, which is allowed to read the published properties. */
static void vd_ime_cache_caret(HWND focus)
{
    HWND desktop, published;
    RECT guest;

    vd_ime_caret_valid = FALSE;
    if (!focus || !(desktop = NtUserGetDesktopWindow())) return;

    published = (HWND)(ULONG_PTR)NtUserGetProp(desktop, vd_ime_propW[VD_IME_PROP_CARET_HWND]);
    if (published && (published == focus || NtUserGetAncestor(focus, GA_ROOT) == published))
    {
        SetRect(&guest,
                (LONG)(ULONG_PTR)NtUserGetProp(desktop, vd_ime_propW[VD_IME_PROP_CARET_LEFT]),
                (LONG)(ULONG_PTR)NtUserGetProp(desktop, vd_ime_propW[VD_IME_PROP_CARET_TOP]),
                (LONG)(ULONG_PTR)NtUserGetProp(desktop, vd_ime_propW[VD_IME_PROP_CARET_RIGHT]),
                (LONG)(ULONG_PTR)NtUserGetProp(desktop, vd_ime_propW[VD_IME_PROP_CARET_BOTTOM]));
    }
    else if (!query_focus_caret(&guest))
        return;

    if (guest.right <= guest.left) guest.right = guest.left + 1;
    if (guest.bottom <= guest.top) guest.bottom = guest.top + 1;
    vd_ime_caret_guest = guest;
    vd_ime_caret_valid = TRUE;
}

static void vd_ime_cancel_composition(void)
{
    HWND target = vd_ime_composition_target;

    if (!target) return;
    vd_ime_composition_target = 0;
    vd_ime_publish_text(target, NULL, FALSE, 0, 0);
    macdrv_reset_virtual_desktop_ime();
    TRACE_(imm)("cancelled composition for hwnd %p\n", target);
}

/* Called from the Win32 thread when a key press was received for the virtual
 * desktop window.  Runs the native input method through the Cocoa main thread
 * and forwards the resulting text to the focused child.  Returns TRUE when the
 * input method consumed the key, so it must not be forwarded as a raw key. */
BOOL macdrv_virtual_desktop_ime_process_key(unsigned int keycode, unsigned int modifiers)
{
    HWND focus = vd_ime_focus();
    BOOL using_ime, enabled, consumed;

    if (vd_ime_composition_target && (!focus || vd_ime_composition_target != focus))
        vd_ime_cancel_composition();
    if (!focus) return FALSE;

    using_ime = macdrv_using_input_method();
    enabled = using_ime && vd_ime_enabled(focus);
    TRACE_(imm)("process key: focus %p using_ime %d enabled %d\n", focus, using_ime, enabled);

    if (!enabled)
    {
        if (vd_ime_composition_target) vd_ime_cancel_composition();
        return FALSE;
    }

    vd_ime_cache_caret(focus);
    vd_ime_composition_target = focus;

    pthread_mutex_lock(&vd_ime_pending_mutex);
    vd_ime_pending.valid = FALSE;
    vd_ime_pending.target = focus;
    vd_ime_pending.text_len = 0;
    pthread_mutex_unlock(&vd_ime_pending_mutex);

    consumed = macdrv_ime_process_key((int)keycode, modifiers, 0, NULL);
    TRACE_(imm)("process key: native consumed %d\n", consumed);

    pthread_mutex_lock(&vd_ime_pending_mutex);
    if (vd_ime_pending.valid)
    {
        HWND target = vd_ime_pending.target;
        BOOL complete = vd_ime_pending.complete;
        LONG cursor_begin = vd_ime_pending.cursor_begin;
        LONG cursor_end = vd_ime_pending.cursor_end;
        WCHAR text[VD_IME_TEXT_MAX];

        memcpy(text, vd_ime_pending.text, (vd_ime_pending.text_len + 1) * sizeof(WCHAR));
        vd_ime_pending.valid = FALSE;
        pthread_mutex_unlock(&vd_ime_pending_mutex);
        vd_ime_publish_text(target, text, complete, cursor_begin, cursor_end);
    }
    else
        pthread_mutex_unlock(&vd_ime_pending_mutex);

    if (consumed)
    {
        vd_ime_consumed_keycode = keycode;
        vd_ime_consumed_key_valid = TRUE;
    }
    return consumed;
}

/* Suppress the release of a key whose press the input method consumed, so the
 * game does not see a key up without a matching key down. */
BOOL macdrv_virtual_desktop_ime_release_key(unsigned int keycode)
{
    if (!vd_ime_consumed_key_valid || vd_ime_consumed_keycode != keycode) return FALSE;
    vd_ime_consumed_key_valid = FALSE;
    return TRUE;
}

/* Caret rectangle in Wine screen coordinates for the current composition.
 * Called on the Cocoa main thread; only uses the cached rectangle and the
 * in-process desktop frame, so it makes no Wine calls. */
int macdrv_virtual_desktop_ime_caret(CGRect *rect)
{
    if (!vd_ime_caret_valid) return 0;
    return macdrv_virtual_desktop_host_rect_to_screen(&vd_ime_caret_guest, rect);
}
