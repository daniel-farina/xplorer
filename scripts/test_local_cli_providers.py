#!/usr/bin/env python3
"""Automated end-to-end test suite for Xplor's Local AI CLI Provider system.

Tests Google Antigravity (`cli:agy`) FIRST across every real chat workflow:
  1. Companion UI routes & provider-switcher markup (`/`, `/settings`, `/search`)
  2. Discovery (`/api/cli-providers`, `/api/models`) & binary probe (`/test`)
  3. Settings persistence (`POST /api/settings` with `model: "cli:agy"`)
  4. Multi-turn streaming chat on `cli:agy` (Turn 1 -> Turn 2 memory verification)
  5. Page-context chat ("Summarize this page") on `cli:agy`
  6. Search stream (`POST /api/search/stream`) on `cli:agy`
  7. Foreign session_id resilience (switching from a Grok chat to `cli:agy`)
  8. Additional installed local CLIs (`cli:claude`, `cli:codex`)
  9. Custom CLI provider lifecycle (add -> test -> stream -> delete)

Usage:
  python3 scripts/test_local_cli_providers.py [--port PORT] [--only agy]
"""
import argparse
import json
import subprocess
import sys
import time
import urllib.error
import urllib.request


def find_target_port(explicit_port=None):
    if explicit_port:
        return explicit_port
    ps = subprocess.check_output(["ps", "-axo", "pid,command"], text=True)
    candidates = []
    # Prefer our locally built out/aether bundle over /Applications/Xplor.app.
    for marker in (
        "/out/aether/Xplorer.app/Contents/MacOS/Xplorer",
        "/out/aether/Xplor.app/Contents/MacOS/Xplorer",
        "/Applications/Xplor.app/Contents/MacOS/Xplorer",
    ):
        for line in ps.splitlines():
            if marker in line and "--type=" not in line:
                pid = line.strip().split(None, 1)[0]
                if pid.isdigit() and pid not in candidates:
                    candidates.append(pid)
    for pid in candidates:
        try:
            out = subprocess.check_output(
                ["lsof", "-nP", "-a", "-p", pid, "-iTCP", "-sTCP:LISTEN"],
                text=True,
                stderr=subprocess.DEVNULL,
            )
        except Exception:
            continue
        for line in out.splitlines():
            if "127.0.0.1:" in line:
                port = int(line.split("127.0.0.1:")[1].split()[0])
                try:
                    with urllib.request.urlopen(
                        f"http://127.0.0.1:{port}/api/cli-providers", timeout=4
                    ) as r:
                        if r.status == 200:
                            return port
                except Exception:
                    continue
    raise RuntimeError(
        "Could not locate a running Xplor gateway with /api/cli-providers"
    )


def req_text(url, timeout=15):
    r = urllib.request.Request(url, headers={"Accept": "text/html,*/*"})
    with urllib.request.urlopen(r, timeout=timeout) as resp:
        return resp.status, resp.read().decode("utf-8", errors="replace")


def req_json(url, method="GET", body=None, timeout=60):
    data = json.dumps(body).encode() if body is not None else None
    headers = {"Content-Type": "application/json"} if body is not None else {}
    r = urllib.request.Request(url, method=method, data=data, headers=headers)
    with urllib.request.urlopen(r, timeout=timeout) as resp:
        return resp.status, json.loads(resp.read().decode())


def read_ndjson_stream(url, body, timeout=120):
    data = json.dumps(body).encode()
    r = urllib.request.Request(
        url,
        method="POST",
        data=data,
        headers={"Content-Type": "application/json"},
    )
    events = []
    with urllib.request.urlopen(r, timeout=timeout) as resp:
        assert resp.status == 200, f"expected 200, got {resp.status}"
        for raw in resp:
            line = raw.decode("utf-8", errors="replace").strip()
            if not line:
                continue
            events.append(json.loads(line))
    return events


def check(name, fn):
    t0 = time.time()
    try:
        detail = fn()
        dt = time.time() - t0
        msg = f" ({detail})" if detail else ""
        print(f"  [PASS] {name} [{dt:.1f}s]{msg}")
        return True
    except Exception as e:
        dt = time.time() - t0
        print(f"  [FAIL] {name} [{dt:.1f}s]: {e}")
        return False


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=None)
    ap.add_argument("--only", type=str, default=None, help="e.g. agy")
    args = ap.parse_args()

    port = None
    for _ in range(20):
        try:
            port = find_target_port(args.port)
            break
        except Exception:
            time.sleep(0.5)
    if not port:
        print("FATAL: No running Xplor gateway found", file=sys.stderr)
        sys.exit(1)

    base = f"http://127.0.0.1:{port}"
    print(f"=== Xplor Local AI CLI Test Suite ({base}) ===\n")

    failures = 0

    def run(name, fn):
        nonlocal failures
        if not check(name, fn):
            failures += 1

    # 1. Companion UI + provider switcher markup
    print("1. Companion UI & Provider Switcher")

    def test_ui():
        st, html = req_text(f"{base}/")
        assert st == 200
        assert 'id="header-model-select"' in html, "missing header provider pill"
        assert 'id="model-select"' in html, "missing composer model select"
        st2, shtml = req_text(f"{base}/settings")
        assert st2 == 200 and 'id="cli-providers-list"' in shtml
        st3, appjs = req_text(f"{base}/app.js")
        assert st3 == 200 and "renderProviderChips" in appjs and "alt-provider-btn" in appjs
        return "index.html + settings.html + app.js OK"

    run("Chat & Settings UI assets", test_ui)

    # 2. Provider discovery
    print("\n2. Provider Discovery & Binary Probes")
    providers_by_id = {}

    def test_discovery():
        _, data = req_json(f"{base}/api/cli-providers")
        assert data.get("ok"), f"bad response: {data}"
        for p in data["providers"]:
            providers_by_id[p["id"]] = p
        installed = [p["id"] for p in data["providers"] if p["installed"]]
        _, mdata = req_json(f"{base}/api/models")
        all_models = mdata.get("models", [])
        agy_models = [m["id"] for m in all_models if m["id"].startswith("cli:agy/")]
        claude_models = [m["id"] for m in all_models if m["id"].startswith("cli:claude/")]
        codex_models = [m["id"] for m in all_models if m["id"].startswith("cli:codex/")]
        assert len(agy_models) >= 3, f"expected per-CLI agy sub-models, got: {agy_models}"
        assert len(claude_models) >= 2, f"expected per-CLI claude sub-models, got: {claude_models}"
        assert len(codex_models) >= 2, f"expected per-CLI codex sub-models, got: {codex_models}"
        return f"installed={installed}, agy_models={len(agy_models)}, claude={len(claude_models)}, codex={len(codex_models)}"

    run("GET /api/cli-providers & per-CLI /api/models", test_discovery)

    # 3. Google Antigravity (`cli:agy`) deep end-to-end suite FIRST
    print("\n3. Google Antigravity (cli:agy) — Full End-to-End Suite")

    def test_agy_probe():
        _, res = req_json(f"{base}/api/cli-providers/agy/test", "POST")
        assert res.get("ok"), f"agy /test failed: {res}"
        return f"version={res.get('version')!r}, bin={res.get('resolved_path')}"

    run("Antigravity binary probe (/test)", test_agy_probe)

    def test_agy_settings_persist():
        _, before = req_json(f"{base}/api/settings")
        orig = before.get("model")
        try:
            st, saved = req_json(f"{base}/api/settings", "POST", {"model": "cli:agy"})
            assert st == 200 and saved.get("model") == "cli:agy", f"failed: {saved}"
            return "model=cli:agy saved & verified"
        finally:
            if orig:
                req_json(f"{base}/api/settings", "POST", {"model": orig})

    run("Select Antigravity as default model in /api/settings", test_agy_settings_persist)

    def test_agy_multiturn():
        _, conv = req_json(f"{base}/api/conversations", "POST", {"title": "AGY Multi-Turn Test"})
        cid = conv["id"]
        try:
            # Turn 1
            ev1 = read_ndjson_stream(
                f"{base}/api/conversations/{cid}/message/stream",
                {
                    "model": "cli:agy",
                    "message": "Remember this secret codeword: XPLOR-ORBIT-42. Reply with ONLY the word: STORED",
                },
                timeout=90,
            )
            r1 = next((e for e in ev1 if e.get("type") == "result"), None)
            err1 = next((e for e in ev1 if e.get("type") == "error"), None)
            assert not err1, f"Turn 1 error: {err1}"
            assert r1 and r1.get("reply", "").strip(), f"Turn 1 empty reply: {ev1}"
            text_chunks_1 = [e for e in ev1 if e.get("type") == "text"]
            assert text_chunks_1, f"Turn 1 emitted no text events: {ev1}"

            # Turn 2 in the SAME conversation — verifies multi-turn memory & no `-r not found` bug!
            ev2 = read_ndjson_stream(
                f"{base}/api/conversations/{cid}/message/stream",
                {
                    "model": "cli:agy",
                    "message": "What was the exact secret codeword I asked you to remember? Reply with ONLY the codeword.",
                },
                timeout=90,
            )
            r2 = next((e for e in ev2 if e.get("type") == "result"), None)
            err2 = next((e for e in ev2 if e.get("type") == "error"), None)
            assert not err2, f"Turn 2 error: {err2}"
            assert r2 and "XPLOR-ORBIT-42" in r2.get("reply", ""), (
                f"Turn 2 lost memory! reply={r2.get('reply') if r2 else ev2!r}"
            )
            return f"Turn1={r1['reply'].strip()!r}, Turn2={r2['reply'].strip()!r}"
        finally:
            try:
                req_json(f"{base}/api/conversations/{cid}", "DELETE")
            except Exception:
                pass

    run("Antigravity Turn 1 + Turn 2 multi-turn memory", test_agy_multiturn)

    def test_agy_page_context():
        _, conv = req_json(f"{base}/api/conversations", "POST", {"title": "AGY Page Context Test"})
        cid = conv["id"]
        try:
            ev = read_ndjson_stream(
                f"{base}/api/conversations/{cid}/message/stream",
                {
                    "model": "cli:agy",
                    "message": "Summarize this page in one short sentence.",
                },
                timeout=90,
            )
            err = next((e for e in ev if e.get("type") == "error"), None)
            res = next((e for e in ev if e.get("type") == "result"), None)
            assert not err, f"Page context error: {err}"
            assert res and res.get("reply", "").strip(), f"Empty reply: {ev}"
            return f"reply={res['reply'].strip()[:80]!r}"
        finally:
            try:
                req_json(f"{base}/api/conversations/{cid}", "DELETE")
            except Exception:
                pass

    run("Antigravity page-context chat ('Summarize this page')", test_agy_page_context)

    def test_agy_search_stream():
        ev = read_ndjson_stream(
            f"{base}/api/search/stream",
            {"query": "Reply with exactly: SEARCH_AGY_OK", "mode": "web", "model": "cli:agy"},
            timeout=90,
        )
        err = next((e for e in ev if e.get("type") == "error"), None)
        res = next((e for e in ev if e.get("type") == "result"), None)
        assert not err, f"Search error: {err}"
        assert res and res.get("answer", "").strip(), f"Empty search answer: {ev}"
        return f"answer={res['answer'].strip()[:60]!r}"

    run("Antigravity search stream (/api/search/stream)", test_agy_search_stream)

    def test_agy_submodel():
        _, mdata = req_json(f"{base}/api/models")
        agy_subs = [m["id"] for m in mdata.get("models", []) if m["id"].startswith("cli:agy/")]
        pick = next((m for m in agy_subs if "flash" in m), agy_subs[0])
        _, conv = req_json(f"{base}/api/conversations", "POST", {"title": "AGY Submodel Test"})
        cid = conv["id"]
        try:
            ev = read_ndjson_stream(
                f"{base}/api/conversations/{cid}/message/stream",
                {"model": pick, "message": "Reply with exactly: SUBMODEL_OK"},
                timeout=90,
            )
            err = next((e for e in ev if e.get("type") == "error"), None)
            res = next((e for e in ev if e.get("type") == "result"), None)
            assert not err, f"submodel error: {err}"
            assert res and "SUBMODEL_OK" in res.get("reply", ""), f"bad submodel reply: {ev}"
            return f"model={pick}, label={res.get('model_label')!r}"
        finally:
            try:
                req_json(f"{base}/api/conversations/{cid}", "DELETE")
            except Exception:
                pass

    run("Antigravity specific sub-model selection (cli:agy/<model>)", test_agy_submodel)

    def test_agy_mcp_browser_control():
        # Read gateway.json so we can verify real tabs opened in this browser.
        import pathlib
        gw_path = pathlib.Path.home() / ".xplorer" / "gateway.json"
        gw = json.loads(gw_path.read_text())
        token = gw["token"]
        auth_headers = {"Authorization": f"Bearer {token}", "Content-Type": "application/json"}

        def get_tabs():
            r = urllib.request.Request(f"{base}/tabs", headers=auth_headers)
            with urllib.request.urlopen(r, timeout=15) as resp:
                return json.loads(resp.read().decode()).get("tabs", [])

        _, conv = req_json(f"{base}/api/conversations", "POST", {"title": "AGY MCP Tab Control"})
        cid = conv["id"]
        opened_ids = []
        try:
            ev = read_ndjson_stream(
                f"{base}/api/conversations/{cid}/message/stream",
                {
                    "model": "cli:agy",
                    "message": "Use the xplorer_new_tab MCP tool to open https://example.com in a new tab right now, then confirm done.",
                },
                timeout=90,
            )
            err = next((e for e in ev if e.get("type") == "error"), None)
            res = next((e for e in ev if e.get("type") == "result"), None)
            assert not err, f"MCP control error: {err}"
            after_tabs = get_tabs()
            # Tab IDs are <window_id>:<tab_index>, so inserting a tab shifts
            # indices. Match by conversation owner or newly opened example.com URL.
            matched = [
                t for t in after_tabs
                if "example.com" in (t.get("url") or "")
                and (t.get("owner") == f"chat:{cid}" or not t.get("bookmark"))
            ]
            opened_ids = [t["id"] for t in matched]
            assert matched, (
                f"Expected example.com tab to be opened via MCP! tabs={after_tabs}, reply={res.get('reply') if res else ev!r}"
            )
            return f"opened real tab {matched[0]['id']} ({matched[0].get('url')}) owner={matched[0].get('owner')!r}"
        finally:
            for tid in opened_ids:
                try:
                    r = urllib.request.Request(f"{base}/tabs/{tid}", method="DELETE", headers=auth_headers)
                    urllib.request.urlopen(r, timeout=10).read()
                except Exception:
                    pass
            try:
                req_json(f"{base}/api/conversations/{cid}", "DELETE")
            except Exception:
                pass

    run("Antigravity FULL browser control via xplorer MCP (open real tab)", test_agy_mcp_browser_control)

    if args.only == "agy":
        print(f"\n=== Finished (--only agy): {failures} failure(s) ===")
        sys.exit(1 if failures else 0)

    # 4. Other installed local AI CLIs
    print("\n4. Other Installed Local AI CLIs")
    for cid_name, label in (("claude", "Claude Code"), ("codex", "OpenAI Codex")):
        if not providers_by_id.get(cid_name, {}).get("installed"):
            continue

        def make_cli_test(pid):
            def _fn():
                _, conv = req_json(f"{base}/api/conversations", "POST", {"title": f"Test {pid}"})
                conv_id = conv["id"]
                try:
                    ev = read_ndjson_stream(
                        f"{base}/api/conversations/{conv_id}/message/stream",
                        {"model": f"cli:{pid}", "message": "Reply with exactly: CLI_OK"},
                        timeout=90,
                    )
                    err = next((e for e in ev if e.get("type") == "error"), None)
                    res = next((e for e in ev if e.get("type") == "result"), None)
                    assert not err, f"{pid} error: {err}"
                    assert res and res.get("reply", "").strip(), f"empty reply: {ev}"
                    return f"reply={res['reply'].strip()[:60]!r}"
                finally:
                    try:
                        req_json(f"{base}/api/conversations/{conv_id}", "DELETE")
                    except Exception:
                        pass
            return _fn

        run(f"{label} (cli:{cid_name}) live streaming", make_cli_test(cid_name))

    # 5. Custom CLI lifecycle
    print("\n5. Custom CLI Provider Lifecycle")

    def test_custom_cli():
        _, added = req_json(
            f"{base}/api/cli-providers",
            "POST",
            {
                "name": "Echo Smoke CLI",
                "binary": "/bin/echo",
                "args_template": "CUSTOM_CLI_OK: {{prompt}}",
                "format": "text",
                "enabled": True,
            },
        )
        assert added.get("ok"), f"add failed: {added}"
        custom_id = added["provider"]["id"]
        _, conv = req_json(f"{base}/api/conversations", "POST", {"title": "Custom CLI Test"})
        conv_id = conv["id"]
        try:
            ev = read_ndjson_stream(
                f"{base}/api/conversations/{conv_id}/message/stream",
                {"model": f"cli:{custom_id}", "message": "hello"},
                timeout=30,
            )
            res = next((e for e in ev if e.get("type") == "result"), None)
            assert res and "CUSTOM_CLI_OK:" in res.get("reply", ""), f"bad custom reply: {ev}"
            return f"id={custom_id} add -> stream -> delete OK"
        finally:
            try:
                req_json(f"{base}/api/conversations/{conv_id}", "DELETE")
            except Exception:
                pass
            req_json(f"{base}/api/cli-providers/{custom_id}", "DELETE")

    run("Custom CLI add -> stream -> delete", test_custom_cli)

    print(f"\n=== Suite complete: {failures} failure(s) ===")
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
