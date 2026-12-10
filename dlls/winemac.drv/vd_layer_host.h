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
 */
void macdrv_host_layer_add(uint32_t context_id, CGRect rect, unsigned int z);
void macdrv_host_layer_update(uint32_t context_id, CGRect rect, unsigned int z, int visible);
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

#ifdef __cplusplus
}
#endif

#endif /* __WINE_VD_LAYER_HOST_H */
