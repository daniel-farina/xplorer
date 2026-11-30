// Copyright 2026 The Xplorer Authors.
// Use of this source code is governed by a BSD-style license.

#include "chrome/browser/agent_gateway/browser_api.h"

#include <algorithm>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "base/callback_list.h"
#include "base/functional/bind.h"
#include "base/functional/callback_helpers.h"
#include "base/location.h"
#include "base/no_destructor.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_util.h"
#include "base/strings/utf_string_conversions.h"
#include "base/task/cancelable_task_tracker.h"
#include "chrome/browser/agent_gateway/agent_gateway.h"
#include "chrome/browser/agent_gateway/tab_ownership.h"
#include "base/strings/stringprintf.h"
#include "chrome/browser/search_engines/template_url_service_factory.h"
#include "chrome/browser/ui/color/chrome_color_id.h"
#include "components/search_engines/template_url.h"
#include "components/search_engines/template_url_data.h"
#include "components/search_engines/template_url_service.h"
#include "components/search_engines/template_url_starter_pack_data.h"
#include "ui/base/base_window.h"
#include "ui/color/color_id.h"
#include "ui/color/color_provider.h"
#include "ui/views/widget/widget.h"
#include "chrome/common/chrome_isolated_world_ids.h"
#include "components/tabs/public/tab_interface.h"
#include "content/public/browser/render_frame_host.h"
#include "chrome/browser/bookmarks/bookmark_model_factory.h"
#include "chrome/browser/history/history_service_factory.h"
#include "chrome/browser/profiles/profile_manager.h"
#include "chrome/browser/themes/theme_service.h"
#include "chrome/browser/themes/theme_service_factory.h"
#include "chrome/browser/ui/browser_commands.h"
#include "chrome/browser/ui/browser_window/public/browser_window_interface.h"
#include "chrome/browser/ui/browser_window/public/browser_window_interface_iterator.h"
#include "chrome/browser/ui/tabs/split_tab_metrics.h"
#include "chrome/browser/ui/tabs/tab_group_model.h"
#include "chrome/browser/ui/tabs/tab_strip_model.h"
#include "components/tabs/public/tab_group.h"
#include "components/bookmarks/browser/bookmark_model.h"
#include "components/bookmarks/browser/bookmark_node.h"
#include "components/bookmarks/browser/bookmark_utils.h"
#include "components/history/core/browser/history_service.h"
#include "components/history/core/browser/history_types.h"
#include "components/tab_groups/tab_group_visual_data.h"
#include "content/public/browser/web_contents.h"
#include "url/gurl.h"

namespace agent_gateway {
namespace {

TabStripModel* FindTabStrip(const std::string& tab_id, int* out_index) {
  std::vector<std::string> parts;
  size_t colon = tab_id.find(':');
  if (colon == std::string::npos)
    return nullptr;
  int sid = 0, index = 0;
  if (!base::StringToInt(tab_id.substr(0, colon), &sid) ||
      !base::StringToInt(tab_id.substr(colon + 1), &index)) {
    return nullptr;
  }
  for (BrowserWindowInterface* browser : GetAllBrowserWindowInterfaces()) {
    if (browser->GetSessionID().id() != sid)
      continue;
    TabStripModel* model = browser->GetTabStripModel();
    if (index >= 0 && index < model->count()) {
      *out_index = index;
      return model;
    }
  }
  return nullptr;
}

void AppendBookmarkNode(const bookmarks::BookmarkNode* node,
                        base::ListValue& out,
                        int depth) {
  if (!node)
    return;
  if (node->is_url()) {
    base::DictValue b;
    b.Set("id", base::NumberToString(node->id()));
    b.Set("type", "url");
    b.Set("title", base::UTF16ToUTF8(node->GetTitle()));
    b.Set("url", node->url().spec());
    b.Set("parent_id", base::NumberToString(node->parent()->id()));
    b.Set("depth", depth);
    out.Append(std::move(b));
  } else {
    base::DictValue f;
    f.Set("id", base::NumberToString(node->id()));
    f.Set("type", "folder");
    f.Set("title", base::UTF16ToUTF8(node->GetTitle()));
    f.Set("parent_id",
          node->parent() ? base::NumberToString(node->parent()->id()) : "0");
    f.Set("depth", depth);
    out.Append(std::move(f));
    for (const auto& child : node->children())
      AppendBookmarkNode(child.get(), out, depth + 1);
  }
}

const bookmarks::BookmarkNode* FindBookmarkNode(
    bookmarks::BookmarkModel* model,
    const std::string& id_str) {
  int64_t id = 0;
  if (!base::StringToInt64(id_str, &id))
    return nullptr;
  return bookmarks::GetBookmarkNodeByID(model, id);
}

}  // namespace

void BrowserApi::ListBookmarks(DictCallback callback) {
  Profile* profile = ProfileManager::GetLastUsedProfile();
  bookmarks::BookmarkModel* model =
      BookmarkModelFactory::GetForBrowserContext(profile);
  base::DictValue result;
  base::ListValue items;
  if (!model || !model->loaded()) {
    result.Set("error", "bookmark model not loaded");
    std::move(callback).Run(std::move(result));
    return;
  }
  AppendBookmarkNode(model->bookmark_bar_node(), items, 0);
  AppendBookmarkNode(model->other_node(), items, 0);
  result.Set("bookmarks", std::move(items));
  std::move(callback).Run(std::move(result));
}

void BrowserApi::AddBookmark(const std::string& url,
                             const std::string& title,
                             const std::string& parent_id,
                             DictCallback callback) {
  Profile* profile = ProfileManager::GetLastUsedProfile();
  bookmarks::BookmarkModel* model =
      BookmarkModelFactory::GetForBrowserContext(profile);
  base::DictValue result;
  if (!model || !model->loaded()) {
    result.Set("error", "bookmark model not loaded");
    std::move(callback).Run(std::move(result));
    return;
  }
  const bookmarks::BookmarkNode* parent = model->bookmark_bar_node();
  if (!parent_id.empty()) {
    parent = FindBookmarkNode(model, parent_id);
    if (!parent || !parent->is_folder()) {
      result.Set("error", "parent folder not found");
      std::move(callback).Run(std::move(result));
      return;
    }
  }
  GURL gurl(url);
  if (!gurl.is_valid()) {
    result.Set("error", "invalid url");
    std::move(callback).Run(std::move(result));
    return;
  }
  std::u16string u_title = base::UTF8ToUTF16(title);
  if (u_title.empty())
    u_title = base::UTF8ToUTF16(gurl.host());
  const bookmarks::BookmarkNode* node =
      model->AddURL(parent, parent->children().size(), u_title, gurl);
  result.Set("ok", true);
  result.Set("id", base::NumberToString(node->id()));
  std::move(callback).Run(std::move(result));
}

void BrowserApi::RemoveBookmark(const std::string& id,
                                DictCallback callback) {
  Profile* profile = ProfileManager::GetLastUsedProfile();
  bookmarks::BookmarkModel* model =
      BookmarkModelFactory::GetForBrowserContext(profile);
  base::DictValue result;
  if (!model || !model->loaded()) {
    result.Set("error", "bookmark model not loaded");
    std::move(callback).Run(std::move(result));
    return;
  }
  const bookmarks::BookmarkNode* node = FindBookmarkNode(model, id);
  if (!node || model->is_permanent_node(node)) {
    result.Set("error", "bookmark not found or cannot remove permanent folder");
    std::move(callback).Run(std::move(result));
    return;
  }
  model->Remove(node, bookmarks::metrics::BookmarkEditSource::kOther,
                FROM_HERE);
  result.Set("ok", true);
  std::move(callback).Run(std::move(result));
}

void BrowserApi::QueryHistory(const std::string& query,
                              int limit,
                              DictCallback callback) {
  Profile* profile = ProfileManager::GetLastUsedProfile();
  history::HistoryService* history =
      HistoryServiceFactory::GetForProfile(profile,
                                           ServiceAccessType::EXPLICIT_ACCESS);
  base::DictValue result;
  if (!history) {
    result.Set("error", "history service unavailable");
    std::move(callback).Run(std::move(result));
    return;
  }
  if (limit <= 0)
    limit = 50;
  auto tracker = std::make_unique<base::CancelableTaskTracker>();
  base::CancelableTaskTracker* raw_tracker = tracker.get();
  history->QueryHistory(
      base::UTF8ToUTF16(query), history::QueryOptions(),
      base::BindOnce(
          [](DictCallback cb, int lim,
             std::unique_ptr<base::CancelableTaskTracker> /*owned_tracker*/,
             history::QueryResults results) {
            base::DictValue out;
            base::ListValue entries;
            int count = 0;
            for (const auto& row : results) {
              if (count++ >= lim)
                break;
              base::DictValue e;
              e.Set("url", row.url().spec());
              e.Set("title", base::UTF16ToUTF8(row.title()));
              e.Set("visit_count", static_cast<int>(row.visit_count()));
              e.Set("typed_count", static_cast<int>(row.typed_count()));
              e.Set("last_visit",
                    static_cast<double>(
                        row.last_visit().InSecondsFSinceUnixEpoch()));
              entries.Append(std::move(e));
            }
            out.Set("history", std::move(entries));
            std::move(cb).Run(std::move(out));
          },
          std::move(callback), limit, std::move(tracker)),
      raw_tracker);
}

void BrowserApi::ActivateTab(const std::string& tab_id,
                             DictCallback callback) {
  base::DictValue result;
  int index = 0;
  TabStripModel* model = FindTabStrip(tab_id, &index);
  if (!model) {
    result.Set("error", "tab not found");
    std::move(callback).Run(std::move(result));
    return;
  }
  model->ActivateTabAt(index);
  result.Set("ok", true);
  std::move(callback).Run(std::move(result));
}

void BrowserApi::CloseTab(const std::string& tab_id, DictCallback callback) {
  base::DictValue result;
  int index = 0;
  TabStripModel* model = FindTabStrip(tab_id, &index);
  if (!model) {
    result.Set("error", "tab not found");
    std::move(callback).Run(std::move(result));
    return;
  }
  // A persistent bookmark tab (the xAI "Bookmarks" group) must NOT be closeable
  // via the API: an agent or scheduled task could otherwise close it, which drops
  // it from the bookmark config -- the recurring bookmark-config drift was a
  // scheduled-task agent DELETE'ing bookmark tabs over idle gaps. The user can
  // still close one via the native tab X (a different, non-API path), which is the
  // intended closeable behavior; agents manage bookmarks via /api/settings.
  content::WebContents* wc = model->GetWebContentsAt(index);
  TabOwnership* own = wc ? TabOwnership::Get(wc) : nullptr;
  if (own && own->bookmark_node_id != 0) {
    result.Set("error",
               "cannot close a bookmark tab via the API; manage bookmarks via "
               "/api/settings");
    std::move(callback).Run(std::move(result));
    return;
  }
  model->CloseWebContentsAt(index, TabCloseTypes::CLOSE_USER_GESTURE);
  result.Set("ok", true);
  std::move(callback).Run(std::move(result));
}

bool HostIs(const std::string& host, const char* domain) {
  if (host == domain)
    return true;
  return base::EndsWith(host, std::string(".") + domain,
                        base::CompareCase::SENSITIVE);
}

std::string BareHost(const std::string& host) {
  if (base::StartsWith(host, "www.", base::CompareCase::SENSITIVE))
    return host.substr(4);
  return host;
}

// Named folder, or empty when the tab should only join a folder if another
// open tab shares its site.
std::string TabCategory(const GURL& url, const std::string& title) {
  const std::string spec = base::ToLowerASCII(url.spec());
  const std::string host = base::ToLowerASCII(url.host());
  const std::string lower_title = base::ToLowerASCII(title);
  if (url.SchemeIs("chrome") || url.SchemeIs("chrome-untrusted"))
    return "Browser";
  int gw_port = 9334;
  if (auto* gw = AgentGateway::GetInstance(); gw && gw->port() > 0)
    gw_port = gw->port();
  const std::string gw_port_str = base::NumberToString(gw_port);
  if (host == "localhost" ||
      (host == "127.0.0.1" && url.port() != gw_port_str))
    return "Code";
  if (host == "127.0.0.1" && url.port() == gw_port_str)
    return "Xplor";
  if (HostIs(host, "grok.com") || HostIs(host, "grok.x.ai"))
    return "Grok";
  if (HostIs(host, "x.com") || HostIs(host, "twitter.com"))
    return "X";
  if (HostIs(host, "youtube.com") || HostIs(host, "youtu.be"))
    return "Video";
  if (HostIs(host, "gmail.com") || HostIs(host, "mail.google.com") ||
      HostIs(host, "outlook.live.com") || HostIs(host, "outlook.office.com") ||
      spec.find("mail.google.com") != std::string::npos ||
      spec.find("/gmail") != std::string::npos)
    return "Mail";
  if (spec.find("docs.google.com") != std::string::npos ||
      spec.find("drive.google.com") != std::string::npos ||
      HostIs(host, "notion.so") || HostIs(host, "notion.site"))
    return "Docs";
  if (spec.find("maps.google.") != std::string::npos ||
      HostIs(host, "maps.google.com"))
    return "Maps";
  if (HostIs(host, "google.com") || HostIs(host, "bing.com") ||
      HostIs(host, "duckduckgo.com"))
    return "Search";
  if (HostIs(host, "github.com") || HostIs(host, "gitlab.com") ||
      HostIs(host, "stackoverflow.com"))
    return "Code";
  if (HostIs(host, "wikipedia.org") || HostIs(host, "grokipedia.com"))
    return "Reference";
  if (HostIs(host, "amazon.com") || HostIs(host, "amazon.co.uk") ||
      HostIs(host, "ebay.com"))
    return "Shopping";
  if (HostIs(host, "reddit.com") || HostIs(host, "facebook.com") ||
      HostIs(host, "instagram.com") || HostIs(host, "linkedin.com") ||
      HostIs(host, "tiktok.com"))
    return "Social";
  if (host.find("news") != std::string::npos || HostIs(host, "cnn.com") ||
      host.find("bbc.") != std::string::npos || HostIs(host, "nytimes.com") ||
      HostIs(host, "theguardian.com") || HostIs(host, "reuters.com") ||
      HostIs(host, "apnews.com") ||
      lower_title.find("news") != std::string::npos)
    return "News";
  if (spec.find("/travel/") != std::string::npos ||
      spec.find("flight") != std::string::npos ||
      lower_title.find("flight") != std::string::npos ||
      HostIs(host, "airbnb.com") || HostIs(host, "booking.com"))
    return "Travel";
  if (HostIs(host, "nature.org") || HostIs(host, "worldwildlife.org") ||
      HostIs(host, "nationalgeographic.com") || HostIs(host, "nps.gov") ||
      HostIs(host, "audubon.org") || HostIs(host, "conservation.org") ||
      HostIs(host, "iucn.org") || HostIs(host, "fs.usda.gov") ||
      host.find("earthobservatory") != std::string::npos ||
      lower_title.find("wildlife") != std::string::npos ||
      lower_title.find("conservation") != std::string::npos)
    return "Nature";
  return std::string();
}

tab_groups::TabGroupColorId ColorForCategory(const std::string& category) {
  if (category == "Grok" || category == "X")
    return tab_groups::TabGroupColorId::kPurple;
  if (category == "Xplor" || category == "Search" || category == "Mail")
    return tab_groups::TabGroupColorId::kBlue;
  if (category == "News" || category == "Video")
    return tab_groups::TabGroupColorId::kRed;
  if (category == "Travel" || category == "Maps" || category == "Nature")
    return tab_groups::TabGroupColorId::kGreen;
  if (category == "Code" || category == "Development")
    return tab_groups::TabGroupColorId::kYellow;
  if (category == "Reference" || category == "Wiki")
    return tab_groups::TabGroupColorId::kCyan;
  if (category == "Social")
    return tab_groups::TabGroupColorId::kPink;
  if (category == "Shopping")
    return tab_groups::TabGroupColorId::kOrange;
  if (category == "Browser" || category == "Docs")
    return tab_groups::TabGroupColorId::kGrey;
  return tab_groups::TabGroupColorId::kGrey;
}

namespace {
// TabStripModel::AddToNewGroup() CHECK-aborts the entire browser process on
// duplicate or out-of-range indices. A model driving the browser can easily pass
// repeated, reordered, or stale tab ids (especially after opening many tabs), so
// always dedupe, drop anything no longer in the strip, and sort ascending before
// grouping — a bad tool argument must degrade gracefully, never crash.
std::optional<tab_groups::TabGroupId> FindGroupTitled(
    TabStripModel* model,
    const std::string& title) {
  TabGroupModel* groups = model->group_model();
  if (!groups)
    return std::nullopt;
  for (const tab_groups::TabGroupId& id : groups->ListTabGroups()) {
    const TabGroup* group = groups->GetTabGroup(id);
    if (!group || !group->visual_data())
      continue;
    if (base::UTF16ToUTF8(group->visual_data()->title()) == title)
      return id;
  }
  return std::nullopt;
}

std::vector<int> SanitizeTabIndices(TabStripModel* model,
                                    std::vector<int> indices) {
  std::vector<int> clean;
  for (int i : indices) {
    if (model->ContainsIndex(i) &&
        std::find(clean.begin(), clean.end(), i) == clean.end()) {
      clean.push_back(i);
    }
  }
  std::sort(clean.begin(), clean.end());
  return clean;
}
}  // namespace

base::ListValue BrowserApi::SnapshotOrganizableTabs() {
  base::ListValue tabs;
  for (BrowserWindowInterface* browser : GetAllBrowserWindowInterfaces()) {
    TabStripModel* model = browser->GetTabStripModel();
    const int sid = browser->GetSessionID().id();
    for (int i = 0; i < model->count(); ++i) {
      content::WebContents* wc = model->GetWebContentsAt(i);
      if (!wc)
        continue;
      TabOwnership* own = TabOwnership::Get(wc);
      if (own && (own->bookmark_node_id != 0 || !own->owner.empty() ||
                  !own->task_id.empty())) {
        continue;
      }
      base::DictValue t;
      t.Set("id", base::NumberToString(sid) + ":" + base::NumberToString(i));
      t.Set("url", wc->GetLastCommittedURL().spec());
      t.Set("title", base::UTF16ToUTF8(wc->GetTitle()));
      tabs.Append(std::move(t));
    }
  }
  return tabs;
}

void BrowserApi::ApplyModelTabGroups(base::ListValue groups,
                                     DictCallback callback) {
  std::map<std::string, content::WebContents*> by_id;
  for (BrowserWindowInterface* browser : GetAllBrowserWindowInterfaces()) {
    TabStripModel* model = browser->GetTabStripModel();
    const int sid = browser->GetSessionID().id();
    for (int i = 0; i < model->count(); ++i) {
      content::WebContents* wc = model->GetWebContentsAt(i);
      if (wc)
        by_id[base::NumberToString(sid) + ":" + base::NumberToString(i)] = wc;
    }
  }

  base::DictValue result;
  base::ListValue groups_out;
  int groups_created = 0;
  int assigned = 0;
  std::vector<content::WebContents*> used;
  for (const auto& v : groups) {
    if (!v.is_dict())
      continue;
    const std::string* title = v.GetDict().FindString("title");
    const base::ListValue* ids = v.GetDict().FindList("tab_ids");
    if (!title || title->empty() || !ids)
      continue;
    std::string folder = *title;
    if (folder.size() > 48)
      folder.resize(48);
    std::vector<content::WebContents*> members;
    for (const auto& id_value : *ids) {
      if (!id_value.is_string())
        continue;
      auto it = by_id.find(id_value.GetString());
      if (it == by_id.end() || !it->second)
        continue;
      if (std::find(used.begin(), used.end(), it->second) != used.end())
        continue;
      if (std::find(members.begin(), members.end(), it->second) !=
          members.end())
        continue;
      members.push_back(it->second);
    }
    if (members.empty())
      continue;
    TabStripModel* strip = nullptr;
    for (BrowserWindowInterface* browser : GetAllBrowserWindowInterfaces()) {
      TabStripModel* candidate = browser->GetTabStripModel();
      for (int i = 0; i < candidate->count(); ++i) {
        if (std::find(members.begin(), members.end(),
                      candidate->GetWebContentsAt(i)) != members.end()) {
          strip = candidate;
          break;
        }
      }
      if (strip)
        break;
    }
    if (!strip)
      continue;
    std::vector<int> indices;
    for (int i = 0; i < strip->count(); ++i) {
      content::WebContents* wc = strip->GetWebContentsAt(i);
      if (std::find(members.begin(), members.end(), wc) != members.end())
        indices.push_back(i);
    }
    indices = SanitizeTabIndices(strip, std::move(indices));
    if (indices.empty())
      continue;
    std::optional<tab_groups::TabGroupId> existing =
        FindGroupTitled(strip, folder);
    if (existing) {
      strip->AddToExistingGroup(indices, *existing, /*add_to_end=*/true);
    } else {
      existing = strip->AddToNewGroup(indices);
      ++groups_created;
    }
    const tab_groups::TabGroupId group = *existing;
    tab_groups::TabGroupVisualData visual_data(
        base::UTF8ToUTF16(folder), ColorForCategory(folder));
    strip->ChangeTabGroupVisuals(group, visual_data);
    for (int idx : indices) {
      if (content::WebContents* wc = strip->GetWebContentsAt(idx))
        used.push_back(wc);
    }
    assigned += static_cast<int>(indices.size());
    base::DictValue g;
    g.Set("title", folder);
    g.Set("group_id", group.ToString());
    base::ListValue tab_ids;
    const int sid = [&] {
      for (BrowserWindowInterface* browser : GetAllBrowserWindowInterfaces()) {
        if (browser->GetTabStripModel() == strip)
          return browser->GetSessionID().id();
      }
      return 0;
    }();
    for (int idx : indices) {
      tab_ids.Append(base::NumberToString(sid) + ":" +
                     base::NumberToString(idx));
    }
    g.Set("tab_ids", std::move(tab_ids));
    groups_out.Append(std::move(g));
  }
  result.Set("ok", true);
  result.Set("tabs", assigned);
  result.Set("groups_created", groups_created);
  result.Set("groups", std::move(groups_out));
  std::move(callback).Run(std::move(result));
}

void BrowserApi::OrganizeTabs(DictCallback callback) {
  base::DictValue result;
  base::ListValue groups_out;
  int total_tabs = 0;
  int groups_created = 0;

  for (BrowserWindowInterface* browser : GetAllBrowserWindowInterfaces()) {
    TabStripModel* model = browser->GetTabStripModel();
    // Keyed by folder title. Values are the contents to move; indices are
    // resolved after each move because grouping reorders the strip.
    std::map<std::string, std::vector<content::WebContents*>> buckets;
    std::map<std::string, bool> named_folder;
    for (int i = 0; i < model->count(); ++i) {
      content::WebContents* wc = model->GetWebContentsAt(i);
      if (!wc)
        continue;
      // Skip managed tabs (bookmarks / agent-owned / scheduled-task). They belong
      // to AgentTabGrouper's persistent Bookmarks/Agent/Scheduled groups; letting
      // organize bucket them by category scatters them out of those groups and the
      // grouper does not reclaim a tab already in a non-managed group.
      TabOwnership* own = TabOwnership::Get(wc);
      if (own && (own->bookmark_node_id != 0 || !own->owner.empty() ||
                  !own->task_id.empty())) {
        continue;
      }
      ++total_tabs;
      const GURL& url = wc->GetLastCommittedURL();
      const std::string named =
          TabCategory(url, base::UTF16ToUTF8(wc->GetTitle()));
      std::string key = named;
      if (key.empty())
        key = BareHost(base::ToLowerASCII(url.host()));
      if (key.empty())
        continue;
      named_folder[key] = !named.empty();
      buckets[key].push_back(wc);
    }
    const int sid = browser->GetSessionID().id();
    for (auto& [category, contents] : buckets) {
      // A lone unrecognized site stays loose. Two of the same site, or any
      // recognized kind of page, become a folder.
      if (!named_folder[category] && contents.size() < 2)
        continue;
      std::vector<int> indices;
      for (int i = 0; i < model->count(); ++i) {
        content::WebContents* wc = model->GetWebContentsAt(i);
        if (std::find(contents.begin(), contents.end(), wc) != contents.end())
          indices.push_back(i);
      }
      indices = SanitizeTabIndices(model, std::move(indices));
      if (indices.empty())
        continue;
      std::optional<tab_groups::TabGroupId> existing =
          FindGroupTitled(model, category);
      if (existing) {
        model->AddToExistingGroup(indices, *existing, /*add_to_end=*/true);
      } else {
        existing = model->AddToNewGroup(indices);
        ++groups_created;
      }
      const tab_groups::TabGroupId group = *existing;
      tab_groups::TabGroupVisualData visual_data(
          base::UTF8ToUTF16(category), ColorForCategory(category));
      model->ChangeTabGroupVisuals(group, visual_data);

      base::DictValue g;
      g.Set("title", category);
      g.Set("group_id", group.ToString());
      base::ListValue tab_ids;
      for (int idx : indices) {
        tab_ids.Append(base::NumberToString(sid) + ":" +
                       base::NumberToString(idx));
      }
      g.Set("tab_ids", std::move(tab_ids));
      groups_out.Append(std::move(g));
    }
  }

  result.Set("ok", true);
  result.Set("tabs", total_tabs);
  result.Set("groups_created", groups_created);
  result.Set("groups", std::move(groups_out));
  std::move(callback).Run(std::move(result));
}

void BrowserApi::GroupTabs(const std::vector<std::string>& tab_ids,
                            const std::string& title,
                            DictCallback callback) {
  base::DictValue result;
  if (tab_ids.empty()) {
    result.Set("error", "no tabs specified");
    std::move(callback).Run(std::move(result));
    return;
  }
  TabStripModel* model = nullptr;
  std::vector<int> indices;
  for (const std::string& id : tab_ids) {
    int index = 0;
    TabStripModel* m = FindTabStrip(id, &index);
    if (!m) {
      result.Set("error", "tab not found: " + id);
      std::move(callback).Run(std::move(result));
      return;
    }
    if (!model)
      model = m;
    else if (model != m) {
      result.Set("error", "tabs must be in the same window");
      std::move(callback).Run(std::move(result));
      return;
    }
    indices.push_back(index);
  }
  indices = SanitizeTabIndices(model, std::move(indices));
  if (indices.empty()) {
    result.Set("error", "no valid tabs to group");
    std::move(callback).Run(std::move(result));
    return;
  }
  tab_groups::TabGroupId group = model->AddToNewGroup(indices);
  if (!title.empty()) {
    tab_groups::TabGroupVisualData visual_data(base::UTF8ToUTF16(title),
                                               tab_groups::TabGroupColorId::kGrey);
    model->ChangeTabGroupVisuals(group, visual_data);
  }
  result.Set("ok", true);
  result.Set("group_id", group.ToString());
  std::move(callback).Run(std::move(result));
}

void BrowserApi::SplitTab(const std::string& tab_id,
                          const std::string& layout,
                          DictCallback callback) {
  base::DictValue result;
  int index = 0;
  TabStripModel* model = FindTabStrip(tab_id, &index);
  if (!model) {
    result.Set("error", "tab not found");
    std::move(callback).Run(std::move(result));
    return;
  }
  model->ActivateTabAt(index);
  BrowserWindowInterface* browser = nullptr;
  for (BrowserWindowInterface* b : GetAllBrowserWindowInterfaces()) {
    if (b->GetTabStripModel() == model) {
      browser = b;
      break;
    }
  }
  if (!browser) {
    result.Set("error", "browser window not found");
    std::move(callback).Run(std::move(result));
    return;
  }
  split_tabs::SplitTabLayout split_layout =
      layout == "stacked" ? split_tabs::SplitTabLayout::kStacked
                          : split_tabs::SplitTabLayout::kSideBySide;
  chrome::NewSplitTab(browser, split_layout,
                      split_tabs::SplitTabCreatedSource::kExtensionsApi);
  result.Set("ok", true);
  std::move(callback).Run(std::move(result));
}

namespace {

// Same readability-style pass the agent gateway uses: drop page chrome, keep
// the main article text.
constexpr char16_t kReadPageJs[] = uR"js(
(() => {
  const kill = 'script,style,noscript,svg,nav,footer,header,aside,iframe';
  const doc = document.cloneNode(true);
  doc.querySelectorAll(kill).forEach(n => n.remove());
  const main = doc.querySelector('main,article,[role=main]') || doc.body;
  return (main ? main.innerText : '').replace(/\n{3,}/g, '\n\n').trim();
})()
)js";

// Enough for a long article without blowing up the request.
constexpr size_t kMaxPageTextBytes = 24000;

}  // namespace

void BrowserApi::ReadActiveTab(DictCallback callback) {
  base::DictValue result;
  BrowserWindowInterface* bwi =
      GetLastActiveBrowserWindowInterfaceWithAnyProfile();
  tabs::TabInterface* tab = bwi ? bwi->GetActiveTabInterface() : nullptr;
  content::WebContents* wc = tab ? tab->GetContents() : nullptr;
  if (!wc) {
    result.Set("error", "no active tab");
    std::move(callback).Run(std::move(result));
    return;
  }
  const GURL url = wc->GetLastCommittedURL();
  result.Set("title", base::UTF16ToUTF8(wc->GetTitle()));
  result.Set("url", url.spec());
  content::RenderFrameHost* rfh = wc->GetPrimaryMainFrame();
  if (!url.SchemeIsHTTPOrHTTPS() || !rfh || !rfh->IsRenderFrameLive()) {
    result.Set("text", "");
    std::move(callback).Run(std::move(result));
    return;
  }
  rfh->ExecuteJavaScriptInIsolatedWorld(
      kReadPageJs,
      base::BindOnce(
          [](base::DictValue result, DictCallback callback, base::Value value) {
            std::string text = value.is_string() ? value.GetString() : "";
            base::TruncateUTF8ToByteSize(text, kMaxPageTextBytes, &text);
            result.Set("text", std::move(text));
            std::move(callback).Run(std::move(result));
          },
          std::move(result), std::move(callback)),
      ISOLATED_WORLD_ID_CHROME_INTERNAL);
}

void BrowserApi::GetTheme(DictCallback callback) {
  Profile* profile = ProfileManager::GetLastUsedProfile();
  ThemeService* theme = ThemeServiceFactory::GetForProfile(profile);
  base::DictValue result;
  if (!theme) {
    result.Set("error", "theme service unavailable");
    std::move(callback).Run(std::move(result));
    return;
  }
  switch (theme->GetBrowserColorScheme()) {
    case ThemeService::BrowserColorScheme::kDark:
      result.Set("color_scheme", "dark");
      break;
    case ThemeService::BrowserColorScheme::kLight:
      result.Set("color_scheme", "light");
      break;
    case ThemeService::BrowserColorScheme::kSystem:
    default:
      result.Set("color_scheme", "system");
      break;
  }
  result.Set("using_custom_theme", theme->UsingExtensionTheme());

  // The colors Chrome computed for the current theme, so Xplor's own pages
  // (chat, settings, new tab) can match the window like Chrome's side panels
  // and new-tab page do. Absent for the default theme: those pages keep their
  // neutral black/white look.
  const bool themed = theme->GetUserColor().has_value() ||
                      theme->UsingExtensionTheme() ||
                      theme->UsingAutogeneratedTheme();
  result.Set("themed", themed);
  BrowserWindowInterface* bwi =
      GetLastActiveBrowserWindowInterfaceWithAnyProfile();
  views::Widget* widget =
      bwi && bwi->GetWindow()
          ? views::Widget::GetWidgetForNativeWindow(
                bwi->GetWindow()->GetNativeWindow())
          : nullptr;
  const ui::ColorProvider* colors =
      widget ? widget->GetColorProvider() : nullptr;
  if (themed && colors) {
    auto hex = [colors](ui::ColorId id) {
      const SkColor c = colors->GetColor(id);
      return base::StringPrintf("#%02x%02x%02x", SkColorGetR(c),
                                SkColorGetG(c), SkColorGetB(c));
    };
    base::DictValue palette;
    palette.Set("frame", hex(ui::kColorSysBase));
    palette.Set("surface", hex(ui::kColorSysBaseContainer));
    palette.Set("surface_elevated", hex(ui::kColorSysBaseContainerElevated));
    palette.Set("text", hex(ui::kColorSysOnSurface));
    palette.Set("text_secondary", hex(ui::kColorSysOnSurfaceSubtle));
    palette.Set("divider", hex(ui::kColorSysDivider));
    palette.Set("primary", hex(ui::kColorSysPrimary));
    palette.Set("on_primary", hex(ui::kColorSysOnPrimary));
    palette.Set("toolbar", hex(kColorToolbar));
    result.Set("palette", std::move(palette));
  }
  std::move(callback).Run(std::move(result));
}

void BrowserApi::SetTheme(const std::string& color_scheme,
                          DictCallback callback) {
  Profile* profile = ProfileManager::GetLastUsedProfile();
  ThemeService* theme = ThemeServiceFactory::GetForProfile(profile);
  base::DictValue result;
  if (!theme) {
    result.Set("error", "theme service unavailable");
    std::move(callback).Run(std::move(result));
    return;
  }
  ThemeService::BrowserColorScheme scheme =
      ThemeService::BrowserColorScheme::kSystem;
  if (color_scheme == "dark")
    scheme = ThemeService::BrowserColorScheme::kDark;
  else if (color_scheme == "light")
    scheme = ThemeService::BrowserColorScheme::kLight;
  theme->SetBrowserColorScheme(scheme);
  result.Set("ok", true);
  result.Set("color_scheme", color_scheme);
  std::move(callback).Run(std::move(result));
}

namespace {

struct SearchPreset {
  const char* id;
  const char* name;
  const char* keyword;
  const char* search_url;
  const char* suggest_url;
  const char* favicon_url;
  bool is_ai;
};

int LiveGatewayPort() {
  if (auto* gw = AgentGateway::GetInstance(); gw && gw->port() > 0)
    return gw->port();
  return 9334;
}

std::string ResolvePresetUrl(const SearchPreset& p) {
  if (std::string(p.id) == "xplor_ai") {
    return base::StringPrintf("http://127.0.0.1:%d/?q={searchTerms}",
                              LiveGatewayPort());
  }
  return p.search_url;
}

const std::vector<SearchPreset>& SearchPresets() {
  static const base::NoDestructor<std::vector<SearchPreset>> kPresets({
      {"grok", "Grok", "grok.com", "https://grok.com/?q={searchTerms}", "",
       "https://grok.com/favicon.ico", true},
      {"google", "Google", "google.com",
       "https://www.google.com/search?q={searchTerms}",
       "https://www.google.com/complete/search?client=chrome&q={searchTerms}",
       "https://www.google.com/favicon.ico", false},
      {"duckduckgo", "DuckDuckGo", "duckduckgo.com",
       "https://duckduckgo.com/?q={searchTerms}",
       "https://duckduckgo.com/ac/?q={searchTerms}&type=list",
       "https://duckduckgo.com/favicon.ico", false},
      {"brave", "Brave Search", "search.brave.com",
       "https://search.brave.com/search?q={searchTerms}",
       "https://search.brave.com/api/suggest?q={searchTerms}",
       "https://search.brave.com/favicon.ico", false},
      {"bing", "Bing", "bing.com",
       "https://www.bing.com/search?q={searchTerms}",
       "https://api.bing.com/osjson.aspx?query={searchTerms}",
       "https://www.bing.com/favicon.ico", false},
      {"perplexity", "Perplexity", "perplexity.ai",
       "https://www.perplexity.ai/search?q={searchTerms}", "",
       "https://www.perplexity.ai/favicon.ico", true},
      {"kagi", "Kagi", "kagi.com",
       "https://kagi.com/search?q={searchTerms}",
       "https://kagi.com/api/autosuggest?q={searchTerms}",
       "https://kagi.com/favicon.ico", false},
      {"startpage", "Startpage", "startpage.com",
       "https://www.startpage.com/sp/search?query={searchTerms}", "",
       "https://www.startpage.com/favicon.ico", false},
      {"xplor_ai", "Xplor AI", "xplor.ai",
       "http://127.0.0.1:9334/?q={searchTerms}", "",
       "/xplor-icon.svg", true},
  });
  return *kPresets;
}

std::string MatchPresetIdForTemplateURL(const TemplateURL* turl) {
  if (!turl)
    return "";
  const std::string kw = base::ToLowerASCII(base::UTF16ToUTF8(turl->keyword()));
  const std::string url = base::ToLowerASCII(turl->url());
  for (const auto& p : SearchPresets()) {
    if (kw == p.keyword || kw == p.id)
      return p.id;
  }
  if (url.find("grok.com/") != std::string::npos) return "grok";
  if (url.find("google.") != std::string::npos ||
      url.find("{google:baseurl}") != std::string::npos)
    return "google";
  if (url.find("duckduckgo.com") != std::string::npos) return "duckduckgo";
  if (url.find("search.brave.com") != std::string::npos) return "brave";
  if (url.find("bing.com") != std::string::npos) return "bing";
  if (url.find("perplexity.ai") != std::string::npos) return "perplexity";
  if (url.find("kagi.com") != std::string::npos) return "kagi";
  if (url.find("startpage.com") != std::string::npos) return "startpage";
  if (url.find("127.0.0.1:") != std::string::npos &&
      url.find("/?q=") != std::string::npos)
    return "xplor_ai";
  return "";
}

TemplateURL* FindTemplateURLForPresetOrKeyword(TemplateURLService* service,
                                               const std::string& id_or_kw) {
  const std::string lower = base::ToLowerASCII(id_or_kw);
  const SearchPreset* preset = nullptr;
  for (const auto& p : SearchPresets()) {
    if (lower == p.id || lower == p.keyword) {
      preset = &p;
      break;
    }
  }
  for (TemplateURL* turl : service->GetTemplateURLs()) {
    if (!turl || turl->type() != TemplateURL::NORMAL)
      continue;
    const std::string kw = base::ToLowerASCII(base::UTF16ToUTF8(turl->keyword()));
    if (kw == lower)
      return turl;
    if (preset && MatchPresetIdForTemplateURL(turl) == preset->id)
      return turl;
  }
  return nullptr;
}

base::DictValue BuildSearchEnginesSnapshot(TemplateURLService* service) {
  base::DictValue out;
  out.Set("is_managed", service->is_default_search_managed());

  const TemplateURL* def = service->GetDefaultSearchProvider();
  std::string active_preset_id = MatchPresetIdForTemplateURL(def);
  base::DictValue def_dict;
  if (def) {
    def_dict.Set("id", active_preset_id.empty()
                           ? base::UTF16ToUTF8(def->keyword())
                           : active_preset_id);
    def_dict.Set("name", base::UTF16ToUTF8(def->short_name()));
    def_dict.Set("keyword", base::UTF16ToUTF8(def->keyword()));
    def_dict.Set("search_url", def->url());
    def_dict.Set("favicon_url", def->favicon_url().spec());
    bool is_ai = (active_preset_id == "grok" ||
                  active_preset_id == "perplexity" ||
                  active_preset_id == "xplor_ai");
    def_dict.Set("is_ai", is_ai);
  }
  out.Set("default_engine", std::move(def_dict));

  base::ListValue presets_list;
  for (const auto& p : SearchPresets()) {
    base::DictValue pd;
    pd.Set("id", p.id);
    pd.Set("name", p.name);
    pd.Set("keyword", p.keyword);
    pd.Set("search_url", ResolvePresetUrl(p));
    pd.Set("favicon_url", p.favicon_url);
    pd.Set("is_ai", p.is_ai);
    pd.Set("is_default", !active_preset_id.empty() && active_preset_id == p.id);
    presets_list.Append(std::move(pd));
  }
  out.Set("presets", std::move(presets_list));

  base::ListValue custom_list;
  for (TemplateURL* turl : service->GetTemplateURLs()) {
    if (!turl || turl->type() != TemplateURL::NORMAL)
      continue;
    if (turl->starter_pack_id() !=
        template_url_starter_pack_data::StarterPackId::kNone) {
      continue;
    }
    const std::string preset_id = MatchPresetIdForTemplateURL(turl);
    if (!preset_id.empty())
      continue;
    if (turl->url().find("{searchTerms}") == std::string::npos)
      continue;
    base::DictValue ed;
    ed.Set("id", base::UTF16ToUTF8(turl->keyword()));
    ed.Set("name", base::UTF16ToUTF8(turl->short_name()));
    ed.Set("keyword", base::UTF16ToUTF8(turl->keyword()));
    ed.Set("search_url", turl->url());
    ed.Set("favicon_url", turl->favicon_url().spec());
    ed.Set("is_default", def && def->id() == turl->id());
    ed.Set("prepopulated", turl->prepopulate_id() != 0);
    custom_list.Append(std::move(ed));
  }
  out.Set("custom_engines", std::move(custom_list));
  return out;
}

void RunWhenTemplateURLServiceLoaded(
    base::OnceCallback<void(TemplateURLService*)> action,
    BrowserApi::DictCallback on_unavailable) {
  Profile* profile = ProfileManager::GetLastUsedProfile();
  TemplateURLService* service =
      profile ? TemplateURLServiceFactory::GetForProfile(profile) : nullptr;
  if (!service) {
    base::DictValue err;
    err.Set("error", "search engine service unavailable");
    std::move(on_unavailable).Run(std::move(err));
    return;
  }
  if (service->loaded()) {
    std::move(action).Run(service);
    return;
  }
  auto sub = std::make_shared<base::CallbackListSubscription>();
  *sub = service->RegisterOnLoadedCallback(base::BindOnce(
      [](TemplateURLService* svc,
         base::OnceCallback<void(TemplateURLService*)> fn,
         std::shared_ptr<base::CallbackListSubscription> /*keep_alive*/) {
        std::move(fn).Run(svc);
      },
      service, std::move(action), sub));
  service->Load();
}

}  // namespace

void BrowserApi::ListSearchEngines(DictCallback callback) {
  auto split = base::SplitOnceCallback(std::move(callback));
  RunWhenTemplateURLServiceLoaded(
      base::BindOnce(
          [](DictCallback cb, TemplateURLService* service) {
            std::move(cb).Run(BuildSearchEnginesSnapshot(service));
          },
          std::move(split.first)),
      std::move(split.second));
}

void BrowserApi::SetDefaultSearchEngine(const std::string& id_or_keyword,
                                        DictCallback callback) {
  auto split = base::SplitOnceCallback(std::move(callback));
  RunWhenTemplateURLServiceLoaded(
      base::BindOnce(
          [](std::string target, DictCallback cb,
             TemplateURLService* service) {
            if (service->is_default_search_managed()) {
              base::DictValue err;
              err.Set("error", "default search engine is managed by policy");
              std::move(cb).Run(std::move(err));
              return;
            }
            const std::string lower = base::ToLowerASCII(target);
            TemplateURL* turl =
                FindTemplateURLForPresetOrKeyword(service, lower);
            const SearchPreset* preset = nullptr;
            for (const auto& p : SearchPresets()) {
              if (lower == p.id || lower == p.keyword) {
                preset = &p;
                break;
              }
            }
            // Keep Xplor AI URL pinned to the live gateway port if port changed.
            if (preset && std::string(preset->id) == "xplor_ai" && turl) {
              const std::string want = ResolvePresetUrl(*preset);
              if (turl->url() != want) {
                service->ResetTemplateURL(turl, base::UTF8ToUTF16(preset->name),
                                          base::UTF8ToUTF16(preset->keyword),
                                          want);
              }
            }
            if (!turl && preset) {
              TemplateURLData data;
              data.SetShortName(base::UTF8ToUTF16(preset->name));
              data.SetKeyword(base::UTF8ToUTF16(preset->keyword));
              data.SetURL(ResolvePresetUrl(*preset));
              if (preset->suggest_url && preset->suggest_url[0])
                data.suggestions_url = preset->suggest_url;
              if (preset->favicon_url && preset->favicon_url[0])
                data.favicon_url = GURL(preset->favicon_url);
              data.is_active = TemplateURLData::ActiveStatus::kTrue;
              turl = service->Add(std::make_unique<TemplateURL>(data));
            }
            if (!turl) {
              base::DictValue err;
              err.Set("error", "search engine not found: " + target);
              std::move(cb).Run(std::move(err));
              return;
            }
            service->SetUserSelectedDefaultSearchProvider(turl);
            base::DictValue out = BuildSearchEnginesSnapshot(service);
            out.Set("ok", true);
            std::move(cb).Run(std::move(out));
          },
          id_or_keyword, std::move(split.first)),
      std::move(split.second));
}

void BrowserApi::AddCustomSearchEngine(const std::string& name,
                                       const std::string& keyword,
                                       const std::string& url_template,
                                       bool make_default,
                                       DictCallback callback) {
  auto split = base::SplitOnceCallback(std::move(callback));
  RunWhenTemplateURLServiceLoaded(
      base::BindOnce(
          [](std::string name, std::string keyword, std::string url_tpl,
             bool make_def, DictCallback cb, TemplateURLService* service) {
            std::string trimmed_name;
            base::TrimWhitespaceASCII(name, base::TRIM_ALL, &trimmed_name);
            std::string trimmed_kw;
            base::TrimWhitespaceASCII(keyword, base::TRIM_ALL, &trimmed_kw);
            std::string trimmed_url;
            base::TrimWhitespaceASCII(url_tpl, base::TRIM_ALL, &trimmed_url);
            if (trimmed_name.empty() || trimmed_kw.empty() ||
                trimmed_url.empty()) {
              base::DictValue err;
              err.Set("error", "name, keyword, and URL template are required");
              std::move(cb).Run(std::move(err));
              return;
            }
            base::ReplaceSubstringsAfterOffset(&trimmed_url, 0, "%s",
                                               "{searchTerms}");
            if (trimmed_url.find("{searchTerms}") == std::string::npos) {
              base::DictValue err;
              err.Set("error",
                      "URL template must contain %s or {searchTerms}");
              std::move(cb).Run(std::move(err));
              return;
            }
            std::string test_url = trimmed_url;
            base::ReplaceSubstringsAfterOffset(&test_url, 0, "{searchTerms}",
                                               "test");
            GURL g(test_url);
            if (!g.is_valid() || !g.SchemeIsHTTPOrHTTPS()) {
              base::DictValue err;
              err.Set("error", "URL must start with http:// or https://");
              std::move(cb).Run(std::move(err));
              return;
            }
            TemplateURL* existing =
                service->GetTemplateURLForKeyword(base::UTF8ToUTF16(trimmed_kw));
            TemplateURL* turl = nullptr;
            if (existing) {
              service->ResetTemplateURL(existing,
                                        base::UTF8ToUTF16(trimmed_name),
                                        base::UTF8ToUTF16(trimmed_kw),
                                        trimmed_url);
              turl = existing;
            } else {
              TemplateURLData data;
              data.SetShortName(base::UTF8ToUTF16(trimmed_name));
              data.SetKeyword(base::UTF8ToUTF16(trimmed_kw));
              data.SetURL(trimmed_url);
              data.is_active = TemplateURLData::ActiveStatus::kTrue;
              turl = service->Add(std::make_unique<TemplateURL>(data));
            }
            if (make_def && turl && !service->is_default_search_managed())
              service->SetUserSelectedDefaultSearchProvider(turl);
            base::DictValue out = BuildSearchEnginesSnapshot(service);
            out.Set("ok", true);
            std::move(cb).Run(std::move(out));
          },
          name, keyword, url_template, make_default, std::move(split.first)),
      std::move(split.second));
}

void BrowserApi::DeleteCustomSearchEngine(const std::string& keyword,
                                          DictCallback callback) {
  auto split = base::SplitOnceCallback(std::move(callback));
  RunWhenTemplateURLServiceLoaded(
      base::BindOnce(
          [](std::string kw, DictCallback cb, TemplateURLService* service) {
            TemplateURL* turl =
                service->GetTemplateURLForKeyword(base::UTF8ToUTF16(kw));
            if (!turl) {
              base::DictValue err;
              err.Set("error", "search engine not found");
              std::move(cb).Run(std::move(err));
              return;
            }
            const TemplateURL* def = service->GetDefaultSearchProvider();
            if (def && def->id() == turl->id()) {
              base::DictValue err;
              err.Set("error", "cannot delete the active default search engine");
              std::move(cb).Run(std::move(err));
              return;
            }
            service->Remove(turl);
            base::DictValue out = BuildSearchEnginesSnapshot(service);
            out.Set("ok", true);
            std::move(cb).Run(std::move(out));
          },
          keyword, std::move(split.first)),
      std::move(split.second));
}

void BrowserApi::ResolveDefaultSearchUrl(const std::string& query,
                                         DictCallback callback) {
  auto split = base::SplitOnceCallback(std::move(callback));
  RunWhenTemplateURLServiceLoaded(
      base::BindOnce(
          [](std::string q, DictCallback cb, TemplateURLService* service) {
            GURL dest = service->GenerateSearchURLForDefaultSearchProvider(
                base::UTF8ToUTF16(q));
            base::DictValue out;
            if (dest.is_valid()) {
              out.Set("ok", true);
              out.Set("url", dest.spec());
            } else {
              out.Set("error", "no default search engine");
            }
            std::move(cb).Run(std::move(out));
          },
          query, std::move(split.first)),
      std::move(split.second));
}

}  // namespace agent_gateway