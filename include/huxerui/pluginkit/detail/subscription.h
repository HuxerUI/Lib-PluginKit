#pragma once

/// @file
/// @brief Headless Subscription<T> and SubscriptionContext for both InProcess and WorkerProcess plugins.

#include <huxerui/app.h>
#include <huxerui/pluginkit/detail/extension.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace huxerui::pluginkit {

namespace detail {
struct SubscriptionAccess;
struct HostSubscriptionHandle {
  virtual ~HostSubscriptionHandle() = default;
  virtual bool IsOpen() const noexcept = 0;
  virtual Task<void> CloseAsync() = 0;
  virtual void CloseDetached() noexcept = 0;
  virtual void OnClosed(std::function<void(std::optional<Error>)> callback) = 0;
};
using SubscriptionSetup = std::function<std::function<void()>(SubscriptionContext)>;
} // namespace detail

/// @brief Plugin-side context passed to a headless Subscription runner or setup callback.
///
/// Copyable and safe to hold from plugin background threads (such as indexing, debugger, or device monitor
/// threads). Use Post() to marshal notifications onto the plugin's application thread, Launch() to run
/// managed coroutines under this subscription's scope, and RunWorker() for blocking background work tied
/// to this subscription's stop token and teardown draining.
/// @see Subscription
class SubscriptionContext {
public:
  /// @brief Creates an empty, closed context.
  SubscriptionContext() = default;

  /// @brief Returns the stop token triggered when the host closes the subscription or retires the plugin.
  /// @return Cooperative stop token bound to this subscription's lifetime.
  std::stop_token StopToken() const noexcept {
    return endpoint_ ? endpoint_->StopToken() : std::stop_token{};
  }

  /// @brief Marshals a callable onto the owning application thread. Safe to call from any thread.
  /// @param work Callable queued to the application thread; silently discarded if the subscription is closed.
  void Post(std::function<void()> work) const {
    if (endpoint_ && work) endpoint_->Post(std::move(work));
  }

  /// @brief Starts a coroutine managed by this subscription on the owning application thread.
  ///
  /// Inside the coroutine and its awaited child Tasks, GetService<T>() and GetInvocationStopToken()
  /// resolve against this subscription's scope. Closing the subscription cancels the task automatically.
  /// @param task Lazy coroutine to run under this subscription's scope.
  /// @return Handle that can cancel the launched task individually.
  /// @throws Error With Closed if the subscription is already closed.
  TaskHandle Launch(Task<void> task) const {
    if (!endpoint_) throw Error(ErrorCode::Closed, "The subscription context is closed");
    return endpoint_->Launch(std::move(task));
  }

  /// @brief Starts a coroutine from a zero-argument callable whose captures stay alive until the Task ends.
  /// @tparam Factory Invocable returning Task<void>.
  /// @param factory Callable moved into the outer coroutine frame to avoid dangling lambda captures.
  /// @return Handle that can cancel the launched task individually.
  /// @throws Error With Closed if the subscription is already closed.
  template<std::invocable Factory>
    requires std::same_as<std::invoke_result_t<Factory&>, Task<void>>
  TaskHandle Launch(Factory&& factory) const {
    return Launch(RunLaunchedFactory(std::forward<Factory>(factory)));
  }

  /// @brief Runs blocking work on a background thread tied to this subscription's stop token and teardown drain.
  /// @tparam Work Callable accepting a leading std::stop_token followed by the supplied arguments.
  /// @tparam Args Types of additional arguments forwarded to work.
  /// @param work Blocking callable executed on a worker pool thread.
  /// @param args Arguments moved or copied into the background job.
  /// @return Lazy Task yielding the callable's result.
  /// @throws Error With Closed if the subscription is already closed or stopping.
  template<class Work, class... Args>
  auto RunWorker(Work&& work, Args&&... args) const
      -> Task<std::invoke_result_t<std::decay_t<Work>&, std::stop_token, std::decay_t<Args>...>> {
    using Result = std::invoke_result_t<std::decay_t<Work>&, std::stop_token, std::decay_t<Args>...>;
    auto endpoint = endpoint_;
    if (!endpoint || endpoint->StopToken().stop_requested()) {
      throw Error(ErrorCode::Closed, "The subscription is closed");
    }
    auto lease = std::make_shared<int>();
    endpoint->TrackBackground(lease);
    struct OwnedWork {
      std::shared_ptr<int> lease;
      std::decay_t<Work> work;
      std::tuple<std::decay_t<Args>...> arguments;

      Result operator()(std::stop_token stop) {
        return std::apply([&](auto&&... values) -> Result {
          return std::invoke(work, stop, std::forward<decltype(values)>(values)...);
        }, std::move(arguments));
      }
    };
    co_return co_await huxerui::RunWorker(
        OwnedWork{std::move(lease), std::forward<Work>(work), {std::forward<Args>(args)...}},
        endpoint->StopToken());
  }

  /// @brief Ends the subscription voluntarily from the plugin side and notifies the host. Safe from any thread.
  /// @param error Optional failure reason delivered to the host's Subscription::OnClosed() callback, or std::nullopt for normal completion.
  void End(std::optional<Error> error = std::nullopt) const noexcept {
    if (endpoint_) endpoint_->End(std::move(error));
  }

private:
  template<class Factory>
  static Task<void> RunLaunchedFactory(Factory factory) {
    co_await factory();
  }

  friend struct detail::SubscriptionAccess;
  explicit SubscriptionContext(std::shared_ptr<detail::ScopeEndpoint> endpoint) : endpoint_(std::move(endpoint)) {}

  std::shared_ptr<detail::ScopeEndpoint> endpoint_;
};

/// @brief Revocable handle for a headless asynchronous subscription returning a handshake value T.
///
/// Returned by HPK_REMOTE extension methods of signature `Task<Subscription<T>>(...)`. Plugin implementations
/// construct a value with Start() or Create(); the host receives a live handle providing Value(), CloseAsync(),
/// and OnClosed(). Dropping the handle closes the subscription automatically.
/// @tparam T Supported wire value returned during the opening handshake.
/// @see SubscriptionContext
template<class T>
class Subscription {
public:
  /// @brief Creates an empty, closed handle.
  Subscription() noexcept = default;
  /// @brief Transfers ownership from another handle, leaving the source closed.
  Subscription(Subscription&& other) noexcept
      : value_(std::move(other.value_)), handle_(std::move(other.handle_)), setup_(std::move(other.setup_)) {}

  /// @brief Closes any active subscription on this handle and takes ownership from other.
  Subscription& operator=(Subscription&& other) noexcept {
    if (this != &other) {
      if (handle_) handle_->CloseDetached();
      value_ = std::move(other.value_);
      handle_ = std::move(other.handle_);
      setup_ = std::move(other.setup_);
    }
    return *this;
  }

  Subscription(const Subscription&) = delete;
  Subscription& operator=(const Subscription&) = delete;

  /// @brief Revokes callback grants and initiates closure if the subscription is still open.
  ~Subscription() {
    if (handle_) handle_->CloseDetached();
  }

  /// @brief Plugin factory: returns a handshake value and launches one coroutine managed by this subscription.
  /// @param value Handshake value encoded and returned to the host when the subscription opens.
  /// @param runner Coroutine factory invoked with the subscription's SubscriptionContext.
  /// @return Subscription descriptor returned from the plugin method.
  static Subscription Start(T value, std::function<Task<void>(SubscriptionContext)> runner) {
    return Create(std::move(value), [runner = std::move(runner)](SubscriptionContext ctx) mutable -> std::function<void()> {
      if (runner) {
        (void)ctx.Launch([runner = std::move(runner), ctx]() -> Task<void> {
          co_await runner(ctx);
        });
      }
      return {};
    });
  }

  /// @brief Plugin factory: returns a handshake value and registers a setup callback with an optional teardown hook.
  /// @param value Handshake value encoded and returned to the host when the subscription opens.
  /// @param setup Callback run on the application thread when the scope opens; its return value runs on close.
  /// @return Subscription descriptor returned from the plugin method.
  static Subscription Create(T value, std::function<std::function<void()>(SubscriptionContext)> setup) {
    Subscription sub;
    sub.value_.emplace(std::move(value));
    sub.setup_ = std::move(setup);
    return sub;
  }

  /// @brief Host API: returns the handshake value produced when the subscription opened.
  /// @return Const reference to the handshake value.
  /// @throws Error With Closed if this handle is empty.
  const T& Value() const & {
    if (!value_) throw Error(ErrorCode::Closed, "The subscription has no handshake value");
    return *value_;
  }

  /// @brief Host API: moves the handshake value out of an rvalue subscription handle.
  /// @return Rvalue reference to the handshake value.
  /// @throws Error With Closed if this handle is empty.
  T&& Value() && {
    if (!value_) throw Error(ErrorCode::Closed, "The subscription has no handshake value");
    return std::move(*value_);
  }

  /// @brief Host API: reports whether the subscription is currently open.
  bool IsOpen() const noexcept { return handle_ && handle_->IsOpen(); }
  /// @brief Host API: shorthand for IsOpen().
  explicit operator bool() const noexcept { return IsOpen(); }

  /// @brief Host API: revokes callback grants and awaits plugin-side subscription cleanup.
  Task<void> CloseAsync() {
    auto handle = std::move(handle_);
    if (handle) co_await handle->CloseAsync();
  }

  /// @brief Host API: registers a callback invoked on the host thread when this subscription closes.
  ///
  /// If the subscription is already closed, the callback runs immediately with the recorded reason.
  /// @param callback Handler receiving std::nullopt on clean plugin End(), or the closing Error.
  void OnClosed(std::function<void(std::optional<Error>)> callback) {
    if (!handle_) {
      if (callback) callback(Error(ErrorCode::Closed, "The subscription is closed"));
      return;
    }
    handle_->OnClosed(std::move(callback));
  }

private:
  friend struct detail::SubscriptionAccess;
  Subscription(std::shared_ptr<detail::HostSubscriptionHandle> handle, T value)
      : value_(std::move(value)), handle_(std::move(handle)) {}

  std::optional<T> value_;
  std::shared_ptr<detail::HostSubscriptionHandle> handle_;
  detail::SubscriptionSetup setup_;
};

/// @brief Revocable handle for a headless asynchronous subscription without a handshake value.
/// @see Subscription, SubscriptionContext
template<>
class Subscription<void> {
public:
  /// @brief Creates an empty, closed handle.
  Subscription() noexcept = default;
  /// @brief Transfers ownership from another handle, leaving the source closed.
  Subscription(Subscription&& other) noexcept
      : handle_(std::move(other.handle_)), setup_(std::move(other.setup_)) {}

  /// @brief Closes any active subscription on this handle and takes ownership from other.
  Subscription& operator=(Subscription&& other) noexcept {
    if (this != &other) {
      if (handle_) handle_->CloseDetached();
      handle_ = std::move(other.handle_);
      setup_ = std::move(other.setup_);
    }
    return *this;
  }

  Subscription(const Subscription&) = delete;
  Subscription& operator=(const Subscription&) = delete;

  /// @brief Revokes callback grants and initiates closure if the subscription is still open.
  ~Subscription() {
    if (handle_) handle_->CloseDetached();
  }

  /// @brief Plugin factory: launches one coroutine managed by this subscription.
  /// @param runner Coroutine factory invoked with the subscription's SubscriptionContext.
  /// @return Subscription descriptor returned from the plugin method.
  static Subscription Start(std::function<Task<void>(SubscriptionContext)> runner) {
    return Create([runner = std::move(runner)](SubscriptionContext ctx) mutable -> std::function<void()> {
      if (runner) {
        (void)ctx.Launch([runner = std::move(runner), ctx]() -> Task<void> {
          co_await runner(ctx);
        });
      }
      return {};
    });
  }

  /// @brief Plugin factory: registers a setup callback returning an optional teardown hook.
  /// @param setup Callback run on the application thread when the scope opens; its return value runs on close.
  /// @return Subscription descriptor returned from the plugin method.
  static Subscription Create(std::function<std::function<void()>(SubscriptionContext)> setup) {
    Subscription sub;
    sub.setup_ = std::move(setup);
    return sub;
  }

  /// @brief Host API: reports whether the subscription is currently open.
  bool IsOpen() const noexcept { return handle_ && handle_->IsOpen(); }
  /// @brief Host API: shorthand for IsOpen().
  explicit operator bool() const noexcept { return IsOpen(); }

  /// @brief Host API: revokes callback grants and awaits plugin-side subscription cleanup.
  Task<void> CloseAsync() {
    auto handle = std::move(handle_);
    if (handle) co_await handle->CloseAsync();
  }

  /// @brief Host API: registers a callback invoked on the host thread when this subscription closes.
  ///
  /// If the subscription is already closed, the callback runs immediately with the recorded reason.
  /// @param callback Handler receiving std::nullopt on clean plugin End(), or the closing Error.
  void OnClosed(std::function<void(std::optional<Error>)> callback) {
    if (!handle_) {
      if (callback) callback(Error(ErrorCode::Closed, "The subscription is closed"));
      return;
    }
    handle_->OnClosed(std::move(callback));
  }

private:
  friend struct detail::SubscriptionAccess;
  explicit Subscription(std::shared_ptr<detail::HostSubscriptionHandle> handle) : handle_(std::move(handle)) {}

  std::shared_ptr<detail::HostSubscriptionHandle> handle_;
  detail::SubscriptionSetup setup_;
};

namespace detail {

struct SubscriptionAccess {
  static SubscriptionContext MakeContext(std::shared_ptr<ScopeEndpoint> endpoint) {
    return SubscriptionContext(std::move(endpoint));
  }

  template<class T>
  static SubscriptionSetup TakeSetup(Subscription<T>& sub) {
    return std::move(sub.setup_);
  }

  template<class T>
  static T TakePluginValue(Subscription<T>& sub) {
    if (!sub.value_) throw Error(ErrorCode::PluginFailed, "The plugin returned an empty subscription");
    return std::move(*sub.value_);
  }

  template<class T>
  static Subscription<T> MakeHost(std::shared_ptr<HostSubscriptionHandle> handle, T value) {
    return Subscription<T>(std::move(handle), std::move(value));
  }

  static Subscription<void> MakeHostVoid(std::shared_ptr<HostSubscriptionHandle> handle) {
    return Subscription<void>(std::move(handle));
  }
};

/// Host-side handle for a WorkerProcess headless subscription.
class WorkerHostSubscription final : public HostSubscriptionHandle, public MountedExtensionView {
public:
  WorkerHostSubscription(std::shared_ptr<ExtensionTarget> target, std::uint32_t scope_id,
                         std::shared_ptr<CallbackScopeGrants> grants)
      : target_(std::move(target)), scope_id_(scope_id), grants_(std::move(grants)) {}

  bool IsOpen() const noexcept override { return !grants_->IsClosed(); }

  Task<void> CloseAsync() override {
    const bool already = grants_->IsClosed();
    grants_->Close(Error(ErrorCode::Closed, "The subscription was closed"));
    if (already) co_return;
    if (const auto target = target_.lock()) {
      try {
        co_await target->CloseWorkerScope(scope_id_);
      } catch (...) {
      }
    }
  }

  void CloseDetached() noexcept override {
    const bool already = grants_->IsClosed();
    grants_->Close(Error(ErrorCode::Closed, "The subscription was closed"));
    if (already) return;
    if (const auto target = target_.lock()) target->CloseWorkerScopeDetached(scope_id_);
  }

  void Close() noexcept override {
    grants_->Close(Error(ErrorCode::Closed, "The extension handle was closed"));
  }

  void OnClosed(std::function<void(std::optional<Error>)> callback) override {
    grants_->SetOnClosed(std::move(callback));
  }

private:
  std::weak_ptr<ExtensionTarget> target_;
  std::uint32_t scope_id_;
  std::shared_ptr<CallbackScopeGrants> grants_;
};

/// Host-side handle for an InProcess headless subscription.
class LocalHostSubscription final : public HostSubscriptionHandle {
public:
  LocalHostSubscription(std::shared_ptr<MountedExtensionView> owner, std::shared_ptr<CallbackScopeGrants> grants)
      : owner_(std::move(owner)), grants_(std::move(grants)) {}

  bool IsOpen() const noexcept override { return !grants_->IsClosed(); }

  Task<void> CloseAsync() override {
    grants_->Close(Error(ErrorCode::Closed, "The subscription was closed"));
    if (owner_) co_await owner_->CloseAsync();
  }

  void CloseDetached() noexcept override {
    grants_->Close(Error(ErrorCode::Closed, "The subscription was closed"));
    if (owner_) owner_->Close();
  }

  void OnClosed(std::function<void(std::optional<Error>)> callback) override {
    grants_->SetOnClosed(std::move(callback));
  }

private:
  std::shared_ptr<MountedExtensionView> owner_;
  std::shared_ptr<CallbackScopeGrants> grants_;
};

/// Worker-side state retained by worker_server::Instance for one headless Subscription.
class WorkerSubscriptionEndpoint final : public ScopeEndpoint,
                                         public std::enable_shared_from_this<WorkerSubscriptionEndpoint> {
public:
  explicit WorkerSubscriptionEndpoint(TaskScope tasks) : tasks_(std::move(tasks)) {}

  void Bind(const hpk_host_v1* host, std::uint64_t scope_token) {
    invocation_.host = host;
    invocation_.id = scope_token;
  }

  void SetOnClose(std::function<void()> on_close) {
    std::lock_guard lock(mutex_);
    if (!open_) {
      if (on_close) on_close();
      return;
    }
    on_close_ = std::move(on_close);
  }

  bool IsOpen() const noexcept { return open_.load(); }

  void CloseFromWorker() noexcept {
    open_.store(false);
    stop_.request_stop();
    CleanupOnAppThread();
  }

  // Wait briefly for cooperative RunWorker jobs to release their leases before the worker destroys the instance.
  void DrainBackground() noexcept {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (HasBackground() && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }

  Task<Bytes> Call(std::uint32_t slot, ContractInfo contract, std::uint32_t operation, Bytes payload,
                   std::shared_ptr<CallGrants> stream_grants = {}) override {
    if (!open_.load()) {
      throw Error(slot ? ErrorCode::ReceiverClosed : ErrorCode::Closed, "The subscription is closed");
    }
    const auto endpoint = HostEndpoint::Mounted(invocation_, slot);
    co_return co_await AwaitCallback<Bytes>([&](CallbackCompletion<Bytes> complete) {
      endpoint.Start(contract, operation, payload, {}, std::move(complete),
                     stream_grants ? DispatchPluginStream : nullptr, stream_grants.get());
      return std::function<void()>{};
    });
  }

  Task<IoResult<Bytes>> Stream(std::uint32_t slot, std::uint32_t operation, std::size_t count, Bytes payload) override {
    if (!open_.load()) co_return IoResult<Bytes>::Failure({IoErrorCode::Io, "The subscription is closed"});
    co_return co_await WorkerStreams::StreamFromView(invocation_, slot, operation, count, std::move(payload));
  }

  std::stop_token StopToken() const noexcept override { return stop_.get_token(); }

  void Post(std::function<void()> work) const override {
    if (!open_.load()) return;
    auto weak = weak_from_this();
    try {
      tasks_.Post([weak = std::move(weak), work = std::move(work)]() mutable {
        const auto self = weak.lock();
        if (!self || !self->open_.load()) return;
        work();
      });
    } catch (...) {
    }
  }

  TaskHandle Launch(Task<void> task) const override {
    if (!open_.load()) throw Error(ErrorCode::Closed, "The subscription is closed");
    auto self = std::const_pointer_cast<WorkerSubscriptionEndpoint>(shared_from_this());
    std::uint64_t task_id = 0;
    {
      std::lock_guard lock(self->mutex_);
      task_id = ++self->next_task_id_;
    }
    // Guard against synchronous coroutine completion inside Launch() so finished handles are never leaked.
    auto done = std::make_shared<std::atomic_bool>(false);
    auto handle = tasks_.Launch([self, task_id, done, task = std::move(task)]() mutable -> Task<void> {
      struct Cleanup {
        std::shared_ptr<WorkerSubscriptionEndpoint> owner;
        std::uint64_t id;
        std::shared_ptr<std::atomic_bool> done;
        ~Cleanup() {
          done->store(true);
          std::lock_guard lock(owner->mutex_);
          owner->active_tasks_.erase(id);
        }
      } cleanup{self, task_id, done};
      try {
        const auto execution = co_await CurrentTaskExecution{};
        const HostInvocation host_inv{self->invocation_.host, self->invocation_.id, execution};
        const Invocation call{execution, HostEndpoint::Mounted(host_inv, 0), self.get(), nullptr,
                              self->stop_.get_token(), nullptr, TrackLease};
        InvocationScope scope(call);
        co_await std::move(task);
      } catch (const Error& error) {
        if (self->open_.load() && error.Code() != ErrorCode::Cancelled && error.Code() != ErrorCode::Closed) {
          self->End(error);
        }
      } catch (const std::exception& error) {
        if (self->open_.load()) self->End(Error(ErrorCode::PluginFailed, error.what()));
      } catch (...) {
        if (self->open_.load()) self->End(Error(ErrorCode::PluginFailed, "Subscription task failed"));
      }
    });
    if (done->load()) return handle;
    std::lock_guard lock(self->mutex_);
    if (!self->open_.load()) {
      handle.Cancel();
      return handle;
    }
    if (!done->load()) self->active_tasks_.emplace(task_id, handle);
    return handle;
  }

  void TrackBackground(std::shared_ptr<void> lease) const override {
    auto self = std::const_pointer_cast<WorkerSubscriptionEndpoint>(shared_from_this());
    std::lock_guard lock(self->mutex_);
    std::erase_if(self->background_, [](const auto& item) { return item.use_count() == 1; });
    self->background_.push_back(std::move(lease));
  }

  void End(std::optional<Error> error) const noexcept override {
    auto self = std::const_pointer_cast<WorkerSubscriptionEndpoint>(shared_from_this());
    if (!self->open_.exchange(false)) return;
    self->stop_.request_stop();
    const auto host = self->invocation_.host;
    const auto token = self->invocation_.id;
    auto notify = [self, host, token, error = std::move(error)] {
      self->CleanupOnAppThread();
      if (host && host->end_scope && token) {
        if (error) {
          const std::string_view msg(error->what());
          host->end_scope(token, static_cast<std::uint32_t>(error->Code()),
                          {reinterpret_cast<const std::uint8_t*>(msg.data()), static_cast<std::uint32_t>(msg.size())});
        } else {
          host->end_scope(token, 0, {});
        }
      }
    };
    try {
      self->tasks_.Post(std::move(notify));
    } catch (...) {
    }
  }

private:
  void CleanupOnAppThread() noexcept {
    std::map<std::uint64_t, TaskHandle> tasks;
    std::function<void()> on_close;
    {
      std::lock_guard lock(mutex_);
      tasks.swap(active_tasks_);
      on_close = std::exchange(on_close_, {});
    }
    for (auto& [id, task] : tasks) task.Cancel();
    if (on_close) {
      try {
        on_close();
      } catch (...) {
      }
    }
  }

  bool HasBackground() const noexcept {
    std::lock_guard lock(mutex_);
    return std::ranges::any_of(background_, [](const auto& item) { return item.use_count() > 1; });
  }

  static void TrackLease(void* owner, std::shared_ptr<void> lease) {
    static_cast<WorkerSubscriptionEndpoint*>(owner)->TrackBackground(std::move(lease));
  }

  TaskScope tasks_;
  HostInvocation invocation_;
  std::stop_source stop_;
  std::atomic_bool open_{true};
  mutable std::mutex mutex_;
  std::uint64_t next_task_id_ = 0;
  std::map<std::uint64_t, TaskHandle> active_tasks_;
  std::vector<std::shared_ptr<void>> background_;
  std::function<void()> on_close_;
};

struct RetainedWorkerSubscription {
  std::shared_ptr<WorkerSubscriptionEndpoint> endpoint;

  static void HPK_CALL Release(void* raw) noexcept {
    auto* box = static_cast<RetainedWorkerSubscription*>(raw);
    if (box && box->endpoint) {
      box->endpoint->CloseFromWorker();
      box->endpoint->DrainBackground();
    }
    delete box;
  }

  static std::int32_t HPK_CALL IsOpen(const void* raw) noexcept {
    const auto* box = static_cast<const RetainedWorkerSubscription*>(raw);
    return box && box->endpoint && box->endpoint->IsOpen() ? 1 : 0;
  }
};

template<class T, class Interface, class OpenFn>
Task<Bytes> DispatchWorkerSubscription(HostInvocation invocation, OpenFn open_fn) {
  auto endpoint = std::make_shared<WorkerSubscriptionEndpoint>(UseApplicationTaskScope());
  auto box = std::make_unique<RetainedWorkerSubscription>(RetainedWorkerSubscription{endpoint});
  std::uint64_t scope_token = 0;
  const auto status = invocation.host->retain_scope(invocation.id, invocation.scope_id, box.get(),
      RetainedWorkerSubscription::Release, RetainedWorkerSubscription::IsOpen, &scope_token);
  if (status) throw Error(static_cast<ErrorCode>(status), "The worker could not retain the plugin subscription");
  (void)box.release();
  endpoint->Bind(invocation.host, scope_token);
  try {
    auto sub = co_await open_fn(endpoint);
    auto setup = SubscriptionAccess::TakeSetup(sub);
    if (setup) {
      auto on_close = setup(SubscriptionAccess::MakeContext(endpoint));
      if (on_close) endpoint->SetOnClose(std::move(on_close));
    }
    if constexpr (std::is_void_v<T>) {
      co_return Bytes{};
    } else {
      auto value = SubscriptionAccess::TakePluginValue(sub);
      co_return Encode<Interface>(value);
    }
  } catch (...) {
    endpoint->CloseFromWorker();
    endpoint->DrainBackground();
    throw;
  }
}

template<class T, class Interface, class Encode>
Task<Subscription<T>> OpenRemoteSubscription(std::shared_ptr<ExtensionTarget> target, std::uint32_t operation,
                                             Encode encode, std::shared_ptr<CallGrants> grants,
                                             bool concurrent = false) {
  target->Check();
  auto scope_grants = std::make_shared<CallbackScopeGrants>(grants);
  auto reply = co_await target->OpenWorkerSubscription(operation, encode(), scope_grants, concurrent);
  try {
    auto handle = std::make_shared<WorkerHostSubscription>(target, reply.scope_id, scope_grants);
    if constexpr (std::is_void_v<T>) {
      if (!reply.payload.empty()) throw Error(ErrorCode::Protocol, "A void subscription returned a payload");
      target->MountView(handle);
      co_return SubscriptionAccess::MakeHostVoid(std::move(handle));
    } else {
      auto value = Decode<T, Interface>(reply.payload);
      target->MountView(handle);
      co_return SubscriptionAccess::MakeHost<T>(std::move(handle), std::move(value));
    }
  } catch (...) {
    scope_grants->Close();
    target->CloseWorkerScopeDetached(reply.scope_id);
    throw;
  }
}

template<class T, class Invoke>
Task<Subscription<T>> OpenLocalSubscription(std::shared_ptr<ExtensionTarget> target, Invoke invoke,
                                            std::shared_ptr<CallGrants> grants, bool concurrent = false) {
  target->Check();
  auto scope_grants = std::make_shared<CallbackScopeGrants>(grants);
  auto opening = target->BeginLocalSubscription(scope_grants);
  try {
    auto work = std::make_shared<Invoke>(std::move(invoke));
    auto result = std::make_shared<std::optional<Subscription<T>>>();
    co_await target->CallLocal([work, result, endpoint = opening.endpoint](void* object, auto) -> Task<void> {
      result->emplace(co_await (*work)(object, endpoint));
    }, {}, concurrent);
    auto setup = SubscriptionAccess::TakeSetup(**result);
    opening.start([setup = std::move(setup)](const std::shared_ptr<ScopeEndpoint>& ep) -> std::function<void()> {
      return setup ? setup(SubscriptionAccess::MakeContext(ep)) : std::function<void()>{};
    });
    auto handle = std::make_shared<LocalHostSubscription>(opening.owner, scope_grants);
    if constexpr (std::is_void_v<T>) {
      co_return SubscriptionAccess::MakeHostVoid(std::move(handle));
    } else {
      co_return SubscriptionAccess::MakeHost<T>(std::move(handle), SubscriptionAccess::TakePluginValue(**result));
    }
  } catch (...) {
    opening.cancel();
    scope_grants->Close();
    throw;
  }
}

} // namespace detail
} // namespace huxerui::pluginkit
