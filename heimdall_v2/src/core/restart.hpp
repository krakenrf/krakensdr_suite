#pragma once
// A supervised restart of heimdall: the 8092 "restart" command (kraken_doa's
// Restart software) and the 8070 page's Restart button (RESTART). The normal
// shutdown (dongles released, noise source off), then the exit status
// KRAKEN_RESTART_EXIT that the supervisor which started heimdall restarts it
// on (run.sh's supervisor / headless loop, Docker's restart policy,
// krakensdr.exe). Without one nothing would start heimdall again, so it is
// refused. The dongles reopen with fresh sample lags and the sample-clock
// registers at 0 (nothing of the lag servo is saved); calibration then
// follows the saved calibration_mode (auto: calibrates by itself; manual:
// starts uncalibrated).

#include "types.hpp"
#include <cstdlib>
#include <iostream>

// The supervisor's restart status (2-125), or 0 when heimdall was not
// started by a supervisor that restarts it.
inline int supervisor_restart_code() {
    const char* e = std::getenv("KRAKEN_RESTART_EXIT");
    if (!e || !*e) return 0;
    char* end = nullptr;
    const long code = std::strtol(e, &end, 10);
    if (!end || *end != '\0' || code < 2 || code > 125) return 0;
    return static_cast<int>(code);
}

inline constexpr const char* RESTART_REFUSED_REASON =
    "not started by a supervisor that restarts it (run.sh, Docker, krakensdr.exe)";

// Starts the shutdown for a restart. Returns false (nothing done) without a
// supervisor; `via` names the caller in the log line.
inline bool request_supervised_restart(const char* via) {
    const int code = supervisor_restart_code();
    if (!code) {
        std::cout << "Restart request (" << via << ") refused: no supervisor restarts heimdall "
                     "(KRAKEN_RESTART_EXIT unset or not 2-125)" << std::endl;
        return false;
    }
    std::cout << "Restart requested via " << via << " - shutting down, exit status " << code << std::endl;
    restart_exit_status.store(code);
    global_running = false;
    return true;
}
