/**
 * @file src/platform/macos/virtual_display.mm
 * @brief Definitions for the macOS helpers Sunshine's virtual display needs.
 */
// platform includes
#import <AppKit/AppKit.h>

// local includes
#include "src/platform/macos/virtual_display.h"

namespace platf::virtual_display {
  void run_main_event_loop(const std::function<bool()> &should_stop) {
    @autoreleasepool {
      // Display change events reach CoreGraphics only through a running NSApplication; a bare CFRunLoop isn't
      // enough. LSUIElement keeps Sunshine out of the Dock; Accessory does the same for an unbundled binary.
      [NSApplication sharedApplication];
      [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
      std::function<bool()> stop_check = should_stop;
      NSTimer *timer = [NSTimer scheduledTimerWithTimeInterval:0.5
                                                       repeats:YES
                                                         block:^(NSTimer *t) {
                                                           if (stop_check()) {
                                                             [t invalidate];
                                                             [NSApp stop:nil];
                                                             // stop: takes effect after the next event.
                                                             [NSApp postEvent:[NSEvent otherEventWithType:NSEventTypeApplicationDefined location:NSZeroPoint modifierFlags:0 timestamp:0 windowNumber:0 context:nil subtype:0 data1:0 data2:0] atStart:YES];
                                                           }
                                                         }];
      (void) timer;
      [NSApp run];
    }
  }

  std::optional<int> display_index(CGDirectDisplayID display_id) {
    CGDirectDisplayID ids[32];
    uint32_t count = 0;
    if (CGGetOnlineDisplayList(32, ids, &count) != kCGErrorSuccess) {
      return std::nullopt;
    }
    const CGDirectDisplayID main_id = CGMainDisplayID();
    if (display_id == main_id) {
      return 0;
    }
    int index = 1;
    for (uint32_t i = 0; i < count; i++) {
      if (ids[i] == main_id) {
        continue;
      }
      if (ids[i] == display_id) {
        return index;
      }
      ++index;
    }
    return std::nullopt;
  }
}  // namespace platf::virtual_display
