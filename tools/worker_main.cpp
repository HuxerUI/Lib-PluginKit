#include "worker_server.h"
#include "windowless_runtime.h"

#include <huxerui/pluginkit/contract.h>

#if !defined(_WIN32)
#include "posix_socket.h"

#include <signal.h>
#include <thread>
#endif
#if defined(__APPLE__)
#include "worker_watch.h"
#endif

#include <exception>

namespace huxerui::pluginkit::detail {
namespace {

using namespace worker_server;

Task<void> StartSession(std::filesystem::path module, MuxTransport::ReadFn read, MuxTransport::WriteFn write,
                        MuxTransport::InterruptFn interrupt, WindowlessRuntime& runtime,
                        std::unique_ptr<Session>& session, std::thread& waiter) {
  auto tasks = UseApplicationTaskScope();
  try {
    session = std::make_unique<Session>(std::move(module), tasks, std::move(read), std::move(write),
                                        std::move(interrupt));
    waiter = std::thread([&session, &runtime, tasks] {
      try {
        session->Wait();
        const bool clean = session->CleanShutdown();
        if (!clean) std::_Exit(0);
        tasks.Post([&runtime] { runtime.RequestShutdown(); });
      } catch (...) {
        std::_Exit(1);
      }
    });
  } catch (...) {
    std::_Exit(1);
  }
  co_return;
}

void Run(std::filesystem::path module, MuxTransport::ReadFn read, MuxTransport::WriteFn write,
         MuxTransport::InterruptFn interrupt) {
  const Application application(WindowlessRoot, {.show_debug_overlay = false});
  WindowlessRuntime runtime;
  std::unique_ptr<Session> session;
  std::thread waiter;
  runtime.Run(application, StartSession(std::move(module), std::move(read), std::move(write),
                                        std::move(interrupt), runtime, session, waiter));
  if (waiter.joinable()) waiter.join();
  session.reset();
}

#if defined(__linux__)
void WatchHost() {
  // Watch for disconnects while the request thread is inside plugin code.
  pollfd socket{WorkerSocket, POLLRDHUP, 0};
  int ready;
  do {
    ready = ::poll(&socket, 1, -1);
  } while (ready < 0 && errno == EINTR);
  ::kill(-::getpid(), SIGKILL);
  ::_exit(1);
}
#endif

} // namespace
} // namespace huxerui::pluginkit::detail

#if defined(_WIN32)
int wmain(int argc, wchar_t** argv) {
  using namespace huxerui::pluginkit;
  using namespace huxerui::pluginkit::detail;
  SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
  if (argc != 4) return 1;
  try {
    Handle input(reinterpret_cast<HANDLE>(ParseInteger<std::uintptr_t>(Utf8(argv[1]), "input handle")));
    Handle output(reinterpret_cast<HANDLE>(ParseInteger<std::uintptr_t>(Utf8(argv[2]), "output handle")));
    const HANDLE in_handle = input.get();
    const HANDLE out_handle = output.get();
    Run(argv[3],
        [in_handle](std::span<std::byte> bytes) {
          ReadAll(in_handle, bytes, ErrorCode::WorkerExited, "Cannot read worker frame");
        },
        [out_handle](std::span<const std::byte> bytes) {
          WriteAll(out_handle, bytes, ErrorCode::WorkerExited, "Cannot write worker frame");
        },
        [](std::thread::native_handle_type handle, bool) { CancelSynchronousIo(handle); });
  } catch (const Error& error) {
    return error.Code() == ErrorCode::WorkerExited ? 0 : 1;
  } catch (...) {
    return 1;
  }
}
#else
int main(int argc, [[maybe_unused]] char** argv) {
  using namespace huxerui::pluginkit;
  using namespace huxerui::pluginkit::detail;
  if (::getpid() != ::getpgrp() || ::fcntl(WorkerSocket, F_SETFD, FD_CLOEXEC) < 0) return 1;
  try {
#if defined(__APPLE__)
    if (argc != 2) return 1;
    std::filesystem::path module(argv[1]);
    if (!module.is_absolute()) return 1;
    StartHostWatch();
#else
    if (argc != 1 || ::fcntl(WorkerModule, F_SETFD, FD_CLOEXEC) < 0) return 1;
    const auto module = "/proc/self/fd/" + std::to_string(WorkerModule);
    std::thread(WatchHost).detach();
#endif
    Run(std::move(module),
        [](std::span<std::byte> bytes) { SocketStream(WorkerSocket).Read(bytes); },
        [](std::span<const std::byte> bytes) { SocketStream(WorkerSocket).Write(bytes); },
        [](std::thread::native_handle_type, bool) { ::shutdown(WorkerSocket, SHUT_RDWR); });
  } catch (...) {
    ::_exit(1);
  }
}
#endif
