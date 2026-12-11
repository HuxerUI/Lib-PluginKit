#pragma once

#include "plugin_module.h"
#if HPK_PLATFORM_IOS
#include "digest.h"
#endif
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <unordered_map>
#include <thread>

namespace huxerui::pluginkit::detail::worker_server {

struct Outgoing {
  Frame frame;
  hpk_complete_v1 complete = nullptr;
  void* user = nullptr;
};

inline void CompleteCallback(const Outgoing& message, const Frame& reply) {
  const auto& outgoing = message.frame;
  const bool stream = outgoing.kind == FrameKind::StreamCall;
  if (reply.kind != (stream ? FrameKind::StreamReply : FrameKind::ServiceReply) ||
      reply.call != outgoing.call || reply.callback != outgoing.callback || reply.instance != outgoing.instance ||
      reply.slot != outgoing.slot || reply.synchronous || reply.operation != (stream ? outgoing.operation : 0) ||
      (reply.code && !IsUtf8(AsText(reply.payload))) || (!stream && reply.code && !IsErrorCode(reply.code)) ||
      (stream && !reply.code && reply.payload.size() > outgoing.read_limit)) {
    throw Error(ErrorCode::Protocol, "Invalid host callback response");
  }
  message.complete(message.user, reply.code, {reinterpret_cast<const std::uint8_t*>(reply.payload.data()),
                                             static_cast<std::uint32_t>(reply.payload.size())});
}

// The package shares this channel across its mounted views, independently of command exchanges.
class ViewCallbackChannel {
public:
  using Transact = std::function<Frame(const Frame&)>;
  using Interrupt = std::function<void(std::thread::native_handle_type)>;

  ViewCallbackChannel(Transact transact, Interrupt interrupt)
      : transact_(std::move(transact)), interrupt_(std::move(interrupt)) {}

  ~ViewCallbackChannel() {
    if (!thread_.joinable()) return;
    thread_.request_stop();
    std::unique_lock lock(mutex_);
    while (!closed_) {
      // Windows pipe cancellation can arrive between I/O calls. Retry until the transport loop stops.
      interrupt_(thread_.native_handle());
      ready_.wait_for(lock, std::chrono::milliseconds(10), [&] { return closed_; });
    }
  }

  void Send(Outgoing message) {
    std::lock_guard lock(mutex_);
    if (closed_) throw Error(ErrorCode::Closed, "The view callback channel is closed");
    if (pending_.size() >= 16 || next_callback_ == UINT32_MAX) {
      throw Error(ErrorCode::Busy, "The view callback channel is busy");
    }
    if (!thread_.joinable()) thread_ = std::jthread([this](std::stop_token stop) { Run(stop); });
    message.frame.callback = ++next_callback_;
    pending_.push_back(std::move(message));
    ready_.notify_one();
  }

private:
  static void Fail(const Outgoing& message) noexcept {
    const auto status = message.frame.kind == FrameKind::StreamCall
        ? 1u + static_cast<std::uint32_t>(IoErrorCode::Io) : static_cast<std::uint32_t>(ErrorCode::Closed);
    message.complete(message.user, status, {});
  }

  void Run(std::stop_token stop) noexcept {
    for (;;) {
      Outgoing message;
      {
        std::unique_lock lock(mutex_);
        if (!ready_.wait(lock, stop, [&] { return !pending_.empty(); }) || stop.stop_requested()) break;
        message = std::move(pending_.front());
        pending_.pop_front();
      }
      try {
        CompleteCallback(message, transact_(message.frame));
      } catch (...) {
        Fail(message);
        break;
      }
    }
    std::deque<Outgoing> retired;
    {
      std::lock_guard lock(mutex_);
      closed_ = true;
      retired.swap(pending_);
    }
    ready_.notify_all();
    for (const auto& message : retired) Fail(message);
  }

  Transact transact_;
  Interrupt interrupt_;
  std::mutex mutex_;
  std::condition_variable_any ready_;
  std::deque<Outgoing> pending_;
  std::uint32_t next_callback_ = 0;
  bool closed_ = false;
  std::jthread thread_;
};

struct MountedChannel {
  std::uint32_t instance;
  std::uint32_t callback_scope;
  ViewCallbackChannel* transport;
  void* connection;
  std::int32_t (HPK_CALL *is_open)(const void*);

  bool IsOpen() const { return is_open(connection) != 0; }
};

struct Instance {
  struct ViewConnection {
    std::unique_ptr<void, void (HPK_CALL *)(void*)> connection;
    std::shared_ptr<MountedChannel> scope;
  };

  const hpk_extension_v1& factory;
  std::unique_ptr<void, decltype(hpk_extension_v1::close)> object;
  // Connections retire their offscreen trees before the C++ implementation is destroyed.
  std::vector<ViewConnection> views;
};

struct ServiceChannel {
  explicit ServiceChannel(Frame incoming) : request(std::move(incoming)) {}

  void Send(Outgoing message) {
    std::lock_guard lock(mutex);
    if (callback_active) throw Error(ErrorCode::Busy, "The invocation already has an active callback");
    pending.emplace(std::move(message));
    callback_active = true;
    ready.notify_one();
  }

  void CompleteCallback() {
    std::lock_guard lock(mutex);
    callback_active = false;
  }

  void Reply(Frame reply) {
    std::lock_guard lock(mutex);
    if (callback_active) {
      reply = ErrorReply(Error(ErrorCode::Busy, "An invocation callback is still active"));
    }
    reply.kind = FrameKind::Reply;
    reply.call = request.call;
    final.emplace(std::move(reply));
    ready.notify_one();
  }

  Outgoing Receive() {
    std::unique_lock lock(mutex);
    ready.wait(lock, [&] { return pending || final; });
    if (!pending) return {std::move(*final)};
    auto message = std::move(*pending);
    pending.reset();
    return message;
  }

  const Frame request;
  std::uint32_t callback = 0;
  std::uint64_t invocation = 0;
  Instance* instance = nullptr;
  ViewCallbackChannel* view_callbacks = nullptr;

private:
  std::mutex mutex;
  std::condition_variable ready;
  std::optional<Outgoing> pending;
  std::optional<Frame> final;
  bool callback_active = false;
};

// Package Tasks can interleave on one application thread. ABI tokens identify an invocation or a mounted view.
// Wire call IDs identify a request on the command channel and a mount on the view callback channel.
inline thread_local bool application_thread = false;
inline std::uint64_t next_invocation = 0;
inline std::map<std::uint64_t, ServiceChannel*> active_channels;
inline std::map<std::uint64_t, std::weak_ptr<MountedChannel>> mounted_channels;

inline ServiceChannel* FindChannel(std::uint64_t invocation) {
  if (!application_thread) return nullptr;
  const auto found = active_channels.find(invocation);
  return found == active_channels.end() ? nullptr : found->second;
}

inline void Finish(ServiceChannel& channel, Frame reply) {
  // Publish the final reply after the plugin's dispatch Task releases its invocation context.
  if (channel.invocation) active_channels.erase(channel.invocation);
  channel.Reply(std::move(reply));
}

inline void SendCallback(std::uint64_t token, Outgoing message, ErrorCode closed) {
  if (auto* channel = FindChannel(token)) {
    if (channel->request.synchronous && message.frame.kind == FrameKind::ServiceCall) {
      throw Error(ErrorCode::CallbackUnavailable, "A synchronous call cannot use host callbacks");
    }
    if (channel->callback == UINT32_MAX) throw Error(ErrorCode::Busy, "The invocation callback limit was reached");
    message.frame.instance = channel->request.instance;
    message.frame.call = channel->request.call;
    message.frame.callback = channel->callback + 1;
    channel->Send(std::move(message));
    ++channel->callback;
    return;
  }
  if (application_thread) {
    if (const auto found = mounted_channels.find(token); found != mounted_channels.end()) {
      if (const auto scope = found->second.lock(); scope && scope->IsOpen()) {
        message.frame.instance = scope->instance;
        message.frame.call = scope->callback_scope;
        scope->transport->Send(std::move(message));
        return;
      }
    }
  }
  throw Error(closed, "The callback scope is closed");
}

inline std::uint32_t HPK_CALL CallHost(std::uint64_t invocation, std::uint32_t receiver, const char* id, std::uint32_t version,
                              const char* fingerprint, std::uint32_t operation, const std::uint8_t* data,
                              std::uint32_t size, hpk_complete_v1 complete, void* user) noexcept {
  try {
    if (!id || !fingerprint || !operation || (size && !data) || !complete) {
      throw Error(ErrorCode::InvalidArgument, "Invalid host service call");
    }
    auto payload = ServicePayload({id, version, fingerprint}, std::as_bytes(std::span(data, size)));
    SendCallback(invocation, {{0, 0, operation, std::move(payload), FrameKind::ServiceCall,
                               0, 0, receiver}, complete, user},
                 receiver ? ErrorCode::ReceiverClosed : ErrorCode::ServiceUnavailable);
    return 0;
  } catch (const Error& error) {
    return static_cast<std::uint32_t>(error.Code());
  } catch (...) {
    return static_cast<std::uint32_t>(ErrorCode::PluginFailed);
  }
}

inline std::uint32_t HPK_CALL CallStream(std::uint64_t invocation, std::uint32_t slot, std::uint32_t operation,
                                 std::uint32_t count, hpk_buffer_v1 payload, hpk_complete_v1 complete,
                                 void* user) noexcept {
  try {
    if (!slot || !complete || (payload.size && !payload.data) ||
        !IsStreamOperation(operation, count, payload.size)) {
      throw Error(ErrorCode::InvalidArgument, "Invalid invocation stream operation");
    }
    Bytes bytes;
    if (payload.size) {
      const auto data = std::as_bytes(std::span(payload.data, payload.size));
      bytes.assign(data.begin(), data.end());
    }
    SendCallback(invocation, {{0, 0, operation, std::move(bytes), FrameKind::StreamCall,
                               0, 0, slot, false, count}, complete, user}, ErrorCode::Closed);
    return 0;
  } catch (const Error& error) {
    return static_cast<std::uint32_t>(error.Code());
  } catch (...) {
    return static_cast<std::uint32_t>(ErrorCode::PluginFailed);
  }
}

inline void HPK_CALL FinishInvoke(void* user, std::uint32_t status, hpk_buffer_v1 buffer) noexcept {
  auto& channel = *static_cast<ServiceChannel*>(user);
  Frame reply{};
  try {
    CheckPluginStatus(static_cast<std::int32_t>(status));
    if (buffer.size > MaxPayload) throw Error(ErrorCode::PayloadTooLarge, "The plugin response exceeds the payload limit");
    reply.instance = channel.request.instance;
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
  Finish(channel, std::move(reply));
}

inline std::uint32_t HPK_CALL RetainView(std::uint64_t invocation, std::uint32_t callback_scope, void* connection,
    void (HPK_CALL *close)(void*), std::int32_t (HPK_CALL *is_open)(const void*), std::uint64_t* token) noexcept {
  auto* channel = FindChannel(invocation);
  if (!channel || !channel->instance || !channel->view_callbacks) return static_cast<std::uint32_t>(ErrorCode::Closed);
  if (!callback_scope || !connection || !close || !is_open || !token) return static_cast<std::uint32_t>(ErrorCode::InvalidArgument);
  if (next_invocation == UINT64_MAX) return static_cast<std::uint32_t>(ErrorCode::Busy);
  try {
    auto& views = channel->instance->views;
    std::erase_if(views, [](const auto& view) { return !view.scope->IsOpen(); });
    std::erase_if(mounted_channels, [](const auto& entry) { return entry.second.expired(); });
    auto scope = std::make_shared<MountedChannel>(MountedChannel{
        channel->request.instance, callback_scope, channel->view_callbacks, connection, is_open});
    const auto id = ++next_invocation;
    mounted_channels.emplace(id, scope);
    // Allocate the table entry before taking ownership from the plugin.
    views.push_back({{nullptr, close}, std::move(scope)});
    views.back().connection.reset(connection);
    *token = id;
    return 0;
  } catch (...) {
    return static_cast<std::uint32_t>(ErrorCode::PluginFailed);
  }
}

inline constexpr hpk_host_v1 HostCallbacks{CallHost, CallStream, RetainView};

class Server {
public:
#if HPK_PLATFORM_IOS
  Server(const hpk_plugin_v1& binding, std::filesystem::path bundle, std::filesystem::path data,
         ViewCallbackChannel& view_callbacks)
      : path_(std::move(bundle)), view_callbacks_(view_callbacks), static_binding_(binding), data_(std::move(data)) {}

  void Retire() { Shutdown(); }
#else
  explicit Server(std::filesystem::path path, ViewCallbackChannel& view_callbacks, int module_fd = -1)
      : path_(std::move(path)), module_fd_(module_fd), view_callbacks_(view_callbacks) {}
#endif

  std::optional<Frame> Dispatch(ServiceChannel& channel) {
    application_thread = true;
    const auto& request = channel.request;
    if (request.slot) InvalidRequest();
    if (request.code == static_cast<std::uint32_t>(Command::Shutdown)) {
      if (request.instance || request.operation || request.synchronous || !request.payload.empty()) InvalidRequest();
      Shutdown();
      return Frame{};
    }
    if (request.code == static_cast<std::uint32_t>(Command::Activate)) {
      if (binding_ || request.instance || request.operation || request.synchronous) InvalidRequest();
      Activate(PluginStartup::Decode(request.payload));
      return Frame{};
    }
    if (request.code == static_cast<std::uint32_t>(Command::Create)) {
      if (!binding_ || request.instance || request.operation || request.synchronous) InvalidRequest();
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
      return Frame{0, id, 0, {}};
    }

    const auto instance = instances_.find(request.instance);
    if (instance == instances_.end()) throw Error(ErrorCode::Closed, "The worker instance is closed");
    if (request.code == static_cast<std::uint32_t>(Command::Close)) {
      if (request.operation || request.synchronous || !request.payload.empty()) InvalidRequest();
      instances_.erase(instance);
      return Frame{0, request.instance, 0, {}};
    }
    if (request.code != static_cast<std::uint32_t>(Command::Invoke) || !request.operation) {
      InvalidRequest();
    }

    // Operation numbers are local to the instance's contract.
    auto& target = instance->second;
    channel.instance = &target;
    channel.view_callbacks = &view_callbacks_;
    if (next_invocation == UINT64_MAX) throw Error(ErrorCode::Busy, "Worker invocation tokens exhausted");
    channel.invocation = ++next_invocation;
    active_channels.emplace(channel.invocation, &channel);
    CheckPluginStatus(target.factory.invoke(target.object.get(), &HostCallbacks, channel.invocation, request.operation,
        reinterpret_cast<const std::uint8_t*>(request.payload.data()), static_cast<std::uint32_t>(request.payload.size()),
        FinishInvoke, &channel));
    return std::nullopt;
  }

private:
  [[noreturn]] static void InvalidRequest() { throw Error(ErrorCode::Protocol, "Invalid worker request"); }

  void Shutdown() {
    if (!binding_) return;
    // Instance destructors and the plugin-wide hook can both borrow the context before the library unloads.
    instances_.clear();
    const auto status = binding_->deactivate(std::exchange(activation_, nullptr));
    binding_ = nullptr;

    CheckPluginStatus(status);
  }

  void Activate(const PluginStartup& startup) {
#if HPK_PLATFORM_IOS
    // The host sends a profile-local key. Only the extension supplies paths in its own container.
    const auto& key = startup.data_directory;
    if (key.size() < 66 || key.size() > 255 || !IsDigest(std::string_view(key).substr(0, 64)) ||
        key[64] != '-' || !IsId(std::string_view(key).substr(65))) {
      throw Error(ErrorCode::Protocol, "Invalid iOS plugin data key");
    }
    auto local = startup;
    local.bundle_directory = PathText(path_);
    local.data_directory = PathText(data_ / key);
    const auto& binding = static_binding_;
    activation_ = ActivatePlugin(binding, local, HPK_WORKER_PROCESS);
#else
    const auto& binding = LoadPluginModule(path_, module_fd_);
    activation_ = ActivatePlugin(binding, startup, HPK_WORKER_PROCESS);
#endif
    binding_ = &binding;
  }

  std::filesystem::path path_;
#if !HPK_PLATFORM_IOS
  int module_fd_ = -1;
#endif
  ViewCallbackChannel& view_callbacks_;
#if HPK_PLATFORM_IOS
  const hpk_plugin_v1& static_binding_;
  std::filesystem::path data_;
#endif
  const hpk_plugin_v1* binding_ = nullptr;
  void* activation_ = nullptr;
  std::unordered_map<std::uint32_t, Instance> instances_;
  std::uint32_t next_instance_ = 1;
};

template<class Read, class Write>
void Exchange(Read& read, Write& write, const TaskScope& tasks, Server& server) {
  for (;;) {
    auto request = ReadFrame(read);
    if (request.kind != FrameKind::Request || !request.call || request.callback) {
      throw Error(ErrorCode::Protocol, "Invalid host request frame");
    }
    auto channel = std::make_shared<ServiceChannel>(std::move(request));
    auto dispatch = [channel, &server] {
      try {
        if (auto reply = server.Dispatch(*channel)) Finish(*channel, std::move(*reply));
      } catch (const Error& error) {
        Finish(*channel, ErrorReply(error));
      } catch (...) {
        Finish(*channel, ErrorReply(Error(ErrorCode::PluginFailed, "Worker dispatch failed")));
      }
    };
    tasks.Post(std::move(dispatch));

    for (;;) {
      auto message = channel->Receive();
#if HPK_PLATFORM_IOS
      try {
#endif
      WriteFrame(write, message.frame);
      if (message.frame.kind == FrameKind::Reply) break;
      const auto reply = ReadFrame(read);
      channel->CompleteCallback();
      CompleteCallback(message, reply);
#if HPK_PLATFORM_IOS
      } catch (...) {
        // A system extension can outlive its connection. Drain the dispatch before retiring its instances.
        while (message.frame.kind != FrameKind::Reply) {
          channel->CompleteCallback();
          const auto status = message.frame.kind == FrameKind::StreamCall
              ? 1u + static_cast<std::uint32_t>(IoErrorCode::Io) : static_cast<std::uint32_t>(ErrorCode::Closed);
          message.complete(message.user, status, {});
          message = channel->Receive();
        }
        throw;
      }
#endif
    }
    if (channel->request.code == static_cast<std::uint32_t>(Command::Shutdown)) return;
  }
}

} // namespace huxerui::pluginkit::detail::worker_server
