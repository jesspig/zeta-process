// Test helper: print "PID <pid> PGID <pgid>" (PGID 0 on Windows builds
// where process-group membership is not probed).
#include <cstdio>
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
int main() {
  std::printf("PID %lu PGID 0\n", static_cast<unsigned long>(GetCurrentProcessId()));
  return 0;
}
#else
#include <unistd.h>
int main() {
  std::printf("PID %ld PGID %ld\n", static_cast<long>(getpid()), static_cast<long>(getpgid(0)));
  return 0;
}
#endif
