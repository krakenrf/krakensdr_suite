// An OSM extract: the block reader on its own, then the whole importer
// (kraken_doa --roads-import) on the file, and what it wrote opened again
#include "osm_pbf.hpp"
#include "roads_file.hpp"
#include "roads_import.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <unistd.h>

namespace {
void read_blocks(const std::string& path) {
    osmpbf::File f;
    osmpbf::Bytes raw;
    static osmpbf::Block b;   // (large)
    volatile uint64_t sum = 0;
    try {
        f.open(path);
        osmpbf::BlobRef ref;
        for (int64_t pos = 0; f.blob_at(pos, &ref); pos = ref.next_pos()) {
            f.read_blob(ref, &raw);
            // (exactly as large as the block: a read past its end is seen)
            const std::unique_ptr<uint8_t[]> d(new uint8_t[raw.size()]);
            if (raw.size()) memcpy(d.get(), raw.data(), raw.size());
            if (ref.is_header) {
                osmpbf::parse_header(d.get(), raw.size());
                continue;
            }
            b.parse(d.get(), raw.size());
            auto tags = [&](const osmpbf::Tags& t) { t.each([&](const auto&... kv) { ((sum += sizeof kv), ...); }); };
            b.nodes([&](const osmpbf::Node& n) { sum += static_cast<uint64_t>(n.id); tags(n.tags); });
            b.ways([&](const osmpbf::Way& w) {
                tags(w.tags);
                osmpbf::RefIter it{w.refs};
                int64_t id;
                while (it.next(&id)) sum += static_cast<uint64_t>(id);
            });
            b.relations([&](const osmpbf::Relation& r) {
                tags(r.tags);
                b.members(r, [&](const osmpbf::Member& m) { sum += m.role.size(); });
            });
        }
    } catch (const osmpbf::Damaged&) {
    } catch (const osmpbf::ReadError&) {
    }
}
}  // namespace

extern "C" int LLVMFuzzerInitialize(int*, char***) {
    // the importer's progress lines are not this program's
    return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    static const std::string dir = std::string(getenv("KT_OUT") ? getenv("KT_OUT") : ".") + "/in-" + std::to_string(getpid());
    std::filesystem::create_directories(dir + "/tmp");
    std::string in = dir + "/x.osm.pbf", out = dir + "/x.roads", tmp = dir + "/tmp";
    {
        std::ofstream f(in, std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
    }
    read_blocks(in);
    fflush(stdout);
    static const int keep = dup(1), null = open("/dev/null", O_WRONLY);
    dup2(null, 1);
    std::string a0 = "kt_import", a1 = "--roads-import", a2 = "--tmp", a3 = "--threads", a4 = "2", a5 = "--mem-mb", a6 = "64";
    char* argv[] = {a0.data(), a1.data(), in.data(), out.data(), a2.data(), tmp.data(), a3.data(), a4.data(), a5.data(), a6.data(), nullptr};
    const int rc = roads_import_main(10, argv);
    fflush(stdout);
    dup2(keep, 1);
    std::string why;
    roads::RoadFile r;
    if (rc == 0 && !r.open(out, &why)) {
        fprintf(stderr, "the importer wrote a file its reader refuses: %s\n", why.c_str());
        abort();
    }
    r.close();
    if (rc != 0 && std::filesystem::exists(out)) {
        fprintf(stderr, "a failed import (exit %d) left its output\n", rc);
        abort();
    }
    if (!std::filesystem::is_empty(tmp)) {
        fprintf(stderr, "the import (exit %d) left temporary files\n", rc);
        abort();
    }
    std::filesystem::remove_all(dir);
    return 0;
}
