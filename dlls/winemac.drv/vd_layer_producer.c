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

/*
 * Producer side of the cross-process virtual desktop compositor (module M2).
 *
 * A layer context is a CAContext holding one root CALayer.  Its context id is
 * stable for the lifetime of the context and can be handed to the desktop
 * process, which attaches it with a CALayerHost.  Window contents are copied
 * into the layer as CGImages (CPU path).
 *
 * This file is deliberately plain C (and not Objective-C) so that it can be
 * added to SOURCES as a .c file without any special build flags.  The few
 * Objective-C messages which are needed are sent through the runtime API.
 *
 * Integration note for M0: add
 *
 *     vd_layer_producer.c \
 *
 * to SOURCES in dlls/winemac.drv/Makefile.in and include
 * "vd_layer_producer.h" where the driver creates window surfaces.
 *
 * Self-test build (does not need a Wine prefix, see main() at the bottom):
 *
 *     clang -O2 -DVD_LAYER_PRODUCER_SELFTEST \
 *         -o /tmp/vd_layer_producer_selftest vd_layer_producer.c \
 *         -framework CoreFoundation -framework CoreGraphics \
 *         -framework Foundation -framework QuartzCore
 *
 *     /tmp/vd_layer_producer_selftest --color red --seconds 60
 */

#if 0
#pragma makedep unix
#endif

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "vd_layer_producer.h"

#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <objc/message.h>
#include <objc/runtime.h>

#define VD_MAX_CONTEXTS 64

struct vd_layer_context
{
    uint32_t    id;
    id          context;    /* CAContext* */
    id          layer;      /* root CALayer* */
    CGImageRef  image;      /* currently installed contents */
};

static struct vd_layer_context vd_contexts[VD_MAX_CONTEXTS];
static pthread_mutex_t vd_contexts_mutex = PTHREAD_MUTEX_INITIALIZER;


/* ------------------------------------------------------------------------- */
/* Minimal Objective-C runtime helpers                                       */
/* ------------------------------------------------------------------------- */

static id vd_object_class(const char *name)
{
    return (id)objc_getClass(name);
}

static BOOL vd_responds_to_selector(id object, const char *selector)
{
    if (!object) return NO;
    return ((BOOL (*)(id, SEL, SEL))objc_msgSend)(object,
            sel_registerName("respondsToSelector:"), sel_registerName(selector));
}

static id vd_send_id(id object, const char *selector)
{
    return ((id (*)(id, SEL))objc_msgSend)(object, sel_registerName(selector));
}

static uint32_t vd_send_uint32(id object, const char *selector)
{
    return ((uint32_t (*)(id, SEL))objc_msgSend)(object, sel_registerName(selector));
}

static void vd_send_void(id object, const char *selector)
{
    ((void (*)(id, SEL))objc_msgSend)(object, sel_registerName(selector));
}

static void vd_send_void_id(id object, const char *selector, id argument)
{
    ((void (*)(id, SEL, id))objc_msgSend)(object, sel_registerName(selector), argument);
}

static void vd_send_void_bool(id object, const char *selector, BOOL argument)
{
    ((void (*)(id, SEL, BOOL))objc_msgSend)(object, sel_registerName(selector), argument);
}

static void vd_send_void_point(id object, const char *selector, CGPoint argument)
{
    ((void (*)(id, SEL, CGPoint))objc_msgSend)(object, sel_registerName(selector), argument);
}

static void vd_send_void_rect(id object, const char *selector, CGRect argument)
{
    ((void (*)(id, SEL, CGRect))objc_msgSend)(object, sel_registerName(selector), argument);
}

static id vd_object_retain(id object)
{
    return vd_send_id(object, "retain");
}

static void vd_object_release(id object)
{
    if (object) vd_send_void(object, "release");
}

static id vd_autorelease_pool_push(void)
{
    id pool_class = vd_object_class("NSAutoreleasePool");
    if (!pool_class) return NULL;
    return vd_send_id(pool_class, "new");
}

static void vd_autorelease_pool_pop(id pool)
{
    if (pool) vd_send_void(pool, "drain");
}

/* The window server connection used by CAContext.  Resolved dynamically so
 * that neither the Wine dll nor the self-test binary needs to link against
 * the private SkyLight framework. */
typedef uint32_t (*vd_cgs_main_connection_id_fn)(void);

static uint32_t vd_main_connection_id(void)
{
    static uint32_t connection;

    if (!connection)
    {
        void *handle = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight",
                              RTLD_LAZY);
        vd_cgs_main_connection_id_fn get_main_connection_id =
                handle ? (vd_cgs_main_connection_id_fn)dlsym(handle, "CGSMainConnectionID") : NULL;

        if (get_main_connection_id)
            connection = get_main_connection_id();
    }
    return connection;
}

/* All mutation of the layer tree goes through a disabled-action transaction
 * which is flushed immediately; otherwise changes would only reach the window
 * server on a later run loop iteration (or not at all in a process without a
 * run loop). */
static void vd_transaction_begin(void)
{
    id transaction_class = vd_object_class("CATransaction");

    if (!transaction_class) return;
    vd_send_void(transaction_class, "begin");
    vd_send_void_bool(transaction_class, "setDisableActions:", YES);
}

static void vd_transaction_commit(void)
{
    id transaction_class = vd_object_class("CATransaction");

    if (!transaction_class) return;
    vd_send_void(transaction_class, "commit");
    vd_send_void(transaction_class, "flush");
}

/* Callers must hold vd_contexts_mutex. */
static struct vd_layer_context *vd_find_context(uint32_t cid)
{
    unsigned int i;

    if (!cid) return NULL;

    for (i = 0; i < VD_MAX_CONTEXTS; i++)
    {
        if (vd_contexts[i].id == cid)
            return &vd_contexts[i];
    }
    return NULL;
}

/* ------------------------------------------------------------------------- */
/* Public API                                                                */
/* ------------------------------------------------------------------------- */

uint32_t macdrv_create_layer_context(void)
{
    id pool = vd_autorelease_pool_push();
    id context_class = vd_object_class("CAContext");
    id layer_class = vd_object_class("CALayer");
    id dictionary_class = vd_object_class("NSDictionary");
    uint32_t connection = vd_main_connection_id();
    uint32_t cid = 0;
    id options = NULL;
    id context = NULL;
    id layer = NULL;
    struct vd_layer_context *entry = NULL;
    unsigned int i;

    if (!connection || !context_class || !layer_class || !dictionary_class)
        goto done;
    if (!vd_responds_to_selector(context_class, "contextWithCGSConnection:options:"))
        goto done;

    options = vd_send_id(dictionary_class, "dictionary");
    context = ((id (*)(id, SEL, uint32_t, id))objc_msgSend)(context_class,
            sel_registerName("contextWithCGSConnection:options:"), connection, options);
    if (!context)
        goto done;

    cid = vd_send_uint32(context, "contextId");
    if (!cid)
        goto done;

    layer = vd_send_id(layer_class, "layer");
    if (!layer)
    {
        cid = 0;
        goto done;
    }

    vd_send_void_point(layer, "setAnchorPoint:", CGPointMake(0.0, 0.0));
    vd_send_void_point(layer, "setPosition:", CGPointMake(0.0, 0.0));
    vd_send_void_rect(layer, "setBounds:", CGRectZero);

    pthread_mutex_lock(&vd_contexts_mutex);
    for (i = 0; i < VD_MAX_CONTEXTS; i++)
    {
        if (!vd_contexts[i].id)
        {
            entry = &vd_contexts[i];
            entry->id = cid;
            entry->context = vd_object_retain(context);
            entry->layer = vd_object_retain(layer);
            entry->image = NULL;
            break;
        }
    }
    pthread_mutex_unlock(&vd_contexts_mutex);

    if (!entry)
    {
        cid = 0;
        goto done;
    }

    vd_transaction_begin();
    vd_send_void_id(context, "setLayer:", layer);
    vd_transaction_commit();

done:
    vd_autorelease_pool_pop(pool);
    return cid;
}

void macdrv_update_layer_contents(uint32_t cid, CGImageRef image, CGRect bounds)
{
    id pool;
    id context;
    id layer;
    CGImageRef old_image = NULL;
    struct vd_layer_context *entry;

    if (!cid) return;

    pool = vd_autorelease_pool_push();

    pthread_mutex_lock(&vd_contexts_mutex);
    entry = vd_find_context(cid);
    if (entry)
    {
        /* Keep the context and layer alive across the transaction even if
         * another thread destroys the context right after we drop the lock. */
        context = vd_object_retain(entry->context);
        layer = vd_object_retain(entry->layer);
        old_image = entry->image;
        if (image) CGImageRetain(image);
        entry->image = image;
    }
    pthread_mutex_unlock(&vd_contexts_mutex);

    if (!entry)
    {
        vd_autorelease_pool_pop(pool);
        return;
    }

    vd_transaction_begin();
    vd_send_void_rect(layer, "setBounds:", bounds);
    vd_send_void_id(layer, "setContents:", (id)image);
    vd_transaction_commit();

    if (old_image) CGImageRelease(old_image);
    vd_object_release(layer);
    vd_object_release(context);
    vd_autorelease_pool_pop(pool);
}

void macdrv_destroy_layer_context(uint32_t cid)
{
    id pool;
    struct vd_layer_context entry;
    struct vd_layer_context *found;

    if (!cid) return;

    pool = vd_autorelease_pool_push();

    pthread_mutex_lock(&vd_contexts_mutex);
    found = vd_find_context(cid);
    if (found)
    {
        entry = *found;
        memset(found, 0, sizeof(*found));
    }
    else
        memset(&entry, 0, sizeof(entry));
    pthread_mutex_unlock(&vd_contexts_mutex);

    if (!entry.id)
    {
        vd_autorelease_pool_pop(pool);
        return;
    }

    /* Invalidate first: this removes the content from every CALayerHost in
     * every process.  Fall back to detaching the layer on older systems. */
    if (vd_responds_to_selector(entry.context, "invalidate"))
        vd_send_void(entry.context, "invalidate");
    else
        vd_send_void_id(entry.context, "setLayer:", NULL);

    if (entry.image) CGImageRelease(entry.image);
    vd_object_release(entry.layer);
    vd_object_release(entry.context);
    vd_autorelease_pool_pop(pool);
}


/* ------------------------------------------------------------------------- */
/* Self-test                                                                 */
/* ------------------------------------------------------------------------- */

#ifdef VD_LAYER_PRODUCER_SELFTEST

#include <signal.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

struct vd_test_color
{
    const char *name;
    CGFloat     red;
    CGFloat     green;
    CGFloat     blue;
};

static const struct vd_test_color vd_test_colors[] =
{
    { "red",     1.0, 0.0, 0.0 },
    { "green",   0.0, 1.0, 0.0 },
    { "blue",    0.0, 0.0, 1.0 },
    { "white",   1.0, 1.0, 1.0 },
    { "yellow",  1.0, 1.0, 0.0 },
    { "magenta", 1.0, 0.0, 1.0 },
    { "cyan",    0.0, 1.0, 1.0 },
};

#define VD_TEST_COLOR_COUNT (sizeof(vd_test_colors) / sizeof(vd_test_colors[0]))

static volatile sig_atomic_t vd_test_stop;

static void vd_test_signal_handler(int signal_number)
{
    (void)signal_number;
    vd_test_stop = 1;
}

static CGImageRef vd_test_create_image(size_t width, size_t height, const struct vd_test_color *color)
{
    CGColorSpaceRef color_space;
    CGContextRef context;
    CGImageRef image = NULL;

    color_space = CGColorSpaceCreateDeviceRGB();
    if (!color_space) return NULL;

    context = CGBitmapContextCreate(NULL, width, height, 8, 0, color_space,
            kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
    if (context)
    {
        CGContextSetRGBFillColor(context, color->red, color->green, color->blue, 1.0);
        CGContextFillRect(context, CGRectMake(0.0, 0.0, width, height));

        /* A thin white border makes the layer bounds recognizable in a
         * CALayerHost window, while the center stays a solid test color. */
        CGContextSetRGBStrokeColor(context, 1.0, 1.0, 1.0, 1.0);
        CGContextSetLineWidth(context, 4.0);
        CGContextStrokeRect(context, CGRectMake(2.0, 2.0, width - 4.0, height - 4.0));

        image = CGBitmapContextCreateImage(context);
        CGContextRelease(context);
    }
    CGColorSpaceRelease(color_space);
    return image;
}

static void vd_test_print_usage(const char *program)
{
    fprintf(stderr,
            "usage: %s [--seconds N] [--interval N] [--size WxH] [--color NAME]\n"
            "\n"
            "Creates a layer context, prints VD_CONTEXT_ID=<id> and cycles through\n"
            "solid colors (or holds a single color with --color) until --seconds\n"
            "have elapsed.  Host the id from another process with a CALayerHost.\n"
            "colors: red green blue white yellow magenta cyan\n",
            program);
}

int main(int argc, char **argv)
{
    double seconds = 30.0;
    double interval = 2.0;
    int width = 400;
    int height = 300;
    int fixed_color = -1;
    uint32_t cid;
    unsigned int color_index = 0;
    struct timespec start;
    int i;

    for (i = 1; i < argc; i++)
    {
        if (!strcmp(argv[i], "--seconds") && i + 1 < argc)
        {
            seconds = atof(argv[++i]);
        }
        else if (!strcmp(argv[i], "--interval") && i + 1 < argc)
        {
            interval = atof(argv[++i]);
        }
        else if (!strcmp(argv[i], "--size") && i + 1 < argc)
        {
            if (sscanf(argv[++i], "%dx%d", &width, &height) != 2 ||
                width < 1 || height < 1 || width > 8192 || height > 8192)
            {
                fprintf(stderr, "invalid size: %s\n", argv[i]);
                return 1;
            }
        }
        else if (!strcmp(argv[i], "--color") && i + 1 < argc)
        {
            const char *color_name = argv[++i];
            unsigned int c;

            fixed_color = -1;
            for (c = 0; c < VD_TEST_COLOR_COUNT; c++)
            {
                if (!strcmp(color_name, vd_test_colors[c].name))
                {
                    fixed_color = c;
                    break;
                }
            }
            if (fixed_color < 0)
            {
                fprintf(stderr, "unknown color: %s\n", color_name);
                return 1;
            }
        }
        else
        {
            vd_test_print_usage(argv[0]);
            return 1;
        }
    }

    if (seconds <= 0.0) seconds = 30.0;
    if (interval <= 0.0) interval = 1.0;

    signal(SIGINT, vd_test_signal_handler);
    signal(SIGTERM, vd_test_signal_handler);

    cid = macdrv_create_layer_context();
    if (!cid)
    {
        fprintf(stderr, "VD_CONTEXT_ID=0 (failed to create CAContext; no window server connection?)\n");
        return 1;
    }

    printf("VD_CONTEXT_ID=%u\n", cid);
    printf("VD_SIZE=%dx%d\n", width, height);
    fflush(stdout);

    clock_gettime(CLOCK_MONOTONIC, &start);

    for (;;)
    {
        const struct vd_test_color *color;
        CGImageRef image;
        struct timespec now;
        double elapsed;
        double remaining;

        if (vd_test_stop) break;

        color_index = fixed_color >= 0 ? (unsigned int)fixed_color
                                       : color_index % VD_TEST_COLOR_COUNT;
        color = &vd_test_colors[color_index];

        image = vd_test_create_image((size_t)width, (size_t)height, color);
        if (!image)
        {
            fprintf(stderr, "failed to create test image\n");
            break;
        }

        macdrv_update_layer_contents(cid, image, CGRectMake(0.0, 0.0, width, height));
        CGImageRelease(image);

        printf("VD_COLOR=%s\n", color->name);
        printf("VD_RGB=%d,%d,%d\n", (int)(color->red * 255.0 + 0.5),
               (int)(color->green * 255.0 + 0.5), (int)(color->blue * 255.0 + 0.5));
        fflush(stdout);

        color_index++;

        remaining = interval;
        while (remaining > 0.0 && !vd_test_stop)
        {
            struct timespec sleep_time;
            double step = remaining < 0.1 ? remaining : 0.1;

            sleep_time.tv_sec = 0;
            sleep_time.tv_nsec = (long)(step * 1000000000.0);
            nanosleep(&sleep_time, NULL);
            remaining -= step;

            clock_gettime(CLOCK_MONOTONIC, &now);
            elapsed = (now.tv_sec - start.tv_sec) + (now.tv_nsec - start.tv_nsec) / 1e9;
            if (elapsed >= seconds) break;
        }

        clock_gettime(CLOCK_MONOTONIC, &now);
        elapsed = (now.tv_sec - start.tv_sec) + (now.tv_nsec - start.tv_nsec) / 1e9;
        if (elapsed >= seconds) break;
    }

    macdrv_destroy_layer_context(cid);
    printf("VD_DONE=1\n");
    fflush(stdout);
    return 0;
}

#endif /* VD_LAYER_PRODUCER_SELFTEST */
