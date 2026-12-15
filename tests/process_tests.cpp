// zeta-process behaviour tests. Each scenario is registered as its own
// ctest case so a failure points at exactly one contract point:
//   exit_code, spawn_failure, big_output, big_output_stderr,
//   bidirectional, pty_echo_resize, kill_tree, timeout_cancel,
//   handle_leak, idempotent_release.
// Helpers (zp_*) are tiny child programs built next to this binary.

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "zeta_process/process.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dirent.h>
#include <signal.h>
#include <unistd.h>
#endif

namespace zp = zeta::process;

namespace {

int g_failures = 0;
std::string g_helper_dir;

void expect(bool condition, const std::string& what) {
  if (!condition) {
    std::printf("FAIL: %s\n", what.c_str());
    ++g_failures;
  } else {
    std::printf("ok: %s\n", what.c_str());
  }
}

std::string helper(const char* name) {
#ifdef _WIN32
  return g_helper_dir + "\\" + name + ".exe";
#else
  return g_helper_dir + "/" + name;
#endif
}

unsigned char pattern_byte(std::size_t i) { return static_cast<unsigned char>((i * 31 + 7) & 0xFF); }
unsigned char echo_byte(std::size_t i) { return static_cast<unsigned char>((i * 17 + 3) & 0xFF); }

bool matches_pattern(const std::string& data, std::size_t total) {
  if (data.size() != total) return false;
  for (std::size_t i = 0; i < total; ++i) {
    if (static_cast<unsigned char>(data[i]) != pattern_byte(i)) return false;
  }
  return true;
}

// Accumulate stdout until `needle` appears or the deadline passes.
std::string accumulate_until(zp::Process& process, const std::string& needle, int deadline_ms) {
  std::string accumulated;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(deadline_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    if (accumulated.find(needle) != std::string::npos) break;
    std::string chunk;
    const zp::ReadStatus status = process.read_stdout(chunk, 500);
    if (status == zp::ReadStatus::kData) { accumulated += chunk; continue; }
    if (status == zp::ReadStatus::kEof || status == zp::ReadStatus::kError) break;
  }
  return accumulated;
}

bool pid_alive(std::int64_t pid) {
#if defined(_WIN32)
  HANDLE handle = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
  if (handle == nullptr) return false;
  const bool alive = WaitForSingleObject(handle, 0) != WAIT_OBJECT_0;
  CloseHandle(handle);
  return alive;
#else
  if (pid <= 0) return false;
  return ::kill(static_cast<pid_t>(pid), 0) == 0;
#endif
}

bool wait_pid_dead(std::int64_t pid, int deadline_ms) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(deadline_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    if (!pid_alive(pid)) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  return !pid_alive(pid);
}

std::int64_t handle_count() {
#if defined(_WIN32)
  DWORD count = 0;
  return GetProcessHandleCount(GetCurrentProcess(), &count) ? static_cast<std::int64_t>(count) : -1;
#else
  DIR* dir = opendir("/proc/self/fd");
  if (dir == nullptr) return -1;
  std::int64_t count = 0;
  while (readdir(dir) != nullptr) ++count;
  closedir(dir);
  return count;
#endif
}

zp::Result<zp::Process> spawn_helper(const char* name, std::vector<std::string> args) {
  zp::SpawnOptions options;
  options.executable = helper(name);
  options.arguments = std::move(args);
  return zp::Process::spawn_pipe(options);
}

int scenario_exit_code() {
  auto spawned = spawn_helper("zp_exitcode", {"42"});
  expect(spawned.ok(), "spawn zp_exitcode 42");
  if (!spawned) return g_failures;
  zp::Process process(std::move(spawned.value()));
  expect(process.pid() > 0, "pid assigned");
  expect(process.running(), "running before wait");
  const zp::WaitResult waited = process.wait();
  expect(waited.status == zp::WaitStatus::kExited, "wait reports exited");
  expect(waited.exit_code == 42, "exit code 42 reaped");
  expect(!process.running(), "not running after wait");
  const zp::WaitResult again = process.wait(0);
  expect(again.status == zp::WaitStatus::kExited && again.exit_code == 42, "second wait returns cached code");
  auto zero = spawn_helper("zp_exitcode", {"0"});
  expect(zero.ok() && zero.value().wait().exit_code == 0, "exit code 0 reaped");
  return g_failures;
}

int scenario_spawn_failure() {
  zp::SpawnOptions missing;
  missing.executable = helper("definitely_missing_zp_binary");
  auto bad = zp::Process::spawn_pipe(missing);
  expect(!bad.ok(), "missing executable rejected");
  expect(!bad.ok() && bad.error().code == zp::ErrorCode::kSpawnFailed, "structured E-PROC-01 spawn error");
  zp::SpawnOptions bad_cwd;
  bad_cwd.executable = helper("zp_exitcode");
  bad_cwd.arguments = {"0"};
  bad_cwd.working_directory = helper("no_such_directory_zp");
  auto bad2 = zp::Process::spawn_pipe(bad_cwd);
  expect(!bad2.ok(), "nonexistent working directory rejected");
  zp::SpawnOptions empty;
  auto bad3 = zp::Process::spawn_pipe(empty);
  expect(!bad3.ok() && bad3.error().code == zp::ErrorCode::kInvalidArgument, "empty executable is invalid argument");
  return g_failures;
}

std::string read_all_on_thread(zp::Process& process, bool stderr_stream) {
  std::string data;
  std::string chunk;
  for (;;) {
    const zp::ReadStatus status = stderr_stream ? process.read_stderr(chunk) : process.read_stdout(chunk);
    if (status != zp::ReadStatus::kData) break;
    data += chunk;
  }
  return data;
}

int scenario_big_output() {
  const std::size_t total = 4 * 1024 * 1024 + 12345;
  auto spawned = spawn_helper("zp_bigout", {std::to_string(total), "7"});
  expect(spawned.ok(), "spawn zp_bigout");
  if (!spawned) return g_failures;
  zp::Process process(std::move(spawned.value()));
  std::string received;
  std::thread reader([&] { received = read_all_on_thread(process, false); });
  const zp::WaitResult waited = process.wait(30000);
  reader.join();
  expect(waited.status == zp::WaitStatus::kExited && waited.exit_code == 7, "big output exit code 7");
  expect(matches_pattern(received, total), "4MiB+ output byte-exact, no deadlock");
  // Merged stderr: err bytes land on the stdout pump, stderr reads EOF.
  zp::SpawnOptions merged;
  merged.executable = helper("zp_bigout");
  merged.arguments = {"262144", "5", "err"};
  merged.merge_stderr_to_stdout = true;
  auto merged_spawn = zp::Process::spawn_pipe(merged);
  expect(merged_spawn.ok(), "spawn merged zp_bigout");
  if (!merged_spawn) return g_failures;
  zp::Process merged_process(std::move(merged_spawn.value()));
  const std::string merged_data = merged_process.read_stdout_all();
  expect(matches_pattern(merged_data, 262144), "merged stderr readable on stdout");
  std::string stray;
  expect(merged_process.read_stderr(stray) == zp::ReadStatus::kEof, "merged stderr pump is EOF");
  expect(merged_process.wait().exit_code == 5, "merged exit code 5");
  return g_failures;
}

int scenario_big_output_stderr() {
  const std::size_t total = 1024 * 1024 + 777;
  auto spawned = spawn_helper("zp_bigout", {std::to_string(total), "3", "err"});
  expect(spawned.ok(), "spawn zp_bigout err");
  if (!spawned) return g_failures;
  zp::Process process(std::move(spawned.value()));
  std::string received;
  std::thread reader([&] { received = read_all_on_thread(process, true); });
  const zp::WaitResult waited = process.wait(30000);
  reader.join();
  expect(waited.exit_code == 3, "stderr big output exit code 3");
  expect(matches_pattern(received, total), "1MiB stderr byte-exact");
  std::string out;
  expect(process.read_stdout(out) == zp::ReadStatus::kEof, "stdout EOF while stderr carried data");
  return g_failures;
}

int scenario_bidirectional() {
  const std::size_t total = 1024 * 1024;
  std::string payload(total, '\0');
  for (std::size_t i = 0; i < total; ++i) payload[i] = static_cast<char>(echo_byte(i));
  zp::SpawnOptions options;
  options.executable = helper("zp_echo");
  options.stream_buffer_capacity = 64 * 1024;  // force pump backpressure
  auto spawned = zp::Process::spawn_pipe(options);
  expect(spawned.ok(), "spawn zp_echo");
  if (!spawned) return g_failures;
  zp::Process process(std::move(spawned.value()));
  bool write_ok = false;
  std::thread writer([&] {
    bool ok = true;
    for (std::size_t offset = 0; offset < payload.size() && ok;) {
      const std::size_t chunk = std::min<std::size_t>(payload.size() - offset, 8192);
      ok = process.write_stdin(std::string_view(payload).substr(offset, chunk)).ok();
      offset += chunk;
    }
    write_ok = ok;
  });
  std::string received;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
  while (received.size() < total && std::chrono::steady_clock::now() < deadline) {
    std::string chunk;
    if (process.read_stdout(chunk, 1000) == zp::ReadStatus::kData) received += chunk;
  }
  writer.join();
  expect(write_ok, "1MiB stdin written while output drained");
  expect(received == payload, "bidirectional 1MiB byte-exact under backpressure");
  expect(process.close_stdin().ok(), "close stdin");
  const zp::WaitResult waited = process.wait(10000);
  expect(waited.status == zp::WaitStatus::kExited && waited.exit_code == 0, "echo exits 0 at EOF");
  return g_failures;
}

int scenario_pty_echo_resize() {
  zp::PtyOptions options;
  options.spawn.executable = helper("zp_pty_probe");
  options.columns = 80;
  options.rows = 24;
  auto spawned = zp::Process::spawn_pty(options);
  expect(spawned.ok(), "spawn PTY probe");
  if (!spawned) return g_failures;
  zp::Process process(std::move(spawned.value()));
  expect(process.is_pty(), "session reports PTY");
  std::string seen = accumulate_until(process, "READY", 10000);
  expect(seen.find("READY") != std::string::npos, "PTY banner READY");
  expect(process.write_stdin("ping-pty\r").ok(), "write line to PTY");
  seen += accumulate_until(process, "GOT:ping-pty", 10000);
  expect(seen.find("GOT:ping-pty") != std::string::npos, "PTY line round-trip (echo + reply)");
  // Initial size query.
  bool size_ok = false;
  for (int attempt = 0; attempt < 20 && !size_ok; ++attempt) {
    if (!process.write_stdin("SIZE?\r").ok()) break;
    seen += accumulate_until(process, "SIZE 80 24", 500);
    size_ok = seen.find("SIZE 80 24") != std::string::npos;
  }
  expect(size_ok, "initial PTY size 80x24");
  expect(process.resize_pty(120, 40).ok(), "resize PTY to 120x40");
  bool resized = false;
  for (int attempt = 0; attempt < 40 && !resized; ++attempt) {
    if (!process.write_stdin("SIZE?\r").ok()) break;
    seen += accumulate_until(process, "SIZE 120 40", 500);
    resized = seen.find("SIZE 120 40") != std::string::npos;
  }
  expect(resized, "PTY size 120x40 observed after resize");
  expect(process.write_stdin("QUIT\r").ok(), "write QUIT");
  const zp::WaitResult waited = process.wait(10000);
  expect(waited.status == zp::WaitStatus::kExited && waited.exit_code == 0, "PTY probe exits 0 on QUIT");
  return g_failures;
}

int scenario_kill_tree() {
  auto spawned = spawn_helper("zp_tree", {helper("zp_sleep"), "60", "60"});
  expect(spawned.ok(), "spawn zp_tree");
  if (!spawned) return g_failures;
  zp::Process process(std::move(spawned.value()));
  const std::string banner = accumulate_until(process, "GC ", 10000);
  const std::size_t pos = banner.find("GC ");
  expect(pos != std::string::npos, "grandchild pid announced");
  std::int64_t grandchild = -1;
  if (pos != std::string::npos) grandchild = std::atoll(banner.c_str() + pos + 3);
  expect(grandchild > 0 && grandchild != process.pid(), "distinct grandchild pid");
  expect(pid_alive(grandchild), "grandchild alive before kill");
  expect(process.terminate_tree().ok(), "terminate_tree succeeds");
  const zp::WaitResult waited = process.wait(0);
  expect(waited.status == zp::WaitStatus::kExited, "root reaped by terminate_tree");
  expect(wait_pid_dead(grandchild, 10000), "grandchild dead after kill_tree");
  expect(process.terminate_tree().ok(), "terminate_tree idempotent after exit");
  return g_failures;
}

int scenario_timeout_cancel() {
  auto spawned = spawn_helper("zp_sleep", {"30"});
  expect(spawned.ok(), "spawn zp_sleep");
  if (!spawned) return g_failures;
  zp::Process process(std::move(spawned.value()));
  const zp::WaitResult timed = process.wait(300);
  expect(timed.status == zp::WaitStatus::kTimeout, "bounded wait times out");
  expect(process.running(), "child survives timed-out wait");
  expect(process.cancel().ok(), "cancel succeeds");
  const zp::WaitResult waited = process.wait(10000);
  expect(waited.status == zp::WaitStatus::kExited, "child reaped after cancel");
  expect(!process.running(), "not running after cancel");
  return g_failures;
}

int scenario_handle_leak() {
  // Warm up every exercised path once before measuring: the PTY (ConPTY) and
  // sleep/cancel paths lazily create handles (console subsystem, process
  // snapshot machinery) that would otherwise be counted as growth by the
  // first measured cycles. Same shapes as the loop bodies below.
  {
    auto warm = spawn_helper("zp_bigout", {"65536", "0"});
    if (warm) {
      zp::Process process(std::move(warm.value()));
      (void)process.read_stdout_all();
      (void)process.wait();
    }
  }
  {
    zp::PtyOptions options;
    options.spawn.executable = helper("zp_pty_probe");
    auto warm = zp::Process::spawn_pty(options);
    if (warm) {
      zp::Process process(std::move(warm.value()));
      (void)accumulate_until(process, "READY", 10000);
      (void)process.write_stdin("QUIT\r");
      (void)process.wait(10000);
    }
  }
  {
    auto warm = spawn_helper("zp_sleep", {"30"});
    if (warm) {
      zp::Process process(std::move(warm.value()));
      (void)process.cancel();
    }
  }
  const std::int64_t baseline = handle_count();
  expect(baseline > 0, "baseline handle count readable");
  for (int cycle = 0; cycle < 30; ++cycle) {
    if (cycle % 3 == 0) {
      auto spawned = spawn_helper("zp_bigout", {"65536", "0"});
      if (!spawned) { expect(false, "leak cycle pipe spawn"); continue; }
      zp::Process process(std::move(spawned.value()));
      (void)process.read_stdout_all();
      (void)process.wait();
    } else if (cycle % 3 == 1) {
      zp::PtyOptions options;
      options.spawn.executable = helper("zp_pty_probe");
      auto spawned = zp::Process::spawn_pty(options);
      if (!spawned) { expect(false, "leak cycle PTY spawn"); continue; }
      zp::Process process(std::move(spawned.value()));
      (void)accumulate_until(process, "READY", 10000);
      (void)process.write_stdin("QUIT\r");
      (void)process.wait(10000);
    } else {
      auto spawned = spawn_helper("zp_sleep", {"30"});
      if (!spawned) { expect(false, "leak cycle sleep spawn"); continue; }
      zp::Process process(std::move(spawned.value()));
      (void)process.cancel();
    }
  }
  const std::int64_t after = handle_count();
  std::printf("handles: baseline=%lld after=%lld\n",
              static_cast<long long>(baseline), static_cast<long long>(after));
  expect(after >= 0 && after <= baseline + 4, "no handle/fd growth over 30 cycles");
  return g_failures;
}

int scenario_idempotent_release() {
  auto spawned = spawn_helper("zp_exitcode", {"9"});
  expect(spawned.ok(), "spawn for release test");
  if (!spawned) return g_failures;
  zp::Process process(std::move(spawned.value()));
  expect(process.wait().exit_code == 9, "exit code 9");
  process.close();
  process.close();
  expect(true, "double close is harmless");
  zp::Process moved(std::move(process));
  expect(!process.valid() && process.pid() == 0, "moved-from process is empty");
  process.close();
  std::int64_t orphan_pid = -1;
  {
    auto sleeper = spawn_helper("zp_sleep", {"30"});
    expect(sleeper.ok(), "spawn sleeper for destructor test");
    if (sleeper) {
      zp::Process scoped(std::move(sleeper.value()));
      orphan_pid = scoped.pid();
    }  // destructor must terminate the tree
  }
  expect(orphan_pid > 0 && wait_pid_dead(orphan_pid, 10000), "destructor terminates still-running child");
  zp::Process empty;
  empty.close();
  expect(!empty.valid() && !empty.running(), "default-constructed process is inert");
  return g_failures;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) {
    std::printf("usage: %s <scenario> <helper-dir>\n", argv[0]);
    return 2;
  }
  g_helper_dir = argv[2];
  const std::string scenario = argv[1];
  struct Case { const char* name; int (*run)(); };
  const Case cases[] = {
      {"exit_code", scenario_exit_code},
      {"spawn_failure", scenario_spawn_failure},
      {"big_output", scenario_big_output},
      {"big_output_stderr", scenario_big_output_stderr},
      {"bidirectional", scenario_bidirectional},
      {"pty_echo_resize", scenario_pty_echo_resize},
      {"kill_tree", scenario_kill_tree},
      {"timeout_cancel", scenario_timeout_cancel},
      {"handle_leak", scenario_handle_leak},
      {"idempotent_release", scenario_idempotent_release},
  };
  for (const Case& c : cases) {
    if (scenario == c.name) {
      std::printf("scenario: %s\n", c.name);
      const int failures = c.run();
      std::printf("%s: %d failure(s)\n", c.name, failures);
      return failures == 0 ? 0 : 1;
    }
  }
  std::printf("unknown scenario: %s\n", scenario.c_str());
  return 2;
}
