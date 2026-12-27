#pragma once
// KiCad's areas and the pen. Up to KiCad 5 the polygons of a pour are drawn with a pen of the area's least width, so the
// copper reaches half of it further; KiCad 6–8 say «(filled_areas_thickness no)» of those that are the copper itself,
// and take an area without the word for one of the old kind; from 9 on there is no other kind and no word.
#include "io/sexpr/SExpr.h"

namespace xr::io {

// Whether the format has the word: KiCad 5 refuses a file with it.
inline bool penKnown(int version) { return version == 0 || version >= 20211014; }

// Whether the polygons of the area are drawn with the pen, in a file of this version (0: it does not say).
inline bool penOf(const sexpr::Node& zone, int version) {
  if (version == 0 || version >= 20250210) return false;
  const sexpr::Node* word = zone.find("filled_areas_thickness");
  return !word || word->arg(0) != "no";
}

}  // namespace xr::io
