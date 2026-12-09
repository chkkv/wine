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

#include <stdint.h>
#include <CoreGraphics/CoreGraphics.h>

/*
 * Client side (the process which owns a Win32 window) of the cross-process
 * virtual desktop compositor.
 *
 * Every layer context is a CAContext with a single root CALayer.  The context
 * id can be handed to another process (e.g. through the wineserver) and hosted
 * there with a CALayerHost.  Contents are plain CGImages, i.e. this is the CPU
 * compositing path; no IOSurface/Metal is involved yet.
 *
 * All functions must be called from the process' main thread, because they
 * talk to Core Animation.  They are safe to call without an NSApplication
 * (a plain CFRunLoop, or even no run loop at all, is sufficient), but the
 * usual macdrv setup (NSApp on the main thread) is of course fine too.
 */

/* Create a CAContext plus its root CALayer.
 *
 * Returns the CAContextID (non-zero) on success.  The id uniquely identifies
 * the content within the window server and is what the desktop process passes
 * to -[CALayerHost setContextId:].  Returns 0 on failure.
 */
uint32_t macdrv_create_layer_context(void);

/* Replace the contents of the layer context @cid with @image and resize its
 * root layer to @bounds.
 *
 * @image may be NULL to clear the layer.  The image is retained by the layer
 * context, so the caller may release its own reference after this call.  The
 * change is committed (CATransaction) and flushed to the window server before
 * the function returns.
 *
 * Unknown @cid values are ignored.
 */
void macdrv_update_layer_contents(uint32_t cid, CGImageRef image, CGRect bounds);

/* Destroy a layer context created by macdrv_create_layer_context().
 *
 * The context is invalidated, which also removes it from every CALayerHost
 * displaying it.  Unknown @cid values are ignored.
 */
void macdrv_destroy_layer_context(uint32_t cid);

#endif /* __WINE_VD_LAYER_PRODUCER_H */
