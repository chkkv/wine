/*
 * Minimal wineserver protocol test for the virtual desktop layer registry.
 *
 * This is a console program run under Wine.  It creates a private desktop and
 * hidden windows positioned on a secondary monitor (or the primary monitor
 * when no secondary one exists) so that
 * nothing is ever shown on the primary screen.  It drives the
 * set_desktop_layer/get_desktop_layers requests directly.
 */

#include <windows.h>
#include <stdio.h>
#include <wine/server.h>

#define MAX_LAYERS 16

static int failures;

static void check( int ok, const char *what )
{
    printf( "%s: %s\n", ok ? "PASS" : "FAIL", what );
    if (!ok) failures++;
}

static NTSTATUS set_layer( HWND desktop, HWND child, UINT context_id, const RECT *rect,
                           UINT z_order, UINT flags )
{
    NTSTATUS status;

    SERVER_START_REQ(set_desktop_layer)
    {
        req->desktop    = wine_server_user_handle( desktop );
        req->child      = wine_server_user_handle( child );
        req->context_id = context_id;
        req->rect.left   = rect->left;
        req->rect.top    = rect->top;
        req->rect.right  = rect->right;
        req->rect.bottom = rect->bottom;
        req->z_order    = z_order;
        req->flags      = flags;
        status = wine_server_call( req );
    }
    SERVER_END_REQ;

    if (status) printf( "  set_layer(desktop=%p child=%p ctx=%x) status=%08x\n",
                        desktop, child, context_id, (unsigned int)status );
    return status;
}

static NTSTATUS get_layers( HWND desktop, UINT since_seq, struct desktop_layer *layers, UINT capacity,
                            UINT *total, UINT *seq, UINT *count )
{
    NTSTATUS status;
    data_size_t size = 0;

    *total = *seq = *count = 0;
    SERVER_START_REQ(get_desktop_layers)
    {
        req->desktop   = wine_server_user_handle( desktop );
        req->since_seq = since_seq;
        req->offset    = 0;
        req->count     = capacity;
        wine_server_set_reply( req, layers, capacity * sizeof(*layers) );
        status = wine_server_call( req );
        if (!status)
        {
            *total = reply->total;
            *seq   = reply->seq;
            size   = wine_server_reply_size( reply );
            *count = size / sizeof(*layers);
        }
    }
    SERVER_END_REQ;

    if (status) printf( "  get_layers(desktop=%p) status=%08x\n", desktop, (unsigned int)status );
    return status;
}

static NTSTATUS destroy_window_raw( HWND window )
{
    NTSTATUS status;

    SERVER_START_REQ(destroy_window)
    {
        req->handle = wine_server_user_handle( window );
        status = wine_server_call( req );
    }
    SERVER_END_REQ;

    return status;
}

static void pump_messages(void)
{
    MSG msg;

    while (PeekMessageW( &msg, NULL, 0, 0, PM_REMOVE ))
    {
        TranslateMessage( &msg );
        DispatchMessageW( &msg );
    }
}

static struct desktop_layer *find_layer( struct desktop_layer *layers, UINT count, HWND child )
{
    user_handle_t handle = wine_server_user_handle( child );
    UINT i;

    for (i = 0; i < count; i++)
        if (layers[i].child == handle) return &layers[i];
    return NULL;
}

static BOOL rect_equal( const RECT *rect, const struct rectangle *server_rect )
{
    return rect->left == server_rect->left && rect->top == server_rect->top &&
           rect->right == server_rect->right && rect->bottom == server_rect->bottom;
}

struct monitor_search
{
    RECT  rect;
    BOOL  found;
};

static BOOL CALLBACK find_secondary_monitor( HMONITOR monitor, HDC dc, LPRECT rect, LPARAM user )
{
    struct monitor_search *search = (struct monitor_search *)user;
    MONITORINFOEXW info;

    memset( &info, 0, sizeof(info) );
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoW( monitor, (MONITORINFO *)&info )) return TRUE;
    if (info.dwFlags & MONITORINFOF_PRIMARY) return TRUE;

    search->rect  = info.rcMonitor;
    search->found = TRUE;
    return FALSE;
}

static BOOL CALLBACK find_primary_monitor( HMONITOR monitor, HDC dc, LPRECT rect, LPARAM user )
{
    struct monitor_search *search = (struct monitor_search *)user;
    MONITORINFOEXW info;

    memset( &info, 0, sizeof(info) );
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoW( monitor, (MONITORINFO *)&info )) return TRUE;

    search->rect  = info.rcMonitor;
    search->found = TRUE;
    return FALSE;
}

static HWND create_desktop_window( const RECT *monitor )
{
    return CreateWindowExW( 0, (LPCWSTR)MAKEINTATOM(32769), L"vd-proto-desktop",
                            WS_POPUP, monitor->left, monitor->top, 800, 600,
                            NULL, NULL, GetModuleHandleW( NULL ), NULL );
}

static HWND create_layer_child( HWND desktop, const WCHAR *name )
{
    return CreateWindowExW( 0, L"STATIC", name, WS_CHILD, 10, 10, 160, 120,
                            desktop, NULL, GetModuleHandleW( NULL ), NULL );
}

int main( void )
{
    static struct desktop_layer layers[MAX_LAYERS];
    struct monitor_search secondary = { {0, 0, 0, 0}, FALSE };
    HDESK original_desktop, test_desktop;
    HWND desktop, child1, child2, child3, child4, child5;
    RECT rect1 = {10, 20, 210, 170}, rect2 = {30, 40, 230, 190};
    struct desktop_layer *layer;
    UINT total, seq, count, seq_after;
    NTSTATUS status;

    printf( "virtual-desktop protocol test\n" );

    EnumDisplayMonitors( NULL, NULL, find_secondary_monitor, (LPARAM)&secondary );
    if (!secondary.found)
    {
        printf( "no secondary monitor; falling back to the primary monitor\n" );
        EnumDisplayMonitors( NULL, NULL, find_primary_monitor, (LPARAM)&secondary );
    }
    if (!secondary.found)
    {
        printf( "SKIP: no monitor available; windowed protocol test not run\n" );
        return 0;
    }
    printf( "test monitor: %ld,%ld %ldx%ld\n", (long)secondary.rect.left,
            (long)secondary.rect.top, (long)(secondary.rect.right - secondary.rect.left),
            (long)(secondary.rect.bottom - secondary.rect.top) );

    original_desktop = OpenInputDesktop( 0, FALSE, GENERIC_ALL );
    test_desktop = CreateDesktopW( L"VdProtoTest", NULL, NULL, 0, GENERIC_ALL, NULL );
    if (!test_desktop)
    {
        printf( "FAIL: CreateDesktopW error %lu\n", GetLastError() );
        return 1;
    }
    if (!SetThreadDesktop( test_desktop ))
    {
        printf( "FAIL: SetThreadDesktop error %lu\n", GetLastError() );
        return 1;
    }

    desktop = create_desktop_window( &secondary.rect );
    if (!desktop)
    {
        printf( "FAIL: create desktop window error %lu\n", GetLastError() );
        return 1;
    }
    child1 = create_layer_child( desktop, L"layer1" );
    child2 = create_layer_child( desktop, L"layer2" );
    child3 = create_layer_child( desktop, L"layer3" );
    child4 = create_layer_child( desktop, L"layer4" );
    child5 = create_layer_child( desktop, L"layer5" );
    if (!child1 || !child2 || !child3 || !child4 || !child5)
    {
        printf( "FAIL: create child windows error %lu\n", GetLastError() );
        return 1;
    }

    /* register a layer */
    status = set_layer( desktop, child1, 0x1234, &rect1, 5, DESKTOP_LAYER_FLAG_VISIBLE );
    check( !status, "set_desktop_layer registers a layer" );
    pump_messages();
    status = get_layers( desktop, 0, layers, MAX_LAYERS, &total, &seq, &count );
    check( !status && total == 1 && count == 1, "get_desktop_layers returns one layer" );
    layer = find_layer( layers, count, child1 );
    check( layer && layer->context_id == 0x1234 && layer->z_order == 5 &&
           (layer->flags & DESKTOP_LAYER_FLAG_VISIBLE) && rect_equal( &rect1, &layer->rect ),
           "registered layer fields are preserved" );
    check( seq != 0, "layer change sequence is non-zero" );

    /* update the same child in place */
    status = set_layer( desktop, child1, 0x5678, &rect2, 9, DESKTOP_LAYER_FLAG_VISIBLE );
    check( !status, "set_desktop_layer updates an existing layer" );
    pump_messages();
    status = get_layers( desktop, seq, layers, MAX_LAYERS, &total, &seq_after, &count );
    check( !status && total == 1 && count == 1 && seq_after != seq,
           "update bumps the sequence and returns the layer" );
    layer = find_layer( layers, count, child1 );
    check( layer && layer->context_id == 0x5678 && layer->z_order == 9 &&
           rect_equal( &rect2, &layer->rect ), "updated layer fields are preserved" );

    status = get_layers( desktop, seq_after, layers, MAX_LAYERS, &total, &seq, &count );
    check( !status && total == 1 && count == 0, "unchanged sequence returns no layer data" );

    /* a second layer */
    status = set_layer( desktop, child2, 0x9abc, &rect1, 3, DESKTOP_LAYER_FLAG_VISIBLE );
    check( !status, "set_desktop_layer registers a second layer" );
    status = get_layers( desktop, 0, layers, MAX_LAYERS, &total, &seq, &count );
    check( !status && total == 2 && count == 2 && find_layer( layers, count, child1 ) &&
           find_layer( layers, count, child2 ), "get_desktop_layers returns both layers" );

    /* remove one layer */
    status = set_layer( desktop, child1, 0, &rect1, 0, DESKTOP_LAYER_FLAG_REMOVE );
    check( !status, "set_desktop_layer removes a layer" );
    pump_messages();
    status = get_layers( desktop, 0, layers, MAX_LAYERS, &total, &seq, &count );
    check( !status && total == 1 && count == 1 && !find_layer( layers, count, child1 ) &&
           find_layer( layers, count, child2 ), "removed layer is gone" );
    status = set_layer( desktop, child1, 0, &rect1, 0, DESKTOP_LAYER_FLAG_REMOVE );
    check( status != 0, "removing an unregistered layer fails" );

    /* invalid parameters */
    status = set_layer( desktop, child2, 0, &rect1, 1, DESKTOP_LAYER_FLAG_VISIBLE );
    check( status != 0, "zero context id is rejected" );
    status = set_layer( desktop, desktop, 0x1111, &rect1, 1, DESKTOP_LAYER_FLAG_VISIBLE );
    check( status != 0, "desktop window cannot be registered as a layer" );

    /* destroying a child automatically removes its layer */
    status = get_layers( desktop, 0, layers, MAX_LAYERS, &total, &seq, &count );
    check( !status && total == 1, "one layer before child destruction" );
    DestroyWindow( child2 );
    status = get_layers( desktop, seq, layers, MAX_LAYERS, &total, &seq_after, &count );
    check( !status && total == 0 && count == 0 && seq_after != seq,
           "child destruction automatically removes its layer" );
    pump_messages();

    /* remove all layers at once */
    status = set_layer( desktop, child3, 0x3333, &rect1, 1, DESKTOP_LAYER_FLAG_VISIBLE );
    check( !status, "register layer 3" );
    status = set_layer( desktop, child4, 0x4444, &rect1, 2, DESKTOP_LAYER_FLAG_VISIBLE );
    check( !status, "register layer 4" );
    status = get_layers( desktop, 0, layers, MAX_LAYERS, &total, &seq, &count );
    check( !status && total == 2, "two layers before remove-all" );
    status = set_layer( desktop, NULL, 0, &rect1, 0, DESKTOP_LAYER_FLAG_REMOVE );
    check( !status, "remove-all succeeds" );
    status = get_layers( desktop, seq, layers, MAX_LAYERS, &total, &seq_after, &count );
    check( !status && total == 0 && count == 0 && seq_after != seq,
           "remove-all clears every layer" );

    /* teardown: registering a layer and destroying the desktop must not crash */
    status = set_layer( desktop, child5, 0x5555, &rect1, 1, DESKTOP_LAYER_FLAG_VISIBLE );
    check( !status, "register layer 5 before teardown" );
    DestroyWindow( child1 );
    DestroyWindow( child3 );
    DestroyWindow( child4 );
    DestroyWindow( child5 );
    status = destroy_window_raw( desktop );
    check( !status, "server destroy_window detaches the desktop window" );
    if (original_desktop)
    {
        check( SetThreadDesktop( original_desktop ) != 0, "thread desktop restored" );
        CloseDesktop( original_desktop );
    }
    CloseDesktop( test_desktop );
    if (original_desktop) CloseDesktop( original_desktop );

    printf( "RESULT: %s (%d failures)\n", failures ? "FAIL" : "PASS", failures );
    return failures ? 1 : 0;
}
