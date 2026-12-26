#pragma once

/// @file
/// @brief Plugin context, host services, and export bindings for plugin implementations.
///
/// Include the generated bindings for each implemented HPK_REMOTE interface and publish the package's
/// factories with HPK_EXPORT_PLUGIN. In-process plugins use the host's HuxerUI application. Worker plugins run
/// in a separate windowless HuxerUI application.

#include <huxerui/app.h>
#include <huxerui/file.h>
#include <huxerui/pluginkit/detail/extension.h>
#include <huxerui/pluginkit/detail/subscription.h>
#include <huxerui/resource.h>
#include <huxerui/state.h>

#include <algorithm>
#include <array>
#include <concepts>
#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace huxerui::pluginkit {

namespace detail {
struct PluginContextAccess;
}

/// @brief Read-only context shared by every extension instance in one plugin activation.
///
/// The binding passes the same object to the optional activation and deactivation hooks and to constructors
/// that accept it. The object stays valid through instance destruction and the deactivation hook. Copy
/// individual values if they must outlive the activation. See GetService() for access to host services
/// during a managed invocation.
class PluginContext {
public:
  /// @brief Context identity is shared by reference within its activation.
  PluginContext(const PluginContext&) = delete;
  /// @brief A context retains the identity and paths of its activation.
  PluginContext& operator=(const PluginContext&) = delete;

  /// @brief Returns the identity of the approved plugin package.
  /// @return Reference valid for the lifetime of this context.
  const PluginIdentity& Info() const noexcept { return info_; }

  /// @brief Returns the absolute directory of the installed package snapshot.
  /// @return Reference to the directory, valid for the lifetime of this context. Treat its contents as read-only.
  const File& BundleDirectory() const noexcept { return bundle_; }

  /// @brief Returns the absolute writable directory reserved for this plugin in the host profile.
  /// PluginKit reuses this directory until an upgrade commits a replacement. During upgrade validation,
  /// OnActivate() receives a copy in which it can migrate the plugin's data format.
  /// @return Reference valid for the lifetime of this context.
  const File& DataDirectory() const noexcept { return data_; }

  /// @brief Returns the effective setting values captured before this activation's OnActivate().
  ///
  /// Includes defaults and saved overrides for every declared setting. Changes saved by the host take effect
  /// on the next activation. Every instance and hook in this activation reads the same immutable snapshot.
  /// @return Reference valid through OnDeactivate(). An empty map means the package declares no settings.
  const SettingValues& Settings() const noexcept { return settings_; }

  /// @brief Returns the HuxerUI resource package shared by this activation's hooks and instances.
  /// @return Reference valid through OnDeactivate(). Uncached raw assets need a live resource resolver.
  /// @throws Error With NotFound if the plugin package has no resources directory.
  const huxerui::Resources& Resources() const {
    if (!resources_) throw Error(ErrorCode::NotFound, "The plugin has no HuxerUI resource package");
    return *resources_;
  }

private:
  friend struct detail::PluginContextAccess;
  PluginContext(PluginIdentity info, File bundle, File data, SettingValues settings,
                std::optional<huxerui::Resources> resources)
      : info_(std::move(info)), bundle_(std::move(bundle)), data_(std::move(data)), settings_(std::move(settings)),
        resources_(std::move(resources)) {}

  PluginIdentity info_;
  File bundle_;
  File data_;
  SettingValues settings_;
  std::optional<huxerui::Resources> resources_;
};

/// @brief Synchronously obtains a typed handle for a host service.
///
/// Call service methods through operator->(). The binding resolves the current invocation, mounted view, or
/// headless subscription and checks the package's grant when the method runs. Await Task methods from a managed
/// invocation, a mounted view's UseTaskScope(), or a coroutine started with SubscriptionContext::Launch().
/// Synchronous service methods require a synchronous invocation (in-process, or from a background thread in worker mode).
/// @tparam Interface Host service interface with a Contract specialization. Worker, mounted view, and subscription
/// calls require HPK_REMOTE bindings.
/// @return Typed handle that resolves the current scope on use.
/// @see PluginManager::ProvideService(), InstallOptions, SubscriptionContext
template<class Interface>
ServiceHandle<Interface> GetService() {
  return {};
}

/// @brief Reads the stop token for the current managed plugin invocation or subscription coroutine.
///
/// Await from the plugin Task, an awaited child Task, or a coroutine launched via SubscriptionContext::Launch().
/// Cancellation, an active call's deadline, scope closure, or shutdown triggers cooperative stop in both
/// InProcess and WorkerProcess modes. When a worker call unwinds within the cancellation grace period, the
/// worker process stays alive without restarting.
/// @return Task yielding the current scope's stop token.
/// @throws Error With ServiceUnavailable if the Task runs outside a managed plugin invocation or subscription.
/// @see RunInvocationWorker(), SubscriptionContext::StopToken()
inline Task<std::stop_token> GetInvocationStopToken() {
  co_return detail::FindInvocation(co_await detail::CurrentTaskExecution{}).stop;
}

/// @brief Runs blocking work tied to a managed plugin Task or subscription coroutine.
///
/// Use this when a background callable borrows the plugin instance or its PluginContext. In both InProcess and
/// WorkerProcess modes, PluginKit passes the active stop token and tracks the background lease until the callable
/// exits so the instance is not destroyed mid-execution. Check the stop token and exit promptly so cancellation
/// and teardown finish within the grace period. Keep host service and receiver calls on the application Task.
/// @tparam Work Callable accepting a leading std::stop_token followed by the supplied arguments.
/// @tparam Args Types of the arguments passed to the callable after the token.
/// @param work Callable owned by the returned Task.
/// @param args Arguments copied or moved into the returned Task.
/// @return Lazy Task yielding the callable's result.
/// @throws Error With ServiceUnavailable if run outside a managed scope, or Closed if it is closing.
/// @see GetInvocationStopToken(), SubscriptionContext::RunWorker()
template<class Work, class... Args>
auto RunInvocationWorker(Work&& work, Args&&... args) {
  return detail::RunPluginWorker(std::forward<Work>(work), std::forward<Args>(args)...);
}

namespace detail {

// Host and plugins consume the same published build identifier for the shared SDK.
#ifndef HPK_SDK_ABI
#define HPK_SDK_ABI ""
#endif
#define HPK_STRINGIFY_VALUE(value) #value
#define HPK_STRINGIFY(value) HPK_STRINGIFY_VALUE(value)

inline constexpr char CppAbi[] = HPK_SDK_ABI
#if defined(_MSC_VER)
    ":msvc=" HPK_STRINGIFY(_MSVC_STL_VERSION) ":iterators=" HPK_STRINGIFY(_ITERATOR_DEBUG_LEVEL)
#if defined(_DLL)
    ":dynamic-crt"
#else
    ":static-crt"
#endif
#if defined(_DEBUG)
    ":debug"
#endif
#elif defined(_LIBCPP_VERSION)
    ":libc++=" HPK_STRINGIFY(_LIBCPP_ABI_VERSION)
#elif defined(__GLIBCXX__)
    ":libstdc++=" HPK_STRINGIFY(_GLIBCXX_USE_CXX11_ABI)
#if defined(_GLIBCXX_DEBUG)
    ":debug"
#endif
#endif
    ;

#undef HPK_STRINGIFY
#undef HPK_STRINGIFY_VALUE

inline const void* RuntimeIdentity() noexcept {
  try {
    // State binding resolves the live Runtime of the calling context, including isolated UiTest hosts.
    // Only compare the Runtime address during activation. The probe never retains it or observes state.
    huxerui::detail::StateCell<bool> probe(false);
    huxerui::detail::BindStateLifetime(probe);
    return probe.application.lock().get();
  } catch (...) {
    return nullptr;
  }
}

struct PluginContextAccess {
  static std::unique_ptr<PluginContext> Create(const hpk_plugin_context_v1& context) {
    auto settings = Decode<SettingValues, void>(std::as_bytes(std::span(context.settings.data, context.settings.size)));
    File bundle(context.bundle_directory);
    const auto directory = bundle.Child("resources");
    const auto status = directory.Stat();
    std::optional<Resources> resources;
    if (status.Succeeded()) {
      // Both execution modes create the same context before invoking the plugin's activation hook.
      resources.emplace(Resources::OpenPackage(directory));
    } else if (status.Error().code != IoErrorCode::NotFound) {
      throw Error(ErrorCode::Io, status.Error().message);
    }
    return std::unique_ptr<PluginContext>(new PluginContext(
        {context.id, context.version, context.digest},
        std::move(bundle), File(context.data_directory), std::move(settings), std::move(resources)));
  }
};

inline std::int32_t PluginStatus(const Error& error) noexcept {
  switch (error.Code()) {
    case ErrorCode::PayloadTooLarge: return HPK_PAYLOAD_TOO_LARGE;
    case ErrorCode::Protocol: return HPK_INVALID_REQUEST;
    case ErrorCode::ServiceDenied: return HPK_SERVICE_DENIED;
    case ErrorCode::ServiceUnavailable: return HPK_SERVICE_UNAVAILABLE;
    case ErrorCode::ReentrantCall: return HPK_REENTRANT_CALL;
    case ErrorCode::ReceiverClosed: return HPK_RECEIVER_CLOSED;
    case ErrorCode::ContractMismatch: return HPK_CONTRACT_MISMATCH;
    case ErrorCode::Closed: return HPK_CLOSED;
    case ErrorCode::CallbackUnavailable: return HPK_CALLBACK_UNAVAILABLE;
    case ErrorCode::Busy: return HPK_BUSY;
    case ErrorCode::Io: return HPK_IO;
    case ErrorCode::Cancelled: return HPK_CANCELLED;
    default: return HPK_PLUGIN_FAILED;
  }
}

/// Tracks one admitted worker invocation, its cooperative stop token, and background worker leases.
struct WorkerCall {
  std::stop_source stop;
  TaskHandle task;
  // Weak sentinel owned by the DispatchPlugin coroutine frame so cancellation waits for frame unwind.
  std::weak_ptr<int> running;
  std::vector<std::shared_ptr<void>> background;
  hpk_complete_v1 complete = nullptr;
  void* user = nullptr;
  bool completed = false;
  bool cancelling = false;

  void Complete(std::uint32_t status, hpk_buffer_v1 buffer) noexcept {
    if (std::exchange(completed, true)) return;
    complete(user, status, buffer);
  }

  bool HasBackgroundWork() const noexcept {
    return std::ranges::any_of(background, [](const auto& lease) { return lease.use_count() > 1; });
  }

  static void TrackBackground(void* owner, std::shared_ptr<void> lease) {
    auto& call = *static_cast<WorkerCall*>(owner);
    std::erase_if(call.background, [](const auto& active) { return active.use_count() == 1; });
    call.background.push_back(std::move(lease));
  }
};

inline Task<void> DrainWorkerCall(std::shared_ptr<WorkerCall> call) {
  while (!call->completed && (!call->running.expired() || call->HasBackgroundWork())) {
    co_await Delay(std::chrono::milliseconds(1));
  }
  call->Complete(HPK_CANCELLED, {});
}

inline void CancelWorkerCall(const std::shared_ptr<WorkerCall>& call) noexcept {
  if (!call) return;
  call->stop.request_stop();
  if (call->completed || std::exchange(call->cancelling, true)) return;
  call->task.Cancel();
  if (call->running.expired() && !call->HasBackgroundWork()) {
    call->Complete(HPK_CANCELLED, {});
    return;
  }
  try {
    (void)UseApplicationTaskScope().Launch(DrainWorkerCall(call));
  } catch (...) {
    if (call->running.expired() && !call->HasBackgroundWork()) call->Complete(HPK_CANCELLED, {});
  }
}

template<class Interface>
Task<void> DispatchPlugin(Interface& instance, const hpk_host_v1* host, std::uint64_t invocation,
                          std::uint32_t scope_id, std::uint32_t operation, Bytes request,
                          std::shared_ptr<WorkerCall> state, std::shared_ptr<int>) {
  try {
    Bytes bytes;
    {
      const auto execution = co_await CurrentTaskExecution{};
      const HostInvocation context{host, invocation, execution, scope_id};
      const Invocation call{execution, HostEndpoint(context), state.get(), nullptr, state->stop.get_token(),
                            nullptr, WorkerCall::TrackBackground};
      InvocationScope scope(call);
      bytes = co_await Contract<Interface>::Dispatch(instance, operation, std::move(request), context);
    }
    state->Complete(HPK_OK, {reinterpret_cast<const std::uint8_t*>(bytes.data()),
                             static_cast<std::uint32_t>(bytes.size())});
  } catch (const Error& error) {
    state->Complete(static_cast<std::uint32_t>(PluginStatus(error)), {});
  } catch (...) {
    state->Complete(HPK_PLUGIN_FAILED, {});
  }
}

template<void (*OnActivate)(const PluginContext&), void (*OnDeactivate)(const PluginContext&), std::size_t Count>
constexpr hpk_plugin_v1 BindPlugin(const std::array<hpk_extension_v1, Count>& extensions) noexcept {
  static_assert(Count > 0 && Count <= HPK_MAX_EXTENSIONS);
  return {
      sizeof(hpk_plugin_v1), HPK_ABI_VERSION, sizeof(hpk_plugin_context_v1),
      HPK_IN_PROCESS | (std::ranges::all_of(extensions, [](const auto& entry) { return entry.invoke != nullptr; })
          ? HPK_WORKER_PROCESS : 0u),
      CppAbi, static_cast<std::uint32_t>(Count), extensions.data(), RuntimeIdentity,
      [](const hpk_plugin_context_v1* input, void** activation) noexcept -> std::int32_t {
        *activation = nullptr;
        try {
          auto context = PluginContextAccess::Create(*input);
          if constexpr (OnActivate != nullptr) OnActivate(*context);
          *activation = context.release();
          return HPK_OK;
        } catch (const Error& error) {
          return PluginStatus(error);
        } catch (...) {
          return HPK_PLUGIN_FAILED;
        }
      },
      [](void* activation) noexcept -> std::int32_t {
        const std::unique_ptr<PluginContext> context(static_cast<PluginContext*>(activation));
        try {
          if constexpr (OnDeactivate != nullptr) OnDeactivate(*context);
          return HPK_OK;
        } catch (const Error& error) {
          return PluginStatus(error);
        } catch (...) {
          return HPK_PLUGIN_FAILED;
        }
      },
      [](const void* context) noexcept -> const void* {
        const auto* invocation = static_cast<const Invocation*>(context);
        if (invocation && invocation->find_view_endpoint) {
          // A view can compose later. Keep the host's lookup function beyond this invocation.
          native_view_endpoint_lookup.store(invocation->find_view_endpoint);
        }
        return std::exchange(synchronous_invocation, invocation);
      },
      [](const void* context) -> void* {
        return new InvocationScope(*static_cast<const Invocation*>(context));
      },
      [](void* registration) noexcept { delete static_cast<InvocationScope*>(registration); },
      [](void* call_handle) noexcept {
        if (!call_handle) return;
        CancelWorkerCall(*static_cast<std::shared_ptr<WorkerCall>*>(call_handle));
      },
      [](void* call_handle) noexcept {
        delete static_cast<std::shared_ptr<WorkerCall>*>(call_handle);
      },
  };
}

} // namespace detail

/// @brief Binds one factory to a point in the plugin's exported table.
///
/// Repeat the point to publish another factory for the same contract. Supply the factories for that
/// point in manifest order. Each instance is created and destroyed by the plugin library. If both
/// constructors are available, the one taking the shared PluginContext is used.
/// @tparam Interface Interface with a public virtual destructor and a Contract specialization.
/// @tparam Implementation Public implementation constructible from const PluginContext& or by default.
/// @param point Extension point declared in the manifest. Its identifier must refer to static storage.
/// @return Factory descriptor for use in HPK_EXPORT_PLUGIN.
template<class Interface, class Implementation>
  requires std::derived_from<Implementation, Interface> &&
           std::has_virtual_destructor_v<Interface> &&
           (std::constructible_from<Implementation, const PluginContext&> || std::default_initializable<Implementation>)
constexpr hpk_extension_v1 BindExtension(ExtensionPoint<Interface> point) noexcept {
  constexpr bool remote = requires(Interface& instance, Bytes request, detail::HostInvocation context) {
    Contract<Interface>::Dispatch(instance, std::uint32_t{}, std::move(request), context);
  };
  return {
      point.id.data(), static_cast<std::uint32_t>(point.id.size()), Contract<Interface>::Info.id.data(),
      Contract<Interface>::Info.version, Contract<Interface>::Info.fingerprint.data(),
      []([[maybe_unused]] const void* activation, void** instance) noexcept -> std::int32_t {
        *instance = nullptr;
        try {
          if constexpr (std::constructible_from<Implementation, const PluginContext&>) {
            *instance = static_cast<Interface*>(new Implementation(*static_cast<const PluginContext*>(activation)));
          } else {
            *instance = static_cast<Interface*>(new Implementation);
          }
          return HPK_OK;
        } catch (const Error& error) {
          return detail::PluginStatus(error);
        } catch (...) {
          return HPK_PLUGIN_FAILED;
        }
      },
      remote ? +[](void* instance, const hpk_host_v1* host, std::uint64_t invocation, std::uint32_t scope_id,
          std::uint32_t operation, const std::uint8_t* data, std::uint32_t size,
          hpk_complete_v1 complete, void* user, void** call_handle) noexcept -> std::int32_t {
        if constexpr (remote) {
          if (call_handle) *call_handle = nullptr;
          try {
            if (!instance || !host || host->struct_size < sizeof(hpk_host_v1) || !invocation || !complete ||
                (size && !data)) {
              return HPK_INVALID_REQUEST;
            }
            if (size > MaxPayload) return HPK_PAYLOAD_TOO_LARGE;
            Bytes request;
            if (size) {
              const auto bytes = std::as_bytes(std::span(data, size));
              request.assign(bytes.begin(), bytes.end());
            }
            auto state = std::make_shared<detail::WorkerCall>();
            state->complete = complete;
            state->user = user;
            auto running = std::make_shared<int>();
            state->running = running;
            std::unique_ptr<std::shared_ptr<detail::WorkerCall>> exported;
            if (call_handle) {
              exported = std::make_unique<std::shared_ptr<detail::WorkerCall>>(state);
              *call_handle = exported.get();
            }
            try {
              state->task = UseApplicationTaskScope().Launch(detail::DispatchPlugin<Interface>(
                  *static_cast<Interface*>(instance), host, invocation, scope_id, operation, std::move(request),
                  state, std::move(running)));
            } catch (...) {
              if (call_handle) *call_handle = nullptr;
              throw;
            }
            (void)exported.release();
            return HPK_OK;
          } catch (const Error& error) {
            return detail::PluginStatus(error);
          } catch (...) {
            return HPK_PLUGIN_FAILED;
          }
        }
        return HPK_INVALID_REQUEST;
      } : nullptr,
      [](void* instance) noexcept { delete static_cast<Interface*>(instance); },
  };
}

} // namespace huxerui::pluginkit

/// @brief Makes the plugin query symbol visible in the platform's dynamic library.
#if defined(_WIN32)
#define HPK_EXPORT __declspec(dllexport)
#else
#define HPK_EXPORT __attribute__((visibility("default")))
#endif

/// @brief Exports the package's factory table as pluginkit_query_v1. Use once at global scope.
///
/// Both hooks take const PluginContext& and return void. They run on the loading application's thread.
/// The package can run in a worker when every factory supplies a generated dispatcher.
/// @param OnActivate Initialization function, called before any instances are created, or nullptr.
/// @param OnDeactivate Cleanup function, called after all instances are destroyed, or nullptr.
/// @param ... Factory descriptors from BindExtension(). Include every factory in the manifest.
/// @see BindExtension()
/// @code{.cpp}
/// constexpr huxerui::pluginkit::ExtensionPoint<TableImporter> Importers{"example.table-importers"};
/// HPK_EXPORT_PLUGIN(nullptr, nullptr,
///     huxerui::pluginkit::BindExtension<TableImporter, CsvImporter>(Importers))
/// @endcode
#define HPK_EXPORT_PLUGIN(OnActivate, OnDeactivate, ...)                                             \
  extern "C" HPK_EXPORT const hpk_plugin_v1* HPK_CALL pluginkit_query_v1() noexcept {                  \
    static constexpr ::std::array extensions{__VA_ARGS__};                                            \
    static constexpr auto binding =                                                                  \
        ::huxerui::pluginkit::detail::BindPlugin<OnActivate, OnDeactivate>(extensions);                 \
    return &binding;                                                                                 \
  }
