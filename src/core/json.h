#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace core {

/// 够 LSP/配置用的最小 JSON：解析 + 序列化，保留对象键顺序。
class Json {
 public:
  using Array = std::vector<Json>;
  using Object = std::vector<std::pair<std::string, Json>>;

  Json() : value_(nullptr) {}
  explicit Json(bool b) : value_(b) {}
  explicit Json(double n) : value_(n) {}
  explicit Json(int n) : value_(static_cast<double>(n)) {}
  explicit Json(std::string s) : value_(std::move(s)) {}
  explicit Json(const char* s) : value_(std::string(s)) {}

  static Json array() { return Json(Array{}); }
  static Json object() { return Json(Object{}); }

  /// 解析失败返回 null 值并把原因写进 error（不抛异常，方便协议层容错）。
  static Json parse(std::string_view text, std::string* error = nullptr);

  std::string dump() const;
  /// 带缩进与换行的易读格式，给用户直接编辑的配置文件（launch.json 等）用。
  std::string dump_pretty(int indent = 2) const;

  bool is_null() const { return std::holds_alternative<std::nullptr_t>(value_); }
  bool is_bool() const { return std::holds_alternative<bool>(value_); }
  bool is_number() const { return std::holds_alternative<double>(value_); }
  bool is_string() const { return std::holds_alternative<std::string>(value_); }
  bool is_array() const { return std::holds_alternative<Array>(value_); }
  bool is_object() const { return std::holds_alternative<Object>(value_); }

  bool boolean() const;              // 非 bool 直接抛
  double number() const;             // 非 number 直接抛
  const std::string& str() const;    // 非 string 直接抛

  /// 对象/数组元素个数；标量返回 0。
  size_t size() const;
  /// 数组下标访问，越界抛 std::out_of_range。
  const Json& operator[](size_t i) const;
  /// 对象取成员，缺失返回 nullptr。
  const Json* find(std::string_view key) const;
  /// 对象取成员，缺失抛 std::out_of_range。
  const Json& at(std::string_view key) const;
  /// 对象成员视图；不是对象返回 nullptr。序列化时用它保序遍历。
  const Object* object_items() const { return std::get_if<Object>(&value_); }
  /// 数组视图；不是数组返回 nullptr。
  const Array* array_items() const { return std::get_if<Array>(&value_); }

  void push(Json v);
  void set(std::string key, Json v);

 private:
  explicit Json(Array a) : value_(std::move(a)) {}
  explicit Json(Object o) : value_(std::move(o)) {}

  std::variant<std::nullptr_t, bool, double, std::string, Array, Object> value_;
};

/// 内置 JSON 格式化：解析后按 2 空格缩进输出并补末尾换行。
/// 含注释的 JSONC 会拒绝格式化（避免静默丢失用户注释）；解析失败返回空串并写 error。
std::string format_json_text(std::string_view text, std::string* error = nullptr);

}  // namespace core
