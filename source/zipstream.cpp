// SW2Transfer: a zip of a selection, streamed by the Switch (see zipstream.h).
#include "zipstream.h"
#include "sysfs.h"
#include "net.h"
#include <string.h>
#include <time.h>
#include <algorithm>
#include <functional>
#if defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
#endif

namespace zipstream {

// ------------------------------------------------------------------ CRC-32
#if !defined(__ARM_FEATURE_CRC32)
static uint32_t crcTable[8][256];
static void crcInit() {
  static std::once_flag once;
  std::call_once(once, [] {
    for (uint32_t i = 0; i < 256; i++) {
      uint32_t c = i;
      for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
      crcTable[0][i] = c;
    }
    for (uint32_t i = 0; i < 256; i++)
      for (int t = 1; t < 8; t++) crcTable[t][i] = (crcTable[t - 1][i] >> 8) ^ crcTable[0][crcTable[t - 1][i] & 255];
  });
}
#endif
uint32_t crc32(uint32_t crc, const void* data, size_t len) {
  const uint8_t* p = (const uint8_t*)data;
  uint32_t c = ~crc;
#if defined(__ARM_FEATURE_CRC32)
  while (len && ((uintptr_t)p & 7)) { c = __crc32b(c, *p++); len--; }
  for (; len >= 8; len -= 8, p += 8) { uint64_t v; memcpy(&v, p, 8); c = __crc32d(c, v); }
  while (len--) c = __crc32b(c, *p++);
#else
  crcInit();
  for (; len >= 8; len -= 8, p += 8) {  // slice-by-8 (little-endian)
    uint32_t a, b; memcpy(&a, p, 4); memcpy(&b, p + 4, 4);
    a ^= c;
    c = crcTable[7][a & 255] ^ crcTable[6][(a >> 8) & 255] ^ crcTable[5][(a >> 16) & 255] ^ crcTable[4][a >> 24] ^
        crcTable[3][b & 255] ^ crcTable[2][(b >> 8) & 255] ^ crcTable[1][(b >> 16) & 255] ^ crcTable[0][b >> 24];
  }
  while (len--) c = crcTable[0][(c ^ *p++) & 255] ^ (c >> 8);
#endif
  return ~c;
}
// The CRC of two pieces joined, from each piece's CRC (as zlib's crc32_combine).
static uint32_t multModP(uint32_t a, uint32_t b) {
  uint32_t m = 1u << 31, p = 0;
  for (;;) {
    if (a & m) { p ^= b; if ((a & (m - 1)) == 0) break; }
    m >>= 1;
    b = b & 1 ? (b >> 1) ^ 0xEDB88320u : b >> 1;
  }
  return p;
}
static uint32_t x2nModP(int64_t n, unsigned k) {
  static uint32_t table[32];
  static std::once_flag once;
  std::call_once(once, [] { uint32_t p = 1u << 30; table[0] = p; for (int i = 1; i < 32; i++) table[i] = p = multModP(p, p); });
  uint32_t p = 1u << 31;
  for (; n; n >>= 1, k++) if (n & 1) p = multModP(table[k & 31], p);
  return p;
}
uint32_t crc32Combine(uint32_t crc1, uint32_t crc2, int64_t len2) { return multModP(x2nModP(len2, 3), crc1) ^ crc2; }

// ------------------------------------------------------------------ layout
static const int64_t MAX32 = 0xFFFFFFFFll;
static bool big(const Entry& e) { return !e.dir && e.size >= MAX32; }           // sizes need Zip64
static bool hasDesc(const Entry& e) { return !e.dir && e.size > 0; }            // CRC comes after the data
static int64_t lhLen(const Entry& e) { return 30 + (int64_t)e.name.size() + 9 + (big(e) ? 20 : 0); }
static int64_t dataLen(const Entry& e) { return e.dir ? 0 : e.size; }
static int64_t ddLen(const Entry& e) { return hasDesc(e) ? (big(e) ? 24 : 16) : 0; }
static int cdZip64Len(const Entry& e) { int n = (big(e) ? 16 : 0) + (e.lhOff >= MAX32 ? 8 : 0); return n ? 4 + n : 0; }
static int64_t cdLen(const Entry& e) { return 46 + (int64_t)e.name.size() + 9 + cdZip64Len(e); }
static bool end64(const Zip& z) { return z.e.size() >= 0xFFFF || z.cdStart >= MAX32 || z.cdLen >= MAX32; }
static int64_t endLen(const Zip& z) { return (end64(z) ? 56 + 20 : 0) + 22; }

static void put16(std::string& s, uint32_t v) { s += (char)v; s += (char)(v >> 8); }
static void put32(std::string& s, uint32_t v) { put16(s, v & 0xFFFF); put16(s, v >> 16); }
static void put64(std::string& s, uint64_t v) { put32(s, (uint32_t)v); put32(s, (uint32_t)(v >> 32)); }
static uint32_t cap32(int64_t v) { return v >= MAX32 ? 0xFFFFFFFFu : (uint32_t)v; }

static void dosTime(int64_t t, uint32_t* tm, uint32_t* dt) {
  struct tm g{};
  time_t tt = (time_t)t;
  if (t <= 0 || !gmtime_r(&tt, &g) || g.tm_year < 80) { *tm = 0; *dt = (1 << 5) | 1; return; }  // 1980-01-01
  *tm = (g.tm_hour << 11) | (g.tm_min << 5) | (g.tm_sec / 2);
  *dt = ((g.tm_year - 80) << 9) | ((g.tm_mon + 1) << 5) | g.tm_mday;
}
static uint32_t needed(const Entry& e) { return big(e) || e.lhOff >= MAX32 ? 45 : 20; }
static uint32_t flags(const Entry& e) { return 0x0800 | (hasDesc(e) ? 0x0008 : 0); }  // UTF-8 names; CRC after the data
static void extTime(std::string& s, const Entry& e) {  // extended timestamp: exact modification time
  put16(s, 0x5455); put16(s, 5); s += (char)1; put32(s, (uint32_t)std::max<int64_t>(0, e.mtime));
}

static std::string localHeader(const Entry& e) {
  std::string s;
  uint32_t tm, dt; dosTime(e.mtime, &tm, &dt);
  put32(s, 0x04034b50); put16(s, needed(e)); put16(s, flags(e)); put16(s, 0); put16(s, tm); put16(s, dt);
  put32(s, 0);  // CRC: in the data descriptor
  put32(s, big(e) ? 0xFFFFFFFFu : (uint32_t)dataLen(e)); put32(s, big(e) ? 0xFFFFFFFFu : (uint32_t)dataLen(e));
  put16(s, (uint32_t)e.name.size()); put16(s, 9 + (big(e) ? 20 : 0));
  s += e.name;
  extTime(s, e);
  if (big(e)) { put16(s, 0x0001); put16(s, 16); put64(s, e.size); put64(s, e.size); }
  return s;
}
static std::string dataDescriptor(const Entry& e) {  // CRC at +4, filled in by post()
  std::string s;
  put32(s, 0x08074b50); put32(s, 0);
  if (big(e)) { put64(s, e.size); put64(s, e.size); } else { put32(s, (uint32_t)e.size); put32(s, (uint32_t)e.size); }
  return s;
}
static std::string centralRecord(const Entry& e) {  // CRC at +16, filled in by post()
  std::string s;
  uint32_t tm, dt; dosTime(e.mtime, &tm, &dt);
  put32(s, 0x02014b50); put16(s, (3 << 8) | 45); put16(s, needed(e)); put16(s, flags(e)); put16(s, 0); put16(s, tm); put16(s, dt);
  put32(s, 0);
  put32(s, cap32(dataLen(e))); put32(s, cap32(dataLen(e)));
  put16(s, (uint32_t)e.name.size()); put16(s, 9 + cdZip64Len(e)); put16(s, 0); put16(s, 0); put16(s, 0);
  put32(s, e.dir ? (040755u << 16) | 0x10 : 0100644u << 16);
  put32(s, cap32(e.lhOff));
  s += e.name;
  extTime(s, e);
  if (cdZip64Len(e)) {
    put16(s, 0x0001); put16(s, cdZip64Len(e) - 4);
    if (big(e)) { put64(s, e.size); put64(s, e.size); }
    if (e.lhOff >= MAX32) put64(s, e.lhOff);
  }
  return s;
}
static std::string endRecords(const Zip& z) {
  std::string s;
  uint64_t n = z.e.size();
  if (end64(z)) {
    put32(s, 0x06064b50); put64(s, 44); put16(s, (3 << 8) | 45); put16(s, 45); put32(s, 0); put32(s, 0);
    put64(s, n); put64(s, n); put64(s, z.cdLen); put64(s, z.cdStart);
    put32(s, 0x07064b50); put32(s, 0); put64(s, z.endStart); put32(s, 1);
  }
  put32(s, 0x06054b50); put16(s, 0); put16(s, 0);
  put16(s, n >= 0xFFFF ? 0xFFFF : (uint32_t)n); put16(s, n >= 0xFFFF ? 0xFFFF : (uint32_t)n);
  put32(s, cap32(z.cdLen)); put32(s, cap32(z.cdStart)); put16(s, 0);
  return s;
}

// Calls f(kind, entry, start, length) for each part of the stream that
// overlaps [off, end), in stream order.
enum Kind { LH, DATA, DD, CD, END };
template <class F> static void walk(const Zip& z, int64_t off, int64_t end, F&& f) {
  size_t n = z.e.size();
  if (off < z.cdStart && n) {
    size_t i = std::upper_bound(z.e.begin(), z.e.end(), off, [](int64_t o, const Entry& e) { return o < e.lhOff; }) - z.e.begin() - 1;
    for (; i < n; i++) {
      const Entry& e = z.e[i];
      int64_t p = e.lhOff, len[3] = {lhLen(e), dataLen(e), ddLen(e)};
      for (int k = 0; k < 3; k++) {
        if (p >= end) return;
        if (len[k] && p + len[k] > off) f((Kind)k, i, p, len[k]);
        p += len[k];
      }
    }
  }
  if (off < z.endStart && end > z.cdStart && n) {
    size_t i = off <= z.cdStart ? 0
             : std::upper_bound(z.e.begin(), z.e.end(), off, [](int64_t o, const Entry& e) { return o < e.cdOff; }) - z.e.begin() - 1;
    for (; i < n; i++) {
      const Entry& e = z.e[i];
      if (e.cdOff >= end) return;
      int64_t len = cdLen(e);
      if (e.cdOff + len > off) f(CD, i, e.cdOff, len);
    }
  }
  if (end > z.endStart) f(END, 0, z.endStart, z.total - z.endStart);
}

// ------------------------------------------------------------------ building
#ifdef SW2_PLUGIN
static const size_t MAX_ENTRIES = 10000;   // the plugin's memory is small
#else
static const size_t MAX_ENTRIES = 300000;
#endif

static std::string join(const std::string& dir, const std::string& name) { return dir == "/" ? "/" + name : dir + "/" + name; }

ZipRef build(const std::string& base, const std::vector<std::string>& names, std::string& err) {
  auto z = std::make_shared<Zip>();
  z->base = base;
  // A system file the console won't open (most NAND system saves are in use:
  // 2002-0007) is left out and listed in a note: the zip's length is fixed
  // before it starts, so it can't fail halfway instead.
  std::string leftOut;
  auto skip = [&](const std::string& path, const std::string& rel) {
    std::string why;
    if (!sysfs::owns(path)) return false;
    bool blocked = sysfs::blocked(path, why);
    if (!blocked && sysfs::open(path, why)) return false;
    leftOut += rel + ": " + why + "\r\n";
    z->leftList.push_back({rel, why, blocked});
    z->left++;
    return true;
  };
  std::function<bool(const std::string&, const std::string&, int64_t)> addDir = [&](const std::string& path, const std::string& rel, int64_t mtime) {
    Entry d; d.name = rel + "/"; d.dir = true; d.mtime = mtime;
    z->e.push_back(d); z->folders++;
    // A few at a time; the folders in it once it has been read (and closed).
    std::vector<std::pair<std::string, int64_t>> dirs;
    {
      auto l = vfs::openList(path, err);
      if (!l) { err = "can't list " + path + ": " + err; return false; }
      std::vector<vfs::Entry> ents; std::string e;
      while (l->next(ents, e)) {
        heapGuard();
        for (auto& c : ents) {
          if (z->e.size() >= MAX_ENTRIES) {
            err = "more than " + std::to_string(MAX_ENTRIES) + " files and folders: select fewer, or use the command-line client";
            return false;
          }
          if (c.dir) { dirs.push_back({c.name, c.modified}); continue; }
          if (skip(join(path, c.name), rel + "/" + c.name)) continue;
          Entry f; f.name = rel + "/" + c.name; f.size = c.size; f.mtime = c.modified;
          z->e.push_back(std::move(f)); z->files++; z->bytes += c.size;
        }
      }
      if (!e.empty()) { err = "can't list " + path + ": " + e; return false; }
    }
    for (auto& d : dirs) if (!addDir(join(path, d.first), rel + "/" + d.first, d.second)) return false;
    return true;
  };
  for (auto& name : names) {
    // A name may be a path under base ("a/b.txt", from search results): it is
    // kept as that path in the zip.
    bool bad = name.empty() || name[0] == '/' || name.back() == '/';
    for (size_t i = 0; !bad && i <= name.size();) {
      size_t e = name.find('/', i); if (e == std::string::npos) e = name.size();
      std::string part = name.substr(i, e - i);
      bad = part.empty() || part == "." || part == "..";
      i = e + 1;
    }
    if (bad) { err = "bad name: " + name; return nullptr; }
    std::string path = join(base, name);
    int64_t size = 0;
    vfs::Kind k = vfs::stat(path, &size);
    if (k == vfs::NONE) { err = "not found: " + path; return nullptr; }
    if (k == vfs::DIR_) { if (!addDir(path, name, vfs::modifiedTime(path))) return nullptr; continue; }
    if (skip(path, name)) continue;
    Entry f; f.name = name; f.size = size; f.mtime = vfs::modifiedTime(path);
    z->e.push_back(f); z->files++; z->bytes += size;
    if (z->e.size() > MAX_ENTRIES) { err = "too many files"; return nullptr; }
  }
  if (z->left) {
    Entry n; n.name = "NOT INCLUDED.txt"; n.made = true; n.mtime = (int64_t)time(nullptr);
    n.text = "These files can't be read or transferred, so they are not in this zip:\r\n\r\n" + leftOut;
    n.size = (int64_t)n.text.size();
    z->e.push_back(n); z->files++; z->bytes += n.size;
  }
  int64_t off = 0;
  for (auto& e : z->e) { e.lhOff = off; off += lhLen(e) + dataLen(e) + ddLen(e); }
  z->cdStart = off;
  for (auto& e : z->e) { e.cdOff = off; off += cdLen(e); }
  z->cdLen = off - z->cdStart;
  z->endStart = off;
  z->total = off + endLen(*z);
  return z;
}

// ------------------------------------------------------------------ streaming
Stream::Stream(ZipRef z) : zip(std::move(z)), crc(zip->e.size(), 0) {}

vfs::FileRef Stream::file(size_t i, std::string& err) {
  {
    std::lock_guard<std::mutex> lk(mu);
    auto it = open.find(i);
    if (it != open.end()) return it->second;
  }
  auto f = vfs::openRead(join(zip->base, zip->e[i].name), err);
  if (!f) { err = "can't open " + join(zip->base, zip->e[i].name) + ": " + err; return nullptr; }
  std::lock_guard<std::mutex> lk(mu);
  return open.emplace(i, f).first->second;
}

bool Stream::fill(int64_t off, char* buf, size_t len, std::vector<uint32_t>& crcs, std::string& err) {
  crcs.clear();
  int64_t end = off + (int64_t)len;
  bool ok = true;
  walk(*zip, off, end, [&](Kind k, size_t i, int64_t s, int64_t l) {
    if (!ok) return;
    int64_t a = std::max(off, s), b = std::min(end, s + l);
    char* dst = buf + (a - off);
    if (k == DATA && zip->e[i].made) {
      memcpy(dst, zip->e[i].text.data() + (a - s), (size_t)(b - a));
      crcs.push_back(crc32(0, dst, (size_t)(b - a)));
      return;
    }
    if (k == DATA) {
      const Entry& e = zip->e[i];
      vfs::FileRef f;
      if (a == s && b == s + l) {  // the whole file is in this buffer: no need to keep it open
        f = vfs::openRead(join(zip->base, e.name), err);
        if (!f) { err = "can't open " + join(zip->base, e.name) + ": " + err; ok = false; return; }
      } else if (!(f = file(i, err))) { ok = false; return; }
      int64_t got = vfs::read(f.get(), a - s, dst, (size_t)(b - a));
      if (got != b - a) { err = "can't read " + join(zip->base, e.name) + (got >= 0 ? " (it got shorter)" : ""); ok = false; return; }
      crcs.push_back(crc32(0, dst, (size_t)(b - a)));
      return;
    }
    std::string h = k == LH ? localHeader(zip->e[i]) : k == DD ? dataDescriptor(zip->e[i]) : k == CD ? centralRecord(zip->e[i]) : endRecords(*zip);
    memcpy(dst, h.data() + (a - s), (size_t)(b - a));
  });
  return ok;
}

void Stream::post(int64_t off, char* buf, size_t len, const std::vector<uint32_t>& crcs) {
  int64_t end = off + (int64_t)len;
  size_t ci = 0;
  walk(*zip, off, end, [&](Kind k, size_t i, int64_t s, int64_t l) {
    int64_t a = std::max(off, s), b = std::min(end, s + l);
    if (k == DATA) {
      if (ci < crcs.size()) crc[i] = crc32Combine(crc[i], crcs[ci++], b - a);
      if (b == s + l) { std::lock_guard<std::mutex> lk(mu); open.erase(i); }  // its last piece: done with it
    } else if (k == DD || k == CD) {
      int64_t at = s + (k == DD ? 4 : 16);
      for (int j = 0; j < 4; j++)
        if (at + j >= a && at + j < b) buf[at + j - off] = (char)(crc[i] >> (8 * j));
    }
  });
}

// ------------------------------------------------------------------ prepared zips
namespace {
struct Kept { std::string token; ZipRef z; double used; };
std::mutex keptMu;
std::vector<Kept> kept;
const size_t KEEP = 4;           // the most kept at once
#ifdef SW2_PLUGIN
const double KEEP_SECONDS = 120;  // (a big one holds a lot of the plugin's memory; a running download keeps its own)
#else
const double KEEP_SECONDS = 1800;
#endif
}

std::string remember(ZipRef z) {
  static uint64_t counter = 0;
  std::lock_guard<std::mutex> lk(keptMu);
  double now = nowSec();
  kept.erase(std::remove_if(kept.begin(), kept.end(), [&](const Kept& k) { return now - k.used > KEEP_SECONDS; }), kept.end());
  while (kept.size() >= KEEP) kept.erase(kept.begin());
  char t[40];
  uint64_t mix = (uint64_t)(now * 1e6) ^ (++counter * 0x9E3779B97F4A7C15ull) ^ (uint64_t)(uintptr_t)z.get();
  snprintf(t, sizeof t, "%016llx%04x", (unsigned long long)mix, (unsigned)(counter & 0xFFFF));
  kept.push_back({t, z, now});
  return t;
}

void reap(double idle) {
  if (idle <= 0) idle = KEEP_SECONDS;
  std::lock_guard<std::mutex> lk(keptMu);
  double now = nowSec();
  kept.erase(std::remove_if(kept.begin(), kept.end(), [&](const Kept& k) { return now - k.used > idle; }), kept.end());
}

ZipRef find(const std::string& token) {
  std::lock_guard<std::mutex> lk(keptMu);
  for (auto& k : kept)
    if (k.token == token && nowSec() - k.used <= KEEP_SECONDS) { k.used = nowSec(); return k.z; }
  return nullptr;
}

}  // namespace zipstream
