#include "platform/macos/clipboard_macos.h"

#import <AppKit/AppKit.h>

namespace platform {

std::string ClipboardMacOS::get() {
  @autoreleasepool {
    NSPasteboard* pb = [NSPasteboard generalPasteboard];
    NSString* str = [pb stringForType:NSPasteboardTypeString];
    if (!str) return {};
    const char* utf8 = [str UTF8String];
    return utf8 ? std::string(utf8) : std::string();
  }
}

void ClipboardMacOS::set(std::string_view text) {
  @autoreleasepool {
    NSPasteboard* pb = [NSPasteboard generalPasteboard];
    [pb clearContents];
    NSString* str = [[NSString alloc] initWithBytes:text.data()
                                             length:text.size()
                                           encoding:NSUTF8StringEncoding];
    if (str) [pb setString:str forType:NSPasteboardTypeString];
  }
}

std::string ClipboardMacOS::get_image() {
  @autoreleasepool {
    NSPasteboard* pb = [NSPasteboard generalPasteboard];
    NSData* png = [pb dataForType:NSPasteboardTypePNG];
    if (png && png.length > 0) {
      return std::string(static_cast<const char*>(png.bytes), png.length);
    }
    NSData* tiff = [pb dataForType:NSPasteboardTypeTIFF];
    if (tiff && tiff.length > 0) {
      NSBitmapImageRep* rep = [NSBitmapImageRep imageRepWithData:tiff];
      NSData* converted = [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
      if (converted && converted.length > 0) {
        return std::string(static_cast<const char*>(converted.bytes), converted.length);
      }
    }
    return {};
  }
}

}  // namespace platform
