#include "core/PlacementModel.h"

#include <array>
#include <cmath>
#include <limits>
#include <map>
#include <span>

#include "core/Fanouts.h"
#include "geom/Ranges.h"

namespace xr::place {

namespace {

constexpr double kFar = std::numeric_limits<double>::max();
constexpr double kChord = 10'000;  // nm: how far the bodies' outlines are off their arcs
constexpr std::uint8_t kTop = 1, kBottom = 2, kBoth = 3;

std::uint8_t sideBits(Side s) { return s == Side::Top ? kTop : s == Side::Bottom ? kBottom : kBoth; }

void finish(Part& p) {
  Vec2 c;
  for (Vec2 q : p.pts) p.box.add(q), c += q;
  p.mid = c / double(p.pts.size());
  p.box = p.box.inflated(p.r);
  auto face = [&](Vec2 n) {
    const double len = n.len();
    if (len < 1) return;
    n = n / len;
    double most = -kFar;
    for (Vec2 q : p.pts) most = std::max(most, n.dot(q));
    p.faces.push_back({n, most});
  };
  const size_t n = p.pts.size();
  if (n == 2) {
    const Vec2 d = p.pts[1] - p.pts[0];
    for (Vec2 f : {d, -d, d.perp(), -d.perp()}) face(f);
  } else if (n > 2) {
    const double turn = polygonArea(p.pts) > 0 ? -1 : 1;
    for (size_t i = 0; i < n; ++i) face((p.pts[(i + 1) % n] - p.pts[i]).perp() * turn);
  }
}

// How much the two pieces lack of being `need` apart, by the line that parts them best: nought when they are. (Two
// corners facing each other may be told nearer than they are, never further.)
double lack(const Part& a, Vec2 pa, const Part& b, Vec2 pb, double need) {
  const Vec2 d = pb - pa;
  if (b.box.minX + d.x - a.box.maxX >= need || a.box.minX - b.box.maxX - d.x >= need || b.box.minY + d.y - a.box.maxY >= need ||
      a.box.minY - b.box.maxY - d.y >= need)
    return 0;
  const double want = need + a.r + b.r;
  auto least = [](const Polyline& pts, Vec2 n) {
    double m = kFar;
    for (Vec2 q : pts) m = std::min(m, n.dot(q));
    return m;
  };
  double gap = -kFar;
  for (const Part::Face& f : a.faces)
    if (gap = std::max(gap, f.n.dot(d) + least(b.pts, f.n) - f.most); gap >= want) return 0;
  for (const Part::Face& f : b.faces)
    if (gap = std::max(gap, least(a.pts, f.n) - f.n.dot(d) - f.most); gap >= want) return 0;
  if (const Vec2 n = (d + b.mid - a.mid).normalized(); n != Vec2{} || gap == -kFar) {
    double most = -kFar;
    for (Vec2 q : a.pts) most = std::max(most, n.dot(q));
    gap = std::max(gap, n.dot(d) + least(b.pts, n) - most);
  }
  return std::max(0.0, want - gap);
}

Polyline corePoints(const Shape& s) { return s.outline(kChord); }

bool isConnector(const std::string& ref) {
  std::string head;
  for (char c : ref) {
    if (c >= '0' && c <= '9') break;
    head += c;
  }
  static const std::array<std::string_view, 11> kNames{"J", "P", "X", "XP", "XS", "XT", "XJ", "CN", "CON", "K", "JP"};
  return r::contains(kNames, head);
}

}  // namespace

double rowDistance(double d1, double d2, double d3, int tiers, int parts) {
  if (tiers < 1 || parts < 2) return d2;
  const double m = tiers, b = d3 + m * d2 + (m - 1) * d1, a = -(d3 - d1) * parts / 2;
  double h2 = 0;
  for (int j = 1; j <= parts; ++j) {
    const double wires = (d1 + d2) * m * (j - 1), along = a + b * (j - 1);
    h2 = std::max(h2, wires * wires - along * along);
  }
  return std::max(d2, std::sqrt(h2));
}

Model::Model(const Board& b, const PlacementOptions& o, std::vector<int> movers) : board(b), opt(o), area(o.area.valid() ? o.area : placementArea(b)) {
  // On a grid the user would have put them on: a tenth of a millimetre, or five mils.
  const double mils = b.designUnitNm / double(kNmPerMil);
  step = std::abs(mils - std::round(mils)) < 1e-6 && mils >= 1 ? 5.0 * double(kNmPerMil) : 1e5;
  wire = double(b.netClasses.front().trackWidth);
  gap = double(b.netClasses.front().clearance);
  movable = std::move(movers);
  comps.resize(b.components.size());
  for (int c : movable) comps[size_t(c)].moves = true;
  makeBodies();
  makeNets();
  if (opt.groups) makeCrews();
  makeHalos();
  makeField();
}

void Model::makeBodies() {
  Board w;
  w.layers = board.layers;
  w.components = board.components;
  w.pads = board.pads;
  const LayerId top = board.topCopper(), bottom = board.bottomCopper();
  auto padSides = [&](const Pad& p) -> std::uint8_t {
    if (!p.copper) return p.drill > 0 ? kBoth : 0;
    return std::uint8_t((top >= 0 && p.onLayer(top) ? kTop : 0) | (bottom >= 0 && p.onLayer(bottom) ? kBottom : 0));
  };
  for (size_t c = 0; c < comps.size(); ++c) {
    Comp& k = comps[c];
    k.start = {board.components[c].pos.v(), 0};
    const std::uint8_t own = sideBits(board.components[c].side);
    for (int rot = 0; rot < (k.moves ? 4 : 1); ++rot) {
      if (rot) w.rotateComponent(int(c), 90);
      const auto extent = w.componentExtent(int(c));
      const Vec2 at = w.components[c].pos.v();
      Body& body = k.body[rot];
      body.own = own;
      auto add = [&](Polyline pts, double r, std::uint8_t sides, bool isBody) {
        for (Vec2& p : pts) p = p - at;
        Part part;
        part.pts = pts.size() > 2 ? convexHull(std::move(pts)) : std::move(pts);
        if (part.pts.empty()) return;
        part.r = r;
        part.sides = sides;
        part.body = isBody;
        finish(part);
        body.box.add(part.box);
        body.sides |= sides;
        if (sides & own) body.parts.insert(body.parts.begin() + std::ptrdiff_t(body.outer++), std::move(part));
        else body.parts.push_back(std::move(part));
      };
      for (std::uint8_t side : {kTop, kBottom}) {
        Polyline outline, copper;
        for (const auto& it : extent.items)
          if (it.layer >= 0 && (sideBits(board.layers[size_t(it.layer)].side) & side))
            for (Vec2 p : corePoints(it.shape)) outline.push_back(p);
        // Without an outline of its own the component is what is drawn of it on the silk screen and its pads stand round.
        if (outline.empty() && (own & side)) {
          for (const Graphic& g : w.components[c].graphics)
            if (g.layer >= 0 && g.layer < LayerId(w.layers.size()) && w.layers[size_t(g.layer)].kind == LayerKind::Silk)
              for (Vec2 q : g.path(kChord)) copper.push_back(q);
          for (int p : w.components[c].pads)
            if (padSides(w.pads[size_t(p)]) & side)
              for (Vec2 q : corePoints(w.pads[size_t(p)].shapeGeom())) copper.push_back(q);
        }
        Polyline& of = outline.empty() ? copper : outline;
        if (of.size() > 2) of = convexHull(std::move(of));
        // The pads that stick out of it, and those on the side the component is not on, each by itself.
        for (int p : w.components[c].pads) {
          const Pad& pad = w.pads[size_t(p)];
          if (!(padSides(pad) & side)) continue;
          const Shape s = pad.drill > 0 && !pad.copper ? pad.holeShape() : pad.shapeGeom();
          const Polyline pts = corePoints(s);
          const bool inside = of.size() > 2 && r::all_of(pts, [&](Vec2 q) { return pointInPolygon(q, of) || distPointPolygon(q, of) < 1; });
          if (!inside) add(pts, kChord, side, false);
        }
        if (!of.empty()) add(of, kChord, side, true);
      }
    }
  }
  // A drawing round half the board with other components in it — a panel, a case — is no body: its pads are.
  const double whole = area.width() * area.height();
  for (size_t c = 0; c < comps.size(); ++c) {
    Comp& k = comps[c];
    Body& own = k.body[0];
    if (own.box.width() * own.box.height() < 0.5 * whole) continue;
    int within = 0;
    for (size_t o = 0; o < comps.size(); ++o)
      within += o != c && comps[o].body[0].box.valid() && (comps[o].body[0].sides & own.sides) && own.box.contains(comps[o].start.pos + comps[o].centre(0) - k.start.pos);
    if (within < 3) continue;
    own.parts.clear();
    own.own = 0;  // (all its pieces are looked at)
    for (int p : board.components[c].pads) {
      const Pad& pad = board.pads[size_t(p)];
      Part part;
      part.pts = corePoints(pad.drill > 0 && !pad.copper ? pad.holeShape() : pad.shapeGeom());
      for (Vec2& q : part.pts) q = q - k.start.pos;
      if (part.pts.size() > 2) part.pts = convexHull(std::move(part.pts));
      part.r = kChord;
      part.sides = padSides(pad);
      if (part.pts.empty() || !part.sides) continue;
      finish(part);
      own.parts.push_back(std::move(part));
    }
    k.moves = false;
    std::erase(movable, int(c));
  }
  const size_t n = comps.size();
  required_.assign(n * n, 0);
  std::vector<LayerId> outlines;
  for (LayerId l = 0; l < LayerId(board.layers.size()); ++l)
    if (board.layers[size_t(l)].placement) outlines.push_back(l);
  // (Their pads are of different nets, as a rule: apart by the nets' clearances too.)
  std::vector<Coord> copper(n, 0);
  for (size_t c = 0; c < n; ++c)
    for (int p : board.components[c].pads) copper[c] = std::max(copper[c], board.clearanceUpper(board.pads[size_t(p)].net, -1));
  for (int a : movable)
    for (size_t o = 0; o < n; ++o) {
      Coord need = std::max({board.componentClearance(a, int(o), -1), copper[size_t(a)], copper[o]});
      for (LayerId l : outlines) need = std::max(need, board.componentClearance(a, int(o), l));
      required_[size_t(a) * n + o] = required_[o * n + size_t(a)] = float(need);
      widest_ = std::max(widest_, double(need));
    }
}

void Model::makeNets() {
  std::vector<int> size(board.nets.size(), 0);
  for (const Pad& p : board.pads)
    if (p.net >= 0 && p.component >= 0) ++size[size_t(p.net)];
  nets.resize(board.nets.size());
  const std::vector<char> plane = planeNets(board);
  for (size_t c = 0; c < comps.size(); ++c) {
    Comp& k = comps[c];
    for (int p : board.components[c].pads) {
      const Pad& pad = board.pads[size_t(p)];
      if (pad.net < 0 || size[size_t(pad.net)] < 2) continue;
      nets[size_t(pad.net)].pins.push_back({int(c), int(k.pins.size())});
      k.pins.push_back(p);
      k.pinLayers.push_back(pad.copper);
      if (!r::contains(k.nets, pad.net)) k.nets.push_back(pad.net);
      for (int rot = 0; rot < 4; ++rot) k.off[rot].push_back(rot ? rotateBoard(pad.pos.v() - k.start.pos, 90.0 * rot) : pad.pos.v() - k.start.pos);
    }
  }
  // A plane layer joins its net wherever the pads stand.
  for (size_t n = 0; n < nets.size(); ++n)
    if (plane[n]) nets[n].weight = 0.1, nets[n].crosses = false;
}

void Model::makeCrews() {
  auto netOf = [&](int c, int k) { return board.pads[size_t(comps[size_t(c)].pins[size_t(k)])].net; };
  std::vector<int> chips, twos;
  for (int c = 0; c < int(comps.size()); ++c) {
    const Comp& k = comps[size_t(c)];
    if (k.nets.size() >= 4 && k.pins.size() >= 5) chips.push_back(c);
    if (k.moves && board.components[size_t(c)].pads.size() == 2 && k.nets.size() == 2) twos.push_back(c);
  }
  r::stable_partition(chips, [&](int c) { return !isConnector(board.components[size_t(c)].ref); });
  auto boxArea = [&](int c) { return comps[size_t(c)].body[0].box.width() * comps[size_t(c)].body[0].box.height(); };
  auto join = [&](int part, int own, int chip, int pin) {
    Comp& k = comps[size_t(part)];
    k.chip = chip, k.ownPin = own, k.chipPin = pin;
    comps[size_t(chip)].crew.push_back(part);
  };
  auto away = [&](int part, int chip) {
    return (comps[size_t(part)].start.pos + comps[size_t(part)].centre(0) - comps[size_t(chip)].start.pos - comps[size_t(chip)].centre(0)).len();
  };
  // The capacitors between two nets of many pins, the supply and its return: a chip on both has one at each of its
  // contacts of the supply, the small ones first, every chip its first before any its second, the nearest as it stands.
  std::vector<int> caps;
  for (int p : twos)
    if (std::min(nets[size_t(netOf(p, 0))].pins.size(), nets[size_t(netOf(p, 1))].pins.size()) >= 3) caps.push_back(p);
  r::stable_sort(caps, {}, boxArea);
  std::map<std::pair<int, int>, int> given;  // the chip, the supply net: the parts it has
  for (int p : caps) {
    int hot = 0;
    if (nets[size_t(netOf(p, 0))].pins.size() > nets[size_t(netOf(p, 1))].pins.size()) hot = 1;
    const int supply = netOf(p, hot), back = netOf(p, 1 - hot);
    int best = -1;
    std::tuple<int, double> key{};
    for (int c : chips) {
      const Comp& k = comps[size_t(c)];
      if (!r::contains(k.nets, supply) || !r::contains(k.nets, back) || isConnector(board.components[size_t(c)].ref) || boxArea(p) > boxArea(c)) continue;
      int contacts = 0;
      for (int i = 0; i < int(k.pins.size()); ++i) contacts += netOf(c, i) == supply;
      const int has = given[{c, supply}];
      if (has >= contacts) continue;
      const std::tuple<int, double> now{has, away(p, c)};
      if (best < 0 || now < key) best = c, key = now;
    }
    if (best < 0) continue;
    const Comp& k = comps[size_t(best)];
    std::vector<int> supplies;
    for (int i = 0; i < int(k.pins.size()); ++i)
      if (netOf(best, i) == supply) supplies.push_back(i);
    const int pin = supplies[size_t(given[{best, supply}]++)];
    int ground = -1;
    for (int i = 0; i < int(k.pins.size()); ++i)
      if (netOf(best, i) == back && (ground < 0 || (k.off[0][size_t(i)] - k.off[0][size_t(pin)]).len2() < (k.off[0][size_t(ground)] - k.off[0][size_t(pin)]).len2())) ground = i;
    join(p, hot, best, pin);
    const int t = int(ties.size());
    ties.push_back({{p, hot}, {best, pin}, 1.0});
    ties.push_back({{p, 1 - hot}, {best, ground}, 0.5});
    for (int i : {t, t + 1})
      for (int c : {p, best}) comps[size_t(c)].ties.push_back(i);
  }
  // The other two-pin parts: at the contact their shortest net leads to.
  for (int p : twos) {
    if (comps[size_t(p)].chip >= 0) continue;
    size_t least = 5;  // (a net of more is not this chip's alone)
    int own = -1;
    Pin at;
    for (int i : {0, 1}) {
      const Net& net = nets[size_t(netOf(p, i))];
      if (net.pins.size() >= least) continue;
      for (int c : chips) {
        const Pin* pin = nullptr;
        for (const Pin& q : net.pins)
          if (q.comp == c) pin = &q;
        if (!pin || boxArea(p) > boxArea(c)) continue;
        least = net.pins.size(), own = i, at = *pin;
        break;  // (the chips before the connectors)
      }
    }
    if (own >= 0) join(p, own, at.comp, at.k);
  }
  // Nearest the chip those whose other contact goes to a plane: nothing need pass them.
  for (Comp& k : comps)
    r::stable_partition(k.crew, [&](int p) { return !nets[size_t(netOf(p, 1 - comps[size_t(p)].ownPin))].crosses; });
}

void Model::makeHalos() {
  // Half the contacts' wires go out on the component's own layer, by the four sides; between two bodies there is
  // room for the wires of both.
  double bodies = 0, taken = 0;
  auto grown = [&](double by) {
    double s = 0;
    for (int c : movable) {
      const BBox& b = comps[size_t(c)].body[0].box;
      s += (b.width() + 2 * by * comps[size_t(c)].halo) * (b.height() + 2 * by * comps[size_t(c)].halo);
    }
    return s;
  };
  for (Comp& k : comps) k.halo = (wire + gap) * std::clamp(double(k.pins.size()) / 8.0, 0.25, 4.0);
  bodies = grown(0);
  const bool twoSides = r::any_of(movable, [&](int c) { return board.components[size_t(c)].side != board.components[size_t(movable.front())].side; });
  for (size_t c = 0; c < comps.size(); ++c)
    if (!comps[c].moves && comps[c].body[0].box.valid()) {
      BBox b = comps[c].body[0].box;
      b = {b.minX + comps[c].start.pos.x, b.minY + comps[c].start.pos.y, b.maxX + comps[c].start.pos.x, b.maxY + comps[c].start.pos.y};
      taken += std::max(0.0, std::min(b.maxX, area.maxX) - std::max(b.minX, area.minX)) * std::max(0.0, std::min(b.maxY, area.maxY) - std::max(b.minY, area.minY));
    }
  const double room = std::max(area.width() * area.height() - taken, bodies) * (twoSides ? 1.6 : 1.0);
  double scale = 1;
  while (scale > 0 && grown(scale) >= 0.65 * room) scale -= 0.25;
  setHaloScale(scale);
}

void Model::makeField() {
  for (const Polyline& loop : board.outline)
    for (size_t i = 0; i < loop.size(); ++i) {
      Side s{loop[i], loop[(i + 1) % loop.size()], {}};
      s.box.add(s.a), s.box.add(s.b);
      edge_.push_back(s);
    }
  for (const Keepout& k : board.keepouts)
    if (k.role == Keepout::Role::Place)
      for (Shape& s : k.shapes()) {
        const BBox box = s.bbox();
        barred_.push_back({std::move(s), box, sideBits(k.side)});
      }
  cell_ = std::max({area.width(), area.height(), 1.0}) / 100;
  nx_ = int(area.width() / cell_) + 1, ny_ = int(area.height() / cell_) + 1;
  field_.assign(size_t(nx_ + 1) * size_t(ny_ + 1), std::numeric_limits<float>::max());
  if (!edge_.empty())
    for (int j = 0; j <= ny_; ++j)
      for (int i = 0; i <= nx_; ++i) {
        const Vec2 p{area.minX + i * cell_, area.minY + j * cell_};
        double d = kFar;
        for (const Side& s : edge_) d = std::min(d, distPointSegment(p, s.a, s.b));
        field_[size_t(j) * size_t(nx_ + 1) + size_t(i)] = float(board.onBoard(p) ? d : -d);
      }
  // Components beside the board, an area round them: they are set out there, as TopoR does, to be moved on it whole.
  if (!edge_.empty() && r::none_of(field_, [](float d) { return d > 0; })) {
    offBoard = true;
    edge_.clear();
    r::fill(field_, std::numeric_limits<float>::max());
  }
  freeSum_.assign(size_t(nx_ + 1) * size_t(ny_ + 1), 0);
  for (int j = 0; j < ny_; ++j)
    for (int i = 0; i < nx_; ++i) {
      const Vec2 p{area.minX + (i + 0.5) * cell_, area.minY + (j + 0.5) * cell_};
      bool free = field_[size_t(j) * size_t(nx_ + 1) + size_t(i)] > 0;
      for (size_t c = 0; free && c < comps.size(); ++c)
        free = comps[c].moves || !comps[c].body[0].box.valid() || !comps[c].body[0].box.contains(p - comps[c].start.pos);
      auto at = [&](int x, int y) -> double& { return freeSum_[size_t(y) * size_t(nx_ + 1) + size_t(x)]; };
      at(i + 1, j + 1) = at(i, j + 1) + at(i + 1, j) - at(i, j) + (free ? cell_ * cell_ : 0);
    }
}

double Model::freeArea(const BBox& b) const {
  auto node = [&](double x, double lo, int n) { return std::clamp(int(std::round((x - lo) / cell_)), 0, n); };
  const int x0 = node(b.minX, area.minX, nx_), x1 = node(b.maxX, area.minX, nx_), y0 = node(b.minY, area.minY, ny_), y1 = node(b.maxY, area.minY, ny_);
  auto at = [&](int x, int y) { return freeSum_[size_t(y) * size_t(nx_ + 1) + size_t(x)]; };
  return at(x1, y1) - at(x0, y1) - at(x1, y0) + at(x0, y0);
}

bool Model::inPlace(int c, Pose p) const {
  const Body& body = comps[size_t(c)].body[p.rot];
  const BBox box{body.box.minX + p.pos.x, body.box.minY + p.pos.y, body.box.maxX + p.pos.x, body.box.maxY + p.pos.y};
  if (box.minX < area.minX || box.minY < area.minY || box.maxX > area.maxX || box.maxY > area.maxY) return false;
  for (const Barred& k : barred_) {
    if (!(k.sides & body.sides) || !k.box.intersects(box)) continue;
    for (const Part& part : body.parts) {
      if (!(part.sides & k.sides)) continue;
      Polyline pts = part.pts;
      for (Vec2& q : pts) q += p.pos;
      const Shape s = pts.size() == 1 ? Shape::circle(pts[0], part.r) : pts.size() == 2 ? Shape::capsule(pts[0], pts[1], part.r) : Shape::polygon(std::move(pts), part.r);
      if (s.distance(k.shape) <= 0) return false;
    }
  }
  if (edge_.empty()) return true;
  const Vec2 mid = box.center();
  const double reach = Vec2{box.width(), box.height()}.len() / 2, need = double(board.edgeCompClearance);
  const int i = std::clamp(int(std::round((mid.x - area.minX) / cell_)), 0, nx_), j = std::clamp(int(std::round((mid.y - area.minY) / cell_)), 0, ny_);
  const double off = (Vec2{area.minX + i * cell_, area.minY + j * cell_} - mid).len(), d = field_[size_t(j) * size_t(nx_ + 1) + size_t(i)];
  if (d - off >= reach + need) return true;
  if (d + off < 0) return false;
  if (!board.onBoard(mid)) return false;
  const BBox near = box.inflated(need);
  for (const Side& s : edge_) {
    if (!near.intersects(s.box)) continue;
    for (const Part& part : body.parts) {
      const Vec2 a = s.a - p.pos, b = s.b - p.pos;
      const double dist = part.pts.size() == 1 ? distPointSegment(part.pts[0], a, b) : distSegmentPolygon(a, b, part.pts);
      if (dist - part.r < need) return false;
    }
  }
  // (No side comes near a piece: it is on the board whole, or off it whole.)
  return r::all_of(body.parts, [&](const Part& part) { return board.onBoard(part.pts[0] + p.pos); });
}

double Model::lacks(int c, Pose p, int o, Pose q, bool any) const {
  const Comp &a = comps[size_t(c)], &b = comps[size_t(o)];
  const Body &x = a.body[p.rot], &y = b.body[q.rot];
  const double rule = double(required_[size_t(c) * comps.size() + size_t(o)]);
  const double room = std::max(rule, haloScale * (a.halo + b.halo));
  const Vec2 d = q.pos - p.pos;
  if (y.box.minX + d.x - x.box.maxX >= room || x.box.minX - y.box.maxX - d.x >= room || y.box.minY + d.y - x.box.maxY >= room || x.box.minY - y.box.maxY - d.y >= room)
    return 0;
  // (Of one side: what they have on the other lies under them, and is as far apart as they are at the least.)
  const bool alike = x.own == y.own && x.own;
  const auto some = [&](const Body& k) { return std::span(k.parts).first(alike ? k.outer : k.parts.size()); };
  double most = 0;
  for (const Part& s : some(x))
    for (const Part& t : some(y))
      if (s.sides & t.sides) {
        most = std::max(most, lack(s, p.pos, t, q.pos, s.body && t.body ? room : rule));
        if (any && most > 0) return most;
      }
  return most;
}

void Model::setHaloScale(double s) {
  haloScale = std::max(s, 0.0);
  for (Comp& k : comps)
    for (Body& b : k.body)
      if (b.box.valid()) b.near = b.box.inflated(haloScale * k.halo + widest_ / 2 + 1);
}

bool Model::fits(int c, Pose p, const Layout& l, const std::vector<char>& there, const std::vector<int>* skip) const {
  if (!inPlace(c, p)) return false;
  for (size_t o = 0; o < comps.size(); ++o)
    if (int(o) != c && there[o] && !(skip && r::contains(*skip, int(o))) && !clear(c, p, int(o), l[o])) return false;
  return true;
}

Layout Model::start() const { return comps | v::transform(&Comp::start) | r::to<Layout>(); }

PlacementPoses Model::poses(const Layout& l) const {
  PlacementPoses out;
  for (size_t c = 0; c < comps.size(); ++c) {
    out.pos.push_back(Point(l[c].pos));
    out.angle.push_back(std::fmod(board.components[c].angle + 90.0 * l[c].rot, 360.0));
  }
  return out;
}

// ---------------------------------------------------------------------------------------------------------------

Score::Score(const Model& m, Layout l) : m_(m), l_(std::move(l)), trees_(m.nets.size()), inMove_(m.nets.size(), 0), tieIn_(m.ties.size(), 0) {
  for (size_t n = 0; n < trees_.size(); ++n) {
    grow(int(n), trees_[n]);
    cost_ += m_.nets[n].weight * trees_[n].length;
  }
  for (size_t t = 0; t < m_.ties.size(); ++t) cost_ += tieLength(int(t));
  for (size_t a = 0; a < trees_.size(); ++a)
    if (m_.nets[a].crosses)
      for (size_t b = a + 1; b < trees_.size(); ++b)
        if (m_.nets[b].crosses) {
          const int x = crossingsOf(trees_[a], trees_[b]);
          trees_[a].crossings += x, trees_[b].crossings += x, crossings_ += x;
        }
  cost_ += m_.opt.crossing * crossings_;
}

double Score::length() const { return r::fold_left(trees_ | v::transform(&Tree::length), 0.0, std::plus{}); }

double Score::tieLength(int tie) const {
  const Model::Tie& t = m_.ties[size_t(tie)];
  return t.weight * (m_.pinAt(l_, t.a) - m_.pinAt(l_, t.b)).len();
}

// The shortest tree over the net's pins (Prim).
void Score::grow(int net, Tree& t) {
  t.links.clear();
  t.box = {};
  t.length = 0;
  t.crossings = 0;
  const auto& pins = m_.nets[size_t(net)].pins;
  const size_t n = pins.size();
  if (n < 2) return;
  at_.resize(n), on_.resize(n);
  for (size_t i = 0; i < n; ++i) {
    at_[i] = m_.pinAt(l_, pins[i]);
    on_[i] = m_.comps[size_t(pins[i].comp)].pinLayers[size_t(pins[i].k)];
    t.box.add(at_[i]);
  }
  near_.assign(n, kFar);
  from_.assign(n, 0);
  size_t last = 0;
  near_[0] = -1;
  for (size_t left = n - 1; left; --left) {
    size_t next = 0;
    double best = kFar;
    for (size_t i = 0; i < n; ++i) {
      if (near_[i] < 0) continue;
      const double d = (at_[i] - at_[last]).len2();
      if (d < near_[i]) near_[i] = d, from_[i] = int(last);
      if (near_[i] < best) best = near_[i], next = i;
    }
    const size_t f = size_t(from_[next]);
    t.links.push_back({at_[f], at_[next], on_[f] & on_[next]});
    t.length += std::sqrt(best);
    near_[next] = -1;
    last = next;
  }
}

int Score::crossingsOf(const Tree& a, const Tree& b) {
  if (!a.box.intersects(b.box)) return 0;
  int n = 0;
  for (const Link& s : a.links) {
    const double x0 = std::min(s.a.x, s.b.x), x1 = std::max(s.a.x, s.b.x), y0 = std::min(s.a.y, s.b.y), y1 = std::max(s.a.y, s.b.y);
    if (x0 >= b.box.maxX || x1 <= b.box.minX || y0 >= b.box.maxY || y1 <= b.box.minY) continue;
    const Vec2 d = s.b - s.a;
    for (const Link& t : b.links) {
      if ((t.a.x >= x1 && t.b.x >= x1) || (t.a.x <= x0 && t.b.x <= x0) || (t.a.y >= y1 && t.b.y >= y1) || (t.a.y <= y0 && t.b.y <= y0)) continue;
      if (s.layers && t.layers && !(s.layers & t.layers)) continue;  // each on its own layer
      const double p = d.cross(t.a - s.a), q = d.cross(t.b - s.a);
      if ((p > 0) == (q > 0) || p == 0 || q == 0) continue;
      const Vec2 e = t.b - t.a;
      const double u = e.cross(s.a - t.a), w = e.cross(s.b - t.a);
      n += (u > 0) != (w > 0) && u != 0 && w != 0;
    }
  }
  return n;
}

bool Score::move(const std::vector<Move>& moves, double most) {
  nets_.clear(), ties_.clear();
  for (const Move& mv : moves) {
    const Model::Comp& k = m_.comps[size_t(mv.comp)];
    for (int n : k.nets)
      if (!std::exchange(inMove_[size_t(n)], 1)) nets_.push_back(n);
    for (int t : k.ties)
      if (!std::exchange(tieIn_[size_t(t)], 1)) ties_.push_back(t);
  }
  if (fresh_.size() < nets_.size()) fresh_.resize(nets_.size());
  std::vector<Pose> was(moves.size());
  double change = 0;
  int atMost = 0;  // crossings that can go
  for (int t : ties_) change -= tieLength(t);
  for (size_t i = 0; i < moves.size(); ++i) was[i] = std::exchange(l_[size_t(moves[i].comp)], moves[i].to);
  for (int t : ties_) change += tieLength(t);
  for (size_t i = 0; i < nets_.size(); ++i) {
    const size_t n = size_t(nets_[i]);
    grow(nets_[i], fresh_[i]);
    change += m_.nets[n].weight * (fresh_[i].length - trees_[n].length);
    atMost += trees_[n].crossings;
  }
  bool good = change - m_.opt.crossing * atMost <= most;
  int before = 0, after = 0;
  if (good && m_.opt.crossing > 0) {
    // (The crossings of two nets of the move are in the counts of both.)
    for (size_t i = 0; i < nets_.size(); ++i) {
      const size_t n = size_t(nets_[i]);
      if (!m_.nets[n].crosses) continue;
      before += 2 * trees_[n].crossings;
      for (size_t k = 0; k < i; ++k)
        if (m_.nets[size_t(nets_[k])].crosses) {
          before -= 2 * crossingsOf(trees_[n], trees_[size_t(nets_[k])]);
          const int x = crossingsOf(fresh_[i], fresh_[k]);
          fresh_[i].crossings += x, fresh_[k].crossings += x, after += x;
        }
    }
    before /= 2;
    good = change + m_.opt.crossing * (after - before) <= most;
    for (size_t i = 0; good && i < nets_.size(); ++i) {
      if (!m_.nets[size_t(nets_[i])].crosses) continue;
      for (size_t o = 0; o < trees_.size(); ++o)
        if (!inMove_[o] && m_.nets[o].crosses && !trees_[o].links.empty()) {
          const int x = crossingsOf(fresh_[i], trees_[o]);
          fresh_[i].crossings += x, after += x;
        }
      good = change + m_.opt.crossing * (after - before) <= most;
    }
  }
  if (good) {
    // The other nets lose the crossings with the old trees and get those with the new.
    if (m_.opt.crossing > 0)
      for (size_t i = 0; i < nets_.size(); ++i) {
        const size_t n = size_t(nets_[i]);
        if (!m_.nets[n].crosses) continue;
        for (size_t o = 0; o < trees_.size(); ++o)
          if (!inMove_[o] && m_.nets[o].crosses && !trees_[o].links.empty()) trees_[o].crossings += crossingsOf(fresh_[i], trees_[o]) - crossingsOf(trees_[n], trees_[o]);
      }
    for (size_t i = 0; i < nets_.size(); ++i) std::swap(trees_[size_t(nets_[i])], fresh_[i]);
    crossings_ += after - before;
    cost_ += change + m_.opt.crossing * (after - before);
  } else {
    for (size_t i = 0; i < moves.size(); ++i) l_[size_t(moves[i].comp)] = was[i];
  }
  for (int n : nets_) inMove_[size_t(n)] = 0;
  for (int t : ties_) tieIn_[size_t(t)] = 0;
  return good;
}

}  // namespace xr::place
