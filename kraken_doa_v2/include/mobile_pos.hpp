#pragma once

// The location source Phone (docs/dev/navigation.md section 12; design and
// wire contract in docs/dev/nav-phone-position.md): a page on a phone or a
// tablet gives its browser's Geolocation and / or its compass to the receiver,
// and the station moves and turns with it as it does with a GPS receiver (with
// a compass) on gpsd. PHONE_USE: says which: the GPS, both, or the compass
// alone - the position is then the typed one (STATIC_LOCATION:) - or the GPS and
// a heading the page makes of its gyroscope and the GPS course.
//
// One page feeds at a time (the feeder). Its fixes count for
// MOBILE_POS_MAX_AGE_S from their arrival by the receiver's clock, and only
// with an accuracy within MOBILE_POS_MAX_ACC_M. The heading is the compass'
// where it is used (from true north: the declination is added here), else the
// course over the ground by gpsd's rule (gps_course_update). Nothing of a
// phone's position or heading is persisted, echoed or logged.

#include <cstdint>
#include <string>
#include <string_view>

#include "networking/gpsd_client.hpp"

namespace mobilepos {

// PHONE_FEED: / PHONE_FIX: / PHONE_HDG: (a page's own socket only) and GET_PHONE (anyone)
bool is_command(std::string_view m);
// uWS loop. from_page: the command came from a page's own socket (not the
// settings replay, the assistant, a scanner or a test transmission). Never
// throws, never prints the command.
std::string handle_command(std::string_view m, bool from_page);

// The page socket whose message is being handled (websocket_server, around
// ControlHandler::handle_page_message; uWS loop). 0 = none.
class PageSocket {
public:
    explicit PageSocket(uint64_t id);
    ~PageSocket();
    PageSocket(const PageSocket&) = delete;
    PageSocket& operator=(const PageSocket&) = delete;
private:
    uint64_t prev_;
};
// PHONE_USE:<gps|both|compass|gyro>, a setting (control_handler): false = no such
// value. Tells the pages. uWS loop
bool set_use(std::string_view v);
// The station stands at the typed position and turns with the phone's compass
// (source Phone, PHONE_USE:compass). Any thread.
bool typed_position();

// A page's socket closed (uWS loop): the feeder's ends its feeding at once
void socket_closed(uint64_t id);

// {"phone_pos":{...}} as it stands (the connect sync)
std::string state_message();

// The phone's position as gpsd's snapshot would give it: has_fix() while a
// position counts (the compass alone: the typed one, whenever it is set),
// track / track_valid by the shared course rule, has_compass while a compass
// heading counts. All zero while nobody feeds, the source is not Phone or a
// recording's playback overrides the station. Any thread.
GpsFix fix();

}  // namespace mobilepos
