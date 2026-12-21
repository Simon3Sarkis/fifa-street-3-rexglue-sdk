// See CMakeLists.txt.
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <string>

#include <rex/ui/fonts_inter.h>
#include <rex/ui/keybinds.h>

#include "host.h"
#include "scenes.h"

using namespace rex::ui;
using namespace rex::ui::pause_menu;

Host::Host() {
  ImGui::CreateContext();
  ImGuiIO& io = ImGui::GetIO();
  io.IniFilename = nullptr;
  io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
  ImFontConfig config;
  config.OversampleH = 1;
  config.OversampleV = 1;
  config.PixelSnapH = false;
  normal = io.Fonts->AddFontFromMemoryCompressedBase85TTF(GetInterRegularCompressedBase85(), 18.0f,
                                                          &config);
  strong = io.Fonts->AddFontFromMemoryCompressedBase85TTF(GetInterSemiBoldCompressedBase85(), 18.0f,
                                                          &config);
}
Host::~Host() {
  for (ImTextureData* tex : ImGui::GetPlatformIO().Textures) {
    delete static_cast<CpuTexture*>(tex->BackendUserData);
    tex->BackendUserData = nullptr;
    tex->SetTexID(ImTextureID_Invalid);
    tex->SetStatus(ImTextureStatus_Destroyed);
  }
  ImGui::DestroyContext();
}

int Host::Frame(State& state, Painter& painter, int width, int height, double now, Picture* onto) {
  ImGuiIO& io = ImGui::GetIO();
  io.DisplaySize = ImVec2(float(width), float(height));
  io.DeltaTime = 1.0f / 60.0f;
  ImGui::NewFrame();
  painter.SetPlainFonts(normal, strong);
  painter.Prepare(&drawer);
  state.UpdateLayout(float(width), float(height), painter);
  ImDrawList* list = ImGui::GetBackgroundDrawList();
  painter.Draw(list, state, state.Presence(now));
  const int vertices = list->VtxBuffer.Size;
  ImGui::Render();
  ImDrawData* data = ImGui::GetDrawData();
  ServeTextures(data);
  if (onto) {
    Rasterize(data, *onto);
  }
  return vertices;
}

bool LoadFontFile(const std::string& path, perf_overlay::Font& font) {
  font.name = std::filesystem::path(path).filename().string();
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return false;
  }
  if (path.ends_with(".ttf") || path.ends_with(".otf")) {
    font.ttf.assign(std::istreambuf_iterator<char>(in), {});
    return !font.ttf.empty();
  }
  std::string kind;
  in >> kind;
  size_t glyphs = 0;
  if (kind == "outlines") {
    in >> font.ascent >> font.descent >> font.even_odd >> glyphs;
    font.outlines.resize(glyphs);
    for (auto& g : font.outlines) {
      size_t contours = 0;
      in >> g.codepoint >> g.advance >> contours;
      g.contours.resize(contours);
      for (auto& contour : g.contours) {
        size_t points = 0;
        in >> points;
        contour.resize(points);
        for (auto& p : contour) {
          in >> p.x >> p.y >> p.control;
        }
      }
    }
  } else if (kind == "bitmap") {
    in >> font.atlas_width >> font.atlas_height >> font.pixel_size >> glyphs;
    font.glyphs.resize(glyphs);
    for (auto& g : font.glyphs) {
      in >> g.codepoint >> g.x >> g.y >> g.width >> g.height >> g.offset_x >> g.offset_y >>
          g.advance;
    }
    font.atlas.resize(size_t(font.atlas_width) * font.atlas_height);
    for (auto& v : font.atlas) {
      int value = 0;
      in >> value;
      v = uint8_t(value);
    }
  }
  return bool(in) && glyphs > 0;
}

namespace {

struct Options {
  std::string pictures;
  std::string only_style, only_scene, only_size;
  std::map<std::string, std::string> fonts, backgrounds;  // by style
};

void Press(State& state, VirtualKey key, double now) {
  state.KeyDown(key, false, false, now);
  state.KeyUp(key);
}

void DrawPictures(Host& host, const Options& options) {
  std::filesystem::create_directories(options.pictures);
  static constexpr int kSizes[][2] = {{1280, 800}, {1920, 1080}, {3440, 1440}, {3840, 2160}};
  // The device shown in each scene, so that every kind of prompt is seen.
  struct Scene {
    const char* name;
    PromptDevice device;
  };
  static constexpr Scene kScenes[] = {{"main", PromptDevice::kXbox},
                                      {"settings", PromptDevice::kKeyboard},
                                      {"confirm", PromptDevice::kPlayStation},
                                      {"long", PromptDevice::kNintendo},
                                      {"long_settings", PromptDevice::kKeyboard},
                                      {"long_confirm", PromptDevice::kSteam},
                                      {"apply", PromptDevice::kXbox},
                                      {"keys", PromptDevice::kKeyboard}};
  for (const Game& game : Games()) {
    if (!options.only_style.empty() && options.only_style != game.id) {
      continue;
    }
    perf_overlay::Font font;
    const auto font_path = options.fonts.find(game.id);
    const bool has_font = font_path != options.fonts.end() && LoadFontFile(font_path->second, font);
    if (font_path != options.fonts.end() && !has_font) {
      std::printf("can't read the font %s\n", font_path->second.c_str());
    }
    Picture background;
    const auto picture_path = options.backgrounds.find(game.id);
    if (picture_path != options.backgrounds.end() &&
        !LoadPicture(picture_path->second, background)) {
      std::printf("can't read the background %s\n", picture_path->second.c_str());
    }
    for (const auto& size : kSizes) {
      const int w = size[0], h = size[1];
      const std::string size_name = std::to_string(w) + "x" + std::to_string(h);
      if (!options.only_size.empty() && options.only_size != size_name) {
        continue;
      }
      const Picture behind = background.width ? Cover(background, w, h) : MadeUpScene(w, h, 7);
      Painter painter;
      if (has_font) {
        painter.SetGameFont(MakeFontSizes(font, game.style, ScaleFor(float(w), float(h))));
      }
      for (const Scene& scene : kScenes) {
        const std::string name = scene.name;
        const bool extra = name == "apply" || name == "keys" || name.starts_with("long_");
        if (options.only_scene.empty() ? extra && h != 800 && h != 2160
                                       : options.only_scene != name) {
          continue;
        }
        const bool longer = name.starts_with("long");
        FakeSettings settings(longer);
        PauseMenuTexts texts;
        texts.title = game.title;
        if (longer) {
          texts.title += " - Trainingslager am Stadtrand, dritter Einsatz des Tages";
        }
        State state(game.style, texts, &settings, nullptr);
        double now = 10.0;
        state.Open(longer ? LongRows() : game.rows, true, now);
        state.SetDevice(scene.device, false);
        now += 1.0;
        state.Tick(now);
        auto row_at = [&](PauseMenuRow::Place place) {
          while (state.rows()[state.focused_row()].place != place) {
            Press(state, VirtualKey::kDown, now);
          }
        };
        if (name == "main") {
          Press(state, VirtualKey::kDown, now);
        } else if (name == "settings" || name == "apply" || name == "keys" ||
                   name == "long_settings") {
          row_at(PauseMenuRow::Place::kSettings);
          Press(state, VirtualKey::kReturn, now);
          Press(state, VirtualKey::kE, now);
          Press(state, VirtualKey::kLeft, now);
          Press(state, VirtualKey::kDown, now);
          if (name == "settings") {
            Press(state, VirtualKey::kUp, now);
          } else if (name == "apply") {
            Press(state, VirtualKey::kRight, now);
            Press(state, VirtualKey::kEscape, now);
          } else if (name == "keys") {
            Press(state, VirtualKey::kQ, now);
            Press(state, VirtualKey::kQ, now);
            for (int i = 0; i < 9; ++i) {
              Press(state, VirtualKey::kDown, now);
            }
            Press(state, VirtualKey::kReturn, now);
          }
        } else if (name == "confirm" || name == "long_confirm") {
          row_at(longer ? PauseMenuRow::Place::kLeave : PauseMenuRow::Place::kQuit);
          Press(state, VirtualKey::kReturn, now);
        } else {
          for (int i = 0; i < 5; ++i) {
            Press(state, VirtualKey::kDown, now);
          }
        }
        // ImGui asks for new letters' textures with the frame that first shows them.
        host.Frame(state, painter, w, h, now);
        Picture picture = behind;
        host.Frame(state, painter, w, h, now, &picture);
        const std::string file =
            options.pictures + "/" + game.id + "_" + name + "_" + size_name + ".png";
        if (!SavePng(file, picture)) {
          std::printf("can't write %s\n", file.c_str());
        }
      }
      std::printf("%s %s\n", game.id.c_str(), size_name.c_str());
    }
  }
}

}  // namespace

int main(int argc, char** argv) {
  Options options;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    const std::string value = i + 1 < argc ? argv[i + 1] : "";
    auto pair = [&](std::map<std::string, std::string>& into) {
      const size_t equals = value.find('=');
      if (equals != std::string::npos) {
        into[value.substr(0, equals)] = value.substr(equals + 1);
      }
      ++i;
    };
    if (arg == "--pictures") {
      options.pictures = value;
      ++i;
    } else if (arg == "--style") {
      options.only_style = value;
      ++i;
    } else if (arg == "--scene") {
      options.only_scene = value;
      ++i;
    } else if (arg == "--size") {
      options.only_size = value;
      ++i;
    } else if (arg == "--font") {
      pair(options.fonts);
    } else if (arg == "--background") {
      pair(options.backgrounds);
    } else {
      std::printf(
          "pause_menu_test [--pictures <folder>] [--style <name>] [--scene <name>] [--size WxH]\n"
          "  [--font <style>=<file>] [--background <style>=<picture>]\n"
          "Fonts and backgrounds from a game stay on your machine: don't commit them.\n");
      return 2;
    }
  }
  Host host;
  const int failed = RunChecks(host);
  if (!options.pictures.empty()) {
    DrawPictures(host, options);
  }
  return failed ? 1 : 0;
}
