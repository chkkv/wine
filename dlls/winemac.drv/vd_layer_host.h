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
 */

#ifndef __WINE_VD_LAYER_HOST_H
#define __WINE_VD_LAYER_HOST_H

#include <stdint.h>
#include <CoreGraphics/CoreGraphics.h>

#include "vd_layer_surface.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Host the CALayer owned by another Wine process (identified by the
 * CAContext contextId) inside the virtual desktop window.
 *
 * rect is the layer frame expressed in desktop client coordinates with a
 * top-left origin, i.e. the same coordinates as the Win32 RECT sent over
 * the wineserver protocol.  The functions convert to the content view's
 * layer coordinate system (which may be flipped) themselves.
 *
 * z orders the hosted layers back-to-front: a larger z is closer to the
 * viewer.  Ties keep their insertion order.
 *
 * @base is the optional full-window surface below a client drawable (the title
 * bar and frame).  It is published by the window owner through its own server
 * slot and is never derived from @surface.  Passing NULL keeps the previous
 * base (legacy registration); a zero surface_id in a non-NULL @base clears it.
 */
void macdrv_host_layer_add(uint32_t context_id, CGRect rect, unsigned int z,
                           const struct vd_layer_surface_info *surface,
                           const struct vd_layer_surface_info *base);
void macdrv_host_layer_update(uint32_t context_id, CGRect rect, unsigned int z, int visible,
                              const struct vd_layer_surface_info *surface,
                              const struct vd_layer_surface_info *base);
void macdrv_host_layer_remove(uint32_t context_id);
void macdrv_host_layer_update_all(void);

/* Re-mount the CALayerHost of a context because the producer changed the
 * context's layer tree (for example it added a Metal layer).  This creates a
 * new CALayerHost for the same context id, which makes the window server
 * re-read the remote layer tree; updating properties on the old host is not
 * guaranteed to pick up sublayers added after the context was first hosted. */
void macdrv_host_layer_refresh(uint32_t context_id);

/* Integration hook for M0: bind the host to the Cocoa desktop window.
 * Passing NULL unbinds the current window but keeps the registered layers
 * so that they can be re-attached to a new window.  If this is never called,
 * the host falls back to the largest visible layer-backed NSWindow. */
void macdrv_host_layer_set_window(void *window);

/* Size of the virtual desktop in Win32 device pixels (the resolution the
 * guest sees).  The layer host uses it to derive the uniform scale factor
 * that maps the fixed-size desktop onto the (user-resizable) content view. */
void macdrv_host_layer_set_desktop_size(CGSize size);

/* Give the desktop window's own surface (the desktop background painted by
 * explorer) to the layer host so it is rendered inside the scaled content
 * container instead of the content view's layer.  The image is retained. */
void macdrv_host_layer_set_background(void *window, CGImageRef image);

/* Notify the host that the content view size of the bound desktop window
 * changed (live resize, zoom) so the content can be re-scaled immediately.
 * @size is the new content view size in points, computed synchronously by
 * Cocoa; it must not be fetched from the Win32 message path. */
void macdrv_host_layer_content_resized(void *window, CGSize size);

/* Display-menu integration.  The host must be the bound desktop window and
 * the Metal compositor must be active; the items are greyed otherwise. */
BOOL macdrv_host_layer_metal_available(void);
BOOL macdrv_host_layer_metalfx_supported(void);
BOOL macdrv_host_layer_metalfx_enabled(void);
BOOL macdrv_host_layer_set_metalfx(BOOL enable);
BOOL macdrv_host_layer_hud_enabled(void);
void macdrv_host_layer_set_hud(BOOL enable);

/* Convert a point in the desktop window's content view coordinates (points,
 * top-left origin) to virtual desktop Win32 coordinates, undoing the content
 * scale and the letterbox offset.  Returns FALSE if @window is not the bound
 * desktop window or its geometry is not known yet. */
BOOL macdrv_virtual_desktop_view_to_win(void *window, CGPoint *point);

#ifdef __cplusplus
}
#endif

#endif /* __WINE_VD_LAYER_HOST_H */
