// demo.cpp — 给 quanta 的高亮/排版压测样本
#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

namespace demo {

constexpr int kMaxRetry = 3;
constexpr double kEpsilon = 1e-9;

/// 一个很小的令牌桶，用来验证关键字、注释与字符串同时出现的排版。
class TokenBucket {
 public:
  TokenBucket(double rate, double burst) : rate_(rate), burst_(burst), tokens_(burst) {}

  bool take(double now) {
    tokens_ = std::min(burst_, tokens_ + (now - last_) * rate_);
    last_ = now;
    if (tokens_ < 1.0) return false;  // 没令牌就拒绝，不排队
    tokens_ -= 1.0;
    return true;
  }

  std::string describe() const {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "rate=%.2f burst=%.2f left=%.2f", rate_, burst_, tokens_);
    return std::string(buf);
  }

 private:
  double rate_ = 0;
  double burst_ = 0;
  double tokens_ = 0;
  double last_ = 0;
};

template <typename T>
T clamp_to(T value, T lo, T hi) {
  return value < lo ? lo : (value > hi ? hi : value);
}

}  // namespace demo

int main() {
  demo::TokenBucket bucket(2.0, 8.0);
  double now = 0.0;
  int accepted = 0;
  for (int i = 0; i < 100; ++i) {
    now += 0.25;
    if (bucket.take(now)) ++accepted;
  }
  std::printf("%s\n", bucket.describe().c_str());
  std::printf("accepted=%d clamped=%d\n", accepted, demo::clamp_to(42, 0, 10));
  return accepted == 0 ? 1 : 0;
}
