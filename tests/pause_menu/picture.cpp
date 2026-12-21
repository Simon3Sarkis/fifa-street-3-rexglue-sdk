#include "picture.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_HDR
#include <stb_image.h>

bool LoadPicture(const std::string& path, Picture& out) {
  int w = 0, h = 0, n = 0;
  uint8_t* data = stbi_load(path.c_str(), &w, &h, &n, 4);
  if (!data) {
    return false;
  }
  out = Picture(w, h);
  std::memcpy(out.rgba.data(), data, out.rgba.size());
  stbi_image_free(data);
  for (size_t i = 3; i < out.rgba.size(); i += 4) {
    out.rgba[i] = 255;
  }
  return true;
}

// ---------------------------------------------------------------------------------------------
// PNG: each row stored as the difference to the one above or the pixel before, packed with
// deflate's fixed codes and a one-entry match table.

namespace {

uint32_t Crc(const uint8_t* p, size_t n, uint32_t crc) {
  static const std::array<uint32_t, 256> table = [] {
    std::array<uint32_t, 256> t{};
    for (uint32_t i = 0; i < 256; ++i) {
      uint32_t c = i;
      for (int k = 0; k < 8; ++k) {
        c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
      }
      t[i] = c;
    }
    return t;
  }();
  for (size_t i = 0; i < n; ++i) {
    crc = table[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
  }
  return crc;
}

class Deflate {
 public:
  std::vector<uint8_t> Pack(const std::vector<uint8_t>& in) {
    out_ = {0x78, 0x01};
    Bits(1, 1);
    Bits(1, 2);
    std::vector<int> last(1 << 16, -1);
    size_t i = 0;
    while (i < in.size()) {
      int length = 0;
      size_t distance = 0;
      if (i + 4 <= in.size()) {
        uint32_t v;
        std::memcpy(&v, &in[i], 4);
        int& slot = last[(v * 2654435761u) >> 16];
        if (slot >= 0 && i - size_t(slot) <= 32768) {
          const size_t from = size_t(slot);
          const int most = int(std::min<size_t>(258, in.size() - i));
          while (length < most && in[from + size_t(length)] == in[i + size_t(length)]) {
            ++length;
          }
          distance = i - from;
        }
        slot = int(i);
      }
      if (length >= 4) {
        Match(length, int(distance));
        i += size_t(length);
      } else {
        Symbol(in[i++]);
      }
    }
    Symbol(256);
    Bits(0, 7);
    uint32_t a = 1, b = 0;
    for (uint8_t v : in) {
      a = (a + v) % 65521;
      b = (b + a) % 65521;
    }
    for (int shift : {8, 0}) {
      out_.push_back(uint8_t(b >> shift));
    }
    for (int shift : {8, 0}) {
      out_.push_back(uint8_t(a >> shift));
    }
    return std::move(out_);
  }

 private:
  void Bits(uint32_t v, int n) {
    hold_ |= uint64_t(v) << count_;
    count_ += n;
    while (count_ >= 8) {
      out_.push_back(uint8_t(hold_));
      hold_ >>= 8;
      count_ -= 8;
    }
  }
  void Code(uint32_t code, int n) {  // codes go in highest bit first
    uint32_t turned = 0;
    for (int i = 0; i < n; ++i) {
      turned |= ((code >> i) & 1) << (n - 1 - i);
    }
    Bits(turned, n);
  }
  void Symbol(int s) {
    if (s < 144) {
      Code(uint32_t(0x30 + s), 8);
    } else if (s < 256) {
      Code(uint32_t(0x190 + s - 144), 9);
    } else if (s < 280) {
      Code(uint32_t(s - 256), 7);
    } else {
      Code(uint32_t(0xC0 + s - 280), 8);
    }
  }
  void Match(int length, int distance) {
    static constexpr int kLength[29] = {3,  4,  5,  6,   7,   8,   9,   10,  11, 13,
                                        15, 17, 19, 23,  27,  31,  35,  43,  51, 59,
                                        67, 83, 99, 115, 131, 163, 195, 227, 258};
    static constexpr int kLengthBits[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                            2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    int l = 28;
    while (kLength[l] > length) {
      --l;
    }
    Symbol(257 + l);
    Bits(uint32_t(length - kLength[l]), kLengthBits[l]);
    int d = 0, base = 1, bits = 0;
    while (distance >= base + (1 << bits)) {
      base += 1 << bits;
      ++d;
      bits = d < 4 ? 0 : d / 2 - 1;
    }
    Code(uint32_t(d), 5);
    Bits(uint32_t(distance - base), bits);
  }
  std::vector<uint8_t> out_;
  uint64_t hold_ = 0;
  int count_ = 0;
};

}  // namespace

bool SavePng(const std::string& path, const Picture& p) {
  std::vector<uint8_t> raw;
  raw.reserve(size_t(p.height) * (size_t(p.width) * 3 + 1));
  std::vector<uint8_t> up(size_t(p.width) * 3), sub(up.size());
  for (int y = 0; y < p.height; ++y) {
    uint64_t up_cost = 0, sub_cost = 0;
    for (int x = 0; x < p.width; ++x) {
      for (int c = 0; c < 3; ++c) {
        const size_t i = size_t(x) * 3 + size_t(c);
        const uint8_t v = p.at(x, y)[c];
        up[i] = uint8_t(v - (y ? p.at(x, y - 1)[c] : 0));
        sub[i] = uint8_t(v - (x ? p.at(x - 1, y)[c] : 0));
        up_cost += uint64_t(std::abs(int8_t(up[i])));
        sub_cost += uint64_t(std::abs(int8_t(sub[i])));
      }
    }
    const bool use_up = up_cost <= sub_cost;
    raw.push_back(use_up ? 2 : 1);
    raw.insert(raw.end(), use_up ? up.begin() : sub.begin(), use_up ? up.end() : sub.end());
  }
  FILE* f = std::fopen(path.c_str(), "wb");
  if (!f) {
    return false;
  }
  auto big = [](uint32_t v) {
    return std::array<uint8_t, 4>{uint8_t(v >> 24), uint8_t(v >> 16), uint8_t(v >> 8), uint8_t(v)};
  };
  auto chunk = [&](const char* name, const std::vector<uint8_t>& data) {
    const auto size = big(uint32_t(data.size()));
    std::fwrite(size.data(), 1, 4, f);
    std::fwrite(name, 1, 4, f);
    std::fwrite(data.data(), 1, data.size(), f);
    uint32_t crc = Crc(reinterpret_cast<const uint8_t*>(name), 4, 0xFFFFFFFFu);
    const auto end = big(Crc(data.data(), data.size(), crc) ^ 0xFFFFFFFFu);
    std::fwrite(end.data(), 1, 4, f);
  };
  static constexpr uint8_t kSignature[8] = {0x89, 'P', 'N', 'G', 13, 10, 26, 10};
  std::fwrite(kSignature, 1, 8, f);
  std::vector<uint8_t> header;
  for (uint8_t v : big(uint32_t(p.width)))
    header.push_back(v);
  for (uint8_t v : big(uint32_t(p.height)))
    header.push_back(v);
  for (uint8_t v : {8, 2, 0, 0, 0})
    header.push_back(v);
  chunk("IHDR", header);
  chunk("IDAT", Deflate().Pack(raw));
  chunk("IEND", {});
  return std::fclose(f) == 0;
}

// ---------------------------------------------------------------------------------------------

Picture Cover(const Picture& from, int width, int height) {
  Picture out(width, height);
  const float scale =
      std::max(float(width) / float(from.width), float(height) / float(from.height));
  const float ox = (float(from.width) - float(width) / scale) * 0.5f;
  const float oy = (float(from.height) - float(height) / scale) * 0.5f;
  for (int y = 0; y < height; ++y) {
    const float sy =
        std::clamp((float(y) + 0.5f) / scale + oy - 0.5f, 0.0f, float(from.height) - 1.001f);
    const int y0 = int(sy);
    const float fy = sy - float(y0);
    for (int x = 0; x < width; ++x) {
      const float sx =
          std::clamp((float(x) + 0.5f) / scale + ox - 0.5f, 0.0f, float(from.width) - 1.001f);
      const int x0 = int(sx);
      const float fx = sx - float(x0);
      const uint8_t *a = from.at(x0, y0), *b = from.at(x0, std::min(y0 + 1, from.height - 1));
      for (int c = 0; c < 3; ++c) {
        const float top = float(a[c]) * (1 - fx) + float(a[c + 4]) * fx;
        const float low = float(b[c]) * (1 - fx) + float(b[c + 4]) * fx;
        out.at(x, y)[c] = uint8_t(top * (1 - fy) + low * fy + 0.5f);
      }
    }
  }
  return out;
}

Picture MadeUpScene(int width, int height, uint32_t seed) {
  Picture out(width, height);
  const float phase = float(seed % 100) * 0.7f;
  for (int y = 0; y < height; ++y) {
    for (int x = 0; x < width; ++x) {
      const float u = float(x) / float(height), v = float(y) / float(height);
      const float hill =
          0.46f + 0.05f * std::sin(u * 3.1f + phase) + 0.03f * std::sin(u * 7.7f + phase * 2);
      float r, g, b;
      if (v < hill) {
        const float t = v / hill;
        r = 90 + 130 * t, g = 140 + 80 * t, b = 200 + 25 * t;
        const float sx = u - 1.25f, sy = v - 0.2f;
        const float sun = std::exp(-(sx * sx + sy * sy) * 60.0f);
        r += 120 * sun, g += 110 * sun, b += 60 * sun;
      } else {
        const float t = (v - hill) / (1 - hill);
        const float stripe = std::sin((u - 0.9f) / (0.15f + t) * 9.0f + phase) > 0 ? 10.0f : -10.0f;
        r = 92 - 34 * t + stripe, g = 118 - 30 * t + stripe, b = 70 - 26 * t + stripe;
      }
      uint8_t* p = out.at(x, y);
      p[0] = uint8_t(std::clamp(r, 0.0f, 255.0f));
      p[1] = uint8_t(std::clamp(g, 0.0f, 255.0f));
      p[2] = uint8_t(std::clamp(b, 0.0f, 255.0f));
    }
  }
  return out;
}

// ---------------------------------------------------------------------------------------------

void ServeTextures(ImDrawData* data) {
  if (!data->Textures) {
    return;
  }
  for (ImTextureData* tex : *data->Textures) {
    if (tex->Status == ImTextureStatus_WantDestroy) {
      delete static_cast<CpuTexture*>(tex->BackendUserData);
      tex->BackendUserData = nullptr;
      tex->SetTexID(ImTextureID_Invalid);
      tex->SetStatus(ImTextureStatus_Destroyed);
      continue;
    }
    if (tex->Status != ImTextureStatus_WantCreate && tex->Status != ImTextureStatus_WantUpdates) {
      continue;
    }
    std::vector<uint8_t> rgba(size_t(tex->Width) * tex->Height * 4, 255);
    const auto* from = static_cast<const uint8_t*>(tex->GetPixels());
    if (tex->Format == ImTextureFormat_RGBA32) {
      std::memcpy(rgba.data(), from, rgba.size());
    } else {
      for (size_t i = 0; i < rgba.size() / 4; ++i) {
        rgba[i * 4 + 3] = from[i];
      }
    }
    delete static_cast<CpuTexture*>(tex->BackendUserData);
    auto* made = new CpuTexture(uint32_t(tex->Width), uint32_t(tex->Height), rgba.data());
    tex->BackendUserData = made;
    tex->SetTexID(reinterpret_cast<ImTextureID>(static_cast<rex::ui::ImmediateTexture*>(made)));
    tex->SetStatus(ImTextureStatus_OK);
  }
}

namespace {

struct Clip {
  int x0, y0, x1, y1;
};

void Triangle(Picture& onto, const Clip& clip, const CpuTexture* texture, const ImDrawVert& a,
              const ImDrawVert& b, const ImDrawVert& c) {
  // 1/256 pixel, as GPUs; the top-left rule keeps shared edges from being drawn twice.
  const ImDrawVert* v[3] = {&a, &b, &c};
  int64_t x[3], y[3];
  for (int i = 0; i < 3; ++i) {
    x[i] = std::llround(double(v[i]->pos.x) * 256.0);
    y[i] = std::llround(double(v[i]->pos.y) * 256.0);
  }
  int64_t area = (x[1] - x[0]) * (y[2] - y[0]) - (y[1] - y[0]) * (x[2] - x[0]);
  if (area == 0) {
    return;
  }
  if (area < 0) {
    std::swap(x[1], x[2]);
    std::swap(y[1], y[2]);
    std::swap(v[1], v[2]);
    area = -area;
  }
  const auto [min_x, max_x] = std::minmax({x[0], x[1], x[2]});
  const auto [min_y, max_y] = std::minmax({y[0], y[1], y[2]});
  const int px0 = std::max(clip.x0, int((min_x - 128) >> 8));
  const int px1 = std::min(clip.x1, int((max_x + 128) >> 8) + 1);
  const int py0 = std::max(clip.y0, int((min_y - 128) >> 8));
  const int py1 = std::min(clip.y1, int((max_y + 128) >> 8) + 1);
  // Edge i lies opposite corner i.
  int64_t dx[3], dy[3], bias[3];
  for (int i = 0; i < 3; ++i) {
    const int p = (i + 1) % 3, q = (i + 2) % 3;
    dx[i] = x[q] - x[p];
    dy[i] = y[q] - y[p];
    const bool top_left = dy[i] < 0 || (dy[i] == 0 && dx[i] > 0);
    bias[i] = top_left ? 0 : -1;
  }
  const float inverse = 1.0f / float(area);
  float col[3][4];
  for (int i = 0; i < 3; ++i) {
    col[i][0] = float((v[i]->col >> IM_COL32_R_SHIFT) & 0xFF);
    col[i][1] = float((v[i]->col >> IM_COL32_G_SHIFT) & 0xFF);
    col[i][2] = float((v[i]->col >> IM_COL32_B_SHIFT) & 0xFF);
    col[i][3] = float((v[i]->col >> IM_COL32_A_SHIFT) & 0xFF) / 255.0f;
  }
  const bool flat = a.col == b.col && b.col == c.col;
  const bool plain = a.uv.x == b.uv.x && b.uv.x == c.uv.x && a.uv.y == b.uv.y && b.uv.y == c.uv.y;
  auto sample = [&](float tu, float tv, float out[4]) {
    const float fx = tu * float(texture->width) - 0.5f, fy = tv * float(texture->height) - 0.5f;
    const int ix = int(std::floor(fx)), iy = int(std::floor(fy));
    const float wx = fx - float(ix), wy = fy - float(iy);
    for (int k = 0; k < 4; ++k) {
      out[k] = 0.0f;
    }
    for (int j = 0; j < 4; ++j) {
      const int sx = std::clamp(ix + (j & 1), 0, int(texture->width) - 1);
      const int sy = std::clamp(iy + (j >> 1), 0, int(texture->height) - 1);
      const float w = (j & 1 ? wx : 1 - wx) * (j >> 1 ? wy : 1 - wy);
      const uint8_t* t = texture->pixels.data() + (size_t(sy) * texture->width + size_t(sx)) * 4;
      for (int k = 0; k < 4; ++k) {
        out[k] += w * float(t[k]) / 255.0f;
      }
    }
  };
  float whole[4] = {1, 1, 1, 1};
  if (texture && plain) {
    sample(a.uv.x, a.uv.y, whole);
  }
  for (int py = py0; py < py1; ++py) {
    int64_t e[3];
    for (int i = 0; i < 3; ++i) {
      const int p = (i + 1) % 3;
      e[i] = dx[i] * (int64_t(py) * 256 + 128 - y[p]) - dy[i] * (int64_t(px0) * 256 + 128 - x[p]);
    }
    uint8_t* dst = onto.at(px0, py);
    for (int px = px0; px < px1; ++px, dst += 4) {
      if (e[0] + bias[0] >= 0 && e[1] + bias[1] >= 0 && e[2] + bias[2] >= 0) {
        const float w0 = float(e[0]) * inverse, w1 = float(e[1]) * inverse, w2 = 1.0f - w0 - w1;
        float src[4];
        for (int k = 0; k < 4; ++k) {
          src[k] = flat ? col[0][k] : col[0][k] * w0 + col[1][k] * w1 + col[2][k] * w2;
        }
        float t[4] = {whole[0], whole[1], whole[2], whole[3]};
        if (texture && !plain) {
          sample(v[0]->uv.x * w0 + v[1]->uv.x * w1 + v[2]->uv.x * w2,
                 v[0]->uv.y * w0 + v[1]->uv.y * w1 + v[2]->uv.y * w2, t);
        }
        const float alpha = src[3] * t[3];
        for (int k = 0; k < 3; ++k) {
          dst[k] = uint8_t(src[k] * t[k] * alpha + float(dst[k]) * (1.0f - alpha) + 0.5f);
        }
      }
      for (int i = 0; i < 3; ++i) {
        e[i] -= dy[i] * 256;
      }
    }
  }
}

}  // namespace

void Rasterize(const ImDrawData* data, Picture& onto) {
  for (const ImDrawList* list : data->CmdLists) {
    for (const ImDrawCmd& cmd : list->CmdBuffer) {
      const Clip clip{std::max(0, int(cmd.ClipRect.x)), std::max(0, int(cmd.ClipRect.y)),
                      std::min(onto.width, int(std::ceil(cmd.ClipRect.z))),
                      std::min(onto.height, int(std::ceil(cmd.ClipRect.w)))};
      const auto* texture = static_cast<const CpuTexture*>(
          reinterpret_cast<const rex::ui::ImmediateTexture*>(cmd.GetTexID()));
      for (unsigned i = 0; i + 2 < cmd.ElemCount; i += 3) {
        const ImDrawIdx* index = list->IdxBuffer.Data + cmd.IdxOffset + i;
        const ImDrawVert* verts = list->VtxBuffer.Data + cmd.VtxOffset;
        Triangle(onto, clip, texture, verts[index[0]], verts[index[1]], verts[index[2]]);
      }
    }
  }
}
