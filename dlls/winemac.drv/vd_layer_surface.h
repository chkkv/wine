/*
 * Wine virtual desktop compositor - shared surface description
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

#ifndef __WINE_VD_LAYER_SURFACE_H
#define __WINE_VD_LAYER_SURFACE_H

#include <stdint.h>

/* A rectangle of a layer surface, in device pixels with a top-left origin.
 * A zero width or height means "no damage information", which every consumer
 * must treat as "the whole surface changed". */
struct vd_layer_damage
{
    int          x;
    int          y;
    unsigned int width;
    unsigned int height;
};

/* Description of the IOSurface which carries the pixels of one virtual
 * desktop layer.  It is produced in the window owner process and sent to the
 * desktop host through the wineserver layer registration.  All dimensions are
 * in device pixels.  @surface_id is an IOSurfaceID (zero when the layer has
 * no shared surface and must be composited from the CAContext instead). */
struct vd_layer_surface_info
{
    uint32_t     surface_id;
    unsigned int width;
    unsigned int height;
    unsigned int stride;
    unsigned int format;
    /* Destination rectangle inside the window layer, in device pixels.
     * Zero dimensions mean "the whole layer rectangle". */
    int          dest_x;
    int          dest_y;
    unsigned int dest_width;
    unsigned int dest_height;
    int          opaque;    /* nonzero when the alpha channel is not meaningful */
    /* Frame sequence.  On the wire (set_desktop_layer_surface) this is the
     * producer's own frame id, only used to match the damage request.  The
     * server assigns a separate, strictly increasing host sequence which is
     * what get_desktop_layers reports and what the host orders frames by. */
    unsigned int seq;
    /* Ring slot of the producer which currently holds this frame.  The
     * producer keeps three surfaces per context and accumulates the damage of
     * every frame into the slots it is not writing (the buffer age).  The
     * host uses the slot to decide whether a surface change is a real slot
     * switch (=> the whole texture changed) or a repeat of the same slot. */
    unsigned int slot;
    /* Damage of this frame inside @width x @height, in device pixels.  This
     * is the region which was actually copied into the IOSurface for @seq:
     * on a partial upload it is the accumulated damage of that ring slot,
     * on a full upload it is the whole surface.  @damage_seq is the
     * host-visible sequence of the frame the damage belongs to (the server
     * stores its own sequence here, not the producer frame id); it equals
     * @seq when the damage is valid, and a different value means "the whole
     * surface changed" so the host must not use the rectangle. */
    unsigned int damage_seq;
    int          dirty_x;
    int          dirty_y;
    unsigned int dirty_width;
    unsigned int dirty_height;
};

#endif /* __WINE_VD_LAYER_SURFACE_H */
