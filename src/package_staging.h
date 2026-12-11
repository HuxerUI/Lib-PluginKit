#pragma once

#include "digest.h"

namespace huxerui::pluginkit::detail {

/// Private working tree that discards complete and partial preparation on scope exit.
class PackageStaging {
public:
  PackageStaging(const std::filesystem::path& parent, std::string_view prefix)
      : path_(parent / (std::string(prefix) + NewToken())) {
    if (!std::filesystem::create_directory(path_)) throw Error(ErrorCode::Io, "Cannot create private package staging directory");
  }

  ~PackageStaging() {
    std::error_code error;
    std::filesystem::remove_all(path_, error);
  }

  PackageStaging(const PackageStaging&) = delete;
  PackageStaging& operator=(const PackageStaging&) = delete;

  const std::filesystem::path& Path() const { return path_; }

private:
  std::filesystem::path path_;
};

} // namespace huxerui::pluginkit::detail
