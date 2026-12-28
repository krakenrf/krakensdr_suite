#pragma once

// The road-data importer: an OSM extract (.osm.pbf) -> a road file
// (include/roads_file.hpp). It runs as a mode of the kraken_doa executable
// (docs/dev/navigation.md rule I1):
//
//   kraken_doa --roads-import <in.osm.pbf> <out file> [--name <text>]
//              [--mem-mb <n>] [--tmp <dir>] [--threads <n>]
//
// main() calls roads_import_main() first thing when argv[1] is
// "--roads-import" and returns what it returns; nothing of the receiver runs.
// stdout: "progress <stage> <percent>" lines, then "done <json>" or
// "error <sentence>". Exit 0 done, 1 anything else, 2 not a readable
// extract, 3 no roads in it, 4 out of disk space, 5 told to stop.
// docs/dev/nav-road-file.md: the passes, the memory budget, the tag rules.

int roads_import_main(int argc, char** argv);
