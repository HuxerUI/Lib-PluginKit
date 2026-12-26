#pragma once

#include "extension.h"
#include "mux_transport.h"
#include "platform_files.h"
#include "plugin_events.h"

#include <huxerui/pluginkit.h>

#include <atomic>
#include <condition_variable>
#include <map>
#include <memory>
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

  // A pipe can disconnect before the process monitor observes exit. Never advertise that session as active.
  std::optional<std::uint32_t> ConnectedPid() const noexcept {
    return transport_->Closed() ? std::nullopt : Pid();
  }
  bool Connected() const noexcept;
  bool Available() const noexcept { return active_ && !shutting_down_; }
  void Activate(Deadline deadline, std::stop_token stop, bool started, bool wait_for_slot = true);
  Frame Request(Frame request, std::chrono::milliseconds timeout, std::stop_token stop = {},
                bool wait_for_slot = true, std::shared_ptr<CallGrants> grants = {});

  /// Registers one retained scope (View mount or headless Subscription) and returns its scope ID.
  std::uint32_t RegisterScope(std::uint32_t instance, const std::shared_ptr<CallbackScopeGrants>& scope_grants);
  void UnregisterScope(std::uint32_t scope_id, std::optional<Error> reason = std::nullopt) noexcept;
  std::uint32_t StartHostStream(std::uint32_t service_callback, std::uint32_t slot, std::uint32_t operation,
                                std::uint32_t count, hpk_buffer_v1 payload, hpk_complete_v1 complete, void* user) noexcept;
  void ValidateFactories(std::stop_token stop);
  void Shutdown(std::chrono::milliseconds timeout = DefaultTimeout) noexcept;
  /// Waits for retirement after shutdown. Android closes this package's channel while neighbors can keep the process.
  void WaitForExit(std::chrono::milliseconds timeout = DefaultTimeout);
  void BeginShutdown(PluginStopReason reason = PluginStopReason::Shutdown) noexcept;
  void Stop() noexcept;
  void Abort(const Error& error) noexcept;

private:
  struct PendingRequest {
    std::uint32_t call = 0;
    std::uint32_t command = 0;
    std::uint32_t instance = 0;
    bool synchronous = false;
    bool allow_callbacks = false;
    bool activate = false;
    Deadline deadline;
    std::shared_ptr<CallGrants> grants;
    std::stop_source cancel_stop;
    std::unique_ptr<StreamIo> sync_io;
    std::mutex mutex;
    std::condition_variable_any ready;
    std::optional<Frame> reply;
    std::exception_ptr error;
    bool cancelled = false;
    bool done = false;
  };

  struct ScopeEntry {
    std::uint32_t instance;
    std::weak_ptr<CallbackScopeGrants> scope;
  };

  struct HostStreamOp {
    std::uint32_t service_callback = 0;
    std::uint32_t slot = 0;
    std::uint32_t operation = 0;
    std::uint32_t read_limit = 0;
    hpk_complete_v1 complete = nullptr;
    void* user = nullptr;
  };

  std::optional<std::uint32_t> Pid() const noexcept;
  void StartMux();
  MuxTransport::ReadFn MakeReader();
  MuxTransport::WriteFn MakeWriter();
  MuxTransport::InterruptFn MakeInterrupter();
  void CloseTransportHandles() noexcept;

  Frame Request(Frame request, Deadline deadline, std::stop_token stop, bool wait_for_slot,
                std::shared_ptr<CallGrants> grants, bool started = false);
  void OnFrame(Frame frame);
  void OnTransportClosed(std::optional<Error> error) noexcept;
  void HandleReply(Frame frame);
  void HandleScopeClosed(Frame frame);
  void HandleHostStreamReply(Frame frame);
  void HandleIncomingCallback(Frame frame);
  void DispatchAsyncCallback(Frame frame, Deadline deadline, std::stop_token cancel_token,
                             std::shared_ptr<CallGrants> grants);
  void DispatchSyncStream(Frame frame, const std::shared_ptr<PendingRequest>& request);
  void FailHostStreams(std::optional<std::uint32_t> service_callback = std::nullopt) noexcept;
  void ScheduleCancelGrace(std::shared_ptr<PendingRequest> request, ErrorCode cause) noexcept;
  void SendFrame(Frame frame, bool high_priority = true) noexcept;
  void RevokeScopes(std::optional<Error> reason = std::nullopt) noexcept;
  void FailAllRequests(const Error& error) noexcept;
  void ObserveRequestFailure(bool activate, const Error& error) noexcept;
  static void CheckExchange(Deadline deadline, std::stop_token stop);

  const std::vector<RegisteredService> services_;
  const TaskScope callbacks_;
  const PluginStartup startup_;
  const std::shared_ptr<PluginRun> run_;

  std::mutex activate_mutex_;
  bool activated_ = false;

  std::atomic_bool active_{true};
  std::atomic_bool shutting_down_{false};
  std::once_flag shutdown_;

  std::mutex state_mutex_;
  std::condition_variable_any slots_ready_;
  std::map<std::uint32_t, std::shared_ptr<PendingRequest>> pending_requests_;
  std::uint32_t next_call_ = 0;

  std::mutex scopes_mutex_;
  std::map<std::uint32_t, ScopeEntry> scopes_;
  std::uint32_t next_scope_id_ = 0;
  bool scopes_closed_ = false;

  std::mutex host_streams_mutex_;
  std::map<std::uint32_t, HostStreamOp> host_streams_;
  std::uint32_t next_host_stream_id_ = 0;
  bool host_streams_closed_ = false;

  std::mutex stop_;
  std::stop_source generation_stop_;
  std::stop_source callback_stop_;
  std::stop_source exited_stop_;

  std::unique_ptr<MuxTransport> transport_;

#if HPK_PLATFORM_IOS
  std::unique_ptr<IOSSession> ios_session_;
  std::jthread interruption_watch_;
#elif defined(__ANDROID__)
  Handle socket_;
  std::atomic<pid_t> pid_{0};
  std::condition_variable exited_;
  std::thread reaper_;
  std::int64_t session_ = 0;
  std::atomic_bool graceful_shutdown_{false};
#elif defined(_WIN32)
  void ObserveProcessExit() noexcept;

  Handle process_;
  Handle to_worker_;
  Handle from_worker_;
  Handle job_;
  std::jthread exit_watch_;
  std::uint32_t pid_ = 0;
#else
  void StartReaper(pid_t child);
  void Reap(pid_t child) noexcept;

  Handle socket_;
  std::atomic<pid_t> pid_{0};
  std::condition_variable exited_;
  std::thread reaper_;
#endif
};

void RejectServiceReentry();
void RejectServiceReentry(const TaskExecution& execution);

} // namespace huxerui::pluginkit::detail
