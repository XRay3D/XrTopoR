#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>

#include "core/Connectivity.h"
#include "drc/Drc.h"
#include "io/BoardIO.h"
#include "router/topo/Buses.h"
#include "router/topo/Optimizer.h"
#include "router/topo/TopoMesh.h"
#include "router/topo/TopoRouter.h"

using namespace xr;

static std::string data(const char* name) { return std::string(XR_TEST_DATA) + "/" + name; }

static int clearanceViolations(const Board& b) {
  int n = 0;
  for (auto& v : runDrc(b))
    if (v.type != DrcViolation::Type::Unconnected) ++n;
  return n;
}

TEST(Router, AstableFullyRoutedAndClean) {
  auto b = io::loadBoard(data("astable.kicad_pcb"));
  ASSERT_TRUE(b);
  topo::RouterOptions o;
  auto r = topo::routeBoard(**b, o);
  EXPECT_EQ(r.routed, r.connections);
  EXPECT_EQ(Connectivity::compute(**b).ratsnest.size(), 0u);
  EXPECT_EQ(clearanceViolations(**b), 0);
  bool hasArc = false;
  for (auto& t : (*b)->tracks) hasArc |= t.isArc();
  EXPECT_TRUE(hasArc);
}

// The nets laid anew one by one at a dear via, and the finals on the model: 22 and 51 vias before, now 12 and 21 (medians
// over the via costs), nothing in violation.
TEST(Router, FewViasAndNoConflicts) {
  for (auto [file, most] : {std::pair("tt.kicad_pcb", 16u), {"adg508f_tester_v11.kicad_pcb", 34u}}) {
    SCOPED_TRACE(file);
    auto b = io::loadBoard(data(file));
    ASSERT_TRUE(b);
    auto r = topo::routeBoard(**b, {});
    EXPECT_EQ(r.routed, r.connections);
    EXPECT_EQ(Connectivity::compute(**b).ratsnest.size(), 0u);
    EXPECT_EQ(clearanceViolations(**b), 0);
    EXPECT_LE((*b)->vias.size(), most);
    EXPECT_EQ(r.vias, int((*b)->vias.size()));
  }
}

// A board with no room for all: what does not fit is left open and told of, not laid over the others (hundreds of
// violations before, 0 to 1 now over the via costs, 17 to 25 connections of 232 open).
TEST(Router, WhatDoesNotFitIsLeftOpen) {
  auto b = io::loadBoard(data("topor/Example_04/Arcs_master.pcb"));
  ASSERT_TRUE(b);
  auto r = topo::routeBoard(**b, {});
  EXPECT_LE(clearanceViolations(**b), 10);
  EXPECT_LE(r.failed, 35);
  EXPECT_EQ(r.failed, int(Connectivity::compute(**b).ratsnest.size()));
}

// Stopped before anything is laid, or on the way: what is told to be open is what is open.
TEST(Router, AStoppedRunTellsWhatIsOpen) {
  for (int after : {0, 40, 80}) {
    SCOPED_TRACE(after);
    auto b = io::loadBoard(data("tt.kicad_pcb"));
    ASSERT_TRUE(b);
    std::atomic<bool> stop = after == 0;
    int calls = 0;
    topo::RouterOptions o;
    o.fillZones = false;  // (the pour joins pads of its own)
    o.cancel = &stop;
    o.progress = [&](int, int, const std::string&) { if (++calls >= after) stop = true; };
    auto r = topo::routeBoard(**b, o);
    EXPECT_TRUE(r.cancelled);
    EXPECT_EQ(r.failed, int(Connectivity::compute(**b).ratsnest.size()));
    EXPECT_EQ(r.routed + r.failed, r.connections);
  }
}

// Some nets routed among the others' wires: those are where they were, and as free or fixed as they were (the finals
// fix them for their own time).
TEST(Router, OtherNetsStayAsTheyAre) {
  auto lb = io::loadBoard(data("tt.kicad_pcb"));
  ASSERT_TRUE(lb);
  Board& b = **lb;
  topo::RouterOptions o;
  for (size_t n = 1; n < b.nets.size() && o.nets.size() < 5; n += 4) o.nets.push_back(b.nets[n].name);
  auto asked = [&](int net) { return net >= 0 && r::contains(o.nets, b.nets[size_t(net)].name); };
  for (size_t i = 0; i < b.tracks.size(); i += 3) b.tracks[i].locked = !asked(b.tracks[i].net);
  auto others = [&] {
    std::vector<std::tuple<int, Point, Point, bool>> tracks;
    std::vector<std::tuple<int, Point, bool>> vias;
    for (const Track& t : b.tracks)
      if (!asked(t.net)) tracks.push_back({t.net, t.a, t.b, t.locked});
    for (const Via& v : b.vias)
      if (!asked(v.net)) vias.push_back({v.net, v.pos, v.locked});
    return std::pair(tracks, vias);
  };
  const auto was = others();
  topo::routeBoard(b, o);
  EXPECT_TRUE(others() == was);
  EXPECT_EQ(Connectivity::compute(b).ratsnest.size(), 0u);
}

// A locked track of a net to be routed that comes to no pad is an end of the net as a pad is: it stays where it is and
// is joined. One that lies in an area of its net is the pour's to join.
TEST(Router, LockedPiecesAreJoined) {
  for (unsigned step : {3u, 5u, 7u}) {
    SCOPED_TRACE(step);
    auto lb = io::loadBoard(data("tt.kicad_pcb"));
    ASSERT_TRUE(lb);
    Board& b = **lb;
    for (size_t i = 0; i < b.tracks.size(); i += step) b.tracks[i].locked = true;
    auto fixed = [&] {
      std::vector<std::tuple<int, int, Point, Point>> v;
      for (const Track& t : b.tracks)
        if (t.locked) v.push_back({t.net, t.layer, t.a, t.b});
      return v;
    };
    const auto was = fixed();
    std::erase_if(b.tracks, [](const Track& t) { return !t.locked; });
    std::erase_if(b.vias, [](const Via& v) { return !v.locked; });
    const Connectivity c = Connectivity::compute(b);
    ASSERT_TRUE(r::any_of(c.trackCluster, [&](int cl) { return cl >= 0 && !r::contains(c.padCluster, cl); }));
    const auto res = topo::routeBoard(b, {});
    EXPECT_TRUE(fixed() == was);
    EXPECT_EQ(res.failed, int(Connectivity::compute(b).ratsnest.size()));
    EXPECT_EQ(res.failed, 0);
    EXPECT_EQ(clearanceViolations(b), 0);
  }
}

// What cannot be joined is said not to be: a locked piece shut in by a keepout.
TEST(Router, APieceShutInIsNotRouted) {
  auto lb = io::loadBoard(data("astable.kicad_pcb"));
  ASSERT_TRUE(lb);
  Board& b = **lb;
  auto longest = r::max_element(b.tracks, {}, &Track::length);
  Track piece = *longest;
  b.clearRouting(false);
  b.zones.clear();
  piece.locked = true;
  const Vec2 mid = (piece.a.v() + piece.b.v()) * 0.5, d = (piece.b.v() - piece.a.v()).normalized() * (0.3 * kNmPerMm);
  piece.a = Point(mid - d);
  piece.b = Point(mid + d);
  b.tracks.push_back(piece);
  Keepout k;
  Graphic g;
  g.kind = GraphicKind::Circle;
  g.a = mid;
  g.b = mid + Vec2{1.0 * kNmPerMm, 0};
  k.shape = {g};
  b.keepouts.push_back(k);
  const auto res = topo::routeBoard(b, {});
  EXPECT_GE(res.failed, 1);
  EXPECT_EQ(res.failed, int(Connectivity::compute(b).ratsnest.size()));
}

TEST(Router, Adg508fDsn) {
  auto b = io::loadBoard(data("adg508f_single.dsn"));
  ASSERT_TRUE(b);
  topo::RouterOptions o;
  auto r = topo::routeBoard(**b, o);
  EXPECT_EQ(r.routed, r.connections);
  EXPECT_LE(clearanceViolations(**b), 2);
  // Session export round trip keeps the routing.
  std::string ses = io::writeSes(**b);
  auto b2 = io::loadBoard(data("adg508f_single.dsn"));
  ASSERT_TRUE(io::applySes(**b2, ses));
  EXPECT_EQ((*b2)->vias.size(), (*b)->vias.size());
  EXPECT_EQ(Connectivity::compute(**b2).ratsnest.size(), 0u);
}

TEST(Router, SelectedNetsOnly) {
  auto b = io::loadBoard(data("astable.kicad_pcb"));
  ASSERT_TRUE(b);
  (*b)->clearRouting(false);
  topo::RouterOptions o;
  o.nets = {"GND"};
  auto r = topo::routeBoard(**b, o);
  EXPECT_GT(r.routed, 0);
  for (auto& t : (*b)->tracks) EXPECT_EQ((*b)->nets[t.net].name, "GND");
}

// Buses (Buses.h): a bus between two connectors and 32 nets across it are laid the bus first on one layer, so that
// the nets across take the other (RouterOptions::buses); laid in order of length the bus dove under them (157 vias,
// now 67). Two buses
// across each other go on different layers; a bus twisted end to end is no bus.
TEST(Router, BusOnOneLayer) {
  auto b = io::loadBoard(data("buses/bus_mixed.fst"));
  ASSERT_TRUE(b);
  auto layers = (*b)->copperLayers();
  auto buses = topo::findBuses(**b, {layers.begin(), layers.end()});
  ASSERT_EQ(buses.size(), 1u);
  EXPECT_EQ(buses[0].nets.size(), 16u);
  ASSERT_GE(buses[0].layer, 0);
  topo::RouterOptions o;
  o.buses = true;
  auto r = topo::routeBoard(**b, o);
  EXPECT_EQ(r.routed, r.connections);
  EXPECT_EQ(clearanceViolations(**b), 0);
  EXPECT_LT(r.vias, 100);
  for (auto& t : (*b)->tracks)
    if (r::contains(buses[0].nets, t.net)) EXPECT_EQ(t.layer, buses[0].layer) << (*b)->nets[t.net].name;

  auto cross = io::loadBoard(data("buses/bus_cross.fst"));
  ASSERT_TRUE(cross);
  auto two = topo::findBuses(**cross, {layers.begin(), layers.end()});
  ASSERT_EQ(two.size(), 2u);
  EXPECT_NE(two[0].layer, two[1].layer);

  auto twisted = io::loadBoard(data("buses/bus_twisted.fst"));
  ASSERT_TRUE(twisted);
  EXPECT_TRUE(topo::findBuses(**twisted, {layers.begin(), layers.end()}).empty());
}

TEST(Optimizer, MovesViasWithoutBreakingAnything) {
  auto b = io::loadBoard(data("adg508f_single.dsn"));
  ASSERT_TRUE(b);
  topo::routeBoard(**b, {});
  size_t unrouted = Connectivity::compute(**b).ratsnest.size();
  int before = clearanceViolations(**b);
  topo::OptimizeOptions o;
  o.iterations = 2;
  o.components = true;
  auto r = topo::optimize(**b, o);
  EXPECT_GT(r.viaMoves, 0);
  EXPECT_LE(r.lengthAfter, r.lengthBefore);
  EXPECT_LE(Connectivity::compute(**b).ratsnest.size(), unrouted);
  EXPECT_LE(clearanceViolations(**b), before);
}

namespace {

// A two-layer board 40 x 30 mm with through pads of one net at (5,15) and (35,15).
Board twoPads() {
  Board b;
  LayerId top = b.addLayer("Top", LayerKind::Copper, Side::Top);
  LayerId bot = b.addLayer("Bottom", LayerKind::Copper, Side::Bottom);
  b.layers[top].copperIndex = 0;
  b.layers[bot].copperIndex = 1;
  auto mm = [](double x, double y) { return Vec2{x * kNmPerMm, y * kNmPerMm}; };
  b.outline.push_back({mm(0, 0), mm(40, 0), mm(40, 30), mm(0, 30)});
  int net = b.addNet("A");
  for (Vec2 at : {mm(5, 15), mm(35, 15)}) {
    Component c;
    c.ref = "J" + std::to_string(b.components.size());
    c.pos = Point(at);
    Pad p;
    p.number = "1";
    p.component = int(b.components.size());
    p.net = net;
    p.shape.w = p.shape.h = mmToNm(1.6);
    p.drill = mmToNm(0.8);
    p.copper = b.allCopperMask();
    c.pads.push_back(int(b.pads.size()));
    b.pads.push_back(p);
    b.components.push_back(c);
    b.updatePadPositions(int(b.components.size()) - 1);
  }
  return b;
}

int keepoutViolations(const Board& b) {
  int n = 0;
  for (auto& v : runDrc(b))
    if (v.type == DrcViolation::Type::Keepout) ++n;
  return n;
}

}  // namespace

// Keepouts are obstacles for the autorouter: a wall across most of the board on the only routing
// layer is gone around; an area over the straight path on one layer leaves the other.
TEST(Router, Keepouts) {
  auto mm = [](double x, double y) { return Vec2{x * kNmPerMm, y * kNmPerMm}; };
  {
    Board b = twoPads();
    Keepout k;
    Graphic g;
    g.kind = GraphicKind::Line;
    g.a = mm(20, 0);
    g.b = mm(20, 24);
    k.shape.push_back(g);
    b.keepouts.push_back(k);
    topo::RouterOptions o;
    o.copperIndices = {0};
    auto r = topo::routeBoard(b, o);
    EXPECT_EQ(r.routed, r.connections);
    EXPECT_EQ(keepoutViolations(b), 0);
    double maxY = 0;
    for (auto& t : b.tracks) maxY = std::max({maxY, t.a.v().y, t.b.v().y});
    EXPECT_GT(maxY, 24 * kNmPerMm);  // around the end of the wall
  }
  {
    Board b = twoPads();
    Keepout k;
    k.layers = LayerMask(1) << b.topCopper();
    Graphic g;
    g.kind = GraphicKind::Poly;
    g.filled = true;
    g.pts = {mm(10, 2), mm(30, 2), mm(30, 28), mm(10, 28)};
    k.shape.push_back(g);
    b.keepouts.push_back(k);
    auto r = topo::routeBoard(b);
    EXPECT_EQ(r.routed, r.connections);
    EXPECT_EQ(keepoutViolations(b), 0);
    bool bottom = false;
    for (auto& t : b.tracks) bottom |= t.layer == b.bottomCopper();
    EXPECT_TRUE(bottom);
  }
}

// «Назначение цепей на слои»: a net assigned to the bottom is routed there.
TEST(Router, NetsOnAssignedLayers) {
  {
    Board free = twoPads();  // without the rule the route takes the top
    topo::routeBoard(free);
    ASSERT_FALSE(free.tracks.empty());
    EXPECT_EQ(free.tracks[0].layer, free.topCopper());
  }
  Board b = twoPads();
  DesignRules r;
  r.layerNets.push_back({true, "Bottom", {RuleNets{RuleNets::Kind::Net, "A"}}});
  b.rules = r;
  EXPECT_EQ(b.assignedLayers(0), LayerMask(1) << b.bottomCopper());
  auto res = topo::routeBoard(b);
  EXPECT_EQ(res.routed, res.connections);
  ASSERT_FALSE(b.tracks.empty());
  for (auto& t : b.tracks) EXPECT_EQ(t.layer, b.bottomCopper());
}

// Wires kept on the board are obstacles: a kept wire of another net across most of the only routing
// layer is gone around; a net removed from a routed board is routed again without violations against
// the rest, which stays as it was.
TEST(Router, KeptWiresAreObstacles) {
  auto mm = [](double x, double y) { return Vec2{x * kNmPerMm, y * kNmPerMm}; };
  {
    Board b = twoPads();
    int nb = b.addNet("B");
    Track wall;
    wall.a = Point(mm(20, 2));
    wall.b = Point(mm(20, 24));
    wall.width = mmToNm(0.3);
    wall.layer = b.topCopper();
    wall.net = nb;
    wall.locked = true;
    b.tracks.push_back(wall);
    if (const char* dump = std::getenv("XR_DUMP")) (void)io::saveBoard(b, dump);
    {
      topo::TopoMesh m;
      topo::MeshOptions mo;
      mo.viaDiameter = double(b.netClasses[0].viaDiameter);
      mo.clearance = double(b.netClasses[0].clearance);
      m.build(b, mo);
      int trackVerts = 0, barrier = 0;
      for (auto& v : m.verts) trackVerts += v.kind == topo::VKind::Track;
      for (auto& e : m.edges) barrier += e.blocked != 0 && e.net == nb;
      EXPECT_GE(trackVerts, 20);
      EXPECT_GE(barrier, 20);
    }
    for (int stage = 0; stage < 3; ++stage) {
      SCOPED_TRACE(stage == 0 ? "route only" : stage == 1 ? "with the optimiser" : "with the refinement");
      Board bb = b;
      topo::RouterOptions o;
      o.copperIndices = {0};
      o.ripupExisting = false;
      o.optimizeIterations = stage == 1 ? 2 : 0;
      o.refine = stage == 2;
      auto r = topo::routeBoard(bb, o);
      EXPECT_EQ(r.routed, r.connections);
      EXPECT_EQ(clearanceViolations(bb), 0);
      double maxY = 0;
      for (auto& t : bb.tracks)
        if (t.net != nb) maxY = std::max({maxY, t.a.v().y, t.b.v().y});
      EXPECT_GT(maxY, 24 * kNmPerMm);
    }
  }
  {
    auto lb = io::loadBoard(data("tt.kicad_pcb"));
    ASSERT_TRUE(lb);
    Board& b = **lb;
    ASSERT_EQ(Connectivity::compute(b).ratsnest.size(), 0u);
    // The net with the most wire is taken out.
    std::vector<double> len(b.nets.size(), 0);
    for (auto& t : b.tracks)
      if (t.net >= 0) len[size_t(t.net)] += (t.b.v() - t.a.v()).len();
    int net = int(r::max_element(len) - len.begin());
    std::erase_if(b.tracks, [&](const Track& t) { return t.net == net; });
    std::erase_if(b.vias, [&](const Via& v) { return v.net == net; });
    size_t others = b.tracks.size();
    int before = clearanceViolations(b);
    topo::RouterOptions o;
    o.ripupExisting = false;
    o.nets = {b.nets[size_t(net)].name};
    auto r = topo::routeBoard(b, o);
    EXPECT_EQ(r.routed, r.connections);
    EXPECT_EQ(Connectivity::compute(b).ratsnest.size(), 0u);
    EXPECT_LE(clearanceViolations(b), before);
    size_t kept = 0;
    for (auto& t : b.tracks) kept += t.net != net;
    EXPECT_EQ(kept, others);
  }
}

// Splitting a triangle at an inner point keeps the mesh consistent: every edge knows its two
// triangles, neighbours point back, vertices list their triangles, orientation stays positive.
TEST(Mesh, SplitTriangle) {
  Board b = twoPads();
  topo::TopoMesh m;
  topo::MeshOptions mo;
  mo.viaSites = false;
  m.build(b, mo);
  auto check = [&] {
    for (int t = 0; t < int(m.tris.size()); ++t) {
      const auto& T = m.tris[t];
      if (!T.inside) continue;
      Vec2 a = m.verts[T.v[0]].p, c = m.verts[T.v[1]].p, d = m.verts[T.v[2]].p;
      EXPECT_GT(orient(a, c, d), 0) << "triangle " << t;
      for (int i = 0; i < 3; ++i) {
        const auto& e = m.edges[T.e[i]];
        EXPECT_TRUE(e.t[0] == t || e.t[1] == t) << "edge of " << t;
        auto [lo, hi] = std::minmax(T.v[(i + 1) % 3], T.v[(i + 2) % 3]);
        EXPECT_EQ(lo, e.v[0]);
        EXPECT_EQ(hi, e.v[1]);
        if (T.nb[i] >= 0) {
          bool back = false;
          for (int x : m.tris[T.nb[i]].nb) back |= x == t;
          EXPECT_TRUE(back) << "neighbour of " << t;
        }
        bool listed = false;
        for (int x : m.verts[T.v[i]].tris) listed |= x == t;
        EXPECT_TRUE(listed) << "vertex list of " << t;
      }
    }
  };
  check();
  size_t tris0 = m.tris.size(), edges0 = m.edges.size(), verts0 = m.verts.size();
  int t = m.locate(Vec2{20 * kNmPerMm, 10 * kNmPerMm});
  ASSERT_GE(t, 0);
  const auto& T = m.tris[t];
  Vec2 c = (m.verts[T.v[0]].p + m.verts[T.v[1]].p + m.verts[T.v[2]].p) / 3.0;
  int v = m.splitTriangle(t, c, topo::VKind::ViaSite);
  EXPECT_EQ(size_t(v), verts0);
  EXPECT_EQ(m.tris.size(), tris0 + 2);
  EXPECT_EQ(m.edges.size(), edges0 + 3);
  EXPECT_EQ(m.verts[v].tris.size(), 3u);
  check();
  // Splitting one of the new triangles again works too.
  int t2 = m.locate(c + Vec2{1, 1});
  ASSERT_GE(t2, 0);
  const auto& T2 = m.tris[t2];
  Vec2 c2 = (m.verts[T2.v[0]].p + m.verts[T2.v[1]].p + m.verts[T2.v[2]].p) / 3.0;
  m.splitTriangle(t2, c2, topo::VKind::ViaSite);
  check();
}

// A flexibly fixed net is left as it is: its wires stay where they are and are copper to route round, and the
// part of it that is not routed is not finished (TopoR: the autorouter does not change the topology of such
// nets, nor route them to the end). The same board with the fixation off is routed whole.
TEST(Router, FlexFixedNetIsLeftAsItIs) {
  auto mm = [](double x, double y) { return Vec2{x * kNmPerMm, y * kNmPerMm}; };
  Board b = twoPads();
  const int nb = b.addNet("B");
  for (Vec2 at : {mm(20, 3), mm(20, 23), mm(30, 27)}) {
    Component c;
    c.ref = "K" + std::to_string(b.components.size());
    c.pos = Point(at);
    Pad p;
    p.number = "1";
    p.component = int(b.components.size());
    p.net = nb;
    p.shape.w = p.shape.h = mmToNm(1.6);
    p.drill = mmToNm(0.8);
    p.copper = b.allCopperMask();
    c.pads.push_back(int(b.pads.size()));
    b.pads.push_back(p);
    b.components.push_back(c);
    b.updatePadPositions(int(b.components.size()) - 1);
  }
  Track wall;  // B's first two pads joined across the way of A; its third pad left unrouted
  wall.a = Point(mm(20, 3));
  wall.b = Point(mm(20, 23));
  wall.width = mmToNm(0.3);
  wall.layer = b.topCopper();
  wall.net = nb;
  b.tracks.push_back(wall);
  auto ofB = [&](const Board& x) {
    std::vector<std::pair<Point, Point>> out;
    for (const Track& t : x.tracks)
      if (t.net == nb) out.push_back({t.a, t.b});
    return out;
  };
  auto unroutedOf = [&](const Board& x, int net) {
    int n = 0;
    for (const auto& r : Connectivity::compute(x).ratsnest) n += r.net == net;
    return n;
  };
  ASSERT_EQ(unroutedOf(b, nb), 1);
  topo::RouterOptions o;
  o.copperIndices = {0};
  {
    Board fixed = b;
    fixed.nets[size_t(nb)].flexFixed = true;
    fixed.nets[size_t(nb)].route = false;
    auto r = topo::routeBoard(fixed, o);
    EXPECT_EQ(r.connections, 1);  // A's only
    EXPECT_EQ(r.routed, 1);
    EXPECT_EQ(ofB(fixed), ofB(b));       // B's wire as it was
    EXPECT_EQ(unroutedOf(fixed, nb), 1);  // ... and its third pad still unrouted
    EXPECT_EQ(unroutedOf(fixed, b.findNet("A")), 0);
    EXPECT_EQ(clearanceViolations(fixed), 0);
  }
  {
    Board free = b;
    auto r = topo::routeBoard(free, o);
    EXPECT_EQ(r.connections, 3);
    EXPECT_EQ(unroutedOf(free, nb), 0);
  }
}

namespace {

// Two components of two SMD pads on the top side, bodies of 1.6 × 0.8 mm on the assembly layer, `dx` mm apart; the
// pads that face each other are of one net and a wire joins them. `clrn` mm between components by the rule.
Board twoJoinedComponents(double dx, double clrn) {
  Board b;
  const LayerId top = b.addLayer("Top", LayerKind::Copper, Side::Top);
  b.addLayer("Bottom", LayerKind::Copper, Side::Bottom);
  const LayerId assy = b.addLayer("Assy", LayerKind::Fab, Side::Top);
  auto mm = [](double x, double y) { return Vec2{x * kNmPerMm, y * kNmPerMm}; };
  b.outline.push_back({mm(-10, -10), mm(20, -10), mm(20, 10), mm(-10, 10)});
  const int joined = b.addNet("J");
  for (int c = 0; c < 2; ++c) {
    Component comp;
    comp.ref = c == 0 ? "R1" : "R2";
    const double x = c * dx;
    comp.pos = Point(mm(x, 0));
    for (int i = 0; i < 2; ++i) {
      Pad p;
      p.number = std::to_string(i + 1);
      p.component = c;
      p.pos = Point(mm(x + (i ? 0.5 : -0.5), 0));
      p.localPos = Point(mm(i ? 0.5 : -0.5, 0));
      p.shape.kind = PadShapeKind::Rect;
      p.shape.w = mmToNm(0.5);  // (longer along the wire: it leaves through the pad's end)
      p.shape.h = mmToNm(0.3);
      p.copper = LayerMask(1) << top;
      p.net = (c == 0) == (i == 1) ? joined : b.addNet(std::format("N{}", c));
      comp.pads.push_back(int(b.pads.size()));
      b.pads.push_back(p);
    }
    Graphic g;
    g.kind = GraphicKind::Rect;
    g.layer = assy;
    g.a = mm(x - 0.8, -0.4);
    g.b = mm(x + 0.8, 0.4);
    comp.graphics.push_back(g);
    b.components.push_back(std::move(comp));
  }
  Track t;
  t.a = Point(mm(0.5, 0));
  t.b = Point(mm(dx - 0.5, 0));
  t.width = mmToNm(0.25);
  t.layer = top;
  t.net = joined;
  b.tracks.push_back(t);
  b.rules = rulesFromBoard(b);
  if (clrn > 0) b.rules->compClearances.push_back({true, {}, {}, {}, {}, mmToNm(clrn)});
  b.rules->edgeComps = mmToNm(1.0);
  compileRules(b);
  return b;
}

double bodyGap(const Board& b) {
  auto g = b.componentGap(0, b.componentExtent(0), 1, b.componentExtent(1));
  return g ? g->distance : 1e18;
}

}  // namespace

// «Подвижка компонентов»: a wire pulls two components together; they stop at the clearance their rule asks for.
TEST(Optimizer, ComponentNudgeKeepsTheComponentClearance) {
  topo::OptimizeOptions o;
  o.iterations = 4;
  o.components = true;
  Board free = twoJoinedComponents(3.0, 0);
  auto r0 = topo::optimize(free, o);
  EXPECT_GT(r0.componentMoves, 0);
  EXPECT_LT(bodyGap(free), mmToNm(0.75));  // nothing but the copper holds them apart

  Board b = twoJoinedComponents(3.0, 0.8);
  ASSERT_NEAR(bodyGap(b), mmToNm(1.4), 2);
  auto r = topo::optimize(b, o);
  EXPECT_GT(r.componentMoves, 0);
  EXPECT_LT(bodyGap(b), mmToNm(1.4));
  EXPECT_GE(bodyGap(b), mmToNm(0.8) - 2);
  EXPECT_EQ(Connectivity::compute(b).ratsnest.size(), 0u);
}

// A component short of its clearance already may move away, not nearer.
TEST(Optimizer, ComponentInViolationMayOnlyMoveAway) {
  topo::OptimizeOptions o;
  o.iterations = 3;
  o.components = true;
  Board b = twoJoinedComponents(2.2, 1.0);  // 0.6 mm between the bodies, 1 mm asked for
  const double was = bodyGap(b);
  topo::optimize(b, o);
  EXPECT_GE(bodyGap(b), was - 2);
}

// The edge of the board: a component is not moved nearer to it than «Зазор от компонентов до края платы». A slot
// between the two bodies, beside the wire: 0.6 mm from each, 0.5 mm asked for.
TEST(Optimizer, ComponentNudgeKeepsOffTheEdge) {
  topo::OptimizeOptions o;
  o.iterations = 4;
  o.components = true;
  auto slotted = [](Coord edgeComps) {
    Board b = twoJoinedComponents(3.0, 0);
    b.outline.push_back({{mmToNm(1.4), mmToNm(0.5)}, {mmToNm(1.6), mmToNm(0.5)}, {mmToNm(1.6), mmToNm(0.7)}, {mmToNm(1.4), mmToNm(0.7)}});
    b.rules->edgeComps = edgeComps;
    compileRules(b);
    return b;
  };
  auto edgeGap = [](const Board& b) {
    double d = 1e18;
    for (int c = 0; c < 2; ++c) d = std::min(d, b.componentEdgeGap(b.componentExtent(c))->distance);
    return d;
  };
  Board free = slotted(0);
  topo::optimize(free, o);
  EXPECT_LT(edgeGap(free), mmToNm(0.45));  // the wire has pulled them towards the slot
  Board b = slotted(mmToNm(0.5));
  ASSERT_GT(edgeGap(b), mmToNm(0.6));
  topo::optimize(b, o);
  EXPECT_GE(edgeGap(b), mmToNm(0.5) - 2);
}
