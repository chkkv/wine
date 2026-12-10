/*
 * Count pixels of a given color in a PNG/JPEG screenshot.
 *
 * Used by the virtual desktop D3D11 case to prove that the clear color of
 * the D3D11 fixture actually reached the desktop window, instead of relying
 * on a human looking at the screenshot.
 *
 * Usage: pngstats <file> [r g b tolerance]
 * Default color is opaque magenta (255, 0, 255) with tolerance 40.
 *
 * Prints:
 *   pngstats width=W height=H total=N nonblack=N match=N x0=.. y0=.. x1=.. y1=..
 *
 * Build (host tool, not a Wine program):
 *   clang -framework ImageIO -framework CoreGraphics -framework Foundation \
 *       tests/virtual-desktop/tools/pngstats.c -o tests/virtual-desktop/build/pngstats
 */
#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv)
{
    const char *path;
    int want_r = 255, want_g = 0, want_b = 255, tolerance = 40;
    CGImageSourceRef source;
    CGImageRef image;
    CGColorSpaceRef colorspace;
    CGContextRef context;
    unsigned char *pixels;
    size_t width, height, stride, x, y;
    unsigned long total, nonblack = 0, match = 0;
    int min_x = -1, min_y = -1, max_x = -1, max_y = -1;

    if (argc < 2)
    {
        fprintf(stderr, "usage: %s <image> [r g b tolerance]\n", argv[0]);
        return 2;
    }
    path = argv[1];
    if (argc >= 5)
    {
        want_r = atoi(argv[2]);
        want_g = atoi(argv[3]);
        want_b = atoi(argv[4]);
    }
    if (argc >= 6) tolerance = atoi(argv[5]);

    source = CGImageSourceCreateWithURL(CFURLCreateFromFileSystemRepresentation(NULL,
            (const UInt8 *)path, strlen(path), false), NULL);
    if (!source)
    {
        fprintf(stderr, "pngstats: cannot open %s\n", path);
        return 1;
    }
    image = CGImageSourceCreateImageAtIndex(source, 0, NULL);
    if (!image)
    {
        fprintf(stderr, "pngstats: cannot decode %s\n", path);
        CFRelease(source);
        return 1;
    }

    width = CGImageGetWidth(image);
    height = CGImageGetHeight(image);
    stride = width * 4;
    colorspace = CGColorSpaceCreateDeviceRGB();
    if (!(pixels = calloc(height, stride)))
    {
        fprintf(stderr, "pngstats: out of memory\n");
        return 1;
    }
    context = CGBitmapContextCreate(pixels, width, height, 8, stride, colorspace,
                                    kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    if (!context)
    {
        fprintf(stderr, "pngstats: cannot create bitmap context\n");
        return 1;
    }
    CGContextDrawImage(context, CGRectMake(0, 0, width, height), image);

    total = (unsigned long)width * (unsigned long)height;
    for (y = 0; y < height; y++)
    {
        const unsigned char *row = pixels + y * stride;
        for (x = 0; x < width; x++)
        {
            int r = row[x * 4 + 0], g = row[x * 4 + 1], b = row[x * 4 + 2];

            if (r + g + b > 30) nonblack++;
            if (abs(r - want_r) <= tolerance && abs(g - want_g) <= tolerance &&
                abs(b - want_b) <= tolerance)
            {
                match++;
                if (min_x < 0 || (int)x < min_x) min_x = (int)x;
                if (min_y < 0 || (int)y < min_y) min_y = (int)y;
                if ((int)x > max_x) max_x = (int)x;
                if ((int)y > max_y) max_y = (int)y;
            }
        }
    }

    printf("pngstats width=%zu height=%zu total=%lu nonblack=%lu match=%lu "
           "x0=%d y0=%d x1=%d y1=%d\n",
           width, height, total, nonblack, match, min_x, min_y, max_x, max_y);

    CGContextRelease(context);
    CGColorSpaceRelease(colorspace);
    free(pixels);
    CGImageRelease(image);
    CFRelease(source);
    return 0;
}
