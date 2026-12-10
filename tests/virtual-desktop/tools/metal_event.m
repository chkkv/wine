/*
 * Probe whether the host can create MTLSharedEvent objects.
 *
 * DXMT needs `-[MTLDevice newSharedEvent]` for every command buffer.  On
 * macOS the IOSurface shared-event pool is system wide (65535 slots); when it
 * is exhausted, newSharedEvent returns nil for every process and DXMT aborts
 * in encodeSignalEvent:.  This is an environmental condition, not a Wine
 * failure, so the VT d3d11_clear_dxmt test records SKIP instead of FAIL.
 *
 * Exit status: 0 = event created, 1 = newSharedEvent returned nil,
 * 2 = no Metal device.
 *
 * Build (host tool, not a Wine program):
 *   clang -fobjc-arc -framework Metal -framework Foundation \
 *       tests/virtual-desktop/tools/metal_event.m -o tests/virtual-desktop/build/metal_event
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>

int main(void)
{
    @autoreleasepool
    {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        id<MTLSharedEvent> event;

        if (!device)
        {
            printf("metal_event device=nil newSharedEvent=nil\n");
            return 2;
        }
        event = [device newSharedEvent];
        printf("metal_event device=%p newSharedEvent=%p\n", device, event);
        return event ? 0 : 1;
    }
}
