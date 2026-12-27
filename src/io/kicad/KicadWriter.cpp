// KiCad .kicad_pcb writer. When the board was loaded from KiCad the original tree is patched
// (placement updated, routing replaced) so everything we do not model survives the round trip.
#include <algorithm>
#include <boost/json.hpp>
#include <cmath>
#include <map>
#include <set>

#include "core/ZoneFill.h"
#include "io/BoardIO.h"
#include "io/kicad/ZonePen.h"
#include "io/sexpr/SExpr.h"

namespace xr::io {

using sexpr::Node;

namespace {

constexpr int kWritten = 20240108;  // the version of a file written anew: KiCad 8

std::string mmS(double nm) { return sexpr::fmtNum(nm / kNmPerMm, 6); }

Node xyNode(const char* head, Vec2 p) {
  Node n = Node::list(head);
  n.addAtom(mmS(p.x));
  n.addAtom(mmS(p.y));
  return n;
}

Node numNode(const char* head, double nm) {
  Node n = Node::list(head);
  n.addAtom(mmS(nm));
  return n;
}

Node strNode(const char* head, const std::string& s) {
  Node n = Node::list(head);
  n.addAtom(s, true);
  return n;
}

struct NetStyle {
  bool numeric = false;  // KiCad <= 8 uses (net <code>) references
  std::map<std::string, int> codes;
};

// Pads carry (net <code> "<name>"), tracks and vias only (net <code>) in the numeric style.
Node netNode(const Board& b, const NetStyle& st, int net, bool withName = false) {
  Node n = Node::list("net");
  std::string name = net >= 0 && net < int(b.nets.size()) ? b.nets[net].name : "";
  if (st.numeric) {
    auto it = st.codes.find(name);
    n.addAtom(std::to_string(it == st.codes.end() ? 0 : it->second));
    if (withName) n.addAtom(name, true);
  } else {
    n.addAtom(name, true);
  }
  return n;
}

std::string uuidFor(size_t i, int kind) {
  char buf[64];
  std::snprintf(buf, sizeof buf, "58a7%04x-0000-4000-8000-%012zx", kind & 0xffff, i);
  return buf;
}

void appendRouting(const Board& b, const NetStyle& st, Node& root) {
  for (size_t i = 0; i < b.tracks.size(); ++i) {
    const Track& t = b.tracks[i];
    Node n = Node::list(t.isArc() ? "arc" : "segment");
    n.add(xyNode("start", t.a.v()));
    if (t.isArc()) n.add(xyNode("mid", t.mid->v()));
    n.add(xyNode("end", t.b.v()));
    n.add(numNode("width", double(t.width)));
    if (t.locked) n.add(strNode("locked", "yes")).kids[1].quoted = false;
    n.add(strNode("layer", b.layers[t.layer].name));
    n.add(netNode(b, st, t.net));
    n.add(strNode("uuid", uuidFor(i, t.isArc() ? 2 : 1)));
    root.add(std::move(n));
  }
  for (size_t i = 0; i < b.vias.size(); ++i) {
    const Via& v = b.vias[i];
    Node n = Node::list("via");
    n.add(xyNode("at", v.pos.v()));
    n.add(numNode("size", double(v.diameter)));
    n.add(numNode("drill", double(v.drill)));
    if (v.locked) n.add(strNode("locked", "yes")).kids[1].quoted = false;
    Node ls = Node::list("layers");
    auto cu = b.copperLayers();
    LayerId first = -1, last = -1;
    for (LayerId l : cu)
      if (v.onLayer(l)) { if (first < 0) first = l; last = l; }
    if (first < 0) { first = b.topCopper(); last = b.bottomCopper(); }
    // Not through the whole board: said by the word (without it KiCad drills the via through).
    if (first != b.topCopper() || last != b.bottomCopper()) n.kids.insert(n.kids.begin() + 1, Node::atom("blind"));
    ls.addAtom(b.layers[first].name, true);
    ls.addAtom(b.layers[last].name, true);
    n.add(std::move(ls));
    n.add(netNode(b, st, v.net));
    n.add(strNode("uuid", uuidFor(i, 3)));
    root.add(std::move(n));
  }
}

// The pour as the polygons of KiCad 5, which draws them with a pen of the least width.
std::vector<Polyline> underPen(const Zone& z) { return grownFill(z, -double(z.minWidth > 0 ? z.minWidth : mmToNm(0.2)) / 2); }

Node noPen() {
  Node n = Node::list("filled_areas_thickness");
  n.addAtom("no");
  return n;
}

void appendZone(const Board& b, const NetStyle& st, Node& root, size_t zi, int version) {
  const Zone& z = b.zones[zi];
  // (A stripe of copper: KiCad's areas are polygons — the stripe's contour.)
  const Polyline outline = z.open() ? zoneContour(z) : z.outline;
  if (outline.size() < 3) return;
  Node n = Node::list("zone");
  n.add(netNode(b, st, z.net));
  n.add(strNode("net_name", z.net >= 0 ? b.nets[z.net].name : ""));
  n.add(strNode("layer", b.layers[z.layer].name));
  n.add(strNode("uuid", uuidFor(zi, 5)));
  if (!z.name.empty()) n.add(strNode("name", z.name));
  Node hatch = Node::list("hatch");
  hatch.addAtom("edge");
  hatch.addAtom("0.5");
  n.add(std::move(hatch));
  if (z.priority > 0) {
    Node pr = Node::list("priority");
    pr.addAtom(std::to_string(z.priority));
    n.add(std::move(pr));
  }
  Node cp = Node::list("connect_pads");
  if (z.pads.connection == PadConnection::Solid) cp.addAtom("yes");
  else if (z.pads.connection == PadConnection::None) cp.addAtom("no");
  cp.add(numNode("clearance", double(b.zoneClearance(z))));
  n.add(std::move(cp));
  n.add(numNode("min_thickness", double(z.minWidth > 0 ? z.minWidth : mmToNm(0.2))));
  if (penKnown(version)) n.add(noPen());
  Node fill = Node::list("fill");
  fill.addAtom("yes");
  fill.add(numNode("thermal_gap", double(z.pads.gap > 0 ? z.pads.gap : mmToNm(0.5))));
  fill.add(numNode("thermal_bridge_width", double(z.pads.spoke > 0 ? z.pads.spoke : mmToNm(0.5))));
  n.add(std::move(fill));
  Node poly = Node::list("polygon");
  Node pts = Node::list("pts");
  for (auto& p : outline) pts.add(xyNode("xy", p));
  poly.add(std::move(pts));
  n.add(std::move(poly));
  for (auto& f : penKnown(version) ? z.filled : underPen(z)) {
    Node fp = Node::list("filled_polygon");
    fp.add(strNode("layer", b.layers[z.layer].name));
    Node fpts = Node::list("pts");
    for (auto& p : f) fpts.add(xyNode("xy", p));
    fp.add(std::move(fpts));
    n.add(std::move(fp));
  }
  root.add(std::move(n));
}

void appendZones(const Board& b, const NetStyle& st, Node& root) {
  for (size_t zi = 0; zi < b.zones.size(); ++zi) appendZone(b, st, root, zi, kWritten);
}

void setAt(Node& at, Vec2 p, double angle, bool withAngle) {
  Node n = Node::list("at");
  n.addAtom(mmS(p.x));
  n.addAtom(mmS(p.y));
  if (withAngle && std::abs(angle) > 1e-9) n.addAtom(sexpr::fmtNum(angle, 4));
  at = std::move(n);
}

// A footprint the editor took to the other side: its layers change sides (F.* ↔ B.*) and its own
// drawings are mirrored in the footprint frame (x negated), as the model mirrors the pads.
void flipFootprint(Node& fp) {
  auto swapLayer = [](Node& atom) {
    if (atom.isList || atom.text.size() < 2 || atom.text[1] != '.') return;
    if (atom.text[0] == 'F') atom.text[0] = 'B';
    else if (atom.text[0] == 'B') atom.text[0] = 'F';
  };
  auto mirror = [](auto& self, Node& n) -> void {
    if (!n.isList) return;
    if ((n.is("start") || n.is("end") || n.is("mid") || n.is("center") || n.is("xy") || n.is("at")) && n.argc() >= 2) {
      double x = n.num(0);
      n.kids[1] = Node::atom(sexpr::fmtNum(-x, 6));
      return;
    }
    for (size_t i = 1; i < n.kids.size(); ++i) self(self, n.kids[i]);
  };
  for (size_t i = 1; i < fp.kids.size(); ++i) {
    Node& k = fp.kids[i];
    if (!k.isList) continue;
    if (k.is("layer") || k.is("layers")) {
      for (size_t j = 1; j < k.kids.size(); ++j) swapLayer(k.kids[j]);
      continue;
    }
    if (k.is("pad")) {
      if (Node* l = k.find("layers"))
        for (size_t j = 1; j < l->kids.size(); ++j) swapLayer(l->kids[j]);
      continue;  // pads are written from the model
    }
    bool drawing = k.head().starts_with("fp_") || k.is("property");
    if (!drawing) continue;
    if (Node* l = k.find("layer"))
      for (size_t j = 1; j < l->kids.size(); ++j) swapLayer(l->kids[j]);
    mirror(mirror, k);
    // Texts read mirrored on the bottom side.
    if (k.is("fp_text") || k.is("property"))
      if (Node* eff = k.find("effects")) {
        Node* just = eff->find("justify");
        if (!just) just = &eff->add(Node::list("justify"));
        auto it = r::find_if(just->kids, [](const Node& a) { return !a.isList && a.text == "mirror"; });
        if (it != just->kids.end()) just->kids.erase(it);
        else just->addAtom("mirror");
        if (just->kids.size() == 1) std::erase_if(eff->kids, [](const Node& a) { return a.is("justify"); });
      }
  }
}

// A routing keepout as KiCad rule areas; KiCad has areas only, so keepout lines are left out.
void appendKeepout(const Board& b, const Keepout& k, Node& root) {
  {
    if (k.role != Keepout::Role::Route) return;
    for (auto& s : k.shapes()) {
      if (s.kind == Shape::Kind::Segment) continue;
      Node z = Node::list("zone");
      Node net = Node::list("net");
      net.addAtom("0");
      z.add(std::move(net));
      z.add(strNode("net_name", ""));
      Node layers = Node::list("layers");
      if (!k.layers) layers.addAtom("*.Cu", true);
      for (LayerId l : b.copperLayers())
        if (k.layers && ((k.layers >> l) & 1)) layers.addAtom(b.layers[l].name, true);
      z.add(std::move(layers));
      Node hatch = Node::list("hatch");
      hatch.addAtom("edge");
      hatch.addAtom("0.5");
      z.add(std::move(hatch));
      Node ko = Node::list("keepout");
      auto rule = [&](const char* what, bool denied) {
        Node r = Node::list(what);
        r.addAtom(denied ? "not_allowed" : "allowed");
        ko.add(std::move(r));
      };
      rule("tracks", k.wires);
      rule("vias", k.vias);
      rule("pads", false);
      rule("copperpour", k.wires || k.pour);
      rule("footprints", false);
      z.add(std::move(ko));
      Node poly = Node::list("polygon");
      Node pts = Node::list("pts");
      for (Vec2 p : s.kind == Shape::Kind::Polygon ? s.poly : s.outline(5000)) pts.add(xyNode("xy", p));
      poly.add(std::move(pts));
      z.add(std::move(poly));
      root.add(std::move(z));
    }
  }
}

void appendKeepouts(const Board& b, Node& root) {
  for (const Keepout& k : b.keepouts) appendKeepout(b, k, root);
}

Node graphicNode(const Board& b, const Graphic& g, const char* prefix, Vec2 origin, double angle);

// The one node of the name in `n` replaced by `with`, or `with` added.
void put(Node& n, Node with) {
  if (Node* had = n.find(with.head())) *had = std::move(with);
  else n.add(std::move(with));
}
void take(Node& n, const char* head) {
  std::erase_if(n.kids, [&](const Node& k) { return k.is(head); });
}

Node pointsNode(const Polyline& pts) {
  Node n = Node::list("pts");
  for (Vec2 p : pts) n.add(xyNode("xy", p));
  return n;
}

// The name of the net a node of the file is of: «(net "GND")», «(net 3 "GND")» or, by the table, «(net 3)».
std::string netOfFile(const Node& item, const std::map<std::string, int>& codes) {
  const Node* n = item.find("net");
  if (!n) return {};
  if (n->argc() >= 2) return n->arg(1);
  if (codes.empty() || n->argc() < 1 || n->kids[1].quoted) return n->arg(0);
  const auto it = r::find_if(codes, [code = int(n->num(0))](const auto& x) { return x.second == code; });
  return it != codes.end() ? it->first : std::string();
}

// Whether two areas say the same of what KiCad keeps, the layer and the pour apart.
bool sameArea(const Zone& x, const Zone& y) {
  return x.net == y.net && x.name == y.name && x.outline == y.outline && x.shape == y.shape && x.priority == y.priority &&
         (x.useClearance ? x.clearance : 0) == (y.useClearance ? y.clearance : 0) && x.pads == y.pads && x.minWidth == y.minWidth;
}

// The file's area as it is now: `now`, all alike but the layer and the pour, `was` the area as read. What the editor
// has not changed stays as the file says it, with all the program knows nothing of.
Node patchedZone(const Board& b, const NetStyle& st, Node n, const std::vector<const Zone*>& now, const Zone& was, const std::set<LayerId>& wasLayers,
                 const std::string& wasNet, bool samePour, int version) {
  const Zone& z = *now.front();
  std::set<LayerId> layers;
  for (const Zone* x : now) layers.insert(x->layer);
  if (layers != wasLayers) {
    take(n, "layer");
    take(n, "layers");
    Node l = Node::list(layers.size() == 1 ? "layer" : "layers");
    for (LayerId x : layers) l.addAtom(b.layers[size_t(x)].name, true);
    n.kids.insert(n.kids.begin() + 1, std::move(l));
  }
  if (const std::string net = z.net >= 0 ? b.netName(z.net) : std::string(); net != wasNet) {
    put(n, netNode(b, st, z.net));
    if (st.numeric || n.find("net_name")) put(n, strNode("net_name", net));
  }
  if (z.name != was.name) {
    if (z.name.empty()) take(n, "name");
    else put(n, strNode("name", z.name));
  }
  if (z.priority != was.priority) {
    Node pr = Node::list("priority");
    pr.addAtom(std::to_string(std::max(0, z.priority)));
    put(n, std::move(pr));
  }
  const Coord own = z.useClearance ? z.clearance : 0;
  if (own != (was.useClearance ? was.clearance : 0) || z.pads.connection != was.pads.connection) {
    Node* cp = n.find("connect_pads");
    if (!cp) cp = &n.add(Node::list("connect_pads"));
    if (z.pads.connection != was.pads.connection) {
      std::erase_if(cp->kids, [&](const Node& k) { return !k.isList && k.text != "connect_pads"; });
      if (z.pads.connection != PadConnection::Thermal) cp->kids.insert(cp->kids.begin() + 1, Node::atom(z.pads.connection == PadConnection::Solid ? "yes" : "no"));
    }
    if (own != (was.useClearance ? was.clearance : 0)) put(*cp, numNode("clearance", double(own)));
  }
  if (z.minWidth != was.minWidth) put(n, numNode("min_thickness", double(z.minWidth > 0 ? z.minWidth : mmToNm(0.2))));
  const bool filled = r::any_of(now, [](const Zone* x) { return !x->filled.empty(); });
  if (Node* fill = n.find("fill"); fill || filled || z.pads.gap != was.pads.gap || z.pads.spoke != was.pads.spoke) {
    if (!fill) fill = &n.add(Node::list("fill"));
    if (filled && fill->arg(0) != "yes") fill->kids.insert(fill->kids.begin() + 1, Node::atom("yes"));
    if (z.pads.gap != was.pads.gap) put(*fill, numNode("thermal_gap", double(z.pads.gap > 0 ? z.pads.gap : mmToNm(0.5))));
    if (z.pads.spoke != was.pads.spoke) put(*fill, numNode("thermal_bridge_width", double(z.pads.spoke > 0 ? z.pads.spoke : mmToNm(0.5))));
  }
  if (z.outline != was.outline || z.shape != was.shape) {
    take(n, "polygon");
    Node poly = Node::list("polygon");
    poly.add(pointsNode(z.open() ? zoneContour(z) : z.outline));
    n.add(std::move(poly));
  }
  if (samePour) return n;
  // The pour is written from the model: poured anew, or cleared (KiCad refills it).
  take(n, "filled_polygon");
  take(n, "fill_segments");
  const bool pen = !penKnown(version);
  if (!pen && penOf(n, version)) put(n, noPen());
  for (const Zone* x : now)
    for (const auto& f : pen ? underPen(*x) : x->filled) {
      Node fp = Node::list("filled_polygon");
      fp.add(strNode("layer", b.layers[size_t(x->layer)].name));
      fp.add(pointsNode(f));
      n.add(std::move(fp));
    }
  return n;
}

std::string patchSource(const Board& b) {
  Node tree = *b.source->tree;
  Node& root = tree.kids[0];
  NetStyle st;
  for (auto* n : root.findAll("net"))
    if (n->argc() >= 2) {
      st.numeric = true;
      st.codes[n->arg(1)] = int(n->num(0));
    }
  const std::map<std::string, int> netsOfFile = st.codes;
  const Node* ver = root.find("version");
  const int version = ver ? int(ver->num(0)) : 0;
  int lastCode = 0;
  for (auto& [name, code] : st.codes) lastCode = std::max(lastCode, code);
  if (st.numeric)
    for (const Net& n : b.nets)  // (new and renamed ones)
      if (st.codes.try_emplace(n.name, lastCode + 1).second) ++lastCode;
  std::set<int> dead;  // the nodes taken out at the end: the others keep their numbers till then
  std::vector<Node> added;
  // Update placement of footprints we know about.
  for (size_t ci = 0; ci < b.components.size() && ci < b.source->componentNodes.size(); ++ci) {
    Node& fp = root.kids[b.source->componentNodes[ci]];
    const Component& c = b.components[ci];
    if (const Node* l = fp.find("layer"); l && (l->arg(0) == "B.Cu") != (c.side == Side::Bottom)) flipFootprint(fp);
    // Locked as here: «(locked yes)» after the name (KiCad 6 and 7 wrote the word alone there).
    if (fp.kids.size() >= 2) {
      for (size_t i = fp.kids.size(); i-- > 2;)  // (past the head and the name)
        if (fp.kids[i].is("locked") || (!fp.kids[i].isList && fp.kids[i].text == "locked")) fp.kids.erase(fp.kids.begin() + ptrdiff_t(i));
      if (c.locked) {
        Node l = strNode("locked", "yes");
        l.kids[1].quoted = false;
        fp.kids.insert(fp.kids.begin() + 2, std::move(l));
      }
    }
    if (Node* at = fp.find("at")) setAt(*at, c.pos.v(), c.angle, true);
    if (Node* tf = fp.find("transform")) {
      if (Node* t = tf->find("translate")) {
        Node n = xyNode("translate", c.pos.v());
        *t = std::move(n);
      }
      if (Node* r = tf->find("rotate")) {
        Node n = Node::list("rotate");
        n.addAtom(sexpr::fmtNum(c.angle, 4));
        *r = std::move(n);
      }
    }
    size_t pi = 0;
    for (auto& k : fp.kids) {
      if (!k.is("pad") || pi >= c.pads.size()) continue;
      const Pad& p = b.pads[c.pads[pi++]];
      if (Node* at = k.find("at")) setAt(*at, p.localPos.v(), p.angle, true);
      // Its net, when it is another now (given anew, renamed, taken out).
      if (const std::string now = p.net >= 0 ? b.netName(p.net) : std::string(); now != netOfFile(k, netsOfFile)) {
        if (now.empty()) take(k, "net");
        else put(k, netNode(b, st, p.net, true));
      }
    }
    // The designator and the value, where they were edited.
    for (Node& k : fp.kids)
      if ((k.is("property") || k.is("fp_text")) && k.kids.size() > 2 && !k.kids[2].isList) {
        const std::string& of = k.kids[1].text;
        if ((of == "Reference" || of == "reference") && !c.ref.empty() && k.kids[2].text != c.ref) k.kids[2] = Node::atom(c.ref, true);
        if ((of == "Value" || of == "value") && !c.value.empty() && k.kids[2].text != c.value) k.kids[2] = Node::atom(c.value, true);
      }
  }
  // The areas: each node of the file with the zones left of it. Those changed alike stay one node; a layer of an
  // area on several that was changed by itself is an area of its own from now on.
  const SourceDoc& src = *b.source;
  std::map<int, std::vector<const Zone*>> wasOf, nowOf;
  for (const Zone& z : src.zones) wasOf[z.source].push_back(&z);
  for (size_t zi = 0; zi < b.zones.size(); ++zi) {
    if (wasOf.contains(b.zones[zi].source)) nowOf[b.zones[zi].source].push_back(&b.zones[zi]);
    else {
      Node made = Node::list("");
      appendZone(b, st, made, zi, version);
      for (size_t k = 1; k < made.kids.size(); ++k) added.push_back(std::move(made.kids[k]));
    }
  }
  size_t split = 0;
  for (auto& [node, was] : wasOf) {
    auto it = nowOf.find(node);
    if (it == nowOf.end()) {
      dead.insert(node);
      continue;
    }
    std::set<LayerId> layers;
    for (const Zone* z : was) layers.insert(z->layer);
    std::vector<std::vector<const Zone*>> alike;
    for (const Zone* z : it->second) {
      auto same = r::find_if(alike, [&](const auto& list) { return sameArea(*list.front(), *z) && r::none_of(list, [&](const Zone* x) { return x->layer == z->layer; }); });
      if (same != alike.end()) same->push_back(z);
      else alike.push_back({z});
    }
    const Node file = root.kids[size_t(node)];
    for (size_t i = 0; i < alike.size(); ++i) {
      // (The pour of all its layers as it was read, and by the same least width: the file's own polygons stay.)
      const bool samePour = alike.size() == 1 && alike[i].size() == was.size() && r::all_of(alike[i], [&](const Zone* z) {
        return r::any_of(was, [&](const Zone* w) { return w->layer == z->layer && w->filled == z->filled && w->minWidth == z->minWidth; });
      });
      Node n = patchedZone(b, st, file, alike[i], *was.front(), layers, netOfFile(file, netsOfFile), samePour, version);
      if (i == 0) {
        root.kids[size_t(node)] = std::move(n);
        continue;
      }
      if (n.find("uuid") || n.find("tstamp")) put(n, strNode(n.find("uuid") ? "uuid" : "tstamp", uuidFor(split++, 6)));
      added.push_back(std::move(n));
    }
  }
  // The rule areas: those not changed stay as they are (with what the program does not keep: footprints, pads, the
  // name), and so do those that forbid nothing it knows; the changed ones are written from the model.
  for (const Keepout& k : src.keepouts)
    if (r::find(b.keepouts, k) == b.keepouts.end()) dead.insert(k.source);
  for (const Keepout& k : b.keepouts) {
    if (r::find(src.keepouts, k) != src.keepouts.end()) continue;
    Node made = Node::list("");
    appendKeepout(b, k, made);
    const Node* file = k.source > 0 && r::contains(src.keepouts, k.source, &Keepout::source) ? &root.kids[size_t(k.source)] : nullptr;
    for (size_t i = 1; i < made.kids.size(); ++i) {
      if (Node& n = made.kids[i]; file && i == 1) {
        // What it says of the pads and the footprints, its name.
        if (Node* ko = n.find("keepout"))
          if (const Node* had = file->find("keepout"))
            for (const char* what : {"pads", "footprints"})
              if (const Node* x = had->find(what)) put(*ko, *x);
        for (const char* what : {"name", "locked", "placement"})
          if (const Node* x = file->find(what)) put(n, *x);
      }
      added.push_back(std::move(made.kids[i]));
    }
  }
  // The drawings of the board (its outline among them): those that are there no more go, the new ones are added.
  std::vector<char> taken(b.graphics.size(), 0);
  for (auto& [node, g] : src.graphics) {
    size_t i = 0;
    while (i < b.graphics.size() && (taken[i] || !(b.graphics[i] == g))) ++i;
    if (i < b.graphics.size()) taken[i] = 1;
    else dead.insert(node);
  }
  for (size_t i = 0; i < b.graphics.size(); ++i)
    if (!taken[i] && b.graphics[i].layer >= 0) added.push_back(graphicNode(b, b.graphics[i], "gr_", {}, 0));
  // The nets of the table no longer in the design go, the new ones come after the others.
  if (st.numeric) {
    size_t last = 0;
    for (size_t k = 0; k < root.kids.size(); ++k)
      if (const Node& n = root.kids[k]; n.is("net") && n.argc() >= 2) {
        last = k;
        if (!n.arg(1).empty() && !r::contains(b.nets, n.arg(1), &Net::name)) dead.insert(int(k));
      }
    std::vector<Node> fresh;
    for (const Net& n : b.nets)
      if (!netsOfFile.contains(n.name)) {
        Node x = Node::list("net");
        x.addAtom(std::to_string(st.codes.at(n.name)));
        x.addAtom(n.name, true);
        fresh.push_back(std::move(x));
      }
    std::vector<Node> kids;
    for (size_t k = 0; k < root.kids.size(); ++k) {
      if (!dead.contains(int(k))) kids.push_back(std::move(root.kids[k]));
      if (k == last) r::move(fresh, std::back_inserter(kids));
    }
    root.kids = std::move(kids);
  } else {
    for (int k : dead | v::reverse) root.kids.erase(root.kids.begin() + k);
  }
  for (Node& n : added) root.add(std::move(n));
  // Replace routing.
  std::erase_if(root.kids, [](const Node& n) { return n.is("segment") || n.is("arc") || n.is("via"); });
  appendRouting(b, st, root);
  return sexpr::write(root) + "\n";
}

Node padNode(const Board& b, const Pad& p, const NetStyle& st, size_t idx) {
  Node n = Node::list("pad");
  n.addAtom(p.number, true);
  n.addAtom(p.drill > 0 ? (p.plated ? "thru_hole" : "np_thru_hole") : "smd");
  const char* sh = "circle";
  switch (p.shape.kind) {
    case PadShapeKind::Circle: sh = "circle"; break;
    case PadShapeKind::Rect: sh = "rect"; break;
    case PadShapeKind::Oval: sh = "oval"; break;
    case PadShapeKind::RoundRect: sh = "roundrect"; break;
    case PadShapeKind::Polygon: sh = "custom"; break;
  }
  n.addAtom(sh);
  Node at;
  setAt(at, p.localPos.v(), p.angle, true);
  n.add(std::move(at));
  Node size = Node::list("size");
  double w = double(p.shape.w), h = double(p.shape.h);
  if (p.shape.kind == PadShapeKind::Polygon) {
    w = h = std::max(1.0, std::min(w, h) * 0.5);
  }
  size.addAtom(mmS(w));
  size.addAtom(mmS(h));
  n.add(std::move(size));
  if (p.drill > 0) {
    Node d = Node::list("drill");
    if (p.drillH > 0 && p.drillH != p.drill) {
      d.addAtom("oval");
      d.addAtom(mmS(double(p.drill)));
      d.addAtom(mmS(double(p.drillH)));
    } else {
      d.addAtom(mmS(double(p.drill)));
    }
    n.add(std::move(d));
  }
  Node ls = Node::list("layers");
  if (p.drill > 0 && p.copper == b.allCopperMask()) {
    ls.addAtom("*.Cu", true);
    ls.addAtom("*.Mask", true);
  } else {
    bool top = false;
    for (LayerId l : b.copperLayers())
      if (p.onLayer(l)) {
        ls.addAtom(b.layers[l].name, true);
        top = top || b.layers[l].copperIndex == 0;
      }
    ls.addAtom(top ? "F.Mask" : "B.Mask", true);
    if (p.drill == 0) ls.addAtom(top ? "F.Paste" : "B.Paste", true);
  }
  n.add(std::move(ls));
  if (p.shape.kind == PadShapeKind::RoundRect) {
    Node rr = Node::list("roundrect_rratio");
    rr.addAtom(sexpr::fmtNum(p.shape.rratio, 4));
    n.add(std::move(rr));
  }
  if (p.shape.kind == PadShapeKind::Polygon) {
    // Custom pad: outline in the pad frame (KiCad stores primitives unrotated).
    Node prim = Node::list("primitives");
    Node poly = Node::list("gr_poly");
    Node pts = Node::list("pts");
    for (auto& v : p.shape.poly) pts.add(xyNode("xy", v));
    poly.add(std::move(pts));
    poly.add(numNode("width", 0));
    Node fill = Node::list("fill");
    fill.addAtom("yes");
    poly.add(std::move(fill));
    prim.add(std::move(poly));
    n.add(std::move(prim));
  }
  if (p.net >= 0) n.add(netNode(b, st, p.net, true));
  n.add(strNode("uuid", uuidFor(idx, 4)));
  return n;
}

Node graphicNode(const Board& b, const Graphic& g, const char* prefix, Vec2 origin, double angle) {
  auto loc = [&](Vec2 p) { return rotateBoard(p - origin, -angle); };
  std::string h = prefix;
  Node n;
  switch (g.kind) {
    case GraphicKind::Line:
      n = Node::list(h + "line");
      n.add(xyNode("start", loc(g.a)));
      n.add(xyNode("end", loc(g.b)));
      break;
    case GraphicKind::Arc:
      n = Node::list(h + "arc");
      n.add(xyNode("start", loc(g.a)));
      n.add(xyNode("mid", loc(g.m)));
      n.add(xyNode("end", loc(g.b)));
      break;
    case GraphicKind::Circle:
      n = Node::list(h + "circle");
      n.add(xyNode("center", loc(g.a)));
      n.add(xyNode("end", loc(g.b)));
      break;
    case GraphicKind::Rect:
      n = Node::list(h + "rect");
      n.add(xyNode("start", loc(g.a)));
      n.add(xyNode("end", loc(g.b)));
      break;
    case GraphicKind::Poly: {
      n = Node::list(h + "poly");
      Node pts = Node::list("pts");
      for (auto& p : g.path(2000)) pts.add(xyNode("xy", loc(p)));  // arcs of the sides in chords
      n.add(std::move(pts));
      break;
    }
  }
  Node stroke = Node::list("stroke");
  stroke.add(numNode("width", double(std::max<Coord>(g.width, mmToNm(0.05)))));
  Node type = Node::list("type");
  type.addAtom("solid");
  stroke.add(std::move(type));
  n.add(std::move(stroke));
  if (g.kind == GraphicKind::Poly || g.kind == GraphicKind::Circle || g.kind == GraphicKind::Rect) {
    Node fill = Node::list("fill");
    fill.addAtom(g.filled ? "yes" : "no");
    n.add(std::move(fill));
  }
  n.add(strNode("layer", b.layers[g.layer].name));
  return n;
}

std::string generate(const Board& b) {
  Node root = Node::list("kicad_pcb");
  Node ver = Node::list("version");
  ver.addAtom(std::to_string(kWritten));
  root.add(std::move(ver));
  root.add(strNode("generator", "xrtopor"));
  Node general = Node::list("general");
  general.add(numNode("thickness", 1.6 * kNmPerMm));
  root.add(std::move(general));
  root.add(strNode("paper", "A4"));

  // Layer table in KiCad 8 numbering: F.Cu=0, In1..=1.., B.Cu=31.
  Node layers = Node::list("layers");
  auto cu = b.copperLayers();
  for (size_t i = 0; i < cu.size(); ++i) {
    int kid = (i == 0) ? 0 : (i + 1 == cu.size() ? 31 : int(i));
    std::string name = i == 0 ? "F.Cu" : (i + 1 == cu.size() ? "B.Cu" : "In" + std::to_string(i) + ".Cu");
    Node l = Node::list(std::to_string(kid));
    l.addAtom(name, true);
    l.addAtom(b.layers[cu[i]].plane ? "power" : "signal");
    layers.add(std::move(l));
  }
  const char* tech[][3] = {{"32", "B.Adhes", "user"}, {"33", "F.Adhes", "user"}, {"34", "B.Paste", "user"},
                           {"35", "F.Paste", "user"}, {"36", "B.SilkS", "user"}, {"37", "F.SilkS", "user"},
                           {"38", "B.Mask", "user"},  {"39", "F.Mask", "user"},  {"40", "Dwgs.User", "user"},
                           {"41", "Cmts.User", "user"}, {"44", "Edge.Cuts", "user"}, {"45", "Margin", "user"},
                           {"46", "B.CrtYd", "user"}, {"47", "F.CrtYd", "user"}, {"48", "B.Fab", "user"},
                           {"49", "F.Fab", "user"}};
  for (auto& t : tech) {
    Node l = Node::list(t[0]);
    l.addAtom(t[1], true);
    l.addAtom(t[2]);
    layers.add(std::move(l));
  }
  root.add(std::move(layers));
  root.add(Node::list("setup"));

  // Map our layers to KiCad names.
  Board kb = b;  // copy with renamed layers
  for (size_t i = 0; i < cu.size(); ++i)
    kb.layers[cu[i]].name = i == 0 ? "F.Cu" : (i + 1 == cu.size() ? "B.Cu" : "In" + std::to_string(i) + ".Cu");
  auto techName = [&](const Layer& l) -> std::string {
    bool top = l.side != Side::Bottom;
    switch (l.kind) {
      case LayerKind::Silk: return top ? "F.SilkS" : "B.SilkS";
      case LayerKind::Mask: return top ? "F.Mask" : "B.Mask";
      case LayerKind::Paste: return top ? "F.Paste" : "B.Paste";
      case LayerKind::Fab: return top ? "F.Fab" : "B.Fab";
      case LayerKind::Courtyard: return top ? "F.CrtYd" : "B.CrtYd";
      case LayerKind::Edge: return "Edge.Cuts";
      default: return "Dwgs.User";
    }
  };
  for (auto& l : kb.layers)
    if (l.kind != LayerKind::Copper) l.name = techName(l);

  NetStyle st;
  st.numeric = true;
  Node n0 = Node::list("net");
  n0.addAtom("0");
  n0.addAtom("", true);
  root.add(std::move(n0));
  for (size_t i = 0; i < b.nets.size(); ++i) {
    st.codes[b.nets[i].name] = int(i + 1);
    Node n = Node::list("net");
    n.addAtom(std::to_string(i + 1));
    n.addAtom(b.nets[i].name, true);
    root.add(std::move(n));
  }

  for (size_t ci = 0; ci < kb.components.size(); ++ci) {
    const Component& c = kb.components[ci];
    Node fp = Node::list("footprint");
    fp.addAtom(c.footprint.empty() ? "xrtopor:" + c.ref : c.footprint, true);
    if (c.locked) fp.add(strNode("locked", "yes")).kids[1].quoted = false;
    fp.add(strNode("layer", c.side == Side::Bottom ? "B.Cu" : "F.Cu"));
    Node at;
    setAt(at, c.pos.v(), c.angle, true);
    fp.add(std::move(at));
    for (auto [key, val, lay] : {std::tuple{"Reference", c.ref, "F.SilkS"}, std::tuple{"Value", c.value, "F.Fab"}}) {
      Node pr = Node::list("property");
      pr.addAtom(key, true);
      pr.addAtom(val, true);
      Node pat;
      setAt(pat, {0, 0}, c.angle, true);
      pr.add(std::move(pat));
      pr.add(strNode("layer", c.side == Side::Bottom ? std::string("B") + (lay + 1) : lay));
      Node eff = Node::list("effects");
      Node font = Node::list("font");
      Node sz = Node::list("size");
      sz.addAtom("1");
      sz.addAtom("1");
      font.add(std::move(sz));
      eff.add(std::move(font));
      if (c.side == Side::Bottom) eff.add(Node::list("justify")).addAtom("mirror");
      pr.add(std::move(eff));
      fp.add(std::move(pr));
    }
    for (auto& g : c.graphics)
      if (g.layer >= 0) fp.add(graphicNode(kb, g, "fp_", c.pos.v(), c.angle));
    for (int pi : c.pads) fp.add(padNode(kb, kb.pads[pi], st, size_t(pi)));
    root.add(std::move(fp));
  }
  for (auto& g : kb.graphics)
    if (g.layer >= 0) root.add(graphicNode(kb, g, "gr_", {}, 0));
  if (kb.graphics.empty() || r::none_of(kb.graphics, [&](const Graphic& g) {
        return g.layer >= 0 && kb.layers[g.layer].kind == LayerKind::Edge;
      })) {
    for (auto& loop : kb.outline) {
      for (size_t i = 0; i < loop.size(); ++i) {
        Node l = Node::list("gr_line");
        l.add(xyNode("start", loop[i]));
        l.add(xyNode("end", loop[(i + 1) % loop.size()]));
        l.add(numNode("width", 0.1 * kNmPerMm));
        l.add(strNode("layer", "Edge.Cuts"));
        root.add(std::move(l));
      }
    }
  }
  appendZones(kb, st, root);
  appendKeepouts(kb, root);
  appendRouting(kb, st, root);
  return sexpr::write(root) + "\n";
}

}  // namespace

std::string writeKicadProject(const Board& b) {
  namespace json = boost::json;
  json::array classes;
  for (auto& nc : b.netClasses) {
    classes.push_back(json::object{{"name", nc.name},
                                   {"clearance", nc.clearance / double(kNmPerMm)},
                                   {"track_width", nc.trackWidth / double(kNmPerMm)},
                                   {"via_diameter", nc.viaDiameter / double(kNmPerMm)},
                                   {"via_drill", nc.viaDrill / double(kNmPerMm)},
                                   {"microvia_diameter", 0.3},
                                   {"microvia_drill", 0.1},
                                   {"diff_pair_gap", 0.25},
                                   {"diff_pair_width", nc.trackWidth / double(kNmPerMm)},
                                   {"diff_pair_via_gap", 0.25},
                                   {"wire_width", 6},
                                   {"bus_width", 12},
                                   {"line_style", 0},
                                   {"pcb_color", "rgba(0, 0, 0, 0.000)"},
                                   {"schematic_color", "rgba(0, 0, 0, 0.000)"}});
  }
  json::array patterns;
  for (auto& n : b.nets)
    if (n.netClass > 0 && n.netClass < int(b.netClasses.size()))
      patterns.push_back(json::object{{"netclass", b.netClasses[n.netClass].name}, {"pattern", n.name}});
  // The least of the board: with none told KiCad takes its own (0.2 mm of a track, 0.5 of a via, 0.3 of a hole) and
  // finds fault with every one that is finer.
  Coord width = mmToNm(0.2), via = mmToNm(0.5), hole = mmToNm(0.3), ring = mmToNm(0.1), apart = mmToNm(0.25);
  for (auto& nc : b.netClasses) {
    width = std::min(width, nc.trackWidth), apart = std::min(apart, nc.clearance);
    via = std::min(via, nc.viaDiameter), hole = std::min(hole, nc.viaDrill), ring = std::min(ring, (nc.viaDiameter - nc.viaDrill) / 2);
  }
  for (auto& t : b.tracks) width = std::min(width, t.width);
  for (auto& v : b.vias) via = std::min(via, v.diameter), hole = std::min(hole, v.drill), ring = std::min(ring, (v.diameter - v.drill) / 2);
  for (auto& p : b.pads)
    if (p.drill > 0) hole = std::min(hole, p.drillH > 0 ? std::min(p.drill, p.drillH) : p.drill);
  auto least = [](Coord x) { return double(std::max<Coord>(x, 0)) / double(kNmPerMm); };
  json::object rules{{"min_copper_edge_clearance", b.edgeClearance / double(kNmPerMm)},
                     {"min_clearance", 0.0},
                     {"min_hole_clearance", least(apart)},
                     {"min_track_width", least(width)},
                     {"min_via_diameter", least(via)},
                     {"min_through_hole_diameter", least(hole)},
                     {"min_via_annular_width", least(ring)}};
  json::object root{{"board", json::object{{"design_settings", json::object{{"rules", rules}}}}},
                    {"meta", json::object{{"filename", b.name + ".kicad_pro"}, {"version", 3}}},
                    {"net_settings", json::object{{"classes", classes}, {"meta", json::object{{"version", 4}}},
                                                  {"netclass_patterns", patterns}}}};
  return json::serialize(root) + "\n";
}

std::string writeKicad(const Board& b) {
  if (b.source && b.source->format == SourceDoc::Format::Kicad && b.source->tree && !b.source->tree->kids.empty())
    return patchSource(b);
  return generate(b);
}

}  // namespace xr::io
