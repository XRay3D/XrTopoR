// The faults the review of the whole code found, each on the smallest board that showed it.
#include <gtest/gtest.h>

#include <filesystem>

#include "core/Connectivity.h"
#include "core/DiffPairs.h"
#include "core/Edit.h"
#include "core/Rules.h"
#include "core/ZoneFill.h"
#include "drc/Drc.h"
#include "io/BoardIO.h"
#include "router/topo/ModelTools.h"
#include "router/topo/TopoRouter.h"
#include "topo/Topology.h"

using namespace xr;

namespace {

std::string data(const char* n) { return std::string(XR_TEST_DATA) + "/" + n; }
Vec2 mm(double x, double y) { return {x * kNmPerMm, y * kNmPerMm}; }

// A 40 x 30 mm board of `cu` copper layers, parts of one round pad each.
struct Small {
  Board b;
  explicit Small(int cu = 2, bool outline = true) {
    for (int i = 0; i < cu; ++i) {
      const LayerId l = b.addLayer(i == 0 ? "Top" : i == cu - 1 ? "Bottom" : "In" + std::to_string(i), LayerKind::Copper,
                                   i == 0 ? Side::Top : i == cu - 1 ? Side::Bottom : Side::None);
      b.layers[size_t(l)].copperIndex = i;
    }
    if (outline) b.outline = {{mm(0, 0), mm(40, 0), mm(40, 30), mm(0, 30)}};
  }
  int pad(const char* net, double x, double y, double d = 1, LayerMask copper = 1, double drill = 0) {
    Component c;
    c.ref = "U" + std::to_string(b.components.size() + 1);
    c.pos = Point(mm(x, y));
    Pad p;
    p.number = "1";
    p.component = int(b.components.size());
    p.net = net ? b.addNet(net) : kNoNet;
    p.shape.kind = PadShapeKind::Circle;
    p.shape.w = p.shape.h = mmToNm(d);
    p.copper = copper;
    p.drill = mmToNm(drill);
    c.pads.push_back(int(b.pads.size()));
    b.pads.push_back(p);
    b.components.push_back(c);
    b.updatePadPositions(p.component);
    return int(b.pads.size()) - 1;
  }
  int track(const char* net, double x1, double y1, double x2, double y2, LayerId l = 0, double w = 0.2) {
    Track t;
    t.a = Point(mm(x1, y1));
    t.b = Point(mm(x2, y2));
    t.width = mmToNm(w);
    t.layer = l;
    t.net = net ? b.addNet(net) : kNoNet;
    b.tracks.push_back(t);
    return int(b.tracks.size()) - 1;
  }
};

// Written to a file of the name and read back.
std::unique_ptr<Board> again(const Board& b, const std::string& name) {
  const auto dir = std::filesystem::temp_directory_path() / ("xr_regress_" + std::to_string(::getpid()));
  std::filesystem::create_directories(dir);
  const std::string path = (dir / name).string();
  const auto saved = io::saveBoard(b, path);
  EXPECT_TRUE(saved) << (saved ? "" : saved.error());
  auto read = saved ? io::loadBoard(path) : std::unexpected(std::string());
  EXPECT_TRUE(read) << (read ? "" : read.error());
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  return read ? std::move(*read) : nullptr;
}

int tracksOf(const Board& b, int net) { return int(r::count(b.tracks, net, &Track::net)); }

}  // namespace

// ---------------------------------------------------------------- crashes and lost work

// A layer the file had no contents for gets a section of its own: the sections move in memory, the vias go on.
TEST(Regress, PcadLayerWithNothingOnIt) {
  auto lb = io::loadBoard(data("topor/Example_01/SingleLayer_master.pcb"));
  ASSERT_TRUE(lb);
  Board& b = **lb;
  const size_t vias = b.vias.size(), tracks = b.tracks.size();
  const Vec2 p = b.pads[0].pos.v();
  Track t;
  t.a = Point(p);
  t.b = Point(p + Vec2{2e6, 0});
  t.width = 200000;
  t.layer = b.bottomCopper();
  t.net = std::max(0, b.pads[0].net);
  b.tracks.push_back(t);
  Via v;
  v.pos = t.b;
  v.net = t.net;
  v.diameter = 600000;
  v.drill = 300000;
  v.layers = b.allCopperMask();
  b.vias.push_back(v);
  const auto c = again(b, "layer.pcb");
  ASSERT_TRUE(c);
  EXPECT_EQ(c->vias.size(), vias + 1);
  EXPECT_EQ(c->tracks.size(), tracks + 1);
}

// No triangle to route through: an empty board, pads on one line with no outline.
TEST(Regress, AutorouteOfNothingAndOfOneLine) {
  Small empty(1, false);
  EXPECT_EQ(topo::routeBoard(empty.b).connections, 0);
  Small line(1, false);
  for (int i = 0; i < 6; ++i) line.pad(i == 1 || i == 4 ? "A" : nullptr, 5 + 2.54 * i, 5, 1.5, 1, 0.8);
  EXPECT_EQ(topo::routeBoard(line.b).connections, 1);
}

// Violations of a track of no net are told, not looked up under net -1.
TEST(Regress, ViolationOfATrackWithoutNet) {
  Small s;
  s.pad("A", 5, 5);
  s.pad("A", 30, 15);
  s.track("A", 5, 5, 30, 15);
  s.track(nullptr, 5, 15, 30, 5);
  topo::Topology::assignIds(s.b);
  topo::Topology t;
  t.build(s.b);
  const auto res = topo::runF5Model(s.b, t);
  EXPECT_FALSE(res.drawn);
  const auto said = topo::topologyViolations(s.b, t, res.violations);
  ASSERT_FALSE(said.empty());
  EXPECT_FALSE(said.front().message.empty());
}

// F5 stopped by a crossing leaves the board as it was: the loop elsewhere is not taken out of it.
TEST(Regress, F5StoppedChangesNothing) {
  Small s;
  s.pad("A", 5, 5);
  s.pad("A", 15, 5);
  s.track("A", 5, 5, 15, 5);
  s.track("A", 5, 5, 10, 8);
  s.track("A", 10, 8, 15, 5);
  s.pad("X", 25, 5);
  s.pad("X", 35, 15);
  s.pad("Y", 35, 5);
  s.pad("Y", 25, 15);
  for (int i : {s.track("X", 25, 5, 35, 15), s.track("Y", 35, 5, 25, 15)}) s.b.tracks[size_t(i)].locked = true;
  topo::Topology::assignIds(s.b);
  topo::Topology t;
  t.build(s.b);
  const auto was = s.b.tracks;
  EXPECT_FALSE(topo::runF5Model(s.b, t).drawn);
  EXPECT_TRUE(s.b.tracks == was);
}

// Some nets routed anew: the others' wires stay.
TEST(Regress, AutorouteOfChosenNetsKeepsTheOthers) {
  auto lb = io::loadBoard(data("astable.kicad_pcb"));
  ASSERT_TRUE(lb);
  Board& b = **lb;
  topo::routeBoard(b);
  ASSERT_TRUE(Connectivity::compute(b).ratsnest.empty());
  const int gnd = b.findNet("GND");
  ASSERT_GE(gnd, 0);
  std::vector<Track> others;
  r::copy_if(b.tracks, std::back_inserter(others), [&](const Track& t) { return t.net != gnd; });
  ASSERT_FALSE(others.empty());
  topo::RouterOptions o;
  o.nets = {"GND"};
  topo::routeBoard(b, o);
  std::vector<Track> now;
  r::copy_if(b.tracks, std::back_inserter(now), [&](const Track& t) { return t.net != gnd; });
  EXPECT_EQ(now.size(), others.size());
  EXPECT_GT(tracksOf(b, gnd), 0);
  EXPECT_TRUE(Connectivity::compute(b).ratsnest.empty());
}

// No net to route: the board stays as it is (an empty list of nets was every net to the stages after).
TEST(Regress, AutorouteOfNoNetChangesNothing) {
  auto lb = io::loadBoard(data("astable.kicad_pcb"));
  ASSERT_TRUE(lb);
  Board& b = **lb;
  topo::routeBoard(b);
  const int gnd = b.findNet("GND");
  ASSERT_GE(gnd, 0);
  b.nets[size_t(gnd)].route = false;
  const auto was = b.tracks;
  const auto vias = b.vias;
  topo::RouterOptions o;
  o.nets = {"GND"};
  EXPECT_EQ(topo::routeBoard(b, o).connections, 0);
  EXPECT_TRUE(b.tracks == was);
  EXPECT_TRUE(b.vias == vias);
}

// The sections and serpents whose wires the router takes away go with them.
TEST(Regress, AutorouteLeavesNoGhostSections) {
  Small s;
  s.b.netClasses[0].clearance = mmToNm(0.2);
  for (double x : {4.0, 36.0}) s.pad("A", x, 9, 1, 3), s.pad("B", x, 11, 1, 3);
  s.track("A", 8, 9.75, 30, 9.75, 0, 0.3);
  s.track("B", 8, 10.25, 30, 10.25, 0, 0.3);
  const auto z = zipTracks(s.b, {0, 1});
  ASSERT_TRUE(z) << z.error();
  topo::routeBoard(s.b);
  EXPECT_TRUE(s.b.zips.empty());
  EXPECT_TRUE(r::none_of(s.b.tracks, [](const Track& t) { return t.zip >= 0; }));
}
