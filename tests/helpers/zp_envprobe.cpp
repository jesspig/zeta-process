// Test helper: for each argv name print "NAME=value" or "NAME=<unset>".
#define _CRT_SECURE_NO_WARNINGS
#include <cstdio>
#include <cstdlib>
#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#endif
int main(int argc, char** argv) {
#if defined(_WIN32)
  _setmode(_fileno(stdout), _O_BINARY);
#endif
  for (int i = 1; i < argc; ++i) {
    const char* value = std::getenv(argv[i]);
    std::printf("%s=%s\n", argv[i], value != nullptr ? value : "<unset>");
  }
  std::fflush(stdout);
  return 0;
}
