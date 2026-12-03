// Copyright 2026 The Xplorer Authors.
// Use of this source code is governed by a BSD-style license.

#include "chrome/browser/grok_companion/grok_companion_util.h"
#include "chrome/browser/grok_companion/grok_fab.h"
#include "chrome/browser/grok_companion/grok_web_bar.h"

#include <memory>
#include <utility>

#include "base/callback_list.h"
#include "base/files/file_util.h"
#include "base/files/file_path.h"
#include "base/functional/bind.h"
#include "base/json/json_writer.h"
#include "base/json/json_reader.h"
#include "base/no_destructor.h"
#include "base/strings/escape.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/utf_string_conversions.h"
#include "base/synchronization/lock.h"
#include "base/time/time.h"
#include "base/base64.h"
#include "base/memory/raw_ptr.h"
#include "chrome/browser/agent_gateway/agent_gateway.h"
#include "chrome/browser/agent_gateway/xplorer_paths.h"
#include "chrome/browser/image_editor/screenshot_flow.h"
#include "ui/gfx/image/image.h"
#include "chrome/browser/profiles/profile.h"
#include "chrome/browser/ui/browser_window/public/browser_window_features.h"
#include "chrome/browser/ui/browser_window/public/browser_window_interface.h"
#include "chrome/browser/ui/browser_window/public/browser_window_interface_iterator.h"
#include "chrome/browser/ui/navigator/browser_navigator.h"
#include "chrome/browser/ui/navigator/browser_navigator_params.h"
#include "chrome/browser/ui/tabs/tab_strip_model.h"
#include "components/tabs/public/tab_interface.h"
#include "chrome/browser/ui/side_panel/side_panel_entry.h"
#include "chrome/browser/ui/side_panel/side_panel_entry_id.h"
#include "chrome/browser/ui/side_panel/side_panel_enums.h"
#include "chrome/browser/ui/side_panel/side_panel_registry.h"
#include "chrome/browser/ui/side_panel/side_panel_ui.h"
#include "chrome/browser/ui/views/side_panel/side_panel_web_ui_view.h"
#include "chrome/common/webui_url_constants.h"
#include "content/public/browser/browser_thread.h"
#include "content/public/browser/navigation_controller.h"
#include "content/public/browser/navigation_entry.h"
#include "content/public/browser/web_contents.h"
#include "content/public/browser/web_contents_observer.h"
#include "ui/base/page_transition_types.h"
#include "ui/gfx/geometry/size.h"
#include "ui/views/controls/webview/webview.h"
#include "ui/views/controls/webview/unhandled_keyboard_event_handler.h"  // XPLORER
#include "content/public/browser/web_contents_delegate.h"  // XPLORER
#include "components/input/native_web_keyboard_event.h"  // XPLORER
#include "base/memory/raw_ptr.h"  // XPLORER
#include "base/memory/weak_ptr.h"  // XPLORER
#include "base/task/sequenced_task_runner.h"  // XPLORER
#include "url/gurl.h"

namespace grok_companion {
namespace {

constexpr char kGrokSettingsFile[] = "grok_settings.json";
constexpr char kGatewayFile[] = "gateway.json";

int GatewayPort() {
  if (auto* gw = agent_gateway::AgentGateway::GetInstance()) {
    const int p = gw->port();
    if (p > 0)
      return p;
  }
  base::FilePath gateway = xplorer_paths::Resolve(kGatewayFile);
  if (!gateway.empty()) {
    std::string json;
    if (base::ReadFileToString(gateway, &json)) {
      if (auto parsed = base::JSONReader::ReadDict(json, base::JSON_PARSE_RFC)) {
        if (std::optional<int> port = parsed->FindInt("port");
            port && *port > 0) {
          return *port;
        }
      }
    }
  }
  return kCompanionPort;
}

GURL MakeURL(const char* path) {
  return GURL(std::string("http://") + kCompanionHost + ":" +
              base::NumberToString(GatewayPort()) + path);
}

base::FilePath GrokSettingsFile() {
  return xplorer_paths::Resolve(kGrokSettingsFile);
}

base::DictValue LoadGrokSettings() {
  base::FilePath path = GrokSettingsFile();
  if (path.empty())
    return base::DictValue();
  std::string json;
  if (!base::ReadFileToString(path, &json))
    return base::DictValue();
  auto parsed = base::JSONReader::ReadDict(json, base::JSON_PARSE_RFC);
  return parsed ? std::move(*parsed) : base::DictValue();
}

void SaveGrokSettings(const base::DictValue& settings) {
  base::FilePath path = GrokSettingsFile();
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

// The side-panel companion hosts an http page in a raw views::WebView.
//
// macOS clipboard root cause: Cut/Copy/Paste/Select-All (⌘C/⌘V/⌘X/⌘A and the
// Edit menu) are Cocoa selectors dispatched to the NSWindow *first responder*
// (`[NSApp sendAction:@selector(paste:) to:nil]` from BrowserView::CutCopyPaste,
// and RenderWidgetHostViewCocoa -performKeyEquivalent: which requires
// `[[self window] firstResponder] == self`). They are NOT routed by the tab
// strip, the Browser, or the WebContentsDelegate — so the side panel's RWHV
// NSView must literally BE the window first responder.
//
// Two pieces were missing:
//  (a) WasShown() un-hides the RWHV NSView (cocoa_view_.hidden = NO) — necessary
//      (AppKit won't make a hidden view first responder) but NOT sufficient: it
//      never calls makeFirstResponder. Plain typing worked anyway via the
//      renderer page-focus path (no first-responder guard) — hence the symptom.
//  (b) The actual focus: web_contents()->Focus() -> RWHVMac::Focus() ->
//      MakeFirstResponder(). For a views::WebView the only entry is OnFocus(),
//      which fires on RequestFocus(). We drive it after the view is shown+drawn
//      (deferred + retried, since the side panel opens animated), and again on
//      OnFocus / OnWebContentsFocused so clicking back in re-acquires it.
// Also: SetDelegate() MUST run after SetOwnedWebContents() (which itself calls
// SetDelegate(this)), or the key-forwarding delegate is silently clobbered.
// Cross-platform safe — WasShown()/Focus() are correct no-ops on Win/Linux,
// where clipboard isn't first-responder-gated.
class CompanionWebView : public views::WebView {
 public:
  explicit CompanionWebView(Profile* profile)
      : views::WebView(profile), delegate_(this) {}
  CompanionWebView(const CompanionWebView&) = delete;
  CompanionWebView& operator=(const CompanionWebView&) = delete;
  ~CompanionWebView() override {
    if (web_contents())
      web_contents()->SetDelegate(nullptr);
  }

  void AttachContents(std::unique_ptr<content::WebContents> contents) {
    // Delegate AFTER SetOwnedWebContents(): the latter calls
    // wc_owner_->SetDelegate(this), which would clobber a delegate set first.
    SetOwnedWebContents(std::move(contents));
    web_contents()->SetDelegate(&delegate_);
  }

  // views::WebView:
  void ViewHierarchyChanged(
      const views::ViewHierarchyChangedDetails& details) override {
    views::WebView::ViewHierarchyChanged(details);
    if (details.is_add && details.child == this && web_contents()) {
      web_contents()->WasShown();  // un-hide the RWHV NSView (precondition)
      FocusContentsSoon(8);        // then make it the window first responder
    }
  }

  void OnFocus() override {
    // Whenever this view is focused by any path, ensure the contents is shown
    // before it is focused (never ask a hidden NSView to be first responder).
    if (web_contents())
      web_contents()->WasShown();
    views::WebView::OnFocus();
  }

  void OnWebContentsFocused(
      content::RenderWidgetHost* render_widget_host) override {
    views::WebView::OnWebContentsFocused(render_widget_host);
    // Clicking back into the panel keeps this WebView views-focused so the RWHV
    // stays the window first responder and clipboard keeps working.
    RequestFocus();
  }

 private:
  void FocusContentsSoon(int tries) {
    base::SequencedTaskRunner::GetCurrentDefault()->PostTask(
        FROM_HERE, base::BindOnce(&CompanionWebView::FocusContentsNow,
                                  weak_factory_.GetWeakPtr(), tries));
  }

  void FocusContentsNow(int tries) {
    if (!web_contents())
      return;
    // RequestFocus() only takes once the view is drawn (visible in the tree).
    // The side panel opens animated, so retry a few turns if not ready yet.
    if (!GetWidget() || !IsDrawn()) {
      if (tries > 0)
        FocusContentsSoon(tries - 1);
      return;
    }
    // Routes WebView::OnFocus() -> web_contents()->Focus() -> RWHVMac::Focus()
    // -> [window makeFirstResponder:cocoa_view_].
    RequestFocus();
  }

  class Delegate : public content::WebContentsDelegate {
   public:
    explicit Delegate(CompanionWebView* owner) : owner_(owner) {}
    bool HandleKeyboardEvent(
        content::WebContents* source,
        const input::NativeWebKeyboardEvent& event) override {
      return handler_.HandleKeyboardEvent(event, owner_->GetFocusManager());
    }

   private:
    const raw_ptr<CompanionWebView> owner_;
    views::UnhandledKeyboardEventHandler handler_;
  };

  Delegate delegate_;
  base::WeakPtrFactory<CompanionWebView> weak_factory_{this};
};

// Weak handle to the most-recently-created side-panel companion WebContents, so
// OpenGrokSidePanelAt() can navigate the live panel to a specific path after
// showing it (the SidePanelEntry is registered once with a fixed "/" URL and
// reuses its view, so re-Show() does not re-navigate on its own). Cleared
// automatically when the contents is destroyed (raw WeakPtr). UI thread only.
base::WeakPtr<content::WebContents>& LiveCompanionContents() {
  static base::NoDestructor<base::WeakPtr<content::WebContents>> contents;
  return *contents;
}

std::unique_ptr<views::View> CreateGrokCompanionView(
    BrowserWindowInterface* browser,
    Profile* profile,
    SidePanelEntryScope& scope,
    const GURL& url) {
  auto web_view = std::make_unique<CompanionWebView>(profile);
  web_view->SetID(SidePanelWebUIView::kSidePanelWebViewId);
  content::WebContents::CreateParams params(profile);
  auto contents = content::WebContents::Create(params);
  content::NavigationController::LoadURLParams load(url);
  load.transition_type = ui::PAGE_TRANSITION_AUTO_TOPLEVEL;
  contents->GetController().LoadURLWithParams(load);
  // Track this contents so a subsequent OpenGrokSidePanelAt() can navigate it.
  LiveCompanionContents() = contents->GetWeakPtr();
  web_view->AttachContents(std::move(contents));
  web_view->SetPreferredSize(gfx::Size(kGrokSidePanelWidth, 0));
  return web_view;
}

// Subscribers (live AgentTabGroupers) notified when the user-editable bookmark
// list changes, so open "Bookmarks" group tabs can be reconciled in place.
base::RepeatingClosureList& BookmarkConfigChangedCallbacks() {
  static base::NoDestructor<base::RepeatingClosureList> list;
  return *list;
}

base::RepeatingClosureList& OnboardingChangedCallbacks() {
  static base::NoDestructor<base::RepeatingClosureList> list;
  return *list;
}

}  // namespace

base::FilePath ResolveDataFile(const char* filename) {
  return xplorer_paths::Resolve(filename);
}

GURL GetCompanionURL() {
  return MakeURL(kCompanionPath);
}

GURL GetSearchURL() {
  return MakeURL(kSearchPath);
}

GURL GetWelcomeURL() {
  return MakeURL(kWelcomePath);
}

bool HasCompletedWelcome() {
  base::DictValue settings = LoadGrokSettings();
  // v2 is the Arc-style wizard (sign-in, import, pins, theme, default).
  // Older installs that only set welcome_completed still need to see it.
  if (settings.FindInt("onboarding_version").value_or(0) < 2)
    return false;
  return settings.FindBool("welcome_completed").value_or(false);
}

void MarkWelcomeCompleted() {
  base::DictValue settings = LoadGrokSettings();
  settings.Set("welcome_completed", true);
  settings.Set("onboarding_version", 2);
  SaveGrokSettings(settings);
}

GURL GetStartupHomeURL() {
  if (!HasCompletedWelcome())
    return GetWelcomeURL();
  const std::string mode = GetSearchHomeMode();
  if (mode == kSearchHomeBuild)
    return GetCompanionURL();
  if (mode == kSearchHomeWiki)
    return GURL(kGrokWikiHomeURL);
  return GetSearchURL();
}

bool IsGrokHomeURL(const GURL& url) {
  if (!url.is_valid())
    return false;
  // Match origin + path against the gateway home pages, ignoring query/ref so
  // e.g. /search?q=... still counts as the home.
  GURL::Replacements clear;
  clear.ClearQuery();
  clear.ClearRef();
  const GURL bare = url.ReplaceComponents(clear);
  return bare == GetSearchURL() || bare == GetCompanionURL() ||
         bare == GetWelcomeURL();
}

std::string GetSearchHomeMode() {
  base::DictValue settings = LoadGrokSettings();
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
  base::DictValue settings = LoadGrokSettings();
  std::string saved = kSearchHomeBuild;
  if (mode == kSearchHomeWeb)
    saved = kSearchHomeWeb;
  else if (mode == kSearchHomeWiki)
    saved = kSearchHomeWiki;
  settings.Set("search_home", saved);
  SaveGrokSettings(settings);
}

bool HasBookmarksSeeded() {
  base::DictValue settings = LoadGrokSettings();
  if (settings.FindBool("bookmarks_seeded").value_or(false))
    return true;
  return settings.FindList("bookmarks") != nullptr;
}

std::vector<base::DictValue> GetBookmarkConfigs() {
  std::vector<base::DictValue> bookmarks;
  base::DictValue settings = LoadGrokSettings();
  const base::ListValue* list = settings.FindList("bookmarks");
  if (!list)
    return bookmarks;
  for (const base::Value& entry : *list) {
    if (!entry.is_dict())
      continue;
    bookmarks.push_back(entry.GetDict().Clone());
  }
  return bookmarks;
}

void SetBookmarkConfigs(const std::vector<base::DictValue>& bookmarks) {
  base::DictValue settings = LoadGrokSettings();
  base::ListValue list;
  for (const base::DictValue& bookmark : bookmarks)
    list.Append(bookmark.Clone());
  settings.Set("bookmarks", std::move(list));
  SaveGrokSettings(settings);
  NotifyBookmarkConfigChanged();
}

void RemoveBookmarkConfig(int64_t node_id) {
  std::vector<base::DictValue> bookmarks = GetBookmarkConfigs();
  bool removed = false;
  for (auto it = bookmarks.begin(); it != bookmarks.end();) {
    int64_t id = 0;
    const std::string* id_str = it->FindString("id");
    if (id_str && base::StringToInt64(*id_str, &id) && id == node_id) {
      it = bookmarks.erase(it);
      removed = true;
    } else {
      ++it;
    }
  }
  if (!removed)
    return;
  SetBookmarkConfigs(bookmarks);
}

base::CallbackListSubscription AddBookmarkConfigChangedCallback(
    base::RepeatingClosure callback) {
  return BookmarkConfigChangedCallbacks().Add(std::move(callback));
}

void NotifyBookmarkConfigChanged() {
  BookmarkConfigChangedCallbacks().Notify();
}

std::vector<base::DictValue> GetPinnedAppConfigs() {
  std::vector<base::DictValue> apps;
  base::DictValue settings = LoadGrokSettings();
  const base::ListValue* list = settings.FindList("pinned_apps");
  if (!list)
    return apps;
  for (const base::Value& entry : *list) {
    if (!entry.is_dict())
      continue;
    apps.push_back(entry.GetDict().Clone());
  }
  return apps;
}

void SetPinnedAppConfigs(const std::vector<base::DictValue>& apps) {
  base::DictValue settings = LoadGrokSettings();
  base::ListValue list;
  int n = 0;
  for (const base::DictValue& app : apps) {
    if (n >= 12) {
      break;
    }
    const std::string* url_text = app.FindString("url");
    if (!url_text) {
      continue;
    }
    const GURL url(*url_text);
    if (!url.is_valid() || !url.SchemeIsHTTPOrHTTPS()) {
      continue;
    }
    const std::string* id = app.FindString("id");
    const std::string* label = app.FindString("label");
    base::DictValue out;
    out.Set("id", (id && !id->empty()) ? *id : base::NumberToString(n + 1));
    out.Set("label", label ? *label : std::string());
    out.Set("url", url.spec());
    list.Append(std::move(out));
    ++n;
  }
  settings.Set("pinned_apps", std::move(list));
  SaveGrokSettings(settings);
  NotifyOnboardingChanged();
}

namespace {
bool SameFavoriteUrl(const GURL& a, const GURL& b) {
  if (!a.is_valid() || !b.is_valid())
    return false;
  if (a.host() != b.host())
    return false;
  if (a.host() == "127.0.0.1" || a.host() == "localhost" || a.host() == "[::1]")
    return a.port() == b.port() && a.path() == b.path();
  return true;
}
}  // namespace

bool IsFavoriteUrl(const GURL& url) {
  if (!url.is_valid() || !url.SchemeIsHTTPOrHTTPS())
    return false;
  for (const base::DictValue& app : GetPinnedAppConfigs()) {
    const std::string* existing = app.FindString("url");
    if (existing && SameFavoriteUrl(GURL(*existing), url))
      return true;
  }
  return false;
}

void ToggleFavorite(const GURL& url, const std::u16string& title) {
  if (!url.is_valid() || !url.SchemeIsHTTPOrHTTPS())
    return;
  std::vector<base::DictValue> apps = GetPinnedAppConfigs();
  std::vector<base::DictValue> kept;
  bool removed = false;
  for (base::DictValue& app : apps) {
    const std::string* existing = app.FindString("url");
    if (existing && SameFavoriteUrl(GURL(*existing), url)) {
      removed = true;
      continue;
    }
    kept.push_back(std::move(app));
  }
  if (!removed) {
    base::DictValue added;
    added.Set("id", base::NumberToString(static_cast<int>(kept.size()) + 1));
    added.Set("label", title.empty() ? url.host()
                                     : base::UTF16ToUTF8(title));
    added.Set("url", url.spec());
    kept.push_back(std::move(added));
  }
  SetPinnedAppConfigs(kept);
}

std::string GetThemeColor() {
  base::DictValue settings = LoadGrokSettings();
  const std::string* color = settings.FindString("theme_color");
  return color ? *color : std::string();
}

std::string GetSpaceName() {
  base::DictValue settings = LoadGrokSettings();
  const std::string* name = settings.FindString("space_name");
  return name && !name->empty() ? *name : std::string("Xplor");
}

void SetThemeColor(const std::string& hex) {
  base::DictValue settings = LoadGrokSettings();
  settings.Set("theme_color", hex);
  if (base::ListValue* list = settings.FindList("spaces")) {
    const std::string* active_id = settings.FindString("active_space_id");
    for (base::Value& item : *list) {
      if (auto* d = item.GetIfDict()) {
        const std::string* sid = d->FindString("id");
        if (sid && active_id && *sid == *active_id) {
          d->Set("color", hex);
          break;
        }
      }
    }
  }
  SaveGrokSettings(settings);
  NotifyOnboardingChanged();
}

void SetSpaceName(const std::string& name) {
  base::DictValue settings = LoadGrokSettings();
  settings.Set("space_name", name);
  if (base::ListValue* list = settings.FindList("spaces")) {
    const std::string* active_id = settings.FindString("active_space_id");
    for (base::Value& item : *list) {
      if (auto* d = item.GetIfDict()) {
        const std::string* sid = d->FindString("id");
        if (sid && active_id && *sid == *active_id) {
          d->Set("name", name);
          break;
        }
      }
    }
  }
  SaveGrokSettings(settings);
  NotifyOnboardingChanged();
}

namespace {

bool IsValidHexColor(const std::string& hex) {
  if (hex.size() != 7 || hex[0] != '#')
    return false;
  for (size_t i = 1; i < 7; ++i) {
    if (!base::IsHexDigit(hex[i]))
      return false;
  }
  return true;
}

std::string SanitizeSpaceName(const std::string& raw) {
  std::string trimmed;
  base::TrimWhitespaceASCII(raw, base::TRIM_ALL, &trimmed);
  if (trimmed.empty())
    return "Space";
  if (trimmed.size() > 32)
    trimmed.resize(32);
  return trimmed;
}

std::vector<SpaceConfig> ReadSpacesFromDict(const base::DictValue& settings) {
  std::vector<SpaceConfig> out;
  if (const base::ListValue* list = settings.FindList("spaces")) {
    for (const base::Value& v : *list) {
      const base::DictValue* d = v.GetIfDict();
      if (!d)
        continue;
      const std::string* id = d->FindString("id");
      const std::string* name = d->FindString("name");
      const std::string* color = d->FindString("color");
      if (!id || id->empty())
        continue;
      SpaceConfig sc;
      sc.id = *id;
      sc.name = name && !name->empty() ? *name : "Space";
      sc.color = (color && IsValidHexColor(*color)) ? *color : std::string();
      out.push_back(std::move(sc));
      if (out.size() >= 12)
        break;
    }
  }
  if (out.empty()) {
    SpaceConfig def;
    def.id = "default";
    const std::string* sname = settings.FindString("space_name");
    def.name = sname && !sname->empty() ? *sname : "Xplor";
    const std::string* scolor = settings.FindString("theme_color");
    def.color = (scolor && IsValidHexColor(*scolor)) ? *scolor : std::string();
    out.push_back(std::move(def));
  }
  return out;
}

void WriteSpacesToDict(base::DictValue& settings,
                       const std::vector<SpaceConfig>& spaces) {
  base::ListValue list;
  for (const SpaceConfig& s : spaces) {
    base::DictValue d;
    d.Set("id", s.id);
    d.Set("name", s.name);
    d.Set("color", s.color);
    list.Append(std::move(d));
  }
  settings.Set("spaces", std::move(list));
}

base::Lock& ArchiveLock() {
  static base::NoDestructor<base::Lock> lock;
  return *lock;
}

base::FilePath ArchiveFilePath() {
  return xplorer_paths::Resolve("archived_tabs.json");
}

base::ListValue LoadArchivedTabsLocked() {
  base::FilePath path = ArchiveFilePath();
  if (path.empty())
    return base::ListValue();
  std::string json;
  if (!base::ReadFileToString(path, &json))
    return base::ListValue();
  auto parsed = base::JSONReader::ReadList(json, base::JSON_PARSE_RFC);
  return parsed ? std::move(*parsed) : base::ListValue();
}

void SaveArchivedTabsLocked(const base::ListValue& list) {
  base::FilePath path = ArchiveFilePath();
  if (path.empty())
    return;
  base::CreateDirectory(path.DirName());
  std::string json;
  if (base::JSONWriter::Write(list, &json)) {
    base::FilePath tmp = path.AddExtensionASCII("tmp");
    if (base::WriteFile(tmp, json))
      base::ReplaceFile(tmp, path, nullptr);
    else
      base::WriteFile(path, json);
  }
}

void NotifyOnboardingOnUI() {
  if (content::BrowserThread::CurrentlyOn(content::BrowserThread::UI)) {
    NotifyOnboardingChanged();
  } else {
    content::GetUIThreadTaskRunner({})->PostTask(
        FROM_HERE, base::BindOnce(&NotifyOnboardingChanged));
  }
}

}  // namespace

std::vector<SpaceConfig> GetSpaces() {
  return ReadSpacesFromDict(LoadGrokSettings());
}

std::string GetActiveSpaceId() {
  base::DictValue settings = LoadGrokSettings();
  auto spaces = ReadSpacesFromDict(settings);
  if (const std::string* active = settings.FindString("active_space_id")) {
    for (const auto& s : spaces) {
      if (s.id == *active)
        return s.id;
    }
  }
  return spaces.front().id;
}

SpaceConfig GetActiveSpace() {
  base::DictValue settings = LoadGrokSettings();
  auto spaces = ReadSpacesFromDict(settings);
  const std::string* active = settings.FindString("active_space_id");
  if (active) {
    for (const auto& s : spaces) {
      if (s.id == *active)
        return s;
    }
  }
  return spaces.front();
}

bool SetActiveSpace(const std::string& space_id) {
  base::DictValue settings = LoadGrokSettings();
  auto spaces = ReadSpacesFromDict(settings);
  const SpaceConfig* found = nullptr;
  for (const auto& s : spaces) {
    if (s.id == space_id) {
      found = &s;
      break;
    }
  }
  if (!found)
    return false;
  WriteSpacesToDict(settings, spaces);
  settings.Set("active_space_id", found->id);
  settings.Set("space_name", found->name);
  settings.Set("theme_color", found->color);
  SaveGrokSettings(settings);
  NotifyOnboardingOnUI();
  return true;
}

std::string UpsertSpace(const std::string& id,
                        const std::string& name,
                        const std::string& color) {
  base::DictValue settings = LoadGrokSettings();
  auto spaces = ReadSpacesFromDict(settings);
  const std::string clean_name = SanitizeSpaceName(name);
  const std::string clean_color =
      IsValidHexColor(color) ? color : std::string();
  std::string target_id = id;
  bool updated = false;
  if (!target_id.empty()) {
    for (auto& s : spaces) {
      if (s.id == target_id) {
        s.name = clean_name;
        s.color = clean_color;
        updated = true;
        break;
      }
    }
  }
  if (!updated) {
    if (spaces.size() >= 12)
      return std::string();
    if (target_id.empty()) {
      target_id = "space_" +
                  base::NumberToString(
                      base::Time::Now().InMillisecondsSinceUnixEpoch());
    }
    spaces.push_back(SpaceConfig{target_id, clean_name, clean_color});
  }
  const std::string* active = settings.FindString("active_space_id");
  if (!active || active->empty())
    settings.Set("active_space_id", spaces.front().id);
  if (active && *active == target_id) {
    settings.Set("space_name", clean_name);
    settings.Set("theme_color", clean_color);
  }
  WriteSpacesToDict(settings, spaces);
  SaveGrokSettings(settings);
  NotifyOnboardingOnUI();
  return target_id;
}

bool DeleteSpace(const std::string& space_id) {
  base::DictValue settings = LoadGrokSettings();
  auto spaces = ReadSpacesFromDict(settings);
  if (spaces.size() <= 1)
    return false;
  std::vector<SpaceConfig> kept;
  bool removed = false;
  for (auto& s : spaces) {
    if (s.id == space_id) {
      removed = true;
      continue;
    }
    kept.push_back(std::move(s));
  }
  if (!removed || kept.empty())
    return false;
  WriteSpacesToDict(settings, kept);
  const std::string* active = settings.FindString("active_space_id");
  if (!active || *active == space_id) {
    settings.Set("active_space_id", kept.front().id);
    settings.Set("space_name", kept.front().name);
    settings.Set("theme_color", kept.front().color);
  }
  SaveGrokSettings(settings);
  NotifyOnboardingOnUI();
  return true;
}

int GetAutoArchiveHours() {
  base::DictValue settings = LoadGrokSettings();
  int hours = settings.FindInt("auto_archive_hours").value_or(0);
  if (hours == 0 || hours == 12 || hours == 24 || hours == 168 || hours == 720)
    return hours;
  return 0;
}

void SetAutoArchiveHours(int hours) {
  int valid = 0;
  if (hours == 12 || hours == 24 || hours == 168 || hours == 720)
    valid = hours;
  base::DictValue settings = LoadGrokSettings();
  settings.Set("auto_archive_hours", valid);
  SaveGrokSettings(settings);
}

base::ListValue GetArchivedTabs() {
  base::AutoLock lock(ArchiveLock());
  return LoadArchivedTabsLocked();
}

void RecordArchivedTab(const std::string& title, const std::string& url) {
  GURL gurl(url);
  if (!gurl.is_valid() || !gurl.SchemeIsHTTPOrHTTPS())
    return;
  base::AutoLock lock(ArchiveLock());
  base::ListValue existing = LoadArchivedTabsLocked();
  base::ListValue updated;
  base::DictValue entry;
  const int64_t now_ms = base::Time::Now().InMillisecondsSinceUnixEpoch();
  entry.Set("id", "arc_" + base::NumberToString(now_ms) + "_" +
                      base::NumberToString(existing.size()));
  entry.Set("title", title.empty() ? std::string(gurl.host()) : title);
  entry.Set("url", gurl.spec());
  entry.Set("archived_at", static_cast<double>(now_ms));
  updated.Append(std::move(entry));
  for (base::Value& item : existing) {
    if (updated.size() >= 200)
      break;
    const base::DictValue* d = item.GetIfDict();
    if (!d)
      continue;
    const std::string* prev_url = d->FindString("url");
    if (prev_url && *prev_url == gurl.spec())
      continue;
    updated.Append(std::move(item));
  }
  SaveArchivedTabsLocked(updated);
}

bool RemoveArchivedTab(const std::string& id,
                       std::string* out_url,
                       std::string* out_title) {
  base::AutoLock lock(ArchiveLock());
  base::ListValue existing = LoadArchivedTabsLocked();
  base::ListValue kept;
  bool found = false;
  for (base::Value& item : existing) {
    const base::DictValue* d = item.GetIfDict();
    if (d) {
      const std::string* eid = d->FindString("id");
      if (eid && *eid == id) {
        found = true;
        if (out_url) {
          const std::string* u = d->FindString("url");
          *out_url = u ? *u : std::string();
        }
        if (out_title) {
          const std::string* t = d->FindString("title");
          *out_title = t ? *t : std::string();
        }
        continue;
      }
    }
    kept.Append(std::move(item));
  }
  if (!found)
    return false;
  SaveArchivedTabsLocked(kept);
  return true;
}

void ClearArchivedTabs() {
  base::AutoLock lock(ArchiveLock());
  SaveArchivedTabsLocked(base::ListValue());
}

base::CallbackListSubscription AddOnboardingChangedCallback(
    base::RepeatingClosure callback) {
  return OnboardingChangedCallbacks().Add(std::move(callback));
}

void NotifyOnboardingChanged() {
  OnboardingChangedCallbacks().Notify();
}

GURL GetDefaultSearchHomeURL() {
  const std::string home = GetSearchHomeMode();
  if (home == kSearchHomeWeb)
    return GetSearchURL();
  if (home == kSearchHomeWiki)
    return GURL(kGrokWikiHomeURL);
  return GetCompanionURL();
}

bool IsLegacyChromeNewTab(const GURL& url) {
  if (!url.is_valid() || !url.SchemeIs("chrome"))
    return false;
  const std::string_view host = url.host();
  return host == chrome::kChromeUINewTabHost ||
         host == chrome::kChromeUINewTabPageHost ||
         host == chrome::kChromeUINewTabPageThirdPartyHost;
}

void RedirectLegacyNewTabIfNeeded(content::WebContents* contents) {
  if (!contents)
    return;
  GURL url = contents->GetLastCommittedURL();
  if (url.is_empty() || url.IsAboutBlank())
    url = contents->GetVisibleURL();
  if (!IsLegacyChromeNewTab(url))
    return;
  content::NavigationController::LoadURLParams params(GetStartupHomeURL());
  params.transition_type = ui::PAGE_TRANSITION_AUTO_BOOKMARK;
  contents->GetController().LoadURLWithParams(params);
}

void MaybeShowOnboarding(BrowserWindowInterface* browser) {
  if (!browser || HasCompletedWelcome())
    return;
  if (browser->GetType() != BrowserWindowInterface::TYPE_NORMAL)
    return;
  TabStripModel* model = browser->GetTabStripModel();
  if (!model)
    return;
  const GURL welcome = GetWelcomeURL();
  auto is_welcome_url = [&welcome](const GURL& u) {
    return u.is_valid() && u.host() == welcome.host() &&
           u.path() == welcome.path() &&
           u.EffectiveIntPort() == welcome.EffectiveIntPort();
  };
  int reusable_blank_idx = -1;
  for (int i = 0; i < model->count(); ++i) {
    content::WebContents* contents = model->GetWebContentsAt(i);
    if (!contents)
      continue;
    const GURL visible = contents->GetVisibleURL();
    const GURL committed = contents->GetLastCommittedURL();
    content::NavigationEntry* pending =
        contents->GetController().GetPendingEntry();
    const GURL pending_url = pending ? pending->GetURL() : GURL();
    if (is_welcome_url(visible) || is_welcome_url(committed) ||
        is_welcome_url(pending_url)) {
      model->ActivateTabAt(i);
      return;
    }
    if (reusable_blank_idx < 0) {
      const GURL& probe = !pending_url.is_empty()
                              ? pending_url
                              : (!visible.is_empty() ? visible : committed);
      if (probe.is_empty() || probe.IsAboutBlank() ||
          IsLegacyChromeNewTab(probe)) {
        reusable_blank_idx = i;
      }
    }
  }
  if (reusable_blank_idx >= 0) {
    content::WebContents* contents =
        model->GetWebContentsAt(reusable_blank_idx);
    if (contents) {
      content::NavigationController::LoadURLParams load_params(welcome);
      load_params.transition_type = ui::PAGE_TRANSITION_AUTO_TOPLEVEL;
      contents->GetController().LoadURLWithParams(load_params);
      model->ActivateTabAt(reusable_blank_idx);
      return;
    }
  }
  NavigateParams params(browser, welcome, ui::PAGE_TRANSITION_AUTO_TOPLEVEL);
  params.disposition = WindowOpenDisposition::NEW_FOREGROUND_TAB;
  Navigate(&params);
}

void RegisterGrokSidePanel(BrowserWindowInterface* browser) {
  if (!browser)
    return;
  content::GetUIThreadTaskRunner({})->PostTask(
      FROM_HERE,
      base::BindOnce(
          [](base::WeakPtr<BrowserWindowInterface> browser) {
            if (browser)
              MaybeShowOnboarding(browser.get());
          },
          browser->GetWeakPtr()));
  RegisterGrokWebBar(browser);
  RegisterGrokFab(browser);
  SidePanelRegistry* registry = SidePanelRegistry::From(browser);
  if (!registry)
    return;
  if (registry->GetEntryForKey(
          SidePanelEntry::Key(SidePanelEntry::Id::kSearchCompanion))) {
    return;
  }

  Profile* profile = browser->GetProfile();
  if (!profile || !profile->IsRegularProfile())
    return;

  // Resolve GetCompanionURL() lazily when the side panel is actually opened,
  // not once at startup: AgentGateway binds asynchronously on its IO thread
  // (and may fall back to an ephemeral port or rebind after sleep/wake), so
  // freezing the URL at registration time produced http://127.0.0.1:0/ or a
  // stale port (ERR_CONNECTION_REFUSED).
  auto entry = std::make_unique<SidePanelEntry>(
      SidePanelEntry::Key(SidePanelEntry::Id::kSearchCompanion),
      base::BindRepeating(
          [](BrowserWindowInterface* bwi, Profile* prof,
             SidePanelEntryScope& scope) {
            return CreateGrokCompanionView(bwi, prof, scope, GetCompanionURL());
          },
          browser, profile),
      base::BindRepeating([]() { return kGrokSidePanelWidth; }));
  // The Chrome "AI Mode" header is a second colored bar above the chat.
  entry->set_should_show_header(false);
  registry->Register(std::move(entry));
}

void OpenGrokSearchPage(BrowserWindowInterface* browser) {
  if (!browser)
    return;
  RegisterGrokWebBar(browser);
  RegisterGrokFab(browser);
  tabs::TabInterface* tab = browser->GetActiveTabInterface();
  if (!tab)
    return;
  content::WebContents* contents = tab->GetContents();
  if (!contents)
    return;
  content::NavigationController::LoadURLParams params(GetDefaultSearchHomeURL());
  params.transition_type = ui::PAGE_TRANSITION_TYPED;
  contents->GetController().LoadURLWithParams(params);
}

void AskGrokAboutPage(content::WebContents* web_contents) {
  if (!web_contents)
    return;
  // Build a page-context prompt and hand it to the gateway /omnibox endpoint,
  // which stores it as a pending grok-web prompt and 302s to grok.com where the
  // injector auto-submits it. (Replaces Chrome's "Ask Google about this page".)
  std::string prompt = "Tell me about this page";
  std::u16string title = web_contents->GetTitle();
  if (!title.empty())
    prompt += ": " + base::UTF16ToUTF8(title);
  GURL page = web_contents->GetLastCommittedURL();
  if (page.is_valid() && page.SchemeIsHTTPOrHTTPS())
    prompt += " " + page.spec();
  GURL dest(std::string("http://") + kCompanionHost + ":" +
            base::NumberToString(GatewayPort()) + "/omnibox?q=" +
            base::EscapeQueryParamValue(prompt, /*use_plus=*/true));
  content::NavigationController::LoadURLParams params(dest);
  params.transition_type = ui::PAGE_TRANSITION_TYPED;
  web_contents->GetController().LoadURLWithParams(params);
}

void EnsureLiveCompanionOnCurrentPort() {
  content::WebContents* contents = LiveCompanionContents().get();
  if (!contents)
    return;
  const GURL target = GetCompanionURL();
  const GURL current = contents->GetLastCommittedURL();
  const auto* entry = contents->GetController().GetLastCommittedEntry();
  const bool is_error =
      entry && entry->GetPageType() == content::PAGE_TYPE_ERROR;
  const bool wrong_port =
      current.is_valid() && current.EffectiveIntPort() != target.EffectiveIntPort();
  if (is_error || wrong_port || !current.is_valid()) {
    content::NavigationController::LoadURLParams params(target);
    params.transition_type = ui::PAGE_TRANSITION_AUTO_TOPLEVEL;
    contents->GetController().LoadURLWithParams(params);
  }
}

void ToggleGrokSidePanel(BrowserWindowInterface* browser) {
  if (!browser)
    return;
  RegisterGrokSidePanel(browser);
  SidePanelUI* ui = browser->GetFeatures().side_panel_ui();
  if (!ui)
    return;
  ui->Toggle(SidePanelEntry::Key(SidePanelEntry::Id::kSearchCompanion),
             SidePanelOpenTrigger::kToolbarButton);
  EnsureLiveCompanionOnCurrentPort();
}

void OpenGrokSidePanel(BrowserWindowInterface* browser) {
  if (!browser)
    return;
  RegisterGrokSidePanel(browser);
  SidePanelUI* ui = browser->GetFeatures().side_panel_ui();
  if (!ui)
    return;
  // Show() is idempotent-open: opens if closed, re-shows if already active —
  // unlike Toggle() it never closes the panel.
  ui->Show(SidePanelEntry::Key(SidePanelEntry::Id::kSearchCompanion),
           SidePanelOpenTrigger::kToolbarButton);
  EnsureLiveCompanionOnCurrentPort();
}

void OpenGrokSidePanelAt(BrowserWindowInterface* browser,
                         const std::string& path) {
  if (!browser)
    return;
  // Open (or re-show) the panel first; on a first open this synchronously
  // creates the CompanionWebView and records its contents in
  // LiveCompanionContents(). Then navigate that live contents to companion +
  // |path| — the same LoadURLWithParams pattern OpenGrokSearchPage /
  // AskGrokAboutPage use — so an already-open panel jumps to the new path too.
  OpenGrokSidePanel(browser);
  content::WebContents* contents = LiveCompanionContents().get();
  if (!contents)
    return;
  const GURL dest = GetCompanionURL().Resolve(path);
  if (!dest.is_valid())
    return;
  content::NavigationController::LoadURLParams params(dest);
  params.transition_type = ui::PAGE_TRANSITION_AUTO_TOPLEVEL;
  contents->GetController().LoadURLWithParams(params);
}

namespace {
// Owns a ScreenshotFlow for one region drag-select, then self-deletes. On a
// successful selection it writes the region PNG (base64) to a one-shot pending
// file the sidebar reads via GET /api/pending-image, and opens the Grok side
// panel to run the vision search. On cancel/navigate it just cleans up.
class GrokRegionCapture : public content::WebContentsObserver {
 public:
  static bool active_;

  GrokRegionCapture(BrowserWindowInterface* browser,
                    content::WebContents* web_contents)
      : content::WebContentsObserver(web_contents),
        browser_session_id_(browser ? browser->GetSessionID().id() : -1),
        flow_(std::make_unique<image_editor::ScreenshotFlow>(web_contents)) {
    active_ = true;
    flow_->Start(base::BindOnce(&GrokRegionCapture::OnCaptured,
                                base::Unretained(this)));
  }
  GrokRegionCapture(const GrokRegionCapture&) = delete;
  GrokRegionCapture& operator=(const GrokRegionCapture&) = delete;

  void WebContentsDestroyed() override {
    active_ = false;
    flow_.reset();
    delete this;
  }

 private:
  void OnCaptured(const image_editor::ScreenshotCaptureResult& result) {
    active_ = false;
    if (result.result_code ==
            image_editor::ScreenshotCaptureResultCode::SUCCESS &&
        !result.image.IsEmpty()) {
      scoped_refptr<base::RefCountedMemory> png = result.image.As1xPNGBytes();
      if (png && png->size()) {
        base::FilePath f =
            xplorer_paths::DataDir().AppendASCII("pending_image.b64");
        base::CreateDirectory(f.DirName());
        base::WriteFile(f, base::Base64Encode(*png));
      }
      BrowserWindowInterface* live_browser = nullptr;
      for (BrowserWindowInterface* b : GetAllBrowserWindowInterfaces()) {
        if (b && b->GetSessionID().id() == browser_session_id_) {
          live_browser = b;
          break;
        }
      }
      if (live_browser)
        OpenGrokSidePanel(live_browser);
      content::WebContents* live = LiveCompanionContents().get();
      if (live && live->GetLastCommittedURL().path() != "/") {
        content::NavigationController::LoadURLParams params(GetCompanionURL());
        params.transition_type = ui::PAGE_TRANSITION_AUTO_TOPLEVEL;
        live->GetController().LoadURLWithParams(params);
      }
    }
    delete this;
  }
  int browser_session_id_ = -1;
  std::unique_ptr<image_editor::ScreenshotFlow> flow_;
};

// static
bool GrokRegionCapture::active_ = false;
}  // namespace

void GrokImageSearchForTab(BrowserWindowInterface* browser) {
  // XPLORER: replaces Google Lens "Search this tab with Image Search" + the
  // right-click "Search image with Google Lens". Reuse Chromium's ScreenshotFlow
  // so the user drags a region on the live page; the selected region is sent to
  // Grok vision (grok-composer) in the side panel. If the tab can't be resolved,
  // fall back to a whole-tab capture in the sidebar.
  if (!browser)
    return;
  if (GrokRegionCapture::active_)
    return;  // a drag-select overlay is already up; ignore the double-trigger
  tabs::TabInterface* tab = browser->GetActiveTabInterface();
  content::WebContents* wc = tab ? tab->GetContents() : nullptr;
  if (!wc) {
    OpenGrokSidePanel(browser);  // nothing to capture; just show the panel
    return;
  }
  new GrokRegionCapture(browser, wc);  // self-owned; deletes itself when done
}

}  // namespace grok_companion