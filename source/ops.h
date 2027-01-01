// Background copy and checksum jobs for the web page.
#pragma once
#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include "net.h"

struct OpJob {
  int id = 0;
  std::string from, to;
  std::atomic<int64_t> total{0}, done{0};
  enum State { QUEUED, RUNNING, DONE, FAILED };
  std::atomic<int> state{QUEUED};
  std::atomic<bool> cancel{false};
  std::atomic<int> skipped{0};  // system files the console wouldn't open (in use): left out
  bool checksum = false;  // a checksum of `from` instead of a copy (`to` is empty)
  std::string sha256;     // the checksum, set before state becomes DONE
  std::string error;  // set before state becomes FAILED
  TransferRef stat;
};

// Queues a copy of a file or folder (with everything in it) to `to`, which
// must not exist yet. Returns null with err if it cannot start.
std::shared_ptr<OpJob> opsCopy(const std::string& from, const std::string& to, std::string& err);
// Queues working out a file's SHA-256 (it reads the whole file, so a big one
// takes as long as reading it from the card). Returns null with err if it
// cannot start.
std::shared_ptr<OpJob> opsChecksum(const std::string& path, std::string& err);
std::vector<std::shared_ptr<OpJob>> opsJobs();
// Starts the background worker now rather than for the first job. (The plugin:
// later there may be no piece of its heap left that is big enough for its stack.)
void opsReady();
void opsStop();
// Runs fn on the background worker (no detached threads: on the Switch
// std::thread::detach aborts the app).
void opsBackground(std::function<void()> fn);
void opsCancelAll();  // stops the running copy and drops queued ones (partial copies are deleted)
