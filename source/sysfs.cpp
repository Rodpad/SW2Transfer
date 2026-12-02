// SW2Transfer: the read-only views of the firmware, the NAND SYSTEM partition
// and the game card (see sysfs.h).
//
// The system title part follows NS2-FWFTP (https://github.com/onijuiku-rgb/NS2-FWFTP):
// the title list comes from NCM, and each title's filesystem is opened by
// trying several methods, the one that worked first for the next title of the
// same kind. Its method lists are used here under its licence:
//
//   MIT License. Copyright (c) 2026 Onijuiku_
//   Permission is hereby granted, free of charge, to any person obtaining a copy
//   of this software and associated documentation files (the "Software"), to deal
//   in the Software without restriction, including without limitation the rights
//   to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
//   copies of the Software, and to permit persons to whom the Software is
//   furnished to do so, subject to the following conditions:
//   The above copyright notice and this permission notice shall be included in all
//   copies or substantial portions of the Software.
//   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
//   IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
//   FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
//   AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
//   LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
//   OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
//   SOFTWARE.
//
// RomFS is read here straight from the storage (no romfsdev mount), so reads
// are positional and need no lock, and nothing is held in memory but the
// 0x50-byte header: the plugin's heap is small.
#include "sysfs.h"
#include "net.h"
#include <algorithm>
#include <map>
#include <mutex>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __SWITCH__
#include <switch.h>
#include <kaihen.h>
#else
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace sysfs {

// Their own sources beside the SD card, not folders in it. ':' can't be in a
// file name on the SD card (FAT, exFAT), so these paths never hide a real one.
static const char* const ROOTS[] = {":firmware", ":nand", ":gamecard"};
static const char* const ROOT_NAMES[] = {"Firmware", "NAND (system)", "Game card"};
enum { FIRMWARE, NAND, CARD, AREAS };

static bool enabled() {
#ifdef __SWITCH__
  return true;
#else
  return getenv("SW2_SYSFS_TEST") != nullptr;
#endif
}

// "/:gamecard/secure/x.nca" -> CARD, rest "/secure/x.nca"; -1 if not a view.
static int area(const std::string& path, std::string* rest) {
  if (path.size() < 2 || path[0] != '/' || path[1] != ':' || !enabled()) return -1;
  size_t e = path.find('/', 1);
  std::string first = path.substr(1, e == std::string::npos ? std::string::npos : e - 1);
  for (int i = 0; i < AREAS; i++)
    if (first == ROOTS[i]) {
      if (rest) *rest = e == std::string::npos ? "/" : path.substr(e);
      return i;
    }
  return -1;
}

bool owns(const std::string& path) { return area(path, nullptr) >= 0; }

std::vector<Source> sources() {
  std::vector<Source> out;
  if (enabled())
    for (int i = 0; i < AREAS; i++) out.push_back({std::string("/") + ROOTS[i], ROOT_NAMES[i]});
  return out;
}

[[maybe_unused]] static std::vector<std::string> parts(const std::string& p) {
  std::vector<std::string> out;
  size_t i = 1;
  while (i < p.size()) {
    size_t j = p.find('/', i);
    if (j == std::string::npos) j = p.size();
    if (j > i) out.push_back(p.substr(i, j - i));
    i = j + 1;
  }
  return out;
}

struct MemReader : Reader {
  std::string s;
  explicit MemReader(std::string t) : s(std::move(t)) { size = (int64_t)s.size(); }
  int64_t read(int64_t off, void* buf, size_t len) override {
    if (off < 0) return -1;
    if (off >= size) return 0;
    size_t n = std::min<size_t>(len, (size_t)(size - off));
    memcpy(buf, s.data() + off, n);
    return (int64_t)n;
  }
};

#ifdef __SWITCH__
// ============================================================== Switch

static std::recursive_mutex mu;  // all the state below; Reader::read needs none

static std::string rcStr(Result rc) {
  // The code the system shows (2002-1001). Switch 2 sets other bits above
  // module and description, so only those two.
  char b[24];
  snprintf(b, sizeof b, "%04u-%04u", 2000 + R_MODULE(rc), R_DESCRIPTION(rc));
  return b;
}
// FS 2002-1001 PartitionNotFound: the NCA has no such section (most system
// modules have no RomFS).
static bool noPartition(Result rc) { return R_FAILED(rc) && R_MODULE(rc) == 2 && R_DESCRIPTION(rc) == 1001; }
static Result notAvailable() { return MAKERESULT(Module_Libnx, LibnxError_NotInitialized); }

// ---------------------------------------------------------------- probe.txt
static std::string probeText;
static void probe(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void probe(const char* fmt, ...) {
  if (probeText.empty())
    probeText = "SW2Transfer " APP_VERSION ": read-only views, every filesystem open attempt\nsystem version " +
                std::to_string(HOSVER_MAJOR(hosversionGet())) + "." + std::to_string(HOSVER_MINOR(hosversionGet())) + "." +
                std::to_string(HOSVER_MICRO(hosversionGet())) + "\n\n";
  if (probeText.size() > (256u << 10)) return;
  char line[FS_MAX_PATH + 200];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  probeText += line;
}

// ---------------------------------------------------------------- HEN
// The app (started by hbloader) can get a clone of HEN's FS session, which
// has HEN's permissions instead of ours. The plugin has no HEN session.
static Service henFs, henLdr;
static bool henTried = false, haveHenFs = false, haveLdr = false;
// kaiHEN's hbloader tells every NRO the system is 20.0.0, so libnx refuses
// 23.0.0+ commands (OpenDataStorageByPathForBatchRead, 2345-0037). Use the
// real version, keeping the loader's marker bits (as NS2-FWFTP does).
static void realHosVersion() {
  if (R_FAILED(setsysInitialize())) return;
  SetSysFirmwareVersion fw;
  if (R_SUCCEEDED(setsysGetFirmwareVersion(&fw))) {
    u32 old = hosversionGet(), real = MAKEHOSVERSION(fw.major, fw.minor, fw.micro);
    if (real > (old & 0x3FFFFFFF)) {
      hosversionSet(real | (old & 0xC0000000));
      probe("system version: the loader said %u.%u.%u, using the real %u.%u.%u\n", HOSVER_MAJOR(old), HOSVER_MINOR(old), HOSVER_MICRO(old),
            fw.major, fw.minor, fw.micro);
    }
  }
  setsysExit();
}
// HEN's command for a clone of its fsp-ldr session (kaiHEN's "loader root";
// newer than the devkit this builds with, so defined here).
static const u32 HEN_GET_LOADER_ROOT = 23;
// The ldr:ro session HEN's homebrew session is asked for on: the one hbloader
// passed (the app), or else one of our own from SM (the background plugin;
// kaiHEN may refuse it). serviceClose() is right for both.
static Result roSession(Service* out, const char** from) {
  *from = "hbloader's";
  Result rc = kaihenGetRoSession(out);
  if (R_SUCCEEDED(rc)) return rc;
  *from = "own";
  Handle h = INVALID_HANDLE;
  rc = smGetServiceOriginal(&h, smEncodeName("ldr:ro"));
  if (R_SUCCEEDED(rc)) serviceCreate(out, h);
  return rc;
}
static void henOpen() {
  if (henTried) return;
  henTried = true;
  realHosVersion();
  Service ro{}, hen{};
  const char* from;
  Result rc = roSession(&ro, &from);
  if (R_FAILED(rc)) { probe("ldr:ro (%s session): %s; no HEN homebrew session (only this program's own access)\n\n", from, rcStr(rc).c_str()); return; }
  rc = kaihenOpenHomebrewSession(&ro, &hen);
  serviceClose(&ro);
  if (R_FAILED(rc)) { probe("HEN homebrew session (on %s ldr:ro): %s (only this program's own access)\n\n", from, rcStr(rc).c_str()); return; }
  probe("HEN homebrew session (on %s ldr:ro): OK\n", from);
  Handle h = INVALID_HANDLE;
  rc = henGetFilesystemRoot(&hen, &h);
  if (R_SUCCEEDED(rc)) { serviceCreate(&henFs, h); haveHenFs = true; }
  Handle lh = INVALID_HANDLE;
  Result lrc = serviceDispatch(&hen, HEN_GET_LOADER_ROOT, .out_handle_attrs = {SfOutHandleAttr_HipcCopy}, .out_handles = &lh);
  if (R_SUCCEEDED(lrc)) { serviceCreate(&henLdr, lh); haveLdr = true; }
  serviceClose(&hen);
  probe("HEN fs root: %s, loader root: %s\n\n", R_SUCCEEDED(rc) ? "OK" : rcStr(rc).c_str(), R_SUCCEEDED(lrc) ? "OK" : rcStr(lrc).c_str());
}
// Our own fsp-ldr session, if this process may have one (the background
// plugin, whose permissions come from kaiHEN's bootstrap, might).
static Service ldrOwn;
static bool ldrOwnTried = false;
static Result ldrOwnRc = 0;
static Result ldrOwnOpen() {
  if (ldrOwnTried) return ldrOwnRc;
  ldrOwnTried = true;
  Handle h = INVALID_HANDLE;
  ldrOwnRc = smGetServiceOriginal(&h, smEncodeName("fsp-ldr"));
  if (R_SUCCEEDED(ldrOwnRc)) {
    serviceCreate(&ldrOwn, h);
    const u64 pid = 0;
    Result r = serviceDispatchIn(&ldrOwn, 2, pid, .in_send_pid = true);  // SetCurrentProcess
    probe("own fsp-ldr session: OK, SetCurrentProcess %s\n\n", R_SUCCEEDED(r) ? "OK" : rcStr(r).c_str());
  } else probe("own fsp-ldr session: %s\n\n", rcStr(ldrOwnRc).c_str());
  return ldrOwnRc;
}
// fsp-ldr OpenCodeFileSystem on HEN's loader root: a program's ExeFS (the
// Switch 2 layout, as kaiHEN sends it; from NS2-FWFTP).
static Result ldrOpenCode(Service* ldr, u64 id, u32 attr, FsFileSystem* out) {
  const struct { u8 attr; u8 storage; u8 pad[6]; u64 id; } in = {(u8)attr, NcmStorageId_BuiltInSystem, {0}, id};
  static u8 codeInfo[0x1a4];
  return serviceDispatchIn(ldr, 0, in, .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_Out},
                           .buffers = {{codeInfo, sizeof codeInfo}}, .out_num_objects = 1, .out_objects = &out->s);
}
// Another clone of HEN's FS session, for requests that may get a session
// closed (the shared one above serves the system titles and NAND).
static bool henHanded = false;  // henFs came from the app (the background plugin)
static Result henFsClone(Service* out) {
  if (henHanded) {
    // A copy of the session the app handed over: the same object, so HEN's
    // permissions (never SetCurrentProcess on it: that would change HEN's).
    Handle c = INVALID_HANDLE;
    Result rc = cmifCloneCurrentObject(henFs.session, &c);
    if (R_SUCCEEDED(rc)) serviceCreate(out, c);
    return rc;
  }
  Service ro{}, hen{};
  const char* from;
  Result rc = roSession(&ro, &from);
  if (R_FAILED(rc)) return rc;
  rc = kaihenOpenHomebrewSession(&ro, &hen);
  serviceClose(&ro);
  if (R_FAILED(rc)) return rc;
  Handle h = INVALID_HANDLE;
  rc = henGetFilesystemRoot(&hen, &h);
  serviceClose(&hen);
  if (R_SUCCEEDED(rc)) serviceCreate(out, h);
  return rc;
}
// fsp-srv commands sent on HEN's session (as libnx sends them on ours).
struct HenPath { char p[FS_MAX_PATH]; explicit HenPath(const char* s) { memset(p, 0, sizeof p); strncpy(p, s, sizeof p - 1); } };
static Result henWithId(u64 id, u32 type, u32 attr, const char* path, FsFileSystem* out) {
  if (!haveHenFs) return notAvailable();
  HenPath p(path);
  const struct { u32 attr; u32 type; u64 id; } in = {attr, type, id};
  return serviceDispatchIn(&henFs, 10, in, .buffer_attrs = {SfBufferAttr_HipcPointer | SfBufferAttr_In},
                           .buffers = {{p.p, sizeof p.p}}, .out_num_objects = 1, .out_objects = &out->s);
}
static Result henProgramId(u64 id, FsStorage* out) {
  if (!haveHenFs) return notAvailable();
  return serviceDispatchIn(&henFs, 201, id, .out_num_objects = 1, .out_objects = &out->s);
}
static Result henPathBatch(const char* path, u32 type, u32 attr, FsStorage* out) {
  if (!haveHenFs) return notAvailable();
  HenPath p(path);
  const struct { u32 attr; u32 type; } in = {attr, type};
  return serviceDispatchIn(&henFs, 213, in, .buffer_attrs = {SfBufferAttr_HipcPointer | SfBufferAttr_In},
                           .buffers = {{p.p, sizeof p.p}}, .out_num_objects = 1, .out_objects = &out->s);
}
// ---------------------------------------------------------------- FsFileSystem views
struct FsHolder {  // kept alive by everyone using it (readers too)
  FsFileSystem fs;
  explicit FsHolder(const FsFileSystem& f) : fs(f) {}
  ~FsHolder() { fsFsClose(&fs); }
};
using FsRef = std::shared_ptr<FsHolder>;
struct FsPath { char p[FS_MAX_PATH]; explicit FsPath(const std::string& s) { memset(p, 0, sizeof p); strncpy(p, s.c_str(), sizeof p - 1); } };

static vfs::Kind fsStat(FsFileSystem* fs, const std::string& inner, int64_t* size) {
  if (inner == "/") return vfs::DIR_;
  FsPath p(inner);
  FsDirEntryType t;
  if (R_FAILED(fsFsGetEntryType(fs, p.p, &t))) return vfs::NONE;
  if (t == FsDirEntryType_Dir) return vfs::DIR_;
  if (size) {
    *size = 0;
    FsFile f;
    if (R_SUCCEEDED(fsFsOpenFile(fs, p.p, FsOpenMode_Read, &f))) { s64 s = 0; fsFileGetSize(&f, &s); *size = s; fsFileClose(&f); }
  }
  return vfs::FILE_;
}
static int64_t fsTime(FsFileSystem* fs, const std::string& inner) {
  FsTimeStampRaw ts;
  memset(&ts, 0, sizeof ts);
  FsPath p(inner);
  return R_SUCCEEDED(fsFsGetFileTimeStampRaw(fs, p.p, &ts)) && ts.is_valid ? (int64_t)ts.modified : 0;
}
static bool fsList(FsFileSystem* fs, const std::string& inner, std::vector<vfs::Entry>& out, std::string& err, bool times) {
  FsPath p(inner);
  FsDir d;
  Result rc = fsFsOpenDirectory(fs, p.p, FsDirOpenMode_ReadDirs | FsDirOpenMode_ReadFiles, &d);
  if (R_FAILED(rc)) { err = "cannot open folder: error " + rcStr(rc); return false; }
  std::vector<FsDirectoryEntry> buf(64);
  for (;;) {
    s64 n = 0;
    rc = fsDirRead(&d, &n, buf.size(), buf.data());
    if (R_FAILED(rc)) { err = "cannot read folder: error " + rcStr(rc); fsDirClose(&d); return false; }
    if (n <= 0) break;
    for (s64 i = 0; i < n; i++) out.push_back({buf[i].name, buf[i].type == FsDirEntryType_Dir, buf[i].file_size});
  }
  fsDirClose(&d);
  if (times)
    for (auto& e : out) {
      FsTimeStampRaw ts;
      memset(&ts, 0, sizeof ts);
      FsPath ep(inner == "/" ? "/" + e.name : inner + "/" + e.name);
      if (R_SUCCEEDED(fsFsGetFileTimeStampRaw(fs, ep.p, &ts)) && ts.is_valid) { e.created = (int64_t)ts.created; e.modified = (int64_t)ts.modified; }
    }
  return true;
}
struct FsReader : Reader {
  std::shared_ptr<void> keep;  // the filesystem it came from
  FsFile f;
  bool isOpen = false;
  ~FsReader() override { if (isOpen) fsFileClose(&f); }
  int64_t read(int64_t off, void* buf, size_t len) override {
    u64 got = 0;
    if (R_FAILED(fsFileRead(&f, off, buf, len, FsReadOption_None, &got))) return -1;
    return (int64_t)got;
  }
};
static std::unique_ptr<Reader> fsOpen(FsFileSystem* fs, std::shared_ptr<void> keep, const std::string& inner, std::string& err) {
  if (fsStat(fs, inner, nullptr) == vfs::DIR_) { err = "is a folder"; return nullptr; }
  auto r = std::make_unique<FsReader>();
  FsPath p(inner);
  Result rc = fsFsOpenFile(fs, p.p, FsOpenMode_Read, &r->f);
  if (R_FAILED(rc)) { err = "cannot open: error " + rcStr(rc); return nullptr; }
  r->isOpen = true;
  s64 s = 0;
  fsFileGetSize(&r->f, &s);
  r->size = s;
  r->keep = std::move(keep);
  return r;
}

// ---------------------------------------------------------------- own sessions
// On Switch 2 the file system service has closed the session on a request it
// didn't accept (game card: IsGameCardInserted on system 20.0.0, 2001-0123).
// On the session everything shares, that cut the SD card off until the
// program restarted. So the NAND and game card requests go over sessions of
// their own (not domains): if one is closed, only that view stops working.
static bool sessionClosed(Result rc) { return R_FAILED(rc) && R_MODULE(rc) == 1 && R_DESCRIPTION(rc) == 123; }
static Result ownFsSession(Service* out) {
  Handle h = INVALID_HANDLE;
  Result rc = smGetServiceOriginal(&h, smEncodeName("fsp-srv"));
  if (R_FAILED(rc)) return rc;
  serviceCreate(out, h);
  const u64 pid = 0;  // filled in by the kernel (in_send_pid)
  rc = serviceDispatchIn(out, 1, pid, .in_send_pid = true);  // SetCurrentProcess, as libnx does
  if (R_FAILED(rc)) serviceClose(out);
  return rc;
}
// The routes NAND and game card requests can take, each on a session of its own:
// ours; a copy of the FS root kaiHEN's bootstrap gave the background plugin
// (bootstrap permissions); a clone of HEN's (the app, started by hbloader).
enum { ROUTE_OWN, ROUTE_ROOT, ROUTE_HEN, ROUTES };
static const char* const ROUTE_NAMES[] = {"", "bootstrap FS root: ", "HEN fs: "};
static Service rootCopy;  // never sent requests itself: each request gets a copy of it
static bool haveRootCopy = false;
static Result rootCopyRc = MAKERESULT(Module_Libnx, LibnxError_NotFound);
void captureRoot() {
  // The bootstrap's FS root is our fsp-srv override until fsInitialize makes it
  // the shared domain session; a copy taken now stays a plain session.
  Handle h = smGetServiceOverride(smEncodeName("fsp-srv"));
  if (h == INVALID_HANDLE) return;
  Handle c = INVALID_HANDLE;
  rootCopyRc = cmifCloneCurrentObject(h, &c);
  if (R_SUCCEEDED(rootCopyRc)) { serviceCreate(&rootCopy, c); haveRootCopy = true; }
}
static Result routeSession(int route, Service* out) {
  if (route == ROUTE_OWN) return ownFsSession(out);
  if (route == ROUTE_HEN) return henFsClone(out);
  if (!haveRootCopy) return rootCopyRc;
  Handle c = INVALID_HANDLE;
  Result rc = cmifCloneCurrentObject(rootCopy.session, &c);
  if (R_FAILED(rc)) return rc;
  serviceCreate(out, c);
  const u64 pid = 0;
  rc = serviceDispatchIn(out, 1, pid, .in_send_pid = true);  // SetCurrentProcess
  if (R_FAILED(rc)) serviceClose(out);
  return rc;
}
static Result logged(Result rc, const char* what) {
  probe("  %-66s -> %s\n", what, R_SUCCEEDED(rc) ? "OK" : rcStr(rc).c_str());
  return rc;
}

// ---------------------------------------------------------------- NAND SYSTEM
static FsRef nandFs;
static Result nandRc = 0;
static FsRef nand(std::string& err) {
  if (!nandFs && !nandRc) {
    probe("NAND SYSTEM partition (each route on a session of its own)\n");
    FsFileSystem fs;
    Result rc = notAvailable();
    for (int route = 0; route < ROUTES; route++) {
      Service srv;
      char what[96];
      snprintf(what, sizeof what, "%sGetService(fsp-srv), SetCurrentProcess", ROUTE_NAMES[route]);
      if (R_FAILED(rc = logged(routeSession(route, &srv), what))) continue;
      HenPath p("");
      const u32 part = FsBisPartitionId_System;
      snprintf(what, sizeof what, "%sOpenBisFileSystem(System)", ROUTE_NAMES[route]);
      rc = logged(serviceDispatchIn(&srv, 11, part, .buffer_attrs = {SfBufferAttr_HipcPointer | SfBufferAttr_In},
                                    .buffers = {{p.p, sizeof p.p}}, .out_num_objects = 1, .out_objects = &fs.s),
                  what);
      serviceClose(&srv);  // the filesystem has a session of its own
      if (R_SUCCEEDED(rc)) break;
    }
    probe("\n");
    if (R_SUCCEEDED(rc)) nandFs = std::make_shared<FsHolder>(fs);
    else { nandRc = rc; logf("NAND SYSTEM partition: cannot open (error %s)", rcStr(rc).c_str()); }
  }
  if (!nandFs) err = "the NAND SYSTEM partition can't be opened: error " + rcStr(nandRc) + (sessionClosed(nandRc) ? " (the system closed the connection)" : "") + " (see probe.txt in Firmware)";
  return nandFs;
}

// ---------------------------------------------------------------- game card
// On Switch 2 IDeviceOperator has no game card commands (switchbrew tags
// 200-226 [S1]); asking IsGameCardInserted gets the session closed. The
// card's partitions still open with fsp-srv 31 (OpenGameCardFileSystem),
// which needs the card's handle. NCM gives it: the paths of the card's
// contents are "@GcS<handle, 8 hex digits>:/...". So: NCM's GameCard content
// storage says whether a card is in (and which), and the partitions open
// with the handle from its path.
static const char* const PARTS[] = {"update", "normal", "secure", "logo"};
enum { NPARTS = 4 };
static bool cardIn = false, cardNcm = false, cardLogged = false;
static u32 cardHandle = 0;
static double cardChecked = -10;
static std::string cardWhy;     // why there is no card (or why it can't be read)
static FsRef cardFs[NPARTS];
static Result cardRc[NPARTS];
static int cardRoute = -1;      // the session kind that opened a partition: 0 own, 1 HEN clone

// The handle in a content path ("@GcS0000a1b2:/x.nca" -> 0xa1b2).
static bool handleFromPath(const char* path, u32* out) {
  if (strncmp(path, "@Gc", 3) || !path[3]) return false;
  char hex[9];
  memcpy(hex, path + 4, 8);
  hex[8] = 0;
  if (strlen(hex) != 8 || path[12] != ':') return false;
  char* end = nullptr;
  unsigned long v = strtoul(hex, &end, 16);
  if (!end || *end) return false;
  *out = (u32)v;
  return true;
}

// Is a card in, and which (its handle)? Asked of NCM at most once a second.
static bool cardRefresh(std::string& err) {
  if (nowSec() - cardChecked >= 1.0) {
    cardChecked = nowSec();
    bool in = false;
    u32 h = 0;
    std::string why = "no game card inserted";
    if (!cardNcm) {
      Result rc = ncmInitialize();
      if (R_SUCCEEDED(rc)) cardNcm = true;
      else why = "the content manager (NCM) can't be opened: error " + rcStr(rc);
    }
    // The card's content IDs come from its metadata database (listing the
    // content storage itself fails on a card: 2005-0190); its path for one
    // of them carries the handle.
    NcmContentMetaDatabase db;
    NcmContentStorage gcs;
    bool dbOpen = false, csOpen2 = false;
    Result rc = cardNcm ? ncmOpenContentMetaDatabase(&db, NcmStorageId_GameCard) : notAvailable();
    dbOpen = R_SUCCEEDED(rc);
    if (!cardLogged) { probe("Game card (NCM GameCard storage, then fsp-srv 31 with the handle in its paths)\n"); logged(rc, "OpenContentMetaDatabase(GameCard)"); }
    if (R_FAILED(rc) && cardNcm) why = "no game card inserted (NCM: error " + rcStr(rc) + ")";
    NcmContentMetaKey key;
    s32 total = 0, written = 0;
    if (R_SUCCEEDED(rc)) {
      rc = ncmContentMetaDatabaseList(&db, &total, &written, &key, 1, NcmContentMetaType_Unknown, 0, 0, UINT64_MAX, NcmContentInstallType_Full);
      if (R_SUCCEEDED(rc) && written < 1) rc = MAKERESULT(Module_Libnx, LibnxError_NotFound);
      if (!cardLogged || R_FAILED(rc)) logged(rc, "ContentMetaDatabase List");
      if (R_FAILED(rc)) why = "the card's titles can't be listed: error " + rcStr(rc);
    }
    NcmContentInfo info[8];
    s32 count = 0;
    if (R_SUCCEEDED(rc)) {
      rc = ncmContentMetaDatabaseListContentInfo(&db, &count, info, 8, &key, 0);
      if (R_SUCCEEDED(rc) && count < 1) rc = MAKERESULT(Module_Libnx, LibnxError_NotFound);
      if (!cardLogged || R_FAILED(rc)) logged(rc, "ListContentInfo");
      if (R_FAILED(rc)) why = "the card's contents can't be listed: error " + rcStr(rc);
    }
    if (R_SUCCEEDED(rc)) {
      rc = ncmOpenContentStorage(&gcs, NcmStorageId_GameCard);
      csOpen2 = R_SUCCEEDED(rc);
      if (!cardLogged || R_FAILED(rc)) logged(rc, "OpenContentStorage(GameCard)");
      if (R_FAILED(rc)) why = "the card's content storage can't be opened: error " + rcStr(rc);
    }
    if (R_SUCCEEDED(rc)) {
      char path[FS_MAX_PATH] = {0};
      rc = ncmContentStorageGetPath(&gcs, path, sizeof path, &info[0].content_id);
      if (!cardLogged || R_FAILED(rc)) logged(rc, "GetPath");
      if (R_SUCCEEDED(rc)) {
        if (handleFromPath(path, &h)) in = true;
        else why = std::string("the card's handle isn't in its content path (") + path + ")";
        if (!cardLogged || h != cardHandle) probe("  title %016lx, content path %s\n", key.id, path);
      } else why = "the card's content path can't be read: error " + rcStr(rc);
    }
    if (csOpen2) ncmContentStorageClose(&gcs);
    if (dbOpen) ncmContentMetaDatabaseClose(&db);
    cardLogged = true;
    if (!in || !cardIn || h != cardHandle) {  // taken out or changed: reopen the partitions
      for (int i = 0; i < NPARTS; i++) { cardFs[i].reset(); cardRc[i] = 0; }
      if (in) probe("  card inserted, handle 0x%x\n", h);
    }
    cardIn = in;
    cardHandle = in ? h : 0;
    cardWhy = why;
  }
  if (!cardIn) err = cardWhy;
  return cardIn;
}

// fsp-srv 31 OpenGameCardFileSystem on a session of its own (each route in
// turn), so a refusal can't take anything else.
static Result cardOpenPart(int route, int i, FsFileSystem* fs) {
  Service srv;
  Result rc = routeSession(route, &srv);
  if (R_FAILED(rc)) return rc;
  const struct { u32 handle; u32 partition; } in = {cardHandle, (u32)i};
  rc = serviceDispatchIn(&srv, 31, in, .out_num_objects = 1, .out_objects = &fs->s);
  serviceClose(&srv);  // the filesystem has a session of its own
  return rc;
}
static FsRef cardPart(int i, std::string& err) {
  if (!cardRefresh(err)) return nullptr;
  if (!cardFs[i] && !cardRc[i]) {
    FsFileSystem fs;
    Result rc = notAvailable();
    for (int route = cardRoute >= 0 ? cardRoute : 0; route < ROUTES; route++) {
      char what[96];
      snprintf(what, sizeof what, "%sOpenGameCardFileSystem(0x%x, %s)", ROUTE_NAMES[route], cardHandle, PARTS[i]);
      rc = logged(cardOpenPart(route, i, &fs), what);
      if (R_SUCCEEDED(rc)) { cardRoute = route; break; }
      if (cardRoute >= 0) break;  // the route that worked before: no other to try
    }
    if (R_SUCCEEDED(rc)) cardFs[i] = std::make_shared<FsHolder>(fs);
    else cardRc[i] = rc;
  }
  if (!cardFs[i]) err = std::string("the card's ") + PARTS[i] + " partition can't be opened: error " + rcStr(cardRc[i]) +
                        (sessionClosed(cardRc[i]) ? " (the system closed the connection)" : "");
  return cardFs[i];
}
static int partIndex(const std::string& name) {
  for (int i = 0; i < NPARTS; i++) if (name == PARTS[i]) return i;
  return -1;
}

// ---------------------------------------------------------------- system titles
struct Title {
  u64 id;
  u32 version;
  u8 type;  // NcmContentMetaType_SystemProgram or _SystemData
  NcmContentId cid;
  s64 size;
  std::string path;  // content path, for the by-path open methods
  std::string cidHex;
};
static std::vector<Title> titles;
static bool titlesTried = false;
static std::string titlesErr;
static NcmContentStorage cs;
static bool csOpen = false;
static std::string indexText;

static void loadTitles() {
  if (titlesTried) return;
  titlesTried = true;
  Result rc = ncmInitialize();
  NcmContentMetaDatabase db;
  bool dbOpen = false;
  if (R_SUCCEEDED(rc)) { rc = ncmOpenContentMetaDatabase(&db, NcmStorageId_BuiltInSystem); dbOpen = R_SUCCEEDED(rc); }
  if (R_SUCCEEDED(rc)) { rc = ncmOpenContentStorage(&cs, NcmStorageId_BuiltInSystem); csOpen = R_SUCCEEDED(rc); }
  std::vector<NcmContentMetaKey> keys;
  s32 total = 0, written = 0;
  if (R_SUCCEEDED(rc)) {
    keys.resize(2048);
    rc = ncmContentMetaDatabaseList(&db, &total, &written, keys.data(), keys.size(), NcmContentMetaType_Unknown, 0, 0,
                                    UINT64_MAX, NcmContentInstallType_Full);
  }
  if (R_FAILED(rc)) {
    titlesErr = "the system title list can't be read: error " + rcStr(rc);
    logf("firmware view: %s", titlesErr.c_str());
    probe("System titles (NCM BuiltInSystem): error %s\n\n", rcStr(rc).c_str());
  }
  for (s32 i = 0; R_SUCCEEDED(rc) && i < written; i++) {
    const NcmContentMetaKey& k = keys[i];
    NcmContentType ct;
    if (k.type == NcmContentMetaType_SystemProgram) ct = NcmContentType_Program;
    else if (k.type == NcmContentMetaType_SystemData) ct = NcmContentType_Data;
    else continue;
    Title t;
    t.id = k.id; t.version = k.version; t.type = k.type; t.size = 0;
    if (R_FAILED(ncmContentMetaDatabaseGetContentIdByType(&db, &t.cid, &k, ct))) continue;
    char path[FS_MAX_PATH] = {0};
    if (R_FAILED(ncmContentStorageGetPath(&cs, path, sizeof path, &t.cid))) continue;
    t.path = path;
    ncmContentStorageGetSizeFromContentId(&cs, &t.size, &t.cid);
    char hex[33];
    for (int j = 0; j < 16; j++) snprintf(hex + j * 2, 3, "%02x", t.cid.c[j]);
    t.cidHex = hex;
    titles.push_back(std::move(t));
  }
  if (dbOpen) ncmContentMetaDatabaseClose(&db);
  std::sort(titles.begin(), titles.end(), [](const Title& a, const Title& b) { return a.id < b.id; });
  titles.shrink_to_fit();

  char line[200];
  indexText = "SW2Transfer: installed system titles (NAND, BuiltInSystem)\n";
  if (!titlesErr.empty()) indexText += titlesErr + "\n";
  snprintf(line, sizeof line, "titles: %d%s\n\n%-16s  %-7s  %-10s  %-32s  %s\n", (int)titles.size(),
           total > written ? " (list cut short)" : "", "id", "type", "version", "content id", "nca size");
  indexText += line;
  for (auto& t : titles) {
    snprintf(line, sizeof line, "%016lx  %-7s  %-10u  %s  %ld\n", t.id, t.type == NcmContentMetaType_SystemProgram ? "program" : "data",
             t.version, t.cidHex.c_str(), (long)t.size);
    indexText += line;
  }
  logf("firmware view: %d system titles", (int)titles.size());
}
static Title* findTitle(const std::string& hex) {
  if (hex.size() != 16) return nullptr;
  char* end = nullptr;
  u64 id = strtoull(hex.c_str(), &end, 16);
  if (!end || *end) return nullptr;
  for (auto& t : titles) if (t.id == id) return &t;
  return nullptr;
}
static std::string rawName(const Title& t) {
  char b[64];
  snprintf(b, sizeof b, "%016lx_%s.nca", t.id, t.cidHex.c_str());
  return b;
}

// Open methods (NS2-FWFTP's lists).
enum MethodKind { M_WITH_ID, M_WITH_PATCH, M_DATA_ID, M_PROGRAM_ID, M_PATH_BATCH, M_HEN_WITH_ID, M_HEN_PROGRAM_ID, M_HEN_PATH_BATCH, M_LDR_CODE, M_LDR_OWN };
struct Method { MethodKind kind; u32 type; u32 attr; };
static const Method EXEFS_METHODS[] = {
    {M_LDR_CODE, 0, 1}, {M_LDR_CODE, 0, 0xF}, {M_LDR_CODE, 0, 0},
    {M_LDR_OWN, 0, 1}, {M_LDR_OWN, 0, 0xF}, {M_LDR_OWN, 0, 0},
    {M_WITH_ID, 0, 1}, {M_WITH_ID, 0, 0xF}, {M_WITH_ID, 0, 0}, {M_WITH_PATCH, 0, 0},
    {M_HEN_WITH_ID, 0, 1}, {M_HEN_WITH_ID, 0, 0xF}, {M_HEN_WITH_ID, 0, 0},
};
static const Method PROGRAM_ROMFS_METHODS[] = {
    {M_PATH_BATCH, 1, 1}, {M_PATH_BATCH, 1, 0xF}, {M_PATH_BATCH, 1, 0},
    {M_PATH_BATCH, 6, 1}, {M_PATH_BATCH, 6, 0xF}, {M_PATH_BATCH, 6, 0},
    {M_HEN_PATH_BATCH, 1, 1}, {M_HEN_PATH_BATCH, 1, 0xF}, {M_HEN_PATH_BATCH, 1, 0},
    {M_HEN_PATH_BATCH, 6, 1}, {M_HEN_PATH_BATCH, 6, 0xF},
    {M_HEN_WITH_ID, 1, 1}, {M_HEN_WITH_ID, 1, 0xF}, {M_HEN_WITH_ID, 6, 1}, {M_HEN_WITH_ID, 6, 0xF},
    {M_HEN_PROGRAM_ID, 0, 0},
    {M_WITH_ID, 1, 1}, {M_WITH_ID, 1, 0xF}, {M_WITH_ID, 1, 0},
    {M_WITH_ID, 6, 1}, {M_WITH_ID, 6, 0xF}, {M_WITH_ID, 6, 0},
    {M_WITH_PATCH, 1, 0}, {M_PROGRAM_ID, 0, 0},
};
static const Method DATA_ROMFS_METHODS[] = {
    {M_DATA_ID, 0, 0},
    {M_WITH_ID, 6, 1}, {M_WITH_ID, 6, 0xF}, {M_WITH_ID, 6, 0},
    {M_WITH_ID, 1, 1}, {M_WITH_ID, 1, 0xF}, {M_WITH_ID, 1, 0},
    {M_PATH_BATCH, 6, 1}, {M_PATH_BATCH, 6, 0xF}, {M_PATH_BATCH, 6, 0},
    {M_PATH_BATCH, 1, 1}, {M_PATH_BATCH, 1, 0xF}, {M_PATH_BATCH, 1, 0},
    {M_HEN_WITH_ID, 6, 1}, {M_HEN_WITH_ID, 6, 0xF}, {M_HEN_PATH_BATCH, 6, 1}, {M_HEN_PATH_BATCH, 6, 0xF},
};
struct MethodList { const Method* m; int count; };
static const MethodList LISTS[] = {
    {EXEFS_METHODS, (int)(sizeof EXEFS_METHODS / sizeof *EXEFS_METHODS)},
    {PROGRAM_ROMFS_METHODS, (int)(sizeof PROGRAM_ROMFS_METHODS / sizeof *PROGRAM_ROMFS_METHODS)},
    {DATA_ROMFS_METHODS, (int)(sizeof DATA_ROMFS_METHODS / sizeof *DATA_ROMFS_METHODS)},
};
static int best[3] = {-1, -1, -1};  // per list: the method that worked last

static std::string describe(const Method& m) {
  char b[96];
  switch (m.kind) {
    case M_WITH_ID: snprintf(b, sizeof b, "OpenFileSystemWithId type=%u attr=0x%x", m.type, m.attr); break;
    case M_WITH_PATCH: snprintf(b, sizeof b, "OpenFileSystemWithPatch type=%u", m.type); break;
    case M_DATA_ID: snprintf(b, sizeof b, "OpenDataStorageByDataId (romfs)"); break;
    case M_PROGRAM_ID: snprintf(b, sizeof b, "OpenDataStorageByProgramId (romfs)"); break;
    case M_PATH_BATCH: snprintf(b, sizeof b, "OpenDataStorageByPathForBatchRead type=%u attr=0x%x (romfs)", m.type, m.attr); break;
    case M_HEN_WITH_ID: snprintf(b, sizeof b, "HEN fs: OpenFileSystemWithId type=%u attr=0x%x", m.type, m.attr); break;
    case M_HEN_PROGRAM_ID: snprintf(b, sizeof b, "HEN fs: OpenDataStorageByProgramId (romfs)"); break;
    case M_HEN_PATH_BATCH: snprintf(b, sizeof b, "HEN fs: OpenDataStorageByPathForBatchRead type=%u attr=0x%x (romfs)", m.type, m.attr); break;
    case M_LDR_CODE: snprintf(b, sizeof b, "HEN loader: OpenCodeFileSystem attr=0x%x (exefs)", m.attr); break;
    case M_LDR_OWN: snprintf(b, sizeof b, "own fsp-ldr: OpenCodeFileSystem attr=0x%x (exefs)", m.attr); break;
  }
  return b;
}

enum { SUB_EXEFS, SUB_ROMFS };
static const char* const SUBS[] = {"exefs", "romfs"};

// RomFS level-3 header (the start of the data storage).
struct RomHdr { u64 headerSize, dirHashOff, dirHashSize, dirOff, dirSize, fileHashOff, fileHashSize, fileOff, fileSize, dataOff; };
static const u32 ROM_NONE = 0xFFFFFFFF;

// An opened title filesystem: a FsFileSystem, or a RomFS storage read directly.
struct Mount {
  bool isFs = false, isRom = false;
  FsFileSystem fs;
  FsStorage st;
  RomHdr h;
  ~Mount() {
    if (isFs) fsFsClose(&fs);
    if (isRom) fsStorageClose(&st);
  }
};
using MountRef = std::shared_ptr<Mount>;

static Result tryMethod(const Method& m, const Title& t, Mount& out) {
  if (m.kind == M_WITH_ID || m.kind == M_WITH_PATCH || m.kind == M_HEN_WITH_ID || m.kind == M_LDR_CODE || m.kind == M_LDR_OWN) {
    Result rc = m.kind == M_LDR_CODE ? (haveLdr ? ldrOpenCode(&henLdr, t.id, m.attr, &out.fs) : notAvailable())
              : m.kind == M_LDR_OWN ? (R_SUCCEEDED(ldrOwnOpen()) ? ldrOpenCode(&ldrOwn, t.id, m.attr, &out.fs) : ldrOwnRc)
              : m.kind == M_WITH_ID ? fsOpenFileSystemWithId(&out.fs, t.id, (FsFileSystemType)m.type, t.path.c_str(), (FsContentAttributes)m.attr)
              : m.kind == M_WITH_PATCH ? fsOpenFileSystemWithPatch(&out.fs, t.id, (FsFileSystemType)m.type)
              : henWithId(t.id, m.type, m.attr, t.path.c_str(), &out.fs);
    if (R_SUCCEEDED(rc)) out.isFs = true;
    return rc;
  }
  Result rc;
  if (m.kind == M_DATA_ID) rc = fsOpenDataStorageByDataId(&out.st, t.id, NcmStorageId_BuiltInSystem);
  else if (m.kind == M_PROGRAM_ID) rc = fsOpenDataStorageByProgramId(&out.st, t.id);
  else if (m.kind == M_HEN_PROGRAM_ID) rc = henProgramId(t.id, &out.st);
  else if (m.kind == M_HEN_PATH_BATCH) rc = henPathBatch(t.path.c_str(), m.type, m.attr, &out.st);
  else {
    // IStorageForBatchRead keeps IStorage's Read (0) and GetSize (4), all that is used here.
    FsStorageForBatchRead batch;
    rc = fsOpenDataStorageByPathForBatchRead(&batch, t.path.c_str(), (FsContentAttributes)m.attr, (FsFileSystemType)m.type);
    if (R_SUCCEEDED(rc)) out.st.s = batch.s;
  }
  if (R_FAILED(rc)) return rc;
  out.isRom = true;
  rc = fsStorageRead(&out.st, 0, &out.h, sizeof out.h);
  if (R_SUCCEEDED(rc) && out.h.headerSize != sizeof(RomHdr)) rc = MAKERESULT(Module_Libnx, LibnxError_BadInput);  // not a RomFS
  if (R_FAILED(rc)) { fsStorageClose(&out.st); out.isRom = false; }
  return rc;
}

// Opens t's sub filesystem, trying each method; the one that worked last first.
static Result openTitle(const Title& t, int sub, Mount& out, bool quiet) {
  henOpen();  // its methods are in the lists
  int li = sub == SUB_EXEFS ? 0 : t.type == NcmContentMetaType_SystemData ? 2 : 1;
  const MethodList& L = LISTS[li];
  int b = best[li];
  if (!quiet) probe("%016lx %s (%s, path %s)\n", t.id, SUBS[sub], t.type == NcmContentMetaType_SystemData ? "data" : "program", t.path.c_str());
  Result rc = notAvailable();
  for (int k = -1; k < L.count; k++) {
    int i = k < 0 ? b : k;
    if (i < 0 || (k >= 0 && i == b)) continue;
    rc = tryMethod(L.m[i], t, out);
    if (!quiet || (R_FAILED(rc) && k >= 0)) {
      if (quiet) { quiet = false; probe("%016lx %s (reopen)\n", t.id, SUBS[sub]); }
      probe("  %-66s -> %s\n", describe(L.m[i]).c_str(), R_SUCCEEDED(rc) ? "OK" : rcStr(rc).c_str());
    }
    if (R_SUCCEEDED(rc)) {
      if (b != i) logf("firmware view: %s opens with %s", SUBS[sub], describe(L.m[i]).c_str());
      best[li] = i;
      return 0;
    }
    if (k < 0 && noPartition(rc)) {  // the method known to work says there is no such section
      if (!quiet) probe("  (no %s in this title)\n", SUBS[sub]);
      return rc;
    }
  }
  return rc;
}

// A few title filesystems stay open (least recently used closed first);
// readers keep theirs open while they need it.
#ifdef SW2_PLUGIN
static const size_t MAX_MOUNTS = 3;
#else
static const size_t MAX_MOUNTS = 8;
#endif
struct MountSlot { MountRef m; uint64_t used; };
static std::map<std::pair<u64, int>, MountSlot> mounts;
static std::map<std::pair<u64, int>, Result> mountFailed;
static std::map<std::pair<u64, int>, bool> probed;
static uint64_t mountTick = 0;

static MountRef mountGet(const Title& t, int sub, std::string& err) {
  auto key = std::make_pair(t.id, sub);
  auto f = mountFailed.find(key);
  if (f != mountFailed.end()) {
    err = noPartition(f->second) ? std::string("this title has no ") + SUBS[sub]
                                 : std::string(SUBS[sub]) + " can't be opened: error " + rcStr(f->second) + " (see probe.txt in Firmware)";
    return nullptr;
  }
  auto it = mounts.find(key);
  if (it != mounts.end()) { it->second.used = ++mountTick; return it->second.m; }
  while (mounts.size() >= MAX_MOUNTS) {
    auto old = mounts.begin();
    for (auto i = mounts.begin(); i != mounts.end(); ++i) if (i->second.used < old->second.used) old = i;
    mounts.erase(old);
  }
  auto m = std::make_shared<Mount>();
  bool quiet = probed[key];
  probed[key] = true;
  Result rc = openTitle(t, sub, *m, quiet);
  if (R_FAILED(rc)) {
    mountFailed[key] = rc;
    if (!noPartition(rc)) logf("firmware view: %016lx %s: every open method failed (last error %s)", (unsigned long)t.id, SUBS[sub], rcStr(rc).c_str());
    return mountGet(t, sub, err);  // (the message)
  }
  mounts[key] = {m, ++mountTick};
  return m;
}

// ---------------------------------------------------------------- RomFS
struct RomEnt { u32 parent = 0, sibling = ROM_NONE, child = ROM_NONE, childFile = ROM_NONE, next = ROM_NONE; u64 off = 0, size = 0; std::string name; };
static bool romRead(Mount* m, u64 off, void* buf, size_t len) { return R_SUCCEEDED(fsStorageRead(&m->st, off, buf, len)); }
static bool romEntry(Mount* m, bool dir, u32 at, RomEnt& e) {
  u64 tableSize = dir ? m->h.dirSize : m->h.fileSize, tableOff = dir ? m->h.dirOff : m->h.fileOff;
  size_t head = dir ? 0x18 : 0x20;
  if ((u64)at + head > tableSize) return false;
  unsigned char b[0x20 + 0x300];
  size_t n = (size_t)std::min<u64>(sizeof b, tableSize - at);
  if (!romRead(m, tableOff + at, b, n)) return false;
  u32 nameLen;
  if (dir) {
    u32 v[6];
    memcpy(v, b, sizeof v);
    e.parent = v[0]; e.sibling = v[1]; e.child = v[2]; e.childFile = v[3]; e.next = v[4]; nameLen = v[5];
  } else {
    memcpy(&e.parent, b, 4); memcpy(&e.sibling, b + 4, 4); memcpy(&e.off, b + 8, 8); memcpy(&e.size, b + 16, 8);
    memcpy(&e.next, b + 24, 4); memcpy(&nameLen, b + 28, 4);
  }
  if (head + nameLen > n) return false;
  e.name.assign((const char*)b + head, nameLen);
  return true;
}
static u32 romHash(u32 parent, const std::string& name, u32 count) {
  u32 h = parent ^ 123456789;
  for (unsigned char c : name) { h = (h >> 5) | (h << 27); h ^= c; }
  return h % count;
}
// The entry named `name` in folder `parent`: by the hash table, then (should
// the hash not match) by walking the folder.
static u32 romFind(Mount* m, bool dir, u32 parent, const std::string& name, RomEnt* found) {
  u64 hashOff = dir ? m->h.dirHashOff : m->h.fileHashOff, hashSize = dir ? m->h.dirHashSize : m->h.fileHashSize;
  u32 count = (u32)(hashSize / 4);
  RomEnt e;
  if (count) {
    u32 at = ROM_NONE;
    if (romRead(m, hashOff + 4ull * romHash(parent, name, count), &at, 4))
      for (int guard = 0; at != ROM_NONE && guard < 100000 && romEntry(m, dir, at, e); guard++) {
        if (e.parent == parent && e.name == name) { if (found) *found = e; return at; }
        at = e.next;
      }
  }
  RomEnt p;
  if (!romEntry(m, true, parent, p)) return ROM_NONE;
  for (u32 at = dir ? p.child : p.childFile; at != ROM_NONE && romEntry(m, dir, at, e); at = e.sibling)
    if (e.name == name) { if (found) *found = e; return at; }
  return ROM_NONE;
}
// inner path -> folder offset (DIR_) or file entry (FILE_).
static vfs::Kind romResolve(Mount* m, const std::string& inner, u32* dirAt, RomEnt* file) {
  auto ps = parts(inner);
  u32 dir = 0;
  for (size_t i = 0; i < ps.size(); i++) {
    u32 d = romFind(m, true, dir, ps[i], nullptr);
    if (d != ROM_NONE) { dir = d; continue; }
    if (i + 1 == ps.size() && romFind(m, false, dir, ps[i], file) != ROM_NONE) return vfs::FILE_;
    return vfs::NONE;
  }
  if (dirAt) *dirAt = dir;
  return vfs::DIR_;
}
static bool romList(Mount* m, const std::string& inner, std::vector<vfs::Entry>& out, std::string& err) {
  u32 at = 0;
  if (romResolve(m, inner, &at, nullptr) != vfs::DIR_) { err = "no such folder"; return false; }
  RomEnt d, e;
  if (!romEntry(m, true, at, d)) { err = "cannot read the RomFS"; return false; }
  for (u32 c = d.child; c != ROM_NONE && out.size() < 100000 && romEntry(m, true, c, e); c = e.sibling) out.push_back({e.name, true, 0});
  for (u32 c = d.childFile; c != ROM_NONE && out.size() < 100000 && romEntry(m, false, c, e); c = e.sibling) out.push_back({e.name, false, (int64_t)e.size});
  return true;
}
struct RomReader : Reader {
  MountRef m;
  u64 base = 0;
  int64_t read(int64_t off, void* buf, size_t len) override {
    if (off < 0) return -1;
    if (off >= size) return 0;
    size_t n = (size_t)std::min<int64_t>((int64_t)len, size - off);
    return romRead(m.get(), base + off, buf, n) ? (int64_t)n : -1;
  }
};

// ---------------------------------------------------------------- raw NCAs
struct RawReader : Reader {
  NcmContentId cid;
  int64_t read(int64_t off, void* buf, size_t len) override {
    if (off < 0) return -1;
    if (off >= size) return 0;
    size_t n = (size_t)std::min<int64_t>((int64_t)len, size - off), got = 0;
    while (got < n) {
      size_t k = std::min<size_t>(n - got, 0x80000);
      if (R_FAILED(ncmContentStorageReadContentIdFile(&cs, (char*)buf + got, k, &cid, off + got))) return got ? (int64_t)got : -1;
      got += k;
    }
    return (int64_t)got;
  }
};

// ---------------------------------------------------------------- /:firmware paths
enum FwKind { FW_BAD, FW_ROOT, FW_INDEX, FW_PROBE, FW_RAWDIR, FW_RAW, FW_TITLE, FW_SUB };
struct FwPath { FwKind kind = FW_BAD; Title* t = nullptr; int sub = 0; std::string inner; };
static FwPath fwParse(const std::string& rest) {
  FwPath p;
  loadTitles();
  auto ps = parts(rest);
  if (ps.empty()) { p.kind = FW_ROOT; return p; }
  if (ps.size() == 1 && ps[0] == "index.txt") { p.kind = FW_INDEX; return p; }
  if (ps.size() == 1 && ps[0] == "probe.txt") { p.kind = FW_PROBE; return p; }
  if (ps[0] == "raw") {
    if (ps.size() == 1) { p.kind = FW_RAWDIR; return p; }
    if (ps.size() == 2 && ps[1].size() == 16 + 1 + 32 + 4 && ps[1][16] == '_') {
      Title* t = findTitle(ps[1].substr(0, 16));
      if (t && rawName(*t) == ps[1]) { p.kind = FW_RAW; p.t = t; }
    }
    return p;
  }
  if (!(p.t = findTitle(ps[0]))) return p;
  if (ps.size() == 1) { p.kind = FW_TITLE; return p; }
  if (ps[1] == "exefs" && p.t->type == NcmContentMetaType_SystemProgram) p.sub = SUB_EXEFS;
  else if (ps[1] == "romfs") p.sub = SUB_ROMFS;
  else return p;
  p.kind = FW_SUB;
  for (size_t i = 2; i < ps.size(); i++) p.inner += "/" + ps[i];
  if (p.inner.empty()) p.inner = "/";
  return p;
}
// Is there a RomFS folder to show? (Most system modules have none.)
static bool hasRomfs(const Title& t) {
  if (t.type == NcmContentMetaType_SystemData) return true;
  std::string err;
  if (mountGet(t, SUB_ROMFS, err)) return true;
  auto f = mountFailed.find(std::make_pair(t.id, (int)SUB_ROMFS));
  return f == mountFailed.end() || !noPartition(f->second);  // shown with its error, unless there is none
}

static vfs::Kind fwStat(const std::string& rest, int64_t* size) {
  FwPath p = fwParse(rest);
  switch (p.kind) {
    case FW_ROOT: case FW_RAWDIR: case FW_TITLE: return vfs::DIR_;
    case FW_INDEX: if (size) *size = (int64_t)indexText.size(); return vfs::FILE_;
    case FW_PROBE: if (size) *size = (int64_t)probeText.size(); return vfs::FILE_;
    case FW_RAW: if (size) *size = p.t->size; return vfs::FILE_;
    case FW_SUB: {
      if (p.inner == "/") return vfs::DIR_;
      std::string err;
      MountRef m = mountGet(*p.t, p.sub, err);
      if (!m) return vfs::NONE;
      if (m->isFs) return fsStat(&m->fs, p.inner, size);
      RomEnt e;
      vfs::Kind k = romResolve(m.get(), p.inner, nullptr, &e);
      if (k == vfs::FILE_ && size) *size = (int64_t)e.size;
      return k;
    }
    default: return vfs::NONE;
  }
}
static bool fwList(const std::string& rest, std::vector<vfs::Entry>& out, std::string& err) {
  FwPath p = fwParse(rest);
  switch (p.kind) {
    case FW_ROOT:
      out.push_back({"index.txt", false, (int64_t)indexText.size()});
      out.push_back({"probe.txt", false, (int64_t)probeText.size()});
      if (!titles.empty()) out.push_back({"raw", true, 0});
      for (auto& t : titles) { char b[20]; snprintf(b, sizeof b, "%016lx", t.id); out.push_back({b, true, 0}); }
      return true;
    case FW_RAWDIR:
      for (auto& t : titles) out.push_back({rawName(t), false, t.size});
      return true;
    case FW_TITLE:
      if (p.t->type == NcmContentMetaType_SystemProgram) out.push_back({"exefs", true, 0});
      if (hasRomfs(*p.t)) out.push_back({"romfs", true, 0});
      return true;
    case FW_SUB: {
      MountRef m = mountGet(*p.t, p.sub, err);
      if (!m) return false;
      return m->isFs ? fsList(&m->fs, p.inner, out, err, false) : romList(m.get(), p.inner, out, err);
    }
    case FW_INDEX: case FW_PROBE: case FW_RAW: err = "not a folder"; return false;
    default: err = titlesErr.empty() ? "no such file or folder" : titlesErr; return false;
  }
}
static std::unique_ptr<Reader> fwOpen(const std::string& rest, std::string& err) {
  FwPath p = fwParse(rest);
  switch (p.kind) {
    case FW_INDEX: return std::make_unique<MemReader>(indexText);
    case FW_PROBE: return std::make_unique<MemReader>(probeText);
    case FW_RAW: {
      if (!csOpen) { err = "content storage not available"; return nullptr; }
      auto r = std::make_unique<RawReader>();
      r->cid = p.t->cid;
      r->size = p.t->size;
      return r;
    }
    case FW_SUB: {
      MountRef m = mountGet(*p.t, p.sub, err);
      if (!m) return nullptr;
      if (m->isFs) return fsOpen(&m->fs, m, p.inner, err);
      RomEnt e;
      if (romResolve(m.get(), p.inner, nullptr, &e) != vfs::FILE_) { err = "no such file"; return nullptr; }
      auto r = std::make_unique<RomReader>();
      r->m = m;
      r->base = m->h.dataOff + e.off;
      r->size = (int64_t)e.size;
      return r;
    }
    case FW_ROOT: case FW_RAWDIR: case FW_TITLE: err = "is a folder"; return nullptr;
    default: err = "no such file"; return nullptr;
  }
}

// ---------------------------------------------------------------- public
vfs::Kind stat(const std::string& path, int64_t* size) {
  std::lock_guard<std::recursive_mutex> lk(mu);
  std::string rest, err;
  int a = area(path, &rest);
  if (a == FIRMWARE) return fwStat(rest, size);
  if (rest == "/") return vfs::DIR_;
  if (a == NAND) { FsRef fs = nand(err); return fs ? fsStat(&fs->fs, rest, size) : vfs::NONE; }
  if (a == CARD) {
    auto ps = parts(rest);
    int i = partIndex(ps[0]);
    if (i < 0) return vfs::NONE;
    FsRef fs = cardPart(i, err);
    if (!fs) return vfs::NONE;
    return fsStat(&fs->fs, rest.substr(1 + ps[0].size()).empty() ? "/" : rest.substr(1 + ps[0].size()), size);
  }
  return vfs::NONE;
}
int64_t modifiedTime(const std::string& path) {
  std::lock_guard<std::recursive_mutex> lk(mu);
  std::string rest, err;
  int a = area(path, &rest);
  if (a == NAND && rest != "/") { FsRef fs = nand(err); return fs ? fsTime(&fs->fs, rest) : 0; }
  return 0;
}
bool list(const std::string& path, std::vector<vfs::Entry>& out, std::string& err) {
  std::lock_guard<std::recursive_mutex> lk(mu);
  std::string rest;
  int a = area(path, &rest);
  if (a == FIRMWARE) return fwList(rest, out, err);
  if (a == NAND) { FsRef fs = nand(err); return fs && fsList(&fs->fs, rest, out, err, true); }
  if (a == CARD) {
    auto ps = parts(rest);
    if (ps.empty()) {
      if (!cardRefresh(err)) return false;
      std::string e1;
      for (int i = 0; i < NPARTS; i++) if (cardPart(i, e1)) out.push_back({PARTS[i], true, 0});
      if (out.empty()) { err = "none of the card's partitions can be opened (see probe.txt in Firmware)"; return false; }
      return true;
    }
    int i = partIndex(ps[0]);
    if (i < 0) { err = "no such folder"; return false; }
    FsRef fs = cardPart(i, err);
    std::string inner = rest.substr(1 + ps[0].size());
    return fs && fsList(&fs->fs, inner.empty() ? "/" : inner, out, err, false);
  }
  err = "no such folder";
  return false;
}
std::unique_ptr<Reader> open(const std::string& path, std::string& err) {
  std::lock_guard<std::recursive_mutex> lk(mu);
  std::string rest;
  int a = area(path, &rest);
  if (a == FIRMWARE) return fwOpen(rest, err);
  if (rest == "/") { err = "is a folder"; return nullptr; }
  if (a == NAND) { FsRef fs = nand(err); return fs ? fsOpen(&fs->fs, fs, rest, err) : nullptr; }
  if (a == CARD) {
    auto ps = parts(rest);
    int i = partIndex(ps[0]);
    if (i < 0) { err = "no such file"; return nullptr; }
    FsRef fs = cardPart(i, err);
    std::string inner = rest.substr(1 + ps[0].size());
    if (inner.empty()) { err = "is a folder"; return nullptr; }
    return fs ? fsOpen(&fs->fs, fs, inner, err) : nullptr;
  }
  err = "no such file";
  return nullptr;
}

// ---------------------------------------------------------------- handover
void adoptHen(Handle fs, Handle ldr) {
  std::lock_guard<std::recursive_mutex> lk(mu);
  henTried = true;
  if (fs != INVALID_HANDLE) {
    if (haveHenFs) serviceClose(&henFs);
    serviceCreate(&henFs, fs);
    haveHenFs = henHanded = true;
  }
  if (ldr != INVALID_HANDLE) {
    if (haveLdr) serviceClose(&henLdr);
    serviceCreate(&henLdr, ldr);
    haveLdr = true;
  }
  // What failed without them is tried again.
  nandRc = 0;
  for (int i = 0; i < NPARTS; i++) cardRc[i] = 0;
  cardRoute = -1;
  mountFailed.clear();
  probe("HEN sessions handed over by the app: fs %s, loader %s\n\n", fs != INVALID_HANDLE ? "OK" : "none", ldr != INVALID_HANDLE ? "OK" : "none");
  logf("HEN sessions handed over by the app: fs %s, loader %s", fs != INVALID_HANDLE ? "OK" : "none", ldr != INVALID_HANDLE ? "OK" : "none");
}

bool handoverToPlugin(std::string& said) {
  Service ro{}, hen{};
  const char* from;
  Result rc = roSession(&ro, &from);
  if (R_SUCCEEDED(rc)) { rc = kaihenOpenHomebrewSession(&ro, &hen); serviceClose(&ro); }
  if (R_FAILED(rc)) { said = "no HEN session: " + rcStr(rc); return false; }
  u32 n = 0;
  henGetPluginCount(&hen, &n);
  HenPluginName name{};
  bool found = false;
  for (u32 i = 0; i < n && !found; i++) {
    HenPluginName nm{};
    if (R_SUCCEEDED(henGetPluginName(&hen, i, &nm)) && strstr(nm.name, "sw2transfer")) { name = nm; found = true; }
  }
  if (!found) { serviceClose(&hen); said = "the background plugin isn't listed by HEN (" + std::to_string(n) + " plugin(s) are)"; return false; }
  Service plug{};
  rc = henOpenPlugin(&hen, &name, &plug);
  if (R_FAILED(rc)) { serviceClose(&hen); said = "can't open the plugin: " + rcStr(rc); return false; }
  Handle fsH = INVALID_HANDLE, ldrH = INVALID_HANDLE;
  Result frc = henGetFilesystemRoot(&hen, &fsH);
  Result lrc = serviceDispatch(&hen, HEN_GET_LOADER_ROOT, .out_handle_attrs = {SfOutHandleAttr_HipcCopy}, .out_handles = &ldrH);
  serviceClose(&hen);
  if (R_FAILED(frc)) { serviceClose(&plug); said = "no HEN fs session to give: " + rcStr(frc); return false; }
  // Command 0: the fs session, and the loader root if there is one (copies:
  // ours are closed after).
  if (R_SUCCEEDED(lrc)) rc = serviceDispatch(&plug, 0, .in_num_handles = 2, .in_handles = {fsH, ldrH});
  else rc = serviceDispatch(&plug, 0, .in_num_handles = 1, .in_handles = {fsH});
  svcCloseHandle(fsH);
  if (R_SUCCEEDED(lrc)) svcCloseHandle(ldrH);
  serviceClose(&plug);
  said = R_SUCCEEDED(rc) ? std::string("gave the plugin HEN's fs session") + (R_SUCCEEDED(lrc) ? " and loader root" : "") : "the plugin refused: " + rcStr(rc);
  return R_SUCCEEDED(rc);
}

#else
// ============================================================== host (tests)
// SW2_SYSFS_TEST=<dir>: <dir>/firmware, <dir>/nand and <dir>/gamecard.
void captureRoot() {}
void adoptHen(uint32_t, uint32_t) {}
bool handoverToPlugin(std::string& said) { said = "not on a Switch"; return false; }
static std::string real(const std::string& path) {
  std::string rest;
  int a = area(path, &rest);
  if (a < 0) return "";
  return std::string(getenv("SW2_SYSFS_TEST")) + "/" + (ROOTS[a] + 1) + (rest == "/" ? "" : rest);
}
vfs::Kind stat(const std::string& path, int64_t* size) {
  struct ::stat st;
  if (::stat(real(path).c_str(), &st)) return vfs::NONE;
  if (S_ISDIR(st.st_mode)) return vfs::DIR_;
  if (size) *size = st.st_size;
  return vfs::FILE_;
}
int64_t modifiedTime(const std::string& path) {
  struct ::stat st;
  return ::stat(real(path).c_str(), &st) == 0 ? (int64_t)st.st_mtime : 0;
}
bool list(const std::string& path, std::vector<vfs::Entry>& out, std::string& err) {
  std::string rp = real(path);
  DIR* d = opendir(rp.c_str());
  if (!d) { err = strerror(errno); return false; }
  while (dirent* e = readdir(d)) {
    std::string n = e->d_name;
    if (n == "." || n == "..") continue;
    struct ::stat st;
    if (::stat((rp + "/" + n).c_str(), &st)) continue;
    bool dir = S_ISDIR(st.st_mode);
    out.push_back({n, dir, dir ? 0 : (int64_t)st.st_size, 0, (int64_t)st.st_mtime});
  }
  closedir(d);
  return true;
}
struct FdReader : Reader {
  int fd = -1;
  ~FdReader() override { if (fd >= 0) close(fd); }
  int64_t read(int64_t off, void* buf, size_t len) override {
    ssize_t n = pread(fd, buf, len, off);
    return n < 0 ? -1 : (int64_t)n;
  }
};
std::unique_ptr<Reader> open(const std::string& path, std::string& err) {
  if (stat(path, nullptr) != vfs::FILE_) { err = "no such file"; return nullptr; }
  auto r = std::make_unique<FdReader>();
  r->fd = ::open(real(path).c_str(), O_RDONLY);
  if (r->fd < 0) { err = strerror(errno); return nullptr; }
  struct ::stat st;
  fstat(r->fd, &st);
  r->size = st.st_size;
  return r;
}
#endif

}  // namespace sysfs
