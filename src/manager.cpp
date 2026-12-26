#include "digest.h"
#include "extension.h"
#include "package_resources.h"
#include "package_staging.h"
#if HPK_PLATFORM_IOS
#include "ios_transport.h"
#else
#include "package_bundle.h"
#include "package_inspection.h"
#endif
#include "plugin_events.h"
#include "plugin_module.h"
#include "plugin_settings.h"
#include "run_transport.h"
#include "worker_process.h"

#include <huxerui/pluginkit/plugin.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <map>
#include <set>

namespace huxerui::pluginkit {
namespace {

namespace fs = std::filesystem;
using Json = nlohmann::json;
using namespace detail;

constexpr std::size_t MaxManifest = 64 * 1024;
#if !HPK_PLATFORM_IOS
constexpr std::size_t MaxModule = 64 * 1024 * 1024;
#endif
constexpr std::size_t MaxProfile = 1024 * 1024;
constexpr int MaxManifestDepth = 16;

PluginIdentity Identity(const PackageInfo& package) {
  return {package.id, package.version, package.digest};
}

fs::path NativePath(const File& file) {
  const auto path = file.Path();
  return fs::path(std::u8string(path.begin(), path.end()));
}

Json ParseJson(std::span<const std::byte> bytes, int max_depth, ErrorCode error) {
  return Json::parse(AsText(bytes), [max_depth, error](int depth, Json::parse_event_t, Json&) {
    if (depth > max_depth) throw Error(error, "JSON exceeds the nesting limit");
    return true;
  });
}

std::string_view ModeName(ExecutionMode mode) {
  switch (mode) {
    case ExecutionMode::InProcess: return "in_process";
    case ExecutionMode::WorkerProcess: return "worker_process";
  }
  throw Error(ErrorCode::InvalidArgument, "Unknown plugin execution mode");
}

ExecutionMode ParseMode(std::string_view mode, ErrorCode error) {
  if (mode == "in_process") return ExecutionMode::InProcess;
  if (mode == "worker_process") return ExecutionMode::WorkerProcess;
  throw Error(error, "Unknown plugin execution mode");
}

} // namespace

namespace detail {

struct ManifestParser {
  static PackageInfo Parse(const Json& manifest, std::string digest, std::string_view target = PackageTarget);
};

PackageInfo ManifestParser::Parse(const Json& manifest, std::string digest, std::string_view target) {
  try {
    if (!manifest.at("schema_version").is_number_integer() || manifest.at("schema_version") != 1 ||
        manifest.at("target").get_ref<const std::string&>() != target) {
      throw Error(ErrorCode::InvalidPackage, "The package schema or target is unsupported");
    }
    PackageInfo info;
    info.id = manifest.at("id").get<std::string>();
    info.version = manifest.at("version").get<std::string>();
    info.digest = std::move(digest);
    info.cpp_abi = manifest.at("cpp_abi").get<std::string>();
    if (!IsId(info.id) || !IsId(info.version)) throw Error(ErrorCode::InvalidPackage, "Invalid plugin identity");
    if (manifest.contains("provides")) {
      throw Error(ErrorCode::InvalidPackage, "Extension contracts come from the host SDK");
    }
    const auto& extensions = manifest.at("extensions");
    if (!extensions.is_array() || extensions.empty() || extensions.size() > HPK_MAX_EXTENSIONS) {
      throw Error(ErrorCode::InvalidPackage, "Invalid extension list");
    }
    info.extensions.reserve(extensions.size());
    // Factory order is independent for each point, even when points are interleaved in the manifest.
    std::map<std::string, std::uint32_t, std::less<>> ordinals;
    for (const auto& extension : extensions) {
      if (!extension.is_object() || !extension.contains("point") ||
          extension.size() > (extension.contains("metadata") ? 2u : 1u)) {
        throw Error(ErrorCode::InvalidPackage, "An extension may contain only a point and optional metadata");
      }
      auto point = extension.at("point").get<std::string>();
      if (!IsId(point)) throw Error(ErrorCode::InvalidPackage, "Invalid extension point");
      std::optional<std::string> metadata_json;
      if (const auto metadata = extension.find("metadata"); metadata != extension.end()) {
        if (!metadata->is_object()) throw Error(ErrorCode::InvalidPackage, "Extension metadata must be a JSON object");
        metadata_json = metadata->dump();
      }
      const auto ordinal = ordinals[point]++;
      info.extensions.push_back(ExtensionInfo(info.id, std::move(point), std::move(metadata_json), info.digest, ordinal));
    }
    const auto modes = manifest.at("execution_modes").get<std::vector<std::string>>();
    if (modes.empty() || modes.size() > 2) throw Error(ErrorCode::InvalidPackage, "Invalid execution mode list");
    for (const auto& mode : modes) {
      const auto value = ParseMode(mode, ErrorCode::InvalidPackage);
      if (std::ranges::find(info.execution_modes, value) != info.execution_modes.end()) {
        throw Error(ErrorCode::InvalidPackage, "Duplicate execution mode");
      }
      info.execution_modes.push_back(value);
    }
    if (std::ranges::find(info.execution_modes, ExecutionMode::InProcess) != info.execution_modes.end() &&
        (info.cpp_abi.empty() || info.cpp_abi.size() > 256 || info.cpp_abi.find('\0') != std::string::npos)) {
      throw Error(ErrorCode::InvalidPackage, "Missing or invalid in-process ABI identity");
    }
    ParsePackageDisplay(manifest, info);
    info.settings_schema = ParseSettingsSchema(manifest);
    return info;
  } catch (const Json::exception& error) {
    throw Error(ErrorCode::InvalidPackage, "Invalid plugin manifest: " + std::string(error.what()));
  }
}

} // namespace detail

namespace {

void RequireManagedDirectory(const fs::path& directory, ErrorCode code = ErrorCode::Io) {
  // Keep package and data operations inside their directory trees.
  const auto status = fs::symlink_status(directory);
  if (status.type() == fs::file_type::not_found) return;
  if (!fs::is_directory(status)) throw Error(code, "Expected a directory at " + PathText(directory));
#if defined(_WIN32)
  const auto attributes = GetFileAttributesW(directory.c_str());
  if (attributes == INVALID_FILE_ATTRIBUTES) WindowsError(ErrorCode::Io, "Cannot inspect a managed directory");
  if (attributes & FILE_ATTRIBUTE_REPARSE_POINT) {
    throw Error(code, "A managed directory cannot redirect outside the package or profile");
  }
#endif
}

// Validate each directory before descending, since a Windows junction can appear as a directory.
std::vector<fs::path> ResourceFiles(const fs::path& directory) {
  const auto resources = directory / "resources";
  std::vector<fs::path> files;
  if (fs::symlink_status(resources).type() == fs::file_type::not_found) return files;
  RequireManagedDirectory(resources, ErrorCode::InvalidPackage);
  for (const auto& entry : fs::recursive_directory_iterator(resources)) {
    const auto status = entry.symlink_status();
    if (fs::is_directory(status)) {
      RequireManagedDirectory(entry.path(), ErrorCode::InvalidPackage);
      continue;
    }
    if (!fs::is_regular_file(status)) {
      throw Error(ErrorCode::InvalidPackage, "Unsupported entry in plugin resources: " + PathText(entry.path()));
    }
    files.push_back(entry.path().lexically_relative(directory));
  }
  if (std::ranges::find(files, fs::path("resources/huxerui/resources.bin")) == files.end()) {
    throw Error(ErrorCode::InvalidPackage, "The plugin resource directory has no HuxerUI index");
  }
  return files;
}

// The iOS host retains only the manifest and forwarded resources. Its local integrity check
// covers those files separately from the release digest supplied through the system bridge.
std::string SnapshotDigest(const fs::path& directory, const std::vector<fs::path>& resources,
                           std::span<const std::byte> manifest_bytes, std::string_view module_name = {},
                           std::span<const std::byte> module_bytes = {}) {
  std::map<std::string, std::string> hashes;
  hashes.emplace("plugin.json", Sha256(manifest_bytes));
  if (!module_name.empty()) {
    // A display query needs the approved hash, without retaining a copy of the native library.
    hashes.emplace(module_name, module_bytes.empty() ? Sha256File(directory / module_name) : Sha256(module_bytes));
  }
  for (const auto& relative : resources) {
    const auto name = relative.generic_u8string();
    const std::string path(name.begin(), name.end());
    if (!IsUtf8(path) || path.find_first_of("\\:") != std::string::npos) {
      throw Error(ErrorCode::InvalidPackage, "Invalid UTF-8 resource path in the plugin package");
    }
    hashes.emplace(path, Sha256File(directory / relative));
  }

  // Hash the exact bytes and UTF-8 paths in order, independent of directory enumeration order.
  return ComputeSha256([&](const auto& update) {
    // Each record has a NUL-terminated path followed by the fixed-width hash of the exact file bytes.
    for (const auto& [path, hash] : hashes) {
      update(AsBytes(path));
      update(AsBytes(std::string_view("\0", 1)));
      update(AsBytes(hash));
    }
  });
}

PackageInfo ReadDisplayManifest(const fs::path& directory, const std::string& digest,
                                std::string_view expected_snapshot) try {
  RequireManagedDirectory(directory.parent_path());
  RequireManagedDirectory(directory);
  const auto manifest = ReadFileBytes(directory / "plugin.json", MaxManifest);
  if (SnapshotDigest(directory, ResourceFiles(directory), manifest, ModuleName) != expected_snapshot) {
    throw Error(ErrorCode::PackageChanged, "The installed package differs from the approved snapshot");
  }
  return ManifestParser::Parse(ParseJson(manifest, MaxManifestDepth, ErrorCode::PackageChanged), digest);
} catch (const std::bad_alloc&) {
  throw;
} catch (const std::exception& error) {
  throw Error(ErrorCode::PackageChanged, "Cannot verify the installed package: " + std::string(error.what()));
}

#if !HPK_PLATFORM_IOS
struct Package {
  Bytes manifest_bytes;
  Bytes module_bytes;
  Handle module_file;
  Json manifest;
  PackageInfo info;
  fs::path directory;
  std::vector<fs::path> resources;
};

std::string_view ModuleForTarget(std::string_view target) {
  if (target.starts_with("windows-")) return "plugin.dll";
  if (target.starts_with("macos-")) return "plugin.dylib";
  return "plugin.so";
}

Package ReadPackage(const fs::path& directory, std::string_view target = PackageTarget) try {
  RequireManagedDirectory(directory, ErrorCode::InvalidPackage);
  const auto module_name = ModuleForTarget(target);
  auto manifest_bytes = ReadFileBytes(directory / "plugin.json", MaxManifest);
  auto module_file = OpenRegularFile(directory / module_name);
  auto module_bytes = ReadFileBytes(module_file.get(), MaxModule);
  if (module_bytes.empty()) throw Error(ErrorCode::InvalidPackage, std::string(module_name) + " is empty");
  auto resources = ResourceFiles(directory);
  const auto digest = SnapshotDigest(directory, resources, manifest_bytes, module_name, module_bytes);
  auto manifest = ParseJson(manifest_bytes, MaxManifestDepth, ErrorCode::InvalidPackage);
  auto info = ManifestParser::Parse(manifest, digest, target);
  return {std::move(manifest_bytes), std::move(module_bytes), std::move(module_file), std::move(manifest),
          std::move(info), directory, std::move(resources)};
} catch (const Json::exception& error) {
  throw Error(ErrorCode::InvalidPackage, "Cannot parse plugin.json: " + std::string(error.what()));
} catch (const fs::filesystem_error& error) {
  throw Error(ErrorCode::Io, "Cannot read plugin package: " + std::string(error.what()));
}

Package ReadBundleTarget(const fs::path& staging, const BundleIndex& index, std::string_view target) {
  const auto directory = staging / BundleTargetPath(target);
  auto payload = ReadPackage(directory, target);
  if (payload.info.digest != index.targets.at(std::string(target)) ||
      payload.info.id != index.id || payload.info.version != index.version) {
    throw Error(ErrorCode::InvalidPackage, "The payload for " + std::string(target) + " does not match bundle.json");
  }
  for (const auto& entry : fs::directory_iterator(directory)) {
    const auto name = entry.path().filename();
    if (name != "plugin.json" && name != ModuleForTarget(target) && name != "resources") {
      throw Error(ErrorCode::InvalidPackage, "Unexpected entry in bundle payload: " + PathText(name));
    }
  }
  return payload;
}

Package StagePackage(const Package& package, const fs::path& directory, std::string_view target = PackageTarget) {
  WriteAtomicFile(directory / "plugin.json", package.manifest_bytes);
  WriteAtomicFile(directory / ModuleForTarget(target), package.module_bytes);
  for (const auto& relative : package.resources) {
    const auto output = directory / relative;
    fs::create_directories(output.parent_path());
    CopyRegularFile(package.directory / relative, output);
  }
  auto staged = ReadPackage(directory, target);
  if (staged.info.digest != package.info.digest) {
    throw Error(ErrorCode::ApprovalMismatch, "The package contents changed while staging the approved snapshot");
  }
  return staged;
}

struct PreparedPackage {
  std::unique_ptr<PackageStaging> staging;
  std::optional<BundleSnapshot> bundle;
  Package package;
  PackageApproval approval;
  std::optional<PackageVerification> verification;
};

PreparedPackage PreparePackage(const fs::path& profile, const File& source,
                               const std::shared_ptr<const PackageVerifier>& verifier,
                               const PackageApproval* approved = nullptr) try {
  const auto path = NativePath(source);
  const auto status = fs::symlink_status(path);
  const bool is_bundle = fs::is_regular_file(status);
  if (!is_bundle && !fs::is_directory(status)) {
    throw Error(ErrorCode::Io, "Expected a local package file or directory at " + PathText(path));
  }
  if (approved && approved->bundle_digest.has_value() != is_bundle) {
    throw Error(ErrorCode::ApprovalMismatch, "The package source differs from the approved snapshot");
  }

  auto staging = std::make_unique<PackageStaging>(profile, "incoming-");
  std::optional<BundleSnapshot> bundle;
  auto package = [&] {
    if (!is_bundle) return StagePackage(ReadPackage(path), staging->Path());
    bundle.emplace(ExtractCurrentBundleTarget(path, staging->Path(), approved ? &*approved->bundle_digest : nullptr));
    return ReadBundleTarget(staging->Path(), bundle->index, PackageTarget);
  }();
  PackageApproval approval{package.info.digest, bundle ? std::optional(bundle->digest) : std::nullopt};
  if (approved && *approved != approval) {
    throw Error(ErrorCode::ApprovalMismatch, "The package contents differ from the approved snapshot");
  }

  std::optional<PackageVerification> verification;
  if (verifier) {
    const File directory(PathText(package.directory));
    const auto zip = bundle ? std::optional(bundle->file) : std::nullopt;
    try {
      verification = (*verifier)({package.info, directory, zip});
    } catch (const std::exception& error) {
      verification = PackageVerification{false, error.what()};
    } catch (...) {
      verification = PackageVerification{false, "The package verifier failed"};
    }
  }
  return {std::move(staging), std::move(bundle), std::move(package), std::move(approval), std::move(verification)};
} catch (const fs::filesystem_error& error) {
  throw Error(ErrorCode::Io, "Cannot prepare plugin package: " + std::string(error.what()));
}
#else
struct Package {
  Json manifest;
  PackageInfo info;
  fs::path directory;
  std::string system_extension;
  std::string snapshot_digest;
  std::vector<ExpectedExtension> factories;
};

struct PreparedPackage {
  std::unique_ptr<PackageStaging> staging;
  Package package;
  PackageApproval approval;
  std::optional<PackageVerification> verification;
};

PreparedPackage PreparePackage(const fs::path& profile, const SystemExtensionCandidate& source,
                               const std::shared_ptr<const PackageVerifier>& verifier, std::stop_token stop,
                               const PackageApproval* approved = nullptr) try {
  auto release = DescribeIOSRelease(source.BundleIdentifier(), stop);
  PackageApproval approval{release.digest};
  if (approved && *approved != approval) {
    throw Error(ErrorCode::ApprovalMismatch, "The system extension has changed since inspection");
  }
  if (release.manifest.size() > MaxManifest) throw Error(ErrorCode::PayloadTooLarge, "The extension manifest is too large");
  auto manifest = ParseJson(release.manifest, MaxManifestDepth, ErrorCode::InvalidPackage);
  auto info = ManifestParser::Parse(manifest, release.digest);
  if (info.execution_modes != std::vector{ExecutionMode::WorkerProcess}) {
    throw Error(ErrorCode::UnsupportedMode, "An iOS App Extension must declare worker_process");
  }
  auto staging = std::make_unique<PackageStaging>(profile, "incoming-");
  const auto& directory = staging->Path();
  WriteAtomicFile(directory / "plugin.json", release.manifest);
  std::set<std::string, std::less<>> paths;
  for (const auto& resource : release.resources) {
    const fs::path relative(std::u8string(resource.path.begin(), resource.path.end()));
    if (!resource.path.starts_with("resources/") || resource.path.find_first_of("\\:") != std::string::npos ||
        resource.path.find('\0') != std::string::npos || resource.path.find("//") != std::string::npos ||
        relative.filename().empty() || std::ranges::any_of(relative, [](const auto& part) { return part == "." || part == ".."; }) ||
        !paths.emplace(resource.path).second) {
      throw Error(ErrorCode::InvalidPackage, "Invalid resource path supplied by the system extension");
    }
    const auto output = directory / relative;
    fs::create_directories(output.parent_path());
    WriteAtomicFile(output, resource.bytes);
  }
  const auto snapshot = SnapshotDigest(directory, ResourceFiles(directory), release.manifest);

  std::optional<PackageVerification> verification;
  if (verifier) {
    try {
      verification = (*verifier)({info, source});
    } catch (const std::exception& error) {
      verification = PackageVerification{false, error.what()};
    } catch (...) {
      verification = PackageVerification{false, "The package verifier failed"};
    }
  }
  Package package{std::move(manifest), std::move(info), directory, std::string(source.BundleIdentifier()),
                  snapshot, std::move(release.factories)};
  return {std::move(staging), std::move(package), std::move(approval), std::move(verification)};
} catch (const Json::exception& error) {
  throw Error(ErrorCode::InvalidPackage, "Cannot parse system extension metadata: " + std::string(error.what()));
} catch (const fs::filesystem_error& error) {
  throw Error(ErrorCode::Io, "Cannot prepare system extension metadata: " + std::string(error.what()));
}
#endif

PackageDisplayInfo CheckResources(const Package& package, const ResourceConfiguration& configuration = {}) {
  return ValidatePackageResources(package.info, File(PathText(package.directory / "resources")), configuration);
}

PackageInspection InspectPrepared(PreparedPackage& prepared, const ResourceConfiguration& configuration) {
  // The verifier sees the declarations first. Never resolve presentation assets from a rejected payload.
  PackageInspection result;
  if (!prepared.verification || prepared.verification->accepted) {
    result.display = CheckResources(prepared.package, configuration);
    result.approval = std::move(prepared.approval);
  }
  result.package = std::move(prepared.package.info);
  result.target = PackageTarget;
  result.verification = std::move(prepared.verification);
#if !HPK_PLATFORM_IOS
  if (prepared.bundle) {
    for (const auto& [target, digest] : prepared.bundle->index.targets) result.bundle_targets.push_back(target);
  }
#endif
  return result;
}

void RequireAccepted(const PreparedPackage& prepared) {
  if (prepared.verification && !prepared.verification->accepted) {
    const auto& reason = prepared.verification->message;
    throw Error(ErrorCode::PackageRejected, reason.empty() ? "The host rejected the plugin package" : reason);
  }
}

// Resolve on the preparation thread before retiring the active plugin. Leave a verifier rejection
// for the upgrade path to report against the candidate's identity.
PreparedPackage ValidateReplacement(PreparedPackage prepared) {
  if (!prepared.verification || prepared.verification->accepted) CheckResources(prepared.package);
  return prepared;
}

} // namespace

#if !HPK_PLATFORM_IOS
std::string detail::ReadPackageTarget(const fs::path& directory) try {
  RequireManagedDirectory(directory, ErrorCode::InvalidPackage);
  const auto json = ParseJson(ReadFileBytes(directory / "plugin.json", MaxManifest), MaxManifestDepth,
                              ErrorCode::InvalidPackage);
  auto target = json.at("target").get<std::string>();
  if (std::ranges::find(PackageTargets, target) == PackageTargets.end()) {
    throw Error(ErrorCode::InvalidPackage, "Unsupported package target: " + target);
  }
  return target;
} catch (const Json::exception& error) {
  throw Error(ErrorCode::InvalidPackage, "Cannot read the package target: " + std::string(error.what()));
}

PackageInfo detail::InspectPackageForTarget(const fs::path& directory, std::string_view target) {
  auto package = ReadPackage(directory, target);
  CheckResources(package);
  return std::move(package.info);
}

PackageInfo detail::InspectBundleTarget(const fs::path& staging, const BundleIndex& index, std::string_view target) {
  auto package = ReadBundleTarget(staging, index, target);
  CheckResources(package);
  return std::move(package.info);
}

PackageInfo detail::StagePackageForTarget(const fs::path& source, const fs::path& destination,
                                         std::string_view target) {
  fs::create_directories(destination);
  auto package = StagePackage(ReadPackage(source, target), destination, target);
  CheckResources(package);
  return std::move(package.info);
}
#endif

namespace {

#if HPK_PLATFORM_IOS
struct ApprovedOptions {
  ExecutionMode mode;
  std::vector<std::string> services;
};

// The shared install path returns a status even on iOS, where InstallPackage() discards it.
enum class InstallResult { Installed, Updated, Unchanged };
#else
using ApprovedOptions = InstallOptions;
using InstallResult = BundledStatus;
#endif

struct Installed {
  PackageInfo info;
  Json manifest;
  bool enabled;
  ApprovedOptions approval;
  std::string data;
  std::string settings_revision;
  SavedSettings overrides;
#if HPK_PLATFORM_IOS
  std::string system_extension;
  std::string snapshot_digest;
#endif
  PluginOrigin origin = PluginOrigin::User;
};

struct PendingUpgrade {
  Installed target;
  std::string expected_digest;
  std::string process;
  bool applying;
  std::optional<std::string> bundle_digest;
};

using Catalog = std::map<std::string, Installed, std::less<>>;

struct RetainedData {
  std::string directory;
  SavedSettings overrides;
};

struct Profile {
  Catalog plugins;
  std::map<std::string, PendingUpgrade, std::less<>> upgrades;
  std::map<std::string, RetainedData, std::less<>> retained_data;
  std::set<std::string, std::less<>> discarded_data;
};

Bytes EncodeEffectiveSettings(const Installed& installed) {
  return Encode<void>(EffectiveSettings(installed.info.settings_schema, installed.overrides));
}

std::string DefaultDataName(std::string_view id) { return "plugin-" + std::string(id) + ".data"; }

bool IsDataName(std::string_view id, std::string_view name) {
  const auto base = DefaultDataName(id);
  return name == base || (name.starts_with(base + ".") && IsDigest(name.substr(base.size() + 1)));
}

bool IsManagedDataName(std::string_view name) {
  const auto suffix = name.rfind(".data");
  if (!name.starts_with("plugin-") || suffix == std::string_view::npos || suffix <= 7) return false;
  const auto id = name.substr(7, suffix - 7);
  return IsId(id) && IsDataName(id, name);
}

Installed ReadInstalled(const Json& entry) {
  const auto digest = entry.at("digest").get<std::string>();
  if (!IsDigest(digest)) throw Error(ErrorCode::Io, "Invalid package digest in the profile");
  auto manifest = entry.at("manifest");
  auto info = ManifestParser::Parse(manifest, digest);
  ApprovedOptions approval{ParseMode(entry.at("mode").get<std::string>(), ErrorCode::Io),
                          entry.at("services").get<std::vector<std::string>>()};
  auto data = entry.at("data").get<std::string>();
  if (!IsDataName(info.id, data) ||
      std::ranges::find(info.execution_modes, approval.mode) == info.execution_modes.end() ||
      approval.services.size() > 64 || !std::ranges::is_sorted(approval.services) ||
      std::ranges::adjacent_find(approval.services) != approval.services.end() ||
      !std::ranges::all_of(approval.services, [](const auto& service) { return IsId(service); })) {
    throw Error(ErrorCode::Io, "Invalid plugin data or approval in the profile");
  }
  const auto& settings = entry.at("settings");
  auto revision = settings.at("revision").get<std::string>();
  auto overrides = ReadSavedSettings(settings.at("overrides"));
  if (!IsDigest(revision) || RetainOverrides(info.settings_schema, overrides).size() != overrides.size()) {
    throw Error(ErrorCode::Io, "Invalid saved settings in the profile");
  }
#if HPK_PLATFORM_IOS
  auto system = entry.at("system_extension").get<std::string>();
  auto snapshot = entry.at("snapshot_digest").get<std::string>();
  if (!IsDigest(snapshot) || system.empty() || system.find('\0') != std::string::npos ||
      approval.mode != ExecutionMode::WorkerProcess) {
    throw Error(ErrorCode::Io, "Invalid system extension identity in the profile");
  }
  return {std::move(info), std::move(manifest), entry.at("enabled").get<bool>(), std::move(approval), std::move(data),
          std::move(revision), std::move(overrides), std::move(system), std::move(snapshot)};
#else
  const auto origin = entry.value("origin", "user");
  if (origin != "user" && origin != "bundled") throw Error(ErrorCode::Io, "Invalid installation origin");
  return {std::move(info), std::move(manifest), entry.at("enabled").get<bool>(), std::move(approval), std::move(data),
          std::move(revision), std::move(overrides), origin == "bundled" ? PluginOrigin::Bundled : PluginOrigin::User};
#endif
}

Json DescribeInstalled(const Installed& plugin) {
  Json result{{"digest", plugin.info.digest}, {"manifest", plugin.manifest}, {"enabled", plugin.enabled},
          {"mode", ModeName(plugin.approval.mode)}, {"services", plugin.approval.services}, {"data", plugin.data},
          {"settings", {{"revision", plugin.settings_revision}, {"overrides", DescribeSavedSettings(plugin.overrides)}}}};
#if HPK_PLATFORM_IOS
  result["system_extension"] = plugin.system_extension;
  result["snapshot_digest"] = plugin.snapshot_digest;
#else
  result["origin"] = plugin.origin == PluginOrigin::Bundled ? "bundled" : "user";
#endif
  return result;
}

Profile ReadProfile(const fs::path& file) {
  std::error_code error;
  const auto status = fs::symlink_status(file, error);
  if (status.type() == fs::file_type::not_found) return {};
  if (error) throw Error(ErrorCode::Io, "Cannot inspect the plugin profile: " + error.message());
  try {
    const auto bytes = ReadFileBytes(file, MaxProfile);
    const auto profile = ParseJson(bytes, MaxManifestDepth + 4, ErrorCode::Io);
    const auto& plugins = profile.at("plugins");
    const auto& upgrades = profile.at("upgrades");
    const auto& retained = profile.at("retained_data");
    const auto& discarded = profile.at("discarded_data");
    if (profile.at("schema_version") != 1 || !plugins.is_array() || !upgrades.is_array() ||
        !retained.is_object() || !discarded.is_array()) {
      throw Error(ErrorCode::Io, "Invalid plugin profile format");
    }
    Profile result;
    for (const auto& plugin : plugins) {
      auto installed = ReadInstalled(plugin);
      const auto id = installed.info.id;
      if (!result.plugins.emplace(id, std::move(installed)).second) {
        throw Error(ErrorCode::Io, "Duplicate plugin ID in the profile");
      }
    }
    for (const auto& entry : upgrades) {
      PendingUpgrade upgrade{ReadInstalled(entry.at("target")), entry.at("expected_digest").get<std::string>(),
                             entry.at("process").get<std::string>(), entry.at("applying").get<bool>(), {}};
      if (entry.contains("bundle_digest")) upgrade.bundle_digest = entry.at("bundle_digest").get<std::string>();
      const auto id = upgrade.target.info.id;
      const auto current = result.plugins.find(id);
      if (current == result.plugins.end() || current->second.info.digest != upgrade.expected_digest ||
          current->second.approval.mode != upgrade.target.approval.mode ||
          current->second.origin != PluginOrigin::User || upgrade.target.origin != PluginOrigin::User ||
          current->second.info.digest == upgrade.target.info.digest || !IsDigest(upgrade.process) ||
          (upgrade.bundle_digest && !IsDigest(*upgrade.bundle_digest)) ||
          (!upgrade.applying && upgrade.target.approval.mode != ExecutionMode::InProcess) ||
          upgrade.target.data == current->second.data ||
          !result.upgrades.emplace(id, std::move(upgrade)).second) {
        throw Error(ErrorCode::Io, "Invalid pending upgrade in the profile");
      }
    }
    for (const auto& [id, value] : retained.items()) {
      auto data = value.at("directory").get<std::string>();
      if (!IsId(id) || !IsDataName(id, data) || result.plugins.contains(id)) {
        throw Error(ErrorCode::Io, "Invalid retained data in the profile");
      }
      result.retained_data.emplace(id, RetainedData{std::move(data), ReadSavedSettings(value.at("overrides"))});
    }
    for (const auto& entry : discarded) {
      auto name = entry.get<std::string>();
      if (!IsManagedDataName(name)) throw Error(ErrorCode::Io, "Invalid data cleanup entry in the profile");
      result.discarded_data.insert(std::move(name));
    }
    return result;
  } catch (const Json::exception& error) {
    throw Error(ErrorCode::Io, "Cannot parse the plugin profile: " + std::string(error.what()));
  }
}

void SaveProfile(const fs::path& file, const Profile& profile) {
  auto plugins = Json::array();
  for (const auto& [id, installed] : profile.plugins) plugins.push_back(DescribeInstalled(installed));
  auto upgrades = Json::array();
  for (const auto& [id, upgrade] : profile.upgrades) {
    upgrades.push_back({{"target", DescribeInstalled(upgrade.target)}, {"expected_digest", upgrade.expected_digest},
                        {"process", upgrade.process}, {"applying", upgrade.applying}});
    if (upgrade.bundle_digest) upgrades.back()["bundle_digest"] = *upgrade.bundle_digest;
  }
  auto retained = Json::object();
  for (const auto& [id, data] : profile.retained_data) {
    retained[id] = {{"directory", data.directory}, {"overrides", DescribeSavedSettings(data.overrides)}};
  }
  const auto text = Json{{"schema_version", 1}, {"plugins", std::move(plugins)}, {"upgrades", std::move(upgrades)},
                         {"retained_data", std::move(retained)}, {"discarded_data", profile.discarded_data}}.dump(2);
  if (text.size() > MaxProfile) throw Error(ErrorCode::PayloadTooLarge, "The plugin profile exceeds the byte limit");
  WriteAtomicFile(file, AsBytes(text));
}

const std::string& HostProcessToken() {
  static const auto token = NewToken();
  return token;
}

void CopyPluginData(const fs::path& source, const fs::path& destination) {
  if (!fs::create_directory(destination)) throw Error(ErrorCode::Io, "The candidate data directory already exists");
  const auto status = fs::symlink_status(source);
  if (status.type() == fs::file_type::not_found) return;
  RequireManagedDirectory(source);
  for (const auto& entry : fs::recursive_directory_iterator(source)) {
    const auto target = destination / entry.path().lexically_relative(source);
    const auto type = entry.symlink_status();
    if (fs::is_directory(type)) {
      RequireManagedDirectory(entry.path());
      fs::create_directory(target);
    } else if (fs::is_regular_file(type)) {
      fs::copy_file(entry.path(), target);
    } else {
      throw Error(ErrorCode::Io, "Unsupported entry in plugin data: " + PathText(entry.path()));
    }
  }
}

void RemoveUnusedDirectories(const fs::path& root, const std::set<std::string, std::less<>>& retained,
                             const auto& eligible) {
  std::error_code error;
  auto entries = fs::directory_iterator(root, error);
  const fs::directory_iterator end;
  for (; !error && entries != end; entries.increment(error)) {
    const auto path = entries->path();
    const auto name = PathText(path.filename());
    if (!retained.contains(name) && eligible(path, name)) {
      std::error_code removal;
      fs::remove_all(path, removal);
    }
  }
}

template<class Result, class Impl, class Work>
Task<Result> RunManagement(std::shared_ptr<Impl> impl, Work work) {
  RejectServiceReentry(co_await CurrentTaskExecution{});
  auto start = [impl, work = std::move(work)](auto complete) mutable {
    (void)impl->callbacks.Launch([impl, work = std::move(work), complete]() mutable -> Task<void> {
      try {
        if constexpr (std::is_void_v<Result>) {
          co_await work(*impl);
          complete.Complete();
        } else {
          complete.Complete(co_await work(*impl));
        }
      } catch (...) {
        complete.Fail(std::current_exception());
      }
    });
    return std::function<void()>{};
  };
  co_return co_await AwaitCallback<Result>(std::move(start));
}

struct RegisteredContract {
  std::string id;
  std::uint32_t version;
  std::string fingerprint;
  bool remote;

  ContractInfo Info() const { return {id, version, fingerprint}; }
};

} // namespace

struct PluginManager::Impl : std::enable_shared_from_this<PluginManager::Impl> {
  Impl(const File& directory, const std::optional<RuntimeDesc>& runtime, TaskScope callbacks)
      : profile(fs::absolute(NativePath(directory))),
        runtime(runtime),
        callbacks(std::move(callbacks)), events(std::make_shared<PluginEvents>(this->callbacks)) {
#if defined(__ANDROID__)
    if (runtime && runtime->executable_) throw Error(ErrorCode::InvalidArgument, "Android workers use RuntimeDesc::Android()");
#elif !HPK_PLATFORM_IOS
    if (runtime) {
      if (!runtime->executable_) throw Error(ErrorCode::InvalidArgument, "Desktop workers use RuntimeDesc::Executable()");
      this->runtime->executable_.emplace(PathText(fs::absolute(NativePath(*runtime->executable_))));
    }
#endif
    fs::create_directories(profile);
    profile = fs::canonical(profile);
    ownership = LockProfile(profile);
#if HPK_PLATFORM_IOS
    const auto key = profile / "system-data-key";
    if (!fs::exists(key)) WriteAtomicFile(key, AsBytes(NewToken()));
    const auto saved = ReadFileBytes(key, 64);
    system_data_key = AsText(saved);
    if (!IsDigest(system_data_key)) throw Error(ErrorCode::Io, "Invalid iOS plugin data key in the profile");
#endif
    RequireManagedDirectory(profile / "packages");
    RequireManagedDirectory(profile / "data");
    RequireManagedDirectory(profile / "pending-bundles");
    RemoveUnusedDirectories(profile, {}, [](const fs::path&, std::string_view name) {
      return name.starts_with("incoming-") && IsDigest(name.substr(9));
    });
    profile_state = ReadProfile(profile / "profile.json");
    if (std::ranges::any_of(profile_state.upgrades, [](const auto& entry) { return entry.second.applying; })) {
      auto recovered = profile_state;
      std::erase_if(recovered.upgrades, [&](const auto& entry) {
        if (!entry.second.applying) return false;
        recovered.discarded_data.insert(entry.second.target.data);
        return true;
      });
      Commit(std::move(recovered));
    }
    CleanupFilesAfterCommit();
  }

  void ShutdownWorkers() {
    std::call_once(shutdown, [&] {
      decltype(workers) running;
      decltype(retired_workers) retired;
      {
        std::lock_guard lock(mutex);
        running.swap(workers);
        retired.swap(retired_workers);
      }
      for (const auto& [id, worker] : running) worker->BeginShutdown();
      for (const auto& [id, worker] : running) worker->Shutdown();
      for (const auto& [digest, entry] : retired) entry.worker->Shutdown();
    });
  }

  std::vector<RegisteredService> ApprovedServices(const Installed& installed) const {
    std::vector<RegisteredService> approved;
    for (const auto& id : installed.approval.services) {
      if (const auto service = services.find(id); service != services.end() &&
          (installed.approval.mode == ExecutionMode::InProcess || service->second.dispatch)) {
        approved.push_back(service->second);
      }
    }
    return approved;
  }

  void CleanupFiles();
  void CleanupFilesAfterCommit() noexcept;
  void PruneExitedWorkers();
  bool IsChangingPackage(std::string_view id) const;
  bool IsPluginBusy(std::string_view id, const Installed& installed) const;

  std::shared_ptr<const PackageVerifier> GetVerifier() const;
#if HPK_PLATFORM_IOS
  Task<PackageInspection> Inspect(SystemExtensionCandidate source, ResourceConfiguration configuration);
  void ValidateSystemFactories(const Package& package) const;
#else
  Task<PackageInspection> Inspect(File source, ResourceConfiguration configuration);
#endif
  InstallResult Install(PreparedPackage& prepared, ApprovedOptions options, PluginOrigin origin = PluginOrigin::User,
                        std::span<const ExecutionMode> modes = {});
  void ValidatePackage(const PackageInfo& info, ApprovedOptions& approval) const;
  void StorePackage(const Package& package);
#if !HPK_PLATFORM_IOS
  Package VerifyPackage(std::string_view digest) const;
#endif

  std::vector<std::shared_ptr<Worker>> ActiveAndRetiredWorkers(std::string_view id) const;
  Task<void> RetirePlugin(const std::string& id, PluginStopReason reason);
#if HPK_PLATFORM_IOS
  Task<UpgradeStatus> Upgrade(SystemExtensionCandidate source, UpgradeApproval approval);
#else
  Task<UpgradeStatus> Upgrade(File source, UpgradeApproval approval);
  Task<UpgradeStatus> ApplyUpgrade(std::string id, std::optional<PreparedPackage> source, UpgradeApproval approval = {});
#endif
  Task<UninstallStatus> Uninstall(std::string id, std::string expected_digest, PluginDataPolicy data,
                                  PluginOrigin origin = PluginOrigin::User);
  Task<std::vector<PendingChangeResult>> ApplyPending();

  Task<void> SetEnabled(std::string id, bool enabled);
  Task<void> ChangeLocalEnabled(const std::string& id, bool enabled);
  void ChangeWorkerEnabled(const std::string& id, bool enabled, std::stop_token stop);
  PluginInfo DescribePlugin(const Installed& installed) const;
  PackageDisplayInfo ReadDisplay(const std::string& id, const ResourceConfiguration& configuration);
  Task<void> SetSettings(std::string id, std::string expected_revision, SettingValues overrides);

  PluginStartup Startup(const Installed& installed) const;
#if !HPK_PLATFORM_IOS
  std::shared_ptr<LocalPlugin> MakeLocal(const Installed& installed, PluginStartup startup,
                                        std::shared_ptr<PluginRun> run = {});
  std::shared_ptr<Worker> MakeWorker(const Package& package, std::vector<RegisteredService> granted,
                                     PluginStartup startup, std::shared_ptr<PluginRun> run,
                                     Deadline deadline = std::chrono::steady_clock::now() + DefaultTimeout);
#endif
  WorkerStart StartWorker(const std::string& id, const std::stop_token& admission,
                          Deadline deadline, std::stop_token stop);

  void Commit(Profile candidate) {
    // Publish the candidate in memory after the profile file is committed.
    SaveProfile(profile / "profile.json", candidate);
    std::swap(profile_state, candidate);
  }

  const Installed& RequireInstalled(std::string_view id) const {
    if (closed) throw Error(ErrorCode::Closed, "The plugin manager is closed");
    const auto found = profile_state.plugins.find(id);
    if (found == profile_state.plugins.end()) throw Error(ErrorCode::NotFound, "The plugin is not installed");
    return found->second;
  }

  void CommitEnabled(std::string_view id, bool enabled) {
    auto candidate = profile_state;
    candidate.plugins.find(id)->second.enabled = enabled;
    Commit(std::move(candidate));
  }

  void RequireIdle(std::string_view id) const {
    if (changes.contains(id)) throw Error(ErrorCode::Busy, "The plugin has a management operation in progress");
  }

  struct Change {
    Impl& manager;
    const std::string& id;
    bool exclusive;
    bool released = false;

    // The caller holds the manager mutex until admission has been reserved.
    Change(Impl& manager, const std::string& id, bool exclusive = true)
        : manager(manager), id(id), exclusive(exclusive) {
      const auto current = manager.changes.find(id);
      if (current != manager.changes.end() && (exclusive || current->second == 0)) {
        throw Error(ErrorCode::Busy, "The plugin has a management operation in progress");
      }
      if (exclusive) manager.changes.emplace(id, 0);
      else ++manager.changes[id];
    }
    ~Change() {
      if (released) return;
      std::lock_guard lock(manager.mutex);
      ReleaseLocked();
    }
    void ReleaseLocked() noexcept {
      const auto current = manager.changes.find(id);
      if (exclusive || --current->second == 0) manager.changes.erase(current);
      released = true;
    }
    Change(const Change&) = delete;
    Change& operator=(const Change&) = delete;
  };

  struct RetiredWorker {
    std::string id;
    std::shared_ptr<Worker> worker;
    std::string data;
  };

  fs::path PackageDirectory(std::string_view digest) const { return profile / "packages" / std::string(digest); }
  fs::path PendingBundle(std::string_view digest) const { return profile / "pending-bundles" / std::string(digest); }
  fs::path DataDirectory(std::string_view name) const { return profile / "data" / std::string(name); }

  const RegisteredContract& RequirePoint(std::string_view point, ContractInfo expected) const {
    const auto found = points.find(point);
    if (found == points.end()) throw Error(ErrorCode::NotFound, "The extension point is not registered");
    if (found->second.Info() != expected) {
      throw Error(ErrorCode::ContractMismatch, "The registered extension point uses a different contract");
    }
    return found->second;
  }

  const RegisteredContract& RequirePackagePoint(const std::string& point, ExecutionMode mode) const {
    const auto found = points.find(point);
    if (found == points.end()) {
      throw Error(ErrorCode::ContractMismatch, "The package declares an unregistered extension point: " + point);
    }
    if (mode == ExecutionMode::WorkerProcess && !found->second.remote) {
      throw Error(ErrorCode::UnsupportedMode, "The extension point cannot use a worker: " + point);
    }
    return found->second;
  }

  fs::path profile;
  std::optional<RuntimeDesc> runtime;
  TaskScope callbacks;
  const std::thread::id app_thread = std::this_thread::get_id();
  const std::shared_ptr<PluginEvents> events;
  Handle ownership;
  mutable std::mutex mutex;
  Profile profile_state;
  std::shared_ptr<const PackageVerifier> verifier;
  // Zero is an exclusive package change. A positive value counts in-flight enablement changes.
  std::map<std::string, std::size_t, std::less<>> changes;
  // Display queries pin only the bytes they read, so an upgrade can still publish another digest.
  std::multiset<std::string, std::less<>> package_readers;
  std::map<std::string, RetiredWorker, std::less<>> retired_workers;
  std::map<std::string, RegisteredContract, std::less<>> points;
  std::map<std::string, RegisteredService, std::less<>> services;
  std::map<std::string, std::shared_ptr<Worker>, std::less<>> workers;
  std::map<std::string, std::shared_ptr<LocalPlugin>, std::less<>> local_plugins;
  std::map<std::string, std::stop_source, std::less<>> admissions;
#if HPK_PLATFORM_IOS
  std::string system_data_key;
  std::set<std::string, std::less<>> starting_workers;
  std::condition_variable_any worker_ready;
#endif
  bool closed = false;
  std::once_flag shutdown;
};

void PluginManager::Impl::CleanupFiles() {
  RequireManagedDirectory(profile / "packages");
  RequireManagedDirectory(profile / "data");
  std::set<std::string, std::less<>> packages;
  std::set<std::string, std::less<>> bundles;
  std::set<std::string, std::less<>> data;
  for (const auto& [id, plugin] : profile_state.plugins) {
    packages.insert(plugin.info.digest);
    data.insert(plugin.data);
  }
  for (const auto& [id, upgrade] : profile_state.upgrades) {
    packages.insert(upgrade.target.info.digest);
    data.insert(upgrade.target.data);
    if (upgrade.bundle_digest) bundles.insert(*upgrade.bundle_digest);
  }
  for (const auto& [id, retained] : profile_state.retained_data) data.insert(retained.directory);

  // A mapped library may still be referenced by C++ code. Its directory can be cleaned in a later process.
  RemoveUnusedDirectories(profile / "packages", packages,
      [&](const fs::path& path, std::string_view name) {
        if (name.starts_with("staging-") && IsDigest(name.substr(8))) return true;
        return IsDigest(name) && !package_readers.contains(name) && !retired_workers.contains(name) &&
            !IsInProcessModuleMapped(path / ModuleName);
      });
  RequireManagedDirectory(profile / "pending-bundles");
  RemoveUnusedDirectories(profile / "pending-bundles", bundles,
      [](const fs::path&, std::string_view name) { return IsDigest(name); });
  auto remaining = profile_state.discarded_data;
  std::erase_if(remaining, [&](const auto& name) {
    if (data.contains(name) || std::ranges::any_of(retired_workers, [&](const auto& retired) {
          return retired.second.data == name;
        })) return false;
    std::error_code removal;
    fs::remove_all(DataDirectory(name), removal);
    return !removal;
  });
  if (remaining.size() != profile_state.discarded_data.size()) {
    auto next = profile_state;
    next.discarded_data = std::move(remaining);
    Commit(std::move(next));
  }
}

void PluginManager::Impl::CleanupFilesAfterCommit() noexcept {
  try {
    CleanupFiles();
  } catch (...) {
    // The committed profile remains authoritative. Opening it again retries file cleanup.
  }
}

void PluginManager::Impl::PruneExitedWorkers() {
  std::erase_if(retired_workers, [](const auto& entry) {
    try {
      entry.second.worker->WaitForExit(std::chrono::milliseconds::zero());
      return true;
    } catch (const Error&) {
      return false;
    }
  });
}

bool PluginManager::Impl::IsChangingPackage(std::string_view id) const {
  if (const auto change = changes.find(id); change != changes.end() && change->second == 0) return true;
  const auto pending = profile_state.upgrades.find(id);
  return pending != profile_state.upgrades.end() && pending->second.applying;
}

bool PluginManager::Impl::IsPluginBusy(std::string_view id, const Installed& installed) const {
  if (IsChangingPackage(id)) return true;
  if (installed.approval.mode != ExecutionMode::InProcess) return false;
  if (InProcessVersionRequiresRestart(profile, id, installed.info.digest)) return true;
  const auto pending = profile_state.upgrades.find(id);
  return pending != profile_state.upgrades.end() && pending->second.process != HostProcessToken();
}

std::string_view ErrorName(ErrorCode code) noexcept {
  switch (code) {
    case ErrorCode::InvalidArgument: return "invalid_argument";
    case ErrorCode::Io: return "io";
    case ErrorCode::ProfileBusy: return "profile_busy";
    case ErrorCode::InvalidPackage: return "invalid_package";
    case ErrorCode::ApprovalMismatch: return "approval_mismatch";
    case ErrorCode::PackageChanged: return "package_changed";
    case ErrorCode::AlreadyInstalled: return "already_installed";
    case ErrorCode::NotFound: return "not_found";
    case ErrorCode::Disabled: return "disabled";
    case ErrorCode::ContractMismatch: return "contract_mismatch";
    case ErrorCode::Closed: return "closed";
    case ErrorCode::DeadlineExceeded: return "deadline_exceeded";
    case ErrorCode::WorkerExited: return "worker_exited";
    case ErrorCode::Protocol: return "protocol";
    case ErrorCode::PluginFailed: return "plugin_failed";
    case ErrorCode::PayloadTooLarge: return "payload_too_large";
    case ErrorCode::ServiceDenied: return "service_denied";
    case ErrorCode::ServiceUnavailable: return "service_unavailable";
    case ErrorCode::ReentrantCall: return "reentrant_call";
    case ErrorCode::Cancelled: return "cancelled";
    case ErrorCode::ReceiverClosed: return "receiver_closed";
    case ErrorCode::UnsupportedMode: return "unsupported_mode";
    case ErrorCode::CallbackUnavailable: return "callback_unavailable";
    case ErrorCode::Busy: return "busy";
    case ErrorCode::Ambiguous: return "ambiguous";
    case ErrorCode::SettingsChanged: return "settings_changed";
    case ErrorCode::PackageRejected: return "package_rejected";
    case ErrorCode::BundledPlugin: return "bundled_plugin";
  }
  return "unknown";
}

#if HPK_PLATFORM_IOS
RuntimeDesc RuntimeDesc::IOS() { return {}; }
#else
RuntimeDesc RuntimeDesc::Android() { return RuntimeDesc(std::nullopt); }

RuntimeDesc RuntimeDesc::Executable(const File& executable) { return RuntimeDesc(executable); }

RuntimeDesc::RuntimeDesc(std::optional<File> executable) : executable_(std::move(executable)) {}
#endif

PluginManager::PluginManager(const File& profile, const std::optional<RuntimeDesc>& runtime, TaskScope callbacks)
    : impl_(std::make_shared<Impl>(profile, runtime, std::move(callbacks))) {}

TaskScope PluginManager::CallbackTaskScope() const { return impl_->callbacks; }

std::thread::id PluginManager::ApplicationThread() const noexcept { return impl_->app_thread; }

PluginManager::~PluginManager() {
  {
    std::lock_guard lock(impl_->mutex);
    impl_->closed = true;
    for (auto& [id, admission] : impl_->admissions) admission.request_stop();
  }
  impl_->events->Close();
  for (const auto& [id, local] : impl_->local_plugins) BeginLocalShutdown(local);
  impl_->ShutdownWorkers();
}

Task<void> PluginManager::Shutdown() {
  return ShutdownManager(impl_);
}

Task<void> PluginManager::ShutdownManager(std::shared_ptr<Impl> impl) {
  RejectServiceReentry(co_await CurrentTaskExecution{});
  {
    std::lock_guard lock(impl->mutex);
    impl->closed = true;
    for (auto& [id, admission] : impl->admissions) admission.request_stop();
  }
  impl->events->Close();
  for (const auto& [id, local] : impl->local_plugins) BeginLocalShutdown(local);
  for (;;) {
    {
      std::lock_guard lock(impl->mutex);
      if (impl->changes.empty()) break;
    }
    co_await Delay(std::chrono::milliseconds(1));
  }
  co_await RunTransport([impl](std::stop_token) { impl->ShutdownWorkers(); });
  std::vector<std::shared_ptr<LocalPlugin>> locals;
  for (const auto& [id, local] : impl->local_plugins) locals.push_back(local);
  for (const auto& local : locals) co_await FinishLocalShutdown(local);
  impl->local_plugins.clear();
}

void PluginManager::Register(std::string_view point, ContractInfo contract, bool remote) {
  RejectServiceReentry();
  if (!IsId(point) || !IsId(contract.id) || !contract.version || !IsDigest(contract.fingerprint)) {
    throw Error(ErrorCode::InvalidArgument, "Invalid extension point or contract identity");
  }
  std::lock_guard lock(impl_->mutex);
  if (impl_->closed) throw Error(ErrorCode::Closed, "The plugin manager is closed");
  if (!impl_->points.try_emplace(std::string(point), std::string(contract.id), contract.version,
                                 std::string(contract.fingerprint), remote).second) {
    throw Error(ErrorCode::InvalidArgument, "The extension point is already registered");
  }
}

void PluginManager::Provide(ContractInfo contract, std::shared_ptr<void> implementation, ServiceDispatch dispatch) {
  RejectServiceReentry();
  if (!implementation || !IsId(contract.id) || !contract.version || !IsDigest(contract.fingerprint)) {
    throw Error(ErrorCode::InvalidArgument, "Invalid host service implementation or contract");
  }
  std::lock_guard lock(impl_->mutex);
  if (impl_->closed) throw Error(ErrorCode::Closed, "The plugin manager is closed");
  if (!impl_->services.try_emplace(std::string(contract.id), std::string(contract.id), contract.version,
          std::string(contract.fingerprint), std::move(implementation), std::move(dispatch)).second) {
    throw Error(ErrorCode::InvalidArgument, "The host service is already registered");
  }
}

void PluginManager::SetPackageVerifier(PackageVerifier verifier) {
  RejectServiceReentry();
  auto policy = verifier ? std::make_shared<const PackageVerifier>(std::move(verifier)) : nullptr;
  std::lock_guard lock(impl_->mutex);
  if (impl_->closed) throw Error(ErrorCode::Closed, "The plugin manager is closed");
  impl_->verifier.swap(policy);
}

std::shared_ptr<const PackageVerifier> PluginManager::Impl::GetVerifier() const {
  std::lock_guard lock(mutex);
  if (closed) throw Error(ErrorCode::Closed, "The plugin manager is closed");
  return verifier;
}

#if HPK_PLATFORM_IOS
std::vector<SystemExtensionCandidate> PluginManager::ListSystemExtensions() const {
  std::vector<SystemExtensionCandidate> result;
  for (auto& candidate : IOSCandidates()) {
    result.push_back(SystemExtensionCandidate(std::move(candidate.bundle_id), std::move(candidate.name)));
  }
  return result;
}

Task<PackageInspection> PluginManager::InspectPackage(SystemExtensionCandidate source, ResourceConfiguration configuration) {
  return RunManagement<PackageInspection>(impl_, [source = std::move(source), configuration = std::move(configuration)]
                                          (Impl& impl) mutable {
    return impl.Inspect(std::move(source), std::move(configuration));
  });
}

Task<PackageInspection> PluginManager::Impl::Inspect(SystemExtensionCandidate source, ResourceConfiguration configuration) {
  auto policy = GetVerifier();
  co_return co_await RunTransport([self = shared_from_this(), source = std::move(source),
                                 configuration = std::move(configuration), policy = std::move(policy)]
                                 (std::stop_token stop) {
    auto prepared = PreparePackage(self->profile, source, policy, stop);
    {
      std::lock_guard lock(self->mutex);
      self->ValidateSystemFactories(prepared.package);
    }
    return InspectPrepared(prepared, configuration);
  });
}

Task<void> PluginManager::InstallPackage(SystemExtensionCandidate source, PackageApproval approval, InstallOptions options) {
  return RunManagement<void>(impl_, [source = std::move(source), approval = std::move(approval),
                                    options = std::move(options)](Impl& impl) mutable -> Task<void> {
    auto policy = impl.GetVerifier();
    co_await RunTransport([self = impl.shared_from_this(), source = std::move(source), approval = std::move(approval),
                           options = std::move(options), policy = std::move(policy)](std::stop_token stop) mutable {
      auto prepared = PreparePackage(self->profile, source, policy, stop, &approval);
      self->Install(prepared, {ExecutionMode::WorkerProcess, std::move(options.services)});
    });
  });
}

void PluginManager::Impl::ValidateSystemFactories(const Package& package) const {
  if (package.factories.size() != package.info.extensions.size()) {
    throw Error(ErrorCode::ContractMismatch, "The system extension factory count differs from its manifest");
  }
  for (const auto& extension : package.info.extensions) {
    const auto& contract = RequirePackagePoint(extension.Point(), ExecutionMode::WorkerProcess);
    const auto match = std::ranges::find_if(package.factories, [&](const auto& factory) {
      return factory.point == extension.Point() && factory.ordinal == extension.ordinal_;
    });
    if (match == package.factories.end() || match->Info() != contract.Info()) {
      throw Error(ErrorCode::ContractMismatch, "The system extension does not implement " + std::string(extension.Point()));
    }
  }
}
#else
Task<PackageInspection> PluginManager::InspectPackage(File source, ResourceConfiguration configuration) {
  return RunManagement<PackageInspection>(impl_, [source = std::move(source), configuration = std::move(configuration)]
                                          (Impl& impl) mutable {
    return impl.Inspect(std::move(source), std::move(configuration));
  });
}

Task<PackageInspection> PluginManager::Impl::Inspect(File source, ResourceConfiguration configuration) {
  auto policy = GetVerifier();
  co_return co_await RunTransport([self = shared_from_this(), source = std::move(source),
                                 configuration = std::move(configuration), policy = std::move(policy)]
                                 (std::stop_token) {
    auto prepared = PreparePackage(self->profile, source, policy);
    return InspectPrepared(prepared, configuration);
  });
}

Task<void> PluginManager::InstallPackage(File source, PackageApproval approval, InstallOptions options) {
  return RunManagement<void>(impl_, [source = std::move(source), approval = std::move(approval),
                                    options = std::move(options)](Impl& impl) mutable -> Task<void> {
    auto policy = impl.GetVerifier();
    co_await RunTransport([self = impl.shared_from_this(), source = std::move(source), approval = std::move(approval),
                           options = std::move(options), policy = std::move(policy)](std::stop_token) mutable {
      auto prepared = PreparePackage(self->profile, source, policy, &approval);
      self->Install(prepared, std::move(options));
    });
  });
}
#endif

InstallResult PluginManager::Impl::Install(PreparedPackage& prepared, ApprovedOptions options, PluginOrigin origin,
                                          std::span<const ExecutionMode> modes) {
  RequireAccepted(prepared);
  auto& package = prepared.package;
  // A directory sync without a verifier defers staging and validation until the payload changes.
  if (prepared.staging) CheckResources(package);
#if !HPK_PLATFORM_IOS
  package.module_file.reset();
#endif
  std::lock_guard lock(mutex);
  if (closed) throw Error(ErrorCode::Closed, "The plugin manager is closed");
  RequireIdle(package.info.id);
  PruneExitedWorkers();
  const auto& installed = profile_state.plugins;
  const auto current = installed.find(package.info.id);
  // Matching bytes alone never transfer ownership between the host and a user installation.
  if (current != installed.end() && current->second.origin != origin) {
    if (origin == PluginOrigin::User) throw Error(ErrorCode::BundledPlugin, "The host manages this plugin");
    throw Error(ErrorCode::AlreadyInstalled, "A user installation owns this plugin ID");
  }
  // Only consider fallbacks explicitly approved by the host, before running any plugin code.
  if (modes.empty()) {
    ValidatePackage(package.info, options);
  } else {
    for (const auto mode : modes) {
      options.mode = mode;
      try {
        ValidatePackage(package.info, options);
        break;
      } catch (const Error& error) {
        if (mode == modes.back() ||
            (error.Code() != ErrorCode::UnsupportedMode && error.Code() != ErrorCode::ContractMismatch)) throw;
      }
    }
  }
#if HPK_PLATFORM_IOS
  ValidateSystemFactories(package);
#else
  if (origin == PluginOrigin::Bundled && options.mode == ExecutionMode::InProcess &&
      InProcessVersionRequiresRestart(profile, package.info.id, package.info.digest)) {
    // The host supplies the current distribution again on startup. Only ordinary upgrades stage a replacement.
    return InstallResult::RestartRequired;
  }
#endif
  const bool changed = current != installed.end() &&
      (current->second.info.digest != package.info.digest || current->second.approval.mode != options.mode ||
       current->second.approval.services != options.services);
  if (changed && origin == PluginOrigin::User) {
    throw Error(ErrorCode::AlreadyInstalled, "The installed package has a different digest or approval");
  }
  if (current != installed.end()) {
#if HPK_PLATFORM_IOS
    if (current->second.system_extension != package.system_extension) {
      throw Error(ErrorCode::AlreadyInstalled, "The installed plugin belongs to a different system extension");
    }
    return InstallResult::Unchanged;
#else
    const auto& id = package.info.id;
    if (!changed) {
      try {
        if (ReadPackage(PackageDirectory(package.info.digest)).info.digest == package.info.digest) {
          return InstallResult::Unchanged;
        }
      } catch (const Error&) {
        // Reinstall the approved bytes if the stored copy is unreadable.
      }
    }
    // A handle may already refer to this generation even before its first call starts the worker.
    if (workers.contains(id) || local_plugins.contains(id) || admissions.contains(id) ||
        retired_workers.contains(package.info.digest) || retired_workers.contains(current->second.info.digest)) {
      throw Error(ErrorCode::Busy, "Sync before creating handles or disable the plugin before replacing its package");
    }
#endif
  }

#if !HPK_PLATFORM_IOS
  if (!prepared.staging) {
    // StorePackage moves its input into the profile. Keep the host's distribution directory intact.
    prepared.staging = std::make_unique<PackageStaging>(profile, "incoming-");
    package = StagePackage(package, prepared.staging->Path());
    CheckResources(package);
    package.module_file.reset();
  }
#endif
  StorePackage(package);
  const auto identity = Identity(package.info);
  auto candidate = profile_state;
  const auto id = package.info.id;
  if (current == installed.end()) {
    auto retained = candidate.retained_data.extract(id);
    auto data = retained.empty() ? DefaultDataName(id) : std::move(retained.mapped().directory);
#if HPK_PLATFORM_IOS
    if (retained.empty()) data += "." + NewToken();
#endif
    auto overrides = retained.empty() ? SavedSettings{} :
        RetainOverrides(package.info.settings_schema, retained.mapped().overrides);
    if (retained.empty() && candidate.discarded_data.contains(data)) {
      // A previous delete can still be awaiting cleanup. A new installation gets fresh data.
      data += "." + NewToken();
    }
    Installed entry{std::move(package.info), std::move(package.manifest), true, std::move(options),
                    std::move(data), NewToken(), std::move(overrides)
#if HPK_PLATFORM_IOS
                    , std::move(package.system_extension), std::move(package.snapshot_digest)
#endif
    };
    entry.origin = origin;
    candidate.plugins.emplace(id, std::move(entry));
  } else if (changed) {
    // Keep the data directory in place. The next activation runs OnActivate and any plugin data migration.
    auto& entry = candidate.plugins.at(id);
    entry.info = std::move(package.info);
    entry.manifest = std::move(package.manifest);
    entry.approval = std::move(options);
    entry.overrides = RetainOverrides(entry.info.settings_schema, entry.overrides);
    entry.settings_revision = NewToken();
  } else {
    return InstallResult::Unchanged;
  }
  Commit(std::move(candidate));
  events->CatalogChanged(identity, changed ? PluginCatalogChange::Upgraded : PluginCatalogChange::Installed);
  CleanupFilesAfterCommit();
  return changed ? InstallResult::Updated : InstallResult::Installed;
}

void PluginManager::Impl::ValidatePackage(const PackageInfo& info, ApprovedOptions& options) const {
  if (std::ranges::find(info.execution_modes, options.mode) == info.execution_modes.end() ||
      (options.mode == ExecutionMode::WorkerProcess && !runtime)) {
    throw Error(ErrorCode::UnsupportedMode, "The package or host cannot use the selected execution mode");
  }
  for (const auto& extension : info.extensions) {
    (void)RequirePackagePoint(extension.Point(), options.mode);
  }
  if ((options.mode == ExecutionMode::InProcess
#if defined(__ANDROID__)
       || options.mode == ExecutionMode::WorkerProcess
#endif
      ) && info.cpp_abi != CppAbi) {
    throw Error(ErrorCode::ContractMismatch, "The package requires a different in-process SDK or C++ ABI");
  }
  std::ranges::sort(options.services);
  if (options.services.size() > 64 || std::ranges::adjacent_find(options.services) != options.services.end() ||
      !std::ranges::all_of(options.services, [](const auto& service) { return IsId(service); })) {
    throw Error(ErrorCode::InvalidArgument, "Invalid approved service list");
  }
  for (const auto& service : options.services) {
    const auto found = services.find(service);
    if (found == services.end() || (options.mode == ExecutionMode::WorkerProcess && !found->second.dispatch)) {
      throw Error(ErrorCode::InvalidArgument, "The approved service is unavailable in the selected mode: " + service);
    }
  }
}

void PluginManager::Impl::StorePackage(const Package& package) try {
  const auto destination = PackageDirectory(package.info.digest);
  RequireManagedDirectory(destination.parent_path());
  RequireManagedDirectory(destination);
#if !HPK_PLATFORM_IOS
  try {
    if (ReadPackage(destination).info.digest == package.info.digest) return;
  } catch (const Error&) {
    // Restore the approved bytes if a previous write left an incomplete snapshot.
  }
  if (IsInProcessModuleMapped(destination / ModuleName)) {
    throw Error(ErrorCode::Busy, "Restart the host before replacing a mapped plugin library");
  }
  fs::create_directories(destination.parent_path());
  // Recheck the private payload after the verifier, then publish it without a second copy.
  if (ReadPackage(package.directory).info.digest != package.info.digest) {
    throw Error(ErrorCode::ApprovalMismatch, "The prepared payload changed before installation");
  }
#else
  fs::create_directories(destination.parent_path());
#endif
  if (package_readers.contains(package.info.digest)) {
    throw Error(ErrorCode::Busy, "Cannot replace a package snapshot while its resources are being read");
  }
  fs::remove_all(destination);
  fs::rename(package.directory, destination);
} catch (const fs::filesystem_error& error) {
  throw Error(ErrorCode::Io, "Cannot store plugin package: " + std::string(error.what()));
}

#if !HPK_PLATFORM_IOS
Package PluginManager::Impl::VerifyPackage(std::string_view digest) const {
  try {
    const auto directory = PackageDirectory(digest);
    RequireManagedDirectory(directory.parent_path());
    RequireManagedDirectory(directory);
    auto package = ReadPackage(directory);
    if (package.info.digest == digest) return package;
  } catch (const Error& error) {
    throw Error(ErrorCode::PackageChanged, "Cannot verify the installed package: " + std::string(error.what()));
  } catch (const fs::filesystem_error& error) {
    throw Error(ErrorCode::PackageChanged, "Cannot verify the installed package: " + std::string(error.what()));
  }
  throw Error(ErrorCode::PackageChanged, "The installed package differs from the approved package");
}
#endif

std::vector<std::shared_ptr<Worker>> PluginManager::Impl::ActiveAndRetiredWorkers(std::string_view id) const {
  std::vector<std::shared_ptr<Worker>> result;
  if (const auto active = workers.find(id); active != workers.end()) result.push_back(active->second);
  for (const auto& [digest, retired] : retired_workers) {
    if (retired.id == id) result.push_back(retired.worker);
  }
  return result;
}

Task<void> PluginManager::Impl::RetirePlugin(const std::string& id, PluginStopReason reason) {
  if (const auto running = local_plugins.find(id); running != local_plugins.end()) {
    const auto local = running->second;
    BeginLocalShutdown(local, reason);
    co_await FinishLocalShutdown(local);
    local_plugins.erase(id);
  }

  std::vector<std::shared_ptr<Worker>> retiring;
  {
    std::lock_guard lock(mutex);
    if (const auto admission = admissions.find(id); admission != admissions.end()) {
      admission->second.request_stop();
      admissions.erase(admission);
    }
    retiring = ActiveAndRetiredWorkers(id);
    for (const auto& worker : retiring) worker->BeginShutdown(reason);
  }
  if (retiring.empty()) co_return;
  co_await RunTransport([retiring = std::move(retiring)](std::stop_token) {
    for (const auto& worker : retiring) {
      worker->Shutdown();
      worker->WaitForExit();
    }
  });
  std::lock_guard lock(mutex);
  workers.erase(id);
  std::erase_if(retired_workers, [&](const auto& entry) { return entry.second.id == id; });
}

#if HPK_PLATFORM_IOS
Task<UpgradeStatus> PluginManager::UpgradePackage(SystemExtensionCandidate source, UpgradeApproval approval) {
  return RunManagement<UpgradeStatus>(impl_, [source = std::move(source), approval = std::move(approval)]
                                       (Impl& impl) mutable {
    return impl.Upgrade(std::move(source), std::move(approval));
  });
}

Task<UpgradeStatus> PluginManager::Impl::Upgrade(SystemExtensionCandidate source, UpgradeApproval approval) {
  auto policy = GetVerifier();
  auto prepared = co_await RunTransport([self = shared_from_this(), source = std::move(source),
                                        policy = std::move(policy), approved = approval.replacement](std::stop_token stop) {
    return ValidateReplacement(PreparePackage(self->profile, source, policy, stop, &approved));
  });
  RequireAccepted(prepared);
  const auto id = prepared.package.info.id;
  const auto identity = Identity(prepared.package.info);
  std::optional<Change> change;
  std::optional<Installed> replacement;
  PluginStartup startup;
  std::vector<RegisteredService> granted;
  {
    std::lock_guard lock(mutex);
    const auto& current = RequireInstalled(id);
    if (current.info.digest != approval.expected_digest || current.system_extension != prepared.package.system_extension) {
      throw Error(ErrorCode::ApprovalMismatch, "The installed release or system extension identity changed");
    }
    if (current.info.digest == prepared.approval.digest) {
      throw Error(ErrorCode::InvalidArgument, "An upgrade requires a different system extension release");
    }
    change.emplace(*this, id);
    ApprovedOptions options{ExecutionMode::WorkerProcess, std::move(approval.services)};
    ValidatePackage(prepared.package.info, options);
    ValidateSystemFactories(prepared.package);
    replacement.emplace(Installed{prepared.package.info, prepared.package.manifest, current.enabled, std::move(options),
                                   current.data, NewToken(), RetainOverrides(prepared.package.info.settings_schema,
                                   current.overrides), current.system_extension, prepared.package.snapshot_digest});
    startup = Startup(*replacement);
    startup.settings = EncodeEffectiveSettings(*replacement);
    granted = ApprovedServices(*replacement);
  }

  auto stage = PluginFailureStage::RetirePrevious;
  std::shared_ptr<PluginRun> run;
  std::shared_ptr<Worker> worker;
  std::exception_ptr failure;
  try {
    co_await RetirePlugin(id, PluginStopReason::Upgrading);
    if (replacement->enabled) {
      stage = PluginFailureStage::StartWorker;
      run = events->Start(identity, replacement->settings_revision, true);
      worker = co_await RunTransport([system = replacement->system_extension, granted = std::move(granted),
                                      callbacks = callbacks, startup = std::move(startup), run](std::stop_token stop) mutable {
        return std::make_shared<Worker>(system, std::move(granted), std::move(callbacks), std::move(startup), run,
                                        std::chrono::steady_clock::now() + DefaultTimeout, stop);
      });
      stage = PluginFailureStage::ValidateFactories;
      co_await RunTransport([worker](std::stop_token stop) { worker->ValidateFactories(stop); });
      if (!worker->Connected()) throw Error(ErrorCode::WorkerExited, "The system extension exited during validation");
    }
    stage = PluginFailureStage::Commit;
    std::lock_guard lock(mutex);
    (void)RequireInstalled(id);
    StorePackage(prepared.package);
    auto next = profile_state;
    next.plugins.at(id) = std::move(*replacement);
    if (worker) workers.emplace(id, worker);
    Commit(std::move(next));
    CleanupFilesAfterCommit();
    change->ReleaseLocked();
    events->CatalogChanged(identity, PluginCatalogChange::Upgraded, run);
  } catch (...) {
    failure = std::current_exception();
  }
  if (!failure) co_return UpgradeStatus::Applied;

  if (worker) co_await RunTransport([worker](std::stop_token) { worker->Shutdown(); });
  {
    std::lock_guard lock(mutex);
    if (const auto running = workers.find(id); running != workers.end() && running->second == worker) workers.erase(running);
    CleanupFilesAfterCommit();
    change->ReleaseLocked();
    events->UpgradeFailed(identity, stage, failure, run);
  }
  std::rethrow_exception(failure);
}
#else
Task<UpgradeStatus> PluginManager::UpgradePackage(File source, UpgradeApproval approval) {
  return RunManagement<UpgradeStatus>(impl_, [source = std::move(source), approval = std::move(approval)]
                                       (Impl& impl) mutable {
    return impl.Upgrade(std::move(source), std::move(approval));
  });
}

Task<UpgradeStatus> PluginManager::Impl::Upgrade(File source, UpgradeApproval approval) {
  auto policy = GetVerifier();
  auto prepared = co_await RunTransport([self = shared_from_this(), source = std::move(source),
                                        policy = std::move(policy), approved = approval.replacement](std::stop_token) {
    return ValidateReplacement(PreparePackage(self->profile, source, policy, &approved));
  });
  auto id = prepared.package.info.id;
  co_return co_await ApplyUpgrade(std::move(id), std::move(prepared), std::move(approval));
}

Task<UpgradeStatus> PluginManager::Impl::ApplyUpgrade(std::string id, std::optional<PreparedPackage> source,
                                                     UpgradeApproval approval) {
  std::optional<Change> change;
  std::optional<Installed> replacement;
  std::optional<PluginIdentity> identity;
  auto stage = PluginFailureStage::VerifyPackage;
  std::string current_data;
  std::string candidate_data;
  std::optional<std::string> bundle_digest;
  try {
    std::lock_guard lock(mutex);
    const auto& current = RequireInstalled(id);
    change.emplace(*this, id);
    PruneExitedWorkers();
    if (source) {
      auto& package = source->package;
      if (current.origin == PluginOrigin::Bundled) throw Error(ErrorCode::BundledPlugin, "The host manages this plugin");
      if (current.info.digest != approval.expected_digest) {
        throw Error(ErrorCode::ApprovalMismatch, "The installed or replacement package digest changed");
      }
      if (const auto existing = profile_state.upgrades.find(id); existing != profile_state.upgrades.end()) {
        throw Error(ErrorCode::Busy, existing->second.applying
            ? "Reopen the profile to recover the interrupted upgrade"
            : "This plugin already has an approved upgrade");
      }
      InstallOptions options{current.approval.mode, std::move(approval.services)};
      ValidatePackage(package.info, options);
      if (retired_workers.contains(package.info.digest)) {
        throw Error(ErrorCode::Busy, "A previous candidate worker is still retiring");
      }
      identity = Identity(package.info);
      RequireAccepted(*source);
      if (current.info.digest == package.info.digest) {
        if (options.services != current.approval.services) {
          throw Error(ErrorCode::InvalidArgument, "An unchanged package cannot replace its service grants");
        }
        change->ReleaseLocked();
        co_return UpgradeStatus::Applied;
      }
      stage = PluginFailureStage::StagePackage;
      package.module_file.reset();
      StorePackage(package);
      bundle_digest = source->approval.bundle_digest;
      replacement.emplace(Installed{std::move(package.info), std::move(package.manifest), current.enabled,
                                     std::move(options), current.data, {}, {}});
    } else {
      const auto found = profile_state.upgrades.find(id);
      if (found == profile_state.upgrades.end() || found->second.process == HostProcessToken() || found->second.applying) {
        throw Error(ErrorCode::Busy, "This pending upgrade is not ready to apply");
      }
      replacement.emplace(found->second.target);
      bundle_digest = found->second.bundle_digest;
      identity = Identity(replacement->info);
    }

    current_data = current.data;
    if (source) replacement->data = DefaultDataName(id) + "." + NewToken();
    candidate_data = replacement->data;
    replacement->enabled = current.enabled;
    // Apply the candidate schema to the latest committed edit, including saves made after staging a restart upgrade.
    replacement->overrides = RetainOverrides(replacement->info.settings_schema, current.overrides);
    replacement->settings_revision = NewToken();
    auto next = profile_state;
    stage = PluginFailureStage::Commit;
    if (source && current.approval.mode == ExecutionMode::InProcess &&
        InProcessVersionRequiresRestart(profile, id, replacement->info.digest)) {
      // Retain the exact archive used for approval until the restarted host reapplies its current policy.
      if (source->bundle) {
        const auto destination = PendingBundle(*bundle_digest);
        RequireManagedDirectory(destination.parent_path());
        fs::create_directories(destination.parent_path());
        fs::rename(NativePath(source->bundle->file), destination);
      }
      next.upgrades.emplace(id, PendingUpgrade{std::move(*replacement), current.info.digest,
                                              HostProcessToken(), false, bundle_digest});
      Commit(std::move(next));
      change->ReleaseLocked();
      events->CatalogChanged(*identity, PluginCatalogChange::UpgradePending);
      co_return UpgradeStatus::RestartRequired;
    }

    // Publish the validation record before starting the candidate so a fresh host can recover the old snapshot.
    next.upgrades.insert_or_assign(id, PendingUpgrade{*replacement, current.info.digest, HostProcessToken(), true,
                                                    source ? std::nullopt : bundle_digest});
    Commit(std::move(next));
  } catch (...) {
    if (identity) {
      std::lock_guard lock(mutex);
      change->ReleaseLocked();
      CleanupFilesAfterCommit();
      events->UpgradeFailed(*identity, stage, std::current_exception());
    }
    throw;
  }

  std::shared_ptr<Worker> worker;
  std::shared_ptr<LocalPlugin> local;
  std::shared_ptr<PluginRun> run;
  std::exception_ptr failure;
  try {
    stage = PluginFailureStage::VerifyPackage;
    std::vector<RegisteredService> granted;
    PluginStartup startup;
    {
      std::lock_guard lock(mutex);
      ValidatePackage(replacement->info, replacement->approval);
      if (replacement->enabled) {
        startup = Startup(*replacement);
        startup.settings = EncodeEffectiveSettings(*replacement);
      }
      if (replacement->approval.mode == ExecutionMode::WorkerProcess) granted = ApprovedServices(*replacement);
    }
    auto policy = source ? nullptr : GetVerifier();
    auto package = co_await RunTransport([self = shared_from_this(), digest = replacement->info.digest,
                                          bundle_digest, pending = !source, policy = std::move(policy)](std::stop_token) {
      if (pending) {
        const auto path = bundle_digest ? self->PendingBundle(*bundle_digest) : self->PackageDirectory(digest);
        const PackageApproval approved{digest, bundle_digest};
        auto prepared = PreparePackage(self->profile, File(PathText(path)), policy, &approved);
        RequireAccepted(prepared);
        CheckResources(prepared.package);
      }
      return self->VerifyPackage(digest);
    });
    stage = PluginFailureStage::RetirePrevious;
    co_await RetirePlugin(id, PluginStopReason::Upgrading);
    stage = PluginFailureStage::PrepareData;
    co_await RunTransport([source_data = DataDirectory(current_data), target_data = DataDirectory(candidate_data)]
                          (std::stop_token) {
      RequireManagedDirectory(target_data.parent_path());
      fs::create_directories(target_data.parent_path());
      CopyPluginData(source_data, target_data);
    });
    if (replacement->enabled && replacement->approval.mode == ExecutionMode::WorkerProcess) {
      stage = PluginFailureStage::StartWorker;
      run = events->Start(*identity, replacement->settings_revision, true);
      worker = MakeWorker(package, std::move(granted), std::move(startup), run);
      stage = PluginFailureStage::ValidateFactories;
      co_await RunTransport([worker](std::stop_token stop) { worker->ValidateFactories(stop); });
      if (!worker->Connected()) throw Error(ErrorCode::WorkerExited, "The candidate worker exited during validation");
    } else if (replacement->enabled) {
      stage = PluginFailureStage::ValidateFactories;
      run = events->Start(*identity, replacement->settings_revision, true);
      local = MakeLocal(*replacement, std::move(startup), run);
      ValidateLocalPlugin(local);
    }

    stage = PluginFailureStage::Commit;
    std::lock_guard lock(mutex);
    (void)RequireInstalled(id);
    auto next = profile_state;
    next.plugins.at(id) = std::move(*replacement);
    next.upgrades.erase(id);
    next.discarded_data.insert(current_data);
    if (worker) workers.emplace(id, worker);
    if (local) local_plugins.emplace(id, local);
    Commit(std::move(next));
    CleanupFilesAfterCommit();
    // Queries exclude the package while an exclusive change is in progress.
    change->ReleaseLocked();
    events->CatalogChanged(*identity, PluginCatalogChange::Upgraded, run);
  } catch (const fs::filesystem_error& error) {
    failure = std::make_exception_ptr(Error(ErrorCode::Io, error.what()));
  } catch (...) {
    failure = std::current_exception();
  }
  if (!failure) co_return UpgradeStatus::Applied;

  if (worker) {
    try {
      co_await RunTransport([worker](std::stop_token) {
        worker->Shutdown();
        worker->WaitForExit();
      });
    } catch (...) {
      std::lock_guard lock(mutex);
      const auto& pending = profile_state.upgrades.at(id);
      // Retain files while an unconfirmed worker exit can still leave them open.
      retired_workers.emplace(pending.target.info.digest, RetiredWorker{id, worker, candidate_data});
    }
  }
  if (local) {
    BeginLocalShutdown(local, PluginStopReason::Upgrading);
    co_await FinishLocalShutdown(local);
    local_plugins.erase(id);
  }
  {
    std::lock_guard lock(mutex);
    if (worker) {
      if (const auto running = workers.find(id); running != workers.end() && running->second == worker) {
        workers.erase(running);
      }
    }
    auto next = profile_state;
    next.upgrades.erase(id);
    next.discarded_data.insert(candidate_data);
    try {
      Commit(std::move(next));
    } catch (...) {
      change->ReleaseLocked();
      events->UpgradeFailed(*identity, PluginFailureStage::Commit, std::current_exception(), run);
      throw;
    }
    CleanupFilesAfterCommit();
    change->ReleaseLocked();
    events->UpgradeFailed(*identity, stage, failure, run);
  }
  std::rethrow_exception(failure);
}
#endif

Task<UninstallStatus> PluginManager::UninstallPackage(std::string_view id, std::string_view expected_digest,
                                                      PluginDataPolicy data) {
  return RunManagement<UninstallStatus>(impl_, [id = std::string(id), digest = std::string(expected_digest), data]
                                         (Impl& impl) mutable {
    return impl.Uninstall(std::move(id), std::move(digest), data);
  });
}

Task<UninstallStatus> PluginManager::Impl::Uninstall(std::string id, std::string expected_digest,
                                                    PluginDataPolicy data, PluginOrigin origin) {
  if (data != PluginDataPolicy::Keep && data != PluginDataPolicy::Delete) {
    throw Error(ErrorCode::InvalidArgument, "Invalid plugin data policy");
  }
  std::optional<Change> change;
  {
    std::lock_guard lock(mutex);
    const auto& current = RequireInstalled(id);
    if (current.origin != origin) {
      if (origin == PluginOrigin::User) throw Error(ErrorCode::BundledPlugin, "The host manages this plugin");
      throw Error(ErrorCode::InvalidArgument, "The plugin is a user installation");
    }
    if (current.info.digest != expected_digest) throw Error(ErrorCode::ApprovalMismatch, "The installed digest changed");
    change.emplace(*this, id);
  }
  co_await RetirePlugin(id, PluginStopReason::Uninstalled);
  std::lock_guard lock(mutex);
  (void)RequireInstalled(id);
  auto next = profile_state;
  auto current = next.plugins.extract(id);
  const auto identity = Identity(current.mapped().info);
  const auto pending = next.upgrades.extract(id);
  const auto package_path = PackageDirectory(current.mapped().info.digest);
  const auto data_path = DataDirectory(current.mapped().data);
  fs::path pending_package;
  fs::path pending_data;
  if (!pending.empty()) pending_package = PackageDirectory(pending.mapped().target.info.digest);
  if (!pending.empty() && pending.mapped().applying) {
    next.discarded_data.insert(pending.mapped().target.data);
    pending_data = DataDirectory(pending.mapped().target.data);
  }
  if (data == PluginDataPolicy::Keep) {
    next.retained_data.emplace(id, RetainedData{std::move(current.mapped().data), std::move(current.mapped().overrides)});
  } else {
    next.discarded_data.insert(current.mapped().data);
  }
  Commit(std::move(next));
  change->ReleaseLocked();
  events->CatalogChanged(identity, PluginCatalogChange::Uninstalled);
  CleanupFilesAfterCommit();
  std::error_code error;
  const auto remains = [&](const fs::path& path) {
    const auto status = fs::symlink_status(path, error);
    return status.type() != fs::file_type::not_found;
  };
  const auto cleanup_pending = remains(package_path) || (!pending_package.empty() && remains(pending_package)) ||
      (!pending_data.empty() && remains(pending_data)) || (data == PluginDataPolicy::Delete && remains(data_path));
  co_return cleanup_pending ? UninstallStatus::CleanupPending : UninstallStatus::Removed;
}

Task<std::vector<PendingChangeResult>> PluginManager::ApplyPendingChanges() {
  return RunManagement<std::vector<PendingChangeResult>>(impl_, [](Impl& impl) { return impl.ApplyPending(); });
}

Task<std::vector<PendingChangeResult>> PluginManager::Impl::ApplyPending() {
#if HPK_PLATFORM_IOS
  // App Extension upgrades commit when the available system release is approved.
  co_return std::vector<PendingChangeResult>{};
#else
  std::vector<std::string> pending;
  {
    std::lock_guard lock(mutex);
    if (closed) throw Error(ErrorCode::Closed, "The plugin manager is closed");
    for (const auto& [id, upgrade] : profile_state.upgrades) {
      if (!upgrade.applying && upgrade.process != HostProcessToken()) pending.push_back(id);
    }
  }

  std::vector<PendingChangeResult> results;
  for (const auto& id : pending) {
    PendingChangeResult result{id, std::nullopt, {}, false};
    try {
      co_await ApplyUpgrade(id, std::nullopt);
    } catch (const Error& error) {
      result.error = error.Code();
      result.message = error.what();
    } catch (const std::exception& error) {
      result.error = ErrorCode::Io;
      result.message = error.what();
    }
    if (result.error) {
      std::lock_guard lock(mutex);
      const auto& installed = profile_state.plugins;
      if (const auto current = installed.find(id); current != installed.end()) {
        result.restart_required = InProcessVersionRequiresRestart(profile, id, current->second.info.digest);
      }
    }
    results.push_back(std::move(result));
  }
  co_return results;
#endif
}

#if !HPK_PLATFORM_IOS
Task<BundledStatus> PluginManager::SyncBundledPackage(File source, PackageApproval approval, InstallOptions options) {
  return RunManagement<BundledStatus>(impl_, [source = std::move(source), approval = std::move(approval),
                                              options = std::move(options)](Impl& impl) mutable {
    return RunTransport([self = impl.shared_from_this(), source = std::move(source), approval = std::move(approval),
                         options = std::move(options), policy = impl.GetVerifier()](std::stop_token) mutable {
      auto prepared = PreparePackage(self->profile, source, policy, &approval);
      return self->Install(prepared, std::move(options), PluginOrigin::Bundled);
    });
  });
}

Task<std::vector<BundledResult>> PluginManager::SyncBundledPackages(File directory, BundledOptions options) {
  return RunManagement<std::vector<BundledResult>>(impl_, [directory = std::move(directory),
                                                           options = std::move(options)](Impl& impl) mutable {
    return RunTransport([self = impl.shared_from_this(), directory = std::move(directory),
                         modes = std::move(options.modes), policy = impl.GetVerifier()](std::stop_token) {
      if (modes.empty() || modes.size() > 2 || (modes.size() == 2 && modes.front() == modes.back()) ||
          std::ranges::any_of(modes, [](auto mode) {
            return mode != ExecutionMode::InProcess && mode != ExecutionMode::WorkerProcess;
          })) {
        throw Error(ErrorCode::InvalidArgument, "Expected distinct bundled execution modes in preference order");
      }
      // Finish enumeration before changing the catalog. Never infer removal from a missing directory.
      std::vector<fs::path> paths;
      try {
        const auto root = NativePath(directory);
        RequireManagedDirectory(root);
        for (const auto& entry : fs::directory_iterator(root)) {
          if (fs::is_directory(entry.symlink_status())) paths.push_back(entry.path());
        }
      } catch (const fs::filesystem_error& error) {
        throw Error(ErrorCode::Io, "Cannot enumerate bundled plugins: " + std::string(error.what()));
      }
      std::ranges::sort(paths);
      std::vector<BundledResult> results;
      for (const auto& path : paths) {
        BundledResult result{PathText(path.filename()), BundledStatus::Failed, {}, {}};
        try {
          RequireManagedDirectory(path, ErrorCode::InvalidPackage);
          if (fs::symlink_status(path / "plugin.json").type() == fs::file_type::not_found) continue;
          // Without a verifier, defer the private copy until a snapshot needs to be installed or repaired.
          auto prepared = policy ? PreparePackage(self->profile, File(PathText(path)), policy)
                                 : PreparedPackage{nullptr, {}, ReadPackage(path), {}, {}};
          if (prepared.package.info.id != result.plugin_id) {
            throw Error(ErrorCode::InvalidPackage, "The bundled directory name must match the manifest ID");
          }
          result.status = self->Install(prepared, {}, PluginOrigin::Bundled, modes);
        } catch (const Error& error) {
          if (error.Code() == ErrorCode::Closed) throw;
          result.error = error.Code();
          result.message = error.what();
        } catch (const fs::filesystem_error& error) {
          result.error = ErrorCode::Io;
          result.message = error.what();
        }
        results.push_back(std::move(result));
      }
      return results;
    });
  });
}

Task<UninstallStatus> PluginManager::RemoveBundledPackage(std::string_view id, std::string_view expected_digest) {
  return RunManagement<UninstallStatus>(impl_, [id = std::string(id), digest = std::string(expected_digest)]
                                       (Impl& impl) mutable {
    return impl.Uninstall(std::move(id), std::move(digest), PluginDataPolicy::Keep, PluginOrigin::Bundled);
  });
}
#endif

Task<void> PluginManager::SetEnabled(std::string_view id, bool enabled) {
  return RunManagement<void>(impl_, [id = std::string(id), enabled](Impl& impl) mutable {
    return impl.SetEnabled(std::move(id), enabled);
  });
}

Task<void> PluginManager::Impl::SetEnabled(std::string id, bool enabled) {
  ExecutionMode mode;
  std::optional<Change> change;
  {
    std::lock_guard lock(mutex);
    mode = RequireInstalled(id).approval.mode;
    change.emplace(*this, id, false);
  }
  if (mode == ExecutionMode::InProcess) {
    co_await ChangeLocalEnabled(id, enabled);
  } else {
    co_await RunTransport([self = shared_from_this(), id, enabled](std::stop_token stop) {
      self->ChangeWorkerEnabled(id, enabled, stop);
    });
  }
}

Task<void> PluginManager::Impl::ChangeLocalEnabled(const std::string& id, bool enabled) {
  for (;;) {
    const auto running = local_plugins.find(id);
    const auto local = running == local_plugins.end() ? nullptr : running->second;
    {
      std::lock_guard lock(mutex);
      const auto& installed = RequireInstalled(id);
      if (!enabled || installed.enabled || !local) {
        if (installed.enabled != enabled) {
          const auto package = Identity(installed.info);
          CommitEnabled(id, enabled);
          events->CatalogChanged(package, enabled ? PluginCatalogChange::Enabled : PluginCatalogChange::Disabled);
        }
        if (enabled || !local) co_return;
      }
    }
    // Commit the disabled state and close admission on the application thread before yielding to another caller.
    if (!enabled) BeginLocalShutdown(local, PluginStopReason::Disabled);
    co_await FinishLocalShutdown(local);
    if (const auto current = local_plugins.find(id); current != local_plugins.end() && current->second == local) {
      local_plugins.erase(current);
    }
    if (!enabled) co_return;
    // Recheck the catalog after waiting in case another caller has already changed the activation.
  }
}

void PluginManager::Impl::ChangeWorkerEnabled(const std::string& id, bool enabled, std::stop_token stop) {
  std::shared_ptr<Worker> worker;
  {
    std::lock_guard lock(mutex);
    if (stop.stop_requested()) return;
    const auto& installed = RequireInstalled(id);
    std::optional<PluginIdentity> package;
    if (installed.enabled != enabled) {
      package = Identity(installed.info);
      CommitEnabled(id, enabled);
    }
    if (!enabled) {
      if (const auto admission = admissions.find(id); admission != admissions.end()) {
        admission->second.request_stop();
        admissions.erase(admission);
      }
      if (const auto running = workers.find(id); running != workers.end()) worker = running->second;
    }
    if (package) events->CatalogChanged(*package, enabled ? PluginCatalogChange::Enabled : PluginCatalogChange::Disabled);
    if (worker) worker->BeginShutdown(PluginStopReason::Disabled);
  }
  if (!worker) return;
  worker->Shutdown();
  worker->WaitForExit();
  std::lock_guard lock(mutex);
  const auto running = workers.find(id);
  if (running != workers.end() && running->second == worker) workers.erase(running);
}

std::vector<PluginInfo> PluginManager::ListPlugins() const {
  // Read the snapshot without entering the worker's request queue, including during a host callback.
  std::lock_guard lock(impl_->mutex);
  std::vector<PluginInfo> result;
  for (const auto& [id, plugin] : impl_->profile_state.plugins) result.push_back(impl_->DescribePlugin(plugin));
  return result;
}

PluginInfo PluginManager::Impl::DescribePlugin(const Installed& plugin) const {
  const auto worker = workers.find(plugin.info.id);
  const auto upgrade = profile_state.upgrades.find(plugin.info.id);
  return {plugin.info, plugin.origin, plugin.enabled, plugin.approval.mode,
          worker == workers.end() ? std::nullopt : worker->second->ConnectedPid(),
          upgrade == profile_state.upgrades.end() ? std::nullopt : std::optional(upgrade->second.target.info)};
}

Task<PackageDisplayInfo> PluginManager::GetPackageDisplayInfo(std::string_view plugin_id,
                                                            ResourceConfiguration configuration) const {
  return RunTransport([self = impl_, id = std::string(plugin_id), configuration = std::move(configuration)]
                      (std::stop_token) {
    return self->ReadDisplay(id, configuration);
  });
}

PackageDisplayInfo PluginManager::Impl::ReadDisplay(const std::string& id, const ResourceConfiguration& configuration) {
  std::unique_lock lock(mutex);
  const auto& installed = RequireInstalled(id);
  const auto digest = installed.info.digest;
#if HPK_PLATFORM_IOS
  const auto snapshot = installed.snapshot_digest;
#else
  const auto& snapshot = digest;
#endif
  const auto reader = package_readers.insert(digest);
  lock.unlock();

  // The SDK can open files lazily. Keep the directory stable until every asset owns its contents.
  PackageDisplayInfo result;
  std::exception_ptr failure;
  try {
    const auto directory = PackageDirectory(digest);
    const auto info = ReadDisplayManifest(directory, digest, snapshot);
    result = ResolvePackageDisplayInfo(info, File(PathText(directory / "resources")), configuration);
  } catch (...) {
    failure = std::current_exception();
  }

  lock.lock();
  package_readers.erase(reader);
  const auto current = profile_state.plugins.find(id);
  if (current == profile_state.plugins.end() || current->second.info.digest != digest) {
    CleanupFilesAfterCommit();
    throw Error(ErrorCode::PackageChanged, "The installed package changed while reading its display information");
  }
  if (closed) throw Error(ErrorCode::Closed, "The plugin manager is closed");
  if (failure) std::rethrow_exception(failure);
  return result;
}

SettingsSnapshot PluginManager::GetSettings(std::string_view plugin_id, const Locale& locale) const {
  std::lock_guard lock(impl_->mutex);
  const auto& installed = impl_->RequireInstalled(plugin_id);
  const auto& schema = installed.info.settings_schema;
  const File resources(PathText(impl_->PackageDirectory(installed.info.digest) / "resources"));
  return {ResolveSettingsSchema(schema, resources, locale), EffectiveSettings(schema, installed.overrides),
          ExplicitOverrides(installed.overrides), installed.settings_revision,
          impl_->events->ActiveSettingsRevision(plugin_id, installed.info.digest)};
}

Task<void> PluginManager::SetSettingsAsync(std::string_view plugin_id, std::string_view expected_revision,
                                           SettingValues overrides) {
  return RunManagement<void>(impl_, [id = std::string(plugin_id), revision = std::string(expected_revision),
                                     overrides = std::move(overrides)](Impl& impl) mutable {
    return impl.SetSettings(std::move(id), std::move(revision), std::move(overrides));
  });
}

Task<void> PluginManager::Impl::SetSettings(std::string id, std::string expected_revision, SettingValues overrides) {
  auto save = [self = shared_from_this(), id = std::move(id), expected_revision = std::move(expected_revision),
               overrides = std::move(overrides)](std::stop_token) mutable {
    std::lock_guard lock(self->mutex);
    const auto& current = self->RequireInstalled(id);
    if (self->IsChangingPackage(id)) throw Error(ErrorCode::Busy, "The plugin is applying a package change");
    if (current.settings_revision != expected_revision) {
      throw Error(ErrorCode::SettingsChanged, "The plugin settings have changed since they were read");
    }
    auto validated = ValidateOverrides(current.info.settings_schema, std::move(overrides));
    if (validated == current.overrides) return;
    const auto identity = Identity(current.info);
    auto next = self->profile_state;
    auto& target = next.plugins.at(id);
    target.overrides = std::move(validated);
    target.settings_revision = NewToken();
    self->Commit(std::move(next));
    self->events->CatalogChanged(identity, PluginCatalogChange::SettingsChanged);
  };
  co_await RunTransport(std::move(save));
}

PluginEventSubscription PluginManager::SubscribeEvents(std::function<void(const PluginEvent&)> callback) {
  return PluginEventSubscription(impl_->events->Subscribe(std::move(callback)));
}

std::optional<PluginDiagnostics> PluginManager::Diagnostics(std::string_view plugin_id) const {
  std::lock_guard lock(impl_->mutex);
  if (impl_->closed) throw Error(ErrorCode::Closed, "The plugin manager is closed");
  const auto found = impl_->profile_state.plugins.find(plugin_id);
  if (found == impl_->profile_state.plugins.end()) return std::nullopt;
  const auto& installed = found->second;
  const bool restart_required = installed.approval.mode == ExecutionMode::InProcess &&
      InProcessVersionRequiresRestart(impl_->profile, plugin_id, installed.info.digest);
  return impl_->events->Snapshot(impl_->DescribePlugin(installed), restart_required);
}

std::vector<ExtensionInfo> PluginManager::List(std::string_view point, ContractInfo contract,
                                               std::optional<std::string_view> plugin_id) const {
  std::lock_guard lock(impl_->mutex);
  impl_->RequirePoint(point, contract);
  std::vector<ExtensionInfo> result;
  for (const auto& [id, plugin] : impl_->profile_state.plugins) {
    if ((plugin_id && id != *plugin_id) || !plugin.enabled || impl_->IsPluginBusy(id, plugin)) continue;
#if HPK_PLATFORM_IOS
    if (!IOSCandidateAvailable(plugin.system_extension)) continue;
#endif
    for (const auto& extension : plugin.info.extensions) {
      if (extension.Point() == point) result.push_back(extension);
    }
  }
  return result;
}

std::shared_ptr<ExtensionTarget> PluginManager::Create(std::string_view point, ContractInfo contract,
    std::string_view plugin_id, const ExtensionInfo* candidate, std::chrono::milliseconds timeout) {
  if (timeout <= std::chrono::milliseconds::zero() || timeout > std::chrono::hours(24)) {
    throw Error(ErrorCode::InvalidArgument, "Extension timeout must be between 1 ms and 24 hours");
  }
  std::lock_guard lock(impl_->mutex);
  if (impl_->closed) throw Error(ErrorCode::Closed, "The plugin manager is closed");
  const auto& registered = impl_->RequirePoint(point, contract);
  const auto& plugins = impl_->profile_state.plugins;
  const auto plugin = plugins.find(plugin_id);
  if (plugin == plugins.end()) throw Error(ErrorCode::NotFound, "The plugin is not installed");
  const auto& installed = plugin->second;
  // An ordinal only identifies the same factory within one approved package snapshot.
  if (candidate && candidate->digest_ != installed.info.digest) {
    throw Error(ErrorCode::PackageChanged, "Query the extension candidates again after a package change");
  }
  if (!installed.enabled) throw Error(ErrorCode::Disabled, "The plugin is disabled");
#if HPK_PLATFORM_IOS
  if (!IOSCandidateAvailable(installed.system_extension)) {
    throw Error(ErrorCode::Disabled, "The plugin is disabled in the iOS extension browser");
  }
#endif
  if (impl_->IsPluginBusy(plugin_id, installed)) {
    throw Error(ErrorCode::Busy, "The plugin has a pending version change, restart, or uninstall");
  }
  const auto& extensions = installed.info.extensions;
  if (candidate && candidate->Point() != point) {
    throw Error(ErrorCode::NotFound, "The candidate belongs to a different extension point");
  }
  const ExtensionInfo* selected = nullptr;
  for (const auto& extension : extensions) {
    if (extension.Point() != point || (candidate && extension.ordinal_ != candidate->ordinal_)) continue;
    if (selected) throw Error(ErrorCode::Ambiguous, "The plugin provides multiple factories at this extension point");
    selected = &extension;
    if (candidate) break;
  }
  if (!selected) throw Error(ErrorCode::NotFound, "The plugin has no such factory at this extension point");

  if (installed.approval.mode == ExecutionMode::WorkerProcess) {
    if (!registered.remote || !impl_->runtime) {
      throw Error(ErrorCode::UnsupportedMode, "The extension cannot use a worker");
    }
    const auto admission = impl_->admissions.try_emplace(plugin->first).first->second.get_token();
    return MakeWorkerExtension([impl = impl_, id = plugin->first, admission](Deadline deadline, std::stop_token stop) {
      return impl->StartWorker(id, admission, deadline, stop);
    }, timeout, admission, ExtensionPayload(point, selected->ordinal_), impl_->app_thread);
  }

#if HPK_PLATFORM_IOS
  throw Error(ErrorCode::UnsupportedMode, "iOS plugins run in their system App Extensions");
#else
  const auto running = impl_->local_plugins.find(plugin_id);
  auto local = running == impl_->local_plugins.end() ? impl_->MakeLocal(installed, impl_->Startup(installed))
                                                     : running->second;
  if (running == impl_->local_plugins.end()) impl_->local_plugins.emplace(plugin->first, local);
  return MakeLocalExtension(std::move(local), std::string(point), selected->ordinal_, timeout);
#endif
}

PluginStartup PluginManager::Impl::Startup(const Installed& installed) const {
  const auto& info = installed.info;
#if HPK_PLATFORM_IOS
  const auto key = system_data_key + "-" + Sha256(AsBytes(installed.data));
  PluginStartup startup{{info.id, info.version, info.digest}, {}, key, {}, {}};
#else
  const auto directory = PackageDirectory(info.digest);
  const auto data = DataDirectory(installed.data);
  PluginStartup startup{{info.id, info.version, info.digest}, PathText(directory), PathText(data), {}, {}};
#endif
  startup.extensions.reserve(info.extensions.size());
  for (const auto& extension : info.extensions) {
    // The manifest selects the factory slot. The host supplies the contract the library must implement.
    const auto& contract = RequirePackagePoint(extension.Point(), installed.approval.mode);
    startup.extensions.push_back({extension.Point(), extension.ordinal_, contract.id, contract.version,
                                  contract.fingerprint});
  }
  return startup;
}

#if !HPK_PLATFORM_IOS
std::shared_ptr<LocalPlugin> PluginManager::Impl::MakeLocal(const Installed& installed, PluginStartup startup,
                                                           std::shared_ptr<PluginRun> run) {
  LocalStarter start;
  if (!run) {
    start = [manager = weak_from_this()](PluginStartup& current_startup) {
      const auto impl = manager.lock();
      if (!impl) throw Error(ErrorCode::Closed, "The plugin manager is closed");
      std::lock_guard lock(impl->mutex);
      const auto& current = impl->RequireInstalled(current_startup.identity.id);
      if (!current.enabled || current.info.digest != current_startup.identity.digest) {
        throw Error(ErrorCode::Closed, "The plugin generation is closed");
      }
      // Native handles can activate during creation. Generated handles activate on first use.
      // Both must see the settings committed at activation time.
      current_startup.settings = EncodeEffectiveSettings(current);
      return impl->events->Start(current_startup.identity, current.settings_revision);
    };
  }
  auto load = [manager = weak_from_this(), id = installed.info.id, digest = installed.info.digest,
               cpp_abi = installed.info.cpp_abi]() -> const hpk_plugin_v1& {
    const auto impl = manager.lock();
    if (!impl) throw Error(ErrorCode::Closed, "The plugin manager is closed");
    if (cpp_abi != CppAbi) {
      throw Error(ErrorCode::ContractMismatch, "The package requires a different in-process SDK or C++ ABI");
    }
    auto package = impl->VerifyPackage(digest);
    const auto module = impl->PackageDirectory(digest) / ModuleName;
    const auto* binding = &LoadInProcessModule(module, std::move(package.module_file), impl->profile, id, digest);
    const auto* runtime = RuntimeIdentity();
    if (!runtime || !binding->cpp_abi || cpp_abi != binding->cpp_abi || !binding->runtime_identity ||
        binding->runtime_identity() != runtime) {
      throw Error(ErrorCode::ContractMismatch, "The plugin does not share the host's C++ ABI and HuxerUI Runtime");
    }
    return *binding;
  };
  return CreateLocalPlugin(callbacks, app_thread, std::move(load), std::move(startup), ApprovedServices(installed),
                           std::move(start), std::move(run));
}

std::shared_ptr<Worker> PluginManager::Impl::MakeWorker(const Package& package, std::vector<RegisteredService> granted,
                                                        PluginStartup startup, std::shared_ptr<PluginRun> run, Deadline deadline) {
  const auto executable = runtime->executable_ ? NativePath(*runtime->executable_) : fs::path{};
  return std::make_shared<Worker>(executable, PackageDirectory(package.info.digest) / ModuleName,
      package.module_file, std::move(granted), callbacks, std::move(startup), std::move(run), deadline);
}
#endif

WorkerStart PluginManager::Impl::StartWorker(const std::string& id, const std::stop_token& admission,
                                             Deadline deadline, std::stop_token stop) {
  std::unique_lock lock(mutex);
#if HPK_PLATFORM_IOS
  if (!worker_ready.wait_until(lock, stop, deadline, [&] { return !starting_workers.contains(id); })) {
    if (stop.stop_requested()) throw Error(ErrorCode::Cancelled, "Extension creation was cancelled");
    throw Error(ErrorCode::DeadlineExceeded, "The plugin call exceeded its deadline while starting the extension");
  }
#endif
  if (closed || admission.stop_requested()) throw Error(ErrorCode::Closed, "The plugin generation is closed");
  if (stop.stop_requested()) throw Error(ErrorCode::Cancelled, "Extension creation was cancelled");
  const auto installed = profile_state.plugins.find(id);
  if (installed == profile_state.plugins.end() || !installed->second.enabled) {
    throw Error(ErrorCode::Closed, "The plugin is disabled");
  }

  if (const auto running = workers.find(id); running != workers.end()) {
    if (running->second->Available() && running->second->Connected()) return {running->second, false};
    running->second->Stop();
    running->second->WaitForExit();
    workers.erase(running);
  }

  auto run = events->Start(Identity(installed->second.info), installed->second.settings_revision);
  auto stage = PluginFailureStage::VerifyPackage;
  std::shared_ptr<Worker> worker;
  const auto check_start = [&] {
    if (stop.stop_requested()) {
      run->BeginStop(PluginStopReason::Cancelled);
      if (!worker) run->Stopped();
      throw Error(ErrorCode::Cancelled, "Extension creation was cancelled");
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      throw Error(ErrorCode::DeadlineExceeded, "The plugin call exceeded its deadline while starting the worker");
    }
  };
  try {
#if HPK_PLATFORM_IOS
    auto startup = Startup(installed->second);
    startup.settings = EncodeEffectiveSettings(installed->second);
    auto granted = ApprovedServices(installed->second);
    const auto bundle = installed->second.system_extension;
    const auto digest = installed->second.info.digest;
    stage = PluginFailureStage::StartWorker;
    starting_workers.emplace(id);
    // Monitor updates and XPC replies must be able to complete while a synchronous caller waits.
    lock.unlock();
    std::stop_source cancelled;
    std::stop_callback stop_call(stop, [&] { cancelled.request_stop(); });
    std::stop_callback stop_generation(admission, [&] { cancelled.request_stop(); });
    worker = std::make_shared<Worker>(bundle, std::move(granted), callbacks, std::move(startup), run,
                                      deadline, cancelled.get_token());
    lock.lock();
    const auto& current = RequireInstalled(id);
    if (!current.enabled || admission.stop_requested() || current.info.digest != digest || IsChangingPackage(id)) {
      throw Error(ErrorCode::Closed, "The system extension changed while connecting");
    }
    starting_workers.erase(id);
    worker_ready.notify_all();
#else
    const auto package = VerifyPackage(installed->second.info.digest);
    check_start();
    stage = PluginFailureStage::StartWorker;
    auto startup = Startup(installed->second);
    startup.settings = EncodeEffectiveSettings(installed->second);
    worker = MakeWorker(package, ApprovedServices(installed->second), std::move(startup), run, deadline);
#endif
    // The new process belongs to this call until it is published for other handles.
    check_start();
    workers.emplace(id, worker);
    return {std::move(worker), true};
  } catch (...) {
#if HPK_PLATFORM_IOS
    if (!lock.owns_lock()) lock.lock();
    starting_workers.erase(id);
    worker_ready.notify_all();
#endif
    run->ActivationFailed(stage, std::current_exception());
    if (worker) worker->Stop();
    throw;
  }
}

} // namespace huxerui::pluginkit
