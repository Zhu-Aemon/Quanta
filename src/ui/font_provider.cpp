#include "ui/font_provider.h"

#include <mutex>
#include <utility>

namespace ui {
namespace {

std::mutex g_fp_mu;
std::shared_ptr<FontProvider> g_fp;

}  // namespace

void set_font_provider(std::shared_ptr<FontProvider> provider) {
  std::lock_guard<std::mutex> lk(g_fp_mu);
  g_fp = std::move(provider);
}

std::shared_ptr<FontProvider> font_provider() {
  std::lock_guard<std::mutex> lk(g_fp_mu);
  return g_fp;
}

}  // namespace ui
