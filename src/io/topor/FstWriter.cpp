// TopoR PCB 1.2.0 (.fst) writer: emits every section TopoR needs to open the design (header,
// layer stack, local library, outline, placement, netlist, rules, routing). Coordinates are
// written in mm with the Y axis up; footprints are described in the top-side frame.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <iterator>
#include <map>
#include <set>
#include <tuple>
#include <utility>

#include "core/Padstack.h"
#include "core/Runs.h"
#include "core/Teardrops.h"
#include "core/ZoneFill.h"
#include "io/topor/Fst.h"
#include "io/xml/Xml.h"

namespace xr::io {

namespace {

std::string num(double v, int decimals = 4) {
  if (std::abs(v) < 0.5 * std::pow(10.0, -decimals)) return "0";
  std::string s = std::format("{:.{}f}", v, decimals);
  if (s.find('.') != std::string::npos) {
    while (s.back() == '0') s.pop_back();
    if (s.back() == '.') s.pop_back();
  }
  return s;
}
std::string mm(double nm) { return num(nm / kNmPerMm); }
std::string deg(double a) {
  a = std::fmod(a + 720.0, 360.0);
  return num(a, 3);
}
std::string onOff(bool v) { return v ? "on" : "off"; }

// A distinct padstack: pad geometry plus the copper pattern seen from the component side.
struct PadKey {
  PadShapeKind kind;
  Coord w, h, drill, drillH;
  int rr;  // rratio in 1/1000
  bool plated, through, mirrorPoly;
  std::vector<std::pair<Coord, Coord>> poly;
  auto operator<=>(const PadKey&) const = default;
};

struct FpPadRec {
  std::string number, padstack;
  Vec2 org;  // footprint frame (mm, Y up)
  double angle = 0;
  bool flipped = false, mounting = false;
};

struct FpKey {
  std::string name;
  std::vector<std::tuple<std::string, std::string, long long, long long, int, int>> pads;
  std::vector<std::pair<std::string, std::vector<long long>>> graphics;  // the layer, and all there is of the figure
  auto operator<=>(const FpKey&) const = default;
};

struct Writer {
  const Board& b;
  xml::Writer x{"\t", "\r\n"};
  std::vector<std::string> layerName;  // per board layer: TopoR layer name ("" = not exported)
  std::map<PadKey, std::string> padstacks;
  std::vector<std::string> padPadstack;  // per board pad
  // The types of vias as they are written: those of the rules, then those only the vias and the classes know.
  struct ViaStack {
    std::string name;
    Coord diameter = 0, drill = 0;
    LayerMask layers = 0;          // the copper layers it goes through
    const ViaType* type = nullptr;  // of the rules
  };
  std::vector<ViaStack> viastacks;
  std::map<FpKey, std::string> footprints;
  std::vector<std::string> compFootprint;  // per component
  std::vector<std::string> compPart;       // per component: its schematic component
  std::vector<std::string> compName;       // per component: its designator, one of its own (the format's names are)
  std::set<std::string> fpNames;
  std::string defaultVia;

  bool meta = false;  // the file of a design of another format beside it
  std::function<void(xml::Writer&)> more;  // ... its own elements at the end
  explicit Writer(const Board& board, bool designMeta = false, std::function<void(xml::Writer&)> extra = {})
      : b(board), meta(designMeta), more(std::move(extra)) {}

  // --- helpers ---
  Vec2 toFst(Vec2 p) const { return {p.x / kNmPerMm, -p.y / kNmPerMm}; }
  Vec2 toFst(Point p) const { return toFst(p.v()); }

  void xy(std::string_view tag, Vec2 p) { x.empty(tag, {{"x", num(p.x)}, {"y", num(p.y)}}); }

  std::string netName(int net) const { return net >= 0 && net < int(b.nets.size()) ? b.nets[net].name : ""; }

  // Footprint-frame (top side, Y up, mm) point of a component-relative board vector.
  Vec2 localToFst(Vec2 local, bool bottom) const {
    Vec2 p = toFst(local);
    if (bottom) p.x = -p.x;
    return p;
  }
  // Board point -> footprint frame of component c.
  Vec2 absToFp(Vec2 abs, const Component& c) const {
    return localToFst(rotateBoard(abs - c.pos.v(), -c.angle), c.side == Side::Bottom);
  }

  // --- layers ---
  void assignLayerNames() {
    layerName.assign(b.layers.size(), "");
    std::set<std::string> used;
    auto unique = [&](std::string n) {
      std::string r = n;
      for (int k = 2; used.count(r); ++k) r = n + "_" + std::to_string(k);
      used.insert(r);
      return r;
    };
    for (size_t i = 0; i < b.layers.size(); ++i) {
      const Layer& l = b.layers[i];
      if (l.kind == LayerKind::Edge || l.kind == LayerKind::Courtyard) continue;
      layerName[i] = unique(l.name.empty() ? "Layer" + std::to_string(i) : l.name);
    }
  }

  static const char* layerType(LayerKind k, bool plane = false) {
    switch (k) {
      case LayerKind::Copper: return plane ? "Plane" : "Signal";
      case LayerKind::Silk: return "Silk";
      case LayerKind::Mask: return "Mask";
      case LayerKind::Paste: return "Paste";
      case LayerKind::Fab: return "Assy";
      default: return "Mechanical";
    }
  }

  void writeLayers() {
    x.open("Layers", {{"version", "1.1"}});
    x.open("StackUpLayers");
    auto emit = [&](LayerId i) {
      const Layer& l = b.layers[i];
      if (l.kind == LayerKind::Fab && l.placement) x.empty("Layer", {{"name", layerName[i]}, {"type", "Assy"}, {"compsOutline", "on"}});
      else if (l.kind == LayerKind::Fab) x.empty("Layer", {{"name", layerName[i]}, {"type", "Assy"}});
      else if (l.kind != LayerKind::Copper && l.placement)
        x.empty("Layer", {{"name", layerName[i]}, {"type", layerType(l.kind)}, {"compsOutline", "on"}, {"thickness", mm(l.thickness)}});
      else x.empty("Layer", {{"name", layerName[i]}, {"type", layerType(l.kind, l.plane)}, {"thickness", mm(l.thickness)}});
    };
    // Top-side layers outside-in, copper top to bottom, bottom-side layers inside-out.
    const LayerKind order[] = {LayerKind::Paste, LayerKind::Mask, LayerKind::Silk, LayerKind::Fab, LayerKind::Other};
    for (LayerKind k : order)
      for (size_t i = 0; i < b.layers.size(); ++i)
        if (!layerName[i].empty() && b.layers[i].kind == k && b.layers[i].side == Side::Top) emit(LayerId(i));
    for (LayerId c : b.copperLayers()) emit(c);
    for (auto it = std::rbegin(order); it != std::rend(order); ++it)
      for (size_t i = 0; i < b.layers.size(); ++i)
        if (!layerName[i].empty() && b.layers[i].kind == *it && b.layers[i].side == Side::Bottom) emit(LayerId(i));
    x.close();
    // Those of no side are outside the stack.
    bool any = false;
    for (size_t i = 0; i < b.layers.size(); ++i) {
      const Layer& l = b.layers[i];
      if (layerName[i].empty() || l.kind == LayerKind::Copper || l.side != Side::None) continue;
      if (!any) x.open("UnStackLayers");
      any = true;
      x.empty("Layer", {{"name", layerName[i]}, {"type", l.kind == LayerKind::Other ? "Doc" : layerType(l.kind)}});
    }
    if (any) x.close();
    x.close();
  }

  // Name of the top-side counterpart of a layer (footprints are described on the top side).
  std::string footprintLayer(LayerId l, bool bottom) const {
    if (l < 0 || l >= int(b.layers.size()) || layerName[l].empty()) return "";
    if (!bottom || b.layers[l].side == Side::None) return layerName[l];
    Side want = b.layers[l].side == Side::Top ? Side::Bottom : Side::Top;
    for (size_t k = 0; k < b.layers.size(); ++k)
      if (b.layers[k].kind == b.layers[l].kind && b.layers[k].side == want && !layerName[k].empty()) return layerName[k];
    return "";
  }

  // --- library ---
  PadKey keyOf(const Pad& p, bool mirror) const {
    PadKey k;
    k.kind = p.shape.kind;
    k.w = p.shape.w;
    k.h = p.shape.h;
    k.drill = p.drill;
    k.drillH = p.drillH;
    k.rr = int(std::lround(p.shape.rratio * 1000));
    k.plated = p.plated;
    k.through = p.drill > 0;
    k.mirrorPoly = mirror && p.shape.kind == PadShapeKind::Polygon;
    if (p.shape.kind == PadShapeKind::Polygon)
      for (auto& v : p.shape.poly) k.poly.emplace_back(Coord(std::llround(v.x)), Coord(std::llround(v.y)));
    return k;
  }

  std::string padstackName(const PadKey& k) {
    std::string n;
    switch (k.kind) {
      case PadShapeKind::Circle: n = "C" + mm(k.w); break;
      case PadShapeKind::Oval: n = "O" + mm(k.w) + "x" + mm(k.h); break;
      case PadShapeKind::Rect: n = "R" + mm(k.w) + "x" + mm(k.h); break;
      case PadShapeKind::RoundRect: n = "RR" + mm(k.w) + "x" + mm(k.h); break;
      case PadShapeKind::Polygon: n = "P" + mm(k.w) + "x" + mm(k.h); break;
    }
    if (k.through) n += "_D" + mm(k.drill);
    else n += "_SMD";
    std::string r = n;
    for (int i = 2;; ++i) {
      bool taken = false;
      for (auto& [kk, nn] : padstacks)
        if (nn == r) { taken = true; break; }
      for (auto& s : b.padstacks)
        if (s.name == r) taken = true;
      if (!taken) return r;
      r = n + "_" + std::to_string(i);
    }
  }

  void collectPadstacks() {
    padPadstack.resize(b.pads.size());
    for (size_t i = 0; i < b.pads.size(); ++i) {
      const Pad& p = b.pads[i];
      if (p.padstack >= 0 && size_t(p.padstack) < b.padstacks.size()) {
        padPadstack[i] = b.padstacks[size_t(p.padstack)].name;
        continue;
      }
      bool bottom = p.component >= 0 && b.components[p.component].side == Side::Bottom;
      PadKey k = keyOf(p, bottom);
      auto it = padstacks.find(k);
      if (it == padstacks.end()) it = padstacks.emplace(k, padstackName(k)).first;
      padPadstack[i] = it->second;
    }
  }

  void writePadShape(const PadKey& k, bool viaPad) {
    auto layerRefs = [&] {
      if (k.through || viaPad) {
        x.empty("LayerTypeRef", {{"type", "Signal"}});
      } else {
        x.empty("LayerRef", {{"name", layerName[b.topCopper()]}});
      }
    };
    switch (k.kind) {
      case PadShapeKind::Circle:
        x.open("PadCircle", {{"diameter", mm(k.w)}});
        layerRefs();
        x.close();
        break;
      case PadShapeKind::Oval: {
        Coord d = std::min(k.w, k.h);
        x.open("PadOval", {{"diameter", mm(d)}});
        layerRefs();
        x.empty("Stretch", {{"x", mm(k.w - d)}, {"y", mm(k.h - d)}});
        x.close();
        break;
      }
      case PadShapeKind::Rect:
        x.open("PadRect", {{"width", mm(k.w)}, {"height", mm(k.h)}});
        layerRefs();
        x.close();
        break;
      case PadShapeKind::RoundRect: {
        double radius = k.rr / 1000.0 * std::min(k.w, k.h);
        x.open("PadRect", {{"width", mm(k.w)}, {"height", mm(k.h)}, {"handling", "Rounding"},
                           {"handlingValue", mm(radius)}});
        layerRefs();
        x.close();
        break;
      }
      case PadShapeKind::Polygon:
        x.open("PadPoly");
        layerRefs();
        for (auto& [px, py] : k.poly) {
          Vec2 v = toFst(Vec2{double(px), double(py)});
          if (k.mirrorPoly) v.x = -v.x;
          xy("Dot", v);
        }
        x.close();
        break;
    }
  }

  // The layer reference of a stack's detail: its class, or its layer by the name written.
  void detailLayerRef(const PadDetail& d) {
    if (d.layer.empty()) {
      x.empty("LayerTypeRef", {{"type", d.layerClass.empty() ? std::string("Signal") : d.layerClass}});
      return;
    }
    LayerId l = detailLayer(b, d.layer, false);
    x.empty("LayerRef", {{"name", l >= 0 && !layerName[l].empty() ? layerName[l] : d.layer}});
  }

  void writeDetailShape(const PadDetail& d) {
    auto shift = [&] {
      if (d.shift.len() > 0.5) xy("Shift", toFst(d.shift));
    };
    switch (d.form) {
      case PadDetail::Form::Circle:
        x.open("PadCircle", {{"diameter", mm(double(d.w))}});
        detailLayerRef(d);
        shift();
        x.close();
        break;
      case PadDetail::Form::Oval:
        x.open("PadOval", {{"diameter", mm(double(d.w))}});
        detailLayerRef(d);
        xy("Stretch", toFst(d.stretch));
        shift();
        x.close();
        break;
      case PadDetail::Form::Rect: {
        std::vector<std::pair<std::string, std::string>> at{{"width", mm(double(d.w))}, {"height", mm(double(d.h))}};
        if (d.handling != CornerHandling::None) {
          at.push_back({"handling", d.handling == CornerHandling::Rounding ? "Rounding" : "Chamfer"});
          at.push_back({"handlingValue", mm(double(d.handlingValue))});
          if (d.custom) {
            at.push_back({"custom", "on"});
            at.push_back({"cornerLB", onOff(d.corners & kCornerLB)});
            at.push_back({"cornerRB", onOff(d.corners & kCornerRB)});
            at.push_back({"cornerRT", onOff(d.corners & kCornerRT)});
            at.push_back({"cornerLT", onOff(d.corners & kCornerLT)});
          }
        }
        x.openList("PadRect", at);
        detailLayerRef(d);
        shift();
        x.close();
        break;
      }
      case PadDetail::Form::Polygon:
        x.open("PadPoly");
        detailLayerRef(d);
        for (auto& v : d.poly) xy("Dot", toFst(v));
        x.close();
        break;
    }
  }

  void writeStack(const Padstack& ps) {
    std::vector<std::pair<std::string, std::string>> at{{"name", ps.name}};
    if (ps.type == PadstackType::SMD) at.push_back({"type", "SMD"});
    else if (ps.type == PadstackType::MountHole) at.push_back({"type", "MountingHole"});
    if (ps.type != PadstackType::SMD) at.push_back({"holeDiameter", mm(double(ps.drill))});
    at.push_back({"metallized", onOff(ps.plated)});
    if (ps.connect != PadConnect::Unset)
      at.push_back({"connectToCopper", ps.connect == PadConnect::None ? "NoneConnect"
                                       : ps.connect == PadConnect::Direct ? "Direct" : "Thermal"});
    x.openList("Padstack", at);
    x.empty("Thermal", {{"spokeNum", std::to_string(ps.thermal.spokes)}, {"minSpokeNum", std::to_string(ps.thermal.minSpokes)},
                        {"angle", num(ps.thermal.angle, 3)}, {"spokeWidth", mm(double(ps.thermal.spokeWidth))},
                        {"backoff", mm(double(ps.thermal.backoff))}});
    x.open("Pads");
    for (auto& d : ps.details) writeDetailShape(d);
    x.close();
    x.close();
  }

  void writePadstacks() {
    x.open("Padstacks");
    for (auto& ps : b.padstacks) writeStack(ps);
    for (auto& [k, name] : padstacks) {
      if (k.through)
        x.open("Padstack", {{"name", name}, {"holeDiameter", mm(k.drill)}, {"metallized", onOff(k.plated)}});
      else
        x.open("Padstack", {{"name", name}, {"type", "SMD"}, {"metallized", "on"}});
      // TopoR's importer wants the thermal spokes before the pads of every padstack, SMD ones too.
      x.empty("Thermal", {{"spokeNum", "4"}, {"minSpokeNum", "4"}, {"angle", "45"}, {"spokeWidth", "0.381"}, {"backoff", "0.381"}});
      x.open("Pads");
      writePadShape(k, false);
      if (k.through) {
        // Plane layers get a round pad of the outer size.
        x.open("PadCircle", {{"diameter", mm(std::max(k.w, k.h))}});
        x.empty("LayerTypeRef", {{"type", "Plane"}});
        x.close();
      }
      x.close();
      x.close();
    }
    x.close();
  }

  LayerMask copperOf(LayerMask layers) const {
    const LayerMask all = b.allCopperMask(), own = layers & all;
    return own ? own : all;
  }
  LayerMask copperOf(const ViaType& t) const {
    const LayerId from = t.from.empty() ? -1 : b.findLayer(t.from), to = t.to.empty() ? -1 : b.findLayer(t.to);
    LayerMask m = 0;
    if (from >= 0 && to >= 0 && b.layers[size_t(from)].kind == LayerKind::Copper && b.layers[size_t(to)].kind == LayerKind::Copper) {
      const auto [lo, hi] = std::minmax({b.layers[size_t(from)].copperIndex, b.layers[size_t(to)].copperIndex});
      for (int k = lo; k <= hi; ++k) m |= LayerMask(1) << b.copperByIndex(k);
    }
    return copperOf(m);
  }

  // The type of a via of that size through those layers.
  std::string viastackName(Coord d, Coord drill, LayerMask layers) {
    layers = copperOf(layers);
    for (const ViaStack& s : viastacks)
      if (s.diameter == d && s.drill == drill && s.layers == layers) return s.name;
    std::string base = "Via" + mm(double(d)) + "_" + mm(double(drill));
    if (layers != b.allCopperMask()) {
      const auto [from, to] = span(layers);
      base += "_" + layerName[size_t(from)] + "-" + layerName[size_t(to)];
    }
    return addStack({base, d, drill, layers, nullptr});
  }
  // The type a net class routes with: any of its size.
  std::string classVia(const NetClass& nc) {
    for (const ViaStack& s : viastacks)
      if (s.diameter == nc.viaDiameter && s.drill == nc.viaDrill) return s.name;
    return viastackName(nc.viaDiameter, nc.viaDrill, 0);
  }
  std::string addStack(ViaStack s) {
    const std::string base = s.name;
    for (int k = 2; r::contains(viastacks, s.name, &ViaStack::name); ++k) s.name = base + "_" + std::to_string(k);
    viastacks.push_back(std::move(s));
    return viastacks.back().name;
  }
  // The outer copper layers of a mask.
  std::pair<LayerId, LayerId> span(LayerMask layers) const {
    LayerId from = -1, to = -1;
    for (LayerId l : b.copperLayers())
      if ((layers >> l) & 1) {
        if (from < 0) from = l;
        to = l;
      }
    return {from, to};
  }

  void collectViastacks() {
    rules_ = b.rules ? *b.rules : rulesFromBoard(b);
    // Via types keep their names (TopoR's «(Default)» and the like).
    for (auto& t : rules_.viaTypes) addStack({t.name, t.diameter, t.drill, copperOf(t), &t});
    defaultVia = classVia(b.netClasses[0]);
    for (auto& nc : b.netClasses) classVia(nc);
    for (auto& v : b.vias) viastackName(v.diameter, v.drill, v.layers);
  }

  void writeViastacks() {
    x.open("Viastacks");
    for (const ViaStack& k : viastacks) {
      // The type of the rules with its layer range and its pads layer by layer.
      const ViaType* t = k.type;
      if (t && t->viaOnPin) x.open("Viastack", {{"name", k.name}, {"holeDiameter", mm(k.drill)}, {"viaOnPin", "on"}});
      else x.open("Viastack", {{"name", k.name}, {"holeDiameter", mm(k.drill)}});
      x.open("LayerRange");
      const auto [from, to] = span(k.layers);
      if (from >= 0 && (k.layers != b.allCopperMask() || (t && !t->from.empty() && !t->to.empty()))) {
        x.empty("LayerRef", {{"name", layerName[size_t(from)]}});
        x.empty("LayerRef", {{"name", layerName[size_t(to)]}});
      } else {
        x.empty("AllLayers");
      }
      x.close();
      x.open("ViaPads");
      auto circle = [&](Coord d, const ViaPadSize& p) {
        x.open("PadCircle", {{"diameter", mm(double(d))}});
        if (!p.layer.empty()) {
          LayerId l = b.findLayer(p.layer);
          x.empty("LayerRef", {{"name", l >= 0 && !layerName[l].empty() ? layerName[l] : p.layer}});
        } else {
          x.empty("LayerTypeRef", {{"type", p.layerClass.empty() ? std::string("Signal") : p.layerClass}});
        }
        x.close();
      };
      // The signal pad is the type's diameter.
      circle(k.diameter, {"Signal", "", k.diameter});
      if (t)
        for (auto& p : t->pads)
          if (!(p.layer.empty() && p.layerClass == "Signal")) circle(p.diameter, p);
      x.close();
      x.close();
    }
    x.close();
  }

  // Footprint description of a component in the top-side frame.
  struct FpDesc {
    std::vector<FpPadRec> pads;
    std::vector<std::pair<std::string, Graphic>> graphics;  // layer name + footprint-frame graphic (mm, Y up)
  };

  FpDesc describe(const Component& c) const {
    FpDesc d;
    bool bottom = c.side == Side::Bottom;
    for (int pi : c.pads) {
      const Pad& p = b.pads[pi];
      FpPadRec r;
      r.number = p.number;
      r.padstack = padPadstack[pi];
      // The footprint gives the stack's anchor point, the pad's centre less its detail's shift.
      Vec2 local = p.localPos.v();
      if (p.padstack >= 0 && size_t(p.padstack) < b.padstacks.size())
        if (auto* pd = primaryDetail(b, b.padstacks[size_t(p.padstack)], p.bottomSide); pd && pd->shift.len() > 0.5)
          local = local - rotateBoard(detailOffset(*pd, p.mirror, p.angle), -c.angle);
      r.org = localToFst(local, bottom);
      r.angle = std::fmod(std::fmod(bottom ? -p.localAngle : p.localAngle, 360.0) + 360.0, 360.0);
      if (std::abs(r.angle - 360) < 5e-4) r.angle = 0;
      // A pad turned over to the side opposite to the component's: its stack's layers are mirrored.
      if (p.drill <= 0) {
        LayerId own = bottom ? b.bottomCopper() : b.topCopper();
        r.flipped = !p.onLayer(own) && b.copperCount() > 1;
      } else if (p.padstack >= 0) {
        r.flipped = p.bottomSide != bottom;
      }
      r.mounting = p.mounting;
      d.pads.push_back(r);
    }
    for (auto& g : c.graphics) {
      std::string layer = footprintLayer(g.layer, bottom);
      if (layer.empty()) continue;
      Graphic l = g;
      l.a = absToFp(g.a, c);
      l.b = absToFp(g.b, c);
      l.m = absToFp(g.m, c);
      if (g.kind == GraphicKind::Circle) l.b = l.a + Vec2{(g.b - g.a).len() / kNmPerMm, 0};
      for (auto& v : l.pts) v = absToFp(v, c);
      if (bottom) l.mirrorArcs();
      l.width = g.width;
      d.graphics.emplace_back(layer, std::move(l));
    }
    return d;
  }

  static FpKey keyOf(const std::string& name, const FpDesc& d) {
    FpKey k;
    k.name = name;
    auto q = [](double v) { return std::llround(v * 10000); };  // 0.1 um
    for (auto& p : d.pads)
      k.pads.emplace_back(p.number, p.padstack, q(p.org.x), q(p.org.y), int(std::lround(p.angle * 1000)), p.flipped + 2 * p.mounting);
    for (auto& [layer, g] : d.graphics)
    {
      std::vector<long long> all{int(g.kind), g.filled, g.width};
      const bool poly = g.kind == GraphicKind::Poly, arc = g.kind == GraphicKind::Arc;
      auto point = [&](Vec2 v) { all.insert(all.end(), {q(v.x), q(v.y)}); };
      if (!poly) point(g.a), point(g.b);
      if (arc) point(g.m);
      for (size_t i = 0; poly && i < g.pts.size(); ++i) {
        point(g.pts[i]);
        all.push_back(std::llround(g.arcOf(i) * 1000));
      }
      k.graphics.emplace_back(layer, std::move(all));
    }
    return k;
  }

  // A pad on its own (TopoR's FreePad, and a mounting hole of the board): a component of no part, its pad's stack for a footprint.
  bool freePad(size_t i) const {
    const Component& c = b.components[i];
    if (!c.part.empty() || !c.value.empty() || !c.attrs.empty() || !c.graphics.empty() || c.pads.size() != 1) return false;
    const FpDesc d = describe(c);
    return b.pads[size_t(c.pads[0])].padstack >= 0 && d.pads[0].padstack == c.footprint && d.pads[0].org.len() < 5e-5 &&
           d.pads[0].angle == 0 && !d.pads[0].flipped;
  }

  void collectFootprints() {
    const size_t n = b.components.size();
    compFootprint.resize(n);
    compPart.resize(n);
    compName.resize(n);
    free_.resize(n);
    for (size_t i = 0; i < n; ++i) free_[i] = freePad(i);
    // Names of their own: the nets tell the pins by them. A second component of the same designator, or of none, is
    // given one.
    std::set<std::string> names;
    for (const Component& c : b.components) names.insert(c.ref);
    std::set<std::string> given;
    for (size_t i = 0; i < n; ++i) {
      if (free_[i]) continue;
      const std::string& ref = b.components[i].ref;
      std::string name = ref;
      if (name.empty() || given.contains(name)) {
        const std::string base = name.empty() ? "noname" : name;
        name = base + (ref.empty() ? "" : "_2");
        for (int k = ref.empty() ? 1 : 3; name.empty() || names.contains(name) || given.contains(name); ++k) name = base + "_" + std::to_string(k);
      }
      given.insert(name);
      compName[i] = std::move(name);
    }
    for (size_t i = 0; i < n; ++i) {
      if (free_[i]) continue;
      const Component& c = b.components[i];
      std::string base = c.footprint.empty() ? "FP_" + compName[i] : c.footprint;
      FpKey k = keyOf(base, describe(c));
      auto it = footprints.find(k);
      if (it == footprints.end()) {
        std::string name = base;
        for (int k = 2; fpNames.count(name); ++k) name = base + "_" + std::to_string(k);
        fpNames.insert(name);
        it = footprints.emplace(std::move(k), name).first;
      }
      compFootprint[i] = it->second;
    }
    // The schematic components: by the name the file had (else the footprint's: one per footprint) and the pins,
    // their names and equivalence. The first of a name has it as it is, the others with a number.
    using Signature = std::vector<std::tuple<std::string, std::string, int, int, int>>;
    std::map<std::pair<std::string, Signature>, std::string> partOf;
    std::set<std::string> partNames;
    for (size_t i = 0; i < n; ++i) {
      if (free_[i]) continue;
      const Component& c = b.components[i];
      Signature sig;
      for (int pi : c.pads) {
        const Pad& p = b.pads[size_t(pi)];
        sig.emplace_back(p.designator(), p.symbolName(), p.pinEqual, p.gate, p.gateEqual);
      }
      const std::string base = c.part.empty() ? compFootprint[i] : c.part;
      auto [it, fresh] = partOf.try_emplace({base, std::move(sig)});
      if (fresh) {
        std::string name = base;
        for (int k = 2; partNames.count(name) || (name != base && fpNames.count(name)); ++k) name = base + "_" + std::to_string(k);
        partNames.insert(name);
        it->second = name;
      }
      compPart[i] = it->second;
    }
  }
  std::vector<char> free_;  // per component: a pad on its own

  // The name a contact goes by in the file: the pin's, a nameless one its number (as they are read).
  std::string pinName(const Component& c, size_t k) const {
    const std::string& d = b.pads[size_t(c.pads[k])].designator();
    return d.empty() ? std::to_string(k + 1) : d;
  }

  void writeFigure(const Graphic& g) {
    switch (g.kind) {
      case GraphicKind::Line:
        x.open("Line");
        xy("Dot", g.a);
        xy("Dot", g.b);
        x.close();
        break;
      case GraphicKind::Arc: {
        auto arc = ArcGeom::fromThreePoints(g.a, g.m, g.b);
        if (!arc.valid) {
          x.open("Line");
          xy("Dot", g.a);
          xy("Dot", g.b);
          x.close();
          break;
        }
        x.open(arc.sweep >= 0 ? "ArcCCW" : "ArcCW");
        xy("Center", arc.center);
        xy("Start", g.a);
        xy("End", g.b);
        x.close();
        break;
      }
      case GraphicKind::Circle:
        x.open(g.filled ? "FilledCircle" : "Circle", {{"diameter", num(2 * (g.b - g.a).len())}});
        xy("Center", g.a);
        x.close();
        break;
      case GraphicKind::Rect: {
        Vec2 lt{std::min(g.a.x, g.b.x), std::max(g.a.y, g.b.y)}, rb{std::max(g.a.x, g.b.x), std::min(g.a.y, g.b.y)};
        x.open(g.filled ? "FilledRect" : "Rect");
        xy("Dot", lt);
        xy("Dot", rb);
        x.close();
        break;
      }
      case GraphicKind::Poly:
        if (g.pts.size() < 3 && !g.hasArcs()) {
          x.open("Line");
          xy("Dot", g.pts.empty() ? Vec2{} : g.pts.front());
          xy("Dot", g.pts.empty() ? Vec2{} : g.pts.back());
          x.close();
        } else if (g.hasArcs()) {
          // Arcs on the sides: a contour of lines and arcs by angle (fst frame, Y up: the angle as it is).
          x.open(g.filled ? "FilledContour" : "Contour");
          xy("Start", g.pts.front());
          for (size_t i = 0; i < g.pts.size(); ++i) {
            double deg = g.arcOf(i);
            if (deg != 0) x.open("SegmentArcByAngle", {{"angle", num(deg)}});
            else x.open("SegmentLine");
            xy("End", g.pts[(i + 1) % g.pts.size()]);
            x.close();
          }
          x.close();
        } else if (g.filled) {
          x.open("Polygon");
          for (auto& v : g.pts) xy("Dot", v);
          x.close();
        } else {
          x.open("Contour");  // (a Polyline is lines)
          xy("Start", g.pts.front());
          for (size_t i = 1; i <= g.pts.size(); ++i) {
            x.open("SegmentLine");
            xy("End", g.pts[i % g.pts.size()]);
            x.close();
          }
          x.close();
        }
        break;
    }
  }

  void writeDetail(const std::string& layer, const Graphic& g) {
    x.open("Detail", {{"lineWidth", mm(double(g.width))}});
    x.empty("LayerRef", {{"name", layer}});
    writeFigure(g);
    x.close();
  }
  // A footprint's drawing. TopoR's importer takes no contours here («Синтаксическая ошибка»): one that is not filled
  // is a Line back to its start, its arcs apart from it, a filled one a Polygon with its arcs in chords.
  void writeFootprintDetail(const std::string& layer, const Graphic& g) {
    if (g.kind != GraphicKind::Poly || (g.pts.size() < 3 && !g.hasArcs()) || (g.filled && !g.hasArcs())) return writeDetail(layer, g);
    Graphic one = g, down = g;
    one.arcs.clear();
    down.mirrorArcs();  // (the angles are Y up, the board's frame is Y down)
    if (g.filled) {
      one.pts = down.path(0.002);  // (mm)
      return writeDetail(layer, one);
    }
    if (!g.hasArcs()) {
      x.open("Detail", {{"lineWidth", mm(double(g.width))}});
      x.empty("LayerRef", {{"name", layer}});
      x.open("Line");
      for (size_t i = 0; i <= g.pts.size(); ++i) xy("Dot", g.pts[i % g.pts.size()]);
      x.close();
      x.close();
      return;
    }
    for (size_t i = 0; i < g.pts.size(); ++i) {
      one.pts.clear();
      one.a = g.pts[i];
      one.b = g.pts[(i + 1) % g.pts.size()];
      const double deg = down.arcOf(i);
      one.kind = deg != 0 ? GraphicKind::Arc : GraphicKind::Line;
      if (deg != 0) one.m = arcMiddle(one.a, one.b, deg);
      writeDetail(layer, one);
    }
  }

  void writeFootprints() {
    // One representative component per footprint.
    std::map<std::string, int> rep;
    for (size_t i = 0; i < b.components.size(); ++i)
      if (!free_[i]) rep.emplace(compFootprint[i], int(i));
    x.open("Footprints");
    for (auto& [name, ci] : rep) {
      FpDesc d = describe(b.components[ci]);
      x.open("Footprint", {{"name", name}});
      x.open("Pads");
      for (size_t i = 0; i < d.pads.size(); ++i) {
        auto& p = d.pads[i];
        if (p.mounting) continue;
        std::string n = std::to_string(i + 1);
        if (p.flipped)
          x.open("Pad", {{"padNum", n}, {"name", p.number}, {"angle", deg(p.angle)}, {"flipped", "on"}});
        else if (std::abs(std::fmod(p.angle + 720.0, 360.0)) > 1e-6)
          x.open("Pad", {{"padNum", n}, {"name", p.number}, {"angle", deg(p.angle)}});
        else
          x.open("Pad", {{"padNum", n}, {"name", p.number}});
        x.empty("PadstackRef", {{"name", p.padstack}});
        xy("Org", p.org);
        x.close();
      }
      x.close();
      if (r::contains(d.pads, true, &FpPadRec::mounting)) {
        x.open("Mntholes");
        for (size_t i = 0; i < d.pads.size(); ++i) {
          if (!d.pads[i].mounting) continue;
          x.open("Mnthole", {{"id", holeId(i)}});
          x.empty("PadstackRef", {{"name", d.pads[i].padstack}});
          xy("Org", d.pads[i].org);
          x.close();
        }
        x.close();
      }
      if (!d.graphics.empty()) {
        x.open("Details");
        for (auto& [layer, g] : d.graphics) writeFootprintDetail(layer, g);
        x.close();
      }
      x.close();
    }
    x.close();
    // Schematic components and packages: one per footprint and equivalence of its pins, pins named after the pads.
    std::map<std::string, int> parts;
    std::map<std::pair<std::string, std::string>, int> packages;
    for (size_t i = 0; i < b.components.size(); ++i) {
      if (free_[i]) continue;
      parts.emplace(compPart[i], int(i));
      packages.emplace(std::pair(compPart[i], compFootprint[i]), int(i));
    }
    x.open("Components");
    for (auto& [name, ci] : parts) {
      x.open("Component", {{"name", name}});
      x.open("Pins");
      const Component& c = b.components[ci];
      for (size_t i = 0; i < c.pads.size(); ++i) {
        std::string n = std::to_string(i + 1);
        const Pad& p = b.pads[c.pads[i]];
        if (p.mounting) continue;
        x.empty("Pin", {{"pinNum", n}, {"name", pinName(c, i)}, {"pinSymName", p.symbolName()}, {"pinEqual", std::to_string(p.pinEqual)},
                        {"gate", std::to_string(p.gate)}, {"gateEqual", std::to_string(p.gateEqual)}});
      }
      x.close();
      x.close();
    }
    x.close();
    x.open("Packages");
    for (auto& [name, ci] : packages) {
      x.open("Package");
      x.empty("ComponentRef", {{"name", name.first}});
      x.empty("FootprintRef", {{"name", name.second}});
      for (size_t i = 0; i < b.components[ci].pads.size(); ++i) {
        if (b.pads[size_t(b.components[size_t(ci)].pads[i])].mounting) continue;
        std::string n = std::to_string(i + 1);
        x.empty("Pinpack", {{"pinNum", n}, {"padNum", n}});
      }
      x.close();
    }
    x.close();
  }

  static std::string holeId(size_t i) { return "hole_" + std::to_string(i + 1); }

  // --- constructive ---
  void writeContour(const std::vector<Vec2>& loop) {
    x.open("Shape", {{"lineWidth", "0.1"}});
    x.open("Polyline");
    xy("Start", toFst(loop.front()));
    for (size_t i = 1; i <= loop.size(); ++i) {
      x.open("SegmentLine");
      xy("End", toFst(loop[i % loop.size()]));
      x.close();
    }
    x.close();
    x.close();
  }

  void writeConstructive() {
    x.open("Constructive", {{"version", "1.2"}});
    x.open("BoardOutline");
    // The outline's drawings as they are (rectangles, arcs, lines; TopoR's Shapes), those of its holes as its
    // voids; without drawings, the loops.
    std::vector<const Graphic*> contour, voids;
    auto onLoop = [](Vec2 p, const std::vector<Vec2>& loop) {
      for (size_t k = 0; k < loop.size(); ++k)
        if (distPointSegment(p, loop[k], loop[(k + 1) % loop.size()]) <= 20000) return true;
      return false;
    };
    const std::vector<int> depth = b.outlineDepth();
    for (auto& g : b.graphics)
      if (b.isEdge(g.layer) && !b.outline.empty()) {
        auto path = g.path();
        if (path.empty()) continue;
        // (A contour in no other is a board's edge, however many there are; one inside it is a cutout.)
        bool hole = false;
        for (size_t i = 0; i < b.outline.size(); ++i) hole |= depth[i] % 2 == 1 && onLoop(path.front(), b.outline[i]);
        (hole ? voids : contour).push_back(&g);
      }
    auto shapes = [&](const std::vector<const Graphic*>& gs) {
      for (const Graphic* g : gs) {
        Graphic l = fstGraphic(*g);
        l.filled = false;
        x.open("Shape", {{"lineWidth", mm(double(g->width > 0 ? g->width : mmToNm(0.1)))}});
        writeFigure(l);
        x.close();
      }
    };
    x.open("Contour");
    if (!contour.empty()) {
      shapes(contour);
    } else if (!b.outline.empty() && b.outline.front().size() >= 3) {
      for (size_t i = 0; i < b.outline.size(); ++i)
        if (depth[i] % 2 == 0 && b.outline[i].size() >= 3) writeContour(b.outline[i]);
    } else {
      BBox bb = b.bbox();
      if (!bb.valid()) bb = {0, 0, double(mmToNm(100)), double(mmToNm(100))};
      bb = bb.inflated(mmToNm(1));
      writeContour({{bb.minX, bb.minY}, {bb.maxX, bb.minY}, {bb.maxX, bb.maxY}, {bb.minX, bb.maxY}});
    }
    x.close();
    if (!contour.empty()) {
      if (!voids.empty()) {
        x.open("Voids");
        shapes(voids);
        x.close();
      }
    } else if (r::any_of(depth, [](int d) { return d % 2 == 1; })) {
      x.open("Voids");
      for (size_t i = 0; i < b.outline.size(); ++i)
        if (depth[i] % 2 == 1 && b.outline[i].size() >= 3) writeContour(b.outline[i]);
      x.close();
    }
    x.close();
    // The mounting holes of the board.
    bool holes = false;
    for (size_t i = 0; i < b.components.size(); ++i) {
      if (!boardHole(i)) continue;
      if (!holes) x.open("Mntholes");
      holes = true;
      writeFreePad("MntholeInstance", i, false);
    }
    if (holes) x.close();
    std::vector<std::pair<std::string, Graphic>> details;
    for (auto& g : b.graphics) {
      if (g.layer < 0 || g.layer >= int(b.layers.size()) || layerName[g.layer].empty()) continue;
      if (b.layers[g.layer].kind == LayerKind::Copper || b.layers[g.layer].kind == LayerKind::Edge) continue;
      Graphic l = g;
      l.a = toFst(g.a);
      l.b = toFst(g.b);
      l.m = toFst(g.m);
      if (g.kind == GraphicKind::Circle) l.b = l.a + Vec2{(g.b - g.a).len() / kNmPerMm, 0};
      for (auto& v : l.pts) v = toFst(v);
      details.emplace_back(layerName[g.layer], std::move(l));
    }
    if (!details.empty()) {
      x.open("MechLayerObjects");
      for (auto& [layer, g] : details) writeDetail(layer, g);
      x.close();
    }
    writeTexts();
    writeKeepouts();
    x.close();
  }

  bool boardHole(size_t i) const {
    return free_[i] && b.components[i].side != Side::Bottom && b.components[i].ref.empty() && b.pads[size_t(b.components[i].pads[0])].mounting;
  }
  void writeFreePad(const char* element, size_t i, bool side) {
    const Component& c = b.components[i];
    std::vector<std::pair<std::string, std::string>> at;
    if (side && !c.ref.empty()) at.push_back({"name", c.ref});
    if (side) at.push_back({"side", c.side == Side::Bottom ? "Bottom" : "Top"});
    if (const std::string angle = deg(c.angle); angle != "0") at.push_back({"angle", angle});
    if (c.locked) at.push_back({"fixed", "on"});
    x.openList(element, at);
    x.empty("PadstackRef", {{"name", c.footprint}});
    if (const int net = b.pads[size_t(c.pads[0])].net; net >= 0) x.empty("NetRef", {{"name", netName(net)}});
    xy("Org", toFst(c.pos));
    x.close();
  }

  Graphic fstGraphic(const Graphic& g) const {
    Graphic l = g;
    l.a = toFst(g.a);
    l.b = toFst(g.b);
    l.m = toFst(g.m);
    if (g.kind == GraphicKind::Circle) l.b = l.a + Vec2{(g.b - g.a).len() / kNmPerMm, 0};
    for (auto& v : l.pts) v = toFst(v);
    return l;
  }

  void writeTexts() {
    static const char* aligns[] = {"LT", "CT", "RT", "LM", "CM", "RM", "LB", "CB", "RB"};
    bool any = false;
    for (auto& t : b.texts) {
      if (t.isLabel() || t.layer < 0 || t.layer >= LayerId(b.layers.size()) || layerName[t.layer].empty()) continue;
      if (!any) x.open("Texts");
      any = true;
      std::vector<std::pair<std::string, std::string>> a{{"text", t.text}, {"align", aligns[int(t.align)]}};
      if (std::abs(t.angle) > 1e-9) a.push_back({"angle", num(t.angle)});
      if (t.mirror) a.push_back({"mirror", "on"});
      x.openList("Text", a);
      x.empty("LayerRef", {{"name", layerName[t.layer]}});
      x.empty("TextStyleRef", {{"name", b.styleOf(t).name}});
      xy("Org", toFst(t.pos));
      x.close();
    }
    if (any) x.close();
  }

  void writeKeepouts() {
    if (r::all_of(b.keepouts, &Keepout::pour)) return;
    x.open("Keepouts");
    for (auto& k : b.keepouts) {
      if (k.pour) continue;  // (written as the cutouts of the areas they reach)
      x.open("Keepout");
      x.open("Role");
      if (k.role == Keepout::Role::Place) {
        x.empty("Place", {{"side", k.side == Side::Top ? "Top" : k.side == Side::Bottom ? "Bottom" : "Both"}});
      } else {
        x.open("Trace", {{"role", k.wires && k.vias ? "Wires and Vias" : k.wires ? "Wires" : "Vias"}});
        if (!k.layers) x.empty("AllLayers");
        for (LayerId l = 0; l < LayerId(b.layers.size()); ++l)
          if (k.layers && ((k.layers >> l) & 1) && !layerName[l].empty()) x.empty("LayerRef", {{"name", layerName[l]}});
        x.close();
      }
      x.close();
      for (auto& g : k.shape) writeFigure(fstGraphic(g));
      x.close();
    }
    x.close();
  }

  // --- placement ---
  // The file's own, else one no other component has.
  std::vector<std::string> uniqueIds() const {
    std::set<std::string> used;
    std::vector<std::string> ids(b.components.size());
    for (size_t i = 0; i < ids.size(); ++i)
      if (const std::string& own = b.components[i].uid; !own.empty() && used.insert(own).second) ids[i] = own;
    size_t next = 0;
    for (std::string& id : ids)
      while (id.empty()) {
        std::string s(8, 'A');
        size_t v = next++;
        for (int k = 7; k >= 0; --k, v /= 26) s[size_t(k)] = char('A' + v % 26);
        if (used.insert(s).second) id = s;
      }
    return ids;
  }

  // The attributes of a component on the board with their labels: a label's point in the footprint's frame, its
  // angle from the component's.
  void writeAttributes(int ci) {
    static const char* aligns[] = {"LT", "CT", "RT", "LM", "CM", "RM", "LB", "CB", "RB"};
    const Component& c = b.components[size_t(ci)];
    const bool bottom = c.side == Side::Bottom;
    auto onLayer = [&](const Text& t) { return t.layer >= 0 && t.layer < LayerId(b.layers.size()) && !layerName[t.layer].empty(); };
    // A label with its point and its angle in the footprint's frame.
    auto label = [&](const Text& t, Vec2 org, double angle, bool mirror, bool visible) {
      std::vector<std::pair<std::string, std::string>> la;
      angle = std::fmod(angle + 720.0, 360.0);
      if (std::abs(angle) > 1e-9 && std::abs(angle - 360.0) > 1e-9) la.push_back({"angle", num(angle)});
      if (mirror) la.push_back({"mirror", "on"});
      la.push_back({"align", aligns[int(t.align)]});
      la.push_back({"visible", onOff(visible)});
      x.openList("Label", la);
      x.empty("LayerRef", {{"name", layerName[t.layer]}});
      x.empty("TextStyleRef", {{"name", b.styleOf(t).name}});
      xy("Org", org);
      x.close();
    };
    x.open("Attributes");
    for (const Attribute& a : b.attributesOf(ci)) {
      // (the part's name is told by the reference to it: one that says other than it is an attribute like any)
      const bool typed = a.name == "RefDes" || (a.name == "PartName" && a.value == compPart[size_t(ci)]);
      const int li = b.labelOf(ci, a.name);
      const Text* t = li >= 0 && onLayer(b.texts[size_t(li)]) ? &b.texts[size_t(li)] : nullptr;
      const Text* hidden = nullptr;
      for (const Text& h : c.hiddenLabels)
        if (!t && !hidden && h.attr == a.name && onLayer(h)) hidden = &h;
      std::vector<std::pair<std::string, std::string>> at;
      if (typed) at = {{"type", a.name}};
      else at = {{"name", a.name}, {"value", a.value}};
      if (!t && !hidden) {
        x.emptyList("Attribute", at);
        continue;
      }
      x.openList("Attribute", at);
      if (t) label(*t, absToFp(t->pos, c), bottom ? c.angle - t->angle : t->angle - c.angle, t->mirror != bottom, true);
      else label(*hidden, hidden->pos, hidden->angle, hidden->mirror, false);
      x.close();
    }
    x.close();
  }

  void writeComponents() {
    const std::vector<std::string> ids = uniqueIds();
    x.open("ComponentsOnBoard", {{"version", "1.3"}});
    x.open("Components");
    for (size_t i = 0; i < b.components.size(); ++i) {
      if (free_[i]) continue;
      const Component& c = b.components[i];
      std::vector<std::pair<std::string, std::string>> at{{"name", compName[i]}, {"uniqueId", ids[i]}, {"side", c.side == Side::Bottom ? "Bottom" : "Top"}};
      if (const std::string angle = deg(c.angle); angle != "0") at.push_back({"angle", angle});
      if (c.locked) at.push_back({"fixed", "on"});
      x.openList("CompInstance", at);
      x.empty("ComponentRef", {{"name", compPart[i]}});
      x.empty("FootprintRef", {{"name", compFootprint[i]}});
      xy("Org", toFst(c.pos));
      bool holes = false;
      for (size_t k = 0; k < c.pads.size(); ++k) {
        const Pad& p = b.pads[size_t(c.pads[k])];
        if (!p.mounting) continue;
        if (!holes) x.open("Mntholes");
        holes = true;
        if (p.net < 0) x.empty("Mnthole", {{"mntholeRef", holeId(k)}});
        else {
          x.open("Mnthole", {{"mntholeRef", holeId(k)}});
          x.empty("NetRef", {{"name", netName(p.net)}});
          x.close();
        }
      }
      if (holes) x.close();
      writeAttributes(int(i));
      x.close();
    }
    x.close();
    bool any = false;
    for (size_t i = 0; i < b.components.size(); ++i) {
      if (!free_[i] || boardHole(i)) continue;
      if (!any) x.open("FreePads");
      any = true;
      writeFreePad("FreePad", i, true);
    }
    if (any) x.close();
    x.close();
  }

  // --- nets ---
  void writeNetList() {
    x.open("NetList", {{"version", "2.0"}});
    std::vector<std::vector<int>> padsOfNet(b.nets.size());
    for (size_t i = 0; i < b.pads.size(); ++i)
      if (b.pads[i].net >= 0 && b.pads[i].net < int(b.nets.size())) padsOfNet[b.pads[i].net].push_back(int(i));
    for (size_t n = 0; n < b.nets.size(); ++n) {
      x.open("Net", {{"name", b.nets[n].name}});
      for (int pi : padsOfNet[n]) {
        const Pad& p = b.pads[pi];
        if (p.component < 0 || free_[size_t(p.component)] || p.mounting) continue;  // (those name their net themselves)
        const Component& c = b.components[p.component];
        const std::string& ref = compName[size_t(p.component)];
        // A PinRef names the pad (TopoR finds no pin by the name of the component's). By its place when the name is of
        // several, or of another pad's pin: the files of XrTopoR to 0.3.1 named the pin.
        int dup = 0, idx = 0;
        for (size_t k = 0; k < c.pads.size(); ++k)
          if (c.pads[k] == pi) idx = int(k);
        const std::string& name = p.number;
        for (size_t k = 0; k < c.pads.size(); ++k)
          if (pinName(c, k) == name || b.pads[size_t(c.pads[k])].number == name) ++dup;
        if (dup <= 1 && !name.empty()) x.empty("PinRef", {{"compName", ref}, {"pinName", name}});
        else x.empty("PadRef", {{"compName", ref}, {"padNum", std::to_string(idx + 1)}});
      }
      x.close();
    }
    x.close();
  }

  // --- display settings ---
  static std::string hexColor(uint32_t c) { return std::format("#{:06x}", c & 0xffffff); }

  void writeDisplay(const DisplayControl& d) {
    x.open("DisplayControl", {{"version", "1.3"}});
    if (d.viewScale > 0)
      x.empty("View", {{"scale", num(d.viewScale)}, {"scrollHorz", num(d.scrollX)}, {"scrollVert", num(d.scrollY)}});
    if (!d.activeLayer.empty())
      if (LayerId l = b.findLayer(d.activeLayer); l >= 0 && !layerName[l].empty())
        x.empty("ActiveLayer", {{"name", layerName[l]}});
    x.empty("Units", {{"preference", d.units}});
    // Attribute lists vary: build them as owned strings.
    std::vector<std::pair<std::string, std::string>> colors;
    if (!d.colorScheme.empty()) colors.emplace_back("colorScheme", d.colorScheme);
    colors.emplace_back("hilightRate", std::to_string(d.hilightRate));
    colors.emplace_back("darkRate", std::to_string(d.darkRate));
    for (auto& [k, v] : d.colors) colors.emplace_back(k, hexColor(v));
    x.emptyList("Colors", colors);
    std::vector<std::pair<std::string, std::string>> show;
    if (!d.displayScheme.empty()) show.emplace_back("displayScheme", d.displayScheme);
    for (auto& [k, v] : d.show) show.emplace_back(k, onOff(v));
    x.emptyList("Show", show);
    x.open("Grid", {{"gridColor", hexColor(d.gridColor)}, {"gridKind", d.gridDots ? "Dots" : "Lines"},
                    {"gridShow", onOff(d.gridShow)}, {"alignToGrid", onOff(d.alignToGrid)},
                    {"snapToAngle", onOff(d.snapToAngle)}, {"saveProportion", onOff(d.saveProportion)}});
    x.empty("GridSpace", {{"x", num(d.gridX * 10000.0 / kNmPerMil, 2)}, {"y", num(d.gridY * 10000.0 / kNmPerMil, 2)}});
    x.close();
    x.open("LayersVisualOptions");
    for (auto& l : d.layers) {
      // TopoR's pseudo-layers (e.g. «Board») are not board layers: kept by name.
      LayerId id = b.findLayer(l.layer);
      if (id >= 0 && layerName[id].empty()) continue;
      x.open("LayerOptions");
      x.empty("LayerRef", {{"name", id >= 0 ? layerName[id] : l.layer}});
      x.empty("Colors", {{"details", hexColor(l.details)}, {"pads", hexColor(l.pads)}, {"fix", hexColor(l.fix)}});
      x.empty("Show", {{"visible", onOff(l.visible)}, {"details", onOff(l.showDetails)}, {"pads", onOff(l.showPads)}});
      x.close();
    }
    x.close();
    x.open("ColorNets", {{"enabled", onOff(d.colorNets)}, {"colorizeWire", onOff(d.colorizeWire)},
                         {"colorizePad", onOff(d.colorizePad)}, {"colorizeCopper", onOff(d.colorizeCopper)},
                         {"colorizeVia", onOff(d.colorizeVia)}, {"colorizeNetline", onOff(d.colorizeNetline)}});
    for (auto& nc : d.netColors) {
      if (b.findNet(nc.net) < 0) continue;  // (a net taken out of the design: its colour waits for an undo)
      x.open("SetColor", {{"color", hexColor(nc.color)}});
      x.empty("NetRef", {{"name", nc.net}});
      x.close();
    }
    x.close();
    x.open("FilterNetlines", {{"enabled", onOff(d.filterNetlines)}});
    for (auto& n : d.netlineNets)
      if (b.findNet(n) >= 0) x.empty("NetRef", {{"name", n}});
    x.close();
    x.close();
  }

  // --- groups and rules ---
  // TopoR-style rules of the design: its own, or those equivalent to its net classes.
  DesignRules rules_;

  void writeGroups() {
    // (in the format's order: layers, nets, components)
    x.open("Groups", {{"version", "1.1"}});
    if (!rules_.layerGroups.empty()) {
      x.open("LayerGroups");
      for (auto& g : rules_.layerGroups) {
        x.open("LayerGroup", {{"name", g.name}});
        for (auto& n : g.layers)
          if (LayerId l = b.findLayer(n); l >= 0 && !layerName[l].empty()) x.empty("LayerRef", {{"name", layerName[l]}});
        for (auto& k : g.groups) x.empty("LayerGroupRef", {{"name", k}});
        x.close();
      }
      x.close();
    }
    if (!rules_.netGroups.empty()) {
      x.open("NetGroups");
      for (auto& g : rules_.netGroups) {
        x.open("NetGroup", {{"name", g.name}});
        for (auto& n : g.nets) x.empty("NetRef", {{"name", n}});
        for (auto& k : g.groups) x.empty("NetGroupRef", {{"name", k}});
        x.close();
      }
      x.close();
    }
    if (!rules_.compGroups.empty()) {
      x.open("CompGroups");
      for (auto& g : rules_.compGroups) {
        x.open("CompGroup", {{"name", g.name}});
        for (auto& c : g.comps) x.empty("CompInstanceRef", {{"name", c}});
        for (auto& k : g.groups) x.empty("CompGroupRef", {{"name", k}});
        x.close();
      }
      x.close();
    }
    x.close();
  }

  void ruleObject(const RuleNets& o) {
    switch (o.kind) {
      case RuleNets::Kind::All: x.empty("AllNets"); break;
      case RuleNets::Kind::Net: x.empty("NetRef", {{"name", o.name}}); break;
      case RuleNets::Kind::Group: x.empty("NetGroupRef", {{"name", o.name}}); break;
      case RuleNets::Kind::Signal: x.empty("SignalRef", {{"name", o.name}}); break;
      case RuleNets::Kind::DiffSignal: x.empty("DiffSignalRef", {{"name", o.name}}); break;
      case RuleNets::Kind::SignalGroup: x.empty("SignalGroupRef", {{"name", o.name}}); break;
    }
  }
  void objectSignal(const ObjectSignal& o) {
    switch (o.kind) {
      case ObjectSignal::Kind::Signal: x.empty("SignalRef", {{"name", o.name}}); break;
      case ObjectSignal::Kind::DiffSignal: x.empty("DiffSignalRef", {{"name", o.name}}); break;
      case ObjectSignal::Kind::SignalGroup: x.empty("SignalGroupRef", {{"name", o.name}}); break;
    }
  }
  void pinRef(const char* tag, const PinRef& p) { x.empty(tag, {{"compName", p.comp}, {"pinName", p.pin}}); }

  // HiSpeedRules as the board keeps them (HiSpeed.h): the sections it has, in the format's order.
  void writeHiSpeed() {
    const HiSpeed& h = b.hispeed;
    x.open("HiSpeedRules", {{"version", "3.0"}});
    if (!h.impedances.empty()) {
      x.open("RulesImpedances");
      for (const Impedance& z : h.impedances) {
        x.open(z.diff ? "ImpedanceDiff" : "Impedance", {{"name", z.name}, {"Z0", num(z.z0)}});
        for (const ImpedanceLayerRule& r : z.rules) {
          if (z.diff) x.open("LayerRule", {{"width", mm(r.width)}, {"gap", mm(r.gap)}});
          else x.open("LayerRule", {{"width", mm(r.width)}});
          x.empty("LayerRef", {{"name", r.layer}});
          x.close();
        }
        x.close();
      }
      x.close();
    }
    if (!h.clusters.empty()) {
      x.open("SignalClusters");
      for (const SignalCluster& c : h.clusters) {
        x.open("SignalCluster");
        if (!c.impedance.empty()) x.empty("ImpedanceRef", {{"name", c.impedance}});
        pinRef("SourcePinRef", c.source);
        x.open("Nets");
        for (const std::string& n : c.nets) x.empty("NetRef", {{"name", n}});
        x.close();
        x.open("PinPairs");
        for (const auto& [p1, p2] : c.pinPairs) {
          x.open("PinPair");
          pinRef("PinRef", p1);
          pinRef("PinRef", p2);
          x.close();
        }
        x.close();
        for (const Signal& sg : c.signalList) {
          x.open("Signal", {{"name", sg.name}});
          pinRef("ReceiverPinRef", sg.receiver);
          if (sg.components.empty()) x.empty("Components");
          else {
            x.open("Components");
            for (const std::string& cr : sg.components) x.empty("CompInstanceRef", {{"name", cr}});
            x.close();
          }
          x.close();
        }
        x.close();
      }
      x.close();
    }
    if (!h.diffSignals.empty()) {
      x.open("DiffSignals");
      for (const DiffSignal& d : h.diffSignals) {
        x.open("DiffSignal", {{"name", d.name}, {"mismatch", mm(d.mismatch)}});
        if (!d.impedance.empty()) x.empty("ImpedanceRef", {{"name", d.impedance}});
        x.empty("SignalRef", {{"name", d.signalA}});
        x.empty("SignalRef", {{"name", d.signalB}});
        x.close();
      }
      x.close();
    }
    if (!h.groups.empty()) {
      x.open("SignalGroups");
      for (const SignalGroup& g : h.groups) {
        x.open("SignalGroup", {{"name", g.name}});
        for (const ObjectSignal& m : g.members) objectSignal(m);
        x.close();
      }
      x.close();
    }
    if (!h.delays.empty()) {
      x.open("RulesDelay");
      for (const DelayRule& d : h.delays) {
        const char* onoff = d.enabled ? "on" : "off";
        const char* vt = d.time ? "Time" : "Dist";
        auto val = [&](double v) { return d.time ? num(v) : mm(v); };
        switch (d.kind) {
          case DelayRule::Kind::Equal:
            x.open("DelayEqual", {{"enabled", onoff}, {"valueType", vt}, {"tolerance", val(d.tolerance)}});
            x.open("ObjectsAffected");
            for (const ObjectSignal& o : d.objects) objectSignal(o);
            x.close();
            break;
          case DelayRule::Kind::Constant:
            x.open("DelayConstant", {{"enabled", onoff}, {"valueType", vt}, {"constant", val(d.constant)}, {"toleranceUnder", val(d.toleranceUnder)}, {"toleranceOver", val(d.toleranceOver)}});
            x.open("ObjectsAffected");
            for (const ObjectSignal& o : d.objects) objectSignal(o);
            x.close();
            break;
          case DelayRule::Kind::Relation:
            x.open("DelayRelation", {{"enabled", onoff}, {"valueType", vt}, {"constant", val(d.constant)}, {"toleranceUnder", val(d.toleranceUnder)}, {"toleranceOver", val(d.toleranceOver)}});
            x.open("ObjectLeft");
            for (const ObjectSignal& o : d.left) objectSignal(o);
            x.close();
            x.open("ObjectRight");
            for (const ObjectSignal& o : d.right) objectSignal(o);
            x.close();
            break;
        }
        x.close();
      }
      x.close();
    }
    if (h.search.present) {
      const SignalSearch& q = h.search;
      x.open("SignalSearchSettings", {{"maxNetsInCluster", std::to_string(q.maxNetsInCluster)}, {"createPinPairs", q.createPinPairs ? "on" : "off"}});
      if (!q.names.empty()) {
        x.open("RulesDiffSignalNetsNames");
        for (const DiffNamesRule& r : q.names) {
          std::vector<std::pair<std::string, std::string>> attrs{{"enabled", r.enabled ? "on" : "off"}};
          if (!r.pos.empty()) attrs.push_back({"posStr", r.pos});
          if (!r.neg.empty()) attrs.push_back({"negStr", r.neg});
          x.emptyList("RuleDiffSignalNetsNames", attrs);
        }
        x.close();
      }
      x.open("ExcludedNets", {{"minPinsNumber", std::to_string(q.minPinsNumber)}});
      for (const std::string& n : q.excludedNets) x.empty("NetRef", {{"name", n}});
      x.close();
      x.close();
    }
    x.close();
  }

  void ruleLayers(const std::vector<std::string>& names, const std::vector<std::string>& groups = {}) {
    if (names.empty() && groups.empty()) {
      x.empty("AllLayers");
      return;
    }
    for (auto& n : names)
      if (LayerId l = b.findLayer(n); l >= 0 && !layerName[l].empty()) x.empty("LayerRef", {{"name", layerName[l]}});
    for (auto& g : groups)
      if (r::contains(rules_.layerGroups, g, &LayerGroup::name)) x.empty("LayerGroupRef", {{"name", g}});
  }

  std::string viaTypeName(const std::string& type) {
    return r::contains(viastacks, type, &ViaStack::name) ? type : defaultVia;
  }

  // Whether a rule names layers and the design has none of them: written with none it would be of all.
  bool ofNoLayer(const auto& rule) const {
    if (rule.layers.empty() && rule.layerGroups.empty()) return false;
    return r::none_of(rule.layers, [&](const std::string& n) { const LayerId l = b.findLayer(n); return l >= 0 && !layerName[size_t(l)].empty(); }) &&
           r::none_of(rule.layerGroups, [&](const std::string& g) { return r::contains(rules_.layerGroups, g, &LayerGroup::name); });
  }

  void writeRules() {
    x.open("Rules", {{"version", "2.0"}});
    x.open("RulesWidthOfWires");
    for (auto& w : rules_.widths) {
      if (ofNoLayer(w)) continue;
      x.open("WidthOfWires", {{"enabled", onOff(w.enabled)}, {"widthMin", mm(w.min)}, {"widthNom", mm(w.nom)}});
      ruleLayers(w.layers, w.layerGroups);
      x.open("ObjectsAffected");
      ruleObject(w.nets);
      x.close();
      x.close();
    }
    x.close();
    x.open("RulesClearancesNetToNet");
    for (auto& c : rules_.clearances) {
      if (ofNoLayer(c)) continue;
      x.open("ClearanceNetToNet", {{"enabled", onOff(c.enabled)}, {"clrnMin", mm(c.min)}, {"clrnNom", mm(c.nom)}});
      ruleLayers(c.layers, c.layerGroups);
      x.open("ObjectsAffected");
      ruleObject(c.a);
      ruleObject(c.b);
      x.close();
      x.close();
    }
    x.close();
    x.open("RulesClearancesCompToComp");
    // (a design with no such rule gets the one TopoR makes: the default clearance between all components)
    std::vector<CompClearanceRule> comps = rules_.compClearances;
    if (comps.empty()) comps.push_back({true, {}, {}, {}, {}, b.netClasses[0].clearance});
    auto compObject = [&](const RuleComps& o) {
      switch (o.kind) {
        case RuleComps::Kind::All: x.empty("AllComps"); break;
        case RuleComps::Kind::Comp: x.empty("ComponentRef", {{"name", o.name}}); break;  // (so the format names it here)
        case RuleComps::Kind::Group: x.empty("CompGroupRef", {{"name", o.name}}); break;
      }
    };
    for (auto& c : comps) {
      if (ofNoLayer(c)) continue;
      x.open("ClearanceCompToComp", {{"enabled", onOff(c.enabled)}, {"clrn", mm(c.clrn)}});
      // (TopoR writes no layers for a rule over all of them)
      if (!c.layers.empty() || !c.layerGroups.empty()) ruleLayers(c.layers, c.layerGroups);
      x.open("ObjectsAffected");
      compObject(c.a);
      compObject(c.b);
      x.close();
      x.close();
    }
    x.close();
    Coord edge = rules_.edgeWires >= 0 ? rules_.edgeWires : b.edgeClearance;
    x.empty("RulesClearancesToBoard",
            {{"wires", mm(edge)}, {"comps", mm(rules_.edgeComps >= 0 ? rules_.edgeComps : edge)}});
    x.open("RulesViastacksOfNets");
    for (auto& v : rules_.vias) {
      x.open("ViastacksOfNets", {{"enabled", onOff(v.enabled)}});
      x.open("ObjectsAffected");
      ruleObject(v.nets);
      x.close();
      x.open("Viastacks");
      if (v.viaType.empty()) x.empty("AllViastacks");
      else x.empty("ViastackRef", {{"name", viaTypeName(v.viaType)}});
      x.close();
      x.close();
    }
    x.close();
    // The nets' properties (TopoR writes one for every net): the flexible fixation and «Трассировать».
    x.open("NetProperties");
    for (const Net& n : b.nets) {
      x.open("NetProperty", {{"flexfix", onOff(n.flexFixed)}, {"route", onOff(n.route)}});
      x.empty("NetRef", {{"name", n.name}});
      x.close();
    }
    x.close();
    if (!rules_.planes.empty()) {
      x.open("RulesPlaneLayersNets");
      for (auto& p : rules_.planes) {
        LayerId l = b.findLayer(p.layer);
        if (l < 0 || layerName[l].empty()) continue;
        x.open("PlaneLayerNets", {{"enabled", onOff(p.enabled)}});
        x.empty("LayerRef", {{"name", layerName[l]}});
        x.open("ObjectsAffected");
        x.empty("NetRef", {{"name", p.net}});
        x.close();
        x.close();
      }
      x.close();
    }
    if (!rules_.layerNets.empty()) {
      x.open("RulesSignalLayersNets");
      for (auto& r : rules_.layerNets) {
        LayerId l = b.findLayer(r.layer);
        if (l < 0 || layerName[l].empty()) continue;
        x.open("SignalLayerNets", {{"enabled", onOff(r.enabled)}});
        x.empty("LayerRef", {{"name", layerName[l]}});
        x.open("ObjectsAffected");
        for (auto& o : r.nets) ruleObject(o);
        x.close();
        x.close();
      }
      x.close();
    }
    // The pads that take a wire at their corners (the last of the rules, as TopoR writes it).
    const PadConnectSettings& pc = b.settings.padConnect;
    const char* mode = pc.mode == PadConnectSettings::Mode::AllPads ? "AllPads" : "AutoConnect";
    if (pc.padstacks.empty() && pc.pins.empty()) x.empty("PadConnectSettings", {{"mode", mode}});
    else {
      x.open("PadConnectSettings", {{"mode", mode}});
      for (auto& n : pc.padstacks) x.empty("PadstackRef", {{"name", n}});
      for (auto& p : pc.pins) x.empty("PinRef", {{"compName", p.comp}, {"pinName", p.pin}});
      x.close();
    }
    x.close();
  }

  void writeConnectivity() {
    x.open("Connectivity", {{"version", "1.3"}});
    x.open("Vias");
    for (auto& v : b.vias) {
      if (v.locked) x.open("Via", {{"fixed", "on"}});
      else x.open("Via");
      x.empty("ViastackRef", {{"name", viastackName(v.diameter, v.drill, v.layers)}});
      if (v.net >= 0) x.empty("NetRef", {{"name", netName(v.net)}});
      xy("Org", toFst(v.pos));
      x.close();
    }
    x.close();
    if (!b.serpents.empty()) {
      x.open("Serpents");
      for (size_t i = 0; i < b.serpents.size(); ++i) {
        const Serpent& sp = b.serpents[i];
        auto u = [](double nm) { return num(nm / kNmPerMm, 8); };
        // The heights are told from the start of the serpent as the wire is written: a wire written from its other
        // end has the serpent's sides and ends the other way round.
        double h1 = sp.h1, h2 = sp.h2, h3 = sp.h3, h4 = sp.h4;
        if (serpentReversed(int(i))) {
          std::swap(h1, h3);
          std::swap(h2, h4);
        }
        x.empty("Serpent", {{"id", serpentId(int(i))}, {"length", u(sp.length)}, {"gap", num(sp.gap / kNmPerMm)}, {"h1", u(h1)}, {"h2", u(h2)}, {"h3", u(h3)}, {"h4", u(h4)}});
      }
      x.close();
    }
    if (!b.zips.empty()) {
      x.open("ZippedWires");
      for (size_t i = 0; i < b.zips.size(); ++i) {
        const ZippedWire& z = b.zips[i];
        if (z.layer < 0 || z.layer >= int(b.layers.size()) || layerName[z.layer].empty() || z.axis.empty()) continue;
        if (z.fixed) x.open("ZippedWire", {{"id", zipId(int(i))}, {"fixed", "on"}});
        else x.open("ZippedWire", {{"id", zipId(int(i))}});
        x.empty("LayerRef", {{"name", layerName[z.layer]}});
        if (z.pair >= 0 && z.pair < int(b.hispeed.diffSignals.size())) x.empty("DiffSignalRef", {{"name", b.hispeed.diffSignals[size_t(z.pair)].name}});
        xy("Start", toFst(z.axis.front().a));
        for (const Track& t : z.axis) writeTrackPiece(t, false);
        x.close();
      }
      x.close();
    }
    x.open("Wires");
    writeWires();
    x.close();
    // The drawings on copper: areas of copper as drawn, of no net. (TopoR takes a Detail there for the board's outline.)
    std::vector<const Graphic*> drawn;
    for (const Graphic& g : b.graphics)
      if (g.layer >= 0 && g.layer < int(b.layers.size()) && b.layers[size_t(g.layer)].kind == LayerKind::Copper && !layerName[g.layer].empty()) drawn.push_back(&g);
    if (!drawn.empty() || !r::all_of(b.zones, [&](const Zone& z) { return ownPlane(z); })) {
      x.open("Coppers");
      for (auto& z : b.zones)
        if (!ownPlane(z)) writeCopper(z);
      for (const Graphic* g : drawn) writeDrawnCopper(*g);
      x.close();
    }
    x.close();
  }

  static std::string serpentId(int i) { return "serp_" + std::to_string(i); }
  static std::string zipId(int i) { return "zwire_" + std::to_string(i); }

  // One piece of a Subwire or an axis: TrackLine, TrackArc or TrackArcCW to the piece's far end, with the
  // serpent it carries.
  void writeTrackPiece(const Track& t, bool reversed) {
    Point from = reversed ? t.b : t.a, to = reversed ? t.a : t.b;
    std::vector<std::pair<std::string, std::string>> attrs;
    if (t.serp >= 0 && t.serp < int(b.serpents.size())) attrs.push_back({"serpRef", serpentId(t.serp)});
    if (t.mid) {
      Vec2 s = toFst(from), m = toFst(*t.mid), e = toFst(to);
      auto arc = ArcGeom::fromThreePoints(s, m, e);
      if (arc.valid) {
        x.openList(arc.sweep >= 0 ? "TrackArc" : "TrackArcCW", attrs);
        xy("Center", arc.center);
        xy("End", e);
        x.close();
        return;
      }
    }
    x.openList("TrackLine", attrs);
    xy("End", toFst(to));
    x.close();
  }

  // The runs of the tracks (core/Runs.h: equal ends, one width, fixation and section, ended on a via of the net,
  // at a pad's centre and at branch points, as TopoR ends its wires), each a Wire of one Subwire as TopoR writes
  // them; by layer and net.
  // The wires as they are written: the runs of tracks, once for the serpents and the wires.
  std::optional<std::vector<Run>> runs_;
  const std::vector<Run>& wireRuns() {
    if (!runs_) runs_ = buildRuns(b, {.exact = true, .atCopper = true});
    return *runs_;
  }
  // Whether the wire of a serpent is written against the order of the serpent's pieces.
  bool serpentReversed(int serp) {
    for (const Run& r : wireRuns())
      for (const ChainStep& sg : r.steps)
        if (b.tracks[size_t(sg.track)].serp == serp) return sg.reversed;
    return false;
  }

  void writeWires() {
    std::map<std::pair<LayerId, int>, std::vector<const Run*>> groups;
    const std::vector<Run>& runs = wireRuns();
    // «Капельки» of each piece (TopoR writes them with the wire; reading, it makes them anew).
    std::multimap<int, Teardrop> drops;
    for (const Teardrop& d : teardrops(b)) drops.emplace(d.track, d);
    for (const Run& r : runs)
      if (r.layer >= 0 && r.layer < int(b.layers.size()) && !layerName[r.layer].empty()) groups[{r.layer, r.net}].push_back(&r);
    for (auto& [key, list] : groups)
      for (const Run* r : list) {
        x.open("Wire");
        x.empty("LayerRef", {{"name", layerName[key.first]}});
        if (key.second >= 0) x.empty("NetRef", {{"name", netName(key.second)}});
        std::vector<std::pair<std::string, std::string>> attrs;
        if (r->locked) attrs.push_back({"fixed", "on"});
        attrs.push_back({"width", mm(r->width)});
        if (r->zip >= 0 && r->zip < int(b.zips.size())) attrs.push_back({"zipwireRef", zipId(r->zip)});
        x.openList("Subwire", attrs);
        bool any = false;
        for (const ChainStep& sg : r->steps)
          for (auto [it, last] = drops.equal_range(sg.track); it != last; ++it) {
            if (!any) x.open("Teardrops");
            any = true;
            x.open("Teardrop");
            for (Vec2 q : it->second.quad) xy("Dot", toFst(q));
            x.close();
          }
        if (any) x.close();
        xy("Start", toFst(r->start(b)));
        for (const ChainStep& sg : r->steps) writeTrackPiece(b.tracks[size_t(sg.track)], sg.reversed);
        x.close();
        x.close();
      }
  }

  void writeFilledContour(const std::vector<Vec2>& poly) {
    x.open("FilledContour");
    xy("Start", toFst(poly.front()));
    for (size_t i = 1; i < poly.size(); ++i) {
      x.open("SegmentLine");
      xy("End", toFst(poly[i]));
      x.close();
    }
    x.close();
  }

  // The copper a plane layer is by itself (addPlaneZones), all of it untouched: made anew as the file is read.
  bool ownPlane(const Zone& z) const {
    if (z.layer < 0 || z.layer >= int(b.layers.size()) || z.net < 0 || z.net != b.layers[size_t(z.layer)].planeNet) return false;
    return r::all_of(b.zones, [&](const Zone& o) {
      return o.layer != z.layer || o.net != z.net || (isPlaneZone(b, o) && o.shape.empty() && r::contains(b.outline, o.outline));
    });
  }

  bool written(const Zone& z) const {
    return z.outline.size() >= (z.open() ? 2u : 3u) && z.layer >= 0 && z.layer < int(b.layers.size()) && !layerName[z.layer].empty() && !ownPlane(z);
  }
  // Whether a cutout of the pours is among an area's: on its layer, reaching it.
  static bool cutoutOf(const Keepout& k, const Graphic& g, const Zone& z) {
    if (!k.pour || !k.onLayer(z.layer) || !Keepout::isArea(g)) return false;
    BBox zb;
    for (Vec2 p : z.outline) zb.add(p);
    return g.bbox().intersects(zb.inflated(double(z.lineWidth) / 2));
  }

  // The format has cutouts only within an area. When some of the pours' keepouts are not told so (one that reaches no
  // area on some layer of its), they are all told in an instruction of the program's after the document.
  std::string cutouts() {
    auto told = [&](const Keepout& k) {
      if (k.shape.size() != 1) return false;
      return r::all_of(b.copperLayers(), [&](LayerId l) {
        return !k.onLayer(l) || r::any_of(b.zones, [&](const Zone& z) { return z.layer == l && written(z) && cutoutOf(k, k.shape.front(), z); });
      });
    };
    if (r::all_of(b.keepouts, [&](const Keepout& k) { return !k.pour || told(k); })) return {};
    xml::Writer main = std::exchange(x, xml::Writer{"\t", "\r\n"});
    x.open("Cutouts");
    for (const Keepout& k : b.keepouts) {
      if (!k.pour) continue;
      x.open("Cutout");
      for (LayerId l : b.copperLayers())
        if (k.layers && k.onLayer(l)) x.empty("LayerRef", {{"name", layerName[size_t(l)]}});
      for (const Graphic& g : k.shape) writeFigure(fstGraphic(g));
      x.close();
    }
    x.close();
    std::string out = std::move(x).str();
    x = std::move(main);
    return out;
  }

  // What some of the areas written are here (kCoppersMark).
  struct OwnCopper {
    int at;                   // its place among them
    const Zone* stripe;       // a stripe, or
    const Graphic* drawing;   // a drawing
  };
  std::vector<OwnCopper> own_;
  int coppers_ = 0;  // written so far
  std::string ownCoppers() {
    if (own_.empty()) return {};
    xml::Writer main = std::exchange(x, xml::Writer{"\t", "\r\n"});
    x.open("Coppers");
    for (const OwnCopper& o : own_) {
      x.open(o.stripe ? "Stripe" : "Drawing", {{"copper", std::to_string(o.at)}, {"lineWidth", mm(double(o.stripe ? o.stripe->lineWidth : o.drawing->width))}});
      if (o.stripe) writeStripe(*o.stripe);
      else writeFigure(fstGraphic(*o.drawing));
      x.close();
    }
    x.close();
    std::string out = std::move(x).str();
    x = std::move(main);
    return out;
  }

  // Lines and arcs end to start: one Polyline.
  void writeStripe(const Zone& z) {
    x.open("Polyline");
    xy("Start", toFst(z.shape.front().a));
    for (const Graphic& g : z.shape) {
      const Graphic l = fstGraphic(g);
      auto arc = l.kind == GraphicKind::Arc ? ArcGeom::fromThreePoints(l.a, l.m, l.b) : ArcGeom{};
      if (arc.valid) {
        x.open(arc.sweep >= 0 ? "SegmentArcCCW" : "SegmentArcCW");
        xy("Center", arc.center);
      } else {
        x.open("SegmentLine");
      }
      xy("End", l.b);
      x.close();
    }
    x.close();
  }

  void writeDrawnCopper(const Graphic& g) {
    Zone z;
    z.layer = g.layer;
    z.lineWidth = g.width;
    z.solid = true;
    if (g.closed() && !g.filled) {  // its line alone
      const Polyline pts = g.path();
      std::vector<Graphic> sides;
      for (size_t i = 0; i < pts.size(); ++i) {
        Graphic side;
        side.kind = GraphicKind::Line;
        side.a = pts[i];
        side.b = pts[(i + 1) % pts.size()];
        sides.push_back(side);
      }
      z.setShape(std::move(sides));
    } else {
      z.setShape(g);
    }
    refreshSolidZone(z);
    if (z.filled.empty() || !written(z)) return;
    own_.push_back({coppers_, nullptr, &g});
    writeCopper(z);
  }

  void writeCopper(const Zone& z) {
    if (!written(z)) return;
    if (z.open() && (own_.empty() || own_.back().at != coppers_)) own_.push_back({coppers_, &z, nullptr});
    ++coppers_;
    auto how = [](const ZoneThermal& t) { return t.connection == PadConnection::Thermal ? "Thermal" : t.connection == PadConnection::None ? "None" : "Direct"; };
    x.open("Copper", {{"priority", std::to_string(z.priority)}, {"useBackoff", onOff(z.useClearance)},
                      {"backoff", mm(z.clearance > 0 ? z.clearance : b.netClasses[0].clearance)},
                      {"connectPad", how(z.pads)}, {"connectVia", how(z.vias)}, {"lineWidth", mm(z.open() ? 0.0 : double(z.lineWidth))},
                      {"minSquare", num(z.minIslandArea / 1e12, 6)}, {"deleteUnconnected", onOff(z.removeIslands)},
                      {"state", z.alwaysCopper() ? "Locked" : z.filled.empty() ? "Unpoured" : "Poured"}});
    x.empty("LayerRef", {{"name", layerName[z.layer]}});
    if (z.net >= 0) x.empty("NetRef", {{"name", netName(z.net)}});
    auto thermal = [&](const char* element, const ZoneThermal& t) {
      if (t.connection != PadConnection::Thermal) {
        x.empty(element, {});
        return;
      }
      const ZoneFillOptions fill;
      x.open(element, {});
      x.empty("Thermal", {{"spokeNum", "4"}, {"minSpokeNum", "1"}, {"angle", num(t.angle, 3)}, {"spokeWidth", mm(double(t.spoke > 0 ? t.spoke : fill.spokeWidth))},
                          {"backoff", mm(double(t.gap > 0 ? t.gap : fill.thermalGap))}});
      x.close();
    };
    thermal("ThermalPad", z.pads);
    thermal("ThermalVia", z.vias);
    x.open("Shape");
    if (z.open()) {
      writeFilledContour(zoneContour(z));  // (TopoR has closed areas only: the stripe itself is after the document)
    } else if (!z.shape.empty() && (z.shape.front().kind != GraphicKind::Poly || z.shape.front().hasArcs())) {
      Graphic l = fstGraphic(z.shape.front());
      l.filled = true;
      writeFigure(l);
    } else {
      writeFilledContour(z.outline);
    }
    x.close();
    // The keepouts of the pours on its layer that reach it: its cutouts. (With none too, and in every
    // island: TopoR's importer stops at an area without the element.)
    x.open("Voids");
    for (const Keepout& k : b.keepouts)
      for (const Graphic& g : k.shape) {
        if (!cutoutOf(k, g, z)) continue;
        Graphic l = fstGraphic(g);
        l.filled = true;
        writeFigure(l);
      }
    x.close();
    if (!z.filled.empty()) {
      x.open("Islands");
      // (Its holes apart: TopoR does not fill a contour with cuts to them.)
      for (const Island& island : zoneIslands(z)) {
        x.open("Island");
        writeFilledContour(island.outer);
        x.open("Voids");
        for (const Polyline& hole : island.holes) writeFilledContour(hole);
        x.close();
        x.close();
      }
      x.close();
    }
    x.close();
  }

  std::string run() {
    assignLayerNames();
    collectPadstacks();
    collectViastacks();
    collectFootprints();

    x.declaration();
    x.blank();
    auto now = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
    std::string date = std::format("{:%Y-%m-%d %H:%M}", now);
    x.comment("********************************************");
    x.comment("   File    : " + b.name + ".fst");
    x.comment("   Format  : TopoR PCB file");
    x.comment("   Version : 1.2.0");
    x.comment("   Program : XrTopoR");
    x.comment("   Date    : " + date);
    x.comment("********************************************");
    x.blank();
    x.open("TopoR_PCB_File");
    x.open("Header");
    x.textElement("Format", "TopoR PCB file");
    x.textElement("Version", "1.2.0");
    x.textElement("Program", "XrTopoR");
    x.textElement("Date", date);
    // TopoR's importer refuses a header without the origin of the design («Пропущен тег 'OriginalFile'»).
    x.textElement("OriginalFormat", "TopoR PCB");
    x.textElement("OriginalFile", ".\\" + b.name + ".fst");
    x.empty("Units", {{"dist", "mm"}, {"time", "ps"}});
    if (meta) x.empty("XrTopoRDesign", {{"rules", b.rules ? "on" : "off"}});
    x.close();
    x.blank();
    writeLayers();
    x.blank();
    x.open("TextStyles", {{"version", "1.0"}});
    for (auto& st : b.textStyles) {
      std::vector<std::pair<std::string, std::string>> a{{"name", st.name}, {"fontName", st.font}, {"height", mm(double(st.height))}};
      if (st.bold) a.push_back({"bold", "on"});
      if (st.italic) a.push_back({"italic", "on"});
      x.emptyList("TextStyle", a);
    }
    x.close();
    x.blank();
    x.open("LocalLibrary", {{"version", "1.4"}});
    writePadstacks();
    writeViastacks();
    writeFootprints();
    x.close();
    x.blank();
    writeConstructive();
    x.blank();
    writeComponents();
    x.blank();
    writeNetList();
    x.blank();
    writeGroups();
    x.blank();
    writeHiSpeed();
    x.blank();
    writeRules();
    x.blank();
    if (!meta) {  // (the design's own file has the wires: nothing of them is read back)
      writeConnectivity();
      x.blank();
    }
    x.open("Settings", {{"version", "1.3"}});
    {
      const RouteSettings& rs = b.settings.route;
      std::vector<std::pair<std::string, std::string>> at = rs.other;  // (none: TopoR's own <Autoroute/>)
      if (rs.teardrops) at.emplace_back("teardrops", "on");
      x.emptyList("Autoroute", at);
    }
    {
      // (TopoR writes the one attribute while the rules of orientation are off)
      const LabelSettings& l = b.settings.labels;
      std::vector<std::pair<std::string, std::string>> at{{"rotateWithComp", onOff(l.rotateWithComp)}};
      if (l.useOrientRules || l.topHorzRotate || l.topVertRotate || l.bottomHorzRotate || l.bottomVertRotate) {
        at.emplace_back("useOrientRules", onOff(l.useOrientRules));
        at.emplace_back("topHorzRotate", onOff(l.topHorzRotate));
        at.emplace_back("topVertRotate", onOff(l.topVertRotate));
        at.emplace_back("bottomHorzRotate", onOff(l.bottomHorzRotate));
        at.emplace_back("bottomVertRotate", onOff(l.bottomVertRotate));
      }
      x.emptyList("Labels", at);
    }
    x.close();
    if (b.display) {
      x.blank();
      writeDisplay(*b.display);
    }
    // The filter of messages, when it is not as a new design has it (the settings of DRC and of the exports,
    // the other DialogSettings, are the program's).
    if (const MessageFilter& f = b.settings.messages; f != MessageFilter{}) {
      x.blank();
      x.open("DialogSettings", {{"version", "1.2"}});
      std::vector<std::pair<std::string, std::string>> at;
      if (f.mode != MessageFilter::Mode::Checked) at.emplace_back("showWarnings", f.mode == MessageFilter::Mode::All ? "ShowAll" : "ShowNothing");
      for (size_t i = 0; i < MessageFilter::kCodes.size(); ++i) at.emplace_back(std::format("W{}", MessageFilter::kCodes[i]), onOff(f.on[i]));
      if (f.clearanceBetweenComps) at.emplace_back("WClrnBtwComps", "on");
      if (f.clearanceInNet) at.emplace_back("WClrnBtwObjSameNet", "on");
      x.emptyList("MessageFilter", at);
      x.close();
    }
    if (more) {
      x.blank();
      more(x);
    }
    x.close();
    if (const std::string kept = meta ? std::string() : cutouts(); !kept.empty()) x.instruction(kCutoutsMark, kept);
    if (const std::string kept = ownCoppers(); !kept.empty()) x.instruction(kCoppersMark, kept);
    std::string out = "\xEF\xBB\xBF" + std::move(x).str();
    return out;
  }
};

}  // namespace

std::string writeFst(const Board& b) { return Writer(b).run(); }

std::string writeFstMeta(const Board& b, const std::function<void(xml::Writer&)>& more) { return Writer(b, true, more).run(); }

}  // namespace xr::io
