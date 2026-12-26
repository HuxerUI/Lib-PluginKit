#pragma once

#include "transport.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <thread>

namespace huxerui::pluginkit::detail {

/// Full-duplex multiplexed frame transport backed by one reader thread and one two-tier prioritized writer thread.
///
/// Control and reply frames (Reply, ServiceReply, StreamReply, Cancel, CloseScope, ScopeClosed, Shutdown) use
/// high_priority=true so they always drain ahead of new outbound requests and cannot be starved by traffic spikes.
/// Send(), SendFinalAndDrain(), and Close() are safe to call from any thread.
class MuxTransport {
public:
  using ReadFn = std::function<void(std::span<std::byte>)>;
  using WriteFn = std::function<void(std::span<const std::byte>)>;
  using InterruptFn = std::function<void(std::thread::native_handle_type, bool)>;
  using FrameFn = std::function<void(Frame)>;
  using ClosedFn = std::function<void(std::optional<Error>)>;

  MuxTransport(ReadFn read, WriteFn write, InterruptFn interrupt, FrameFn on_frame, ClosedFn on_closed)
      : read_(std::move(read)), write_(std::move(write)), interrupt_(std::move(interrupt)),
        on_frame_(std::move(on_frame)), on_closed_(std::move(on_closed)) {
    writer_ = std::thread([this] { WriteLoop(); });
    reader_ = std::thread([this] { ReadLoop(); });
  }

  ~MuxTransport() {
    Close();
    Join();
  }

  MuxTransport(const MuxTransport&) = delete;
  MuxTransport& operator=(const MuxTransport&) = delete;

  /// Reports closure as soon as the transport disconnects, before the peer process necessarily exits.
  bool Closed() const noexcept {
    std::lock_guard lock(mutex_);
    return closed_;
  }

  /// Queues a frame for transmission. Returns false if the transport is closed or draining.
  /// Throws ErrorCode::Busy if the normal-priority outbound queue exceeds its bounded capacity.
  bool Send(Frame frame, bool high_priority = false) {
    std::lock_guard lock(mutex_);
    if (closed_ || draining_) return false;
    if (!high_priority && normal_.size() >= 512) {
      throw Error(ErrorCode::Busy, "The worker transport queue is full");
    }
    if (high_priority) high_priority_.push_back(std::move(frame));
    else normal_.push_back(std::move(frame));
    write_ready_.notify_one();
    return true;
  }

  /// Sends a final high-priority frame, flushes queued writes, and then stops the writer thread.
  void SendFinalAndDrain(Frame frame) noexcept {
    {
      std::lock_guard lock(mutex_);
      if (closed_) return;
      high_priority_.push_back(std::move(frame));
      draining_ = true;
    }
    write_ready_.notify_one();
  }

  /// Requests transport shutdown without blocking. Safe from any thread.
  void Close(std::optional<Error> reason = std::nullopt) noexcept {
    bool notify_closed = false;
    std::optional<Error> reported;
    {
      std::lock_guard lock(mutex_);
      if (!closed_) {
        closed_ = true;
        high_priority_.clear();
        normal_.clear();
      }
      if (!closed_notified_) {
        closed_notified_ = true;
        notify_closed = true;
        reported = std::move(reason);
      }
    }
    write_ready_.notify_all();
    InterruptBoth();
    if (notify_closed && on_closed_) {
      try {
        on_closed_(std::move(reported));
      } catch (...) {
      }
    }
  }

  /// Repeatedly interrupts any blocked I/O calls and joins both transport threads.
  void Join() noexcept {
    {
      std::unique_lock lock(mutex_);
      while ((!reader_done_ && reader_.joinable()) || (!writer_done_ && writer_.joinable())) {
        const auto reader_handle = (!reader_done_ && reader_.joinable())
            ? std::optional(reader_.native_handle()) : std::nullopt;
        const auto writer_handle = (!writer_done_ && writer_.joinable())
            ? std::optional(writer_.native_handle()) : std::nullopt;
        lock.unlock();
        if (interrupt_) {
          if (reader_handle) interrupt_(*reader_handle, true);
          if (writer_handle) interrupt_(*writer_handle, false);
        }
        lock.lock();
        done_ready_.wait_for(lock, std::chrono::milliseconds(10), [&] {
          return (reader_done_ || !reader_.joinable()) && (writer_done_ || !writer_.joinable());
        });
      }
    }
    if (writer_.joinable()) writer_.join();
    if (reader_.joinable()) reader_.join();
  }

  /// Waits until both reader and writer exit naturally (e.g., after SendFinalAndDrain and peer EOF).
  void Wait() noexcept {
    if (writer_.joinable()) writer_.join();
    if (reader_.joinable()) reader_.join();
  }

private:
  void InterruptBoth() noexcept {
    if (!interrupt_) return;
    std::optional<std::thread::native_handle_type> reader_handle;
    std::optional<std::thread::native_handle_type> writer_handle;
    {
      std::lock_guard lock(mutex_);
      if (!reader_done_ && reader_.joinable()) reader_handle = reader_.native_handle();
      if (!writer_done_ && writer_.joinable()) writer_handle = writer_.native_handle();
    }
    if (reader_handle) interrupt_(*reader_handle, true);
    if (writer_handle) interrupt_(*writer_handle, false);
  }

  void ReadLoop() noexcept {
    std::optional<Error> failure;
    try {
      for (;;) {
        auto frame = ReadFrame(read_);
        on_frame_(std::move(frame));
      }
    } catch (const Error& error) {
      failure = error;
    } catch (const std::exception& error) {
      failure = Error(ErrorCode::WorkerExited, error.what());
    } catch (...) {
      failure = Error(ErrorCode::WorkerExited, "The worker transport failed");
    }
    {
      std::lock_guard lock(mutex_);
      reader_done_ = true;
    }
    done_ready_.notify_all();
    // If draining cleanly, wait for writer to finish flushing the final Shutdown reply before closing.
    bool draining = false;
    {
      std::lock_guard lock(mutex_);
      draining = draining_;
    }
    if (!draining) Close(std::move(failure));
    else {
      std::unique_lock lock(mutex_);
      done_ready_.wait_for(lock, std::chrono::seconds(2), [&] { return writer_done_; });
      lock.unlock();
      Close(std::nullopt);
    }
  }

  void WriteLoop() noexcept {
    std::optional<Error> failure;
    try {
      for (;;) {
        Frame frame;
        {
          std::unique_lock lock(mutex_);
          write_ready_.wait(lock, [&] {
            return closed_ || !high_priority_.empty() || !normal_.empty() || draining_;
          });
          if (closed_) break;
          if (!high_priority_.empty()) {
            frame = std::move(high_priority_.front());
            high_priority_.pop_front();
          } else if (!normal_.empty()) {
            frame = std::move(normal_.front());
            normal_.pop_front();
          } else if (draining_) {
            break;
          } else {
            continue;
          }
        }
        WriteFrame(write_, frame);
      }
    } catch (const Error& error) {
      failure = error;
    } catch (const std::exception& error) {
      failure = Error(ErrorCode::WorkerExited, error.what());
    } catch (...) {
      failure = Error(ErrorCode::WorkerExited, "The worker transport write failed");
    }
    bool draining = false;
    {
      std::lock_guard lock(mutex_);
      writer_done_ = true;
      draining = draining_;
    }
    done_ready_.notify_all();
    if (!draining || failure) Close(std::move(failure));
  }

  ReadFn read_;
  WriteFn write_;
  InterruptFn interrupt_;
  FrameFn on_frame_;
  ClosedFn on_closed_;
  mutable std::mutex mutex_;
  std::condition_variable write_ready_;
  std::condition_variable done_ready_;
  std::deque<Frame> high_priority_;
  std::deque<Frame> normal_;
  bool closed_ = false;
  bool draining_ = false;
  bool closed_notified_ = false;
  bool reader_done_ = false;
  bool writer_done_ = false;
  std::thread writer_;
  std::thread reader_;
};

} // namespace huxerui::pluginkit::detail
