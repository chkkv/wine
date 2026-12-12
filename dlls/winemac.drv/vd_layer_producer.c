/*
 * MACDRV virtual desktop layer producer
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
 * Producer side of the cross-process virtual desktop compositor (module M2).
 *
 * A layer context is a CAContext holding one root layer.  Its context id is
 * stable for the lifetime of the context and can be handed to the desktop
 * process, which attaches it with a CALayerHost.
 *
 * The preferred presentation path uses a CAMetalLayer as the root layer.  A
 * new drawable is obtained for every window surface flush and the BGRA window
 * pixels are written straight into the IOSurface backing that drawable, so
 * the window server composites GPU memory.  No CGImage is created and Core
 * Animation does not have to decode or convert an image per frame.
 *
 * When Metal is not available (or VD_LAYER_CPU=1 is set) the root layer is a
 * plain CALayer and the original CGImage path is used.  Callers detect the
 * fallback through the return value of macdrv_update_layer_pixels().
 *
 * This file is deliberately plain C (and not Objective-C) so that it can be
 * added to SOURCES as a .c file without any special build flags.  The few
 * Objective-C messages which are needed are sent through the runtime API.
 *
 * Self-test build (does not need a Wine prefix, see main() at the bottom):
 *
 *     clang -O2 -DHAVE_CONFIG_H=0 -DVD_LAYER_PRODUCER_SELFTEST \
 *         -o /tmp/vd_layer_producer_selftest vd_layer_producer.c \
 *         -framework CoreFoundation -framework CoreGraphics \
 *         -framework Foundation -framework QuartzCore -framework Metal
 *
 *     /tmp/vd_layer_producer_selftest --color red --seconds 60
 */

#if 0
#pragma makedep unix
#endif

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "vd_layer_producer.h"

#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurface.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <objc/message.h>
#include <objc/runtime.h>

#define VD_MAX_CONTEXTS 64

/* Number of IOSurfaces per context.  The host samples the surface registered
 * for the previous frame while the producer writes the next one, so a small
 * ring avoids overwriting a surface which is still being read. */
#define VD_SURFACE_RING 3

/* Giving up on the GPU after this many consecutive nextDrawable failures
 * keeps a broken Metal layer from showing a frozen window forever. */
#define VD_MAX_DRAWABLE_FAILURES 30

/* Default number of published frames between two full-frame uploads of the
 * shared-surface path.  The per-slot damage accumulation makes a full frame
 * unnecessary in theory, but a single GDI draw path which fails to report its
 * damage would leave stale pixels in a ring slot forever; a periodic full
 * upload bounds that to one interval.  VD_DIRTY_FULL_INTERVAL overrides it
 * and 0 disables the periodic fallback. */
#define VD_DIRTY_FULL_INTERVAL_DEFAULT 120

/* Upload statistics of the shared-surface path.  They are printed once per
 * second when VD_LAYER_DEBUG is set so that the cost of the producer can be
 * measured before and after the frame pacing and dirty-upload changes. */
static uint64_t     vd_stat_period_start;
static uint64_t     vd_stat_bytes;
static unsigned int vd_stat_frames;
static unsigned int vd_stat_partial_frames;
static unsigned int vd_stat_full_frames;

/* MTLPixelFormatBGRA8Unorm, from <Metal/MTLPixelFormat.h>.  The Metal
 * headers are Objective-C only, so keep the value here instead of pulling
 * them into this C file. */
#define VD_MTL_PIXEL_FORMAT_BGRA8_UNORM 80

typedef struct
{
    uint64_t x, y, z;
} vd_mtl_origin;

typedef struct
{
    uint64_t width, height, depth;
} vd_mtl_size;

typedef struct
{
    vd_mtl_origin origin;
    vd_mtl_size   size;
} vd_mtl_region;

/* Buffer-age state of one surface of the ring.  @damage is the union of the
 * regions which changed after the slot was last written, in surface device
 * pixels.  @full means the slot content is not known to be valid (new ring,
 * resize, a frame without damage information) and the next write must cover
 * the whole surface. */
struct vd_slot_state
{
    struct vd_layer_damage damage;
    unsigned int           written_frame;    /* publish counter at the last write */
    unsigned int           last_full_frame;  /* publish counter of the last full write */
    BOOL                   full;
};

typedef id   (*vd_mtl_device_fn)(void);
typedef void (*vd_replace_region_fn)(id, SEL, vd_mtl_region, unsigned long, const void *, unsigned long);

struct vd_layer_context
{
    uint32_t    id;
    id          context;    /* CAContext* */
    id          layer;      /* root layer (CAMetalLayer or CALayer) */
    id          device;     /* MTLDevice for GPU contexts */
    CGImageRef  image;      /* currently installed CPU contents */
    unsigned int width;     /* current drawable size in device pixels */
    unsigned int height;
    double      scale;      /* device pixels per point */
    unsigned int drawable_failures;
    BOOL        gpu;
    BOOL        opaque;
    BOOL        geometry_valid;

    /* Cross-process shared surfaces.  The desktop host looks these up with
     * IOSurfaceLookup() and composites them with Metal. */
    IOSurfaceRef surface[VD_SURFACE_RING];
    unsigned int surface_width;     /* grow-only allocation, >= content size */
    unsigned int surface_height;
    unsigned int content_width;     /* current window content inside the ring */
    unsigned int content_height;
    unsigned int surface_index;

    /* Dirty-rectangle upload (buffer age) state.  The producer writes one
     * frame at a time into the next slot of the ring; every other slot
     * accumulates the damage it missed so that reusing it later only has to
     * copy the rectangle which actually changed in the meantime. */
    struct vd_slot_state slots[VD_SURFACE_RING];
    unsigned int publish_count;
    unsigned int last_write_slot;
    BOOL         last_write_valid;
    unsigned int partial_uploads;
    unsigned int full_uploads;
    unsigned int switch_full_uploads;   /* full writes which moved to a new slot */
    unsigned int same_slot_partials;    /* partial writes into the previous slot */
};

static struct vd_layer_context vd_contexts[VD_MAX_CONTEXTS];
static pthread_mutex_t vd_contexts_mutex = PTHREAD_MUTEX_INITIALIZER;
static id vd_shared_device;


/* ------------------------------------------------------------------------- */
/* Small helpers                                                             */
/* ------------------------------------------------------------------------- */

static BOOL vd_debug_enabled(void)
{
    static int enabled = -1;

    if (enabled < 0)
    {
        const char *value = getenv("VD_LAYER_DEBUG");
        enabled = value && value[0] && strcmp(value, "0") ? 1 : 0;
    }
    return enabled ? YES : NO;
}

static void vd_debug(const char *format, ...)
{
    va_list args;

    if (!vd_debug_enabled()) return;
    va_start(args, format);
    fprintf(stderr, "vd_layer_producer: ");
    vfprintf(stderr, format, args);
    fprintf(stderr, "\n");
    va_end(args);
    fflush(stderr);
}

static uint64_t vd_now_ns(void)
{
    struct timespec now;

    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000000000ull + now.tv_nsec;
}

/* Account one frame copied into a shared IOSurface and print the sustained
 * upload rate once per second.  @partial is TRUE when only the damage
 * rectangle was copied. */
static void vd_stats_add_frame(size_t bytes, BOOL partial)
{
    uint64_t now = vd_now_ns();
    double seconds;

    vd_stat_bytes += bytes;
    vd_stat_frames++;
    if (partial) vd_stat_partial_frames++;
    else vd_stat_full_frames++;

    if (!vd_stat_period_start)
    {
        vd_stat_period_start = now;
        return;
    }
    if (now - vd_stat_period_start < 1000000000ull) return;

    seconds = (double)(now - vd_stat_period_start) / 1e9;
    if (vd_debug_enabled())
        vd_debug("upload stats: %.1f frames/s (%.1f partial, %.1f full), %.1f MB/s, "
                 "%.1f kB/frame (%u frames, %llu bytes)",
                 (double)vd_stat_frames / seconds,
                 (double)vd_stat_partial_frames / seconds,
                 (double)vd_stat_full_frames / seconds,
                 (double)vd_stat_bytes / seconds / (1024.0 * 1024.0),
                 vd_stat_frames ? (double)vd_stat_bytes / (double)vd_stat_frames / 1024.0 : 0.0,
                 vd_stat_frames, (unsigned long long)vd_stat_bytes);
    vd_stat_period_start = now;
    vd_stat_bytes = 0;
    vd_stat_frames = 0;
    vd_stat_partial_frames = 0;
    vd_stat_full_frames = 0;
}

/* ------------------------------------------------------------------------- */
/* Minimal Objective-C runtime helpers                                       */
/* ------------------------------------------------------------------------- */

static id vd_object_class(const char *name)
{
    return (id)objc_getClass(name);
}

static BOOL vd_responds_to_selector(id object, const char *selector)
{
    if (!object) return NO;
    return ((BOOL (*)(id, SEL, SEL))objc_msgSend)(object,
            sel_registerName("respondsToSelector:"), sel_registerName(selector));
}

static id vd_send_id(id object, const char *selector)
{
    return ((id (*)(id, SEL))objc_msgSend)(object, sel_registerName(selector));
}

static unsigned long vd_send_ulong(id object, const char *selector)
{
    return ((unsigned long (*)(id, SEL))objc_msgSend)(object, sel_registerName(selector));
}

static uint32_t vd_send_uint32(id object, const char *selector)
{
    return ((uint32_t (*)(id, SEL))objc_msgSend)(object, sel_registerName(selector));
}

static void vd_send_void(id object, const char *selector)
{
    ((void (*)(id, SEL))objc_msgSend)(object, sel_registerName(selector));
}

static void vd_send_void_id(id object, const char *selector, id argument)
{
    ((void (*)(id, SEL, id))objc_msgSend)(object, sel_registerName(selector), argument);
}

static void vd_send_void_bool(id object, const char *selector, BOOL argument)
{
    ((void (*)(id, SEL, BOOL))objc_msgSend)(object, sel_registerName(selector), argument);
}

static void vd_send_void_ulong(id object, const char *selector, unsigned long argument)
{
    ((void (*)(id, SEL, unsigned long))objc_msgSend)(object, sel_registerName(selector), argument);
}

static void vd_send_void_double(id object, const char *selector, double argument)
{
    ((void (*)(id, SEL, double))objc_msgSend)(object, sel_registerName(selector), argument);
}

static double vd_send_double(id object, const char *selector)
{
    return ((double (*)(id, SEL))objc_msgSend)(object, sel_registerName(selector));
}

static void vd_send_void_point(id object, const char *selector, CGPoint argument)
{
    ((void (*)(id, SEL, CGPoint))objc_msgSend)(object, sel_registerName(selector), argument);
}

static void vd_send_void_size(id object, const char *selector, CGSize argument)
{
    ((void (*)(id, SEL, CGSize))objc_msgSend)(object, sel_registerName(selector), argument);
}

static void vd_send_void_rect(id object, const char *selector, CGRect argument)
{
    ((void (*)(id, SEL, CGRect))objc_msgSend)(object, sel_registerName(selector), argument);
}

static id vd_object_retain(id object)
{
    return vd_send_id(object, "retain");
}

static void vd_object_release(id object)
{
    if (object) vd_send_void(object, "release");
}

static id vd_autorelease_pool_push(void)
{
    id pool_class = vd_object_class("NSAutoreleasePool");
    if (!pool_class) return NULL;
    return vd_send_id(pool_class, "new");
}

static void vd_autorelease_pool_pop(id pool)
{
    if (pool) vd_send_void(pool, "drain");
}

/* The window server connection used by CAContext.  Resolved dynamically so
 * that neither the Wine dll nor the self-test binary needs to link against
 * the private SkyLight framework. */
typedef uint32_t (*vd_cgs_main_connection_id_fn)(void);

static uint32_t vd_main_connection_id(void)
{
    static uint32_t connection;

    if (!connection)
    {
        void *handle = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight",
                              RTLD_LAZY);
        vd_cgs_main_connection_id_fn get_main_connection_id =
                handle ? (vd_cgs_main_connection_id_fn)dlsym(handle, "CGSMainConnectionID") : NULL;

        if (get_main_connection_id)
            connection = get_main_connection_id();
    }
    return connection;
}

/* All mutation of the layer tree goes through a disabled-action transaction
 * which is flushed immediately; otherwise changes would only reach the window
 * server on a later run loop iteration (or not at all in a process without a
 * run loop). */
static void vd_transaction_begin(void)
{
    id transaction_class = vd_object_class("CATransaction");

    if (!transaction_class) return;
    vd_send_void(transaction_class, "begin");
    vd_send_void_bool(transaction_class, "setDisableActions:", YES);
}

static void vd_transaction_commit(void)
{
    id transaction_class = vd_object_class("CATransaction");

    if (!transaction_class) return;
    vd_send_void(transaction_class, "commit");
    vd_send_void(transaction_class, "flush");
}

/* ------------------------------------------------------------------------- */
/* Metal helpers                                                             */
/* ------------------------------------------------------------------------- */

static id vd_metal_device(void)
{
    if (!vd_shared_device)
    {
        vd_mtl_device_fn create_device;

        create_device = (vd_mtl_device_fn)dlsym(RTLD_DEFAULT, "MTLCreateSystemDefaultDevice");
        if (create_device)
            vd_shared_device = (id)create_device();
    }
    return vd_shared_device;
}

static BOOL vd_force_cpu(void)
{
    const char *value = getenv("VD_LAYER_CPU");

    return value && value[0] && strcmp(value, "0") ? YES : NO;
}

/* The desktop host can still fall back to the original CALayerHost path.
 * When that mode is selected the producer keeps uploading frames into the
 * CAContext drawable and does not create shared IOSurfaces. */
static BOOL vd_legacy_compositor(void)
{
    const char *value = getenv("VD_COMPOSITOR");

    if (vd_force_cpu()) return YES;
    return value && !strcmp(value, "legacy");
}

/* Partial uploads are enabled by default; VD_DIRTY_UPLOAD=0 restores the
 * previous behaviour of copying the whole window into every surface. */
static BOOL vd_dirty_upload_enabled(void)
{
    static int enabled = -1;

    if (enabled < 0)
    {
        const char *value = getenv("VD_DIRTY_UPLOAD");

        enabled = (!value || !value[0] || strcmp(value, "0")) ? 1 : 0;
    }
    return enabled ? YES : NO;
}

/* Number of published frames between two forced full-frame uploads.  Zero
 * disables the periodic fallback (the per-slot damage accumulation is then
 * the only source of truth). */
static unsigned int vd_full_interval(void)
{
    static int interval = -1;

    if (interval < 0)
    {
        const char *value = getenv("VD_DIRTY_FULL_INTERVAL");

        interval = value && value[0] ? atoi(value) : VD_DIRTY_FULL_INTERVAL_DEFAULT;
        if (interval < 0) interval = 0;
    }
    return (unsigned int)interval;
}

/* ------------------------------------------------------------------------- */
/* Damage rectangles                                                         */
/* ------------------------------------------------------------------------- */

static void vd_damage_reset(struct vd_layer_damage *damage)
{
    damage->x = damage->y = 0;
    damage->width = damage->height = 0;
}

static BOOL vd_damage_empty(const struct vd_layer_damage *damage)
{
    return !damage->width || !damage->height;
}


/* Clip @damage to @width x @height.  An out-of-bounds or empty result makes
 * the rectangle empty, which forces a full upload. */
static void vd_damage_clip(struct vd_layer_damage *damage, unsigned int width, unsigned int height)
{
    int x0, y0, x1, y1;

    if (vd_damage_empty(damage))
    {
        vd_damage_reset(damage);
        return;
    }

    x0 = damage->x < 0 ? 0 : damage->x;
    y0 = damage->y < 0 ? 0 : damage->y;
    x1 = damage->x + (int)damage->width;
    y1 = damage->y + (int)damage->height;
    if (x1 > (int)width) x1 = (int)width;
    if (y1 > (int)height) y1 = (int)height;
    if (x1 <= x0 || y1 <= y0)
    {
        vd_damage_reset(damage);
        return;
    }

    damage->x = x0;
    damage->y = y0;
    damage->width = (unsigned int)(x1 - x0);
    damage->height = (unsigned int)(y1 - y0);
}

/* Create one global BGRA IOSurface which both this process and the desktop
 * process can map.  The producer keeps a reference; the host only needs the
 * 32-bit IOSurfaceID and calls IOSurfaceLookup() on it. */
static IOSurfaceRef vd_create_surface(unsigned int width, unsigned int height)
{
    CFMutableDictionaryRef properties;
    IOSurfaceRef surface;
    CFNumberRef number;
    int value;

    if (!width || !height) return NULL;

    properties = CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
                                           &kCFTypeDictionaryKeyCallBacks,
                                           &kCFTypeDictionaryValueCallBacks);
    if (!properties) return NULL;

    value = width;
    if ((number = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &value)))
    {
        CFDictionarySetValue(properties, kIOSurfaceWidth, number);
        CFRelease(number);
    }
    value = height;
    if ((number = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &value)))
    {
        CFDictionarySetValue(properties, kIOSurfaceHeight, number);
        CFRelease(number);
    }
    value = 4;
    if ((number = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &value)))
    {
        CFDictionarySetValue(properties, kIOSurfaceBytesPerElement, number);
        CFRelease(number);
    }
    value = 'BGRA';
    if ((number = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &value)))
    {
        CFDictionarySetValue(properties, kIOSurfacePixelFormat, number);
        CFRelease(number);
    }

    /* IOSurfaceLookup() only finds a surface which is published in the
     * global surface registry.  The key is deprecated on modern systems but
     * remains the only cross-process lookup mechanism. */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    CFDictionarySetValue(properties, kIOSurfaceIsGlobal, kCFBooleanTrue);
#pragma clang diagnostic pop

    surface = IOSurfaceCreate(properties);
    CFRelease(properties);
    return surface;
}

static void vd_release_surfaces(struct vd_layer_context *context)
{
    unsigned int i;

    for (i = 0; i < VD_SURFACE_RING; i++)
    {
        if (context->surface[i]) CFRelease(context->surface[i]);
        context->surface[i] = NULL;
        vd_damage_reset(&context->slots[i].damage);
        context->slots[i].written_frame = 0;
        context->slots[i].full = TRUE;
    }
    context->surface_width = 0;
    context->surface_height = 0;
    context->content_width = 0;
    context->content_height = 0;
    context->surface_index = 0;
    context->publish_count = 0;
}

/* The IOSurfaces of a ring are allocated in a grow-only high-water size.
 * A resize within the allocation only changes the content subrect copied
 * into the top-left corner, so the ring and its IOSurface ids stay stable;
 * only a window which grows beyond the allocation needs a new ring.  Coarse
 * rounding bounds the number of allocations while a window is enlarged. */
#define VD_SURFACE_ALLOC_STEP 128

static unsigned int vd_alloc_surface_size(unsigned int size, unsigned int current)
{
    unsigned int allocated = (size + VD_SURFACE_ALLOC_STEP - 1) & ~(VD_SURFACE_ALLOC_STEP - 1);

    return allocated < current ? current : allocated;
}

/* Copy a top-down 32bpp BGRA window surface into the next surface of the
 * ring and describe it for the desktop host.  Called on the main thread.
 *
 * On a partial upload only @damage (unioned with the damage the target slot
 * accumulated while it was not the write target) is copied; every other row
 * of the slot still holds the correct pixels from the last time the slot was
 * written.  A full upload is used whenever that invariant cannot be trusted:
 * a new ring, an unknown damage rectangle, an early slot reuse (the host may
 * still be sampling the slot) and the periodic VD_DIRTY_FULL_INTERVAL
 * fallback. */
static BOOL vd_upload_surface(struct vd_layer_context *context, const void *pixels,
                              size_t stride, unsigned int width, unsigned int height,
                              const struct vd_layer_damage *damage, BOOL full_frame,
                              struct vd_layer_surface_info *info)
{
    IOSurfaceRef surface;
    unsigned char *base;
    size_t row_bytes = (size_t)width * 4, dst_stride;
    struct vd_layer_damage region = {0};
    BOOL full = TRUE;
    BOOL same_slot = FALSE;
    BOOL new_ring = FALSE;
    BOOL content_changed = FALSE;
    BOOL had_previous = FALSE;
    unsigned int y, index, i, interval, previous_slot = 0;
    size_t bytes;

    memset(info, 0, sizeof(*info));

    if (!context->surface[0] ||
        width > context->surface_width || height > context->surface_height)
    {
        unsigned int alloc_width = vd_alloc_surface_size(width, context->surface_width);
        unsigned int alloc_height = vd_alloc_surface_size(height, context->surface_height);

        new_ring = TRUE;
        vd_release_surfaces(context);
        for (i = 0; i < VD_SURFACE_RING; i++)
        {
            context->surface[i] = vd_create_surface(alloc_width, alloc_height);
            if (!context->surface[i])
            {
                vd_release_surfaces(context);
                return FALSE;
            }
        }
        context->surface_width = alloc_width;
        context->surface_height = alloc_height;
        context->content_width = width;
        context->content_height = height;
        context->surface_index = 0;
        context->last_write_slot = 0;
        context->last_write_valid = FALSE;
        for (i = 0; i < VD_SURFACE_RING; i++)
        {
            vd_damage_reset(&context->slots[i].damage);
            context->slots[i].full = TRUE;
            context->slots[i].written_frame = 0;
            context->slots[i].last_full_frame = 0;
        }
        vd_debug("context %u allocated ring %ux%u for content %ux%u",
                 context->id, alloc_width, alloc_height, width, height);
    }
    else if (context->content_width != width || context->content_height != height)
    {
        /* The ring is kept; only the subrect and destination change.  Rows
         * outside the old content are not trustworthy in any slot, so force
         * every slot to be written at the new size before relying on the
         * buffer age again. */
        content_changed = TRUE;
        context->content_width = width;
        context->content_height = height;
        for (i = 0; i < VD_SURFACE_RING; i++)
        {
            vd_damage_reset(&context->slots[i].damage);
            context->slots[i].full = TRUE;
        }
        vd_debug("context %u content resize %ux%u in ring %ux%u", context->id,
                 width, height, context->surface_width, context->surface_height);
    }

    context->publish_count++;
    interval = vd_full_interval();

    /* A partial upload is only correct if the target slot already contains
     * the previous frame in full.  The producer therefore only writes the
     * slot it wrote last time when the frame is dirty; every switch of slot
     * (first frame, periodic full, resize, D3D/DXMT drawable copy) writes the
     * whole frame into the next slot.  The previous damage-union approach
     * could leave a rotated slot with pixels from several frames ago when a
     * producer path did not report its damage. */
    full = full_frame || new_ring || content_changed || !context->last_write_valid ||
           !damage || vd_damage_empty(damage) || !vd_dirty_upload_enabled();
    if (!full && interval && !(context->publish_count % interval)) full = TRUE;

    if (!full && context->last_write_valid)
    {
        index = context->last_write_slot;
        same_slot = TRUE;
        region = *damage;
        vd_damage_clip(&region, width, height);
        if (vd_damage_empty(&region)) full = TRUE;
    }
    if (full)
    {
        if (context->last_write_valid)
            index = (context->last_write_slot + 1) % VD_SURFACE_RING;
        else
            index = context->surface_index;
        same_slot = FALSE;
        region.x = region.y = 0;
        region.width = width;
        region.height = height;
    }

    context->surface_index = (index + 1) % VD_SURFACE_RING;
    previous_slot = context->last_write_slot;
    had_previous = context->last_write_valid;
    context->last_write_slot = index;
    context->last_write_valid = TRUE;
    surface = context->surface[index];

    if (IOSurfaceLock(surface, 0, NULL) != kIOReturnSuccess) return FALSE;
    base = IOSurfaceGetBaseAddress(surface);
    if (!base)
    {
        IOSurfaceUnlock(surface, 0, NULL);
        return FALSE;
    }

    dst_stride = IOSurfaceGetBytesPerRow(surface);
    if (full && stride == row_bytes && dst_stride == row_bytes)
        memcpy(base, pixels, row_bytes * height);
    else
    {
        for (y = 0; y < region.height; y++)
        {
            const unsigned char *src = (const unsigned char *)pixels +
                                       (size_t)(region.y + y) * stride + (size_t)region.x * 4;
            unsigned char *dst = base + (size_t)(region.y + y) * dst_stride +
                                 (size_t)region.x * 4;

            memcpy(dst, src, (size_t)region.width * 4);
        }
    }
    if (new_ring && vd_debug_enabled())
    {
        uint32_t src_pixel = *(const uint32_t *)pixels;
        uint32_t dst_pixel = *(const uint32_t *)base;

        /* A mismatch means the copy did not reach a freshly created ring;
         * that would let the host sample stale/black memory. */
        if (src_pixel != dst_pixel)
            vd_debug("context %u new ring %ux%u copy mismatch: source %08x surface %08x",
                     context->id, width, height, src_pixel, dst_pixel);
    }
    IOSurfaceUnlock(surface, 0, NULL);

    bytes = (size_t)region.width * 4 * region.height;
    vd_stats_add_frame(bytes, !full);
    if (full)
    {
        context->full_uploads++;
        context->slots[index].last_full_frame = context->publish_count;
        if (had_previous && previous_slot != index) context->switch_full_uploads++;
    }
    else
    {
        context->partial_uploads++;
        context->same_slot_partials++;
    }
    vd_damage_reset(&context->slots[index].damage);
    context->slots[index].full = FALSE;
    context->slots[index].written_frame = context->publish_count;
    /* The other slots are not current any more; a later reuse starts with a
     * full upload (the slot is never used for a partial without the previous
     * frame in it). */
    for (i = 0; i < VD_SURFACE_RING; i++)
        if (i != index) context->slots[i].full = TRUE;

    if (vd_debug_enabled() && (context->publish_count % 120) == 0)
        vd_debug("context %u slots: %u full (%u switch), %u partial (%u same slot), %s",
                 context->id, context->full_uploads, context->switch_full_uploads,
                 context->partial_uploads, context->same_slot_partials,
                 same_slot ? "same slot" : "switched");

    info->surface_id = IOSurfaceGetID(surface);
    info->width = context->surface_width;
    info->height = context->surface_height;
    info->stride = (unsigned int)dst_stride;
    info->format = VD_MTL_PIXEL_FORMAT_BGRA8_UNORM;
    info->slot = index;
    /* Destination of the content inside the layer; surface.c overwrites
     * these with the current window size, which is the content size. */
    info->dest_x = 0;
    info->dest_y = 0;
    info->dest_width = width;
    info->dest_height = height;
    /* Actual uploaded region, in surface coordinates.  surface.c turns this
     * into the set_desktop_layer_damage request (a full region stays 0). */
    info->dirty_x = region.x;
    info->dirty_y = region.y;
    info->dirty_width = region.width;
    info->dirty_height = region.height;

    if (vd_debug_enabled())
    {
        static unsigned int shared_log_count;
        if ((shared_log_count++ % 60) == 0)
            vd_debug("context %u shared surface %u slot %u %ux%u%s region %d,%d %ux%u "
                     "(%u partial / %u full)",
                     context->id, info->surface_id, index, width, height,
                     full ? " (full)" : "", region.x, region.y,
                     region.width, region.height,
                     context->partial_uploads, context->full_uploads);
    }
    return TRUE;
}

/* Create the root layer for a context.  Returns NULL on failure. */
static id vd_create_layer(BOOL *gpu)
{
    id layer_class;
    id layer;

    *gpu = NO;

    if (!vd_force_cpu() && vd_object_class("CAMetalLayer") && vd_metal_device())
    {
        layer_class = vd_object_class("CAMetalLayer");
        layer = vd_send_id(layer_class, "layer");
        if (layer)
        {
            vd_send_void_id(layer, "setDevice:", vd_metal_device());
            vd_send_void_ulong(layer, "setPixelFormat:", VD_MTL_PIXEL_FORMAT_BGRA8_UNORM);
            /* replaceRegion: needs a texture that is not framebuffer-only. */
            vd_send_void_bool(layer, "setFramebufferOnly:", NO);
            vd_send_void_bool(layer, "setOpaque:", YES);
            if (vd_responds_to_selector(layer, "setAllowsNextDrawableTimeout:"))
                vd_send_void_bool(layer, "setAllowsNextDrawableTimeout:", YES);
            *gpu = YES;
            return layer;
        }
    }

    layer_class = vd_object_class("CALayer");
    return layer_class ? vd_send_id(layer_class, "layer") : NULL;
}

/* Push the current pixel size and scale to the root layer.  Safe to call on
 * every frame; Core Animation coalesces unchanged properties. */
static void vd_apply_geometry(struct vd_layer_context *context, const id layer)
{
    CGRect bounds = CGRectMake(0.0, 0.0, context->width / context->scale,
                               context->height / context->scale);

    if (context->gpu)
        vd_send_void_size(layer, "setDrawableSize:",
                          CGSizeMake(context->width, context->height));

    vd_send_void_rect(layer, "setBounds:", bounds);
    if (context->scale != 1.0)
        vd_send_void_double(layer, "setContentsScale:", context->scale);
}

/* Replace a CAMetalLayer root with a plain CALayer when Metal stops
 * producing drawables.  The caller returns FALSE afterwards so the next
 * update uses the CPU fallback. */
static void vd_switch_to_cpu(struct vd_layer_context *context)
{
    id layer_class = vd_object_class("CALayer");
    id layer;

    if (!context->gpu || !layer_class) return;

    layer = vd_send_id(layer_class, "layer");
    if (!layer) return;

    vd_send_void_point(layer, "setAnchorPoint:", CGPointMake(0.0, 0.0));
    vd_send_void_point(layer, "setPosition:", CGPointMake(0.0, 0.0));

    vd_transaction_begin();
    vd_send_void_id(context->context, "setLayer:", layer);
    vd_transaction_commit();

    vd_object_release(context->layer);
    context->layer = vd_object_retain(layer);
    context->gpu = NO;
    context->drawable_failures = 0;
    context->geometry_valid = NO;
    vd_apply_geometry(context, context->layer);
    vd_transaction_begin();
    vd_apply_geometry(context, context->layer);
    vd_transaction_commit();

    fprintf(stderr, "vd_layer_producer: Metal drawable unavailable, falling back to CPU for context %u\n",
            context->id);
}

/* Upload a BGRA frame into the current drawable.  Returns TRUE if the frame
 * was presented, FALSE if the caller should fall back to the CPU path. */
static BOOL vd_update_gpu(struct vd_layer_context *context, const void *pixels,
                          size_t stride, unsigned int width, unsigned int height,
                          BOOL opaque, BOOL geometry_dirty)
{
    id layer = context->layer;
    id drawable;
    id texture;
    vd_mtl_region region;
    vd_replace_region_fn replace_region;

    if (!context->geometry_valid || geometry_dirty)
    {
        vd_debug("context %u geometry %ux%u scale %.2f opaque %d", context->id,
                 width, height, context->scale, opaque);
        vd_transaction_begin();
        vd_apply_geometry(context, layer);
        vd_send_void_bool(layer, "setOpaque:", opaque);
        vd_transaction_commit();
        context->opaque = opaque;
        context->geometry_valid = YES;
    }

    drawable = vd_send_id(layer, "nextDrawable");
    if (!drawable)
    {
        /* The layer may be hidden (the desktop window is minimized or the
         * window is off screen) or the compositor is busy.  Skip this frame
         * and try again on the next flush; never replace the root layer here,
         * because that would permanently degrade a window that is merely
         * hidden for a while. */
        context->drawable_failures++;
        if (context->drawable_failures == VD_MAX_DRAWABLE_FAILURES)
            vd_debug("context %u: no Metal drawable for %u frames, skipping",
                     context->id, context->drawable_failures);
        return TRUE;
    }
    context->drawable_failures = 0;

    texture = vd_send_id(drawable, "texture");
    if (!texture) return TRUE;
    if (geometry_dirty || !context->geometry_valid)
        vd_debug("context %u drawable %lux%lu scale %.2f bounds %.1fx%.1f",
                 context->id, vd_send_ulong(texture, "width"), vd_send_ulong(texture, "height"),
                 context->scale, context->width / context->scale,
                 context->height / context->scale);

    replace_region = (vd_replace_region_fn)objc_msgSend;
    region.origin.x = 0;
    region.origin.y = 0;
    region.origin.z = 0;
    region.size.width = width;
    region.size.height = height;
    region.size.depth = 1;
    replace_region(texture, sel_registerName("replaceRegion:mipmapLevel:withBytes:bytesPerRow:"),
                   region, 0, pixels, stride);

    vd_send_void(drawable, "present");
    return TRUE;
}

/* ------------------------------------------------------------------------- */
/* Context bookkeeping                                                       */
/* ------------------------------------------------------------------------- */

/* Callers must hold vd_contexts_mutex. */
static struct vd_layer_context *vd_find_context(uint32_t cid)
{
    unsigned int i;

    if (!cid) return NULL;

    for (i = 0; i < VD_MAX_CONTEXTS; i++)
    {
        if (vd_contexts[i].id == cid)
            return &vd_contexts[i];
    }
    return NULL;
}

static struct vd_layer_context *vd_alloc_context(uint32_t cid)
{
    unsigned int i;

    for (i = 0; i < VD_MAX_CONTEXTS; i++)
    {
        if (!vd_contexts[i].id)
        {
            memset(&vd_contexts[i], 0, sizeof(vd_contexts[i]));
            vd_contexts[i].id = cid;
            vd_contexts[i].scale = 1.0;
            return &vd_contexts[i];
        }
    }
    return NULL;
}


/* ------------------------------------------------------------------------- */
/* Public API                                                                */
/* ------------------------------------------------------------------------- */

uint32_t macdrv_create_layer_context(double contents_scale)
{
    id pool = vd_autorelease_pool_push();
    id context_class = vd_object_class("CAContext");
    id dictionary_class = vd_object_class("NSDictionary");
    uint32_t connection = vd_main_connection_id();
    uint32_t cid = 0;
    id options = NULL;
    id context = NULL;
    id layer = NULL;
    struct vd_layer_context *entry = NULL;
    BOOL gpu = NO;

    if (contents_scale <= 0.0) contents_scale = 1.0;

    if (!connection || !context_class || !dictionary_class)
        goto done;
    if (!vd_responds_to_selector(context_class, "contextWithCGSConnection:options:"))
        goto done;

    options = vd_send_id(dictionary_class, "dictionary");
    context = ((id (*)(id, SEL, uint32_t, id))objc_msgSend)(context_class,
            sel_registerName("contextWithCGSConnection:options:"), connection, options);
    if (!context)
        goto done;

    cid = vd_send_uint32(context, "contextId");
    if (!cid)
        goto done;

    layer = vd_create_layer(&gpu);
    if (!layer)
    {
        cid = 0;
        goto done;
    }

    vd_send_void_point(layer, "setAnchorPoint:", CGPointMake(0.0, 0.0));
    vd_send_void_point(layer, "setPosition:", CGPointMake(0.0, 0.0));
    vd_send_void_rect(layer, "setBounds:", CGRectZero);

    pthread_mutex_lock(&vd_contexts_mutex);
    entry = vd_alloc_context(cid);
    if (entry)
    {
        entry->context = vd_object_retain(context);
        entry->layer = vd_object_retain(layer);
        entry->device = vd_metal_device() ? vd_object_retain(vd_metal_device()) : NULL;
        entry->gpu = gpu;
        entry->scale = contents_scale;
        entry->opaque = YES;
    }
    pthread_mutex_unlock(&vd_contexts_mutex);

    if (!entry)
    {
        cid = 0;
        goto done;
    }

    vd_transaction_begin();
    vd_send_void_id(context, "setLayer:", layer);
    vd_transaction_commit();

    vd_debug("created context %u (gpu=%d scale=%.2f)", cid, gpu, contents_scale);

done:
    vd_autorelease_pool_pop(pool);
    return cid;
}

int macdrv_layer_context_is_gpu(uint32_t cid)
{
    struct vd_layer_context *entry;
    BOOL gpu = NO;

    if (!cid) return NO;

    pthread_mutex_lock(&vd_contexts_mutex);
    entry = vd_find_context(cid);
    if (entry) gpu = entry->gpu;
    pthread_mutex_unlock(&vd_contexts_mutex);
    return gpu;
}

/* The window surface flush path asks this before pacing frames: only the
 * shared-surface Metal compositor pays for a full-window copy per flush. */
int macdrv_layer_context_uses_shared_surface(void)
{
    return vd_legacy_compositor() ? NO : YES;
}

/* Update the contents scale and fill geometry of a client view's layer tree.
 * The view is off screen, so AppKit does not resize its sublayers (notably
 * the CAMetalLayer of a swap chain) when the window is resized; do it here so
 * that drawableSize/bounds stay in sync with the host. */
static void vd_set_layer_scale(id layer, CGRect bounds, double scale)
{
    id sublayers;
    unsigned long i, count;

    if (!layer) return;

    if (scale > 0.0)
        vd_send_void_double(layer, "setContentsScale:", scale);

    sublayers = vd_send_id(layer, "sublayers");
    if (!sublayers) return;

    count = ((unsigned long (*)(id, SEL))objc_msgSend)(sublayers, sel_registerName("count"));
    for (i = 0; i < count; i++)
    {
        id sublayer = ((id (*)(id, SEL, unsigned long))objc_msgSend)(sublayers,
                            sel_registerName("objectAtIndex:"), i);

        vd_send_void_rect(sublayer, "setFrame:", bounds);
        vd_set_layer_scale(sublayer, bounds, scale);
    }
}

int macdrv_layer_context_attach_view(uint32_t cid, void *view, CGRect frame, double scale, int visible)
{
    id pool;
    id layer;
    id root;
    id superlayer;
    struct vd_layer_context *entry;
    int ret = FALSE;

    if (!cid || !view) return FALSE;

    pool = vd_autorelease_pool_push();

    pthread_mutex_lock(&vd_contexts_mutex);
    entry = vd_find_context(cid);
    if (entry) root = vd_object_retain(entry->layer);
    else root = NULL;
    pthread_mutex_unlock(&vd_contexts_mutex);

    layer = vd_send_id((id)view, "layer");
    if (root && layer)
    {
        superlayer = vd_send_id(layer, "superlayer");

        vd_transaction_begin();
        /* The view is hidden while it has no window (the D3D swap chain only
         * becomes visible through the layer context).  The layer itself must
         * be visible inside the hosted context. */
        vd_send_void_bool(layer, "setHidden:", visible ? NO : YES);
        vd_send_void_rect(layer, "setFrame:", frame);
        vd_send_void_rect(layer, "setBounds:",
                          CGRectMake(0.0, 0.0, frame.size.width, frame.size.height));
        vd_set_layer_scale(layer, CGRectMake(0.0, 0.0, frame.size.width, frame.size.height), scale);
        if (superlayer != root)
            vd_send_void_id(root, "addSublayer:", layer);

        vd_transaction_commit();

        vd_debug("context %u attach client layer frame %.1f,%.1f %.1fx%.1f scale %.2f visible %d%s",
                 cid, frame.origin.x, frame.origin.y, frame.size.width, frame.size.height,
                 scale, visible, superlayer == root ? " (already attached)" : "");
        ret = TRUE;
    }

    if (root) vd_object_release(root);
    vd_autorelease_pool_pop(pool);
    return ret;
}

void macdrv_layer_context_detach_view(void *view)
{
    id pool;
    id layer;

    if (!view) return;

    pool = vd_autorelease_pool_push();
    layer = vd_send_id((id)view, "layer");
    if (layer)
    {
        vd_transaction_begin();
        vd_send_void(layer, "removeFromSuperlayer");
        vd_transaction_commit();
        vd_debug("detached client layer");
    }
    vd_autorelease_pool_pop(pool);
}

int macdrv_update_layer_pixels(uint32_t cid, const void *pixels, size_t stride,
                               unsigned int width, unsigned int height, int opaque,
                               const struct vd_layer_damage *damage, int full_frame,
                               struct vd_layer_surface_info *surface)
{
    id pool;
    id context;
    id layer;
    double scale;
    BOOL gpu;
    BOOL legacy;
    BOOL geometry_dirty = FALSE;
    BOOL presented = FALSE;
    struct vd_layer_context *entry;

    if (surface) memset(surface, 0, sizeof(*surface));
    if (!cid || !pixels || !width || !height) return FALSE;

    pool = vd_autorelease_pool_push();
    legacy = vd_legacy_compositor();

    pthread_mutex_lock(&vd_contexts_mutex);
    entry = vd_find_context(cid);
    if (!entry)
    {
        pthread_mutex_unlock(&vd_contexts_mutex);
        vd_autorelease_pool_pop(pool);
        return FALSE;
    }

    context = vd_object_retain(entry->context);
    layer = vd_object_retain(entry->layer);
    gpu = entry->gpu;
    scale = entry->scale;
    geometry_dirty = (entry->width != width || entry->height != height ||
                      entry->opaque != opaque);
    entry->width = width;
    entry->height = height;
    entry->opaque = opaque;

    if (legacy && gpu && !opaque)
    {
        /* Semi-transparent windows keep the CGImage path on the legacy
         * CALayerHost compositor: Core Animation maps a non-opaque Metal
         * drawable using the screen backing scale, which would render the
         * content at half size in Wine's non-Retina mode.  The Metal host
         * blends shared surfaces itself, so this restriction does not apply
         * to the new compositor. */
        vd_switch_to_cpu(entry);
        gpu = FALSE;
        vd_object_release(layer);
        layer = vd_object_retain(entry->layer);
    }

    if (!legacy)
        presented = vd_upload_surface(entry, pixels, stride, width, height, damage, full_frame != 0, surface);
    else if (gpu)
        presented = vd_update_gpu(entry, pixels, stride, width, height, opaque, geometry_dirty);
    pthread_mutex_unlock(&vd_contexts_mutex);

    (void)scale;
    vd_object_release(layer);
    vd_object_release(context);
    vd_autorelease_pool_pop(pool);
    return presented;
}

void macdrv_update_layer_contents(uint32_t cid, CGImageRef image, CGRect bounds)
{
    id pool;
    id context;
    id layer;
    CGImageRef old_image = NULL;
    struct vd_layer_context *entry;
    unsigned int width, height;
    double scale = 1.0;

    if (!cid) return;

    pool = vd_autorelease_pool_push();

    pthread_mutex_lock(&vd_contexts_mutex);
    entry = vd_find_context(cid);
    if (entry)
    {
        /* Keep the context and layer alive across the transaction even if
         * another thread destroys the context right after we drop the lock. */
        context = vd_object_retain(entry->context);
        layer = vd_object_retain(entry->layer);
        if (entry->gpu)
        {
            /* The caller switched to the CPU path (or the Metal layer never
             * produced a drawable): install a plain CALayer as the root. */
            vd_switch_to_cpu(entry);
            vd_object_release(layer);
            layer = vd_object_retain(entry->layer);
        }
        old_image = entry->image;
        if (image) CGImageRetain(image);
        entry->image = image;
        width = image ? (unsigned int)CGImageGetWidth(image) : (unsigned int)bounds.size.width;
        height = image ? (unsigned int)CGImageGetHeight(image) : (unsigned int)bounds.size.height;
        entry->width = width;
        entry->height = height;
        scale = entry->scale;
        vd_debug("context %u cpu contents %ux%u scale %.2f bounds %.1fx%.1f layerScale %.2f",
                 cid, width, height, scale, width / scale, height / scale,
                 vd_send_double(layer, "contentsScale"));
    }
    pthread_mutex_unlock(&vd_contexts_mutex);

    if (!entry)
    {
        vd_autorelease_pool_pop(pool);
        return;
    }

    /* Keep the bounds change inside the disabled-action transaction: setting
     * it outside would start an implicit bounds animation and can leave the
     * layer at a different presentation scale. */
    vd_transaction_begin();
    vd_send_void_rect(layer, "setBounds:", CGRectMake(0.0, 0.0, width / scale,
                                                      height / scale));
    if (scale != 1.0)
        vd_send_void_double(layer, "setContentsScale:", scale);
    vd_send_void_id(layer, "setContents:", (id)image);
    vd_transaction_commit();

    if (old_image) CGImageRelease(old_image);
    vd_object_release(layer);
    vd_object_release(context);
    vd_autorelease_pool_pop(pool);
}

void macdrv_update_layer_scale(double contents_scale)
{
    id pool;
    unsigned int i;

    if (contents_scale <= 0.0) contents_scale = 1.0;

    pool = vd_autorelease_pool_push();

    pthread_mutex_lock(&vd_contexts_mutex);
    for (i = 0; i < VD_MAX_CONTEXTS; i++)
    {
        struct vd_layer_context *entry = &vd_contexts[i];

        if (!entry->id || entry->scale == contents_scale) continue;
        entry->scale = contents_scale;
        if (entry->width && entry->height)
        {
            vd_transaction_begin();
            vd_apply_geometry(entry, entry->layer);
            vd_transaction_commit();
        }
    }
    pthread_mutex_unlock(&vd_contexts_mutex);

    vd_autorelease_pool_pop(pool);
}

void macdrv_destroy_layer_context(uint32_t cid)
{
    id pool;
    struct vd_layer_context entry;
    struct vd_layer_context *found;

    if (!cid) return;

    pool = vd_autorelease_pool_push();

    pthread_mutex_lock(&vd_contexts_mutex);
    found = vd_find_context(cid);
    if (found)
    {
        entry = *found;
        memset(found, 0, sizeof(*found));
    }
    else
        memset(&entry, 0, sizeof(entry));
    pthread_mutex_unlock(&vd_contexts_mutex);

    if (!entry.id)
    {
        vd_autorelease_pool_pop(pool);
        return;
    }

    /* Invalidate first: this removes the content from every CALayerHost in
     * every process.  Fall back to detaching the layer on older systems. */
    if (vd_responds_to_selector(entry.context, "invalidate"))
        vd_send_void(entry.context, "invalidate");
    else
        vd_send_void_id(entry.context, "setLayer:", NULL);

    if (entry.image) CGImageRelease(entry.image);
    vd_release_surfaces(&entry);
    vd_object_release(entry.layer);
    vd_object_release(entry.device);
    vd_object_release(entry.context);
    vd_debug("destroyed context %u", cid);
    vd_autorelease_pool_pop(pool);
}


/* ------------------------------------------------------------------------- */
/* Self-test                                                                 */
/* ------------------------------------------------------------------------- */

#ifdef VD_LAYER_PRODUCER_SELFTEST

#include <signal.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

struct vd_test_color
{
    const char *name;
    CGFloat     red;
    CGFloat     green;
    CGFloat     blue;
};

static const struct vd_test_color vd_test_colors[] =
{
    { "red",     1.0, 0.0, 0.0 },
    { "green",   0.0, 1.0, 0.0 },
    { "blue",    0.0, 0.0, 1.0 },
    { "white",   1.0, 1.0, 1.0 },
    { "yellow",  1.0, 1.0, 0.0 },
    { "magenta", 1.0, 0.0, 1.0 },
    { "cyan",    0.0, 1.0, 1.0 },
};

#define VD_TEST_COLOR_COUNT (sizeof(vd_test_colors) / sizeof(vd_test_colors[0]))

static volatile sig_atomic_t vd_test_stop;

static void vd_test_signal_handler(int signal_number)
{
    (void)signal_number;
    vd_test_stop = 1;
}

static CGImageRef vd_test_create_image(size_t width, size_t height, const struct vd_test_color *color)
{
    CGColorSpaceRef color_space;
    CGContextRef context;
    CGImageRef image = NULL;

    color_space = CGColorSpaceCreateDeviceRGB();
    if (!color_space) return NULL;

    context = CGBitmapContextCreate(NULL, width, height, 8, 0, color_space,
            kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
    if (context)
    {
        CGContextSetRGBFillColor(context, color->red, color->green, color->blue, 1.0);
        CGContextFillRect(context, CGRectMake(0.0, 0.0, width, height));

        /* A thin white border makes the layer bounds recognizable in a
         * CALayerHost window, while the center stays a solid test color. */
        CGContextSetRGBStrokeColor(context, 1.0, 1.0, 1.0, 1.0);
        CGContextSetLineWidth(context, 4.0);
        CGContextStrokeRect(context, CGRectMake(2.0, 2.0, width - 4.0, height - 4.0));

        image = CGBitmapContextCreateImage(context);
        CGContextRelease(context);
    }
    CGColorSpaceRelease(color_space);
    return image;
}

static void vd_test_print_usage(const char *program)
{
    fprintf(stderr,
            "usage: %s [--seconds N] [--interval N] [--size WxH] [--color NAME]\n"
            "\n"
            "Creates a layer context, prints VD_CONTEXT_ID=<id> and cycles through\n"
            "solid colors (or holds a single color with --color) until --seconds\n"
            "have elapsed.  Host the id from another process with a CALayerHost.\n"
            "colors: red green blue white yellow magenta cyan\n",
            program);
}

int main(int argc, char **argv)
{
    double seconds = 30.0;
    double interval = 2.0;
    int width = 400;
    int height = 300;
    int fixed_color = -1;
    uint32_t cid;
    unsigned int color_index = 0;
    struct timespec start;
    int i;

    for (i = 1; i < argc; i++)
    {
        if (!strcmp(argv[i], "--seconds") && i + 1 < argc)
        {
            seconds = atof(argv[++i]);
        }
        else if (!strcmp(argv[i], "--interval") && i + 1 < argc)
        {
            interval = atof(argv[++i]);
        }
        else if (!strcmp(argv[i], "--size") && i + 1 < argc)
        {
            if (sscanf(argv[++i], "%dx%d", &width, &height) != 2 ||
                width < 1 || height < 1 || width > 8192 || height > 8192)
            {
                fprintf(stderr, "invalid size: %s\n", argv[i]);
                return 1;
            }
        }
        else if (!strcmp(argv[i], "--color") && i + 1 < argc)
        {
            const char *color_name = argv[++i];
            unsigned int c;

            fixed_color = -1;
            for (c = 0; c < VD_TEST_COLOR_COUNT; c++)
            {
                if (!strcmp(color_name, vd_test_colors[c].name))
                {
                    fixed_color = c;
                    break;
                }
            }
            if (fixed_color < 0)
            {
                fprintf(stderr, "unknown color: %s\n", color_name);
                return 1;
            }
        }
        else
        {
            vd_test_print_usage(argv[0]);
            return 1;
        }
    }

    if (seconds <= 0.0) seconds = 30.0;
    if (interval <= 0.0) interval = 1.0;

    signal(SIGINT, vd_test_signal_handler);
    signal(SIGTERM, vd_test_signal_handler);

    /* The self-test consumes CGImages, i.e. the CPU presentation path. */
    setenv("VD_LAYER_CPU", "1", 0);

    cid = macdrv_create_layer_context(1.0);
    if (!cid)
    {
        fprintf(stderr, "VD_CONTEXT_ID=0 (failed to create CAContext; no window server connection?)\n");
        return 1;
    }

    printf("VD_CONTEXT_ID=%u\n", cid);
    printf("VD_SIZE=%dx%d\n", width, height);
    fflush(stdout);

    clock_gettime(CLOCK_MONOTONIC, &start);

    for (;;)
    {
        const struct vd_test_color *color;
        CGImageRef image;
        struct timespec now;
        double elapsed;
        double remaining;

        if (vd_test_stop) break;

        color_index = fixed_color >= 0 ? (unsigned int)fixed_color
                                       : color_index % VD_TEST_COLOR_COUNT;
        color = &vd_test_colors[color_index];

        image = vd_test_create_image((size_t)width, (size_t)height, color);
        if (!image)
        {
            fprintf(stderr, "failed to create test image\n");
            break;
        }

        macdrv_update_layer_contents(cid, image, CGRectMake(0.0, 0.0, width, height));
        CGImageRelease(image);

        printf("VD_COLOR=%s\n", color->name);
        printf("VD_RGB=%d,%d,%d\n", (int)(color->red * 255.0 + 0.5),
               (int)(color->green * 255.0 + 0.5), (int)(color->blue * 255.0 + 0.5));
        fflush(stdout);

        color_index++;

        remaining = interval;
        while (remaining > 0.0 && !vd_test_stop)
        {
            struct timespec sleep_time;
            double step = remaining < 0.1 ? remaining : 0.1;

            sleep_time.tv_sec = 0;
            sleep_time.tv_nsec = (long)(step * 1000000000.0);
            nanosleep(&sleep_time, NULL);
            remaining -= step;

            clock_gettime(CLOCK_MONOTONIC, &now);
            elapsed = (now.tv_sec - start.tv_sec) + (now.tv_nsec - start.tv_nsec) / 1e9;
            if (elapsed >= seconds) break;
        }

        clock_gettime(CLOCK_MONOTONIC, &now);
        elapsed = (now.tv_sec - start.tv_sec) + (now.tv_nsec - start.tv_nsec) / 1e9;
        if (elapsed >= seconds) break;
    }

    macdrv_destroy_layer_context(cid);
    printf("VD_DONE=1\n");
    fflush(stdout);
    return 0;
}

#endif /* VD_LAYER_PRODUCER_SELFTEST */
