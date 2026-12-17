#include "core/remote_mux.h"

#include <algorithm>
#include <cstring>

namespace core {

void write_u32_le(std::string& out, uint32_t v) {
  out.push_back(static_cast<char>(v & 0xFFu));
  out.push_back(static_cast<char>((v >> 8) & 0xFFu));
  out.push_back(static_cast<char>((v >> 16) & 0xFFu));
  out.push_back(static_cast<char>((v >> 24) & 0xFFu));
}

uint32_t read_u32_le(const char* p) {
  const auto b = reinterpret_cast<const unsigned char*>(p);
  return static_cast<uint32_t>(b[0]) | (static_cast<uint32_t>(b[1]) << 8) |
         (static_cast<uint32_t>(b[2]) << 16) | (static_cast<uint32_t>(b[3]) << 24);
}

std::string encode_mux_frame(uint32_t stream_id, MuxKind kind, std::string_view payload) {
  std::string out;
  out.reserve(kMuxHeaderBytes + payload.size());
  write_u32_le(out, static_cast<uint32_t>(payload.size()));
  write_u32_le(out, stream_id);
  out.push_back(static_cast<char>(static_cast<uint8_t>(kind)));
  out.append(payload.data(), payload.size());
  return out;
}

std::string encode_rpc_payload(std::string_view meta_json, std::string_view raw_bytes) {
  std::string out;
  out.reserve(4 + meta_json.size() + raw_bytes.size());
  write_u32_le(out, static_cast<uint32_t>(meta_json.size()));
  out.append(meta_json.data(), meta_json.size());
  out.append(raw_bytes.data(), raw_bytes.size());
  return out;
}

bool decode_rpc_payload(std::string_view payload, std::string_view& meta_json,
                        std::string_view& raw_bytes) {
  if (payload.size() < 4) return false;
  const uint32_t meta_len = read_u32_le(payload.data());
  if (4ull + meta_len > payload.size()) return false;
  meta_json = payload.substr(4, meta_len);
  raw_bytes = payload.substr(4 + meta_len);
  return true;
}

std::string encode_resize_payload(int cols, int rows) {
  std::string out;
  out.reserve(8);
  write_u32_le(out, static_cast<uint32_t>(std::max(1, cols)));
  write_u32_le(out, static_cast<uint32_t>(std::max(1, rows)));
  return out;
}

bool decode_resize_payload(std::string_view payload, int& cols, int& rows) {
  if (payload.size() < 8) return false;
  cols = static_cast<int>(read_u32_le(payload.data()));
  rows = static_cast<int>(read_u32_le(payload.data() + 4));
  return cols > 0 && rows > 0;
}

bool MuxDecoder::feed(std::string_view chunk, const OnFrame& cb) {
  if (!chunk.empty()) buf_.append(chunk.data(), chunk.size());
  size_t pos = 0;
  while (buf_.size() - pos >= kMuxHeaderBytes) {
    const uint32_t len = read_u32_le(buf_.data() + pos);
    if (len > kMuxMaxPayload) {
      buf_.clear();
      return false;
    }
    if (buf_.size() - pos < kMuxHeaderBytes + len) break;
    const uint32_t stream_id = read_u32_le(buf_.data() + pos + 4);
    const auto raw_kind = static_cast<uint8_t>(buf_[pos + 8]);
    if (raw_kind < static_cast<uint8_t>(MuxKind::RpcReq) ||
        raw_kind > static_cast<uint8_t>(MuxKind::StreamClose)) {
      buf_.clear();
      return false;
    }
    MuxFrame f;
    f.stream_id = stream_id;
    f.kind = static_cast<MuxKind>(raw_kind);
    f.payload = std::string_view(buf_.data() + pos + kMuxHeaderBytes, len);
    if (cb) cb(f);
    pos += kMuxHeaderBytes + len;
  }
  if (pos > 0) buf_.erase(0, pos);
  return true;
}

}  // namespace core
