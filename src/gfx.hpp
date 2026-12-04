// Minimal immediate-mode OpenGL drawing helpers and a built-in 5x7 bitmap font.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace gfx {

// Colours are 0xRRGGBBAA.
constexpr uint32_t rgba(uint32_t rgb, uint8_t a = 255) { return (rgb << 8) | a; }
uint32_t withAlpha(uint32_t c, float alphaMul);

void init();  // call once with a current GL context
void setColor(uint32_t c);

void rect(float x, float y, float w, float h, uint32_t c);
void rectOutline(float x, float y, float w, float h, uint32_t c, float thickness = 1.0f);
void line(float x0, float y0, float x1, float y1, uint32_t c, float width = 1.0f);
void polyline(const std::vector<float>& xy, uint32_t c, float width = 1.0f);
void vgradient(float x, float y, float w, float h, uint32_t top, uint32_t bottom);

// Bitmap text; (x, y) is the top-left corner. Each glyph cell is 6x8 units of `scale` pixels.
// Returns the x coordinate after the last glyph.
float text(float x, float y, const std::string& s, uint32_t c, float scale);
inline float textWidth(const std::string& s, float scale) { return float(s.size()) * 6.0f * scale; }

// Word-wraps to at most `maxChars` per line.
std::vector<std::string> wrap(const std::string& s, size_t maxChars);

// Writes an RGB image (rows top to bottom) as an uncompressed PNG.
bool writePng(const std::string& path, int w, int h, const std::vector<uint8_t>& rgb);

}  // namespace gfx
