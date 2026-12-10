#include "worker_process.h"

#include "posix_socket.h"

#include <crt_externs.h>
#include <signal.h>
#include <spawn.h>

namespace huxerui::pluginkit::detail {
namespace {

void CheckSpawn(int error, std::string_view operation) {
  if (error) PosixError(ErrorCode::Io, operation, error);
}

struct SpawnActions {
  SpawnActions() { CheckSpawn(::posix_spawn_file_actions_init(&value), "Cannot initialize worker file actions"); }
  ~SpawnActions() { ::posix_spawn_file_actions_destroy(&value); }
  posix_spawn_file_actions_t value{};
};

struct SpawnAttributes {
  SpawnAttributes() { CheckSpawn(::posix_spawnattr_init(&value), "Cannot initialize worker spawn attributes"); }
  ~SpawnAttributes() { ::posix_spawnattr_destroy(&value); }
  posix_spawnattr_t value{};
};

pid_t Spawn(const std::filesystem::path& executable, int socket, int view_callback_socket, const std::filesystem::path& module) {
  Handle socket_copy(::fcntl(socket, F_DUPFD_CLOEXEC, WorkerViewCallbackSocket + 1));
  Handle view_callback_copy(::fcntl(view_callback_socket, F_DUPFD_CLOEXEC, WorkerViewCallbackSocket + 1));
  if (!socket_copy || !view_callback_copy) PosixError(ErrorCode::Io, "Cannot duplicate worker socket");

  SpawnActions actions;
  for (const auto fd : {STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO}) {
    CheckSpawn(::posix_spawn_file_actions_addopen(&actions.value, fd, "/dev/null", O_RDWR, 0),
               "Cannot redirect worker standard streams");
  }
  CheckSpawn(::posix_spawn_file_actions_adddup2(&actions.value, socket_copy.get(), WorkerSocket),
             "Cannot pass worker socket");
  CheckSpawn(::posix_spawn_file_actions_adddup2(&actions.value, view_callback_copy.get(), WorkerViewCallbackSocket),
             "Cannot pass worker view callback socket");

  SpawnAttributes attributes;
  CheckSpawn(::posix_spawnattr_setpgroup(&attributes.value, 0), "Cannot set the worker process group");
  sigset_t mask{};
  sigemptyset(&mask);
  CheckSpawn(::posix_spawnattr_setsigmask(&attributes.value, &mask), "Cannot set the worker signal mask");
  constexpr short flags = POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_CLOEXEC_DEFAULT;
  CheckSpawn(::posix_spawnattr_setflags(&attributes.value, flags), "Cannot set worker spawn flags");

  auto program = executable.native();
  auto module_path = module.native();
  char* args[]{program.data(), module_path.data(), nullptr};

  // Use the approved package path without dyld environment overrides.
  std::vector<char*> environment;
  for (auto entry = *_NSGetEnviron(); *entry; ++entry) {
    const std::string_view value(*entry);
    if (!value.starts_with("DYLD_") && !value.starts_with("LD_LIBRARY_PATH=")) environment.push_back(*entry);
  }
  environment.push_back(nullptr);
  pid_t child = 0;
  CheckSpawn(::posix_spawn(&child, executable.c_str(), &actions.value, &attributes.value, args, environment.data()),
             "Cannot start hpk-worker");
  return child;
}

} // namespace

Worker::Worker(const std::filesystem::path& executable, const std::filesystem::path& module, const Handle&,
               std::vector<RegisteredService> services, TaskScope callbacks, PluginStartup startup,
               std::shared_ptr<PluginRun> run, [[maybe_unused]] Deadline start_deadline)
    : services_(std::move(services)), callbacks_(std::move(callbacks)), startup_(std::move(startup)),
      run_(std::move(run)) {
  auto [host, peer] = WorkerSocketPair();
  auto [view_callbacks, view_callback_peer] = WorkerSocketPair();
  socket_ = std::move(host);
  view_callback_socket_ = std::move(view_callbacks);
  const auto child = Spawn(executable, peer.get(), view_callback_peer.get(), module);
  peer.reset();
  view_callback_peer.reset();
  StartReaper(child);
}

} // namespace huxerui::pluginkit::detail
