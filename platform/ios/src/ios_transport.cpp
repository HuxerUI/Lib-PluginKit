#include "ios_transport.h"

#include "digest.h"

#include <huxerui/pluginkit.h>
#include <nlohmann/json.hpp>

#include <condition_variable>
#include <map>
#include <mutex>

namespace huxerui::pluginkit::detail {
namespace {

struct Reply {
  std::condition_variable_any ready;
  bool completed = false;
  std::int32_t status = 0;
  std::string message;
};

struct Bridge {
  std::mutex mutex;
  hpk_ios_submit_v1 submit = nullptr;
  std::vector<IOSCandidate> candidates;
  std::map<std::uint64_t, std::shared_ptr<Reply>> replies;
  std::map<std::uint64_t, std::weak_ptr<std::stop_source>> sessions;
  std::atomic_uint64_t next{0};
};

Bridge& HostBridge() {
  static Bridge bridge;
  return bridge;
}

std::uint64_t NextIdentifier() {
  return ++HostBridge().next;
}

void SendIOS(std::uint32_t operation, const std::string& bundle, std::uint64_t session, std::uint64_t view,
             int stream, int callbacks, Deadline deadline, std::stop_token stop) {
  if (stop.stop_requested()) throw Error(ErrorCode::Cancelled, "The iOS extension request was cancelled");
  if (deadline <= std::chrono::steady_clock::now()) {
    throw Error(ErrorCode::DeadlineExceeded, "The iOS extension request exceeded its deadline");
  }
  auto& bridge = HostBridge();
  const auto request = NextIdentifier();
  auto reply = std::make_shared<Reply>();
  std::unique_lock lock(bridge.mutex);
  const auto submit = bridge.submit;
  if (!submit) throw Error(ErrorCode::UnsupportedMode, "Configure the iOS App Extension host before creating PluginManager");
  bridge.replies.emplace(request, reply);
  lock.unlock();
  submit(request, operation, bundle.c_str(), session, view, stream, callbacks);
  lock.lock();
  reply->ready.wait_until(lock, stop, deadline, [&] { return reply->completed; });
  bridge.replies.erase(request);
  if (stop.stop_requested()) throw Error(ErrorCode::Cancelled, "The iOS extension request was cancelled");
  if (!reply->completed) throw Error(ErrorCode::DeadlineExceeded, "The iOS extension did not reply before the deadline");
  if (reply->status) {
    const auto code = IsErrorCode(reply->status) ? static_cast<ErrorCode>(reply->status) : ErrorCode::WorkerExited;
    throw Error(code, std::move(reply->message));
  }
}

void SendIOSClose(std::uint32_t operation, const std::string& bundle, std::uint64_t session,
                  std::uint64_t view = 0) noexcept {
  auto& bridge = HostBridge();
  hpk_ios_submit_v1 submit;
  {
    std::lock_guard lock(bridge.mutex);
    submit = bridge.submit;
  }
  if (submit) submit(0, operation, bundle.c_str(), session, view, -1, -1);
}

} // namespace

IOSRenderEndpoint::IOSRenderEndpoint() {
  auto [local, peer] = WorkerSocketPair();
  local_ = local.release();
  peer_ = peer.release();
}

IOSRenderEndpoint::~IOSRenderEndpoint() {
  if (local_ >= 0) ::close(local_);
  ClosePeer();
}

int IOSRenderEndpoint::TakeLocal() noexcept { return std::exchange(local_, -1); }

void IOSRenderEndpoint::ClosePeer() noexcept {
  if (peer_ >= 0) ::close(std::exchange(peer_, -1));
}

std::vector<IOSCandidate> IOSCandidates() {
  auto& bridge = HostBridge();
  std::lock_guard lock(bridge.mutex);
  return bridge.candidates;
}

bool IOSCandidateAvailable(std::string_view bundle) {
  auto& bridge = HostBridge();
  std::lock_guard lock(bridge.mutex);
  return std::ranges::any_of(bridge.candidates, [&](const auto& candidate) { return candidate.bundle_id == bundle; });
}

void WriteIOSRelease(const IOSRelease& release, const SocketStream& stream) {
  Writer writer;
  writer.Array(4);
  writer.Text(release.digest);
  writer.Blob(release.manifest);
  writer.Array(release.factories.size());
  for (const auto& factory : release.factories) {
    writer.Array(5);
    writer.Text(factory.point);
    Codec<std::uint32_t>::Write(writer, factory.ordinal);
    writer.Text(factory.contract_id);
    Codec<std::uint32_t>::Write(writer, factory.contract_version);
    writer.Text(factory.contract_fingerprint);
  }
  writer.Array(release.settings_resources.size());
  for (const auto& file : release.settings_resources) {
    writer.Array(2);
    writer.Text(file.path);
    writer.Blob(file.bytes);
  }
  const auto bytes = std::move(writer).Finish();
  const auto size = static_cast<std::uint32_t>(bytes.size());
  stream.Write(std::as_bytes(std::span(&size, 1)));
  stream.Write(bytes);
}

IOSRelease ReadIOSRelease(std::string_view bundle, const SocketStream& stream) {
  std::uint32_t size = 0;
  stream.Read(std::as_writable_bytes(std::span(&size, 1)));
  if (!size || size > MaxPayload) throw Error(ErrorCode::Protocol, "Invalid iOS extension release size");
  Bytes bytes(size);
  stream.Read(bytes);
  Reader reader(bytes);
  reader.Record(4);
  if (!IsDigest(reader.Text())) throw Error(ErrorCode::Protocol, "Invalid iOS extension build digest");
  IOSRelease release;
  release.manifest = reader.Blob();
  const auto count = reader.Array();
  if (!count || count > HPK_MAX_EXTENSIONS) throw Error(ErrorCode::Protocol, "Invalid iOS extension factory count");
  release.factories.reserve(count);
  for (std::size_t i = 0; i < count; ++i) {
    reader.Record(5);
    release.factories.push_back({reader.Text(), Codec<std::uint32_t>::Read(reader), reader.Text(),
                                  Codec<std::uint32_t>::Read(reader), reader.Text()});
  }
  const auto files = reader.Array();
  if (files > 4096) throw Error(ErrorCode::Protocol, "Too many iOS extension resource files");
  release.settings_resources.reserve(files);
  for (std::size_t i = 0; i < files; ++i) {
    reader.Record(2);
    release.settings_resources.push_back({reader.Text(), reader.Blob()});
  }
  reader.Finish();
  // The system bundle identity is supplied by the host's monitor, never by the peer's manifest.
  release.digest = ComputeSha256([&](auto update) {
    update(AsBytes("ios-extension-v1"));
    update(AsBytes(bundle));
    update(AsBytes(std::string_view("\0", 1)));
    update(bytes);
  });
  return release;
}

IOSRelease DescribeIOSRelease(std::string_view bundle, std::stop_token stop) {
  if (!IOSCandidateAvailable(bundle)) throw Error(ErrorCode::Disabled, "Enable the extension in the iOS extension browser");
  const auto deadline = std::chrono::steady_clock::now() + DefaultTimeout;
  const std::string identity(bundle);
  const auto session = NextIdentifier();
  struct CloseProbe {
    const std::string& identity;
    std::uint64_t session;
    ~CloseProbe() { SendIOSClose(HPK_IOS_CLOSE, identity, session); }
  } close{identity, session};
  auto [local, peer] = WorkerSocketPair();
  SendIOS(HPK_IOS_DESCRIBE, identity, session, 0, peer.get(), -1, deadline, stop);
  peer.reset();
  return ReadIOSRelease(bundle, SocketStream(local.get(), deadline, stop));
}

IOSSession::IOSSession(std::string_view bundle)
    : bundle_(bundle), id_(NextIdentifier()), interruption_(std::make_shared<std::stop_source>()) {
  auto& bridge = HostBridge();
  std::lock_guard lock(bridge.mutex);
  bridge.sessions.emplace(id_, interruption_);
}

IOSSession::~IOSSession() { Close(); }

IOSRelease IOSSession::Open(Deadline deadline, std::stop_token stop) {
  if (!IOSCandidateAvailable(bundle_)) throw Error(ErrorCode::Disabled, "The system extension is disabled or unavailable");
  auto [command, command_peer] = WorkerSocketPair();
  auto [callbacks, callback_peer] = WorkerSocketPair();
  channels_ = std::make_shared<IOSChannels>(IOSChannels{std::move(command), std::move(callbacks)});
  SendIOS(HPK_IOS_OPEN, bundle_, id_, 0, command_peer.get(), callback_peer.get(), deadline, stop);
  command_peer.reset();
  callback_peer.reset();
  return ReadIOSRelease(bundle_, SocketStream(channels_->command.get(), deadline, stop));
}

std::uint64_t IOSSession::OpenView(int peer, Deadline deadline, std::stop_token stop) {
  if (closed_) throw Error(ErrorCode::Closed, "The iOS plugin session is closed");
  const auto token = ++next_view_;
  try {
    SendIOS(HPK_IOS_OPEN_VIEW, bundle_, id_, token, peer, -1, deadline, stop);
  } catch (...) {
    CloseView(token);
    throw;
  }
  return token;
}

void IOSSession::CloseView(std::uint64_t token) noexcept {
  if (!closed_) SendIOSClose(HPK_IOS_CLOSE_VIEW, bundle_, id_, token);
}

void IOSSession::Close() noexcept {
  if (closed_.exchange(true)) return;
  if (channels_) {
    ::shutdown(channels_->command.get(), SHUT_RDWR);
    ::shutdown(channels_->callbacks.get(), SHUT_RDWR);
  }
  {
    auto& bridge = HostBridge();
    std::lock_guard lock(bridge.mutex);
    bridge.sessions.erase(id_);
  }
  SendIOSClose(HPK_IOS_CLOSE, bundle_, id_);
}

std::stop_token IOSSession::Disconnection() const noexcept { return interruption_->get_token(); }

} // namespace huxerui::pluginkit::detail

using namespace huxerui::pluginkit::detail;

extern "C" void hpk_ios_register_host_v1(hpk_ios_submit_v1 submit) {
  auto& bridge = HostBridge();
  std::lock_guard lock(bridge.mutex);
  bridge.submit = submit;
}

extern "C" void hpk_ios_publish_candidates_v1(const char* json) try {
  const auto input = nlohmann::json::parse(json);
  std::vector<IOSCandidate> candidates;
  for (const auto& value : input) {
    auto id = value.at("id").get<std::string>();
    auto name = value.at("name").get<std::string>();
    if (!id.empty()) candidates.push_back({std::move(id), std::move(name)});
  }
  auto& bridge = HostBridge();
  std::lock_guard lock(bridge.mutex);
  bridge.candidates.swap(candidates);
} catch (...) {
}

extern "C" void hpk_ios_complete_v1(std::uint64_t request, std::int32_t status, const char* error) try {
  auto& bridge = HostBridge();
  std::lock_guard lock(bridge.mutex);
  const auto found = bridge.replies.find(request);
  if (found == bridge.replies.end()) return;
  found->second->message = error ? error : "";
  found->second->status = status;
  found->second->completed = true;
  found->second->ready.notify_one();
} catch (...) {
}

extern "C" void hpk_ios_interrupted_v1(std::uint64_t session) {
  std::shared_ptr<std::stop_source> stop;
  {
    auto& bridge = HostBridge();
    std::lock_guard lock(bridge.mutex);
    const auto found = bridge.sessions.find(session);
    if (found != bridge.sessions.end()) stop = found->second.lock();
  }
  if (stop) stop->request_stop();
}
