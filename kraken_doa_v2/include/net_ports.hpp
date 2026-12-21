#pragma once
// The receiver's TCP ports: config.hpp's constants, unless the environment
// names others - so a TEST receiver runs beside the live stack from the same
// build (tools/pagetest/README.md):
//   KRAKEN_WEB_PORT              the page, HTTPS + WSS     (WEB_PORT, 8080)
//   KRAKEN_DOA_HTTP_PORT         the plain-HTTP DoA page   (DOA_HTTP_PORT, 8081)
//   KRAKEN_HEIMDALL_DATA_PORT    heimdall's IQ stream      (TCP_DATA_PORT, 8091)
//   KRAKEN_HEIMDALL_CONTROL_PORT heimdall's JSON control   (TCP_CONTROL_PORT, 8092)
// (KRAKEN_AI_MCP_PORT and KRAKEN_GPSD_PORT are read where they are used.)
// A variable that is set (even to "") but not a whole number 1-65535 stops
// the start (main calls net_ports::check): falling back to 8091 / 8092 would
// hand a test receiver's start-up commands to the live heimdall.
#include <cstdlib>
#include <string>

#include "config.hpp"

namespace net_ports {

// the port `name` names; dflt when unset, -1 when not a port ("" included)
inline int parse_env(const char* name, int dflt) {
    const char* e = std::getenv(name);
    if (!e) return dflt;
    char* end = nullptr;
    const long v = std::strtol(e, &end, 10);
    if (end == e || *end != '\0' || v < 1 || v > 65535) return -1;
    return static_cast<int>(v);
}

// read once, at the first use (main checks them before any socket opens)
inline int web()              { static const int p = parse_env("KRAKEN_WEB_PORT", WEB_PORT); return p; }
inline int doa_http()         { static const int p = parse_env("KRAKEN_DOA_HTTP_PORT", DOA_HTTP_PORT); return p; }
inline int heimdall_data()    { static const int p = parse_env("KRAKEN_HEIMDALL_DATA_PORT", TCP_DATA_PORT); return p; }
inline int heimdall_control() { static const int p = parse_env("KRAKEN_HEIMDALL_CONTROL_PORT", TCP_CONTROL_PORT); return p; }

// the first variable set to something that is not a port ("" = all good)
inline std::string check() {
    if (web() < 0) return "KRAKEN_WEB_PORT";
    if (doa_http() < 0) return "KRAKEN_DOA_HTTP_PORT";
    if (heimdall_data() < 0) return "KRAKEN_HEIMDALL_DATA_PORT";
    if (heimdall_control() < 0) return "KRAKEN_HEIMDALL_CONTROL_PORT";
    return "";
}

}  // namespace net_ports
