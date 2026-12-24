// the road importer alone (kraken_doa --roads-import); its progress lines, 250 ms apart in the
// receiver, come 100 x faster
#include "roads_import.hpp"
#include <cstring>
#include <ctime>
extern "C" int nanosleep(const timespec* t, timespec* left) {
    const long long ns = (t->tv_sec * 1000000000LL + t->tv_nsec) / 100;
    const timespec s{static_cast<time_t>(ns / 1000000000), static_cast<long>(ns % 1000000000)};
    return clock_nanosleep(CLOCK_MONOTONIC, 0, &s, left);
}
int main(int argc, char** argv) {
    return argc > 1 && std::strcmp(argv[1], "--roads-import") == 0 ? roads_import_main(argc, argv) : 1;
}
