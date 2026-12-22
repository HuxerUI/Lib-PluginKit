#pragma once

#include "mux_transport.h"
#include "plugin_module.h"
#if HPK_PLATFORM_IOS
#include "digest.h"
#endif

#include <atomic>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <unordered_map>
#include <vector>

namespace huxerui::pluginkit::detail::worker_server {

struct PendingCallback {
  FrameKind kind;
  std::uint32_t call;
  std::uint32_t scope;
  std::uint32_t callback;
  std::uint32_t instance;
  std::uint32_t operation;
  std::uint32_t slot;
  std::uint32_t read_limit;
  std::uint32_t scope_key;
  hpk_stream_dispatch_v1 stream_dispatch;
  void* stream_user;
  hpk_complete_v1 complete;
  void* user;
};

inline void CompleteCallback(const PendingCallback& message, const Frame& reply) {
  const bool stream = message.kind == FrameKind::StreamCall;
  if (reply.kind != (stream ? FrameKind::StreamReply : FrameKind::ServiceReply) ||
      reply.call != message.call || reply.scope != message.scope || reply.callback != message.callback ||
      reply.instance != message.instance || reply.slot != message.slot || reply.Synchronous() ||
      reply.operation != (stream ? message.operation : 0) ||
      (reply.code && !IsUtf8(AsText(reply.payload))) || (!stream && reply.code && !IsErrorCode(reply.code)) ||
      (stream && !reply.code && reply.payload.size() > message.read_limit)) {
    throw Error(ErrorCode::Protocol, "Invalid host callback response");
  }
  message.complete(message.user, reply.code, {reinterpret_cast<const std::uint8_t*>(reply.payload.data()),
                                             static_cast<std::uint32_t>(reply.payload.size())});
}

inline void FailCallback(const PendingCallback& message) noexcept {
  const auto status = message.kind == FrameKind::StreamCall
      ? 1u + static_cast<std::uint32_t>(IoErrorCode::Io) : static_cast<std::uint32_t>(ErrorCode::Closed);
  message.complete(message.user, status, {});
}

class Session;

struct RetainedScope {
  Session* session;
  std::uint32_t instance;
  std::uint32_t scope_id;
  void* state;
  std::int32_t (HPK_CALL *is_open)(const void*);
  bool ended = false;

  bool IsOpen() const { return !ended && is_open(state) != 0; }
};

struct Instance {
  struct ScopeEntry {
    std::unique_ptr<void, void (HPK_CALL *)(void*)> state;
    std::shared_ptr<RetainedScope> scope;
  };

  const hpk_extension_v1& factory;
  std::unique_ptr<void, decltype(hpk_extension_v1::close)> object;
  // Retained scopes retire before the C++ implementation is destroyed.
  std::vector<ScopeEntry> scopes;
};

struct ActiveInvocation {
  Session* session = nullptr;
  std::uint64_t token = 0;
  std::uint32_t call = 0;
  std::uint32_t instance = 0;
  bool synchronous = false;
  bool allow_callbacks = false;
  void* call_handle = nullptr;
  Instance* target = nullptr;
  bool completed = false;
};

// Package Tasks can interleave on one application thread (including Android shared slots).
// active_invocations is mutex-protected because concurrent or cancellable synchronous methods run on worker pool threads.
inline thread_local bool application_thread = false;
inline std::mutex active_invocations_mutex;
inline std::uint64_t next_token = 0;
inline std::map<std::uint64_t, std::shared_ptr<ActiveInvocation>> active_invocations;
inline std::map<std::uint64_t, std::weak_ptr<RetainedScope>> retained_scopes;

class Session {
public:
  Session(std::filesystem::path path, TaskScope tasks, MuxTransport::ReadFn read, MuxTransport::WriteFn write,
          MuxTransport::InterruptFn interrupt, int module_fd = -1)
      : path_(std::move(path)), module_fd_(module_fd), tasks_(std::move(tasks)) {
    StartTransport(std::move(read), std::move(write), std::move(interrupt));
  }

#if HPK_PLATFORM_IOS
  Session(const hpk_plugin_v1& binding, std::filesystem::path bundle, std::filesystem::path data, TaskScope tasks,
          MuxTransport::ReadFn read, MuxTransport::WriteFn write, MuxTransport::InterruptFn interrupt)
      : path_(std::move(bundle)), static_binding_(&binding), data_(std::move(data)), tasks_(std::move(tasks)) {
    StartTransport(std::move(read), std::move(write), std::move(interrupt));
  }
#endif

  ~Session() {
    if (transport_) {
      transport_->Close();
      transport_->Join();
    }
    FailAllCallbacks();
  }

  Session(const Session&) = delete;
  Session& operator=(const Session&) = delete;

  void Wait() {
    if (transport_) transport_->Wait();
    std::unique_lock lock(done_mutex_);
    done_ready_.wait(lock, [this] { return retired_; });
  }

  void SendCallback(Frame frame, std::uint32_t scope_key, hpk_stream_dispatch_v1 stream_dispatch, void* stream_user,
                    hpk_complete_v1 complete, void* user) {
    std::uint32_t callback_id = 0;
    {
      std::lock_guard lock(callbacks_mutex_);
      if (callbacks_closed_) throw Error(ErrorCode::Closed, "The worker transport is closed");
      if (pending_callbacks_.size() >= HPK_MAX_CALLBACKS || next_callback_ == UINT32_MAX) {
        throw Error(ErrorCode::Busy, "The worker callback queue is busy");
      }
      if (scope_key != 0 && scope_inflight_[scope_key] >= HPK_MAX_SCOPE_CALLBACKS) {
        throw Error(ErrorCode::Busy, "The scope callback limit was reached");
      }
      callback_id = ++next_callback_;
      frame.callback = callback_id;
      pending_callbacks_.emplace(callback_id, PendingCallback{
          frame.kind, frame.call, frame.scope, callback_id, frame.instance, frame.operation,
          frame.slot, frame.read_limit, scope_key, stream_dispatch, stream_user, complete, user});
      if (scope_key != 0) ++scope_inflight_[scope_key];
    }
    try {
      if (!transport_->Send(std::move(frame), false)) {
        throw Error(ErrorCode::Closed, "The worker transport is closed");
      }
    } catch (...) {
      std::lock_guard lock(callbacks_mutex_);
      if (pending_callbacks_.erase(callback_id) && scope_key != 0) {
        if (auto it = scope_inflight_.find(scope_key); it != scope_inflight_.end()) {
          if (--it->second == 0) scope_inflight_.erase(it);
        }
      }
      throw;
    }
  }

  void SendFrame(Frame frame, bool high_priority = true) noexcept {
    try {
      if (transport_) (void)transport_->Send(std::move(frame), high_priority);
    } catch (...) {
    }
  }

  void EndScope(const std::shared_ptr<RetainedScope>& scope, std::uint32_t error_code, hpk_buffer_v1 diagnostic) noexcept {
    if (!scope || std::exchange(scope->ended, true)) return;
    if (const auto found = instances_.find(scope->instance); found != instances_.end()) {
      auto& scopes = found->second.scopes;
      std::erase_if(scopes, [&](const auto& entry) { return entry.scope == scope; });
    }
    Frame frame{};
    frame.kind = FrameKind::ScopeClosed;
    frame.code = error_code;
    frame.scope = scope->scope_id;
    frame.instance = scope->instance;
    if (diagnostic.size && diagnostic.data && diagnostic.size <= MaxPayload) {
      const auto view = std::as_bytes(std::span(diagnostic.data, diagnostic.size));
      frame.payload.assign(view.begin(), view.end());
    }
    SendFrame(std::move(frame), true);
  }

  void FinishInvocation(const std::shared_ptr<ActiveInvocation>& inv, std::uint32_t status, hpk_buffer_v1 buffer) noexcept {
    if (std::exchange(inv->completed, true)) return;
    {
      std::lock_guard lock(active_invocations_mutex);
      active_invocations.erase(inv->token);
    }
    call_tokens_.erase(inv->call);
    session_tokens_.erase(inv->token);
    if (inv->call_handle && binding_ && binding_->release_invocation) {
      binding_->release_invocation(std::exchange(inv->call_handle, nullptr));
    }
    Frame reply{};
    try {
      CheckPluginStatus(static_cast<std::int32_t>(status));
      if (buffer.size > MaxPayload) throw Error(ErrorCode::PayloadTooLarge, "The plugin response exceeds the payload limit");
      reply.instance = inv->instance;
      if (buffer.size) {
        if (!buffer.data) throw Error(ErrorCode::Protocol, "The plugin returned an invalid buffer");
        const auto bytes = std::as_bytes(std::span(buffer.data, buffer.size));
        reply.payload.assign(bytes.begin(), bytes.end());
      }
    } catch (const Error& error) {
      reply = ErrorReply(error);
    } catch (...) {
      reply = ErrorReply(Error(ErrorCode::PluginFailed, "Cannot encode the plugin result"));
    }
    reply.kind = FrameKind::Reply;
    reply.call = inv->call;
    SendFrame(std::move(reply), true);
    CheckPendingCloseOrShutdown();
  }

  void RetireOnApplicationThread() noexcept {
    application_thread = true;
    if (retired_on_app_) return;
    retired_on_app_ = true;
    CancelAllActive();
    if (binding_) {
      instances_.clear();
      const auto activation = std::exchange(activation_, nullptr);
      const auto* binding = std::exchange(binding_, nullptr);
      try {
        if (activation) (void)binding->deactivate(activation);
      } catch (...) {
      }
    }
    MarkRetired();
  }

  bool CleanShutdown() const noexcept { return clean_shutdown_; }

private:
  void StartTransport(MuxTransport::ReadFn read, MuxTransport::WriteFn write, MuxTransport::InterruptFn interrupt) {
    transport_ = std::make_unique<MuxTransport>(
        std::move(read), std::move(write), std::move(interrupt),
        [this](Frame frame) { OnFrame(std::move(frame)); },
        [this](std::optional<Error> error) { OnClosed(std::move(error)); });
  }

  void MarkRetired() noexcept {
    {
      std::lock_guard lock(done_mutex_);
      retired_ = true;
    }
    done_ready_.notify_all();
  }

  void FailAllCallbacks() noexcept {
    std::map<std::uint32_t, PendingCallback> retired;
    {
      std::lock_guard lock(callbacks_mutex_);
      callbacks_closed_ = true;
      retired.swap(pending_callbacks_);
      scope_inflight_.clear();
    }
    for (const auto& [id, pending] : retired) FailCallback(pending);
  }

  void OnClosed(std::optional<Error>) noexcept {
    FailAllCallbacks();
    try {
      tasks_.Post([this] { RetireOnApplicationThread(); });
    } catch (...) {
      MarkRetired();
    }
  }

  void OnFrame(Frame frame) {
    if (frame.kind == FrameKind::ServiceReply || frame.kind == FrameKind::StreamReply) {
      PendingCallback pending{};
      {
        std::lock_guard lock(callbacks_mutex_);
        const auto found = pending_callbacks_.find(frame.callback);
        if (found == pending_callbacks_.end()) {
          throw Error(ErrorCode::Protocol, "Unexpected host callback response");
        }
        pending = found->second;
        pending_callbacks_.erase(found);
        if (pending.scope_key != 0) {
          if (auto it = scope_inflight_.find(pending.scope_key); it != scope_inflight_.end()) {
            if (--it->second == 0) scope_inflight_.erase(it);
          }
        }
      }
      CompleteCallback(pending, frame);
      return;
    }
    if (frame.kind == FrameKind::StreamCall) {
      if (!frame.callback || !frame.call || !frame.slot || !frame.operation || frame.code || frame.Synchronous()) {
        throw Error(ErrorCode::Protocol, "Invalid host-to-worker stream call");
      }
      tasks_.Post([this, request = std::move(frame)]() mutable {
        application_thread = true;
        HandleHostStreamCall(std::move(request));
      });
      return;
    }
    if (frame.kind == FrameKind::Cancel) {
      if (!frame.call || frame.callback || frame.scope || frame.code || !frame.payload.empty()) {
        throw Error(ErrorCode::Protocol, "Invalid cancel frame");
      }
      tasks_.Post([this, call = frame.call] {
        application_thread = true;
        HandleCancel(call);
      });
      return;
    }
    if (frame.kind != FrameKind::Request || !frame.call || frame.callback) {
      throw Error(ErrorCode::Protocol, "Invalid host request frame");
    }
    tasks_.Post([this, request = std::move(frame)]() mutable {
      application_thread = true;
      HandleRequest(std::move(request));
    });
  }

  void HandleHostStreamCall(Frame request) noexcept {
    hpk_stream_dispatch_v1 dispatch = nullptr;
    void* stream_user = nullptr;
    {
      std::lock_guard lock(callbacks_mutex_);
      if (const auto found = pending_callbacks_.find(request.callback); found != pending_callbacks_.end()) {
        dispatch = found->second.stream_dispatch;
        stream_user = found->second.stream_user;
      }
    }
    auto send_err = [this, &request](IoErrorCode code) {
      Frame reply{};
      reply.kind = FrameKind::StreamReply;
      reply.code = static_cast<std::uint32_t>(code) + 1u;
      reply.call = request.call;
      reply.callback = request.callback;
      reply.operation = request.operation;
      reply.slot = request.slot;
      const auto msg = AsBytes("The plugin stream is closed");
      reply.payload.assign(msg.begin(), msg.end());
      SendFrame(std::move(reply), true);
    };
    if (!dispatch || !stream_user) {
      send_err(IoErrorCode::Io);
      return;
    }
    struct StreamReplyCtx {
      Session* session;
      std::uint32_t call;
      std::uint32_t callback;
      std::uint32_t operation;
      std::uint32_t slot;
    };
    auto* ctx = new StreamReplyCtx{this, request.call, request.callback, request.operation, request.slot};
    const auto complete = +[](void* user, std::uint32_t status, hpk_buffer_v1 buffer) noexcept {
      const std::unique_ptr<StreamReplyCtx> owner(static_cast<StreamReplyCtx*>(user));
      Frame reply{};
      reply.kind = FrameKind::StreamReply;
      reply.code = status;
      reply.call = owner->call;
      reply.callback = owner->callback;
      reply.operation = owner->operation;
      reply.slot = owner->slot;
      if (buffer.size && buffer.data && buffer.size <= MaxStreamChunk) {
        const auto view = std::as_bytes(std::span(buffer.data, buffer.size));
        reply.payload.assign(view.begin(), view.end());
      }
      owner->session->SendFrame(std::move(reply), true);
    };
    const auto status = dispatch(stream_user, request.slot, request.operation, request.read_limit,
        {reinterpret_cast<const std::uint8_t*>(request.payload.data()),
         static_cast<std::uint32_t>(request.payload.size())},
        complete, ctx);
    if (status != HPK_OK) {
      delete ctx;
      send_err(IoErrorCode::Io);
    }
  }

  void HandleCancel(std::uint32_t call) noexcept {
    const auto found = call_tokens_.find(call);
    if (found == call_tokens_.end()) return;
    std::shared_ptr<ActiveInvocation> inv;
    {
      std::lock_guard lock(active_invocations_mutex);
      if (const auto active = active_invocations.find(found->second); active != active_invocations.end()) {
        inv = active->second;
      }
    }
    if (inv && inv->call_handle && binding_ && binding_->cancel_invocation) {
      binding_->cancel_invocation(inv->call_handle);
    }
  }

  void CancelAllActive() noexcept {
    const auto tokens = session_tokens_;
    for (const auto token : tokens) {
      std::shared_ptr<ActiveInvocation> inv;
      {
        std::lock_guard lock(active_invocations_mutex);
        if (const auto found = active_invocations.find(token); found != active_invocations.end()) {
          inv = found->second;
        }
      }
      if (inv && inv->call_handle && binding_ && binding_->cancel_invocation) {
        binding_->cancel_invocation(inv->call_handle);
      }
    }
  }

  void HandleRequest(Frame request) {
    if (retired_on_app_) return;
    try {
      if (auto reply = Dispatch(request)) {
        reply->kind = FrameKind::Reply;
        reply->call = request.call;
        if (request.code == static_cast<std::uint32_t>(Command::Shutdown)) {
          clean_shutdown_ = true;
          retired_on_app_ = true;
          transport_->SendFinalAndDrain(std::move(*reply));
          MarkRetired();
        } else {
          SendFrame(std::move(*reply), true);
        }
      }
    } catch (const Error& error) {
      auto reply = ErrorReply(error);
      reply.kind = FrameKind::Reply;
      reply.call = request.call;
      if (request.code == static_cast<std::uint32_t>(Command::Shutdown)) {
        retired_on_app_ = true;
        transport_->SendFinalAndDrain(std::move(reply));
        MarkRetired();
      } else {
        SendFrame(std::move(reply), true);
      }
    } catch (...) {
      auto reply = ErrorReply(Error(ErrorCode::PluginFailed, "Worker dispatch failed"));
      reply.kind = FrameKind::Reply;
      reply.call = request.call;
      if (request.code == static_cast<std::uint32_t>(Command::Shutdown)) {
        retired_on_app_ = true;
        transport_->SendFinalAndDrain(std::move(reply));
        MarkRetired();
      } else {
        SendFrame(std::move(reply), true);
      }
    }
  }

  void CheckPendingCloseOrShutdown() noexcept {
    // Complete deferred Close requests whose instances now have zero active invocations.
    for (auto it = pending_closes_.begin(); it != pending_closes_.end();) {
      if (HasActiveOnInstance(it->second)) {
        ++it;
        continue;
      }
      const auto call = it->first;
      const auto inst = it->second;
      it = pending_closes_.erase(it);
      instances_.erase(inst);
      Frame reply{.kind = FrameKind::Reply, .call = call, .instance = inst};
      SendFrame(std::move(reply), true);
    }
    if (pending_shutdown_call_ && session_tokens_.empty()) {
      const auto call = *std::exchange(pending_shutdown_call_, std::nullopt);
      Frame reply{};
      try {
        CompleteShutdown();
      } catch (const Error& error) {
        reply = ErrorReply(error);
      } catch (...) {
        reply = ErrorReply(Error(ErrorCode::PluginFailed, "Worker shutdown failed"));
      }
      reply.kind = FrameKind::Reply;
      reply.call = call;
      clean_shutdown_ = reply.code == 0;
      retired_on_app_ = true;
      transport_->SendFinalAndDrain(std::move(reply));
      MarkRetired();
    }
  }

  bool HasActiveOnInstance(std::uint32_t instance_id) const noexcept {
    std::lock_guard lock(active_invocations_mutex);
    for (const auto token : session_tokens_) {
      if (const auto found = active_invocations.find(token);
          found != active_invocations.end() && found->second->instance == instance_id) {
        return true;
      }
    }
    return false;
  }

  static void HPK_CALL FinishInvoke(void* user, std::uint32_t status, hpk_buffer_v1 buffer) noexcept {
    const std::unique_ptr<std::shared_ptr<ActiveInvocation>> owner(
        static_cast<std::shared_ptr<ActiveInvocation>*>(user));
    auto& inv = *owner;
    inv->session->FinishInvocation(inv, status, buffer);
  }

  std::optional<Frame> Dispatch(const Frame& request) {
    if (request.slot) InvalidRequest();
    if (request.code == static_cast<std::uint32_t>(Command::Shutdown)) {
      if (request.instance || request.operation || request.scope || request.Synchronous() || !request.payload.empty()) {
        InvalidRequest();
      }
      shutting_down_ = true;
      CancelAllActive();
      if (!session_tokens_.empty()) {
        pending_shutdown_call_ = request.call;
        return std::nullopt;
      }
      CompleteShutdown();
      return Frame{};
    }
    if (shutting_down_) throw Error(ErrorCode::Closed, "The worker is shutting down");
    if (request.code == static_cast<std::uint32_t>(Command::Activate)) {
      if (binding_ || request.instance || request.operation || request.scope || request.Synchronous()) InvalidRequest();
      Activate(PluginStartup::Decode(request.payload));
      return Frame{};
    }
    if (request.code == static_cast<std::uint32_t>(Command::Create)) {
      if (!binding_ || request.instance || request.operation || request.scope || request.Synchronous()) InvalidRequest();
      Reader reader(request.payload);
      reader.Record(2);
      const auto point = reader.Text();
      const auto ordinal = Codec<std::uint32_t>::Read(reader);
      reader.Finish();
      const auto* factory = FindExtension(*binding_, point, ordinal);
      if (!factory) InvalidRequest();
      if (instances_.size() >= 256 || next_instance_ == 0) {
        throw Error(ErrorCode::PluginFailed, "Worker instance limit reached");
      }
      void* raw = nullptr;
      const auto id = next_instance_++;
      const auto status = factory->create(activation_, &raw);
      Instance instance{*factory, {raw, factory->close}, {}};
      CheckPluginStatus(status);
      if (!instance.object) throw Error(ErrorCode::Protocol, "The plugin returned an empty instance");
      instances_.emplace(id, std::move(instance));
      return Frame{.instance = id};
    }

    const auto instance = instances_.find(request.instance);
    if (instance == instances_.end()) throw Error(ErrorCode::Closed, "The worker instance is closed");
    if (request.code == static_cast<std::uint32_t>(Command::Close)) {
      if (request.operation || request.scope || request.Synchronous() || !request.payload.empty()) InvalidRequest();
      if (HasActiveOnInstance(request.instance)) {
        pending_closes_.emplace(request.call, request.instance);
        return std::nullopt;
      }
      instances_.erase(instance);
      return Frame{.instance = request.instance};
    }
    if (request.code == static_cast<std::uint32_t>(Command::CloseScope)) {
      if (!request.scope || request.operation || request.Synchronous() || !request.payload.empty()) InvalidRequest();
      auto& scopes = instance->second.scopes;
      std::erase_if(scopes, [&](const auto& entry) {
        if (entry.scope->scope_id == request.scope) {
          entry.scope->ended = true;
          return true;
        }
        return false;
      });
      return Frame{.instance = request.instance};
    }
    if (request.code != static_cast<std::uint32_t>(Command::Invoke) || !request.operation) {
      InvalidRequest();
    }

    auto& target = instance->second;
    if (next_token == UINT64_MAX) throw Error(ErrorCode::Busy, "Worker invocation tokens exhausted");
    const auto token = ++next_token;
    auto inv = std::make_shared<ActiveInvocation>(ActiveInvocation{
        this, token, request.call, request.instance, request.Synchronous(), request.AllowCallbacks(),
        nullptr, &target, false});
    {
      std::lock_guard lock(active_invocations_mutex);
      active_invocations.emplace(token, inv);
    }
    call_tokens_.emplace(request.call, token);
    session_tokens_.insert(token);

    auto* user = new std::shared_ptr<ActiveInvocation>(inv);
    void* call_handle = nullptr;
    const auto status = target.factory.invoke(target.object.get(), &HostCallbacks(), token, request.scope,
        request.operation, reinterpret_cast<const std::uint8_t*>(request.payload.data()),
        static_cast<std::uint32_t>(request.payload.size()), FinishInvoke, user, &call_handle);
    if (status != HPK_OK) {
      delete user;
      {
        std::lock_guard lock(active_invocations_mutex);
        active_invocations.erase(token);
      }
      call_tokens_.erase(request.call);
      session_tokens_.erase(token);
      if (call_handle && binding_ && binding_->release_invocation) binding_->release_invocation(call_handle);
      CheckPluginStatus(status);
    }
    if (inv->completed) {
      if (call_handle && binding_ && binding_->release_invocation) binding_->release_invocation(call_handle);
    } else {
      inv->call_handle = call_handle;
    }
    return std::nullopt;
  }

  void CompleteShutdown() {
    if (!binding_) return;
    instances_.clear();
    const auto status = binding_->deactivate(std::exchange(activation_, nullptr));
    binding_ = nullptr;
    CheckPluginStatus(status);
  }

  void Activate(const PluginStartup& startup) {
#if HPK_PLATFORM_IOS
    const auto& key = startup.data_directory;
    if (key.size() < 66 || key.size() > 255 || !IsDigest(std::string_view(key).substr(0, 64)) ||
        key[64] != '-' || !IsId(std::string_view(key).substr(65))) {
      throw Error(ErrorCode::Protocol, "Invalid iOS plugin data key");
    }
    auto local = startup;
    local.bundle_directory = PathText(path_);
    local.data_directory = PathText(data_ / key);
    const auto& binding = *static_binding_;
    activation_ = ActivatePlugin(binding, local, HPK_WORKER_PROCESS);
#else
    const auto& binding = LoadPluginModule(path_, module_fd_);
    activation_ = ActivatePlugin(binding, startup, HPK_WORKER_PROCESS);
#endif
    binding_ = &binding;
  }

  [[noreturn]] static void InvalidRequest() { throw Error(ErrorCode::Protocol, "Invalid worker request"); }

  static const hpk_host_v1& HostCallbacks() noexcept;

  std::filesystem::path path_;
  int module_fd_ = -1;
#if HPK_PLATFORM_IOS
  const hpk_plugin_v1* static_binding_ = nullptr;
  std::filesystem::path data_;
#endif
  TaskScope tasks_;
  std::unique_ptr<MuxTransport> transport_;

  const hpk_plugin_v1* binding_ = nullptr;
  void* activation_ = nullptr;
  std::unordered_map<std::uint32_t, Instance> instances_;
  std::uint32_t next_instance_ = 1;
  std::map<std::uint32_t, std::uint64_t> call_tokens_;
  std::set<std::uint64_t> session_tokens_;
  std::map<std::uint32_t, std::uint32_t> pending_closes_;
  std::optional<std::uint32_t> pending_shutdown_call_;
  bool shutting_down_ = false;
  bool retired_on_app_ = false;
  bool clean_shutdown_ = false;

  std::mutex callbacks_mutex_;
  std::map<std::uint32_t, PendingCallback> pending_callbacks_;
  std::map<std::uint32_t, std::size_t> scope_inflight_;
  std::uint32_t next_callback_ = 0;
  bool callbacks_closed_ = false;

  std::mutex done_mutex_;
  std::condition_variable done_ready_;
  bool retired_ = false;
};

inline void SendHostCallback(std::uint64_t token, Frame frame, hpk_stream_dispatch_v1 stream_dispatch, void* stream_user,
                             hpk_complete_v1 complete, void* user, ErrorCode closed) {
  std::shared_ptr<ActiveInvocation> active_inv;
  {
    std::lock_guard lock(active_invocations_mutex);
    if (const auto found = active_invocations.find(token); found != active_invocations.end()) {
      active_inv = found->second;
    }
  }
  if (active_inv) {
    if (!active_inv->synchronous && !application_thread) {
      throw Error(closed, "Host callbacks require the application thread");
    }
    if (active_inv->synchronous && frame.kind == FrameKind::ServiceCall && !active_inv->allow_callbacks) {
      throw Error(ErrorCode::CallbackUnavailable,
                  "A synchronous call on the application thread cannot use host callbacks");
    }
    frame.instance = active_inv->instance;
    frame.call = active_inv->call;
    frame.scope = 0;
    active_inv->session->SendCallback(std::move(frame), 0, stream_dispatch, stream_user, complete, user);
    return;
  }
  if (!application_thread) throw Error(closed, "Host callbacks require the application thread");
  if (const auto found = retained_scopes.find(token); found != retained_scopes.end()) {
    if (const auto scope = found->second.lock(); scope && scope->IsOpen()) {
      frame.instance = scope->instance;
      frame.call = 0;
      frame.scope = scope->scope_id;
      scope->session->SendCallback(std::move(frame), scope->scope_id, stream_dispatch, stream_user, complete, user);
      return;
    }
  }
  throw Error(closed, "The callback scope is closed");
}

inline std::uint32_t HPK_CALL CallHost(std::uint64_t token, std::uint32_t receiver, const char* id, std::uint32_t version,
                                       const char* fingerprint, std::uint32_t operation, const std::uint8_t* data,
                                       std::uint32_t size, hpk_stream_dispatch_v1 stream_dispatch, void* stream_user,
                                       hpk_complete_v1 complete, void* user) noexcept {
  try {
    if (!id || !fingerprint || !operation || (size && !data) || !complete) {
      throw Error(ErrorCode::InvalidArgument, "Invalid host service call");
    }
    Frame frame{};
    frame.kind = FrameKind::ServiceCall;
    frame.operation = operation;
    frame.slot = receiver;
    frame.payload = ServicePayload({id, version, fingerprint}, std::as_bytes(std::span(data, size)));
    SendHostCallback(token, std::move(frame), stream_dispatch, stream_user, complete, user,
                     receiver ? ErrorCode::ReceiverClosed : ErrorCode::ServiceUnavailable);
    return 0;
  } catch (const Error& error) {
    return static_cast<std::uint32_t>(error.Code());
  } catch (...) {
    return static_cast<std::uint32_t>(ErrorCode::PluginFailed);
  }
}

inline std::uint32_t HPK_CALL CallStream(std::uint64_t token, std::uint32_t slot, std::uint32_t operation,
                                         std::uint32_t count, hpk_buffer_v1 payload, hpk_complete_v1 complete,
                                         void* user) noexcept {
  try {
    if (!slot || !complete || (payload.size && !payload.data) ||
        !IsStreamOperation(operation, count, payload.size)) {
      throw Error(ErrorCode::InvalidArgument, "Invalid invocation stream operation");
    }
    Frame frame{};
    frame.kind = FrameKind::StreamCall;
    frame.operation = operation;
    frame.slot = slot;
    frame.read_limit = count;
    if (payload.size) {
      const auto data = std::as_bytes(std::span(payload.data, payload.size));
      frame.payload.assign(data.begin(), data.end());
    }
    SendHostCallback(token, std::move(frame), nullptr, nullptr, complete, user, ErrorCode::Closed);
    return 0;
  } catch (const Error& error) {
    return static_cast<std::uint32_t>(error.Code());
  } catch (...) {
    return static_cast<std::uint32_t>(ErrorCode::PluginFailed);
  }
}

inline std::uint32_t HPK_CALL RetainScope(std::uint64_t invocation, std::uint32_t scope_id, void* state,
    void (HPK_CALL *close)(void*), std::int32_t (HPK_CALL *is_open)(const void*), std::uint64_t* scope_token) noexcept {
  if (!application_thread) return static_cast<std::uint32_t>(ErrorCode::Closed);
  std::shared_ptr<ActiveInvocation> inv_ptr;
  {
    std::lock_guard lock(active_invocations_mutex);
    if (const auto found = active_invocations.find(invocation); found != active_invocations.end()) {
      inv_ptr = found->second;
    }
  }
  if (!inv_ptr || !inv_ptr->target) return static_cast<std::uint32_t>(ErrorCode::Closed);
  if (!scope_id || !state || !close || !is_open || !scope_token) {
    return static_cast<std::uint32_t>(ErrorCode::InvalidArgument);
  }
  if (next_token == UINT64_MAX) return static_cast<std::uint32_t>(ErrorCode::Busy);
  try {
    auto& inv = *inv_ptr;
    auto& scopes = inv.target->scopes;
    std::erase_if(scopes, [](const auto& entry) { return !entry.scope->IsOpen(); });
    std::erase_if(retained_scopes, [](const auto& entry) { return entry.second.expired(); });
    auto scope = std::make_shared<RetainedScope>(RetainedScope{
        inv.session, inv.instance, scope_id, state, is_open, false});
    const auto id = ++next_token;
    retained_scopes.emplace(id, scope);
    scopes.push_back({{nullptr, close}, std::move(scope)});
    scopes.back().state.reset(state);
    *scope_token = id;
    return 0;
  } catch (...) {
    return static_cast<std::uint32_t>(ErrorCode::PluginFailed);
  }
}

inline void HPK_CALL EndScopeCallback(std::uint64_t scope_token, std::uint32_t error_code,
                                      hpk_buffer_v1 diagnostic) noexcept {
  if (!application_thread) return;
  const auto found = retained_scopes.find(scope_token);
  if (found == retained_scopes.end()) return;
  if (const auto scope = found->second.lock()) {
    scope->session->EndScope(scope, error_code, diagnostic);
  }
}

inline const hpk_host_v1& Session::HostCallbacks() noexcept {
  static constexpr hpk_host_v1 callbacks{sizeof(hpk_host_v1), CallHost, CallStream, RetainScope, EndScopeCallback};
  return callbacks;
}

} // namespace huxerui::pluginkit::detail::worker_server
