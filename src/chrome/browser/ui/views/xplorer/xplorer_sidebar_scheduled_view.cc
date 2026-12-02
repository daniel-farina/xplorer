// Copyright 2026 The Xplorer Authors.
// Use of this source code is governed by a BSD-style license.

#include "chrome/browser/ui/views/xplorer/xplorer_sidebar_scheduled_view.h"

#include <memory>
#include <string>
#include <utility>

#include "base/functional/bind.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/utf_string_conversions.h"
#include "chrome/browser/agent_gateway/scheduler.h"
#include "chrome/browser/grok_companion/grok_companion_util.h"
#include "chrome/browser/ui/browser_window/public/browser_window_interface.h"
#include "chrome/browser/ui/views/xplorer/xplorer_sidebar_row_button.h"
#include "chrome/browser/ui/views/xplorer/xplorer_sidebar_section_label.h"
#include "third_party/skia/include/core/SkBitmap.h"
#include "third_party/skia/include/core/SkCanvas.h"
#include "third_party/skia/include/core/SkPaint.h"
#include "ui/base/metadata/metadata_impl_macros.h"
#include "ui/base/models/image_model.h"
#include "ui/gfx/geometry/insets.h"
#include "ui/gfx/image/image_skia.h"
#include "ui/views/background.h"
#include "ui/views/border.h"
#include "ui/views/controls/button/label_button.h"
#include "ui/views/controls/highlight_path_generator.h"
#include "ui/views/layout/box_layout.h"
#include "ui/views/style/typography.h"
#include "ui/views/view_class_properties.h"

namespace xplorer {

namespace {

constexpr base::TimeDelta kRefreshIntervalIdle = base::Seconds(10);
constexpr base::TimeDelta kRefreshIntervalActive = base::Seconds(2);

gfx::Insets SidebarRowMargins() {
  return gfx::Insets::TLBR(1, 0, 1, 0);
}

// Paints a crisp 12x12 image containing an 8px anti-aliased status dot.
// If |hollow| is true (paused state), draws a quiet muted ring instead of a
// solid dot so paused tasks recede cleanly in the sidebar.
ui::ImageModel MakeStatusDot(SkColor color, bool hollow) {
  constexpr int kSize = 12;
  SkBitmap bmp;
  bmp.allocN32Pixels(kSize, kSize);
  bmp.eraseColor(SK_ColorTRANSPARENT);
  SkCanvas canvas(bmp);
  SkPaint paint;
  paint.setAntiAlias(true);
  paint.setColor(color);
  if (hollow) {
    paint.setStyle(SkPaint::kStroke_Style);
    paint.setStrokeWidth(1.5f);
    canvas.drawCircle(kSize / 2.f, kSize / 2.f, 3.2f, paint);
  } else {
    paint.setStyle(SkPaint::kFill_Style);
    canvas.drawCircle(kSize / 2.f, kSize / 2.f, 3.6f, paint);
  }
  return ui::ImageModel::FromImageSkia(gfx::ImageSkia::CreateFrom1xBitmap(bmp));
}

// Human-readable tooltip describing the task state.
std::u16string StatusTooltip(bool enabled, const std::string& last_status) {
  if (!enabled)
    return u"Paused — click to configure";
  if (last_status == "running")
    return u"Running now — click to watch live";
  if (last_status == "failed")
    return u"Last run failed — click to inspect";
  if (last_status == "cancelled")
    return u"Last run cancelled — click to inspect";
  if (last_status == "deferred")
    return u"Deferred — click to inspect";
  return u"Active schedule — click to configure";
}

}  // namespace

XplorerSidebarScheduledView::XplorerSidebarScheduledView(
    BrowserWindowInterface* browser)
    : browser_(browser) {
  auto* layout = SetLayoutManager(std::make_unique<views::BoxLayout>(
      views::BoxLayout::Orientation::kVertical));
  layout->set_cross_axis_alignment(
      views::BoxLayout::CrossAxisAlignment::kStretch);

  // Pull the initial snapshot; the section stays empty (collapsed) until it
  // arrives.
  Refresh();
}

XplorerSidebarScheduledView::~XplorerSidebarScheduledView() = default;

void XplorerSidebarScheduledView::VisibilityChanged(views::View* starting_from,
                                                    bool is_visible) {
  if (is_visible) {
    Refresh();
  }
}

void XplorerSidebarScheduledView::OnThemeChanged() {
  views::View::OnThemeChanged();
  if (!last_snapshot_.empty()) {
    RebuildFromCache();
  }
}

void XplorerSidebarScheduledView::ToggleExpanded() {
  expanded_ = !expanded_;
  user_toggled_ = true;
  RebuildFromCache();
}

void XplorerSidebarScheduledView::OpenAllSchedules() {
  if (browser_) {
    grok_companion::OpenGrokSidePanelAt(browser_, "/schedules");
  }
}

void XplorerSidebarScheduledView::Refresh() {
  agent_gateway::Scheduler::Get()->GetJobsAsync(
      base::BindOnce(&XplorerSidebarScheduledView::OnJobs,
                     weak_factory_.GetWeakPtr()));
}

void XplorerSidebarScheduledView::ScheduleNextRefresh(bool any_running) {
  refresh_timer_.Stop();
  refresh_timer_.Start(
      FROM_HERE,
      any_running ? kRefreshIntervalActive : kRefreshIntervalIdle,
      base::BindRepeating(&XplorerSidebarScheduledView::Refresh,
                          base::Unretained(this)));
}

void XplorerSidebarScheduledView::OnJobs(base::DictValue snapshot) {
  const base::ListValue* jobs = snapshot.FindList("jobs");
  bool any_running = false;
  bool any_enabled = false;
  std::string sig;
  if (jobs) {
    for (const base::Value& entry : *jobs) {
      if (!entry.is_dict())
        continue;
      const base::DictValue& job = entry.GetDict();
      const std::string* id = job.FindString("id");
      const std::string* label = job.FindString("label");
      const std::string* st = job.FindString("last_status");
      const bool enabled = job.FindBool("enabled").value_or(true);
      if (enabled)
        any_enabled = true;
      if (enabled && st && *st == "running")
        any_running = true;
      sig += (id ? *id : "") + "|" + (label ? *label : "") + "|" +
             (st ? *st : "") + "|" + (enabled ? "1" : "0") + ";";
    }
  }
  if (!user_toggled_) {
    // Arc/Dia cleanliness: collapse automatically when all tasks are paused so
    // paused schedules stay a single quiet row; auto-expand if any task is active.
    expanded_ = any_enabled || any_running;
  }
  if (sig == last_snapshot_sig_ &&
      ((!jobs || jobs->empty()) ? children().empty() : !children().empty())) {
    ScheduleNextRefresh(any_running);
    return;
  }
  last_snapshot_sig_ = std::move(sig);
  last_snapshot_ = std::move(snapshot);
  RebuildFromCache();
  ScheduleNextRefresh(any_running);
}

void XplorerSidebarScheduledView::RebuildFromCache() {
  RemoveAllChildViews();

  const base::ListValue* jobs = last_snapshot_.FindList("jobs");
  if (!jobs || jobs->empty()) {
    PreferredSizeChanged();
    return;
  }

  const SkColor ink = SidebarInkColor();
  const SkColor muted_ink = SkColorSetA(ink, 0x99);
  const SkColor subtle_ink = SkColorSetA(ink, 0x66);
  const SkColor divider_color = SkColorSetA(ink, 0x1F);

  // Subtle Arc hairline separating Scheduled from open tabs above.
  auto* divider = AddChildView(std::make_unique<views::View>());
  divider->SetPreferredSize(gfx::Size(1, 1));
  divider->SetBackground(views::CreateSolidBackground(divider_color));
  divider->SetProperty(views::kMarginsKey, gfx::Insets::TLBR(8, 6, 6, 6));

  int total_count = 0;
  int active_count = 0;
  for (const base::Value& entry : *jobs) {
    if (!entry.is_dict())
      continue;
    ++total_count;
    if (entry.GetDict().FindBool("enabled").value_or(true))
      ++active_count;
  }

  // Collapsible header row: "▾ Scheduled  3" on the left, "Manage" on the right.
  auto* header_row = AddChildView(std::make_unique<views::View>());
  auto* header_layout =
      header_row->SetLayoutManager(std::make_unique<views::BoxLayout>(
          views::BoxLayout::Orientation::kHorizontal, gfx::Insets::VH(0, 2), 4));
  header_layout->set_cross_axis_alignment(
      views::BoxLayout::CrossAxisAlignment::kCenter);
  header_row->SetProperty(views::kMarginsKey, gfx::Insets::TLBR(0, 0, 2, 0));

  std::u16string header_text =
      std::u16string(expanded_ ? u"▾  Scheduled" : u"▸  Scheduled") + u"  " +
      base::NumberToString16(total_count);
  if (active_count > 0 && active_count < total_count) {
    header_text += u" (" + base::NumberToString16(active_count) + u" on)";
  }
  auto* toggle_btn = header_row->AddChildView(
      std::make_unique<views::LabelButton>(
          base::BindRepeating(&XplorerSidebarScheduledView::ToggleExpanded,
                              base::Unretained(this)),
          header_text));
  toggle_btn->SetHorizontalAlignment(gfx::ALIGN_LEFT);
  toggle_btn->SetLabelStyle(views::style::STYLE_CAPTION_MEDIUM);
  toggle_btn->SetEnabledTextColors(muted_ink);
  toggle_btn->SetTextColor(views::Button::STATE_HOVERED, ink);
  toggle_btn->SetBorder(views::CreateEmptyBorder(gfx::Insets::VH(3, 6)));
  toggle_btn->SetTooltipText(expanded_ ? u"Collapse scheduled tasks"
                                       : u"Expand scheduled tasks");
  views::InstallRoundRectHighlightPathGenerator(toggle_btn, gfx::Insets(), 6.f);
  header_layout->SetFlexForView(toggle_btn, 1);

  auto* manage_btn = header_row->AddChildView(
      std::make_unique<views::LabelButton>(
          base::BindRepeating(&XplorerSidebarScheduledView::OpenAllSchedules,
                              base::Unretained(this)),
          u"Manage"));
  manage_btn->SetLabelStyle(views::style::STYLE_CAPTION_MEDIUM);
  manage_btn->SetEnabledTextColors(subtle_ink);
  manage_btn->SetTextColor(views::Button::STATE_HOVERED, ink);
  manage_btn->SetBorder(views::CreateEmptyBorder(gfx::Insets::VH(2, 6)));
  manage_btn->SetTooltipText(u"Open Schedules manager");
  views::InstallRoundRectHighlightPathGenerator(manage_btn, gfx::Insets(), 6.f);

  if (!expanded_) {
    PreferredSizeChanged();
    return;
  }

  for (const base::Value& entry : *jobs) {
    if (!entry.is_dict())
      continue;
    const base::DictValue& job = entry.GetDict();

    const std::string* label = job.FindString("label");
    const std::string* id = job.FindString("id");
    const std::string* last_status = job.FindString("last_status");
    const bool enabled = job.FindBool("enabled").value_or(true);
    const std::string st = last_status ? *last_status : std::string();

    std::u16string text;
    if (label && !label->empty()) {
      text = base::UTF8ToUTF16(*label);
    } else if (id && !id->empty()) {
      text = base::UTF8ToUTF16(*id);
    } else {
      text = u"Untitled task";
    }

    // Crisp colored status dot instead of appending "(paused)" text.
    SkColor dot_color = SkColorSetA(ink, 0x70);
    bool hollow = false;
    if (!enabled) {
      hollow = true;
    } else if (st == "running") {
      dot_color = SkColorSetRGB(0x3B, 0x82, 0xF6);  // active blue
    } else if (st == "failed") {
      dot_color = SkColorSetRGB(0xEF, 0x44, 0x44);  // coral red
    } else {
      dot_color = SkColorSetRGB(0x22, 0xC5, 0x5E);  // emerald green
    }

    views::Button::PressedCallback pressed;
    if (id && !id->empty()) {
      pressed = base::BindRepeating(
          &XplorerSidebarScheduledView::OnJobPressed,
          weak_factory_.GetWeakPtr(), *id);
    }
    auto button = std::make_unique<XplorerSidebarRowButton>(
        std::move(pressed), text);
    button->SetImageModel(views::Button::STATE_NORMAL,
                          MakeStatusDot(dot_color, hollow));
    if (!enabled) {
      button->SetEnabledTextColors(muted_ink);
    }
    button->SetProperty(views::kMarginsKey, SidebarRowMargins());
    button->SetTooltipText(StatusTooltip(enabled, st));
    AddChildView(std::move(button));
  }

  PreferredSizeChanged();
}

void XplorerSidebarScheduledView::OnJobPressed(const std::string& job_id) {
  if (!browser_ || job_id.empty()) {
    return;
  }
  // Running jobs open their live conversation so the user can watch progress
  // and hit Stop; idle jobs open the /schedules detail editor.
  agent_gateway::Scheduler::Get()->GetJobsAsync(base::BindOnce(
      [](base::WeakPtr<XplorerSidebarScheduledView> self,
         BrowserWindowInterface* browser, std::string job_id,
         base::DictValue snapshot) {
        if (!self || !browser) {
          return;
        }
        const base::ListValue* jobs = snapshot.FindList("jobs");
        if (!jobs) {
          grok_companion::OpenGrokSidePanelAt(browser,
                                              "/schedules?id=" + job_id);
          return;
        }
        for (const base::Value& entry : *jobs) {
          if (!entry.is_dict())
            continue;
          const base::DictValue& job = entry.GetDict();
          const std::string* id = job.FindString("id");
          if (!id || *id != job_id)
            continue;
          const std::string* last_status = job.FindString("last_status");
          if (!last_status || *last_status != "running") {
            grok_companion::OpenGrokSidePanelAt(browser,
                                                "/schedules?id=" + job_id);
            return;
          }
          std::string conv_id;
          if (const base::ListValue* history = job.FindList("history")) {
            for (const base::Value& h : *history) {
              if (!h.is_dict())
                continue;
              const std::string* st = h.GetDict().FindString("status");
              if (!st || *st != "running")
                continue;
              if (const std::string* cid = h.GetDict().FindString("conv_id")) {
                conv_id = *cid;
                break;
              }
            }
          }
          if (conv_id.empty()) {
            if (const base::DictValue* run = job.FindDict("run")) {
              if (const std::string* cid = run->FindString("target_conv_id"))
                conv_id = *cid;
            }
          }
          if (!conv_id.empty()) {
            grok_companion::OpenGrokSidePanelAt(
                browser, "/?conv=" + conv_id + "&schedule=" + job_id);
          } else {
            grok_companion::OpenGrokSidePanelAt(browser,
                                                "/schedules?id=" + job_id);
          }
          return;
        }
        grok_companion::OpenGrokSidePanelAt(browser,
                                            "/schedules?id=" + job_id);
      },
      weak_factory_.GetWeakPtr(), browser_, job_id));
}

BEGIN_METADATA(XplorerSidebarScheduledView)
END_METADATA

}  // namespace xplorer
