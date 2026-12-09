#include "platform/macos/macos_menu.h"

#include <string>
#include <utility>
#include <vector>

@interface QuantaMenuTarget : NSObject {
  std::vector<std::function<void()>> actions_;
  std::function<void()> on_invoked_;
}
- (void)setOnInvoked:(std::function<void()>)cb;
- (NSInteger)registerAction:(std::function<void()>)fn;
- (void)invoke:(NSMenuItem*)sender;
@end

@implementation QuantaMenuTarget
- (void)setOnInvoked:(std::function<void()>)cb {
  on_invoked_ = std::move(cb);
}

- (NSInteger)registerAction:(std::function<void()>)fn {
  const NSInteger idx = static_cast<NSInteger>(actions_.size());
  actions_.push_back(std::move(fn));
  return idx;
}

- (void)invoke:(NSMenuItem*)sender {
  const NSInteger idx = [sender tag];
  if (idx < 0 || static_cast<size_t>(idx) >= actions_.size()) return;
  actions_[static_cast<size_t>(idx)]();
  if (on_invoked_) on_invoked_();
}
@end

namespace platform {

namespace {

void accel_to_macos(const std::string& accel, NSString** eq_out, NSEventModifierFlags* mask_out) {
  *eq_out = @"";
  *mask_out = 0;
  if (accel.empty() || accel.find(' ') != std::string::npos) return;
  NSEventModifierFlags mask = 0;
  std::string token;
  std::vector<std::string> parts;
  for (size_t i = 0; i <= accel.size(); ++i) {
    if (i == accel.size() || accel[i] == '+') {
      if (!token.empty()) parts.push_back(token);
      token.clear();
    } else {
      token.push_back(accel[i]);
    }
  }
  if (parts.empty()) return;
  for (size_t i = 0; i + 1 < parts.size(); ++i) {
    const std::string& m = parts[i];
    if (m == "Ctrl" || m == "Cmd") {
      mask |= NSEventModifierFlagCommand;
    } else if (m == "Shift") {
      mask |= NSEventModifierFlagShift;
    } else if (m == "Alt") {
      mask |= NSEventModifierFlagOption;
    } else {
      return;
    }
  }
  if (mask == 0) return;
  const std::string& key = parts.back();
  if (key.size() == 1) {
    unsigned char ch = static_cast<unsigned char>(key[0]);
    if (ch >= 'A' && ch <= 'Z') ch = static_cast<unsigned char>(ch - 'A' + 'a');
    char buf[2] = {static_cast<char>(ch), '\0'};
    *eq_out = [NSString stringWithUTF8String:buf];
    *mask_out = mask;
  }
}

}  // namespace

id build_native_macos_menu(ui::Workspace& ws, std::function<void()> on_invoked) {
  QuantaMenuTarget* target = [[QuantaMenuTarget alloc] init];
  [target setOnInvoked:std::move(on_invoked)];
  NSMenu* main_menu = [[NSMenu alloc] init];

  auto add_action = [&](NSMenu* target_menu, NSString* title, NSString* eq,
                        NSEventModifierFlags mask, std::function<void()> fn) {
    NSMenuItem* item = [[NSMenuItem alloc] initWithTitle:title
                                                 action:@selector(invoke:)
                                          keyEquivalent:eq];
    [item setKeyEquivalentModifierMask:mask];
    [item setTarget:target];
    [item setTag:[target registerAction:std::move(fn)]];
    [target_menu addItem:item];
    [item release];
  };

  // 第一个应用菜单（Quanta）：收纳关于、偏好设置、隐藏与退出，符合 macOS 菜单规范。
  NSMenuItem* app_item = [[NSMenuItem alloc] init];
  NSMenu* app_menu = [[NSMenu alloc] initWithTitle:@"Quanta"];
  add_action(app_menu, @"关于 Quanta", @"", 0, [&ws] { ws.show_about(); });
  [app_menu addItem:[NSMenuItem separatorItem]];
  add_action(app_menu, @"设置…", @",", NSEventModifierFlagCommand, [&ws] { ws.show_settings(); });
  [app_menu addItem:[NSMenuItem separatorItem]];
  NSMenuItem* hide_item = [[NSMenuItem alloc] initWithTitle:@"隐藏 Quanta"
                                                     action:@selector(hide:)
                                              keyEquivalent:@"h"];
  [app_menu addItem:hide_item];
  [hide_item release];
  NSMenuItem* hide_others = [[NSMenuItem alloc] initWithTitle:@"隐藏其他"
                                                       action:@selector(hideOtherApplications:)
                                                keyEquivalent:@"h"];
  [hide_others setKeyEquivalentModifierMask:NSEventModifierFlagCommand | NSEventModifierFlagOption];
  [app_menu addItem:hide_others];
  [hide_others release];
  NSMenuItem* show_all = [[NSMenuItem alloc] initWithTitle:@"全部显示"
                                                    action:@selector(unhideAllApplications:)
                                             keyEquivalent:@""];
  [app_menu addItem:show_all];
  [show_all release];
  [app_menu addItem:[NSMenuItem separatorItem]];
  add_action(app_menu, @"退出 Quanta", @"q", NSEventModifierFlagCommand,
             [&ws] { ws.request_quit(); });
  [app_item setSubmenu:app_menu];
  [main_menu addItem:app_item];
  [app_menu release];
  [app_item release];

  for (const ui::Menu& m : ws.menus()) {
    NSString* top_title = [NSString stringWithUTF8String:m.title.c_str()];
    if (!top_title) continue;
    NSMenuItem* top_item = [[NSMenuItem alloc] init];
    NSMenu* sub = [[NSMenu alloc] initWithTitle:top_title];
    for (const ui::MenuEntry& e : m.entries) {
      if (e.separator) {
        [sub addItem:[NSMenuItem separatorItem]];
        continue;
      }
      if ((m.title == "文件" && e.label == "退出") || (m.title == "帮助" && e.label == "关于")) {
        continue;
      }
      NSString* label = [NSString stringWithUTF8String:e.label.c_str()];
      if (!label) continue;
      NSString* eq = @"";
      NSEventModifierFlags mask = 0;
      accel_to_macos(e.accel, &eq, &mask);
      if (eq.length == 0 && !e.accel.empty()) {
        std::string hint = e.accel;
        for (size_t pos = 0; (pos = hint.find("Ctrl+", pos)) != std::string::npos;) {
          hint.replace(pos, 5, "⌘");
          pos += 3;
        }
        NSString* h = [NSString stringWithUTF8String:hint.c_str()];
        if (h) label = [NSString stringWithFormat:@"%@  (%@)", label, h];
      }
      add_action(sub, label, eq, mask, e.run);
    }
    while (sub.numberOfItems > 0 && [[sub itemAtIndex:sub.numberOfItems - 1] isSeparatorItem]) {
      [sub removeItemAtIndex:sub.numberOfItems - 1];
    }
    [top_item setSubmenu:sub];
    [main_menu addItem:top_item];
    [sub release];
    [top_item release];
  }

  [NSApp setMainMenu:main_menu];
  [main_menu release];
  return target;
}

}  // namespace platform
