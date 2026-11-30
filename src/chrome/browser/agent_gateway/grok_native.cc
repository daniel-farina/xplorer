// Copyright 2026 The Xplorer Authors.
// Use of this source code is governed by a BSD-style license.

#include "chrome/browser/agent_gateway/grok_native.h"

#include "build/build_config.h"

#if BUILDFLAG(IS_POSIX)
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#endif

#if BUILDFLAG(IS_WIN)
#include <windows.h>

#include "base/win/scoped_handle.h"
#endif

#include <cstring>
#include <optional>

#include <deque>
#include <map>
#include <set>
#include <utility>
#include <algorithm>
#include <vector>

#include "base/base_paths.h"
#include "base/command_line.h"
#include "base/files/file.h"
#include "base/files/file_path.h"
#include "base/files/file_enumerator.h"
#include "base/files/file_util.h"
#include "base/json/json_reader.h"
#include "base/json/json_writer.h"
#include "base/logging.h"
#include "base/no_destructor.h"
#include "base/path_service.h"
#include "base/posix/eintr_wrapper.h"
#include "base/process/launch.h"
#include "base/process/process.h"
#include "base/rand_util.h"
#include "base/strings/escape.h"
#include "base/strings/string_number_conversions.h"
#include "base/environment.h"
#include "base/strings/string_split.h"
#include "base/strings/string_util.h"
#include "base/strings/stringprintf.h"
#include "base/strings/utf_string_conversions.h"
#include "base/functional/bind.h"
#include "base/synchronization/lock.h"
#include "base/task/single_thread_task_runner.h"
#include "base/task/thread_pool.h"
#include "base/threading/platform_thread.h"
#include "base/time/time.h"
#include "chrome/browser/agent_gateway/agent_gateway.h"
#include "chrome/browser/agent_gateway/app_store.h"
#include "chrome/browser/agent_gateway/browser_api.h"
#include "chrome/browser/agent_gateway/cli_providers.h"
#include "chrome/browser/agent_gateway/focus_arbiter.h"
#include "chrome/browser/agent_gateway/scheduler.h"
#include "chrome/browser/agent_gateway/update_checker.h"
#if BUILDFLAG(IS_MAC)
#include "chrome/browser/xplorer_sparkle_updater.h"  // XPLORER: update controls
#endif
#include "chrome/browser/agent_gateway/xplorer_onboarding.h"
#include "chrome/browser/agent_gateway/xplorer_paths.h"
#include "chrome/browser/grok_companion/grok_companion_util.h"
#include "chrome/browser/agent_gateway/tab_screenshot.h"
#include "chrome/browser/profiles/profile_manager.h"
#include "chrome/browser/ui/browser_window/public/browser_window_interface.h"
#include "chrome/browser/ui/browser_window/public/browser_window_interface_iterator.h"
#include "chrome/browser/ui/navigator/browser_navigator.h"
#include "chrome/browser/ui/navigator/browser_navigator_params.h"
#include "chrome/common/chrome_isolated_world_ids.h"
#include "chrome/browser/ui/tabs/tab_enums.h"
#include "chrome/browser/ui/tabs/tab_strip_model.h"
#include "content/public/browser/browser_task_traits.h"

#include "content/public/browser/browser_thread.h"
#include "content/public/browser/render_frame_host.h"
#include "content/public/browser/web_contents.h"
#include "url/gurl.h"
#include "net/http/http_status_code.h"
#include "net/server/http_server_response_info.h"
#include "net/traffic_annotation/network_traffic_annotation_test_helper.h"

namespace agent_gateway {

std::vector<base::FilePath> GrokAuthFiles();
base::DictValue RunOAuthChatBlocking(const std::string& message,
                                     const std::string& model,
                                     const std::string& rules);

std::string LoadGrokAccountLabel();
std::string LoadGrokOAuthAccessToken();

namespace {

constexpr char kGrokBin[] = "grok";

}  // namespace

// Discover the grok CLI without following versioned download symlinks.
//
// IMPORTANT: do NOT call MakeAbsoluteFilePath() on candidates under
// ~/.grok/bin/ — that realpath()s the shim to
// ~/.grok/downloads/grok-<version>-…, which breaks the moment the user
// upgrades Grok (old version deleted, symlink retargeted). Keep the stable
// shim path so upgrades keep working without restarting Xplor… and so we
// don't pin a dead path into companion.json via WriteCompanionDiscovery.
base::FilePath ResolveGrokBinaryOnce() {
  if (const char* env = getenv("GROK_BIN"); env && *env) {
    base::FilePath from_env = base::FilePath::FromUTF8Unsafe(env);
    if (base::PathExists(from_env))
      return from_env;
  }
  base::FilePath home;
  if (base::PathService::Get(base::DIR_HOME, &home) && home.empty())
    home = base::FilePath();
  if (home.empty()) {
    if (const char* h = getenv("HOME"); h && *h)
      home = base::FilePath::FromUTF8Unsafe(h);
  }
  if (!home.empty()) {
    std::string companion_json;
    if (base::ReadFileToString(xplorer_paths::Resolve("companion.json"),
                               &companion_json)) {
      if (auto parsed =
              base::JSONReader::ReadDict(companion_json, base::JSON_PARSE_RFC)) {
        if (const std::string* bin = parsed->FindString("grok_bin");
            bin && !bin->empty()) {
          base::FilePath from_cfg = base::FilePath::FromUTF8Unsafe(*bin);
          // Reject dead pins left by older Xplor builds that wrote the
          // realpath of a versioned download into companion.json.
          if (base::PathExists(from_cfg))
            return from_cfg;
        }
      }
    }
#if BUILDFLAG(IS_WIN)
    // grok is an npm CLI; a global install lands under %APPDATA%\npm
    // (grok.cmd shim + grok.exe); `grok login` may also drop a private copy.
    for (const wchar_t* rel : {L"AppData\\Roaming\\npm\\grok.cmd",
                               L"AppData\\Roaming\\npm\\grok.exe",
                               L".grok\\bin\\grok.exe",
                               L".grok\\bin\\grok.cmd"}) {
      base::FilePath candidate = home.Append(rel);
      if (base::PathExists(candidate))
        return candidate;  // keep shim path; do not realpath
    }
#else
    for (const char* rel : {".grok/bin/grok", ".local/bin/grok"}) {
      base::FilePath candidate = home.AppendASCII(rel);
      if (base::PathExists(candidate))
        return candidate;  // keep shim path; do not realpath
    }
#endif
  }
#if !BUILDFLAG(IS_WIN)
  for (const char* abs :
       {"/opt/homebrew/bin/grok", "/usr/local/bin/grok"}) {
    base::FilePath candidate(abs);
    if (base::PathExists(candidate))
      return candidate;
  }
#endif
  // Bare name: base::LaunchProcess resolves it via PATH (CreateProcess
  // appends .exe on Windows), so a PATH-installed grok still launches.
  return base::FilePath::FromASCII(kGrokBin);
}

// Process-lifetime cache. Re-resolved when the path vanishes (Grok upgrades)
// or when GetGrokInstallStatus forces a refresh after a failed --version.
base::FilePath* GrokBinaryCache() {
  static base::NoDestructor<base::FilePath> cached(ResolveGrokBinaryOnce());
  return cached.get();
}

base::FilePath ResolveGrokBinary() {
  base::FilePath* cached = GrokBinaryCache();
  const base::FilePath bare = base::FilePath::FromASCII(kGrokBin);
  // Re-resolve if the cached path vanished (typical after a Grok CLI upgrade
  // that deleted the previous download). Bare "grok" is always kept —
  // LaunchProcess looks it up on PATH.
  if (*cached != bare && !base::PathExists(*cached))
    *cached = ResolveGrokBinaryOnce();
  return *cached;
}

// Force a fresh discovery and update the cache. Used when --version fails on
// the cached path (stale realpath of a deleted Grok download).
base::FilePath RefreshGrokBinary() {
  base::FilePath* cached = GrokBinaryCache();
  *cached = ResolveGrokBinaryOnce();
  return *cached;
}

namespace {
// In-memory ring of recent gateway events, surfaced by GET /api/logs + /logs.
struct GatewayLogRing {
  base::Lock lock;
  std::deque<base::DictValue> events;
};
GatewayLogRing& LogRing() {
  static base::NoDestructor<GatewayLogRing> ring;
  return *ring;
}
constexpr size_t kMaxLogEvents = 500;
}  // namespace

void RecordGatewayLog(const std::string& level,
                      const std::string& source,
                      const std::string& app_id,
                      const std::string& event,
                      const std::string& message,
                      int exit_code,
                      const std::string& detail) {
  base::DictValue e;
  // Microseconds since the Windows epoch (same format as registry timestamps);
  // the UI converts to Unix ms. Uses only long-stable base APIs.
  e.Set("ts_us", static_cast<double>(
                     base::Time::Now().ToDeltaSinceWindowsEpoch().InMicroseconds()));
  e.Set("level", level);
  e.Set("source", source);
  e.Set("event", event);
  e.Set("message", message);
  if (!app_id.empty())
    e.Set("app_id", app_id);
  if (exit_code >= 0)
    e.Set("exit_code", exit_code);
  if (!detail.empty())
    e.Set("detail", detail);
  GatewayLogRing& ring = LogRing();
  base::AutoLock auto_lock(ring.lock);
  ring.events.push_back(std::move(e));
  while (ring.events.size() > kMaxLogEvents)
    ring.events.pop_front();
}

std::vector<base::FilePath> GrokAuthFiles() {
  std::vector<base::FilePath> files;
  auto add = [&](base::FilePath path) {
    if (path.empty())
      return;
    if (std::find(files.begin(), files.end(), path) == files.end())
      files.push_back(path);
  };
  // The CLI honors GROK_HOME. This machine also keeps a session in
  // ~/.grok-apikey. Reading only ~/.grok made a finished login look signed out.
  if (const char* grok_home = getenv("GROK_HOME"); grok_home && *grok_home)
    add(base::FilePath::FromUTF8Unsafe(grok_home).AppendASCII("auth.json"));
  base::FilePath home;
  if (!base::PathService::Get(base::DIR_HOME, &home) || home.empty()) {
    if (const char* h = getenv("HOME"); h && *h)
      home = base::FilePath::FromUTF8Unsafe(h);
  }
  if (!home.empty()) {
    add(home.AppendASCII(".grok-apikey").AppendASCII("auth.json"));
    add(home.AppendASCII(".grok").AppendASCII("auth.json"));
  }
  return files;
}

namespace {
// Snapshot the ring (newest last) applying optional source/app filters + limit.
base::ListValue SnapshotGatewayLogs(const std::string& source_filter,
                                    const std::string& app_filter,
                                    size_t limit) {
  base::ListValue out;
  GatewayLogRing& ring = LogRing();
  base::AutoLock auto_lock(ring.lock);
  for (const auto& e : ring.events) {
    if (!source_filter.empty()) {
      const std::string* s = e.FindString("source");
      if (!s || *s != source_filter)
        continue;
    }
    if (!app_filter.empty()) {
      const std::string* a = e.FindString("app_id");
      if (!a || *a != app_filter)
        continue;
    }
    out.Append(e.Clone());
  }
  while (limit > 0 && out.size() > limit)
    out.erase(out.begin());
  return out;
}

base::FilePath UiDir() {
  const char* env = getenv("XPLORER_COMPANION_UI");
  if (!env || !*env)
    env = getenv("XBROWSER_COMPANION_UI");
  if (env && *env)
    return base::FilePath::FromUTF8Unsafe(env);
  // Packaged build: the UI ships beside the browser so the gateway is
  // self-contained on any machine. Without this, a downloaded build has no UI
  // on disk and every UI navigation (e.g. /search) falls through to the
  // auth-required path -> 401.
#if BUILDFLAG(IS_WIN)
  // The gateway runs inside chrome.dll, which the installer places in the
  // versioned dir (Application\<version>\); the companion UI ships there too
  // (chrome.release: %(VersionDir)s\companion\ui). DIR_MODULE is chrome.dll's
  // dir — the version dir for an install, or the flat dir for the portable zip
  // and dev builds — so this one check covers all three layouts. (DIR_EXE is
  // chrome.exe's dir, the parent dir for an install, handled as a fallback.)
  base::FilePath module_dir;
  if (base::PathService::Get(base::DIR_MODULE, &module_dir)) {
    base::FilePath bundled =
        module_dir.AppendASCII("companion").AppendASCII("ui");
    if (base::DirectoryExists(bundled))
      return bundled;
  }
#endif
  base::FilePath exe_dir;
  if (base::PathService::Get(base::DIR_EXE, &exe_dir)) {
#if BUILDFLAG(IS_WIN)
    // Portable zip: chrome.exe and the UI are flat in the same dir.
    base::FilePath bundled =
        exe_dir.AppendASCII("companion").AppendASCII("ui");
#else
    // macOS: DIR_EXE is Xplorer.app/Contents/MacOS, UI is at ../Resources/...
    base::FilePath bundled = exe_dir.DirName()
                                 .AppendASCII("Resources")
                                 .AppendASCII("companion")
                                 .AppendASCII("ui");
#endif
    if (base::DirectoryExists(bundled))
      return bundled;
  }
  // Dev checkouts: serve straight from the repo / well-known home dirs.
  base::FilePath home;
  if (!base::PathService::Get(base::DIR_HOME, &home))
    return base::FilePath();
  static constexpr const char* kCandidates[] = {
      "cli_experiment/xplorer/companion/ui",
      ".xplorer/companion/ui",
      ".xbrowser/companion/ui",
  };
  for (const char* rel : kCandidates) {
    base::FilePath candidate = home.AppendASCII(rel);
    if (base::DirectoryExists(candidate))
      return candidate;
  }
  return base::FilePath();
}

base::FilePath SessionsFile() {
  return xplorer_paths::Resolve("companion_sessions.json");
}

std::string PathOnly(const std::string& path) {
  return base::SplitString(path, "?", base::TRIM_WHITESPACE,
                           base::SPLIT_WANT_NONEMPTY)[0];
}

std::map<std::string, std::string> QueryParams(const std::string& path) {
  std::map<std::string, std::string> params;
  auto parts = base::SplitString(path, "?", base::TRIM_WHITESPACE,
                                 base::SPLIT_WANT_NONEMPTY);
  if (parts.size() < 2)
    return params;
  for (const auto& pair :
       base::SplitString(parts[1], "&", base::TRIM_WHITESPACE,
                         base::SPLIT_WANT_NONEMPTY)) {
    auto kv = base::SplitString(pair, "=", base::TRIM_WHITESPACE,
                                base::SPLIT_WANT_NONEMPTY);
    if (kv.size() == 2)
      params[kv[0]] = kv[1];
  }
  return params;
}

void SendBytes(net::HttpServer* server,
               int connection_id,
               net::HttpStatusCode code,
               std::string body,
               const char* content_type) {
  net::HttpServerResponseInfo resp(code);
  resp.SetBody(std::move(body), content_type);
  resp.AddHeader("Access-Control-Allow-Origin", "*");
  server->SendResponse(connection_id, resp, TRAFFIC_ANNOTATION_FOR_TESTS);
}

void SendJson(net::HttpServer* server,
              int connection_id,
              net::HttpStatusCode code,
              base::DictValue dict) {
  std::string json;
  base::JSONWriter::Write(dict, &json);
  SendBytes(server, connection_id, code, std::move(json), "application/json");
}

void SendJsonOnIO(net::HttpServer* server,
                  int connection_id,
                  net::HttpStatusCode code,
                  base::DictValue dict) {
  SendJson(server, connection_id, code, std::move(dict));
}

bool WantsHtml(const net::HttpServerRequestInfo& info) {
  auto it = info.headers.find("accept");
  if (it == info.headers.end())
    return false;
  return it->second.find("text/html") != std::string::npos;
}

// Extracts the first complete, balanced top-level JSON object ("{...}") from
// |text|, which may also contain prose and/or ```json markdown fences (the
// model's reply to the schedule-interpret prompt). Walks from the first '{',
// tracking brace depth while skipping over string literals (so braces inside
// quoted values don't unbalance the count) and their backslash escapes. Returns
// the substring of the first balanced object, or empty if none is found.
std::string ExtractFirstJsonObject(const std::string& text) {
  size_t start = text.find('{');
  if (start == std::string::npos)
    return std::string();
  int depth = 0;
  bool in_string = false;
  bool escaped = false;
  for (size_t i = start; i < text.size(); ++i) {
    const char c = text[i];
    if (in_string) {
      if (escaped) {
        escaped = false;
      } else if (c == '\\') {
        escaped = true;
      } else if (c == '"') {
        in_string = false;
      }
      continue;
    }
    if (c == '"') {
      in_string = true;
    } else if (c == '{') {
      ++depth;
    } else if (c == '}') {
      if (--depth == 0)
        return text.substr(start, i - start + 1);
    }
  }
  return std::string();
}

bool ServeUiFile(net::HttpServer* server,
                 int connection_id,
                 const std::string& name) {
  base::FilePath dir = UiDir();
  if (dir.empty())
    return false;
  base::FilePath file = dir.AppendASCII(name);
  if (!base::PathExists(file))
    return false;
  std::string content;
  if (!base::ReadFileToString(file, &content))
    return false;
  const char* ctype = "text/html";
  bool cacheable = false;
  if (base::EndsWith(name, ".css")) {
    ctype = "text/css";
  } else if (base::EndsWith(name, ".js")) {
    ctype = "application/javascript";
  } else if (base::EndsWith(name, ".ico")) {
    ctype = "image/x-icon";
    cacheable = true;
  } else if (base::EndsWith(name, ".png")) {
    ctype = "image/png";
    cacheable = true;
  } else if (base::EndsWith(name, ".svg")) {
    ctype = "image/svg+xml";
    cacheable = true;
  } else if (base::EndsWith(name, ".jpg") || base::EndsWith(name, ".jpeg")) {
    ctype = "image/jpeg";
    cacheable = true;
  } else if (base::EndsWith(name, ".webp")) {
    ctype = "image/webp";
    cacheable = true;
  }
  net::HttpServerResponseInfo resp(net::HTTP_OK);
  resp.SetBody(std::move(content), ctype);
  resp.AddHeader("Access-Control-Allow-Origin", "*");
  if (cacheable)
    resp.AddHeader("Cache-Control", "public, max-age=3600");
  server->SendResponse(connection_id, resp, TRAFFIC_ANNOTATION_FOR_TESTS);
  return true;
}

base::Lock& SessionsFileLock() {
  static base::NoDestructor<base::Lock> lock;
  return *lock;
}

base::DictValue LoadSessions() {
  base::AutoLock lock(SessionsFileLock());
  base::FilePath path = SessionsFile();
  if (path.empty())
    return base::DictValue();
  std::string json;
  if (!base::ReadFileToString(path, &json))
    return base::DictValue();
  auto parsed = base::JSONReader::ReadDict(json, base::JSON_PARSE_RFC);
  return parsed ? std::move(*parsed) : base::DictValue();
}

void SaveSessions(const base::DictValue& data) {
  base::AutoLock lock(SessionsFileLock());
  base::FilePath path = SessionsFile();
  if (path.empty())
    return;
  base::CreateDirectory(path.DirName());
  std::string json;
  if (base::JSONWriter::Write(data, &json)) {
    base::FilePath tmp = path.AddExtensionASCII("tmp");
    if (base::WriteFile(tmp, json))
      base::ReplaceFile(tmp, path, nullptr);
    else
      base::WriteFile(path, json);
  }
}

constexpr char kDefaultModel[] = "grok-composer-2.5-fast";
// Historical default for browser/search tools. Grok CLI ≥0.2 no longer exposes
// "grok-build" as a model id (it 400s with "unknown model id"). Keep the
// constant for settings migration, but MapModelId() rewrites it at resolve time.
constexpr char kSearchModel[] = "grok-build";
constexpr char kComposerModel[] = "grok-composer-2.5-fast";
// Current CLI default (see `grok models`) — used when remapping retired ids.
constexpr char kFallbackCloudModel[] = "grok-4.5";
constexpr char kSearchHomeBuild[] = "build";
constexpr char kSearchHomeWeb[] = "web";
constexpr char kSearchHomeWiki[] = "wiki";
constexpr char kGrokWikiHomeURL[] = "https://grokipedia.com/";

constexpr char kChatRules[] =
    "You are Grok, the native AI companion built into Xplor. Answer in "
    "plain language. You cannot call tools, MCP, or a command line from "
    "this chat. Do not say you will list tools, fetch tabs, or organize "
    "them yourself. If the user asks to organize tabs, a short confirmation "
    "is enough — the browser does that separately.";

constexpr char kBrowserChatRules[] =
    "You are Grok, the native AI companion built into Xplor, an AI-native web "
    "browser. Your browser-control tools (tabs, navigation, bookmarks, history, "
    "tab groups, click/type, screenshots, theme) are ALREADY loaded and ready in "
    "this session — call them directly and immediately. Do NOT announce that you "
    "are checking what tools are available, and do NOT run a tool-discovery/list "
    "step first; just act. "
    "Be efficient — act directly and minimize tool round-trips. To open or visit "
    "sites, call xplorer_new_tab / xplorer_navigate straight away; do NOT take "
    "screenshots, run xplorer_eval, or read page text just to 'look around'. Only "
    "inspect a page (read_text / observe / screenshot / eval) when the task "
    "genuinely needs its on-page content. For a batch task (e.g. 'open N sites'), "
    "just issue the N new_tab/navigate calls — don't inspect each one. "
    "You MUST control the real browser through these tools — never give manual "
    "instructions the user must follow themselves. "
    "To organize/group tabs: FIRST call xplorer_tabs to list every open tab, "
    "decide sensible groups yourself from each tab's real content/topic, then "
    "call xbrowser_group_tabs once per group with that group's tab_ids and a "
    "fitting title. Reason about the actual tabs — never use canned buckets. "
    "Use xbrowser_activate_tab / xbrowser_close_tab for focus and close. "
    "Bookmarks: xbrowser_bookmarks, xbrowser_add_bookmark, "
    "xbrowser_remove_bookmark. Navigation: xplorer_navigate or xplorer_new_tab.";

base::FilePath SettingsFile() {
  return xplorer_paths::Resolve("grok_settings.json");
}

base::Lock& SettingsFileLock() {
  static base::NoDestructor<base::Lock> lock;
  return *lock;
}

base::DictValue LoadSettings() {
  base::AutoLock lock(SettingsFileLock());
  base::FilePath path = SettingsFile();
  if (path.empty())
    return base::DictValue();
  std::string json;
  if (!base::ReadFileToString(path, &json))
    return base::DictValue();
  auto parsed = base::JSONReader::ReadDict(json, base::JSON_PARSE_RFC);
  return parsed ? std::move(*parsed) : base::DictValue();
}

void SaveSettings(const base::DictValue& settings) {
  base::AutoLock lock(SettingsFileLock());
  base::FilePath path = SettingsFile();
  if (path.empty())
    return;
  base::CreateDirectory(path.DirName());
  std::string json;
  if (base::JSONWriter::Write(settings, &json)) {
    base::FilePath tmp = path.AddExtensionASCII("tmp");
    if (base::WriteFile(tmp, json))
      base::ReplaceFile(tmp, path, nullptr);
    else
      base::WriteFile(path, json);
  }
}

// Writes the full ordered top-level "bookmarks" list, leaving every other key
// (model/…) untouched. This does NOT notify: the gateway runs on the IO thread,
// so the live-reload notify is posted to the UI thread separately (tab groupers
// live there).
void SaveBookmarkSettings(base::ListValue bookmarks) {
  base::DictValue settings = LoadSettings();
  settings.Set("bookmarks", std::move(bookmarks));
  SaveSettings(settings);
}

// Rewrite retired / empty model ids so we never hand the CLI a name it rejects
// with "unknown model id" (which the UI used to mis-read as "please log in").
std::string MapModelId(const std::string& model) {
  if (model.empty() || model == kSearchModel /* "grok-build" */)
    return kFallbackCloudModel;
  // The CLI lists grok-4.7 (API-key default). The OAuth chat proxy rejects it
  // with 404, which the sidebar showed as "empty response from Grok".
  if (model == "grok-4.7")
    return "grok-4.6";
  return model;
}

std::string GetConfiguredModel() {
  base::DictValue settings = LoadSettings();
  if (const std::string* model = settings.FindString("model");
      model && !model->empty()) {
    return MapModelId(*model);
  }
  return kDefaultModel;
}

void SetConfiguredModel(const std::string& model) {
  base::DictValue settings = LoadSettings();
  settings.Set("model", model);
  SaveSettings(settings);
}

std::string GetConfiguredSearchModel() {
  base::DictValue settings = LoadSettings();
  if (const std::string* model = settings.FindString("search_model");
      model && !model->empty()) {
    return MapModelId(*model);
  }
  return MapModelId(kSearchModel);
}

void SetConfiguredSearchModel(const std::string& model) {
  base::DictValue settings = LoadSettings();
  settings.Set("search_model", model);
  SaveSettings(settings);
}

std::string GetSearchHomeMode() {
  base::DictValue settings = LoadSettings();
  if (const std::string* mode = settings.FindString("search_home")) {
    if (*mode == kSearchHomeWeb)
      return kSearchHomeWeb;
    if (*mode == kSearchHomeWiki)
      return kSearchHomeWiki;
    if (*mode == kSearchHomeBuild)
      return kSearchHomeBuild;
  }
  return kSearchHomeWeb;
}

void SetSearchHomeMode(const std::string& mode) {
  base::DictValue settings = LoadSettings();
  std::string saved = kSearchHomeBuild;
  if (mode == kSearchHomeWeb)
    saved = kSearchHomeWeb;
  else if (mode == kSearchHomeWiki)
    saved = kSearchHomeWiki;
  settings.Set("search_home", saved);
  SaveSettings(settings);
}

// Agent turn budget for a single chat/search request. 25 was too low for
// multi-step browser tasks (open many tabs, then group) which ran out mid-task;
// default higher and let the user tune it in Settings.
constexpr int kDefaultMaxTurns = 50;

int GetConfiguredMaxTurns() {
  base::DictValue settings = LoadSettings();
  if (const std::optional<int> n = settings.FindInt("max_turns")) {
    if (*n >= 1 && *n <= 200)
      return *n;
  }
  return kDefaultMaxTurns;
}

void SetConfiguredMaxTurns(int turns) {
  base::DictValue settings = LoadSettings();
  const int clamped = turns < 1 ? 1 : (turns > 200 ? 200 : turns);
  settings.Set("max_turns", clamped);
  SaveSettings(settings);
}

// Reasoning effort for the chat. Fast ("low") by default; the sidebar gear
// exposes the full range. Passed to grok as --effort.
constexpr char kDefaultEffort[] = "low";

bool IsValidEffort(const std::string& e) {
  return e == "low" || e == "medium" || e == "high" || e == "xhigh" ||
         e == "max";
}

std::string GetConfiguredEffort() {
  base::DictValue settings = LoadSettings();
  if (const std::string* e = settings.FindString("effort")) {
    if (IsValidEffort(*e))
      return *e;
  }
  return kDefaultEffort;
}

void SetConfiguredEffort(const std::string& effort) {
  base::DictValue settings = LoadSettings();
  settings.Set("effort",
               IsValidEffort(effort) ? effort : std::string(kDefaultEffort));
  SaveSettings(settings);
}

std::string ResolveModel(const std::string* request_model) {
  if (request_model && !request_model->empty())
    return *request_model;
  return GetConfiguredModel();
}

bool SearchModeNeedsWebTools(const std::string& mode) {
  return mode == "web" || mode == "videos";
}

// Composer has no web search; route web/video search to a cloud model that does.
std::string ResolveSearchModel(const std::string& mode,
                               const std::string* request_model) {
  std::string model = MapModelId(
      request_model && !request_model->empty() ? *request_model
                                               : GetConfiguredSearchModel());
  // XPLORER: only grok-composer has in-context vision; image search must use it
  // regardless of the configured/default search model.
  if (mode == "images")
    return kComposerModel;
  // Composer is tool-less for web search — use the cloud fallback instead of
  // the retired "grok-build" id.
  if (SearchModeNeedsWebTools(mode) &&
      (model == kComposerModel || model == kDefaultModel))
    return kFallbackCloudModel;
  return model;
}

bool MessageNeedsBrowserTools(const std::string& message) {
  std::string lower = base::ToLowerASCII(message);
  static constexpr const char* kKeywords[] = {
      "tab",       "tabs",      "bookmark",  "bookmarks", "organize",
      "organise",  "group",     "browser",   "chrome",    "navigate",
      "close tab", "split tab", "history",   "xplorer",
  };
  for (const char* kw : kKeywords) {
    if (lower.find(kw) != std::string::npos)
      return true;
  }
  return false;
}

// Honor the model the user picked in the sidebar (or the configured default).
// We never auto-switch the model mid-conversation — grok locks a session to one
// agent and rejects a mid-session switch — so the UI keeps each conversation on
// one model (and starts a fresh chat when the user changes it).
//
// NOTE: historically this hard-coded "grok-build" so new chats got browser MCP
// tools. That model id was removed from the Grok CLI; forcing it made every
// message fail with "unknown model id", which the UI misclassified as "please
// sign in". Resolve from settings / request and MapModelId() the result.
std::string ResolveChatModel(const std::string& /*message*/,
                             const std::string* request_model) {
  if (request_model && !request_model->empty())
    return MapModelId(*request_model);
  return GetConfiguredModel();
}

const char* ChatRulesForMessage(const std::string& message) {
  if (MessageNeedsBrowserTools(message))
    return kBrowserChatRules;
  return kChatRules;
}

std::string ScheduledBrowserRules(const std::string& job_id,
                                  const std::string& label) {
  std::string rules(kBrowserChatRules);
  rules += " You are running a SCHEDULED BACKGROUND TASK ";
  if (!label.empty()) {
    rules += "\"";
    rules += label;
    rules += "\" ";
  }
  rules += "(id=" + job_id +
           "). CRITICAL TAB RULES: always open pages with xplorer_new_tab — "
           "NEVER call xplorer_navigate without an explicit tab id that this "
           "task opened. Every xplorer_new_tab must pass task_id=\"" +
           job_id +
           "\". Do not navigate, close, or reuse user tabs or bookmark sidebar "
           "tabs.";
  return rules;
}

std::string ModelDisplayName(const std::string& model) {
  if (cli_providers::IsCliModel(model))
    return cli_providers::DisplayNameForModel(model);
  if (model == "claude-opus-5")
    return "Claude Opus 5";
  if (model == "claude-sonnet-5")
    return "Claude Sonnet 5";
  if (model == "claude-haiku-4-5")
    return "Claude Haiku 4.5";
  if (model == "grok-composer-2.5-fast")
    return "Composer 2.5";
  if (model == "grok-build")
    return "Grok Build";
  return model;
}

void EnrichSettingsResponse(base::DictValue* d, int gateway_port) {
  if (!d)
    return;
  d->Set("companion_url",
         "http://127.0.0.1:" + base::NumberToString(gateway_port));
  d->Set("search_model", GetConfiguredSearchModel());
  d->Set("search_model_label", ModelDisplayName(GetConfiguredSearchModel()));
  d->Set("max_turns", GetConfiguredMaxTurns());
  d->Set("effort", GetConfiguredEffort());
  d->Set("grok_bin", ResolveGrokBinary().AsUTF8Unsafe());
  std::string gw_json;
  if (base::ReadFileToString(xplorer_paths::Resolve("gateway.json"),
                             &gw_json)) {
    if (auto parsed =
            base::JSONReader::ReadDict(gw_json, base::JSON_PARSE_RFC)) {
      if (const std::string* url = parsed->FindString("url"))
        d->Set("gateway_url", *url);
      if (const std::string* cdp = parsed->FindString("cdp_url"))
        d->Set("cdp_url", *cdp);
    }
  }
}

base::ListValue DefaultModelList() {
  base::ListValue models;
  for (const char* id :
       {"grok-composer-2.5-fast", "grok-build", "gemma-4-31b",
        "qwen3.6-35b-a3b"}) {
    base::DictValue m;
    m.Set("id", id);
    m.Set("label", ModelDisplayName(id));
    models.Append(std::move(m));
  }
  return models;
}

#if BUILDFLAG(IS_WIN)
// CreateProcess (under base::LaunchProcess / GetAppOutput) cannot execute a
// .cmd/.bat shim directly, and does not honor PATHEXT for a bare program name —
// but npm installs the grok CLI as grok.cmd. Re-route those through the command
// interpreter (cmd.exe /c) so the shim runs; a real .exe launches directly.
// NOTE: cmd.exe re-parses the line, so an arg with unquoted cmd metacharacters
// (& | < > ^) could be mis-split. base::CommandLine quotes args with spaces
// (which our prompts have), so cmd treats their contents literally; the residual
// risk is a space-less arg containing a metachar (rare for prompts/queries).
base::CommandLine MaybeWrapForWindowsShell(const base::CommandLine& cmd) {
  const base::FilePath prog = cmd.GetProgram();
  const base::FilePath::StringType ext = prog.Extension();
  const bool is_batch =
      base::FilePath::CompareEqualIgnoreCase(ext, FILE_PATH_LITERAL(".cmd")) ||
      base::FilePath::CompareEqualIgnoreCase(ext, FILE_PATH_LITERAL(".bat"));
  const bool bare_name = !prog.IsAbsolute() && ext.empty();
  if (!is_batch && !bare_name)
    return cmd;
  base::FilePath comspec;
  if (const char* cs = getenv("ComSpec"); cs && *cs)
    comspec = base::FilePath::FromUTF8Unsafe(cs);
  else
    comspec = base::FilePath(FILE_PATH_LITERAL("cmd.exe"));
  base::CommandLine wrapped(comspec);
  wrapped.AppendArg("/c");
  wrapped.AppendArgPath(prog);
  for (const auto& arg : cmd.GetArgs())
    wrapped.AppendArgNative(arg);
  return wrapped;
}
#endif  // BUILDFLAG(IS_WIN)

// ---- In-browser Grok OAuth login (same idea as AskHere / Xnative) ---------
// Spawns `grok login --oauth`, which prints an auth.x.ai URL and listens on a
// loopback callback. We surface the URL and open it in an Xplor tab so the
// user never has to drop to a terminal.
struct GrokLoginState {
  base::Lock lock;
  bool running = false;
  bool done = false;
  bool ok = false;
  // Welcome sets this false and navigates the current tab itself, so the
  // worker must not also open a second auth tab.
  bool open_tab = true;
  std::string url;
  std::string error;
  std::string message;
};

GrokLoginState& LoginState() {
  static base::NoDestructor<GrokLoginState> s;
  return *s;
}

// Pull the first https://auth.x.ai… URL out of CLI output.
std::string ExtractGrokAuthUrl(const std::string& text) {
  static constexpr const char* kPrefixes[] = {
      "https://auth.x.ai",
      "http://auth.x.ai",
  };
  for (const char* prefix : kPrefixes) {
    size_t pos = text.find(prefix);
    if (pos == std::string::npos)
      continue;
    size_t end = pos;
    while (end < text.size() &&
           !base::IsAsciiWhitespace(static_cast<unsigned char>(text[end])) &&
           text[end] != '"' && text[end] != '\'') {
      ++end;
    }
    // Trim trailing punctuation the CLI sometimes leaves on the line.
    while (end > pos &&
           (text[end - 1] == '.' || text[end - 1] == ')' ||
            text[end - 1] == ',' || text[end - 1] == ']')) {
      --end;
    }
    return text.substr(pos, end - pos);
  }
  return {};
}

// The Grok CLI opens the system default browser (often Chrome) itself.
// That second window consumes the same sign-in link, so Allow lands back
// on the login page. Close those foreign tabs; Xplor keeps the only one.
void CloseForeignAuthTabsOnce() {
#if BUILDFLAG(IS_MAC)
  const char* script =
      "on closeAuth(appName)\n"
      "  tell application \"System Events\"\n"
      "    if appName is not in (name of processes) then return\n"
      "  end tell\n"
      "  try\n"
      "    tell application appName\n"
      "      repeat with w in windows\n"
      "        set i to (count of tabs of w)\n"
      "        repeat while i > 0\n"
      "          try\n"
      "            set u to URL of tab i of w\n"
      "            if u contains \"accounts.x.ai\" or u contains \"auth.x.ai\" then\n"
      "              close tab i of w\n"
      "            end if\n"
      "          end try\n"
      "          set i to i - 1\n"
      "        end repeat\n"
      "      end repeat\n"
      "    end tell\n"
      "  end try\n"
      "end closeAuth\n"
      "closeAuth(\"Google Chrome\")\n"
      "closeAuth(\"Safari\")\n"
      "closeAuth(\"Microsoft Edge\")\n"
      "closeAuth(\"Brave Browser\")\n"
      "closeAuth(\"Arc\")\n";
  base::CommandLine cmd(base::FilePath("/usr/bin/osascript"));
  cmd.AppendArg("-e");
  cmd.AppendArg(script);
  base::LaunchOptions options;
  base::LaunchProcess(cmd, options);
#endif
}

void CloseForeignAuthTabsSoon() {
  base::ThreadPool::PostTask(
      FROM_HERE, {base::TaskPriority::USER_VISIBLE, base::MayBlock()},
      base::BindOnce([] {
        for (int i = 0; i < 8; ++i) {
          CloseForeignAuthTabsOnce();
          base::PlatformThread::Sleep(base::Milliseconds(400));
        }
      }));
}

void OpenUrlInXplorTab(const std::string& url) {
  if (url.empty())
    return;
  content::GetUIThreadTaskRunner({})->PostTask(
      FROM_HERE, base::BindOnce(
                     [](std::string u) {
                       Profile* profile = ProfileManager::GetLastUsedProfile();
                       if (!profile)
                         return;
                       NavigateParams params(profile, GURL(u),
                                             ui::PAGE_TRANSITION_LINK);
                       params.disposition =
                           WindowOpenDisposition::NEW_FOREGROUND_TAB;
                       Navigate(&params);
                     },
                     url));
}

bool IsGrokSignInUrl(const GURL& url, const GURL& welcome) {
  if (!url.SchemeIsHTTPOrHTTPS())
    return false;
  const std::string_view host = url.host();
  // The consent page is accounts.x.ai, not auth.x.ai. The success screen
  // ("Connection successful") stays on that host.
  if (host == "accounts.x.ai" || host == "auth.x.ai")
    return true;
  if (base::EndsWith(host, ".x.ai", base::CompareCase::INSENSITIVE_ASCII) &&
      url.path().find("oauth") != std::string::npos)
    return true;
  // CLI loopback callback, not the companion gateway.
  if ((host == "127.0.0.1" || host == "localhost") &&
      url.EffectiveIntPort() != welcome.EffectiveIntPort())
    return true;
  return false;
}

bool IsWelcomeTab(const GURL& url, const GURL& welcome) {
  return url.host() == welcome.host() && url.path() == welcome.path() &&
         url.EffectiveIntPort() == welcome.EffectiveIntPort();
}

// Bring the user back to the wizard. Prefer the existing welcome tab so a
// "Connection successful" page does not strand them.
void ReturnToOnboardingStep(const std::string& step) {
  content::GetUIThreadTaskRunner({})->PostTask(
      FROM_HERE, base::BindOnce(
                     [](std::string step) {
                       GURL welcome = grok_companion::GetWelcomeURL();
                       if (!welcome.is_valid())
                         return;
                       GURL::Replacements repl;
                       const std::string query = "step=" + step;
                       repl.SetQueryStr(query);
                       const GURL dest = welcome.ReplaceComponents(repl);
                       BrowserWindowInterface* target = nullptr;
                       int welcome_index = -1;
                       ForEachCurrentBrowserWindowInterfaceOrderedByActivation(
                           [&](BrowserWindowInterface* browser) {
                             if (!browser || !browser->GetTabStripModel())
                               return true;
                             TabStripModel* model = browser->GetTabStripModel();
                             for (int i = 0; i < model->count(); ++i) {
                               content::WebContents* contents =
                                   model->GetWebContentsAt(i);
                               if (contents &&
                                   IsWelcomeTab(contents->GetVisibleURL(),
                                                welcome)) {
                                 target = browser;
                                 welcome_index = i;
                                 return false;
                               }
                             }
                             return true;
                           });
                       if (!target) {
                         ForEachCurrentBrowserWindowInterfaceOrderedByActivation(
                             [&](BrowserWindowInterface* browser) {
                               if (!browser || !browser->GetTabStripModel())
                                 return true;
                               TabStripModel* model =
                                   browser->GetTabStripModel();
                               for (int i = 0; i < model->count(); ++i) {
                                 content::WebContents* contents =
                                     model->GetWebContentsAt(i);
                                 if (contents &&
                                     IsGrokSignInUrl(contents->GetVisibleURL(),
                                                     welcome)) {
                                   target = browser;
                                   welcome_index = i;
                                   return false;
                                 }
                               }
                               return true;
                             });
                       }
                       if (!target || welcome_index < 0)
                         return;
                       TabStripModel* model = target->GetTabStripModel();
                       model->ActivateTabAt(welcome_index);
                       NavigateParams params(target, dest,
                                             ui::PAGE_TRANSITION_AUTO_TOPLEVEL);
                       params.disposition = WindowOpenDisposition::CURRENT_TAB;
                       Navigate(&params);
                       // Close leftover sign-in tabs so the success page is
                       // not what they land on next.
                       for (int i = model->count() - 1; i >= 0; --i) {
                         if (i == model->active_index())
                           continue;
                         content::WebContents* contents =
                             model->GetWebContentsAt(i);
                         if (contents &&
                             IsGrokSignInUrl(contents->GetVisibleURL(),
                                             welcome)) {
                           model->CloseWebContentsAt(
                               i, TabCloseTypes::CLOSE_USER_GESTURE);
                         }
                       }
                     },
                     step));
}

void InjectContinueSetupButton(content::WebContents* contents,
                               const GURL& dest) {
  // ExecuteJavaScript() CHECK-fails on https pages. Isolated-world injection
  // is the path the rest of Xplor uses, and only on a live committed frame.
  content::RenderFrameHost* frame =
      contents ? contents->GetPrimaryMainFrame() : nullptr;
  if (!frame || !frame->IsRenderFrameLive() || !frame->IsActive())
    return;
  const std::string js = base::StringPrintf(
      R"JS((() => {
        if (document.getElementById('xplor-continue-setup')) return;
        const a = document.createElement('a');
        a.id = 'xplor-continue-setup';
        a.href = '%s';
        a.textContent = 'Continue setup';
        a.style.cssText = 'position:fixed;z-index:2147483647;right:28px;bottom:28px;background:#f3f3f5;color:#111114;padding:12px 18px;border-radius:999px;font:600 14px -apple-system,sans-serif;text-decoration:none;box-shadow:0 8px 24px rgba(0,0,0,.2)';
        (document.body || document.documentElement).appendChild(a);
      })())JS",
      dest.spec().c_str());
  frame->ExecuteJavaScriptInIsolatedWorld(
      base::UTF8ToUTF16(js), base::DoNothing(),
      ISOLATED_WORLD_ID_CHROME_INTERNAL);
}

void WatchSignInTabs() {
  GURL welcome = grok_companion::GetWelcomeURL();
  if (!welcome.is_valid())
    return;
  GURL::Replacements repl;
  repl.SetQueryStr("step=import");
  const GURL dest = welcome.ReplaceComponents(repl);
  bool success = false;
  ForEachCurrentBrowserWindowInterfaceOrderedByActivation(
      [&](BrowserWindowInterface* browser) {
        if (!browser || !browser->GetTabStripModel())
          return true;
        TabStripModel* model = browser->GetTabStripModel();
        for (int i = 0; i < model->count(); ++i) {
          content::WebContents* contents = model->GetWebContentsAt(i);
          if (!contents || !IsGrokSignInUrl(contents->GetVisibleURL(), welcome))
            continue;
          InjectContinueSetupButton(contents, dest);
          const std::u16string title = contents->GetTitle();
          if (title.find(u"Connection successful") != std::u16string::npos ||
              title.find(u"You can close this window") != std::u16string::npos)
            success = true;
        }
        return true;
      });
  bool running = false;
  {
    base::AutoLock lock(LoginState().lock);
    running = LoginState().running;
  }
  // Don't navigate away on the success title alone. That cancels the
  // loopback callback before the token is written, and the welcome screen
  // comes back still signed out.
  if (success && !LoadGrokOAuthAccessToken().empty()) {
    ReturnToOnboardingStep("account");
    return;
  }
  if (running) {
    content::GetUIThreadTaskRunner({})->PostDelayedTask(
        FROM_HERE, base::BindOnce(&WatchSignInTabs), base::Milliseconds(500));
  }
}

// True when any Grok auth file looks like a usable OAuth/API session.
bool GrokAuthFileLooksValid() {
  for (const base::FilePath& auth : GrokAuthFiles()) {
    std::string contents;
    if (!base::ReadFileToString(auth, &contents) || contents.size() < 20)
      continue;
    if (contents.find("access_token") != std::string::npos ||
        contents.find("refresh_token") != std::string::npos ||
        contents.find("api_key") != std::string::npos ||
        contents.find("XAI_API_KEY") != std::string::npos) {
      return true;
    }
  }
  return false;
}

base::DictValue GrokLoginStatusDict() {
  bool running = false;
  bool done = false;
  bool ok = false;
  std::string url;
  std::string error;
  std::string message;
  {
    // Copy under the lock, then drop it. This function is also called while
    // the caller already holds the lock; locking again deadlocks the gateway
    // and freezes "Opening sign-in…".
    GrokLoginState& s = LoginState();
    base::AutoLock lock(s.lock);
    running = s.running;
    done = s.done;
    ok = s.ok;
    url = s.url;
    error = s.error;
    message = s.message;
  }
  base::DictValue d;
  d.Set("running", running);
  d.Set("done", done);
  d.Set("ok", ok);
  const bool has_token = !LoadGrokOAuthAccessToken().empty();
  d.Set("logged_in", has_token);
  d.Set("has_token", has_token);
  const std::string account = LoadGrokAccountLabel();
  if (!account.empty())
    d.Set("account", account);
  if (!url.empty())
    d.Set("url", url);
  if (!error.empty())
    d.Set("error", error);
  if (!message.empty())
    d.Set("message", message);
  return d;
}

// Background worker: run `grok login --oauth`, open the consent URL in Xplor,
// wait for the CLI to finish (callback on 127.0.0.1), update LoginState.
void RunGrokLoginOAuthWorker() {
  base::CommandLine cmd(ResolveGrokBinary());
  cmd.AppendArg("login");
  cmd.AppendArg("--oauth");

  // Capture both stdout and stderr — the CLI prints the URL on either.
  std::string output;
  int exit_code = -1;
  bool ran = false;
#if BUILDFLAG(IS_WIN)
  base::CommandLine wrapped = MaybeWrapForWindowsShell(cmd);
  ran = base::GetAppOutputWithExitCode(wrapped, &output, &exit_code);
#else
  // Prefer a pipe that merges stderr so we see "Open this URL…" even when
  // the CLI writes it to stderr. GetAppOutput only captures stdout.
  int pipe_fds[2] = {-1, -1};
  if (pipe(pipe_fds) == 0) {
    const int devnull = open("/dev/null", O_RDWR);
    base::LaunchOptions options;
    // Write the session into the same home we read, not an empty ~/.grok.
    for (const base::FilePath& auth : GrokAuthFiles()) {
      if (base::PathExists(auth) && auth.DirName().BaseName().value() != ".grok") {
        options.environment["GROK_HOME"] = auth.DirName().AsUTF8Unsafe();
        break;
      }
    }
    options.fds_to_remap.emplace_back(pipe_fds[1], STDOUT_FILENO);
    options.fds_to_remap.emplace_back(pipe_fds[1], STDERR_FILENO);
    if (devnull >= 0)
      options.fds_to_remap.emplace_back(devnull, STDIN_FILENO);
    base::Process process = base::LaunchProcess(cmd, options);
    close(pipe_fds[1]);
    if (devnull >= 0)
      close(devnull);
    if (process.IsValid()) {
      ran = true;
      // Non-blocking so we can enforce a wall-clock timeout while the CLI
      // waits on the OAuth loopback callback.
      fcntl(pipe_fds[0], F_SETFL, O_NONBLOCK);
      char buf[1024];
      bool opened_tab = false;
      bool child_exited = false;
      const base::TimeTicks deadline =
          base::TimeTicks::Now() + base::Minutes(10);
      // base::Process has no IsRunning(); probe with a zero-timeout wait.
      auto still_running = [&]() -> bool {
        if (child_exited)
          return false;
        int code = -1;
        if (process.WaitForExitWithTimeout(base::TimeDelta(), &code)) {
          exit_code = code;
          child_exited = true;
          return false;
        }
        return true;
      };
      while (base::TimeTicks::Now() < deadline) {
        const int n = HANDLE_EINTR(read(pipe_fds[0], buf, sizeof(buf)));
        if (n > 0) {
          output.append(buf, static_cast<size_t>(n));
          if (!opened_tab) {
            std::string url = ExtractGrokAuthUrl(output);
            if (!url.empty()) {
              bool open_tab = true;
              {
                base::AutoLock lock(LoginState().lock);
                LoginState().url = url;
                LoginState().message =
                    "Complete sign-in in this browser, then you'll come back here.";
                open_tab = LoginState().open_tab;
              }
              if (open_tab)
                OpenUrlInXplorTab(url);
              CloseForeignAuthTabsSoon();
              opened_tab = true;
            }
          }
          continue;
        }
        if (n == 0) {
          break;  // EOF — child closed the pipe.
        }
        // n < 0: EAGAIN / nothing ready yet.
        if (!still_running()) {
          while (true) {
            const int m = HANDLE_EINTR(read(pipe_fds[0], buf, sizeof(buf)));
            if (m <= 0)
              break;
            output.append(buf, static_cast<size_t>(m));
          }
          break;
        }
        base::PlatformThread::Sleep(base::Milliseconds(100));
      }
      if (still_running()) {
        process.Terminate(/*exit_code=*/0, /*wait=*/false);
        exit_code = -1;
        {
          base::AutoLock lock(LoginState().lock);
          LoginState().error = "Sign-in timed out. Click Sign in to try again.";
        }
      } else if (!child_exited) {
        process.WaitForExit(&exit_code);
      }
      close(pipe_fds[0]);
    } else {
      close(pipe_fds[0]);
    }
  } else {
    ran = base::GetAppOutputWithExitCode(cmd, &output, &exit_code);
  }
#endif

  // Fallback for Windows (or pipe failure): open any URL we got from output.
  if (!output.empty()) {
    std::string url = ExtractGrokAuthUrl(output);
    if (!url.empty()) {
      bool open_tab = true;
      {
        base::AutoLock lock(LoginState().lock);
        open_tab = LoginState().open_tab;
        if (LoginState().url.empty())
          LoginState().url = url;
      }
      if (open_tab)
        OpenUrlInXplorTab(url);
      CloseForeignAuthTabsSoon();
    }
  }

  const bool saved = !LoadGrokOAuthAccessToken().empty();
  const bool ok = ran && exit_code == 0 && saved;
  bool welcome_flow = false;
  {
    base::AutoLock lock(LoginState().lock);
    LoginState().running = false;
    LoginState().done = true;
    LoginState().ok = ok;
    welcome_flow = !LoginState().open_tab;
    if (ok) {
      LoginState().message = "Signed in ✓";
      LoginState().error.clear();
    } else if (LoginState().error.empty()) {
      LoginState().error =
          ran ? (saved ? "Sign-in did not complete. Try again."
                     : "Sign-in finished, but no Grok token was saved. Try again.")
              : "Could not start Grok login. Is the Grok CLI installed?";
      LoginState().message.clear();
    }
  }
  // Only return to the onboarding wizard when sign-in was launched from
  // /welcome (not from Settings or the Chat sidebar).
  if (welcome_flow)
    ReturnToOnboardingStep("account");
}

// Remove signed-in OAuth/API accounts from all Grok auth.json locations
// (GROK_HOME, ~/.grok-apikey, ~/.grok). Leaves unrelated keys untouched.
base::DictValue SignOutGrokOAuth() {
  const std::vector<base::FilePath> files = GrokAuthFiles();
  base::DictValue result;
  if (files.empty()) {
    result.Set("ok", false);
    result.Set("error", "Could not find your home folder.");
    return result;
  }
  bool any_written = false;
  for (const base::FilePath& path : files) {
    if (!base::PathExists(path))
      continue;
    std::string contents;
    base::DictValue kept;
    if (base::ReadFileToString(path, &contents)) {
      if (auto root = base::JSONReader::ReadDict(contents, base::JSON_PARSE_RFC)) {
        for (auto [name, value] : *root) {
          if (value.is_dict()) {
            const base::DictValue& d = value.GetDict();
            if (d.FindString("refresh_token") || d.FindString("access_token") ||
                d.FindString("api_key")) {
              continue;
            }
          }
          if (value.is_string() &&
              (name == "api_key" || name == "access_token" ||
               name == "refresh_token")) {
            continue;
          }
          kept.Set(name, value.Clone());
        }
      }
    }
    std::string json = "{}";
    base::JSONWriter::Write(kept, &json);
    if (base::WriteFile(path, json))
      any_written = true;
  }
  (void)any_written;
  {
    base::AutoLock lock(LoginState().lock);
    LoginState().running = false;
    LoginState().done = true;
    LoginState().ok = false;
    LoginState().url.clear();
    LoginState().error.clear();
    LoginState().message = "Signed out";
  }
  result.Set("ok", true);
  result.Set("logged_in", false);
  return result;
}

// Kick off OAuth login if not already running. Returns current status dict.
// |open_tab| is false for the welcome wizard, which navigates the current tab.
base::DictValue StartGrokLoginOAuth(bool open_tab) {
  bool already = false;
  {
    base::AutoLock lock(LoginState().lock);
    already = LoginState().running;
    if (!already) {
      LoginState().running = true;
      LoginState().done = false;
      LoginState().ok = false;
      LoginState().open_tab = open_tab;
      LoginState().url.clear();
      LoginState().error.clear();
      LoginState().message = open_tab ? "Opening browser for sign-in…"
                                      : "Continue sign-in in this tab.";
    }
  }
  if (!already) {
    if (!open_tab) {
      content::GetUIThreadTaskRunner({})->PostTask(
          FROM_HERE, base::BindOnce(&WatchSignInTabs));
    }
    base::ThreadPool::PostTask(
        FROM_HERE,
        {base::MayBlock(), base::TaskPriority::USER_VISIBLE,
         base::TaskShutdownBehavior::CONTINUE_ON_SHUTDOWN},
        base::BindOnce(&RunGrokLoginOAuthWorker));
  }
  return GrokLoginStatusDict();
}

// Whether the grok CLI ("Grok Build") is actually runnable — via an npm shim,
// PATH, or an absolute path. The companion UI calls this to prompt the user to
// install Grok Build before creating/building apps (which shell out to grok).
// Runs `<grok> --version`; a clean exit means it's installed. Cross-platform.
//
// On failure, re-resolves the binary once: the process may still be holding a
// cached realpath of a previous Grok download that was deleted by an upgrade.
base::DictValue GetGrokInstallStatus() {
  auto try_version = [](const base::FilePath& bin, std::string* out,
                        int* exit_code) -> bool {
    if (bin.empty())
      return false;
    // Skip the probe when an absolute/relative path is gone — LaunchProcess
    // on a missing file is noisy and slow. Bare "grok" is still worth trying
    // (PATH lookup).
    if (bin != base::FilePath::FromASCII(kGrokBin) && !base::PathExists(bin))
      return false;
    base::CommandLine cmd(bin);
    cmd.AppendArg("--version");
#if BUILDFLAG(IS_WIN)
    cmd = MaybeWrapForWindowsShell(cmd);
#endif
    return base::GetAppOutputWithExitCode(cmd, out, exit_code);
  };

  base::FilePath bin = ResolveGrokBinary();
  std::string out;
  int exit_code = -1;
  bool ran = try_version(bin, &out, &exit_code);
  bool installed = ran && exit_code == 0;

  if (!installed) {
    // Force a fresh discovery (clears a stale cached realpath) and retry.
    bin = RefreshGrokBinary();
    out.clear();
    exit_code = -1;
    ran = try_version(bin, &out, &exit_code);
    installed = ran && exit_code == 0;
  }

  base::DictValue d;
  d.Set("installed", installed);
  d.Set("path", bin.AsUTF8Unsafe());
  d.Set("logged_in", installed && GrokAuthFileLooksValid());
  if (installed) {
    std::string version =
        std::string(base::TrimWhitespaceASCII(out, base::TRIM_ALL));
    if (version.size() > 80)
      version.resize(80);
    d.Set("version", version);
  }
  return d;
}

struct GrokModelCacheState {
  base::Lock lock;
  base::ListValue models;
  base::TimeTicks cached_at;
  bool was_fallback = false;
};

GrokModelCacheState& GrokModelCache() {
  static base::NoDestructor<GrokModelCacheState> s;
  return *s;
}

void InvalidateGrokModelCache() {
  auto& s = GrokModelCache();
  base::AutoLock l(s.lock);
  s.models.clear();
  s.cached_at = base::TimeTicks();
  s.was_fallback = false;
}

base::ListValue ListGrokModels() {
  // "grok models" is a ~1s synchronous subprocess; cache successes for 5m and
  // fallback failures for 30s so a missing grok binary doesn't stall every API
  // call.
  {
    auto& s = GrokModelCache();
    base::AutoLock l(s.lock);
    const base::TimeDelta ttl =
        s.was_fallback ? base::Seconds(30) : base::Minutes(5);
    if (!s.models.empty() && base::TimeTicks::Now() - s.cached_at < ttl)
      return s.models.Clone();
  }
  base::CommandLine cmd(base::CommandLine::NO_PROGRAM);
  cmd.SetProgram(ResolveGrokBinary());
  cmd.AppendArg("models");
#if BUILDFLAG(IS_WIN)
  cmd = MaybeWrapForWindowsShell(cmd);
#endif
  std::string output;
  if (!base::GetAppOutput(cmd, &output) || output.empty()) {
    base::ListValue fallback = DefaultModelList();
    auto& s = GrokModelCache();
    base::AutoLock l(s.lock);
    s.models = fallback.Clone();
    s.cached_at = base::TimeTicks::Now();
    s.was_fallback = true;
    return fallback;
  }

  base::ListValue models;
  for (const auto& line :
       base::SplitString(output, "\n", base::TRIM_WHITESPACE,
                         base::SPLIT_WANT_NONEMPTY)) {
    if (base::StartsWith(line, "Default model") ||
        base::StartsWith(line, "Available models") ||
        base::StartsWith(line, "You are logged in"))
      continue;
    if (line.find("grok-") == std::string::npos &&
        line.find("gemma-") == std::string::npos &&
        line.find("qwen") == std::string::npos)
      continue;
    std::string id = line;
    for (const char* prefix : {"* ", "- ", "  "}) {
      if (base::StartsWith(id, prefix))
        id = id.substr(strlen(prefix));
    }
    auto space = id.find(' ');
    if (space != std::string::npos)
      id = id.substr(0, space);
    if (id.empty() || id == "Default")
      continue;
    id = MapModelId(id);
    bool already = false;
    for (const auto& existing : models) {
      if (!existing.is_dict())
        continue;
      const std::string* existing_id = existing.GetDict().FindString("id");
      if (existing_id && *existing_id == id)
        already = true;
    }
    if (already)
      continue;
    base::DictValue m;
    m.Set("id", id);
    m.Set("label", ModelDisplayName(id));
    models.Append(std::move(m));
  }
  if (models.empty()) {
    base::ListValue fallback = DefaultModelList();
    auto& s = GrokModelCache();
    base::AutoLock l(s.lock);
    s.models = fallback.Clone();
    s.cached_at = base::TimeTicks::Now();
    s.was_fallback = true;
    return fallback;
  }
  {
    auto& s = GrokModelCache();
    base::AutoLock l(s.lock);
    s.models = models.Clone();
    s.cached_at = base::TimeTicks::Now();
    s.was_fallback = false;
  }
  return models;
}

struct SearchImageInput {
  std::string data;
  std::string mime = "image/png";
};

std::string TrimUrlTrailingPunct(std::string url) {
  while (!url.empty()) {
    const char c = url.back();
    if (c == ')' || c == ']' || c == '}' || c == '.' || c == ',' ||
        c == ';' || c == '"' || c == '\'' || c == '>' || c == '<')
      url.pop_back();
    else
      break;
  }
  return url;
}

bool IsHttpUrl(const std::string& url) {
  return base::StartsWith(url, "http://") || base::StartsWith(url, "https://");
}

bool IsThemeHex(const std::string& color) {
  if (color.size() != 7 || color[0] != '#')
    return false;
  for (size_t i = 1; i < color.size(); ++i) {
    if (!base::IsHexDigit(color[i]))
      return false;
  }
  return true;
}

std::string DetectProvider(const std::string& url) {
  if (url.find("youtube.com") != std::string::npos ||
      url.find("youtu.be") != std::string::npos)
    return "youtube";
  if (url.find("vimeo.com") != std::string::npos)
    return "vimeo";
  if (url.find("dailymotion.com") != std::string::npos)
    return "dailymotion";
  if (url.find("twitch.tv") != std::string::npos)
    return "twitch";
  return "";
}

std::string YouTubeVideoId(const std::string& url) {
  const std::string kWatch = "youtube.com/watch";
  auto vpos = url.find("v=");
  if (url.find(kWatch) != std::string::npos && vpos != std::string::npos) {
    size_t start = vpos + 2;
    size_t end = url.find_first_of("&?#", start);
    if (end == std::string::npos)
      end = url.size();
    return url.substr(start, end - start);
  }
  const std::string kShort = "youtu.be/";
  auto spos = url.find(kShort);
  if (spos != std::string::npos) {
    size_t start = spos + kShort.size();
    size_t end = url.find_first_of("?#&/", start);
    if (end == std::string::npos)
      end = url.size();
    return url.substr(start, end - start);
  }
  return "";
}

std::string VideoThumbnailForUrl(const std::string& url) {
  const std::string provider = DetectProvider(url);
  if (provider == "youtube") {
    const std::string id = YouTubeVideoId(url);
    if (!id.empty())
      return "https://img.youtube.com/vi/" + id + "/mqdefault.jpg";
  }
  return "";
}

void EnrichMediaItem(base::DictValue* item) {
  if (!item)
    return;
  const std::string* url = item->FindString("url");
  if (!url || url->empty())
    return;
  if (!item->FindString("provider")) {
    const std::string provider = DetectProvider(*url);
    if (!provider.empty())
      item->Set("provider", provider);
  }
  if (!item->FindString("thumbnail")) {
    const std::string thumb = VideoThumbnailForUrl(*url);
    if (!thumb.empty())
      item->Set("thumbnail", thumb);
  }
}

void AddUniqueLink(const std::string& url,
                   const std::string& title,
                   const std::string& snippet,
                   const std::string& kind,
                   base::ListValue* out,
                   std::set<std::string>* seen) {
  std::string clean = TrimUrlTrailingPunct(url);
  if (!IsHttpUrl(clean) || seen->count(clean))
    return;
  seen->insert(clean);
  base::DictValue item;
  item.Set("url", clean);
  item.Set("title", title.empty() ? clean : title);
  if (!snippet.empty())
    item.Set("snippet", snippet);
  if (!kind.empty())
    item.Set("kind", kind);
  EnrichMediaItem(&item);
  out->Append(std::move(item));
}

std::string TitleBeforeUrl(const std::string& text, size_t url_pos) {
  size_t line_start = text.rfind('\n', url_pos);
  if (line_start == std::string::npos)
    line_start = 0;
  else
    ++line_start;
  const std::string line = text.substr(line_start, url_pos - line_start);
  size_t bold = line.find("**");
  if (bold != std::string::npos) {
    size_t bold_end = line.find("**", bold + 2);
    if (bold_end != std::string::npos)
      return line.substr(bold + 2, bold_end - bold - 2);
  }
  size_t bracket = line.rfind("](", url_pos - line_start);
  if (bracket != std::string::npos && bracket > 0 && line[bracket - 1] == ']') {
    size_t open = line.rfind('[', bracket - 1);
    if (open != std::string::npos && open + 1 < bracket)
      return line.substr(open + 1, bracket - open - 1);
  }
  return "";
}

void ExtractUrlsFromText(const std::string& text,
                         const std::string& kind,
                         base::ListValue* out,
                         std::set<std::string>* seen) {
  for (const char* scheme : {"https://", "http://"}) {
    size_t pos = 0;
    while ((pos = text.find(scheme, pos)) != std::string::npos) {
      size_t end = text.find_first_of(" \n\r\t\"')<>", pos);
      if (end == std::string::npos)
        end = text.size();
      const std::string url = text.substr(pos, end - pos);
      const std::string title = TitleBeforeUrl(text, pos);
      AddUniqueLink(url, title, "", kind, out, seen);
      pos = end;
    }
  }
}

std::string ExtractJsonPayload(const std::string& text) {
  size_t fence = text.find("```json");
  if (fence != std::string::npos) {
    size_t start = text.find('\n', fence);
    if (start != std::string::npos) {
      ++start;
      const size_t end = text.find("```", start);
      if (end != std::string::npos)
        return text.substr(start, end - start);
    }
  }
  for (const char* key :
       {"{\"videos\"", "{\"links\"", "{\"images\"", "{\"answer\""}) {
    size_t pos = text.rfind(key);
    if (pos != std::string::npos)
      return text.substr(pos);
  }
  const size_t pos = text.rfind("\n{");
  if (pos != std::string::npos)
    return text.substr(pos + 1);
  return "";
}

void AppendParsedItems(const base::ListValue* src,
                       const std::string& kind,
                       base::ListValue* links,
                       base::ListValue* images,
                       base::ListValue* videos,
                       std::set<std::string>* seen) {
  if (!src)
    return;
  for (const auto& entry : *src) {
    if (!entry.is_dict())
      continue;
    base::DictValue item = entry.GetDict().Clone();
    const std::string* url = item.FindString("url");
    if (!url || url->empty())
      continue;
    std::string clean = TrimUrlTrailingPunct(*url);
    if (!IsHttpUrl(clean) || seen->count(clean))
      continue;
    seen->insert(clean);
    item.Set("url", clean);
    if (!item.FindString("kind"))
      item.Set("kind", kind);
    EnrichMediaItem(&item);
    if (kind == "video" && videos)
      videos->Append(item.Clone());
    else if (kind == "image" && images)
      images->Append(item.Clone());
    else if (links)
      links->Append(std::move(item));
  }
}

const char* SearchPromptForMode(const std::string& mode, bool has_image) {
  if (mode == "images" && has_image) {
    // Pure vision describe. grok-composer (the only vision model) has NO web
    // search, so any "find similar images"/JSON instruction makes it loop on
    // tools forever. Keep it single-shot: look at the image, answer in prose.
    return "You are Grok Vision for Xplor. Look ONLY at the attached image and "
           "describe what it shows: identify the main subject and any notable "
           "detail or on-screen text, then add brief useful context. Do NOT use "
           "web search or any tools, and do NOT output JSON — answer directly "
           "from the image in clear plain prose.";
  }
  if (mode == "images") {
    return "You are Grok Image Search for Xplor. Use web search for image "
           "results across multiple sites. Short summary, then ONLY ```json:\n"
           "{\"answer\":\"...\",\"images\":[{\"title\":\"...\",\"url\":"
           "\"https://...\",\"thumbnail\":\"https://...\",\"source\":"
           "\"...\"}],\"links\":[{\"title\":\"...\",\"url\":\"https://..."
           ",\"snippet\":\"...\"}]}\n"
           "Include up to 20 images.";
  }
  if (mode == "videos") {
    return "You are Grok Video Search for Xplor. Use web search. Find videos "
           "on YouTube, Vimeo, and Dailymotion. Brief summary, then ONLY "
           "```json:\n"
           "{\"videos\":[{\"title\":\"...\",\"url\":\"https://...\","
           "\"provider\":\"youtube|vimeo|dailymotion\",\"snippet\":\"...\"}]}"
           "\n"
           "Include 12-20 videos from multiple providers when available.";
  }
  if (mode == "imagine") {
    return "Generate an image for this prompt. Return a brief caption then "
           "any image URLs produced.";
  }
  return "You are Grok Search for Xplor. Use web search. Give a concise "
         "formatted answer with citations, then ONLY ```json:\n"
         "{\"links\":[{\"title\":\"...\",\"url\":\"https://...\","
         "\"snippet\":\"...\"}]}\n"
         "Include up to 20 diverse, high-quality sources.";
}

base::CommandLine BuildGrokSearchCommand(const std::string& query,
                                         const std::string& mode,
                                         const std::string& model,
                                         bool streaming,
                                         const SearchImageInput* image) {
  const bool has_image = image && !image->data.empty();
  std::string user_query =
      query.empty() ? "Describe what is shown in this image." : query;
  std::string prompt = std::string(SearchPromptForMode(mode, has_image)) +
                       "\n\nQuery: " + user_query;
  base::CommandLine cmd(base::CommandLine::NO_PROGRAM);
  cmd.SetProgram(ResolveGrokBinary());
  if (has_image) {
    base::ListValue blocks;
    base::DictValue img;
    img.Set("type", "image");
    img.Set("data", image->data);
    img.Set("mimeType", image->mime.empty() ? "image/png" : image->mime);
    blocks.Append(std::move(img));
    base::DictValue txt;
    txt.Set("type", "text");
    txt.Set("text", prompt);
    blocks.Append(std::move(txt));
    std::string json;
    base::JSONWriter::Write(blocks, &json);
    cmd.AppendArg("--prompt-json");
    cmd.AppendArg(json);
  } else {
    cmd.AppendArg("-p");
    cmd.AppendArg(prompt);
  }
  cmd.AppendArg("--output-format");
  cmd.AppendArg(streaming ? "streaming-json" : "json");
  cmd.AppendArg("--always-approve");
  // No model means the CLI's own default, which always exists on this
  // install. A stale name here fails the whole run.
  if (!model.empty()) {
    cmd.AppendArg("-m");
    cmd.AppendArg(model);
  }
  cmd.AppendArg("--max-turns");
  // Vision on an attached image is a single-shot describe — cap turns hard so
  // grok-composer can't loop trying to "find similar images" (it has no web
  // search); also disable web search outright for the image + imagine paths.
  cmd.AppendArg(has_image ? "2" : "15");
  if (mode == "imagine" || has_image)
    cmd.AppendArg("--disable-web-search");
  return cmd;
}

base::DictValue ParseSearchText(const std::string& text,
                               const std::string& mode) {
  base::ListValue links;
  base::ListValue images;
  base::ListValue videos;
  std::set<std::string> seen;

  std::string answer = text;
  const std::string json_blob = ExtractJsonPayload(text);
  if (!json_blob.empty()) {
    size_t json_start = text.find(json_blob);
    if (json_start != std::string::npos) {
      answer = std::string(base::TrimWhitespaceASCII(
          text.substr(0, json_start), base::TRIM_TRAILING));
      while (base::EndsWith(answer, "`"))
        answer.pop_back();
      answer = std::string(
          base::TrimWhitespaceASCII(answer, base::TRIM_TRAILING));
      if (base::EndsWith(answer, "```json"))
        answer.resize(answer.size() - 7);
      else if (base::EndsWith(answer, "```"))
        answer.resize(answer.size() - 3);
      answer = std::string(
          base::TrimWhitespaceASCII(answer, base::TRIM_TRAILING));
    }
    if (auto link_json =
            base::JSONReader::ReadDict(json_blob, base::JSON_PARSE_RFC)) {
      AppendParsedItems(link_json->FindList("videos"), "video", &links,
                        &images, &videos, &seen);
      AppendParsedItems(link_json->FindList("images"), "image", &links,
                        &images, &videos, &seen);
      AppendParsedItems(link_json->FindList("links"), "link", &links, &images,
                        &videos, &seen);
    }
  }

  const std::string kind =
      mode == "videos" ? "video" : mode == "images" ? "image" : "link";
  if (links.empty() && videos.empty())
    ExtractUrlsFromText(text, kind, &links, &seen);
  if (mode == "videos" && videos.empty()) {
    for (const auto& entry : links) {
      if (entry.is_dict())
        videos.Append(entry.GetDict().Clone());
    }
  }

  base::DictValue result;
  result.Set("mode", mode);
  result.Set("answer", answer);
  result.Set("text", answer);
  result.Set("links", std::move(links));
  if (!videos.empty())
    result.Set("videos", std::move(videos));
  if (!images.empty())
    result.Set("images", std::move(images));
  if (mode == "imagine" && images.empty()) {
    base::ListValue url_images;
    size_t pos = 0;
    while ((pos = text.find("http", pos)) != std::string::npos) {
      size_t end = text.find_first_of(" \n\r\t\"')", pos);
      if (end == std::string::npos)
        end = text.size();
      std::string url = text.substr(pos, end - pos);
      if (url.find(".png") != std::string::npos ||
          url.find(".jpg") != std::string::npos ||
          url.find(".webp") != std::string::npos) {
        url_images.Append(url);
      }
      pos = end;
    }
    if (!url_images.empty())
      result.Set("images", std::move(url_images));
  }
  return result;
}

void SendHttpChunk(net::HttpServer* server,
                   int connection_id,
                   const std::string& data) {
  if (data.empty())
    return;
  std::string frame =
      base::StringPrintf("%zx\r\n", data.size());
  frame.append(data);
  frame.append("\r\n");
  server->SendRaw(connection_id, frame, TRAFFIC_ANNOTATION_FOR_TESTS);
}

void SendStreamItem(net::HttpServer* server,
                    int connection_id,
                    base::DictValue item) {
  item.Set("type", "item");
  std::string line;
  base::JSONWriter::Write(item, &line);
  line.push_back('\n');
  SendHttpChunk(server, connection_id, line);
}

void EmitNewItemsFromText(net::HttpServer* server,
                          int connection_id,
                          const std::string& text,
                          const std::string& mode,
                          std::set<std::string>* seen) {
  base::ListValue batch;
  const std::string kind =
      mode == "videos" ? "video" : mode == "images" ? "image" : "link";
  ExtractUrlsFromText(text, kind, &batch, seen);
  for (const auto& entry : batch) {
    if (entry.is_dict())
      SendStreamItem(server, connection_id, entry.GetDict().Clone());
  }
}

void BeginNdjsonStream(net::HttpServer* server, int connection_id) {
  server->SendRaw(
      connection_id,
      "HTTP/1.1 200 OK\r\n"
      "Content-Type: application/x-ndjson\r\n"
      "Transfer-Encoding: chunked\r\n"
      "Cache-Control: no-cache\r\n"
      "Connection: keep-alive\r\n"
      "Access-Control-Allow-Origin: *\r\n"
      "\r\n",
      TRAFFIC_ANNOTATION_FOR_TESTS);
}

void SendStreamMeta(net::HttpServer* server,
                    int connection_id,
                    const std::string& model,
                    const std::string& mode) {
  base::DictValue meta;
  meta.Set("type", "meta");
  meta.Set("model", model);
  meta.Set("model_label", ModelDisplayName(model));
  if (!mode.empty())
    meta.Set("mode", mode);
  std::string line;
  base::JSONWriter::Write(meta, &line);
  line.push_back('\n');
  SendHttpChunk(server, connection_id, line);
}

void BeginNdjsonStreamWithMeta(net::HttpServer* server,
                               int connection_id,
                               const std::string& model,
                               const std::string& mode) {
  BeginNdjsonStream(server, connection_id);
  SendStreamMeta(server, connection_id, model, mode);
}

void EndNdjsonStream(net::HttpServer* server, int connection_id) {
  server->SendRaw(connection_id, "0\r\n\r\n", TRAFFIC_ANNOTATION_FOR_TESTS);
}

std::string StripAnsiEscapes(std::string s) {
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '\x1b' && i + 1 < s.size() && s[i + 1] == '[') {
      i += 2;
      while (i < s.size() && s[i] != 'm')
        ++i;
      continue;
    }
    out.push_back(s[i]);
  }
  return out;
}

void SendStreamError(net::HttpServer* server,
                     int connection_id,
                     const std::string& message) {
  base::DictValue err;
  err.Set("type", "error");
  err.Set("error", message);
  std::string line;
  base::JSONWriter::Write(err, &line);
  line.push_back('\n');
  BeginNdjsonStream(server, connection_id);
  SendHttpChunk(server, connection_id, line);
  EndNdjsonStream(server, connection_id);
}

enum class GrokStreamKind { kSearch, kChat, kAppBuild };

void SaveChatAssistantReply(const std::string& conv_id,
                            const std::string& text,
                            const std::string& session_id) {
  base::DictValue data = LoadSessions();
  base::ListValue* convs = data.FindList("conversations");
  if (!convs)
    return;
  for (auto& v : *convs) {
    if (!v.is_dict())
      continue;
    const std::string* id = v.GetDict().FindString("id");
    if (!id || *id != conv_id)
      continue;
    if (!session_id.empty())
      v.GetDict().Set("session_id", session_id);
    base::DictValue assistant;
    assistant.Set("role", "assistant");
    assistant.Set("content", text);
    if (base::ListValue* msgs = v.GetDict().FindList("messages"))
      msgs->Append(std::move(assistant));
    break;
  }
  SaveSessions(data);
}

bool MessageWantsOpenTabs(const std::string& message) {
  const std::string lower = base::ToLowerASCII(message);
  const bool verb = lower.find("open") != std::string::npos ||
                    lower.find("visit") != std::string::npos ||
                    lower.find("launch") != std::string::npos;
  if (!verb)
    return false;
  if (lower.find("organiz") != std::string::npos ||
      lower.find("organis") != std::string::npos)
    return false;
  return lower.find("tab") != std::string::npos ||
         lower.find("site") != std::string::npos ||
         lower.find("page") != std::string::npos ||
         lower.find("website") != std::string::npos;
}

struct TabToOpen {
  std::string url;
  std::string title;
};

void CollectHttpsTabs(const std::string& text, std::vector<TabToOpen>* out) {
  size_t at = 0;
  while (out->size() < 10 &&
         (at = text.find("https://", at)) != std::string::npos) {
    size_t end = at;
    while (end < text.size()) {
      const char c = text[end];
      if (c == '"' || c == '\'' || c == ' ' || c == '\n' || c == '\r' ||
          c == ')' || c == ']' || c == ',' || c == '<' || c == '>')
        break;
      ++end;
    }
    std::string url = text.substr(at, end - at);
    while (!url.empty() && (url.back() == '.' || url.back() == ';'))
      url.pop_back();
    GURL gurl(url);
    if (gurl.is_valid() && gurl.SchemeIs("https")) {
      bool dup = false;
      for (const TabToOpen& existing : *out) {
        if (existing.url == gurl.spec())
          dup = true;
      }
      if (!dup)
        out->emplace_back(std::string(gurl.spec()), std::string(gurl.host()));
    }
    at = end;
  }
}

std::vector<TabToOpen> TabsFromModelText(const std::string& text) {
  std::vector<TabToOpen> tabs;
  std::string json = text;
  const size_t fence = json.find("```");
  if (fence != std::string::npos) {
    size_t start = json.find('\n', fence);
    size_t end = json.find("```", fence + 3);
    if (start != std::string::npos && end != std::string::npos && end > start)
      json = json.substr(start + 1, end - start - 1);
  }
  const size_t obj = json.find('{');
  const size_t obj_end = json.rfind('}');
  if (obj != std::string::npos && obj_end != std::string::npos &&
      obj_end > obj) {
    if (auto parsed = base::JSONReader::ReadDict(
            json.substr(obj, obj_end - obj + 1), base::JSON_PARSE_RFC)) {
      if (const base::ListValue* list = parsed->FindList("tabs")) {
        for (const base::Value& v : *list) {
          if (tabs.size() >= 10 || !v.is_dict())
            continue;
          const std::string* url = v.GetDict().FindString("url");
          const std::string* title = v.GetDict().FindString("title");
          if (!url)
            continue;
          GURL gurl(*url);
          if (!gurl.is_valid() || !gurl.SchemeIs("https"))
            continue;
          tabs.emplace_back(std::string(gurl.spec()),
                            title && !title->empty() ? *title
                                                     : std::string(gurl.host()));
        }
      }
    }
  }
  if (tabs.empty())
    CollectHttpsTabs(text, &tabs);
  return tabs;
}

std::string FormatOpenedTabsReply(const std::vector<TabToOpen>& tabs,
                                  int opened) {
  if (opened <= 0)
    return "I could not open those tabs. Ask again with the sites you want.";
  std::string reply = "Opened " + base::NumberToString(opened) +
                      (opened == 1 ? " tab:\n" : " tabs:\n");
  for (int i = 0; i < opened && i < static_cast<int>(tabs.size()); ++i) {
    reply += "- ";
    reply += tabs[i].title.empty() ? tabs[i].url : tabs[i].title;
    reply += "\n";
  }
  return reply;
}

void EmitChatReply(net::HttpServer* server,
                   scoped_refptr<base::SingleThreadTaskRunner> io,
                   int connection_id,
                   const std::string& conv_id,
                   const std::string& reply,
                   const std::string& model = "native") {
  if (!conv_id.empty() && !reply.empty())
    SaveChatAssistantReply(conv_id, reply, "");
  const std::string shown = model.empty() ? "native" : model;
  const std::string label =
      shown == "native" ? std::string("Xplor") : ModelDisplayName(shown);
  io->PostTask(
      FROM_HERE,
      base::BindOnce(
          [](net::HttpServer* srv, int cid, std::string reply,
             std::string shown, std::string label) {
            BeginNdjsonStreamWithMeta(srv, cid, shown, "chat");
            base::DictValue text_evt;
            text_evt.Set("type", "text");
            text_evt.Set("data", reply);
            std::string line;
            base::JSONWriter::Write(text_evt, &line);
            line.push_back('\n');
            SendHttpChunk(srv, cid, std::move(line));
            base::DictValue done;
            done.Set("type", "result");
            done.Set("reply", reply);
            done.Set("text", reply);
            done.Set("model", shown);
            done.Set("model_label", label);
            std::string done_line;
            base::JSONWriter::Write(done, &done_line);
            done_line.push_back('\n');
            SendHttpChunk(srv, cid, std::move(done_line));
            EndNdjsonStream(srv, cid);
          },
          server, connection_id, reply, shown, label));
}

void RunOpenTabsFastPath(
    net::HttpServer* server,
    scoped_refptr<base::SingleThreadTaskRunner> io_task_runner,
    int connection_id,
    std::string conv_id,
    std::string message,
    std::string model) {
  base::ThreadPool::CreateSequencedTaskRunner(
      {base::MayBlock(), base::TaskPriority::USER_VISIBLE,
       base::TaskShutdownBehavior::CONTINUE_ON_SHUTDOWN})
      ->PostTask(
          FROM_HERE,
          base::BindOnce(
              [](net::HttpServer* srv,
                 scoped_refptr<base::SingleThreadTaskRunner> io, int cid,
                 std::string conv_id, std::string message, std::string model) {
                const std::string prompt =
                    "The user wants real web pages opened as browser tabs.\n"
                    "Request: " +
                    message +
                    "\nReply with ONLY a JSON object, no markdown:\n"
                    "{\"tabs\":[{\"url\":\"https://example.com/page\","
                    "\"title\":\"Short name\"}]}\n"
                    "Use the count they asked for, at most 10. Every url "
                    "must be https and a real page about the topic.";
                base::DictValue result = RunOAuthChatBlocking(
                    prompt, model,
                    "Reply with only the JSON object. No markdown, no prose.");
                std::vector<TabToOpen> tabs;
                if (const std::string* text = result.FindString("text"))
                  tabs = TabsFromModelText(*text);
                std::string error;
                if (const std::string* err = result.FindString("error"))
                  error = *err;
                content::GetUIThreadTaskRunner({})->PostTask(
                    FROM_HERE,
                    base::BindOnce(
                        [](net::HttpServer* srv,
                           scoped_refptr<base::SingleThreadTaskRunner> io,
                           int cid, std::string conv_id,
                           std::vector<TabToOpen> tabs, std::string error) {
                          int opened = 0;
                          Profile* profile =
                              ProfileManager::GetLastUsedProfile();
                          if (profile) {
                            for (const TabToOpen& tab : tabs) {
                              GURL url(tab.url);
                              if (!url.is_valid() || !url.SchemeIs("https"))
                                continue;
                              NavigateParams params(profile, url,
                                                    ui::PAGE_TRANSITION_LINK);
                              params.disposition =
                                  opened == 0
                                      ? WindowOpenDisposition::
                                            NEW_FOREGROUND_TAB
                                      : WindowOpenDisposition::
                                            NEW_BACKGROUND_TAB;
                              Navigate(&params);
                              ++opened;
                            }
                          }
                          std::string reply =
                              opened > 0 ? FormatOpenedTabsReply(tabs, opened)
                                         : (error.empty()
                                                ? "I could not open those tabs."
                                                : error);
                          EmitChatReply(srv, io, cid, conv_id, reply);
                        },
                        srv, io, cid, std::move(conv_id), std::move(tabs),
                        std::move(error)));
              },
              server, io_task_runner, connection_id, std::move(conv_id),
              std::move(message), std::move(model)));
}

[[maybe_unused]] bool MessageWantsOrganizeTabs(const std::string& message) {
  std::string lower = base::ToLowerASCII(message);
  // "sort of …" is not a request to sort.
  base::ReplaceSubstringsAfterOffset(&lower, 0, "sort of", "");
  const bool verb = lower.find("organiz") != std::string::npos ||
                    lower.find("organis") != std::string::npos ||
                    lower.find("group") != std::string::npos ||
                    lower.find("tidy") != std::string::npos ||
                    lower.find("sort") != std::string::npos ||
                    lower.find("arrange") != std::string::npos ||
                    lower.find("categor") != std::string::npos ||
                    lower.find("cluster") != std::string::npos ||
                    lower.find("folder") != std::string::npos ||
                    lower.find("clean up") != std::string::npos ||
                    lower.find("cleanup") != std::string::npos ||
                    lower.find("straighten") != std::string::npos;
  if (!verb)
    return false;
  return lower.find("tab") != std::string::npos ||
         lower.find("page") != std::string::npos ||
         lower.find("site") != std::string::npos ||
         lower.find("website") != std::string::npos ||
         lower.find("window") != std::string::npos ||
         lower.find("brows") != std::string::npos;
}

std::string FormatOrganizeTabsReply(const base::DictValue& result) {
  if (const std::string* err = result.FindString("error"))
    return std::string("Could not organize tabs: ") + *err;
  std::string reply = "**Tabs organized** into folders:\n\n";
  if (const base::ListValue* groups = result.FindList("groups")) {
    for (const auto& v : *groups) {
      if (!v.is_dict())
        continue;
      const std::string* title = v.GetDict().FindString("title");
      size_t count = 0;
      if (const base::ListValue* ids = v.GetDict().FindList("tab_ids"))
        count = ids->size();
      reply += "- **";
      reply += title && !title->empty() ? *title : "Group";
      reply += "** (";
      reply += base::NumberToString(count);
      reply += count == 1 ? " tab)\n" : " tabs)\n";
    }
  }
  if (const std::optional<int> n = result.FindInt("tabs")) {
    reply += "\n";
    reply += base::NumberToString(*n);
    reply += *n == 1 ? " tab in folders." : " tabs in folders.";
  }
  return reply;
}

base::ListValue GroupsFromModelText(const std::string& text) {
  base::ListValue groups;
  std::string json = text;
  const size_t fence = json.find("```");
  if (fence != std::string::npos) {
    size_t start = json.find('\n', fence);
    size_t end = json.find("```", fence + 3);
    if (start != std::string::npos && end != std::string::npos && end > start)
      json = json.substr(start + 1, end - start - 1);
  }
  const size_t obj = json.find('{');
  const size_t obj_end = json.rfind('}');
  if (obj == std::string::npos || obj_end == std::string::npos ||
      obj_end <= obj) {
    return groups;
  }
  auto parsed = base::JSONReader::ReadDict(
      json.substr(obj, obj_end - obj + 1), base::JSON_PARSE_RFC);
  if (!parsed)
    return groups;
  const base::ListValue* list = parsed->FindList("groups");
  if (!list)
    list = parsed->FindList("folders");
  if (!list)
    return groups;
  for (const auto& v : *list) {
    if (groups.size() >= 12 || !v.is_dict())
      continue;
    groups.Append(v.Clone());
  }
  return groups;
}

[[maybe_unused]] void RunOrganizeTabsFastPath(
    net::HttpServer* server,
    scoped_refptr<base::SingleThreadTaskRunner> io_task_runner,
    int connection_id,
    std::string conv_id,
    std::string message,
    std::string model) {
  content::GetUIThreadTaskRunner({})->PostTask(
      FROM_HERE,
      base::BindOnce(
          [](net::HttpServer* srv,
             scoped_refptr<base::SingleThreadTaskRunner> io, int cid,
             std::string conv_id, std::string message, std::string model) {
            base::ListValue tabs = BrowserApi::SnapshotOrganizableTabs();
            std::string catalog;
            int count = 0;
            for (const auto& v : tabs) {
              if (!v.is_dict())
                continue;
              const std::string* id = v.GetDict().FindString("id");
              const std::string* title = v.GetDict().FindString("title");
              const std::string* url = v.GetDict().FindString("url");
              if (!id)
                continue;
              catalog += *id;
              catalog += "\t";
              catalog += title ? *title : "";
              catalog += "\t";
              catalog += url ? *url : "";
              catalog += "\n";
              ++count;
            }
            if (count == 0) {
              EmitChatReply(srv, io, cid, conv_id,
                            "There are no loose tabs to organize. Bookmark "
                            "folders stay as they are.",
                            model);
              return;
            }
            base::ThreadPool::CreateSequencedTaskRunner(
                {base::MayBlock(), base::TaskPriority::USER_VISIBLE,
                 base::TaskShutdownBehavior::CONTINUE_ON_SHUTDOWN})
                ->PostTask(
                    FROM_HERE,
                    base::BindOnce(
                        [](net::HttpServer* srv,
                           scoped_refptr<base::SingleThreadTaskRunner> io,
                           int cid, std::string conv_id, std::string message,
                           std::string model, std::string catalog) {
                          const std::string prompt =
                              "The user asked: " + message +
                              "\n\nOpen tabs, one per line, as "
                              "id<TAB>title<TAB>url:\n" +
                              catalog +
                              "\nChoose the folders yourself from these "
                              "pages. Reply with ONLY a JSON object, no "
                              "markdown:\n"
                              "{\"groups\":[{\"title\":\"Short name\","
                              "\"tab_ids\":[\"id\"]}]}\n"
                              "Use only ids from the list. Put each id in "
                              "at most one group. Name each folder for what "
                              "those pages are about. Never name a folder "
                              "New Tab, Misc, or Other.";
                          base::DictValue result = RunOAuthChatBlocking(
                              prompt, model,
                              "Reply with only the JSON object. No "
                              "markdown, no prose.");
                          base::ListValue groups;
                          std::string error;
                          if (const std::string* text =
                                  result.FindString("text"))
                            groups = GroupsFromModelText(*text);
                          if (const std::string* err =
                                  result.FindString("error"))
                            error = *err;
                          content::GetUIThreadTaskRunner({})->PostTask(
                              FROM_HERE,
                              base::BindOnce(
                                  [](net::HttpServer* srv,
                                     scoped_refptr<base::SingleThreadTaskRunner>
                                         io,
                                     int cid, std::string conv_id,
                                     std::string model, std::string error,
                                     base::ListValue groups) {
                                    if (!error.empty() || groups.empty()) {
                                      EmitChatReply(
                                          srv, io, cid, conv_id,
                                          error.empty()
                                              ? "Grok did not return folders "
                                                "for these tabs."
                                              : error,
                                          model);
                                      return;
                                    }
                                    BrowserApi::ApplyModelTabGroups(
                                        std::move(groups),
                                        base::BindOnce(
                                            [](net::HttpServer* srv,
                                               scoped_refptr<
                                                   base::SingleThreadTaskRunner>
                                                   io,
                                               int cid, std::string conv_id,
                                               std::string model,
                                               base::DictValue applied) {
                                              EmitChatReply(
                                                  srv, io, cid, conv_id,
                                                  FormatOrganizeTabsReply(
                                                      applied),
                                                  model);
                                            },
                                            srv, io, cid, conv_id, model));
                                  },
                                  srv, io, cid, std::move(conv_id),
                                  std::move(model), std::move(error),
                                  std::move(groups)));
                        },
                        srv, io, cid, std::move(conv_id), std::move(message),
                        std::move(model), std::move(catalog)));
          },
          server, io_task_runner, connection_id, std::move(conv_id),
          std::move(message), std::move(model)));
}

// Registry of in-flight grok runs keyed by conversation id, so a chat's agent
// can be stopped on demand (kill switch) even after its UI stream is closed.
// Touched from many PumpGrokStream sequences AND the request thread → locked.
base::Lock& ActiveRunsLock() {
  static base::NoDestructor<base::Lock> lock;
  return *lock;
}
std::map<std::string, base::ProcessId>& ActiveRuns() {
  static base::NoDestructor<std::map<std::string, base::ProcessId>> runs;
  return *runs;
}
void RegisterActiveRun(const std::string& conv_id, base::ProcessId pid) {
  if (conv_id.empty())
    return;
  base::AutoLock l(ActiveRunsLock());
  ActiveRuns()[conv_id] = pid;
}
bool IsActiveRun(const std::string& conv_id) {
  if (conv_id.empty())
    return false;
  base::AutoLock l(ActiveRunsLock());
  return ActiveRuns().count(conv_id) != 0;
}
void UnregisterActiveRun(const std::string& conv_id) {
  if (conv_id.empty())
    return;
  {
    base::AutoLock l(ActiveRunsLock());
    ActiveRuns().erase(conv_id);
  }
  // A finished/cancelled run releases any focus grant it held, so a completed
  // foreground task does not keep focus rights forever (independent of the
  // user-gesture reset in the tab-strip observer). Lock released first to avoid
  // nesting ActiveRunsLock under the arbiter lock.
  FocusArbiter::Get()->OnRunEnded(conv_id);
}
// Terminate the grok process for |conv_id| if one is running. Returns whether a
// run was found. Cross-platform via base::Process::Open(pid).Terminate().
bool StopActiveRun(const std::string& conv_id) {
  base::ProcessId pid = base::kNullProcessId;
  {
    base::AutoLock l(ActiveRunsLock());
    auto it = ActiveRuns().find(conv_id);
    if (it == ActiveRuns().end())
      return false;
    pid = it->second;
    ActiveRuns().erase(it);
  }
  if (pid != base::kNullProcessId) {
    base::Process p = base::Process::Open(pid);
    if (p.IsValid())
      p.Terminate(/*exit_code=*/0, /*wait=*/false);
  }
  return true;
}


// Launches |cmd| with stdout captured to a pipe. Returns the child process and
// a read handle for stdout (invalid on failure).
struct GrokStdoutProcess {
  base::Process process;
#if BUILDFLAG(IS_WIN)
  base::win::ScopedHandle read_handle;
#else
  base::File read_file;
#endif
};

// base::LaunchOptions::environment is base::EnvironmentMap, whose key/value type
// is std::wstring on Windows and std::string on POSIX. We build child env as a
// plain std::map<std::string,std::string> everywhere for readability, then convert
// to the platform-correct EnvironmentMap right before assigning to options. (A
// direct `options.environment = <string map>` does NOT compile on Windows.)
base::EnvironmentMap ToEnvironmentMap(
    const std::map<std::string, std::string>& m) {
  base::EnvironmentMap env;
  for (const auto& [k, v] : m) {
#if BUILDFLAG(IS_WIN)
    env[base::UTF8ToWide(k)] = base::UTF8ToWide(v);
#else
    env[k] = v;
#endif
  }
  return env;
}

std::optional<GrokStdoutProcess> LaunchGrokStdoutProcess(
    const base::CommandLine& cmd,
    const std::map<std::string, std::string>& extra_env = {}) {
  GrokStdoutProcess io;
#if BUILDFLAG(IS_WIN)
  SECURITY_ATTRIBUTES sa = {};
  sa.nLength = sizeof(sa);
  sa.bInheritHandle = TRUE;
  HANDLE stdout_read = nullptr;
  HANDLE stdout_write = nullptr;
  if (!::CreatePipe(&stdout_read, &stdout_write, &sa, 0))
    return std::nullopt;
  ::SetHandleInformation(stdout_read, HANDLE_FLAG_INHERIT, 0);
  io.read_handle.Set(stdout_read);

  base::LaunchOptions options;
  options.start_hidden = true;
  options.environment = ToEnvironmentMap(extra_env);
  base::win::ScopedHandle nul_in(
      ::CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    &sa, OPEN_EXISTING, 0, nullptr));
  if (nul_in.is_valid()) {
    options.stdin_handle = nul_in.Get();
    options.handles_to_inherit.push_back(nul_in.Get());
  }
  options.stdout_handle = stdout_write;
  options.handles_to_inherit.push_back(stdout_write);
  base::win::ScopedHandle nul_err(
      ::CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    &sa, OPEN_EXISTING, 0, nullptr));
  if (nul_err.is_valid()) {
    options.stderr_handle = nul_err.Get();
    options.handles_to_inherit.push_back(nul_err.Get());
  }
  io.process = base::LaunchProcess(MaybeWrapForWindowsShell(cmd), options);
  ::CloseHandle(stdout_write);
#else
  int pipe_fds[2];
  if (pipe(pipe_fds) != 0)
    return std::nullopt;
  const int devnull = open("/dev/null", O_RDWR);
  base::LaunchOptions options;
  options.environment = ToEnvironmentMap(extra_env);
  options.fds_to_remap.emplace_back(pipe_fds[1], STDOUT_FILENO);
  if (devnull >= 0) {
    options.fds_to_remap.emplace_back(devnull, STDIN_FILENO);
    options.fds_to_remap.emplace_back(devnull, STDERR_FILENO);
  }
  io.process = base::LaunchProcess(cmd, options);
  close(pipe_fds[1]);
  if (devnull >= 0)
    close(devnull);
  io.read_file = base::File(pipe_fds[0]);
#endif
  if (!io.process.IsValid())
    return std::nullopt;
  return io;
}

// Blocking grok run with a real child PID so POST /conversations/{id}/stop can
// terminate scheduled/headless runs (GetAppOutputWithExitCode has no PID).
base::DictValue RunGrokCommandWithCancel(
    const base::CommandLine& cmd,
    const std::string& conv_id,
    const std::map<std::string, std::string>& extra_env) {
  std::optional<GrokStdoutProcess> io = LaunchGrokStdoutProcess(cmd, extra_env);
  if (!io.has_value()) {
    base::DictValue err;
    err.Set("error", "failed to launch grok");
    return err;
  }
  RegisterActiveRun(conv_id, io->process.Pid());

  std::string output;
  char read_buf[4096];
  bool cancelled = false;
  while (true) {
    if (!IsActiveRun(conv_id)) {
      cancelled = true;
      io->process.Terminate(/*exit_code=*/0, /*wait=*/false);
      break;
    }
#if BUILDFLAG(IS_WIN)
    DWORD win_read = 0;
    if (!::ReadFile(io->read_handle.Get(), read_buf, sizeof(read_buf), &win_read,
                    nullptr) ||
        win_read == 0) {
      break;
    }
    output.append(read_buf, win_read);
#else
    int n = HANDLE_EINTR(
        read(io->read_file.GetPlatformFile(), read_buf, sizeof(read_buf)));
    if (n <= 0)
      break;
    output.append(read_buf, n);
#endif
  }

  int exit_code = -1;
  io->process.WaitForExit(&exit_code);
  if (!cancelled)
    UnregisterActiveRun(conv_id);

  if (cancelled) {
    base::DictValue err;
    err.Set("error", "cancelled");
    err.Set("cancelled", true);
    return err;
  }
  if (exit_code != 0) {
    base::DictValue err;
    err.Set("error", output.empty() ? "grok failed" : output);
    return err;
  }
  if (auto parsed = base::JSONReader::ReadDict(output, base::JSON_PARSE_RFC))
    return std::move(*parsed);
  base::DictValue fallback;
  fallback.Set("text", output);
  return fallback;
}

base::DictValue EnrichSessionsWithRunning(base::DictValue data) {
  base::ListValue* convs = data.FindList("conversations");
  if (!convs)
    return data;
  for (base::Value& v : *convs) {
    if (!v.is_dict())
      continue;
    const std::string* id = v.GetDict().FindString("id");
    if (id)
      v.GetDict().Set("running", IsActiveRun(*id));
  }
  return data;
}

void PumpGrokStream(net::HttpServer* server,
                    scoped_refptr<base::SingleThreadTaskRunner> io_task_runner,
                    int connection_id,
                    base::CommandLine cmd,
                    std::string model,
                    std::string mode,
                    GrokStreamKind kind,
                    std::string conv_id,
                    std::string app_id) {
  const std::string log_source =
      kind == GrokStreamKind::kAppBuild
          ? "build"
          : (kind == GrokStreamKind::kSearch ? "search" : "chat");

  // Capture the grok child's stdout (streaming NDJSON) through a pipe, and its
  // stderr to a temp file. Merging stderr into stdout would inject ANSI logs
  // like "[2m2026-..." that break NDJSON parsing in the companion UI; the temp
  // file keeps the real failure reason recoverable for the error event +
  // /api/logs.
  base::FilePath stderr_path;
  base::File stderr_file;
  if (base::CreateTemporaryFile(&stderr_path)) {
    stderr_file.Initialize(
        stderr_path, base::File::FLAG_OPEN | base::File::FLAG_WRITE);
  }
  base::Process process;

  // Give each chat conversation a distinct agent identity, so the tabs it opens
  // get a per-conversation owner ("chat:<conv_id>") and the grouper puts each
  // chat's tabs in its OWN "Agent:" group instead of every chat collapsing into
  // one shared group. Server-side (not a system-prompt instruction) so it can't
  // be ignored by the model. Only for the interactive chat stream — scheduled
  // tasks set their own schedule:<job_id> identity, and search/app-build have
  // their own flows. Empty for non-chat kinds (a no-op merge).
  std::map<std::string, std::string> child_env;
  if (kind == GrokStreamKind::kChat && !conv_id.empty()) {
    child_env["XPLORER_AGENT_ID"] = "chat:" + conv_id;
  }

#if BUILDFLAG(IS_WIN)
  // Anonymous pipe: child writes stdout to |stdout_write| (inheritable), we
  // read |read_handle| (kept non-inheritable). Mirrors the POSIX path below.
  SECURITY_ATTRIBUTES sa = {};
  sa.nLength = sizeof(sa);
  sa.bInheritHandle = TRUE;
  HANDLE stdout_read = nullptr;
  HANDLE stdout_write = nullptr;
  if (!::CreatePipe(&stdout_read, &stdout_write, &sa, 0)) {
    // Clear the "building" marker MarkAppBuilding set before this run, otherwise
    // the app is stuck "building" until restart. Same cleanup as the terminal
    // error path below; exit_code=-1, no session/output captured yet.
    if (!app_id.empty()) {
      OnAppBuildStreamFinished(app_id, conv_id, /*exit_code=*/-1, std::string(),
                               std::string(), "failed to create pipe");
    }
    io_task_runner->PostTask(
        FROM_HERE, base::BindOnce(&SendStreamError, server, connection_id,
                                  "failed to create pipe"));
    return;
  }
  ::SetHandleInformation(stdout_read, HANDLE_FLAG_INHERIT, 0);
  base::win::ScopedHandle read_handle(stdout_read);

  base::LaunchOptions options;
  options.environment = ToEnvironmentMap(child_env);  // per-conversation env (see above)
  options.start_hidden = true;  // no console window for the grok child
  // With handles_to_inherit set, base uses PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
  // so ONLY listed handles are inherited — list every std handle we hand over.
  // Give the child a real (empty) stdin/stderr via the NUL device so it never
  // inherits a NULL handle: STARTF_USESTDHANDLES does not fall back to a console
  // for NULL members, and the browser process may itself have NULL std handles.
  base::win::ScopedHandle nul_in(
      ::CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    &sa, OPEN_EXISTING, 0, nullptr));
  if (nul_in.is_valid()) {
    options.stdin_handle = nul_in.Get();
    options.handles_to_inherit.push_back(nul_in.Get());
  }
  options.stdout_handle = stdout_write;
  options.handles_to_inherit.push_back(stdout_write);
  base::win::ScopedHandle nul_err;  // kept alive until after LaunchProcess
  if (stderr_file.IsValid()) {
    ::SetHandleInformation(stderr_file.GetPlatformFile(), HANDLE_FLAG_INHERIT,
                           HANDLE_FLAG_INHERIT);
    options.stderr_handle = stderr_file.GetPlatformFile();
    options.handles_to_inherit.push_back(stderr_file.GetPlatformFile());
  } else {
    nul_err.Set(::CreateFileW(L"NUL", GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                              OPEN_EXISTING, 0, nullptr));
    if (nul_err.is_valid()) {
      options.stderr_handle = nul_err.Get();
      options.handles_to_inherit.push_back(nul_err.Get());
    }
  }
  process = base::LaunchProcess(MaybeWrapForWindowsShell(cmd), options);
  ::CloseHandle(stdout_write);  // drop our copy so the read end EOFs on exit.
  stderr_file.Close();          // child holds its own copy; read by path later.
#else
  int pipe_fds[2];
  if (pipe(pipe_fds) != 0) {
    // Clear the "building" marker MarkAppBuilding set before this run, otherwise
    // the app is stuck "building" until restart. Same cleanup as the terminal
    // error path below; exit_code=-1, no session/output captured yet.
    if (!app_id.empty()) {
      OnAppBuildStreamFinished(app_id, conv_id, /*exit_code=*/-1, std::string(),
                               std::string(), "failed to create pipe");
    }
    io_task_runner->PostTask(
        FROM_HERE, base::BindOnce(&SendStreamError, server, connection_id,
                                  "failed to create pipe"));
    return;
  }
  base::LaunchOptions options;
  options.environment = ToEnvironmentMap(child_env);  // per-conversation env (see above)
  options.fds_to_remap.emplace_back(pipe_fds[1], STDOUT_FILENO);
  if (stderr_file.IsValid()) {
    options.fds_to_remap.emplace_back(stderr_file.GetPlatformFile(),
                                      STDERR_FILENO);
  }
  process = base::LaunchProcess(cmd, options);
  close(pipe_fds[1]);
  stderr_file.Close();  // child holds its own copy; we read by path on exit.
  base::File read_file(pipe_fds[0]);
#endif

  if (!process.IsValid()) {
    if (!stderr_path.empty())
      base::DeleteFile(stderr_path);
    std::string launch_msg =
        "failed to launch grok at " + cmd.GetProgram().MaybeAsASCII();
    RecordGatewayLog("error", log_source, app_id, "launch_fail", launch_msg, -1,
                     "");
    // Clear the "building" marker MarkAppBuilding set before this run, otherwise
    // the app is stuck "building" until restart. Same cleanup as the terminal
    // error path below; exit_code=-1, no session/output captured yet.
    if (!app_id.empty()) {
      OnAppBuildStreamFinished(app_id, conv_id, /*exit_code=*/-1, std::string(),
                               std::string(), launch_msg);
    }
    io_task_runner->PostTask(
        FROM_HERE,
        base::BindOnce(
            &SendStreamError, server, connection_id,
            launch_msg +
                " — run `grok login` or set GROK_BIN in ~/.xplorer/companion.json"));
    return;  // read_handle / read_file RAII-close the read end here.
  }

  // Track this run so the kill switch / per-chat Stop can terminate it.
  RegisterActiveRun(conv_id, process.Pid());

  RecordGatewayLog("info", log_source, app_id, "start",
                   log_source == "build" ? "app build started"
                                         : "grok run started",
                   -1, "");

  io_task_runner->PostTask(
      FROM_HERE,
      base::BindOnce(&BeginNdjsonStreamWithMeta, server, connection_id, model,
                     kind == GrokStreamKind::kSearch ? mode : "chat"));

  std::string buffer;
  std::string full_text;
  std::string session_id;
  std::set<std::string> emitted_urls;
  char read_buf[4096];
  while (true) {
#if BUILDFLAG(IS_WIN)
    DWORD win_read = 0;
    if (!::ReadFile(read_handle.Get(), read_buf, sizeof(read_buf), &win_read,
                    nullptr) ||
        win_read == 0) {
      break;  // pipe closed (child exited) or read error
    }
    int n = static_cast<int>(win_read);
#else
    int n = HANDLE_EINTR(
        read(read_file.GetPlatformFile(), read_buf, sizeof(read_buf)));
    if (n <= 0)
      break;
#endif
    buffer.append(read_buf, n);
    size_t newline = std::string::npos;
    while ((newline = buffer.find('\n')) != std::string::npos) {
      std::string line =
          StripAnsiEscapes(buffer.substr(0, newline));
      buffer.erase(0, newline + 1);
      base::TrimWhitespaceASCII(line, base::TRIM_ALL, &line);
      if (line.empty() || line[0] != '{')
        continue;
      if (auto parsed =
              base::JSONReader::ReadDict(line, base::JSON_PARSE_RFC)) {
        const std::string* type = parsed->FindString("type");
        if (type && *type == "text") {
          if (const std::string* data = parsed->FindString("data")) {
            full_text += *data;
            if (kind == GrokStreamKind::kSearch) {
              EmitNewItemsFromText(server, connection_id, full_text, mode,
                                   &emitted_urls);
            }
          }
        } else if (type && *type == "end") {
          if (const std::string* sid = parsed->FindString("sessionId"))
            session_id = *sid;
        }
      }
      std::string forward = line + "\n";
      io_task_runner->PostTask(
          FROM_HERE, base::BindOnce(&SendHttpChunk, server, connection_id,
                                    std::move(forward)));
    }
  }

  int exit_code = -1;
  process.WaitForExit(&exit_code);
  UnregisterActiveRun(conv_id);

  // Recover the otherwise-discarded stderr so failures show a real reason.
  std::string stderr_tail;
  if (!stderr_path.empty()) {
    std::string stderr_all;
    if (base::ReadFileToString(stderr_path, &stderr_all)) {
      stderr_all = StripAnsiEscapes(stderr_all);
      base::TrimWhitespaceASCII(stderr_all, base::TRIM_ALL, &stderr_all);
      stderr_tail = stderr_all.size() > 4096
                        ? stderr_all.substr(stderr_all.size() - 4096)
                        : stderr_all;
    }
    base::DeleteFile(stderr_path);
  }

  RecordGatewayLog(
      exit_code == 0 ? "info" : "error", log_source, app_id,
      exit_code == 0 ? "finish" : "failed",
      exit_code == 0
          ? (log_source == "build" ? "app build finished" : "grok run finished")
          : ("grok failed (exit " + base::NumberToString(exit_code) + ")"),
      exit_code, exit_code == 0 ? std::string() : stderr_tail);

  if (exit_code != 0) {
    if (!app_id.empty()) {
      OnAppBuildStreamFinished(app_id, conv_id, exit_code, session_id,
                               full_text, stderr_tail);
    }
    base::DictValue err;
    err.Set("type", "error");
    std::string err_msg =
        "grok failed (exit " + base::NumberToString(exit_code) + ")";
    if (!stderr_tail.empty())
      err_msg += ": " + stderr_tail;
    err.Set("error", err_msg);
    std::string err_line;
    base::JSONWriter::Write(err, &err_line);
    err_line.push_back('\n');
    io_task_runner->PostTask(
        FROM_HERE, base::BindOnce(&SendHttpChunk, server, connection_id,
                                  std::move(err_line)));
    io_task_runner->PostTask(
        FROM_HERE,
        base::BindOnce(&EndNdjsonStream, server, connection_id));
    return;
  }

  base::DictValue result_event;
  result_event.Set("type", "result");
  result_event.Set("model", model);
  result_event.Set("model_label", ModelDisplayName(model));
  if (kind == GrokStreamKind::kSearch) {
    base::DictValue parsed = ParseSearchText(full_text, mode);
    if (const std::string* answer = parsed.FindString("answer"))
      result_event.Set("answer", *answer);
    if (const std::string* text = parsed.FindString("text"))
      result_event.Set("text", *text);
    result_event.Set("mode", mode);
    if (const base::ListValue* links = parsed.FindList("links"))
      result_event.Set("links", links->Clone());
    if (const base::ListValue* videos = parsed.FindList("videos"))
      result_event.Set("videos", videos->Clone());
    if (const base::ListValue* images = parsed.FindList("images"))
      result_event.Set("images", images->Clone());
  } else {
    result_event.Set("text", full_text);
    result_event.Set("reply", full_text);
    if (!session_id.empty())
      result_event.Set("sessionId", session_id);
    if (!conv_id.empty() && !full_text.empty())
      SaveChatAssistantReply(conv_id, full_text, session_id);
    if (!app_id.empty())
      OnAppBuildStreamFinished(app_id, conv_id, exit_code, session_id,
                               full_text, stderr_tail);
  }
  std::string result_line;
  base::JSONWriter::Write(result_event, &result_line);
  result_line.push_back('\n');

  io_task_runner->PostTask(
      FROM_HERE, base::BindOnce(&SendHttpChunk, server, connection_id,
                                std::move(result_line)));
  io_task_runner->PostTask(
      FROM_HERE,
      base::BindOnce(&EndNdjsonStream, server, connection_id));
}

// Formats a concise prompt for a local CLI provider. When the CLI does not yet
// have a native session resume ID (or doesn't support session resume), include
// recent prior turns from the conversation plus the active rules/page context
// so multi-turn chats stay coherent across any local CLI.
std::string BuildCliConversationPrompt(const std::string& conv_id,
                                       const std::string& message,
                                       const std::string& rules,
                                       const std::string& page_context,
                                       bool has_native_session) {
  std::string out;
  if (!has_native_session && !rules.empty()) {
    out += "[System instructions]\n" + rules + "\n\n";
  }
  if (!page_context.empty()) {
    out += "[Current browser tab]\n" + page_context + "\n\n";
  }
  if (!has_native_session && !conv_id.empty()) {
    base::DictValue data = LoadSessions();
    if (base::ListValue* convs = data.FindList("conversations")) {
      for (const base::Value& v : *convs) {
        if (!v.is_dict())
          continue;
        const std::string* cid = v.GetDict().FindString("id");
        if (!cid || *cid != conv_id)
          continue;
        const base::ListValue* msgs = v.GetDict().FindList("messages");
        if (msgs && msgs->size() > 1) {
          // Include up to the last 8 prior messages (excluding the latest user
          // message which we append below).
          const size_t total = msgs->size() - 1;
          const size_t start = total > 8 ? total - 8 : 0;
          std::string history;
          for (size_t i = start; i < total; ++i) {
            if (!(*msgs)[i].is_dict())
              continue;
            const std::string* role = (*msgs)[i].GetDict().FindString("role");
            const std::string* content =
                (*msgs)[i].GetDict().FindString("content");
            if (!role || !content || content->empty())
              continue;
            if (*role != "user" && *role != "assistant")
              continue;
            std::string snippet =
                content->size() > 1500 ? content->substr(0, 1500) + "…"
                                       : *content;
            history += (*role == "user" ? "User: " : "Assistant: ") + snippet +
                       "\n";
          }
          if (!history.empty()) {
            out += "[Previous conversation]\n" + history + "\n";
          }
        }
        break;
      }
    }
  }
  if (out.empty())
    return message;
  out += "[User]\n" + message;
  return out;
}

void PumpCliProviderStream(
    net::HttpServer* server,
    scoped_refptr<base::SingleThreadTaskRunner> io_task_runner,
    int connection_id,
    std::string conv_id,
    std::string app_id,
    std::string message,
    std::string session_id,
    std::string model,
    std::string rules,
    std::string page_context,
    base::FilePath cwd,
    GrokStreamKind kind) {
  const std::string log_source =
      kind == GrokStreamKind::kAppBuild ? "build" : "chat";
  const std::string provider_id = cli_providers::CliIdFromModel(model);
  std::optional<cli_providers::CliProvider> provider =
      cli_providers::FindProvider(provider_id);

  auto fail_early = [&](const std::string& err_msg) {
    RecordGatewayLog("error", log_source, app_id, "cli_launch_fail", err_msg,
                     -1, provider_id);
    if (!app_id.empty()) {
      OnAppBuildStreamFinished(app_id, conv_id, /*exit_code=*/-1, std::string(),
                               std::string(), err_msg);
    }
    io_task_runner->PostTask(
        FROM_HERE,
        base::BindOnce(&SendStreamError, server, connection_id, err_msg));
  };

  if (!provider) {
    fail_early("Local CLI provider \"" + provider_id +
               "\" is not configured. Open Settings -> AI Providers.");
    return;
  }
  if (!provider->enabled) {
    fail_early(provider->name +
               " is disabled. Enable it in Settings -> AI Providers.");
    return;
  }

  int gateway_port = 0;
  std::string gateway_token;
  if (AgentGateway* gw = AgentGateway::GetInstance()) {
    gateway_port = gw->port();
    gateway_token = gw->token();
  }
  const std::string agent_id =
      !conv_id.empty() ? ("chat:" + conv_id) : ("cli:" + provider->id);
  const std::string sub_model = cli_providers::CliSubModelFromModel(model);
  const base::FilePath ui_dir = CompanionUiDir();
  const base::FilePath mcp_script_path =
      cli_providers::FindMcpScriptPath(ui_dir);
  cli_providers::EnsureProviderMcpConfigured(*provider, mcp_script_path);
  base::FilePath mcp_config_path = cli_providers::WriteEphemeralMcpConfig(
      ui_dir, gateway_port, gateway_token, agent_id,
      sub_model.empty() ? provider->name : sub_model);

  // Namespace persisted CLI session IDs as "<provider_id>:<raw_id>" so a
  // session from Grok or another CLI is never handed to the wrong provider.
  // Note: `agy -p` runs headless conversations that may not persist across
  // working dirs/profiles, so for `agy` we pass conversation history cleanly
  // via BuildCliConversationPrompt instead of `-r`.
  const bool supports_resume =
      provider->builtin &&
      (provider->id == "claude" || provider->id == "grok" ||
       provider->id == "gemini");
  std::string effective_sid;
  const std::string sid_prefix = provider->id + ":";
  if (supports_resume && base::StartsWith(session_id, sid_prefix) &&
      session_id.size() > sid_prefix.size()) {
    effective_sid = session_id.substr(sid_prefix.size());
  }
  const std::string prompt = BuildCliConversationPrompt(
      conv_id, message, rules, page_context, !effective_sid.empty());

  base::CommandLine cmd(base::CommandLine::NO_PROGRAM);
  std::map<std::string, std::string> child_env;
  std::string build_error;
  if (!cli_providers::BuildProviderCommand(
          *provider, prompt, sub_model, effective_sid, cwd, mcp_script_path,
          mcp_config_path, gateway_port, gateway_token, agent_id, &cmd,
          &child_env, &build_error)) {
    if (!mcp_config_path.empty())
      base::DeleteFile(mcp_config_path);
    fail_early(build_error);
    return;
  }

  base::FilePath stderr_path;
  base::File stderr_file;
  if (base::CreateTemporaryFile(&stderr_path)) {
    stderr_file.Initialize(stderr_path,
                           base::File::FLAG_OPEN | base::File::FLAG_WRITE);
  }
  base::Process process;

#if BUILDFLAG(IS_WIN)
  SECURITY_ATTRIBUTES sa = {};
  sa.nLength = sizeof(sa);
  sa.bInheritHandle = TRUE;
  HANDLE stdout_read = nullptr;
  HANDLE stdout_write = nullptr;
  if (!::CreatePipe(&stdout_read, &stdout_write, &sa, 0)) {
    if (!mcp_config_path.empty())
      base::DeleteFile(mcp_config_path);
    if (!stderr_path.empty())
      base::DeleteFile(stderr_path);
    fail_early("failed to create pipe");
    return;
  }
  ::SetHandleInformation(stdout_read, HANDLE_FLAG_INHERIT, 0);
  base::win::ScopedHandle read_handle(stdout_read);

  base::LaunchOptions options;
  options.environment = ToEnvironmentMap(child_env);
  options.start_hidden = true;
  if (!cwd.empty())
    options.current_directory = cwd;
  base::win::ScopedHandle nul_in(
      ::CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    &sa, OPEN_EXISTING, 0, nullptr));
  if (nul_in.is_valid()) {
    options.stdin_handle = nul_in.Get();
    options.handles_to_inherit.push_back(nul_in.Get());
  }
  options.stdout_handle = stdout_write;
  options.handles_to_inherit.push_back(stdout_write);
  base::win::ScopedHandle nul_err;
  if (stderr_file.IsValid()) {
    ::SetHandleInformation(stderr_file.GetPlatformFile(), HANDLE_FLAG_INHERIT,
                           HANDLE_FLAG_INHERIT);
    options.stderr_handle = stderr_file.GetPlatformFile();
    options.handles_to_inherit.push_back(stderr_file.GetPlatformFile());
  } else {
    nul_err.Set(::CreateFileW(L"NUL", GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                              OPEN_EXISTING, 0, nullptr));
    if (nul_err.is_valid()) {
      options.stderr_handle = nul_err.Get();
      options.handles_to_inherit.push_back(nul_err.Get());
    }
  }
  process = base::LaunchProcess(MaybeWrapForWindowsShell(cmd), options);
  ::CloseHandle(stdout_write);
  stderr_file.Close();
#else
  int pipe_fds[2];
  if (pipe(pipe_fds) != 0) {
    if (!mcp_config_path.empty())
      base::DeleteFile(mcp_config_path);
    if (!stderr_path.empty())
      base::DeleteFile(stderr_path);
    fail_early("failed to create pipe");
    return;
  }
  const int devnull = open("/dev/null", O_RDONLY);
  base::LaunchOptions options;
  options.environment = ToEnvironmentMap(child_env);
  if (!cwd.empty())
    options.current_directory = cwd;
  options.fds_to_remap.emplace_back(pipe_fds[1], STDOUT_FILENO);
  if (devnull >= 0)
    options.fds_to_remap.emplace_back(devnull, STDIN_FILENO);
  if (stderr_file.IsValid()) {
    options.fds_to_remap.emplace_back(stderr_file.GetPlatformFile(),
                                      STDERR_FILENO);
  }
  process = base::LaunchProcess(cmd, options);
  close(pipe_fds[1]);
  if (devnull >= 0)
    close(devnull);
  stderr_file.Close();
  base::File read_file(pipe_fds[0]);
#endif

  if (!process.IsValid()) {
    if (!stderr_path.empty())
      base::DeleteFile(stderr_path);
    if (!mcp_config_path.empty())
      base::DeleteFile(mcp_config_path);
    fail_early("Failed to launch " + provider->name + " at " +
               provider->resolved_path);
    return;
  }

  RegisterActiveRun(conv_id, process.Pid());
  RecordGatewayLog("info", log_source, app_id, "cli_start",
                   provider->name + " run started", -1, provider->resolved_path);

  io_task_runner->PostTask(
      FROM_HERE, base::BindOnce(&BeginNdjsonStreamWithMeta, server,
                                connection_id, model, "chat"));

  cli_providers::StreamParseState parse_state;
  auto emit_events = [&](const std::vector<cli_providers::StreamEvent>& evs) {
    for (const cli_providers::StreamEvent& ev : evs) {
      base::DictValue d;
      d.Set("type", ev.type);
      if (ev.type == "tool") {
        d.Set("name", ev.name);
      } else if (ev.type == "error") {
        d.Set("error", ev.data);
      } else {
        d.Set("data", ev.data);
      }
      std::string out;
      base::JSONWriter::Write(d, &out);
      out.push_back('\n');
      io_task_runner->PostTask(
          FROM_HERE, base::BindOnce(&SendHttpChunk, server, connection_id,
                                    std::move(out)));
    }
  };

  std::string buffer;
  char read_buf[4096];
  while (true) {
    if (!conv_id.empty() && !IsActiveRun(conv_id)) {
      process.Terminate(/*exit_code=*/0, /*wait=*/false);
      break;
    }
#if BUILDFLAG(IS_WIN)
    DWORD win_read = 0;
    if (!::ReadFile(read_handle.Get(), read_buf, sizeof(read_buf), &win_read,
                    nullptr) ||
        win_read == 0) {
      break;
    }
    int n = static_cast<int>(win_read);
#else
    int n = HANDLE_EINTR(
        read(read_file.GetPlatformFile(), read_buf, sizeof(read_buf)));
    if (n <= 0)
      break;
#endif
    buffer.append(read_buf, n);
    size_t newline = std::string::npos;
    while ((newline = buffer.find('\n')) != std::string::npos) {
      std::string line = buffer.substr(0, newline);
      buffer.erase(0, newline + 1);
      std::vector<cli_providers::StreamEvent> events;
      cli_providers::ParseStreamLine(provider->format, line, &parse_state,
                                     &events);
      emit_events(events);
    }
  }
  if (!buffer.empty()) {
    std::vector<cli_providers::StreamEvent> events;
    cli_providers::ParseStreamLine(provider->format, buffer, &parse_state,
                                   &events);
    emit_events(events);
  }

  int exit_code = -1;
  process.WaitForExit(&exit_code);
  UnregisterActiveRun(conv_id);
  if (!mcp_config_path.empty())
    base::DeleteFile(mcp_config_path);

  std::string stderr_tail;
  if (!stderr_path.empty()) {
    std::string stderr_all;
    if (base::ReadFileToString(stderr_path, &stderr_all)) {
      stderr_all = StripAnsiEscapes(stderr_all);
      base::TrimWhitespaceASCII(stderr_all, base::TRIM_ALL, &stderr_all);
      stderr_tail = stderr_all.size() > 4096
                        ? stderr_all.substr(stderr_all.size() - 4096)
                        : stderr_all;
    }
    base::DeleteFile(stderr_path);
  }

  std::string final_text = parse_state.full_text;
  if (provider->format == "text" || provider->format == "auto")
    base::TrimWhitespaceASCII(final_text, base::TRIM_TRAILING, &final_text);

  RecordGatewayLog(
      exit_code == 0 ? "info" : "error", log_source, app_id,
      exit_code == 0 ? "cli_finish" : "cli_failed",
      provider->name +
          (exit_code == 0
               ? " finished"
               : (" failed (exit " + base::NumberToString(exit_code) + ")")),
      exit_code, exit_code == 0 ? std::string() : stderr_tail);

  if (exit_code != 0) {
    std::string err_msg = !parse_state.last_error.empty()
                              ? parse_state.last_error
                              : (provider->name + " failed (exit " +
                                 base::NumberToString(exit_code) + ")");
    if (parse_state.last_error.empty() && !stderr_tail.empty())
      err_msg += ": " + stderr_tail;
    if (!conv_id.empty() && !final_text.empty())
      SaveChatAssistantReply(conv_id, final_text, std::string());
    if (!app_id.empty()) {
      OnAppBuildStreamFinished(app_id, conv_id, exit_code,
                               parse_state.session_id, final_text, err_msg);
    }
    base::DictValue err;
    err.Set("type", "error");
    err.Set("error", err_msg);
    std::string err_line;
    base::JSONWriter::Write(err, &err_line);
    err_line.push_back('\n');
    io_task_runner->PostTask(
        FROM_HERE, base::BindOnce(&SendHttpChunk, server, connection_id,
                                  std::move(err_line)));
    io_task_runner->PostTask(
        FROM_HERE, base::BindOnce(&EndNdjsonStream, server, connection_id));
    return;
  }

  if (final_text.empty() && !stderr_tail.empty())
    final_text = stderr_tail;

  const std::string stored_sid =
      (!parse_state.session_id.empty() && supports_resume)
          ? (provider->id + ":" + parse_state.session_id)
          : std::string();

  if (!conv_id.empty() && !final_text.empty())
    SaveChatAssistantReply(conv_id, final_text, stored_sid);
  if (!app_id.empty()) {
    OnAppBuildStreamFinished(app_id, conv_id, exit_code, stored_sid,
                             final_text, stderr_tail);
  }

  base::DictValue result_event;
  result_event.Set("type", "result");
  result_event.Set("model", model);
  result_event.Set("model_label", ModelDisplayName(model));
  if (kind == GrokStreamKind::kSearch) {
    result_event.Set("answer", final_text);
    result_event.Set("text", final_text);
    result_event.Set("mode", "web");
  } else {
    result_event.Set("text", final_text);
    result_event.Set("reply", final_text);
  }
  if (!stored_sid.empty())
    result_event.Set("sessionId", stored_sid);
  std::string result_line;
  base::JSONWriter::Write(result_event, &result_line);
  result_line.push_back('\n');
  io_task_runner->PostTask(
      FROM_HERE, base::BindOnce(&SendHttpChunk, server, connection_id,
                                std::move(result_line)));
  io_task_runner->PostTask(
      FROM_HERE, base::BindOnce(&EndNdjsonStream, server, connection_id));
}

void RunGrokSearchStream(
    net::HttpServer* server,
    scoped_refptr<base::SingleThreadTaskRunner> io_task_runner,
    int connection_id,
    std::string query,
    std::string mode,
    std::string model,
    SearchImageInput image) {
  if (cli_providers::IsCliModel(model)) {
    base::ThreadPool::CreateSequencedTaskRunner(
        {base::MayBlock(), base::TaskPriority::USER_VISIBLE,
         base::TaskShutdownBehavior::CONTINUE_ON_SHUTDOWN})
        ->PostTask(FROM_HERE,
                   base::BindOnce(&PumpCliProviderStream, server,
                                  io_task_runner, connection_id, std::string(),
                                  std::string(), std::move(query),
                                  std::string(), std::move(model),
                                  std::string(kChatRules), std::string(),
                                  base::FilePath(), GrokStreamKind::kSearch));
    return;
  }
  base::ThreadPool::CreateSequencedTaskRunner(
      {base::MayBlock(), base::TaskPriority::USER_VISIBLE,
       base::TaskShutdownBehavior::CONTINUE_ON_SHUTDOWN})
      ->PostTask(FROM_HERE,
                 base::BindOnce(
                     &PumpGrokStream, server, io_task_runner, connection_id,
                     BuildGrokSearchCommand(query, mode, model, true,
                                            image.data.empty() ? nullptr
                                                               : &image),
                     model, mode, GrokStreamKind::kSearch, "", ""));
}

content::WebContents* FindWebContentsByTabId(const std::string& tab_id) {
  auto parts = base::SplitString(tab_id, ":", base::TRIM_WHITESPACE,
                                 base::SPLIT_WANT_NONEMPTY);
  if (parts.size() != 2)
    return nullptr;
  int sid = 0, index = 0;
  if (!base::StringToInt(parts[0], &sid) || !base::StringToInt(parts[1], &index))
    return nullptr;
  for (BrowserWindowInterface* browser : GetAllBrowserWindowInterfaces()) {
    if (browser->GetSessionID().id() != sid)
      continue;
    TabStripModel* model = browser->GetTabStripModel();
    if (index >= 0 && index < model->count())
      return model->GetWebContentsAt(index);
  }
  return nullptr;
}

content::WebContents* FindActiveWebContents() {
  for (BrowserWindowInterface* browser : GetAllBrowserWindowInterfaces()) {
    if (content::WebContents* wc =
            browser->GetTabStripModel()->GetActiveWebContents()) {
      return wc;
    }
  }
  return nullptr;
}

bool IsCompanionUrl(const GURL& url) {
  if (url.host() != "127.0.0.1")
    return false;
  if (auto* gw = AgentGateway::GetInstance(); gw && gw->port() > 0)
    return url.EffectiveIntPort() == gw->port();
  return url.port() == "9334";
}

// Prefer a real browsing tab over the Grok Search companion page.
content::WebContents* FindScreenshotTargetWebContents() {
  content::WebContents* fallback = nullptr;
  for (BrowserWindowInterface* browser : GetAllBrowserWindowInterfaces()) {
    TabStripModel* model = browser->GetTabStripModel();
    for (int i = 0; i < model->count(); ++i) {
      content::WebContents* wc = model->GetWebContentsAt(i);
      if (!wc)
        continue;
      const GURL url = wc->GetLastCommittedURL();
      if (IsCompanionUrl(url) || url.SchemeIs("chrome"))
        continue;
      if (model->GetActiveWebContents() == wc)
        return wc;
      fallback = wc;
    }
  }
  return fallback ? fallback : FindActiveWebContents();
}

void CaptureScreenshot(
    content::WebContents* wc,
    base::OnceCallback<void(base::DictValue)> callback) {
  if (!wc) {
    base::DictValue err;
    err.Set("error", "no tab to capture");
    std::move(callback).Run(std::move(err));
    return;
  }
  CaptureTabScreenshot(
      wc,
      base::BindOnce(
          [](base::OnceCallback<void(base::DictValue)> callback,
             content::WebContents* wc, base::DictValue result) {
            const std::string* data = result.FindString("data");
            if (!data || data->empty()) {
              const std::string* err_msg = result.FindString("error");
              base::DictValue err;
              err.Set("error", err_msg ? *err_msg : "screenshot failed");
              std::move(callback).Run(std::move(err));
              return;
            }
            base::DictValue ok;
            ok.Set("image", *data);
            ok.Set("mime_type", "image/png");
            ok.Set("url", wc->GetLastCommittedURL().spec());
            ok.Set("title", base::UTF16ToUTF8(wc->GetTitle()));
            std::move(callback).Run(std::move(ok));
          },
          std::move(callback), wc));
}

}  // namespace

// Terminate every in-flight grok subprocess. Called from AgentGateway::Shutdown
// (at PostMainMessageLoopRun, before TaskTracker::CompleteShutdown). The grok
// stream/run task runners are CONTINUE_ON_SHUTDOWN, so they are not waited for at
// shutdown; killing their children makes the blocking pipe read() return EOF
// immediately so those tasks finish promptly instead of lingering as orphaned
// children with a parked worker thread. Safe to touch ActiveRuns here: the map
// and its lock are NoDestructor statics (never torn down). We snapshot the PIDs
// under the lock and Terminate() outside it (Terminate does not touch ActiveRuns,
// avoiding any lock nesting); the running read loops UnregisterActiveRun
// themselves on EOF, so we leave the entries in place rather than racing them.
bool StopConversationRun(const std::string& conv_id) {
  if (conv_id.empty())
    return false;
  base::ProcessId pid = base::kNullProcessId;
  {
    base::AutoLock l(ActiveRunsLock());
    auto it = ActiveRuns().find(conv_id);
    if (it == ActiveRuns().end())
      return false;
    pid = it->second;
    ActiveRuns().erase(it);
  }
  if (pid != base::kNullProcessId) {
    base::Process p = base::Process::Open(pid);
    if (p.IsValid())
      p.Terminate(/*exit_code=*/0, /*wait=*/false);
  }
  return true;
}

void StopAllActiveRuns() {
  std::vector<base::ProcessId> pids;
  {
    base::AutoLock l(ActiveRunsLock());
    pids.reserve(ActiveRuns().size());
    for (const auto& [conv_id, pid] : ActiveRuns())
      pids.push_back(pid);
  }
  for (base::ProcessId pid : pids) {
    if (pid == base::kNullProcessId)
      continue;
    base::Process p = base::Process::Open(pid);
    if (p.IsValid())
      p.Terminate(/*exit_code=*/0, /*wait=*/false);
  }
}

// Public wrapper around the internal UiDir() resolver so grok_companion's native
// toolbar overlay (grok_web_bar.cc) shares the exact same resolution and we keep
// a single source of truth for where the companion UI lives.
base::FilePath CompanionUiDir() {
  return UiDir();
}

struct GrokWebPendingEntry {
  std::string prompt;
  base::Time created;
};

base::NoDestructor<std::map<std::string, GrokWebPendingEntry>> g_grok_web_pending;

void PruneGrokWebPending() {
  const base::Time cutoff = base::Time::Now() - base::Minutes(10);
  for (auto it = g_grok_web_pending->begin();
       it != g_grok_web_pending->end();) {
    if (it->second.created < cutoff)
      it = g_grok_web_pending->erase(it);
    else
      ++it;
  }
}

std::string StoreGrokWebPending(const std::string& prompt) {
  PruneGrokWebPending();
  const std::string id = base::HexEncode(base::RandBytesAsVector(8));
  (*g_grok_web_pending)[id] = {prompt, base::Time::Now()};
  return id;
}

std::string TruncateForPrompt(const std::string& text, size_t max_len) {
  if (text.size() <= max_len)
    return text;
  return text.substr(0, max_len) + "\n\n[page content truncated]";
}

std::string BuildPageGrokWebPromptForAction(const std::string& action,
                                            const std::string& url,
                                            const std::string& title,
                                            const std::string& text) {
  std::string instruction;
  if (action == "analyze") {
    instruction =
        "Analyze this web page. Break down the key points, context, and "
        "implications. Do not invent content not present on the page.\n\n";
  } else if (action == "factcheck") {
    instruction =
        "Fact-check this web page. Assess the claims and note what is "
        "supported, unclear, or questionable. Do not invent content not "
        "present on the page.\n\n";
  } else if (action == "explain") {
    instruction =
        "Explain this web page clearly and simply, as if helping someone "
        "understand it. Do not invent content not present on the page.\n\n";
  } else {
    instruction =
        "Summarize this web page clearly and concisely. Use short paragraphs "
        "or bullet points. Focus on the main ideas, facts, and takeaways. Do "
        "not invent content not present on the page.\n\n";
  }
  const std::string page_title = title.empty() ? "Web page" : title;
  const std::string page_url = url.empty() ? "(unknown)" : url;
  return base::StringPrintf("%sTitle: %s\nURL: %s\n\nPage content:\n%s",
                              instruction.c_str(), page_title.c_str(),
                              page_url.c_str(),
                              TruncateForPrompt(text, 24000).c_str());
}

std::string BuildPageGrokWebPrompt(const std::string& text) {
  return BuildPageGrokWebPromptForAction("summarize", "", "", text);
}

std::string GetGrokWebPendingPrompt(const std::string& id) {
  PruneGrokWebPending();
  auto it = g_grok_web_pending->find(id);
  if (it == g_grok_web_pending->end())
    return {};
  return it->second.prompt;
}

void ConsumeGrokWebPendingPrompt(const std::string& id) {
  PruneGrokWebPending();
  g_grok_web_pending->erase(id);
}

std::string BuildPageSummarizePrompt(const std::string& url,
                                     const std::string& title,
                                     const std::string& text) {
  return base::StringPrintf(
      "Summarize this web page clearly and concisely for the user. "
      "Use short paragraphs or bullet points. Focus on the main ideas, "
      "facts, and takeaways. Do not invent content not present in the page.\n\n"
      "Title: %s\nURL: %s\n\nPage content:\n%s",
      title.c_str(), url.c_str(),
      TruncateForPrompt(text, 14000).c_str());
}

base::DictValue CreatePageChatConversation(const std::string& url,
                                           const std::string& title,
                                           const std::string& text,
                                           const std::string& summary,
                                           int gateway_port) {
  std::string message =
      base::StringPrintf("I'm reading this page:\n\n**%s**\n%s\n\n",
                         title.c_str(), url.c_str());
  if (!summary.empty()) {
    message += "Summary:\n" + summary + "\n\n";
  } else {
    const std::string excerpt = TruncateForPrompt(text, 4000);
    if (!excerpt.empty())
      message += "Excerpt:\n" + excerpt + "\n\n";
  }
  message +=
      "Help me understand this page. What are the key takeaways, and what "
      "questions should I be asking?";

  base::DictValue data = LoadSessions();
  base::ListValue* convs = data.FindList("conversations");
  if (!convs) {
    data.Set("conversations", base::ListValue());
    convs = data.FindList("conversations");
  }
  const std::string id = base::HexEncode(base::RandBytesAsVector(8));
  base::DictValue conv;
  conv.Set("id", id);
  conv.Set("title", title.empty() ? "Page chat" : title.substr(0, 48));
  conv.Set("session_id", base::Value());
  base::ListValue msgs;
  base::DictValue user_msg;
  user_msg.Set("role", "user");
  user_msg.Set("content", message);
  msgs.Append(user_msg.Clone());
  conv.Set("messages", std::move(msgs));
  convs->Append(conv.Clone());
  SaveSessions(data);

  base::DictValue result;
  result.Set("ok", true);
  result.Set("id", id);
  result.Set("chat_url",
              base::StringPrintf("http://127.0.0.1:%d/?conv=%s", gateway_port,
                                 id.c_str()));
  return result;
}

base::CommandLine BuildGrokChatCommand(const std::string& message,
                                       const std::string& session_id,
                                       const std::string& model,
                                       bool streaming,
                                       const std::string& rules) {
  base::CommandLine cmd(base::CommandLine::NO_PROGRAM);
  cmd.SetProgram(ResolveGrokBinary());
  cmd.AppendArg("-p");
  cmd.AppendArg(message);
  cmd.AppendArg("--output-format");
  cmd.AppendArg(streaming ? "streaming-json" : "json");
  cmd.AppendArg("--always-approve");
  // No model means the CLI's own default, which always exists on this
  // install. A stale name here fails the whole run.
  if (!model.empty()) {
    cmd.AppendArg("-m");
    cmd.AppendArg(model);
  }
  cmd.AppendArg("--max-turns");
  cmd.AppendArg(base::NumberToString(GetConfiguredMaxTurns()));
  cmd.AppendArg("--effort");
  cmd.AppendArg(GetConfiguredEffort());
  if (!rules.empty()) {
    cmd.AppendArg("--rules");
    cmd.AppendArg(rules);
  }
  if (!session_id.empty()) {
    cmd.AppendArg("-r");
    cmd.AppendArg(session_id);
  }
  return cmd;
}

base::CommandLine BuildGrokAgentCommand(const std::string& message,
                                        const std::string& session_id,
                                        const std::string& model,
                                        bool streaming,
                                        const base::FilePath& cwd,
                                        const std::string& rules) {
  base::CommandLine cmd =
      BuildGrokChatCommand(message, session_id, model, streaming, rules);
  if (!cwd.empty()) {
    cmd.AppendArg("--cwd");
    cmd.AppendArgPath(cwd);
  }
  return cmd;
}

constexpr char kAppBuildRules[] =
    "You are Grok Build, an app builder inside Xplor. Work only inside the "
    "app directory (--cwd). Create and modify files to build working apps. "
    "Prefer simple HTML/CSS/JS static apps with index.html as the entry point. "
    "Do NOT start web servers or tell the user to run npm/python servers — "
    "Xplor auto-hosts each app on its own localhost port. Use relative paths "
    "for assets (./style.css, ./app.js). Give the app a short product name "
    "(one or two words) and use it as the <title> of index.html and as the "
    "first line of README.md (\"# Name\"). Write a short README. Be concise "
    "in chat; put code in files.";

void RunGrokAgentStream(
    net::HttpServer* server,
    scoped_refptr<base::SingleThreadTaskRunner> io_task_runner,
    int connection_id,
    const std::string& conv_id,
    const std::string& app_id,
    const std::string& message,
    const std::string& session_id,
    const std::string& model,
    const base::FilePath& cwd) {
  if (cli_providers::IsCliModel(model)) {
    base::ThreadPool::CreateSequencedTaskRunner(
        {base::MayBlock(), base::TaskPriority::USER_VISIBLE,
         base::TaskShutdownBehavior::CONTINUE_ON_SHUTDOWN})
        ->PostTask(
            FROM_HERE,
            base::BindOnce(&PumpCliProviderStream, server, io_task_runner,
                           connection_id, conv_id, app_id, message, session_id,
                           model, std::string(kAppBuildRules), std::string(),
                           cwd, GrokStreamKind::kAppBuild));
    return;
  }
  base::ThreadPool::CreateSequencedTaskRunner(
      {base::MayBlock(), base::TaskPriority::USER_VISIBLE,
       base::TaskShutdownBehavior::CONTINUE_ON_SHUTDOWN})
      ->PostTask(
          FROM_HERE,
          base::BindOnce(
              &PumpGrokStream, server, io_task_runner, connection_id,
              BuildGrokAgentCommand(message, session_id, model, true, cwd,
                                    kAppBuildRules),
              model, "app-build", GrokStreamKind::kAppBuild, conv_id, app_id));
}

base::CommandLine BuildPageSummarizeCommand(const std::string& url,
                                            const std::string& title,
                                            const std::string& text,
                                            const std::string& model,
                                            bool streaming) {
  return BuildGrokChatCommand(BuildPageSummarizePrompt(url, title, text), "",
                              model, streaming, kChatRules);
}

// Sidebar chat talks to Grok's OAuth chat proxy directly. The access token is
// the one `grok login --oauth` stored in ~/.grok/auth.json. No local grok
// process, no leader socket, no Build harness session.
constexpr char kGrokChatProxy[] =
    "https://cli-chat-proxy.grok.com/v1/chat/completions";

std::string ReadFirstAuthFile() {
  for (const base::FilePath& path : GrokAuthFiles()) {
    std::string contents;
    if (base::ReadFileToString(path, &contents) && contents.size() > 20)
      return contents;
  }
  return {};
}

std::string LoadGrokAccountLabel() {
  const std::string contents = ReadFirstAuthFile();
  if (contents.empty())
    return {};
  std::optional<base::DictValue> root =
      base::JSONReader::ReadDict(contents, base::JSON_PARSE_RFC);
  if (!root)
    return {};
  std::string label;
  for (auto [unused_name, value] : *root) {
    if (!value.is_dict())
      continue;
    const std::string* email = value.GetDict().FindString("email");
    const std::string* name = value.GetDict().FindString("first_name");
    if (email && !email->empty())
      label = *email;
    else if (name && !name->empty())
      label = *name;
    if (!label.empty() && value.GetDict().FindString("refresh_token"))
      break;
  }
  return label;
}

std::string LoadGrokOAuthAccessToken() {
  const std::string contents = ReadFirstAuthFile();
  if (contents.empty())
    return {};
  std::optional<base::DictValue> root =
      base::JSONReader::ReadDict(contents, base::JSON_PARSE_RFC);
  if (!root)
    return {};
  auto take = [](const base::DictValue& account) -> std::string {
    for (const char* field : {"key", "access_token", "token", "api_key"}) {
      const std::string* value = account.FindString(field);
      if (value && value->size() > 20)
        return *value;
    }
    return {};
  };
  std::string token;
  for (auto [unused_name, value] : *root) {
    if (!value.is_dict())
      continue;
    std::string candidate = take(value.GetDict());
    if (candidate.empty())
      continue;
    token = std::move(candidate);
    if (value.GetDict().FindString("refresh_token"))
      break;
  }
  return token;
}

base::FilePath CurlProgram() {
#if BUILDFLAG(IS_WIN)
  return base::FilePath(FILE_PATH_LITERAL("curl.exe"));
#else
  if (base::PathExists(base::FilePath("/usr/bin/curl")))
    return base::FilePath("/usr/bin/curl");
  return base::FilePath("curl");
#endif
}

base::ListValue OAuthMessagesForConversation(const std::string& conv_id,
                                            const std::string& rules,
                                            const std::string& fallback_user) {
  base::ListValue messages;
  base::DictValue system;
  system.Set("role", "system");
  system.Set("content", rules);
  messages.Append(std::move(system));
  bool any = false;
  base::DictValue data = LoadSessions();
  if (base::ListValue* convs = data.FindList("conversations")) {
    for (auto& v : *convs) {
      if (!v.is_dict())
        continue;
      const std::string* id = v.GetDict().FindString("id");
      if (!id || *id != conv_id)
        continue;
      if (base::ListValue* msgs = v.GetDict().FindList("messages")) {
        for (auto& m : *msgs) {
          if (!m.is_dict())
            continue;
          const std::string* role = m.GetDict().FindString("role");
          const std::string* content = m.GetDict().FindString("content");
          if (!role || !content || content->empty())
            continue;
          if (*role != "user" && *role != "assistant" && *role != "system")
            continue;
          // A previous reply that looped on "I'll list MCP tools" poisons the
          // next turn. Drop those instead of feeding them back.
          if (*role == "assistant" &&
              content->find("MCP tools") != std::string::npos &&
              content->find("fetch the current tabs") != std::string::npos)
            continue;
          base::DictValue item;
          item.Set("role", *role);
          item.Set("content", *content);
          messages.Append(std::move(item));
          any = true;
        }
      }
      break;
    }
  }
  if (!any && !fallback_user.empty()) {
    base::DictValue item;
    item.Set("role", "user");
    item.Set("content", fallback_user);
    messages.Append(std::move(item));
  }
  return messages;
}


// ---- Claude through the Anthropic Console sign-in (ant CLI) ---------------
// `ant auth login --no-browser` prints an authorize URL and reads the code the
// Console shows after approval from stdin. Requests use the token from
// `ant auth print-credentials --access-token` (which refreshes it). Usage is
// billed at API rates to the Console organization chosen at sign-in.

constexpr char kClaudeApi[] = "https://api.anthropic.com/v1/messages";
constexpr char kAntInstallCommand[] = "brew install anthropics/tap/ant";
constexpr char kAntInstallHelp[] =
    "https://platform.claude.com/docs/en/cli-sdks-libraries/cli/quickstart";

bool IsClaudeModel(const std::string& model) {
  return base::StartsWith(model, "claude-");
}

base::FilePath ResolveAntBinary() {
  std::vector<base::FilePath> candidates;
  if (const char* env = getenv("ANT_BIN"); env && *env)
    candidates.push_back(base::FilePath::FromUTF8Unsafe(env));
  base::FilePath home;
  if (base::PathService::Get(base::DIR_HOME, &home) && !home.empty()) {
    candidates.push_back(home.AppendASCII(".local/bin/ant"));
    candidates.push_back(home.AppendASCII("go/bin/ant"));
  }
#if !BUILDFLAG(IS_WIN)
  candidates.push_back(base::FilePath("/opt/homebrew/bin/ant"));
  candidates.push_back(base::FilePath("/usr/local/bin/ant"));
#endif
  for (const base::FilePath& path : candidates) {
    if (base::PathExists(path))
      return path;
  }
  return base::FilePath();
}

base::FilePath AnthropicConfigDir() {
  if (const char* env = getenv("ANTHROPIC_CONFIG_DIR"); env && *env)
    return base::FilePath::FromUTF8Unsafe(env);
  base::FilePath home;
  base::PathService::Get(base::DIR_HOME, &home);
  return home.AppendASCII(".config").AppendASCII("anthropic");
}

// Cheap check for listing models: ant has a stored login. The token itself is
// checked when a request is made.
bool ClaudeSignedIn() {
  base::FileEnumerator files(AnthropicConfigDir().AppendASCII("credentials"),
                             /*recursive=*/false, base::FileEnumerator::FILES,
                             FILE_PATH_LITERAL("*.json"));
  for (base::FilePath f = files.Next(); !f.empty(); f = files.Next()) {
    if (files.GetInfo().GetSize() > 2)
      return true;
  }
  return false;
}

std::string LoadClaudeAccessToken() {
  const base::FilePath ant = ResolveAntBinary();
  if (ant.empty())
    return std::string();
  base::CommandLine cmd(ant);
  cmd.AppendArg("auth");
  cmd.AppendArg("print-credentials");
  cmd.AppendArg("--access-token");
  std::string output;
  if (!base::GetAppOutput(cmd, &output))
    return std::string();
  base::TrimWhitespaceASCII(output, base::TRIM_ALL, &output);
  if (!base::StartsWith(output, "sk-ant-") ||
      output.find('\n') != std::string::npos)
    return std::string();
  return output;
}

base::ListValue ClaudeModelList() {
  base::ListValue models;
  const std::pair<const char*, const char*> kModels[] = {
      {"claude-opus-5", "Claude Opus 5"},
      {"claude-sonnet-5", "Claude Sonnet 5"},
      {"claude-haiku-4-5", "Claude Haiku 4.5"}};
  for (const auto& [id, label] : kModels) {
    base::DictValue m;
    m.Set("id", id);
    m.Set("label", label);
    m.Set("provider", "claude");
    models.Append(std::move(m));
  }
  return models;
}

#if BUILDFLAG(IS_POSIX)
struct ClaudeLogin {
  base::Process process;
  int stdin_fd = -1;
  std::string url;
  std::string output;
  bool running = false;
  bool code_sent = false;
  bool finished = false;
  int exit_code = 0;
};

base::Lock& ClaudeLoginLock() {
  static base::NoDestructor<base::Lock> lock;
  return *lock;
}

ClaudeLogin& ClaudeLoginState() {
  static base::NoDestructor<ClaudeLogin> state;
  return *state;
}

void PumpClaudeLoginOutput(int read_fd) {
  char buf[1024];
  bool opened = false;
  while (true) {
    const ssize_t n = HANDLE_EINTR(read(read_fd, buf, sizeof(buf)));
    if (n <= 0)
      break;
    std::string url_to_open;
    {
      base::AutoLock lock(ClaudeLoginLock());
      ClaudeLogin& s = ClaudeLoginState();
      s.output.append(buf, n);
      const size_t at =
          s.output.find("https://platform.claude.com/oauth/authorize");
      if (s.url.empty() && at != std::string::npos) {
        const size_t end = s.output.find_first_of(" \r\n\t", at);
        if (end != std::string::npos) {
          s.url = s.output.substr(at, end - at);
          url_to_open = s.url;
        }
      }
    }
    if (!url_to_open.empty() && !opened) {
      opened = true;
      OpenUrlInXplorTab(url_to_open);
    }
  }
  close(read_fd);
  base::Process process;
  {
    base::AutoLock lock(ClaudeLoginLock());
    process = ClaudeLoginState().process.Duplicate();
  }
  int exit_code = -1;
  if (process.IsValid())
    process.WaitForExitWithTimeout(base::Seconds(10), &exit_code);
  base::AutoLock lock(ClaudeLoginLock());
  ClaudeLogin& s = ClaudeLoginState();
  if (s.stdin_fd >= 0) {
    close(s.stdin_fd);
    s.stdin_fd = -1;
  }
  s.running = false;
  s.finished = true;
  s.exit_code = exit_code;
}
#endif  // BUILDFLAG(IS_POSIX)

// Last meaningful line of the ant output, shown when sign-in fails.
std::string ClaudeLoginErrorText(const std::string& output) {
  std::string last;
  for (const std::string& line : base::SplitString(
           output, "\n", base::TRIM_WHITESPACE, base::SPLIT_WANT_NONEMPTY)) {
    last = line;
  }
  if (base::StartsWith(last, "Code:"))
    last = std::string(
        base::TrimWhitespaceASCII(last.substr(5), base::TRIM_ALL));
  return last.empty() ? std::string("Sign-in did not finish.") : last;
}

base::DictValue ClaudeStatusDict() {
  base::DictValue d;
  const bool installed = !ResolveAntBinary().empty();
  d.Set("installed", installed);
  d.Set("signed_in", installed && ClaudeSignedIn());
  d.Set("install_command", kAntInstallCommand);
  d.Set("install_help", kAntInstallHelp);
#if BUILDFLAG(IS_POSIX)
  base::AutoLock lock(ClaudeLoginLock());
  const ClaudeLogin& s = ClaudeLoginState();
  d.Set("running", s.running);
  d.Set("url", s.url);
  d.Set("code_sent", s.code_sent);
  if (s.finished && s.exit_code != 0)
    d.Set("error", ClaudeLoginErrorText(s.output));
#else
  d.Set("running", false);
#endif
  return d;
}

base::DictValue StartClaudeLogin() {
  const base::FilePath ant = ResolveAntBinary();
  if (ant.empty())
    return ClaudeStatusDict();
#if BUILDFLAG(IS_POSIX)
  {
    base::AutoLock lock(ClaudeLoginLock());
    ClaudeLogin& s = ClaudeLoginState();
    if (s.running) {
      if (!s.url.empty())
        OpenUrlInXplorTab(s.url);
    } else {
      int in_pipe[2];
      int out_pipe[2];
      if (pipe(in_pipe) != 0)
        return base::DictValue();
      if (pipe(out_pipe) != 0) {
        close(in_pipe[0]);
        close(in_pipe[1]);
        return base::DictValue();
      }
      base::CommandLine cmd(ant);
      cmd.AppendArg("auth");
      cmd.AppendArg("login");
      cmd.AppendArg("--no-browser");
      base::LaunchOptions options;
      options.fds_to_remap.emplace_back(in_pipe[0], STDIN_FILENO);
      options.fds_to_remap.emplace_back(out_pipe[1], STDOUT_FILENO);
      options.fds_to_remap.emplace_back(out_pipe[1], STDERR_FILENO);
      base::Process process = base::LaunchProcess(cmd, options);
      close(in_pipe[0]);
      close(out_pipe[1]);
      if (!process.IsValid()) {
        close(in_pipe[1]);
        close(out_pipe[0]);
        base::DictValue err;
        err.Set("error", "Could not start ant.");
        return err;
      }
      s = ClaudeLogin();
      s.process = std::move(process);
      s.stdin_fd = in_pipe[1];
      s.running = true;
      base::ThreadPool::PostTask(
          FROM_HERE,
          {base::MayBlock(), base::TaskPriority::USER_VISIBLE,
           base::TaskShutdownBehavior::CONTINUE_ON_SHUTDOWN},
          base::BindOnce(&PumpClaudeLoginOutput, out_pipe[0]));
    }
  }
  // Give ant a moment to print the URL so the reply can carry it.
  for (int i = 0; i < 20; ++i) {
    {
      base::AutoLock lock(ClaudeLoginLock());
      if (!ClaudeLoginState().url.empty() || !ClaudeLoginState().running)
        break;
    }
    base::PlatformThread::Sleep(base::Milliseconds(100));
  }
#endif
  return ClaudeStatusDict();
}

base::DictValue SubmitClaudeCode(const std::string& raw_code) {
  std::string code = raw_code;
  base::TrimWhitespaceASCII(code, base::TRIM_ALL, &code);
  base::DictValue d;
  if (code.empty() || code.size() > 4096 ||
      code.find_first_of("\r\n") != std::string::npos) {
    d.Set("error", "Paste the code from the Claude page.");
    return d;
  }
#if BUILDFLAG(IS_POSIX)
  {
    base::AutoLock lock(ClaudeLoginLock());
    ClaudeLogin& s = ClaudeLoginState();
    if (!s.running || s.stdin_fd < 0) {
      d.Set("error", "Start sign-in first.");
      return d;
    }
    if (!base::WriteFileDescriptor(s.stdin_fd, code + "\n")) {
      d.Set("error", "Could not send the code to ant.");
      return d;
    }
    s.code_sent = true;
  }
  // The token exchange is one request; wait for ant to finish.
  for (int i = 0; i < 150; ++i) {
    {
      base::AutoLock lock(ClaudeLoginLock());
      if (!ClaudeLoginState().running)
        break;
    }
    base::PlatformThread::Sleep(base::Milliseconds(100));
  }
#endif
  return ClaudeStatusDict();
}

base::DictValue SignOutClaude() {
  const base::FilePath ant = ResolveAntBinary();
  if (!ant.empty()) {
    base::CommandLine cmd(ant);
    cmd.AppendArg("auth");
    cmd.AppendArg("logout");
    std::string ignored;
    base::GetAppOutput(cmd, &ignored);
  }
  return ClaudeStatusDict();
}

// Builds the curl command for one chat request: Grok's sign-in proxy, or the
// Claude API for claude-* models. |messages| is OpenAI-shaped (system first);
// Claude gets the system text as its top-level system prompt. Returns an
// error message, or empty on success.
std::string BuildChatRequest(const std::string& requested_model,
                             base::ListValue messages,
                             int max_seconds,
                             const std::string& tag,
                             base::CommandLine* cmd,
                             base::FilePath* body_path,
                             std::string* model_out) {
  const bool claude = IsClaudeModel(requested_model);
  const std::string token =
      claude ? LoadClaudeAccessToken() : LoadGrokOAuthAccessToken();
  if (token.empty()) {
    if (!claude)
      return "Sign in to Grok to chat. Click Sign in.";
    return ResolveAntBinary().empty()
               ? std::string("Claude needs Anthropic's ant CLI. Install it "
                             "with `") +
                     kAntInstallCommand + "`, then sign in under Settings."
               : std::string(
                     "Sign in to Claude under Settings to use Claude models.");
  }
  std::string model = requested_model;
  if (!claude) {
    model = MapModelId(model);
    if (model.empty())
      model = "grok-4.6";
  }
  base::DictValue body;
  body.Set("model", model);
  body.Set("stream", true);
  if (claude) {
    std::string system;
    base::ListValue turns;
    for (base::Value& v : messages) {
      if (!v.is_dict())
        continue;
      const std::string* role = v.GetDict().FindString("role");
      const std::string* content = v.GetDict().FindString("content");
      if (!role || !content || content->empty())
        continue;
      if (*role == "system") {
        system += (system.empty() ? "" : "\n\n") + *content;
        continue;
      }
      if (*role != "user" && *role != "assistant")
        continue;
      if (turns.empty() && *role != "user")
        continue;  // The conversation must open with the user.
      base::DictValue turn;
      turn.Set("role", *role);
      turn.Set("content", *content);
      turns.Append(std::move(turn));
    }
    body.Set("max_tokens", 16000);
    if (!system.empty())
      body.Set("system", system);
    body.Set("messages", std::move(turns));
  } else {
    body.Set("messages", std::move(messages));
  }
  std::string json;
  base::JSONWriter::Write(body, &json);
  base::FilePath temp_dir;
  if (!base::GetTempDir(&temp_dir))
    return "Could not write the chat request.";
  *body_path = temp_dir.AppendASCII("xplorer-chat-" + tag + ".json");
  if (!base::WriteFile(*body_path, json))
    return "Could not write the chat request.";

  *cmd = base::CommandLine(CurlProgram());
  cmd->AppendArg("-sS");
  cmd->AppendArg("-N");
  cmd->AppendArg("--max-time");
  cmd->AppendArg(base::NumberToString(max_seconds));
  cmd->AppendArg("-X");
  cmd->AppendArg("POST");
  if (claude) {
    cmd->AppendArg(kClaudeApi);
    cmd->AppendArg("-H");
    cmd->AppendArg("Authorization: Bearer " + token);
    cmd->AppendArg("-H");
    cmd->AppendArg("anthropic-beta: oauth-2025-04-20");
    cmd->AppendArg("-H");
    cmd->AppendArg("anthropic-version: 2023-06-01");
  } else {
    cmd->AppendArg(kGrokChatProxy);
    cmd->AppendArg("-H");
    cmd->AppendArg("Authorization: Bearer " + token);
    cmd->AppendArg("-H");
    cmd->AppendArg("X-XAI-Token-Auth: xai-grok-cli");
    cmd->AppendArg("-H");
    cmd->AppendArg("x-grok-model-override: " + model);
    cmd->AppendArg("-H");
    cmd->AppendArg("x-grok-client-version: 1.0.36");
    cmd->AppendArg("-H");
    cmd->AppendArg("User-Agent: grok-cli/1.0.36");
  }
  cmd->AppendArg("-H");
  cmd->AppendArg("Content-Type: application/json");
  cmd->AppendArg("--data-binary");
  cmd->AppendArg("@" + body_path->AsUTF8Unsafe());
  *model_out = model;
  return std::string();
}

// Grok models, Claude models once ant has a stored Console login, plus any
// detected and enabled local AI CLI providers (Claude Code, Antigravity,
// Codex, Gemini, Grok CLI, Ollama, and custom user CLIs).
base::ListValue ListChatModels() {
  base::ListValue models = ListGrokModels();
  if (ClaudeSignedIn()) {
    for (base::Value& m : ClaudeModelList())
      models.Append(std::move(m));
  }
  for (base::Value& m : cli_providers::ListEnabledModelEntries())
    models.Append(std::move(m));
  return models;
}

std::string ChatErrorText(const base::DictValue& parsed) {
  if (const std::string* message = parsed.FindString("error"))
    return *message;
  if (const base::DictValue* err = parsed.FindDict("error")) {
    if (const std::string* message = err->FindString("message"))
      return *message;
  }
  return {};
}

std::string DeltaTextFromChatChunk(const base::DictValue& chunk) {
  // Claude Messages stream: content_block_delta carrying a text_delta.
  if (const std::string* type = chunk.FindString("type");
      type && *type == "content_block_delta") {
    const base::DictValue* delta = chunk.FindDict("delta");
    const std::string* dtype = delta ? delta->FindString("type") : nullptr;
    const std::string* text = delta ? delta->FindString("text") : nullptr;
    return dtype && *dtype == "text_delta" && text ? *text : std::string();
  }
  const base::ListValue* choices = chunk.FindList("choices");
  if (!choices || choices->empty() || !(*choices)[0].is_dict())
    return {};
  const base::DictValue& choice = (*choices)[0].GetDict();
  if (const base::DictValue* delta = choice.FindDict("delta")) {
    if (const std::string* content = delta->FindString("content"))
      return *content;
  }
  if (const base::DictValue* message = choice.FindDict("message")) {
    if (const std::string* content = message->FindString("content"))
      return *content;
  }
  return {};
}

// Streams one sidebar reply from the OAuth chat proxy. Emits the same NDJSON
// the companion UI already understands ({type:text}, then {type:result}).
void PumpGrokOAuthChat(
    net::HttpServer* server,
    scoped_refptr<base::SingleThreadTaskRunner> io_task_runner,
    int connection_id,
    std::string conv_id,
    std::string message,
    std::string model,
    std::string rules) {
  base::CommandLine cmd(base::CommandLine::NO_PROGRAM);
  base::FilePath body_path;
  {
    std::string used_model;
    const std::string request_error = BuildChatRequest(
        model, OAuthMessagesForConversation(conv_id, rules, message),
        /*max_seconds=*/180, conv_id, &cmd, &body_path, &used_model);
    if (!request_error.empty()) {
      io_task_runner->PostTask(
          FROM_HERE, base::BindOnce(&SendStreamError, server, connection_id,
                                    request_error));
      return;
    }
    model = used_model;
  }

  std::optional<GrokStdoutProcess> io = LaunchGrokStdoutProcess(cmd);
  if (!io.has_value()) {
    base::DeleteFile(body_path);
    io_task_runner->PostTask(
        FROM_HERE, base::BindOnce(&SendStreamError, server, connection_id,
                                  "Could not reach Grok (curl failed to start)."));
    return;
  }
  RegisterActiveRun(conv_id, io->process.Pid());
  io_task_runner->PostTask(
      FROM_HERE, base::BindOnce(&BeginNdjsonStreamWithMeta, server,
                                connection_id, model, "chat"));

  std::string buffer;
  std::string full_text;
  std::string http_error;
  bool stop_for_loop = false;
  char read_buf[4096];
  while (true) {
    if (stop_for_loop) {
      io->process.Terminate(/*exit_code=*/0, /*wait=*/false);
      break;
    }
    if (!IsActiveRun(conv_id)) {
      io->process.Terminate(/*exit_code=*/0, /*wait=*/false);
      break;
    }
#if BUILDFLAG(IS_WIN)
    DWORD win_read = 0;
    if (!::ReadFile(io->read_handle.Get(), read_buf, sizeof(read_buf),
                    &win_read, nullptr) ||
        win_read == 0)
      break;
    int n = static_cast<int>(win_read);
#else
    int n = HANDLE_EINTR(
        read(io->read_file.GetPlatformFile(), read_buf, sizeof(read_buf)));
    if (n <= 0)
      break;
#endif
    buffer.append(read_buf, n);
    size_t newline = std::string::npos;
    while ((newline = buffer.find('\n')) != std::string::npos) {
      std::string line = buffer.substr(0, newline);
      buffer.erase(0, newline + 1);
      base::TrimWhitespaceASCII(line, base::TRIM_ALL, &line);
      if (line.empty())
        continue;
      std::string payload = line;
      if (base::StartsWith(payload, "data:"))
        payload = std::string(base::TrimWhitespaceASCII(
            payload.substr(5), base::TRIM_ALL));
      if (payload == "[DONE]")
        continue;
      if (payload.empty() || payload[0] != '{')
        continue;
      auto parsed = base::JSONReader::ReadDict(payload, base::JSON_PARSE_RFC);
      if (!parsed)
        continue;
      const std::string err_text = ChatErrorText(*parsed);
      if (!err_text.empty()) {
        http_error = err_text;
        continue;
      }
      const std::string piece = DeltaTextFromChatChunk(*parsed);
      if (piece.empty())
        continue;
      full_text += piece;
      // Stop a runaway narration. The same sentence three times is a loop,
      // not an answer.
      if (piece.size() >= 24) {
        const std::string needle = piece.substr(0, std::min<size_t>(piece.size(), 48));
        int hits = 0;
        for (size_t at = 0; (at = full_text.find(needle, at)) != std::string::npos;
             at += needle.size())
          ++hits;
        if (hits >= 3) {
          stop_for_loop = true;
          break;
        }
      }
      base::DictValue text_evt;
      text_evt.Set("type", "text");
      text_evt.Set("data", piece);
      std::string out;
      base::JSONWriter::Write(text_evt, &out);
      out.push_back('\n');
      io_task_runner->PostTask(
          FROM_HERE, base::BindOnce(&SendHttpChunk, server, connection_id,
                                    std::move(out)));
    }
  }
  if (!buffer.empty()) {
    std::string payload = buffer;
    base::TrimWhitespaceASCII(payload, base::TRIM_ALL, &payload);
    if (base::StartsWith(payload, "data:"))
      payload = std::string(base::TrimWhitespaceASCII(payload.substr(5),
                                                      base::TRIM_ALL));
    if (!payload.empty() && payload[0] == '{') {
      if (auto parsed = base::JSONReader::ReadDict(payload, base::JSON_PARSE_RFC)) {
        const std::string err_text = ChatErrorText(*parsed);
        if (!err_text.empty())
          http_error = err_text;
        else
          full_text += DeltaTextFromChatChunk(*parsed);
      }
    }
  }
  int exit_code = -1;
  io->process.WaitForExit(&exit_code);
  base::DeleteFile(body_path);
  UnregisterActiveRun(conv_id);

  if (full_text.empty() && http_error.empty())
    http_error = "Grok returned no reply.";
  if (full_text.empty()) {
    base::DictValue err;
    err.Set("type", "error");
    err.Set("error", http_error);
    std::string err_line;
    base::JSONWriter::Write(err, &err_line);
    err_line.push_back('\n');
    io_task_runner->PostTask(
        FROM_HERE, base::BindOnce(&SendHttpChunk, server, connection_id,
                                  std::move(err_line)));
    io_task_runner->PostTask(
        FROM_HERE, base::BindOnce(&EndNdjsonStream, server, connection_id));
    return;
  }

  if (!conv_id.empty() && !full_text.empty())
    SaveChatAssistantReply(conv_id, full_text, /*session_id=*/"");
  base::DictValue result_event;
  result_event.Set("type", "result");
  result_event.Set("model", model);
  result_event.Set("model_label", ModelDisplayName(model));
  result_event.Set("text", full_text);
  result_event.Set("reply", full_text);
  std::string result_line;
  base::JSONWriter::Write(result_event, &result_line);
  result_line.push_back('\n');
  io_task_runner->PostTask(
      FROM_HERE, base::BindOnce(&SendHttpChunk, server, connection_id,
                                std::move(result_line)));
  io_task_runner->PostTask(
      FROM_HERE, base::BindOnce(&EndNdjsonStream, server, connection_id));
}

base::DictValue RunOAuthChatBlocking(const std::string& message,
                                     const std::string& model,
                                     const std::string& rules) {
  base::DictValue out;
  base::ListValue messages;
  base::DictValue system;
  system.Set("role", "system");
  system.Set("content", rules);
  messages.Append(std::move(system));
  base::DictValue user;
  user.Set("role", "user");
  user.Set("content", message);
  messages.Append(std::move(user));
  base::CommandLine cmd(base::CommandLine::NO_PROGRAM);
  base::FilePath body_path;
  std::string use_model;
  const std::string request_error =
      BuildChatRequest(model, std::move(messages), /*max_seconds=*/60, "once",
                       &cmd, &body_path, &use_model);
  if (!request_error.empty()) {
    out.Set("error", request_error);
    return out;
  }
  std::optional<GrokStdoutProcess> io = LaunchGrokStdoutProcess(cmd);
  if (!io.has_value()) {
    base::DeleteFile(body_path);
    out.Set("error", "Could not reach Grok.");
    return out;
  }
  std::string buffer;
  std::string full_text;
  std::string http_error;
  char read_buf[4096];
  while (true) {
#if BUILDFLAG(IS_WIN)
    DWORD win_read = 0;
    if (!::ReadFile(io->read_handle.Get(), read_buf, sizeof(read_buf),
                    &win_read, nullptr) ||
        win_read == 0)
      break;
    buffer.append(read_buf, win_read);
#else
    int n = HANDLE_EINTR(
        read(io->read_file.GetPlatformFile(), read_buf, sizeof(read_buf)));
    if (n <= 0)
      break;
    buffer.append(read_buf, n);
#endif
    size_t newline = std::string::npos;
    while ((newline = buffer.find('\n')) != std::string::npos) {
      std::string line = buffer.substr(0, newline);
      buffer.erase(0, newline + 1);
      base::TrimWhitespaceASCII(line, base::TRIM_ALL, &line);
      if (line.empty())
        continue;
      std::string payload = line;
      if (base::StartsWith(payload, "data:"))
        payload = std::string(base::TrimWhitespaceASCII(payload.substr(5),
                                                        base::TRIM_ALL));
      if (payload == "[DONE]" || payload.empty() || payload[0] != '{')
        continue;
      auto parsed = base::JSONReader::ReadDict(payload, base::JSON_PARSE_RFC);
      if (!parsed)
        continue;
      const std::string err_text = ChatErrorText(*parsed);
      if (!err_text.empty()) {
        http_error = err_text;
        continue;
      }
      full_text += DeltaTextFromChatChunk(*parsed);
    }
  }
  int exit_code = -1;
  io->process.WaitForExit(&exit_code);
  base::DeleteFile(body_path);
  if (full_text.empty()) {
    out.Set("error", http_error.empty() ? "Grok returned no reply." : http_error);
    return out;
  }
  out.Set("text", full_text);
  return out;
}

void RunGrokChatStream(
    net::HttpServer* server,
    scoped_refptr<base::SingleThreadTaskRunner> io_task_runner,
    int connection_id,
    std::string conv_id,
    std::string message,
    std::string session_id,
    std::string model,
    std::string page_context = std::string()) {
  if (cli_providers::IsCliModel(model)) {
    std::string rules =
        std::string(kBrowserChatRules) +
        "\n\nIDENTITY & BROWSER CONTROL: You are running inside Xplor, an "
        "AI-native web browser, powered by \"" +
        ModelDisplayName(model) +
        "\". You have FULL browser control via the connected `xplorer` MCP "
        "server (`xplorer_tabs`, `xplorer_new_tab`, `xplorer_navigate`, "
        "`xplorer_read_text`, `xplorer_observe`, `xplorer_click`, "
        "`xplorer_type`, `xplorer_press`, `xplorer_screenshot`, `xplorer_eval`, "
        "`xbrowser_bookmarks`, `xbrowser_add_bookmark`, "
        "`xbrowser_remove_bookmark`, `xbrowser_history`, "
        "`xbrowser_activate_tab`, `xbrowser_close_tab`, `xbrowser_group_tabs`, "
        "`xbrowser_split_tab`, `xbrowser_get_theme`, `xbrowser_set_theme`). "
        "When the user asks to open tabs, visit sites, organize or close tabs, "
        "read pages, or control the browser, call those `xplorer` MCP tools "
        "directly and immediately. Be concise.";
    base::ThreadPool::CreateSequencedTaskRunner(
        {base::MayBlock(), base::TaskPriority::USER_VISIBLE,
         base::TaskShutdownBehavior::CONTINUE_ON_SHUTDOWN})
        ->PostTask(FROM_HERE,
                   base::BindOnce(&PumpCliProviderStream, server,
                                  io_task_runner, connection_id,
                                  std::move(conv_id), std::string(),
                                  std::move(message), std::move(session_id),
                                  std::move(model), std::move(rules),
                                  std::move(page_context), base::FilePath(),
                                  GrokStreamKind::kChat));
    return;
  }
  // Sidebar chat uses the OAuth token directly. session_id is the old CLI
  // harness resume handle and is intentionally ignored.
  (void)session_id;
  // OAuth chat has no tool channel. Browser-tool rules make the model
  // narrate "I'll list MCP tools" forever. Organize-tabs is handled natively
  // before this function is called.
  std::string rules =
      std::string(kChatRules) +
      "\n\nIDENTITY: You are " +
      std::string(IsClaudeModel(model) ? "Claude, made by Anthropic, "
                                       : "Grok, ") +
      "the AI assistant built into Xplor — an "
      "AI-native web browser (NOT Cursor or any code editor). You are running as "
      "the \"" +
      ModelDisplayName(model) + "\" model (" + model +
      "). If the user asks which model or assistant you are, answer \"" +
      ModelDisplayName(model) +
      "\" directly and concisely — do not read files or session metadata to find "
      "out, and never describe yourself as being inside Cursor or an IDE.";
  // History is rebuilt from the stored conversation, so page text for "this
  // page" questions rides in the system prompt, not the user message.
  if (!page_context.empty()) {
    rules += "\n\nCURRENT PAGE: the user is looking at this page in Xplor. "
             "When they say \"this page\", \"this article\" or ask for a "
             "summary, answer from it.\n" +
             page_context;
  }
  base::ThreadPool::CreateSequencedTaskRunner(
      {base::MayBlock(), base::TaskPriority::USER_VISIBLE,
       base::TaskShutdownBehavior::CONTINUE_ON_SHUTDOWN})
      ->PostTask(FROM_HERE,
                 base::BindOnce(&PumpGrokOAuthChat, server, io_task_runner,
                                connection_id, std::move(conv_id),
                                std::move(message), std::move(model),
                                std::move(rules)));
}

// "Summarize this page", "what does this article say"... The OAuth chat has
// no tool channel, so the model cannot look at the tab itself.
bool MessageWantsPageContext(const std::string& message) {
  const std::string lower = base::ToLowerASCII(message);
  for (const char* cue :
       {"this page", "this article", "this tab", "this site", "this website",
        "this post", "this doc", "current page", "current tab", "the page",
        "summarize", "summarise", "tl;dr", "tldr"}) {
    if (lower.find(cue) != std::string::npos)
      return true;
  }
  return false;
}

// Read the active tab on the UI thread, then answer on the IO thread with the
// page attached ahead of the question. The stored user message stays as typed.
void RunPageContextChat(
    net::HttpServer* server,
    scoped_refptr<base::SingleThreadTaskRunner> io_task_runner,
    int connection_id,
    std::string conv_id,
    std::string message,
    std::string session_id,
    std::string model) {
  content::GetUIThreadTaskRunner({})->PostTask(
      FROM_HERE,
      base::BindOnce(
          [](net::HttpServer* srv,
             scoped_refptr<base::SingleThreadTaskRunner> io, int cid,
             std::string conv_id, std::string message, std::string sid,
             std::string model) {
            BrowserApi::ReadActiveTab(base::BindOnce(
                [](net::HttpServer* srv,
                   scoped_refptr<base::SingleThreadTaskRunner> io, int cid,
                   std::string conv_id, std::string message, std::string sid,
                   std::string model, base::DictValue page) {
                  std::string context;
                  const std::string* text = page.FindString("text");
                  if (text && !text->empty()) {
                    const std::string* title = page.FindString("title");
                    const std::string* url = page.FindString("url");
                    context = "Title: " + (title ? *title : std::string()) +
                              "\nURL: " + (url ? *url : std::string()) +
                              "\n<page>\n" + *text + "\n</page>";
                  }
                  io->PostTask(
                      FROM_HERE,
                      base::BindOnce(&RunGrokChatStream, srv, io, cid,
                                     std::move(conv_id), std::move(message),
                                     std::move(sid), std::move(model),
                                     std::move(context)));
                },
                srv, io, cid, std::move(conv_id), std::move(message),
                std::move(sid), std::move(model)));
          },
          server, io_task_runner, connection_id, std::move(conv_id),
          std::move(message), std::move(session_id), std::move(model)));
}

base::DictValue RunGrokSearch(const std::string& query,
                              const std::string& mode,
                              const std::string& model,
                              SearchImageInput image) {
  base::CommandLine cmd = BuildGrokSearchCommand(
      query, mode, model, false, image.data.empty() ? nullptr : &image);
#if BUILDFLAG(IS_WIN)
  cmd = MaybeWrapForWindowsShell(cmd);
#endif
  int exit_code = 0;
  std::string output;
  if (!base::GetAppOutputWithExitCode(cmd, &output, &exit_code) ||
      exit_code != 0) {
    base::DictValue err;
    err.Set("error", output.empty() ? "grok search failed" : output);
    return err;
  }
  std::string text;
  if (auto parsed = base::JSONReader::ReadDict(output, base::JSON_PARSE_RFC)) {
    if (const std::string* t = parsed->FindString("text"))
      text = *t;
  } else {
    text = output;
  }
  base::DictValue result = ParseSearchText(text, mode);
  result.Set("model", model);
  result.Set("model_label", ModelDisplayName(model));
  return result;
}

base::DictValue RunGrokChat(const std::string& message,
                            const std::string& session_id,
                            const std::string& model,
                            const std::string& rules_override) {
  (void)session_id;
  const std::string rules =
      rules_override.empty() ? std::string(ChatRulesForMessage(message))
                             : rules_override;
  return RunOAuthChatBlocking(message, model, rules);
}

// Async LLM-generated topic title for a conversation. Runs a SESSIONLESS,
// tool-less Composer call (passing an empty session_id + kComposerModel +
// kChatRules) so it never touches the conversation's locked grok agent session.
// Persists ONLY if the title is still |placeholder|, so a manual rename (or a
// concurrent better title) is never clobbered. Note: this is an extra writer to
// companion_sessions.json — it flips one field guarded on the placeholder value,
// so last-write-wins is acceptable here.
void MaybeGenerateConversationTitle(const std::string& conv_id,
                                    const std::string& first_message,
                                    const std::string& placeholder) {
  base::ThreadPool::CreateSequencedTaskRunner(
      {base::MayBlock(), base::TaskPriority::BEST_EFFORT,
       base::TaskShutdownBehavior::CONTINUE_ON_SHUTDOWN})
      ->PostTask(
          FROM_HERE,
          base::BindOnce(
              [](std::string conv_id, std::string message,
                 std::string placeholder) {
                const std::string prompt =
                    "Generate a SHORT title (2-5 words, Title Case, no quotes, "
                    "no trailing punctuation) for the TOPIC of this browser "
                    "chat request. Reply with ONLY the title.\n\nRequest: " +
                    message.substr(0, std::min<size_t>(500, message.size()));
                base::DictValue r = RunGrokChat(
                    prompt, /*session_id=*/std::string(), kComposerModel,
                    kChatRules);
                const std::string* text = r.FindString("text");
                if (!text)
                  return;
                std::string title = *text;
                // first line only, trim whitespace, strip wrapping quotes,
                // clamp to 48 chars
                auto nl = title.find('\n');
                if (nl != std::string::npos)
                  title = title.substr(0, nl);
                base::TrimWhitespaceASCII(title, base::TRIM_ALL, &title);
                if (title.size() >= 2 && title.front() == '"' &&
                    title.back() == '"')
                  title = title.substr(1, title.size() - 2);
                base::TrimWhitespaceASCII(title, base::TRIM_ALL, &title);
                if (title.size() > 48)
                  title = title.substr(0, 48);
                if (title.empty())
                  return;
                base::DictValue data = LoadSessions();
                base::ListValue* convs = data.FindList("conversations");
                if (!convs)
                  return;
                for (base::Value& v : *convs) {
                  if (!v.is_dict())
                    continue;
                  const std::string* id = v.GetDict().FindString("id");
                  if (!id || *id != conv_id)
                    continue;
                  const std::string* cur = v.GetDict().FindString("title");
                  if (cur && *cur == placeholder)
                    v.GetDict().Set("title", title);
                  break;
                }
                SaveSessions(data);
              },
              conv_id, first_message, placeholder));
}

// Shared first-message titler. If the conversation still has the "New chat"
// placeholder, set an instant fallback title (first 48 chars of the message)
// and kick off the async LLM topic upgrade. The caller is responsible for
// persisting |conv| (the fallback is set in-place here; the async upgrade
// loads/saves on its own).
void TitleConversationFromFirstMessage(base::DictValue* conv,
                                       const std::string& conv_id,
                                       const std::string& message) {
  const std::string* title = conv->FindString("title");
  if (!title || *title != "New chat")
    return;
  std::string fallback = message.substr(0, std::min<size_t>(48, message.size()));
  conv->Set("title", fallback);  // instant, always-present
  MaybeGenerateConversationTitle(conv_id, message,
                                 fallback);  // async topic upgrade
}

base::DictValue RunCliProviderBlockingWithCancel(
    const std::string& resolved_model,
    const std::string& prompt,
    const std::string& session_id,
    const base::FilePath& cwd,
    const std::string& conv_id,
    const std::string& agent_id) {
  const std::string cli_id = cli_providers::CliIdFromModel(resolved_model);
  const std::string sub_model =
      cli_providers::CliSubModelFromModel(resolved_model);
  std::optional<cli_providers::CliProvider> provider =
      cli_providers::FindProvider(cli_id);
  if (!provider || !provider->installed) {
    base::DictValue err;
    err.Set("error", "Local AI CLI provider \"" + cli_id + "\" is not installed.");
    return err;
  }
  int gw_port = 0;
  std::string gw_token;
  if (auto* gw = AgentGateway::GetInstance()) {
    gw_port = gw->port();
    gw_token = gw->token();
  }
  const base::FilePath ui_dir = UiDir();
  const base::FilePath mcp_script = cli_providers::FindMcpScriptPath(ui_dir);
  if (!mcp_script.empty())
    cli_providers::EnsureProviderMcpConfigured(*provider, mcp_script);
  const base::FilePath mcp_config = cli_providers::WriteEphemeralMcpConfig(
      ui_dir, gw_port, gw_token, agent_id, resolved_model);

  std::string provider_sid;
  const std::string prefix = provider->id + ":";
  if (base::StartsWith(session_id, prefix))
    provider_sid = session_id.substr(prefix.size());

  base::CommandLine cmd(base::CommandLine::NO_PROGRAM);
  std::map<std::string, std::string> child_env;
  std::string build_err;
  if (!cli_providers::BuildProviderCommand(
          *provider, prompt, sub_model, provider_sid, cwd, mcp_script,
          mcp_config, gw_port, gw_token, agent_id, &cmd, &child_env,
          &build_err)) {
    if (!mcp_config.empty())
      base::DeleteFile(mcp_config);
    base::DictValue err;
    err.Set("error", build_err.empty() ? "failed to build CLI command" : build_err);
    return err;
  }
#if BUILDFLAG(IS_WIN)
  cmd = MaybeWrapForWindowsShell(cmd);
#endif
  std::optional<GrokStdoutProcess> io = LaunchGrokStdoutProcess(cmd, child_env);
  if (!io.has_value()) {
    if (!mcp_config.empty())
      base::DeleteFile(mcp_config);
    base::DictValue err;
    err.Set("error", "failed to launch " + provider->name);
    return err;
  }
  RegisterActiveRun(conv_id, io->process.Pid());

  std::string raw_out;
  char read_buf[4096];
  bool cancelled = false;
  while (true) {
    if (!IsActiveRun(conv_id)) {
      cancelled = true;
      io->process.Terminate(0, false);
      break;
    }
#if BUILDFLAG(IS_WIN)
    DWORD win_read = 0;
    if (!::ReadFile(io->read_handle.Get(), read_buf, sizeof(read_buf), &win_read,
                    nullptr) ||
        win_read == 0) {
      break;
    }
    raw_out.append(read_buf, win_read);
#else
    int n = HANDLE_EINTR(
        read(io->read_file.GetPlatformFile(), read_buf, sizeof(read_buf)));
    if (n <= 0)
      break;
    raw_out.append(read_buf, n);
#endif
  }
  int exit_code = -1;
  io->process.WaitForExit(&exit_code);
  UnregisterActiveRun(conv_id);
  if (!mcp_config.empty())
    base::DeleteFile(mcp_config);

  if (cancelled) {
    base::DictValue err;
    err.Set("error", "cancelled");
    err.Set("cancelled", true);
    return err;
  }

  cli_providers::StreamParseState parse_state;
  for (const std::string& line :
       base::SplitString(raw_out, "\n", base::KEEP_WHITESPACE,
                         base::SPLIT_WANT_NONEMPTY)) {
    std::vector<cli_providers::StreamEvent> evs;
    cli_providers::ParseStreamLine(provider->format, line, &parse_state, &evs);
  }
  std::string final_text = parse_state.full_text;
  base::TrimWhitespaceASCII(final_text, base::TRIM_ALL, &final_text);
  if (exit_code != 0) {
    base::DictValue err;
    err.Set("error", !parse_state.last_error.empty()
                         ? parse_state.last_error
                         : (provider->name + " failed (exit " +
                            base::NumberToString(exit_code) + ")"));
    return err;
  }
  base::DictValue ok;
  ok.Set("text", final_text);
  if (!parse_state.session_id.empty())
    ok.Set("sessionId", provider->id + ":" + parse_state.session_id);
  return ok;
}

// Headless dispatch for the scheduler. Mirrors the non-streaming RunAsync path
// of POST /api/conversations/{id}/message (busy guard -> append user msg ->
// register run -> blocking RunGrokChat -> persist reply), but with no live HTTP
// connection: the reply is written straight into companion_sessions.json so the
// user can read it later. The blocking grok run is hopped onto a ThreadPool
// task so the caller (the scheduler poll on the IO thread) does not block.
void DispatchScheduledRun(
    const std::string& job_id,
    const std::string& job_label,
    const std::string& message,
    const std::string& model,
    const std::string& target_conv_id,
    int max_concurrent_tabs,
    base::OnceCallback<void(const std::string& status,
                            const std::string& conv_id)> on_done) {
  base::ThreadPool::CreateSequencedTaskRunner(
      {base::MayBlock(), base::TaskPriority::USER_VISIBLE,
       base::TaskShutdownBehavior::CONTINUE_ON_SHUTDOWN})
      ->PostTask(
          FROM_HERE,
          base::BindOnce(
              [](std::string job_id, std::string job_label, std::string message,
                 std::string model, std::string conv_id,
                 int max_concurrent_tabs,
                 base::OnceCallback<void(const std::string&,
                                         const std::string&)>
                     on_done) {
                auto finish = [&](const std::string& status,
                                  const std::string& cid) {
                  if (on_done)
                    std::move(on_done).Run(status, cid);
                };

                // SOFT cap on browser tabs: append a one-line instruction so the
                // agent opens at most |max_concurrent_tabs| tabs for this task.
                // This is NOT hard-enforced — the grok agent does not attribute
                // the tabs it opens to a particular task, so the gateway cannot
                // count or cap them per run. The cap is only respected to the
                // extent the LLM honors the instruction. Applied to both the
                // persisted user message and the text actually run, so the
                // saved conversation reflects exactly what was sent.
                if (max_concurrent_tabs > 0) {
                  message +=
                      " (For this task, open at most " +
                      base::NumberToString(max_concurrent_tabs) +
                      " browser tabs.)";
                }

                base::DictValue data = LoadSessions();
                base::ListValue* convs = data.FindList("conversations");
                if (!convs) {
                  data.Set("conversations", base::ListValue());
                  convs = data.FindList("conversations");
                }

                // Locate the target conversation; auto-create one if the job
                // has no target_conv_id (mirrors POST /api/conversations).
                base::DictValue* conv = nullptr;
                if (!conv_id.empty()) {
                  for (auto& v : *convs) {
                    if (!v.is_dict())
                      continue;
                    const std::string* cid = v.GetDict().FindString("id");
                    if (cid && *cid == conv_id) {
                      conv = &v.GetDict();
                      break;
                    }
                  }
                }
                if (!conv) {
                  base::DictValue fresh;
                  conv_id = base::HexEncode(base::RandBytesAsVector(8));
                  fresh.Set("id", conv_id);
                  fresh.Set("title",
                            message.substr(0, std::min<size_t>(48,
                                                               message.size())));
                  fresh.Set("session_id", base::Value());
                  fresh.Set("messages", base::ListValue());
                  convs->Append(std::move(fresh));
                  conv = &convs->back().GetDict();
                }

                // Busy guard: if a run for this conversation is already active,
                // skip this fire (same 409 semantics as the message handler).
                {
                  base::AutoLock l(ActiveRunsLock());
                  if (ActiveRuns().count(conv_id)) {
                    finish("skipped", conv_id);
                    return;
                  }
                }

                // Append the job's user message + persist before running, so the
                // conversation reflects the fire even if grok later fails.
                base::ListValue* msgs = conv->FindList("messages");
                if (!msgs) {
                  conv->Set("messages", base::ListValue());
                  msgs = conv->FindList("messages");
                }
                base::DictValue user_msg;
                user_msg.Set("role", "user");
                user_msg.Set("content", message);
                msgs->Append(std::move(user_msg));
                TitleConversationFromFirstMessage(conv, conv_id, message);
                std::string session_id;
                if (const std::string* sid = conv->FindString("session_id"))
                  session_id = *sid;
                SaveSessions(data);

                Scheduler::Get()->NotifyRunStarted(job_id, conv_id);

                // Launch grok with a real PID so POST /api/conversations/{id}/stop
                // can terminate scheduled runs mid-flight.
                std::string resolved_model =
                    ResolveModel(model.empty() ? nullptr : &model);
                base::DictValue result;
                if (cli_providers::IsCliModel(resolved_model)) {
                  const std::string full_prompt =
                      ScheduledBrowserRules(job_id, job_label) + "\n\n" +
                      message;
                  result = RunCliProviderBlockingWithCancel(
                      resolved_model, full_prompt, session_id, base::FilePath(),
                      conv_id, "schedule:" + job_id);
                } else {
                  std::map<std::string, std::string> child_env;
                  child_env["XPLORER_AGENT_ID"] = "schedule:" + job_id;
                  child_env["XPLORER_TASK_ID"] = job_id;
                  base::CommandLine cmd = BuildGrokChatCommand(
                      message, session_id, resolved_model, false,
                      ScheduledBrowserRules(job_id, job_label));
#if BUILDFLAG(IS_WIN)
                  cmd = MaybeWrapForWindowsShell(cmd);
#endif
                  result = RunGrokCommandWithCancel(cmd, conv_id, child_env);
                }

                if (const std::string* err = result.FindString("error")) {
                  if (result.FindBool("cancelled").value_or(false)) {
                    finish("cancelled", conv_id);
                    return;
                  }
                  SaveChatAssistantReply(
                      conv_id, std::string("Scheduled run failed: ") + *err,
                      session_id);
                  finish("failed", conv_id);
                  return;
                }

                const std::string* new_sid = result.FindString("sessionId");
                const std::string* text = result.FindString("text");
                SaveChatAssistantReply(conv_id, text ? *text : std::string(),
                                       new_sid ? *new_sid : std::string());
                finish("ok", conv_id);
              },
              job_id, job_label, message, model, target_conv_id,
              max_concurrent_tabs, std::move(on_done)));
}

// Headless app-build dispatch for the scheduler. Mirrors DispatchScheduledRun
// (auto-create/locate conversation -> busy guard -> append user msg -> register
// run -> blocking run -> persist reply), but builds the app-build command with
// kAppBuildRules + --cwd instead of a plain chat run. The model defaults via
// ResolveAppBuildModel (matching POST /apps/{id}/build/stream) so an unset model
// still builds. Fired by Scheduler::FireJob when job.cwd is set.
void DispatchScheduledAppBuild(
    const std::string& job_id,
    const std::string& job_label,
    const std::string& message,
    const std::string& model,
    const std::string& cwd,
    const std::string& target_conv_id,
    base::OnceCallback<void(const std::string& status,
                            const std::string& conv_id)> on_done) {
  base::ThreadPool::CreateSequencedTaskRunner(
      {base::MayBlock(), base::TaskPriority::USER_VISIBLE,
       base::TaskShutdownBehavior::CONTINUE_ON_SHUTDOWN})
      ->PostTask(
          FROM_HERE,
          base::BindOnce(
              [](std::string job_id, std::string job_label, std::string message,
                 std::string model, std::string cwd, std::string conv_id,
                 base::OnceCallback<void(const std::string&,
                                         const std::string&)>
                     on_done) {
                auto finish = [&](const std::string& status,
                                  const std::string& cid) {
                  if (on_done)
                    std::move(on_done).Run(status, cid);
                };

                base::DictValue data = LoadSessions();
                base::ListValue* convs = data.FindList("conversations");
                if (!convs) {
                  data.Set("conversations", base::ListValue());
                  convs = data.FindList("conversations");
                }

                // Locate the target conversation; auto-create one if the job
                // has no target_conv_id (mirrors POST /api/conversations).
                base::DictValue* conv = nullptr;
                if (!conv_id.empty()) {
                  for (auto& v : *convs) {
                    if (!v.is_dict())
                      continue;
                    const std::string* cid = v.GetDict().FindString("id");
                    if (cid && *cid == conv_id) {
                      conv = &v.GetDict();
                      break;
                    }
                  }
                }
                if (!conv) {
                  base::DictValue fresh;
                  conv_id = base::HexEncode(base::RandBytesAsVector(8));
                  fresh.Set("id", conv_id);
                  fresh.Set("title",
                            message.substr(0, std::min<size_t>(48,
                                                               message.size())));
                  fresh.Set("session_id", base::Value());
                  fresh.Set("messages", base::ListValue());
                  convs->Append(std::move(fresh));
                  conv = &convs->back().GetDict();
                }

                // Busy guard: if a run for this conversation is already active,
                // skip this fire (same 409 semantics as the message handler).
                {
                  base::AutoLock l(ActiveRunsLock());
                  if (ActiveRuns().count(conv_id)) {
                    finish("skipped", conv_id);
                    return;
                  }
                }

                // Append the job's user message + persist before running, so the
                // conversation reflects the fire even if grok later fails.
                base::ListValue* msgs = conv->FindList("messages");
                if (!msgs) {
                  conv->Set("messages", base::ListValue());
                  msgs = conv->FindList("messages");
                }
                base::DictValue user_msg;
                user_msg.Set("role", "user");
                user_msg.Set("content", message);
                msgs->Append(std::move(user_msg));
                TitleConversationFromFirstMessage(conv, conv_id, message);
                std::string session_id;
                if (const std::string* sid = conv->FindString("session_id"))
                  session_id = *sid;
                SaveSessions(data);

                Scheduler::Get()->NotifyRunStarted(job_id, conv_id);

                std::string resolved_model =
                    ResolveAppBuildModel(model.empty() ? nullptr : &model);
                base::DictValue result;
                if (cli_providers::IsCliModel(resolved_model)) {
                  const std::string full_prompt =
                      std::string(kAppBuildRules) + "\n\n" + message;
                  result = RunCliProviderBlockingWithCancel(
                      resolved_model, full_prompt, session_id,
                      base::FilePath::FromUTF8Unsafe(cwd), conv_id,
                      "schedule:" + job_id);
                } else {
                  std::map<std::string, std::string> child_env;
                  child_env["XPLORER_AGENT_ID"] = "schedule:" + job_id;
                  child_env["XPLORER_TASK_ID"] = job_id;
                  base::CommandLine cmd = BuildGrokAgentCommand(
                      message, /*session_id=*/std::string(), resolved_model,
                      /*streaming=*/false, base::FilePath::FromUTF8Unsafe(cwd),
                      kAppBuildRules);
#if BUILDFLAG(IS_WIN)
                  cmd = MaybeWrapForWindowsShell(cmd);
#endif
                  result = RunGrokCommandWithCancel(cmd, conv_id, child_env);
                }

                if (const std::string* err = result.FindString("error")) {
                  if (result.FindBool("cancelled").value_or(false)) {
                    finish("cancelled", conv_id);
                    return;
                  }
                  SaveChatAssistantReply(
                      conv_id, std::string("Scheduled build failed: ") + *err,
                      session_id);
                  finish("failed", conv_id);
                  return;
                }

                const std::string* new_sid = result.FindString("sessionId");
                const std::string* text = result.FindString("text");
                SaveChatAssistantReply(conv_id, text ? *text : std::string(),
                                       new_sid ? *new_sid : std::string());
                finish("ok", conv_id);
              },
              job_id, job_label, message, model, cwd, target_conv_id,
              std::move(on_done)));
}

bool ExtractSearchImage(const base::DictValue* body, SearchImageInput* out) {
  if (!body || !out)
    return false;
  const std::string* image = body->FindString("image");
  if (!image || image->empty())
    return false;
  if (image->size() > 2 * 1024 * 1024) {
    return false;
  }
  out->data = *image;
  if (const std::string* mime = body->FindString("image_mime");
      mime && !mime->empty()) {
    out->mime = *mime;
  }
  return true;
}

bool SearchRequestValid(const base::DictValue* body) {
  if (!body)
    return false;
  const std::string* query = body->FindString("query");
  if (query && !query->empty())
    return true;
  SearchImageInput image;
  return ExtractSearchImage(body, &image);
}

void ReplyJsonOnIO(net::HttpServer* server,
                   scoped_refptr<base::SingleThreadTaskRunner> io_task_runner,
                   int connection_id,
                   base::DictValue dict) {
  std::string json;
  base::JSONWriter::Write(dict, &json);
  io_task_runner->PostTask(
      FROM_HERE,
      base::BindOnce(
          [](net::HttpServer* s, int cid, std::string body) {
            SendBytes(s, cid, net::HTTP_OK, std::move(body),
                      "application/json");
          },
          server, connection_id, std::move(json)));
}

void RunAsync(net::HttpServer* server,
              int connection_id,
              base::OnceCallback<base::DictValue()> work) {
  base::ThreadPool::CreateSequencedTaskRunner(
      {base::MayBlock(), base::TaskPriority::USER_VISIBLE,
       base::TaskShutdownBehavior::CONTINUE_ON_SHUTDOWN})
      ->PostTaskAndReplyWithResult(
          FROM_HERE, std::move(work),
          base::BindOnce(
              [](net::HttpServer* s, int cid, base::DictValue result) {
                if (result.FindString("error")) {
                  SendJsonOnIO(s, cid, net::HTTP_INTERNAL_SERVER_ERROR,
                               std::move(result));
                } else {
                  SendJsonOnIO(s, cid, net::HTTP_OK, std::move(result));
                }
              },
              server, connection_id));
}

base::DictValue LoadCompanionSessions() {
  return LoadSessions();
}

void SaveCompanionSessions(const base::DictValue& data) {
  SaveSessions(data);
}

std::string ResolveConfiguredModel(const std::string* model_override) {
  return ResolveModel(model_override);
}

std::string ResolveAppBuildModel(const std::string* model_override) {
  if (model_override && !model_override->empty())
    return *model_override;
  // If the user configured a Local AI CLI (e.g. Google Antigravity or Claude
  // Code) as their default chat model, honor it for app builds too instead of
  // forcing the grok CLI.
  const std::string configured = GetConfiguredModel();
  if (cli_providers::IsCliModel(configured))
    return configured;
  // Let the grok CLI pick its default. "grok-build" is not in its model list
  // any more, and chat model names (sign-in proxy) don't exist in the CLI.
  return std::string();
}

bool IsConversationRunActive(const std::string& conv_id) {
  return IsActiveRun(conv_id);
}

bool GrokNative::TryHandleRequest(
    int connection_id,
    const net::HttpServerRequestInfo& info,
    net::HttpServer* server,
    int gateway_port,
    scoped_refptr<base::SingleThreadTaskRunner> io_task_runner) {
  const std::string path = PathOnly(info.path);

  if (TryHandleAppRunRequest(connection_id, info, server, gateway_port))
    return true;

  if (TryHandleAppsRequest(connection_id, info, server, gateway_port,
                           io_task_runner)) {
    return true;
  }

  if (info.method == "OPTIONS") {
    net::HttpServerResponseInfo resp(net::HTTP_NO_CONTENT);
    resp.AddHeader("Access-Control-Allow-Origin", "*");
    resp.AddHeader("Access-Control-Allow-Methods", "GET, POST, DELETE, OPTIONS");
    resp.AddHeader("Access-Control-Allow-Headers", "Content-Type");
    server->SendResponse(connection_id, resp, TRAFFIC_ANNOTATION_FOR_TESTS);
    return true;
  }

  if (info.method == "GET" && path == "/favicon.ico") {
    if (ServeUiFile(server, connection_id, "favicon.ico"))
      return true;
    net::HttpServerResponseInfo resp(net::HTTP_NO_CONTENT);
    server->SendResponse(connection_id, resp, TRAFFIC_ANNOTATION_FOR_TESTS);
    return true;
  }

  // Static assets before /search page route (not app runtime files).
  if (info.method == "GET" && !base::StartsWith(path, "/run/") &&
      (base::EndsWith(path, ".css") || base::EndsWith(path, ".js") ||
       base::EndsWith(path, ".ico") || base::EndsWith(path, ".png") ||
       base::EndsWith(path, ".svg") || base::EndsWith(path, ".jpg") ||
       base::EndsWith(path, ".jpeg") || base::EndsWith(path, ".webp"))) {
    return ServeUiFile(server, connection_id, path.substr(path.rfind('/') + 1));
  }

  // Canonical shared toolbar markup — single source for the companion pages
  // and the native overlay bar (grok_web_bar.cc fetches this).
  if (info.method == "GET" &&
      (path == "/toolbar.html" || path == "/partials/toolbar")) {
    return ServeUiFile(server, connection_id, "toolbar.html");
  }

  if (info.method == "GET" && (path == "/" || path == "/index.html")) {
    if (WantsHtml(info))
      return ServeUiFile(server, connection_id, "index.html");
    return false;  // Agent discovery JSON handled by AgentGateway.
  }

  // Default-search handoff: the omnibox (Grok is the default engine) and the
  // AI "Grok" button hit GET /omnibox?q=<query>; store the query as a pending
  // grok-web prompt and 302 to grok.com, where the injector auto-submits it.
  if (info.method == "GET" &&
      (path == "/omnibox" ||
       base::StartsWith(path, "/omnibox?", base::CompareCase::SENSITIVE))) {
    std::string raw_q;
    const std::string& full = info.path;
    auto qpos = full.find('?');
    if (qpos != std::string::npos) {
      for (const auto& pair : base::SplitString(
               full.substr(qpos + 1), "&", base::TRIM_WHITESPACE,
               base::SPLIT_WANT_NONEMPTY)) {
        if (base::StartsWith(pair, "q=", base::CompareCase::SENSITIVE)) {
          raw_q = pair.substr(2);
          break;
        }
      }
    }
    const std::string query = base::UnescapeURLComponent(
        raw_q, base::UnescapeRule::REPLACE_PLUS_WITH_SPACE |
                   base::UnescapeRule::SPACES |
                   base::UnescapeRule::PATH_SEPARATORS |
                   base::UnescapeRule::URL_SPECIAL_CHARS_EXCEPT_PATH_SEPARATORS);
    if (query.empty()) {
      net::HttpServerResponseInfo resp(net::HTTP_FOUND);
      resp.SetBody("", "text/plain");
      resp.AddHeader("Location", "https://grok.com/");
      resp.AddHeader("Cache-Control", "no-store");
      resp.AddHeader("Connection", "close");
      server->SendResponse(connection_id, resp, TRAFFIC_ANNOTATION_FOR_TESTS);
      return true;
    }
    content::GetUIThreadTaskRunner({})->PostTask(
        FROM_HERE,
        base::BindOnce(
            [](net::HttpServer* srv,
               scoped_refptr<base::SingleThreadTaskRunner> io, int cid,
               std::string q) {
              BrowserApi::ResolveDefaultSearchUrl(
                  q,
                  base::BindOnce(
                      [](net::HttpServer* srv,
                         scoped_refptr<base::SingleThreadTaskRunner> io,
                         int cid, std::string fallback_q,
                         base::DictValue res) {
                        const std::string* url = res.FindString("url");
                        std::string dest =
                            (url && !url->empty())
                                ? *url
                                : ("https://grok.com/?q=" +
                                   base::EscapeQueryParamValue(fallback_q,
                                                               true));
                        io->PostTask(
                            FROM_HERE,
                            base::BindOnce(
                                [](net::HttpServer* s, int id,
                                   std::string loc) {
                                  net::HttpServerResponseInfo resp(
                                      net::HTTP_FOUND);
                                  resp.SetBody("", "text/plain");
                                  resp.AddHeader("Location", loc);
                                  resp.AddHeader("Cache-Control", "no-store");
                                  resp.AddHeader("Connection", "close");
                                  s->SendResponse(id, resp,
                                                  TRAFFIC_ANNOTATION_FOR_TESTS);
                                },
                                srv, cid, std::move(dest)));
                      },
                      srv, io, cid, q));
            },
            server, io_task_runner, connection_id, query));
    return true;
  }

  if (info.method == "GET" && (path == "/search" || path == "/search/")) {
    return ServeUiFile(server, connection_id, "search.html");
  }


  if (info.method == "GET" && (path == "/welcome" || path == "/welcome/")) {
    return ServeUiFile(server, connection_id, "welcome.html");
  }

  if (info.method == "GET" && (path == "/settings" || path == "/settings/")) {
    return ServeUiFile(server, connection_id, "settings.html");
  }

  // Scheduled-tasks management view. schedules.css / schedules.js are served
  // automatically by the static-asset handler above (by basename), like
  // settings.css/.js. The ?id=<job> query param is read client-side.
  if (info.method == "GET" &&
      (path == "/schedules" || path == "/schedules/")) {
    return ServeUiFile(server, connection_id, "schedules.html");
  }

  if (info.method == "GET" &&
      (path == "/apps" || path == "/apps/" || path == "/apps/new" ||
       path == "/apps/new/")) {
    return ServeUiFile(server, connection_id, "apps.html");
  }

  if (info.method == "GET" && (path == "/app" || path == "/app/")) {
    return ServeUiFile(server, connection_id, "app.html");
  }

  if (info.method == "GET" && (path == "/logs" || path == "/logs/")) {
    return ServeUiFile(server, connection_id, "logs.html");
  }

  if (info.method == "GET" &&
      (path == "/switch-home" || base::StartsWith(path, "/switch-home?"))) {
    const std::map<std::string, std::string> params = QueryParams(info.path);
    auto it = params.find("mode");
    std::string mode = kSearchHomeBuild;
    if (it != params.end()) {
      if (it->second == kSearchHomeWeb)
        mode = kSearchHomeWeb;
      else if (it->second == kSearchHomeWiki)
        mode = kSearchHomeWiki;
    }
    SetSearchHomeMode(mode);
    std::string dest;
    if (mode == kSearchHomeWeb)
      dest = base::StringPrintf("http://127.0.0.1:%d/search", gateway_port);
    else if (mode == kSearchHomeWiki)
      dest = kGrokWikiHomeURL;
    else
      dest = base::StringPrintf("http://127.0.0.1:%d/", gateway_port);
    auto qit = params.find("q");
    if (qit != params.end() && !qit->second.empty()) {
      dest += (dest.find('?') == std::string::npos ? "?" : "&");
      dest += "q=" + qit->second;
    }
    auto mit = params.find("m");
    if (mit != params.end() && !mit->second.empty()) {
      dest += (dest.find('?') == std::string::npos ? "?" : "&");
      dest += "mode=" + mit->second;
    }
    net::HttpServerResponseInfo resp(net::HTTP_FOUND);
    resp.SetBody("", "text/plain");
    resp.AddHeader("Location", dest);
    resp.AddHeader("Cache-Control", "no-store");
    resp.AddHeader("Connection", "close");
    server->SendResponse(connection_id, resp, TRAFFIC_ANNOTATION_FOR_TESTS);
    return true;
  }

  if (info.method == "GET" && path == "/api/status") {
    const std::string model = GetConfiguredModel();
    base::DictValue d;
    d.Set("ok", true);
    d.Set("native", true);
    d.Set("port", gateway_port);
    d.Set("grok", ResolveGrokBinary().AsUTF8Unsafe());
    d.Set("model", model);
    d.Set("model_label", ModelDisplayName(model));
    d.Set("models", ListChatModels());
    SendJson(server, connection_id, net::HTTP_OK, std::move(d));
    return true;
  }

  if (info.method == "GET" && path == "/api/pending-image") {
    // One-shot: a native region drag-select (GrokImageSearchForTab) wrote a
    // base64 PNG here; return it and clear it so the sidebar runs vision on the
    // selected region instead of the whole tab.
    base::DictValue d;
    base::FilePath f =
        xplorer_paths::DataDir().AppendASCII("pending_image.b64");
    std::string b64;
    if (base::PathExists(f) && base::ReadFileToString(f, &b64) && !b64.empty()) {
      d.Set("image", b64);
      d.Set("mime_type", "image/png");
      base::DeleteFile(f);
    } else {
      d.Set("image", base::Value());
    }
    SendJson(server, connection_id, net::HTTP_OK, std::move(d));
    return true;
  }

  // Grok Build install check — run off the gateway IO thread so slow binary
  // probes never stall other HTTP requests.
  if (info.method == "GET" && path == "/api/grok/status") {
    base::ThreadPool::CreateSequencedTaskRunner(
        {base::MayBlock(), base::TaskPriority::USER_VISIBLE,
         base::TaskShutdownBehavior::CONTINUE_ON_SHUTDOWN})
        ->PostTask(FROM_HERE,
                   base::BindOnce(
                       [](net::HttpServer* srv,
                          scoped_refptr<base::SingleThreadTaskRunner> io,
                          int cid) {
                         ReplyJsonOnIO(srv, io, cid, GetGrokInstallStatus());
                       },
                       server, io_task_runner, connection_id));
    return true;
  }

  // Claude through Anthropic's ant CLI — run blocking login/code/logout off
  // the gateway IO thread so they never freeze the gateway.
  if (info.method == "GET" && path == "/api/claude/status") {
    SendJson(server, connection_id, net::HTTP_OK, ClaudeStatusDict());
    return true;
  }
  if (info.method == "POST" && path == "/api/claude/login") {
    base::ThreadPool::CreateSequencedTaskRunner(
        {base::MayBlock(), base::TaskPriority::USER_VISIBLE,
         base::TaskShutdownBehavior::CONTINUE_ON_SHUTDOWN})
        ->PostTask(FROM_HERE,
                   base::BindOnce(
                       [](net::HttpServer* srv,
                          scoped_refptr<base::SingleThreadTaskRunner> io,
                          int cid) {
                         ReplyJsonOnIO(srv, io, cid, StartClaudeLogin());
                       },
                       server, io_task_runner, connection_id));
    return true;
  }
  if (info.method == "POST" && path == "/api/claude/code") {
    auto body = base::JSONReader::ReadDict(info.data, base::JSON_PARSE_RFC);
    const std::string* code = body ? body->FindString("code") : nullptr;
    std::string code_str = code ? *code : std::string();
    base::ThreadPool::CreateSequencedTaskRunner(
        {base::MayBlock(), base::TaskPriority::USER_VISIBLE,
         base::TaskShutdownBehavior::CONTINUE_ON_SHUTDOWN})
        ->PostTask(FROM_HERE,
                   base::BindOnce(
                       [](net::HttpServer* srv,
                          scoped_refptr<base::SingleThreadTaskRunner> io,
                          int cid, std::string c) {
                         ReplyJsonOnIO(srv, io, cid, SubmitClaudeCode(c));
                       },
                       server, io_task_runner, connection_id,
                       std::move(code_str)));
    return true;
  }
  if (info.method == "POST" && path == "/api/claude/logout") {
    base::ThreadPool::CreateSequencedTaskRunner(
        {base::MayBlock(), base::TaskPriority::USER_VISIBLE,
         base::TaskShutdownBehavior::CONTINUE_ON_SHUTDOWN})
        ->PostTask(FROM_HERE,
                   base::BindOnce(
                       [](net::HttpServer* srv,
                          scoped_refptr<base::SingleThreadTaskRunner> io,
                          int cid) {
                         ReplyJsonOnIO(srv, io, cid, SignOutClaude());
                       },
                       server, io_task_runner, connection_id));
    return true;
  }

  // Pluggable local AI CLI providers (Claude Code, Google Antigravity, Grok
  // Build CLI, OpenAI Codex, Gemini CLI, Ollama, and custom user CLIs).
  if (info.method == "GET" && path == "/api/cli-providers") {
    const auto qparams = QueryParams(info.path);
    const bool refresh =
        qparams.count("refresh") && qparams.at("refresh") == "1";
    base::ThreadPool::CreateSequencedTaskRunner(
        {base::MayBlock(), base::TaskPriority::USER_VISIBLE,
         base::TaskShutdownBehavior::CONTINUE_ON_SHUTDOWN})
        ->PostTask(FROM_HERE,
                   base::BindOnce(
                       [](net::HttpServer* srv,
                          scoped_refptr<base::SingleThreadTaskRunner> io,
                          int cid, bool force_refresh) {
                         if (force_refresh) {
                           cli_providers::InvalidateAllModelCaches();
                           InvalidateGrokModelCache();
                         }
                         ReplyJsonOnIO(srv, io, cid,
                                       cli_providers::ListProvidersDict());
                       },
                       server, io_task_runner, connection_id, refresh));
    return true;
  }
  if (info.method == "POST" && path == "/api/cli-providers") {
    auto body = base::JSONReader::ReadDict(info.data, base::JSON_PARSE_RFC);
    if (!body) {
      base::DictValue err;
      err.Set("error", "invalid json body");
      SendJson(server, connection_id, net::HTTP_BAD_REQUEST, std::move(err));
      return true;
    }
    base::ThreadPool::CreateSequencedTaskRunner(
        {base::MayBlock(), base::TaskPriority::USER_VISIBLE,
         base::TaskShutdownBehavior::CONTINUE_ON_SHUTDOWN})
        ->PostTask(FROM_HERE,
                   base::BindOnce(
                       [](net::HttpServer* srv,
                          scoped_refptr<base::SingleThreadTaskRunner> io,
                          int cid, base::DictValue req) {
                         ReplyJsonOnIO(
                             srv, io, cid,
                             cli_providers::UpsertProviderFromDict(req));
                       },
                       server, io_task_runner, connection_id,
                       std::move(*body)));
    return true;
  }
  if (info.method == "POST" && base::StartsWith(path, "/api/cli-providers/") &&
      base::EndsWith(path, "/test")) {
    const std::string prefix = "/api/cli-providers/";
    const std::string suffix = "/test";
    std::string id =
        path.substr(prefix.size(), path.size() - prefix.size() - suffix.size());
    base::ThreadPool::CreateSequencedTaskRunner(
        {base::MayBlock(), base::TaskPriority::USER_VISIBLE,
         base::TaskShutdownBehavior::CONTINUE_ON_SHUTDOWN})
        ->PostTask(FROM_HERE,
                   base::BindOnce(
                       [](net::HttpServer* srv,
                          scoped_refptr<base::SingleThreadTaskRunner> io,
                          int cid, std::string provider_id) {
                         ReplyJsonOnIO(
                             srv, io, cid,
                             cli_providers::TestProvider(provider_id));
                       },
                       server, io_task_runner, connection_id, std::move(id)));
    return true;
  }
  if (info.method == "DELETE" &&
      base::StartsWith(path, "/api/cli-providers/")) {
    const std::string prefix = "/api/cli-providers/";
    std::string id = path.substr(prefix.size());
    base::ThreadPool::CreateSequencedTaskRunner(
        {base::MayBlock(), base::TaskPriority::USER_VISIBLE,
         base::TaskShutdownBehavior::CONTINUE_ON_SHUTDOWN})
        ->PostTask(FROM_HERE,
                   base::BindOnce(
                       [](net::HttpServer* srv,
                          scoped_refptr<base::SingleThreadTaskRunner> io,
                          int cid, std::string provider_id) {
                         ReplyJsonOnIO(
                             srv, io, cid,
                             cli_providers::RemoveCustomProvider(provider_id));
                       },
                       server, io_task_runner, connection_id, std::move(id)));
    return true;
  }

  if (info.method == "POST" && path == "/api/grok/login") {
    bool open_tab = true;
    if (auto body = base::JSONReader::ReadDict(info.data, base::JSON_PARSE_RFC)) {
      if (std::optional<bool> open = body->FindBool("open_tab"))
        open_tab = *open;
    }
    SendJson(server, connection_id, net::HTTP_OK, StartGrokLoginOAuth(open_tab));
    return true;
  }
  if (info.method == "GET" && path == "/api/grok/login") {
    SendJson(server, connection_id, net::HTTP_OK, GrokLoginStatusDict());
    return true;
  }

  if (info.method == "POST" && path == "/api/grok/logout") {
    SendJson(server, connection_id, net::HTTP_OK, SignOutGrokOAuth());
    return true;
  }

  // First-run import. Detection and the importer host are UI-thread only.
  if (info.method == "GET" && path == "/api/import/browsers") {
    content::GetUIThreadTaskRunner({})->PostTask(
        FROM_HERE,
        base::BindOnce(
            [](net::HttpServer* srv,
               scoped_refptr<base::SingleThreadTaskRunner> io, int cid) {
              xplorer::DetectImportBrowsers(base::BindOnce(
                  [](net::HttpServer* srv,
                     scoped_refptr<base::SingleThreadTaskRunner> io, int cid,
                     base::ListValue browsers) {
                    base::DictValue d;
                    d.Set("ok", true);
                    d.Set("browsers", std::move(browsers));
                    ReplyJsonOnIO(srv, io, cid, std::move(d));
                  },
                  srv, io, cid));
            },
            server, io_task_runner, connection_id));
    return true;
  }
  if (info.method == "GET" && path == "/api/import/status") {
    content::GetUIThreadTaskRunner({})->PostTask(
        FROM_HERE,
        base::BindOnce(
            [](net::HttpServer* srv,
               scoped_refptr<base::SingleThreadTaskRunner> io, int cid) {
              ReplyJsonOnIO(srv, io, cid, xplorer::BrowserImportStatus());
            },
            server, io_task_runner, connection_id));
    return true;
  }
  if (info.method == "POST" && path == "/api/system/privacy") {
#if BUILDFLAG(IS_MAC)
    base::CommandLine open(base::FilePath("/usr/bin/open"));
    open.AppendArg(
        "x-apple.systempreferences:com.apple.preference.security?Privacy_AllFiles");
    base::LaunchProcess(open, base::LaunchOptions());
#endif
    base::DictValue d;
    d.Set("ok", true);
    SendJson(server, connection_id, net::HTTP_OK, std::move(d));
    return true;
  }
  if (info.method == "POST" && path == "/api/import") {
    auto body = base::JSONReader::ReadDict(info.data, base::JSON_PARSE_RFC);
    const int index = body ? body->FindInt("index").value_or(-1) : -1;
    const bool bookmarks =
        body ? body->FindBool("bookmarks").value_or(true) : true;
    const bool history = body ? body->FindBool("history").value_or(false) : false;
    const bool passwords =
        body ? body->FindBool("passwords").value_or(false) : false;
    const bool search =
        body ? body->FindBool("search").value_or(false) : false;
    content::GetUIThreadTaskRunner({})->PostTask(
        FROM_HERE,
        base::BindOnce(
            [](net::HttpServer* srv,
               scoped_refptr<base::SingleThreadTaskRunner> io, int cid,
               int index, bool bookmarks, bool history, bool passwords,
               bool search) {
              ReplyJsonOnIO(srv, io, cid,
                            xplorer::StartBrowserImport(
                                index, bookmarks, history, passwords, search));
            },
            server, io_task_runner, connection_id, index, bookmarks, history,
            passwords, search));
    return true;
  }
  if (info.method == "GET" && path == "/api/default-browser") {
    content::GetUIThreadTaskRunner({})->PostTask(
        FROM_HERE,
        base::BindOnce(
            [](net::HttpServer* srv,
               scoped_refptr<base::SingleThreadTaskRunner> io, int cid) {
              xplorer::CheckDefaultBrowser(base::BindOnce(
                  [](net::HttpServer* srv,
                     scoped_refptr<base::SingleThreadTaskRunner> io, int cid,
                     bool is_default, const std::string& state) {
                    base::DictValue d;
                    d.Set("ok", true);
                    d.Set("is_default", is_default);
                    d.Set("state", state);
                    ReplyJsonOnIO(srv, io, cid, std::move(d));
                  },
                  srv, io, cid));
            },
            server, io_task_runner, connection_id));
    return true;
  }
  if (info.method == "POST" && path == "/api/default-browser") {
    content::GetUIThreadTaskRunner({})->PostTask(
        FROM_HERE,
        base::BindOnce(
            [](net::HttpServer* srv,
               scoped_refptr<base::SingleThreadTaskRunner> io, int cid) {
              xplorer::SetDefaultBrowser(base::BindOnce(
                  [](net::HttpServer* srv,
                     scoped_refptr<base::SingleThreadTaskRunner> io, int cid,
                     bool is_default, const std::string& state) {
                    base::DictValue d;
                    d.Set("ok", is_default);
                    d.Set("is_default", is_default);
                    d.Set("state", state);
                    if (!is_default) {
                      d.Set("error",
                            "macOS needs you to confirm Xplor in the dialog "
                            "that just opened.");
                    }
                    ReplyJsonOnIO(srv, io, cid, std::move(d));
                  },
                  srv, io, cid));
            },
            server, io_task_runner, connection_id));
    return true;
  }

  // In-app updater (localhost UI, same as /api/status — no auth). The checker
  // runs the GitHub-releases poll on its own timer; these endpoints just expose
  // its state and drive the per-OS install. Apply()/Restart()/StatusDict() are
  // safe to call on this (the gateway IO) thread; they take the checker's lock
  // and hop to the UI thread internally where the work is UI-affine.
  if (info.method == "GET" && path == "/api/update/status") {
    SendJson(server, connection_id, net::HTTP_OK,
             UpdateChecker::Get()->StatusDict());
    return true;
  }
  if (info.method == "POST" && path == "/api/update/apply") {
    SendJson(server, connection_id, net::HTTP_OK,
             UpdateChecker::Get()->Apply());
    return true;
  }
  if (info.method == "POST" && path == "/api/update/restart") {
    SendJson(server, connection_id, net::HTTP_OK,
             UpdateChecker::Get()->Restart());
    return true;
  }

  // Update controls (companion Settings "Updates" pane). macOS routes to Sparkle
  // (main-thread-affine -> UI-thread hop); Win/Linux route to the GitHub-releases
  // UpdateChecker (IO-thread safe). The pane reads "supported" to decide whether
  // to render the controls.
  if (info.method == "GET" && path == "/api/update/controls") {
#if BUILDFLAG(IS_MAC)
    content::GetUIThreadTaskRunner({})->PostTask(
        FROM_HERE,
        base::BindOnce(
            [](net::HttpServer* srv,
               scoped_refptr<base::SingleThreadTaskRunner> io, int cid) {
              base::DictValue d;
              d.Set("supported", XplorerSparkleAvailable());
              d.Set("auto_check", XplorerSparkleAutoCheckEnabled());
              d.Set("current_version", XplorerSparkleCurrentVersion());
              d.Set("mechanism", "sparkle");
              ReplyJsonOnIO(srv, io, cid, std::move(d));
            },
            server, io_task_runner, connection_id));
#else
    base::DictValue d = UpdateChecker::Get()->StatusDict();
    if (const std::string* cur = d.FindString("current"))
      d.Set("current_version", *cur);
    d.Set("supported", true);
    d.Set("mechanism", "github");
    SendJson(server, connection_id, net::HTTP_OK, std::move(d));
#endif
    return true;
  }
  if (info.method == "POST" && path == "/api/update/controls/auto-check") {
    auto body = base::JSONReader::ReadDict(info.data, base::JSON_PARSE_RFC);
    const bool enabled = body ? body->FindBool("enabled").value_or(true) : true;
#if BUILDFLAG(IS_MAC)
    content::GetUIThreadTaskRunner({})->PostTask(
        FROM_HERE,
        base::BindOnce(
            [](net::HttpServer* srv,
               scoped_refptr<base::SingleThreadTaskRunner> io, int cid,
               bool enabled) {
              XplorerSparkleSetAutoCheck(enabled);
              base::DictValue d;
              d.Set("ok", true);
              d.Set("auto_check", XplorerSparkleAutoCheckEnabled());
              ReplyJsonOnIO(srv, io, cid, std::move(d));
            },
            server, io_task_runner, connection_id, enabled));
#else
    UpdateChecker::Get()->SetAutoCheck(enabled);
    base::DictValue d;
    d.Set("ok", true);
    d.Set("auto_check", UpdateChecker::Get()->AutoCheckEnabled());
    SendJson(server, connection_id, net::HTTP_OK, std::move(d));
#endif
    return true;
  }
  if (info.method == "POST" && path == "/api/update/controls/check") {
#if BUILDFLAG(IS_MAC)
    content::GetUIThreadTaskRunner({})->PostTask(
        FROM_HERE,
        base::BindOnce(
            [](net::HttpServer* srv,
               scoped_refptr<base::SingleThreadTaskRunner> io, int cid) {
              XplorerSparkleCheckNow();
              base::DictValue d;
              d.Set("ok", true);
              ReplyJsonOnIO(srv, io, cid, std::move(d));
            },
            server, io_task_runner, connection_id));
#else
    UpdateChecker::Get()->CheckNow();
    base::DictValue d;
    d.Set("ok", true);
    SendJson(server, connection_id, net::HTTP_OK, std::move(d));
#endif
    return true;
  }

  if (info.method == "GET" && path == "/api/logs") {
    const std::map<std::string, std::string> params = QueryParams(info.path);
    std::string source_filter;
    std::string app_filter;
    size_t limit = 0;  // 0 = no cap (ring already bounded)
    if (auto it = params.find("source"); it != params.end())
      source_filter = it->second;
    if (auto it = params.find("app"); it != params.end())
      app_filter = it->second;
    if (auto it = params.find("limit"); it != params.end()) {
      int parsed = 0;
      if (base::StringToInt(it->second, &parsed) && parsed > 0)
        limit = static_cast<size_t>(parsed);
    }
    base::DictValue d;
    d.Set("ok", true);
    d.Set("events", SnapshotGatewayLogs(source_filter, app_filter, limit));
    SendJson(server, connection_id, net::HTTP_OK, std::move(d));
    return true;
  }

  // One-shot native tab organization (no MCP / grok agent loop).
  if (info.method == "POST" &&
      (path == "/api/browser/organize-tabs" ||
       path == "/browser/organize-tabs")) {
    content::GetUIThreadTaskRunner({})->PostTask(
        FROM_HERE,
        base::BindOnce(
            [](net::HttpServer* srv,
               scoped_refptr<base::SingleThreadTaskRunner> io, int cid) {
              BrowserApi::OrganizeTabs(base::BindOnce(
                  [](net::HttpServer* srv,
                     scoped_refptr<base::SingleThreadTaskRunner> io, int cid,
                     base::DictValue result) {
                    ReplyJsonOnIO(srv, io, cid, std::move(result));
                  },
                  srv, io, cid));
            },
            server, io_task_runner, connection_id));
    return true;
  }

  // Unified search engine API backed by Chromium's TemplateURLService so
  // Omnibox, chrome://settings/searchEngines, Xplor /settings, and /search
  // New Tab all stay 100% in sync.
  if (info.method == "GET" && path == "/api/search-engines") {
    content::GetUIThreadTaskRunner({})->PostTask(
        FROM_HERE,
        base::BindOnce(
            [](net::HttpServer* srv,
               scoped_refptr<base::SingleThreadTaskRunner> io, int cid) {
              BrowserApi::ListSearchEngines(base::BindOnce(
                  [](net::HttpServer* srv,
                     scoped_refptr<base::SingleThreadTaskRunner> io, int cid,
                     base::DictValue result) {
                    ReplyJsonOnIO(srv, io, cid, std::move(result));
                  },
                  srv, io, cid));
            },
            server, io_task_runner, connection_id));
    return true;
  }
  if (info.method == "POST" && path == "/api/search-engines/default") {
    auto body = base::JSONReader::ReadDict(info.data, base::JSON_PARSE_RFC);
    const std::string* id = body ? body->FindString("id") : nullptr;
    const std::string* kw = body ? body->FindString("keyword") : nullptr;
    std::string target = id && !id->empty() ? *id : (kw ? *kw : std::string());
    content::GetUIThreadTaskRunner({})->PostTask(
        FROM_HERE,
        base::BindOnce(
            [](net::HttpServer* srv,
               scoped_refptr<base::SingleThreadTaskRunner> io, int cid,
               std::string target) {
              BrowserApi::SetDefaultSearchEngine(
                  target,
                  base::BindOnce(
                      [](net::HttpServer* srv,
                         scoped_refptr<base::SingleThreadTaskRunner> io,
                         int cid, base::DictValue result) {
                        ReplyJsonOnIO(srv, io, cid, std::move(result));
                      },
                      srv, io, cid));
            },
            server, io_task_runner, connection_id, std::move(target)));
    return true;
  }
  if (info.method == "POST" && path == "/api/search-engines/custom") {
    auto body = base::JSONReader::ReadDict(info.data, base::JSON_PARSE_RFC);
    std::string name =
        body && body->FindString("name") ? *body->FindString("name") : "";
    std::string kw =
        body && body->FindString("keyword") ? *body->FindString("keyword") : "";
    std::string url =
        body && body->FindString("url") ? *body->FindString("url") : "";
    bool make_def =
        body ? body->FindBool("make_default").value_or(true) : true;
    content::GetUIThreadTaskRunner({})->PostTask(
        FROM_HERE,
        base::BindOnce(
            [](net::HttpServer* srv,
               scoped_refptr<base::SingleThreadTaskRunner> io, int cid,
               std::string n, std::string k, std::string u, bool md) {
              BrowserApi::AddCustomSearchEngine(
                  n, k, u, md,
                  base::BindOnce(
                      [](net::HttpServer* srv,
                         scoped_refptr<base::SingleThreadTaskRunner> io,
                         int cid, base::DictValue result) {
                        ReplyJsonOnIO(srv, io, cid, std::move(result));
                      },
                      srv, io, cid));
            },
            server, io_task_runner, connection_id, std::move(name),
            std::move(kw), std::move(url), make_def));
    return true;
  }
  if (info.method == "DELETE" && path == "/api/search-engines/custom") {
    const auto qparams = QueryParams(info.path);
    std::string kw = qparams.count("keyword") ? qparams.at("keyword") : "";
    content::GetUIThreadTaskRunner({})->PostTask(
        FROM_HERE,
        base::BindOnce(
            [](net::HttpServer* srv,
               scoped_refptr<base::SingleThreadTaskRunner> io, int cid,
               std::string k) {
              BrowserApi::DeleteCustomSearchEngine(
                  k,
                  base::BindOnce(
                      [](net::HttpServer* srv,
                         scoped_refptr<base::SingleThreadTaskRunner> io,
                         int cid, base::DictValue result) {
                        ReplyJsonOnIO(srv, io, cid, std::move(result));
                      },
                      srv, io, cid));
            },
            server, io_task_runner, connection_id, std::move(kw)));
    return true;
  }
  if (info.method == "GET" && path == "/api/search/resolve") {
    const auto qparams = QueryParams(info.path);
    std::string q = qparams.count("q") ? qparams.at("q") : "";
    content::GetUIThreadTaskRunner({})->PostTask(
        FROM_HERE,
        base::BindOnce(
            [](net::HttpServer* srv,
               scoped_refptr<base::SingleThreadTaskRunner> io, int cid,
               std::string query) {
              BrowserApi::ResolveDefaultSearchUrl(
                  query,
                  base::BindOnce(
                      [](net::HttpServer* srv,
                         scoped_refptr<base::SingleThreadTaskRunner> io,
                         int cid, base::DictValue result) {
                        ReplyJsonOnIO(srv, io, cid, std::move(result));
                      },
                      srv, io, cid));
            },
            server, io_task_runner, connection_id, std::move(q)));
    return true;
  }

  // --- Arc-style Multi-Spaces API ------------------------------------------
  auto build_spaces_payload = []() -> base::DictValue {
    base::DictValue out;
    base::ListValue list;
    const std::string active = grok_companion::GetActiveSpaceId();
    for (const auto& s : grok_companion::GetSpaces()) {
      base::DictValue d;
      d.Set("id", s.id);
      d.Set("name", s.name);
      d.Set("color", s.color);
      d.Set("active", s.id == active);
      list.Append(std::move(d));
    }
    out.Set("spaces", std::move(list));
    out.Set("active_space_id", active);
    return out;
  };
  if (info.method == "GET" && path == "/api/spaces") {
    SendJson(server, connection_id, net::HTTP_OK, build_spaces_payload());
    return true;
  }
  if (info.method == "POST" && path == "/api/spaces") {
    auto body = base::JSONReader::ReadDict(info.data, base::JSON_PARSE_RFC);
    const std::string* id = body ? body->FindString("id") : nullptr;
    const std::string* name = body ? body->FindString("name") : nullptr;
    const std::string* color = body ? body->FindString("color") : nullptr;
    if (!name || name->empty()) {
      base::DictValue err;
      err.Set("error", "name required");
      SendJson(server, connection_id, net::HTTP_BAD_REQUEST, std::move(err));
      return true;
    }
    const std::string saved_id = grok_companion::UpsertSpace(
        id ? *id : std::string(), *name, color ? *color : std::string());
    if (saved_id.empty()) {
      base::DictValue err;
      err.Set("error", "maximum spaces limit reached (12)");
      SendJson(server, connection_id, net::HTTP_BAD_REQUEST, std::move(err));
      return true;
    }
    if (body && body->FindBool("activate").value_or(false)) {
      grok_companion::SetActiveSpace(saved_id);
    }
    base::DictValue out = build_spaces_payload();
    out.Set("ok", true);
    out.Set("id", saved_id);
    SendJson(server, connection_id, net::HTTP_OK, std::move(out));
    return true;
  }
  if (info.method == "POST" && path == "/api/spaces/active") {
    auto body = base::JSONReader::ReadDict(info.data, base::JSON_PARSE_RFC);
    const std::string* id = body ? body->FindString("id") : nullptr;
    if (!id || id->empty() || !grok_companion::SetActiveSpace(*id)) {
      base::DictValue err;
      err.Set("error", "space not found");
      SendJson(server, connection_id, net::HTTP_NOT_FOUND, std::move(err));
      return true;
    }
    base::DictValue out = build_spaces_payload();
    out.Set("ok", true);
    SendJson(server, connection_id, net::HTTP_OK, std::move(out));
    return true;
  }
  if (info.method == "DELETE" && path == "/api/spaces") {
    const auto qparams = QueryParams(info.path);
    std::string id = qparams.count("id") ? qparams.at("id") : "";
    if (id.empty() || !grok_companion::DeleteSpace(id)) {
      base::DictValue err;
      err.Set("error", "cannot delete space (not found or last remaining)");
      SendJson(server, connection_id, net::HTTP_BAD_REQUEST, std::move(err));
      return true;
    }
    base::DictValue out = build_spaces_payload();
    out.Set("ok", true);
    SendJson(server, connection_id, net::HTTP_OK, std::move(out));
    return true;
  }

  // --- Arc-style Auto-Archive & Archived Tabs API --------------------------
  if (info.method == "GET" && path == "/api/archive") {
    base::DictValue out;
    out.Set("auto_archive_hours", grok_companion::GetAutoArchiveHours());
    out.Set("items", grok_companion::GetArchivedTabs());
    SendJson(server, connection_id, net::HTTP_OK, std::move(out));
    return true;
  }
  if (info.method == "POST" && path == "/api/archive/settings") {
    auto body = base::JSONReader::ReadDict(info.data, base::JSON_PARSE_RFC);
    std::optional<int> hours =
        body ? body->FindInt("auto_archive_hours") : std::nullopt;
    if (!hours) {
      base::DictValue err;
      err.Set("error", "auto_archive_hours required");
      SendJson(server, connection_id, net::HTTP_BAD_REQUEST, std::move(err));
      return true;
    }
    grok_companion::SetAutoArchiveHours(*hours);
    base::DictValue out;
    out.Set("ok", true);
    out.Set("auto_archive_hours", grok_companion::GetAutoArchiveHours());
    SendJson(server, connection_id, net::HTTP_OK, std::move(out));
    return true;
  }
  if (info.method == "POST" && path == "/api/archive/restore") {
    auto body = base::JSONReader::ReadDict(info.data, base::JSON_PARSE_RFC);
    const std::string* id = body ? body->FindString("id") : nullptr;
    std::string url;
    if (!id || id->empty() || !grok_companion::RemoveArchivedTab(*id, &url)) {
      base::DictValue err;
      err.Set("error", "archived tab not found");
      SendJson(server, connection_id, net::HTTP_NOT_FOUND, std::move(err));
      return true;
    }
    if (!url.empty())
      OpenUrlInXplorTab(url);
    base::DictValue out;
    out.Set("ok", true);
    out.Set("url", url);
    out.Set("items", grok_companion::GetArchivedTabs());
    SendJson(server, connection_id, net::HTTP_OK, std::move(out));
    return true;
  }
  if (info.method == "DELETE" && path == "/api/archive") {
    const auto qparams = QueryParams(info.path);
    std::string id = qparams.count("id") ? qparams.at("id") : "";
    if (id.empty()) {
      grok_companion::ClearArchivedTabs();
    } else {
      grok_companion::RemoveArchivedTab(id);
    }
    base::DictValue out;
    out.Set("ok", true);
    out.Set("items", grok_companion::GetArchivedTabs());
    SendJson(server, connection_id, net::HTTP_OK, std::move(out));
    return true;
  }

  // Browser theme for companion UI (no auth — same as other native UI routes).
  if ((info.method == "GET" || info.method == "POST") &&
      (path == "/theme" || path == "/api/theme")) {
    if (info.method == "POST") {
      auto body = base::JSONReader::ReadDict(info.data, base::JSON_PARSE_RFC);
      const std::string* scheme =
          body ? body->FindString("color_scheme") : nullptr;
      content::GetUIThreadTaskRunner({})->PostTask(
          FROM_HERE,
          base::BindOnce(
              [](net::HttpServer* srv,
                 scoped_refptr<base::SingleThreadTaskRunner> io, int cid,
                 std::string scheme) {
                BrowserApi::SetTheme(
                    scheme.empty() ? "system" : scheme,
                    base::BindOnce(
                        [](net::HttpServer* srv,
                           scoped_refptr<base::SingleThreadTaskRunner> io,
                           int cid, base::DictValue result) {
                          ReplyJsonOnIO(srv, io, cid, std::move(result));
                        },
                        srv, io, cid));
              },
              server, io_task_runner, connection_id,
              scheme ? *scheme : std::string()));
      return true;
    }
    content::GetUIThreadTaskRunner({})->PostTask(
        FROM_HERE,
        base::BindOnce(
            [](net::HttpServer* srv,
               scoped_refptr<base::SingleThreadTaskRunner> io, int cid) {
              BrowserApi::GetTheme(base::BindOnce(
                  [](net::HttpServer* srv,
                     scoped_refptr<base::SingleThreadTaskRunner> io, int cid,
                     base::DictValue result) {
                    ReplyJsonOnIO(srv, io, cid, std::move(result));
                  },
                  srv, io, cid));
            },
            server, io_task_runner, connection_id));
    return true;
  }

  if (info.method == "GET" && path == "/api/models") {
    base::DictValue d;
    d.Set("models", ListChatModels());
    d.Set("model", GetConfiguredModel());
    SendJson(server, connection_id, net::HTTP_OK, std::move(d));
    return true;
  }

  if (info.method == "GET" && path == "/api/settings") {
    base::DictValue d = LoadSettings();
    if (!d.FindString("model"))
      d.Set("model", kDefaultModel);
    d.Set("model_label", ModelDisplayName(GetConfiguredModel()));
    d.Set("models", ListChatModels());
    d.Set("search_home", GetSearchHomeMode());
    d.Set("grok_web_url", "https://grok.com/");
    d.Set("grok_build_url",
          "http://127.0.0.1:" + base::NumberToString(gateway_port) +
              "/search");
    d.Set("grok_wiki_url", kGrokWikiHomeURL);
    d.Set("welcome_completed", grok_companion::HasCompletedWelcome());
    d.Set("onboarding_version", d.FindInt("onboarding_version").value_or(0));
    if (!d.FindList("pinned_apps"))
      d.Set("pinned_apps", base::ListValue());
    if (!d.FindString("theme_color"))
      d.Set("theme_color", "#7d8794");
    d.Set("product_name", grok_companion::kProductName);
    EnrichSettingsResponse(&d, gateway_port);
    SendJson(server, connection_id, net::HTTP_OK, std::move(d));
    return true;
  }

  if (info.method == "POST" && path == "/api/settings") {
    auto body = base::JSONReader::ReadDict(info.data, base::JSON_PARSE_RFC);
    if (!body) {
      base::DictValue err;
      err.Set("error", "invalid json");
      SendJson(server, connection_id, net::HTTP_BAD_REQUEST, std::move(err));
      return true;
    }
    const std::string* model = body->FindString("model");
    const std::string* search_model = body->FindString("search_model");
    const std::string* home = body->FindString("search_home");
    const base::ListValue* bookmarks = body->FindList("bookmarks");
    const base::ListValue* pinned_apps = body->FindList("pinned_apps");
    const std::string* theme_color = body->FindString("theme_color");
    std::optional<int> onboarding_version = body->FindInt("onboarding_version");
    std::optional<bool> welcome = body->FindBool("welcome_completed");
    std::optional<int> max_turns = body->FindInt("max_turns");
    const std::string* effort = body->FindString("effort");
    bool updated = false;
    // Validate model ids against the known list before persisting — these are
    // the global default chat/search models, so an unvalidated value (e.g. a
    // bogus or huge string) would corrupt live config for every new session.
    if ((model && !model->empty()) || (search_model && !search_model->empty())) {
      base::ListValue known = ListChatModels();
      auto is_known = [&known](const std::string& id) {
        if (cli_providers::IsCliModel(id)) {
          auto p = cli_providers::FindProvider(cli_providers::CliIdFromModel(id));
          return p && p->installed;
        }
        for (const base::Value& m : known) {
          const auto* md = m.GetIfDict();
          const std::string* mid = md ? md->FindString("id") : nullptr;
          if (mid && *mid == id)
            return true;
        }
        return false;
      };
      if (model && !model->empty() && !is_known(*model)) {
        base::DictValue err;
        err.Set("error", "unknown model id");
        SendJson(server, connection_id, net::HTTP_BAD_REQUEST, std::move(err));
        return true;
      }
      if (search_model && !search_model->empty() && !is_known(*search_model)) {
        base::DictValue err;
        err.Set("error", "unknown search_model id");
        SendJson(server, connection_id, net::HTTP_BAD_REQUEST, std::move(err));
        return true;
      }
    }
    if (model && !model->empty()) {
      SetConfiguredModel(*model);
      updated = true;
    }
    if (search_model && !search_model->empty()) {
      SetConfiguredSearchModel(*search_model);
      updated = true;
    }
    if (home && !home->empty()) {
      if (*home != kSearchHomeBuild && *home != kSearchHomeWeb &&
          *home != kSearchHomeWiki) {
        base::DictValue err;
        err.Set("error", "search_home must be 'build', 'web', or 'wiki'");
        SendJson(server, connection_id, net::HTTP_BAD_REQUEST, std::move(err));
        return true;
      }
      SetSearchHomeMode(*home);
      updated = true;
    }
    if (max_turns) {
      SetConfiguredMaxTurns(*max_turns);
      updated = true;
    }
    if (effort && !effort->empty()) {
      if (!IsValidEffort(*effort)) {
        base::DictValue err;
        err.Set("error", "effort must be low/medium/high/xhigh/max");
        SendJson(server, connection_id, net::HTTP_BAD_REQUEST, std::move(err));
        return true;
      }
      SetConfiguredEffort(*effort);
      updated = true;
    }
    bool onboarding_changed = false;
    if (theme_color && !theme_color->empty()) {
      if (!IsThemeHex(*theme_color)) {
        base::DictValue err;
        err.Set("error", "theme_color must be #RRGGBB");
        SendJson(server, connection_id, net::HTTP_BAD_REQUEST, std::move(err));
        return true;
      }
      base::DictValue settings = LoadSettings();
      settings.Set("theme_color", *theme_color);
      SaveSettings(settings);
      updated = true;
      onboarding_changed = true;
    }
    if (pinned_apps) {
      base::ListValue configs;
      int row = 0;
      for (const base::Value& entry : *pinned_apps) {
        if (row >= 12)
          break;
        const base::DictValue* d = entry.GetIfDict();
        if (!d)
          continue;
        const std::string* url = d->FindString("url");
        if (!url || !IsHttpUrl(*url) || !GURL(*url).is_valid())
          continue;
        const std::string* id = d->FindString("id");
        const std::string* label = d->FindString("label");
        if (label && label->size() > 40)
          continue;
        base::DictValue out;
        out.Set("id", (id && !id->empty() && id->size() <= 32)
                         ? *id
                         : base::NumberToString(++row));
        if (id && !id->empty())
          ++row;
        out.Set("label", label ? *label : std::string());
        out.Set("url", *url);
        configs.Append(std::move(out));
      }
      base::DictValue settings = LoadSettings();
      settings.Set("pinned_apps", std::move(configs));
      SaveSettings(settings);
      updated = true;
      onboarding_changed = true;
    }
    if (onboarding_version && *onboarding_version >= 0 &&
        *onboarding_version <= 9) {
      base::DictValue settings = LoadSettings();
      settings.Set("onboarding_version", *onboarding_version);
      SaveSettings(settings);
      updated = true;
    }
    if (welcome.has_value() && *welcome) {
      grok_companion::MarkWelcomeCompleted();
      updated = true;
      onboarding_changed = true;
    }
    if (onboarding_changed) {
      content::GetUIThreadTaskRunner({})->PostTask(
          FROM_HERE, base::BindOnce(&grok_companion::NotifyOnboardingChanged));
    }
    if (bookmarks) {
      // Persist the full ordered bookmark list. Each entry must be
      // {id,label,url}; entries with an empty/invalid (non-http) url are skipped
      // so a bad row can't open an unnavigable tab on the next launch/reload.
      // The id is the caller's stable string (parsed to int64 by the seeder for
      // the bookmark_node_id stamp); a missing/empty id falls back to the
      // 1-based row index so the list always has stable ids.
      base::ListValue configs;
      int row = 0;
      for (const base::Value& entry : *bookmarks) {
        ++row;
        const base::DictValue* d = entry.GetIfDict();
        if (!d)
          continue;
        const std::string* url = d->FindString("url");
        if (!url || url->empty() || !IsHttpUrl(*url) ||
            !GURL(*url).is_valid()) {
          continue;
        }
        const std::string* id = d->FindString("id");
        const std::string* label = d->FindString("label");
        base::DictValue out;
        out.Set("id", (id && !id->empty()) ? *id : base::NumberToString(row));
        out.Set("label", label ? *label : std::string());
        out.Set("url", *url);
        configs.Append(std::move(out));
      }
      SaveBookmarkSettings(std::move(configs));
      // Live-reload the native "Bookmarks" group (groupers live on the UI
      // thread); the gateway POST runs on the IO thread.
      content::GetUIThreadTaskRunner({})->PostTask(
          FROM_HERE,
          base::BindOnce(&grok_companion::NotifyBookmarkConfigChanged));
      updated = true;
    }
    if (!updated) {
      base::DictValue err;
      err.Set("error",
              "provide model, search_model, search_home, bookmarks, "
              "pinned_apps, theme_color, and/or welcome_completed");
      SendJson(server, connection_id, net::HTTP_BAD_REQUEST, std::move(err));
      return true;
    }
    base::DictValue d;
    d.Set("ok", true);
    d.Set("model", GetConfiguredModel());
    d.Set("model_label", ModelDisplayName(GetConfiguredModel()));
    d.Set("search_home", GetSearchHomeMode());
    d.Set("grok_web_url", "https://grok.com/");
    d.Set("grok_build_url",
          "http://127.0.0.1:" + base::NumberToString(gateway_port) +
              "/search");
    d.Set("grok_wiki_url", kGrokWikiHomeURL);
    d.Set("welcome_completed", grok_companion::HasCompletedWelcome());
    d.Set("product_name", grok_companion::kProductName);
    d.Set("onboarding_version",
          LoadSettings().FindInt("onboarding_version").value_or(0));
    // Reflect the stored bookmark config back so the editor can re-read it.
    if (base::DictValue settings = LoadSettings(); true) {
      if (const base::ListValue* stored_bm = settings.FindList("bookmarks"))
        d.Set("bookmarks", stored_bm->Clone());
      if (const base::ListValue* stored_pins = settings.FindList("pinned_apps"))
        d.Set("pinned_apps", stored_pins->Clone());
      if (const std::string* stored_theme = settings.FindString("theme_color"))
        d.Set("theme_color", *stored_theme);
    }
    EnrichSettingsResponse(&d, gateway_port);
    SendJson(server, connection_id, net::HTTP_OK, std::move(d));
    return true;
  }

  // POST /api/sidepanel/open -> ensure the native Grok side panel is OPEN on the
  // active window (idempotent; never closes). Triggered by the /apps create flow.
  // Open one of Xplor's own pages (an app preview) in a foreground tab. The
  // side panel can't: window.open after an await is treated as a popup.
  // Only this gateway's origin is allowed.
  // Chrome's own settings. Web pages can't link to chrome:// directly.
  if (info.method == "POST" && path == "/api/open-chrome-settings") {
    OpenUrlInXplorTab("chrome://settings/");
    base::DictValue ok;
    ok.Set("ok", true);
    SendJson(server, connection_id, net::HTTP_OK, std::move(ok));
    return true;
  }

  if (info.method == "POST" && path == "/api/tabs/open-local") {
    auto body = base::JSONReader::ReadDict(info.data, base::JSON_PARSE_RFC);
    const std::string* rel = body ? body->FindString("path") : nullptr;
    if (!rel || rel->empty() || (*rel)[0] != '/' ||
        base::StartsWith(*rel, "//")) {
      base::DictValue err;
      err.Set("error", "path must start with /");
      SendJson(server, connection_id, net::HTTP_BAD_REQUEST, std::move(err));
      return true;
    }
    const GURL url("http://127.0.0.1:" + base::NumberToString(gateway_port) +
                   *rel);
    content::GetUIThreadTaskRunner({})->PostTask(
        FROM_HERE, base::BindOnce(
                       [](GURL url) {
                         Profile* profile =
                             ProfileManager::GetLastUsedProfile();
                         if (!profile || !url.is_valid())
                           return;
                         NavigateParams params(profile, url,
                                               ui::PAGE_TRANSITION_LINK);
                         params.disposition =
                             WindowOpenDisposition::NEW_FOREGROUND_TAB;
                         Navigate(&params);
                       },
                       url));
    base::DictValue ok;
    ok.Set("ok", true);
    SendJson(server, connection_id, net::HTTP_OK, std::move(ok));
    return true;
  }

  if (info.method == "POST" &&
      (path == "/api/sidepanel/open" || path == "/sidepanel/open")) {
    content::GetUIThreadTaskRunner({})->PostTask(
        FROM_HERE, base::BindOnce([]() {
          BrowserWindowInterface* target = nullptr;
          for (BrowserWindowInterface* browser :
               GetAllBrowserWindowInterfaces()) {
            if (!target)
              target = browser;
            if (browser->GetTabStripModel() &&
                browser->GetTabStripModel()->GetActiveWebContents()) {
              target = browser;
              break;
            }
          }
          if (target)
            grok_companion::OpenGrokSidePanel(target);
        }));
    base::DictValue out;
    out.Set("ok", true);
    SendJson(server, connection_id, net::HTTP_OK, std::move(out));
    return true;
  }

  // POST /api/region-search -> trigger the native Lens-style region drag-select
  // on the active tab and route the selection to Grok vision (identical to the
  // "Search this tab with Image Search" menu). Lets the sidebar image button
  // select an area instead of grabbing the whole viewport.
  if (info.method == "POST" && path == "/api/region-search") {
    content::GetUIThreadTaskRunner({})->PostTask(
        FROM_HERE, base::BindOnce([]() {
          BrowserWindowInterface* target = nullptr;
          for (BrowserWindowInterface* browser :
               GetAllBrowserWindowInterfaces()) {
            if (!target)
              target = browser;
            if (browser->GetTabStripModel() &&
                browser->GetTabStripModel()->GetActiveWebContents()) {
              target = browser;
              break;
            }
          }
          if (target)
            grok_companion::GrokImageSearchForTab(target);
        }));
    base::DictValue out;
    out.Set("ok", true);
    SendJson(server, connection_id, net::HTTP_OK, std::move(out));
    return true;
  }

  if (info.method == "GET" && path == "/api/conversations") {
    SendJson(server, connection_id, net::HTTP_OK,
             EnrichSessionsWithRunning(LoadSessions()));
    return true;
  }

  // --- Background-task schedules (Scheduler, design §3.3 / §4.1) -----------
  // GET /api/schedules — list all jobs ({"version":1,"jobs":[...]}). Mirrors
  // the conversation listing style.
  if (info.method == "GET" && path == "/api/schedules") {
    SendJson(server, connection_id, net::HTTP_OK,
             Scheduler::Get()->ListJobsDict());
    return true;
  }

  // POST /api/schedules — create or update a job from the JSON body. The
  // scheduler computes the initial next_fire_us and persists schedules.json.
  if (info.method == "POST" && path == "/api/schedules") {
    auto body = base::JSONReader::ReadDict(info.data, base::JSON_PARSE_RFC);
    if (!body) {
      base::DictValue err;
      err.Set("error", "invalid JSON body");
      SendJson(server, connection_id, net::HTTP_BAD_REQUEST, std::move(err));
      return true;
    }
    base::DictValue result = Scheduler::Get()->UpsertJobFromDict(*body);
    if (result.FindString("error")) {
      SendJson(server, connection_id, net::HTTP_BAD_REQUEST, std::move(result));
    } else {
      SendJson(server, connection_id, net::HTTP_OK, std::move(result));
    }
    return true;
  }

  // POST /api/schedules/{id}/interpret — natural-language edit of a job. Body:
  // {"text":"..."}. We hand the model the job's CURRENT JSON plus the user's
  // request and ask for ONLY a JSON change object; we then merge that into the
  // job and Upsert it (recomputing next_fire), optionally firing it. The blocking
  // grok call runs on a ThreadPool task (like DispatchScheduledRun) and the merge
  // + reply happen back on this IO thread (the scheduler's own sequence).
  if (info.method == "POST" &&
      base::StartsWith(path, "/api/schedules/") &&
      base::EndsWith(path, "/interpret")) {
    const std::string id = path.substr(
        std::string("/api/schedules/").size(),
        path.size() - std::string("/api/schedules/").size() -
            std::string("/interpret").size());

    // Locate the job's current dict (we are on the scheduler's sequence here).
    base::DictValue jobs = Scheduler::Get()->ListJobsDict();
    base::DictValue current_job;
    bool found = false;
    if (const base::ListValue* list = jobs.FindList("jobs")) {
      for (const base::Value& v : *list) {
        if (!v.is_dict())
          continue;
        const std::string* jid = v.GetDict().FindString("id");
        if (jid && *jid == id) {
          current_job = v.GetDict().Clone();
          found = true;
          break;
        }
      }
    }
    if (!found) {
      base::DictValue err;
      err.Set("error", "job not found");
      SendJson(server, connection_id, net::HTTP_NOT_FOUND, std::move(err));
      return true;
    }

    auto body = base::JSONReader::ReadDict(info.data, base::JSON_PARSE_RFC);
    std::string text;
    if (body) {
      if (const std::string* t = body->FindString("text"))
        text = *t;
    }
    if (text.empty()) {
      base::DictValue err;
      err.Set("error", "interpret requires a non-empty \"text\"");
      SendJson(server, connection_id, net::HTTP_BAD_REQUEST, std::move(err));
      return true;
    }

    std::string current_json;
    base::JSONWriter::Write(current_job, &current_json);
    const std::string model = GetConfiguredSearchModel();

    // Build the interpret prompt: current job + user request, JSON-only reply.
    std::string prompt =
        "You are editing a scheduled background task for a web browser. Here is "
        "the task's CURRENT definition as JSON:\n" +
        current_json +
        "\n\nThe user wants this change, in their own words:\n\"" + text +
        "\"\n\nReply with ONLY a single JSON object (no prose, no markdown "
        "fences) describing the change to apply. Use exactly these optional "
        "keys:\n"
        "  \"trigger\": one of {\"cron\":\"<5-field cron>\"} OR "
        "{\"interval_sec\":<integer seconds>} OR {\"once_at_us\":\"<epoch "
        "microseconds as a string>\"}\n"
        "  \"enabled\": true|false\n"
        "  \"run_now\": true|false   (fire the task immediately in addition to "
        "any schedule change)\n"
        "  \"run\": {\"message\":\"<what the task should do>\", "
        "\"model\":\"<optional model id>\"}\n"
        "Cron format is standard 5 fields: minute hour day-of-month month "
        "day-of-week (e.g. \"0 8 * * 1-5\" = 08:00 on weekdays). All times are "
        "LOCAL time. Include only the keys that change; omit everything else. "
        "Output the JSON object and nothing else.";

    // The blocking grok run hops onto a ThreadPool task; its reply lands back on
    // this IO sequence, where we merge + Upsert + optionally fire and respond.
    base::ThreadPool::CreateSequencedTaskRunner(
        {base::MayBlock(), base::TaskPriority::USER_VISIBLE,
         base::TaskShutdownBehavior::CONTINUE_ON_SHUTDOWN})
        ->PostTaskAndReplyWithResult(
            FROM_HERE,
            base::BindOnce(
                [](std::string prompt, std::string model) {
                  // No session id: this is a one-shot interpret, not a chat turn.
                  return RunGrokChat(prompt, std::string(), model, "");
                },
                prompt, model),
            base::BindOnce(
                [](net::HttpServer* srv, int cid, std::string job_id,
                   base::DictValue current_job, base::DictValue reply) {
                  // Surface a grok failure directly.
                  if (const std::string* err = reply.FindString("error")) {
                    base::DictValue out;
                    out.Set("error",
                            std::string("could not interpret: ") + *err);
                    SendJson(srv, cid, net::HTTP_OK, std::move(out));
                    return;
                  }

                  const std::string* reply_text = reply.FindString("text");
                  const std::string json_str =
                      reply_text ? ExtractFirstJsonObject(*reply_text)
                                 : std::string();
                  std::optional<base::DictValue> change;
                  if (!json_str.empty())
                    change = base::JSONReader::ReadDict(json_str,
                                                        base::JSON_PARSE_RFC);
                  if (!change) {
                    base::DictValue out;
                    out.Set("error",
                            std::string("could not interpret: model did not "
                                        "return a usable JSON change"));
                    SendJson(srv, cid, net::HTTP_OK, std::move(out));
                    return;
                  }

                  // Merge the change into the current job dict. trigger/run are
                  // nested objects in the job schema, so merge their members
                  // rather than wholesale-replacing the parent (a change that
                  // only touches run.message must not drop run.cwd, etc.).
                  base::DictValue merged = current_job.Clone();
                  if (const base::DictValue* trigger = change->FindDict(
                          "trigger")) {
                    base::DictValue* dst = merged.EnsureDict("trigger");
                    // A new trigger kind supersedes the others: clear the
                    // siblings so e.g. switching to cron drops a stale interval.
                    dst->Set("cron", base::Value());
                    dst->Set("interval_sec", base::Value());
                    dst->Set("once_at_us", base::Value());
                    for (auto kv : *trigger)
                      dst->Set(kv.first, kv.second.Clone());
                  }
                  if (const base::DictValue* run = change->FindDict("run")) {
                    base::DictValue* dst = merged.EnsureDict("run");
                    for (auto kv : *run)
                      dst->Set(kv.first, kv.second.Clone());
                  }
                  if (std::optional<bool> enabled =
                          change->FindBool("enabled")) {
                    merged.Set("enabled", *enabled);
                  }

                  const bool run_now =
                      change->FindBool("run_now").value_or(false);

                  // Apply on the scheduler's sequence (we are on it here): Upsert
                  // recomputes next_fire and persists; then optionally fire.
                  base::DictValue updated =
                      Scheduler::Get()->UpsertJobFromDict(merged);
                  if (run_now && !updated.FindString("error"))
                    Scheduler::Get()->RunJobNow(job_id);

                  SendJson(srv, cid, net::HTTP_OK, std::move(updated));
                },
                server, connection_id, id, std::move(current_job)));
    return true;
  }

  // POST /api/schedules/{id}/run — fire a job immediately (manual run-now). Does
  // not change the regular schedule; reuses the ActiveRuns 409 guard.
  if (info.method == "POST" &&
      base::StartsWith(path, "/api/schedules/") &&
      base::EndsWith(path, "/run")) {
    const std::string id = path.substr(
        std::string("/api/schedules/").size(),
        path.size() - std::string("/api/schedules/").size() -
            std::string("/run").size());
    base::DictValue result = Scheduler::Get()->RunJobNow(id);
    net::HttpStatusCode code = net::HTTP_OK;
    if (const std::string* err = result.FindString("error")) {
      if (*err == "job not found")
        code = net::HTTP_NOT_FOUND;
      else
        code = net::HTTP_CONFLICT;
    }
    SendJson(server, connection_id, code, std::move(result));
    return true;
  }

  // DELETE /api/schedules/{id} — remove a job and persist.
  if (info.method == "DELETE" &&
      base::StartsWith(path, "/api/schedules/")) {
    std::string id = path.substr(std::string("/api/schedules/").size());
    const bool removed = Scheduler::Get()->RemoveJob(id);
    base::DictValue d;
    d.Set("ok", true);
    d.Set("removed", removed);
    SendJson(server, connection_id,
             removed ? net::HTTP_OK : net::HTTP_NOT_FOUND, std::move(d));
    return true;
  }

  if (info.method == "GET" &&
      (path == "/api/search" || path == "/api/search/stream")) {
    auto params = QueryParams(info.path);
    std::string query = params["q"];
    std::string mode = params.count("mode") ? params["mode"] : "web";
    const std::string* model_param = nullptr;
    std::string model_override;
    if (auto mit = params.find("model"); mit != params.end() && !mit->second.empty()) {
      model_override = mit->second;
      model_param = &model_override;
    }
    std::string model = ResolveSearchModel(mode, model_param);
    if (query.empty()) {
      base::DictValue err;
      err.Set("error",
              "use POST /api/search/stream or GET ?q=...&mode=web");
      SendJson(server, connection_id, net::HTTP_BAD_REQUEST, std::move(err));
      return true;
    }
    SearchImageInput no_image;
    if (path == "/api/search/stream") {
      RunGrokSearchStream(server, io_task_runner, connection_id, query, mode,
                          model, std::move(no_image));
    } else {
      RunAsync(server, connection_id,
               base::BindOnce(&RunGrokSearch, query, mode, model,
                              std::move(no_image)));
    }
    return true;
  }

  if (info.method == "GET" &&
      base::StartsWith(path, "/api/conversations/") &&
      path.find("/message") == std::string::npos) {
    std::string id = path.substr(std::string("/api/conversations/").size());
    base::DictValue data = LoadSessions();
    const base::ListValue* convs = data.FindList("conversations");
    if (convs) {
      for (const auto& v : *convs) {
        if (!v.is_dict())
          continue;
        const std::string* cid = v.GetDict().FindString("id");
        if (cid && *cid == id) {
          SendJson(server, connection_id, net::HTTP_OK, v.GetDict().Clone());
          return true;
        }
      }
    }
    base::DictValue err;
    err.Set("error", "not found");
    SendJson(server, connection_id, net::HTTP_NOT_FOUND, std::move(err));
    return true;
  }

  if (info.method == "POST" && path == "/api/page/summarize/stream") {
    auto body = base::JSONReader::ReadDict(info.data, base::JSON_PARSE_RFC);
    const std::string* url = body ? body->FindString("url") : nullptr;
    const std::string* title = body ? body->FindString("title") : nullptr;
    const std::string* text = body ? body->FindString("text") : nullptr;
    if (!text || text->empty()) {
      base::DictValue err;
      err.Set("error", "page text required");
      SendJson(server, connection_id, net::HTTP_BAD_REQUEST, std::move(err));
      return true;
    }
    const std::string* model_body = body ? body->FindString("model") : nullptr;
    const std::string model = ResolveModel(model_body);
    const std::string page_url = url ? *url : "";
    const std::string page_title = title ? *title : "Web page";
    base::ThreadPool::CreateSequencedTaskRunner(
        {base::MayBlock(), base::TaskPriority::USER_VISIBLE,
         base::TaskShutdownBehavior::CONTINUE_ON_SHUTDOWN})
        ->PostTask(
            FROM_HERE,
            base::BindOnce(
                &PumpGrokStream, server, io_task_runner, connection_id,
                BuildPageSummarizeCommand(page_url, page_title, *text, model,
                                          true),
                model, "summarize", GrokStreamKind::kChat, "", ""));
    return true;
  }

  if (info.method == "POST" && path == "/api/page/grok-web") {
    auto body = base::JSONReader::ReadDict(info.data, base::JSON_PARSE_RFC);
    const std::string* url = body ? body->FindString("url") : nullptr;
    const std::string* title = body ? body->FindString("title") : nullptr;
    const std::string* text = body ? body->FindString("text") : nullptr;
    const std::string* action = body ? body->FindString("action") : nullptr;
    const std::string action_id = action ? *action : "summarize";
    if (action_id == "open") {
      base::DictValue result;
      result.Set("ok", true);
      result.Set("grok_url", "https://grok.com/");
      SendJson(server, connection_id, net::HTTP_OK, std::move(result));
      return true;
    }
    const std::string* query = body ? body->FindString("query") : nullptr;
    if (query && !query->empty()) {
      const std::string id = StoreGrokWebPending(*query);
      LOG(INFO) << "[grok-web] stored search query id=" << id
                << " chars=" << query->size();
      base::DictValue result;
      result.Set("ok", true);
      result.Set("id", id);
      result.Set("grok_url", "https://grok.com/#xplorer_grok=" + id);
      SendJson(server, connection_id, net::HTTP_OK, std::move(result));
      return true;
    }
    if (!text || text->empty()) {
      base::DictValue err;
      err.Set("error", "query or page text required");
      SendJson(server, connection_id, net::HTTP_BAD_REQUEST, std::move(err));
      return true;
    }
    const std::string page_url = url ? *url : "";
    const std::string page_title = title ? *title : "Web page";
    const std::string prompt = BuildPageGrokWebPromptForAction(
        action_id, page_url, page_title, *text);
    const std::string id = StoreGrokWebPending(prompt);
    LOG(INFO) << "[grok-web] stored pending id=" << id
              << " action=" << action_id << " text_chars=" << text->size()
              << " prompt_chars=" << prompt.size();
    base::DictValue result;
    result.Set("ok", true);
    result.Set("id", id);
    result.Set("grok_url", "https://grok.com/#xplorer_grok=" + id);
    SendJson(server, connection_id, net::HTTP_OK, std::move(result));
    return true;
  }

  if (info.method == "GET" && path == "/api/page/grok-web/pending") {
    std::string id;
    const auto params = QueryParams(info.path);
    auto it = params.find("id");
    if (it != params.end())
      id = it->second;
    if (id.empty()) {
      base::DictValue err;
      err.Set("error", "id required");
      SendJson(server, connection_id, net::HTTP_BAD_REQUEST, std::move(err));
      return true;
    }
    const std::string prompt = GetGrokWebPendingPrompt(id);
    if (prompt.empty()) {
      base::DictValue err;
      err.Set("error", "not found");
      SendJson(server, connection_id, net::HTTP_NOT_FOUND, std::move(err));
      return true;
    }
    base::DictValue result;
    result.Set("ok", true);
    result.Set("prompt", prompt);
    SendJson(server, connection_id, net::HTTP_OK, std::move(result));
    return true;
  }

  if (info.method == "POST" && path == "/api/page/grok-web/consumed") {
    std::string id;
    const auto params = QueryParams(info.path);
    auto it = params.find("id");
    if (it != params.end())
      id = it->second;
    if (id.empty()) {
      base::DictValue err;
      err.Set("error", "id required");
      SendJson(server, connection_id, net::HTTP_BAD_REQUEST, std::move(err));
      return true;
    }
    ConsumeGrokWebPendingPrompt(id);
    base::DictValue result;
    result.Set("ok", true);
    SendJson(server, connection_id, net::HTTP_OK, std::move(result));
    return true;
  }

  if (info.method == "POST" && path == "/api/page/start-chat") {
    auto body = base::JSONReader::ReadDict(info.data, base::JSON_PARSE_RFC);
    const std::string* url = body ? body->FindString("url") : nullptr;
    const std::string* title = body ? body->FindString("title") : nullptr;
    const std::string* text = body ? body->FindString("text") : nullptr;
    const std::string* summary = body ? body->FindString("summary") : nullptr;
    if (!url || !title) {
      base::DictValue err;
      err.Set("error", "url and title required");
      SendJson(server, connection_id, net::HTTP_BAD_REQUEST, std::move(err));
      return true;
    }
    const std::string page_text = text ? *text : "";
    const std::string page_summary = summary ? *summary : "";
    SendJson(server, connection_id, net::HTTP_OK,
             CreatePageChatConversation(*url, *title, page_text, page_summary,
                                        gateway_port));
    return true;
  }

  if (info.method == "POST" && path == "/api/screenshot") {
    auto body = base::JSONReader::ReadDict(info.data, base::JSON_PARSE_RFC);
    const std::string* tab_id = body ? body->FindString("tab_id") : nullptr;
    content::GetUIThreadTaskRunner({})->PostTask(
        FROM_HERE,
        base::BindOnce(
            [](net::HttpServer* srv,
               scoped_refptr<base::SingleThreadTaskRunner> io, int cid,
               std::string tab) {
              content::WebContents* wc = nullptr;
              if (!tab.empty())
                wc = FindWebContentsByTabId(tab);
              if (!wc)
                wc = FindScreenshotTargetWebContents();
              CaptureScreenshot(
                  wc,
                  base::BindOnce(
                      [](net::HttpServer* srv,
                         scoped_refptr<base::SingleThreadTaskRunner> io, int cid,
                         base::DictValue result) {
                        if (result.FindString("error")) {
                          ReplyJsonOnIO(srv, io, cid, std::move(result));
                        } else {
                          ReplyJsonOnIO(srv, io, cid, std::move(result));
                        }
                      },
                      srv, io, cid));
            },
            server, io_task_runner, connection_id,
            tab_id ? *tab_id : std::string()));
    return true;
  }

  if (info.method == "POST" &&
      (path == "/api/search" || path == "/api/search/stream")) {
    auto body = base::JSONReader::ReadDict(info.data, base::JSON_PARSE_RFC);
    const std::string* query = body ? body->FindString("query") : nullptr;
    const std::string* mode = body ? body->FindString("mode") : nullptr;
    if (!SearchRequestValid(body ? &*body : nullptr)) {
      base::DictValue err;
      if (body && body->FindString("image") &&
          body->FindString("image")->size() > 2 * 1024 * 1024) {
        err.Set("error", "image too large — compress or resize before upload");
      } else {
        err.Set("error", "empty query (or attach an image for vision search)");
      }
      SendJson(server, connection_id, net::HTTP_BAD_REQUEST, std::move(err));
      return true;
    }
    const std::string search_query = query ? *query : std::string();
    const std::string search_mode = mode ? *mode : "web";
    const std::string* model_body = body ? body->FindString("model") : nullptr;
    std::string model = ResolveSearchModel(search_mode, model_body);
    SearchImageInput image;
    ExtractSearchImage(body ? &*body : nullptr, &image);
    const bool stream =
        path == "/api/search/stream" ||
        (body && body->FindBool("stream").value_or(false));
    if (stream) {
      RunGrokSearchStream(server, io_task_runner, connection_id, search_query,
                          search_mode, model, std::move(image));
    } else {
      RunAsync(server, connection_id,
               base::BindOnce(&RunGrokSearch, search_query, search_mode, model,
                              std::move(image)));
    }
    return true;
  }

  if (info.method == "POST" && path == "/api/conversations") {
    base::DictValue data = LoadSessions();
    base::ListValue* convs = data.FindList("conversations");
    if (!convs) {
      data.Set("conversations", base::ListValue());
      convs = data.FindList("conversations");
    }
    base::DictValue conv;
    conv.Set("id", base::HexEncode(base::RandBytesAsVector(8)));
    conv.Set("title", "New chat");
    conv.Set("session_id", base::Value());
    conv.Set("messages", base::ListValue());
    convs->Append(conv.Clone());
    SaveSessions(data);
    SendJson(server, connection_id, net::HTTP_OK, std::move(conv));
    return true;
  }

  // Kill switch: stop the running grok agent for a chat.
  // POST /api/conversations/{id}/stop
  if (info.method == "POST" && base::StartsWith(path, "/api/conversations/") &&
      base::EndsWith(path, "/stop")) {
    const std::string prefix = "/api/conversations/";
    std::string id = path.substr(prefix.size());
    id = id.substr(0, id.size() - std::string("/stop").size());
    const bool stopped = StopActiveRun(id);
    // Clear any scheduler job stuck on "running" for this conversation.
    Scheduler::Get()->OnConversationRunStopped(id);
    base::DictValue d;
    d.Set("ok", true);
    d.Set("stopped", stopped);
    SendJson(server, connection_id, net::HTTP_OK, std::move(d));
    return true;
  }

  // POST /api/conversations/{id}/append -> persist a role/content message (+ an
  // optional data-url thumbnail) WITHOUT running Grok. Image search renders its
  // vision via /api/search/stream (which doesn't persist to the conversation), so
  // it saves the exchange here — otherwise the chat is client-side only and
  // vanishes on the next refresh/remote-poll.
  if (info.method == "POST" && base::StartsWith(path, "/api/conversations/") &&
      base::EndsWith(path, "/append")) {
    const std::string prefix = "/api/conversations/";
    std::string rest = path.substr(prefix.size());
    const size_t slash = rest.find('/');
    std::string conv_id =
        slash == std::string::npos ? rest : rest.substr(0, slash);
    auto body = base::JSONReader::ReadDict(info.data, base::JSON_PARSE_RFC);
    const std::string* role = body ? body->FindString("role") : nullptr;
    const std::string* content = body ? body->FindString("content") : nullptr;
    if (!role || !content) {
      base::DictValue err;
      err.Set("error", "role and content required");
      SendJson(server, connection_id, net::HTTP_BAD_REQUEST, std::move(err));
      return true;
    }
    const std::string* img = body ? body->FindString("image") : nullptr;
    const std::string* mdl = body ? body->FindString("model") : nullptr;
    base::DictValue data = LoadSessions();
    base::ListValue* convs = data.FindList("conversations");
    base::DictValue* conv = nullptr;
    if (convs) {
      for (auto& v : *convs) {
        if (!v.is_dict())
          continue;
        const std::string* cid = v.GetDict().FindString("id");
        if (cid && *cid == conv_id) {
          conv = &v.GetDict();
          break;
        }
      }
    }
    if (!conv) {
      base::DictValue err;
      err.Set("error", "conversation not found");
      SendJson(server, connection_id, net::HTTP_NOT_FOUND, std::move(err));
      return true;
    }
    base::ListValue* msgs = conv->FindList("messages");
    if (!msgs) {
      conv->Set("messages", base::ListValue());
      msgs = conv->FindList("messages");
    }
    const bool first = msgs->empty();
    base::DictValue m;
    m.Set("role", *role);
    m.Set("content", *content);
    if (img && !img->empty())
      m.Set("image", *img);
    if (mdl && !mdl->empty())
      m.Set("model", *mdl);
    msgs->Append(std::move(m));
    if (*role == "user" && first)
      TitleConversationFromFirstMessage(conv, conv_id, *content);
    SaveSessions(data);
    base::DictValue out;
    out.Set("ok", true);
    SendJson(server, connection_id, net::HTTP_OK, std::move(out));
    return true;
  }

  if (info.method == "POST" && base::StartsWith(path, "/api/conversations/") &&
      (base::EndsWith(path, "/message") ||
       base::EndsWith(path, "/message/stream"))) {
    const bool chat_stream = base::EndsWith(path, "/message/stream");
    const std::string prefix = "/api/conversations/";
    std::string rest = path.substr(prefix.size());
    const size_t slash = rest.find('/');
    if (slash == std::string::npos) {
      base::DictValue err;
      err.Set("error", "invalid conversation path");
      SendJson(server, connection_id, net::HTTP_BAD_REQUEST, std::move(err));
      return true;
    }
    std::string conv_id = rest.substr(0, slash);
    auto body = base::JSONReader::ReadDict(info.data, base::JSON_PARSE_RFC);
    const std::string* message = body ? body->FindString("message") : nullptr;
    const std::string* model_body = body ? body->FindString("model") : nullptr;
    if (!message || message->empty()) {
      base::DictValue err;
      err.Set("error", "empty message");
      SendJson(server, connection_id, net::HTTP_BAD_REQUEST, std::move(err));
      return true;
    }
    std::string model = ResolveChatModel(*message, model_body);
    base::DictValue data = LoadSessions();
    base::ListValue* convs = data.FindList("conversations");
    base::DictValue* conv = nullptr;
    if (convs) {
      for (auto& v : *convs) {
        if (!v.is_dict())
          continue;
        const std::string* cid = v.GetDict().FindString("id");
        if (cid && *cid == conv_id) {
          conv = &v.GetDict();
          break;
        }
      }
    }
    if (!conv) {
      base::DictValue err;
      err.Set("error", "conversation not found");
      SendJson(server, connection_id, net::HTTP_NOT_FOUND, std::move(err));
      return true;
    }
    // Reject a message to a conversation that is already streaming a reply: a
    // concurrent run would race the load/modify/save of the session store and
    // scramble saved messages. The UI serializes via its client-side queue;
    // this guards direct API callers. (Returns 409 so the client can retry.)
    {
      base::AutoLock l(ActiveRunsLock());
      if (ActiveRuns().count(conv_id)) {
        base::DictValue err;
        err.Set("error", "conversation is busy (a reply is still streaming)");
        SendJson(server, connection_id, net::HTTP_CONFLICT, std::move(err));
        return true;
      }
    }
    base::ListValue* msgs = conv->FindList("messages");
    if (!msgs) {
      conv->Set("messages", base::ListValue());
      msgs = conv->FindList("messages");
    }
    base::DictValue user_msg;
    user_msg.Set("role", "user");
    user_msg.Set("content", *message);
    msgs->Append(user_msg.Clone());
    TitleConversationFromFirstMessage(conv, conv_id, *message);
    std::string session_id;
    if (const std::string* sid = conv->FindString("session_id"))
      session_id = *sid;
    SaveSessions(data);
    if (chat_stream) {
      // The model names the folders. OAuth chat has no tool channel, so
      // the reply is JSON and Xplor applies it to the tab strip. Local CLI
      // providers bypass these OAuth-only fast paths so they handle the prompt
      // directly.
      if (!cli_providers::IsCliModel(model) &&
          MessageWantsOrganizeTabs(*message)) {
        RunOrganizeTabsFastPath(server, io_task_runner, connection_id,
                                conv_id, *message, model);
        return true;
      }
      if (!cli_providers::IsCliModel(model) &&
          MessageWantsOpenTabs(*message)) {
        RunOpenTabsFastPath(server, io_task_runner, connection_id, conv_id,
                            *message, model);
        return true;
      }
      if (MessageWantsPageContext(*message)) {
        RunPageContextChat(server, io_task_runner, connection_id, conv_id,
                           *message, session_id, model);
        return true;
      }
      RunGrokChatStream(server, io_task_runner, connection_id, conv_id,
                        *message, session_id, model);
      return true;
    }
    RunAsync(
        server, connection_id,
        base::BindOnce(
            [](std::string cid, std::string sid, std::string message,
               std::string model) {
              base::DictValue result = RunGrokChat(message, sid, model, "");
              base::DictValue data = LoadSessions();
              base::ListValue* convs = data.FindList("conversations");
              if (convs) {
                for (auto& v : *convs) {
                  if (!v.is_dict())
                    continue;
                  const std::string* id = v.GetDict().FindString("id");
                  if (!id || *id != cid)
                    continue;
                  if (const std::string* new_sid =
                          result.FindString("sessionId")) {
                    v.GetDict().Set("session_id", *new_sid);
                  }
                  const std::string* text = result.FindString("text");
                  if (text) {
                    base::DictValue assistant;
                    assistant.Set("role", "assistant");
                    assistant.Set("content", *text);
                    if (base::ListValue* msgs =
                            v.GetDict().FindList("messages")) {
                      msgs->Append(std::move(assistant));
                    }
                  }
                  break;
                }
              }
              SaveSessions(data);
              if (const std::string* text = result.FindString("text"))
                result.Set("reply", *text);
              return result;
            },
            conv_id, session_id, *message, model));
    return true;
  }

  if (info.method == "POST" && base::StartsWith(path, "/api/conversations/") &&
      base::EndsWith(path, "/rename")) {
    const std::string prefix = "/api/conversations/";
    std::string conv_id =
        path.substr(prefix.size(), path.size() - prefix.size() - 7);
    auto body = base::JSONReader::ReadDict(info.data, base::JSON_PARSE_RFC);
    const std::string* title = body ? body->FindString("title") : nullptr;
    if (!title || title->empty()) {
      base::DictValue err;
      err.Set("error", "title required");
      SendJson(server, connection_id, net::HTTP_BAD_REQUEST, std::move(err));
      return true;
    }
    base::DictValue data = LoadSessions();
    base::ListValue* convs = data.FindList("conversations");
    base::DictValue* conv = nullptr;
    if (convs) {
      for (auto& v : *convs) {
        if (!v.is_dict())
          continue;
        const std::string* cid = v.GetDict().FindString("id");
        if (cid && *cid == conv_id) {
          conv = &v.GetDict();
          break;
        }
      }
    }
    if (!conv) {
      base::DictValue err;
      err.Set("error", "conversation not found");
      SendJson(server, connection_id, net::HTTP_NOT_FOUND, std::move(err));
      return true;
    }
    conv->Set("title", title->substr(0, std::min<size_t>(80, title->size())));
    SaveSessions(data);
    SendJson(server, connection_id, net::HTTP_OK, conv->Clone());
    return true;
  }

  if (info.method == "DELETE" &&
      base::StartsWith(path, "/api/conversations/")) {
    std::string id = path.substr(std::string("/api/conversations/").size());
    base::DictValue data = LoadSessions();
    base::ListValue filtered;
    bool found = false;
    if (const base::ListValue* convs = data.FindList("conversations")) {
      for (const auto& v : *convs) {
        if (!v.is_dict())
          continue;
        const std::string* cid = v.GetDict().FindString("id");
        if (cid && *cid == id) {
          found = true;
          continue;
        }
        filtered.Append(v.Clone());
      }
    }
    // 404 on a non-existent id instead of a misleading 200 {"ok":true}: don't
    // rewrite sessions when nothing was removed.
    if (!found) {
      base::DictValue err;
      err.Set("error", "not found");
      SendJson(server, connection_id, net::HTTP_NOT_FOUND, std::move(err));
      return true;
    }
    data.Set("conversations", std::move(filtered));
    SaveSessions(data);
    base::DictValue ok;
    ok.Set("ok", true);
    SendJson(server, connection_id, net::HTTP_OK, std::move(ok));
    return true;
  }

  return false;
}

}  // namespace agent_gateway