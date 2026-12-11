#include "worker_process.h"
#include "run_transport.h"
#include "stream_io.h"

#include <algorithm>
#include <limits>

namespace huxerui::pluginkit::detail {
namespace {

// Callbacks for different workers can interleave on the application thread while awaiting child tasks.
thread_local std::vector<TaskExecution> active_callbacks;

template<class Release>
struct RequestSlot {
  Release release;
  ~RequestSlot() { release(); }
};

template<class Result>
struct CallbackReply {
  std::mutex mutex;
  std::condition_variable_any ready;
  std::optional<Result> result;
  std::exception_ptr error;
  bool abandoned = false;
  TaskHandle task;
};

template<class Result>
Task<void> ExecuteCallback(std::shared_ptr<CallbackReply<Result>> reply, std::function<Task<Result>()> work) {
  std::optional<Result> result;
  std::exception_ptr error;
  try {
    {
      CallbackScope scope(co_await CurrentTaskExecution{});
      result.emplace(co_await work());
    }
  } catch (...) {
    error = std::current_exception();
  }
  work = {};
  std::lock_guard lock(reply->mutex);
  if (reply->abandoned) co_return;
  reply->result = std::move(result);
  reply->error = std::move(error);
  reply->ready.notify_one();
}

template<class Result>
Result RunHostCallback(const TaskScope& tasks, std::function<Task<Result>()> work, Deadline deadline,
                       std::stop_token stop, CallGrants* grants) {
  auto reply = std::make_shared<CallbackReply<Result>>();
  tasks.Post([tasks, reply, work = std::move(work), deadline, stop]() mutable {
    std::lock_guard lock(reply->mutex);
    if (reply->abandoned || stop.stop_requested() || std::chrono::steady_clock::now() >= deadline) return;
    try {
      reply->task = tasks.Launch(ExecuteCallback(reply, std::move(work)));
    } catch (...) {
      reply->error = std::current_exception();
      reply->ready.notify_one();
    }
  });
  std::unique_lock lock(reply->mutex);
  if (!reply->ready.wait_until(lock, stop, deadline, [&] { return reply->result.has_value() || reply->error; }) ||
      stop.stop_requested()) {
    reply->abandoned = true;
    auto task = reply->task;
    lock.unlock();
    if (grants) grants->Revoke();
    task.Cancel();
    if (stop.stop_requested()) throw Error(ErrorCode::Cancelled, "The invocation was cancelled");
    throw Error(ErrorCode::DeadlineExceeded, "The host callback exceeded the invocation deadline");
  }
  if (reply->error) std::rethrow_exception(reply->error);
  return std::move(*reply->result);
}

Frame MakeStreamReply(const Frame& request, IoResult<Bytes> result) {
  Frame reply{0, request.instance, request.operation, {}, FrameKind::StreamReply, request.call, request.callback};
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

IoResult<Bytes> AcknowledgeStream(IoResult<void> result) {
  if (!result.Succeeded()) return IoResult<Bytes>(std::move(result).Error());
  return IoResult<Bytes>(Bytes{});
}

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

Frame Worker::RejectSynchronousCallback(const Frame& frame) {
  auto reply = ErrorReply(Error(ErrorCode::CallbackUnavailable, "A synchronous call cannot use host callbacks"));
  reply.kind = FrameKind::ServiceReply;
  reply.call = frame.call;
  reply.callback = frame.callback;
  reply.instance = frame.instance;
  reply.slot = frame.slot;
  return reply;
}

void Worker::CheckExchange(Deadline deadline, std::stop_token stop) {
  if (stop.stop_requested()) throw Error(ErrorCode::Cancelled, "The invocation was cancelled");
  if (std::chrono::steady_clock::now() >= deadline) {
    throw Error(ErrorCode::DeadlineExceeded, "The plugin worker exceeded the request deadline");
  }
}

Frame Worker::DispatchCallback(Frame frame, Deadline deadline, std::stop_token stop,
                               const std::shared_ptr<CallGrants>& grants,
                               StreamIo* sync_io) {
  if (frame.kind == FrameKind::ServiceCall && sync_io) return RejectSynchronousCallback(frame);
  // The transport has no read pending while it waits for a host callback.
  std::stop_source callback;
  std::stop_callback stop_exchange(stop, [&] { callback.request_stop(); });
  std::stop_callback stop_callback(callback_stop_.get_token(), [&] { callback.request_stop(); });
  std::stop_callback worker_exited(exited_stop_.get_token(), [&] { callback.request_stop(); });
#if defined(__ANDROID__)
  std::stop_callback cancelled(invocation_cancel_.get_token(), [&] { callback.request_stop(); });
#endif
  const auto token = callback.get_token();
  try {
    CheckExchange(deadline, token);
    auto reply = frame.kind == FrameKind::StreamCall
        ? DispatchStream(std::move(frame), deadline, token, grants, sync_io)
        : DispatchService(frame, deadline, token, grants.get());
    CheckExchange(deadline, token);
    return reply;
  } catch (...) {
    if (grants) grants->Revoke();
#if defined(__ANDROID__)
    if (!exited_stop_.stop_requested() && (invocation_cancel_.stop_requested() || callback_stop_.stop_requested())) {
      // Drain the callback protocol after revocation. Other packages retain their process and channels.
      auto reply = ErrorReply(Error(ErrorCode::Cancelled, "The invocation is closing"));
      reply.kind = frame.kind == FrameKind::StreamCall ? FrameKind::StreamReply : FrameKind::ServiceReply;
      reply.call = frame.call;
      reply.callback = frame.callback;
      reply.instance = frame.instance;
      reply.slot = frame.slot;
      if (frame.kind == FrameKind::StreamCall) {
        reply.operation = frame.operation;
        reply.code = 1u + static_cast<std::uint32_t>(IoErrorCode::Io);
      }
      return reply;
    }
#endif
    if (callback_stop_.stop_requested()) throw Error(ErrorCode::Closed, "The plugin generation is closing");
    if (exited_stop_.stop_requested() && !stop.stop_requested()) {
      throw Error(ErrorCode::WorkerExited, "The plugin worker exited during a host callback");
    }
    throw;
  }
}

Frame Worker::DispatchService(const Frame& frame, Deadline deadline, std::stop_token stop,
                              CallGrants* grants) {
  const auto request = ReadServicePayload(frame.payload);
  Frame reply{};
  try {
    const ContractInfo requested{request.id, request.version, request.fingerprint};
    const auto copy_arguments = [&] { return Bytes(request.request.begin(), request.request.end()); };
    if (frame.slot) {
      if (!grants) throw Error(ErrorCode::ReceiverClosed, "The receiver is unavailable");
      auto access = grants->AcquireReceiver(frame.slot, requested);
      const auto receiver = access.Get<ReceiverRegistration>();
      reply.payload = RunHostCallback<Bytes>(callbacks_,
          [receiver, operation = frame.operation, data = copy_arguments()]() mutable {
            return receiver.dispatch(receiver.implementation.get(), operation, std::move(data));
          }, deadline, stop, grants);
    } else {
      const auto& service = RequireHostService(services_, requested);
      reply.payload = RunHostCallback<Bytes>(callbacks_,
          [call = service.dispatch, operation = frame.operation, data = copy_arguments()]() mutable {
            return call(operation, std::move(data));
          }, deadline, stop, grants);
    }
  } catch (const Error& error) {
    reply = ErrorReply(error);
  } catch (...) {
    reply = ErrorReply(Error(ErrorCode::PluginFailed, "Host callback implementation failed"));
  }
  reply.kind = FrameKind::ServiceReply;
  reply.call = frame.call;
  reply.callback = frame.callback;
  reply.instance = frame.instance;
  reply.slot = frame.slot;
  return reply;
}

Frame Worker::DispatchStream(Frame frame, Deadline deadline, std::stop_token stop,
                             const std::shared_ptr<CallGrants>& grants, StreamIo* sync_io) {
  if (sync_io) {
    return sync_io->Run([grants, request = std::move(frame)] {
      if (request.operation == HPK_READ_STREAM) {
        Bytes bytes(request.read_limit);
        auto count = grants->Read(request.slot, bytes);
        if (!count.Succeeded()) return MakeStreamReply(request, IoResult<Bytes>(std::move(count).Error()));
        bytes.resize(count.Value());
        return MakeStreamReply(request, IoResult<Bytes>(std::move(bytes)));
      }
      auto result = request.operation == HPK_WRITE_STREAM ? grants->Write(request.slot, request.payload) : grants->Close(request.slot);
      return MakeStreamReply(request, AcknowledgeStream(std::move(result)));
    }, deadline, stop);
  }
  return RunHostCallback<Frame>(callbacks_,
      [grants, request = std::move(frame)]() mutable -> Task<Frame> {
        if (request.operation == HPK_READ_STREAM) {
          co_return MakeStreamReply(request, co_await grants->ReadAsync(request.slot, request.read_limit));
        }
        if (request.operation == HPK_WRITE_STREAM) {
          co_return MakeStreamReply(request, AcknowledgeStream(co_await grants->WriteAsync(request.slot, std::move(request.payload))));
        }
        co_return MakeStreamReply(request, AcknowledgeStream(co_await grants->CloseAsync(request.slot)));
      }, deadline, stop, grants.get());
}

std::uint32_t Worker::RegisterViewCallbacks(std::uint32_t instance, const std::shared_ptr<ViewCallbackGrants>& view_grants) {
  std::lock_guard lock(view_callbacks_mutex_);
  if (view_callbacks_closed_ || !Available() || view_grants->stop.stop_requested()) {
    throw Error(ErrorCode::Closed, "The plugin view is closing");
  }
  std::erase_if(view_callbacks_, [](const auto& entry) {
    const auto scope = entry.second.scope.lock();
    return !scope || scope->stop.stop_requested();
  });
  if (next_view_callback_id_ == UINT32_MAX || view_callbacks_.size() >= 256) {
    throw Error(ErrorCode::Busy, "The worker view callback scope limit has been reached");
  }
  // Mounted views can call the host while there is no command exchange reading from the worker.
  if (!view_callback_reader_.joinable()) view_callback_reader_ = std::thread([this] { ServeViewCallbacks(); });
  const auto id = ++next_view_callback_id_;
  view_callbacks_.emplace(id, ViewCallbackEntry{instance, view_grants});
  return id;
}

void Worker::ServeViewCallbacks() noexcept {
  std::uint32_t callback = 0;
  try {
    for (;;) {
      auto request = ReadViewCallback();
      const bool stream = request.kind == FrameKind::StreamCall;
      if ((!stream && request.kind != FrameKind::ServiceCall) || request.code || request.synchronous ||
          !request.instance || !request.call || !request.operation || !request.callback || request.callback <= callback) {
        throw Error(ErrorCode::Protocol, "Invalid view callback request");
      }
      callback = request.callback;
      std::shared_ptr<ViewCallbackGrants> view_grants;
      {
        // On the view callback channel the call ID identifies a mount on the named extension instance.
        std::lock_guard lock(view_callbacks_mutex_);
        if (const auto found = view_callbacks_.find(request.call); found != view_callbacks_.end() &&
            found->second.instance == request.instance) view_grants = found->second.scope.lock();
      }
      Frame reply{};
      try {
        if (!view_grants || view_grants->stop.stop_requested() || !Available()) {
          throw Error(ErrorCode::Closed, "The plugin view is closed");
        }
        if (stream && (!view_grants->grants || !view_grants->grants->Has(request.slot))) {
          throw Error(ErrorCode::Closed, "The view stream is unavailable");
        }
        std::stop_source callback_stop;
        const auto cancel = [&] { callback_stop.request_stop(); };
        std::stop_callback close_view(view_grants->stop.get_token(), cancel);
        std::stop_callback close_worker(callback_stop_.get_token(), cancel);
        std::stop_callback worker_exited(exited_stop_.get_token(), cancel);
        const auto deadline = std::chrono::steady_clock::now() + DefaultTimeout;
        const auto token = callback_stop.get_token();
        CheckExchange(deadline, token);
        reply = stream ? DispatchStream(request, deadline, token, view_grants->grants, nullptr)
                       : DispatchService(request, deadline, token, view_grants->grants.get());
        CheckExchange(deadline, token);
      } catch (const Error& error) {
        reply = stream ? MakeStreamReply(request, IoResult<Bytes>::Failure({IoErrorCode::Io, "The view stream is closed"}))
                       : ErrorReply(error);
      } catch (...) {
        reply = stream ? MakeStreamReply(request, IoResult<Bytes>::Failure({IoErrorCode::Io, "The view stream failed"}))
                       : ErrorReply(Error(ErrorCode::PluginFailed, "Host view callback failed"));
      }
      reply.kind = stream ? FrameKind::StreamReply : FrameKind::ServiceReply;
      reply.call = request.call;
      reply.instance = request.instance;
      reply.callback = request.callback;
      reply.slot = request.slot;
      WriteViewCallbackReply(reply);
    }
  } catch (...) {
    // Retire the callback scopes for this connection. The command and render channels have their own lifetimes.
    RevokeViewCallbacks();
    CloseViewCallbackChannel();
  }
}

void Worker::RevokeViewCallbacks() noexcept {
  std::map<std::uint32_t, ViewCallbackEntry> retired;
  {
    std::lock_guard lock(view_callbacks_mutex_);
    view_callbacks_closed_ = true;
    retired.swap(view_callbacks_);
  }
  for (const auto& [id, entry] : retired) {
    if (const auto view_grants = entry.scope.lock()) view_grants->Close();
  }
}

void Worker::ObserveRequestFailure(bool activate, const Error& error) noexcept {
  if (error.Code() == ErrorCode::WorkerExited) {
    run_->Disconnected();
  } else if (!shutting_down_) {
    if (activate) {
      run_->ActivationFailed(PluginFailureStage::Activate, std::make_exception_ptr(error));
    } else {
      const auto reason = error.Code() == ErrorCode::DeadlineExceeded
          ? PluginStopReason::DeadlineExceeded : PluginStopReason::TransportError;
      run_->BeginStop(reason, error.Code(), error.what());
    }
  }
}

void Worker::Abort(const Error& error) noexcept {
  ObserveRequestFailure(false, error);
  Stop();
}

#if !HPK_PLATFORM_IOS
bool Worker::Connected() const noexcept { return Pid().has_value(); }
#endif

void Worker::Activate(Deadline deadline, std::stop_token stop, bool started, bool wait_for_slot) {
  Request({static_cast<std::uint32_t>(Command::Activate), 0, 0, {}}, deadline, stop, wait_for_slot, {}, started);
}

Frame Worker::Request(Frame request, std::chrono::milliseconds timeout, std::stop_token stop, bool wait_for_slot, std::shared_ptr<CallGrants> grants) {
  if (timeout <= std::chrono::milliseconds::zero() || timeout > std::chrono::hours(24)) {
    throw Error(ErrorCode::InvalidArgument, "Worker timeout must be between 1 ms and 24 hours");
  }
  return Request(std::move(request), std::chrono::steady_clock::now() + timeout, stop,
                 wait_for_slot, std::move(grants));
}

Frame Worker::Request(Frame request, Deadline deadline, std::stop_token stop, bool wait_for_slot, std::shared_ptr<CallGrants> grants, bool started) {
  const bool shutdown = request.code == static_cast<std::uint32_t>(Command::Shutdown);
  const bool activate = request.code == static_cast<std::uint32_t>(Command::Activate);
  {
    std::unique_lock lock(requests_);
    if (!wait_for_slot && request_active_ && request_maintenance_) {
      request_ready_.wait_until(lock, deadline, [&] { return !request_active_ || !request_maintenance_ || !active_; });
    }
    if (!wait_for_slot && request_active_) throw Error(ErrorCode::Busy, "The worker has an active invocation");
    request_ready_.wait_until(lock, stop, deadline, [&] {
      return !request_active_ || !active_ || (shutting_down_ && !shutdown);
    });
    // The caller that started an idle worker can retire it if its first activation expires.
    // An expired call sharing an existing worker leaves it available to the other callers.
    const bool initial_activation = activate && started && !request_active_ && !activated_ && active_ && !shutting_down_;
    if (!initial_activation) {
      if (stop.stop_requested()) throw Error(ErrorCode::Cancelled, "The call was cancelled");
      if (std::chrono::steady_clock::now() >= deadline) {
        throw Error(ErrorCode::DeadlineExceeded, "The request expired in the worker queue");
      }
    }
    if (!active_ || (shutting_down_ && !shutdown)) throw Error(ErrorCode::Closed, "The plugin generation is closed");
    request_active_ = true;
    request_maintenance_ = request.code == static_cast<std::uint32_t>(Command::Close) || shutdown;
  }
  RequestSlot slot{[this] {
    std::lock_guard lock(requests_);
    request_active_ = false;
    request_ready_.notify_all();
  }};
  if (grants) grants->SetDeadline(deadline);
#if defined(__ANDROID__)
  invocation_cancel_ = std::stop_source{};
#endif
  if (!active_) throw Error(ErrorCode::Closed, "The plugin generation is closed");
  if (!Connected()) {
    run_->Disconnected();
    Stop();
    throw Error(ErrorCode::WorkerExited, "The plugin worker exited");
  }

  // Several handles can ask for the same activation. Check under the worker request slot.
  if (activate && activated_) return {};
  Frame reply{};
  try {
    // Android drains cancelled exchanges; desktop workers can retire the whole process.
#if defined(__ANDROID__)
    std::stop_callback interrupt(stop, [this, grants] {
      invocation_cancel_.request_stop();
      if (grants) grants->Revoke();
    });
#else
    std::stop_callback interrupt(stop, [this] {
      try {
        PostTransportCancellation([worker = weak_from_this()] {
          if (const auto active = worker.lock()) {
            active->run_->BeginStop(PluginStopReason::Cancelled);
            active->Stop();
          }
        });
      } catch (...) {
        run_->BeginStop(PluginStopReason::Cancelled);
        Stop();
      }
    });
#endif
    CheckExchange(deadline, stop);
    CheckExchange(deadline, generation_stop_.get_token());
    if (next_call_ == (std::numeric_limits<std::uint32_t>::max)()) {
      throw Error(ErrorCode::Closed, "The worker has exhausted its invocation IDs");
    }
    request.call = ++next_call_;
    if (activate) request.payload = startup_.Encode();
    reply = Exchange(request, deadline, generation_stop_.get_token(), grants);
    CheckExchange(deadline, generation_stop_.get_token());
  } catch (const Error& error) {
    // Retire a failed exchange so a late reply cannot be read as the next request's response.
    const bool closed = !active_;
    if (stop.stop_requested()) run_->BeginStop(PluginStopReason::Cancelled);
    else ObserveRequestFailure(activate, error);
    Stop();
    if (stop.stop_requested()) throw Error(ErrorCode::Cancelled, "The call was cancelled");
    if (closed && error.Code() != ErrorCode::DeadlineExceeded) {
      // Opening a new generation from the exit event may have retired this worker already.
      if (!shutting_down_ && run_->ExitedUnexpectedly()) {
        throw Error(ErrorCode::WorkerExited, "The plugin worker exited");
      }
      throw Error(ErrorCode::Closed, "The plugin generation is closed");
    }
    throw;
  } catch (...) {
    if (activate) run_->ActivationFailed(PluginFailureStage::Activate, std::current_exception());
    else run_->BeginStop(PluginStopReason::TransportError, ErrorCode::PluginFailed, "The worker exchange failed");
    Stop();
    throw;
  }
  if (stop.stop_requested()) {
#if !defined(__ANDROID__)
    run_->BeginStop(PluginStopReason::Cancelled);
    Stop();
#endif
    throw Error(ErrorCode::Cancelled, "The call was cancelled");
  }
  if (!active_) throw Error(ErrorCode::Closed, "The plugin generation is closed");
  if (request.code == static_cast<std::uint32_t>(Command::Invoke) && callback_stop_.stop_requested()) {
    throw Error(ErrorCode::Closed, "The plugin generation is closing");
  }

  if (reply.kind == FrameKind::Reply && reply.call == request.call && !reply.callback && !reply.operation &&
      !reply.slot && !reply.synchronous) {
    if (reply.code == 0) {
      const auto valid = (shutdown || activate)
          ? reply.instance == 0 && reply.payload.empty()
          : reply.instance != 0 && (request.instance == 0 || request.instance == reply.instance);
      if (valid) {
        if (activate) {
          activated_ = true;
          run_->Activated();
        }
        if (grants) grants->Complete();
        return reply;
      }
    } else if (IsErrorCode(reply.code) && reply.instance == 0 &&
               IsUtf8(AsText(reply.payload))) {
      const Error error(static_cast<ErrorCode>(reply.code), std::string(AsText(reply.payload)));
      if (activate) {
        run_->ActivationFailed(PluginFailureStage::Activate, std::make_exception_ptr(error));
#if defined(__ANDROID__)
        try {
          Frame shutdown{static_cast<std::uint32_t>(Command::Shutdown), 0, 0, {}};
          shutdown.call = ++next_call_;
          const auto closed = Exchange(shutdown, deadline, generation_stop_.get_token(), {});
          graceful_shutdown_ = closed.kind == FrameKind::Reply && closed.call == shutdown.call && !closed.code;
        } catch (...) {
          // An unresponsive activation can require retiring every package sharing this process.
        }
#endif
        Stop();
      }
      throw error;
    }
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
    const auto reply = Request({static_cast<std::uint32_t>(Command::Create), 0, 0, std::move(factory)},
                               DefaultTimeout, stop);
    Request({static_cast<std::uint32_t>(Command::Close), reply.instance, 0, {}}, DefaultTimeout, stop);
  }
}

void Worker::BeginShutdown(PluginStopReason reason) noexcept {
  run_->BeginStop(reason);
  {
    std::lock_guard lock(requests_);
    shutting_down_ = true;
  }
  request_ready_.notify_all();
  callback_stop_.request_stop();
  RevokeViewCallbacks();
}

void Worker::Shutdown(std::chrono::milliseconds timeout) noexcept {
  std::call_once(shutdown_, [&] {
    if (!active_) return;
    BeginShutdown();
    // Give the active exchange and the teardown hook one bounded shutdown budget.
    try {
      Request({static_cast<std::uint32_t>(Command::Shutdown), 0, 0, {}}, timeout);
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
