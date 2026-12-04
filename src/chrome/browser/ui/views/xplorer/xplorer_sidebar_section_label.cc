// Copyright 2026 The Xplorer Authors.
// Use of this source code is governed by a BSD-style license.

#include "chrome/browser/ui/views/xplorer/xplorer_sidebar_section_label.h"

#include <string>

#include "build/build_config.h"
#include "chrome/browser/grok_companion/grok_companion_util.h"
#include "chrome/browser/profiles/profile.h"
#include "chrome/browser/profiles/profile_manager.h"
#include "chrome/browser/themes/theme_service.h"
#include "chrome/browser/themes/theme_service_factory.h"
#include "chrome/browser/ui/color/chrome_color_id.h"
#include "third_party/skia/include/core/SkColor.h"
#include "ui/base/metadata/metadata_impl_macros.h"
#include "ui/color/color_provider.h"
#include "ui/gfx/color_utils.h"
#include "ui/gfx/font.h"
#include "ui/gfx/geometry/rect.h"
#include "ui/native_theme/native_theme.h"
#include "ui/views/controls/label.h"

namespace xplorer {

namespace {
constexpr int kSectionHeight = 18;

bool ParseHexColor(const std::string& hex, SkColor* out) {
  if (hex.size() != 7 || hex[0] != '#') {
    return false;
  }
  auto nibble = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
  };
  int r1 = nibble(hex[1]), r2 = nibble(hex[2]);
  int g1 = nibble(hex[3]), g2 = nibble(hex[4]);
  int b1 = nibble(hex[5]), b2 = nibble(hex[6]);
  if (r1 < 0 || r2 < 0 || g1 < 0 || g2 < 0 || b1 < 0 || b2 < 0) {
    return false;
  }
  *out = SkColorSetRGB((r1 << 4) | r2, (g1 << 4) | g2, (b1 << 4) | b2);
  return true;
}
}  // namespace

int g_sample_x = 0;
int g_sample_y = 0;
int g_sample_w = 0;
int g_sample_h = 0;

void NoteSidebarSampleBounds(const gfx::Rect& screen_bounds) {
  g_sample_x = screen_bounds.x();
  g_sample_y = screen_bounds.y();
  g_sample_w = screen_bounds.width();
  g_sample_h = screen_bounds.height();
}

bool SidebarBackdropIsDark() {
  // Respect the browser's explicit theme choice (Settings / POST /theme)
  // before falling back to OS-level NativeTheme, so Dark Mode on a Light OS
  // (e.g. default Windows 11 / Ubuntu / Light macOS) uses crisp light ink,
  // and Light Mode on a Dark OS uses dark ink.
  bool has_explicit_scheme = false;
  if (Profile* profile = ProfileManager::GetLastUsedProfileIfLoaded()) {
    if (ThemeService* theme = ThemeServiceFactory::GetForProfile(profile)) {
      switch (theme->GetBrowserColorScheme()) {
        case ThemeService::BrowserColorScheme::kDark:
          return true;
        case ThemeService::BrowserColorScheme::kLight:
          has_explicit_scheme = true;
          break;
        case ThemeService::BrowserColorScheme::kSystem:
          break;
      }
    }
  }
  if (!has_explicit_scheme &&
      ui::NativeTheme::GetInstanceForNativeUi()->preferred_color_scheme() ==
          ui::NativeTheme::PreferredColorScheme::kDark) {
    return true;
  }
  // Also flip to light ink if the user explicitly chose a dark Space/panel
  // tint color while running in Light Mode.
  std::string hex = grok_companion::GetActiveSpace().color;
  if (hex.empty()) {
    hex = grok_companion::GetThemeColor();
  }
  SkColor tint = SK_ColorTRANSPARENT;
  if (ParseHexColor(hex, &tint) &&
      color_utils::GetRelativeLuminance(tint) < 0.25f) {
    return true;
  }
  return false;
}

SkColor SidebarInkColor() {
  // Near-black on the light frost. White only when the backdrop is actually dark.
  return SidebarBackdropIsDark() ? SK_ColorWHITE
                                 : SkColorSetRGB(0x14, 0x14, 0x16);
}

XplorerSidebarSectionLabel::XplorerSidebarSectionLabel(
    const std::u16string& text)
    : views::Label(text) {
  SetHorizontalAlignment(gfx::ALIGN_LEFT);
  // Arc section labels are small, medium, and quiet. Not a second title.
  SetFontList(font_list()
                  .DeriveWithSizeDelta(-3)
                  .DeriveWithWeight(gfx::Font::Weight::MEDIUM));
}

void XplorerSidebarSectionLabel::OnThemeChanged() {
  views::Label::OnThemeChanged();
  const ui::ColorProvider* colors = GetColorProvider();
  if (!colors) {
    return;
  }
  SetEnabledColor(SkColorSetA(SidebarInkColor(), 0x99));
  SetBackgroundColor(SK_ColorTRANSPARENT);
}

XplorerSidebarSectionLabel::~XplorerSidebarSectionLabel() = default;

gfx::Size XplorerSidebarSectionLabel::CalculatePreferredSize(
    const views::SizeBounds& available_size) const {
  gfx::Size size = Label::CalculatePreferredSize(available_size);
  size.set_height(kSectionHeight);
  return size;
}

BEGIN_METADATA(XplorerSidebarSectionLabel)
END_METADATA

}  // namespace xplorer