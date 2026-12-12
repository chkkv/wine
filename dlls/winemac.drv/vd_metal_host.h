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

#ifndef __WINE_VD_METAL_HOST_H
#define __WINE_VD_METAL_HOST_H

#include <CoreGraphics/CoreGraphics.h>
#include <stdint.h>

#include "vd_layer_surface.h"

/* One virtual desktop child, in the form consumed by the Metal compositor.
 * Rectangles are in virtual desktop device pixels with a top-left origin. */
struct vd_metal_layer
{
    uint32_t     context_id;
    CGRect       rect;
    unsigned int z;
    unsigned int seq;
    int          visible;
    struct vd_layer_surface_info surface;
    struct vd_layer_surface_info base_surface;
    int          base_valid;
};

/* TRUE when a Metal device and the compositor shaders are usable. */
int vd_metal_host_available(void);

/* Create the CAMetalLayer inside @window's content view.  The window is an
 * NSWindow pointer.  Returns TRUE on success. */
int vd_metal_host_attach(void *window);
void vd_metal_host_detach(void);

/* Desktop background (the image painted by explorer), in Win32 device
 * pixels.  The image is copied into a Metal texture. */
void vd_metal_host_set_background(void *window, CGImageRef image);

/* Guest desktop size in device pixels. */
void vd_metal_host_set_desktop_size(CGSize size);

/* Composite the layers and present one frame.  Must run on the main thread. */
void vd_metal_host_render(const struct vd_metal_layer *layers, unsigned int count);

/* The layer @context_id disappeared from the desktop (closed or hidden).
 * Release the front/back textures retained for it; in-flight command buffers
 * keep their own references until they complete. */
void vd_metal_host_forget_layer(uint32_t context_id);

/* The content view was resized: refresh the drawable and render again. */
void vd_metal_host_content_resized(void *window);

/* Cocoa reports the new content view size synchronously (live resize, zoom)
 * before AppKit has necessarily updated -[NSView bounds].  Apply it to the
 * Metal layer immediately so the content scale never lags the window. */
void vd_metal_host_set_content_size(void *window, CGSize size);

/* Optional MetalFX spatial upscaling / HUD overlay.  The setters are called
 * from the Cocoa display menu on the main thread; they only update state. */
BOOL vd_metal_host_metalfx_supported(void);
BOOL vd_metal_host_metalfx_enabled(void);
BOOL vd_metal_host_set_metalfx(BOOL enable);
BOOL vd_metal_host_hud_enabled(void);
void vd_metal_host_set_hud(BOOL enable);

#endif /* __WINE_VD_METAL_HOST_H */
