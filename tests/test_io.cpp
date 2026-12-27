#include <gtest/gtest.h>
#include <map>
#include <fstream>

#include <algorithm>
#include <filesystem>
#include <unistd.h>

#include "core/Connectivity.h"
#include "core/Files.h"
#include "core/ZoneFill.h"
#include "core/Swap.h"
#include "core/Edit.h"
#include "core/Rules.h"
#include "io/BoardIO.h"
#include "io/sexpr/SExpr.h"

using namespace xr;

static std::string data(const char* name) { return std::string(XR_TEST_DATA) + "/" + name; }

TEST(SExpr, ParseAndWrite) {
  auto root = sexpr::parse("(a 1 \"two words\" (b 2.5) (c))");
  ASSERT_EQ(root.kids.size(), 1u);
  const auto& a = root.kids[0];
  EXPECT_TRUE(a.is("a"));
  EXPECT_EQ(a.arg(0), "1");
  EXPECT_EQ(a.arg(1), "two words");
  EXPECT_DOUBLE_EQ(a.find("b")->num(0), 2.5);
  std::string w = sexpr::write(a);
  EXPECT_NE(w.find("\"two words\""), std::string::npos);
  sexpr::ParseOptions o;
  o.dsnQuoting = true;
  auto d = sexpr::parse("(pcb x (parser (string_quote ')) (net 'a b'))", o);
  EXPECT_EQ(d.kids[0].find("net")->arg(0), "a b");
}

TEST(KicadIO, ReadBoards) {
  auto b = io::loadBoard(data("astable.kicad_pcb"));
  ASSERT_TRUE(b) << b.error();
  EXPECT_EQ((*b)->components.size(), 11u);
  EXPECT_EQ((*b)->pads.size(), 24u);
  EXPECT_EQ((*b)->copperCount(), 2);
  EXPECT_EQ((*b)->outline.size(), 1u);
  auto c = Connectivity::compute(**b);
  EXPECT_EQ(c.ratsnest.size(), 0u);  // fully routed board

  auto tt = io::loadBoard(data("tt.kicad_pcb"));  // KiCad 11 (transform) format
  ASSERT_TRUE(tt);
  EXPECT_EQ((*tt)->components.size(), 35u);
  EXPECT_EQ(Connectivity::compute(**tt).ratsnest.size(), 0u);
}

TEST(KicadIO, RoundTripPreservesCounts) {
  auto b = io::loadBoard(data("astable.kicad_pcb"));
  ASSERT_TRUE(b);
  std::string text = io::writeKicad(**b);
  auto again = io::readKicad(text, "x.kicad_pcb");
  ASSERT_TRUE(again);
  EXPECT_EQ((*again)->components.size(), (*b)->components.size());
  EXPECT_EQ((*again)->pads.size(), (*b)->pads.size());
  EXPECT_EQ((*again)->tracks.size(), (*b)->tracks.size());
  EXPECT_EQ((*again)->nets.size(), (*b)->nets.size());
  EXPECT_EQ((*again)->pads[3].pos, (*b)->pads[3].pos);
}

// Files named in UTF-8 (Cyrillic) are read and written; a file replaced whole keeps what it had when the writing
// fails; a reader's exception is said as an error, not thrown.
TEST(Files, Utf8NamesWholeWritesAndReaderErrors) {
  const std::filesystem::path dir = std::filesystem::temp_directory_path() / ("xr_files_" + std::to_string(::getpid()));
  std::filesystem::create_directories(dir);
  const std::string file = utf8Path(dir) + "/Плата_проба.fst";
  ASSERT_TRUE(writeWhole(file, "первая"));
  EXPECT_TRUE(std::filesystem::exists(fsPath(file)));
  EXPECT_EQ(*readWhole(file), "первая");
  ASSERT_TRUE(writeWhole(file, "вторая"));
  EXPECT_EQ(*readWhole(file), "вторая");
  EXPECT_FALSE(std::filesystem::exists(fsPath(file + ".xrtmp"))) << "the new file took the old one's place";
  // Into a directory that is not there: refused, nothing left behind.
  EXPECT_FALSE(writeWhole(utf8Path(dir) + "/нет/плата.fst", "x"));
  EXPECT_FALSE(readWhole(utf8Path(dir) + "/нет.fst"));
  // A DSN whose pin coordinate is a word, a KiCad net code too long for an int: read, not thrown.
  const std::string dsn = utf8Path(dir) + "/битая.dsn";
  ASSERT_TRUE(writeWhole(dsn, R"((pcb x (structure (layer F.Cu (type signal)) (boundary (rect pcb 0 0 100 100)))
    (library (image P (pin Round (rotate 90) 1 abc def)) (padstack Round (shape (circle F.Cu 10))))))"));
  EXPECT_NO_THROW({ auto r = io::loadBoard(dsn); (void)r; });
  std::filesystem::remove_all(dir);
}

TEST(DsnIO, ReadDsnAndApplySes) {
  auto b = io::loadBoard(data("adg508f_single.dsn"));
  ASSERT_TRUE(b) << b.error();
  Board& brd = **b;
  EXPECT_EQ(brd.components.size(), 74u);
  EXPECT_EQ(brd.nets.size(), 82u);
  EXPECT_EQ(brd.netClasses.size(), 3u);
  BBox bb = brd.bbox();
  EXPECT_NEAR(bb.width() / kNmPerMm, 112.0, 0.01);
  auto ses = io::readFile(data("adg508f_single.ses"));
  ASSERT_TRUE(ses);
  ASSERT_TRUE(io::applySes(brd, *ses));
  EXPECT_GT(brd.tracks.size(), 100u);
  EXPECT_EQ(brd.vias.size(), 16u);
  // Generated DSN parses back with the same pins.
  auto d2 = io::readDsn(io::writeDsn(brd), "x.dsn");
  ASSERT_TRUE(d2);
  EXPECT_EQ((*d2)->pads.size(), brd.pads.size());
  EXPECT_EQ((*d2)->nets.size(), brd.nets.size());
}

TEST(PcadIO, ReadAscii) {
  auto b = io::loadBoard(data("el4134_pcad_ascii.pcb"));
  ASSERT_TRUE(b) << b.error();
  EXPECT_EQ((*b)->components.size(), 56u);
  EXPECT_EQ((*b)->nets.size(), 43u);
  EXPECT_EQ((*b)->vias.size(), 19u);
  EXPECT_GE((*b)->zones.size(), 2u);
  EXPECT_EQ((*b)->outline.size(), 1u);
  // The original routing connects everything except a few known opens.
  auto c = Connectivity::compute(**b);
  EXPECT_LE(c.ratsnest.size(), 3u);
}

// What a P-CAD design holds beside the copper: a pattern's other graphics, as an instance names them (a connector
// placed by its «Second»: other pads), the bridges of a pour to its pads, the texts and their styles.
TEST(PcadIO, PatternGraphicsThermalsAndTexts) {
  auto file = io::readFile(data("el4134_pcad_ascii.pcb"));
  ASSERT_TRUE(file) << file.error();
  std::string text = *file;
  auto insertAt = [&](size_t at, const std::string& what) {
    ASSERT_NE(at, std::string::npos);
    text.insert(at, what);
  };
  insertAt(text.find("(padStyleDef"), R"((textStyleDef "T60" (font (fontType Stroke) (fontHeight 50.0) (strokeWidth 6.0))
    (font (fontType TrueType) (fontFace "Arial") (fontHeight 60.0)) (textStyleAllowTType True) (textStyleDisplayTType True))
  (textStyleDef "S50" (font (fontType Stroke) (fontHeight 50.0) (strokeWidth 6.0)) (textStyleDisplayTType False))
  (patternDefExtended "TWO_WAYS" (patternGraphicsNameRef "Primary")
    (patternGraphicsDef (patternGraphicsNameDef "Primary") (multiLayer (pad (padNum 1) (padStyleRef "smd40x48") (pt 100.0 200.0))))
    (patternGraphicsDef (patternGraphicsNameDef "Second") (multiLayer (pad (padNum 1) (padStyleRef "smd40x48") (pt 300.0 400.0)))))
  )");
  const size_t design = text.find("\n  (multiLayer");
  insertAt(design + 15, R"((pattern (patternRef "TWO_WAYS") (refDesRef "ZA") (pt 1000.0 1000.0) (patternGraphicsNameRef "Second"))
    (pattern (patternRef "TWO_WAYS") (refDesRef "ZB") (pt 2000.0 1000.0))
    )");
  insertAt(text.find("(layerContents (layerNumRef 1)", design) + 30, R"(
    (text (pt 500.0 600.0) "NOTE" (textStyleRef "T60") (rotation 90.0) (justify Center))
    (text (pt 700.0 600.0) "BACK" (textStyleRef "S50") (rotation 20.0) (isFlipped True) (justify UpperRight))
    (copperPour95 (useDesignRules False) (pourBackoff 12.0) (thermalType Therm90) (thermalWidth 10.0) (viaThermalType Therm45) (viaThermalWidth 15.0)
      (pcbPoly (pt 0.0 0.0) (pt 100.0 0.0) (pt 100.0 100.0))
      (island (islandOutline (pt 0.0 0.0) (pt 100.0 0.0) (pt 100.0 100.0))
        (thermal (pt 10.0 10.0) (pt 50.0 10.0) (thermalWidth 10.0))))
    )");
  auto r = io::readPcad(text, "t.pcb");
  ASSERT_TRUE(r) << r.error();
  const Board& b = **r;
  auto padOf = [&](const char* ref) { return b.pads[size_t(b.components[size_t(b.findComponent(ref))].pads[0])].pos.v(); };
  auto mil = [](double v) { return v * kNmPerMil; };
  EXPECT_NEAR(padOf("ZA").x, mil(1300), 1);
  EXPECT_NEAR(padOf("ZA").y, -mil(1400), 1);
  EXPECT_NEAR(padOf("ZB").x, mil(2100), 1) << "no graphics named: the pattern's own";
  EXPECT_NEAR(padOf("ZB").y, -mil(1200), 1);

  auto textOf = [&](const char* what) { return r::find(b.texts, std::string(what), &Text::text); };
  ASSERT_NE(textOf("NOTE"), b.texts.end());
  ASSERT_NE(textOf("BACK"), b.texts.end());
  const Text& note = *textOf("NOTE");
  EXPECT_NEAR(note.pos.x, mil(500), 1);
  EXPECT_NEAR(note.pos.y, -mil(600), 1);
  EXPECT_EQ(note.angle, 90);
  EXPECT_EQ(note.align, TextAlign::CM);
  EXPECT_FALSE(note.mirror);
  EXPECT_EQ(b.styleOf(note).font, "Arial");
  EXPECT_NEAR(double(b.styleOf(note).height), mil(60 * 1.1875), 1);
  const Text& back = *textOf("BACK");
  EXPECT_TRUE(back.mirror);
  EXPECT_EQ(back.angle, 340) << "turned the other way: the model mirrors first";
  EXPECT_EQ(back.align, TextAlign::RT);
  EXPECT_EQ(b.styleOf(back).font, "QUALITY");
  EXPECT_NEAR(double(b.styleOf(back).height), mil(50), 1);

  // The island and its bridge, 40 x 10 mil.
  auto z = r::find_if(b.zones, [](const Zone& x) { return x.filled.size() == 2; });
  ASSERT_NE(z, b.zones.end());
  BBox bridge;
  for (Vec2 p : z->filled[1]) bridge.add(p);
  EXPECT_NEAR(bridge.width(), mil(40), 1);
  EXPECT_NEAR(bridge.height(), mil(10), 1);
  EXPECT_NEAR(bridge.center().x, mil(30), 1);
  EXPECT_NEAR(bridge.center().y, -mil(10), 1);
  // Its settings: its own clearance, the thermals of pads and vias apart.
  EXPECT_TRUE(z->useClearance);
  EXPECT_EQ(z->clearance, Coord(mil(12)));
  EXPECT_EQ(z->pads.connection, PadConnection::Thermal);
  EXPECT_EQ(z->pads.spoke, Coord(mil(10)));
  EXPECT_EQ(z->vias.connection, PadConnection::Thermal);
  EXPECT_EQ(z->vias.spoke, Coord(mil(15)));
  EXPECT_EQ(z->vias.angle, 45);
}

// The copper of a fill, holes taken away, nm².
static double islandsArea(const Zone& z) {
  double a = 0;
  for (const Island& i : zoneIslands(z)) {
    a += std::abs(polygonArea(i.outer));
    for (const Polyline& h : i.holes) a -= std::abs(polygonArea(h));
  }
  return a;
}

TEST(PcadIO, PoursAreSavedAsTheAreasAre) {
  auto b = io::loadBoard(data("el4134_pcad_ascii.pcb"));
  ASSERT_TRUE(b);
  Board& bd = **b;
  ASSERT_FALSE(bd.zones.empty());
  ASSERT_TRUE(r::any_of(bd.zones, [](const Zone& z) { return !z.filled.empty(); }));
  // Changed here: the first area's settings, a new area poured with a hole in it.
  bd.zones[0].useClearance = true;
  bd.zones[0].clearance = mmToNm(0.4);
  bd.zones[0].pads.angle = 45;
  Zone fresh;
  fresh.layer = bd.zones[0].layer;
  fresh.net = bd.zones[0].net;
  const double s = mmToNm(5);
  fresh.outline = {{0, 0}, {s, 0}, {s, s}, {0, s}};
  fresh.filled = {fracture(fresh.outline, {{{s / 4, s / 4}, {s / 2, s / 4}, {s / 2, s / 2}, {s / 4, s / 2}}})};
  bd.zones.push_back(fresh);

  auto text = io::writePcad(bd);
  ASSERT_TRUE(text) << text.error();
  auto again = io::readPcad(*text, "x.pcb");
  ASSERT_TRUE(again) << again.error();
  const Board& b2 = **again;
  ASSERT_EQ(b2.zones.size(), bd.zones.size());
  // Read back layer by layer: an area is found by its layer and outline.
  auto same = [&](const Zone& z) {
    return [&](const Zone& x) {
      return x.layer == z.layer && x.outline.size() == z.outline.size() && (x.outline[0] - z.outline[0]).len() < 1000;
    };
  };
  for (size_t i = 0; i < bd.zones.size(); ++i) {
    const Zone& was = bd.zones[i];
    auto it = r::find_if(b2.zones, same(was));
    ASSERT_NE(it, b2.zones.end()) << i;
    const Zone& now = *it;
    EXPECT_EQ(now.net, was.net) << i;
    const double area = islandsArea(was);
    EXPECT_NEAR(islandsArea(now), area, area * 1e-4 + 1e6) << "the fill of area " << i << " is saved";
  }
  const Zone& first = *r::find_if(b2.zones, same(bd.zones[0]));
  EXPECT_GT(islandsArea(first), 0);
  EXPECT_TRUE(first.useClearance);
  EXPECT_EQ(first.clearance, mmToNm(0.4));
  EXPECT_EQ(first.pads.angle, 45);
  const Zone& made = *r::find_if(b2.zones, same(fresh));
  const auto islands = zoneIslands(made);
  ASSERT_EQ(islands.size(), 1u);
  EXPECT_EQ(islands[0].holes.size(), 1u) << "the hole of a fractured fill is a cutout of its island";
  EXPECT_NEAR(islandsArea(made), s * s * (1 - 1.0 / 16), 1e6);

  // An area deleted is gone from the file; the others keep their own settings.
  bd.zones.erase(bd.zones.begin());
  auto t3 = io::writePcad(bd);
  ASSERT_TRUE(t3);
  auto b3 = io::readPcad(*t3, "y.pcb");
  ASSERT_TRUE(b3);
  EXPECT_EQ((*b3)->zones.size(), bd.zones.size());
}

TEST(PcadIO, WriterRoundTripAndRouting) {
  auto b = io::loadBoard(data("el4134_pcad_ascii.pcb"));
  ASSERT_TRUE(b);
  auto text = io::writePcad(**b);
  ASSERT_TRUE(text) << text.error();
  ASSERT_EQ(text->rfind("ACCEL_ASCII", 0), 0u);
  auto again = io::readPcad(*text, "x.pcb");
  ASSERT_TRUE(again) << again.error();
  EXPECT_EQ((*again)->components.size(), (*b)->components.size());
  EXPECT_EQ((*again)->tracks.size(), (*b)->tracks.size());
  EXPECT_EQ((*again)->vias.size(), (*b)->vias.size());
  EXPECT_EQ((*again)->pads[10].pos, (*b)->pads[10].pos);
  // Moved component and new arc track survive the round trip.
  (*b)->moveComponent(3, (*b)->components[3].pos + Point(mmToNm(1), 0));
  Track arc;
  arc.a = {mmToNm(60), -mmToNm(90)};
  arc.mid = Point(mmToNm(61), -mmToNm(91));
  arc.b = {mmToNm(62), -mmToNm(90)};
  arc.width = mmToNm(0.3);
  arc.layer = (*b)->topCopper();
  arc.net = 0;
  (*b)->tracks.push_back(arc);
  auto t2 = io::writePcad(**b);
  ASSERT_TRUE(t2);
  auto b2 = io::readPcad(*t2, "y.pcb");
  ASSERT_TRUE(b2);
  EXPECT_EQ((*b2)->components[3].pos, (*b)->components[3].pos);
  // Tracks are read layer by layer: find the arc by its end point.
  auto it = r::find_if((*b2)->tracks, [&](const Track& t) {
    auto near = [](Point p, Point q) { return (p.v() - q.v()).len() < 1000; };
    return t.isArc() && ((near(t.a, arc.a) && near(t.b, arc.b)) || (near(t.a, arc.b) && near(t.b, arc.a)));
  });
  ASSERT_NE(it, (*b2)->tracks.end());
  EXPECT_NEAR(double(it->mid->x), double(arc.mid->x), 1000);
  EXPECT_NEAR(double(it->mid->y), double(arc.mid->y), 1000);
}

// The netlist of a P-CAD file follows the board: untouched, it is written as the file has it; gates swapped, a
// net taken out, a net named anew — the pins are of the same nets when the file is read back.
TEST(PcadIO, NetlistIsWrittenAfterSwap) {
  auto lb = io::loadBoard(data("topor/Example_02/Placement_master.pcb"));
  ASSERT_TRUE(lb) << lb.error();
  Board& b = **lb;
  auto netlistOf = [](const std::string& text) {
    const size_t from = text.find("(netlist "), to = text.find("(pcbDesign ");
    return from != std::string::npos && to != std::string::npos ? text.substr(from, to - from) : std::string();
  };
  auto pinNets = [](const Board& x) {
    std::map<std::pair<std::string, std::string>, std::string> out;
    for (const Pad& p : x.pads)
      if (p.component >= 0) out[{x.components[size_t(p.component)].ref, p.number}] = p.net >= 0 ? x.nets[size_t(p.net)].name : std::string();
    return out;
  };
  auto first = io::writePcad(b);
  ASSERT_TRUE(first) << first.error();
  const std::string untouched = netlistOf(*first);
  ASSERT_FALSE(untouched.empty());
  {
    std::ifstream in(data("topor/Example_02/Placement_master.pcb"), std::ios::binary);
    const std::string file((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    auto asRead = io::readPcad(file, "m.pcb");
    ASSERT_TRUE(asRead);
    EXPECT_EQ(pinNets(**asRead), pinNets(b));
  }
  auto padOf = [&](const char* ref, const char* number) {
    for (int pi : b.components[size_t(b.findComponent(ref))].pads)
      if (b.pads[size_t(pi)].number == number) return pi;
    return -1;
  };
  // Two gates of D3 swapped; a net taken out; a net named anew.
  ASSERT_TRUE(swapGates(b, padOf("D3", "1"), padOf("D3", "5")) == SwapRefusal::None);
  const std::string gone = b.nets[2].name;
  ASSERT_EQ(edit::removeNet(b, 2), "");
  int renamed = -1;
  for (int n = 0; n < int(b.nets.size()) && renamed < 0; ++n)
    if (edit::renameNet(b, n, "NAMED_ANEW").empty()) renamed = n;
  ASSERT_GE(renamed, 0);
  EXPECT_EQ(b.findNet("NAMED_ANEW"), renamed) << "found by its new name";
  auto text = io::writePcad(b);
  ASSERT_TRUE(text) << text.error();
  EXPECT_TRUE(netlistOf(*text) != untouched);
  EXPECT_EQ(text->find("(net \"" + gone + "\""), std::string::npos);
  EXPECT_NE(text->find("(net \"NAMED_ANEW\""), std::string::npos);
  auto again = io::readPcad(*text, "swapped.pcb");
  ASSERT_TRUE(again) << again.error();
  EXPECT_EQ(pinNets(**again), pinNets(b));
  EXPECT_EQ((*again)->nets.size(), b.nets.size());
  // Written again from what was read: the same netlist.
  auto third = io::writePcad(**again);
  ASSERT_TRUE(third);
  EXPECT_TRUE(netlistOf(*third) == netlistOf(*text));
}

// What P-CAD has on a signal layer besides wires and pours (pcad_shapes.pcb, drawn in P-CAD 2002): line keepouts,
// a cutout of the pours, a pour with its line's width, lines and arcs of no net (stripes of copper; an arc all the
// way round is a ring), a polygon (solid copper) with a rounded corner. Written and read again, all of it is there.
TEST(PcadIO, KeepoutsCutoutsStripesAndPolygons) {
  auto check = [](const Board& b) {
    EXPECT_EQ(r::count_if(b.keepouts, [](const Keepout& k) { return !k.pour && k.wires && k.vias && k.shape.size() == 1 && k.shape[0].kind == GraphicKind::Line; }), 8);
    ASSERT_EQ(r::count_if(b.keepouts, &Keepout::pour), 1);
    const Keepout& cut = *r::find_if(b.keepouts, &Keepout::pour);
    EXPECT_EQ(cut.layers, LayerMask(1) << b.findLayer("Top"));
    ASSERT_EQ(cut.shape.size(), 1u);
    EXPECT_TRUE(Keepout::isArea(cut.shape[0]));
    auto pours = b.zones | v::filter([](const Zone& z) { return !z.alwaysCopper(); });
    ASSERT_EQ(r::distance(pours), 1);
    EXPECT_NEAR(double(pours.front().lineWidth), 25 * kNmPerMil, 10);
    const auto stripes = r::count_if(b.zones, &Zone::open);
    EXPECT_EQ(stripes, 5) << "two lines, an arc, two rings";
    EXPECT_EQ(r::count_if(b.zones, [](const Zone& z) { return z.open() && z.shape.size() == 1 && z.shape[0].kind == GraphicKind::Arc; }), 1);
    EXPECT_EQ(r::count_if(b.zones, [](const Zone& z) { return z.open() && z.shape.size() == 2; }), 2) << "the rings";
    for (const Zone& z : b.zones)
      if (z.open()) {
        EXPECT_NEAR(double(z.lineWidth), 10 * kNmPerMil, 10);
        EXPECT_FALSE(z.filled.empty());
      }
    ASSERT_EQ(r::count_if(b.zones, &Zone::solid), 1);
    const Zone& poly = *r::find_if(b.zones, &Zone::solid);
    ASSERT_EQ(poly.shape.size(), 1u);
    EXPECT_TRUE(poly.shape[0].hasArcs()) << "the rounded corner";
    std::vector<Vec2> corners;
    std::vector<double> radii;
    polygonCorners(poly.shape[0], corners, radii);
    EXPECT_EQ(corners.size(), 8u);
    EXPECT_EQ(r::count_if(radii, [](double r) { return r > 0; }), 1);
    EXPECT_NEAR(*r::max_element(radii), 2.27184 * kNmPerMm, 1000);
    EXPECT_FALSE(poly.filled.empty());
  };
  auto b = io::loadBoard(data("pcad_shapes.pcb"));
  ASSERT_TRUE(b) << b.error();
  {
    SCOPED_TRACE("read");
    check(**b);
  }
  auto text = io::writePcad(**b);
  ASSERT_TRUE(text) << text.error();
  auto again = io::readPcad(*text, "x.pcb");
  ASSERT_TRUE(again) << again.error();
  SCOPED_TRACE("written and read");
  check(**again);
}

// The labels of the components' attributes: P-CAD keeps a label's point from the pattern's origin on the board,
// TopoR in the footprint's frame; both are read to the same place, written back and go with their component.
TEST(PcadIO, AttributeLabels) {
  auto pc = io::loadBoard(data("topor/Example_02/Placement_master.pcb"));
  auto fs = io::loadBoard(data("topor/Example_02/Placement.fst"));
  ASSERT_TRUE(pc && fs);
  // R51 turned by 270°: «RefDes» 6.25 mm below its origin, read along the component.
  auto rel = [](const Board& b, int ci, const char* attr) {
    int t = b.labelOf(ci, attr);
    EXPECT_GE(t, 0) << attr;
    return t < 0 ? std::pair{Vec2{}, 0.0} : std::pair{b.texts[size_t(t)].pos - b.components[size_t(ci)].pos.v(), b.texts[size_t(t)].angle};
  };
  for (const Board* b : {pc->get(), fs->get()}) {
    const int ci = b->findComponent("R51");
    ASSERT_GE(ci, 0);
    auto [d, angle] = rel(*b, ci, "RefDes");
    EXPECT_NEAR(d.x, 0, 1000);
    EXPECT_NEAR(d.y, mmToNm(6.25), 1000);
    EXPECT_NEAR(angle, 270, 1e-6);
    EXPECT_EQ(b->texts[size_t(b->labelOf(ci, "RefDes"))].text, "R51");
    EXPECT_EQ(b->labelOf(ci, "Type"), -1);  // not shown
    EXPECT_EQ(b->attributeValue(ci, "Type"), "R025");
  }

  Board& b = **pc;
  const int ci = b.findComponent("R51");
  const int type = b.addLabel(ci, "Type");
  ASSERT_GE(type, 0);
  EXPECT_EQ(b.texts[size_t(type)].text, "R025");
  // With the component: moved, turned.
  b.moveComponent(ci, b.components[size_t(ci)].pos + Point(mmToNm(2), 0));
  b.rotateComponent(ci, 90);
  {
    auto [d, angle] = rel(b, ci, "RefDes");
    EXPECT_NEAR(d.x, mmToNm(6.25), 1000);
    EXPECT_NEAR(d.y, 0, 1000);
    EXPECT_NEAR(angle, 0, 1e-6);
  }
  const auto refAt = rel(b, ci, "RefDes"), typeAt = rel(b, ci, "Type");

  // Written and read again: P-CAD and TopoR.
  auto pcad = io::writePcad(b);
  ASSERT_TRUE(pcad) << pcad.error();
  auto b2 = io::readPcad(*pcad, "x.pcb");
  ASSERT_TRUE(b2);
  auto b3 = io::readFst(io::writeFst(b), "x.fst");
  ASSERT_TRUE(b3);
  for (const Board* o : {b2->get(), b3->get()}) {
    const int c2 = o->findComponent("R51");
    for (auto [attr, want] : {std::pair{"RefDes", refAt}, std::pair{"Type", typeAt}}) {
      auto [d, angle] = rel(*o, c2, attr);
      EXPECT_NEAR(d.x, want.first.x, 1000) << attr;
      EXPECT_NEAR(d.y, want.first.y, 1000) << attr;
      EXPECT_NEAR(std::remainder(angle - want.second, 360.0), 0, 1e-3) << attr;
    }
  }

  // A label taken away stays away; the attribute stays.
  b.texts.erase(b.texts.begin() + b.labelOf(ci, "Type"));
  auto b4 = io::readPcad(*io::writePcad(b), "y.pcb");
  ASSERT_TRUE(b4);
  const int c4 = (*b4)->findComponent("R51");
  EXPECT_EQ((*b4)->labelOf(c4, "Type"), -1);
  EXPECT_GE((*b4)->labelOf(c4, "RefDes"), 0);
  EXPECT_EQ((*b4)->attributeValue(c4, "Type"), "R025");
}

// What KiCad and P-CAD do not keep — TopoR's rules, the signals, the design's settings — in <file>.xrdesign beside
// the design: written with it, taken back with it; the rules only when the design has its own (else the classes
// stand as the format has them).
TEST(DesignMeta, KeptBesideAKicadAndAPcadDesign) {
  const auto dir = std::filesystem::temp_directory_path() / ("xr_meta_" + std::to_string(::getpid()));
  std::filesystem::create_directories(dir);
  for (const char* name : {"tt.kicad_pcb", "el4134_pcad_ascii.pcb"}) {
    SCOPED_TRACE(name);
    auto lb = io::loadBoard(data(name));
    ASSERT_TRUE(lb) << lb.error();
    Board& b = **lb;
    EXPECT_TRUE(b.designMeta.path.empty());
    const std::string out = utf8Path(dir / name);
    b.settings.route.teardrops = !b.settings.route.teardrops;
    b.hispeed.search.present = true;
    b.hispeed.search.names = {{true, "DP", "DM"}, {false, "+", "-"}};
    b.hispeed.search.excludedNets = {b.nets[0].name};
    // Locks: KiCad's own (written into its file), P-CAD's beside it.
    const bool locked0 = !b.components[0].locked;
    b.components[0].locked = locked0;
    ASSERT_FALSE(b.vias.empty());
    b.vias.back().locked = true;
    ASSERT_TRUE(io::saveBoard(b, out));
    ASSERT_TRUE(std::filesystem::exists(io::designMetaPath(out)));
    auto back = io::loadBoard(out);
    ASSERT_TRUE(back) << back.error();
    EXPECT_EQ((*back)->designMeta.path, io::designMetaPath(out));
    EXPECT_EQ((*back)->designMeta.error, "");
    EXPECT_EQ((*back)->hispeed.search, b.hispeed.search);
    EXPECT_EQ((*back)->settings, b.settings);
    EXPECT_FALSE((*back)->rules) << "none of its own: the classes are the format's";
    EXPECT_EQ((*back)->components[0].locked, locked0);
    EXPECT_EQ(r::count_if((*back)->vias, &Via::locked), r::count_if(b.vias, &Via::locked));
    // Rules of its own.
    b.rules = rulesFromBoard(b);
    b.rules->edgeWires = mmToNm(0.77);
    compileRules(b);
    ASSERT_TRUE(io::saveBoard(b, out));
    back = io::loadBoard(out);
    ASSERT_TRUE(back) << back.error();
    ASSERT_TRUE((*back)->rules);
    EXPECT_EQ((*back)->rules->edgeWires, mmToNm(0.77));
    EXPECT_EQ((*back)->rules->widths.size(), b.rules->widths.size());
    EXPECT_EQ((*back)->edgeClearance, b.edgeClearance);
    // A file that does not read: the design as its own file has it, and why.
    std::ofstream(io::designMetaPath(out), std::ios::binary) << "not xml";
    back = io::loadBoard(out);
    ASSERT_TRUE(back) << back.error();
    EXPECT_NE((*back)->designMeta.error, "");
    EXPECT_FALSE((*back)->rules);
    // ... and saved, that file is put aside, not written over; once (the one written since reads).
    const std::string bak = io::designMetaPath(out) + ".bak";
    ASSERT_TRUE(io::saveBoard(**back, out));
    auto kept = io::readFile(bak);
    ASSERT_TRUE(kept);
    EXPECT_EQ(*kept, "not xml");
    ASSERT_TRUE(io::saveBoard(**back, out));
    EXPECT_FALSE(std::filesystem::exists(bak + "2"));
    back = io::loadBoard(out);
    ASSERT_TRUE(back) << back.error();
    EXPECT_EQ((*back)->designMeta.error, "");
  }
  std::filesystem::remove_all(dir);
}

// The serpents, the zipped sections of the differential pairs, the nets' and the layers' flags, the locks and the
// tracks edited by hand of a design saved as KiCad (it keeps the locks itself) and as Specctra (it does not): given
// back from the file beside it, onto the tracks as the design's file has them.
TEST(DesignMeta, SerpentsZipsFlagsAndLocks) {
  const auto dir = std::filesystem::temp_directory_path() / ("xr_meta_objects_" + std::to_string(::getpid()));
  std::filesystem::create_directories(dir);
  auto lb = io::loadBoard(data("topor/Example_06/Signals.fst"));
  ASSERT_TRUE(lb) << lb.error();
  Board& b = **lb;
  ASSERT_GT(b.serpents.size(), 50u);
  ASSERT_FALSE(b.zips.empty());
  // (nets a Specctra file names: those of the pins)
  const std::string fixedNet = b.nets[size_t(b.zips[0].netP)].name, unroutedNet = b.nets[size_t(b.zips[0].netN)].name;
  b.nets[size_t(b.zips[0].netP)].flexFixed = true;
  b.nets[size_t(b.zips[0].netN)].route = false;
  const LayerId top = b.copperLayers().front();
  b.layers[size_t(top)].placement = true;
  b.components[0].locked = true;
  b.vias[0].locked = true;
  int plain = -1;
  for (int i = 0; i < int(b.tracks.size()) && plain < 0; ++i)
    if (b.tracks[size_t(i)].serp < 0 && b.tracks[size_t(i)].zip < 0 && !b.tracks[size_t(i)].locked) plain = i;
  ASSERT_GE(plain, 0);
  b.tracks[size_t(plain)].locked = true;
  b.tracks[size_t(plain)].edited = true;
  auto count = [](const Board& x, auto&& pred) { return r::count_if(x.tracks, pred); };
  for (const char* ext : {".kicad_pcb", ".dsn"}) {
    SCOPED_TRACE(ext);
    const std::string out = utf8Path(dir / (std::string("signals") + ext));
    ASSERT_TRUE(io::saveBoard(b, out));
    auto back = io::loadBoard(out);
    ASSERT_TRUE(back) << back.error();
    const Board& c = **back;
    EXPECT_EQ(c.designMeta.error, "");
    ASSERT_EQ(c.serpents.size(), b.serpents.size());
    ASSERT_EQ(c.zips.size(), b.zips.size());
    for (int s = 0; s < int(b.serpents.size()); ++s) {
      EXPECT_EQ(c.serpents[size_t(s)], b.serpents[size_t(s)]);
      EXPECT_EQ(count(c, [&](const Track& t) { return t.serp == s; }), count(b, [&](const Track& t) { return t.serp == s; })) << "serpent " << s;
    }
    // (the layers and the nets are numbered as the file has them)
    auto copper = [](const Board& x, LayerId l) { return x.layers[size_t(l)].copperIndex; };
    for (int z = 0; z < int(b.zips.size()); ++z) {
      const ZippedWire &zc = c.zips[size_t(z)], &zb = b.zips[size_t(z)];
      EXPECT_EQ(zc.fixed, zb.fixed);
      EXPECT_EQ(copper(c, zc.layer), copper(b, zb.layer));
      EXPECT_EQ(zc.pair, zb.pair);
      EXPECT_EQ(c.nets[size_t(zc.netP)].name, b.nets[size_t(zb.netP)].name);
      EXPECT_EQ(c.nets[size_t(zc.netN)].name, b.nets[size_t(zb.netN)].name);
      EXPECT_EQ(zc.pSide, zb.pSide);
      EXPECT_EQ(zc.condWidth, zb.condWidth);
      EXPECT_EQ(zc.gap, zb.gap);
      ASSERT_EQ(zc.axis.size(), zb.axis.size());
      for (size_t k = 0; k < zb.axis.size(); ++k) {
        EXPECT_EQ(zc.axis[k].a, zb.axis[k].a);
        EXPECT_EQ(zc.axis[k].b, zb.axis[k].b);
        EXPECT_EQ(zc.axis[k].serp, zb.axis[k].serp);
        EXPECT_EQ(copper(c, zc.axis[k].layer), copper(b, zb.axis[k].layer));
      }
      EXPECT_EQ(count(c, [&](const Track& t) { return t.zip == z; }), count(b, [&](const Track& t) { return t.zip == z; })) << "zip " << z;
    }
    EXPECT_TRUE(c.nets[size_t(c.findNet(fixedNet))].flexFixed);
    EXPECT_FALSE(c.nets[size_t(c.findNet(unroutedNet))].route);
    EXPECT_TRUE(c.layers[size_t(c.copperByIndex(0))].placement);
    EXPECT_TRUE(c.components[size_t(c.findComponent(b.components[0].ref))].locked);
    EXPECT_EQ(r::count_if(c.vias, &Via::locked), r::count_if(b.vias, &Via::locked));
    EXPECT_EQ(count(c, [](const Track& t) { return t.locked; }), count(b, [](const Track& t) { return t.locked; }));
    EXPECT_EQ(count(c, [](const Track& t) { return t.edited; }), 1);
  }
  std::filesystem::remove_all(dir);
}

// A design saved as KiCad has its copper layers under KiCad's names: the rules, the impedances and the display that
// name layers follow them.
TEST(DesignMeta, RulesFollowTheLayersRenamedForKicad) {
  const auto dir = std::filesystem::temp_directory_path() / ("xr_meta_layers_" + std::to_string(::getpid()));
  std::filesystem::create_directories(dir);
  auto lb = io::loadBoard(data("topor/Example_06/Signals.fst"));
  ASSERT_TRUE(lb) << lb.error();
  Board& b = **lb;
  ASSERT_TRUE(b.rules);
  const auto cu = b.copperLayers();
  WidthRule w;
  w.layers = {b.layers[size_t(cu.back())].name};
  w.min = w.nom = mmToNm(0.77);
  b.rules->widths.push_back(w);
  compileRules(b);
  int plain = 0;
  while (b.pairOfNet(plain) >= 0) ++plain;
  ASSERT_NE(b.trackWidth(plain, cu.front()), mmToNm(0.77));
  const std::string out = utf8Path(dir / "layers.kicad_pcb");
  ASSERT_TRUE(io::saveBoard(b, out));
  auto back = io::loadBoard(out);
  ASSERT_TRUE(back) << back.error();
  const Board& c = **back;
  const auto cc = c.copperLayers();
  ASSERT_EQ(cc.size(), cu.size());
  const int net = c.findNet(b.nets[size_t(plain)].name);
  int ruled = 0;
  for (size_t i = 0; i < cu.size(); ++i) {
    EXPECT_EQ(c.trackWidth(net, cc[i]), b.trackWidth(plain, cu[i])) << i;
    Coord wb = 0, gb = 0, wc = 0, gc = 0;
    const bool has = b.pairRule(0, cu[i], wb, gb);
    ruled += has;
    EXPECT_EQ(c.pairRule(0, cc[i], wc, gc), has) << i;
    EXPECT_EQ(wc, wb);
    EXPECT_EQ(gc, gb);
  }
  EXPECT_GT(ruled, 0);
  std::filesystem::remove_all(dir);
}

// A Specctra file has chords for an arc: a zipped section with one comes back whole, the arc an arc.
TEST(DesignMeta, ArcsOfASectionThroughSpecctra) {
  const auto dir = std::filesystem::temp_directory_path() / ("xr_meta_arcs_" + std::to_string(::getpid()));
  std::filesystem::create_directories(dir);
  auto lb = io::loadBoard(data("topor/Example_06/Signals.fst"));
  ASSERT_TRUE(lb) << lb.error();
  Board& b = **lb;
  int k = -1;
  for (int i = 0; i < int(b.tracks.size()); ++i)
    if (b.tracks[size_t(i)].zip == 0 && (k < 0 || b.tracks[size_t(i)].length() > b.tracks[size_t(k)].length())) k = i;
  ASSERT_GE(k, 0);
  Track& t = b.tracks[size_t(k)];
  const Vec2 d = t.b.v() - t.a.v();
  t.mid = Point((t.a.v() + t.b.v()) * 0.5 + d.perp() * 0.05);
  const std::string out = utf8Path(dir / "arcs.dsn");
  ASSERT_TRUE(io::saveBoard(b, out));
  auto back = io::loadBoard(out);
  ASSERT_TRUE(back) << back.error();
  const Board& c = **back;
  EXPECT_EQ(c.zips.size(), b.zips.size());
  EXPECT_EQ(c.serpents.size(), b.serpents.size());
  EXPECT_EQ(c.tracks.size(), b.tracks.size());
  EXPECT_EQ(r::count_if(c.tracks, [&](const Track& x) { return x.zip == 0 && x.isArc(); }), 1);
  std::filesystem::remove_all(dir);
}

// The components a Specctra file locks itself stay so with the program's file beside it.
TEST(DesignMeta, SpecctraLocksOfItsOwnStay) {
  const auto dir = std::filesystem::temp_directory_path() / ("xr_meta_locks_" + std::to_string(::getpid()));
  std::filesystem::create_directories(dir);
  auto lb = io::loadBoard(data("adg508f_single.dsn"));
  ASSERT_TRUE(lb) << lb.error();
  const std::string out = utf8Path(dir / "locks.dsn");
  ASSERT_TRUE(io::saveBoard(**lb, out));
  auto text = io::readFile(out);
  ASSERT_TRUE(text);
  const size_t place = text->find("(place "), at = std::min(text->find(')', place), text->find("(PN ", place));
  ASSERT_NE(at, std::string::npos);
  text->insert(at, " (lock_type position) ");
  ASSERT_TRUE(io::writeFile(out, *text));
  auto back = io::loadBoard(out);
  ASSERT_TRUE(back) << back.error();
  EXPECT_FALSE((*back)->designMeta.path.empty());
  EXPECT_EQ(r::count_if((*back)->components, &Component::locked), 1);
  std::filesystem::remove_all(dir);
}
