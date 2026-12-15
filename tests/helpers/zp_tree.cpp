// Test helper: spawn a long-sleeping grandchild (argv[1] = its executable,
// argv[2] = its sleep seconds), print "GC <pid>" to stdout, then sleep
// argv[3] seconds itself. Used to prove terminate_tree kills descendants.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <unistd.h>
#include <sys/wait.h>
#endif

int main(int argc, char** argv) {
  const std::string grandchild = argc > 1 ? argv[1] : "zp_sleep";
  const std::string seconds = argc > 2 ? argv[2] : "60";
  const int self_seconds = argc > 3 ? std::atoi(argv[3]) : 60;
  long long grandchild_pid = -1;
#if defined(_WIN32)
  {
    std::wstring cmd = L"\"" + std::wstring(grandchild.begin(), grandchild.end()) + L"\" " +
                       std::wstring(seconds.begin(), seconds.end());
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION info{};
    if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &startup, &info)) {
      grandchild_pid = info.dwProcessId;
      CloseHandle(info.hProcess);
      CloseHandle(info.hThread);
    }
  }
#else
  {
    const pid_t pid = fork();
    if (pid == 0) {
      execlp(grandchild.c_str(), grandchild.c_str(), seconds.c_str(), static_cast<char*>(nullptr));
      _exit(127);
    }
    grandchild_pid = pid;
    (void)waitpid(pid, nullptr, WNOHANG);
  }
#endif
  std::printf("GC %lld\n", grandchild_pid);
  std::fflush(stdout);
  std::this_thread::sleep_for(std::chrono::seconds(self_seconds));
  return 0;
}
