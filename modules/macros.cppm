// Hand-maintained companion module: value macros from PluginKit's public headers mapped
// into typed constants under huxerui::pluginkit::macros. Syntax and export macros
// (`HPK_REMOTE`, `HPK_REMOTE_CONTRACT`, `HPK_CONCURRENT`, `HPK_CALL`, `HPK_EXPORT`,
// `HPK_EXPORT_PLUGIN`) remain header-only for contract/plugin translation units.

module;

#include <huxerui/pluginkit/detail/abi.h>

namespace huxerui_pluginkit_macros_capture {
inline constexpr auto value_HPK_ABI_VERSION          = HPK_ABI_VERSION;
inline constexpr auto value_HPK_MAX_PAYLOAD          = HPK_MAX_PAYLOAD;
inline constexpr auto value_HPK_MAX_STREAM_CHUNK     = HPK_MAX_STREAM_CHUNK;
inline constexpr auto value_HPK_MAX_EXTENSIONS       = HPK_MAX_EXTENSIONS;
inline constexpr auto value_HPK_MAX_CONCURRENT_CALLS = HPK_MAX_CONCURRENT_CALLS;
inline constexpr auto value_HPK_MAX_SCOPES           = HPK_MAX_SCOPES;
inline constexpr auto value_HPK_MAX_CALLBACKS        = HPK_MAX_CALLBACKS;
inline constexpr auto value_HPK_MAX_SCOPE_CALLBACKS  = HPK_MAX_SCOPE_CALLBACKS;
inline constexpr auto value_HPK_IN_PROCESS           = HPK_IN_PROCESS;
inline constexpr auto value_HPK_WORKER_PROCESS       = HPK_WORKER_PROCESS;
inline constexpr auto value_HPK_PLATFORM_IOS         = HPK_PLATFORM_IOS;
} // namespace huxerui_pluginkit_macros_capture

#undef HPK_ABI_VERSION
#undef HPK_MAX_PAYLOAD
#undef HPK_MAX_STREAM_CHUNK
#undef HPK_MAX_EXTENSIONS
#undef HPK_MAX_CONCURRENT_CALLS
#undef HPK_MAX_SCOPES
#undef HPK_MAX_CALLBACKS
#undef HPK_MAX_SCOPE_CALLBACKS
#undef HPK_IN_PROCESS
#undef HPK_WORKER_PROCESS
#undef HPK_PLATFORM_IOS

export module huxerui.pluginkit.macros;

export namespace huxerui::pluginkit::macros {
inline constexpr auto HPK_ABI_VERSION          = huxerui_pluginkit_macros_capture::value_HPK_ABI_VERSION;
inline constexpr auto HPK_MAX_PAYLOAD          = huxerui_pluginkit_macros_capture::value_HPK_MAX_PAYLOAD;
inline constexpr auto HPK_MAX_STREAM_CHUNK     = huxerui_pluginkit_macros_capture::value_HPK_MAX_STREAM_CHUNK;
inline constexpr auto HPK_MAX_EXTENSIONS       = huxerui_pluginkit_macros_capture::value_HPK_MAX_EXTENSIONS;
inline constexpr auto HPK_MAX_CONCURRENT_CALLS = huxerui_pluginkit_macros_capture::value_HPK_MAX_CONCURRENT_CALLS;
inline constexpr auto HPK_MAX_SCOPES           = huxerui_pluginkit_macros_capture::value_HPK_MAX_SCOPES;
inline constexpr auto HPK_MAX_CALLBACKS        = huxerui_pluginkit_macros_capture::value_HPK_MAX_CALLBACKS;
inline constexpr auto HPK_MAX_SCOPE_CALLBACKS  = huxerui_pluginkit_macros_capture::value_HPK_MAX_SCOPE_CALLBACKS;
inline constexpr auto HPK_IN_PROCESS           = huxerui_pluginkit_macros_capture::value_HPK_IN_PROCESS;
inline constexpr auto HPK_WORKER_PROCESS       = huxerui_pluginkit_macros_capture::value_HPK_WORKER_PROCESS;
inline constexpr auto HPK_PLATFORM_IOS         = huxerui_pluginkit_macros_capture::value_HPK_PLATFORM_IOS;
} // namespace huxerui::pluginkit::macros
