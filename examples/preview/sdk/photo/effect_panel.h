#pragma once

/// @file
/// @brief Interactive controls contributed by a Photo Studio effect.

#include "panel_feedback.h"

#include <huxerui/pluginkit/contract.h>
#include <huxerui/view.h>

#include <memory>

namespace photo_studio {

/// @brief Supplies HuxerUI controls for an effect in either execution mode.
class HPK_REMOTE EffectPanel {
public:
  virtual ~EffectPanel() = default;

  /// @brief Builds the effect controls in the application's UI context.
  /// @param feedback Optional host object that receives committed changes while the view is mounted.
  /// @return View to embed while the host owns the extension handle.
  virtual huxerui::View BuildView(std::shared_ptr<PanelFeedback> feedback) = 0;
};

/// @brief Optional controls provided by the same package as its photo effect.
inline constexpr huxerui::pluginkit::ExtensionPoint<EffectPanel> EffectPanels{"example.photo-filter-panels"};

} // namespace photo_studio
