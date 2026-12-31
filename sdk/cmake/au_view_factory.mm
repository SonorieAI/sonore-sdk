// SPDX-License-Identifier: Apache-2.0
// The class an Audio Unit names as the maker of its view. sonore_add_au()
// compiles this into every one, and it is the only Objective-C in the SDK.
//
// A class can be made at run time instead, which is what au_view.h does and
// what everything else here does. But a host is told a BUNDLE and a name, and
// -[NSBundle classNamed:] answers only for classes that were compiled into that
// bundle. Apple's own hosting code asked for ours, was told there was no such
// class, and showed no editor.
//
// SONORE_AU_VIEW_CLASS is a name of the plugin's own: there is one namespace
// for all of them in a process.
#import <AppKit/AppKit.h>
#import <AudioUnit/AUCocoaUIView.h>
#import <AudioUnit/AudioUnit.h>

// Both in au_wrapper.h, which is in the plugin's own source.
extern "C" void sonoreAuCompiledViewIs(const char* className);
extern "C" void* sonoreAuMakeView(void* audioUnit, double width, double height);
extern "C" const char* sonoreAuViewName();

#define SONORE_TEXT_OF(x) #x
#define SONORE_TEXT(x) SONORE_TEXT_OF(x)

@interface SONORE_AU_VIEW_CLASS : NSObject <AUCocoaUIBase>
@end

@implementation SONORE_AU_VIEW_CLASS
- (unsigned)interfaceVersion {
  return 0;
}
- (NSView*)uiViewForAudioUnit:(AudioUnit)unit withSize:(NSSize)size {
  return (__bridge NSView*) sonoreAuMakeView(unit, size.width, size.height);
}
// What a host with a menu of views calls this one. Logic Pro listed it as
// "<SonoreAUView_...: 0x600000a23680>", which is NSObject's own answer.
- (NSString*)description {
  NSString* name = [NSString stringWithUTF8String:sonoreAuViewName()];
  return name ? name : [super description];
}
@end

__attribute__((constructor)) static void sayWhichClass() {
  sonoreAuCompiledViewIs(SONORE_TEXT(SONORE_AU_VIEW_CLASS));
}
