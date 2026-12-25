// SPDX-License-Identifier: Apache-2.0
// A shim of the CoreFoundation declarations au_wrapper.h uses.
// See ../README.md: this proves internal consistency, not ABI correctness.
#pragma once

#include <cstddef>
#include <cstdint>

typedef signed char SInt8;
typedef unsigned char UInt8;
typedef signed short SInt16;
typedef unsigned short UInt16;
typedef signed int SInt32;
typedef unsigned int UInt32;
typedef signed long long SInt64;
typedef unsigned long long UInt64;
typedef float Float32;
typedef double Float64;
typedef unsigned char Boolean;
typedef SInt32 OSStatus;
typedef UInt32 FourCharCode;
typedef FourCharCode OSType;
typedef long CFIndex;
typedef unsigned long CFTypeID;
typedef UInt32 CFStringEncoding;
typedef const void* CFTypeRef;
// A POINTER, as on Apple. The first shim had it as an integer and every
// `nullptr` allocator argument in au_wrapper.h failed to convert -- which is
// the shim being wrong, not the wrapper.
typedef const struct __CFAllocator* CFAllocatorRef;

enum { noErr = 0 };

// MacTypes.h, which every CoreFoundation include brings in, declares these at
// GLOBAL scope as well. Code that says `using namespace sonore::gfx` and then
// names Rect or Point unqualified is ambiguous on a Mac, and was found so
// only by the first macOS CI run because the shim did not declare them.
typedef long Size;
typedef char* Ptr;
typedef Ptr* Handle;
typedef unsigned char Byte;
typedef signed char SignedByte;
typedef SInt32 Fixed;
typedef SInt32 Duration;
typedef unsigned char Style;
typedef struct Point {
  short v;
  short h;
} Point;
typedef struct Rect {
  short top;
  short left;
  short bottom;
  short right;
} Rect;
enum { v = 0, h = 1 };
enum { normal = 0, bold = 1, italic = 2, underline = 4, outline = 8, shadow = 0x10, condense = 0x20, extend = 0x40 };
enum { kCFStringEncodingISOLatin1 = 0x0201, kCFStringEncodingUTF8 = 0x08000100 };
#define kCFAllocatorDefault ((CFAllocatorRef) nullptr)

typedef struct __CFString* CFStringRef;
typedef struct __CFString* CFMutableStringRef;
typedef struct __CFURL* CFURLRef;
typedef struct __CFBundle* CFBundleRef;
typedef struct __CFDictionary* CFDictionaryRef;
typedef struct __CFArray* CFArrayRef;
typedef struct __CFData* CFDataRef;
typedef struct __CFNumber* CFNumberRef;

CFStringRef CFStringCreateWithCString(CFAllocatorRef, const char*, CFStringEncoding);
Boolean CFStringGetCString(CFStringRef, char*, CFIndex, CFStringEncoding);
CFIndex CFStringGetLength(CFStringRef);
CFIndex CFStringGetMaximumSizeForEncoding(CFIndex, CFStringEncoding);
const char* CFStringGetCStringPtr(CFStringRef, CFStringEncoding);
void CFRelease(CFTypeRef);
CFTypeRef CFRetain(CFTypeRef);
// Hands a +1 reference to the current autorelease pool: how a CF object is
// returned from an Objective-C getter, which callers expect at +0.
CFTypeRef CFAutorelease(CFTypeRef);

CFBundleRef CFBundleGetBundleWithIdentifier(CFStringRef);
// The process's own bundle, which plugin_host_type.h asks for its identifier
// and its short version string.
CFBundleRef CFBundleGetMainBundle(void);
CFStringRef CFBundleGetIdentifier(CFBundleRef);
CFTypeRef CFBundleGetValueForInfoDictionaryKey(CFBundleRef, CFStringRef);
CFURLRef CFBundleCopyResourcesDirectoryURL(CFBundleRef);
CFURLRef CFBundleCopyBundleURL(CFBundleRef);
Boolean CFURLGetFileSystemRepresentation(CFURLRef, Boolean, UInt8*, CFIndex);

// CFSTR is a compiler builtin on Apple platforms. Here it only has to produce
// something of the right TYPE -- nothing in a syntax check dereferences it.
#define CFSTR(x) ((CFStringRef) (const void*) (x))

// ── Property lists, the shape a saved AU preset takes ───────────────────────
typedef CFTypeRef CFPropertyListRef;
typedef struct __CFDictionary* CFMutableDictionaryRef;
typedef struct __CFArray* CFMutableArrayRef;

struct CFRange {
  CFIndex location;
  CFIndex length;
};
CFRange CFRangeMake(CFIndex, CFIndex);

typedef UInt32 CFNumberType;
enum {
  kCFNumberSInt32Type = 3,
  kCFNumberSInt64Type = 4,
  kCFNumberFloat32Type = 5,
  kCFNumberFloat64Type = 6,
  kCFNumberLongType = 10,
};

CFTypeID CFGetTypeID(CFTypeRef);
CFTypeID CFDictionaryGetTypeID(void);
CFTypeID CFDataGetTypeID(void);
CFTypeID CFNumberGetTypeID(void);
CFTypeID CFStringGetTypeID(void);
CFTypeID CFArrayGetTypeID(void);

const void* CFDictionaryGetValue(CFDictionaryRef, const void*);
void CFDictionarySetValue(CFMutableDictionaryRef, const void*, const void*);
CFMutableDictionaryRef CFDictionaryCreateMutableCopy(CFAllocatorRef, CFIndex, CFDictionaryRef);
CFMutableDictionaryRef CFDictionaryCreateMutable(CFAllocatorRef, CFIndex, const void*,
                                                 const void*);
extern const void* kCFTypeDictionaryKeyCallBacks;
extern const void* kCFTypeDictionaryValueCallBacks;

CFIndex CFDataGetLength(CFDataRef);
void CFDataGetBytes(CFDataRef, CFRange, UInt8*);
const UInt8* CFDataGetBytePtr(CFDataRef);
CFDataRef CFDataCreate(CFAllocatorRef, const UInt8*, CFIndex);

CFNumberRef CFNumberCreate(CFAllocatorRef, CFNumberType, const void*);
Boolean CFNumberGetValue(CFNumberRef, CFNumberType, void*);

CFIndex CFArrayGetCount(CFArrayRef);
const void* CFArrayGetValueAtIndex(CFArrayRef, CFIndex);
CFMutableArrayRef CFArrayCreateMutable(CFAllocatorRef, CFIndex, const void*);
void CFArrayAppendValue(CFMutableArrayRef, const void*);
extern const void* kCFTypeArrayCallBacks;

CFArrayRef CFArrayCreate(CFAllocatorRef, const void**, CFIndex, const void*);
CFURLRef CFURLCreateFromFileSystemRepresentation(CFAllocatorRef, const UInt8*, CFIndex, Boolean);
CFURLRef CFURLCreateCopyDeletingLastPathComponent(CFAllocatorRef, CFURLRef);

// ── Property lists as bytes, bundles, run loops (host_au.h) ─────────────────
typedef double CFTimeInterval;
typedef unsigned long CFOptionFlags;
typedef struct __CFError* CFErrorRef;
typedef struct __CFRunLoop* CFRunLoopRef;
typedef CFStringRef CFRunLoopMode;

typedef CFIndex CFPropertyListFormat;
enum {
  kCFPropertyListOpenStepFormat = 1,
  kCFPropertyListXMLFormat_v1_0 = 100,
  kCFPropertyListBinaryFormat_v1_0 = 200,
};
enum {
  kCFPropertyListImmutable = 0,
  kCFPropertyListMutableContainers = 1,
  kCFPropertyListMutableContainersAndLeaves = 2,
};
CFDataRef CFPropertyListCreateData(CFAllocatorRef, CFPropertyListRef, CFPropertyListFormat,
                                   CFOptionFlags, CFErrorRef*);
CFPropertyListRef CFPropertyListCreateWithData(CFAllocatorRef, CFDataRef, CFOptionFlags,
                                               CFPropertyListFormat*, CFErrorRef*);

CFBundleRef CFBundleCreate(CFAllocatorRef, CFURLRef);
CFTypeRef CFBundleGetValueForInfoDictionaryKey(CFBundleRef, CFStringRef);
void* CFBundleGetFunctionPointerForName(CFBundleRef, CFStringRef);

typedef SInt32 CFRunLoopRunResult;
enum {
  kCFRunLoopRunFinished = 1,
  kCFRunLoopRunStopped = 2,
  kCFRunLoopRunTimedOut = 3,
  kCFRunLoopRunHandledSource = 4,
};
CFRunLoopRef CFRunLoopGetMain(void);
CFRunLoopRunResult CFRunLoopRunInMode(CFRunLoopMode, CFTimeInterval, Boolean);
