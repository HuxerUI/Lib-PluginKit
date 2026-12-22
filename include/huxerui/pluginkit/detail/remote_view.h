#pragma once

/// @file
/// @brief Mounting and worker dispatch used by generated View bindings.

#include <huxerui/huxerui.h>
#include <huxerui/pluginkit/detail/extension.h>
#include <huxerui/remote_render_local.h>

namespace huxerui::pluginkit::detail {

inline constexpr char ExtensionViewEntry[] = "view";

class LocalViewEndpoint final : public ViewEndpoint {
public:
  LocalViewEndpoint(const std::shared_ptr<ExtensionTarget>& target, std::shared_ptr<CallbackScopeGrants> scope_grants = {})
      : target_(target), scope_grants_(std::move(scope_grants)) {}

  Task<Bytes> Call(std::uint32_t slot, ContractInfo contract, std::uint32_t operation, Bytes payload,
                   std::shared_ptr<CallGrants> stream_grants = {}) override {
    const auto target = target_.lock();
    if (!target) throw Error(ErrorCode::Closed, "The plugin view has been released");
    if (slot == 0) {
      co_return co_await target->CallViewService(contract, operation, std::move(payload), std::move(stream_grants));
    }
    if (!scope_grants_ || scope_grants_->stop.stop_requested() || !scope_grants_->grants) {
      throw Error(ErrorCode::ReceiverClosed, "The plugin view receiver is closed");
    }
    auto access = scope_grants_->grants->AcquireReceiver(slot, contract);
    const auto receiver = access.Get<ReceiverRegistration>();
    CallbackScope scope(co_await CurrentTaskExecution{});
    co_return co_await receiver.dispatch(receiver.implementation.get(), operation, std::move(payload));
  }

  Task<IoResult<Bytes>> Stream(std::uint32_t slot, std::uint32_t operation, std::size_t count, Bytes payload) override {
    if (!scope_grants_ || scope_grants_->stop.stop_requested() || !scope_grants_->grants) {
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

inline View BindLocalExtensionView(const std::shared_ptr<ExtensionTarget>& target, View view,
                                   std::shared_ptr<ScopeEndpoint> endpoint = {}) {
  if (!view) return {};
  if (!endpoint) endpoint = std::make_shared<LocalViewEndpoint>(target);
  // Keep the environment inside a Scope so the host can attach layout modifiers to the returned view.
  return Scope([services = ViewServices{std::move(endpoint)}, view = std::move(view)] {
    return ProvideEnvironment(services, view);
  });
}

/// Owns the receiving render session and callback grants for one mounted worker view.
class RemoteExtensionMount final : public MountedExtensionView {
public:
  struct Presentation {
    remote_render::RenderSession session;
    std::string message = "Opening plugin view…";
  };

  RemoteExtensionMount(ResourceConfiguration configuration, const std::shared_ptr<CallGrants>& grants)
      : configuration_(std::move(configuration)), grants_(std::make_shared<ViewCallbackGrants>(grants)) {}

  static void Start(const std::shared_ptr<RemoteExtensionMount>& mount, std::shared_ptr<ExtensionTarget> target,
                    std::uint32_t operation, Bytes arguments) {
    mount->opening_ = UseApplicationTaskScope().Launch(
        Open(mount, std::move(target), operation, std::move(arguments)));
  }

  View Content() const {
    const Presentation& current = presentation_;
    if (!current.message.empty()) return Text(current.message).With(Padding(12.0F));
    return remote_render::RemoteView(current.session, {.pixel_scale = configuration_.display_scale});
  }

  void Close() noexcept override {
    if (std::exchange(closed_, true)) return;
    grants_->Close();
    // Let an active opening RPC drain. Cancelling the command exchange can retire the worker.
    if (!bootstrapping_) opening_.Cancel();
    listener_.reset();
    subscription_ = {};
    session_.Close();
    client_.reset();
  }

  static Task<void> Open(std::shared_ptr<RemoteExtensionMount> mount,
                         std::shared_ptr<ExtensionTarget> target, std::uint32_t operation, Bytes arguments) {
    try {
      if (mount->closed_) co_return;
      target->Check();
#if HPK_PLATFORM_IOS
      auto endpoint = std::make_shared<IOSRenderEndpoint>();
      mount->grants_->render_endpoint = endpoint;
      auto request = std::move(arguments);
#else
      mount->listener_.emplace(remote_render::LocalRenderListener::Create());
      Writer writer;
      writer.Array(2);
      writer.Text(mount->listener_->Address());
      writer.Blob(arguments);
      auto request = std::move(writer).Finish();
#endif
      // The command channel registers the view and tells the worker where to connect for rendering.
      mount->bootstrapping_ = true;
      const auto reply = co_await target->OpenWorkerView(operation, std::move(request), mount->grants_);
      mount->bootstrapping_ = false;
      if (mount->closed_) co_return;
      if (!reply.empty()) throw Error(ErrorCode::Protocol, "The render connection returned unexpected bytes");
#if HPK_PLATFORM_IOS
      auto streams = remote_render::AdoptRenderSocket(endpoint->TakeLocal());
      // Separately signed extensions can always use byte frames without shared-memory access.
      streams.shared_frames.reset();
#else
      // Accept retains its own listener endpoint during the transfer.
      auto streams = co_await mount->listener_->Accept();
      if (mount->closed_) co_return;
      mount->listener_.reset();
#endif
      mount->client_.emplace(remote_render::RenderClient::Connect(std::move(streams)));
      remote_render::RenderOptions options;
      options.viewport.pixel_scale = mount->configuration_.display_scale;
      options.resource_configuration = mount->configuration_;
      mount->session_ = mount->client_->OpenSession(ExtensionViewEntry, std::move(options));
      mount->subscription_ = mount->session_.Subscribe({
          .error = [weak = std::weak_ptr(mount)](auto error) {
            if (const auto active = weak.lock(); active && !active->closed_) {
              active->presentation_ = Presentation{active->session_, std::move(error.message)};
            }
          },
          .closed = [weak = std::weak_ptr(mount)] {
            if (const auto active = weak.lock(); active && !active->closed_) {
              active->grants_->Close();
              active->presentation_ = Presentation{{}, "Plugin view disconnected"};
            }
          },
      });
      mount->presentation_ = Presentation{mount->session_, {}};
    } catch (const std::exception& error) {
      mount->bootstrapping_ = false;
      mount->listener_.reset();
      mount->grants_->Close();
      if (!mount->closed_) mount->presentation_ = Presentation{{}, error.what()};
    }
  }

private:
  State<Presentation> presentation_{Presentation{}};
  ResourceConfiguration configuration_;
  std::shared_ptr<ViewCallbackGrants> grants_;
  TaskHandle opening_;
  std::optional<remote_render::LocalRenderListener> listener_;
  std::optional<remote_render::RenderClient> client_;
  remote_render::RenderSession session_;
  remote_render::RenderSubscription subscription_;
  bool bootstrapping_ = false;
  bool closed_ = false;
};

inline View MakeRemoteExtensionView(std::shared_ptr<ExtensionTarget> target, std::uint32_t operation, Bytes arguments,
                                   std::shared_ptr<CallGrants> grants = {},
                                   std::vector<std::shared_ptr<void>> receivers = {}) {
  return Scope([target = std::move(target), operation, arguments = std::move(arguments), grants = std::move(grants),
                receivers = std::move(receivers)] {
    const auto mounted = UseState(std::shared_ptr<RemoteExtensionMount>{});
    const auto configuration = UseService<Resources>()->Configuration();
    Lifecycle([=] {
      auto mount = std::make_shared<RemoteExtensionMount>(configuration, grants);
      target->MountView(mount);
      mounted = mount;
      RemoteExtensionMount::Start(mount, target, operation, arguments);
      return [mounted, mount] {
        mount->Close();
        mounted = std::shared_ptr<RemoteExtensionMount>{};
      };
    }, target, operation, arguments, receivers, configuration);
    const std::shared_ptr<RemoteExtensionMount>& active = mounted;
    return active ? active->Content() : View(Text("Opening plugin view…"));
  });
}

/// Keeps the worker's offscreen tree alive until the extension instance retires it.
struct WorkerViewConnection {
  bool open = true;
  std::optional<remote_render::RenderServer> server;

  ~WorkerViewConnection() { if (server) server->Close(); }

  static void HPK_CALL Release(void* connection) { delete static_cast<WorkerViewConnection*>(connection); }

  static std::int32_t HPK_CALL IsOpen(const void* connection) {
    return static_cast<const WorkerViewConnection*>(connection)->open;
  }
};

class WorkerViewEndpoint final : public ViewEndpoint {
public:
  Task<Bytes> Call(std::uint32_t slot, ContractInfo contract, std::uint32_t operation, Bytes payload,
                   std::shared_ptr<CallGrants> stream_grants = {}) override {
    const auto endpoint = HostEndpoint::Mounted(invocation, slot);
    co_return co_await AwaitCallback<Bytes>([&](CallbackCompletion<Bytes> complete) {
      endpoint.Start(contract, operation, payload, {}, std::move(complete),
                     stream_grants ? DispatchPluginStream : nullptr, stream_grants.get());
      return std::function<void()>{};
    });
  }

  Task<IoResult<Bytes>> Stream(std::uint32_t slot, std::uint32_t operation, std::size_t count, Bytes payload) override {
    return WorkerStreams::StreamFromView(invocation, slot, operation, count, std::move(payload));
  }

  HostInvocation invocation;
};

using RemoteViewFactory = std::function<View(std::shared_ptr<ViewEndpoint>)>;

#if HPK_PLATFORM_IOS
int TakeIOSRenderSocket(std::string_view address);
#endif

inline Task<void> AttachRemoteExtensionView(HostInvocation invocation, std::string address, RemoteViewFactory factory) {
#if HPK_PLATFORM_IOS
  auto streams = remote_render::AdoptRenderSocket(TakeIOSRenderSocket(address));
  streams.shared_frames.reset();
#else
  auto streams = co_await remote_render::ConnectLocalRender(std::move(address));
#endif
  auto connection = std::make_unique<WorkerViewConnection>();
  auto endpoint = std::make_shared<WorkerViewEndpoint>();
  connection->server.emplace(remote_render::RenderServer::Attach(UseApplication(),
      [factory = std::move(factory), endpoint](std::string_view entry) -> ViewFactory {
        if (entry != ExtensionViewEntry) return {};
        return [factory, endpoint] {
          // Compose the plugin factory under its own callback environment after the render session opens.
          return ProvideEnvironment(ViewServices{endpoint}, Scope([factory, endpoint] { return factory(endpoint); }));
        };
      }, std::move(streams), [open = &connection->open] { *open = false; }));
  endpoint->invocation.host = invocation.host;
  const auto status = invocation.host->retain_scope(invocation.id, invocation.scope_id, connection.get(),
      WorkerViewConnection::Release, WorkerViewConnection::IsOpen, &endpoint->invocation.id);
  if (status) throw Error(static_cast<ErrorCode>(status), "The worker could not retain the plugin view");
  (void)connection.release();
  co_return;
}

} // namespace huxerui::pluginkit::detail
