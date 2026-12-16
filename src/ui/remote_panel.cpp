#include "ui/remote_panel.h"

#include <algorithm>
#include <cmath>
#include <unordered_map>

#include "core/text.h"

namespace ui {
namespace {

bool inside_rect(const Rect& r, double x, double y) {
  return r.w > 0 && r.h > 0 && x >= r.x && x < r.right() && y >= r.y && y < r.bottom();
}

std::string clip_utf8_text(Painter& p, const std::string& text, double max_w) {
  if (max_w <= 6.0 || text.empty()) return {};
  if (p.text_width(text) <= max_w) return text;
  const double ell = p.text_width("…");
  if (max_w <= ell) return "…";
  size_t pos = 0;
  std::string fit;
  while (pos < text.size()) {
    const size_t next = core::utf8_next(text, pos);
    std::string cand = text.substr(0, next) + "…";
    if (p.text_width(cand) > max_w) break;
    fit = text.substr(0, next);
    pos = next;
  }
  return fit + "…";
}

}  // namespace

void RemotePanel::set_metrics(double advance, double advance_wide, double line_height,
                              double ascent) {
  adv_ = advance;
  adv_wide_ = advance_wide;
  lh_ = line_height;
  asc_ = ascent;
}

void RemotePanel::resize(Rect area) {
  area_ = area;
  const double body_h = std::max(0.0, area_.h - header_h());
  const int total_rows = static_cast<int>(std::ceil(content_height() / row_h()));
  scroll_.clamp(total_rows, body_h / row_h());
}

void RemotePanel::set_connection(std::string host, std::string current_folder, bool connected,
                                 bool reconnecting) {
  connected_host_ = std::move(host);
  current_folder_ = std::move(current_folder);
  connected_ = connected;
  reconnecting_ = reconnecting;
}

void RemotePanel::set_hosts(std::vector<HostItem> hosts) {
  std::unordered_map<std::string, bool> prev_exp;
  for (const HostItem& h : hosts_) prev_exp[h.alias] = h.expanded;
  for (HostItem& h : hosts) {
    auto it = prev_exp.find(h.alias);
    if (it != prev_exp.end()) h.expanded = it->second;
  }
  hosts_ = std::move(hosts);
  const double body_h = std::max(0.0, area_.h - header_h());
  const int total_rows = static_cast<int>(std::ceil(content_height() / row_h()));
  scroll_.clamp(total_rows, body_h / row_h());
}

void RemotePanel::set_forwards(std::vector<ForwardItem> forwards) {
  forwards_ = std::move(forwards);
  const double body_h = std::max(0.0, area_.h - header_h());
  const int total_rows = static_cast<int>(std::ceil(content_height() / row_h()));
  scroll_.clamp(total_rows, body_h / row_h());
}

std::string RemotePanel::basename_of(const std::string& path) const {
  if (path.empty()) return {};
  if (path == "/") return "/";
  size_t end = path.size();
  while (end > 1 && path[end - 1] == '/') --end;
  const size_t slash = path.rfind('/', end - 1);
  if (slash == std::string::npos) return path.substr(0, end);
  return path.substr(slash + 1, end - slash - 1);
}

std::string RemotePanel::parent_of(const std::string& path) const {
  if (path.empty() || path == "/") return {};
  size_t end = path.size();
  while (end > 1 && path[end - 1] == '/') --end;
  const size_t slash = path.rfind('/', end - 1);
  if (slash == std::string::npos) return {};
  if (slash == 0) return "/";
  return path.substr(0, slash);
}

double RemotePanel::content_height() const {
  const double rh = row_h();
  double total = 12.0;
  if (connected_ || reconnecting_) total += lh_ * 3.0 + 46.0;
  total += rh;  // "SSH 主机" 分节标题
  if (hosts_.empty()) {
    total += rh * 2.2;
  } else {
    for (const HostItem& h : hosts_) {
      total += rh;
      if (h.expanded) total += static_cast<double>(h.folders.size() + 1) * rh;
    }
  }
  if (connected_) {
    total += rh + std::max(1.0, static_cast<double>(forwards_.size())) * rh;
  }
  return total;
}

void RemotePanel::clear_hover() { hot_index_ = -1; }

std::string RemotePanel::hover_tip(Rect& out_rect) const {
  if (hot_index_ < 0 || hot_index_ >= static_cast<int>(hits_.size())) return {};
  const HitBox& h = hits_[static_cast<size_t>(hot_index_)];
  if (h.tip.empty()) return {};
  out_rect = h.rect;
  return h.tip;
}

void RemotePanel::draw(Painter& p, const Theme& t) {
  if (!visible_) return;
  UiFontScope ui_font(p);
  hits_.clear();

  const double hh = header_h();
  const double rh = row_h();
  const double icon_w = std::max(15.0, p.text_width("\uf3d1"));
  const double chev_step = std::max(18.0, icon_w + 4.0);
  const double icon_gap = std::max(24.0, icon_w + 9.0);
  p.fill(area_, t.sidebar);
  p.fill(Rect{area_.right() - 1, area_.y, 1, area_.h}, t.border);

  // 顶部标题栏 + 新增主机 / 刷新按钮
  p.fill(Rect{area_.x, area_.y, area_.w - 1, hh}, t.sidebar);
  p.fill(Rect{area_.x, area_.y + hh - 1, area_.w - 1, 1}, t.hairline);
  p.text(area_.x + 14, area_.y + (hh - lh_) / 2 + asc_, "远程开发", t.text_secondary);

  const double btn_sz = 24.0;
  const double btn_y = area_.y + (hh - btn_sz) / 2.0;
  const Rect ref_btn{area_.right() - 10.0 - btn_sz, btn_y, btn_sz, btn_sz};
  const Rect add_btn{ref_btn.x - 4.0 - btn_sz, btn_y, btn_sz, btn_sz};

  auto add_hit = [&](Rect r, int kind, int hi = -1, int fi = -1, int port = 0,
                     std::string tip = {}) -> int {
    const int idx = static_cast<int>(hits_.size());
    hits_.push_back(HitBox{r, kind, hi, fi, port, std::move(tip)});
    return idx;
  };
  const int add_id = add_hit(add_btn, HitAddHost, -1, -1, 0, "连接或添加新的 SSH 主机");
  const int ref_id = add_hit(ref_btn, HitRefresh, -1, -1, 0, "重新读取 ~/.ssh/config 与历史项目");
  if (hot_index_ == add_id) p.fill_rounded(add_btn, 5.0, ui_hover(t));
  if (hot_index_ == ref_id) p.fill_rounded(ref_btn, 5.0, ui_hover(t));
  {
    const Color ac = hot_index_ == add_id ? t.text_primary : t.text_secondary;
    p.text(add_btn.x + (add_btn.w - p.text_width("+")) / 2.0,
           add_btn.y + (btn_sz - lh_) / 2.0 + asc_, "+", ac);
  }
  {
    const Color rc = hot_index_ == ref_id ? t.text_primary : t.text_secondary;
    const double rw = p.text_width("\uf116");
    p.text(ref_btn.x + (ref_btn.w - rw) / 2.0, ref_btn.y + (btn_sz - lh_) / 2 + asc_, "\uf116",
           rc);
  }

  const Rect body{area_.x, area_.y + hh, std::max(0.0, area_.w - 1), std::max(0.0, area_.h - hh)};
  p.save();
  p.clip(body);

  double y = body.y + 8.0 - scroll_.pos * rh;

  // 1) 当前活跃 SSH 会话卡片（含选远端目录 / 断开按钮）
  if (connected_ || reconnecting_) {
    const double card_h = lh_ * 2.0 + 44.0;
    const Rect card{body.x + 10.0, y, std::max(40.0, body.w - 20.0), card_h};
    p.fill_rounded(card, 6.0, t.elevated);
    p.frame_rounded(card, 6.0, t.border, 1.0);

    const Color dot_c = reconnecting_ ? t.syntax_type : t.accent;
    p.fill_rounded(Rect{card.x + 10.0, card.y + 10.0 + (lh_ - 8.0) / 2.0, 8.0, 8.0}, 4.0, dot_c);
    const std::string status_lbl =
        (reconnecting_ ? "重连中: " : "已连接: ") + connected_host_;
    p.text(card.x + 24.0, card.y + 10.0 + asc_,
           clip_utf8_text(p, status_lbl, card.w - 34.0), t.text_primary);

    const std::string cur_dir =
        current_folder_.empty() ? "未打开项目目录" : current_folder_;
    p.text(card.x + 10.0, card.y + 12.0 + lh_ + asc_,
           clip_utf8_text(p, cur_dir, card.w - 20.0), t.text_tertiary);

    const double bw = std::max(40.0, (card.w - 26.0) / 2.0);
    const double by = card.bottom() - 28.0;
    const Rect browse_btn{card.x + 10.0, by, bw, 22.0};
    const Rect disc_btn{browse_btn.right() + 6.0, by, bw, 22.0};
    const int bid = add_hit(browse_btn, HitActiveBrowse, -1, -1, 0,
                            "在远端文件树中选择并打开仓库目录");
    const int did = add_hit(disc_btn, HitActiveDisconnect, -1, -1, 0, "断开当前 SSH 并切回本地");
    p.fill_rounded(browse_btn, 4.0,
                   hot_index_ == bid ? t.accent.with_alpha(0.28) : t.accent.with_alpha(0.18));
    p.fill_rounded(disc_btn, 4.0, hot_index_ == did ? ui_hover(t) : t.panel);
    const std::string blbl = "选目录…";
    const std::string dlbl = "断开";
    p.text(browse_btn.x + (bw - p.text_width(blbl)) / 2.0, by + (22.0 - lh_) / 2.0 + asc_, blbl,
           t.accent);
    p.text(disc_btn.x + (bw - p.text_width(dlbl)) / 2.0, by + (22.0 - lh_) / 2.0 + asc_, dlbl,
           hot_index_ == did ? t.text_primary : t.text_secondary);
    y += card_h + 10.0;
  }

  // 2) SSH 主机列表（~/.ssh/config + 历史主机及各自记忆过的项目目录）
  {
    UiCompactScope compact(p);
    p.text(body.x + 14.0,
           y + (rh - p.compact_line_height()) / 2.0 + p.compact_ascent(),
           "SSH 主机", t.text_tertiary);
    const std::string sub = "~/.ssh/config";
    p.text(body.right() - 12.0 - p.text_width(sub),
           y + (rh - p.compact_line_height()) / 2.0 + p.compact_ascent(),
           sub, t.text_tertiary.with_alpha(0.7));
  }
  y += rh + 2.0;

  if (hosts_.empty()) {
    p.text(body.x + 14.0, y + asc_, "暂无配置主机", t.text_tertiary);
    y += lh_ + 8.0;
    const Rect empty_btn{body.x + 14.0, y, std::max(60.0, body.w - 28.0), 28.0};
    const int eid = add_hit(empty_btn, HitEmptyConnect, -1, -1, 0, "输入 user@host 连接远端 Linux");
    p.fill_rounded(empty_btn, 6.0,
                   hot_index_ == eid ? t.accent.with_alpha(0.28) : t.accent.with_alpha(0.16));
    const std::string elbl = "+ 连接新 SSH 主机…";
    p.text(empty_btn.x + (empty_btn.w - p.text_width(elbl)) / 2.0,
           empty_btn.y + (28.0 - lh_) / 2.0 + asc_, elbl, t.accent);
    y += 36.0;
  } else {
    for (int hi = 0; hi < static_cast<int>(hosts_.size()); ++hi) {
      const HostItem& h = hosts_[static_cast<size_t>(hi)];
      const Rect row{body.x + 6.0, y, std::max(20.0, body.w - 12.0), rh};
      const bool row_live = row.bottom() >= body.y && row.y <= body.bottom();
      const bool is_cur_host = (connected_ || reconnecting_) && h.alias == connected_host_;

      const double conn_w = std::max(34.0, p.text_width("连接") + 12.0);
      const Rect conn_r{row.right() - 4.0 - conn_w, row.y + (rh - 20.0) / 2.0, conn_w, 20.0};
      const Rect browse_r{conn_r.x - 24.0, row.y + (rh - 20.0) / 2.0, 20.0, 20.0};
      int hid = -1;
      int hbid = -1;
      int hcid = -1;
      if (row_live) {
        hid = add_hit(row, HitHostRow, hi);
        hbid = add_hit(browse_r, HitHostBrowse, hi, -1, 0, "连接并浏览远端目录选择仓库");
        hcid = add_hit(conn_r, HitHostConnect, hi, -1, 0, "连接到 " + h.alias);
      }
      const bool row_hot =
          hot_index_ >= 0 && (hot_index_ == hid || hot_index_ == hbid || hot_index_ == hcid);
      if (is_cur_host)
        p.fill_rounded(row, 6.0, ui_active_row(t));
      else if (row_hot)
        p.fill_rounded(row, 6.0, ui_hover(t));

      const double base = row.y + (rh - lh_) / 2.0 + asc_;
      const double chev_x = row.x + 6.0;
      const double h_icon_x = chev_x + chev_step;
      const double text_x = h_icon_x + icon_gap;
      p.text(chev_x, base, h.expanded ? "\uf282" : "\uf285", t.text_tertiary);
      p.text(h_icon_x, base, "\uf5c3", is_cur_host ? t.accent : t.text_secondary);

      const double right_reserve = row_hot || is_cur_host ? (conn_w + 34.0) : 8.0;
      const double avail = std::max(20.0, row.right() - right_reserve - text_x);
      const std::string alias_s = clip_utf8_text(p, h.alias, avail);
      p.text(text_x, base, alias_s, is_cur_host ? t.text_primary : t.text_secondary);
      const double aw = p.text_width(alias_s);
      if (!h.detail.empty() && aw + 18.0 < avail) {
        UiCompactScope compact(p);
        const double sub_base = row.y + (rh - p.compact_line_height()) / 2.0 + p.compact_ascent();
        p.text(text_x + aw + 8.0, sub_base,
               clip_utf8_text(p, h.detail, avail - aw - 8.0), t.text_tertiary);
      }

      if (row_live && (row_hot || is_cur_host)) {
        if (hot_index_ == hbid) p.fill_rounded(browse_r, 4.0, ui_hover(t));
        p.fill_rounded(conn_r, 4.0,
                       hot_index_ == hcid ? t.accent : t.accent.with_alpha(0.16));
        p.text(browse_r.x + (browse_r.w - p.text_width("\uf3d1")) / 2.0,
               browse_r.y + (20.0 - lh_) / 2.0 + asc_, "\uf3d1",
               hot_index_ == hbid ? t.text_primary : t.text_secondary);
        const std::string clbl = "连接";
        p.text(conn_r.x + (conn_r.w - p.text_width(clbl)) / 2.0,
               conn_r.y + (20.0 - lh_) / 2.0 + asc_, clbl,
               hot_index_ == hcid ? Color::hex(0xFFFFFF) : t.accent);
      }
      y += rh;

      if (h.expanded) {
        const double guide_x = chev_x + 5.0;
        const double f_icon_x = h_icon_x + 4.0;
        const double fx = f_icon_x + icon_gap;
        for (int fi = 0; fi < static_cast<int>(h.folders.size()); ++fi) {
          const std::string& fpath = h.folders[static_cast<size_t>(fi)];
          const Rect frow{body.x + 6.0, y, std::max(20.0, body.w - 12.0), rh};
          const bool flive = frow.bottom() >= body.y && frow.y <= body.bottom();
          const bool f_active = is_cur_host && fpath == current_folder_;
          const Rect rm_r{frow.right() - 22.0, frow.y + (rh - 18.0) / 2.0, 18.0, 18.0};
          int fid = -1;
          int rid = -1;
          if (flive) {
            fid = add_hit(frow, HitRepoRow, hi, fi, 0, fpath);
            rid = add_hit(rm_r, HitRepoRemove, hi, fi, 0, "从历史记录移除此目录");
          }
          const bool fhot = hot_index_ >= 0 && (hot_index_ == fid || hot_index_ == rid);
          p.fill(Rect{guide_x, y, 1.0, rh}, t.text_tertiary.with_alpha(0.16));
          if (f_active)
            p.fill_rounded(frow, 6.0, ui_active_row(t));
          else if (fhot)
            p.fill_rounded(frow, 6.0, ui_hover(t));

          const double fbase = frow.y + (rh - lh_) / 2.0 + asc_;
          p.text(f_icon_x, fbase, "\uf3d1",
                 f_active ? t.accent : Color::hex(0x7FA9C9));
          const std::string name = basename_of(fpath);
          const std::string par = parent_of(fpath);
          const double favail = std::max(20.0, frow.right() - (fhot ? 26.0 : 8.0) - fx);
          const std::string nclip = clip_utf8_text(p, name, favail);
          p.text(fx, fbase, nclip, f_active ? t.text_primary : t.text_secondary);
          const double nw = p.text_width(nclip);
          if (!par.empty() && nw + 16.0 < favail) {
            UiCompactScope compact(p);
            const double pbase = frow.y + (rh - p.compact_line_height()) / 2.0 + p.compact_ascent();
            p.text(fx + nw + 8.0, pbase, clip_utf8_text(p, par, favail - nw - 8.0),
                   t.text_tertiary);
          }
          if (flive && fhot) {
            if (hot_index_ == rid) p.fill_rounded(rm_r, 3.0, ui_hover(t));
            p.text(rm_r.x + (rm_r.w - p.text_width("×")) / 2.0,
                   rm_r.y + (18.0 - lh_) / 2.0 + asc_, "×",
                   hot_index_ == rid ? t.text_primary : t.text_tertiary);
          }
          y += rh;
        }

        // 每台主机下都提供“浏览远端目录…”，点一下直接进远端文件选择框选 repo
        const Rect brow{body.x + 6.0, y, std::max(20.0, body.w - 12.0), rh};
        int brid = -1;
        if (brow.bottom() >= body.y && brow.y <= body.bottom()) {
          brid = add_hit(brow, HitBrowseHostRow, hi, -1, 0,
                         "连到 " + h.alias + " 并从远端文件树选择仓库目录");
        }
        p.fill(Rect{guide_x, y, 1.0, rh}, t.text_tertiary.with_alpha(0.16));
        if (hot_index_ == brid && brid >= 0) p.fill_rounded(brow, 6.0, ui_hover(t));
        const double bbase = brow.y + (rh - lh_) / 2.0 + asc_;
        p.text(f_icon_x, bbase, "\uf3d3", t.accent);
        p.text(fx, bbase, "浏览远端目录…",
               hot_index_ == brid ? t.text_primary : t.accent);
        y += rh;
      }
    }
  }

  // 3) 端口转发（已连接时显示）
  if (connected_) {
    y += 6.0;
    const Rect psec{body.x + 4.0, y, std::max(20.0, body.w - 8.0), rh};
    const Rect padd_r{psec.right() - 22.0, psec.y + (rh - 20.0) / 2.0, 20.0, 20.0};
    int paid = -1;
    if (psec.bottom() >= body.y && psec.y <= body.bottom())
      paid = add_hit(padd_r, HitAddForward, -1, -1, 0, "新增 ssh -N -L 端口转发");
    {
      UiCompactScope compact(p);
      p.text(body.x + 12.0,
             y + (rh - p.compact_line_height()) / 2.0 + p.compact_ascent(),
             "端口转发 (ssh -L)", t.text_tertiary);
    }
    if (paid >= 0) {
      if (hot_index_ == paid) p.fill_rounded(padd_r, 4.0, ui_hover(t));
      p.text(padd_r.x + (padd_r.w - p.text_width("+")) / 2.0,
             padd_r.y + (20.0 - lh_) / 2.0 + asc_, "+",
             hot_index_ == paid ? t.text_primary : t.text_secondary);
    }
    y += rh;

    if (forwards_.empty()) {
      p.text(body.x + 26.0, y + (rh - lh_) / 2.0 + asc_, "暂无转发端口（点 + 添加）",
             t.text_tertiary);
      y += rh;
    } else {
      for (const ForwardItem& fw : forwards_) {
        const Rect frow{body.x + 4.0, y, std::max(20.0, body.w - 8.0), rh};
        const Rect stop_r{frow.right() - 22.0, frow.y + (rh - 18.0) / 2.0, 18.0, 18.0};
        int sid = -1;
        if (frow.bottom() >= body.y && frow.y <= body.bottom())
          sid = add_hit(stop_r, HitRemoveForward, -1, -1, fw.remote_port, "停止端口转发");
        if (hot_index_ == sid && sid >= 0) p.fill_rounded(frow, 4.0, ui_hover(t));
        const std::string lbl =
            ":" + std::to_string(fw.remote_port) + " → 127.0.0.1:" + std::to_string(fw.local_port);
        p.text(frow.x + 26.0, frow.y + (rh - lh_) / 2.0 + asc_,
               clip_utf8_text(p, lbl, std::max(20.0, frow.w - 52.0)), t.text_secondary);
        if (sid >= 0) {
          if (hot_index_ == sid) p.fill_rounded(stop_r, 3.0, ui_hover(t));
          p.text(stop_r.x + (stop_r.w - p.text_width("×")) / 2.0,
                 stop_r.y + (18.0 - lh_) / 2.0 + asc_, "×",
                 hot_index_ == sid ? t.text_primary : t.text_tertiary);
        }
        y += rh;
      }
    }
  }

  p.restore();
}

bool RemotePanel::mouse_down(double x, double y) {
  if (!visible_ || !inside_rect(area_, x, y)) return false;
  // 按最精细子矩形优先（逆序查找：按钮排在行矩形之后注册）；
  // 先把字符串参数拷贝到本地再回调，避免回调内 sync_remote_panel 重置 hosts_/hits_ 造成悬垂引用。
  for (int i = static_cast<int>(hits_.size()) - 1; i >= 0; --i) {
    const HitBox& h = hits_[static_cast<size_t>(i)];
    if (!inside_rect(h.rect, x, y)) continue;
    const int kind = h.kind;
    const int hi = h.host_idx;
    const int fi = h.folder_idx;
    const int port = h.port;
    switch (kind) {
      case HitAddHost:
      case HitEmptyConnect:
        if (actions_.on_add_host) actions_.on_add_host();
        return true;
      case HitRefresh:
        if (actions_.on_refresh) actions_.on_refresh();
        return true;
      case HitActiveBrowse:
        if (actions_.on_browse_folder) {
          const std::string active_host = connected_host_;
          actions_.on_browse_folder(active_host);
        }
        return true;
      case HitActiveDisconnect:
        if (actions_.on_disconnect) actions_.on_disconnect();
        return true;
      case HitHostRow:
        if (hi >= 0 && hi < static_cast<int>(hosts_.size())) {
          hosts_[static_cast<size_t>(hi)].expanded = !hosts_[static_cast<size_t>(hi)].expanded;
          const double body_h = std::max(0.0, area_.h - header_h());
          const int total_rows = static_cast<int>(std::ceil(content_height() / row_h()));
          scroll_.clamp(total_rows, body_h / row_h());
        }
        return true;
      case HitHostConnect:
        if (hi >= 0 && hi < static_cast<int>(hosts_.size()) && actions_.on_connect_host) {
          const std::string alias = hosts_[static_cast<size_t>(hi)].alias;
          actions_.on_connect_host(alias, "");
        }
        return true;
      case HitHostBrowse:
      case HitBrowseHostRow:
        if (hi >= 0 && hi < static_cast<int>(hosts_.size()) && actions_.on_browse_folder) {
          const std::string alias = hosts_[static_cast<size_t>(hi)].alias;
          actions_.on_browse_folder(alias);
        }
        return true;
      case HitRepoRow:
        if (hi >= 0 && hi < static_cast<int>(hosts_.size()) && fi >= 0) {
          const HostItem& host = hosts_[static_cast<size_t>(hi)];
          if (fi < static_cast<int>(host.folders.size()) && actions_.on_connect_host) {
            const std::string alias = host.alias;
            const std::string folder = host.folders[static_cast<size_t>(fi)];
            actions_.on_connect_host(alias, folder);
          }
        }
        return true;
      case HitRepoRemove:
        if (hi >= 0 && hi < static_cast<int>(hosts_.size()) && fi >= 0) {
          const HostItem& host = hosts_[static_cast<size_t>(hi)];
          if (fi < static_cast<int>(host.folders.size()) && actions_.on_remove_folder) {
            const std::string alias = host.alias;
            const std::string folder = host.folders[static_cast<size_t>(fi)];
            actions_.on_remove_folder(alias, folder);
          }
        }
        return true;
      case HitAddForward:
        if (actions_.on_add_forward) actions_.on_add_forward();
        return true;
      case HitRemoveForward:
        if (actions_.on_remove_forward) actions_.on_remove_forward(port);
        return true;
      default:
        return true;
    }
  }
  return true;
}

bool RemotePanel::mouse_move(double x, double y) {
  int next_hot = -1;
  if (visible_ && inside_rect(area_, x, y)) {
    for (int i = static_cast<int>(hits_.size()) - 1; i >= 0; --i) {
      if (inside_rect(hits_[static_cast<size_t>(i)].rect, x, y)) {
        next_hot = i;
        break;
      }
    }
  }
  if (next_hot == hot_index_) return false;
  hot_index_ = next_hot;
  return true;
}

bool RemotePanel::scroll(double delta_lines) {
  if (!visible_) return false;
  const double body_h = std::max(0.0, area_.h - header_h());
  const int total_rows = static_cast<int>(std::ceil(content_height() / row_h()));
  const double prev = scroll_.pos;
  scroll_.scroll_by(delta_lines, total_rows, body_h / row_h());
  return scroll_.pos != prev;
}

}  // namespace ui
