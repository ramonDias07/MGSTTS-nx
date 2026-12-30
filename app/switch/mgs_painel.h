// MGS Twin Snakes Switch port - the menu's picture, drawn on the CPU (fase 117, 2026-12-12).
//
// Port of gears2-nx's gow2_painel (modified by Houndbr): Lost Planet 3's menu look (modelo-menu-port, section 1.1) without
// Dear ImGui. The menu draws into a Lienzo (rounded boxes, borders, triangles, text in the console's own font) and
// menu_nx.cpp hands the ARGB picture to the presenter as a menu layer (alpha blended over the game). Redrawn only when
// something on it changes.

#pragma once

#include <cstdint>
#include <string_view>
#include <vector>

namespace mgs::painel {

struct Color {
  float r = 0, g = 0, b = 0, a = 1;
};

class Lienzo {
 public:
  Lienzo(uint32_t ancho, uint32_t alto);

  uint32_t ancho() const { return ancho_; }
  uint32_t alto() const { return alto_; }

  // A filled box; `radio` rounds its corners.
  void Caja(float x, float y, float w, float h, Color c, float radio = 0);
  // A box's outline, `grosor` pixels wide, inside the box.
  void Borde(float x, float y, float w, float h, Color c, float grosor, float radio = 0);
  void Triangulo(float x0, float y0, float x1, float y1, float x2, float y2, Color c);
  // A line of UTF-8 text with its top at y, `px` pixels high; returns its width. Characters the font lacks are skipped.
  float Texto(float x, float y, std::string_view texto, float px, Color c);

  // The picture for the presenter: 0xAARRGGBB, straight alpha (MgsMenuLayer.argb).
  void Argb(std::vector<uint32_t>& out) const;

 private:
  void Mezclar(int x, int y, Color c, float cobertura);
  uint32_t ancho_, alto_;
  std::vector<uint8_t> px_;  // premultiplied RGBA8
};

// The console's font is loaded (Lienzo::Texto draws nothing without it).
bool FuenteLista();
// The width of a line of text at `px` pixels.
float AnchoTexto(std::string_view texto, float px);
// The font's line height for `px`.
float AltoLinea(float px);

}  // namespace mgs::painel
