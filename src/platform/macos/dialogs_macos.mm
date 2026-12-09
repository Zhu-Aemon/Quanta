#include "platform/macos/dialogs.h"

#import <AppKit/AppKit.h>

#include <filesystem>

namespace platform {

namespace {

NSURL* directory_url_for(const std::string& path) {
  if (path.empty()) return nil;
  NSString* ns = [NSString stringWithUTF8String:path.c_str()];
  if (!ns) return nil;
  return [NSURL fileURLWithPath:ns isDirectory:YES];
}

}  // namespace

bool pick_folder_dialog(const std::string& start, std::string& out) {
  out.clear();
  @autoreleasepool {
    NSOpenPanel* panel = [NSOpenPanel openPanel];
    panel.canChooseFiles = NO;
    panel.canChooseDirectories = YES;
    panel.allowsMultipleSelection = NO;
    panel.canCreateDirectories = YES;
    panel.title = @"打开文件夹";
    if (NSURL* url = directory_url_for(start)) panel.directoryURL = url;
    if ([panel runModal] == NSModalResponseOK && panel.URL) {
      const char* utf8 = [panel.URL.path UTF8String];
      if (utf8) out = utf8;
    }
    return true;
  }
}

bool pick_file_dialog(bool save, const std::string& suggested, std::string& out) {
  out.clear();
  @autoreleasepool {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path p(suggested);
    std::string dir;
    std::string name;
    if (!suggested.empty()) {
      if (fs::is_directory(p, ec)) {
        dir = suggested;
      } else {
        if (p.has_parent_path()) dir = p.parent_path().string();
        if (p.has_filename()) name = p.filename().string();
      }
    }
    if (save) {
      NSSavePanel* panel = [NSSavePanel savePanel];
      panel.canCreateDirectories = YES;
      panel.title = @"另存为";
      if (NSURL* url = directory_url_for(dir)) panel.directoryURL = url;
      if (!name.empty()) {
        if (NSString* ns = [NSString stringWithUTF8String:name.c_str()])
          panel.nameFieldStringValue = ns;
      }
      if ([panel runModal] == NSModalResponseOK && panel.URL) {
        const char* utf8 = [panel.URL.path UTF8String];
        if (utf8) out = utf8;
      }
    } else {
      NSOpenPanel* panel = [NSOpenPanel openPanel];
      panel.canChooseFiles = YES;
      panel.canChooseDirectories = NO;
      panel.allowsMultipleSelection = NO;
      panel.title = @"打开文件";
      if (NSURL* url = directory_url_for(dir)) panel.directoryURL = url;
      if ([panel runModal] == NSModalResponseOK && panel.URL) {
        const char* utf8 = [panel.URL.path UTF8String];
        if (utf8) out = utf8;
      }
    }
    return true;
  }
}

}  // namespace platform
