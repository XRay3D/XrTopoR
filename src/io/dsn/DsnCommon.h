#pragma once
// Helpers shared by the Specctra DSN reader/writer and the SES reader/writer.
#include <cctype>
#include <set>
#include <string>
#include <vector>

#include "core/Board.h"
#include "io/sexpr/SExpr.h"

namespace xr::io::dsn {

// Nanometres per DSN unit for a (unit X) / (resolution X n) declaration.
inline double unitNm(std::string u) {
  for (auto& c : u) c = char(std::tolower(static_cast<unsigned char>(c)));
  if (u == "inch") return 25'400'000.0;
  if (u == "mil") return 25'400.0;
  if (u == "cm") return 10'000'000.0;
  if (u == "mm") return 1'000'000.0;
  if (u == "um") return 1'000.0;
  return 1'000.0;
}

// Scale of coordinates in a section. Design files (DSN) write coordinates in (unit ..), by default
// the unit named in (resolution ..); session files (SES) write integers in resolution sub-units,
// e.g. (resolution um 10) -> 1 coordinate = 0.1 um.
inline double coordScale(const sexpr::Node& section, double fallback, bool subUnits = false) {
  if (const auto* u = section.find("unit")) return unitNm(u->arg(0));
  if (const auto* r = section.find("resolution"))
    return subUnits ? unitNm(r->arg(0)) / std::max(1.0, r->num(1, 1)) : unitNm(r->arg(0));
  return fallback;
}

// The components' names in the file, each of its own: the nets tell the pins by them.
inline std::vector<std::string> componentNames(const Board& b) {
  std::set<std::string> refs, given;
  for (const Component& c : b.components) refs.insert(c.ref);
  std::vector<std::string> out;
  for (const Component& c : b.components) {
    std::string name = c.ref;
    for (int k = 2; name.empty() || given.contains(name); ++k) {
      name = (c.ref.empty() ? "noname" : c.ref) + "_" + std::to_string(k);
      if (refs.contains(name)) name.clear();
    }
    given.insert(name);
    out.push_back(std::move(name));
  }
  return out;
}

// The image of each component in the file (DsnWriter.cpp), and its (place ...) at the coordinates given.
std::vector<std::string> imageNames(const Board& b);
sexpr::Node placeNode(const Component& c, const std::string& name, const std::string& x, const std::string& y);

// The name of a via's padstack: «Via_600:300_um», one between two inner layers as KiCad has them, «Via[0-1]_600:300_um».
inline std::string viaName(const Board& b, Coord dia, Coord drill, LayerMask layers) {
  std::string span;
  if (const LayerMask all = b.allCopperMask(), m = layers & all; m && m != all) {
    int from = b.copperCount(), to = -1;
    for (LayerId l : b.copperLayers())
      if ((m >> l) & 1) {
        from = std::min(from, b.layers[size_t(l)].copperIndex);
        to = std::max(to, b.layers[size_t(l)].copperIndex);
      }
    span = "[" + std::to_string(from) + "-" + std::to_string(to) + "]";
  }
  return "Via" + span + "_" + sexpr::fmtNum(double(dia) / 1000, 3) + ":" + sexpr::fmtNum(double(drill) / 1000, 3) + "_um";
}
// The copper layers a via's padstack has shapes on; all of them when it names none of the board's.
inline LayerMask viaLayers(const Board& b, const sexpr::Node* padstack) {
  LayerMask m = 0;
  if (padstack)
    for (auto* sh : padstack->findAll("shape"))
      if (sh->kids.size() > 1 && sh->kids[1].isList)
        if (const LayerId l = b.findLayer(sh->kids[1].arg(0)); l >= 0 && b.layers[size_t(l)].kind == LayerKind::Copper) m |= LayerMask(1) << l;
  return m ? m : b.allCopperMask();
}

// What the program's own names of keepouts begin with: a cutout of the board; a hole with no copper (of a component's
// image); a keepout of several figures or layers, told by several of one name.
inline constexpr std::string_view kCutout = "xr_cutout_", kHole = "xr_hole_", kKeepout = "xr_keepout_";

}  // namespace xr::io::dsn
