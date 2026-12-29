#pragma once

#include <functional>
#include <string>

#include "core/json.h"
#include "core/python_env.h"
#include "ui/painter.h"
#include "ui/theme.h"

namespace ui {

/// 独立的「Python 语言服务」设置面板分区组件：
/// 封装自身字段、持久化、布局测高、胶囊绘制与鼠标命中，避免通用 Settings 感知具体业务细节。
class PythonLspSettingsSection {
 public:
  static constexpr int kItemCount = 3;  // 0: 后端选择卡片, 1: 自定义命令, 2: Jedi 补全辅助
  static constexpr const char* kSectionTitle = "Python 语言服务";

  const char* item_name(int local_index) const;
  const char* item_desc(int local_index) const;
  std::string value_text(int local_index) const;
  bool cycle(int local_index, int dir, bool& changed_out);

  double ctrl_width(const Painter& p, int local_index) const;
  double extra_card_height(const Painter& p, int local_index, double col_w, double lh) const;
  void clear_hit_boxes();
  void draw_controls(Painter& p, const Theme& t, int local_index, const Rect& card,
                     double desc_bottom_y, double ctrl_y, double ctrl_h, double ctrl_base,
                     double lh, double asc);

  bool mouse_move(double x, double y);
  /// 返回 true 表示点击已被本分区内部子控件（胶囊/编辑/重启）消费。
  bool mouse_down(double x, double y, int base_index, int& index_out, bool& changed_out);

  void load(const core::Json& j);
  void save(core::Json& j) const;

  const std::string& backend_id() const { return backend_id_; }
  bool set_backend_id(std::string id);
  const std::string& custom_command() const { return custom_command_; }
  bool set_custom_command(std::string cmd);
  bool jedi_assist() const { return jedi_assist_; }
  bool set_jedi_assist(bool on);
  bool set_status_text(std::string status);
  const std::string& status_text() const { return status_text_; }

  std::function<void()> on_edit_command;
  std::function<void()> on_restart;

 private:
  int chip_row_count(const Painter& p, double inner_w) const;

  std::string backend_id_ = "auto";
  std::string custom_command_;
  std::string status_text_;
  bool jedi_assist_ = true;

  Rect chip_boxes_[core::kPythonLspChoiceCount]{};
  Rect edit_box_{};
  Rect restart_box_{};
  int hot_chip_ = -1;
  bool hot_edit_ = false;
  bool hot_restart_ = false;
};

}  // namespace ui
