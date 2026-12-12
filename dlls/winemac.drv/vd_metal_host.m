/*
 * Wine virtual desktop compositor - Metal host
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
 * Desktop process side of the virtual desktop compositor (stage 1).
 *
 * Every child window publishes a global IOSurface through the wineserver
 * layer registration.  This file looks those surfaces up, creates a Metal
 * texture for each of them and composites the desktop background plus the
 * child quads into a CAMetalLayer which covers the desktop window's content
 * view.  The old CALayerHost path stays available with VD_COMPOSITOR=legacy.
 */

#include "config.h"

#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#import <MetalFX/MetalFX.h>
#import <CoreText/CoreText.h>

#include "vd_metal_host.h"

/* Number of IOSurface aliases kept by the host.  Every layer publishes up to
 * three ring slots (and client drawables add one per swap-chain drawable), so
 * the cache must be large enough for all windows of a normal desktop without
 * evicting a live surface on every frame; an entry is only a Metal texture
 * wrapper around the producer's IOSurface, not a pixel copy. */
#define VD_TEXTURE_CACHE_SIZE 128

struct vd_texture_cache_entry
{
    uint32_t      surface_id;
    /* Layer (CAContext id) which published this surface.  IOSurface ids are
     * global, so an id can be recycled by an unrelated layer after the
     * previous owner exits; the duplicate is detected with this field plus
     * the geometry and the alias is rebuilt instead of sampling stale
     * memory. */
    uint32_t      owner_context;
    unsigned int  width;
    unsigned int  height;
    unsigned int  last_used;
    /* Damage bookkeeping for the producer's partial uploads.  The texture
     * aliases the producer's IOSurface, so the damaged rows are visible to
     * the GPU without any copy; these fields validate the protocol state and
     * decide whether the whole texture must be treated as changed. */
    uint32_t      last_seq;         /* last producer sequence sampled from this texture */
    uint32_t      last_damage_seq;  /* damage sequence which was valid for last_seq */
    unsigned int  last_slot;        /* ring slot of the last sample */
    unsigned int  partial_samples;  /* statistics */
    unsigned int  full_samples;
    uint64_t      partial_bytes;
    id<MTLTexture> texture;
};

static NSWindow        *vd_window;
static NSView          *vd_view;
static CAMetalLayer    *vd_layer;
static id<MTLDevice>    vd_device;
static id<MTLCommandQueue> vd_queue;
static id<MTLRenderPipelineState> vd_pipeline;
static id<MTLRenderPipelineState> vd_pipeline_opaque;

static CGSize           vd_desktop_size;
static id<MTLTexture>   vd_background_texture;
static CGImageRef       vd_background_image;
static unsigned int     vd_frame_number;

/* Compositor statistics, printed once per second when VD_LAYER_DEBUG is set.
 * They make the number of composited quads (and therefore the cost of a base
 * surface which duplicates the client quad) measurable. */
static unsigned int     vd_stat_frames;
static unsigned int     vd_stat_quads;
static unsigned int     vd_stat_drawable_failures;
static unsigned int     vd_stat_dedup_base;
static unsigned int     vd_stat_front_kept;
static unsigned int     vd_stat_no_texture;
static unsigned int     vd_stat_resize_commits;
static unsigned int     vd_stat_resize_latency_sum;
static unsigned int     vd_stat_resize_latency_max;
static unsigned int     vd_stat_frame_quads;
static unsigned int     vd_stat_partial_surfaces;
static unsigned int     vd_stat_full_surfaces;
static uint64_t         vd_stat_damage_bytes;
static unsigned int     vd_stat_presents;
static unsigned int     vd_stat_in_place;
static unsigned int     vd_stat_swaps;
static unsigned int     vd_stat_seq_zero;   /* publishes without any frame */
static unsigned int     vd_stat_seq_stale;  /* an older frame arrived late */
static unsigned int     vd_stat_seq_repeat; /* the current frame was re-delivered */
static CFAbsoluteTime   vd_stat_period_start;

static struct vd_texture_cache_entry vd_textures[VD_TEXTURE_CACHE_SIZE];

/* Per-layer front/back textures.  The compositor must always have a valid
 * front frame to sample: a resize publishes a new surface one or more frames
 * after the layer rectangle changed, and rebuilding an IOSurface alias can
 * fail transiently (the producer may still be recreating its ring).  Each
 * layer therefore keeps an explicit reference to the texture it displays;
 * a newly published surface becomes @back and is swapped in as soon as it is
 * ready.  The previous front stays referenced until the command buffer which
 * last sampled it completes.
 *
 * The texture cache is independent of these references.  Evicting a cache
 * entry only drops the cache's reference; a texture which is still a layer
 * front stays alive through the layer's own reference, so the renderer can
 * never sample freed memory (the failure mode of the reverted last-good
 * fallback, which handed out an unretained cache pointer). */
#define VD_LAYER_TEXTURE_COUNT 128

/* A client drawable whose size does not match the destination rectangle is
 * drawn 1:1 from its top-left corner for this many render frames.  That keeps
 * a resize from stretching the previous frame while the producer rebuilds the
 * swap chain, but a drawable which stays at the old size (a fullscreen swap
 * chain which was not resized when the window became windowed) must not be
 * cropped forever: after this grace period the whole drawable is scaled into
 * the destination rectangle, which is what DXGI/DWM do for a windowed swap
 * chain whose buffers differ from the client area. */
#define VD_CLIENT_FIT_FRAMES 6

struct vd_layer_texture
{
    uint32_t       context_id;
    id<MTLTexture> front;          /* displayed texture, retained */
    id<MTLTexture> back;           /* new texture waiting for matching geometry */
    id<MTLTexture> base;           /* displayed full-window base image, retained */

    uint32_t       front_surface_id, front_seq;  /* surface aliased by @front */
    uint32_t       back_surface_id, back_seq;    /* surface aliased by @back */
    uint32_t       base_surface_id, base_seq;    /* surface aliased by @base */
    /* Highest publisher sequence accepted for this layer.  The wineserver
     * assigns it and only ever increases it, so this is the gate which keeps a
     * late publish of an older frame from replacing a newer one. */
    uint32_t       published_seq;

    /* Geometry of the displayed frame.  A position change is applied
     * immediately; a size change is only adopted together with a texture of
     * that size, so the window never stretches its old content while the
     * application redraws. */
    BOOL           displayed_valid;
    CGRect         displayed_rect;        /* latest layer rect (applied immediately) */
    int            displayed_x, displayed_y;    /* client dest inside the layer */
    unsigned int   displayed_width, displayed_height;
    unsigned int   displayed_content_width, displayed_content_height; /* front content size */
    BOOL           displayed_client;      /* displayed frame is a client drawable */
    BOOL           displayed_opaque;

    unsigned int   base_content_width, base_content_height;  /* base surface content size */
    unsigned int   last_pending_width, last_pending_height;  /* previous pending size */
    unsigned int   resize_frame;          /* render frame when the pending size changed */
    unsigned int   client_mismatch_frames; /* frames the front does not match the dest */
    BOOL           trace_crop;            /* last VDTRACE present was a 1:1 crop */
    BOOL           trace_fit;             /* last VDTRACE client draw was scaled */
    BOOL           trace_base_draw;       /* last VDTRACE base draw drew the base */
};

static struct vd_layer_texture vd_layer_textures[VD_LAYER_TEXTURE_COUNT];
static id<MTLCommandBuffer> vd_last_command_buffer;
static unsigned int vd_render_frame;
static CGSize vd_content_size;          /* Cocoa-reported content view size (points) */
static BOOL vd_content_size_valid;

/* MetalFX spatial upscaling.  The desktop scene is rendered into a
 * lower-resolution private texture and upscaled with MTLFXSpatialScaler into
 * another private texture.  The final render pass samples that output into the
 * framebuffer-only drawable and draws the HUD at the drawable resolution. */
#define VD_METALFX_DEFAULT_SCALE 0.5
static BOOL vd_metalfx_available;       /* the Metal device supports MetalFX */
static BOOL vd_metalfx_enabled;         /* requested (menu / defaults / env) */
static BOOL vd_metalfx_failed;          /* setup failed; fall back and grey the menu */
static id<MTLFXSpatialScaler> vd_metalfx_scaler;
static id<MTLTexture> vd_metalfx_source;
static id<MTLTexture> vd_metalfx_output;
static id<MTLCommandBuffer> vd_metalfx_previous;  /* last MetalFX command buffer, waited before reuse */
static unsigned int vd_metalfx_src_w, vd_metalfx_src_h;
static unsigned int vd_metalfx_dst_w, vd_metalfx_dst_h;
static double vd_metalfx_scale = VD_METALFX_DEFAULT_SCALE;

/* HUD overlay (desktop window only).  The text is rendered by CoreText into
 * a BGRA bitmap and uploaded to a small texture; the compositor draws it as
 * the last quad of the drawable, after any MetalFX upscale, so it stays
 * crisp and is never part of the desktop image. */
static BOOL vd_hud_enabled;
static id<MTLTexture> vd_hud_texture;
static unsigned int vd_hud_w, vd_hud_h;
static double vd_hud_last_update;
static double vd_hud_period_start;
static unsigned int vd_hud_frames, vd_hud_quads, vd_hud_partial, vd_hud_full, vd_hud_resize, vd_hud_empty;

static void vd_hud_release(void);

static void vd_log(const char *format, ...)
{
    va_list args;

    va_start(args, format);
    fprintf(stderr, "vd_metal_host: ");
    vfprintf(stderr, format, args);
    fprintf(stderr, "\n");
    va_end(args);
    fflush(stderr);
}

static BOOL vd_debug_enabled(void)
{
    const char *value = getenv("VD_LAYER_DEBUG");

    return value && value[0] && strcmp(value, "0") ? YES : NO;
}

/* VD_TRACE_SURFACE prints one line per committed frame (and per rejected
 * sequence), so the producer's "VDTRACE surface publish ... seq=N" and the
 * host's "VDTRACE surface present ... seq=N" can be cross-checked. */
static BOOL vd_trace_surface(void)
{
    const char *value = getenv("VD_TRACE_SURFACE");

    return value && value[0] && strcmp(value, "0") ? YES : NO;
}

static BOOL vd_force_legacy(void)
{
    const char *mode = getenv("VD_COMPOSITOR");
    const char *cpu = getenv("VD_LAYER_CPU");

    if (mode && !strcmp(mode, "legacy")) return YES;
    if (cpu && cpu[0] && strcmp(cpu, "0")) return YES;
    return NO;
}

/* TRUE when the surface description carries a valid damage rectangle which
 * belongs to the published sequence and does not cover the whole surface.
 * Anything else makes the host treat the whole texture as changed. */
static BOOL vd_surface_damage_valid(const struct vd_layer_surface_info *surface)
{
    if (!surface->damage_seq || surface->damage_seq != surface->seq) return NO;
    if (!surface->dirty_width || !surface->dirty_height) return NO;
    if (surface->dirty_x < 0 || surface->dirty_y < 0) return NO;
    if (surface->dirty_x + surface->dirty_width > surface->width ||
        surface->dirty_y + surface->dirty_height > surface->height) return NO;
    if (surface->dirty_x == 0 && surface->dirty_y == 0 &&
        surface->dirty_width == surface->width &&
        surface->dirty_height == surface->height) return NO;
    return YES;
}

/* Sparse-row checksum of the texture the host is about to sample.  It uses
 * the same nine rows, FNV-1a and byte order as the producer's
 * vd_sample_texture(), so the producer's "VDTRACE drawable copy" /
 * "surface publish" hashes can be compared byte for byte with the host's
 * "surface present" hash.  A mismatch means the producer rewrote the shared
 * IOSurface in place after the trace line was printed (or the host is
 * sampling a different surface than the one it published). */
static uint64_t vd_hash_texture_rows(id<MTLTexture> texture, uint32_t *pixel_tl,
                                     uint32_t *pixel_center)
{
    enum { ROW_COUNT = 9 };
    NSUInteger width, height, row_bytes;
    unsigned char *row;
    uint64_t hash = 1469598103934665603ULL;
    unsigned int k;
    size_t i;

    if (pixel_tl) *pixel_tl = 0;
    if (pixel_center) *pixel_center = 0;
    if (!texture) return 0;
    width = texture.width;
    height = texture.height;
    if (!width || !height) return 0;

    row_bytes = width * 4;
    if (!(row = malloc(row_bytes))) return 0;

    for (k = 0; k < ROW_COUNT; k++)
    {
        NSUInteger y = (k < ROW_COUNT - 1) ? (height * k) / (ROW_COUNT - 1) : height / 2;

        [texture getBytes:row bytesPerRow:row_bytes
               fromRegion:MTLRegionMake2D(0, y, width, 1) mipmapLevel:0];
        for (i = 0; i < row_bytes; i++)
        {
            hash ^= row[i];
            hash *= 1099511628211ULL;
        }
        if (k == 0 && pixel_tl) memcpy(pixel_tl, row, 4);
        if (k == ROW_COUNT - 1 && pixel_center) memcpy(pixel_center, row + (width / 2) * 4, 4);
    }
    free(row);
    return hash;
}

/* Account one sampled surface against the texture which represents it.
 *
 * The layer textures are created directly from the producer's IOSurface
 * (newTextureWithDescriptor:iosurface:), so the host does not copy pixels:
 * the rows the producer rewrote are already in the pages the texture samples.
 * What the host has to guarantee is that the content *outside* the damage is
 * still the content of the frame it displays:
 *
 *  - a new surface id is a ring slot switch; the producer accumulates the
 *    damage of every frame which missed a slot, so the new slot is a complete
 *    frame and the whole texture is valid;
 *  - the same surface id with a valid damage rectangle is an incremental
 *    update of a texture the host already sampled; the unchanged rows stay
 *    valid and only the rectangle changed;
 *  - anything else (missing or stale damage, a texture which was just
 *    created) is treated as a whole-texture update.  For the IOSurface alias
 *    no copy is needed either way, but this is the state the host reports and
 *    the fallback a host-owned texture would use.
 */
static void vd_note_surface(struct vd_texture_cache_entry *entry,
                            const struct vd_layer_surface_info *surface)
{
    BOOL partial;
    uint64_t bytes;

    if (entry->last_seq == surface->seq) return;  /* already sampled this frame */

    partial = entry->last_seq && entry->surface_id == surface->surface_id &&
              vd_surface_damage_valid(surface);
    bytes = partial ? (uint64_t)surface->dirty_width * 4 * surface->dirty_height
                    : (uint64_t)(surface->dest_width ? surface->dest_width : surface->width) * 4 *
                      (surface->dest_height ? surface->dest_height : surface->height);

    if (partial)
    {
        vd_stat_partial_surfaces++;
        vd_hud_partial++;
        entry->partial_samples++;
        entry->partial_bytes += bytes;
    }
    else
    {
        vd_stat_full_surfaces++;
        vd_hud_full++;
    }
    vd_stat_damage_bytes += bytes;

    entry->last_seq = surface->seq;
    entry->last_damage_seq = vd_surface_damage_valid(surface) ? surface->damage_seq : 0;
    entry->last_slot = surface->slot;
}

/* Account a frame whose ring slot is already aliased by a retained front.
 * The cache entry may have been evicted; the statistics are best effort. */
static void vd_note_surface_by_id(const struct vd_layer_surface_info *surface)
{
    unsigned int i;

    if (!surface->surface_id) return;
    for (i = 0; i < VD_TEXTURE_CACHE_SIZE; i++)
    {
        if (vd_textures[i].surface_id == surface->surface_id)
        {
            vd_note_surface(&vd_textures[i], surface);
            return;
        }
    }
}

static void vd_texture_entry_reset(struct vd_texture_cache_entry *entry)
{
    if (entry->texture) [entry->texture release];
    entry->texture = nil;
    entry->surface_id = 0;
    entry->owner_context = 0;
    entry->width = 0;
    entry->height = 0;
    entry->last_seq = 0;
    entry->last_damage_seq = 0;
    entry->last_slot = 0;
}

static struct vd_layer_texture *vd_layer_texture_get(uint32_t context_id, BOOL create)
{
    struct vd_layer_texture *free_entry = NULL;
    unsigned int i;

    if (!context_id) return NULL;

    for (i = 0; i < VD_LAYER_TEXTURE_COUNT; i++)
    {
        if (vd_layer_textures[i].context_id == context_id)
            return &vd_layer_textures[i];
        if (!vd_layer_textures[i].context_id && !free_entry)
            free_entry = &vd_layer_textures[i];
    }

    if (!create || !free_entry) return NULL;

    memset(free_entry, 0, sizeof(*free_entry));
    free_entry->context_id = context_id;
    return free_entry;
}

static void vd_layer_texture_clear(struct vd_layer_texture *layer)
{
    if (layer->front) [layer->front release];
    if (layer->back) [layer->back release];
    if (layer->base) [layer->base release];
    memset(layer, 0, sizeof(*layer));
}

/* A layer disappeared from the desktop (window closed or hidden).  Release
 * its front/back references; in-flight command buffers retain the textures
 * they sample, so this is safe while a frame is still on the GPU. */
void vd_metal_host_forget_layer(uint32_t context_id)
{
    struct vd_layer_texture *layer = vd_layer_texture_get(context_id, FALSE);

    if (layer) vd_layer_texture_clear(layer);
}

static void vd_layer_textures_reset(void)
{
    unsigned int i;

    for (i = 0; i < VD_LAYER_TEXTURE_COUNT; i++)
        if (vd_layer_textures[i].context_id) vd_layer_texture_clear(&vd_layer_textures[i]);
}

static void vd_texture_cache_reset(void)
{
    unsigned int i;

    for (i = 0; i < VD_TEXTURE_CACHE_SIZE; i++)
        vd_texture_entry_reset(&vd_textures[i]);
}

/* Return the texture which aliases the producer's IOSurface for @surface.
 *
 * A texture is valid only while the global IOSurface id still belongs to the
 * same layer and has the same geometry: IOSurface ids are recycled after the
 * owning layer exits, and a Windows session which opens and closes windows
 * reuses them quickly.  Matching an id alone is not enough.
 *
 * The cache is an LRU of fixed size.  On a miss with a full cache the least
 * recently sampled entry is released (which drops the IOSurface reference)
 * and rebuilt for the requested id.  Returning the old texture of a
 * different surface here would draw another (possibly closed) window into
 * the requesting layer, which is precisely the cross-window residual this
 * cache must never leak. */
static id<MTLTexture> vd_texture_for_surface(const struct vd_layer_surface_info *surface,
                                             uint32_t owner_context,
                                             struct vd_texture_cache_entry **entry_out)
{
    struct vd_texture_cache_entry *entry = NULL, *oldest = NULL;
    unsigned int i, oldest_use = ~0u;
    IOSurfaceRef io_surface;
    MTLTextureDescriptor *descriptor;
    id<MTLTexture> texture;

    if (entry_out) *entry_out = NULL;
    if (!surface || !surface->surface_id)
        return nil;

    for (i = 0; i < VD_TEXTURE_CACHE_SIZE; i++)
    {
        if (vd_textures[i].surface_id == surface->surface_id)
        {
            entry = &vd_textures[i];
            break;
        }
        if (!vd_textures[i].texture && !entry)
            entry = &vd_textures[i];
        if (vd_textures[i].last_used < oldest_use)
        {
            oldest_use = vd_textures[i].last_used;
            oldest = &vd_textures[i];
        }
    }

    if (entry && entry->texture)
    {
        /* The published geometry can lag a resize by a frame; the texture
         * itself is authoritative, so a position/size update must not
         * invalidate a valid alias. */
        if (entry->owner_context == owner_context)
        {
            entry->last_used = ++vd_frame_number;
            if (entry_out) *entry_out = entry;
            return entry->texture;
        }

        if (vd_debug_enabled())
            vd_log("surface %u invalidated (owner %u -> %u, %ux%u -> %ux%u)",
                   surface->surface_id, entry->owner_context, owner_context,
                   entry->width, entry->height, surface->width, surface->height);
        vd_texture_entry_reset(entry);
    }

    if (!entry)
    {
        /* The cache is full and this id is not cached: evict the least
         * recently sampled alias, then build the new one below. */
        entry = oldest;
        if (!entry) return nil;
        if (vd_debug_enabled())
            vd_log("evicting surface %u (owner %u) for surface %u (owner %u)",
                   entry->surface_id, entry->owner_context,
                   surface->surface_id, owner_context);
        vd_texture_entry_reset(entry);
    }

    io_surface = IOSurfaceLookup((IOSurfaceID)surface->surface_id);
    if (!io_surface)
    {
        if (vd_debug_enabled())
            vd_log("IOSurfaceLookup(%u) failed", surface->surface_id);
        return nil;
    }

    /* A published surface id must still name a surface of the published
     * size.  The producer releases a resized ring and can immediately create
     * a new one, which recycles the id; by the time the host processes the
     * older publish, the id may already name an unwritten surface with
     * different dimensions.  Reject the mismatch and let the layer keep its
     * front instead of sampling the new (black) surface. */
    {
        size_t io_width = IOSurfaceGetWidth(io_surface);
        size_t io_height = IOSurfaceGetHeight(io_surface);

        if (surface->width && surface->height &&
            (io_width != surface->width || io_height != surface->height))
        {
            if (vd_debug_enabled())
                vd_log("surface %u recycled: %zux%zu != published %ux%u, keeping front",
                       surface->surface_id, io_width, io_height,
                       surface->width, surface->height);
            CFRelease(io_surface);
            return nil;
        }

        /* Trust the IOSurface itself: the published geometry can briefly lag
         * behind after a resize and would make Metal reject the descriptor. */
        descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                        width:io_width
                                                                       height:io_height
                                                                    mipmapped:NO];
    }
    descriptor.usage = MTLTextureUsageShaderRead;
    descriptor.storageMode = MTLStorageModeShared;

    texture = [vd_device newTextureWithDescriptor:descriptor
                                        iosurface:io_surface
                                            plane:0];
    CFRelease(io_surface);

    if (!texture)
    {
        vd_log("failed to create a texture for IOSurface %u (%ux%u)",
               surface->surface_id, surface->width, surface->height);
        /* The entry was reset above, so it stays available for a retry. */
        return nil;
    }

    entry->surface_id = surface->surface_id;
    entry->owner_context = owner_context;
    entry->width = (unsigned int)texture.width;
    entry->height = (unsigned int)texture.height;
    entry->last_used = ++vd_frame_number;
    entry->texture = texture;
    if (entry_out) *entry_out = entry;

    if (vd_debug_enabled())
    {
        unsigned char pixel[4] = {0, 0, 0, 0};
        [texture getBytes:pixel bytesPerRow:4 fromRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0];
        vd_log("surface %u seq %u -> texture %ux%u (owner %u) pixel %02x%02x%02x%02x",
               surface->surface_id, surface->seq, surface->width, surface->height, owner_context,
               pixel[0], pixel[1], pixel[2], pixel[3]);
    }

    return texture;
}

/* Copy the desktop background CGImage into a BGRA texture.  The image is
 * produced by surface.c from the same top-down DIB as the window surface, so
 * its provider bytes can normally be uploaded directly. */
static void vd_upload_background(CGImageRef image)
{
    size_t width, height, row_bytes;
    CFDataRef data;
    const UInt8 *bytes;
    MTLTextureDescriptor *descriptor;
    id<MTLTexture> texture;

    if (!image || !vd_device) return;

    width = CGImageGetWidth(image);
    height = CGImageGetHeight(image);
    if (!width || !height) return;

    data = CGImageGetDataProvider(image) ? CGDataProviderCopyData(CGImageGetDataProvider(image)) : NULL;
    if (!data)
    {
        vd_log("background image has no data provider");
        return;
    }

    bytes = CFDataGetBytePtr(data);
    row_bytes = CGImageGetBytesPerRow(image);
    if (!bytes || row_bytes < width * 4 || CFDataGetLength(data) < (CFIndex)(row_bytes * height))
    {
        CFRelease(data);
        vd_log("unsupported background image layout (%zux%zu, row %zu)",
               width, height, row_bytes);
        return;
    }

    /* A window surface may be larger than the guest desktop (e.g. it still
     * carries the screen-sized bottom rows).  Clip it to the desktop so the
     * unpainted remainder never shows up as a white band. */
    if (vd_desktop_size.width > 0.5 && width > (size_t)vd_desktop_size.width)
        width = (size_t)vd_desktop_size.width;
    if (vd_desktop_size.height > 0.5 && height > (size_t)vd_desktop_size.height)
        height = (size_t)vd_desktop_size.height;

    descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                    width:width
                                                                   height:height
                                                                mipmapped:NO];
    descriptor.usage = MTLTextureUsageShaderRead;
    descriptor.storageMode = MTLStorageModeShared;
    texture = [vd_device newTextureWithDescriptor:descriptor];
    if (texture)
    {
        [texture replaceRegion:MTLRegionMake2D(0, 0, width, height)
                   mipmapLevel:0
                     withBytes:bytes
                   bytesPerRow:row_bytes];
        if (vd_background_texture) [vd_background_texture release];
        vd_background_texture = texture;
        if (vd_debug_enabled())
            vd_log("background texture %zux%zu", width, height);
    }
    CFRelease(data);
}

static BOOL vd_create_pipeline(void)
{
    static const char *shader_source =
        "#include <metal_stdlib>\n"
        "using namespace metal;\n"
        "struct VOut { float4 position [[position]]; float2 uv; };\n"
        "vertex VOut vd_vertex(const device float4 *vertices [[buffer(0)]],\n"
        "                      constant float2 &target [[buffer(1)]],\n"
        "                      uint vid [[vertex_id]])\n"
        "{\n"
        "    float4 v = vertices[vid];\n"
        "    float2 p = float2(v.x / target.x * 2.0 - 1.0,\n"
        "                      1.0 - v.y / target.y * 2.0);\n"
        "    VOut out;\n"
        "    out.position = float4(p, 0.0, 1.0);\n"
        "    out.uv = float2(v.z, v.w);\n"
        "    return out;\n"
        "}\n"
        "fragment float4 vd_fragment(VOut in [[stage_in]],\n"
        "                            texture2d<float> tex [[texture(0)]])\n"
        "{\n"
        "    constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::linear);\n"
        "    return tex.sample(s, in.uv);\n"
        "}\n";

    NSError *error = nil;
    id<MTLLibrary> library;
    MTLRenderPipelineDescriptor *descriptor;
    MTLRenderPipelineColorAttachmentDescriptor *attachment;

    library = [vd_device newLibraryWithSource:[NSString stringWithUTF8String:shader_source]
                                     options:nil
                                       error:&error];
    if (!library)
    {
        vd_log("failed to compile shaders: %s",
               error ? [[error localizedDescription] UTF8String] : "unknown error");
        return NO;
    }

    descriptor = [[MTLRenderPipelineDescriptor alloc] init];
    descriptor.vertexFunction = [library newFunctionWithName:@"vd_vertex"];
    descriptor.fragmentFunction = [library newFunctionWithName:@"vd_fragment"];
    attachment = descriptor.colorAttachments[0];
    attachment.pixelFormat = MTLPixelFormatBGRA8Unorm;
    attachment.blendingEnabled = YES;
    attachment.sourceRGBBlendFactor = MTLBlendFactorOne;
    attachment.destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    attachment.sourceAlphaBlendFactor = MTLBlendFactorOne;
    attachment.destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;

    vd_pipeline = [vd_device newRenderPipelineStateWithDescriptor:descriptor error:&error];
    if (!vd_pipeline)
    {
        [descriptor release];
        [library release];
        vd_log("failed to create pipeline: %s",
               error ? [[error localizedDescription] UTF8String] : "unknown error");
        return NO;
    }

    /* Opaque windows (including D3D swap chains) may leave the alpha channel
     * at zero; blending them would make the whole window invisible. */
    attachment.blendingEnabled = NO;
    vd_pipeline_opaque = [vd_device newRenderPipelineStateWithDescriptor:descriptor error:&error];
    [descriptor release];
    [library release];

    if (!vd_pipeline_opaque)
    {
        vd_log("failed to create opaque pipeline: %s",
               error ? [[error localizedDescription] UTF8String] : "unknown error");
        return NO;
    }
    return YES;
}

/* Read the persisted menu choice (NSUserDefaults suite) and fall back to the
 * environment variables when no choice was saved yet.  The server side lives
 * in the desktop process, so a suite in ~/Library/Preferences is used instead
 * of the Wine registry: it is main-thread safe and does not need a
 * wineserver round trip from the Cocoa menu action. */
static BOOL vd_pref_get(NSString *key, const char *env)
{
    NSUserDefaults *prefs = [[[NSUserDefaults alloc] initWithSuiteName:@"org.winehq.wine.virtualdesktop"] autorelease];
    id value = [prefs objectForKey:key];

    if (value) return [value boolValue];
    if (!env) return NO;
    return !strcasecmp(env, "metalfx") || !strcmp(env, "1") ||
           !strcasecmp(env, "on") || !strcasecmp(env, "true");
}

static void vd_load_preferences(void)
{
    const char *scale = getenv("VD_UPSCALE_SCALE");
    const char *upscale = getenv("VD_UPSCALE");
    const char *hud = getenv("VD_HUD");

    vd_metalfx_enabled = vd_pref_get(@"MetalFXSpatial", upscale);
    vd_hud_enabled = vd_pref_get(@"MetalHUD", hud);
    if (!vd_metalfx_available) vd_metalfx_enabled = NO;

    if (scale)
    {
        double value = atof(scale);

        if (value >= 0.25 && value <= 0.95) vd_metalfx_scale = value;
    }

    vd_log("preferences: MetalFX %s (supported %d, source scale %.2f), HUD %s",
           vd_metalfx_enabled ? "on" : "off", vd_metalfx_available,
           vd_metalfx_scale, vd_hud_enabled ? "on" : "off");
}

static void vd_metalfx_release(void)
{
    if (vd_metalfx_scaler) { [vd_metalfx_scaler release]; vd_metalfx_scaler = nil; }
    if (vd_metalfx_source) { [vd_metalfx_source release]; vd_metalfx_source = nil; }
    if (vd_metalfx_output) { [vd_metalfx_output release]; vd_metalfx_output = nil; }
    vd_metalfx_src_w = vd_metalfx_src_h = 0;
    vd_metalfx_dst_w = vd_metalfx_dst_h = 0;
}

/* Allocate the source/output textures and the scaler for the current drawable
 * size.  The scaler is recreated on every size change.  On failure the
 * feature is disabled and the menu item is greyed by the caller. */
static BOOL vd_metalfx_prepare(unsigned int dst_w, unsigned int dst_h)
{
    MTLTextureDescriptor *desc;
    MTLFXSpatialScalerDescriptor *fx;
    unsigned int src_w, src_h;

    if (!vd_metalfx_enabled || !vd_metalfx_available || vd_metalfx_failed) return NO;
    if (dst_w < 2 || dst_h < 2) return NO;

    src_w = (unsigned int)(dst_w * vd_metalfx_scale + 0.5);
    src_h = (unsigned int)(dst_h * vd_metalfx_scale + 0.5);
    if (src_w < 1) src_w = 1;
    if (src_h < 1) src_h = 1;
    if (src_w >= dst_w || src_h >= dst_h) return NO;

    /* The source/output textures are reused every frame; wait for the
     * previous MetalFX command buffer before touching them.  This keeps one
     * MetalFX frame in flight (the direct path is unaffected). */
    if (vd_metalfx_previous)
    {
        [vd_metalfx_previous waitUntilCompleted];
        [vd_metalfx_previous release];
        vd_metalfx_previous = nil;
    }

    if (vd_metalfx_scaler && vd_metalfx_src_w == src_w && vd_metalfx_src_h == src_h &&
        vd_metalfx_dst_w == dst_w && vd_metalfx_dst_h == dst_h)
        return YES;

    vd_metalfx_release();

    desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                              width:src_w height:src_h mipmapped:NO];
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    desc.storageMode = MTLStorageModePrivate;
    vd_metalfx_source = [vd_device newTextureWithDescriptor:desc];

    fx = [[MTLFXSpatialScalerDescriptor alloc] init];
    fx.colorTextureFormat = MTLPixelFormatBGRA8Unorm;
    fx.outputTextureFormat = MTLPixelFormatBGRA8Unorm;
    fx.inputWidth = src_w;
    fx.inputHeight = src_h;
    fx.outputWidth = dst_w;
    fx.outputHeight = dst_h;
    fx.colorProcessingMode = MTLFXSpatialScalerColorProcessingModePerceptual;
    vd_metalfx_scaler = [fx newSpatialScalerWithDevice:vd_device];
    [fx release];

    if (vd_metalfx_source && vd_metalfx_scaler)
    {
        desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                  width:dst_w height:dst_h mipmapped:NO];
        desc.usage = vd_metalfx_scaler.outputTextureUsage |
                     MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        desc.storageMode = MTLStorageModePrivate;
        vd_metalfx_output = [vd_device newTextureWithDescriptor:desc];
    }

    if (!vd_metalfx_source || !vd_metalfx_scaler || !vd_metalfx_output)
    {
        vd_log("MetalFX setup failed for %ux%u -> %ux%u; falling back", src_w, src_h, dst_w, dst_h);
        vd_metalfx_failed = YES;
        vd_metalfx_enabled = NO;
        vd_metalfx_release();
        return NO;
    }

    vd_metalfx_src_w = src_w;
    vd_metalfx_src_h = src_h;
    vd_metalfx_dst_w = dst_w;
    vd_metalfx_dst_h = dst_h;
    vd_log("MetalFX %ux%u -> %ux%u (output usage %lu)", src_w, src_h, dst_w, dst_h,
           (unsigned long)vd_metalfx_scaler.outputTextureUsage);
    return YES;
}

BOOL vd_metal_host_metalfx_supported(void)
{
    return vd_metalfx_available && !vd_metalfx_failed;
}

BOOL vd_metal_host_metalfx_enabled(void)
{
    return vd_metalfx_enabled && vd_metalfx_available && !vd_metalfx_failed;
}

BOOL vd_metal_host_set_metalfx(BOOL enable)
{
    if (enable && (!vd_metalfx_available || vd_metalfx_failed)) return NO;
    vd_metalfx_enabled = enable;
    return YES;
}

BOOL vd_metal_host_hud_enabled(void)
{
    return vd_hud_enabled;
}

void vd_metal_host_set_hud(BOOL enable)
{
    if (enable && !vd_hud_enabled)
    {
        vd_hud_period_start = 0.0;
        vd_hud_last_update = 0.0;
        vd_hud_frames = vd_hud_quads = vd_hud_partial = vd_hud_full = 0;
        vd_hud_resize = vd_hud_empty = 0;
    }
    vd_hud_enabled = enable;
}

int vd_metal_host_available(void)
{
    static int available = -1;

    if (available >= 0) return available;

    if (vd_force_legacy())
    {
        available = 0;
        return available;
    }

    vd_device = MTLCreateSystemDefaultDevice();
    if (!vd_device)
    {
        vd_log("no Metal device, using the legacy compositor");
        available = 0;
        return available;
    }
    [vd_device retain];

    vd_queue = [vd_device newCommandQueue];
    if (!vd_queue || !vd_create_pipeline())
    {
        [vd_queue release];
        vd_queue = nil;
        [vd_device release];
        vd_device = nil;
        available = 0;
        return available;
    }

    vd_metalfx_available = [MTLFXSpatialScalerDescriptor supportsDevice:vd_device];
    vd_load_preferences();

    available = 1;
    vd_log("using the Metal compositor (MetalFX %s)", vd_metalfx_available ? "supported" : "unavailable");
    return available;
}

int vd_metal_host_attach(void *window)
{
    NSWindow *ns_window = (NSWindow *)window;
    NSView *view;
    CALayer *view_layer;
    double scale;

    if (!vd_metal_host_available() || !ns_window) return 0;
    if (vd_window == ns_window) return 1;
    vd_metal_host_detach();
    vd_content_size_valid = NO;

    view = [ns_window contentView];
    if (!view) return 0;
    if (![view wantsLayer]) [view setWantsLayer:YES];

    view_layer = [view layer];
    if (!view_layer) return 0;

    vd_layer = [CAMetalLayer layer];
    if (!vd_layer) return 0;
    [vd_layer retain];
    vd_layer.device = vd_device;
    vd_layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    vd_layer.framebufferOnly = YES;
    vd_layer.opaque = YES;
    vd_layer.maximumDrawableCount = 3;
    vd_layer.backgroundColor = CGColorGetConstantColor(kCGColorBlack);

    scale = [ns_window backingScaleFactor];
    vd_layer.contentsScale = scale;
    vd_layer.frame = view.bounds;
    vd_layer.zPosition = 1000.0;

    [view_layer addSublayer:vd_layer];

    vd_window = [ns_window retain];
    vd_view = [view retain];

    vd_layer.drawableSize = CGSizeMake(NSWidth(view.bounds) * scale,
                                       NSHeight(view.bounds) * scale);
    if (vd_background_image)
        vd_upload_background(vd_background_image);

    vd_log("attached to desktop window %gx%g points, scale %g, drawable %gx%g",
           NSWidth(view.bounds), NSHeight(view.bounds), scale,
           vd_layer.drawableSize.width, vd_layer.drawableSize.height);
    return 1;
}

void vd_metal_host_detach(void)
{
    if (vd_last_command_buffer)
    {
        [vd_last_command_buffer waitUntilCompleted];
        [vd_last_command_buffer release];
        vd_last_command_buffer = nil;
    }
    vd_layer_textures_reset();
    vd_texture_cache_reset();
    vd_content_size_valid = NO;
    if (vd_metalfx_previous) { [vd_metalfx_previous waitUntilCompleted]; [vd_metalfx_previous release]; vd_metalfx_previous = nil; }
    vd_metalfx_release();
    vd_hud_release();

    if (vd_layer)
    {
        [vd_layer removeFromSuperlayer];
        [vd_layer release];
        vd_layer = nil;
    }
    [vd_view release];
    vd_view = nil;
    [vd_window release];
    vd_window = nil;
}

void vd_metal_host_set_background(void *window, CGImageRef image)
{
    if (!window || (void *)vd_window != window) return;
    if (image == vd_background_image) return;

    if (image) CGImageRetain(image);
    if (vd_background_image) CGImageRelease(vd_background_image);
    vd_background_image = image;

    if (vd_device && image)
        vd_upload_background(image);
}

void vd_metal_host_set_desktop_size(CGSize size)
{
    vd_desktop_size = size;
}

/* Apply the content view size to the Metal layer.  The frame change is put
 * in a disabled-action transaction: an implicit 0.25s animation would leave
 * the new part of the view uncovered (a black/white border) until it ends. */
static void vd_apply_layer_geometry(CGSize content_size)
{
    double scale;
    CGSize drawable;

    if (!vd_window || !vd_layer) return;
    if (content_size.width < 1.0 || content_size.height < 1.0) return;

    scale = [vd_window backingScaleFactor];
    if (scale < 0.5) scale = 1.0;
    drawable = CGSizeMake(content_size.width * scale, content_size.height * scale);

    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    if (fabs(vd_layer.drawableSize.width - drawable.width) > 0.5 ||
        fabs(vd_layer.drawableSize.height - drawable.height) > 0.5)
    {
        vd_layer.drawableSize = drawable;
    }
    vd_layer.contentsScale = scale;
    vd_layer.frame = CGRectMake(0.0, 0.0, content_size.width, content_size.height);
    [CATransaction commit];

    if (vd_debug_enabled())
        vd_log("content %gx%g points scale %g drawable %gx%g",
               content_size.width, content_size.height, scale,
               vd_layer.drawableSize.width, vd_layer.drawableSize.height);
}

static void vd_update_layer_geometry(void)
{
    CGSize size;

    if (!vd_window || !vd_view || !vd_layer) return;

    /* Cocoa reports the new content size synchronously during a live resize
     * or zoom; the view bounds may still be the previous size at that point. */
    size = vd_content_size_valid ? vd_content_size : [vd_view bounds].size;
    vd_apply_layer_geometry(size);
}

static void vd_draw_quad_uv(id<MTLRenderCommandEncoder> encoder, id<MTLTexture> texture,
                            float u0, float v0, float u1, float v1,
                            CGRect dst, CGSize target, int opaque)
{
    MTLScissorRect scissor;
    float vertices[6][4];
    float target_size[2];
    int x0, y0, x1, y1;

    if (!texture) return;
    if (dst.size.width < 0.01 || dst.size.height < 0.01) return;

    x0 = (int)floor(dst.origin.x);
    y0 = (int)floor(dst.origin.y);
    x1 = (int)ceil(dst.origin.x + dst.size.width);
    y1 = (int)ceil(dst.origin.y + dst.size.height);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int)target.width) x1 = (int)target.width;
    if (y1 > (int)target.height) y1 = (int)target.height;
    if (x1 <= x0 || y1 <= y0) return;

    scissor.x = x0;
    scissor.y = y0;
    scissor.width = x1 - x0;
    scissor.height = y1 - y0;
    [encoder setScissorRect:scissor];

    vertices[0][0] = dst.origin.x; vertices[0][1] = dst.origin.y;
    vertices[0][2] = u0;           vertices[0][3] = v0;
    vertices[1][0] = dst.origin.x + dst.size.width; vertices[1][1] = dst.origin.y;
    vertices[1][2] = u1;           vertices[1][3] = v0;
    vertices[2][0] = dst.origin.x; vertices[2][1] = dst.origin.y + dst.size.height;
    vertices[2][2] = u0;           vertices[2][3] = v1;
    vertices[3][0] = dst.origin.x + dst.size.width; vertices[3][1] = dst.origin.y;
    vertices[3][2] = u1;           vertices[3][3] = v0;
    vertices[4][0] = dst.origin.x + dst.size.width; vertices[4][1] = dst.origin.y + dst.size.height;
    vertices[4][2] = u1;           vertices[4][3] = v1;
    vertices[5][0] = dst.origin.x; vertices[5][1] = dst.origin.y + dst.size.height;
    vertices[5][2] = u0;           vertices[5][3] = v1;

    target_size[0] = (float)target.width;
    target_size[1] = (float)target.height;

    [encoder setRenderPipelineState:opaque ? vd_pipeline_opaque : vd_pipeline];
    [encoder setVertexBytes:vertices length:sizeof(vertices) atIndex:0];
    [encoder setVertexBytes:target_size length:sizeof(target_size) atIndex:1];
    [encoder setFragmentTexture:texture atIndex:0];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    vd_stat_frame_quads++;
}

/* Destination rectangle of a layer surface inside the layer, in layer-local
 * device pixels.  Returns TRUE for a client-area drawable, FALSE for a
 * full-window surface.  Mirrors the registration heuristics (including the
 * fallback for older registrations which carried no destination). */
static void vd_draw_quad(id<MTLRenderCommandEncoder> encoder, id<MTLTexture> texture,
                         CGRect dst, CGSize target, int opaque)
{
    vd_draw_quad_uv(encoder, texture, 0.0f, 0.0f, 1.0f, 1.0f, dst, target, opaque);
}

static void vd_hud_release(void)
{
    if (vd_hud_texture) { [vd_hud_texture release]; vd_hud_texture = nil; }
    vd_hud_w = vd_hud_h = 0;
}

/* Rebuild the HUD bitmap at most twice per second.  The counters used for the
 * rates are separate from the debug statistics so the overlay works without
 * VD_LAYER_DEBUG. */
static void vd_hud_update(CGSize target, double scale, unsigned int layers, BOOL metalfx,
                          unsigned int src_w, unsigned int src_h,
                          unsigned int dst_w, unsigned int dst_h)
{
    CFTimeInterval now = CFAbsoluteTimeGetCurrent();
    double dt, fps, frame_ms;
    char text[5][256];
    CTFontRef font;
    CGColorRef white;
    const void *keys[2];
    const void *values[2];
    CFDictionaryRef attrs;
    CTLineRef lines[5];
    double max_width = 0.0;
    unsigned int i, count = 5;
    unsigned int width, height;
    CGContextRef ctx;
    CGColorSpaceRef space;
    CGPathRef path;
    MTLTextureDescriptor *hud_desc;
    id<MTLTexture> texture;

    if (!vd_hud_enabled) return;
    if (vd_hud_texture && now - vd_hud_last_update < 0.5) return;

    if (vd_hud_period_start > 0.0)
    {
        dt = now - vd_hud_period_start;
        if (dt < 0.05) dt = 0.05;
        fps = vd_hud_frames / dt;
    }
    else
    {
        /* The first overlay after enabling: no interval has elapsed yet. */
        dt = 0.5;
        fps = 60.0;
        vd_hud_frames = vd_hud_quads = vd_hud_partial = vd_hud_full = 0;
        vd_hud_resize = vd_hud_empty = 0;
    }
    frame_ms = fps > 0.0 ? 1000.0 / fps : 0.0;

    snprintf(text[0], sizeof(text[0]), "VD compositor  %s",
             metalfx ? "MetalFX" : "Metal");
    if (metalfx)
        snprintf(text[1], sizeof(text[1]), "upscale %ux%u -> %ux%u  scale %.2f",
                 src_w, src_h, dst_w, dst_h, scale);
    else
        snprintf(text[1], sizeof(text[1]), "upscale off  scale %.2f", scale);
    snprintf(text[2], sizeof(text[2]), "FPS %.1f  frame %.1f ms  quads %.2f",
             fps, frame_ms, vd_hud_frames ? (double)vd_hud_quads / vd_hud_frames : 0.0);
    snprintf(text[3], sizeof(text[3]), "drawable %ux%u  layers %u",
             dst_w, dst_h, layers);
    snprintf(text[4], sizeof(text[4]), "partial %.0f/s  full %.0f/s  resize %.0f/s  empty %.0f/s",
             vd_hud_partial / dt, vd_hud_full / dt, vd_hud_resize / dt, vd_hud_empty / dt);

    if (vd_hud_period_start > 0.0)
    {
        vd_hud_frames = vd_hud_quads = vd_hud_partial = vd_hud_full = vd_hud_resize = vd_hud_empty = 0;
    }
    vd_hud_period_start = now;
    vd_hud_last_update = now;

    font = CTFontCreateWithName(CFSTR("Menlo"), 22.0, NULL);
    white = CGColorCreateGenericRGB(1.0, 1.0, 1.0, 1.0);
    keys[0] = kCTFontAttributeName;
    keys[1] = kCTForegroundColorAttributeName;
    values[0] = font;
    values[1] = white;
    attrs = CFDictionaryCreate(NULL, keys, values, 2,
                               &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

    for (i = 0; i < count; i++)
    {
        CFStringRef string = CFStringCreateWithCString(NULL, text[i], kCFStringEncodingUTF8);
        CFAttributedStringRef attributed = CFAttributedStringCreate(NULL, string, attrs);
        double line_width;

        lines[i] = CTLineCreateWithAttributedString(attributed);
        line_width = CTLineGetTypographicBounds(lines[i], NULL, NULL, NULL);
        if (line_width > max_width) max_width = line_width;
        CFRelease(attributed);
        CFRelease(string);
    }

    width = (unsigned int)(max_width + 32.0);
    height = count * 28 + 24;
    if (width < 320) width = 320;
    if (width > 1024) width = 1024;

    space = CGColorSpaceCreateDeviceRGB();
    ctx = CGBitmapContextCreate(NULL, width, height, 8, width * 4, space,
                                kCGBitmapByteOrder32Little | kCGImageAlphaPremultipliedFirst);
    CGColorSpaceRelease(space);
    if (ctx)
    {
        CGRect rect = CGRectMake(0, 0, width, height);

        path = CGPathCreateWithRoundedRect(rect, 12.0, 12.0, NULL);
        CGContextAddPath(ctx, path);
        CGPathRelease(path);
        CGContextSetRGBFillColor(ctx, 0.04, 0.05, 0.08, 0.62);
        CGContextFillPath(ctx);

        for (i = 0; i < count; i++)
        {
            CGContextSetTextPosition(ctx, 16.0, height - 26.0 - i * 28.0);
            CTLineDraw(lines[i], ctx);
        }

        hud_desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                      width:width height:height mipmapped:NO];
        hud_desc.usage = MTLTextureUsageShaderRead;
        hud_desc.storageMode = MTLStorageModeShared;
        texture = [vd_device newTextureWithDescriptor:hud_desc];
        [texture replaceRegion:MTLRegionMake2D(0, 0, width, height) mipmapLevel:0
                     withBytes:CGBitmapContextGetData(ctx) bytesPerRow:width * 4];
        if (vd_hud_texture) [vd_hud_texture release];
        vd_hud_texture = texture;
        vd_hud_w = width;
        vd_hud_h = height;
        CGContextRelease(ctx);
    }

    for (i = 0; i < count; i++) CFRelease(lines[i]);
    CFRelease(attrs);
    CGColorRelease(white);
    CFRelease(font);
}

static void vd_draw_hud(id<MTLRenderCommandEncoder> encoder, CGSize target, double scale,
                        unsigned int layers, BOOL metalfx,
                        unsigned int src_w, unsigned int src_h,
                        unsigned int dst_w, unsigned int dst_h)
{
    double width, height, s = 1.0;
    CGRect dst;

    if (!vd_hud_enabled) return;
    vd_hud_update(target, scale, layers, metalfx, src_w, src_h, dst_w, dst_h);
    if (!vd_hud_texture) return;

    width = vd_hud_w;
    height = vd_hud_h;
    if (width > target.width - 24.0) s = (target.width - 24.0) / width;
    if (height * s > target.height - 24.0) s = (target.height - 24.0) / height;
    if (s <= 0.0) return;

    dst = CGRectMake(12.0, 12.0, width * s, height * s);
    vd_draw_quad_uv(encoder, vd_hud_texture, 0.0f, 0.0f, 1.0f, 1.0f, dst, target, 0);
}

static BOOL vd_layer_surface_dest(const struct vd_metal_layer *layer, CGRect rect,
                                  int *x, int *y, unsigned int *width, unsigned int *height)
{
    int sx = layer->surface.dest_x, sy = layer->surface.dest_y;
    unsigned int sw = layer->surface.dest_width, sh = layer->surface.dest_height;
    BOOL client;

    if (!sw && layer->surface.width && layer->surface.height &&
        (layer->surface.width < (unsigned int)(rect.size.width + 0.5) ||
         layer->surface.height < (unsigned int)(rect.size.height + 0.5)))
    {
        /* Older registrations carried no destination rectangle.  A smaller
         * client-area drawable is centred inside the window frame, which
         * gives the right 4px border for a standard DWM frame. */
        sx = ((int)rect.size.width - (int)layer->surface.width) / 2;
        sy = (int)rect.size.height - (int)layer->surface.height - 4;
        if (sy < 0) sy = 0;
        sw = layer->surface.width;
        sh = layer->surface.height;
    }

    client = layer->surface.surface_id && sw &&
             (sx || sy ||
              sw < (unsigned int)(rect.size.width + 0.5) ||
              sh < (unsigned int)(rect.size.height + 0.5));

    *x = sx;
    *y = sy;
    *width = sw;
    *height = sh;
    return client;
}

/* Publisher sequence numbers are assigned by the wineserver and increase by
 * one per accepted publish of a layer (wrapping through 1, never 0).  A frame
 * may only replace the displayed one if its sequence is strictly newer; an
 * equal or older sequence is a duplicate or a late publish of an old frame
 * and must keep the current front.  The comparison is wrap-safe. */
static BOOL vd_seq_newer(uint32_t seq, uint32_t reference)
{
    return (int32_t)(seq - reference) > 0;
}

void vd_metal_host_render(const struct vd_metal_layer *layers, unsigned int count)
{
    id<CAMetalDrawable> drawable;
    id<MTLCommandBuffer> command_buffer;
    MTLRenderPassDescriptor *pass;
    id<MTLRenderCommandEncoder> encoder;
    CGSize drawable_size, target;
    double desktop_scale = 1.0, offset_x = 0.0, offset_y = 0.0;
    double hud_scale = 1.0;
    unsigned int dst_w, dst_h;
    BOOL use_metalfx = NO;
    unsigned int i;

    if (!vd_layer || !vd_window || !vd_view) return;
    if (![vd_window isVisible] || [vd_window isMiniaturized]) return;

    vd_update_layer_geometry();
    drawable_size = vd_layer.drawableSize;
    if (drawable_size.width < 1.0 || drawable_size.height < 1.0) return;

    drawable = [vd_layer nextDrawable];
    if (!drawable)
    {
        if (vd_debug_enabled()) vd_log("no drawable");
        vd_stat_drawable_failures++;
        return;
    }

    dst_w = (unsigned int)drawable.texture.width;
    dst_h = (unsigned int)drawable.texture.height;
    use_metalfx = vd_metalfx_enabled && vd_metalfx_prepare(dst_w, dst_h);
    target = use_metalfx ? CGSizeMake(vd_metalfx_src_w, vd_metalfx_src_h) : drawable_size;

    if (vd_desktop_size.width > 0.5 && vd_desktop_size.height > 0.5)
    {
        double sx = target.width / vd_desktop_size.width;
        double sy = target.height / vd_desktop_size.height;
        double hsx = drawable_size.width / vd_desktop_size.width;
        double hsy = drawable_size.height / vd_desktop_size.height;

        desktop_scale = sx < sy ? sx : sy;
        offset_x = (target.width - vd_desktop_size.width * desktop_scale) / 2.0;
        offset_y = (target.height - vd_desktop_size.height * desktop_scale) / 2.0;
        hud_scale = hsx < hsy ? hsx : hsy;
    }

    vd_stat_frame_quads = 0;
    vd_render_frame++;

    pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = use_metalfx ? vd_metalfx_source : drawable.texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);

    command_buffer = [vd_queue commandBuffer];
    encoder = [command_buffer renderCommandEncoderWithDescriptor:pass];
    [encoder setRenderPipelineState:vd_pipeline];

    if (vd_background_texture && vd_desktop_size.width > 0.5)
    {
        CGRect dst = CGRectMake(offset_x, offset_y,
                                vd_desktop_size.width * desktop_scale,
                                vd_desktop_size.height * desktop_scale);
        vd_draw_quad(encoder, vd_background_texture, dst, target, 1);
    }

    for (i = 0; i < count; i++)
    {
        struct vd_layer_texture *layer_texture;
        struct vd_texture_cache_entry *cache_entry = NULL;
        id<MTLTexture> candidate = nil, retired = nil;
        CGRect pending_rect = layers[i].rect;
        CGRect dst;
        BOOL has_client, accept_seq = NO;
        int sx = 0, sy = 0;
        unsigned int sw = 0, sh = 0;

        if (!layers[i].visible) continue;
        if (pending_rect.size.width < 0.5 || pending_rect.size.height < 0.5) continue;

        layer_texture = vd_layer_texture_get(layers[i].context_id, TRUE);

        /* A position change applies immediately.  A size change only updates
         * the displayed geometry together with a matching texture, so the
         * compositor never stretches the old frame to the new size. */
        if (layer_texture)
        {
            unsigned int pending_w = (unsigned int)(pending_rect.size.width + 0.5);
            unsigned int pending_h = (unsigned int)(pending_rect.size.height + 0.5);

            /* The layer rectangle (and therefore the window border) follows
             * the server immediately; only the content waits for a matching
             * texture and is drawn cropped in the meantime. */
            if (layer_texture->displayed_valid &&
                (layer_texture->last_pending_width != pending_w ||
                 layer_texture->last_pending_height != pending_h))
                layer_texture->resize_frame = vd_render_frame;
            layer_texture->last_pending_width = pending_w;
            layer_texture->last_pending_height = pending_h;
            if (layer_texture->displayed_valid)
                layer_texture->displayed_rect = pending_rect;
        }

        /* A transient mismatch (the producer is still rebuilding the swap
         * chain) keeps the 1:1 crop so a resize never stretches the previous
         * frame.  A mismatch which persists means the drawable did not follow
         * the window (e.g. a fullscreen swap chain left behind by a
         * fullscreen -> windowed switch); then the whole drawable/base is
         * scaled into the destination instead of being cropped forever. */
        if (layer_texture && layer_texture->displayed_valid && layer_texture->front)
        {
            if (layer_texture->displayed_client &&
                ((unsigned int)layer_texture->front.width != layer_texture->displayed_width ||
                 (unsigned int)layer_texture->front.height != layer_texture->displayed_height))
                layer_texture->client_mismatch_frames++;
            else
                layer_texture->client_mismatch_frames = 0;

        }

        has_client = (layer_texture && layer_texture->displayed_valid) ?
                     layer_texture->displayed_client :
                     vd_layer_surface_dest(&layers[i], pending_rect, &sx, &sy, &sw, &sh);

        /* Resolve the base image (title bar and frame below the client
         * drawable).  The window owner publishes it through its own server
         * slot and sequence, so it is ordered independently of the client
         * frame: a new base is adopted as soon as it arrives, which also
         * repaints the frame while the client is paused. */
        if (layer_texture)
        {
            if (layers[i].base_valid && layers[i].base_surface.surface_id)
            {
                unsigned int base_w = layers[i].base_surface.dest_width ?
                                      layers[i].base_surface.dest_width : layers[i].base_surface.width;
                unsigned int base_h = layers[i].base_surface.dest_height ?
                                      layers[i].base_surface.dest_height : layers[i].base_surface.height;

                if (!layer_texture->base ||
                    layer_texture->base_surface_id != layers[i].base_surface.surface_id ||
                    vd_seq_newer(layers[i].base_surface.seq, layer_texture->base_seq))
                {
                    id<MTLTexture> base_tex = vd_texture_for_surface(&layers[i].base_surface,
                                                                     layers[i].context_id, NULL);
                    if (base_tex)
                    {
                        [base_tex retain];
                        if (layer_texture->base) [layer_texture->base release];
                        layer_texture->base = base_tex;
                        layer_texture->base_surface_id = layers[i].base_surface.surface_id;
                        layer_texture->base_seq = layers[i].base_surface.seq;
                    }
                }
                if (layer_texture->base)
                {
                    layer_texture->base_content_width = base_w;
                    layer_texture->base_content_height = base_h;
                }
            }
            else if (layer_texture->base)
            {
                /* The layer has no base any more (re-registration or no frame
                 * published): never keep drawing an older window's frame. */
                [layer_texture->base release];
                layer_texture->base = nil;
                layer_texture->base_surface_id = 0;
                layer_texture->base_seq = 0;
                layer_texture->base_content_width = 0;
                layer_texture->base_content_height = 0;
            }
        }

        /* Accept a newly published layer surface.  The frame sequence is
         * assigned by the wineserver and increases strictly per layer, so it
         * is the only authority for "this is a newer complete frame": a zero,
         * duplicate or late (older) sequence must keep the current front, no
         * matter which IOSurface it names.  In particular an in-place update
         * (same surface id) is only displayed when its sequence advanced. */
        if (layers[i].surface.surface_id)
        {
            if (!layers[i].surface.seq)
            {
                vd_stat_seq_zero++;
                if (vd_trace_surface())
                    vd_log("VDTRACE surface reject ctx=%u surface=%u seq=0 (no published frame)",
                           layers[i].context_id, layers[i].surface.surface_id);
            }
            else if (layer_texture && layer_texture->published_seq)
            {
                if (layers[i].surface.seq == layer_texture->published_seq)
                {
                    /* The current frame was re-delivered together with a
                     * geometry or z-order change; nothing new to display. */
                    vd_stat_seq_repeat++;
                }
                else if (!vd_seq_newer(layers[i].surface.seq, layer_texture->published_seq))
                {
                    /* A late publish of a frame older than the displayed one
                     * must not replace it.  With a server-owned sequence this
                     * is a protocol error, so make it visible. */
                    vd_stat_seq_stale++;
                    if (vd_trace_surface())
                        vd_log("VDTRACE surface reject ctx=%u surface=%u seq=%u older than %u",
                               layers[i].context_id, layers[i].surface.surface_id,
                               layers[i].surface.seq, layer_texture->published_seq);
                }
                else
                {
                    accept_seq = YES;
                    layer_texture->published_seq = layers[i].surface.seq;
                }
            }
            else
            {
                accept_seq = YES;
                if (layer_texture) layer_texture->published_seq = layers[i].surface.seq;
            }
        }

        if (accept_seq)
        {
            if (layer_texture && layer_texture->front &&
                layer_texture->front_surface_id == layers[i].surface.surface_id)
            {
                /* The producer rewrote the displayed IOSurface in place: the
                 * texture aliases it, so advancing front_seq is what makes
                 * this a new displayed frame instead of a repeat. */
                layer_texture->front_seq = layers[i].surface.seq;
                vd_note_surface_by_id(&layers[i].surface);
                if (layer_texture->back &&
                    layer_texture->back_surface_id == layers[i].surface.surface_id)
                    layer_texture->back_seq = layers[i].surface.seq;
            }
            else if (layer_texture)
            {
                if (layer_texture->back &&
                    layer_texture->back_surface_id == layers[i].surface.surface_id)
                    layer_texture->back_seq = layers[i].surface.seq;
                else
                {
                    candidate = vd_texture_for_surface(&layers[i].surface, layers[i].context_id,
                                                       &cache_entry);
                    if (candidate)
                    {
                        vd_note_surface(cache_entry, &layers[i].surface);
                        [candidate retain];
                        if (layer_texture->back) [layer_texture->back release];
                        layer_texture->back = candidate;
                        layer_texture->back_surface_id = layers[i].surface.surface_id;
                        layer_texture->back_seq = layers[i].surface.seq;
                    }
                }
            }
            else
            {
                /* More than 128 layers: sample the cache entry this frame. */
                candidate = vd_texture_for_surface(&layers[i].surface, layers[i].context_id,
                                                   &cache_entry);
                if (candidate) vd_note_surface(cache_entry, &layers[i].surface);
            }
        }

        /* Commit the matching content size.  With the grow-only ring a
         * resize usually reuses the same IOSurface, so the same front texture
         * can receive the new content (the producer sequence says so).  The
         * commit updates the content geometry, and swaps the texture when a
         * new ring was allocated, in one step.  A content size which does not
         * match the pending layer size stays in back until it does. */
        if (accept_seq && layer_texture)
        {
            BOOL client = vd_layer_surface_dest(&layers[i], pending_rect, &sx, &sy, &sw, &sh);
            BOOL have_candidate = layer_texture->back &&
                                  layer_texture->back_surface_id == layers[i].surface.surface_id &&
                                  layer_texture->back_seq == layers[i].surface.seq;
            BOOL same_front = layer_texture->front &&
                              layer_texture->front_surface_id == layers[i].surface.surface_id &&
                              layer_texture->front_seq == layers[i].surface.seq;
            unsigned int content_w = layers[i].surface.dest_width;
            unsigned int content_h = layers[i].surface.dest_height;
            BOOL match = NO;

            if (!content_w || !content_h)
            {
                id<MTLTexture> t = have_candidate ? layer_texture->back :
                                   same_front ? layer_texture->front : nil;
                content_w = t ? (unsigned int)t.width : 0;
                content_h = t ? (unsigned int)t.height : 0;
            }

            if ((have_candidate || same_front) && content_w && content_h)
            {
                if (client)
                    match = YES;
                else
                {
                    sx = 0;
                    sy = 0;
                    sw = content_w;
                    sh = content_h;
                    match = content_w == (unsigned int)(pending_rect.size.width + 0.5) &&
                            content_h == (unsigned int)(pending_rect.size.height + 0.5);
                }
            }

            if (match)
            {
                unsigned int old_content_w = layer_texture->displayed_content_width;
                unsigned int old_content_h = layer_texture->displayed_content_height;
                BOOL cropped;

                cropped = layer_texture->displayed_client &&
                          ((unsigned int)layer_texture->front.width > layer_texture->displayed_width ||
                           (unsigned int)layer_texture->front.height > layer_texture->displayed_height);

                if (have_candidate)
                {
                    retired = layer_texture->front;
                    layer_texture->front = layer_texture->back;
                    layer_texture->front_surface_id = layer_texture->back_surface_id;
                    layer_texture->front_seq = layer_texture->back_seq;
                    layer_texture->back = nil;
                    layer_texture->back_surface_id = layer_texture->back_seq = 0;
                }
                else
                    layer_texture->front_seq = layers[i].surface.seq;

                layer_texture->displayed_valid = YES;
                layer_texture->displayed_rect = pending_rect;
                layer_texture->displayed_client = client;
                layer_texture->displayed_x = sx;
                layer_texture->displayed_y = sy;
                layer_texture->displayed_width = sw;
                layer_texture->displayed_height = sh;
                layer_texture->displayed_content_width = client ? sw : content_w;
                layer_texture->displayed_content_height = client ? sh : content_h;
                layer_texture->displayed_opaque = layers[i].surface.opaque ? YES : NO;
                has_client = client;

                vd_stat_presents++;
                if (have_candidate)
                    vd_stat_swaps++;
                else
                    vd_stat_in_place++;

                /* The displayed frame is exactly the accepted publish: the
                 * host never displays a sequence it did not receive from the
                 * wineserver, and never a zero sequence. */
                /* Hashing/reading the texture back is expensive; only trace
                 * the transition into/out of a crop and a periodic sample. */
                if (vd_trace_surface() &&
                    (cropped != layer_texture->trace_crop ||
                     (vd_stat_presents % 120) == 0))
                {
                    uint64_t present_hash;
                    uint32_t present_tl, present_center;

                    layer_texture->trace_crop = cropped;
                    present_hash = vd_hash_texture_rows(layer_texture->front,
                                                        &present_tl, &present_center);

                    vd_log("VDTRACE surface present #%u ctx=%u surface=%u seq=%u front_seq=%u %s "
                           "tex=%ux%u dest=%d,%d %ux%u displayed=%ux%u client=%d %s "
                           "hash=%016llx px_tl=%08x px_c=%08x",
                           vd_stat_presents, layers[i].context_id,
                           layer_texture->front_surface_id, layers[i].surface.seq,
                           layer_texture->front_seq,
                           have_candidate ? "swap" : "in-place",
                           (unsigned int)layer_texture->front.width,
                           (unsigned int)layer_texture->front.height,
                           layers[i].surface.dest_x, layers[i].surface.dest_y,
                           layers[i].surface.dest_width, layers[i].surface.dest_height,
                           layer_texture->displayed_width, layer_texture->displayed_height,
                           (int)layer_texture->displayed_client, cropped ? "MISMATCH" : "MATCH",
                           (unsigned long long)present_hash, present_tl, present_center);
                    if ((vd_stat_presents % 120) == 0)
                        vd_log("VDTRACE surface present-summary #%u last_seq=%u swaps=%u in-place=%u "
                               "zero=%u stale=%u repeat=%u",
                               vd_stat_presents, layer_texture->front_seq,
                               vd_stat_swaps, vd_stat_in_place,
                               vd_stat_seq_zero, vd_stat_seq_stale, vd_stat_seq_repeat);
                }

                if (layer_texture->resize_frame && old_content_w && old_content_h &&
                    (old_content_w != layer_texture->displayed_content_width ||
                     old_content_h != layer_texture->displayed_content_height))
                {
                    unsigned int latency = vd_render_frame - layer_texture->resize_frame;

                    vd_stat_resize_commits++;
                    vd_hud_resize++;
                    vd_stat_resize_latency_sum += latency;
                    if (latency > vd_stat_resize_latency_max)
                        vd_stat_resize_latency_max = latency;
                    if (vd_debug_enabled())
                        vd_log("layer %u resize %ux%u -> %ux%u committed after %u frame(s)",
                               layers[i].context_id, old_content_w, old_content_h,
                               layer_texture->displayed_content_width,
                               layer_texture->displayed_content_height, latency);
                    layer_texture->resize_frame = 0;
                }
                else if (layer_texture->resize_frame && old_content_w && old_content_h)
                    layer_texture->resize_frame = 0;
            }
        }

        if (retired)
        {
            [command_buffer addCompletedHandler:^(id<MTLCommandBuffer> buffer)
            {
                (void)buffer;
                [retired release];
            }];
        }


        if (vd_debug_enabled() && (vd_frame_number % 60) == 0)
            vd_log("layer %u displayed %g,%g %gx%g content %ux%u client %d pending %g,%g %gx%g%s",
                   layers[i].context_id,
                   layer_texture ? layer_texture->displayed_rect.origin.x : pending_rect.origin.x,
                   layer_texture ? layer_texture->displayed_rect.origin.y : pending_rect.origin.y,
                   layer_texture ? layer_texture->displayed_rect.size.width : pending_rect.size.width,
                   layer_texture ? layer_texture->displayed_rect.size.height : pending_rect.size.height,
                   layer_texture ? layer_texture->displayed_content_width : 0,
                   layer_texture ? layer_texture->displayed_content_height : 0,
                   has_client, pending_rect.origin.x, pending_rect.origin.y,
                   pending_rect.size.width, pending_rect.size.height, "");

        /* The base frame is sampled 1:1 from its content subrect at the layer
         * origin.  A base published for a different geometry (the old
         * fullscreen window surface after a windowed switch) is not scaled
         * into the new layer: that produced a fake title bar / enlarged
         * residue.  Skip it until the window owner republishes the frame at
         * this size. */
        if (layers[i].base_valid && layers[i].base_surface.surface_id &&
            layer_texture && layer_texture->base)
        {
            unsigned int layer_w = (unsigned int)(layer_texture->displayed_rect.size.width + 0.5);
            unsigned int layer_h = (unsigned int)(layer_texture->displayed_rect.size.height + 0.5);
            unsigned int base_w = layer_texture->base_content_width;
            unsigned int base_h = layer_texture->base_content_height;
            BOOL draw_base;

            if (!base_w) base_w = (unsigned int)layer_texture->base.width;
            if (!base_h) base_h = (unsigned int)layer_texture->base.height;
            draw_base = base_w == layer_w && base_h == layer_h;

            if (vd_trace_surface() &&
                (draw_base != layer_texture->trace_base_draw || (vd_render_frame % 120) == 0))
            {
                layer_texture->trace_base_draw = draw_base;
                vd_log("VDTRACE base draw ctx=%u surface=%u seq=%u tex=%ux%u content=%ux%u "
                       "layer=%ux%u %s",
                       layers[i].context_id, layer_texture->base_surface_id,
                       layer_texture->base_seq,
                       (unsigned int)layer_texture->base.width,
                       (unsigned int)layer_texture->base.height,
                       base_w, base_h, layer_w, layer_h,
                       draw_base ? "DRAW" : "SKIP-STALE");
            }
            if (draw_base)
            {
                dst.origin.x = offset_x + layer_texture->displayed_rect.origin.x * desktop_scale;
                dst.origin.y = offset_y + layer_texture->displayed_rect.origin.y * desktop_scale;
                dst.size.width = base_w * desktop_scale;
                dst.size.height = base_h * desktop_scale;
                vd_draw_quad_uv(encoder, layer_texture->base, 0.0f, 0.0f,
                                (float)base_w / layer_texture->base.width,
                                (float)base_h / layer_texture->base.height,
                                dst, target, layers[i].base_surface.opaque);
            }
        }

        /* Draw the displayed frame.  The layer rectangle follows the server
         * immediately; the content is cropped to it until the producer
         * publishes a frame matching the new size. */
        if (layer_texture && layer_texture->displayed_valid && layer_texture->front)
        {
            if (layer_texture->displayed_client)
            {
                /* During a resize the old frame is cropped 1:1 so it is never
                 * stretched.  If the drawable stays at the old size (the
                 * producer did not resize the swap chain), the whole texture
                 * is scaled into the destination instead, so the client area
                 * always shows a complete frame. */
                BOOL fit = layer_texture->client_mismatch_frames >= VD_CLIENT_FIT_FRAMES;
                unsigned int src_w, src_h;
                float u1, v1;

                if (fit)
                {
                    src_w = (unsigned int)layer_texture->front.width;
                    src_h = (unsigned int)layer_texture->front.height;
                    u1 = 1.0f;
                    v1 = 1.0f;
                }
                else
                {
                    src_w = layer_texture->displayed_width;
                    src_h = layer_texture->displayed_height;
                    if (src_w > (unsigned int)layer_texture->front.width)
                        src_w = (unsigned int)layer_texture->front.width;
                    if (src_h > (unsigned int)layer_texture->front.height)
                        src_h = (unsigned int)layer_texture->front.height;
                    u1 = (float)src_w / layer_texture->front.width;
                    v1 = (float)src_h / layer_texture->front.height;
                }
                if (src_w && src_h)
                {
                    dst.origin.x = offset_x + (layer_texture->displayed_rect.origin.x +
                                               layer_texture->displayed_x) * desktop_scale;
                    dst.origin.y = offset_y + (layer_texture->displayed_rect.origin.y +
                                               layer_texture->displayed_y) * desktop_scale;
                    dst.size.width = (fit ? layer_texture->displayed_width : src_w) * desktop_scale;
                    dst.size.height = (fit ? layer_texture->displayed_height : src_h) * desktop_scale;
                    vd_draw_quad_uv(encoder, layer_texture->front, 0.0f, 0.0f, u1, v1,
                                    dst, target, layer_texture->displayed_opaque);
                }
                if (vd_trace_surface() && fit != layer_texture->trace_fit)
                {
                    vd_log("VDTRACE client draw ctx=%u tex=%ux%u dest=%ux%u fit=%d",
                           layers[i].context_id,
                           (unsigned int)layer_texture->front.width,
                           (unsigned int)layer_texture->front.height,
                           layer_texture->displayed_width, layer_texture->displayed_height,
                           fit ? 1 : 0);
                    layer_texture->trace_fit = fit;
                }
            }
            else
            {
                unsigned int layer_w = (unsigned int)(layer_texture->displayed_rect.size.width + 0.5);
                unsigned int layer_h = (unsigned int)(layer_texture->displayed_rect.size.height + 0.5);
                unsigned int content_w = layer_texture->displayed_content_width;
                unsigned int content_h = layer_texture->displayed_content_height;

                if (!content_w) content_w = (unsigned int)layer_texture->front.width;
                if (!content_h) content_h = (unsigned int)layer_texture->front.height;
                if (content_w > layer_w) content_w = layer_w;
                if (content_h > layer_h) content_h = layer_h;
                if (content_w && content_h)
                {
                    dst.origin.x = offset_x + layer_texture->displayed_rect.origin.x * desktop_scale;
                    dst.origin.y = offset_y + layer_texture->displayed_rect.origin.y * desktop_scale;
                    dst.size.width = content_w * desktop_scale;
                    dst.size.height = content_h * desktop_scale;
                    vd_draw_quad_uv(encoder, layer_texture->front, 0.0f, 0.0f,
                                    (float)content_w / layer_texture->front.width,
                                    (float)content_h / layer_texture->front.height,
                                    dst, target, layer_texture->displayed_opaque);
                }
            }
            if (layer_texture->resize_frame || layer_texture->back)
                vd_stat_front_kept++;
        }
        else if (!layer_texture && candidate)
        {
            /* More than 128 layers: draw this cache entry with the geometry
             * the server published for it. */
            has_client = vd_layer_surface_dest(&layers[i], pending_rect, &sx, &sy, &sw, &sh);
            if (has_client)
            {
                dst.origin.x = offset_x + (pending_rect.origin.x + sx) * desktop_scale;
                dst.origin.y = offset_y + (pending_rect.origin.y + sy) * desktop_scale;
                dst.size.width = sw * desktop_scale;
                dst.size.height = sh * desktop_scale;
            }
            else
            {
                dst.origin.x = offset_x + pending_rect.origin.x * desktop_scale;
                dst.origin.y = offset_y + pending_rect.origin.y * desktop_scale;
                dst.size.width = pending_rect.size.width * desktop_scale;
                dst.size.height = pending_rect.size.height * desktop_scale;
            }
            vd_draw_quad(encoder, candidate, dst, target, layers[i].surface.opaque);
        }
        else
        {
            vd_stat_no_texture++;
            vd_hud_empty++;
        }

    }

    /* The HUD is drawn after the scene (and, with MetalFX, after the
     * upscale), so the overlay is always at the drawable resolution and is
     * never part of the upscaled desktop image. */
    vd_hud_frames++;
    vd_hud_quads += vd_stat_frame_quads;

    if (!use_metalfx)
    {
        vd_draw_hud(encoder, drawable_size, hud_scale, count, NO, 0, 0, dst_w, dst_h);
        [encoder endEncoding];
    }
    else
    {
        MTLRenderPassDescriptor *final_pass;
        CGSize px = CGSizeMake(dst_w, dst_h);

        [encoder endEncoding];

        vd_metalfx_scaler.colorTexture = vd_metalfx_source;
        vd_metalfx_scaler.inputContentWidth = vd_metalfx_src_w;
        vd_metalfx_scaler.inputContentHeight = vd_metalfx_src_h;
        vd_metalfx_scaler.outputTexture = vd_metalfx_output;
        [vd_metalfx_scaler encodeToCommandBuffer:command_buffer];

        /* Use the framebuffer-only drawable as a render target.  The upscale
         * quad covers it completely and also counts toward the debug stats. */
        final_pass = [MTLRenderPassDescriptor renderPassDescriptor];
        final_pass.colorAttachments[0].texture = drawable.texture;
        final_pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
        final_pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        encoder = [command_buffer renderCommandEncoderWithDescriptor:final_pass];
        vd_draw_quad(encoder, vd_metalfx_output, CGRectMake(0, 0, dst_w, dst_h), px, 1);
        vd_draw_hud(encoder, px, hud_scale, count, YES,
                    vd_metalfx_src_w, vd_metalfx_src_h, dst_w, dst_h);
        [encoder endEncoding];

        /* The source/output textures are reused by the next frame; keep one
         * MetalFX frame in flight at a time so it cannot still be reading
         * them.  The direct path is not affected. */
        vd_metalfx_previous = [command_buffer retain];
    }

    [command_buffer presentDrawable:drawable];
    [command_buffer commit];
    /* Keep the newest command buffer only so detach can wait for the GPU
     * before releasing all front/back references. */
    if (vd_last_command_buffer) [vd_last_command_buffer release];
    vd_last_command_buffer = [command_buffer retain];

    vd_stat_frames++;
    vd_stat_quads += vd_stat_frame_quads;
    if (vd_debug_enabled())
    {
        CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();

        if (!vd_stat_period_start)
            vd_stat_period_start = now;
        else if (now - vd_stat_period_start >= 1.0)
        {
            double seconds = now - vd_stat_period_start;

            vd_log("render stats: %.1f frames/s, %.2f quads/frame, %u drawable failure(s)/s, "
                   "%u duplicate base quad(s) skipped, %.1f front kept/s, %.1f empty layer(s)/s, "
                   "%.1f resize commit(s)/s, %.1f frame latency avg, %u max, "
                   "damage %.1f partial/s %.1f full/s %.1f kB/s, "
                   "present %.1f/s (%.1f swap, %.1f in-place), %u seq rejected/s "
                   "(%u zero, %u late, %u repeat)",
                   (double)vd_stat_frames / seconds,
                   vd_stat_frames ? (double)vd_stat_quads / vd_stat_frames : 0.0,
                   vd_stat_drawable_failures, vd_stat_dedup_base,
                   (double)vd_stat_front_kept / seconds,
                   (double)vd_stat_no_texture / seconds,
                   (double)vd_stat_resize_commits / seconds,
                   vd_stat_resize_commits ?
                       (double)vd_stat_resize_latency_sum / vd_stat_resize_commits : 0.0,
                   vd_stat_resize_latency_max,
                   (double)vd_stat_partial_surfaces / seconds,
                   (double)vd_stat_full_surfaces / seconds,
                   (double)vd_stat_damage_bytes / seconds / 1024.0,
                   (double)vd_stat_presents / seconds,
                   (double)vd_stat_swaps / seconds,
                   (double)vd_stat_in_place / seconds,
                   vd_stat_seq_stale + vd_stat_seq_zero,
                   vd_stat_seq_zero, vd_stat_seq_stale, vd_stat_seq_repeat);
            vd_stat_period_start = now;
            vd_stat_frames = 0;
            vd_stat_quads = 0;
            vd_stat_drawable_failures = 0;
            vd_stat_dedup_base = 0;
            vd_stat_front_kept = 0;
            vd_stat_no_texture = 0;
            vd_stat_resize_commits = 0;
            vd_stat_resize_latency_sum = 0;
            vd_stat_resize_latency_max = 0;
            vd_stat_partial_surfaces = 0;
            vd_stat_full_surfaces = 0;
            vd_stat_damage_bytes = 0;
            vd_stat_presents = 0;
            vd_stat_in_place = 0;
            vd_stat_swaps = 0;
            vd_stat_seq_zero = 0;
            vd_stat_seq_stale = 0;
            vd_stat_seq_repeat = 0;
        }
    }

    if (vd_debug_enabled() && (vd_frame_number % 60) == 0)
        vd_log("frame %u: %u layer(s), drawable %gx%g scene %gx%g scale %.3f offset %g,%g%s",
               vd_frame_number, count, drawable_size.width, drawable_size.height,
               target.width, target.height, desktop_scale, offset_x, offset_y,
               use_metalfx ? " (MetalFX)" : "");
}

void vd_metal_host_content_resized(void *window)
{
    if (!window || (void *)vd_window != window) return;
    vd_update_layer_geometry();
}

void vd_metal_host_set_content_size(void *window, CGSize size)
{
    if (!window || (void *)vd_window != window) return;
    if (size.width < 1.0 || size.height < 1.0) return;

    vd_content_size = size;
    vd_content_size_valid = YES;
    vd_apply_layer_geometry(size);
}
