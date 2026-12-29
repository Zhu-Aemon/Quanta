#include "agent/agent_server.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <poll.h>
#include <sys/utsname.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <vector>

#include "core/file.h"
#include "core/json.h"
#include "core/remote_mux.h"
#include "core/search.h"
#include "core/shell.h"
#include "core/version.h"
#include "core/vfs.h"
#include "platform/exec.h"
#include "platform/file_ops.h"
#include "platform/ports.h"
#include "platform/process.h"
#include "platform/shell.h"
#include "platform/subprocess.h"
#include "platform/tcp.h"
#include "platform/watch.h"

namespace agent {
namespace {

bool write_all_fd(int fd, std::string_view data) {
  size_t off = 0;
  while (off < data.size()) {
    const ssize_t n = ::write(fd, data.data() + off, data.size() - off);
    if (n > 0) {
      off += static_cast<size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) continue;
    return false;
  }
  return true;
}

std::string arch_name() {
  struct utsname u{};
  if (::uname(&u) == 0) return u.machine;
  return "unknown";
}

bool atomic_write_remote_file(const std::string& path, std::string_view bytes, std::string& err) {
  namespace fs = std::filesystem;
  std::error_code ec;
  const fs::path io = core::io_path(path);
  const bool exists = fs::exists(io, ec);
  if (ec) {
    err = "检查目标文件失败: " + path;
    return false;
  }
  fs::perms perms = fs::perms::unknown;
  if (exists) {
    perms = fs::status(io, ec).permissions();
    if (ec) {
      err = "读取文件权限失败: " + path;
      return false;
    }
    const fs::perms writable =
        fs::perms::owner_write | fs::perms::group_write | fs::perms::others_write;
    if ((perms & writable) == fs::perms::none) {
      err = "文件只读: " + path;
      return false;
    }
  }
  std::string target = path;
  if (exists && fs::is_symlink(io, ec) && !ec) {
    const fs::path resolved = fs::canonical(io, ec);
    if (!ec) target = core::from_path(resolved);
  } else {
    const fs::path parent = fs::path(target).parent_path();
    if (!parent.empty()) fs::create_directories(parent, ec);
  }
  static std::atomic<uint64_t> seq{0};
  const std::string tmp =
      target + ".quanta-agent-" + std::to_string(::getpid()) + "-" + std::to_string(++seq) + ".tmp";
  {
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out) {
      err = "写不了临时文件: " + tmp;
      return false;
    }
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    out.flush();
    if (!out) {
      out.close();
      fs::remove(tmp, ec);
      err = "写入失败: " + path;
      return false;
    }
  }
  try {
    platform::sync_file(tmp);
    if (exists) fs::permissions(tmp, perms, fs::perm_options::replace, ec);
    platform::replace_file(tmp, target);
  } catch (const std::exception& e) {
    fs::remove(tmp, ec);
    err = e.what();
    return false;
  }
  return true;
}

class AgentSession {
 public:
  explicit AgentSession(int out_fd) : out_fd_(out_fd) {
    core::set_dir_lister(platform::list_dir);
    if (::pipe(wake_pipe_) == 0) {
      ::fcntl(wake_pipe_[0], F_SETFL, ::fcntl(wake_pipe_[0], F_GETFL, 0) | O_NONBLOCK);
      ::fcntl(wake_pipe_[1], F_SETFL, ::fcntl(wake_pipe_[1], F_GETFL, 0) | O_NONBLOCK);
    } else {
      wake_pipe_[0] = -1;
      wake_pipe_[1] = -1;
    }
    for (int i = 0; i < 4; ++i) {
      workers_.emplace_back([this] { worker_loop(); });
    }
    pump_thread_ = std::thread([this] { stream_pump_loop(); });
  }

  ~AgentSession() { stop(); }

  void stop() {
    {
      std::lock_guard<std::mutex> lk(rpc_mu_);
      stop_ = true;
    }
    rpc_cv_.notify_all();
    wake_pump();
    for (std::thread& t : workers_) {
      if (t.joinable()) t.join();
    }
    workers_.clear();
    if (pump_thread_.joinable()) pump_thread_.join();
    watcher_.stop();
    {
      std::lock_guard<std::mutex> lk(streams_mu_);
      for (auto& [id, st] : streams_) {
        if (st.shell) st.shell->stop();
        if (st.proc) st.proc->kill();
        if (st.sub) st.sub->stop();
        if (st.tcp) st.tcp->stop();
      }
      streams_.clear();
    }
    if (wake_pipe_[0] >= 0) ::close(wake_pipe_[0]);
    if (wake_pipe_[1] >= 0) ::close(wake_pipe_[1]);
    wake_pipe_[0] = wake_pipe_[1] = -1;
  }

  void on_frame(const core::MuxFrame& f) {
    switch (f.kind) {
      case core::MuxKind::RpcReq: {
        std::lock_guard<std::mutex> lk(rpc_mu_);
        rpc_queue_.push_back(PendingRpc{f.stream_id, std::string(f.payload)});
        rpc_cv_.notify_one();
        break;
      }
      case core::MuxKind::StreamData: {
        std::lock_guard<std::mutex> lk(streams_mu_);
        auto it = streams_.find(f.stream_id);
        if (it == streams_.end()) break;
        if (it->second.shell) it->second.shell->write(f.payload);
        if (it->second.proc) it->second.proc->write(f.payload);
        if (it->second.sub) it->second.sub->write(f.payload);
        if (it->second.tcp) it->second.tcp->write(f.payload);
        break;
      }
      case core::MuxKind::StreamResize: {
        int cols = 0;
        int rows = 0;
        if (!core::decode_resize_payload(f.payload, cols, rows)) break;
        std::lock_guard<std::mutex> lk(streams_mu_);
        auto it = streams_.find(f.stream_id);
        if (it != streams_.end() && it->second.shell) it->second.shell->resize(cols, rows);
        break;
      }
      case core::MuxKind::StreamClose: {
        close_stream(f.stream_id);
        break;
      }
      default:
        break;
    }
  }

 private:
  struct PendingRpc {
    uint32_t req_id = 0;
    std::string payload;
  };

  struct StreamEntry {
    std::unique_ptr<platform::Shell> shell;
    std::unique_ptr<platform::ProcessHost> proc;
    std::unique_ptr<platform::Subprocess> sub;
    std::unique_ptr<platform::TcpTransport> tcp;
  };

  void wake_pump() {
    if (wake_pipe_[1] >= 0) {
      const char b = 1;
      const ssize_t ignored = ::write(wake_pipe_[1], &b, 1);
      (void)ignored;
    }
  }

  void send_frame(uint32_t stream_id, core::MuxKind kind, std::string_view payload) {
    const std::string wire = core::encode_mux_frame(stream_id, kind, payload);
    std::lock_guard<std::mutex> lk(write_mu_);
    write_all_fd(out_fd_, wire);
  }

  void send_rpc_resp(uint32_t req_id, const core::Json& meta, std::string_view raw = {}) {
    send_frame(req_id, core::MuxKind::RpcResp, core::encode_rpc_payload(meta.dump(), raw));
  }

  void send_event(const core::Json& meta, std::string_view raw = {}) {
    send_frame(0, core::MuxKind::Event, core::encode_rpc_payload(meta.dump(), raw));
  }

  void close_stream(uint32_t id) {
    std::unique_ptr<platform::Shell> sh;
    std::unique_ptr<platform::ProcessHost> pr;
    std::unique_ptr<platform::Subprocess> su;
    std::unique_ptr<platform::TcpTransport> tc;
    {
      std::lock_guard<std::mutex> lk(streams_mu_);
      auto it = streams_.find(id);
      if (it == streams_.end()) return;
      sh = std::move(it->second.shell);
      pr = std::move(it->second.proc);
      su = std::move(it->second.sub);
      tc = std::move(it->second.tcp);
      streams_.erase(it);
    }
    if (sh) sh->stop();
    if (pr) pr->kill();
    if (su) su->stop();
    if (tc) tc->stop();
    wake_pump();
  }

  void worker_loop() {
    while (true) {
      PendingRpc task;
      {
        std::unique_lock<std::mutex> lk(rpc_mu_);
        rpc_cv_.wait(lk, [this] { return stop_ || !rpc_queue_.empty(); });
        if (stop_ && rpc_queue_.empty()) return;
        task = std::move(rpc_queue_.front());
        rpc_queue_.pop_front();
      }
      handle_rpc(task.req_id, task.payload);
    }
  }

  void handle_rpc(uint32_t req_id, std::string_view payload) {
    std::string_view meta_sv;
    std::string_view raw;
    if (!core::decode_rpc_payload(payload, meta_sv, raw)) {
      core::Json resp = core::Json::object();
      resp.set("ok", core::Json(false));
      resp.set("error", core::Json("invalid rpc payload"));
      send_rpc_resp(req_id, resp);
      return;
    }
    std::string jerr;
    const core::Json req = core::Json::parse(std::string(meta_sv), &jerr);
    if (!jerr.empty() || !req.is_object()) {
      core::Json resp = core::Json::object();
      resp.set("ok", core::Json(false));
      resp.set("error", core::Json("invalid rpc json"));
      send_rpc_resp(req_id, resp);
      return;
    }
    const core::Json* op_j = req.find("op");
    const std::string op = op_j && op_j->is_string() ? op_j->str() : std::string();
    auto str_arg = [&](const char* key) -> std::string {
      const core::Json* v = req.find(key);
      return v && v->is_string() ? v->str() : std::string();
    };
    auto int_arg = [&](const char* key, int def = 0) -> int {
      const core::Json* v = req.find(key);
      return v && v->is_number() ? static_cast<int>(v->number()) : def;
    };

    core::Json resp = core::Json::object();
    if (op == "hello") {
      resp.set("ok", core::Json(true));
      resp.set("version", core::Json(core::app_version()));
      resp.set("os", core::Json("linux"));
      resp.set("arch", core::Json(arch_name()));
      resp.set("home", core::Json(core::local_vfs().home_dir()));
      resp.set("pid", core::Json(static_cast<double>(::getpid())));
      send_rpc_resp(req_id, resp);
      return;
    }
    if (op == "stat") {
      const core::FileStat st = core::local_vfs().stat(str_arg("path"));
      resp.set("ok", core::Json(true));
      resp.set("exists", core::Json(st.exists));
      resp.set("is_dir", core::Json(st.is_dir));
      resp.set("is_regular", core::Json(st.is_regular));
      resp.set("size", core::Json(static_cast<double>(st.size)));
      resp.set("mtime_ns", core::Json(static_cast<double>(st.mtime_ns)));
      send_rpc_resp(req_id, resp);
      return;
    }
    if (op == "read_file") {
      std::string out;
      std::string err;
      const bool ok = core::local_vfs().read_file(str_arg("path"), out, &err);
      resp.set("ok", core::Json(ok));
      if (!ok) resp.set("error", core::Json(err));
      send_rpc_resp(req_id, resp, ok ? out : std::string_view{});
      return;
    }
    if (op == "write_file") {
      std::string err;
      const bool ok = atomic_write_remote_file(str_arg("path"), raw, err);
      resp.set("ok", core::Json(ok));
      if (!ok) resp.set("error", core::Json(err));
      send_rpc_resp(req_id, resp);
      return;
    }
    if (op == "list_dir") {
      core::Json arr = core::Json::array();
      for (const core::DirEntry& e : platform::list_dir(str_arg("path"))) {
        core::Json item = core::Json::object();
        item.set("name", core::Json(e.name));
        item.set("dir", core::Json(e.dir));
        arr.push(std::move(item));
      }
      resp.set("ok", core::Json(true));
      resp.set("entries", std::move(arr));
      send_rpc_resp(req_id, resp);
      return;
    }
    if (op == "disk_probe") {
      core::Json dirs_obj = core::Json::object();
      if (const core::Json* dirs = req.find("dirs"); dirs && dirs->array_items()) {
        for (const core::Json& dp : *dirs->array_items()) {
          if (!dp.is_string() || dp.str().empty()) continue;
          core::Json arr = core::Json::array();
          for (const core::DirEntry& e : platform::list_dir(dp.str())) {
            core::Json item = core::Json::object();
            item.set("name", core::Json(e.name));
            item.set("dir", core::Json(e.dir));
            arr.push(std::move(item));
          }
          dirs_obj.set(dp.str(), std::move(arr));
        }
      }
      core::Json files_obj = core::Json::object();
      if (const core::Json* files = req.find("files"); files && files->array_items()) {
        for (const core::Json& fp : *files->array_items()) {
          if (!fp.is_string() || fp.str().empty()) continue;
          const core::FileStat st = core::local_vfs().stat(fp.str());
          core::Json item = core::Json::object();
          item.set("exists", core::Json(st.exists));
          item.set("is_dir", core::Json(st.is_dir));
          item.set("is_regular", core::Json(st.is_regular));
          item.set("size", core::Json(static_cast<double>(st.size)));
          item.set("mtime_ns", core::Json(static_cast<double>(st.mtime_ns)));
          files_obj.set(fp.str(), std::move(item));
        }
      }
      resp.set("ok", core::Json(true));
      resp.set("dirs", std::move(dirs_obj));
      resp.set("files", std::move(files_obj));
      send_rpc_resp(req_id, resp);
      return;
    }
    if (op == "mkdir_p") {
      resp.set("ok", core::Json(core::local_vfs().mkdir_p(str_arg("path"))));
      send_rpc_resp(req_id, resp);
      return;
    }
    if (op == "remove_file") {
      resp.set("ok", core::Json(core::local_vfs().remove_file(str_arg("path"))));
      send_rpc_resp(req_id, resp);
      return;
    }
    if (op == "remove_tree") {
      resp.set("ok", core::Json(platform::remove_tree(str_arg("path"))));
      send_rpc_resp(req_id, resp);
      return;
    }
    if (op == "copy_tree") {
      resp.set("ok", core::Json(platform::copy_tree(str_arg("src"), str_arg("dst"))));
      send_rpc_resp(req_id, resp);
      return;
    }
    if (op == "rename") {
      resp.set("ok", core::Json(core::local_vfs().rename_path(str_arg("src"), str_arg("dst"))));
      send_rpc_resp(req_id, resp);
      return;
    }
    if (op == "realpath") {
      std::error_code ec;
      const std::string p = str_arg("path");
      const std::filesystem::path can = std::filesystem::weakly_canonical(p, ec);
      resp.set("ok", core::Json(true));
      resp.set("path", core::Json(ec ? core::posix_normalize(p) : can.string()));
      send_rpc_resp(req_id, resp);
      return;
    }
    if (op == "exec") {
      const platform::ExecResult r = platform::exec(str_arg("cmd"));
      resp.set("ok", core::Json(true));
      resp.set("code", core::Json(r.code));
      send_rpc_resp(req_id, resp, r.out);
      return;
    }
    if (op == "tool_check") {
      const std::string name = str_arg("name");
      const bool exists_only = str_arg("mode") == "exists";
      const platform::ExecResult r =
          exists_only ? platform::exec("command -v " + core::shell::quote(name))
                      : platform::exec(name + " --version");
      resp.set("ok", core::Json(true));
      resp.set("available", core::Json(r.code == 0));
      send_rpc_resp(req_id, resp);
      return;
    }
    if (op == "ports") {
      core::Json arr = core::Json::array();
      for (const core::PortInfo& p : platform::list_listen_ports()) {
        core::Json item = core::Json::object();
        item.set("port", core::Json(p.port));
        item.set("pid", core::Json(p.pid));
        item.set("process", core::Json(p.process));
        item.set("address", core::Json(p.address));
        arr.push(std::move(item));
      }
      resp.set("ok", core::Json(true));
      resp.set("ports", std::move(arr));
      send_rpc_resp(req_id, resp);
      return;
    }
    if (op == "search") {
      std::vector<std::string> roots;
      std::vector<std::string> excludes;
      std::vector<std::string> includes;
      auto read_str_arr = [&](const char* key, std::vector<std::string>& out) {
        if (const core::Json* a = req.find(key); a && a->array_items()) {
          for (const core::Json& it : *a->array_items())
            if (it.is_string()) out.push_back(it.str());
        }
      };
      read_str_arr("roots", roots);
      read_str_arr("excludes", excludes);
      read_str_arr("includes", includes);
      core::SearchOptions opt;
      if (const core::Json* v = req.find("case_sensitive"); v && v->is_bool())
        opt.case_sensitive = v->boolean();
      if (const core::Json* v = req.find("whole_word"); v && v->is_bool())
        opt.whole_word = v->boolean();
      if (const core::Json* v = req.find("regex"); v && v->is_bool()) opt.regex = v->boolean();
      if (const core::Json* v = req.find("preserve_case"); v && v->is_bool())
        opt.preserve_case = v->boolean();
      const size_t max_res = static_cast<size_t>(std::max(1, int_arg("max_results", 200)));
      const std::string query = str_arg("query");
      const std::vector<std::string> paths =
          core::list_search_files(roots, 5000, {}, excludes, includes);
      const auto root_for = [&roots](const std::string& path) {
        std::string best;
        for (const std::string& r : roots)
          if (core::posix_path_inside(path, r) && r.size() >= best.size()) best = r;
        return best;
      };
      const core::SearchResult sr =
          core::search_files(paths, query, root_for, max_res, 120, {}, {}, opt);
      core::Json hits = core::Json::array();
      for (const core::SearchHit& h : sr.hits) {
        core::Json jh = core::Json::object();
        jh.set("path", core::Json(h.path));
        jh.set("rel", core::Json(h.rel));
        jh.set("line", core::Json(h.line));
        jh.set("col", core::Json(h.col));
        jh.set("text", core::Json(h.text));
        jh.set("length", core::Json(static_cast<double>(h.length)));
        if (h.preview_col != std::string::npos)
          jh.set("preview_col", core::Json(static_cast<double>(h.preview_col)));
        jh.set("matched", core::Json(h.matched));
        if (!h.groups.empty()) {
          core::Json gs = core::Json::array();
          for (const std::string& g : h.groups) gs.push(core::Json(g));
          jh.set("groups", std::move(gs));
        }
        hits.push(std::move(jh));
      }
      resp.set("ok", core::Json(true));
      resp.set("truncated", core::Json(sr.truncated));
      resp.set("error", core::Json(sr.error));
      resp.set("hits", std::move(hits));
      send_rpc_resp(req_id, resp);
      return;
    }
    if (op == "watch_start") {
      const std::string root = str_arg("root");
      const bool ok = watcher_.start(root, [this] {
        core::Json ev = core::Json::object();
        ev.set("event", core::Json("fs_changed"));
        send_event(ev);
      });
      resp.set("ok", core::Json(ok));
      send_rpc_resp(req_id, resp);
      return;
    }
    if (op == "watch_stop") {
      watcher_.stop();
      resp.set("ok", core::Json(true));
      send_rpc_resp(req_id, resp);
      return;
    }
    if (op == "pty_open") {
      const uint32_t sid = static_cast<uint32_t>(int_arg("stream_id"));
      const std::string dir = str_arg("dir");
      const int cols = int_arg("cols", 100);
      const int rows = int_arg("rows", 30);
      const std::string command = str_arg("command");
      const std::string venv_dir = str_arg("venv_dir");
      auto sh = std::make_unique<platform::Shell>();
      const bool ok = !command.empty() ? sh->start(dir, cols, rows, command)
                      : !venv_dir.empty() ? sh->start_with_venv(dir, cols, rows, venv_dir)
                                          : sh->start(dir, cols, rows);
      if (ok) {
        std::lock_guard<std::mutex> lk(streams_mu_);
        streams_[sid].shell = std::move(sh);
        wake_pump();
      }
      resp.set("ok", core::Json(ok));
      resp.set("stream_id", core::Json(static_cast<double>(sid)));
      send_rpc_resp(req_id, resp);
      return;
    }
    if (op == "proc_open") {
      const uint32_t sid = static_cast<uint32_t>(int_arg("stream_id"));
      auto pr = std::make_unique<platform::ProcessHost>();
      bool ok = true;
      try {
        pr->start(str_arg("command"));
      } catch (const std::exception& e) {
        ok = false;
        resp.set("error", core::Json(e.what()));
      }
      if (ok) {
        std::lock_guard<std::mutex> lk(streams_mu_);
        streams_[sid].proc = std::move(pr);
        wake_pump();
      }
      resp.set("ok", core::Json(ok));
      resp.set("stream_id", core::Json(static_cast<double>(sid)));
      send_rpc_resp(req_id, resp);
      return;
    }
    if (op == "lsp_open" || op == "dap_open") {
      const uint32_t sid = static_cast<uint32_t>(int_arg("stream_id"));
      auto sub = std::make_unique<platform::Subprocess>();
      const bool ok = sub->start(str_arg("command"), str_arg("cwd"));
      if (ok) {
        std::lock_guard<std::mutex> lk(streams_mu_);
        streams_[sid].sub = std::move(sub);
        wake_pump();
      }
      resp.set("ok", core::Json(ok));
      resp.set("stream_id", core::Json(static_cast<double>(sid)));
      send_rpc_resp(req_id, resp);
      return;
    }
    if (op == "dap_tcp_open") {
      const uint32_t sid = static_cast<uint32_t>(int_arg("stream_id"));
      auto tcp = std::make_unique<platform::TcpTransport>();
      const bool ok = tcp->connect(str_arg("host"), int_arg("port"));
      if (ok) {
        std::lock_guard<std::mutex> lk(streams_mu_);
        streams_[sid].tcp = std::move(tcp);
        wake_pump();
      }
      resp.set("ok", core::Json(ok));
      resp.set("stream_id", core::Json(static_cast<double>(sid)));
      send_rpc_resp(req_id, resp);
      return;
    }
    resp.set("ok", core::Json(false));
    resp.set("error", core::Json("unknown op: " + op));
    send_rpc_resp(req_id, resp);
  }

  void stream_pump_loop() {
    while (true) {
      std::vector<uint32_t> ids;
      std::vector<int> fds;
      {
        std::lock_guard<std::mutex> lk(streams_mu_);
        if (stop_) return;
        for (const auto& [id, st] : streams_) {
          ids.push_back(id);
          int fd = -1;
          if (st.shell) fd = st.shell->fd();
          else if (st.proc) fd = st.proc->fd();
          else if (st.sub) fd = st.sub->fd();
          else if (st.tcp) fd = st.tcp->fd();
          fds.push_back(fd);
        }
      }

      std::vector<pollfd> pfds;
      if (wake_pipe_[0] >= 0) pfds.push_back(pollfd{wake_pipe_[0], POLLIN, 0});
      for (int fd : fds) {
        if (fd >= 0) pfds.push_back(pollfd{fd, POLLIN | POLLHUP | POLLERR, 0});
      }
      const int wait_ms = pfds.empty() ? 50 : 40;
      if (!pfds.empty()) ::poll(pfds.data(), static_cast<nfds_t>(pfds.size()), wait_ms);
      else ::usleep(40000);

      if (wake_pipe_[0] >= 0 && !pfds.empty() && (pfds[0].revents & POLLIN)) {
        char drain[64];
        while (::read(wake_pipe_[0], drain, sizeof(drain)) > 0) {
        }
      }
      if (stop_) return;

      struct OutChunk {
        uint32_t id = 0;
        std::string data;
        bool closed = false;
        int exit_code = 0;
      };
      std::vector<OutChunk> chunks;
      {
        std::lock_guard<std::mutex> lk(streams_mu_);
        for (auto it = streams_.begin(); it != streams_.end();) {
          OutChunk ch;
          ch.id = it->first;
          auto& st = it->second;
          if (st.shell) {
            ch.data = st.shell->read();
            if (!st.shell->running() && !st.shell->has_output()) ch.closed = true;
          } else if (st.proc) {
            const int status = st.proc->poll();
            ch.data = st.proc->take_output();
            if (status >= 0 && !st.proc->running() && !st.proc->has_output()) {
              ch.closed = true;
              ch.exit_code = status;
            }
          } else if (st.sub) {
            ch.data = st.sub->read_available();
            if (!st.sub->alive() && !st.sub->has_output()) ch.closed = true;
          } else if (st.tcp) {
            ch.data = st.tcp->read_available();
            if (!st.tcp->alive()) ch.closed = true;
          }
          if (!ch.data.empty() || ch.closed) chunks.push_back(std::move(ch));
          if (ch.closed)
            it = streams_.erase(it);
          else
            ++it;
        }
      }
      for (const OutChunk& ch : chunks) {
        if (!ch.data.empty()) send_frame(ch.id, core::MuxKind::StreamData, ch.data);
        if (ch.closed) {
          std::string close_payload;
          core::write_u32_le(close_payload, static_cast<uint32_t>(ch.exit_code));
          send_frame(ch.id, core::MuxKind::StreamClose, close_payload);
        }
      }
    }
  }

  int out_fd_ = -1;
  int wake_pipe_[2]{-1, -1};
  std::mutex write_mu_;
  std::mutex rpc_mu_;
  std::condition_variable rpc_cv_;
  std::deque<PendingRpc> rpc_queue_;
  bool stop_ = false;
  std::vector<std::thread> workers_;
  std::mutex streams_mu_;
  std::unordered_map<uint32_t, StreamEntry> streams_;
  std::thread pump_thread_;
  platform::DirectoryWatcher watcher_;
};

}  // namespace

int run_agent_loop(int in_fd, int out_fd) {
  std::signal(SIGPIPE, SIG_IGN);
  AgentSession session(out_fd);
  core::MuxDecoder decoder;
  char buf[65536];
  while (true) {
    const ssize_t n = ::read(in_fd, buf, sizeof(buf));
    if (n > 0) {
      if (!decoder.feed(std::string_view(buf, static_cast<size_t>(n)),
                        [&](const core::MuxFrame& f) { session.on_frame(f); })) {
        std::fprintf(stderr, "quanta-agent: invalid mux frame\n");
        return 1;
      }
      continue;
    }
    if (n < 0 && errno == EINTR) continue;
    break;
  }
  session.stop();
  return 0;
}

}  // namespace agent
