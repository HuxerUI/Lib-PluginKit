#pragma once

/// @file
/// @brief Photo Studio callback and host service published to effect panels.

#include <huxerui/pluginkit/contract.h>
#include <huxerui/task.h>

#include <cstdint>
#include <string>

namespace photo_studio {

/// @brief Publishes the selected warmth through an approved panel endpoint.
class HPK_REMOTE PanelFeedback {
public:
  virtual ~PanelFeedback() = default;

  /// @brief Sets the strength used the next time the host applies the effect.
  /// @param strength Selected effect strength from 0 through 100.
  /// @param preset Display name of the selected preset, or empty after a direct slider adjustment.
  /// @return Task that completes when the host records the new strength.
  virtual huxerui::Task<void> ReportStrength(std::uint32_t strength, std::string preset) = 0;
};

} // namespace photo_studio
