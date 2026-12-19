#include "core/python_complete.h"

#include <chrono>
#include <cstdio>

#include "core/json.h"
#include "core/shell.h"

namespace core {
namespace {

double now_ms() {
  return std::chrono::duration<double, std::milli>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

}  // namespace

const char* python_complete_helper_script() {
  return R"PYCOMPLETE(
import json
import os
import sys
import tempfile

try:
    import jedi
    try:
        from pathlib import Path
        suffix = str(os.getuid()) if hasattr(os, "getuid") else "user"
        jedi.settings.cache_directory = Path(tempfile.gettempdir()) / ("quanta-jedi-" + suffix)
    except BaseException:
        pass
except BaseException as exc:
    sys.stdout.write(json.dumps({"fatal": str(exc)}) + "\n")
    sys.stdout.flush()
    sys.exit(0)

for raw in sys.stdin:
    if not raw.strip():
        continue
    req = None
    try:
        req = json.loads(raw)
        code = req.get("code", "")
        path = req.get("path") or None
        row = int(req.get("row", 0))
        col = int(req.get("col", 0))
        if not isinstance(code, str):
            raise ValueError("code must be string")
        if path:
            script = jedi.Script(code=code, path=path)
        else:
            script = jedi.Script(code=code)
        items = []
        seen = set()
        for completion in script.complete(row + 1, col):
            name = getattr(completion, "name", "") or ""
            if not name or name.startswith("%") or name in seen:
                continue
            seen.add(name)
            items.append({
                "label": name,
                "insert": name,
                "detail": getattr(completion, "type", "") or "",
            })
            if len(items) >= 100:
                break
        sys.stdout.write(json.dumps({"id": req.get("id"), "items": items},
                                    ensure_ascii=True) + "\n")
    except BaseException as exc:
        rid = req.get("id") if isinstance(req, dict) else None
        sys.stdout.write(json.dumps({"id": rid, "items": [], "error": str(exc)},
                                    ensure_ascii=True) + "\n")
    sys.stdout.flush()
)PYCOMPLETE";
}

bool PythonCompleter::start(const std::string& python_command, const std::string& cwd) {
  if (!transport_ || python_command.empty()) return false;
  const std::string full_command = python_command + " -u -c " +
                                   (remote_ ? shell::posix_quote(python_complete_helper_script())
                                            : shell::quote(python_complete_helper_script()));
  const bool same = full_command == command_ && cwd == cwd_;
  if (same && transport_->alive() && !fatal_) return true;
  const double now = now_ms();
  if (same && fatal_ && now - last_fail_ms_ < 30000.0) return false;
  stop();
  pending_.clear();
  buffer_.clear();
  fatal_ = false;
  command_ = full_command;
  cwd_ = cwd;
  if (!transport_->start(full_command, cwd)) {
    fatal_ = true;
    last_fail_ms_ = now;
    if (on_log) on_log("启动 Python 补全辅助进程失败：" + full_command);
    return false;
  }
  return true;
}

void PythonCompleter::stop() {
  if (transport_) transport_->stop();
  buffer_.clear();
  pending_.clear();
  fatal_ = false;
}

bool PythonCompleter::running() const {
  return transport_ && transport_->alive() && !fatal_;
}

int PythonCompleter::fd() const { return transport_ ? transport_->fd() : -1; }

void PythonCompleter::pump() {
  if (!transport_) return;
  const std::string data = transport_->read_available();
  if (data.empty()) return;
  buffer_ += data;
  bool changed = false;
  size_t pos = 0;
  while (pos < buffer_.size()) {
    const size_t eol = buffer_.find('\n', pos);
    if (eol == std::string::npos) break;
    std::string line = buffer_.substr(pos, eol - pos);
    pos = eol + 1;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (!line.empty()) handle_line(line);
    changed = true;
  }
  if (pos > 0) buffer_.erase(0, pos);
  if (changed && on_change) on_change();
}

void PythonCompleter::handle_line(const std::string& line) {
  std::string err;
  const Json msg = Json::parse(line, &err);
  if (!err.empty() || !msg.is_object()) return;
  if (const Json* fatal = msg.find("fatal"); fatal && fatal->is_string()) {
    fatal_ = true;
    last_fail_ms_ = now_ms();
    if (on_log) on_log("Python 补全辅助进程不可用：" + fatal->str());
    std::set<int> pending;
    pending.swap(pending_);
    if (on_completion)
      for (int id : pending) on_completion(id, {});
    return;
  }
  const Json* id_node = msg.find("id");
  if (!id_node || !id_node->is_number()) return;
  const int id = static_cast<int>(id_node->number());
  if (!pending_.erase(id)) return;
  std::vector<PythonCompletion> items;
  if (const Json* list = msg.find("items"); list && list->is_array()) {
    for (const Json& item : *list->array_items()) {
      if (!item.is_object()) continue;
      PythonCompletion out;
      if (const Json* l = item.find("label"); l && l->is_string()) out.label = l->str();
      if (const Json* i = item.find("insert"); i && i->is_string()) out.insert_text = i->str();
      if (const Json* d = item.find("detail"); d && d->is_string()) out.detail = d->str();
      if (out.label.empty()) continue;
      if (out.insert_text.empty()) out.insert_text = out.label;
      items.push_back(std::move(out));
    }
  }
  if (on_completion) on_completion(id, std::move(items));
}

int PythonCompleter::complete(const std::string& code, const std::string& path, int row, int col) {
  if (!running()) return -1;
  const int id = next_id_++;
  Json req = Json::object();
  req.set("id", Json(id));
  req.set("code", Json(code));
  req.set("path", Json(path));
  req.set("row", Json(row));
  req.set("col", Json(col));
  pending_.insert(id);
  transport_->write(req.dump() + "\n");
  return id;
}

}  // namespace core
