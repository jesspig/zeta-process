// Test helper: sleep argv[1] seconds (default 30), exit 0.
#include <chrono>
#include <cstdlib>
#include <thread>
int main(int argc, char** argv) {
  const int seconds = argc > 1 ? std::atoi(argv[1]) : 30;
  std::this_thread::sleep_for(std::chrono::seconds(seconds));
  return 0;
}
