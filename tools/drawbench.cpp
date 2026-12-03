
#include <cairo.h>
#include <chrono>
#include <cstdio>

#include "ui/cairo_painter.h"
#include "ui/themes/themes.h"
#include "ui/workspace.h"

int main(int argc, char** argv) {
  const char* file = argc > 1 ? argv[1] : "D:/Quanta/bench/big.cpp";
  const int W = 1264, H = 821;

  cairo_surface_t* s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, W, H);
  cairo_t* cr = cairo_create(s);
  ui::CairoPainter painter(cr, W, H, 15);
  ui::Workspace ws(ui::resolve_theme(""));
  ws.set_metrics(painter.advance(), painter.advance_wide(), painter.line_height(), painter.ascent());
  ws.resize(W, H);

  // 1) 打开耗时
  auto t0 = std::chrono::steady_clock::now();
  ws.open_path(file);
  auto t1 = std::chrono::steady_clock::now();
  // 首帧（含高亮/布局/建段落表）
  ws.draw(painter);
  auto t2 = std::chrono::steady_clock::now();

  auto ms = [](auto a, auto b) {
    return std::chrono::duration<double, std::milli>(b - a).count();
  };
  std::printf("open=%.1fms  first_draw=%.1fms\\n", ms(t0, t1), ms(t1, t2));

  // 2) 滚动时的稳态帧耗时
  const int N = 200;
  double total = 0, worst = 0;
  for (int i = 0; i < N; ++i) {
    auto a = std::chrono::steady_clock::now();
    ws.scroll(3);
    ws.draw(painter);
    auto b = std::chrono::steady_clock::now();
    const double dt = ms(a, b);
    total += dt;
    if (dt > worst) worst = dt;
  }
  std::printf("scroll frame: avg=%.2fms worst=%.2fms  (%d frames)\\n", total / N, worst, N);

  // 3) 只 draw 不滚动（稳态重绘）
  total = 0; worst = 0;
  for (int i = 0; i < N; ++i) {
    auto a = std::chrono::steady_clock::now();
    ws.draw(painter);
    auto b = std::chrono::steady_clock::now();
    const double dt = ms(a, b);
    total += dt;
    if (dt > worst) worst = dt;
  }
  std::printf("redraw only : avg=%.2fms worst=%.2fms\\n", total / N, worst);

  cairo_destroy(cr);
  cairo_surface_destroy(s);
  return 0;
}
