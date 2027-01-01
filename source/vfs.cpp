#include "vfs.h"
#include "sysfs.h"
#include "net.h"
#include <atomic>
#include <algorithm>
#include <functional>
#include <vector>
#include <map>
#include <mutex>
#include <new>
#include <chrono>
#include <string.h>
#include <stdio.h>

#ifdef __SWITCH__
#include <switch.h>
#else
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#endif

namespace vfs {


static double nowSec() {
  using namespace std::chrono;
  return duration<double>(steady_clock::now().time_since_epoch()).count();
}

struct File {
  std::string path;
  bool writable = false;
  // A file in a read-only view (sysfs.h): nothing is held open. Each read
  // opens it, reads and closes it again (sysfs::readAt).
  bool sys = false;
  int64_t sysSize = 0;
#ifdef __SWITCH__
  FsFile fh{};
  bool open = false;
#else
  int fd = -1;
#endif
  ~File();
};

// ---------------------------------------------------------------- platform
#ifdef __SWITCH__
static FsFileSystem* sd = nullptr;
static std::string resStr(Result rc) {
  char b[48]; snprintf(b, sizeof b, "error 2%03u-%04u (0x%x)", R_MODULE(rc), R_DESCRIPTION(rc), rc); return b;
}
struct FsPath { char p[FS_MAX_PATH]; FsPath(const std::string& s) { memset(p, 0, sizeof p); strncpy(p, s.c_str(), sizeof p - 1); } };
File::~File() { if (open) { if (writable) fsFileFlush(&fh); fsFileClose(&fh); } }
void init(const std::string&) { sd = fsdevGetDeviceFileSystem("sdmc"); }
static bool pOpen(File& f, bool write, bool truncate, int64_t presize, std::string& err) {
  FsPath p(f.path);
  Result rc;
  if (write) {
    rc = fsFsCreateFile(sd, p.p, 0, 0);  // fails harmlessly if it exists
    (void)rc;
    rc = fsFsOpenFile(sd, p.p, FsOpenMode_Read | FsOpenMode_Write | FsOpenMode_Append, &f.fh);
  } else {
    rc = fsFsOpenFile(sd, p.p, FsOpenMode_Read, &f.fh);
  }
  if (R_FAILED(rc)) { err = resStr(rc); return false; }
  f.open = true; f.writable = write;
  if (write && truncate) fsFileSetSize(&f.fh, 0);
  if (write && presize >= 0) {
    rc = fsFileSetSize(&f.fh, presize);
    if (R_FAILED(rc)) { err = "cannot set size: " + resStr(rc); return false; }
  }
  return true;
}
static int64_t nRead(File* f, int64_t off, void* buf, size_t len) {
  u64 got = 0;
  if (R_FAILED(fsFileRead(&f->fh, off, buf, len, FsReadOption_None, &got))) return -1;
  return (int64_t)got;
}
static bool nWrite(File* f, int64_t off, const void* buf, size_t len) {
  return R_SUCCEEDED(fsFileWrite(&f->fh, off, buf, len, FsWriteOption_None));
}
static int64_t nSize(File* f) { s64 s = 0; if (R_FAILED(fsFileGetSize(&f->fh, &s))) return -1; return s; }
static Kind nStat(const std::string& path, int64_t* sz) {
  FsDirEntryType t; FsPath p(path);
  if (path == "/") return DIR_;
  if (R_FAILED(fsFsGetEntryType(sd, p.p, &t))) return NONE;
  if (t == FsDirEntryType_Dir) return DIR_;
  if (sz) {
    FsFile fh; *sz = 0;
    if (R_SUCCEEDED(fsFsOpenFile(sd, p.p, FsOpenMode_Read, &fh))) { s64 s = 0; fsFileGetSize(&fh, &s); *sz = s; fsFileClose(&fh); }
  }
  return FILE_;
}
static int64_t nModifiedTime(const std::string& path) {
  FsTimeStampRaw ts; memset(&ts, 0, sizeof ts); FsPath p(path);
  return R_SUCCEEDED(fsFsGetFileTimeStampRaw(sd, p.p, &ts)) && ts.is_valid ? (int64_t)ts.modified : 0;
}
struct CardLister : Lister {
  FsDir d; std::string path; std::vector<FsDirectoryEntry> buf;
  bool isOpen = false;
  ~CardLister() { if (isOpen) fsDirClose(&d); }
  bool next(std::vector<Entry>& out, std::string& err) override {
    out.clear();
    s64 n = 0;
    Result rc = fsDirRead(&d, &n, buf.size(), buf.data());
    if (R_FAILED(rc)) { err = resStr(rc); return false; }
    for (s64 i = 0; i < n; i++) out.push_back({buf[i].name, buf[i].type == FsDirEntryType_Dir, buf[i].file_size});
    // Created / modified times: one call per entry (the listing runs on the
    // disk pool, so a big folder does not hold up transfers).
    for (auto& e : out) {
      FsTimeStampRaw ts; memset(&ts, 0, sizeof ts);
      FsPath ep(path == "/" ? "/" + e.name : path + "/" + e.name);
      if (R_SUCCEEDED(fsFsGetFileTimeStampRaw(sd, ep.p, &ts)) && ts.is_valid) { e.created = (int64_t)ts.created; e.modified = (int64_t)ts.modified; }
    }
    return n > 0;
  }
};
static std::shared_ptr<Lister> nOpenList(const std::string& path, std::string& err) {
  auto l = std::make_shared<CardLister>();
  l->path = path;
  l->buf.resize(32);  // (25 KB)
  FsPath p(path);
  Result rc = fsFsOpenDirectory(sd, p.p, FsDirOpenMode_ReadDirs | FsDirOpenMode_ReadFiles, &l->d);
  if (R_FAILED(rc)) { err = resStr(rc); return nullptr; }
  l->isOpen = true;
  return l;
}
static bool nMkdir(const std::string& path, std::string& err) {
  FsPath p(path); Result rc = fsFsCreateDirectory(sd, p.p);
  if (R_FAILED(rc)) { err = resStr(rc); return false; } return true;
}
static bool nRemoveFile(const std::string& path, std::string& err) {
  release(path);
  FsPath p(path); Result rc = fsFsDeleteFile(sd, p.p);
  if (R_FAILED(rc)) { err = resStr(rc); return false; } return true;
}
static bool nRemoveDir(const std::string& path, bool recursive, std::string& err) {
  if (path == "/") { err = "refusing to delete the root"; return false; }
  reap(true);
  FsPath p(path); Result rc = recursive ? fsFsDeleteDirectoryRecursively(sd, p.p) : fsFsDeleteDirectory(sd, p.p);
  if (R_FAILED(rc)) { err = resStr(rc); return false; } return true;
}
static bool nRename(const std::string& from, const std::string& to, std::string& err) {
  Kind k = stat(from);
  if (k == NONE) { err = "not found"; return false; }
  if (k == FILE_) release(from); else reap(true);
  FsPath a(from), b(to);
  Result rc = k == DIR_ ? fsFsRenameDirectory(sd, a.p, b.p) : fsFsRenameFile(sd, a.p, b.p);
  if (R_FAILED(rc)) { err = resStr(rc); return false; } return true;
}
int64_t freeSpace() { s64 s = 0; FsPath p("/"); if (R_FAILED(fsFsGetFreeSpace(sd, p.p, &s))) return -1; return s; }
#else
static std::string root;
static std::string real(const std::string& path) { return root + path; }
File::~File() { if (fd >= 0) close(fd); }
void init(const std::string& hostRoot) { root = hostRoot; while (root.size() > 1 && root.back() == '/') root.pop_back(); }
static bool pOpen(File& f, bool write, bool truncate, int64_t presize, std::string& err) {
  f.fd = ::open(real(f.path).c_str(), write ? (O_RDWR | O_CREAT) : O_RDONLY, 0644);
  if (f.fd < 0) { err = strerror(errno); return false; }
  f.writable = write;
  if (write && truncate) (void)ftruncate(f.fd, 0);
  if (write && presize >= 0 && ftruncate(f.fd, presize) != 0) { err = strerror(errno); return false; }
  return true;
}
static int64_t nRead(File* f, int64_t off, void* buf, size_t len) {
  size_t got = 0;
  while (got < len) {
    ssize_t n = pread(f->fd, (char*)buf + got, len - got, off + got);
    if (n < 0) { if (errno == EINTR) continue; return -1; }
    if (n == 0) break;
    got += n;
  }
  return (int64_t)got;
}
static bool nWrite(File* f, int64_t off, const void* buf, size_t len) {
  size_t put = 0;
  while (put < len) {
    ssize_t n = pwrite(f->fd, (const char*)buf + put, len - put, off + put);
    if (n < 0) { if (errno == EINTR) continue; return false; }
    put += n;
  }
  return true;
}
static int64_t nSize(File* f) { struct stat st; if (fstat(f->fd, &st)) return -1; return st.st_size; }
static Kind nStat(const std::string& path, int64_t* sz) {
  struct stat st;
  if (::stat(real(path).c_str(), &st)) return NONE;
  if (S_ISDIR(st.st_mode)) return DIR_;
  if (sz) *sz = st.st_size;
  return FILE_;
}
static int64_t nModifiedTime(const std::string& path) {
  struct stat st;
  return ::stat(real(path).c_str(), &st) == 0 ? (int64_t)st.st_mtime : 0;
}
struct HostLister : Lister {
  DIR* d = nullptr; std::string path;
  ~HostLister() { if (d) closedir(d); }
  bool next(std::vector<Entry>& out, std::string&) override {
    out.clear();
    while (out.size() < 32) {
      dirent* e = readdir(d);
      if (!e) break;
      std::string n = e->d_name;
      if (n == "." || n == "..") continue;
      struct stat st;
      if (::stat(real(path == "/" ? "/" + n : path + "/" + n).c_str(), &st)) continue;
      bool dir = S_ISDIR(st.st_mode);
#ifdef __APPLE__
      int64_t created = st.st_birthtimespec.tv_sec;
#else
      int64_t created = st.st_ctim.tv_sec;
#endif
      out.push_back({n, dir, dir ? 0 : (int64_t)st.st_size, created, (int64_t)st.st_mtime});
    }
    return !out.empty();
  }
};
static std::shared_ptr<Lister> nOpenList(const std::string& path, std::string& err) {
  auto l = std::make_shared<HostLister>();
  l->path = path;
  l->d = opendir(real(path).c_str());
  if (!l->d) { err = strerror(errno); return nullptr; }
  return l;
}
static bool nMkdir(const std::string& path, std::string& err) {
  if (::mkdir(real(path).c_str(), 0755)) { err = strerror(errno); return false; } return true;
}
static bool nRemoveFile(const std::string& path, std::string& err) {
  release(path);
  if (unlink(real(path).c_str())) { err = strerror(errno); return false; } return true;
}
static bool rmTree(const std::string& rp) {
  DIR* d = opendir(rp.c_str());
  if (!d) return false;
  while (dirent* e = readdir(d)) {
    std::string n = e->d_name;
    if (n == "." || n == "..") continue;
    std::string c = rp + "/" + n; struct stat st;
    if (lstat(c.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) rmTree(c); else unlink(c.c_str());
  }
  closedir(d);
  return rmdir(rp.c_str()) == 0;
}
static bool nRemoveDir(const std::string& path, bool recursive, std::string& err) {
  if (path == "/") { err = "refusing to delete the root"; return false; }
  reap(true);
  bool ok = recursive ? rmTree(real(path)) : rmdir(real(path).c_str()) == 0;
  if (!ok) err = strerror(errno);
  return ok;
}
static bool nRename(const std::string& from, const std::string& to, std::string& err) {
  release(from);
  if (::rename(real(from).c_str(), real(to).c_str())) { err = strerror(errno); return false; } return true;
}
int64_t freeSpace() { struct statvfs s; if (statvfs(root.c_str(), &s)) return -1; return (int64_t)s.f_bavail * s.f_frsize; }
#endif

// ---------------------------------------------------------------- plain names (vfs.h)
bool needsPlainName(const std::string& name) {
  for (unsigned char c : name) if (c >= 0x80) return true;
  return false;
}

// ---------------------------------------------------------------- common
// The read-only sources (/:firmware, /:nand, /:gamecard) go to sysfs;
// nothing in them may change.
static const char* RO_ERR = "read-only: the firmware, NAND and game card folders can't be changed";
bool readOnly(const std::string& path) { return sysfs::owns(path); }
Kind stat(const std::string& path, int64_t* sz) { return sysfs::owns(path) ? sysfs::stat(path, sz) : nStat(path, sz); }
int64_t modifiedTime(const std::string& path) { return sysfs::owns(path) ? sysfs::modifiedTime(path) : nModifiedTime(path); }
struct SysLister : Lister {  // (firmware, NAND, game card: read in one go)
  std::vector<Entry> all; size_t at = 0;
  bool next(std::vector<Entry>& out, std::string&) override {
    out.clear();
    for (; at < all.size() && out.size() < 32; at++) out.push_back(std::move(all[at]));
    return !out.empty();
  }
};
std::shared_ptr<Lister> openList(const std::string& path, std::string& err) {
  if (!sysfs::owns(path)) return nOpenList(path, err);
  auto l = std::make_shared<SysLister>();
  if (!sysfs::list(path, l->all, err)) return nullptr;
  return l;
}
bool list(const std::string& path, std::vector<Entry>& out, std::string& err) {
  auto l = openList(path, err);
  if (!l) return false;
  std::vector<Entry> some; std::string e;
  while (l->next(some, e)) { heapGuard(); for (auto& x : some) out.push_back(std::move(x)); }
  if (!e.empty()) { err = e; return false; }
  return true;
}
bool mkdir(const std::string& path, std::string& err) {
  if (sysfs::owns(path)) { err = RO_ERR; return false; }
  return nMkdir(path, err);
}
bool removeFile(const std::string& path, std::string& err) {
  if (sysfs::owns(path)) { err = RO_ERR; return false; }
  return nRemoveFile(path, err);
}
bool removeDir(const std::string& path, bool recursive, std::string& err) {
  if (sysfs::owns(path)) { err = RO_ERR; return false; }
  return nRemoveDir(path, recursive, err);
}
bool rename(const std::string& from, const std::string& to, std::string& err) {
  if (sysfs::owns(from) || sysfs::owns(to)) { err = RO_ERR; return false; }
  return nRename(from, to, err);
}
int64_t read(File* f, int64_t off, void* buf, size_t len) { return f->sys ? sysfs::readAt(f->path, off, buf, len) : nRead(f, off, buf, len); }
bool write(File* f, int64_t off, const void* buf, size_t len) { return !f->sys && nWrite(f, off, buf, len); }
int64_t size(File* f) { return f->sys ? f->sysSize : nSize(f); }
std::string resolve(const std::string& cwd, const std::string& arg) {
  std::string full = (!arg.empty() && arg[0] == '/') ? arg : cwd + "/" + arg;
  std::vector<std::string> parts;
  size_t i = 0;
  while (i <= full.size()) {
    size_t j = full.find('/', i);
    if (j == std::string::npos) j = full.size();
    std::string p = full.substr(i, j - i);
    if (p == "..") { if (!parts.empty()) parts.pop_back(); }
    else if (!p.empty() && p != ".") parts.push_back(p);
    i = j + 1;
  }
  std::string out;
  for (auto& p : parts) out += "/" + p;
  return out.empty() ? "/" : out;
}
std::string parentOf(const std::string& path) {
  size_t s = path.rfind('/');
  return (s == std::string::npos || s == 0) ? "/" : path.substr(0, s);
}
std::string baseName(const std::string& path) {
  size_t s = path.rfind('/');
  return s == std::string::npos ? path : path.substr(s + 1);
}
const std::string& pathOf(File* f) { return f->path; }

bool mkdirs(const std::string& path) {
  if (path == "/" || stat(path) == DIR_) return true;
  if (!mkdirs(parentOf(path))) return false;
  std::string err;
  mkdir(path, err);
  return stat(path) == DIR_;
}

// Handle cache: writers share one handle per path; readers' handles linger a
// little so a client fetching many ranges does not reopen for each.
void (*logHook)(const char*) = nullptr;
static void logf_hook(const char* s) { if (logHook) logHook(s); }

struct Cached { FileRef ref; double lastUse; };
static std::mutex mu;
static std::map<std::string, Cached> writers;
static std::multimap<std::string, Cached> readers;
static const double LINGER = 1.5;
static const size_t MAX_OPEN = 24;  // see trimLocked
static void trimLocked(size_t keep, double t, bool all);

FileRef openWrite(const std::string& path, Trunc trunc, int64_t presize, std::string& err) {
  if (sysfs::owns(path)) { err = RO_ERR; return nullptr; }
  std::lock_guard<std::mutex> lk(mu);
  readers.erase(path);  // their size would be stale
  auto it = writers.find(path);
  if (it != writers.end()) {
    // Someone else has it: never truncate under them.
    bool idle = it->second.ref.use_count() == 1 && nowSec() - it->second.lastUse > 2.0;
    bool truncate = trunc == TRUNC_FORCE || (trunc == TRUNC_IF_IDLE && idle);
    if (trunc == TRUNC_IF_IDLE && !idle) logf_hook(("not truncating " + path + ": other connections are writing it").c_str());
    if (truncate || (presize >= 0 && it->second.ref.use_count() == 1)) {
      File* f = it->second.ref.get();
#ifdef __SWITCH__
      if (truncate) fsFileSetSize(&f->fh, 0);
      if (presize >= 0) fsFileSetSize(&f->fh, presize);
#else
      if (truncate && ftruncate(f->fd, 0)) {}
      if (presize >= 0 && ftruncate(f->fd, presize)) {}
#endif
    }
    it->second.lastUse = nowSec();
    return it->second.ref;
  }
  trimLocked(MAX_OPEN - 1, nowSec(), false);
  auto f = std::make_shared<File>();
  f->path = path;
  if (!pOpen(*f, true, trunc != TRUNC_NO, presize, err)) return nullptr;
  writers[path] = {f, nowSec()};
  return f;
}

FileRef openRead(const std::string& path, std::string& err) {
  std::unique_lock<std::mutex> lk(mu);
  auto w = writers.find(path);
  if (w != writers.end()) { w->second.lastUse = nowSec(); return w->second.ref; }  // read what is being written
  auto range = readers.equal_range(path);
  for (auto it = range.first; it != range.second; ++it)
    if (it->second.ref.use_count() == 1) { it->second.lastUse = nowSec(); return it->second.ref; }
  trimLocked(MAX_OPEN - 1, nowSec(), false);
  auto f = std::make_shared<File>();
  f->path = path;
  if (sysfs::owns(path)) {
    // Firmware, NAND, game card: opened once to see it can be (and its size),
    // then closed; reads open it again one at a time. Not kept, not shared.
    lk.unlock();
    auto r = sysfs::open(path, err);
    if (!r) return nullptr;
    f->sys = true;
    f->sysSize = r->size;
    return f;
  } else if (!pOpen(*f, false, false, -1, err)) return nullptr;
  readers.insert({path, {f, nowSec()}});
  return f;
}

// Never more than MAX_OPEN handles in all: many small files finishing at once
// otherwise leave hundreds open, and with that many the Switch stalls (its
// networking included). Handles in use are never closed; idle ones go
// oldest first. Call with mu held.
static void trimLocked(size_t keep, double t, bool all) {
  std::vector<std::pair<double, std::function<void()>>> idle;
  for (auto it = writers.begin(); it != writers.end();) {
    if (it->second.ref.use_count() > 1) { it->second.lastUse = t; ++it; }
    else if (all || t - it->second.lastUse > LINGER) it = writers.erase(it);
    else { auto key = it->first; idle.push_back({it->second.lastUse, [key] { writers.erase(key); }}); ++it; }
  }
  for (auto it = readers.begin(); it != readers.end();) {
    if (it->second.ref.use_count() > 1) { it->second.lastUse = t; ++it; }
    else if (all || t - it->second.lastUse > LINGER) it = readers.erase(it);
    else {
      auto key = it->first; File* f = it->second.ref.get();
      idle.push_back({it->second.lastUse, [key, f] {
        auto r = readers.equal_range(key);
        for (auto i = r.first; i != r.second; ++i) if (i->second.ref.get() == f) { readers.erase(i); break; }
      }});
      ++it;
    }
  }
  size_t total = writers.size() + readers.size();
  if (total <= keep) return;
  std::sort(idle.begin(), idle.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
  for (size_t i = 0; i < idle.size() && total > keep; i++, total--) idle[i].second();
}

void reap(bool all) {
  std::lock_guard<std::mutex> lk(mu);
  try { trimLocked(MAX_OPEN, nowSec(), all); } catch (const std::bad_alloc&) {}  // (called from main loops: next time)
}

bool inUse(const std::string& path) {
  std::lock_guard<std::mutex> lk(mu);
  auto w = writers.find(path);
  if (w != writers.end() && w->second.ref.use_count() > 1) return true;
  auto range = readers.equal_range(path);
  for (auto it = range.first; it != range.second; ++it) if (it->second.ref.use_count() > 1) return true;
  return false;
}

void release(const std::string& path) {
  std::lock_guard<std::mutex> lk(mu);
  writers.erase(path);
  readers.erase(path);
}

}  // namespace vfs
