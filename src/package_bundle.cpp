#include "package_bundle.h"
#include "digest.h"

#include <nlohmann/json.hpp>

#include <set>

namespace huxerui::pluginkit::detail {
namespace {

namespace fs = std::filesystem;
using Json = nlohmann::json;
using archive::ArchiveErrorCode;
using archive::ArchiveReader;

constexpr std::string_view IndexPath = "bundle.json";

BundleIndex ParseBundleIndex(std::span<const std::byte> bytes) try {
  std::vector<std::set<std::string>> keys;
  const auto json = Json::parse(AsText(bytes), [&](int depth, Json::parse_event_t event, Json& value) {
    if (depth > 2) throw Error(ErrorCode::InvalidPackage, "The bundle index exceeds the nesting limit");
    if (event == Json::parse_event_t::object_start) keys.emplace_back();
    if (event == Json::parse_event_t::object_end) keys.pop_back();
    if (event == Json::parse_event_t::key && !keys.back().insert(value.get<std::string>()).second) {
      throw Error(ErrorCode::InvalidPackage, "Duplicate key in bundle.json");
    }
    return true;
  });
  if (!json.is_object() || json.size() != 4 || !json.at("schema_version").is_number_integer() ||
      json.at("schema_version") != 1) {
    throw Error(ErrorCode::InvalidPackage, "Unsupported bundle index schema");
  }
  BundleIndex index{json.at("id").get<std::string>(), json.at("version").get<std::string>(), {}};
  const auto& targets = json.at("targets");
  if (!IsId(index.id) || !IsId(index.version) || !targets.is_object() || targets.empty()) {
    throw Error(ErrorCode::InvalidPackage, "Invalid plugin identity or target list in bundle.json");
  }
  for (const auto& [target, value] : targets.items()) {
    auto digest = value.get<std::string>();
    if (std::ranges::find(PackageTargets, target) == PackageTargets.end() || !IsDigest(digest)) {
      throw Error(ErrorCode::InvalidPackage, "Invalid target or digest in bundle.json: " + target);
    }
    index.targets.emplace(target, std::move(digest));
  }
  return index;
} catch (const Json::exception& error) {
  throw Error(ErrorCode::InvalidPackage, "Invalid bundle.json: " + std::string(error.what()));
}

std::string SnapshotBundle(const fs::path& source, const fs::path& destination) {
  const auto input = OpenRegularFile(source);
  std::array<std::byte, 64 * 1024> buffer;
  auto count = ReadFileChunk(input.get(), buffer);
  constexpr std::array signature{std::byte{'P'}, std::byte{'K'}, std::byte{3}, std::byte{4}};
  if (count < signature.size() || !std::ranges::equal(signature, std::span(buffer).first(signature.size()))) {
    throw Error(ErrorCode::InvalidPackage, "A plugin bundle must be a ZIP archive with bundle.json");
  }
  return ComputeSha256([&](const auto& update) {
    WriteFileContents(destination, [&](const auto& write) {
      std::uint64_t total = 0;
      do {
        total += count;
        if (total > MaxBundleBytes) throw Error(ErrorCode::PayloadTooLarge, "Bundle exceeds the 8 GiB file limit");
        const auto chunk = std::span<const std::byte>(buffer).first(count);
        write(chunk);
        update(chunk);
      } while ((count = ReadFileChunk(input.get(), buffer)) != 0);
    }, true);
  });
}

} // namespace

PackageStaging::PackageStaging(const fs::path& parent, std::string_view prefix)
    : path_(parent / (std::string(prefix) + NewToken())) {
  if (!fs::create_directory(path_)) throw Error(ErrorCode::Io, "Cannot create private package staging directory");
}

PackageStaging::~PackageStaging() {
  std::error_code error;
  fs::remove_all(path_, error);
}

std::string BundleTargetPath(std::string_view target) { return "targets/" + std::string(target); }

std::string EncodeBundleIndex(const BundleIndex& index) {
  return Json{{"schema_version", 1}, {"id", index.id}, {"version", index.version}, {"targets", index.targets}}.dump(2);
}

void ThrowArchiveError(std::string_view operation, const archive::ArchiveError& error) {
  auto code = ErrorCode::InvalidPackage;
  if (error.code == ArchiveErrorCode::LimitExceeded) code = ErrorCode::PayloadTooLarge;
  if (error.code == ArchiveErrorCode::Io) code = ErrorCode::Io;
  throw Error(code, std::string(operation) + ": " + error.message);
}

BundleSnapshot ReadBundleSnapshot(const fs::path& source, const fs::path& snapshot,
                                  const std::string* approved_digest) {
  File file(PathText(snapshot));
  auto digest = SnapshotBundle(source, snapshot);
  if (approved_digest && digest != *approved_digest) {
    throw Error(ErrorCode::ApprovalMismatch, "The bundle differs from the approved snapshot");
  }

  auto reader = ArchiveReader::Open(file, {.max_output_bytes = MaxBundleIndex});
  if (!reader.Succeeded()) ThrowArchiveError("Cannot open plugin bundle", reader.Error());
  auto bytes = reader.Value().ReadEntry(IndexPath);
  if (!bytes.Succeeded()) ThrowArchiveError("Cannot read bundle.json", bytes.Error());
  return {std::move(file), std::move(digest), ParseBundleIndex(bytes.Value())};
}

void ExtractBundleTargets(const BundleSnapshot& bundle, std::span<const std::string_view> targets,
                          const fs::path& staging) {
  std::vector<std::string> target_paths;
  for (const auto target : targets) target_paths.push_back(BundleTargetPath(target));
  const std::vector<std::string_view> paths(target_paths.begin(), target_paths.end());

  // A merged input gets a shared extraction budget. The writer also checks the limit for each target.
  archive::ArchiveReadOptions limits;
  limits.max_output_bytes *= paths.size();
  auto reader = ArchiveReader::Open(bundle.file, limits);
  if (!reader.Succeeded()) ThrowArchiveError("Cannot open plugin bundle", reader.Error());
  auto extracted = reader.Value().ExtractEntries(paths, File(PathText(staging)));
  if (!extracted.Succeeded()) ThrowArchiveError("Cannot extract selected bundle targets", extracted.Error());
}

BundleSnapshot ExtractCurrentBundleTarget(const fs::path& source, const fs::path& staging,
                                          const std::string* approved_digest) {
  auto bundle = ReadBundleSnapshot(source, staging / "bundle.zip", approved_digest);
  if (!bundle.index.targets.contains(PackageTarget)) {
    std::string message = "Bundle does not contain the current target " + std::string(PackageTarget) + ". Available targets:";
    for (const auto& target : bundle.index.targets) message += " " + target.first;
    throw Error(ErrorCode::InvalidPackage, message);
  }
  const std::array<std::string_view, 1> targets{PackageTarget};
  ExtractBundleTargets(bundle, targets, staging);
  return bundle;
}

} // namespace huxerui::pluginkit::detail
