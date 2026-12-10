#include "hpk_commands.h"
#include "package_bundle.h"
#include "package_inspection.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <iostream>
#include <set>

namespace huxerui::pluginkit::detail {
namespace {

namespace fs = std::filesystem;

std::string_view Platform(std::string_view target) { return target.substr(0, target.find('-')); }

std::set<std::string> ParseSelection(std::string_view text, bool platforms) {
  if (platforms && text == "all") return {};
  std::set<std::string> values;
  for (;;) {
    const auto separator = text.find(',');
    const auto value = text.substr(0, separator);
    const auto known = std::ranges::any_of(PackageTargets, [&](std::string_view target) {
      return value == (platforms ? Platform(target) : target);
    });
    if (!known || !values.emplace(value).second) {
      throw Error(ErrorCode::InvalidArgument, "Unknown or repeated bundle selection: " + std::string(value));
    }
    if (separator == std::string_view::npos) return values;
    text.remove_prefix(separator + 1);
  }
}

std::set<fs::path> FindInputs(std::span<const fs::path> roots) {
  std::set<fs::path> inputs;
  const auto contains_manifest = [](const fs::path& path) { return fs::exists(fs::symlink_status(path / "plugin.json")); };
  for (const auto& root : roots) {
    const auto status = fs::symlink_status(root);
    if (fs::is_regular_file(status)) {
      inputs.insert(fs::canonical(root));
      continue;
    }
    if (!fs::is_directory(status)) {
      throw Error(ErrorCode::InvalidArgument, "Expected a package directory or bundle at " + PathText(root));
    }
    if (contains_manifest(root)) {
      inputs.insert(fs::canonical(root));
      continue;
    }
    for (fs::recursive_directory_iterator entry(root), end; entry != end; ++entry) {
      if (!fs::is_directory(entry->symlink_status()) || !contains_manifest(entry->path())) continue;
      inputs.insert(fs::canonical(entry->path()));
      entry.disable_recursion_pending();
    }
  }
  return inputs;
}

void CheckBundleLimits(const fs::path& root) {
  const archive::ArchiveReadOptions limits;
  std::uint64_t entries = 1;  // bundle.json
  for (const auto& target : fs::directory_iterator(root / "targets")) {
    ++entries;
    std::uint64_t bytes = 0;
    for (const auto& entry : fs::recursive_directory_iterator(target.path())) {
      if (++entries > limits.max_entries) throw Error(ErrorCode::PayloadTooLarge, "Bundle contains too many entries");
      if (!entry.is_regular_file()) continue;
      const auto size = entry.file_size();
      if (size > limits.max_output_bytes - bytes) {
        throw Error(ErrorCode::PayloadTooLarge, "A staged bundle target exceeds the extraction limit");
      }
      bytes += size;
    }
  }
}

void WriteBundle(const fs::path& destination, const fs::path& staging, const BundleIndex& index) {
  auto archive = archive::ArchiveWriter::Create(File(PathText(destination)), archive::ArchiveFormat::Zip);
  if (!archive.Succeeded()) ThrowArchiveError("Cannot create bundle", archive.Error());
  const auto write = [](const auto& result) {
    if (!result.Succeeded()) ThrowArchiveError("Cannot write bundle", result.Error());
  };
  const auto json = EncodeBundleIndex(index);
  write(archive.Value().AddEntry("bundle.json", AsBytes(json)));
  for (const auto& [target, digest] : index.targets) {
    const auto name = BundleTargetPath(target);
    write(archive.Value().AddPath(name, File(PathText(staging / name))));
  }
  write(archive.Value().Finish());
  if (fs::file_size(destination) > MaxBundleBytes) {
    throw Error(ErrorCode::PayloadTooLarge, "Bundle exceeds the 8 GiB file limit");
  }
}

} // namespace

void BundlePlugin(std::span<const fs::path> arguments) {
  std::vector<fs::path> roots;
  std::optional<fs::path> output;
  std::optional<std::set<std::string>> selection;
  bool platforms = false;
  for (std::size_t i = 0; i < arguments.size(); ++i) {
    const auto name = PathText(arguments[i]);
    if (name == "--output" || name == "--platform" || name == "--package-target") {
      if (++i == arguments.size() || arguments[i].empty() || PathText(arguments[i]).starts_with("--")) {
        throw Error(ErrorCode::InvalidArgument, "Missing value for " + name);
      }
      if (name == "--output") {
        if (output) throw Error(ErrorCode::InvalidArgument, "Specify --output once");
        output = fs::absolute(arguments[i]).lexically_normal();
      } else {
        if (selection) throw Error(ErrorCode::InvalidArgument, "Specify either --platform or --package-target once");
        platforms = name == "--platform";
        selection = ParseSelection(PathText(arguments[i]), platforms);
      }
    } else {
      if (name.starts_with("-")) throw Error(ErrorCode::InvalidArgument, "Unknown bundle option " + name);
      roots.push_back(fs::absolute(arguments[i]).lexically_normal());
    }
  }
  if (roots.empty()) throw Error(ErrorCode::InvalidArgument, "Specify at least one package directory or bundle");

  const auto inputs = FindInputs(roots);
  if (inputs.empty()) throw Error(ErrorCode::InvalidPackage, "No bundle or package directory found in the inputs");
  const auto parent = output ? output->parent_path() : fs::current_path();
  fs::create_directories(parent);
  const PackageStaging staging(parent, ".hpk-bundle-");
  BundleIndex index;
  std::set<std::string> included;
  const auto selected = [&](std::string_view target) {
    const std::string key(platforms ? Platform(target) : target);
    if (selection && !selection->empty() && !selection->contains(key)) return false;
    if (index.targets.contains(target)) {
      throw Error(ErrorCode::InvalidPackage, "Several inputs declare target " + std::string(target));
    }
    return true;
  };
  const auto add = [&](std::string_view target, PackageInfo package) {
    if (index.targets.empty()) {
      index.id = std::move(package.id);
      index.version = std::move(package.version);
    } else if (index.id != package.id || index.version != package.version) {
      throw Error(ErrorCode::InvalidPackage, "All bundle targets must have the same plugin ID and version");
    }
    index.targets.emplace(target, std::move(package.digest));
    included.emplace(platforms ? Platform(target) : target);
  };

  for (const auto& source : inputs) {
    try {
      if (fs::is_directory(source)) {
        const auto target = ReadPackageTarget(source);
        if (selected(target)) {
          add(target, StagePackageForTarget(source, staging.Path() / BundleTargetPath(target), target));
        }
        continue;
      }

      const PackageStaging snapshot(staging.Path(), "source-");
      const auto bundle = ReadBundleSnapshot(source, snapshot.Path() / "bundle.zip");
      std::vector<std::string_view> targets;
      for (const auto& [target, digest] : bundle.index.targets) {
        if (selected(target)) targets.emplace_back(target);
      }
      if (targets.empty()) continue;
      ExtractBundleTargets(bundle, targets, staging.Path());
      for (const auto target : targets) add(target, InspectBundleTarget(staging.Path(), bundle.index, target));
    } catch (const Error& error) {
      throw Error(error.Code(), PathText(source) + ": " + error.what());
    }
  }
  if (selection) {
    for (const auto& key : *selection) {
      if (!included.contains(key)) throw Error(ErrorCode::InvalidPackage, "No bundle input for requested target: " + key);
    }
  }
  const auto destination = output.value_or(parent / (index.id + "-" + index.version + ".hpk"));
  if (fs::exists(fs::symlink_status(destination))) {
    throw Error(ErrorCode::Io, "Bundle output already exists: " + PathText(destination));
  }
  CheckBundleLimits(staging.Path());
  const auto staged = staging.Path() / "bundle.zip";
  WriteBundle(staged, staging.Path(), index);
#if defined(_WIN32)
  // Windows rename fails when a concurrent writer has already published the destination.
  if (!MoveFileExW(staged.c_str(), destination.c_str(), MOVEFILE_WRITE_THROUGH)) {
    WindowsError(ErrorCode::Io, "Cannot publish the bundle");
  }
#else
  // Publish a complete file without replacing an existing destination.
  fs::create_hard_link(staged, destination);
#endif
  const nlohmann::json result{{"path", PathText(destination)}, {"id", index.id}, {"version", index.version},
                              {"targets", index.targets}};
  std::cout << result.dump() << '\n';
}

} // namespace huxerui::pluginkit::detail
