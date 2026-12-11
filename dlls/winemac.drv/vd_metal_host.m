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

/*
 * Desktop process side of the virtual desktop compositor (stage 1).
 *
 * Every child window publishes a global IOSurface through the wineserver
 * layer registration.  This file looks those surfaces up, creates a Metal
 * texture for each of them and composites the desktop background plus the
 * child quads into a CAMetalLayer which covers the desktop window's content
 * view.  The old CALayerHost path stays available with VD_COMPOSITOR=legacy.
 */

#include "config.h"

#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vd_metal_host.h"

#define VD_TEXTURE_CACHE_SIZE 32

struct vd_texture_cache_entry
{
    uint32_t      surface_id;
    unsigned int  width;
    unsigned int  height;
    unsigned int  last_used;
    id<MTLTexture> texture;
};

static NSWindow        *vd_window;
static NSView          *vd_view;
static CAMetalLayer    *vd_layer;
static id<MTLDevice>    vd_device;
static id<MTLCommandQueue> vd_queue;
static id<MTLRenderPipelineState> vd_pipeline;
static id<MTLRenderPipelineState> vd_pipeline_opaque;

static CGSize           vd_desktop_size;
static id<MTLTexture>   vd_background_texture;
static CGImageRef       vd_background_image;
static unsigned int     vd_frame_number;

static struct vd_texture_cache_entry vd_textures[VD_TEXTURE_CACHE_SIZE];

static void vd_log(const char *format, ...)
{
    va_list args;

    va_start(args, format);
    fprintf(stderr, "vd_metal_host: ");
    vfprintf(stderr, format, args);
    fprintf(stderr, "\n");
    va_end(args);
    fflush(stderr);
}

static BOOL vd_debug_enabled(void)
{
    const char *value = getenv("VD_LAYER_DEBUG");

    return value && value[0] && strcmp(value, "0") ? YES : NO;
}

static BOOL vd_force_legacy(void)
{
    const char *mode = getenv("VD_COMPOSITOR");
    const char *cpu = getenv("VD_LAYER_CPU");

    if (mode && !strcmp(mode, "legacy")) return YES;
    if (cpu && cpu[0] && strcmp(cpu, "0")) return YES;
    return NO;
}

static id<MTLTexture> vd_texture_for_surface(const struct vd_layer_surface_info *surface)
{
    struct vd_texture_cache_entry *entry = NULL, *oldest = NULL;
    unsigned int i, oldest_use = ~0u;
    IOSurfaceRef io_surface;
    MTLTextureDescriptor *descriptor;
    id<MTLTexture> texture;

    if (!surface || !surface->surface_id || !surface->width || !surface->height)
        return nil;

    for (i = 0; i < VD_TEXTURE_CACHE_SIZE; i++)
    {
        if (vd_textures[i].surface_id == surface->surface_id)
        {
            entry = &vd_textures[i];
            break;
        }
        if (!vd_textures[i].texture)
        {
            if (!entry) entry = &vd_textures[i];
        }
        if (vd_textures[i].last_used < oldest_use)
        {
            oldest_use = vd_textures[i].last_used;
            oldest = &vd_textures[i];
        }
    }

    if (entry && entry->texture &&
        (entry->width != surface->width || entry->height != surface->height))
    {
        [entry->texture release];
        entry->texture = nil;
        entry->surface_id = 0;
    }

    if (!entry)
        entry = oldest;
    if (!entry)
        return nil;

    if (entry->texture)
    {
        entry->last_used = ++vd_frame_number;
        return entry->texture;
    }

    io_surface = IOSurfaceLookup((IOSurfaceID)surface->surface_id);
    if (!io_surface)
    {
        if (vd_debug_enabled())
            vd_log("IOSurfaceLookup(%u) failed", surface->surface_id);
        return nil;
    }

    descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                    width:surface->width
                                                                   height:surface->height
                                                                mipmapped:NO];
    descriptor.usage = MTLTextureUsageShaderRead;
    descriptor.storageMode = MTLStorageModeShared;

    texture = [vd_device newTextureWithDescriptor:descriptor
                                        iosurface:io_surface
                                            plane:0];
    CFRelease(io_surface);

    if (!texture)
    {
        vd_log("failed to create a texture for IOSurface %u (%ux%u)",
               surface->surface_id, surface->width, surface->height);
        return nil;
    }

    if (entry->texture) [entry->texture release];
    entry->surface_id = surface->surface_id;
    entry->width = surface->width;
    entry->height = surface->height;
    entry->last_used = ++vd_frame_number;
    entry->texture = texture;

    if (vd_debug_enabled())
    {
        unsigned char pixel[4] = {0, 0, 0, 0};
        [texture getBytes:pixel bytesPerRow:4 fromRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0];
        vd_log("surface %u -> texture %ux%u pixel %02x%02x%02x%02x",
               surface->surface_id, surface->width, surface->height,
               pixel[0], pixel[1], pixel[2], pixel[3]);
    }

    return texture;
}

/* Copy the desktop background CGImage into a BGRA texture.  The image is
 * produced by surface.c from the same top-down DIB as the window surface, so
 * its provider bytes can normally be uploaded directly. */
static void vd_upload_background(CGImageRef image)
{
    size_t width, height, row_bytes;
    CFDataRef data;
    const UInt8 *bytes;
    MTLTextureDescriptor *descriptor;
    id<MTLTexture> texture;

    if (!image || !vd_device) return;

    width = CGImageGetWidth(image);
    height = CGImageGetHeight(image);
    if (!width || !height) return;

    data = CGImageGetDataProvider(image) ? CGDataProviderCopyData(CGImageGetDataProvider(image)) : NULL;
    if (!data)
    {
        vd_log("background image has no data provider");
        return;
    }

    bytes = CFDataGetBytePtr(data);
    row_bytes = CGImageGetBytesPerRow(image);
    if (!bytes || row_bytes < width * 4 || CFDataGetLength(data) < (CFIndex)(row_bytes * height))
    {
        CFRelease(data);
        vd_log("unsupported background image layout (%zux%zu, row %zu)",
               width, height, row_bytes);
        return;
    }

    descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                    width:width
                                                                   height:height
                                                                mipmapped:NO];
    descriptor.usage = MTLTextureUsageShaderRead;
    descriptor.storageMode = MTLStorageModeShared;
    texture = [vd_device newTextureWithDescriptor:descriptor];
    if (texture)
    {
        [texture replaceRegion:MTLRegionMake2D(0, 0, width, height)
                   mipmapLevel:0
                     withBytes:bytes
                   bytesPerRow:row_bytes];
        if (vd_background_texture) [vd_background_texture release];
        vd_background_texture = texture;
        if (vd_debug_enabled())
            vd_log("background texture %zux%zu", width, height);
    }
    CFRelease(data);
}

static BOOL vd_create_pipeline(void)
{
    static const char *shader_source =
        "#include <metal_stdlib>\n"
        "using namespace metal;\n"
        "struct VOut { float4 position [[position]]; float2 uv; };\n"
        "vertex VOut vd_vertex(const device float4 *vertices [[buffer(0)]],\n"
        "                      constant float2 &target [[buffer(1)]],\n"
        "                      uint vid [[vertex_id]])\n"
        "{\n"
        "    float4 v = vertices[vid];\n"
        "    float2 p = float2(v.x / target.x * 2.0 - 1.0,\n"
        "                      1.0 - v.y / target.y * 2.0);\n"
        "    VOut out;\n"
        "    out.position = float4(p, 0.0, 1.0);\n"
        "    out.uv = float2(v.z, v.w);\n"
        "    return out;\n"
        "}\n"
        "fragment float4 vd_fragment(VOut in [[stage_in]],\n"
        "                            texture2d<float> tex [[texture(0)]])\n"
        "{\n"
        "    constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::linear);\n"
        "    return tex.sample(s, in.uv);\n"
        "}\n";

    NSError *error = nil;
    id<MTLLibrary> library;
    MTLRenderPipelineDescriptor *descriptor;
    MTLRenderPipelineColorAttachmentDescriptor *attachment;

    library = [vd_device newLibraryWithSource:[NSString stringWithUTF8String:shader_source]
                                     options:nil
                                       error:&error];
    if (!library)
    {
        vd_log("failed to compile shaders: %s",
               error ? [[error localizedDescription] UTF8String] : "unknown error");
        return NO;
    }

    descriptor = [[MTLRenderPipelineDescriptor alloc] init];
    descriptor.vertexFunction = [library newFunctionWithName:@"vd_vertex"];
    descriptor.fragmentFunction = [library newFunctionWithName:@"vd_fragment"];
    attachment = descriptor.colorAttachments[0];
    attachment.pixelFormat = MTLPixelFormatBGRA8Unorm;
    attachment.blendingEnabled = YES;
    attachment.sourceRGBBlendFactor = MTLBlendFactorOne;
    attachment.destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    attachment.sourceAlphaBlendFactor = MTLBlendFactorOne;
    attachment.destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;

    vd_pipeline = [vd_device newRenderPipelineStateWithDescriptor:descriptor error:&error];
    if (!vd_pipeline)
    {
        [descriptor release];
        [library release];
        vd_log("failed to create pipeline: %s",
               error ? [[error localizedDescription] UTF8String] : "unknown error");
        return NO;
    }

    /* Opaque windows (including D3D swap chains) may leave the alpha channel
     * at zero; blending them would make the whole window invisible. */
    attachment.blendingEnabled = NO;
    vd_pipeline_opaque = [vd_device newRenderPipelineStateWithDescriptor:descriptor error:&error];
    [descriptor release];
    [library release];

    if (!vd_pipeline_opaque)
    {
        vd_log("failed to create opaque pipeline: %s",
               error ? [[error localizedDescription] UTF8String] : "unknown error");
        return NO;
    }
    return YES;
}

int vd_metal_host_available(void)
{
    static int available = -1;

    if (available >= 0) return available;

    if (vd_force_legacy())
    {
        available = 0;
        return available;
    }

    vd_device = MTLCreateSystemDefaultDevice();
    if (!vd_device)
    {
        vd_log("no Metal device, using the legacy compositor");
        available = 0;
        return available;
    }
    [vd_device retain];

    vd_queue = [vd_device newCommandQueue];
    if (!vd_queue || !vd_create_pipeline())
    {
        [vd_queue release];
        vd_queue = nil;
        [vd_device release];
        vd_device = nil;
        available = 0;
        return available;
    }

    available = 1;
    vd_log("using the Metal compositor");
    return available;
}

int vd_metal_host_attach(void *window)
{
    NSWindow *ns_window = (NSWindow *)window;
    NSView *view;
    CALayer *view_layer;
    double scale;

    if (!vd_metal_host_available() || !ns_window) return 0;
    if (vd_window == ns_window) return 1;
    vd_metal_host_detach();

    view = [ns_window contentView];
    if (!view) return 0;
    if (![view wantsLayer]) [view setWantsLayer:YES];

    view_layer = [view layer];
    if (!view_layer) return 0;

    vd_layer = [CAMetalLayer layer];
    if (!vd_layer) return 0;
    [vd_layer retain];
    vd_layer.device = vd_device;
    vd_layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    vd_layer.framebufferOnly = YES;
    vd_layer.opaque = YES;
    vd_layer.maximumDrawableCount = 3;
    vd_layer.backgroundColor = CGColorGetConstantColor(kCGColorBlack);

    scale = [ns_window backingScaleFactor];
    vd_layer.contentsScale = scale;
    vd_layer.frame = view.bounds;
    vd_layer.zPosition = 1000.0;

    [view_layer addSublayer:vd_layer];

    vd_window = [ns_window retain];
    vd_view = [view retain];

    vd_layer.drawableSize = CGSizeMake(NSWidth(view.bounds) * scale,
                                       NSHeight(view.bounds) * scale);
    if (vd_background_image)
        vd_upload_background(vd_background_image);

    vd_log("attached to desktop window %gx%g points, scale %g, drawable %gx%g",
           NSWidth(view.bounds), NSHeight(view.bounds), scale,
           vd_layer.drawableSize.width, vd_layer.drawableSize.height);
    return 1;
}

void vd_metal_host_detach(void)
{
    if (vd_layer)
    {
        [vd_layer removeFromSuperlayer];
        [vd_layer release];
        vd_layer = nil;
    }
    [vd_view release];
    vd_view = nil;
    [vd_window release];
    vd_window = nil;
}

void vd_metal_host_set_background(void *window, CGImageRef image)
{
    if (!window || (void *)vd_window != window) return;
    if (image == vd_background_image) return;

    if (image) CGImageRetain(image);
    if (vd_background_image) CGImageRelease(vd_background_image);
    vd_background_image = image;

    if (vd_device && image)
        vd_upload_background(image);
}

void vd_metal_host_set_desktop_size(CGSize size)
{
    vd_desktop_size = size;
}

static void vd_update_layer_geometry(void)
{
    CGRect bounds;
    double scale;
    CGSize drawable;

    if (!vd_window || !vd_view || !vd_layer) return;

    bounds = [vd_view bounds];
    scale = [vd_window backingScaleFactor];
    if (scale < 0.5) scale = 1.0;

    drawable = CGSizeMake(NSWidth(bounds) * scale, NSHeight(bounds) * scale);
    if (drawable.width < 1.0 || drawable.height < 1.0) return;
    if (fabs(vd_layer.drawableSize.width - drawable.width) > 0.5 ||
        fabs(vd_layer.drawableSize.height - drawable.height) > 0.5)
    {
        vd_layer.drawableSize = drawable;
    }
    vd_layer.contentsScale = scale;
    vd_layer.frame = bounds;

    if (vd_debug_enabled())
        vd_log("content %gx%g points scale %g drawable %gx%g",
               NSWidth(bounds), NSHeight(bounds), scale,
               vd_layer.drawableSize.width, vd_layer.drawableSize.height);
}

static void vd_draw_quad(id<MTLRenderCommandEncoder> encoder, id<MTLTexture> texture,
                         CGRect dst, CGSize target, int opaque)
{
    MTLScissorRect scissor;
    float vertices[6][4];
    float target_size[2];
    int x0, y0, x1, y1;

    if (!texture) return;
    if (dst.size.width < 0.01 || dst.size.height < 0.01) return;

    x0 = (int)floor(dst.origin.x);
    y0 = (int)floor(dst.origin.y);
    x1 = (int)ceil(dst.origin.x + dst.size.width);
    y1 = (int)ceil(dst.origin.y + dst.size.height);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int)target.width) x1 = (int)target.width;
    if (y1 > (int)target.height) y1 = (int)target.height;
    if (x1 <= x0 || y1 <= y0) return;

    scissor.x = x0;
    scissor.y = y0;
    scissor.width = x1 - x0;
    scissor.height = y1 - y0;
    [encoder setScissorRect:scissor];

    vertices[0][0] = dst.origin.x; vertices[0][1] = dst.origin.y;
    vertices[0][2] = 0.0f;         vertices[0][3] = 0.0f;
    vertices[1][0] = dst.origin.x + dst.size.width; vertices[1][1] = dst.origin.y;
    vertices[1][2] = 1.0f;         vertices[1][3] = 0.0f;
    vertices[2][0] = dst.origin.x; vertices[2][1] = dst.origin.y + dst.size.height;
    vertices[2][2] = 0.0f;         vertices[2][3] = 1.0f;
    vertices[3][0] = dst.origin.x + dst.size.width; vertices[3][1] = dst.origin.y;
    vertices[3][2] = 1.0f;         vertices[3][3] = 0.0f;
    vertices[4][0] = dst.origin.x + dst.size.width; vertices[4][1] = dst.origin.y + dst.size.height;
    vertices[4][2] = 1.0f;         vertices[4][3] = 1.0f;
    vertices[5][0] = dst.origin.x; vertices[5][1] = dst.origin.y + dst.size.height;
    vertices[5][2] = 0.0f;         vertices[5][3] = 1.0f;

    target_size[0] = (float)target.width;
    target_size[1] = (float)target.height;

    [encoder setRenderPipelineState:opaque ? vd_pipeline_opaque : vd_pipeline];
    [encoder setVertexBytes:vertices length:sizeof(vertices) atIndex:0];
    [encoder setVertexBytes:target_size length:sizeof(target_size) atIndex:1];
    [encoder setFragmentTexture:texture atIndex:0];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
}

void vd_metal_host_render(const struct vd_metal_layer *layers, unsigned int count)
{
    id<CAMetalDrawable> drawable;
    id<MTLCommandBuffer> command_buffer;
    MTLRenderPassDescriptor *pass;
    id<MTLRenderCommandEncoder> encoder;
    CGSize target;
    double desktop_scale = 1.0, offset_x = 0.0, offset_y = 0.0;
    unsigned int i;

    if (!vd_layer || !vd_window || !vd_view) return;
    if (![vd_window isVisible] || [vd_window isMiniaturized]) return;

    vd_update_layer_geometry();
    target = vd_layer.drawableSize;
    if (target.width < 1.0 || target.height < 1.0) return;

    if (vd_desktop_size.width > 0.5 && vd_desktop_size.height > 0.5)
    {
        double sx = target.width / vd_desktop_size.width;
        double sy = target.height / vd_desktop_size.height;

        desktop_scale = sx < sy ? sx : sy;
        offset_x = (target.width - vd_desktop_size.width * desktop_scale) / 2.0;
        offset_y = (target.height - vd_desktop_size.height * desktop_scale) / 2.0;
    }

    drawable = [vd_layer nextDrawable];
    if (!drawable)
    {
        if (vd_debug_enabled()) vd_log("no drawable");
        return;
    }

    pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = drawable.texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);

    command_buffer = [vd_queue commandBuffer];
    encoder = [command_buffer renderCommandEncoderWithDescriptor:pass];
    [encoder setRenderPipelineState:vd_pipeline];

    if (vd_background_texture && vd_desktop_size.width > 0.5)
    {
        CGRect dst = CGRectMake(offset_x, offset_y,
                                vd_desktop_size.width * desktop_scale,
                                vd_desktop_size.height * desktop_scale);
        vd_draw_quad(encoder, vd_background_texture, dst, target, 1);
    }

    for (i = 0; i < count; i++)
    {
        id<MTLTexture> texture;
        CGRect dst;
        BOOL has_client;
        int sx, sy;
        unsigned int sw, sh;

        if (!layers[i].visible) continue;
        if (layers[i].rect.size.width < 0.5 || layers[i].rect.size.height < 0.5) continue;

        sx = layers[i].surface.dest_x;
        sy = layers[i].surface.dest_y;
        sw = layers[i].surface.dest_width;
        sh = layers[i].surface.dest_height;
        if (!sw && layers[i].surface.width && layers[i].surface.height &&
            (layers[i].surface.width < (unsigned int)(layers[i].rect.size.width + 0.5) ||
             layers[i].surface.height < (unsigned int)(layers[i].rect.size.height + 0.5)))
        {
            /* Older registrations carried no destination rectangle.  A
             * smaller client-area drawable is centred inside the window
             * frame, which gives the right 4px border for a standard DWM
             * frame. */
            sx = ((int)layers[i].rect.size.width - (int)layers[i].surface.width) / 2;
            sy = (int)layers[i].rect.size.height - (int)layers[i].surface.height - 4;
            if (sy < 0) sy = 0;
            sw = layers[i].surface.width;
            sh = layers[i].surface.height;
        }

        has_client = layers[i].surface.surface_id && sw &&
                     (sx || sy ||
                      sw < (unsigned int)(layers[i].rect.size.width + 0.5) ||
                      sh < (unsigned int)(layers[i].rect.size.height + 0.5));
        if (vd_debug_enabled() && (vd_frame_number % 60) == 0)
            vd_log("layer %u base %u/%d client %u/%d dest %d,%d %ux%u rect %g,%g %gx%g",
                   layers[i].context_id, layers[i].base_surface.surface_id, layers[i].base_valid,
                   layers[i].surface.surface_id, has_client, sx, sy, sw, sh,
                   layers[i].rect.origin.x, layers[i].rect.origin.y,
                   layers[i].rect.size.width, layers[i].rect.size.height);

        if (layers[i].base_valid && layers[i].base_surface.surface_id &&
            (!has_client || layers[i].base_surface.surface_id != layers[i].surface.surface_id))
        {
            texture = vd_texture_for_surface(&layers[i].base_surface);
            if (texture)
            {
                dst.origin.x = offset_x + layers[i].rect.origin.x * desktop_scale;
                dst.origin.y = offset_y + layers[i].rect.origin.y * desktop_scale;
                dst.size.width = layers[i].rect.size.width * desktop_scale;
                dst.size.height = layers[i].rect.size.height * desktop_scale;
                vd_draw_quad(encoder, texture, dst, target,
                             layers[i].base_surface.opaque);
            }
        }

        if (!layers[i].surface.surface_id) continue;
        texture = vd_texture_for_surface(&layers[i].surface);
        if (!texture) continue;

        if (has_client)
        {
            dst.origin.x = offset_x + (layers[i].rect.origin.x + sx) * desktop_scale;
            dst.origin.y = offset_y + (layers[i].rect.origin.y + sy) * desktop_scale;
            dst.size.width = sw * desktop_scale;
            dst.size.height = sh * desktop_scale;
        }
        else
        {
            dst.origin.x = offset_x + layers[i].rect.origin.x * desktop_scale;
            dst.origin.y = offset_y + layers[i].rect.origin.y * desktop_scale;
            dst.size.width = layers[i].rect.size.width * desktop_scale;
            dst.size.height = layers[i].rect.size.height * desktop_scale;
        }
        vd_draw_quad(encoder, texture, dst, target, layers[i].surface.opaque);
    }

    [encoder endEncoding];
    [command_buffer presentDrawable:drawable];
    [command_buffer commit];

    if (vd_debug_enabled() && (vd_frame_number % 60) == 0)
        vd_log("frame %u: %u layer(s), drawable %gx%g desktop scale %.3f offset %g,%g",
               vd_frame_number, count, target.width, target.height,
               desktop_scale, offset_x, offset_y);
}

void vd_metal_host_content_resized(void *window)
{
    if (!window || (void *)vd_window != window) return;
    vd_update_layer_geometry();
}
