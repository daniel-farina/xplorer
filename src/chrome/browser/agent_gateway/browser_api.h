// Copyright 2026 The Xplorer Authors.
// Use of this source code is governed by a BSD-style license.

#ifndef CHROME_BROWSER_AGENT_GATEWAY_BROWSER_API_H_
#define CHROME_BROWSER_AGENT_GATEWAY_BROWSER_API_H_

#include <string>
#include <vector>

#include "base/functional/callback.h"
#include "base/values.h"

namespace agent_gateway {

// Browser-level primitives for the Grok companion and MCP tools: bookmarks,
// history, tab management, groups, splits, and theme prefs. All methods run on
// the UI thread and invoke |callback| when done (history is async).
class BrowserApi {
 public:
  using DictCallback = base::OnceCallback<void(base::DictValue)>;

  static void ListBookmarks(DictCallback callback);
  static void AddBookmark(const std::string& url,
                          const std::string& title,
                          const std::string& parent_id,
                          DictCallback callback);
  static void RemoveBookmark(const std::string& id, DictCallback callback);
  static void QueryHistory(const std::string& query,
                           int limit,
                           DictCallback callback);
  static void ActivateTab(const std::string& tab_id, DictCallback callback);
  static void CloseTab(const std::string& tab_id, DictCallback callback);
  static void GroupTabs(const std::vector<std::string>& tab_ids,
                        const std::string& title,
                        DictCallback callback);
  // Tabs the user can regroup. Skips bookmark, agent, and scheduled tabs.
  // UI thread only.
  static base::ListValue SnapshotOrganizableTabs();
  // Folder titles and membership chosen by the model. |groups| is
  // [{"title","tab_ids":["session:index", ...]}]. UI thread only.
  static void ApplyModelTabGroups(base::ListValue groups, DictCallback callback);
  // Fixed site rules. The chat path does not use this; it asks the model.
  static void OrganizeTabs(DictCallback callback);
  static void SplitTab(const std::string& tab_id,
                       const std::string& layout,
                       DictCallback callback);
  // Title, URL and readable text of the focused window's active tab, for
  // chat questions about "this page". UI thread only.
  static void ReadActiveTab(DictCallback callback);
  static void GetTheme(DictCallback callback);
  static void SetTheme(const std::string& color_scheme,
                       DictCallback callback);

  // Unified search engine management backed by Chromium's TemplateURLService
  // so Omnibox, chrome://settings/searchEngines, Xplor /settings, and New Tab
  // (/search) stay 100% in sync. UI thread only.
  static void ListSearchEngines(DictCallback callback);
  static void SetDefaultSearchEngine(const std::string& id_or_keyword,
                                     DictCallback callback);
  static void AddCustomSearchEngine(const std::string& name,
                                    const std::string& keyword,
                                    const std::string& url_template,
                                    bool make_default,
                                    DictCallback callback);
  static void DeleteCustomSearchEngine(const std::string& keyword,
                                       DictCallback callback);
  static void ResolveDefaultSearchUrl(const std::string& query,
                                      DictCallback callback);
};

}  // namespace agent_gateway

#endif  // CHROME_BROWSER_AGENT_GATEWAY_BROWSER_API_H_