#pragma once

#include <huxerui/pluginkit.h>

#include <nlohmann/json_fwd.hpp>

namespace huxerui::pluginkit::detail {

ManifestText ParseManifestText(const nlohmann::json& value, std::string_view field);
void ParsePackageDisplay(const nlohmann::json& manifest, PackageInfo& info);

// Check the default resources even when a preview requests a different locale or density.
PackageDisplayInfo ValidatePackageResources(const PackageInfo& info, const File& directory,
                                            const ResourceConfiguration& configuration = {});
PackageDisplayInfo ResolvePackageDisplayInfo(const PackageInfo& info, const File& directory,
                                             const ResourceConfiguration& configuration);
std::vector<SettingDefinition> ResolveSettingsSchema(std::vector<SettingDefinition> schema, const File& directory,
                                                     const Locale& locale);

} // namespace huxerui::pluginkit::detail
