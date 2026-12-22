#pragma once

#include "posix_socket.h"

#include <PluginKitBridge.h>

namespace huxerui::pluginkit::detail {

struct IOSCandidate {
  std::string bundle_id;
  std::string name;
};

struct IOSFile {
  std::string path;
  Bytes bytes;
};

struct IOSRelease {
  std::string digest;
  Bytes manifest;
  std::vector<ExpectedExtension> factories;
  std::vector<IOSFile> settings_resources;
};

struct IOSChannels {
  Handle command;
};

std::vector<IOSCandidate> IOSCandidates();
bool IOSCandidateAvailable(std::string_view bundle);
IOSRelease DescribeIOSRelease(std::string_view bundle, std::stop_token stop);
IOSRelease ReadIOSRelease(std::string_view bundle, const SocketStream& stream);
void WriteIOSRelease(const IOSRelease& release, const SocketStream& stream);

// The generation owns the XPC connection and the multiplexed v1 channel. Closure never waits for a callback on the UI thread.
class IOSSession {
public:
  explicit IOSSession(std::string_view bundle);
  ~IOSSession();
  IOSSession(const IOSSession&) = delete;
  IOSSession& operator=(const IOSSession&) = delete;

  IOSRelease Open(Deadline deadline, std::stop_token stop);
  std::uint64_t OpenView(int peer, Deadline deadline, std::stop_token stop);
  void CloseView(std::uint64_t token) noexcept;
  void Close() noexcept;

  const IOSChannels& Channels() const noexcept { return *channels_; }
  int CommandSocket() const noexcept { return channels_ ? channels_->command.get() : -1; }
  std::stop_token Disconnection() const noexcept;

private:
  const std::string bundle_;
  const std::uint64_t id_;
  std::shared_ptr<std::stop_source> interruption_;
  std::shared_ptr<IOSChannels> channels_;
  std::atomic_bool closed_{false};
  std::atomic_uint64_t next_view_{0};
};

} // namespace huxerui::pluginkit::detail
