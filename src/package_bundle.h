#pragma once

#include "platform_files.h"

#include <huxerui/archive.h>

#include <map>

namespace huxerui::pluginkit::detail {

inline constexpr std::size_t MaxBundleIndex = 64 * 1024;
inline constexpr std::uint64_t MaxBundleBytes = 8ull << 30;

struct BundleIndex {
  std::string id;
  std::string version;
  std::map<std::string, std::string, std::less<>> targets;
};

struct BundleSnapshot {
  File file;
  std::string digest;
  BundleIndex index;
};

/// Private working tree that discards complete and partial extraction on scope exit.
class PackageStaging {
public:
  PackageStaging(const std::filesystem::path& parent, std::string_view prefix);
  ~PackageStaging();
  PackageStaging(const PackageStaging&) = delete;
  PackageStaging& operator=(const PackageStaging&) = delete;

  const std::filesystem::path& Path() const { return path_; }

private:
  std::filesystem::path path_;
};

std::string BundleTargetPath(std::string_view target);
std::string EncodeBundleIndex(const BundleIndex& index);
BundleSnapshot ReadBundleSnapshot(const std::filesystem::path& source, const std::filesystem::path& snapshot,
                                  const std::string* approved_digest = nullptr);
// Targets must come from the validated index. Extraction preserves their paths within the staging tree.
void ExtractBundleTargets(const BundleSnapshot& bundle, std::span<const std::string_view> targets,
                          const std::filesystem::path& staging);
BundleSnapshot ExtractCurrentBundleTarget(const std::filesystem::path& source, const std::filesystem::path& staging,
                                          const std::string* approved_digest);

[[noreturn]] void ThrowArchiveError(std::string_view operation, const archive::ArchiveError& error);

} // namespace huxerui::pluginkit::detail
