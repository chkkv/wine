/*
 * Wine virtual desktop compositor - host side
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
 *
 * This file is compiled as plain C (winemac.drv sources use the .c
 * extension), so the small amount of Objective-C it needs is done through
 * the Objective-C runtime instead of @interface/message syntax.  That keeps
 * the file buildable without adding special compiler flags to the Makefile.
 */

#if 0
#pragma makedep unix
#endif

#include <CoreGraphics/CoreGraphics.h>
#include <dispatch/dispatch.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vd_layer_host.h"

struct vd_host_layer
{
    uint32_t context_id;
    CGRect rect;             /* desktop client coordinates, top-left origin */
    unsigned int z;          /* back-to-front, larger is on top */
    unsigned int seq;        /* insertion sequence, for stable z ties */
    BOOL visible;            /* requested by the producer */
    BOOL attached;
    id layer;                /* CALayerHost */
};

static struct vd_host_layer *host_layers;
static unsigned int host_layer_count;
static unsigned int host_layer_capacity;
static unsigned int host_layer_seq;

static id desktop_window;    /* NSWindow */
static id desktop_view;      /* desktop_window.contentView */
static id desktop_layer;     /* desktop_view.layer */
static BOOL layout_dirty = YES;
static BOOL auto_bind = YES; /* discover a window when none was bound */

static void vd_bind_window(id window);

static SEL vd_sel(const char *name)
{
    return sel_registerName(name);
}

static id vd_class(const char *name)
{
    return (id)objc_getClass(name);
}

static id vd_msg_id(id obj, const char *name)
{
    if (!obj) return NULL;
    return ((id (*)(id, SEL))objc_msgSend)(obj, vd_sel(name));
}

static void vd_msg_void(id obj, const char *name)
{
    if (!obj) return;
    ((void (*)(id, SEL))objc_msgSend)(obj, vd_sel(name));
}

static id vd_retain(id obj)
{
    if (!obj) return NULL;
    return ((id (*)(id, SEL))objc_msgSend)(obj, vd_sel("retain"));
}

static void vd_release(id obj)
{
    if (!obj) return;
    ((void (*)(id, SEL))objc_msgSend)(obj, vd_sel("release"));
}

static void vd_msg_set_bool(id obj, const char *name, BOOL value)
{
    if (!obj) return;
    ((void (*)(id, SEL, BOOL))objc_msgSend)(obj, vd_sel(name), value);
}

static BOOL vd_msg_bool(id obj, const char *name)
{
    if (!obj) return NO;
    return ((BOOL (*)(id, SEL))objc_msgSend)(obj, vd_sel(name));
}

static void vd_msg_set_u32(id obj, const char *name, uint32_t value)
{
    if (!obj) return;
    ((void (*)(id, SEL, uint32_t))objc_msgSend)(obj, vd_sel(name), value);
}

static void vd_msg_set_double(id obj, const char *name, double value)
{
    if (!obj) return;
    ((void (*)(id, SEL, double))objc_msgSend)(obj, vd_sel(name), value);
}

static double vd_msg_double(id obj, const char *name)
{
    if (!obj) return 0.0;
    return ((double (*)(id, SEL))objc_msgSend)(obj, vd_sel(name));
}

static void vd_msg_set_rect(id obj, const char *name, CGRect value)
{
    if (!obj) return;
    ((void (*)(id, SEL, CGRect))objc_msgSend)(obj, vd_sel(name), value);
}

#if defined(__x86_64__)
static CGRect vd_msg_rect(id obj, const char *name)
{
    CGRect value;

    if (!obj) return CGRectZero;
    ((void (*)(CGRect *, id, SEL))objc_msgSend_stret)(&value, obj, vd_sel(name));
    return value;
}
#else
static CGRect vd_msg_rect(id obj, const char *name)
{
    if (!obj) return CGRectZero;
    return ((CGRect (*)(id, SEL))objc_msgSend)(obj, vd_sel(name));
}
#endif

static unsigned long vd_array_count(id array)
{
    if (!array) return 0;
    return ((unsigned long (*)(id, SEL))objc_msgSend)(array, vd_sel("count"));
}

static id vd_array_at(id array, unsigned long index)
{
    if (!array) return NULL;
    return ((id (*)(id, SEL, unsigned long))objc_msgSend)(array, vd_sel("objectAtIndex:"), index);
}

static void vd_msg_add_sublayer(id parent, id child)
{
    if (!parent || !child) return;
    ((void (*)(id, SEL, id))objc_msgSend)(parent, vd_sel("addSublayer:"), child);
}

static id vd_autorelease_pool(void)
{
    id pool_class = vd_class("NSAutoreleasePool");

    if (!pool_class) return NULL;
    return vd_msg_id(pool_class, "new");
}

static void vd_transaction_begin(void)
{
    id transaction_class = vd_class("CATransaction");

    if (!transaction_class) return;
    vd_msg_void(transaction_class, "begin");
    vd_msg_set_bool(transaction_class, "setDisableActions:", YES);
}

static void vd_transaction_commit(void)
{
    id transaction_class = vd_class("CATransaction");

    if (!transaction_class) return;
    vd_msg_void(transaction_class, "commit");
}

static BOOL vd_desktop_visible(void)
{
    if (!desktop_window) return NO;
    if (!vd_msg_bool(desktop_window, "isVisible")) return NO;
    if (vd_msg_bool(desktop_window, "isMiniaturized")) return NO;
    return YES;
}

static struct vd_host_layer *vd_find_layer(uint32_t context_id)
{
    unsigned int i;

    for (i = 0; i < host_layer_count; i++)
        if (host_layers[i].context_id == context_id)
            return &host_layers[i];
    return NULL;
}

static struct vd_host_layer *vd_insert_layer(uint32_t context_id)
{
    struct vd_host_layer *layer;

    if (host_layer_count == host_layer_capacity)
    {
        unsigned int capacity = host_layer_capacity ? host_layer_capacity * 2 : 8;
        struct vd_host_layer *new_layers;

        new_layers = realloc(host_layers, capacity * sizeof(*new_layers));
        if (!new_layers)
        {
            fprintf(stderr, "vd_layer_host: out of memory\n");
            return NULL;
        }
        host_layers = new_layers;
        host_layer_capacity = capacity;
    }

    layer = &host_layers[host_layer_count++];
    memset(layer, 0, sizeof(*layer));
    layer->context_id = context_id;
    layer->seq = host_layer_seq++;
    layer->visible = YES;
    return layer;
}

static int vd_compare_layers(const void *a, const void *b)
{
    const struct vd_host_layer *layer_a = a;
    const struct vd_host_layer *layer_b = b;

    if (layer_a->z != layer_b->z)
        return layer_a->z < layer_b->z ? -1 : 1;
    if (layer_a->seq != layer_b->seq)
        return layer_a->seq < layer_b->seq ? -1 : 1;
    return 0;
}

static id vd_create_layer(uint32_t context_id)
{
    id layer_class = vd_class("CALayerHost");
    id layer;

    if (!layer_class)
    {
        fprintf(stderr, "vd_layer_host: CALayerHost is not available\n");
        return NULL;
    }

    layer = vd_msg_id(layer_class, "layer");
    if (!layer) return NULL;

    vd_retain(layer);
    vd_msg_set_u32(layer, "setContextId:", context_id);
    vd_msg_set_bool(layer, "setMasksToBounds:", YES);
    return layer;
}

/* Device pixels per layer point of the desktop window.  The rectangles sent
 * over the wineserver protocol are in Win32 device pixels (they double on a
 * Retina display), while CALayer geometry is always in points. */
static double vd_layer_scale(void)
{
    double scale;

    if (!desktop_layer) return 1.0;
    scale = vd_msg_double(desktop_layer, "contentsScale");
    return scale > 0.01 ? scale : 1.0;
}

static CGRect vd_layer_frame(CGRect rect)
{
    CGRect bounds;
    double scale = vd_layer_scale();
    CGRect frame = CGRectMake(rect.origin.x / scale, rect.origin.y / scale,
                              rect.size.width / scale, rect.size.height / scale);

    if (!desktop_layer) return frame;
    if (vd_msg_bool(desktop_view, "isFlipped")) return frame;

    /* The desktop content view is flipped in winemac, but do not rely on
     * that: convert the Win32 top-left rectangle to the layer's bottom-left
     * coordinate system when the backing layer is not flipped. */
    bounds = vd_msg_rect(desktop_layer, "bounds");
    frame.origin.y = bounds.origin.y + bounds.size.height - frame.origin.y - frame.size.height;
    return frame;
}

static void vd_apply_layer(struct vd_host_layer *entry)
{
    BOOL hidden;

    if (!desktop_layer) return;

    if (!entry->layer)
        entry->layer = vd_create_layer(entry->context_id);
    if (!entry->layer) return;

    vd_msg_set_rect(entry->layer, "setFrame:", vd_layer_frame(entry->rect));
    if (getenv("VD_LAYER_DEBUG"))
    {
        CGRect frame = vd_layer_frame(entry->rect);
        CGRect dbounds = vd_msg_rect(desktop_layer, "bounds");
        CGRect hbounds = vd_msg_rect(entry->layer, "bounds");
        CGRect hframe = vd_msg_rect(entry->layer, "frame");
        fprintf(stderr, "vd_layer_host: context %u rect %g,%g %gx%g scale %g frame %g,%g %gx%g desktop %g,%g %gx%g flipped %d hostscale %g hostframe %g,%g %gx%g hostbounds %g,%g %gx%g\n",
                entry->context_id, entry->rect.origin.x, entry->rect.origin.y,
                entry->rect.size.width, entry->rect.size.height, vd_layer_scale(),
                frame.origin.x, frame.origin.y, frame.size.width, frame.size.height,
                dbounds.origin.x, dbounds.origin.y, dbounds.size.width, dbounds.size.height,
                vd_msg_bool(desktop_view, "isFlipped"),
                vd_msg_double(entry->layer, "contentsScale"),
                hframe.origin.x, hframe.origin.y, hframe.size.width, hframe.size.height,
                hbounds.origin.x, hbounds.origin.y, hbounds.size.width, hbounds.size.height);
        fflush(stderr);
    }
    vd_msg_set_double(entry->layer, "setContentsScale:", vd_layer_scale());

    hidden = !entry->visible || !vd_desktop_visible();
    vd_msg_set_bool(entry->layer, "setHidden:", hidden);
}

static void vd_detach_all(void)
{
    unsigned int i;

    for (i = 0; i < host_layer_count; i++)
    {
        if (host_layers[i].attached && host_layers[i].layer)
        {
            vd_msg_void(host_layers[i].layer, "removeFromSuperlayer");
            host_layers[i].attached = NO;
        }
    }
}

static void vd_reorder_layers(void)
{
    unsigned int i;

    if (!desktop_layer || !host_layer_count) return;

    qsort(host_layers, host_layer_count, sizeof(*host_layers), vd_compare_layers);

    /* Only touch the layers we own.  Removing and re-adding them puts the
     * whole group above any pre-existing content sublayers while preserving
     * their relative z order. */
    vd_detach_all();

    for (i = 0; i < host_layer_count; i++)
    {
        if (!host_layers[i].layer)
            host_layers[i].layer = vd_create_layer(host_layers[i].context_id);
        if (!host_layers[i].layer) continue;

        vd_msg_add_sublayer(desktop_layer, host_layers[i].layer);
        host_layers[i].attached = YES;
    }
}

static void vd_apply_all(void)
{
    unsigned int i;

    if (!desktop_layer) return;

    vd_msg_set_bool(desktop_layer, "setMasksToBounds:", YES);
    for (i = 0; i < host_layer_count; i++)
        vd_apply_layer(&host_layers[i]);
}

static void vd_bind_window(id window)
{
    id view, layer;

    if (window) vd_retain(window);

    vd_detach_all();
    vd_release(desktop_layer);
    desktop_layer = NULL;
    vd_release(desktop_view);
    desktop_view = NULL;
    vd_release(desktop_window);
    desktop_window = NULL;

    if (!window) return;

    desktop_window = window;

    view = vd_msg_id(window, "contentView");
    if (!view)
    {
        fprintf(stderr, "vd_layer_host: desktop window has no content view\n");
        return;
    }
    vd_retain(view);
    desktop_view = view;

    layer = vd_msg_id(view, "layer");
    if (!layer)
    {
        vd_msg_set_bool(view, "setWantsLayer:", YES);
        layer = vd_msg_id(view, "layer");
    }
    if (!layer)
    {
        fprintf(stderr, "vd_layer_host: desktop content view has no layer\n");
        return;
    }

    vd_retain(layer);
    desktop_layer = layer;
    vd_msg_set_bool(desktop_layer, "setMasksToBounds:", YES);
    layout_dirty = YES;
}

static id vd_find_desktop_window(void)
{
    id app, windows, best = NULL;
    unsigned long i, count;
    double best_area = -1.0;

    app = vd_msg_id(vd_class("NSApplication"), "sharedApplication");
    if (!app) return NULL;

    windows = vd_msg_id(app, "windows");
    count = vd_array_count(windows);
    for (i = 0; i < count; i++)
    {
        id window = vd_array_at(windows, i);
        id view, layer;
        CGRect frame;
        double area;

        if (!window) continue;
        if (!vd_msg_bool(window, "isVisible")) continue;

        view = vd_msg_id(window, "contentView");
        if (!view) continue;
        layer = vd_msg_id(view, "layer");
        if (!layer) continue;

        frame = vd_msg_rect(window, "frame");
        area = (double)frame.size.width * (double)frame.size.height;
        if (area > best_area)
        {
            best = window;
            best_area = area;
        }
    }
    return best;
}

static void vd_refresh_binding(void)
{
    id view, layer;

    if (!desktop_window) return;

    view = vd_msg_id(desktop_window, "contentView");
    if (view != desktop_view)
    {
        vd_bind_window(desktop_window);
        return;
    }

    layer = vd_msg_id(view, "layer");
    if (layer != desktop_layer)
    {
        vd_detach_all();
        vd_release(desktop_layer);
        desktop_layer = vd_retain(layer);
        if (desktop_layer)
            vd_msg_set_bool(desktop_layer, "setMasksToBounds:", YES);
        layout_dirty = YES;
    }
}

static void vd_sync(void)
{
    if (!desktop_window && auto_bind)
    {
        id window = vd_find_desktop_window();

        if (window) vd_bind_window(window);
    }

    vd_refresh_binding();
    if (!desktop_layer) return;

    vd_transaction_begin();
    if (layout_dirty)
    {
        vd_reorder_layers();
        layout_dirty = NO;
    }
    vd_apply_all();
    vd_transaction_commit();
}

static void vd_do_add(uint32_t context_id, CGRect rect, unsigned int z)
{
    struct vd_host_layer *layer = vd_find_layer(context_id);

    if (!layer)
    {
        layer = vd_insert_layer(context_id);
        if (!layer) return;
        layout_dirty = YES;
    }
    else if (layer->z != z)
        layout_dirty = YES;

    layer->rect = rect;
    layer->z = z;
    layer->visible = YES;
}

static void vd_do_update(uint32_t context_id, CGRect rect, unsigned int z, int visible)
{
    struct vd_host_layer *layer = vd_find_layer(context_id);

    if (!layer)
    {
        layer = vd_insert_layer(context_id);
        if (!layer) return;
        layout_dirty = YES;
    }
    else if (layer->z != z)
        layout_dirty = YES;

    layer->rect = rect;
    layer->z = z;
    layer->visible = visible ? YES : NO;
}

static void vd_do_refresh(uint32_t context_id)
{
    struct vd_host_layer *layer = vd_find_layer(context_id);

    if (!layer) return;

    if (layer->attached && layer->layer)
        vd_msg_void(layer->layer, "removeFromSuperlayer");
    vd_release(layer->layer);
    layer->layer = NULL;
    layer->attached = NO;
    layout_dirty = YES;
    if (getenv("VD_LAYER_DEBUG"))
    {
        fprintf(stderr, "vd_layer_host: re-mounting context %u\n", context_id);
        fflush(stderr);
    }
}

static void vd_do_remove(uint32_t context_id)
{
    struct vd_host_layer *layer = vd_find_layer(context_id);
    unsigned int index;

    if (!layer) return;

    index = layer - host_layers;
    if (layer->attached && layer->layer)
        vd_msg_void(layer->layer, "removeFromSuperlayer");
    vd_release(layer->layer);

    if (index + 1 < host_layer_count)
        memmove(&host_layers[index], &host_layers[index + 1],
                (host_layer_count - index - 1) * sizeof(*host_layers));
    host_layer_count--;
    layout_dirty = YES;
}

struct vd_request
{
    uint32_t context_id;
    CGRect rect;
    unsigned int z;
    int visible;
    void *window;
    void (*handler)(struct vd_request *request);
};

static void vd_run_request(void *context)
{
    struct vd_request *request = context;
    id pool = vd_autorelease_pool();

    request->handler(request);
    vd_sync();
    vd_msg_void(pool, "drain");
}

static void vd_submit(struct vd_request *request)
{
    /* AppKit and the layer tree are main-thread only. */
    if (pthread_main_np())
        vd_run_request(request);
    else
        dispatch_sync_f(dispatch_get_main_queue(), request, vd_run_request);
}

static void vd_handle_add(struct vd_request *request)
{
    vd_do_add(request->context_id, request->rect, request->z);
}

static void vd_handle_update(struct vd_request *request)
{
    vd_do_update(request->context_id, request->rect, request->z, request->visible);
}

static void vd_handle_remove(struct vd_request *request)
{
    vd_do_remove(request->context_id);
}

static void vd_handle_refresh(struct vd_request *request)
{
    vd_do_refresh(request->context_id);
}

static void vd_handle_update_all(struct vd_request *request)
{
    (void)request;
    layout_dirty = YES;
}

static void vd_handle_set_window(struct vd_request *request)
{
    /* An explicit NULL means "detach and stay detached"; a non-NULL window
     * re-enables the fallback discovery path. */
    auto_bind = request->window != NULL;
    vd_bind_window(request->window);
    layout_dirty = YES;
}

void macdrv_host_layer_add(uint32_t context_id, CGRect rect, unsigned int z)
{
    struct vd_request request;

    if (!context_id) return;

    memset(&request, 0, sizeof(request));
    request.context_id = context_id;
    request.rect = rect;
    request.z = z;
    request.handler = vd_handle_add;
    vd_submit(&request);
}

void macdrv_host_layer_update(uint32_t context_id, CGRect rect, unsigned int z, int visible)
{
    struct vd_request request;

    if (!context_id) return;

    memset(&request, 0, sizeof(request));
    request.context_id = context_id;
    request.rect = rect;
    request.z = z;
    request.visible = visible;
    request.handler = vd_handle_update;
    vd_submit(&request);
}

void macdrv_host_layer_remove(uint32_t context_id)
{
    struct vd_request request;

    if (!context_id) return;

    memset(&request, 0, sizeof(request));
    request.context_id = context_id;
    request.handler = vd_handle_remove;
    vd_submit(&request);
}

void macdrv_host_layer_refresh(uint32_t context_id)
{
    struct vd_request request;

    if (!context_id) return;

    memset(&request, 0, sizeof(request));
    request.context_id = context_id;
    request.handler = vd_handle_refresh;
    vd_submit(&request);
}

void macdrv_host_layer_update_all(void)
{
    struct vd_request request;

    memset(&request, 0, sizeof(request));
    request.handler = vd_handle_update_all;
    vd_submit(&request);
}

void macdrv_host_layer_set_window(void *window)
{
    struct vd_request request;

    memset(&request, 0, sizeof(request));
    request.window = window;
    request.handler = vd_handle_set_window;
    vd_submit(&request);
}
