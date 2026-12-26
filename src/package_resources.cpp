#include "package_resources.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>

namespace huxerui::pluginkit::detail {
namespace {

using Json = nlohmann::json;

[[noreturn]] void InvalidResource(std::string_view field, const std::string& reason) {
  throw Error(ErrorCode::InvalidPackage, std::string(field) + ": " + reason);
}

template<class Resource>
Resource ParseReference(const Json& value, std::string_view field, std::string_view prefix) {
  if (!value.is_object() || value.size() != 1 || !value.contains("resource") || !value.at("resource").is_string()) {
    InvalidResource(field, "Expected an object containing a resource reference");
  }
  const std::string_view reference = value.at("resource").get_ref<const std::string&>();
  const auto separator = reference.find(':');
  const auto key = separator == std::string_view::npos ? std::string_view{} : reference.substr(separator + 1);
  if (separator == 0 || !key.starts_with(prefix) || key == prefix) {
    InvalidResource(field, "Expected a resource identity in the form namespace:" + std::string(prefix) + "key");
  }
  try {
    return Resource(reference.substr(0, separator), key);
  } catch (const std::invalid_argument& error) {
    InvalidResource(field, "Invalid resource " + std::string(reference) + ": " + error.what());
  }
}

void CheckDisplayText(std::string_view text, std::string_view field) {
  const bool name = field == "name";
  if ((name && text.find_first_not_of(' ') == std::string_view::npos) || text.size() > (name ? 256u : 4096u) ||
      !IsUtf8(text) || std::ranges::any_of(text, [name](unsigned char c) {
        return c == 127 || (c < 32 && (name || (c != '\n' && c != '\r' && c != '\t')));
      })) {
    InvalidResource(field, "Invalid package display text");
  }
}

template<class Schema, class Visit>
void VisitSettingTexts(Schema& schema, Visit visit) {
  for (auto& setting : schema) {
    const auto field = "settings." + setting.key;
    visit(setting.title, field + ".title");
    if (setting.description) visit(*setting.description, field + ".description");
    for (std::size_t i = 0; i < setting.options.size(); ++i) {
      visit(setting.options[i].title, field + ".options[" + std::to_string(i) + "].title");
    }
  }
}

// Open only for references. A package with literal labels alone need not ship a resource directory.
class PackageResources {
public:
  explicit PackageResources(const File& directory) : directory_(directory) {}

  std::string Text(const ManifestText& text, std::string_view field, const ResourceConfiguration& configuration) {
    if (const auto literal = std::get_if<std::string>(&text)) return *literal;
    const auto& resource = std::get<StringResource>(text);
    try {
      return Open().GetString(resource, configuration);
    } catch (const std::bad_alloc&) {
      throw;
    } catch (const std::exception& error) {
      InvalidResource(field, "Cannot resolve string resource " + resource.ToString() + ": " + error.what());
    }
  }

  PackageDisplayInfo Display(const PackageInfo& info, const ResourceConfiguration& configuration) {
    if (!std::isfinite(configuration.display_scale) || configuration.display_scale <= 0) {
      throw Error(ErrorCode::InvalidArgument, "Display scale must be finite and positive");
    }
    PackageDisplayInfo result{info.name ? Text(*info.name, "name", configuration) : info.id, {}, {}};
    CheckDisplayText(result.name, "name");
    if (info.description) {
      result.description = Text(*info.description, "description", configuration);
      CheckDisplayText(*result.description, "description");
    }
    if (info.icon) result.icon = Icon(*info.icon, configuration);
    return result;
  }

private:
  Resources& Open() {
    if (!resources_) resources_.emplace(Resources::OpenPackage(directory_));
    return *resources_;
  }

  ImageVariant Icon(const ImageResource& key, const ResourceConfiguration& configuration) try {
    auto& resources = Open();
    // Both SDK getters use the same key and resolver cache. Only a successful typed lookup is usable.
    try {
      auto raster = resources.GetImage(key, configuration);
      if (raster.EncodedBytes().size() > 4 * 1024 * 1024 || raster.PixelWidth() > 2048 || raster.PixelHeight() > 2048) {
        InvalidResource("icon", "Package icon exceeds the raster size limit");
      }
      return raster;
    } catch (const std::invalid_argument&) {
      auto vector = resources.GetVectorImage(key, configuration);
      const auto size = vector.IntrinsicSize();
      if (size.width > 2048 || size.height > 2048) InvalidResource("icon", "Package icon exceeds the vector size limit");
      return vector;
    }
  } catch (const std::bad_alloc&) {
    throw;
  } catch (const Error&) {
    throw;
  } catch (const std::exception& error) {
    InvalidResource("icon", "Cannot resolve image resource " + key.ToString() + ": " + error.what());
  }

  const File& directory_;
  std::optional<Resources> resources_;
};

} // namespace

ManifestText ParseManifestText(const Json& value, std::string_view field) {
  if (value.is_string()) return value.get<std::string>();
  return ParseReference<StringResource>(value, field, "strings/");
}

void ParsePackageDisplay(const Json& manifest, PackageInfo& info) {
  const auto parse = [&](const char* field) -> std::optional<ManifestText> {
    if (!manifest.contains(field)) return std::nullopt;
    auto text = ParseManifestText(manifest.at(field), field);
    if (const auto literal = std::get_if<std::string>(&text)) CheckDisplayText(*literal, field);
    return text;
  };
  info.name = parse("name");
  info.description = parse("description");
  if (manifest.contains("icon")) info.icon = ParseReference<ImageResource>(manifest.at("icon"), "icon", "images/");
}

PackageDisplayInfo ValidatePackageResources(const PackageInfo& info, const File& directory,
                                            const ResourceConfiguration& configuration) {
  PackageResources resources(directory);
  const ResourceConfiguration defaults;
  VisitSettingTexts(info.settings_schema, [&](const ManifestText& text, std::string_view field) {
    if (std::holds_alternative<StringResource>(text)) (void)resources.Text(text, field, defaults);
  });
  if (configuration != defaults) (void)resources.Display(info, defaults);
  return resources.Display(info, configuration);
}

PackageDisplayInfo ResolvePackageDisplayInfo(const PackageInfo& info, const File& directory,
                                             const ResourceConfiguration& configuration) {
  return PackageResources(directory).Display(info, configuration);
}

std::vector<SettingDefinition> ResolveSettingsSchema(std::vector<SettingDefinition> schema, const File& directory,
                                                     const Locale& locale) {
  PackageResources resources(directory);
  const ResourceConfiguration configuration{locale};
  VisitSettingTexts(schema, [&](ManifestText& text, std::string_view field) {
    if (std::holds_alternative<StringResource>(text)) text = resources.Text(text, field, configuration);
  });
  return schema;
}

} // namespace huxerui::pluginkit::detail
