#pragma once

#include <cstddef>

namespace ui::assets {

struct Blob {
  const unsigned char* data;
  size_t size;
};

Blob font_quanta_icons();
Blob font_allo();
Blob font_jb_regular();
Blob font_jb_bold();
Blob font_jb_italic();
Blob font_jb_bold_italic();
Blob font_adwaita_mono();
Blob font_nerd_symbols();
Blob icon_logo_32();
Blob icon_logo_64();

}  // namespace ui::assets
