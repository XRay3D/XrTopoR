#pragma once
// TopoR PCB file format 1.2.0 (.fst): UTF-8 XML, coordinates in mm (or mil), Y axis up.
#include <string>

#include "io/BoardIO.h"

namespace xr::io {

Result<BoardPtr> readFst(const std::string& text, const std::string& path);
std::string writeFst(const Board& b);
// The board's file of what its own format does not keep (io/BoardIO.h: writeDesignMeta): a TopoR document whose
// header says whether the rules are the design's own (TopoR's, edited here) or made up from its net classes.
std::string writeFstMeta(const Board& b);
inline constexpr std::string_view kFstMetaRulesOn = "<XrTopoRDesign rules=\"on\"";

}  // namespace xr::io
