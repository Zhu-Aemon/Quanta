#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

// 把随仓字体与图标打包成单个 .cpp，确保拷贝单个可执行文件到裸机服务器时零依赖可用。
int main(int argc, char** argv) {
  if (argc < 4 || ((argc - 2) % 2) != 0) {
    std::fprintf(stderr, "用法: %s <out.cpp> (<func_name> <input_path>)...\n", argv[0]);
    return 1;
  }
  std::ofstream out(argv[1], std::ios::binary);
  if (!out) {
    std::fprintf(stderr, "无法写入 %s\n", argv[1]);
    return 1;
  }

  out << "#include \"ui/embedded_assets.h\"\n\n"
         "namespace ui::assets {\n"
         "namespace {\n\n";

  static const char kHex[] = "0123456789abcdef";
  std::vector<std::string> funcs;
  for (int i = 2; i < argc; i += 2) {
    const std::string func = argv[i];
    const std::string path = argv[i + 1];
    std::ifstream in(path, std::ios::binary);
    if (!in) {
      std::fprintf(stderr, "无法读取资源文件: %s\n", path.c_str());
      return 1;
    }
    std::vector<unsigned char> bytes((std::istreambuf_iterator<char>(in)),
                                     std::istreambuf_iterator<char>());
    funcs.push_back(func);
    out << "alignas(8) const unsigned char k_" << func << "[] = {\n";
    std::string buf;
    buf.reserve(65536);
    for (size_t j = 0; j < bytes.size(); ++j) {
      if ((j % 24) == 0) buf += "  ";
      const unsigned char b = bytes[j];
      buf += "0x";
      buf.push_back(kHex[b >> 4]);
      buf.push_back(kHex[b & 0x0F]);
      if (j + 1 < bytes.size()) buf.push_back(',');
      if ((j % 24) == 23 || j + 1 == bytes.size()) buf.push_back('\n');
      if (buf.size() >= 60000) {
        out.write(buf.data(), static_cast<std::streamsize>(buf.size()));
        buf.clear();
      }
    }
    if (!buf.empty()) out.write(buf.data(), static_cast<std::streamsize>(buf.size()));
    out << "};\n\n";
  }

  out << "}  // namespace\n\n";
  for (const std::string& func : funcs) {
    out << "Blob " << func << "() { return Blob{k_" << func << ", sizeof(k_" << func << ")}; }\n";
  }
  out << "\n}  // namespace ui::assets\n";
  return 0;
}
