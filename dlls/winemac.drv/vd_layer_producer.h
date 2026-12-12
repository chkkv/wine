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

#ifndef __WINE_VD_LAYER_PRODUCER_H
#define __WINE_VD_LAYER_PRODUCER_H

#include <stddef.h>
#include <stdint.h>
#include <CoreGraphics/CoreGraphics.h>

#include "vd_layer_surface.h"

/*
 * Client side (the process which owns a Win32 window) of the cross-process
 * virtual desktop compositor.
 *
 * Every layer context is a CAContext with a single root layer.  When Metal is
 * available the root layer is a CAMetalLayer: window pixels are uploaded
 * straight into the IOSurface backing the current drawable, so the window
 * server composites GPU memory instead of decoding a CGImage on every frame.
 * If Metal is unavailable (or VD_LAYER_CPU=1 is set) the same context uses a
 * plain CALayer and the legacy CGImage path.
 *
 * All functions must be called from the process' main thread, because they
 * talk to Core Animation.  They are safe to call without an NSApplication
 * (a plain CFRunLoop, or even no run loop at all, is sufficient), but the
 * usual macdrv setup (NSApp on the main thread) is of course fine too.
 */

/* Create a CAContext plus its root layer.
 *
 * @contents_scale is the number of device pixels per layer point (2.0 on a
 * Retina display).  Layer geometry is expressed in points everywhere, while
 * the pixel data handed to the update functions is expressed in device
 * pixels, exactly like the Win32 window surface.
 *
 * Returns the CAContextID (non-zero) on success.  The id uniquely identifies
 * the content within the window server and is what the desktop process passes
 * to -[CALayerHost setContextId:].  Returns 0 on failure.
 */
uint32_t macdrv_create_layer_context(double contents_scale);

/* True if the context presents through a CAMetalLayer (shared IOSurface)
 * instead of the CPU CGImage path.  Unknown or zero context ids are not GPU. */
int macdrv_layer_context_is_gpu(uint32_t cid);

/* True when the producer is publishing frames through cross-process shared
 * IOSurfaces (the Metal compositor), i.e. when every window surface flush
 * would copy the whole window into an IOSurface.  FALSE for the legacy
 * CALayerHost compositor and the CPU path, which do not need frame pacing. */
int macdrv_layer_context_uses_shared_surface(void);

/* Attach a view's layer as a sublayer of the layer context @cid.
 *
 * Used by the client surface path (OpenGL/Vulkan/D3DMetal/DXMT): the Metal
 * (or GL) layer of a window hosted in the virtual desktop is composited as
 * part of the same CAContext as the window's GDI window surface, so the
 * desktop process keeps hosting a single context per window.
 *
 * @view is a macdrv_view (WineContentView) whose layer tree should be
 * attached, @frame is in the layer's point coordinates (bottom-left origin,
 * like CALayer), @scale is the device-pixel-to-point scale for the attached
 * subtree and @visible controls the layer's hidden property.
 *
 * Returns TRUE on success.  Must be called on the main thread.
 */
int macdrv_layer_context_attach_view(uint32_t cid, void *view, CGRect frame, double scale, int visible);

/* Remove a view's layer from whatever superlayer it is attached to.
 * Must be called on the main thread. */
void macdrv_layer_context_detach_view(void *view);

/* Upload one window surface frame to the layer context.
 *
 * @pixels points at a top-down 32bpp BGRA buffer (the Wine window surface),
 * @stride is its byte pitch and @width / @height are in device pixels.
 * @opaque tells whether the alpha channel is meaningful.
 *
 * @damage describes the region which changed since the previous upload, in
 * the same top-left device-pixel coordinates as @pixels.  A partial upload is
 * only used when the producer writes the same ring slot as the previous
 * frame: that slot already contains the previous frame in full, so copying
 * the current damage is sufficient.  Every slot switch (first frame, resize,
 * periodic full, or a D3D/DXMT/OpenGL/Vulkan client drawable frame) writes
 * the whole slot; this prevents a rotated slot from displaying pixels from
 * several frames ago when a producer path did not report its damage.
 * NULL or an empty rectangle means "unknown", which forces a full upload.
 * @full_frame forces a full upload regardless of @damage (set for windows
 * with a client drawable whose present is a complete swap-chain image).
 * VD_DIRTY_UPLOAD=0 disables the partial path and VD_DIRTY_FULL_INTERVAL=N
 * forces a full upload every N published frames (0 disables it).
 *
 * Returns TRUE when the frame was consumed.  Returns FALSE when this context
 * uses the CPU path (or Metal stopped working); the caller must then build a
 * CGImage and call macdrv_update_layer_contents().  Geometry (layer bounds,
 * contentsScale, drawable size) is updated from @width / @height and the
 * context contents scale.
 */
int macdrv_update_layer_pixels(uint32_t cid, const void *pixels, size_t stride,
                               unsigned int width, unsigned int height, int opaque,
                               const struct vd_layer_damage *damage, int full_frame,
                               struct vd_layer_surface_info *surface);

/* Replace the contents of the layer context @cid with @image and resize its
 * root layer to @bounds.
 *
 * This is the CPU fallback path and is also kept for the self-test.  @bounds
 * is expressed in device pixels and converted to points using the contents
 * scale; the image itself must have the same pixel size as @bounds.
 *
 * @image may be NULL to clear the layer.  The image is retained by the layer
 * context, so the caller may release its own reference after this call.  The
 * change is committed (CATransaction) and flushed to the window server before
 * the function returns.
 *
 * Unknown @cid values are ignored.
 */
void macdrv_update_layer_contents(uint32_t cid, CGImageRef image, CGRect bounds);

/* Update the device-pixel-to-point scale of every context owned by this
 * process (the display mode changed between Retina and non-Retina). */
void macdrv_update_layer_scale(double contents_scale);

/* Destroy a layer context created by macdrv_create_layer_context().
 *
 * The context is invalidated, which also removes it from every CALayerHost
 * displaying it.  Unknown @cid values are ignored.
 */
void macdrv_destroy_layer_context(uint32_t cid);

#endif /* __WINE_VD_LAYER_PRODUCER_H */
