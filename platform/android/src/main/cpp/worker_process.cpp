#include "worker_process.h"
#include "android_bridge.h"
#include "posix_socket.h"
#include <algorithm>

namespace huxerui::pluginkit::detail {

Worker::Worker(const std::filesystem::path&, const std::filesystem::path& module, const Handle& verified,
               std::vector<RegisteredService> services, TaskScope callbacks, PluginStartup startup,
               std::shared_ptr<PluginRun> run, Deadline start_deadline)
    : services_(std::move(services)), callbacks_(std::move(callbacks)), startup_(std::move(startup)), run_(std::move(run)) {
  const auto session = OpenAndroidSession(PathText(module), verified.get(),
      std::min(DefaultTimeout, std::chrono::duration_cast<std::chrono::milliseconds>(start_deadline - std::chrono::steady_clock::now())));
  socket_.reset(session.socket);
  pid_ = static_cast<pid_t>(session.pid);
  session_ = session.id;
  run_->SetPid(session.pid);
  try {
    StartMux();
    reaper_ = std::thread([this] {
      pollfd endpoint{socket_.get(), POLLRDHUP, 0};
      int result;
      do { result = ::poll(&endpoint, 1, -1); } while (result < 0 && errno == EINTR);
      std::lock_guard lock(stop_);
      pid_ = 0;
      exited_stop_.request_stop();
      CloseTransportHandles();
      run_->WorkerExited({}, {});
      exited_.notify_all();
    });
  } catch (...) {
    Stop();
    if (transport_) transport_->Join();
    throw;
  }
}

Worker::~Worker() {
  Stop();
  if (transport_) transport_->Join();
  if (reaper_.joinable()) reaper_.join();
}

std::optional<std::uint32_t> Worker::Pid() const noexcept {
  const auto pid = pid_.load();
  if (!active_ || !pid) return std::nullopt;
  return static_cast<std::uint32_t>(pid);
}

void Worker::Stop() noexcept {
  std::int64_t session = 0;
  bool graceful = false;
  {
    std::lock_guard lock(stop_);
    {
      std::lock_guard queue(state_mutex_);
      if (!active_.exchange(false)) return;
    }
    session = session_;
    graceful = graceful_shutdown_.load();
    CloseTransportHandles();
  }
  slots_ready_.notify_all();
  generation_stop_.request_stop();
  callback_stop_.request_stop();
  CloseAndroidSession(session, graceful);
  if (transport_) transport_->Close();
  const Error closed(shutting_down_ ? ErrorCode::Closed : ErrorCode::WorkerExited,
                     shutting_down_ ? "The plugin generation is closed" : "The plugin worker exited");
  RevokeScopes(closed);
  FailAllRequests(closed);
}

void Worker::WaitForExit(std::chrono::milliseconds timeout) {
  // Android retirement waits for this package's channel; other packages can keep the process alive.
  std::unique_lock lock(stop_);
  if (!exited_.wait_for(lock, timeout, [this] { return pid_ == 0; })) {
    throw Error(ErrorCode::DeadlineExceeded, "The retired Android package channel has not closed");
  }
}

MuxTransport::ReadFn Worker::MakeReader() {
  const int fd = socket_.get();
  return [fd](std::span<std::byte> bytes) { SocketStream(fd).Read(bytes); };
}

MuxTransport::WriteFn Worker::MakeWriter() {
  const int fd = socket_.get();
  return [fd](std::span<const std::byte> bytes) { SocketStream(fd).Write(bytes); };
}

MuxTransport::InterruptFn Worker::MakeInterrupter() {
  const int fd = socket_.get();
  return [fd](std::thread::native_handle_type, bool) { ::shutdown(fd, SHUT_RDWR); };
}

void Worker::CloseTransportHandles() noexcept {
  if (socket_) ::shutdown(socket_.get(), SHUT_RDWR);
}

} // namespace huxerui::pluginkit::detail
