// Runs one LLVMFuzzerTestOneInput target over files and over seeded mutations
// of them (g++ needs no libFuzzer for it; the targets also build with
// clang++ -fsanitize=fuzzer,address,undefined).
//   <exe> <seed> <mutations> <dir for a failing input> <file>...
// An input that crashes or takes longer than its limit is kept as
// <dir>/failed-<name>.
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <random>
#include <sstream>
#include <string>
#include <unistd.h>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size);
extern "C" int LLVMFuzzerInitialize(int*, char***) __attribute__((weak));
extern "C" void __sanitizer_set_death_callback(void (*)()) __attribute__((weak));

namespace {
std::string cur, keep_as, what;
constexpr unsigned LIMIT_S = 60;   // one input takes milliseconds; a loaded machine must not trip it

void keep() {
    const int fd = ::open(keep_as.c_str(), O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (fd < 0) return;
    if (::write(fd, cur.data(), cur.size()) < 0) {}
    ::close(fd);
}
void on_signal(int s) {
    keep();
    const char* m = s == SIGALRM ? "driver: an input is still running after 60 s\n" : "driver: killed by a signal\n";
    if (::write(2, m, strlen(m)) < 0) {}
    _exit(s == SIGALRM ? 3 : 4);
}
void one(const std::string& in) {
    cur = in;
    alarm(LIMIT_S);
    // (a copy of exactly the input's size: a read past its end is seen)
    std::vector<uint8_t> v(in.begin(), in.end());
    LLVMFuzzerTestOneInput(v.data(), v.size());
    alarm(0);
}
}  // namespace

int main(int argc, char** argv) {
    if (argc < 5) return 2;
    if (LLVMFuzzerInitialize) LLVMFuzzerInitialize(&argc, &argv);
    std::mt19937_64 rng(strtoull(argv[1], nullptr, 10));
    const long runs = atol(argv[2]);
    const std::string dir = argv[3];
    std::vector<std::string> seeds;
    signal(SIGALRM, on_signal);
    signal(SIGSEGV, on_signal);
    signal(SIGABRT, on_signal);
    if (__sanitizer_set_death_callback) {
        signal(SIGSEGV, SIG_DFL);
        signal(SIGABRT, SIG_DFL);
        __sanitizer_set_death_callback(keep);
    }
    for (int i = 4; i < argc; i++) {
        std::ifstream f(argv[i], std::ios::binary);
        std::stringstream ss;
        ss << f.rdbuf();
        seeds.push_back(ss.str());
        const std::string p = argv[i];
        what = p.substr(p.rfind('/') + 1);
        keep_as = dir + "/failed-" + what;
        one(seeds.back());
    }
    keep_as = dir + "/failed-mutation";
    static const uint64_t odd[] = {0, 1, 0x7f, 0x80, 0xff, 0x7fff, 0x8000, 0xffff, 0x7fffffff, 0x80000000u, 0xffffffffu,
                                   0x7fffffffffffffffULL, 0x8000000000000000ULL, 0xffffffffffffffffULL, 0xfffffffffffffe00ULL};
    static const char* const tok[] = {"-1", "1e999", "-1e999", "nan", "1e18", "18446744073709551615", "99999999999999999999",
                                      "null", "{}", "[]", "\"\"", "true", "\\u0000", "\\ud800", "..", "/", "\\", "\n", "\t", "%n"};
    for (long k = 0; k < runs; k++) {
        std::string s = seeds[rng() % seeds.size()];
        const int n = 1 + static_cast<int>(rng() % 6);
        for (int j = 0; j < n; j++) {
            const size_t at = s.empty() ? 0 : rng() % s.size();
            switch (rng() % 9) {
                case 0: if (!s.empty()) s[at] = static_cast<char>(rng()); break;
                case 1: if (!s.empty()) s[at] = static_cast<char>(s[at] ^ (1 << (rng() % 8))); break;
                case 2: s.resize(at); break;
                case 3: s.erase(at, 1 + rng() % 32); break;
                case 4: {   // an odd number in 1 / 2 / 4 / 8 bytes
                    const uint64_t v = odd[rng() % (sizeof odd / sizeof *odd)];
                    const size_t w = size_t(1) << (rng() % 4);
                    if (at + w <= s.size()) memcpy(&s[at], &v, w);
                    break;
                }
                case 5: s.insert(at, tok[rng() % (sizeof tok / sizeof *tok)]); break;
                case 6: {   // a digit run becomes another number
                    size_t p = s.find_first_of("0123456789", at);
                    if (p == std::string::npos) break;
                    size_t e = s.find_first_not_of("0123456789.eE+-", p);
                    s.replace(p, (e == std::string::npos ? s.size() : e) - p, tok[rng() % 7]);
                    break;
                }
                case 7: {   // a piece again somewhere else
                    const size_t l = std::min<size_t>(s.size() - at, 1 + rng() % 200);
                    if (s.size() < (1u << 20)) s.insert(s.empty() ? 0 : rng() % s.size(), s.substr(at, l));
                    break;
                }
                default: {   // a piece of another seed
                    const std::string& o = seeds[rng() % seeds.size()];
                    if (o.empty()) break;
                    const size_t a = rng() % o.size(), l = std::min<size_t>(o.size() - a, 1 + rng() % 200);
                    s.replace(at, std::min(l, s.size() - at), o, a, l);
                }
            }
        }
        if (s.size() > (1u << 20)) s.resize(1u << 20);
        one(s);
    }
    printf("%zu files and %ld mutations read\n", seeds.size(), runs);
    return 0;
}
