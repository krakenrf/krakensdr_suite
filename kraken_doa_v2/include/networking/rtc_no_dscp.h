/* Force-included into libdatachannel's C libraries (rtc.mk), whose files stay unmodified: without these two
 * names libjuice leaves the packets' DSCP mark alone. It would set AF11, which WiFi queues as "background",
 * behind everything else: the live data came later than over TCP (docs/dev/webrtc.md, 2026-12-28). */
#ifndef KRAKEN_RTC_NO_DSCP_H
#define KRAKEN_RTC_NO_DSCP_H
#ifndef _WIN32
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#undef IP_TOS
#undef IPV6_TCLASS
#endif
#endif
