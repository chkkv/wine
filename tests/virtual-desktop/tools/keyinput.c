/*
 * Host-side keyboard driver for the virtual desktop keyboard tests.
 *
 * Posts real macOS keyboard events with CGEvent so the winemac keyboard
 * path (keyboard layout mapping, modifier tracking, server routing) is
 * exercised end to end.  Synthesised Unicode strings are not used for
 * typing because winemac derives the Win32 key from the physical key code;
 * instead ASCII text is translated to the corresponding US key codes.
 *
 *   keyinput type "Hello, world!"
 *   keyinput key <keycode> down|up
 *   keyinput combo ctrl+a
 *   keyinput combo shift+tab
 *   keyinput combo alt+tab --pid <pid>
 *   keyinput move X Y | click X Y | pos
 *
 * "alt" is the Mac Command key, which the winemac driver maps to VK_LMENU
 * (the Windows Alt key).  --pid uses CGEventPostToPid, avoiding the system
 * application switcher for Command-Tab tests.
 */
#include <ApplicationServices/ApplicationServices.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum
{
    KC_A = 0, KC_S = 1, KC_D = 2, KC_F = 3, KC_H = 4, KC_G = 5,
    KC_Z = 6, KC_X = 7, KC_C = 8, KC_V = 9, KC_B = 11, KC_Q = 12,
    KC_W = 13, KC_E = 14, KC_R = 15, KC_Y = 16, KC_T = 17,
    KC_1 = 18, KC_2 = 19, KC_3 = 20, KC_4 = 21, KC_6 = 22, KC_5 = 23,
    KC_EQUAL = 24, KC_9 = 25, KC_7 = 26, KC_MINUS = 27, KC_8 = 28,
    KC_0 = 29, KC_RBRACKET = 30, KC_O = 31, KC_U = 32, KC_LBRACKET = 33,
    KC_I = 34, KC_P = 35, KC_RETURN = 36, KC_L = 37, KC_J = 38,
    KC_QUOTE = 39, KC_K = 40, KC_SEMICOLON = 41, KC_BACKSLASH = 42,
    KC_COMMA = 43, KC_SLASH = 44, KC_N = 45, KC_M = 46, KC_PERIOD = 47,
    KC_TAB = 48, KC_SPACE = 49, KC_GRAVE = 50, KC_DELETE = 51,
    KC_ESCAPE = 53, KC_COMMAND = 55, KC_SHIFT = 56, KC_OPTION = 58,
    KC_CONTROL = 59,
};

static pid_t target_pid;

static void post(CGEventRef event, int flags)
{
    CGEventSetFlags(event, (CGEventFlags)flags);
    if (target_pid)
        CGEventPostToPid(target_pid, event);
    else
        CGEventPost(kCGHIDEventTap, event);
}

static void key_event(unsigned int keycode, int down, int flags)
{
    CGEventRef event = CGEventCreateKeyboardEvent(NULL, (CGKeyCode)keycode, down);
    post(event, flags);
    CFRelease(event);
    usleep(20000);
}

static int named_modifier(const char *name)
{
    if (!strcmp(name, "ctrl") || !strcmp(name, "control")) return KC_CONTROL;
    if (!strcmp(name, "shift")) return KC_SHIFT;
    if (!strcmp(name, "alt") || !strcmp(name, "cmd") || !strcmp(name, "command"))
        return KC_COMMAND;
    return -1;
}

static int modifier_flag(const char *name)
{
    if (!strcmp(name, "ctrl") || !strcmp(name, "control")) return kCGEventFlagMaskControl;
    if (!strcmp(name, "shift")) return kCGEventFlagMaskShift;
    if (!strcmp(name, "alt") || !strcmp(name, "cmd") || !strcmp(name, "command"))
        return kCGEventFlagMaskCommand;
    return 0;
}

static void parse_mods(const char *spec, int keycodes[8], int *count, int *flags)
{
    char *copy = strdup(spec), *token, *save = NULL;

    *count = 0;
    *flags = 0;
    for (token = strtok_r(copy, "+", &save); token; token = strtok_r(NULL, "+", &save))
    {
        int keycode = named_modifier(token);
        if (keycode < 0)
        {
            fprintf(stderr, "unknown modifier: %s\n", token);
            exit(2);
        }
        keycodes[(*count)++] = keycode;
        *flags |= modifier_flag(token);
    }
    free(copy);
}

/* Translate one ASCII character to a US Mac key code. */
static int char_to_key(char c, int *shift)
{
    *shift = 0;
    if (c >= 'a' && c <= 'z')
    {
        static const int keys[] = {
            KC_A, KC_B, KC_C, KC_D, KC_E, KC_F, KC_G, KC_H, KC_I, KC_J,
            KC_K, KC_L, KC_M, KC_N, KC_O, KC_P, KC_Q, KC_R, KC_S, KC_T,
            KC_U, KC_V, KC_W, KC_X, KC_Y, KC_Z
        };
        return keys[c - 'a'];
    }
    if (c >= 'A' && c <= 'Z')
    {
        int keycode = char_to_key(c - 'A' + 'a', shift);
        *shift = 1;
        return keycode;
    }
    if (c >= '0' && c <= '9')
    {
        static const int keys[] = {
            KC_0, KC_1, KC_2, KC_3, KC_4, KC_5, KC_6, KC_7, KC_8, KC_9
        };
        return keys[c - '0'];
    }
    switch (c)
    {
    case ' ': return KC_SPACE;
    case '\n': case '\r': return KC_RETURN;
    case '\t': return KC_TAB;
    case '\b': return KC_DELETE;
    case '-': return KC_MINUS;
    case '=': return KC_EQUAL;
    case '[': return KC_LBRACKET;
    case ']': return KC_RBRACKET;
    case '\\': return KC_BACKSLASH;
    case ';': return KC_SEMICOLON;
    case '\'': return KC_QUOTE;
    case ',': return KC_COMMA;
    case '.': return KC_PERIOD;
    case '/': return KC_SLASH;
    case '`': return KC_GRAVE;
    case '~': *shift = 1; return KC_GRAVE;
    case '!': *shift = 1; return KC_1;
    case '@': *shift = 1; return KC_2;
    case '#': *shift = 1; return KC_3;
    case '$': *shift = 1; return KC_4;
    case '%': *shift = 1; return KC_5;
    case '^': *shift = 1; return KC_6;
    case '&': *shift = 1; return KC_7;
    case '*': *shift = 1; return KC_8;
    case '(': *shift = 1; return KC_9;
    case ')': *shift = 1; return KC_0;
    case '_': *shift = 1; return KC_MINUS;
    case '+': *shift = 1; return KC_EQUAL;
    case '{': *shift = 1; return KC_LBRACKET;
    case '}': *shift = 1; return KC_RBRACKET;
    case '|': *shift = 1; return KC_BACKSLASH;
    case ':': *shift = 1; return KC_SEMICOLON;
    case '"': *shift = 1; return KC_QUOTE;
    case '<': *shift = 1; return KC_COMMA;
    case '>': *shift = 1; return KC_PERIOD;
    case '?': *shift = 1; return KC_SLASH;
    default:
        fprintf(stderr, "unsupported character: %d\n", (unsigned char)c);
        return -1;
    }
}

static void type_text(const char *text)
{
    const unsigned char *p;

    for (p = (const unsigned char *)text; *p; p++)
    {
        int shift, keycode = char_to_key(*p, &shift);
        if (keycode < 0) continue;
        if (shift) key_event(KC_SHIFT, 1, kCGEventFlagMaskShift);
        key_event(keycode, 1, shift ? kCGEventFlagMaskShift : 0);
        key_event(keycode, 0, shift ? kCGEventFlagMaskShift : 0);
        if (shift) key_event(KC_SHIFT, 0, 0);
    }
}

static void post_mouse(CGEventType type, CGPoint point, CGMouseButton button)
{
    CGEventRef event = CGEventCreateMouseEvent(NULL, type, point, button);
    CGEventPost(kCGHIDEventTap, event);
    CFRelease(event);
}

static void usage(void)
{
    fprintf(stderr,
            "usage: keyinput type TEXT [--pid PID]\n"
            "       keyinput key KEYCODE down|up [flags]\n"
            "       keyinput combo MODS+KEY [--pid PID]\n"
            "       keyinput move X Y | click X Y | pos | ax\n");
    exit(2);
}

int main(int argc, char **argv)
{
    int i, pid_index = 0;

    for (i = 1; i < argc - 1; i++)
        if (!strcmp(argv[i], "--pid"))
        {
            target_pid = (pid_t)atoi(argv[i + 1]);
            pid_index = i;
            for (i += 2; i < argc; i++) argv[i - 2] = argv[i];
            argc -= 2;
            break;
        }

    if (argc >= 2 && !strcmp(argv[1], "type") && argc >= 3)
    {
        type_text(argv[2]);
    }
    else if (argc >= 4 && !strcmp(argv[1], "key"))
    {
        int down = !strcmp(argv[3], "down");
        int flags = argc >= 5 ? atoi(argv[4]) : 0;
        key_event(atoi(argv[2]), down, flags);
    }
    else if (argc >= 3 && !strcmp(argv[1], "combo"))
    {
        char *spec = strdup(argv[2]), *plus = strrchr(spec, '+');
        int keycodes[8], count, flags = 0, keycode;
        int name_len;

        if (!plus)
        {
            fprintf(stderr, "combo needs MODS+KEY\n");
            return 2;
        }
        name_len = plus - spec;
        keycode = atoi(plus + 1);
        if (!keycode)
        {
            /* symbolic key name */
            plus[0] = 0;
            if (!strcmp(plus + 1, "tab")) keycode = KC_TAB;
            else if (!strcmp(plus + 1, "space")) keycode = KC_SPACE;
            else if (!strcmp(plus + 1, "return")) keycode = KC_RETURN;
            else if (!strcmp(plus + 1, "esc")) keycode = KC_ESCAPE;
            else if (strlen(plus + 1) == 1)
            {
                int shift;
                keycode = char_to_key(plus[1], &shift);
                if (shift) flags |= kCGEventFlagMaskShift;
            }
            else
            {
                fprintf(stderr, "unknown key name: %s\n", plus + 1);
                return 2;
            }
            spec[name_len] = 0;
        }
        else
            spec[name_len] = 0;
        parse_mods(spec, keycodes, &count, &flags);
        for (i = 0; i < count; i++) key_event(keycodes[i], 1, flags);
        key_event(keycode, 1, flags);
        key_event(keycode, 0, flags);
        for (i = count - 1; i >= 0; i--) key_event(keycodes[i], 0, 0);
        free(spec);
    }
    else if (argc >= 4 && !strcmp(argv[1], "move"))
    {
        post_mouse(kCGEventMouseMoved, CGPointMake(atof(argv[2]), atof(argv[3])), kCGMouseButtonLeft);
    }
    else if (argc >= 4 && !strcmp(argv[1], "click"))
    {
        CGPoint point = CGPointMake(atof(argv[2]), atof(argv[3]));
        post_mouse(kCGEventLeftMouseDown, point, kCGMouseButtonLeft);
        usleep(60000);
        post_mouse(kCGEventLeftMouseUp, point, kCGMouseButtonLeft);
    }
    else if (argc >= 2 && !strcmp(argv[1], "pos"))
    {
        CGEventRef event = CGEventCreate(NULL);
        CGPoint point = CGEventGetLocation(event);
        CFRelease(event);
        printf("%g %g\n", point.x, point.y);
    }
    else if (argc >= 2 && !strcmp(argv[1], "ax"))
    {
        printf("listen=%d post=%d screen=%d\n", CGPreflightListenEventAccess(),
               CGPreflightPostEventAccess(), CGPreflightScreenCaptureAccess());
    }
    else
        usage();

    (void)pid_index;
    return 0;
}
