# SW2Transfer

Multi-connection file transfer and file management server for the Switch 2
(hbmenu under kaiHEN), with three ways in: a **web page** (nothing to install),
a **command-line client** and **FTP**. It can also run as a **background
plugin**, so transfers work from the moment the console starts, even while a
game is running, without the app open. It keeps itself up to date: from
2.2.0 the app finds new releases on GitHub and updates itself, and from 2.1.0
a new app updates the plugin, with no need to restart kaiHEN. It can also
**checksum** a file: it works out the file's SHA-256 on the Switch, so you can
check it against the original without downloading it.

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
addresses, whether a password is set, an upload example for the terminal and
where to get `sw2xfer.py`, live speed, how long each file and the whole queue will still take, every file in flight (and whether it
came by web page, command line or FTP) and a log. The screen and the logs
name transfers from the Switch's side: Receiving for files coming to it
(uploads on the web page), Sending for files going to your computer
(downloads). Help lists every
`sw2xfer.py` command and option. The console stays awake during transfers, and goes to
sleep as usual when nothing is transferring.

The buttons along the bottom are chosen with the D-pad (or a stick) and
pressed with **A**, or tapped. **+** exits from anywhere. **B** goes back, and on the main screen it exits too.

| Button | Action |
|---|---|
| Cancel transfers | Cancel all transfers and copies (after a confirmation) |
| Password | Set, change or remove the password |
| Updates | Update the app; install, update, start or uninstall the background plugin |
| Help | Help |
| Exit (+/B) | Exit |

Anything that can't be undone, or that waits for a kaiHEN restart (Cancel
transfers, installing, updating when the update can't start at once, uninstalling), asks
first with two buttons: Cancel (the one chosen at first, also B) and the
action.

## Updates

From 2.2.0 the app checks GitHub for a newer release each time it starts (in
the background, so it never holds the app up). When there is one, it asks
"SW2Transfer v… is available. Update now?". Choose **Update**, or **Not now**
and it won't ask again until the app has been updated; **Updates** on the
main screen still offers it any time. Updating downloads the release, checks it against the release's
checksums and puts it in place when the app closes; choose **Restart app** to
start the new version straight away. If anything goes wrong, the app you have
stays as it is. The new app then updates the background plugin by itself.

## Background plugin

The background plugin is SW2Transfer without the screen, running as a kaiHEN
plugin. kaiHEN starts it when the console starts, so the web page, the
command line and FTP are always available: no need to open the app first,
and transfers keep working while a game is running.

- **Install it from the app:** choose **Updates** to open the Updates screen, then
  **Install plugin** and confirm. On kaiHEN 1.0.0 or later the plugin starts
  as soon as it is installed. On an older kaiHEN, restart kaiHEN to start it
  (older versions start their plugins only when they start). The plugin
  travels inside the app, so there is nothing else to download.
- **Same address, same password, same speed tricks:** web page, command line
  and FTP on the usual ports, with the multi-connection transfers, 4 files at
  once and Cancel transfers.
- **The app becomes its screen:** while the plugin runs, opening the app does
  not start a second server. It shows the plugin's transfers, speed and log
  (and a green "Background plugin running" pill), and Password, Cancel transfers and
  Help work as usual. `sw2xfer.py info` says when the plugin is the one
  serving.
- **Updates itself (from 2.1.0):** a new app carries the matching plugin.
  Open the app and it updates a 2.1.0 or later plugin by itself, without
  restarting kaiHEN, and says "The background plugin has updated to v…".
  Nothing is cut off: if the plugin still has transfers in progress, the
  update waits until they finish (see "How updates start" below).
- **Updating from a plugin older than 2.1.0:** the Updates screen offers the
  update; confirm it, then restart kaiHEN once. After that, updates install
  by themselves.
- **If it ever fails to start,** it's skipped the next time kaiHEN starts, so
  the console still starts normally; installing or updating it from the app
  turns it back on.
- **Uninstall plugin** stops it and deletes it, after a confirmation. Any
  transfers going through it will be cancelled; from then on, keep SW2Transfer
  open to transfer files. **Install plugin** is offered again straight away.
  On a kaiHEN that can start plugins while it runs, such as 1.0.0, the plugin
  then starts at once; on an older one, restart kaiHEN to start it.
- **Start plugin** appears on the Updates screen on kaiHEN 1.0.0 or later when
  the plugin is installed but not running, and starts it without restarting
  kaiHEN.
- It uses about 15 MB of memory in total (14 MB of it reserved when it starts;
  2.2.2 reserved 80 to 96 MB), and sets aside what
  transfers need when it starts, so heavy use can't make it stop. Queues of
  files are kept by the web page or `sw2xfer.py`, and folders of any length are
  listed in pieces, so neither is limited by its memory. Only a zip built by
  the Switch is, to about 10,000 files.
- **Popups** show each transfer while the app is closed: total speed, how much
  of the queue is done, files left and time left, then whether it finished,
  failed or was cancelled. Anything that takes less than about 2 seconds gets
  none, unless it fails or is cancelled. The popup stays until the transfer ends; in handheld mode, touch it to
  close it. It leaves the screen for a moment when you take a screenshot (the
  console can't take one with a popup up) or press HOME. While one is up, the
  plugin uses about 25 MB. An empty file
  `/switch/sw2transfer/plugin-no-popups` turns popups off from the next
  transfer. If the console ever goes down with the first popup on the screen,
  they stay off until you delete `/switch/sw2transfer/popups-guard`.
- Its log is `/switch/sw2transfer/plugin-log.txt` (readable at any time),
  and the previous run's is kept as `plugin-log-previous.txt`, so it can still
  be read after a restart (the app keeps `log-previous.txt` the same way).
  kaiHEN reports whether it started in `/kaihen/plugin-status.txt`.
- **It rests when it has nothing to do.** With nobody connected, it waits for a
  connection instead of checking for work. When the console sleeps, the plugin
  sleeps too, and carries on when the console wakes up. (If that ever causes
  trouble, an empty file `/switch/sw2transfer/plugin-ignore-sleep` turns the
  sleep part off from the next start.)
- A watchdog checks it every 2 seconds while someone is connected. If it gets stuck with every connection
  in use and nothing moving, it closes them all after 30 seconds and carries
  on; a transfer stuck for 2 minutes is closed on its own. Either way it
  writes a `WATCHDOG` report to the log. If the
  console ever fails to start with it, delete `/kaihen/plugins/sw2transfer.nso`
  and the folder `/kaihen/plugins/sw2transfer` from the SD card.
- **Works with kaiHEN 1.0.0 and with 20261201.1.** kaiHEN 1.0.0 moves the
  plugin into `/kaihen/plugins/sw2transfer/` when it starts; the app finds,
  updates and uninstalls it in either place. When kaiHEN 1.0.0 reloads or
  stops the plugin, any transfers going through it are cancelled and
  unfinished uploads removed.

### How updates start

The plugin is two files. kaiHEN starts a small **wrapper**
(`/kaihen/plugins/sw2transfer.nso`, or
`/kaihen/plugins/sw2transfer/sw2transfer.nso` from 1.0.0) at boot, which loads the **core**
(`/switch/sw2transfer/plugin/sw2transfer-core.nro`, the server) into its own
process and runs it, the way kaiHEN's homebrew loader runs an NRO (RO maps
it). To start an update, the app replaces the core file, leaves a restart
request (`/switch/sw2transfer/plugin-restart`) and stops the core; the
wrapper then unloads it and loads the new one. kaiHEN does not need to do
anything, so this works on every kaiHEN release with RO. Only a new wrapper
needs a restart of kaiHEN, which should be rare. The wrapper's
own log is `/switch/sw2transfer/plugin-wrapper-log.txt` (the previous boot's
is kept as `plugin-wrapper-log-previous.txt`).

If a run of the core ever takes the console down, the wrapper does not load it
again at the next boot (`/switch/sw2transfer/plugin-guard` stays behind), so
the console starts normally; installing the plugin from the app tries again.
The core must close every open file before it lets go of the SD card: see the
CRITICAL note above `leave()` in `plugin/plugin_main.cpp`.

## FTP

Use any FTP client (FileZilla, Cyberduck, WinSCP, lftp...) to connect to the
Switch on port **6700**, in passive mode. It works with the app open or the
background plugin running (kaiHEN's own ftpd plugin keeps port 5000). If you
haven't set a password, any user name and password will work. If you have,
use the same password; you don't need a user name. FTP sends the password
unencrypted, unlike the web page's sign-in.

FTP uses the same file layer as the web page, so clients that move several
files at once (FileZilla) or one file in parts (`lftp -e "pget -n 8 ..."`, or
`mirror -P` for folders) get the multi-connection speed: `REST` works for both
downloads and uploads, so parts can be written at their offsets. Cancel transfers
stops FTP transfers too.

## Password protection

**Password protection is off by default.** Until you set a password, anyone
on your network can read, change or delete files on the SD card while the app
is open.

To turn it on, choose **Password** on the Switch and type a password on the
on-screen keyboard (twice, to confirm). To remove it, choose Password again
and leave it blank.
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
- Each file has a Download button that saves just that file; the box at the
  start of a row ticks it. Download selected saves one ticked file as it is; anything more
  comes as one zip, folders kept (one folder as `<folder>.zip`, several items
  as `transfer.zip`). The browser keeps the queue, fetches the files
  over all its connections and puts the zip together, so any number of files
  works. Over 3.5 GB the Switch builds the zip as it sends it instead (one
  connection, and an interrupted zip starts again from the beginning), or, with
  too many files for that, the browser saves several zips. Browser downloads of a single file are put together in
  memory: a file over 3.5 GB uses one connection instead.
- 8 connections and 2 MB chunks were the fastest combination in tests, so
  the web page always uses them (with `sw2xfer.py`, `-n` and `--chunk` can
  still change them; `-n` goes from 1 to 8, because more than 8 connections
  in one transfer was slower in tests). Up to 4 files upload at once, one connection each
  (files up to one chunk in one request), so folders of many small files are
  quick too; a big file on its own gets every connection.
- A file that is already there is found when its turn comes (a big queue is
  not checked up front). You are asked once: Overwrite all, Skip all or Cancel
  transfer, which stops that upload and removes the files it had started. On
  the command line, `--overwrite-existing` or `--skip-existing` decide ahead of time.
- Cancel transfers (web page or Switch, where it asks first) or `sw2xfer.py cancel` stops every
  transfer and copy, from any device; unfinished uploads and copies are
  deleted from the SD card.

Command line (Python 3). Download sw2xfer.py from `http://<switch-ip>:6967/sw2xfer.py` or from this repository (`tools/sw2xfer.py`, https://github.com/rodpad/SW2Transfer).

```sh
python3 sw2xfer.py --host <switch-ip> upload /SourceFileOrFolder /DestinationPath
python3 sw2xfer.py --host <switch-ip> download /SourceFileOrFolder /DestinationPath
python3 sw2xfer.py --host <switch-ip> download --zip /switch /roms ~/Desktop   # as one zip instead (folders kept)
python3 sw2xfer.py --host <switch-ip> upload game.iso MyFolder /roms/ps2   # several sources, last path = destination
python3 sw2xfer.py --host <switch-ip> upload MyFolder /roms --overwrite-existing   # or --skip-existing
python3 sw2xfer.py --host <switch-ip> cancel
python3 sw2xfer.py --host <switch-ip> logout     # forget the saved password sign-in
python3 sw2xfer.py --host <switch-ip> bench /path/test.bin --levels 1,4,8
python3 sw2xfer.py --host <switch-ip> upload Backups /backups --no-zstd   # not compressed on the way
```

Uploads and downloads are compressed on the way (zstd); the files themselves
arrive unchanged. `sw2xfer.py` does this when it runs on Python 3.14, or on an
older one with the `zstandard` package, and sends files as they are otherwise.
`--no-zstd` turns it off, and `--zstd 3` picks a higher level for uploads. The
web page compresses uploads too (add `?zstd=0` to its address to turn that
off); its downloads and FTP are not compressed. Files that compress well go
faster: over a cable, a 5 GB archive that shrinks to 28% uploaded at 125 MB/s
instead of 88. Games and videos are usually compressed already, so they don't
gain. A block that doesn't get smaller is sent as it is.

## File management

On the web page:

- Click folders to open them; the path at the top jumps back up, and the
  SW2Transfer logo goes to the top of the SD card. The GitHub link at the top
  right opens this project's page.
- **View** on a file shows it without downloading it: pictures, and text
  (coloured like Notepad++) or hex.
- Name, Size, Created and Modified columns: click a header to sort by it,
  click again to reverse. Folders stay above files.
- Click a file and its View, Checksum, Download, Rename and Delete buttons
  slide out underneath it; click it again, or another file, and they slide
  away. A folder opens when clicked; its **⋯** shows its Rename and Delete.
  The page fits a phone screen too.
- New folder makes a folder here; Delete on a folder removes everything in it.
- **Checksum** on a file works out its SHA-256 checksum on the Switch, so you
  can check a file on the SD card against its original without downloading
  it. It takes as long as reading the file from the card, shows its progress
  under Transfers, and Cancel transfers stops it. When it's done it shows the
  checksum, ready to copy. Transfers never
  work out checksums, so they are just as fast either way.
- **Search** (the box at the top) finds files and folders by name in the
  folder you are in and every folder inside it. Plain text matches anywhere
  in a name (`mario` finds `Mario Kart.nsp` and `super_mario.sav`), and `*`
  and `?` work as wildcards; text in quotes (`"boot.dat"`) matches that exact
  name only. Capitals don't matter. Each result shows the folder it is in;
  **Open folder** goes there. Results can be ticked and downloaded, copied,
  moved or deleted like any other items. While it runs, a turning ring and
  a moving bar show it is still going, with how many folders it has looked
  in, how many it has found so far and the seconds taken; **Stop search**
  ends it. A search stops by itself after a minute, or after 2,000 results
  (500 when the background plugin is serving).
- Tick items (the box in the bar ticks the whole folder) to Copy to…, Move
  to… or Delete several at once. Copy to… and Move to… pick the destination by
  clicking through folders, no typing.
- Copies run on the Switch in the background, with progress under Transfers;
  a copy into the same folder is named "name copy". Moves are instant and
  never replace an existing item, and a folder cannot go inside itself.

### File names with curly quotes, long dashes or accents

The Switch 2 can't read some characters or symbols in file names, such as curly quotes (`’`),
long dashes (`—`) or accents (`é`). It still saves the file, but with a garbled
name (`Link’s Awakening` shows up as `Link窶冱 Awakening` on a computer), and
you won't see it on your Switch. Some of these names can't be saved at all.
This is a limit of the console.

So when you upload files like that, or type a name like that for a new folder
or a rename, the web page and `sw2xfer.py` ask once about all of them, before
anything is sent:

- **Automatically rename all** gives each a plain name (`Canción` becomes
  `Cancion`, `Link’s` becomes `Link's`; characters with no plain form become `_`).
- **More options…** goes through them one at a time. For each you can rename
  it to a name you type (the plain name is filled in), not upload it, or upload
  it with its current name (you won't see it on your Switch 2, and you'll need
  to put the SD card in a computer to remove it).
- **Cancel transfer queue** sends none of them, and stops the web page's other
  uploads too.

While the question is open, no new upload starts: files already being sent
finish, and the rest wait for your answer. Files you add meanwhile join the
question.
For scripts, `sw2xfer.py --names plain|keep|skip` answers for every file. FTP
can't ask, so it refuses these names: rename them first, or use the web page
or `sw2xfer.py`.

Command line:

```sh
python3 sw2xfer.py --host <switch-ip> ls /path
python3 sw2xfer.py --host <switch-ip> mkdir /path/new
python3 sw2xfer.py --host <switch-ip> rm -r /path/old
python3 sw2xfer.py --host <switch-ip> mv /path/a /path/b
python3 sw2xfer.py --host <switch-ip> checksum /path/file   # SHA-256, printed like sha256sum
```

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
| `POST /api/checksum?path=` | SHA-256 of a file, worked out in the background; `GET /api/jobs` gives progress and then `sha256` |
| `GET /api/search?path=/x&q=word[&exact=1]` | files and folders in `/x` and below whose name contains `word` (`*` and `?` are wildcards), or with `exact=1` is exactly `word`; case is ignored |
| `GET /api/search?sid=page&progress=1` | how far that page's search has got: `running`, `folders` looked in, `found` so far |
| `GET /api/zip?dir=/x&names=a%0Ab` | prepares a zip of `dir/a` and `dir/b` (folders with everything in them; a name may be a path under `dir`, like `a/b.txt`); returns a token and the size |
| `GET /zip/<token>/<name>.zip` | that zip, built by the Switch as it is sent (stored, Zip64 past 4 GB, one connection, no ranges) |
| `POST /api/login` (header `X-SW2-Password`, URL-encoded) | returns a 12-hour token and sets the `sw2t` cookie |
| `POST /api/logout` | clears the cookie |
| `POST /api/cancel` | cancel all transfers and copies |
| `GET /api/screen` | PNG of the Switch screen (from memory, nothing saved; app only) |
| `GET /api/status` | totals, transfers and recent log lines, tab-separated (what the app's screen shows) |
| `GET /api/speed?bytes=N`, `PUT /api/speed` | network speed test from and to memory (no SD card access) |
| `POST /api/reload`, `POST /api/stop`, `POST /api/pause` | from the console itself only: re-read the password; stop the plugin until restart; pause the plugin while the app is open |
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
buffers are 1 MB. The background plugin has 6 of the 1 MB
buffers, shared by its transfers in turn (one gets up to 3 while nobody waits),
12 connections and 128 KB socket buffers (512 KB for up to two transfers at a
time).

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

The background plugin's wrapper is linked with libkaihen. For a release, use the
one from kaiHEN 1.0.0: with an older one the plugin still starts, but can't
answer kaiHEN's request to stop. Get kaiHEN's source, run `make` in its
`libkaihen` folder, and point the build at it:

```sh
git clone --branch 1.0.0 https://github.com/ouncebrew/kaihen
make -C kaihen/libkaihen
make KAIHEN="$PWD/kaihen/libkaihen"              # in the SW2Transfer folder
```

Popups use [sw2-notify-lib](https://github.com/ItsNerisma/sw2-notify-lib) by
ItsNerisma, and compressed transfers use [zstd](https://github.com/facebook/zstd).
Both are in `third_party/`.

Licences for the bundled fonts and libraries are in `romfs/licenses/`.
