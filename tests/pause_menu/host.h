// An ImGui context like the SDK's (Inter, dynamic atlas) that draws the menu into a Picture.
#pragma once

#include <string>

#include <imgui.h>

#include <ui/overlay/pause_menu_draw.h>
#include <ui/overlay/pause_menu_state.h>

#include "picture.h"

class Host {
 public:
  Host();
  ~Host();
  // One frame at this size: layout, drawing; into `onto` if given. Returns the vertex count.
  int Frame(rex::ui::pause_menu::State& state, rex::ui::pause_menu::Painter& painter, int width,
            int height, double now, Picture* onto = nullptr);
  CpuDrawer drawer;
  ImFont* normal = nullptr;
  ImFont* strong = nullptr;
};

// A game font for --font: a .ttf, or the text format written by the ports' tools:
//   outlines <ascent> <descent> <even_odd> <glyphs>, then per glyph: <code> <advance> <contours>,
//   per contour <points>, per point <x> <y> <control> bitmap <width> <height> <pixel_size>
//   <glyphs>, then per glyph <code> <x> <y> <w> <h> <offset_x> <offset_y> <advance>, then width x
//   height coverage values
bool LoadFontFile(const std::string& path, rex::ui::perf_overlay::Font& font);

// The unit checks; how many failed.
int RunChecks(Host& host);
