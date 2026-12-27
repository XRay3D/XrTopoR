#include "core/Board.h"

#include <array>
#include <atomic>
#include <unordered_map>
#include <algorithm>
#include <cmath>

#include "core/Padstack.h"

namespace xr {

Vec2 rotateBoard(Vec2 v, double deg) {
  // Y-down frame: a CCW rotation on screen is a CW rotation in math terms.
  return v.rotated(-degToRad(deg));
}

Vec2 Component::toLocal(Vec2 board) const { return rotateBoard(board - pos.v(), -angle); }
Vec2 Component::toBoard(Vec2 local) const { return pos.v() + rotateBoard(local, angle); }

BBox componentBounds(const Board& b, int ci, const std::function<bool(LayerId)>& layerShown) {
  const Component& c = b.components[size_t(ci)];
  BBox bb;
  // Points each with a radius (a shape's core with its rounding, a line with half its width): exact for circles,
  // capsules and round-capped lines in any frame.
  auto add = [&](Vec2 p, double r) {
    Vec2 q = c.toLocal(p);
    bb.add(q - Vec2{r, r});
    bb.add(q + Vec2{r, r});
  };
  auto addShape = [&](const Shape& s) {
    if (s.kind != Shape::Kind::Polygon) add(s.a, s.r);
    if (s.kind == Shape::Kind::Segment) add(s.b, s.r);
    for (Vec2 v : s.poly) add(v, s.r);
  };
  for (int pi : c.pads) {
    const Pad& p = b.pads[size_t(pi)];
    addShape(p.shapeGeom());
    for (LayerId l = 0; l < LayerId(b.layers.size()); ++l)
      if (LayerKind k = b.layers[size_t(l)].kind; (k == LayerKind::Mask || k == LayerKind::Paste) &&
                                                  (!layerShown || layerShown(l)))
        if (auto s = padShapeOn(b, p, l)) addShape(*s);
  }
  for (auto& g : c.graphics)
    if (!layerShown || layerShown(g.layer))
      for (Vec2 v : g.path(2000)) add(v, double(g.width) / 2);
  return bb;
}

Polyline rectCornersOutline(Coord fullW, Coord fullH, CornerHandling handling, Coord value, std::uint8_t mask) {
  double w = double(fullW) / 2, h = double(fullH) / 2;
  double v = std::min(double(value), std::min(w, h));
  // The corners in TopoR's order (LB RB RT LT, frame Y up) in the board frame (Y down), going round.
  struct Corner { std::uint8_t bit; Vec2 at, in1, in2; };  // in1/in2: unit vectors along the two sides
  const Corner corners[] = {{kCornerLB, {-w, h}, {0, -1}, {1, 0}},
                            {kCornerRB, {w, h}, {-1, 0}, {0, -1}},
                            {kCornerRT, {w, -h}, {0, 1}, {-1, 0}},
                            {kCornerLT, {-w, -h}, {1, 0}, {0, 1}}};
  Polyline out;
  for (auto& k : corners) {
    if (!(mask & k.bit) || v <= 0 || handling == CornerHandling::None) {
      out.push_back(k.at);
      continue;
    }
    Vec2 a = k.at + k.in1 * v, b = k.at + k.in2 * v;
    if (handling == CornerHandling::Chamfer) {
      out.push_back(a);
      out.push_back(b);
      continue;
    }
    Vec2 centre = k.at + (k.in1 + k.in2) * v;
    constexpr int n = 8;
    for (int i = 0; i <= n; ++i) {
      double t = kPi / 2 * i / n;
      out.push_back(centre - k.in2 * (v * std::cos(t)) - k.in1 * (v * std::sin(t)));
    }
  }
  return out;
}

Shape Pad::shapeGeom(double expand) const {
  Vec2 c = pos.v();
  double w = double(shape.w), h = double(shape.h);
  double ang = -degToRad(angle);
  Shape s;
  switch (shape.kind) {
    case PadShapeKind::Circle: s = Shape::circle(c, w / 2); break;
    case PadShapeKind::Rect: s = Shape::rect(c, w, h, ang); break;
    case PadShapeKind::Oval: s = Shape::rect(c, w, h, ang, std::min(w, h) / 2); break;
    case PadShapeKind::RoundRect: s = Shape::rect(c, w, h, ang, shape.rratio * std::min(w, h)); break;
    case PadShapeKind::Polygon: {
      Polyline p;
      for (auto& v : shape.poly) p.push_back(c + rotateBoard(v, angle));
      s = p.size() >= 3 ? Shape::polygon(std::move(p)) : Shape::circle(c, w / 2);
      break;
    }
  }
  s.r += expand;
  return s;
}

Shape Pad::holeShape(double expand) const {
  if (drillH <= 0 || drillH == drill) return Shape::circle(pos.v(), drill / 2.0 + expand);
  Shape s = Shape::rect(pos.v(), double(drill), double(drillH), -degToRad(angle), std::min(drill, drillH) / 2.0);
  s.r += expand;
  return s;
}

Polyline Track::path(double tol) const {
  if (!mid) return {a.v(), b.v()};
  auto g = ArcGeom::fromThreePoints(a.v(), mid->v(), b.v());
  if (!g.valid) return {a.v(), b.v()};
  return g.tessellate(tol);
}

double Track::length() const {
  if (mid)
    if (const auto g = ArcGeom::fromThreePoints(a.v(), mid->v(), b.v()); g.valid) return g.length();
  return (b.v() - a.v()).len();  // (an arc of its middle on the chord too, as in path)
}

double Board::tracksLength() const {
  double l = 0;
  for (const Track& t : tracks) l += t.length();
  return l;
}

LayerList Board::copperLayers() const {
  LayerList out;
  for (LayerId i = 0; i < LayerId(layers.size()); ++i)
    if (layers[i].kind == LayerKind::Copper) out.push_back(i);
  r::sort(out, {}, [&](LayerId l) { return layers[l].copperIndex; });
  return out;
}

int Board::copperCount() const {
  return int(r::count(layers, LayerKind::Copper, &Layer::kind));
}

LayerId Board::findLayer(const std::string& name) const {
  for (LayerId i = 0; i < LayerId(layers.size()); ++i)
    if (layers[i].name == name) return i;
  return -1;
}

LayerId Board::addLayer(const std::string& name, LayerKind kind, Side side) {
  LayerId id = findLayer(name);
  if (id >= 0) return id;
  Layer l;
  l.name = name;
  l.kind = kind;
  l.side = side;
  if (kind == LayerKind::Copper) l.copperIndex = copperCount();
  l.placement = kind == LayerKind::Fab || kind == LayerKind::Courtyard;
  layers.push_back(l);
  return LayerId(layers.size() - 1);
}

LayerId Board::copperByIndex(int idx) const {
  for (LayerId i = 0; i < LayerId(layers.size()); ++i)
    if (layers[i].kind == LayerKind::Copper && layers[i].copperIndex == idx) return i;
  return -1;
}

LayerMask Board::allCopperMask() const {
  LayerMask m = 0;
  for (LayerId l : copperLayers()) m |= LayerMask(1) << l;
  return m;
}

int Board::findNet(const std::string& name) const {
  auto it = netIndex_.find(name);
  if (it != netIndex_.end()) return it->second;
  for (int i = 0; i < int(nets.size()); ++i)
    if (nets[i].name == name) return i;
  return kNoNet;
}

int Board::addNet(const std::string& name) {
  if (name.empty()) return kNoNet;
  int id = findNet(name);
  if (id != kNoNet) return id;
  nets.push_back(Net{name, 0});
  netIndex_[name] = int(nets.size() - 1);
  return int(nets.size() - 1);
}

void Board::rebuildNetIndex() {
  netIndex_.clear();
  for (int i = 0; i < int(nets.size()); ++i) netIndex_[nets[i].name] = i;
}

const NetClass& Board::classOf(int net) const {
  if (net >= 0 && net < int(nets.size())) {
    int c = nets[net].netClass;
    if (c >= 0 && c < int(netClasses.size())) return netClasses[c];
  }
  return netClasses.front();
}

Coord Board::pairWidth(int net, LayerId layer) const {
  Coord w = 0, g = 0;
  return pairRule(pairOfNet(net), layer, w, g) ? w : 0;
}

Coord Board::trackWidth(int net, LayerId layer) const {
  if (Coord pw = pairWidth(net, layer); pw > 0) return pw;  // a pair's conductor is as wide as the pair's rule says
  Coord w = classOf(net).trackWidth;
  if (layer >= 0)
    for (auto& r : layerRules)
      if (r.width > 0 && (!r.layers || ((r.layers >> layer) & 1)) && r.names(net))
        w = r.width;
  return w;
}

Coord Board::clearance(int net, LayerId layer) const {
  Coord c = classOf(net).clearance;
  if (layer >= 0)
    for (auto& r : layerRules)
      if (r.clearance > 0 && (!r.layers || ((r.layers >> layer) & 1)) && r.names(net))
        c = r.clearance;
  return c;
}

namespace {
std::atomic<uint64_t> pairRulesStamp{0};
}

void markPairRules(std::vector<ClearancePair>& pairs) {
  const uint64_t stamp = pairRulesStamp.fetch_add(1, std::memory_order_relaxed) + 1;
  for (ClearancePair& p : pairs) p.stamp = stamp;
}

Coord pairClearance(const std::vector<ClearancePair>& pairs, int netA, int netB, LayerId layer) {
  if (netA < 0 || netB < 0 || pairs.empty()) return 0;
  auto search = [&] {
    for (auto p = pairs.rbegin(); p != pairs.rend(); ++p) {
      if (p->clearance <= 0) continue;
      if (p->layers && (layer < 0 || !((p->layers >> layer) & 1))) continue;
      if (p->namesBoth(netA, netB)) return p->clearance;
    }
    return Coord(0);
  };
  // The answers of a compiled list (markPairRules), by the nets and the layer: the search is a walk over every
  // rule with two bisections each, and the realiser, the capacity and the DRC ask for every pair of neighbours
  // (a sixth of F7 on a board with a hundred rules: 27 million searches). The list is known by its mark, which
  // its copies carry: the board's, a copy of the board drawn on, the model's. A thread's own, of the few lists
  // asked of last.
  const uint64_t stamp = pairs.front().stamp;
  if (stamp == 0 || pairs.back().stamp != stamp) return search();
  struct Memo {
    uint64_t stamp = 0;
    size_t size = 0;
    std::unordered_map<uint64_t, Coord> of;
  };
  thread_local std::array<Memo, 4> memos;
  thread_local size_t next = 0;
  Memo* memo = nullptr;
  for (Memo& m : memos)
    if (m.stamp == stamp && m.size == pairs.size()) memo = &m;
  if (!memo) {
    memo = &memos[next];
    next = (next + 1) % memos.size();
    memo->stamp = stamp;
    memo->size = pairs.size();
    memo->of.clear();
  }
  const int lo = std::min(netA, netB), hi = std::max(netA, netB);  // (a rule is for the two in either order)
  const uint64_t key = (uint64_t(uint32_t(lo)) << 36) ^ (uint64_t(uint32_t(hi)) << 8) ^ uint64_t(uint8_t(layer + 1));
  if (auto it = memo->of.find(key); it != memo->of.end()) return it->second;
  const Coord found = search();
  memo->of.emplace(key, found);
  return found;
}

double pairClearanceOr(const std::vector<ClearancePair>& pairs, NetsOfOne a, NetsOfOne b, LayerId layer, double own) {
  if (pairs.empty()) return own;
  double most = 0;
  auto keep = [&](int x, int y) {
    const Coord c = pairClearance(pairs, x, y, layer);
    most = std::max(most, c > 0 ? double(c) : own);
  };
  keep(a.net, b.net);
  if (a.second != kNoNet) keep(a.second, b.net);
  if (b.second != kNoNet) {
    keep(a.net, b.second);
    if (a.second != kNoNet) keep(a.second, b.second);
  }
  return most;
}

Coord clearanceBetween(const std::vector<Coord>& byNet, const std::vector<LayerRule>& layerRules, const std::vector<ClearancePair>& pairs, int netA,
                       int netB, LayerId layer) {
  if (Coord c = pairClearance(pairs, netA, netB, layer); c > 0) return c;
  auto own = [&](int net) {
    Coord c = net >= 0 && net < int(byNet.size()) ? byNet[size_t(net)] : byNet.empty() ? 0 : byNet.front();
    if (layer >= 0)
      for (auto& r : layerRules)
        if (r.clearance > 0 && (!r.layers || ((r.layers >> layer) & 1)) && r.names(net)) c = r.clearance;
    return c;
  };
  return std::max(own(netA), own(netB));
}

std::vector<Coord> Board::classClearances() const {
  std::vector<Coord> out;
  for (int n = 0; n < int(nets.size()); ++n) out.push_back(classOf(n).clearance);
  if (out.empty()) out.push_back(netClasses.front().clearance);
  return out;
}

Coord Board::clearance(int netA, int netB, LayerId layer) const {
  if (Coord c = pairClearance(pairRules, netA, netB, layer); c > 0) return c;
  return std::max(clearance(netA, layer), clearance(netB, layer));
}

Coord Board::clearanceNom(int netA, int netB, LayerId layer) const {
  const Coord least = clearance(netA, netB, layer);
  for (auto p = nominalRules.rbegin(); p != nominalRules.rend(); ++p) {
    if (p->layers && (layer < 0 || !((p->layers >> layer) & 1))) continue;
    if (p->namesBoth(netA, netB)) return std::max(least, p->clearance);
  }
  return least;
}

Coord Board::clearanceUpper(int net, LayerId layer) const {
  Coord c = clearance(net, layer);
  for (const ClearancePair& p : pairRules)
    if ((!p.layers || (layer >= 0 && ((p.layers >> layer) & 1))) && (p.namesA(net) || p.namesB(net))) c = std::max(c, p.clearance);
  return c;
}

Coord Board::zoneClearance(const Zone& z, int otherNet) const { return z.useClearance ? z.clearance : clearance(z.net, otherNet, z.layer); }
Coord Board::zoneClearance(const Zone& z) const { return z.useClearance ? z.clearance : clearance(z.net, z.layer); }

Coord Board::maxClearance() const {
  Coord m = 0;
  for (auto& nc : netClasses) m = std::max(m, nc.clearance);
  for (auto& r : layerRules) m = std::max(m, r.clearance);
  for (auto& p : pairRules) m = std::max(m, p.clearance);
  return m;
}

int Board::findNetClass(const std::string& name) const {
  for (int i = 0; i < int(netClasses.size()); ++i)
    if (netClasses[i].name == name) return i;
  return -1;
}

std::vector<int> Board::outlineDepth() const {
  std::vector<int> depth(outline.size(), 0);
  for (size_t i = 0; i < outline.size(); ++i)
    for (size_t k = 0; k < outline.size(); ++k)
      if (k != i && !outline[i].empty() && outline[k].size() >= 3 && pointInPolygon(outline[i].front(), outline[k])) ++depth[i];
  return depth;
}

bool Board::onBoard(Vec2 p) const {
  return r::count_if(outline, [&](const Polyline& loop) { return loop.size() >= 3 && pointInPolygon(p, loop); }) % 2 == 1;
}

int Board::findComponent(const std::string& ref) const {
  for (int i = 0; i < int(components.size()); ++i)
    if (components[i].ref == ref) return i;
  return -1;
}

std::vector<Attribute> Board::attributesOf(int comp) const {
  const Component& c = components[size_t(comp)];
  std::vector<Attribute> out{{"RefDes", c.ref}};
  for (const Attribute& a : c.attrs)
    if (a.name != "RefDes") out.push_back(a);
  // (A value the file gave as another attribute, «Type» or «PartName», is that one.)
  if (!c.value.empty() && r::none_of(c.attrs, [&](const Attribute& a) { return a.name == "Value" || a.value == c.value; }))
    out.push_back({"Value", c.value});
  return out;
}

std::string Board::attributeValue(int comp, std::string_view name) const {
  for (Attribute& a : attributesOf(comp))
    if (a.name == name) return std::move(a.value);
  return {};
}

int Board::labelOf(int comp, std::string_view attr) const {
  for (int i = 0; i < int(texts.size()); ++i)
    if (texts[size_t(i)].component == comp && texts[size_t(i)].attr == attr) return i;
  return -1;
}

int Board::addLabel(int comp, const std::string& attr) {
  if (int was = labelOf(comp, attr); was >= 0) return was;
  const Component& c = components[size_t(comp)];
  Text t;
  if (int ref = labelOf(comp, "RefDes"); ref >= 0) {
    const Text& like = texts[size_t(ref)];
    t.layer = like.layer;
    t.style = like.style;
    t.angle = like.angle;
    t.mirror = like.mirror;
  } else {
    for (LayerId l = 0; l < LayerId(layers.size()); ++l) {
      if (layers[size_t(l)].kind != LayerKind::Silk) continue;
      if (t.layer < 0) t.layer = l;
      if (layers[size_t(l)].side == c.side) {
        t.layer = l;
        break;
      }
    }
    if (t.layer < 0) return -1;
    // Along the component, read from below or from the right.
    t.angle = std::fmod(c.angle + 360.0, 180.0);
    if (t.angle > 90.0 + 1e-9) t.angle -= 180.0;
    t.angle = std::fmod(t.angle + 360.0, 360.0);
    t.mirror = c.side == Side::Bottom;
  }
  t.align = TextAlign::CM;
  t.component = comp;
  t.attr = attr;
  t.text = attributeValue(comp, attr);
  BBox local = componentBounds(*this, comp);
  t.pos = local.valid() ? c.toBoard(local.center()) : c.pos.v();
  // Below the labels already standing there, a line apart.
  const double line = double(styleOf(t).height) * 1.5;
  const Vec2 down = rotateBoard({0, line}, t.angle);
  for (bool taken = true; taken;) {
    taken = false;
    for (const Text& o : texts)
      if (o.component == comp && (o.pos - t.pos).len() < line / 2) taken = true;
    if (taken) t.pos += down;
  }
  texts.push_back(std::move(t));
  return int(texts.size()) - 1;
}

void Board::updateLabels() {
  for (Text& t : texts)
    if (t.component >= 0 && t.component < int(components.size())) t.text = attributeValue(t.component, t.attr);
}

void Board::updatePadPositions(int comp) {
  auto& c = components[comp];
  for (int pi : c.pads) {
    Pad& p = pads[pi];
    p.pos = c.pos + Point(rotateBoard(p.localPos.v(), c.angle));
    p.angle = std::fmod(p.localAngle + c.angle + 720.0, 360.0);
  }
}

Vec2 arcMiddle(Vec2 a, Vec2 b, double deg) {
  deg = std::clamp(deg, -359.9, 359.9);
  Vec2 d = b - a;
  // Board frame is Y down: a turn counter-clockwise on screen bulges to the chord's +perp side.
  return (a + b) * 0.5 + d.perp().normalized() * (d.len() / 2 * std::tan(degToRad(deg) / 4));
}

double arcAngle(Vec2 a, Vec2 m, Vec2 b) {
  if (std::abs(orient(a, b, m)) < 1e-6 * (b - a).len2()) return 0;
  auto arc = ArcGeom::fromThreePoints(a, m, b);
  return arc.valid ? -radToDeg(arc.sweep) : 0;
}

Graphic roundedPolygon(const std::vector<Vec2>& corners, const std::vector<double>& radii) {
  Graphic g;
  g.kind = GraphicKind::Poly;
  g.filled = true;
  const size_t n = corners.size();
  auto turn = [&](size_t i) { return std::abs(orient(corners[(i + n - 1) % n], corners[i], corners[(i + 1) % n])); };
  for (size_t i = 0; i < n; ++i) {
    const Vec2 v = corners[i], p = corners[(i + n - 1) % n], q = corners[(i + 1) % n];
    const double r = i < radii.size() ? radii[i] : 0;
    const Vec2 up = (p - v).normalized(), uq = (q - v).normalized();
    const double cosA = std::clamp(up.dot(uq), -1.0, 1.0), half = std::acos(cosA) / 2;  // half the inner angle
    // The tangent points: r / tan(half) from the corner along each side, within it.
    const double t = r > 0 && half > 1e-6 && turn(i) > 0 ? r / std::tan(half) : 0;
    if (t <= 0 || t > (p - v).len() + 1 || t > (q - v).len() + 1) {
      g.pts.push_back(v);
      g.arcs.push_back(0);
      continue;
    }
    const Vec2 a = v + up * t, b = v + uq * t;
    const Vec2 bis = (up + uq).normalized();
    const Vec2 c = v + bis * (r / std::sin(half)), m = c - bis * r;
    g.pts.push_back(a);
    g.arcs.push_back(arcAngle(a, m, b));
    g.pts.push_back(b);
    g.arcs.push_back(0);
  }
  if (!g.hasArcs()) g.arcs.clear();
  return g;
}

void polygonCorners(const Graphic& poly, std::vector<Vec2>& corners, std::vector<double>& radii, double tol) {
  corners.clear();
  radii.clear();
  const size_t n = poly.pts.size();
  if (n < 3) return;
  // A side that is an arc tangent to the straight sides before and after it: a rounded corner.
  std::vector<char> rounding(n, 0);
  std::vector<double> radius(n, 0);
  std::vector<Vec2> corner(n);
  for (size_t k = 0; k < n; ++k) {
    const double deg = poly.arcOf(k);
    if (deg == 0 || std::abs(deg) >= 180 || poly.arcOf((k + n - 1) % n) != 0 || poly.arcOf((k + 1) % n) != 0) continue;
    const Vec2 p0 = poly.pts[(k + n - 1) % n], a = poly.pts[k], b = poly.pts[(k + 1) % n], q0 = poly.pts[(k + 2) % n];
    auto arc = ArcGeom::fromThreePoints(a, arcMiddle(a, b, deg), b);
    if (!arc.valid) continue;
    const Vec2 da = (a - p0).normalized(), db = (q0 - b).normalized();
    // Tangent: the radius at each end square to its side.
    if (std::abs((a - arc.center).normalized().dot(da)) > 1e-3 || std::abs((b - arc.center).normalized().dot(db)) > 1e-3) continue;
    const double den = da.cross(db);
    if (std::abs(den) < 1e-9) continue;
    const double s = (b - a).cross(db) / den;
    if (s <= 0) continue;  // the sides meet behind the arc: no corner of theirs is rounded by it
    corner[k] = a + da * s;
    radius[k] = arc.radius;
    rounding[k] = 1;
  }
  for (size_t k = 0; k < n; ++k) {
    if (rounding[(k + n - 1) % n]) continue;  // (the end of a rounding: its corner came with it)
    if (rounding[k]) {
      corners.push_back(corner[k]);
      radii.push_back(radius[k]);
      continue;
    }
    corners.push_back(poly.pts[k]);
    radii.push_back(0);
    if (const double deg = poly.arcOf(k); deg != 0) {  // another arc: in chords
      const Vec2 a = poly.pts[k], b = poly.pts[(k + 1) % n];
      if (auto arc = ArcGeom::fromThreePoints(a, arcMiddle(a, b, deg), b); arc.valid) {
        const Polyline pl = arc.tessellate(tol);
        for (size_t i = 1; i + 1 < pl.size(); ++i) {
          corners.push_back(pl[i]);
          radii.push_back(0);
        }
      }
    }
  }
}

double arcAngleForRadius(Vec2 a, Vec2 b, double r, double deg) {
  const double half = (b - a).len() / 2;
  if (half <= 0 || r < half) return 0;
  double t = radToDeg(2 * std::asin(std::min(1.0, half / r)));
  if (std::abs(deg) > 180) t = 360 - t;
  return deg < 0 ? -t : t;
}

double arcAngleAbout(Vec2 a, Vec2 b, Vec2 c, double deg) {
  const Vec2 m = (a + b) * 0.5, n = (b - a).perp().normalized();
  if (n.len2() == 0) return deg;
  const Vec2 o = m + n * (c - m).dot(n);
  const double angA = std::atan2(a.y - o.y, a.x - o.x), angB = std::atan2(b.y - o.y, b.x - o.x);
  // (deg + is a board sweep -: the board frame is Y down, arcAngle.)
  return deg > 0 ? radToDeg(normalizeAngle(angA - angB)) : -radToDeg(normalizeAngle(angB - angA));
}

bool Graphic::hasArcs() const {
  return r::any_of(arcs, [](double x) { return x != 0; });
}

Polyline Graphic::path(double tol) const {
  switch (kind) {
    case GraphicKind::Line: return {a, b};
    case GraphicKind::Arc: {
      auto arc = ArcGeom::fromThreePoints(a, m, b);
      return arc.valid ? arc.tessellate(tol) : Polyline{a, b};
    }
    case GraphicKind::Circle: return Shape::circle(a, (b - a).len()).outline(tol);
    case GraphicKind::Rect: return {a, {b.x, a.y}, b, {a.x, b.y}};
    case GraphicKind::Poly: {
      if (!hasArcs()) return pts;
      Polyline out;
      for (size_t k = 0; k < pts.size(); ++k) {
        Vec2 p = pts[k], q = pts[(k + 1) % pts.size()];
        out.push_back(p);
        if (double deg = arcOf(k); deg != 0 && p != q) {
          auto arc = ArcGeom::fromThreePoints(p, arcMiddle(p, q, deg), q);
          if (arc.valid) {
            auto pl = arc.tessellate(tol);
            out.insert(out.end(), pl.begin() + 1, pl.end() - 1);
          }
        }
      }
      return out;
    }
  }
  return {};
}

BBox Graphic::bbox() const {
  BBox bb;
  for (Vec2 p : path(2000)) bb.add(p);
  return bb;
}

void Graphic::mirrorArcs() {
  for (double& x : arcs) x = -x;
}

void Zone::setShape(std::vector<Graphic> figs) {
  outline.clear();
  for (Graphic& g : figs) {
    if (g.closed()) {
      g.filled = true;
      outline = g.path();
      figs.resize(1);  // (a closed figure is the area alone)
      break;
    }
    // A line of figures end to start: the joints once.
    for (Vec2 p : g.path())
      if (outline.empty() || outline.back() != p) outline.push_back(p);
  }
  shape = std::move(figs);
}

static Vec2 rotAround(Vec2 p, Vec2 c, double deg) { return c + rotateBoard(p - c, deg); }

void Board::moveComponent(int comp, Point newPos) {
  auto& c = components[comp];
  Point d = newPos - c.pos;
  Vec2 dv = d.v();
  c.pos = newPos;
  for (auto& g : c.graphics) {
    g.a += dv; g.b += dv; g.m += dv;
    for (auto& p : g.pts) p += dv;
  }
  for (Text& t : texts)
    if (t.component == comp) t.pos += dv;
  updatePadPositions(comp);
}

void Board::rotateComponent(int comp, double deltaDeg) {
  auto& c = components[comp];
  Vec2 o = c.pos.v();
  c.angle = std::fmod(c.angle + deltaDeg + 720.0, 360.0);
  for (auto& g : c.graphics) {
    if (g.kind == GraphicKind::Rect) {
      g.kind = GraphicKind::Poly;
      g.pts = {g.a, {g.b.x, g.a.y}, g.b, {g.a.x, g.b.y}};
    }
    g.a = rotAround(g.a, o, deltaDeg);
    g.b = rotAround(g.b, o, deltaDeg);
    g.m = rotAround(g.m, o, deltaDeg);
    for (auto& p : g.pts) p = rotAround(p, o, deltaDeg);
  }
  for (Text& t : texts)
    if (t.component == comp) {
      t.pos = rotAround(t.pos, o, deltaDeg);
      labelTurned(t, deltaDeg);
    }
  updatePadPositions(comp);
}

void Board::labelTurned(Text& t, double deltaDeg) const {
  if (settings.labels.rotateWithComp) t.angle = std::fmod(t.angle + deltaDeg + 720.0, 360.0);
  orientLabel(t);
}

void Board::orientLabel(Text& t) const {
  const LabelSettings& s = settings.labels;
  if (!s.useOrientRules || t.component < 0 || t.component >= int(components.size())) return;
  const double a = std::fmod(t.angle + 720.0, 360.0);
  const double quarter = std::round(a / 90.0);
  if (std::abs(a - quarter * 90.0) > 1e-6) return;  // at an angle of its own: the rules are not for it
  const bool bottom = components[size_t(t.component)].side == Side::Bottom;
  const bool vertical = int(quarter) % 2 == 1;
  const bool turned = vertical ? (bottom ? s.bottomVertRotate : s.topVertRotate) : (bottom ? s.bottomHorzRotate : s.topHorzRotate);
  const double want = vertical ? (turned ? 270.0 : 90.0) : (turned ? 180.0 : 0.0);
  if (std::abs(std::fmod(a, 360.0) - want) < 1e-6) return;
  // About the middle of the text: it stays where it is, read the other way.
  auto middle = [&] {
    const auto box = textBox(t);
    return (box[0] + box[1] + box[2] + box[3]) * 0.25;
  };
  const Vec2 was = middle();
  t.angle = want;
  t.pos = t.pos + (was - middle());
}

std::vector<Shape> Keepout::shapes() const {
  std::vector<Shape> out;
  for (const Graphic& g : shape) {
    if (g.kind == GraphicKind::Circle && g.filled) {
      out.push_back(Shape::circle(g.a, (g.b - g.a).len()));
      continue;
    }
    auto pts = g.path();
    if (isArea(g)) {
      if (pts.size() >= 3) out.push_back(Shape::polygon(pts));
    } else {
      // A barrier: lines, arcs and a circle's rim (round, back to its start).
      if (g.closed() && !pts.empty()) pts.push_back(pts.front());
      for (size_t i = 1; i < pts.size(); ++i) out.push_back(Shape::capsule(pts[i - 1], pts[i], 0));
    }
  }
  return out;
}

Board::ComponentExtent Board::componentExtent(int comp) const {
  ComponentExtent e;
  const Component& c = components[size_t(comp)];
  auto add = [&](Shape s, LayerId layer, LayerMask copper) {
    e.box.add(s.bbox());
    e.items.push_back({std::move(s), layer, copper});
  };
  for (const Graphic& g : c.graphics) {
    if (g.layer < 0 || g.layer >= LayerId(layers.size()) || !layers[size_t(g.layer)].placement) continue;
    if (g.kind == GraphicKind::Circle) {
      add(Shape::circle(g.a, (g.b - g.a).len() + g.width / 2.0), g.layer, 0);
      continue;
    }
    auto pts = g.path();
    if (g.closed() && pts.size() >= 3) add(Shape::polygon(pts, g.width / 2.0), g.layer, 0);
    else
      for (size_t i = 1; i < pts.size(); ++i) add(Shape::capsule(pts[i - 1], pts[i], g.width / 2.0), g.layer, 0);
  }
  for (int p : c.pads) add(pads[size_t(p)].shapeGeom(), -1, pads[size_t(p)].copper);
  return e;
}

std::optional<Board::ComponentGap> Board::componentGap(int a, const ComponentExtent& ea, int b, const ComponentExtent& eb) const {
  std::optional<ComponentGap> out;
  if (!ea.box.valid() || !eb.box.valid()) return out;
  const Coord padClr = componentClearance(a, b, -1);
  // A pad and an outline meet when the outline's layer is of the pad's side (or of no side).
  auto ofSide = [&](LayerId layer, LayerMask copper) {
    const Side s = layers[size_t(layer)].side;
    if (s == Side::None) return true;
    const LayerId cu = s == Side::Top ? topCopper() : bottomCopper();
    return cu >= 0 && ((copper >> cu) & 1);
  };
  for (const auto& x : ea.items)
    for (const auto& y : eb.items) {
      Coord req = padClr;
      if (x.layer >= 0 && y.layer >= 0) {
        if (x.layer != y.layer) continue;
        req = componentClearance(a, b, x.layer);
      } else if (x.layer < 0 && y.layer < 0) {
        if (!(x.copper & y.copper)) continue;
      } else if (!(x.layer >= 0 ? ofSide(x.layer, y.copper) : ofSide(y.layer, x.copper))) continue;
      const double cut = double(req) + (out ? std::max(0.0, out->margin) : 0.0);
      if (!x.shape.bbox().inflated(cut).intersects(y.shape.bbox()) && out) continue;
      const double d = x.shape.distance(y.shape);
      if (!out || d - double(req) < out->margin) {
        const BBox xb = x.shape.bbox(), yb = y.shape.bbox();
        // (where: the middle of what the two boxes share, else between them)
        const Vec2 at{(std::max(xb.minX, yb.minX) + std::min(xb.maxX, yb.maxX)) / 2, (std::max(xb.minY, yb.minY) + std::min(xb.maxY, yb.maxY)) / 2};
        out = ComponentGap{d - double(req), d, req, at};
      }
    }
  return out;
}

std::optional<Board::ComponentGap> Board::componentEdgeGap(const ComponentExtent& e) const {
  std::optional<ComponentGap> out;
  for (const auto& x : e.items)
    for (const auto& loop : outline)
      for (size_t i = 0; i < loop.size(); ++i) {
        const Vec2 p = loop[i], q = loop[(i + 1) % loop.size()];
        const double d = x.shape.distanceToSegment(p, q);
        if (!out || d < out->distance) {
          const BBox xb = x.shape.bbox();
          out = ComponentGap{d - double(edgeCompClearance), d, edgeCompClearance, Vec2{(xb.minX + xb.maxX) / 2, (xb.minY + xb.maxY) / 2}};
        }
      }
  // Off the board altogether: the distance to the edge says nothing, the component is beyond it.
  // (Across it with its middle beyond, the distance is below nought as it is: turned round it was a gap.)
  if (out && e.box.valid() && !onBoard(out->at)) {
    out->distance = -std::abs(out->distance);
    out->margin = out->distance - double(edgeCompClearance);
  }
  return out;
}

const TextStyle& Board::styleOf(const Text& t) const {
  static const TextStyle def;
  return t.style >= 0 && t.style < int(textStyles.size()) ? textStyles[size_t(t.style)] : def;
}

std::vector<int> textStyleUse(const Board& b) {
  std::vector<int> n(b.textStyles.size());
  for (const Text& t : b.texts)
    if (t.style >= 0 && t.style < int(n.size())) ++n[size_t(t.style)];
  return n;
}

void setTextStyles(Board& b, std::vector<TextStyle> styles, const std::vector<int>& origin) {
  std::vector<int> to(b.textStyles.size(), 0);  // a text whose style went takes the first
  for (auto [i, o] : v::enumerate(origin))
    if (o >= 0 && o < int(to.size())) to[size_t(o)] = int(i);
  for (Text& t : b.texts)
    if (t.style >= 0 && t.style < int(to.size())) t.style = to[size_t(t.style)];
  for (Component& c : b.components)
    for (Text& t : c.hiddenLabels)
      if (t.style >= 0 && t.style < int(to.size())) t.style = to[size_t(t.style)];
  b.textStyles = std::move(styles);
  if (b.textStyles.empty()) b.textStyles.push_back({});
}

namespace {

TextMeasure& textMeasure() {
  static TextMeasure m;
  return m;
}

}  // namespace

void setTextMeasure(TextMeasure m) { textMeasure() = std::move(m); }

TextLayout Board::textLayout(const Text& t) const {
  const TextStyle& st = styleOf(t);
  TextLayout l;
  l.lineHeight = double(st.height);
  for (auto part : std::string_view(t.text) | v::split('\n')) {
    std::string_view line(part.begin(), part.end());
    while (line.ends_with('\r')) line.remove_suffix(1);
    l.lines.push_back(line);
  }
  for (auto [i, line] : v::enumerate(l.lines)) {
    // UTF-8: a character is a byte that does not continue one.
    TextExtent e = textMeasure() ? textMeasure()(st, line)
                                 : TextExtent{0.5 * l.lineHeight * double(r::count_if(line, [](char c) { return (c & 0xC0) != 0x80; }))};
    l.width = std::max(l.width, e.width);
    if (i == 0) l.rise = e.rise;
  }
  int col = int(t.align) % 3, row = int(t.align) / 3;  // 0 left/top, 1 centre/middle, 2 right/bottom
  double h = l.height() + l.rise;                       // the block aligned
  l.left = -l.width * col / 2.0;
  l.top = -h * row / 2.0 + h - l.lineHeight;
  return l;
}

std::array<Vec2, 4> Board::textBox(const Text& t) const {
  TextLayout l = textLayout(t);
  double x0 = l.left, y0 = l.top - l.rise, x1 = l.left + std::max(l.width, l.lineHeight / 2), y1 = l.top + l.height();
  std::array<Vec2, 4> c{Vec2{x0, y0}, Vec2{x1, y0}, Vec2{x1, y1}, Vec2{x0, y1}};
  for (auto& p : c) {
    if (t.mirror) p.x = -p.x;
    p = t.pos + rotateBoard(p, t.angle);
  }
  return c;
}

BBox Board::bbox() const {
  BBox b;
  for (auto& c : outline)
    for (auto& p : c) b.add(p);
  if (!b.valid()) {
    for (auto& p : pads) b.add(p.shapeGeom().bbox());
    for (auto& t : tracks) { b.add(t.a.v()); b.add(t.b.v()); }
    for (auto& z : zones)
      for (Vec2 p : z.outline) b.add(p);
    if (!b.valid())
      for (auto& g : graphics) b.add(g.bbox());
  }
  return b;
}

void Board::clearRouting(bool keepLocked) {
  std::erase_if(tracks, [&](const Track& t) { return !(keepLocked && t.locked) && !flexFixed(t.net); });
  std::erase_if(vias, [&](const Via& v) { return !(keepLocked && v.locked) && !flexFixed(v.net); });
}

}  // namespace xr
