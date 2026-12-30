#include "platform/linux/dialogs.h"

#include <gio/gio.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include "core/file.h"

namespace platform {
namespace {

constexpr char kPortalBus[] = "org.freedesktop.portal.Desktop";
constexpr char kPortalPath[] = "/org/freedesktop/portal/desktop";
constexpr char kFileChooserIface[] = "org.freedesktop.portal.FileChooser";
constexpr char kRequestIface[] = "org.freedesktop.portal.Request";

enum class PortalStatus { Selected, Cancelled, Unavailable };

std::string uri_to_path(const std::string& uri) {
  std::string p = uri;
  if (p.rfind("file://", 0) == 0) {
    p = p.substr(7);
    if (!p.empty() && p[0] != '/') {
      const size_t slash = p.find('/');
      p = slash == std::string::npos ? std::string() : p.substr(slash);
    }
  }
  std::string out;
  for (size_t i = 0; i < p.size(); ++i) {
    if (p[i] == '%' && i + 2 < p.size()) {
      const auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
      };
      const int hi = hex(p[i + 1]);
      const int lo = hex(p[i + 2]);
      if (hi >= 0 && lo >= 0) {
        out.push_back(static_cast<char>(hi * 16 + lo));
        i += 2;
        continue;
      }
    }
    out.push_back(p[i]);
  }
  return out;
}

bool command_exists(const char* name) {
  if (!name || !*name) return false;
  const char* path_env = std::getenv("PATH");
  if (!path_env) return false;
  const std::string paths(path_env);
  size_t pos = 0;
  while (pos <= paths.size()) {
    const size_t sep = paths.find(':', pos);
    const std::string dir =
        paths.substr(pos, sep == std::string::npos ? std::string::npos : sep - pos);
    if (!dir.empty()) {
      const std::string full = dir + "/" + name;
      if (::access(full.c_str(), X_OK) == 0) return true;
    }
    if (sep == std::string::npos) break;
    pos = sep + 1;
  }
  return false;
}

bool portal_service_available() {
  GError* err = nullptr;
  GDBusConnection* conn = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
  if (!conn) {
    if (err) g_error_free(err);
    return false;
  }
  gboolean has_owner = FALSE;
  if (GVariant* r = g_dbus_connection_call_sync(
          conn, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
          "NameHasOwner", g_variant_new("(s)", kPortalBus), G_VARIANT_TYPE("(b)"),
          G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, &err)) {
    g_variant_get(r, "(b)", &has_owner);
    g_variant_unref(r);
  } else if (err) {
    g_error_free(err);
    err = nullptr;
  }
  if (!has_owner) {
    if (GVariant* r = g_dbus_connection_call_sync(
            conn, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
            "ListActivatableNames", nullptr, G_VARIANT_TYPE("(as)"),
            G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, &err)) {
      GVariantIter* iter = nullptr;
      const char* name = nullptr;
      g_variant_get(r, "(as)", &iter);
      while (g_variant_iter_loop(iter, "&s", &name)) {
        if (std::strcmp(name, kPortalBus) == 0) {
          has_owner = TRUE;
          break;
        }
      }
      g_variant_iter_free(iter);
      g_variant_unref(r);
    } else if (err) {
      g_error_free(err);
    }
  }
  g_object_unref(conn);
  return has_owner != FALSE;
}

std::string resolve_existing_dir(const std::string& hint, bool fallback_parent) {
  std::error_code ec;
  std::filesystem::path p = hint.empty() ? std::filesystem::current_path(ec) : core::to_path(hint);
  if (ec) return {};
  if (p.is_relative()) {
    const std::filesystem::path abs = std::filesystem::absolute(p, ec);
    if (!ec) p = abs;
  }
  if (std::filesystem::is_directory(p, ec)) return core::from_path(p);
  if (fallback_parent && !p.parent_path().empty() &&
      std::filesystem::is_directory(p.parent_path(), ec)) {
    return core::from_path(p.parent_path());
  }
  const std::filesystem::path cwd = std::filesystem::current_path(ec);
  return ec ? std::string() : core::from_path(cwd);
}

struct PortalWait {
  bool done = false;
  guint32 response = 2;
  std::string path;
  std::string req_path;
};

void on_portal_response(GDBusConnection*, const char*, const char* object_path, const char*,
                        const char* signal_name, GVariant* params, gpointer user) {
  if (std::strcmp(signal_name, "Response") != 0) return;
  auto* wait = static_cast<PortalWait*>(user);
  if (!wait->req_path.empty() && object_path && wait->req_path != object_path) return;
  guint32 response = 2;
  GVariant* results = nullptr;
  g_variant_get(params, "(u@a{sv})", &response, &results);
  wait->response = response;
  if (response == 0 && results) {
    if (GVariant* uris = g_variant_lookup_value(results, "uris", G_VARIANT_TYPE_STRING_ARRAY)) {
      const gsize n = g_variant_n_children(uris);
      if (n > 0) {
        const char* first = nullptr;
        g_variant_get_child(uris, 0, "&s", &first);
        if (first && *first) wait->path = uri_to_path(first);
      }
      g_variant_unref(uris);
    }
  }
  if (results) g_variant_unref(results);
  wait->done = true;
}

std::string portal_sender_token(GDBusConnection* conn) {
  const char* unique = g_dbus_connection_get_unique_name(conn);
  if (!unique) return {};
  std::string out;
  for (const char* p = unique; *p; ++p) {
    if (*p == ':') continue;
    out.push_back(*p == '.' ? '_' : *p);
  }
  return out;
}

PortalStatus run_portal_chooser(unsigned long parent_xid, const std::string& parent_window,
                                const char* method, const char* title, bool directory,
                                const std::string& folder, const std::string& name,
                                std::string& out, const ModalPump& pump) {
  GError* err = nullptr;
  GDBusConnection* conn = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
  if (!conn) {
    if (err) g_error_free(err);
    return PortalStatus::Unavailable;
  }

  static std::atomic<unsigned> seq{0};
  const std::string token =
      "quanta_" + std::to_string(::getpid()) + "_" + std::to_string(++seq);
  const std::string sender_tok = portal_sender_token(conn);

  PortalWait wait;
  if (!sender_tok.empty())
    wait.req_path = "/org/freedesktop/portal/desktop/request/" + sender_tok + "/" + token;

  // 在发起 OpenFile/SaveFile 之前先订阅 Response，防止同步应答过快丢信号。
  const guint sub = g_dbus_connection_signal_subscribe(
      conn, kPortalBus, kRequestIface, "Response",
      wait.req_path.empty() ? nullptr : wait.req_path.c_str(), nullptr,
      G_DBUS_SIGNAL_FLAGS_NONE, on_portal_response, &wait, nullptr);

  std::string parent_str = parent_window;
  if (parent_str.empty() && parent_xid != 0) {
    char buf[32] = {};
    std::snprintf(buf, sizeof(buf), "x11:%lx", parent_xid);
    parent_str = buf;
  }

  GVariantBuilder opts;
  g_variant_builder_init(&opts, G_VARIANT_TYPE("a{sv}"));
  g_variant_builder_add(&opts, "{sv}", "handle_token", g_variant_new_string(token.c_str()));
  g_variant_builder_add(&opts, "{sv}", "modal", g_variant_new_boolean(TRUE));
  if (!folder.empty())
    g_variant_builder_add(&opts, "{sv}", "current_folder",
                          g_variant_new_bytestring(folder.c_str()));
  if (std::strcmp(method, "OpenFile") == 0) {
    g_variant_builder_add(&opts, "{sv}", "multiple", g_variant_new_boolean(FALSE));
    g_variant_builder_add(&opts, "{sv}", "directory",
                          g_variant_new_boolean(directory ? TRUE : FALSE));
  } else if (!name.empty()) {
    g_variant_builder_add(&opts, "{sv}", "current_name", g_variant_new_string(name.c_str()));
  }

  GVariant* res = g_dbus_connection_call_sync(
      conn, kPortalBus, kPortalPath, kFileChooserIface, method,
      g_variant_new("(ssa{sv})", parent_str.c_str(), title, &opts), G_VARIANT_TYPE("(o)"),
      G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, &err);
  if (!res) {
    if (err) g_error_free(err);
    g_dbus_connection_signal_unsubscribe(conn, sub);
    g_object_unref(conn);
    return PortalStatus::Unavailable;
  }
  const char* actual_path = nullptr;
  g_variant_get(res, "(&o)", &actual_path);
  if (actual_path && *actual_path) wait.req_path = actual_path;
  g_variant_unref(res);

  GMainContext* ctx = g_main_context_default();
  bool aborted = false;
  while (!wait.done) {
    while (g_main_context_iteration(ctx, FALSE)) {
      if (wait.done) break;
    }
    if (wait.done) break;
    if (pump) {
      if (!pump()) {
        aborted = true;
        if (!wait.req_path.empty()) {
          GError* close_err = nullptr;
          if (GVariant* cr = g_dbus_connection_call_sync(
                  conn, kPortalBus, wait.req_path.c_str(), kRequestIface, "Close", nullptr,
                  nullptr, G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, &close_err)) {
            g_variant_unref(cr);
          } else if (close_err) {
            g_error_free(close_err);
          }
        }
        break;
      }
    } else {
      g_main_context_iteration(ctx, TRUE);
    }
  }

  g_dbus_connection_signal_unsubscribe(conn, sub);
  g_object_unref(conn);

  if (aborted) {
    out.clear();
    return PortalStatus::Cancelled;
  }
  if (wait.response == 0 && !wait.path.empty()) {
    out = std::move(wait.path);
    return PortalStatus::Selected;
  }
  out.clear();
  return PortalStatus::Cancelled;
}

bool run_external_tool(const std::vector<std::string>& args, std::string& out, int& exit_code,
                       const ModalPump& pump) {
  int fds[2] = {-1, -1};
  if (::pipe(fds) != 0) return false;

  const pid_t pid = ::fork();
  if (pid < 0) {
    ::close(fds[0]);
    ::close(fds[1]);
    return false;
  }
  if (pid == 0) {
    ::close(fds[0]);
    ::dup2(fds[1], STDOUT_FILENO);
    ::close(fds[1]);
    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (const std::string& s : args) argv.push_back(const_cast<char*>(s.c_str()));
    argv.push_back(nullptr);
    ::execvp(argv[0], argv.data());
    ::_exit(127);
  }

  ::close(fds[1]);
  out.clear();
  bool eof = false;
  bool aborted = false;
  char buf[4096];
  while (!eof) {
    struct pollfd pfd{fds[0], POLLIN, 0};
    const int pr = ::poll(&pfd, 1, pump ? 0 : 200);
    if (pr > 0 && (pfd.revents & (POLLIN | POLLHUP | POLLERR))) {
      const ssize_t n = ::read(fds[0], buf, sizeof(buf));
      if (n > 0)
        out.append(buf, static_cast<size_t>(n));
      else if (n == 0)
        eof = true;
      else if (errno != EINTR && errno != EAGAIN)
        eof = true;
    }
    if (!eof && pump && !pump()) {
      aborted = true;
      ::kill(pid, SIGTERM);
      break;
    }
  }
  ::close(fds[0]);

  int status = 0;
  while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
  if (aborted) {
    out.clear();
    exit_code = 1;
    return true;
  }
  exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
  return exit_code != 127;
}

std::string first_nonempty_line(const std::string& s) {
  size_t pos = 0;
  while (pos < s.size()) {
    const size_t nl = s.find('\n', pos);
    std::string line = s.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (!line.empty()) return line;
    if (nl == std::string::npos) break;
    pos = nl + 1;
  }
  return {};
}

bool run_cli_chooser(bool folder, bool save, const std::string& title,
                     const std::string& start_path, std::string& out, const ModalPump& pump) {
  const char* desktop = std::getenv("XDG_CURRENT_DESKTOP");
  const bool kde = desktop && std::string(desktop).find("KDE") != std::string::npos;

  const auto try_zenity = [&](bool& ran) -> bool {
    if (!command_exists("zenity")) return false;
    std::vector<std::string> args = {"zenity", "--file-selection", "--modal", "--title=" + title};
    if (folder) args.push_back("--directory");
    if (save) args.push_back("--save");
    if (!start_path.empty()) args.push_back("--filename=" + start_path);
    std::string stdout_text;
    int code = -1;
    if (!run_external_tool(args, stdout_text, code, pump)) return false;
    ran = true;
    if (code != 0) {
      out.clear();
      return true;
    }
    out = first_nonempty_line(stdout_text);
    if (folder && !out.empty() && !std::filesystem::is_directory(core::to_path(out)))
      out.clear();
    return true;
  };

  const auto try_kdialog = [&](bool& ran) -> bool {
    if (!command_exists("kdialog")) return false;
    std::vector<std::string> args = {"kdialog"};
    if (folder) {
      args.push_back("--getexistingdirectory");
      args.push_back(start_path.empty() ? "." : start_path);
    } else if (save) {
      args.push_back("--getsavefilename");
      args.push_back(start_path.empty() ? "." : start_path);
    } else {
      args.push_back("--getopenfilename");
      args.push_back(start_path.empty() ? "." : start_path);
    }
    std::string stdout_text;
    int code = -1;
    if (!run_external_tool(args, stdout_text, code, pump)) return false;
    ran = true;
    if (code != 0) {
      out.clear();
      return true;
    }
    out = first_nonempty_line(stdout_text);
    if (folder && !out.empty() && !std::filesystem::is_directory(core::to_path(out)))
      out.clear();
    return true;
  };

  bool ran = false;
  if (kde) {
    if (try_kdialog(ran) && ran) return true;
    if (try_zenity(ran) && ran) return true;
  } else {
    if (try_zenity(ran) && ran) return true;
    if (try_kdialog(ran) && ran) return true;
  }
  return false;
}

}  // namespace

bool linux_dialogs_available() {
  return command_exists("zenity") || command_exists("kdialog") || portal_service_available();
}

bool pick_folder_dialog(unsigned long parent_xid, const std::string& start, std::string& out,
                        const ModalPump& pump, const std::string& parent_window) {
  out.clear();
  const std::string dir = resolve_existing_dir(start, true);
  const PortalStatus st = run_portal_chooser(parent_xid, parent_window, "OpenFile", "打开文件夹",
                                             true, dir, {}, out, pump);
  if (st == PortalStatus::Selected) return true;
  if (st == PortalStatus::Cancelled) return true;
  const std::string hint = dir.empty() ? std::string("./") : (dir + "/");
  return run_cli_chooser(true, false, "打开文件夹", hint, out, pump);
}

bool pick_file_dialog(unsigned long parent_xid, bool save, const std::string& suggested,
                      std::string& out, const ModalPump& pump,
                      const std::string& parent_window) {
  out.clear();
  std::string dir;
  std::string name;
  std::error_code ec;
  const std::filesystem::path p = core::to_path(suggested);
  if (save) {
    if (!suggested.empty() && std::filesystem::is_directory(p, ec)) {
      dir = resolve_existing_dir(suggested, false);
    } else if (!suggested.empty()) {
      dir = resolve_existing_dir(core::from_path(p.parent_path()), true);
      name = core::from_path(p.filename());
    } else {
      dir = resolve_existing_dir({}, false);
    }
    const PortalStatus st = run_portal_chooser(parent_xid, parent_window, "SaveFile", "另存为",
                                               false, dir, name, out, pump);
    if (st == PortalStatus::Selected || st == PortalStatus::Cancelled) return true;
    std::string hint = dir;
    if (!name.empty()) hint = dir.empty() ? name : (dir + "/" + name);
    return run_cli_chooser(false, true, "另存为", hint, out, pump);
  }

  dir = resolve_existing_dir(suggested, true);
  const PortalStatus st = run_portal_chooser(parent_xid, parent_window, "OpenFile", "打开文件",
                                             false, dir, {}, out, pump);
  if (st == PortalStatus::Selected || st == PortalStatus::Cancelled) return true;
  const std::string hint = dir.empty() ? std::string() : (dir + "/");
  return run_cli_chooser(false, false, "打开文件", hint, out, pump);
}

}  // namespace platform
