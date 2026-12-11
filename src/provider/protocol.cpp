#include "protocol.hpp"

#include <cstring>

namespace vot::provider {

namespace {

const char kUserAgent[] =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/154.0.0.0 "
    "YaBrowser/26.11.0.0 Safari/537.36";
const char kComponentVersion[] = "26.11.1.1124";
const char kHmacKey[] = "bt8xH3VOlb4mqf0nqAibnDOoiPlXsisf";

// ---- SHA-256 и HMAC. Модуль движка самодостаточен и не зависит от библиотек программы. ----

struct Sha256 {
  uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  uint8_t buffer[64];
  uint64_t total = 0;
  size_t used = 0;

  static uint32_t rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
  void block(const uint8_t* p) {
    static const uint32_t k[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01,
        0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
        0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
        0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08,
        0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
        0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
      w[i] = uint32_t(p[4 * i]) << 24 | uint32_t(p[4 * i + 1]) << 16 | uint32_t(p[4 * i + 2]) << 8 | p[4 * i + 3];
    for (int i = 16; i < 64; i++)
      w[i] = w[i - 16] + (rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3)) + w[i - 7] +
             (rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10));
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for (int i = 0; i < 64; i++) {
      const uint32_t t1 = hh + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ (~e & g)) + k[i] + w[i];
      const uint32_t t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
      hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
  }
  void update(const void* data, size_t size) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    total += size;
    while (size) {
      const size_t take = size < 64 - used ? size : 64 - used;
      std::memcpy(buffer + used, p, take);
      used += take; p += take; size -= take;
      if (used == 64) { block(buffer); used = 0; }
    }
  }
  std::string digest() {
    const uint64_t bits = total * 8;
    const uint8_t one = 0x80, zero = 0;
    update(&one, 1);
    while (used != 56) update(&zero, 1);
    uint8_t length[8];
    for (int i = 0; i < 8; i++) length[i] = uint8_t(bits >> (56 - 8 * i));
    update(length, 8);
    std::string out;
    for (const uint32_t v : h)
      for (int shift = 24; shift >= 0; shift -= 8) out += char(v >> shift);
    return out;
  }
};

std::string sha256(std::string_view data) {
  Sha256 hash;
  hash.update(data.data(), data.size());
  return hash.digest();
}

std::string hmac_sha256(std::string_view key, std::string_view data) {
  std::string block(64, '\0');
  const std::string short_key = key.size() > 64 ? sha256(key) : std::string(key);
  std::memcpy(block.data(), short_key.data(), short_key.size());
  std::string inner(64, '\0'), outer(64, '\0');
  for (int i = 0; i < 64; i++) {
    inner[size_t(i)] = char(block[size_t(i)] ^ 0x36);
    outer[size_t(i)] = char(block[size_t(i)] ^ 0x5c);
  }
  return sha256(outer + sha256(inner + std::string(data)));
}

std::string hex(std::string_view bytes, bool upper = false) {
  const char* digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
  std::string out;
  for (const unsigned char c : bytes) {
    out += digits[c >> 4];
    out += digits[c & 15];
  }
  return out;
}

// ---- Protocol Buffers: только то, что нужно этим сообщениям. ----

void varint(std::string& out, uint64_t value) {
  while (value >= 0x80) {
    out += char(value | 0x80);
    value >>= 7;
  }
  out += char(value);
}
void tag(std::string& out, int field, int wire) { varint(out, uint64_t(field) << 3 | uint64_t(wire)); }
void put_string(std::string& out, int field, std::string_view value) {
  tag(out, field, 2);
  varint(out, value.size());
  out.append(value);
}
void put_bool(std::string& out, int field, bool value) {
  tag(out, field, 0);
  out += char(value ? 1 : 0);
}
void put_double(std::string& out, int field, double value) {
  tag(out, field, 1);
  uint64_t bits;
  std::memcpy(&bits, &value, 8);
  for (int i = 0; i < 8; i++) out += char(bits >> (8 * i));
}

struct Reader {
  std::string_view data;
  size_t at = 0;
  bool ok = true;
  bool done() const { return at >= data.size(); }
  uint64_t varint() {
    uint64_t value = 0;
    for (int shift = 0; shift < 64; shift += 7) {
      if (at >= data.size()) { ok = false; return 0; }
      const unsigned char byte = static_cast<unsigned char>(data[at++]);
      value |= uint64_t(byte & 0x7f) << shift;
      if (!(byte & 0x80)) return value;
    }
    ok = false;
    return 0;
  }
  std::string_view bytes(size_t count) {
    if (count > data.size() - at) { ok = false; return {}; }
    const std::string_view out = data.substr(at, count);
    at += count;
    return out;
  }
  double fixed64() {
    const std::string_view raw = bytes(8);
    if (!ok) return 0;
    uint64_t bits = 0;
    for (int i = 0; i < 8; i++) bits |= uint64_t(static_cast<unsigned char>(raw[size_t(i)])) << (8 * i);
    double value;
    std::memcpy(&value, &bits, 8);
    return value;
  }
  void skip(int wire) {
    if (wire == 0) varint();
    else if (wire == 1) bytes(8);
    else if (wire == 2) bytes(size_t(varint()));
    else if (wire == 5) bytes(4);
    else ok = false;
  }
};

Headers base_headers() {
  return {{"User-Agent", kUserAgent},     {"Accept", "application/x-protobuf"}, {"Accept-Language", "en"},
          {"Content-Type", "application/x-protobuf"}, {"Pragma", "no-cache"},   {"Cache-Control", "no-cache"}};
}

}  // namespace

std::string signature(std::string_view body) { return hex(hmac_sha256(kHmacKey, body)); }

std::string uuid_from_bytes(std::string_view bytes16) { return hex(bytes16.substr(0, 16), true); }

std::string encode_session_request(std::string_view uuid, std::string_view module) {
  std::string out;
  if (!uuid.empty()) put_string(out, 1, uuid);
  if (!module.empty()) put_string(out, 2, module);
  return out;
}

bool decode_session_response(std::string_view bytes, std::string& secret_key, int& expires) {
  Reader reader{bytes};
  secret_key.clear();
  expires = 0;
  while (reader.ok && !reader.done()) {
    const uint64_t key = reader.varint();
    const int field = int(key >> 3), wire = int(key & 7);
    if (field == 1 && wire == 2) secret_key = std::string(reader.bytes(size_t(reader.varint())));
    else if (field == 2 && wire == 0) expires = int(reader.varint());
    else reader.skip(wire);
  }
  return reader.ok && !secret_key.empty() && expires > 0;
}

std::string encode_translation_request(std::string_view url, double duration, std::string_view request_language,
                                       std::string_view response_language, bool live_voice) {
  // Порядок и набор полей повторяют YandexVOTProtobuf.encodeTranslationRequest: значения по умолчанию не пишутся.
  std::string help;
  put_string(help, 1, "video_file_url");
  put_string(help, 2, url);
  std::string out;
  if (!url.empty()) put_string(out, 3, url);
  put_bool(out, 5, true);                 // firstRequest
  if (duration != 0) put_double(out, 6, duration);
  put_bool(out, 7, true);                 // unknown0
  if (!request_language.empty()) put_string(out, 8, request_language);
  put_string(out, 11, help);              // translationHelp
  if (!response_language.empty()) put_string(out, 14, response_language);
  put_bool(out, 15, true);                // unknown2
  tag(out, 16, 0);                        // configVersion
  varint(out, 2);
  if (live_voice) put_bool(out, 18, true);
  return out;
}

bool decode_translation_response(std::string_view bytes, TranslationResponse& response) {
  Reader reader{bytes};
  response = TranslationResponse();
  while (reader.ok && !reader.done()) {
    const uint64_t key = reader.varint();
    const int field = int(key >> 3), wire = int(key & 7);
    const auto text = [&] { return std::string(reader.bytes(size_t(reader.varint()))); };
    if (field == 1 && wire == 2) response.url = text();
    else if (field == 2 && wire == 1) response.duration = reader.fixed64();
    else if (field == 4 && wire == 0) response.status = int(reader.varint());
    else if (field == 5 && wire == 0) response.remaining_time = int(reader.varint());
    else if (field == 7 && wire == 2) response.translation_id = text();
    else if (field == 8 && wire == 2) response.language = text();
    else if (field == 9 && wire == 2) response.message = text();
    else if (field == 10 && wire == 0) response.is_lively_voice = reader.varint() != 0;
    else reader.skip(wire);
  }
  return reader.ok;
}

Headers session_headers(std::string_view body) {
  Headers headers = base_headers();
  headers.emplace_back("Vtrans-Signature", signature(body));
  return headers;
}

Headers translation_headers(std::string_view uuid, std::string_view secret_key, std::string_view body) {
  const std::string token = std::string(uuid) + ":" + kTranslatePath + ":" + kComponentVersion;
  Headers headers = base_headers();
  headers.emplace_back("Vtrans-Signature", signature(body));
  headers.emplace_back("Sec-Vtrans-Sk", std::string(secret_key));
  headers.emplace_back("Sec-Vtrans-Token", signature(token) + ":" + token);
  return headers;
}

}  // namespace vot::provider
