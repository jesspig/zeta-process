// Common (platform-independent) Process implementation: option validation,
// pump wiring, and the single release path shared by both backends.

#include "internal.hpp"

#include <chrono>
#include <utility>

namespace zeta::process {
namespace {

constexpr std::size_t kDefaultStreamCapacity = 1u << 20;

std::size_t resolve_capacity(std::size_t requested) {
  return requested == 0 ? kDefaultStreamCapacity : requested;
}

Error validate_spawn(const SpawnOptions& options) {
  if (options.executable.empty()) {
    return make_error(ErrorCode::kInvalidArgument, "executable must not be empty");
  }
  return Error{};
}

ReadStatus read_from(Pump* pump, std::string& chunk, int timeout_ms) {
  if (pump == nullptr) return ReadStatus::kEof;
  return pump->pop(chunk, timeout_ms);
}

std::string drain_all(Pump* pump) {
  std::string all;
  if (pump == nullptr) return all;
  std::string chunk;
  for (;;) {
    const ReadStatus status = pump->pop(chunk, -1);
    if (status != ReadStatus::kData) break;
    all += chunk;
  }
  return all;
}

}  // namespace

Process::Process() = default;

Process::~Process() { close(); }

Process::Process(std::unique_ptr<ProcessImpl> impl) : impl_(std::move(impl)) {}

Process::Process(Process&&) noexcept = default;
Process& Process::operator=(Process&&) noexcept = default;

bool Process::valid() const noexcept { return impl_ != nullptr; }

bool Process::is_pty() const noexcept { return impl_ != nullptr && impl_->is_pty; }

std::int64_t Process::pid() const noexcept { return impl_ != nullptr ? impl_->pid : 0; }

bool Process::running() const {
  if (impl_ == nullptr || impl_->reaped || impl_->released) return false;
  return platform_running(*impl_);
}

Result<Process> Process::spawn_pipe(const SpawnOptions& options) {
  if (const Error error = validate_spawn(options); !error.ok()) return error;
  auto impl = std::make_unique<ProcessImpl>();
  impl->is_pty = false;
  impl->stream_capacity = resolve_capacity(options.stream_buffer_capacity);
  if (const Error error = platform_spawn_pipe(*impl, options); !error.ok()) return error;
  impl->stdout_pump = std::make_unique<Pump>(make_pump_reader(impl->platform, StreamKind::kStdout), impl->stream_capacity);
  if (!options.merge_stderr_to_stdout) {
    impl->stderr_pump = std::make_unique<Pump>(make_pump_reader(impl->platform, StreamKind::kStderr), impl->stream_capacity);
  }
  impl->stdout_pump->start();
  if (impl->stderr_pump != nullptr) impl->stderr_pump->start();
  return Process(std::move(impl));
}

Result<Process> Process::spawn_pty(const PtyOptions& options) {
  if (const Error error = validate_spawn(options.spawn); !error.ok()) return error;
  if (options.columns == 0 || options.rows == 0) {
    return make_error(ErrorCode::kInvalidArgument, "PTY size must be non-zero");
  }
  auto impl = std::make_unique<ProcessImpl>();
  impl->is_pty = true;
  impl->stream_capacity = resolve_capacity(options.spawn.stream_buffer_capacity);
  if (const Error error = platform_spawn_pty(*impl, options); !error.ok()) return error;
  impl->stdout_pump = std::make_unique<Pump>(make_pump_reader(impl->platform, StreamKind::kStdout), impl->stream_capacity);
  impl->stdout_pump->start();
  return Process(std::move(impl));
}

WaitResult Process::wait(int timeout_ms) {
  WaitResult result;
  if (impl_ == nullptr) {
    result.error = make_error(ErrorCode::kInvalidArgument, "no process");
    return result;
  }
  if (impl_->reaped) {
    result.status = WaitStatus::kExited;
    result.exit_code = impl_->exit_code;
    return result;
  }
  return platform_wait(*impl_, timeout_ms);
}

Error Process::terminate_tree() {
  if (impl_ == nullptr) return make_error(ErrorCode::kInvalidArgument, "no process");
  return platform_terminate_tree(*impl_);
}

Error Process::cancel() { return terminate_tree(); }

Error Process::resize_pty(std::uint16_t columns, std::uint16_t rows) {
  if (impl_ == nullptr) return make_error(ErrorCode::kInvalidArgument, "no process");
  if (!impl_->is_pty) {
    return make_error(ErrorCode::kInvalidArgument, "resize_pty requires a PTY session");
  }
  if (columns == 0 || rows == 0) {
    return make_error(ErrorCode::kInvalidArgument, "PTY size must be non-zero");
  }
  if (impl_->reaped) return make_error(ErrorCode::kNotRunning, "process already exited");
  return platform_resize_pty(*impl_, columns, rows);
}

Error Process::write_stdin(std::string_view bytes) {
  if (impl_ == nullptr) return make_error(ErrorCode::kInvalidArgument, "no process");
  std::lock_guard<std::mutex> lock(impl_->stdin_mutex);
  if (impl_->stdin_closed) return make_error(ErrorCode::kIoFailed, "stdin is closed");
  if (impl_->reaped) return make_error(ErrorCode::kIoFailed, "process already exited");
  return platform_write_stdin(*impl_, bytes);
}

Error Process::close_stdin() {
  if (impl_ == nullptr) return make_error(ErrorCode::kInvalidArgument, "no process");
  std::lock_guard<std::mutex> lock(impl_->stdin_mutex);
  if (!impl_->stdin_closed) {
    platform_close_stdin(*impl_);
    impl_->stdin_closed = true;
  }
  return Error{};
}

ReadStatus Process::read_stdout(std::string& chunk, int timeout_ms) {
  if (impl_ == nullptr) return ReadStatus::kError;
  return read_from(impl_->stdout_pump.get(), chunk, timeout_ms);
}

ReadStatus Process::read_stderr(std::string& chunk, int timeout_ms) {
  if (impl_ == nullptr) return ReadStatus::kError;
  return read_from(impl_->stderr_pump.get(), chunk, timeout_ms);
}

std::string Process::read_stdout_all() {
  return impl_ != nullptr ? drain_all(impl_->stdout_pump.get()) : std::string();
}

std::string Process::read_stderr_all() {
  return impl_ != nullptr ? drain_all(impl_->stderr_pump.get()) : std::string();
}

Error Process::last_error() const {
  if (impl_ == nullptr) return make_error(ErrorCode::kInvalidArgument, "no process");
  for (const Pump* pump : {impl_->stdout_pump.get(), impl_->stderr_pump.get()}) {
    if (pump != nullptr && pump->failed()) {
      return make_error(ErrorCode::kIoFailed, pump->failure_message());
    }
  }
  return Error{};
}

void Process::close() noexcept {
  if (impl_ == nullptr || impl_->released) return;
  impl_->released = true;
  // 1. Reap first: terminating the tree closes the child ends of every
  //    pipe, which is what lets the pump threads observe EOF.
  if (!impl_->reaped) {
    (void)platform_terminate_tree(*impl_);
    (void)platform_wait(*impl_, -1);
  }
  // 2. Stop the pumps before releasing handles: closing the PTY console
  //    here delivers final EOF to a PTY output pump whose reads are
  //    served by the console implementation rather than the child.
  platform_dispose_streams(*impl_);
  if (impl_->stdout_pump != nullptr) impl_->stdout_pump->stop_and_join();
  if (impl_->stderr_pump != nullptr) impl_->stderr_pump->stop_and_join();
  // 3. Single handle release: every platform handle/fd is closed here,
  //    exactly once, regardless of which path (wait/cancel/destructor)
  //    brought the process to this point.
  platform_release_handles(*impl_);
}

}  // namespace zeta::process
