#pragma once

#include "extension.h"
#include "platform_files.h"
#include "plugin_events.h"

#include <huxerui/pluginkit.h>

#include <atomic>
#include <condition_variable>
#include <map>
#include <mutex>
#include <thread>

namespace huxerui::pluginkit::detail {

class StreamIo;
#if HPK_PLATFORM_IOS
class IOSSession;
#endif

class Worker : public std::enable_shared_from_this<Worker> {
public:
#if HPK_PLATFORM_IOS
  Worker(std::string_view system_extension, std::vector<RegisteredService> services, TaskScope callbacks,
         PluginStartup startup, std::shared_ptr<PluginRun> run, Deadline start_deadline, std::stop_token stop);
  std::uint64_t OpenRenderEndpoint(int peer, Deadline deadline, std::stop_token stop);
  void CloseRenderEndpoint(std::uint64_t token) noexcept;
#else
  Worker(const std::filesystem::path& executable, const std::filesystem::path& module_path,
         const Handle& verified_module, std::vector<RegisteredService> services, TaskScope callbacks,
         PluginStartup startup, std::shared_ptr<PluginRun> run, Deadline start_deadline);
#endif
  ~Worker();

  std::optional<std::uint32_t> Pid() const noexcept;
  bool Connected() const noexcept;
  bool Available() const noexcept { return active_ && !shutting_down_; }
  void Activate(Deadline deadline, std::stop_token stop, bool started, bool wait_for_slot = true);
  Frame Request(Frame request, std::chrono::milliseconds timeout, std::stop_token stop = {},
                bool wait_for_slot = true, std::shared_ptr<CallGrants> grants = {});

  /// Registers one mount on the package's shared view callback channel and returns its scope ID.
  std::uint32_t RegisterViewCallbacks(std::uint32_t instance, const std::shared_ptr<ViewCallbackGrants>& view_grants);
  void ValidateFactories(std::stop_token stop);
  void Shutdown(std::chrono::milliseconds timeout = DefaultTimeout) noexcept;
  /// Waits for retirement after shutdown. Android closes this package's channel while neighbors can keep the process.
  void WaitForExit(std::chrono::milliseconds timeout = DefaultTimeout);
  void BeginShutdown(PluginStopReason reason = PluginStopReason::Shutdown) noexcept;
  void Stop() noexcept;
  void Abort(const Error& error) noexcept;

private:
  struct ViewCallbackEntry {
    std::uint32_t instance;
    std::weak_ptr<ViewCallbackGrants> scope;
  };
  Frame Request(Frame request, Deadline deadline, std::stop_token stop, bool wait_for_slot,
                std::shared_ptr<CallGrants> grants, bool started = false);
  Frame Exchange(const Frame& request, Deadline deadline, std::stop_token stop,
                 const std::shared_ptr<CallGrants>& grants);
  Frame DispatchCallback(Frame request, Deadline deadline, std::stop_token stop,
                         const std::shared_ptr<CallGrants>& grants,
                         StreamIo* sync_io);
  Frame DispatchService(const Frame& request, Deadline deadline, std::stop_token stop,
                        CallGrants* grants);
  Frame DispatchStream(Frame request, Deadline deadline, std::stop_token stop,
                       const std::shared_ptr<CallGrants>& grants, StreamIo* sync_io);
  Frame ReadViewCallback();
  void WriteViewCallbackReply(const Frame& frame);
  void CloseViewCallbackChannel() noexcept;
  void ServeViewCallbacks() noexcept;
  void RevokeViewCallbacks() noexcept;

  template<class Transact>
  Frame ExchangeFrames(const Frame& request, Deadline deadline, std::stop_token stop,
                       const std::shared_ptr<CallGrants>& grants,
                       StreamIo* sync_io, Transact transact) {
    auto frame = transact(request);
    std::uint32_t callback = 0;
    for (;;) {
      CheckExchange(deadline, stop);
      if (frame.kind == FrameKind::Reply) return frame;
      if ((frame.kind != FrameKind::ServiceCall && frame.kind != FrameKind::StreamCall) ||
          request.code != static_cast<std::uint32_t>(Command::Invoke) ||
          frame.call != request.call || !frame.callback || frame.callback != ++callback ||
          frame.instance != request.instance || !frame.operation || frame.code || frame.synchronous) {
        throw Error(ErrorCode::Protocol, "Invalid worker callback request");
      }
      if (!active_) throw Error(ErrorCode::Closed, "The plugin generation is closed");
      bool closing = false;
#if defined(__ANDROID__)
      closing = invocation_cancel_.stop_requested() || callback_stop_.stop_requested();
#endif
      if (frame.kind == FrameKind::StreamCall && !closing && (!grants || !grants->Has(frame.slot))) {
        throw Error(ErrorCode::Protocol, "The invocation did not authorize this stream");
      }
      const auto reply = DispatchCallback(std::move(frame), deadline, stop, grants, sync_io);
      CheckExchange(deadline, stop);
      if (!active_) throw Error(ErrorCode::Closed, "The plugin generation is closed");
      frame = transact(reply);
    }
  }

  static void CheckExchange(Deadline deadline, std::stop_token stop);
  static Frame RejectSynchronousCallback(const Frame& frame);
  void ObserveRequestFailure(bool activate, const Error& error) noexcept;

  const std::vector<RegisteredService> services_;
  const TaskScope callbacks_;
  const PluginStartup startup_;
  const std::shared_ptr<PluginRun> run_;
  bool activated_ = false;
  std::uint32_t next_call_ = 0;
  std::atomic_bool active_{true};
  std::mutex requests_;
  std::condition_variable_any request_ready_;
  bool request_active_ = false;
  bool request_maintenance_ = false;
  std::atomic_bool shutting_down_{false};
  std::once_flag shutdown_;
  std::mutex stop_;
  std::stop_source generation_stop_;
  std::stop_source callback_stop_;
  std::stop_source exited_stop_;
  std::mutex view_callbacks_mutex_;
  std::map<std::uint32_t, ViewCallbackEntry> view_callbacks_;
  std::thread view_callback_reader_;
  std::uint32_t next_view_callback_id_ = 0;
  bool view_callbacks_closed_ = false;

#if HPK_PLATFORM_IOS
  std::unique_ptr<IOSSession> ios_session_;
  std::jthread interruption_watch_;
#elif defined(__ANDROID__)
  Handle socket_;
  Handle view_callback_socket_;
  std::atomic<pid_t> pid_{0};
  std::condition_variable exited_;
  std::thread reaper_;
  std::int64_t session_ = 0;
  std::atomic_bool graceful_shutdown_{false};
  std::stop_source invocation_cancel_;
#elif defined(_WIN32)
  void ObserveProcessExit() noexcept;

  Handle process_;
  Handle to_worker_;
  Handle from_worker_;
  Handle view_callback_output_;
  Handle view_callback_input_;
  Handle job_;
  std::jthread exit_watch_;
  std::uint32_t pid_ = 0;
#else
  void StartReaper(pid_t child);
  void Reap(pid_t child) noexcept;

  Handle socket_;
  Handle view_callback_socket_;
  std::atomic<pid_t> pid_{0};
  std::condition_variable exited_;
  std::thread reaper_;
#endif
};

void RejectServiceReentry();
void RejectServiceReentry(const TaskExecution& execution);

} // namespace huxerui::pluginkit::detail
