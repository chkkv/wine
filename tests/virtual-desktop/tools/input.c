#include <ApplicationServices/ApplicationServices.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <math.h>

static void post(CGEventType type, CGPoint p, CGMouseButton button, int click_state, int flags)
{
    CGEventRef e = CGEventCreateMouseEvent(NULL, type, p, button);
    if (click_state) CGEventSetIntegerValueField(e, kCGMouseEventClickState, click_state);
    CGEventSetFlags(e, flags);
    CGEventPost(kCGHIDEventTap, e);
    CFRelease(e);
}

int main(int argc, char **argv)
{
    if (argc >= 4 && !strcmp(argv[1], "move")) {
        CGPoint p = CGPointMake(atof(argv[2]), atof(argv[3]));
        post(kCGEventMouseMoved, p, kCGMouseButtonLeft, 0, 0);
    } else if (argc >= 4 && !strcmp(argv[1], "click")) {
        CGPoint p = CGPointMake(atof(argv[2]), atof(argv[3]));
        post(kCGEventLeftMouseDown, p, kCGMouseButtonLeft, 1, 0);
        usleep(60000);
        post(kCGEventLeftMouseUp, p, kCGMouseButtonLeft, 1, 0);
    } else if (argc >= 4 && !strcmp(argv[1], "rightclick")) {
        CGPoint p = CGPointMake(atof(argv[2]), atof(argv[3]));
        post(kCGEventRightMouseDown, p, kCGMouseButtonRight, 1, 0);
        usleep(60000);
        post(kCGEventRightMouseUp, p, kCGMouseButtonRight, 1, 0);
    } else if (argc >= 4 && !strcmp(argv[1], "doubleclick")) {
        CGPoint p = CGPointMake(atof(argv[2]), atof(argv[3]));
        post(kCGEventLeftMouseDown, p, kCGMouseButtonLeft, 1, 0); usleep(40000);
        post(kCGEventLeftMouseUp, p, kCGMouseButtonLeft, 1, 0); usleep(40000);
        post(kCGEventLeftMouseDown, p, kCGMouseButtonLeft, 2, 0); usleep(40000);
        post(kCGEventLeftMouseUp, p, kCGMouseButtonLeft, 2, 0);
    } else if (argc >= 6 && !strcmp(argv[1], "altdrag")) {
        CGPoint a = CGPointMake(atof(argv[2]), atof(argv[3]));
        CGPoint b = CGPointMake(atof(argv[4]), atof(argv[5]));
        int steps = argc >= 7 ? atoi(argv[6]) : 20, i;
        CGEventFlags f = kCGEventFlagMaskAlternate;
        post(kCGEventMouseMoved, a, kCGMouseButtonLeft, 0, f);
        usleep(50000);
        post(kCGEventLeftMouseDown, a, kCGMouseButtonLeft, 1, f);
        usleep(80000);
        for (i = 1; i <= steps; i++) {
            CGPoint p = CGPointMake(a.x + (b.x-a.x)*i/steps, a.y + (b.y-a.y)*i/steps);
            post(kCGEventLeftMouseDragged, p, kCGMouseButtonLeft, 1, f);
            usleep(15000);
        }
        post(kCGEventLeftMouseUp, b, kCGMouseButtonLeft, 1, f);
    } else if (argc >= 6 && !strcmp(argv[1], "drag")) {
        CGPoint a = CGPointMake(atof(argv[2]), atof(argv[3]));
        CGPoint b = CGPointMake(atof(argv[4]), atof(argv[5]));
        int steps = argc >= 7 ? atoi(argv[6]) : 20, i;
        post(kCGEventMouseMoved, a, kCGMouseButtonLeft, 0, 0);
        usleep(50000);
        post(kCGEventLeftMouseDown, a, kCGMouseButtonLeft, 1, 0);
        usleep(80000);
        for (i = 1; i <= steps; i++) {
            CGPoint p = CGPointMake(a.x + (b.x-a.x)*i/steps, a.y + (b.y-a.y)*i/steps);
            post(kCGEventLeftMouseDragged, p, kCGMouseButtonLeft, 1, 0);
            usleep(15000);
        }
        post(kCGEventLeftMouseUp, b, kCGMouseButtonLeft, 1, 0);
    } else if (argc >= 5 && !strcmp(argv[1], "scroll")) {
        CGPoint p = CGPointMake(atof(argv[2]), atof(argv[3]));
        int amount = atoi(argv[4]), i;
        post(kCGEventMouseMoved, p, kCGMouseButtonLeft, 0, 0);
        usleep(50000);
        for (i = 0; i < abs(amount); i++) {
            CGEventRef e = CGEventCreateScrollWheelEvent(NULL, kCGScrollEventUnitLine, 1, amount > 0 ? 1 : -1);
            CGEventSetLocation(e, p);
            CGEventPost(kCGHIDEventTap, e);
            CFRelease(e);
            usleep(20000);
        }
    } else if (argc >= 3 && !strcmp(argv[1], "type")) {
        UniChar buf[256];
        CFIndex n = 0;
        const char *s;
        for (s = argv[2]; *s && n < 255; s++) buf[n++] = (UniChar)*s;
        CGEventRef e = CGEventCreateKeyboardEvent(NULL, 0, true);
        CGEventKeyboardSetUnicodeString(e, n, buf);
        CGEventPost(kCGHIDEventTap, e); CFRelease(e); usleep(50000);
        e = CGEventCreateKeyboardEvent(NULL, 0, false);
        CGEventPost(kCGHIDEventTap, e); CFRelease(e);
    } else if (argc >= 2 && !strcmp(argv[1], "pos")) {
        CGEventRef q = CGEventCreate(NULL);
        CGPoint cur = CGEventGetLocation(q);
        CFRelease(q);
        printf("%g %g\n", cur.x, cur.y);
    } else {
        fprintf(stderr, "usage: input click|rightclick|doubleclick|drag|scroll|type|pos ...\n");
        return 2;
    }
    return 0;
}
