// Copyright 2026 The Xplorer Authors.
// Use of this source code is governed by a BSD-style license.

#include "chrome/browser/agent_gateway/agent_gateway.h"
#include "chrome/browser/agent_gateway/app_store.h"

#include "chrome/browser/agent_gateway/browser_api.h"
#include "chrome/browser/agent_gateway/focus_arbiter.h"
#include "chrome/browser/agent_gateway/grok_companion_launcher.h"
#include "chrome/browser/agent_gateway/scheduler.h"
#include "chrome/browser/agent_gateway/update_checker.h"
#include "chrome/browser/agent_gateway/xplorer_paths.h"
#include "chrome/browser/agent_gateway/grok_native.h"

#include <utility>

#include "base/base64.h"
#include "base/files/file_util.h"
#include "base/functional/bind.h"
#include "base/logging.h"
#include "base/message_loop/message_pump_type.h"
#include "base/json/json_reader.h"
#include "base/json/json_writer.h"
#include "base/power_monitor/power_monitor.h"
#include "base/rand_util.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_split.h"
#include "base/strings/utf_string_conversions.h"
#include "base/environment.h"
#include "chrome/browser/agent_gateway/agent_session.h"
#include "chrome/browser/agent_gateway/tab_ownership.h"
#include "chrome/browser/ui/browser.h"
#include "chrome/browser/ui/browser_window/public/global_browser_collection.h"
#include "chrome/browser/profiles/profile_manager.h"
#include "chrome/browser/ui/browser_window/public/browser_window_interface.h"
#include "chrome/browser/ui/browser_window/public/browser_window_interface_iterator.h"
#include "chrome/browser/ui/navigator/browser_navigator.h"
#include "chrome/browser/ui/navigator/browser_navigator_params.h"
#include "components/sessions/core/session_id.h"
#include "chrome/browser/ui/tabs/tab_group_model.h"
#include "chrome/browser/ui/tabs/tab_strip_model.h"
#include "components/tabs/public/tab_group.h"
#include "content/public/browser/browser_thread.h"
#include "content/public/browser/web_contents.h"
#include "net/base/ip_endpoint.h"
#include "net/base/net_errors.h"
#include "net/server/http_server_request_info.h"
#include "net/server/http_server_response_info.h"
#include "net/http/http_status_code.h"
#include "net/socket/tcp_server_socket.h"
#include "net/traffic_annotation/network_traffic_annotation_test_helper.h"
#include "ui/base/window_open_disposition.h"
#include "url/gurl.h"

namespace agent_gateway {

namespace {
AgentGateway* g_instance = nullptr;
constexpr int kDefaultPort = 9334;
// Listen backlog. 5 dropped connections outright when the companion UI + an
// agent burst >5 simultaneous requests (e.g. several image searches at once —
// each is a create + appends + a stream); 64 comfortably covers local bursts.
constexpr int kBacklog = 64;

void ClearLeakedScheduledRunEnv() {
  std::unique_ptr<base::Environment> env = base::Environment::Create();
  if (!env) {
    return;
  }
  env->UnSetVar("XPLORER_AGENT_ID");
  env->UnSetVar("XPLORER_TASK_ID");
}
}  // namespace

// static
AgentGateway* AgentGateway::Start(int port) {
  DCHECK(!g_instance);
  g_instance = new AgentGateway(port ? port : kDefaultPort);
  return g_instance;
}

// static
AgentGateway* AgentGateway::GetInstance() {
  return g_instance;
}

AgentGateway::AgentGateway(int port) : preferred_port_(port) {
  token_ = base::Base64Encode(base::RandBytesAsVector(24));

  // Persist the token so local agents can authenticate without flags.
  base::FilePath dir = ProfileManager::GetLastUsedProfile()->GetPath();
  base::WriteFile(dir.AppendASCII("agent_token"), token_);

  server_thread_ = std::make_unique<base::Thread>("AgentGateway");
  server_thread_->StartWithOptions(
      base::Thread::Options(base::MessagePumpType::IO, 0));
  server_thread_->task_runner()->PostTask(
      FROM_HERE, base::BindOnce(&AgentGateway::StartServerOnIOThread,
                                base::Unretained(this), port));
}

AgentGateway::~AgentGateway() {
  g_instance = nullptr;
}

void AgentGateway::Shutdown() {
  // The gateway is a leaked raw global; its destructor effectively never runs,
  // so without this explicit teardown the server thread keeps running, the
  // net::HttpServer (and its listening socket) is never destroyed, and the
  // Scheduler poll timer stays armed — CompleteShutdown then hangs and a zombie
  // keeps port 9334 bound. Tear everything down deterministically here.
  //
  // Kill any in-flight grok subprocesses first. Their stream/run tasks are
  // CONTINUE_ON_SHUTDOWN (so TaskTracker::CompleteShutdown does not wait on them),
  // but a grok child can hang with no output, leaving the worker parked in a
  // blocking pipe read() forever. Terminating the children makes that read return
  // EOF immediately, so the tasks finish promptly and we don't leak zombies.
  // Touches only NoDestructor statics (ActiveRuns + its lock), so it is safe to
  // run here on the main thread regardless of the IO thread's state.
  StopAllActiveRuns();

  // Stop receiving power events BEFORE tearing down the thread. Otherwise a
  // sleep/wake racing with shutdown could post RebindServer() onto a thread
  // we're about to stop (or fire OnResume into a half-destroyed gateway).
  // RemovePowerSuspendObserver is safe even if we never added (e.g. the server
  // thread never started), so it's fine to call unconditionally / idempotently.
  base::PowerMonitor::GetInstance()->RemovePowerSuspendObserver(this);

  // Idempotent: once the thread is stopped/null, there is nothing left to do.
  if (!server_thread_) {
    StopAllAppRuntimeServers();
    g_instance = nullptr;
    return;
  }

  // Post the IO-thread teardown BEFORE Stop(). base::Thread::Stop() posts a
  // Quit and joins, flushing already-queued tasks first, so this task is
  // guaranteed to run on the IO thread before the join completes. It must run
  // there because:
  //   - the Scheduler's base::RepeatingTimer was armed on this thread and is
  //     sequence-affine, so it can only be cancelled here;
  //   - net::HttpServer and its TCPServerSocket were created on this thread and
  //     Chromium threading requires them to be destroyed on it too.
  server_thread_->task_runner()->PostTask(
      FROM_HERE, base::BindOnce([](AgentGateway* self) {
        // Cancel the poll timer (armed on this same IO thread in Start()).
        Scheduler::Get()->Stop();
        // Cancel the update-check timer (also armed on this IO thread in Start()).
        UpdateChecker::Get()->Stop();
        // Destroy the HttpServer + listening socket on their owning thread,
        // releasing port 9334.
        self->server_.reset();
      }, base::Unretained(this)));

  // Stop() posts the Quit and joins the thread. net::HttpServer uses async
  // (non-blocking) accept on the IO message loop, so the loop is not parked in a
  // blocking accept(): the Quit wakes it and the join returns cleanly once the
  // posted reset task above has drained.
  server_thread_->Stop();
  server_thread_.reset();

  StopAllAppRuntimeServers();

  // After this point GetInstance() returns null, so no late caller can touch the
  // now-destroyed server.
  g_instance = nullptr;
}

void AgentGateway::RebindServer() {
  // Must run on server_thread_: net::HttpServer + its TCPServerSocket are
  // IO-thread affine, and this is also where the PowerSuspendObserver fires.
  DCHECK(server_thread_->task_runner()->RunsTasksInCurrentSequence());

  // Destroy the old HttpServer + listening socket FIRST so the stale fd is
  // released before we try to bind again. On the sleep/wake path the kernel
  // has already invalidated the socket, but the net::HttpServer still owns it;
  // resetting here lets us re-listen on the SAME port instead of being pushed
  // to an ephemeral one because the old fd is lingering.
  server_.reset();

  auto socket = std::make_unique<net::TCPServerSocket>(nullptr,
                                                       net::NetLogSource());
  // Try the CURRENT/preferred port first to keep the gateway URL stable across
  // rebinds. Only publish port_ AFTER ListenWithAddressAndPort succeeds so the
  // UI thread never freezes an unbound or stale port during startup.
  const int cur = port_.load(std::memory_order_relaxed);
  const int target_port =
      cur > 0 ? cur : (preferred_port_ > 0 ? preferred_port_ : kDefaultPort);
  if (socket->ListenWithAddressAndPort("127.0.0.1", target_port, kBacklog) !=
      net::OK) {
    // Port taken (another Xplorer instance, or the old fd not yet released):
    // fall back to ephemeral. gateway.json is rewritten below so agents pick
    // up the new port.
    socket->ListenWithAddressAndPort("127.0.0.1", 0, kBacklog);
  }
  net::IPEndPoint addr;
  socket->GetLocalAddress(&addr);
  const int bound_port = addr.port();
  port_.store(bound_port, std::memory_order_release);
  server_ = std::make_unique<net::HttpServer>(std::move(socket), this);
  VLOG(1) << "AgentGateway listening on 127.0.0.1:" << bound_port;

  // Write a FIXED discovery file so any agent finds the gateway without
  // knowing the profile path or branding. This is the canonical way to
  // connect: read ~/.xplorer/gateway.json -> {port, token}. Solves the
  // "where is the token?" problem that trips agents up. Rewritten on every
  // rebind so a port change after sleep/wake is reflected for agents.
  base::FilePath dir = xplorer_paths::DataDir();
  if (!dir.empty()) {
    base::DictValue d;
    d.Set("port", bound_port);
    d.Set("token", token_);
    d.Set("url", "http://127.0.0.1:" + base::NumberToString(bound_port));
    d.Set("cdp_url", "ws://127.0.0.1:9333");
    d.Set("companion_url",
          "http://127.0.0.1:" + base::NumberToString(bound_port));
    std::string json;
    base::JSONWriter::Write(d, &json);
    base::WriteFile(dir.AppendASCII("gateway.json"), json);
  }
  WriteCompanionDiscovery(bound_port);
}

void AgentGateway::StartServerOnIOThread(int port) {
  preferred_port_ = port ? port : kDefaultPort;

  // Create the socket + server + discovery files. Factored into RebindServer()
  // so the sleep/wake OnResume() path can re-run exactly this after the
  // listening socket is invalidated.
  RebindServer();

  // Subscribe to power events so we recover from sleep/wake. The browser-
  // process PowerMonitor global is initialized long before the gateway starts,
  // so GetInstance() is valid here. Observer callbacks are delivered on the
  // sequence that registered — server_thread_ — but OnResume() still re-posts
  // RebindServer() (see there) to be robust to that contract.
  base::PowerMonitor::GetInstance()->AddPowerSuspendObserver(this);

  // The background-task scheduler is owned by the gateway (process-lifetime
  // singleton). Arm it here, on server_thread_, so its base::RepeatingTimer
  // runs on the gateway IO thread (the run machinery hops to the UI thread as
  // needed). Loads schedules.json and re-arms persisted jobs across restarts.
  // ONE-TIME only — NOT part of RebindServer(), so a sleep/wake rebind does
  // not re-arm the scheduler or re-clear env.
  ClearLeakedScheduledRunEnv();
  Scheduler::Get()->Start();

  // The in-app update checker is likewise owned by the gateway (process-lifetime
  // singleton). Arm it here, on server_thread_, so its base::RepeatingTimer runs
  // on the gateway IO thread (the HTTPS fetch/download/install hop to the UI
  // thread as needed). ONE-TIME only — NOT part of RebindServer(), so a
  // sleep/wake rebind does not re-arm it.
  UpdateChecker::Get()->Start();
}

void AgentGateway::OnSuspend() {
  // No teardown on suspend: the socket is already going away under us and we
  // recover on resume. Logging only so the recovery is traceable.
  VLOG(1) << "AgentGateway: system suspend";
}

void AgentGateway::OnResume() {
  // PowerSuspendObserver callbacks may be delivered on a sequence other than
  // server_thread_ (and on some platforms on the main/UI thread). RebindServer
  // touches server_ + the listening socket, which are IO-thread affine, so we
  // ALWAYS hop to server_thread_ rather than rebinding inline.
  VLOG(1) << "AgentGateway: system resume — rebinding listening socket";
  if (server_thread_) {
    server_thread_->task_runner()->PostTask(
        FROM_HERE, base::BindOnce(&AgentGateway::RebindServer,
                                  base::Unretained(this)));
  }
}

bool AgentGateway::CheckAuth(const net::HttpServerRequestInfo& info) {
  auto it = info.headers.find("authorization");
  return it != info.headers.end() && it->second == "Bearer " + token_;
}

namespace {
// Max accepted request body. Larger bodies get a 413 in OnHttpRequest; the
// per-connection read buffer is bounded just above this so anything past it
// closes cleanly instead of wedging the connection (the default 1 MB read
// buffer could hang on an oversized body).
// Logical request-body cap enforced in OnHttpRequest (clean 413). 4MB: image
// search legitimately POSTs base64 screenshots of a few MB (the panel downscales
// captures >1.8MB, which previously EXCEEDED the old 1MB cap here — captures in
// the 1-1.8MB window were being rejected/reset).
constexpr int kMaxRequestBodyBytes = 4 * 1024 * 1024;

constexpr char kScheduledAgentPrefix[] = "schedule:";
// Ad-hoc chat agent tabs are owned by "chat:<conv_id>". The per-agent tab group
// is titled by the conversation's topic (its persisted title) rather than the
// raw owner string, so the grouper can show a human-readable, rename-stable name.
constexpr char kChatAgentPrefix[] = "chat:";

bool IsScheduledAgentId(const std::string& agent_id) {
  return base::StartsWith(agent_id, kScheduledAgentPrefix);
}

// Returns the persisted conversation title (topic) for |conv_id|, or "" if none
// is set yet (or it's still the placeholder "New chat"). Read from the same
// sessions store the companion UI writes (LoadCompanionSessions()).
std::string LookupConversationTitle(const std::string& conv_id) {
  base::DictValue data = LoadCompanionSessions();
  const base::ListValue* convs = data.FindList("conversations");
  if (!convs)
    return std::string();
  for (const base::Value& v : *convs) {
    if (!v.is_dict())
      continue;
    const std::string* id = v.GetDict().FindString("id");
    if (!id || *id != conv_id)
      continue;
    const std::string* title = v.GetDict().FindString("title");
    if (title && !title->empty() && *title != "New chat")
      return *title;
    break;
  }
  return std::string();
}

// task_id is only stamped for scheduled agents (schedule:<job_id>). Ad-hoc chat
// agents must never inherit a stale X-Task-Id header from a prior scheduled run.
std::string ResolveTaskIdForAgent(const std::string& agent_id,
                                  const std::string& body_task_id,
                                  const std::string& header_task_id) {
  if (!IsScheduledAgentId(agent_id)) {
    return std::string();
  }
  if (!body_task_id.empty()) {
    return body_task_id;
  }
  if (!header_task_id.empty()) {
    return header_task_id;
  }
  return agent_id.substr(sizeof(kScheduledAgentPrefix) - 1);
}

// True when the tab is a normal user tab (not agent-owned, not a bookmark tab).
bool IsUnownedUserTab(const TabOwnership* own) {
  if (!own) {
    return true;
  }
  if (own->bookmark_node_id != 0) {
    return false;
  }
  return own->task_id.empty() && own->owner.empty();
}

// Agents may only drive tabs they (or their scheduled task) opened. User and
// sidebar-bookmark tabs are off limits — POST /tabs / xplorer_new_tab instead.
// Checks run BEFORE owner is stamped so a mistaken call cannot claim a tab.
bool AgentMayUseTab(const std::string& agent_id,
                    const TabOwnership* own,
                    const std::string& header_task_id,
                    base::DictValue* err) {
  if (agent_id.empty() || !own) {
    return true;
  }
  if (own->bookmark_node_id != 0) {
    err->Set("error",
             "cannot use a sidebar bookmark tab — use POST /tabs to open a "
             "new background tab");
    return false;
  }
  if (IsUnownedUserTab(own)) {
    err->Set("error",
             "cannot use a user tab — use POST /tabs (or xplorer_new_tab) to "
             "open a dedicated background tab");
    return false;
  }
  if (!own->task_id.empty() && !header_task_id.empty() &&
      own->task_id != header_task_id) {
    err->Set("error", "tab belongs to another scheduled task");
    return false;
  }
  if (!own->owner.empty() && own->owner != agent_id) {
    err->Set("error", "tab is owned by another agent");
    return false;
  }
  return true;
}

}  // namespace

void AgentGateway::OnConnect(int connection_id) {
  // The socket read buffer must be well ABOVE kMaxRequestBodyBytes: when a
  // request outgrows this buffer, net::HttpServer drops the connection before
  // OnHttpRequest ever runs — the client sees a raw reset instead of the clean
  // 413 below. 16MB headroom means bodies up to 16MB get the proper 413 and
  // only truly absurd payloads are reset. (The buffer grows on demand; the cap
  // costs nothing at idle.)
  server_->SetReceiveBufferSize(connection_id, 16 * 1024 * 1024);
}

void AgentGateway::OnHttpRequest(int connection_id,
                                 const net::HttpServerRequestInfo& info) {
  // Reject oversized request bodies up front: return 413 instead of slow-
  // processing or persisting garbage (pairs with the bounded read buffer).
  if (info.data.size() > static_cast<size_t>(kMaxRequestBodyBytes)) {
    net::HttpServerResponseInfo resp(net::HTTP_REQUEST_ENTITY_TOO_LARGE);
    resp.SetBody("{\"error\":\"request body too large\"}", "application/json");
    server_->SendResponse(connection_id, resp, TRAFFIC_ANNOTATION_FOR_TESTS);
    return;
  }

  // Native Grok UI + search/chat API (no auth — localhost browser UI only).
  if (GrokNative::TryHandleRequest(connection_id, info, server_.get(), port(),
                                   server_thread_->task_runner()))
    return;

  // Unauthenticated discovery: GET /  tells an agent how to authenticate,
  // without leaking the token. Lets a connecting agent orient itself.
  if (info.path == "/" || info.path == "/whoami") {
    net::HttpServerResponseInfo resp(net::HTTP_OK);
    resp.SetBody(
        "{\"service\":\"xplorer-agent-gateway\",\"auth\":\"Bearer token from "
        "~/.xplorer/gateway.json\",\"docs\":\"https://github.com/daniel-farina/"
        "xplorer/blob/master/AGENTS.md\"}",
        "application/json");
    server_->SendResponse(connection_id, resp, TRAFFIC_ANNOTATION_FOR_TESTS);
    return;
  }
  if (!CheckAuth(info)) {
    // 401 (not 404) with a body that says exactly how to authenticate — a 404
    // here made agents think the API was missing and gave up.
    net::HttpServerResponseInfo resp(net::HTTP_UNAUTHORIZED);
    resp.SetBody(
        "{\"error\":\"missing or invalid bearer token\",\"fix\":\"read token "
        "from ~/.xplorer/gateway.json and send 'Authorization: Bearer "
        "<token>'\"}",
        "application/json");
    server_->SendResponse(connection_id, resp, TRAFFIC_ANNOTATION_FOR_TESTS);
    return;
  }
  // Command execution must happen on the UI thread; hop and reply async.
  content::GetUIThreadTaskRunner({})->PostTask(
      FROM_HERE, base::BindOnce(&AgentGateway::RouteRequest,
                                weak_factory_.GetWeakPtr(), connection_id,
                                info));
}

void AgentGateway::RouteRequest(int connection_id,
                                const net::HttpServerRequestInfo& info) {
  // Routing table: see header comment. Tab ids are TabStripModel indices
  // qualified by browser session id, e.g. "12:3".
  std::vector<std::string> parts = base::SplitString(
      info.path, "/", base::TRIM_WHITESPACE, base::SPLIT_WANT_NONEMPTY);

  const bool is_ws = info.headers.contains("x-xplorer-ws");
  auto make_reply = [weak = weak_factory_.GetWeakPtr(), connection_id, is_ws]() {
    return base::BindOnce(
        [](base::WeakPtr<AgentGateway> self, int cid, bool ws,
           base::DictValue d) {
          if (!self || !self->server_thread_)
            return;
          std::string json;
          base::JSONWriter::Write(d, &json);
          self->metrics_.bytes_out += static_cast<int64_t>(json.size());
          AgentGateway* raw = self.get();
          self->server_thread_->task_runner()->PostTask(
              FROM_HERE,
              base::BindOnce(
                  [](AgentGateway* gw, int cid, bool ws, std::string body) {
                    if (!gw->server_)
                      return;
                    if (ws) {
                      gw->server_->SendOverWebSocket(
                          cid, body, TRAFFIC_ANNOTATION_FOR_TESTS);
                    } else {
                      gw->server_->Send200(cid, body, "application/json",
                                           TRAFFIC_ANNOTATION_FOR_TESTS);
                    }
                  },
                  base::Unretained(raw), cid, ws, std::move(json)));
        },
        weak, connection_id, is_ws);
  };
  auto reply = make_reply();

  // Count every request flowing through the gateway.
  metrics_.requests++;
  metrics_.bytes_in += static_cast<int64_t>(info.data.size());

  // Agent identity + model: any request may carry "X-Agent-Id" / "X-Agent-Model"
  // to declare who is acting and which model. Header names arrive lowercased.
  std::string agent_id;
  if (auto it = info.headers.find("x-agent-id"); it != info.headers.end())
    agent_id = it->second;
  if (!agent_id.empty())
    metrics_.agent = agent_id;
  if (auto it = info.headers.find("x-agent-model"); it != info.headers.end())
    metrics_.model = it->second;

  // GET /stats — live metrics (also rendered in the in-tab HUD).
  if (parts.size() == 1 && parts[0] == "stats") {
    std::move(reply).Run(metrics_.ToDict());
    return;
  }

  // POST /api/debug/rebind — force a listening-socket rebind (auth-required;
  // we only reach RouteRequest after CheckAuth passed in OnHttpRequest). This
  // exercises the same code path as sleep/wake recovery without a real sleep,
  // so we can verify the gateway re-listens. Hops to server_thread_ because
  // RebindServer touches the IO-thread-affine socket/server_. Replies with the
  // CURRENT port_ (the rebind runs async, but it keeps the same port unless
  // it's still held, in which case the client should re-read gateway.json).
  if (parts.size() == 3 && parts[0] == "api" && parts[1] == "debug" &&
      parts[2] == "rebind" && info.method == "POST") {
    // Delay the rebind so THIS response flushes and its connection closes first.
    // server_.reset() inside RebindServer() tears down all live connections; if
    // it ran before the pending response send (queued on this same IO sequence)
    // it would drop the reply and operate on a stale connection id. A real
    // OnResume() has no in-flight response, so the delay makes the test match it.
    server_thread_->task_runner()->PostDelayedTask(
        FROM_HERE,
        base::BindOnce(&AgentGateway::RebindServer, base::Unretained(this)),
        base::Seconds(1));
    base::DictValue d;
    d.Set("ok", true);
    d.Set("port", port());
    std::move(reply).Run(std::move(d));
    return;
  }

  // POST /focus {"owner": "<agent_id>", "conv_id"?} — user-only grant of the
  // foreground to one agent task (G5: deliberate foreground only). Empty/absent
  // owner resets focus to the user. An agent request (carrying X-Agent-Id) may
  // NOT call this — only the user-driven sidebar UI (no X-Agent-Id) can, so an
  // agent can never grant itself focus.
  if (parts.size() == 1 && parts[0] == "focus" && info.method == "POST") {
    base::DictValue d;
    if (!agent_id.empty()) {
      d.Set("error", "focus grant is user-only");
    } else {
      auto body = base::JSONReader::ReadDict(info.data, base::JSON_PARSE_RFC);
      const std::string* owner = body ? body->FindString("owner") : nullptr;
      const std::string* conv_id = body ? body->FindString("conv_id") : nullptr;
      if (owner && !owner->empty()) {
        FocusArbiter::Get()->SetOwner(*owner,
                                      conv_id ? *conv_id : std::string());
      } else {
        FocusArbiter::Get()->ResetToUser();
      }
      d.Set("ok", true);
      d.Set("owner", FocusArbiter::Get()->owner());
    }
    std::move(reply).Run(std::move(d));
    return;
  }

  auto browser_reply = base::BindOnce(
      [](base::WeakPtr<AgentGateway> self, int cid, decltype(reply) reply,
         base::DictValue d) {
        if (!self)
          return;
        std::move(reply).Run(std::move(d));
      },
      weak_factory_.GetWeakPtr(), connection_id, std::move(reply));

  // GET /bookmarks — full bookmark tree (bar + other).
  if (parts.size() == 1 && parts[0] == "bookmarks" && info.method == "GET") {
    BrowserApi::ListBookmarks(std::move(browser_reply));
    return;
  }
  // POST /bookmarks {"url", "title", "parent_id"?}
  if (parts.size() == 1 && parts[0] == "bookmarks" && info.method == "POST") {
    auto body = base::JSONReader::ReadDict(info.data, base::JSON_PARSE_RFC);
    const std::string* url = body ? body->FindString("url") : nullptr;
    const std::string* title = body ? body->FindString("title") : nullptr;
    const std::string* parent = body ? body->FindString("parent_id") : nullptr;
    BrowserApi::AddBookmark(url ? *url : "", title ? *title : "",
                            parent ? *parent : "", std::move(browser_reply));
    return;
  }
  // DELETE /bookmarks/{id}
  if (parts.size() == 2 && parts[0] == "bookmarks" && info.method == "DELETE") {
    BrowserApi::RemoveBookmark(parts[1], std::move(browser_reply));
    return;
  }
  // GET/POST /history — recent visits; body {"query","limit"} on POST.
  if (parts.size() == 1 && parts[0] == "history" &&
      (info.method == "GET" || info.method == "POST")) {
    std::string query;
    int limit = 50;
    if (auto body = base::JSONReader::ReadDict(info.data, base::JSON_PARSE_RFC)) {
      if (const std::string* q = body->FindString("query"))
        query = *q;
      if (std::optional<int> lim = body->FindInt("limit"))
        limit = *lim;
    }
    BrowserApi::QueryHistory(query, limit, std::move(browser_reply));
    return;
  }
  // GET /theme / POST /theme {"color_scheme": "dark"|"light"|"system"}
  if (parts.size() == 1 && parts[0] == "theme") {
    if (info.method == "GET") {
      BrowserApi::GetTheme(std::move(browser_reply));
      return;
    }
    if (info.method == "POST") {
      auto body = base::JSONReader::ReadDict(info.data, base::JSON_PARSE_RFC);
      const std::string* scheme =
          body ? body->FindString("color_scheme") : nullptr;
      BrowserApi::SetTheme(scheme ? *scheme : "system",
                           std::move(browser_reply));
      return;
    }
  }
  // POST /browser/organize-tabs — heuristic native tab grouping.
  if (parts.size() == 2 && parts[0] == "browser" &&
      parts[1] == "organize-tabs" && info.method == "POST") {
    BrowserApi::OrganizeTabs(std::move(browser_reply));
    return;
  }

  // POST /tabs/group {"tab_ids": [...], "title": "..."}
  if (parts.size() == 2 && parts[0] == "tabs" && parts[1] == "group" &&
      info.method == "POST") {
    auto body = base::JSONReader::ReadDict(info.data, base::JSON_PARSE_RFC);
    std::vector<std::string> ids;
    if (body) {
      if (const base::ListValue* list = body->FindList("tab_ids")) {
        for (const auto& v : *list) {
          if (v.is_string())
            ids.push_back(v.GetString());
        }
      }
    }
    const std::string* title = body ? body->FindString("title") : nullptr;
    BrowserApi::GroupTabs(ids, title ? *title : "", std::move(browser_reply));
    return;
  }

  if (parts.empty() || parts[0] != "tabs") {
    base::DictValue err;
    err.Set("error", "unknown route");
    std::move(browser_reply).Run(std::move(err));
    return;
  }

  // Re-bind reply for tab routes (browser_reply consumed the original).
  reply = make_reply();

  // GET /tabs — enumerate with full per-tab context for the agent.
  if (parts.size() == 1 && info.method == "GET") {
    base::ListValue tabs;
    for (BrowserWindowInterface* browser : GetAllBrowserWindowInterfaces()) {
      TabStripModel* model = browser->GetTabStripModel();
      content::WebContents* active = model->GetActiveWebContents();
      for (int i = 0; i < model->count(); ++i) {
        content::WebContents* wc = model->GetWebContentsAt(i);
        base::DictValue t;
        t.Set("id",
              base::NumberToString(browser->GetSessionID().id()) + ":" +
                  base::NumberToString(i));
        t.Set("url", wc->GetLastCommittedURL().spec());
        t.Set("title", base::UTF16ToUTF8(wc->GetTitle()));
        // Context: is this the focused tab, and is it still loading?
        t.Set("active", wc == active);
        t.Set("loading", wc->IsLoading());
        t.Set("audible", wc->IsCurrentlyAudible());
        // Ownership: which agent owns this tab (empty == user/unowned).
        TabOwnership* own = TabOwnership::Get(wc);
        t.Set("owner", own ? own->owner : std::string());
        t.Set("label", own ? own->label : std::string());
        t.Set("task_id", own ? own->task_id : std::string());
        t.Set("background", own ? own->background : false);
        t.Set("bookmark", own && own->bookmark_node_id != 0);
        t.Set("mine", own && !agent_id.empty() && own->owner == agent_id);
        // Group: the native tab group (if any) with its CURRENT title, so
        // agents can see the existing organization (and tests can assert on
        // group titles, e.g. the Bookmarks header self-heal).
        if (model->group_model()) {
          std::optional<tab_groups::TabGroupId> gid = model->GetTabGroupForTab(i);
          if (gid.has_value()) {
            const TabGroup* group = model->group_model()->GetTabGroup(*gid);
            t.Set("group", gid->ToString());
            t.Set("group_title",
                  group && group->visual_data()
                      ? base::UTF16ToUTF8(group->visual_data()->title())
                      : std::string());
          }
        }
        tabs.Append(std::move(t));
      }
    }
    base::DictValue d;
    d.Set("tabs", std::move(tabs));
    d.Set("agent_id", agent_id);
    std::move(reply).Run(std::move(d));
    return;
  }

  // POST /tabs — open a NEW tab, owned by the requesting agent. This is how an
  // agent isolates a new request: call POST /tabs to get its own tab instead
  // of navigating (and clobbering) one already in use by the user/another agent.
  if (parts.size() == 1 && info.method == "POST") {
    auto body = base::JSONReader::ReadDict(info.data, base::JSON_PARSE_RFC);
    const std::string* url = body ? body->FindString("url") : nullptr;
    const std::string* owner = body ? body->FindString("owner") : nullptr;
    const std::string* label = body ? body->FindString("label") : nullptr;
    const std::string* task_id = body ? body->FindString("task_id") : nullptr;
    std::string header_task_id;
    if (auto it = info.headers.find("x-task-id"); it != info.headers.end())
      header_task_id = it->second;
    std::string effective_task_id = ResolveTaskIdForAgent(
        agent_id, task_id ? *task_id : std::string(), header_task_id);
    // Background by default: agent tabs must never steal the user's focus.
    // {"focus": true} is honored ONLY if the focus arbiter currently permits it
    // (a live user grant). Otherwise it is downgraded to a background open — an
    // agent cannot foreground a new tab on its own. This closes the
    // focus:true-bypasses-the-arbiter hole.
    const bool focus_requested = body && body->FindBool("focus").value_or(false);
    const bool focus =
        focus_requested && FocusArbiter::Get()->MayActivate(agent_id);
    NavigateParams params(ProfileManager::GetLastUsedProfile(),
                          GURL(url ? *url : "about:blank"),
                          ui::PAGE_TRANSITION_TYPED);
    // NEW_BACKGROUND_TAB: Chromium clears ADD_ACTIVE and creates the contents
    // initially_hidden, so the active index never moves and the window is not
    // raised. (Falls back to foreground only on an empty strip — see scheduler
    // window-pinning; an agent POST during a live session always has a
    // non-empty last-used window, so it stays background.)
    params.disposition = focus ? WindowOpenDisposition::NEW_FOREGROUND_TAB
                               : WindowOpenDisposition::NEW_BACKGROUND_TAB;
    Navigate(&params);
    base::DictValue d;
    d.Set("ok", true);
    // Stamp ownership on the freshly created tab so future GET /tabs shows it.
    if (params.navigated_or_inserted_contents) {
      TabOwnership* own =
          TabOwnership::GetOrCreate(params.navigated_or_inserted_contents);
      std::string effective_owner = owner ? *owner : agent_id;
      if (!IsScheduledAgentId(agent_id) &&
          base::StartsWith(effective_owner, kScheduledAgentPrefix)) {
        effective_owner = agent_id.empty() ? "mcp" : agent_id;
      }
      own->owner = effective_owner;
      // Prefer an explicit body label; otherwise, for chat-owned tabs, derive
      // the label from the conversation's topic so the per-agent tab group is
      // titled by what the chat is about (own->owner is "chat:<conv_id>").
      if (label && !label->empty()) {
        own->label = *label;
      } else if (base::StartsWith(own->owner, kChatAgentPrefix)) {
        own->label = LookupConversationTitle(
            own->owner.substr(sizeof(kChatAgentPrefix) - 1));
      }
      if (!effective_task_id.empty()) {
        own->task_id = effective_task_id;
      } else {
        own->task_id.clear();
      }
      own->background = !focus;
      d.Set("owner", own->owner);
      if (IsScheduledTaskTab(own)) {
        d.Set("task_id", own->task_id);
        // Scheduled-task tabs are VISIBLE in the strip (under the "Scheduled task
        // tabs" group) like agent tabs — they still open in the background (no
        // focus steal: NEW_BACKGROUND_TAB + own->background above), but the user
        // can see and click them to inspect what a job did. (Previously the row
        // was force-hidden, which made the group show a count with no visible tab.)
      }
    }
    std::move(reply).Run(std::move(d));
    return;
  }

  // /tabs/{id}/{verb}
  content::WebContents* wc = nullptr;
  if (parts.size() >= 2) {
    std::vector<std::string> id = base::SplitString(
        parts[1], ":", base::TRIM_WHITESPACE, base::SPLIT_WANT_NONEMPTY);
    int sid = 0, index = 0;
    if (id.size() == 2 && base::StringToInt(id[0], &sid) &&
        base::StringToInt(id[1], &index)) {
      for (BrowserWindowInterface* browser :
           GetAllBrowserWindowInterfaces()) {
        if (browser->GetSessionID().id() == sid && index >= 0 &&
            index < browser->GetTabStripModel()->count()) {
          wc = browser->GetTabStripModel()->GetWebContentsAt(index);
        }
      }
    }
  }
  if (!wc) {
    base::DictValue err;
    err.Set("error", "tab not found");
    std::move(reply).Run(std::move(err));
    return;
  }

  // DELETE /tabs/{id} — close tab.
  if (parts.size() == 2 && info.method == "DELETE") {
    BrowserApi::CloseTab(parts[1],
                         base::BindOnce([](decltype(reply) r, base::DictValue d) {
                           std::move(r).Run(std::move(d));
                         }, std::move(reply)));
    return;
  }

  // POST /tabs/{id}/activate — focus a tab.
  if (parts.size() > 2 && parts[2] == "activate" && info.method == "POST") {
    // Focus arbitration: an agent may foreground a tab only if it holds the
    // current grant (set via the user-only POST /focus). The user/UI (no
    // X-Agent-Id) is always allowed. This is the gate that stops agents from
    // stealing focus or fighting over the active tab.
    if (!FocusArbiter::Get()->MayActivate(agent_id)) {
      base::DictValue err;
      err.Set("error", "focus denied: another activity owns focus");
      std::move(reply).Run(std::move(err));
      return;
    }
    BrowserApi::ActivateTab(parts[1],
                            base::BindOnce([](decltype(reply) r, base::DictValue d) {
                              std::move(r).Run(std::move(d));
                            }, std::move(reply)));
    return;
  }
  // POST /tabs/{id}/split {"layout": "side_by_side"|"stacked"}
  if (parts.size() > 2 && parts[2] == "split" && info.method == "POST") {
    // Split activates the tab, so it is gated by the same focus arbitration.
    if (!FocusArbiter::Get()->MayActivate(agent_id)) {
      base::DictValue err;
      err.Set("error", "focus denied: another activity owns focus");
      std::move(reply).Run(std::move(err));
      return;
    }
    auto body = base::JSONReader::ReadDict(info.data, base::JSON_PARSE_RFC);
    const std::string* layout = body ? body->FindString("layout") : nullptr;
    BrowserApi::SplitTab(parts[1], layout ? *layout : "side_by_side",
                         base::BindOnce([](decltype(reply) r, base::DictValue d) {
                           std::move(r).Run(std::move(d));
                         }, std::move(reply)));
    return;
  }
  // POST /tabs/{id}/own — claim/label an existing tab. Lets an agent take
  // ownership of a tab the user (or another agent) created, or relabel its
  // own. Handled here without a CDP session since it only stamps metadata.
  if (parts.size() > 2 && parts[2] == "own") {
    auto body = base::JSONReader::ReadDict(info.data, base::JSON_PARSE_RFC);
    const std::string* owner = body ? body->FindString("owner") : nullptr;
    const std::string* label = body ? body->FindString("label") : nullptr;
    TabOwnership* own = TabOwnership::GetOrCreate(wc);
    if (!agent_id.empty()) {
      if (own->bookmark_node_id != 0 ||
          (!own->owner.empty() && own->owner != agent_id)) {
        base::DictValue err;
        err.Set("error", "tab cannot be claimed by this agent");
        std::move(reply).Run(std::move(err));
        return;
      }
    }
    own->owner = owner ? *owner : agent_id;
    if (label)
      own->label = *label;
    base::DictValue d;
    d.Set("owner", own->owner);
    d.Set("label", own->label);
    std::move(reply).Run(std::move(d));
    return;
  }

  // Sessions are cached per-connection in ws mode; HTTP mode is one-shot.
  auto session = std::make_unique<AgentSession>(wc);
  AgentSession* s = session.get();
  // Keep the session alive until the callback fires; also tally this tab's
  // outbound bytes for its HUD (guarded by a WeakPtr in case the tab closes).
  const std::string verb_for_hud = parts.size() > 2 ? parts[2] : "";
  auto done = base::BindOnce(
      [](std::unique_ptr<AgentSession>, base::WeakPtr<AgentGateway> self,
         base::WeakPtr<content::WebContents> wcw, std::string verb,
         decltype(reply) reply, base::DictValue d) {
        if (wcw) {
          std::string j;
          base::JSONWriter::Write(d, &j);
          TabOwnership::GetOrCreate(wcw.get())->bytes_out +=
              static_cast<int64_t>(j.size());
          // Refresh the HUD AFTER the action completes (so for navigate it
          // lands on the freshly-loaded page, not the one being torn down).
          // Skip screenshot so the overlay isn't captured.
          if (self && verb != "screenshot")
            self->PokeHud(wcw.get());
        }
        std::move(reply).Run(std::move(d));
      },
      std::move(session), weak_factory_.GetWeakPtr(), wc->GetWeakPtr(),
      verb_for_hud, std::move(reply));

  const std::string verb = parts.size() > 2 ? parts[2] : "";
  auto body = base::JSONReader::ReadDict(info.data, base::JSON_PARSE_RFC);
  auto str = [&](const char* k) {
    const std::string* v = body ? body->FindString(k) : nullptr;
    return v ? *v : std::string();
  };

  std::string header_task_id;
  if (auto it = info.headers.find("x-task-id"); it != info.headers.end())
    header_task_id = it->second;

  // Per-tab metrics + identity: the HUD on this tab reflects only the agent
  // driving THIS tab, not a global blend across agents.
  TabOwnership* tm = TabOwnership::GetOrCreate(wc);
  if (!agent_id.empty()) {
    base::DictValue err;
    if (!AgentMayUseTab(agent_id, tm, header_task_id, &err)) {
      std::move(done).Run(std::move(err));
      return;
    }
    if (tm->owner.empty()) {
      tm->owner = agent_id;
    }
    const std::string resolved_task_id =
        ResolveTaskIdForAgent(agent_id, std::string(), header_task_id);
    if (tm->task_id.empty() && !resolved_task_id.empty()) {
      tm->task_id = resolved_task_id;
    }
  }
  tm->requests++;
  tm->bytes_in += static_cast<int64_t>(info.data.size());
  if (auto it = info.headers.find("x-agent-model"); it != info.headers.end())
    tm->model = it->second;
  tm->last_action = verb;

  metrics_.last_action = verb;
  if (verb == "navigate") {
    metrics_.navigations++; tm->navigations++;
    s->Navigate(str("url"), std::move(done));
  } else if (verb == "text") {
    metrics_.reads++; tm->reads++;
    s->ExtractText(std::move(done));
  } else if (verb == "axtree") {
    metrics_.reads++; tm->reads++;
    s->AXTree(std::move(done));
  } else if (verb == "screenshot") {
    metrics_.screenshots++; tm->screenshots++;
    s->Screenshot(std::move(done));
  } else if (verb == "click") {
    metrics_.clicks++; tm->clicks++;
    s->Click(str("selector"), std::move(done));
  } else if (verb == "type") {
    metrics_.types++; tm->types++;
    s->Type(str("selector"), str("text"), std::move(done));
  } else if (verb == "press") {
    metrics_.presses++; tm->presses++;
    s->Press(str("key"), std::move(done));
  } else if (verb == "eval") {
    metrics_.evals++; tm->evals++;
    s->Eval(str("expression"), std::move(done));
  } else {
    base::DictValue err;
    err.Set("error", "unknown verb");
    std::move(done).Run(std::move(err));
    return;
  }
  // HUD refresh now happens in the |done| callback above, after the action
  // completes — so navigations re-show it on the loaded page.
}

void AgentGateway::OnWebSocketRequest(int connection_id,
                                      const net::HttpServerRequestInfo& info) {
  if (!CheckAuth(info)) {
    server_->Close(connection_id);
    return;
  }
  server_->AcceptWebSocket(connection_id, info,
                           TRAFFIC_ANNOTATION_FOR_TESTS);
}

void AgentGateway::OnWebSocketMessage(int connection_id, std::string data) {
  // WS frames carry the same JSON commands as HTTP bodies plus an "id" and
  // "tab"/"verb" fields; replies echo the id. Routing shares RouteRequest
  // via a synthesized request. (Streaming page events: future work.)
  net::HttpServerRequestInfo synthetic;
  auto msg = base::JSONReader::ReadDict(data, base::JSON_PARSE_RFC);
  if (!msg)
    return;
  const std::string* tab = msg->FindString("tab");
  const std::string* verb = msg->FindString("verb");
  synthetic.method = "POST";
  synthetic.path = "/tabs/" + (tab ? *tab : "") + "/" + (verb ? *verb : "");
  synthetic.headers["x-xplorer-ws"] = "1";
  base::JSONWriter::Write(*msg, &synthetic.data);
  content::GetUIThreadTaskRunner({})->PostTask(
      FROM_HERE, base::BindOnce(&AgentGateway::RouteRequest,
                                weak_factory_.GetWeakPtr(), connection_id,
                                synthetic));
}

void AgentGateway::OnClose(int connection_id) {
  ws_sessions_.erase(connection_id);
}

base::DictValue AgentGateway::Metrics::ToDict() const {
  base::DictValue d;
  d.Set("model", model.empty() ? "AI agent" : model);
  d.Set("agent", agent);
  d.Set("requests", static_cast<int>(requests));
  d.Set("kb_in", static_cast<double>(bytes_in) / 1024.0);
  d.Set("kb_out", static_cast<double>(bytes_out) / 1024.0);
  d.Set("navigations", static_cast<int>(navigations));
  d.Set("clicks", static_cast<int>(clicks));
  d.Set("types", static_cast<int>(types));
  d.Set("presses", static_cast<int>(presses));
  d.Set("reads", static_cast<int>(reads));
  d.Set("screenshots", static_cast<int>(screenshots));
  d.Set("evals", static_cast<int>(evals));
  d.Set("last_action", last_action);
  return d;
}

namespace {

// A self-contained, idempotent HUD injected into any tab an agent controls.
// Renders a colorful animated pixel badge ("controlled by <model>") top-right
// and a live metrics strip along the bottom. Marked data-xplorer-hud so the
// gateway's own text extraction / observe skip it. Re-running just refreshes
// the stats (passed as a JSON object literal) — the animation keeps running.
std::string BuildHudJs(const std::string& stats_json) {
  return R"JS((function(S){
  // Ensure the highlight visualizer exists (also defined by click/read evals).
  if(!window.__xplorerHL){
    const HC=document.createElement('div');HC.setAttribute('data-xplorer-hud','1');
    HC.style.cssText='all:initial;position:fixed;inset:0;pointer-events:none;z-index:2147483646';
    (document.documentElement||document.body).appendChild(HC);
    const COL={click:'#ff3da6',type:'#3da6ff',read:'#36e07f',scan:'#67e8ff',link:'#ffd23d'};
    window.__xplorerHL=(x,y,w,h,kind)=>{try{if(localStorage.getItem('__xplorer_hl')==='off')return;}catch(e){}
      if(w<=0||h<=0)return;const c=COL[kind]||'#fff';const b=document.createElement('div');
      b.style.cssText='position:fixed;left:'+x+'px;top:'+y+'px;width:'+w+'px;height:'+h+'px;'+
        'border:2px solid '+c+';border-radius:4px;box-sizing:border-box;box-shadow:0 0 12px '+c+';'+
        'background:'+c+'1f;pointer-events:none;transition:opacity .7s ease;opacity:.95;';
      HC.appendChild(b);setTimeout(()=>{b.style.opacity='0';},kind==='scan'?450:600);
      setTimeout(()=>{b.remove();},1300);};
  }
  const ID='__xplorer_hud';
  let host=document.getElementById(ID);
  if(!host){
    host=document.createElement('div');
    host.id=ID; host.setAttribute('data-xplorer-hud','1');
    host.style.cssText='all:initial;position:fixed;inset:0;pointer-events:none;z-index:2147483647;';
    (document.documentElement||document.body).appendChild(host);
    const root=host.attachShadow?host.attachShadow({mode:'closed'}):host;
    const wrap=document.createElement('div');
    wrap.innerHTML=`
      <style>
        .badge{position:fixed;top:12px;right:12px;display:flex;align-items:center;gap:8px;
          font:600 12px/1.2 -apple-system,system-ui,sans-serif;color:#e8ecff;
          background:rgba(20,16,46,.82);backdrop-filter:blur(8px);
          border:1px solid rgba(150,130,255,.45);border-radius:10px;padding:6px 10px;
          box-shadow:0 4px 20px rgba(80,40,160,.4);}
        .badge canvas{border-radius:5px;display:block;image-rendering:pixelated;}
        .badge{pointer-events:auto;}
        .dot{width:7px;height:7px;border-radius:50%;background:#67e8ff;
          box-shadow:0 0 8px #67e8ff;animation:p 1.1s infinite;}
        @keyframes p{0%,100%{opacity:1}50%{opacity:.25}}
        .set{cursor:pointer;background:rgba(103,232,255,.12);color:#cdd6ff;
          border:1px solid rgba(150,130,255,.5);border-radius:6px;
          font:600 10px -apple-system,system-ui,sans-serif;padding:3px 7px;
          margin-left:2px;}
        .set:hover{background:rgba(103,232,255,.25);}
        .bar{position:fixed;left:0;right:0;bottom:0;display:flex;gap:18px;
          align-items:center;font:500 11px/1 ui-monospace,Menlo,monospace;
          color:#cdd6ff;background:linear-gradient(90deg,rgba(18,14,40,.94),rgba(40,20,70,.94));
          border-top:1px solid rgba(150,130,255,.4);padding:7px 14px;}
        .bar b{color:#9b8cff;font-weight:700;} .bar .v{color:#fff;}
        .spark{color:#67e8ff;}
      </style>
      <div class="badge"><canvas width="22" height="22"></canvas>
        <span class="dot"></span><span class="lbl"></span>
        <button class="set" title="Toggle highlighting of what the agent clicks/reads"></button></div>
      <div class="bar"></div>`;
    root.appendChild(wrap);
    host.__root=root;
    // Settings toggle: highlights on/off (on by default), stored per-site.
    const setBtn=root.querySelector('.set');
    const sync=()=>{let off=false;try{off=localStorage.getItem('__xplorer_hl')==='off';}catch(e){}
      setBtn.textContent=off?'✦ highlights off':'✦ highlights on';
      setBtn.style.opacity=off?'.55':'1';};
    setBtn.addEventListener('click',()=>{try{const off=localStorage.getItem('__xplorer_hl')==='off';
      localStorage.setItem('__xplorer_hl',off?'on':'off');}catch(e){}sync();});
    sync();
    // colorful pixel animation (pauses automatically when idle to save CPU/GPU)
    const cv=root.querySelector('canvas'),ctx=cv.getContext('2d'),N=11,P=2;
    let f=0;
    host.__draw=function draw(){
      if(Date.now()-host.__last>4000){host.__raf=0;return;}
      for(let y=0;y<N;y++)for(let x=0;x<N;x++){
        const h=((x*7+y*13+f*4)%360);
        ctx.fillStyle='hsl('+h+',90%,'+(45+30*Math.sin((x+y+f/6)))+'%)';
        ctx.fillRect(x*P,y*P,P,P);
      }
      f++; host.__raf=requestAnimationFrame(draw);
    };
    host.__last=Date.now();
    host.__draw();
    // The HUD PERSISTS — it never disappears when the agent stops. Instead it
    // flips a live/idle indicator so the last metrics stay on screen.
    setInterval(()=>{
      const idle=Date.now()-host.__last>4000;
      const sp=root.querySelector('.spark'),dot=root.querySelector('.dot');
      if(sp){sp.textContent=idle?'◾ idle':'◼ live';
        sp.style.color=idle?'#8a93bf':'#67e8ff';}
      if(dot){dot.style.animation=idle?'none':'p 1.1s infinite';
        dot.style.background=idle?'#8a93bf':'#67e8ff';
        dot.style.boxShadow=idle?'none':'0 0 8px #67e8ff';}
    },1200);
  }
  const root=host.__root; host.__last=Date.now(); host.style.opacity='1';
  if(!host.__raf&&host.__draw)host.__draw();
  root.querySelector('.lbl').textContent='🤖 '+(S.model||'AI agent')+
    (S.agent?'  ·  '+S.agent:'');
  const kb=n=>n.toFixed(n<10?2:0);
  root.querySelector('.bar').innerHTML=
    '<b>XPLORER</b> <span class="spark">▮ live</span>'+
    '<span><b>calls</b> <span class="v">'+S.requests+'</span></span>'+
    '<span><b>↓</b> <span class="v">'+kb(S.kb_in)+'KB</span></span>'+
    '<span><b>↑</b> <span class="v">'+kb(S.kb_out)+'KB</span></span>'+
    '<span><b>nav</b> <span class="v">'+S.navigations+'</span></span>'+
    '<span><b>clicks</b> <span class="v">'+S.clicks+'</span></span>'+
    '<span><b>typed</b> <span class="v">'+S.types+'</span></span>'+
    '<span><b>keys</b> <span class="v">'+S.presses+'</span></span>'+
    '<span><b>reads</b> <span class="v">'+S.reads+'</span></span>'+
    '<span><b>shots</b> <span class="v">'+S.screenshots+'</span></span>'+
    '<span style="margin-left:auto;opacity:.7">last: '+(S.last_action||'-')+'</span>';
})JS" + std::string(")(") + stats_json + ")";
}

}  // namespace

void AgentGateway::PokeHud(content::WebContents* wc) {
  // Build the HUD from THIS tab's own counters/identity, not the global blend.
  TabOwnership* t = TabOwnership::GetOrCreate(wc);
  base::DictValue d;
  d.Set("model", t->model.empty() ? "AI agent" : t->model);
  d.Set("agent", t->owner);
  d.Set("requests", static_cast<int>(t->requests));
  d.Set("kb_in", static_cast<double>(t->bytes_in) / 1024.0);
  d.Set("kb_out", static_cast<double>(t->bytes_out) / 1024.0);
  d.Set("navigations", static_cast<int>(t->navigations));
  d.Set("clicks", static_cast<int>(t->clicks));
  d.Set("types", static_cast<int>(t->types));
  d.Set("presses", static_cast<int>(t->presses));
  d.Set("reads", static_cast<int>(t->reads));
  d.Set("screenshots", static_cast<int>(t->screenshots));
  d.Set("evals", static_cast<int>(t->evals));
  d.Set("last_action", t->last_action);
  std::string stats;
  base::JSONWriter::Write(d, &stats);
  std::string js = BuildHudJs(stats);
  auto session = std::make_unique<AgentSession>(wc);
  AgentSession* s = session.get();
  s->Eval(js, base::BindOnce([](std::unique_ptr<AgentSession>,
                                base::DictValue) {},
                             std::move(session)));
}

}  // namespace agent_gateway
