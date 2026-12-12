/*
 * Mac graphics driver hooks used by D3DMetal (part of the Apple Game Porting Toolkit)
 *
 * Copyright 2025 Brendan Shanks for CodeWeavers, Inc.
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

#if defined(__x86_64__) || defined(__aarch64__)

#import <QuartzCore/QuartzCore.h>
#import <IOSurface/IOSurface.h>

@interface WineMetalLayer : CAMetalLayer

/* The client_surface which owns this layer, set when the layer is created.
 * The layer can be used without an NSWindow (a virtual desktop child), so it
 * cannot rely on walking the AppKit view hierarchy to find its window. */
@property (nonatomic, assign) void *wineClientSurface;

/* Global IOSurface holding a copy of the last drawable.  CAMetalLayer
 * drawables are not global IOSurfaces, so the desktop process cannot look
 * them up directly. */
@property (nonatomic, assign) IOSurfaceRef publishSurface;
@property (nonatomic, assign) id<MTLTexture> publishTexture;
@property (nonatomic, assign) id<MTLCommandQueue> publishQueue;

@end

#endif
