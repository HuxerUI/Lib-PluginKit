#include "ios_transport.h"

#include "stream_io.h"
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
  interruption_watch_.request_stop();
  if (interruption_watch_.joinable()) interruption_watch_.join();
  if (view_callback_reader_.joinable()) view_callback_reader_.join();
}

std::optional<std::uint32_t> Worker::Pid() const noexcept { return std::nullopt; }

bool Worker::Connected() const noexcept {
  return active_ && !ios_session_->Disconnection().stop_requested();
}

void Worker::Stop() noexcept {
  std::lock_guard lock(stop_);
  {
    std::lock_guard queue_lock(requests_);
    if (!active_.exchange(false)) return;
  }
  request_ready_.notify_all();
  generation_stop_.request_stop();
  callback_stop_.request_stop();
  RevokeViewCallbacks();
  ios_session_->Close();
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

Frame Worker::ReadViewCallback() {
  const SocketStream stream(ios_session_->Channels().callbacks.get());
  return ReadFrame([&](std::span<std::byte> bytes) { stream.Read(bytes); });
}

void Worker::WriteViewCallbackReply(const Frame& frame) {
  const SocketStream stream(ios_session_->Channels().callbacks.get());
  WriteFrame([&](std::span<const std::byte> bytes) { stream.Write(bytes); }, frame);
}

void Worker::CloseViewCallbackChannel() noexcept {
  ::shutdown(ios_session_->Channels().callbacks.get(), SHUT_RDWR);
}

Frame Worker::Exchange(const Frame& request, Deadline deadline, std::stop_token stop,
                       const std::shared_ptr<CallGrants>& grants) {
  const SocketStream stream(ios_session_->Channels().command.get(), deadline);
  StreamIo stream_io;
  return ExchangeFrames(request, deadline, stop, grants, request.synchronous ? &stream_io : nullptr,
                        [&stream](const Frame& outgoing) {
    WriteFrame([&stream](std::span<const std::byte> bytes) { stream.Write(bytes); }, outgoing);
    return ReadFrame([&stream](std::span<std::byte> bytes) { stream.Read(bytes); });
  });
}

} // namespace huxerui::pluginkit::detail
