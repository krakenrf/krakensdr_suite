// gpsd's report lines -> the fix every page and the DoA output read
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#define private public
#include "networking/gpsd_client.hpp"
#undef private
#include "utils/parse_num.hpp"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    GpsdClient c;
    const std::string t(reinterpret_cast<const char*>(data), size);
    for (size_t p = 0; p < t.size();) {
        const size_t e = std::min(t.find('\n', p), t.size());
        c.process_line(t.substr(p, e - p));
        p = e + 1;
        const GpsFix f = c.get();
        for (double v : {f.lat, f.lon, f.alt, f.speed, f.track, f.compass_heading})
            if (!is_finite_value(v)) {
                fprintf(stderr, "a fix with a number that is not finite\n");
                abort();
            }
        if (f.lat < -90 || f.lat > 90 || f.lon < -180 || f.lon > 180) {
            fprintf(stderr, "a position that is not on the Earth\n");
            abort();
        }
    }
    return 0;
}
