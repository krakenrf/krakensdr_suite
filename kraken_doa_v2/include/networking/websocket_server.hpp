#pragma once

#include <string>
#include "App.h"

class WebSocketServer {
public:
    static uWS::SSLApp create_ssl_app();
    static void web_server_main();
    static void doa_http_server_thread();  // Plain HTTP server for DOA_value.html
    static std::string load_html_content();
    static void verify_ssl_certificates();
    static void broadcast_json_message(const std::string& json);
    // Publish a reconstructed decoder picture (binary type 8) to pages that
    // subscribed to VIDEO (the decoder panel is open on a video plugin). Thread
    // safe: it defers onto the uWS loop. A backpressured socket is skipped so a
    // slow link drops frames instead of being closed; nothing is queued.
    static void publish_video(std::string msg);
    // A command changed what the Bearings status ({"brg_hist":..}) says: now = true when the command returns (the
    // status goes out at once, at most one each 100 ms), else a moment later on another thread (looked for each 200 ms
    // for 3 s). Thread safe: it defers onto the uWS loop
    static void bh_status_after_command(bool now);
    static bool auth_enabled();   // an API token is configured
};
