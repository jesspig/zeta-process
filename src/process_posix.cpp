// POSIX backend: fork+execvp with pipes, forkpty sessions, process-group
// and /proc based tree termination. This file is compiled only on
// __unix__ / __APPLE__ toolchains; on Windows hosts it is excluded from
// the build entirely (see docs/platform-differences.md).

#include "internal.hpp"

#if defined(__APPLE__)
#include <util.h>
#else
#include <pty.h>
#endif

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <dirent.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <sstream>
#include <chrono>
#include <cstring>
#include <map>
#include <mutex>
#include <queue>
#include <set>
#include <thread>

extern char** environ;

namespace zeta::process {
namespace {

std::string errno_message(const char* what, int error_number) {
  return std::string(what) + ": " + std::strerror(error_number);
}
#if defined(__APPLE__)
// macOS does not declare execvpe. Provide the same semantics locally:
// a file containing '/' is executed directly; otherwise each PATH entry
// (read from the supplied envp, defaulting to "/bin:/usr/bin") is tried
// in order. The search continues past ENOENT, ENOTDIR, EACCES, ELOOP and
// ENAMETOOLONG; a seen EACCES wins over the final errno, matching execvp
// behavior. ENOEXEC falls back to running the file via /bin/sh, as execvp
// does. Only reached on Apple platforms; elsewhere the system execvpe is
// used and this function does not exist.
int execvpe(const char* file, char* const argv[], char* const envp[]) {
  if (file == nullptr || file[0] == '\0') {
    errno = ENOENT;
    return -1;
  }
  if (std::strchr(file, '/') != nullptr) {
    return ::execve(file, argv, envp);
  }
  std::string path;
  bool have_path = false;
  if (envp != nullptr) {
    for (char* const* entry = envp; *entry != nullptr; ++entry) {
      if (std::strncmp(*entry, "PATH=", 5) == 0) {
        path = *entry + 5;
        have_path = true;
        break;
      }
    }
  }
  if (!have_path) path = "/bin:/usr/bin";
  bool saw_eacces = false;
  int last_error = ENOENT;
  std::size_t begin = 0;
  for (;;) {
    const std::size_t colon = path.find(':', begin);
    const std::string dir = path.substr(
        begin, colon == std::string::npos ? std::string::npos : colon - begin);
    std::string candidate = dir.empty() ? std::string(file) : dir + "/" + file;
    (void)::execve(candidate.c_str(), argv, envp);
    const int saved = errno;
    last_error = saved;
    if (saved == EACCES) saw_eacces = true;
    if (saved == ENOEXEC) {
      std::vector<char*> shell_argv;
      shell_argv.push_back(const_cast<char*>("/bin/sh"));
      shell_argv.push_back(candidate.data());
      for (std::size_t i = 1; argv != nullptr && argv[i] != nullptr; ++i) {
        shell_argv.push_back(argv[i]);
      }
      shell_argv.push_back(nullptr);
      (void)::execve("/bin/sh", shell_argv.data(), envp);
      last_error = errno;
      if (errno == EACCES) saw_eacces = true;
    } else if (saved != ENOENT && saved != ENOTDIR && saved != EACCES &&
               saved != ELOOP && saved != ENAMETOOLONG) {
      errno = saved;
      return -1;
    }
    if (colon == std::string::npos) break;
    begin = colon + 1;
  }
  errno = saw_eacces ? EACCES : last_error;
  return -1;
}
#endif

void ignore_sigpipe_once() {
  static std::once_flag flag;
  std::call_once(flag, [] { ::signal(SIGPIPE, SIG_IGN); });
}

struct ExecVectors {
  std::vector<std::string> argv_storage;
  std::vector<char*> argv;
  std::vector<std::string> env_storage;
  std::vector<char*> envp;
};

// Build argv/envp in the parent (pre-fork) so the child only calls
// async-signal-safe functions between fork and exec.
bool build_exec_vectors(const SpawnOptions& options,
                        const std::vector<std::pair<std::string, std::string>>& effective_env,
                        ExecVectors& out) {
  out.argv_storage.push_back(options.executable);
  for (const std::string& arg : options.arguments) out.argv_storage.push_back(arg);
  out.argv.reserve(out.argv_storage.size() + 1);
  for (std::string& item : out.argv_storage) out.argv.push_back(item.data());
  out.argv.push_back(nullptr);
  out.env_storage.reserve(effective_env.size());
  for (const auto& [key, value] : effective_env) out.env_storage.push_back(key + "=" + value);
  out.envp.reserve(out.env_storage.size() + 1);
  for (std::string& item : out.env_storage) out.envp.push_back(item.data());
  out.envp.push_back(nullptr);
  return true;
}

void child_setup_or_die(const SpawnOptions& options, int error_write_fd) {
  if (!options.working_directory.empty() && chdir(options.working_directory.c_str()) != 0) {
    const int saved = errno;
    (void)!write(error_write_fd, &saved, sizeof(saved));
    _exit(127);
  }
}

int make_exec_error_pipe(int fds[2]) {
  if (pipe(fds) != 0) return -1;
  for (int i = 0; i < 2; ++i) {
    const int flags = fcntl(fds[i], F_GETFD);
    if (flags < 0 || fcntl(fds[i], F_SETFD, flags | FD_CLOEXEC) != 0) {
      close(fds[0]); close(fds[1]);
      return -1;
    }
  }
  return 0;
}

// Returns the child errno on exec/setup failure, 0 on successful exec
// (the write end is close-on-exec, so read returns 0), -1 on read error.
int read_exec_error(int read_fd) {
  int value = 0;
  std::size_t got = 0;
  char* cursor = reinterpret_cast<char*>(&value);
  while (got < sizeof(value)) {
    const ssize_t n = read(read_fd, cursor + got, sizeof(value) - got);
    if (n == 0) break;
    if (n < 0) { if (errno == EINTR) continue; return -1; }
    got += static_cast<std::size_t>(n);
  }
  if (got == sizeof(value)) return value;
  if (got == 0) return 0;
  return -1;
}

bool reap_if_exited(ProcessImpl& impl, bool blocking) {
  if (impl.reaped) return true;
  int status = 0;
  const pid_t result = waitpid(impl.platform.pid, &status, blocking ? 0 : WNOHANG);
  if (result <= 0) return false;
  impl.reaped = true;
  if (WIFEXITED(status)) {
    impl.exit_code = WEXITSTATUS(status);
  } else if (WIFSIGNALED(status)) {
    impl.exit_code = std::nullopt;
    impl.signaled = true;
    impl.terminating_signal = WTERMSIG(status);
  } else {
    impl.exit_code = status;
  }
  return true;
}

#if defined(__linux__)
std::vector<pid_t> collect_descendants(pid_t root) {
  std::map<pid_t, std::vector<pid_t>> children_of;
  DIR* proc = opendir("/proc");
  if (proc == nullptr) return {};
  while (dirent* entry = readdir(proc)) {
    const pid_t pid = static_cast<pid_t>(std::atoi(entry->d_name));
    if (pid <= 0) continue;
    const std::string path = "/proc/" + std::to_string(pid) + "/stat";
    FILE* file = std::fopen(path.c_str(), "r");
    if (file == nullptr) continue;
    char buffer[4096];
    const std::size_t read_count = std::fread(buffer, 1, sizeof(buffer) - 1, file);
    std::fclose(file);
    if (read_count == 0) continue;
    buffer[read_count] = '\0';
    const std::string line(buffer);
    const std::size_t close_paren = line.rfind(')');
    if (close_paren == std::string::npos) continue;
    std::istringstream fields(line.substr(close_paren + 1));
    char state = 0;
    long ppid = 0;
    if (!(fields >> state >> ppid)) continue;
    children_of[static_cast<pid_t>(ppid)].push_back(pid);
  }
  closedir(proc);
  std::vector<pid_t> order;
  std::set<pid_t> seen{root};
  std::queue<pid_t> frontier;
  frontier.push(root);
  while (!frontier.empty()) {
    const pid_t parent = frontier.front();
    frontier.pop();
    for (const pid_t child : children_of[parent]) {
      if (!seen.insert(child).second) continue;
      order.push_back(child);
      frontier.push(child);
    }
  }
  return order;
}
#else
std::vector<pid_t> collect_descendants(pid_t) { return {}; }
#endif

void close_fd(int& fd) {
  if (fd >= 0) close(fd);
  fd = -1;
}

}  // namespace

Pump::ReadFn make_pump_reader(const Platform& platform, StreamKind kind) {
  const int fd = kind == StreamKind::kStdout
                       ? (platform.stdout_fd >= 0 ? platform.stdout_fd : platform.master_fd)
                       : platform.stderr_fd;
  return [fd](std::string& chunk, std::string& error) -> bool {
    if (fd < 0) return false;
    char buffer[64 * 1024];
    for (;;) {
      const ssize_t n = read(fd, buffer, sizeof(buffer));
      if (n > 0) { chunk.assign(buffer, static_cast<std::size_t>(n)); return true; }
      if (n == 0) return false;
      if (errno == EINTR) continue;
      error = errno_message("read failed", errno);
      return false;
    }
  };
}

std::vector<std::pair<std::string, std::string>> platform_parent_environment() {
  std::vector<std::pair<std::string, std::string>> result;
  for (char** item = environ; item != nullptr && *item != nullptr; ++item) {
    const std::string entry(*item);
    const std::size_t eq = entry.find('=');
    if (eq != std::string::npos && eq > 0) {
      result.emplace_back(entry.substr(0, eq), entry.substr(eq + 1));
    }
  }
  return result;
}

Error platform_kill_single(ProcessImpl& impl, Signal signal) {
  if (impl.reaped) return Error{};
  if (impl.platform.pid <= 0) return make_error(ErrorCode::kTerminateFailed, "no live child");
  if (reap_if_exited(impl, false)) return Error{};
  const int sig = signal == Signal::kTerminate ? SIGTERM : SIGKILL;
  if (::kill(impl.platform.pid, sig) != 0 && errno != ESRCH) {
    return make_error(ErrorCode::kTerminateFailed, errno_message("kill failed", errno));
  }
  if (signal == Signal::kTerminate) {
    // SIGTERM can be caught or ignored; bound the reap wait instead of
    // hanging forever (SIGKILL below cannot be caught).
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
    while (!reap_if_exited(impl, false)) {
      if (std::chrono::steady_clock::now() >= deadline) {
        return make_error(ErrorCode::kTimeout, "child did not exit after SIGTERM");
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return Error{};
  }
  if (!reap_if_exited(impl, true)) {
    return make_error(ErrorCode::kTerminateFailed, "child did not exit after kill");
  }
  return Error{};
}

Error platform_cancel_graceful(ProcessImpl& impl, int grace_ms) {
  if (impl.reaped) return Error{};
  if (impl.platform.pid <= 0) return make_error(ErrorCode::kTerminateFailed, "no live child");
  if (reap_if_exited(impl, false)) return Error{};
  impl.signaled = true;
  if (::kill(-impl.platform.pid, SIGTERM) != 0 && errno == ESRCH) {
    (void)::kill(impl.platform.pid, SIGTERM);
  }
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(grace_ms);
  while (!reap_if_exited(impl, false)) {
    if (std::chrono::steady_clock::now() >= deadline) {
      return make_error(ErrorCode::kTimeout, "process did not exit within the cancel grace period");
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return Error{};
}

Error platform_spawn_pipe(ProcessImpl& impl, const SpawnOptions& options) {
  ignore_sigpipe_once();
  ExecVectors vectors;
  build_exec_vectors(options, impl.effective_env, vectors);
  int stdin_pipe[2] = {-1, -1};
  int stdout_pipe[2] = {-1, -1};
  int stderr_pipe[2] = {-1, -1};
  int error_pipe[2] = {-1, -1};
  auto cleanup = [&] {
    for (int* pair : {stdin_pipe, stdout_pipe, stderr_pipe, error_pipe}) {
      if (pair[0] >= 0) close(pair[0]);
      if (pair[1] >= 0) close(pair[1]);
      pair[0] = pair[1] = -1;
    }
  };
  if (pipe(stdin_pipe) != 0 || pipe(stdout_pipe) != 0 ||
      (!options.merge_stderr_to_stdout && pipe(stderr_pipe) != 0) ||
      make_exec_error_pipe(error_pipe) != 0) {
    const int saved = errno; cleanup();
    return make_error(ErrorCode::kSpawnFailed, errno_message("pipe failed", saved));
  }
  // Ignored streams connect the child end to /dev/null; the parent keeps
  // no fd for them (-1 in the pair slots below).
  auto open_null_or_fail = [&](int flags, int& fd) -> bool {
    fd = open("/dev/null", flags);
    return fd >= 0;
  };
  if (options.ignore_stdin) {
    close(stdin_pipe[0]); close(stdin_pipe[1]);
    stdin_pipe[0] = stdin_pipe[1] = -1;
    if (!open_null_or_fail(O_RDONLY, stdin_pipe[0])) {
      const int saved = errno; cleanup();
      return make_error(ErrorCode::kSpawnFailed, errno_message("open /dev/null failed", saved));
    }
  }
  if (options.ignore_stdout) {
    close(stdout_pipe[0]); close(stdout_pipe[1]);
    stdout_pipe[0] = stdout_pipe[1] = -1;
    if (!open_null_or_fail(O_WRONLY, stdout_pipe[1])) {
      const int saved = errno; cleanup();
      return make_error(ErrorCode::kSpawnFailed, errno_message("open /dev/null failed", saved));
    }
  }
  if (!options.merge_stderr_to_stdout && options.ignore_stderr) {
    close(stderr_pipe[0]); close(stderr_pipe[1]);
    stderr_pipe[0] = stderr_pipe[1] = -1;
    if (!open_null_or_fail(O_WRONLY, stderr_pipe[1])) {
      const int saved = errno; cleanup();
      return make_error(ErrorCode::kSpawnFailed, errno_message("open /dev/null failed", saved));
    }
  }
  const pid_t pid = fork();
  if (pid < 0) {
    const int saved = errno; cleanup();
    return make_error(ErrorCode::kSpawnFailed, errno_message("fork failed", saved));
  }
  if (pid == 0) {
    if (options.detached.value_or(true)) (void)setpgid(0, 0);
    if (dup2(stdin_pipe[0], STDIN_FILENO) < 0 || dup2(stdout_pipe[1], STDOUT_FILENO) < 0 ||
        dup2(options.merge_stderr_to_stdout ? stdout_pipe[1] : stderr_pipe[1], STDERR_FILENO) < 0) {
      const int saved = errno;
      (void)!write(error_pipe[1], &saved, sizeof(saved));
      _exit(127);
    }
    const int fds_to_close[] = {stdin_pipe[0], stdin_pipe[1], stdout_pipe[0], stdout_pipe[1],
                                stderr_pipe[0], stderr_pipe[1], error_pipe[0]};
    for (const int fd : fds_to_close) if (fd > STDERR_FILENO) close(fd);
    child_setup_or_die(options, error_pipe[1]);
    execvpe(vectors.argv_storage[0].c_str(), vectors.argv.data(), vectors.envp.data());
    const int saved = errno;
    (void)!write(error_pipe[1], &saved, sizeof(saved));
    _exit(127);
  }
  impl.platform.pid = pid;
  impl.pid = static_cast<std::int64_t>(pid);
  if (options.detached.value_or(true)) (void)setpgid(pid, pid);
  close(stdin_pipe[0]); close(stdout_pipe[1]);
  if (!options.merge_stderr_to_stdout) close(stderr_pipe[1]);
  close(error_pipe[1]);
  const int exec_error = read_exec_error(error_pipe[0]);
  close(error_pipe[0]);
  if (exec_error > 0) {
    int status = 0;
    (void)waitpid(pid, &status, 0);
    close(stdin_pipe[1]); close(stdout_pipe[0]);
    if (!options.merge_stderr_to_stdout) close(stderr_pipe[0]);
    impl.platform.pid = 0;
    impl.pid = 0;
    return make_error(ErrorCode::kSpawnFailed, errno_message("exec failed", exec_error));
  }
  impl.platform.stdin_fd = stdin_pipe[1];
  impl.platform.stdout_fd = stdout_pipe[0];
  impl.platform.stderr_fd = options.merge_stderr_to_stdout ? -1 : stderr_pipe[0];
  return Error{};
}

Error platform_spawn_pty(ProcessImpl& impl, const PtyOptions& options) {
  ignore_sigpipe_once();
  ExecVectors vectors;
  build_exec_vectors(options.spawn, impl.effective_env, vectors);
  int error_pipe[2] = {-1, -1};
  if (make_exec_error_pipe(error_pipe) != 0) {
    return make_error(ErrorCode::kPtyUnavailable, errno_message("pipe failed", errno));
  }
  struct winsize window_size {};
  window_size.ws_col = options.columns;
  window_size.ws_row = options.rows;
  const pid_t pid = forkpty(&impl.platform.master_fd, nullptr, nullptr, &window_size);
  if (pid < 0) {
    const int saved = errno;
    close(error_pipe[0]); close(error_pipe[1]);
    return make_error(ErrorCode::kPtyUnavailable, errno_message("forkpty failed", saved));
  }
  if (pid == 0) {
    close(error_pipe[0]);
    child_setup_or_die(options.spawn, error_pipe[1]);
    execvpe(vectors.argv_storage[0].c_str(), vectors.argv.data(), vectors.envp.data());
    const int saved = errno;
    (void)!write(error_pipe[1], &saved, sizeof(saved));
    _exit(127);
  }
  impl.platform.pid = pid;
  impl.pid = static_cast<std::int64_t>(pid);
  close(error_pipe[1]);
  const int exec_error = read_exec_error(error_pipe[0]);
  close(error_pipe[0]);
  if (exec_error > 0) {
    int status = 0;
    (void)waitpid(pid, &status, 0);
    close(impl.platform.master_fd);
    impl.platform.master_fd = -1;
    impl.platform.pid = 0;
    impl.pid = 0;
    return make_error(ErrorCode::kSpawnFailed, errno_message("exec failed", exec_error));
  }
  // stdout_fd stays -1 for PTY: the master fd is the single stream and
  // is owned (and closed) exactly once through master_fd.
  impl.platform.stdout_fd = -1;
  impl.platform.stderr_fd = -1;
  return Error{};
}

bool platform_running(const ProcessImpl& impl) {
  if (impl.platform.pid <= 0) return false;
  // WNOWAIT peeks at the exit event without reaping it: the status stays
  // available for reap_if_exited(), so probing can never lose the exit
  // state (a reaping probe followed by wait() would hang forever).
  siginfo_t info{};
  const int rc = waitid(P_PID, static_cast<id_t>(impl.platform.pid), &info,
                        WEXITED | WNOHANG | WNOWAIT);
  return rc == 0 && info.si_pid == 0;
}

WaitResult platform_wait(ProcessImpl& impl, int timeout_ms) {
  WaitResult result;
  if (impl.reaped) {
    result.status = WaitStatus::kExited;
    result.exit_code = impl.exit_code;
    result.terminating_signal = impl.terminating_signal;
    return result;
  }
  const auto deadline = timeout_ms < 0
      ? std::chrono::steady_clock::time_point::max()
      : std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  for (;;) {
    if (reap_if_exited(impl, false)) break;
    if (std::chrono::steady_clock::now() >= deadline) {
      result.status = WaitStatus::kTimeout;
      result.error = make_error(ErrorCode::kTimeout, "process did not exit within the timeout");
      return result;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  result.status = WaitStatus::kExited;
  result.exit_code = impl.exit_code;
  result.terminating_signal = impl.terminating_signal;
  return result;
}

Error platform_terminate_tree(ProcessImpl& impl) {
  if (impl.reaped) return Error{};
  if (impl.platform.pid <= 0) return make_error(ErrorCode::kTerminateFailed, "no live child");
  if (reap_if_exited(impl, false)) return Error{};
  std::vector<pid_t> descendants = collect_descendants(impl.platform.pid);
  std::reverse(descendants.begin(), descendants.end());
  for (const pid_t pid : descendants) (void)kill(pid, SIGKILL);
  (void)kill(-impl.platform.pid, SIGKILL);
  (void)kill(impl.platform.pid, SIGKILL);
  if (!reap_if_exited(impl, true)) {
    return make_error(ErrorCode::kTerminateFailed, "child did not exit after SIGKILL");
  }
  return Error{};
}

Error platform_resize_pty(ProcessImpl& impl, std::uint16_t columns, std::uint16_t rows) {
  if (impl.platform.master_fd < 0) {
    return make_error(ErrorCode::kPtyUnavailable, "no PTY master fd");
  }
  struct winsize window_size {};
  window_size.ws_col = columns;
  window_size.ws_row = rows;
  if (ioctl(impl.platform.master_fd, TIOCSWINSZ, &window_size) != 0) {
    return make_error(ErrorCode::kIoFailed, errno_message("TIOCSWINSZ failed", errno));
  }
  return Error{};
}

Error platform_write_stdin(ProcessImpl& impl, std::string_view bytes) {
  const int fd = impl.is_pty ? impl.platform.master_fd : impl.platform.stdin_fd;
  if (fd < 0) return make_error(ErrorCode::kIoFailed, "stdin is closed");
  std::size_t offset = 0;
  while (offset < bytes.size()) {
    const ssize_t n = write(fd, bytes.data() + offset, bytes.size() - offset);
    if (n < 0) {
      if (errno == EINTR) continue;
      if (errno == EPIPE) return Error{};  // child gone: drop silently
      return make_error(ErrorCode::kIoFailed, errno_message("write failed", errno));
    }
    offset += static_cast<std::size_t>(n);
  }
  return Error{};
}

void platform_close_stdin(ProcessImpl& impl) {
  if (impl.is_pty) {
    // No separate stdin fd exists on a PTY master; deliver VEOF (Ctrl-D)
    // so a cooked-mode reader sees end-of-input. In raw mode this byte is
    // ordinary data (registered difference, docs/platform-differences.md).
    if (impl.platform.master_fd >= 0) {
      const char eof_char = 4;
      (void)!write(impl.platform.master_fd, &eof_char, 1);
    }
    return;
  }
  close_fd(impl.platform.stdin_fd);
}

void platform_dispose_streams(ProcessImpl&) {}

void platform_release_handles(ProcessImpl& impl) {
  close_fd(impl.platform.stdin_fd);
  close_fd(impl.platform.stdout_fd);
  close_fd(impl.platform.stderr_fd);
  close_fd(impl.platform.master_fd);
}

}  // namespace zeta::process
