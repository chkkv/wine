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
    unsigned int seq;       /* producer frame sequence, makes repeats visible */
};

#endif /* __WINE_VD_LAYER_SURFACE_H */
