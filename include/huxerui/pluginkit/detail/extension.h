#pragma once

/// @file
/// @brief Execution modes and shared implementation of typed extension and service handles.

#include <huxerui/app.h>
#include <huxerui/pluginkit/detail/streams.h>
#include <huxerui/pluginkit/detail/platform.h>

#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>
#include <tuple>
#include <type_traits>

namespace huxerui::pluginkit {

/// @brief Execution location selected by the host when approving a plugin package.
enum class ExecutionMode {
  /// Loads the plugin library into the host and invokes its C++ implementation directly.
  /// Requires the host's C++ SDK and active HuxerUI application. Faults can affect the host process.
  InProcess,
  /// Loads the plugin library into a separate HuxerUI worker process and invokes its generated bindings over IPC.
  /// The worker runs under the host's user account.
  WorkerProcess
};

namespace detail {

using ServiceDispatch = std::function<Task<Bytes>(std::uint32_t, Bytes, HostInvocation)>;

template<class Interface>
ServiceDispatch BindCallback(std::shared_ptr<Interface> implementation) {
  if (!implementation) return {};
  if constexpr (requires(Bytes bytes, HostInvocation host) {
        Contract<Interface>::Dispatch(*implementation, 0u, std::move(bytes), host);
      }) {
    return [implementation = std::move(implementation)](std::uint32_t operation, Bytes request, HostInvocation host) {
      return Contract<Interface>::Dispatch(*implementation, operation, std::move(request), host);
    };
  } else {
    return {};
  }
}

/// Dispatches a host-initiated stream request back to plugin-owned AsyncInputStream / AsyncOutputStream grants.
inline std::int32_t HPK_CALL DispatchPluginStream(void* user, std::uint32_t slot, std::uint32_t operation,
    std::uint32_t maximum_bytes, hpk_buffer_v1 payload, hpk_complete_v1 complete, void* complete_user) noexcept {
  if (!user || !slot || !complete || (payload.size && !payload.data)) return HPK_INVALID_REQUEST;
  auto* grants = static_cast<CallGrants*>(user);
  try {
    Bytes data;
    if (payload.size) {
      const auto view = std::as_bytes(std::span(payload.data, payload.size));
      data.assign(view.begin(), view.end());
    }
    auto owner = grants->shared_from_this();
    (void)UseApplicationTaskScope().Launch(
        [owner = std::move(owner), slot, operation, maximum_bytes, data = std::move(data),
         complete, complete_user]() mutable -> Task<void> {
          auto report_error = [&](IoErrorCode code, std::string_view message) {
            complete(complete_user, static_cast<std::uint32_t>(code) + 1u,
                     {reinterpret_cast<const std::uint8_t*>(message.data()),
                      static_cast<std::uint32_t>(message.size())});
          };
          try {
            if (operation == HPK_READ_STREAM) {
              auto result = co_await owner->ReadAsync(slot, maximum_bytes);
              if (result.Succeeded()) {
                const auto& bytes = result.Value();
                complete(complete_user, 0, {reinterpret_cast<const std::uint8_t*>(bytes.data()),
                                            static_cast<std::uint32_t>(bytes.size())});
              } else {
                report_error(result.Error().code, result.Error().message);
              }
            } else if (operation == HPK_WRITE_STREAM) {
              auto result = co_await owner->WriteAsync(slot, std::move(data));
              if (result.Succeeded()) complete(complete_user, 0, {});
              else report_error(result.Error().code, result.Error().message);
            } else if (operation == HPK_CLOSE_STREAM) {
              auto result = co_await owner->CloseAsync(slot);
              if (result.Succeeded()) complete(complete_user, 0, {});
              else report_error(result.Error().code, result.Error().message);
            } else {
              report_error(IoErrorCode::Io, "Invalid stream operation");
            }
          } catch (...) {
            report_error(IoErrorCode::Io, "Plugin stream operation failed");
          }
        });
    return HPK_OK;
  } catch (...) {
    return HPK_PLUGIN_FAILED;
  }
}

template<class Interface>
void GrantReceiver(CallGrants& grants, std::uint32_t slot, std::shared_ptr<Interface> implementation) {
  grants.Add(slot, ReceiverRegistration{Contract<Interface>::Info, std::move(implementation),
      [](void* object, std::uint32_t operation, Bytes request) {
        return Contract<Interface>::Dispatch(*static_cast<Interface*>(object), operation, std::move(request), {});
      }});
}

// Callback proxies hold weak references. The active call owns its granted endpoints.
struct LocalInvocation : std::enable_shared_from_this<LocalInvocation> {
  TaskExecution execution;
  TaskScope tasks;
  std::thread::id app_thread;
  std::stop_source stop;
  std::shared_ptr<void> services;
  std::shared_ptr<CallGrants> grants;
  std::optional<ErrorCode> interruption;
  std::function<void()> cancel_callback;
  std::vector<std::shared_ptr<void>> background;
  void* (*enter_callback)(TaskExecution) = nullptr;
  void (*leave_callback)(void*) = nullptr;
};

/// Retained scope (View mount or headless Subscription) tracked by its extension target.
class MountedExtensionView {
public:
  virtual ~MountedExtensionView() = default;
  virtual void Close() noexcept = 0;
  virtual Task<void> CloseAsync() {
    Close();
    co_return;
  }
};

#if HPK_PLATFORM_IOS
/// Owns the connected sockets until XPC and RemoteRender take their respective endpoints.
class IOSRenderEndpoint {
public:
  IOSRenderEndpoint();
  ~IOSRenderEndpoint();
  IOSRenderEndpoint(const IOSRenderEndpoint&) = delete;
  IOSRenderEndpoint& operator=(const IOSRenderEndpoint&) = delete;

  int TakeLocal() noexcept;
  int Peer() const noexcept { return peer_; }
  void ClosePeer() noexcept;

private:
  int local_ = -1;
  int peer_ = -1;
};
#endif

/// Owns the callback grants and cancellation signal for a single retained scope (View mount or Subscription).
struct CallbackScopeGrants {
  explicit CallbackScopeGrants(std::shared_ptr<CallGrants> grants)
      : grants(grants ? grants->CopyForScope() : std::make_shared<CallGrants>(0, HPK_MAX_SCOPE_CALLBACKS)) {}

  ~CallbackScopeGrants() { Close(); }

  /// Revokes access and wakes host callbacks waiting on this scope.
  void Close(std::optional<Error> reason = std::nullopt) noexcept {
    if (grants) grants->Revoke();
    stop.request_stop();
    std::function<void(std::optional<Error>)> callback;
    {
      std::lock_guard lock(mutex_);
      if (closed_) return;
      closed_ = true;
      close_reason_ = std::move(reason);
      callback = std::exchange(on_closed_, {});
    }
    if (callback) {
      try {
        callback(close_reason_);
      } catch (...) {
      }
    }
  }

  bool IsClosed() const noexcept {
    std::lock_guard lock(mutex_);
    return closed_;
  }

  void SetOnClosed(std::function<void(std::optional<Error>)> callback) {
    bool already_closed = false;
    std::optional<Error> reason;
    {
      std::lock_guard lock(mutex_);
      already_closed = closed_;
      if (already_closed) reason = close_reason_;
      else on_closed_ = std::move(callback);
    }
    if (already_closed && callback) callback(std::move(reason));
  }

  const std::shared_ptr<CallGrants> grants;
  std::stop_source stop;
#if HPK_PLATFORM_IOS
  std::shared_ptr<IOSRenderEndpoint> render_endpoint;
#endif

private:
  mutable std::mutex mutex_;
  bool closed_ = false;
  std::optional<Error> close_reason_;
  std::function<void(std::optional<Error>)> on_closed_;
};

using ViewCallbackGrants = CallbackScopeGrants;

class ExtensionTarget {
public:
  using LocalWork = std::function<Task<void>(void*, std::shared_ptr<LocalInvocation>)>;
  using LocalSubscriptionSetup = std::function<std::function<void()>(const std::shared_ptr<ScopeEndpoint>&)>;

  struct LocalSubscriptionOpening {
    std::shared_ptr<ScopeEndpoint> endpoint;
    std::shared_ptr<MountedExtensionView> owner;
    std::function<void(LocalSubscriptionSetup)> start;
    std::function<void()> cancel;
  };

  struct WorkerSubscriptionReply {
    std::uint32_t scope_id = 0;
    Bytes payload;
  };

  virtual ~ExtensionTarget() = default;
  virtual ExecutionMode Mode() const noexcept = 0;
  virtual void Check() const = 0;
  virtual void Release() noexcept = 0;
  virtual void* BorrowLocal();
  virtual void CallLocal(const std::function<void(void*)>& work, std::shared_ptr<CallGrants> grants,
                         bool concurrent = false, std::stop_token stop = {}, bool allow_background = false);
  virtual Task<void> CallLocal(LocalWork work, std::shared_ptr<CallGrants> grants, bool concurrent = false);
  virtual Bytes CallWorkerSync(std::uint32_t operation, Bytes request, std::shared_ptr<CallGrants> grants,
                               bool concurrent = false, std::stop_token stop = {});
  virtual Task<Bytes> CallWorker(std::uint32_t operation, Bytes request, std::shared_ptr<CallGrants> grants,
                                 bool concurrent = false);

  /// Registers grants for this mount/scope and opens it through the multiplexed channel.
  virtual Task<Bytes> OpenWorkerView(std::uint32_t operation, Bytes request, std::shared_ptr<CallbackScopeGrants> scope_grants);

  /// Opens a headless worker Subscription and returns both its host-assigned scope ID and encoded handshake reply.
  virtual Task<WorkerSubscriptionReply> OpenWorkerSubscription(std::uint32_t operation, Bytes request,
                                                               std::shared_ptr<CallbackScopeGrants> scope_grants,
                                                               bool concurrent = false);

  /// Requests graceful closure of a retained worker scope without closing the extension handle.
  virtual Task<void> CloseWorkerScope(std::uint32_t scope_id);
  virtual void CloseWorkerScopeDetached(std::uint32_t scope_id) noexcept;

  /// Dispatches an approved service from a mounted in-process view or subscription on the application thread.
  virtual Task<Bytes> CallViewService(ContractInfo, std::uint32_t, Bytes, std::shared_ptr<CallGrants> = {});

  /// Opens a headless in-process Subscription tracked by LocalPlugin.
  virtual LocalSubscriptionOpening BeginLocalSubscription(std::shared_ptr<CallbackScopeGrants> scope_grants);

  /// Creates an in-process scope endpoint bound to an extension target and receiver/stream grants (used by Views).
  virtual std::shared_ptr<ScopeEndpoint> CreateLocalViewScope(std::shared_ptr<CallbackScopeGrants> scope_grants);

  /// Records a weak reference while the composition owns the mount.
  void MountView(const std::shared_ptr<MountedExtensionView>& view) {
    std::erase_if(views_, [](const auto& item) { return item.expired(); });
    views_.push_back(view);
  }

protected:
  void CloseViews() noexcept {
    auto views = std::exchange(views_, {});
    for (const auto& entry : views) {
      if (auto view = entry.lock()) view->Close();
    }
  }

private:
  std::vector<std::weak_ptr<MountedExtensionView>> views_;
};

class CallbackScope {
public:
  explicit CallbackScope(TaskExecution execution);
  ~CallbackScope();
  CallbackScope(const CallbackScope&) = delete;
  CallbackScope& operator=(const CallbackScope&) = delete;

private:
  TaskExecution execution_;
};

template<class Result, class Invoke>
Task<void> CompleteLocalCallback(std::shared_ptr<LocalInvocation> invocation, Invoke invoke,
                                 CallbackCompletion<Result> complete) {
  std::optional work(std::move(invoke));
  try {
    auto scope = std::unique_ptr<void, void(*)(void*)>(
        invocation->enter_callback(co_await CurrentTaskExecution{}), invocation->leave_callback);
    // Completion can resume the plugin immediately. Release the endpoint and reentry guard first.
    const auto release = [&] {
      work.reset();
      scope.reset();
    };
    if constexpr (std::is_void_v<Result>) {
      co_await (*work)();
      release();
      complete.Complete();
    } else {
      auto result = co_await (*work)();
      release();
      complete.Complete(std::move(result));
    }
  } catch (...) {
    work.reset();
    complete.Fail(std::current_exception());
  }
}

template<class Result, class Invoke>
Task<Result> InvokeLocalCallback(std::shared_ptr<LocalInvocation> invocation, Invoke invoke) {
  if (invocation->cancel_callback) throw Error(ErrorCode::Busy, "The invocation already has an active callback");
  struct ClearCallback {
    std::shared_ptr<LocalInvocation> invocation;
    ~ClearCallback() { invocation->cancel_callback = {}; }
  } clear{invocation};
  auto start = [invocation, invoke = std::move(invoke)](auto complete) mutable {
    const auto task = invocation->tasks.Launch(CompleteLocalCallback<Result>(invocation, std::move(invoke), complete));
    invocation->cancel_callback = [task, complete] {
      task.Cancel();
      complete.Fail(std::make_exception_ptr(Error(ErrorCode::Closed, "The plugin call is closing")));
    };
    return std::function<void()>([task] { task.Cancel(); });
  };
  co_return co_await AwaitCallback<Result>(std::move(start));
}

inline std::shared_ptr<LocalInvocation> RequireLocalInvocation(const std::weak_ptr<LocalInvocation>& weak,
                                                               const TaskExecution& execution) {
  auto call = weak.lock();
  if (!call || call->interruption || !call->grants || !SameExecution(execution, call->execution)) {
    throw Error(ErrorCode::ReceiverClosed, "The receiver is outside its owning invocation");
  }
  return call;
}

template<class Work, class... Args>
auto RunPluginWorker(Work work, Args... args)
    -> Task<std::invoke_result_t<Work&, std::stop_token, Args...>> {
  using Result = std::invoke_result_t<Work&, std::stop_token, Args...>;
  const auto& invocation = FindInvocation(co_await CurrentTaskExecution{});
  struct OwnedWork {
    std::shared_ptr<int> lease;
    Work work;
    std::tuple<Args...> arguments;

    Result operator()(std::stop_token stop) {
      return std::apply([&](auto&&... values) -> Result {
        return std::invoke(work, stop, std::forward<decltype(values)>(values)...);
      }, std::move(arguments));
    }
  };
  if (!invocation.find_service) {
    if (invocation.stop.stop_requested()) throw Error(ErrorCode::Closed, "The plugin call is closing");
    auto lease = std::make_shared<int>();
    if (invocation.track_background) invocation.track_background(invocation.services, lease);
    auto owned = OwnedWork{std::move(lease), std::move(work), {std::move(args)...}};
    co_return co_await RunWorker(std::move(owned), invocation.stop);
  }
  auto& call = *static_cast<LocalInvocation*>(invocation.services);
  if (call.interruption) throw Error(ErrorCode::Closed, "The plugin call is closing");
  // HuxerUI may cancel the awaiting coroutine before a running native job exits. Its captures own the lease.
  auto lease = std::make_shared<int>();
  std::erase_if(call.background, [](const auto& active) { return active.use_count() == 1; });
  call.background.push_back(lease);
  auto owned = OwnedWork{std::move(lease), std::move(work), {std::move(args)...}};
  co_return co_await RunWorker(std::move(owned), call.stop.get_token());
}

template<class Interface>
std::shared_ptr<Interface> LocalReceiver(const std::shared_ptr<LocalInvocation>& invocation, std::uint32_t slot) {
  if (!invocation->grants->Has(slot)) return {};
  return std::make_shared<typename Contract<Interface>::Callback>(invocation, slot);
}

template<class Result, class Interface, class Method, class... Args>
Task<Result> InvokeReceiver(std::weak_ptr<LocalInvocation> local, std::uint32_t slot, std::optional<HostEndpoint> worker,
                            std::uint32_t operation, Method method, Args... args) {
  if (worker) {
    co_return co_await InvokeHost<Result, Interface>(*worker, Contract<Interface>::Info, operation, EncodeArguments<Interface>(args...));
  }
  auto call = RequireLocalInvocation(local, co_await CurrentTaskExecution{});
  auto access = call->grants->AcquireReceiver(slot, Contract<Interface>::Info);
  co_return co_await InvokeLocalCallback<Result>(std::move(call),
      [access = std::move(access), method, ...args = std::move(args)]() mutable {
        auto& receiver = *static_cast<Interface*>(access.template Get<ReceiverRegistration>().implementation.get());
        return std::invoke(method, receiver, std::move(args)...);
      });
}

template<class Result, class Interface, class Method, class... Args>
Task<Result> InvokeService(std::uint32_t operation, Method method, Args... args) {
  if (auto view = CurrentViewEndpoint()) {
    auto result = co_await view->Call(0, Contract<Interface>::Info, operation, EncodeArguments<Interface>(args...));
    co_return DecodeResult<Result, Interface>(result);
  }
  const auto& invocation = FindInvocation(co_await CurrentTaskExecution{});
  auto service = ResolveService<Interface>(invocation);
  if (service.worker) {
    co_return co_await InvokeHost<Result, Interface>(*service.worker, Contract<Interface>::Info, operation, EncodeArguments<Interface>(args...));
  }
  auto call = static_cast<LocalInvocation*>(invocation.services)->shared_from_this();
  auto access = call->grants ? call->grants->AcquireService() : CallGrants::Access{};
  co_return co_await InvokeLocalCallback<Result>(std::move(call),
      [access = std::move(access), target = std::move(service.local), method, ...args = std::move(args)]() mutable {
        return std::invoke(method, *target, std::move(args)...);
      });
}

// Header-only stream adapters for in-process HostService calls: plugin modules link HuxerUI without the
// host's libhuxerui_pluginkit static library, and InvokeLocalCallback already owns the reentry CallbackScope.
inline AsyncInputStream LocalServiceInput(const std::shared_ptr<CallGrants>& grants, std::uint32_t slot,
                                          TaskExecution execution) {
  return AsyncInputStream::FromReader(
      [weak = std::weak_ptr(grants), slot, execution](std::stop_token stop, std::size_t count) -> Task<IoResult<Bytes>> {
        const auto current = co_await CurrentTaskExecution{};
        CheckAsyncStream(execution, current, stop);
        auto owner = weak.lock();
        if (!owner) throw Error(ErrorCode::Closed, "The stream is outside its owning invocation");
        co_return co_await owner->ReadAsync(slot, count);
      });
}

inline AsyncOutputStream LocalServiceOutput(const std::shared_ptr<CallGrants>& grants, std::uint32_t slot,
                                            TaskExecution execution) {
  const auto weak = std::weak_ptr(grants);
  return AsyncOutputStream::FromWriter(
      [weak, slot, execution](std::stop_token stop, Bytes bytes) -> Task<IoResult<void>> {
        const auto current = co_await CurrentTaskExecution{};
        CheckAsyncStream(execution, current, stop);
        auto owner = weak.lock();
        if (!owner) throw Error(ErrorCode::Closed, "The stream is outside its owning invocation");
        co_return co_await owner->WriteAsync(slot, std::move(bytes));
      },
      [weak, slot, execution](std::stop_token stop) -> Task<IoResult<void>> {
        const auto current = co_await CurrentTaskExecution{};
        CheckAsyncStream(execution, current, stop);
        auto owner = weak.lock();
        if (!owner) throw Error(ErrorCode::Closed, "The stream is outside its owning invocation");
        co_return co_await owner->CloseAsync(slot);
      });
}

template<class Result, class Interface, class Encode, class InvokeLocalFn>
Task<Result> InvokeServiceWithStreams(std::uint32_t operation, Encode encode, InvokeLocalFn invoke_local,
                                      std::shared_ptr<CallGrants> stream_grants) {
  const RevokeGrants revoke{stream_grants};
  if (auto view = CurrentViewEndpoint()) {
    auto result = co_await view->Call(0, Contract<Interface>::Info, operation, encode(), stream_grants);
    stream_grants->Complete();
    co_return DecodeResult<Result, Interface>(result);
  }
  const auto& invocation = FindInvocation(co_await CurrentTaskExecution{});
  auto service = ResolveService<Interface>(invocation);
  if (service.worker) {
    if constexpr (std::is_void_v<Result>) {
      co_await InvokeHost<void, Interface>(
          *service.worker, Contract<Interface>::Info, operation, encode(), stream_grants, DispatchPluginStream);
      stream_grants->Complete();
      co_return;
    } else {
      auto result = co_await InvokeHost<Result, Interface>(
          *service.worker, Contract<Interface>::Info, operation, encode(), stream_grants, DispatchPluginStream);
      stream_grants->Complete();
      co_return result;
    }
  }
  auto call = static_cast<LocalInvocation*>(invocation.services)->shared_from_this();
  auto access = call->grants ? call->grants->AcquireService() : CallGrants::Access{};
  auto invoke_wrapped = [access = std::move(access), target = std::move(service.local),
                         invoke_local = std::move(invoke_local), stream_grants]() mutable -> Task<Result> {
    const auto execution = co_await CurrentTaskExecution{};
    if constexpr (std::is_void_v<Result>) {
      co_await invoke_local(*target, stream_grants, execution);
      stream_grants->Complete();
    } else {
      auto value = co_await invoke_local(*target, stream_grants, execution);
      stream_grants->Complete();
      co_return value;
    }
  };
  co_return co_await InvokeLocalCallback<Result>(std::move(call), std::move(invoke_wrapped));
}

template<class Result, class Interface, class Encode, class Invoke>
Result InvokeServiceSync(std::uint32_t operation, Encode encode, Invoke invoke) {
  const auto& invocation = FindSynchronousInvocation();
  auto service = ResolveService<Interface>(invocation);
  if (service.worker) {
    auto response = service.worker->StartSync(Contract<Interface>::Info, operation, encode());
    return DecodeResult<Result, Interface>(response);
  }
  const auto& call = *static_cast<LocalInvocation*>(invocation.services);
  auto access = call.grants ? call.grants->AcquireService() : CallGrants::Access{};
  if (call.app_thread == std::thread::id{} || std::this_thread::get_id() == call.app_thread) {
    const std::unique_ptr<void, void(*)(void*)> scope(call.enter_callback({}), call.leave_callback);
    return invoke(*service.local);
  }
  // Background-thread in-process sync call: marshal the HostService call onto the host application thread.
  struct SyncReply {
    std::mutex mutex;
    std::condition_variable ready;
    bool done = false;
    std::exception_ptr error;
    std::conditional_t<std::is_void_v<Result>, bool, std::optional<Result>> value{};
  };
  auto reply = std::make_shared<SyncReply>();
  struct DropGuard {
    explicit DropGuard(std::shared_ptr<SyncReply> r) : reply(std::move(r)) {}
    DropGuard(const DropGuard&) = delete;
    DropGuard& operator=(const DropGuard&) = delete;
    std::shared_ptr<SyncReply> reply;
    ~DropGuard() {
      std::lock_guard lock(reply->mutex);
      if (!reply->done) {
        reply->error = std::make_exception_ptr(Error(ErrorCode::Closed, "The host service scope is closed"));
        reply->done = true;
        reply->ready.notify_one();
      }
    }
  };
  auto guard = std::make_shared<DropGuard>(reply);
  try {
    call.tasks.Post([guard = std::move(guard), &call, &service, &invoke] {
      auto& r = *guard->reply;
      try {
        const std::unique_ptr<void, void(*)(void*)> scope(call.enter_callback({}), call.leave_callback);
        if constexpr (std::is_void_v<Result>) {
          invoke(*service.local);
        } else {
          r.value.emplace(invoke(*service.local));
        }
      } catch (...) {
        r.error = std::current_exception();
      }
      std::lock_guard lock(r.mutex);
      r.done = true;
      r.ready.notify_one();
    });
  } catch (...) {
    throw Error(ErrorCode::Closed, "The host service scope is closed");
  }
  std::unique_lock lock(reply->mutex);
  reply->ready.wait(lock, [&] { return reply->done; });
  if (reply->error) std::rethrow_exception(reply->error);
  if constexpr (!std::is_void_v<Result>) return std::move(*reply->value);
}

template<class Result, class Interface, class Encode>
Task<Result> InvokeWorker(std::shared_ptr<ExtensionTarget> target, std::uint32_t operation, Encode encode,
                          std::shared_ptr<CallGrants> grants, bool concurrent = false) {
  target->Check();
  co_return DecodeResult<Result, Interface>(co_await target->CallWorker(operation, encode(), std::move(grants), concurrent));
}

template<class Result, class Invoke>
Task<Result> InvokeLocal(std::shared_ptr<ExtensionTarget> target, Invoke invoke, std::shared_ptr<CallGrants> grants,
                         bool concurrent = false) {
  // The native invocation can own move-only arguments. The scheduled work is a copyable handle to that state.
  auto work = std::make_shared<Invoke>(std::move(invoke));
  if constexpr (std::is_void_v<Result>) {
    co_await target->CallLocal([work](void* object, auto invocation) {
      return (*work)(object, std::move(invocation));
    }, std::move(grants), concurrent);
  } else {
    auto result = std::make_shared<std::optional<Result>>();
    co_await target->CallLocal([work, result](void* object, auto invocation) {
      return (*work)(object, std::move(invocation), result);
    }, std::move(grants), concurrent);
    co_return std::move(**result);
  }
}

template<class Result>
Task<void> StoreLocalResult(Task<Result> call, std::shared_ptr<std::optional<Result>> result) {
  result->emplace(co_await std::move(call));
}

template<class Result, class Invoke>
Result InvokeLocalSync(ExtensionTarget& target, Invoke invoke, std::shared_ptr<CallGrants> grants = {},
                       bool concurrent = false, std::stop_token stop = {}, bool allow_background = false) {
  if constexpr (std::is_void_v<Result>) {
    target.CallLocal(invoke, std::move(grants), concurrent, std::move(stop), allow_background);
  } else {
    std::optional<Result> result;
    target.CallLocal([&](void* object) { result.emplace(invoke(object)); }, std::move(grants),
                     concurrent, std::move(stop), allow_background);
    return std::move(*result);
  }
}

} // namespace detail

/// @brief Typed access to a host service published only for in-process callers.
///
/// Resolve the service from a synchronous managed invocation. HPK_REMOTE contracts provide a generated
/// specialization whose Task methods also resolve services from an asynchronous invocation, mounted view,
/// or headless subscription.
/// @tparam Interface Service interface with a Contract specialization.
/// @see GetService(), PluginManager::ProvideService()
template<class Interface>
class ServiceHandle {
public:
  /// @brief Resolves the granted service and exposes its native C++ interface.
  /// @return Shared pointer that keeps the implementation alive for the member access. Use it within the invocation.
  /// @throws Error With ServiceUnavailable outside a managed invocation, CallbackUnavailable in a managed Task,
  /// ServiceDenied without a grant, ContractMismatch for a different service contract, or UnsupportedMode if
  /// the endpoint belongs to a worker.
  std::shared_ptr<Interface> operator->() const {
    auto service = detail::ResolveService<Interface>(detail::FindSynchronousInvocation());
    if (!service.local) throw Error(ErrorCode::UnsupportedMode, "The service requires an in-process caller");
    return std::move(service.local);
  }
};

} // namespace huxerui::pluginkit
