import pathlib

p = pathlib.Path(r"D:\Quanta\src\platform\win32\main_win32.cpp")
t = p.read_text(encoding="utf-8")
old = """void render(App& app) {
  if (!app.painter || !app.mem_dc) return;
  app.ws->draw(*app.painter);
  cairo_surface_flush(app.surface);
  ::BitBlt(app.dc, 0, 0, app.width, app.height, app.mem_dc, 0, 0, SRCCOPY);
}"""
new = """void render(App& app) {
  if (!app.painter || !app.mem_dc) return;
  const auto t0 = std::chrono::steady_clock::now();
  app.ws->draw(*app.painter);
  const auto t1 = std::chrono::steady_clock::now();
  cairo_surface_flush(app.surface);
  const auto t2 = std::chrono::steady_clock::now();
  ::BitBlt(app.dc, 0, 0, app.width, app.height, app.mem_dc, 0, 0, SRCCOPY);
  const auto t3 = std::chrono::steady_clock::now();

  static double acc[3] = {0, 0, 0};
  static int n = 0;
  const auto us = [](auto a, auto b) { return std::chrono::duration<double, std::micro>(b - a).count(); };
  acc[0] += us(t0, t1);
  acc[1] += us(t1, t2);
  acc[2] += us(t2, t3);
  if (++n >= 60) {
    std::fprintf(stderr, "[render] draw=%.0fus flush=%.0fus blt=%.0fus\\n",
                 acc[0] / n, acc[1] / n, acc[2] / n);
    acc[0] = acc[1] = acc[2] = 0;
    n = 0;
  }
}"""
assert old in t, "pattern missing"
p.write_text(t.replace(old, new), encoding="utf-8")
print("patched")
