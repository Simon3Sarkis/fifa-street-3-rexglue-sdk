// Pictures for the pause menu's test: ImGui's draw data drawn on the CPU, PNG files in and out.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <imgui.h>

#include <rex/ui/immediate_drawer.h>

struct Picture {
  int width = 0, height = 0;
  std::vector<uint8_t> rgba;
  Picture() = default;
  Picture(int w, int h) : width(w), height(h), rgba(size_t(w) * h * 4, 255) {}
  uint8_t* at(int x, int y) { return rgba.data() + (size_t(y) * width + x) * 4; }
  const uint8_t* at(int x, int y) const { return rgba.data() + (size_t(y) * width + x) * 4; }
};

// False if it can't be read. PNG, JPEG, BMP.
bool LoadPicture(const std::string& path, Picture& out);
bool SavePng(const std::string& path, const Picture& picture);
// `from` scaled to fill `width` x `height`, its middle kept.
Picture Cover(const Picture& from, int width, int height);
// A made-up scene for the background when there is no picture: sky, hills, a few bright spots.
Picture MadeUpScene(int width, int height, uint32_t seed);

// Textures as the menu's glyph sets make them, kept in memory.
class CpuTexture : public rex::ui::ImmediateTexture {
 public:
  CpuTexture(uint32_t width, uint32_t height, const uint8_t* rgba)
      : ImmediateTexture(width, height), pixels(rgba, rgba + size_t(width) * height * 4) {}
  std::vector<uint8_t> pixels;  // RGBA
};
class CpuDrawer : public rex::ui::ImmediateDrawer {
 public:
  std::unique_ptr<rex::ui::ImmediateTexture> CreateTexture(uint32_t width, uint32_t height,
                                                           rex::ui::ImmediateTextureFilter, bool,
                                                           const uint8_t* data) override {
    return std::make_unique<CpuTexture>(width, height, data);
  }
  void BeginDrawBatch(const rex::ui::ImmediateDrawBatch&) override {}
  void Draw(const rex::ui::ImmediateDraw&) override {}
  void EndDrawBatch() override {}
};

// Answers ImGui's texture requests (its font atlas) with CpuTextures.
void ServeTextures(ImDrawData* data);
// Blends the draw data onto `onto` as the SDK's immediate drawers do: source alpha, bilinear.
void Rasterize(const ImDrawData* data, Picture& onto);
