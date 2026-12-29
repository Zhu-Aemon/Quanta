#include "platform/x11/clipboard_x11.h"

#include <X11/Xatom.h>

#include <unistd.h>

namespace platform {

void ClipboardX11::bind(Display* dpy, Window win) {
  dpy_ = dpy;
  win_ = win;
  clip_ = XInternAtom(dpy_, "CLIPBOARD", False);
  utf8_ = XInternAtom(dpy_, "UTF8_STRING", False);
  targets_ = XInternAtom(dpy_, "TARGETS", False);
  png_ = XInternAtom(dpy_, "image/png", False);
}

void ClipboardX11::set(std::string_view text) {
  content_.assign(text);
  image_ = false;
  XSetSelectionOwner(dpy_, clip_, win_, CurrentTime);
  XFlush(dpy_);
}

void ClipboardX11::set_image(std::string_view png) {
  if (!dpy_ || png.empty()) return;
  content_.assign(png);
  image_ = true;
  XSetSelectionOwner(dpy_, clip_, win_, CurrentTime);
  XFlush(dpy_);
}

std::string ClipboardX11::get() {
  if (!dpy_) return {};
  // 自己刚复制的，不必走一轮往返；自己放进去的是图片时没有文本可给。
  if (XGetSelectionOwner(dpy_, clip_) == win_) return image_ ? std::string() : content_;
  const Atom prop = XInternAtom(dpy_, "QUANTA_CLIP", False);
  XConvertSelection(dpy_, clip_, utf8_, prop, win_, CurrentTime);
  XFlush(dpy_);
  for (int i = 0; i < 500; ++i) {
    XEvent ev;
    // 只取 SelectionNotify：其它事件留在队列里，不会被这次同步等待吃掉
    if (XCheckTypedWindowEvent(dpy_, win_, SelectionNotify, &ev)) {
      if (ev.xselection.property == None) return {};
      Atom type = 0;
      int format = 0;
      unsigned long items = 0;
      unsigned long after = 0;
      unsigned char* data = nullptr;
      XGetWindowProperty(dpy_, win_, prop, 0, ~0L, True, AnyPropertyType, &type, &format, &items, &after,
                         &data);
      std::string out;
      if (data) {
        out.assign(reinterpret_cast<char*>(data), items);
        XFree(data);
      }
      return out;
    }
    usleep(2000);  // 2ms，最多等 1s
  }
  return {};
}

std::string ClipboardX11::get_image() {
  if (!dpy_) return {};
  if (XGetSelectionOwner(dpy_, clip_) == win_) return image_ ? content_ : std::string();
  const Atom prop = XInternAtom(dpy_, "QUANTA_CLIP_IMG", False);
  XConvertSelection(dpy_, clip_, png_, prop, win_, CurrentTime);
  XFlush(dpy_);
  for (int i = 0; i < 500; ++i) {
    XEvent ev;
    if (XCheckTypedWindowEvent(dpy_, win_, SelectionNotify, &ev)) {
      if (ev.xselection.property == None) return {};
      Atom type = 0;
      int format = 0;
      unsigned long items = 0;
      unsigned long after = 0;
      unsigned char* data = nullptr;
      XGetWindowProperty(dpy_, win_, prop, 0, ~0L, True, AnyPropertyType, &type, &format, &items,
                         &after, &data);
      std::string out;
      if (data) {
        out.assign(reinterpret_cast<char*>(data), items);
        XFree(data);
      }
      return out;
    }
    usleep(2000);  // 2ms，最多等 1s
  }
  return {};
}

void ClipboardX11::serve_request(XEvent& ev) {
  XSelectionRequestEvent& req = ev.xselectionrequest;
  XSelectionEvent reply{};
  reply.type = SelectionNotify;
  reply.display = req.display;
  reply.requestor = req.requestor;
  reply.selection = req.selection;
  reply.target = req.target;
  reply.time = req.time;
  reply.property = None;

  if (req.property == None) req.property = req.target;  // ICCCM 老请求方的写法

  if (req.target == targets_) {
    Atom list[3] = {utf8_, XA_STRING, png_};
    int count = image_ ? 0 : 2;
    if (image_) list[count++] = png_;
    XChangeProperty(dpy_, req.requestor, req.property, XA_ATOM, 32, PropModeReplace,
                    reinterpret_cast<unsigned char*>(list), count);
    reply.property = req.property;
  } else if (image_ && req.target == png_) {
    XChangeProperty(dpy_, req.requestor, req.property, png_, 8, PropModeReplace,
                    reinterpret_cast<const unsigned char*>(content_.data()),
                    static_cast<int>(content_.size()));
    reply.property = req.property;
  } else if (!image_ && (req.target == utf8_ || req.target == XA_STRING)) {
    XChangeProperty(dpy_, req.requestor, req.property, req.target, 8, PropModeReplace,
                    reinterpret_cast<const unsigned char*>(content_.data()),
                    static_cast<int>(content_.size()));
    reply.property = req.property;
  }
  XSendEvent(dpy_, req.requestor, False, 0, reinterpret_cast<XEvent*>(&reply));
  XFlush(dpy_);
}

}  // namespace platform
