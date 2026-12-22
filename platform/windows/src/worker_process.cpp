#include "worker_process.h"

#include <array>
#include <thread>

namespace huxerui::pluginkit::detail {
namespace {

struct Pipe {
  Handle read;
  Handle write;
};

Pipe CreateWorkerPipe(bool child_reads) {
  SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
  HANDLE read = nullptr;
  HANDLE write = nullptr;
  if (!CreatePipe(&read, &write, &security, 0)) WindowsError(ErrorCode::Io, "Cannot create worker pipe");
  Pipe pipe{Handle(read), Handle(write)};
  if (!SetHandleInformation(child_reads ? write : read, HANDLE_FLAG_INHERIT, 0)) {
    WindowsError(ErrorCode::Io, "Cannot restrict worker pipe inheritance");
  }
  return pipe;
}

class HandleList {
public:
  explicit HandleList(std::span<HANDLE> handles) {
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    if (!size) WindowsError(ErrorCode::Io, "Cannot size worker handle list");
    storage_ = std::make_unique<std::byte[]>(size);
    auto* list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage_.get());
    if (!InitializeProcThreadAttributeList(list, 1, 0, &size)) {
      WindowsError(ErrorCode::Io, "Cannot initialize worker handle list");
    }
    list_.reset(list);
    if (!UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles.data(), handles.size_bytes(),
                                   nullptr, nullptr)) {
      WindowsError(ErrorCode::Io, "Cannot set worker handle list");
    }
  }

  LPPROC_THREAD_ATTRIBUTE_LIST Get() const noexcept { return list_.get(); }

private:
  struct DeleteList {
    void operator()(LPPROC_THREAD_ATTRIBUTE_LIST list) const noexcept { DeleteProcThreadAttributeList(list); }
  };
  std::unique_ptr<std::byte[]> storage_;
  std::unique_ptr<std::remove_pointer_t<LPPROC_THREAD_ATTRIBUTE_LIST>, DeleteList> list_;
};

} // namespace

Worker::Worker(const std::filesystem::path& executable, const std::filesystem::path& module, const Handle&,
               std::vector<RegisteredService> services, TaskScope callbacks, PluginStartup plugin,
               std::shared_ptr<PluginRun> run, [[maybe_unused]] Deadline start_deadline)
    : services_(std::move(services)), callbacks_(std::move(callbacks)), startup_(std::move(plugin)),
      run_(std::move(run)) {
  auto request = CreateWorkerPipe(true);
  auto response = CreateWorkerPipe(false);
  std::array handles{request.read.get(), response.write.get()};
  HandleList inherit(handles);
  STARTUPINFOEXW startup{};
  startup.StartupInfo.cb = sizeof(startup);
  startup.lpAttributeList = inherit.Get();

  Handle job(CreateJobObjectW(nullptr, nullptr));
  if (!job) WindowsError(ErrorCode::Io, "Cannot create worker job");
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
  limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
  if (!SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
    WindowsError(ErrorCode::Io, "Cannot configure worker job");
  }

  std::wstring command = L"\"" + executable.native() + L"\" " +
      std::to_wstring(reinterpret_cast<std::uintptr_t>(handles[0])) + L" " +
      std::to_wstring(reinterpret_cast<std::uintptr_t>(handles[1])) + L" \"" + module.native() + L"\"";
  PROCESS_INFORMATION created{};
  const auto working_directory = executable.parent_path();
  // Attach the suspended worker to the kill-on-close job before it can load the plugin.
  if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, TRUE,
                      CREATE_NO_WINDOW | CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT, nullptr,
                      working_directory.c_str(), &startup.StartupInfo, &created)) {
    WindowsError(ErrorCode::Io, "Cannot start hpk-worker");
  }
  Handle process(created.hProcess);
  Handle thread(created.hThread);
  if (!AssignProcessToJobObject(job.get(), process.get())) {
    const auto error = GetLastError();
    TerminateProcess(process.get(), 1);
    WindowsError(ErrorCode::Io, "Cannot attach hpk-worker to its job", error);
  }
  if (ResumeThread(thread.get()) == DWORD(-1)) WindowsError(ErrorCode::Io, "Cannot resume hpk-worker");

  pid_ = created.dwProcessId;
  run_->SetPid(pid_);
  job_ = std::move(job);
  process_ = std::move(process);
  to_worker_ = std::move(request.write);
  from_worker_ = std::move(response.read);
  StartMux();
  // A worker can exit while the host is servicing a callback.
  exit_watch_ = std::jthread([this] {
    if (WaitForSingleObject(process_.get(), INFINITE) == WAIT_OBJECT_0) ObserveProcessExit();
  });
}

Worker::~Worker() {
  Stop();
  if (transport_) transport_->Join();
  if (exit_watch_.joinable()) exit_watch_.join();
}

std::optional<std::uint32_t> Worker::Pid() const noexcept {
  if (!active_ || WaitForSingleObject(process_.get(), 0) != WAIT_TIMEOUT) return std::nullopt;
  return pid_;
}

void Worker::Stop() noexcept {
  {
    std::lock_guard lock(stop_);
    {
      std::lock_guard queue_lock(state_mutex_);
      if (!active_.exchange(false)) return;
    }
    job_.reset();
  }
  slots_ready_.notify_all();
  generation_stop_.request_stop();
  callback_stop_.request_stop();
  if (transport_) transport_->Close();
  const Error closed(shutting_down_ ? ErrorCode::Closed : ErrorCode::WorkerExited,
                     shutting_down_ ? "The plugin generation is closed" : "The plugin worker exited");
  RevokeScopes(closed);
  FailAllRequests(closed);
}

void Worker::WaitForExit(std::chrono::milliseconds timeout) {
  const auto result = WaitForSingleObject(process_.get(), static_cast<DWORD>(timeout.count()));
  if (result == WAIT_TIMEOUT) throw Error(ErrorCode::DeadlineExceeded, "The retired plugin worker has not exited");
  if (result != WAIT_OBJECT_0) WindowsError(ErrorCode::Io, "Cannot wait for the retired plugin worker");
  ObserveProcessExit();
}

void Worker::ObserveProcessExit() noexcept {
  DWORD code;
  std::optional<std::uint32_t> exit_code;
  if (GetExitCodeProcess(process_.get(), &code)) exit_code = static_cast<std::uint32_t>(code);
  exited_stop_.request_stop();
  run_->WorkerExited(exit_code);
}

MuxTransport::ReadFn Worker::MakeReader() {
  const HANDLE pipe = from_worker_.get();
  return [pipe](std::span<std::byte> bytes) {
    ReadAll(pipe, bytes, ErrorCode::WorkerExited, "Cannot read worker frame");
  };
}

MuxTransport::WriteFn Worker::MakeWriter() {
  const HANDLE pipe = to_worker_.get();
  return [pipe](std::span<const std::byte> bytes) {
    WriteAll(pipe, bytes, ErrorCode::WorkerExited, "Cannot write worker frame");
  };
}

MuxTransport::InterruptFn Worker::MakeInterrupter() {
  return [](std::thread::native_handle_type handle, bool) { CancelSynchronousIo(handle); };
}

void Worker::CloseTransportHandles() noexcept {}

} // namespace huxerui::pluginkit::detail
