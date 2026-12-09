# Virtual desktop layer protocol test

Minimal wineserver protocol test for the `set_desktop_layer` /
`get_desktop_layers` requests.  It runs as a Windows console program inside
Wine and talks to wineserver through `wine/server.h`.

## What is tested

* registering a layer stores child/context id/rectangle/z-order/flags;
* re-registering the same child updates the existing entry instead of adding
  a second one;
* the per-desktop change sequence advances on every change, and a query with
  the current sequence returns no layer data;
* removing a single layer, and removing every layer of a desktop with
  `child == 0` and `DESKTOP_LAYER_FLAG_REMOVE`;
* destroying a child window removes its layer automatically;
* invalid registrations (zero context id, desktop window used as child) fail;
* detaching and closing a private desktop does not crash wineserver.

The test creates a private desktop (`CreateDesktopW`) and two hidden child
windows.  The windows are positioned on a secondary monitor.  If Wine reports
only the primary monitor, the windowed part of the test is skipped with a
`SKIP` line instead of falling back to the primary screen.

## Notification path

`set_desktop_layer` posts `WM_WINE_DESKTOP_LAYER_CHANGED`
(`WM_WINE_FIRST_DRIVER_MSG + 0x100`) to the desktop window thread with the
change sequence in `wparam`.  `win32u` consumes internal driver messages before
they reach the application window procedure and dispatches them to
`user_driver->pWindowMessage()`.  The USER driver (winemac) is expected to call
`get_desktop_layers` with its last seen sequence and update its layer host.
The message never goes through `wndproc` and carries no cross-process pointer.

The test pumps its message queue after the first updates, so running it with
`WINEDEBUG=+window` shows the driver message dispatch (until the winemac
handler for it is added).

Querying the registry from a driver:

```c
struct desktop_layer layers[16];

SERVER_START_REQ(get_desktop_layers)
{
    req->desktop   = wine_server_user_handle( desktop );
    req->since_seq = last_seq;
    req->offset    = 0;
    req->count     = ARRAY_SIZE(layers);
    wine_server_set_reply( req, layers, sizeof(layers) );
    if (!wine_server_call( req ))
    {
        last_seq = reply->seq;
        count = wine_server_reply_size( reply ) / sizeof(layers[0]);
        /* layers[i].flags & DESKTOP_LAYER_FLAG_VISIBLE */
    }
}
SERVER_END_REQ;
```

## Requirements

* a configured Wine build (`WINE_BUILD`, default `<repo>/build/build-wine`);
* an installed Wine (`WINE`, default `<repo>/build/wine/bin/wine`) built from
  the same tree;
* a pre-existing Wine prefix in `WINEPREFIX`.  The scripts never call
  `wineboot` and never create a prefix;
* `x86_64-w64-mingw32-gcc` (or set `CC`).

## Usage

```sh
WINEPREFIX=/tmp/vd-prefix tests/virtual-desktop/proto/run.sh
```

For a disposable validation prefix, copy an existing prefix (this does not
create a new prefix and does not touch the original):

```sh
cp -cR ~/.wine /tmp/vd-prefix
```

If the copy has `HKCU\Software\Wine\Explorer\Desktop` set, remove it from the
copy so Wine does not start an explorer virtual desktop.  Do not modify
`~/.wine` itself.

`build.sh` can be used separately to compile the test.
