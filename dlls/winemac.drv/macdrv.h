/*
 * MACDRV windowing driver
 *
 * Copyright 1996 Alexandre Julliard
 * Copyright 1999 Patrik Stridvall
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

#ifndef __WINE_MACDRV_H
#define __WINE_MACDRV_H

#ifndef __WINE_CONFIG_H
# error You must include config.h to use this header
#endif

#include "macdrv_cocoa.h"

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "winbase.h"
#include "ntgdi.h"
#include "wine/debug.h"
#include "wine/gdi_driver.h"
#include "wine/list.h"
#include "unixlib.h"


extern BOOL allow_vsync;
extern BOOL allow_set_gamma;
extern BOOL allow_software_rendering;

extern UINT64 app_icon_callback;
extern UINT64 app_quit_request_callback;
extern UINT64 regcreateopenkeyexa_callback;
extern UINT64 regqueryvalueexa_callback;
extern UINT64 regsetvalueexa_callback;

extern const char* debugstr_cf(CFTypeRef t);

static inline CGRect cgrect_from_rect(RECT rect)
{
    if (rect.left >= rect.right || rect.top >= rect.bottom)
        return CGRectMake(rect.left, rect.top, 0, 0);
    return CGRectMake(rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top);
}

static inline RECT rect_from_cgrect(CGRect cgrect)
{
    static const RECT empty;

    if (!CGRectIsNull(cgrect))
    {
        RECT rect = { CGRectGetMinX(cgrect), CGRectGetMinY(cgrect),
                      CGRectGetMaxX(cgrect), CGRectGetMaxY(cgrect) };
        return rect;
    }

    return empty;
}

static inline const char *wine_dbgstr_cgrect(CGRect cgrect)
{
    return wine_dbg_sprintf("(%g,%g)-(%g,%g)", CGRectGetMinX(cgrect), CGRectGetMinY(cgrect),
                            CGRectGetMaxX(cgrect), CGRectGetMaxY(cgrect));
}

extern const char* debugstr_cf(CFTypeRef t);


/**************************************************************************
 * Mac GDI driver
 */

extern CGRect macdrv_get_desktop_rect(void);
extern void macdrv_reset_device_metrics(void);
extern void macdrv_set_virtual_desktop_size(int width, int height);
extern BOOL macdrv_get_virtual_desktop_guest_size(SIZE *guest);
extern BOOL macdrv_GetDeviceGammaRamp(PHYSDEV dev, LPVOID ramp);
extern BOOL macdrv_SetDeviceGammaRamp(PHYSDEV dev, LPVOID ramp);


/**************************************************************************
 * Mac USER driver
 */

/* Mac driver private messages */
enum macdrv_window_messages
{
    WM_MACDRV_SET_WIN_REGION = WM_WINE_FIRST_DRIVER_MSG,
    WM_MACDRV_ACTIVATE_ON_FOLLOWING_FOCUS,
    WM_MACDRV_CURSOR_CHANGED,
    WM_MACDRV_CLIP_CHANGED,
    WM_MACDRV_VD_IME_UPDATE,
};

struct macdrv_thread_data
{
    macdrv_event_queue          queue;
    const macdrv_event         *current_event;
    macdrv_window               capture_window;
    CFDataRef                   keyboard_layout_uchr;
    CGEventSourceKeyboardType   keyboard_type;
    bool                        iso_keyboard;
    CGEventFlags                last_modifiers;
    UInt32                      dead_key_state;
    HKL                         active_keyboard_layout;
    WORD                        keyc2vkey[128];
    WORD                        keyc2scan[128];
};

extern struct macdrv_thread_data *macdrv_init_thread_data(void);

static inline struct macdrv_thread_data *macdrv_thread_data(void)
{
    return (struct macdrv_thread_data *)(UINT_PTR)NtUserGetThreadInfo()->driver_data;
}


extern BOOL macdrv_ActivateKeyboardLayout(HKL hkl, UINT flags);
extern void macdrv_Beep(void);
extern LONG macdrv_ChangeDisplaySettings(LPDEVMODEW displays, LPCWSTR primary_name, HWND hwnd, DWORD flags, LPVOID lpvoid);
extern LRESULT macdrv_ClipboardWindowProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
extern UINT macdrv_UpdateDisplayDevices(const struct gdi_device_manager *device_manager, void *param);
extern BOOL macdrv_GetDeviceGammaRamp(PHYSDEV dev, LPVOID ramp);
extern BOOL macdrv_SetDeviceGammaRamp(PHYSDEV dev, LPVOID ramp);
extern BOOL macdrv_ClipCursor(const RECT *clip, BOOL reset);
extern LRESULT macdrv_NotifyIcon(HWND hwnd, UINT msg, NOTIFYICONDATAW *data);
extern void macdrv_CleanupIcons(HWND hwnd);
extern LRESULT macdrv_DesktopWindowProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam);
extern void macdrv_DestroyWindow(HWND hwnd);
extern void macdrv_SetDesktopWindow(HWND hwnd);
extern void macdrv_ActivateWindow(HWND hwnd, HWND previous);
extern void macdrv_SetLayeredWindowAttributes(HWND hwnd, COLORREF key, BYTE alpha,
                                              DWORD flags);
extern void macdrv_SetParent(HWND hwnd, HWND parent, HWND old_parent);
extern void macdrv_SetWindowRgn(HWND hwnd, HRGN hrgn, BOOL redraw);
extern void macdrv_SetWindowStyle(HWND hwnd, INT offset, STYLESTRUCT *style);
extern void macdrv_SetWindowText(HWND hwnd, LPCWSTR text);
extern UINT macdrv_ShowWindow(HWND hwnd, INT cmd, RECT *rect, UINT swp);
extern LRESULT macdrv_SysCommand(HWND hwnd, WPARAM wparam, LPARAM lparam, const POINT *pos);
extern void macdrv_UpdateLayeredWindow(HWND hwnd, BYTE alpha, UINT flags);
extern LRESULT macdrv_WindowMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
extern BOOL macdrv_WindowPosChanging(HWND hwnd, UINT swp_flags, BOOL shaped, const struct window_rects *rects);
extern BOOL macdrv_GetWindowStyleMasks(HWND hwnd, UINT style, UINT ex_style, UINT *style_mask, UINT *ex_style_mask);
extern BOOL macdrv_CreateWindowSurface(HWND hwnd, BOOL layered, const RECT *surface_rect, struct window_surface **surface);
extern void macdrv_WindowPosChanged(HWND hwnd, HWND insert_after, HWND owner_hint, UINT swp_flags,
                                    const struct window_rects *new_rects, struct window_surface *surface);
extern void macdrv_DestroyCursorIcon(HCURSOR cursor);
extern BOOL macdrv_GetCursorPos(LPPOINT pos);
extern void macdrv_SetCapture(HWND hwnd, UINT flags);
extern void macdrv_SetCursor(HWND hwnd, HCURSOR cursor);
extern BOOL macdrv_SetCursorPos(INT x, INT y);
extern BOOL macdrv_RegisterHotKey(HWND hwnd, UINT mod_flags, UINT vkey);
extern void macdrv_UnregisterHotKey(HWND hwnd, UINT modifiers, UINT vkey);
extern SHORT macdrv_VkKeyScanEx(WCHAR wChar, HKL hkl);
extern UINT macdrv_ImeProcessKey(HIMC himc, UINT wparam, UINT lparam, const BYTE *state);
extern UINT macdrv_MapVirtualKeyEx(UINT wCode, UINT wMapType, HKL hkl);
extern INT macdrv_ToUnicodeEx(UINT virtKey, UINT scanCode, const BYTE *lpKeyState,
                              LPWSTR bufW, int bufW_size, UINT flags, HKL hkl);
extern UINT macdrv_GetKeyboardLayoutList(INT size, HKL *list);
extern INT macdrv_GetKeyNameText(LONG lparam, LPWSTR buffer, INT size);
extern void macdrv_NotifyIMEStatus(HWND hwnd, UINT status);
extern BOOL macdrv_SetIMECompositionRect(HWND hwnd, RECT rect);
extern BOOL macdrv_SystemParametersInfo(UINT action, UINT int_param, void *ptr_param,
                                        UINT flags);
extern BOOL macdrv_ProcessEvents(DWORD mask);
extern void macdrv_ThreadDetach(void);


/* macdrv private window data */
struct macdrv_win_data
{
    HWND                hwnd;                   /* hwnd that this private data belongs to */
    macdrv_window       cocoa_window;
    macdrv_view         client_view;
    struct window_rects rects;                  /* window rects in monitor DPI, relative to parent client area */
    int                 pixel_format;           /* pixel format for GL */
    HANDLE              drag_event;             /* event to signal that Cocoa-driven window dragging has ended */
    unsigned int        on_screen : 1;          /* is window ordered in? (minimized or not) */
    unsigned int        shaped : 1;             /* is window using a custom region shape? */
    unsigned int        layered : 1;            /* is window layered and with valid attributes? */
    unsigned int        ulw_layered : 1;        /* has UpdateLayeredWindow() been called for window? */
    unsigned int        per_pixel_alpha : 1;    /* is window using per-pixel alpha? */
    unsigned int        minimized : 1;          /* is window minimized? */
    unsigned int        fullscreen : 1;         /* is the window visible rect fullscreen? (unrelated to native AppKit/Cocoa fullscreen) */

    /* Virtual desktop compositing: CAContext id of the layer which renders
     * this window in the desktop window, or 0 if the window is not a virtual
     * desktop child.  Such windows have no Cocoa window of their own. */
    uint32_t            desktop_layer_context;
    unsigned int        desktop_layer_registered : 1; /* current layer is in the server registry */
    /* Shared IOSurface carrying the window pixels to the desktop host. */
    uint32_t            desktop_layer_surface_id;
    unsigned int        desktop_layer_surface_width;
    unsigned int        desktop_layer_surface_height;
    unsigned int        desktop_layer_surface_stride;
    unsigned int        desktop_layer_surface_format;
    int                 desktop_layer_surface_x;
    int                 desktop_layer_surface_y;
    unsigned int        desktop_layer_surface_dest_width;
    unsigned int        desktop_layer_surface_dest_height;
    unsigned int        desktop_layer_surface_opaque;
    /* Host-visible sequence returned by the wineserver for the last accepted
     * publish.  The server owns this number and only ever increases it, so it
     * is the value the host uses to order frames. */
    unsigned int        desktop_layer_surface_seq;
    /* Producer frame id of the last publish.  It is only used to match a
     * set_desktop_layer_damage request against the surface registration; it
     * may restart when a producer recreates its layer, which is why the host
     * never sees it. */
    unsigned int        desktop_layer_surface_client_seq;
    unsigned int        desktop_layer_surface_client : 1; /* surface comes from a D3D/DXMT drawable */
    /* Full-window base surface: the window surface (title bar, frame and the
     * GDI-painted parts) which stays behind a D3D/DXMT client drawable.  It
     * is cached here on every window surface flush and republished through
     * set_desktop_layer_base_surface() when the window owner has repainted the
     * non-client area at the new geometry. */
    uint32_t            desktop_layer_base_surface_id;
    unsigned int        desktop_layer_base_width;
    unsigned int        desktop_layer_base_height;
    unsigned int        desktop_layer_base_stride;
    unsigned int        desktop_layer_base_format;
    unsigned int        desktop_layer_base_dest_width;
    unsigned int        desktop_layer_base_dest_height;
    unsigned int        desktop_layer_base_opaque;
    /* Producer frame id of the base frame; the local cache is only
     * republished when this advances. */
    unsigned int        desktop_layer_base_client_seq;
    /* Producer frame id which was actually published, 0 if never. */
    unsigned int        desktop_layer_base_published_seq;
    /* Generation counter bumped whenever the layer tree of this context
     * changes.  It is sent to the desktop process together with the layer
     * registration; the host re-mounts its CALayerHost when the generation
     * changes, which is a deterministic replacement for the old "touch the
     * view layer" workaround. */
    unsigned int        desktop_layer_refresh;

    /* Client surfaces (OpenGL/Vulkan/D3DMetal/DXMT) created for this window
     * or one of its child windows.  The list is owned by the toplevel window
     * data and holds raw pointers; the surface unlinks itself when it is
     * detached. */
    struct list         client_surfaces;

    /* GPTK/D3DMetal swap chain references.  Kept only so that D3DMetal's
     * surfaces live as long as the window; window.c uses client_surfaces. */
    CFMutableArrayRef   d3dmetal_client_surfaces;
};

struct macdrv_client_surface
{
    struct client_surface client;
    macdrv_view           cocoa_view;
    macdrv_metal_device   metal_device;
    macdrv_metal_view     metal_view;
    struct list           entry;         /* entry in toplevel data's client_surfaces */
    struct list           poll_entry;    /* entry in the drawable-publish poll list */
    HWND                  toplevel;      /* toplevel window of client.hwnd */
    struct macdrv_win_data *tracked_data; /* toplevel data it is linked in, or NULL */
    unsigned int          desktop_layer_attached : 1; /* layer tree is in the virtual desktop CAContext */
    unsigned int          desktop_layer_registered : 1; /* desktop layer was in the server list */
    uint32_t              desktop_layer_context;      /* CAContext id it is attached to, or 0 */
    CGRect                desktop_layer_frame;        /* last frame sent to the context */
    double                desktop_layer_scale;        /* last contents scale sent */
    HWND                  desktop_layer_hwnd;         /* toplevel window of the attachment */
    RECT                  desktop_layer_rect;         /* registered visible rect */
    unsigned int          desktop_layer_z;            /* registered z order */
    unsigned int          desktop_layer_refresh;      /* last layer-tree generation */

    /* Latest drawable exported by D3DMetal/DXMT (see WineMetalLayer).  The
     * render thread stores these fields and raises the pending flag; the
     * window owner thread consumes them in macdrv_client_surface_present(). */
    uint32_t              drawable_surface_id;
    unsigned int          drawable_surface_width;
    unsigned int          drawable_surface_height;
    unsigned int          drawable_surface_stride;
    unsigned int          drawable_surface_format;
    unsigned int          drawable_surface_pending;
    /* Diagnostic pairing for VD_TRACE_SURFACE: the copy serial, a sparse-row
     * checksum of the shared surface right after the copy and the top-left /
     * centre pixels of that copy.  The publish trace prints them next to the
     * server sequence, and the host prints the checksum it actually samples,
     * so "copied old frame" and "surface overwritten before the host samples"
     * can be told apart. */
    unsigned int          drawable_copy_serial;
    uint64_t              drawable_copy_hash;
    uint32_t              drawable_copy_pixel_tl;
    uint32_t              drawable_copy_pixel_center;
};

static inline struct macdrv_client_surface *impl_from_client_surface(struct client_surface *client)
{
    return CONTAINING_RECORD(client, struct macdrv_client_surface, client);
}

extern struct macdrv_client_surface *macdrv_client_surface_create(HWND hwnd);
extern void macdrv_client_surface_presented(const macdrv_event *event);
extern void macdrv_set_desktop_layer_surface(HWND hwnd, const struct vd_layer_surface_info *surface);
extern void macdrv_set_desktop_layer_damage(HWND hwnd, const struct vd_layer_surface_info *surface);
extern void macdrv_client_surface_set_drawable_surface(void *client_surface, uint32_t surface_id,
                                                       unsigned int width, unsigned int height,
                                                       unsigned int stride, unsigned int format,
                                                       unsigned int copy_serial, uint64_t copy_hash,
                                                       uint32_t copy_pixel_tl, uint32_t copy_pixel_center);
extern void macdrv_client_surface_publish_drawable(void *client_surface);

extern struct macdrv_win_data *get_win_data(HWND hwnd);
extern void release_win_data(struct macdrv_win_data *data);
extern void init_win_context(void);
extern macdrv_window macdrv_get_cocoa_window(HWND hwnd, BOOL require_on_screen);
extern BOOL macdrv_is_virtual_desktop(void);
extern BOOL macdrv_is_virtual_desktop_child(HWND hwnd);
extern BOOL macdrv_is_virtual_desktop_host(void);
/* ratio of the desktop window content size to the guest resolution; 1.0 when
 * not zoomed.  Used to scale relative mouse movement. */
extern double macdrv_get_virtual_desktop_scale(void);
/* guest (Win32 virtual screen) <-> Wine screen (top-left device pixel)
 * conversion for the desktop window content.  Guest coordinates are clamped
 * by the callers which need Win32 semantics. */
extern BOOL macdrv_virtual_desktop_guest_to_screen(CGPoint guest, CGPoint *screen);
extern BOOL macdrv_virtual_desktop_screen_to_guest(CGPoint screen, CGPoint *guest);
extern BOOL macdrv_virtual_desktop_guest_rect_to_screen(const RECT *guest, CGRect *screen);
extern BOOL macdrv_virtual_desktop_get_guest_rect(RECT *rect);
extern BOOL macdrv_virtual_desktop_get_content_rect(CGRect *rect);
/* clip forwarding between the process which calls ClipCursor and the
 * desktop process which owns the Cocoa window */
extern void macdrv_store_virtual_desktop_clip(const RECT *clip);
extern BOOL macdrv_load_virtual_desktop_clip(RECT *clip, BOOL *valid);
extern void macdrv_apply_virtual_desktop_clip(void);
/* IME forwarding between the desktop process, which owns the Cocoa text
 * input client, and the process which owns the focused child window */
extern void macdrv_virtual_desktop_ime_apply(HWND hwnd);
extern void macdrv_virtual_desktop_publish_caret(HWND hwnd, const RECT *rect);
extern BOOL macdrv_virtual_desktop_ime_process_key(unsigned int keycode, unsigned int modifiers);
extern BOOL macdrv_virtual_desktop_ime_release_key(unsigned int keycode);
/* guest -> Wine screen conversion which only uses the desktop process' own
 * mapping and never reads window properties (safe on the Cocoa main thread) */
extern BOOL macdrv_virtual_desktop_host_rect_to_screen(const RECT *guest, CGRect *screen);
/* Capture state carried with the published virtual desktop cursor.  HELD is
 * published by the thread which owns the capture, RELEASED explicitly clears
 * a previous capture, and NONE means the publisher is not capturing.  The
 * desktop process gives the capture owner's state priority so that a
 * background process cannot override the cursor visibility of a game which
 * has the mouse captured. */
enum
{
    VD_CURSOR_CAPTURE_NONE,
    VD_CURSOR_CAPTURE_HELD,
    VD_CURSOR_CAPTURE_RELEASED,
};

/* Cursor ids are one-based indexes into the cocoa cursor name table.  A
 * custom cursor cannot be represented by an id: its bitmap is published
 * separately through a named shared memory section, and this sentinel tells
 * the desktop process which source to use. */
#define VD_CURSOR_ID_CUSTOM 0xff

extern void macdrv_lock_virtual_desktop_cursor_state(void);
extern void macdrv_unlock_virtual_desktop_cursor_state(void);
extern void macdrv_publish_virtual_desktop_cursor(unsigned int id, BOOL visible,
                                                  unsigned int capture, unsigned int custom_generation);
extern BOOL macdrv_load_virtual_desktop_cursor(unsigned int *id, BOOL *visible,
                                               unsigned int *capture, unsigned int *custom_generation,
                                               unsigned int *owner_pid);
extern unsigned int macdrv_get_virtual_desktop_cursor_id(void);
extern void macdrv_apply_virtual_desktop_cursor(void);
extern void macdrv_reset_virtual_desktop_cursor(void);
extern void macdrv_suspend_virtual_desktop_cursor(void);
extern void macdrv_resume_virtual_desktop_cursor(void);
extern void macdrv_ShowCursor(BOOL visible, HCURSOR cursor);
extern BOOL macdrv_set_app_cursor_hidden(BOOL hidden);
extern void macdrv_reset_app_cursor_hidden(void);
extern void macdrv_set_virtual_desktop_cursor(CFStringRef name, const void *pixels,
                                              int width, int height, int hot_x, int hot_y);
extern RGNDATA *get_region_data(HRGN hrgn, HDC hdc_lptodp);
extern void activate_on_following_focus(void);

extern void macdrv_handle_event(const macdrv_event *event);

extern void macdrv_window_close_requested(HWND hwnd);
extern void macdrv_window_frame_changed(HWND hwnd, const macdrv_event *event);
extern void macdrv_window_got_focus(HWND hwnd, const macdrv_event *event);
extern void macdrv_window_lost_focus(HWND hwnd, const macdrv_event *event);
/* Re-read the virtual desktop layer registrations from the wineserver (at
 * most once per second) so a lost notification cannot freeze the host. */
extern void macdrv_maybe_resync_desktop_layers(void);
extern void macdrv_note_virtual_desktop_focus(HWND hwnd);
extern void macdrv_sample_virtual_desktop_focus(void);
extern void macdrv_restore_virtual_desktop_focus(void);
/* Restore the focus in the process which owns @focus; called from the
 * WM_WINE_RESTORE_FOCUS driver message handler. */
extern void macdrv_restore_virtual_desktop_focus_for(HWND focus, HWND root);
extern void macdrv_app_activated(void);
extern void macdrv_app_deactivated(void);
extern void macdrv_app_quit_requested(const macdrv_event *event);
extern void macdrv_window_maximize_requested(HWND hwnd);
extern void macdrv_window_minimize_requested(HWND hwnd);
extern void macdrv_window_did_minimize(HWND hwnd);
extern void macdrv_window_did_unminimize(HWND hwnd);
extern void macdrv_window_brought_forward(HWND hwnd);
extern void macdrv_window_resize_ended(HWND hwnd);
extern void macdrv_window_restore_requested(HWND hwnd, const macdrv_event *event);
extern void macdrv_window_drag_begin(HWND hwnd, const macdrv_event *event);
extern void macdrv_window_drag_end(HWND hwnd);
extern void macdrv_reassert_window_position(HWND hwnd);
extern BOOL query_resize_size(HWND hwnd, macdrv_query *query);
extern BOOL query_resize_start(HWND hwnd);
extern BOOL query_min_max_info(HWND hwnd);

extern void macdrv_mouse_button(HWND hwnd, const macdrv_event *event);
extern void macdrv_mouse_moved(HWND hwnd, const macdrv_event *event);
extern void macdrv_mouse_scroll(HWND hwnd, const macdrv_event *event);
extern void macdrv_release_capture(HWND hwnd, const macdrv_event *event);
extern void macdrv_SetCapture(HWND hwnd, UINT flags);

extern void macdrv_compute_keyboard_layout(struct macdrv_thread_data *thread_data);
extern void macdrv_keyboard_changed(const macdrv_event *event);
extern void macdrv_key_event(HWND hwnd, const macdrv_event *event);
extern void macdrv_hotkey_press(const macdrv_event *event);
extern HKL macdrv_get_hkl_from_source(TISInputSourceRef input_source);

extern void macdrv_displays_changed(const macdrv_event *event);

extern void macdrv_UpdateClipboard(void);
extern BOOL query_pasteboard_data(HWND hwnd, CFStringRef type);
extern void macdrv_lost_pasteboard_ownership(HWND hwnd);

extern UINT macdrv_OpenGLInit(UINT version, const struct opengl_funcs *opengl_funcs, const struct opengl_driver_funcs **driver_funcs);
extern UINT macdrv_VulkanInit(UINT version, void *vulkan_handle, const struct vulkan_driver_funcs **driver_funcs);

extern CGImageRef create_cgimage_from_icon_bitmaps(HDC hdc, HANDLE icon, HBITMAP hbmColor,
                                                   unsigned char *color_bits, int color_size, HBITMAP hbmMask,
                                                   unsigned char *mask_bits, int mask_size, int width,
                                                   int height, int istep);
extern CGImageRef create_cgimage_from_icon(HANDLE icon, int width, int height);
extern CFArrayRef create_app_icon_images(void);

extern void macdrv_status_item_mouse_button(const macdrv_event *event);
extern void macdrv_status_item_mouse_move(const macdrv_event *event);

extern void check_retina_status(void);
extern void init_user_driver(void);

extern struct format_entry *get_format_entries(CFTypeRef pasteboard, UINT *entries_size);

/* user helpers */

static inline LRESULT send_message(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
{
    return NtUserMessageCall(hwnd, msg, wparam, lparam, NULL, NtUserSendMessage, FALSE);
}

static inline LRESULT send_message_timeout(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam,
                                           UINT flags, UINT timeout, PDWORD_PTR res_ptr)
{
    struct send_message_timeout_params params = { .flags = flags, .timeout = timeout };
    LRESULT res = NtUserMessageCall(hwnd, msg, wparam, lparam, &params,
                                    NtUserSendMessageTimeout, FALSE);
    if (res_ptr) *res_ptr = params.result;
    return res;
}

static inline HWND get_active_window(void)
{
    GUITHREADINFO info;
    info.cbSize = sizeof(info);
    return NtUserGetGUIThreadInfo(GetCurrentThreadId(), &info) ? info.hwndActive : 0;
}

static inline HWND get_capture(void)
{
    GUITHREADINFO info;
    info.cbSize = sizeof(info);
    return NtUserGetGUIThreadInfo(GetCurrentThreadId(), &info) ? info.hwndCapture : 0;
}

static inline HWND get_focus(void)
{
    GUITHREADINFO info;
    info.cbSize = sizeof(info);
    return NtUserGetGUIThreadInfo(GetCurrentThreadId(), &info) ? info.hwndFocus : 0;
}

static inline BOOL intersect_rect( RECT *dst, const RECT *src1, const RECT *src2 )
{
    dst->left   = max(src1->left, src2->left);
    dst->top    = max(src1->top, src2->top);
    dst->right  = min(src1->right, src2->right);
    dst->bottom = min(src1->bottom, src2->bottom);
    return !IsRectEmpty( dst );
}

/* registry helpers */

extern HKEY open_hkcu_key( const char *name );
extern ULONG query_reg_value(HKEY hkey, const WCHAR *name, KEY_VALUE_PARTIAL_INFORMATION *info,
                             ULONG size);
extern HKEY reg_create_ascii_key(HKEY root, const char *name, DWORD options,
                                 DWORD *disposition);
extern HKEY reg_create_key(HKEY root, const WCHAR *name, ULONG name_len,
                           DWORD options, DWORD *disposition);
extern BOOL reg_delete_tree(HKEY parent, const WCHAR *name, ULONG name_len);
extern HKEY reg_open_key(HKEY root, const WCHAR *name, ULONG name_len);

/* string helpers */

static inline void ascii_to_unicode(WCHAR *dst, const char *src, size_t len)
{
    while (len--) *dst++ = (unsigned char)*src++;
}

static inline UINT asciiz_to_unicode(WCHAR *dst, const char *src)
{
    WCHAR *p = dst;
    while ((*p++ = *src++));
    return (p - dst) * sizeof(WCHAR);
}

#endif  /* __WINE_MACDRV_H */
