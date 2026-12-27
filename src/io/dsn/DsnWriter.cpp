// Specctra DSN writer. A component's image is the part as it lies unturned on the front: on the back it is mirrored
// about its vertical axis and then turned (the format's «mirror_first»), as in the model. Parts alike share an image.
#include <map>
#include <set>

#include "core/ZoneFill.h"
#include "io/BoardIO.h"
#include "io/dsn/DsnCommon.h"

namespace xr::io {

using sexpr::Node;

namespace {

// DSN coordinates in micrometres, Y up.
std::string u(double nm) { return sexpr::fmtNum(nm / 1000.0, 3); }
std::string uy(double nm) { return sexpr::fmtNum(-nm / 1000.0, 3); }

std::string dsnName(const std::string& s) {
  return s;  // quoting is handled by marking atoms as quoted
}

Node qatom(const std::string& s) { return Node::atom(dsnName(s), true); }

// From the board into the image of a component, in the DSN frame.
struct ImageFrame {
  const Board& b;
  const Component& c;
  bool back = c.side == Side::Bottom;
  Vec2 dir(Vec2 v) const {
    Vec2 q = Vec2{v.x, -v.y};
    if (c.angle != 0) q = q.rotated(-degToRad(c.angle));
    if (back) q.x = -q.x;
    return q;
  }
  Vec2 at(Vec2 p) const { return dir(p - c.pos.v()); }
  // The layer the image has for one of the board's: those of a part on the back are the other way round.
  LayerId layer(LayerId l) const { return back ? b.copperByIndex(b.copperCount() - 1 - b.layers[size_t(l)].copperIndex) : l; }
};
std::string ux(Vec2 v) { return sexpr::fmtNum(v.x / 1000.0, 3); }
std::string uv(Vec2 v) { return sexpr::fmtNum(v.y / 1000.0, 3); }

std::string padstackName(const ImageFrame& f, const Pad& p, std::map<std::string, Node>& stacks) {
  const Board& b = f.b;
  // Shape relative to the pad centre, in the frame of the image, the pad's turn in it already applied.
  Shape sh = p.shapeGeom();
  std::string key;
  std::vector<LayerId> layers;
  for (LayerId l : b.copperLayers())
    if (p.onLayer(l)) layers.push_back(f.layer(l));
  r::sort(layers, {}, [&](LayerId l) { return b.layers[size_t(l)].copperIndex; });
  const Vec2 c = p.pos.v();
  Polyline out;
  if (sh.kind == Shape::Kind::Point) {
    key = "c" + u(sh.r * 2);
  } else {
    for (Vec2 v : sh.outline(sh.r > 0 ? 20000 : 1)) out.push_back(f.dir(v - c));
    key = "p";
    for (Vec2 v : out) key += ":" + ux(v) + "," + uv(v);
  }
  std::string lkey;
  for (LayerId l : layers) lkey += std::to_string(l) + ".";
  std::string fullKey = key + "/" + lkey;
  auto it = stacks.find(fullKey);
  if (it != stacks.end()) return it->second.arg(0);
  std::string name = "PS" + std::to_string(stacks.size());
  Node ps = Node::list("padstack");
  ps.add(qatom(name));
  for (LayerId l : layers) {
    Node shape = Node::list("shape");
    if (sh.kind == Shape::Kind::Point) {
      Node g = Node::list("circle");
      g.add(qatom(b.layers[l].name));
      g.addAtom(u(sh.r * 2));
      shape.add(std::move(g));
    } else {
      Node g = Node::list("polygon");
      g.add(qatom(b.layers[l].name));
      g.addAtom("0");
      for (Vec2 v : out) {
        g.addAtom(ux(v));
        g.addAtom(uv(v));
      }
      shape.add(std::move(g));
    }
    ps.add(std::move(shape));
  }
  Node attach = Node::list("attach");
  attach.addAtom("off");
  ps.add(std::move(attach));
  stacks[fullKey] = ps;
  return name;
}

std::string viaName(const Board& b, Coord dia, Coord drill, LayerMask layers, std::map<std::string, Node>& stacks) {
  std::string name = dsn::viaName(b, dia, drill, layers);
  std::string key = "via/" + name;
  if (stacks.count(key)) return name;
  Node ps = Node::list("padstack");
  ps.add(qatom(name));
  for (LayerId l : b.copperLayers()) {
    if ((layers & b.allCopperMask()) && !((layers >> l) & 1)) continue;
    Node shape = Node::list("shape");
    Node g = Node::list("circle");
    g.add(qatom(b.layers[l].name));
    g.addAtom(u(double(dia)));
    shape.add(std::move(g));
    ps.add(std::move(shape));
  }
  Node attach = Node::list("attach");
  attach.addAtom("off");
  ps.add(std::move(attach));
  stacks[key] = ps;
  return name;
}

// (keepout "name" (polygon|circle|path layer ...)): a figure kept free on a layer («signal»: on all of them).
Node keepoutNode(const char* kind, const std::string& name, const std::string& layer, const Graphic& g) {
  Node n = Node::list(kind);
  n.add(qatom(name));
  const bool area = Keepout::isArea(g);
  if (area && g.kind == GraphicKind::Circle) {
    Node c = Node::list("circle");
    c.add(qatom(layer));
    c.addAtom(u(2 * (g.b - g.a).len()));
    c.addAtom(u(g.a.x));
    c.addAtom(uy(g.a.y));
    n.add(std::move(c));
    return n;
  }
  Node f = Node::list(area ? "polygon" : "path");
  f.add(qatom(layer));
  f.addAtom("0");
  Polyline pts = g.path();
  if (!pts.empty() && (area || g.closed())) pts.push_back(pts.front());
  for (Vec2 p : pts) {
    f.addAtom(u(p.x));
    f.addAtom(uy(p.y));
  }
  n.add(std::move(f));
  return n;
}

// The images of the components, those alike as one, and the name of each component's.
struct Images {
  std::vector<Node> nodes;
  std::vector<std::string> of;
};
Images imagesOf(const Board& b, std::map<std::string, Node>& stacks) {
  Images out;
  std::map<std::string, std::string> same;  // the footprint and what the image has in it -> its name
  std::set<std::string> names;
  for (const Component& c : b.components) {
    const ImageFrame f{b, c};
    std::vector<Node> items;
    std::set<std::string> used;
    for (int pi : c.pads) {
      const Pad& p = b.pads[size_t(pi)];
      const Vec2 at = f.at(p.pos.v());
      if (!p.copper) {
        // A hole and nothing more: kept free on every layer.
        if (p.drill <= 0) continue;
        Node hole = Node::list("keepout");
        hole.add(qatom(std::string(dsn::kHole) + p.number));
        Node circle = Node::list("circle");
        circle.add(qatom("signal"));
        for (const std::string& a : {u(double(p.drill)), ux(at), uv(at)}) circle.addAtom(a);
        hole.add(std::move(circle));
        items.push_back(std::move(hole));
        continue;
      }
      const std::string pin = p.number.empty() ? "~" : p.number;
      std::string uniq = pin;
      for (int k = 1; used.count(uniq); ++k) uniq = pin + "@" + std::to_string(k);
      used.insert(uniq);
      Node pn = Node::list("pin");
      pn.add(qatom(padstackName(f, p, stacks)));
      pn.add(qatom(uniq));
      pn.addAtom(ux(at));
      pn.addAtom(uv(at));
      items.push_back(std::move(pn));
    }
    Node image = Node::list("image");
    for (Node& n : items) image.add(std::move(n));
    std::string& name = same[c.footprint + "\n" + sexpr::writeSpecctra(image)];
    if (name.empty()) {
      const std::string base = c.footprint.empty() ? "IMG" : c.footprint;
      name = base;
      for (int k = 2; names.contains(name); ++k) name = base + "_" + std::to_string(k);
      names.insert(name);
      image.kids.insert(image.kids.begin() + 1, qatom(name));
      out.nodes.push_back(std::move(image));
    }
    out.of.push_back(name);
  }
  return out;
}

// A closed figure on a layer: (polygon layer 0 x y ...).
Node polygonNode(const std::string& layer, const Polyline& pts) {
  Node f = Node::list("polygon");
  f.add(qatom(layer));
  f.addAtom("0");
  for (size_t i = 0; i <= pts.size() && !pts.empty(); ++i) {
    f.addAtom(u(pts[i % pts.size()].x));
    f.addAtom(uy(pts[i % pts.size()].y));
  }
  return f;
}

}  // namespace

std::vector<std::string> dsn::imageNames(const Board& b) {
  std::map<std::string, Node> stacks;
  return imagesOf(b, stacks).of;
}

sexpr::Node dsn::placeNode(const Component& c, const std::string& name, const std::string& x, const std::string& y) {
  Node place = Node::list("place");
  place.add(qatom(name));
  place.addAtom(x);
  place.addAtom(y);
  place.addAtom(c.side == Side::Bottom ? "back" : "front");
  place.addAtom(sexpr::fmtNum(c.angle, 6));
  if (c.locked) {
    Node lock = Node::list("lock_type");
    lock.addAtom("position");
    place.add(std::move(lock));
  }
  if (!c.value.empty()) {
    Node pn = Node::list("PN");
    pn.add(qatom(c.value));
    place.add(std::move(pn));
  }
  return place;
}

std::string writeDsn(const Board& b) {
  Node root = Node::list("pcb");
  root.add(qatom(b.name.empty() ? "board" : b.name));
  Node parser = Node::list("parser");
  {
    Node sq = Node::list("string_quote");
    sq.addAtom("\"");
    parser.add(std::move(sq));
    Node sp = Node::list("space_in_quoted_tokens");
    sp.addAtom("on");
    parser.add(std::move(sp));
    Node hc = Node::list("host_cad");
    hc.add(qatom("XrTopoR"));
    parser.add(std::move(hc));
  }
  root.add(std::move(parser));
  Node res = Node::list("resolution");
  res.addAtom("um");
  res.addAtom("1000");
  root.add(std::move(res));
  Node unit = Node::list("unit");
  unit.addAtom("um");
  root.add(std::move(unit));

  std::map<std::string, Node> stacks;
  const NetClass& dc = b.netClasses.front();

  Node st = Node::list("structure");
  for (LayerId l : b.copperLayers()) {
    Node layer = Node::list("layer");
    layer.add(qatom(b.layers[l].name));
    Node type = Node::list("type");
    const Layer& L = b.layers[size_t(l)];
    type.addAtom(L.plane ? "power" : "signal");
    layer.add(std::move(type));
    if (L.plane && L.planeNet >= 0) {
      Node use = Node::list("use_net");
      use.add(qatom(b.nets[size_t(L.planeNet)].name));
      layer.add(std::move(use));
    }
    st.add(std::move(layer));
  }
  for (size_t i = 0; i < b.outline.size() && i < 1; ++i) {
    Node bd = Node::list("boundary");
    Node path = Node::list("path");
    path.addAtom("pcb");
    path.addAtom("0");
    for (auto& p : b.outline[i]) { path.addAtom(u(p.x)); path.addAtom(uy(p.y)); }
    if (!b.outline[i].empty()) { path.addAtom(u(b.outline[i][0].x)); path.addAtom(uy(b.outline[i][0].y)); }
    bd.add(std::move(path));
    st.add(std::move(bd));
  }
  // The cutouts of the board: kept free on every layer.
  if (const std::vector<int> depth = b.outlineDepth(); !depth.empty())
    for (size_t i = 0; i < b.outline.size(); ++i) {
      if (depth[i] % 2 == 0 || b.outline[i].size() < 3) continue;
      Graphic g;
      g.kind = GraphicKind::Poly;
      g.filled = true;
      g.pts = b.outline[i];
      st.add(keepoutNode("keepout", std::string(dsn::kCutout) + std::to_string(i), "signal", g));
    }
  // The copper areas to pour, what is cut out of them as their windows. (A plane layer's own is told by its net.)
  for (const Zone& z : b.zones) {
    if (z.net < 0 || z.alwaysCopper() || isPlaneZone(b, z)) continue;
    const Polyline outer = zoneContour(z);
    if (outer.size() < 3) continue;
    const std::string& layer = b.layers[size_t(z.layer)].name;
    Node plane = Node::list("plane");
    plane.add(qatom(b.nets[size_t(z.net)].name));
    plane.add(polygonNode(layer, outer));
    BBox box;
    for (Vec2 p : outer) box.add(p);
    for (const Keepout& k : b.keepouts) {
      if (!k.pour || !k.onLayer(z.layer)) continue;
      for (const Graphic& g : k.shape) {
        if (!Keepout::isArea(g)) continue;
        const Polyline cut = g.path();
        BBox at;
        for (Vec2 p : cut) at.add(p);
        if (cut.size() < 3 || at.minX > box.maxX || at.maxX < box.minX || at.minY > box.maxY || at.maxY < box.minY) continue;
        Node window = Node::list("window");
        window.add(polygonNode(layer, cut));
        plane.add(std::move(window));
      }
    }
    st.add(std::move(plane));
  }
  // The keepouts.
  for (size_t i = 0; i < b.keepouts.size(); ++i) {
    const Keepout& k = b.keepouts[i];
    if (k.pour) continue;
    const bool place = k.role == Keepout::Role::Place;
    const char* kind = place ? "place_keepout" : k.wires && k.vias ? "keepout" : k.wires ? "wire_keepout" : "via_keepout";
    std::vector<std::string> on;
    if (place && k.side != Side::None) on.push_back(b.layers[size_t(k.side == Side::Top ? b.topCopper() : b.bottomCopper())].name);
    else if (place || !k.layers) on.push_back("signal");
    else
      for (LayerId l : b.copperLayers())
        if (k.onLayer(l)) on.push_back(b.layers[size_t(l)].name);
    for (const std::string& layer : on)
      for (const Graphic& g : k.shape) st.add(keepoutNode(kind, std::string(dsn::kKeepout) + std::to_string(i), layer, g));
  }
  std::string defVia = viaName(b, dc.viaDiameter, dc.viaDrill, 0, stacks);
  Node via = Node::list("via");
  via.add(qatom(defVia));
  st.add(std::move(via));
  Node rule = Node::list("rule");
  {
    Node w = Node::list("width");
    w.addAtom(u(double(dc.trackWidth)));
    rule.add(std::move(w));
    Node c = Node::list("clearance");
    c.addAtom(u(double(dc.clearance)));
    rule.add(std::move(c));
  }
  st.add(std::move(rule));
  root.add(std::move(st));

  Node placement = Node::list("placement");
  Node library = Node::list("library");
  const std::vector<std::string> names = dsn::componentNames(b);
  Images images = imagesOf(b, stacks);
  std::map<std::string, std::vector<size_t>> placed;
  for (size_t ci = 0; ci < b.components.size(); ++ci) placed[images.of[ci]].push_back(ci);
  for (size_t ci = 0; ci < b.components.size(); ++ci) {
    const std::vector<size_t>& alike = placed[images.of[ci]];
    if (alike.front() != ci) continue;
    Node comp = Node::list("component");
    comp.add(qatom(images.of[ci]));
    for (size_t k : alike) {
      const Component& c = b.components[k];
      comp.add(dsn::placeNode(c, names[k], u(c.pos.v().x), uy(c.pos.v().y)));
    }
    placement.add(std::move(comp));
  }
  for (Node& image : images.nodes) library.add(std::move(image));
  root.add(std::move(placement));

  // Net class vias.
  std::vector<std::string> classVias;
  for (auto& nc : b.netClasses) classVias.push_back(viaName(b, nc.viaDiameter, nc.viaDrill, 0, stacks));
  for (auto& v : b.vias) viaName(b, v.diameter, v.drill, v.layers, stacks);
  for (auto& [k, ps] : stacks) library.add(ps);
  root.add(std::move(library));

  Node network = Node::list("network");
  std::map<int, std::vector<std::string>> netPins;
  for (size_t ci = 0; ci < b.components.size(); ++ci) {
    const Component& c = b.components[ci];
    std::set<std::string> used;
    for (int pi : c.pads) {
      const Pad& p = b.pads[pi];
      if (!p.copper) continue;
      std::string pin = p.number.empty() ? "~" : p.number;
      std::string uniq = pin;
      for (int k = 1; used.count(uniq); ++k) uniq = pin + "@" + std::to_string(k);
      used.insert(uniq);
      if (p.net >= 0) netPins[p.net].push_back(names[ci] + sexpr::kPinOf + uniq);
    }
  }
  for (auto& [net, pins] : netPins) {
    Node n = Node::list("net");
    n.add(qatom(b.nets[net].name));
    Node ps = Node::list("pins");
    for (auto& p : pins) ps.add(qatom(p));
    n.add(std::move(ps));
    network.add(std::move(n));
  }
  for (size_t ci = 0; ci < b.netClasses.size(); ++ci) {
    const NetClass& nc = b.netClasses[ci];
    Node cls = Node::list("class");
    cls.add(qatom(nc.name));
    for (size_t ni = 0; ni < b.nets.size(); ++ni)
      if (b.nets[ni].netClass == int(ci) && netPins.count(int(ni))) cls.add(qatom(b.nets[ni].name));
    Node circ = Node::list("circuit");
    Node uv = Node::list("use_via");
    uv.add(qatom(classVias[ci]));
    circ.add(std::move(uv));
    cls.add(std::move(circ));
    Node r = Node::list("rule");
    Node w = Node::list("width");
    w.addAtom(u(double(nc.trackWidth)));
    r.add(std::move(w));
    Node c = Node::list("clearance");
    c.addAtom(u(double(nc.clearance)));
    r.add(std::move(c));
    cls.add(std::move(r));
    network.add(std::move(cls));
  }
  root.add(std::move(network));

  Node wiring = Node::list("wiring");
  for (const auto& t : b.tracks) {
    if (t.net < 0) continue;
    auto pts = t.path(kArcChordTol);
    Node w = Node::list("wire");
    Node path = Node::list("path");
    path.add(qatom(b.layers[t.layer].name));
    path.addAtom(u(double(t.width)));
    for (auto& p : pts) { path.addAtom(u(p.x)); path.addAtom(uy(p.y)); }
    w.add(std::move(path));
    Node net = Node::list("net");
    net.add(qatom(b.nets[t.net].name));
    w.add(std::move(net));
    wiring.add(std::move(w));
  }
  for (const auto& v : b.vias) {
    if (v.net < 0) continue;
    Node n = Node::list("via");
    n.add(qatom(viaName(b, v.diameter, v.drill, v.layers, stacks)));
    n.addAtom(u(v.pos.v().x));
    n.addAtom(uy(v.pos.v().y));
    Node net = Node::list("net");
    net.add(qatom(b.nets[v.net].name));
    n.add(std::move(net));
    wiring.add(std::move(n));
  }
  // Copper as it is drawn: a figure among the wires, of its net or of none.
  for (const Zone& z : b.zones) {
    if (!z.alwaysCopper()) continue;
    const Polyline outer = zoneContour(z);
    if (outer.size() < 3) continue;
    Node w = Node::list("wire");
    w.add(polygonNode(b.layers[size_t(z.layer)].name, outer));
    if (z.net >= 0) {
      Node net = Node::list("net");
      net.add(qatom(b.nets[size_t(z.net)].name));
      w.add(std::move(net));
    }
    Node type = Node::list("type");
    type.addAtom("protect");
    w.add(std::move(type));
    wiring.add(std::move(w));
  }
  root.add(std::move(wiring));
  return sexpr::writeSpecctra(root) + "\n";
}

}  // namespace xr::io
