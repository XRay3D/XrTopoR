// The file beside a design of another format (io/BoardIO.h: designMetaPath). A TopoR document of the board without
// its wires carries what names what it applies to — the rules, the signals, the design's settings, its display —
// and the program's own element <XrTopoRObjects> what is of the design's objects: the layers' and the nets' flags,
// the locks the format does not keep, the serpents and the zipped sections of the differential pairs with their
// tracks. Those are read back onto the objects of the design's file, found by name (layers, nets, components) and
// by where they lie (tracks, vias): what was moved elsewhere since is not found, and stays as its file has it.
#include <cmath>
#include <format>
#include <functional>
#include <map>
#include <optional>
#include <unordered_map>

#include "core/Rules.h"
#include "io/BoardIO.h"
#include "io/topor/Fst.h"
#include "io/xml/Xml.h"

namespace xr::io {

namespace {

constexpr std::string_view kObjects = "XrTopoRObjects";
constexpr std::string_view kHeaderMark = "XrTopoRDesign";
// Ends of a track or a via within this are the same: P-CAD writes coordinates to its units.
constexpr Coord kTol = 5000;
constexpr Coord kCell = 4 * kTol;

using Attrs = std::vector<std::pair<std::string, std::string>>;

std::string num(Coord c) { return std::to_string(c); }
std::string num(double v) { return std::format("{}", v); }
const char* onOff(bool v) { return v ? "on" : "off"; }
Coord coord(const xml::Element& e, std::string_view name) { return Coord(std::llround(e.num(name))); }

void writeObjects(const Board& b, xml::Writer& x) {
  auto layerName = [&](LayerId l) { return l >= 0 && l < LayerId(b.layers.size()) ? b.layers[size_t(l)].name : std::string(); };
  auto netName = [&](int i) { return i >= 0 && i < int(b.nets.size()) ? b.nets[size_t(i)].name : std::string(); };
  auto trackAttrs = [&](const Track& t) {
    Attrs a{{"layer", layerName(t.layer)}, {"ax", num(t.a.x)}, {"ay", num(t.a.y)}, {"bx", num(t.b.x)}, {"by", num(t.b.y)}, {"width", num(t.width)}};
    if (t.mid) a.insert(a.end(), {{"mx", num(t.mid->x)}, {"my", num(t.mid->y)}});
    if (t.net >= 0) a.emplace_back("net", netName(t.net));
    if (t.serp >= 0) a.emplace_back("serp", std::to_string(t.serp));
    return a;
  };
  x.open(kObjects, {{"version", "1"}});
  x.open("Layers");
  for (const Layer& l : b.layers)
    x.emptyList("Layer", {{"name", l.name}, {"copper", std::to_string(l.copperIndex)}, {"placement", onOff(l.placement)}, {"thickness", num(l.thickness)}});
  x.close();
  x.open("Nets");
  for (const Net& n : b.nets)
    if (n.flexFixed || !n.route) x.emptyList("Net", {{"name", n.name}, {"flexFixed", onOff(n.flexFixed)}, {"route", onOff(n.route)}});
  x.close();
  x.open("Components");
  for (const Component& c : b.components)
    if (c.locked) x.emptyList("Component", {{"ref", c.ref}});
  x.close();
  x.open("Serpents");
  for (const Serpent& s : b.serpents)
    x.emptyList("Serpent", {{"id", s.id}, {"length", num(s.length)}, {"gap", num(s.gap)}, {"h1", num(s.h1)}, {"h2", num(s.h2)}, {"h3", num(s.h3)}, {"h4", num(s.h4)}});
  x.close();
  x.open("Zips");
  for (const ZippedWire& z : b.zips) {
    const bool pair = z.pair >= 0 && z.pair < int(b.hispeed.diffSignals.size());
    x.openList("Zip", {{"fixed", onOff(z.fixed)}, {"layer", layerName(z.layer)}, {"pair", pair ? b.hispeed.diffSignals[size_t(z.pair)].name : ""},
                       {"netP", netName(z.netP)}, {"netN", netName(z.netN)}, {"pSide", std::to_string(z.pSide)}, {"condWidth", num(z.condWidth)}, {"gap", num(z.gap)}});
    for (const Track& t : z.axis) x.emptyList("Axis", trackAttrs(t));
    x.close();
  }
  x.close();
  x.open("Tracks");
  for (const Track& t : b.tracks) {
    if (!t.locked && !t.edited && t.zip < 0 && t.serp < 0) continue;
    Attrs a = trackAttrs(t);
    if (t.locked) a.emplace_back("locked", "on");
    if (t.edited) a.emplace_back("edited", "on");
    if (t.zip >= 0) a.emplace_back("zip", std::to_string(t.zip));
    x.emptyList("Track", a);
  }
  x.close();
  x.open("Vias");
  for (const Via& v : b.vias)
    if (v.locked) x.emptyList("Via", {{"x", num(v.pos.x)}, {"y", num(v.pos.y)}, {"net", netName(v.net)}});
  x.close();
  x.close();
}

// A track as the file names it.
struct TrackRec {
  LayerId layer = -1;
  Point a, b;
  std::optional<Point> mid;
  std::string net;
  Coord width = 0;
  int serp = -1, zip = -1;
  bool locked = false, edited = false;
  int found = -1;  // the design's track
};

// The design's layer of a layer the file names: by its name, else (the design converted: KiCad's names) by its
// place among the copper layers.
using LayerOf = std::function<LayerId(std::string_view)>;

TrackRec trackRec(const LayerOf& layerOf, const xml::Element& e) {
  TrackRec r;
  r.layer = layerOf(e.attr("layer"));
  r.a = {coord(e, "ax"), coord(e, "ay")};
  r.b = {coord(e, "bx"), coord(e, "by")};
  if (e.has("mx")) r.mid = Point{coord(e, "mx"), coord(e, "my")};
  r.net = e.attr("net");
  r.width = coord(e, "width");
  r.serp = int(e.num("serp", -1));
  r.zip = int(e.num("zip", -1));
  r.locked = e.flag("locked");
  r.edited = e.flag("edited");
  return r;
}

bool near(Point p, Point q) { return std::abs(p.x - q.x) <= kTol && std::abs(p.y - q.y) <= kTol; }

// The design's objects by where they lie: in cells of a few tolerances, the neighbouring cells looked in too.
class ByPlace {
 public:
  void add(Point p, int i) { cells_.emplace(key(p.x / kCell, p.y / kCell), i); }
  template <class Fn>
  int find(Point p, Fn&& fits) const {
    const Coord cx = p.x / kCell, cy = p.y / kCell;
    for (Coord dx = -1; dx <= 1; ++dx)
      for (Coord dy = -1; dy <= 1; ++dy)
        for (auto [it, last] = cells_.equal_range(key(cx + dx, cy + dy)); it != last; ++it)
          if (fits(it->second)) return it->second;
    return -1;
  }

 private:
  static uint64_t key(Coord x, Coord y) { return uint64_t(uint32_t(int32_t(x))) << 32 | uint32_t(int32_t(y)); }
  std::unordered_multimap<uint64_t, int> cells_;
};

LayerOf layersByName(const Board& b, const xml::Element* o) {
  std::map<std::string, LayerId, std::less<>> layers;
  if (auto* ls = o ? o->find("Layers") : nullptr)
    for (auto* e : ls->findAll("Layer")) {
      LayerId l = b.findLayer(std::string(e->attr("name")));
      if (l < 0 && e->num("copper", -1) >= 0) l = b.copperByIndex(int(e->num("copper")));
      layers[std::string(e->attr("name"))] = l;
    }
  return [layers = std::move(layers), &b](std::string_view name) {
    auto it = layers.find(name);
    return it != layers.end() ? it->second : b.findLayer(std::string(name));
  };
}

// What names layers in the document read, by the design's own names of them (a layer it has not keeps its name).
void nameLayers(const Board& b, const LayerOf& layerOf, Board& m) {
  auto one = [&](std::string& name) {
    if (LayerId l = name.empty() ? -1 : layerOf(name); l >= 0) name = b.layers[size_t(l)].name;
  };
  auto all = [&](std::vector<std::string>& names) { r::for_each(names, one); };
  if (m.rules) {
    DesignRules& d = *m.rules;
    for (LayerGroup& g : d.layerGroups) all(g.layers);
    for (ViaType& v : d.viaTypes) {
      one(v.from);
      one(v.to);
      for (ViaPadSize& p : v.pads) one(p.layer);
    }
    for (WidthRule& w : d.widths) all(w.layers);
    for (ClearanceRule& c : d.clearances) all(c.layers);
    for (CompClearanceRule& c : d.compClearances) all(c.layers);
    for (PlaneRule& p : d.planes) one(p.layer);
    for (LayerNetsRule& n : d.layerNets) one(n.layer);
  }
  for (Impedance& z : m.hispeed.impedances)
    for (ImpedanceLayerRule& i : z.rules) one(i.layer);
  if (m.display) {
    one(m.display->activeLayer);
    for (LayerDisplay& l : m.display->layers) one(l.layer);
  }
}

// A design that has no arcs (Specctra) has the chords one was written as: those of the arcs named are made the arcs
// again, when all of them are there.
void restoreArcs(Board& b, const std::vector<TrackRec>& recs) {
  auto netName = [&](int i) { return i >= 0 && i < int(b.nets.size()) ? b.nets[size_t(i)].name : std::string(); };
  if (r::none_of(recs, [](const TrackRec& r) { return r.mid.has_value(); })) return;
  ByPlace starts, ends;
  for (int i = 0; i < int(b.tracks.size()); ++i) {
    starts.add(b.tracks[size_t(i)].a, i);
    ends.add(b.tracks[size_t(i)].b, i);
  }
  std::vector<char> gone(b.tracks.size(), 0);
  for (const TrackRec& rec : recs) {
    if (!rec.mid || rec.layer < 0) continue;
    Track arc;
    arc.a = rec.a, arc.b = rec.b, arc.mid = rec.mid;
    const Polyline pts = arc.path(kArcChordTol);
    std::vector<int> chords;
    for (size_t k = 0; k + 1 < pts.size(); ++k) {
      const Point p(pts[k]), q(pts[k + 1]);
      auto fits = [&](int i) {
        const Track& t = b.tracks[size_t(i)];
        return !gone[size_t(i)] && !t.isArc() && t.layer == rec.layer && netName(t.net) == rec.net && !r::contains(chords, i) &&
               ((near(t.a, p) && near(t.b, q)) || (near(t.a, q) && near(t.b, p)));
      };
      int i = starts.find(p, fits);
      if (i < 0) i = ends.find(p, fits);
      if (i < 0) break;
      chords.push_back(i);
    }
    if (chords.empty() || chords.size() + 1 != pts.size()) continue;
    Track& t = b.tracks[size_t(chords.front())];
    t.a = rec.a, t.b = rec.b, t.mid = rec.mid;
    for (size_t k = 1; k < chords.size(); ++k) gone[size_t(chords[k])] = 1;
  }
  size_t n = 0;
  for (size_t i = 0; i < b.tracks.size(); ++i)
    if (!gone[i]) {
      if (n != i) b.tracks[n] = std::move(b.tracks[i]);
      ++n;
    }
  b.tracks.resize(n);
}

void applyObjects(Board& b, const xml::Element& o, const LayerOf& layerOf, Format design) {
  const bool fileKeepsLocks = design == Format::Kicad;
  auto netName = [&](int i) { return i >= 0 && i < int(b.nets.size()) ? b.nets[size_t(i)].name : std::string(); };
  if (auto* ls = o.find("Layers"))
    for (auto* e : ls->findAll("Layer"))
      if (LayerId l = layerOf(e->attr("name")); l >= 0) {
        Layer& L = b.layers[size_t(l)];
        L.placement = e->flag("placement");
        if (L.thickness == 0) L.thickness = coord(*e, "thickness");
      }
  if (auto* ns = o.find("Nets"))
    for (auto* e : ns->findAll("Net"))
      if (int n = b.findNet(std::string(e->attr("name"))); n >= 0) {
        b.nets[size_t(n)].flexFixed = e->flag("flexFixed");
        b.nets[size_t(n)].route = e->flag("route", true);
      }
  if (!fileKeepsLocks) {
    // (added to those the file has: a Specctra one may lock components of its own)
    if (auto* cs = o.find("Components"))
      for (auto* e : cs->findAll("Component"))
        if (int c = b.findComponent(std::string(e->attr("ref"))); c >= 0) b.components[size_t(c)].locked = true;
    ByPlace vias;
    for (int i = 0; i < int(b.vias.size()); ++i) vias.add(b.vias[size_t(i)].pos, i);
    if (auto* vs = o.find("Vias"))
      for (auto* e : vs->findAll("Via")) {
        const Point p{coord(*e, "x"), coord(*e, "y")};
        const std::string net(e->attr("net"));
        if (int i = vias.find(p, [&](int v) { return near(b.vias[size_t(v)].pos, p) && netName(b.vias[size_t(v)].net) == net; }); i >= 0)
          b.vias[size_t(i)].locked = true;
      }
  }

  // The tracks named, found among the design's: by their ends (either way round), layer, net and kind.
  std::vector<TrackRec> recs;
  if (auto* ts = o.find("Tracks"))
    for (auto* e : ts->findAll("Track")) recs.push_back(trackRec(layerOf, *e));
  if (design == Format::Dsn) restoreArcs(b, recs);
  ByPlace ends;
  for (int i = 0; i < int(b.tracks.size()); ++i) ends.add(b.tracks[size_t(i)].a, i);
  std::vector<char> taken(b.tracks.size(), 0);
  for (TrackRec& r : recs) {
    auto fits = [&](Point from, Point to) {
      return [&, from, to](int i) {
        const Track& t = b.tracks[size_t(i)];
        return !taken[size_t(i)] && t.layer == r.layer && t.isArc() == bool(r.mid) && netName(t.net) == r.net && near(t.a, from) && near(t.b, to);
      };
    };
    r.found = ends.find(r.a, fits(r.a, r.b));
    if (r.found < 0) r.found = ends.find(r.b, fits(r.b, r.a));
    if (r.found >= 0) taken[size_t(r.found)] = 1;
  }

  // The zipped sections and the serpents whose tracks are all there; the others go (their tracks single wires).
  std::vector<const xml::Element*> zipEls, serpEls;
  if (auto* zs = o.find("Zips")) zipEls = zs->findAll("Zip");
  if (auto* ss = o.find("Serpents")) serpEls = ss->findAll("Serpent");
  std::vector<char> zipOk(zipEls.size(), 1), serpOk(serpEls.size(), 1);
  auto valid = [](int i, size_t n) { return i >= 0 && size_t(i) < n; };
  for (size_t z = 0; z < zipEls.size(); ++z) {
    const xml::Element& e = *zipEls[z];
    if (layerOf(e.attr("layer")) < 0 || b.findNet(std::string(e.attr("netP"))) < 0 || b.findNet(std::string(e.attr("netN"))) < 0) zipOk[z] = 0;
  }
  for (const TrackRec& r : recs) {
    if (r.found >= 0) continue;
    if (valid(r.zip, zipOk.size())) zipOk[size_t(r.zip)] = 0;
    if (valid(r.serp, serpOk.size())) serpOk[size_t(r.serp)] = 0;
  }
  // A serpent on an axis lives with its section.
  for (size_t z = 0; z < zipEls.size(); ++z)
    for (auto* a : zipEls[z]->findAll("Axis"))
      if (int s = int(a->num("serp", -1)); !zipOk[z] && valid(s, serpOk.size())) serpOk[size_t(s)] = 0;
  std::vector<int> zipNew(zipEls.size(), -1), serpNew(serpEls.size(), -1);
  b.serpents.clear();
  for (size_t s = 0; s < serpEls.size(); ++s) {
    if (!serpOk[s]) continue;
    const xml::Element& e = *serpEls[s];
    serpNew[s] = int(b.serpents.size());
    b.serpents.push_back({std::string(e.attr("id")), e.num("length"), e.num("gap"), e.num("h1"), e.num("h2"), e.num("h3"), e.num("h4")});
  }
  auto newSerp = [&](int s) { return valid(s, serpNew.size()) ? serpNew[size_t(s)] : -1; };
  b.zips.clear();
  for (size_t z = 0; z < zipEls.size(); ++z) {
    if (!zipOk[z]) continue;
    const xml::Element& e = *zipEls[z];
    ZippedWire w;
    w.fixed = e.flag("fixed");
    w.layer = layerOf(e.attr("layer"));
    w.pair = -1;
    for (int i = 0; i < int(b.hispeed.diffSignals.size()); ++i)
      if (b.hispeed.diffSignals[size_t(i)].name == e.attr("pair")) w.pair = i;
    w.netP = b.findNet(std::string(e.attr("netP")));
    w.netN = b.findNet(std::string(e.attr("netN")));
    w.pSide = int(e.num("pSide"));
    w.condWidth = coord(e, "condWidth");
    w.gap = coord(e, "gap");
    for (auto* a : e.findAll("Axis")) {
      const TrackRec r = trackRec(layerOf, *a);
      Track t;
      t.a = r.a, t.b = r.b, t.mid = r.mid, t.width = r.width, t.layer = r.layer;
      t.serp = newSerp(r.serp);
      w.axis.push_back(t);
    }
    zipNew[z] = int(b.zips.size());
    b.zips.push_back(std::move(w));
  }
  for (Track& t : b.tracks) t.zip = t.serp = -1;
  for (const TrackRec& r : recs) {
    if (r.found < 0) continue;
    Track& t = b.tracks[size_t(r.found)];
    t.zip = valid(r.zip, zipNew.size()) ? zipNew[size_t(r.zip)] : -1;
    t.serp = newSerp(r.serp);
    t.edited = r.edited;
    if (!fileKeepsLocks) t.locked = r.locked;
  }
}

}  // namespace

std::string designMetaPath(const std::string& path) { return path + ".xrdesign"; }

bool keepsDesignMeta(Format f) { return f == Format::Kicad || f == Format::Pcad || f == Format::Dsn; }

std::string writeDesignMeta(const Board& b) {
  return writeFstMeta(b, [&](xml::Writer& x) { writeObjects(b, x); });
}

Result<void> applyDesignMeta(Board& b, const std::string& text, const std::string& path, Format design) {
  auto root = xml::parse(text);
  if (!root) return std::unexpected(path + ": " + root.error());
  Result<BoardPtr> doc;
  try {
    doc = readFst(text, path);
  } catch (const std::exception& e) {
    return std::unexpected(path + ": " + e.what());
  }
  if (!doc) return std::unexpected(doc.error());
  Board& m = **doc;
  // The rules: those of the design's own (else the design's net classes, as its format has them now, stand).
  const xml::Element* mark = root->path({"Header", kHeaderMark});
  const xml::Element* objects = root->find(kObjects);
  const LayerOf layerOf = layersByName(b, objects);
  nameLayers(b, layerOf, m);
  if (mark && mark->attr("rules") == "on" && m.rules) b.rules = std::move(m.rules);
  b.hispeed = std::move(m.hispeed);
  b.settings = std::move(m.settings);
  if (m.display) b.display = std::move(m.display);
  if (objects) applyObjects(b, *objects, layerOf, design);
  if (b.rules) compileRules(b);
  return {};
}

}  // namespace xr::io
