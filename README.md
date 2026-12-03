# SW2Transfer

Multi-connection file transfer and file management server for the Switch 2
(hbmenu under kaiHEN), with three ways in: a **web page** (nothing to install),
a **command-line client** and **FTP**. It can also run as a **background
plugin**, so transfers work from the moment the console starts, even while a
game is running, without the app open.

One file can be read or written by many TCP connections at once, each moving a
different byte range, which is much faster than a single stream.

## Speed

One 2 GB file:

| | Upload to Switch | Download from Switch |
|---|---|---|
| **SW2Transfer, 8 connections (default)** | **99 MB/s** | **90 MB/s** |
| SW2Transfer, 1 connection | 39 MB/s | 66 MB/s |
| SW2Transfer's FTP server (port 6700), 1 stream | 44 MB/s | 58 MB/s |
| FTP (kaiHEN ftpd) | 9.2 MB/s | 12.8 MB/s |

100 small files (21.6 MB):

| | Time | Speed |
|---|---|---|
| **SW2Transfer** | **0.8 s** | **27 MB/s** |
| FTP (kaiHEN ftpd) | 4.9 s | 4.4 MB/s |

Up to 4 files move at once, one connection each; connections with no file of
their own help a big file with its next chunks, so a file on its own still uses
all 8 connections. In tests, 4 files at once beat splitting each file across 8
connections at every size from 256 KB to 64 MB.

## Install

Copy `sw2transfer.nro` to `sdmc:/switch/sw2transfer/` and launch it
from hbmenu (or install it from BrewStore). The screen shows the web and FTP
addresses, live speed, every file in flight (and whether it came by web page,
command line or FTP) and a log. The console stays awake while the app is open.

| Button | Action |
|---|---|
| A | Background plugin: install, update, stop or uninstall it |
| − | Set, change or remove the password |
| X (twice) | Cancel all transfers and copies |
| Y | Help |
| + | Exit |

Every button is also on screen and can be tapped.

## Background plugin

The background plugin is SW2Transfer without the screen, running as a kaiHEN
plugin. kaiHEN starts it when the console starts, so the web page, the
command line and FTP are always available: no need to open the app first,
and transfers keep working while a game is running.

- **Install it from the app:** press **A** to open the plugin panel, then **A**
  again, and restart the console (kaiHEN starts plugins only at startup). The
  plugin travels inside the app, so there is nothing else to download.
- **Same address, same password, same speed tricks:** web page, command line
  and FTP on the usual ports, with the multi-connection transfers, 4 files at
  once and Cancel all.
- **The app becomes its screen:** while the plugin runs, opening the app does
  not start a second server. It shows the plugin's transfers, speed and log
  (and a green "Background plugin running" pill), and Password, Cancel all and
  Help work as usual. The web page shows a **Background** badge, and
  `sw2xfer.py info` says so too.
- **Updating:** a new app carries the matching plugin. The plugin panel shows
  the installed version and, when the app has a newer one, "An updated plugin
  is available": press **A**, then restart.
- **Stop** (X in the panel) stops it until the console restarts; **Uninstall**
  (Y) stops it and deletes it. Both cancel transfers going through it; from
  then on, SW2Transfer must be open to transfer files.
- It uses somewhat less memory than the app (a 64 MB heap, half the app's
  socket pool, 12 connections), so small files move a little slower.
- Its log is `/switch/sw2transfer/plugin-log.txt` (readable once it stops),
  and the previous run's is kept as `plugin-log-previous.txt`, so it can still
  be read after a restart (the app keeps `log-previous.txt` the same way).
  kaiHEN reports whether it started in `/kaihen/plugin-status.txt`.
- A watchdog checks it every 2 seconds. If it gets stuck with every connection
  in use and nothing moving, it closes them all after 30 seconds and carries
  on; a transfer stuck for 2 minutes is closed on its own. Either way it
  writes a `WATCHDOG` report to the log. If the
  console ever fails to start with it, delete `/kaihen/plugins/sw2transfer.nso`
  from the SD card.

## FTP

Any FTP client (FileZilla, Cyberduck, WinSCP, lftp...) can connect to the
Switch on port **6700**, passive mode, from the app or the background plugin
(kaiHEN's own ftpd plugin keeps port 5000). Without a password any user name
and password are accepted; with one, use the SW2Transfer password with any
user name. FTP sends it unencrypted, unlike the web page's sign-in.

FTP uses the same file layer as the web page, so clients that move several
files at once (FileZilla) or one file in parts (`lftp -e "pget -n 8 ..."`, or
`mirror -P` for folders) get the multi-connection speed: `REST` works for both
downloads and uploads, so parts can be written at their offsets. Cancel all
stops FTP transfers too.

## Password protection

**Password protection is off by default.** Until you set a password, anyone
on your network can read, change or delete files on the SD card while the app
is open.

To turn it on, press − on the Switch and type a password on the on-screen
keyboard (twice, to confirm). To remove it, press − again and leave it blank.
With a password set:

- the web page asks for it and keeps you signed in on that browser for
  12 hours (Sign out ends it early);
- `sw2xfer.py` asks once and keeps the sign-in for 12 hours, in
  `~/.config/sw2xfer/` (`%APPDATA%\sw2xfer\` on Windows); `sw2xfer.py logout`
  forgets it, and `SW2XFER_PASSWORD` supplies it to scripts;
- changing or removing the password signs everyone out;
- after 5 wrong passwords in a row, sign-in is refused for 30 seconds.

The password is not stored, only a salted PBKDF2-SHA256 hash, in
`/switch/sw2transfer/settings.json`. Traffic is plain HTTP, so the password
crosses your network unencrypted: it keeps people on your network out, it is
not protection for an untrusted network.

## Transferring files

Open `http://<switch-ip>:6967` in a browser on the same network (the Switch
screen shows the address; Y on the Switch and the page's Help button explain
everything with examples).

- Uploads go into the folder you are in: Upload files, Upload folder, or drag
  files and folders onto the page (subfolders are kept).
- Each file has a Download button that saves just that file; clicking a file
  ticks it. Download selected saves one ticked file as it is; anything more
  comes as one zip, folders kept (one folder as `<folder>.zip`, several items
  as `transfer.zip`). The Switch builds the zip as it sends it, so there is no
  size limit; it uses one connection, and an interrupted zip starts again from
  the beginning. Browser downloads of a single file are put together in
  memory: a file over 3.5 GB uses one connection instead.
- Connections (default 8) and chunk size (default 2 MB) were the fastest
  combination in tests. Up to 4 files upload at once, one connection each
  (files up to one chunk in one request), so folders of many small files are
  quick too; a big file on its own gets every connection.
- A file that is already there is found when its turn comes (a big queue is
  not checked up front). You are asked once: Overwrite all, Skip all or Cancel
  transfer, which stops that upload and removes the files it had started. On
  the command line, `--overwrite-existing` or `--skip-existing` decide ahead of time.
- Cancel all (web page), X twice (Switch) or `sw2xfer.py cancel` stops every
  transfer and copy, from any device; unfinished uploads and copies are
  deleted from the SD card.

Command line (Python 3; download it from `http://<switch-ip>:6967/sw2xfer.py`):

```sh
python3 sw2xfer.py --host <switch-ip> upload /SourceFileOrFolder /DestinationPath
python3 sw2xfer.py --host <switch-ip> download /SourceFileOrFolder /DestinationPath
python3 sw2xfer.py --host <switch-ip> download --zip /:nand/save ~/Desktop   # as one zip instead (folders kept)
python3 sw2xfer.py --host <switch-ip> upload game.iso MyFolder /roms/ps2   # several sources, last path = destination
python3 sw2xfer.py --host <switch-ip> upload MyFolder /roms --overwrite-existing   # or --skip-existing
python3 sw2xfer.py --host <switch-ip> cancel
python3 sw2xfer.py --host <switch-ip> logout     # forget the saved password sign-in
python3 sw2xfer.py --host <switch-ip> bench /path/test.bin --levels 1,4,8
```

## File management

On the web page:

- Click folders to open them; the path at the top jumps back up.
- Name, Size, Created and Modified columns: click a header to sort by it,
  click again to reverse. Folders stay above files.
- New folder makes a folder here; each row has Rename and Delete (deleting a
  folder removes everything in it).
- Tick items (the box in the bar ticks the whole folder) to Copy to…, Move
  to… or Delete several at once. Copy to… and Move to… pick the destination by
  clicking through folders, no typing.
- Copies run on the Switch in the background, with progress under Transfers;
  a copy into the same folder is named "name copy". Moves are instant and
  never replace an existing item, and a folder cannot go inside itself.

Command line:

```sh
python3 sw2xfer.py --host <switch-ip> ls /path
python3 sw2xfer.py --host <switch-ip> mkdir /path/new
python3 sw2xfer.py --host <switch-ip> rm -r /path/old
python3 sw2xfer.py --host <switch-ip> mv /path/a /path/b
```

## Firmware, NAND and game card (read only)

Besides the SD card, the web page's source menu has three read-only sources
(not folders on the SD card):

| Source | Path (command line, FTP) | What it holds |
|---|---|---|
| Firmware | `/:firmware` | The installed system titles: `<title id>/exefs` (a system program's code), `<title id>/romfs`, `raw/<title id>_<content id>.nca` (the NCAs as stored, encrypted), `index.txt` (every title) and `probe.txt` (how each was opened) |
| NAND (system) | `/:nand` | The NAND SYSTEM partition as stored (`Contents`, `save`, ...) |
| Game card | `/:gamecard` | The inserted game card's partitions (`update`, `normal`, `secure`, `logo`) |

You can browse, download and copy from them, by web page, command line or FTP.
They are read one request at a time, on one connection, which is safest for
the console. Some files can't be read or transferred: files in use by the
console (most system saves) can't currently be read, and the installed system
files in the NAND's `Contents` folder are never read, because reading them
locked up the whole console. Before a download, copy or view, the web page and
the command line say which files these are and ask whether to continue
without them. A zip also lists them in `NOT INCLUDED.txt`.
Nothing in them can be uploaded, renamed, moved or deleted. What opens depends
on what the console allows, and `/:firmware/probe.txt` lists every attempt.

NAND and game card access requires the SW2Transfer app to be open on your
Switch 2. While the background plugin is handling transfers, the SD card and
the firmware work, and the web page says when to open the app.
The files are personal to your console (certificates included): don't share them.

The system title part follows [NS2-FWFTP](https://github.com/onijuiku-rgb/NS2-FWFTP)
(MIT licence, Copyright (c) 2026 Onijuiku_).

## HTTP API

| Request | Effect |
|---|---|
| `GET /api/info` | name, version, free bytes, password on/off, FTP port; `background: true` from the plugin |
| `GET /api/list?path=/x` | folder listing |
| `GET /dl/<path>` (+ `Range: bytes=a-b`) | file or a range of it (206) |
| `POST /api/create?path=&size=` | create or replace a file, preallocated |
| `PUT /ul/<path>?offset=N` | write the body at offset N (no truncation); without `offset`, create or replace the file with the body |
| `POST /api/mkdir?path=`, `/api/delete?path=[&recursive=1]`, `/api/rename?from=&to=` | rename/move never replaces |
| `POST /api/copy?from=&to=` | background copy of a file or folder; progress at `GET /api/jobs` |
| `POST /api/login` (header `X-SW2-Password`, URL-encoded) | returns a 12-hour token and sets the `sw2t` cookie |
| `POST /api/logout` | clears the cookie |
| `POST /api/cancel` | cancel all transfers and copies |
| `GET /api/screen` | PNG of the Switch screen (from memory, nothing saved; app only) |
| `GET /api/status` | totals, transfers and recent log lines, tab-separated (what the app's screen shows) |
| `GET /api/speed?bytes=N`, `PUT /api/speed` | network speed test from and to memory (no SD card access) |
| `POST /api/reload`, `POST /api/stop` | from the console itself only: re-read the password; stop the plugin until restart |
| `GET /sw2xfer.py`, `/favicon.png` | the client script, the app icon |

With a password set, every request except the page, its icon, the client
script, `info`, `login` and `logout` needs `Authorization: Bearer <token>` or
the cookie, and gets 401 otherwise. Other websites cannot call the API (no
cross-origin headers).

A multi-connection upload is `create` followed by parallel `PUT`s at different
offsets. Clients tag each file's requests with `?x=<id>`; after a cancel those
ids are refused with HTTP 410, so clients stop instead of retrying.

## Design

The Switch socket service allows only a few concurrent IPC sessions (libnx caps
it at 16, and a blocked call holds one), so there is no thread per connection.
Four network threads poll non-blocking sockets. A disk pool of four threads
reads and writes the SD in 1 MB chunks, triple-buffered per connection. All
writers of one file share one `FsFile` handle and use positional writes. Socket
buffers are 1 MB.

The socket service keeps one memory pool for all of an app's sockets, sized
`sb_efficiency` x (send max + receive max). Every open socket takes part of it,
and when it runs out every socket on the console stalls, ftpd included, until
the app quits. With the old 4 MB buffers that happened at about 12 connections.
1 MB buffers are just as fast (46 MB/s on one connection, 54 MB/s on 8), so the
pool is set for many small sockets (efficiency 32), and the server never has
more than 16 connections open (more wait in a short listen queue), 8 transfers
moving data, or 24 files open.

Never use `std::thread::detach()` here: on the Switch, `pthread_detach` calls a
weak `__syscall_thread_detach` that libnx does not provide, so it jumps to
address 0. Background chores run on the copy worker (`opsBackground`).

## Building

```sh
export DEVKITPRO=/opt/devkitpro && make          # sw2transfer.nro
tests/host_build.sh && build-host/sw2transfer-host <dir> 6967   # same servers on the Mac (ASan)
```

Licences for the bundled fonts and libraries are in `romfs/licenses/`.
