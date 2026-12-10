#pragma once

/// @file
/// @brief Material theme shared by Photo Studio and its effect controls.

#include <huxerui/theme.h>

#include <utility>

namespace photo_studio {

/// @brief Applies the studio's Material styles and warm color palette.
/// @param content View subtree that will inherit the theme.
/// @return The themed subtree, ready to compose in the host or worker.
inline huxerui::View StudioTheme(huxerui::View content) {
  using huxerui::Color;

  auto theme = huxerui::ThemeSpec::Default();
  theme.colors.primary = Color::Rgb(137, 66, 35);
  theme.colors.primary_container = Color::Rgb(251, 229, 211);
  theme.colors.on_primary_container = Color::Rgb(94, 45, 24);
  theme.colors.background = Color::Rgb(245, 242, 236);
  theme.colors.surface = Color::Rgb(255, 253, 249);
  theme.colors.surface_container = Color::Rgb(232, 226, 216);
  theme.colors.on_surface = Color::Rgb(40, 34, 29);
  theme.colors.on_surface_variant = Color::Rgb(101, 91, 81);
  theme.interactions.focus_ring = {theme.colors.primary, 2.0F, 2.0F};
  return huxerui::MaterialTheme(std::move(theme), std::move(content));
}

} // namespace photo_studio
