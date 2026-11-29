#!/usr/bin/env python3
"""Xplorer MCP server — exposes the browser to any MCP-capable agent (Claude,
Grok, Cursor, …) as native tools, so the agent never hand-rolls curl/JSON.

Transport: stdio, newline-delimited JSON-RPC 2.0 (the MCP stdio standard).
Zero dependencies — stdlib only.

Register it (example, Claude Code / Cursor mcp config):
    {
      "mcpServers": {
        "xplorer": { "command": "python3",
                    "args": ["/path/to/xplorer/sdk/xplorer_mcp.py"] }
      }
    }

It auto-discovers the running browser via ~/.xplorer/gateway.json, so there is
nothing to configure — start Xplorer, add this server, done.
"""
import base64
import json
import os
import pathlib
import sys
import urllib.request

PROTO = "2024-11-05"


def gateway():
    """Resolve gateway URL + token from env overrides first, then ~/.xplorer/gateway.json."""
    env_url = os.environ.get("XPLORER_GATEWAY_URL", "").strip()
    env_token = os.environ.get("XPLORER_TOKEN", "").strip()
    if env_url and env_token:
        return {"url": env_url.rstrip("/"), "token": env_token}
    home = pathlib.Path.home()
    for name in (".xplorer", ".xbrowser", ".xplorer"):
        p = home / name / "gateway.json"
        if p.exists():
            data = json.loads(p.read_text())
            if env_url:
                data["url"] = env_url.rstrip("/")
            if env_token:
                data["token"] = env_token
            return data
    raise RuntimeError(
        "Xplorer is not running (no ~/.xplorer/gateway.json). Launch "
        "Xplorer first.")


def _is_scheduled_agent():
    return os.environ.get("XPLORER_AGENT_ID", "").startswith("schedule:")


def _scheduled_task_id():
    if not _is_scheduled_agent():
        return ""
    return os.environ.get("XPLORER_TASK_ID", "")


def api(method, path, body=None):
    g = gateway()
    headers = {
        "Authorization": "Bearer " + g["token"],
        "Content-Type": "application/json",
        # Identify the agent so the in-tab HUD shows who/which model
        # is driving. Configure via env in your MCP server entry:
        #   "env": {"XPLORER_AGENT_MODEL": "Grok", "XPLORER_AGENT_ID": "grok-cli"}
        "X-Agent-Id": os.environ.get("XPLORER_AGENT_ID", "mcp"),
        "X-Agent-Model": os.environ.get("XPLORER_AGENT_MODEL", "AI agent"),
    }
    task_id = _scheduled_task_id()
    if task_id:
        headers["X-Task-Id"] = task_id
    req = urllib.request.Request(
        g["url"] + path, method=method,
        data=json.dumps(body).encode() if body is not None else None,
        headers=headers)
    with urllib.request.urlopen(req, timeout=60) as r:
        return json.load(r)


# -- tool definitions: name -> (description, input schema, handler) ----------

def _agent_tab(explicit=None):
    """Resolve a tab id for agent tools. Never falls back to user/bookmark tabs."""
    if explicit:
        return explicit
    tabs = api("GET", "/tabs")["tabs"]
    task_id = _scheduled_task_id()
    agent_id = os.environ.get("XPLORER_AGENT_ID", "")
    for t in tabs:
        if t.get("mine"):
            return t["id"]
    if task_id:
        for t in tabs:
            if t.get("task_id") == task_id and not t.get("bookmark"):
                return t["id"]
    if agent_id:
        for t in tabs:
            if (t.get("owner") == agent_id and not t.get("task_id")
                    and not t.get("bookmark")):
                return t["id"]
    return None


def _require_agent_tab(explicit=None):
    tab = _agent_tab(explicit)
    if not tab:
        raise RuntimeError(
            "no agent-owned tab — call xplorer_new_tab first (never reuse "
            "user or bookmark sidebar tabs)")
    return tab


def t_tabs(_):
    tabs = api("GET", "/tabs")["tabs"]
    return text(json.dumps(tabs, indent=2))


def t_new_tab(a):
    owner = a.get("owner") or os.environ.get("XPLORER_AGENT_ID", "mcp")
    if not _is_scheduled_agent() and owner.startswith("schedule:"):
        owner = "mcp"
    body = {
        "url": a.get("url", "about:blank"),
        "owner": owner,
        "label": a.get("label", ""),
    }
    task_id = a.get("task_id") or _scheduled_task_id()
    if task_id and _is_scheduled_agent():
        body["task_id"] = task_id
    r = api("POST", "/tabs", body)
    return text(json.dumps(r))


def t_navigate(a):
    tab = _require_agent_tab(a.get("tab"))
    api("POST", f"/tabs/{tab}/navigate", {"url": a["url"]})
    return text(f"navigated tab {tab} to {a['url']}")


def t_read_text(a):
    tab = _require_agent_tab(a.get("tab"))
    r = api("POST", f"/tabs/{tab}/text")
    val = r.get("result", {}).get("value")
    if val:
        o = json.loads(val)
        return text(f"# {o['title']}\n{o['url']}\n\n{o['text']}")
    return text(json.dumps(r))


def t_observe(a):
    """Return interactive elements (role + accessible name) — site-agnostic.
    Optional: role (filter, e.g. 'gridcell'), limit (default 80)."""
    tab = _require_agent_tab(a.get("tab"))
    role = a.get("role", "")
    limit = int(a.get("limit", 80))
    js = ("(()=>{const S='a,button,input,textarea,select,[role=button],"
          "[role=link],[role=option],[role=tab],[role=combobox],[role=gridcell],"
          "[role=menuitem],[role=checkbox],[contenteditable=true]';"
          "const FR=" + json.dumps(role) + ";const LIM=" + str(limit) + ";"
          "const out=[];let n=0;for(const e of document.querySelectorAll(S)){"
          "const r=e.getBoundingClientRect();if(r.width<=0||r.height<=0)continue;"
          "const role=e.getAttribute('role')||e.tagName.toLowerCase();"
          "if(FR&&role!==FR)continue;"
          "const nm=(e.getAttribute('aria-label')||e.innerText||e.value||"
          "e.placeholder||'').trim().replace(/\\s+/g,' ').slice(0,80);"
          "if(!nm)continue;e.setAttribute('data-aref',n);"
          # Visualize what the agent is looking at: outline each element
          # (links in gold, everything else cyan) if highlighting is on.
          "if(window.__xplorerHL){const r=e.getBoundingClientRect();"
          "window.__xplorerHL(r.x,r.y,r.width,r.height,"
          "(role==='link'||e.tagName==='A')?'link':'scan');}"
          "out.push({ref:n++,role:role,name:nm});if(out.length>=LIM)break;}"
          "return JSON.stringify(out);})()")
    r = api("POST", f"/tabs/{tab}/eval", {"expression": js})
    return text(r.get("result", {}).get("value", "[]"))


def t_click(a):
    tab = _require_agent_tab(a.get("tab"))
    sel = a.get("selector") or f'[data-aref="{a["ref"]}"]'
    return text(json.dumps(api("POST", f"/tabs/{tab}/click", {"selector": sel})))


def t_type(a):
    tab = _require_agent_tab(a.get("tab"))
    sel = a.get("selector") or f'[data-aref="{a["ref"]}"]'
    # A trusted click focuses the page's REAL editable input — even when the
    # target is a role=combobox wrapper that delegates to a hidden input
    # (Google Flights does this). We then clear and type into document
    # .activeElement rather than guessing a descendant, which is what made
    # autocomplete fields land text in the wrong box.
    api("POST", f"/tabs/{tab}/click", {"selector": sel})
    prep = ("(()=>{const e=document.activeElement;"
            "if(!e||!e.matches('input,textarea,[contenteditable=true]'))"
            "return'no-input';document.querySelectorAll('[data-atype]')"
            ".forEach(x=>x.removeAttribute('data-atype'));"
            "e.setAttribute('data-atype','1');"
            "const s=Object.getOwnPropertyDescriptor("
            "window.HTMLInputElement.prototype,'value');if(s&&s.set){"
            "s.set.call(e,'');e.dispatchEvent(new Event('input',{bubbles:true}));}"
            "return e.getAttribute('aria-label')||'ok';})()")
    r = api("POST", f"/tabs/{tab}/eval", {"expression": prep})
    if r.get("result", {}).get("value") == "no-input":
        return text("type: clicking the target did not focus a text input")
    return text(json.dumps(api("POST", f"/tabs/{tab}/type",
                               {"selector": '[data-atype="1"]',
                                "text": a["text"]})))


def t_press(a):
    tab = _require_agent_tab(a.get("tab"))
    return text(json.dumps(api("POST", f"/tabs/{tab}/press", {"key": a["key"]})))


def t_screenshot(a):
    tab = _require_agent_tab(a.get("tab"))
    r = api("POST", f"/tabs/{tab}/screenshot")
    data = r.get("data")
    if not data:
        return text("screenshot failed: " + json.dumps(r))
    return {"content": [{"type": "image", "data": data, "mimeType": "image/png"}]}


def t_eval(a):
    tab = _require_agent_tab(a.get("tab"))
    r = api("POST", f"/tabs/{tab}/eval", {"expression": a["expression"]})
    return text(json.dumps(r.get("result", r)))


def t_bookmarks(_):
    return text(json.dumps(api("GET", "/bookmarks"), indent=2))


def t_add_bookmark(a):
    body = {"url": a["url"], "title": a.get("title", "")}
    if a.get("parent_id"):
        body["parent_id"] = a["parent_id"]
    return text(json.dumps(api("POST", "/bookmarks", body)))


def t_remove_bookmark(a):
    return text(json.dumps(api("DELETE", f"/bookmarks/{a['id']}")))


def t_history(a):
    body = {"query": a.get("query", ""), "limit": int(a.get("limit", 50))}
    return text(json.dumps(api("POST", "/history", body), indent=2))


def t_activate_tab(a):
    return text(json.dumps(api("POST", f"/tabs/{a['tab']}/activate")))


def t_close_tab(a):
    return text(json.dumps(api("DELETE", f"/tabs/{a['tab']}")))


def t_group_tabs(a):
    body = {"tab_ids": a["tab_ids"], "title": a.get("title", "")}
    return text(json.dumps(api("POST", "/tabs/group", body)))


def t_organize_tabs(_):
    g = gateway()
    req = urllib.request.Request(
        g["url"] + "/api/browser/organize-tabs",
        data=b"{}",
        method="POST",
        headers={"Content-Type": "application/json"},
    )
    with urllib.request.urlopen(req, timeout=30) as r:
        return text(json.dumps(json.load(r), indent=2))


def t_split_tab(a):
    tab = _require_agent_tab(a.get("tab"))
    layout = a.get("layout", "side_by_side")
    return text(json.dumps(api("POST", f"/tabs/{tab}/split", {"layout": layout})))


def t_get_theme(_):
    return text(json.dumps(api("GET", "/theme"), indent=2))


def t_set_theme(a):
    return text(json.dumps(api("POST", "/theme",
                               {"color_scheme": a["color_scheme"]})))


def text(s):
    return {"content": [{"type": "text", "text": s}]}


TAB = {"type": "string", "description": "tab id (sessionId:index)"}
TOOLS = {
    "xplorer_tabs": ("List open browser tabs with context (url, title, owner, "
                    "active, loading).", {"type": "object", "properties": {}},
                    t_tabs),
    "xplorer_new_tab": ("Open a NEW background tab owned by this agent/task. "
                       "Always use this instead of xplorer_navigate on user tabs.",
                       {"type": "object", "properties": {
                           "url": {"type": "string"},
                           "owner": {"type": "string"},
                           "label": {"type": "string"},
                           "task_id": {"type": "string",
                                       "description": "scheduled task id "
                                                      "(auto from env)"}}},
                       t_new_tab),
    "xplorer_navigate": ("Navigate a tab to a URL (waits for load).",
                        {"type": "object", "properties": {
                            "url": {"type": "string"}, "tab": TAB},
                         "required": ["url"]}, t_navigate),
    "xplorer_read_text": ("Read clean readability text of a tab's page.",
                         {"type": "object", "properties": {"tab": TAB}},
                         t_read_text),
    "xplorer_observe": ("List interactive elements (role + name + ref) on the "
                       "page. Use the ref with xplorer_click/xplorer_type. "
                       "Optionally filter by role (e.g. 'gridcell','option').",
                       {"type": "object", "properties": {
                           "tab": TAB,
                           "role": {"type": "string",
                                    "description": "filter to this ARIA role"},
                           "limit": {"type": "integer"}}}, t_observe),
    "xplorer_click": ("Click an element by ref (from xplorer_observe) or CSS "
                     "selector.", {"type": "object", "properties": {
                         "ref": {"type": "integer"},
                         "selector": {"type": "string"}, "tab": TAB}}, t_click),
    "xplorer_type": ("Type text into an element by ref or selector (real "
                    "keystrokes).", {"type": "object", "properties": {
                        "ref": {"type": "integer"},
                        "selector": {"type": "string"},
                        "text": {"type": "string"}, "tab": TAB},
                     "required": ["text"]}, t_type),
    "xplorer_press": ("Press a key (Enter, ArrowDown, Tab, Escape, …) on the "
                     "focused element.", {"type": "object", "properties": {
                         "key": {"type": "string"}, "tab": TAB},
                      "required": ["key"]}, t_press),
    "xplorer_screenshot": ("Screenshot a tab's viewport (works on hidden tabs).",
                          {"type": "object", "properties": {"tab": TAB}},
                          t_screenshot),
    "xplorer_eval": ("Evaluate a JS expression in the page and return the value.",
                    {"type": "object", "properties": {
                        "expression": {"type": "string"}, "tab": TAB},
                     "required": ["expression"]}, t_eval),
    "xbrowser_bookmarks": (
        "List all bookmarks (bar + other folders) as a flat tree.",
        {"type": "object", "properties": {}}, t_bookmarks),
    "xbrowser_add_bookmark": (
        "Add a bookmark. Optional parent_id (folder node id).",
        {"type": "object", "properties": {
            "url": {"type": "string"},
            "title": {"type": "string"},
            "parent_id": {"type": "string"}},
         "required": ["url"]}, t_add_bookmark),
    "xbrowser_remove_bookmark": (
        "Remove a bookmark by node id.",
        {"type": "object", "properties": {"id": {"type": "string"}},
         "required": ["id"]}, t_remove_bookmark),
    "xbrowser_history": (
        "Search browsing history. Empty query returns recent visits.",
        {"type": "object", "properties": {
            "query": {"type": "string"},
            "limit": {"type": "integer"}}}, t_history),
    "xbrowser_activate_tab": (
        "Focus/switch to a tab by id.",
        {"type": "object", "properties": {"tab": TAB},
         "required": ["tab"]}, t_activate_tab),
    "xbrowser_close_tab": (
        "Close a tab by id.",
        {"type": "object", "properties": {"tab": TAB},
         "required": ["tab"]}, t_close_tab),
    "xbrowser_group_tabs": (
        "Group specific tabs into a native Chrome tab group with a title. This is "
        "how you organize tabs: FIRST call xplorer_tabs to see every open tab, THEN "
        "decide sensible groups yourself from each tab's real title/URL/topic, THEN "
        "call this once per group with that group's tab_ids and a fitting title. Do "
        "not use any canned/preset bucketing — reason about the actual tabs.",
        {"type": "object", "properties": {
            "tab_ids": {"type": "array", "items": {"type": "string"}},
            "title": {"type": "string"}},
         "required": ["tab_ids"]}, t_group_tabs),
    "xbrowser_split_tab": (
        "Open split view from a tab (side_by_side or stacked).",
        {"type": "object", "properties": {
            "tab": TAB,
            "layout": {"type": "string",
                       "enum": ["side_by_side", "stacked"]}}}, t_split_tab),
    "xbrowser_get_theme": (
        "Get browser theme (color_scheme: dark/light/system).",
        {"type": "object", "properties": {}}, t_get_theme),
    "xbrowser_set_theme": (
        "Set browser color scheme: dark, light, or system.",
        {"type": "object", "properties": {
            "color_scheme": {"type": "string",
                             "enum": ["dark", "light", "system"]}},
         "required": ["color_scheme"]}, t_set_theme),
}


# -- JSON-RPC over stdio -----------------------------------------------------

def reply(id, result=None, error=None):
    msg = {"jsonrpc": "2.0", "id": id}
    if error is not None:
        msg["error"] = error
    else:
        msg["result"] = result
    sys.stdout.write(json.dumps(msg) + "\n")
    sys.stdout.flush()


def main():
    for line in sys.stdin:
        line = line.strip()
        if not line:
            continue
        try:
            req = json.loads(line)
        except Exception:
            continue
        m, id = req.get("method"), req.get("id")
        if m == "initialize":
            reply(id, {"protocolVersion": PROTO,
                       "capabilities": {"tools": {}},
                       "serverInfo": {"name": "xplorer", "version": "0.3.0"}})
        elif m == "notifications/initialized":
            pass  # no response to notifications
        elif m == "tools/list":
            reply(id, {"tools": [
                {"name": n, "description": d, "inputSchema": s}
                for n, (d, s, _) in TOOLS.items()]})
        elif m == "tools/call":
            p = req.get("params", {})
            name, args = p.get("name"), p.get("arguments", {})
            if name not in TOOLS:
                reply(id, error={"code": -32601, "message": f"no tool {name}"})
                continue
            try:
                reply(id, TOOLS[name][2](args))
            except Exception as e:
                reply(id, {"content": [{"type": "text",
                                        "text": f"error: {e}"}],
                           "isError": True})
        elif id is not None:
            reply(id, error={"code": -32601, "message": f"unknown {m}"})


if __name__ == "__main__":
    main()
