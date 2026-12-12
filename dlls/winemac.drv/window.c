/*
 * MACDRV windowing driver
 *
 * Copyright 1993, 1994, 1995, 1996, 2001 Alexandre Julliard
 * Copyright 1993 David Metcalfe
 * Copyright 1995, 1996 Alex Korobka
 * Copyright 2011, 2012, 2013 Ken Thomases for CodeWeavers Inc.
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

#if 0
#pragma makedep unix
#endif

#include "config.h"

#include <IOKit/pwr_mgt/IOPMLib.h>
#include <pthread.h>
#include <unistd.h>
#define GetCurrentThread Mac_GetCurrentThread
#define LoadResource Mac_LoadResource
#include <CoreServices/CoreServices.h>
#undef GetCurrentThread
#undef LoadResource

#include "macdrv.h"
#include "wine/server.h"
#include "vd_layer_host.h"

WINE_DEFAULT_DEBUG_CHANNEL(macdrv);

/* Window property set by explorer on the desktop window of a virtual desktop
 * (see programs/explorer/desktop.c).  It is visible from every process. */
static const WCHAR virtual_desktop_propW[] = {'_','_','w','i','n','e','_','v','i','r','t','u','a','l','_','d','e','s','k','t','o','p',0};
static const WCHAR virtual_desktop_cursor_propW[] = {'_','_','w','i','n','e','_','v','d','_','c','u','r','s','o','r',0};
static const WCHAR virtual_desktop_cursor_state_propW[] = {'_','_','w','i','n','e','_','v','d','_','c','u','r','s','o','r','_','s',0};
/* Generation of the bitmap published in the custom cursor shared section.
 * It is zero when the published cursor is a standard one. */
static const WCHAR virtual_desktop_cursor_custom_propW[] = {'_','_','w','i','n','e','_','v','d','_','c','u','r','s','o','r','_','c','u','s','t','o','m',0};
/* Process which published the current cursor state.  The desktop process
 * uses it to detect a hidden state left behind by a process which died. */
static const WCHAR virtual_desktop_cursor_owner_propW[] = {'_','_','w','i','n','e','_','v','d','_','c','u','r','s','o','r','_','o','w','n','e','r',0};

/* Cross-process geometry of the virtual desktop window.  Only the desktop
 * process owns the Cocoa window, but every process which calls the cursor
 * driver functions needs to convert between guest coordinates and Mac screen
 * coordinates.  The desktop process publishes the mapping as window
 * properties of the desktop window (property values are scalars, so the
 * values are split over several properties):
 *
 *   __wine_vd_x/__wine_vd_y  Wine screen coordinates of guest (0,0)
 *   __wine_vd_scale          screen device pixels per guest pixel, in
 *                            millionths (see VD_MAPPING_SCALE_ONE)
 *   __wine_vd_w/__wine_vd_h  guest desktop size in device pixels
 *
 * and the clip rectangle forwarded from a non-desktop process:
 *
 *   __wine_vd_clip_l/t/r/b   guest clip rectangle
 *   __wine_vd_clip_v         non-zero when the clip rectangle is valid
 *   __wine_vd_clip_s         non-zero once a clip has been published
 */
enum
{
    VD_MAPPING_PROP_X,
    VD_MAPPING_PROP_Y,
    VD_MAPPING_PROP_SCALE,
    VD_MAPPING_PROP_W,
    VD_MAPPING_PROP_H,
};

static const WCHAR vd_mapping_propW[][18] =
{
    {'_','_','w','i','n','e','_','v','d','_','x',0},
    {'_','_','w','i','n','e','_','v','d','_','y',0},
    {'_','_','w','i','n','e','_','v','d','_','s','c','a','l','e',0},
    {'_','_','w','i','n','e','_','v','d','_','w',0},
    {'_','_','w','i','n','e','_','v','d','_','h',0},
};

enum
{
    VD_CLIP_PROP_LEFT,
    VD_CLIP_PROP_TOP,
    VD_CLIP_PROP_RIGHT,
    VD_CLIP_PROP_BOTTOM,
    VD_CLIP_PROP_VALID,
    VD_CLIP_PROP_SET,
};

static const WCHAR vd_clip_propW[][18] =
{
    {'_','_','w','i','n','e','_','v','d','_','c','l','i','p','_','l',0},
    {'_','_','w','i','n','e','_','v','d','_','c','l','i','p','_','t',0},
    {'_','_','w','i','n','e','_','v','d','_','c','l','i','p','_','r',0},
    {'_','_','w','i','n','e','_','v','d','_','c','l','i','p','_','b',0},
    {'_','_','w','i','n','e','_','v','d','_','c','l','i','p','_','v',0},
    {'_','_','w','i','n','e','_','v','d','_','c','l','i','p','_','s',0},
};

#define VD_MAPPING_SCALE_ONE 1000000.0


static BOOL is_virtual_desktop_window(HWND desktop)
{
    return desktop && NtUserGetProp(desktop, virtual_desktop_propW) != 0;
}


static pthread_mutex_t win_data_mutex;
static CFMutableDictionaryRef win_datas;

static unsigned int activate_on_focus_time;

/* Cross-process virtual desktop compositing: the desktop window hosts the
 * CALayerHosts of the child layers registered in the wineserver.  The server
 * posts WM_WINE_DESKTOP_LAYER_CHANGED when the registration list changes; see
 * sync_desktop_layers(). */
static HWND desktop_layer_hwnd;                 /* desktop window the layers are hosted in */
static HWND virtual_desktop_hwnd;               /* desktop window of the virtual desktop, if any */
static uint32_t *hosted_layer_contexts;         /* CAContext ids currently hosted */
static unsigned int *hosted_layer_refreshes;    /* producer layer-tree generation per context */
static unsigned int hosted_layer_count;

/* The virtual desktop window has its Win32 origin at (0,0), independent of
 * where the Cocoa window lives, and a fixed guest resolution.  Its Cocoa
 * frame is therefore not derived from its Win32 rectangle: it is remembered
 * here so that user moves and resizes (and the equal-aspect zoom) survive
 * the many sync_window_position() calls the driver makes.  frame holds a
 * content rectangle in Wine window coordinates, the same convention as
 * macdrv_set_cocoa_window_frame(). */
static CGRect virtual_desktop_frame;
static BOOL virtual_desktop_frame_valid;
static SIZE virtual_desktop_base_size;          /* guest resolution the frame was based on */
static double virtual_desktop_scale = 1.0;      /* content device px / guest px */


/* Re-apply the hosted layers after their container window changed visibility
 * or stacking.  Only the virtual desktop window is of interest here. */
static void desktop_layers_window_changed(HWND hwnd)
{
    if (desktop_layer_hwnd && hwnd == desktop_layer_hwnd)
        macdrv_host_layer_update_all();
}


/***********************************************************************
 *              is_virtual_desktop_child
 *
 * A window is rendered as a layer of the virtual desktop window (instead of
 * getting a Cocoa window of its own) when it is a top-level window of a
 * virtual desktop, i.e. it is a direct child of the desktop window.
 */
static BOOL is_virtual_desktop_child(HWND hwnd)
{
    HWND desktop;

    if (!hwnd || !(desktop = NtUserGetDesktopWindow()) || hwnd == desktop)
        return FALSE;
    if (!is_virtual_desktop_window(desktop)) return FALSE;
    return NtUserGetAncestor(hwnd, GA_PARENT) == desktop;
}


/***********************************************************************
 *              macdrv_is_virtual_desktop / macdrv_is_virtual_desktop_child
 *
 * Internal helpers for the input code: a virtual desktop is detected by
 * the property explorer sets on its desktop window, and a child is a
 * top-level window of that desktop.
 */
BOOL macdrv_is_virtual_desktop(void)
{
    return is_virtual_desktop_window(NtUserGetDesktopWindow());
}

BOOL macdrv_is_virtual_desktop_child(HWND hwnd)
{
    return is_virtual_desktop_child(hwnd);
}

/* TRUE in the process which owns the Cocoa window of the virtual desktop. */
BOOL macdrv_is_virtual_desktop_host(void)
{
    return virtual_desktop_hwnd != 0;
}


/***********************************************************************
 *              virtual desktop coordinate mapping
 *
 * Guest coordinates are Win32 virtual-screen device pixels, with the guest
 * desktop origin at (0,0).  virtual_desktop_frame is the content rectangle
 * of the desktop window in Wine window coordinates: also device pixels,
 * top-left based, but with the window's content origin at frame.origin.
 * The content is uniformly scaled to fit the content view and centered, so
 * with
 *
 *     s = min(frame.width / guest.width, frame.height / guest.height)
 *
 * a guest point maps to Wine screen coordinates as
 *
 *     screen = frame.origin + (frame.size - guest.size * s) / 2 + guest * s
 *            = origin + guest * s
 *
 * and the inverse is guest = (screen - origin) / s.  Wine screen coordinates
 * are top-left based device pixels, the space macdrv_clip_cursor(),
 * macdrv_get_cursor_position() and macdrv_set_cursor_position() use.  s
 * already contains the Retina contentsScale because both the frame and the
 * guest rectangle are device pixels; no extra retina factor may be applied.
 * The Cocoa bottom-left/top-left flip is likewise already handled by
 * -flipRect: and -setFrameFromWine: at the driver boundary: it must not be
 * repeated here or the y axis would be mirrored twice.
 *
 * The desktop process computes the mapping from its own state; other
 * processes read the values published as window properties.  A window move
 * or resize is visible to the other processes only after the desktop process
 * processed the corresponding WINDOW_FRAME_CHANGED event, so a mapping may
 * be one event stale during an interactive resize.
 */
static LONG round_vd_coord(double value)
{
    return value < 0.0 ? (LONG)(value - 0.5) : (LONG)(value + 0.5);
}

static void set_vd_prop(HWND hwnd, const WCHAR *name, LONG value)
{
    NtUserSetProp(hwnd, name, (HANDLE)(ULONG_PTR)(ULONG)value);
}

static LONG get_vd_prop(HWND hwnd, const WCHAR *name)
{
    return (LONG)(ULONG)(ULONG_PTR)NtUserGetProp(hwnd, name);
}

static BOOL compute_virtual_desktop_mapping(POINT *origin, double *scale, SIZE *guest)
{
    double s = virtual_desktop_scale;
    double x, y;

    if (!virtual_desktop_frame_valid) return FALSE;
    if (virtual_desktop_base_size.cx < 1 || virtual_desktop_base_size.cy < 1) return FALSE;
    if (virtual_desktop_frame.size.width < 1.0 || virtual_desktop_frame.size.height < 1.0)
        return FALSE;
    if (s < 0.001) return FALSE;

    x = virtual_desktop_frame.origin.x +
        (virtual_desktop_frame.size.width - virtual_desktop_base_size.cx * s) / 2.0;
    y = virtual_desktop_frame.origin.y +
        (virtual_desktop_frame.size.height - virtual_desktop_base_size.cy * s) / 2.0;

    if (origin)
    {
        origin->x = round_vd_coord(x);
        origin->y = round_vd_coord(y);
    }
    if (scale) *scale = s;
    if (guest) *guest = virtual_desktop_base_size;
    return TRUE;
}

static BOOL load_published_virtual_desktop_mapping(POINT *origin, double *scale, SIZE *guest)
{
    HWND desktop = NtUserGetDesktopWindow();
    LONG scale_q, width, height;

    if (!is_virtual_desktop_window(desktop)) return FALSE;

    scale_q = get_vd_prop(desktop, vd_mapping_propW[VD_MAPPING_PROP_SCALE]);
    width = get_vd_prop(desktop, vd_mapping_propW[VD_MAPPING_PROP_W]);
    height = get_vd_prop(desktop, vd_mapping_propW[VD_MAPPING_PROP_H]);
    if (scale_q <= 0 || width < 1 || height < 1) return FALSE;

    if (origin)
    {
        origin->x = get_vd_prop(desktop, vd_mapping_propW[VD_MAPPING_PROP_X]);
        origin->y = get_vd_prop(desktop, vd_mapping_propW[VD_MAPPING_PROP_Y]);
    }
    if (scale) *scale = (double)scale_q / VD_MAPPING_SCALE_ONE;
    if (guest)
    {
        guest->cx = width;
        guest->cy = height;
    }
    return TRUE;
}

/* Mapping used by this process.  The desktop process has authoritative local
 * state; a process which only hosts a layer of the virtual desktop reads the
 * values published by the desktop process. */
static BOOL get_virtual_desktop_mapping(POINT *origin, double *scale, SIZE *guest)
{
    if (compute_virtual_desktop_mapping(origin, scale, guest)) return TRUE;
    return load_published_virtual_desktop_mapping(origin, scale, guest);
}

BOOL macdrv_get_virtual_desktop_guest_size(SIZE *guest)
{
    return get_virtual_desktop_mapping(NULL, NULL, guest);
}

/* Refresh the values read by the other processes.  Called whenever the
 * window frame, the guest resolution or the content scale changes. */
static void publish_virtual_desktop_mapping(void)
{
    HWND desktop = NtUserGetDesktopWindow();
    POINT origin;
    SIZE guest;
    double scale;

    if (!compute_virtual_desktop_mapping(&origin, &scale, &guest)) return;
    if (!is_virtual_desktop_window(desktop)) return;

    if (getenv("VD_LAYER_DEBUG"))
        fprintf(stderr, "VDTRACE mapping origin=%ld,%ld scale=%.3f guest=%ldx%ld\n",
                (long)origin.x, (long)origin.y, scale, (long)guest.cx, (long)guest.cy);

    set_vd_prop(desktop, vd_mapping_propW[VD_MAPPING_PROP_X], origin.x);
    set_vd_prop(desktop, vd_mapping_propW[VD_MAPPING_PROP_Y], origin.y);
    set_vd_prop(desktop, vd_mapping_propW[VD_MAPPING_PROP_SCALE],
                (LONG)(scale * VD_MAPPING_SCALE_ONE + 0.5));
    set_vd_prop(desktop, vd_mapping_propW[VD_MAPPING_PROP_W], guest.cx);
    set_vd_prop(desktop, vd_mapping_propW[VD_MAPPING_PROP_H], guest.cy);

    /* A clip rectangle is stored in guest coordinates, so an active clip has
     * to be mapped again after the window moved or was resized.  Defer it to
     * the message loop: this runs while the window data is locked, and
     * applying a clip calls back into Cocoa.  This is a no-op when no clip
     * was ever published. */
    if (macdrv_is_virtual_desktop_host() &&
        get_vd_prop(desktop, vd_clip_propW[VD_CLIP_PROP_SET]))
        NtUserPostMessage(desktop, WM_MACDRV_CLIP_CHANGED, 0, 0);
}

BOOL macdrv_virtual_desktop_guest_to_screen(CGPoint guest, CGPoint *screen)
{
    POINT origin;
    double scale;

    if (!get_virtual_desktop_mapping(&origin, &scale, NULL)) return FALSE;
    if (screen)
    {
        screen->x = origin.x + guest.x * scale;
        screen->y = origin.y + guest.y * scale;
    }
    return TRUE;
}

BOOL macdrv_virtual_desktop_screen_to_guest(CGPoint screen, CGPoint *guest)
{
    POINT origin;
    double scale;

    if (!get_virtual_desktop_mapping(&origin, &scale, NULL)) return FALSE;
    if (guest)
    {
        guest->x = (screen.x - origin.x) / scale;
        guest->y = (screen.y - origin.y) / scale;
    }
    return TRUE;
}

BOOL macdrv_virtual_desktop_guest_rect_to_screen(const RECT *guest, CGRect *screen)
{
    POINT origin;
    double scale;

    if (!get_virtual_desktop_mapping(&origin, &scale, NULL)) return FALSE;
    if (screen)
    {
        screen->origin.x = origin.x + guest->left * scale;
        screen->origin.y = origin.y + guest->top * scale;
        screen->size.width = (guest->right - guest->left) * scale;
        screen->size.height = (guest->bottom - guest->top) * scale;
    }
    return TRUE;
}

/* Same conversion, but only using the desktop process' local mapping.  Safe to
 * call from the Cocoa main thread, which must not read window properties (that
 * would be a Wine call from a thread which cannot make one). */
BOOL macdrv_virtual_desktop_host_rect_to_screen(const RECT *guest, CGRect *screen)
{
    POINT origin;
    double scale;

    if (!compute_virtual_desktop_mapping(&origin, &scale, NULL)) return FALSE;
    if (screen)
    {
        screen->origin.x = origin.x + guest->left * scale;
        screen->origin.y = origin.y + guest->top * scale;
        screen->size.width = (guest->right - guest->left) * scale;
        screen->size.height = (guest->bottom - guest->top) * scale;
    }
    return TRUE;
}

BOOL macdrv_virtual_desktop_get_guest_rect(RECT *rect)
{
    SIZE guest;

    if (!get_virtual_desktop_mapping(NULL, NULL, &guest)) return FALSE;
    if (rect) SetRect(rect, 0, 0, guest.cx, guest.cy);
    return TRUE;
}

BOOL macdrv_virtual_desktop_get_content_rect(CGRect *rect)
{
    POINT origin;
    SIZE guest;
    double scale;

    if (!get_virtual_desktop_mapping(&origin, &scale, &guest)) return FALSE;
    if (rect)
    {
        rect->origin.x = origin.x;
        rect->origin.y = origin.y;
        rect->size.width = guest.cx * scale;
        rect->size.height = guest.cy * scale;
    }
    return TRUE;
}

/* Clip rectangles are forwarded from the process which called ClipCursor to
 * the desktop process, which owns the Cocoa window.  A NULL clip resets the
 * clipping.  The rectangle is stored in guest coordinates so the desktop
 * process maps it with fresh geometry. */
void macdrv_store_virtual_desktop_clip(const RECT *clip)
{
    HWND desktop = NtUserGetDesktopWindow();

    if (!is_virtual_desktop_window(desktop)) return;

    if (clip)
    {
        set_vd_prop(desktop, vd_clip_propW[VD_CLIP_PROP_LEFT], clip->left);
        set_vd_prop(desktop, vd_clip_propW[VD_CLIP_PROP_TOP], clip->top);
        set_vd_prop(desktop, vd_clip_propW[VD_CLIP_PROP_RIGHT], clip->right);
        set_vd_prop(desktop, vd_clip_propW[VD_CLIP_PROP_BOTTOM], clip->bottom);
        set_vd_prop(desktop, vd_clip_propW[VD_CLIP_PROP_VALID], 1);
    }
    else
        set_vd_prop(desktop, vd_clip_propW[VD_CLIP_PROP_VALID], 0);

    set_vd_prop(desktop, vd_clip_propW[VD_CLIP_PROP_SET], 1);
}

BOOL macdrv_load_virtual_desktop_clip(RECT *clip, BOOL *valid)
{
    HWND desktop = NtUserGetDesktopWindow();

    if (!is_virtual_desktop_window(desktop)) return FALSE;
    if (!get_vd_prop(desktop, vd_clip_propW[VD_CLIP_PROP_SET])) return FALSE;

    if (clip)
    {
        clip->left = get_vd_prop(desktop, vd_clip_propW[VD_CLIP_PROP_LEFT]);
        clip->top = get_vd_prop(desktop, vd_clip_propW[VD_CLIP_PROP_TOP]);
        clip->right = get_vd_prop(desktop, vd_clip_propW[VD_CLIP_PROP_RIGHT]);
        clip->bottom = get_vd_prop(desktop, vd_clip_propW[VD_CLIP_PROP_BOTTOM]);
    }
    if (valid) *valid = get_vd_prop(desktop, vd_clip_propW[VD_CLIP_PROP_VALID]) != 0;
    return TRUE;
}


/***********************************************************************
 *              virtual desktop cursor propagation
 *
 * The cursor is owned by the Cocoa application, which is the desktop
 * process for a virtual desktop, while the window which wants a cursor
 * may live in another process.  The process which changes the cursor
 * publishes its *desired* state as a property of the desktop window and
 * the desktop process -- the only process which owns a Cocoa window --
 * applies it to its application, where it is actually visible.
 *
 * A single packed property keeps the cursor id, the desired visibility and
 * the capture state consistent, so that the desktop process can never read
 * a mix of two processes' values.  The legacy __wine_vd_cursor property is
 * kept in sync for debugging.
 */
#define VD_CURSOR_STATE_ID_MASK       0xff
#define VD_CURSOR_STATE_VISIBLE       0x100
#define VD_CURSOR_STATE_CAPTURE_SHIFT 9
#define VD_CURSOR_STATE_CAPTURE_MASK  0x600
#define VD_CURSOR_STATE_VALID         0x800

static ULONG_PTR pack_virtual_desktop_cursor(unsigned int id, BOOL visible, unsigned int capture)
{
    ULONG_PTR state = VD_CURSOR_STATE_VALID | (id & VD_CURSOR_STATE_ID_MASK);

    if (visible) state |= VD_CURSOR_STATE_VISIBLE;
    state |= ((ULONG_PTR)capture << VD_CURSOR_STATE_CAPTURE_SHIFT) & VD_CURSOR_STATE_CAPTURE_MASK;
    return state;
}

void macdrv_publish_virtual_desktop_cursor(unsigned int id, BOOL visible,
                                           unsigned int capture, unsigned int custom_generation)
{
    HWND desktop = NtUserGetDesktopWindow();
    ULONG_PTR state;

    if (!is_virtual_desktop_window(desktop)) return;

    macdrv_lock_virtual_desktop_cursor_state();

    /* An internal size/move capture is released by the server without the
     * driver's SetCapture(0) being called, so the next publisher reports
     * NONE.  Turn that into an explicit RELEASED state: otherwise the
     * desktop process keeps the capture anchor from the drag and pins the
     * resize cursor (or hidden state) forever. */
    {
        ULONG_PTR prev = (ULONG_PTR)NtUserGetProp(desktop, virtual_desktop_cursor_state_propW);
        unsigned int prev_capture = (prev & VD_CURSOR_STATE_CAPTURE_MASK) >> VD_CURSOR_STATE_CAPTURE_SHIFT;

        if (capture == VD_CURSOR_CAPTURE_NONE && prev_capture == VD_CURSOR_CAPTURE_HELD)
            capture = VD_CURSOR_CAPTURE_RELEASED;
    }

    state = pack_virtual_desktop_cursor(id, visible, capture);
    if ((ULONG_PTR)NtUserGetProp(desktop, virtual_desktop_cursor_state_propW) == state &&
        (ULONG_PTR)NtUserGetProp(desktop, virtual_desktop_cursor_custom_propW) == custom_generation)
    {
        macdrv_unlock_virtual_desktop_cursor_state();
        return;
    }

    NtUserSetProp(desktop, virtual_desktop_cursor_state_propW, (HANDLE)state);
    NtUserSetProp(desktop, virtual_desktop_cursor_propW, (HANDLE)(ULONG_PTR)id);
    NtUserSetProp(desktop, virtual_desktop_cursor_custom_propW, (HANDLE)(ULONG_PTR)custom_generation);
    NtUserSetProp(desktop, virtual_desktop_cursor_owner_propW, (HANDLE)(ULONG_PTR)GetCurrentProcessId());
    macdrv_unlock_virtual_desktop_cursor_state();

    TRACE("publishing virtual desktop cursor id %u visible %u capture %u custom %u owner %u\n",
          id, visible, capture, custom_generation, GetCurrentProcessId());
    NtUserPostMessage(desktop, WM_MACDRV_CURSOR_CHANGED, 0, 0);
}

BOOL macdrv_load_virtual_desktop_cursor(unsigned int *id, BOOL *visible,
                                        unsigned int *capture, unsigned int *custom_generation,
                                        unsigned int *owner_pid)
{
    HWND desktop = NtUserGetDesktopWindow();
    ULONG_PTR state;

    if (!is_virtual_desktop_window(desktop)) return FALSE;

    macdrv_lock_virtual_desktop_cursor_state();
    state = (ULONG_PTR)NtUserGetProp(desktop, virtual_desktop_cursor_state_propW);
    if (!(state & VD_CURSOR_STATE_VALID))
    {
        macdrv_unlock_virtual_desktop_cursor_state();
        return FALSE;
    }

    if (id) *id = state & VD_CURSOR_STATE_ID_MASK;
    if (visible) *visible = !!(state & VD_CURSOR_STATE_VISIBLE);
    if (capture) *capture = (state & VD_CURSOR_STATE_CAPTURE_MASK) >> VD_CURSOR_STATE_CAPTURE_SHIFT;
    if (custom_generation)
        *custom_generation = (ULONG_PTR)NtUserGetProp(desktop, virtual_desktop_cursor_custom_propW);
    if (owner_pid)
        *owner_pid = (ULONG_PTR)NtUserGetProp(desktop, virtual_desktop_cursor_owner_propW);
    macdrv_unlock_virtual_desktop_cursor_state();
    return TRUE;
}

unsigned int macdrv_get_virtual_desktop_cursor_id(void)
{
    unsigned int id = 0;

    macdrv_load_virtual_desktop_cursor(&id, NULL, NULL, NULL, NULL);
    return id;
}


/***********************************************************************
 *              get_desktop_layer_z_order
 *
 * Compute a comparable stacking order for a child of the desktop window:
 * the number of sibling windows below it.  Larger values are closer to the
 * viewer.
 */
static unsigned int get_desktop_layer_z_order(HWND hwnd)
{
    HWND win;
    unsigned int z = 0;

    for (win = NtUserGetWindowRelative(hwnd, GW_HWNDNEXT); win;
         win = NtUserGetWindowRelative(win, GW_HWNDNEXT))
        z++;
    return z;
}


/* Drawable surfaces exported from D3DMetal/DXMT are published by a small
 * Wine worker thread.  nextDrawable runs on a Metal presenter thread where
 * calling into the wineserver is not safe, and the Cocoa main run loop may be
 * busy while the application renders. */
static struct list drawable_publish_list = LIST_INIT(drawable_publish_list);
static pthread_mutex_t drawable_publish_mutex = PTHREAD_MUTEX_INITIALIZER;
static int drawable_publish_thread_started;
/* TRUE once the worker below runs in this process.  A 32-bit (wow64) process
 * cannot start it (the entry point would be truncated), so there the window
 * owner thread publishes from macdrv_client_surface_present() instead.  Only
 * one of the two paths may publish a frame; the atomic pending flag in
 * macdrv_client_surface_publish_drawable() guarantees that. */
static int drawable_publish_worker;

static void CALLBACK drawable_publish_thread_proc(void *arg)
{
    for (;;)
    {
        struct macdrv_client_surface *iter, *surface = NULL;

        usleep(4000);

        pthread_mutex_lock(&drawable_publish_mutex);
        LIST_FOR_EACH_ENTRY(iter, &drawable_publish_list, struct macdrv_client_surface, poll_entry)
        {
            if (__atomic_load_n(&iter->drawable_surface_pending, __ATOMIC_ACQUIRE))
            {
                surface = iter;
                client_surface_add_ref(&surface->client);
                break;
            }
        }
        pthread_mutex_unlock(&drawable_publish_mutex);

        if (surface)
        {
            /* The pending flag is only raised after WineMetalLayer copied a
             * complete presented drawable into the shared IOSurface, so this
             * publish (which assigns the frame its sequence) can never expose
             * a partially copied image. */
            macdrv_client_surface_publish_drawable(surface);
            client_surface_release(&surface->client);
        }
    }
}

static void drawable_publish_track(struct macdrv_client_surface *surface)
{
    int start_thread;

    pthread_mutex_lock(&drawable_publish_mutex);
    list_add_tail(&drawable_publish_list, &surface->poll_entry);
    start_thread = !drawable_publish_thread_started;
    if (start_thread) drawable_publish_thread_started = 1;
    pthread_mutex_unlock(&drawable_publish_mutex);

    /* The worker makes wineserver calls, so it has to be a Wine thread, but
     * its entry point is code from this unix library.  A 32-bit (wow64)
     * process would truncate that 64-bit pointer when the thread starts and
     * fault on the truncated address, so leave the publishing to
     * macdrv_client_surface_present() there, which runs on the window thread
     * when the swap chain presents. */
    if (start_thread && !NtCurrentTeb()->WowTebOffset)
    {
        HANDLE thread = NULL;

        if (NtCreateThreadEx(&thread, THREAD_ALL_ACCESS, NULL, NtCurrentProcess(),
                             drawable_publish_thread_proc, NULL, 0, 0, 0, 0, NULL) < 0)
        {
            pthread_mutex_lock(&drawable_publish_mutex);
            drawable_publish_thread_started = 0;
            pthread_mutex_unlock(&drawable_publish_mutex);
        }
        else
        {
            NtClose(thread);
            drawable_publish_worker = 1;
        }
    }
}

static void drawable_publish_untrack(struct macdrv_client_surface *surface)
{
    pthread_mutex_lock(&drawable_publish_mutex);
    list_remove(&surface->poll_entry);
    pthread_mutex_unlock(&drawable_publish_mutex);
}

/***********************************************************************
 *              set_desktop_layer
 *
 * Register, update or (with DESKTOP_LAYER_FLAG_REMOVE and a zero context id)
 * remove this window in the wineserver's virtual desktop layer list.
 */
static void set_desktop_layer(HWND hwnd, uint32_t context_id, const RECT *rect,
                              unsigned int z_order, unsigned int flags, unsigned int refresh)
{
    if (getenv("VD_LAYER_DEBUG"))
        fprintf(stderr, "VDTRACE layer hwnd=%p ctx=%u rect=%ld,%ld %ldx%ld\n",
                (void *)hwnd, context_id, rect ? (long)rect->left : 0, rect ? (long)rect->top : 0,
                rect ? (long)(rect->right - rect->left) : 0, rect ? (long)(rect->bottom - rect->top) : 0);

    HWND desktop = NtUserGetDesktopWindow();
    NTSTATUS status = STATUS_SUCCESS;

    if (!desktop || !hwnd) return;

    SERVER_START_REQ(set_desktop_layer)
    {
        req->desktop = wine_server_user_handle(desktop);
        req->child = wine_server_user_handle(hwnd);
        req->context_id = context_id;
        req->rect.left = rect ? rect->left : 0;
        req->rect.top = rect ? rect->top : 0;
        req->rect.right = rect ? rect->right : 0;
        req->rect.bottom = rect ? rect->bottom : 0;
        req->z_order = z_order;
        req->flags = flags;
        req->refresh = refresh;
        status = wine_server_call(req);
    }
    SERVER_END_REQ;

    if (status) WARN("set_desktop_layer desktop %p child %p cid %u flags %#x refresh %u failed status %#x\n",
                     desktop, hwnd, context_id, flags, refresh, (unsigned int)status);
}


/***********************************************************************
 *              set_desktop_layer_surface
 *
 * Publish the IOSurface which currently backs the pixels of a registered
 * virtual desktop layer.  The desktop host looks it up with
 * IOSurfaceLookup() and composites it with Metal.
 *
 * The wineserver owns the host-visible frame sequence: it returns the new
 * sequence in the reply, so both the producer trace and the host see exactly
 * the same, strictly increasing number for every accepted frame.  The value
 * in @surface->seq is the producer's own frame id and only matches damage
 * requests.
 */
static unsigned int set_desktop_layer_surface(HWND hwnd, const struct vd_layer_surface_info *surface)
{
    HWND desktop = NtUserGetDesktopWindow();
    unsigned int seq = 0;
    NTSTATUS status;

    if (!desktop || !hwnd || !surface) return 0;

    SERVER_START_REQ(set_desktop_layer_surface)
    {
        req->desktop = wine_server_user_handle(desktop);
        req->child = wine_server_user_handle(hwnd);
        req->surface_id = surface->surface_id;
        req->surface_width = surface->width;
        req->surface_height = surface->height;
        req->surface_stride = surface->stride;
        req->surface_format = surface->format;
        req->surface_x = surface->dest_x;
        req->surface_y = surface->dest_y;
        req->surface_dest_width = surface->dest_width;
        req->surface_dest_height = surface->dest_height;
        req->surface_opaque = surface->opaque;
        req->surface_seq = surface->seq;
        status = wine_server_call(req);
        if (!status) seq = reply->surface_seq;
    }
    SERVER_END_REQ;

    if (status) WARN("set_desktop_layer_surface desktop %p child %p id %u failed status %#x\n",
                     desktop, hwnd, surface->surface_id, (unsigned int)status);
    return seq;
}


/***********************************************************************
 *              set_desktop_layer_base_surface
 *
 * Publish the full-window base surface which stays below a client drawable.
 * It is a separate server slot: the client drawable keeps owning the layer
 * content while the window owner can still republish the frame (title bar,
 * border) after a geometry change.  A zero surface id clears the base.
 */
static unsigned int set_desktop_layer_base_surface(HWND hwnd,
                                                   const struct vd_layer_surface_info *surface)
{
    HWND desktop = NtUserGetDesktopWindow();
    unsigned int seq = 0;
    NTSTATUS status;

    if (!desktop || !hwnd || !surface) return 0;

    SERVER_START_REQ(set_desktop_layer_base_surface)
    {
        req->desktop = wine_server_user_handle(desktop);
        req->child = wine_server_user_handle(hwnd);
        req->surface_id = surface->surface_id;
        req->surface_width = surface->width;
        req->surface_height = surface->height;
        req->surface_stride = surface->stride;
        req->surface_format = surface->format;
        req->surface_dest_width = surface->dest_width;
        req->surface_dest_height = surface->dest_height;
        req->surface_opaque = surface->opaque;
        req->surface_seq = surface->seq;
        status = wine_server_call(req);
        if (!status) seq = reply->surface_seq;
    }
    SERVER_END_REQ;

    if (status) WARN("set_desktop_layer_base_surface desktop %p child %p id %u failed status %#x\n",
                     desktop, hwnd, surface->surface_id, (unsigned int)status);
    return seq;
}


/* Republish the cached full-window base if a window surface flush produced a
 * newer frame than the one the host currently has.  Used while a D3D/DXMT
 * client drawable owns the layer content (the GDI window surface flush must
 * not replace the drawable, but it is the only source of the frame pixels). */
static void publish_desktop_layer_base(struct macdrv_win_data *data)
{
    struct vd_layer_surface_info surface;
    unsigned int seq;

    if (!data->desktop_layer_registered) return;
    if (!data->desktop_layer_base_surface_id) return;
    if (!data->desktop_layer_base_client_seq) return;
    if (data->desktop_layer_base_published_seq == data->desktop_layer_base_client_seq) return;

    memset(&surface, 0, sizeof(surface));
    surface.surface_id = data->desktop_layer_base_surface_id;
    surface.width = data->desktop_layer_base_width;
    surface.height = data->desktop_layer_base_height;
    surface.stride = data->desktop_layer_base_stride;
    surface.format = data->desktop_layer_base_format;
    surface.dest_width = data->desktop_layer_base_dest_width;
    surface.dest_height = data->desktop_layer_base_dest_height;
    surface.opaque = data->desktop_layer_base_opaque;
    surface.seq = data->desktop_layer_base_client_seq;

    seq = set_desktop_layer_base_surface(data->hwnd, &surface);
    if (!seq) return;

    data->desktop_layer_base_published_seq = data->desktop_layer_base_client_seq;
    if (getenv("VD_TRACE_SURFACE"))
    {
        static unsigned int base_publish_count;

        ++base_publish_count;
        if (base_publish_count < 40 || (base_publish_count % 120) == 0)
            fprintf(stderr, "VDTRACE base publish #%u hwnd=%p surface=%u seq=%u "
                    "tex=%ux%u content=%ux%u\n",
                    base_publish_count, (void *)data->hwnd, surface.surface_id, seq,
                    surface.width, surface.height,
                    surface.dest_width, surface.dest_height);
    }
}


/***********************************************************************
 *              set_desktop_layer_damage
 *
 * Publish the damaged region of the IOSurface which was just registered for
 * a layer.  The surface request is at the 64-byte protocol limit, so the
 * damage travels in its own request; the server ignores it unless it belongs
 * to the current surface sequence of the layer.
 */
static void set_desktop_layer_damage(HWND hwnd, const struct vd_layer_surface_info *surface)
{
    HWND desktop = NtUserGetDesktopWindow();
    NTSTATUS status;

    if (!desktop || !hwnd || !surface) return;

    SERVER_START_REQ(set_desktop_layer_damage)
    {
        req->desktop = wine_server_user_handle(desktop);
        req->child = wine_server_user_handle(hwnd);
        req->surface_id = surface->surface_id;
        req->surface_slot = surface->slot;
        req->surface_seq = surface->damage_seq;
        req->damage_x = surface->dirty_x;
        req->damage_y = surface->dirty_y;
        req->damage_width = surface->dirty_width;
        req->damage_height = surface->dirty_height;
        status = wine_server_call(req);
    }
    SERVER_END_REQ;

    if (status) WARN("set_desktop_layer_damage desktop %p child %p id %u seq %u failed status %#x\n",
                     desktop, hwnd, surface->surface_id, surface->damage_seq, (unsigned int)status);
}

/* Copy the latest drawable information of a client surface into the window
 * data which is sent to the desktop host. */
static void update_data_drawable_surface(struct macdrv_win_data *data,
                                         struct macdrv_client_surface *surface)
{
    data->desktop_layer_surface_id = surface->drawable_surface_id;
    data->desktop_layer_surface_width = surface->drawable_surface_width;
    data->desktop_layer_surface_height = surface->drawable_surface_height;
    data->desktop_layer_surface_stride = surface->drawable_surface_stride;
    data->desktop_layer_surface_format = surface->drawable_surface_format;
    data->desktop_layer_surface_x = 0;
    data->desktop_layer_surface_y = 0;
    data->desktop_layer_surface_dest_width = 0;
    data->desktop_layer_surface_dest_height = 0;
    data->desktop_layer_surface_opaque = 1;
}

/* Called from the D3DMetal/DXMT render thread right after a new drawable has
 * been obtained.  Only records the surface; the drawable publish worker
 * thread turns it into a wineserver request. */
void macdrv_client_surface_set_drawable_surface(void *client_surface, uint32_t surface_id,
                                                unsigned int width, unsigned int height,
                                                unsigned int stride, unsigned int format,
                                                unsigned int copy_serial, uint64_t copy_hash,
                                                uint32_t copy_pixel_tl, uint32_t copy_pixel_center)
{
    struct macdrv_client_surface *surface = client_surface;

    if (!surface || !surface_id) return;
    surface->drawable_surface_id = surface_id;
    surface->drawable_surface_width = width;
    surface->drawable_surface_height = height;
    surface->drawable_surface_stride = stride;
    surface->drawable_surface_format = format;
    surface->drawable_copy_serial = copy_serial;
    surface->drawable_copy_hash = copy_hash;
    surface->drawable_copy_pixel_tl = copy_pixel_tl;
    surface->drawable_copy_pixel_center = copy_pixel_center;
    __atomic_store_n(&surface->drawable_surface_pending, 1, __ATOMIC_RELEASE);
}

/* Fill the layer surface description for a drawable of a client surface.
 * Every field has to be set here: the descriptor is sent to the wineserver and
 * a partially initialised one makes the host draw the client at a garbage
 * position.  The frame id is local to the producer and is only used by the
 * damage request; the host-visible sequence is assigned by the server when the
 * request is accepted (see set_desktop_layer_surface()). */
static void fill_drawable_surface_info(struct macdrv_win_data *data,
                                        struct macdrv_client_surface *surface,
                                        struct vd_layer_surface_info *info)
{
    memset(info, 0, sizeof(*info));
    info->surface_id = surface->drawable_surface_id;
    info->width = surface->drawable_surface_width;
    info->height = surface->drawable_surface_height;
    info->stride = surface->drawable_surface_stride;
    info->format = surface->drawable_surface_format;
    info->dest_x = data->rects.client.left - data->rects.visible.left;
    info->dest_y = data->rects.client.top - data->rects.visible.top;
    info->dest_width = data->rects.client.right - data->rects.client.left;
    info->dest_height = data->rects.client.bottom - data->rects.client.top;
    if (info->dest_width < 1 || info->dest_height < 1)
    {
        /* The window geometry may not have reached this process yet (the
         * swap chain is created very early).  Use the drawable size and let
         * the host place it at the top-left of the layer. */
        info->dest_width = surface->drawable_surface_width;
        info->dest_height = surface->drawable_surface_height;
    }
    if (getenv("VD_TRACE_SURFACE") &&
        (info->dest_width != surface->drawable_surface_width ||
         info->dest_height != surface->drawable_surface_height))
    {
        /* Diagnostic only: a client drawable whose size does not match the
         * destination rectangle.  The host draws the drawable 1:1 from its
         * top-left corner, so a larger drawable is cropped instead of scaled.
         * This prints the producer-side half of that condition. */
        static unsigned int mismatch_count;

        mismatch_count++;
        if (mismatch_count < 40 || (mismatch_count % 60) == 0)
            fprintf(stderr, "VDTRACE drawable mismatch #%u hwnd=%p drawable=%ux%u dest=%d,%d %ux%u\n",
                    mismatch_count, (void *)data->hwnd,
                    surface->drawable_surface_width, surface->drawable_surface_height,
                    info->dest_x, info->dest_y, info->dest_width, info->dest_height);
    }
    info->opaque = 1;
    info->seq = ++data->desktop_layer_surface_client_seq;
}

/* Publish the frame which WineMetalLayer's presented handler copied into the
 * client drawable's shared IOSurface.  The copy runs from the drawable's
 * addPresentedHandler block (i.e. after the application rendered and presented
 * the frame) and completes (waitUntilCompleted) before
 * macdrv_client_surface_set_drawable_surface() raises the pending flag, so a
 * sequence is only ever assigned to a complete image of that same frame.
 *
 * Runs on the drawable publish worker thread, or on the window owner thread
 * for a 32-bit (wow64) process where the worker cannot be started.  The
 * pending flag is claimed atomically, so a frame is published exactly once. */
void macdrv_client_surface_publish_drawable(void *client_surface)
{
    struct macdrv_client_surface *surface = client_surface;
    struct macdrv_win_data *data;
    struct vd_layer_surface_info info;
    unsigned int seq = 0;
    int registered = 0;
    unsigned int copy_serial = 0;
    unsigned long long copy_hash = 0;
    uint32_t copy_pixel_tl = 0, copy_pixel_center = 0;
    uint32_t context_id = 0;
    HWND toplevel;

    if (!surface) return;
    if (!__atomic_exchange_n(&surface->drawable_surface_pending, 0, __ATOMIC_ACQUIRE)) return;
    if (!surface->drawable_surface_id) return;

    toplevel = surface->toplevel;
    if (!toplevel || !(data = get_win_data(toplevel))) return;

    update_data_drawable_surface(data, surface);
    data->desktop_layer_surface_client = TRUE;
    /* The client drawable now covers the layer content, so the host needs the
     * window surface as the base behind it.  The cached frame comes from the
     * window surface flush which painted the current title bar/border. */
    publish_desktop_layer_base(data);

    fill_drawable_surface_info(data, surface, &info);
    data->desktop_layer_surface_opaque = 1;
    data->desktop_layer_surface_x = info.dest_x;
    data->desktop_layer_surface_y = info.dest_y;
    data->desktop_layer_surface_dest_width = info.dest_width;
    data->desktop_layer_surface_dest_height = info.dest_height;
    data->desktop_layer_surface_client_seq = info.seq;
    registered = data->desktop_layer_registered;
    if (registered)
        seq = set_desktop_layer_surface(toplevel, &info);
    if (seq) data->desktop_layer_surface_seq = seq;

    {
        /* Snapshot the diagnostic pairing fields while the window data is
         * still held: the render thread may already be storing the next
         * copy. */
        copy_serial = surface->drawable_copy_serial;
        copy_hash = surface->drawable_copy_hash;
        copy_pixel_tl = surface->drawable_copy_pixel_tl;
        copy_pixel_center = surface->drawable_copy_pixel_center;
        context_id = data->desktop_layer_context;
    }

    release_win_data(data);

    if (seq && getenv("VD_TRACE_SURFACE"))
    {
        static unsigned int publish_count;

        ++publish_count;
        fprintf(stderr, "VDTRACE surface publish #%u ctx=%u hwnd=%p surface=%u client_seq=%u seq=%u "
                "copy=%u hash=%016llx px_tl=%08x px_c=%08x dest=%d,%d %ux%u\n",
                publish_count, context_id, (void *)toplevel, info.surface_id, info.seq, seq,
                copy_serial, (unsigned long long)copy_hash, copy_pixel_tl, copy_pixel_center,
                info.dest_x, info.dest_y, info.dest_width, info.dest_height);
        if ((publish_count % 120) == 0)
            fprintf(stderr, "VDTRACE surface publish-summary #%u seq=%u\n", publish_count, seq);
    }
    else if (!seq && getenv("VD_TRACE_SURFACE"))
    {
        static unsigned int skip_count;

        if ((++skip_count % 120) == 1)
            fprintf(stderr, "VDTRACE surface skip #%u surface=%u registered=%d\n",
                    skip_count, info.surface_id, registered);
    }
}


/***********************************************************************
 *              desktop_layer_is_hostable
 *
 * Only real, visible top-level windows are composited through a layer.
 * Zero-sized, 1x1 and hidden helper windows (IME, systray, tool windows
 * created by the shell) would otherwise get a CAContext and a CALayerHost
 * each, which wastes resources and shows stray content in the desktop.
 */
static BOOL desktop_layer_is_hostable(HWND hwnd, const RECT *visible, BOOL showing)
{
    LONG style = NtUserGetWindowLongW(hwnd, GWL_STYLE);

    if (!showing && (!(style & WS_VISIBLE) || (style & WS_MINIMIZE))) return FALSE;
    if (visible->right - visible->left <= 1) return FALSE;
    if (visible->bottom - visible->top <= 1) return FALSE;
    return TRUE;
}


/***********************************************************************
 *              update_client_surface_registration
 *
 * Keep the per-surface attachment snapshot (used by the main-thread
 * detachment/notification paths, which must not take the window data mutex)
 * in sync with the server registration.
 */
static void update_client_surface_registration(struct macdrv_win_data *data, BOOL registered)
{
    struct macdrv_client_surface *surface;

    LIST_FOR_EACH_ENTRY(surface, &data->client_surfaces, struct macdrv_client_surface, entry)
    {
        surface->desktop_layer_registered = registered;
        if (registered)
        {
            surface->desktop_layer_rect = data->rects.visible;
            surface->desktop_layer_z = get_desktop_layer_z_order(data->hwnd);
        }
    }
}


/***********************************************************************
 *              sync_desktop_layer
 *
 * Push the current geometry and visibility of a virtual desktop child to the
 * wineserver, where the host process picks it up.
 */
static void sync_desktop_layer(struct macdrv_win_data *data)
{
    unsigned int flags = 0;
    RECT rect;

    if (!data->desktop_layer_context) return;

    rect = data->rects.visible;
    if (!desktop_layer_is_hostable(data->hwnd, &rect, FALSE))
    {
        /* Keep the context for a window which is merely hidden, but make
         * sure it is not registered as a layer while it cannot be seen. */
        if (data->desktop_layer_registered)
        {
            TRACE("unregistering layer context %u of hidden window %p\n",
                  data->desktop_layer_context, data->hwnd);
            set_desktop_layer(data->hwnd, 0, NULL, 0, DESKTOP_LAYER_FLAG_REMOVE, 0);
            data->desktop_layer_registered = FALSE;
            update_client_surface_registration(data, FALSE);
        }
        return;
    }

    flags |= DESKTOP_LAYER_FLAG_VISIBLE;

    TRACE("layer context %u child %p desktop %p rect %s z %u flags %#x refresh %u\n",
          data->desktop_layer_context, data->hwnd, NtUserGetDesktopWindow(), wine_dbgstr_rect(&rect),
          get_desktop_layer_z_order(data->hwnd), flags, data->desktop_layer_refresh);

    if (getenv("VD_TRACE_SURFACE"))
        fprintf(stderr, "VDTRACE layer sync hwnd=%p visible=%d,%d %ux%u client=%d,%d %ux%u "
                "surface=%u published_dest=%d,%d %ux%u\n",
                (void *)data->hwnd,
                rect.left, rect.top, (unsigned int)(rect.right - rect.left),
                (unsigned int)(rect.bottom - rect.top),
                data->rects.client.left, data->rects.client.top,
                (unsigned int)(data->rects.client.right - data->rects.client.left),
                (unsigned int)(data->rects.client.bottom - data->rects.client.top),
                data->desktop_layer_surface_id,
                data->desktop_layer_surface_x, data->desktop_layer_surface_y,
                data->desktop_layer_surface_dest_width, data->desktop_layer_surface_dest_height);

    set_desktop_layer(data->hwnd, data->desktop_layer_context, &rect,
                      get_desktop_layer_z_order(data->hwnd), flags, data->desktop_layer_refresh);
    data->desktop_layer_registered = TRUE;
    update_client_surface_registration(data, TRUE);
    if (data->desktop_layer_surface_id)
    {
        struct vd_layer_surface_info surface;

        memset(&surface, 0, sizeof(surface));
        surface.surface_id = data->desktop_layer_surface_id;
        surface.width = data->desktop_layer_surface_width;
        surface.height = data->desktop_layer_surface_height;
        surface.stride = data->desktop_layer_surface_stride;
        surface.format = data->desktop_layer_surface_format;
        surface.dest_x = data->desktop_layer_surface_x;
        surface.dest_y = data->desktop_layer_surface_y;
        surface.dest_width = data->desktop_layer_surface_dest_width;
        surface.dest_height = data->desktop_layer_surface_dest_height;
        surface.opaque = data->desktop_layer_surface_opaque;
        surface.seq = data->desktop_layer_surface_client_seq;
        /* A fresh registration has no valid damage: the host must treat the
         * whole surface as changed.  The server assigns this publish a new
         * host sequence, so the host commits the frame even when the pixels
         * are the same as before the layer was re-registered. */
        data->desktop_layer_surface_seq = set_desktop_layer_surface(data->hwnd, &surface);
    }
}


/***********************************************************************
 *              macdrv_set_desktop_layer_surface
 *
 * Called by the window surface flush path after a frame has been written into
 * the layer's shared IOSurface.  Updates the registration so that the desktop
 * host picks up the new surface id.
 */
void macdrv_set_desktop_layer_surface(HWND hwnd, const struct vd_layer_surface_info *surface)
{
    struct macdrv_win_data *data;

    if (!surface || !surface->surface_id) return;
    if (!(data = get_win_data(hwnd))) return;

    /* The window surface flush is the only source of the full-window frame
     * (title bar, border, GDI-painted parts).  Cache it first: when a
     * D3D/DXMT drawable owns the layer content this is the base the host
     * draws behind the client drawable, and it must follow a geometry change
     * even though the flush itself may not replace the drawable. */
    data->desktop_layer_base_surface_id = surface->surface_id;
    data->desktop_layer_base_width = surface->width;
    data->desktop_layer_base_height = surface->height;
    data->desktop_layer_base_stride = surface->stride;
    data->desktop_layer_base_format = surface->format;
    data->desktop_layer_base_dest_width = surface->dest_width;
    data->desktop_layer_base_dest_height = surface->dest_height;
    data->desktop_layer_base_opaque = surface->opaque;
    /* The window surface itself is recreated on a resize and restarts its own
     * frame counter, so the base needs a per-window counter: otherwise a new
     * surface with the same frame id as the last published base would be
     * considered a duplicate and the new title bar would never be sent. */
    data->desktop_layer_base_client_seq++;

    /* The D3D/DXMT drawable is a later, complete image of the window; do not
     * let a GDI surface flush overwrite it with the empty client area. */
    if (data->desktop_layer_surface_client)
    {
        /* The client drawable stays the layer content; only republish the
         * frame so the host can redraw the title bar at the new geometry. */
        publish_desktop_layer_base(data);
        release_win_data(data);
        return;
    }

    if (data->desktop_layer_surface_id == surface->surface_id &&
        data->desktop_layer_surface_width == surface->width &&
        data->desktop_layer_surface_height == surface->height &&
        data->desktop_layer_surface_stride == surface->stride &&
        data->desktop_layer_surface_format == surface->format &&
        data->desktop_layer_surface_x == surface->dest_x &&
        data->desktop_layer_surface_y == surface->dest_y &&
        data->desktop_layer_surface_dest_width == surface->dest_width &&
        data->desktop_layer_surface_dest_height == surface->dest_height &&
        data->desktop_layer_surface_opaque == surface->opaque &&
        data->desktop_layer_surface_client_seq == surface->seq)
    {
        release_win_data(data);
        return;
    }

    data->desktop_layer_surface_id = surface->surface_id;
    data->desktop_layer_surface_width = surface->width;
    data->desktop_layer_surface_height = surface->height;
    data->desktop_layer_surface_stride = surface->stride;
    data->desktop_layer_surface_format = surface->format;
    data->desktop_layer_surface_x = surface->dest_x;
    data->desktop_layer_surface_y = surface->dest_y;
    data->desktop_layer_surface_dest_width = surface->dest_width;
    data->desktop_layer_surface_dest_height = surface->dest_height;
    data->desktop_layer_surface_opaque = surface->opaque;
    data->desktop_layer_surface_client_seq = surface->seq;

    if (data->desktop_layer_registered)
    {
        unsigned int seq = set_desktop_layer_surface(hwnd, surface);

        if (seq) data->desktop_layer_surface_seq = seq;
    }

    release_win_data(data);
}

/***********************************************************************
 *              macdrv_set_desktop_layer_damage
 *
 * Called by the window surface flush path right after
 * macdrv_set_desktop_layer_surface() when only a rectangle of the surface was
 * uploaded.  The server stores the damage next to the layer registration and
 * the desktop host applies it to its texture.  The request is skipped when the
 * frame is not the registered surface (the D3D/DXMT drawable replaced it) or
 * the layer is currently not hosted; the host then treats the whole surface as
 * changed, which is always correct.
 */
void macdrv_set_desktop_layer_damage(HWND hwnd, const struct vd_layer_surface_info *surface)
{
    struct macdrv_win_data *data;

    if (!surface || !surface->surface_id || !surface->damage_seq) return;
    if (!surface->dirty_width || !surface->dirty_height) return;
    if (!(data = get_win_data(hwnd))) return;

    if (data->desktop_layer_surface_client ||
        !data->desktop_layer_registered ||
        data->desktop_layer_surface_id != surface->surface_id ||
        data->desktop_layer_surface_client_seq != surface->seq)
    {
        release_win_data(data);
        return;
    }

    set_desktop_layer_damage(hwnd, surface);
    release_win_data(data);
}

/***********************************************************************
 *              client_surface_toplevel
 *
 * Return the toplevel window of a client surface, or 0 if the window is gone.
 */
static HWND client_surface_toplevel(struct macdrv_client_surface *surface)
{
    if (!surface->client.hwnd) return 0;
    return NtUserGetAncestor(surface->client.hwnd, GA_ROOT);
}


/***********************************************************************
 *              track_client_surface
 *
 * Link a newly created client surface into the per-toplevel surface list so
 * that the virtual desktop layer code can attach it (and its Metal layer)
 * without depending on the D3DMetal shim.
 */
static void track_client_surface(struct macdrv_client_surface *surface)
{
    HWND toplevel = client_surface_toplevel(surface);
    struct macdrv_win_data *data;

    if (!toplevel || !(data = get_win_data(toplevel))) return;
    if (!surface->tracked_data)
    {
        list_add_tail(&data->client_surfaces, &surface->entry);
        surface->tracked_data = data;
    }
    release_win_data(data);
}


/***********************************************************************
 *              untrack_client_surface
 *
 * Unlink a client surface from its toplevel.  Called from the surface's
 * detach callback and when the toplevel window is destroyed.
 */
static void untrack_client_surface(struct macdrv_client_surface *surface)
{
    if (!surface->tracked_data) return;
    list_remove(&surface->entry);
    surface->tracked_data = NULL;
}


/***********************************************************************
 *              client_surface_layer_frame
 *
 * Compute the client surface's frame inside the CAContext root layer.  The
 * context root uses points (its bounds are the window size divided by the
 * contents scale) and a bottom-left origin, while Win32 rectangles are in
 * device pixels with a top-left origin.
 */
static BOOL client_surface_layer_frame(struct macdrv_client_surface *surface,
                                       struct macdrv_win_data *data,
                                       CGRect *frame, double *scale, BOOL *visible)
{
    HWND hwnd = surface->client.hwnd, toplevel;
    RECT rect;
    int context_height, width, height;

    if (!surface->cocoa_view || !data->desktop_layer_context) return FALSE;

    toplevel = client_surface_toplevel(surface);
    if (toplevel != data->hwnd) return FALSE;

    NtUserGetClientRect(hwnd, &rect, NtUserGetWinMonitorDpi(hwnd, MDT_RAW_DPI));
    NtUserMapWindowPoints(hwnd, toplevel, (POINT *)&rect, 2, NtUserGetWinMonitorDpi(toplevel, MDT_RAW_DPI));
    OffsetRect(&rect, data->rects.client.left - data->rects.visible.left,
                     data->rects.client.top - data->rects.visible.top);

    width = rect.right - rect.left;
    height = rect.bottom - rect.top;
    context_height = data->rects.visible.bottom - data->rects.visible.top;
    if (width < 1 || height < 1 || context_height < 1) return FALSE;

    *scale = retina_on ? 2.0 : 1.0;
    frame->origin.x = rect.left / *scale;
    frame->origin.y = (context_height - rect.bottom) / *scale;
    frame->size.width = width / *scale;
    frame->size.height = height / *scale;

    /* A hidden child HWND must not contribute pixels, but a top-level
     * virtual desktop child is implicitly visible: its whole context is
     * unregistered by sync_desktop_layer() while the window is hidden or
     * minimized. */
    *visible = !!(NtUserGetWindowLongW(hwnd, GWL_STYLE) & WS_VISIBLE);
    return TRUE;
}


/***********************************************************************
 *              attach_client_surface_to_desktop_layer
 *
 * Attach the layer tree of a client surface (the off-screen view which owns
 * the Metal swap chain layer, or the GL/Vulkan drawable) to the CAContext of
 * its virtual desktop child.  Child HWND swap chains are mapped through
 * MapWindowPoints() to their position in the toplevel client area.
 */
static void attach_client_surface_to_desktop_layer(struct macdrv_client_surface *surface,
                                                   struct macdrv_win_data *data, BOOL tree_changed)
{
    CGRect frame;
    double scale;
    BOOL visible, changed;

    if (!surface->cocoa_view || !data->desktop_layer_context) return;

    if (!client_surface_layer_frame(surface, data, &frame, &scale, &visible)) return;

    changed = !surface->desktop_layer_attached ||
              surface->desktop_layer_context != data->desktop_layer_context ||
              !CGRectEqualToRect(surface->desktop_layer_frame, frame) ||
              surface->desktop_layer_scale != scale;

    if (changed || tree_changed)
        TRACE("attaching client surface %p of window %p to layer context %u frame %s scale %.2f%s\n",
              surface, surface->client.hwnd, data->desktop_layer_context,
              wine_dbgstr_cgrect(frame), scale, changed ? "" : " (tree changed)");

    if (!macdrv_attach_client_surface_layer(surface->cocoa_view, data->desktop_layer_context,
                                            frame, scale, visible))
        return;

    surface->desktop_layer_attached = TRUE;
    surface->desktop_layer_context = data->desktop_layer_context;
    surface->desktop_layer_frame = frame;
    surface->desktop_layer_scale = scale;
    surface->desktop_layer_hwnd = data->hwnd;
    surface->desktop_layer_rect = data->rects.visible;
    surface->desktop_layer_z = get_desktop_layer_z_order(data->hwnd);
    surface->desktop_layer_registered = data->desktop_layer_registered;
    if (surface->drawable_surface_id)
    {
        update_data_drawable_surface(data, surface);
        data->desktop_layer_surface_client = TRUE;
    }

    if (changed || tree_changed)
    {
        /* The layer tree (or its geometry) of the hosted context changed.
         * Bump the generation and let the desktop process re-mount the
         * CALayerHost; this is the deterministic replacement for the old
         * "touch the view layer" workaround. */
        data->desktop_layer_refresh++;
        surface->desktop_layer_refresh = data->desktop_layer_refresh;
        if (data->desktop_layer_registered)
            sync_desktop_layer(data);
    }
}


/* Attach every client surface which was created while the window was not
 * hostable yet (or before the layer context existed). */
static void attach_client_surfaces_to_desktop_layer(struct macdrv_win_data *data)
{
    struct macdrv_client_surface *surface;

    LIST_FOR_EACH_ENTRY(surface, &data->client_surfaces, struct macdrv_client_surface, entry)
        attach_client_surface_to_desktop_layer(surface, data, FALSE);
}

static void detach_client_surfaces_from_desktop_layer(struct macdrv_win_data *data)
{
    struct macdrv_client_surface *surface;

    /* No host refresh is needed here: the caller destroys the context. */
    LIST_FOR_EACH_ENTRY(surface, &data->client_surfaces, struct macdrv_client_surface, entry)
    {
        if (!surface->desktop_layer_attached || !surface->cocoa_view) continue;
        macdrv_detach_client_surface_layer(surface->cocoa_view);
        surface->desktop_layer_attached = FALSE;
        surface->desktop_layer_context = 0;
        surface->desktop_layer_registered = FALSE;
    }
}


/***********************************************************************
 *              macdrv_client_surface_layer_changed
 *
 * Called from the window owner thread after a client surface view gained a
 * sublayer which the context root has to expose (the Metal layer created
 * lazily by D3DMetal/DXMT/Vulkan).  Re-attach the view and notify the
 * desktop host deterministically so it re-mounts the CALayerHost and
 * re-reads the whole layer tree.
 *
 * This must not be called from the Cocoa main thread: it sends a wineserver
 * request.  macdrv_view_create_metal_view() calls it after its main-thread
 * block has returned.
 */
void macdrv_client_surface_layer_changed(macdrv_view view)
{
    struct macdrv_client_surface *surface = macdrv_get_view_client_surface(view);
    HWND toplevel;
    struct macdrv_win_data *data;

    if (!surface) return;

    toplevel = client_surface_toplevel(surface);
    if (!toplevel || !(data = get_win_data(toplevel))) return;
    if (data->desktop_layer_context)
        attach_client_surface_to_desktop_layer(surface, data, TRUE);
    release_win_data(data);
}


/***********************************************************************
 *              create_desktop_layer
 *
 * Create the CAContext for a virtual desktop child.  Returns TRUE if the
 * window is a virtual desktop child which must not get a Cocoa window.
 * The context itself is only created once the window is visible and big
 * enough to be composited.
 */
static BOOL create_desktop_layer(struct macdrv_win_data *data, const RECT *visible, BOOL showing)
{
    if (data->desktop_layer_context) return TRUE;
    if (!is_virtual_desktop_child(data->hwnd)) return FALSE;
    if (!desktop_layer_is_hostable(data->hwnd, visible, showing)) return TRUE;

    if (!(data->desktop_layer_context = macdrv_create_virtual_desktop_layer(retina_on ? 2.0 : 1.0)))
    {
        ERR("failed to create layer context for window %p\n", data->hwnd);
        return FALSE;
    }

    TRACE("window %p hosted as layer context %u\n", data->hwnd, data->desktop_layer_context);
    /* Client surfaces created while the window was hidden cannot be
     * attached yet; do it now that the context exists. */
    attach_client_surfaces_to_desktop_layer(data);
    /* The window may already have been painted into a surface which was
     * created before the context existed.  Schedule a repaint so that the
     * content is flushed to the new layer. */
    NtUserInvalidateRect(data->hwnd, NULL, FALSE);
    sync_desktop_layer(data);
    return TRUE;
}


/***********************************************************************
 *              destroy_desktop_layer
 *
 * Unregister and destroy the CAContext of a virtual desktop child.
 */
static void destroy_desktop_layer(struct macdrv_win_data *data)
{
    if (!data->desktop_layer_context) return;

    TRACE("removing layer context %u of window %p\n", data->desktop_layer_context, data->hwnd);

    detach_client_surfaces_from_desktop_layer(data);

    if (data->desktop_layer_registered)
        set_desktop_layer(data->hwnd, 0, NULL, 0, DESKTOP_LAYER_FLAG_REMOVE, 0);
    update_client_surface_registration(data, FALSE);
    macdrv_destroy_virtual_desktop_layer(data->desktop_layer_context);
    data->desktop_layer_context = 0;
    data->desktop_layer_registered = FALSE;
    data->desktop_layer_surface_id = 0;
    data->desktop_layer_surface_width = 0;
    data->desktop_layer_surface_height = 0;
    data->desktop_layer_surface_stride = 0;
    data->desktop_layer_surface_format = 0;
    data->desktop_layer_surface_x = 0;
    data->desktop_layer_surface_y = 0;
    data->desktop_layer_surface_dest_width = 0;
    data->desktop_layer_surface_dest_height = 0;
    data->desktop_layer_surface_opaque = 1;
    data->desktop_layer_surface_seq = 0;
    data->desktop_layer_surface_client_seq = 0;
    data->desktop_layer_surface_client = FALSE;
    data->desktop_layer_base_surface_id = 0;
    data->desktop_layer_base_width = 0;
    data->desktop_layer_base_height = 0;
    data->desktop_layer_base_stride = 0;
    data->desktop_layer_base_format = 0;
    data->desktop_layer_base_dest_width = 0;
    data->desktop_layer_base_dest_height = 0;
    data->desktop_layer_base_opaque = 1;
    data->desktop_layer_base_client_seq = 0;
    data->desktop_layer_base_published_seq = 0;
}


/***********************************************************************
 *              get_virtual_desktop_frame
 *
 * The virtual desktop window has its Win32 origin at (0,0) but must be
 * placed on the secondary screen.  Return its Cocoa frame (in Wine window
 * coordinates) centered in the screen's visible area.
 */
static CGRect get_virtual_desktop_frame(const RECT *visible)
{
    CGRect frame = cgrect_from_rect(*visible);
    CGRect screen = macdrv_get_virtual_desktop_screen_rect();

    if (!CGRectIsNull(screen) && !CGRectIsEmpty(screen))
    {
        frame.origin.x = screen.origin.x + (screen.size.width - frame.size.width) / 2;
        frame.origin.y = screen.origin.y + (screen.size.height - frame.size.height) / 2;
    }

    return frame;
}


/***********************************************************************
 *              update_virtual_desktop_geometry
 *
 * Remember the guest resolution the remembered frame corresponds to and
 * derive the content scale factor used by the layer host and the input
 * code.  A change of guest resolution (a desktop resize) discards the
 * remembered frame so the window is re-centered at the new size.
 */
static void update_virtual_desktop_geometry(struct macdrv_win_data *data,
                                            const struct window_rects *rects)
{
    SIZE size = { rects->visible.right - rects->visible.left,
                  rects->visible.bottom - rects->visible.top };

    if (size.cx < 1 || size.cy < 1) return;

    if (size.cx != virtual_desktop_base_size.cx || size.cy != virtual_desktop_base_size.cy)
    {
        virtual_desktop_base_size = size;
        virtual_desktop_frame = get_virtual_desktop_frame(&rects->visible);
        virtual_desktop_frame_valid = TRUE;
        /* Keep the Cocoa side in sync so an interactive resize or the green
         * button uses the new aspect ratio. */
        if (data->cocoa_window)
            macdrv_set_cocoa_window_virtual_desktop_size(data->cocoa_window,
                                                         CGSizeMake(size.cx, size.cy));
    }

    if (virtual_desktop_frame_valid && virtual_desktop_frame.size.width > 0.0 &&
        virtual_desktop_frame.size.height > 0.0 && size.cx > 0 && size.cy > 0)
    {
        double sx = virtual_desktop_frame.size.width / size.cx;
        double sy = virtual_desktop_frame.size.height / size.cy;

        /* The layer host fits the guest content uniformly and centers it;
         * the smaller ratio is the scale it actually uses. */
        virtual_desktop_scale = min(sx, sy);
    }
    else
        virtual_desktop_scale = 1.0;
    if (virtual_desktop_scale < 0.001) virtual_desktop_scale = 0.001;

    macdrv_host_layer_set_desktop_size(CGSizeMake(size.cx, size.cy));
    publish_virtual_desktop_mapping();
}


/***********************************************************************
 *              virtual_desktop_set_frame
 *
 * Record a user-provided (moved/resized/zoomed) frame.  The frame is a
 * content rectangle in Wine window coordinates, as delivered by the
 * WINDOW_FRAME_CHANGED event.
 */
static void virtual_desktop_set_frame(const CGRect *frame)
{
    if (CGRectIsEmpty(*frame)) return;
    if (frame->size.width < 1.0 || frame->size.height < 1.0) return;

    virtual_desktop_frame = *frame;
    virtual_desktop_frame_valid = TRUE;
    if (virtual_desktop_base_size.cx > 0 && virtual_desktop_base_size.cy > 0)
    {
        double sx = frame->size.width / virtual_desktop_base_size.cx;
        double sy = frame->size.height / virtual_desktop_base_size.cy;

        virtual_desktop_scale = min(sx, sy);
    }
    if (virtual_desktop_scale < 0.001) virtual_desktop_scale = 0.001;
    publish_virtual_desktop_mapping();
}


double macdrv_get_virtual_desktop_scale(void)
{
    POINT origin;
    SIZE guest;
    double scale;

    /* A process which does not own the desktop window reads the scale
     * published by the desktop process. */
    if (get_virtual_desktop_mapping(&origin, &scale, &guest)) return scale;
    return virtual_desktop_scale;
}


/* per-monitor DPI aware NtUserSetWindowPos call */
static BOOL set_window_pos(HWND hwnd, HWND after, INT x, INT y, INT cx, INT cy, UINT flags)
{
    UINT context = NtUserSetThreadDpiAwarenessContext(NTUSER_DPI_PER_MONITOR_AWARE_V2);
    BOOL ret = NtUserSetWindowPos(hwnd, after, x, y, cx, cy, flags);
    NtUserSetThreadDpiAwarenessContext(context);
    return ret;
}


static struct macdrv_window_features get_window_features_for_style(DWORD style, DWORD ex_style, BOOL shaped)
{
    struct macdrv_window_features wf = {0};

    if (ex_style & WS_EX_NOACTIVATE) wf.prevents_app_activation = TRUE;

    if ((style & WS_CAPTION) == WS_CAPTION && !(ex_style & WS_EX_LAYERED))
    {
        wf.shadow = TRUE;
        if (!shaped)
        {
            wf.title_bar = TRUE;
            if (style & WS_SYSMENU) wf.close_button = TRUE;
            if (style & WS_MINIMIZEBOX) wf.minimize_button = TRUE;
            if (style & WS_MAXIMIZEBOX) wf.maximize_button = TRUE;
            if (ex_style & WS_EX_TOOLWINDOW) wf.utility = TRUE;
        }
    }
    if (style & WS_THICKFRAME)
    {
        wf.shadow = TRUE;
        if (!shaped) wf.resizable = TRUE;
    }
    else if (ex_style & WS_EX_DLGMODALFRAME) wf.shadow = TRUE;
    else if ((style & (WS_DLGFRAME|WS_BORDER)) == WS_DLGFRAME) wf.shadow = TRUE;

    return wf;
}

/***********************************************************************
 *              get_cocoa_window_features
 */
static struct macdrv_window_features get_cocoa_window_features(struct macdrv_win_data *data, DWORD style, DWORD ex_style)
{
    struct macdrv_window_features wf = {0};

    if (ex_style & WS_EX_NOACTIVATE) wf.prevents_app_activation = TRUE;
    if (data->hwnd && data->hwnd == virtual_desktop_hwnd)
    {
        wf.title_bar = wf.close_button = wf.minimize_button = wf.resizable = wf.shadow = TRUE;
        return wf;
    }
    if (EqualRect(&data->rects.window, &data->rects.visible)) return wf;

    return get_window_features_for_style(style, ex_style, data->shaped);
}


/*******************************************************************
 *              can_window_become_foreground
 *
 * Check if the specified window can become the foreground/key
 * window.
 */
static inline BOOL can_window_become_foreground(HWND hwnd)
{
    LONG style = NtUserGetWindowLongW(hwnd, GWL_STYLE);

    if (!(style & WS_VISIBLE)) return FALSE;
    if ((style & (WS_POPUP|WS_CHILD)) == WS_CHILD) return FALSE;
    if (hwnd == NtUserGetDesktopWindow()) return FALSE;
    return !(style & WS_DISABLED);
}


/***********************************************************************
 *              get_cocoa_window_state
 */
static void get_cocoa_window_state(struct macdrv_win_data *data,
                                   DWORD style, DWORD ex_style,
                                   struct macdrv_window_state* state)
{
    memset(state, 0, sizeof(*state));
    state->disabled = (style & WS_DISABLED) != 0;
    state->no_foreground = !can_window_become_foreground(data->hwnd);
    state->floating = (ex_style & WS_EX_TOPMOST) != 0;
    state->excluded_by_expose = state->excluded_by_cycle =
        (!(ex_style & WS_EX_APPWINDOW) &&
         (NtUserGetWindowRelative(data->hwnd, GW_OWNER) || (ex_style & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE))));
    if (IsRectEmpty(&data->rects.window))
        state->excluded_by_expose = TRUE;
    state->minimized = (style & WS_MINIMIZE) != 0;
    state->minimized_valid = state->minimized != data->minimized;
    state->maximized = (style & WS_MAXIMIZE) != 0;
}


/***********************************************************************
 *              constrain_window_frame
 *
 * Alter a window frame rectangle to fit within a) Cocoa's documented
 * limits, and b) sane sizes, like twice the desktop rect.
 */
static void constrain_window_frame(CGPoint* origin, CGSize* size)
{
    CGRect desktop_rect = macdrv_get_desktop_rect();
    int max_width, max_height;

    max_width = min(32000, 2 * CGRectGetWidth(desktop_rect));
    max_height = min(32000, 2 * CGRectGetHeight(desktop_rect));

    if (origin)
    {
        if (origin->x < -16000) origin->x = -16000;
        if (origin->y < -16000) origin->y = -16000;
        if (origin->x > 16000) origin->x = 16000;
        if (origin->y > 16000) origin->y = 16000;
    }
    if (size)
    {
        if (size->width > max_width) size->width = max_width;
        if (size->height > max_height) size->height = max_height;
    }
}


/***********************************************************************
 *              alloc_win_data
 */
static struct macdrv_win_data *alloc_win_data(HWND hwnd)
{
    struct macdrv_win_data *data;

    if ((data = calloc(1, sizeof(*data))))
    {
        data->hwnd = hwnd;
        list_init(&data->client_surfaces);
        pthread_mutex_lock(&win_data_mutex);
        if (!win_datas)
            win_datas = CFDictionaryCreateMutable(NULL, 0, NULL, NULL);
        CFDictionarySetValue(win_datas, hwnd, data);
    }
    return data;
}


/***********************************************************************
 *              get_win_data
 *
 * Lock and return the data structure associated with a window.
 */
struct macdrv_win_data *get_win_data(HWND hwnd)
{
    struct macdrv_win_data *data;

    if (!hwnd) return NULL;
    pthread_mutex_lock(&win_data_mutex);
    if (win_datas && (data = (struct macdrv_win_data*)CFDictionaryGetValue(win_datas, hwnd)))
        return data;
    pthread_mutex_unlock(&win_data_mutex);
    return NULL;
}


/***********************************************************************
 *              release_win_data
 *
 * Release the data returned by get_win_data.
 */
void release_win_data(struct macdrv_win_data *data)
{
    if (data) pthread_mutex_unlock(&win_data_mutex);
}


/***********************************************************************
 *              macdrv_get_cocoa_window
 *
 * Return the Mac window associated with the full area of a window
 */
macdrv_window macdrv_get_cocoa_window(HWND hwnd, BOOL require_on_screen)
{
    struct macdrv_win_data *data = get_win_data(hwnd);
    macdrv_window ret = NULL;
    if (data && (data->on_screen || !require_on_screen))
        ret = data->cocoa_window;
    release_win_data(data);
    return ret;
}


/***********************************************************************
 *              set_cocoa_window_properties
 *
 * Set the window properties for a Cocoa window based on its Windows
 * properties.
 */
static void set_cocoa_window_properties(struct macdrv_win_data *data)
{
    DWORD style, ex_style;
    HWND owner;
    macdrv_window owner_win;
    struct macdrv_window_features wf;
    struct macdrv_window_state state;

    style = NtUserGetWindowLongW(data->hwnd, GWL_STYLE);
    ex_style = NtUserGetWindowLongW(data->hwnd, GWL_EXSTYLE);

    owner = NtUserGetWindowRelative(data->hwnd, GW_OWNER);
    if (owner)
        owner = NtUserGetAncestor(owner, GA_ROOT);
    owner_win = macdrv_get_cocoa_window(owner, TRUE);
    macdrv_set_cocoa_parent_window(data->cocoa_window, owner_win);

    wf = get_cocoa_window_features(data, style, ex_style);
    macdrv_set_cocoa_window_features(data->cocoa_window, &wf);

    get_cocoa_window_state(data, style, ex_style, &state);
    macdrv_set_cocoa_window_state(data->cocoa_window, &state);
    if (state.minimized_valid)
        data->minimized = state.minimized;
}


/***********************************************************************
 *              sync_window_region
 *
 * Update the window region.
 */
static void sync_window_region(struct macdrv_win_data *data, HRGN win_region)
{
    if (!data->cocoa_window) return;

    if (IsRectEmpty(&data->rects.window))  /* set an empty shape */
    {
        data->shaped = FALSE;
        TRACE("win %p/%p setting empty shape for zero-sized window\n", data->hwnd, data->cocoa_window);
        macdrv_set_window_shape(data->cocoa_window, &CGRectZero, 1);
        return;
    }

    /* use surface shape instead */
    macdrv_set_window_shape(data->cocoa_window, NULL, 0);
}


/***********************************************************************
 *              sync_window_opacity
 */
static void sync_window_opacity(struct macdrv_win_data *data, BYTE alpha,
                                BOOL per_pixel_alpha, DWORD flags)
{
    CGFloat opacity = 1.0;

    if (flags & LWA_ALPHA) opacity = alpha / 255.0;

    TRACE("setting window %p/%p alpha to %g\n", data->hwnd, data->cocoa_window, opacity);
    macdrv_set_window_alpha(data->cocoa_window, opacity);

    if (!data->per_pixel_alpha != !per_pixel_alpha)
    {
        TRACE("setting window %p/%p per-pixel-alpha to %d\n", data->hwnd, data->cocoa_window, per_pixel_alpha);
        macdrv_window_use_per_pixel_alpha(data->cocoa_window, per_pixel_alpha);
        data->per_pixel_alpha = per_pixel_alpha;
    }
}


/***********************************************************************
 *              sync_window_min_max_info
 */
static void sync_window_min_max_info(HWND hwnd)
{
    LONG style = NtUserGetWindowLongW(hwnd, GWL_STYLE);
    LONG exstyle = NtUserGetWindowLongW(hwnd, GWL_EXSTYLE);
    UINT dpi = NtUserGetWinMonitorDpi(hwnd, MDT_RAW_DPI);
    RECT win_rect, primary_monitor_rect;
    MINMAXINFO minmax;
    LONG adjustedStyle;
    INT xinc, yinc;
    WINDOWPLACEMENT wpl;
    HMONITOR monitor;
    struct macdrv_win_data *data;
    BOOL menu;

    TRACE("win %p\n", hwnd);

    if (!macdrv_get_cocoa_window(hwnd, FALSE)) return;

    NtUserGetWindowRect(hwnd, &win_rect, dpi);
    minmax.ptReserved.x = win_rect.left;
    minmax.ptReserved.y = win_rect.top;

    if ((style & WS_CAPTION) == WS_CAPTION)
        adjustedStyle = style & ~WS_BORDER; /* WS_CAPTION = WS_DLGFRAME | WS_BORDER */
    else
        adjustedStyle = style;

    primary_monitor_rect.left = primary_monitor_rect.top = 0;
    primary_monitor_rect.right = NtUserGetSystemMetrics(SM_CXSCREEN);
    primary_monitor_rect.bottom = NtUserGetSystemMetrics(SM_CYSCREEN);
    menu = ((style & WS_POPUP) && NtUserGetWindowLongPtrW(hwnd, GWLP_ID));
    NtUserAdjustWindowRect(&primary_monitor_rect, adjustedStyle, menu, exstyle, dpi);

    xinc = -primary_monitor_rect.left;
    yinc = -primary_monitor_rect.top;

    minmax.ptMaxSize.x = primary_monitor_rect.right - primary_monitor_rect.left;
    minmax.ptMaxSize.y = primary_monitor_rect.bottom - primary_monitor_rect.top;
    minmax.ptMaxPosition.x = -xinc;
    minmax.ptMaxPosition.y = -yinc;
    if (style & (WS_DLGFRAME | WS_BORDER))
    {
        minmax.ptMinTrackSize.x = NtUserGetSystemMetrics(SM_CXMINTRACK);
        minmax.ptMinTrackSize.y = NtUserGetSystemMetrics(SM_CYMINTRACK);
    }
    else
    {
        minmax.ptMinTrackSize.x = 2 * xinc;
        minmax.ptMinTrackSize.y = 2 * yinc;
    }
    minmax.ptMaxTrackSize.x = NtUserGetSystemMetrics(SM_CXMAXTRACK);
    minmax.ptMaxTrackSize.y = NtUserGetSystemMetrics(SM_CYMAXTRACK);

    wpl.length = sizeof(wpl);
    if (NtUserGetWindowPlacement(hwnd, &wpl) && (wpl.ptMaxPosition.x != -1 || wpl.ptMaxPosition.y != -1))
    {
        minmax.ptMaxPosition = wpl.ptMaxPosition;

        /* Convert from GetWindowPlacement's workspace coordinates to screen coordinates. */
        minmax.ptMaxPosition.x -= wpl.rcNormalPosition.left - win_rect.left;
        minmax.ptMaxPosition.y -= wpl.rcNormalPosition.top - win_rect.top;
    }

    TRACE("initial ptMaxSize %s ptMaxPosition %s ptMinTrackSize %s ptMaxTrackSize %s\n", wine_dbgstr_point(&minmax.ptMaxSize),
          wine_dbgstr_point(&minmax.ptMaxPosition), wine_dbgstr_point(&minmax.ptMinTrackSize), wine_dbgstr_point(&minmax.ptMaxTrackSize));

    send_message(hwnd, WM_GETMINMAXINFO, 0, (LPARAM)&minmax);

    TRACE("app's ptMaxSize %s ptMaxPosition %s ptMinTrackSize %s ptMaxTrackSize %s\n", wine_dbgstr_point(&minmax.ptMaxSize),
          wine_dbgstr_point(&minmax.ptMaxPosition), wine_dbgstr_point(&minmax.ptMinTrackSize), wine_dbgstr_point(&minmax.ptMaxTrackSize));

    /* if the app didn't change the values, adapt them for the window's monitor */
    if ((monitor = NtUserMonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY)))
    {
        MONITORINFO mon_info;
        RECT monitor_rect;

        mon_info.cbSize = sizeof(mon_info);
        NtUserGetMonitorInfo(monitor, &mon_info);

        if ((style & WS_MAXIMIZEBOX) && ((style & WS_CAPTION) == WS_CAPTION || !(style & WS_POPUP)))
            monitor_rect = mon_info.rcWork;
        else
            monitor_rect = mon_info.rcMonitor;

        if (minmax.ptMaxSize.x == primary_monitor_rect.right - primary_monitor_rect.left &&
            minmax.ptMaxSize.y == primary_monitor_rect.bottom - primary_monitor_rect.top)
        {
            minmax.ptMaxSize.x = (monitor_rect.right - monitor_rect.left) + 2 * xinc;
            minmax.ptMaxSize.y = (monitor_rect.bottom - monitor_rect.top) + 2 * yinc;
        }
        if (minmax.ptMaxPosition.x == -xinc && minmax.ptMaxPosition.y == -yinc)
        {
            minmax.ptMaxPosition.x = monitor_rect.left - xinc;
            minmax.ptMaxPosition.y = monitor_rect.top - yinc;
        }
    }

    minmax.ptMaxTrackSize.x = max(minmax.ptMaxTrackSize.x, minmax.ptMinTrackSize.x);
    minmax.ptMaxTrackSize.y = max(minmax.ptMaxTrackSize.y, minmax.ptMinTrackSize.y);

    TRACE("adjusted ptMaxSize %s ptMaxPosition %s ptMinTrackSize %s ptMaxTrackSize %s\n", wine_dbgstr_point(&minmax.ptMaxSize),
          wine_dbgstr_point(&minmax.ptMaxPosition), wine_dbgstr_point(&minmax.ptMinTrackSize), wine_dbgstr_point(&minmax.ptMaxTrackSize));

    if ((data = get_win_data(hwnd)) && data->cocoa_window)
    {
        RECT min_rect, max_rect;
        CGSize min_size, max_size;

        SetRect(&min_rect, 0, 0, minmax.ptMinTrackSize.x, minmax.ptMinTrackSize.y);
        min_rect = visible_rect_from_window(&data->rects, min_rect);
        min_size = CGSizeMake(min_rect.right - min_rect.left, min_rect.bottom - min_rect.top);

        if (minmax.ptMaxTrackSize.x == NtUserGetSystemMetrics(SM_CXMAXTRACK) &&
            minmax.ptMaxTrackSize.y == NtUserGetSystemMetrics(SM_CYMAXTRACK))
            max_size = CGSizeMake(CGFLOAT_MAX, CGFLOAT_MAX);
        else
        {
            SetRect(&max_rect, 0, 0, minmax.ptMaxTrackSize.x, minmax.ptMaxTrackSize.y);
            max_rect = visible_rect_from_window(&data->rects, max_rect);
            max_size = CGSizeMake(max_rect.right - max_rect.left, max_rect.bottom - max_rect.top);
        }

        constrain_window_frame(NULL, &max_size);

        TRACE("min_size (%g,%g) max_size (%g,%g)\n", min_size.width, min_size.height, max_size.width, max_size.height);
        macdrv_set_window_min_max_sizes(data->cocoa_window, min_size, max_size);
    }

    release_win_data(data);
}


/**********************************************************************
 *              create_cocoa_window
 *
 * Create the whole Mac window for a given window
 */
static void create_cocoa_window(struct macdrv_win_data *data)
{
    struct macdrv_thread_data *thread_data;
    WCHAR text[1024];
    struct macdrv_window_features wf;
    CGRect frame;
    DWORD style, ex_style;
    HRGN win_rgn;
    COLORREF key;
    BYTE alpha;
    DWORD layered_flags;

    thread_data = macdrv_init_thread_data();

    /* Windows of a virtual desktop are rendered as layers inside the desktop
     * window instead of getting a Cocoa window of their own.  This includes
     * hidden/zero-sized helper windows: they must not get a Cocoa window
     * either, even though they are not composited until they become visible. */
    if (is_virtual_desktop_child(data->hwnd))
    {
        create_desktop_layer(data, &data->rects.visible, FALSE);
        return;
    }

    if ((win_rgn = NtGdiCreateRectRgn(0, 0, 0, 0)) &&
        NtUserGetWindowRgnEx(data->hwnd, win_rgn, 0) == ERROR)
    {
        NtGdiDeleteObjectApp(win_rgn);
        win_rgn = 0;
    }
    data->shaped = (win_rgn != 0);

    style = NtUserGetWindowLongW(data->hwnd, GWL_STYLE);
    ex_style = NtUserGetWindowLongW(data->hwnd, GWL_EXSTYLE);

    wf = get_cocoa_window_features(data, style, ex_style);

    frame = cgrect_from_rect(data->rects.visible);
    constrain_window_frame(&frame.origin, &frame.size);
    if (frame.size.width < 1 || frame.size.height < 1)
        frame.size.width = frame.size.height = 1;

    TRACE("creating %p window %s whole %s client %s\n", data->hwnd, wine_dbgstr_rect(&data->rects.window),
          wine_dbgstr_rect(&data->rects.visible), wine_dbgstr_rect(&data->rects.client));

    data->cocoa_window = macdrv_create_cocoa_window(&wf, frame, data->hwnd, thread_data->queue);
    if (!data->cocoa_window) goto done;

    set_cocoa_window_properties(data);

    /* set the window text */
    if (!NtUserInternalGetWindowText(data->hwnd, text, ARRAY_SIZE(text))) text[0] = 0;
    macdrv_set_cocoa_window_title(data->cocoa_window, text, wcslen(text));

    /* set the window region */
    if (win_rgn || IsRectEmpty(&data->rects.window)) sync_window_region(data, win_rgn);

    /* set the window opacity */
    if (!NtUserGetLayeredWindowAttributes(data->hwnd, &key, &alpha, &layered_flags)) layered_flags = 0;
    sync_window_opacity(data, alpha, FALSE, layered_flags);

done:
    if (win_rgn) NtGdiDeleteObjectApp(win_rgn);
}


/**********************************************************************
 *              destroy_cocoa_window
 *
 * Destroy the whole Mac window for a given window.
 */
static void destroy_cocoa_window(struct macdrv_win_data *data)
{
    if (!data->cocoa_window) return;

    TRACE("win %p Cocoa win %p\n", data->hwnd, data->cocoa_window);

    macdrv_destroy_cocoa_window(data->cocoa_window);
    data->cocoa_window = 0;
    data->on_screen = FALSE;
}


/***********************************************************************
 *              macdrv_create_win_data
 *
 * Create a Mac data window structure for an existing window.
 */
static struct macdrv_win_data *macdrv_create_win_data(HWND hwnd, const struct window_rects *rects)
{
    struct macdrv_win_data *data;
    HWND parent;

    if (NtUserGetWindowThread(hwnd, NULL) != GetCurrentThreadId()) return NULL;

    if (!(parent = NtUserGetAncestor(hwnd, GA_PARENT)))  /* desktop */
    {
        macdrv_init_thread_data();
        return NULL;
    }

    if (!(data = alloc_win_data(hwnd))) return NULL;
    data->rects = *rects;

    if (parent == NtUserGetDesktopWindow())
    {
        create_cocoa_window(data);
        TRACE("win %p/%p window %s whole %s client %s\n",
               hwnd, data->cocoa_window, wine_dbgstr_rect(&data->rects.window),
               wine_dbgstr_rect(&data->rects.visible), wine_dbgstr_rect(&data->rects.client));
    }

    TRACE("win %p/%p window %s whole %s client %s\n",
           hwnd, data->cocoa_window, wine_dbgstr_rect(&data->rects.window),
           wine_dbgstr_rect(&data->rects.visible), wine_dbgstr_rect(&data->rects.client));
    return data;
}


/**********************************************************************
 *              is_owned_by
 */
static BOOL is_owned_by(HWND hwnd, HWND maybe_owner)
{
    while (1)
    {
        HWND hwnd2 = NtUserGetWindowRelative(hwnd, GW_OWNER);
        if (!hwnd2)
            hwnd2 = NtUserGetAncestor(hwnd, GA_ROOT);
        if (!hwnd2 || hwnd2 == hwnd)
            break;
        if (hwnd2 == maybe_owner)
            return TRUE;
        hwnd = hwnd2;
    }

    return FALSE;
}


/**********************************************************************
 *              is_all_the_way_front
 */
static BOOL is_all_the_way_front(HWND hwnd)
{
    BOOL topmost = (NtUserGetWindowLongW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
    HWND prev = hwnd;

    while ((prev = NtUserGetWindowRelative(prev, GW_HWNDPREV)))
    {
        if (!topmost && (NtUserGetWindowLongW(prev, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0)
            return TRUE;
        if (!is_owned_by(prev, hwnd))
            return FALSE;
    }

    return TRUE;
}


/***********************************************************************
 *              set_focus
 */
static void set_focus(HWND hwnd, BOOL raise)
{
    struct macdrv_win_data *data;

    if (!(hwnd = NtUserGetAncestor(hwnd, GA_ROOT))) return;

    if (raise && hwnd == NtUserGetForegroundWindow() && hwnd != NtUserGetDesktopWindow() && !is_all_the_way_front(hwnd))
        NtUserSetWindowPos(hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);

    if (!(data = get_win_data(hwnd))) return;

    if (data->cocoa_window && data->on_screen)
    {
        BOOL activate = activate_on_focus_time && (NtGetTickCount() - activate_on_focus_time < 2000);
        /* Set Mac focus */
        macdrv_give_cocoa_window_focus(data->cocoa_window, activate);
        activate_on_focus_time = 0;
    }

    release_win_data(data);
}

/***********************************************************************
 *              show_window
 */
static void show_window(struct macdrv_win_data *data)
{
    HWND prev = NULL;
    HWND next = NULL;
    macdrv_window prev_window = NULL;
    macdrv_window next_window = NULL;
    BOOL activate = FALSE;
    GUITHREADINFO info;

    /* find window that this one must be after */
    prev = NtUserGetWindowRelative(data->hwnd, GW_HWNDPREV);
    while (prev && !((NtUserGetWindowLongW(prev, GWL_STYLE) & (WS_VISIBLE | WS_MINIMIZE)) == WS_VISIBLE &&
                     (prev_window = macdrv_get_cocoa_window(prev, TRUE))))
        prev = NtUserGetWindowRelative(prev, GW_HWNDPREV);
    if (!prev_window)
    {
        /* find window that this one must be before */
        next = NtUserGetWindowRelative(data->hwnd, GW_HWNDNEXT);
        while (next && !((NtUserGetWindowLongW(next, GWL_STYLE) & (WS_VISIBLE | WS_MINIMIZE)) == WS_VISIBLE &&
                         (next_window = macdrv_get_cocoa_window(next, TRUE))))
            next = NtUserGetWindowRelative(next, GW_HWNDNEXT);
    }

    TRACE("win %p/%p below %p/%p above %p/%p\n",
          data->hwnd, data->cocoa_window, prev, prev_window, next, next_window);

    if (!prev_window)
        activate = activate_on_focus_time && (NtGetTickCount() - activate_on_focus_time < 2000);
    macdrv_order_cocoa_window(data->cocoa_window, prev_window, next_window, activate);
    data->on_screen = TRUE;
    desktop_layers_window_changed(data->hwnd);

    info.cbSize = sizeof(info);
    if (NtUserGetGUIThreadInfo(NtUserGetWindowThread(data->hwnd, NULL), &info) && info.hwndFocus &&
        (data->hwnd == info.hwndFocus || NtUserIsChild(data->hwnd, info.hwndFocus)))
        set_focus(info.hwndFocus, FALSE);
    if (activate)
        activate_on_focus_time = 0;
}


/***********************************************************************
 *              hide_window
 */
static void hide_window(struct macdrv_win_data *data)
{
    TRACE("win %p/%p\n", data->hwnd, data->cocoa_window);

    if (data->cocoa_window)
        macdrv_hide_cocoa_window(data->cocoa_window);
    data->on_screen = FALSE;
    desktop_layers_window_changed(data->hwnd);
}


/***********************************************************************
 *              get_region_data
 *
 * Calls GetRegionData on the given region and converts the rectangle
 * array to CGRect format. The returned buffer must be freed by caller.
 * If hdc_lptodp is not 0, the rectangles are converted through LPtoDP.
 */
RGNDATA *get_region_data(HRGN hrgn, HDC hdc_lptodp)
{
    RGNDATA *data;
    DWORD size;
    int i;
    RECT *rect;
    CGRect *cgrect;

    if (!hrgn || !(size = NtGdiGetRegionData(hrgn, 0, NULL))) return NULL;
    if (sizeof(CGRect) > sizeof(RECT))
    {
        /* add extra size for CGRect array */
        int count = (size - sizeof(RGNDATAHEADER)) / sizeof(RECT);
        size += count * (sizeof(CGRect) - sizeof(RECT));
    }
    if (!(data = malloc(size))) return NULL;
    if (!NtGdiGetRegionData(hrgn, size, data))
    {
        free(data);
        return NULL;
    }

    rect = (RECT *)data->Buffer;
    cgrect = (CGRect *)data->Buffer;
    if (hdc_lptodp)  /* map to device coordinates */
    {
        NtGdiTransformPoints(hdc_lptodp, (POINT *)rect, (POINT *)rect,
                             data->rdh.nCount * 2, NtGdiLPtoDP);
        for (i = 0; i < data->rdh.nCount; i++)
        {
            if (rect[i].right < rect[i].left)
            {
                INT tmp = rect[i].right;
                rect[i].right = rect[i].left;
                rect[i].left = tmp;
            }
            if (rect[i].bottom < rect[i].top)
            {
                INT tmp = rect[i].bottom;
                rect[i].bottom = rect[i].top;
                rect[i].top = tmp;
            }
        }
    }

    if (sizeof(CGRect) > sizeof(RECT))
    {
        /* need to start from the end */
        for (i = data->rdh.nCount-1; i >= 0; i--)
            cgrect[i] = cgrect_from_rect(rect[i]);
    }
    else
    {
        for (i = 0; i < data->rdh.nCount; i++)
            cgrect[i] = cgrect_from_rect(rect[i]);
    }
    return data;
}


/***********************************************************************
 *              sync_window_position
 *
 * Synchronize the Mac window position with the Windows one
 */
static void sync_window_position(struct macdrv_win_data *data, UINT swp_flags, const struct window_rects *old_rects)
{
    CGRect frame = cgrect_from_rect(data->rects.visible);

    if (data->cocoa_window)
    {
        /* data->minimized is only updated after the Cocoa state has been
         * applied.  On the transition itself, do not collapse the Cocoa
         * window to the Win32 minimized rectangle before AppKit runs its
         * miniaturize animation: that would animate from a tiny frame. */
        if (data->minimized || (NtUserGetWindowLongW(data->hwnd, GWL_STYLE) & WS_MINIMIZE))
            return;

        /* The virtual desktop window has its Win32 origin at (0,0) but lives
         * on the Mac screen the user put it on.  Its Cocoa frame is
         * user-controlled (moved, resized, zoomed) and must not be reset to
         * the guest rectangle, or the resize would be undone. */
        if (virtual_desktop_hwnd && data->hwnd == virtual_desktop_hwnd)
        {
            if (!virtual_desktop_frame_valid)
            {
                virtual_desktop_frame = get_virtual_desktop_frame(&data->rects.visible);
                virtual_desktop_frame_valid = TRUE;
            }
            frame = virtual_desktop_frame;
        }

        constrain_window_frame(&frame.origin, &frame.size);
        if (frame.size.width < 1 || frame.size.height < 1)
            frame.size.width = frame.size.height = 1;

        macdrv_set_cocoa_window_frame(data->cocoa_window, &frame);
    }

    if (old_rects &&
        (IsRectEmpty(&old_rects->window) != IsRectEmpty(&data->rects.window) ||
         old_rects->window.left - old_rects->visible.left != data->rects.window.left - data->rects.visible.left ||
         old_rects->window.top - old_rects->visible.top != data->rects.window.top - data->rects.visible.top))
        sync_window_region(data, (HRGN)1);

    TRACE("win %p/%p whole_rect %s frame %s\n", data->hwnd, data->cocoa_window,
          wine_dbgstr_rect(&data->rects.visible), wine_dbgstr_cgrect(frame));

    if (data->cocoa_window && data->on_screen && (!(swp_flags & SWP_NOZORDER) || (swp_flags & SWP_SHOWWINDOW)))
        show_window(data);
}


/**********************************************************************
 *              activate_on_following_focus
 */
void activate_on_following_focus(void)
{
    activate_on_focus_time = NtGetTickCount();
    if (!activate_on_focus_time) activate_on_focus_time = 1;
}


/***********************************************************************
 *              set_app_icon
 */
static void set_app_icon(void)
{
    CFArrayRef images = create_app_icon_images();
    if (images)
    {
        macdrv_set_application_icon(images);
        CFRelease(images);
    }
}


/**********************************************************************
 *		        set_capture_window_for_move
 */
static BOOL set_capture_window_for_move(HWND hwnd)
{
    HWND previous = 0;
    BOOL ret;

    SERVER_START_REQ(set_capture_window)
    {
        req->handle = wine_server_user_handle(hwnd);
        req->flags  = CAPTURE_MOVESIZE;
        if ((ret = !wine_server_call_err(req)))
        {
            previous = wine_server_ptr_handle(reply->previous);
            hwnd = wine_server_ptr_handle(reply->full_handle);
        }
    }
    SERVER_END_REQ;

    if (ret)
    {
        macdrv_SetCapture(hwnd, GUI_INMOVESIZE);

        if (previous && previous != hwnd)
            send_message(previous, WM_CAPTURECHANGED, 0, (LPARAM)hwnd);
    }
    return ret;
}


static HMONITOR monitor_from_point(POINT pt, UINT flags)
{
    RECT rect;

    SetRect(&rect, pt.x, pt.y, pt.x + 1, pt.y + 1);
    return NtUserMonitorFromRect(&rect, flags);
}


/***********************************************************************
 *              move_window
 *
 * Based on user32's WINPOS_SysCommandSizeMove() specialized just for
 * moving top-level windows and enforcing Mac-style constraints like
 * keeping the top of the window within the work area.
 */
static LRESULT move_window(HWND hwnd, WPARAM wparam)
{
    UINT dpi = NtUserGetWinMonitorDpi(hwnd, MDT_DEFAULT);
    MSG msg;
    RECT origRect, movedRect, desktopRect;
    int hittest = (int)(wparam & 0x0f);
    POINT capturePoint;
    LONG style = NtUserGetWindowLongW(hwnd, GWL_STYLE);
    BOOL moved = FALSE;
    DWORD dwPoint = NtUserGetThreadInfo()->message_pos;
    INT captionHeight;
    HMONITOR mon = 0;
    MONITORINFO info;

    if ((style & (WS_MINIMIZE | WS_MAXIMIZE)) || !IsWindowVisible(hwnd)) return -1;
    if (hittest && hittest != HTCAPTION) return -1;

    capturePoint.x = (short)LOWORD(dwPoint);
    capturePoint.y = (short)HIWORD(dwPoint);
    NtUserClipCursor(NULL);

    TRACE("hwnd %p hittest %d, pos %d,%d\n", hwnd, hittest, capturePoint.x, capturePoint.y);

    origRect.left = origRect.right = origRect.top = origRect.bottom = 0;
    if (NtUserAdjustWindowRect(&origRect, style, FALSE, NtUserGetWindowLongW(hwnd, GWL_EXSTYLE), dpi))
        captionHeight = -origRect.top;
    else
        captionHeight = 0;

    NtUserGetWindowRect(hwnd, &origRect, NtUserGetWinMonitorDpi(hwnd, MDT_DEFAULT));
    movedRect = origRect;

    if (!hittest)
    {
        /* Move pointer to the center of the caption */
        RECT rect = origRect;

        /* Note: to be exactly centered we should take the different types
         * of border into account, but it shouldn't make more than a few pixels
         * of difference so let's not bother with that */
        rect.top += NtUserGetSystemMetrics(SM_CYBORDER);
        if (style & WS_SYSMENU)
            rect.left += NtUserGetSystemMetrics(SM_CXSIZE) + 1;
        if (style & WS_MINIMIZEBOX)
            rect.right -= NtUserGetSystemMetrics(SM_CXSIZE) + 1;
        if (style & WS_MAXIMIZEBOX)
            rect.right -= NtUserGetSystemMetrics(SM_CXSIZE) + 1;
        capturePoint.x = (rect.right + rect.left) / 2;
        capturePoint.y = rect.top + NtUserGetSystemMetrics(SM_CYSIZE)/2;

        NtUserSetCursorPos(capturePoint.x, capturePoint.y);
        send_message(hwnd, WM_SETCURSOR, (WPARAM)hwnd, MAKELONG(HTCAPTION, WM_MOUSEMOVE));
    }

    desktopRect = rect_from_cgrect(macdrv_get_desktop_rect());
    mon = monitor_from_point(capturePoint, MONITOR_DEFAULTTONEAREST);
    info.cbSize = sizeof(info);
    if (mon && !NtUserGetMonitorInfo(mon, &info))
        mon = 0;

    /* repaint the window before moving it around */
    NtUserRedrawWindow(hwnd, NULL, 0, RDW_UPDATENOW | RDW_ALLCHILDREN);

    send_message(hwnd, WM_ENTERSIZEMOVE, 0, 0);
    set_capture_window_for_move(hwnd);

    while(1)
    {
        POINT pt;
        int dx = 0, dy = 0;
        HMONITOR newmon;

        if (!NtUserGetMessage(&msg, 0, 0, 0)) break;
        if (NtUserCallMsgFilter(&msg, MSGF_SIZE)) continue;

        /* Exit on button-up, Return, or Esc */
        if (msg.message == WM_LBUTTONUP ||
            (msg.message == WM_KEYDOWN && (msg.wParam == VK_RETURN || msg.wParam == VK_ESCAPE)))
            break;

        if (msg.message != WM_KEYDOWN && msg.message != WM_MOUSEMOVE)
        {
            NtUserTranslateMessage(&msg, 0);
            NtUserDispatchMessage(&msg);
            continue;  /* We are not interested in other messages */
        }

        pt = msg.pt;

        if (msg.message == WM_KEYDOWN) switch(msg.wParam)
        {
        case VK_UP:    pt.y -= 8; break;
        case VK_DOWN:  pt.y += 8; break;
        case VK_LEFT:  pt.x -= 8; break;
        case VK_RIGHT: pt.x += 8; break;
        }

        pt.x = max(pt.x, desktopRect.left);
        pt.x = min(pt.x, desktopRect.right - 1);
        pt.y = max(pt.y, desktopRect.top);
        pt.y = min(pt.y, desktopRect.bottom - 1);

        if ((newmon = monitor_from_point(pt, MONITOR_DEFAULTTONULL)) && newmon != mon)
        {
            if (NtUserGetMonitorInfo(newmon, &info))
                mon = newmon;
            else
                mon = 0;
        }

        if (mon)
        {
            /* wineserver clips the cursor position to the virtual desktop rect but,
               if the display configuration is non-rectangular, that could still
               leave the logical cursor position outside of any display.  The window
               could keep moving as you push the cursor against a display edge, even
               though the visible cursor doesn't keep moving. The following keeps
               the window movement in sync with the visible cursor. */
            pt.x = max(pt.x, info.rcMonitor.left);
            pt.x = min(pt.x, info.rcMonitor.right - 1);
            pt.y = max(pt.y, info.rcMonitor.top);
            pt.y = min(pt.y, info.rcMonitor.bottom - 1);

            /* Assuming that dx will be calculated below as pt.x - capturePoint.x,
               dy will be pt.y - capturePoint.y, and movedRect will be offset by those,
               we want to enforce these constraints:
                    movedRect.left + dx < info.rcWork.right
                    movedRect.right + dx > info.rcWork.left
                    movedRect.top + captionHeight + dy < info.rcWork.bottom
                    movedRect.bottom + dy > info.rcWork.top
                    movedRect.top + dy >= info.rcWork.top
               The first four keep at least one edge barely in the work area.
               The last keeps the top (i.e. the title bar) in the work area.
               The fourth is redundant with the last, so can be ignored.

               Substituting for dx and dy and rearranging gives us...
             */
            pt.x = min(pt.x, info.rcWork.right - 1 + capturePoint.x - movedRect.left);
            pt.x = max(pt.x, info.rcWork.left + 1 + capturePoint.x - movedRect.right);
            pt.y = min(pt.y, info.rcWork.bottom - 1 + capturePoint.y - movedRect.top - captionHeight);
            pt.y = max(pt.y, info.rcWork.top + capturePoint.y - movedRect.top);
        }

        dx = pt.x - capturePoint.x;
        dy = pt.y - capturePoint.y;

        if (dx || dy)
        {
            moved = TRUE;

            if (msg.message == WM_KEYDOWN) NtUserSetCursorPos(pt.x, pt.y);
            else
            {
                OffsetRect(&movedRect, dx, dy);
                capturePoint = pt;

                send_message(hwnd, WM_MOVING, 0, (LPARAM)&movedRect);
                set_window_pos(hwnd, 0, movedRect.left, movedRect.top, 0, 0, SWP_NOACTIVATE | SWP_NOSIZE | SWP_NOZORDER);
            }
        }
    }

    set_capture_window_for_move(0);

    send_message(hwnd, WM_EXITSIZEMOVE, 0, 0);
    send_message(hwnd, WM_SETVISIBLE, TRUE, 0L);

    /* if the move is canceled, restore the previous position */
    if (moved && msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE)
    {
        set_window_pos(hwnd, 0, origRect.left, origRect.top, 0, 0, SWP_NOACTIVATE | SWP_NOSIZE | SWP_NOZORDER);
    }

    return 0;
}


/***********************************************************************
 *              perform_window_command
 */
static void perform_window_command(HWND hwnd, unsigned int style_any, unsigned int style_none, WORD command, WORD hittest)
{
    unsigned int style;

    TRACE("win %p style_any 0x%08x style_none 0x%08x command 0x%04x hittest 0x%04x\n",
          hwnd, style_any, style_none, command, hittest);

    style = NtUserGetWindowLongW(hwnd, GWL_STYLE);
    if ((style_any && !(style & style_any)) || (style & (WS_DISABLED | style_none)))
    {
        TRACE("not changing win %p style 0x%08x\n", hwnd, style);
        return;
    }

    if (get_active_window() != hwnd)
    {
        LRESULT ma = send_message(hwnd, WM_MOUSEACTIVATE, (WPARAM)NtUserGetAncestor(hwnd, GA_ROOT),
                                  MAKELPARAM(hittest, WM_NCLBUTTONDOWN));
        switch (ma)
        {
            case MA_NOACTIVATEANDEAT:
            case MA_ACTIVATEANDEAT:
                TRACE("not changing win %p mouse-activate result %ld\n", hwnd, ma);
                return;
            case MA_NOACTIVATE:
                break;
            case MA_ACTIVATE:
            case 0:
                NtUserSetActiveWindow(hwnd);
                break;
            default:
                WARN("unknown WM_MOUSEACTIVATE code %ld\n", ma);
                break;
        }
    }

    TRACE("changing win %p\n", hwnd);
    NtUserPostMessage(hwnd, WM_SYSCOMMAND, command, 0);
}

static void macdrv_client_surface_destroy(struct client_surface *client)
{
    struct macdrv_client_surface *surface = impl_from_client_surface(client);

    TRACE("%s\n", debugstr_client_surface(client));
    drawable_publish_untrack(surface);

    if (surface->metal_view) macdrv_view_release_metal_view(surface->metal_view);
    if (surface->metal_device) macdrv_release_metal_device(surface->metal_device);
}

static void macdrv_client_surface_detach(struct client_surface *client)
{
    struct macdrv_client_surface *surface = impl_from_client_surface(client);
    struct macdrv_win_data *data;

    TRACE("%s\n", debugstr_client_surface(client));

    if (surface->desktop_layer_attached && surface->cocoa_view)
    {
        macdrv_detach_client_surface_layer(surface->cocoa_view);
        surface->desktop_layer_attached = FALSE;

        /* If the window survives the surface, the host must re-read the
         * context without this layer.  During window teardown the context is
         * destroyed right after this, so the notification is harmless.  Use
         * the attachment snapshot: this may run on the main thread while the
         * window owner waits for it. */
        surface->desktop_layer_refresh++;
        if (surface->desktop_layer_registered && surface->desktop_layer_hwnd)
            set_desktop_layer(surface->desktop_layer_hwnd, surface->desktop_layer_context,
                              &surface->desktop_layer_rect, surface->desktop_layer_z,
                              DESKTOP_LAYER_FLAG_VISIBLE, surface->desktop_layer_refresh);
        surface->desktop_layer_context = 0;
        surface->desktop_layer_registered = FALSE;
    }

    untrack_client_surface(surface);

    if (surface->toplevel)
    {
        if ((data = get_win_data(surface->toplevel)))
        {
            if (data->desktop_layer_surface_id == surface->drawable_surface_id)
            {
                data->desktop_layer_surface_client = FALSE;
                data->desktop_layer_surface_id = 0;
                data->desktop_layer_surface_dest_width = 0;
                data->desktop_layer_surface_dest_height = 0;
            }
            release_win_data(data);
        }
    }

    if (surface->cocoa_view)
    {
        if ((data = get_win_data(client->hwnd)))
        {
            if (data->client_view == surface->cocoa_view)
                data->client_view = NULL;
            release_win_data(data);
        }

        macdrv_dispose_view(surface->cocoa_view);
        surface->cocoa_view = NULL;
    }
}

static void macdrv_client_surface_update(struct client_surface *client)
{
    struct macdrv_client_surface *surface = impl_from_client_surface(client);
    HWND hwnd = client->hwnd, toplevel = NtUserGetAncestor(hwnd, GA_ROOT);
    struct macdrv_win_data *data;
    RECT rect;

    TRACE("%s\n", debugstr_client_surface(client));

    NtUserGetClientRect(hwnd, &rect, NtUserGetWinMonitorDpi(hwnd, MDT_RAW_DPI));
    NtUserMapWindowPoints(hwnd, toplevel, (POINT *)&rect, 2, NtUserGetWinMonitorDpi(toplevel, MDT_RAW_DPI));

    if (!(data = get_win_data(toplevel))) return;
    OffsetRect(&rect, data->rects.client.left - data->rects.visible.left, data->rects.client.top - data->rects.visible.top);
    macdrv_set_view_frame(surface->cocoa_view, cgrect_from_rect(rect));
    macdrv_set_view_superview(surface->cocoa_view, toplevel == hwnd ? NULL : data->client_view, data->cocoa_window, NULL, NULL);
    if (data->desktop_layer_context)
        attach_client_surface_to_desktop_layer(surface, data, FALSE);
    release_win_data(data);
}

static void macdrv_client_surface_present(struct client_surface *client, HDC hdc)
{
    struct macdrv_client_surface *surface = impl_from_client_surface(client);
    struct macdrv_win_data *data, *toplevel_data;
    HWND toplevel = client_surface_toplevel(surface);

    TRACE("%s\n", debugstr_client_surface(client));

    if (!(data = get_win_data(surface->client.hwnd))) return;
    if (data->client_view != surface->cocoa_view)
    {
        if (data->client_view) macdrv_set_view_hidden(data->client_view, TRUE);
        macdrv_set_view_hidden(surface->cocoa_view, FALSE);
        data->client_view = surface->cocoa_view;
    }
    release_win_data(data);

    /* The desktop layer context belongs to the toplevel window, which is not
     * necessarily the HWND the swap chain was created for. */
    if (toplevel && (toplevel_data = get_win_data(toplevel)))
    {
        if (toplevel_data->desktop_layer_context && !surface->desktop_layer_attached)
            attach_client_surface_to_desktop_layer(surface, toplevel_data, FALSE);
        release_win_data(toplevel_data);
    }

    /* The drawable publish worker is the authoritative publisher: it claims
     * the frame after WineMetalLayer completed the copy.  Only a process in
     * which that worker could not be started (32-bit wow64) publishes here;
     * both paths use the same atomic claim, so a frame never gets two
     * sequences. */
    if (!drawable_publish_worker)
        macdrv_client_surface_publish_drawable(surface);
}

static const struct client_surface_funcs macdrv_client_surface_funcs =
{
    .destroy = macdrv_client_surface_destroy,
    .detach = macdrv_client_surface_detach,
    .update = macdrv_client_surface_update,
    .present = macdrv_client_surface_present,
};

struct macdrv_client_surface *macdrv_client_surface_create(HWND hwnd)
{
    HWND toplevel = NtUserGetAncestor(hwnd, GA_ROOT);
    struct macdrv_client_surface *surface;
    RECT rect;

    NtUserGetClientRect(hwnd, &rect, NtUserGetWinMonitorDpi(hwnd, MDT_RAW_DPI));
    NtUserMapWindowPoints(hwnd, toplevel, (POINT *)&rect, 2, NtUserGetWinMonitorDpi(toplevel, MDT_RAW_DPI));

    if (!(surface = client_surface_create(sizeof(*surface), &macdrv_client_surface_funcs, hwnd)))
        return NULL;

    list_init(&surface->entry);
    list_init(&surface->poll_entry);
    surface->toplevel = toplevel;
    surface->cocoa_view = macdrv_create_view(cgrect_from_rect(rect));
    macdrv_set_view_hidden(surface->cocoa_view, TRUE);
    macdrv_set_view_client_surface(surface->cocoa_view, surface);

    track_client_surface(surface);
    drawable_publish_track(surface);
    macdrv_client_surface_update(&surface->client);
    macdrv_client_surface_present(&surface->client, 0);

    /* A virtual desktop child has no Cocoa window.  Make sure its layer
     * context exists now (when the window is already hostable) and attach
     * the client surface to it. */
    if (is_virtual_desktop_child(toplevel))
    {
        struct macdrv_win_data *data;

        if ((data = get_win_data(toplevel)))
        {
            if (!data->desktop_layer_context &&
                desktop_layer_is_hostable(data->hwnd, &data->rects.visible, FALSE))
                create_desktop_layer(data, &data->rects.visible, FALSE);
            attach_client_surface_to_desktop_layer(surface, data, FALSE);
            release_win_data(data);
        }
    }

    return surface;
}

static void create_virtual_desktop_window(HWND hwnd, const struct window_rects *rects)
{
    if (getenv("VD_LAYER_DEBUG"))
        fprintf(stderr, "VDTRACE desktop-create hwnd=%p window=%ld,%ld %ldx%ld visible=%ld,%ld %ldx%ld client=%ld,%ld %ldx%ld\n",
                (void *)hwnd,
                (long)rects->window.left, (long)rects->window.top,
                (long)(rects->window.right - rects->window.left),
                (long)(rects->window.bottom - rects->window.top),
                (long)rects->visible.left, (long)rects->visible.top,
                (long)(rects->visible.right - rects->visible.left),
                (long)(rects->visible.bottom - rects->visible.top),
                (long)rects->client.left, (long)rects->client.top,
                (long)(rects->client.right - rects->client.left),
                (long)(rects->client.bottom - rects->client.top));
    struct macdrv_win_data *data;
    DWORD owner_pid = 0;

    NtUserGetWindowThread( hwnd, &owner_pid );
    if (owner_pid != (DWORD)(ULONG_PTR)NtCurrentTeb()->ClientId.UniqueProcess) return;

    virtual_desktop_hwnd = hwnd;

    data = get_win_data(hwnd);
    if (!data)
    {
        if (!(data = alloc_win_data(hwnd))) return;
        data->rects = *rects;
        create_cocoa_window(data);
        if (data->cocoa_window)
        {
            CGRect frame = get_virtual_desktop_frame(&rects->visible);
            macdrv_set_cocoa_window_virtual_desktop(data->cocoa_window);
            {
                struct macdrv_window_features wf = {.title_bar = 1, .close_button = 1,
                                                    .minimize_button = 1, .maximize_button = 1,
                                                    .resizable = 1, .shadow = 1};
                macdrv_set_cocoa_window_features(data->cocoa_window, &wf);
            }
            virtual_desktop_frame = frame;
            virtual_desktop_frame_valid = TRUE;
            update_virtual_desktop_geometry(data, rects);
            macdrv_set_cocoa_window_frame(data->cocoa_window, &frame);
            macdrv_order_cocoa_window(data->cocoa_window, NULL, NULL, TRUE);
            desktop_layer_hwnd = hwnd;
            macdrv_host_layer_set_window(data->cocoa_window);
        }
    }
    else
    {
        data->rects = *rects;
        /* The minimized window has a tiny Win32 rectangle.  Feeding that to
         * update_virtual_desktop_geometry() would forget the user's desktop
         * frame and base size, so the window would jump back to its default
         * position after deminiaturizing. */
        if (!(NtUserGetWindowLongW(hwnd, GWL_STYLE) & WS_MINIMIZE))
        {
            update_virtual_desktop_geometry(data, rects);
            sync_window_position(data, FALSE, FALSE);
        }
        if (data->cocoa_window && desktop_layer_hwnd != hwnd)
        {
            desktop_layer_hwnd = hwnd;
            macdrv_host_layer_set_window(data->cocoa_window);
        }
    }
    release_win_data(data);
}

/**********************************************************************
 *              SetDesktopWindow   (MACDRV.@)
 */
void macdrv_SetDesktopWindow(HWND hwnd)
{
    static pthread_once_t app_icon_once = PTHREAD_ONCE_INIT;
    unsigned int width, height;

    TRACE("%p\n", hwnd);

    /* retrieve the real size of the desktop */
    SERVER_START_REQ(get_window_rectangles)
    {
        req->handle = wine_server_user_handle(hwnd);
        req->relative = COORDS_CLIENT;
        wine_server_call(req);
        width  = reply->window.right;
        height = reply->window.bottom;
    }
    SERVER_END_REQ;

    if (!width && !height)  /* not initialized yet */
    {
        CGRect rect = macdrv_get_desktop_rect();

        SERVER_START_REQ(set_window_pos)
        {
            req->handle        = wine_server_user_handle(hwnd);
            req->previous      = 0;
            req->swp_flags     = SWP_NOZORDER;
            req->window.left   = CGRectGetMinX(rect);
            req->window.top    = CGRectGetMinY(rect);
            req->window.right  = CGRectGetMaxX(rect);
            req->window.bottom = CGRectGetMaxY(rect);
            req->client        = req->window;
            wine_server_call(req);
        }
        SERVER_END_REQ;
    }

    /* A virtual desktop is a desktop window smaller than the Mac screen.
     * Give it a real Cocoa window (with win data and surface) so it is visible. */
    if (width && height && is_virtual_desktop_window(hwnd))
    {
        RECT rect = {0, 0, width, height};
        struct window_rects rects = {.window = rect, .visible = rect, .client = rect};

        create_virtual_desktop_window(hwnd, &rects);
    }

    pthread_once(&app_icon_once, set_app_icon);
}

#define WM_WINE_NOTIFY_ACTIVITY WM_USER

LRESULT macdrv_DesktopWindowProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg)
    {
    case WM_WINE_NOTIFY_ACTIVITY:
    {
        /* This wakes from display sleep, but doesn't affect the screen saver. */
        static IOPMAssertionID assertion;
        IOPMAssertionDeclareUserActivity(CFSTR("Wine user input"), kIOPMUserActiveLocal, &assertion);

        /* This prevents the screen saver, but doesn't wake from display sleep. */
        /* It's deprecated, but there's no better alternative. */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        UpdateSystemActivity(UsrActivity);
#pragma clang diagnostic pop
        break;
    }
    }
    return NtUserMessageCall(hwnd, msg, wp, lp, 0, NtUserDefWindowProc, FALSE);
}

/***********************************************************************
 *              DestroyWindow   (MACDRV.@)
 */
void macdrv_DestroyWindow(HWND hwnd)
{
    struct macdrv_win_data *data;

    TRACE("%p\n", hwnd);

    if (!(data = get_win_data(hwnd))) return;

    if (hwnd == get_capture()) macdrv_SetCapture(0, 0);
    if (data->drag_event) NtSetEvent(data->drag_event, NULL);

    destroy_cocoa_window(data);
    destroy_desktop_layer(data);

    if (hwnd == virtual_desktop_hwnd)
    {
        macdrv_reset_virtual_desktop_cursor();
        virtual_desktop_hwnd = 0;
        if (desktop_layer_hwnd == hwnd)
        {
            desktop_layer_hwnd = 0;
            macdrv_host_layer_set_window(NULL);
        }
    }

    /* The surfaces may outlive the window data (D3DMetal releases its
     * references from the CFArray below); unlink them first so that a late
     * detach does not touch freed memory. */
    while (!list_empty(&data->client_surfaces))
    {
        struct macdrv_client_surface *surface = LIST_ENTRY(list_head(&data->client_surfaces),
                                                          struct macdrv_client_surface, entry);
        list_remove(&surface->entry);
        surface->tracked_data = NULL;
    }

    if (data->d3dmetal_client_surfaces) CFRelease(data->d3dmetal_client_surfaces);

    CFDictionaryRemoveValue(win_datas, hwnd);
    release_win_data(data);
    free(data);
}


/*****************************************************************
 *              ActivateWindow   (MACDRV.@)
 *
 * Set the Mac active window.
 */
void macdrv_ActivateWindow(HWND hwnd, HWND previous)
{
    struct macdrv_thread_data *thread_data = macdrv_thread_data();

    TRACE("%p\n", hwnd);

    if (!thread_data) return;
    thread_data->dead_key_state = 0;
    set_focus(hwnd, TRUE);
}


/***********************************************************************
 *              SetLayeredWindowAttributes  (MACDRV.@)
 *
 * Set transparency attributes for a layered window.
 */
void macdrv_SetLayeredWindowAttributes(HWND hwnd, COLORREF key, BYTE alpha, DWORD flags)
{
    struct macdrv_win_data *data = get_win_data(hwnd);

    TRACE("hwnd %p key %#08x alpha %#02x flags %x\n", hwnd, key, alpha, flags);

    if (data)
    {
        data->layered = TRUE;
        data->ulw_layered = FALSE;
        if (data->cocoa_window)
        {
            sync_window_opacity(data, alpha, FALSE, flags);
            /* since layered attributes are now set, can now show the window */
            if ((NtUserGetWindowLongW(hwnd, GWL_STYLE) & WS_VISIBLE) && !data->on_screen)
                show_window(data);
        }
        release_win_data(data);
    }
    else
        FIXME("setting layered attributes on window %p of other process not supported\n", hwnd);
}


/*****************************************************************
 *              SetParent   (MACDRV.@)
 */
void macdrv_SetParent(HWND hwnd, HWND parent, HWND old_parent)
{
    struct macdrv_win_data *data;

    TRACE("%p, %p, %p\n", hwnd, parent, old_parent);

    if (parent == old_parent) return;
    if (!(data = get_win_data(hwnd))) return;

    if (parent != NtUserGetDesktopWindow()) /* a child window */
    {
        if (old_parent == NtUserGetDesktopWindow())
        {
            /* destroy the old Mac window or virtual desktop layer */
            destroy_cocoa_window(data);
            destroy_desktop_layer(data);
        }
    }
    else  /* new top level window */
    {
        create_cocoa_window(data);
    }
    release_win_data(data);
}


/***********************************************************************
 *              SetWindowRgn  (MACDRV.@)
 *
 * Assign specified region to window (for non-rectangular windows)
 */
void macdrv_SetWindowRgn(HWND hwnd, HRGN hrgn, BOOL redraw)
{
    struct macdrv_win_data *data;

    TRACE("%p, %p, %d\n", hwnd, hrgn, redraw);

    if ((data = get_win_data(hwnd)))
    {
        sync_window_region(data, hrgn);
        release_win_data(data);
    }
    else
    {
        DWORD procid;

        NtUserGetWindowThread(hwnd, &procid);
        if (procid != GetCurrentProcessId())
            send_message(hwnd, WM_MACDRV_SET_WIN_REGION, 0, 0);
    }
}


/***********************************************************************
 *              SetWindowStyle   (MACDRV.@)
 *
 * Update the state of the Cocoa window to reflect a style change
 */
void macdrv_SetWindowStyle(HWND hwnd, INT offset, STYLESTRUCT *style)
{
    struct macdrv_win_data *data;

    TRACE("hwnd %p offset %d styleOld 0x%08x styleNew 0x%08x\n", hwnd, offset, style->styleOld, style->styleNew);

    if (hwnd == NtUserGetDesktopWindow()) return;
    if (!(data = get_win_data(hwnd))) return;

    if (data->cocoa_window)
    {
        DWORD changed = style->styleNew ^ style->styleOld;

        set_cocoa_window_properties(data);

        if (offset == GWL_EXSTYLE && (changed & WS_EX_LAYERED)) /* changing WS_EX_LAYERED resets attributes */
        {
            data->layered = FALSE;
            data->ulw_layered = FALSE;
            sync_window_opacity(data, 0, FALSE, 0);
        }

        if (offset == GWL_EXSTYLE && (changed & WS_EX_LAYOUTRTL))
            sync_window_region(data, (HRGN)1);
    }

    release_win_data(data);
}


/*****************************************************************
 *              SetWindowText   (MACDRV.@)
 */
void macdrv_SetWindowText(HWND hwnd, LPCWSTR text)
{
    macdrv_window win;

    TRACE("%p, %s\n", hwnd, debugstr_w(text));

    if ((win = macdrv_get_cocoa_window(hwnd, FALSE)))
        macdrv_set_cocoa_window_title(win, text, wcslen(text));
}


/***********************************************************************
 *              ShowWindow   (MACDRV.@)
 */
UINT macdrv_ShowWindow(HWND hwnd, INT cmd, RECT *rect, UINT swp)
{
    struct macdrv_thread_data *thread_data = macdrv_thread_data();
    struct macdrv_win_data *data = get_win_data(hwnd);
    CGRect frame;

    TRACE("win %p/%p cmd %d at %s flags %08x\n",
          hwnd, data ? data->cocoa_window : NULL, cmd, wine_dbgstr_rect(rect), swp);

    if (!data || !data->cocoa_window) goto done;

    /* The virtual desktop window's Cocoa frame has nothing to do with its
     * Win32 rectangle; never resize the guest desktop from it. */
    if (virtual_desktop_hwnd && hwnd == virtual_desktop_hwnd) goto done;

    if (NtUserGetWindowLongW(hwnd, GWL_STYLE) & WS_MINIMIZE)
    {
        if (rect->left != -32000 || rect->top != -32000)
        {
            OffsetRect(rect, -32000 - rect->left, -32000 - rect->top);
            swp &= ~(SWP_NOMOVE | SWP_NOCLIENTMOVE);
        }
        goto done;
    }
    if (!data->on_screen) goto done;

    /* only fetch the new rectangle if the ShowWindow was a result of an external event */

    if (!thread_data->current_event || thread_data->current_event->window != data->cocoa_window)
        goto done;

    if (thread_data->current_event->type != WINDOW_FRAME_CHANGED &&
        thread_data->current_event->type != WINDOW_DID_UNMINIMIZE)
        goto done;

    macdrv_get_cocoa_window_frame(data->cocoa_window, &frame);
    *rect = rect_from_cgrect(frame);
    *rect = window_rect_from_visible(&data->rects, *rect);
    TRACE("rect %s -> %s\n", wine_dbgstr_cgrect(frame), wine_dbgstr_rect(rect));
    swp &= ~(SWP_NOMOVE | SWP_NOCLIENTMOVE | SWP_NOSIZE | SWP_NOCLIENTSIZE);

done:
    release_win_data(data);
    return swp;
}


/***********************************************************************
 *              SysCommand   (MACDRV.@)
 *
 * Perform WM_SYSCOMMAND handling.
 */
LRESULT macdrv_SysCommand(HWND hwnd, WPARAM wparam, LPARAM lparam, const POINT *pos)
{
    struct macdrv_win_data *data;
    LRESULT ret = -1;
    WPARAM command = wparam & 0xfff0;

    TRACE("%p, %x, %lx\n", hwnd, (unsigned)wparam, lparam);

    if (!(data = get_win_data(hwnd))) goto done;
    if (!data->cocoa_window || !data->on_screen) goto done;

    /* prevent a simple ALT press+release from activating the system menu,
       as that can get confusing */
    if (command == SC_KEYMENU && !(WCHAR)lparam &&
        !NtUserGetWindowLongPtrW(hwnd, GWLP_ID) &&
        (NtUserGetWindowLongW(hwnd, GWL_STYLE) & WS_SYSMENU))
    {
        TRACE("ignoring SC_KEYMENU wp %lx lp %lx\n", (unsigned long)wparam, lparam);
        ret = 0;
    }

    if (command == SC_MOVE)
    {
        release_win_data(data);
        return move_window(hwnd, wparam);
    }

done:
    release_win_data(data);
    return ret;
}


/***********************************************************************
 *              UpdateLayeredWindow   (MACDRV.@)
 */
void macdrv_UpdateLayeredWindow(HWND hwnd, BYTE alpha, UINT flags)
{
    struct macdrv_win_data *data;

    if ((data = get_win_data(hwnd)))
    {
        /* Since layered attributes are now set, can now show the window */
        if (data->cocoa_window && !data->on_screen && NtUserGetWindowLongW(hwnd, GWL_STYLE) & WS_VISIBLE)
            show_window(data);

        /* The ULW flags are a superset of the LWA flags. */
        sync_window_opacity(data, alpha, TRUE, flags);
        release_win_data(data);
    }
}


/**********************************************************************
 *              fetch_desktop_layers
 *
 * Ask the wineserver for the layers registered on the desktop window.  When
 * @since_seq still matches the current registration sequence the server skips
 * the list and only reports the totals, so the caller has to check whether it
 * got the whole list.
 */
static BOOL fetch_desktop_layers(HWND hwnd, unsigned int since_seq, struct desktop_layer *layers,
                                 unsigned int capacity, unsigned int *total,
                                 unsigned int *seq, unsigned int *count)
{
    NTSTATUS status;

    *total = *seq = *count = 0;

    SERVER_START_REQ(get_desktop_layers)
    {
        req->desktop = wine_server_user_handle(hwnd);
        req->since_seq = since_seq;
        req->offset = 0;
        req->count = capacity;
        if (capacity) wine_server_set_reply(req, layers, capacity * sizeof(*layers));
        status = wine_server_call(req);
        if (!status)
        {
            *total = reply->total;
            *seq = reply->seq;
            *count = wine_server_reply_size(reply) / sizeof(*layers);
        }
    }
    SERVER_END_REQ;

    if (status) WARN("get_desktop_layers failed status %#x\n", (unsigned int)status);
    return !status;
}


/**********************************************************************
 *              sync_desktop_layers
 *
 * Mirror the layer registrations of the desktop window into vd_layer_host:
 * new context ids are added, known ones updated, and anything the server no
 * longer reports is removed.
 */
static void sync_desktop_layers(HWND hwnd, unsigned int since_seq)
{
    struct desktop_layer local[32];
    struct desktop_layer *layers = local;
    unsigned int total, seq, count, i, j;
    uint32_t *contexts = NULL;
    unsigned int *refreshes = NULL;
    unsigned int context_count = 0;

    if (!fetch_desktop_layers(hwnd, since_seq, local, ARRAY_SIZE(local), &total, &seq, &count))
        return;

    /* Either the list did not fit into the stack buffer, or the server
     * skipped it because the sequence wparam was still current. */
    if (total > count)
    {
        if (!total) layers = NULL;
        else
        {
            if (!(layers = calloc(total, sizeof(*layers)))) return;
            if (!fetch_desktop_layers(hwnd, 0, layers, total, &total, &seq, &count))
            {
                free(layers);
                return;
            }
        }
    }

    if (total && (!(contexts = calloc(total, sizeof(*contexts))) ||
                  !(refreshes = calloc(total, sizeof(*refreshes)))))
    {
        free(contexts);
        if (layers != local) free(layers);
        return;
    }

    for (i = 0; i < count; i++)
    {
        const struct desktop_layer *layer = &layers[i];
        CGRect rect = { { layer->rect.left, layer->rect.top },
                        { layer->rect.right - layer->rect.left,
                          layer->rect.bottom - layer->rect.top } };
        struct vd_layer_surface_info surface = {0};
        struct vd_layer_surface_info base = {0};
        BOOL visible = !!(layer->flags & DESKTOP_LAYER_FLAG_VISIBLE);
        BOOL known = FALSE;

        base.surface_id = layer->base_surface_id;
        base.width = layer->base_surface_width;
        base.height = layer->base_surface_height;
        base.stride = layer->base_surface_stride;
        base.format = layer->base_surface_format;
        base.dest_width = layer->base_surface_dest_width;
        base.dest_height = layer->base_surface_dest_height;
        base.opaque = layer->base_surface_opaque;
        base.seq = layer->base_surface_seq;
        surface.surface_id = layer->surface_id;
        surface.width = layer->surface_width;
        surface.height = layer->surface_height;
        surface.stride = layer->surface_stride;
        surface.format = layer->surface_format;
        surface.dest_x = layer->surface_x;
        surface.dest_y = layer->surface_y;
        surface.dest_width = layer->surface_dest_width;
        surface.dest_height = layer->surface_dest_height;
        surface.opaque = layer->surface_opaque;
        surface.seq = layer->surface_seq;
        surface.slot = layer->surface_slot;
        surface.damage_seq = layer->surface_damage_seq;
        surface.dirty_x = layer->surface_damage_x;
        surface.dirty_y = layer->surface_damage_y;
        surface.dirty_width = layer->surface_damage_width;
        surface.dirty_height = layer->surface_damage_height;

        if ((layer->flags & DESKTOP_LAYER_FLAG_REMOVE) || !layer->context_id) continue;

        for (j = 0; j < hosted_layer_count; j++)
        {
            if (hosted_layer_contexts[j] == layer->context_id)
            {
                known = TRUE;
                break;
            }
        }

        TRACE("layer context %u rect %d,%d-%d,%d z %u visible %u refresh %u (%s)\n",
              layer->context_id, layer->rect.left, layer->rect.top, layer->rect.right,
              layer->rect.bottom, layer->z_order, visible, layer->refresh,
              known ? "update" : "add");

        if (known)
        {
            /* The producer changed the layer tree (for example it added the
             * Metal layer of a swap chain).  Re-mount the CALayerHost so the
             * window server re-reads the whole context tree. */
            if (hosted_layer_refreshes[j] != layer->refresh)
            {
                TRACE("re-mounting layer context %u (refresh %u -> %u)\n",
                      layer->context_id, hosted_layer_refreshes[j], layer->refresh);
                macdrv_host_layer_refresh(layer->context_id);
                hosted_layer_refreshes[j] = layer->refresh;
            }
            refreshes[context_count] = layer->refresh;
            macdrv_host_layer_update(layer->context_id, rect, layer->z_order, visible,
                                     &surface, &base);
        }
        else
        {
            macdrv_host_layer_add(layer->context_id, rect, layer->z_order, &surface, &base);
            refreshes[context_count] = layer->refresh;
            if (!visible)
                macdrv_host_layer_update(layer->context_id, rect, layer->z_order, FALSE,
                                         &surface, &base);
        }
        contexts[context_count++] = layer->context_id;
    }

    /* Drop the layers which disappeared from the server list. */
    for (j = 0; j < hosted_layer_count; )
    {
        BOOL still_hosted = FALSE;

        for (i = 0; i < context_count; i++)
        {
            if (contexts[i] == hosted_layer_contexts[j])
            {
                still_hosted = TRUE;
                break;
            }
        }

        if (still_hosted) j++;
        else
        {
            TRACE("removing layer context %u\n", hosted_layer_contexts[j]);
            macdrv_host_layer_remove(hosted_layer_contexts[j]);
            memmove(&hosted_layer_contexts[j], &hosted_layer_contexts[j + 1],
                    (hosted_layer_count - j - 1) * sizeof(*hosted_layer_contexts));
            memmove(&hosted_layer_refreshes[j], &hosted_layer_refreshes[j + 1],
                    (hosted_layer_count - j - 1) * sizeof(*hosted_layer_refreshes));
            hosted_layer_count--;
        }
    }

    free(hosted_layer_contexts);
    free(hosted_layer_refreshes);
    hosted_layer_contexts = contexts;
    hosted_layer_refreshes = refreshes;
    hosted_layer_count = context_count;

    TRACE("hosting %u layer(s), server total %u seq %u\n", context_count, total, seq);
    /* The per-layer add/update/remove requests above already marked the host
     * state dirty (and the z-order was established on insert).  Do not call
     * macdrv_host_layer_update_all() here: it would force a frame for every
     * server notification, and a partial frame produces two notifications. */

    if (layers != local) free(layers);
}


/**********************************************************************
 *              macdrv_maybe_resync_desktop_layers
 *
 * Consistency net for the layer notification path.  The server posts
 * WM_WINE_DESKTOP_LAYER_CHANGED for every change, but if one of those
 * messages is ever lost or coalesced away the host would keep compositing
 * the last surface sequence it saw (the "frozen / old frame" symptom).
 * Re-read the registry at most once per second from the Win32 message
 * thread; this is one cheap wineserver request per second while a virtual
 * desktop exists.
 */
void macdrv_maybe_resync_desktop_layers(void)
{
    static DWORD last_resync;
    DWORD now;

    if (!desktop_layer_hwnd) return;
    /* Only the thread which owns the desktop window processes its messages
     * (and therefore its layer notifications). */
    if (NtUserGetWindowThread(desktop_layer_hwnd, NULL) != GetCurrentThreadId()) return;

    now = NtGetTickCount();
    if (last_resync && now - last_resync < 1000) return;
    last_resync = now;

    if (getenv("VD_TRACE_SURFACE"))
        fprintf(stderr, "VDTRACE surface resync desktop=%p\n", (void *)desktop_layer_hwnd);
    sync_desktop_layers(desktop_layer_hwnd, 0);

    /* Also remember the current foreground window: a game which was last
     * activated with the mouse must be known to the keyboard fallback even
     * when no key has been pressed since it got the focus. */
    macdrv_sample_virtual_desktop_focus();
}


/**********************************************************************
 *              macdrv_add_remote_layer
 *
 * Host the layer context @context_id owned by another process in @window.
 * Kept as the convenience entry point the layer API was originally declared
 * with: bind the host to the window, then add the layer.
 */
void macdrv_add_remote_layer(void *window, uint32_t context_id, CGRect frame)
{
    macdrv_host_layer_set_window(window);
    macdrv_host_layer_add(context_id, frame, 0, NULL, NULL);
}


/**********************************************************************
 *              WindowMessage   (MACDRV.@)
 */
LRESULT macdrv_WindowMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    struct macdrv_win_data *data;

    TRACE("%p, %u, %u, %lu\n", hwnd, msg, (unsigned)wp, lp);

    switch(msg)
    {
    case WM_MACDRV_SET_WIN_REGION:
        if ((data = get_win_data(hwnd)))
        {
            sync_window_region(data, (HRGN)1);
            release_win_data(data);
        }
        return 0;
    case WM_MACDRV_ACTIVATE_ON_FOLLOWING_FOCUS:
        activate_on_following_focus();
        TRACE("WM_MACDRV_ACTIVATE_ON_FOLLOWING_FOCUS time %u\n", activate_on_focus_time);
        return 0;
    case WM_MACDRV_CURSOR_CHANGED:
        macdrv_apply_virtual_desktop_cursor();
        return 0;
    case WM_MACDRV_CLIP_CHANGED:
        /* Another process called ClipCursor; apply the guest rectangle it
         * published with the current window geometry. */
        macdrv_apply_virtual_desktop_clip();
        return 0;
    case WM_MACDRV_VD_IME_UPDATE:
        /* The desktop process published composition or committed text for
         * this window; hand it to this process' IME update machinery. */
        macdrv_virtual_desktop_ime_apply(hwnd);
        return 0;
    case WM_WINE_DESKTOP_LAYER_CHANGED:
        /* wparam is the layer registration sequence at the time the server
         * posted the message. */
        if (hwnd == desktop_layer_hwnd)
            sync_desktop_layers(hwnd, (unsigned int)wp);
        return 0;
    case WM_WINE_RESTORE_FOCUS:
        /* Posted by the virtual desktop host after a menu action made its
         * Cocoa window the key window.  win32u dispatches this on the thread
         * which owns wparam, so SetFocus is allowed here; the desktop process
         * itself cannot change the focus of another process' window. */
        macdrv_restore_virtual_desktop_focus_for((HWND)(ULONG_PTR)wp, (HWND)(ULONG_PTR)lp);
        return 0;
    }

    FIXME("unrecognized window msg %x hwnd %p wp %lx lp %lx\n", msg, hwnd, (unsigned long)wp, lp);
    return 0;
}


/***********************************************************************
 *              WindowPosChanging   (MACDRV.@)
 */
BOOL macdrv_WindowPosChanging(HWND hwnd, UINT swp_flags, BOOL shaped, const struct window_rects *rects)
{
    struct macdrv_win_data *data;
    BOOL ret = FALSE;

    TRACE("hwnd %p, swp_flags %04x, shaped %u, rects %s\n", hwnd, swp_flags, shaped, debugstr_window_rects(rects));

    if (hwnd == NtUserGetDesktopWindow())
    {
        /* Create the Cocoa window of a virtual desktop when its size first
         * becomes known; at desktop window creation time the server still
         * reports a zero-sized window. */
        if (is_virtual_desktop_window(hwnd) && !IsRectEmpty(&rects->window))
            create_virtual_desktop_window(hwnd, rects);

        if (!(data = get_win_data(hwnd))) return FALSE;
        ret = !!data->cocoa_window;
        release_win_data(data);
        return ret;
    }

    data = get_win_data(hwnd);
    if (!data && !(data = macdrv_create_win_data(hwnd, rects))) return FALSE; /* use default surface */
    data->shaped = shaped;

    /* A virtual desktop child may start hidden or with a zero-sized window
     * (many shell helpers do), and becomes visible later.  Create its layer
     * context as soon as it is worth compositing, so that the surface which
     * is about to be created uses it. */
    if (!data->cocoa_window && !data->desktop_layer_context &&
        is_virtual_desktop_child(hwnd) &&
        desktop_layer_is_hostable(hwnd, &rects->visible, !!(swp_flags & SWP_SHOWWINDOW)))
        create_desktop_layer(data, &rects->visible, !!(swp_flags & SWP_SHOWWINDOW));

    /* Layer-hosted virtual desktop children also need a real window surface
     * even though they have no Cocoa window. */
    ret = !!(data->cocoa_window || data->desktop_layer_context);
    release_win_data(data);

    return ret;
}


/***********************************************************************
 *      GetWindowStyleMasks   (X11DRV.@)
 */
BOOL macdrv_GetWindowStyleMasks(HWND hwnd, UINT style, UINT ex_style, UINT *style_mask, UINT *ex_style_mask)
{
    struct macdrv_window_features wf = get_window_features_for_style(style, ex_style, FALSE);

    *style_mask = ex_style = 0;
    if (wf.title_bar)
    {
        *style_mask |= WS_CAPTION;
        *ex_style_mask |= WS_EX_TOOLWINDOW;
    }
    if (wf.shadow)
    {
        *style_mask |= WS_DLGFRAME | WS_THICKFRAME;
        *ex_style_mask |= WS_EX_DLGMODALFRAME;
    }

    return TRUE;
}


/***********************************************************************
 *              WindowPosChanged   (MACDRV.@)
 */
void macdrv_WindowPosChanged(HWND hwnd, HWND insert_after, HWND owner_hint, UINT swp_flags,
                             const struct window_rects *new_rects, struct window_surface *surface)
{
    BOOL fullscreen = swp_flags & WINE_SWP_FULLSCREEN;
    struct macdrv_thread_data *thread_data;
    struct macdrv_win_data *data;
    unsigned int new_style = NtUserGetWindowLongW(hwnd, GWL_STYLE);
    struct window_rects old_rects;
    BOOL was_on_screen;

    if (!(data = get_win_data(hwnd))) return;

    thread_data = macdrv_thread_data();

    old_rects = data->rects;
    was_on_screen = data->on_screen;
    data->rects = *new_rects;

    TRACE("win %p/%p new_rects %s style %08x flags %08x surface %p\n", hwnd, data->cocoa_window,
          debugstr_window_rects(new_rects), new_style, swp_flags, surface);

    if (!data->cocoa_window && !data->desktop_layer_context &&
        is_virtual_desktop_child(hwnd) &&
        desktop_layer_is_hostable(hwnd, &new_rects->visible, FALSE))
        create_desktop_layer(data, &new_rects->visible, FALSE);

    if (data->desktop_layer_context)
    {
        data->on_screen = (new_style & WS_VISIBLE) && !(new_style & WS_MINIMIZE);
        sync_desktop_layer(data);
    }

    /* A window whose client area is a D3D/DXMT drawable does not repaint its
     * non-client area through the ordinary window surface path after a
     * geometry change: the drawable owns the layer content, so the host keeps
     * drawing the frame from the previous window surface (the fullscreen one
     * after a fullscreen -> windowed switch).  Repaint the frame explicitly at
     * the new size; the resulting surface flush republishes it as the base.
     * WM_NCPAINT is posted instead of calling RedrawWindow() here because this
     * runs inside the window position update, where a synchronous paint would
     * re-enter the window manager. */
    if (data->desktop_layer_context && data->desktop_layer_surface_client &&
        (new_rects->visible.right - new_rects->visible.left !=
             old_rects.visible.right - old_rects.visible.left ||
         new_rects->visible.bottom - new_rects->visible.top !=
             old_rects.visible.bottom - old_rects.visible.top ||
         (!was_on_screen && data->on_screen) ||
         (swp_flags & (SWP_FRAMECHANGED | SWP_STATECHANGED))))
    {
        if (getenv("VD_TRACE_SURFACE"))
            fprintf(stderr, "VDTRACE base repaint hwnd=%p visible=%d,%d %ux%u -> %d,%d %ux%u "
                    "flags=%#x\n", (void *)hwnd,
                    old_rects.visible.left, old_rects.visible.top,
                    (unsigned int)(old_rects.visible.right - old_rects.visible.left),
                    (unsigned int)(old_rects.visible.bottom - old_rects.visible.top),
                    new_rects->visible.left, new_rects->visible.top,
                    (unsigned int)(new_rects->visible.right - new_rects->visible.left),
                    (unsigned int)(new_rects->visible.bottom - new_rects->visible.top),
                    (unsigned int)swp_flags);
        NtUserPostMessage(hwnd, WM_NCPAINT, 1, 0);
    }

    if (!data->cocoa_window) goto done;

    if (virtual_desktop_hwnd && hwnd == virtual_desktop_hwnd)
    {
        /* The desktop layer bounds changed (possibly only its scale when it
         * moved between Retina and non-Retina screens): re-place the hosted
         * child layers relative to the new bounds. */
        macdrv_host_layer_update_all();
    }

    if (data->on_screen)
    {
        if ((swp_flags & SWP_HIDEWINDOW) && !(new_style & WS_VISIBLE))
            hide_window(data);
    }

    /* check if we are currently processing an event relevant to this window */
    if (!thread_data || !thread_data->current_event ||
        !data->cocoa_window || thread_data->current_event->window != data->cocoa_window ||
        (thread_data->current_event->type != WINDOW_FRAME_CHANGED &&
         thread_data->current_event->type != WINDOW_DID_UNMINIMIZE))
    {
        sync_window_position(data, swp_flags, &old_rects);
        if (data->cocoa_window)
            set_cocoa_window_properties(data);
    }

    if (new_style & WS_VISIBLE)
    {
        if (data->cocoa_window)
        {
            if (!data->on_screen || (swp_flags & (SWP_FRAMECHANGED|SWP_STATECHANGED)))
                set_cocoa_window_properties(data);

            /* layered windows are not shown until their attributes are set */
            if (!data->on_screen &&
                (data->layered || !(NtUserGetWindowLongW( hwnd, GWL_EXSTYLE ) & WS_EX_LAYERED)))
                show_window(data);
        }
    }

    if (fullscreen || fullscreen != data->fullscreen)
    {
        CGRect rect = (fullscreen && !EqualRect(&data->rects.window, &data->rects.visible)) ? cgrect_from_rect(data->rects.window) : CGRectZero;
        macdrv_set_window_mask(data->cocoa_window, rect);
        data->fullscreen = fullscreen;
    }

done:
    release_win_data(data);
}


/***********************************************************************
 *              macdrv_window_close_requested
 *
 * Handler for WINDOW_CLOSE_REQUESTED events.
 */
void macdrv_window_close_requested(HWND hwnd)
{
    HMENU sysmenu;

    if (NtUserGetClassLongW(hwnd, GCL_STYLE) & CS_NOCLOSE)
    {
        TRACE("not closing win %p class style CS_NOCLOSE\n", hwnd);
        return;
    }

    sysmenu = NtUserGetSystemMenu(hwnd, FALSE);
    if (sysmenu)
    {
        UINT state = NtUserThunkedMenuItemInfo(sysmenu, SC_CLOSE, MF_BYCOMMAND,
                                               NtUserGetMenuState, NULL, NULL);
        if (state == 0xFFFFFFFF || (state & (MF_DISABLED | MF_GRAYED)))
        {
            TRACE("not closing win %p menu state 0x%08x\n", hwnd, state);
            return;
        }
    }

    perform_window_command(hwnd, 0, 0, SC_CLOSE, HTCLOSE);
}


/***********************************************************************
 *              macdrv_window_frame_changed
 *
 * Handler for WINDOW_FRAME_CHANGED events.
 */
void macdrv_window_frame_changed(HWND hwnd, const macdrv_event *event)
{
    struct macdrv_win_data *data;
    RECT rect;
    UINT flags = SWP_NOACTIVATE | SWP_NOZORDER;
    int width, height;
    BOOL being_dragged;

    if (!hwnd) return;
    if (virtual_desktop_hwnd && hwnd == virtual_desktop_hwnd)
    {
        /* The desktop window is deliberately placed on another screen than
         * the one its Win32 coordinates point at.  Its guest resolution is
         * fixed; a user move/resize/zoom only changes the Cocoa frame and
         * the content scale, never the Win32 window. */
        struct macdrv_win_data *data;

        /* A frame event generated by our own macdrv_set_cocoa_window_frame()
         * (skip_size_move_loop) echoes a frame we already know about; do not
         * let an AppKit-adjusted echo overwrite the remembered user frame. */
        if (event->window_frame_changed.skip_size_move_loop)
        {
            macdrv_host_layer_update_all();
            return;
        }

        if ((data = get_win_data(hwnd)))
        {
            /* Ignore frame changes while minimized/animating: AppKit can
             * report the Dock frame here, and storing it would make the
             * window jump to that frame after deminiaturizing. */
            if (!data->minimized)
                virtual_desktop_set_frame(&event->window_frame_changed.frame);
            release_win_data(data);
        }
        macdrv_host_layer_update_all();
        return;
    }
    if (!(data = get_win_data(hwnd))) return;
    if (!data->on_screen || data->minimized)
    {
        release_win_data(data);
        return;
    }

    /* Get geometry */

    TRACE("win %p/%p new Cocoa frame %s fullscreen %d in_resize %d\n", hwnd, data->cocoa_window,
          wine_dbgstr_cgrect(event->window_frame_changed.frame),
          event->window_frame_changed.fullscreen, event->window_frame_changed.in_resize);

    rect = rect_from_cgrect(event->window_frame_changed.frame);
    rect = window_rect_from_visible(&data->rects, rect);
    width = rect.right - rect.left;
    height = rect.bottom - rect.top;

    if (data->rects.window.left == rect.left && data->rects.window.top == rect.top)
        flags |= SWP_NOMOVE;
    else
        TRACE("%p moving from (%d,%d) to (%d,%d)\n", hwnd, data->rects.window.left,
              data->rects.window.top, rect.left, rect.top);

    if ((data->rects.window.right - data->rects.window.left == width &&
         data->rects.window.bottom - data->rects.window.top == height) ||
        (IsRectEmpty(&data->rects.window) && width == 1 && height == 1))
        flags |= SWP_NOSIZE;
    else
        TRACE("%p resizing from (%dx%d) to (%dx%d)\n", hwnd, data->rects.window.right - data->rects.window.left,
              data->rects.window.bottom - data->rects.window.top, width, height);

    being_dragged = data->drag_event != NULL;
    release_win_data(data);

    if (event->window_frame_changed.fullscreen)
        flags |= SWP_NOSENDCHANGING;
    if (!(flags & SWP_NOSIZE) || !(flags & SWP_NOMOVE))
    {
        bool send_sizemove = !event->window_frame_changed.in_resize && !being_dragged && !event->window_frame_changed.skip_size_move_loop;
        if (send_sizemove)
            send_message(hwnd, WM_ENTERSIZEMOVE, 0, 0);
        NtUserSetRawWindowPos(hwnd, rect, flags, FALSE);
        if (send_sizemove)
            send_message(hwnd, WM_EXITSIZEMOVE, 0, 0);
    }
}


/***********************************************************************
 *              macdrv_window_got_focus
 *
 * Handler for WINDOW_GOT_FOCUS events.
 */
void macdrv_window_got_focus(HWND hwnd, const macdrv_event *event)
{
    unsigned int style = NtUserGetWindowLongW(hwnd, GWL_STYLE);

    if (!hwnd) return;

    /* Remember the focused virtual desktop child (possibly in this process)
     * so the desktop process can restore it after a Cocoa menu action. */
    macdrv_note_virtual_desktop_focus(hwnd);

    TRACE("win %p/%p serial %lu enabled %d visible %d style %08x focus %p active %p fg %p\n",
          hwnd, event->window, event->window_got_focus.serial, NtUserIsWindowEnabled(hwnd),
          NtUserIsWindowVisible(hwnd), style, get_focus(), get_active_window(), NtUserGetForegroundWindow());

    if (can_window_become_foreground(hwnd) && !(style & WS_MINIMIZE))
    {
        TRACE("setting foreground window to %p\n", hwnd);
        NtUserSetForegroundWindowInternal(hwnd);
        return;
    }

    TRACE("win %p/%p rejecting focus\n", hwnd, event->window);
    macdrv_window_rejected_focus(event);
}


/***********************************************************************
 *              macdrv_window_lost_focus
 *
 * Handler for WINDOW_LOST_FOCUS events.
 */
void macdrv_window_lost_focus(HWND hwnd, const macdrv_event *event)
{
    if (!hwnd) return;

    TRACE("win %p/%p fg %p\n", hwnd, event->window, NtUserGetForegroundWindow());

    if (hwnd == NtUserGetForegroundWindow())
    {
        send_message(hwnd, WM_CANCELMODE, 0, 0);
        if (hwnd == NtUserGetForegroundWindow())
            NtUserSetForegroundWindowInternal(NtUserGetDesktopWindow());
    }
}


/***********************************************************************
 *              macdrv_app_activated
 *
 * Handler for APP_ACTIVATED events.
 */
void macdrv_app_activated(void)
{
    TRACE("\n");
    macdrv_resume_virtual_desktop_cursor();
    macdrv_UpdateClipboard();
}


/***********************************************************************
 *              macdrv_app_deactivated
 *
 * Handler for APP_DEACTIVATED events.
 */
void macdrv_app_deactivated(void)
{
    macdrv_suspend_virtual_desktop_cursor();
    NtUserClipCursor(NULL);

    if (get_active_window() == NtUserGetForegroundWindow())
    {
        TRACE("setting fg to desktop\n");
        NtUserSetForegroundWindowInternal(NtUserGetDesktopWindow());
    }
}


/***********************************************************************
 *              macdrv_window_maximize_requested
 *
 * Handler for WINDOW_MAXIMIZE_REQUESTED events.
 */
void macdrv_window_maximize_requested(HWND hwnd)
{
    perform_window_command(hwnd, WS_MAXIMIZEBOX, WS_MAXIMIZE, SC_MAXIMIZE, HTMAXBUTTON);
}


/***********************************************************************
 *              macdrv_window_minimize_requested
 *
 * Handler for WINDOW_MINIMIZE_REQUESTED events.
 */
void macdrv_window_minimize_requested(HWND hwnd)
{
    perform_window_command(hwnd, WS_MINIMIZEBOX, WS_MINIMIZE, SC_MINIMIZE, HTMINBUTTON);
}


/***********************************************************************
 *              macdrv_window_did_minimize
 *
 * Handler for WINDOW_DID_MINIMIZE events.
 */
void macdrv_window_did_minimize(HWND hwnd)
{
    TRACE("win %p\n", hwnd);

    desktop_layers_window_changed(hwnd);

    /* If all our windows are minimized, disable cursor clipping. */
    if (!macdrv_is_any_wine_window_visible())
        NtUserClipCursor(NULL);
}


/***********************************************************************
 *              macdrv_window_did_unminimize
 *
 * Handler for WINDOW_DID_UNMINIMIZE events.
 */
void macdrv_window_did_unminimize(HWND hwnd)
{
    struct macdrv_win_data *data;
    unsigned int style;

    TRACE("win %p\n", hwnd);

    desktop_layers_window_changed(hwnd);

    if (!(data = get_win_data(hwnd))) return;
    if (!data->minimized) goto done;

    style = NtUserGetWindowLongW(hwnd, GWL_STYLE);

    data->minimized = FALSE;
    if ((style & (WS_MINIMIZE | WS_VISIBLE)) == (WS_MINIMIZE | WS_VISIBLE))
    {
        TRACE("restoring win %p/%p\n", hwnd, data->cocoa_window);
        release_win_data(data);
        send_message(hwnd, WM_SYSCOMMAND, SC_RESTORE, 0);
        return;
    }

    TRACE("not restoring win %p/%p style %08x\n", hwnd, data->cocoa_window, style);

done:
    release_win_data(data);
}


/***********************************************************************
 *              macdrv_window_brought_forward
 *
 * Handler for WINDOW_BROUGHT_FORWARD events.
 */
void macdrv_window_brought_forward(HWND hwnd)
{
    TRACE("win %p\n", hwnd);
    NtUserSetWindowPos(hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}


/***********************************************************************
 *              macdrv_window_resize_ended
 *
 * Handler for WINDOW_RESIZE_ENDED events.
 */
void macdrv_window_resize_ended(HWND hwnd)
{
    TRACE("hwnd %p\n", hwnd);
    send_message(hwnd, WM_EXITSIZEMOVE, 0, 0);
}


/***********************************************************************
 *              macdrv_window_restore_requested
 *
 * Handler for WINDOW_RESTORE_REQUESTED events.  This is specifically
 * for restoring from maximized, not from minimized.
 */
void macdrv_window_restore_requested(HWND hwnd, const macdrv_event *event)
{
    if (event->window_restore_requested.keep_frame && hwnd)
    {
        DWORD style = NtUserGetWindowLongW(hwnd, GWL_STYLE);
        struct macdrv_win_data *data;

        if ((style & WS_MAXIMIZE) && (style & WS_VISIBLE) && (data = get_win_data(hwnd)))
        {
            RECT rect = rect_from_cgrect(event->window_restore_requested.frame);
            rect = window_rect_from_visible(&data->rects, rect);
            release_win_data(data);

            NtUserSetRawWindowPos(hwnd, rect, 0, TRUE);
        }
    }

    perform_window_command(hwnd, WS_MAXIMIZE, 0, SC_RESTORE, HTMAXBUTTON);
}


/***********************************************************************
 *              macdrv_window_drag_begin
 *
 * Handler for WINDOW_DRAG_BEGIN events.
 */
void macdrv_window_drag_begin(HWND hwnd, const macdrv_event *event)
{
    DWORD style = NtUserGetWindowLongW(hwnd, GWL_STYLE);
    struct macdrv_win_data *data;
    HANDLE drag_event = NULL;
    OBJECT_ATTRIBUTES attr;
    BOOL loop = TRUE;
    MSG msg;

    TRACE("win %p\n", hwnd);

    if (style & (WS_DISABLED | WS_MAXIMIZE | WS_MINIMIZE)) return;
    if (!(style & WS_VISIBLE)) return;

    if (!(data = get_win_data(hwnd))) return;
    if (data->drag_event) goto done;

    InitializeObjectAttributes(&attr, NULL, OBJ_OPENIF, NULL, NULL);
    if (NtCreateEvent(&drag_event, EVENT_ALL_ACCESS, &attr, NotificationEvent, FALSE)) goto done;

    data->drag_event = drag_event;
    release_win_data(data);

    if (!event->window_drag_begin.no_activate && can_window_become_foreground(hwnd) &&
        NtUserGetForegroundWindow() != hwnd)
    {
        /* ask whether the window wants to be activated */
        LRESULT ma = send_message(hwnd, WM_MOUSEACTIVATE, (WPARAM)NtUserGetAncestor(hwnd, GA_ROOT),
                                  MAKELONG(HTCAPTION, WM_LBUTTONDOWN));
        if (ma != MA_NOACTIVATEANDEAT && ma != MA_NOACTIVATE)
        {
            TRACE("setting foreground window to %p\n", hwnd);
            NtUserSetForegroundWindowInternal(hwnd);
        }
    }

    NtUserClipCursor(NULL);
    send_message(hwnd, WM_ENTERSIZEMOVE, 0, 0);
    NtUserReleaseCapture();

    while (loop)
    {
        while (!NtUserPeekMessage(&msg, 0, 0, 0, PM_REMOVE))
        {
            DWORD result = NtUserMsgWaitForMultipleObjectsEx(1, &drag_event, INFINITE, QS_ALLINPUT,
                                                             MWMO_INPUTAVAILABLE);
            if (result == WAIT_OBJECT_0)
            {
                loop = FALSE;
                break;
            }
        }
        if (!loop)
            break;

        if (msg.message == WM_QUIT)
            break;

        if (!NtUserCallMsgFilter(&msg, MSGF_SIZE) && msg.message != WM_KEYDOWN &&
            msg.message != WM_MOUSEMOVE && msg.message != WM_LBUTTONDOWN && msg.message != WM_LBUTTONUP)
        {
            NtUserTranslateMessage(&msg, 0);
            NtUserDispatchMessage(&msg);
        }
    }

    send_message(hwnd, WM_EXITSIZEMOVE, 0, 0);

    TRACE("done\n");

    if ((data = get_win_data(hwnd)))
        data->drag_event = NULL;

done:
    release_win_data(data);
    if (drag_event) NtClose(drag_event);
}


/***********************************************************************
 *              macdrv_window_drag_end
 *
 * Handler for WINDOW_DRAG_END events.
 */
void macdrv_window_drag_end(HWND hwnd)
{
    struct macdrv_win_data *data;

    TRACE("win %p\n", hwnd);

    if (!(data = get_win_data(hwnd))) return;
    if (data->drag_event)
        NtSetEvent(data->drag_event, NULL);
    release_win_data(data);
}


/***********************************************************************
 *              macdrv_reassert_window_position
 *
 * Handler for REASSERT_WINDOW_POSITION events.
 */
void macdrv_reassert_window_position(HWND hwnd)
{
    struct macdrv_win_data *data = get_win_data(hwnd);
    if (data)
    {
        if (data->cocoa_window && data->on_screen)
            sync_window_position(data, SWP_NOZORDER | SWP_NOACTIVATE, NULL);
        release_win_data(data);
    }
}


/***********************************************************************
 *              macdrv_app_quit_requested
 *
 * Handler for APP_QUIT_REQUESTED events.
 */
void macdrv_app_quit_requested(const macdrv_event *event)
{
    struct app_quit_request_params params = {.dispatch = {.callback = app_quit_request_callback}};
    void *ret_ptr;
    ULONG ret_len;

    TRACE("reason %d\n", event->app_quit_requested.reason);

    if (event->app_quit_requested.reason == QUIT_REASON_LOGOUT)
        params.flags = ENDSESSION_LOGOFF;

    KeUserDispatchCallback(&params.dispatch, sizeof(params), &ret_ptr, &ret_len);
}


/***********************************************************************
 *              query_resize_size
 *
 * Handler for QUERY_RESIZE_SIZE query.
 */
BOOL query_resize_size(HWND hwnd, macdrv_query *query)
{
    struct macdrv_win_data *data = get_win_data(hwnd);
    RECT rect;
    int corner;
    BOOL ret = FALSE;

    if (!data) return FALSE;

    rect = rect_from_cgrect(query->resize_size.rect);
    rect = window_rect_from_visible(&data->rects, rect);

    if (query->resize_size.from_left)
    {
        if (query->resize_size.from_top)
            corner = WMSZ_TOPLEFT;
        else
            corner = WMSZ_BOTTOMLEFT;
    }
    else if (query->resize_size.from_top)
        corner = WMSZ_TOPRIGHT;
    else
        corner = WMSZ_BOTTOMRIGHT;

    if (send_message(hwnd, WM_SIZING, corner, (LPARAM)&rect))
    {
        rect = visible_rect_from_window(&data->rects, rect);
        query->resize_size.rect = cgrect_from_rect(rect);
        ret = TRUE;
    }

    release_win_data(data);
    return ret;
}


/***********************************************************************
 *              query_resize_start
 *
 * Handler for QUERY_RESIZE_START query.
 */
BOOL query_resize_start(HWND hwnd)
{
    TRACE("hwnd %p\n", hwnd);

    NtUserClipCursor(NULL);

    sync_window_min_max_info(hwnd);
    send_message(hwnd, WM_ENTERSIZEMOVE, 0, 0);

    return TRUE;
}


/***********************************************************************
 *              query_min_max_info
 *
 * Handler for QUERY_MIN_MAX_INFO query.
 */
BOOL query_min_max_info(HWND hwnd)
{
    TRACE("hwnd %p\n", hwnd);
    sync_window_min_max_info(hwnd);
    return TRUE;
}


/***********************************************************************
 *              init_win_context
 */
void init_win_context(void)
{
    pthread_mutexattr_t attr;

    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&win_data_mutex, &attr);
    pthread_mutexattr_destroy(&attr);
}
