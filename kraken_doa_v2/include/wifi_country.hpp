#pragma once
// Setup Settings → System → WiFi country: a Raspberry Pi's WiFi regulatory
// country from the web page (docs/dev/wifi-country.md).
//
//   WIFI_COUNTRY:<CC>   set it (NZ, US, ...), now and for every start
//
// Only on Raspberry Pi OS (a Raspberry Pi with raspi-config); elsewhere pages
// are told nothing and show nothing. Only a page's own WebSocket may send it
// (as POWER:), and it is never persisted with the settings: the operating
// system holds it.
#include <string>
#include <string_view>

namespace wificc {

// main(), once: finds out on a worker thread whether this user may set it
void init();

// {"wifi_country":{...}} for a connecting page; "" where there is nothing to set
std::string state_message();

bool is_command(std::string_view m);   // "WIFI_COUNTRY:..."

// uWS loop thread. from_page = it came in on a browser's WebSocket.
// "" = started, else why not.
std::string handle_command(std::string_view m, bool from_page);

}  // namespace wificc
