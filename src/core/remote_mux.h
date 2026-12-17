#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

namespace core {

/// 远端多路复用通道帧类型（运行在单一 OpenSSH stdin/stdout 二进制流之上）。
enum class MuxKind : uint8_t {
  RpcReq = 1,
  RpcResp = 2,
  Event = 3,
  StreamData = 4,
  StreamResize = 5,
  StreamClose = 6,
};

struct MuxFrame {
  uint32_t stream_id = 0;
  MuxKind kind = MuxKind::RpcReq;
  std::string_view payload;
};

/// 最大单帧载荷（64 MiB）：防止异常/损坏数据导致内存暴涨。
inline constexpr uint32_t kMuxMaxPayload = 64u * 1024u * 1024u;
inline constexpr size_t kMuxHeaderBytes = 9;

void write_u32_le(std::string& out, uint32_t v);
uint32_t read_u32_le(const char* p);

/// 拼出一帧完整线格式：[4B payload_len][4B stream_id][1B kind][payload]。
std::string encode_mux_frame(uint32_t stream_id, MuxKind kind, std::string_view payload);

/// RPC / Event 载荷格式：[4B meta_json_len][meta_json][raw_bytes]，
/// 让文件内容与二进制图片免于 base64 膨胀与 JSON 转义。
std::string encode_rpc_payload(std::string_view meta_json, std::string_view raw_bytes = {});
bool decode_rpc_payload(std::string_view payload, std::string_view& meta_json,
                        std::string_view& raw_bytes);

std::string encode_resize_payload(int cols, int rows);
bool decode_resize_payload(std::string_view payload, int& cols, int& rows);

/// 增量帧解码器：不碰 OS/fd，可直接在内存流和单元测试中喂入任意分片。
class MuxDecoder {
 public:
  using OnFrame = std::function<void(const MuxFrame&)>;

  /// 返回 false 表示收到非法帧头（如越界长度），调用方应断开会话。
  bool feed(std::string_view chunk, const OnFrame& cb);
  void reset() { buf_.clear(); }
  size_t buffered_bytes() const { return buf_.size(); }

 private:
  std::string buf_;
};

}  // namespace core
