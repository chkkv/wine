/*
 * Mac driver window surface implementation
 *
 * Copyright 1993, 1994, 2011 Alexandre Julliard
 * Copyright 2006 Damjan Jovanovic
 * Copyright 2012, 2013 Ken Thomases for CodeWeavers, Inc.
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

#include <mach/mach_time.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#include "macdrv.h"
#include "vd_layer_producer.h"
#include "winuser.h"

WINE_DEFAULT_DEBUG_CHANNEL(bitblt);

static inline int get_dib_stride(int width, int bpp)
{
    return ((width * bpp + 31) >> 3) & ~3;
}

static inline int get_dib_image_size(const BITMAPINFO *info)
{
    return get_dib_stride(info->bmiHeader.biWidth, info->bmiHeader.biBitCount)
        * abs(info->bmiHeader.biHeight);
}


/* Virtual desktop frame pacing.
 *
 * Every window surface flush of a child of a virtual desktop copies the whole
 * window into a global IOSurface which the desktop process composites.  A GDI
 * application repaints much faster than the display refreshes (a 800x600
 * window at 3000 flushes/s copies about 5.7 GB/s), but the host can only
 * present one frame per display refresh, so almost all of that bandwidth is
 * wasted.  Publish at most one frame per display refresh instead.
 *
 * The flush which arrives too early is held back until the next refresh slot
 * (a vsync-like backpressure on the producer thread), so no frame is skipped
 * and the last frame an application paints is always the one the desktop
 * shows.  The wait is bounded by one pacing interval and only applies to the
 * shared-surface Metal path; the legacy CALayerHost compositor never waits.
 *
 * The pacing interval defaults to the refresh rate of the main display and
 * can be overridden with VD_PUBLISH_HZ (0 disables pacing).
 */
/* Number of uploads after a size change which bypass the refresh-rate
 * backpressure.  The new-size content must reach the host immediately; a
 * resize otherwise waits up to one pacing interval behind the old size.  A
 * continuous resize keeps resetting the window, so pacing is suspended for
 * the whole interaction. */
#define VD_RESIZE_FAST_FRAMES 8

struct vd_frame_pacer
{
    uint64_t     last_publish;    /* CLOCK_MONOTONIC start time of the last upload */
    unsigned int width;
    unsigned int height;
    unsigned int resize_frames;   /* uploads left in the resize fast path */
    /* statistics, printed once per second with VD_LAYER_DEBUG */
    uint64_t     stat_period;
    uint64_t     stat_bytes;
    uint64_t     stat_wait_ns;
    uint64_t     stat_dirty_pixels;
    uint64_t     stat_full_pixels;
    unsigned int stat_uploads;
    unsigned int stat_partial_uploads;
    unsigned int stat_full_uploads;
    unsigned int stat_waits;
    unsigned int stat_fast_uploads;
};

struct macdrv_window_surface
{
    struct window_surface   header;
    macdrv_window           window;
    CGDataProviderRef       provider;
    unsigned int            surface_seq;
    struct vd_frame_pacer   pacer;
};

static struct macdrv_window_surface *get_mac_surface(struct window_surface *surface);

static uint64_t vd_now_ns(void)
{
    struct timespec now;

    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000000000ull + now.tv_nsec;
}

static BOOL vd_pace_debug_enabled(void)
{
    static int enabled = -1;

    if (enabled < 0)
    {
        const char *value = getenv("VD_LAYER_DEBUG");
        enabled = value && value[0] && strcmp(value, "0") ? 1 : 0;
    }
    return enabled ? TRUE : FALSE;
}

/* Pacing interval in nanoseconds, zero when pacing is disabled.  The display
 * refresh rate is the rate at which the desktop host can retire frames. */
static uint64_t vd_pace_interval_ns(void)
{
    static uint64_t interval;
    static int initialized;
    unsigned int hz = 0;
    const char *value;

    if (initialized) return interval;
    initialized = 1;

    value = getenv("VD_PUBLISH_HZ");
    if (value && value[0])
    {
        int hz_value = atoi(value);

        if (hz_value > 0) hz = (unsigned int)hz_value;
    }
    else
    {
        CGDisplayModeRef mode = CGDisplayCopyDisplayMode(CGMainDisplayID());

        if (mode)
        {
            double refresh = CGDisplayModeGetRefreshRate(mode);

            CGDisplayModeRelease(mode);
            if (refresh >= 20.0 && refresh <= 1000.0) hz = (unsigned int)(refresh + 0.5);
        }
        if (!hz) hz = 60;
    }

    if (hz > 1000) hz = 1000;
    interval = hz ? (1000000000ull / hz) : 0;
    if (vd_pace_debug_enabled())
    {
        fprintf(stderr, "vd_layer_producer: pace: interval %.3f ms (%u Hz)\n",
                (double)interval / 1e6, hz);
        fflush(stderr);
    }
    return interval;
}

static void vd_pace_report(struct macdrv_window_surface *surface)
{
    struct vd_frame_pacer *pacer = &surface->pacer;
    uint64_t now = vd_now_ns();
    double seconds;

    if (!vd_pace_debug_enabled()) return;
    if (!pacer->stat_period)
    {
        pacer->stat_period = now;
        return;
    }
    if (now - pacer->stat_period < 1000000000ull) return;

    seconds = (double)(now - pacer->stat_period) / 1e9;
    fprintf(stderr, "vd_layer_producer: pace: %.1f uploads/s (%.1f partial, %.1f full), "
            "%.1f fast/s, %.1f waits/s, %.1f ms waited/s, %.1f MB/s, dirty %.1f%% (%ux%u)\n",
            (double)pacer->stat_uploads / seconds,
            (double)pacer->stat_partial_uploads / seconds,
            (double)pacer->stat_full_uploads / seconds,
            (double)pacer->stat_fast_uploads / seconds,
            (double)pacer->stat_waits / seconds,
            (double)pacer->stat_wait_ns / seconds / 1e6,
            (double)pacer->stat_bytes / seconds / (1024.0 * 1024.0),
            pacer->stat_full_pixels ? 100.0 * (double)pacer->stat_dirty_pixels /
                                      (double)pacer->stat_full_pixels : 0.0,
            pacer->width, pacer->height);
    fflush(stderr);
    pacer->stat_period = now;
    pacer->stat_bytes = 0;
    pacer->stat_wait_ns = 0;
    pacer->stat_dirty_pixels = 0;
    pacer->stat_full_pixels = 0;
    pacer->stat_uploads = 0;
    pacer->stat_partial_uploads = 0;
    pacer->stat_full_uploads = 0;
    pacer->stat_waits = 0;
    pacer->stat_fast_uploads = 0;
}

/* Backpressure: block the flush until the host can present the frame.  Only
 * called for the shared-surface path, after a previous frame has been
 * published.  The wait is at most one pacing interval. */
static void vd_pace_wait(struct macdrv_window_surface *surface, uint64_t now)
{
    struct vd_frame_pacer *pacer = &surface->pacer;
    uint64_t interval = vd_pace_interval_ns();
    uint64_t deadline, wait_ns;

    if (!interval || !pacer->last_publish) return;

    deadline = pacer->last_publish + interval;
    if (now >= deadline) return;

    wait_ns = deadline - now;
    if (wait_ns > interval) wait_ns = interval;
    {
        static mach_timebase_info_data_t timebase;

        if (!timebase.denom) mach_timebase_info(&timebase);
        if (timebase.denom)
        {
            uint64_t now_ticks = mach_absolute_time();
            uint64_t wait_ticks = wait_ns * timebase.denom / timebase.numer;
            uint64_t chunk_ticks = 2000000ull * timebase.denom / timebase.numer;

            /* Sleep in two steps: a single (even absolute) wait is subject to
             * the system timer's coalescing and consistently wakes about two
             * milliseconds late, which costs a quarter of the frames at
             * 120 Hz.  Waking up two milliseconds before the deadline and
             * then waiting for the remainder lands within 0.2 ms of it. */
            if (wait_ticks > chunk_ticks)
                mach_wait_until(now_ticks + wait_ticks - chunk_ticks);
            mach_wait_until(now_ticks + wait_ticks);
        }
        else
            usleep((useconds_t)((wait_ns + 999) / 1000));
    }

    pacer->stat_waits++;
    pacer->stat_wait_ns += wait_ns;
}

static CGDataProviderRef data_provider_create(size_t size, void **bits)
{
    CGDataProviderRef provider;
    CFMutableDataRef data;

    if (!(data = CFDataCreateMutable(kCFAllocatorDefault, size))) return NULL;
    CFDataSetLength(data, size);

    if ((provider = CGDataProviderCreateWithCFData(data)))
        *bits = CFDataGetMutableBytePtr(data);
    CFRelease(data);

    return provider;
}

/***********************************************************************
 *              macdrv_surface_set_clip
 */
static void macdrv_surface_set_clip(struct window_surface *window_surface, const RECT *rects, UINT count)
{
}

/***********************************************************************
 *              macdrv_surface_flush
 */
static BOOL macdrv_surface_flush(struct window_surface *window_surface, const RECT *rect, const RECT *dirty,
                                 const BITMAPINFO *color_info, const void *color_bits, BOOL shape_changed,
                                 const BITMAPINFO *shape_info, const void *shape_bits)
{
    struct macdrv_window_surface *surface = get_mac_surface(window_surface);
    struct macdrv_win_data *data;
    uint32_t layer_context = 0;
    CGImageAlphaInfo alpha_info = (window_surface->alpha_mask ? kCGImageAlphaPremultipliedFirst : kCGImageAlphaNoneSkipFirst);
    CGColorSpaceRef colorspace;
    CGImageRef image;
    int stride = color_info->bmiHeader.biSizeImage / abs(color_info->bmiHeader.biHeight);
    int image_width = color_info->bmiHeader.biWidth;
    int image_height = abs(color_info->bmiHeader.biHeight);

    colorspace = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);

    /* The layer context may have been created after this surface (a window
     * which was initially hidden becomes visible), so always use the current
     * value instead of a copy taken at surface creation time. */
    if ((data = get_win_data(window_surface->hwnd)))
    {
        layer_context = data->desktop_layer_context;
        release_win_data(data);
    }

    if (layer_context)
    {
        /* Virtual desktop child: feed the window surface to the CAContext
         * instead of a Cocoa window.  The surface is larger than the window
         * (its size is rounded up), so restrict the image to the top-left
         * window-sized area; rows start at the top in a top-down DIB. */
        RECT visible = *rect;
        BOOL full_frame = FALSE;
        int width, height;

        if ((data = get_win_data(window_surface->hwnd)))
        {
            visible = data->rects.visible;
            /* A window with a client drawable (D3D/DXMT/OpenGL/Vulkan) copies
             * a complete swap-chain image for every present; its damage is not
             * an incremental GDI update.  Always write the whole ring slot so
             * a rotated slot can never show an older frame. */
            full_frame = data->d3dmetal_client_surfaces != NULL ||
                         !list_empty(&data->client_surfaces);
            release_win_data(data);
        }

        width = visible.right - visible.left;
        height = visible.bottom - visible.top;
        if (width < 1 || height < 1) width = height = 0;
        if (width > image_width) width = image_width;
        if (height > image_height) height = image_height;

        if (width && height)
        {
            BOOL opaque = !window_surface->alpha_mask;
            BOOL paced = vd_pace_interval_ns() && macdrv_layer_context_uses_shared_surface();
            BOOL resized = surface->pacer.width != (unsigned int)width ||
                           surface->pacer.height != (unsigned int)height;
            struct vd_layer_surface_info shared;
            struct vd_layer_damage damage;
            RECT raw = dirty ? *dirty : *rect;
            int dirty_width, dirty_height;

            if (resized)
            {
                /* Enter the resize fast path: publish the new-size frames
                 * without the refresh-rate backpressure. */
                surface->pacer.resize_frames = VD_RESIZE_FAST_FRAMES;
                surface->pacer.width = width;
                surface->pacer.height = height;
            }

            /* The accumulated damage reported by win32u is in surface
             * coordinates with a top-left origin, i.e. the same origin as the
             * top-left @width x @height area which is uploaded.  Clamp it to
             * the uploaded area; an empty result means "unknown" and makes the
             * producer upload the whole frame. */
            if (raw.left < 0) raw.left = 0;
            if (raw.top < 0) raw.top = 0;
            if (raw.right > width) raw.right = width;
            if (raw.bottom > height) raw.bottom = height;
            dirty_width = raw.right - raw.left;
            dirty_height = raw.bottom - raw.top;
            if (dirty_width < 0) dirty_width = 0;
            if (dirty_height < 0) dirty_height = 0;

            damage.x = raw.left;
            damage.y = raw.top;
            damage.width = (unsigned int)dirty_width;
            damage.height = (unsigned int)dirty_height;

            /* Preferred path: the producer writes the pixels into a global
             * IOSurface.  The desktop host looks it up and composites it with
             * Metal.  On the legacy compositor the producer uploads into a CA
             * Metal drawable instead and surface_id stays zero. */
            if (paced)
            {
                if (surface->pacer.resize_frames)
                {
                    surface->pacer.resize_frames--;
                    surface->pacer.stat_fast_uploads++;
                }
                else
                    vd_pace_wait(surface, vd_now_ns());
                surface->pacer.last_publish = vd_now_ns();
            }

            if (macdrv_update_virtual_desktop_layer_pixels(layer_context, color_bits,
                                                           stride, width, height, opaque,
                                                           dirty_width && dirty_height ? &damage : NULL,
                                                           full_frame, &shared))
            {
                if (shared.surface_id)
                {
                    BOOL partial;

                    shared.dest_x = 0;
                    shared.dest_y = 0;
                    shared.dest_width = width;
                    shared.dest_height = height;
                    shared.opaque = opaque;
                    shared.seq = ++surface->surface_seq;

                    /* @shared.dirty_* is the region the producer actually
                     * copied into this surface: the accumulated damage of the
                     * ring slot, not just this frame's rectangle.  Publish a
                     * separate damage request only for a real partial upload;
                     * a full region leaves damage_seq zero, which tells the
                     * host that the whole texture changed. */
                    partial = shared.dirty_width && shared.dirty_height &&
                              !(shared.dirty_x == 0 && shared.dirty_y == 0 &&
                                shared.dirty_width == width && shared.dirty_height == height);
                    shared.damage_seq = partial ? shared.seq : 0;
                    macdrv_set_desktop_layer_surface(window_surface->hwnd, &shared);
                    if (partial)
                        macdrv_set_desktop_layer_damage(window_surface->hwnd, &shared);

                    surface->pacer.stat_uploads++;
                    surface->pacer.stat_bytes += (uint64_t)shared.dirty_width * 4 *
                                                 shared.dirty_height;
                    surface->pacer.stat_dirty_pixels += (uint64_t)dirty_width * dirty_height;
                    surface->pacer.stat_full_pixels += (uint64_t)width * height;
                    if (partial) surface->pacer.stat_partial_uploads++;
                    else surface->pacer.stat_full_uploads++;
                }
            }
            else
            {
                image = CGImageCreate(width, height, 8, 32, stride, colorspace,
                                      alpha_info | kCGBitmapByteOrder32Little, surface->provider,
                                      NULL, retina_on, kCGRenderingIntentDefault);
                if (image)
                {
                    macdrv_update_virtual_desktop_layer(layer_context, image,
                                                        CGRectMake(0.0, 0.0, width, height));
                    CGImageRelease(image);
                }
            }
            vd_pace_report(surface);
        }

        CGColorSpaceRelease(colorspace);
        return TRUE;
    }

    {
        SIZE guest;
        if (macdrv_get_virtual_desktop_guest_size(&guest))
        {
            if (guest.cx > 0 && image_width > (unsigned int)guest.cx)
                image_width = guest.cx;
            if (guest.cy > 0 && image_height > (unsigned int)guest.cy)
                image_height = guest.cy;
        }
    }
    image = CGImageCreate(image_width, image_height, 8, 32, stride, colorspace,
                          alpha_info | kCGBitmapByteOrder32Little, surface->provider, NULL, retina_on, kCGRenderingIntentDefault);
    CGColorSpaceRelease(colorspace);

    if (getenv("VD_LAYER_DEBUG"))
        fprintf(stderr, "VDTRACE color-image hwnd=%p image=%zux%zu rect=%ldx%ld\n",
                (void *)surface->window,
                CGImageGetWidth(image), CGImageGetHeight(image),
                (long)(rect->right - rect->left), (long)(rect->bottom - rect->top));
    macdrv_window_set_color_image(surface->window, image, cgrect_from_rect(*rect), cgrect_from_rect(*dirty));
    CGImageRelease(image);

    if (shape_changed)
    {
        if (!shape_bits)
            macdrv_window_set_shape_image(surface->window, NULL);
        else
        {
            const BYTE *src = shape_bits;
            CGDataProviderRef provider;
            CGImageRef image;
            BYTE *dst;
            UINT i;

            if (!(provider = data_provider_create(shape_info->bmiHeader.biSizeImage, (void **)&dst))) return TRUE;
            for (i = 0; i < shape_info->bmiHeader.biSizeImage; i++) dst[i] = ~src[i]; /* CGImage mask bits are inverted */

            image = CGImageMaskCreate(shape_info->bmiHeader.biWidth, abs(shape_info->bmiHeader.biHeight), 1, 1,
                                      shape_info->bmiHeader.biSizeImage / abs(shape_info->bmiHeader.biHeight),
                                      provider, NULL, retina_on);
            CGDataProviderRelease(provider);

            macdrv_window_set_shape_image(surface->window, image);
            CGImageRelease(image);
        }
    }

    return TRUE;
}

/***********************************************************************
 *              macdrv_surface_destroy
 */
static void macdrv_surface_destroy(struct window_surface *window_surface)
{
    struct macdrv_window_surface *surface = get_mac_surface(window_surface);

    TRACE("freeing %p\n", surface);
    CGDataProviderRelease(surface->provider);
}

static const struct window_surface_funcs macdrv_surface_funcs =
{
    macdrv_surface_set_clip,
    macdrv_surface_flush,
    macdrv_surface_destroy,
};

static struct macdrv_window_surface *get_mac_surface(struct window_surface *surface)
{
    if (!surface || surface->funcs != &macdrv_surface_funcs) return NULL;
    return (struct macdrv_window_surface *)surface;
}

/***********************************************************************
 *              create_surface
 */
static struct window_surface *create_surface(HWND hwnd, struct macdrv_win_data *data, const RECT *rect)
{
    struct macdrv_window_surface *surface;
    int width = rect->right - rect->left, height = rect->bottom - rect->top;
    DWORD window_background;
    D3DKMT_CREATEDCFROMMEMORY desc = {.Format = D3DDDIFMT_A8R8G8B8};
    char buffer[FIELD_OFFSET(BITMAPINFO, bmiColors[256])];
    BITMAPINFO *info = (BITMAPINFO *)buffer;
    struct window_surface *window_surface;
    CGDataProviderRef provider;
    HBITMAP bitmap = 0;
    UINT status;
    void *bits;

    memset(info, 0, sizeof(*info));
    info->bmiHeader.biSize        = sizeof(info->bmiHeader);
    info->bmiHeader.biWidth       = width;
    info->bmiHeader.biHeight      = -height; /* top-down */
    info->bmiHeader.biPlanes      = 1;
    info->bmiHeader.biBitCount    = 32;
    info->bmiHeader.biSizeImage   = get_dib_image_size(info);
    info->bmiHeader.biCompression = BI_RGB;

    if (!(provider = data_provider_create(info->bmiHeader.biSizeImage, &bits))) return NULL;
    window_background = macdrv_window_background_color();
    memset_pattern4(bits, &window_background, info->bmiHeader.biSizeImage);

    /* wrap the data in a HBITMAP so we can write to the surface pixels directly */
    desc.Width = info->bmiHeader.biWidth;
    desc.Height = abs(info->bmiHeader.biHeight);
    desc.Pitch = info->bmiHeader.biSizeImage / abs(info->bmiHeader.biHeight);
    desc.pMemory = bits;
    desc.hDeviceDc = NtUserGetDCEx(hwnd, 0, DCX_CACHE | DCX_WINDOW);
    if ((status = NtGdiDdDDICreateDCFromMemory(&desc)))
        ERR("Failed to create HBITMAP, status %#x\n", status);
    else
    {
        bitmap = desc.hBitmap;
        NtGdiDeleteObjectApp(desc.hDc);
    }
    if (desc.hDeviceDc) NtUserReleaseDC(hwnd, desc.hDeviceDc);

    if (!(window_surface = window_surface_create(sizeof(*surface), &macdrv_surface_funcs, hwnd, rect, info, bitmap)))
    {
        if (bitmap) NtGdiDeleteObjectApp(bitmap);
        CGDataProviderRelease(provider);
    }
    else
    {
        surface = get_mac_surface(window_surface);
        surface->window = data->cocoa_window;
        surface->provider = provider;
    }

    return window_surface;
}


/***********************************************************************
 *              CreateWindowSurface   (MACDRV.@)
 */
BOOL macdrv_CreateWindowSurface(HWND hwnd, BOOL layered, const RECT *surface_rect, struct window_surface **surface)
{
    struct window_surface *previous;
    struct macdrv_win_data *data;

    TRACE("hwnd %p, layered %u, surface_rect %s, surface %p\n", hwnd, layered, wine_dbgstr_rect(surface_rect), surface);

    if ((previous = *surface) && previous->funcs == &macdrv_surface_funcs) return TRUE;
    if (!(data = get_win_data(hwnd))) return TRUE; /* use default surface */
    if (previous) window_surface_release(previous);

    if (layered)
    {
        data->layered = TRUE;
        data->ulw_layered = TRUE;
    }

    *surface = create_surface(hwnd, data, surface_rect);

    release_win_data(data);
    return TRUE;
}
