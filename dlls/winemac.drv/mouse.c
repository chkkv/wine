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
#include "wine/server.h"

WINE_DEFAULT_DEBUG_CHANNEL(cursor);


static pthread_mutex_t cursor_cache_mutex = PTHREAD_MUTEX_INITIALIZER;
static CFMutableDictionaryRef cursor_cache;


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
    TRACE("cursor %p\n", cursor);

    pthread_mutex_lock(&cursor_cache_mutex);
    if (cursor_cache)
        CFDictionaryRemoveValue(cursor_cache, cursor);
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
        unsigned int id = 0, capture;
        BOOL visible = TRUE;

        macdrv_load_virtual_desktop_cursor(&id, &visible, &capture);
        macdrv_publish_virtual_desktop_cursor(id, visible,
            hwnd ? VD_CURSOR_CAPTURE_HELD : VD_CURSOR_CAPTURE_RELEASED);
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
        unsigned int i, id = 0;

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
        }

        if (macdrv_is_virtual_desktop())
        {
            /* Only the desktop process owns the Cocoa window and may change
             * the display cursor.  Everybody else (including the desktop
             * process itself) only publishes the desired state; the desktop
             * process applies it from its own message loop, so there is a
             * single owner of the NSCursor hide/unhide count. */
            macdrv_publish_virtual_desktop_cursor(id, cursor != NULL, current_capture_state());
            TRACE("published virtual desktop cursor id %u visible %u\n", id, cursor != NULL);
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
void macdrv_ShowCursor(BOOL visible)
{
    unsigned int id, capture;
    BOOL shown;

    if (!macdrv_is_virtual_desktop()) return;

    shown = visible && NtUserGetCursor() != 0;
    id = macdrv_get_virtual_desktop_cursor_id();
    capture = current_capture_state();
    TRACE("show_cursor visible %u cursor %p -> id %u shown %u capture %u\n",
          visible, NtUserGetCursor(), id, shown, capture);
    macdrv_publish_virtual_desktop_cursor(id, shown, capture);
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

/* The capture owner's state wins over the state published by other
 * processes, until the capture is released. */
static BOOL capture_anchor_valid;
static unsigned int capture_anchor_cursor;
static BOOL capture_anchor_visible;

static BOOL virtual_desktop_clip_active(void)
{
    RECT guest;
    BOOL valid;

    return macdrv_load_virtual_desktop_clip(&guest, &valid) && valid;
}

void macdrv_apply_virtual_desktop_cursor(void)
{
    unsigned int id = 0, capture = VD_CURSOR_CAPTURE_NONE;
    BOOL visible = TRUE, hidden;
    CFStringRef name;

    if (!macdrv_is_virtual_desktop_host()) return;
    if (virtual_desktop_cursor_suspended) return;
    macdrv_load_virtual_desktop_cursor(&id, &visible, &capture);

    if (capture == VD_CURSOR_CAPTURE_HELD)
    {
        capture_anchor_valid = TRUE;
        capture_anchor_cursor = id;
        capture_anchor_visible = visible;
    }
    else if (capture == VD_CURSOR_CAPTURE_RELEASED)
        capture_anchor_valid = FALSE;
    else if (capture_anchor_valid)
    {
        id = capture_anchor_cursor;
        visible = capture_anchor_visible;
    }

    /* A locked (clipped) cursor is normally a hidden cursor as well.  Keep
     * it hidden for as long as the clip is in effect; releasing the clip
     * re-evaluates the published visibility. */
    hidden = !visible || virtual_desktop_clip_active();
    TRACE("applying virtual desktop cursor id %u (%s) visible %u capture %u clip %u hidden %u\n",
          id, debugstr_cf((id && id <= ARRAY_SIZE(cocoa_cursor_names)) ? cocoa_cursor_names[id - 1] : CFSTR("arrowCursor")),
          visible, capture, virtual_desktop_clip_active(), hidden);

    if (hidden)
    {
        if (!applied_virtual_desktop_cursor_hidden &&
            set_app_cursor_hidden(TRUE))
            applied_virtual_desktop_cursor_hidden = TRUE;
        applied_virtual_desktop_cursor = ~0u;
    }
    else if (applied_virtual_desktop_cursor_hidden || id != applied_virtual_desktop_cursor)
    {
        name = (id && id <= ARRAY_SIZE(cocoa_cursor_names)) ? cocoa_cursor_names[id - 1] : CFSTR("arrowCursor");
        if (applied_virtual_desktop_cursor_hidden) set_app_cursor_hidden(FALSE);
        macdrv_set_cursor(name, NULL);
        applied_virtual_desktop_cursor = id;
        applied_virtual_desktop_cursor_hidden = FALSE;
    }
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
    if (app_cursor_hidden) set_app_cursor_hidden(FALSE);
    if (applied_virtual_desktop_cursor_hidden)
        macdrv_set_cursor(CFSTR("arrowCursor"), NULL);
    applied_virtual_desktop_cursor_hidden = FALSE;
    applied_virtual_desktop_cursor = ~0u;
    capture_anchor_valid = FALSE;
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
    if (app_cursor_hidden) set_app_cursor_hidden(FALSE);
    applied_virtual_desktop_cursor_hidden = FALSE;
    applied_virtual_desktop_cursor = ~0u;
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
