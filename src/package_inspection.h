#pragma once

#include <huxerui/pluginkit.h>

#include <filesystem>

namespace huxerui::pluginkit::detail {

struct BundleIndex;

std::string ReadPackageTarget(const std::filesystem::path& directory);

/// Reuses normal approval checks for developer-machine inspection of a cross-compiled package.
/// Installation always uses the executing platform's target instead.
PackageInfo InspectPackageForTarget(const std::filesystem::path& directory, std::string_view target);

// Validates the extracted payload against the identity and digest from an input bundle's index.
PackageInfo InspectBundleTarget(const std::filesystem::path& staging, const BundleIndex& index, std::string_view target);

// Writes the validated directory-package files and checks the digest of the staged copy.
PackageInfo StagePackageForTarget(const std::filesystem::path& source, const std::filesystem::path& destination,
                                  std::string_view target);

} // namespace huxerui::pluginkit::detail
