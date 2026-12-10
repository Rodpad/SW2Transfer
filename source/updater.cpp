// Updates of the app itself: see updater.h.
#include "updater.h"

#include <switch.h>
#include <curl/curl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <vector>
#include <cctype>
#include <errno.h>

#include "net.h"  // logf

namespace updater {

static const char* API_LATEST = "https://api.github.com/repos/Rodpad/SW2Transfer/releases/latest";
static const char* DOWNLOAD_BASE = "https://github.com/Rodpad/SW2Transfer/releases/download/";
static const char* NEW_PATH = "sdmc:/switch/sw2transfer/sw2transfer.nro.new";
static const char* PART_PATH = "sdmc:/switch/sw2transfer/sw2transfer.nro.part";
static const char* DECLINED_PATH = "sdmc:/switch/sw2transfer/update-declined.txt";

static std::mutex mu;
static Status st;
static std::atomic<bool> busy{false};
static std::string latestTag;  // "v2.1.1"

static void setState(State s, const std::string& error = "") {
  std::lock_guard<std::mutex> lk(mu);
  st.state = s;
  st.error = error;
}

Status status() { std::lock_guard<std::mutex> lk(mu); return st; }

static std::atomic<bool> wantCheck{false}, wantDownload{false}, cancelled_{false};
void cancel() { cancelled_ = true; wantCheck = false; wantDownload = false; }
static std::atomic<double> notBefore{0};

// Each step is logged before it runs, so a crash shows in the log where it stopped.
static bool netReady(std::string& err) {
  static bool done = false, ok = false;
  static std::string why;
  if (done) { err = why; return ok; }
  done = true;
  logf("update: secure service");
  Result rc = sslInitialize(3);
  logf("update: secure service 0x%x", rc);
  if (R_FAILED(rc)) { why = "the secure connection service isn't available"; err = why; return false; }
  logf("update: download library");
  CURLcode cc = curl_global_init(CURL_GLOBAL_DEFAULT);
  logf("update: download library %d", (int)cc);
  if (cc != CURLE_OK) { why = "the download library couldn't start"; err = why; return false; }
  ok = true;
  return true;
}

static size_t toString(char* p, size_t sz, size_t n, void* u) { ((std::string*)u)->append(p, sz * n); return sz * n; }
static size_t toFile(char* p, size_t sz, size_t n, void* u) { return fwrite(p, sz, n, (FILE*)u) * sz; }
static int onProgress(void*, curl_off_t total, curl_off_t now, curl_off_t, curl_off_t) {
  if (cancelled_) return 1;  // the app is closing
  if (total > 0) { std::lock_guard<std::mutex> lk(mu); st.progress = (double)now / (double)total; }
  return 0;
}

// One GET; into a string (file null) or a file. Returns "" or what failed.
static std::string get(const std::string& url, std::string* body, FILE* file, long timeoutSec) {
  CURL* c = curl_easy_init();
  if (!c) return "couldn't start the download";
  std::string ua = std::string("SW2Transfer/") + APP_VERSION;
  struct curl_slist* hdrs = curl_slist_append(nullptr, "Accept: application/vnd.github+json");
  curl_easy_setopt(c, CURLOPT_URL, url.c_str());
  curl_easy_setopt(c, CURLOPT_USERAGENT, ua.c_str());
  if (body) curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdrs);
  curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
  curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 10L);
  curl_easy_setopt(c, CURLOPT_TIMEOUT, timeoutSec);
  curl_easy_setopt(c, CURLOPT_FAILONERROR, 1L);
  if (body) { curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, toString); curl_easy_setopt(c, CURLOPT_WRITEDATA, body); }
  else {
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, toFile); curl_easy_setopt(c, CURLOPT_WRITEDATA, file);
  }
  curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, onProgress); curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
  logf("update: asking %s", url.c_str());
  CURLcode rc = curl_easy_perform(c);
  { long code = 0; curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code); logf("update: answer %ld (curl %d)", code, (int)rc); }
  std::string err;
  if (rc != CURLE_OK) {
    long code = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
    err = code >= 400 ? "the server answered " + std::to_string(code) : curl_easy_strerror(rc);
    logf("update: GET %s: %s (curl %d)", url.c_str(), err.c_str(), (int)rc);
  }
  curl_slist_free_all(hdrs);
  curl_easy_cleanup(c);
  return err;
}

static std::vector<int> parts(const std::string& v) {
  std::vector<int> out;
  size_t i = (!v.empty() && (v[0] == 'v' || v[0] == 'V')) ? 1 : 0;
  while (i < v.size() && isdigit((unsigned char)v[i])) {
    int n = 0;
    while (i < v.size() && isdigit((unsigned char)v[i])) n = n * 10 + (v[i++] - '0');
    out.push_back(n);
    if (i < v.size() && v[i] == '.') i++; else break;
  }
  while (out.size() < 3) out.push_back(0);
  return out;
}
bool newer(const std::string& a, const std::string& b) { return parts(a) > parts(b); }

void checkAsync(double delaySec) {
  if (busy) return;
  notBefore = nowSec() + delaySec;
  setState(CHECKING);
  wantCheck = true;
}

static void doCheck() {
  {
    std::string body, err;
    if (netReady(err)) err = get(API_LATEST, &body, nullptr, 15);
    std::string tag;
    if (err.empty()) {
      size_t k = body.find("\"tag_name\"");
      size_t q1 = k == std::string::npos ? k : body.find('"', body.find(':', k) + 1);
      size_t q2 = q1 == std::string::npos ? q1 : body.find('"', q1 + 1);
      if (q2 == std::string::npos) err = "the answer had no version";
      else tag = body.substr(q1 + 1, q2 - q1 - 1);
    }
    if (!err.empty()) {
      setState(CHECK_FAILED, err);
    } else {
      std::string ver = tag[0] == 'v' || tag[0] == 'V' ? tag.substr(1) : tag;
      logf("update: latest release %s (this app %s)", tag.c_str(), APP_VERSION);
      { std::lock_guard<std::mutex> lk(mu); latestTag = tag; st.latest = ver; }
      setState(newer(ver, APP_VERSION) ? AVAILABLE : UP_TO_DATE);
    }
  }
}

static std::string sha256File(const char* path) {
  FILE* f = fopen(path, "rb");
  if (!f) return "";
  Sha256Context ctx; sha256ContextCreate(&ctx);
  std::vector<char> buf(1 << 20);
  size_t n;
  while ((n = fread(buf.data(), 1, buf.size(), f)) > 0) sha256ContextUpdate(&ctx, buf.data(), n);
  fclose(f);
  u8 h[32]; sha256ContextGetHash(&ctx, h);
  char hex[65];
  for (int i = 0; i < 32; i++) snprintf(hex + 2 * i, 3, "%02x", h[i]);
  return hex;
}

void downloadAsync() {
  std::string tag;
  { std::lock_guard<std::mutex> lk(mu); tag = latestTag; if (st.state != AVAILABLE && st.state != DOWNLOAD_FAILED) return; }
  if (tag.empty() || busy) return;
  { std::lock_guard<std::mutex> lk(mu); st.progress = 0; }
  setState(DOWNLOADING);
  wantDownload = true;
}

static void doDownload() {
  std::string tag;
  { std::lock_guard<std::mutex> lk(mu); tag = latestTag; }
  {
    std::string err, sums;
    if (!netReady(err)) { setState(DOWNLOAD_FAILED, err); return; }
    err = get(DOWNLOAD_BASE + tag + "/SHA256SUMS", &sums, nullptr, 30);
    std::string want;
    if (err.empty()) {
      size_t at = sums.find("sw2transfer.nro");
      size_t ls = at == std::string::npos ? at : sums.rfind('\n', at);
      ls = ls == std::string::npos ? 0 : ls + 1;
      if (at != std::string::npos && at - ls >= 64) want = sums.substr(ls, 64);
      if (want.size() != 64) err = "the release has no checksum for the app";
    }
    if (err.empty()) {
      remove(PART_PATH);
      FILE* f = fopen(PART_PATH, "wb");
      if (!f) err = "couldn't write to the SD card";
      else {
        err = get(DOWNLOAD_BASE + tag + "/sw2transfer.nro", nullptr, f, 600);
        if (fclose(f) != 0 && err.empty()) err = "couldn't write to the SD card";
      }
    }
    if (err.empty()) {
      std::string got = sha256File(PART_PATH);
      if (got != want) { err = "the download was damaged (checksum mismatch)"; logf("update: sha256 %s, want %s", got.c_str(), want.c_str()); }
    }
    if (err.empty()) {
      remove(NEW_PATH);
      if (rename(PART_PATH, NEW_PATH) != 0) err = "couldn't save the update";
    }
    if (!err.empty()) { remove(PART_PATH); setState(DOWNLOAD_FAILED, err); }
    else { logf("update: %s downloaded and checked", tag.c_str()); setState(READY); }
  }
}

void work() {
  if (wantCheck && nowSec() >= notBefore) { busy = true; wantCheck = false; doCheck(); busy = false; }
  if (wantDownload) { busy = true; wantDownload = false; doDownload(); busy = false; }
}

bool pending() { struct stat s; return status().state == READY && stat(NEW_PATH, &s) == 0; }

bool applyPending(const std::string& appPath, std::string& err) {
  struct stat s;
  if (stat(NEW_PATH, &s) != 0) { err = "no update waiting"; return false; }
  std::string old = appPath + ".old";
  remove(old.c_str());
  if (rename(appPath.c_str(), old.c_str()) != 0) { err = "couldn't move the old app aside (errno " + std::to_string(errno) + ")"; return false; }
  if (rename(NEW_PATH, appPath.c_str()) != 0) {
    err = "couldn't put the update in place (errno " + std::to_string(errno) + ")";
    rename(old.c_str(), appPath.c_str());  // back as it was
    return false;
  }
  remove(old.c_str());
  return true;
}

bool promptDeclined() {
  FILE* f = fopen(DECLINED_PATH, "r");
  if (!f) return false;
  char v[64] = {0};
  bool same = fgets(v, sizeof v, f) && strncmp(v, APP_VERSION, strlen(APP_VERSION)) == 0 &&
              (v[strlen(APP_VERSION)] == '\n' || v[strlen(APP_VERSION)] == 0);
  fclose(f);
  return same;
}
void declinePrompt() {
  if (FILE* f = fopen(DECLINED_PATH, "w")) { fprintf(f, "%s\n", APP_VERSION); fclose(f); }
}

}  // namespace updater
