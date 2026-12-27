#include "core/Connectivity.h"

#include <limits>
#include <map>
#include <numeric>

#include "core/BoxGrid.h"
#include "core/Prof.h"

namespace xr {

namespace {
struct Dsu {
  std::vector<int> p;
  explicit Dsu(int n) : p(n) { r::iota(p, 0); }
  int find(int x) { while (p[x] != x) x = p[x] = p[p[x]]; return x; }
  void unite(int a, int b) { p[find(a)] = find(b); }
};

struct Anchor {
  Vec2 p;
  ItemRef ref;
};
}  // namespace

namespace {
// What touches what: the items of `near(r, box, layers, fn)` that are of r's net and whose shapes come within the
// contact tolerance of r's are joined with it.
template <class Shapes, class Near>
Connectivity computeWith(const Board& b, Shapes&& shapesOf, Near&& near, const std::vector<char>* nets = nullptr);
Connectivity computeOf(const Board& b, const std::vector<char>* nets);
}  // namespace

// With no index given: the shapes of every item are made once, and the neighbours come from a grid of their
// boxes (BoxGrid). (A tree of boxes was built first, from every item's shapes made for it alone: the shapes of
// an arc track are tens of capsules, and F7's judge asks for the connections of every drawing.)
Connectivity Connectivity::compute(const Board& b) { return computeOf(b, nullptr); }
Connectivity Connectivity::compute(const Board& b, const std::vector<char>& nets) { return computeOf(b, &nets); }

namespace {
Connectivity computeOf(const Board& b, const std::vector<char>* nets) {
  const int P = int(b.pads.size()), T = int(b.tracks.size()), V = int(b.vias.size()), Z = int(b.zones.size());
  const size_t N = size_t(P + T + V + Z);
  auto refOf = [&](size_t k) {
    const int i = int(k);
    return i < P ? ItemRef{ItemType::Pad, i} : i < P + T ? ItemRef{ItemType::Track, i - P} : i < P + T + V ? ItemRef{ItemType::Via, i - P - T} : ItemRef{ItemType::Zone, i - P - T - V};
  };
  struct Made {
    std::vector<Shape> shapes;
    std::vector<BBox> boxes;
  };
  std::vector<Made> made(N);
  std::vector<BBox> itemBox(N);
  std::vector<LayerMask> itemMask(N);
  {
    ProfScope ps("conn.index");
    for (size_t k = 0; k < N; ++k) {
      const ItemRef r = refOf(k);
      const int net = itemNet(b, r);
      if (net == kNoNet) continue;  // (joins nothing, and nothing asks for it)
      if (nets && !(net < int(nets->size()) && (*nets)[size_t(net)])) continue;  // (not a net asked for)
      made[k].shapes = itemShapesExact(b, r);
      made[k].boxes.reserve(made[k].shapes.size());
      for (const Shape& sh : made[k].shapes) {
        made[k].boxes.push_back(sh.bbox());
        itemBox[k].add(made[k].boxes.back());
      }
      itemMask[k] = itemLayers(b, r);
    }
  }
  BoxGrid grid;
  grid.build(itemBox);
  auto idOf = [&](ItemRef r) {
    switch (r.type) {
      case ItemType::Pad: return size_t(r.index);
      case ItemType::Track: return size_t(P + r.index);
      case ItemType::Via: return size_t(P + T + r.index);
      default: return size_t(P + T + V + r.index);
    }
  };
  std::vector<int> hits;
  return computeWith(
      b, [&](ItemRef r) -> const Made& { return made[idOf(r)]; },
      [&](ItemRef, const BBox& box, LayerMask layers, auto&& fn) {
        grid.query(box, hits);
        for (int j : hits)
          if (itemMask[size_t(j)] & layers) fn(refOf(size_t(j)));
      },
      nets);
}
}  // namespace

Connectivity Connectivity::compute(const Board& b, const SpatialIndex& idx) {
  const int P = int(b.pads.size()), T = int(b.tracks.size()), V = int(b.vias.size()), Z = int(b.zones.size());
  auto id = [&](ItemRef r) {
    switch (r.type) {
      case ItemType::Pad: return r.index;
      case ItemType::Track: return P + r.index;
      case ItemType::Via: return P + T + r.index;
      case ItemType::Zone: return P + T + V + r.index;
    }
    return 0;
  };
  // An item's shapes and their boxes, made once: a pour's fill is polygons of thousands of points, and every
  // track, via and pad of its net asks for them (made anew for each, a board with four pours took 130 ms).
  struct Cached {
    std::vector<Shape> shapes;
    std::vector<BBox> boxes;
    bool made = false;
  };
  std::vector<Cached> cache(size_t(P + T + V + Z));
  auto shapesOf = [&](ItemRef r) -> const Cached& {
    Cached& c = cache[size_t(id(r))];
    if (!c.made) {
      c.shapes = itemShapesExact(b, r);
      c.boxes.reserve(c.shapes.size());
      for (const Shape& s : c.shapes) c.boxes.push_back(s.bbox());
      c.made = true;
    }
    return c;
  };
  return computeWith(b, shapesOf, [&](ItemRef, const BBox& box, LayerMask layers, auto&& fn) { idx.query(box, layers, fn); });
}

namespace {
template <class Shapes, class Near>
Connectivity computeWith(const Board& b, Shapes&& shapesOf, Near&& near, const std::vector<char>* only) {
  auto asked = [&](int net) { return net != kNoNet && (!only || (net < int(only->size()) && (*only)[size_t(net)])); };
  const int P = int(b.pads.size()), T = int(b.tracks.size()), V = int(b.vias.size()), Z = int(b.zones.size());
  // (An area is as many things as its pour has pieces: two of them, a wire of another net between, join nothing.)
  std::vector<int> firstPiece(size_t(Z) + 1, P + T + V);
  for (int i = 0; i < Z; ++i) firstPiece[size_t(i) + 1] = firstPiece[size_t(i)] + (asked(b.zones[size_t(i)].net) ? int(b.zones[size_t(i)].filled.size()) : 0);
  auto id = [&](ItemRef r) {
    switch (r.type) {
      case ItemType::Pad: return r.index;
      case ItemType::Track: return P + r.index;
      case ItemType::Via: return P + T + r.index;
      case ItemType::Zone: return firstPiece[size_t(r.index)];
    }
    return 0;
  };
  Dsu dsu(firstPiece.back());
  const double eps = 1000;  // 1 um contact tolerance
  // Two shapes whose boxes are further apart than the tolerance do not touch: no need to measure.
  auto apart = [&](const BBox& p, const BBox& q) {
    return p.minX - q.maxX > eps || q.minX - p.maxX > eps || p.minY - q.maxY > eps || q.minY - p.maxY > eps;
  };
  auto connect = [&](ItemRef r) {
    int net = itemNet(b, r);
    if (!asked(net)) return;
    const auto& mine = shapesOf(r);
    LayerMask lm = itemLayers(b, r);
    BBox bb;
    for (const BBox& sb : mine.boxes) bb.add(sb);
    near(r, bb.inflated(eps), lm, [&](ItemRef o) {
      if (o == r || itemNet(b, o) != net) return;
      // (Each piece of a pour is a thing of its own, any other item is one of all its shapes.)
      const bool pieces = r.type == ItemType::Zone, theirPieces = o.type == ItemType::Zone;
      const int me = id(r), it = id(o);
      if (!pieces && !theirPieces && dsu.find(it) == dsu.find(me)) return;
      const auto& theirs = shapesOf(o);
      for (size_t i = 0; i < mine.shapes.size(); ++i)
        for (size_t k = 0; k < theirs.shapes.size(); ++k) {
          if (apart(mine.boxes[i], theirs.boxes[k])) continue;
          const int x = me + (pieces ? int(i) : 0), y = it + (theirPieces ? int(k) : 0);
          if (dsu.find(x) == dsu.find(y) || mine.shapes[i].distance(theirs.shapes[k], eps) > eps) continue;
          dsu.unite(x, y);
          if (!pieces && !theirPieces) return;
        }
    });
  };
  // The pieces of one pour that touch (a thermal's bridges are pieces of their own).
  auto connectPieces = [&](int zi) {
    if (!asked(b.zones[size_t(zi)].net) || b.zones[size_t(zi)].filled.size() < 2) return;
    const auto& mine = shapesOf({ItemType::Zone, zi});
    const int first = firstPiece[size_t(zi)];
    std::vector<int> byLeft(mine.shapes.size());
    r::iota(byLeft, 0);
    r::sort(byLeft, {}, [&](int i) { return mine.boxes[size_t(i)].minX; });
    for (size_t i = 0; i < byLeft.size(); ++i)
      for (size_t k = i + 1; k < byLeft.size(); ++k) {
        const size_t x = size_t(byLeft[i]), y = size_t(byLeft[k]);
        if (mine.boxes[y].minX - mine.boxes[x].maxX > eps) break;
        if (apart(mine.boxes[x], mine.boxes[y]) || dsu.find(first + int(x)) == dsu.find(first + int(y))) continue;
        if (mine.shapes[x].distance(mine.shapes[y], eps) <= eps) dsu.unite(first + int(x), first + int(y));
      }
  };
  {
    ProfScope ps("conn.tracks");
    for (int i = 0; i < T; ++i) connect({ItemType::Track, i});
  }
  {
    ProfScope ps("conn.vias");
    for (int i = 0; i < V; ++i) connect({ItemType::Via, i});
  }
  {
    ProfScope ps("conn.zones");
    for (int i = 0; i < Z; ++i) connectPieces(i);
    for (int i = 0; i < Z; ++i) connect({ItemType::Zone, i});
  }
  ProfScope psMst("conn.clusters");

  Connectivity c;
  c.padCluster.assign(P, -1);
  c.trackCluster.assign(T, -1);
  c.viaCluster.assign(V, -1);

  // Group anchors per net and cluster.
  std::map<int, std::map<int, std::vector<Anchor>>> nets;
  for (int i = 0; i < P; ++i) {
    if (!asked(b.pads[i].net)) continue;
    int cl = dsu.find(i);
    c.padCluster[i] = cl;
    nets[b.pads[i].net][cl].push_back({b.pads[i].pos.v(), {ItemType::Pad, i}});
  }
  for (int i = 0; i < V; ++i) {
    if (!asked(b.vias[i].net)) continue;
    int cl = dsu.find(P + T + i);
    c.viaCluster[i] = cl;
    nets[b.vias[i].net][cl].push_back({b.vias[i].pos.v(), {ItemType::Via, i}});
  }
  for (int i = 0; i < T; ++i) {
    if (!asked(b.tracks[i].net)) continue;
    int cl = dsu.find(P + i);
    c.trackCluster[i] = cl;
    auto& v = nets[b.tracks[i].net][cl];
    v.push_back({b.tracks[i].a.v(), {ItemType::Track, i}});
    v.push_back({b.tracks[i].b.v(), {ItemType::Track, i}});
  }

  for (auto& [net, clusters] : nets) {
    // Only clusters containing a pad matter (stray track islands still count as clusters).
    std::vector<std::vector<Anchor>*> cl;
    for (auto& [k, v] : clusters) cl.push_back(&v);
    int n = int(cl.size());
    if (n <= 1) continue;
    ++c.unroutedNets;
    // Prim's MST over clusters, edge weight = closest anchor pair.
    std::vector<bool> in(n, false);
    std::vector<double> best(n, std::numeric_limits<double>::max());
    std::vector<std::pair<Anchor, Anchor>> link(n);
    in[0] = true;
    auto relax = [&](int from) {
      for (int j = 0; j < n; ++j) {
        if (in[j]) continue;
        for (auto& a : *cl[from])
          for (auto& bb : *cl[j]) {
            double d = (a.p - bb.p).len2();
            if (d < best[j]) { best[j] = d; link[j] = {a, bb}; }
          }
      }
    };
    relax(0);
    for (int it = 1; it < n; ++it) {
      int pick = -1;
      for (int j = 0; j < n; ++j)
        if (!in[j] && (pick < 0 || best[j] < best[pick])) pick = j;
      in[pick] = true;
      c.ratsnest.push_back({net, link[pick].first.p, link[pick].second.p, link[pick].first.ref, link[pick].second.ref});
      relax(pick);
    }
  }
  return c;
}
}  // namespace

}  // namespace xr
