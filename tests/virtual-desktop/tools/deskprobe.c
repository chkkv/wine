/*
 * deskprobe - virtual desktop lifecycle probe for the acceptance tests.
 *
 * This program is deliberately small and self contained: the test script uses
 * it to create, enumerate, inspect, resize and close virtual desktops without
 * having to start a second explorer.  It is built as a Windows console
 * program with the Wine tree's winegcc (see README.md).
 *
 * Output is line oriented and meant to be parsed by run.sh, for example:
 *
 *   PROBE desk <name>
 *   PROBE enum_total=3
 *   PROBE create name=vd inherited=0 flags=80000000 size=900x600
 *   PROBE mode ret=0 size=900x600
 *   PROBE present name=vd flags=80000000
 *
 * Exit code is 0 on success, 1 on a probe failure, 2 on bad usage.
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

/* CreateDesktopW() flags, see include/ntuser.h */
#ifndef DF_WINE_VIRTUAL_DESKTOP
#define DF_WINE_VIRTUAL_DESKTOP 0x80000000
#endif
#ifndef DF_WINE_ROOT_DESKTOP
#define DF_WINE_ROOT_DESKTOP 0x40000000
#endif
/* not exported by the public Win32 headers */
#ifndef DESKTOP_ALL_ACCESS
#define DESKTOP_ALL_ACCESS 0x01ff
#endif

static void print_utf8( const WCHAR *str )
{
    char buffer[1024];
    if (!WideCharToMultiByte( CP_UTF8, 0, str, -1, buffer, sizeof(buffer), NULL, NULL ))
        buffer[0] = 0;
    printf( "%s", buffer );
}

static BOOL parse_size( const WCHAR *str, DWORD *width, DWORD *height )
{
    WCHAR *end;

    *width = wcstoul( str, &end, 10 );
    if (end == str || *end != 'x') return FALSE;
    *height = wcstoul( end + 1, &end, 10 );
    return !*end && *width && *height;
}

static BOOL open_desktop( const WCHAR *name, HDESK *desktop )
{
    *desktop = OpenDesktopW( name, 0, FALSE, DESKTOP_ALL_ACCESS );
    return *desktop != NULL;
}

struct enum_ctx
{
    unsigned int count;
};

static BOOL CALLBACK enum_desktop_cb( LPWSTR name, LPARAM lparam )
{
    struct enum_ctx *ctx = (struct enum_ctx *)lparam;

    printf( "PROBE desk " );
    print_utf8( name );
    printf( "\n" );
    ctx->count++;
    return TRUE;
}

static int do_enum(void)
{
    HWINSTA winsta = GetProcessWindowStation();
    struct enum_ctx ctx = {0};

    if (!winsta)
    {
        printf( "PROBE error=no_winstation err=%lu\n", GetLastError() );
        return 1;
    }

    if (!EnumDesktopsW( winsta, enum_desktop_cb, (LPARAM)&ctx ))
    {
        printf( "PROBE error=enum err=%lu\n", GetLastError() );
        return 1;
    }

    printf( "PROBE enum_total=%u\n", ctx.count );
    return 0;
}

static int do_present( const WCHAR *name )
{
    HDESK desktop;
    USEROBJECTFLAGS flags = {0};

    if (!open_desktop( name, &desktop ))
    {
        printf( "PROBE present name=" );
        print_utf8( name );
        printf( " present=0 err=%lu\n", GetLastError() );
        return 0;
    }

    GetUserObjectInformationW( desktop, UOI_FLAGS, &flags, sizeof(flags), NULL );
    printf( "PROBE present name=" );
    print_utf8( name );
    printf( " present=1 flags=%08x\n", (unsigned int)flags.dwFlags );
    CloseDesktop( desktop );
    return 0;
}

static int do_create( const WCHAR *name, DWORD width, DWORD height )
{
    DEVMODEW devmode = {0};
    USEROBJECTFLAGS flags = {0};
    HDESK desktop = NULL, existing = NULL;
    BOOL inherited;
    int result = 0;

    inherited = open_desktop( name, &existing );
    if (existing) CloseDesktop( existing );

    devmode.dmSize = sizeof(devmode);
    devmode.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT;
    devmode.dmPelsWidth = width;
    devmode.dmPelsHeight = height;

    desktop = CreateDesktopW( name, NULL, &devmode, DF_WINE_VIRTUAL_DESKTOP, DESKTOP_ALL_ACCESS, NULL );
    if (!desktop)
    {
        printf( "PROBE error=create name=" );
        print_utf8( name );
        printf( " err=%lu\n", GetLastError() );
        return 1;
    }

    GetUserObjectInformationW( desktop, UOI_FLAGS, &flags, sizeof(flags), NULL );
    printf( "PROBE create name=" );
    print_utf8( name );
    printf( " existed=%u flags=%08x size=%lux%lu\n", inherited, (unsigned int)flags.dwFlags,
            (unsigned long)width, (unsigned long)height );

    if (!CloseDesktop( desktop )) result = 1;
    return result;
}

/* Switch to a desktop and apply a display mode, like explorer /desktop does.
 * This resizes a desktop window that is already owned by another process. */
static int do_apply( const WCHAR *name, DWORD width, DWORD height )
{
    DEVMODEW devmode = {0};
    HDESK desktop;
    LONG ret;

    if (!open_desktop( name, &desktop ))
    {
        printf( "PROBE error=open name=" );
        print_utf8( name );
        printf( " err=%lu\n", GetLastError() );
        return 1;
    }

    if (!SetThreadDesktop( desktop ))
    {
        printf( "PROBE error=set_thread_desktop err=%lu\n", GetLastError() );
        CloseDesktop( desktop );
        return 1;
    }

    devmode.dmSize = sizeof(devmode);
    devmode.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT;
    devmode.dmPelsWidth = width;
    devmode.dmPelsHeight = height;
    ret = ChangeDisplaySettingsExW( NULL, &devmode, NULL, 0, NULL );
    printf( "PROBE apply ret=%ld err=%lu size=%ldx%ld\n", ret, GetLastError(),
            (long)GetSystemMetrics( SM_CXSCREEN ), (long)GetSystemMetrics( SM_CYSCREEN ) );
    return ret == DISP_CHANGE_SUCCESSFUL ? 0 : 1;
}

/* Create a desktop with the root flag, to check that reusing the name with the
 * virtual flag replaces the flags instead of accumulating them. */
static int do_root( const WCHAR *name )
{
    USEROBJECTFLAGS flags = {0};
    HDESK desktop = CreateDesktopW( name, NULL, NULL, DF_WINE_ROOT_DESKTOP, DESKTOP_ALL_ACCESS, NULL );

    if (!desktop)
    {
        printf( "PROBE error=create_root name=" );
        print_utf8( name );
        printf( " err=%lu\n", GetLastError() );
        return 1;
    }

    GetUserObjectInformationW( desktop, UOI_FLAGS, &flags, sizeof(flags), NULL );
    printf( "PROBE root name=" );
    print_utf8( name );
    printf( " flags=%08x\n", (unsigned int)flags.dwFlags );
    CloseDesktop( desktop );
    return 0;
}

/* Create the same name as a root desktop, then reuse it as a virtual desktop:
 * the flags and the size recorded on the object must be replaced, not ORed. */
static int do_reuse( const WCHAR *name, DWORD width, DWORD height )
{
    DEVMODEW devmode = {0};
    USEROBJECTFLAGS before = {0}, after = {0};
    HDESK root, virtual;

    root = CreateDesktopW( name, NULL, NULL, DF_WINE_ROOT_DESKTOP, DESKTOP_ALL_ACCESS, NULL );
    if (!root)
    {
        printf( "PROBE error=create_root name=" );
        print_utf8( name );
        printf( " err=%lu\n", GetLastError() );
        return 1;
    }
    GetUserObjectInformationW( root, UOI_FLAGS, &before, sizeof(before), NULL );

    devmode.dmSize = sizeof(devmode);
    devmode.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT;
    devmode.dmPelsWidth = width;
    devmode.dmPelsHeight = height;
    virtual = CreateDesktopW( name, NULL, &devmode, DF_WINE_VIRTUAL_DESKTOP, DESKTOP_ALL_ACCESS, NULL );
    if (!virtual)
    {
        printf( "PROBE error=reuse name=" );
        print_utf8( name );
        printf( " err=%lu\n", GetLastError() );
        CloseDesktop( root );
        return 1;
    }
    GetUserObjectInformationW( virtual, UOI_FLAGS, &after, sizeof(after), NULL );

    printf( "PROBE reuse name=" );
    print_utf8( name );
    printf( " flags_before=%08x flags_after=%08x size=%lux%lu\n",
            (unsigned int)before.dwFlags, (unsigned int)after.dwFlags,
            (unsigned long)width, (unsigned long)height );
    CloseDesktop( virtual );
    CloseDesktop( root );
    return 0;
}

static int do_size( const WCHAR *name )
{
    HDESK desktop;

    if (!open_desktop( name, &desktop ))
    {
        printf( "PROBE error=open name=" );
        print_utf8( name );
        printf( " err=%lu\n", GetLastError() );
        return 1;
    }

    if (!SetThreadDesktop( desktop ))
    {
        printf( "PROBE error=set_thread_desktop err=%lu\n", GetLastError() );
        CloseDesktop( desktop );
        return 1;
    }

    printf( "PROBE size=%ldx%ld\n", (long)GetSystemMetrics( SM_CXSCREEN ),
            (long)GetSystemMetrics( SM_CYSCREEN ) );
    return 0;
}

static int do_close( const WCHAR *name )
{
    HDESK desktop;
    HWND hwnd;

    if (!open_desktop( name, &desktop ))
    {
        printf( "PROBE error=open name=" );
        print_utf8( name );
        printf( " err=%lu\n", GetLastError() );
        return 1;
    }
    if (!SetThreadDesktop( desktop ))
    {
        printf( "PROBE error=set_thread_desktop err=%lu\n", GetLastError() );
        CloseDesktop( desktop );
        return 1;
    }

    hwnd = GetDesktopWindow();
    printf( "PROBE close hwnd=%p posted=%u\n", hwnd,
            (unsigned int)PostMessageW( hwnd, WM_SYSCOMMAND, SC_CLOSE, 0 ) );
    return 0;
}

/* Deliver the message the session manager sends to the desktop window when
 * the session is ended (this is the backup cleanup path in explorer). */
static int do_wm_end( const WCHAR *name )
{
    HDESK desktop;
    HWND hwnd;
    DWORD_PTR result = 0;

    if (!open_desktop( name, &desktop ))
    {
        printf( "PROBE error=open name=" );
        print_utf8( name );
        printf( " err=%lu\n", GetLastError() );
        return 1;
    }
    if (!SetThreadDesktop( desktop ))
    {
        printf( "PROBE error=set_thread_desktop err=%lu\n", GetLastError() );
        CloseDesktop( desktop );
        return 1;
    }

    hwnd = GetDesktopWindow();
    if (!SendMessageTimeoutW( hwnd, WM_ENDSESSION, TRUE, 0, SMTO_ABORTIFHUNG, 5000, &result ))
        printf( "PROBE wm_end hwnd=%p error=%lu\n", hwnd, GetLastError() );
    else
        printf( "PROBE wm_end hwnd=%p sent=%lu\n", hwnd, (unsigned long)result );
    return 0;
}

static int do_endsession(void)
{
    BOOL ret = ExitWindowsEx( EWX_LOGOFF, 0 );
    printf( "PROBE endsession ret=%u err=%lu\n", (unsigned int)ret, GetLastError() );
    return ret ? 0 : 1;
}

static int do_kill( const WCHAR *name )
{
    HDESK desktop;
    HWND hwnd;
    DWORD pid = 0;
    HANDLE process;

    if (!open_desktop( name, &desktop ))
    {
        printf( "PROBE error=open name=" );
        print_utf8( name );
        printf( " err=%lu\n", GetLastError() );
        return 1;
    }
    if (!SetThreadDesktop( desktop ))
    {
        printf( "PROBE error=set_thread_desktop err=%lu\n", GetLastError() );
        CloseDesktop( desktop );
        return 1;
    }

    hwnd = GetDesktopWindow();
    GetWindowThreadProcessId( hwnd, &pid );
    if (!pid || pid == GetCurrentProcessId())
    {
        printf( "PROBE error=no_desktop_owner hwnd=%p pid=%lu\n", hwnd, (unsigned long)pid );
        return 1;
    }
    if (!(process = OpenProcess( PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid )))
    {
        printf( "PROBE error=open_process pid=%lu err=%lu\n", (unsigned long)pid, GetLastError() );
        return 1;
    }

    printf( "PROBE kill pid=%lu terminated=%u\n", (unsigned long)pid,
            (unsigned int)TerminateProcess( process, 1 ) );
    WaitForSingleObject( process, 5000 );
    CloseHandle( process );
    return 0;
}

static int do_hold( const WCHAR *name, DWORD hold_ms )
{
    HDESK desktop;

    if (!open_desktop( name, &desktop ))
    {
        printf( "PROBE error=open name=" );
        print_utf8( name );
        printf( " err=%lu\n", GetLastError() );
        return 1;
    }

    printf( "PROBE hold name=" );
    print_utf8( name );
    printf( " ms=%lu\n", (unsigned long)hold_ms );
    Sleep( hold_ms );
    CloseDesktop( desktop );
    return 0;
}

static int do_cycle( const WCHAR *name, DWORD width, DWORD height, DWORD count )
{
    DEVMODEW devmode = {0};
    DWORD i;

    devmode.dmSize = sizeof(devmode);
    devmode.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT;
    devmode.dmPelsWidth = width;
    devmode.dmPelsHeight = height;

    for (i = 0; i < count; i++)
    {
        HDESK existing = NULL, desktop;

        if (open_desktop( name, &existing ))
        {
            printf( "PROBE cycle i=%lu error=already_present\n", (unsigned long)i );
            CloseDesktop( existing );
            return 1;
        }

        desktop = CreateDesktopW( name, NULL, &devmode, DF_WINE_VIRTUAL_DESKTOP, DESKTOP_ALL_ACCESS, NULL );
        if (!desktop)
        {
            printf( "PROBE cycle i=%lu error=create err=%lu\n", (unsigned long)i, GetLastError() );
            return 1;
        }
        if (!CloseDesktop( desktop ))
        {
            printf( "PROBE cycle i=%lu error=close err=%lu\n", (unsigned long)i, GetLastError() );
            return 1;
        }
    }

    printf( "PROBE cycle_done count=%lu\n", (unsigned long)count );
    return 0;
}

static void usage(void)
{
    printf( "usage: deskprobe enum\n"
            "       deskprobe present <name>\n"
            "       deskprobe root <name>\n"
            "       deskprobe reuse <name> <width>x<height>\n"
            "       deskprobe create <name> <width>x<height>\n"
            "       deskprobe apply <name> <width>x<height>\n"
            "       deskprobe size <name>\n"
            "       deskprobe close <name>\n"
            "       deskprobe wm_end <name>\n"
            "       deskprobe endsession\n"
            "       deskprobe kill <name>\n"
            "       deskprobe hold <name> <ms>\n"
            "       deskprobe cycle <name> <width>x<height> <count>\n" );
}

int wmain( int argc, WCHAR *argv[] )
{
    DWORD width, height;

    setvbuf( stdout, NULL, _IONBF, 0 );

    if (argc < 2)
    {
        usage();
        return 2;
    }

    if (!wcscmp( argv[1], L"enum" ) && argc == 2) return do_enum();
    if (!wcscmp( argv[1], L"present" ) && argc == 3) return do_present( argv[2] );
    if (!wcscmp( argv[1], L"root" ) && argc == 3) return do_root( argv[2] );
    if (!wcscmp( argv[1], L"size" ) && argc == 3) return do_size( argv[2] );
    if (!wcscmp( argv[1], L"close" ) && argc == 3) return do_close( argv[2] );
    if (!wcscmp( argv[1], L"wm_end" ) && argc == 3) return do_wm_end( argv[2] );
    if (!wcscmp( argv[1], L"endsession" ) && argc == 2) return do_endsession();
    if (!wcscmp( argv[1], L"kill" ) && argc == 3) return do_kill( argv[2] );
    if (!wcscmp( argv[1], L"hold" ) && argc == 4) return do_hold( argv[2], wcstoul( argv[3], NULL, 10 ) );

    if ((!wcscmp( argv[1], L"create" ) || !wcscmp( argv[1], L"apply" ) ||
         !wcscmp( argv[1], L"reuse" )) && argc == 4)
    {
        if (!parse_size( argv[3], &width, &height ))
        {
            printf( "PROBE error=bad_size\n" );
            return 2;
        }
        if (!wcscmp( argv[1], L"create" )) return do_create( argv[2], width, height );
        if (!wcscmp( argv[1], L"reuse" )) return do_reuse( argv[2], width, height );
        return do_apply( argv[2], width, height );
    }

    if (!wcscmp( argv[1], L"cycle" ) && argc == 5)
    {
        if (!parse_size( argv[3], &width, &height ))
        {
            printf( "PROBE error=bad_size\n" );
            return 2;
        }
        return do_cycle( argv[2], width, height, wcstoul( argv[4], NULL, 10 ) );
    }

    usage();
    return 2;
}
