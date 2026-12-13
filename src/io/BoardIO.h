#pragma once
#include <expected>
#include <memory>
#include <string>

#include "core/Board.h"

namespace xr::io {

enum class Format { Unknown, Kicad, Dsn, Ses, Pcad, Fst };

template <class T>
using Result = std::expected<T, std::string>;  // error = human readable message
using BoardPtr = std::unique_ptr<Board>;

Format detectFormat(const std::string& path);
Result<std::string> readFile(const std::string& path);
Result<void> writeFile(const std::string& path, const std::string& data);

// Loads .kicad_pcb, .dsn, P-CAD ASCII .pcb or TopoR .fst.
Result<BoardPtr> loadBoard(const std::string& path);
// Saves by extension: .kicad_pcb, .dsn, .ses, .fst.
Result<void> saveBoard(const Board& b, const std::string& path);

// What a design's own format does not keep — TopoR's rules (when the design has its own), the signals, the
// design's settings, its display — in a file beside it, <file>.xrdesign: written with a KiCad, P-CAD or Specctra
// design (saveBoard), taken in as it is read (loadBoard). The file is a TopoR document of the whole board; only
// those parts of it are read back, the board itself is the design's file (edited elsewhere since, it stays so).
std::string designMetaPath(const std::string& path);
bool keepsDesignMeta(Format f);  // the formats that need it
std::string writeDesignMeta(const Board& b);
Result<void> applyDesignMeta(Board& b, const std::string& text, const std::string& path);

// Format-specific entry points
Result<BoardPtr> readKicad(const std::string& text, const std::string& path);
std::string writeKicad(const Board& b);
// JSON project file (net classes) matching a generated .kicad_pcb.
std::string writeKicadProject(const Board& b);
Result<BoardPtr> readDsn(const std::string& text, const std::string& path);
std::string writeDsn(const Board& b);
std::string writeSes(const Board& b);
// Applies routing (wires, vias) from a session file to the board. Replaces existing routing.
Result<void> applySes(Board& b, const std::string& text);
Result<BoardPtr> readPcad(const std::string& text, const std::string& path);
// Patches the P-CAD ASCII source of the board (placement, routing, vias).
Result<std::string> writePcad(const Board& b);
// TopoR PCB 1.2.0 XML (.fst); see io/topor/Fst.h.
Result<BoardPtr> readFst(const std::string& text, const std::string& path);
std::string writeFst(const Board& b);

// Builds closed outline contours from Edge-layer graphics.
void buildOutline(Board& b, LayerId edgeLayer);
// The outline from the drawings of the board's outline layer, after they changed.
void rebuildOutline(Board& b);

}  // namespace xr::io
