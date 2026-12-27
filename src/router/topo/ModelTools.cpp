#include "router/topo/ModelTools.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <print>
#include <cmath>
#include <map>
#include <optional>
#include <set>

#include "core/Connectivity.h"
#include "core/Prof.h"
#include "core/SpatialIndex.h"
#include "router/topo/ModelRefine.h"
#include "router/topo/ModelRelax.h"
#include "router/topo/ModelSimplify.h"
#include "router/topo/RealizerInput.h"
#include "topo/Capacity.h"
#include "topo/Flip.h"
#include "topo/Move.h"
#include "topo/Relay.h"
#include "core/Edit.h"
#include "core/Parallel.h"
#include "drc/Drc.h"
#include "geom/Geometry.h"

namespace xr::topo {

const SlotPoints::Edge& SlotPoints::of(const Topology& t, const LayerMesh& m, int e, const SlotPoints* was) {
  if (edges.size() < m.edges.size()) edges.resize(m.edges.size());
  Edge& x = edges[size_t(e)];
  if (x.at >= 0) return x;
  const xr::topo::Edge& E = m.edges[size_t(e)];
  const Vertex& U = m.verts[size_t(E.v[0])];
  const Vertex& V = m.verts[size_t(E.v[1])];
  x.v0 = E.v[0], x.v1 = E.v[1], x.along = E.along;
  x.p0 = U.p, x.p1 = V.p, x.c0 = t.owners[size_t(U.owner)].c, x.c1 = t.owners[size_t(V.owner)].c;
  x.at = int(wires.size());
  x.n = int(E.cross.size());
  for (int cid : E.cross) wires.push_back(t.crossings[size_t(cid)].wire);
  mid.resize(wires.size());
  // As it stood in the earlier drawing — the same ends where they were, the same wires in the same order: its
  // points are that drawing's (the capacity is a function of those alone while the rules stand).
  if (was && size_t(e) < was->edges.size()) {
    const Edge& y = was->edges[size_t(e)];
    if (y.at >= 0 && y.n == x.n && y.v0 == x.v0 && y.v1 == x.v1 && y.along == x.along && y.p0 == x.p0 && y.p1 == x.p1 && y.c0 == x.c0 && y.c1 == x.c1 &&
        std::equal(wires.begin() + x.at, wires.end(), was->wires.begin() + y.at)) {
      x.L = y.L;
      std::copy_n(was->mid.begin() + y.at, x.n, mid.begin() + x.at);
      return x;
    }
  }
  const EdgeCapacity cap = edgeCapacity(t, m, e);
  x.L = cap.L;
  for (int k = 0; k < x.n; ++k) mid[size_t(x.at + k)] = slotOf(cap, k).mid();
  return x;
}

RealWire sketchOf(const Board& b, const Topology& t, int wi, SlotPoints* slots, const SlotPoints* slotsWas, SketchKey* key, const RealWire* was,
                  const SketchKey* wasKey) {
  const Wire& w = t.wires[wi];
  const LayerMesh& m = *t.mesh(w.layer);
  RealWire r;
  r.net = w.net;
  r.layer = w.layer;
  r.width = w.width;
  r.widthMin = w.widthMin;
  r.clearance = w.clr;
  if (w.pair >= 0 && w.zip >= 0 && w.zip < int(b.zips.size())) {  // a pair's wire: drawn as its two conductors
    const ZippedWire& z = b.zips[size_t(w.zip)];
    r.zip = w.zip;
    r.condWidth = z.condWidth;
    r.netN = z.netN;
    r.pSide = z.pSide ? z.pSide : 1;
  }
  // The slot midpoints of the crossings; between two consecutive points (a slot point, an end) the chord
  // lies in one triangle of the mesh, and where it would cut the copper of one of that triangle's corners
  // (a wide pad, a wide angle: the slot points keep their distance along their edges, the chord between
  // them does not) it rounds that corner instead, at the wire's stack radius there or the copper's reach
  // plus the rule, whichever is more. The realiser reads the sketch against its own obstacles and would
  // take a chord through a pad for a wire laid through it.
  struct Pt {
    Vec2 p;
    int edge = -1;  // the crossed edge (-1: an end vertex, an exit point)
  };
  std::vector<Pt> pts;
  pts.push_back({m.verts[w.endVertex[0]].p});
  if (w.hasExit[0]) pts.push_back({w.exit[0]});
  for (int cid : w.cross) {
    const Crossing& c = t.crossings[cid];
    const Edge& E = m.edges[c.edge];
    int k = int(r::find(E.cross, cid) - E.cross.begin());
    double mid = 0, L = 1;
    if (slots) {
      const SlotPoints::Edge& x = slots->of(t, m, c.edge, slotsWas);
      mid = slots->mid[size_t(x.at + k)];
      L = x.L > 0 ? x.L : 1;
    } else {
      const EdgeCapacity cap = edgeCapacity(t, m, c.edge);
      mid = slotOf(cap, k).mid();
      L = cap.L > 0 ? cap.L : 1;
    }
    Vec2 U = m.verts[E.v[0]].p, V = m.verts[E.v[1]].p;
    pts.push_back({U + (V - U) * (mid / L), c.edge});
    if (key) key->insert(key->end(), {double(E.v[0]), double(E.v[1]), U.x, U.y, V.x, V.y});
  }
  if (w.hasExit[1]) pts.push_back({w.exit[1]});
  pts.push_back({m.verts[w.endVertex[1]].p});
  // What the sketch is made of: its points, and the corners of the triangles between them — the ends of the crossed
  // edges (an owner's copper goes where its vertex goes). The same as the earlier drawing's: that sketch.
  if (key) {
    key->insert(key->end(), {double(w.endVertex[0]), double(w.endVertex[1])});
    for (const Pt& q : pts) key->insert(key->end(), {q.p.x, q.p.y, double(q.edge)});
    if (was && wasKey && *wasKey == *key) {
      r.sketch = was->sketch;
      return r;
    }
  }
  auto triOf = [&](const Pt& x, const Pt& y, int endVertex) {  // the triangle the chord x -> y lies in
    if (x.edge < 0 && y.edge < 0) return -1;  // an end and its exit point
    if (x.edge >= 0 && y.edge >= 0) {
      const Edge& A = m.edges[x.edge];
      const Edge& B = m.edges[y.edge];
      for (int ta : A.t)
        if (ta >= 0 && (ta == B.t[0] || ta == B.t[1])) return ta;
      return -1;
    }
    const Edge& E = m.edges[x.edge >= 0 ? x.edge : y.edge];
    for (int ta : E.t)
      if (ta >= 0 && m.localVertex(ta, endVertex) >= 0) return ta;
    return -1;
  };
  for (size_t k = 0; k + 1 < pts.size(); ++k) {
    const Pt& x = pts[k];
    const Pt& y = pts[k + 1];
    r.sketch.push_back(x.p);
    int tri = triOf(x, y, k == 0 ? w.endVertex[0] : w.endVertex[1]);
    if (tri < 0) continue;
    for (int i = 0; i < 3; ++i) {
      int v = m.tris[tri].v[i];
      if (v == w.endVertex[0] || v == w.endVertex[1]) continue;
      const Owner& o = t.owners[m.verts[v].owner];
      if (t.own(m, v, w)) continue;
      Vec2 P = m.verts[v].p;
      const double rule = vertexClearance(t, m, v, w) + w.width / 2.0 + kRealizeMargin;
      const Shape shape = o.kind == Owner::Kind::Zone ? Shape::circle(P, 0) : o.shape;  // a zone's ring vertex: a bare point
      // Only where the chord comes within the rule of the vertex's copper. The stack radius is the
      // realiser's business: samples on it rounded neighbouring vertices into one another (a via row,
      // arcs of 2 mm overlapping, the sketch crossing itself).
      if (shape.distanceToSegment(x.p, y.p) >= rule) continue;
      // Along the copper's outline offset by the rule (a rectangle's corners rounded): a straight step
      // between two samples on it stays out of the copper.
      const Shape offset = shape.inflated(rule);
      Vec2 d1 = (x.p - P).normalized(), d2 = (y.p - P).normalized();
      double a1 = std::atan2(d1.y, d1.x), sweep = std::atan2(d1.cross(d2), d1.dot(d2));
      // Round the vertex on the side the chord passes it: the arc from d1 to d2 must go through the
      // direction of the chord's nearest point (the shorter way round may be the other side when the
      // chord nearly turns back on itself).
      {
        Vec2 foot = closestPointOnSegment(P, x.p, y.p);
        Vec2 df = foot - P;
        if (df.len() > 1 && shape.distance(foot) >= 0) {  // beside the copper; through it, the shorter way
          double af = std::atan2(df.y, df.x);
          double rel = sweep >= 0 ? normalizeAngle(af - a1) : normalizeAngle(a1 - af);  // in [0, 2 pi)
          // The foot at x itself comes out as 0 or as a hair under 2 pi: both are on the arc.
          if (rel > std::abs(sweep) + 1e-6 && rel < 2 * kPi - 1e-6) sweep += sweep >= 0 ? -2 * kPi : 2 * kPi;
        }
      }
      int n = std::max(1, int(std::ceil(std::abs(sweep) / (kPi / 12))));
      for (int s = 1; s < n; ++s) {
        double ang = a1 + sweep * (double(s) / n);
        Vec2 d{std::cos(ang), std::sin(ang)};
        r.sketch.push_back(P + d * offset.rayExit(P, d));
      }
      break;  // one corner per chord
    }
  }
  r.sketch.push_back(pts.back().p);
  return r;
}

namespace {
// The wires' forces by owner: the push at the bends, and the pull at the ends.
void forcesByOwner(const Topology& t, const std::vector<int>& chosen, RealizeStats& st) {
  st.ownerForce = st.ownerPush;
  for (int k = 0; k < int(chosen.size()) && k < int(st.endDir.size()); ++k)
    for (int end = 0; end < 2; ++end) {
      const int owner = t.wires[size_t(chosen[size_t(k)])].end[end];
      if (owner >= 0) st.ownerForce[owner] = st.ownerForce[owner] + st.endDir[size_t(k)][size_t(end)];
    }
}
}  // namespace

RealizeStats measureDrawing(const Board& b, const Topology& t, const ModelDrawing& drawing) {
  // (A dry emission writes nothing to the board and reads the input.)
  RealizeStats st = emitDrawn(const_cast<Board&>(b), drawing.wires, {}, drawing.opt, *drawing.in, drawing.drawn, RealizeStats{}, true);
  forcesByOwner(t, drawing.chosen, st);
  return st;
}

RealizeStats realizeFromModel(Board& b, const Topology& t, const std::vector<int>& chosen, const RealizeOptions& opt,
                              std::vector<RealWire>* wiresOut, ModelDrawing* keep, const ModelDrawing* from) {
  ProfScope pAll("realizeFromModel");
  std::vector<RealWire> wires;
  // The capacity of every crossed edge, found once: every wire's sketch asks for it at each of its crossings, and
  // the crossings below once more (an edge with five wires was packed six times a drawing).
  std::map<LayerId, SlotPoints> slotPoints;
  auto slotsWas = [&](LayerId layer) -> const SlotPoints* {
    if (!from) return nullptr;
    const auto it = from->slotPoints.find(layer);
    return it == from->slotPoints.end() ? nullptr : &it->second;
  };
  std::vector<SketchKey> sketchKeys;
  bool sameWires = false;  // `from` is a drawing of these wires (or of the first of them)
  {
    ProfScope p("realize prep: sketches");
    // A wire whose crossed edges and slots stand as in the drawing this one comes from has that drawing's sketch.
    // (`from` is of these wires or of the first of them: wires added to a model come after the others.)
    const size_t nWas = from ? from->chosen.size() : 0;
    sameWires = from && from->in && nWas <= chosen.size() && std::equal(from->chosen.begin(), from->chosen.end(), chosen.begin()) &&
                from->sketchKeys.size() == nWas && from->wires.size() == nWas;
    sketchKeys.resize(chosen.size());
    // The slot points of every edge the wires cross first (found as asked for, one after another), then the
    // sketches on all the threads: each reads the model and the points, and writes its own wire.
    for (int wi : chosen) {
      const Wire& w = t.wires[size_t(wi)];
      const LayerMesh& m = *t.mesh(w.layer);
      SlotPoints& sp = slotPoints[w.layer];
      const SlotPoints* was = slotsWas(w.layer);
      for (int cid : w.cross) sp.of(t, m, t.crossings[size_t(cid)].edge, was);
    }
    wires.resize(chosen.size());
    parallelFor(chosen.size(), [&](size_t k) {
      const LayerId layer = t.wires[size_t(chosen[k])].layer;
      const bool reuse = sameWires && k < nWas;
      wires[k] = sketchOf(b, t, chosen[k], &slotPoints.at(layer), slotsWas(layer), &sketchKeys[k], reuse ? &from->wires[k] : nullptr,
                          reuse ? &from->sketchKeys[k] : nullptr);
    });
  }
  if (wiresOut) *wiresOut = wires;
  auto inOwned = std::make_unique<RealizeInput>();
  RealizeInput& in = *inOwned;
  // No stubs out of narrow pads yet (XR_TOPO_STUBS=1 tries them): which of the model's crossings a stub
  // covers is not settled, and the wires of a fine-pitch row came out weaving (Arcs_master: 1500
  // violations against 25 without).
  if (std::getenv("XR_TOPO_STUBS")) {
    prepareStubs(b, wires, opt, in);
  } else {
    for (const RealWire& w : wires) in.sketches.push_back(w.sketch);
    in.stubs.assign(wires.size(), {});
    ProfScope p("realize prep: index");
    if (opt.region) in.oidx.build(b, *opt.region);
    else in.oidx.build(b);
    // A wire of an oval pad is laid from the pad's centre (TopoR: every wire ends at the centre of its pad):
    // the lead from the centre to the end vertex — the centre of the rounded end, the inner point of the
    // pattern — is drawn with the wire. It covers no crossing: the wire's crossings start beyond that vertex.
    for (size_t k = 0; k < wires.size(); ++k) {
      const Wire& w = t.wires[chosen[k]];
      const LayerMesh& m = *t.mesh(w.layer);
      for (int end = 0; end < 2; ++end) {
        const Owner& o = t.owners[w.end[end]];
        if (o.kind != Owner::Kind::Pad || o.shape.kind != Shape::Kind::Segment) continue;
        const Vec2 v = m.verts[w.endVertex[end]].p;
        if ((v - o.c).len() > 1) in.stubs[k][end] = Stub{o.c, v, v, true, 0};
      }
    }
  }
  const int NW = int(wires.size());
  if (std::getenv("XR_TOPO_DEBUG")) {
    int on = 0;
    for (auto& st : in.stubs) on += st[0].on + st[1].on;
    std::println(stderr, "realizeFromModel: {} wires, {} stubs", NW, on);
  }
  in.hits.assign(NW, {});
  std::vector<int> localOf(t.wires.size(), -1);  // model wire -> index in `wires` (-1: not drawn)
  for (int k = 0; k < NW; ++k) localOf[size_t(chosen[k])] = k;
  // The obstacles of every layer drawn on: the mesh's vertices as the realiser's points, the owners' copper
  // as their shapes, the pads' corners and the outline's pieces as sides.
  std::set<LayerId> layersUsed;
  for (const RealWire& w : wires) layersUsed.insert(w.layer);
  std::optional<ProfScope> phase;
  for (LayerId layer : layersUsed) {
    phase.emplace("realize prep: obstacles");
    const LayerMesh& m = *t.mesh(layer);
    LayerObstacles& ob = in.obstacles[layer];
    std::map<int, int> centreOf;  // owner -> its centre point
    // The realiser's points are the mesh's vertices by index: a removed vertex (a via or a branch point taken out of
    // the live model) keeps its number as a bare point on a point of the wall that is there anyway.
    Vec2 nowhere;
    for (const Vertex& x : m.verts)
      if (x.owner >= 0) {
        nowhere = x.p;
        if (t.owners[x.owner].kind == Owner::Kind::Outline) break;
      }
    for (int v = 0; v < int(m.verts.size()); ++v) {
      const Vertex& x = m.verts[v];
      if (x.owner < 0) {
        ob.add(nowhere, 0, 0, kBoardEdge);
        continue;
      }
      const Owner& o = t.owners[x.owner];
      double clr = m.ownerClr[x.owner];
      int id;
      switch (o.kind) {
        case Owner::Kind::Pad:
        case Owner::Kind::Hole:
          if (o.net == kNoNet && o.shape.kind == Shape::Kind::Point) {  // a hole without copper
            id = ob.add(x.p, o.halfWidth, clr, kNoNet);
            break;
          }
          // A corner or an end is a point with the copper's rounding, as the realiser has it (its reach by
          // the shape would differ from edge to edge round one vertex, and the stacks with it).
          {
            const bool centre = x.t == 0 && x.off.len2() < 1;
            // A round pad is its radius; a polygon's centre is enclosed by its corners, a bare point.
            double r = o.shape.kind == Shape::Kind::Point ? o.halfWidth : centre ? 0.0 : o.shape.r;
            id = ob.add(x.p, r, clr, o.net);
            ob.pts[id].round = o.shape.kind == Shape::Kind::Point;
            if (centre && o.shape.kind != Shape::Kind::Point) centreOf[x.owner] = id;
          }
          break;
        case Owner::Kind::Via:
          id = ob.add(x.p, o.halfWidth, clr, o.net);
          ob.pts[id].via = o.via;
          ob.pts[id].round = true;
          break;
        case Owner::Kind::Junction:
          id = ob.add(x.p, o.halfWidth, clr, o.net);
          ob.pts[id].round = true;
          break;
        case Owner::Kind::Outline: id = ob.add(x.p, 0, clr, kBoardEdge); break;
        case Owner::Kind::Keepout: id = ob.add(x.p, 0, 0, kBoardEdge); break;
        case Owner::Kind::Zone: id = ob.add(x.p, 0, clr, o.net); break;  // a bare point of the ring; the ring's pieces are sides
        case Owner::Kind::Clasp:  // the conductors' ends and the centre, round copper of their nets
          id = ob.add(x.p, o.halfWidth, x.t == 0 ? clr : double(b.clearance(x.t < 0 ? o.net2 : o.net, layer)), x.t < 0 ? o.net2 : o.net);
          ob.pts[id].round = true;
          if (x.t == 0) ob.pts[id].net2 = o.net2;
          break;
      }
      if (id >= 0) ob.pts[id].owner = x.owner;
    }
    // The sides: a pad's perimeter between its corners (or its two ends), the outline and keepout pieces.
    for (const Edge& E : m.edges) {
      if (E.v[0] < 0) continue;  // the spokes of a removed vertex
      const Vertex& a = m.verts[E.v[0]];
      const Vertex& c = m.verts[E.v[1]];
      const Owner& oa = t.owners[a.owner];
      if (a.owner == c.owner) {
        if (oa.kind == Owner::Kind::Zone) {
          ob.side(E.v[0], E.v[1], 0);
          continue;
        }
        if (oa.kind != Owner::Kind::Pad && oa.kind != Owner::Kind::Hole) continue;
        bool aCentre = a.t == 0 && a.off.len2() < 1, cCentre = c.t == 0 && c.off.len2() < 1;
        if (aCentre || cCentre) continue;  // a spoke, not a side
        ob.side(E.v[0], E.v[1], oa.shape.r);
      } else if (E.constrained && (oa.kind == Owner::Kind::Outline || oa.kind == Owner::Kind::Keepout)) {
        ob.side(E.v[0], E.v[1], 0);
      }
    }
    for (auto [owner, centre] : centreOf)
      for (int v : m.ownerVerts[owner])
        if (v != centre && !(m.verts[v].t == 0 && m.verts[v].off.len2() < 1)) ob.cornersOf[centre].push_back(v);
    // A round wall (a hole, a round keepout) as one obstacle at its centre: round it as one arc.
    for (const RoundWall& rw : roundWalls(b, layer)) ob.pts[ob.add(rw.c, rw.r, rw.clr, kBoardEdge)].round = true;
    // The wires not drawn in this pass stay as they lie, and the realiser packs the edges with the wires it
    // draws only: their crossings are no slots to it, their tracks are its obstacles, as on the sketch path,
    // near the wires drawn (a locked wire; one not edited in an F5 of the edited ones; the rest when the
    // single wires at a turned clasp are drawn again). Two passes without this laid a 2 mm GND track of
    // AMK310 over a pair: 46 shorts.
    BBox region;
    for (int k = 0; k < NW; ++k)
      if (wires[k].layer == layer)
        for (Vec2 q : wires[k].sketch) region.add(q);
    region = region.inflated(3 * kNmPerMm);
    std::map<uint32_t, const Track*> trackById;
    for (const Track& tr : b.tracks)
      if (tr.id && tr.layer == layer) trackById[tr.id] = &tr;
    for (const Wire& w : t.wires) {
      if (w.layer != layer || localOf[size_t(&w - t.wires.data())] >= 0) continue;
      for (uint32_t id : w.tracks)
        if (auto it = trackById.find(id); it != trackById.end()) {
          const Track& tr = *it->second;
          BBox tb;
          tb.add(tr.a.v());
          tb.add(tr.b.v());
          if (tr.mid) tb.add(tr.mid->v());
          if (!region.intersects(tb.inflated(tr.width))) continue;
          // An arc as its chain of points made a wire hugging it from outside bend round every point (a zipped
          // pair along a wide bend: 27 pieces of axis for 9). From outside it is one round obstacle, its circle to
          // the copper's outer edge, when no wire drawn goes inside that circle (the bend's inner side); its points
          // then are no more (on that circle, a path round it grazed them and bent round each again).
          // (Only for a wire not drawn this time: a locked one, a serpent, stays points, as F5 of the whole board
          // always had it — as discs they made AMK310's F5 34 violations worse.)
          if (tr.isArc() && !w.locked) {
            const ArcGeom g = ArcGeom::fromThreePoints(tr.a.v(), tr.mid->v(), tr.b.v());
            // (No wire drawn may run anywhere into that circle: its sketch's pieces nearer the centre than the
            // copper's outer edge — a disc round a serpent's loop or a short bend pushed the wires passing by.)
            const double outer = g.radius + tr.width / 2.0;
            bool inside = !g.valid;
            for (int k = 0; k < NW && !inside; ++k)
              if (wires[k].layer == layer)
                for (size_t q = 1; q < wires[k].sketch.size() && !inside; ++q)
                  inside = distPointSegment(g.center, wires[k].sketch[q - 1], wires[k].sketch[q]) < outer;
            if (!inside) {
              ob.add(g.center, outer, double(b.clearance(tr.net, layer)), tr.net);
              continue;
            }
          }
          ob.addTrack(tr, double(b.clearance(tr.net, layer)));
        }
    }
    // The stubs' copper, as the realiser adds it.
    for (int k = 0; k < NW; ++k)
      if (wires[k].layer == layer)
        for (const Stub& st : in.stubs[k])
          if (st.on) {
            double r = wires[k].width / 2.0, clr = double(wires[k].clearance);
            int i = ob.add(st.mid, r, clr, wires[k].net), j = ob.add(st.to, r, clr, wires[k].net);
            ob.link(i, j, r);
          }
    // The crossings, in the wires' order and in the edges' order.
    phase.emplace("realize prep: crossings");
    auto& onEdge = in.edgeLists[layer];
    for (int e = 0; e < int(m.edges.size()); ++e) {
      const Edge& E = m.edges[e];
      // (The capacity only of an edge a drawn wire crosses: a few wires drawn again took it of every edge.)
      if (r::none_of(E.cross, [&](int cid) { return localOf[size_t(t.crossings[cid].wire)] >= 0; })) continue;
      SlotPoints& sp = slotPoints[layer];
      const SlotPoints::Edge& x = sp.of(t, m, e, slotsWas(layer));
      for (int k = 0; k < int(E.cross.size()); ++k) {
        const Crossing& c = t.crossings[E.cross[k]];
        const int li = localOf[size_t(c.wire)];
        if (li < 0) continue;  // a wire that stays as it lies: its copper is in the obstacles
        std::vector<EdgeHit>& hs = in.hits[li];
        if (hs.size() <= size_t(c.idx)) hs.resize(c.idx + 1);
        hs[c.idx] = {E.v[0], E.v[1], x.L > 0 ? sp.mid[size_t(x.at + k)] / x.L : 0.5, false, -1, -1, false};
      }
    }
    std::vector<int> dropFront(NW, 0);  // crossings a stub covers at the start of a wire
    for (int k = 0; k < NW; ++k) {
      if (wires[k].layer != layer) continue;
      const Wire& w = t.wires[chosen[k]];
      std::vector<EdgeHit>& hs = in.hits[k];
      // A stub out of a narrow pad covers the crossings next to the pad: the wire starts at the stub's
      // exit, past them (as the sketch's points within the envelope go).
      for (int end = 0; end < 2; ++end) {
        const Stub& st = in.stubs[k][end];
        if (!st.on) continue;
        // Covered: the edges the stub itself crosses on its way from the end vertex to its exit (the wire
        // starts at the exit and crosses what lies beyond).
        const Vec2 from = m.verts[w.endVertex[end]].p;
        auto covered = [&](const EdgeHit& h) {
          // The stub's segment crosses the edge inside it: an edge the stub only touches at one of its
          // ends (the fan of the pad's end, which the wire crosses beyond the exit) is not covered.
          Vec2 a = ob.pts[h.u].p, c = ob.pts[h.v].p;
          double den = (c - a).cross(st.to - from);
          if (std::abs(den) < 1e-9) return false;
          double s = (from - a).cross(st.to - from) / den;    // along a -> c
          double r = (from - a).cross(c - a) / den;           // along from -> to
          double L = (c - a).len();
          return r >= 0 && r <= 1 && s * L > 1000 && (1 - s) * L > 1000;
        };
        if (end == 0)
          while (!hs.empty() && covered(hs.front())) {
            hs.erase(hs.begin());
            ++dropFront[k];
          }
        else
          while (!hs.empty() && covered(hs.back())) hs.pop_back();
      }
      // Where the wire crosses the side of its own end pad it is pinned at the exit point (where the tracks
      // had it; the realiser's slot on an own side spans the side, and the taut path went to the corner
      // itself, out of the copper — and a track through a vertex sent the next conversion's walk astray).
      for (int end = 0; end < 2; ++end) {
        if (!w.hasExit[end] || hs.empty()) continue;
        const Owner& o = t.owners[w.end[end]];
        if (o.shape.kind != Shape::Kind::Polygon) continue;
        const Vec2 c = m.verts[w.endVertex[end]].p;
        for (int step = 0; step < int(hs.size()); ++step) {
          EdgeHit& h = hs[end ? int(hs.size()) - 1 - step : step];
          if (ob.pts[h.u].owner != w.end[end] || ob.pts[h.v].owner != w.end[end]) break;
          Vec2 a = ob.pts[h.u].p, d = ob.pts[h.v].p - a, e = w.exit[end] - c;
          double den = d.cross(e);
          if (std::abs(den) < 1e-9) continue;
          double s = (c - a).cross(e) / den;  // along u -> v
          if (s >= 0 && s <= 1) h.pin = s;
        }
      }
      // Which side the edge's u lies on: the wire crosses the edge into the triangle it shares with the
      // next crossing (or the one holding the end vertex); that triangle, counter-clockwise, runs the edge
      // from u to v exactly when u is on the wire's left (by the sketch's points it was wrong where a wire
      // wraps round u, the chord between its neighbours passing through u).
      for (size_t i = 0; i < hs.size(); ++i) {
        const Edge& E = m.edges[t.crossings[w.cross[i]].edge];
        int into = -1;
        if (i + 1 < hs.size()) {
          const Edge& N = m.edges[t.crossings[w.cross[i + 1]].edge];
          for (int ta : E.t)
            if (ta >= 0 && (ta == N.t[0] || ta == N.t[1])) into = ta;
        } else {
          for (int ta : E.t)
            if (ta >= 0 && m.localVertex(ta, w.endVertex[1]) >= 0) into = ta;
        }
        if (into < 0) continue;
        int j = m.localVertex(into, hs[i].u);
        hs[i].uLeft = j >= 0 && m.tris[into].v[(j + 1) % 3] == hs[i].v;
      }
    }
    // Along every edge the list runs from u to v, as Edge::cross does, but by hit indices of the wires
    // in that order (the wires not drawn left out).
    // (One pass over the mesh's edges, the lists put into the map in the order of their keys: a list was begun by
    // every hit of every wire, then looked up again from every edge of the mesh and made anew — the map's
    // comparisons were a fiftieth of F7.)
    std::vector<std::pair<std::pair<int, int>, std::vector<std::pair<int, int>>>> lists;
    for (const Edge& E : m.edges) {
      if (E.v[0] < 0 || E.cross.empty()) continue;
      std::vector<std::pair<int, int>> ordered;
      for (int cid : E.cross) {
        const int li = localOf[size_t(t.crossings[cid].wire)];
        if (li < 0) continue;
        int hi = t.crossings[cid].idx - dropFront[li];
        if (hi >= 0 && hi < int(in.hits[li].size())) ordered.push_back({li, hi});
      }
      if (!ordered.empty()) lists.push_back({{E.v[0], E.v[1]}, std::move(ordered)});
    }
    r::sort(lists, {}, [](const auto& x) { return x.first; });
    for (auto& [uv, list] : lists) onEdge.emplace_hint(onEdge.end(), uv, std::move(list));
  }
  phase.reset();
  DrawnWires drawn;
  RealizeStats st;
  // From an earlier drawing of the same wires, when there is one: only what the model's changes reach is computed.
  if (sameWires && from->opt.nominal == opt.nominal) updateDrawn(b, wires, opt, in, drawn, st, from->wires, *from->in, from->drawn);
  else computeDrawn(b, wires, opt, in, drawn, st);
  st = emitDrawn(b, wires, {}, opt, in, drawn, std::move(st));
  forcesByOwner(t, chosen, st);
  if (keep) {
    keep->chosen = chosen;
    keep->sketchKeys = std::move(sketchKeys);
    keep->slotPoints = std::move(slotPoints);
    keep->wires = wires;
    keep->opt = opt;
    keep->in = std::move(inOwned);
    keep->drawn = std::move(drawn);
  }
  return st;
}

// Stops before anything is drawn when wires cross or a wire runs through another net's copper (TopoR's
// 5032 and the like); else the flips and the capacities. A wire the mesh does not hold stays as drawn,
// locked, and is no bar (as an unrouted connection, TopoR's 5007, is none) — it is reported with the result.
int resolveCrossings(const Board& b, Topology& t) {
  auto crossing = [](const Topology& x) {
    if (r::any_of(x.violations, [](const Violation& v) { return v.kind == Violation::Kind::Crossing; })) return true;
    return r::any_of(x.layers, [&](const LayerMesh& m) { return !x.findCrossings(m).empty(); });
  };
  if (!crossing(t)) return 0;
  Topology fresh;
  fresh.build(b);
  const int swaps = fresh.untangled;
  t = std::move(fresh);
  return swaps;
}

int leadOutOfCopper(const Board& b, Topology& t) {
  std::vector<int> through;
  for (const Violation& v : t.violations)
    if (v.kind == Violation::Kind::ThroughPad && v.wireA >= 0 && v.wireA < int(t.wires.size()) && !r::contains(through, v.wireA)) through.push_back(v.wireA);
  if (through.empty()) return 0;
  std::set<uint32_t> lockedByHand;
  for (const Track& tr : b.tracks)
    if (tr.locked && tr.id) lockedByHand.insert(tr.id);
  std::set<int> out;
  for (int wi : through) {
    Wire& w = t.wires[size_t(wi)];
    if (w.pair >= 0 || w.zone >= 0 || w.net < 0 || w.end[0] < 0 || w.end[1] < 0 || b.flexFixed(w.net)) continue;
    if (r::any_of(w.tracks, [&](uint32_t id) { return lockedByHand.contains(id); })) continue;
    // (The build locks a wire it could not bend out of the copper: it stays as drawn. Here it is laid.)
    const bool was = w.locked;
    w.locked = false;
    const std::optional<RelayPath> path = findRelay(t, wi);
    if (!path) {
      t.wires[size_t(wi)].locked = was;
      continue;
    }
    applyRelay(t, wi, *path);
    t.wires[size_t(wi)].rerouted = true;
    t.wires[size_t(wi)].dirty = true;
    out.insert(wi);
  }
  std::erase_if(t.violations, [&](const Violation& v) { return v.kind == Violation::Kind::ThroughPad && out.contains(v.wireA); });
  return int(out.size());
}

bool prepareModel(Topology& t, bool flips, bool weighted, int& nFlips, std::vector<Violation>& stopping) {
  for (const Violation& v : t.violations)
    if (v.kind == Violation::Kind::Crossing || v.kind == Violation::Kind::ThroughPad) stopping.push_back(v);
  if (!stopping.empty()) return false;
  if (flips) {
    ProfScope p("F5 model: flips");
    if (const char* n = std::getenv("XR_TOPO_SCRAMBLE")) {  // a check of the transfer: random flips, then back to Delaunay
      unsigned x = 5;
      for (LayerMesh& m : t.layers)
        for (int k = 0; k < std::atoi(n); ++k) {
          x = x * 1664525u + 1013904223u;
          nFlips += flip(t, m, int((x >> 8) % m.edges.size()));
        }
    }
    for (LayerMesh& m : t.layers) nFlips += flipLoop(t, m, {}, {}, weighted);
  }
  {
    ProfScope p("F5 model: capacity");
    for (LayerMesh& m : t.layers)
      for (int e = 0; e < int(m.edges.size()); ++e)
        if (!m.edges[e].cross.empty()) refreshEdge(t, m, e);
  }
  return true;
}

namespace {

// After a drawing: every clasp of a pair's wire drawn turns square to the wire's drawn end, so that its
// conductors' ends (the drawn axis's end offset either way along its normal) are its vertices again, and the
// single wires drawn from the vertices as they were follow them to the conductors' ends (a turn of the
// offset times the angle: tens of microns). A clasp that cannot turn (a locked single wire, the mesh in the
// way) keeps its place, and the conductors' ends go to its vertices instead.
std::vector<int> settleClasps(Board& b, Topology& t, const std::vector<int>& chosen) {
  std::vector<int> moved;  // the single wires whose start went with a turned clasp
  std::map<uint32_t, size_t> trackOf;
  for (size_t i = 0; i < b.tracks.size(); ++i)
    if (b.tracks[i].id) trackOf[b.tracks[i].id] = i;
  auto moveEnds = [&](const std::vector<uint32_t>& ids, Vec2 from, Vec2 to) {
    if ((from - to).len2() < 1) return;
    for (uint32_t id : ids)
      if (auto it = trackOf.find(id); it != trackOf.end()) {
        Track& tr = b.tracks[it->second];
        if ((tr.a.v() - from).len() < 2000) tr.a = Point(to);
        if ((tr.b.v() - from).len() < 2000) tr.b = Point(to);
      }
  };
  for (int wi : chosen) {
    const Wire& w = t.wires[size_t(wi)];
    if (w.pair < 0 || w.zip < 0 || w.zip >= int(b.zips.size())) continue;
    const ZippedWire& z = b.zips[size_t(w.zip)];
    if (z.axis.empty()) continue;
    const double off = (double(z.condWidth) + double(z.gap)) / 2.0;
    const double side = z.pSide ? z.pSide : 1;
    LayerMesh& m = *t.mesh(w.layer);
    for (int end = 0; end < 2; ++end) {
      const int owner = w.end[end];
      if (t.owners[size_t(owner)].kind != Owner::Kind::Clasp) continue;
      const Track& piece = end ? z.axis.back() : z.axis.front();
      const Vec2 at = end ? piece.b.v() : piece.a.v();
      Vec2 travel;  // forward along the section at this end
      if (piece.mid) {
        const ArcGeom g = ArcGeom::fromThreePoints(piece.a.v(), piece.mid->v(), piece.b.v());
        const Vec2 rad = (at - g.center).normalized();
        travel = g.sweep > 0 ? rad.perp() : rad.perp() * -1.0;
      } else {
        travel = piece.b.v() - piece.a.v();
      }
      if (travel.len2() < 1) continue;
      const Vec2 n = travel.normalized().perp() * off * side;  // towards the positive conductor
      const Vec2 drawn[2] = {at - n, at + n};                 // the conductors' ends: [0] negative, [1] positive
      // The single wires at this clasp, per side.
      std::vector<int> singles[2];
      bool lockedSingle = false;
      for (int wj = 0; wj < int(t.wires.size()); ++wj) {
        const Wire& s = t.wires[size_t(wj)];
        if (s.pair >= 0) continue;
        for (int e = 0; e < 2; ++e)
          if (s.end[e] == owner) {
            singles[s.net == t.owners[size_t(owner)].net].push_back(wj);
            lockedSingle |= s.locked || !r::contains(chosen, wj);
          }
      }
      auto vertexPos = [&](int sd) {
        for (int v : m.ownerVerts[size_t(owner)])
          if ((sd ? m.verts[v].t > 0 : m.verts[v].t < 0)) return m.verts[v].p;
        return Vec2{};
      };
      const Vec2 was[2] = {vertexPos(0), vertexPos(1)};
      if (!lockedSingle && (n - t.owners[size_t(owner)].axis).len() > 1000) reshapeOwner(t, owner, n);
      for (int sd = 0; sd < 2; ++sd) {
        const Vec2 now = vertexPos(sd);
        moveEnds(w.tracks, drawn[sd], now);  // nothing when the turn was made in full
        if ((now - was[sd]).len() < 1000) continue;
        for (int wj : singles[sd]) {
          moveEnds(t.wires[size_t(wj)].tracks, was[sd], now);
          moved.push_back(wj);
        }
      }
    }
  }
  return moved;
}

}  // namespace

// Draws every unlocked wire of the model: their tracks go, and the hand-drawn runs inside the pads they
// end at (the wire is drawn to the pad's connection point); the locked ones stay as obstacles.
// The pieces the realiser leaves shorter than the files' grid (0.1 um): a file writes their ends as one point and
// reads no piece back (AMK310: a +3.3V track of 58 nm, a pair's axis arc of none), and the model saved with the
// board was stale. Their neighbours meet within the glue.
void dropCrumbs(Board& b, size_t from, RealizeStats& stats) {
  constexpr double kCrumb = 100;
  auto crumb = [](const Track& t) { return (t.b.v() - t.a.v()).len() < kCrumb && (!t.mid || t.length() < kCrumb); };
  for (size_t k = b.tracks.size(); k-- > from;)
    if (crumb(b.tracks[k])) {
      const size_t i = k - from;
      if (i < stats.trackWire.size()) stats.trackWire.erase(stats.trackWire.begin() + long(i));
      b.tracks.erase(b.tracks.begin() + long(k));
    }
  for (ZippedWire& z : b.zips)
    if (z.axis.size() > 1) std::erase_if(z.axis, crumb);
  // ... and what the loader takes for junk (edit::junkTracks: a crumb with a loose end — the last few micrometres of
  // a wire that ends in the open), with the files' rounding to spare: a board is to be read as it was written.
  const std::vector<char> junk = edit::junkTracks(b, false, edit::kCrumb + 300);
  for (size_t k = b.tracks.size(); k-- > from;)
    if (junk[k]) {
      const size_t i = k - from;
      if (i < stats.trackWire.size()) stats.trackWire.erase(stats.trackWire.begin() + long(i));
      b.tracks.erase(b.tracks.begin() + long(k));
    }
}

namespace {

// Where a wire leaves a polygon pad it ends at the centre of, aimed where the wire goes (TopoR's pattern at a
// rectangle: the centre, then a point of the side «towards where the wire goes», half a width off its corners at the
// least): the point of the pad's side the wire crosses that its taut way from the centre passes — the way through
// the slots of its crossings (Relay.h tautPath).
//
// The exit was what the tracks had when the model was made of them, and the realiser pinned the wire there. Drawn
// through it, the tracks had it again at the next conversion: the exit never moved. A wire whose other end had gone
// elsewhere since — a branch point made one with a pad, a via moved by F7, a component dragged — kept leaving its pad
// towards where that end had been: from the centre of pad 16 aslant to its side, and back aslant to the centre of
// pad 15, for a straight millimetre between the two (the user: «как будто как у металлизации идёт запрет на
// изменение»).
void aimExits(Topology& t, const std::vector<int>& wires) {
  static const bool off = std::getenv("XR_NO_AIM") != nullptr;
  if (off) return;
  for (int wi : wires) {
    Wire& w = t.wires[size_t(wi)];
    if (w.cross.empty() || w.end[0] < 0 || w.end[1] < 0) continue;
    const LayerMesh& m = *t.mesh(w.layer);
    // The side of its own pad the wire crosses first from that end, when it starts at the pad's centre.
    auto sideOf = [&](int end) -> const Edge* {
      const Owner& o = t.owners[size_t(w.end[end])];
      if (o.kind != Owner::Kind::Pad || o.shape.kind != Shape::Kind::Polygon) return nullptr;
      const Vertex& x = m.verts[size_t(w.endVertex[end])];
      if (x.t != 0 || x.off.len2() >= 1) return nullptr;
      const Edge& E = m.edges[size_t(t.crossings[size_t(end ? w.cross.back() : w.cross.front())].edge)];
      return m.verts[size_t(E.v[0])].owner == w.end[end] && m.verts[size_t(E.v[1])].owner == w.end[end] ? &E : nullptr;
    };
    const Edge* side[2] = {sideOf(0), sideOf(1)};
    if (!side[0] && !side[1]) continue;
    const std::vector<Vec2> path = tautPath(t, wi);
    if (path.size() < 2) continue;
    for (int end = 0; end < 2; ++end) {
      if (!side[end]) continue;
      const Vec2 c = m.verts[size_t(w.endVertex[end])].p, to = end ? path[path.size() - 2] : path[1];
      const Vec2 a = m.verts[size_t(side[end]->v[0])].p, d = m.verts[size_t(side[end]->v[1])].p - a, e = to - c;
      const double den = d.cross(e), L = d.len();
      if (std::abs(den) < 1e-9 || L < 1) continue;
      const double margin = std::min(0.5, (w.width / 2.0 + 1000) / L);
      const double s = std::clamp((c - a).cross(e) / den, margin, 1 - margin);
      w.exit[end] = a + d * s;
      w.hasExit[end] = true;
    }
  }
}

}  // namespace

void drawModel(Board& b, Topology& t, bool direct, RealizeStats& stats, int& nWires, bool editedOnly, const std::vector<int>* only, ModelDrawing* keep,
               const ModelDrawing* from) {
  std::vector<int> chosen;
  std::set<uint32_t> gone;
  std::set<int> redrawnAt;
  std::set<uint32_t> edited;
  if (editedOnly)
    for (const Track& tr : b.tracks)
      if (tr.edited && tr.id) edited.insert(tr.id);
  for (int wi = 0; wi < int(t.wires.size()); ++wi) {
    const Wire& w = t.wires[wi];
    if (w.locked) continue;
    if (editedOnly && !w.rerouted && r::none_of(w.tracks, [&](uint32_t id) { return edited.contains(id); })) continue;
    if (only && !r::contains(*only, wi)) continue;
    chosen.push_back(wi);
    for (uint32_t id : w.tracks) gone.insert(id);
    redrawnAt.insert(w.end[0]);
    redrawnAt.insert(w.end[1]);
  }
  // DrawnWires part of the board: with them the wires sharing an edge with one (their stack on that edge is packed with
  // them, as F5 of the whole board packs it; left as they lay, they were obstacles of points the drawn wires
  // bent round one by one — a zipped pair along a bend: 18 pieces of axis for 9).
  if (editedOnly || only) {
    std::set<int> mine(chosen.begin(), chosen.end());
    std::vector<int> ring;
    for (int wi : chosen)
      for (int cid : t.wires[size_t(wi)].cross) {
        const Edge& E = t.mesh(t.wires[size_t(wi)].layer)->edges[size_t(t.crossings[size_t(cid)].edge)];
        for (int other : E.cross)
          if (const int wj = t.crossings[size_t(other)].wire; wj >= 0 && !t.wires[size_t(wj)].locked && mine.insert(wj).second) ring.push_back(wj);
      }
    for (int wi : ring) {
      chosen.push_back(wi);
      const Wire& w = t.wires[size_t(wi)];
      for (uint32_t id : w.tracks) gone.insert(id);
      redrawnAt.insert(w.end[0]);
      redrawnAt.insert(w.end[1]);
    }
    r::sort(chosen);
  }
  aimExits(t, chosen);
  // (Not those fixed: a locked run inside a pad stays as any locked track does, and a serpent's piece.)
  std::set<uint32_t> fixed;
  for (const Track& tr : b.tracks)
    if (tr.id && (tr.locked || tr.serp >= 0)) fixed.insert(tr.id);
  for (auto [owner, id] : t.ownerTracks)
    if (redrawnAt.contains(owner) && !fixed.contains(id)) gone.insert(id);
  // The sketches here only for the drawing by the tracks (`direct` off) and the debugging output:
  // realizeFromModel makes its own (sketchOf was a tenth of F5, done twice).
  static const char* const kNear = std::getenv("XR_TOPO_NEAR");
  static const char* const kNet = std::getenv("XR_TOPO_NET");
  std::vector<RealWire> wires;
  if (!direct || kNear || kNet)
    for (int wi : chosen) wires.push_back(sketchOf(b, t, wi));
  if (const char* dbg = kNear) {
    double nx = 0, ny = 0;
    std::sscanf(dbg, "%lf,%lf", &nx, &ny);
    Vec2 near{nx * kNmPerMm, ny * kNmPerMm};
    for (size_t k = 0; k < wires.size(); ++k) {
      const Wire& w = t.wires[chosen[k]];
      bool hit = false;
      for (Vec2 p : wires[k].sketch) hit |= (p - near).len() < 3 * kNmPerMm;
      if (!hit) continue;
      const LayerMesh& m = *t.mesh(w.layer);
      std::print(stderr, "wire {} net {} L{} ends {} ({:.3f},{:.3f}) {} ({:.3f},{:.3f}); edges:", chosen[k], b.netName(w.net), int(w.layer), w.end[0],
                 m.verts[w.endVertex[0]].p.x / 1e6, m.verts[w.endVertex[0]].p.y / 1e6, w.end[1], m.verts[w.endVertex[1]].p.x / 1e6,
                 m.verts[w.endVertex[1]].p.y / 1e6);
      for (int cid : w.cross) {
        const Edge& E = m.edges[t.crossings[cid].edge];
        int k2 = int(r::find(E.cross, cid) - E.cross.begin());
        std::print(stderr, " [({:.2f},{:.2f})-({:.2f},{:.2f}) {}/{}]", m.verts[E.v[0]].p.x / 1e6, m.verts[E.v[0]].p.y / 1e6, m.verts[E.v[1]].p.x / 1e6,
                   m.verts[E.v[1]].p.y / 1e6, k2, E.cross.size());
      }
      std::print(stderr, "\n  sketch:");
      for (Vec2 p : wires[k].sketch) std::print(stderr, " ({:.3f},{:.3f})", p.x / 1e6, p.y / 1e6);
      std::println(stderr, "");
    }
  }
  if (const char* dbg = kNet)
    for (size_t k = 0; k < wires.size(); ++k)
      if (b.netName(wires[k].net) == dbg) {
        const Wire& w = t.wires[chosen[k]];
        std::print(stderr, "wire {} net {} L{} ends {} {} ({} crossings):", chosen[k], dbg, int(w.layer), w.end[0], w.end[1], w.cross.size());
        for (Vec2 p : wires[k].sketch) std::print(stderr, " ({:.3f},{:.3f})", p.x / 1e6, p.y / 1e6);
        std::println(stderr, "");
      }
  std::erase_if(b.tracks, [&](const Track& tr) { return tr.id && gone.contains(tr.id); });
  std::erase_if(t.ownerTracks, [&](const std::pair<int, uint32_t>& ot) { return gone.contains(ot.second); });  // or the model saved names tracks that are not there
  // (The zone fills stay: the model holds the poured zones as owners, and what lies in a pour is locked.)
  RealizeOptions opt;
  opt.tracksAsObstacles = true;
  opt.nominal = true;
  for (const Junction& j : t.junctions) opt.anchors.push_back({j.pos, j.layer, j.net, t.owners[j.owner].halfWidth});
  const size_t before = b.tracks.size();
  {
    ProfScope p("F5 model: realize");
    stats = direct ? realizeFromModel(b, t, chosen, opt, nullptr, keep, from) : realize(b, wires, {}, opt);
  }
  dropCrumbs(b, before, stats);
  Topology::assignIds(b);
  for (int wi : chosen) {
    t.wires[wi].tracks.clear();
    t.wires[wi].rerouted = false;
  }
  for (size_t k = 0; k < stats.trackWire.size(); ++k) {
    int wi = chosen[stats.trackWire[k]];
    t.wires[wi].tracks.push_back(b.tracks[before + k].id);
    t.wires[wi].dirty = false;
  }
  // The single wires at a clasp that turned were drawn round its ends as they were: drawn again from the turned
  // ones, the rest as they lie (a single of SCL at AMK310's clasp came 0.02 mm inside the rule from SDA's end).
  std::optional<ProfScope> ps(std::in_place, "draw: settle clasps");
  std::vector<int> again = settleClasps(b, t, chosen);
  r::sort(again);
  again.erase(std::unique(again.begin(), again.end()), again.end());
  if (!again.empty() && direct) {
    std::set<uint32_t> old;
    for (int wi : again)
      for (uint32_t id : t.wires[size_t(wi)].tracks) old.insert(id);
    std::erase_if(b.tracks, [&](const Track& tr) { return tr.id && old.contains(tr.id); });
    const size_t from = b.tracks.size();
    RealizeStats st2 = realizeFromModel(b, t, again, opt);
    dropCrumbs(b, from, st2);
    Topology::assignIds(b);
    for (int wi : again) t.wires[size_t(wi)].tracks.clear();
    for (size_t k = 0; k < st2.trackWire.size(); ++k) t.wires[size_t(again[st2.trackWire[k]])].tracks.push_back(b.tracks[from + k].id);
  }
  ps.reset();
  nWires = int(chosen.size());
}

namespace {

// What a free end's vertex stands off the point meant, towards the wire's other end: a point exactly on a wire of the
// net lies on the edge it runs along, and an edge is no place for a vertex. The drawn end goes back to the point.
constexpr double kFreeEndAside = 2000;

// The owner of the net holding `p` on the layer; else a new free end beside it. -1: the mesh has no place for it.
int connectionEnd(Topology& t, LayerMesh& m, Vec2 p, Vec2 other, int net, Coord width, bool& isFree) {
  int best = -1;
  double bd = std::numeric_limits<double>::max();
  for (int oi = 0; oi < int(t.owners.size()); ++oi) {
    const Owner& o = t.owners[size_t(oi)];
    if (o.net != net || !((o.layers >> m.layer) & 1) || m.ownerVerts[size_t(oi)].empty()) continue;
    if (o.kind != Owner::Kind::Pad && o.kind != Owner::Kind::Via && o.kind != Owner::Kind::Junction) continue;
    if (double d = (o.c - p).len(); d < bd && o.shape.contains(p)) bd = d, best = oi;
  }
  isFree = best < 0;
  if (best >= 0) return best;
  Owner o;
  o.kind = Owner::Kind::Junction;
  o.c = p + (other - p).normalized() * kFreeEndAside;
  o.halfWidth = width / 2.0;
  o.shape = Shape::circle(o.c, o.halfWidth);
  o.net = net;
  o.layers = LayerMask(1) << m.layer;
  o.junction = int(t.junctions.size());
  const Vec2 c = o.c;
  const int owner = insertOwner(t, std::move(o));
  if (owner >= 0) t.junctions.push_back({c, net, m.layer, owner, 1});
  return owner;
}

}  // namespace

int wireEndVertex(const Topology& t, const LayerMesh& m, int owner, Vec2 from) {
  if (t.owners[size_t(owner)].shape.kind == Shape::Kind::Polygon)
    for (int v : m.ownerVerts[size_t(owner)])
      if (m.verts[size_t(v)].t == 0 && m.verts[size_t(v)].off.len2() < 1) return v;
  return t.nearestVertex(m, owner, from);
}

std::optional<ModelConnection> connectionOnModel(const Topology& live, Vec2 from, Vec2 to, LayerId layer, int net, Coord width, Coord widthMin, Coord clearance) {
  std::optional<ModelConnection> out(std::in_place);
  ModelConnection& c = *out;
  c.model = live;
  c.from = from;
  c.to = to;
  Topology& t = c.model;
  LayerMesh* m = t.mesh(layer);
  if (!m) return std::nullopt;
  const int a = connectionEnd(t, *m, from, to, net, width, c.freeFrom);
  const int z = a < 0 ? -1 : connectionEnd(t, *m, to, from, net, width, c.freeTo);
  if (a < 0 || z < 0 || a == z) return std::nullopt;
  Wire w;
  w.net = net;
  w.layer = layer;
  w.width = width;
  w.widthMin = widthMin;
  w.clr = clearance;
  w.end[0] = a;
  w.end[1] = z;
  w.endVertex[0] = wireEndVertex(t, *m, a, to);
  w.endVertex[1] = wireEndVertex(t, *m, z, from);
  c.wire = int(t.wires.size());
  t.wires.push_back(std::move(w));
  std::optional<RelayPath> path = findRelay(t, c.wire);
  // No way with room, or only one round half the board: squeezed in beside the others, if that is shorter.
  if (const double line = (to - from).len(); !path || path->length > 3 * line + 5 * kNmPerMm)
    if (std::optional<RelayPath> tight = findRelay(t, c.wire, nullptr, nullptr, true); tight && (!path || tight->length < path->length)) {
      path = tight;
      c.squeezed = true;
    }
  if (!path) return std::nullopt;
  applyRelay(t, c.wire, *path);
  c.length = path->length;
  return out;
}

DrawnConnection drawConnection(const Board& b, ModelConnection c) {
  Board trial = b;
  Topology& t = c.model;
  for (Wire& w : t.wires)
    if (w.net == t.wires[size_t(c.wire)].net && &w != &t.wires[size_t(c.wire)]) w.locked = true;
  RealizeStats stats;
  int drawn = 0;
  const std::vector<int> only{c.wire};
  drawModel(trial, t, true, stats, drawn, false, &only);
  const std::set<uint32_t> own(t.wires[size_t(c.wire)].tracks.begin(), t.wires[size_t(c.wire)].tracks.end());
  DrawnConnection out;
  for (Track& x : trial.tracks) (own.contains(x.id) ? out.tracks : out.board).push_back(x);
  if (out.tracks.empty()) return out;
  // From `from` to `to`, whichever way the realiser went.
  if ((out.tracks.back().b.v() - c.from).len() < (out.tracks.front().a.v() - c.from).len()) {
    r::reverse(out.tracks);
    for (Track& x : out.tracks) std::swap(x.a, x.b);
  }
  if (c.freeFrom) out.tracks.front().a = Point(c.from);
  if (c.freeTo) out.tracks.back().b = Point(c.to);
  for (Track& x : out.tracks) x.id = 0;
  return out;
}

std::optional<WireThrough> wireThrough(const Board& b, const Topology& live, int wire, Vec2 p, bool keepModel) {
  if (wire < 0 || wire >= int(live.wires.size())) return std::nullopt;
  const Wire was = live.wires[size_t(wire)];
  if (was.locked || was.pair >= 0 || was.net < 0 || was.end[0] < 0 || was.end[1] < 0 || b.flexFixed(was.net)) return std::nullopt;
  Topology t = live;
  LayerMesh* m = t.mesh(was.layer);
  if (!m) return std::nullopt;
  // The wire out of the model: its crossings, those of its own pads' sides too, and its tracks out of the board.
  {
    Wire& w = t.wires[size_t(wire)];
    std::vector<int> edges;
    for (int cid : w.cross) {
      const int e = t.crossings[size_t(cid)].edge;
      std::erase(m->edges[size_t(e)].cross, cid);
      t.crossings[size_t(cid)] = Crossing{};
      edges.push_back(e);
    }
    for (Edge& E : m->edges)
      if (E.along == wire) E.along = -1;
    w.cross.clear();
    w.end[0] = w.end[1] = -1;
    w.locked = true;
    w.tracks.clear();
    for (int e : edges) refreshEdge(t, *m, e);
  }
  bool isFree = false;
  const int j = connectionEnd(t, *m, p, t.owners[size_t(was.end[1])].c, was.net, was.width, isFree);
  if (j < 0 || !isFree) return std::nullopt;
  const int nWas = int(t.wires.size());
  // The two legs laid in a model: from the wire's first end to the point, from the point to its other end.
  struct Laid {
    Topology t;
    int legs[2] = {-1, -1};
    double length = 0;  // as the search counts it (a squeezed gap at the price of its deficit many times over)
    double taut = 0;    // pulled taut: what the variants are compared by
    bool squeezed = false;
    std::vector<int> castled;
    double othersBefore = 0, othersAfter = 0;
  };
  static const bool debug = std::getenv("XR_FS_DEBUG") != nullptr;
  auto layLegs = [&](Laid& l, bool squeeze) {
    Topology& t = l.t;
    LayerMesh* m = t.mesh(was.layer);
    for (int k = 0; k < 2; ++k) {
      Wire w;
      w.net = was.net;
      w.layer = was.layer;
      w.width = was.width;
      w.widthMin = was.widthMin;
      w.clr = was.clr;
      w.end[0] = k == 0 ? was.end[0] : j;
      w.end[1] = k == 0 ? j : was.end[1];
      w.endVertex[0] = wireEndVertex(t, *m, w.end[0], t.owners[size_t(w.end[1])].c);
      w.endVertex[1] = wireEndVertex(t, *m, w.end[1], t.owners[size_t(w.end[0])].c);
      l.legs[k] = int(t.wires.size());
      t.wires.push_back(std::move(w));
      std::optional<RelayPath> path = findRelay(t, l.legs[k]);
      const double line = (t.owners[size_t(t.wires[size_t(l.legs[k])].end[0])].c - t.owners[size_t(t.wires[size_t(l.legs[k])].end[1])].c).len();
      if (squeeze && (!path || path->length > 3 * line + 5 * kNmPerMm))
        if (std::optional<RelayPath> tight = findRelay(t, l.legs[k], nullptr, nullptr, true); tight && (!path || tight->length < path->length)) {
          path = tight;
          l.squeezed = true;
        }
      if (!path) return false;
      applyRelay(t, l.legs[k], *path);
      l.length += path->length;
      l.taut += tautLength(t, l.legs[k]);
      if (debug) {
        std::println(stderr, "  wireThrough: leg {} of {} crossings, {:.3f} mm{}", k, t.wires[size_t(l.legs[k])].cross.size(), path->length / 1e6, path->along ? ", along an edge" : "");
        for (int cid : t.wires[size_t(l.legs[k])].cross) {
          const Edge& E = m->edges[size_t(t.crossings[size_t(cid)].edge)];
          const Vertex& u = m->verts[size_t(E.v[0])];
          const Vertex& v = m->verts[size_t(E.v[1])];
          std::println(stderr, "    across [owner {} kind {} ({:.3f}, {:.3f})] - [owner {} kind {} ({:.3f}, {:.3f})], {} of {}", u.owner, int(t.owners[size_t(u.owner)].kind), u.p.x / 1e6, u.p.y / 1e6, v.owner,
                       int(t.owners[size_t(v.owner)].kind), v.p.x / 1e6, v.p.y / 1e6, int(r::find(E.cross, cid) - E.cross.begin()), E.cross.size());
        }
      }
    }
    return true;
  };
  // What a variant costs: the legs pulled taut and what the others grew by; a squeezed one at a handicap.
  const double kSqueezed = 2.0 * kNmPerMm;
  auto score = [&](const Laid& l) { return l.taut + l.othersAfter - l.othersBefore + (l.squeezed ? kSqueezed : 0.0); };
  // The wire led round what is in its way.
  std::optional<Laid> round = Laid{t};
  if (!layLegs(*round, true)) round.reset();
  // ... or a castling: the wires of other nets that the straight legs cross as they are drawn — the wires the hand
  // dragged this one across — are taken out, the legs laid without them, and they laid anew after the legs, the
  // shorter first: they go round this wire's ends, as it would have gone round theirs. Taken when it is shorter
  // in sum (or the only way).
  std::optional<Laid> castling;
  {
    std::map<uint32_t, int> wireOfTrack;
    for (int wi = 0; wi < nWas; ++wi) {
      const Wire& x = t.wires[size_t(wi)];
      if (wi == wire || x.layer != was.layer || x.net == was.net || x.net < 0 || x.locked || x.pair >= 0 || x.end[0] < 0 || x.end[1] < 0 || b.flexFixed(x.net)) continue;
      for (uint32_t id : x.tracks) wireOfTrack[id] = wi;
    }
    const Vec2 pts[3] = {t.owners[size_t(was.end[0])].c, t.owners[size_t(j)].c, t.owners[size_t(was.end[1])].c};
    // ... and, before those, the wires the hand itself went across: between the point and the wire where it lay
    // nearest. Those first, then the others by how near the point they lie (a long leg's straight line crosses
    // wires all over the board: D1 of Arcs dragged under the via REST starts from had REST seventh of nine).
    Vec2 grabbed = pts[1];
    {
      double best = std::numeric_limits<double>::max();
      const std::set<uint32_t> own(was.tracks.begin(), was.tracks.end());
      for (const Track& x : b.tracks) {
        if (!own.contains(x.id)) continue;
        const Vec2 mid = x.mid ? x.mid->v() : (x.a.v() + x.b.v()) * 0.5;
        for (const auto& [u, v] : {std::pair{x.a.v(), mid}, std::pair{mid, x.b.v()}})
          if (const Vec2 q = closestPointOnSegment(pts[1], u, v); (q - pts[1]).len() < best) best = (q - pts[1]).len(), grabbed = q;
      }
    }
    std::map<int, double> near;  // per wire crossed: 0 under the hand, else how far from the point
    for (const Track& x : b.tracks) {
      if (!x.id || x.layer != was.layer) continue;
      const auto it = wireOfTrack.find(x.id);
      if (it == wireOfTrack.end()) continue;
      const Vec2 mid = x.mid ? x.mid->v() : (x.a.v() + x.b.v()) * 0.5;
      for (const auto& [u, v] : {std::pair{x.a.v(), mid}, std::pair{mid, x.b.v()}}) {
        double d = -1;
        if (segmentsIntersect(grabbed, pts[1], u, v)) d = 0;
        else if (segmentsIntersect(pts[0], pts[1], u, v) || segmentsIntersect(pts[1], pts[2], u, v)) d = distPointSegment(pts[1], u, v) + 1;
        if (d < 0) continue;
        auto [at, fresh] = near.try_emplace(it->second, d);
        if (!fresh) at->second = std::min(at->second, d);
      }
    }
    std::vector<int> crossed;
    for (const auto& [wi, d] : near) crossed.push_back(wi);
    r::sort(crossed, {}, [&](int wi) { return std::pair(near[wi], wi); });
    // Which of them: each alone, two together (of four at most), all of them — the least in sum; a wire that was
    // only brushed by the straight line stays where it lies.
    // `othersFirst`: they are laid before the legs, with the dragged wire away — where its legs laid first take
    // the old side again further on, and the others can only go round the hook at the point (D1 and REST of Arcs:
    // drawn, the hook is gone and all lies as it lay), they take the side the wire leaves and the legs the other.
    auto castle = [&](const std::vector<int>& set, bool othersFirst) -> std::optional<Laid> {
      Laid c{t};
      std::vector<std::pair<double, int>> order;
      for (int x : set) {
        order.push_back({tautLength(c.t, x), x});
        c.othersBefore += order.back().first;
        takeOut(c.t, x);
      }
      r::sort(order);
      // (The legs may squeeze in: the point the hand holds is a vertex of its own in a narrow place, and gone
      // when the wire is laid; a squeezed variant is taken at a handicap, and shown as one.)
      bool ok = othersFirst || layLegs(c, true);
      for (size_t i = 0; ok && i < order.size(); ++i) {
        const int x = order[i].second;
        const std::optional<RelayPath> path = findRelay(c.t, x);
        if (!(ok = path.has_value())) break;
        applyRelay(c.t, x, *path);
        c.othersAfter += tautLength(c.t, x);
      }
      ok = ok && (!othersFirst || layLegs(c, true));
      if (debug)
        std::println(stderr, "  wireThrough: castling with {} wire(s) ({}...{}): {}{}; legs {:.3f} mm and the others {:.3f} -> {:.3f} mm, round them {:.3f} mm", set.size(), set.front(),
                     othersFirst ? ", they first" : "", ok ? "laid" : "no way", c.squeezed ? ", squeezed" : "", c.taut / 1e6, c.othersBefore / 1e6, c.othersAfter / 1e6, round ? round->taut / 1e6 : -1.0);
      if (!ok) return std::nullopt;
      c.castled = set;
      return c;
    };
    if (crossed.size() > 6) crossed.resize(6);
    std::vector<std::vector<int>> sets;
    for (int x : crossed) sets.push_back({x});
    if (crossed.size() <= 4)
      for (size_t i = 0; i < crossed.size(); ++i)
        for (size_t k = i + 1; k < crossed.size(); ++k) sets.push_back({crossed[i], crossed[k]});
    if (crossed.size() > 2) sets.push_back(crossed);
    auto sum = [&](const Laid& l) { return score(l); };
    for (const std::vector<int>& set : sets)
      for (bool othersFirst : {false, true})
        if (std::optional<Laid> c = castle(set, othersFirst); c && (!castling || sum(*c) < sum(*castling))) castling = std::move(c);
  }
  if (!round && !castling) return std::nullopt;
  const double kCastlingGain = 0.2 * kNmPerMm;
  const bool castle = castling && (!round || score(*castling) < score(*round) - kCastlingGain);
  Laid& laid = castle ? *castling : *round;
  t = std::move(laid.t);
  m = t.mesh(was.layer);
  WireThrough out;
  out.squeezed = laid.squeezed;
  out.length = laid.length;
  out.castled = laid.castled;
  const int legs[2] = {laid.legs[0], laid.legs[1]};
  if (keepModel) out.model = std::make_shared<Topology>(t);
  // Drawn: the two legs and the wires of other nets they share an edge with, the rest of the net standing.
  Board trial = b;
  {
    const std::set<uint32_t> old(was.tracks.begin(), was.tracks.end());
    std::erase_if(trial.tracks, [&](const Track& x) { return old.contains(x.id); });
  }
  for (int wi = 0; wi < int(t.wires.size()); ++wi)
    if (t.wires[size_t(wi)].net == was.net && wi != legs[0] && wi != legs[1]) t.wires[size_t(wi)].locked = true;
  RealizeStats stats;
  int drawn = 0;
  std::vector<int> only{legs[0], legs[1]};
  only.insert(only.end(), out.castled.begin(), out.castled.end());
  drawModel(trial, t, true, stats, drawn, false, &only);
  for (int x : out.castled) {
    const std::set<uint32_t> own(t.wires[size_t(x)].tracks.begin(), t.wires[size_t(x)].tracks.end());
    const size_t had = out.others.size();
    for (const Track& tr : trial.tracks)
      if (own.contains(tr.id)) out.others.push_back(tr);
    if (out.others.size() == had) return std::nullopt;
    for (size_t i = had; i < out.others.size(); ++i) out.others[i].id = 0;
  }
  const Vec2 at = t.owners[size_t(j)].c;
  for (int k = 0; k < 2; ++k) {
    const std::set<uint32_t> own(t.wires[size_t(legs[k])].tracks.begin(), t.wires[size_t(legs[k])].tracks.end());
    std::vector<Track> leg;
    for (const Track& x : trial.tracks)
      if (own.contains(x.id)) leg.push_back(x);
    if (leg.empty()) return std::nullopt;
    // The first leg ends at the point, the second starts there, whichever way the realiser went.
    const bool endsThere = (leg.back().b.v() - at).len() < (leg.front().a.v() - at).len();
    if (endsThere != (k == 0)) {
      r::reverse(leg);
      for (Track& x : leg) std::swap(x.a, x.b);
    }
    for (Track& x : leg) {
      x.id = 0;
      out.tracks.push_back(x);
    }
  }
  // The net as whole as it was: a wire that lay over a pad of its net on its way (and was that pad's connection)
  // is not led off it.
  {
    std::vector<char> nets(b.nets.size(), 0);
    if (was.net >= 0) nets[size_t(was.net)] = 1;
    Board led = b;
    std::set<uint32_t> old(was.tracks.begin(), was.tracks.end());
    for (int x : out.castled) {
      nets[size_t(live.wires[size_t(x)].net)] = 1;
      old.insert(live.wires[size_t(x)].tracks.begin(), live.wires[size_t(x)].tracks.end());
    }
    std::erase_if(led.tracks, [&](const Track& x) { return old.contains(x.id); });
    led.tracks.insert(led.tracks.end(), out.tracks.begin(), out.tracks.end());
    led.tracks.insert(led.tracks.end(), out.others.begin(), out.others.end());
    if (Connectivity::compute(led, nets).ratsnest.size() > Connectivity::compute(b, nets).ratsnest.size()) return std::nullopt;
  }
  return out;
}

bool leadWireThrough(Board& b, Topology& t, int wire, Vec2 p) {
  std::optional<WireThrough> way = wireThrough(b, t, wire, p, true);
  if (!way) return false;
  if (!way->castled.empty() && way->model) {
    // A castling: the model with the wires on their new sides is drawn whole — the others lie where the old sides
    // put them, and the preview's tracks among those would cross them, the model built from such a drawing
    // losing the change of sides (Arcs as TopoR routed it, not yet shaped). Then as below: the model of that
    // drawing, where the two legs are one wire again, and its shape.
    Board nb = b;
    const std::set<uint32_t> gone(t.wires[size_t(wire)].tracks.begin(), t.wires[size_t(wire)].tracks.end());
    std::erase_if(nb.tracks, [&](const Track& x) { return gone.contains(x.id); });
    Topology nt = std::move(*way->model);
    RealizeStats stats;
    int drawn = 0;
    drawModel(nb, nt, true, stats, drawn);
    Topology::assignIds(nb);
    b = std::move(nb);
    t = Topology();
    t.build(b);
    F5ModelOptions o;
    o.branches = false;
    runF5Model(b, t, o);
    for (Track& x : b.tracks) x.edited = false;
    return true;
  }
  const Board old = b;
  std::set<uint32_t> gone(t.wires[size_t(wire)].tracks.begin(), t.wires[size_t(wire)].tracks.end());
  for (int x : way->castled) gone.insert(t.wires[size_t(x)].tracks.begin(), t.wires[size_t(x)].tracks.end());  // (a castling: they lie anew)
  std::erase_if(b.tracks, [&](const Track& x) { return gone.contains(x.id); });
  for (const std::vector<Track>* list : {&way->tracks, &way->others})
    for (Track x : *list) {
      x.edited = true;
      b.tracks.push_back(x);
    }
  Topology::assignIds(b);
  if (!t.follow(old, b)) {
    t = Topology();
    t.build(b);
  }
  // (All the wires drawn, as Freestyle's moves draw them: the wires the new way passes have to move over, and those
  // next to them; drawn alone with its ring, the wire left half a hundred conflicts with what lay as before.)
  F5ModelOptions o;
  o.branches = false;  // (the wire was led by hand: the net's tree is not made anew behind the hand)
  runF5Model(b, t, o);
  for (Track& x : b.tracks) x.edited = false;
  return true;
}

F5ModelResult runF5Model(Board& b, Topology& t, const F5ModelOptions& o) {
  ProfScope pAll("F5 model total");
  F5ModelResult r;
  r.untangled = resolveCrossings(b, t);
  r.ledOut = leadOutOfCopper(b, t);
  // Stopped by a violation, the board is as it was: what the simplifying takes out goes with a drawing only.
  struct {
    std::vector<Track> tracks;
    std::vector<Via> vias;
    std::vector<ZippedWire> zips;
    std::vector<Serpent> serpents;
  } was;
  if (o.simplify) {
    was = {b.tracks, b.vias, b.zips, b.serpents};
    const SimplifyResult sr = simplifyNets(b, t);
    r.spareLinks = sr.links;
    r.spareVias = sr.vias;
  }
  if (!prepareModel(t, o.flips, o.weighted, r.flips, r.violations)) {
    if (o.simplify) {
      b.tracks = std::move(was.tracks);
      b.vias = std::move(was.vias);
      b.zips = std::move(was.zips);
      b.serpents = std::move(was.serpents);
    }
    return r;
  }
  // Edited only: the branch points at the edited wires' ends balance, their wires alone drawn (the rest of the
  // board stays as it lies).
  std::vector<int> balanced;
  if (o.editedOnly) {
    std::set<uint32_t> edited;
    for (const Track& tr : b.tracks)
      if (tr.edited && tr.id) edited.insert(tr.id);
    for (const Wire& w : t.wires)
      if (!w.locked && (w.rerouted || r::any_of(w.tracks, [&](uint32_t id) { return edited.contains(id); })))
        for (int e : w.end)
          if (e >= 0 && t.owners[size_t(e)].kind == Owner::Kind::Junction && !r::contains(balanced, e)) balanced.push_back(e);
  }
  drawModel(b, t, o.direct, r.stats, r.wires, o.editedOnly);
  r.drawn = true;
  if (o.junctions && o.direct && (!o.editedOnly || !balanced.empty()) &&
      r::any_of(t.owners, [](const Owner& x) { return x.kind == Owner::Kind::Junction && x.layers != 0 && !x.locked; })) {
    ProfScope p("F5 model: branch points");
    OptimizeModelOptions mo;
    mo.owners = balanced;
    mo.simplify = false;
    mo.branches = false;
    mo.flips = false;
    mo.vias = false;
    mo.clasps = false;
    mo.merge = false;
    mo.hold = 3;
    mo.decay = 0.6;
    mo.floor = 0.05 * kNmPerMm;
    OptimizeModelResult jr = optimizeModel(b, t, mo);
    if (jr.drawn) {
      r.junctionMoves = jr.junctionMoves;
      r.stats = jr.stats;
    }
  }
  static const bool noBranches = std::getenv("XR_NO_BRANCHES") != nullptr;
  if (o.branches && !o.editedOnly && o.direct && !noBranches) {
    ProfScope p("F5 model: the nets' trees");
    RefineModelOptions bo = branchesOnly();
    bo.clasps = false;  // (F5 leaves the clasps where they are, as TopoR's does)
    const RefineModelResult br = refineModel(b, t, bo);
    r.branches = br.branches;
    r.reattached = br.reattached;
    r.branchesMerged = br.branchesMerged;
    r.spareVias += br.viasRemoved;  // (the hops that jumped nothing, with their vias)
    if (br.drawn && (br.branches > 0 || br.reattached > 0 || br.branchesMerged > 0 || br.viasRemoved > 0)) r.stats = br.stats;
  }
  for (const Violation& v : t.violations)
    if (v.kind == Violation::Kind::Overflow || v.kind == Violation::Kind::OutsideBoard || v.kind == Violation::Kind::Blocked) r.violations.push_back(v);
  return r;
}

std::vector<DrcViolation> topologyViolations(const Board& b, const Topology& t, const std::vector<Violation>& vs) {
  std::map<uint32_t, int> trackOfId;
  for (int i = 0; i < int(b.tracks.size()); ++i)
    if (b.tracks[i].id) trackOfId[b.tracks[i].id] = i;
  auto trackOf = [&](int wire) -> std::optional<ItemRef> {
    if (wire < 0 || wire >= int(t.wires.size())) return std::nullopt;
    for (uint32_t id : t.wires[wire].tracks)
      if (auto it = trackOfId.find(id); it != trackOfId.end()) return ItemRef{ItemType::Track, it->second};
    return std::nullopt;
  };
  auto netOf = [&](int wire) { return wire >= 0 && wire < int(t.wires.size()) ? b.netName(t.wires[wire].net) : std::string("?"); };
  // The place the model names for a crossing is the edge where the order of the two wires turns, which may
  // be millimetres from where their tracks touch (MinVia_standard_routing, D4 through the pad of PA1: 7 mm).
  // With tracks on both sides, the mark goes where the two come nearest.
  auto polylines = [&](int wire, LayerId layer) {
    std::vector<Polyline> out;
    if (wire < 0 || wire >= int(t.wires.size())) return out;
    for (uint32_t id : t.wires[size_t(wire)].tracks)
      if (auto it = trackOfId.find(id); it != trackOfId.end() && b.tracks[it->second].layer == layer) out.push_back(b.tracks[it->second].path());
    return out;
  };
  auto nearest = [&](int wireA, int wireB, LayerId layer) -> std::optional<Vec2> {
    const std::vector<Polyline> pa = polylines(wireA, layer), pb = polylines(wireB, layer);
    double best = std::numeric_limits<double>::max();
    std::optional<Vec2> at;
    for (const Polyline& x : pa)
      for (size_t i = 0; i + 1 < x.size(); ++i)
        for (const Polyline& y : pb)
          for (size_t j = 0; j + 1 < y.size(); ++j) {
            const double dd = distSegmentSegment(x[i], x[i + 1], y[j], y[j + 1]);
            if (dd >= best) continue;
            best = dd;
            if (segmentsIntersect(x[i], x[i + 1], y[j], y[j + 1])) {
              const Vec2 r = x[i + 1] - x[i], s = y[j + 1] - y[j];
              const double den = r.cross(s);
              at = std::abs(den) > 1e-9 ? x[i] + r * ((y[j] - x[i]).cross(s) / den) : x[i];
            } else {
              // The nearest pair of points: one is an end of a segment, the other its foot on the other.
              Vec2 p = x[i], q = y[j];
              double dmin = std::numeric_limits<double>::max();
              for (Vec2 e : {x[i], x[i + 1]})
                if (const Vec2 f = closestPointOnSegment(e, y[j], y[j + 1]); (f - e).len() < dmin) dmin = (f - e).len(), p = e, q = f;
              for (Vec2 e : {y[j], y[j + 1]})
                if (const Vec2 f = closestPointOnSegment(e, x[i], x[i + 1]); (f - e).len() < dmin) dmin = (f - e).len(), p = f, q = e;
              at = (p + q) * 0.5;
            }
          }
    return at;
  };
  std::vector<DrcViolation> out;
  for (const Violation& v : vs) {
    DrcViolation d;
    d.type = DrcViolation::Type::Topology;
    d.pos = v.pos;
    d.layer = v.layer;
    using K = Violation::Kind;
    switch (v.kind) {
      case K::Crossing:
        d.message = std::format("wires crossing: {} / {}", netOf(v.wireA), netOf(v.wireB));
        if (auto p = nearest(v.wireA, v.wireB, v.layer)) d.pos = *p;
        break;
      case K::ThroughPad: {
        // ... and whose: the pad by its component and number, a via, a pour, with its net.
        std::string whose = "another net's copper";
        if (v.owner >= 0 && v.owner < int(t.owners.size())) {
          const Owner& o = t.owners[size_t(v.owner)];
          const std::string net = o.net >= 0 && o.net < int(b.nets.size()) ? b.netName(o.net) : std::string("no net");
          if ((o.kind == Owner::Kind::Pad || o.kind == Owner::Kind::Hole) && o.pad >= 0 && o.pad < int(b.pads.size())) {
            const Pad& pd = b.pads[size_t(o.pad)];
            whose = std::format("the {} {}.{} ({})", o.kind == Owner::Kind::Hole ? "hole of the pad" : "pad", pd.component >= 0 ? b.components[size_t(pd.component)].ref : std::string("?"), pd.number, net);
          } else if (o.kind == Owner::Kind::Via) {
            whose = std::format("a via ({})", net);
          } else if (o.kind == Owner::Kind::Zone) {
            whose = std::format("a copper area ({})", net);
          } else {
            whose = std::format("copper of {}", net);
          }
        }
        d.message = std::format("wire {} through {}", netOf(v.wireA), whose);
        break;
      }
      case K::OutsideBoard: d.message = std::format("wire {} the mesh does not hold", netOf(v.wireA)); break;
      case K::Blocked: d.message = std::format("wire {} through a keepout, no way round", netOf(v.wireA)); break;
      case K::Overflow: d.message = std::format("edge overflowing by {:.3f} mm", v.deficit / 1e6); break;
    }
    if (auto a = trackOf(v.wireA)) d.a = *a;
    if (auto c = trackOf(v.wireB)) {
      d.b = *c;
      d.hasB = true;
    } else if (v.kind == K::ThroughPad && v.owner >= 0 && v.owner < int(t.owners.size()) && t.owners[v.owner].pad >= 0) {
      d.b = ItemRef{ItemType::Pad, t.owners[v.owner].pad};
      d.hasB = true;
    }
    out.push_back(std::move(d));
  }
  return out;
}

}  // namespace xr::topo
