// Stand-in for Apple's IOKit power assertions (tests/crossbuild/macos.sh): see
// ../../CoreFoundation/CoreFoundation.h.
#pragma once
#include <CoreFoundation/CoreFoundation.h>
#include <mach/kern_return.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef kern_return_t IOReturn;
typedef uint32_t IOPMAssertionID;
typedef uint32_t IOPMAssertionLevel;
enum { kIOPMNullAssertionID = 0 };
enum { kIOPMAssertionLevelOff = 0, kIOPMAssertionLevelOn = 255 };
#define kIOReturnSuccess KERN_SUCCESS
#define kIOPMAssertionTypePreventUserIdleSystemSleep CFSTR("PreventUserIdleSystemSleep")
#define kIOPMAssertionTypePreventUserIdleDisplaySleep CFSTR("PreventUserIdleDisplaySleep")
IOReturn IOPMAssertionCreateWithName(CFStringRef type, IOPMAssertionLevel level, CFStringRef name, IOPMAssertionID* id);
IOReturn IOPMAssertionRelease(IOPMAssertionID id);

#ifdef __cplusplus
}
#endif
