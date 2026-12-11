#include "ios_transport.h"

#include "digest.h"
#include "plugin_settings.h"
#include "windowless_runtime.h"
#include "worker_server.h"

#include <nlohmann/json.hpp>

#include <charconv>
#include <condition_variable>

namespace huxerui::pluginkit::detail {
namespace {

namespace fs = std::filesystem;

struct ExtensionBundle {
  fs::path directory;
  fs::path data;
  const hpk_plugin_v1* binding;
  IOSRelease release;
};

struct ExtensionSession {
  std::uint64_t id;
  Handle command;
  Handle callbacks;
  std::map<std::uint64_t, Handle> views;
};

struct ExtensionBridge {
  std::mutex mutex;
  std::condition_variable session_closed;
  std::shared_ptr<const ExtensionBundle> bundle;
  std::shared_ptr<ExtensionSession> session;
};

ExtensionBridge& Provider() {
  static ExtensionBridge bridge;
  return bridge;
}

bool UsesSettingsResources(const std::vector<SettingDefinition>& schema) {
  const auto resource = [](const SettingText& text) { return std::holds_alternative<StringResource>(text); };
  return std::ranges::any_of(schema, [&](const auto& setting) {
    return resource(setting.title) || (setting.description && resource(*setting.description)) ||
        std::ranges::any_of(setting.options, [&](const auto& option) { return resource(option.title); });
  });
}

IOSRelease ReadBundledRelease(const fs::path& bundle, const fs::path& executable, const hpk_plugin_v1& binding) {
  if (binding.struct_size != sizeof(hpk_plugin_v1) || binding.abi_version != HPK_ABI_VERSION ||
      binding.activation_context_size != sizeof(hpk_plugin_context_v1) || !binding.activate || !binding.deactivate ||
      !binding.extensions || !binding.extension_count || binding.extension_count > HPK_MAX_EXTENSIONS ||
      !(binding.execution_modes & HPK_WORKER_PROCESS)) {
    throw Error(ErrorCode::ContractMismatch, "The App Extension has an invalid PluginKit factory table");
  }

  IOSRelease release;
  release.manifest = ReadFileBytes(bundle / "plugin.json", 64 * 1024);
  const auto manifest = nlohmann::json::parse(AsText(release.manifest));
  const auto schema = ParseSettingsSchema(manifest);
  const bool copy_resources = UsesSettingsResources(schema);
  std::map<std::string, std::uint32_t, std::less<>> ordinals;
  for (const auto& factory : std::span(binding.extensions, binding.extension_count)) {
    if (!factory.point || !factory.contract_id || !factory.contract_fingerprint || !factory.create || !factory.invoke ||
        !factory.close || !factory.contract_version) {
      throw Error(ErrorCode::ContractMismatch, "The App Extension has an incomplete factory");
    }
    std::string point(factory.point, factory.point_size);
    const auto ordinal = ordinals[point]++;
    release.factories.push_back({std::move(point), ordinal, factory.contract_id, factory.contract_version,
                                  factory.contract_fingerprint});
  }

  // Bind each release to the executable and compiled resources inside the signed extension bundle.
  std::map<std::string, std::string> hashes{{"executable", Sha256File(executable)}};
  std::size_t remaining = MaxPayload;
  for (const auto* root : {"resources", "HuxerUI"}) {
    const auto directory = bundle / root;
    if (!fs::exists(directory)) continue;
    for (const auto& entry : fs::recursive_directory_iterator(directory)) {
      const auto status = entry.symlink_status();
      if (fs::is_directory(status)) continue;
      if (!fs::is_regular_file(status)) throw Error(ErrorCode::InvalidPackage, "Invalid App Extension resource entry");
      const auto relative = PathText(entry.path().lexically_relative(bundle));
      hashes.emplace(relative, Sha256File(entry.path()));
      if (copy_resources && relative.starts_with("resources/")) {
        auto bytes = ReadFileBytes(entry.path(), remaining);
        remaining -= bytes.size();
        release.settings_resources.push_back({relative, std::move(bytes)});
      }
    }
  }
  std::ranges::sort(release.settings_resources, {}, &IOSFile::path);
  release.digest = ComputeSha256([&](auto update) {
    for (const auto& [path, hash] : hashes) {
      update(AsBytes(path));
      update(AsBytes(std::string_view("\0", 1)));
      update(AsBytes(hash));
    }
  });
  return release;
}

Task<void> StartExtensionTransport(WindowlessRuntime& runtime, worker_server::Server& server,
                                   std::thread& transport, int descriptor) {
  const auto tasks = UseApplicationTaskScope();
  transport = std::thread([&runtime, &server, descriptor, tasks] {
    try {
      const SocketStream stream(descriptor);
      auto read = [&](std::span<std::byte> bytes) { stream.Read(bytes); };
      auto write = [&](std::span<const std::byte> bytes) { stream.Write(bytes); };
      worker_server::Exchange(read, write, tasks, server);
    } catch (...) {
      // The operating system owns this process. Retire only this session when its host disconnects.
    }
    tasks.Post([&runtime, &server] {
      try { server.Retire(); } catch (...) {}
      runtime.RequestShutdown();
    });
  });
  co_return;
}

void ServeExtension(std::shared_ptr<const ExtensionBundle> bundle, std::shared_ptr<ExtensionSession> session) noexcept {
  try {
    const SocketStream startup(session->command.get(), std::chrono::steady_clock::now() + DefaultTimeout);
    WriteIOSRelease(bundle->release, startup);
    const auto callback = session->callbacks.get();
    worker_server::ViewCallbackChannel view_callbacks([callback](const Frame& frame) {
      const SocketStream stream(callback);
      WriteFrame([&](std::span<const std::byte> bytes) { stream.Write(bytes); }, frame);
      return ReadFrame([&](std::span<std::byte> bytes) { stream.Read(bytes); });
    }, [callback](auto) { ::shutdown(callback, SHUT_RDWR); });
    worker_server::Server server(*bundle->binding, bundle->directory, bundle->data, view_callbacks);
    const Application application(WindowlessRoot, {.show_debug_overlay = false});
    std::thread transport;
    WindowlessRuntime runtime;
    try {
      runtime.Run(application, StartExtensionTransport(runtime, server, transport, session->command.get()));
    } catch (...) {
      ::shutdown(session->command.get(), SHUT_RDWR);
      ::shutdown(session->callbacks.get(), SHUT_RDWR);
    }
    if (transport.joinable()) transport.join();
  } catch (...) {
  }
  auto& bridge = Provider();
  {
    std::lock_guard lock(bridge.mutex);
    if (bridge.session == session) bridge.session.reset();
  }
  bridge.session_closed.notify_all();
}

} // namespace

// Called by the generated View dispatch on the extension's application thread.
int TakeIOSRenderSocket(std::string_view address) {
  std::uint64_t token = 0;
  const auto parsed = std::from_chars(address.data(), address.data() + address.size(), token);
  if (parsed.ec != std::errc{} || parsed.ptr != address.data() + address.size() || !token) {
    throw Error(ErrorCode::Protocol, "Invalid iOS render endpoint");
  }
  auto& bridge = Provider();
  std::lock_guard lock(bridge.mutex);
  if (!bridge.session) throw Error(ErrorCode::Closed, "The iOS extension session is closed");
  auto endpoint = bridge.session->views.extract(token);
  if (endpoint.empty()) throw Error(ErrorCode::Closed, "The iOS render endpoint has retired");
  return endpoint.mapped().release();
}

} // namespace huxerui::pluginkit::detail

using namespace huxerui::pluginkit;
using namespace huxerui::pluginkit::detail;

extern "C" int hpk_ios_configure_extension_v1(const char* directory, const char* executable, const char* data,
                                               hpk_ios_query_v1 query) try {
  const auto* binding = query ? query() : nullptr;
  if (!binding || !directory || !executable || !data) return static_cast<int>(ErrorCode::InvalidArgument);
  auto bundle = std::make_shared<ExtensionBundle>(ExtensionBundle{directory, data, binding,
      ReadBundledRelease(directory, executable, *binding)});
  auto& bridge = Provider();
  std::lock_guard lock(bridge.mutex);
  if (bridge.session) return static_cast<int>(ErrorCode::Busy);
  bridge.bundle = std::move(bundle);
  return 0;
} catch (const Error& error) {
  return static_cast<int>(error.Code());
} catch (...) {
  return static_cast<int>(ErrorCode::InvalidPackage);
}

extern "C" int hpk_ios_extension_request_v1(std::uint32_t operation, std::uint64_t id, std::uint64_t view,
                                             int stream, int callbacks) try {
  Handle input(stream);
  Handle callback(callbacks);
  auto& bridge = Provider();
  std::unique_lock lock(bridge.mutex);
  if (!bridge.bundle || !id) return static_cast<int>(ErrorCode::InvalidArgument);
  if (operation == HPK_IOS_DESCRIBE && input) {
    std::thread([bundle = bridge.bundle, input = std::move(input)] {
      try {
        WriteIOSRelease(bundle->release, SocketStream(input.get(), std::chrono::steady_clock::now() + DefaultTimeout));
      } catch (...) {}
    }).detach();
    return 0;
  }
  if (operation == HPK_IOS_OPEN && input && callback) {
    // Shutdown acknowledges the command before the windowless runtime has finished retiring.
    if (!bridge.session_closed.wait_for(lock, std::chrono::milliseconds(250), [&] { return !bridge.session; })) {
      return static_cast<int>(ErrorCode::Busy);
    }
    auto session = std::make_shared<ExtensionSession>(ExtensionSession{id, std::move(input), std::move(callback), {}});
    bridge.session = session;
    try {
      std::thread(ServeExtension, bridge.bundle, std::move(session)).detach();
    } catch (...) {
      bridge.session.reset();
      throw;
    }
    return 0;
  }
  if (!bridge.session || bridge.session->id != id) {
    return operation == HPK_IOS_CLOSE ? 0 : static_cast<int>(ErrorCode::Closed);
  }
  auto& session = *bridge.session;
  if (operation == HPK_IOS_OPEN_VIEW && input && view) {
    if (session.views.size() >= 256 || !session.views.emplace(view, std::move(input)).second) {
      return static_cast<int>(ErrorCode::Busy);
    }
  } else if (operation == HPK_IOS_CLOSE_VIEW) {
    session.views.erase(view);
  } else if (operation == HPK_IOS_CLOSE) {
    session.views.clear();
    ::shutdown(session.command.get(), SHUT_RDWR);
    ::shutdown(session.callbacks.get(), SHUT_RDWR);
  } else {
    return static_cast<int>(ErrorCode::InvalidArgument);
  }
  return 0;
} catch (...) {
  return static_cast<int>(ErrorCode::Io);
}
