// The routing tool of the board view (BoardView.h): a wire laid by hand from a pad, a via or a wire — its segments
// in the angle mode, vias and changes of layer, the target and the way suggested to it, the magnet at what it ends
// on — and a differential pair laid by hand.
#include "gui/BoardView.h"

#include <QApplication>
#include <QMenu>
#include <QSettings>
#include <algorithm>
#include <cmath>
#include <map>
#include <numeric>
#include <ranges>
#include <unordered_map>
#include <unordered_set>

#include "core/DiffPairs.h"
#include "core/Padstack.h"
#include "core/Parallel.h"
#include "core/Prof.h"
#include "gui/AppSettings.h"
#include "gui/SmallDialogs.h"
#include "router/topo/ModelTools.h"
#include "router/topo/Optimizer.h"
#include "router/topo/Refine.h"
#include "router/topo/Wires.h"
#include "topo/Chains.h"

namespace xr::gui {

// ---------------------------------------------------------------- routing tool

Coord BoardView::routeWidthAt(const Pick& pk, LayerId layer) const {
  const Board& b = *doc_->board();
  const int net = pk.item ? itemNet(b, *pk.item) : kNoNet;
  const Coord rule = b.trackWidth(net, layer);
  if (!pk.item) return rule;
  if (pk.item->type == ItemType::Track) {
    const Track& t = b.tracks[size_t(pk.item->index)];
    return t.layer == layer && t.zip < 0 && t.width > 0 ? t.width : rule;
  }
  if (pk.item->type != ItemType::Pad && pk.item->type != ItemType::Via) return rule;
  std::optional<Coord> one;
  for (const Shape& s : itemShapes(b, *pk.item, 0, layer))
    for (const Track& t : b.tracks) {
      if (t.net != net || t.layer != layer || t.zip >= 0) continue;
      if (s.distance(t.a.v()) > 0 && s.distance(t.b.v()) > 0) continue;
      if (one && *one != t.width) return rule;  // (of several widths: none of them is the one)
      one = t.width;
    }
  return one.value_or(rule);
}

void BoardView::routeStart(const Pick& pk, Vec2 at) {
  Board& b = *doc_->board();
  route_.on = true;
  route_.from = pk.item;
  route_.targetIndex = 0;
  route_.net = pk.item ? itemNet(b, *pk.item) : kNoNet;
  route_.layer = doc_->activeCopper();
  if (pk.item) {
    LayerMask lm = itemLayers(b, *pk.item);
    if (!((lm >> route_.layer) & 1))
      for (LayerId l : b.copperLayers())
        if ((lm >> l) & 1) { route_.layer = l; break; }
  }
  doc_->setActiveLayer(route_.layer);
  route_.width = routeWidthAt(pk, route_.layer);
  route_.widthOwn = route_.width != b.trackWidth(route_.net, route_.layer);
  route_.tracks.clear();
  route_.vias.clear();
  route_.viaFrom.clear();
  route_.last = at;
  route_.dir.reset();
  updateRouteHint();
  emit status(tr("Прокладка цепи %1 на слое %2: «;» — проложить до ближайшего соединения, Q — другая цель, V — переход, "
                 "Backspace — отменить, Enter или правая кнопка — завершить; щелчок у проводника, контакта или перехода цепи завершает")
                  .arg(route_.net >= 0 ? QString::fromStdString(b.nets[route_.net].name) : tr("(без цепи)"),
                       QString::fromStdString(b.layers[route_.layer].name)));
}

Vec2 BoardView::constrained(Vec2 from, Vec2 to) const {
  if (angle_ != RouteAngle::Deg45) return to;
  Vec2 d = to - from;
  double ang = std::atan2(d.y, d.x);
  double q = std::round(ang / (kPi / 4)) * (kPi / 4);
  double len = d.len();
  // Project onto the nearest 45-degree direction.
  Vec2 dir{std::cos(q), std::sin(q)};
  return snappedOnLine(from + dir * (d.dot(dir) > 0 ? d.dot(dir) : len), dir);
}

// A point held to a line through `p` along `dir`, with the grid on: where the line crosses the grid line nearest
// `p` — both coordinates on the grid when the line goes through a grid point, the free one at least when not.
Vec2 BoardView::snappedOnLine(Vec2 p, Vec2 dir) const {
  if (!doc_->hasBoard() || !doc_->display().alignToGrid || dir.len2() == 0) return p;
  Vec2 g = snapped(p);
  dir = dir.normalized();
  if (std::abs(dir.y) < 1e-9) return {g.x, p.y};
  if (std::abs(dir.x) < 1e-9) return {p.x, g.y};
  Vec2 byX = p + dir * ((g.x - p.x) / dir.x), byY = p + dir * ((g.y - p.y) / dir.y);
  return (byX - p).len2() <= (byY - p).len2() ? byX : byY;
}

std::optional<Track> BoardView::makeSegment(Vec2 from, Vec2 to) const {
  if ((to - from).len2() < 1) return std::nullopt;
  Track t;
  t.a = Point(from);
  t.b = Point(to);
  t.width = route_.width;
  t.layer = route_.layer;
  t.net = route_.net;
  if (angle_ == RouteAngle::Arc && route_.dir) {
    // Arc tangent to the previous segment: centre on the normal at `from`.
    Vec2 d = *route_.dir;
    Vec2 n = d.perp();
    Vec2 e = to - from;
    double denom = 2 * n.dot(e);
    if (std::abs(denom) > 1e-3 * e.len()) {
      double k = e.len2() / denom;
      Vec2 c = from + n * k;
      double r = std::abs(k);
      Vec2 mid = c + ((from + to) * 0.5 - c).normalized() * r;
      if (((from + to) * 0.5 - c).len() < 1) mid = c + d * r;  // half circle
      t.mid = Point(mid);
    }
  }
  return t;
}

double BoardView::rubberMargin(const Track& t) const {
  const Board& b = *doc_->board();
  double worst = std::numeric_limits<double>::max();
  // Capsule(s) of the rubber segment.
  auto pts = t.path();
  for (size_t i = 1; i < pts.size(); ++i) {
    Shape s = Shape::capsule(pts[i - 1], pts[i], t.width / 2.0);
    worst = std::min(worst, shapeMargin(b, doc_->index(), s, LayerMask(1) << t.layer, t.net));
  }
  return worst;
}

namespace {
// Which way a segment goes at its end: an arc's tangent there, square to the radius.
Vec2 endDirection(const Track& t) {
  if (t.isArc())
    if (const auto g = ArcGeom::fromThreePoints(t.a.v(), t.mid->v(), t.b.v()); g.valid) {
      const Vec2 rad = t.b.v() - g.center;
      return (g.sweep > 0 ? rad.perp() : -rad.perp()).normalized();
    }
  return (t.b.v() - t.a.v()).normalized();
}
}  // namespace

void BoardView::routeAddPoint(Vec2 at, const Pick& pk) {
  auto seg = makeSegment(route_.last, at);
  if (seg) {
    route_.tracks.push_back(*seg);
    route_.dir = endDirection(*seg);
    route_.last = at;
    updateRouteHint();
  }
  // Clicking an item of the same net ends the route on it.
  if (pk.item && route_.net != kNoNet && itemNet(*doc_->board(), *pk.item) == route_.net && pk.item->type != ItemType::Track)
    finishRoute();
  refresh();
}

void BoardView::routeAddVia(std::optional<LayerId> to) {
  if (!route_.on) return;
  const LayerId layer = to.value_or(nextCopper(route_.layer));
  if (layer == route_.layer) return;
  if (routePair_) {
    pairAddVia(layer);
    return;
  }
  Board& b = *doc_->board();
  if (routeAtVia()) {  // (a through via leads to every layer: one is enough)
    if (layer == route_.viaFrom.back()) {
      route_.vias.pop_back();
      route_.viaFrom.pop_back();
    }
  } else {
    const NetClass& nc = b.classOf(route_.net);
    Via v;
    v.pos = Point(route_.last);
    v.net = route_.net;
    v.diameter = nc.viaDiameter;
    v.drill = nc.viaDrill;
    v.layers = b.allCopperMask();
    route_.vias.push_back(v);
    route_.viaFrom.push_back(route_.layer);
    route_.dir.reset();
  }
  routeOnLayer(layer);
}

bool BoardView::routeAtVia() const { return !route_.vias.empty() && route_.vias.back().pos == Point(route_.last); }

void BoardView::routeOnLayer(LayerId layer) {
  route_.layer = layer;
  if (!route_.widthOwn) route_.width = doc_->board()->trackWidth(route_.net, layer);
  doc_->setActiveLayer(layer);
  updateRouteHint();
  refresh();
}

LayerId BoardView::nextCopper(LayerId l) const {
  auto cu = doc_->board()->copperLayers();
  auto it = r::find(cu, l);
  return it == cu.end() ? cu.front() : cu[size_t(it - cu.begin() + 1) % cu.size()];
}

void BoardView::toggleLayer() {
  if (route_.on) routeAddVia();
}

void BoardView::routeUndoLast() {
  if (mode_ == Mode::Draw && !drawPts_.empty()) {
    drawPts_.pop_back();
    refresh();
    return;
  }
  if (route_.on && routePair_) {
    pairUndoLast();
    return;
  }
  if (!route_.on) return;
  if (routeAtVia()) {  // the via first, back to the layer before it
    const LayerId layer = route_.viaFrom.back();
    route_.vias.pop_back();
    route_.viaFrom.pop_back();
    if (!route_.tracks.empty()) route_.dir = endDirection(route_.tracks.back());
    routeOnLayer(layer);
    return;
  }
  if (route_.tracks.empty()) return;
  route_.last = route_.tracks.back().a.v();
  route_.tracks.pop_back();
  route_.dir.reset();
  if (!route_.tracks.empty() && !routeAtVia()) route_.dir = endDirection(route_.tracks.back());
  updateRouteHint();
  refresh();
}

int BoardView::routeFromCluster() const {
  if (!route_.from) return -1;
  const Connectivity& conn = doc_->connectivity();
  switch (route_.from->type) {
    case ItemType::Pad: return conn.padCluster[size_t(route_.from->index)];
    case ItemType::Track: return conn.trackCluster[size_t(route_.from->index)];
    case ItemType::Via: return conn.viaCluster[size_t(route_.from->index)];
    default: return -1;
  }
}

namespace {

bool joined(Vec2 a, Vec2 b) { return (a - b).len() <= edit::kJoinTol; }

// The point of a wire's centre line nearest `w`.
Vec2 nearestOnTrack(const Track& t, Vec2 w) {
  Vec2 best = t.a.v();
  double bd = std::numeric_limits<double>::max();
  auto pts = t.path(500);
  for (size_t i = 1; i < pts.size(); ++i) {
    Vec2 q = closestPointOnSegment(w, pts[i - 1], pts[i]);
    if (double d = (q - w).len2(); d < bd) bd = d, best = q;
  }
  return best;
}

}  // namespace

std::optional<BoardView::RouteLanding> BoardView::routeMagnet(Vec2 w) const {
  if (!route_.on || routePair_ || route_.net == kNoNet) return std::nullopt;
  const Board& b = *doc_->board();
  const Connectivity& conn = doc_->connectivity();
  const int from = routeFromCluster();
  const double reach = 8 / scale_;
  BBox box;
  box.add(w);
  std::optional<RouteLanding> best;
  auto better = std::tuple(3, 0.0);  // a centre, a wire's end, a place on a wire; the nearest of them
  auto offer = [&](int rank, Vec2 at, int track) {
    auto key = std::tuple(rank, (at - w).len());
    if (key < better) better = key, best = RouteLanding{at, track};
  };
  doc_->index().query(box.inflated(reach), LayerMask(1) << route_.layer, [&](ItemRef r) {
    if (r.type == ItemType::Pad) {
      const Pad& p = b.pads[size_t(r.index)];
      if (p.net == route_.net && p.onLayer(route_.layer) && conn.padCluster[size_t(r.index)] != from && p.shapeGeom().distance(w) <= reach)
        offer(0, p.pos.v(), -1);
    } else if (r.type == ItemType::Via) {
      const Via& v = b.vias[size_t(r.index)];
      if (v.net == route_.net && v.onLayer(route_.layer) && conn.viaCluster[size_t(r.index)] != from &&
          (v.pos.v() - w).len() <= v.diameter / 2.0 + reach)
        offer(0, v.pos.v(), -1);
    } else if (r.type == ItemType::Track) {
      // Any wire of the net on the layer, the one the wire began from among them (TopoR closes a loop on it): the
      // segment ends on its axis — but not where the segment begins.
      const Track& t = b.tracks[size_t(r.index)];
      if (t.net != route_.net || t.layer != route_.layer) return;
      const double near = t.width / 2.0 + reach;
      auto land = [&](int rank, Vec2 at, int track) {
        if ((at - route_.last).len() > near) offer(rank, at, track);
      };
      if ((t.a.v() - w).len() <= near) land(1, t.a.v(), -1);
      else if ((t.b.v() - w).len() <= near) land(1, t.b.v(), -1);
      else if (Vec2 q = nearestOnTrack(t, w); (q - w).len() <= near) land(2, q, r.index);
    }
  });
  return best;
}

void BoardView::routeLand(const RouteLanding& at) {
  if (auto seg = makeSegment(route_.last, at.at)) route_.tracks.push_back(*seg);
  route_.last = at.at;
  route_.landing = at;
  finishRoute();
}

void BoardView::updateRouteHint() {
  route_.hint.clear();
  route_.hintBoard.clear();
  route_.target.reset();
  if (!route_.on || route_.net == kNoNet) return;
  const Board& b = *doc_->board();
  const Connectivity& conn = doc_->connectivity();
  const int from = routeFromCluster();
  // The nearest point of every group of the net not joined to the start, on the routing layer.
  struct Cand {
    double d = std::numeric_limits<double>::max();
    RouteLanding to;
    std::optional<topo::ModelConnection> way;
  };
  std::map<int, Cand> nearest;
  auto offer = [&](int cluster, Vec2 p, int track) {
    double d = (p - route_.last).len();
    if (cluster == from || cluster < 0 || d < 1) return;
    Cand& c = nearest[cluster];
    if (d < c.d) c = Cand{d, {p, track}, {}};
  };
  for (int i = 0; i < int(b.pads.size()); ++i)
    if (b.pads[i].net == route_.net && b.pads[i].onLayer(route_.layer)) offer(conn.padCluster[i], b.pads[i].pos.v(), -1);
  for (int i = 0; i < int(b.vias.size()); ++i)
    if (b.vias[i].net == route_.net && b.vias[i].onLayer(route_.layer)) offer(conn.viaCluster[i], b.vias[i].pos.v(), -1);
  for (int i = 0; i < int(b.tracks.size()); ++i) {
    const Track& t = b.tracks[i];
    if (t.net != route_.net || t.layer != route_.layer) continue;
    Vec2 q = nearestOnTrack(t, route_.last);
    offer(conn.trackCluster[i], q, joined(q, t.a.v()) || joined(q, t.b.v()) ? -1 : i);
  }
  std::vector<Cand> cands;
  for (auto& [cluster, c] : nearest) {
    // A place on a wire inside a pad of its group: the pad's centre.
    for (int i = 0; i < int(b.pads.size()) && c.to.track >= 0; ++i)
      if (conn.padCluster[i] == cluster && b.pads[i].onLayer(route_.layer) && b.pads[i].shapeGeom().contains(c.to.at)) c.to = {b.pads[i].pos.v(), -1};
    cands.push_back(c);
  }
  if (cands.empty()) return;
  // The nearest few by the line, then by the way over the model's triangles: what is near may be behind a wall of
  // other nets' wires, and a way with room comes before one squeezed in.
  constexpr size_t kTried = 5;
  r::sort(cands, {}, &Cand::d);
  if (cands.size() > kTried) cands.resize(kTried);
  const topo::Topology& model = doc_->topology();
  const Coord widthMin = std::min(route_.width, b.minTrackWidth(route_.net, route_.layer));
  const Coord clearance = b.clearance(route_.net, route_.layer);
  parallelFor(cands.size(), [&](size_t i) {
    cands[i].way = topo::connectionOnModel(model, route_.last, cands[i].to.at, route_.layer, route_.net, route_.width, widthMin, clearance);
  });
  r::stable_sort(cands, {}, [](const Cand& c) {
    return c.way ? std::tuple(int(c.way->squeezed), c.way->length) : std::tuple(2, 0.0);
  });
  const Cand& c = cands[size_t(route_.targetIndex) % cands.size()];
  route_.target = c.to;
  if (c.way) {
    topo::DrawnConnection drawn = topo::drawConnection(b, *c.way);
    route_.hint = std::move(drawn.tracks);
    route_.hintBoard = std::move(drawn.board);
  }
}

void BoardView::nextTarget() {
  if (!route_.on) return;
  ++route_.targetIndex;
  updateRouteHint();
  refresh();
}

void BoardView::routeToTarget() {
  if (!route_.on) return;
  if (route_.hint.empty()) {
    emit status(tr("Путь до цели в текущем слое не найден"));
    return;
  }
  for (auto& t : route_.hint) route_.tracks.push_back(t);
  route_.hint.clear();
  route_.landing = route_.target;
  route_.moved = std::move(route_.hintBoard);
  finishRoute();
}

void BoardView::finishRoute() {
  if (!route_.on) return;
  if (routePair_) {
    pairFinish(std::nullopt);
    return;
  }
  Board& b = *doc_->board();
  route_.on = false;
  if (!route_.tracks.empty() || !route_.vias.empty()) {
    auto before = doc_->beginEdit();
    int landed = route_.landing ? route_.landing->track : -1;
    if (!route_.moved.empty()) {  // the wires that make room for it moved over; the wire landed on is not among them
      const uint32_t id = landed >= 0 ? b.tracks[size_t(landed)].id : 0;
      b.tracks = std::move(route_.moved);
      if (landed >= 0) landed = int(r::find(b.tracks, id, &Track::id) - b.tracks.begin());
      route_.moved.clear();
    }
    if (landed >= 0 && landed < int(b.tracks.size()) && b.tracks[size_t(landed)].zip < 0) {
      // Ended on a wire between its ends: a vertex of the wire there (an arc's split that cannot land on it is undone).
      const int ti = landed;
      const Track was = b.tracks[size_t(ti)];
      if (int second = edit::splitTrack(b, ti, route_.landing->at); second >= 0 && !joined(b.tracks[size_t(second)].a.v(), route_.landing->at)) {
        b.tracks[size_t(ti)] = was;
        b.tracks.pop_back();
      }
    }
    for (auto& t : route_.tracks) b.tracks.push_back(t);
    for (auto& v : route_.vias) b.vias.push_back(v);
    doc_->commitEdit(before, tr("Прокладка проводника"));
  }
  route_.tracks.clear();
  route_.vias.clear();
  route_.viaFrom.clear();
  route_.landing.reset();
  emit status(tr("Проводник проложен"));
  refresh();
}

// ---------------------------------------------------------------- the differential pair laid by hand

std::optional<Vec2> BoardView::partnerOf(ItemRef item, int otherNet) const {
  const Board& b = *doc_->board();
  Vec2 at;
  int comp = -1;
  if (item.type == ItemType::Pad) {
    at = b.pads[size_t(item.index)].pos.v();
    comp = b.pads[size_t(item.index)].component;
  } else if (item.type == ItemType::Via) {
    at = b.vias[size_t(item.index)].pos.v();
  } else {
    return std::nullopt;
  }
  std::optional<Vec2> best;
  double bd = 1e300;
  for (int pass = 0; pass < 2 && !best; ++pass)  // its component's pads first, then any pad or via within 10 mm
    for (const Pad& pad : b.pads) {
      if (pad.net != otherNet || (pass == 0 && (comp < 0 || pad.component != comp))) continue;
      if (double d = (pad.pos.v() - at).len(); d < bd && (pass == 0 || d < 10 * kNmPerMm)) bd = d, best = pad.pos.v();
    }
  if (!best)
    for (const Via& v : b.vias)
      if (v.net == otherNet)
        if (double d = (v.pos.v() - at).len(); d < bd && d < 10 * kNmPerMm) bd = d, best = v.pos.v();
  return best;
}

std::vector<Track> BoardView::pairCopper(const PairRoute::Section& s) const {
  std::vector<Track> out;
  if (s.axis.empty()) return out;
  const double off = double(s.w + s.gap) / 2.0;
  const int side = route_.pair.pSide ? route_.pair.pSide : 1;
  for (int k = 0; k < 2; ++k) {  // [0] negative, [1] positive
    const double sg = (k ? 1.0 : -1.0) * side;
    std::vector<Track> cond = offsetRun(s.axis, sg * off, 4 * double(2 * s.w + s.gap));
    if (cond.empty()) continue;
    const int net = k ? route_.pair.netP : route_.pair.netN;
    for (Track& t : cond) {
      t.width = s.w;
      t.layer = s.layer;
      t.net = net;
      out.push_back(t);
    }
    auto stub = [&](Vec2 a, Vec2 c) {
      if ((a - c).len() <= edit::kJoinTol) return;
      Track t;
      t.a = Point(a);
      t.b = Point(c);
      t.width = s.w;
      t.layer = s.layer;
      t.net = net;
      out.push_back(t);
    };
    stub(k ? s.fromP : s.fromN, cond.front().a.v());
    if (s.hasTo) stub(cond.back().b.v(), k ? s.toP : s.toN);
  }
  return out;
}

void BoardView::pairStart(const Pick& pk) {
  const Board& b = *doc_->board();
  const int net = pk.item ? itemNet(b, *pk.item) : kNoNet;
  const int pair = b.pairOfNet(net);
  if (pair < 0 || !pk.item || (pk.item->type != ItemType::Pad && pk.item->type != ItemType::Via)) {
    emit status(tr("Прокладка дифф. пары: щёлкните контакт цепи дифференциального сигнала"));
    return;
  }
  // The pair's nets: the positive one of its first signal's cluster.
  const DiffSignal& ds = b.hispeed.diffSignals[size_t(pair)];
  std::vector<int> pn[2];
  for (int k = 0; k < 2; ++k)
    if (const SignalCluster* c = b.hispeed.clusterOf(k ? ds.signalB : ds.signalA))
      for (const std::string& n : c->nets)
        if (int ni = b.findNet(n); ni >= 0) pn[k].push_back(ni);
  const bool positive = r::contains(pn[0], net);
  const int other = positive ? (pn[1].empty() ? kNoNet : pn[1].front()) : (pn[0].empty() ? kNoNet : pn[0].front());
  const auto partner = partnerOf(*pk.item, other);
  if (other == kNoNet || !partner) {
    emit status(tr("Прокладка дифф. пары: у контакта нет парного контакта другой цепи"));
    return;
  }
  LayerId layer = doc_->activeCopper();
  const LayerMask lm = itemLayers(b, *pk.item);
  if (!((lm >> layer) & 1))
    for (LayerId l : b.copperLayers())
      if ((lm >> l) & 1) {
        layer = l;
        break;
      }
  Coord w = 0, gap = 0;
  if (!b.pairRule(pair, layer, w, gap)) {
    emit status(tr("Прокладка дифф. пары: нет правила волнового сопротивления пары на слое %1").arg(QString::fromStdString(b.layers[size_t(layer)].name)));
    return;
  }
  route_.pair = {};
  route_.pair.pair = pair;
  route_.pair.netP = positive ? net : other;
  route_.pair.netN = positive ? other : net;
  route_.pair.w = w;
  route_.pair.gap = gap;
  route_.pair.fromP = positive ? pk.snap : *partner;
  route_.pair.fromN = positive ? *partner : pk.snap;
  route_.on = true;
  route_.net = net;
  route_.layer = layer;
  doc_->setActiveLayer(layer);
  route_.width = 2 * w + gap;
  route_.tracks.clear();
  route_.vias.clear();
  route_.viaFrom.clear();
  route_.last = (route_.pair.fromP + route_.pair.fromN) * 0.5;
  route_.dir.reset();
  route_.hint.clear();
  route_.target.reset();
  emit status(tr("Прокладка дифф. пары %1: щёлкните, где поставить замок").arg(QString::fromStdString(ds.name)));
  refresh();
}

void BoardView::pairAddPoint(Vec2 at, const Pick& pk) {
  const Board& b = *doc_->board();
  if (!route_.pair.clasp) {  // the second click: the clasp
    route_.pair.clasp = true;
    route_.last = at;
    route_.dir.reset();
    emit status(tr("Ведите пару; щелчок по контакту цепи пары — завершить, V — смена слоя, Enter — закончить"));
    refresh();
    return;
  }
  // A pad or via of the pair's nets: the clasp at the end of the last segment, the conductors to it and its partner.
  if (pk.item && (pk.item->type == ItemType::Pad || pk.item->type == ItemType::Via) && !route_.tracks.empty()) {
    const int net = itemNet(b, *pk.item);
    if (net == route_.pair.netP || net == route_.pair.netN) {
      if (auto partner = partnerOf(*pk.item, net == route_.pair.netP ? route_.pair.netN : route_.pair.netP)) {
        pairFinish(net == route_.pair.netP ? std::pair{pk.snap, *partner} : std::pair{*partner, pk.snap});
        return;
      }
    }
  }
  auto seg = makeSegment(route_.last, at);
  if (!seg) return;
  seg->net = kNoNet;
  if (route_.tracks.empty() && route_.pair.done.empty() && route_.pair.pSide == 0) {  // the positive conductor on the side of its pad
    const Vec2 d = seg->b.v() - seg->a.v();
    route_.pair.pSide = d.cross(route_.pair.fromP - seg->a.v()) >= 0 ? 1 : -1;
  }
  route_.tracks.push_back(*seg);
  route_.dir = endDirection(*seg);
  route_.last = at;
  refresh();
}

void BoardView::pairAddVia(LayerId to) {
  if (!route_.pair.clasp || route_.tracks.empty() || !route_.dir) return;
  Board& b = *doc_->board();
  // The section ends at a clasp here; two vias abreast of it, as far apart as the vias and the pair's gap need;
  // the next section starts from them on the next layer at a clasp on the same spot.
  const NetClass& nc = b.classOf(route_.pair.netP);
  const double s = std::max(double(nc.viaDiameter + b.clearance(route_.pair.netP, route_.pair.netN, route_.layer)), double(route_.pair.w + route_.pair.gap));
  const Vec2 n = route_.dir->perp() * double(route_.pair.pSide ? route_.pair.pSide : 1);
  const Vec2 viaP = route_.last + n * (s / 2), viaN = route_.last - n * (s / 2);
  PairRoute::Section sec{route_.layer, route_.tracks, route_.pair.fromP, route_.pair.fromN, viaP, viaN, true, route_.pair.w, route_.pair.gap};
  route_.pair.done.push_back(sec);
  for (auto [pos, net] : {std::pair{viaP, route_.pair.netP}, std::pair{viaN, route_.pair.netN}}) {
    Via v;
    v.pos = Point(pos);
    v.net = net;
    v.diameter = nc.viaDiameter;
    v.drill = nc.viaDrill;
    v.layers = b.allCopperMask();
    route_.pair.vias.push_back(v);
  }
  route_.layer = to;
  doc_->setActiveLayer(route_.layer);
  Coord w = route_.pair.w, gap = route_.pair.gap;
  if (b.pairRule(route_.pair.pair, route_.layer, w, gap)) {
    route_.pair.w = w;
    route_.pair.gap = gap;
  }
  route_.width = 2 * route_.pair.w + route_.pair.gap;
  route_.tracks.clear();
  route_.pair.fromP = viaP;
  route_.pair.fromN = viaN;
  refresh();
}

void BoardView::pairUndoLast() {
  if (!route_.tracks.empty()) {
    const Track t = route_.tracks.back();
    route_.tracks.pop_back();
    route_.last = t.a.v();  // back to where the piece began (the clasp, for the first)
    route_.dir.reset();
    if (!route_.tracks.empty()) route_.dir = endDirection(route_.tracks.back());
  } else if (!route_.pair.done.empty()) {  // back over the change of layer
    PairRoute::Section sec = route_.pair.done.back();
    route_.pair.done.pop_back();
    route_.pair.vias.resize(route_.pair.vias.size() >= 2 ? route_.pair.vias.size() - 2 : 0);
    route_.layer = sec.layer;
    doc_->setActiveLayer(route_.layer);
    route_.tracks = sec.axis;
    route_.pair.fromP = sec.fromP;
    route_.pair.fromN = sec.fromN;
    route_.last = route_.tracks.back().b.v();
    route_.dir = endDirection(route_.tracks.back());
    route_.pair.w = sec.w;
    route_.pair.gap = sec.gap;
    route_.width = 2 * sec.w + sec.gap;
  } else if (route_.pair.clasp) {
    route_.pair.clasp = false;
    route_.last = (route_.pair.fromP + route_.pair.fromN) * 0.5;
    route_.dir.reset();
  }
  refresh();
}

void BoardView::pairFinish(std::optional<std::pair<Vec2, Vec2>> endPads) {
  Board& b = *doc_->board();
  route_.on = false;
  std::vector<PairRoute::Section> all = route_.pair.done;
  if (route_.pair.clasp && !route_.tracks.empty()) {
    PairRoute::Section last{route_.layer, route_.tracks, route_.pair.fromP, route_.pair.fromN, {}, {}, false, route_.pair.w, route_.pair.gap};
    if (endPads) {
      last.toP = endPads->first;
      last.toN = endPads->second;
      last.hasTo = true;
    }
    all.push_back(last);
  }
  if (all.empty()) {
    route_.pair = {};
    route_.tracks.clear();
    emit status(tr("Прокладка дифф. пары отменена"));
    refresh();
    return;
  }
  auto before = doc_->beginEdit();
  for (const auto& sec : all) {
    ZippedWire z;
    z.layer = sec.layer;
    z.pair = route_.pair.pair;
    z.netP = route_.pair.netP;
    z.netN = route_.pair.netN;
    z.pSide = route_.pair.pSide ? route_.pair.pSide : 1;
    z.condWidth = sec.w;
    z.gap = sec.gap;
    z.axis = sec.axis;
    for (Track& t : z.axis) {
      t.width = z.width();
      t.net = kNoNet;
      t.layer = sec.layer;
    }
    const int zi = int(b.zips.size());
    b.zips.push_back(z);
    for (Track t : pairCopper(sec)) {
      // The conductors (the pieces of the offset axis) belong to the section; the stubs do not.
      const bool stub = (t.a.v() - sec.fromP).len() <= edit::kJoinTol || (t.a.v() - sec.fromN).len() <= edit::kJoinTol ||
                        (sec.hasTo && ((t.b.v() - sec.toP).len() <= edit::kJoinTol || (t.b.v() - sec.toN).len() <= edit::kJoinTol));
      if (!stub) t.zip = zi;
      t.edited = true;
      b.tracks.push_back(t);
    }
  }
  for (const Via& v : route_.pair.vias) b.vias.push_back(v);
  doc_->commitEdit(before, tr("Прокладка дифф. пары"));
  route_.pair = {};
  route_.tracks.clear();
  emit status(tr("Дифференциальная пара проложена"));
  refresh();
}

}  // namespace xr::gui
