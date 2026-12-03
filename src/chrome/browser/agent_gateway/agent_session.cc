// Copyright 2026 The Xplorer Authors.
// Use of this source code is governed by a BSD-style license.

#include "chrome/browser/agent_gateway/agent_session.h"

#include <utility>

#include <memory>

#include "chrome/browser/agent_gateway/tab_screenshot.h"

#include "base/containers/span.h"
#include "base/functional/bind.h"
#include "base/functional/callback_helpers.h"
#include "base/json/json_reader.h"
#include "base/no_destructor.h"
#include "base/json/json_writer.h"
#include "base/json/string_escape.h"
#include "base/location.h"
#include "base/strings/string_number_conversions.h"
#include "base/task/sequenced_task_runner.h"
#include "base/time/time.h"
#include "content/public/browser/devtools_agent_host.h"
#include "content/public/browser/web_contents.h"
#include "ui/gfx/geometry/size.h"

namespace agent_gateway {

namespace {

// Readability-style extraction run in the page. Strips chrome, nav, ads;
// returns title + main text. Kept dependency-free so it works on any page.
constexpr char kExtractTextJs[] = R"js(
(() => {
  const kill = 'script,style,noscript,svg,nav,footer,header,aside,iframe';
  const doc = document.cloneNode(true);
  doc.querySelectorAll(kill).forEach(n => n.remove());
  const main = doc.querySelector('main,article,[role=main]') || doc.body;
  const text = (main ? main.innerText : '').replace(/\n{3,}/g, '\n\n').trim();
  // Show the agent the region it's reading.
  if (main && window.__xplorerHL) { const r = main.getBoundingClientRect();
    window.__xplorerHL(r.x, r.y, r.width, Math.min(r.height, innerHeight), 'read'); }
  return JSON.stringify({title: document.title, url: location.href, text});
})()
)js";

// Defines window.__xplorerHL once: a live "agent is looking here" visualizer.
// Draws a transient, color-coded box over a viewport rect — click=pink,
// type=blue, read=green, scan=cyan, link=gold. Respects a per-site on/off
// toggle in localStorage (on by default). Marked data-xplorer-hud so the
// gateway's own text/observe reads skip it. Idempotent — safe to prepend to
// any action's eval.
constexpr char kHLEnsure[] = R"js(
(() => {
  if (window.__xplorerHL) return;
  const C = document.createElement('div');
  C.setAttribute('data-xplorer-hud', '1');
  C.style.cssText = 'all:initial;position:fixed;inset:0;pointer-events:none;'+
    'z-index:2147483646';
  (document.documentElement || document.body).appendChild(C);
  const COL = {click:'#ff3da6', type:'#3da6ff', read:'#36e07f',
               scan:'#67e8ff', link:'#ffd23d'};
  window.__xplorerHL = (x, y, w, h, kind) => {
    try { if (localStorage.getItem('__xplorer_hl') === 'off') return; } catch(e){}
    if (w <= 0 || h <= 0) return;
    const c = COL[kind] || '#fff';
    const b = document.createElement('div');
    b.style.cssText = 'position:fixed;left:'+x+'px;top:'+y+'px;width:'+w+'px;'+
      'height:'+h+'px;border:2px solid '+c+';border-radius:4px;box-sizing:border-box;'+
      'box-shadow:0 0 12px '+c+';background:'+c+'1f;pointer-events:none;'+
      'transition:opacity .7s ease;opacity:.95;';
    C.appendChild(b);
    setTimeout(() => { b.style.opacity = '0'; }, kind === 'scan' ? 450 : 600);
    setTimeout(() => { b.remove(); }, 1300);
  };
})()
)js";

}  // namespace

AgentSession::AgentSession(content::WebContents* web_contents)
    : content::WebContentsObserver(web_contents),
      host_(content::DevToolsAgentHost::GetOrCreateFor(web_contents)),
      web_contents_(web_contents->GetWeakPtr()) {
  host_->AttachClient(this);
  SendCommand("Page.enable", base::DictValue(), base::DoNothing());
}

void AgentSession::DidStopLoading() {
  // Primary navigation-complete signal: fires from the browser process when the
  // tab finishes loading, surviving the renderer process swaps that drop CDP
  // Page.loadEventFired. Only acts while a navigation is pending (load_waiter_).
  if (load_waiter_) {
    nav_timeout_.Stop();
    base::DictValue ok;
    ok.Set("loaded", true);
    ResolveNavPosted(std::move(ok));
  }
}

AgentSession::~AgentSession() {
  if (host_)
    host_->DetachClient(this);
}

void AgentSession::SendCommand(const std::string& method,
                               base::DictValue params,
                               ResultCallback cb) {
  if (!host_) {
    base::DictValue err;
    err.Set("error", "tab detached");
    base::SequencedTaskRunner::GetCurrentDefault()->PostTask(
        FROM_HERE, base::BindOnce(std::move(cb), std::move(err)));
    return;
  }
  int id = next_id_++;
  pending_[id] = std::move(cb);
  base::DictValue msg;
  msg.Set("id", id);
  msg.Set("method", method);
  msg.Set("params", std::move(params));
  std::string json;
  base::JSONWriter::Write(msg, &json);
  host_->DispatchProtocolMessage(this, base::as_byte_span(json));
}

void AgentSession::DispatchProtocolMessage(content::DevToolsAgentHost* host,
                                           base::span<const uint8_t> message) {
  auto parsed = base::JSONReader::ReadDict(
      std::string_view(reinterpret_cast<const char*>(message.data()),
                       message.size()),
      base::JSON_PARSE_RFC);
  if (!parsed)
    return;

  // Command responses.
  if (std::optional<int> id = parsed->FindInt("id")) {
    auto it = pending_.find(*id);
    if (it != pending_.end()) {
      ResultCallback cb = std::move(it->second);
      pending_.erase(it);
      // Surface CDP command errors instead of silently returning an empty dict:
      // a swallowed error makes a failed eval/click look like an empty success
      // (e.g. Click then reports "selector not found" when Runtime.evaluate
      // actually timed out / the context was gone).
      base::DictValue reply;
      if (base::DictValue* error = parsed->FindDict("error")) {
        const std::string* msg = error->FindString("message");
        reply.Set("error", msg && !msg->empty() ? *msg : "cdp command failed");
      } else if (base::DictValue* result = parsed->FindDict("result")) {
        reply = std::move(*result);
      }
      // Post the callback rather than running it synchronously inside
      // DevToolsAgentHostClient::DispatchProtocolMessage: the gateway reply
      // callback owns std::unique_ptr<AgentSession>, so running it inline
      // calls ~AgentSession() -> host_->DetachClient(this) while
      // DevToolsSession / InputHandler is still on the stack (UAF crash on
      // Input.dispatchMouseEvent / Click / Type / Press).
      base::SequencedTaskRunner::GetCurrentDefault()->PostTask(
          FROM_HERE, base::BindOnce(std::move(cb), std::move(reply)));
    }
    return;
  }

  // Events: resolve navigation waiters on load. (Backstop to DidStopLoading;
  // whichever moves load_waiter_ first wins.)
  const std::string* method = parsed->FindString("method");
  if (method && *method == "Page.loadEventFired" && load_waiter_) {
    nav_timeout_.Stop();
    base::DictValue ok;
    ok.Set("loaded", true);
    ResolveNavPosted(std::move(ok));
  }
}

void AgentSession::AgentHostClosed(content::DevToolsAgentHost* host) {
  host_ = nullptr;
  nav_timeout_.Stop();
  // The tab/host went away mid-operation. Fail every in-flight callback so the
  // gateway HTTP reply fires (and this AgentSession, which the reply owns, is
  // freed) instead of hanging forever + leaking the session. POST each run: a
  // reply owns this->unique_ptr, so running it deletes `this` — never do that
  // synchronously from inside this host callback.
  std::map<int, ResultCallback> pending = std::move(pending_);
  ResultCallback load_waiter = std::move(load_waiter_);
  auto runner = base::SequencedTaskRunner::GetCurrentDefault();
  for (auto& [id, cb] : pending) {
    base::DictValue err;
    err.Set("error", "tab detached");
    runner->PostTask(FROM_HERE, base::BindOnce(std::move(cb), std::move(err)));
  }
  if (load_waiter) {
    base::DictValue err;
    err.Set("error", "tab detached");
    runner->PostTask(FROM_HERE,
                     base::BindOnce(std::move(load_waiter), std::move(err)));
  }
}

void AgentSession::Navigate(const std::string& url, ResultCallback cb) {
  // Gate the navigation on the Page.enable ack: the ctor enables Page events
  // asynchronously, and issuing Page.navigate before that ack lands means the
  // resulting Page.loadEventFired is never delivered and the caller hangs.
  load_waiter_ = std::move(cb);
  // Backstop: Page.loadEventFired can be lost (e.g. a cross-process navigation
  // re-homes the renderer and the new one never received our Page.enable), which
  // would hang the caller forever. Resolve after a timeout regardless. Posted, so
  // the timer fire never deletes `this` (and thus the timer) synchronously.
  nav_timeout_.Start(FROM_HERE, base::Seconds(30),
                     base::BindOnce(&AgentSession::OnNavTimeout,
                                    weak_factory_.GetWeakPtr()));
  SendCommand(
      "Page.enable", base::DictValue(),
      base::BindOnce(
          [](base::WeakPtr<AgentSession> self, std::string url,
             base::DictValue) {
            if (!self)
              return;
            base::DictValue params;
            params.Set("url", url);
            self->SendCommand(
                "Page.navigate", std::move(params),
                base::BindOnce(&AgentSession::OnNavigateAck, self));
          },
          weak_factory_.GetWeakPtr(), url));
}

void AgentSession::OnNavigateAck(base::DictValue result) {
  // Page.navigate failed at the protocol level (bad/empty URL — surfaced as
  // {"error":...} by DispatchProtocolMessage) or returned a per-frame errorText:
  // no Page.loadEventFired will arrive, so resolve now instead of waiting out the
  // 30s timeout.
  if (!load_waiter_) {
    return;
  }
  const std::string* err = result.FindString("error");
  const std::string* err_text = result.FindString("errorText");
  if (err || err_text) {
    nav_timeout_.Stop();
    base::DictValue out;
    out.Set("error", err ? *err : *err_text);
    ResolveNavPosted(std::move(out));
  }
}

void AgentSession::OnNavTimeout() {
  if (!load_waiter_) {
    return;
  }
  base::DictValue out;
  out.Set("loaded", false);
  out.Set("note", "navigation issued; load event not observed within timeout");
  ResolveNavPosted(std::move(out));
}

void AgentSession::ResolveNavPosted(base::DictValue result) {
  if (!load_waiter_) {
    return;
  }
  // Running load_waiter_ frees this AgentSession, so post it as a fresh task
  // rather than running it from inside a timer fire / command ack.
  base::SequencedTaskRunner::GetCurrentDefault()->PostTask(
      FROM_HERE, base::BindOnce(std::move(load_waiter_), std::move(result)));
}

void AgentSession::Eval(const std::string& expression, ResultCallback cb) {
  base::DictValue params;
  params.Set("expression", expression);
  params.Set("returnByValue", true);
  params.Set("awaitPromise", true);
  // Abort runaway scripts (e.g. while(true){}) after 15s with an error instead
  // of wedging the tab's renderer forever.
  params.Set("timeout", 15000);
  SendCommand("Runtime.evaluate", std::move(params), std::move(cb));
}

void AgentSession::ExtractText(ResultCallback cb) {
  Eval(std::string(kHLEnsure) + ";" + kExtractTextJs, std::move(cb));
}

void AgentSession::AXTree(ResultCallback cb) {
  SendCommand("Accessibility.getFullAXTree", base::DictValue(),
              std::move(cb));
}

void AgentSession::Screenshot(ResultCallback cb) {
  // Try the fast native/compositor capture first; if a background or
  // software-rendered tab returns an error/empty bitmap (common on Linux/Win
  // hidden tabs), fall back to CDP Page.captureScreenshot which forces a
  // compositor frame without stealing focus or needing OS screen permissions.
  CaptureTabScreenshot(
      web_contents_.get(),
      base::BindOnce(
          [](base::WeakPtr<AgentSession> self, ResultCallback done,
             base::DictValue res) {
            if (!res.FindString("error") || !self) {
              std::move(done).Run(std::move(res));
              return;
            }
            base::DictValue params;
            params.Set("format", "png");
            params.Set("fromSurface", true);
            self->SendCommand(
                "Page.captureScreenshot", std::move(params),
                base::BindOnce(
                    [](ResultCallback final_cb, base::DictValue orig_err,
                       base::DictValue cdp_res) {
                      if (cdp_res.FindString("data")) {
                        std::move(final_cb).Run(std::move(cdp_res));
                        return;
                      }
                      if (cdp_res.FindString("error")) {
                        std::move(final_cb).Run(std::move(cdp_res));
                        return;
                      }
                      std::move(final_cb).Run(std::move(orig_err));
                    },
                    std::move(done), std::move(res)));
          },
          weak_factory_.GetWeakPtr(), std::move(cb)));
}

void AgentSession::Click(const std::string& selector, ResultCallback cb) {
  // Resolve the selector in-page and dispatch a trusted click via CDP input
  // events so it is indistinguishable from a user click. Also record a one-shot
  // capture probe so if Chromium drops CDP mouse input on a hidden background
  // tab, we fall back to DOM focus()+click() without double-firing on visible
  // tabs.
  Eval(std::string(kHLEnsure) + ";(() => { const e = document.querySelector(" +
           base::GetQuotedJSONString(selector) +
           "); if (!e) return null; e.scrollIntoView({block:'center'});"
           "const r = e.getBoundingClientRect();"
           "if (window.__xplorerHL) window.__xplorerHL(r.x,r.y,r.width,r.height,"
           "'click');"
           "window.__xplorerClickTarget = e;"
           "window.__xplorerClickHit = false;"
           "const mark = () => { window.__xplorerClickHit = true; };"
           "document.addEventListener('mousedown', mark, {capture:true, once:true});"
           "document.addEventListener('click', mark, {capture:true, once:true});"
           "return JSON.stringify({x: r.x + r.width/2, y: r.y + r.height/2});"
           "})()",
       base::BindOnce(
           [](base::WeakPtr<AgentSession> self, ResultCallback cb,
              base::DictValue r) {
             if (!self) {
               base::DictValue err;
               err.Set("error", "tab detached");
               std::move(cb).Run(std::move(err));
               return;
             }
             const std::string* val =
                 r.FindStringByDottedPath("result.value");
             auto pt = val ? base::JSONReader::ReadDict(*val,
                                                        base::JSON_PARSE_RFC)
                           : std::nullopt;
             if (!pt) {
               base::DictValue err;
               err.Set("error", "selector not found");
               std::move(cb).Run(std::move(err));
               return;
             }
             double x = pt->FindDouble("x").value_or(0);
             double y = pt->FindDouble("y").value_or(0);
             base::DictValue press;
             press.Set("type", "mousePressed");
             press.Set("x", x);
             press.Set("y", y);
             press.Set("button", "left");
             press.Set("buttons", 1);
             press.Set("clickCount", 1);
             self->SendCommand(
                 "Input.dispatchMouseEvent", std::move(press),
                 base::BindOnce(
                     [](base::WeakPtr<AgentSession> self_inner, double x,
                        double y, ResultCallback done,
                        base::DictValue press_res) {
                       if (!self_inner) {
                         base::DictValue err;
                         err.Set("error", "tab detached");
                         std::move(done).Run(std::move(err));
                         return;
                       }
                       if (press_res.FindString("error")) {
                         std::move(done).Run(std::move(press_res));
                         return;
                       }
                       base::DictValue release;
                       release.Set("type", "mouseReleased");
                       release.Set("x", x);
                       release.Set("y", y);
                       release.Set("button", "left");
                       release.Set("buttons", 0);
                       release.Set("clickCount", 1);
                       self_inner->SendCommand(
                           "Input.dispatchMouseEvent", std::move(release),
                           base::BindOnce(
                               [](base::WeakPtr<AgentSession> self_fb,
                                  ResultCallback final_done,
                                  base::DictValue res) {
                                 if (res.FindString("error")) {
                                   std::move(final_done).Run(std::move(res));
                                   return;
                                 }
                                 if (!self_fb) {
                                   base::DictValue ok;
                                   ok.Set("clicked", true);
                                   std::move(final_done).Run(std::move(ok));
                                   return;
                                 }
                                 self_fb->Eval(
                                     "(() => {"
                                     "const hit = !!window.__xplorerClickHit;"
                                     "const el = window.__xplorerClickTarget;"
                                     "window.__xplorerClickTarget = null;"
                                     "if (!hit && el && el.isConnected) {"
                                     "  if (typeof el.focus === 'function') el.focus();"
                                     "  if (typeof el.click === 'function') el.click();"
                                     "  return 'fallback';"
                                     "}"
                                     "return 'trusted';"
                                     "})()",
                                     base::BindOnce(
                                         [](ResultCallback done_cb,
                                            base::DictValue) {
                                           base::DictValue ok;
                                           ok.Set("clicked", true);
                                           std::move(done_cb).Run(std::move(ok));
                                         },
                                         std::move(final_done)));
                               },
                               self_inner, std::move(done)));
                     },
                     self, x, y, std::move(cb)));
           },
           weak_factory_.GetWeakPtr(), std::move(cb)));
}

namespace {
// Maps a key name to (windowsVirtualKeyCode, DOM key, DOM code). Covers the
// keys agents need to drive forms and menus.
struct KeyInfo {
  int vk;
  const char* key;
  const char* code;
};
std::optional<KeyInfo> LookupKey(const std::string& name) {
  static const base::NoDestructor<std::map<std::string, KeyInfo>> kKeys({
      {"Enter", {13, "Enter", "Enter"}},
      {"Tab", {9, "Tab", "Tab"}},
      {"Escape", {27, "Escape", "Escape"}},
      {"Backspace", {8, "Backspace", "Backspace"}},
      {"ArrowDown", {40, "ArrowDown", "ArrowDown"}},
      {"ArrowUp", {38, "ArrowUp", "ArrowUp"}},
      {"ArrowLeft", {37, "ArrowLeft", "ArrowLeft"}},
      {"ArrowRight", {39, "ArrowRight", "ArrowRight"}},
      {"Space", {32, " ", "Space"}},
  });
  auto it = kKeys->find(name);
  if (it == kKeys->end())
    return std::nullopt;
  return it->second;
}
}  // namespace

void AgentSession::Press(const std::string& key, ResultCallback cb) {
  std::optional<KeyInfo> info = LookupKey(key);
  if (!info) {
    base::DictValue err;
    err.Set("error", "unknown key: " + key);
    std::move(cb).Run(std::move(err));
    return;
  }
  // keyDown (rawKeyDown so it isn't treated as character input) then keyUp.
  base::DictValue down;
  down.Set("type", "rawKeyDown");
  down.Set("windowsVirtualKeyCode", info->vk);
  down.Set("nativeVirtualKeyCode", info->vk);
  down.Set("key", info->key);
  down.Set("code", info->code);
  SendCommand(
      "Input.dispatchKeyEvent", std::move(down),
      base::BindOnce(
          [](base::WeakPtr<AgentSession> self, KeyInfo key_info,
             std::string key_name, ResultCallback done,
             base::DictValue down_res) {
            if (!self) {
              base::DictValue err;
              err.Set("error", "tab detached");
              std::move(done).Run(std::move(err));
              return;
            }
            if (down_res.FindString("error")) {
              std::move(done).Run(std::move(down_res));
              return;
            }
            base::DictValue up;
            up.Set("type", "keyUp");
            up.Set("windowsVirtualKeyCode", key_info.vk);
            up.Set("nativeVirtualKeyCode", key_info.vk);
            up.Set("key", key_info.key);
            up.Set("code", key_info.code);
            self->SendCommand(
                "Input.dispatchKeyEvent", std::move(up),
                base::BindOnce(
                    [](std::string key_name, ResultCallback final_done,
                       base::DictValue res) {
                      if (res.FindString("error")) {
                        std::move(final_done).Run(std::move(res));
                        return;
                      }
                      base::DictValue ok;
                      ok.Set("pressed", std::move(key_name));
                      std::move(final_done).Run(std::move(ok));
                    },
                    std::move(key_name), std::move(done)));
          },
          weak_factory_.GetWeakPtr(), *info, key, std::move(cb)));
}

void AgentSession::Type(const std::string& selector,
                        const std::string& text,
                        ResultCallback cb) {
  Click(selector,
        base::BindOnce(
            [](base::WeakPtr<AgentSession> self, std::string text,
               ResultCallback cb, base::DictValue r) {
              if (!self) {
                base::DictValue err;
                err.Set("error", "tab detached");
                std::move(cb).Run(std::move(err));
                return;
              }
              if (r.FindString("error")) {
                std::move(cb).Run(std::move(r));
                return;
              }
              base::DictValue p;
              p.Set("text", text);
              self->SendCommand("Input.insertText", std::move(p),
                                std::move(cb));
            },
            weak_factory_.GetWeakPtr(), text, std::move(cb)));
}

}  // namespace agent_gateway
