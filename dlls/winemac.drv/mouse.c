/*
 * MACDRV mouse driver
 *
 * Copyright 1998 Ulrich Weigand
 * Copyright 2007 Henri Verbeet
 * Copyright 2011, 2012, 2013 Ken Thomases for CodeWeavers Inc.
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

#if 0
#pragma makedep unix
#endif

#include "config.h"

#define OEMRESOURCE
#include "macdrv.h"
#include "winternl.h"
#include "wine/server.h"

WINE_DEFAULT_DEBUG_CHANNEL(cursor);


static pthread_mutex_t cursor_cache_mutex = PTHREAD_MUTEX_INITIALIZER;
static CFMutableDictionaryRef cursor_cache;

struct vd_custom_cursor_cache
{
    struct list entry;
    HCURSOR cursor;
    UINT width;
    UINT height;
    INT hot_x;
    INT hot_y;
    UINT generation;    /* generation last written for this bitmap */
    BYTE *pixels;       /* width * height premultiplied BGRA */
};

static struct list vd_custom_cursor_cache = LIST_INIT(vd_custom_cursor_cache);

static void free_vd_custom_cursor(struct vd_custom_cursor_cache *entry);
static unsigned int current_capture_state(void);
static BOOL virtual_desktop_cursor_shown(void);


struct system_cursors
{
    WORD id;
    CFStringRef name;
};

static const struct system_cursors user32_cursors[] =
{
    { OCR_NORMAL,      CFSTR("arrowCursor") },
    { OCR_IBEAM,       CFSTR("IBeamCursor") },
    { OCR_CROSS,       CFSTR("crosshairCursor") },
    { OCR_SIZEWE,      CFSTR("resizeLeftRightCursor") },
    { OCR_SIZENS,      CFSTR("resizeUpDownCursor") },
    { OCR_NO,          CFSTR("operationNotAllowedCursor") },
    { OCR_HAND,        CFSTR("pointingHandCursor") },
    { 0 }
};

static const struct system_cursors comctl32_cursors[] =
{
    { 102, CFSTR("closedHandCursor") },
    { 104, CFSTR("dragCopyCursor") },
    { 105, CFSTR("arrowCursor") },
    { 106, CFSTR("resizeLeftRightCursor") },
    { 107, CFSTR("resizeLeftRightCursor") },
    { 108, CFSTR("pointingHandCursor") },
    { 135, CFSTR("resizeUpDownCursor") },
    { 0 }
};

static const struct system_cursors ole32_cursors[] =
{
    { 1, CFSTR("operationNotAllowedCursor") },
    { 2, CFSTR("closedHandCursor") },
    { 3, CFSTR("dragCopyCursor") },
    { 4, CFSTR("dragLinkCursor") },
    { 0 }
};

static const struct system_cursors riched20_cursors[] =
{
    { 105, CFSTR("pointingHandCursor") },
    { 109, CFSTR("dragCopyCursor") },
    { 110, CFSTR("closedHandCursor") },
    { 111, CFSTR("operationNotAllowedCursor") },
    { 0 }
};

static const struct
{
    const struct system_cursors *cursors;
    WCHAR name[16];
} module_cursors[] =
{
    { user32_cursors, {'u','s','e','r','3','2','.','d','l','l',0} },
    { comctl32_cursors, {'c','o','m','c','t','l','3','2','.','d','l','l',0} },
    { ole32_cursors, {'o','l','e','3','2','.','d','l','l',0} },
    { riched20_cursors, {'r','i','c','h','e','d','2','0','.','d','l','l',0} }
};

/* The names of NSCursor class methods which return cursor objects. */
static const CFStringRef cocoa_cursor_names[] =
{
    CFSTR("arrowCursor"),
    CFSTR("closedHandCursor"),
    CFSTR("contextualMenuCursor"),
    CFSTR("crosshairCursor"),
    CFSTR("disappearingItemCursor"),
    CFSTR("dragCopyCursor"),
    CFSTR("dragLinkCursor"),
    CFSTR("IBeamCursor"),
    CFSTR("IBeamCursorForVerticalLayout"),
    CFSTR("openHandCursor"),
    CFSTR("operationNotAllowedCursor"),
    CFSTR("pointingHandCursor"),
    CFSTR("resizeDownCursor"),
    CFSTR("resizeLeftCursor"),
    CFSTR("resizeLeftRightCursor"),
    CFSTR("resizeRightCursor"),
    CFSTR("resizeUpCursor"),
    CFSTR("resizeUpDownCursor"),
};


/***********************************************************************
 *              get_virtual_desktop_target
 *
 * The virtual desktop is a single Cocoa window owned by the desktop
 * process, so all mouse events are delivered to the desktop window even
 * when they land on a child window of another process.  Resolve the
 * top-level window which should receive the input:
 *
 *  - the Wine-level capture window wins (e.g. while an application drags
 *    a window or a scrollbar after SetCapture),
 *  - otherwise the top-level window under the pointer is hit-tested in
 *    the desktop process; the server queues the message to the thread
 *    that owns that window (the per-window hit test for child controls
 *    then happens in the receiving process as usual),
 *  - an empty area of the desktop targets the desktop window itself.
 *
 * Relative moves don't carry an absolute position; they keep targeting
 * the window resolved by the previous event.
 */
static HWND last_virtual_desktop_target;

/* host-side window move started with Alt(Option)+drag */
static HWND move_target;
static POINT move_start;
static RECT move_rect;

static HWND get_virtual_desktop_target(HWND hwnd, UINT flags, int x, int y)
{
    HWND desktop = NtUserGetDesktopWindow();
    GUITHREADINFO info;
    HWND target;

    if (hwnd != desktop || !macdrv_is_virtual_desktop()) return 0;

    info.cbSize = sizeof(info);
    if (NtUserGetGUIThreadInfo(0, &info) && info.hwndCapture)
    {
        /* Capture is desktop-wide in the server, but it is stored in the
         * thread input of the process which called SetCapture.  Query the
         * foreground input so a child process's capture is honoured. */
        if (macdrv_is_virtual_desktop_child(NtUserGetAncestor(info.hwndCapture, GA_ROOT)))
            return NtUserGetAncestor(info.hwndCapture, GA_ROOT);
    }

    if ((flags & MOUSEEVENTF_MOVE) && (flags & MOUSEEVENTF_ABSOLUTE))
    {
        HWND hit = NtUserWindowFromPoint(x, y);
        TRACE("virtual desktop target: at %d,%d hit %p capture %p\n", x, y, hit, info.hwndCapture);
        if ((target = hit))
        {
            target = NtUserGetAncestor(target, GA_ROOT);
            if (macdrv_is_virtual_desktop_child(target)) last_virtual_desktop_target = target;
            else last_virtual_desktop_target = desktop;
            TRACE("virtual desktop target: top %p -> %p\n", target, last_virtual_desktop_target);
            return last_virtual_desktop_target;
        }
        last_virtual_desktop_target = desktop;
        return desktop;
    }

    return last_virtual_desktop_target ? last_virtual_desktop_target : desktop;
}


/***********************************************************************
 *              send_mouse_input
 *
 * Update the various window states on a mouse event.
 */
static void send_mouse_input(HWND hwnd, macdrv_window cocoa_window, UINT flags, int x, int y,
                             DWORD mouse_data, BOOL drag, unsigned long time)
{
    INPUT input;
    HWND top_level_hwnd, target;

    top_level_hwnd = NtUserGetAncestor(hwnd, GA_ROOT);
    if ((target = get_virtual_desktop_target(hwnd, flags, x, y)))
        top_level_hwnd = target;

    if ((flags & MOUSEEVENTF_MOVE) && (flags & MOUSEEVENTF_ABSOLUTE) && !drag &&
        cocoa_window != macdrv_thread_data()->capture_window)
    {
        /* update the wine server Z-order */
        SERVER_START_REQ(update_window_zorder)
        {
            req->window      = wine_server_user_handle(top_level_hwnd);
            req->rect.left   = x;
            req->rect.top    = y;
            req->rect.right  = x + 1;
            req->rect.bottom = y + 1;
            wine_server_call(req);
        }
        SERVER_END_REQ;
    }

    input.type              = INPUT_MOUSE;
    input.mi.dx             = x;
    input.mi.dy             = y;
    input.mi.mouseData      = mouse_data;
    input.mi.dwFlags        = flags;
    input.mi.time           = time;
    input.mi.dwExtraInfo    = 0;

    NtUserSendHardwareInput(top_level_hwnd, 0, &input, 0);
}


/***********************************************************************
 *              copy_system_cursor_name
 */
CFStringRef copy_system_cursor_name(ICONINFOEXW *info)
{
    const struct system_cursors *cursors;
    unsigned int i;
    CFStringRef cursor_name = NULL;
    const WCHAR *module;
    HKEY key;
    WCHAR *p, name[MAX_PATH * 2];

    TRACE("info->szModName %s info->szResName %s info->wResID %hu\n", debugstr_w(info->szModName),
          debugstr_w(info->szResName), info->wResID);

    if (!info->szModName[0]) return NULL;

    p = wcsrchr(info->szModName, '\\');
    wcscpy(name, p ? p + 1 : info->szModName);
    p = name + wcslen(name);
    *p++ = ',';
    if (info->szResName[0]) wcscpy(p, info->szResName);
    else
    {
        char buf[16];
        snprintf(buf, sizeof(buf), "%hu", info->wResID);
        asciiz_to_unicode(p, buf);
    }

    /* @@ Wine registry key: HKCU\Software\Wine\Mac Driver\Cursors */
    if (!(key = open_hkcu_key("Software\\Wine\\Mac Driver\\Cursors")))
    {
        char buffer[2048];
        KEY_VALUE_PARTIAL_INFORMATION *info = (void *)buffer;
        DWORD ret;

        ret = query_reg_value(key, name, info, sizeof(buffer));
        NtClose(key);
        if (ret)
        {
            const WCHAR *value = (const WCHAR *)info->Data;
            if (!value[0])
            {
                TRACE("registry forces standard cursor for %s\n", debugstr_w(name));
                return NULL; /* force standard cursor */
            }

            cursor_name = CFStringCreateWithCharacters(NULL, value, wcslen(value));
            if (!cursor_name)
            {
                WARN("CFStringCreateWithCharacters failed for %s\n", debugstr_w(value));
                return NULL;
            }

            /* Make sure it's one of the appropriate NSCursor class methods. */
            for (i = 0; i < ARRAY_SIZE(cocoa_cursor_names); i++)
                if (CFEqual(cursor_name, cocoa_cursor_names[i]))
                    goto done;

            WARN("%s mapped to invalid Cocoa cursor name %s\n", debugstr_w(name), debugstr_w(value));
            CFRelease(cursor_name);
            return NULL;
        }
    }

    if (info->szResName[0]) goto done;  /* only integer resources are supported here */

    if ((module = wcsrchr(info->szModName, '\\'))) module++;
    else module = info->szModName;
    for (i = 0; i < ARRAY_SIZE( module_cursors ); i++)
        if (!wcsicmp(module, module_cursors[i].name)) break;
    if (i == ARRAY_SIZE(module_cursors)) goto done;

    cursors = module_cursors[i].cursors;
    for (i = 0; cursors[i].id; i++)
        if (cursors[i].id == info->wResID)
        {
            cursor_name = CFRetain(cursors[i].name);
            break;
        }

done:
    if (cursor_name)
        TRACE("%s -> %s\n", debugstr_w(name), debugstr_cf(cursor_name));
    else
        WARN("no system cursor found for %s\n", debugstr_w(name));
    return cursor_name;
}

/***********************************************************************
 *              create_monochrome_cursor
 */
CFArrayRef create_monochrome_cursor(HDC hdc, const ICONINFOEXW *icon, int width, int height)
{
    char buffer[FIELD_OFFSET(BITMAPINFO, bmiColors[256])];
    BITMAPINFO *info = (BITMAPINFO *)buffer;
    unsigned int width_bytes = (width + 31) / 32 * 4;
    unsigned long *and_bits = NULL, *xor_bits;
    unsigned long *data_bits;
    int count, i;
    CGColorSpaceRef colorspace;
    CFMutableDataRef data;
    CGDataProviderRef provider;
    CGImageRef cgimage, cgmask, cgmasked;
    CGPoint hot_spot;
    CFDictionaryRef hot_spot_dict;
    const CFStringRef keys[] = { CFSTR("image"), CFSTR("hotSpot") };
    CFTypeRef values[ARRAY_SIZE(keys)];
    CFDictionaryRef frame;
    CFArrayRef frames;

    TRACE("hdc %p icon->hbmMask %p icon->xHotspot %d icon->yHotspot %d width %d height %d\n",
          hdc, icon->hbmMask, icon->xHotspot, icon->yHotspot, width, height);

    info->bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info->bmiHeader.biWidth = width;
    info->bmiHeader.biHeight = -height * 2;
    info->bmiHeader.biPlanes = 1;
    info->bmiHeader.biBitCount = 1;
    info->bmiHeader.biCompression = BI_RGB;
    info->bmiHeader.biSizeImage = width_bytes * height * 2;
    info->bmiHeader.biXPelsPerMeter = 0;
    info->bmiHeader.biYPelsPerMeter = 0;
    info->bmiHeader.biClrUsed = 0;
    info->bmiHeader.biClrImportant = 0;

    and_bits = malloc(info->bmiHeader.biSizeImage);
    if (!and_bits)
    {
        WARN("failed to allocate and_bits\n");
        return NULL;
    }
    xor_bits = (unsigned long*)((char*)and_bits + info->bmiHeader.biSizeImage / 2);

    if (!NtGdiGetDIBitsInternal(hdc, icon->hbmMask, 0, height * 2, and_bits, info, DIB_RGB_COLORS, 0, 0))
    {
        WARN("GetDIBits failed\n");
        free(and_bits);
        return NULL;
    }

    /* On Windows, the pixels of a monochrome cursor can have four effects:
       draw black, draw white, leave unchanged (transparent), or invert.  The Mac
       only supports the first three.  It can't do pixels which invert the
       background.  Since the background is usually white, I am arbitrarily
       mapping "invert" to "draw black".  This entails bitwise math between the
       cursor's AND mask and XOR mask:

            AND | XOR | Windows cursor pixel
            --------------------------------
             0  |  0  | black
             0  |  1  | white
             1  |  0  | transparent
             1  |  1  | invert

            AND | XOR | Mac image
            ---------------------
             0  |  0  | black (0)
             0  |  1  | white (1)
             1  |  0  | don't care
             1  |  1  | black (0)

            AND | XOR | Mac mask
            ---------------------------
             0  |  0  | paint (0)
             0  |  1  | paint (0)
             1  |  0  | don't paint (1)
             1  |  1  | paint (0)

       So, Mac image = AND ^ XOR and Mac mask = AND & ~XOR.
      */
    /* Create data for Mac image. */
    data = CFDataCreateMutable(NULL, info->bmiHeader.biSizeImage / 2);
    if (!data)
    {
        WARN("failed to create data\n");
        free(and_bits);
        return NULL;
    }

    /* image data = AND mask */
    CFDataAppendBytes(data, (UInt8*)and_bits, info->bmiHeader.biSizeImage / 2);
    /* image data ^= XOR mask */
    data_bits = (unsigned long*)CFDataGetMutableBytePtr(data);
    count = (info->bmiHeader.biSizeImage / 2) / sizeof(*data_bits);
    for (i = 0; i < count; i++)
        data_bits[i] ^= xor_bits[i];

    colorspace = CGColorSpaceCreateWithName(kCGColorSpaceGenericGrayGamma2_2);
    if (!colorspace)
    {
        WARN("failed to create colorspace\n");
        CFRelease(data);
        free(and_bits);
        return NULL;
    }

    provider = CGDataProviderCreateWithCFData(data);
    CFRelease(data);
    if (!provider)
    {
        WARN("failed to create data provider\n");
        CGColorSpaceRelease(colorspace);
        free(and_bits);
        return NULL;
    }

    cgimage = CGImageCreate(width, height, 1, 1, width_bytes, colorspace,
                            kCGImageAlphaNone | kCGBitmapByteOrderDefault,
                            provider, NULL, FALSE, kCGRenderingIntentDefault);
    CGDataProviderRelease(provider);
    CGColorSpaceRelease(colorspace);
    if (!cgimage)
    {
        WARN("failed to create image\n");
        free(and_bits);
        return NULL;
    }

    /* Create data for mask. */
    data = CFDataCreateMutable(NULL, info->bmiHeader.biSizeImage / 2);
    if (!data)
    {
        WARN("failed to create data\n");
        CGImageRelease(cgimage);
        free(and_bits);
        return NULL;
    }

    /* mask data = AND mask */
    CFDataAppendBytes(data, (UInt8*)and_bits, info->bmiHeader.biSizeImage / 2);
    /* mask data &= ~XOR mask */
    data_bits = (unsigned long*)CFDataGetMutableBytePtr(data);
    for (i = 0; i < count; i++)
        data_bits[i] &= ~xor_bits[i];
    free(and_bits);

    provider = CGDataProviderCreateWithCFData(data);
    CFRelease(data);
    if (!provider)
    {
        WARN("failed to create data provider\n");
        CGImageRelease(cgimage);
        return NULL;
    }

    cgmask = CGImageMaskCreate(width, height, 1, 1, width_bytes, provider, NULL, FALSE);
    CGDataProviderRelease(provider);
    if (!cgmask)
    {
        WARN("failed to create mask image\n");
        CGImageRelease(cgimage);
        return NULL;
    }

    cgmasked = CGImageCreateWithMask(cgimage, cgmask);
    CGImageRelease(cgimage);
    CGImageRelease(cgmask);
    if (!cgmasked)
    {
        WARN("failed to create masked image\n");
        return NULL;
    }

    hot_spot = CGPointMake(icon->xHotspot, icon->yHotspot);
    hot_spot_dict = CGPointCreateDictionaryRepresentation(hot_spot);
    if (!hot_spot_dict)
    {
        WARN("failed to create hot spot dictionary\n");
        CGImageRelease(cgmasked);
        return NULL;
    }

    values[0] = cgmasked;
    values[1] = hot_spot_dict;
    frame = CFDictionaryCreate(NULL, (const void**)keys, values, ARRAY_SIZE(keys),
                               &kCFCopyStringDictionaryKeyCallBacks,
                               &kCFTypeDictionaryValueCallBacks);
    CFRelease(hot_spot_dict);
    CGImageRelease(cgmasked);
    if (!frame)
    {
        WARN("failed to create frame dictionary\n");
        return NULL;
    }

    frames = CFArrayCreate(NULL, (const void**)&frame, 1, &kCFTypeArrayCallBacks);
    CFRelease(frame);
    if (!frames)
    {
        WARN("failed to create frames array\n");
        return NULL;
    }

    return frames;
}


/***********************************************************************
 *              create_cursor_frame
 *
 * Create a frame dictionary for a cursor from a Windows icon.
 * Keys:
 *      "image"     a CGImage for the frame
 *      "duration"  a CFNumber for the frame duration in seconds
 *      "hotSpot"   a CFDictionary encoding a CGPoint for the hot spot
 */
static CFDictionaryRef create_cursor_frame(HDC hdc, const ICONINFOEXW *iinfo, HANDLE icon,
                                           HBITMAP hbmColor, unsigned char *color_bits, int color_size,
                                           HBITMAP hbmMask, unsigned char *mask_bits, int mask_size,
                                           int width, int height, int istep)
{
    DWORD delay_jiffies, num_steps;
    CFMutableDictionaryRef frame;
    CGPoint hot_spot;
    CFDictionaryRef hot_spot_dict;
    double duration;
    CFNumberRef duration_number;
    CGImageRef cgimage;

    TRACE("hdc %p iinfo->xHotspot %d iinfo->yHotspot %d icon %p hbmColor %p color_bits %p color_size %d"
          " hbmMask %p mask_bits %p mask_size %d width %d height %d istep %d\n",
          hdc, iinfo->xHotspot, iinfo->yHotspot, icon, hbmColor, color_bits, color_size,
          hbmMask, mask_bits, mask_size, width, height, istep);

    frame = CFDictionaryCreateMutable(NULL, 0, &kCFCopyStringDictionaryKeyCallBacks,
                                      &kCFTypeDictionaryValueCallBacks);
    if (!frame)
    {
        WARN("failed to allocate dictionary for frame\n");
        return NULL;
    }

    hot_spot = CGPointMake(iinfo->xHotspot, iinfo->yHotspot);
    hot_spot_dict = CGPointCreateDictionaryRepresentation(hot_spot);
    if (!hot_spot_dict)
    {
        WARN("failed to create hot spot dictionary\n");
        CFRelease(frame);
        return NULL;
    }
    CFDictionarySetValue(frame, CFSTR("hotSpot"), hot_spot_dict);
    CFRelease(hot_spot_dict);

    if (NtUserGetCursorFrameInfo(icon, istep, &delay_jiffies, &num_steps) != 0)
        duration = delay_jiffies / 60.0; /* convert jiffies (1/60s) to seconds */
    else
    {
        WARN("Failed to retrieve animated cursor frame-rate for frame %d.\n", istep);
        duration = 0.1; /* fallback delay, 100 ms */
    }
    duration_number = CFNumberCreate(NULL, kCFNumberDoubleType, &duration);
    if (!duration_number)
    {
        WARN("failed to create duration number\n");
        CFRelease(frame);
        return NULL;
    }
    CFDictionarySetValue(frame, CFSTR("duration"), duration_number);
    CFRelease(duration_number);

    cgimage = create_cgimage_from_icon_bitmaps(hdc, icon, hbmColor, color_bits, color_size,
                                               hbmMask, mask_bits, mask_size, width, height, istep);
    if (!cgimage)
    {
        CFRelease(frame);
        return NULL;
    }

    CFDictionarySetValue(frame, CFSTR("image"), cgimage);
    CGImageRelease(cgimage);

    return frame;
}


/***********************************************************************
 *              create_color_cursor
 *
 * Create an array of color cursor frames from a Windows cursor.  Each
 * frame is represented in the array by a dictionary.
 * Frame dictionary keys:
 *      "image"     a CGImage for the frame
 *      "duration"  a CFNumber for the frame duration in seconds
 *      "hotSpot"   a CFDictionary encoding a CGPoint for the hot spot
 */
static CFArrayRef create_color_cursor(HDC hdc, const ICONINFOEXW *iinfo, HANDLE icon, int width, int height)
{
    unsigned char *color_bits, *mask_bits;
    HBITMAP hbmColor = 0, hbmMask = 0;
    DWORD nFrames, delay_jiffies, i;
    int color_size, mask_size;
    BITMAPINFO *info = NULL;
    CFMutableArrayRef frames;

    TRACE("hdc %p iinfo %p icon %p width %d height %d\n", hdc, iinfo, icon, width, height);

    /* Retrieve the number of frames to render */
    if (!NtUserGetCursorFrameInfo(icon, 0, &delay_jiffies, &nFrames))
    {
        WARN("GetCursorFrameInfo failed\n");
        return NULL;
    }
    if (!(frames = CFArrayCreateMutable(NULL, nFrames, &kCFTypeArrayCallBacks)))
    {
        WARN("failed to allocate frames array\n");
        return NULL;
    }

    /* Allocate all of the resources necessary to obtain a cursor frame */
    if (!(info = malloc(FIELD_OFFSET(BITMAPINFO, bmiColors[256])))) goto cleanup;
    info->bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info->bmiHeader.biWidth = width;
    info->bmiHeader.biHeight = -height;
    info->bmiHeader.biPlanes = 1;
    info->bmiHeader.biCompression = BI_RGB;
    info->bmiHeader.biXPelsPerMeter = 0;
    info->bmiHeader.biYPelsPerMeter = 0;
    info->bmiHeader.biClrUsed = 0;
    info->bmiHeader.biClrImportant = 0;
    info->bmiHeader.biBitCount = 32;
    color_size = width * height * 4;
    info->bmiHeader.biSizeImage = color_size;
    hbmColor = NtGdiCreateDIBSection(hdc, NULL, 0, info, DIB_RGB_COLORS,
                                     0, 0, 0, (void **)&color_bits);
    if (!hbmColor)
    {
        WARN("failed to create DIB section for cursor color data\n");
        goto cleanup;
    }
    info->bmiHeader.biBitCount = 1;
    info->bmiColors[0].rgbRed      = 0;
    info->bmiColors[0].rgbGreen    = 0;
    info->bmiColors[0].rgbBlue     = 0;
    info->bmiColors[0].rgbReserved = 0;
    info->bmiColors[1].rgbRed      = 0xff;
    info->bmiColors[1].rgbGreen    = 0xff;
    info->bmiColors[1].rgbBlue     = 0xff;
    info->bmiColors[1].rgbReserved = 0;

    mask_size = ((width + 31) / 32 * 4) * height; /* width_bytes * height */
    info->bmiHeader.biSizeImage = mask_size;
    hbmMask = NtGdiCreateDIBSection(hdc, NULL, 0, info, DIB_RGB_COLORS,
                                    0, 0, 0, (void **)&mask_bits);
    if (!hbmMask)
    {
        WARN("failed to create DIB section for cursor mask data\n");
        goto cleanup;
    }

    /* Create a CFDictionary for each frame of the cursor */
    for (i = 0; i < nFrames; i++)
    {
        CFDictionaryRef frame = create_cursor_frame(hdc, iinfo, icon,
                                                    hbmColor, color_bits, color_size,
                                                    hbmMask, mask_bits, mask_size,
                                                    width, height, i);
        if (!frame) goto cleanup;
        CFArrayAppendValue(frames, frame);
        CFRelease(frame);
    }

cleanup:
    if (CFArrayGetCount(frames) < nFrames)
    {
        CFRelease(frames);
        frames = NULL;
    }
    else
        TRACE("returning cursor with %d frames\n", nFrames);
    /* Cleanup all of the resources used to obtain the frame data */
    if (hbmColor) NtGdiDeleteObjectApp(hbmColor);
    if (hbmMask) NtGdiDeleteObjectApp(hbmMask);
    free(info);
    return frames;
}


/***********************************************************************
 *              DestroyCursorIcon (MACDRV.@)
 */
void macdrv_DestroyCursorIcon(HCURSOR cursor)
{
    struct vd_custom_cursor_cache *entry, *next;

    TRACE("cursor %p\n", cursor);

    pthread_mutex_lock(&cursor_cache_mutex);
    if (cursor_cache)
        CFDictionaryRemoveValue(cursor_cache, cursor);
    LIST_FOR_EACH_ENTRY_SAFE(entry, next, &vd_custom_cursor_cache, struct vd_custom_cursor_cache, entry)
        if (entry->cursor == cursor) free_vd_custom_cursor(entry);
    pthread_mutex_unlock(&cursor_cache_mutex);
}


/***********************************************************************
 *              ClipCursor (MACDRV.@)
 *
 * Set the cursor clipping rectangle.
 */
static void normalize_clip_rect(RECT *rect)
{
    INT tmp;

    if (rect->right < rect->left)
    {
        tmp = rect->right;
        rect->right = rect->left;
        rect->left = tmp;
    }
    if (rect->bottom < rect->top)
    {
        tmp = rect->bottom;
        rect->bottom = rect->top;
        rect->top = tmp;
    }
}

/* Map a guest clip rectangle to Wine screen coordinates and confine it to the
 * guest content area of the desktop window.  The Cocoa clipping code rejects
 * an empty rectangle, so an empty intersection (the requested rectangle is
 * completely outside the displayed guest desktop) is turned into a 1x1 clip
 * at the closest content point, which keeps Win32's "empty clip confines the
 * cursor" behaviour without disabling clipping altogether. */
static BOOL apply_virtual_desktop_clip_rect(const RECT *guest)
{
    CGRect content, requested, clipped;
    double x, y;

    if (!macdrv_virtual_desktop_guest_rect_to_screen(guest, &requested)) return FALSE;
    if (!macdrv_virtual_desktop_get_content_rect(&content)) return FALSE;
    if (content.size.width < 1.0 || content.size.height < 1.0) return FALSE;

    clipped = CGRectIntersection(requested, content);
    if (CGRectIsNull(clipped) || CGRectIsEmpty(clipped))
    {
        x = requested.origin.x;
        y = requested.origin.y;
        x = max(x, content.origin.x);
        x = min(x, CGRectGetMaxX(content) - 1.0);
        y = max(y, content.origin.y);
        y = min(y, CGRectGetMaxY(content) - 1.0);
        clipped = CGRectMake(x, y, 1.0, 1.0);
    }

    TRACE("virtual desktop clip %s -> screen %s\n", wine_dbgstr_rect(guest),
          wine_dbgstr_cgrect(clipped));
    return macdrv_clip_cursor(clipped);
}

static BOOL clip_virtual_desktop(const RECT *clip)
{
    HWND desktop = NtUserGetDesktopWindow();
    RECT guest;

    if (!clip)
    {
        macdrv_store_virtual_desktop_clip(NULL);
        if (macdrv_is_virtual_desktop_host())
        {
            BOOL ret = macdrv_clip_cursor(CGRectInfinite);
            macdrv_apply_virtual_desktop_cursor();
            return ret;
        }
        return desktop && NtUserPostMessage(desktop, WM_MACDRV_CLIP_CHANGED, 0, 0);
    }

    guest = *clip;
    normalize_clip_rect(&guest);
    if (guest.right - guest.left < 1) guest.right = guest.left + 1;
    if (guest.bottom - guest.top < 1) guest.bottom = guest.top + 1;

    macdrv_store_virtual_desktop_clip(&guest);
    if (macdrv_is_virtual_desktop_host())
    {
        BOOL ret = apply_virtual_desktop_clip_rect(&guest);
        if (!ret)
        {
            /* The window geometry is not known yet (very early startup); keep
             * the legacy behaviour until the first mapping is published. */
            ret = macdrv_clip_cursor(cgrect_from_rect(guest));
        }
        macdrv_apply_virtual_desktop_cursor();
        return ret;
    }

    /* Only the desktop process owns the Cocoa window which can install the
     * system-wide cursor clipping, so ask it to apply the guest rectangle. */
    return desktop && NtUserPostMessage(desktop, WM_MACDRV_CLIP_CHANGED, 0, 0);
}

/* Apply the clip rectangle published by another process.  Runs in the desktop
 * process, on the desktop window's message loop. */
void macdrv_apply_virtual_desktop_clip(void)
{
    RECT guest;
    BOOL valid;

    if (!macdrv_is_virtual_desktop_host()) return;
    if (!macdrv_load_virtual_desktop_clip(&guest, &valid)) return;

    if (!valid)
    {
        TRACE("resetting virtual desktop cursor clip\n");
        macdrv_clip_cursor(CGRectInfinite);
        macdrv_apply_virtual_desktop_cursor();
        return;
    }

    apply_virtual_desktop_clip_rect(&guest);
    macdrv_apply_virtual_desktop_cursor();
}

BOOL macdrv_ClipCursor(const RECT *clip, BOOL reset)
{
    CGRect rect;

    TRACE("%s %u\n", wine_dbgstr_rect(clip), reset);

    if (reset) return TRUE;

    if (macdrv_is_virtual_desktop()) return clip_virtual_desktop(clip);

    if (clip)
    {
        rect = CGRectMake(clip->left, clip->top, max(1, clip->right - clip->left),
                          max(1, clip->bottom - clip->top));
    }
    else
        rect = CGRectInfinite;

    /* FIXME: This needs to be done not just in this process but in all of the
       ones for this WINEPREFIX.  Broadcast a message to do that. */

    return macdrv_clip_cursor(rect);
}


/***********************************************************************
 *              GetCursorPos (MACDRV.@)
 */
BOOL macdrv_GetCursorPos(LPPOINT pos)
{
    CGPoint pt, guest;
    RECT desktop;
    BOOL ret;

    ret = macdrv_get_cursor_position(&pt);
    if (ret)
    {
        if (macdrv_is_virtual_desktop() &&
            macdrv_virtual_desktop_screen_to_guest(pt, &guest))
        {
            /* A pointer over the title bar or the letterboxed border of the
             * desktop window has no guest position; report the closest edge
             * of the guest desktop instead of a negative coordinate. */
            if (macdrv_virtual_desktop_get_guest_rect(&desktop))
            {
                guest.x = max(guest.x, desktop.left);
                guest.x = min(guest.x, desktop.right - 1);
                guest.y = max(guest.y, desktop.top);
                guest.y = min(guest.y, desktop.bottom - 1);
            }
            pos->x = floor(guest.x);
            pos->y = floor(guest.y);
            TRACE("pointer at screen (%g,%g) -> guest %d,%d\n", pt.x, pt.y, pos->x, pos->y);
        }
        else
        {
            pos->x = floor(pt.x);
            pos->y = floor(pt.y);
            TRACE("pointer at (%g,%g) -> %d,%d\n", pt.x, pt.y, pos->x, pos->y);
        }
    }
    return ret;
}


/***********************************************************************
 *              virtual desktop cursor state helpers
 */
static unsigned int current_capture_state(void)
{
    GUITHREADINFO info;

    info.cbSize = sizeof(info);
    if (NtUserGetGUIThreadInfo(GetCurrentThreadId(), &info) && info.hwndCapture)
        return VD_CURSOR_CAPTURE_HELD;
    return VD_CURSOR_CAPTURE_NONE;
}

/* Whether the ShowCursor() count still allows the cursor to be visible.
 * SetCursor() must not override a pending ShowCursor(FALSE), otherwise a
 * game which hides the cursor for capture would make it reappear on the
 * next WM_SETCURSOR. */
static BOOL virtual_desktop_cursor_shown(void)
{
    CURSORINFO info;

    info.cbSize = sizeof(info);
    if (!NtUserGetCursorInfo(&info)) return TRUE;
    return !!(info.flags & CURSOR_SHOWING);
}

static BOOL process_alive(unsigned int pid)
{
    CLIENT_ID client_id = { (HANDLE)(ULONG_PTR)pid, 0 };
    OBJECT_ATTRIBUTES attr;
    HANDLE handle;

    InitializeObjectAttributes(&attr, NULL, 0, NULL, NULL);
    if (NtOpenProcess(&handle, PROCESS_QUERY_LIMITED_INFORMATION, &attr, &client_id)) return FALSE;
    NtClose(handle);
    return TRUE;
}

/* A hidden cursor is stale if the desktop-wide show count allows a visible
 * cursor and either another cursor was set since, or the process which
 * published the hidden state has exited.  The latter catches a game which
 * called SetCursor(NULL)/ShowCursor(FALSE) and then crashed: its negative
 * show count is gone, so the hidden state must not outlive it.  An
 * intentional SetCursor(NULL) from a live process stays hidden. */
static BOOL virtual_desktop_cursor_hidden_is_stale(unsigned int owner_pid)
{
    CURSORINFO info;

    info.cbSize = sizeof(info);
    if (!NtUserGetCursorInfo(&info)) return FALSE;
    if (!(info.flags & CURSOR_SHOWING)) return FALSE;
    if (info.hCursor != 0) return TRUE;
    if (!owner_pid) return FALSE;
    return !process_alive(owner_pid);
}

/***********************************************************************
 *              SetCapture (MACDRV.@)
 */
 void macdrv_SetCapture(HWND hwnd, UINT flags)
{
    struct macdrv_thread_data *thread_data = macdrv_thread_data();
    HWND top = NtUserGetAncestor(hwnd, GA_ROOT);
    macdrv_window cocoa_window = macdrv_get_cocoa_window(top, FALSE);

    TRACE("hwnd %p top %p/%p flags 0x%08x\n", hwnd, top, cocoa_window, flags);

    /* The capture state is part of the cursor state published to the desktop
     * process.  Only real captures are published: the temporary captures
     * used for window moves and menu loops are internal to this process. */
    if (!(flags & (GUI_INMOVESIZE | GUI_INMENUMODE)) && macdrv_is_virtual_desktop())
    {
        unsigned int id = 0, capture, custom_generation = 0;
        BOOL visible = TRUE;

        macdrv_load_virtual_desktop_cursor(&id, &visible, &capture, &custom_generation, NULL);
        macdrv_publish_virtual_desktop_cursor(id, visible,
            hwnd ? VD_CURSOR_CAPTURE_HELD : VD_CURSOR_CAPTURE_RELEASED, custom_generation);
    }

    if (!thread_data) return;

    thread_data->capture_window = cocoa_window;
    macdrv_set_mouse_capture_window(cocoa_window);
}


static BOOL get_icon_info(HICON handle, ICONINFOEXW *ret)
{
    UNICODE_STRING module, res_name;
    ICONINFO info;

    module.Buffer = ret->szModName;
    module.MaximumLength = sizeof(ret->szModName) - sizeof(WCHAR);
    res_name.Buffer = ret->szResName;
    res_name.MaximumLength = sizeof(ret->szResName) - sizeof(WCHAR);
    if (!NtUserGetIconInfo(handle, &info, &module, &res_name, NULL, 0)) return FALSE;
    ret->fIcon    = info.fIcon;
    ret->xHotspot = info.xHotspot;
    ret->yHotspot = info.yHotspot;
    ret->hbmColor = info.hbmColor;
    ret->hbmMask  = info.hbmMask;
    ret->wResID   = res_name.Length ? 0 : LOWORD(res_name.Buffer);
    ret->szModName[module.Length] = 0;
    ret->szResName[res_name.Length] = 0;
    return TRUE;
}


/***********************************************************************
 *              custom virtual desktop cursor
 *
 * A custom cursor cannot be represented by one of the standard cursor ids.
 * The process which receives the HCURSOR renders its bitmaps to 32bpp
 * premultiplied BGRA and publishes them in a named shared memory section;
 * the desktop window properties carry the generation of that bitmap next to
 * the usual id/visibility/capture state.  The desktop process -- the only
 * one which owns a Cocoa window -- builds an NSCursor from the published
 * image.  Invalid or stale custom data falls back to the arrow cursor and
 * never hides the cursor.
 *
 * Custom cursors are published by the process which called SetCursor(), so
 * several processes can race.  A named mutex serializes access to the
 * section; the owner pid and generation stored in it tell a publisher
 * whether its cached bitmap is still the one in the section.
 */
#define VD_CUSTOM_CURSOR_MAGIC   0x43435644  /* 'VDCC' */
#define VD_CUSTOM_CURSOR_VERSION 1
#define VD_CUSTOM_CURSOR_MAX_DIM 512

static BOOL init_vd_custom_cursor_name(UNICODE_STRING *name, WCHAR *buffer, const char *suffix)
{
    char ascii[128];
    int len = snprintf(ascii, sizeof(ascii), "\\Sessions\\%u\\BaseNamedObjects\\%s",
                       NtCurrentTeb()->Peb->SessionId, suffix);

    if (len < 0 || len >= sizeof(ascii)) return FALSE;
    name->Buffer = buffer;
    name->Length = len * sizeof(WCHAR);
    name->MaximumLength = (len + 1) * sizeof(WCHAR);
    asciiz_to_unicode(buffer, ascii);
    return TRUE;
}

static pthread_mutex_t vd_cursor_state_init_mutex = PTHREAD_MUTEX_INITIALIZER;
static HANDLE vd_cursor_state_mutex;
static BOOL vd_cursor_state_mutex_failed;

/* Serialize the multi-property cursor state publication and the matching
 * read in the desktop process.  Window properties are scalar, so without
 * this a reader could combine the state of one publisher with the owner,
 * custom generation or legacy id of another and apply the wrong cursor. */
void macdrv_lock_virtual_desktop_cursor_state(void)
{
    WCHAR mutex_nameW[128];
    UNICODE_STRING name;
    OBJECT_ATTRIBUTES attr;
    NTSTATUS status;

    pthread_mutex_lock(&vd_cursor_state_init_mutex);
    if (!vd_cursor_state_mutex && !vd_cursor_state_mutex_failed)
    {
        if (init_vd_custom_cursor_name(&name, mutex_nameW, "WineVirtualDesktopCursorStateMutex"))
        {
            InitializeObjectAttributes(&attr, &name, OBJ_OPENIF | OBJ_CASE_INSENSITIVE, NULL, NULL);
            status = NtCreateMutant(&vd_cursor_state_mutex, MUTEX_ALL_ACCESS, &attr, FALSE);
            if (!NT_SUCCESS(status))
            {
                WARN("failed to create cursor state mutex, status %#x\n", status);
                vd_cursor_state_mutex = 0;
                vd_cursor_state_mutex_failed = TRUE;
            }
        }
        else
            vd_cursor_state_mutex_failed = TRUE;
    }
    pthread_mutex_unlock(&vd_cursor_state_init_mutex);

    if (vd_cursor_state_mutex)
        NtWaitForSingleObject(vd_cursor_state_mutex, FALSE, NULL);
}

void macdrv_unlock_virtual_desktop_cursor_state(void)
{
    if (vd_cursor_state_mutex)
        NtReleaseMutant(vd_cursor_state_mutex, NULL);
}

struct vd_custom_cursor_shared
{
    UINT32 magic;
    UINT32 version;
    UINT32 generation;
    UINT32 owner_pid;
    UINT32 width;
    UINT32 height;
    INT32  hot_x;
    INT32  hot_y;
    UINT32 stride;
    UINT32 reserved[6];
    BYTE   pixels[VD_CUSTOM_CURSOR_MAX_DIM * VD_CUSTOM_CURSOR_MAX_DIM * 4];
};

static pthread_mutex_t vd_custom_cursor_init_mutex = PTHREAD_MUTEX_INITIALIZER;
static HANDLE vd_custom_cursor_section;
static HANDLE vd_custom_cursor_shared_mutex;
static struct vd_custom_cursor_shared *vd_custom_cursor_shared;
static BOOL vd_custom_cursor_mapping_failed;

static BOOL ensure_vd_custom_cursor_mapping(void)
{
    WCHAR mutex_nameW[128], section_nameW[128];
    UNICODE_STRING name;
    OBJECT_ATTRIBUTES attr;
    LARGE_INTEGER size;
    SIZE_T view_size = 0;
    NTSTATUS status;
    BOOL ret = FALSE;

    pthread_mutex_lock(&vd_custom_cursor_init_mutex);
    if (vd_custom_cursor_shared)
    {
        pthread_mutex_unlock(&vd_custom_cursor_init_mutex);
        return TRUE;
    }
    if (vd_custom_cursor_mapping_failed)
    {
        pthread_mutex_unlock(&vd_custom_cursor_init_mutex);
        return FALSE;
    }

    if (!init_vd_custom_cursor_name(&name, mutex_nameW, "WineVirtualDesktopCursorMutex"))
    {
        vd_custom_cursor_mapping_failed = TRUE;
        goto done;
    }
    InitializeObjectAttributes(&attr, &name, OBJ_OPENIF | OBJ_CASE_INSENSITIVE, NULL, NULL);
    status = NtCreateMutant(&vd_custom_cursor_shared_mutex, MUTEX_ALL_ACCESS, &attr, FALSE);
    if (!NT_SUCCESS(status))
    {
        WARN("failed to create custom cursor mutex, status %#x\n", status);
        vd_custom_cursor_mapping_failed = TRUE;
        goto done;
    }

    if (!init_vd_custom_cursor_name(&name, section_nameW, "WineVirtualDesktopCursor"))
    {
        NtClose(vd_custom_cursor_shared_mutex);
        vd_custom_cursor_shared_mutex = 0;
        vd_custom_cursor_mapping_failed = TRUE;
        goto done;
    }
    InitializeObjectAttributes(&attr, &name, OBJ_OPENIF | OBJ_CASE_INSENSITIVE, NULL, NULL);
    size.QuadPart = sizeof(*vd_custom_cursor_shared);
    status = NtCreateSection(&vd_custom_cursor_section, SECTION_ALL_ACCESS, &attr, &size,
                             PAGE_READWRITE, SEC_COMMIT, 0);
    if (!NT_SUCCESS(status))
    {
        WARN("failed to create custom cursor section, status %#x\n", status);
        NtClose(vd_custom_cursor_shared_mutex);
        vd_custom_cursor_shared_mutex = 0;
        vd_custom_cursor_mapping_failed = TRUE;
        goto done;
    }

    status = NtMapViewOfSection(vd_custom_cursor_section, GetCurrentProcess(),
                                (void **)&vd_custom_cursor_shared, 0, 0, NULL, &view_size,
                                ViewUnmap, 0, PAGE_READWRITE);
    if (!NT_SUCCESS(status) || view_size < sizeof(*vd_custom_cursor_shared))
    {
        WARN("failed to map custom cursor section, status %#x size %lu\n", status, (unsigned long)view_size);
        NtClose(vd_custom_cursor_section);
        NtClose(vd_custom_cursor_shared_mutex);
        vd_custom_cursor_section = 0;
        vd_custom_cursor_shared_mutex = 0;
        vd_custom_cursor_shared = NULL;
        vd_custom_cursor_mapping_failed = TRUE;
        goto done;
    }

    ret = TRUE;

done:
    pthread_mutex_unlock(&vd_custom_cursor_init_mutex);
    return ret;
}

static void lock_vd_custom_cursor_shared(void)
{
    NtWaitForSingleObject(vd_custom_cursor_shared_mutex, FALSE, NULL);
}

static void unlock_vd_custom_cursor_shared(void)
{
    NtReleaseMutant(vd_custom_cursor_shared_mutex, NULL);
}

/* Render the color and mask bitmaps of a custom cursor into top-down
 * premultiplied BGRA.  The caller owns the returned buffer. */
static BOOL render_custom_cursor(HCURSOR cursor, BYTE **pixels_ret, UINT *width_ret,
                                 UINT *height_ret, INT *hot_x_ret, INT *hot_y_ret)
{
    ICONINFOEXW info;
    BITMAP bm;
    BITMAPINFO *bmi = NULL;
    HDC hdc = 0;
    UINT width, height, width_bytes, x, y, i;
    INT hot_x, hot_y;
    BYTE *pixels = NULL, *color_bits = NULL, *mask_bits = NULL;
    size_t color_size = 0, mask_size = 0;
    BOOL has_alpha = FALSE, ret = FALSE;

    info.cbSize = sizeof(info);
    if (!get_icon_info(cursor, &info))
    {
        WARN("GetIconInfoExW failed for custom cursor %p\n", cursor);
        return FALSE;
    }

    if (!NtGdiExtGetObjectW(info.hbmMask, sizeof(bm), &bm))
    {
        WARN("GetObject failed for custom cursor mask %p\n", info.hbmMask);
        goto done;
    }

    width = bm.bmWidth;
    height = bm.bmHeight;
    if (!info.hbmColor) height = max(1, height / 2);
    if (!width || !height || width > VD_CUSTOM_CURSOR_MAX_DIM || height > VD_CUSTOM_CURSOR_MAX_DIM)
    {
        WARN("unsupported custom cursor size %ux%u\n", width, height);
        goto done;
    }

    hot_x = info.xHotspot;
    hot_y = info.yHotspot;
    if (hot_x < 0 || (UINT)hot_x >= width) hot_x = width / 2;
    if (hot_y < 0 || (UINT)hot_y >= height) hot_y = height / 2;

    width_bytes = (width + 31) / 32 * 4;
    mask_size = width_bytes * height;
    color_size = (size_t)width * height * 4;

    pixels = calloc(1, color_size);
    mask_bits = malloc(info.hbmColor ? mask_size : mask_size * 2);
    if (!pixels || !mask_bits)
    {
        WARN("out of memory rendering custom cursor\n");
        goto done;
    }

    if (!(bmi = malloc(FIELD_OFFSET(BITMAPINFO, bmiColors[256])))) goto done;
    memset(bmi, 0, FIELD_OFFSET(BITMAPINFO, bmiColors[256]));
    bmi->bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi->bmiHeader.biWidth = width;
    bmi->bmiHeader.biHeight = info.hbmColor ? -(int)height : -(int)height * 2;
    bmi->bmiHeader.biPlanes = 1;
    bmi->bmiHeader.biBitCount = 1;
    bmi->bmiHeader.biCompression = BI_RGB;
    bmi->bmiHeader.biSizeImage = mask_size * (info.hbmColor ? 1 : 2);
    bmi->bmiColors[0].rgbRed = bmi->bmiColors[0].rgbGreen = bmi->bmiColors[0].rgbBlue = 0;
    bmi->bmiColors[1].rgbRed = bmi->bmiColors[1].rgbGreen = bmi->bmiColors[1].rgbBlue = 0xff;
    bmi->bmiHeader.biClrUsed = 2;

    if (!(hdc = NtGdiCreateCompatibleDC(0)))
    {
        WARN("failed to create DC rendering custom cursor\n");
        goto done;
    }

    if (!NtGdiGetDIBitsInternal(hdc, info.hbmMask, 0, info.hbmColor ? height : height * 2,
                                mask_bits, bmi, DIB_RGB_COLORS, 0, 0))
    {
        WARN("GetDIBits failed for custom cursor mask\n");
        goto done;
    }

    if (info.hbmColor)
    {
        color_bits = malloc(color_size);
        if (!color_bits) goto done;

        bmi->bmiHeader.biBitCount = 32;
        bmi->bmiHeader.biHeight = -(int)height;
        bmi->bmiHeader.biSizeImage = color_size;
        bmi->bmiHeader.biClrUsed = 0;
        if (!NtGdiGetDIBitsInternal(hdc, info.hbmColor, 0, height, color_bits, bmi,
                                    DIB_RGB_COLORS, 0, 0))
        {
            WARN("GetDIBits failed for custom cursor color bitmap\n");
            goto done;
        }

        for (i = 0; i < width * height; i++)
            if (color_bits[i * 4 + 3])
            {
                has_alpha = TRUE;
                break;
            }
        {
            unsigned int color_nonzero = 0, alpha_nonzero = 0, mask_opaque = 0;
            for (i = 0; i < width * height; i++)
            {
                if (color_bits[i * 4] || color_bits[i * 4 + 1] || color_bits[i * 4 + 2]) color_nonzero++;
                if (color_bits[i * 4 + 3]) alpha_nonzero++;
                if (!(mask_bits[(size_t)i / width * width_bytes + (i % width) / 8] &
                      (0x80 >> ((i % width) % 8)))) mask_opaque++;
            }
            TRACE("custom cursor source: color %p mask %p has_alpha %u, color_px %u alpha_px %u mask_opaque %u of %u\n",
                  info.hbmColor, info.hbmMask, has_alpha, color_nonzero, alpha_nonzero, mask_opaque,
                  width * height);
        }

        for (y = 0; y < height; y++)
        {
            for (x = 0; x < width; x++)
            {
                const BYTE *src = &color_bits[((size_t)y * width + x) * 4];
                BYTE *dst = &pixels[((size_t)y * width + x) * 4];
                BOOL transparent = !!(mask_bits[(size_t)y * width_bytes + x / 8] & (0x80 >> (x % 8)));
                BYTE alpha;

                /* A 32bpp cursor with an alpha channel uses that channel; its
                 * AND mask is only a placeholder (often all ones).  The mask
                 * is authoritative only for cursors without alpha. */
                if (has_alpha) alpha = src[3];
                else if (transparent) alpha = 0;
                else alpha = 0xff;

                dst[0] = alpha ? (BYTE)(src[0] * alpha / 255) : 0;
                dst[1] = alpha ? (BYTE)(src[1] * alpha / 255) : 0;
                dst[2] = alpha ? (BYTE)(src[2] * alpha / 255) : 0;
                dst[3] = alpha;
            }
        }
    }
    else
    {
        /* The mask of a monochrome cursor holds the AND mask in its first
         * half and the XOR mask in its second half.  Invert is rendered as
         * black, like create_monochrome_cursor() does. */
        for (y = 0; y < height; y++)
        {
            const BYTE *and_row = &mask_bits[(size_t)y * width_bytes];
            const BYTE *xor_row = &mask_bits[(size_t)(y + height) * width_bytes];

            for (x = 0; x < width; x++)
            {
                BOOL and_bit = !!(and_row[x / 8] & (0x80 >> (x % 8)));
                BOOL xor_bit = !!(xor_row[x / 8] & (0x80 >> (x % 8)));
                BYTE *dst = &pixels[((size_t)y * width + x) * 4];

                if (and_bit && !xor_bit) continue;  /* transparent */
                if (!and_bit && xor_bit)
                    dst[0] = dst[1] = dst[2] = 0xff;
                dst[3] = 0xff;
            }
        }
    }

    *pixels_ret = pixels;
    *width_ret = width;
    *height_ret = height;
    *hot_x_ret = hot_x;
    *hot_y_ret = hot_y;
    pixels = NULL;
    ret = TRUE;

done:
    free(pixels);
    free(color_bits);
    free(mask_bits);
    free(bmi);
    if (hdc) NtGdiDeleteObjectApp(hdc);
    if (info.hbmColor) NtGdiDeleteObjectApp(info.hbmColor);
    if (info.hbmMask) NtGdiDeleteObjectApp(info.hbmMask);
    return ret;
}

static struct vd_custom_cursor_cache *find_vd_custom_cursor(HCURSOR cursor)
{
    struct vd_custom_cursor_cache *entry;

    LIST_FOR_EACH_ENTRY(entry, &vd_custom_cursor_cache, struct vd_custom_cursor_cache, entry)
        if (entry->cursor == cursor) return entry;
    return NULL;
}

static void free_vd_custom_cursor(struct vd_custom_cursor_cache *entry)
{
    list_remove(&entry->entry);
    free(entry->pixels);
    free(entry);
}

/* Publish a custom cursor bitmap and return TRUE.  Returns FALSE if the
 * cursor cannot be rendered, in which case the caller uses the arrow. */
static BOOL publish_virtual_desktop_custom_cursor(HCURSOR cursor, BOOL visible)
{
    struct vd_custom_cursor_cache *entry, *existing;
    BYTE *pixels = NULL;
    UINT width, height, generation;
    INT hot_x, hot_y;

    if (!ensure_vd_custom_cursor_mapping()) return FALSE;

    pthread_mutex_lock(&cursor_cache_mutex);
    entry = find_vd_custom_cursor(cursor);
    pthread_mutex_unlock(&cursor_cache_mutex);

    if (!entry)
    {
        if (!render_custom_cursor(cursor, &pixels, &width, &height, &hot_x, &hot_y))
            return FALSE;

        if (!(entry = calloc(1, sizeof(*entry))))
        {
            free(pixels);
            return FALSE;
        }
        entry->cursor = cursor;
        entry->pixels = pixels;
        entry->width = width;
        entry->height = height;
        entry->hot_x = hot_x;
        entry->hot_y = hot_y;

        pthread_mutex_lock(&cursor_cache_mutex);
        if ((existing = find_vd_custom_cursor(cursor)))
        {
            /* Another thread rendered the same cursor first. */
            free(entry->pixels);
            free(entry);
            entry = existing;
        }
        else
            list_add_tail(&vd_custom_cursor_cache, &entry->entry);
        pthread_mutex_unlock(&cursor_cache_mutex);
    }

    pthread_mutex_lock(&cursor_cache_mutex);
    if (!(entry = find_vd_custom_cursor(cursor)))
    {
        /* The cursor was destroyed while we were publishing it. */
        pthread_mutex_unlock(&cursor_cache_mutex);
        return FALSE;
    }

    lock_vd_custom_cursor_shared();
    if (vd_custom_cursor_shared->magic != VD_CUSTOM_CURSOR_MAGIC ||
        vd_custom_cursor_shared->version != VD_CUSTOM_CURSOR_VERSION)
    {
        vd_custom_cursor_shared->magic = VD_CUSTOM_CURSOR_MAGIC;
        vd_custom_cursor_shared->version = VD_CUSTOM_CURSOR_VERSION;
        vd_custom_cursor_shared->generation = 0;
        vd_custom_cursor_shared->owner_pid = 0;
    }

    if (vd_custom_cursor_shared->owner_pid != GetCurrentProcessId() ||
        vd_custom_cursor_shared->generation != entry->generation ||
        vd_custom_cursor_shared->width != entry->width ||
        vd_custom_cursor_shared->height != entry->height ||
        vd_custom_cursor_shared->hot_x != entry->hot_x ||
        vd_custom_cursor_shared->hot_y != entry->hot_y)
    {
        generation = vd_custom_cursor_shared->generation + 1;
        if (!generation) generation = 1;

        vd_custom_cursor_shared->owner_pid = GetCurrentProcessId();
        vd_custom_cursor_shared->width = entry->width;
        vd_custom_cursor_shared->height = entry->height;
        vd_custom_cursor_shared->hot_x = entry->hot_x;
        vd_custom_cursor_shared->hot_y = entry->hot_y;
        vd_custom_cursor_shared->stride = entry->width * 4;
        memcpy(vd_custom_cursor_shared->pixels, entry->pixels,
               (size_t)entry->width * entry->height * 4);
        vd_custom_cursor_shared->generation = generation;
        entry->generation = generation;
    }
    generation = vd_custom_cursor_shared->generation;
    width = entry->width;
    height = entry->height;
    hot_x = entry->hot_x;
    hot_y = entry->hot_y;
    unlock_vd_custom_cursor_shared();
    pthread_mutex_unlock(&cursor_cache_mutex);

    TRACE("publishing custom virtual desktop cursor %ux%u hot %d,%d generation %u\n",
          width, height, hot_x, hot_y, generation);
    macdrv_publish_virtual_desktop_cursor(VD_CURSOR_ID_CUSTOM, visible,
                                          current_capture_state(), generation);
    return TRUE;
}

/* Copy a published custom cursor bitmap.  The caller frees the pixels. */
static BOOL load_virtual_desktop_custom_cursor(UINT generation, BYTE **pixels_ret,
                                               UINT *width_ret, UINT *height_ret,
                                               INT *hot_x_ret, INT *hot_y_ret)
{
    struct vd_custom_cursor_shared *shared;
    BYTE *pixels;
    size_t size;

    if (!generation || !ensure_vd_custom_cursor_mapping()) return FALSE;

    lock_vd_custom_cursor_shared();
    shared = vd_custom_cursor_shared;
    if (shared->magic != VD_CUSTOM_CURSOR_MAGIC ||
        shared->version != VD_CUSTOM_CURSOR_VERSION ||
        shared->generation != generation ||
        !shared->width || !shared->height ||
        shared->width > VD_CUSTOM_CURSOR_MAX_DIM ||
        shared->height > VD_CUSTOM_CURSOR_MAX_DIM ||
        shared->stride != shared->width * 4)
    {
        unlock_vd_custom_cursor_shared();
        WARN("invalid custom cursor generation %u (shared %u)\n", generation, shared->generation);
        return FALSE;
    }

    size = (size_t)shared->width * shared->height * 4;
    if (!(pixels = malloc(size)))
    {
        unlock_vd_custom_cursor_shared();
        return FALSE;
    }
    memcpy(pixels, shared->pixels, size);
    *width_ret = shared->width;
    *height_ret = shared->height;
    *hot_x_ret = shared->hot_x;
    *hot_y_ret = shared->hot_y;
    unlock_vd_custom_cursor_shared();

    *pixels_ret = pixels;
    return TRUE;
}


/* Publish the state of a cursor handle for the desktop process.  Standard
 * cursors are resolved to the existing fast-path id; everything else is
 * treated as a custom cursor and its bitmap is published.  An unrenderable
 * cursor still publishes a visible arrow, never "hidden". */
static void publish_virtual_desktop_cursor_for_handle(HCURSOR cursor, BOOL visible)
{
    unsigned int i, id = 0, capture = current_capture_state();
    BOOL known_custom;
    CFStringRef cursor_name = NULL;

    if (!cursor)
    {
        macdrv_publish_virtual_desktop_cursor(0, FALSE, capture, 0);
        return;
    }

    /* A cursor which was already rendered as a custom cursor is published
     * straight from the bitmap cache; Skip the standard-cursor lookup on
     * every ShowCursor()/SetCursor(). */
    pthread_mutex_lock(&cursor_cache_mutex);
    known_custom = find_vd_custom_cursor(cursor) != NULL;
    pthread_mutex_unlock(&cursor_cache_mutex);
    if (known_custom)
    {
        if (publish_virtual_desktop_custom_cursor(cursor, visible)) return;
        WARN("cannot republish cursor %p, falling back to arrow\n", cursor);
        macdrv_publish_virtual_desktop_cursor(0, visible, capture, 0);
        return;
    }

    pthread_mutex_lock(&cursor_cache_mutex);
    if (cursor_cache)
    {
        CFTypeRef cached_cursor = CFDictionaryGetValue(cursor_cache, cursor);
        if (cached_cursor && CFGetTypeID(cached_cursor) == CFStringGetTypeID())
            cursor_name = CFRetain(cached_cursor);
    }
    pthread_mutex_unlock(&cursor_cache_mutex);

    if (!cursor_name)
    {
        ICONINFOEXW info;

        info.cbSize = sizeof(info);
        if (get_icon_info(cursor, &info))
        {
            cursor_name = copy_system_cursor_name(&info);
            NtGdiDeleteObjectApp(info.hbmColor);
            NtGdiDeleteObjectApp(info.hbmMask);

            if (cursor_name)
            {
                pthread_mutex_lock(&cursor_cache_mutex);
                if (!cursor_cache)
                    cursor_cache = CFDictionaryCreateMutable(NULL, 0, NULL,
                                                             &kCFTypeDictionaryValueCallBacks);
                CFDictionarySetValue(cursor_cache, cursor, cursor_name);
                pthread_mutex_unlock(&cursor_cache_mutex);
            }
        }
    }

    if (cursor_name)
    {
        for (i = 0; i < ARRAY_SIZE(cocoa_cursor_names); i++)
        {
            if (CFEqual(cursor_name, cocoa_cursor_names[i]))
            {
                id = i + 1;
                break;
            }
        }
        CFRelease(cursor_name);

        if (id)
        {
            macdrv_publish_virtual_desktop_cursor(id, visible, capture, 0);
            return;
        }
    }

    if (publish_virtual_desktop_custom_cursor(cursor, visible)) return;

    WARN("cannot publish cursor %p, falling back to arrow\n", cursor);
    macdrv_publish_virtual_desktop_cursor(0, visible, capture, 0);
}


/***********************************************************************
 *              SetCursor (MACDRV.@)
 */
void macdrv_SetCursor(HWND hwnd, HCURSOR cursor)
{
    CFStringRef cursor_name = NULL;
    CFArrayRef cursor_frames = NULL;

    TRACE("%p %p\n", hwnd, cursor);

    if (cursor)
    {
        ICONINFOEXW info;

        pthread_mutex_lock(&cursor_cache_mutex);
        if (cursor_cache)
        {
            CFTypeRef cached_cursor = CFDictionaryGetValue(cursor_cache, cursor);
            if (cached_cursor)
            {
                if (CFGetTypeID(cached_cursor) == CFStringGetTypeID())
                    cursor_name = CFRetain(cached_cursor);
                else
                    cursor_frames = CFRetain(cached_cursor);
            }
        }
        pthread_mutex_unlock(&cursor_cache_mutex);
        if (cursor_name || cursor_frames)
            goto done;

        info.cbSize = sizeof(info);
        if (!get_icon_info(cursor, &info))
        {
            WARN("GetIconInfoExW failed\n");
            return;
        }

        if ((cursor_name = copy_system_cursor_name(&info)))
        {
            NtGdiDeleteObjectApp(info.hbmColor);
            NtGdiDeleteObjectApp(info.hbmMask);
        }
        else
        {
            BITMAP bm;
            HDC hdc;

            NtGdiExtGetObjectW(info.hbmMask, sizeof(bm), &bm);
            if (!info.hbmColor) bm.bmHeight = max(1, bm.bmHeight / 2);

            /* make sure hotspot is valid */
            if (info.xHotspot >= bm.bmWidth || info.yHotspot >= bm.bmHeight)
            {
                info.xHotspot = bm.bmWidth / 2;
                info.yHotspot = bm.bmHeight / 2;
            }

            hdc = NtGdiCreateCompatibleDC(0);

            if (info.hbmColor)
            {
                cursor_frames = create_color_cursor(hdc, &info, cursor, bm.bmWidth, bm.bmHeight);
                NtGdiDeleteObjectApp(info.hbmColor);
            }
            else
                cursor_frames = create_monochrome_cursor(hdc, &info, bm.bmWidth, bm.bmHeight);

            NtGdiDeleteObjectApp(info.hbmMask);
            NtGdiDeleteObjectApp(hdc);
        }

        if (cursor_name || cursor_frames)
        {
            pthread_mutex_lock(&cursor_cache_mutex);
            if (!cursor_cache)
                cursor_cache = CFDictionaryCreateMutable(NULL, 0, NULL,
                                                         &kCFTypeDictionaryValueCallBacks);
            CFDictionarySetValue(cursor_cache, cursor,
                                 cursor_name ? (CFTypeRef)cursor_name : (CFTypeRef)cursor_frames);
            pthread_mutex_unlock(&cursor_cache_mutex);
        }
        else
            cursor_name = CFRetain(CFSTR("arrowCursor"));
    }

done:
    TRACE("setting cursor with cursor_name %s cursor_frames %p\n", debugstr_cf(cursor_name), cursor_frames);
    {
        if (macdrv_is_virtual_desktop())
        {
            /* Only the desktop process owns the Cocoa window and may change
             * the display cursor.  Everybody else (including the desktop
             * process itself) only publishes the desired state; the desktop
             * process applies it from its own message loop, so there is a
             * single owner of the NSCursor hide/unhide count. */
            BOOL visible = cursor && virtual_desktop_cursor_shown();

            publish_virtual_desktop_cursor_for_handle(cursor, visible);
            if (cursor_name) CFRelease(cursor_name);
            if (cursor_frames) CFRelease(cursor_frames);
            return;
        }

        macdrv_set_cursor(cursor_name, cursor_frames);
        if (cursor_name) CFRelease(cursor_name);
        if (cursor_frames) CFRelease(cursor_frames);
    }
}


/***********************************************************************
 *              ShowCursor (MACDRV.@)
 *
 * Called by win32u whenever ShowCursor() changes the show count or
 * SetCursor() changes the cursor handle.  A virtual desktop game may not
 * own the Cocoa window, so publish the resulting visibility for the
 * desktop process instead of changing this process's cursor.
 */
void macdrv_ShowCursor(BOOL visible, HCURSOR cursor)
{
    if (!macdrv_is_virtual_desktop()) return;

    /* win32u only passes a non-zero handle when the show count allows the
     * cursor to be visible and the thread cursor is not NULL.  Publishing
     * the handle here is what makes a custom cursor reach the desktop
     * process at all: in a virtual desktop the server's WM_WINE_SETCURSOR
     * is delivered to the desktop process, not to the game which called
     * SetCursor(). */
    visible = visible && cursor != NULL;
    TRACE("show_cursor visible %u cursor %p capture %u\n",
          visible, cursor, current_capture_state());
    publish_virtual_desktop_cursor_for_handle(cursor, visible);
}


/***********************************************************************
 *              SetCursorPos (MACDRV.@)
 */
BOOL macdrv_SetCursorPos(INT x, INT y)
{
    CGPoint screen;
    CGPoint guest = CGPointMake(x, y);
    BOOL ret;

    if (macdrv_is_virtual_desktop() &&
        macdrv_virtual_desktop_guest_to_screen(guest, &screen))
    {
        /* NtUserSetCursorPos() has already clamped the guest coordinates to
         * the virtual screen (the guest desktop), so the mapped point cannot
         * lie outside the desktop window content. */
        ret = macdrv_set_cursor_position(screen);
        if (ret) TRACE("warped guest %d,%d to screen %g,%g\n", x, y, screen.x, screen.y);
        else ERR("failed to warp guest %d,%d to screen %g,%g\n", x, y, screen.x, screen.y);
        return ret;
    }

    ret = macdrv_set_cursor_position(CGPointMake(x, y));
    if (ret)
        TRACE("warped to %d,%d\n", x, y);
    else
        ERR("failed to warp to %d,%d\n", x, y);
    return ret;
}


/***********************************************************************
 *              macdrv_apply_virtual_desktop_cursor
 *
 * The cursor of a virtual desktop is applied by the process which owns
 * the Cocoa desktop window.  Read the state published by whichever
 * process last changed the cursor and apply it to our own Cocoa
 * application.  This is the only place which hides or shows the display
 * cursor, so the NSCursor hide/unhide count cannot be unbalanced by the
 * game and the desktop process at the same time.
 */
static unsigned int applied_virtual_desktop_cursor = ~0u;

static void dump_vd_custom_cursor(const BYTE *pixels, UINT width, UINT height, UINT generation)
{
    size_t i, size = (size_t)width * height * 4, opaque = 0, nonzero = 0;
    unsigned long long hash = 1469598103934665603ULL;
    char path[64];
    FILE *f;

    for (i = 0; i < size; i += 4)
    {
        if (pixels[i + 3]) opaque++;
        if (pixels[i] || pixels[i + 1] || pixels[i + 2] || pixels[i + 3]) nonzero++;
    }
    for (i = 0; i < size; i++)
    {
        hash ^= pixels[i];
        hash *= 1099511628211ULL;
    }
    snprintf(path, sizeof(path), "/tmp/vd-cursor-gen%u.bgra", generation);
    if ((f = fopen(path, "wb")))
    {
        fwrite(pixels, 1, size, f);
        fclose(f);
    }
    TRACE("custom cursor image generation %u %ux%u: %lu opaque, %lu nonzero, hash %016llx, dump %s\n",
          generation, width, height, (unsigned long)opaque, (unsigned long)nonzero, hash, path);
}

static unsigned int applied_virtual_desktop_custom_generation;
static unsigned int failed_virtual_desktop_custom_generation;
static BOOL applied_virtual_desktop_cursor_hidden;

/* The hide/show has to be synchronous: the desktop process's Cocoa main
 * thread spends most of its life in a nested event-tracking run loop, and
 * macdrv_set_cursor()'s asynchronous requests are not reliable there.  The
 * Cocoa controller pairs [NSCursor hide]/[NSCursor unhide] and AppKit
 * restores the cursor when the process exits. */
static BOOL app_cursor_hidden;

static BOOL set_app_cursor_hidden(BOOL hidden)
{
    if (hidden == app_cursor_hidden) return TRUE;
    TRACE("app cursor hide=%u\n", hidden);
    if (!macdrv_set_app_cursor_hidden(hidden)) return FALSE;
    app_cursor_hidden = hidden;
    TRACE("app cursor %s\n", hidden ? "hidden" : "shown");
    return TRUE;
}

/* Set while the Cocoa application is not active.  The system cursor must be
 * visible for the other applications in that case, even if a game still
 * wants it hidden inside the virtual desktop. */
static BOOL virtual_desktop_cursor_suspended;

/* Last pointer position in guest coordinates, used to validate that a
 * cursor publisher still owns the window under the pointer. */
static POINT last_virtual_desktop_cursor_pos;

/* The capture owner's state wins over the state published by other
 * processes, until the capture is released. */
static BOOL capture_anchor_valid;
static unsigned int capture_anchor_cursor;
static unsigned int capture_anchor_custom_generation;
static BOOL capture_anchor_visible;

static BOOL virtual_desktop_clip_active(void)
{
    RECT guest;
    BOOL valid;

    return macdrv_load_virtual_desktop_clip(&guest, &valid) && valid;
}

void macdrv_apply_virtual_desktop_cursor(void)
{
    unsigned int id = 0, capture = VD_CURSOR_CAPTURE_NONE, custom_generation = 0, owner_pid = 0;
    BOOL visible = TRUE, hidden, custom, failed_same;
    CFStringRef name = NULL;
    BYTE *pixels = NULL;
    UINT width, height;
    INT hot_x, hot_y;

    TRACE("apply virtual desktop cursor: host %u suspended %u\n",
          macdrv_is_virtual_desktop_host(), virtual_desktop_cursor_suspended);
    if (!macdrv_is_virtual_desktop_host()) return;
    if (virtual_desktop_cursor_suspended) return;
    macdrv_load_virtual_desktop_cursor(&id, &visible, &capture, &custom_generation, &owner_pid);

    /* A process which no longer owns the window under the pointer may still
     * have messages in flight which publish its old cursor (typically the
     * resize cursor of a window which was just resized).  Ignoring those
     * stale publishes is what lets the cursor follow the window under the
     * pointer again; the current owner publishes its own state. */
    if (owner_pid)
    {
        HWND hit = NtUserWindowFromPoint(last_virtual_desktop_cursor_pos.x,
                                         last_virtual_desktop_cursor_pos.y);
        DWORD hit_pid = 0;

        if (hit) NtUserGetWindowThread(hit, &hit_pid);
        if (hit_pid && hit_pid != owner_pid)
        {
            TRACE("ignoring stale cursor state from process %u, window %p under pointer is owned by %u\n",
                  owner_pid, hit, hit_pid);
            return;
        }
    }

    if (capture == VD_CURSOR_CAPTURE_HELD)
    {
        capture_anchor_valid = TRUE;
        capture_anchor_cursor = id;
        capture_anchor_custom_generation = custom_generation;
        capture_anchor_visible = visible;
    }
    else if (capture == VD_CURSOR_CAPTURE_RELEASED)
        capture_anchor_valid = FALSE;
    else if (capture_anchor_valid)
    {
        id = capture_anchor_cursor;
        custom_generation = capture_anchor_custom_generation;
        visible = capture_anchor_visible;
    }

    /* A hidden state published by a process which has since exited would
     * otherwise leave the system cursor hidden forever.  The desktop-wide
     * cursor count is reset when that process's queue goes away, so use it
     * as the authority for whether hiding is still in effect. */
    if (!visible && virtual_desktop_cursor_hidden_is_stale(owner_pid))
    {
        TRACE("ignoring stale hidden cursor state owned by process %u\n", owner_pid);
        visible = TRUE;
        capture_anchor_valid = FALSE;
        macdrv_publish_virtual_desktop_cursor(0, TRUE, VD_CURSOR_CAPTURE_NONE, 0);
    }

    custom = (id == VD_CURSOR_ID_CUSTOM);

    /* Forgetting the applied cursor while it was hidden loses the custom
     * image; force a re-apply as soon as the clip is released. */
    {
        static BOOL clip_was_active;
        BOOL clip_active = virtual_desktop_clip_active();

        if (clip_was_active && !clip_active)
        {
            applied_virtual_desktop_cursor = ~0u;
            applied_virtual_desktop_custom_generation = 0;
            failed_virtual_desktop_custom_generation = 0;
        }
        clip_was_active = clip_active;
    }

    /* A locked (clipped) cursor is normally a hidden cursor as well.  Keep
     * it hidden for as long as the clip is in effect; releasing the clip
     * re-evaluates the published visibility. */
    /* Games commonly call ShowCursor(FALSE) together with ClipCursor and
     * then rely on the custom cursor published through SetCursor.  While the
     * clip is active a valid custom cursor therefore stays visible even if
     * the publish reports visible 0; without a custom cursor the normal
     * hide/show state is respected. */
    hidden = !visible;
    TRACE("applying virtual desktop cursor id %u custom %u visible %u capture %u clip %u hidden %u\n",
          id, custom_generation, visible, capture, virtual_desktop_clip_active(), hidden);

    if (hidden)
    {
        if (!applied_virtual_desktop_cursor_hidden &&
            set_app_cursor_hidden(TRUE))
            applied_virtual_desktop_cursor_hidden = TRUE;
        applied_virtual_desktop_cursor = ~0u;
        applied_virtual_desktop_custom_generation = 0;
        failed_virtual_desktop_custom_generation = 0;
        return;
    }

    /* A custom cursor which was already found to be invalid must not be
     * retried for every message; its bitmap is not going to appear. */
    failed_same = custom && custom_generation &&
                  custom_generation == failed_virtual_desktop_custom_generation &&
                  !applied_virtual_desktop_cursor_hidden;
    if (failed_same) return;

    if (!(applied_virtual_desktop_cursor_hidden ||
          id != applied_virtual_desktop_cursor ||
          (custom && custom_generation != applied_virtual_desktop_custom_generation)))
        return;

    /* Unhide before applying the cursor image so the NSCursor hide/unhide
     * count stays paired and the image is current when it becomes visible. */
    if (applied_virtual_desktop_cursor_hidden) set_app_cursor_hidden(FALSE);

    if (custom && load_virtual_desktop_custom_cursor(custom_generation, &pixels, &width,
                                                     &height, &hot_x, &hot_y))
    {
        TRACE("applying custom virtual desktop cursor %ux%u hot %d,%d generation %u\n",
              width, height, hot_x, hot_y, custom_generation);
        macdrv_set_virtual_desktop_cursor(NULL, pixels, width, height, hot_x, hot_y);
        dump_vd_custom_cursor(pixels, width, height, custom_generation);
        free(pixels);
        applied_virtual_desktop_cursor = id;
        applied_virtual_desktop_custom_generation = custom_generation;
        failed_virtual_desktop_custom_generation = 0;
    }
    else
    {
        BOOL valid = FALSE;

        if (custom)
            WARN("invalid custom cursor generation %u, falling back to arrow\n", custom_generation);
        else if (id && id <= ARRAY_SIZE(cocoa_cursor_names))
        {
            name = cocoa_cursor_names[id - 1];
            valid = TRUE;
        }
        else
            WARN("unknown cursor id %u, falling back to arrow\n", id);

        if (!valid) name = CFSTR("arrowCursor");
        macdrv_set_virtual_desktop_cursor(name, NULL, 0, 0, 0, 0);
        applied_virtual_desktop_cursor = valid ? id : 0;
        applied_virtual_desktop_custom_generation = 0;
        failed_virtual_desktop_custom_generation = custom ? custom_generation : 0;
    }
    applied_virtual_desktop_cursor_hidden = FALSE;
}

/***********************************************************************
 *              macdrv_reset_virtual_desktop_cursor
 *
 * Restore the visible system cursor when the virtual desktop window goes
 * away.  Without this, a process which hid the cursor and then exits
 * would leave the display cursor hidden.
 */
void macdrv_reset_virtual_desktop_cursor(void)
{
    /* Unhide unconditionally: the controller owns the real NSCursor hide
     * count, while app_cursor_hidden is only a local mirror which may have
     * been left set by an earlier attempt.  This guarantees that a desktop
     * window going away can never leave the system cursor hidden. */
    macdrv_reset_app_cursor_hidden();
    app_cursor_hidden = FALSE;
    macdrv_set_virtual_desktop_cursor(CFSTR("arrowCursor"), NULL, 0, 0, 0, 0);
    applied_virtual_desktop_cursor_hidden = FALSE;
    applied_virtual_desktop_cursor = ~0u;
    applied_virtual_desktop_custom_generation = 0;
    failed_virtual_desktop_custom_generation = 0;
    capture_anchor_valid = FALSE;
    capture_anchor_custom_generation = 0;
    virtual_desktop_cursor_suspended = FALSE;
}

/***********************************************************************
 *              macdrv_suspend_virtual_desktop_cursor
 *
 * The desktop application lost activation.  Show the system cursor for the
 * other applications; macdrv_resume_virtual_desktop_cursor() re-applies the
 * game's state when the virtual desktop becomes active again.
 */
void macdrv_suspend_virtual_desktop_cursor(void)
{
    if (!macdrv_is_virtual_desktop_host()) return;

    virtual_desktop_cursor_suspended = TRUE;
    macdrv_reset_app_cursor_hidden();
    app_cursor_hidden = FALSE;
    applied_virtual_desktop_cursor_hidden = FALSE;
    applied_virtual_desktop_cursor = ~0u;
    applied_virtual_desktop_custom_generation = 0;
    failed_virtual_desktop_custom_generation = 0;
    TRACE("suspended\n");
}

void macdrv_resume_virtual_desktop_cursor(void)
{
    if (!macdrv_is_virtual_desktop_host()) return;

    virtual_desktop_cursor_suspended = FALSE;
    TRACE("resumed\n");
    macdrv_apply_virtual_desktop_cursor();
}


/***********************************************************************
 *              macdrv_mouse_button
 *
 * Handler for MOUSE_BUTTON events.
 */
void macdrv_mouse_button(HWND hwnd, const macdrv_event *event)
{
    UINT flags = 0;
    WORD data = 0;

    last_virtual_desktop_cursor_pos.x = event->mouse_button.x;
    last_virtual_desktop_cursor_pos.y = event->mouse_button.y;
    if (hwnd == NtUserGetDesktopWindow()) macdrv_apply_virtual_desktop_cursor();

    /* The button position is a content-view point already mapped to guest
     * desktop coordinates by -winePointFromScreenPoint:inWindow:, i.e. the
     * virtual desktop content scale has been undone there.  Do not apply it
     * again here. */
    TRACE("win %p button %d %s at (%d,%d) time %lu (%lu ticks ago)\n", hwnd, event->mouse_button.button,
          (event->mouse_button.pressed ? "pressed" : "released"),
          event->mouse_button.x, event->mouse_button.y,
          event->mouse_button.time_ms, (NtGetTickCount() - event->mouse_button.time_ms));

    /* Virtual desktop child windows have no Cocoa frame, hence no title
     * bar to grab.  Alt(Option)+drag anywhere on a child window is the
     * window manager gesture to move it.  The desktop process performs the
     * move directly (it can move windows of other processes), so the child
     * application doesn't see the gesture as a click. */
    if (event->mouse_button.pressed && event->mouse_button.button == 0 &&
        (event->mouse_button.modifiers & (1u << 19)) &&
        (hwnd == NtUserGetDesktopWindow()) && macdrv_is_virtual_desktop())
    {
        HWND target = get_virtual_desktop_target(hwnd, MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE,
                                                 event->mouse_button.x, event->mouse_button.y);
        if (target && target != hwnd && macdrv_is_virtual_desktop_child(target))
        {
            TRACE("alternate-drag: starting move of %p at %d,%d\n", target,
                  event->mouse_button.x, event->mouse_button.y);
            NtUserGetWindowRect(target, &move_rect, NtUserGetWinMonitorDpi(target, MDT_DEFAULT));
            move_start.x = event->mouse_button.x;
            move_start.y = event->mouse_button.y;
            move_target = target;
            last_virtual_desktop_target = target;
            return;
        }
    }
    if (move_target && !event->mouse_button.pressed && event->mouse_button.button == 0)
    {
        move_target = 0;
        return;
    }

    if (event->mouse_button.pressed)
    {
        switch (event->mouse_button.button)
        {
        case 0: flags |= MOUSEEVENTF_LEFTDOWN; break;
        case 1: flags |= MOUSEEVENTF_RIGHTDOWN; break;
        case 2: flags |= MOUSEEVENTF_MIDDLEDOWN; break;
        default:
            flags |= MOUSEEVENTF_XDOWN;
            data = 1 << (event->mouse_button.button - 3);
            break;
        }
    }
    else
    {
        switch (event->mouse_button.button)
        {
        case 0: flags |= MOUSEEVENTF_LEFTUP; break;
        case 1: flags |= MOUSEEVENTF_RIGHTUP; break;
        case 2: flags |= MOUSEEVENTF_MIDDLEUP; break;
        default:
            flags |= MOUSEEVENTF_XUP;
            data = 1 << (event->mouse_button.button - 3);
            break;
        }
    }

    send_mouse_input(hwnd, event->window, flags | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_MOVE,
                     event->mouse_button.x, event->mouse_button.y,
                     data, FALSE, event->mouse_button.time_ms);
}


/***********************************************************************
 *              macdrv_mouse_moved
 *
 * Handler for MOUSE_MOVED_RELATIVE and MOUSE_MOVED_ABSOLUTE events.
 */
void macdrv_mouse_moved(HWND hwnd, const macdrv_event *event)
{
    UINT flags = MOUSEEVENTF_MOVE;
    int x = event->mouse_moved.x, y = event->mouse_moved.y;

    if (event->type == MOUSE_MOVED_ABSOLUTE)
    {
        last_virtual_desktop_cursor_pos.x = x;
        last_virtual_desktop_cursor_pos.y = y;
    }

    if (hwnd == NtUserGetDesktopWindow()) macdrv_apply_virtual_desktop_cursor();

    /* Absolute events are already in guest desktop coordinates: the Cocoa
     * side converted the content-view point through the virtual desktop
     * content scale in -winePointFromScreenPoint:inWindow:.  Relative events
     * carry raw Cocoa deltas (times the Retina factor), so the per-event
     * scale must be undone here before either the normal input path or the
     * window-move gesture consumes them.  The event may be addressed to the
     * desktop window or, once routed, to a virtual desktop child window, so
     * both count as virtual desktop events; the division is done exactly
     * once and never for absolute events. */
    if (event->type == MOUSE_MOVED_RELATIVE && macdrv_is_virtual_desktop() &&
        (hwnd == NtUserGetDesktopWindow() || macdrv_is_virtual_desktop_child(hwnd)))
    {
        double scale = macdrv_get_virtual_desktop_scale();

        if (scale > 0.001 && scale != 1.0)
        {
            x = x / scale;
            y = y / scale;
        }
    }

    if (move_target && event->mouse_moved.drag)
    {
        int mx = move_rect.left + x - move_start.x;
        int my = move_rect.top + y - move_start.y;
        NtUserSetWindowPos(move_target, 0, mx, my, 0, 0,
                           SWP_NOZORDER | SWP_NOSIZE | SWP_NOACTIVATE);
        return;
    }

    TRACE("win %p/%p %s (%d,%d) drag %d time %lu (%lu ticks ago)\n", hwnd, event->window,
          (event->type == MOUSE_MOVED_RELATIVE) ? "relative" : "absolute",
          event->mouse_moved.x, event->mouse_moved.y, event->mouse_moved.drag,
          event->mouse_moved.time_ms, (NtGetTickCount() - event->mouse_moved.time_ms));

    if (event->type == MOUSE_MOVED_ABSOLUTE)
        flags |= MOUSEEVENTF_ABSOLUTE;

    send_mouse_input(hwnd, event->window, flags, x, y,
                     0, event->mouse_moved.drag, event->mouse_moved.time_ms);
}


/***********************************************************************
 *              macdrv_mouse_scroll
 *
 * Handler for MOUSE_SCROLL events.
 */
void macdrv_mouse_scroll(HWND hwnd, const macdrv_event *event)
{
    if (hwnd == NtUserGetDesktopWindow()) macdrv_apply_virtual_desktop_cursor();

    TRACE("win %p/%p scroll (%d,%d) at (%d,%d) time %lu (%lu ticks ago)\n", hwnd,
          event->window, event->mouse_scroll.x_scroll, event->mouse_scroll.y_scroll,
          event->mouse_scroll.x, event->mouse_scroll.y,
          event->mouse_scroll.time_ms, (NtGetTickCount() - event->mouse_scroll.time_ms));

    if (event->mouse_scroll.y_scroll)
        send_mouse_input(hwnd, event->window, MOUSEEVENTF_WHEEL | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_MOVE,
                         event->mouse_scroll.x, event->mouse_scroll.y,
                         event->mouse_scroll.y_scroll, FALSE, event->mouse_scroll.time_ms);
    if (event->mouse_scroll.x_scroll)
        send_mouse_input(hwnd, event->window, MOUSEEVENTF_HWHEEL | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_MOVE,
                         event->mouse_scroll.x, event->mouse_scroll.y,
                         event->mouse_scroll.x_scroll, FALSE, event->mouse_scroll.time_ms);
}


/***********************************************************************
 *              macdrv_release_capture
 *
 * Handler for RELEASE_CAPTURE events.
 */
void macdrv_release_capture(HWND hwnd, const macdrv_event *event)
{
    struct macdrv_thread_data *thread_data = macdrv_thread_data();
    HWND capture = get_capture();
    HWND capture_top = NtUserGetAncestor(capture, GA_ROOT);

    TRACE("win %p/%p thread_data->capture_window %p GetCapture() %p in %p\n", hwnd,
          event->window, thread_data->capture_window, capture, capture_top);

    if (event->window == thread_data->capture_window && hwnd == capture_top)
    {
        NtUserReleaseCapture();
        if (!NtUserPostMessage(capture, WM_CANCELMODE, 0, 0))
            WARN("failed to post WM_CANCELMODE; error 0x%08x\n", RtlGetLastWin32Error());
    }
}
