// The faults the review of the whole code found, each on the smallest board that showed it.
#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <numeric>

#include "core/Connectivity.h"
#include "core/DiffPairs.h"
#include "core/Edit.h"
#include "core/Rules.h"
#include "core/ZoneFill.h"
#include "drc/Drc.h"
#include "io/BoardIO.h"
#include "router/topo/ModelTools.h"
#include "router/topo/TopoRouter.h"
#include "core/Padstack.h"
#include "core/Serpents.h"
#include "topo/Sidecar.h"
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

// A pair of the nets A and B zipped along a bent way, a single track at its start on each net.
Board zipped() {
  Small x;
  Board& b = x.b;
  b.netClasses[0].clearance = mmToNm(0.2);
  x.pad("A", 4, 9, 1, 3);
  x.pad("B", 4, 11, 1, 3);
  x.pad("A", 36, 9, 1, 3);
  x.pad("B", 36, 11, 1, 3);
  b.addNet("X");
  x.track("A", 8, 9.75, 20, 9.75, 0, 0.3);
  x.track("A", 20, 9.75, 30, 14.75, 0, 0.3);
  x.track("B", 8, 10.25, 20, 10.25, 0, 0.3);
  x.track("B", 20, 10.25, 30, 15.25, 0, 0.3);
  x.track("A", 4, 9, 8, 9.75, 0, 0.3);
  x.track("B", 4, 11, 8, 10.25, 0, 0.3);
  const auto z = zipTracks(b, {0, 1, 2, 3});
  EXPECT_TRUE(z) << (z ? "" : z.error());
  topo::Topology::assignIds(b);
  return b;
}
std::vector<int> conductors(const Board& b) {
  std::vector<int> out;
  for (int i = 0; i < int(b.tracks.size()); ++i)
    if (b.tracks[size_t(i)].zip >= 0) out.push_back(i);
  return out;
}
size_t count(const Board& b, DrcViolation::Type t) { return size_t(r::count(runDrc(b), t, &DrcViolation::type)); }
std::filesystem::path scratch(const char* name) {
  const auto dir = std::filesystem::temp_directory_path() / ("xr_regress_" + std::to_string(::getpid()) + "_" + name);
  std::filesystem::create_directories(dir);
  return dir;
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

// ---------------------------------------------------------------- editing pairs, serpents, nets

// A conductor given another net: the section is taken apart, and no edit brings the old nets back.
TEST(Regress, NetOfAZippedConductor) {
  Board b = zipped();
  ASSERT_EQ(b.zips.size(), 1u);
  edit::Fragment f;
  f.tracks = conductors(b);
  edit::changeNet(b, f, {}, b.findNet("X"));
  EXPECT_TRUE(b.zips.empty());
  EXPECT_TRUE(conductors(b).empty());
  EXPECT_EQ(tracksOf(b, b.findNet("X")), 4);
}

// «Выпрямить» leaves the conductors of a section to its axis.
TEST(Regress, StraightenLeavesASection) {
  Board b = zipped();
  const auto was = conductors(b).size();
  EXPECT_EQ(edit::straighten(b, conductors(b)), 0);
  EXPECT_EQ(conductors(b).size(), was);
}

// A section taken to another layer: its conductors are laid anew, more of them than there were or fewer.
TEST(Regress, SectionToAnotherLayer) {
  for (const bool more : {false, true}) {
    Board b = zipped();
    ZippedWire& z = b.zips[0];
    if (more) {  // the axis in 40 pieces and more
      while (z.axis.size() < 40) {
        std::vector<Track> cut;
        for (Track t : z.axis) {
          Track u = t;
          t.b = u.a = Point((t.a.v() + t.b.v()) * 0.5);
          cut.push_back(t);
          cut.push_back(u);
        }
        z.axis = cut;
      }
    } else {  // the conductors in more pieces than the axis
      for (size_t i = 0, n = b.tracks.size(); i < n; ++i)
        for (int k = 0; b.tracks[i].zip >= 0 && k < 4; ++k) {
          Track t = b.tracks[i];
          b.tracks[i].b = t.a = Point((t.a.v() + t.b.v()) * 0.5);
          t.id = 0;
          b.tracks.push_back(t);
        }
    }
    const size_t open = Connectivity::compute(b).ratsnest.size();
    const auto done = edit::changeLayer(b, conductors(b), 1);
    EXPECT_EQ(b.zips[0].layer, 1);
    for (int i : conductors(b)) EXPECT_EQ(b.tracks[size_t(i)].layer, 1);
    EXPECT_EQ(done.added, 3) << "a via where each single track goes on (one is the end of B the axis left out), none in the middle";
    EXPECT_EQ(Connectivity::compute(b).ratsnest.size(), open);
  }
}

// A serpent copied whole is pasted a serpent of its own; the one copied stays what it was.
TEST(Regress, PastedSerpent) {
  auto read = io::loadBoard(data("topor/Example_06/Signals.fst"));
  ASSERT_TRUE(read);
  Board& b = **read;
  int serp = -1;
  for (int i = 0; i < int(b.serpents.size()) && serp < 0; ++i)
    if (serpentRun(b, i)) serp = i;
  ASSERT_GE(serp, 0);
  edit::Fragment f;
  for (int i = 0; i < int(b.tracks.size()); ++i)
    if (b.tracks[size_t(i)].serp == serp) f.tracks.push_back(i);
  const auto clip = edit::copy(b, f);
  Board c = b;
  const auto done = edit::paste(c, clip, mm(5, 5));
  ASSERT_EQ(done.tracks.size(), f.tracks.size());
  EXPECT_TRUE(serpentRun(c, serp));
  EXPECT_EQ(c.serpents.size(), b.serpents.size() + 1);
  EXPECT_TRUE(serpentRun(c, int(b.serpents.size())));
  // Of a part of it only the wire is pasted; in a board without serpents too.
  edit::Fragment part;
  part.tracks = {f.tracks.front()};
  Board d = b;
  for (int s = int(d.serpents.size()); s-- > 0;) unmakeSerpent(d, s);
  EXPECT_EQ(d.tracks[size_t(edit::paste(d, edit::copy(b, part), mm(5, 5)).tracks.at(0))].serp, -1);
  edit::erase(c, done);
  EXPECT_EQ(c.serpents.size(), b.serpents.size());
}

// The signals follow a net renamed; a net taken out says where the tracks left are.
TEST(Regress, NetsRenamedAndTakenOut) {
  Small s;
  s.pad("NET1", 5, 5);
  s.pad("NET1", 30, 5);
  s.track("GONE", 5, 10, 30, 10);
  s.track("NET1", 5, 5, 30, 5);
  SignalCluster c;
  c.nets = {"NET1"};
  s.b.hispeed.clusters = {c};
  s.b.rules.emplace();
  compileRules(s.b);
  ASSERT_EQ(edit::renameNet(s.b, s.b.findNet("NET1"), "NEW"), "");
  EXPECT_EQ(s.b.hispeed.clusters[0].nets[0], "NEW");
  std::vector<int> after;
  ASSERT_EQ(edit::removeNet(s.b, s.b.findNet("GONE"), &after), "");
  EXPECT_EQ(after, (std::vector<int>{-1, 0}));
}

// A component taken to the other side stays there when the pad stacks are applied.
TEST(Regress, FlippedComponentAndItsStacks) {
  auto read = io::loadBoard(data("topor/AMK310/AMK310_MCU_V2.fst"));
  ASSERT_TRUE(read);
  Board& b = **read;
  int ci = -1;
  for (int i = 0; i < int(b.components.size()) && ci < 0; ++i)
    if (const Component& c = b.components[size_t(i)]; c.side == Side::Top && !c.pads.empty() && b.pads[size_t(c.pads[0])].drill == 0 && b.pads[size_t(c.pads[0])].padstack >= 0) ci = i;
  ASSERT_GE(ci, 0);
  edit::Fragment f;
  f.components = {ci};
  edit::Motion m;
  m.pivot = b.components[size_t(ci)].pos.v();
  m.mirror = true;
  edit::move(b, f, m);
  std::vector<Pad> was;
  for (int pi : b.components[size_t(ci)].pads) was.push_back(b.pads[size_t(pi)]);
  std::vector<int> same(b.padstacks.size());
  std::iota(same.begin(), same.end(), 0);
  setPadstacks(b, b.padstacks, same);
  for (size_t k = 0; k < was.size(); ++k) {
    const Pad& p = b.pads[size_t(b.components[size_t(ci)].pads[k])];
    EXPECT_EQ(p.copper, was[k].copper);
    EXPECT_LE((p.pos.v() - was[k].pos.v()).len(), 2.0);
  }
}

// ---------------------------------------------------------------- the model's file

// Pads of one number in a component each have their own owner; the violations found come back; a damaged file is
// refused, not followed out of the lists.
TEST(Regress, ModelFile) {
  Small s;
  s.pad("A", 5, 5);
  s.pad("B", 8, 5);
  s.pad("C", 11, 5);
  for (int i = 1; i < 3; ++i) {  // all three of the first component, under one number
    s.b.pads[size_t(i)].component = 0;
    s.b.pads[size_t(i)].localPos = Point(mm(3.0 * i, 0));
    s.b.components[0].pads.push_back(i);
    s.b.components[size_t(i)].pads.clear();
  }
  s.pad("A", 30, 15);
  s.pad("D", 5, 15);
  s.pad("D", 30, 5);
  s.track("A", 5, 5, 30, 15);
  s.track("D", 5, 15, 30, 5);  // across it
  topo::Topology::assignIds(s.b);
  topo::Topology t;
  t.build(s.b);
  ASSERT_FALSE(t.violations.empty());
  const auto dir = scratch("model");
  const std::string path = (dir / "a.xrtopo").string();
  ASSERT_TRUE(topo::saveTopology(t, s.b, path));
  auto l = topo::loadTopology(s.b, path);
  ASSERT_TRUE(l) << l.error();
  EXPECT_EQ(l->padOwner, t.padOwner);
  EXPECT_EQ(l->violations.size(), t.violations.size());
  // Every number of the file made too large in turn: refused or read, never followed.
  std::string text;
  {
    std::ifstream in(path);
    text.assign(std::istreambuf_iterator<char>(in), {});
  }
  for (const char* key : {"\"owner\":", "\"end\":[", "\"endVertex\":[", "\"cross\":[", "\"verts\":[[", "\"tris\":[[", "\"edges\":[[", "\"crossings\":[[", "\"ownerTracks\":[["}) {
    const size_t at = text.find(key);
    if (at == std::string::npos) continue;
    std::string bad = text;
    const size_t from = at + std::string(key).size(), to = bad.find_first_of(",]}", from);
    bad.replace(from, to - from, "99999");
    std::ofstream(path) << bad;
    EXPECT_FALSE(topo::loadTopology(s.b, path)) << key;
  }
  std::filesystem::remove_all(dir);
}

// The least widths are part of the rules the model is of.
TEST(Regress, ModelOfOtherLeastWidths) {
  auto read = io::loadBoard(data("topor/Example_06/Signals.fst"));
  ASSERT_TRUE(read);
  Board& b = **read;
  ASSERT_TRUE(b.rules);
  const uint64_t was = topo::boardHashOf(b);
  for (WidthRule& w : b.rules->widths) w.min = std::max<Coord>(w.min - 20000, 10000);
  compileRules(b);
  EXPECT_NE(topo::boardHashOf(b), was);
}
