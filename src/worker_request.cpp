#include "worker_process.h"
#include "run_transport.h"
#include "stream_io.h"

#include <algorithm>
#include <limits>

namespace huxerui::pluginkit::detail {
namespace {

// Callbacks for different workers can interleave on the application thread while awaiting child tasks.
thread_local std::vector<TaskExecution> active_callbacks;

constexpr auto CancelGracePeriod = std::chrono::seconds(5);

Frame MakeStreamReply(const Frame& request, IoResult<Bytes> result) {
  Frame reply{};
  reply.kind = FrameKind::StreamReply;
  reply.call = request.call;
  reply.scope = request.scope;
  reply.callback = request.callback;
  reply.instance = request.instance;
  reply.operation = request.operation;
  reply.slot = request.slot;
  if (result.Succeeded()) {
    reply.payload = std::move(result).Value();
  } else {
    // A native diagnostic can reveal the host's source or destination path.
    const auto text = AsBytes("The host stream operation failed");
    reply.code = static_cast<std::uint32_t>(result.Error().code) + 1;
    reply.payload.assign(text.begin(), text.end());
  }
  return reply;
}

Frame MakeCallbackErrorReply(const Frame& request, const Error& error) {
  const bool stream = request.kind == FrameKind::StreamCall;
  if (stream) {
    return MakeStreamReply(request, IoResult<Bytes>::Failure({IoErrorCode::Io, "The host stream operation failed"}));
  }
  auto reply = ErrorReply(error);
  reply.kind = FrameKind::ServiceReply;
  reply.call = request.call;
  reply.scope = request.scope;
  reply.callback = request.callback;
  reply.instance = request.instance;
  reply.slot = request.slot;
  return reply;
}

IoResult<Bytes> AcknowledgeStream(IoResult<void> result) {
  if (!result.Succeeded()) return IoResult<Bytes>(std::move(result).Error());
  return IoResult<Bytes>(Bytes{});
}

struct AsyncCallbackState {
  std::atomic_bool finished{false};
  TaskHandle task;
  TaskHandle timer;
  std::optional<std::stop_callback<std::function<void()>>> stop_watch;
};

struct HostStreamBinding {
  HostStreamBinding(std::weak_ptr<Worker> worker, std::uint32_t service_callback)
      : worker(std::move(worker)), service_callback(service_callback) {}
  std::weak_ptr<Worker> worker;
  std::uint32_t service_callback = 0;
  std::atomic_bool active{true};
};

std::mutex host_stream_bindings_mutex;
std::uint64_t next_host_stream_binding = 0;
std::map<std::uint64_t, std::shared_ptr<HostStreamBinding>> host_stream_bindings;

std::uint32_t HPK_CALL HostServiceStreamCallback(std::uint64_t token, std::uint32_t slot, std::uint32_t operation,
    std::uint32_t count, hpk_buffer_v1 payload, hpk_complete_v1 complete, void* user) noexcept {
  std::shared_ptr<HostStreamBinding> binding;
  {
    std::lock_guard lock(host_stream_bindings_mutex);
    if (const auto found = host_stream_bindings.find(token); found != host_stream_bindings.end()) {
      binding = found->second;
    }
  }
  if (!binding || !binding->active.load()) return static_cast<std::uint32_t>(ErrorCode::Closed);
  const auto worker = binding->worker.lock();
  if (!worker) return static_cast<std::uint32_t>(ErrorCode::Closed);
  return worker->StartHostStream(binding->service_callback, slot, operation, count, payload, complete, user);
}

constexpr hpk_host_v1 HostStreamTable{sizeof(hpk_host_v1), nullptr, HostServiceStreamCallback, nullptr, nullptr};

} // namespace

CallbackScope::CallbackScope(TaskExecution execution) : execution_(std::move(execution)) {
  active_callbacks.push_back(execution_);
}

CallbackScope::~CallbackScope() {
  const auto same = [&](const auto& active) {
    return !active.owner_before(execution_) && !execution_.owner_before(active);
  };
  const auto match = std::find_if(active_callbacks.rbegin(), active_callbacks.rend(), same);
  if (match != active_callbacks.rend()) active_callbacks.erase(std::next(match).base());
}

void RejectServiceReentry() {
  // Guard synchronous management operations conservatively because they have no task identity to compare.
  if (!active_callbacks.empty()) throw Error(ErrorCode::ReentrantCall, "A host callback is active on this thread");
}

void RejectServiceReentry(const TaskExecution& execution) {
  if (std::ranges::any_of(active_callbacks, [&](const auto& active) {
        return SameExecution(active, execution) || !HasExecutionOwner(active);
      })) {
    throw Error(ErrorCode::ReentrantCall, "A host callback cannot reenter PluginKit");
  }
}

void Worker::StartMux() {
  transport_ = std::make_unique<MuxTransport>(
      MakeReader(), MakeWriter(), MakeInterrupter(),
      [this](Frame frame) { OnFrame(std::move(frame)); },
      [this](std::optional<Error> error) { OnTransportClosed(std::move(error)); });
}

void Worker::CheckExchange(Deadline deadline, std::stop_token stop) {
  if (stop.stop_requested()) throw Error(ErrorCode::Cancelled, "The invocation was cancelled");
  if (std::chrono::steady_clock::now() >= deadline) {
    throw Error(ErrorCode::DeadlineExceeded, "The plugin worker exceeded the request deadline");
  }
}

void Worker::SendFrame(Frame frame, bool high_priority) noexcept {
  try {
    if (transport_) (void)transport_->Send(std::move(frame), high_priority);
  } catch (...) {
  }
}

std::uint32_t Worker::RegisterScope(std::uint32_t instance, const std::shared_ptr<CallbackScopeGrants>& scope_grants) {
  std::lock_guard lock(scopes_mutex_);
  if (scopes_closed_ || !Available() || scope_grants->stop.stop_requested()) {
    throw Error(ErrorCode::Closed, "The plugin scope is closing");
  }
  std::erase_if(scopes_, [](const auto& entry) {
    const auto scope = entry.second.scope.lock();
    return !scope || scope->stop.stop_requested();
  });
  if (next_scope_id_ == UINT32_MAX || scopes_.size() >= HPK_MAX_SCOPES) {
    throw Error(ErrorCode::Busy, "The worker retained scope limit has been reached");
  }
  const auto id = ++next_scope_id_;
  scopes_.emplace(id, ScopeEntry{instance, scope_grants});
  return id;
}

void Worker::UnregisterScope(std::uint32_t scope_id, std::optional<Error> reason) noexcept {
  std::shared_ptr<CallbackScopeGrants> scope;
  {
    std::lock_guard lock(scopes_mutex_);
    if (const auto found = scopes_.find(scope_id); found != scopes_.end()) {
      scope = found->second.scope.lock();
      scopes_.erase(found);
    }
  }
  if (scope) scope->Close(std::move(reason));
}

void Worker::RevokeScopes(std::optional<Error> reason) noexcept {
  std::map<std::uint32_t, ScopeEntry> retired;
  {
    std::lock_guard lock(scopes_mutex_);
    scopes_closed_ = true;
    retired.swap(scopes_);
  }
  for (const auto& [id, entry] : retired) {
    if (const auto scope = entry.scope.lock()) scope->Close(reason);
  }
}

void Worker::FailHostStreams(std::optional<std::uint32_t> service_callback) noexcept {
  std::vector<HostStreamOp> retired;
  {
    std::lock_guard lock(host_streams_mutex_);
    if (!service_callback) {
      host_streams_closed_ = true;
      for (const auto& [id, op] : host_streams_) retired.push_back(op);
      host_streams_.clear();
    } else {
      for (auto it = host_streams_.begin(); it != host_streams_.end();) {
        if (it->second.service_callback == *service_callback) {
          retired.push_back(it->second);
          it = host_streams_.erase(it);
        } else {
          ++it;
        }
      }
    }
  }
  for (const auto& op : retired) {
    op.complete(op.user, static_cast<std::uint32_t>(IoErrorCode::Io) + 1u, {});
  }
}

std::uint32_t Worker::StartHostStream(std::uint32_t service_callback, std::uint32_t slot, std::uint32_t operation,
                                      std::uint32_t count, hpk_buffer_v1 payload, hpk_complete_v1 complete,
                                      void* user) noexcept {
  try {
    if (!slot || !complete || (payload.size && !payload.data) ||
        !IsStreamOperation(operation, count, payload.size)) {
      return static_cast<std::uint32_t>(ErrorCode::InvalidArgument);
    }
    Frame frame{};
    frame.kind = FrameKind::StreamCall;
    frame.callback = service_callback;
    frame.slot = slot;
    frame.operation = operation;
    frame.read_limit = count;
    if (payload.size) {
      const auto view = std::as_bytes(std::span(payload.data, payload.size));
      frame.payload.assign(view.begin(), view.end());
    }
    std::uint32_t req_id = 0;
    {
      std::lock_guard lock(host_streams_mutex_);
      if (host_streams_closed_ || !Available()) return static_cast<std::uint32_t>(ErrorCode::Closed);
      if (host_streams_.size() >= HPK_MAX_CALLBACKS || next_host_stream_id_ == UINT32_MAX) {
        return static_cast<std::uint32_t>(ErrorCode::Busy);
      }
      req_id = ++next_host_stream_id_;
      frame.call = req_id;
      host_streams_.emplace(req_id, HostStreamOp{service_callback, slot, operation, count, complete, user});
    }
    if (!transport_ || !transport_->Send(std::move(frame), false)) {
      std::lock_guard lock(host_streams_mutex_);
      host_streams_.erase(req_id);
      return static_cast<std::uint32_t>(ErrorCode::Closed);
    }
    return 0;
  } catch (const Error& error) {
    return static_cast<std::uint32_t>(error.Code());
  } catch (...) {
    return static_cast<std::uint32_t>(ErrorCode::Io);
  }
}

void Worker::HandleHostStreamReply(Frame frame) {
  HostStreamOp op{};
  {
    std::lock_guard lock(host_streams_mutex_);
    const auto found = host_streams_.find(frame.call);
    if (found == host_streams_.end()) return;
    op = found->second;
    host_streams_.erase(found);
  }
  if (frame.callback != op.service_callback || frame.slot != op.slot || frame.operation != op.operation ||
      frame.Synchronous() || (frame.code && !IsUtf8(AsText(frame.payload))) ||
      (!frame.code && frame.payload.size() > op.read_limit)) {
    throw Error(ErrorCode::Protocol, "Invalid plugin stream reply frame");
  }
  op.complete(op.user, frame.code, {reinterpret_cast<const std::uint8_t*>(frame.payload.data()),
                                    static_cast<std::uint32_t>(frame.payload.size())});
}

void Worker::FailAllRequests(const Error& error) noexcept {
  FailHostStreams();
  std::vector<std::shared_ptr<PendingRequest>> pending;
  {
    std::lock_guard lock(state_mutex_);
    for (auto& [id, req] : pending_requests_) pending.push_back(req);
    pending_requests_.clear();
  }
  slots_ready_.notify_all();
  const auto failure = std::make_exception_ptr(error);
  for (const auto& req : pending) {
    if (req->grants) req->grants->Revoke();
    req->cancel_stop.request_stop();
    std::lock_guard lock(req->mutex);
    if (!req->done) {
      req->error = failure;
      req->done = true;
      req->ready.notify_all();
    }
  }
}

void Worker::OnTransportClosed(std::optional<Error> error) noexcept {
  if (error && error->Code() == ErrorCode::Protocol) {
    ObserveRequestFailure(false, *error);
    RevokeScopes(*error);
    FailAllRequests(*error);
    PostTransportCancellation([weak = weak_from_this()] {
      if (const auto active = weak.lock()) active->Stop();
    });
    return;
  }
  const Error closed = (!shutting_down_ && error)
      ? *error
      : Error(shutting_down_ ? ErrorCode::Closed : ErrorCode::WorkerExited,
              shutting_down_ ? "The plugin generation is closed" : "The plugin worker exited");
  if (!shutting_down_) run_->Disconnected();
  RevokeScopes(closed);
  FailAllRequests(closed);
}

void Worker::OnFrame(Frame frame) {
  switch (frame.kind) {
    case FrameKind::Reply:
      HandleReply(std::move(frame));
      return;
    case FrameKind::ScopeClosed:
      HandleScopeClosed(std::move(frame));
      return;
    case FrameKind::StreamReply:
      HandleHostStreamReply(std::move(frame));
      return;
    case FrameKind::ServiceCall:
    case FrameKind::StreamCall:
      HandleIncomingCallback(std::move(frame));
      return;
    default:
      throw Error(ErrorCode::Protocol, "Unexpected frame from plugin worker");
  }
}

void Worker::HandleReply(Frame frame) {
  if (!frame.call || frame.callback || frame.scope || frame.operation || frame.slot || frame.Synchronous()) {
    throw Error(ErrorCode::Protocol, "Invalid worker reply frame");
  }
  std::shared_ptr<PendingRequest> req;
  {
    std::lock_guard lock(state_mutex_);
    const auto found = pending_requests_.find(frame.call);
    if (found == pending_requests_.end()) {
      throw Error(ErrorCode::Protocol, "Unexpected reply call ID from worker");
    }
    req = found->second;
    pending_requests_.erase(found);
  }
  slots_ready_.notify_all();
  std::lock_guard lock(req->mutex);
  req->reply = std::move(frame);
  req->done = true;
  req->ready.notify_all();
}

void Worker::HandleScopeClosed(Frame frame) {
  if (!frame.scope || frame.call || frame.callback || frame.operation || frame.slot || frame.Synchronous() ||
      (frame.code && (!IsErrorCode(frame.code) || !IsUtf8(AsText(frame.payload))))) {
    throw Error(ErrorCode::Protocol, "Invalid ScopeClosed frame from worker");
  }
  std::shared_ptr<CallbackScopeGrants> scope;
  {
    std::lock_guard lock(scopes_mutex_);
    if (const auto found = scopes_.find(frame.scope);
        found != scopes_.end() && found->second.instance == frame.instance) {
      scope = found->second.scope.lock();
      scopes_.erase(found);
    }
  }
  if (!scope) return;
  std::optional<Error> reason;
  if (frame.code) {
    const auto text = AsText(frame.payload);
    reason.emplace(static_cast<ErrorCode>(frame.code),
                   text.empty() ? std::string("The plugin ended the subscription") : std::string(text));
  }
  try {
    callbacks_.Post([scope = std::move(scope), reason = std::move(reason)]() mutable {
      scope->Close(std::move(reason));
    });
  } catch (...) {
    scope->Close(std::move(reason));
  }
}

void Worker::HandleIncomingCallback(Frame frame) {
  const bool stream = frame.kind == FrameKind::StreamCall;
  if (!frame.callback || !frame.instance || !frame.operation || frame.code || frame.Synchronous() ||
      ((frame.call == 0) == (frame.scope == 0))) {
    throw Error(ErrorCode::Protocol, "Invalid worker callback frame");
  }

  if (frame.call != 0) {
    std::shared_ptr<PendingRequest> req;
    std::uint32_t max_call = 0;
    {
      std::lock_guard lock(state_mutex_);
      max_call = next_call_;
      if (const auto found = pending_requests_.find(frame.call); found != pending_requests_.end()) {
        req = found->second;
      }
    }
    if (frame.call > max_call) throw Error(ErrorCode::Protocol, "Callback references unknown invocation");
    if (!req) {
      SendFrame(MakeCallbackErrorReply(frame, Error(ErrorCode::Cancelled, "The invocation has already ended")), true);
      return;
    }
    if (req->command != static_cast<std::uint32_t>(Command::Invoke) || req->instance != frame.instance) {
      throw Error(ErrorCode::Protocol, "Invalid worker callback target");
    }
    if (req->synchronous && !stream && !req->allow_callbacks) {
      SendFrame(MakeCallbackErrorReply(frame, Error(ErrorCode::CallbackUnavailable,
                                                    "A synchronous call on the application thread cannot use host callbacks")), true);
      return;
    }
    bool cancelled = false;
    {
      std::lock_guard lock(req->mutex);
      cancelled = req->cancelled || req->done;
    }
    if (cancelled || !Available()) {
      SendFrame(MakeCallbackErrorReply(frame, Error(ErrorCode::Cancelled, "The invocation is closing")), true);
      return;
    }
    if (stream && (!req->grants || !req->grants->Has(frame.slot))) {
      throw Error(ErrorCode::Protocol, "The invocation did not authorize this stream");
    }
    if (req->synchronous && stream) {
      DispatchSyncStream(std::move(frame), req);
      return;
    }
    DispatchAsyncCallback(std::move(frame), req->deadline, req->cancel_stop.get_token(), req->grants);
    return;
  }

  // Retained scope callback (View mount or headless Subscription).
  std::shared_ptr<CallbackScopeGrants> scope_grants;
  std::uint32_t max_scope = 0;
  {
    std::lock_guard lock(scopes_mutex_);
    max_scope = next_scope_id_;
    if (const auto found = scopes_.find(frame.scope); found != scopes_.end()) {
      if (found->second.instance != frame.instance) {
        throw Error(ErrorCode::Protocol, "Callback scope instance mismatch");
      }
      scope_grants = found->second.scope.lock();
    }
  }
  if (frame.scope > max_scope) throw Error(ErrorCode::Protocol, "Callback references unknown scope");
  if (!scope_grants || scope_grants->stop.stop_requested() || !Available()) {
    SendFrame(MakeCallbackErrorReply(frame, Error(ErrorCode::Closed, "The plugin scope is closed")), true);
    return;
  }
  if (stream && (!scope_grants->grants || !scope_grants->grants->Has(frame.slot))) {
    SendFrame(MakeCallbackErrorReply(frame, Error(ErrorCode::Closed, "The scope stream is unavailable")), true);
    return;
  }
  DispatchAsyncCallback(std::move(frame), std::chrono::steady_clock::now() + DefaultTimeout,
                        scope_grants->stop.get_token(), scope_grants->grants);
}

void Worker::DispatchSyncStream(Frame frame, const std::shared_ptr<PendingRequest>& request) {
  auto weak = weak_from_this();
  std::thread([weak = std::move(weak), request, frame = std::move(frame)]() mutable {
    const auto worker = weak.lock();
    if (!worker) return;
    Frame reply{};
    try {
      reply = request->sync_io->Run([grants = request->grants, req = frame] {
        if (req.operation == HPK_READ_STREAM) {
          Bytes bytes(req.read_limit);
          auto count = grants->Read(req.slot, bytes);
          if (!count.Succeeded()) return MakeStreamReply(req, IoResult<Bytes>(std::move(count).Error()));
          bytes.resize(count.Value());
          return MakeStreamReply(req, IoResult<Bytes>(std::move(bytes)));
        }
        auto result = req.operation == HPK_WRITE_STREAM ? grants->Write(req.slot, req.payload)
                                                        : grants->Close(req.slot);
        return MakeStreamReply(req, AcknowledgeStream(std::move(result)));
      }, Deadline::max(), request->cancel_stop.get_token());
    } catch (const Error& error) {
      reply = MakeCallbackErrorReply(frame, error);
    } catch (...) {
      reply = MakeCallbackErrorReply(frame, Error(ErrorCode::Io, "Host synchronous stream failed"));
    }
    worker->SendFrame(std::move(reply), true);
  }).detach();
}

void Worker::DispatchAsyncCallback(Frame frame, Deadline deadline, std::stop_token cancel_token,
                                   std::shared_ptr<CallGrants> grants) {
  auto weak = weak_from_this();
  auto state = std::make_shared<AsyncCallbackState>();
  const auto finish = [weak, state, frame_meta = frame](Frame reply) {
    if (state->finished.exchange(true)) return;
    state->timer.Cancel();
    state->stop_watch.reset();
    if (const auto worker = weak.lock()) worker->SendFrame(std::move(reply), true);
  };
  try {
    callbacks_.Post([weak, state, frame = std::move(frame), deadline, cancel_token,
                     grants = std::move(grants), finish]() mutable {
      const auto worker = weak.lock();
      if (!worker || state->finished.load()) return;
      if (cancel_token.stop_requested() || worker->callback_stop_.stop_requested() ||
          worker->exited_stop_.stop_requested() || !worker->Available()) {
        finish(MakeCallbackErrorReply(frame, Error(ErrorCode::Closed, "The callback scope is closing")));
        return;
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        finish(MakeCallbackErrorReply(frame, Error(ErrorCode::DeadlineExceeded,
                                                   "The host callback exceeded its deadline")));
        return;
      }

      const auto cancel_now = [weak, state, frame, grants, finish](ErrorCode code, const char* msg) {
        if (state->finished.load()) return;
        if (grants && frame.call != 0) grants->Revoke();
        state->task.Cancel();
        finish(MakeCallbackErrorReply(frame, Error(code, msg)));
      };

      state->stop_watch.emplace(cancel_token, [tasks = worker->callbacks_, cancel_now] {
        try {
          tasks.Post([cancel_now] { cancel_now(ErrorCode::Cancelled, "The invocation was cancelled"); });
        } catch (...) {
        }
      });

      if (frame.call == 0) {
        state->timer = worker->callbacks_.Launch([deadline, cancel_now]() -> Task<void> {
          co_await Delay((std::max)(Deadline::duration::zero(), deadline - std::chrono::steady_clock::now()));
          cancel_now(ErrorCode::DeadlineExceeded, "The host callback exceeded its deadline");
        });
      }

      state->task = worker->callbacks_.Launch(
          [weak, state, frame = std::move(frame), grants = std::move(grants), finish]() mutable -> Task<void> {
            const auto worker = weak.lock();
            if (!worker) co_return;
            Frame reply{};
            const bool stream = frame.kind == FrameKind::StreamCall;
            try {
              CallbackScope scope(co_await CurrentTaskExecution{});
              if (stream) {
                if (frame.operation == HPK_READ_STREAM) {
                  reply = MakeStreamReply(frame, co_await grants->ReadAsync(frame.slot, frame.read_limit));
                } else if (frame.operation == HPK_WRITE_STREAM) {
                  reply = MakeStreamReply(frame, AcknowledgeStream(
                      co_await grants->WriteAsync(frame.slot, std::move(frame.payload))));
                } else {
                  reply = MakeStreamReply(frame, AcknowledgeStream(co_await grants->CloseAsync(frame.slot)));
                }
              } else {
                const auto parsed = ReadServicePayload(frame.payload);
                const ContractInfo requested{parsed.id, parsed.version, parsed.fingerprint};
                Bytes arguments(parsed.request.begin(), parsed.request.end());
                if (frame.slot) {
                  if (!grants) throw Error(ErrorCode::ReceiverClosed, "The receiver is unavailable");
                  auto access = grants->AcquireReceiver(frame.slot, requested);
                  const auto receiver = access.Get<ReceiverRegistration>();
                  reply.payload = co_await receiver.dispatch(
                      receiver.implementation.get(), frame.operation, std::move(arguments));
                } else {
                  auto access = grants ? grants->AcquireService() : CallGrants::Access{};
                  const auto& service = RequireHostService(worker->services_, requested);
                  const auto execution = co_await CurrentTaskExecution{};
                  auto binding = std::make_shared<HostStreamBinding>(weak, frame.callback);
                  std::uint64_t token = 0;
                  {
                    std::lock_guard lock(host_stream_bindings_mutex);
                    token = ++next_host_stream_binding;
                    host_stream_bindings.emplace(token, binding);
                  }
                  struct Unbind {
                    std::shared_ptr<Worker> worker;
                    std::shared_ptr<HostStreamBinding> binding;
                    std::uint64_t token;
                    std::uint32_t callback;
                    ~Unbind() {
                      binding->active.store(false);
                      {
                        std::lock_guard lock(host_stream_bindings_mutex);
                        host_stream_bindings.erase(token);
                      }
                      worker->FailHostStreams(callback);
                    }
                  } unbind{worker, binding, token, frame.callback};
                  reply.payload = co_await service.dispatch(frame.operation, std::move(arguments),
                                                            HostInvocation{&HostStreamTable, token, execution, 0});
                }
                reply.kind = FrameKind::ServiceReply;
                reply.call = frame.call;
                reply.scope = frame.scope;
                reply.callback = frame.callback;
                reply.instance = frame.instance;
                reply.slot = frame.slot;
              }
            } catch (const Error& error) {
              reply = MakeCallbackErrorReply(frame, error);
            } catch (...) {
              reply = MakeCallbackErrorReply(frame, Error(ErrorCode::PluginFailed, "Host callback implementation failed"));
            }
            finish(std::move(reply));
          });
    });
  } catch (...) {
    finish(MakeCallbackErrorReply(frame, Error(ErrorCode::Closed, "Cannot dispatch host callback")));
  }
}

void Worker::ScheduleCancelGrace(std::shared_ptr<PendingRequest> request, ErrorCode cause) noexcept {
  auto weak = weak_from_this();
  try {
    callbacks_.Post([weak = std::move(weak), request = std::move(request), cause] {
      const auto worker = weak.lock();
      if (!worker || !worker->Available()) return;
      (void)worker->callbacks_.Launch([weak, request, cause]() -> Task<void> {
        co_await Delay(CancelGracePeriod);
        const auto active = weak.lock();
        if (!active || !active->Available()) co_return;
        bool still_pending = false;
        {
          std::lock_guard lock(request->mutex);
          still_pending = !request->done;
        }
        if (still_pending) {
          const Error error(cause, cause == ErrorCode::DeadlineExceeded
              ? "The plugin worker did not unwind after exceeding its deadline"
              : "The plugin worker did not finish cooperative cancellation in time");
          active->Abort(error);
        }
      });
    });
  } catch (...) {
    Abort(Error(cause, "Cannot schedule worker cancellation grace period"));
  }
}

void Worker::ObserveRequestFailure(bool activate, const Error& error) noexcept {
  if (error.Code() == ErrorCode::WorkerExited) {
    run_->Disconnected();
  } else if (!shutting_down_) {
    if (activate) {
      run_->ActivationFailed(PluginFailureStage::Activate, std::make_exception_ptr(error));
    } else {
      const auto reason = error.Code() == ErrorCode::DeadlineExceeded ? PluginStopReason::DeadlineExceeded
                        : error.Code() == ErrorCode::Cancelled ? PluginStopReason::Cancelled
                        : PluginStopReason::TransportError;
      run_->BeginStop(reason, error.Code(), error.what());
    }
  }
}

void Worker::Abort(const Error& error) noexcept {
  ObserveRequestFailure(false, error);
  Stop();
}

#if !HPK_PLATFORM_IOS
bool Worker::Connected() const noexcept { return ConnectedPid().has_value(); }
#endif

void Worker::Activate(Deadline deadline, std::stop_token stop, bool started, bool wait_for_slot) {
  std::lock_guard lock(activate_mutex_);
  if (activated_) return;
  Request({.code = static_cast<std::uint32_t>(Command::Activate)}, deadline, stop, wait_for_slot, {}, started);
}

Frame Worker::Request(Frame request, std::chrono::milliseconds timeout, std::stop_token stop,
                      bool wait_for_slot, std::shared_ptr<CallGrants> grants) {
  if (timeout <= std::chrono::milliseconds::zero() || timeout > std::chrono::hours(24)) {
    throw Error(ErrorCode::InvalidArgument, "Worker timeout must be between 1 ms and 24 hours");
  }
  return Request(std::move(request), std::chrono::steady_clock::now() + timeout, stop,
                 wait_for_slot, std::move(grants));
}

Frame Worker::Request(Frame request, Deadline deadline, std::stop_token stop, bool wait_for_slot,
                      std::shared_ptr<CallGrants> grants, bool started) {
  const bool shutdown = request.code == static_cast<std::uint32_t>(Command::Shutdown);
  const bool activate = request.code == static_cast<std::uint32_t>(Command::Activate);
  const bool invoke = request.code == static_cast<std::uint32_t>(Command::Invoke);

  if (!Connected()) {
    run_->Disconnected();
    Stop();
    throw Error(ErrorCode::WorkerExited, "The plugin worker exited");
  }

  auto pending = std::make_shared<PendingRequest>();
  pending->command = request.code;
  pending->instance = request.instance;
  pending->synchronous = request.Synchronous();
  pending->allow_callbacks = request.AllowCallbacks();
  pending->activate = activate;
  pending->deadline = deadline;
  pending->grants = grants;
  if (pending->synchronous) pending->sync_io = std::make_unique<StreamIo>();

  {
    std::unique_lock lock(state_mutex_);
    if (invoke) {
      if (!wait_for_slot && pending_requests_.size() >= HPK_MAX_CONCURRENT_CALLS) {
        throw Error(ErrorCode::Busy, "The worker concurrent invocation limit was reached");
      }
      slots_ready_.wait_until(lock, stop, deadline, [&] {
        return pending_requests_.size() < HPK_MAX_CONCURRENT_CALLS || !active_ || (shutting_down_ && !shutdown);
      });
    }
    const bool initial_activation = activate && started && !activated_ && active_ && !shutting_down_;
    if (!initial_activation) {
      if (stop.stop_requested()) throw Error(ErrorCode::Cancelled, "The call was cancelled");
      if (std::chrono::steady_clock::now() >= deadline) {
        throw Error(ErrorCode::DeadlineExceeded, "The request expired in the worker queue");
      }
    }
    if (!active_ || (shutting_down_ && !shutdown)) throw Error(ErrorCode::Closed, "The plugin generation is closed");
    if (next_call_ == (std::numeric_limits<std::uint32_t>::max)()) {
      throw Error(ErrorCode::Closed, "The worker has exhausted its invocation IDs");
    }
    request.kind = FrameKind::Request;
    request.call = ++next_call_;
    pending->call = request.call;
    pending_requests_.emplace(request.call, pending);
  }

  if (grants) grants->SetDeadline(deadline);
  if (activate) request.payload = startup_.Encode();

  const bool high_priority = shutdown || request.code == static_cast<std::uint32_t>(Command::Close) ||
                             request.code == static_cast<std::uint32_t>(Command::CloseScope);
  if (!transport_ || !transport_->Send(std::move(request), high_priority)) {
    {
      std::lock_guard lock(state_mutex_);
      pending_requests_.erase(pending->call);
    }
    slots_ready_.notify_all();
    throw Error(shutting_down_ ? ErrorCode::Closed : ErrorCode::WorkerExited, "The worker transport is closed");
  }

  std::stop_source wait_stop;
  const auto wake_wait = [&] { wait_stop.request_stop(); };
  std::stop_callback caller_stop(stop, wake_wait);
  std::stop_callback gen_stop(generation_stop_.get_token(), wake_wait);
  std::stop_callback cb_stop(callback_stop_.get_token(), [&] {
    if (!shutdown) wake_wait();
  });

  {
    std::unique_lock lock(pending->mutex);
    pending->ready.wait_until(lock, wait_stop.get_token(), deadline, [&] { return pending->done; });
    if (!pending->done) {
      pending->cancelled = true;
      lock.unlock();
      if (grants) grants->Revoke();
      pending->cancel_stop.request_stop();

      const bool user_cancelled = stop.stop_requested();
      const bool closing_gen = !active_ || (callback_stop_.stop_requested() && !shutdown);
      const bool timed_out = !user_cancelled && !closing_gen;

      if (invoke && !closing_gen && active_) {
        Frame cancel{};
        cancel.kind = FrameKind::Cancel;
        cancel.call = pending->call;
        SendFrame(std::move(cancel), true);
        ScheduleCancelGrace(pending, user_cancelled ? ErrorCode::Cancelled : ErrorCode::DeadlineExceeded);
        if (user_cancelled) throw Error(ErrorCode::Cancelled, "The call was cancelled");
        throw Error(ErrorCode::DeadlineExceeded, "The plugin worker exceeded the request deadline");
      }

      // Non-invoke commands (Activate, Create, Shutdown) or already-closing generation retire the worker.
      {
        std::lock_guard state_lock(state_mutex_);
        pending_requests_.erase(pending->call);
      }
      slots_ready_.notify_all();
      if (user_cancelled) {
        if (activate) run_->ActivationFailed(PluginFailureStage::Activate,
            std::make_exception_ptr(Error(ErrorCode::Cancelled, "The call was cancelled")));
        else run_->BeginStop(PluginStopReason::Cancelled);
        Stop();
        throw Error(ErrorCode::Cancelled, "The call was cancelled");
      }
      if (timed_out) {
        const Error error(ErrorCode::DeadlineExceeded, "The plugin worker exceeded the request deadline");
        ObserveRequestFailure(activate, error);
        Stop();
        throw error;
      }
      if (!shutting_down_ && run_->ExitedUnexpectedly()) {
        throw Error(ErrorCode::WorkerExited, "The plugin worker exited");
      }
      throw Error(ErrorCode::Closed, "The plugin generation is closed");
    }
  }

  if (pending->error) {
    try {
      std::rethrow_exception(pending->error);
    } catch (const Error& error) {
      if (activate && error.Code() != ErrorCode::WorkerExited) {
        run_->ActivationFailed(PluginFailureStage::Activate, pending->error);
      }
      if (!shutting_down_ && run_->ExitedUnexpectedly() && error.Code() != ErrorCode::DeadlineExceeded) {
        throw Error(ErrorCode::WorkerExited, "The plugin worker exited");
      }
      throw;
    }
  }

  const auto& reply = *pending->reply;
  if (reply.code == 0) {
    const auto valid = (shutdown || activate)
        ? reply.instance == 0 && reply.payload.empty()
        : reply.instance != 0 && (pending->instance == 0 || pending->instance == reply.instance);
    if (valid) {
      if (activate) {
        activated_ = true;
        run_->Activated();
      }
      if (grants) grants->Complete();
      return std::move(*pending->reply);
    }
  } else if (IsErrorCode(reply.code) && reply.instance == 0 && IsUtf8(AsText(reply.payload))) {
    const Error error(static_cast<ErrorCode>(reply.code), std::string(AsText(reply.payload)));
    if (activate) {
      run_->ActivationFailed(PluginFailureStage::Activate, std::make_exception_ptr(error));
#if defined(__ANDROID__)
      try {
        Frame close_req{};
        close_req.code = static_cast<std::uint32_t>(Command::Shutdown);
        (void)Request(std::move(close_req), deadline, {}, true, {}, false);
        graceful_shutdown_ = true;
      } catch (...) {
      }
#endif
      Stop();
    }
    throw error;
  }

  const Error error(ErrorCode::Protocol, "Invalid worker response");
  ObserveRequestFailure(activate, error);
  Stop();
  throw error;
}

void Worker::ValidateFactories(std::stop_token stop) {
  Activate(std::chrono::steady_clock::now() + DefaultTimeout, stop, true);
  // Exercise each factory on the candidate's activation before the manager commits the package.
  for (const auto& extension : startup_.extensions) {
    auto factory = ExtensionPayload(extension.point, extension.ordinal);
    const auto reply = Request({.code = static_cast<std::uint32_t>(Command::Create), .payload = std::move(factory)},
                               DefaultTimeout, stop);
    Request({.code = static_cast<std::uint32_t>(Command::Close), .instance = reply.instance}, DefaultTimeout, stop);
  }
}

void Worker::BeginShutdown(PluginStopReason reason) noexcept {
  run_->BeginStop(reason);
  {
    std::lock_guard lock(state_mutex_);
    shutting_down_ = true;
  }
  slots_ready_.notify_all();
  callback_stop_.request_stop();
  RevokeScopes(Error(ErrorCode::Closed, "The plugin generation is closing"));
  // Cooperatively cancel active invocations so the worker can drain cleanly.
  std::vector<std::uint32_t> active_invokes;
  {
    std::lock_guard lock(state_mutex_);
    for (const auto& [id, req] : pending_requests_) {
      if (req->command == static_cast<std::uint32_t>(Command::Invoke)) {
        if (req->grants) req->grants->Revoke();
        req->cancel_stop.request_stop();
        active_invokes.push_back(id);
      }
    }
  }
  for (const auto id : active_invokes) {
    Frame cancel{};
    cancel.kind = FrameKind::Cancel;
    cancel.call = id;
    SendFrame(std::move(cancel), true);
  }
}

void Worker::Shutdown(std::chrono::milliseconds timeout) noexcept {
  std::call_once(shutdown_, [&] {
    if (!active_) return;
    BeginShutdown();
    // Give active invocations and the teardown hook one bounded shutdown budget.
    try {
      Request({.code = static_cast<std::uint32_t>(Command::Shutdown)}, timeout);
#if defined(__ANDROID__)
      graceful_shutdown_ = true;
#endif
    } catch (...) {
      // Teardown is best effort. A stuck or disconnected worker still has to be retired.
    }
    Stop();
  });
}

} // namespace huxerui::pluginkit::detail
