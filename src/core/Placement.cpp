#include "core/Placement.h"

#include <array>
#include <chrono>
#include <cmath>
#include <limits>
#include <mutex>

#include "core/Parallel.h"
#include "core/PlacementModel.h"
#include "core/ZoneFill.h"
#include "geom/Ranges.h"

namespace xr {

using namespace place;

namespace {

constexpr double kFar = std::numeric_limits<double>::max();
constexpr double kTolerance = 2000;  // nm: as the DRC's

// The same numbers on every platform (the distributions of <random> are not).
struct Rng {
  std::uint64_t s;
  explicit Rng(std::uint64_t seed) : s(seed * 0x9E3779B97F4A7C15ull + 0x1234567) {}
  std::uint64_t next() {  // splitmix64
    std::uint64_t z = (s += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
  }
  double unit() { return double(next() >> 11) * 0x1.0p-53; }
  double about(double half) { return (2 * unit() - 1) * half; }
  int below(int n) { return int(next() % std::uint64_t(n)); }
};

struct Stop {
  const std::atomic<bool>* cancel;
  std::chrono::steady_clock::time_point end;
  bool timed;
  bool operator()() const { return (cancel && cancel->load(std::memory_order_relaxed)) || (timed && std::chrono::steady_clock::now() >= end); }
};

// The components in the order they are given places: the largest first, a chip's parts right after it.
std::vector<int> placingOrder(const Model& m) {
  auto size = [&](int c) { return m.comps[size_t(c)].body[0].box.width() * m.comps[size_t(c)].body[0].box.height(); };
  std::vector<int> heads, out;
  for (int c : m.movable)
    if (m.comps[size_t(c)].chip < 0) heads.push_back(c);
  r::stable_sort(heads, std::greater{}, [&](int c) { return size(c) * (m.comps[size_t(c)].crew.empty() ? 1 : 4); });
  for (size_t c = 0; c < m.comps.size(); ++c)  // (of the chips that stand)
    if (!m.comps[c].moves) out.append_range(m.comps[c].crew);
  for (int c : heads) {
    out.push_back(c);
    out.append_range(m.comps[size_t(c)].crew);
  }
  return out;
}

// The place nearest to the wanted one where the component fits, by rings of a grid; the turn wanted before the others.
std::optional<Pose> nearestFit(const Model& m, int c, Pose want, const Layout& l, const std::vector<char>& there, bool turn, const Stop& stop) {
  const Model::Comp& k = m.comps[size_t(c)];
  const BBox& box = k.body[want.rot].box;
  const double g = std::max(m.step, std::min(box.width(), box.height()) / 4);
  const int last = int(std::max(m.area.width(), m.area.height()) / g) + 1;
  const Vec2 mid = want.pos + k.centre(want.rot);
  std::optional<Pose> best;
  double least = kFar;
  auto look = [&](int i, int j) {
    const double d = Vec2{i * g, j * g}.len();
    if (d >= least) return;
    for (int t = 0; t < (turn ? 4 : 1); ++t) {
      const int rot = (want.rot + t) % 4;
      const double cost = d + (t ? g : 0);  // (turned: a little further is as good)
      if (cost >= least) break;
      const Pose p{m.snap(mid + Vec2{i * g, j * g} - k.centre(rot)), rot};
      if (m.fits(c, p, l, there)) best = p, least = cost;
    }
  };
  if (m.fits(c, want, l, there)) return want;  // (off the grid, when it stands there)
  for (int ring = 0; ring <= last && ring * g < least; ++ring) {
    if (ring == 0) look(0, 0);
    for (int i = -ring; i < ring; ++i) look(i, -ring), look(ring, i), look(-i, ring), look(-ring, -i);
    if (stop()) break;
  }
  return best;
}

// Every component to the nearest free place to the one it has in `l`; false when some got none (they keep theirs).
bool legalize(const Model& m, Layout& l, bool turn, const Stop& stop) {
  std::vector<char> there(m.comps.size(), 1);
  for (int c : m.movable) there[size_t(c)] = 0;
  std::vector<int> order = placingOrder(m);
  for (int attempt = 0; attempt < 4; ++attempt) {
    Layout out = l;
    std::vector<char> now = there;
    std::vector<int> failed;
    for (int c : order) {
      if (auto p = nearestFit(m, c, l[size_t(c)], out, now, turn, stop)) out[size_t(c)] = *p, now[size_t(c)] = 1;
      else failed.push_back(c);
      if (stop()) return false;
    }
    if (failed.empty()) {
      l = std::move(out);
      return true;
    }
    // Those left without a place go first.
    std::erase_if(order, [&](int c) { return r::contains(failed, c); });
    order.insert(order.begin(), failed.begin(), failed.end());
  }
  return false;
}

// TopoR's iteration: the components drawn together by the forces and parted by cutting the area in two, and each part
// in two again, till every part holds one — a chip with its parts is one.
Layout partition(const Model& m, Layout l, Rng& rng, double noise) {
  struct Unit {
    int head;
    double size = 0;
    Vec2 at;
    int region = 0;
  };
  std::vector<Unit> units;
  std::vector<int> unitOf(m.comps.size(), -1);
  auto sized = [&](int c) {
    const Model::Comp& k = m.comps[size_t(c)];
    const double grow = 2 * m.haloScale * k.halo;
    return (k.body[0].box.width() + grow) * (k.body[0].box.height() + grow);
  };
  for (int c : m.movable) {
    const Model::Comp& k = m.comps[size_t(c)];
    if (k.chip >= 0) continue;
    Unit u{c, sized(c), l[size_t(c)].pos + k.centre(l[size_t(c)].rot) + Vec2{rng.about(noise), rng.about(noise)}, 0};
    unitOf[size_t(c)] = int(units.size());
    for (int p : k.crew) u.size += 1.5 * sized(p), unitOf[size_t(p)] = int(units.size());
    units.push_back(u);
  }
  std::vector<BBox> regions{m.area};
  auto keepIn = [&](Unit& u) {
    const BBox& b = regions[size_t(u.region)];
    u.at = {std::clamp(u.at.x, b.minX, b.maxX), std::clamp(u.at.y, b.minY, b.maxY)};
  };
  // A pin of a unit goes with its head; a part's own place at the chip is not known yet: the unit's middle.
  auto offset = [&](const Pin& p) {
    const Model::Comp& k = m.comps[size_t(p.comp)];
    const int u = unitOf[size_t(p.comp)];
    if (units[size_t(u)].head != p.comp) return Vec2{};
    const int rot = l[size_t(p.comp)].rot;
    return k.off[rot][size_t(p.k)] - k.centre(rot);
  };
  auto place = [&](const Pin& p) { return unitOf[size_t(p.comp)] >= 0 ? units[size_t(unitOf[size_t(p.comp)])].at + offset(p) : m.pinAt(l, p); };
  auto pull = [&](size_t u) {
    Vec2 sum;
    double weight = 0;
    auto of = [&](int c) {
      const Model::Comp& k = m.comps[size_t(c)];
      for (int n : k.nets) {
        const Model::Net& net = m.nets[size_t(n)];
        Vec2 others, own;
        int no = 0, mine = 0;
        for (const Pin& p : net.pins)
          if (unitOf[size_t(p.comp)] == int(u)) {
            if (p.comp == c) own += offset(p), ++mine;
          } else others += place(p), ++no;
        if (!no) continue;
        const double w = net.weight * mine / std::sqrt(double(no));  // (a net of many pins holds none of them hard)
        sum += (others / no - own / mine) * w;
        weight += w;
      }
    };
    of(units[u].head);
    for (int p : m.comps[size_t(units[u].head)].crew) of(p);
    if (weight > 0) units[u].at = sum / weight;
    keepIn(units[u]);
  };
  auto sweep = [&](int times) {
    for (int t = 0; t < times; ++t)
      for (size_t u = 0; u < units.size(); ++u) pull(u);
  };
  sweep(3);
  for (bool split = true; split;) {
    split = false;
    for (size_t g = 0, regionsNow = regions.size(); g < regionsNow; ++g) {
      std::vector<int> in;
      for (int u = 0; u < int(units.size()); ++u)
        if (units[size_t(u)].region == int(g)) in.push_back(u);
      if (in.size() < 2) continue;
      split = true;
      const BBox b = regions[g];
      const bool wide = b.width() >= b.height();
      r::stable_sort(in, {}, [&](int u) { return wide ? units[size_t(u)].at.x : units[size_t(u)].at.y; });
      double total = 0;
      for (int u : in) total += units[size_t(u)].size;
      const double want = total * (0.5 + rng.about(0.08));
      size_t cut = 1;
      double first = units[size_t(in[0])].size;
      while (cut + 1 < in.size() && first + units[size_t(in[cut])].size / 2 < want) first += units[size_t(in[cut++])].size;
      // The line where the board's free room is parted as the components' areas are.
      const double share = first / total * m.freeArea(b);
      double lo = wide ? b.minX : b.minY, hi = wide ? b.maxX : b.maxY;
      const double span = hi - lo, base = lo;
      BBox left = b, right = b;
      for (int step = 0; step < 24; ++step) {
        const double at = (lo + hi) / 2;
        (wide ? left.maxX : left.maxY) = at;
        (m.freeArea(left) < share ? lo : hi) = at;
      }
      const double at = std::clamp((lo + hi) / 2, base + 0.05 * span, base + 0.95 * span);
      (wide ? left.maxX : left.maxY) = at;
      (wide ? right.minX : right.minY) = at;
      regions[g] = left;
      regions.push_back(right);
      for (size_t i = cut; i < in.size(); ++i) units[size_t(in[i])].region = int(regions.size()) - 1;
    }
    for (Unit& u : units) keepIn(u);
    if (split) sweep(2);
  }
  for (Unit& u : units) {
    const Vec2 mid = regions[size_t(u.region)].center();
    const Model::Comp& k = m.comps[size_t(u.head)];
    Pose& p = l[size_t(u.head)];
    p.pos = mid - k.centre(p.rot);
  }
  return l;
}

// The parts of the chips at their contacts: across the row, those whose other contact goes to a plane first, the row
// at the distance its wires need.
void seatCrews(const Model& m, Layout& l) {
  for (size_t c = 0; c < m.comps.size(); ++c) {
    const Model::Comp& chip = m.comps[c];
    if (chip.crew.empty()) continue;
    const Pose at = l[c];
    const BBox& box = chip.body[at.rot].box;
    std::array<int, 4> row{};
    auto sideOf = [&](Vec2 pin) {  // right, bottom, left, top
      const std::array<double, 4> d{box.maxX - pin.x, box.maxY - pin.y, pin.x - box.minX, pin.y - box.minY};
      return int(r::min_element(d) - d.begin());
    };
    for (int p : chip.crew) ++row[size_t(sideOf(chip.off[at.rot][size_t(m.comps[size_t(p)].chipPin)]))];
    for (int p : chip.crew) {
      const Model::Comp& k = m.comps[size_t(p)];
      const Vec2 pin = chip.off[at.rot][size_t(k.chipPin)];
      const int side = sideOf(pin);
      const Vec2 out = std::array<Vec2, 4>{Vec2{1, 0}, Vec2{0, 1}, Vec2{-1, 0}, Vec2{0, -1}}[size_t(side)];
      Pose& q = l[size_t(p)];
      if (m.opt.turn) {
        double best = -kFar;
        for (int rot = 0; rot < 4; ++rot)  // its own contact towards the chip
          if (const double d = out.dot(k.off[rot][size_t(1 - k.ownPin)] - k.off[rot][size_t(k.ownPin)]); d > best) best = d, q.rot = rot;
      }
      const BBox& own = k.body[q.rot].box;
      const double width = std::min(own.width(), own.height()), depth = std::abs(out.x) * own.width() + std::abs(out.y) * own.height();
      const double far = rowDistance(m.wire, m.gap, width, 1, row[size_t(side)]);
      const double edge = side == 0 ? box.maxX : side == 1 ? box.maxY : side == 2 ? -box.minX : -box.minY;
      const Vec2 mid = pin + out * (edge - out.dot(pin) + std::min(far, 4 * width) + depth / 2);
      q.pos = at.pos + mid - k.centre(q.rot);
    }
  }
}

// Moves, turns and exchanges: any that is better, and the worse ones the less the cooler. The components may lie over
// each other at a price that grows as it cools (`soft`), or every move keeps every clearance.
struct Annealer {
  const Model& m;
  const Stop& stop;
  Rng rng;
  Score score;
  Layout best;
  double least = kFar;      // of the layouts with everything clear
  std::vector<char> there;
  double price = 0;         // of a nanometre of what a pair lacks; 0: nothing may lack
  double lacking = 0;       // of all the pairs, weighed
  std::vector<int> all_;

  Annealer(const Model& model, Layout l, std::uint64_t seed, const Stop& s, bool soft)
      : m(model), stop(s), rng(seed), score(model, std::move(l)), best(score.layout()), there(model.comps.size(), 1) {
    if (soft) {
      price = 4;
      std::vector<char> done(m.comps.size(), 0);
      for (int c : m.movable) {
        for (int o = 0; o < int(m.comps.size()); ++o)
          if (o != c && !done[size_t(o)]) lacking += lack(c, score.layout()[size_t(c)], o, score.layout()[size_t(o)]);
        done[size_t(c)] = 1;
      }
    }
    if (lacking == 0) least = score.cost();
  }

  // The more wires pull at the two, the more it takes to part them.
  double lack(int c, Pose p, int o, Pose q) const {
    const double d = m.far(c, p, o, q) ? 0 : m.lacks(c, p, o, q);
    return d > 0 ? (d + 2e5) * (2 + 0.5 * double(std::min(m.comps[size_t(c)].pins.size(), m.comps[size_t(o)].pins.size()))) : 0;
  }
  // What the moved ones lack with the rest and, unless they move as one, with each other: at the new places or the old.
  double lackOf(const std::vector<Score::Move>& mv, bool rigid, bool now) const {
    const Layout& l = score.layout();
    double sum = 0;
    auto pose = [&](const Score::Move& x) { return now ? l[size_t(x.comp)] : x.to; };
    for (size_t i = 0; i < mv.size(); ++i) {
      const int c = mv[i].comp;
      const Pose p = pose(mv[i]);
      for (int o = 0; o < int(m.comps.size()); ++o)
        if (!m.far(c, p, o, l[size_t(o)]) && o != c && r::none_of(mv, [&](const Score::Move& x) { return x.comp == o; })) sum += lack(c, p, o, l[size_t(o)]);
      if (!rigid)
        for (size_t k = 0; k < i; ++k) sum += lack(c, p, mv[k].comp, pose(mv[k]));
    }
    return sum;
  }

  bool fits(const std::vector<Score::Move>& mv, bool rigid) const {
    if (price > 0) return r::all_of(mv, [&](const Score::Move& x) { return m.inPlace(x.comp, x.to); });
    std::vector<int> own;
    if (mv.size() > 1) own = mv | v::transform(&Score::Move::comp) | r::to<std::vector<int>>();
    for (size_t i = 0; i < mv.size(); ++i) {
      if (!m.fits(mv[i].comp, mv[i].to, score.layout(), there, &own)) return false;
      if (!rigid)
        for (size_t k = 0; k < i; ++k)
          if (!m.clear(mv[i].comp, mv[i].to, mv[k].comp, mv[k].to)) return false;
    }
    return true;
  }
  Pose centred(int c, Vec2 mid, int rot) const { return {m.snap(mid - m.comps[size_t(c)].centre(rot)), rot}; }
  Vec2 middle(int c) const { return score.layout()[size_t(c)].pos + m.comps[size_t(c)].centre(score.layout()[size_t(c)].rot); }

  // One try; whether it went.
  bool one(double heat, double reach) {
    const Layout& l = score.layout();
    const int c = m.movable[size_t(rng.below(int(m.movable.size())))];
    const Model::Comp& k = m.comps[size_t(c)];
    const Pose now = l[size_t(c)];
    std::vector<Score::Move> mv;
    bool rigid = false;
    const double what = rng.unit();
    auto anyTurn = [&] { return m.opt.turn && rng.unit() < 0.25 ? rng.below(4) : now.rot; };
    auto shift = [&] { return Vec2{rng.about(reach), rng.about(reach)}; };
    std::vector<int> crew;  // that moves
    if (!k.crew.empty() && what < 0.6)
      for (int p : k.crew)
        if (m.comps[size_t(p)].moves) crew.push_back(p);
    if (!crew.empty()) {
      const int turn = m.opt.turn && what < 0.15 ? 1 + rng.below(3) : 0;
      const Pose to = turn ? centred(c, middle(c) + shift() * 0.3, (now.rot + turn) % 4) : Pose{m.snap(now.pos + shift()), now.rot};
      mv.push_back({c, to});
      rigid = turn == 0;
      for (int p : crew) {
        const Pose q = l[size_t(p)];
        if (!turn) {
          mv.push_back({p, {q.pos + to.pos - now.pos, q.rot}});  // (the grid's steps whole)
          continue;
        }
        mv.push_back({p, {m.snap(to.pos + rotateBoard(q.pos - now.pos, 90.0 * turn)), (q.rot + turn) % 4}});
      }
    } else if (what < 0.12 && m.opt.turn) {
      mv.push_back({c, centred(c, middle(c), (now.rot + 1 + rng.below(3)) % 4)});
    } else if (what < 0.3 && m.movable.size() > 1) {
      const int o = m.movable[size_t(rng.below(int(m.movable.size())))];
      if (o == c || !(m.comps[size_t(o)].body[0].sides & k.body[0].sides)) return false;
      const Vec2 a = middle(c), b = middle(o);
      if (std::abs(a.x - b.x) > 2 * reach || std::abs(a.y - b.y) > 2 * reach) return false;
      mv.push_back({c, centred(c, b, anyTurn())});
      mv.push_back({o, centred(o, a, l[size_t(o)].rot)});
    } else if (what < 0.6 && !k.pins.empty()) {
      // One of its pins to about where another of the net is.
      const int pin = rng.below(int(k.pins.size()));
      const auto& net = m.nets[size_t(m.board.pads[size_t(k.pins[size_t(pin)])].net)].pins;
      const Pin q = net[size_t(rng.below(int(net.size())))];
      if (q.comp == c) return false;
      const int rot = anyTurn();
      const BBox &own = k.body[rot].box, &its = m.comps[size_t(q.comp)].body[l[size_t(q.comp)].rot].box;
      const double w = (own.width() + its.width()) / 2 + 2e6, h = (own.height() + its.height()) / 2 + 2e6;
      const Vec2 to = m.snap(m.pinAt(l, q) + Vec2{rng.about(w), rng.about(h)} - k.off[rot][size_t(pin)]);
      if (std::abs(to.x - now.pos.x) > 3 * reach || std::abs(to.y - now.pos.y) > 3 * reach) return false;
      mv.push_back({c, {to, rot}});
    } else {
      const int rot = anyTurn();
      mv.push_back({c, centred(c, middle(c) + shift(), rot)});
    }
    if (mv.size() == 1 && mv[0].to == now) return false;
    if (!fits(mv, rigid)) return false;
    double most = -heat * std::log(std::max(rng.unit(), 1e-300)), change = 0;
    if (price > 0) {
      change = lackOf(mv, rigid, false) - lackOf(mv, rigid, true);
      most -= price * change;
    }
    if (!score.move(mv, most)) return false;
    lacking = std::max(0.0, lacking + change);
    if (lacking < 1 && score.cost() < least - 1) least = score.cost(), best = score.layout();
    return true;
  }

  // From `hot` to `cold` (nm of the cost), `tries` at each of `steps`; the reach follows how many go.
  void run(double hot, double cold, int steps, int tries, double reach) {
    const double dearer = std::pow(50.0, 1.0 / steps);
    const double widest = std::max(m.area.width(), m.area.height());
    const double cooling = steps > 1 ? std::pow(cold / hot, 1.0 / (steps - 1)) : 1;
    for (double heat = hot; steps > 0; --steps, heat *= cooling, price *= dearer) {
      int went = 0;
      for (int i = 0; i < tries; ++i) {
        if (i % 64 == 0 && stop()) return;
        went += one(heat, reach);
      }
      reach = std::clamp(reach * (0.7 + double(went) / tries * 1.5), 3 * m.step, widest);
    }
  }
};

PlacementMeasure measureOf(const Board& b, const Model& m, const Layout& l) {
  PlacementMeasure out;
  const Score s(m, l);
  out.length = s.length();
  out.crossings = s.crossings();
  // The faults by the rules themselves, as the DRC has them.
  Board w;
  w.layers = b.layers;
  w.components = b.components;
  w.pads = b.pads;
  w.outline = b.outline;
  w.keepouts = b.keepouts;
  w.compClearances = b.compClearances;
  w.edgeCompClearance = b.edgeCompClearance;
  applyPlacement(w, m.poses(l));
  std::vector<Board::ComponentExtent> extent;
  Coord widest = 0;
  for (const auto& c : b.compClearances) widest = std::max(widest, c.clrn);
  for (size_t c = 0; c < w.components.size(); ++c) extent.push_back(w.componentExtent(int(c)));
  std::vector<char> bad(w.components.size(), 0);
  for (int c : m.movable) {
    const auto& e = extent[size_t(c)];
    if (!e.box.valid()) continue;
    for (size_t o = 0; o < w.components.size(); ++o) {
      if (int(o) == c || !extent[o].box.valid() || !e.box.inflated(double(widest)).intersects(extent[o].box)) continue;
      if (auto g = w.componentGap(c, e, int(o), extent[o]); g && (g->margin < -kTolerance || g->distance < -kTolerance)) bad[size_t(c)] = 1;
      // (One within the other's outline, drawn as lines, touches nothing: the middles tell.)
      else if (!m.clear(c, l[size_t(c)], int(o), l[o]) && (e.box.contains(extent[o].box.center()) || extent[o].box.contains(e.box.center()))) bad[size_t(c)] = 1;
    }
    if (!w.outline.empty() && !m.offBoard)
      if (auto g = w.componentEdgeGap(e); g && g->margin < -kTolerance) bad[size_t(c)] = 1;
    for (const Keepout& k : w.keepouts) {
      if (k.role != Keepout::Role::Place) continue;
      const Side side = w.components[size_t(c)].side;
      if (k.side != Side::None && side != Side::None && k.side != side) continue;
      for (const Shape& s : k.shapes())
        if (r::any_of(e.items, [&](const auto& it) { return it.shape.distance(s) < -1 || (s.kind == Shape::Kind::Polygon && it.shape.distance(s) <= 0); })) bad[size_t(c)] = 1;
    }
  }
  out.faults = int(r::count(bad, 1));
  return out;
}

std::vector<int> pinsOfNets(const Board& b) {
  std::vector<int> size(b.nets.size(), 0);
  for (const Pad& p : b.pads)
    if (p.net >= 0 && p.component >= 0) ++size[size_t(p.net)];
  return size;
}

Vec2 middleOf(const Board& b, int c) {
  const auto e = b.componentExtent(c);
  return e.box.valid() ? e.box.center() : b.components[size_t(c)].pos.v();
}

}  // namespace

BBox placementArea(const Board& b) {
  BBox box;
  for (const Polyline& loop : b.outline)
    for (Vec2 p : loop) box.add(p);
  if (!box.valid())
    for (int c = 0; c < int(b.components.size()); ++c) box.add(componentBody(b, c));
  return box;
}

BBox componentBody(const Board& b, int c) {
  BBox box = b.componentExtent(c).box;
  const Component& k = b.components[size_t(c)];
  auto on = [&](const Graphic& g, auto what) { return g.layer >= 0 && g.layer < LayerId(b.layers.size()) && what(b.layers[size_t(g.layer)]); };
  if (r::any_of(k.graphics, [&](const Graphic& g) { return on(g, [](const Layer& l) { return l.placement; }); })) return box;
  for (const Graphic& g : k.graphics)
    if (on(g, [](const Layer& l) { return l.kind == LayerKind::Silk; }))
      for (Vec2 p : g.path()) box.add(p);
  return box;
}

std::vector<int> placementMovable(const Board& b, const BBox& area, PlacementResult::Status* why) {
  using S = PlacementResult::Status;
  const std::vector<int> size = pinsOfNets(b);
  const BBox in = area.valid() ? area : placementArea(b);
  std::vector<int> out;
  bool nets = false, free = false, here = false;
  for (int c = 0; c < int(b.components.size()); ++c) {
    const Component& k = b.components[size_t(c)];
    if (r::none_of(k.pads, [&](int p) { return b.pads[size_t(p)].net >= 0 && size[size_t(b.pads[size_t(p)].net)] > 1; })) continue;
    nets = true;
    free = free || !k.locked;
    if (!in.contains(middleOf(b, c))) continue;
    here = true;
    if (!k.locked) out.push_back(c);
  }
  if (why) *why = !out.empty() ? S::Ok : !nets ? S::NoNets : !free ? S::AllLocked : !here ? S::NoneInArea : S::LockedInArea;
  return out;
}

void removeRoutingAndPours(Board& b) {
  b.tracks.clear();
  b.vias.clear();
  b.zips.clear();
  b.serpents.clear();
  clearZoneFills(b);
}

PlacementPoses placementOf(const Board& b) {
  return {b.components | v::transform(&Component::pos) | r::to<std::vector>(), b.components | v::transform(&Component::angle) | r::to<std::vector>()};
}

void applyPlacement(Board& b, const PlacementPoses& p) {
  for (int c = 0; c < int(b.components.size()) && c < int(p.pos.size()); ++c) {
    const Component& k = b.components[size_t(c)];
    if (const double turn = p.angle[size_t(c)] - k.angle; std::abs(std::remainder(turn, 360.0)) > 1e-9) b.rotateComponent(c, turn);
    if (k.pos != p.pos[size_t(c)]) b.moveComponent(c, p.pos[size_t(c)]);
  }
}

PlacementMeasure measurePlacement(const Board& b, const BBox& area) {
  PlacementOptions o;
  o.area = area;
  o.groups = false;
  const Model m(b, o, placementMovable(b, area));
  return measureOf(b, m, m.start());
}

int bringIntoArea(Board& b, const BBox& area) {
  std::vector<int> out;
  for (int c = 0; c < int(b.components.size()); ++c)
    if (!b.components[size_t(c)].locked && !area.contains(middleOf(b, c))) out.push_back(c);
  if (out.empty()) return 0;
  PlacementOptions o;
  o.area = area;
  o.groups = false;
  Model m(b, o, out);
  m.setHaloScale(0);
  const Stop never{nullptr, {}, false};
  Layout l = m.start();
  std::vector<char> there(m.comps.size(), 1);
  for (int c : m.movable) there[size_t(c)] = 0;
  int n = 0;
  for (int c : placingOrder(m)) {
    Pose want = l[size_t(c)];
    const Vec2 mid = want.pos + m.comps[size_t(c)].centre(0);
    want.pos += Vec2{std::clamp(mid.x, area.minX, area.maxX), std::clamp(mid.y, area.minY, area.maxY)} - mid;
    if (auto p = nearestFit(m, c, want, l, there, false, never)) l[size_t(c)] = *p, ++n;
    there[size_t(c)] = 1;
  }
  applyPlacement(b, m.poses(l));
  return n;
}

PlacementResult placeComponents(const Board& b, const PlacementOptions& opt) {
  PlacementResult res;
  std::vector<int> movers = placementMovable(b, opt.area, &res.status);
  res.best.poses = placementOf(b);
  if (res.status != PlacementResult::Status::Ok) return res;
  Model m(b, opt, std::move(movers));
  res.movable = int(m.movable.size());
  const Layout start = m.start();
  res.before = measureOf(b, m, start);
  res.best.measure = res.before;
  if (m.movable.empty()) return res;
  const Stop stop{opt.cancel, std::chrono::steady_clock::now() + std::chrono::microseconds(std::int64_t(opt.seconds * 1e6)), opt.seconds > 0};
  if (opt.progress) opt.progress(res.best);

  // Less room for the wires when there is not the room for the components with it.
  while (m.haloScale > 0) {
    Rng rng(opt.seed);
    Layout l = partition(m, start, rng, 0);
    seatCrews(m, l);
    if (legalize(m, l, opt.turn, stop) || stop()) break;
    m.setHaloScale(m.haloScale - 0.25);
  }

  struct Chain {
    Layout l;
    double cost = kFar;  // kFar: no layout without faults yet
  };
  constexpr size_t kChains = 8;
  std::vector<Chain> chains(kChains, Chain{start});
  const double startCost = Score(m, start).cost();
  Layout best = start;
  double bestCost = startCost;
  // A layout of the model keeps all the rules: better than a start that does not, whatever its cost.
  bool bestFits = res.before.faults == 0;
  const double typical = std::max(startCost / double(std::max<size_t>(1, r::fold_left(m.nets | v::transform([](const Model::Net& n) { return n.pins.size(); }), size_t(0), std::plus{}))), 1e5);
  const int tries = 60 * int(m.movable.size());
  for (int round = 0; (opt.rounds == 0 || round < opt.rounds) && !stop(); ++round) {
    r::stable_sort(chains, {}, &Chain::cost);
    const Layout lead = chains.front().l;
    const double leadCost = chains.front().cost;
    parallelFor(kChains, [&](size_t i) {
      Rng rng(opt.seed * 1000003 + std::uint64_t(round) * 131 + i);
      Chain& ch = chains[i];
      Layout l = ch.l;
      const double widest = std::max(m.area.width(), m.area.height());
      double hot = typical, reach = widest / 2;
      const bool settled = leadCost < kFar;
      const bool soft = i % 2 == 1;
      if (round == 0 && i < 2) {  // the components as they stand, set apart
        hot = 0.15 * typical, reach = widest / 10;
        if (!soft && !legalize(m, l, opt.turn && i == 1, stop)) return;
      } else if (!settled || i >= kChains / 2 || round == 0) {
        l = partition(m, std::move(l), rng, round == 0 ? double(i) * widest / 30 : widest / 20);
        seatCrews(m, l);
        if (!soft && !legalize(m, l, opt.turn, stop)) return;
      } else {
        l = lead;
        const double k = std::array{0.05, 0.12, 0.3, 0.6}[i];
        hot = k * typical, reach = widest * k;
      }
      if (soft)
        for (int c : m.movable)  // (on the board from the first)
          if (!m.inPlace(c, l[size_t(c)]))
            if (auto p = nearestFit(m, c, l[size_t(c)], l, std::vector<char>(m.comps.size(), 0), opt.turn, stop)) l[size_t(c)] = *p;
      Annealer a(m, std::move(l), rng.next(), stop, soft);
      a.run(hot, 0.004 * typical, 40, tries, reach);
      if (soft) {  // what is still over another, to the nearest free place
        Layout last = a.least < kFar && a.lacking >= 1 ? a.best : a.score.layout();
        if (!legalize(m, last, opt.turn, stop)) return;
        Annealer end(m, std::move(last), rng.next(), stop, false);
        end.run(0.02 * typical, 0.004 * typical, 6, tries, widest / 40);
        if (end.least < a.least) a.least = end.least, a.best = std::move(end.best);
      }
      if (a.least < ch.cost || round > 0) ch.l = std::move(a.best), ch.cost = a.least;
    });
    const auto top = r::min_element(chains, {}, &Chain::cost);
    if (top->cost < kFar && (!bestFits || top->cost < bestCost - 1)) {
      const PlacementMeasure now = measureOf(b, m, top->l);
      if (now.faults < res.best.measure.faults || (now.faults == res.best.measure.faults && top->cost < bestCost - 1)) {
        best = top->l, bestCost = top->cost, bestFits = true;
        res.best.poses = m.poses(best);
        res.best.measure = now;
        res.better = true;
      }
    }
    if (bestFits && res.better) {  // the best stays among the chains
      const auto worst = r::max_element(chains, {}, &Chain::cost);
      if (top->cost > bestCost + 1) *worst = {best, bestCost};
    }
    res.best.round = round + 1;
    if (opt.progress) opt.progress(res.best);
  }
  res.cancelled = opt.cancel && opt.cancel->load();
  return res;
}

}  // namespace xr
