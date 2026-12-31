// SW2Transfer: a zip of a selection, streamed by the Switch over one connection.
//
// The browser saves it as a normal download, straight to disk: no limit on
// its size, nothing collected in memory on either side. Files are stored as
// they are (no compression). The whole layout, and so the exact length, is
// known before the first byte, so the browser shows real progress; only the
// CRC-32 of each file is not known until its data has been read, so it goes
// in a data descriptor after the data and into the central directory, both
// filled in just before they are sent. Zip64 is used where sizes or offsets
// pass 4 GB, or past 65535 entries.
#pragma once
#include "vfs.h"
#include <stdint.h>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace zipstream {

struct Entry {
  std::string name;      // inside the zip; folders end in "/"
  int64_t size = 0;
  int64_t mtime = 0;     // POSIX seconds, 0 = unknown
  int64_t lhOff = 0;     // where its local header starts
  int64_t cdOff = 0;     // where its central directory record starts
  bool dir = false;
  std::string text;      // made here, not read from a file (the note of what was left out)
  bool made = false;
};

// A prepared zip: what is in it and where each part goes. Read-only once built,
// so several downloads of it can run at once.
struct Zip {
  std::string base;      // folder the entry names are relative to
  std::deque<Entry> e;   // in stream order (not a vector: growing one takes three times the memory)
  int64_t cdStart = 0, cdLen = 0, endStart = 0, total = 0;
  int64_t bytes = 0;     // file data in it
  int files = 0, folders = 0;
  int left = 0;          // files that can't be read, listed in NOT INCLUDED.txt
  struct Left { std::string name, why; bool blocked; };  // blocked: never read (see sysfs::blocked); else in use
  std::vector<Left> leftList;
};
using ZipRef = std::shared_ptr<const Zip>;

// Walks base/<name> for each name (files, and folders with everything in
// them). nullptr and err set on failure (not found, too many files).
ZipRef build(const std::string& base, const std::vector<std::string>& names, std::string& err);

// One download of a Zip in progress. fill() runs on the disk pool, any
// number at once; post() runs on the connection's thread, once per buffer,
// strictly in stream order, before the buffer is sent.
struct Stream {
  explicit Stream(ZipRef z);
  ZipRef zip;
  // Puts stream bytes [off, off+len) in buf: headers generated, file data read.
  // crcs gets the CRC-32 of each piece of file data, in order. false: err set.
  bool fill(int64_t off, char* buf, size_t len, std::vector<uint32_t>& crcs, std::string& err);
  // Folds the pieces' CRCs into their files' CRCs and writes the CRCs that are
  // now complete into this buffer's data descriptors and directory records.
  void post(int64_t off, char* buf, size_t len, const std::vector<uint32_t>& crcs);

 private:
  std::vector<uint32_t> crc;     // per entry, built up by post()
  std::mutex mu;
  std::map<size_t, vfs::FileRef> open;  // files being read
  vfs::FileRef file(size_t i, std::string& err);
};

// Prepared zips, kept a while so the browser can fetch the one it was given.
std::string remember(ZipRef z);   // its token
ZipRef find(const std::string& token);
void reap(double idle = 0);  // forgets prepared zips not used for idle seconds (0: the usual time)

// (tests) CRC-32 of a buffer, and of two pieces joined.
uint32_t crc32(uint32_t crc, const void* data, size_t len);
uint32_t crc32Combine(uint32_t crc1, uint32_t crc2, int64_t len2);

}  // namespace zipstream
