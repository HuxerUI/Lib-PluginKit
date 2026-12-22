#include "ios_transport.h"

#include "worker_process.h"

namespace huxerui::pluginkit::detail {

Worker::Worker(std::string_view system_extension, std::vector<RegisteredService> services, TaskScope callbacks,
               PluginStartup startup, std::shared_ptr<PluginRun> run, Deadline deadline, std::stop_token stop)
    : services_(std::move(services)), callbacks_(std::move(callbacks)), startup_(std::move(startup)),
      run_(std::move(run)), ios_session_(std::make_unique<IOSSession>(system_extension)) {
  const auto release = ios_session_->Open(deadline, stop);
  if (release.digest != startup_.identity.digest) {
    throw Error(ErrorCode::PackageChanged, "Inspect and approve the current iOS extension release before calling it");
  }
  StartMux();
  const auto disconnected = ios_session_->Disconnection();
  interruption_watch_ = std::jthread([this, disconnected](std::stop_token stop) {
    std::mutex mutex;
    std::condition_variable_any ready;
    std::stop_callback interrupt(disconnected, [&] {
      std::lock_guard notify_lock(mutex);
      ready.notify_all();
    });
    std::unique_lock lock(mutex);
    if (ready.wait(lock, stop, [&] { return disconnected.stop_requested(); })) {
      run_->Disconnected();
      Stop();
    }
  });
}

Worker::~Worker() {
  Stop();
  if (transport_) transport_->Join();
  interruption_watch_.request_stop();
  if (interruption_watch_.joinable()) interruption_watch_.join();
}

std::optional<std::uint32_t> Worker::Pid() const noexcept { return std::nullopt; }

bool Worker::Connected() const noexcept {
  return active_ && !ios_session_->Disconnection().stop_requested();
}

void Worker::Stop() noexcept {
  {
    std::lock_guard lock(stop_);
    {
      std::lock_guard queue_lock(state_mutex_);
      if (!active_.exchange(false)) return;
    }
    ios_session_->Close();
  }
  slots_ready_.notify_all();
  generation_stop_.request_stop();
  callback_stop_.request_stop();
  if (transport_) transport_->Close();
  const Error closed(shutting_down_ ? ErrorCode::Closed : ErrorCode::WorkerExited,
                     shutting_down_ ? "The plugin generation is closed" : "The plugin worker exited");
  RevokeScopes(closed);
  FailAllRequests(closed);
  run_->WorkerExited(std::nullopt, std::nullopt);
}

void Worker::WaitForExit(std::chrono::milliseconds) {
  // The host owns only the session. The system controls the process lifetime.
  std::lock_guard lock(stop_);
  if (active_) throw Error(ErrorCode::DeadlineExceeded, "The iOS plugin session is still open");
}

std::uint64_t Worker::OpenRenderEndpoint(int peer, Deadline deadline, std::stop_token stop) {
  return ios_session_->OpenView(peer, deadline, stop);
}

void Worker::CloseRenderEndpoint(std::uint64_t token) noexcept { ios_session_->CloseView(token); }

MuxTransport::ReadFn Worker::MakeReader() {
  const int fd = ios_session_->Channels().command.get();
  return [fd](std::span<std::byte> bytes) { SocketStream(fd).Read(bytes); };
}

MuxTransport::WriteFn Worker::MakeWriter() {
  const int fd = ios_session_->Channels().command.get();
  return [fd](std::span<const std::byte> bytes) { SocketStream(fd).Write(bytes); };
}

MuxTransport::InterruptFn Worker::MakeInterrupter() {
  const int fd = ios_session_->Channels().command.get();
  return [fd](std::thread::native_handle_type, bool) { ::shutdown(fd, SHUT_RDWR); };
}

void Worker::CloseTransportHandles() noexcept {
  if (ios_session_) {
    if (const int fd = ios_session_->CommandSocket(); fd >= 0) ::shutdown(fd, SHUT_RDWR);
  }
}

} // namespace huxerui::pluginkit::detail
