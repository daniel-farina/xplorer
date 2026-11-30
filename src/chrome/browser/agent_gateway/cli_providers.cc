// Copyright 2026 The Xplorer Authors.
// Use of this source code is governed by a BSD-style license.

#include "chrome/browser/agent_gateway/cli_providers.h"

#include "build/build_config.h"

#if BUILDFLAG(IS_POSIX)
#include <poll.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <set>
#include <utility>

#include "base/base_paths.h"
#include "base/environment.h"
#include "base/files/file_enumerator.h"
#include "base/files/file_util.h"
#include "base/json/json_reader.h"
#include "base/json/json_writer.h"
#include "base/no_destructor.h"
#include "base/path_service.h"
#include "base/process/launch.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_split.h"
#include "base/strings/string_util.h"
#include "base/strings/utf_string_conversions.h"
#include "base/synchronization/lock.h"
#include "base/time/time.h"
#include "chrome/browser/agent_gateway/xplorer_paths.h"

namespace agent_gateway {
namespace cli_providers {

namespace {

constexpr char kCliModelPrefix[] = "cli:";
constexpr char kConfigFilename[] = "cli_providers.json";

base::Lock& ConfigLock() {
  static base::NoDestructor<base::Lock> lock;
  return *lock;
}

base::FilePath HomeDir() {
  base::FilePath home;
  if (base::PathService::Get(base::DIR_HOME, &home) && !home.empty())
    return home;
  auto env = base::Environment::Create();
  if (auto h = env->GetVar("HOME"); h && !h->empty())
    return base::FilePath::FromUTF8Unsafe(*h);
#if BUILDFLAG(IS_WIN)
  if (auto h = env->GetVar("USERPROFILE"); h && !h->empty())
    return base::FilePath::FromUTF8Unsafe(*h);
#endif
  return base::FilePath();
}

base::FilePath ExpandHomePath(const std::string& raw) {
  if (raw.empty())
    return base::FilePath();
  if (raw[0] == '~' && (raw.size() == 1 || raw[1] == '/' || raw[1] == '\\')) {
    base::FilePath home = HomeDir();
    if (!home.empty()) {
      if (raw.size() == 1)
        return home;
      return home.Append(base::FilePath::FromUTF8Unsafe(raw.substr(2)));
    }
  }
  return base::FilePath::FromUTF8Unsafe(raw);
}

bool IsExecutableFile(const base::FilePath& path) {
  if (path.empty() || !base::PathExists(path) || base::DirectoryExists(path))
    return false;
#if BUILDFLAG(IS_POSIX)
  return access(path.value().c_str(), X_OK) == 0;
#else
  return true;
#endif
}

std::vector<base::FilePath> StandardSearchDirs() {
  std::vector<base::FilePath> dirs;
  auto add = [&](const base::FilePath& dir) {
    if (dir.empty() || !base::DirectoryExists(dir))
      return;
    for (const auto& existing : dirs) {
      if (existing == dir)
        return;
    }
    dirs.push_back(dir);
  };

  auto env = base::Environment::Create();
#if BUILDFLAG(IS_WIN)
  const char kPathSep = ';';
#else
  const char kPathSep = ':';
#endif
  if (auto path_env = env->GetVar("PATH"); path_env && !path_env->empty()) {
    for (const std::string& part :
         base::SplitString(*path_env, std::string(1, kPathSep),
                           base::TRIM_WHITESPACE, base::SPLIT_WANT_NONEMPTY)) {
      add(base::FilePath::FromUTF8Unsafe(part));
    }
  }

  const base::FilePath home = HomeDir();
#if BUILDFLAG(IS_POSIX)
  add(base::FilePath("/opt/homebrew/bin"));
  add(base::FilePath("/opt/homebrew/sbin"));
  add(base::FilePath("/usr/local/bin"));
  add(base::FilePath("/usr/bin"));
  add(base::FilePath("/bin"));
  if (!home.empty()) {
    add(home.AppendASCII(".local/bin"));
    add(home.AppendASCII(".grok/bin"));
    add(home.AppendASCII(".npm-global/bin"));
    add(home.AppendASCII(".bun/bin"));
    add(home.AppendASCII(".cargo/bin"));
    add(home.AppendASCII(".opencode/bin"));
    add(home.AppendASCII("bin"));
    add(home.AppendASCII(".volta/bin"));
    add(home.AppendASCII(".asdf/shims"));
    add(home.AppendASCII(".mise/shims"));

    // Scan ~/.nvm/versions/node/*/bin (newest first).
    base::FilePath nvm_node = home.AppendASCII(".nvm/versions/node");
    if (base::DirectoryExists(nvm_node)) {
      std::vector<base::FilePath> versions;
      base::FileEnumerator e(nvm_node, /*recursive=*/false,
                             base::FileEnumerator::DIRECTORIES);
      for (base::FilePath d = e.Next(); !d.empty(); d = e.Next())
        versions.push_back(d.AppendASCII("bin"));
      std::sort(versions.begin(), versions.end(), std::greater<>());
      for (const auto& d : versions)
        add(d);
    }

    // Scan ~/.godterm/accounts/*/.local/bin so Google Antigravity (`agy`) is
    // auto-discovered even when Xplor is launched outside a Godterm shell.
    base::FilePath godterm_accounts = home.AppendASCII(".godterm/accounts");
    if (base::DirectoryExists(godterm_accounts)) {
      std::vector<base::FilePath> account_bins;
      base::FileEnumerator e(godterm_accounts, /*recursive=*/false,
                             base::FileEnumerator::DIRECTORIES);
      for (base::FilePath d = e.Next(); !d.empty(); d = e.Next()) {
        account_bins.push_back(d.AppendASCII(".local/bin"));
        account_bins.push_back(d.AppendASCII("bin"));
      }
      std::sort(account_bins.begin(), account_bins.end(), std::greater<>());
      for (const auto& d : account_bins)
        add(d);
    }
  }
#elif BUILDFLAG(IS_WIN)
  if (!home.empty()) {
    add(home.AppendASCII(".local\\bin"));
    add(home.AppendASCII(".grok\\bin"));
    add(home.AppendASCII("AppData\\Roaming\\npm"));
    add(home.AppendASCII(".bun\\bin"));
    add(home.AppendASCII(".cargo\\bin"));
  }
#endif
  return dirs;
}

base::FilePath ResolveBinary(const std::string& binary,
                             const std::string& override_path) {
  if (!override_path.empty()) {
    base::FilePath p = ExpandHomePath(override_path);
    if (IsExecutableFile(p))
      return p;
  }
  if (binary.empty())
    return base::FilePath();

  // Direct path (absolute or relative with slash).
  if (binary.find('/') != std::string::npos ||
      binary.find('\\') != std::string::npos || binary[0] == '~') {
    base::FilePath p = ExpandHomePath(binary);
    if (IsExecutableFile(p))
      return p;
    return base::FilePath();
  }

  for (const base::FilePath& dir : StandardSearchDirs()) {
    base::FilePath candidate = dir.Append(base::FilePath::FromUTF8Unsafe(binary));
    if (IsExecutableFile(candidate))
      return candidate;
#if BUILDFLAG(IS_WIN)
    for (const char* ext : {".exe", ".cmd", ".bat"}) {
      base::FilePath win_cand =
          dir.Append(base::FilePath::FromUTF8Unsafe(binary + ext));
      if (IsExecutableFile(win_cand))
        return win_cand;
    }
#endif
  }
  return base::FilePath();
}

std::vector<CliProvider> BuiltinTemplates() {
  std::vector<CliProvider> list;

  {
    CliProvider p;
    p.id = "claude";
    p.name = "Claude Code";
    p.description =
        "Anthropic Claude Code CLI with streaming JSON and Xplor browser MCP";
    p.binary = "claude";
    p.format = "claude";
    p.builtin = true;
    p.enabled = true;
    list.push_back(std::move(p));
  }
  {
    CliProvider p;
    p.id = "agy";
    p.name = "Google Antigravity";
    p.description =
        "Google Antigravity CLI with stream-json output and session resume";
    p.binary = "agy";
    p.format = "agy";
    p.builtin = true;
    p.enabled = true;
    list.push_back(std::move(p));
  }
  {
    CliProvider p;
    p.id = "grok";
    p.name = "Grok Build CLI";
    p.description =
        "xAI Grok CLI with streaming-json output and local workspace tools";
    p.binary = "grok";
    p.format = "grok";
    p.builtin = true;
    p.enabled = true;
    list.push_back(std::move(p));
  }
  {
    CliProvider p;
    p.id = "codex";
    p.name = "OpenAI Codex";
    p.description = "OpenAI Codex CLI (codex exec --json) with full-auto tools";
    p.binary = "codex";
    p.format = "codex";
    p.builtin = true;
    p.enabled = true;
    list.push_back(std::move(p));
  }
  {
    CliProvider p;
    p.id = "gemini";
    p.name = "Gemini CLI";
    p.description = "Google Gemini CLI with stream-json output and auto-approve";
    p.binary = "gemini";
    p.format = "gemini";
    p.builtin = true;
    p.enabled = true;
    list.push_back(std::move(p));
  }
  {
    CliProvider p;
    p.id = "ollama";
    p.name = "Ollama Local";
    p.description = "Local open-weights models via Ollama (default: llama3.2)";
    p.binary = "ollama";
    p.format = "text";
    p.default_model = "llama3.2";
    p.builtin = true;
    p.enabled = true;
    list.push_back(std::move(p));
  }

  return list;
}

bool IsValidFormat(const std::string& fmt) {
  return fmt == "auto" || fmt == "text" || fmt == "claude" || fmt == "agy" ||
         fmt == "grok" || fmt == "codex" || fmt == "gemini";
}

std::string SanitizeId(const std::string& raw) {
  std::string out;
  out.reserve(raw.size());
  for (char c : raw) {
    if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' ||
        c == '_') {
      out.push_back(c);
    } else if (c >= 'A' && c <= 'Z') {
      out.push_back(static_cast<char>(c - 'A' + 'a'));
    } else if (c == ' ' || c == '.') {
      if (!out.empty() && out.back() != '-')
        out.push_back('-');
    }
  }
  while (!out.empty() && (out.front() == '-' || out.front() == '_'))
    out.erase(out.begin());
  while (!out.empty() && (out.back() == '-' || out.back() == '_'))
    out.pop_back();
  if (out.size() > 36)
    out.resize(36);
  return out;
}

base::DictValue LoadConfigLocked() {
  base::FilePath path = xplorer_paths::Resolve(kConfigFilename);
  if (path.empty())
    return base::DictValue();
  std::string raw;
  if (!base::ReadFileToString(path, &raw))
    return base::DictValue();
  auto parsed = base::JSONReader::ReadDict(raw, base::JSON_PARSE_RFC);
  return parsed ? std::move(*parsed) : base::DictValue();
}

void SaveConfigLocked(const base::DictValue& cfg) {
  base::FilePath path = xplorer_paths::Resolve(kConfigFilename);
  if (path.empty())
    return;
  base::CreateDirectory(path.DirName());
  std::string json;
  if (base::JSONWriter::WriteWithOptions(
          cfg, base::JSONWriter::OPTIONS_PRETTY_PRINT, &json)) {
    base::WriteFile(path, json);
  }
}

base::DictValue ProviderToDict(const CliProvider& p) {
  base::DictValue d;
  d.Set("id", p.id);
  d.Set("model_id", ModelIdForProvider(p.id));
  d.Set("name", p.name);
  d.Set("description", p.description);
  d.Set("binary", p.binary);
  d.Set("override_path", p.override_path);
  d.Set("resolved_path", p.resolved_path);
  d.Set("format", p.format);
  d.Set("args_template", p.args_template);
  d.Set("default_model", p.default_model);
  d.Set("builtin", p.builtin);
  d.Set("installed", p.installed);
  d.Set("enabled", p.enabled);
  return d;
}

std::vector<CliProvider> LoadAllProvidersLocked(const base::DictValue& cfg) {
  std::vector<CliProvider> providers = BuiltinTemplates();

  // Apply persisted overrides for built-in providers.
  if (const base::DictValue* builtins = cfg.FindDict("builtins")) {
    for (CliProvider& p : providers) {
      const base::DictValue* ov = builtins->FindDict(p.id);
      if (!ov)
        continue;
      if (std::optional<bool> en = ov->FindBool("enabled"))
        p.enabled = *en;
      if (const std::string* path = ov->FindString("override_path"))
        p.override_path = *path;
      if (const std::string* model = ov->FindString("default_model"))
        p.default_model = *model;
      if (const std::string* args = ov->FindString("args_template"))
        p.args_template = *args;
    }
  }

  // Append custom user-defined CLI providers.
  if (const base::ListValue* custom = cfg.FindList("custom")) {
    for (const base::Value& v : *custom) {
      if (!v.is_dict())
        continue;
      const base::DictValue& d = v.GetDict();
      const std::string* id = d.FindString("id");
      const std::string* name = d.FindString("name");
      const std::string* binary = d.FindString("binary");
      if (!id || id->empty() || !binary || binary->empty())
        continue;
      CliProvider p;
      p.id = *id;
      p.name = (name && !name->empty()) ? *name : *id;
      if (const std::string* desc = d.FindString("description"))
        p.description = *desc;
      p.binary = *binary;
      if (const std::string* ovp = d.FindString("override_path"))
        p.override_path = *ovp;
      if (const std::string* fmt = d.FindString("format");
          fmt && IsValidFormat(*fmt)) {
        p.format = *fmt;
      } else {
        p.format = "auto";
      }
      if (const std::string* args = d.FindString("args_template"))
        p.args_template = *args;
      if (const std::string* model = d.FindString("default_model"))
        p.default_model = *model;
      p.builtin = false;
      p.enabled = d.FindBool("enabled").value_or(true);
      providers.push_back(std::move(p));
    }
  }

  for (CliProvider& p : providers) {
    base::FilePath resolved = ResolveBinary(p.binary, p.override_path);
    p.installed = !resolved.empty();
    p.resolved_path = resolved.AsUTF8Unsafe();
  }
  return providers;
}

// Splits a shell-like argument string respecting single and double quotes.
std::vector<std::string> SplitArgsTemplate(const std::string& tmpl) {
  std::vector<std::string> args;
  std::string cur;
  bool in_single = false;
  bool in_double = false;
  bool token_started = false;
  for (size_t i = 0; i < tmpl.size(); ++i) {
    char c = tmpl[i];
    if (in_single) {
      if (c == '\'')
        in_single = false;
      else
        cur.push_back(c);
      continue;
    }
    if (in_double) {
      if (c == '"') {
        in_double = false;
      } else if (c == '\\' && i + 1 < tmpl.size()) {
        cur.push_back(tmpl[++i]);
      } else {
        cur.push_back(c);
      }
      continue;
    }
    if (c == '\'') {
      in_single = true;
      token_started = true;
    } else if (c == '"') {
      in_double = true;
      token_started = true;
    } else if (c == '\\' && i + 1 < tmpl.size()) {
      cur.push_back(tmpl[++i]);
      token_started = true;
    } else if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
      if (token_started) {
        args.push_back(std::move(cur));
        cur.clear();
        token_started = false;
      }
    } else {
      cur.push_back(c);
      token_started = true;
    }
  }
  if (token_started)
    args.push_back(std::move(cur));
  return args;
}

// Strips ANSI CSI/OSC escape sequences and terminal carriage returns so plain
// text CLIs (like Ollama's spinner) stream clean markdown.
std::string StripAnsi(const std::string& in) {
  std::string out;
  out.reserve(in.size());
  for (size_t i = 0; i < in.size(); ++i) {
    unsigned char c = static_cast<unsigned char>(in[i]);
    if (c == 0x1b) {
      if (i + 1 < in.size() && in[i + 1] == '[') {
        i += 2;
        while (i < in.size()) {
          unsigned char ch = static_cast<unsigned char>(in[i]);
          if (ch >= 0x40 && ch <= 0x7e)
            break;
          ++i;
        }
        continue;
      }
      if (i + 1 < in.size() && in[i + 1] == ']') {
        i += 2;
        while (i < in.size()) {
          if (in[i] == '\a')
            break;
          if (in[i] == 0x1b && i + 1 < in.size() && in[i + 1] == '\\') {
            ++i;
            break;
          }
          ++i;
        }
        continue;
      }
      continue;
    }
    if (c == '\r')
      continue;
    out.push_back(static_cast<char>(c));
  }
  return out;
}

void EmitText(const std::string& text,
              StreamParseState* state,
              std::vector<StreamEvent>* out) {
  if (text.empty())
    return;
  state->saw_any_text = true;
  state->full_text += text;
  StreamEvent ev;
  ev.type = "text";
  ev.data = text;
  out->push_back(std::move(ev));
}

void EmitThought(const std::string& thought, std::vector<StreamEvent>* out) {
  if (thought.empty())
    return;
  StreamEvent ev;
  ev.type = "thought";
  ev.data = thought;
  out->push_back(std::move(ev));
}

void EmitTool(const std::string& name, std::vector<StreamEvent>* out) {
  if (name.empty())
    return;
  StreamEvent ev;
  ev.type = "tool";
  ev.name = name;
  out->push_back(std::move(ev));
}

void EmitError(const std::string& err,
               StreamParseState* state,
               std::vector<StreamEvent>* out) {
  if (err.empty())
    return;
  state->last_error = err;
  StreamEvent ev;
  ev.type = "error";
  ev.data = err;
  out->push_back(std::move(ev));
}

void CaptureSessionId(const base::DictValue& dict, StreamParseState* state) {
  for (const char* key :
       {"session_id", "sessionId", "thread_id", "conversation_id"}) {
    if (const std::string* sid = dict.FindString(key); sid && !sid->empty()) {
      state->session_id = *sid;
      return;
    }
  }
}

void ParseAgyJson(const base::DictValue& dict,
                  StreamParseState* state,
                  std::vector<StreamEvent>* out) {
  CaptureSessionId(dict, state);
  const std::string* ev = dict.FindString("event");
  if (!ev)
    return;

  if (*ev == "step_update") {
    const base::DictValue* su = dict.FindDict("step_update");
    if (!su)
      return;
    CaptureSessionId(*su, state);
    if (const std::string* thought = su->FindString("thinking_delta");
        thought && !thought->empty()) {
      EmitThought(*thought, out);
    } else if (const std::string* thinking = su->FindString("thinking");
               thinking && !thinking->empty()) {
      EmitThought(*thinking, out);
    }
    if (const std::string* tool = su->FindString("tool_name");
        tool && !tool->empty()) {
      EmitTool(*tool, out);
    } else if (const std::string* st = su->FindString("step_type");
               st && *st != "user_input" && *st != "agent_response" &&
               *st != "thinking") {
      if (const std::string* state_str = su->FindString("state");
          state_str && *state_str == "ACTIVE") {
        EmitTool(*st, out);
      }
    }
    if (const std::string* delta = su->FindString("text_delta");
        delta && !delta->empty()) {
      state->saw_deltas = true;
      EmitText(*delta, state, out);
    }
    return;
  }

  if (*ev == "result") {
    const base::DictValue* res = dict.FindDict("result");
    if (!res)
      return;
    CaptureSessionId(*res, state);
    const std::string* status = res->FindString("status");
    if (status && (*status == "ERROR" || *status == "FAILED")) {
      if (const std::string* err = res->FindString("error");
          err && !err->empty()) {
        EmitError(*err, state, out);
      } else {
        EmitError("Google Antigravity returned an error.", state, out);
      }
      return;
    }
    if (!state->saw_any_text) {
      if (const std::string* resp = res->FindString("response");
          resp && !resp->empty()) {
        EmitText(*resp, state, out);
      }
    }
    return;
  }

  if (*ev == "error") {
    if (const std::string* err = dict.FindString("error"))
      EmitError(*err, state, out);
    else if (const std::string* msg = dict.FindString("message"))
      EmitError(*msg, state, out);
  }
}

void ParseClaudeOrAgyJson(const base::DictValue& dict,
                          StreamParseState* state,
                          std::vector<StreamEvent>* out) {
  CaptureSessionId(dict, state);
  const std::string* type = dict.FindString("type");
  if (!type)
    return;

  if (*type == "stream_event") {
    const base::DictValue* ev = dict.FindDict("event");
    if (!ev)
      return;
    const std::string* etype = ev->FindString("type");
    if (!etype)
      return;
    if (*etype == "content_block_delta") {
      if (const base::DictValue* delta = ev->FindDict("delta")) {
        const std::string* dtype = delta->FindString("type");
        if (dtype && *dtype == "text_delta") {
          if (const std::string* text = delta->FindString("text")) {
            state->saw_deltas = true;
            EmitText(*text, state, out);
          }
        } else if (dtype && *dtype == "thinking_delta") {
          if (const std::string* thinking = delta->FindString("thinking"))
            EmitThought(*thinking, out);
        }
      }
    } else if (*etype == "content_block_start") {
      if (const base::DictValue* cb = ev->FindDict("content_block")) {
        const std::string* cbtype = cb->FindString("type");
        if (cbtype && *cbtype == "tool_use") {
          if (const std::string* name = cb->FindString("name"))
            EmitTool(*name, out);
        }
      }
    }
    return;
  }

  if (*type == "content_block_delta") {
    if (const base::DictValue* delta = dict.FindDict("delta")) {
      const std::string* dtype = delta->FindString("type");
      if (dtype && *dtype == "text_delta") {
        if (const std::string* text = delta->FindString("text")) {
          state->saw_deltas = true;
          EmitText(*text, state, out);
        }
      } else if (dtype && *dtype == "thinking_delta") {
        if (const std::string* thinking = delta->FindString("thinking"))
          EmitThought(*thinking, out);
      }
    }
    return;
  }

  if (*type == "assistant") {
    const base::DictValue* msg = dict.FindDict("message");
    const base::ListValue* content =
        msg ? msg->FindList("content") : dict.FindList("content");
    if (!content) {
      if (const std::string* text = dict.FindString("text");
          text && !state->saw_deltas) {
        EmitText(*text, state, out);
      }
      return;
    }
    for (const base::Value& block : *content) {
      if (!block.is_dict())
        continue;
      const base::DictValue& b = block.GetDict();
      const std::string* btype = b.FindString("type");
      if (!btype)
        continue;
      if (*btype == "thinking") {
        if (const std::string* t = b.FindString("thinking"))
          EmitThought(*t, out);
        else if (const std::string* t2 = b.FindString("text"))
          EmitThought(*t2, out);
      } else if (*btype == "tool_use") {
        if (const std::string* name = b.FindString("name"))
          EmitTool(*name, out);
      } else if (*btype == "text") {
        if (!state->saw_deltas) {
          if (const std::string* t = b.FindString("text"))
            EmitText(*t, state, out);
        }
      }
    }
    return;
  }

  if (*type == "result") {
    if (dict.FindBool("is_error").value_or(false)) {
      if (const std::string* res = dict.FindString("result"))
        EmitError(*res, state, out);
      else if (const std::string* err = dict.FindString("error"))
        EmitError(*err, state, out);
      else
        EmitError("CLI returned an error.", state, out);
      return;
    }
    if (!state->saw_any_text) {
      if (const std::string* res = dict.FindString("result"))
        EmitText(*res, state, out);
      else if (const std::string* text = dict.FindString("text"))
        EmitText(*text, state, out);
    }
    return;
  }

  if (*type == "error") {
    if (const std::string* err = dict.FindString("error")) {
      EmitError(*err, state, out);
    } else if (const base::DictValue* ed = dict.FindDict("error")) {
      if (const std::string* msg = ed->FindString("message"))
        EmitError(*msg, state, out);
    } else if (const std::string* msg = dict.FindString("message")) {
      EmitError(*msg, state, out);
    }
  }
}

void ParseGrokJson(const base::DictValue& dict,
                   StreamParseState* state,
                   std::vector<StreamEvent>* out) {
  CaptureSessionId(dict, state);
  const std::string* type = dict.FindString("type");
  if (!type)
    return;

  if (*type == "thought" || *type == "thinking") {
    if (const std::string* d = dict.FindString("data"))
      EmitThought(*d, out);
    else if (const std::string* t = dict.FindString("text"))
      EmitThought(*t, out);
  } else if (*type == "tool" || *type == "tool_use" || *type == "tool_call") {
    if (const std::string* n = dict.FindString("name"))
      EmitTool(*n, out);
    else if (const std::string* t = dict.FindString("tool"))
      EmitTool(*t, out);
  } else if (*type == "text" || *type == "delta" || *type == "chunk") {
    if (const std::string* d = dict.FindString("data")) {
      state->saw_deltas = true;
      EmitText(*d, state, out);
    } else if (const std::string* t = dict.FindString("text")) {
      state->saw_deltas = true;
      EmitText(*t, state, out);
    }
  } else if (*type == "result") {
    if (!state->saw_any_text) {
      if (const std::string* t = dict.FindString("text"))
        EmitText(*t, state, out);
      else if (const std::string* r = dict.FindString("reply"))
        EmitText(*r, state, out);
    }
  } else if (*type == "error") {
    if (const std::string* err = dict.FindString("error"))
      EmitError(*err, state, out);
    else if (const std::string* msg = dict.FindString("message"))
      EmitError(*msg, state, out);
  }
}

void ParseCodexJson(const base::DictValue& dict,
                    StreamParseState* state,
                    std::vector<StreamEvent>* out) {
  CaptureSessionId(dict, state);
  const std::string* type = dict.FindString("type");
  if (!type)
    return;

  if (*type == "item.started" || *type == "item.updated" ||
      *type == "item.completed") {
    const base::DictValue* item = dict.FindDict("item");
    if (!item)
      return;
    const std::string* itype = item->FindString("type");
    if (!itype)
      return;
    if (*itype == "reasoning" && *type == "item.completed") {
      if (const std::string* text = item->FindString("text"))
        EmitThought(*text, out);
    } else if (*itype == "command_execution" && *type == "item.started") {
      std::string label = "shell";
      if (const std::string* cmd = item->FindString("command");
          cmd && !cmd->empty()) {
        label = "shell: " + cmd->substr(0, std::min<size_t>(cmd->size(), 48));
      }
      EmitTool(label, out);
    } else if (*itype == "mcp_tool_call" && *type == "item.started") {
      if (const std::string* tool = item->FindString("tool"))
        EmitTool(*tool, out);
      else if (const std::string* name = item->FindString("name"))
        EmitTool(*name, out);
    } else if (*itype == "file_change" && *type == "item.started") {
      EmitTool("edit file", out);
    } else if (*itype == "agent_message" && *type == "item.completed") {
      if (const std::string* text = item->FindString("text")) {
        if (!state->full_text.empty())
          EmitText("\n\n", state, out);
        EmitText(*text, state, out);
      }
    }
    return;
  }

  if (*type == "error" || *type == "turn.failed") {
    if (const base::DictValue* err = dict.FindDict("error")) {
      if (const std::string* msg = err->FindString("message"))
        EmitError(*msg, state, out);
    } else if (const std::string* msg = dict.FindString("message")) {
      EmitError(*msg, state, out);
    }
  }
}

void ParseGeminiJson(const base::DictValue& dict,
                     StreamParseState* state,
                     std::vector<StreamEvent>* out) {
  CaptureSessionId(dict, state);
  const std::string* type = dict.FindString("type");
  if (!type)
    return;

  if (*type == "message") {
    const std::string* role = dict.FindString("role");
    if (role && *role == "assistant") {
      if (const std::string* content = dict.FindString("content")) {
        state->saw_deltas = true;
        EmitText(*content, state, out);
      }
    }
  } else if (*type == "thought") {
    if (const std::string* content = dict.FindString("content"))
      EmitThought(*content, out);
    else if (const std::string* text = dict.FindString("text"))
      EmitThought(*text, out);
  } else if (*type == "tool_use") {
    if (const std::string* name = dict.FindString("tool_name"))
      EmitTool(*name, out);
    else if (const std::string* name2 = dict.FindString("name"))
      EmitTool(*name2, out);
  } else if (*type == "result") {
    const std::string* status = dict.FindString("status");
    if (status && *status == "error") {
      if (const base::DictValue* err = dict.FindDict("error")) {
        if (const std::string* msg = err->FindString("message"))
          EmitError(*msg, state, out);
      } else {
        EmitError("Gemini CLI returned an error.", state, out);
      }
    } else if (!state->saw_any_text) {
      if (const std::string* resp = dict.FindString("response"))
        EmitText(*resp, state, out);
    }
  } else if (*type == "error") {
    if (const std::string* msg = dict.FindString("message"))
      EmitError(*msg, state, out);
    else if (const std::string* err = dict.FindString("error"))
      EmitError(*err, state, out);
  }
}

base::FilePath FindXplorerMcpScript(const base::FilePath& companion_ui_dir) {
  std::vector<base::FilePath> candidates;
  if (!companion_ui_dir.empty()) {
    // Dev checkout / bundled layout: <root>/companion/ui -> <root>/sdk/xplorer_mcp.py
    base::FilePath root = companion_ui_dir.DirName().DirName();
    candidates.push_back(
        root.AppendASCII("sdk").AppendASCII("xplorer_mcp.py"));
    candidates.push_back(root.AppendASCII("xplorer_mcp.py"));
  }
  base::FilePath home = HomeDir();
  if (!home.empty()) {
    candidates.push_back(home.AppendASCII(".xplorer")
                             .AppendASCII("sdk")
                             .AppendASCII("xplorer_mcp.py"));
    candidates.push_back(
        home.AppendASCII(".xplorer").AppendASCII("xplorer_mcp.py"));
  }
  for (const base::FilePath& c : candidates) {
    if (!c.empty() && base::PathExists(c))
      return c;
  }
  return base::FilePath();
}

struct SubModel {
  std::string id;
  std::string label;
};

struct CachedSubModels {
  base::TimeTicks fetched_at;
  std::vector<SubModel> models;
};

base::Lock& ModelCacheLock() {
  static base::NoDestructor<base::Lock> lock;
  return *lock;
}

std::map<std::string, CachedSubModels>& ModelCache() {
  static base::NoDestructor<std::map<std::string, CachedSubModels>> cache;
  return *cache;
}

base::Lock& McpRegLock() {
  static base::NoDestructor<base::Lock> lock;
  return *lock;
}

std::set<std::string>& RegisteredMcpProviders() {
  static base::NoDestructor<std::set<std::string>> reg;
  return *reg;
}

void InvalidateModelCache(const std::string& provider_id) {
  base::AutoLock lock(ModelCacheLock());
  if (provider_id.empty())
    ModelCache().clear();
  else
    ModelCache().erase(provider_id);
}

// Runs a short-lived CLI helper command (like `--version`, `agy models`,
// `ollama list`, or `agy mcp add`) with augmented PATH and a hard deadline.
bool RunQuickCommand(const base::CommandLine& cmd,
                     const base::FilePath& bin,
                     base::TimeDelta timeout,
                     std::string* output_out,
                     int* exit_code_out) {
  std::string output;
  int exit_code = -1;
#if BUILDFLAG(IS_POSIX)
  base::LaunchOptions opts;
  opts.environment["PATH"] = BuildAugmentedPath(bin);
  opts.environment["NO_COLOR"] = "1";
  opts.environment["TERM"] = "dumb";
  int pipe_fds[2];
  if (pipe(pipe_fds) != 0)
    return false;
  opts.fds_to_remap.emplace_back(pipe_fds[1], STDOUT_FILENO);
  opts.fds_to_remap.emplace_back(pipe_fds[1], STDERR_FILENO);
  base::Process proc = base::LaunchProcess(cmd, opts);
  close(pipe_fds[1]);
  if (!proc.IsValid()) {
    close(pipe_fds[0]);
    return false;
  }
  const base::TimeTicks deadline = base::TimeTicks::Now() + timeout;
  char buf[2048];
  while (output.size() < 65536) {
    base::TimeDelta rem = deadline - base::TimeTicks::Now();
    if (rem <= base::TimeDelta()) {
      proc.Terminate(/*exit_code=*/0, /*wait=*/false);
      break;
    }
    struct pollfd pfd;
    pfd.fd = pipe_fds[0];
    pfd.events = POLLIN;
    pfd.revents = 0;
    int ms = static_cast<int>(
        std::min<int64_t>(rem.InMilliseconds(), 250));
    int rc = poll(&pfd, 1, ms > 0 ? ms : 1);
    if (rc > 0 && (pfd.revents & (POLLIN | POLLHUP))) {
      ssize_t n = read(pipe_fds[0], buf, sizeof(buf));
      if (n <= 0)
        break;
      output.append(buf, static_cast<size_t>(n));
    } else if (rc < 0) {
      break;
    }
  }
  close(pipe_fds[0]);
  base::TimeDelta wait_rem = deadline - base::TimeTicks::Now();
  if (wait_rem < base::Milliseconds(200))
    wait_rem = base::Milliseconds(200);
  proc.WaitForExitWithTimeout(wait_rem, &exit_code);
#else
  base::CommandLine wrapped = cmd;
  const std::string ext = base::ToLowerASCII(bin.Extension().empty()
                                                 ? std::string()
                                                 : base::WideToUTF8(bin.Extension()));
  if (ext == ".cmd" || ext == ".bat") {
    wrapped = base::CommandLine(base::FilePath(FILE_PATH_LITERAL("cmd.exe")));
    wrapped.AppendArg("/c");
    for (const auto& a : cmd.argv())
      wrapped.AppendArgNative(a);
  }
  base::LaunchOptions options;
  options.start_hidden = true;
  options.environment[L"PATH"] = base::UTF8ToWide(BuildAugmentedPath(bin));
  base::Process proc = base::LaunchProcess(wrapped, options);
  if (proc.IsValid()) {
    if (!proc.WaitForExitWithTimeout(timeout, &exit_code)) {
      proc.Terminate(1, false);
      exit_code = -1;
    }
  }
  if (exit_code == 0 && output_out) {
    std::string cap;
    base::GetAppOutput(wrapped, &cap);
    output = std::move(cap);
  }
#endif
  if (output_out)
    *output_out = StripAnsi(output);
  if (exit_code_out)
    *exit_code_out = exit_code;
  return true;
}

std::vector<SubModel> ParseAgyModelsOutput(const std::string& raw) {
  std::vector<SubModel> out;
  for (std::string line :
       base::SplitString(raw, "\n", base::TRIM_WHITESPACE,
                         base::SPLIT_WANT_NONEMPTY)) {
    // Strip spinner prefix if a line began with "Fetching available models..."
    if (size_t pos = line.find("Fetching available models...");
        pos != std::string::npos) {
      line = line.substr(pos + std::strlen("Fetching available models..."));
      base::TrimWhitespaceASCII(line, base::TRIM_ALL, &line);
    }
    if (line.empty())
      continue;
    // Lines look like: "gemini-4-neon-high             Gemini 4 Neon (High)"
    size_t sp = line.find_first_of(" \t");
    if (sp == std::string::npos)
      continue;
    std::string id = line.substr(0, sp);
    std::string label = line.substr(sp);
    base::TrimWhitespaceASCII(label, base::TRIM_ALL, &label);
    if (id.empty() || label.empty())
      continue;
    // Sanity check model id token (alphanumeric, -, _, ., :).
    bool valid = true;
    for (char c : id) {
      if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
            c == ':')) {
        valid = false;
        break;
      }
    }
    if (!valid)
      continue;
    out.push_back({std::move(id), std::move(label)});
  }
  return out;
}

std::vector<SubModel> ParseOllamaListOutput(const std::string& raw) {
  std::vector<SubModel> out;
  bool first = true;
  for (const std::string& line :
       base::SplitString(raw, "\n", base::TRIM_WHITESPACE,
                         base::SPLIT_WANT_NONEMPTY)) {
    if (first) {
      first = false;
      if (base::StartsWith(line, "NAME"))
        continue;
    }
    if (base::StartsWith(line, "Error:") || base::StartsWith(line, "Warning:"))
      continue;
    size_t sp = line.find_first_of(" \t");
    std::string name = sp == std::string::npos ? line : line.substr(0, sp);
    base::TrimWhitespaceASCII(name, base::TRIM_ALL, &name);
    if (!name.empty())
      out.push_back({name, name});
  }
  return out;
}

std::vector<SubModel> DiscoverSubModelsForProvider(const CliProvider& p) {
  if (!p.installed || p.resolved_path.empty())
    return {};

  // Check 5-minute in-memory cache first.
  {
    base::AutoLock lock(ModelCacheLock());
    auto it = ModelCache().find(p.id);
    if (it != ModelCache().end() &&
        (base::TimeTicks::Now() - it->second.fetched_at) < base::Minutes(5)) {
      return it->second.models;
    }
  }

  std::vector<SubModel> discovered;
  const base::FilePath bin = base::FilePath::FromUTF8Unsafe(p.resolved_path);

  if (p.id == "agy") {
    base::CommandLine cmd(bin);
    cmd.AppendArg("models");
    std::string out;
    int code = -1;
    if (RunQuickCommand(cmd, bin, base::Seconds(6), &out, &code) && code == 0) {
      discovered = ParseAgyModelsOutput(out);
    }
  } else if (p.id == "claude") {
    discovered = {
        {"opus", "Claude Opus"},
        {"sonnet", "Claude Sonnet"},
        {"haiku", "Claude Haiku"},
    };
  } else if (p.id == "codex") {
    discovered = {
        {"gpt-5.4", "GPT-5.4"},
        {"gpt-5.3-codex", "GPT-5.3 Codex"},
        {"gpt-5.2-codex", "GPT-5.2 Codex"},
        {"o3", "o3"},
    };
  } else if (p.id == "gemini") {
    discovered = {
        {"gemini-2.5-pro", "Gemini 2.5 Pro"},
        {"gemini-2.5-flash", "Gemini 2.5 Flash"},
    };
  } else if (p.id == "grok") {
    discovered = {
        {"grok-4.6", "Grok 4.6"},
        {"grok-4.5", "Grok 4.5"},
    };
  } else if (p.id == "ollama") {
    base::CommandLine cmd(bin);
    cmd.AppendArg("list");
    std::string out;
    int code = -1;
    if (RunQuickCommand(cmd, bin, base::Seconds(2), &out, &code) && code == 0) {
      discovered = ParseOllamaListOutput(out);
    }
    if (discovered.empty()) {
      const std::string fallback =
          p.default_model.empty() ? "llama3.2" : p.default_model;
      discovered.push_back({fallback, fallback});
    }
  } else if (!p.default_model.empty()) {
    for (std::string tok :
         base::SplitString(p.default_model, ",", base::TRIM_WHITESPACE,
                           base::SPLIT_WANT_NONEMPTY)) {
      discovered.push_back({tok, tok});
    }
  }

  // Ensure user's configured default_model (if any) appears if not already listed.
  if (p.builtin && !p.default_model.empty()) {
    bool found = false;
    for (const SubModel& sm : discovered) {
      if (sm.id == p.default_model) {
        found = true;
        break;
      }
    }
    if (!found)
      discovered.insert(discovered.begin(), {p.default_model, p.default_model});
  }

  {
    base::AutoLock lock(ModelCacheLock());
    ModelCache()[p.id] = {base::TimeTicks::Now(), discovered};
  }
  return discovered;
}

}  // namespace

bool IsCliModel(const std::string& model) {
  return base::StartsWith(model, kCliModelPrefix) &&
         model.size() > std::char_traits<char>::length(kCliModelPrefix);
}

std::string CliIdFromModel(const std::string& model) {
  if (!IsCliModel(model))
    return {};
  std::string rest =
      model.substr(std::char_traits<char>::length(kCliModelPrefix));
  size_t slash = rest.find('/');
  return slash == std::string::npos ? rest : rest.substr(0, slash);
}

std::string CliSubModelFromModel(const std::string& model) {
  if (!IsCliModel(model))
    return {};
  std::string rest =
      model.substr(std::char_traits<char>::length(kCliModelPrefix));
  size_t slash = rest.find('/');
  if (slash == std::string::npos || slash + 1 >= rest.size())
    return {};
  return rest.substr(slash + 1);
}

std::string ModelIdForProvider(const std::string& provider_id,
                               const std::string& sub_model) {
  if (sub_model.empty())
    return std::string(kCliModelPrefix) + provider_id;
  return std::string(kCliModelPrefix) + provider_id + "/" + sub_model;
}

std::string DisplayNameForModel(const std::string& model) {
  const std::string id = CliIdFromModel(model);
  if (id.empty())
    return model;
  const std::string sub = CliSubModelFromModel(model);
  std::optional<CliProvider> p = FindProvider(id);
  const std::string provider_name = p ? p->name : id;
  if (sub.empty())
    return provider_name;
  // Look up friendly label from cached sub-models if available.
  {
    base::AutoLock lock(ModelCacheLock());
    auto it = ModelCache().find(id);
    if (it != ModelCache().end()) {
      for (const SubModel& sm : it->second.models) {
        if (sm.id == sub)
          return sm.label + " (" + provider_name + ")";
      }
    }
  }
  return sub + " (" + provider_name + ")";
}

std::vector<CliProvider> LoadAllProviders() {
  base::AutoLock lock(ConfigLock());
  return LoadAllProvidersLocked(LoadConfigLocked());
}

std::optional<CliProvider> FindProvider(const std::string& id) {
  for (CliProvider& p : LoadAllProviders()) {
    if (p.id == id)
      return std::move(p);
  }
  return std::nullopt;
}

base::DictValue ListProvidersDict() {
  base::ListValue list;
  for (const CliProvider& p : LoadAllProviders())
    list.Append(ProviderToDict(p));
  base::DictValue out;
  out.Set("ok", true);
  out.Set("providers", std::move(list));
  return out;
}

base::DictValue UpsertProviderFromDict(const base::DictValue& body) {
  base::AutoLock lock(ConfigLock());
  base::DictValue cfg = LoadConfigLocked();

  std::string raw_id;
  if (const std::string* s = body.FindString("id"))
    raw_id = *s;
  std::string name;
  if (const std::string* s = body.FindString("name"))
    name = *s;
  std::string id = SanitizeId(!raw_id.empty() ? raw_id : name);
  if (id.empty()) {
    base::DictValue err;
    err.Set("error", "Provider name or id is required.");
    return err;
  }

  // Check whether |id| matches a built-in provider.
  bool is_builtin = false;
  for (const CliProvider& b : BuiltinTemplates()) {
    if (b.id == id) {
      is_builtin = true;
      break;
    }
  }
  // If caller is adding a NEW custom provider (no explicit id, binary provided)
  // whose sanitized name collides with a built-in id, namespace it instead of
  // silently clobbering the built-in provider.
  if (is_builtin && raw_id.empty() && body.FindString("binary")) {
    id = "custom_" + id;
    is_builtin = false;
  }

  if (is_builtin) {
    base::DictValue* builtins = cfg.EnsureDict("builtins");
    base::DictValue* entry = builtins->EnsureDict(id);
    if (std::optional<bool> en = body.FindBool("enabled"))
      entry->Set("enabled", *en);
    if (const std::string* ovp = body.FindString("override_path"))
      entry->Set("override_path", *ovp);
    if (const std::string* model = body.FindString("default_model"))
      entry->Set("default_model", *model);
    if (const std::string* args = body.FindString("args_template"))
      entry->Set("args_template", *args);
  } else {
    const std::string* binary = body.FindString("binary");
    base::ListValue* custom = cfg.EnsureList("custom");
    base::DictValue* existing = nullptr;
    for (base::Value& v : *custom) {
      if (!v.is_dict())
        continue;
      const std::string* cid = v.GetDict().FindString("id");
      if (cid && *cid == id) {
        existing = &v.GetDict();
        break;
      }
    }
    if (!existing) {
      if (!binary || binary->empty()) {
        base::DictValue err;
        err.Set("error", "Binary or command path is required.");
        return err;
      }
      base::DictValue fresh;
      fresh.Set("id", id);
      fresh.Set("name", !name.empty() ? name : id);
      fresh.Set("binary", *binary);
      fresh.Set("format", "auto");
      fresh.Set("enabled", true);
      custom->Append(std::move(fresh));
      existing = &custom->back().GetDict();
    }
    if (!name.empty())
      existing->Set("name", name);
    if (binary && !binary->empty())
      existing->Set("binary", *binary);
    if (const std::string* desc = body.FindString("description"))
      existing->Set("description", *desc);
    if (const std::string* ovp = body.FindString("override_path"))
      existing->Set("override_path", *ovp);
    if (const std::string* fmt = body.FindString("format");
        fmt && IsValidFormat(*fmt)) {
      existing->Set("format", *fmt);
    }
    if (const std::string* args = body.FindString("args_template"))
      existing->Set("args_template", *args);
    if (const std::string* model = body.FindString("default_model"))
      existing->Set("default_model", *model);
    if (std::optional<bool> en = body.FindBool("enabled"))
      existing->Set("enabled", *en);
  }

  SaveConfigLocked(cfg);
  InvalidateModelCache(id);

  std::vector<CliProvider> all = LoadAllProvidersLocked(cfg);
  base::ListValue list;
  base::DictValue updated;
  for (const CliProvider& p : all) {
    base::DictValue d = ProviderToDict(p);
    if (p.id == id)
      updated = d.Clone();
    list.Append(std::move(d));
  }
  base::DictValue out;
  out.Set("ok", true);
  out.Set("provider", std::move(updated));
  out.Set("providers", std::move(list));
  return out;
}

base::DictValue RemoveCustomProvider(const std::string& id) {
  base::AutoLock lock(ConfigLock());
  for (const CliProvider& b : BuiltinTemplates()) {
    if (b.id == id) {
      base::DictValue err;
      err.Set("error",
              "Built-in providers cannot be deleted; disable them instead.");
      return err;
    }
  }
  base::DictValue cfg = LoadConfigLocked();
  bool removed = false;
  if (base::ListValue* custom = cfg.FindList("custom")) {
    auto it = std::remove_if(custom->begin(), custom->end(),
                             [&](const base::Value& v) {
                               if (!v.is_dict())
                                 return false;
                               const std::string* cid =
                                   v.GetDict().FindString("id");
                               return cid && *cid == id;
                             });
    if (it != custom->end()) {
      custom->erase(it, custom->end());
      removed = true;
    }
  }
  if (!removed) {
    base::DictValue err;
    err.Set("error", "Provider not found.");
    return err;
  }
  SaveConfigLocked(cfg);
  InvalidateModelCache(id);
  base::ListValue list;
  for (const CliProvider& p : LoadAllProvidersLocked(cfg))
    list.Append(ProviderToDict(p));
  base::DictValue out;
  out.Set("ok", true);
  out.Set("providers", std::move(list));
  return out;
}

base::DictValue TestProvider(const std::string& id) {
  std::optional<CliProvider> p = FindProvider(id);
  if (!p) {
    base::DictValue err;
    err.Set("ok", false);
    err.Set("error", "Unknown CLI provider.");
    return err;
  }
  base::DictValue out;
  out.Set("id", p->id);
  out.Set("installed", p->installed);
  out.Set("resolved_path", p->resolved_path);
  if (!p->installed || p->resolved_path.empty()) {
    out.Set("ok", false);
    out.Set("error", "Binary \"" + p->binary +
                         "\" not found. Install it or set a custom path.");
    return out;
  }

  base::FilePath bin = base::FilePath::FromUTF8Unsafe(p->resolved_path);
  base::CommandLine cmd(bin);
  cmd.AppendArg("--version");

  // Run with augmented PATH so Node/Python shebangs resolve even under macOS
  // GUI launch.
  std::string output;
  int exit_code = -1;
  RunQuickCommand(cmd, bin, base::Seconds(5), &output, &exit_code);
  base::TrimWhitespaceASCII(output, base::TRIM_ALL, &output);
  // First non-empty line is usually the version banner.
  std::string first_line = output;
  if (size_t nl = first_line.find('\n'); nl != std::string::npos)
    first_line = first_line.substr(0, nl);
  base::TrimWhitespaceASCII(first_line, base::TRIM_ALL, &first_line);

  const bool ok = (exit_code == 0);
  out.Set("ok", ok);
  out.Set("exit_code", exit_code);
  if (ok) {
    out.Set("version", !first_line.empty() ? first_line : "Executable OK");
  } else {
    out.Set("error", !first_line.empty()
                         ? first_line
                         : ("Command failed (exit " +
                            base::NumberToString(exit_code) + ")"));
  }
  return out;
}

void InvalidateAllModelCaches() {
  InvalidateModelCache(std::string());
}

base::ListValue ListEnabledModelEntries() {
  base::ListValue models;
  for (const CliProvider& p : LoadAllProviders()) {
    if (!p.installed || !p.enabled)
      continue;
    const std::string group_id = ModelIdForProvider(p.id);
    const std::vector<SubModel> subs = DiscoverSubModelsForProvider(p);
    // Always include the CLI default entry first inside its own provider group.
    {
      base::DictValue m;
      m.Set("id", group_id);
      m.Set("label", subs.empty() ? p.name : (p.name + " (Default)"));
      m.Set("provider", group_id);
      m.Set("provider_label", p.name);
      m.Set("cli_id", p.id);
      m.Set("sub_model", "");
      models.Append(std::move(m));
    }
    for (const SubModel& sm : subs) {
      base::DictValue m;
      m.Set("id", ModelIdForProvider(p.id, sm.id));
      m.Set("label", sm.label);
      m.Set("provider", group_id);
      m.Set("provider_label", p.name);
      m.Set("cli_id", p.id);
      m.Set("sub_model", sm.id);
      models.Append(std::move(m));
    }
  }
  return models;
}

std::string BuildAugmentedPath(const base::FilePath& binary_path) {
  std::vector<std::string> parts;
  std::set<std::string> seen;
  auto add = [&](const std::string& dir) {
    if (dir.empty() || !seen.insert(dir).second)
      return;
    parts.push_back(dir);
  };
  if (!binary_path.empty())
    add(binary_path.DirName().AsUTF8Unsafe());
  for (const base::FilePath& d : StandardSearchDirs())
    add(d.AsUTF8Unsafe());
#if BUILDFLAG(IS_WIN)
  return base::JoinString(parts, ";");
#else
  return base::JoinString(parts, ":");
#endif
}

base::FilePath FindMcpScriptPath(const base::FilePath& companion_ui_dir) {
  return FindXplorerMcpScript(companion_ui_dir);
}

void EnsureProviderMcpConfigured(const CliProvider& provider,
                                 const base::FilePath& mcp_script_path) {
  if (!provider.installed || provider.resolved_path.empty() ||
      mcp_script_path.empty()) {
    return;
  }
  if (provider.id != "agy" && provider.id != "gemini")
    return;

  const std::string key = provider.id + ":" + mcp_script_path.AsUTF8Unsafe();
  {
    base::AutoLock lock(McpRegLock());
    if (RegisteredMcpProviders().count(key))
      return;
  }

#if BUILDFLAG(IS_WIN)
  constexpr char kPythonCmd[] = "python";
#else
  constexpr char kPythonCmd[] = "python3";
#endif
  const base::FilePath bin =
      base::FilePath::FromUTF8Unsafe(provider.resolved_path);
  base::CommandLine cmd(bin);
  cmd.AppendArg("mcp");
  cmd.AppendArg("add");
  cmd.AppendArg("xplorer");
  cmd.AppendArg(kPythonCmd);
  cmd.AppendArgPath(mcp_script_path);

  std::string out;
  int exit_code = -1;
  RunQuickCommand(cmd, bin, base::Seconds(5), &out, &exit_code);
  if (exit_code == 0) {
    base::AutoLock lock(McpRegLock());
    RegisteredMcpProviders().insert(key);
  }
}

base::FilePath WriteEphemeralMcpConfig(const base::FilePath& companion_ui_dir,
                                       int gateway_port,
                                       const std::string& gateway_token,
                                       const std::string& agent_id,
                                       const std::string& agent_model) {
  base::FilePath script = FindXplorerMcpScript(companion_ui_dir);
  if (script.empty())
    return base::FilePath();

  base::FilePath temp_path;
  if (!base::CreateTemporaryFile(&temp_path))
    return base::FilePath();

  base::DictValue env;
  if (gateway_port > 0) {
    env.Set("XPLORER_GATEWAY_URL",
            "http://127.0.0.1:" + base::NumberToString(gateway_port));
  }
  if (!gateway_token.empty())
    env.Set("XPLORER_TOKEN", gateway_token);
  if (!agent_id.empty())
    env.Set("XPLORER_AGENT_ID", agent_id);
  if (!agent_model.empty())
    env.Set("XPLORER_AGENT_MODEL", agent_model);

  base::ListValue args;
  args.Append(script.AsUTF8Unsafe());

  base::DictValue xplorer_server;
#if BUILDFLAG(IS_WIN)
  xplorer_server.Set("command", "python");
#else
  xplorer_server.Set("command", "python3");
#endif
  xplorer_server.Set("args", std::move(args));
  xplorer_server.Set("env", std::move(env));

  base::DictValue servers;
  servers.Set("xplorer", std::move(xplorer_server));

  base::DictValue root;
  root.Set("mcpServers", std::move(servers));

  std::string json;
  if (!base::JSONWriter::Write(root, &json) ||
      !base::WriteFile(temp_path, json)) {
    base::DeleteFile(temp_path);
    return base::FilePath();
  }
  return temp_path;
}

bool BuildProviderCommand(const CliProvider& provider,
                          const std::string& prompt,
                          const std::string& explicit_model,
                          const std::string& session_id,
                          const base::FilePath& cwd,
                          const base::FilePath& mcp_script_path,
                          const base::FilePath& mcp_config_path,
                          int gateway_port,
                          const std::string& gateway_token,
                          const std::string& agent_id,
                          base::CommandLine* cmd_out,
                          std::map<std::string, std::string>* env_out,
                          std::string* error_out) {
  if (!provider.installed || provider.resolved_path.empty()) {
    if (error_out) {
      *error_out = provider.name + " CLI (\"" + provider.binary +
                   "\") is not installed or not found on PATH.";
    }
    return false;
  }

  const std::string effective_model =
      !explicit_model.empty() ? explicit_model : provider.default_model;

  const base::FilePath bin =
      base::FilePath::FromUTF8Unsafe(provider.resolved_path);
  base::CommandLine cmd(bin);

  // Common environment so any spawned CLI (and its MCP servers / tools) talks
  // back to the exact Xplor browser instance that launched it.
  if (env_out) {
    (*env_out)["PATH"] = BuildAugmentedPath(bin);
    (*env_out)["NO_COLOR"] = "1";
    (*env_out)["TERM"] = "dumb";
    if (gateway_port > 0) {
      (*env_out)["XPLORER_GATEWAY_URL"] =
          "http://127.0.0.1:" + base::NumberToString(gateway_port);
    }
    if (!gateway_token.empty())
      (*env_out)["XPLORER_TOKEN"] = gateway_token;
    if (!agent_id.empty())
      (*env_out)["XPLORER_AGENT_ID"] = agent_id;
    (*env_out)["XPLORER_AGENT_MODEL"] =
        effective_model.empty() ? provider.name : effective_model;
  }

  // If the provider has an explicit custom args template (custom providers or
  // user-overridden built-ins), expand placeholders directly.
  if (!provider.builtin || !provider.args_template.empty()) {
    bool saw_prompt = false;
    std::vector<std::string> tokens = SplitArgsTemplate(provider.args_template);
    for (std::string tok : tokens) {
      if (tok == "{{session_id}}" && session_id.empty())
        continue;
      if (tok == "{{cwd}}" && cwd.empty())
        continue;
      if (tok == "{{model}}" && effective_model.empty())
        continue;
      if (tok == "{{mcp_config}}" && mcp_config_path.empty())
        continue;
      if (tok.find("{{prompt}}") != std::string::npos)
        saw_prompt = true;
      base::ReplaceSubstringsAfterOffset(&tok, 0, "{{prompt}}", prompt);
      base::ReplaceSubstringsAfterOffset(&tok, 0, "{{session_id}}", session_id);
      base::ReplaceSubstringsAfterOffset(&tok, 0, "{{cwd}}",
                                         cwd.AsUTF8Unsafe());
      base::ReplaceSubstringsAfterOffset(&tok, 0, "{{model}}", effective_model);
      base::ReplaceSubstringsAfterOffset(&tok, 0, "{{mcp_config}}",
                                         mcp_config_path.AsUTF8Unsafe());
      cmd.AppendArg(tok);
    }
    if (!saw_prompt)
      cmd.AppendArg(prompt);
    *cmd_out = std::move(cmd);
    return true;
  }

  // Built-in provider command builders.
  if (provider.id == "claude") {
    cmd.AppendArg("-p");
    cmd.AppendArg(prompt);
    cmd.AppendArg("--output-format");
    cmd.AppendArg("stream-json");
    cmd.AppendArg("--verbose");
    cmd.AppendArg("--dangerously-skip-permissions");
    if (!effective_model.empty()) {
      cmd.AppendArg("--model");
      cmd.AppendArg(effective_model);
    }
    if (!mcp_config_path.empty()) {
      cmd.AppendArg("--mcp-config");
      cmd.AppendArgPath(mcp_config_path);
    }
    if (!session_id.empty()) {
      cmd.AppendArg("--resume");
      cmd.AppendArg(session_id);
    }
  } else if (provider.id == "agy") {
    cmd.AppendArg("-p");
    cmd.AppendArg(prompt);
    cmd.AppendArg("--output-format");
    cmd.AppendArg("stream-json");
    cmd.AppendArg("--dangerously-skip-permissions");
    if (!effective_model.empty()) {
      cmd.AppendArg("--model");
      cmd.AppendArg(effective_model);
    }
    if (!session_id.empty()) {
      cmd.AppendArg("-r");
      cmd.AppendArg(session_id);
    }
  } else if (provider.id == "grok") {
    cmd.AppendArg("-p");
    cmd.AppendArg(prompt);
    cmd.AppendArg("--output-format");
    cmd.AppendArg("streaming-json");
    cmd.AppendArg("--always-approve");
    if (!effective_model.empty()) {
      cmd.AppendArg("--model");
      cmd.AppendArg(effective_model);
    }
    if (!cwd.empty()) {
      cmd.AppendArg("--cwd");
      cmd.AppendArgPath(cwd);
    }
    if (!session_id.empty()) {
      cmd.AppendArg("-r");
      cmd.AppendArg(session_id);
    }
  } else if (provider.id == "codex") {
    cmd.AppendArg("exec");
    cmd.AppendArg("--json");
    cmd.AppendArg("--sandbox");
    cmd.AppendArg("workspace-write");
    cmd.AppendArg("--skip-git-repo-check");
    if (!mcp_script_path.empty()) {
      // Inject Xplor's native browser MCP server per-session via TOML config
      // overrides so Codex gets full browser control without mutating global
      // config.
      std::string escaped = mcp_script_path.AsUTF8Unsafe();
      base::ReplaceSubstringsAfterOffset(&escaped, 0, "\\", "\\\\");
      base::ReplaceSubstringsAfterOffset(&escaped, 0, "\"", "\\\"");
      cmd.AppendArg("-c");
#if BUILDFLAG(IS_WIN)
      cmd.AppendArg("mcp_servers.xplorer.command=\"python\"");
#else
      cmd.AppendArg("mcp_servers.xplorer.command=\"python3\"");
#endif
      cmd.AppendArg("-c");
      cmd.AppendArg("mcp_servers.xplorer.args=[\"" + escaped + "\"]");
    }
    if (!cwd.empty()) {
      cmd.AppendArg("-C");
      cmd.AppendArgPath(cwd);
    }
    if (!effective_model.empty()) {
      cmd.AppendArg("--model");
      cmd.AppendArg(effective_model);
    }
    cmd.AppendArg(prompt);
  } else if (provider.id == "gemini") {
    cmd.AppendArg("-p");
    cmd.AppendArg(prompt);
    cmd.AppendArg("--output-format");
    cmd.AppendArg("stream-json");
    cmd.AppendArg("--yolo");
    if (!effective_model.empty()) {
      cmd.AppendArg("-m");
      cmd.AppendArg(effective_model);
    }
    if (!session_id.empty()) {
      cmd.AppendArg("-r");
      cmd.AppendArg(session_id);
    }
  } else if (provider.id == "ollama") {
    cmd.AppendArg("run");
    cmd.AppendArg(effective_model.empty() ? "llama3.2" : effective_model);
    cmd.AppendArg(prompt);
  } else {
    cmd.AppendArg(prompt);
  }

  *cmd_out = std::move(cmd);
  return true;
}

void ParseStreamLine(const std::string& format,
                     const std::string& raw_line,
                     StreamParseState* state,
                     std::vector<StreamEvent>* events_out) {
  if (!state || !events_out)
    return;

  if (format == "text") {
    std::string cleaned = StripAnsi(raw_line);
    if (!cleaned.empty())
      EmitText(cleaned + "\n", state, events_out);
    return;
  }

  std::string trimmed = raw_line;
  base::TrimWhitespaceASCII(trimmed, base::TRIM_ALL, &trimmed);
  if (trimmed.empty())
    return;

  if (trimmed[0] == '{') {
    if (auto parsed = base::JSONReader::ReadDict(trimmed, base::JSON_PARSE_RFC)) {
      if (format == "agy") {
        if (parsed->FindString("event")) {
          ParseAgyJson(*parsed, state, events_out);
          return;
        }
        ParseClaudeOrAgyJson(*parsed, state, events_out);
        return;
      }
      if (format == "claude") {
        ParseClaudeOrAgyJson(*parsed, state, events_out);
        return;
      }
      if (format == "grok") {
        ParseGrokJson(*parsed, state, events_out);
        return;
      }
      if (format == "codex") {
        ParseCodexJson(*parsed, state, events_out);
        return;
      }
      if (format == "gemini") {
        ParseGeminiJson(*parsed, state, events_out);
        return;
      }
      // "auto": dispatch based on JSON event shape.
      if (parsed->FindString("event")) {
        ParseAgyJson(*parsed, state, events_out);
        return;
      }
      const std::string* type = parsed->FindString("type");
      if (type) {
        if (base::StartsWith(*type, "item.") ||
            base::StartsWith(*type, "thread.") ||
            base::StartsWith(*type, "turn.")) {
          ParseCodexJson(*parsed, state, events_out);
          return;
        }
        if (*type == "stream_event" || *type == "assistant" ||
            *type == "content_block_delta") {
          ParseClaudeOrAgyJson(*parsed, state, events_out);
          return;
        }
        if (*type == "message" || *type == "init") {
          ParseGeminiJson(*parsed, state, events_out);
          return;
        }
        ParseGrokJson(*parsed, state, events_out);
        return;
      }
    }
  }

  // Non-JSON line: in "auto" mode treat as plain text; in structured JSON modes
  // ignore banner/log chatter unless it's the only thing produced.
  if (format == "auto") {
    std::string cleaned = StripAnsi(raw_line);
    if (!cleaned.empty())
      EmitText(cleaned + "\n", state, events_out);
  }
}

}  // namespace cli_providers
}  // namespace agent_gateway
