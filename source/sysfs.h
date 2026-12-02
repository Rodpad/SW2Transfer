// SW2Transfer: read-only sources beside the SD card (the web page's source
// menu; not folders in the SD card, and not in its listing):
//
//   /:firmware       the installed system titles (NAND, BuiltInSystem):
//                      index.txt                      every title: id, type, version, content id, size
//                      probe.txt                      every filesystem open attempt and its result
//                      raw/<id>_<content id>.nca      each title's NCA as stored (encrypted)
//                      <id>/exefs/...                 a system program's code
//                      <id>/romfs/...                 a program's or system data's RomFS
//   /:nand           the NAND SYSTEM partition as stored (Contents, save, ...)
//   /:gamecard       the inserted game card's partitions (update, normal, secure, logo)
//
// ':' can't be in a name on the SD card, so these paths never hide a real
// folder. Nothing in them can be written, renamed or deleted: vfs refuses
// before it gets here. The Switch's own services decide what can be opened;
// each attempt is written to /:firmware/probe.txt.
//
// On the host (tests) SW2_SYSFS_TEST=<dir> serves <dir>/firmware,
// <dir>/nand and <dir>/gamecard in their place, read-only.
#pragma once
#include "vfs.h"
#include <stdint.h>
#include <memory>
#include <string>
#include <vector>

namespace sysfs {

bool owns(const std::string& path);                    // path is one of the views or inside one
struct Source { std::string path, name; };            // e.g. "/:firmware", "Firmware"
std::vector<Source> sources();                         // empty where there are none (host without SW2_SYSFS_TEST)
// Background plugin: keeps a copy of the FS root kaiHEN's bootstrap handed
// over, before libnx makes it the shared session (call before fsInitialize).
void captureRoot();
// The background plugin has no HEN session of its own (kaiHEN gives one only
// to programs hbloader starts). The app, which has one, hands copies of HEN's
// fs session and loader root to the plugin through the plugin's IPC service
// (published through HEN); the plugin keeps them until the console restarts.
// handoverToPlugin: in the app; adoptHen: in the plugin (takes the handles).
bool handoverToPlugin(std::string& said);
void adoptHen(uint32_t fsSession, uint32_t loaderRoot);  // Handles; INVALID_HANDLE (0) for none
vfs::Kind stat(const std::string& path, int64_t* size);
int64_t modifiedTime(const std::string& path);         // POSIX seconds, 0 if unknown
bool list(const std::string& path, std::vector<vfs::Entry>& out, std::string& err);

// An open file. read() is positional and safe from several threads at once.
struct Reader {
  virtual ~Reader() {}
  virtual int64_t read(int64_t off, void* buf, size_t len) = 0;  // bytes read, -1 on error
  int64_t size = 0;
};
std::unique_ptr<Reader> open(const std::string& path, std::string& err);

}  // namespace sysfs
