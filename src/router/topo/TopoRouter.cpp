// Topological router.
//
// Topology database (per copper layer, over the shared routing mesh):
//   * every mesh edge keeps the ordered list of wire crossings (canonical v0 -> v1 order);
//   * every triangle keeps the chords wires make inside it (edge-crossing or vertex endpoints).
// A new route is legal when none of its chords crosses a chord of another net inside any
// triangle; given the entry position, the exit position on another edge is therefore forced.
// Capacity of an edge = free distance between its endpoint obstacles; overflow is negotiated
// (PathFinder-style present + history costs) with rip-up and reroute.
#include "router/topo/TopoRouter.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <deque>
#include <flat_map>
#include <flat_set>
#include <inplace_vector>
#include <mdspan>
#include <numeric>
#include <optional>
#include <print>
#include <queue>
#include <random>
#include <set>
#include <ranges>
#include <unordered_map>
#include <unordered_set>

#include "core/Fanouts.h"
#include "core/Connectivity.h"
#include "core/ZoneFill.h"
#include "drc/Drc.h"
#include "router/topo/Buses.h"
#include "router/topo/ModelRefine.h"
#include "router/topo/ModelRelax.h"
#include "router/topo/Optimizer.h"
#include "router/topo/Realizer.h"
#include "router/topo/Refine.h"
#include "router/topo/TopoMesh.h"

namespace xr::topo {

namespace {

constexpr double kUnit = 1e6;  // congestion cost unit: 1 mm of track
constexpr double kCrossHistory = 3.0;  // history added to the edges of a triangle with crossings
constexpr size_t kMaxExpansions = 3'000'000;
static const bool kTriVia = std::getenv("XR_TRIVIA") != nullptr;  // vias on demand inside triangles (experiment)
static const bool kSites = std::getenv("XR_SITES") != nullptr;    // pre-seeded via sites in the mesh (the old way)
// XR_EDGEVIA: vias placed on demand on mesh edges (TopoR's model, from its .fsb files: no via sites,
// a layer change wherever a path crosses an edge). The edge is split at the via, which becomes a
// vertex; its crossings move to the halves, the chords of both triangles are re-laid. Measured
// 2026-10-30: small boards at parity (tt 0, el4134 1, adg508f 0), dense ones far behind the site
// grid (MinVia 135 vs 2, Arcs 1482 vs 86 violations; with sites as well 25) — the negotiation does
// not converge while the mesh changes under it and the via count explodes (260 vs 214). Opt-in.
static const bool kEdgeVia = std::getenv("XR_EDGEVIA") != nullptr;
constexpr double kOffLayer = 10 * kUnit;      // each edge crossed on a layer the net is not assigned to
constexpr double kOffBus = 2 * kUnit;         // each edge crossed by a bus's net off the bus's layer
constexpr double kCleanUpVia = 4;            // in the clean-up a via costs so many times the setting
constexpr double kNarrowCost = 0.5 * kUnit;  // a crossing at the minimum width («подрезка»)

// rows x cols table indexed as grid[r, c]; the columns grow with the mesh (vias split triangles).
template <class T>
class Grid {
 public:
  Grid() = default;
  Grid(size_t rows, size_t cols) : rows_(rows, std::vector<T>(cols)) {}
  T& operator[](size_t r, size_t c) { return rows_[r][c]; }
  const T& operator[](size_t r, size_t c) const { return rows_[r][c]; }
  size_t rows() const { return rows_.size(); }
  size_t cols() const { return rows_.empty() ? 0 : rows_[0].size(); }
  void grow(size_t cols) {
    for (auto& r : rows_)
      if (r.size() < cols) r.resize(cols);
  }

 private:
  std::vector<std::vector<T>> rows_;
};

struct End {
  bool vertex = false;
  int local = 0;  // vertex or edge index inside the triangle
  int cid = -1;   // crossing id for edge ends
};

struct Chord {
  int wire = -1;
  int net = kNoNet;
  End a, b;
};

struct Crossing {
  int wire = -1;
  int edge = -1;
  double width = 0;  // the wire's width on this edge (nominal, or the minimum where that is all that fits)
  double f = -1;     // position along the edge where known by geometry (edges made by a via); else ordinal
  bool via = false;  // the wire ends here in a via (width = the via's diameter); its twin on the other layer has the same f
};

struct Wire {
  int net = kNoNet;
  int li = 0;
  int v0 = -1, v1 = -1;  // end vertices (pads, site vias), or
  int c0 = -1, c1 = -1;  // end crossings: a via on an edge (not in cids)
  bool complete() const { return (v0 >= 0 || c0 >= 0) && (v1 >= 0 || c1 >= 0); }
  std::vector<int> cids;
  std::vector<int> tris;
  Coord width = 0, widthMin = 0, clr = 0;
  bool alive = true;
};

struct EdgeUse {
  double sumW = 0;
  int n = 0;
  double maxC = 0;
};

// Everything that rip-up & reroute changes; copied for best-solution snapshots.
struct State {
  Grid<std::vector<int>> cross;    // [layer, edge] -> crossing ids, canonical order
  Grid<std::vector<Chord>> chords;  // [layer, triangle]
  Grid<EdgeUse> use;               // [layer, edge]
  std::vector<Crossing> crossings;
  std::vector<Wire> wires;
  std::vector<int> viaNet;                                  // per mesh vertex
  std::vector<std::vector<std::pair<int, int>>> failed;     // per job: (pad, nearest net pad)
};

struct NetJob {
  int net = kNoNet;
  std::vector<int> pads;  // the ends to join: the board's pads, and beyond their number the pieces (Router::pieces_)
  double estLen = 0;
};

// Copper kept on the board that comes to no pad (a locked track, a via): an end of its net like a pad. A wire begins or
// ends at the ends of its tracks and at its vias.
struct Piece {
  int net = kNoNet;
  std::vector<std::pair<int, LayerMask>> verts;  // the mesh's vertices there, and the layers its copper has at each
  std::vector<int> tracks, vias;                 // of the board
  Vec2 pos;
};

struct SNode {
  double g = 0;
  int parent = -1;
  int li = 0;
  bool atVertex = false;
  int tri = -1, le = -1, gap = 0;  // edge entry: entering `tri` through local edge `le` at canonical gap
  int edge = -1;                   // that edge's global id (a split may renumber the triangle's edges)
  int before = -1, after = -1;     // the crossings on either side of the gap: the gap index itself moves
                                   // when the path crosses the edge again earlier in the commit
  int vtx = -1;                    // vertex nodes
  int chordTri = -1;               // triangle holding the chord leading here (-1: start / layer change)
  bool via = false;                // layer change through a new via at vtx (or in viaTri)
  bool narrow = false;             // edge entry at the minimum width
  bool transit = false;            // via arrival on the old layer (not expanded)
  bool edgeVia = false;            // layer change at the crossing of `edge` the parent node made (the via sits there)
  int viaTri = -1;                 // a new via placed inside this triangle (at pt), on demand
  bool goal = false;
  Vec2 pt;                         // where the path is: the crossing's fixed place, a vertex, a via spot
  Vec2 cpt;                        // the same for the length cost: crossings spread evenly over the edge, as the realiser lays them
};

struct ObstInfo {
  const Shape* shape;
  double clr;
  int group;  // same group (pad) = same physical obstacle
};

class Router {
 public:
  Router(Board& b, const RouterOptions& o) : b_(b), o_(o) {}
  RouterResult run();

 private:
  Board& b_;
  const RouterOptions& o_;
  TopoMesh m_;
  LayerList layers_;
  int NL_ = 0;
  std::vector<Shape> padShape_, holeShape_, vshape_;
  // Narrow-ended SMD pads (the end narrower than width + 2 clearances): wires leave them straight
  // through the end on a stub (see the realiser), so the stub's room in front of each end is part of
  // the pad for everyone else. Outward end normals and the stub's reach beyond the copper.
  struct PadExit {
    std::inplace_vector<Vec2, 2> normals;
    double reach = 0;
  };
  std::vector<PadExit> padExit_;
  std::vector<char> cornerOk_;  // pad corners may carry a track end (corner radius >= width / 2)
  std::vector<std::pair<Vec2, Vec2>> interval_;  // free part of each edge (canonical direction)
  std::vector<std::vector<int>> vertEdges_;
  Grid<double> hist_;
  State s_;
  std::vector<NetJob> jobs_;
  std::vector<int> padCluster_;  // pads joined by the wires kept on the board (Connectivity clusters)
  std::vector<Piece> pieces_;    // to be joined by wires
  std::vector<Piece> toPour_;    // in an area of their net: the pour joins them
  std::flat_map<int, LayerMask> pieceLayers_;  // of the pieces' vertices
  void findPieces(const Connectivity& c);
  Piece* pieceOf(int end) { return end < int(b_.pads.size()) ? nullptr : &pieces_[size_t(end) - b_.pads.size()]; }
  const Piece* pieceOf(int end) const { return const_cast<Router*>(this)->pieceOf(end); }
  int clusterOf(int end) const { return end < int(padCluster_.size()) ? padCluster_[size_t(end)] : -1; }  // (a piece is one alone)
  Vec2 endPos(int end) const { return pieceOf(end) ? pieceOf(end)->pos : b_.pads[size_t(end)].pos.v(); }
  std::string endName(int end) const {
    if (const Piece* p = pieceOf(end)) return std::format("piece at ({:.3f}, {:.3f})", p->pos.x / 1e6, p->pos.y / 1e6);
    return std::format("{}-{}", b_.components[b_.pads[size_t(end)].component].ref, b_.pads[size_t(end)].number);
  }
  bool endInTree(int end) const { return pieceOf(end) ? r::any_of(pieceOf(end)->verts | v::keys, [&](int v) { return inTree(v); }) : inTree(m_.padVerts[size_t(end)][0]); }
  double presFac_ = 1;
  double viaCost_ = o_.viaCost;  // mm of wire; dearer in the clean-up
  bool hardCap_ = false;
  // Soft planarity (PathFinder for topology): crossing another net's chord is allowed at a cost in
  // early passes; the nets involved are ripped up and rerouted until the crossings disappear.
  bool softPlanar_ = false;
  double crossPenalty_ = 0;
  RouterResult res_;

  // The mesh grows as vias split triangles: every per-vertex/edge/triangle table follows, and a
  // snapshot of the routing state carries the mesh of its time.
  struct Full {
    State s;
    TopoMesh m;
    std::vector<Shape> vshape;
    std::vector<std::pair<Vec2, Vec2>> interval;
    std::vector<std::vector<int>> vertEdges;
    Grid<double> hist;
  };
  Full snapshot() const { return {s_, m_, vshape_, interval_, vertEdges_, hist_}; }
  void restore(Full f) {
    s_ = std::move(f.s);
    m_ = std::move(f.m);
    vshape_ = std::move(f.vshape);
    interval_ = std::move(f.interval);
    vertEdges_ = std::move(f.vertEdges);
    hist_ = std::move(f.hist);
    treeStamp_.resize(m_.verts.size(), 0);
  }
  void meshGrew();
  void computeInterval(int e);
  // A via placed on demand inside triangle t for the current net: where it fits (nullopt: nowhere).
  std::optional<Vec2> viaSpot(int t, double* penalty) const;
  mutable std::array<size_t, 7> viaStats_{};  // calls, blocked tri, vertex obstacles, copper, neighbour vias, keepout, chords
  // Other-net chords of t (layer li) the straight chord P-Q crosses; -1 if it shares an end vertex.
  int hitsGeom(int li, int t, Vec2 P, Vec2 Q, int qVertex = -1) const;
  Vec2 endPoint(int li, int t, const End& e) const;
  Vec2 crossingPoint(int li, int edge, int cid) const;  // geometric where the crossing was laid so, else ordinal
  // Splits t at p for a new via of the current net; existing chords are re-laid through the three
  // new triangles. Returns the vertex.
  int placeVia(int t, Vec2 p);
  // The via of the current net at fraction f of edge e: the edge is split there, the vertex becomes
  // the via, the crossings of the edge go to the half they lie on, the chords of both triangles are
  // re-laid through the four parts. Returns the vertex.
  int placeEdgeVia(int e, double f);
  void unsplitIfClean(int v);
  void unsplitEdgeIfClean(int v);
  void recomputeUse(int li, int e) {
    EdgeUse u;
    for (int cid : s_.cross[li, e]) {
      const Crossing& c = s_.crossings[cid];
      u.sumW += c.width;
      u.n += 1;
      u.maxC = std::max(u.maxC, double(s_.wires[c.wire].clr));
    }
    s_.use[li, e] = u;
  }
  // Lays the chord P-Q of `wire` through triangle t, which may have been split in this commit.
  void addChordWalk(int li, int wire, int t, const End& a, Vec2 P, const End& c, Vec2 Q, int* cidAfter,
                    std::vector<int>* partsOut = nullptr);
  bool checkState(const char* where) const;  // XR_CHECK: wires' triangles match their crossings
  std::flat_map<int, std::inplace_vector<int, 3>> splits_;  // old triangle -> its three parts (this commit)
  struct EdgeSplit {
    int eVW;    // the (W, v) half; the (U, v) half keeps the old index
    double fv;  // where along the old edge the via sits
  };
  std::flat_map<int, EdgeSplit> edgeSplits_;  // edges split by this commit's vias: later crossings of the path land on a half

  // Current search context.
  int net_ = kNoNet;
  double width_ = 0, clr_ = 0, viaR_ = 0, viaClr_ = 0;
  std::vector<double> widthL_, widthMinL_, clrL_;  // the net's width (nominal, minimum) and clearance per layer
  LayerMask assigned_ = 0;             // «Назначение цепей на слои» of the net (0: any layer)
  LayerId busLayer_ = -1;              // the layer of the net's bus (-1: in no bus)
  std::vector<LayerId> busLayerOf_;    // per net
  Coord viaDia_ = 0, viaDrill_ = 0;
  std::vector<int> treeStamp_;
  int stamp_ = 0;
  std::vector<Vec2> targets_;
  BBox targetBox_;
  int startPad_ = -1;
  bool relaxed_ = false;
  std::vector<std::vector<int>> fanVerts_;  // per pad: the vertices of the vias of its fanouts (useFanouts)

  bool cancelled() const { return o_.cancel && o_.cancel->load(); }
  Vec2 P(int v) const { return m_.verts[v].p; }

  void setup();
  void setNet(int net);
  std::optional<ObstInfo> obst(int v, int li, int net) const;
  double freeLength(int e, int li, int net, double& cu, bool& ou, double& cv, bool& ov) const;
  double crossCost(int e, int li, bool& blocked, bool* narrow = nullptr, double widthOverride = 0) const;
  // `path` leads to the node placing the via: the vias already on it count as obstacles too.
  double viaPenalty(int w, bool& blocked, const std::vector<SNode>& nodes, int from);
  double viaPenaltyWith(int w, bool& blocked, const std::inplace_vector<int, 16>& pathVias) const;

  double crossCoord(int li, int t, int le, int cid) const;
  double gapCoord(int li, int t, int le, int g) const;
  double endCoord(int li, int t, const End& e) const {
    return e.vertex ? double(e.local) : crossCoord(li, t, e.local, e.cid);
  }
  // Number of other-net chords of triangle t the chord s-e would cross; -1 = impossible (shared end).
  int chordCrossings(int li, int t, double s, double e) const;
  // What a search asks over and over while nothing changes under it: where the other nets' chords of a triangle begin
  // and end, and what an edge costs. Good for the search numbered `searchNo_`.
  struct Span {
    double a, b;
  };
  struct EdgeCost {
    double cost = 0;
    bool blocked = false, narrow = false;
  };
  int searchNo_ = 0;
  std::vector<int> leftOpen_;  // by job: the connections makeRoom found no room for
  bool making_ = false;  // the search is makeRoom's
  double greed_ = 1;  // of the search: over 1 it goes straighter for the target, and may miss the cheapest way
  mutable Grid<std::vector<Span>> spans_;
  mutable Grid<int> spansAt_, costsAt_;
  Grid<EdgeCost> costs_;
  std::vector<std::pair<int, EdgeCost>> viaCosts_;  // of a via at a vertex
  const std::vector<Span>& spansOf(int li, int t) const;
  bool chordOk(int li, int t, double s, double e) const { return relaxed_ || chordCrossings(li, t, s, e) == 0; }
  // Exit gap on local edge le with the fewest crossings (only crossing-free ones unless soft).
  std::optional<std::pair<int, int>> exitGap(int li, int t, int le, double s) const;
  int countCrossings(std::vector<char>* netsInvolved) const;
  Vec2 intervalPoint(int e, double f) const {
    auto [a, c] = interval_[e];
    return a + (c - a) * f;
  }
  // Positions along an edge are fractions of the whole edge (v0 -> v1); the free interval's ends
  // in those terms.
  std::pair<double, double> freeRange(int e) const {
    Vec2 o = P(m_.edges[e].v[0]), w = P(m_.edges[e].v[1]);
    double len2 = (w - o).len2();
    if (len2 <= 0) return {0.5, 0.5};
    auto [a, c] = interval_[e];
    return {(a - o).dot(w - o) / len2, (c - o).dot(w - o) / len2};
  }
  Vec2 edgePoint(int e, double f) const { return P(m_.edges[e].v[0]) + (P(m_.edges[e].v[1]) - P(m_.edges[e].v[0])) * f; }
  // Where a crossing put into gap g of an edge's list would lie: midway between its neighbours.
  // A neighbouring via has a fixed place and size: the gap starts beyond its radius and clearance
  // (a point inside the via's circle would put the sketch on the wrong side of it in the realiser).
  double gapFraction(int li, int e, int g) const {
    const auto& list = s_.cross[li, e];
    auto [fa, fc] = freeRange(e);
    double lo = g > 0 ? s_.crossings[list[size_t(g - 1)]].f : fa;
    double hi = g < int(list.size()) ? s_.crossings[list[size_t(g)]].f : fc;
    double L = (P(m_.edges[e].v[1]) - P(m_.edges[e].v[0])).len();
    if (L > 0) {
      double w = li < int(widthL_.size()) ? widthL_[li] : 0;
      auto room = [&](const Crossing& c) {
        return (c.width / 2 + std::max(double(s_.wires[c.wire].clr), li < int(clrL_.size()) ? clrL_[li] : 0.0) + w / 2 + kRealizeMargin) / L;
      };
      double lo2 = lo, hi2 = hi;
      if (g > 0 && s_.crossings[list[size_t(g - 1)]].via) lo2 = lo + room(s_.crossings[list[size_t(g - 1)]]);
      if (g < int(list.size()) && s_.crossings[list[size_t(g)]].via) hi2 = hi - room(s_.crossings[list[size_t(g)]]);
      if (lo2 <= hi2) return (lo2 + hi2) / 2;
    }
    return (lo + hi) / 2;
  }

  bool inTree(int v) const { return treeStamp_[v] == stamp_; }
  bool isTarget(int v, int li) const;
  bool isJunction(int v, int li) const;
  bool isViaSite(int v) const;
  // The radius a free site stands for (reserved fanout sites counted as their via from the start was
  // tried: too pessimistic, the sites of neighbouring fine-pitch pads exclude each other anyway).
  double siteRadius(int) const { return 0.0; }
  void addPadToTree(int pad);
  void addVertexToTree(int v);
  double heuristic(Vec2 p) const;

  std::optional<std::vector<SNode>> search(int pad);
  void commit(const std::vector<SNode>& path, std::vector<int>& joinedPads);
  int insertCrossing(int li, int e, int gap, int wire, bool narrow, double f = -1, bool via = false);
  // Where a via of the current net sits on edge e: inside the free interval at its radius plus the
  // clearance from the end obstacles and from the neighbouring crossings on both layers (gap g on
  // layer li; the gap on the other layer follows from the point). Balanced between the bounds; when
  // nothing fits, the middle of the overlap (a violation the DRC will report).
  double viaFraction(int li, int lj, int e, int g, bool* fits = nullptr) const {
    Vec2 o = P(m_.edges[e].v[0]), w = P(m_.edges[e].v[1]);
    double L = (w - o).len();
    if (L <= 0) return 0.5;
    auto [a, c] = interval_[e];
    double sa = (a - o).dot(w - o) / L, sc = (c - o).dot(w - o) / L;
    double cu, cv;
    bool ou, ov;
    freeLength(e, li, net_, cu, ou, cv, ov);
    double lo = sa + viaR_ + (ou ? std::max(cu, viaClr_) : 0) + kRealizeMargin;
    double hi = sc - viaR_ - (ov ? std::max(cv, viaClr_) : 0) - kRealizeMargin;
    auto bound = [&](int layer, int gap) {
      const auto& list = s_.cross[layer, e];
      if (gap > 0) {
        const Crossing& b = s_.crossings[list[size_t(gap - 1)]];
        lo = std::max(lo, b.f * L + b.width / 2 + std::max(double(s_.wires[b.wire].clr), viaClr_) + viaR_ + kRealizeMargin);
      }
      if (gap < int(list.size())) {
        const Crossing& n = s_.crossings[list[size_t(gap)]];
        hi = std::min(hi, n.f * L - n.width / 2 - std::max(double(s_.wires[n.wire].clr), viaClr_) - viaR_ - kRealizeMargin);
      }
    };
    bound(li, g);
    double mid = (lo + hi) / 2;
    bound(lj, gapByFraction(lj, e, mid / L));
    if (fits) *fits = lo <= hi;
    return std::clamp((lo + hi) / 2 / L, 0.0, 1.0);
  }
  // A via of the current net at p (on edge e between triangles t and t2) keeps its clearance from
  // the copper of other nets that is no end of the edge: pads, fixed vias and kept wires by the
  // index, via keepouts, and the vias of other nets on the edges of the two triangles.
  // What splitting edge e at p costs the other nets' chords of the two triangles: those passing
  // between the via and the opposite vertex X will cross the new edge (X, via), which must hold
  // them. Overflow is a price in the negotiating passes and a refusal in the hard-capped one.
  double edgeViaPenalty(int t, int t2, int e, Vec2 p, bool& blocked) const {
    double pen = 0;
    Shape via = Shape::circle(p, viaR_);
    for (int tr : {t, t2}) {
      if (tr < 0) continue;
      int X = -1;
      for (int u : m_.tris[tr].v)
        if (u != m_.edges[e].v[0] && u != m_.edges[e].v[1]) X = u;
      if (X < 0) continue;
      Vec2 V = P(X);
      for (int li = 0; li < NL_; ++li) {
        auto o = obst(X, li, net_);
        double free = o ? o->shape->distance(via) : (V - p).len() - viaR_;
        double sumW = 0, maxC = 0;
        int n = 0;
        for (const Chord& ch : s_.chords[li, tr]) {
          if (ch.net == net_) continue;
          Vec2 a = endPoint(li, tr, ch.a), c = endPoint(li, tr, ch.b);
          if (segmentsIntersect(a, c, V, p)) {
            const Wire& w = s_.wires[ch.wire];
            sumW += double(w.width);
            maxC = std::max(maxC, double(w.clr));
            ++n;
          }
        }
        if (n == 0) continue;
        double need = sumW + (n - 1) * maxC + std::max(viaClr_, maxC) + (o ? std::max(o->clr, maxC) : 0) + n * kRealizeMargin;
        if (need - free > 1) {
          if (hardCap_) { blocked = true; return 0; }
          pen += presFac_ * kUnit * (1 + (need - free) / (sumW / n + maxC));
        }
      }
    }
    return pen;
  }
  bool viaFitsAt(Vec2 p, int t, int t2, int e = -1) const {
    // A chord of another net running along the edge itself (vertex to vertex) is a wire on it.
    if (e >= 0)
      for (int tr : {t, t2})
        for (int li = 0; li < NL_; ++li)
          for (const Chord& ch : s_.chords[li, tr]) {
            if (ch.net == net_ || !ch.a.vertex || !ch.b.vertex) continue;
            int va = m_.tris[tr].v[ch.a.local], vb = m_.tris[tr].v[ch.b.local];
            if ((va == m_.edges[e].v[0] && vb == m_.edges[e].v[1]) || (va == m_.edges[e].v[1] && vb == m_.edges[e].v[0])) return false;
          }
    bool ok = true;
    BBox q;
    q.add(p);
    LayerMask cu = b_.allCopperMask();
    double maxClr = double(b_.maxClearance());
    copperIdx_.query(q.inflated(viaR_ + maxClr + 2 * kNmPerMm), cu, [&](ItemRef r) {
      if (!ok || r.type == ItemType::Zone) return;
      int on = itemNet(b_, r);
      if (on == net_ && net_ != kNoNet) return;
      double clr = std::max(viaClr_, requiredClearance(b_, net_, on, cu));
      for (auto& s : itemShapes(b_, r))
        if (s.distance(p) < viaR_ + clr) ok = false;
    });
    if (!ok) return false;
    for (const Keepout& k : b_.keepouts)
      if (k.role == Keepout::Role::Route && k.vias)
        for (const Shape& s : k.shapes())
          if (s.distance(p) < viaR_) return false;
    // Vias of other nets around: the vertices of the two triangles and of the ring of triangles
    // about them (a via is a mesh vertex).
    for (int tr : {t, t2}) {
      if (tr < 0) continue;
      for (int u : m_.tris[tr].v)
        for (int tt : m_.verts[u].tris)
          for (int x : m_.tris[tt].v) {
            int vn = s_.viaNet[x];
            if (vn < 0 || vn == net_) continue;
            double rx = vshape_[x].r;
            if ((P(x) - p).len() < viaR_ + rx + std::max(viaClr_, double(b_.clearance(vn, layers_[0])))) return false;
          }
    }
    return true;
  }
  int gapByFraction(int li, int e, double f) const {  // the gap of an edge's list a crossing at f falls into
    const auto& list = s_.cross[li, e];
    int g = 0;
    while (g < int(list.size()) && s_.crossings[list[size_t(g)]].f < f) ++g;
    return g;
  }
  SpatialIndex copperIdx_;  // pads, fixed vias and kept wires, for placing vias
  void removeWire(int w);
  void ripup(int job);
  void removeVia(int v);
  void makeRoom(bool afresh);
  struct Parts {
    std::vector<int> of;                   // per end of the job: its part
    std::vector<std::vector<int>> vias;    // per part: the vertices of its vias
    int count = 0;
  };
  Parts partsOf(int job) const;            // what the wires laid and the copper kept join
  void dropLoose(int net);                 // wires and vias that lead nowhere since a wire was taken out
  // Joins the parts of the net, what is laid stays; `lay` false: only tells which are apart.
  void completeJob(int job, bool lay = true);
  std::vector<int> startEnds_, startVias_;  // the search begins at these too
  void routeJob(int job);

  bool edgeOverflow(int li, int e) const;
  std::vector<int> blockersOf(int job) const;
  int countOverflow() const;
  // Realises the topology into tracks/vias appended to the board; returns wire index per new track.
  std::vector<int> realizeAll();
  // The places a wire's sketch passes: its ends and its crossings.
  std::vector<Vec2> sketchPoints(const Wire& w) const;
  // Hands the progress to RouterOptions::sketch: the topology laid (`realised` false: no sooner than the interval
  // after the last), or the board's tracks as they are.
  void showSketch(const std::string& stage, bool realised);
  std::chrono::steady_clock::time_point lastSketch_{};
  // Geometric check of the realised tracks; returns the wires involved and the spots.
  struct Conflict {
    Vec2 pos;
    int wireA, wireB;  // wire indices into the last realisation (-1 = static obstacle)
  };
  std::vector<Conflict> checkRealized(size_t firstTrack, const std::vector<int>& trackWire) const;
  int penalizeAround(int wire, Vec2 pos, double radius);
  void settleGeometry();
  void finishOnModel();
  void cleanUp(double viaWorth);
  std::vector<int> realizedWires_;  // s_.wires index of each RealWire passed to realize()
};

void Router::setup() {
  for (LayerId l : b_.copperLayers()) {
    if (b_.layers[l].plane) continue;  // plane layers carry their net as a pour, not tracks
    int idx = b_.layers[l].copperIndex;
    if (o_.copperIndices.empty() || r::contains(o_.copperIndices, idx)) layers_.push_back(l);
  }
  NL_ = int(layers_.size());

  MeshOptions mo;
  mo.viaPitch = o_.viaPitch;
  for (auto& nc : b_.netClasses) {
    mo.viaDiameter = std::max(mo.viaDiameter, double(nc.viaDiameter));
    mo.clearance = std::max(mo.clearance, double(nc.clearance));
  }
  // Via candidates are pre-seeded in the mesh (a staggered grid of sites). XR_TRIVIA instead places
  // vias on demand inside triangles, splitting them: topologically sound, but the realiser lays the
  // wires worse on the sparser mesh (MinVia 205 vs 5 violations), so it stays an experiment.
  mo.viaSites = o_.useVias && NL_ > 1 && !kTriVia && (!kEdgeVia || kSites);
  m_.build(b_, mo);

  padShape_.resize(b_.pads.size());
  holeShape_.resize(b_.pads.size());
  cornerOk_.resize(b_.pads.size());
  for (auto [i, p] : v::enumerate(b_.pads)) {
    padShape_[i] = (!p.copper && p.drill > 0) ? p.holeShape() : p.shapeGeom();
    holeShape_[i] = p.holeShape();
    // TopoR rule: tracks attach to the pad anchor; corners only when they are rounded enough for the
    // narrowest wire the net may use (fine-pitch pads are left from their ends, narrowed).
    Coord narrowest = b_.classOf(p.net).trackWidth;
    for (LayerId l : b_.copperLayers()) narrowest = std::min(narrowest, b_.minTrackWidth(p.net, l));
    cornerOk_[i] = padShape_[i].r >= narrowest / 2.0;
  }
  padExit_.assign(b_.pads.size(), {});
  for (auto [i, p] : v::enumerate(b_.pads)) {
    if (p.drill > 0 || p.net == kNoNet) continue;
    const Shape& s = padShape_[i];
    const NetClass& nc = b_.classOf(p.net);
    double envelope = double(nc.trackWidth) + 2.0 * double(nc.clearance);
    PadExit& ex = padExit_[i];
    ex.reach = double(nc.clearance) + double(nc.trackWidth) / 2.0 + kRealizeMargin;
    if (s.kind == Shape::Kind::Segment && (s.b - s.a).len2() > 1 && 2 * s.r < envelope) {
      Vec2 d = (s.b - s.a).normalized();
      ex.normals.push_back(d * -1.0);
      ex.normals.push_back(d);
    } else if (s.kind == Shape::Kind::Polygon && s.poly.size() == 4) {
      double l0 = (s.poly[1] - s.poly[0]).len(), l1 = (s.poly[2] - s.poly[1]).len();
      double shortSide = std::min(l0, l1) + 2 * s.r;
      if (std::abs(l0 - l1) >= 1000 && shortSide < envelope) {
        int k0 = l0 < l1 ? 0 : 1;
        for (int k : {k0, k0 + 2}) {
          Vec2 a = s.poly[size_t(k)], c = s.poly[size_t((k + 1) % 4)];
          Vec2 n = (c - a).perp().normalized();
          if (n.dot((a + c) * 0.5 - s.center()) < 0) n = n * -1.0;
          ex.normals.push_back(n);
        }
      }
    }
  }
  vshape_.resize(m_.verts.size());
  for (auto [i, v] : v::enumerate(m_.verts)) {
    if (v.kind == VKind::FixedVia) vshape_[i] = Shape::circle(v.p, b_.vias[v.fixedVia].diameter / 2.0);
    else if (v.kind == VKind::Track) vshape_[i] = Shape::circle(v.p, b_.tracks[v.track].width / 2.0);
    else vshape_[i] = Shape::circle(v.p, siteRadius(int(i)));
  }

  // Free interval of every edge: the part not covered by pad copper.
  interval_.resize(m_.edges.size());
  vertEdges_.assign(m_.verts.size(), {});
  for (auto [e, me] : v::enumerate(m_.edges)) {
    computeInterval(int(e));
    vertEdges_[me.v[0]].push_back(int(e));
    vertEdges_[me.v[1]].push_back(int(e));
  }

  s_.cross = Grid<std::vector<int>>(NL_, m_.edges.size());
  s_.chords = Grid<std::vector<Chord>>(NL_, m_.tris.size());
  s_.use = Grid<EdgeUse>(NL_, m_.edges.size());
  s_.viaNet.assign(m_.verts.size(), -1);
  hist_ = Grid<double>(NL_, m_.edges.size());
  treeStamp_.assign(m_.verts.size(), 0);

  const Connectivity conn = Connectivity::compute(b_);
  padCluster_ = conn.padCluster;
  findPieces(conn);

  // Net jobs: every net with at least two ends: routable pads and loose pieces.
  std::flat_map<int, std::vector<int>> netPads;
  for (auto [i, p] : v::enumerate(b_.pads)) {
    if (p.net == kNoNet || m_.padVerts[i].empty()) continue;
    if (!r::any_of(layers_, [&](LayerId l) { return p.onLayer(l); })) continue;
    netPads[p.net].push_back(int(i));
  }
  for (auto [i, p] : v::enumerate(pieces_)) netPads[p.net].push_back(int(b_.pads.size() + size_t(i)));
  for (auto&& [net, pads] : netPads) {
    if (pads.size() < 2) continue;
    if (!o_.nets.empty() && !r::contains(o_.nets, b_.nets[net].name)) continue;
    if (b_.nets[size_t(net)].flexFixed || !b_.nets[size_t(net)].route) continue;  // not to be routed
    NetJob j;
    j.net = net;
    j.pads = pads;
    // Estimated length: Prim MST over pad centres.
    std::vector<double> best(pads.size(), std::numeric_limits<double>::max());
    std::vector<char> in(pads.size(), 0);
    best[0] = 0;
    for (size_t it = 0; it < pads.size(); ++it) {
      size_t k = 0;
      double bd = std::numeric_limits<double>::max();
      for (size_t q = 0; q < pads.size(); ++q)
        if (!in[q] && best[q] < bd) { bd = best[q]; k = q; }
      in[k] = 1;
      j.estLen += bd;
      for (size_t q = 0; q < pads.size(); ++q)
        if (!in[q])
          best[q] = std::min(best[q], (endPos(pads[k]) - endPos(pads[q])).len());
    }
    jobs_.push_back(std::move(j));
  }
  r::sort(jobs_, {}, &NetJob::estLen);
  // The buses first, each on its layer (see Buses.h); the rest after them, the shorter first. Measured
  // 2026-11-08 (via cost 2.8-3.3 mm, six runs each, medians): a bus between connectors crossed by 32 nets 157 -> 67
  // vias, 3852 -> 3601 mm, 15 -> 8 s; but on the dense boards the bus laid first walls the others off (Arcs_master:
  // nine buses, 29 -> 100 places of violations, 136 -> 185 vias; through-hole buses alone, or of 8 nets and more,
  // 73-123; the order alone 79, the layer alone 178; MinVia_master one bus, about even). So a choice: the
  // «Автотрассировка» window searches variants with the buses and without.
  busLayerOf_.assign(b_.nets.size(), -1);
  if (o_.buses && NL_ > 1) {
    std::vector<int> nets;
    for (auto& j : jobs_) nets.push_back(j.net);
    for (const Bus& bus : findBuses(b_, {layers_.begin(), layers_.end()}, nets)) {
      for (int n : bus.nets) busLayerOf_[size_t(n)] = bus.layer;
      res_.log.push_back(std::format("bus of {} nets ({}...) on {}, crossed by {} nets, {}", bus.nets.size(), b_.nets[size_t(bus.nets.front())].name,
                                     bus.layer >= 0 ? b_.layers[bus.layer].name : std::string("no one layer"), bus.crossedBy,
                                     bus.through ? "through-hole" : "planar pads"));
    }
    r::stable_partition(jobs_, [&](const NetJob& j) { return busLayerOf_[size_t(j.net)] >= 0; });
  }
  s_.failed.assign(jobs_.size(), {});
  // The vias of the pads' fanouts: vertices of the mesh a wire of the pad may begin and end on.
  fanVerts_.assign(b_.pads.size(), {});
  if (o_.useFanouts && !b_.vias.empty()) {
    std::vector<int> vertOf(b_.vias.size(), -1);
    for (int v = 0; v < int(m_.verts.size()); ++v)
      if (m_.verts[size_t(v)].kind == VKind::FixedVia && m_.verts[size_t(v)].fixedVia >= 0 && m_.verts[size_t(v)].fixedVia < int(vertOf.size()))
        vertOf[size_t(m_.verts[size_t(v)].fixedVia)] = v;
    for (const FanoutRef& f : findFanouts(b_))
      if (vertOf[size_t(f.via)] >= 0) fanVerts_[size_t(f.pad)].push_back(vertOf[size_t(f.via)]);
  }
  copperIdx_.build(b_);
  for (auto& j : jobs_) res_.connections += int(j.pads.size()) - 1;
}

// The kept copper that comes to no pad, by the clusters of what touches.
void Router::findPieces(const Connectivity& c) {
  std::flat_set<int> withPad(c.padCluster.begin(), c.padCluster.end());
  std::flat_map<int, Piece> found;  // by cluster
  for (auto [i, t] : v::enumerate(b_.tracks))
    if (int cl = c.trackCluster[size_t(i)]; cl >= 0 && !withPad.contains(cl)) {
      found[cl].net = t.net;
      found[cl].tracks.push_back(int(i));
    }
  for (auto [i, via] : v::enumerate(b_.vias))
    if (int cl = c.viaCluster[size_t(i)]; cl >= 0 && !withPad.contains(cl)) {
      found[cl].net = via.net;
      found[cl].vias.push_back(int(i));
    }
  if (found.empty()) return;
  // Of points that coincide the mesh has one vertex, whichever came first.
  std::map<std::pair<double, double>, int> vertAt;
  for (auto [i, v] : v::enumerate(m_.verts))
    if (!v.tris.empty()) vertAt.try_emplace({v.p.x, v.p.y}, int(i));
  for (Piece& p : found | v::values) {
    std::map<std::pair<double, double>, LayerMask> at;
    for (int i : p.tracks)
      for (Point e : {b_.tracks[size_t(i)].a, b_.tracks[size_t(i)].b}) at[{e.v().x, e.v().y}] |= LayerMask(1) << b_.tracks[size_t(i)].layer;
    for (int i : p.vias) {
      const Vec2 e = b_.vias[size_t(i)].pos.v();
      for (LayerId l : b_.copperLayers())
        if (b_.vias[size_t(i)].onLayer(l)) at[{e.x, e.y}] |= LayerMask(1) << l;
    }
    p.pos = {at.begin()->first.first, at.begin()->first.second};
    const bool poured = r::any_of(b_.zones, [&](const Zone& z) {
      return z.net == p.net && !z.alwaysCopper() &&
             r::any_of(at, [&](const auto& x) { return ((x.second >> z.layer) & 1) && pointInPolygon({x.first.first, x.first.second}, z.outline); });
    });
    for (auto [pt, layers] : at)
      if (auto it = vertAt.find(pt); it != vertAt.end()) {
        p.verts.push_back({it->second, layers});
        if (!poured) pieceLayers_[it->second] |= layers;
      }
    (poured ? toPour_ : pieces_).push_back(std::move(p));
  }
}

void Router::setNet(int net) {
  net_ = net;
  const NetClass& nc = b_.classOf(net);
  width_ = double(nc.trackWidth);
  clr_ = double(nc.clearance);
  widthL_.assign(NL_, 0);
  widthMinL_.assign(NL_, 0);
  clrL_.assign(NL_, 0);
  for (int li = 0; li < NL_; ++li) {
    widthL_[li] = double(b_.trackWidth(net, layers_[li]));
    widthMinL_[li] = std::min(widthL_[li], double(b_.minTrackWidth(net, layers_[li])));
    // The capacity of an edge does not know its neighbours' nets exactly: the most this net may have to
    // keep (the realiser lays the pair's own rule).
    clrL_[li] = double(b_.clearanceUpper(net, layers_[li]));
  }
  assigned_ = b_.assignedLayers(net);
  busLayer_ = busLayerOf_[size_t(net)];
  viaDia_ = nc.viaDiameter;
  viaDrill_ = nc.viaDrill;
  viaR_ = nc.viaDiameter / 2.0;
  viaClr_ = clr_;
}

std::optional<ObstInfo> Router::obst(int v, int li, int net) const {
  const MVertex& mv = m_.verts[v];
  // The obstacle's clearance to the routed net: the pair's rule when the board has such rules.
  auto clr = [&](int obstNet) {
    if (Coord c = pairClearance(b_.pairRules, net, obstNet, layers_[li]); c > 0) return double(c);
    return double(b_.clearance(obstNet, layers_[li]));
  };
  switch (mv.kind) {
    case VKind::PadCenter:
    case VKind::PadCorner: {
      const Pad& p = b_.pads[mv.pad];
      if (net != kNoNet && p.net == net) return std::nullopt;
      if (!p.onLayer(layers_[li]) && p.copper) {  // the pad left out on this layer: its hole is there
        if (p.drill <= 0 || mv.kind != VKind::PadCenter) return std::nullopt;
        return ObstInfo{&holeShape_[mv.pad], clr(p.net), mv.pad};
      }
      return ObstInfo{&padShape_[mv.pad], clr(p.net), mv.pad};
    }
    case VKind::ViaSite: {
      int vn = s_.viaNet[v];
      if (vn < 0 || vn == net) return std::nullopt;
      return ObstInfo{&vshape_[v], clr(vn), -2 - v};
    }
    case VKind::FixedVia: {
      const Via& bv = b_.vias[mv.fixedVia];
      if ((net != kNoNet && bv.net == net) || !bv.onLayer(layers_[li])) return std::nullopt;
      return ObstInfo{&vshape_[v], clr(bv.net), -2 - v};
    }
    case VKind::Outline: return ObstInfo{&vshape_[v], double(b_.edgeClearance), -1};
    case VKind::Keepout: {
      // Wires keep off the keepout itself (no clearance), on its layers only.
      const Keepout& k = b_.keepouts[mv.keepout];
      if (!k.onLayer(layers_[li])) return std::nullopt;
      return ObstInfo{&vshape_[v], 0.0, -1};
    }
    case VKind::Track: {
      const Track& t = b_.tracks[mv.track];
      if (t.layer != layers_[li] || (net != kNoNet && t.net == net)) return std::nullopt;
      return ObstInfo{&vshape_[v], clr(t.net), -2 - v};
    }
  }
  return std::nullopt;
}

double Router::freeLength(int e, int li, int net, double& cu, bool& ou, double& cv, bool& ov) const {
  int u = m_.edges[e].v[0], v = m_.edges[e].v[1];
  auto a = obst(u, li, net), c = obst(v, li, net);
  ou = a.has_value();
  ov = c.has_value();
  cu = a ? a->clr : 0;
  cv = c ? c->clr : 0;
  if (a && c) {
    if (a->group >= 0 && a->group == c->group) return 0;
    return a->shape->distance(*c->shape);
  }
  if (a) return a->shape->distance(P(v));
  if (c) return c->shape->distance(P(u));
  return (P(u) - P(v)).len();
}

double Router::crossCost(int e, int li, bool& blocked, bool* narrow, double widthOverride) const {
  if (narrow) *narrow = false;
  // Edges between two vertices of the wire's own pad lie inside its copper: never a constraint.
  const MVertex& vu = m_.verts[m_.edges[e].v[0]];
  const MVertex& vv = m_.verts[m_.edges[e].v[1]];
  int pu = vu.pad, pv = vv.pad;
  if (pu >= 0 && pu == pv && b_.pads[pu].net == net_ && b_.pads[pu].onLayer(layers_[li])) return 0;
  // Between a pad and its fanout site only the pad's own net passes (the stub to the via lies there).
  if ((vu.sitePad >= 0 && vu.sitePad == pv) || (vv.sitePad >= 0 && vv.sitePad == pu)) {
    if ((vu.sitePad >= 0 ? vu.onlyNet : vv.onlyNet) == net_) return 0;
    blocked = true;
    return 0;
  }
  if ((m_.edges[e].blocked >> layers_[li]) & 1) {  // a keepout boundary or a kept wire
    if (m_.edges[e].net != kNoNet && m_.edges[e].net == net_) return 0;  // crossing its own wire: a junction
    blocked = true;
    return 0;
  }
  double cu, cv;
  bool ou, ov;
  double free = freeLength(e, li, net_, cu, ou, cv, ov);
  const EdgeUse& u = s_.use[li, e];
  double wl = widthOverride > 0 ? widthOverride : widthL_[li];
  const double cl = clrL_[li];
  double cc = std::max(u.maxC, cl);
  double ends = (ou ? std::max(cu, cl) : 0) + (ov ? std::max(cv, cl) : 0);
  double cost = hist_[li, e] * kUnit;
  if (widthOverride > 0 && !relaxed_ && wl + ends > free + 1) {  // a via cannot be narrowed
    blocked = true;
    return 0;
  }
  // Where the nominal width does not fit, the minimum may (TopoR narrows the wire there).
  if (widthOverride <= 0 && !relaxed_ && wl + ends > free + 1) {
    if (widthMinL_[li] + ends > free + 1) {
      blocked = true;
      return 0;
    }
    wl = widthMinL_[li];
    cost += kNarrowCost;
    if (narrow) *narrow = true;
  }
  double need = u.sumW + wl + u.n * cc + ends + (u.n + 1) * kRealizeMargin;
  double over = need - free;
  // Other layers than the assigned ones only for short stretches (an SMD pad to its via).
  if (assigned_ && !((assigned_ >> layers_[li]) & 1)) cost += kOffLayer;
  if (busLayer_ >= 0 && layers_[li] != busLayer_) cost += kOffBus;
  if (over > 1 && !relaxed_) {
    if (hardCap_) {
      blocked = true;
      return 0;
    }
    if (making_) {  // room is made by taking other nets' wires out: is there enough without them?
      double mine = wl;
      int n = 1;
      for (int cid : s_.cross[li, e])
        if (const Crossing& c = s_.crossings[size_t(cid)]; s_.wires[size_t(c.wire)].net == net_) mine += c.width, ++n;
      if (mine + (n - 1) * cl + ends + n * kRealizeMargin > free + 1) {
        blocked = true;
        return 0;
      }
    }
    cost += presFac_ * kUnit * (1 + over / (wl + cl));
  }
  return cost;
}

double Router::viaPenalty(int w, bool& blocked, const std::vector<SNode>& nodes, int from) {
  // Vias this very path has placed (not committed yet): a wire between two of them is squeezed as well.
  std::inplace_vector<int, 16> pathVias;
  for (int i = from; i >= 0 && pathVias.size() < pathVias.capacity(); i = nodes[i].parent)
    if (nodes[i].via && nodes[i].vtx != w) pathVias.push_back(nodes[i].vtx);
  if (!pathVias.empty() && r::any_of(vertEdges_[size_t(w)], [&](int e) { return r::contains(pathVias, m_.edges[size_t(e)].v[0] == w ? m_.edges[size_t(e)].v[1] : m_.edges[size_t(e)].v[0]); }))
    return viaPenaltyWith(w, blocked, pathVias);
  // The path's own vias are none of the neighbours: the same whichever way the search came.
  auto& [at, known] = viaCosts_[size_t(w)];
  if (std::exchange(at, searchNo_) != searchNo_) {
    known = {};
    known.cost = viaPenaltyWith(w, known.blocked, {});
  }
  blocked = known.blocked;
  return known.cost;
}

double Router::viaPenaltyWith(int w, bool& blocked, const std::inplace_vector<int, 16>& pathVias) const {
  double cost = 0;
  // The via itself must keep its clearance from the vias and pads at the other ends of its edges
  // (fanout sites of neighbouring pads lie closer than a via pitch).
  {
    Shape via = Shape::circle(P(w), viaR_);
    for (int e : vertEdges_[w]) {
      int other = m_.edges[e].v[0] == w ? m_.edges[e].v[1] : m_.edges[e].v[0];
      const MVertex& mo = m_.verts[other];
      if (mo.kind != VKind::ViaSite && mo.kind != VKind::FixedVia) continue;
      auto o = obst(other, 0, net_);
      if (o && o->shape->distance(via) < std::max(viaClr_, o->clr)) {
        blocked = true;
        return 0;
      }
    }
  }
  for (int li = 0; li < NL_; ++li)
    for (int e : vertEdges_[w]) {
      // Wires of other nets crossing the edge: the net's own need no clearance from its via.
      EdgeUse u;
      for (int cid : s_.cross[li, e]) {
        const Crossing& c = s_.crossings[cid];
        if (s_.wires[c.wire].net == net_) continue;
        u.sumW += c.width;
        u.n += 1;
        u.maxC = std::max(u.maxC, double(s_.wires[c.wire].clr));
      }
      if (u.n == 0) continue;
      int other = m_.edges[e].v[0] == w ? m_.edges[e].v[1] : m_.edges[e].v[0];
      auto o = obst(other, li, kNoNet);
      Shape via = Shape::circle(P(w), viaR_);
      Shape otherVia = Shape::circle(P(other), viaR_);
      const bool pathVia = r::contains(pathVias, other);
      if (pathVia && !o) o = ObstInfo{&otherVia, viaClr_, -2 - other};
      double free = o ? o->shape->distance(via) : via.distance(P(other));
      double need = u.sumW + (u.n - 1) * u.maxC + std::max(viaClr_, u.maxC) + (o ? std::max(o->clr, u.maxC) : 0) +
                    u.n * kRealizeMargin;
      // Wires already crossing the edges at the site cannot be pushed aside by a via: hard block,
      // except in soft passes where the conflict is negotiated like any other overflow.
      if (need - free > 1) {
        if (!softPlanar_) {
          blocked = true;
          return 0;
        }
        cost += presFac_ * kUnit * (1 + (need - free) / (u.sumW / u.n + u.maxC));
      }
    }
  return cost;
}

void Router::computeInterval(int e) {
  const MEdge& me = m_.edges[e];
  Vec2 a = P(me.v[0]), c = P(me.v[1]);
  double len = (c - a).len();
  Vec2 d = len > 0 ? (c - a) / len : Vec2{};
  auto exitOf = [&](int v, Vec2 from, Vec2 dir) {
    int pad = m_.verts[v].pad;
    // A via vertex's radius (edge vias sit right next to pads: a crossing's ordinal place must not fall
    // inside them). The site grid keeps the old ordinal positions: measured better with them.
    if (pad < 0) return kEdgeVia && v < int(vshape_.size()) ? vshape_[v].r : 0.0;
    double x = padShape_[pad].rayExit(from, dir);
    // The stub in front of a narrow end reaches further along edges that leave the end forward
    // (XR_STUBREACH, experiment: consistent with the realiser's stubs, but it costs the QFP escape
    // capacity on Arcs, 86 → 185 violations).
    static const bool kStubReach = std::getenv("XR_STUBREACH") != nullptr;
    if (!kStubReach) return x;
    for (Vec2 n : padExit_[pad].normals)
      if (double dot = dir.dot(n); dot > 0) x = std::max(x, padShape_[pad].rayExit(from, dir) + padExit_[pad].reach * dot);
    return x;
  };
  double ea = exitOf(me.v[0], a, d), ec = exitOf(me.v[1], c, -d);
  if (ea + ec >= len) {
    double f = (ea + ec) > 0 ? ea / (ea + ec) : 0.5;
    interval_[e] = {a + (c - a) * f, a + (c - a) * f};
  } else {
    interval_[e] = {a + d * ea, c - d * ec};
  }
}

void Router::meshGrew() {
  size_t nv = m_.verts.size(), ne = m_.edges.size(), nt = m_.tris.size();
  for (size_t v = vshape_.size(); v < nv; ++v) vshape_.push_back(Shape::circle(P(int(v)), 0));
  vertEdges_.resize(nv);
  size_t e0 = interval_.size();
  interval_.resize(ne);
  for (size_t e = e0; e < ne; ++e) {
    computeInterval(int(e));
    vertEdges_[m_.edges[e].v[0]].push_back(int(e));
    vertEdges_[m_.edges[e].v[1]].push_back(int(e));
  }
  s_.viaNet.resize(nv, -1);
  treeStamp_.resize(nv, 0);
  hist_.grow(ne);
  s_.cross.grow(ne);
  s_.use.grow(ne);
  s_.chords.grow(nt);
}

Vec2 Router::endPoint(int li, int t, const End& e) const {
  if (e.vertex) return P(m_.tris[t].v[e.local]);
  return crossingPoint(li, m_.tris[t].e[e.local], e.cid);
}

Vec2 Router::crossingPoint(int, int edge, int cid) const { return edgePoint(edge, s_.crossings[cid].f); }

int Router::hitsGeom(int li, int t, Vec2 P0, Vec2 Q, int qVertex) const {
  int n = 0;
  for (const Chord& ch : s_.chords[li, t]) {
    if (ch.net == net_) continue;
    if (qVertex >= 0 && ((ch.a.vertex && ch.a.local == qVertex) || (ch.b.vertex && ch.b.local == qVertex))) return -1;
    Vec2 a = endPoint(li, t, ch.a), c = endPoint(li, t, ch.b);
    double o1 = orient(P0, Q, a), o2 = orient(P0, Q, c), o3 = orient(a, c, P0), o4 = orient(a, c, Q);
    // Proper crossings, and an end of P-Q lying on the chord (a chord along an edge, met by one that
    // starts on that edge): topologically a crossing as well.
    auto on = [&](Vec2 x) {
      double len2 = (c - a).len2();
      double tt = len2 > 0 ? (x - a).dot(c - a) / len2 : 0;
      return tt > 1e-6 && tt < 1 - 1e-6;
    };
    bool crosses = (o1 * o2 < 0 && o3 * o4 < 0) || (std::abs(o3) < 1e-6 * (c - a).len2() && on(P0)) ||
                   (std::abs(o4) < 1e-6 * (c - a).len2() && on(Q));
    if (crosses) {
      if (!softPlanar_) return 1;
      ++n;
    }
  }
  return n;
}

std::optional<Vec2> Router::viaSpot(int t, double* penalty) const {
  const MTri& T = m_.tris[t];
  ++viaStats_[0];
  if (!T.inside || T.blocked) { ++viaStats_[1]; return std::nullopt; }
  Vec2 A = P(T.v[0]), B = P(T.v[1]), C = P(T.v[2]);
  double la = (C - B).len(), lb = (A - C).len(), lc = (B - A).len();
  double per = la + lb + lc;
  if (per <= 0) return std::nullopt;
  double maxClr = double(b_.maxClearance());
  // The incentre, pushed off the vertex obstacle that lacks room, until the via fits or it leaves.
  Vec2 p = (A * la + B * lb + C * lc) / per;
  struct VO {
    const Shape* shape;
    double clr;
  };
  std::inplace_vector<VO, 3> vo;
  for (int i = 0; i < 3; ++i) {
    std::optional<ObstInfo> o;
    for (int li = 0; li < NL_ && !o; ++li) o = obst(T.v[i], li, kNoNet);
    vo.push_back(o ? VO{o->shape, std::max(o->clr, viaClr_)} : VO{nullptr, 0});
  }
  for (int iter = 0; iter < 6; ++iter) {
    int worst = -1;
    double wm = 0;
    for (int i = 0; i < 3; ++i) {
      if (!vo[i].shape) continue;
      double m = vo[i].shape->distance(p) - vo[i].clr - viaR_;
      if (m < wm) { wm = m; worst = i; }
    }
    if (worst < 0) break;
    Vec2 away = (p - P(T.v[worst])).normalized();
    if (away.len2() == 0) { ++viaStats_[2]; return std::nullopt; }
    p += away * (-wm + 1000);
    if (!m_.strictlyInside(t, p)) { ++viaStats_[2]; return std::nullopt; }
  }
  // Copper that is no vertex of t: pads, fixed vias and kept wires by the index, routed vias of the
  // neighbouring triangles by their vertices.
  {
    bool ok = true;
    BBox q;
    q.add(p);
    LayerMask cu = b_.allCopperMask();
    copperIdx_.query(q.inflated(viaR_ + maxClr + 2 * kNmPerMm), cu, [&](ItemRef r) {
      if (!ok || r.type == ItemType::Zone) return;
      int on = itemNet(b_, r);
      if (on == net_ && net_ != kNoNet) return;
      double clr = std::max(viaClr_, requiredClearance(b_, net_, on, cu));
      for (auto& s : itemShapes(b_, r))
        if (s.distance(p) < viaR_ + clr) ok = false;
    });
    if (!ok) { ++viaStats_[3]; return std::nullopt; }
    for (int nb : T.nb)
      if (nb >= 0)
        for (int u : m_.tris[nb].v)
          if (m_.verts[u].kind == VKind::ViaSite && s_.viaNet[u] >= 0 && s_.viaNet[u] != net_ &&
              (P(u) - p).len() < 2 * viaR_ + std::max(viaClr_, double(b_.clearance(s_.viaNet[u], layers_[0])))) {
            ++viaStats_[4];
            return std::nullopt;
          }
  }
  for (const Keepout& k : b_.keepouts)
    if (k.role == Keepout::Role::Route && k.vias)
      for (const Shape& s : k.shapes())
        if (s.distance(p) < viaR_) { ++viaStats_[5]; return std::nullopt; }
  // The chords of t keep their clearance from the via: those passing between the via and vertex V
  // will cross the new edge (V, via), which must hold them.
  double pen = 0;
  Shape via = Shape::circle(p, viaR_);
  for (int i = 0; i < 3; ++i) {
    Vec2 V = P(T.v[i]);
    double free = vo[i].shape ? vo[i].shape->distance(via) : (V - p).len() - viaR_;
    for (int li = 0; li < NL_; ++li) {
      double sumW = 0, maxC = 0;
      int n = 0;
      for (const Chord& ch : s_.chords[li, t]) {
        if (ch.net == net_) continue;
        Vec2 a = endPoint(li, t, ch.a), c = endPoint(li, t, ch.b);
        if (segmentsIntersect(a, c, V, p)) {
          const Wire& w = s_.wires[ch.wire];
          sumW += double(w.width);
          maxC = std::max(maxC, double(w.clr));
          ++n;
        }
      }
      if (n == 0) continue;
      double need = sumW + (n - 1) * maxC + std::max(viaClr_, maxC) + (vo[i].shape ? std::max(vo[i].clr, maxC) : 0) +
                    n * kRealizeMargin;
      // Wires in the way are pushed aside at a price, like an overflowed edge: the nets concerned
      // are rerouted in the next pass. Only the last, hard-capped pass refuses.
      if (need - free > 1) {
        if (hardCap_) { ++viaStats_[6]; return std::nullopt; }
        pen += presFac_ * kUnit * (1 + (need - free) / (sumW / n + maxC));
      }
    }
  }
  if (penalty) *penalty = pen;
  return p;
}

int Router::placeVia(int t, Vec2 p) {
  // Chords of the old triangle, on every layer, with their geometry, before it is split.
  struct Old {
    int li;
    Chord ch;
    Vec2 a, c;
  };
  std::vector<Old> olds;
  for (int li = 0; li < NL_; ++li)
    for (const Chord& ch : s_.chords[li, t]) olds.push_back({li, ch, endPoint(li, t, ch.a), endPoint(li, t, ch.b)});
  // Ends as seen from any part: vertex ends by vertex id, edge ends by edge id and crossing.
  struct GEnd {
    bool vertex;
    int id;  // vertex or edge
    int cid;
  };
  auto gend = [&](const End& e) {
    return e.vertex ? GEnd{true, m_.tris[t].v[e.local], -1} : GEnd{false, m_.tris[t].e[e.local], e.cid};
  };
  std::vector<std::pair<GEnd, GEnd>> oldEnds;
  for (auto& o : olds) oldEnds.push_back({gend(o.ch.a), gend(o.ch.b)});
  for (int li = 0; li < NL_; ++li) s_.chords[li, t].clear();

  int v = m_.splitTriangle(t, p, VKind::ViaSite);
  meshGrew();
  int t2 = int(m_.tris.size()) - 2, t3 = t2 + 1;
  splits_[t] = {t, t2, t3};
  s_.viaNet[v] = net_;
  vshape_[v] = Shape::circle(p, viaR_);

  // The old chords again, through whichever parts they pass now.
  // A wire may pass through t more than once: its chords here take its occurrences of t in wire
  // order; re-laid from the last occurrence backwards, the earlier positions stay valid (the first
  // part keeps the old triangle's index, so a search for `t` afterwards would find it instead).
  struct Job {
    size_t old;
    size_t pos;
  };
  std::map<int, std::vector<Job>> perWire;
  for (size_t i = 0; i < olds.size(); ++i) perWire[olds[i].ch.wire].push_back({i, 0});
  std::vector<Job> jobs;
  for (auto& [wi, list] : perWire) {
    const Wire& w = s_.wires[wi];
    // Chords in wire order: by their a-end crossing's place in the wire (a vertex start comes first).
    auto rank = [&](const Job& j) {
      const GEnd& ga = oldEnds[j.old].first;
      if (ga.vertex) return -1L;
      return long(r::find(w.cids, ga.cid) - w.cids.begin());
    };
    r::sort(list, {}, rank);
    std::vector<size_t> occ;
    for (size_t k = 0; k < w.tris.size(); ++k)
      if (w.tris[k] == t) occ.push_back(k);
    for (size_t k = 0; k < list.size(); ++k) list[k].pos = k < occ.size() ? occ[k] : w.tris.size();
    for (auto& j : list | v::reverse) jobs.push_back(j);
  }
  for (const Job& j : jobs) {
    const Old& o = olds[j.old];
    const GEnd &ga = oldEnds[j.old].first, &gc = oldEnds[j.old].second;
    // Ends carry global ids (vertex or edge) in `local`: the walk resolves them per part.
    End a{ga.vertex, ga.id, ga.cid}, c{gc.vertex, gc.id, gc.cid};
    int cidAfter = ga.vertex ? -1 : ga.cid;
    auto& wt = s_.wires[o.ch.wire].tris;
    size_t pos = std::min(j.pos, wt.size());
    if (pos < wt.size() && wt[pos] == t) wt.erase(wt.begin() + long(pos));
    std::vector<int> parts;
    addChordWalk(o.li, o.ch.wire, t, a, o.a, c, o.c, &cidAfter, &parts);
    auto& wt2 = s_.wires[o.ch.wire].tris;
    wt2.erase(wt2.end() - long(parts.size()), wt2.end());
    wt2.insert(wt2.begin() + long(std::min(pos, wt2.size())), parts.begin(), parts.end());
  }
  if (std::getenv("XR_CHECK")) {
    // Straight sub-chords of the parts must not cross: dump the split when they do.
    bool crossed = false;
    for (int part : {t, t2, t3})
      for (int li = 0; li < NL_ && !crossed; ++li) {
        const auto& chs = s_.chords[li, part];
        for (size_t i = 0; i < chs.size() && !crossed; ++i)
          for (size_t j = i + 1; j < chs.size() && !crossed; ++j) {
            if (chs[i].net == chs[j].net) continue;
            Vec2 a = endPoint(li, part, chs[i].a), b = endPoint(li, part, chs[i].b), c = endPoint(li, part, chs[j].a), d = endPoint(li, part, chs[j].b);
            crossed = orient(a, b, c) * orient(a, b, d) < 0 && orient(c, d, a) * orient(c, d, b) < 0;
          }
      }
    if (crossed) {
      std::println(stderr, "split of tri {} at ({:.3f},{:.3f}) -> {} {} {} made crossing sub-chords; old chords:", t, p.x / 1e6, -p.y / 1e6, t, t2, t3);
      for (size_t i = 0; i < olds.size(); ++i)
        std::println(stderr, "  L{} net {} wire {}: ({:.3f},{:.3f}) -> ({:.3f},{:.3f})  a {}{} c {}{}", olds[i].li,
                     b_.nets[olds[i].ch.net].name, olds[i].ch.wire, olds[i].a.x / 1e6, -olds[i].a.y / 1e6, olds[i].c.x / 1e6,
                     -olds[i].c.y / 1e6, oldEnds[i].first.vertex ? "v" : "e", oldEnds[i].first.id, oldEnds[i].second.vertex ? "v" : "e",
                     oldEnds[i].second.id);
      for (int part : {t, t2, t3})
        for (int li = 0; li < NL_; ++li)
          for (const Chord& ch : s_.chords[li, part]) {
            Vec2 a = endPoint(li, part, ch.a), b = endPoint(li, part, ch.b);
            std::println(stderr, "  part {} L{} net {} wire {}: ({:.3f},{:.3f}) -> ({:.3f},{:.3f})", part, li, b_.nets[ch.net].name,
                         ch.wire, a.x / 1e6, -a.y / 1e6, b.x / 1e6, -b.y / 1e6);
          }
    }
  }
  return v;
}

void Router::addChordWalk(int li, int wire, int t, const End& a, Vec2 P0, const End& c, Vec2 Q, int* cidAfter,
                          std::vector<int>* partsOut) {
  // `a.local` and `c.local` are global ids (vertex or edge) here; resolve against the parts.
  auto addChord = [&](int part, const End& x, const End& y) {
    if ((x.local < 0 || y.local < 0) && std::getenv("XR_CHECK")) {
      std::print(stderr, "bad chord of net {} in part {} ({},{},{}) of tri {}: a {}{} c {}{}; parts:",
                 b_.nets[s_.wires[wire].net].name, part, m_.tris[part].v[0], m_.tris[part].v[1], m_.tris[part].v[2], t,
                 a.vertex ? "v" : "e", a.local, c.vertex ? "v" : "e", c.local);
      if (auto it = splits_.find(t); it != splits_.end())
        for (int pt : it->second) std::print(stderr, " {}({},{},{})", pt, m_.tris[pt].v[0], m_.tris[pt].v[1], m_.tris[pt].v[2]);
      std::println(stderr, "");
    }
    s_.chords[li, part].push_back({wire, s_.wires[wire].net, x, y});
    s_.wires[wire].tris.push_back(part);
    if (partsOut) partsOut->push_back(part);
  };
  auto local = [&](int part, const End& g) {
    return g.vertex ? End{true, m_.localVertex(part, g.local), -1} : End{false, m_.localEdge(part, g.local), g.cid};
  };
  auto it = splits_.find(t);
  if (it == splits_.end()) {
    addChord(t, local(t, a), local(t, c));
    return;
  }
  const auto& parts = it->second;
  auto has = [&](int part, const End& g) {
    return g.vertex ? m_.localVertex(part, g.local) >= 0 : m_.localEdge(part, g.local) >= 0;
  };
  // Both ends in one part (a chord along a new edge, or within the part): no walk.
  for (int part : parts)
    if (has(part, a) && has(part, c)) {
      addChord(part, local(part, a), local(part, c));
      return;
    }
  // The part the chord starts in: holds the start end and the first bit of the segment.
  auto partAt = [&](Vec2 q, const End* must) {
    for (int part : parts)
      if ((!must || has(part, *must)) && m_.strictlyInside(part, q)) return part;
    for (int part : parts)
      if (!must || has(part, *must)) return part;
    return parts[0];
  };
  Vec2 dir = (Q - P0).normalized();
  int cur = partAt(P0 + dir * 10.0, &a);
  int end = partAt(Q - dir * 10.0, &c);
  End prev = local(cur, a);
  double tPrev = 0;  // where along P0 -> Q the segment is now
  for (int guard = 0; guard < 8 && cur != end; ++guard) {
    // The internal edge of `cur` the segment leaves through, ahead of where it is.
    int exitLe = -1;
    double bestT = 2;
    for (int le = 0; le < 3; ++le) {
      int e = m_.tris[cur].e[le];
      int nb = m_.tris[cur].nb[le];
      if (nb < 0 || !r::contains(parts, nb)) continue;
      Vec2 u = P(m_.edges[e].v[0]), w = P(m_.edges[e].v[1]);
      if (!segmentsIntersect(P0, Q, u, w)) continue;
      double den = (w - u).cross(Q - P0);
      if (std::abs(den) < 1e-9) continue;
      double tt = (P0 - u).cross(w - u) / den;  // along P0 -> Q
      if (tt < bestT && tt > tPrev + 1e-9) { bestT = tt; exitLe = le; }
    }
    if (exitLe >= 0) tPrev = bestT;
    double f = -1;
    if (exitLe < 0) {
      // Degenerate geometry (ends inside the own pad's copper fall on one point): a chord between two
      // edges that share a vertex V hugs that corner, i.e. crosses the new edge (V, via) next to V.
      int via = -1;
      for (int x : m_.tris[parts[0]].v)
        if (r::all_of(parts, [&](int pt) { return m_.localVertex(pt, x) >= 0; })) via = x;
      int V = -1;
      if (!a.vertex && !c.vertex)
        for (int x : m_.edges[a.local].v)
          if (x == m_.edges[c.local].v[0] || x == m_.edges[c.local].v[1]) V = x;
      if (via < 0 || V < 0) {
        if (std::getenv("XR_CHECK")) std::println(stderr, "chord walk lost in split triangle {}", t);
        break;
      }
      for (int le = 0; le < 3; ++le) {
        const MEdge& me = m_.edges[m_.tris[cur].e[le]];
        if ((me.v[0] == V && me.v[1] == via) || (me.v[0] == via && me.v[1] == V)) exitLe = le;
      }
      if (exitLe < 0) break;
      f = m_.edges[m_.tris[cur].e[exitLe]].v[0] == V ? 0.0 : 1.0;
    }
    int e = m_.tris[cur].e[exitLe];
    // Gap on the internal edge by the crossing point's position among the crossings there.
    Vec2 u = P(m_.edges[e].v[0]), w = P(m_.edges[e].v[1]);
    if (f < 0) {
      double den = (w - u).cross(Q - P0);
      f = (P0 - u).cross(Q - P0) / den;  // along u -> w
    }
    // Among the crossings there by position.
    const auto& list = s_.cross[li, e];
    int g = 0;
    for (int k = 0; k < int(list.size()); ++k)
      if (s_.crossings[list[size_t(k)]].f <= f) g = k + 1;
    int cid = insertCrossing(li, e, g, wire, false, f);
    auto& cids = s_.wires[wire].cids;
    if (cidAfter && *cidAfter >= 0) {
      auto pos = r::find(cids, *cidAfter);
      cids.insert(pos == cids.end() ? cids.end() : pos + 1, cid);
    } else {
      cids.insert(cids.begin(), cid);
    }
    if (cidAfter) *cidAfter = cid;
    addChord(cur, prev, End{false, exitLe, cid});
    int next = m_.tris[cur].nb[exitLe];
    prev = End{false, m_.localEdge(next, e), cid};
    cur = next;
  }
  addChord(cur, prev, local(cur, c));
}

bool Router::checkState(const char* where) const {
  if (!std::getenv("XR_CHECK")) return true;
  int bad = 0;
  for (auto [wi, w] : v::enumerate(s_.wires)) {
    if (!w.alive || !w.complete()) continue;
    if (w.tris.size() != w.cids.size() + 1) {
      if (bad++ < 5)
        std::println(stderr, "{}: wire {} net {}: {} triangles for {} crossings", where, wi, b_.nets[w.net].name,
                     w.tris.size(), w.cids.size());
      continue;
    }
    for (size_t i = 0; i < w.cids.size(); ++i) {
      int e = s_.crossings[w.cids[i]].edge;
      if (m_.localEdge(w.tris[i], e) < 0 || m_.localEdge(w.tris[i + 1], e) < 0) {
        if (bad++ < 2) {
          std::print(stderr, "{}: wire {} net {} crossing {} is not between its triangles\n  tris:", where, wi,
                     b_.nets[w.net].name, i);
          for (int t : w.tris) std::print(stderr, " {}({},{},{})", t, m_.tris[t].v[0], m_.tris[t].v[1], m_.tris[t].v[2]);
          std::print(stderr, "\n  cids:");
          for (int cid : w.cids)
            std::print(stderr, " e{}({}-{} f{:.2f})", s_.crossings[cid].edge, m_.edges[s_.crossings[cid].edge].v[0],
                       m_.edges[s_.crossings[cid].edge].v[1], s_.crossings[cid].f);
          std::println(stderr, "");
        }
        break;
      }
    }
  }
  if (bad) std::println(stderr, "{}: {} inconsistent wire(s)", where, bad);
  // Lists sorted by position, and straight chords of a triangle that do not cross.
  static bool reported = false;
  bool reportedBefore = reported;
  if (!reported)
    for (int li = 0; li < NL_ && !reported; ++li) {
      for (int e = 0; e < int(m_.edges.size()) && !reported; ++e) {
        const auto& list = s_.cross[li, e];
        for (size_t k = 1; k < list.size(); ++k)
          if (s_.crossings[list[k - 1]].f > s_.crossings[list[k]].f + 1e-12) {
            std::print(stderr, "{}: edge {} L{} list out of order:", where, e, li);
            for (int cid : list) std::print(stderr, " #{} f{:.3f} net {}", cid, s_.crossings[cid].f, b_.nets[s_.wires[s_.crossings[cid].wire].net].name);
            std::println(stderr, "");
            reported = true;
            break;
          }
      }
      for (int t = 0; t < int(m_.tris.size()) && !reported; ++t) {
        const auto& chs = s_.chords[li, t];
        for (size_t i = 0; i < chs.size() && !reported; ++i)
          for (size_t j = i + 1; j < chs.size(); ++j) {
            if (chs[i].net == chs[j].net) continue;
            Vec2 a = endPoint(li, t, chs[i].a), b = endPoint(li, t, chs[i].b), c = endPoint(li, t, chs[j].a), d = endPoint(li, t, chs[j].b);
            if (orient(a, b, c) * orient(a, b, d) < 0 && orient(c, d, a) * orient(c, d, b) < 0) {
              std::println(stderr, "{}: tri {} ({},{},{}) L{}: straight chords cross: {} ({:.3f},{:.3f})-({:.3f},{:.3f}) x {} ({:.3f},{:.3f})-({:.3f},{:.3f})",
                           where, t, m_.tris[t].v[0], m_.tris[t].v[1], m_.tris[t].v[2], li, b_.nets[chs[i].net].name, a.x / 1e6, -a.y / 1e6,
                           b.x / 1e6, -b.y / 1e6, b_.nets[chs[j].net].name, c.x / 1e6, -c.y / 1e6, d.x / 1e6, -d.y / 1e6);
              reported = true;
              break;
            }
          }
      }
    }
  // The first pair of crossing chords, if any.
  static int lastCrossings = 0;
  int crossings = countCrossings(nullptr);
  if (crossings > lastCrossings) {
    for (int li = 0; li < NL_; ++li)
      for (int t = 0; t < int(m_.tris.size()); ++t) {
        const auto& chs = s_.chords[li, t];
        for (size_t i = 0; i < chs.size(); ++i)
          for (size_t j = i + 1; j < chs.size(); ++j) {
            if (chs[i].net == chs[j].net) continue;
            double a = endCoord(li, t, chs[i].a), b = endCoord(li, t, chs[i].b);
            double c = endCoord(li, t, chs[j].a), d = endCoord(li, t, chs[j].b);
            double lo = std::min(a, b), hi = std::max(a, b);
            if ((lo < c && c < hi) == (lo < d && d < hi)) continue;
            auto endText = [&](const End& e) {
              return e.vertex ? std::format("v{}", m_.tris[t].v[e.local])
                              : std::format("e{}#{}", m_.tris[t].e[e.local], e.cid);
            };
            std::println(stderr, "{}: crossings {} -> {}: tri {} ({},{},{}) L{}: {} {}-{} [{:.2f}-{:.2f}] x {} {}-{} [{:.2f}-{:.2f}]",
                         where, lastCrossings, crossings, t, m_.tris[t].v[0], m_.tris[t].v[1], m_.tris[t].v[2], li,
                         b_.nets[chs[i].net].name, endText(chs[i].a), endText(chs[i].b), a, b, b_.nets[chs[j].net].name,
                         endText(chs[j].a), endText(chs[j].b), c, d);
            for (const Chord* ch : {&chs[i], &chs[j]})
              for (const End* e : {&ch->a, &ch->b}) {
                Vec2 q = endPoint(li, t, *e);
                std::print(stderr, "   end {} at ({:.3f},{:.3f})", endText(*e), q.x / 1e6, -q.y / 1e6);
                if (!e->vertex) {
                  int edge = m_.tris[t].e[e->local];
                  auto [ia, ic] = interval_[edge];
                  std::print(stderr, " edge {}-{} interval ({:.3f},{:.3f})-({:.3f},{:.3f}) f{:.2f} list {}", m_.edges[edge].v[0],
                             m_.edges[edge].v[1], ia.x / 1e6, -ia.y / 1e6, ic.x / 1e6, -ic.y / 1e6, s_.crossings[e->cid].f,
                             s_.cross[li, edge].size());
                }
                std::println(stderr, "");
              }
            for (int k = 0; k < 3; ++k) {
              int vv = m_.tris[t].v[k];
              std::println(stderr, "   vertex {} kind {} pad {} at ({:.3f},{:.3f})", vv, int(m_.verts[vv].kind), m_.verts[vv].pad,
                           P(vv).x / 1e6, -P(vv).y / 1e6);
            }
            lastCrossings = crossings;
            return false;
          }
      }
  }
  lastCrossings = crossings;
  return bad == 0 && (reported == reportedBefore);
}

double Router::crossCoord(int li, int t, int le, int cid) const {
  const auto& list = s_.cross[li, m_.tris[t].e[le]];
  auto k = r::find(list, cid) - list.begin();
  double f = (double(k) + 1.0) / (double(list.size()) + 1.0);
  if (!m_.sameDir(t, le)) f = 1 - f;
  return (le + 1) % 3 + f;
}

double Router::gapCoord(int li, int t, int le, int g) const {
  const auto& list = s_.cross[li, m_.tris[t].e[le]];
  double f = (double(g) + 0.5) / (double(list.size()) + 1.0);
  if (!m_.sameDir(t, le)) f = 1 - f;
  return (le + 1) % 3 + f;
}

const std::vector<Router::Span>& Router::spansOf(int li, int t) const {
  std::vector<Span>& spans = spans_[li, t];
  if (std::exchange(spansAt_[li, t], searchNo_) != searchNo_) {
    spans.clear();
    for (const Chord& ch : s_.chords[li, t])
      if (ch.net != net_) spans.push_back({endCoord(li, t, ch.a), endCoord(li, t, ch.b)});
  }
  return spans;
}

int Router::chordCrossings(int li, int t, double s, double e) const {
  double lo = std::min(s, e), hi = std::max(s, e);
  int n = 0;
  for (const auto [a, c] : spansOf(li, t)) {
    if (a == s || a == e || c == s || c == e) return -1;
    bool ia = lo < a && a < hi, ic = lo < c && c < hi;
    if (ia != ic) {
      if (!softPlanar_) return 1;
      ++n;
    }
  }
  return n;
}

std::optional<std::pair<int, int>> Router::exitGap(int li, int t, int le, double s) const {
  if (relaxed_) return std::pair{0, 0};
  int m = int(s_.cross[li, m_.tris[t].e[le]].size());
  std::optional<std::pair<int, int>> best;
  for (int g = 0; g <= m; ++g) {
    int c = chordCrossings(li, t, s, gapCoord(li, t, le, g));
    if (c == 0) return std::pair{g, 0};
    if (c > 0 && softPlanar_ && (!best || c < best->second)) best = std::pair{g, c};
  }
  return best;
}

int Router::countCrossings(std::vector<char>* netsInvolved) const {
  int pairs = 0;
  for (int li = 0; li < NL_; ++li)
    for (int t = 0; t < int(m_.tris.size()); ++t) {
      const auto& chs = s_.chords[li, t];
      for (size_t i = 0; i < chs.size(); ++i)
        for (size_t j = i + 1; j < chs.size(); ++j) {
          if (chs[i].net == chs[j].net) continue;
          double a = endCoord(li, t, chs[i].a), b = endCoord(li, t, chs[i].b);
          double c = endCoord(li, t, chs[j].a), d = endCoord(li, t, chs[j].b);
          double lo = std::min(a, b), hi = std::max(a, b);
          bool ic = lo < c && c < hi, id = lo < d && d < hi;
          if (ic == id) continue;
          ++pairs;
          if (netsInvolved) {
            (*netsInvolved)[chs[i].net] = 1;
            (*netsInvolved)[chs[j].net] = 1;
          }
        }
    }
  return pairs;
}

bool Router::isTarget(int v, int li) const {
  if (!inTree(v)) return false;
  if (auto it = pieceLayers_.find(v); it != pieceLayers_.end()) return (it->second >> layers_[li]) & 1;
  const MVertex& mv = m_.verts[v];
  if (mv.pad >= 0) return b_.pads[mv.pad].onLayer(layers_[li]);
  if (mv.kind == VKind::FixedVia) return b_.vias[mv.fixedVia].onLayer(layers_[li]);
  return mv.kind == VKind::ViaSite && s_.viaNet[v] == net_;
}

bool Router::isJunction(int v, int li) const {
  const MVertex& mv = m_.verts[v];
  if (mv.pad < 0 || mv.pad == startPad_ || inTree(v)) return false;
  if (mv.kind == VKind::PadCorner && !cornerOk_[mv.pad]) return false;
  const Pad& p = b_.pads[mv.pad];
  return p.net == net_ && p.onLayer(layers_[li]);
}

bool Router::isViaSite(int v) const {
  const MVertex& mv = m_.verts[v];
  return o_.useVias && NL_ > 1 && mv.kind == VKind::ViaSite && s_.viaNet[v] < 0 && (mv.onlyNet == kNoNet || mv.onlyNet == net_);
}

void Router::addVertexToTree(int v) {
  if (inTree(v)) return;
  treeStamp_[v] = stamp_;
  targets_.push_back(P(v));
  targetBox_.add(P(v));
}

void Router::addPadToTree(int pad) {
  if (const Piece* p = pieceOf(pad)) {
    for (int v : p->verts | v::keys) addVertexToTree(v);
    return;
  }
  for (int v : m_.padVerts[pad])
    if (m_.verts[v].kind != VKind::PadCorner || cornerOk_[pad]) addVertexToTree(v);
  // The via of the pad's fanout is the pad's on every layer: a wire to the pad may end on it.
  if (pad < int(fanVerts_.size()))
    for (int v : fanVerts_[size_t(pad)]) addVertexToTree(v);
}

double Router::heuristic(Vec2 p) const {
  if (targets_.size() <= 48) {
    double best = std::numeric_limits<double>::max();
    for (Vec2 t : targets_) best = std::min(best, (t - p).len2());
    return std::sqrt(best);
  }
  double dx = std::max({targetBox_.minX - p.x, 0.0, p.x - targetBox_.maxX});
  double dy = std::max({targetBox_.minY - p.y, 0.0, p.y - targetBox_.maxY});
  return std::hypot(dx, dy);
}

std::optional<std::vector<SNode>> Router::search(int pad) {
  ++searchNo_;
  if (spans_.rows() == 0) {
    spans_ = Grid<std::vector<Span>>(NL_, 0);
    spansAt_ = costsAt_ = Grid<int>(NL_, 0);
    costs_ = Grid<EdgeCost>(NL_, 0);
  }
  spans_.grow(m_.tris.size());
  spansAt_.grow(m_.tris.size());
  costs_.grow(m_.edges.size());
  costsAt_.grow(m_.edges.size());
  viaCosts_.resize(m_.verts.size());
  std::vector<SNode> nodes;
  using QE = std::pair<double, int>;
  std::priority_queue<QE, std::vector<QE>, std::greater<>> open;
  std::unordered_map<std::uint64_t, double> best;
  auto keyEdge = [](int li, int t, int le, int gap) {
    return (std::uint64_t(li) << 58) | (std::uint64_t(t) << 24) | (std::uint64_t(le) << 20) | std::uint64_t(gap & 0xFFFFF);
  };
  auto keyVertex = [](int li, int v) { return (std::uint64_t(1) << 63) | (std::uint64_t(li) << 58) | std::uint64_t(v); };
  auto keyVia = [](int li, int t) { return (std::uint64_t(1) << 62) | (std::uint64_t(li) << 58) | std::uint64_t(t); };
  auto push = [&](SNode n, std::uint64_t key) -> int {
    auto it = best.find(key);
    if (it != best.end() && it->second <= n.g) return -1;
    best[key] = n.g;
    nodes.push_back(n);
    int idx = int(nodes.size() - 1);
    open.push({n.g + greed_ * heuristic(n.cpt), idx});
    return idx;
  };

  auto startAt = [&](int v, int li) {
    SNode n;
    n.li = li;
    n.atVertex = true;
    n.vtx = v;
    n.pt = n.cpt = P(v);
    push(n, keyVertex(li, v));
  };
  auto startFrom = [&](int end) {
    if (const Piece* p = pieceOf(end)) {
      for (auto [v, layers] : p->verts)
        for (int li = 0; li < NL_; ++li)
          if ((layers >> layers_[li]) & 1) startAt(v, li);
      return;
    }
    for (int v : m_.padVerts[end])
      for (int li = 0; li < NL_; ++li)
        if (b_.pads[end].onLayer(layers_[li]) && (m_.verts[v].kind != VKind::PadCorner || cornerOk_[end])) startAt(v, li);
    // ... and from the via of the pad's fanout, on every layer the via is on.
    if (end < int(fanVerts_.size()))
      for (int v : fanVerts_[size_t(end)])
        for (int li = 0; li < NL_; ++li)
          if (b_.vias[size_t(m_.verts[size_t(v)].fixedVia)].onLayer(layers_[li])) startAt(v, li);
  };
  startFrom(pad);
  for (int end : startEnds_)
    if (end != pad) startFrom(end);
  for (int v : startVias_)
    for (int li = 0; li < NL_; ++li) startAt(v, li);

  size_t nNoNb = 0, nBlocked = 0, nNoGap = 0, nPushed = 0;
  // `geom`: the chord starts at the node's point inside t (a via placed there), so crossings are told
  // by geometry rather than by perimeter coordinates.
  auto tryEdge = [&](int from, int t, double s, int le2, bool geom = false) {
    const SNode& n = nodes[from];
    int e = m_.tris[t].e[le2];
    int t2 = m_.tris[t].nb[le2];
    if (t2 < 0 || m_.dead(t2) || ((m_.tris[t2].blocked >> layers_[n.li]) & 1)) { ++nNoNb; return; }
    EdgeCost& ec = costs_[n.li, e];
    if (std::exchange(costsAt_[n.li, e], searchNo_) != searchNo_) {
      ec = {};
      ec.cost = crossCost(e, n.li, ec.blocked, &ec.narrow);
    }
    if (ec.blocked) { ++nBlocked; return; }
    const double cc = ec.cost;
    const bool narrow = ec.narrow;
    std::optional<std::pair<int, int>> gx;
    if (geom) {
      int mm = int(s_.cross[n.li, e].size());
      for (int g = 0; g <= mm; ++g) {
        int h = relaxed_ ? 0 : hitsGeom(n.li, t, n.pt, edgePoint(e, gapFraction(n.li, e, g)));
        if (h == 0) { gx = std::pair{g, 0}; break; }
        if (h > 0 && softPlanar_ && (!gx || h < gx->second)) gx = std::pair{g, h};
      }
    } else {
      gx = exitGap(n.li, t, le2, s);
    }
    if (!gx) { ++nNoGap; return; }
    ++nPushed;
    int g = gx->first;
    int m = int(s_.cross[n.li, e].size());
    SNode c;
    c.li = n.li;
    c.tri = t2;
    c.le = m_.localEdge(t2, e);
    c.edge = e;
    c.gap = g;
    {
      const auto& list = s_.cross[n.li, e];
      c.before = g > 0 ? list[size_t(g - 1)] : -1;
      c.after = g < int(list.size()) ? list[size_t(g)] : -1;
    }
    c.narrow = narrow;
    c.chordTri = t;
    double f = gapFraction(n.li, e, g);
    c.pt = edgePoint(e, f);
    c.cpt = intervalPoint(e, (g + 1.0) / (m + 2.0));
    c.g = n.g + (c.cpt - n.cpt).len() + cc + gx->second * crossPenalty_;
    c.parent = from;
    int ci = push(c, keyEdge(c.li, t2, c.le, c.gap));
    // A via at this crossing: the crossing becomes the via's diameter wide on this layer and on the
    // layer the path continues on, which it enters t2 from the same point.
    if (ci < 0 || !kEdgeVia || !o_.useVias || NL_ < 2 || narrow) return;
    // (`n` may dangle after push: the node vector grew; `c` holds what is needed.)
    bool bv = false;
    double ccVia = crossCost(e, c.li, bv, nullptr, double(viaDia_));
    if (bv) return;
    for (int lj = 0; lj < NL_; ++lj) {
      if (lj == c.li || ((m_.tris[t2].blocked >> layers_[lj]) & 1)) continue;
      bool bj = false;
      double cj = crossCost(e, lj, bj, nullptr, double(viaDia_));
      if (bj) continue;
      bool fits = false;
      double fv = viaFraction(c.li, lj, e, g, &fits);
      Vec2 vp = edgePoint(e, fv);
      if (!fits || !viaFitsAt(vp, t, t2, e)) continue;
      // The vias this path placed already (not in the state yet): no two within a via's reach.
      bool nearOwn = false;
      for (int i = from; i >= 0 && !nearOwn; i = nodes[i].parent)
        if (nodes[i].edgeVia && (nodes[i].pt - vp).len() < 2 * viaR_ + viaClr_) nearOwn = true;
      if (nearOwn) continue;
      bool bx = false;
      double penX = edgeViaPenalty(t, t2, e, vp, bx);
      if (bx) continue;
      SNode v = c;
      v.li = lj;
      v.gap = gapByFraction(lj, e, fv);
      {
        const auto& list = s_.cross[lj, e];
        v.before = v.gap > 0 ? list[size_t(v.gap - 1)] : -1;
        v.after = v.gap < int(list.size()) ? list[size_t(v.gap)] : -1;
      }
      v.chordTri = -1;
      v.via = true;
      v.edgeVia = true;
      v.narrow = false;
      v.g = c.g - cc + ccVia + cj + penX + viaCost_ * kUnit;
      v.parent = ci;
      push(v, keyEdge(lj, t2, v.le, v.gap));
    }
  };

  auto tryVertex = [&](int from, int t, double s, int lv, bool geom = false) {
    const SNode& n = nodes[from];
    int w = m_.tris[t].v[lv];
    if (n.atVertex && w == n.vtx) return;
    int crossings = relaxed_ ? 0 : geom ? hitsGeom(n.li, t, n.pt, P(w), lv) : chordCrossings(n.li, t, s, double(lv));
    if (crossings < 0 || (crossings > 0 && !softPlanar_)) return;
    SNode c;
    c.li = n.li;
    c.atVertex = true;
    c.vtx = w;
    c.chordTri = t;
    c.pt = c.cpt = P(w);
    c.g = n.g + (c.cpt - n.cpt).len() + crossings * crossPenalty_;
    c.parent = from;
    if (isTarget(w, n.li)) {
      c.goal = true;
      push(c, keyVertex(n.li, w));
    } else if (m_.verts[w].pad == startPad_ && startPad_ >= 0 && (m_.verts[w].kind != VKind::PadCorner || cornerOk_[startPad_])) {
      // Another vertex of the start pad: the wire may leave the pad from any of its vertices.
      push(c, keyVertex(n.li, w));
    } else if (isJunction(w, n.li)) {
      int j = push(c, keyVertex(n.li, w));
      if (j < 0) return;
      const Pad& p = b_.pads[m_.verts[w].pad];
      for (int li2 = 0; li2 < NL_; ++li2) {
        if (li2 == c.li || !p.onLayer(layers_[li2])) continue;
        SNode d = nodes[j];
        d.li = li2;
        d.chordTri = -1;
        d.parent = j;
        push(d, keyVertex(li2, w));
      }
    } else if (isViaSite(w)) {
      bool blocked = false;
      double pen = viaPenalty(w, blocked, nodes, from);
      if (blocked) return;
      c.transit = true;
      nodes.push_back(c);
      int tIdx = int(nodes.size() - 1);
      for (int li2 = 0; li2 < NL_; ++li2) {
        if (li2 == c.li) continue;
        SNode d = c;
        d.transit = false;
        d.li = li2;
        d.chordTri = -1;
        d.via = true;
        d.parent = tIdx;
        d.g = c.g + viaCost_ * kUnit + pen;
        push(d, keyVertex(li2, w));
      }
    }
  };

  // A new via inside triangle t, reached from the node's point: the path changes layer there.
  auto tryVia = [&](int from, int t) {
    if (!o_.useVias || NL_ < 2 || !kTriVia) return;
    const SNode& n = nodes[from];
    double pen = 0;
    auto spot = viaSpot(t, &pen);
    if (!spot) return;
    int hits = relaxed_ ? 0 : hitsGeom(n.li, t, n.pt, *spot);
    if (hits < 0 || (hits > 0 && !softPlanar_)) return;
    SNode c;  // arrival at the via on the old layer (not expanded)
    c.li = n.li;
    c.viaTri = t;
    c.chordTri = t;
    c.pt = c.cpt = *spot;
    c.transit = true;
    c.g = n.g + (c.cpt - n.cpt).len() + hits * crossPenalty_;
    c.parent = from;
    nodes.push_back(c);
    int tIdx = int(nodes.size() - 1);
    for (int li2 = 0; li2 < NL_; ++li2) {
      if (li2 == c.li) continue;
      SNode d = c;
      d.transit = false;
      d.li = li2;
      d.chordTri = -1;
      d.via = true;
      d.parent = tIdx;
      d.g = c.g + viaCost_ * kUnit + pen;
      push(d, keyVia(li2, t));
    }
  };

  size_t expansions = 0;
  while (!open.empty()) {
    auto [f, idx] = open.top();
    open.pop();
    SNode n = nodes[idx];
    std::uint64_t key = n.viaTri >= 0 ? keyVia(n.li, n.viaTri)
                        : n.atVertex  ? keyVertex(n.li, n.vtx)
                                      : keyEdge(n.li, n.tri, n.le, n.gap);
    if (auto it = best.find(key); it != best.end() && it->second < n.g) continue;
    if (n.goal) {
      std::vector<SNode> path;
      for (int i = idx; i >= 0; i = nodes[i].parent) path.push_back(nodes[i]);
      r::reverse(path);
      return path;
    }
    if (++expansions > kMaxExpansions || (expansions % 4096 == 0 && cancelled())) break;
    if (n.viaTri >= 0) {
      // From the via, anywhere in its triangle.
      for (int le2 = 0; le2 < 3; ++le2) tryEdge(idx, n.viaTri, 0, le2, true);
      for (int lv = 0; lv < 3; ++lv) tryVertex(idx, n.viaTri, 0, lv, true);
    } else if (n.atVertex) {
      for (int t : m_.verts[n.vtx].tris) {
        int lv = m_.localVertex(t, n.vtx);
        tryEdge(idx, t, double(lv), lv);
        for (int lv2 = 0; lv2 < 3; ++lv2)
          if (lv2 != lv) tryVertex(idx, t, double(lv), lv2);
        tryVia(idx, t);
      }
    } else {
      double s = gapCoord(n.li, n.tri, n.le, n.gap);
      for (int le2 = 0; le2 < 3; ++le2)
        if (le2 != n.le) tryEdge(idx, n.tri, s, le2);
      for (int lv = 0; lv < 3; ++lv) tryVertex(idx, n.tri, s, lv);
      tryVia(idx, n.tri);
    }
  }
  if (std::getenv("XR_DEBUG5"))
    std::println(stderr, "search failed: {} expansions, {} nodes; edges: {} no-neighbour, {} capacity-blocked, {} no-gap, {} pushed",
                 expansions, nodes.size(), nNoNb, nBlocked, nNoGap, nPushed);
  return std::nullopt;
}

int Router::insertCrossing(int li, int e, int gap, int wire, bool narrow, double f, bool via) {
  int cid = int(s_.crossings.size());
  const Wire& w = s_.wires[wire];
  double width = via ? double(viaDia_) : narrow ? double(w.widthMin) : double(w.width);
  auto& list = s_.cross[li, e];
  gap = std::clamp(gap, 0, int(list.size()));
  // Every crossing has a fixed place on its edge: given, or midway between its neighbours at the time.
  if (f < 0) f = gapFraction(li, e, gap);
  s_.crossings.push_back({wire, e, width, f, via});
  list.insert(list.begin() + gap, cid);
  EdgeUse& u = s_.use[li, e];
  u.sumW += width;
  u.n += 1;
  u.maxC = std::max(u.maxC, double(w.clr));
  return cid;
}

void Router::commit(const std::vector<SNode>& path, std::vector<int>& joinedPads) {
  auto newWire = [&](int li, int v0) {
    Wire w;
    w.net = net_;
    w.li = li;
    w.v0 = v0;
    w.width = Coord(widthL_[li]);
    w.widthMin = Coord(widthMinL_[li]);
    w.clr = Coord(clrL_[li]);
    s_.wires.push_back(std::move(w));
    return int(s_.wires.size() - 1);
  };
  // The chord's start, as a global end (vertex id, or edge id with its crossing) and its point.
  End last{true, path[0].vtx, -1};
  Vec2 lastPt = path[0].pt;
  int lastCid = -1;  // the wire's latest crossing: new ones go after it
  int viaVertex = -1;
  std::vector<int> placed;
  splits_.clear();
  edgeSplits_.clear();
  auto pointOfEnd = [&](int li, const End& g) { return g.vertex ? P(g.local) : crossingPoint(li, g.local, g.cid); };

  int wire = newWire(path[0].li, path[0].vtx);
  for (size_t ni = 1; ni < path.size(); ++ni) {
    const SNode& n = path[ni];
    bool viaNext = ni + 1 < path.size() && path[ni + 1].edgeVia;
    if (n.edgeVia) {
      // The wire ended in the via placed at its last crossing (now a vertex); a new wire starts
      // there on the other layer.
      int v = s_.wires[wire].v1;
      wire = newWire(n.li, v);
      last = End{true, v, -1};
      lastPt = P(v);
      lastCid = -1;
      continue;
    }
    if (n.chordTri < 0) {  // layer change at a vertex: an existing one, or the via placed just before
      int v = n.viaTri >= 0 ? viaVertex : n.vtx;
      if (n.via && n.viaTri < 0) {
        s_.viaNet[v] = net_;
        vshape_[v] = Shape::circle(P(v), viaR_);  // occupied site now blocks like a via
        for (int x : vertEdges_[v]) computeInterval(x);
      }
      if (s_.wires[wire].tris.empty()) {  // reuse the empty wire opened at this vertex
        s_.wires[wire].li = n.li;
        s_.wires[wire].v0 = v;
      } else {
        wire = newWire(n.li, v);
      }
      last = End{true, v, -1};
      lastPt = P(v);
      lastCid = -1;
      continue;
    }
    int t = n.chordTri;
    if (n.viaTri >= 0) {
      // Arrival at a new via: the triangle is split at its spot, the chord ends at the new vertex.
      int v = placeVia(t, n.pt);
      viaVertex = v;
      placed.push_back(v);
      addChordWalk(n.li, wire, t, last, lastPt, End{true, v, -1}, P(v), &lastCid);
      s_.wires[wire].v1 = v;
      last = End{true, v, -1};
      lastPt = P(v);
      continue;
    }
    if (!n.atVertex) {
      int e = n.edge;
      // The gap as it is now: right after the crossing that was before it, not past the one after.
      const auto& list = s_.cross[n.li, e];
      int gap = 0;
      if (n.before >= 0)
        if (auto it = r::find(list, n.before); it != list.end()) gap = int(it - list.begin()) + 1;
      if (n.after >= 0)
        if (auto it = r::find(list, n.after); it != list.end()) gap = std::min(gap, int(it - list.begin()));
      if (viaNext) {
        // The wire ends in a via on this edge: the edge is split there and the chord ends at the vertex.
        double fv = viaFraction(n.li, path[ni + 1].li, e, gap);
        int v = placeEdgeVia(e, fv);
        placed.push_back(v);
        addChordWalk(n.li, wire, t, last, lastPt, End{true, v, -1}, P(v), &lastCid);
        s_.wires[wire].v1 = v;
        last = End{true, v, -1};
        lastPt = P(v);
        lastCid = -1;
        continue;
      }
      int cid;
      if (auto it = edgeSplits_.find(e); it != edgeSplits_.end()) {
        // The path crosses an edge its own via split: the half the node's point lies on.
        int eVW = it->second.eVW;
        double fv = it->second.fv;
        Vec2 o = P(m_.edges[e].v[0]), w = P(m_.edges[eVW].v[0]);
        double len2 = (w - o).len2();
        double f0 = len2 > 0 ? std::clamp((n.pt - o).dot(w - o) / len2, 0.0, 1.0) : 0.5;
        double fh;
        if (f0 < fv) fh = fv > 0 ? f0 / fv : 0;
        else { e = eVW; fh = fv < 1 ? (1 - f0) / (1 - fv) : 0; }
        fh = std::clamp(fh, 0.0, 1.0);
        cid = insertCrossing(n.li, e, gapByFraction(n.li, e, fh), wire, n.narrow, fh);
      } else {
        cid = insertCrossing(n.li, e, gap, wire, n.narrow);
      }
      End c{false, e, cid};
      addChordWalk(n.li, wire, t, last, lastPt, c, pointOfEnd(n.li, c), &lastCid);
      s_.wires[wire].cids.push_back(cid);
      lastCid = cid;
      last = c;
      lastPt = pointOfEnd(n.li, c);
    } else {
      End c{true, n.vtx, -1};
      addChordWalk(n.li, wire, t, last, lastPt, c, P(n.vtx), &lastCid);
      s_.wires[wire].v1 = n.vtx;
      if (m_.verts[n.vtx].pad >= 0) joinedPads.push_back(m_.verts[n.vtx].pad);
      wire = newWire(n.li, n.vtx);
      last = c;
      lastPt = P(n.vtx);
      lastCid = -1;
    }
  }
  // The trailing wire started at the goal vertex is empty.
  for (int w = int(s_.wires.size()) - 1; w >= 0 && s_.wires[w].v1 < 0 && s_.wires[w].c1 < 0 && s_.wires[w].tris.empty(); --w) {
    s_.wires.pop_back();
  }
  for (const SNode& n : path)
    if (n.atVertex && s_.viaNet[n.vtx] == net_) addVertexToTree(n.vtx);
  for (int v : placed) addVertexToTree(v);
  static const bool kCheck = std::getenv("XR_CHECK") != nullptr;
  if (kCheck && !checkState(placed.empty() ? "commit" : "commit with via")) {
    std::print(stderr, "  path of net {}:", b_.nets[net_].name);
    for (const SNode& n : path)
      std::print(stderr, " [{}L{} {}{}{}{}]", n.transit ? "T" : "", n.li,
                 n.viaTri >= 0 ? std::format("via@{}", n.viaTri)
                 : n.atVertex  ? std::format("v{} k{} ({:.3f},{:.3f})", n.vtx, int(m_.verts[n.vtx].kind), P(n.vtx).x / 1e6, -P(n.vtx).y / 1e6)
                               : std::format("t{} e{} g{} ({:.3f},{:.3f})k{}p{}-({:.3f},{:.3f})k{}p{}", n.tri, n.edge, n.gap,
                                             P(m_.edges[n.edge].v[0]).x / 1e6, -P(m_.edges[n.edge].v[0]).y / 1e6, int(m_.verts[m_.edges[n.edge].v[0]].kind),
                                             m_.verts[m_.edges[n.edge].v[0]].sitePad, P(m_.edges[n.edge].v[1]).x / 1e6, -P(m_.edges[n.edge].v[1]).y / 1e6,
                                             int(m_.verts[m_.edges[n.edge].v[1]].kind), m_.verts[m_.edges[n.edge].v[1]].sitePad),
                 n.chordTri >= 0 ? std::format(" c{}", n.chordTri) : "", n.goal ? " goal" : "", n.via ? " via" : "");
    std::println(stderr, "");
  }
  splits_.clear();
}

void Router::removeWire(int wi) {
  Wire& w = s_.wires[wi];
  if (!w.alive) return;
  std::vector<int> all = w.cids;
  if (w.c0 >= 0) all.push_back(w.c0);
  if (w.c1 >= 0) all.push_back(w.c1);
  for (int cid : all) {
    int e = s_.crossings[cid].edge;
    auto& list = s_.cross[w.li, e];
    std::erase(list, cid);
    EdgeUse& u = s_.use[w.li, e];
    u.sumW -= s_.crossings[cid].width;
    u.n -= 1;
    u.maxC = 0;
    for (int c : list) u.maxC = std::max(u.maxC, double(s_.wires[s_.crossings[c].wire].clr));
    if (u.n <= 0) u = EdgeUse{};
  }
  r::sort(w.tris);
  auto [first, last] = r::unique(w.tris);
  w.tris.erase(first, last);
  for (int t : w.tris) std::erase_if(s_.chords[w.li, t], [&](const Chord& c) { return c.wire == wi; });
  w.alive = false;
  w.cids.clear();
  w.tris.clear();
}

void Router::ripup(int job) {
  int net = jobs_[job].net;
  for (int wi = 0; wi < int(s_.wires.size()); ++wi)
    if (s_.wires[wi].alive && s_.wires[wi].net == net) removeWire(wi);
  for (int v = 0; v < int(s_.viaNet.size()); ++v)
    if (s_.viaNet[size_t(v)] == net) removeVia(v);
  s_.failed[job].clear();
}

void Router::removeVia(int v) {
  s_.viaNet[size_t(v)] = -1;
  vshape_[size_t(v)] = Shape::circle(P(v), siteRadius(v));
  for (int x : vertEdges_[size_t(v)]) computeInterval(x);
  unsplitIfClean(v);
}

Router::Parts Router::partsOf(int ji) const {
  const NetJob& job = jobs_[size_t(ji)];
  std::vector<int> up(job.pads.size());
  r::iota(up, 0);
  auto find = [&](int x) {
    while (up[size_t(x)] != x) x = up[size_t(x)] = up[size_t(up[size_t(x)])];
    return x;
  };
  std::unordered_map<int, int> at;  // vertex -> node
  std::unordered_map<int, int> clusters;
  auto node = [&](int v) {
    auto [it, fresh] = at.try_emplace(v, int(up.size()));
    if (fresh) up.push_back(it->second);
    return it->second;
  };
  for (int k = 0; k < int(job.pads.size()); ++k) {
    const int end = job.pads[size_t(k)];
    if (const Piece* p = pieceOf(end)) {
      for (int v : p->verts | v::keys) up[size_t(find(node(v)))] = find(k);
      continue;
    }
    for (int v : m_.padVerts[size_t(end)]) up[size_t(find(node(v)))] = find(k);
    if (end < int(fanVerts_.size()))
      for (int v : fanVerts_[size_t(end)]) up[size_t(find(node(v)))] = find(k);
    if (const int cl = clusterOf(end); cl >= 0)
      if (auto [it, fresh] = clusters.try_emplace(cl, k); !fresh) up[size_t(find(k))] = find(it->second);
  }
  for (const Wire& w : s_.wires)
    if (w.alive && w.net == job.net && w.v0 >= 0 && w.v1 >= 0) {
      const int a = find(node(w.v0)), c = find(node(w.v1));
      up[size_t(a)] = c;
    }
  Parts p;
  std::unordered_map<int, int> number;
  for (int k = 0; k < int(job.pads.size()); ++k) p.of.push_back(number.try_emplace(find(k), int(number.size())).first->second);
  p.count = int(number.size());
  p.vias.resize(size_t(p.count));
  for (auto [v, n] : at)
    if (s_.viaNet[size_t(v)] == job.net)
      if (auto it = number.find(find(n)); it != number.end()) p.vias[size_t(it->second)].push_back(v);
  for (auto& x : p.vias) r::sort(x);  // (the same way every time)
  return p;
}

void Router::dropLoose(int net) {
  std::vector<int> mine;
  for (int wi = 0; wi < int(s_.wires.size()); ++wi)
    if (s_.wires[size_t(wi)].alive && s_.wires[size_t(wi)].net == net) mine.push_back(wi);
  for (bool again = true; again;) {
    again = false;
    std::flat_map<int, int> ends;
    for (int wi : mine)
      if (const Wire& w = s_.wires[size_t(wi)]; w.alive)
        for (int v : {w.v0, w.v1})
          if (v >= 0 && s_.viaNet[size_t(v)] == net) ++ends[v];
    for (int wi : mine) {
      const Wire& w = s_.wires[size_t(wi)];
      if (!w.alive || !r::any_of(std::array{w.v0, w.v1}, [&](int v) { return v >= 0 && s_.viaNet[size_t(v)] == net && ends[v] < 2; })) continue;
      removeWire(wi);
      again = true;
    }
  }
  std::flat_set<int> used;
  for (int wi : mine)
    if (const Wire& w = s_.wires[size_t(wi)]; w.alive) used.insert(w.v0), used.insert(w.v1);
  for (int v = 0; v < int(s_.viaNet.size()); ++v)
    if (s_.viaNet[size_t(v)] == net && !used.contains(v)) removeVia(v);
}

void Router::completeJob(int ji, bool lay) {
  const NetJob& job = jobs_[size_t(ji)];
  setNet(job.net);
  ++stamp_;
  targets_.clear();
  targetBox_ = BBox{};
  s_.failed[size_t(ji)].clear();
  const Parts parts = partsOf(ji);
  std::vector<char> in(size_t(parts.count), 0);
  auto join = [&](int part) {
    if (std::exchange(in[size_t(part)], 1)) return;
    for (size_t k = 0; k < job.pads.size(); ++k)
      if (parts.of[k] == part) addPadToTree(job.pads[k]);
    for (int v : parts.vias[size_t(part)]) addVertexToTree(v);
  };
  std::vector<char> tried(size_t(parts.count), 0);
  join(parts.of[0]);
  while (true) {
    int pick = -1;
    double bd = std::numeric_limits<double>::max();
    for (size_t k = 0; k < job.pads.size(); ++k) {
      if (in[size_t(parts.of[k])] || tried[size_t(parts.of[k])]) continue;
      if (const double d = heuristic(endPos(job.pads[k])); d < bd) bd = d, pick = int(k);
    }
    if (pick < 0) break;
    const int part = parts.of[size_t(pick)], end = job.pads[size_t(pick)];
    startPad_ = pieceOf(end) ? -1 : end;
    startEnds_.clear();
    for (size_t k = 0; k < job.pads.size(); ++k)
      if (parts.of[k] == part) startEnds_.push_back(job.pads[k]);
    startVias_ = parts.vias[size_t(part)];
    const auto path = lay && !cancelled() ? search(end) : std::nullopt;
    if (!path) {
      tried[size_t(part)] = 1;
      s_.failed[size_t(ji)].push_back({end, job.pads[0]});
      continue;
    }
    std::vector<int> joined;
    commit(*path, joined);
    join(part);
    for (int p : joined)
      for (size_t k = 0; k < job.pads.size(); ++k)
        if (job.pads[k] == p) join(parts.of[k]);
  }
  startEnds_.clear();
  startVias_.clear();
  startPad_ = -1;
}

// No edge overfilled and no wires across one another, at the end of it: a net lies down the way that costs least, over
// the others where it must, and the wires it does not leave room for are taken out — each alone, the rest of its net
// stays — and laid again in their turn. The places fought for get dearer each time. The best state is kept: the one
// with the fewest connections open.
void Router::makeRoom(bool afresh) {
  constexpr double kPrice = 4, kHist = 1;  // mm of wire: a wire in the way; a place fought for, each time
  constexpr size_t kStill = 3;             // steps per net without a connection gained, and it is given up
  const auto t0 = std::chrono::steady_clock::now();
  if (afresh) hist_ = Grid<double>(hist_.rows(), hist_.cols());
  std::vector<int> jobOf(b_.nets.size(), -1);
  for (auto [j, job] : v::enumerate(jobs_)) jobOf[size_t(job.net)] = int(j);
  std::vector<int> open(jobs_.size(), 0);
  std::vector<char> hurt(jobs_.size(), 0);  // lost a wire
  size_t ripped = 0;
  auto takeOut = [&](int wi) {
    hurt[size_t(jobOf[size_t(s_.wires[size_t(wi)].net)])] = 1;
    removeWire(wi);
    ++ripped;
  };
  // Of the wires on the edge that are not of `net` the one whose loss is the least, until the edge holds what is left.
  auto relieve = [&](int li, int e, int net) {
    while (edgeOverflow(li, e)) {
      int victim = -1;
      for (int cid : s_.cross[li, e]) {
        const int wi = s_.crossings[size_t(cid)].wire;
        if (s_.wires[size_t(wi)].net == net) continue;
        if (victim < 0 || s_.wires[size_t(wi)].cids.size() < s_.wires[size_t(victim)].cids.size()) victim = wi;
      }
      if (victim < 0) return;
      hist_[li, e] += kHist;
      takeOut(victim);
    }
  };
  auto settle = [&] {  // the nets that lost a wire: what leads nowhere goes too
    std::vector<int> out;
    for (int j = 0; j < int(jobs_.size()); ++j)
      if (std::exchange(hurt[size_t(j)], 0)) {
        dropLoose(jobs_[size_t(j)].net);
        open[size_t(j)] = partsOf(j).count - 1;
        out.push_back(j);
      }
    return out;
  };
  for (int li = 0; li < NL_; ++li)
    for (int e = 0; e < int(m_.edges.size()); ++e)
      if (edgeOverflow(li, e)) relieve(li, e, kNoNet);
  settle();
  std::deque<int> queue;
  std::vector<char> queued(jobs_.size(), 0);
  // What there was no room for the last time is not fought for again.
  const std::vector<int> base = !afresh ? leftOpen_ : std::vector<int>(jobs_.size(), 0);
  auto enqueue = [&](int j) {
    if (open[size_t(j)] > base[size_t(j)] && !std::exchange(queued[size_t(j)], 1)) queue.push_back(j);
  };
  for (int j = 0; j < int(jobs_.size()); ++j) {
    open[size_t(j)] = partsOf(j).count - 1;
    enqueue(j);
  }
  auto total = [&] { return r::fold_left(open, 0, std::plus{}); };
  const int open0 = total();
  int least = open0;
  Full best = snapshot();
  hardCap_ = false;
  softPlanar_ = true;
  presFac_ = kPrice;
  crossPenalty_ = kPrice * kUnit;
  greed_ = 1.3;  // (a longer way now and then for less searching: cleanUp lays the nets anew)
  making_ = true;
  size_t step = 0, last = 0;
  const size_t limit = (afresh ? 20 : 3) * jobs_.size();
  for (; !queue.empty() && step < limit && !cancelled(); ++step) {
    const int j = queue.front();
    queue.pop_front();
    queued[size_t(j)] = 0;
    const int net = jobs_[size_t(j)].net;
    const size_t wires0 = s_.wires.size();
    completeJob(j);
    if (o_.progress) o_.progress(int(step), int(limit), "making room");
    showSketch("making room", false);
    for (size_t wi = wires0; wi < s_.wires.size(); ++wi) {
      if (!s_.wires[wi].alive) continue;
      const int li = s_.wires[wi].li;
      const std::vector<int> cids = s_.wires[wi].cids, tris = s_.wires[wi].tris;
      for (int t : tris) {  // the wires it lies across
        std::vector<int> across;
        for (const Chord& mine : s_.chords[li, t]) {
          if (mine.wire != int(wi)) continue;
          const double a = endCoord(li, t, mine.a), c = endCoord(li, t, mine.b), lo = std::min(a, c), hi = std::max(a, c);
          for (const Chord& x : s_.chords[li, t]) {
            if (x.net == net) continue;
            const double p = endCoord(li, t, x.a), q = endCoord(li, t, x.b);
            if ((lo < p && p < hi) != (lo < q && q < hi)) across.push_back(x.wire);
          }
        }
        for (int x : across)
          if (s_.wires[size_t(x)].alive) {
            takeOut(x);
            for (int e : m_.tris[size_t(t)].e) hist_[li, e] += kHist;
          }
      }
      for (int cid : cids) relieve(li, s_.crossings[size_t(cid)].edge, net);
      for (int v : {s_.wires[wi].v0, s_.wires[wi].v1})  // a via takes room on every layer
        if (v >= 0 && s_.viaNet[size_t(v)] == net)
          for (int l = 0; l < NL_; ++l)
            for (int e : vertEdges_[size_t(v)]) relieve(l, e, net);
    }
    open[size_t(j)] = partsOf(j).count - 1;
    for (int x : settle()) enqueue(x);
    if (const int now = total(); now < least) {
      least = now;
      best = snapshot();
      last = step;
    }
    if (step - last > kStill * jobs_.size()) break;
  }
  const int over = countOverflow();
  greed_ = 1;
  making_ = false;
  restore(std::move(best));
  softPlanar_ = false;
  crossPenalty_ = 0;
  hardCap_ = true;
  // What is still open is laid where there is room left, and is told to be open where there is none.
  int left = 0;
  for (int j = 0; j < int(jobs_.size()); ++j) {
    s_.failed[size_t(j)].clear();
    if (partsOf(j).count > 1) completeJob(j);
    left += int(s_.failed[size_t(j)].size());
  }
  leftOpen_.clear();
  for (const auto& f : s_.failed) leftOpen_.push_back(int(f.size()));
  if (afresh) hist_ = Grid<double>(hist_.rows(), hist_.cols());
  res_.log.push_back(std::format("making room: {} connection(s) open -> {} -> {}, {} step(s), {} wire(s) taken out, {} net(s) waiting; {} overflowed edges (at the end of it {}), {} crossings; {:.1f} s",
                                 open0, least, left, step, ripped, queue.size(), countOverflow(), over, countCrossings(nullptr),
                                 std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count()));
}

int Router::placeEdgeVia(int e, double f) {
  int U = m_.edges[e].v[0], W = m_.edges[e].v[1];
  int tOld[2] = {m_.edges[e].t[0], m_.edges[e].t[1]};
  Vec2 p = edgePoint(e, f);
  // Chords of both triangles, on every layer, with their geometry and global ends.
  struct Old {
    int li, t;
    Chord ch;
    Vec2 a, c;
    bool av, cv;
    int aid, acid, cid_, ccid;
  };
  std::vector<Old> olds;
  for (int t : tOld) {
    if (t < 0) continue;
    for (int li = 0; li < NL_; ++li)
      for (const Chord& ch : s_.chords[li, t])
        olds.push_back({li, t, ch, endPoint(li, t, ch.a), endPoint(li, t, ch.b), ch.a.vertex, ch.b.vertex,
                        ch.a.vertex ? m_.tris[t].v[ch.a.local] : m_.tris[t].e[ch.a.local], ch.a.cid,
                        ch.b.vertex ? m_.tris[t].v[ch.b.local] : m_.tris[t].e[ch.b.local], ch.b.cid});
    for (int li = 0; li < NL_; ++li) s_.chords[li, t].clear();
  }
  // The crossings of e by the half they fall on; positions re-measured along each half.
  std::vector<std::vector<int>> keep(NL_), moved(NL_);
  for (int li = 0; li < NL_; ++li)
    for (int cid : s_.cross[li, e]) {
      Crossing& c = s_.crossings[cid];
      if (c.f < f) {
        c.f = f > 0 ? c.f / f : 0;
        keep[li].push_back(cid);
      } else {
        c.f = f < 1 ? (1 - c.f) / (1 - f) : 0;
        moved[li].push_back(cid);
      }
    }
  int eVW = -1;
  int v = m_.splitEdge(e, p, VKind::ViaSite, &eVW);
  edgeSplits_[e] = {eVW, f};
  meshGrew();
  computeInterval(e);
  std::erase(vertEdges_[W], e);
  vertEdges_[v].push_back(e);
  const auto& parts = m_.verts[v].tris;
  for (size_t k = 0; k + 1 < parts.size(); k += 2) splits_[parts[k]] = {parts[k], parts[k + 1]};
  s_.viaNet[v] = net_;
  vshape_[v] = Shape::circle(p, viaR_);
  for (int x : vertEdges_[v]) computeInterval(x);  // the via's copper shortens its edges
  for (int li = 0; li < NL_; ++li) {
    s_.cross[li, e] = keep[li];
    r::reverse(moved[li]);  // the new half runs from W: the far crossings come first
    for (int cid : moved[li]) s_.crossings[cid].edge = eVW;
    s_.cross[li, eVW] = moved[li];
    recomputeUse(li, e);
    recomputeUse(li, eVW);
    hist_[li, eVW] = hist_[li, e];
  }
  // The old chords again through the parts they pass now; ends on the split edge follow their
  // crossing. Chords of one wire in one triangle in wire order, re-laid from the last backwards.
  struct Job {
    size_t old;
    size_t pos;
  };
  std::map<std::pair<int, int>, std::vector<Job>> perWire;
  for (size_t i = 0; i < olds.size(); ++i) perWire[{olds[i].ch.wire, olds[i].t}].push_back({i, 0});
  std::vector<Job> jobs;
  for (auto& [key, list] : perWire) {
    const Wire& w = s_.wires[key.first];
    int t = key.second;
    auto rank = [&](const Job& j) {
      const Old& o = olds[j.old];
      if (o.av) return -1L;
      return long(r::find(w.cids, o.acid) - w.cids.begin());
    };
    r::sort(list, {}, rank);
    (void)t;
    (void)w;
    for (size_t k = 0; k < list.size(); ++k) list[k].pos = k;  // k-th chord of the wire in this triangle
    for (auto& j : list | v::reverse) jobs.push_back(j);
  }
  auto edgeOf = [&](int id, int cid) { return (!moved.empty() && cid >= 0 && s_.crossings[cid].edge == eVW) ? eVW : id; };
  for (const Job& j : jobs) {
    const Old& o = olds[j.old];
    End a{o.av, o.av ? o.aid : edgeOf(o.aid, o.acid), o.acid}, c{o.cv, o.cv ? o.cid_ : edgeOf(o.cid_, o.ccid), o.ccid};
    int cidAfter = o.av ? -1 : o.acid;
    auto& wt = s_.wires[o.ch.wire].tris;
    // The occurrence of the triangle this chord stands for, as the list is now (later chords of the
    // same wire were re-laid already and may have grown the list behind this one).
    std::vector<size_t> occ;
    for (size_t k = 0; k < wt.size(); ++k)
      if (wt[k] == o.t) occ.push_back(k);
    size_t pos = j.pos < occ.size() ? occ[j.pos] : wt.size();
    if (pos < wt.size() && wt[pos] == o.t) wt.erase(wt.begin() + long(pos));
    std::vector<int> made;
    addChordWalk(o.li, o.ch.wire, o.t, a, o.a, c, o.c, &cidAfter, &made);
    auto& wt2 = s_.wires[o.ch.wire].tris;
    wt2.erase(wt2.end() - long(made.size()), wt2.end());
    wt2.insert(wt2.begin() + long(std::min(pos, wt2.size())), made.begin(), made.end());
  }
  return v;
}

// An edge via nothing uses any more: the edge is merged back, its crossings re-measured on the
// whole edge, the chords of the four parts re-localised in the two triangles. Needs the two edges
// to the opposite vertices free of crossings (nothing passes between the parts) and no chord
// ending at the via.
void Router::unsplitEdgeIfClean(int v) {
  const MVertex& V = m_.verts[v];
  if (V.kind != VKind::ViaSite || (V.tris.size() != 4 && V.tris.size() != 2)) return;
  int e = std::min(m_.tris[V.tris[0]].e[2], m_.tris[V.tris[1]].e[2]), eVW = std::max(m_.tris[V.tris[0]].e[2], m_.tris[V.tris[1]].e[2]);
  if (e < 0 || m_.edges[e].v[1] != v || m_.edges[eVW].v[1] != v) return;
  int U = m_.edges[e].v[0], W = m_.edges[eVW].v[0];
  for (int t : V.tris)
    for (int li = 0; li < NL_; ++li)
      for (const Chord& ch : s_.chords[li, t])
        if ((ch.a.vertex && m_.tris[t].v[ch.a.local] == v) || (ch.b.vertex && m_.tris[t].v[ch.b.local] == v)) return;
  for (int x : vertEdges_[v]) {
    if (x == e || x == eVW) continue;
    for (int li = 0; li < NL_; ++li)
      if (!s_.cross[li, x].empty()) return;
  }
  struct G {
    int li, wire, net, into;
    bool av, cv;
    int aid, acid, cid_, ccid;
  };
  std::vector<G> keep;
  std::vector<std::pair<int, int>> partOf;  // part -> merged triangle
  for (size_t k = 0; k + 1 < V.tris.size(); k += 2) {
    partOf.push_back({V.tris[k], V.tris[k]});
    partOf.push_back({V.tris[k + 1], V.tris[k]});
  }
  for (auto [t, into] : partOf)
    for (int li = 0; li < NL_; ++li)
      for (const Chord& ch : s_.chords[li, t])
        keep.push_back({li, ch.wire, ch.net, into, ch.a.vertex, ch.b.vertex,
                        ch.a.vertex ? m_.tris[t].v[ch.a.local] : m_.tris[t].e[ch.a.local], ch.a.cid,
                        ch.b.vertex ? m_.tris[t].v[ch.b.local] : m_.tris[t].e[ch.b.local], ch.b.cid});
  double L = (P(W) - P(U)).len();
  double fv = L > 0 ? (P(v) - P(U)).len() / L : 0.5;
  std::vector<int> dead;
  for (int x : vertEdges_[v])
    if (x != e && x != eVW) dead.push_back(x);
  if (!m_.unsplitEdge(v)) return;
  for (auto [t, into] : partOf)
    for (int li = 0; li < NL_; ++li) s_.chords[li, t].clear();
  for (int li = 0; li < NL_; ++li) {
    auto& list = s_.cross[li, e];
    for (int cid : list) s_.crossings[cid].f *= fv;
    auto& ml = s_.cross[li, eVW];
    for (auto it = ml.rbegin(); it != ml.rend(); ++it) {
      Crossing& c = s_.crossings[*it];
      c.f = 1 - c.f * (1 - fv);
      c.edge = e;
      list.push_back(*it);
    }
    ml.clear();
    recomputeUse(li, e);
    s_.use[li, eVW] = EdgeUse{};
  }
  computeInterval(e);
  for (int x : dead) {
    for (auto& ve : vertEdges_) std::erase(ve, x);
  }
  std::erase(vertEdges_[W], eVW);
  vertEdges_[W].push_back(e);
  vertEdges_[v].clear();
  for (const G& g : keep) {
    auto fix = [&](int id, int cid, bool vertex) { return vertex ? id : (cid >= 0 && s_.crossings[cid].edge == e && id == eVW ? e : id); };
    End a = g.av ? End{true, m_.localVertex(g.into, g.aid), -1} : End{false, m_.localEdge(g.into, fix(g.aid, g.acid, false)), g.acid};
    End c = g.cv ? End{true, m_.localVertex(g.into, g.cid_), -1} : End{false, m_.localEdge(g.into, fix(g.cid_, g.ccid, false)), g.ccid};
    s_.chords[g.li, g.into].push_back({g.wire, g.net, a, c});
  }
  for (Wire& w : s_.wires)
    if (w.alive)
      for (int& t : w.tris)
        for (auto [part, into] : partOf)
          if (t == part) t = into;
}

// A via vertex nothing uses any more merges its three triangles back, so that the mesh does not
// fragment over the passes: no crossing on its edges on any layer, and no chord of its parts ends
// at it.
void Router::unsplitIfClean(int v) {
  const MVertex& V = m_.verts[v];
  // A ripped-up edge via stays in the mesh as a free site (XR_UNSPLIT merges it back): the mesh keeps
  // the places vias wanted, the history on their edges persists and the negotiation can converge.
  static const bool kUnsplit = std::getenv("XR_UNSPLIT") != nullptr;
  if (V.kind == VKind::ViaSite && (V.tris.size() == 4 || V.tris.size() == 2)) {
    if (kUnsplit) unsplitEdgeIfClean(v);
    return;
  }
  if (V.kind != VKind::ViaSite || V.tris.size() != 3) return;
  for (int t : V.tris)
    for (int li = 0; li < NL_; ++li)
      for (const Chord& ch : s_.chords[li, t])
        if ((ch.a.vertex && m_.tris[t].v[ch.a.local] == v) || (ch.b.vertex && m_.tris[t].v[ch.b.local] == v)) return;
  for (int e : vertEdges_[v])
    for (int li = 0; li < NL_; ++li)
      if (!s_.cross[li, e].empty()) return;
  // Chords of the parts, as global ends, to be re-localised in the merged triangle.
  struct G {
    int li, wire, net;
    bool av, cv;
    int aid, acid, cid_, ccid;
  };
  std::vector<G> keep;
  for (int t : V.tris)
    for (int li = 0; li < NL_; ++li)
      for (const Chord& ch : s_.chords[li, t])
        keep.push_back({li, ch.wire, ch.net, ch.a.vertex, ch.b.vertex, ch.a.vertex ? m_.tris[t].v[ch.a.local] : m_.tris[t].e[ch.a.local],
                        ch.a.cid, ch.b.vertex ? m_.tris[t].v[ch.b.local] : m_.tris[t].e[ch.b.local], ch.b.cid});
  int t1 = V.tris[0], t2 = V.tris[1], t3 = V.tris[2];
  if (!m_.unsplit(v)) return;
  for (int t : {t1, t2, t3})
    for (int li = 0; li < NL_; ++li) s_.chords[li, t].clear();
  for (const G& g : keep) {
    End a = g.av ? End{true, m_.localVertex(t1, g.aid), -1} : End{false, m_.localEdge(t1, g.aid), g.acid};
    End c = g.cv ? End{true, m_.localVertex(t1, g.cid_), -1} : End{false, m_.localEdge(t1, g.cid_), g.ccid};
    s_.chords[g.li, t1].push_back({g.wire, g.net, a, c});
  }
  for (Wire& w : s_.wires)
    if (w.alive)
      for (int& t : w.tris)
        if (t == t2 || t == t3) t = t1;
}

void Router::routeJob(int ji) {
  const NetJob& job = jobs_[ji];
  setNet(job.net);
  ++stamp_;
  targets_.clear();
  targetBox_ = BBox{};
  std::vector<char> done(job.pads.size(), 0);
  // A pad joins the tree with every pad the kept wires already connect it to.
  auto markJoined = [&](int pad) {
    addPadToTree(pad);
    const int cl = clusterOf(pad);
    for (size_t k = 0; k < job.pads.size(); ++k)
      if (!done[k] && (job.pads[k] == pad || (cl >= 0 && clusterOf(job.pads[k]) == cl))) {
        done[k] = 1;
        addPadToTree(job.pads[k]);
      }
  };
  markJoined(job.pads[0]);
  while (true) {
    // Unconnected pad closest to the tree.
    int pick = -1;
    double bd = std::numeric_limits<double>::max();
    for (size_t k = 0; k < job.pads.size(); ++k) {
      if (done[k]) continue;
      double d = heuristic(endPos(job.pads[k]));
      if (d < bd) { bd = d; pick = int(k); }
    }
    if (pick < 0) break;
    done[pick] = 1;
    int pad = job.pads[pick];
    startPad_ = pieceOf(pad) ? -1 : pad;
    // A pad already touching the tree (e.g. overlapping pads of the same net) needs no wire.
    bool touching = false;
    for (int k = 0; k < int(job.pads.size()) && !touching && !pieceOf(pad); ++k)
      if (k != pick && !pieceOf(job.pads[k]) && inTree(m_.padVerts[job.pads[k]][0]) &&
          padShape_[pad].distance(padShape_[job.pads[k]]) <= 0 &&
          (b_.pads[pad].copper & b_.pads[job.pads[k]].copper))
        touching = true;
    if (touching) {
      addPadToTree(pad);
      continue;
    }
    auto path = search(pad);
    if (!path && !pieceOf(pad) && !pieceOf(job.pads[0]) && std::getenv("XR_DEBUG5")) {
      const Pad& p = b_.pads[pad];
      std::println(stderr, "no path from {}-{} net {}", b_.components[p.component].ref, p.number, b_.nets[net_].name);
      for (int padX : {pad, job.pads[0]})
      for (int v : m_.padVerts[padX]) {
        std::println(stderr, " vertex {} kind {} at ({:.3f},{:.3f}) tris {}", v, int(m_.verts[v].kind), P(v).x / 1e6,
                     P(v).y / 1e6, m_.verts[v].tris.size());
        for (int t : m_.verts[v].tris)
          for (int i = 0; i < 3; ++i) {
            int e = m_.tris[t].e[i];
            bool blocked = false;
            double cost = crossCost(e, 0, blocked);
            double cu, cv;
            bool ou, ov;
            double free = freeLength(e, 0, net_, cu, ou, cv, ov);
            std::println(stderr, "   tri {} edge {} ({}-{}) free {:.3f} ends {}/{} blocked {} cost {:.2f} nb {} chords {} crossings {}",
                         t, e, m_.edges[e].v[0], m_.edges[e].v[1], free / 1e6, ou, ov, blocked, cost / 1e6, m_.tris[t].nb[i],
                         s_.chords[0, t].size(), s_.cross[0, e].size());
          }
      }
    }
    if (!path) {
      // Remember the failure with the nearest pad already in the tree for blocker analysis.
      int nearest = job.pads[0];
      double nd = std::numeric_limits<double>::max();
      for (int k = 0; k < int(job.pads.size()); ++k) {
        int q = job.pads[k];
        if (q == pad || !endInTree(q)) continue;
        double d = (endPos(q) - endPos(pad)).len();
        if (d < nd) { nd = d; nearest = q; }
      }
      s_.failed[ji].push_back({pad, nearest});
      if (std::getenv("XR_DEBUG5")) std::println(stderr, "FAILED job {} pad {}", ji, pad);
      continue;
    }
    std::vector<int> joined;
    commit(*path, joined);
    markJoined(pad);
    for (int p : joined) markJoined(p);
  }
  startPad_ = -1;
}

bool Router::edgeOverflow(int li, int e) const {
  const EdgeUse& u = s_.use[li, e];
  if (u.n == 0) return false;
  int net = s_.wires[s_.crossings[s_.cross[li, e].front()].wire].net;
  // Edges inside a pad of the crossing wires' own net carry no constraint (see crossCost).
  int pu = m_.verts[m_.edges[e].v[0]].pad, pv = m_.verts[m_.edges[e].v[1]].pad;
  if (pu >= 0 && pu == pv && b_.pads[pu].net == net) return false;
  double cu, cv;
  bool ou, ov;
  double free = freeLength(e, li, net, cu, ou, cv, ov);
  double need = u.sumW + (u.n - 1) * u.maxC + (ou ? std::max(cu, u.maxC) : 0) + (ov ? std::max(cv, u.maxC) : 0) +
                u.n * kRealizeMargin;
  return need > free + 1;
}

int Router::countOverflow() const {
  int n = 0;
  for (int li = 0; li < NL_; ++li)
    for (int e = 0; e < int(m_.edges.size()); ++e)
      if (edgeOverflow(li, e)) ++n;
  return n;
}

// Nets whose wires cross the straight line of a failed connection.
std::vector<int> Router::blockersOf(int ji) const {
  std::flat_map<int, int> count;  // net -> crossings on the corridor
  for (auto [pa, pb] : s_.failed[ji]) {
    Vec2 a = endPos(pa), c = endPos(pb);
    for (auto [e, me] : v::enumerate(m_.edges)) {
      if (me.v[0] < 0 || !segmentsIntersect(a, c, P(me.v[0]), P(me.v[1]))) continue;
      for (int li = 0; li < NL_; ++li)
        for (int cid : s_.cross[li, e]) {
          int net = s_.wires[s_.crossings[cid].wire].net;
          if (net != jobs_[ji].net) count[net]++;
        }
    }
  }
  std::vector<std::pair<int, int>> v(count.begin(), count.end());
  r::sort(v, std::greater{}, &std::pair<int, int>::second);
  if (v.size() > 6) v.resize(6);
  return v | v::keys | r::to<std::vector>();
}

std::vector<Vec2> Router::sketchPoints(const Wire& w) const {
  std::vector<Vec2> pts{w.v0 >= 0 ? P(w.v0) : crossingPoint(w.li, s_.crossings[w.c0].edge, w.c0)};
  for (int cid : w.cids) pts.push_back(crossingPoint(w.li, s_.crossings[cid].edge, cid));
  pts.push_back(w.v1 >= 0 ? P(w.v1) : crossingPoint(w.li, s_.crossings[w.c1].edge, w.c1));
  return pts;
}

void Router::showSketch(const std::string& stage, bool realised) {
  if (!o_.sketch) return;
  auto now = std::chrono::steady_clock::now();
  if (!realised && now - lastSketch_ < std::chrono::duration<double>(o_.sketchInterval)) return;
  lastSketch_ = now;
  auto sk = std::make_shared<RouteSketch>();
  sk->stage = stage;
  sk->tracks = b_.tracks;
  sk->vias = b_.vias;
  sk->zones = b_.zones;
  if (!realised) {
    for (const Wire& w : s_.wires) {
      if (!w.alive || !w.complete()) continue;
      std::vector<Vec2> pts = sketchPoints(w);
      for (auto [a, c] : pts | v::adjacent<2>) {
        Track t;
        t.a = Point(a);
        t.b = Point(c);
        t.width = w.width;
        t.layer = layers_[w.li];
        t.net = w.net;
        sk->tracks.push_back(t);
      }
      if (w.c1 >= 0) {
        const NetClass& nc = b_.classOf(w.net);
        sk->vias.push_back(Via{Point(crossingPoint(w.li, s_.crossings[w.c1].edge, w.c1)), nc.viaDiameter, nc.viaDrill,
                               b_.allCopperMask(), w.net, false});
      }
    }
    for (auto [vtx, net] : v::enumerate(s_.viaNet)) {
      if (net < 0) continue;
      const NetClass& nc = b_.classOf(net);
      sk->vias.push_back(Via{Point(P(int(vtx))), nc.viaDiameter, nc.viaDrill, b_.allCopperMask(), net, false});
    }
  }
  o_.sketch(std::move(sk));
}

std::vector<int> Router::realizeAll() {
  std::vector<RealWire> wires;
  realizedWires_.clear();
  std::vector<RealVia> vias;
  for (auto [wiIdx, w] : v::enumerate(s_.wires)) {
    if (!w.alive || !w.complete()) continue;
    realizedWires_.push_back(int(wiIdx));
    if (w.c1 >= 0) {  // the via the wire ends in (its twin wire starts there; listed once)
      const NetClass& nc = b_.classOf(w.net);
      vias.push_back({crossingPoint(w.li, s_.crossings[w.c1].edge, w.c1), w.net, nc.viaDiameter, nc.viaDrill});
      if (std::getenv("XR_VIADBG")) {
        int e = s_.crossings[w.c1].edge;
        Vec2 vp = vias.back().pos;
        std::print(stderr, "via net {} edge {} f {:.3f} at ({:.3f},{:.3f}) L {:.3f}:", b_.nets[w.net].name, e, s_.crossings[w.c1].f, vp.x / 1e6, -vp.y / 1e6,
                   (P(m_.edges[e].v[1]) - P(m_.edges[e].v[0])).len() / 1e6);
        for (int li = 0; li < NL_; ++li)
          for (int cid : s_.cross[li, e]) {
            const Crossing& c = s_.crossings[cid];
            std::print(stderr, " [L{} {} f {:.3f} w {:.2f}{} d {:.3f}]", li, b_.nets[s_.wires[c.wire].net].name, c.f, c.width / 1e6, c.via ? " VIA" : "",
                       (edgePoint(e, c.f) - vp).len() / 1e6);
          }
        std::println(stderr, "");
      }
    }
    RealWire rw;
    rw.net = w.net;
    rw.layer = layers_[w.li];
    rw.width = w.width;
    rw.widthMin = w.widthMin;
    rw.clearance = w.clr;
    // The sketch follows the chords through the triangle centroids: crossing points alone can be
    // collinear with pad centres (rows of THT pads), which is ambiguous for the realiser.
    auto centroid = [&](int t) {
      const MTri& T = m_.tris[t];
      return (P(T.v[0]) + P(T.v[1]) + P(T.v[2])) / 3.0;
    };
    std::vector<Vec2> pts = sketchPoints(w);
    // A waypoint per chord keeps the sketch inside its triangle: the chord's middle, nudged towards the
    // centroid (through the centroid itself the chords of one big triangle would all meet).
    for (size_t i = 0; i + 1 < pts.size(); ++i) {
      rw.sketch.push_back(pts[i]);
      if (i < w.tris.size()) {
        Vec2 mid = (pts[i] + pts[i + 1]) * 0.5;
        rw.sketch.push_back(mid + (centroid(w.tris[i]) - mid) * 0.05);
      }
    }
    rw.sketch.push_back(pts.back());
    wires.push_back(std::move(rw));
  }
  for (auto [v, net] : v::enumerate(s_.viaNet)) {
    if (net < 0) continue;
    const NetClass& nc = b_.classOf(net);
    vias.push_back({P(int(v)), net, nc.viaDiameter, nc.viaDrill});
  }
  size_t before = b_.tracks.size();
  if (std::getenv("XR_SKETCH")) {  // debug: emit the topological sketches instead of taut geometry
    for (auto& w : wires)
      for (auto [a, c] : w.sketch | v::adjacent<2>) {
        Track t;
        t.a = Point(a);
        t.b = Point(c);
        t.width = w.width;
        t.layer = w.layer;
        t.net = w.net;
        b_.tracks.push_back(t);
      }
    for (auto& v : vias) b_.vias.push_back(Via{Point(v.pos), v.diameter, v.drill, b_.allCopperMask(), v.net, false});
    return {};
  }
  RealizeOptions ro;
  ro.tracksAsObstacles = true;  // wires kept on the board
  // The realiser on the router's own mesh (XR_UNIMESH): consistent slots, but its bends around pad
  // centres and merged radii are not better yet; kept for the obstacle-only mesh to come.
  if (std::getenv("XR_UNIMESH")) ro.mesh = &m_;
  auto st = realize(b_, wires, vias, ro);
  int narrowed = narrowToFit(b_, before);
  res_.vias = int(vias.size());
  res_.length = 0;
  for (size_t i = before; i < b_.tracks.size(); ++i) res_.length += b_.tracks[i].length();
  res_.log.push_back(std::format("realised {} wires ({} alive of {} total), {} arcs, {} narrowed crossings, {} tracks narrowed to fit, {} overflowed edges, {} apexes dropped, {} guard bends",
                                 st.wires, wires.size(), s_.wires.size(), st.arcs, st.narrowed, narrowed, st.overflowEdges, st.droppedApexes, st.guardBends));
  return st.trackWire;
}

std::vector<Router::Conflict> Router::checkRealized(size_t firstTrack, const std::vector<int>& trackWire) const {
  std::vector<Conflict> out;
  SpatialIndex idx;
  idx.build(b_);
  double maxClr = 0;
  maxClr = std::max(maxClr, double(b_.maxClearance()));
  std::set<std::pair<int, int>> seen;
  for (size_t ti = firstTrack; ti < b_.tracks.size(); ++ti) {
    const Track& t = b_.tracks[ti];
    int wa = trackWire[ti - firstTrack];
    ItemRef me{ItemType::Track, int(ti)};
    auto shapes = itemShapes(b_, me);
    BBox bb;
    for (auto& s : shapes) bb.add(s.bbox());
    idx.query(bb.inflated(maxClr), LayerMask(1) << t.layer, [&](ItemRef o) {
      if (o == me) return;
      int on = itemNet(b_, o);
      if (on == t.net || o.type == ItemType::Zone) return;
      int wb = -1;  // -1: a static obstacle, kept wires among them
      if (o.type == ItemType::Track && o.index >= int(firstTrack)) {
        wb = trackWire[o.index - firstTrack];
        if (wb < wa) return;  // each wire pair once
      }
      double req = requiredClearance(b_, t.net, on, LayerMask(1) << t.layer);
      for (auto& s1 : shapes)
        for (auto& s2 : itemShapes(b_, o))
          if (s1.distance(s2) < req - 1) {
            if (seen.insert({wa, wb >= 0 ? wb : -1 - o.index}).second)
              out.push_back({(s1.center() + s2.center()) * 0.5, wa, wb});
            return;
          }
    });
  }
  // Too near the edge of the board, or in a keepout.
  DrcOptions d;
  d.unconnected = d.widths = false;
  std::set<int> told;
  for (const DrcViolation& x : runDrc(b_, d))
    if ((x.type == DrcViolation::Type::Edge || x.type == DrcViolation::Type::Keepout) && x.a.type == ItemType::Track && x.a.index >= int(firstTrack))
      if (const int wa = trackWire[size_t(x.a.index) - firstTrack]; told.insert(wa).second) out.push_back({x.pos, wa, -1});
  return out;
}

int Router::penalizeAround(int wire, Vec2 pos, double radius) {
  const Wire& w = s_.wires[realizedWires_[wire]];
  int n = 0;
  for (int t : w.tris)
    for (int e : m_.tris[t].e) {
      Vec2 mid = (P(m_.edges[e].v[0]) + P(m_.edges[e].v[1])) * 0.5;
      if ((mid - pos).len() < radius) {
        hist_[w.li, e] += 2.0;
        ++n;
      }
    }
  return n;
}

// The wires drawn tight, and the conflicts the capacity of the edges did not foresee settled. First by rounds: the wires
// of a conflict are taken out, the places get dearer, and room is made for them anew. Then one wire of each conflict is
// taken out and laid where there is room, the others as they are; and a wire that finds none without a violation is
// left open: it is told of, and is less to mend by hand than what it would cross. The best drawing is kept.
void Router::settleGeometry() {
  constexpr int kPatience = 2;  // rounds without a gain
  constexpr int kAlone = 4;     // times one wire of each conflict is laid again
  const size_t tracks0 = b_.tracks.size(), vias0 = b_.vias.size();
  std::vector<int> jobOf(b_.nets.size(), -1);
  for (auto [j, job] : v::enumerate(jobs_)) jobOf[size_t(job.net)] = int(j);
  std::vector<Conflict> conflicts;
  auto draw = [&] {
    b_.tracks.resize(tracks0);
    b_.vias.resize(vias0);
    const std::vector<int> trackWire = realizeAll();
    conflicts = checkRealized(tracks0, trackWire);
  };
  auto open = [&] { return r::fold_left(s_.failed | v::transform([](const auto& f) { return f.size(); }), 0uz, std::plus{}); };
  std::optional<Full> best;
  size_t least = 0;  // of the best: the conflicts and the open connections
  bool drawn = false;  // the best is what is drawn
  auto better = [&](const char* what, int round) {
    res_.log.push_back(std::format("{} {}: {} conflict(s), {} failed", what, round, conflicts.size(), open()));
    showSketch(std::format("{} {}", what, round), true);
    const size_t score = conflicts.size() + open();
    drawn = !best || score < least || (score == least && conflicts.empty());
    if (drawn) best = snapshot(), least = score;
    return drawn;
  };
  auto wireOf = [&](int realized) { return realizedWires_[size_t(realized)]; };
  auto dearer = [&] {
    for (const Conflict& c : conflicts)
      for (int w : {c.wireA, c.wireB})
        if (w >= 0) penalizeAround(w, c.pos, 2.5 * kNmPerMm);
  };
  presFac_ = 8;
  draw();
  better("geometry round", 0);
  for (int round = 1, last = 0; round <= o_.maxPasses && round - last <= kPatience && !conflicts.empty() && !cancelled(); ++round) {
    dearer();
    std::flat_set<int> nets;
    for (const Conflict& c : conflicts)
      for (int w : {c.wireA, c.wireB})
        if (w >= 0 && s_.wires[size_t(wireOf(w))].alive) {
          nets.insert(s_.wires[size_t(wireOf(w))].net);
          removeWire(wireOf(w));
        }
    for (int n : nets) dropLoose(n);
    makeRoom(false);
    draw();
    if (better("geometry round", round)) last = round;
  }
  auto back = [&] {
    if (drawn) return;
    restore(Full(*best));
    draw();
    drawn = true;
  };
  back();
  for (int k = 0; k <= kAlone && !conflicts.empty() && !cancelled(); ++k) {
    if (k == kAlone) {
      back();
      if (conflicts.empty()) break;
    }
    dearer();
    // The wire of the most conflicts first, of equal ones the shorter, until none is left.
    std::flat_set<int> nets;
    while (!conflicts.empty()) {
      std::flat_map<int, int> count;
      for (const Conflict& c : conflicts)
        for (int w : {c.wireA, c.wireB})
          if (w >= 0) ++count[w];
      if (count.empty()) break;
      const int worst = r::max(count, {}, [&](const auto& x) { return std::pair(x.second, -long(s_.wires[size_t(wireOf(x.first))].cids.size())); }).first;
      nets.insert(s_.wires[size_t(wireOf(worst))].net);
      removeWire(wireOf(worst));
      std::erase_if(conflicts, [&](const Conflict& c) { return c.wireA == worst || c.wireB == worst; });
    }
    hardCap_ = true;
    for (int n : nets) {
      dropLoose(n);
      completeJob(jobOf[size_t(n)], k < kAlone);
    }
    draw();
    better("one of each", k + 1);
  }
  back();
}

// The nets one by one taken out and laid anew among the others as they all lie now, a via worth `viaWorth` mm of wire:
// what was laid early went round what is not there any more, or left the layer for a wire that has gone since. The new
// wires stay when they are cheaper, leave no more unconnected and overfill nothing.
void Router::cleanUp(double viaWorth) {
  viaCost_ = viaWorth;
  hardCap_ = true;
  hist_ = Grid<double>(hist_.rows(), hist_.cols());
  auto cost = [&](int net) {
    double c = 0;
    for (const Wire& w : s_.wires)
      if (w.alive && w.net == net)
        for (const auto pts = sketchPoints(w); size_t i : v::iota(1uz, pts.size())) c += (pts[i] - pts[i - 1]).len();
    return c + double(r::count(s_.viaNet, net)) * viaWorth * kUnit;
  };
  int overflow = countOverflow(), better = 0, tried = 0;
  const int vias0 = int(r::count_if(s_.viaNet, [](int n) { return n >= 0; }));
  for (int round = 0; round < 3 && !cancelled(); ++round) {
    int gained = 0;
    for (int j = 0; j < int(jobs_.size()) && !cancelled(); ++j) {
      const double was = cost(jobs_[j].net);
      const size_t failed = s_.failed[j].size();
      Full before = snapshot();
      ripup(j);
      routeJob(j);
      ++tried;
      if (o_.progress) o_.progress(j + 1, int(jobs_.size()), std::format("clean-up {}", round + 1));
      const int over = countOverflow();
      const bool fewerFailed = s_.failed[j].size() < failed;
      if (s_.failed[j].size() > failed || over > overflow || (!fewerFailed && over == overflow && cost(jobs_[j].net) > was - 0.05 * kUnit)) {
        restore(std::move(before));
        continue;
      }
      overflow = over;
      ++gained;
    }
    better += gained;
    if (!gained) break;
  }
  res_.log.push_back(std::format("clean-up: {} net(s) laid anew of {} tried, vias {} -> {}", better, tried, vias0,
                                 int(r::count_if(s_.viaNet, [](int n) { return n >= 0; }))));
  viaCost_ = o_.viaCost;
}

// The finals on the topological model, as F6 and F7 have them: the wires re-laid by shorter ways among one another, the
// vias not needed gone, the rest moved, and the wires re-laid once more round where the vias are now. The wires of the
// nets not routed here are fixed meanwhile.
void Router::finishOnModel() {
  Topology::assignIds(b_);
  std::unordered_set<uint32_t> held;  // fixed for the time being only
  std::vector<char> routed(b_.nets.size(), 0);
  for (const auto& j : jobs_) routed[size_t(j.net)] = 1;
  auto hold = [&](auto& items) {
    for (auto& x : items)
      if ((x.net < 0 || !routed[size_t(x.net)]) && !std::exchange(x.locked, true)) held.insert(x.id);
  };
  hold(b_.tracks);
  hold(b_.vias);
  std::vector<int> nets;
  for (const auto& j : jobs_) nets.push_back(j.net);
  auto conflicts = [&] {
    DrcOptions d;
    d.unconnected = d.widths = false;
    return runDrc(b_, d).size();
  };
  // The wires in violation look for a path round the copper as it lies, over the whole board if need be.
  auto repair = [&] {
    const size_t was = conflicts();
    if (!was) return;
    RefineOptions o;
    o.cancel = o_.cancel;
    o.progress = o_.progress;
    o.nets = nets;
    o.layers.assign(layers_.begin(), layers_.end());
    const RefineResult r = refine(b_, o);
    res_.log.push_back(std::format("refined: {} wire(s) re-laid, {} repaired, {} moved to another layer, {} via(s) removed; DRC {} -> {}", r.improved,
                                   r.repaired, r.layerChanges, r.viasRemoved, was, conflicts()));
    showSketch("refined", true);
  };
  Topology t;
  auto done = [&](const char* what, const auto& r) {
    res_.log.push_back(r.drawn ? std::format("{}: conflicts {} -> {}, length {:.1f} -> {:.1f} mm, {} vias", what, r.conflictsBefore, r.conflictsAfter,
                                             r.lengthBefore / 1e6, r.lengthAfter / 1e6, b_.vias.size())
                               : std::format("{}: stopped by {} violation(s) of the model", what, r.violations.size()));
    showSketch(what, true);
    return r.drawn;
  };
  auto relay = [&] {
    RefineModelOptions o;
    o.cancel = o_.cancel;
    if (o_.progress) o_.progress(0, 0, "re-laying");
    return done("re-laid", refineModel(b_, t, o));
  };
  auto move = [&] {
    OptimizeModelOptions o;
    o.cancel = o_.cancel;
    if (o_.progress) o_.progress(0, 0, "moving the vias");
    return done("moved", optimizeModel(b_, t, o));
  };
  auto onModel = [&] {
    Topology::assignIds(b_);
    t = {};
    t.build(b_);
    if (o_.refine && !relay()) return false;
    if (o_.optimizeIterations > 0 && !cancelled()) {
      if (!move()) return false;
      if (o_.refine && !cancelled()) relay();
    }
    return true;
  };
  bool fit = onModel();
  if (!fit && o_.refine && !cancelled()) {  // wires crossing or run through a pad: repaired on the copper, and again
    repair();
    fit = onModel();
  }
  if (!fit && o_.optimizeIterations > 0 && !cancelled()) {  // no model to be had of it: the vias moved on the copper
    OptimizeOptions o;
    o.iterations = o_.optimizeIterations;
    o.nets = nets;
    o.cancel = o_.cancel;
    o.progress = o_.progress;
    const auto r = optimize(b_, o);
    res_.log.push_back(std::format("optimised: {} via move(s), conflicts {} -> {}, length {:.1f} -> {:.1f} mm", r.viaMoves, r.conflictsBefore,
                                   r.conflictsAfter, r.lengthBefore / 1e6, r.lengthAfter / 1e6));
  }
  if (o_.refine && !cancelled()) repair();
  auto release = [&](auto& items) {
    for (auto& x : items)
      if (held.contains(x.id)) x.locked = false;
  };
  release(b_.tracks);
  release(b_.vias);
  res_.vias = int(b_.vias.size());
  res_.length = r::fold_left(b_.tracks | v::transform(&Track::length), 0.0, std::plus{});
}

RouterResult Router::run() {
  auto t0 = std::chrono::steady_clock::now();
  // What is not to be routed stays on the board as it is and is copper to route round: the locked tracks, the
  // flexibly fixed nets (their topology is fixed: they are neither re-routed nor finished) and the nets whose
  // «Трассировать» is off; when only some nets were asked for, all the others.
  std::vector<char> asked(b_.nets.size(), o_.nets.empty());
  for (const std::string& name : o_.nets)
    if (int n = b_.findNet(name); n >= 0) asked[size_t(n)] = 1;
  auto stays = [&](int net) {
    if (net < 0) return !o_.nets.empty();
    return b_.nets[size_t(net)].flexFixed || !b_.nets[size_t(net)].route || !asked[size_t(net)];
  };
  if (o_.ripupExisting) {
    // The fanouts that stand unused are not routing to be made anew: they are what the routing is to start from.
    std::vector<char> fanTrack(b_.tracks.size(), 0), fanVia(b_.vias.size(), 0);
    if (o_.useFanouts)
      for (const FanoutRef& f : findFanouts(b_)) {
        fanVia[size_t(f.via)] = 1;
        for (int ti : f.tracks) fanTrack[size_t(ti)] = 1;
      }
    std::vector<char> goes(b_.tracks.size(), 0);
    std::set<int, std::greater<>> zipsGone, serpsGone;
    for (size_t i = 0; i < b_.tracks.size(); ++i) {
      const Track& t = b_.tracks[i];
      if (fanTrack[i] || t.locked || stays(t.net)) continue;
      goes[i] = 1;
      if (t.zip >= 0) zipsGone.insert(t.zip);
      if (t.serp >= 0) serpsGone.insert(t.serp);
    }
    // A zipped section or a serpent that loses a piece is none any more (the last first: those behind move down).
    for (int z : zipsGone) b_.removeZip(z);
    for (int s : serpsGone) b_.removeSerpent(s);
    size_t ti = 0, vi = 0;
    std::erase_if(b_.tracks, [&](const Track&) { return goes[ti++] != 0; });
    std::erase_if(b_.vias, [&](const Via& v) { return !fanVia[vi++] && !v.locked && !stays(v.net); });
  }
  int clearedZones = 0;
  for (auto& z : b_.zones)
    if (!z.filled.empty() && !z.alwaysCopper()) { z.filled.clear(); ++clearedZones; }
  if (clearedZones && !o_.fillZones)
    res_.log.push_back(std::format("{} zone fill(s) cleared (refill in the source CAD)", clearedZones));
  setup();
  res_.log.push_back(std::format("mesh: {} vertices, {} triangles, {} edges; {} layers; {} nets",
                                 m_.verts.size(), m_.tris.size(), m_.edges.size(), NL_, jobs_.size()));
  size_t verts0 = m_.verts.size();

  std::optional<Full> best;
  int bestScore = std::numeric_limits<int>::max();
  std::vector<int> queue(jobs_.size());
  r::iota(queue, 0);
  int maxPasses = std::max(1, o_.maxPasses);
  bool soft = o_.softPlanarity && maxPasses > 2;
  // Soft passes first (everything routes, conflicts negotiated), then hard passes (planar, within
  // capacity) that rip up and repair what is left; the last pass also enforces capacity strictly.
  int softPasses = soft ? std::max(1, maxPasses * 3 / 5) : 0;
  for (int pass = 0; pass < maxPasses && !cancelled(); ++pass) {
    presFac_ = std::min(64.0, std::pow(2.0, pass < softPasses ? pass : pass - softPasses));
    // The last pass enforces capacity strictly, first come first served. XR_HARD=<n> makes the last n
    // passes hard: the later ones rip up the blockers of what failed and try again — more connections
    // (Placement 270/270, Arcs 209 vs 204) at the price of conflicts (MinVia 5 → 16), so one by default.
    static const int kHardEnv = std::getenv("XR_HARD") ? std::atoi(std::getenv("XR_HARD")) : 0;
    int hardPasses = maxPasses > 1 ? std::clamp(kHardEnv > 0 ? kHardEnv : 1, 1, maxPasses - 1) : 0;
    hardCap_ = pass >= maxPasses - hardPasses;
    softPlanar_ = pass < softPasses;
    crossPenalty_ = 5 * kUnit * presFac_;  // a crossing costs like 5 mm of track, doubling each pass
    if (pass > 0) {
      std::vector<char> pick(jobs_.size(), 0);
      std::flat_map<int, int> jobOfNet;
      for (auto [j, job] : v::enumerate(jobs_)) jobOfNet[job.net] = int(j);
      // Nets whose chords cross: ripped up, and the triangles where it happened get history cost.
      std::vector<char> crossNets(b_.nets.size(), 0);
      if (countCrossings(&crossNets) > 0) {
        for (int li = 0; li < NL_; ++li)
          for (int t = 0; t < int(m_.tris.size()); ++t) {
            const auto& chs = s_.chords[li, t];
            bool crossed = false;
            for (size_t i = 0; i < chs.size() && !crossed; ++i)
              for (size_t k = i + 1; k < chs.size() && !crossed; ++k) {
                if (chs[i].net == chs[k].net) continue;
                double a = endCoord(li, t, chs[i].a), bq = endCoord(li, t, chs[i].b);
                double c = endCoord(li, t, chs[k].a), d = endCoord(li, t, chs[k].b);
                double lo = std::min(a, bq), hi = std::max(a, bq);
                crossed = (lo < c && c < hi) != (lo < d && d < hi);
              }
            if (crossed)
              for (int e : m_.tris[t].e) hist_[li, e] += kCrossHistory;
          }
        for (int n = 0; n < int(crossNets.size()); ++n)
          if (crossNets[n] && jobOfNet.contains(n)) pick[jobOfNet[n]] = 1;
      }
      for (int li = 0; li < NL_; ++li)
        for (int e = 0; e < int(m_.edges.size()); ++e) {
          if (!edgeOverflow(li, e)) continue;
          hist_[li, e] += 0.5;
          for (int cid : s_.cross[li, e]) pick[jobOfNet[s_.wires[s_.crossings[cid].wire].net]] = 1;
        }
      std::vector<int> failedJobs;
      for (int j = 0; j < int(jobs_.size()); ++j)
        if (!s_.failed[j].empty()) {
          failedJobs.push_back(j);
          for (int net : blockersOf(j)) pick[jobOfNet[net]] = 1;
        }
      queue = failedJobs;
      for (int j = 0; j < int(jobs_.size()); ++j)
        if (pick[j] && !r::contains(queue, j)) queue.push_back(j);
      if (queue.empty()) break;
      // A different order every pass: with a fixed order the same net encloses the same pins again.
      if (soft) {
        std::mt19937 rng(unsigned(pass) * 7919u);
        std::shuffle(queue.begin() + long(failedJobs.size()), queue.end(), rng);
      }
    }
    // All picked nets are ripped up first, then re-laid in a shuffled order. XR_RIPONE: PathFinder's
    // way, one net ripped up right before it is re-laid so that it sees the others as they lie; measured
    // worse here (Arcs 216 vs 90 violations: every net detours around all the others, the wires come out
    // 20 % longer with more vias) — the overflow swings either way (Arcs: 327, 166, 166, 103, 285 edges
    // over six passes), a history proportional to the overflow does not settle it either.
    static const bool kRipOne = std::getenv("XR_RIPONE") != nullptr;
    if (!kRipOne)
      for (int j : queue) ripup(j);
    int done = 0;
    for (int j : queue) {
      if (cancelled()) break;
      if (kRipOne) ripup(j);
      routeJob(j);
      if (o_.progress) o_.progress(++done, int(queue.size()), std::format("pass {}", pass + 1));
      showSketch(std::format("pass {}", pass + 1), false);
    }
    int fails = 0;
    for (auto& f : s_.failed) fails += int(f.size());
    int over = countOverflow();
    int crossings = soft || std::getenv("XR_CHECK") ? countCrossings(nullptr) : 0;
    checkState("pass");
    int score = 3 * fails + over + crossings;  // a failed connection costs more than an overflowed edge
    if (std::getenv("XR_OVFEDGES")) {
      std::vector<std::pair<double, int>> worst;  // (over, edge)
      for (int li = 0; li < NL_; ++li)
        for (int e = 0; e < int(m_.edges.size()); ++e)
          if (edgeOverflow(li, e)) {
            const EdgeUse& u = s_.use[li, e];
            double cu, cv;
            bool ou, ov;
            double free = freeLength(e, li, s_.wires[s_.crossings[s_.cross[li, e].front()].wire].net, cu, ou, cv, ov);
            double need = u.sumW + (u.n - 1) * u.maxC + (ou ? std::max(cu, u.maxC) : 0) + (ov ? std::max(cv, u.maxC) : 0);
            worst.push_back({need - free, e * NL_ + li});
          }
      r::sort(worst, std::greater{});
      for (size_t i = 0; i < worst.size() && i < 8; ++i) {
        int e = worst[i].second / NL_, li = worst[i].second % NL_;
        const MEdge& me = m_.edges[e];
        const EdgeUse& u = s_.use[li, e];
        std::println(stderr, "  ovf edge {} L{} len {:.2f} over {:.2f} wires {} sumW {:.2f} ends kind {}/{} viaNet {}/{}", e, li,
                     (P(me.v[1]) - P(me.v[0])).len() / 1e6, worst[i].first / 1e6, u.n, u.sumW / 1e6, int(m_.verts[me.v[0]].kind),
                     int(m_.verts[me.v[1]].kind), s_.viaNet[me.v[0]], s_.viaNet[me.v[1]]);
      }
    }
    res_.log.push_back(std::format("pass {}: rerouted {} nets, {} failed connections, {} overflowed edges, {} crossings (present x{})",
                                   pass + 1, queue.size(), fails, over, crossings, presFac_));
    if (std::getenv("XR_VIASTATS")) {
      res_.log.push_back(std::format("  via spots: {} asked, refused: {} blocked, {} vertex obstacles, {} copper, {} vias near, {} keepout, {} chords",
                                     viaStats_[0], viaStats_[1], viaStats_[2], viaStats_[3], viaStats_[4], viaStats_[5], viaStats_[6]));
      viaStats_ = {};
    }
    if (score < bestScore) {
      bestScore = score;
      best = snapshot();
    }
    if (score == 0) break;
  }
  if (best) restore(std::move(*best));
  res_.log.push_back(std::format("mesh after routing: {} vertices ({} added for vias)", m_.verts.size(), m_.verts.size() - verts0));
  softPlanar_ = false;
  crossPenalty_ = 0;
  makeRoom(true);
  if (NL_ > 1 || r::any_of(s_.failed, [](const auto& f) { return !f.empty(); })) cleanUp(kCleanUpVia * o_.viaCost);
  for (auto [v, vn] : v::enumerate(s_.viaNet))
    if (m_.verts[v].kind == VKind::ViaSite)
      vshape_[v] = Shape::circle(P(int(v)), vn >= 0 ? b_.classOf(vn).viaDiameter / 2.0 : 0.0);
  res_.cancelled = cancelled();

  if (!std::getenv("XR_SKETCH") && !std::getenv("XR_NOFEEDBACK"))
    settleGeometry();
  else
    realizeAll();
  showSketch("realised", true);
  // (No net to route: the lists of nets of the finals would be empty, which is every net.)
  if ((o_.optimizeIterations > 0 || o_.refine) && !jobs_.empty() && !cancelled() && !std::getenv("XR_SKETCH")) finishOnModel();
  if (o_.fillZones && !b_.zones.empty() && !std::getenv("XR_SKETCH")) {
    auto zs = xr::fillZones(b_);
    res_.log.push_back(std::format("poured {} zone(s): {} polygon(s)", zs.zones, zs.polygons));
    showSketch("poured", true);
  }
  int fails = 0;
  for (auto [j, f] : v::enumerate(s_.failed)) {
    fails += int(f.size());
    for (auto [pa, pb] : f)
      res_.log.push_back(std::format("failed: {} {} -> {}", b_.nets[jobs_[j].net].name, endName(pa), endName(pb)));
  }
  // The pieces the pour was to join, or a wire that came apart from its piece: what is on the board is what counts.
  if (!pieces_.empty() || !toPour_.empty()) {
    const Connectivity c = Connectivity::compute(b_);
    const std::flat_set<int> withPad(c.padCluster.begin(), c.padCluster.end());
    std::flat_map<int, std::set<int>> loose;  // net -> its clusters with no pad
    auto look = [&](const auto& items, const std::vector<int>& clusters) {
      for (auto [i, x] : v::enumerate(items))
        if (int cl = clusters[size_t(i)]; cl >= 0 && !withPad.contains(cl)) loose[x.net].insert(cl);
    };
    look(b_.tracks, c.trackCluster);
    look(b_.vias, c.viaCluster);
    std::flat_set<int> nets;
    for (const Piece& p : pieces_) nets.insert(p.net);
    for (const Piece& p : toPour_) nets.insert(p.net);
    for (int net : nets) {
      const auto it = loose.find(net);
      if (it == loose.end()) continue;
      const int left = int(r::count(toPour_, net, &Piece::net));
      if (left && !o_.fillZones) {
        res_.log.push_back(std::format("{}: {} kept piece(s) of copper left to the pour", b_.nets[size_t(net)].name, left));
        continue;
      }
      int told = 0;
      for (auto [j, f] : v::enumerate(s_.failed))
        if (jobs_[size_t(j)].net == net) told += int(r::count_if(f | v::keys, [&](int end) { return pieceOf(end) != nullptr; }));
      // (Of a net with no pads at all one of its pieces is what the others are to be joined to.)
      const int alone = r::any_of(b_.pads, [&](const Pad& p) { return p.net == net; }) ? 0 : 1;
      if (const int more = int(it->second.size()) - alone - told; more > 0) {
        res_.log.push_back(std::format("failed: {}: {} kept piece(s) of copper not joined", b_.nets[size_t(net)].name, more));
        res_.connections += more;
        fails += more;
      }
    }
  }
  res_.failed = fails;
  res_.routed = res_.connections - fails;
  res_.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  return res_;
}

}  // namespace

RouterResult routeBoard(Board& b, const RouterOptions& opt) {
  Router r(b, opt);
  return r.run();
}

}  // namespace xr::topo
