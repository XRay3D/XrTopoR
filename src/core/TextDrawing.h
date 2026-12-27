#pragma once
// What a text is on the board, for the outputs (Gerber): its glyphs as areas in the style's font where the program
// has fonts (the GUI gives them, setTextGlyphs), else the strokes of a plain vector font of the core's own.
#include <functional>
#include <string_view>
#include <vector>

#include "core/Board.h"

namespace xr {

struct TextDrawing {
  std::vector<Polyline> areas;    // filled contours, the holes on cuts to them (fracture)
  std::vector<Polyline> strokes;  // lines of the pen `width`
  double width = 0;
};
TextDrawing drawText(const Board& b, const Text& t);

// A line's glyphs in its style's font as drawText has them (fractured areas, nm, Y down) from the line's left end at
// the top of its capitals.
using TextGlyphs = std::function<std::vector<Polyline>(const TextStyle&, std::string_view line)>;
void setTextGlyphs(TextGlyphs g);

// The strokes of a line in the core's font: a character half the height wide (as textLayout counts them without
// fonts), Latin and Cyrillic; one it has not is a box.
std::vector<Polyline> strokeGlyphs(std::string_view line, double height);

}  // namespace xr
