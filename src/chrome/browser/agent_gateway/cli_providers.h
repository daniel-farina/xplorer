// Copyright 2026 The Xplorer Authors.
// Use of this source code is governed by a BSD-style license.

#ifndef CHROME_BROWSER_AGENT_GATEWAY_CLI_PROVIDERS_H_
#define CHROME_BROWSER_AGENT_GATEWAY_CLI_PROVIDERS_H_

#include <map>
#include <optional>
#include <string>
#include <vector>

#include "base/command_line.h"
#include "base/files/file_path.h"
#include "base/values.h"

namespace agent_gateway {
namespace cli_providers {

struct CliProvider {
  std::string id;
  std::string name;
  std::string description;
  std::string binary;
  std::string override_path;
  std::string resolved_path;
  // Output parser format: "claude", "agy", "grok", "codex", "gemini",
  // "text", or "auto".
  std::string format;
  // Optional custom argument template (space-separated with quote support).
  // Supported placeholders: {{prompt}}, {{cwd}}, {{session_id}}, {{model}},
  // {{mcp_config}}. Used for custom providers (or when set explicitly).
  std::string args_template;
  std::string default_model;
  bool builtin = false;
  bool installed = false;
  bool enabled = true;
};

struct StreamEvent {
  // One of: "thought", "tool", "text", "error".
  std::string type;
  std::string data;
  std::string name;
};

struct StreamParseState {
  bool saw_deltas = false;
  bool saw_any_text = false;
  std::string session_id;
  std::string full_text;
  std::string last_error;
};

// Model ID convention: "cli:<provider_id>" (CLI default model) or
// "cli:<provider_id>/<sub_model>" (specific model inside that CLI).
bool IsCliModel(const std::string& model);
std::string CliIdFromModel(const std::string& model);
std::string CliSubModelFromModel(const std::string& model);
std::string ModelIdForProvider(const std::string& provider_id,
                               const std::string& sub_model = std::string());
std::string DisplayNameForModel(const std::string& model);

// Resolves all built-in + custom providers from disk and probes binary paths.
std::vector<CliProvider> LoadAllProviders();
std::optional<CliProvider> FindProvider(const std::string& id);

// Returns `{ok: true, providers: [...]}` for GET /api/cli-providers.
base::DictValue ListProvidersDict();

// Creates a custom provider or updates an existing built-in/custom provider.
// Returns `{ok: true, provider: {...}, providers: [...]}` or `{error: "..."}`.
base::DictValue UpsertProviderFromDict(const base::DictValue& body);

// Deletes a custom provider (built-ins cannot be deleted, only disabled).
base::DictValue RemoveCustomProvider(const std::string& id);

// Verifies that the provider binary resolves and runs a quick `--version` probe.
base::DictValue TestProvider(const std::string& id);

// Clears all cached sub-model discovery results so the next query probes fresh.
void InvalidateAllModelCaches();

// Returns model entries `{id: "cli:<id>", label: "<Name>", provider: "local-cli",
// cli_id: "<id>"}` for every installed and enabled provider.
base::ListValue ListEnabledModelEntries();

// Builds an augmented PATH string that includes Homebrew, ~/.local/bin, nvm,
// bun, cargo, etc., plus the directory of |binary_path| so shebangs like
// `#!/usr/bin/env node` work when Xplor is launched from Finder/Dock.
std::string BuildAugmentedPath(const base::FilePath& binary_path);

// Locates Xplor's bundled sdk/xplorer_mcp.py script.
base::FilePath FindMcpScriptPath(const base::FilePath& companion_ui_dir);

// Ensures Xplor's native browser MCP server ("xplorer") is registered for CLIs
// that store MCP configs via a CLI command (e.g. `agy mcp add`, `gemini mcp
// add`). Runs at most once per provider per browser session.
void EnsureProviderMcpConfigured(const CliProvider& provider,
                                 const base::FilePath& mcp_script_path);

// Writes a temporary MCP config JSON pointing to Xplor's sdk/xplorer_mcp.py
// with explicit gateway URL/token env vars. Returns empty path if xplorer_mcp.py
// cannot be located or writing fails. Caller should delete the temp file on exit.
base::FilePath WriteEphemeralMcpConfig(const base::FilePath& companion_ui_dir,
                                       int gateway_port,
                                       const std::string& gateway_token,
                                       const std::string& agent_id,
                                       const std::string& agent_model);

// Builds the executable command line and child environment for |provider|.
// |explicit_model| overrides |provider.default_model| when non-empty.
// Returns false and sets |error_out| if the provider binary is missing or invalid.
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
                          std::string* error_out);

// Parses a single line of stdout from a CLI provider according to |format| and
// appends normalized Xplor stream events into |events_out|.
void ParseStreamLine(const std::string& format,
                     const std::string& raw_line,
                     StreamParseState* state,
                     std::vector<StreamEvent>* events_out);

}  // namespace cli_providers
}  // namespace agent_gateway

#endif  // CHROME_BROWSER_AGENT_GATEWAY_CLI_PROVIDERS_H_
