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
#include <QuartzCore/CATransform3D.h>
#include <dispatch/dispatch.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vd_layer_host.h"
#include "vd_metal_host.h"

struct vd_host_layer
{
    uint32_t context_id;
    CGRect rect;             /* desktop client coordinates, top-left origin */
    unsigned int z;          /* back-to-front, larger is on top */
    unsigned int seq;        /* insertion sequence, for stable z ties */
    BOOL visible;            /* requested by the producer */
    BOOL attached;
    id layer;                /* CALayerHost (legacy compositor) */
    struct vd_layer_surface_info surface; /* current Metal surface */
    struct vd_layer_surface_info base_surface; /* full-window surface below the client surface */
    BOOL base_valid;
};

static struct vd_host_layer *host_layers;
static unsigned int host_layer_count;
static unsigned int host_layer_capacity;
static unsigned int host_layer_seq;

static id desktop_window;    /* NSWindow */
static id desktop_view;      /* desktop_window.contentView */
static id desktop_layer;     /* desktop_view.layer */
static id desktop_content;   /* scaled container layer inside desktop_layer */
static CGSize desktop_size;  /* virtual desktop size, Win32 device pixels */
static CGSize desktop_content_size;   /* Cocoa content view size, points (authoritative) */
static BOOL desktop_content_size_valid;
static CGImageRef desktop_background; /* desktop window surface, owned */
static BOOL layout_dirty = YES;
static BOOL content_dirty = YES; /* a layer surface or its geometry changed */
static BOOL auto_bind = YES; /* discover a window when none was bound */

static void vd_bind_window(id window);
static void vd_hud_refresh_update(BOOL enable);

static BOOL vd_metal_mode(void)
{
    static int mode = -1;

    if (mode < 0) mode = vd_metal_host_available();
    return mode ? YES : NO;
}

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

static void vd_msg_set_point(id obj, const char *name, CGPoint value)
{
    if (!obj) return;
    ((void (*)(id, SEL, CGPoint))objc_msgSend)(obj, vd_sel(name), value);
}

static void vd_msg_set_id(id obj, const char *name, id value)
{
    if (!obj) return;
    ((void (*)(id, SEL, id))objc_msgSend)(obj, vd_sel(name), value);
}

static void vd_msg_set_transform(id obj, const char *name, CATransform3D value)
{
    if (!obj) return;
    ((void (*)(id, SEL, CATransform3D))objc_msgSend)(obj, vd_sel(name), value);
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

/* Geometry of the scaled desktop content inside the content view.
 *
 * The container layer is sized to the *unscaled* virtual desktop (in points)
 * and a uniform transform blows it up to the content view, centered.  The
 * same geometry is used by the input code to invert the transformation.
 * Returns FALSE while the window/desktop size is not known yet. */
static BOOL vd_content_geometry(CGRect *content, CGSize *base, double *scale,
                                CGPoint *offset)
{
    CGRect bounds;
    double sx, sy, s;

    if (!desktop_view || !desktop_layer) return FALSE;
    if (desktop_size.width < 1.0 || desktop_size.height < 1.0) return FALSE;

    if (desktop_content_size_valid &&
        desktop_content_size.width >= 1.0 && desktop_content_size.height >= 1.0)
        bounds = CGRectMake(0.0, 0.0, desktop_content_size.width, desktop_content_size.height);
    else
        bounds = vd_msg_rect(desktop_view, "bounds");
    if (bounds.size.width < 1.0 || bounds.size.height < 1.0) return FALSE;

    base->width = desktop_size.width / vd_layer_scale();
    base->height = desktop_size.height / vd_layer_scale();
    if (base->width < 1.0 || base->height < 1.0) return FALSE;

    sx = bounds.size.width / base->width;
    sy = bounds.size.height / base->height;
    s = sx < sy ? sx : sy;
    if (s < 0.001) s = 0.001;

    if (content) *content = bounds;
    if (scale) *scale = s;
    if (offset)
    {
        offset->x = (bounds.size.width - base->width * s) / 2.0;
        offset->y = (bounds.size.height - base->height * s) / 2.0;
    }
    return TRUE;
}

/* Position of a host layer inside the scaled container.  The desktop
 * rectangles use a top-left origin; the container's sublayer coordinate
 * system is bottom-left, so the vertical axis is flipped here. */
static CGRect vd_layer_frame(CGRect rect)
{
    double scale = vd_layer_scale();
    double height = desktop_size.height / scale;

    return CGRectMake(rect.origin.x / scale,
                      height - rect.origin.y / scale - rect.size.height / scale,
                      rect.size.width / scale, rect.size.height / scale);
}

static id vd_create_content_layer(void)
{
    id layer_class = vd_class("CALayer");
    id layer;

    if (!layer_class) return NULL;

    layer = vd_msg_id(layer_class, "layer");
    if (!layer) return NULL;

    vd_retain(layer);
    vd_msg_set_bool(layer, "setMasksToBounds:", YES);
    /* The container carries the desktop background as its contents and the
     * hosted child windows as sublayers.  Their guest rectangles are
     * top-left based and are converted by vd_layer_frame(). */
    vd_msg_set_bool(layer, "setGeometryFlipped:", YES);
    vd_msg_set_point(layer, "setAnchorPoint:", CGPointMake(0.5, 0.5));
    return layer;
}

/* Keep the container attached to the current content view layer. */
static void vd_attach_content_layer(void)
{
    id superlayer;

    if (!desktop_layer || !desktop_content) return;

    superlayer = vd_msg_id(desktop_content, "superlayer");
    if (superlayer != desktop_layer)
    {
        vd_msg_void(desktop_content, "removeFromSuperlayer");
        vd_msg_add_sublayer(desktop_layer, desktop_content);
    }
}

/* Recompute the uniform scale factor and the centered position of the
 * container layer.  Called whenever the content view or the desktop size
 * changes. */
static void vd_update_content_geometry(void)
{
    CGRect content;
    CGSize base;
    double scale;
    CGPoint offset;

    if (!desktop_content) return;
    if (!vd_content_geometry(&content, &base, &scale, &offset)) return;

    vd_msg_set_rect(desktop_content, "setBounds:", CGRectMake(0.0, 0.0, base.width, base.height));
    vd_msg_set_double(desktop_content, "setContentsScale:", vd_layer_scale());
    /* The content view is flipped in winemac, but position is the center of
     * the layer, which is the same point in either coordinate system. */
    vd_msg_set_point(desktop_content, "setPosition:",
                     CGPointMake(CGRectGetMidX(content), CGRectGetMidY(content)));
    vd_msg_set_transform(desktop_content, "setTransform:",
                         CATransform3DMakeScale(scale, scale, 1.0));

    if (getenv("VD_LAYER_DEBUG"))
    {
        fprintf(stderr, "vd_layer_host: desktop %gx%g device px, base %gx%g points, "
                "content %gx%g points, scale %g, offset %g,%g\n",
                desktop_size.width, desktop_size.height, base.width, base.height,
                content.size.width, content.size.height, scale, offset.x, offset.y);
        fflush(stderr);
    }
}

static void vd_apply_layer(struct vd_host_layer *entry)
{
    BOOL hidden;

    if (vd_metal_mode()) return;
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

    qsort(host_layers, host_layer_count, sizeof(*host_layers), vd_compare_layers);

    if (vd_metal_mode()) return;
    if (!desktop_layer || !desktop_content || !host_layer_count) return;

    /* Only touch the layers we own.  Removing and re-adding them puts the
     * whole group above any pre-existing content sublayers while preserving
     * their relative z order. */
    vd_detach_all();

    for (i = 0; i < host_layer_count; i++)
    {
        if (!host_layers[i].layer)
            host_layers[i].layer = vd_create_layer(host_layers[i].context_id);
        if (!host_layers[i].layer) continue;

        vd_msg_add_sublayer(desktop_content, host_layers[i].layer);
        host_layers[i].attached = YES;
    }
}

/* Draw one Metal frame from the current layer state.  Must run on the main
 * thread. */
static void vd_render_metal(void)
{
    struct vd_metal_layer *input = NULL;
    unsigned int i;

    if (!desktop_layer) return;

    if (host_layer_count)
    {
        input = calloc(host_layer_count, sizeof(*input));
        if (input)
        {
            for (i = 0; i < host_layer_count; i++)
            {
                input[i].context_id = host_layers[i].context_id;
                input[i].rect = host_layers[i].rect;
                input[i].z = host_layers[i].z;
                input[i].seq = host_layers[i].seq;
                input[i].visible = host_layers[i].visible ? 1 : 0;
                input[i].surface = host_layers[i].surface;
                input[i].base_surface = host_layers[i].base_surface;
                input[i].base_valid = host_layers[i].base_valid;
            }
        }
    }

    vd_metal_host_set_desktop_size(desktop_size);
    vd_metal_host_render(input, input ? host_layer_count : 0);
    free(input);
}

/* The producer publishes one layer update per window position change and the
 * server posts one message per update.  Drawing a full Metal frame for every
 * message presents positions the display can never sample; once the drawable
 * queue is full, each frame also blocks the main thread until the display
 * retires a drawable, so a fast drag pushes the window several frames behind
 * the cursor and starves input handling.
 *
 * Coalesce everything which arrives in the same main-queue turn into a single
 * frame.  The frame is drawn when the run loop is otherwise idle and always
 * uses the newest published state, so the window follows the cursor with a
 * bounded (one frame) latency instead of replaying a queue of stale
 * positions. */
static BOOL metal_render_pending;
static BOOL metal_render_scheduled;

static void vd_render_scheduled(void *context)
{
    metal_render_scheduled = NO;
    if (!metal_render_pending) return;
    metal_render_pending = NO;
    vd_render_metal();
}

static void vd_schedule_metal_render(void)
{
    metal_render_pending = YES;
    if (metal_render_scheduled) return;
    metal_render_scheduled = YES;
    dispatch_async_f(dispatch_get_main_queue(), NULL, vd_render_scheduled);
}

static void vd_apply_all(void)
{
    unsigned int i;

    if (!desktop_layer) return;

    if (vd_metal_mode())
    {
        vd_schedule_metal_render();
        return;
    }

    if (!desktop_content) return;

    vd_attach_content_layer();
    vd_msg_set_bool(desktop_layer, "setMasksToBounds:", YES);
    vd_update_content_geometry();

    for (i = 0; i < host_layer_count; i++)
        vd_apply_layer(&host_layers[i]);
}

static void vd_bind_window(id window)
{
    id view, layer;

    desktop_content_size_valid = NO;
    if (window) vd_retain(window);

    vd_detach_all();
    vd_release(desktop_content);
    desktop_content = NULL;
    vd_release(desktop_layer);
    desktop_layer = NULL;
    vd_release(desktop_view);
    desktop_view = NULL;
    if (window != desktop_window)
    {
        if (desktop_background) CGImageRelease(desktop_background);
        desktop_background = NULL;
    }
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

    if (vd_metal_mode())
    {
        if (!vd_metal_host_attach(window))
            fprintf(stderr, "vd_layer_host: failed to attach the Metal compositor\n");
        vd_metal_host_set_desktop_size(desktop_size);
        if (desktop_background)
            vd_metal_host_set_background(window, desktop_background);
        layout_dirty = YES;
        return;
    }

    desktop_content = vd_create_content_layer();
    if (desktop_content)
    {
        CGRect content;
        CGSize base;
        double scale;
        CGPoint offset;

        /* Give the container its initial geometry before adding it, so the
         * very first frame is not shown unscaled. */
        if (vd_content_geometry(&content, &base, &scale, &offset))
            vd_msg_set_rect(desktop_content, "setBounds:", CGRectMake(0.0, 0.0, base.width, base.height));
        vd_msg_add_sublayer(desktop_layer, desktop_content);
        vd_msg_set_id(desktop_content, "setContents:", (id)desktop_background);
    }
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
        vd_release(desktop_content);
        desktop_content = NULL;
        vd_release(desktop_layer);
        desktop_layer = vd_retain(layer);
        if (desktop_layer)
            vd_msg_set_bool(desktop_layer, "setMasksToBounds:", YES);
        if (desktop_layer && !vd_metal_mode())
        {
            desktop_content = vd_create_content_layer();
            if (desktop_content)
            {
                vd_msg_add_sublayer(desktop_layer, desktop_content);
                vd_msg_set_id(desktop_content, "setContents:", (id)desktop_background);
            }
        }
        else if (vd_metal_mode())
        {
            vd_metal_host_attach(desktop_window);
            vd_metal_host_set_desktop_size(desktop_size);
            if (desktop_background)
                vd_metal_host_set_background(desktop_window, desktop_background);
        }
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

    /* Restore the HUD refresh source when the HUD was enabled by the saved
     * preference; disable it again in legacy mode or when switched off. */
    if (desktop_window && vd_metal_mode() && vd_metal_host_hud_enabled())
        vd_hud_refresh_update(YES);
    else
        vd_hud_refresh_update(NO);

    if (!desktop_layer) return;
    if (!layout_dirty && !content_dirty) return;

    vd_transaction_begin();
    if (layout_dirty)
    {
        vd_reorder_layers();
        layout_dirty = NO;
    }
    vd_apply_all();
    content_dirty = NO;
    vd_transaction_commit();
}

/* Store the base image the server reports for a layer.  The base is the
 * full-window surface below a client drawable (title bar and frame); the
 * producer publishes it explicitly, so the host never has to guess it from a
 * full-window surface which happens to arrive while the client is not
 * visible.  @base == NULL keeps the previous base (legacy registration path). */
static void vd_set_base_surface(struct vd_host_layer *layer, uint32_t context_id, CGRect rect,
                                const struct vd_layer_surface_info *base)
{
    BOOL valid;

    if (!base) return;

    valid = base->surface_id != 0;
    if (getenv("VD_TRACE_SURFACE") &&
        (layer->base_valid != valid ||
         layer->base_surface.surface_id != base->surface_id ||
         layer->base_surface.seq != base->seq))
        fprintf(stderr, "VDTRACE base update ctx=%u surface=%u seq=%u "
                "content=%ux%u tex=%ux%u layer=%dx%d\n",
                context_id, base->surface_id, base->seq,
                base->dest_width, base->dest_height,
                base->width, base->height,
                (int)(rect.size.width + 0.5), (int)(rect.size.height + 0.5));

    if (valid)
    {
        layer->base_surface = *base;
        layer->base_valid = YES;
    }
    else
    {
        memset(&layer->base_surface, 0, sizeof(layer->base_surface));
        layer->base_valid = NO;
    }
}

static void vd_do_add(uint32_t context_id, CGRect rect, unsigned int z,
                      const struct vd_layer_surface_info *surface,
                      const struct vd_layer_surface_info *base)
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
    content_dirty = YES;
    vd_set_base_surface(layer, context_id, rect, base);
    if (surface && surface->surface_id)
    {
        layer->surface = *surface;
        if (getenv("VD_LAYER_DEBUG"))
            fprintf(stderr, "vd_layer_host: cid %u surface %u dest %d,%d %ux%u base %u valid %d\n",
                    context_id, layer->surface.surface_id, layer->surface.dest_x,
                    layer->surface.dest_y, layer->surface.dest_width,
                    layer->surface.dest_height, layer->base_surface.surface_id, layer->base_valid);
    }
    /* A zero surface id means the producer has not published a frame yet (or
     * the window is being hidden); keep the last cached content surface. */
}

static void vd_do_update(uint32_t context_id, CGRect rect, unsigned int z, int visible,
                         const struct vd_layer_surface_info *surface,
                         const struct vd_layer_surface_info *base)
{
    struct vd_host_layer *layer = vd_find_layer(context_id);
    BOOL changed = NO;

    if (!layer)
    {
        layer = vd_insert_layer(context_id);
        if (!layer) return;
        layout_dirty = YES;
        changed = YES;
    }
    else if (layer->z != z)
        layout_dirty = YES;

    /* The server posts one message per layer change, and a partial frame
     * needs two requests (surface + damage).  Both messages can carry the
     * same layer state by the time the host processes the first one; do not
     * render the same frame twice. */
    if (layer->rect.origin.x != rect.origin.x || layer->rect.origin.y != rect.origin.y ||
        layer->rect.size.width != rect.size.width ||
        layer->rect.size.height != rect.size.height ||
        layer->z != z || layer->visible != (visible ? YES : NO))
        changed = YES;
    if (surface && surface->surface_id &&
        (layer->surface.surface_id != surface->surface_id ||
         layer->surface.seq != surface->seq))
        changed = YES;
    if (base &&
        (layer->base_valid != (base->surface_id != 0) ||
         layer->base_surface.surface_id != base->surface_id ||
         layer->base_surface.seq != base->seq))
        changed = YES;

    layer->rect = rect;
    layer->z = z;
    layer->visible = visible ? YES : NO;
    if (surface && surface->surface_id)
        layer->surface = *surface;
    vd_set_base_surface(layer, context_id, rect, base);
    content_dirty |= changed;
}

static void vd_do_refresh(uint32_t context_id)
{
    struct vd_host_layer *layer = vd_find_layer(context_id);

    if (!layer) return;

    if (vd_metal_mode())
    {
        layout_dirty = YES;
        return;
    }

    if (layer->attached && layer->layer)
        vd_msg_void(layer->layer, "removeFromSuperlayer");
    vd_release(layer->layer);
    layer->layer = NULL;
    layer->attached = NO;
    layout_dirty = YES;
    content_dirty = YES;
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

    /* Keep the last full-window surface cached while a window is minimized or
     * hidden.  The producer unregisters the layer in that state and
     * re-registers the same context id on restore; the cached base surface
     * lets the host draw the window frame around the client drawable again
     * without waiting for a GDI flush. */
    if (vd_metal_mode())
    {
        /* Drop the retained front/back textures of a gone layer; a merely
         * minimized window is re-added by the next update and gets a fresh
         * front from the producer's last surface. */
        vd_metal_host_forget_layer(context_id);
        layer->visible = NO;
        layer->surface.surface_id = 0;
        layout_dirty = YES;
        content_dirty = YES;
        return;
    }

    if (layer->attached && layer->layer)
        vd_msg_void(layer->layer, "removeFromSuperlayer");
    vd_release(layer->layer);

    if (index + 1 < host_layer_count)
        memmove(&host_layers[index], &host_layers[index + 1],
                (host_layer_count - index - 1) * sizeof(*host_layers));
    host_layer_count--;
    layout_dirty = YES;
    content_dirty = YES;
}

struct vd_request
{
    uint32_t context_id;
    CGRect rect;
    unsigned int z;
    int visible;
    void *window;
    CGSize size;
    CGImageRef image;
    struct vd_layer_surface_info surface;
    struct vd_layer_surface_info base;
    int has_base;                /* request carries an explicit base description */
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

/* Layer state requests (add/update/remove/refresh) carry no pointers and may
 * be delivered asynchronously, in order.  The producer can publish several
 * window positions before the main thread gets to run: batching them keeps
 * the window thread (which also handles the mouse input) from blocking on a
 * Metal frame, and the coalesced render below then draws only the newest
 * state. */
static void vd_run_request_async(void *context)
{
    struct vd_request *request = context;
    id pool = vd_autorelease_pool();

    request->handler(request);
    vd_sync();
    vd_msg_void(pool, "drain");
    free(request);
}

static void vd_submit_async(struct vd_request *request)
{
    if (!request) return;
    if (pthread_main_np())
        vd_run_request_async(request);
    else
        dispatch_async_f(dispatch_get_main_queue(), request, vd_run_request_async);
}

static void vd_handle_add(struct vd_request *request)
{
    vd_do_add(request->context_id, request->rect, request->z, &request->surface,
              request->has_base ? &request->base : NULL);
}

static void vd_handle_update(struct vd_request *request)
{
    vd_do_update(request->context_id, request->rect, request->z, request->visible,
                 &request->surface, request->has_base ? &request->base : NULL);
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
    content_dirty = YES;
}

static void vd_handle_set_window(struct vd_request *request)
{
    /* An explicit NULL means "detach and stay detached"; a non-NULL window
     * re-enables the fallback discovery path. */
    auto_bind = request->window != NULL;
    vd_bind_window(request->window);
    layout_dirty = YES;
}

static void vd_handle_set_desktop_size(struct vd_request *request)
{
    if (request->size.width == desktop_size.width &&
        request->size.height == desktop_size.height)
        return;

    desktop_size = request->size;
    layout_dirty = YES;
}

static void vd_handle_set_background(struct vd_request *request)
{
    if (request->window != desktop_window) return;
    if (request->image == desktop_background) return;

    if (request->image) CGImageRetain(request->image);
    if (desktop_background) CGImageRelease(desktop_background);
    desktop_background = request->image;

    if (desktop_content)
        vd_msg_set_id(desktop_content, "setContents:", (id)desktop_background);
    if (vd_metal_mode())
        vd_metal_host_set_background(desktop_window, desktop_background);
    /* A new background must be drawn even when no layer changed. */
    content_dirty = YES;
}

static void vd_handle_content_resized(struct vd_request *request)
{
    /* Cocoa reports the new content size synchronously; do not wait for the
     * Win32 frame round trip.  The render still runs from vd_run_request()'s
     * vd_sync(), so no wineserver call is made here. */
    if (request->size.width >= 1.0 && request->size.height >= 1.0)
    {
        desktop_content_size = request->size;
        desktop_content_size_valid = YES;
    }
    if (vd_metal_mode())
        vd_metal_host_set_content_size(request->window, request->size);
    content_dirty = YES;
}

static struct vd_request *vd_alloc_request(uint32_t context_id)
{
    struct vd_request *request = calloc(1, sizeof(*request));

    if (!request) return NULL;
    request->context_id = context_id;
    return request;
}

void macdrv_host_layer_add(uint32_t context_id, CGRect rect, unsigned int z,
                           const struct vd_layer_surface_info *surface,
                           const struct vd_layer_surface_info *base)
{
    struct vd_request *request;

    if (!context_id) return;
    if (!(request = vd_alloc_request(context_id))) return;

    request->rect = rect;
    request->z = z;
    if (surface) request->surface = *surface;
    if (base)
    {
        request->base = *base;
        request->has_base = 1;
    }
    request->handler = vd_handle_add;
    vd_submit_async(request);
}

void macdrv_host_layer_update(uint32_t context_id, CGRect rect, unsigned int z, int visible,
                              const struct vd_layer_surface_info *surface,
                              const struct vd_layer_surface_info *base)
{
    struct vd_request *request;

    if (!context_id) return;
    if (!(request = vd_alloc_request(context_id))) return;

    request->rect = rect;
    request->z = z;
    request->visible = visible;
    if (surface) request->surface = *surface;
    if (base)
    {
        request->base = *base;
        request->has_base = 1;
    }
    request->handler = vd_handle_update;
    vd_submit_async(request);
}

void macdrv_host_layer_remove(uint32_t context_id)
{
    struct vd_request *request;

    if (!context_id) return;
    if (!(request = vd_alloc_request(context_id))) return;

    request->handler = vd_handle_remove;
    vd_submit_async(request);
}

void macdrv_host_layer_refresh(uint32_t context_id)
{
    struct vd_request *request;

    if (!context_id) return;
    if (!(request = vd_alloc_request(context_id))) return;

    request->handler = vd_handle_refresh;
    vd_submit_async(request);
}

void macdrv_host_layer_update_all(void)
{
    struct vd_request *request;

    if (!(request = vd_alloc_request(0))) return;

    request->handler = vd_handle_update_all;
    vd_submit_async(request);
}

void macdrv_host_layer_set_window(void *window)
{
    struct vd_request request;

    memset(&request, 0, sizeof(request));
    request.window = window;
    request.handler = vd_handle_set_window;
    vd_submit(&request);
}

void macdrv_host_layer_set_desktop_size(CGSize size)
{
    struct vd_request request;

    memset(&request, 0, sizeof(request));
    request.size = size;
    request.handler = vd_handle_set_desktop_size;
    vd_submit(&request);
}

void macdrv_host_layer_set_background(void *window, CGImageRef image)
{
    struct vd_request request;

    memset(&request, 0, sizeof(request));
    request.window = window;
    request.image = image;
    request.handler = vd_handle_set_background;
    vd_submit(&request);
}

void macdrv_host_layer_content_resized(void *window, CGSize size)
{
    struct vd_request request;

    if (!window || window != desktop_window) return;
    if (size.width < 1.0 || size.height < 1.0) return;

    /* Snap to whole points: the drawable is an integral number of pixels, so
     * a fractional content size would leave a one-pixel uncovered edge. */
    size.width = floor(size.width + 0.5);
    size.height = floor(size.height + 0.5);

    memset(&request, 0, sizeof(request));
    request.window = window;
    request.size = size;
    request.handler = vd_handle_content_resized;
    vd_submit(&request);
}

/* The compositor is otherwise damage-driven; an FPS overlay needs a steady
 * frame source while it is visible.  A main-queue dispatch timer requests a
 * render at 30 Hz and is cancelled as soon as the HUD is switched off. */
static dispatch_source_t hud_refresh_timer;

static void vd_hud_refresh(void *context)
{
    (void)context;
    if (!vd_metal_mode()) return;
    content_dirty = YES;
    vd_sync();
}

static void vd_hud_refresh_update(BOOL enable)
{
    if (enable && !hud_refresh_timer)
    {
        hud_refresh_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0,
                                                   dispatch_get_main_queue());
        if (hud_refresh_timer)
        {
            dispatch_source_set_timer(hud_refresh_timer,
                                      dispatch_time(DISPATCH_TIME_NOW, 0),
                                      NSEC_PER_SEC / 30, NSEC_PER_SEC / 60);
            dispatch_source_set_event_handler_f(hud_refresh_timer, vd_hud_refresh);
            dispatch_resume(hud_refresh_timer);
        }
    }
    else if (!enable && hud_refresh_timer)
    {
        dispatch_source_cancel(hud_refresh_timer);
        dispatch_release(hud_refresh_timer);
        hud_refresh_timer = NULL;
    }
}

BOOL macdrv_host_layer_metal_available(void)
{
    return desktop_window != NULL && vd_metal_mode();
}

BOOL macdrv_host_layer_metalfx_supported(void)
{
    return macdrv_host_layer_metal_available() && vd_metal_host_metalfx_supported();
}

BOOL macdrv_host_layer_metalfx_enabled(void)
{
    return macdrv_host_layer_metal_available() && vd_metal_host_metalfx_enabled();
}

BOOL macdrv_host_layer_set_metalfx(BOOL enable)
{
    if (!macdrv_host_layer_metal_available()) return NO;
    if (!vd_metal_host_set_metalfx(enable)) return NO;

    /* Re-render now so the menu toggle takes effect on a static desktop. */
    content_dirty = YES;
    vd_sync();
    return YES;
}

BOOL macdrv_host_layer_hud_enabled(void)
{
    return macdrv_host_layer_metal_available() && vd_metal_host_hud_enabled();
}

void macdrv_host_layer_set_hud(BOOL enable)
{
    if (!macdrv_host_layer_metal_available()) return;

    vd_metal_host_set_hud(enable);
    vd_hud_refresh_update(enable);
    content_dirty = YES;
    vd_sync();
}

BOOL macdrv_virtual_desktop_view_to_win(void *window, CGPoint *point)
{
    CGRect content;
    CGSize base;
    double scale;
    CGPoint offset;
    double rs = vd_layer_scale();
    CGPoint view = *point;

    /* Called from Cocoa's main thread while handling an input event. */
    if (!pthread_main_np()) return FALSE;
    if (!window || window != desktop_window) return FALSE;
    if (!vd_content_geometry(&content, &base, &scale, &offset)) return FALSE;
    if (scale < 0.001 || rs < 0.01) return FALSE;

    point->x = (point->x - offset.x) / scale * rs;
    point->y = (point->y - offset.y) / scale * rs;

    if (getenv("VD_LAYER_DEBUG"))
    {
        fprintf(stderr, "vd_layer_host: view_to_win view %g,%g content %gx%g base %gx%g "
                "scale %g offset %g,%g contentsScale %g -> %g,%g\n",
                view.x, view.y, content.size.width, content.size.height,
                base.width, base.height, scale, offset.x, offset.y, rs,
                point->x, point->y);
        fflush(stderr);
    }
    return TRUE;
}
