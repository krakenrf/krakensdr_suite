// sigclass.model: the shipped one with edits (4 bytes where, 4 bytes what),
// or cut to a length (first byte odd), its checksum put right
#include "sigclass/sigclass.hpp"

#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>
#include <zlib.h>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    static const std::string model = [] {
        std::ifstream f(getenv("KT_MODEL") ? getenv("KT_MODEL") : "sigclass.model", std::ios::binary);
        std::stringstream ss;
        ss << f.rdbuf();
        if (ss.str().size() < 1000) abort();
        return ss.str();
    }();
    if (size < 5) {   // the model as it is
        sigclass::Model m;
        std::vector<float> x(static_cast<size_t>(sigclass::feature_dim()), 0.5f), p;
        if (!m.load_from_memory(model.data(), model.size()) || !m.has_view(0) || !m.predict(0, x.data(), p)) abort();
        return 0;
    }
    std::string t = model;
    uint32_t first;
    memcpy(&first, data + 1, 4);
    if (data[0] & 1) t.resize(8 + first % (t.size() - 8));
    for (size_t i = 1; i + 8 <= size; i += 8) {
        uint32_t at, v;
        memcpy(&at, data + i, 4);
        memcpy(&v, data + i + 4, 4);
        // mostly the heads (counts, sizes, names) - the weights are many
        at %= static_cast<uint32_t>(at & 1 ? t.size() - 4 : std::min<size_t>(t.size() - 4, 40000));
        memcpy(&t[at], &v, 4);
    }
    const uint32_t c = static_cast<uint32_t>(crc32(0, reinterpret_cast<const Bytef*>(t.data()), static_cast<uInt>(t.size() - 4)));
    memcpy(&t[t.size() - 4], &c, 4);
    sigclass::Model m;
    std::string err;
    // (exactly as large as the model: a read past its end is seen)
    const std::unique_ptr<uint8_t[]> d(new uint8_t[t.size()]);
    memcpy(d.get(), t.data(), t.size());
    if (!m.load_from_memory(d.get(), t.size(), &err)) return 0;
    std::vector<float> x(static_cast<size_t>(sigclass::feature_dim()), 0.5f), p;
    for (int v = 0; v < sigclass::NUM_VIEWS; v++) {
        if (!m.has_view(v) || !m.predict(v, x.data(), p)) continue;
        if (static_cast<int>(p.size()) != m.classes(v)) abort();
        m.rf_mask(v, 100e6, 100.1e6, p);
        m.class_info(v, m.classes(v) - 1);
    }
    return 0;
}
