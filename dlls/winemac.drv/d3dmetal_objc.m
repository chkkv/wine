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

#if defined(__x86_64__)

#include "config.h"

#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>
#import <Metal/Metal.h>
#import <CoreFoundation/CoreFoundation.h>
#import <IOSurface/IOSurface.h>
#import <objc/runtime.h>

#include "macdrv_cocoa.h"
#import "cocoa_app.h"
#import "cocoa_event.h"
#import "cocoa_window.h"
#import "d3dmetal_objc.h"

#pragma GCC diagnostic ignored "-Wdeclaration-after-statement"


@implementation WineMetalLayer

    @synthesize wineClientSurface = _wineClientSurface;
    @synthesize publishSurface = _publishSurface;
    @synthesize publishTexture = _publishTexture;
    @synthesize publishQueue = _publishQueue;

    - (void) dealloc
    {
        if (_publishSurface) CFRelease(_publishSurface);
        if (_publishTexture) [_publishTexture release];
        if (_publishQueue) [_publishQueue release];
        [super dealloc];
    }

    /* CAMetalLayer drawables are private IOSurfaces.  Copy the current
     * drawable into a global IOSurface so the desktop host can find it with
     * IOSurfaceLookup(), which is the cross-process contract of the
     * compositor.  The copy is synchronous: the host may sample the surface
     * as soon as it sees the new id. */
    - (IOSurfaceRef) publishSurfaceForTexture:(id<MTLTexture>)texture
    {
        NSUInteger width = texture.width, height = texture.height;
        CFMutableDictionaryRef properties;
        CFNumberRef number;
        IOSurfaceRef surface;
        MTLTextureDescriptor *descriptor;
        id<MTLCommandBuffer> command_buffer;
        id<MTLBlitCommandEncoder> blit;
        int value;

        if (!width || !height) return NULL;

        if (!_publishQueue)
            _publishQueue = [self.device newCommandQueue];

        if (!_publishSurface ||
            IOSurfaceGetWidth(_publishSurface) != width ||
            IOSurfaceGetHeight(_publishSurface) != height)
        {
            if (_publishTexture)
            {
                [_publishTexture release];
                _publishTexture = nil;
            }
            if (_publishSurface)
            {
                CFRelease(_publishSurface);
                _publishSurface = NULL;
            }

            properties = CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
                                                   &kCFTypeDictionaryKeyCallBacks,
                                                   &kCFTypeDictionaryValueCallBacks);
            if (!properties) return NULL;
            value = (int)width;
            number = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &value);
            CFDictionarySetValue(properties, kIOSurfaceWidth, number);
            CFRelease(number);
            value = (int)height;
            number = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &value);
            CFDictionarySetValue(properties, kIOSurfaceHeight, number);
            CFRelease(number);
            value = 4;
            number = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &value);
            CFDictionarySetValue(properties, kIOSurfaceBytesPerElement, number);
            CFRelease(number);
            value = 'BGRA';
            number = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &value);
            CFDictionarySetValue(properties, kIOSurfacePixelFormat, number);
            CFRelease(number);
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            CFDictionarySetValue(properties, kIOSurfaceIsGlobal, kCFBooleanTrue);
#pragma clang diagnostic pop
            surface = IOSurfaceCreate(properties);
            CFRelease(properties);
            if (!surface) return NULL;

            descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                            width:width
                                                                           height:height
                                                                        mipmapped:NO];
            descriptor.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
            descriptor.storageMode = MTLStorageModeShared;
            _publishTexture = [self.device newTextureWithDescriptor:descriptor iosurface:surface plane:0];
            if (!_publishTexture)
            {
                CFRelease(surface);
                return NULL;
            }

            _publishSurface = surface;
        }

        command_buffer = [_publishQueue commandBuffer];
        blit = [command_buffer blitCommandEncoder];
        [blit copyFromTexture:texture
                  sourceSlice:0
                  sourceLevel:0
                 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(width, height, 1)
                    toTexture:_publishTexture
             destinationSlice:0
             destinationLevel:0
            destinationOrigin:MTLOriginMake(0, 0, 0)];
        [blit endEncoding];
        [command_buffer commit];

        return _publishSurface;
    }

    /* Extend [CAMetalLayer nextDrawable] so client_surface_present() can be
     * called for the corresponding client_surface.
     */
    - (id<CAMetalDrawable>) nextDrawable
    {
        id<CAMetalDrawable> drawable = [super nextDrawable];
        void *client_surface = self.wineClientSurface;
        static int debug_count;

        if (getenv("VD_LAYER_DEBUG") && debug_count++ < 8)
            fprintf(stderr, "vd_layer_producer: WineMetalLayer nextDrawable client=%p drawable=%p iosurface=%p\n",
                    client_surface, drawable, drawable ? drawable.texture.iosurface : NULL);
        NSView *view = nil;
        WineWindow *window = nil;

        /* CAMetalLayer's delegate is the WineMetalView that contains it (seems like that's always true
         * for an NSView backing layer).  That WineMetalView's parent is the
         * client_surface->cocoa_view WineContentView, it has the client_surface set on it as an
         * associated object.  For an off-screen virtual desktop child there is no NSWindow; the
         * client_surface is stored on the layer when it is created instead. */
        if ([self.delegate isKindOfClass:NSClassFromString(@"WineMetalView")])
        {
            view = (NSView *)self.delegate;
            if ([view.superview isKindOfClass:NSClassFromString(@"WineContentView")])
            {
                if (!client_surface)
                    client_surface = macdrv_get_view_client_surface((macdrv_view)view.superview);
                if ([view.window isKindOfClass:NSClassFromString(@"WineWindow")])
                    window = (WineWindow *)view.window;
            }
        }

        if (client_surface)
        {
            if (window)
            {
                macdrv_event* event;
                event = macdrv_create_event(CLIENT_SURFACE_PRESENTED, window);
                event->client_surface_presented.client_surface = client_surface;

                WineEventQueue *queue = [window queue];
                [queue postEvent:event];
                macdrv_release_event(event);
            }

            /* Publish the drawable's IOSurface so the desktop host can
             * composite it with Metal instead of hosting the CAContext. */
            if (drawable && drawable.texture)
            {
                IOSurfaceRef surface = [self publishSurfaceForTexture:drawable.texture];
                if (surface)
                {
                    uint32_t sid = IOSurfaceGetID(surface);
                    if (getenv("VD_LAYER_DEBUG"))
                        fprintf(stderr, "vd_layer_producer: drawable surface %u %zux%zu stride %zu for context %p\n",
                                sid, IOSurfaceGetWidth(surface), IOSurfaceGetHeight(surface),
                                IOSurfaceGetBytesPerRow(surface), client_surface);
                    macdrv_client_surface_set_drawable_surface(client_surface, sid,
                            (unsigned int)IOSurfaceGetWidth(surface),
                            (unsigned int)IOSurfaceGetHeight(surface),
                            (unsigned int)IOSurfaceGetBytesPerRow(surface), 80 /* BGRA8Unorm */);
                }
            }
        }

        return drawable;
    }

@end

#endif
