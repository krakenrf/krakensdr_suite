// Stand-in for Apple's CoreFoundation (tests/crossbuild/macos.sh): only what the
// suite uses, written from the public documentation - Apple's SDK may only be
// used on a Mac. When the suite starts using more of it, add that here and in
// ../../frameworks/CoreFoundation.framework/CoreFoundation.tbd.
#pragma once
#include <mach/mach_types.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef unsigned char Boolean;
typedef signed long CFIndex;
typedef unsigned long CFTypeID;
typedef unsigned long CFOptionFlags;
typedef uint32_t CFStringEncoding;
typedef const void* CFTypeRef;
typedef const struct __CFString* CFStringRef;
typedef const struct __CFAllocator* CFAllocatorRef;

enum { kCFStringEncodingUTF8 = 0x08000100 };
extern const CFAllocatorRef kCFAllocatorDefault;
CFStringRef CFStringCreateWithCString(CFAllocatorRef alloc, const char* str, CFStringEncoding encoding);
void CFRelease(CFTypeRef cf);
#define CFSTR(s) ((CFStringRef)__builtin___CFStringMakeConstantString("" s ""))

#ifdef __cplusplus
}
#endif
