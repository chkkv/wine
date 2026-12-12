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

#include "config.h"

#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>
#import <Metal/Metal.h>
#import <CoreFoundation/CoreFoundation.h>
#import <IOSurface/IOSurface.h>
#import <objc/runtime.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pthread.h>

#include "macdrv_cocoa.h"
#import "cocoa_app.h"
#import "cocoa_event.h"
#import "cocoa_window.h"
#import "d3dmetal_objc.h"

#pragma GCC diagnostic ignored "-Wdeclaration-after-statement"

/* VD_TRACE_SURFACE pixel pairing.
 *
 * A drawable texture only contains the frame the drawable last presented.
 * The copy below runs from that drawable's addPresentedHandler block, i.e.
 * after the application rendered and presented the frame, so:
 *
 *   - src_hash is sampled from the just-presented drawable before the blit;
 *   - dst_hash is sampled from the shared IOSurface after the blit;
 *   - the host's "surface present" hash is sampled from that same IOSurface
 *     when it commits the sequence.
 *
 * src_hash == dst_hash == host hash (for the matching seq/copy) is the
 * expected, correct state.  Before the copy was moved into the presented
 * handler it ran from nextDrawable, where src_hash was the drawable's
 * previous frame: that produced a "DIFF" line here and the host displayed an
 * old frame under a fresh sequence.  The copy serial ties the producer lines
 * to "VDTRACE surface publish ... copy=N" and the host's
 * "VDTRACE surface present ... seq=N".
 */
struct vd_pixel_sample
{
    uint64_t     hash;
    uint32_t     pixel_tl;
    uint32_t     pixel_center;
    unsigned int width;
    unsigned int height;
};

static uint64_t vd_hash_bytes(const unsigned char *bytes, size_t size)
{
    uint64_t hash = 1469598103934665603ULL;
    size_t i;

    for (i = 0; i < size; i++)
    {
        hash ^= bytes[i];
        hash *= 1099511628211ULL;
    }
    return hash;
}

/* Copy nine rows (1/8 steps plus the centre row) of @texture into a shared
 * buffer and hash them.  Nine rows of a 1024-wide frame are 36 KB, cheap
 * enough for a diagnostic run, and a stale frame differs from the current
 * one in essentially every row. */
static BOOL vd_sample_texture(id<MTLDevice> device, id<MTLCommandQueue> queue,
                              id<MTLTexture> texture, struct vd_pixel_sample *sample)
{
    enum { ROW_COUNT = 9 };
    NSUInteger width, height, row_bytes;
    id<MTLBuffer> buffer;
    id<MTLCommandBuffer> command_buffer;
    id<MTLBlitCommandEncoder> blit;
    const unsigned char *bytes;
    unsigned int k;

    memset(sample, 0, sizeof(*sample));
    if (!device || !queue || !texture) return NO;
    if (texture.pixelFormat != MTLPixelFormatBGRA8Unorm &&
        texture.pixelFormat != MTLPixelFormatBGRA8Unorm_sRGB) return NO;

    width = texture.width;
    height = texture.height;
    if (!width || !height) return NO;
    row_bytes = width * 4;
    buffer = [device newBufferWithLength:row_bytes * ROW_COUNT
                                 options:MTLResourceStorageModeShared];
    if (!buffer) return NO;

    command_buffer = [queue commandBuffer];
    blit = [command_buffer blitCommandEncoder];
    for (k = 0; k < ROW_COUNT; k++)
    {
        NSUInteger y = (k < ROW_COUNT - 1) ? (height * k) / (ROW_COUNT - 1) : height / 2;

        [blit copyFromTexture:texture
                  sourceSlice:0
                  sourceLevel:0
                 sourceOrigin:MTLOriginMake(0, y, 0)
                   sourceSize:MTLSizeMake(width, 1, 1)
                     toBuffer:buffer
            destinationOffset:row_bytes * k
       destinationBytesPerRow:row_bytes
      destinationBytesPerImage:0];
    }
    [blit endEncoding];
    [command_buffer commit];
    [command_buffer waitUntilCompleted];

    bytes = [buffer contents];
    sample->width = (unsigned int)width;
    sample->height = (unsigned int)height;
    sample->hash = vd_hash_bytes(bytes, row_bytes * ROW_COUNT);
    memcpy(&sample->pixel_tl, bytes, 4);
    memcpy(&sample->pixel_center, bytes + row_bytes * (ROW_COUNT - 1) + (width / 2) * 4, 4);
    [buffer release];
    return YES;
}

static uint64_t vd_now_us(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

/* The presented handlers of successive drawables may run concurrently and all
 * of them copy into the one shared publish IOSurface of this layer.  Serialise
 * the copy + pending update so the surface always contains exactly the frame
 * named by the publish that follows it. */
static pthread_mutex_t vd_publish_mutex = PTHREAD_MUTEX_INITIALIZER;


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

    /* CAMetalLayer drawables are private IOSurfaces.  Copy the drawable into
     * a global IOSurface so the desktop host can find it with
     * IOSurfaceLookup(), which is the cross-process contract of the
     * compositor.  The copy is synchronous: the host may sample the surface
     * as soon as the new id is published.
     *
     * This method must only be called from the drawable's presented handler.
     * nextDrawable merely *acquires* a drawable whose texture still contains
     * the frame that drawable presented on its previous turn in the ring;
     * copying there publishes an old frame under a fresh sequence and is the
     * stale-frame flash this driver used to show.  The presented handler runs
     * after the application rendered and presented the frame, so the copied
     * pixels are the frame the sequence names. */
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
        /* The host samples this surface as soon as the new id is published;
         * without waiting, the first sample of a frame can still see the
         * previous (or an empty) buffer contents.  The frame sequence is
         * advanced by the publisher only after this wait returns. */
        [command_buffer waitUntilCompleted];

        if (getenv("VD_TRACE_SURFACE"))
        {
            static unsigned int copy_count;

            if ((++copy_count % 120) == 1)
                fprintf(stderr, "VDTRACE surface copy #%u iosurface=%u %zux%zu stride %zu completed\n",
                        copy_count, (unsigned)IOSurfaceGetID(_publishSurface),
                        IOSurfaceGetWidth(_publishSurface), IOSurfaceGetHeight(_publishSurface),
                        IOSurfaceGetBytesPerRow(_publishSurface));
        }

        return _publishSurface;
    }

    /* Copy the drawable which was just presented into the shared IOSurface and
     * hand it to the publisher.
     *
     * nextDrawable only *acquires* a drawable: at that moment its texture still
     * contains the frame this drawable presented on its previous turn in the
     * CAMetalLayer ring (the frame before the one about to be rendered).  The
     * presented handler is the first point where the texture contains the
     * frame the application actually rendered and put on screen for this
     * sequence, so the copy belongs here.  Copying on acquisition is what made
     * the host flash an older frame on every publish while the sequence kept
     * increasing. */
    - (void) publishPresentedTexture:(id<MTLTexture>)texture
                       clientSurface:(void *)client_surface
                          copySerial:(unsigned int)copy_serial
                               trace:(BOOL)trace
    {
        struct vd_pixel_sample source_sample, copy_sample;
        IOSurfaceRef source_surface, surface;
        uint32_t source_sid, sid;
        uint64_t copy_start, copy_us;
        BOOL have_copy = NO;

        if (!texture || !client_surface) return;
        memset(&source_sample, 0, sizeof(source_sample));
        memset(&copy_sample, 0, sizeof(copy_sample));

        pthread_mutex_lock(&vd_publish_mutex);
        if (!_publishQueue)
            _publishQueue = [self.device newCommandQueue];

        source_surface = texture.iosurface;
        source_sid = source_surface ? (uint32_t)IOSurfaceGetID(source_surface) : 0;
        if (trace)
            vd_sample_texture(self.device, _publishQueue, texture, &source_sample);

        copy_start = vd_now_us();
        surface = [self publishSurfaceForTexture:texture];
        copy_us = vd_now_us() - copy_start;
        if (!surface)
        {
            pthread_mutex_unlock(&vd_publish_mutex);
            return;
        }

        sid = IOSurfaceGetID(surface);
        if (trace && _publishTexture)
            have_copy = vd_sample_texture(self.device, _publishQueue, _publishTexture, &copy_sample);

        if (trace)
        {
            fprintf(stderr, "VDTRACE drawable presented #%u drawable_tex=%p src_iosurf=%u %ux%u "
                    "hash=%016llx px_tl=%08x px_c=%08x dst_iosurf=%u copy_us=%llu\n",
                    copy_serial, texture, source_sid,
                    (unsigned int)texture.width, (unsigned int)texture.height,
                    (unsigned long long)source_sample.hash, source_sample.pixel_tl,
                    source_sample.pixel_center, sid, (unsigned long long)copy_us);
            fprintf(stderr, "VDTRACE drawable copy #%u client=%p drawable_tex=%p src_iosurf=%u %ux%u "
                    "src_hash=%016llx src_px_tl=%08x src_px_c=%08x dst_iosurf=%u dst_hash=%016llx "
                    "dst_px_tl=%08x dst_px_c=%08x copy_us=%llu %s\n",
                    copy_serial, client_surface, texture, source_sid,
                    (unsigned int)texture.width, (unsigned int)texture.height,
                    (unsigned long long)source_sample.hash, source_sample.pixel_tl,
                    source_sample.pixel_center, sid, (unsigned long long)copy_sample.hash,
                    copy_sample.pixel_tl, copy_sample.pixel_center, (unsigned long long)copy_us,
                    have_copy && copy_sample.hash == source_sample.hash ? "SAME" : "DIFF");
            fflush(stderr);
        }

        macdrv_client_surface_set_drawable_surface(client_surface, sid,
                (unsigned int)IOSurfaceGetWidth(surface),
                (unsigned int)IOSurfaceGetHeight(surface),
                (unsigned int)IOSurfaceGetBytesPerRow(surface), 80 /* BGRA8Unorm */,
                copy_serial,
                have_copy ? copy_sample.hash : 0,
                copy_sample.pixel_tl, copy_sample.pixel_center);
        pthread_mutex_unlock(&vd_publish_mutex);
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

            /* The shared IOSurface is written from the presented handler,
             * which is the first moment the drawable holds the frame the
             * application actually presented.  nextDrawable must not copy
             * here: the texture still contains this drawable's previous frame
             * (one CAMetalLayer ring slot old), and publishing that with a new
             * sequence is the stale-frame flash this code fixes. */
            if (drawable && drawable.texture && client_surface)
            {
                static unsigned int acquire_count, copy_count;
                unsigned int copy_serial, acquire_serial = 0;
                BOOL trace = NO;

                copy_serial = __atomic_add_fetch(&copy_count, 1, __ATOMIC_RELAXED);
                if (getenv("VD_TRACE_SURFACE"))
                {
                    acquire_serial = __atomic_add_fetch(&acquire_count, 1, __ATOMIC_RELAXED);
                    trace = acquire_serial <= 900 || (acquire_serial % 30) == 0;
                }

                [drawable addPresentedHandler:^(id<MTLDrawable> presented) {
                    @autoreleasepool
                    {
                        id<CAMetalDrawable> metal_drawable = (id<CAMetalDrawable>)presented;

                        if (!metal_drawable.texture) return;
                        [self publishPresentedTexture:metal_drawable.texture
                                        clientSurface:client_surface
                                           copySerial:copy_serial
                                                trace:trace];
                    }
                }];
            }
        }

        return drawable;
    }

@end

#endif
