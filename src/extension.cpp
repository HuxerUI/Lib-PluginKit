#include "extension.h"
#include "plugin_events.h"
#include "plugin_module.h"
#include "run_transport.h"
#include "worker_process.h"

#include <algorithm>
#include <deque>
#include <map>

namespace huxerui::pluginkit::detail {

const RegisteredService& RequireHostService(std::span<const RegisteredService> services, ContractInfo contract) {
  const auto service = std::ranges::find(services, contract.id, &RegisteredService::id);
  if (service == services.end()) throw Error(ErrorCode::ServiceDenied, "Host service is not authorized for this package");
  if (ContractInfo{service->id, service->version, service->fingerprint} != contract) {
    throw Error(ErrorCode::ContractMismatch, "Host service contract does not match");
  }
  return *service;
}

namespace {

Error Closed() { return Error(ErrorCode::Closed, "The extension instance is closed"); }
Error Expired() { return Error(ErrorCode::DeadlineExceeded, "The plugin call exceeded its deadline"); }

std::shared_ptr<CallGrants> RequireStream(const std::weak_ptr<CallGrants>& weak) {
  auto stream = weak.lock();
  if (!stream) throw Error(ErrorCode::Closed, "The stream is outside its owning invocation");
  return stream;
}

void CheckDeadline(Deadline deadline) {
  if (std::chrono::steady_clock::now() >= deadline) throw Expired();
}

std::chrono::milliseconds Remaining(Deadline deadline) {
  const auto remaining = deadline - std::chrono::steady_clock::now();
  if (remaining <= Deadline::duration::zero()) throw Expired();
  return std::chrono::ceil<std::chrono::milliseconds>(remaining);
}

// Bridges host-initiated stream reads/writes back to plugin-owned CallGrants for InProcess View/Subscription HostService calls.
struct LocalStreamTableBinding {
  explicit LocalStreamTableBinding(std::shared_ptr<CallGrants> grants) : grants(std::move(grants)) {}
  std::shared_ptr<CallGrants> grants;
  std::atomic_bool active{true};
};

std::mutex local_stream_bindings_mutex;
std::uint64_t next_local_stream_binding = 0;
std::map<std::uint64_t, std::shared_ptr<LocalStreamTableBinding>> local_stream_bindings;

std::uint32_t HPK_CALL LocalServiceStreamCallback(std::uint64_t token, std::uint32_t slot, std::uint32_t operation,
    std::uint32_t count, hpk_buffer_v1 payload, hpk_complete_v1 complete, void* user) noexcept {
  std::shared_ptr<LocalStreamTableBinding> binding;
  {
    std::lock_guard lock(local_stream_bindings_mutex);
    if (const auto found = local_stream_bindings.find(token); found != local_stream_bindings.end()) {
      binding = found->second;
    }
  }
  if (!binding || !binding->active.load() || !binding->grants) return static_cast<std::uint32_t>(ErrorCode::Closed);
  const auto status = DispatchPluginStream(binding->grants.get(), slot, operation, count, payload, complete, user);
  return status == HPK_OK ? 0u : static_cast<std::uint32_t>(ErrorCode::Io);
}

constexpr hpk_host_v1 LocalStreamTable{sizeof(hpk_host_v1), nullptr, LocalServiceStreamCallback, nullptr, nullptr};

Task<Bytes> InvokeLocalServiceDispatch(ServiceDispatch call, std::uint32_t operation, Bytes payload,
                                       std::shared_ptr<CallGrants> stream_grants) {
  const auto execution = co_await CurrentTaskExecution{};
  CallbackScope scope(execution);
  if (!stream_grants) {
    co_return co_await call(operation, std::move(payload), HostInvocation{nullptr, 0, execution, 0});
  }
  auto binding = std::make_shared<LocalStreamTableBinding>(std::move(stream_grants));
  std::uint64_t token = 0;
  {
    std::lock_guard lock(local_stream_bindings_mutex);
    token = ++next_local_stream_binding;
    local_stream_bindings.emplace(token, binding);
  }
  struct Unbind {
    std::shared_ptr<LocalStreamTableBinding> binding;
    std::uint64_t token;
    ~Unbind() {
      binding->active.store(false);
      std::lock_guard lock(local_stream_bindings_mutex);
      local_stream_bindings.erase(token);
    }
  } unbind{binding, token};
  co_return co_await call(operation, std::move(payload), HostInvocation{&LocalStreamTable, token, execution, 0});
}

class LocalViewScopeEndpoint final : public ScopeEndpoint {
public:
  LocalViewScopeEndpoint(const std::shared_ptr<ExtensionTarget>& target,
                         std::shared_ptr<CallbackScopeGrants> scope_grants)
      : target_(target), scope_grants_(std::move(scope_grants)) {}

  Task<Bytes> Call(std::uint32_t slot, ContractInfo contract, std::uint32_t operation, Bytes payload,
                   std::shared_ptr<CallGrants> stream_grants = {}) override {
    const auto target = target_.lock();
    if (!target) throw Error(ErrorCode::Closed, "The plugin view has been released");
    if (slot == 0) {
      if (scope_grants_ && scope_grants_->IsClosed()) throw Error(ErrorCode::Closed, "The plugin view is closed");
      auto access = (scope_grants_ && scope_grants_->grants)
          ? scope_grants_->grants->AcquireService() : CallGrants::Access{};
      co_return co_await target->CallViewService(contract, operation, std::move(payload), std::move(stream_grants));
    }
    if (!scope_grants_ || scope_grants_->IsClosed() || !scope_grants_->grants) {
      throw Error(ErrorCode::ReceiverClosed, "The plugin view receiver is closed");
    }
    auto access = scope_grants_->grants->AcquireReceiver(slot, contract);
    const auto receiver = access.Get<ReceiverRegistration>();
    CallbackScope scope(co_await CurrentTaskExecution{});
    co_return co_await receiver.dispatch(receiver.implementation.get(), operation, std::move(payload));
  }

  Task<IoResult<Bytes>> Stream(std::uint32_t slot, std::uint32_t operation, std::size_t count, Bytes payload) override {
    if (!scope_grants_ || scope_grants_->IsClosed() || !scope_grants_->grants) {
      co_return IoResult<Bytes>::Failure({IoErrorCode::Io, "The plugin view stream is closed"});
    }
    CallbackScope scope(co_await CurrentTaskExecution{});
    if (operation == HPK_READ_STREAM) co_return co_await scope_grants_->grants->ReadAsync(slot, count);
    if (operation == HPK_WRITE_STREAM) {
      auto res = co_await scope_grants_->grants->WriteAsync(slot, std::move(payload));
      co_return res.Succeeded() ? IoResult<Bytes>(Bytes{}) : IoResult<Bytes>::Failure(res.Error());
    }
    auto res = co_await scope_grants_->grants->CloseAsync(slot);
    co_return res.Succeeded() ? IoResult<Bytes>(Bytes{}) : IoResult<Bytes>::Failure(res.Error());
  }

private:
  std::weak_ptr<ExtensionTarget> target_;
  std::shared_ptr<CallbackScopeGrants> scope_grants_;
};

struct RemoteInstance {
  std::shared_ptr<Worker> worker;
  std::uint32_t id;
};

class WorkerExtension final : public ExtensionTarget, public std::enable_shared_from_this<WorkerExtension> {
public:
  WorkerExtension(WorkerStarter start,
                  std::chrono::milliseconds timeout, std::stop_token admission, Bytes factory,
                  std::thread::id app_thread)
      : start_(std::move(start)), timeout_(timeout), admission_(admission), factory_(std::move(factory)),
        app_thread_(app_thread) {}

  ExecutionMode Mode() const noexcept override { return ExecutionMode::WorkerProcess; }

  void Check() const override {
    if (released_ || admission_.stop_requested()) throw Closed();
    std::lock_guard lock(mutex_);
    if (instance_ && !instance_->worker->Available()) throw Closed();
  }

  void Release() noexcept override {
    if (released_.exchange(true)) return;
    CloseViews();
    RetireWhenIdle();
  }

  Bytes CallWorkerSync(std::uint32_t operation, Bytes request, std::shared_ptr<CallGrants> grants,
                       bool concurrent = false, std::stop_token stop = {}) override {
    return Invoke(operation, std::move(request), true, concurrent, std::move(stop), std::move(grants));
  }

  Task<Bytes> CallWorker(std::uint32_t operation, Bytes request, std::shared_ptr<CallGrants> grants,
                         bool concurrent = false) override {
    RejectServiceReentry(co_await CurrentTaskExecution{});
    auto work = [self = shared_from_this(), operation, request = std::move(request), grants = std::move(grants),
                 concurrent](std::stop_token stop) mutable {
      return self->Invoke(operation, std::move(request), false, concurrent, stop, std::move(grants));
    };
    co_return co_await RunTransport(std::move(work));
  }

  Task<Bytes> OpenWorkerView(std::uint32_t operation, Bytes request,
                             std::shared_ptr<CallbackScopeGrants> scope_grants) override {
    RejectServiceReentry(co_await CurrentTaskExecution{});
    auto work = [self = shared_from_this(), operation, request = std::move(request),
                 scope_grants = std::move(scope_grants)](std::stop_token stop) mutable {
      return self->InvokeWithScope(operation, std::move(request), false, true, stop, {}, scope_grants).payload;
    };
    co_return co_await RunTransport(std::move(work));
  }

  Task<WorkerSubscriptionReply> OpenWorkerSubscription(std::uint32_t operation, Bytes request,
                                                       std::shared_ptr<CallbackScopeGrants> scope_grants,
                                                       bool concurrent = false) override {
    RejectServiceReentry(co_await CurrentTaskExecution{});
    auto work = [self = shared_from_this(), operation, request = std::move(request),
                 scope_grants = std::move(scope_grants), concurrent](std::stop_token stop) mutable {
      return self->InvokeWithScope(operation, std::move(request), false, concurrent, stop, {}, scope_grants);
    };
    co_return co_await RunTransport(std::move(work));
  }

  Task<void> CloseWorkerScope(std::uint32_t scope_id) override {
    RejectServiceReentry(co_await CurrentTaskExecution{});
    auto work = [self = shared_from_this(), scope_id](std::stop_token stop) {
      self->SendCloseScope(scope_id, stop);
    };
    co_await RunTransport(std::move(work));
  }

  void CloseWorkerScopeDetached(std::uint32_t scope_id) noexcept override {
    try {
      std::thread([self = shared_from_this(), scope_id] {
        try {
          self->SendCloseScope(scope_id, {});
        } catch (...) {
        }
      }).detach();
    } catch (...) {
    }
  }

private:
  void RetireWhenIdle() noexcept {
    std::optional<RemoteInstance> instance;
    {
      std::lock_guard lock(mutex_);
      if (!released_ || calls_ != 0) return;
      instance = std::exchange(instance_, {});
    }
    if (!instance) return;
    try {
      Retire(*instance);
    } catch (...) {
      instance->worker->Abort(Error(ErrorCode::Io, "Cannot schedule worker instance cleanup"));
    }
  }

  static void Retire(RemoteInstance instance) {
    std::thread([instance = std::move(instance)] {
      try {
        if (instance.worker->Connected()) {
          instance.worker->Request({.code = static_cast<std::uint32_t>(Command::Close), .instance = instance.id}, DefaultTimeout);
        }
      } catch (const Error& error) {
        if (error.Code() != ErrorCode::Closed) instance.worker->Abort(error);
      } catch (...) {
        instance.worker->Abort(Error(ErrorCode::Io, "Cannot release the worker instance"));
      }
    }).detach();
  }

  RemoteInstance EnsureInstance(Deadline deadline, bool synchronous, std::stop_token stop) {
    std::unique_lock lock(mutex_);
    if (synchronous && creating_) throw Error(ErrorCode::Busy, "The worker instance is being created");
    if (!ready_.wait_until(lock, stop, deadline, [&] { return !creating_; })) {
      if (stop.stop_requested()) throw Error(ErrorCode::Cancelled, "Extension creation was cancelled");
      throw Expired();
    }
    if (released_ || admission_.stop_requested()) throw Closed();
    if (instance_) {
      if (!instance_->worker->Available()) throw Closed();
      return *instance_;
    }
    creating_ = true;
    lock.unlock();
    const auto finish = [&] {
      creating_ = false;
      ready_.notify_all();
    };
    try {
      auto [worker, started] = start_(deadline, stop);
      worker->Activate(deadline, stop, started, !synchronous);
      const auto reply = worker->Request({.code = static_cast<std::uint32_t>(Command::Create), .payload = factory_}, Remaining(deadline),
                                         stop, !synchronous);
      RemoteInstance created{std::move(worker), reply.instance};
      lock.lock();
      if (released_ || admission_.stop_requested()) {
        lock.unlock();
        if (created.worker->Connected()) {
          try {
            Retire(created);
          } catch (...) {
            created.worker->Abort(Error(ErrorCode::Io, "Cannot schedule worker instance cleanup"));
          }
        }
        throw Closed();
      }
      instance_ = created;
      finish();
      return created;
    } catch (...) {
      if (!lock.owns_lock()) lock.lock();
      finish();
      throw;
    }
  }

  void SendCloseScope(std::uint32_t scope_id, std::stop_token stop) {
    std::optional<RemoteInstance> instance;
    {
      std::lock_guard lock(mutex_);
      instance = instance_;
    }
    if (!instance || !instance->worker->Available() || !instance->worker->Connected()) return;
    instance->worker->UnregisterScope(scope_id, Error(ErrorCode::Closed, "The plugin scope was closed"));
    Frame frame{};
    frame.code = static_cast<std::uint32_t>(Command::CloseScope);
    frame.instance = instance->id;
    frame.scope = scope_id;
    (void)instance->worker->Request(std::move(frame), DefaultTimeout, stop);
  }

  Bytes Invoke(std::uint32_t operation, Bytes request, bool synchronous, bool concurrent,
               std::stop_token stop, std::shared_ptr<CallGrants> grants,
               const std::shared_ptr<CallbackScopeGrants>& scope_grants = {}) {
    return InvokeWithScope(operation, std::move(request), synchronous, concurrent, stop, std::move(grants),
                           scope_grants).payload;
  }

  WorkerSubscriptionReply InvokeWithScope(std::uint32_t operation, Bytes request, bool synchronous, bool concurrent,
                                          std::stop_token stop, std::shared_ptr<CallGrants> grants,
                                          const std::shared_ptr<CallbackScopeGrants>& scope_grants = {}) {
    const RevokeGrants revoke{grants};
    Check();
    if (request.size() > MaxPayload) throw Error(ErrorCode::PayloadTooLarge, "Request exceeds the byte limit");
    const auto deadline = std::chrono::steady_clock::now() + timeout_;
    const bool on_app_thread = synchronous && std::this_thread::get_id() == app_thread_;
    const bool allow_callbacks = synchronous && !on_app_thread;
    // Same-handle concurrency gate: serial calls acquire exclusive access and set waiting_serial_ so continuous
    // HPK_CONCURRENT traffic cannot starve a queued serialized operation. Synchronous calls on the host
    // application thread fail fast with Busy to avoid blocking the UI thread on Tasks that need it; background
    // threads queue and run concurrently just like async calls.
    {
      std::unique_lock lock(mutex_);
      if (on_app_thread) {
        if (!concurrent) {
          if (serial_active_ || concurrent_active_ > 0 || waiting_serial_ > 0) {
            throw Error(ErrorCode::Busy, "The extension handle has an active invocation");
          }
        } else {
          if (serial_active_ || waiting_serial_ > 0) {
            throw Error(ErrorCode::Busy, "The extension handle has an active serialized invocation");
          }
        }
      } else if (!concurrent) {
        ++waiting_serial_;
        struct ReleaseWaiter {
          std::size_t& count;
          ~ReleaseWaiter() { --count; }
        } waiter{waiting_serial_};
        if (!ready_.wait_until(lock, stop, deadline, [&] {
              return released_ || admission_.stop_requested() || (!serial_active_ && concurrent_active_ == 0);
            })) {
          if (stop.stop_requested()) throw Error(ErrorCode::Cancelled, "The call was cancelled");
          throw Expired();
        }
      } else {
        if (!ready_.wait_until(lock, stop, deadline, [&] {
              return released_ || admission_.stop_requested() || (!serial_active_ && waiting_serial_ == 0);
            })) {
          if (stop.stop_requested()) throw Error(ErrorCode::Cancelled, "The call was cancelled");
          throw Expired();
        }
      }
      if (released_ || admission_.stop_requested()) throw Closed();
      if (!concurrent) serial_active_ = true;
      else ++concurrent_active_;
      ++calls_;
    }
    struct Finish {
      WorkerExtension& extension;
      bool concurrent;
      ~Finish() {
        {
          std::lock_guard lock(extension.mutex_);
          if (!concurrent) extension.serial_active_ = false;
          else --extension.concurrent_active_;
          --extension.calls_;
        }
        extension.ready_.notify_all();
        extension.RetireWhenIdle();
      }
    } finish{*this, concurrent};
    const auto instance = EnsureInstance(deadline, on_app_thread, stop);
    if (released_ || admission_.stop_requested()) throw Closed();
#if HPK_PLATFORM_IOS
    struct PendingRender {
      Worker& worker;
      std::uint64_t token = 0;
      ~PendingRender() { if (token) worker.CloseRenderEndpoint(token); }
    } render{*instance.worker};
    if (scope_grants && scope_grants->render_endpoint) {
      auto& endpoint = *scope_grants->render_endpoint;
      render.token = instance.worker->OpenRenderEndpoint(endpoint.Peer(), deadline, stop);
      endpoint.ClosePeer();
      // The existing View invocation carries the one-shot XPC endpoint token in place of a socket pathname.
      Writer endpoint_request;
      endpoint_request.Array(2);
      endpoint_request.Text(std::to_string(render.token));
      endpoint_request.Blob(request);
      request = std::move(endpoint_request).Finish();
    }
#endif
    std::uint32_t scope_id = 0;
    if (scope_grants) {
      scope_id = instance.worker->RegisterScope(instance.id, scope_grants);
    }
    Frame frame{};
    frame.code = static_cast<std::uint32_t>(Command::Invoke);
    frame.instance = instance.id;
    frame.operation = operation;
    frame.scope = scope_id;
    frame.payload = std::move(request);
    frame.SetSynchronous(synchronous);
    frame.SetAllowCallbacks(allow_callbacks);
    try {
      auto reply = instance.worker->Request(std::move(frame), Remaining(deadline), stop, !on_app_thread, grants);
      return {scope_id, std::move(reply.payload)};
    } catch (...) {
      if (scope_id) instance.worker->UnregisterScope(scope_id);
      throw;
    }
  }

  const WorkerStarter start_;
  const std::chrono::milliseconds timeout_;
  const std::stop_token admission_;
  const Bytes factory_;
  const std::thread::id app_thread_;
  std::atomic_bool released_{false};
  mutable std::mutex mutex_;
  std::condition_variable_any ready_;
  std::optional<RemoteInstance> instance_;
  bool creating_ = false;
  bool serial_active_ = false;
  std::size_t concurrent_active_ = 0;
  std::size_t waiting_serial_ = 0;
  std::size_t calls_ = 0;
};

struct LocalCall;

struct LocalInstance {
  LocalInstance(std::string point, std::uint32_t ordinal) : point(std::move(point)), ordinal(ordinal) {}

  const std::string point;
  const std::uint32_t ordinal;
  void* object = nullptr;
  const hpk_extension_v1* factory = nullptr;
  std::atomic_bool released{false};
  bool borrowed = false;
  bool synchronous = false;
  bool serial_active = false;
  std::size_t concurrent_active = 0;
  std::deque<std::shared_ptr<LocalCall>> queued;

  void Close() noexcept {
    if (object) factory->close(std::exchange(object, nullptr));
  }
  ~LocalInstance() { Close(); }
};

struct CallExecution {};

struct LocalCall : LocalInvocation {
  explicit LocalCall(CallbackCompletion<void> complete) : complete(std::move(complete)) {}
  std::shared_ptr<LocalInstance> instance;
  ExtensionTarget::LocalWork work;
  CallbackCompletion<void> complete;
  Deadline deadline;
  bool concurrent = false;
  bool started = false;
  TaskHandle timer;
  TaskHandle task;
  std::weak_ptr<CallExecution> running;
};

struct LocalViewScopeEntry {
  std::weak_ptr<LocalInstance> instance;
  std::weak_ptr<CallbackScopeGrants> grants;
};

} // namespace

class LocalSubscription;

class LocalPlugin : public std::enable_shared_from_this<LocalPlugin> {
public:
  LocalPlugin(TaskScope tasks, std::thread::id app_thread, std::function<const hpk_plugin_v1&()> load,
              PluginStartup startup, std::vector<RegisteredService> services, LocalStarter start,
              std::shared_ptr<PluginRun> run)
      : tasks(std::move(tasks)), app_thread_(app_thread), load_(std::move(load)), startup_(std::move(startup)),
        services_(std::move(services)), start_(std::move(start)), run_(std::move(run)) {}

  ~LocalPlugin() {
    for (const auto& entry : view_scopes_) {
      if (const auto scope = entry.grants.lock()) scope->Close();
    }
    view_scopes_.clear();
    if (!activation_) return;
    for (const auto& instance : instances) instance->Close();
    binding_->deactivate(activation_);
  }

  void Check(const LocalInstance& instance) const {
    if (closing || instance.released) throw Closed();
  }

  void* Ensure(LocalInstance& instance) {
    Check(instance);
    if (instance.object) return instance.object;
    if (!activation_) Activate();
    instance.factory = FindExtension(*binding_, instance.point, instance.ordinal);
    if (!instance.factory) throw Error(ErrorCode::NotFound, "The plugin has no such factory at this extension point");
    const auto status = instance.factory->create(activation_, &instance.object);
    if (status != HPK_OK) {
      instance.Close();
      CheckPluginStatus(status);
    }
    if (!instance.object) throw Error(ErrorCode::Protocol, "The plugin returned an empty instance");
    return instance.object;
  }

  void ValidateFactories() {
    for (const auto& entry : startup_.extensions) {
      LocalInstance instance(entry.point, entry.ordinal);
      (void)Ensure(instance);
    }
  }

  void* Borrow(const std::shared_ptr<LocalInstance>& instance) {
    instance->borrowed = true;
    auto keep_alive = instance;
    auto* object = Ensure(*keep_alive);
    Check(*keep_alive);
    return object;
  }

  void CallSync(const std::shared_ptr<LocalInstance>& instance, const std::function<void(void*)>& work,
                Deadline deadline, std::shared_ptr<CallGrants> grants, bool concurrent = false,
                std::stop_token stop = {}, bool allow_background = false) {
    if (std::this_thread::get_id() != app_thread_) {
      CallSyncFromBackground(instance, work, deadline, std::move(grants), concurrent, std::move(stop), allow_background);
      return;
    }
    const RevokeGrants revoke{std::move(grants)};
    RejectServiceReentry();
    Check(*instance);
    if (!concurrent) {
      if (instance->serial_active || instance->concurrent_active > 0 || instance->synchronous ||
          !instance->queued.empty()) {
        throw Error(ErrorCode::Busy, "The in-process extension handle has an active call");
      }
    } else {
      if (instance->serial_active || instance->synchronous || !instance->queued.empty()) {
        throw Error(ErrorCode::Busy, "The in-process extension handle has an active serialized call");
      }
    }
    if (concurrent) ++instance->concurrent_active;
    else instance->synchronous = true;
    ++sync_count_;
    struct Finish {
      LocalPlugin& plugin;
      LocalInstance& instance;
      bool concurrent;
      ~Finish() {
        if (concurrent) --instance.concurrent_active;
        else instance.synchronous = false;
        --plugin.sync_count_;
        plugin.StartNext(instance);
        plugin.Sweep();
      }
    } finish{*this, *instance, concurrent};
    auto* object = Ensure(*instance);
    CheckDeadline(deadline);
    auto local = NewInvocation();
    local->grants = revoke.grants;
    const Invocation invocation{{}, {}, local.get(), FindService, std::move(stop), FindViewEndpointInEnvironment};
    const auto previous = binding_->set_invocation(&invocation);
    struct Restore {
      const hpk_plugin_v1& binding;
      const void* previous;
      ~Restore() { binding.set_invocation(previous); }
    } restore{*binding_, previous};
    if (revoke.grants) revoke.grants->SetDeadline(deadline);
    try {
      const SynchronousStreamScope scope(revoke.grants.get());
      work(object);
    } catch (const Error&) {
      throw;
    } catch (...) {
      throw Error(ErrorCode::PluginFailed, "The plugin implementation failed");
    }
    CheckDeadline(deadline);
    if (revoke.grants) revoke.grants->Complete();
  }

  void CallSyncFromBackground(const std::shared_ptr<LocalInstance>& instance, const std::function<void(void*)>& work,
                              Deadline deadline, std::shared_ptr<CallGrants> grants, bool concurrent,
                              std::stop_token stop, bool allow_background) {
    const RevokeGrants revoke{std::move(grants)};
    if (stop.stop_requested()) throw Error(ErrorCode::Cancelled, "The call was cancelled");
    Check(*instance);
    CheckDeadline(deadline);
    if (allow_background) {
      struct Gate {
        std::mutex mutex;
        std::condition_variable ready;
        TaskHandle handle;
        bool launched = false;
        bool cancel_requested = false;
        bool acquired = false;
        bool failed = false;
        std::exception_ptr error;
        void* object = nullptr;
        const hpk_plugin_v1* binding = nullptr;
        std::shared_ptr<LocalInvocation> local;
        std::shared_ptr<int> lease;
        std::optional<CallbackCompletion<void>> release;

        void FailIfPending(ErrorCode code, const char* msg) noexcept {
          std::lock_guard lock(mutex);
          if (!acquired && !failed) {
            error = std::make_exception_ptr(Error(code, msg));
            failed = true;
            ready.notify_one();
          }
        }
      };
      auto gate = std::make_shared<Gate>();
      struct DropGuard {
        DropGuard(std::shared_ptr<Gate> g, std::stop_token t) : gate(std::move(g)), stop(std::move(t)) {}
        DropGuard(const DropGuard&) = delete;
        DropGuard& operator=(const DropGuard&) = delete;
        std::shared_ptr<Gate> gate;
        std::stop_token stop;
        ~DropGuard() {
          if (gate) {
            const bool cancelled = stop.stop_requested();
            gate->FailIfPending(cancelled ? ErrorCode::Cancelled : ErrorCode::Closed,
                                cancelled ? "The call was cancelled" : "The extension instance is closed");
          }
        }
      };
      std::stop_callback cancel_watch(stop, [tasks = tasks, gate] {
        bool cancel_now = false;
        TaskHandle handle;
        {
          std::lock_guard lock(gate->mutex);
          gate->cancel_requested = true;
          cancel_now = gate->launched && !gate->acquired && !gate->failed;
          if (cancel_now) handle = gate->handle;
        }
        if (cancel_now) {
          try {
            tasks.Post([handle] { handle.Cancel(); });
          } catch (...) {
          }
        }
      });
      auto post_guard = std::make_shared<DropGuard>(gate, stop);
      try {
        tasks.Post([plugin = shared_from_this(), instance, gate, deadline, concurrent, stop,
                    post_guard = std::move(post_guard)]() mutable {
          post_guard->gate.reset();
          {
            std::lock_guard lock(gate->mutex);
            if (gate->cancel_requested || stop.stop_requested()) {
              gate->error = std::make_exception_ptr(Error(ErrorCode::Cancelled, "The call was cancelled"));
              gate->failed = true;
              gate->ready.notify_one();
              return;
            }
          }
          auto coro_guard = std::make_shared<DropGuard>(gate, stop);
          try {
            auto handle = plugin->tasks.Launch([plugin, instance, gate, deadline, concurrent, stop,
                                                coro_guard = std::move(coro_guard)]() mutable -> Task<void> {
              try {
                co_await AwaitCallback<void>([&](CallbackCompletion<void> complete) {
                  auto call = plugin->NewInvocation<LocalCall>(std::move(complete));
                  call->instance = instance;
                  call->deadline = deadline;
                  call->concurrent = concurrent;
                  call->work = [plugin, gate, stop](void* object, std::shared_ptr<LocalInvocation> local) -> Task<void> {
                    co_await AwaitCallback<void>([&](CallbackCompletion<void> release) {
                      std::lock_guard lock(gate->mutex);
                      if (gate->cancel_requested || stop.stop_requested()) {
                        gate->error = std::make_exception_ptr(Error(ErrorCode::Cancelled, "The call was cancelled"));
                        gate->failed = true;
                        gate->ready.notify_one();
                        release.Complete();
                        return std::function<void()>{};
                      }
                      auto lease = std::make_shared<int>();
                      local->background.push_back(lease);
                      gate->object = object;
                      gate->binding = plugin->binding_;
                      gate->local = local;
                      gate->lease = std::move(lease);
                      gate->release.emplace(std::move(release));
                      gate->acquired = true;
                      gate->ready.notify_one();
                      return std::function<void()>{};
                    });
                  };
                  plugin->Schedule(call);
                  return [plugin, call] { plugin->Interrupt(call, ErrorCode::Cancelled); };
                });
              } catch (...) {
                std::lock_guard lock(gate->mutex);
                if (!gate->acquired && !gate->failed) {
                  gate->error = std::current_exception();
                  gate->failed = true;
                  gate->ready.notify_one();
                }
              }
              coro_guard->gate.reset();
            });
            bool cancel_now = false;
            {
              std::lock_guard lock(gate->mutex);
              gate->handle = handle;
              gate->launched = true;
              cancel_now = (gate->cancel_requested || stop.stop_requested()) && !gate->acquired && !gate->failed;
            }
            if (cancel_now) handle.Cancel();
          } catch (...) {
            std::lock_guard lock(gate->mutex);
            if (!gate->acquired && !gate->failed) {
              gate->error = std::current_exception();
              gate->failed = true;
              gate->ready.notify_one();
            }
          }
        });
      } catch (...) {
        throw Closed();
      }
      {
        std::unique_lock lock(gate->mutex);
        gate->ready.wait(lock, [&] { return gate->acquired || gate->failed; });
        if (gate->failed) std::rethrow_exception(gate->error);
      }
      struct ReleaseGate {
        std::shared_ptr<Gate> gate;
        ~ReleaseGate() {
          gate->lease.reset();
          if (gate->release) gate->release->Complete();
        }
      } release_gate{gate};
      auto local = NewInvocation();
      local->grants = revoke.grants;
      if (revoke.grants) revoke.grants->SetDeadline(deadline);
      const Invocation invocation{{}, {}, local.get(), FindService, stop, FindViewEndpointInEnvironment};
      const auto previous = gate->binding->set_invocation(&invocation);
      struct Restore {
        const hpk_plugin_v1& binding;
        const void* previous;
        ~Restore() { binding.set_invocation(previous); }
      } restore{*gate->binding, previous};
      try {
        const SynchronousStreamScope scope(revoke.grants.get());
        work(gate->object);
      } catch (const Error&) {
        throw;
      } catch (...) {
        throw Error(ErrorCode::PluginFailed, "The plugin implementation failed");
      }
      CheckDeadline(deadline);
      if (revoke.grants) revoke.grants->Complete();
      return;
    }

    // Ordinary non-concurrent sync call from a background thread: marshal execution onto the host application thread
    // through the instance queue so single-threaded plugin instances stay thread-safe.
    struct Gate {
      std::mutex mutex;
      std::condition_variable ready;
      TaskHandle handle;
      bool launched = false;
      bool cancel_requested = false;
      bool started = false;
      bool done = false;
      std::exception_ptr error;

      void FailIfPending(ErrorCode code, const char* msg) noexcept {
        std::lock_guard lock(mutex);
        if (!done) {
          error = std::make_exception_ptr(Error(code, msg));
          done = true;
          ready.notify_one();
        }
      }
    };
    auto gate = std::make_shared<Gate>();
    struct DropGuard {
      DropGuard(std::shared_ptr<Gate> g, std::stop_token t) : gate(std::move(g)), stop(std::move(t)) {}
      DropGuard(const DropGuard&) = delete;
      DropGuard& operator=(const DropGuard&) = delete;
      std::shared_ptr<Gate> gate;
      std::stop_token stop;
      ~DropGuard() {
        if (gate) {
          const bool cancelled = stop.stop_requested();
          gate->FailIfPending(cancelled ? ErrorCode::Cancelled : ErrorCode::Closed,
                              cancelled ? "The call was cancelled" : "The extension instance is closed");
        }
      }
    };
    std::stop_callback cancel_watch(stop, [tasks = tasks, gate] {
      bool cancel_now = false;
      TaskHandle handle;
      {
        std::lock_guard lock(gate->mutex);
        gate->cancel_requested = true;
        cancel_now = gate->launched && !gate->started && !gate->done;
        if (cancel_now) handle = gate->handle;
      }
      if (cancel_now) {
        try {
          tasks.Post([handle] { handle.Cancel(); });
        } catch (...) {
        }
      }
    });
    auto post_guard = std::make_shared<DropGuard>(gate, stop);
    try {
      tasks.Post([plugin = shared_from_this(), instance, gate, &work, grants = revoke.grants, deadline, stop,
                  post_guard = std::move(post_guard)]() mutable {
        post_guard->gate.reset();
        {
          std::lock_guard lock(gate->mutex);
          if (gate->cancel_requested || stop.stop_requested()) {
            gate->error = std::make_exception_ptr(Error(ErrorCode::Cancelled, "The call was cancelled"));
            gate->done = true;
            gate->ready.notify_one();
            return;
          }
        }
        auto coro_guard = std::make_shared<DropGuard>(gate, stop);
        try {
          auto handle = plugin->tasks.Launch([plugin, instance, gate, &work, grants, deadline, stop,
                                              coro_guard = std::move(coro_guard)]() mutable -> Task<void> {
            try {
              co_await AwaitCallback<void>([&](CallbackCompletion<void> complete) {
                auto call = plugin->NewInvocation<LocalCall>(std::move(complete));
                call->instance = instance;
                call->deadline = deadline;
                call->concurrent = false;
                call->work = [plugin, gate, &work, grants, deadline, stop](void* object, std::shared_ptr<LocalInvocation>) -> Task<void> {
                  {
                    std::lock_guard lock(gate->mutex);
                    if (gate->cancel_requested || stop.stop_requested()) {
                      gate->error = std::make_exception_ptr(Error(ErrorCode::Cancelled, "The call was cancelled"));
                      gate->done = true;
                      gate->ready.notify_one();
                      co_return;
                    }
                    gate->started = true;
                  }
                  try {
                    CheckDeadline(deadline);
                    auto local = plugin->NewInvocation();
                    local->grants = grants;
                    if (grants) grants->SetDeadline(deadline);
                    const Invocation invocation{{}, {}, local.get(), FindService, stop, FindViewEndpointInEnvironment};
                    const auto previous = plugin->binding_->set_invocation(&invocation);
                    struct Restore {
                      const hpk_plugin_v1& binding;
                      const void* previous;
                      ~Restore() { binding.set_invocation(previous); }
                    } restore{*plugin->binding_, previous};
                    try {
                      const SynchronousStreamScope scope(grants.get());
                      work(object);
                    } catch (const Error&) {
                      throw;
                    } catch (...) {
                      throw Error(ErrorCode::PluginFailed, "The plugin implementation failed");
                    }
                    CheckDeadline(deadline);
                    if (grants) grants->Complete();
                  } catch (...) {
                    std::lock_guard lock(gate->mutex);
                    gate->error = std::current_exception();
                  }
                  {
                    std::lock_guard lock(gate->mutex);
                    gate->done = true;
                  }
                  gate->ready.notify_one();
                  co_return;
                };
                plugin->Schedule(call);
                return [plugin, call] { plugin->Interrupt(call, ErrorCode::Cancelled); };
              });
            } catch (...) {
              std::lock_guard lock(gate->mutex);
              if (!gate->done) {
                gate->error = std::current_exception();
                gate->done = true;
                gate->ready.notify_one();
              }
            }
            coro_guard->gate.reset();
          });
          bool cancel_now = false;
          {
            std::lock_guard lock(gate->mutex);
            gate->handle = handle;
            gate->launched = true;
            cancel_now = (gate->cancel_requested || stop.stop_requested()) && !gate->started && !gate->done;
          }
          if (cancel_now) handle.Cancel();
        } catch (...) {
          std::lock_guard lock(gate->mutex);
          if (!gate->done) {
            gate->error = std::current_exception();
            gate->done = true;
            gate->ready.notify_one();
          }
        }
      });
    } catch (...) {
      throw Closed();
    }
    std::unique_lock lock(gate->mutex);
    gate->ready.wait(lock, [&] { return gate->done; });
    if (gate->error) std::rethrow_exception(gate->error);
  }

  void Schedule(const std::shared_ptr<LocalCall>& call) {
    Check(*call->instance);
    const auto weak = weak_from_this();
    call->timer = tasks.Launch([weak, call]() -> Task<void> {
      co_await Delay((std::max)(Deadline::duration::zero(), call->deadline - std::chrono::steady_clock::now()));
      if (auto plugin = weak.lock()) plugin->Interrupt(call, ErrorCode::DeadlineExceeded);
    });
    try {
      call->instance->queued.push_back(call);
      StartNext(*call->instance);
    } catch (...) {
      call->timer.Cancel();
      throw;
    }
  }

  void Interrupt(const std::shared_ptr<LocalCall>& call, ErrorCode code) {
    if (call->interruption) return;
    call->interruption = code;
    if (call->grants) call->grants->Revoke();
    call->timer.Cancel();
    call->stop.request_stop();
    if (auto cancel = std::exchange(call->cancel_callback, {})) cancel();
    if (code != ErrorCode::Cancelled) {
      call->complete.Fail(std::make_exception_ptr(code == ErrorCode::DeadlineExceeded ? Expired() : Closed()));
    }
    std::erase(call->instance->queued, call);
    if (std::ranges::find(active_calls_, call) != active_calls_.end()) {
      call->task.Cancel();
      try {
        (void)tasks.Launch(Drain(shared_from_this(), call));
      } catch (...) {
        if (call->running.expired() && !HasBackgroundWork(*call)) FinishCall(call, {});
      }
    } else {
      StartNext(*call->instance);
    }
  }

  void RegisterViewScope(const std::shared_ptr<LocalInstance>& instance,
                         const std::shared_ptr<CallbackScopeGrants>& grants) {
    std::erase_if(view_scopes_, [](const auto& entry) { return entry.grants.expired() || entry.instance.expired(); });
    view_scopes_.push_back({instance, grants});
  }

  void RegisterSubscription(std::shared_ptr<LocalSubscription> sub) {
    subscriptions_.push_back(std::move(sub));
  }

  void DrainSubscription(std::shared_ptr<LocalSubscription> sub);

  void Release(const std::shared_ptr<LocalInstance>& instance);

  void BeginShutdown(PluginStopReason reason);

  Task<void> FinishShutdown() {
    auto start = [self = shared_from_this()](CallbackCompletion<void> complete) {
      if (self->finished_) complete.Complete();
      else self->shutdown_waiters_.push_back(complete);
      return std::function<void()>{};
    };
    co_await AwaitCallback<void>(std::move(start));
  }

  ServiceDispatch ResolveViewService(ContractInfo contract) const {
    return RequireHostService(services_, contract).dispatch;
  }

  TaskScope tasks;
  std::atomic_bool closing{false};
  std::vector<std::shared_ptr<LocalInstance>> instances;

private:
  template<class Call = LocalInvocation, class... Args>
  std::shared_ptr<Call> NewInvocation(Args&&... args) {
    auto call = std::make_shared<Call>(std::forward<Args>(args)...);
    call->tasks = tasks;
    call->app_thread = app_thread_;
    call->services = shared_from_this();
    call->enter_callback = [](TaskExecution execution) -> void* { return new CallbackScope(std::move(execution)); };
    call->leave_callback = [](void* scope) { delete static_cast<CallbackScope*>(scope); };
    return call;
  }

  static std::shared_ptr<void> FindService(void* context, ContractInfo contract) {
    const auto& call = *static_cast<LocalInvocation*>(context);
    if (call.interruption) throw Closed();
    const auto& plugin = *static_cast<LocalPlugin*>(call.services.get());
    return RequireHostService(plugin.services_, contract).implementation;
  }

  static Task<void> Run(std::shared_ptr<LocalPlugin> plugin, std::shared_ptr<LocalCall> call,
                        std::shared_ptr<CallExecution>) {
    std::exception_ptr error;
    try {
      if (!call->interruption) {
        CheckDeadline(call->deadline);
        auto* object = plugin->Ensure(*call->instance);
        CheckDeadline(call->deadline);
        call->execution = co_await CurrentTaskExecution{};
        const Invocation invocation{call->execution, {}, call.get(), FindService, call->stop.get_token()};
        const auto& binding = *plugin->binding_;
        const std::unique_ptr<void, decltype(binding.detach_invocation)> registration(
            binding.attach_invocation(&invocation), binding.detach_invocation);
        co_await call->work(object, call);
        CheckDeadline(call->deadline);
        if (call->grants) call->grants->Complete();
      }
    } catch (const Error&) {
      error = std::current_exception();
    } catch (...) {
      error = std::make_exception_ptr(Error(ErrorCode::PluginFailed, "The plugin implementation failed"));
    }
    plugin->FinishCall(call, std::move(error));
  }

  static bool HasBackgroundWork(const LocalCall& call) {
    return std::ranges::any_of(call.background, [](const auto& work) { return work.use_count() > 1; });
  }

  static Task<void> Drain(std::shared_ptr<LocalPlugin> plugin, std::shared_ptr<LocalCall> call) {
    // Wait for the root frame to be destroyed and for any blocking work that borrowed the instance.
    while (!call->running.expired() || HasBackgroundWork(*call)) {
      co_await Delay(std::chrono::milliseconds(1));
    }
    if (std::ranges::find(plugin->active_calls_, call) != plugin->active_calls_.end()) {
      plugin->FinishCall(call, {});
    }
  }

  void FinishCall(const std::shared_ptr<LocalCall>& call, std::exception_ptr error) {
    call->timer.Cancel();
    if (call->grants) call->grants->Revoke();
    call->work = {};
    if (!call->interruption) {
      if (error) call->complete.Fail(std::move(error));
      else call->complete.Complete();
    }
    if (std::erase(active_calls_, call) > 0 && call->started) {
      if (call->concurrent) --call->instance->concurrent_active;
      else call->instance->serial_active = false;
    }
    StartNext(*call->instance);
    Sweep();
  }

  void StartNext(LocalInstance& instance) {
    while (!closing && !instance.synchronous && !instance.queued.empty()) {
      auto call = instance.queued.front();
      if (call->concurrent) {
        if (instance.serial_active) break;
      } else {
        if (instance.serial_active || instance.concurrent_active > 0) break;
      }
      instance.queued.pop_front();
      if (std::chrono::steady_clock::now() >= call->deadline) {
        Interrupt(call, ErrorCode::DeadlineExceeded);
        continue;
      }
      call->started = true;
      if (call->concurrent) ++instance.concurrent_active;
      else instance.serial_active = true;
      active_calls_.push_back(call);
      try {
        auto execution = std::make_shared<CallExecution>();
        call->running = execution;
        call->task = tasks.Launch(Run(shared_from_this(), call, std::move(execution)));
      } catch (...) {
        std::erase(active_calls_, call);
        if (call->concurrent) --instance.concurrent_active;
        else instance.serial_active = false;
        call->timer.Cancel();
        call->complete.Fail(std::current_exception());
      }
    }
  }

  void Sweep();

  void Activate() {
    try {
      if (start_) run_ = start_(startup_);
      const auto& binding = load_();
      activation_ = ActivatePlugin(binding, startup_, HPK_IN_PROCESS);
      binding_ = &binding;
      if (run_) run_->Activated();
    } catch (...) {
      if (const auto run = std::exchange(run_, {})) {
        run->ActivationFailed(PluginFailureStage::Activate, std::current_exception());
      }
      throw;
    }
  }

  const std::thread::id app_thread_;
  const hpk_plugin_v1* binding_ = nullptr;
  void* activation_ = nullptr;
  std::function<const hpk_plugin_v1&()> load_;
  PluginStartup startup_;
  std::vector<RegisteredService> services_;
  LocalStarter start_;
  std::shared_ptr<PluginRun> run_;
  std::vector<std::shared_ptr<LocalCall>> active_calls_;
  std::vector<std::shared_ptr<LocalSubscription>> subscriptions_;
  std::vector<LocalViewScopeEntry> view_scopes_;
  std::vector<CallbackCompletion<void>> shutdown_waiters_;
  std::size_t sync_count_ = 0;
  bool finished_ = false;

  friend class LocalExtension;
  friend class LocalSubscription;
};

class LocalSubscription final : public ScopeEndpoint,
                                public MountedExtensionView,
                                public std::enable_shared_from_this<LocalSubscription> {
public:
  LocalSubscription(std::shared_ptr<LocalPlugin> plugin, std::shared_ptr<LocalInstance> instance,
                    std::shared_ptr<CallbackScopeGrants> scope_grants)
      : plugin_(std::move(plugin)), instance_(std::move(instance)), scope_grants_(std::move(scope_grants)) {}

  void Start(ExtensionTarget::LocalSubscriptionSetup setup) {
    if (closed_.load()) return;
    auto teardown = setup ? setup(shared_from_this()) : std::function<void()>{};
    bool already_closed = false;
    {
      std::lock_guard lock(mutex_);
      already_closed = closed_.load();
      if (!already_closed) on_close_ = std::move(teardown);
    }
    if (already_closed && teardown) {
      try {
        teardown();
      } catch (...) {
      }
    }
  }

  Task<Bytes> Call(std::uint32_t slot, ContractInfo contract, std::uint32_t operation, Bytes payload,
                   std::shared_ptr<CallGrants> stream_grants = {}) override {
    if (closed_.load() || scope_grants_->IsClosed() || plugin_->closing || instance_->released) {
      throw Error(slot ? ErrorCode::ReceiverClosed : ErrorCode::Closed, "The subscription is closed");
    }
    if (slot == 0) {
      auto access = scope_grants_->grants->AcquireService();
      const auto call = plugin_->ResolveViewService(contract);
      if (!call) throw Error(ErrorCode::ServiceUnavailable, "This host service needs generated bindings");
      co_return co_await InvokeLocalServiceDispatch(call, operation, std::move(payload), std::move(stream_grants));
    }
    auto access = scope_grants_->grants->AcquireReceiver(slot, contract);
    const auto receiver = access.Get<ReceiverRegistration>();
    CallbackScope scope(co_await CurrentTaskExecution{});
    co_return co_await receiver.dispatch(receiver.implementation.get(), operation, std::move(payload));
  }

  Task<IoResult<Bytes>> Stream(std::uint32_t slot, std::uint32_t operation, std::size_t count, Bytes payload) override {
    if (closed_.load() || scope_grants_->IsClosed() || !scope_grants_->grants) {
      co_return IoResult<Bytes>::Failure({IoErrorCode::Io, "The subscription stream is closed"});
    }
    CallbackScope scope(co_await CurrentTaskExecution{});
    if (operation == HPK_READ_STREAM) co_return co_await scope_grants_->grants->ReadAsync(slot, count);
    if (operation == HPK_WRITE_STREAM) {
      auto res = co_await scope_grants_->grants->WriteAsync(slot, std::move(payload));
      co_return res.Succeeded() ? IoResult<Bytes>(Bytes{}) : IoResult<Bytes>::Failure(res.Error());
    }
    auto res = co_await scope_grants_->grants->CloseAsync(slot);
    co_return res.Succeeded() ? IoResult<Bytes>(Bytes{}) : IoResult<Bytes>::Failure(res.Error());
  }

  std::stop_token StopToken() const noexcept override { return stop_.get_token(); }

  void Post(std::function<void()> work) const override {
    if (closed_.load()) return;
    auto weak = weak_from_this();
    try {
      plugin_->tasks.Post([weak = std::move(weak), work = std::move(work)]() mutable {
        const auto self = weak.lock();
        if (!self || self->closed_.load()) return;
        work();
      });
    } catch (...) {
    }
  }

  TaskHandle Launch(Task<void> task) const override {
    if (closed_.load()) throw Error(ErrorCode::Closed, "The subscription is closed");
    auto self = std::const_pointer_cast<LocalSubscription>(shared_from_this());
    auto inv = self->plugin_->NewInvocation();
    inv->grants = self->scope_grants_->grants;
    auto sentinel = std::make_shared<CallExecution>();
    std::uint64_t task_id = 0;
    {
      std::lock_guard lock(self->mutex_);
      task_id = ++self->next_task_id_;
    }
    // Guard against synchronous coroutine completion inside Launch() so finished handles are never leaked.
    auto done = std::make_shared<std::atomic_bool>(false);
    auto handle = self->plugin_->tasks.Launch(
        [self, inv, sentinel, task_id, done, task = std::move(task)]() mutable -> Task<void> {
          struct Cleanup {
            std::shared_ptr<LocalSubscription> owner;
            std::uint64_t id;
            std::shared_ptr<std::atomic_bool> done;
            ~Cleanup() {
              done->store(true);
              std::lock_guard lock(owner->mutex_);
              owner->active_tasks_.erase(id);
            }
          } cleanup{self, task_id, done};
          try {
            if (self->closed_.load() || inv->interruption) co_return;
            inv->execution = co_await CurrentTaskExecution{};
            const Invocation invocation{inv->execution, {}, inv.get(), LocalPlugin::FindService,
                                        self->stop_.get_token()};
            const auto& binding = *self->plugin_->binding_;
            const std::unique_ptr<void, decltype(binding.detach_invocation)> registration(
                binding.attach_invocation(&invocation), binding.detach_invocation);
            co_await std::move(task);
          } catch (const Error& error) {
            if (!self->closed_.load() && error.Code() != ErrorCode::Cancelled && error.Code() != ErrorCode::Closed) {
              self->End(error);
            }
          } catch (const std::exception& error) {
            if (!self->closed_.load()) self->End(Error(ErrorCode::PluginFailed, error.what()));
          } catch (...) {
            if (!self->closed_.load()) self->End(Error(ErrorCode::PluginFailed, "Subscription task failed"));
          }
        });
    if (done->load()) return handle;
    std::lock_guard lock(self->mutex_);
    if (self->closed_.load()) {
      inv->interruption = ErrorCode::Closed;
      inv->stop.request_stop();
      handle.Cancel();
      return handle;
    }
    if (!done->load()) {
      std::erase_if(self->running_tasks_, [](const auto& item) { return item.expired(); });
      std::erase_if(self->active_invocations_, [](const auto& item) { return item.expired(); });
      self->active_tasks_.emplace(task_id, handle);
      self->running_tasks_.push_back(sentinel);
      self->active_invocations_.push_back(inv);
    }
    return handle;
  }

  void TrackBackground(std::shared_ptr<void> lease) const override {
    auto self = std::const_pointer_cast<LocalSubscription>(shared_from_this());
    std::lock_guard lock(self->mutex_);
    std::erase_if(self->background_, [](const auto& item) { return item.use_count() == 1; });
    self->background_.push_back(std::move(lease));
  }

  void End(std::optional<Error> error) const noexcept override {
    auto self = std::const_pointer_cast<LocalSubscription>(shared_from_this());
    if (self->closed_.exchange(true)) return;
    self->stop_.request_stop();
    try {
      self->plugin_->tasks.Post([self, error = std::move(error)]() mutable {
        self->CloseOnAppThread(std::move(error));
      });
    } catch (...) {
    }
  }

  void Close() noexcept override {
    closed_.store(true);
    stop_.request_stop();
    CloseOnAppThread(Error(ErrorCode::Closed, "The subscription was closed"));
  }

  Task<void> CloseAsync() override {
    Close();
    auto start = [self = shared_from_this()](CallbackCompletion<void> complete) {
      if (self->drained_) complete.Complete();
      else self->drain_waiters_.push_back(complete);
      return std::function<void()>{};
    };
    co_await AwaitCallback<void>(std::move(start));
  }

  bool HasActiveWork() const noexcept {
    std::lock_guard lock(mutex_);
    if (std::ranges::any_of(running_tasks_, [](const auto& item) { return !item.expired(); })) return true;
    if (std::ranges::any_of(background_, [](const auto& item) { return item.use_count() > 1; })) return true;
    for (const auto& weak : active_invocations_) {
      if (const auto inv = weak.lock()) {
        if (std::ranges::any_of(inv->background, [](const auto& item) { return item.use_count() > 1; })) {
          return true;
        }
      }
    }
    return false;
  }

  void FinishDrain() noexcept {
    if (std::exchange(drained_, true)) return;
    std::erase(plugin_->subscriptions_, shared_from_this());
    auto waiters = std::exchange(drain_waiters_, {});
    for (const auto& waiter : waiters) waiter.Complete();
    plugin_->Sweep();
  }

  const std::shared_ptr<LocalInstance>& Instance() const noexcept { return instance_; }

private:
  void CloseOnAppThread(std::optional<Error> reason) noexcept {
    if (std::exchange(close_started_, true)) return;
    scope_grants_->Close(std::move(reason));
    std::map<std::uint64_t, TaskHandle> tasks;
    std::vector<std::weak_ptr<LocalInvocation>> invs;
    std::function<void()> teardown;
    {
      std::lock_guard lock(mutex_);
      tasks.swap(active_tasks_);
      invs = active_invocations_;
      teardown = std::exchange(on_close_, {});
    }
    for (const auto& weak : invs) {
      if (const auto inv = weak.lock()) {
        inv->interruption = ErrorCode::Closed;
        inv->stop.request_stop();
        if (auto cancel = std::exchange(inv->cancel_callback, {})) cancel();
      }
    }
    for (auto& [id, task] : tasks) task.Cancel();
    if (teardown) {
      try {
        teardown();
      } catch (...) {
      }
    }
    plugin_->DrainSubscription(shared_from_this());
  }

  std::shared_ptr<LocalPlugin> plugin_;
  std::shared_ptr<LocalInstance> instance_;
  std::shared_ptr<CallbackScopeGrants> scope_grants_;
  std::stop_source stop_;
  std::atomic_bool closed_{false};
  bool close_started_ = false;
  bool drained_ = false;
  mutable std::mutex mutex_;
  std::uint64_t next_task_id_ = 0;
  std::map<std::uint64_t, TaskHandle> active_tasks_;
  std::vector<std::weak_ptr<CallExecution>> running_tasks_;
  std::vector<std::weak_ptr<LocalInvocation>> active_invocations_;
  std::vector<std::shared_ptr<void>> background_;
  std::function<void()> on_close_;
  std::vector<CallbackCompletion<void>> drain_waiters_;
};

void LocalPlugin::DrainSubscription(std::shared_ptr<LocalSubscription> sub) {
  if (!sub->HasActiveWork()) {
    sub->FinishDrain();
    return;
  }
  try {
    (void)tasks.Launch([sub = std::move(sub)]() -> Task<void> {
      while (sub->HasActiveWork()) co_await Delay(std::chrono::milliseconds(1));
      sub->FinishDrain();
    });
  } catch (...) {
    if (!sub->HasActiveWork()) sub->FinishDrain();
  }
}

void LocalPlugin::Release(const std::shared_ptr<LocalInstance>& instance) {
  instance->released = true;
  while (!instance->queued.empty()) {
    auto call = instance->queued.front();
    Interrupt(call, ErrorCode::Closed);
  }
  std::vector<std::shared_ptr<LocalSubscription>> subs;
  for (const auto& sub : subscriptions_) {
    if (sub->Instance() == instance) subs.push_back(sub);
  }
  for (const auto& sub : subs) sub->Close();
  for (const auto& entry : view_scopes_) {
    if (entry.instance.lock() == instance) {
      if (const auto scope = entry.grants.lock()) scope->Close(Error(ErrorCode::Closed, "The extension handle was closed"));
    }
  }
  std::erase_if(view_scopes_, [](const auto& entry) { return entry.grants.expired() || entry.instance.expired(); });
  // Running calls and draining subscriptions own the instance until completion.
  Sweep();
}

void LocalPlugin::BeginShutdown(PluginStopReason reason) {
  if (closing.exchange(true)) return;
  if (run_) run_->BeginStop(reason);
  for (const auto& instance : instances) {
    while (!instance->queued.empty()) {
      auto call = instance->queued.front();
      Interrupt(call, ErrorCode::Closed);
    }
  }
  auto active = active_calls_;
  for (const auto& call : active) Interrupt(call, ErrorCode::Closed);
  auto subs = subscriptions_;
  for (const auto& sub : subs) sub->Close();
  for (const auto& entry : view_scopes_) {
    if (const auto scope = entry.grants.lock()) scope->Close(Error(ErrorCode::Closed, "The plugin is stopping"));
  }
  view_scopes_.clear();
  Sweep();
}

// Teardown order: wait for all active_calls_ and draining subscriptions_ before closing instances and deactivating.
void LocalPlugin::Sweep() {
  if (sync_count_ > 0) return;
  std::erase_if(instances, [&](const auto& instance) {
    const bool active_call = std::ranges::any_of(active_calls_, [&](const auto& call) { return call->instance == instance; });
    const bool active_sub = std::ranges::any_of(subscriptions_, [&](const auto& sub) { return sub->Instance() == instance; });
    if (active_call || active_sub || (!instance->released && (!closing || instance->borrowed))) {
      return false;
    }
    instance->Close();
    return true;
  });
  if (closing && active_calls_.empty() && subscriptions_.empty() && instances.empty() && !finished_) {
    if (activation_) binding_->deactivate(std::exchange(activation_, nullptr));
    if (run_) run_->Stopped();
    finished_ = true;
    for (const auto& waiter : shutdown_waiters_) waiter.Complete();
    shutdown_waiters_.clear();
  }
}

class LocalExtension final : public ExtensionTarget, public std::enable_shared_from_this<LocalExtension> {
public:
  LocalExtension(std::shared_ptr<LocalPlugin> plugin, std::string point, std::uint32_t ordinal,
                 std::chrono::milliseconds timeout)
      : plugin_(std::move(plugin)), instance_(std::make_shared<LocalInstance>(std::move(point), ordinal)), timeout_(timeout) {
    plugin_->Check(*instance_);
    plugin_->instances.push_back(instance_);
  }

  ExecutionMode Mode() const noexcept override { return ExecutionMode::InProcess; }
  void Check() const override { plugin_->Check(*instance_); }
  void Release() noexcept override {
    CloseViews();
    plugin_->Release(instance_);
  }
  void* BorrowLocal() override { return plugin_->Borrow(instance_); }

  void CallLocal(const std::function<void(void*)>& work, std::shared_ptr<CallGrants> grants,
                 bool concurrent = false, std::stop_token stop = {}, bool allow_background = false) override {
    plugin_->CallSync(instance_, work, std::chrono::steady_clock::now() + timeout_, std::move(grants),
                      concurrent, std::move(stop), allow_background);
  }

  Task<void> CallLocal(LocalWork work, std::shared_ptr<CallGrants> grants, bool concurrent = false) override {
    RejectServiceReentry(co_await CurrentTaskExecution{});
    const auto deadline = std::chrono::steady_clock::now() + timeout_;
    auto start = [plugin = plugin_, instance = instance_, work = std::move(work),
                  grants = std::move(grants), deadline, concurrent]
        (CallbackCompletion<void> complete) mutable {
      auto call = plugin->NewInvocation<LocalCall>(std::move(complete));
      call->instance = std::move(instance);
      call->grants = std::move(grants);
      if (call->grants) call->grants->SetDeadline(deadline);
      call->work = std::move(work);
      call->deadline = deadline;
      call->concurrent = concurrent;
      plugin->Schedule(call);
      return [plugin, call] { plugin->Interrupt(call, ErrorCode::Cancelled); };
    };
    co_await AwaitCallback<void>(std::move(start));
  }

  Task<Bytes> CallViewService(ContractInfo contract, std::uint32_t operation, Bytes payload,
                              std::shared_ptr<CallGrants> stream_grants = {}) override {
    Check();
    const auto call = plugin_->ResolveViewService(contract);
    if (!call) throw Error(ErrorCode::ServiceUnavailable, "This host service needs generated bindings");
    co_return co_await InvokeLocalServiceDispatch(call, operation, std::move(payload), std::move(stream_grants));
  }

  LocalSubscriptionOpening BeginLocalSubscription(std::shared_ptr<CallbackScopeGrants> scope_grants) override {
    Check();
    auto sub = std::make_shared<LocalSubscription>(plugin_, instance_, std::move(scope_grants));
    plugin_->RegisterSubscription(sub);
    return {
        sub,
        sub,
        [sub](LocalSubscriptionSetup setup) { sub->Start(std::move(setup)); },
        [sub] { sub->Close(); },
    };
  }

  std::shared_ptr<ScopeEndpoint> CreateLocalViewScope(std::shared_ptr<CallbackScopeGrants> scope_grants) override {
    Check();
    plugin_->RegisterViewScope(instance_, scope_grants);
    return std::make_shared<LocalViewScopeEndpoint>(shared_from_this(), std::move(scope_grants));
  }

private:
  std::shared_ptr<LocalPlugin> plugin_;
  std::shared_ptr<LocalInstance> instance_;
  std::chrono::milliseconds timeout_;
};

std::shared_ptr<LocalPlugin> CreateLocalPlugin(TaskScope tasks, std::thread::id app_thread,
                                               std::function<const hpk_plugin_v1&()> load,
                                               PluginStartup startup, std::vector<RegisteredService> services,
                                               LocalStarter start, std::shared_ptr<PluginRun> run) {
  return std::make_shared<LocalPlugin>(std::move(tasks), app_thread, std::move(load), std::move(startup),
                                       std::move(services), std::move(start), std::move(run));
}

void BeginLocalShutdown(const std::shared_ptr<LocalPlugin>& plugin, PluginStopReason reason) {
  plugin->BeginShutdown(reason);
}

Task<void> FinishLocalShutdown(std::shared_ptr<LocalPlugin> plugin) { co_await plugin->FinishShutdown(); }

void ValidateLocalPlugin(const std::shared_ptr<LocalPlugin>& plugin) {
  plugin->ValidateFactories();
}

std::shared_ptr<ExtensionTarget> MakeLocalExtension(std::shared_ptr<LocalPlugin> plugin,
    std::string point, std::uint32_t ordinal, std::chrono::milliseconds timeout) {
  return std::make_shared<LocalExtension>(std::move(plugin), std::move(point), ordinal, timeout);
}

std::shared_ptr<ExtensionTarget> MakeWorkerExtension(WorkerStarter start, std::chrono::milliseconds timeout,
                                                     std::stop_token admission, Bytes factory,
                                                     std::thread::id app_thread) {
  return std::make_shared<WorkerExtension>(std::move(start), timeout, admission, std::move(factory), app_thread);
}

// Host stream operations participate in the same reentry guard as service and receiver callbacks.
InputStream LocalInput(const std::shared_ptr<CallGrants>& grants, std::uint32_t slot) {
  return InputStream::FromReader([weak = std::weak_ptr(grants), slot](std::span<std::byte> buffer) {
    const auto owner = RequireStream(weak);
    CheckSynchronousStream(owner.get());
    const CallbackScope callback(TaskExecution{});
    return owner->Read(slot, buffer);
  });
}

OutputStream LocalOutput(const std::shared_ptr<CallGrants>& grants, std::uint32_t slot) {
  const auto owner = [weak = std::weak_ptr(grants)] {
    auto stream = RequireStream(weak);
    CheckSynchronousStream(stream.get());
    return stream;
  };
  return OutputStream::FromWriter(
      [owner, slot](std::span<const std::byte> bytes) {
        const auto stream = owner();
        const CallbackScope callback(TaskExecution{});
        return stream->Write(slot, bytes);
      },
      [owner, slot] {
        const auto stream = owner();
        const CallbackScope callback(TaskExecution{});
        return stream->Close(slot);
      });
}

AsyncInputStream LocalInput(const std::shared_ptr<CallGrants>& grants, std::uint32_t slot, TaskExecution execution) {
  return AsyncInputStream::FromReader(
      [weak = std::weak_ptr(grants), slot, execution](std::stop_token stop, std::size_t count) -> Task<IoResult<Bytes>> {
        const auto current = co_await CurrentTaskExecution{};
        CheckAsyncStream(execution, current, stop);
        const auto owner = RequireStream(weak);
        const CallbackScope callback(current);
        co_return co_await owner->ReadAsync(slot, count);
      });
}

AsyncOutputStream LocalOutput(const std::shared_ptr<CallGrants>& grants, std::uint32_t slot, TaskExecution execution) {
  const auto weak = std::weak_ptr(grants);
  return AsyncOutputStream::FromWriter(
      [weak, slot, execution](std::stop_token stop, Bytes bytes) -> Task<IoResult<void>> {
        const auto current = co_await CurrentTaskExecution{};
        CheckAsyncStream(execution, current, stop);
        const auto owner = RequireStream(weak);
        const CallbackScope callback(current);
        co_return co_await owner->WriteAsync(slot, std::move(bytes));
      },
      [weak, slot, execution](std::stop_token stop) -> Task<IoResult<void>> {
        const auto current = co_await CurrentTaskExecution{};
        CheckAsyncStream(execution, current, stop);
        const auto owner = RequireStream(weak);
        const CallbackScope callback(current);
        co_return co_await owner->CloseAsync(slot);
      });
}

void* ExtensionTarget::BorrowLocal() { throw Error(ErrorCode::UnsupportedMode, "The extension is not in process"); }
void ExtensionTarget::CallLocal(const std::function<void(void*)>&, std::shared_ptr<CallGrants>, bool,
                                std::stop_token, bool) {
  throw Error(ErrorCode::UnsupportedMode, "The extension is not in process");
}
Task<void> ExtensionTarget::CallLocal(LocalWork, std::shared_ptr<CallGrants>, bool) {
  throw Error(ErrorCode::UnsupportedMode, "The extension is not in process");
  co_return;
}
Bytes ExtensionTarget::CallWorkerSync(std::uint32_t, Bytes, std::shared_ptr<CallGrants>, bool, std::stop_token) {
  throw Error(ErrorCode::UnsupportedMode, "The extension has no worker");
}
Task<Bytes> ExtensionTarget::CallWorker(std::uint32_t operation, Bytes request,
                                        std::shared_ptr<CallGrants> grants, bool) {
  co_return CallWorkerSync(operation, std::move(request), std::move(grants));
}

Task<Bytes> ExtensionTarget::OpenWorkerView(std::uint32_t, Bytes, std::shared_ptr<CallbackScopeGrants>) {
  throw Error(ErrorCode::UnsupportedMode, "The extension does not run in a worker");
  co_return Bytes{};
}
Task<void> ExtensionTarget::CloseWorkerScope(std::uint32_t) {
  co_return;
}
void ExtensionTarget::CloseWorkerScopeDetached(std::uint32_t) noexcept {}
Task<Bytes> ExtensionTarget::CallViewService(ContractInfo, std::uint32_t, Bytes, std::shared_ptr<CallGrants>) {
  throw Error(ErrorCode::ServiceUnavailable, "The extension does not provide a view service context");
  co_return Bytes{};
}
ExtensionTarget::LocalSubscriptionOpening ExtensionTarget::BeginLocalSubscription(std::shared_ptr<CallbackScopeGrants>) {
  throw Error(ErrorCode::UnsupportedMode, "The extension is not in process");
}
std::shared_ptr<ScopeEndpoint> ExtensionTarget::CreateLocalViewScope(std::shared_ptr<CallbackScopeGrants>) {
  throw Error(ErrorCode::UnsupportedMode, "The extension is not in process");
}
Task<ExtensionTarget::WorkerSubscriptionReply> ExtensionTarget::OpenWorkerSubscription(
    std::uint32_t, Bytes, std::shared_ptr<CallbackScopeGrants>, bool) {
  throw Error(ErrorCode::UnsupportedMode, "The extension does not run in a worker");
  co_return WorkerSubscriptionReply{};
}

} // namespace huxerui::pluginkit::detail
