// Common (platform-independent) Process implementation: option validation,
// environment resolution, spawn watchdog, pump wiring, and the single
// release path shared by both backends.

#include "internal.hpp"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <utility>

namespace zeta::process {
namespace {

constexpr std::size_t kDefaultStreamCapacity = 1u << 20;

std::size_t resolve_capacity(std::size_t requested) {
  return requested == 0 ? kDefaultStreamCapacity : requested;
}

Error validate_spawn(const SpawnOptions& options) {
  if (options.executable.empty()) {
    return make_error(ErrorCode::kEmptyCommand, "executable must not be empty");
  }
  return Error{};
}

std::string lower_ascii(std::string value) {
  for (char& ch : value) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  return value;
}

bool keys_equal(const std::string& a, const std::string& b) {
#if defined(_WIN32)
  return lower_ascii(a) == lower_ascii(b);
#else
  return a == b;
#endif
}

bool keys_equal_case_insensitive(const std::string& a, const std::string& b) {
  return lower_ascii(a) == lower_ascii(b);
}

// The minimal environment keys passed to a spawned child by default.
// Matching is case-insensitive; the requested key name is preserved.
const std::vector<std::string>& minimal_env_allowlist() {
  static const std::vector<std::string> keys = {
      "PATH", "SystemRoot", "SystemDrive", "WINDIR", "TMPDIR",
      "TEMP", "TMP", "LANG", "LC_ALL", "LC_CTYPE"};
  return keys;
}

using EnvList = std::vector<std::pair<std::string, std::string>>;

void env_set(EnvList& env, const std::string& key, const std::string& value, bool case_insensitive) {
  for (auto& entry : env) {
    const bool equal = case_insensitive ? keys_equal_case_insensitive(entry.first, key)
                                        : keys_equal(entry.first, key);
    if (equal) {
      entry.second = value;
      return;
    }
  }
  env.emplace_back(key, value);
}

void env_remove_keys(EnvList& env, const std::vector<std::string>& keys, bool case_insensitive) {
  env.erase(std::remove_if(env.begin(), env.end(),
                           [&](const std::pair<std::string, std::string>& entry) {
                             for (const std::string& key : keys) {
                               const bool equal =
                                   case_insensitive ? keys_equal_case_insensitive(entry.first, key)
                                                    : keys_equal(entry.first, key);
                               if (equal) return true;
                             }
                             return false;
                           }),
            env.end());
}

// Resolve the exact environment the child will receive (see SpawnOptions).
EnvList resolve_effective_env(const SpawnOptions& options) {
  EnvList result;
  if (options.inherit_full_environment) {
    result = platform_parent_environment();
    for (const auto& [key, value] : options.environment) env_set(result, key, value, false);
    env_remove_keys(result, options.environment_remove, false);
    return result;
  }
  for (const auto& [key, value] : options.environment) {
    const std::string lowered = lower_ascii(key);
    const auto& allowlist = minimal_env_allowlist();
    const bool allowed = std::any_of(allowlist.begin(), allowlist.end(),
                                     [&](const std::string& candidate) {
                                       return lower_ascii(candidate) == lowered;
                                     });
    if (allowed) env_set(result, key, value, false);
  }
  env_remove_keys(result, options.environment_remove, false);
  return result;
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

void stop_watchdog(ProcessImpl& impl) {
  impl.watchdog_stop.store(true);
  if (impl.watchdog.joinable()) impl.watchdog.join();
}

void start_watchdog(ProcessImpl& impl, int timeout_ms) {
  if (timeout_ms <= 0) return;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  try {
    impl.watchdog = std::thread([&impl, deadline] {
    while (!impl.watchdog_stop.load()) {
      if (std::chrono::steady_clock::now() >= deadline) {
        if (!impl.reaped && !impl.released && platform_running(impl)) {
          impl.signaled = true;
          (void)platform_kill_single(impl, impl.kill_signal);
        }
        return;
      }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    });
  } catch (...) {
    // Watchdog unavailable (thread creation failed); the spawn still
    // succeeds without timeout enforcement instead of throwing.
  }
}

}  // namespace

ProcessImpl::~ProcessImpl() {
  // Runs when an Impl is destroyed without Process::close() (e.g. move-
  // assignment overwriting a live Process). Stop the watchdog first so
  // its thread can never touch a dying Impl, then reap like close() does.
  // Everything is swallowed: a destructor must not throw (std::terminate
  // would abort the host process).
  try {
    stop_watchdog(*this);
    if (!reaped && pid != 0) {
      signaled = true;
      (void)platform_terminate_tree(*this);
      (void)platform_wait(*this, -1);
    }
  } catch (...) {
  }
}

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
  impl->effective_env = resolve_effective_env(options);
  impl->stdin_ignored = options.ignore_stdin;
  impl->kill_signal = options.kill_signal;
  if (const Error error = platform_spawn_pipe(*impl, options); !error.ok()) return error;
  if (!options.ignore_stdout) {
    impl->stdout_pump = std::make_unique<Pump>(make_pump_reader(impl->platform, StreamKind::kStdout), impl->stream_capacity);
    impl->stdout_pump->start();
  }
  if (!options.ignore_stderr && !options.merge_stderr_to_stdout) {
    impl->stderr_pump = std::make_unique<Pump>(make_pump_reader(impl->platform, StreamKind::kStderr), impl->stream_capacity);
    impl->stderr_pump->start();
  }
  start_watchdog(*impl, options.timeout_ms);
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
  impl->effective_env = resolve_effective_env(options.spawn);
  impl->stdin_ignored = options.spawn.ignore_stdin;
  impl->kill_signal = options.spawn.kill_signal;
  if (const Error error = platform_spawn_pty(*impl, options); !error.ok()) return error;
  impl->stdout_pump = std::make_unique<Pump>(make_pump_reader(impl->platform, StreamKind::kStdout), impl->stream_capacity);
  impl->stdout_pump->start();
  start_watchdog(*impl, options.spawn.timeout_ms);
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
    result.terminating_signal = impl_->terminating_signal;
    return result;
  }
  return platform_wait(*impl_, timeout_ms);
}

Error Process::terminate_tree() {
  if (impl_ == nullptr) return make_error(ErrorCode::kInvalidArgument, "no process");
  if (!impl_->reaped && !impl_->signaled && platform_running(*impl_)) impl_->signaled = true;
  return platform_terminate_tree(*impl_);
}

Error Process::kill_tree() { return terminate_tree(); }

Error Process::kill(Signal signal) {
  if (impl_ == nullptr) return make_error(ErrorCode::kInvalidArgument, "no process");
  if (impl_->reaped) return Error{};
  if (!platform_running(*impl_)) {
    (void)platform_wait(*impl_, 0);
    return Error{};
  }
  impl_->signaled = true;
  return platform_kill_single(*impl_, signal);
}

Error Process::cancel(int grace_ms) {
  if (impl_ == nullptr) return make_error(ErrorCode::kInvalidArgument, "no process");
  if (impl_->reaped) return Error{};
  if (platform_running(*impl_)) impl_->signaled = true;
  return platform_cancel_graceful(*impl_, grace_ms);
}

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
  if (impl_->stdin_closed || impl_->stdin_ignored || impl_->reaped) return Error{};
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
  // close() runs from the destructor: it must never throw, or the host
  // aborts via std::terminate. The catch-all below is the guarantee.
  try {
  if (impl_ == nullptr || impl_->released) return;
  impl_->released = true;
  stop_watchdog(*impl_);
  if (!impl_->reaped) {
    if (platform_running(*impl_)) impl_->signaled = true;
    (void)platform_terminate_tree(*impl_);
    (void)platform_wait(*impl_, -1);
  }
  platform_dispose_streams(*impl_);
  if (impl_->stdout_pump != nullptr) impl_->stdout_pump->stop_and_join();
  if (impl_->stderr_pump != nullptr) impl_->stderr_pump->stop_and_join();
  platform_release_handles(*impl_);
  } catch (...) {
  }
}

}  // namespace zeta::process
