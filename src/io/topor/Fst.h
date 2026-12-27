#pragma once
// TopoR PCB file format 1.2.0 (.fst): UTF-8 XML, coordinates in mm (or mil), Y axis up.
#include <functional>
#include <string>
#include <string_view>

#include "io/xml/Xml.h"

#include "io/BoardIO.h"

namespace xr::io {

// The instruction after the document (<?xrtopor-cutouts …?>, skipped by every other program) with the cutouts of the
// pours the format has no place for: those that reach no area.
inline constexpr std::string_view kCutoutsMark = "xrtopor-cutouts";
// ... and what some of its areas of copper, by their place among them, are here: TopoR has only closed ones, so a
// stripe goes as its contour, and so do the drawings on a layer of copper, which it has nowhere else.
inline constexpr std::string_view kCoppersMark = "xrtopor-coppers";

Result<BoardPtr> readFst(const std::string& text, const std::string& path);
std::string writeFst(const Board& b);
// The board's file of what its own format does not keep (io/BoardIO.h: writeDesignMeta): a TopoR document whose
// header says whether the rules are the design's own (TopoR's, edited here) or made up from its net classes.
// `more`: the elements of the program's own at the end of the document.
std::string writeFstMeta(const Board& b, const std::function<void(xml::Writer&)>& more);

}  // namespace xr::io
