// Specctra DSN reader (as exported by KiCad, P-CAD, Altium...).
#include <algorithm>
#include <cstdlib>
#include <map>

#include "core/Padstack.h"
#include "core/ZoneFill.h"
#include "io/BoardIO.h"
#include "io/dsn/DsnCommon.h"

namespace xr::io {

using sexpr::Node;

namespace {

struct PadstackDef {
  PadShape shape;
  Vec2 offset;      // shape centre offset (DSN frame, Y up)
  LayerMask layers = 0;
  bool allLayers = false;
  bool topOnly = false, bottomOnly = false;
};

struct ImagePin {
  std::string padstack;
  std::string name;
  Vec2 pos;  // DSN frame
  double rotate = 0;
};

struct Image {
  std::vector<ImagePin> pins;
  std::vector<const Node*> keepouts;
  std::vector<Polyline> outlines;  // DSN frame
};

struct Reader {
  Board& b;
  std::vector<std::string> padStackNames;  // the source's pad stack / style of each pad
  double s = 1000;  // nm per coordinate unit
  std::map<std::string, PadstackDef> padstacks;
  std::map<std::string, Image> images;
  std::map<std::string, int> pinToPad;  // "REF-PIN" -> pad index
  std::vector<std::string> viaNames;

  explicit Reader(Board& board) : b(board) {}

  Vec2 pt(double x, double y) const { return {x * s, -y * s}; }  // DSN -> internal

  LayerId layerByName(const std::string& n) {
    LayerId id = b.findLayer(n);
    if (id >= 0 && b.layers[id].kind == LayerKind::Copper) return id;
    return -1;
  }

  static bool keepoutKind(const Node& n) {
    return n.is("keepout") || n.is("wire_keepout") || n.is("via_keepout") || n.is("place_keepout");
  }
  // The figures of a keepout, their points put on the board by `at`; and its layer («signal», «pcb»: all).
  template <class At>
  std::vector<Graphic> keepoutFigures(const Node& n, At&& at, std::string& layer) const {
    auto f = r::find_if(n.kids, [](const Node& k) { return k.is("polygon") || k.is("circle") || k.is("rect") || k.is("path"); });
    if (f == n.kids.end()) return {};
    layer = f->arg(0);
    Graphic g;
    if (f->is("circle")) {
      g.kind = GraphicKind::Circle;
      g.filled = true;
      g.a = at(Vec2{f->num(2), f->num(3)});
      g.b = g.a + Vec2{f->num(1) * s / 2, 0};
      return {g};
    }
    if (f->is("rect")) {
      for (auto [x, y] : {std::pair{1, 2}, {3, 2}, {3, 4}, {1, 4}}) g.pts.push_back(at(Vec2{f->num(size_t(x)), f->num(size_t(y))}));
    } else {
      for (size_t i = 3; i < f->argc(); i += 2) g.pts.push_back(at(Vec2{f->num(i - 1), f->num(i)}));
      const bool closed = g.pts.size() > 2 && (g.pts.front() - g.pts.back()).len() < 1;
      if (closed) g.pts.pop_back();
      if (f->is("path") && !closed) {
        std::vector<Graphic> lines;
        for (size_t i = 1; i < g.pts.size(); ++i) {
          Graphic l;
          l.a = g.pts[i - 1], l.b = g.pts[i];
          lines.push_back(std::move(l));
        }
        return lines;
      }
    }
    if (g.pts.size() < 3) return {};
    g.kind = GraphicKind::Poly;
    g.filled = !f->is("path");
    return {g};
  }
  std::map<std::string, size_t> keepoutOf;  // the program's own names -> into b.keepouts
  std::vector<Graphic> cutouts;
  template <class At>
  void readKeepout(const Node& n, At&& at, bool back = false) {
    std::string layer;
    const std::vector<Graphic> figures = keepoutFigures(n, at, layer);
    if (figures.empty()) return;
    const std::string& name = n.arg(0);
    if (name.starts_with(dsn::kCutout)) {
      cutouts.push_back(figures.front());
      return;
    }
    Keepout k;
    k.role = n.is("place_keepout") ? Keepout::Role::Place : Keepout::Role::Route;
    k.wires = !n.is("via_keepout");
    k.vias = !n.is("wire_keepout");
    if (LayerId l = layerByName(layer); l >= 0) {
      if (back) l = b.copperByIndex(b.copperCount() - 1 - b.layers[size_t(l)].copperIndex);
      if (k.role == Keepout::Role::Place) k.side = b.layers[size_t(l)].side;
      else k.layers = LayerMask(1) << l;
    } else if (layer != "signal" && layer != "pcb" && layer != "power") {
      return;  // on a layer that is not of the copper
    }
    k.shape = figures;
    if (name.starts_with(dsn::kKeepout)) {
      auto [it, fresh] = keepoutOf.try_emplace(name, b.keepouts.size());
      if (!fresh) {
        Keepout& one = b.keepouts[it->second];
        if (one.layers) one.layers |= k.layers;
        for (const Graphic& g : figures)
          if (!r::contains(one.shape, g)) one.shape.push_back(g);
        return;
      }
    }
    b.keepouts.push_back(std::move(k));
  }

  // The nets of the copper areas and of the plane layers, told before the nets themselves are read.
  std::vector<std::pair<LayerId, std::string>> planeNets;
  std::vector<std::string> zoneNets;  // of b.zones

  // The polygon of a figure («rect» too) on a copper layer; empty: it is none.
  Polyline areaOf(const Node& n, LayerId& l) const {
    std::string layer;
    const std::vector<Graphic> figures = keepoutFigures(n, [&](Vec2 p) { return pt(p.x, p.y); }, layer);
    l = b.findLayer(layer);
    if (figures.size() != 1 || !figures[0].closed() || l < 0 || b.layers[size_t(l)].kind != LayerKind::Copper) return {};
    return figures[0].path();
  }

  // (plane net (polygon ...) (window (polygon ...)) ...): an area to pour, its windows cut out of the pours there.
  void readPlane(const Node& n) {
    Zone z;
    z.outline = areaOf(n, z.layer);
    if (z.outline.size() < 3) return;
    for (const Node* w : n.findAll("window")) {
      LayerId l = -1;
      Graphic g;
      g.kind = GraphicKind::Poly;
      g.filled = true;
      g.pts = areaOf(*w, l);
      if (g.pts.size() < 3) continue;
      Keepout k;
      k.pour = true;
      k.wires = k.vias = false;
      k.layers = LayerMask(1) << z.layer;
      k.shape = {std::move(g)};
      if (!r::contains(b.keepouts, k)) b.keepouts.push_back(std::move(k));
    }
    b.zones.push_back(std::move(z));
    zoneNets.push_back(n.arg(0));
  }

  void readStructure(const Node& st) {
    auto layers = st.findAll("layer");
    for (size_t i = 0; i < layers.size(); ++i) {
      Side side = i == 0 ? Side::Top : (i + 1 == layers.size() ? Side::Bottom : Side::None);
      const LayerId l = b.addLayer(layers[i]->arg(0), LayerKind::Copper, side);
      const Node* type = layers[i]->find("type");
      if (!type || type->arg(0) != "power") continue;
      b.layers[size_t(l)].plane = true;
      if (const Node* use = layers[i]->find("use_net")) planeNets.push_back({l, use->arg(0)});
    }
    LayerId edge = b.addLayer("Edge", LayerKind::Edge, Side::None);
    // Beside the board's own contour («pcb») a file may tell where the wires may go («signal»): that is no edge of the
    // board — on its layer it would be a cutout when the contour is built anew or the board is written as KiCad's.
    const auto boundaries = st.findAll("boundary");
    const bool pcb = r::any_of(boundaries, [](const Node* bd) { return r::any_of(bd->kids, [](const Node& k) { return k.isList && k.arg(0) == "pcb"; }); });
    for (auto* bd : boundaries) {
      for (auto& k : bd->kids) {
        if (pcb && k.isList && k.arg(0) != "pcb") continue;
        if (k.is("path") || k.is("polygon")) {
          Graphic g;
          g.kind = GraphicKind::Poly;
          g.layer = edge;
          for (size_t i = 2; i + 1 < k.kids.size(); i += 2) g.pts.push_back(pt(k.num(i), k.num(i + 1)));
          if (g.pts.size() >= 2 && (g.pts.front() - g.pts.back()).len() < 1) g.pts.pop_back();
          b.graphics.push_back(g);
        } else if (k.is("rect")) {
          Graphic g;
          g.kind = GraphicKind::Rect;
          g.layer = edge;
          g.a = pt(k.num(1), k.num(2));
          g.b = pt(k.num(3), k.num(4));
          b.graphics.push_back(g);
        }
      }
    }
    for (auto& k : st.kids)
      if (keepoutKind(k)) readKeepout(k, [&](Vec2 p) { return pt(p.x, p.y); });
      else if (k.is("plane")) readPlane(k);
    if (const Node* rule = st.find("rule")) {
      NetClass& d = b.netClasses[0];
      if (auto* w = rule->find("width")) d.trackWidth = Coord(w->num(0) * s);
      if (auto* c = rule->find("clearance")) d.clearance = Coord(c->num(0) * s);
    }
    for (auto* v : st.findAll("via"))
      for (size_t i = 0; i < v->argc(); ++i) viaNames.push_back(v->arg(i));
  }

  void readPadstack(const Node& ps) {
    PadstackDef d;
    std::string name = ps.arg(0);
    d.allLayers = name.find("[A]") != std::string::npos;
    d.topOnly = name.find("[T]") != std::string::npos;
    d.bottomOnly = name.find("[B]") != std::string::npos;
    bool haveShape = false;
    for (auto* sh : ps.findAll("shape")) {
      if (sh->kids.size() < 2 || !sh->kids[1].isList) continue;
      const Node& g = sh->kids[1];
      LayerId l = layerByName(g.arg(0));
      if (g.arg(0) == "signal") d.allLayers = true;
      if (l >= 0) d.layers |= LayerMask(1) << l;
      if (haveShape) continue;
      haveShape = true;
      if (g.is("circle")) {
        d.shape.kind = PadShapeKind::Circle;
        d.shape.w = d.shape.h = Coord(g.num(1) * s);
        d.offset = {g.num(2), g.num(3)};
      } else if (g.is("rect")) {
        double x1 = g.num(1), y1 = g.num(2), x2 = g.num(3), y2 = g.num(4);
        d.shape.kind = PadShapeKind::Rect;
        d.shape.w = Coord(std::abs(x2 - x1) * s);
        d.shape.h = Coord(std::abs(y2 - y1) * s);
        d.offset = {(x1 + x2) / 2, (y1 + y2) / 2};
      } else if (g.is("path") || g.is("qarc")) {
        double w = g.num(1);
        double x1 = g.num(2), y1 = g.num(3), x2 = g.num(4, x1), y2 = g.num(5, y1);
        double len = std::hypot(x2 - x1, y2 - y1);
        d.offset = {(x1 + x2) / 2, (y1 + y2) / 2};
        if (len < 1e-9) {
          d.shape.kind = PadShapeKind::Circle;
          d.shape.w = d.shape.h = Coord(w * s);
        } else {
          d.shape.kind = PadShapeKind::Oval;
          bool horiz = std::abs(x2 - x1) >= std::abs(y2 - y1);
          d.shape.w = Coord((horiz ? len + w : w) * s);
          d.shape.h = Coord((horiz ? w : len + w) * s);
        }
      } else if (g.is("polygon")) {
        d.shape.kind = PadShapeKind::Polygon;
        BBox bb;
        for (size_t i = 2; i + 1 < g.kids.size(); i += 2) {
          Vec2 p{g.num(i), g.num(i + 1)};
          d.shape.poly.push_back(p);  // DSN frame for now, converted per pin
          bb.add(p);
        }
        if (d.shape.poly.size() >= 2 && (d.shape.poly.front() - d.shape.poly.back()).len() < 1e-9)
          d.shape.poly.pop_back();
        d.shape.w = Coord(bb.width() * s);
        d.shape.h = Coord(bb.height() * s);
      }
    }
    padstacks[name] = d;
  }

  void readLibrary(const Node& lib) {
    for (auto* ps : lib.findAll("padstack")) readPadstack(*ps);
    for (auto* im : lib.findAll("image")) {
      Image img;
      for (auto* p : im->findAll("pin")) {
        ImagePin ip;
        // (pin ps (rotate r) name x y), and with the angle at the end, as TopoR writes it.
        std::vector<const Node*> words;
        for (const Node& k : p->kids | v::drop(1))
          if (!k.isList) words.push_back(&k);
          else if (k.is("rotate")) ip.rotate = k.num(0);
        auto word = [&](size_t i) { return i < words.size() ? words[i]->text : std::string(); };
        ip.padstack = word(0);
        ip.name = word(1);
        // (strtod: a word where a number should be reads as 0, as Node::num does)
        ip.pos = {std::strtod(word(2).c_str(), nullptr), std::strtod(word(3).c_str(), nullptr)};
        img.pins.push_back(ip);
      }
      for (auto& k : im->kids)
        if (keepoutKind(k)) img.keepouts.push_back(&k);
      for (auto* o : im->findAll("outline")) {
        if (o->kids.size() < 2 || !o->kids[1].isList) continue;
        const Node& g = o->kids[1];
        Polyline pl;
        if (g.is("path") || g.is("polygon"))
          for (size_t i = 2; i + 1 < g.kids.size(); i += 2) pl.push_back({g.num(i), g.num(i + 1)});
        else if (g.is("rect"))
          pl = {{g.num(1), g.num(2)}, {g.num(3), g.num(2)}, {g.num(3), g.num(4)}, {g.num(1), g.num(4)}, {g.num(1), g.num(2)}};
        if (pl.size() >= 2) img.outlines.push_back(pl);
      }
      images[im->arg(0)] = std::move(img);
    }
  }

  void readPlacement(const Node& pl) {
    LayerId silkTop = b.addLayer("SilkTop", LayerKind::Silk, Side::Top);
    LayerId silkBot = b.addLayer("SilkBottom", LayerKind::Silk, Side::Bottom);
    auto cu = b.copperLayers();
    for (auto* comp : pl.findAll("component")) {
      auto imgIt = images.find(comp->arg(0));
      if (imgIt == images.end()) continue;
      const Image& img = imgIt->second;
      for (auto* place : comp->findAll("place")) {
        Component c;
        c.ref = place->arg(0);
        c.footprint = comp->arg(0);
        Vec2 o{place->num(1), place->num(2)};
        bool back = place->arg(3) == "back";
        double rot = place->num(4);
        if (auto* pn = place->find("PN")) c.value = pn->arg(0);
        c.side = back ? Side::Bottom : Side::Top;
        c.pos = Point(pt(o.x, o.y));
        c.angle = std::fmod(rot + 360.0, 360.0);
        c.locked = place->find("lock_type") != nullptr;
        // Image point (DSN frame) -> internal absolute point.
        auto tr = [&](Vec2 p) {
          if (back) p.x = -p.x;
          Vec2 r = p.rotated(degToRad(rot));
          return pt(o.x + r.x, o.y + r.y);
        };
        int ci = int(b.components.size());
        for (auto& ol : img.outlines) {
          for (size_t i = 1; i < ol.size(); ++i) {
            Graphic g;
            g.kind = GraphicKind::Line;
            g.layer = back ? silkBot : silkTop;
            g.a = tr(ol[i - 1]);
            g.b = tr(ol[i]);
            g.width = mmToNm(0.12);
            c.graphics.push_back(g);
          }
        }
        b.components.push_back(c);
        for (const Node* k : img.keepouts) {
          if (!k->arg(0).starts_with(dsn::kHole)) {
            readKeepout(*k, tr, back);
            continue;
          }
          // A hole with no copper, as the program writes it.
          std::string layer;
          const std::vector<Graphic> figures = keepoutFigures(*k, tr, layer);
          if (figures.empty() || figures[0].kind != GraphicKind::Circle) continue;
          const Graphic* g = &figures[0];
          Pad p;
          p.component = ci;
          p.number = k->arg(0).substr(dsn::kHole.size());
          p.pos = Point(g->a);
          p.drill = p.shape.w = p.shape.h = Coord(std::llround(2 * (g->b - g->a).len()));
          p.plated = false;
          p.localPos = Point(rotateBoard(g->a - c.pos.v(), -c.angle));
          p.angle = c.angle;
          b.components[size_t(ci)].pads.push_back(int(b.pads.size()));
          b.pads.push_back(std::move(p));
        }
        for (auto& ip : img.pins) {
          auto psIt = padstacks.find(ip.padstack);
          if (psIt == padstacks.end()) continue;
          const PadstackDef& ps = psIt->second;
          Pad p;
          p.component = ci;
          std::string num = ip.name;
          if (auto at = num.find('@'); at != std::string::npos) num = num.substr(0, at);
          p.number = num;
          p.shape = ps.shape;
          // Pad centre in image frame includes the padstack shape offset (rotated with the pin).
          Vec2 local = ip.pos + ps.offset.rotated(degToRad(ip.rotate));
          Vec2 abs = tr(local);
          double padAngle = back ? rot - ip.rotate : rot + ip.rotate;
          p.pos = Point(abs);
          p.angle = std::fmod(padAngle + 720.0, 360.0);
          if (p.shape.kind == PadShapeKind::Polygon) {
            for (auto& v : p.shape.poly) {
              Vec2 q = v - ps.offset;
              if (back) q.x = -q.x;
              v = {q.x * s, -q.y * s};
            }
          }
          // Copper layers, mirrored for back-side parts.
          LayerMask m = ps.layers;
          if (ps.allLayers) m = b.allCopperMask();
          else if (back) {
            LayerMask mm = 0;
            for (size_t k = 0; k < cu.size(); ++k)
              if ((m >> cu[k]) & 1) mm |= LayerMask(1) << cu[cu.size() - 1 - k];
            m = mm;
          }
          if (!m) m = LayerMask(1) << (back ? cu.back() : cu.front());
          p.copper = m;
          if (ps.allLayers || m == b.allCopperMask()) {
            double sz = double(std::min(p.shape.w, p.shape.h));
            p.drill = Coord(std::max(sz * 0.55, double(mmToNm(0.3))));  // DSN carries no drill sizes
          }
          p.localPos = Point(rotateBoard(abs - c.pos.v(), -c.angle));
          p.localAngle = p.angle - c.angle;
          b.pads.push_back(p);
          padStackNames.resize(b.pads.size());
          padStackNames.back() = ip.padstack;
          int pi = int(b.pads.size() - 1);
          b.components[ci].pads.push_back(pi);
          pinToPad[c.ref + "-" + ip.name] = pi;
        }
      }
    }
  }

  void readNetwork(const Node& nw) {
    for (auto* n : nw.findAll("net")) {
      int net = b.addNet(n->arg(0));
      if (const Node* pins = n->find("pins"))
        for (size_t i = 0; i < pins->argc(); ++i) {
          auto it = pinToPad.find(pins->arg(i));
          if (it != pinToPad.end()) b.pads[it->second].net = net;
        }
    }
    for (auto* c : nw.findAll("class")) {
      NetClass nc = b.netClasses[0];
      nc.name = c->arg(0);
      if (const Node* rule = c->find("rule")) {
        if (auto* w = rule->find("width")) nc.trackWidth = Coord(w->num(0) * s);
        if (auto* cl = rule->find("clearance")) nc.clearance = Coord(cl->num(0) * s);
      }
      if (const Node* circ = c->find("circuit"))
        if (const Node* uv = circ->find("use_via")) applyVia(nc, uv->arg(0));
      int ci = b.findNetClass(nc.name);
      if (ci < 0) { b.netClasses.push_back(nc); ci = int(b.netClasses.size() - 1); }
      else b.netClasses[ci] = nc;
      for (size_t i = 1; i < c->kids.size(); ++i) {
        if (c->kids[i].isList) continue;
        int net = b.findNet(c->kids[i].text);
        if (net >= 0) b.nets[net].netClass = ci;
      }
    }
  }

  void netsOfPlanes() {
    for (size_t i = 0; i < zoneNets.size(); ++i) b.zones[i].net = b.addNet(zoneNets[i]);
    for (const auto& [l, net] : planeNets) b.layers[size_t(l)].planeNet = b.addNet(net);
    // A plane layer that names no net has that of the area on it.
    for (const Zone& z : b.zones)
      if (Layer& L = b.layers[size_t(z.layer)]; L.plane && L.planeNet < 0) L.planeNet = z.net;
  }

  void applyVia(NetClass& nc, const std::string& name) {
    auto it = padstacks.find(name);
    if (it != padstacks.end()) nc.viaDiameter = it->second.shape.w;
    // KiCad names vias "Via[0-1]_600:300_um" / "Jumper_1400:700_um" -> drill after ':'
    auto colon = name.find(':');
    if (colon != std::string::npos) {
      double d = std::atof(name.c_str() + colon + 1);
      if (d > 0) nc.viaDrill = Coord(d * (name.find("_um") != std::string::npos ? 1000.0 : s));
    } else {
      nc.viaDrill = nc.viaDiameter / 2;
    }
  }

  void readWiring(const Node& w) {
    for (auto* wire : w.findAll("wire")) {
      const Node* path = wire->find("path");
      if (!path) {
        // A figure of copper as it is drawn.
        Zone z;
        z.outline = areaOf(*wire, z.layer);
        if (z.outline.size() < 3) continue;
        if (const Node* net = wire->find("net")) z.net = b.findNet(net->arg(0));
        z.solid = true;
        refreshSolidZone(z);
        b.zones.push_back(std::move(z));
        continue;
      }
      LayerId l = layerByName(path->arg(0));
      if (l < 0) continue;
      Coord width = Coord(path->num(1) * s);
      const Node* net = wire->find("net");
      int ni = net ? b.findNet(net->arg(0)) : kNoNet;
      for (size_t i = 3; i + 3 < path->kids.size(); i += 2) {
        Track t;
        t.a = Point(pt(path->num(i - 1), path->num(i)));
        t.b = Point(pt(path->num(i + 1), path->num(i + 2)));
        t.width = width;
        t.layer = l;
        t.net = ni;
        b.tracks.push_back(t);
      }
    }
    for (auto* via : w.findAll("via")) {
      Via v;
      v.pos = Point(pt(via->num(1), via->num(2)));
      auto it = padstacks.find(via->arg(0));
      NetClass tmp = b.netClasses[0];
      applyVia(tmp, via->arg(0));
      v.diameter = it != padstacks.end() ? it->second.shape.w : tmp.viaDiameter;
      v.drill = tmp.viaDrill;
      v.layers = it != padstacks.end() && it->second.layers && !it->second.allLayers ? it->second.layers : b.allCopperMask();
      const Node* net = via->find("net");
      v.net = net ? b.findNet(net->arg(0)) : kNoNet;
      b.vias.push_back(v);
    }
  }
};

}  // namespace

Result<BoardPtr> readDsn(const std::string& text, const std::string& path) {
  sexpr::ParseOptions opt;
  opt.dsnQuoting = opt.joinedTokens = true;
  auto tree = std::make_shared<Node>(sexpr::parse(text, opt));
  if (tree->kids.empty() || !(tree->kids[0].is("pcb") || tree->kids[0].is("PCB"))) {
    return std::unexpected(std::string("not a Specctra DSN file"));
  }
  const Node& root = tree->kids[0];
  auto b = std::make_unique<Board>();
  b->name = root.arg(0);
  Reader r(*b);
  r.s = dsn::coordScale(root, 1000);
  b->designUnitNm = r.s;
  if (const Node* st = root.find("structure")) r.readStructure(*st);
  if (b->copperCount() == 0) {
    b->addLayer("Top", LayerKind::Copper, Side::Top);
    b->addLayer("Bottom", LayerKind::Copper, Side::Bottom);
  }
  if (const Node* lib = root.find("library")) r.readLibrary(*lib);
  if (const Node* pl = root.find("placement")) r.readPlacement(*pl);
  if (const Node* nw = root.find("network")) r.readNetwork(*nw);
  r.netsOfPlanes();
  if (!r.viaNames.empty()) {
    for (auto& nc : b->netClasses)
      if (nc.name == "Default") r.applyVia(nc, r.viaNames.front());
  }
  if (const Node* w = root.find("wiring")) r.readWiring(*w);
  buildPadstacksFromPads(*b, r.padStackNames);
  buildOutline(*b, b->findLayer("Edge"));
  if (b->outline.size() > 1) b->outline.resize(1);
  for (Graphic& g : r.cutouts) {
    if (g.pts.size() < 3) continue;
    b->outline.push_back(g.pts);
    g.layer = b->findLayer("Edge");
    g.filled = false;
    b->graphics.push_back(std::move(g));
  }
  addPlaneZones(*b);
  auto src = std::make_shared<SourceDoc>();
  src->format = SourceDoc::Format::Dsn;
  src->path = path;
  src->tree = tree;
  b->source = src;
  b->rebuildNetIndex();
  return b;
}

}  // namespace xr::io
