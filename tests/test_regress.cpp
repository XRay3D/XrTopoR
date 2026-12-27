// The faults the review of the whole code found, each on the smallest board that showed it.
#include <gtest/gtest.h>

#include <atomic>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <numbers>
#include <numeric>

#include "core/TextDrawing.h"
#include "core/Connectivity.h"
#include "core/Delay.h"
#include "core/DiffPairs.h"
#include "core/Edit.h"
#include "core/Fanouts.h"
#include "core/Rules.h"
#include "core/Signals.h"
#include "core/WiresToCopper.h"
#include "core/ZoneFill.h"
#include "drc/Drc.h"
#include "io/BoardIO.h"
#include "io/eco/PcadEco.h"
#include "io/gerber/GerberWriter.h"
#include "io/topor/Fst.h"
#include "router/topo/ModelBranch.h"
#include "router/topo/ModelRefine.h"
#include "router/topo/ModelRelax.h"
#include "router/topo/ModelTools.h"
#include "router/topo/Refine.h"
#include "router/topo/TopoRouter.h"
#include "core/Padstack.h"
#include "core/Serpents.h"
#include "topo/Move.h"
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

// ---------------------------------------------------------------- formats: KiCad

// What the editor changes of a KiCad design is in the file: nets given anew and renamed, areas added, changed and
// taken out, the board's drawings; what it does not know stays.
TEST(Regress, KicadNetsAndAreas) {
  for (const char* file : {"tt.kicad_pcb", "astable.kicad_pcb", "adg508f_tester_v11.kicad_pcb"}) {
    SCOPED_TRACE(file);
    auto read = io::loadBoard(data(file));
    ASSERT_TRUE(read);
    Board& b = **read;
    {  // untouched: as it was
      auto same = again(b, "same.kicad_pcb");
      ASSERT_TRUE(same);
      Board was = b;
      for (Board* x : {&was, same.get()}) {  // (the nodes are counted anew: the routing goes to the end)
        for (Zone& z : x->zones) z.source = -1;
        for (Keepout& k : x->keepouts) k.source = -1;
      }
      EXPECT_TRUE(same->zones == was.zones);
      EXPECT_TRUE(same->keepouts == was.keepouts);
      EXPECT_TRUE(same->graphics == was.graphics);
    }
    const auto nodes = [](const Board& x, const char* head) {
      const std::string text = io::writeKicad(x);
      size_t n = 0;
      for (size_t at = 0; (at = text.find(std::string("\n\t(") + head, at)) != std::string::npos; ++at) ++n;
      return n;
    };
    // A net renamed, with everything on it.
    ASSERT_FALSE(b.tracks.empty());
    const int net = b.tracks[0].net;
    const auto pads = r::count(b.pads, net, &Pad::net), tracks = r::count(b.tracks, net, &Track::net), zones = r::count(b.zones, net, &Zone::net);
    ASSERT_EQ(edit::renameNet(b, net, "RENAMED"), "");
    // A pad given another net, one taken off its net.
    int other = -1, off = -1;
    for (int i = 0; i < int(b.pads.size()); ++i) {
      if (b.pads[size_t(i)].net == net || b.pads[size_t(i)].net < 0) continue;
      if (other < 0) other = i;
      else if (off < 0) off = i;
    }
    ASSERT_GE(off, 0);
    b.pads[size_t(other)].net = b.addNet("FRESH");
    b.pads[size_t(off)].net = kNoNet;
    const size_t had = b.zones.size(), hadNodes = nodes(b, "zone");
    Zone z;
    z.net = net;
    z.layer = b.topCopper();
    z.name = "NEW";
    z.outline = {mm(1, 1), mm(5, 1), mm(5, 5)};
    b.zones.push_back(z);
    Graphic line;
    line.a = mm(2, 2);
    line.b = mm(3, 2);
    line.width = mmToNm(0.1);
    line.layer = b.findLayer("F.SilkS");
    if (line.layer < 0) line.layer = b.findLayer("F.Silkscreen");
    const size_t drawings = b.graphics.size();
    if (line.layer >= 0) b.graphics.push_back(line);
    auto c = again(b, "nets.kicad_pcb");
    ASSERT_TRUE(c);
    const int to = c->findNet("RENAMED");
    ASSERT_GE(to, 0);
    EXPECT_EQ(r::count(c->pads, to, &Pad::net), pads);
    EXPECT_EQ(r::count(c->tracks, to, &Track::net), tracks);
    EXPECT_EQ(r::count(c->zones, to, &Zone::net), zones + 1);
    EXPECT_EQ(c->netName(c->pads[size_t(other)].net), "FRESH");
    EXPECT_EQ(c->pads[size_t(off)].net, kNoNet);
    EXPECT_EQ(c->junkRemoved.netless, 0);
    ASSERT_EQ(c->zones.size(), had + 1);
    EXPECT_EQ(nodes(b, "zone"), hadNodes + 1);
    if (line.layer >= 0) EXPECT_EQ(c->graphics.size(), drawings + 1);
    if (had == 0) continue;
    // The first of the file's taken out, the last of them changed.
    Board d = b;
    d.zones.erase(d.zones.begin());
    d.zones[had > 1 ? had - 2 : 0].priority = 7;
    d.zones[had > 1 ? had - 2 : 0].name = "CHANGED";
    auto e = again(d, "areas.kicad_pcb");
    ASSERT_TRUE(e);
    EXPECT_EQ(e->zones.size(), d.zones.size());
    EXPECT_EQ(r::count(e->zones, 7, &Zone::priority), 1);
    EXPECT_EQ(r::count(e->zones, std::string("CHANGED"), &Zone::name), 1);
    d.zones.clear();
    auto none = again(d, "none.kicad_pcb");
    ASSERT_TRUE(none);
    EXPECT_TRUE(none->zones.empty());
  }
}

// Forms of KiCad's files met in the wild: arcs by an angle, areas on «F&B.Cu», rule areas, a hole off the middle of
// its pad, «locked» as a word; blind vias are said to be so.
TEST(Regress, KicadForms) {
  const char* text = R"((kicad_pcb (version 20171130)
  (layers (0 F.Cu signal) (1 In1.Cu signal) (2 In2.Cu signal) (31 B.Cu signal) (44 Edge.Cuts user))
  (net 0 "") (net 1 GND) (net 2 A)
  (module P (layer F.Cu) (at 10 10 90)
    (pad 1 thru_hole oval (at 1 0 90) (size 3 1.5) (drill 0.8 (offset 0.5 0)) (layers *.Cu) (net 2 A)))
  (gr_line (start 0 5) (end 0 25) (layer Edge.Cuts) (width 0.1))
  (gr_line (start 5 0) (end 35 0) (layer Edge.Cuts) (width 0.1))
  (gr_line (start 40 5) (end 40 25) (layer Edge.Cuts) (width 0.1))
  (gr_line (start 5 30) (end 35 30) (layer Edge.Cuts) (width 0.1))
  (gr_arc (start 5 5) (end 0 5) (angle 90) (layer Edge.Cuts) (width 0.1))
  (gr_arc (start 35 5) (end 35 0) (angle 90) (layer Edge.Cuts) (width 0.1))
  (gr_arc (start 35 25) (end 40 25) (angle 90) (layer Edge.Cuts) (width 0.1))
  (gr_arc (start 5 25) (end 5 30) (angle 90) (layer Edge.Cuts) (width 0.1))
  (segment locked (start 20 10) (end 30 10) (width 0.3) (layer F.Cu) (net 2))
  (via blind (at 30 10) (size 0.6) (drill 0.3) (layers F.Cu In1.Cu) (net 2))
  (zone (net 1) (net_name GND) (layers F&B.Cu) (hatch edge 0.5) (connect_pads (clearance 0.2)) (min_thickness 0.25)
    (fill (thermal_gap 0.3) (thermal_bridge_width 0.3)) (polygon (pts (xy 2 2) (xy 38 2) (xy 38 28) (xy 2 28))))
  (zone (net 0) (net_name "") (layers F&B.Cu) (hatch edge 0.5) (name KEEP)
    (keepout (tracks not_allowed) (vias allowed) (pads allowed) (copperpour allowed) (footprints not_allowed)) (polygon (pts (xy 4 20) (xy 8 20) (xy 8 24))))
  (zone (net 0) (net_name "") (layers F.Cu) (hatch edge 0.5) (name NOPARTS)
    (keepout (tracks allowed) (vias allowed) (pads allowed) (copperpour allowed) (footprints not_allowed)) (polygon (pts (xy 14 20) (xy 18 20) (xy 18 24))))
))";
  auto read = io::readKicad(text, "x.kicad_pcb");
  ASSERT_TRUE(read) << read.error();
  Board& b = **read;
  ASSERT_EQ(b.outline.size(), 1u);
  EXPECT_NEAR(std::abs(polygonArea(b.outline[0])) / 1e12, 40 * 30 - (4 - std::numbers::pi) * 25, 0.5);
  EXPECT_TRUE(b.tracks[0].locked);
  // The hole where the pad is said to be, the copper half a millimetre from it along the pad.
  const Pad& p = b.pads[0];
  EXPECT_LE((p.pos.v() - (mm(10, 10) + rotateBoard(mm(1, 0), 90))).len(), 1.0);
  EXPECT_LE((p.shapeGeom().bbox().center() - (p.pos.v() + rotateBoard(mm(0.5, 0), 90))).len(), 3000.0);
  ASSERT_EQ(b.zones.size(), 2u);
  EXPECT_EQ(b.zones[0].layer, b.topCopper());
  EXPECT_EQ(b.zones[1].layer, b.bottomCopper());
  ASSERT_EQ(b.keepouts.size(), 1u);
  EXPECT_EQ(b.keepouts[0].layers, (LayerMask(1) << b.topCopper()) | (LayerMask(1) << b.bottomCopper()));
  // Written: the via blind, the rule area the program knows nothing of there; one area of the two changed by itself.
  b.zones[1].priority = 3;
  b.keepouts[0].vias = true;
  const std::string out = io::writeKicad(b);
  EXPECT_NE(out.find("(via blind"), std::string::npos);
  EXPECT_NE(out.find("NOPARTS"), std::string::npos);
  EXPECT_NE(out.find("KEEP"), std::string::npos);
  auto back = io::readKicad(out, "y.kicad_pcb");
  ASSERT_TRUE(back);
  ASSERT_EQ((*back)->zones.size(), 2u);
  EXPECT_EQ(r::count((*back)->zones, 3, &Zone::priority), 1);
  ASSERT_EQ((*back)->keepouts.size(), 1u);
  EXPECT_TRUE((*back)->keepouts[0].vias);
  EXPECT_EQ((*back)->keepouts[0].layers, b.keepouts[0].layers);
  EXPECT_EQ((*back)->vias[0].layers, b.vias[0].layers);
}

// ---------------------------------------------------------------- TopoR's files

namespace {
std::unique_ptr<Board> throughFst(const Board& b) {
  auto r = io::readFst(io::writeFst(b), "x.fst");
  EXPECT_TRUE(r) << (r ? "" : r.error());
  return r ? std::move(*r) : nullptr;
}
}  // namespace

TEST(Regress, FstPlanesAndLayersOutsideTheStack) {
  Small x(4);
  Board& b = x.b;
  x.pad("GND", 10, 10, 1, 15, 0.5);
  x.pad("A", 20, 10, 1, 15, 0.5);
  b.rules = rulesFromBoard(b);
  b.rules->planes.push_back({true, "In1", "GND"});
  b.layers[1].plane = true;
  compileRules(b);
  addPlaneZones(b);
  fillZones(b);
  ASSERT_EQ(b.zones.size(), 1u);
  const LayerId doc = b.addLayer("Comments", LayerKind::Other, Side::None);
  Graphic g;
  g.layer = doc;
  g.a = mm(1, 1), g.b = mm(5, 5), g.width = mmToNm(0.2);
  b.graphics.push_back(g);
  auto same = throughFst(b);
  ASSERT_TRUE(same);
  EXPECT_TRUE(same->layers[1].plane);
  EXPECT_FALSE(same->layers[2].plane);
  ASSERT_EQ(same->zones.size(), 1u);
  EXPECT_TRUE(isPlaneZone(*same, same->zones[0]));
  EXPECT_EQ(r::count(same->graphics, same->findLayer("Comments"), &Graphic::layer), 1);
  for (size_t i = 0; i < b.pads.size(); ++i) EXPECT_EQ(same->pads[i].copper, b.pads[i].copper);
}

// The cutouts of the pours: one that reaches two areas is one, one that reaches none is not lost.
TEST(Regress, FstCutouts) {
  Small x;
  Board& b = x.b;
  x.pad("GND", 10, 10, 1, 3, 0.5);
  for (LayerId l : {0, 1}) {
    Zone z;
    z.net = 0;
    z.layer = l;
    z.outline = {mm(2, 2), mm(20, 2), mm(20, 28), mm(2, 28)};
    b.zones.push_back(z);
  }
  auto cutout = [&](double at, LayerMask layers) {
    Keepout k;
    k.wires = k.vias = false;
    k.pour = true;
    k.layers = layers;
    Graphic g;
    g.kind = GraphicKind::Rect;
    g.filled = true;
    g.a = mm(at, 5), g.b = mm(at + 3, 8);
    k.shape = {g};
    b.keepouts.push_back(k);
  };
  cutout(4, 0);
  cutout(12, 1);
  for (int round = 0; round < 2; ++round) {
    auto same = throughFst(b);
    ASSERT_TRUE(same);
    auto more = throughFst(*same);
    ASSERT_TRUE(more);
    EXPECT_EQ(more->keepouts.size(), b.keepouts.size());
    EXPECT_TRUE(more->keepouts == b.keepouts);
    EXPECT_EQ(io::writeFst(b).contains("<?xrtopor"), round == 1);
    if (!round) cutout(30, 1);  // reaches no area
  }
}

TEST(Regress, FstViaTypesOfOneSize) {
  Small x(4);
  Board& b = x.b;
  x.pad("A", 10, 10);
  b.rules = rulesFromBoard(b);
  b.rules->viaTypes = {{"Through", 600000, 300000}, {"Blind", 600000, 300000, "Top", "In1"}, {"OnPin", 600000, 300000, "", "", true}};
  b.rules->vias = {{true, {}, "Through"}, {true, {RuleNets::Kind::Net, "A"}, "OnPin"}};
  compileRules(b);
  auto via = [&](double at, LayerMask layers) {
    Via v;
    v.pos = Point(mm(at, 20));
    v.diameter = 600000, v.drill = 300000;
    v.net = 0;
    v.layers = layers;
    b.vias.push_back(v);
  };
  via(10, 15), via(15, 3), via(20, 12);
  auto same = throughFst(b);
  ASSERT_TRUE(same);
  ASSERT_EQ(same->vias.size(), 3u);
  for (size_t i = 0; i < 3; ++i) EXPECT_EQ(same->vias[i].layers, b.vias[i].layers) << i;
  auto type = [&](const char* name) { return r::find(same->rules->viaTypes, name, &ViaType::name); };
  ASSERT_NE(type("OnPin"), same->rules->viaTypes.end());
  EXPECT_TRUE(type("OnPin")->viaOnPin);
  ASSERT_NE(type("Blind"), same->rules->viaTypes.end());
  EXPECT_EQ(type("Blind")->to, "In1");
  EXPECT_EQ(same->rules->vias.back().viaType, "OnPin");
}

// Components of one designator, or of none: every pad keeps its net.
TEST(Regress, FstDesignators) {
  Small x;
  Board& b = x.b;
  for (int i = 0; i < 6; ++i) x.pad(("N" + std::to_string(i)).c_str(), 5 + 5 * i, 10);
  b.components[1].ref = b.components[2].ref = "U1";
  b.components[3].ref = b.components[4].ref = "";
  // Contacts whose names cross, as the pins and the pads of a footprint may.
  Component& c = b.components[5];
  for (int k = 0; k < 2; ++k) {
    Pad p = b.pads[5];
    p.number = k ? "" : "2";
    p.pin = k ? "" : "1";
    p.net = b.addNet(k ? "K1" : "K0");
    p.localPos = Point(mm(0, 3 + 3 * k));
    c.pads.push_back(int(b.pads.size()));
    b.pads.push_back(p);
  }
  b.pads[5].pin = "2";
  b.updatePadPositions(5);
  c.part = "LM358", c.uid = "QWERTYUI";
  c.attrs = {{"PartName", "LM358"}, {"Type", "x"}};
  Text t;
  t.attr = "Type", t.component = 5, t.layer = 0, t.pos = {1, 2}, t.angle = 90;
  c.hiddenLabels = {t};
  auto same = throughFst(b);
  ASSERT_TRUE(same);
  ASSERT_EQ(same->pads.size(), b.pads.size());
  std::set<std::string> refs;
  for (const Component& o : same->components) refs.insert(o.ref);
  EXPECT_EQ(refs.size(), b.components.size());
  for (size_t i = 0; i < b.pads.size(); ++i) EXPECT_EQ(same->netName(same->pads[i].net), b.netName(b.pads[i].net)) << i;
  EXPECT_EQ(same->pads[5].designator(), "2");
  EXPECT_EQ(same->pads[6].designator(), "1");
  EXPECT_EQ(same->components[5].part, "LM358");
  EXPECT_EQ(same->components[5].uid, "QWERTYUI");
  ASSERT_EQ(same->components[5].hiddenLabels.size(), 1u);
  EXPECT_EQ(same->components[5].hiddenLabels[0].pos, t.pos);
  EXPECT_TRUE(same->components[5].attrs == c.attrs);
}

// What TopoR writes and we do not: rules of several objects and of layers by their class, keepouts so too, holes,
// units of time, pads turned over; and what is read is written.
TEST(Regress, FstForms) {
  Small x(4);
  Board& b = x.b;
  for (int i = 0; i < 3; ++i) x.pad(std::string(1, char('A' + i)).c_str(), 5 + 5 * i, 10, 1, 15, 0.5);
  std::string text = io::writeFst(b);
  auto put = [&](const std::string& before, const std::string& what) {
    const size_t at = text.find(before);
    ASSERT_NE(at, std::string::npos) << before;
    text.insert(at, what);
  };
  auto swap = [&](const std::string& was, const std::string& now) {
    const size_t at = text.find(was);
    ASSERT_NE(at, std::string::npos) << was;
    text.replace(at, was.size(), now);
  };
  const std::string stack = text.substr(text.find("<PadstackRef name=\"") + 19, text.find('"', text.find("<PadstackRef name=\"") + 19) - text.find("<PadstackRef name=\"") - 19);
  swap("time=\"ps\"", "time=\"ns\"");
  put("</RulesWidthOfWires>",
      "<WidthOfWires enabled=\"on\" widthMin=\"0.5\" widthNom=\"0.7\"><AllLayers/><ObjectsAffected><NetRef name=\"A\"/><NetRef name=\"B\"/></ObjectsAffected></WidthOfWires>");
  put("<PadConnectSettings",
      "<RulesSignalLayersNets><SignalLayerNets enabled=\"on\"><AllLayersInner/><ObjectsAffected><NetRef name=\"C\"/></ObjectsAffected></SignalLayerNets></RulesSignalLayersNets>");
  put("</Constructive>",
      "<Mntholes><MntholeInstance angle=\"30\" fixed=\"on\"><PadstackRef name=\"" + stack + "\"/><NetRef name=\"C\"/><Org x=\"30\" y=\"-20\"/></MntholeInstance></Mntholes>"
      "<Keepouts><Keepout><Role><Trace role=\"Wires\"><AllLayersInner/></Trace></Role><FilledRect><Dot x=\"1\" y=\"-1\"/><Dot x=\"2\" y=\"-2\"/></FilledRect></Keepout>"
      "<Keepout><Role><Trace role=\"Wires\"><LayerRef name=\"gone\"/></Trace></Role><FilledRect><Dot x=\"1\" y=\"-1\"/><Dot x=\"2\" y=\"-2\"/></FilledRect></Keepout></Keepouts>");
  swap("<HiSpeedRules version=\"3.0\">",
       "<HiSpeedRules version=\"3.0\"><RulesDelay><DelayEqual enabled=\"on\" valueType=\"Time\" tolerance=\"0.25\"><ObjectsAffected/></DelayEqual></RulesDelay>");
  auto read = io::readFst(text, "x.fst");
  ASSERT_TRUE(read) << read.error();
  for (int round = 0; round < 2; ++round) {
    const Board& r = **read;
    EXPECT_EQ(r.trackWidth(r.findNet("A"), 0), 700000);
    EXPECT_EQ(r.trackWidth(r.findNet("B"), 0), 700000);
    EXPECT_NE(r.trackWidth(r.findNet("C"), 0), 700000);
    EXPECT_EQ(r.assignedLayers(r.findNet("C")), 6u);
    ASSERT_EQ(r.keepouts.size(), 1u);
    EXPECT_EQ(r.keepouts[0].layers, 6u);
    ASSERT_EQ(r.hispeed.delays.size(), 1u);
    EXPECT_NEAR(r.hispeed.delays[0].tolerance, 250, 1e-6);
    ASSERT_EQ(r.pads.size(), 4u);
    const Pad& hole = *r::find(r.pads, true, &Pad::mounting);
    EXPECT_EQ(r.netName(hole.net), "C");
    EXPECT_NEAR((hole.pos.v() - mm(30, 20)).len(), 0, 100);
    EXPECT_TRUE(r.components[size_t(hole.component)].locked);
    if (!round) read = io::readFst(io::writeFst(r), "x.fst");
    ASSERT_TRUE(read);
  }
}

// Every design at hand written and read back is the same: pads, layers, vias, areas, cutouts, footprints.
TEST(Regress, FstAgain) {
  for (const char* name : {"topor/Example_01/SingleLayer_polygons.fst", "topor/Example_02/Placement.fst", "topor/Example_03/arz_4L.fst", "topor/Example_03/arz_standard_routing.fst",
                           "topor/Example_05/MinVia.fst", "topor/Example_06/Signals.fst", "tt.kicad_pcb", "astable.kicad_pcb", "el4134_pcad_ascii.pcb"}) {
    SCOPED_TRACE(name);
    auto lb = io::loadBoard(data(name));
    ASSERT_TRUE(lb);
    const Board& b = **lb;
    auto same = throughFst(b);
    ASSERT_TRUE(same);
    ASSERT_EQ(same->components.size(), b.components.size());
    ASSERT_EQ(same->pads.size(), b.pads.size());
    EXPECT_EQ(same->tracks.size(), b.tracks.size());
    ASSERT_EQ(same->vias.size(), b.vias.size());
    EXPECT_EQ(same->zones.size(), b.zones.size());
    EXPECT_EQ(same->keepouts.size(), b.keepouts.size());
    EXPECT_EQ(same->graphics.size(), b.graphics.size());
    int nets = 0, copper = 0, places = 0, parts = 0;
    // (free pads go after the components; the layers may stand in another order: their copper told by its place)
    auto stack = [](const Board& of, LayerMask m) {
      LayerMask out = 0;
      for (LayerId l : of.copperLayers())
        if ((m >> l) & 1) out |= LayerMask(1) << of.layers[size_t(l)].copperIndex;
      return out;
    };
    std::multimap<std::pair<Coord, Coord>, const Pad*> at;
    for (const Pad& p : same->pads) at.emplace(std::pair(p.pos.x / 1000, p.pos.y / 1000), &p);
    for (const Pad& p : b.pads) {
      const Pad* q = nullptr;
      for (Coord dx = -1; dx <= 1; ++dx)
        for (Coord dy = -1; dy <= 1; ++dy)
          for (auto [it, last] = at.equal_range({p.pos.x / 1000 + dx, p.pos.y / 1000 + dy}); it != last; ++it)
            if (stack(*same, it->second->copper) == stack(b, p.copper) || !q) q = it->second;
      places += !q;
      if (!q) continue;
      nets += same->netName(q->net) != b.netName(p.net);
      copper += stack(*same, q->copper) != stack(b, p.copper);
    }
    std::multiset<std::string> was, now;
    for (const Component& c : b.components) was.insert(c.part + "/" + c.uid);
    for (const Component& c : same->components) now.insert(c.part + "/" + c.uid);
    if (std::string(name).ends_with(".fst")) parts = was != now;
    EXPECT_EQ(places, 0);
    EXPECT_EQ(nets, 0);
    EXPECT_EQ(copper, 0);
    EXPECT_EQ(parts, 0);
    for (size_t i = 0; i < b.vias.size(); ++i) ASSERT_EQ(stack(*same, same->vias[i].layers), stack(b, b.vias[i].layers));
    auto twice = throughFst(*same);
    ASSERT_TRUE(twice);
    for (auto [c, d] : v::zip(twice->components, same->components)) {
      ASSERT_EQ(c.graphics.size(), d.graphics.size());
      for (auto [g, h] : v::zip(c.graphics, d.graphics)) {
        ASSERT_EQ(g.kind, h.kind);
        ASSERT_LE((g.bbox().center() - h.bbox().center()).len(), 200) << c.ref;  // (coordinates to 0.1 um)
        ASSERT_EQ(g.pts.size(), h.pts.size());
        g = h;
      }
    }
    EXPECT_TRUE(twice->components == same->components);
    EXPECT_TRUE(twice->keepouts == same->keepouts);
    EXPECT_TRUE(twice->rules == same->rules);
  }
}

// ---------------------------------------------------------------- Specctra, P-CAD, Gerber

// A backslash in a name, a name of its own for every component, cutouts, keepouts, bare holes, blind vias.
TEST(Regress, DsnKeepsTheBoard) {
  Small x(4);
  Board& b = x.b;
  x.pad("+5V\\A", 6, 6, 1, 15, 0.5);
  x.pad("Say \"B\"", 12, 6, 1, 15, 0.5);
  x.pad("C", 18, 6, 1, 15, 0.5);
  b.components[2].ref = b.components[1].ref;
  const int hole = x.pad(nullptr, 30, 6, 1, 0, 3);
  b.pads[size_t(hole)].plated = false;
  b.outline.push_back({mm(20, 15), mm(24, 15), mm(24, 19), mm(20, 19)});
  Keepout k;
  k.layers = 5;
  k.vias = false;
  Graphic g;
  g.kind = GraphicKind::Circle;
  g.filled = true;
  g.a = mm(30, 20), g.b = mm(32, 20);
  k.shape = {g};
  Graphic l;
  l.a = mm(30, 25), l.b = mm(35, 25);
  k.shape.push_back(l);
  b.keepouts.push_back(k);
  Via v;
  v.pos = Point(mm(10, 20));
  v.diameter = 600000, v.drill = 300000, v.layers = 3, v.net = 0;
  b.vias.push_back(v);
  x.track("+5V\\A", 6, 6, 10, 20);
  auto read = io::readDsn(io::writeDsn(b), "x.dsn");
  ASSERT_TRUE(read) << read.error();
  const Board& same = **read;
  ASSERT_EQ(same.pads.size(), b.pads.size());
  for (size_t i = 0; i < b.pads.size(); ++i) {
    const auto it = r::find_if(same.pads, [&](const Pad& p) { return (p.pos.v() - b.pads[i].pos.v()).len() < 10; });
    ASSERT_NE(it, same.pads.end());
    EXPECT_EQ(same.netName(it->net), b.netName(b.pads[i].net));
    EXPECT_EQ(it->copper, b.pads[i].copper);
    EXPECT_EQ(it->plated, b.pads[i].plated);
  }
  ASSERT_EQ(same.outline.size(), 2u);
  EXPECT_NEAR(std::abs(polygonArea(same.outline[1])) / 1e12, 16, 0.01);
  ASSERT_EQ(same.keepouts.size(), 1u);
  EXPECT_EQ(same.keepouts[0].layers, 5u);
  EXPECT_TRUE(same.keepouts[0].wires && !same.keepouts[0].vias);
  EXPECT_EQ(same.keepouts[0].shape.size(), 2u);
  ASSERT_EQ(same.vias.size(), 1u);
  EXPECT_EQ(same.vias[0].layers, 3u);
  // The session on the same design.
  Board routed = b;
  ASSERT_TRUE(io::applySes(routed, io::writeSes(b)));
  ASSERT_EQ(routed.vias.size(), 1u);
  EXPECT_EQ(routed.vias[0].layers, 3u);
  EXPECT_EQ(routed.vias[0].net, 0);
  ASSERT_EQ(routed.tracks.size(), 1u);
  EXPECT_EQ(routed.tracks[0].net, 0);
}

// Styles named in Cyrillic (the file is of code page 1251).
TEST(Regress, PcadStylesInCyrillic) {
  auto text = io::readFile(data("el4134_pcad_ascii.pcb"));
  ASSERT_TRUE(text);
  auto was = io::readPcad(*text, "x.pcb");
  ASSERT_TRUE(was);
  const size_t at = text->find("(padStyleRef \"") + 14;
  const std::string style = text->substr(at, text->find('"', at) - at), now = "\xCF\xEB\xEE\xF9" + style;
  for (const char* head : {"(padStyleRef \"", "(padStyleDef \""}) {
    const std::string from = head + style + "\"";
    for (size_t p = 0; (p = text->find(from, p)) != std::string::npos; p += now.size()) text->replace(p, from.size(), head + now + "\"");
  }
  auto read = io::readPcad(*text, "x.pcb");
  ASSERT_TRUE(read);
  EXPECT_EQ((*read)->pads.size(), (*was)->pads.size());
}

TEST(Regress, GerberHolesAndDrawings) {
  Small x(4);
  Board& b = x.b;
  x.pad("A", 6, 6, 1, 15, 0.5);
  auto via = [&](double at, LayerMask layers) {
    Via v;
    v.pos = Point(mm(at, 20));
    v.diameter = 600000, v.drill = 300000, v.net = 0, v.layers = layers;
    b.vias.push_back(v);
  };
  via(10, 15), via(15, 3), via(20, 6);
  const LayerId mask = b.addLayer("TopMask", LayerKind::Mask, Side::Top);
  Graphic g;
  g.kind = GraphicKind::Rect;
  g.filled = true;
  g.a = mm(30, 20), g.b = mm(33, 22);
  for (LayerId l : {LayerId(0), mask}) g.layer = l, b.graphics.push_back(g);
  std::map<std::string, std::string> files;
  for (auto& f : io::makeGerbers(b)) files[f.name] = f.content;
  EXPECT_TRUE(files["board-PTH.drl"].contains("X10.0000Y-20.0000"));
  EXPECT_FALSE(files["board-PTH.drl"].contains("X15.0000Y-20.0000"));
  EXPECT_TRUE(files["board-L1-L2.drl"].contains("X15.0000Y-20.0000"));
  EXPECT_TRUE(files["board-L1-L2.drl"].contains("Plated,1,2,Blind"));
  EXPECT_TRUE(files["board-L2-L3.drl"].contains("Plated,2,3,Buried"));
  EXPECT_TRUE(files["board-Top.gbr"].contains("X33000000Y-20000000"));
  EXPECT_TRUE(files["board-F_Mask.gbr"].contains("X33000000Y-20000000"));
  EXPECT_FALSE(files["board-Bottom.gbr"].contains("X33000000Y-20000000"));
}

// The texts are drawn on their layers: without fonts by the strokes of the core's own, mirrored and turned as they are.
TEST(Regress, GerberTexts) {
  Small x(2);
  Board& b = x.b;
  const LayerId silk = b.addLayer("TopSilk", LayerKind::Silk, Side::Top);
  b.textStyles = {TextStyle{}};
  b.textStyles[0].height = mmToNm(2);
  Text t;
  t.text = "L\nЩ";
  t.align = TextAlign::LT;
  t.pos = mm(20, 20);
  t.layer = silk;
  b.texts.push_back(t);
  t.text = "L";
  t.pos = mm(40, 20);
  t.mirror = true;
  t.layer = 0;
  b.texts.push_back(t);
  std::map<std::string, std::string> files;
  for (auto& f : io::makeGerbers(b)) files[f.name] = f.content;
  const std::string &top = files["board-Top.gbr"], &legend = files["board-F_Silkscreen.gbr"];
  EXPECT_TRUE(legend.contains("C,0.200000*%")) << "the style's pen";
  EXPECT_FALSE(files["board-B_Silkscreen.gbr"].contains("D01*"));
  // An «L» goes down and to the right, a mirrored one to the left of its point.
  const TextDrawing one = drawText(b, b.texts[0]), two = drawText(b, b.texts[1]);
  ASSERT_EQ(one.strokes.size(), 4u) << "L and the three strokes of Щ";
  EXPECT_TRUE(one.areas.empty());
  const Polyline& l = one.strokes[0];
  ASSERT_EQ(l.size(), 3u);
  EXPECT_NEAR(l[0].x, l[1].x, 1);
  EXPECT_LT(l[0].y, l[1].y);
  EXPECT_GT(l[2].x, l[1].x);
  EXPECT_GT(l[0].x, 20e6);
  EXPECT_LT(two.strokes[0][2].x, two.strokes[0][1].x);
  EXPECT_LT(two.strokes[0][0].x, 40e6);
  EXPECT_TRUE(top.contains(std::format("X{}Y{}D01*", std::llround(two.strokes[0][2].x), std::llround(-two.strokes[0][2].y))));
}

// KiCad says of each pad whether it is pasted: one that is not, and an opening of the paste alone.
TEST(Regress, GerberPasteOfKicad) {
  const char* text = R"((kicad_pcb (version 20221018)
  (layers (0 "F.Cu" signal) (31 "B.Cu" signal) (34 "B.Paste" user) (35 "F.Paste" user) (38 "B.Mask" user) (39 "F.Mask" user) (44 "Edge.Cuts" user))
  (net 0 "") (net 1 "A")
  (footprint "P" (layer "F.Cu") (at 10 10)
    (pad "1" smd rect (at 0 0) (size 3 3) (layers "F.Cu" "F.Mask") (net 1 "A"))
    (pad "" smd rect (at 5 0) (size 1 1) (layers "F.Paste"))
    (pad "2" smd rect (at 10 0) (size 2 2) (layers "F.Cu" "F.Paste" "F.Mask") (net 1 "A")))
))";
  auto read = io::readKicad(text, "x.kicad_pcb");
  ASSERT_TRUE(read) << read.error();
  auto look = [](const Board& b, const std::string& end) {
    for (auto& f : io::makeGerbers(b))
      if (f.name.ends_with(end)) return f.content;
    return std::string();
  };
  auto check = [&](const Board& b) {
    const std::string paste = look(b, "F_Paste.gbr"), mask = look(b, "F_Mask.gbr");
    EXPECT_FALSE(paste.contains("X10000000Y-10000000D03"));
    EXPECT_TRUE(paste.contains("X15000000Y-10000000D03") || paste.contains("X15500000Y-10500000"));
    EXPECT_TRUE(paste.contains("X20000000Y-10000000D03"));
    EXPECT_FALSE(mask.contains("X15000000Y-10000000D03") || mask.contains("X15500000Y-10500000"));
    EXPECT_TRUE(mask.contains("X20000000Y-10000000D03"));
    EXPECT_EQ(b.pads[1].copper, 0u);
  };
  check(**read);
  syncPadsFromStacks(**read);
  check(**read);
}

// ---------------------------------------------------------------- rules, pours, checks

namespace {
bool covered(const Zone& z, Vec2 p) {
  return r::any_of(z.filled, [&](const Polyline& f) { return pointInPolygon(p, f); });
}
int area(Small& x, const char* net, LayerId l, double x1, double y1, double x2, double y2) {
  Zone z;
  z.layer = l;
  z.net = x.b.addNet(net);
  z.outline = {mm(x1, y1), mm(x2, y1), mm(x2, y2), mm(x1, y2)};
  x.b.zones.push_back(z);
  return int(x.b.zones.size()) - 1;
}
WidthRule wide(double w, std::vector<std::string> layers = {}, RuleNets nets = {}) {
  WidthRule r;
  r.min = r.nom = mmToNm(w);
  r.layers = std::move(layers);
  r.nets = std::move(nets);
  return r;
}
}  // namespace

// The later rule is the one that holds, whatever layers the two are of; a rule of a group with no nets, or of layers
// the design has not, is no rule for everything.
TEST(Regress, RulesNameWhatTheyName) {
  Small x;
  const int a = x.b.addNet("A"), vcc = x.b.addNet("VCC");
  x.b.rules.emplace();
  DesignRules& r = *x.b.rules;
  r.netGroups.push_back({"EMPTY", {}});
  r.widths = {wide(0.2), wide(1, {"Top"}, {RuleNets::Kind::Group, "EMPTY"}), wide(2, {"F.Cu"}), wide(3, {}, {RuleNets::Kind::Net, "GONE"})};
  compileRules(x.b);
  for (LayerId l : {0, 1}) {
    EXPECT_EQ(x.b.trackWidth(a, l), mmToNm(0.2));
    EXPECT_EQ(x.b.minTrackWidth(a, l), mmToNm(0.2));
  }
  r.widths = {wide(0.2, {"Top"}), wide(0.5, {}, {RuleNets::Kind::Net, "VCC"})};
  ClearanceRule top, all;
  top.layers = {"Top"};
  top.min = top.nom = mmToNm(0.1);
  all.a = {RuleNets::Kind::Net, "VCC"};
  all.min = all.nom = mmToNm(0.4);
  ClearanceRule none = all;
  none.a = {};
  none.layerGroups = {"no such group"};
  none.min = none.nom = mmToNm(5);
  r.clearances = {top, all, none};
  compileRules(x.b);
  EXPECT_EQ(x.b.trackWidth(vcc, 0), mmToNm(0.5));
  EXPECT_EQ(x.b.minTrackWidth(vcc, 0), mmToNm(0.5));
  EXPECT_EQ(x.b.trackWidth(a, 0), mmToNm(0.2));
  EXPECT_EQ(x.b.clearance(vcc, a, 0), mmToNm(0.4));
  EXPECT_EQ(x.b.clearance(a, 0), mmToNm(0.1));
}

// The gap of a pair is under the clearance by the rules as they are, not as they were compiled before.
TEST(Regress, PairGapAtOnce) {
  Small x;
  const int p = x.b.addNet("P"), n = x.b.addNet("N");
  x.b.rules.emplace();
  ClearanceRule c, t;
  c.min = c.nom = mmToNm(0.15);
  t.layers = {"Top"};
  t.min = t.nom = mmToNm(0.3);
  x.b.rules->clearances = {c, t};
  Impedance z;
  z.name = "Z";
  z.diff = true;
  z.rules = {{"Top", mmToNm(0.2), mmToNm(0.2)}};
  x.b.hispeed.impedances = {z};
  SignalCluster ca, cb;
  ca.nets = {"P"};
  ca.signalList = {{"SP", {}, {}}};
  cb.nets = {"N"};
  cb.signalList = {{"SN", {}, {}}};
  x.b.hispeed.clusters = {ca, cb};
  DiffSignal d;
  d.name = "D";
  d.impedance = "Z";
  d.signalA = "SP";
  d.signalB = "SN";
  x.b.hispeed.diffSignals = {d};
  for (int i = 0; i < 3; ++i) {
    compileRules(x.b);
    EXPECT_EQ(x.b.clearance(p, n, 0), mmToNm(0.2)) << i;
  }
}

// A pour keeps off a hole whose pad is left out on its layer, a slot along its whole length, and an inner corner.
TEST(Regress, PourKeepsOff) {
  Small x(3);
  x.b.netClasses[0].clearance = mmToNm(0.5);
  const int p = x.pad("VCC", 10, 10, 1.6, 0b101, 0.8), slot = x.pad(nullptr, 30, 10, 1, 0, 1);
  x.b.pads[size_t(slot)].drillH = mmToNm(6);
  const int own = x.pad("GND", 20, 24, 1.6, 0b101, 0.8);
  const int ell = x.pad("SIG", 10, 20, 1, 0b010);
  PadShape& s = x.b.pads[size_t(ell)].shape;
  s.kind = PadShapeKind::Polygon;
  s.poly = {mm(-4, -4), mm(4, -4), mm(4, 0), mm(0, 0), mm(0, 4), mm(-4, 4)};
  s.w = s.h = mmToNm(8);
  x.pad("GND", 36, 26, 1.6, 0b111, 0.8);  // (what the pour is joined to)
  const int z = area(x, "GND", 1, 1, 1, 39, 29);
  fillZones(x.b);
  const Zone& Z = x.b.zones[size_t(z)];
  ASSERT_FALSE(Z.filled.empty());
  EXPECT_FALSE(covered(Z, mm(10, 10)));
  EXPECT_FALSE(covered(Z, mm(10.85, 10)));
  EXPECT_FALSE(covered(Z, mm(30, 12.9)));
  EXPECT_TRUE(covered(Z, mm(31.2, 10)));
  EXPECT_TRUE(covered(Z, x.b.pads[size_t(own)].pos.v()));
  EXPECT_FALSE(covered(Z, mm(10.4, 20.4)));
  EXPECT_TRUE(covered(Z, mm(10.6, 20.6)));
  double least = 1e18;
  for (const Shape& c : itemShapes(x.b, {ItemType::Zone, z})) {
    for (int i : {p, slot}) least = std::min(least, c.distance(x.b.pads[size_t(i)].holeShape()));
    least = std::min(least, c.distance(x.b.pads[size_t(ell)].shapeGeom()));
  }
  EXPECT_GE(least, mmToNm(0.5) - 100);
  EXPECT_EQ(count(x.b, DrcViolation::Type::Clearance), 0u);
  EXPECT_EQ(count(x.b, DrcViolation::Type::Short), 0u);
}

// The outline of a grown shape with an inner corner is as far from it as it is grown.
TEST(Regress, OutlineOfAnInnerCorner) {
  const Shape s = Shape::polygon({mm(0, 0), mm(10, 0), mm(10, 5), mm(5, 5), mm(5, 10), mm(0, 10)});
  const Polyline o = s.inflated(5e5).outline(1000);
  double least = 1e18;
  for (size_t i = 0; i < o.size(); ++i)
    for (int k = 0; k < 50; ++k) {
      const Vec2 q = o[i] + (o[(i + 1) % o.size()] - o[i]) * (k / 50.0);
      least = std::min(least, s.distance(q));
    }
  EXPECT_GE(least, 5e5 - 1100);
}

// Two pieces of a pour with a wire between them join nothing.
TEST(Regress, IslandsAreApart) {
  Small x;
  x.b.edgeClearance = 0;
  x.pad("GND", 10, 15, 1.6, 1);
  x.pad("GND", 30, 15, 1.6, 1);
  x.pad("GND", 34, 20, 1.6, 1);
  area(x, "GND", 0, 1, 1, 39, 29);
  x.track("SIG", 20, 0.3, 20, 29.7, 0, 1);
  fillZones(x.b);
  EXPECT_EQ(Connectivity::compute(x.b).ratsnest.size(), 1u);
  SpatialIndex idx;
  idx.build(x.b);
  EXPECT_EQ(Connectivity::compute(x.b, idx).ratsnest.size(), 1u);
  EXPECT_EQ(count(x.b, DrcViolation::Type::Unconnected), 1u);
  x.track("GND", 10, 15, 10, 28, 1);  // (joined the other way round the wire)
  x.track("GND", 10, 28, 30, 28, 1);
  x.track("GND", 30, 28, 30, 15, 1);
  for (Vec2 at : {mm(10, 15), mm(30, 15)}) {
    Via v;
    v.pos = Point(at);
    v.diameter = mmToNm(0.6);
    v.drill = mmToNm(0.3);
    v.layers = 3;
    v.net = x.b.findNet("GND");
    x.b.vias.push_back(v);
  }
  EXPECT_EQ(Connectivity::compute(x.b).ratsnest.size(), 0u);
}

// The check sees what lies on a hole, an area on a keepout and a part across the edge.
TEST(Regress, DrcSeesHolesAndAreas) {
  Small x;
  const int bare = x.pad(nullptr, 20, 15, 3, 0, 3);
  const int t = x.track("A", 5, 15, 35, 15, 0, 0.25);
  auto v = runDrc(x.b);
  std::erase_if(v, [](const DrcViolation& q) { return q.type == DrcViolation::Type::Unconnected; });
  for (const DrcViolation& q : v) EXPECT_EQ(v.size(), 1u) << q.message;
  ASSERT_FALSE(v.empty());
  EXPECT_TRUE((v[0].a == ItemRef{ItemType::Track, t}) && (v[0].b == ItemRef{ItemType::Pad, bare}));
  // (the same from the check of what changed: the track moved off, and back)
  Board off = x.b;
  off.tracks[0].a.y = off.tracks[0].b.y = Coord(mmToNm(5));
  DrcOptions o;
  o.unconnected = false;
  const auto at = runDrc(x.b, o), away = runDrc(off, o);
  EXPECT_EQ(at.size(), 1u);
  EXPECT_TRUE(away.empty());
  EXPECT_EQ(runDrc(off, o, drcEarlier(x.b, at, off)).size(), 0u);
  EXPECT_EQ(runDrc(x.b, o, drcEarlier(off, away, x.b)).size(), 1u);
  EXPECT_EQ(runDrc(x.b, o, drcEarlier(x.b, at, x.b)).size(), 1u);

  Small y;
  const int z = area(y, "GND", 0, 5, 5, 30, 25);
  y.b.zones[size_t(z)].solid = true;
  refreshSolidZones(y.b);
  Keepout k;
  k.layers = 1;
  Graphic g;
  g.kind = GraphicKind::Rect;
  g.a = mm(10, 10);
  g.b = mm(20, 20);
  g.filled = true;
  k.shape = {g};
  y.b.keepouts = {k};
  EXPECT_EQ(count(y.b, DrcViolation::Type::Keepout), 1u);
  y.b.zones[size_t(z)].solid = false;  // a pour goes round it and only touches
  fillZones(y.b);
  EXPECT_EQ(count(y.b, DrcViolation::Type::Keepout), 0u);

  for (double dx : {-2.0, -0.1, 0.1}) {
    Small e;
    e.b.edgeCompClearance = mmToNm(0.25);
    e.pad("A", dx, 15, 1.5);
    const auto gap = e.b.componentEdgeGap(e.b.componentExtent(0));
    ASSERT_TRUE(gap);
    EXPECT_LT(gap->margin, 0) << dx;
  }
}

// A wire's lead inside a via is the via's copper; the via moved off it, it is a wire again.
TEST(Regress, DrcOfALeadLeftByItsVia) {
  Small x;
  x.b.netClasses[0].clearance = mmToNm(0.2);
  Via v;
  v.pos = Point(mm(10, 10));
  v.diameter = mmToNm(1.6);
  v.drill = mmToNm(0.3);
  v.layers = 3;
  v.net = x.b.addNet("A");
  x.b.vias.push_back(v);
  x.track("A", 10, 10, 10.6, 10, 0, 0.25);
  x.track("B", 10.95, 5, 10.95, 15, 0, 0.25);
  Board now = x.b;
  now.vias[0].pos = Point(mm(5, 10));
  DrcOptions o;
  o.unconnected = false;
  const auto was = runDrc(x.b, o), whole = runDrc(now, o);
  for (const DrcViolation& q : whole) EXPECT_EQ(whole.size(), 1u) << q.message;
  EXPECT_EQ(runDrc(now, o, drcEarlier(x.b, was, now)).size(), whole.size());
  EXPECT_EQ(runDrc(x.b, o, drcEarlier(now, whole, x.b)).size(), was.size());
}

// Of two types of one size a via is of the one that joins its layers.
TEST(Regress, ViaTypeByItsLayers) {
  Small x(4);
  x.b.rules.emplace();
  ViaType through{"Through", mmToNm(0.6), mmToNm(0.3)}, blind = through;
  blind.name = "Blind";
  blind.from = "Top";
  blind.to = "In1";
  x.b.rules->viaTypes = {through, blind};
  Via v;
  v.diameter = mmToNm(0.6);
  v.drill = mmToNm(0.3);
  v.layers = 0b0011;
  EXPECT_EQ(viaTypeOf(x.b, v)->name, "Blind");
  v.layers = 0b1111;
  EXPECT_EQ(viaTypeOf(x.b, v)->name, "Through");
  v.layers = 0b0110;
  EXPECT_EQ(viaTypeOf(x.b, v)->name, "Through");
}

// ---------------------------------------------------------------- pairs, signals, the model's tools

namespace {
// The pair P / N zipped along a roof, N of a class of 0.6 mm clearance; S by it, asked to go by the shortest way.
Board roof(bool fixed) {
  Small x;
  Board& b = x.b;
  b.netClasses[0].clearance = mmToNm(0.15);
  NetClass wide;
  wide.name = "N";
  wide.clearance = mmToNm(0.6);
  b.netClasses.push_back(wide);
  x.pad("P", 4, 8), x.pad("N", 4, 11), x.pad("P", 36, 8), x.pad("N", 36, 11), x.pad("S", 11, 13), x.pad("S", 29, 13);
  const int p = b.findNet("P"), n = b.findNet("N");
  b.nets[size_t(n)].netClass = 1;
  b.pairRules.push_back({{p}, {n}, 0, mmToNm(0.2)});
  x.track("P", 8, 9.75, 20, 13.75, 0, 0.3), x.track("P", 20, 13.75, 32, 9.75, 0, 0.3);
  x.track("N", 8, 10.25, 20, 14.3, 0, 0.3), x.track("N", 20, 14.3, 32, 10.25, 0, 0.3);
  x.track("P", 4, 8, 8, 9.75, 0, 0.3), x.track("P", 32, 9.75, 36, 8, 0, 0.3);
  x.track("N", 4, 11, 8, 10.25, 0, 0.3), x.track("N", 32, 10.25, 36, 11, 0, 0.3);
  const auto z = zipTracks(b, {0, 1, 2, 3});
  EXPECT_TRUE(z) << (z ? "" : z.error());
  if (fixed && !b.zips.empty()) {
    b.zips[0].fixed = true;
    for (Track& t : b.tracks) t.locked |= t.zip >= 0;
  } else {
    x.b.pads[size_t(x.pad("X", 20, 9.5, 6))].copper = 1;
  }
  x.track("S", 11, 13, 20, 16.5), x.track("S", 20, 16.5, 29, 13);
  topo::Topology::assignIds(b);
  return b;
}
SignalCluster cluster(const char* signal, std::vector<std::string> nets) {
  SignalCluster c;
  c.nets = std::move(nets);
  c.signalList = {{signal, {}, {}}};
  return c;
}
}  // namespace

// A wire beside a pair keeps the clearance of the conductor it goes by, and goes round a section that is fixed.
TEST(Regress, WireBesideAPair) {
  for (const bool fixed : {false, true}) {
    Board b = roof(fixed);
    const int s = b.findNet("S");
    topo::Topology t;
    t.build(b);
    EXPECT_TRUE(topo::runF5Model(b, t).drawn);
    for (const DrcViolation& v : runDrc(b))
      if (v.type == DrcViolation::Type::Clearance || v.type == DrcViolation::Type::Short)
        EXPECT_FALSE(itemNet(b, v.a) == s || (v.hasB && itemNet(b, v.b) == s)) << (fixed ? "fixed: " : "free: ") << v.message;
  }
}

// Copper of a net of the signal that is not the pair's is not the pair's own; a single wire does not cross the pair.
TEST(Regress, OwnCopperOfAPair) {
  Board b = zipped();
  b.addNet("A2");
  b.rules.emplace();
  b.hispeed.clusters = {cluster("SA", {"A", "A2"}), cluster("SB", {"B"})};
  DiffSignal d;
  d.name = "D";
  d.signalA = "SA";
  d.signalB = "SB";
  b.hispeed.diffSignals = {d};
  Small more;
  more.b = b;
  more.pad("A2", 15, 20);
  more.track("A", 25, 8, 25, 17);  // across the section
  more.pad("A", 25, 8), more.pad("A", 25, 17);
  b = more.b;
  compileRules(b);
  ASSERT_EQ(b.zips[0].pair, 0);
  topo::Topology::assignIds(b);
  topo::Topology t;
  t.build(b);
  const auto pw = r::find_if(t.wires, [](const topo::Wire& w) { return w.pair >= 0; });
  ASSERT_NE(pw, t.wires.end());
  const topo::LayerMesh& m = *t.mesh(0);
  for (int v = 0; v < int(m.verts.size()); ++v) {
    const topo::Owner& o = t.owners[size_t(m.verts[size_t(v)].owner)];
    if (o.kind != topo::Owner::Kind::Pad) continue;
    const std::string net = b.netName(o.net);
    EXPECT_EQ(t.own(m, v, *pw), net == "A" || net == "B") << net;
  }
  EXPECT_FALSE(t.findCrossings(m).empty());
}

// The end of an axis of one piece pulled onto the other: refused, the section as it was.
TEST(Regress, AxisPulledToAPoint) {
  Small s;
  s.b.netClasses[0].clearance = mmToNm(0.2);
  s.track("A", 8, 9.75, 30, 9.75, 0, 0.3);
  s.track("B", 8, 10.25, 30, 10.25, 0, 0.3);
  ASSERT_TRUE(zipTracks(s.b, {0, 1}));
  ASSERT_EQ(s.b.zips[0].axis.size(), 1u);
  const Track was = s.b.zips[0].axis[0];
  EXPECT_FALSE(moveAxisVertex(s.b, 0, 0, was.b.v()));
  ASSERT_EQ(s.b.zips[0].axis.size(), 1u);
  EXPECT_EQ(s.b.zips[0].axis[0].a, was.a);
  EXPECT_TRUE(moveAxisVertex(s.b, 0, 0, mm(10, 12)));
}

// A differential signal split or taken out: the sections of the others are still theirs, its own are of none.
TEST(Regress, SectionsKeepTheirSignal) {
  Board b = zipped();
  b.addNet("C"), b.addNet("D");
  b.rules.emplace();
  b.hispeed.clusters = {cluster("SA", {"A"}), cluster("SB", {"B"}), cluster("SC", {"C"}), cluster("SD", {"D"})};
  DiffSignal first, own;
  first.name = "FIRST", first.signalA = "SC", first.signalB = "SD";
  own.name = "OWN", own.signalA = "SA", own.signalB = "SB";
  b.hispeed.diffSignals = {first, own};
  b.zips[0].pair = 1;
  compileRules(b);
  ASSERT_EQ(b.zips[0].pair, 1);
  sig::splitDiff(b.hispeed, &*b.rules, "FIRST");
  compileRules(b);
  EXPECT_EQ(b.zips[0].pair, 0);
  sig::splitDiff(b.hispeed, &*b.rules, "OWN");
  compileRules(b);
  EXPECT_EQ(b.zips[0].pair, -1);
}

// Of the nets a cluster is made of none is passed over when one is thrown out before it.
TEST(Regress, ClusterAfterTheLimit) {
  Small x(2, false);
  auto part = [&](const char* ref, std::vector<const char*> nets, double at) {
    Component c;
    c.ref = ref;
    const int ci = int(x.b.components.size());
    x.b.components.push_back(c);
    for (size_t i = 0; i < nets.size(); ++i) {
      Pad p;
      p.number = std::to_string(i + 1);
      p.component = ci;
      p.net = x.b.addNet(nets[i]);
      p.pos = Point(mm(at, double(i)));
      p.shape.w = p.shape.h = mmToNm(0.5);
      p.copper = 1;
      x.b.components[size_t(ci)].pads.push_back(int(x.b.pads.size()));
      x.b.pads.push_back(p);
    }
  };
  part("U1", {"N0", "Z1", "Z2"}, 0);
  part("R1", {"N0", "A"}, 2), part("R2", {"N0", "B"}, 4), part("R3", {"A", "C"}, 6), part("R4", {"B", "D"}, 8);
  SignalSearch s = sig::defaultSearch();
  s.maxNetsInCluster = 3;
  const auto c = sig::buildCluster(x.b, {}, 0, s);
  ASSERT_TRUE(c.cluster) << c.error;
  EXPECT_TRUE(r::contains(c.cluster->nets, std::string("D")));
}

// F6 through the copper leaves a zipped pair to its axis.
TEST(Regress, RefineKeepsSections) {
  Small x;
  x.b.netClasses[0].clearance = mmToNm(0.2);
  for (double at : {4.0, 36.0}) x.pad("A", at, 9), x.pad("B", at, 11);
  auto two = [&](double x1, double y1, double x2, double y2) {
    x.track("A", x1, y1 - 0.25, x2, y2 - 0.25, 0, 0.3), x.track("B", x1, y1 + 0.25, x2, y2 + 0.25, 0, 0.3);
  };
  two(8, 10, 14, 10), two(14, 10, 20, 16), two(20, 16, 26, 10), two(26, 10, 32, 10);
  ASSERT_TRUE(zipTracks(x.b, {0, 1, 2, 3, 4, 5, 6, 7}));
  x.track("A", 4, 9, 8, 9.75, 0, 0.3), x.track("B", 4, 11, 8, 10.25, 0, 0.3);
  x.track("A", 32, 9.75, 36, 9, 0, 0.3), x.track("B", 32, 10.25, 36, 11, 0, 0.3);
  topo::Topology::assignIds(x.b);
  const auto was = conductors(x.b).size();
  topo::refine(x.b, {});
  EXPECT_EQ(x.b.zips.size(), 1u);
  EXPECT_EQ(conductors(x.b).size(), was);
}

// Ends a nanometre apart on two sides of a cell's border meet, and so does an end on the middle of a wire.
TEST(Regress, DelayOfAJoinedWire) {
  for (const bool middle : {false, true}) {
    Small x;
    const int a = x.pad("S", 2, 10), c = x.pad("S", 20, middle ? 14 : 10);
    x.track("S", 2, 10, 10, 10);
    x.track("S", 10, 10, 20, 10);
    if (middle) {
      x.track("S", 15, 10, 20, 14);
      x.b.tracks[1].b = Point(mm(18, 10));
    } else {
      x.b.tracks[0].b.x = 10000499;
      x.b.tracks[1].a.x = 10000501;
    }
    SignalCluster k = cluster("SIG", {"S"});
    k.source = {x.b.components[size_t(x.b.pads[size_t(a)].component)].ref, "1"};
    k.signalList[0].receiver = {x.b.components[size_t(x.b.pads[size_t(c)].component)].ref, "1"};
    x.b.hispeed.clusters = {k};
    const auto d = signalDelays(x.b);
    ASSERT_EQ(d.size(), 1u);
    EXPECT_TRUE(d[0].routed) << middle;
    EXPECT_NEAR(d[0].length / 1e6, middle ? 13 + std::hypot(5, 4) : 18, 0.01);
  }
}

// A fanout keeps off the tracks laid by the same run.
TEST(Regress, FanoutsSeeTheirTracks) {
  Small x(4);
  Board& b = x.b;
  b.netClasses[0].trackWidth = mmToNm(0.15);
  b.netClasses[0].clearance = mmToNm(0.1);
  b.netClasses[0].viaDiameter = mmToNm(0.45);
  b.netClasses[0].viaDrill = mmToNm(0.2);
  b.layers[1].plane = b.layers[2].plane = true;
  b.layers[1].planeNet = b.addNet("GND");
  b.layers[2].planeNet = b.addNet("VCC");
  Pad& g = b.pads[size_t(x.pad("GND", 10, 10, 0.6))];
  g.shape.kind = PadShapeKind::Rect;
  g.shape.h = mmToNm(1.6);
  b.components[0].pos = Point(mm(10, 9));  // (the via goes to the end away from it)
  b.pads[0].pos = Point(mm(10, 10));
  // On the other side, where the GND via would go: it goes farther, its track over them.
  for (double y : {11.0, 12.2, 8.9, 7.7, 6.5}) x.pad("X", 10, y, 0.6, 8);
  b.pads[size_t(x.pad("VCC", 10.8, 11.6, 0.5))].angle = 180;
  placeFanouts(b);
  EXPECT_EQ(count(b, DrcViolation::Type::Clearance) + count(b, DrcViolation::Type::Short), 0u);
}

// Two pads of no net one over the other, and a wire of none across: the areas are made all the same.
TEST(Regress, WiresToCopperByLooseCopper) {
  Small x(1);
  x.b.netClasses[0].clearance = mmToNm(0.2);
  x.pad("A", 4, 4), x.pad("A", 26, 4);
  x.track("A", 4, 4, 26, 4, 0, 0.3);
  x.pad(nullptr, 12, 8, 2), x.pad(nullptr, 13, 8.3, 2), x.pad(nullptr, 13.2, 7.7, 1.5);
  x.track(nullptr, 10, 7, 18, 9.5, 0, 0.3);
  auto faults = [&] { return count(x.b, DrcViolation::Type::Clearance) + count(x.b, DrcViolation::Type::Short); };
  const size_t was = faults();  // (of the loose copper among itself)
  const auto res = wiresToCopper(x.b, {{x.b.findNet("A")}, {}});
  EXPECT_EQ(res.areas, 1);
  EXPECT_EQ(faults(), was);
}

// An arc with its middle on the chord is as long as the chord; an arc of more than half a turn rounds no corner.
TEST(Regress, ArcsAtTheEdges) {
  Track t;
  t.a = Point(mm(0, 0));
  t.b = Point(mm(1, 0));
  t.mid = Point(mm(0.5, 0));
  EXPECT_DOUBLE_EQ(t.length(), 1e6);

  Graphic g;
  g.kind = GraphicKind::Poly;
  const double a = std::numbers::pi / 6;  // the sides come to the circle of radius 5 at its tangents, 240 degrees between
  const Vec2 p = mm(5 * std::cos(a), -5 * std::sin(a)), q = mm(-5 * std::cos(a), -5 * std::sin(a));
  g.pts = {mm(0, -10), p, q};
  g.arcs = {0, 240, 0};
  std::vector<Vec2> corners;
  std::vector<double> radii;
  polygonCorners(g, corners, radii, 5000);
  EXPECT_GT(corners.size(), 6u) << "the arc in chords";
  for (Vec2 c : corners) EXPECT_LT(c.len(), 10.1e6);
  for (double x : radii) EXPECT_EQ(x, 0);
}

// A wire fixed by hand through another net's via: with the via gone, or moved off, the model has nothing against it.
TEST(Regress, ViolationGoesWithItsVia) {
  for (const bool gone : {false, true}) {
    Small x;
    x.pad("A", 4, 10), x.pad("A", 30, 10);
    x.b.tracks[size_t(x.track("A", 4, 10, 30, 10))].locked = true;
    Via v;
    v.pos = Point(mm(15, 10));
    v.diameter = mmToNm(0.8);
    v.drill = mmToNm(0.4);
    v.layers = 3;
    v.net = x.b.addNet("B");
    x.b.vias.push_back(v);
    topo::Topology::assignIds(x.b);
    topo::Topology t;
    t.build(x.b);
    ASSERT_FALSE(t.violations.empty());
    Board now = x.b;
    if (gone) now.vias.clear();
    else now.vias[0].pos = Point(mm(15, 14));
    if (t.follow(x.b, now)) EXPECT_TRUE(t.violations.empty()) << gone;
  }
}

// The wires at a branch point made wider: the branch point of the live model is as wide as the one of a new model.
TEST(Regress, BranchPointOfWiderWires) {
  Small x;
  x.pad("A", 4, 10), x.pad("A", 30, 10), x.pad("A", 17, 20);
  x.track("A", 4, 10, 17, 10), x.track("A", 17, 10, 30, 10), x.track("A", 17, 10, 17, 20);
  topo::Topology::assignIds(x.b);
  auto widest = [](const topo::Topology& t) {
    double w = 0;
    for (const topo::Owner& o : t.owners)
      if (o.kind == topo::Owner::Kind::Junction && o.layers) w = std::max(w, o.halfWidth);
    return w;
  };
  topo::Topology t;
  t.build(x.b);
  Board now = x.b;
  for (double w : {1.0, 0.3}) {
    const Board was = now;
    for (Track& k : now.tracks) k.width = mmToNm(w);
    ASSERT_TRUE(t.follow(was, now));
    EXPECT_DOUBLE_EQ(widest(t), mmToNm(w) / 2.0);
  }
}

// Two branch points in one another's copper come together at the one a wire fixed by hand ends at.
TEST(Regress, BranchPointsMeetAtTheFixedWire) {
  Small x;
  Board& b = x.b;
  for (auto [px, py] : {std::pair{4.0, 6.0}, {4.0, 14.0}, {30.0, 6.0}, {30.0, 14.0}}) x.pad("A", px, py);
  x.track("A", 4, 6, 15, 10, 0, 0.5), x.track("A", 4, 14, 15, 10, 0, 0.5), x.track("A", 15, 10, 15.2, 10, 0, 0.5);
  x.track("A", 30, 6, 15.2, 10, 0, 0.5);
  const int fixed = x.track("A", 30, 14, 15.2, 10, 0, 0.5);
  b.tracks[size_t(fixed)].locked = true;
  topo::Topology::assignIds(b);
  const Track was = b.tracks[size_t(fixed)];
  topo::Topology t;
  t.build(b);
  topo::mergeBranchPoints(b, t);
  const auto it = r::find(b.tracks, was.id, &Track::id);
  ASSERT_NE(it, b.tracks.end());
  EXPECT_EQ(it->a, was.a);
  EXPECT_EQ(it->b, was.b);
}

// A vertex put exactly on the line a wire takes through a triangle: every two crossings of the wire in turn are in
// one triangle still.
TEST(Regress, VertexOnAChord) {
  for (const auto& at : {Vec2{17, 15}, Vec2{12, 15}, Vec2{20, 15}, Vec2{25, 15}}) {
    Small x;
    x.pad("A", 4, 15), x.pad("A", 36, 15), x.pad("B", 15, 5), x.pad("B", 15, 25), x.pad("B", 25, 5), x.pad("B", 25, 25);
    x.track("A", 4, 15, 36, 15);
    topo::Topology::assignIds(x.b);
    topo::Topology t;
    t.build(x.b);
    topo::Owner o;
    o.kind = topo::Owner::Kind::Via;
    o.net = x.b.findNet("B");
    o.c = mm(at.x, at.y);
    o.halfWidth = 1e5;
    o.shape = Shape::circle(o.c, o.halfWidth);
    o.layers = 1;
    ASSERT_GE(topo::insertOwner(t, o, false), 0);
    const topo::LayerMesh& m = *t.mesh(0);
    for (const topo::Wire& w : t.wires)
      for (size_t k = 1; k < w.cross.size(); ++k) {
        const topo::Edge &e = m.edges[size_t(t.crossings[size_t(w.cross[k - 1])].edge)], &f = m.edges[size_t(t.crossings[size_t(w.cross[k])].edge)];
        EXPECT_TRUE(r::any_of(e.t, [&](int tri) { return tri >= 0 && r::contains(f.t, tri); })) << at.x << ", crossing " << k;
      }
  }
}

// «Остановить» before F6 has begun: nothing is taken out or moved.
TEST(Regress, StoppedF6) {
  auto lb = io::loadBoard(data("topor/Example_06/Signals.fst"));
  ASSERT_TRUE(lb) << lb.error();
  Board& b = **lb;
  topo::Topology::assignIds(b);
  topo::Topology t;
  t.build(b);
  const size_t vias = b.vias.size();
  std::atomic<bool> stop = true;
  topo::RefineModelOptions o;
  o.cancel = &stop;
  const auto res = topo::refineModel(b, t, o);
  EXPECT_EQ(b.vias.size(), vias);
  EXPECT_EQ(res.junctionMoves, 0);
  EXPECT_LE(res.drawings, 2);
}

TEST(Regress, PcadPadsOfNoPattern) {
  auto loaded = io::loadBoard(data("el4134_pcad_ascii.pcb"));
  ASSERT_TRUE(loaded);
  Board& b = **loaded;
  std::vector<int> free;
  for (int i = 0; i < int(b.components.size()); ++i)
    if (b.components[size_t(i)].ref.empty() && b.components[size_t(i)].pads.size() == 1) free.push_back(i);
  ASSERT_EQ(free.size(), 4u);
  const int gnda = b.findNet("GNDA");
  ASSERT_GE(gnda, 0);
  EXPECT_EQ(r::count_if(free, [&](int i) { return b.pads[size_t(b.components[size_t(i)].pads[0])].net == gnda; }), 2);
  // Not touched, they stay as the file has them; moved, off the net and on another, they are read back so.
  const std::string src = *io::readFile(data("el4134_pcad_ascii.pcb"));
  auto pads = [](const std::string& s) {
    size_t n = 0;
    for (size_t at = 0; (at = s.find("(pad (padNum", at)) != std::string::npos; ++at) ++n;
    return n;
  };
  auto same = io::writePcad(b);
  ASSERT_TRUE(same);
  EXPECT_EQ(pads(*same), pads(src));
  b.moveComponent(free[0], b.components[size_t(free[0])].pos + Point(mm(1, 0)));
  const Vec2 at = b.components[size_t(free[0])].pos.v();
  b.pads[size_t(b.components[size_t(free[0])].pads[0])].net = -1;
  b.pads[size_t(b.components[size_t(free[3])].pads[0])].net = gnda;
  auto out = io::writePcad(b);
  ASSERT_TRUE(out);
  auto read = io::readPcad(*out, "x.pcb");
  ASSERT_TRUE(read);
  const Board* back = read->get();
  EXPECT_LT((back->components[size_t(free[0])].pos.v() - at).len(), 200);
  EXPECT_EQ(back->pads[size_t(back->components[size_t(free[0])].pads[0])].net, -1);
  const int net = back->pads[size_t(back->components[size_t(free[3])].pads[0])].net;
  ASSERT_GE(net, 0);
  EXPECT_EQ(back->nets[size_t(net)].name, "GNDA");
}

// Specctra: the side and the turn of the parts, one image for parts alike, the plane layers and the copper areas.
TEST(Regress, DsnPlacesAndPlanes) {
  Small x(4);
  Board& b = x.b;
  auto part = [&](double px, double py, double angle, Side side, const char* fp) {
    const int ci = int(b.components.size());
    Component c;
    c.ref = "U" + std::to_string(ci + 1);
    c.footprint = fp;
    c.value = "10k \"x\"";
    c.pos = Point(mm(px, py));
    c.angle = angle;
    c.side = side;
    c.locked = ci == 1;
    for (int i = 0; i < 3; ++i) {
      Pad p;
      p.component = ci;
      p.number = std::to_string(i + 1);
      p.shape.kind = PadShapeKind::Rect;
      p.shape.w = mmToNm(1.2), p.shape.h = mmToNm(0.6);
      p.localPos = Point(mm(i == 2 ? 2 : 0, i == 1 ? 1.5 : 0));
      p.localAngle = i == 1 ? 30 : 0;
      p.copper = LayerMask(1) << (side == Side::Bottom ? 3 : 0);
      p.net = b.addNet(i == 0 ? "GND" : "S" + std::to_string(3 * ci + i));
      c.pads.push_back(int(b.pads.size()));
      b.pads.push_back(p);
    }
    b.components.push_back(c);
    b.updatePadPositions(ci);
  };
  part(8, 8, 0, Side::Top, "SOT");
  part(16, 8, 90, Side::Top, "SOT");
  part(24, 8, 37, Side::Top, "OTHER");
  part(8, 20, 0, Side::Bottom, "BACK");
  part(16, 20, 270, Side::Bottom, "BACK");
  const int gnd = b.findNet("GND");
  b.layers[1].plane = true;
  b.layers[1].planeNet = gnd;
  Zone z;
  z.layer = 0, z.net = gnd;
  z.outline = {mm(1, 1), mm(30, 1), mm(30, 12), mm(1, 12)};
  b.zones.push_back(z);
  z.net = kNoNet, z.solid = true;
  z.outline = {mm(32, 20), mm(36, 20), mm(36, 26), mm(32, 26)};
  b.zones.push_back(z);
  Keepout k;
  k.wires = k.vias = false, k.pour = true, k.layers = 1;
  Graphic hole;
  hole.kind = GraphicKind::Poly;
  hole.filled = true;
  hole.pts = {mm(12, 3), mm(14, 3), mm(14, 5), mm(12, 5)};
  k.shape = {hole};
  b.keepouts.push_back(k);
  b.components[1].ref = "U-2 \"a\"";
  const std::string text = io::writeDsn(b);
  // A contact's component and pin are quoted each by itself, and only when they have to be.
  EXPECT_NE(text.find(" U1-1 'U-2 \"a\"'-1 "), std::string::npos) << text;
  size_t images = 0;
  for (size_t at = 0; (at = text.find("(image ", at)) != std::string::npos; ++at) ++images;
  EXPECT_EQ(images, 3u) << text;
  auto read = io::readDsn(text, "x.dsn");
  ASSERT_TRUE(read) << read.error();
  const Board& same = **read;
  ASSERT_EQ(same.components.size(), b.components.size());
  for (const Component& was : b.components) {
    const Component& c = same.components[size_t(same.findComponent(was.ref))];
    EXPECT_EQ(c.side, was.side);
    EXPECT_NEAR(c.angle, was.angle, 1e-6);
    EXPECT_EQ(c.value, was.value);
    EXPECT_EQ(c.locked, was.locked);
    EXPECT_LT((c.pos.v() - was.pos.v()).len(), 2);
    ASSERT_EQ(c.pads.size(), was.pads.size());
    for (size_t i = 0; i < c.pads.size(); ++i) {
      const Pad &p = same.pads[size_t(c.pads[i])], &q = b.pads[size_t(was.pads[i])];
      EXPECT_LT((p.pos.v() - q.pos.v()).len(), 5) << was.ref << " " << i;
      EXPECT_EQ(p.copper, q.copper);
      EXPECT_EQ(same.netName(p.net), b.netName(q.net));
      // The same figure, turned the same.
      const BBox a = p.shapeGeom().bbox(), e = q.shapeGeom().bbox();
      EXPECT_NEAR(a.minX, e.minX, 100) << was.ref << " " << i;
      EXPECT_NEAR(a.maxX, e.maxX, 100) << was.ref << " " << i;
      EXPECT_NEAR(a.minY, e.minY, 100) << was.ref << " " << i;
      EXPECT_NEAR(a.maxY, e.maxY, 100) << was.ref << " " << i;
    }
  }
  EXPECT_TRUE(same.layers[1].plane && !same.layers[0].plane && !same.layers[2].plane);
  EXPECT_EQ(same.netName(same.layers[1].planeNet), "GND");
  auto on = [&](LayerId l) { return r::count_if(same.zones, [&](const Zone& a) { return a.layer == l; }); };
  EXPECT_EQ(on(0), 2);
  EXPECT_EQ(on(1), 1);  // the plane layer's own
  const auto pour = r::find_if(same.zones, [](const Zone& a) { return a.layer == 0 && !a.solid; });
  const auto solid = r::find_if(same.zones, [](const Zone& a) { return a.solid; });
  ASSERT_TRUE(pour != same.zones.end() && solid != same.zones.end());
  EXPECT_EQ(same.netName(pour->net), "GND");
  EXPECT_NEAR(std::abs(polygonArea(pour->outline)) / 1e12, 29 * 11, 0.01);
  EXPECT_EQ(solid->net, kNoNet);
  EXPECT_NEAR(std::abs(polygonArea(solid->outline)) / 1e12, 24, 0.01);
  ASSERT_EQ(same.keepouts.size(), 1u);
  EXPECT_TRUE(same.keepouts[0].pour && same.keepouts[0].layers == 1);
}

// A pad left out on a layer: its hole is there, and F5 and F7 lay the wires of others round it, its own net's over it.
TEST(Regress, ModelSeesHolesOfPads) {
  for (const bool slot : {false, true}) {
    Small x;
    Board& b = x.b;
    b.netClasses[0].clearance = b.netClasses[0].trackWidth = mmToNm(0.2);
    x.pad("A", 5, 15), x.pad("A", 35, 15.3), x.pad("H", 20, 28, 1, 2);
    const int h = x.pad("H", 20, 15, 2, 2, 1.2);  // copper on the bottom alone
    if (slot) b.pads[size_t(h)].drillH = mmToNm(0.6);
    x.track("A", 5, 15, 20, 15.5), x.track("A", 20, 15.5, 35, 15.3);
    x.track("H", 20, 28, 20, 15, 1);
    b.rebuildNetIndex();
    topo::Topology::assignIds(b);
    topo::Topology t;
    t.build(b);
    ASSERT_GE(t.holeOwner[size_t(h)], 0);
    EXPECT_EQ(t.owners[size_t(t.holeOwner[size_t(h)])].layers, 1u);
    EXPECT_TRUE(t.check().empty());
    // The model's file has it.
    const auto dir = scratch("holes");
    const std::string path = (dir / "a.xrtopo").string();
    ASSERT_TRUE(topo::saveTopology(t, b, path));
    auto l = topo::loadTopology(b, path);
    ASSERT_TRUE(l) << l.error();
    EXPECT_EQ(l->holeOwner, t.holeOwner);
    EXPECT_EQ(l->padOwner, t.padOwner);
    std::filesystem::remove_all(dir);
    // The component moved: the hole goes with it.
    Board now = b;
    now.moveComponent(b.pads[size_t(h)].component, Point(mm(21, 17)));
    topo::Topology f = t;
    ASSERT_TRUE(f.follow(b, now));
    EXPECT_LT((f.owners[size_t(f.holeOwner[size_t(h)])].c - mm(21, 17)).len(), 5);
    DrcOptions o;
    o.unconnected = false;
    EXPECT_FALSE(runDrc(b, o).empty());
    Board five = b;
    topo::Topology m = t;
    EXPECT_TRUE(topo::runF5Model(five, m).drawn);
    for (const DrcViolation& v : runDrc(five, o)) ADD_FAILURE() << "F5: " << v.message;
    m = t;
    Board seven = b;
    EXPECT_TRUE(topo::optimizeModel(seven, m).drawn);
    for (const DrcViolation& v : runDrc(seven, o)) ADD_FAILURE() << "F7: " << v.message;
  }
  // Its own net over it: nothing stops the wire, and it is as it was.
  Small y;
  y.pad("H", 5, 15), y.pad("H", 35, 15);
  y.pad("H", 20, 15, 2, 2, 1.2);
  y.track("H", 5, 15, 35, 15);
  topo::Topology::assignIds(y.b);
  topo::Topology t;
  t.build(y.b);
  EXPECT_TRUE(t.violations.empty());
  EXPECT_TRUE(topo::runF5Model(y.b, t).drawn);
  double len = 0;
  for (const Track& k : y.b.tracks) len += (k.b.v() - k.a.v()).len();
  EXPECT_NEAR(len / 1e6, 30, 0.01);
}

// Two vias pressed together by a force on one of them go as one, whichever comes first on the board (the one at rest
// first had no share of it, and both stood).
TEST(Regress, TouchingViasShareTheForce) {
  double went[2];
  for (const bool restingFirst : {true, false}) {
    Small x;
    Board& b = x.b;
    b.netClasses[0].clearance = b.netClasses[0].trackWidth = mmToNm(0.2);
    for (double px : {6.0, 34.0}) x.pad("REST", px, 15);
    x.pad("PULL", 10, 17), x.pad("PULL", 30, 17), x.pad("PULL", 2, 5, 1, 2), x.pad("PULL", 38, 5, 1, 2);
    Via rest, pull;
    rest.pos = Point(mm(20, 15)), pull.pos = Point(mm(20, 15.8));
    rest.net = b.findNet("REST"), pull.net = b.findNet("PULL");
    rest.layers = pull.layers = 3;
    rest.diameter = pull.diameter = mmToNm(0.6);
    rest.drill = pull.drill = mmToNm(0.3);
    b.vias = restingFirst ? std::vector{rest, pull} : std::vector{pull, rest};
    x.track("REST", 6, 15, 20, 15), x.track("REST", 20, 15, 34, 15);
    x.track("PULL", 10, 17, 20, 15.8), x.track("PULL", 30, 17, 20, 15.8);
    x.track("PULL", 20, 15.8, 2, 5, 1), x.track("PULL", 20, 15.8, 38, 5, 1);
    topo::Topology::assignIds(b);
    topo::Topology t;
    t.build(b);
    EXPECT_TRUE(topo::optimizeModel(b, t).drawn);
    ASSERT_EQ(b.vias.size(), 2u);
    went[restingFirst] = mm(0, 15).y - b.vias[restingFirst ? 0 : 1].pos.v().y;
  }
  EXPECT_GT(went[true], mmToNm(1));
  EXPECT_GT(went[false], mmToNm(1));
}

// The labels of P-CAD's components on the bottom are mirrored each by its own word, and written so.
TEST(Regress, PcadLabelsKeepTheirMirror) {
  const std::string src = *io::readFile(data("el4134_pcad_ascii.pcb"));
  auto lb = io::readPcad(src, "x.pcb");
  ASSERT_TRUE(lb);
  auto out = io::writePcad(**lb);
  ASSERT_TRUE(out);
  auto mirrored = [](const std::string& s) {
    size_t n = 0;
    for (size_t at = 0; (at = s.find("(isFlipped True)", at)) != std::string::npos; ++at) ++n;
    return n;
  };
  EXPECT_GT(mirrored(src), 0u);
  EXPECT_EQ(mirrored(*out), mirrored(src));
  auto back = io::readPcad(*out, "x.pcb");
  ASSERT_TRUE(back);
  ASSERT_EQ((*back)->texts.size(), (*lb)->texts.size());
  for (size_t i = 0; i < (*lb)->texts.size(); ++i) {
    EXPECT_EQ((*back)->texts[i].mirror, (*lb)->texts[i].mirror) << i;
    EXPECT_NEAR((*back)->texts[i].angle, (*lb)->texts[i].angle, 1e-6) << i;
  }
}

// KiCad's pours: the polygons of an area with no word of the pen are its middle line up to KiCad 8 — the copper is half
// the least width wider; those written here are the copper itself, and said to be. KiCad 5 does not know the word.
TEST(Regress, KicadPourAndThePen) {
  auto board = [](int version, const std::string& word) {
    return "(kicad_pcb (version " + std::to_string(version) + R"() (layers (0 F.Cu signal) (31 B.Cu signal) (44 Edge.Cuts user))
  (net 0 "") (net 1 GND)
  (gr_rect (start 0 0) (end 40 30) (layer Edge.Cuts) (width 0.1))
  (zone (net 1) (net_name GND) (layer F.Cu) (hatch edge 0.5) (connect_pads (clearance 0.2)) (min_thickness 0.25))" + word + R"(
    (fill yes (thermal_gap 0.3) (thermal_bridge_width 0.3)) (polygon (pts (xy 2 2) (xy 38 2) (xy 38 28) (xy 2 28)))
    (filled_polygon (layer F.Cu) (pts (xy 10 10) (xy 20 10) (xy 20 20) (xy 10 20)))))";
  };
  auto width = [](const Board& b) {
    BBox box;
    for (const Polyline& f : b.zones.at(0).filled)
      for (Vec2 p : f) box.add(p);
    return (box.maxX - box.minX) / 1e6;
  };
  const std::string no = " (filled_areas_thickness no)";
  struct Case { int version; std::string word; double width; };
  for (const Case& c : {Case{20171130, "", 10.25}, {20221018, "", 10.25}, {20221018, no, 10}, {20260206, "", 10}}) {
    SCOPED_TRACE(std::to_string(c.version) + c.word);
    auto read = io::readKicad(board(c.version, c.word), "x.kicad_pcb");
    ASSERT_TRUE(read) << read.error();
    Board& b = **read;
    ASSERT_EQ(b.zones.size(), 1u);
    EXPECT_NEAR(width(b), c.width, 1e-3);
    // Not poured anew: the file's own polygons.
    EXPECT_NE(io::writeKicad(b).find("10 20"), std::string::npos);
    // Poured anew: as wide when read again, the word where the format has it.
    b.zones[0].filled = {{mm(5, 5), mm(25, 5), mm(25, 25), mm(5, 25)}};
    const std::string out = io::writeKicad(b);
    EXPECT_EQ(out.find("filled_areas_thickness no") != std::string::npos, c.version == 20221018);
    auto back = io::readKicad(out, "x.kicad_pcb");
    ASSERT_TRUE(back) << back.error();
    EXPECT_NEAR(width(**back), 20, 1e-3);
    // A file of its own.
    b.source.reset();
    const std::string anew = io::writeKicad(b);
    EXPECT_NE(anew.find("filled_areas_thickness no"), std::string::npos);
  }
}

// The designators of the parts on the bottom are mirrored in a KiCad file written anew.
TEST(Regress, KicadBottomDesignatorsAreMirrored) {
  auto lb = io::readPcad(*io::readFile(data("el4134_pcad_ascii.pcb")), "x.pcb");
  ASSERT_TRUE(lb);
  const auto bottom = size_t(r::count((*lb)->components, Side::Bottom, &Component::side));
  ASSERT_GT(bottom, 0u);
  const std::string out = io::writeKicad(**lb);
  size_t n = 0;
  for (size_t at = 0; (at = out.find("(justify mirror)", at)) != std::string::npos; ++at) ++n;
  EXPECT_EQ(n, 2 * bottom);  // (the designator and the value)
}

// P-CAD ends a file at the small «я» of CP1251 (0xFF): the capital is written, in the design, in the file beside it
// — which finds its objects by those names — and in an ECO file.
TEST(Regress, NoSmallYaForPcad) {
  auto lb = io::readPcad(*io::readFile(data("el4134_pcad_ascii.pcb")), "x.pcb");
  ASSERT_TRUE(lb);
  Board& b = **lb;
  const int net = r::find_if(b.tracks, [](const Track& t) { return t.net >= 0; })->net;
  ASSERT_EQ(edit::renameNet(b, net, "Земля"), "");
  b.nets[size_t(net)].flexFixed = true;
  const std::filesystem::path dir = std::filesystem::temp_directory_path() / "xr_no_small_ya";
  std::filesystem::create_directories(dir);
  const std::string path = (dir / "ya.pcb").string();
  auto saved = io::saveBoard(b, path);
  ASSERT_TRUE(saved) << saved.error();
  EXPECT_EQ(io::readFile(path)->find('\xFF'), std::string::npos);
  auto back = io::loadBoard(path);
  ASSERT_TRUE(back) << back.error();
  const int now = (*back)->findNet("ЗемлЯ");
  ASSERT_GE(now, 0);
  EXPECT_TRUE((*back)->nets[size_t(now)].flexFixed);
  // The design still open is the one saved.
  EXPECT_TRUE(io::netlistDiff(**back, b).empty());
  ASSERT_EQ(edit::renameNet(b, net, "Новая"), "");
  const auto changes = io::netlistDiff(**back, b);
  ASSERT_EQ(changes.size(), 1u);
  EXPECT_EQ(io::pcadEcoText(changes, "x", "Схемая", 0).find('\xFF'), std::string::npos);
  // Two nets are not made one.
  b.addNet("НоваЯ");
  EXPECT_FALSE(io::writePcad(b));
  std::filesystem::remove_all(dir);
}
