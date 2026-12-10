#include "hpk_clang.h"
#include "platform_files.h"

#if !defined(_WIN32)
#include <dlfcn.h>
#endif

#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>

namespace huxerui::pluginkit::detail {
namespace {

namespace fs = std::filesystem;

#if defined(_WIN32)
constexpr auto ClangName = L"clang.exe";
constexpr auto LibraryName = L"libclang.dll";
constexpr auto PathSeparator = L';';
#else
constexpr auto ClangName = "clang";
#if defined(__APPLE__)
constexpr auto LibraryName = "libclang.dylib";
#else
constexpr auto LibraryName = "libclang.so";
#endif
constexpr auto PathSeparator = ':';
#endif

fs::path EnvironmentPath(const char* name) {
#if defined(_WIN32)
  const std::wstring variable(name, name + std::char_traits<char>::length(name));
  const auto size = GetEnvironmentVariableW(variable.c_str(), nullptr, 0);
  if (!size) return {};
  std::wstring value(size, L'\0');
  const auto copied = GetEnvironmentVariableW(variable.c_str(), value.data(), size);
  if (!copied || copied >= size) return {};
  value.resize(copied);
  return fs::path(std::move(value));
#else
  const auto* value = std::getenv(name);
  return value ? fs::path(value) : fs::path{};
#endif
}

std::optional<fs::path> FindClang(const fs::path& executable) {
  std::error_code error;
  const auto resolved = fs::canonical(executable, error);
  if (error || !fs::is_regular_file(resolved)) return std::nullopt;
  const auto root = resolved.parent_path().parent_path();
#if defined(_WIN32)
  const auto library = root / "bin" / LibraryName;
#else
  const auto library = root / "lib" / LibraryName;
#endif
  return fs::is_regular_file(library, error) ? std::optional(resolved) : std::nullopt;
}

fs::path ClangExecutable() {
  const auto root = EnvironmentPath("HPK_LLVM_ROOT");
  if (!root.empty()) {
    if (auto executable = FindClang(root / "bin" / ClangName)) return *executable;
    throw Error(ErrorCode::Io, "HPK_LLVM_ROOT must point to an LLVM installation with clang and libclang");
  }
  const auto path = EnvironmentPath("PATH").native();
  for (std::basic_string_view<fs::path::value_type> rest(path); !rest.empty();) {
    const auto end = rest.find(PathSeparator);
    const auto directory = rest.substr(0, end);
    if (!directory.empty()) {
      if (auto executable = FindClang(fs::path(directory) / ClangName)) return *executable;
    }
    if (end == rest.npos) break;
    rest.remove_prefix(end + 1);
  }
  throw Error(ErrorCode::Io, "Install LLVM with clang and libclang, then set HPK_LLVM_ROOT or add its bin directory to PATH");
}

void* OpenClang(const fs::path& root) {
#if defined(_WIN32)
  const auto path = root / "bin" / LibraryName;
  auto library = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
  if (!library) WindowsError(ErrorCode::Io, "Cannot load LLVM library " + PathText(path));
#else
  const auto path = root / "lib" / LibraryName;
  auto library = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (!library) throw Error(ErrorCode::Io, "Cannot load LLVM library " + PathText(path) + ": " + dlerror());
#endif
  return library;
}

void CloseClang(void* library) {
#if defined(_WIN32)
  FreeLibrary(static_cast<HMODULE>(library));
#else
  dlclose(library);
#endif
}

template<class Function>
Function LoadSymbol(void* library, const char* name) {
#if defined(_WIN32)
  const auto symbol = GetProcAddress(static_cast<HMODULE>(library), name);
#else
  const auto symbol = dlsym(library, name);
#endif
  if (!symbol) throw Error(ErrorCode::Io, "Installed libclang does not provide " + std::string(name));
  return reinterpret_cast<Function>(symbol);
}

fs::path ResourceDirectory(const fs::path& root, std::string_view version) {
  constexpr std::string_view marker = "clang version ";
  const auto position = version.find(marker);
  if (position != version.npos) {
    version.remove_prefix(position + marker.size());
    version = version.substr(0, version.find_first_not_of("0123456789."));
    if (!version.empty()) {
      const auto resources = root / "lib/clang";
      const auto major = resources / version.substr(0, version.find('.'));
      if (fs::is_directory(major / "include")) return major;
      const auto exact = resources / version;
      if (fs::is_directory(exact / "include")) return exact;
    }
  }
  throw Error(ErrorCode::Io, "Cannot locate Clang resource headers in " + PathText(root));
}

} // namespace

ClangApi::ClangApi() : executable(ClangExecutable()) {
  const auto root = executable.parent_path().parent_path();
  std::unique_ptr<void, decltype(&CloseClang)> library(OpenClang(root), CloseClang);
#define HPK_LOAD_CLANG_SYMBOL(name) name = LoadSymbol<decltype(name)>(library.get(), #name);
  HPK_CLANG_SYMBOLS(HPK_LOAD_CLANG_SYMBOL)
#undef HPK_LOAD_CLANG_SYMBOL
#undef HPK_CLANG_SYMBOLS
  const auto value = clang_getClangVersion();
  const auto* version = clang_getCString(value);
  const std::string text = version ? version : "";
  clang_disposeString(value);
  resource_directory = ResourceDirectory(root, text);
  library_ = library.release();
}

ClangApi::~ClangApi() { CloseClang(library_); }

const ClangApi& Clang() {
  static const ClangApi api;
  return api;
}

#if defined(__APPLE__)
fs::path AppleSdk() {
  // Keep xcrun on the same developer directory as the active Apple toolchain.
  if (const auto sdk = EnvironmentPath("SDKROOT"); fs::is_directory(sdk)) return sdk;
  auto* command = popen("/usr/bin/xcrun --sdk macosx --show-sdk-path", "r");
  if (!command) throw Error(ErrorCode::Io, "Cannot locate the macOS SDK with xcrun");
  std::array<char, 4096> buffer{};
  const auto* line = std::fgets(buffer.data(), static_cast<int>(buffer.size()), command);
  const auto status = pclose(command);
  std::string_view path = line ? buffer.data() : "";
  path = path.substr(0, path.find_first_of("\r\n"));
  if (status != 0 || path.empty() || !fs::is_directory(fs::path(path))) {
    throw Error(ErrorCode::Io, "Cannot locate the macOS SDK. Set SDKROOT or install the Xcode command line tools");
  }
  return fs::path(path);
}
#endif

} // namespace huxerui::pluginkit::detail
