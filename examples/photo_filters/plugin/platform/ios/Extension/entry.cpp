#include "WarmToneBridge.h"

#include <PluginKitBridge.h>

extern "C" const hpk_plugin_v1* pluginkit_query_v1() noexcept;

extern "C" int32_t hpk_warm_tone_configure(const char* bundle, const char* executable, const char* data) {
  return hpk_ios_configure_extension_v1(bundle, executable, data, &pluginkit_query_v1);
}
