// TopoR PCB (.fst) reader/writer tests.
#include <gtest/gtest.h>

#include <filesystem>
#include <functional>

#include <cmath>
#include <algorithm>
#include <map>
#include <set>
#include <tuple>

#include "core/Connectivity.h"
#include "core/SpatialIndex.h"
#include "core/Padstack.h"
#include "core/ZoneFill.h"
#include "geom/Geometry.h"
#include "io/BoardIO.h"
#include "io/Report.h"
#include "io/topor/Fst.h"
#include "io/topor/FsProj.h"
#include "io/xml/Xml.h"

using namespace xr;

static std::string data(const char* name) { return std::string(XR_TEST_DATA) + "/" + name; }

static double dist(Point a, Point b) { return (a.v() - b.v()).len(); }

// Copper indices (0 = top) of the layers a pad sits on; layer ids differ between readers.
static std::set<int> copperIndices(const Board& b, const Pad& p) {
  std::set<int> s;
  for (LayerId l : b.copperLayers())
    if (p.onLayer(l)) s.insert(b.layers[l].copperIndex);
  return s;
}

// Pads of a component keyed by pad number.
static std::map<std::string, const Pad*> padsByNumber(const Board& b, const Component& c) {
  std::map<std::string, const Pad*> m;
  for (int pi : c.pads) m.emplace(b.pads[pi].number, &b.pads[pi]);
  return m;
}

TEST(Xml, ParseBasics) {
  auto doc = xml::parse(
      "\xEF\xBB\xBF<?xml version=\"1.0\"?>\r\n<!-- c -->\r\n"
      "<a x=\"1.5\" s=\"a &amp; b\">\r\n <b/>\r\n <b y=\"on\">text</b>\r\n</a>");
  ASSERT_TRUE(doc) << doc.error();
  EXPECT_EQ(doc->name, "a");
  EXPECT_DOUBLE_EQ(doc->num("x"), 1.5);
  EXPECT_EQ(doc->attr("s"), "a & b");
  ASSERT_EQ(doc->findAll("b").size(), 2u);
  EXPECT_TRUE(doc->findAll("b")[1]->flag("y"));
  EXPECT_EQ(doc->findAll("b")[1]->text, "text");
  EXPECT_FALSE(xml::parse("<a><b></a>"));
  xml::Writer w;
  w.open("A", {{"k", "v\"<"}});
  w.empty("B");
  w.close();
  EXPECT_EQ(w.str(), "<A k=\"v&quot;&lt;\">\r\n\t<B/>\r\n</A>\r\n");
}

TEST(FstIO, ReadExample03) {
  auto r = io::loadBoard(data("topor/Example_03/arz_2L.fst"));
  ASSERT_TRUE(r) << r.error();
  const Board& b = **r;
  EXPECT_EQ(b.copperCount(), 2);
  EXPECT_EQ(b.layers[b.topCopper()].name, "Top");
  EXPECT_EQ(b.layers[b.bottomCopper()].name, "Bottom");
  EXPECT_GT(b.components.size(), 50u);
  EXPECT_GT(b.pads.size(), 500u);
  EXPECT_GT(b.nets.size(), 50u);
  EXPECT_GT(b.tracks.size(), 1000u);
  EXPECT_GT(b.vias.size(), 100u);
  ASSERT_EQ(b.outline.size(), 1u);  // the Specctra signal boundary is not a cutout
  BBox bb;
  for (auto& p : b.outline[0]) bb.add(p);
  EXPECT_NEAR(bb.width(), 102.2e6, 1e3);
  EXPECT_NEAR(bb.height(), 112.2e6, 1e3);
  // Rules: width 0.2, clearance 0.2 minimum (0.3 nominal), default via CCTVIA 1.016/0.6
  EXPECT_EQ(b.netClasses[0].trackWidth, mmToNm(0.2));
  EXPECT_EQ(b.netClasses[0].clearance, mmToNm(0.2));
  // Through-hole pads span both layers, SMD pads one layer on the component side.
  int c12 = b.findComponent("C12");
  ASSERT_GE(c12, 0);
  EXPECT_EQ(b.components[c12].side, Side::Bottom);
  EXPECT_DOUBLE_EQ(b.components[c12].angle, 270);
  for (int pi : b.components[c12].pads) {
    EXPECT_EQ(b.pads[pi].drill, 0);
    EXPECT_EQ(b.pads[pi].copper, LayerMask(1) << b.bottomCopper());
    EXPECT_EQ(b.pads[pi].shape.kind, PadShapeKind::Rect);
  }
  int fp1 = b.findComponent("FP1");
  ASSERT_GE(fp1, 0);
  ASSERT_EQ(b.components[fp1].pads.size(), 1u);
  EXPECT_EQ(b.pads[b.components[fp1].pads[0]].drill, mmToNm(1.1));
  EXPECT_EQ(b.pads[b.components[fp1].pads[0]].pos, Point(mmToNm(75.3), -mmToNm(15.3)));
  // Fully routed by TopoR.
  EXPECT_EQ(Connectivity::compute(b).ratsnest.size(), 0u);
}

// The same board imported by TopoR from Specctra: pad positions and nets must agree with our
// DSN reader, which validates placement/mirroring/rotation conventions.
TEST(FstIO, MatchesDsn) {
  auto fst = io::loadBoard(data("topor/Example_03/arz_2L.fst"));
  auto dsn = io::loadBoard(data("topor/Example_03/arz_master.dsn"));
  ASSERT_TRUE(fst) << fst.error();
  ASSERT_TRUE(dsn) << dsn.error();
  const Board& f = **fst;
  const Board& d = **dsn;
  EXPECT_EQ(f.nets.size(), d.nets.size());
  // The boundary of the wires («signal») is no cutout, built anew either.
  EXPECT_EQ(d.outline.size(), 1u);
  io::rebuildOutline(**dsn);
  EXPECT_EQ(d.outline.size(), 1u);
  EXPECT_NEAR([&] { BBox bb; for (const Vec2& p : d.outline[0]) bb.add(p); return bb.width(); }(), 102.2e6, 1e3);
  int compared = 0, netMismatch = 0;
  for (auto& fc : f.components) {
    int di = d.findComponent(fc.ref);
    if (di < 0) continue;  // FreePads are not components in the DSN
    const Component& dc = d.components[di];
    EXPECT_EQ(fc.side, dc.side) << fc.ref;
    EXPECT_NEAR(dist(fc.pos, dc.pos), 0, 1000) << fc.ref;
    auto fp = padsByNumber(f, fc), dp = padsByNumber(d, dc);
    ASSERT_EQ(fp.size(), dp.size()) << fc.ref;
    for (auto& [num, pad] : fp) {
      auto it = dp.find(num);
      ASSERT_NE(it, dp.end()) << fc.ref << "-" << num;
      EXPECT_NEAR(dist(pad->pos, it->second->pos), 0, 1000) << fc.ref << "-" << num;
      EXPECT_EQ(pad->isThrough(), it->second->isThrough()) << fc.ref << "-" << num;
      // (as it lies: TopoR writes the turn of a pin behind its place, and it was not read)
      auto extent = [](const Board& x, const Pad* p) { return itemShapes(x, {ItemType::Pad, int(p - x.pads.data())}).at(0).bbox(); };
      const BBox fb = extent(f, pad), db = extent(d, it->second);
      EXPECT_NEAR(fb.width(), db.width(), 2000) << fc.ref << "-" << num;
      EXPECT_NEAR(fb.height(), db.height(), 2000) << fc.ref << "-" << num;
      std::string fn = pad->net >= 0 ? f.nets[pad->net].name : "";
      std::string dn = it->second->net >= 0 ? d.nets[it->second->net].name : "";
      if (fn != dn) ++netMismatch;
      ++compared;
    }
  }
  EXPECT_GT(compared, 500);
  EXPECT_EQ(netMismatch, 0);
  EXPECT_EQ(d.components.size() + 0u, size_t(r::count_if(f.components, [&](const std::string& ref) { return d.findComponent(ref) >= 0; },
                                                         &Component::ref)));
}

TEST(FstIO, Arcs) {
  auto r = io::loadBoard(data("topor/Example_04/Arcs.fst"));
  ASSERT_TRUE(r) << r.error();
  const Board& b = **r;
  int arcs = 0;
  for (auto& t : b.tracks) {
    if (!t.isArc()) continue;
    ++arcs;
    auto g = ArcGeom::fromThreePoints(t.a.v(), t.mid->v(), t.b.v());
    ASSERT_TRUE(g.valid);
    EXPECT_NEAR((t.b.v() - g.center).len(), g.radius, g.radius * 1e-3 + 100);
    EXPECT_LT(std::abs(g.sweep), kPi + 1e-6);  // TopoR arcs are at most a half turn in practice
  }
  EXPECT_GT(arcs, 10);
  // First arc of the file: TrackArcCW centre (215.36,120.4) from (216.4599,121.035) to (216.63,120.4).
  const Track* first = nullptr;
  for (auto& t : b.tracks)
    if (t.isArc() && t.b == Point(mmToNm(216.63), -mmToNm(120.4))) { first = &t; break; }
  ASSERT_NE(first, nullptr);
  auto g = ArcGeom::fromThreePoints(first->a.v(), first->mid->v(), first->b.v());
  EXPECT_NEAR(g.center.x, mmToNm(215.36), 2000);
  EXPECT_NEAR(g.center.y, -mmToNm(120.4), 2000);
  // Clockwise on screen (Y up) = clockwise in our Y-down frame as drawn: the mid point lies
  // above the chord's right side; check via the DSN-style rule: sweep sign flips with the Y axis.
  EXPECT_GT(g.sweep, 0);  // CW in Y-up appears as positive sweep in Y-down math
  EXPECT_EQ(Connectivity::compute(b).ratsnest.size(), 0u);
}

TEST(FstIO, ReadAllExamples) {
  const char* files[] = {"topor/Example_01/SingleLayer.fst", "topor/Example_02/Placement.fst",
                         "topor/Example_02/Placement_standard_routing.fst", "topor/Example_03/arz_4L.fst",
                         "topor/Example_05/MinVia.fst", "topor/Example_06/Signals.fst"};
  for (auto* f : files) {
    auto r = io::loadBoard(data(f));
    ASSERT_TRUE(r) << f << ": " << r.error();
    EXPECT_GT((*r)->components.size(), 0u) << f;
    EXPECT_GT((*r)->pads.size(), 0u) << f;
    EXPECT_GE((*r)->outline.size(), 1u) << f;
  }
  auto s = io::loadBoard(data("topor/Example_06/Signals.fst"));
  ASSERT_TRUE(s);
  EXPECT_GT((*s)->zones.size(), 0u);
  EXPECT_GT((*s)->copperCount(), 2);
}

// Figures keep their kind through a .fst: a rectangle of the outline, a polygon's arcs, a copper area's circle.
TEST(FstIO, FiguresKeepTheirKind) {
  auto r = io::loadBoard(data("topor/Example_03/arz_2L.fst"));
  ASSERT_TRUE(r) << r.error();
  Board& a = **r;
  LayerId edge = -1;
  for (LayerId l = 0; l < LayerId(a.layers.size()); ++l)
    if (a.isEdge(l)) edge = l;
  ASSERT_GE(edge, 0);
  std::erase_if(a.graphics, [&](const Graphic& g) { return g.layer == edge; });
  Graphic rect;
  rect.kind = GraphicKind::Rect;
  rect.layer = edge;
  rect.width = mmToNm(0.1);
  rect.a = {0, -112.0 * kNmPerMm};
  rect.b = {102.0 * kNmPerMm, 0};
  a.graphics.push_back(rect);
  Graphic hole;
  hole.kind = GraphicKind::Poly;
  hole.layer = edge;
  hole.width = mmToNm(0.1);
  hole.pts = {{40e6, -40e6}, {60e6, -40e6}, {60e6, -60e6}, {40e6, -60e6}};
  hole.arcs = {0, -90, 0, 180};
  a.graphics.push_back(hole);
  io::rebuildOutline(a);
  ASSERT_EQ(a.outline.size(), 2u);
  Zone z;
  z.layer = a.topCopper();
  Graphic c;
  c.kind = GraphicKind::Circle;
  c.a = {20e6, -20e6};
  c.b = {23e6, -20e6};
  z.setShape(c);
  a.zones.push_back(z);
  auto again = io::readFst(io::writeFst(a), "rt.fst");
  ASSERT_TRUE(again) << again.error();
  const Board& b = **again;
  std::vector<const Graphic*> edges;
  for (auto& g : b.graphics)
    if (b.isEdge(g.layer)) edges.push_back(&g);
  ASSERT_EQ(edges.size(), 2u);
  EXPECT_EQ(edges[0]->kind, GraphicKind::Rect);
  EXPECT_EQ(edges[1]->kind, GraphicKind::Poly);
  ASSERT_EQ(edges[1]->pts.size(), 4u);
  ASSERT_EQ(edges[1]->arcs.size(), 4u);
  EXPECT_NEAR(edges[1]->arcs[1], -90, 1e-6);
  EXPECT_NEAR(edges[1]->arcs[3], 180, 1e-6);
  EXPECT_EQ(b.outline.size(), 2u);
  ASSERT_EQ(b.zones.back().shape.size(), 1u);
  EXPECT_EQ(b.zones.back().shape[0].kind, GraphicKind::Circle);
  EXPECT_NEAR((b.zones.back().shape[0].b - b.zones.back().shape[0].a).len(), 3e6, 10);
}

// A text of several lines as TopoR writes it (the lines parted by "\r\r\n" in the file) and one without an
// alignment (TopoR leaves out its default, the centre). The lines are laid out one character height apart, the
// block placed as TopoR places it: a top-aligned one hangs below its point by all its lines but one.
TEST(FstIO, TextsOfSeveralLines) {
  auto file = io::readFile(data("topor/Example_01/SingleLayer.fst"));
  ASSERT_TRUE(file) << file.error();
  std::string text = *file;
  size_t at = text.find("</Constructive>");
  ASSERT_NE(at, std::string::npos);
  text.insert(at, "<Texts>\r\n"
                  "<Text text=\"Плата 1:\r\r\nТолщина 1,5 мм.\r\r\nTOP\" align=\"CT\"><LayerRef name=\"TopSilk\"/>"
                  "<TextStyleRef name=\"(Default)\"/><Org x=\"10\" y=\"-20\"/></Text>\r\n"
                  "<Text text=\"2\"><LayerRef name=\"TopSilk\"/><TextStyleRef name=\"(Default)\"/>"
                  "<Org x=\"5\" y=\"5\"/></Text>\r\n</Texts>\r\n");
  auto r = io::readFst(text, "texts.fst");
  ASSERT_TRUE(r) << r.error();
  const Board& b = **r;
  auto free = [](const Board& o) { return r::count_if(o.texts, [](const Text& t) { return !t.isLabel(); }); };
  ASSERT_EQ(free(b), 2);  // and the components' labels after them
  const Text& t = b.texts[0];
  EXPECT_EQ(t.align, TextAlign::CT);
  EXPECT_EQ(b.texts[1].align, TextAlign::CM);
  const double h = mmToNm(2.54);
  TextLayout l = b.textLayout(t);
  ASSERT_EQ(l.lines.size(), 3u);
  EXPECT_EQ(l.lines[0], "Плата 1:");
  EXPECT_EQ(l.lines[1], "Толщина 1,5 мм.");
  EXPECT_EQ(l.lines[2], "TOP");
  EXPECT_EQ(l.lineHeight, h);
  EXPECT_NEAR(l.top, 2 * h, 1);         // below its point by two lines of three
  EXPECT_NEAR(l.left, -l.width / 2, 1);  // the block centred, its lines from its left edge
  EXPECT_NEAR(l.width, 0.5 * h * 15, 1);  // without the GUI's fonts: half the height a character
  auto box = b.textBox(t);
  EXPECT_NEAR(box[0].y, t.pos.y + 2 * h, 1);
  EXPECT_NEAR(box[3].y, t.pos.y + 5 * h, 1);
  TextLayout one = b.textLayout(b.texts[1]);
  EXPECT_NEAR(one.top, -h / 2, 1);  // the centre: on its point

  // Written and read again: the same lines.
  auto again = io::readFst(io::writeFst(b), "rt.fst");
  ASSERT_TRUE(again) << again.error();
  ASSERT_EQ(free(**again), 2);
  EXPECT_EQ((*again)->textLayout((*again)->texts[0]).lines, l.lines);
  EXPECT_EQ((*again)->texts[1].align, TextAlign::CM);
}

// A copper area's settings go through the file; what TopoR leaves out is at its default: a direct connection, the
// rules' clearance, islands kept.
TEST(FstIO, CopperSettings) {
  auto file = io::readFile(data("topor/Example_06/Signals.fst"));
  ASSERT_TRUE(file) << file.error();
  auto r = io::readFst(*file, "s.fst");
  ASSERT_TRUE(r) << r.error();
  ASSERT_FALSE((*r)->zones.empty());
  const Zone& read = (*r)->zones[0];
  EXPECT_EQ(read.pads.connection, PadConnection::Thermal);
  EXPECT_EQ(read.pads.spoke, mmToNm(0.381));
  EXPECT_EQ(read.pads.gap, mmToNm(1));
  EXPECT_EQ(read.pads.angle, 45);
  EXPECT_EQ(read.vias.connection, PadConnection::Solid);
  EXPECT_FALSE(read.useClearance);
  EXPECT_EQ(read.clearance, mmToNm(1));
  EXPECT_TRUE(read.removeIslands);
  EXPECT_NEAR(read.minIslandArea, 0.01e12, 1);
  EXPECT_EQ(read.priority, 50);

  std::string text = *file;
  for (const std::string_view gone : {" connectPad=\"Thermal\"", " deleteUnconnected=\"on\""})
    for (size_t at = text.find(gone); at != std::string::npos; at = text.find(gone)) text.erase(at, gone.size());
  auto bare = io::readFst(text, "s.fst");
  ASSERT_TRUE(bare) << bare.error();
  EXPECT_EQ((*bare)->zones[0].pads.connection, PadConnection::Solid);
  EXPECT_FALSE((*bare)->zones[0].removeIslands);

  Board& b = **r;
  Zone& z = b.zones[0];
  z.priority = 7;
  z.useClearance = true;
  z.clearance = mmToNm(0.3);
  z.vias = {PadConnection::Thermal, mmToNm(0.4), mmToNm(0.6), 0};
  z.pads.connection = PadConnection::Solid;
  z.removeIslands = false;
  z.minIslandArea = 0.5e12;
  auto again = io::readFst(io::writeFst(b), "rt.fst");
  ASSERT_TRUE(again) << again.error();
  const Zone& c = (*again)->zones[0];
  EXPECT_EQ(c.priority, 7);
  EXPECT_TRUE(c.useClearance);
  EXPECT_EQ(c.clearance, mmToNm(0.3));
  EXPECT_EQ(c.vias.connection, PadConnection::Thermal);
  EXPECT_EQ(c.vias.gap, mmToNm(0.4));
  EXPECT_EQ(c.vias.spoke, mmToNm(0.6));
  EXPECT_EQ(c.vias.angle, 0);
  EXPECT_EQ(c.pads.connection, PadConnection::Solid);
  EXPECT_FALSE(c.removeIslands);
  EXPECT_NEAR(c.minIslandArea, 0.5e12, 1);
}

TEST(FstIO, RoundTrip) {
  auto r = io::loadBoard(data("topor/Example_03/arz_2L.fst"));
  ASSERT_TRUE(r) << r.error();
  const Board& a = **r;
  std::string text = io::writeFst(a);
  EXPECT_EQ(text.substr(0, 3), "\xEF\xBB\xBF");
  EXPECT_NE(text.find("<Version>1.2.0</Version>\r\n"), std::string::npos);
  auto again = io::readFst(text, "rt.fst");
  ASSERT_TRUE(again) << again.error();
  const Board& c = **again;
  EXPECT_EQ(c.copperCount(), a.copperCount());
  EXPECT_EQ(c.components.size(), a.components.size());
  EXPECT_EQ(c.pads.size(), a.pads.size());
  EXPECT_EQ(c.nets.size(), a.nets.size());
  EXPECT_EQ(c.tracks.size(), a.tracks.size());
  EXPECT_EQ(c.vias.size(), a.vias.size());
  EXPECT_EQ(c.outline.size(), a.outline.size());
  EXPECT_EQ(c.netClasses[0].trackWidth, a.netClasses[0].trackWidth);
  EXPECT_EQ(c.netClasses[0].clearance, a.netClasses[0].clearance);
  EXPECT_EQ(c.netClasses[0].viaDrill, a.netClasses[0].viaDrill);
  for (size_t i = 0; i < a.components.size(); ++i) {
    const Component& ca = a.components[i];
    int ci = c.findComponent(ca.ref);
    ASSERT_GE(ci, 0) << ca.ref;
    const Component& cc = c.components[ci];
    EXPECT_EQ(cc.side, ca.side);
    EXPECT_NEAR(cc.angle, ca.angle, 1e-3);
    auto pa = padsByNumber(a, ca), pc = padsByNumber(c, cc);
    ASSERT_EQ(pa.size(), pc.size()) << ca.ref;
    for (auto& [num, pad] : pa) {
      const Pad* q = pc.at(num);
      EXPECT_NEAR(dist(pad->pos, q->pos), 0, 100) << ca.ref << "-" << num;
      EXPECT_EQ(pad->copper, q->copper) << ca.ref << "-" << num;
      EXPECT_EQ(pad->drill, q->drill) << ca.ref << "-" << num;
      EXPECT_EQ(pad->shape.kind, q->shape.kind) << ca.ref << "-" << num;
      EXPECT_EQ(pad->shape.w, q->shape.w) << ca.ref << "-" << num;
      EXPECT_EQ(pad->shape.h, q->shape.h) << ca.ref << "-" << num;
      EXPECT_NEAR(std::fmod(pad->angle - q->angle + 720.0, 360.0) < 180 ? std::fmod(pad->angle - q->angle + 720.0, 360.0)
                                                                        : 360 - std::fmod(pad->angle - q->angle + 720.0, 360.0),
                  0, 1e-3);
      std::string na = pad->net >= 0 ? a.nets[pad->net].name : "", nc = q->net >= 0 ? c.nets[q->net].name : "";
      EXPECT_EQ(na, nc) << ca.ref << "-" << num;
    }
  }
  // Routing survives: same multiset of track end points.
  auto ends = [](const Board& b) {
    std::multiset<std::tuple<Coord, Coord, Coord, Coord, int>> s;
    for (auto& t : b.tracks) {
      Point p = t.a, q = t.b;
      if (std::tie(q.x, q.y) < std::tie(p.x, p.y)) std::swap(p, q);
      s.emplace(p.x, p.y, q.x, q.y, t.layer);
    }
    return s;
  };
  EXPECT_EQ(ends(a), ends(c));
  EXPECT_EQ(Connectivity::compute(c).ratsnest.size(), 0u);
}

TEST(FstIO, RoundTripArcsAndZones) {
  for (auto* f : {"topor/Example_04/Arcs.fst", "topor/Example_06/Signals.fst"}) {
    auto r = io::loadBoard(data(f));
    ASSERT_TRUE(r) << r.error();
    auto again = io::readFst(io::writeFst(**r), "rt.fst");
    ASSERT_TRUE(again) << again.error();
    const Board& a = **r;
    const Board& c = **again;
    EXPECT_EQ(c.tracks.size(), a.tracks.size()) << f;
    EXPECT_EQ(c.zones.size(), a.zones.size()) << f;
    EXPECT_EQ(c.copperCount(), a.copperCount()) << f;
    int arcsA = 0, arcsC = 0;
    for (auto& t : a.tracks) arcsA += t.isArc();
    for (auto& t : c.tracks) arcsC += t.isArc();
    EXPECT_EQ(arcsA, arcsC) << f;
    for (size_t i = 0; i < std::min(a.tracks.size(), c.tracks.size()); ++i) {
      if (!a.tracks[i].isArc()) continue;
      // Tracks are regrouped per net/layer, so look the arc up by its end points.
      bool found = false;
      for (auto& t : c.tracks) {
        if (!t.isArc()) continue;
        bool same = (dist(t.a, a.tracks[i].a) < 100 && dist(t.b, a.tracks[i].b) < 100) ||
                    (dist(t.a, a.tracks[i].b) < 100 && dist(t.b, a.tracks[i].a) < 100);
        if (same && dist(*t.mid, *a.tracks[i].mid) < 200) { found = true; break; }
      }
      EXPECT_TRUE(found) << f << " arc " << i;
    }
  }
}

// A KiCad board written as .fst and read back keeps placement, including bottom-side parts.
TEST(FstIO, WriteKicadBoard) {
  auto r = io::loadBoard(data("astable.kicad_pcb"));
  ASSERT_TRUE(r) << r.error();
  const Board& a = **r;
  std::string text = io::writeFst(a);
  auto again = io::readFst(text, "astable.fst");
  ASSERT_TRUE(again) << again.error();
  const Board& c = **again;
  EXPECT_EQ(c.components.size(), a.components.size());
  EXPECT_EQ(c.pads.size(), a.pads.size());
  EXPECT_EQ(c.nets.size(), a.nets.size());
  EXPECT_EQ(c.tracks.size(), a.tracks.size());
  EXPECT_EQ(c.vias.size(), a.vias.size());
  EXPECT_EQ(c.outline.size(), a.outline.size());
  for (auto& ca : a.components) {
    int ci = c.findComponent(ca.ref);
    ASSERT_GE(ci, 0) << ca.ref;
    auto pa = padsByNumber(a, ca), pc = padsByNumber(c, c.components[ci]);
    ASSERT_EQ(pa.size(), pc.size()) << ca.ref;
    for (auto& [num, pad] : pa) {
      EXPECT_NEAR(dist(pad->pos, pc.at(num)->pos), 0, 100) << ca.ref << "-" << num;
      EXPECT_EQ(copperIndices(a, *pad), copperIndices(c, *pc.at(num))) << ca.ref << "-" << num;
    }
  }
  EXPECT_EQ(Connectivity::compute(c).ratsnest.size(), Connectivity::compute(a).ratsnest.size());
}

// Width/clearance rules for nets, net groups and layers become net classes and layer rules, and are
// written back through net groups.
TEST(FstIO, NetAndLayerRules) {
  auto r = io::loadBoard(data("topor/Example_02/Placement.fst"));
  ASSERT_TRUE(r) << r.error();
  Board& a = **r;
  auto width = [](const Board& b, const char* net) { return b.trackWidth(b.findNet(net), b.topCopper()); };
  EXPECT_EQ(width(a, "UN000016"), mmToNm(0.4));  // default rule
  EXPECT_EQ(width(a, "UN000087"), mmToNm(1.0));  // group WD10000
  EXPECT_EQ(width(a, "+5V"), mmToNm(1.5));       // group WD15000
  EXPECT_EQ(a.clearance(a.findNet("+5V"), a.topCopper()), mmToNm(0.3));

  // A layer rule overrides the class on its layer only.
  int g = a.findNet("G");
  LayerId top = a.topCopper(), bottom = a.bottomCopper();
  ASSERT_TRUE(a.rules);
  RuleNets gnet{RuleNets::Kind::Net, "G"};
  a.rules->widths.push_back({true, {a.layers[bottom].name}, gnet, mmToNm(0.6), mmToNm(0.6)});
  a.rules->clearances.push_back({true, {a.layers[bottom].name}, gnet, {}, mmToNm(0.5), mmToNm(0.5)});
  compileRules(a);
  EXPECT_EQ(a.trackWidth(g, top), mmToNm(1.5));
  EXPECT_EQ(a.trackWidth(g, bottom), mmToNm(0.6));
  EXPECT_EQ(a.clearance(g, bottom), mmToNm(0.5));
  EXPECT_EQ(a.maxClearance(), mmToNm(0.5));

  auto again = io::readFst(io::writeFst(a), "rules.fst");
  ASSERT_TRUE(again) << again.error();
  const Board& c = **again;
  for (const char* n : {"UN000016", "UN000087", "+5V", "G"}) EXPECT_EQ(width(c, n), width(a, n)) << n;
  int gc = c.findNet("G");
  EXPECT_EQ(c.layerRules.size(), 2u);  // width and clearance are separate TopoR rules
  EXPECT_EQ(c.trackWidth(gc, c.bottomCopper()), mmToNm(0.6));
  EXPECT_EQ(c.clearance(gc, c.bottomCopper()), mmToNm(0.5));
  EXPECT_EQ(c.clearance(gc, c.topCopper()), mmToNm(0.3));
}

// Groups of components and of layers are kept as the file has them, a group in a group too.
TEST(FstIO, CompGroupsRoundTrip) {
  auto r = io::loadBoard(data("topor/Example_02/Placement.fst"));
  ASSERT_TRUE(r) << r.error();
  Board& a = **r;
  ASSERT_TRUE(a.rules);
  ASSERT_GE(a.components.size(), 3u);
  const std::string c0 = a.components[0].ref, c1 = a.components[1].ref, c2 = a.components[2].ref;
  a.rules->compGroups = {{"Power", {c0, c1}, {"Inner"}}, {"Inner", {c2, c0}, {}}};
  auto again = io::readFst(io::writeFst(a), "groups.fst");
  ASSERT_TRUE(again) << again.error();
  const Board& c = **again;
  ASSERT_TRUE(c.rules);
  EXPECT_EQ(c.rules->compGroups, a.rules->compGroups);
  EXPECT_EQ(c.rules->compsOf("Power"), (std::vector<std::string>{c0, c1, c2}));
  EXPECT_EQ(c.rules->compGroupParent("Inner"), "Power");
  EXPECT_EQ(c.rules->compGroupParent("Power"), "");
}

TEST(FstIO, LayerGroupsRoundTrip) {
  auto r = io::loadBoard(data("topor/Example_02/Placement.fst"));
  ASSERT_TRUE(r) << r.error();
  Board& a = **r;
  ASSERT_TRUE(a.rules);
  const std::string top = a.layers[a.topCopper()].name, bottom = a.layers[a.bottomCopper()].name;
  a.rules->layerGroups = {{"Outer", {top}, {"Low"}}, {"Low", {bottom}, {}}};
  auto again = io::readFst(io::writeFst(a), "groups.fst");
  ASSERT_TRUE(again) << again.error();
  const Board& c = **again;
  ASSERT_TRUE(c.rules);
  EXPECT_EQ(c.rules->layerGroups, a.rules->layerGroups);
  EXPECT_EQ(c.rules->layersOf("Outer"), (std::vector<std::string>{top, bottom}));
}

// A rule over a layer group keeps the group: it is not spelt out as the group's layers.
TEST(FstIO, RuleKeepsItsLayerGroup) {
  auto r = io::loadBoard(data("topor/Example_02/Placement.fst"));
  ASSERT_TRUE(r) << r.error();
  Board& a = **r;
  ASSERT_TRUE(a.rules);
  const LayerId bottom = a.bottomCopper();
  a.rules->layerGroups = {{"Low", {a.layers[bottom].name}, {}}};
  RuleNets gnet{RuleNets::Kind::Net, "G"};
  a.rules->widths.push_back({true, {}, gnet, mmToNm(0.6), mmToNm(0.6), {"Low"}});
  a.rules->clearances.push_back({true, {}, gnet, {}, mmToNm(0.5), mmToNm(0.5), {"Low"}});
  compileRules(a);
  const int g = a.findNet("G");
  EXPECT_EQ(a.trackWidth(g, bottom), mmToNm(0.6));
  EXPECT_EQ(a.trackWidth(g, a.topCopper()), mmToNm(1.5));
  EXPECT_EQ(a.minTrackWidth(g, bottom), mmToNm(0.6));
  EXPECT_EQ(a.clearance(g, bottom), mmToNm(0.5));

  auto again = io::readFst(io::writeFst(a), "rules.fst");
  ASSERT_TRUE(again) << again.error();
  const Board& c = **again;
  ASSERT_TRUE(c.rules);
  ASSERT_EQ(c.rules->widths.size(), a.rules->widths.size());
  EXPECT_TRUE(c.rules->widths.back().layers.empty());
  EXPECT_EQ(c.rules->widths.back().layerGroups, (std::vector<std::string>{"Low"}));
  EXPECT_EQ(c.rules->clearances.back().layerGroups, (std::vector<std::string>{"Low"}));
  const int gc = c.findNet("G");
  EXPECT_EQ(c.trackWidth(gc, c.bottomCopper()), mmToNm(0.6));
  EXPECT_EQ(c.trackWidth(gc, c.topCopper()), mmToNm(1.5));
  EXPECT_EQ(c.clearance(gc, c.bottomCopper()), mmToNm(0.5));
}

// «Учитывать при размещении» of a layer (compsOutline) is read and written back.
TEST(FstIO, PlacementLayersRoundTrip) {
  auto r = io::loadBoard(data("topor/Example_02/Placement.fst"));
  ASSERT_TRUE(r) << r.error();
  Board& a = **r;
  std::vector<std::pair<std::string, bool>> was;
  int on = 0;
  for (Layer& l : a.layers) {
    if (l.kind == LayerKind::Copper) EXPECT_FALSE(l.placement) << l.name;
    on += l.placement;
  }
  EXPECT_GT(on, 0);  // the Assy layers of the example
  for (Layer& l : a.layers)
    if (l.kind == LayerKind::Fab || l.kind == LayerKind::Other) l.placement = !l.placement;
  for (Layer& l : a.layers) was.emplace_back(l.name, l.placement);
  auto again = io::readFst(io::writeFst(a), "layers.fst");
  ASSERT_TRUE(again) << again.error();
  for (auto& [name, flag] : was) {
    const LayerId l = (*again)->findLayer(name);
    if (l >= 0) EXPECT_EQ((*again)->layers[l].placement, flag) << name;
  }
}

// «Зазор между компонентами»: the rules are read, the later one wins, and written back as they are.
TEST(FstIO, CompClearancesRoundTrip) {
  auto r = io::loadBoard(data("topor/Example_02/Placement.fst"));
  ASSERT_TRUE(r) << r.error();
  Board& a = **r;
  ASSERT_TRUE(a.rules);
  // The file's own rule: all components, 0.25 mm.
  ASSERT_EQ(a.rules->compClearances.size(), 1u);
  EXPECT_EQ(a.rules->compClearances[0].clrn, mmToNm(0.25));
  EXPECT_EQ(a.componentClearance(0, 1), mmToNm(0.25));

  const std::string c0 = a.components[0].ref, c1 = a.components[1].ref, c2 = a.components[2].ref;
  LayerId assy = -1;
  for (size_t l = 0; l < a.layers.size(); ++l)
    if (a.layers[l].placement) assy = LayerId(l);
  ASSERT_GE(assy, 0);
  a.rules->compGroups = {{"Big", {c1, c2}, {}}};
  a.rules->layerGroups = {{"Bodies", {a.layers[assy].name}, {}}};
  a.rules->compClearances.push_back({true, {}, {}, {RuleComps::Kind::Comp, c0}, {RuleComps::Kind::Group, "Big"}, mmToNm(1.0)});
  a.rules->compClearances.push_back({true, {}, {"Bodies"}, {RuleComps::Kind::Comp, c0}, {}, mmToNm(2.0)});
  a.rules->compClearances.push_back({false, {}, {}, {}, {}, mmToNm(5.0)});
  compileRules(a);
  auto check = [&](const Board& b) {
    const int i0 = b.findComponent(c0), i1 = b.findComponent(c1), i2 = b.findComponent(c2);
    const LayerId l = b.findLayer(a.layers[assy].name);
    EXPECT_EQ(b.componentClearance(i0, i1), mmToNm(1.0));
    EXPECT_EQ(b.componentClearance(i2, i0), mmToNm(1.0));   // either way round
    EXPECT_EQ(b.componentClearance(i1, i2), mmToNm(0.25));  // the rule for all
    EXPECT_EQ(b.componentClearance(i0, i1, l), mmToNm(2.0));  // the layer's rule is the later one
    EXPECT_EQ(b.componentClearance(i1, i2, l), mmToNm(0.25));
  };
  check(a);
  auto again = io::readFst(io::writeFst(a), "rules.fst");
  ASSERT_TRUE(again) << again.error();
  ASSERT_TRUE((*again)->rules);
  EXPECT_EQ((*again)->rules->compClearances, a.rules->compClearances);
  check(**again);
}

// The delay rules: «Абсолютное значение» (DelayConstant, not in any of TopoR's examples) is written and read as
// the other two; a rule by length keeps its length whatever unit the file is in.
TEST(FstIO, DelayRulesRoundTrip) {
  auto r = io::loadBoard(data("topor/Example_06/Signals.fst"));
  ASSERT_TRUE(r) << r.error();
  Board& a = **r;
  ASSERT_EQ(a.hispeed.delays.size(), 6u);
  EXPECT_EQ(a.hispeed.delays[0].tolerance, 1);       // ps
  EXPECT_EQ(a.hispeed.delays[3].constant, -6.5);
  DelayRule c;
  c.kind = DelayRule::Kind::Constant;
  c.time = true;
  c.constant = 125.5, c.toleranceUnder = 2, c.toleranceOver = 3;
  c.objects = {{ObjectSignal::Kind::SignalGroup, "ADD_DDR"}};
  a.hispeed.delays.push_back(c);
  DelayRule d;
  d.kind = DelayRule::Kind::Relation;
  d.time = false;  // by length: nm
  d.enabled = false;
  d.constant = -double(mmToNm(1.25)), d.toleranceUnder = double(mmToNm(0.1)), d.toleranceOver = double(mmToNm(0.2));
  d.left = {{ObjectSignal::Kind::Signal, "A0"}};
  d.right = {{ObjectSignal::Kind::DiffSignal, "SDCLK_U2"}};
  a.hispeed.delays.push_back(d);
  DelayRule e;
  e.kind = DelayRule::Kind::Equal;
  e.time = false;
  e.tolerance = double(mmToNm(0.05));
  e.objects = {{ObjectSignal::Kind::SignalGroup, "CTRL_DDR"}};
  a.hispeed.delays.push_back(e);
  const std::string text = io::writeFst(a);
  EXPECT_NE(text.find("<DelayConstant enabled=\"on\" valueType=\"Time\" constant=\"125.5\" toleranceUnder=\"2\" toleranceOver=\"3\">"), std::string::npos);
  EXPECT_NE(text.find("valueType=\"Dist\" constant=\"-1.25\" toleranceUnder=\"0.1\" toleranceOver=\"0.2\""), std::string::npos);
  auto again = io::readFst(text, "delays.fst");
  ASSERT_TRUE(again) << again.error();
  const auto& now = (*again)->hispeed.delays;
  ASSERT_EQ(now.size(), a.hispeed.delays.size());
  for (size_t i = 0; i < now.size(); ++i) {
    const DelayRule &x = a.hispeed.delays[i], &y = now[i];
    EXPECT_EQ(x.kind, y.kind) << i;
    EXPECT_EQ(x.enabled, y.enabled) << i;
    EXPECT_EQ(x.time, y.time) << i;
    EXPECT_NEAR(x.constant, y.constant, 1e-6) << i;
    EXPECT_NEAR(x.tolerance, y.tolerance, 1e-6) << i;
    EXPECT_NEAR(x.toleranceUnder, y.toleranceUnder, 1e-6) << i;
    EXPECT_NEAR(x.toleranceOver, y.toleranceOver, 1e-6) << i;
    EXPECT_EQ(x.objects.size(), y.objects.size()) << i;
    EXPECT_EQ(x.left.size(), y.left.size()) << i;
    EXPECT_EQ(x.right.size(), y.right.size()) << i;
  }
  EXPECT_EQ(now[6].objects[0].name, "ADD_DDR");
  EXPECT_EQ(now[7].right[0].kind, ObjectSignal::Kind::DiffSignal);
}

// The functional equivalence of pins and gates (pinEqual, gate, gateEqual, the pin's name in the symbol) is read
// from the library onto the pads and written as read; the P-CAD master of the design gives the same.
TEST(FstIO, PinEquivalenceRoundTrip) {
  using Eq = std::tuple<std::string, int, int, int>;
  auto census = [](const Board& b) {
    std::map<std::pair<std::string, std::string>, Eq> out;
    for (const Pad& p : b.pads)
      if (p.component >= 0) out[{b.components[size_t(p.component)].ref, p.number}] = {p.symbolName(), p.pinEqual, p.gate, p.gateEqual};
    return out;
  };
  auto swappable = [](const Board& b) { return r::count_if(b.pads, [](const Pad& p) { return p.pinEqual != 0; }); };
  for (auto [file, some] : {std::pair{"topor/Example_02/Placement.fst", true}, std::pair{"topor/Example_04/Arcs.fst", true},
                            std::pair{"topor/AMK310/AMK310_MCU_V2.fst", true}, std::pair{"topor/Example_06/Signals.fst", false}}) {
    auto r = io::loadBoard(data(file));
    ASSERT_TRUE(r) << file << ": " << r.error();
    const Board& a = **r;
    EXPECT_EQ(swappable(a) > 0, some) << file;
    const std::string text = io::writeFst(a);
    auto again = io::readFst(text, "equivalence.fst");
    ASSERT_TRUE(again) << file << ": " << again.error();
    EXPECT_EQ(census(**again), census(a)) << file;
    for (size_t i = 0; i < a.pads.size(); ++i) EXPECT_EQ((*again)->pads[i].net, a.pads[i].net) << file << " pad " << i;
    // The schematic components and their packages are written the same the second time.
    auto parts = [](const std::string& t) {
      const size_t from = t.find("<Components>"), to = t.find("</Packages>");
      return from != std::string::npos && to != std::string::npos ? t.substr(from, to - from) : std::string();
    };
    EXPECT_FALSE(parts(text).empty()) << file;
    EXPECT_TRUE(parts(io::writeFst(**again)) == parts(text)) << file << ": the library differs the second time";
  }
  // 561ЛА7: four gates of two equivalent inputs and an output, the gates equivalent; the power pins of no gate.
  auto r = io::loadBoard(data("topor/Example_02/Placement.fst"));
  ASSERT_TRUE(r);
  const auto fst = census(**r);
  EXPECT_EQ(fst.at({"D3", "1"}), (Eq{"I1", 1, 1, 1}));
  EXPECT_EQ(fst.at({"D3", "2"}), (Eq{"I2", 1, 1, 1}));
  EXPECT_EQ(fst.at({"D3", "3"}), (Eq{"O", 0, 1, 1}));
  EXPECT_EQ(fst.at({"D3", "5"}), (Eq{"I1", 2, 2, 1}));
  EXPECT_EQ(fst.at({"D3", "4"}), (Eq{"O", 0, 2, 1}));
  EXPECT_EQ(fst.at({"D3", "14"}), (Eq{"14", 0, 0, 0}));
  auto master = io::loadBoard(data("topor/Example_02/Placement_master.pcb"));
  ASSERT_TRUE(master) << master.error();
  EXPECT_EQ(census(**master), fst);
}

// The settings of a design: how labels turn, which pads take a wire at their corners, which warnings are shown.
// A design that has them as a new one does is written as TopoR writes it.
TEST(FstIO, DesignSettingsRoundTrip) {
  auto r = io::loadBoard(data("topor/Example_02/Placement.fst"));
  ASSERT_TRUE(r) << r.error();
  Board& a = **r;
  // The example's: rotateWithComp on, AutoConnect, every warning on; of the autorouter's, weakCheck (kept as read).
  DesignSettings examples;
  examples.route.other = {{"weakCheck", "on"}};
  EXPECT_EQ(a.settings, examples);
  std::string text = io::writeFst(a);
  EXPECT_NE(text.find("<Labels rotateWithComp=\"on\"/>"), std::string::npos);
  EXPECT_NE(text.find("<PadConnectSettings mode=\"AutoConnect\"/>"), std::string::npos);
  EXPECT_EQ(text.find("<MessageFilter"), std::string::npos);

  DesignSettings& s = a.settings;
  s.labels = {false, true, true, false, false, true};
  s.padConnect.mode = PadConnectSettings::Mode::AllPads;
  ASSERT_FALSE(a.padstacks.empty());
  s.padConnect.padstacks = {a.padstacks[0].name};
  const Pad& pad = a.pads[size_t(a.components[0].pads[0])];
  s.padConnect.pins = {{a.components[0].ref, pad.number}};
  s.messages.mode = MessageFilter::Mode::Nothing;
  s.messages.on[2] = s.messages.on[13] = false;
  s.messages.clearanceBetweenComps = true;
  text = io::writeFst(a);
  EXPECT_NE(text.find("<Labels rotateWithComp=\"off\" useOrientRules=\"on\" topHorzRotate=\"on\" topVertRotate=\"off\" bottomHorzRotate=\"off\" bottomVertRotate=\"on\"/>"),
            std::string::npos);
  EXPECT_NE(text.find("<PadConnectSettings mode=\"AllPads\">"), std::string::npos);
  EXPECT_NE(text.find("showWarnings=\"ShowNothing\""), std::string::npos);
  EXPECT_NE(text.find("W5013=\"off\""), std::string::npos);
  auto again = io::readFst(text, "settings.fst");
  ASSERT_TRUE(again) << again.error();
  EXPECT_EQ((*again)->settings, a.settings);
  EXPECT_FALSE((*again)->settings.messages.shows(5013));
  // A filter as TopoR's examples have it (every warning named, no mode): the ticked ones are shown.
  auto amk = io::loadBoard(data("topor/AMK310/AMK310_MCU_V2.fst"));
  ASSERT_TRUE(amk) << amk.error();
  EXPECT_EQ((*amk)->settings.messages, MessageFilter{});
  EXPECT_TRUE((*amk)->settings.messages.shows(5013));
  EXPECT_TRUE(MessageFilter{}.shows(5007));  // not one that can be switched
}

// Every sample design keeps its groups, its rules of components and of delays and its settings when written
// and read again.
TEST(FstIO, EverySampleKeepsItsRulesAndSettings) {
  int files = 0, compRules = 0, delays = 0;
  for (const char* dir : {"topor", "buses"})
    for (auto& e : std::filesystem::recursive_directory_iterator(data(dir))) {
      if (e.path().extension() != ".fst") continue;
      auto r = io::loadBoard(e.path().string());
      ASSERT_TRUE(r) << e.path() << ": " << r.error();
      const Board& a = **r;
      auto again = io::readFst(io::writeFst(a), "again.fst");
      ASSERT_TRUE(again) << e.path() << ": " << again.error();
      const Board& c = **again;
      ++files;
      EXPECT_EQ(c.settings, a.settings) << e.path();
      ASSERT_EQ(bool(c.rules), bool(a.rules)) << e.path();
      if (a.rules) {
        EXPECT_EQ(c.rules->compGroups, a.rules->compGroups) << e.path();
        EXPECT_EQ(c.rules->layerGroups, a.rules->layerGroups) << e.path();
        EXPECT_EQ(c.rules->compClearances, a.rules->compClearances) << e.path();
        EXPECT_EQ(c.rules->edgeComps, a.rules->edgeComps) << e.path();
        compRules += int(a.rules->compClearances.size());
      }
      ASSERT_EQ(c.hispeed.delays.size(), a.hispeed.delays.size()) << e.path();
      for (size_t i = 0; i < a.hispeed.delays.size(); ++i) {
        EXPECT_EQ(c.hispeed.delays[i].kind, a.hispeed.delays[i].kind) << e.path();
        EXPECT_NEAR(c.hispeed.delays[i].constant, a.hispeed.delays[i].constant, 1e-6) << e.path();
        EXPECT_NEAR(c.hispeed.delays[i].tolerance, a.hispeed.delays[i].tolerance, 1e-6) << e.path();
      }
      delays += int(a.hispeed.delays.size());
      // The signals, their groups (a group in a group too) and the search's settings.
      ASSERT_EQ(c.hispeed.groups.size(), a.hispeed.groups.size()) << e.path();
      for (size_t i = 0; i < a.hispeed.groups.size(); ++i) {
        EXPECT_EQ(c.hispeed.groups[i].name, a.hispeed.groups[i].name) << e.path();
        EXPECT_EQ(c.hispeed.groups[i].members, a.hispeed.groups[i].members) << e.path();
      }
      ASSERT_EQ(c.hispeed.clusters.size(), a.hispeed.clusters.size()) << e.path();
      for (size_t i = 0; i < a.hispeed.clusters.size(); ++i) {
        EXPECT_EQ(c.hispeed.clusters[i].nets, a.hispeed.clusters[i].nets) << e.path();
        EXPECT_EQ(c.hispeed.clusters[i].pinPairs, a.hispeed.clusters[i].pinPairs) << e.path();
        EXPECT_EQ(c.hispeed.clusters[i].signalList.size(), a.hispeed.clusters[i].signalList.size()) << e.path();
      }
      EXPECT_EQ(c.hispeed.search.excludedNets, a.hispeed.search.excludedNets) << e.path();
      EXPECT_EQ(c.hispeed.search.names.size(), a.hispeed.search.names.size()) << e.path();
      for (size_t l = 0; l < a.layers.size(); ++l)
        if (LayerId m = c.findLayer(a.layers[l].name); m >= 0) EXPECT_EQ(c.layers[size_t(m)].placement, a.layers[l].placement) << e.path() << " " << a.layers[l].name;
    }
  EXPECT_GE(files, 19);
  EXPECT_GE(compRules, 19);  // TopoR writes one into every design
  EXPECT_GE(delays, 6);
}

// TopoR keeps a design's display settings in the file: they are read and written back.
TEST(FstIO, DisplayControlRoundTrip) {
  auto r = io::loadBoard(data("topor/Example_05/MinVia_standard_routing.fst"));
  ASSERT_TRUE(r) << r.error();
  const Board& a = **r;
  ASSERT_TRUE(a.display);
  const DisplayControl& d = *a.display;
  EXPECT_EQ(d.color("background", 0), 0x030b10u);
  EXPECT_EQ(d.color("netLines", 0), 0xaf7d3au);
  EXPECT_EQ(d.hilightRate, 42);
  EXPECT_TRUE(d.flag("showWires"));
  EXPECT_TRUE(d.gridDots);
  EXPECT_NEAR(d.gridX, 0.5 * kNmPerMil, 1e-6);  // 5000 database units of 0.0001 mil
  ASSERT_TRUE(d.layer("TopMask"));
  EXPECT_EQ(d.layer("TopMask")->details, 0xb15738u);
  EXPECT_FALSE(d.layer("TopMask")->visible);
  EXPECT_TRUE(d.layer("Top")->visible);
  EXPECT_EQ(d.activeLayer, "Top");

  Board b = a;
  b.display->netColors.push_back({"VCC", 0x00ff00});
  b.display->filterNetlines = true;
  b.display->netlineNets = {"GND"};
  auto again = io::readFst(io::writeFst(b), "display.fst");
  ASSERT_TRUE(again) << again.error();
  ASSERT_TRUE((*again)->display);
  const DisplayControl& e = *(*again)->display;
  EXPECT_EQ(e.colors, d.colors);
  EXPECT_EQ(e.show, d.show);
  EXPECT_NEAR(e.gridX, d.gridX, 1e-6);
  ASSERT_EQ(e.layers.size(), d.layers.size());
  for (size_t i = 0; i < e.layers.size(); ++i) {
    EXPECT_EQ(e.layers[i].layer, d.layers[i].layer);
    EXPECT_EQ(e.layers[i].details, d.layers[i].details);
    EXPECT_EQ(e.layers[i].visible, d.layers[i].visible);
  }
  ASSERT_EQ(e.netColors.size(), 1u);
  EXPECT_EQ(e.netColors[0].net, "VCC");
  EXPECT_EQ(e.netColors[0].color, 0x00ff00u);
  EXPECT_TRUE(e.filterNetlines);
  EXPECT_EQ(e.netlineNets, std::vector<std::string>{"GND"});
}

// TopoR projects: documents and autorouting variants, paths relative to the project or Wine paths.
TEST(FsProj, ReadResolveWrite) {
  std::string dir = data("topor/Example_02");
  auto text = io::readFile(dir + "/Example_02.fsproj");
  ASSERT_TRUE(text);
  auto p = io::readFsProj(*text);
  ASSERT_TRUE(p) << p.error();
  EXPECT_EQ(p->guid, "{01AA04F3-218E-498E-BA3F-985CB272D5E3}");
  ASSERT_EQ(p->documents.files.size(), 3u);
  EXPECT_EQ(p->documents.files[0].path, ".\\Placement.fsx");
  EXPECT_EQ(p->documents.files[0].opened, std::optional<bool>(false));
  EXPECT_FALSE(p->documents.files[2].opened.has_value());
  EXPECT_EQ(io::resolveProjectPath(dir, p->documents.files[2].path), dir + "/Placement_master.pcb");
  // Junk written by TopoR, Wine drive Z:.
  EXPECT_EQ(io::resolveProjectPath("/a/b", ".\\/\\/\\/\\x.fsx"), "/a/b/x.fsx");
  EXPECT_EQ(io::resolveProjectPath("/a/b", "Z:\\home\\u\\y.fst"), "/home/u/y.fst");
  EXPECT_EQ(io::projectEntry("/a/b", "/a/b/sub/z.fst"), ".\\sub\\z.fst");
  EXPECT_EQ(io::projectEntry("/a/b", "/c/z.fst"), "Z:\\c\\z.fst");

  // Written back: same entries, folders and unknown sections kept.
  p->autorouting.files.push_back({".\\Placement_var1.fst", std::nullopt, "2026-10-23 12:00:00"});
  io::FsProjFolder folder{"Мои варианты"};
  folder.files.push_back({".\\v2.fst", false, ""});
  p->documents.folders.push_back(folder);
  xml::Element imp;
  imp.name = "Import";
  imp.kids.push_back({"PCAD", {}, {}, {}});
  p->extra.push_back(imp);
  auto again = io::readFsProj(io::writeFsProj(*p));
  ASSERT_TRUE(again) << again.error();
  EXPECT_EQ(again->guid, p->guid);
  ASSERT_EQ(again->documents.files.size(), 3u);
  EXPECT_EQ(again->documents.files[1].path, p->documents.files[1].path);
  EXPECT_EQ(again->documents.files[1].dateChange, p->documents.files[1].dateChange);
  ASSERT_EQ(again->documents.folders.size(), 1u);
  EXPECT_EQ(again->documents.folders[0].name, "Мои варианты");
  ASSERT_EQ(again->autorouting.files.size(), 1u);
  ASSERT_EQ(again->extra.size(), 1u);
  EXPECT_EQ(again->extra[0].name, "Import");
}

// Keepouts (Placement, Arcs), texts with their styles (MinVia) and copper cutouts survive a round trip.
// The high-speed rules (impedances, signal clusters, differential signals, groups, delay rules, the search
// settings), the serpents and the zipped sections of the differential pairs are read as the file has them and
// written back: Signals.fst (Example_06) has a pair SDCLK_U2 of Rule0 (0.15 wide, 0.25 apart) zipped on Int 1
// with a serpent inside, three signal groups with delay rules, 61 serpents.
TEST(FstIO, HiSpeedRoundTrip) {
  auto r = io::loadBoard(data("topor/Example_06/Signals.fst"));
  ASSERT_TRUE(r) << r.error();
  auto check = [](const Board& b, const char* how) {
    const HiSpeed& h = b.hispeed;
    ASSERT_EQ(h.impedances.size(), 3u) << how;
    const Impedance* rule0 = h.impedance("Rule0");
    ASSERT_TRUE(rule0) << how;
    EXPECT_TRUE(rule0->diff);
    EXPECT_EQ(rule0->z0, 90);
    ASSERT_TRUE(rule0->on("Int 1"));
    EXPECT_EQ(rule0->on("Int 1")->width, mmToNm(0.15));
    EXPECT_EQ(rule0->on("Int 1")->gap, mmToNm(0.25));
    EXPECT_FALSE(h.impedance("Z0_50")->diff);
    EXPECT_EQ(h.clusters.size(), 41u) << how;
    ASSERT_EQ(h.diffSignals.size(), 1u) << how;
    EXPECT_EQ(h.diffSignals[0].name, "SDCLK_U2");
    EXPECT_EQ(h.diffSignals[0].mismatch, mmToNm(0.01));
    EXPECT_EQ(h.diffSignals[0].impedance, "Rule0");
    EXPECT_EQ(h.diffSignals[0].signalA, "SDCLK_B");
    EXPECT_EQ(h.diffSignals[0].signalB, "SDCLK");
    EXPECT_EQ(h.groups.size(), 3u) << how;
    int equal = 0, relation = 0;
    for (const DelayRule& d : h.delays) {
      equal += d.kind == DelayRule::Kind::Equal;
      relation += d.kind == DelayRule::Kind::Relation;
      EXPECT_TRUE(d.time) << how;
    }
    EXPECT_EQ(equal, 3) << how;
    EXPECT_EQ(relation, 3) << how;
    EXPECT_TRUE(h.search.present) << how;
    EXPECT_EQ(b.serpents.size(), 61u) << how;
    ASSERT_EQ(b.zips.size(), 1u) << how;
    const ZippedWire& z = b.zips[0];
    EXPECT_EQ(b.layers[z.layer].name, "Int 1");
    EXPECT_EQ(z.pair, 0);
    EXPECT_EQ(b.nets[z.netP].name, "SDCLK_B");
    EXPECT_EQ(b.nets[z.netN].name, "SDCLK");
    EXPECT_NE(z.pSide, 0);
    ASSERT_EQ(z.axis.size(), 5u) << how;
    EXPECT_EQ(z.axis[2].serp, 0) << "the serpent inside the pair";
    EXPECT_EQ(z.condWidth, mmToNm(0.15));
    EXPECT_EQ(z.gap, mmToNm(0.25));
    EXPECT_EQ(z.width(), mmToNm(0.55));
    int conductors = 0, serpTracks = 0;
    std::set<int> nets;
    double nearest = 1e18;
    for (const Track& t : b.tracks) {
      serpTracks += t.serp >= 0;
      if (t.zip != 0) continue;
      ++conductors;
      nets.insert(t.net);
      EXPECT_EQ(t.width, mmToNm(0.15));
      nearest = std::min(nearest, (t.a.v() - z.axis.front().a.v()).len());
    }
    EXPECT_GT(conductors, 2) << how;
    EXPECT_EQ(nets.size(), 2u) << how;
    EXPECT_NEAR(nearest, z.offset(), 2000) << how << ": the conductor at the offset off the axis";
    EXPECT_GT(serpTracks, 1000) << how;
    for (const Track& t : b.tracks)
      if (t.serp >= 0) {
        EXPECT_TRUE(t.locked) << how << ": a serpent is kept as drawn";
        break;
      }
  };
  check(**r, "read");
  std::string text = io::writeFst(**r);
  auto count = [&](const char* needle) {
    size_t n = 0;
    for (size_t p = text.find(needle); p != std::string::npos; p = text.find(needle, p + 1)) ++n;
    return n;
  };
  EXPECT_EQ(count("<ZippedWire id=\"zwire_0\""), 1u);
  EXPECT_EQ(count("zipwireRef=\"zwire_0\""), 2u);
  EXPECT_EQ(count("<Serpent "), 61u);
  EXPECT_EQ(count("serpRef="), 1989u);
  auto again = io::readFst(text, "rt.fst");
  ASSERT_TRUE(again) << again.error();
  check(**again, "written and read again");
}

// AMK310_MCU_V2 (TopoR 7.0): two pairs, USB and i2c, of ZDiff_100 (0.3 wide, 0.3 apart), three zipped sections,
// zwire_2 fixed with its conductors.
TEST(FstIO, AMK310PairsRoundTrip) {
  auto r = io::loadBoard(data("topor/AMK310/AMK310_MCU_V2.fst"));
  ASSERT_TRUE(r) << r.error();
  auto check = [](const Board& b, const char* how) {
    ASSERT_EQ(b.hispeed.diffSignals.size(), 2u) << how;
    EXPECT_EQ(b.hispeed.diffSignals[0].name, "USB");
    EXPECT_EQ(b.hispeed.diffSignals[1].name, "i2c");
    ASSERT_EQ(b.zips.size(), 3u) << how;
    EXPECT_FALSE(b.zips[0].fixed);
    EXPECT_TRUE(b.zips[2].fixed) << how;
    EXPECT_EQ(b.zips[2].pair, 0);
    EXPECT_EQ(b.nets[b.zips[2].netP].name, "USBDM");
    EXPECT_EQ(b.nets[b.zips[2].netN].name, "USBDP");
    for (const ZippedWire& z : b.zips) {
      EXPECT_EQ(z.condWidth, mmToNm(0.3)) << how;
      EXPECT_EQ(z.gap, mmToNm(0.3)) << how;
      EXPECT_NE(z.pSide, 0) << how;
    }
    for (const Track& t : b.tracks)
      if (t.zip == 2) EXPECT_TRUE(t.locked) << how << ": the conductors of a fixed section";
    // Every conductor's ends lie at the offset off the axis.
    for (const Track& t : b.tracks) {
      if (t.zip < 0) continue;
      const ZippedWire& z = b.zips[size_t(t.zip)];
      for (Vec2 p : {t.a.v(), t.b.v()}) {
        double d = 1e18;
        for (const Track& a : z.axis) {
          const Polyline path = a.path();
          for (size_t i = 0; i + 1 < path.size(); ++i) d = std::min(d, distPointSegment(p, path[i], path[i + 1]));
        }
        EXPECT_NEAR(d, z.offset(), 5000) << how;
      }
    }
  };
  check(**r, "read");
  auto again = io::readFst(io::writeFst(**r), "rt.fst");
  ASSERT_TRUE(again) << again.error();
  check(**again, "written and read again");
}

// The wires are written as TopoR writes them: a Wire of one Subwire each, ended on vias, at pads' centres and at
// branch points (core/Runs.h). AMK310: about as many as TopoR's file has (830; ours splits where the widths of a
// TopoR wire differ), and read again the same copper: as many tracks, the same length.
TEST(FstIO, WiresAsTopoRWritesThem) {
  auto r = io::loadBoard(data("topor/AMK310/AMK310_MCU_V2.fst"));
  ASSERT_TRUE(r) << r.error();
  const std::string text = io::writeFst(**r);
  int wires = 0, subwires = 0;
  for (size_t at = text.find("<Wire>"); at != std::string::npos; at = text.find("<Wire>", at + 1)) ++wires;
  for (size_t at = text.find("<Subwire"); at != std::string::npos; at = text.find("<Subwire", at + 1)) ++subwires;
  EXPECT_EQ(wires, subwires) << "a Wire of one Subwire";
  EXPECT_GT(wires, 800);
  EXPECT_LT(wires, 900);
  auto again = io::readFst(text, "rt.fst");
  ASSERT_TRUE(again) << again.error();
  EXPECT_EQ((*again)->tracks.size(), (*r)->tracks.size());
  EXPECT_NEAR((*again)->tracksLength(), (*r)->tracksLength(), 1000.0);
}

// The routing report lists the differential pairs: the lengths of the two nets, their difference, the allowed
// one (AMK310: USB 2.144 mm apart against 0.2 allowed; TopoR measures 1.981 by the signal's path, from its
// source to its receiver, where this sums the net's tracks).
TEST(FstIO, ReportListsThePairs) {
  auto r = io::loadBoard(data("topor/Example_06/Signals.fst"));
  ASSERT_TRUE(r) << r.error();
  const std::string rep = io::routingReport(**r);
  const size_t at = rep.find("SDCLK_U2");
  ASSERT_NE(at, std::string::npos);
  const std::string line = rep.substr(at, rep.find('\n', at) - at);
  EXPECT_NE(line.find("SDCLK_B"), std::string::npos);
  EXPECT_EQ(line.find("exceeds"), std::string::npos) << line;
  auto a = io::loadBoard(data("topor/AMK310/AMK310_MCU_V2.fst"));
  ASSERT_TRUE(a) << a.error();
  const std::string rep2 = io::routingReport(**a);
  const size_t usb = rep2.find("\nUSB ");
  ASSERT_NE(usb, std::string::npos);
  EXPECT_NE(rep2.substr(usb, rep2.find('\n', usb + 1) - usb).find("exceeds"), std::string::npos);
}

// A rule naming a signal object keeps it (it used to come back as an empty NetRef).
TEST(FstIO, SignalRulesRoundTrip) {
  auto r = io::loadBoard(data("topor/AMK310/AMK310_MCU_V2.fst"));
  ASSERT_TRUE(r) << r.error();
  Board& b = **r;
  ClearanceRule cr;
  cr.a = {RuleNets::Kind::DiffSignal, "USB"};
  cr.b = {RuleNets::Kind::All, ""};
  cr.min = mmToNm(0.25);
  cr.nom = mmToNm(0.25);
  b.rules->clearances.push_back(cr);
  std::string text = io::writeFst(b);
  EXPECT_NE(text.find("<DiffSignalRef name=\"USB\"/>"), std::string::npos);
  auto again = io::readFst(text, "rt.fst");
  ASSERT_TRUE(again) << again.error();
  bool found = false;
  for (const ClearanceRule& c : (*again)->rules->clearances) found |= c.a.kind == RuleNets::Kind::DiffSignal && c.a.name == "USB";
  EXPECT_TRUE(found);
  EXPECT_EQ((*again)->hispeed.netsOf({ObjectSignal::Kind::DiffSignal, "USB"}).size(), 2u);
}

TEST(FstIO, KeepoutsTextsCutouts) {
  auto p = io::loadBoard(data("topor/Example_02/Placement.fst"));
  ASSERT_TRUE(p) << p.error();
  ASSERT_EQ((*p)->keepouts.size(), 4u);
  const Keepout& k = (*p)->keepouts[0];
  EXPECT_EQ(k.role, Keepout::Role::Route);
  EXPECT_TRUE(k.wires && k.vias);
  EXPECT_EQ(k.layers, LayerMask(1) << (*p)->findLayer("Top"));
  ASSERT_EQ(k.shape.size(), 1u);
  EXPECT_EQ(k.shape[0].kind, GraphicKind::Line);

  auto m = io::loadBoard(data("topor/Example_05/MinVia.fst"));
  ASSERT_TRUE(m) << m.error();
  Board& b = **m;
  EXPECT_EQ(r::count_if(b.texts, [](const Text& t) { return !t.isLabel(); }), 34);
  EXPECT_EQ(r::count_if(b.texts, &Text::isLabel), 36);  // the designators of the components
  EXPECT_GT(b.textStyles.size(), 1u);
  ASSERT_FALSE(b.zones.empty() && b.copperCount() == 0);
  // A cutout of a copper area of our own: a keepout of the pours on its layer, written as the area's Voids.
  Zone z;
  z.layer = b.topCopper();
  z.outline = {{0, 0}, {10e6, 0}, {10e6, 10e6}, {0, 10e6}};
  z.lineWidth = mmToNm(0.3);
  b.zones.push_back(z);
  Keepout cut;
  cut.wires = cut.vias = false;
  cut.pour = true;
  cut.layers = LayerMask(1) << z.layer;
  Graphic disc;
  disc.kind = GraphicKind::Circle;
  disc.a = {3e6, 3e6};
  disc.b = {4e6, 3e6};
  disc.filled = true;
  cut.shape.push_back(disc);
  b.keepouts.push_back(cut);
  const size_t pourKeepouts = size_t(r::count_if(b.keepouts, &Keepout::pour));
  // A stripe of copper: a line and an arc, as drawn.
  Zone s;
  s.layer = z.layer;
  s.lineWidth = mmToNm(0.5);
  Graphic l1, a1;
  l1.kind = GraphicKind::Line;
  l1.a = {20e6, 0};
  l1.b = {25e6, 0};
  a1.kind = GraphicKind::Arc;
  a1.a = {25e6, 0};
  a1.m = {28e6, -3e6};
  a1.b = {31e6, 0};
  s.setShape({l1, a1});
  refreshSolidZone(s);
  b.zones.push_back(s);
  auto again = io::readFst(io::writeFst(b), "rt.fst");
  ASSERT_TRUE(again) << again.error();
  const Board& c = **again;
  ASSERT_EQ(c.texts.size(), b.texts.size());
  for (size_t i = 0; i < b.texts.size(); ++i) {
    EXPECT_EQ(c.texts[i].text, b.texts[i].text);
    EXPECT_EQ(c.layers[c.texts[i].layer].name, b.layers[b.texts[i].layer].name);
    EXPECT_EQ(c.styleOf(c.texts[i]).name, b.styleOf(b.texts[i]).name);
    EXPECT_NEAR(c.texts[i].pos.x, b.texts[i].pos.x, 100);
    EXPECT_NEAR(c.texts[i].pos.y, b.texts[i].pos.y, 100);
    EXPECT_NEAR(c.texts[i].angle, b.texts[i].angle, 1e-6);
    EXPECT_EQ(c.texts[i].mirror, b.texts[i].mirror);
    EXPECT_EQ(c.texts[i].align, b.texts[i].align);
    EXPECT_EQ(c.texts[i].component, b.texts[i].component);
    EXPECT_EQ(c.texts[i].attr, b.texts[i].attr);
  }
  ASSERT_GE(c.zones.size(), 2u);
  EXPECT_EQ(size_t(r::count_if(c.keepouts, &Keepout::pour)), pourKeepouts);
  const Keepout& back = *r::find_if(c.keepouts, &Keepout::pour);
  ASSERT_EQ(back.shape.size(), 1u);
  EXPECT_EQ(back.shape[0].kind, GraphicKind::Circle) << "as drawn";
  const Zone& area = c.zones[c.zones.size() - 2];
  EXPECT_EQ(area.lineWidth, mmToNm(0.3));
  const Zone& stripe = c.zones.back();
  ASSERT_TRUE(stripe.open());
  ASSERT_EQ(stripe.shape.size(), 2u);
  EXPECT_EQ(stripe.shape[1].kind, GraphicKind::Arc);
  EXPECT_NEAR((stripe.shape[1].m - a1.m).len(), 0, 1000);
  EXPECT_EQ(stripe.lineWidth, mmToNm(0.5));
  EXPECT_FALSE(stripe.filled.empty());

  auto a = io::loadBoard(data("topor/Example_04/Arcs.fst"));
  ASSERT_TRUE(a) << a.error();
  ASSERT_EQ((*a)->keepouts.size(), 1u);
  EXPECT_EQ((*a)->keepouts[0].layers, 0u);  // all layers
  auto ar = io::readFst(io::writeFst(**a), "rt.fst");
  ASSERT_TRUE(ar) << ar.error();
  ASSERT_EQ((*ar)->keepouts.size(), 1u);
  EXPECT_EQ((*ar)->keepouts[0].shape.size(), (*a)->keepouts[0].shape.size());
}

// Keepouts go to KiCad as rule areas and come back.
TEST(FstIO, KeepoutsToKicad) {
  auto a = io::loadBoard(data("topor/Example_04/Arcs.fst"));
  ASSERT_TRUE(a) << a.error();
  Board& b = **a;
  Keepout k;
  k.vias = false;
  k.layers = LayerMask(1) << b.topCopper();
  Graphic g;
  g.kind = GraphicKind::Poly;
  g.filled = true;
  g.pts = {{0, 0}, {5e6, 0}, {5e6, 5e6}, {0, 5e6}};
  k.shape.push_back(g);
  b.keepouts.push_back(k);
  std::string out = ::testing::TempDir() + "xr_keepouts.kicad_pcb";
  ASSERT_TRUE(io::saveBoard(b, out));
  auto r = io::loadBoard(out);
  ASSERT_TRUE(r) << r.error();
  ASSERT_EQ((*r)->keepouts.size(), 1u);  // the line keepout of Arcs has no KiCad form
  EXPECT_TRUE((*r)->keepouts[0].wires);
  EXPECT_FALSE((*r)->keepouts[0].vias);
  EXPECT_EQ((*r)->keepouts[0].layers, LayerMask(1) << (*r)->topCopper());
  EXPECT_EQ((*r)->zones.size(), b.zones.size());
}

// The nets' properties of TopoR's file: the flexible fixation and «Трассировать» are read, written for every
// net and read back.
TEST(FstIO, NetPropertiesRoundTrip) {
  auto r = io::loadBoard(data("topor/Example_04/Arcs_standard_routing.fst"));
  ASSERT_TRUE(r) << r.error();
  Board& a = **r;
  ASSERT_GE(a.nets.size(), 3u);
  for (const Net& n : a.nets) {
    EXPECT_FALSE(n.flexFixed) << n.name;  // the file has flexfix="off" route="on" for every net
    EXPECT_TRUE(n.route) << n.name;
  }
  a.nets[1].flexFixed = true;
  a.nets[1].route = false;
  a.nets[2].route = false;
  std::string text = io::writeFst(a);
  EXPECT_NE(text.find("<NetProperty flexfix=\"on\" route=\"off\">"), std::string::npos);
  auto again = io::readFst(text, "np.fst");
  ASSERT_TRUE(again) << again.error();
  const Board& c = **again;
  ASSERT_EQ(c.nets.size(), a.nets.size());
  for (size_t i = 0; i < a.nets.size(); ++i) {
    const int j = c.findNet(a.nets[i].name);
    ASSERT_GE(j, 0) << a.nets[i].name;
    EXPECT_EQ(c.nets[size_t(j)].flexFixed, a.nets[i].flexFixed) << a.nets[i].name;
    EXPECT_EQ(c.nets[size_t(j)].route, a.nets[i].route) << a.nets[i].name;
  }
}

// A group of nets in a group of nets is kept so, and a rule over the outer one holds for the inner one's nets.
TEST(FstIO, NestedNetGroupsRoundTrip) {
  auto r = io::loadBoard(data("topor/Example_02/Placement.fst"));
  ASSERT_TRUE(r) << r.error();
  Board& a = **r;
  ASSERT_TRUE(a.rules);
  a.rules->netGroups.push_back({"Inner", {"G"}, {}});
  a.rules->netGroups.push_back({"Outer", {"UN000016"}, {"Inner"}});
  EXPECT_EQ(a.rules->netsOf("Outer"), (std::vector<std::string>{"UN000016", "G"}));
  EXPECT_EQ(a.rules->netGroupParent("Inner"), "Outer");
  a.rules->widths.push_back({true, {}, {RuleNets::Kind::Group, "Outer"}, mmToNm(0.7), mmToNm(0.7)});
  compileRules(a);
  EXPECT_EQ(a.trackWidth(a.findNet("G"), a.topCopper()), mmToNm(0.7));
  auto again = io::readFst(io::writeFst(a), "groups.fst");
  ASSERT_TRUE(again) << again.error();
  const Board& c = **again;
  EXPECT_EQ(c.rules->netGroups, a.rules->netGroups);
  EXPECT_EQ(c.trackWidth(c.findNet("G"), c.topCopper()), mmToNm(0.7));
}

// Groups of signals in groups, and the search's settings as the page edits them, are written and read.
TEST(FstIO, SignalGroupsAndSearchRoundTrip) {
  auto r = io::loadBoard(data("topor/Example_06/Signals.fst"));
  ASSERT_TRUE(r) << r.error();
  Board& a = **r;
  a.hispeed.groups.push_back({"ALL_DDR", {{ObjectSignal::Kind::SignalGroup, "ADD_DDR"}, {ObjectSignal::Kind::DiffSignal, "SDCLK_U2"}}});
  a.hispeed.search.maxNetsInCluster = 7;
  a.hispeed.search.createPinPairs = false;
  a.hispeed.search.names = {{false, "_P", "_N"}};
  a.hispeed.search.excludedNets = {"GND", "1V8"};
  auto again = io::readFst(io::writeFst(a), "signals.fst");
  ASSERT_TRUE(again) << again.error();
  const HiSpeed& h = (*again)->hispeed;
  EXPECT_EQ(h.groups.back().members, a.hispeed.groups.back().members);
  EXPECT_EQ(h.search.maxNetsInCluster, 7);
  EXPECT_FALSE(h.search.createPinPairs);
  ASSERT_EQ(h.search.names.size(), 1u);
  EXPECT_FALSE(h.search.names[0].enabled);
  EXPECT_EQ(h.search.names[0].pos, "_P");
  EXPECT_EQ(h.search.excludedNets, (std::vector<std::string>{"GND", "1V8"}));
}

// A PinRef names the pad, not the pin of the schematic component: they part in MinVia.fst, whose nets are the master's.
TEST(FstIO, PinRefsNameThePads) {
  auto nets = [](const Board& b) {
    std::map<std::tuple<std::string, long, long>, std::string> m;
    for (const Pad& p : b.pads)
      if (p.component >= 0) {
        const Vec2 at = p.localPos.v();
        m[{b.components[size_t(p.component)].ref, std::lround(at.x / 20000), std::lround(at.y / 20000)}] = p.net >= 0 ? b.nets[size_t(p.net)].name : "";
      }
    return m;
  };
  auto fst = io::loadBoard(data("topor/Example_05/MinVia.fst")), master = io::loadBoard(data("topor/Example_05/MinVia_master.PCB"));
  ASSERT_TRUE(fst && master);
  const auto is = nets(**fst), was = nets(**master);
  int common = 0;
  for (auto& [pad, net] : was)
    if (auto it = is.find(pad); it != is.end()) {
      ++common;
      EXPECT_EQ(it->second, net) << std::get<0>(pad);
    }
  EXPECT_GT(common, 400);
  EXPECT_FALSE(r::all_of((*fst)->pads, [](const Pad& p) { return p.designator() == p.number; })) << "the pins have names of their own";
  // Written, every reference is to a pad by its name or its place, and the nets are the same.
  const std::string text = io::writeFst(**fst);
  auto again = io::readFst(text, "rt.fst");
  ASSERT_TRUE(again) << again.error();
  EXPECT_TRUE(nets(**again) == is);
  auto doc = xml::parse(text);
  ASSERT_TRUE(doc);
  std::set<std::pair<std::string, std::string>> pads;
  for (const Component& c : (*fst)->components)
    for (int p : c.pads) pads.emplace(c.ref, (*fst)->pads[size_t(p)].number);
  int refs = 0;
  for (auto* n : doc->find("NetList")->findAll("Net"))
    for (auto* ref : n->findAll("PinRef")) {
      ++refs;
      EXPECT_TRUE(pads.contains({std::string(ref->attr("compName")), std::string(ref->attr("pinName"))}));
    }
  EXPECT_GT(refs, 50);
}

// What TopoR's importer stops at (tried on TopoR 7.0): a contour among a footprint's drawings, an area of copper or an
// island without its Voids, an open area. A drawing on copper it takes for the board's outline. All of it comes back.
TEST(FstIO, WrittenAsTopoRsImporterTakesIt) {
  auto t = io::loadBoard(data("tt.kicad_pcb"));
  ASSERT_TRUE(t) << t.error();
  Board& b = **t;
  const LayerId top = b.topCopper();
  auto figure = [&](GraphicKind kind, LayerId l, Vec2 from, Vec2 to, bool filled) {
    Graphic g;
    g.kind = kind, g.layer = l, g.a = from, g.b = to, g.filled = filled, g.width = 200000;
    return g;
  };
  auto poly = [&](LayerId l, std::vector<Vec2> pts, std::vector<double> arcs, bool filled) {
    Graphic g = figure(GraphicKind::Poly, l, {}, {}, filled);
    g.pts = std::move(pts), g.arcs = std::move(arcs);
    return g;
  };
  const std::vector<Vec2> corner{{150e6, 110e6}, {156e6, 110e6}, {156e6, 114e6}};
  const size_t drawn = b.graphics.size();
  b.graphics.push_back(figure(GraphicKind::Line, top, {150e6, 105e6}, {160e6, 105e6}, false));
  b.graphics.push_back(figure(GraphicKind::Circle, top, {165e6, 108e6}, {167e6, 108e6}, false));
  b.graphics.push_back(figure(GraphicKind::Rect, top, {176e6, 106e6}, {180e6, 110e6}, true));
  b.graphics.push_back(poly(top, corner, {0, 60, 0}, false));
  const std::vector<Graphic> onCopper(b.graphics.begin() + long(drawn), b.graphics.end());
  const auto silk = LayerId(r::find_if(b.layers, [](const Layer& l) { return l.kind == LayerKind::Silk; }) - b.layers.begin());
  Component& c = b.components[0];
  for (bool filled : {false, true})
    for (const std::vector<double>& arcs : {std::vector<double>{}, std::vector<double>{0, 60, 0}}) c.graphics.push_back(poly(silk, corner, arcs, filled));
  Zone s;
  s.layer = top;
  s.lineWidth = mmToNm(0.8);
  s.setShape(std::vector<Graphic>{figure(GraphicKind::Line, top, {182e6, 106e6}, {188e6, 106e6}, false)});
  refreshSolidZone(s);
  b.zones.push_back(s);
  syncPadsFromStacks(b);

  const std::string text = io::writeFst(b);
  auto doc = xml::parse(text);
  ASSERT_TRUE(doc);
  std::function<void(const xml::Element&, const xml::Element*)> look = [&](const xml::Element& e, const xml::Element* parent) {
    if (e.is("Copper") || e.is("Island")) EXPECT_TRUE(e.find("Voids")) << e.name;
    if (parent && parent->is("Copper") && e.is("Shape")) EXPECT_FALSE(e.find("Polyline"));
    if (parent && parent->is("Details")) EXPECT_FALSE(e.find("Contour") || e.find("Polyline") || e.find("FilledContour"));
    if (parent && parent->is("MechLayerObjects")) EXPECT_NE(e.find("LayerRef")->attr("name"), b.layers[size_t(top)].name);
    if (e.is("Padstack")) EXPECT_NE(e.attr("type"), "MountHole");
    for (auto& k : e.kids) look(k, &e);
  };
  look(*doc, nullptr);
  EXPECT_TRUE(text.contains("type=\"MountingHole\""));

  auto again = io::readFst(text, "rt.fst");
  ASSERT_TRUE(again) << again.error();
  const Board& a = **again;
  std::vector<Graphic> back;
  r::copy_if(a.graphics, std::back_inserter(back), [&](const Graphic& g) { return a.layers[size_t(g.layer)].kind == LayerKind::Copper; });
  ASSERT_EQ(back.size(), onCopper.size());
  for (size_t i = 0; i < back.size(); ++i) {
    EXPECT_EQ(back[i].kind, onCopper[i].kind);
    EXPECT_EQ(back[i].filled, onCopper[i].filled);
    EXPECT_EQ(back[i].width, onCopper[i].width);
    EXPECT_EQ(back[i].hasArcs(), onCopper[i].hasArcs());
  }
  ASSERT_EQ(a.zones.size(), b.zones.size());
  EXPECT_TRUE(a.zones.back().open());
  EXPECT_EQ(a.zones.back().lineWidth, s.lineWidth);
  // The pour with its holes.
  auto copper = [](const Zone& z) {
    double area = 0;
    size_t holes = 0;
    for (const Island& i : zoneIslands(z)) {
      area += std::abs(polygonArea(i.outer)), holes += i.holes.size();
      for (auto& h : i.holes) area -= std::abs(polygonArea(h));
    }
    return std::pair(area / 1e12, holes);
  };
  const auto [area, holes] = copper(b.zones[0]);
  EXPECT_GT(holes, 10u);
  EXPECT_NEAR(copper(a.zones[0]).first, area, 0.05);
  EXPECT_EQ(copper(a.zones[0]).second, holes);
  // The bend of the component's contour, the way it was drawn.
  const auto arcs = r::count_if(a.components[0].graphics, [](const Graphic& g) { return g.kind == GraphicKind::Arc && std::abs(g.m.x - 155.46e6) < 0.02e6; });
  EXPECT_EQ(arcs, 1);
}
