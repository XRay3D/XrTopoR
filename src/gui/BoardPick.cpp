// What the board view (BoardView.h) shows of the layers, what lies under a click, and the selection made of it:
// by a click (and the clicks after it at one place), a frame, a whole wire or net, the inverse, everything.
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
#include "core/Prof.h"
#include "gui/AppSettings.h"
#include "gui/SmallDialogs.h"
#include "router/topo/ModelTools.h"
#include "router/topo/Optimizer.h"
#include "router/topo/Refine.h"
#include "router/topo/Wires.h"
#include "topo/Chains.h"

namespace xr::gui {

bool BoardView::layerVisible(LayerId l) const { return doc_->layerVisible(l); }

LayerMask BoardView::visibleCopper() const {
  LayerMask m = 0;
  for (LayerId l : doc_->board()->copperLayers())
    if (layerVisible(l)) m |= LayerMask(1) << l;
  return m;
}

const BoardView::PickCache& BoardView::pickCache() const {
  const Board& b = *doc_->board();
  std::vector<char> shown(b.layers.size());
  for (LayerId l = 0; l < LayerId(b.layers.size()); ++l) shown[size_t(l)] = layerVisible(l);
  PickCache& c = pickCache_;
  if (c.revision == doc_->revision() && c.shown == shown && c.components.size() == b.components.size() &&
      c.texts.size() == b.texts.size())
    return c;
  c.revision = doc_->revision();
  c.shown = std::move(shown);
  c.components.resize(b.components.size());
  for (int ci = 0; ci < int(b.components.size()); ++ci)
    c.components[size_t(ci)] = componentBounds(b, ci, [&](LayerId l) { return l >= 0 && l < LayerId(c.shown.size()) && c.shown[size_t(l)]; });
  c.texts.resize(b.texts.size());
  for (size_t i = 0; i < b.texts.size(); ++i) c.texts[i] = b.textBox(b.texts[i]);
  return c;
}

BoardView::Pick BoardView::pick(QPointF screen) const {
  Pick pk;
  if (!doc_->hasBoard()) return pk;
  const Board& b = *doc_->board();
  const DisplayControl& d = doc_->display();
  uint32_t filter = doc_->selectionFilter();
  Vec2 w = toWorld(screen);
  pk.snap = snapped(w);
  double tol = 4.0 / scale_;  // 4 px
  BBox q;
  q.add(w);
  LayerMask vis = visibleCopper();
  // Prefer the active layer, then anything visible; vias > the pad under the cursor > tracks > pads
  // nearby (a click inside a pad takes its component, not the wire ending there).
  double best = std::numeric_limits<double>::max();
  int bestRank = 99;
  auto passed = [&](ItemRef r) { return r::contains(cycleSkipItems_, r); };
  auto consider = [&](ItemRef r, int rank) {
    if (passed(r)) return;
    if (r.type == ItemType::Pad && (filter & SelComponents) && r::contains(cycleSkipComps_, b.pads[r.index].component)) return;
    for (auto& s : itemShapes(b, r)) {
      double dist = s.distance(w);
      if (dist > tol) continue;
      if (r.type == ItemType::Pad && dist > 0) rank = 3;
      bool active = itemLayers(b, r) & (LayerMask(1) << doc_->activeLayer());
      int rk = rank + (active ? 0 : 10);
      if (rk < bestRank || (rk == bestRank && dist < best)) {
        best = dist;
        bestRank = rk;
        pk.item = r;
      }
    }
  };
  bool pads = (filter & (SelPins | SelComponents)) && d.flag("showMetalPads");
  doc_->index().query(q.inflated(tol), vis, [&](ItemRef r) {
    switch (r.type) {
      case ItemType::Via:
        if ((filter & SelVias) && d.flag("showVias")) consider(r, 0);
        break;
      case ItemType::Track:
        if ((filter & SelWires) && d.flag("showWires")) consider(r, 2);
        break;
      case ItemType::Pad:
        if (pads) consider(r, 1);
        break;
      default: break;  // areas and drawings are picked below
    }
  });
  if (pk.item) {
    if (pk.item->type == ItemType::Pad) {
      pk.component = filter & SelComponents ? b.pads[pk.item->index].component : -1;
      pk.snap = b.pads[pk.item->index].pos.v();
    } else if (pk.item->type == ItemType::Via) {
      pk.snap = b.vias[pk.item->index].pos.v();
    } else {
      const Track& t = b.tracks[pk.item->index];
      if ((t.a.v() - w).len() < tol * 2) pk.snap = t.a.v();
      else if ((t.b.v() - w).len() < tol * 2) pk.snap = t.b.v();
      else if (!t.isArc()) pk.snap = closestPointOnSegment(w, t.a.v(), t.b.v());
    }
    return pk;
  }
  const PickCache& cache = pickCache();
  // Texts in their box; keepouts and board drawings (outline, details) near their lines.
  if (filter & SelTexts)
    for (int i = int(b.texts.size()) - 1; i >= 0; --i) {
      const Text& t = b.texts[i];
      const auto& c = cache.texts[size_t(i)];
      if (layerVisible(t.layer) && textShown(t) && pointInPolygon(w, {c.begin(), c.end()}) && !passed({ItemType::Text, i})) {
        pk.item = ItemRef{ItemType::Text, i};
        return pk;
      }
    }
  {
    double bd = tol;
    auto edgeDist = [&](const Shape& sh) {
      if (sh.kind != Shape::Kind::Polygon) return std::abs(sh.distance(w));
      double m = std::numeric_limits<double>::max();
      for (size_t k = 0; k < sh.poly.size(); ++k)
        m = std::min(m, distPointSegment(w, sh.poly[k], sh.poly[(k + 1) % sh.poly.size()]));
      return m;
    };
    if (filter & SelKeepouts)
      for (int i = 0; i < int(b.keepouts.size()); ++i) {
        if (!keepoutVisible(b.keepouts[i]) || passed({ItemType::Keepout, i})) continue;
        for (auto& sh : b.keepouts[i].shapes())
          if (double dd = edgeDist(sh); dd <= bd) {
            bd = dd;
            pk.item = ItemRef{ItemType::Keepout, i};
          }
      }
    for (int i = 0; i < int(b.graphics.size()); ++i) {
      LayerId l = b.graphics[i].layer;
      if (l < 0 || l >= LayerId(b.layers.size())) continue;
      bool edge = b.layers[l].kind == LayerKind::Edge;
      if (edge ? !(filter & SelBoard) || !d.flag("showBoardOutline") : !(filter & SelMechDetails) || !layerVisible(l)) continue;
      // Drawings lying on one another (TopoR's contour beside the outline's lines): the selected one is taken.
      if (passed({ItemType::Detail, i})) continue;
      bool chosen = r::contains(doc_->selectedItems(), ItemRef{ItemType::Detail, i});
      for (auto& sh : itemShapes(b, {ItemType::Detail, i}))
        if (double dd = std::max(0.0, sh.distance(w)); dd < bd || (dd == bd && (chosen || !pk.item))) {
          bd = dd;
          pk.item = ItemRef{ItemType::Detail, i};
        }
    }
    if (pk.item) return pk;
  }
  // Component by the rectangle round its pads and visible drawings, in its own frame (turned with it).
  if ((filter & SelComponents) && d.flag("showComponents"))
    for (int ci = 0; ci < int(b.components.size()); ++ci) {
      if (!componentVisible(ci) || r::contains(cycleSkipComps_, ci)) continue;
      const BBox& bb = cache.components[size_t(ci)];
      if (bb.valid() && bb.inflated(tol).contains(b.components[ci].toLocal(w))) {
        pk.component = ci;
        return pk;
      }
    }
  // Copper area under the cursor (the active layer first).
  if ((filter & SelCoppers) && d.flag("showCoppers")) {
    int best = -1;
    for (int zi = 0; zi < int(b.zones.size()); ++zi) {
      const Zone& z = b.zones[zi];
      if (!layerVisible(z.layer) || z.outline.size() < (z.open() ? 2u : 3u) || passed({ItemType::Zone, zi})) continue;
      // A poured area is taken by its copper, an unpoured one by its contour alone: its inside is empty board, and a
      // click there meant what lies there (the areas of a board with its pours taken off covered everything).
      bool hit = false;
      if (!z.filled.empty()) {
        hit = r::any_of(z.filled, [&](const Polyline& f) { return pointInPolygon(w, f); });
      } else {
        // (By the outline's line, as wide as it is drawn.)
        const size_t sides = z.open() ? z.outline.size() - 1 : z.outline.size();
        for (size_t k = 0; k < sides && !hit; ++k)
          hit = distPointSegment(w, z.outline[k], z.outline[(k + 1) % z.outline.size()]) <= tol + double(z.lineWidth) / 2;
      }
      if (!hit) continue;
      // The active layer's first; of two there the smaller (the one inside the other).
      auto rank = [&](int i) { return std::pair(b.zones[size_t(i)].layer != doc_->activeLayer(), std::abs(polygonArea(b.zones[size_t(i)].outline))); };
      if (best < 0 || rank(zi) < rank(best)) best = zi;
    }
    if (best >= 0) pk.item = ItemRef{ItemType::Zone, best};
  }
  // A keepout's area by its inside, when nothing else is there (its border was looked for above): the smallest.
  if (!pk.item && (filter & SelKeepouts)) {
    double least = std::numeric_limits<double>::max();
    for (int i = 0; i < int(b.keepouts.size()); ++i) {
      if (!keepoutVisible(b.keepouts[i]) || passed({ItemType::Keepout, i})) continue;
      for (const Graphic& g : b.keepouts[i].shape) {
        if (!Keepout::isArea(g)) continue;
        const Polyline loop = g.path();
        if (loop.size() < 3 || !pointInPolygon(w, loop)) continue;
        if (const double area = std::abs(polygonArea(loop)); area < least) {
          least = area;
          pk.item = ItemRef{ItemType::Keepout, i};
        }
      }
    }
  }
  return pk;
}

bool BoardView::componentVisible(int ci) const {
  const DisplayControl& d = doc_->display();
  if (!d.flag("showComponents")) return false;
  return doc_->board()->components[ci].side == Side::Bottom ? d.flag("showCompBot") : d.flag("showCompTop");
}

bool BoardView::textShown(const Text& t) const {
  const DisplayControl& d = doc_->display();
  if (!t.isLabel()) return d.flag("showTexts");
  if (t.component >= int(doc_->board()->components.size()) || !componentVisible(t.component)) return false;
  return d.flag(t.attr == "RefDes" ? "showLabelRefDes" : t.attr == "PartName" ? "showLabelPartName" : "showLabelOther");
}

bool BoardView::keepoutVisible(const Keepout& k) const {
  const DisplayControl& d = doc_->display();
  if (!d.flag("showKeepouts")) return false;
  if (k.role == Keepout::Role::Place) return d.flag("showPlaceKeepouts", false);
  if (!d.flag("showRouteKeepouts")) return false;
  LayerMask lm = k.layers ? k.layers : doc_->board()->allCopperMask();
  return (lm & visibleCopper()) != 0;
}

void BoardView::cycleTook(const Pick& pk) {
  if (pk.component >= 0) cycleSkipComps_.push_back(pk.component);
  else if (pk.item) cycleSkipItems_.push_back(*pk.item);
}

void BoardView::clickSelect(const Pick& pk, Qt::KeyboardModifiers mods) {
  bool add = mods & (Qt::ShiftModifier | Qt::ControlModifier);
  auto items = add ? doc_->selectedItems() : std::vector<ItemRef>{};
  auto comps = add ? doc_->selectedComponents() : std::vector<int>{};
  auto toggle = [&](auto& list, auto v) {
    if (auto it = r::find(list, v); it != list.end()) list.erase(it);
    else list.push_back(v);
  };
  if (pk.item && pk.item->type == ItemType::Track && doc_->board()->tracks[pk.item->index].zip >= 0) {
    // A conductor of a zipped section: the whole section, as a wire (X: both nets, then the piece alone).
    const bool had = r::contains(items, *pk.item);
    for (ItemRef r : sectionTracks(doc_->board()->tracks[pk.item->index].zip)) {
      std::erase(items, r);
      if (!had) items.push_back(r);
    }
    cycleSeed_ = pk.item->index;
    cycleLevel_ = 1;
  } else if (pk.item && pk.item->type == ItemType::Track && doc_->board()->tracks[pk.item->index].serp >= 0) {
    // A piece of a serpent: the serpent whole, an object of its own (X: the wire, then the net).
    const int serp = doc_->board()->tracks[pk.item->index].serp;
    const bool had = r::contains(items, *pk.item);
    for (int i = 0; i < int(doc_->board()->tracks.size()); ++i) {
      if (doc_->board()->tracks[size_t(i)].serp != serp) continue;
      std::erase(items, ItemRef{ItemType::Track, i});
      if (!had) items.push_back({ItemType::Track, i});
    }
    cycleSeed_ = pk.item->index;
    cycleLevel_ = 0;
  } else if (pk.item && pk.item->type != ItemType::Pad) {
    toggle(items, *pk.item);
    cycleSeed_ = pk.item->type == ItemType::Track ? pk.item->index : -1;
    cycleLevel_ = 0;
  } else if (pk.component >= 0) {
    toggle(comps, pk.component);
    if (pk.item && !add) items.push_back(*pk.item);
  } else if (pk.item) {
    toggle(items, *pk.item);  // a pad alone (components filtered out)
  }
  doc_->setSelection(std::move(items), std::move(comps));
}

namespace {

// Items without repeats in the order they came: the list with a set beside it (a search of the list for each one was
// quadratic in a frame over the whole board).
class ItemList {
 public:
  explicit ItemList(std::vector<ItemRef> start = {}) {
    for (ItemRef r : start) add(r);
  }
  static uint64_t key(ItemRef r) { return uint64_t(uint32_t(r.type)) << 32 | uint32_t(r.index); }
  bool contains(ItemRef r) const { return seen_.contains(key(r)); }
  void add(ItemRef r) {
    if (seen_.insert(key(r)).second) items_.push_back(r);
  }
  std::vector<ItemRef> take() { return std::move(items_); }

 private:
  std::vector<ItemRef> items_;
  std::unordered_set<uint64_t> seen_;
};

}  // namespace

void BoardView::selectInFrame(QRectF screenRect, bool crossing, bool add) {
  const Board& b = *doc_->board();
  const DisplayControl& d = doc_->display();
  uint32_t filter = doc_->selectionFilter();
  BBox box;
  box.add(toWorld(screenRect.topLeft()));
  box.add(toWorld(screenRect.bottomRight()));
  // Window (left to right): objects entirely inside; crossing (right to left): touched ones too.
  auto hit = [&](const BBox& bb) {
    if (!bb.valid()) return false;
    if (crossing) return bb.intersects(box);
    return box.contains({bb.minX, bb.minY}) && box.contains({bb.maxX, bb.maxY});
  };
  ItemList items(add ? doc_->selectedItems() : std::vector<ItemRef>{});
  std::vector<int> comps = add ? doc_->selectedComponents() : std::vector<int>{};
  std::vector<char> compTaken(b.components.size(), 0);
  for (int c : comps)
    if (c >= 0 && c < int(compTaken.size())) compTaken[size_t(c)] = 1;
  auto addItem = [&](ItemRef r) { items.add(r); };
  if ((filter & SelWires) && d.flag("showWires"))
    for (int i = 0; i < int(b.tracks.size()); ++i)
      if (layerVisible(b.tracks[i].layer) && hit(itemBBox(b, {ItemType::Track, i}))) addItem({ItemType::Track, i});
  if ((filter & SelVias) && d.flag("showVias"))
    for (int i = 0; i < int(b.vias.size()); ++i)
      if (hit(itemBBox(b, {ItemType::Via, i}))) addItem({ItemType::Via, i});
  if ((filter & SelCoppers) && d.flag("showCoppers"))
    for (int i = 0; i < int(b.zones.size()); ++i) {
      BBox bb;
      for (auto& v : b.zones[i].outline) bb.add(v);
      if (layerVisible(b.zones[i].layer) && hit(bb)) addItem({ItemType::Zone, i});
    }
  if (filter & SelComponents)
    for (int ci = 0; ci < int(b.components.size()); ++ci) {
      if (!componentVisible(ci)) continue;
      BBox bb;
      for (int pi : b.components[ci].pads) bb.add(b.pads[pi].shapeGeom().bbox());
      if (hit(bb) && !compTaken[size_t(ci)]) {
        compTaken[size_t(ci)] = 1;
        comps.push_back(ci);
      }
    }
  if (filter & SelTexts)
    for (int i = 0; i < int(b.texts.size()); ++i)
      if (layerVisible(b.texts[i].layer) && textShown(b.texts[i]) && hit(itemBBox(b, {ItemType::Text, i}))) addItem({ItemType::Text, i});
  if (filter & SelKeepouts)
    for (int i = 0; i < int(b.keepouts.size()); ++i)
      if (keepoutVisible(b.keepouts[i]) && hit(itemBBox(b, {ItemType::Keepout, i}))) addItem({ItemType::Keepout, i});
  for (int i = 0; i < int(b.graphics.size()); ++i) {
    LayerId l = b.graphics[i].layer;
    if (l < 0 || l >= LayerId(b.layers.size())) continue;
    bool edge = b.layers[l].kind == LayerKind::Edge;
    // TopoR: drawings are taken by a frame only when wholly inside it.
    if (edge ? (filter & SelBoard) && d.flag("showBoardOutline") : (filter & SelMechDetails) && layerVisible(l)) {
      BBox bb = itemBBox(b, {ItemType::Detail, i});
      if (box.contains({bb.minX, bb.minY}) && box.contains({bb.maxX, bb.maxY})) addItem({ItemType::Detail, i});
    }
  }
  doc_->setSelection(items.take(), std::move(comps));
}

std::vector<ItemRef> BoardView::wireOf(int track) const {
  // A wire as TopoR selects it: same-net tracks of one layer joined end to end, up to a pad, a via
  // or a junction where several tracks meet (none of those is part of it). A conductor of a zipped pair:
  // the whole section, both conductors (X once more takes both nets).
  const Board& b = *doc_->board();
  const Track& t0 = b.tracks[track];
  if (t0.zip >= 0) {
    std::vector<ItemRef> out;
    for (int i = 0; i < int(b.tracks.size()); ++i)
      if (b.tracks[i].zip == t0.zip) out.push_back({ItemType::Track, i});
    return out;
  }
  const int net = t0.net;
  const LayerId layer = t0.layer;
  const LayerMask lm = LayerMask(1) << layer;
  // The copper of the net the point lies in: a pad or a via (-1: none). The wire runs on inside it
  // up to the connection point (the segments within one pad or via are part of the wire).
  auto copperAt = [&](Vec2 p) -> std::pair<ItemType, int> {
    for (int i = 0; i < int(b.pads.size()); ++i) {
      const Pad& pad = b.pads[i];
      if (pad.net == net && (pad.copper & lm) && pad.shapeGeom().contains(p)) return {ItemType::Pad, i};
    }
    for (int i = 0; i < int(b.vias.size()); ++i) {
      const Via& v = b.vias[i];
      if (v.net == net && v.onLayer(layer) && (v.pos.v() - p).len() <= v.diameter / 2.0) return {ItemType::Via, i};
    }
    return {ItemType::Track, -1};
  };
  // The vertices of the track graph: ends glued within 10 % of the width. Tracks shorter than that are the
  // vertex itself and no branch of it; by a tolerance of half a width the short pieces of a serpentine and the
  // tangents between arcs all met in one point, and the wire stopped there as at a junction.
  std::vector<char> mine(b.tracks.size(), 0);
  mine[track] = 1;
  const topo::WireGraph g = topo::wireGraph(b, mine);
  auto endOf = [&](const Track& t, int e) { return e ? t.b.v() : t.a.v(); };
  // Ends that meet by no more than half a width: a free end of the graph, with one other track there.
  auto touching = [&](Vec2 p, double tol) {
    std::vector<int> ts;
    for (int ti = 0; ti < int(b.tracks.size()); ++ti) {
      const Track& t = b.tracks[ti];
      if (t.net != net || t.layer != layer) continue;
      if ((t.a.v() - p).len() <= tol || (t.b.v() - p).len() <= tol) ts.push_back(ti);
    }
    return ts;
  };
  std::vector<char> seen(b.tracks.size(), 0);
  std::vector<ItemRef> out;
  auto take = [&](int ti) {
    seen[ti] = 1;
    out.push_back({ItemType::Track, ti});
  };
  std::vector<std::pair<int, int>> todo{{track, 0}, {track, 1}};  // (track, the end to go on from)
  take(track);
  while (!todo.empty()) {
    auto [ti, e] = todo.back();
    todo.pop_back();
    const Vec2 p = endOf(b.tracks[ti], e);
    const int v = g.vid[ti][e];
    int degree = 0;  // of the tracks that are more than the vertex (a loop round a via counts twice)
    std::vector<int> others;
    for (int o : g.ends[v])
      if (!g.tiny[o]) {
        ++degree;
        if (o != ti && !r::contains(others, o)) others.push_back(o);
      }
    if (degree > 2) continue;  // a junction
    if (degree <= 2)
      for (int o : g.ends[v])
        if (g.tiny[o] && !seen[o]) take(o);
    if (!g.tiny[ti] && degree == 1) {
      auto nb = touching(p, b.tracks[ti].width / 2.0);
      if (nb.size() == 2) others.push_back(nb[0] == ti ? nb[1] : nb[0]);
    }
    const auto copper = copperAt(p);
    for (int o : others) {
      if (seen[o]) continue;
      const Track& t = b.tracks[o];
      const int nearEnd = g.vid[o][0] == v ? 0 : g.vid[o][1] == v ? 1 : (t.a.v() - p).len() <= (t.b.v() - p).len() ? 0 : 1;
      const int farEnd = 1 - nearEnd;
      if (copper.second >= 0 && copperAt(endOf(t, farEnd)) != copper) continue;  // leaves the pad or via: not this wire
      take(o);
      todo.push_back({o, farEnd});
    }
  }
  return out;
}

void BoardView::selectWire() {
  if (!doc_->hasBoard()) return;
  ItemList items;
  for (ItemRef r : doc_->selectedItems())
    if (r.type == ItemType::Track && !items.contains(r))  // (a track of a wire taken already: the same wire)
      for (ItemRef w : wireOf(r.index)) items.add(w);
  if (std::vector<ItemRef> all = items.take(); !all.empty()) doc_->setSelection(std::move(all), {});
}

void BoardView::selectNet() {
  if (!doc_->hasBoard()) return;
  const Board& b = *doc_->board();
  std::vector<char> nets(b.nets.size(), 0);
  bool any = false;
  for (ItemRef r : doc_->selectedItems())
    if (int n = itemNet(b, r); n >= 0 && n < int(nets.size())) any = nets[size_t(n)] = 1;
  if (!any) return;
  auto mine = [&](int net) { return net >= 0 && net < int(nets.size()) && nets[size_t(net)]; };
  std::vector<ItemRef> items;
  for (int i = 0; i < int(b.tracks.size()); ++i)
    if (mine(b.tracks[i].net)) items.push_back({ItemType::Track, i});
  for (int i = 0; i < int(b.vias.size()); ++i)
    if (mine(b.vias[i].net)) items.push_back({ItemType::Via, i});
  for (int i = 0; i < int(b.pads.size()); ++i)
    if (mine(b.pads[i].net)) items.push_back({ItemType::Pad, i});
  doc_->setSelection(std::move(items), {});
}

void BoardView::cycleSelection() {
  if (!doc_->hasBoard()) return;
  auto items = doc_->selectedItems();
  if (items.size() == 1 && items[0].type == ItemType::Track && cycleLevel_ != 1) {
    cycleSeed_ = items[0].index;
    cycleLevel_ = 1;
    selectWire();
  } else if (cycleLevel_ == 1 && cycleSeed_ >= 0) {
    cycleLevel_ = 2;
    selectNet();
  } else if (cycleLevel_ == 2 && cycleSeed_ >= 0 && cycleSeed_ < int(doc_->board()->tracks.size())) {
    cycleLevel_ = 0;
    doc_->setSelection({{ItemType::Track, cycleSeed_}}, {});
  }
}

void BoardView::invertSelection() {
  if (!doc_->hasBoard()) return;
  const Board& b = *doc_->board();
  const DisplayControl& d = doc_->display();
  uint32_t filter = doc_->selectionFilter();
  const ItemList items(doc_->selectedItems());
  std::vector<char> comps(b.components.size(), 0);
  for (int c : doc_->selectedComponents())
    if (c >= 0 && c < int(comps.size())) comps[size_t(c)] = 1;
  std::vector<ItemRef> ni;
  std::vector<int> nc;
  if ((filter & SelWires) && d.flag("showWires"))
    for (int i = 0; i < int(b.tracks.size()); ++i)
      if (layerVisible(b.tracks[i].layer) && !items.contains(ItemRef{ItemType::Track, i}))
        ni.push_back({ItemType::Track, i});
  if ((filter & SelVias) && d.flag("showVias"))
    for (int i = 0; i < int(b.vias.size()); ++i)
      if (!items.contains(ItemRef{ItemType::Via, i})) ni.push_back({ItemType::Via, i});
  if ((filter & SelCoppers) && d.flag("showCoppers"))
    for (int i = 0; i < int(b.zones.size()); ++i)
      if (layerVisible(b.zones[i].layer) && !items.contains(ItemRef{ItemType::Zone, i}))
        ni.push_back({ItemType::Zone, i});
  if (filter & SelComponents)
    for (int i = 0; i < int(b.components.size()); ++i)
      if (componentVisible(i) && !comps[size_t(i)]) nc.push_back(i);
  doc_->setSelection(std::move(ni), std::move(nc));
}

// Ctrl+A: what a crossing frame round the whole board would take — by the selection filter and the
// visibility of the layers and kinds, as TopoR does.
void BoardView::selectAll() {
  if (!doc_->hasBoard()) return;
  const Board& b = *doc_->board();
  BBox all;
  for (const auto& loop : b.outline)
    for (Vec2 p : loop) all.add(p);
  for (const Track& t : b.tracks) all.add(itemBBox(b, {ItemType::Track, int(&t - b.tracks.data())}));
  for (const Via& v : b.vias) all.add(v.pos.v());
  for (const Pad& p : b.pads) all.add(p.pos.v());
  for (const Text& t : b.texts) all.add(itemBBox(b, {ItemType::Text, int(&t - b.texts.data())}));
  for (const Graphic& g : b.graphics) all.add(itemBBox(b, {ItemType::Detail, int(&g - b.graphics.data())}));
  if (!all.valid()) return;
  const double margin = 10 * kNmPerMm;
  QPointF a = toScreen({all.minX - margin, all.minY - margin}), c = toScreen({all.maxX + margin, all.maxY + margin});
  selectInFrame(QRectF(a, c).normalized(), true, false);
}

}  // namespace xr::gui
