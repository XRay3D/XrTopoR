#include <gtest/gtest.h>

#include <cmath>

#include "core/Placement.h"
#include "core/PlacementModel.h"
#include "drc/Drc.h"
#include "geom/Ranges.h"
#include "io/BoardIO.h"

using namespace xr;

namespace {

Vec2 mm(double x, double y) { return {x * kNmPerMm, y * kNmPerMm}; }

// A board of two copper layers and an outlines' layer for each side, 60 × 40 mm, wire 0.2, clearance 0.2.
struct Bed {
  Board b;
  LayerId top, bot, fab;
  Bed() {
    top = b.addLayer("Top", LayerKind::Copper, Side::Top);
    bot = b.addLayer("Bottom", LayerKind::Copper, Side::Bottom);
    fab = b.addLayer("Fab", LayerKind::Fab, Side::Top);
    b.layers[size_t(top)].copperIndex = 0;
    b.layers[size_t(bot)].copperIndex = 1;
    b.netClasses[0].trackWidth = mmToNm(0.2);
    b.netClasses[0].clearance = mmToNm(0.2);
    b.outline.push_back({mm(0, 0), mm(60, 0), mm(60, 40), mm(0, 40)});
  }
  // A component w × h with a pad per net, half of them along each long side.
  int part(const std::string& ref, Vec2 at, double w, double h, const std::vector<std::string>& nets) {
    const int c = int(b.components.size());
    Component k;
    k.ref = ref;
    k.pos = Point(at);
    Graphic g;
    g.kind = GraphicKind::Rect;
    g.layer = fab;
    g.a = at - mm(w / 2, h / 2), g.b = at + mm(w / 2, h / 2);
    k.graphics.push_back(g);
    b.components.push_back(k);
    const size_t half = (nets.size() + 1) / 2;
    for (size_t i = 0; i < nets.size(); ++i) {
      const bool left = i < half;
      const size_t n = left ? half : nets.size() - half, j = left ? i : i - half;
      Pad p;
      p.number = std::to_string(i + 1);
      p.component = c;
      p.net = nets[i].empty() ? kNoNet : b.addNet(nets[i]);
      p.localPos = Point(mm((left ? -1 : 1) * (w / 2 - 0.4), (double(j) - (double(n) - 1) / 2) * 1.27));
      p.pos = p.localPos + k.pos;
      p.shape.kind = PadShapeKind::Rect;
      p.shape.w = mmToNm(0.8), p.shape.h = mmToNm(0.6);
      p.copper = LayerMask(1) << top;
      b.components[size_t(c)].pads.push_back(int(b.pads.size()));
      b.pads.push_back(p);
    }
    return c;
  }
  // Chips in a row of nets, resistors between them, all in one heap: 6 chips and 14 parts.
  void heap(Vec2 at) {
    for (int i = 0; i < 6; ++i) {
      std::vector<std::string> nets;
      for (int k = 0; k < 8; ++k) nets.push_back("N" + std::to_string((i * 5 + k * 3) % 17));
      part("U" + std::to_string(i + 1), at + mm(i * 0.5, 0), 6, 6, nets);
    }
    for (int i = 0; i < 14; ++i) part("R" + std::to_string(i + 1), at + mm(0, i * 0.3), 3.2, 1.6, {"N" + std::to_string(i % 17), "N" + std::to_string((i * 7 + 3) % 17)});
  }
};

size_t componentFaults(const Board& b) {
  DrcOptions o;
  o.components = true;
  o.unconnected = false;
  return runDrc(b, o).size();
}

double cost(const PlacementMeasure& m, const PlacementOptions& o) { return m.length + o.crossing * m.crossings; }

}  // namespace

TEST(Placement, KeepsClearancesEdgeAndKeepouts) {
  Bed t;
  t.b.outline.push_back({mm(20, 10), mm(30, 10), mm(30, 20), mm(20, 20)});  // a cutout
  t.b.edgeCompClearance = mmToNm(0.5);
  t.b.compClearances.push_back({.clrn = mmToNm(0.4)});
  Keepout k;
  k.role = Keepout::Role::Place;
  k.side = Side::Top;
  Graphic area;
  area.kind = GraphicKind::Rect;
  area.a = mm(40, 0), area.b = mm(60, 12);
  k.shape.push_back(area);
  t.b.keepouts.push_back(k);
  t.heap(mm(12, 25));
  const int fixed = t.part("XS1", mm(50, 30), 8, 8, {"N1", "N2", "N3", "N4"});
  t.b.components[size_t(fixed)].locked = true;
  const int bare = t.part("H1", mm(4, 36), 3, 3, {"", ""});  // of no net: it stays
  PlacementOptions o;
  o.rounds = 2;
  const auto r = placeComponents(t.b, o);
  ASSERT_EQ(r.status, PlacementResult::Status::Ok);
  EXPECT_EQ(r.movable, 20);
  EXPECT_GT(r.before.faults, 0);
  EXPECT_TRUE(r.better);
  EXPECT_EQ(r.best.measure.faults, 0);
  const Component was = t.b.components[size_t(fixed)], hole = t.b.components[size_t(bare)];
  applyPlacement(t.b, r.best.poses);
  EXPECT_TRUE(t.b.components[size_t(fixed)] == was);
  EXPECT_TRUE(t.b.components[size_t(bare)] == hole);
  EXPECT_EQ(componentFaults(t.b), 0u);
  for (int c = 0; c < int(t.b.components.size()); ++c) {
    const auto e = t.b.componentExtent(c);
    EXPECT_GE(t.b.componentEdgeGap(e)->margin, 0) << t.b.components[size_t(c)].ref;
    if (c != fixed) EXPECT_FALSE(e.box.maxX > 40e6 && e.box.minY < 12e6) << t.b.components[size_t(c)].ref << " in the keepout";
  }
  // What is measured on the board is what was told.
  const PlacementMeasure now = measurePlacement(t.b);
  EXPECT_NEAR(now.length, r.best.measure.length, 100);
  EXPECT_EQ(now.crossings, r.best.measure.crossings);
}

TEST(Placement, SameSeedSamePlaces) {
  Bed t;
  t.heap(mm(30, 20));
  PlacementOptions o;
  o.rounds = 1;
  const auto a = placeComponents(t.b, o), b = placeComponents(t.b, o);
  EXPECT_TRUE(a.better);
  EXPECT_TRUE(a.best.poses.pos == b.best.poses.pos && a.best.poses.angle == b.best.poses.angle);
}

TEST(Placement, NeverWorseThanTheStart) {
  Bed t;
  t.heap(mm(30, 20));
  PlacementOptions o;
  o.rounds = 2;
  applyPlacement(t.b, placeComponents(t.b, o).best.poses);
  o.rounds = 1;
  o.seed = 7;
  const auto r = placeComponents(t.b, o);
  EXPECT_EQ(r.before.faults, 0);
  EXPECT_EQ(r.best.measure.faults, 0);
  if (!r.better) EXPECT_TRUE(r.best.poses.pos == placementOf(t.b).pos);
  // (The cost has the ties of the chips' parts in it besides.)
  EXPECT_LE(cost(r.best.measure, o), cost(r.before, o) * 1.05);
}

TEST(Placement, TurnsByQuartersOnlyWhenAsked) {
  Bed t;
  t.heap(mm(30, 20));
  t.b.rotateComponent(0, 30);
  PlacementOptions o;
  o.rounds = 1;
  auto r = placeComponents(t.b, o);
  bool turned = false;
  for (size_t c = 0; c < t.b.components.size(); ++c) {
    const double d = r.best.poses.angle[c] - t.b.components[c].angle;
    EXPECT_NEAR(std::remainder(d, 90.0), 0, 1e-9);
    turned = turned || std::abs(std::remainder(d, 360.0)) > 1;
  }
  EXPECT_TRUE(turned);
  o.turn = false;
  r = placeComponents(t.b, o);
  EXPECT_TRUE(r.best.poses.angle == placementOf(t.b).angle);
  EXPECT_EQ(r.best.measure.faults, 0);
}

// A decoupling capacitor of each chip stands at the chip, not in a heap with the others.
TEST(Placement, CapacitorsStandAtTheirChips) {
  Bed t;
  std::vector<int> chips, caps;
  for (int i = 0; i < 4; ++i) {
    const std::string s = std::to_string(i), n = std::to_string((i + 1) % 4);
    chips.push_back(t.part("U" + s, mm(8 + 14 * i, 10), 6, 6, {"VCC", "A" + s, "B" + s, "C" + s, "A" + n, "B" + n, "C" + n, "GND"}));
  }
  for (int i = 0; i < 4; ++i) caps.push_back(t.part("C" + std::to_string(i), mm(4 + 4 * i, 36), 3.2, 1.6, {"VCC", "GND"}));
  // The furthest a chip's supply contact is from the capacitor nearest to it.
  auto furthest = [&](bool groups) {
    PlacementOptions o;
    o.rounds = 2;
    o.groups = groups;
    Board b = t.b;
    applyPlacement(b, placeComponents(b, o).best.poses);
    auto supply = [&](int c) { return b.pads[size_t(b.components[size_t(c)].pads[0])].pos.v(); };
    double most = 0;
    for (int u : chips) most = std::max(most, r::min(caps | v::transform([&](int c) { return (supply(c) - supply(u)).len(); })));
    return most;
  };
  EXPECT_LT(furthest(true), 6e6);
  EXPECT_GT(furthest(false), 8e6);
}

TEST(Placement, SaysWhyNothingMoves) {
  using S = PlacementResult::Status;
  Bed t;
  const int a = t.part("R1", mm(10, 10), 3.2, 1.6, {"", ""}), b = t.part("R2", mm(20, 10), 3.2, 1.6, {"", ""});
  EXPECT_EQ(placeComponents(t.b, {}).status, S::NoNets);
  for (int c : {a, b}) t.b.pads[size_t(t.b.components[size_t(c)].pads[0])].net = t.b.addNet("N");
  PlacementOptions o;
  o.area.add(mm(40, 20)), o.area.add(mm(60, 40));
  EXPECT_EQ(placeComponents(t.b, o).status, S::NoneInArea);
  t.b.components[size_t(a)].locked = true;
  o.area = {};
  o.area.add(mm(0, 0)), o.area.add(mm(15, 40));
  EXPECT_EQ(placeComponents(t.b, o).status, S::LockedInArea);
  t.b.components[size_t(b)].locked = true;
  EXPECT_EQ(placeComponents(t.b, {}).status, S::AllLocked);
}

TEST(Placement, StopsWhenCancelledAndTellsProgress) {
  Bed t;
  t.heap(mm(30, 20));
  std::atomic<bool> cancel{false};
  PlacementOptions o;  // no limit of its own
  o.cancel = &cancel;
  int told = 0;
  double last = 0;
  o.progress = [&](const PlacementState& s) {
    EXPECT_EQ(s.poses.pos.size(), t.b.components.size());
    last = s.measure.length;
    if (++told == 3) cancel = true;
  };
  const auto r = placeComponents(t.b, o);
  EXPECT_TRUE(r.cancelled);
  EXPECT_GE(told, 3);
  EXPECT_EQ(r.best.measure.length, last);
}

// The components beside the board, the area round them: set out there (nothing was found for them: the edge kept them
// all off). An area on the board keeps the edge.
TEST(Placement, AnAreaBesideTheBoardIsSetOutToo) {
  Bed t;
  t.heap(mm(-60, 20));
  PlacementOptions o;
  o.area.add(mm(-80, 0)), o.area.add(mm(-30, 40));
  o.rounds = 2;
  const auto r = placeComponents(t.b, o);
  EXPECT_EQ(r.status, PlacementResult::Status::Ok);
  EXPECT_GT(r.before.faults, 0);
  EXPECT_EQ(r.best.measure.faults, 0);
  applyPlacement(t.b, r.best.poses);
  for (int c = 0; c < int(t.b.components.size()); ++c) {
    const BBox box = componentBody(t.b, c);
    EXPECT_TRUE(o.area.contains(Vec2{box.minX, box.minY}) && o.area.contains(Vec2{box.maxX, box.maxY})) << c;
  }
}

TEST(Placement, BringsTheComponentsIntoTheArea) {
  Bed t;
  for (int i = 0; i < 6; ++i) t.part("R" + std::to_string(i), mm(80 + i, -10), 3.2, 1.6, {"A", "B"});
  t.b.components[5].locked = true;
  const int in = t.part("R9", mm(58, 2), 3.2, 1.6, {"A", "B"});
  const Point was = t.b.components[size_t(in)].pos;
  const BBox area = placementArea(t.b);
  EXPECT_EQ(bringIntoArea(t.b, area), 5);
  EXPECT_EQ(t.b.components[size_t(in)].pos, was);
  EXPECT_FALSE(area.contains(t.b.components[5].pos.v()));
  for (int i = 0; i < 5; ++i) EXPECT_TRUE(area.contains(t.b.components[size_t(i)].pos.v()));
  t.b.components.pop_back();  // (nothing more to come)
  EXPECT_EQ(measurePlacement(t.b).faults, 0);
}

TEST(Placement, RowDistanceLeavesTheWiresOut) {
  EXPECT_DOUBLE_EQ(place::rowDistance(0.2, 0.2, 1.6, 1, 1), 0.2);  // one part: the clearance
  EXPECT_GE(place::rowDistance(0.2, 0.2, 1.6, 1, 6), 0.2);
  // More rows of parts to pass, more wires between them: further off.
  EXPECT_GE(place::rowDistance(0.2, 0.2, 0.8, 3, 9), place::rowDistance(0.2, 0.2, 0.8, 1, 9));
}

// The lengths and crossings kept up move by move are those counted anew.
TEST(Placement, ScoreKeptUpIsTheScoreCounted) {
  Bed t;
  t.heap(mm(30, 20));
  PlacementOptions o;
  const place::Model m(t.b, o, placementMovable(t.b, {}));
  place::Score s(m, m.start());
  unsigned x = 12345;
  auto next = [&](unsigned n) { return (x = x * 1103515245u + 12345u) / 65536u % n; };
  for (int i = 0; i < 400; ++i) {
    const int c = m.movable[next(unsigned(m.movable.size()))];
    std::vector<place::Score::Move> mv{{c, {mm(5 + next(50), 5 + next(30)), int(next(4))}}};
    if (i % 3 == 0)
      if (const int d = m.movable[next(unsigned(m.movable.size()))]; d != c) mv.push_back({d, {mm(5 + next(50), 5 + next(30)), int(next(4))}});
    s.move(mv, i % 2 ? 2e7 : 0);
    if (i % 20 == 0) {
      const place::Score anew(m, s.layout());
      ASSERT_NEAR(s.cost(), anew.cost(), 10) << i;
      ASSERT_EQ(s.crossings(), anew.crossings()) << i;
    }
  }
}

// TopoR's example 2 of the help: 367.5 cm as it is, 307.7 cm by TopoR's own F12.
TEST(Placement, ExampleTwoOfTheHelp) {
  auto b = io::loadBoard(std::string(XR_TEST_DATA) + "/topor/Example_02/Placement.fst");
  ASSERT_TRUE(b);
  EXPECT_NEAR(measurePlacement(**b).length / 1e7, 367.5, 0.1);
  const auto sides = (*b)->components | v::transform(&Component::side) | r::to<std::vector>();
  PlacementOptions o;
  o.rounds = 1;
  const auto r = placeComponents(**b, o);
  EXPECT_EQ(r.best.measure.faults, 0);
  EXPECT_LT(r.best.measure.crossings, r.before.crossings);
  applyPlacement(**b, r.best.poses);
  EXPECT_TRUE(sides == ((*b)->components | v::transform(&Component::side) | r::to<std::vector>()));
}
