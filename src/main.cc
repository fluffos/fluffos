// In mainlib.cc
#include <cstdio>
#include <exception>

extern "C" {
int driver_main(int argc, char** argv);
}
int main(int argc, char** argv) {
  try {
    return driver_main(argc, argv);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "Fatal error: %s\n", e.what());
    return 1;
  } catch (...) {
    std::fprintf(stderr, "Fatal unknown error.\n");
    return 1;
  }
}