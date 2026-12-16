#pragma once

// Internal shared state. Platform differences live in the Platform struct
// and the platform_* functions; everything else (pumps, lifetime) is
// common code so both backends share one release path.

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "zeta_process/process.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__unix__) || defined(__APPLE__)
#include <sys/types.h>
#endif

namespace zeta::process {

// Bounded reader pump: one thread per stream performing blocking reads and
// queueing chunks. When the queue holds `capacity` bytes the pump blocks
// before pushing more, so a fast child is throttled by the OS pipe instead
// of growing parent memory without bound (backpressure, FR-02/T-03). The
// bound is soft at chunk granularity: a queue drained to empty always
// accepts the next chunk, so the effective bound is max(capacity, one
// read chunk) — see the public backpressure contract.
// The read callback returns false at end-of-stream; it reports a fatal
// read error through its second argument and returns false as well, which
// the pump records and surfaces via last_error().
class Pump {
 public:
  using ReadFn = std::function<bool(std::string& chunk, std::string& error)>;

  Pump(ReadFn read_fn, std::size_t capacity) : read_fn_(std::move(read_fn)), capacity_(capacity) {}
  ~Pump() { stop_and_join(); }
  Pump(const Pump&) = delete;
  Pump& operator=(const Pump&) = delete;

  void start() { thread_ = std::thread([this] { run(); }); }

  // Join the pump thread. The thread exits when the read callback reports
  // EOF, which the owner guarantees by closing the child side / PTY first
  // (see Process::close()). Safe to call more than once.
  void stop_and_join() {
    if (thread_.joinable()) {
      try { thread_.join(); } catch (...) {}  // never throw out of a destructor path
    }
  }

  ReadStatus pop(std::string& chunk, int timeout_ms) {
    std::unique_lock<std::mutex> lock(mutex_);
    auto ready = [&] { return !queue_.empty() || source_eof_ || failed_; };
    if (timeout_ms < 0) {
      cv_not_empty_.wait(lock, ready);
    } else if (!cv_not_empty_.wait_for(lock, std::chrono::milliseconds(timeout_ms), ready)) {
      return ReadStatus::kTimeout;
    }
    if (!queue_.empty()) {
      chunk = std::move(queue_.front());
      buffered_ -= chunk.size();
      queue_.pop_front();
      cv_not_full_.notify_all();
      return ReadStatus::kData;
    }
    if (failed_) return ReadStatus::kError;
    return ReadStatus::kEof;
  }

  [[nodiscard]] bool failed() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return failed_;
  }
  [[nodiscard]] std::string failure_message() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return failure_message_;
  }

 private:
  void run() {
    std::string chunk;
    std::string error;
    for (;;) {
      chunk.clear();
      error.clear();
      if (!read_fn_(chunk, error)) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!error.empty()) {
          failed_ = true;
          failure_message_ = error;
        }
        source_eof_ = true;
        cv_not_empty_.notify_all();
        return;
      }
      if (chunk.empty()) continue;
      std::unique_lock<std::mutex> lock(mutex_);
      cv_not_full_.wait(lock, [&] { return buffered_ + chunk.size() <= capacity_ || queue_.empty(); });
      buffered_ += chunk.size();
      queue_.push_back(std::move(chunk));
      cv_not_empty_.notify_all();
    }
  }

  ReadFn read_fn_;
  std::size_t capacity_;
  std::thread thread_;
  mutable std::mutex mutex_;
  std::condition_variable cv_not_empty_;
  std::condition_variable cv_not_full_;
  std::deque<std::string> queue_;
  std::size_t buffered_ = 0;
  bool source_eof_ = false;
  bool failed_ = false;
  std::string failure_message_;
};

#if defined(_WIN32)
struct Platform {
  HANDLE process = nullptr;
  HANDLE thread = nullptr;
  HANDLE stdin_write = nullptr;
  HANDLE stdout_read = nullptr;
  HANDLE stderr_read = nullptr;
  HPCON pty = nullptr;
  DWORD pid32 = 0;
};
#elif defined(__unix__) || defined(__APPLE__)
struct Platform {
  pid_t pid = 0;
  int stdin_fd = -1;
  int stdout_fd = -1;
  int stderr_fd = -1;
  int master_fd = -1;
};
#endif

enum class StreamKind { kStdout, kStderr };

// Build the blocking read callback for one output stream of a spawned
// child. The callback borrows the platform handle/fd by value (a snapshot
// of the integer); Process::close() joins the pump thread before the
// underlying handle is released, so the borrow is always safe.
Pump::ReadFn make_pump_reader(const Platform& platform, StreamKind kind);

struct ProcessImpl {
  ~ProcessImpl();  // stops the watchdog and reaps; defined in process.cpp
  bool is_pty = false;
  std::int64_t pid = 0;
  std::size_t stream_capacity = 1u << 20;
  std::unique_ptr<Pump> stdout_pump;
  std::unique_ptr<Pump> stderr_pump;  // null when merged or PTY
  bool reaped = false;
  std::optional<int> exit_code;
  bool signaled = false;  // terminated by kill/cancel/timeout (no exit code)
  int terminating_signal = 0;
  bool released = false;
  bool stdin_closed = false;
  bool stdin_ignored = false;
  // Effective environment resolved by the common layer at spawn time;
  // platform backends build their env block/envp from exactly this set.
  std::vector<std::pair<std::string, std::string>> effective_env;
  Signal kill_signal = Signal::kKill;
  std::atomic<bool> watchdog_stop{false};
  std::thread watchdog;
  mutable std::mutex stdin_mutex;
  Platform platform;
};

// Platform backends. Each spawn_* function fills Impl::platform and leaves
// every created handle owned by exactly that struct; on failure it cleans
// up whatever it already created and returns a structured error.
Error platform_spawn_pipe(ProcessImpl& impl, const SpawnOptions& options);
Error platform_spawn_pty(ProcessImpl& impl, const PtyOptions& options);
bool platform_running(const ProcessImpl& impl);
WaitResult platform_wait(ProcessImpl& impl, int timeout_ms);
Error platform_terminate_tree(ProcessImpl& impl);
Error platform_kill_single(ProcessImpl& impl, Signal signal);
Error platform_cancel_graceful(ProcessImpl& impl, int grace_ms);
std::vector<std::pair<std::string, std::string>> platform_parent_environment();
Error platform_resize_pty(ProcessImpl& impl, std::uint16_t columns, std::uint16_t rows);
Error platform_write_stdin(ProcessImpl& impl, std::string_view bytes);
void platform_close_stdin(ProcessImpl& impl);
// Signal end-of-stream to the output pump(s) even if the child somehow has
// not exited yet (PTY: close the pseudo console). Pipe backends rely on
// child exit instead, which close() guarantees before calling this.
void platform_dispose_streams(ProcessImpl& impl);
// Close every platform handle/fd exactly once. Called once by close().
void platform_release_handles(ProcessImpl& impl);

}  // namespace zeta::process
