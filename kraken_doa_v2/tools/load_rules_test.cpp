// The rules of load saving (include/load_rules.hpp).
//   g++ -std=c++20 -O2 -Iinclude tools/load_rules_test.cpp -o /tmp/load_rules_test && /tmp/load_rules_test
#include "load_rules.hpp"

#include <cstdio>
#include <string>

using loadrules::Guard;
using loadrules::Input;

static int bad = 0;
static void check(const char* what, bool ok, const std::string& got = "") {
    std::printf("%s %s%s%s\n", ok ? "ok  " : "FAIL", what, ok || got.empty() ? "" : ": ", ok ? "" : got.c_str());
    bad += !ok;
}

struct Sim {
    Guard g;
    int64_t t = 1000000;
    int top = 0, raises = 0;
    // `sec` seconds in steps of 250 ms
    void run(double sec, double cpu, bool behind = false, double avail = 3000, double total = 4000) {
        for (int i = 0; i < static_cast<int>(sec * 4); i++) {
            Input in;
            in.t_ms = t += 250;
            in.cpu = cpu;
            in.behind = behind;
            in.mem_total_mb = total;
            in.mem_avail_mb = avail;
            const int was = g.level;
            g.step(in);
            raises += g.level > was;
            top = std::max(top, g.level);
        }
    }
};

int main() {
    { Sim s; s.run(600, 0.5); check("a calm computer: nothing is slowed down", s.top == 0); }
    { Sim s; s.run(2, 1.0); check("the CPU busy for 2 s: nothing yet", s.top == 0); }
    { Sim s; s.run(300, 1.0); check("the CPU busy, the samples in time: the first level, no more", s.g.level == 1 && s.top == 1 && s.g.why == loadrules::WHY_CPU, std::to_string(s.top)); }
    { Sim s; s.run(10, 0.8); s.run(0.25, 0.8, true); check("samples wait on a loaded computer: at once", s.g.level == 1 && s.g.why == loadrules::WHY_BEHIND); }
    { Sim s; s.run(10, 0.8); s.run(2.5, 0.8, true); check("they still wait: the last level after two seconds more", s.g.level == 3, std::to_string(s.g.level)); }
    { Sim s; s.run(10, 0.2); s.run(0.5, 0.2, true); s.run(60, 0.2); check("one late moment on an idle computer: nothing", s.top == 0); }
    { Sim s; s.run(10, 0.2); s.run(5, 0.2, true); check("samples keep waiting on an idle computer (a slow disk): slowed down", s.g.level == 3); }
    {
        Sim s; s.run(10, 0.8); s.run(4, 0.95, true); s.run(9, 0.6);
        const int held = s.g.level;
        s.run(2, 0.6);
        const int first = s.g.level;
        s.run(22, 0.6);
        check("calm again: one level down every 10 s", held == 3 && first == 2 && s.g.level == 0 && s.g.why == loadrules::WHY_NONE,
              std::to_string(held) + " " + std::to_string(first) + " " + std::to_string(s.g.level));
    }
    { Sim s; s.run(4, 0.95, true); s.run(60, 0.88); check("a busy CPU alone doesn't keep the higher levels", s.g.level == 1, std::to_string(s.g.level)); }
    {
        // a load that only fits at level 1: every return to level 0 makes the samples wait again
        Sim s;
        for (int i = 0; i < 3600 * 4; i++) s.run(0.25, s.g.level ? 0.75 : 0.9, s.g.level == 0);
        check("a load that comes back at full rate: tried again every two minutes, not every ten seconds", s.raises < 45, std::to_string(s.raises));
    }
    {
        Sim a, b, c, d;
        a.run(5, 0.3, false, 140, 1800);
        b.run(5, 0.3, false, 90, 1800);
        c.run(5, 0.3, false, 260, 1800);
        d.run(5, 0.3, false, 300, 16000);
        check("little free memory: the first level; very little: the second; enough: none", a.g.level == 1 && b.g.level == 2 && c.g.level == 0 && d.g.level == 0 &&
              a.g.why == loadrules::WHY_MEMORY, std::to_string(a.g.level) + std::to_string(b.g.level) + std::to_string(c.g.level) + std::to_string(d.g.level));
    }
    { Sim s; s.run(30, -1, false, 0, 0); check("neither CPU nor memory known: nothing", s.top == 0); }
    std::printf(bad ? "%d failed\n" : "all passed\n", bad);
    return bad ? 1 : 0;
}
