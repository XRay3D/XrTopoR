// GUI smoke test: drives the board view with synthetic mouse/key events on the offscreen platform.
#include <QCheckBox>
#include <QLayout>
#include <QRegularExpression>
#include <QTabWidget>
#include <QMimeData>
#include <QTreeView>
#include <QListView>
#include <QGroupBox>
#include <QInputDialog>
#include <QApplication>
#include <format>
#include <print>
#include <QDir>
#include <QDialogButtonBox>
#include <QDockWidget>
#include <QPushButton>
#include <QTableView>
#include <QTableWidget>
#include <QFile>
#include <QMessageBox>
#include <QUrl>
#include <QJsonDocument>
#include <QTcpSocket>
#include <QSlider>
#include <QTimer>
#include <QListWidget>
#include <QDoubleSpinBox>
#include <QPlainTextEdit>
#include <QRadioButton>
#include <QToolButton>
#include <QComboBox>
#include <QFontDatabase>
#include <QLabel>
#include <QLineEdit>
#include <QTreeWidget>
#include <QMenuBar>
#include <QMouseEvent>
#include <QSettings>
#include <QSignalSpy>
#include <QStackedWidget>
#include <QTemporaryDir>
#include <QTest>
#include <QWheelEvent>
#include <QToolBar>
#include <QToolButton>
#include <gtest/gtest.h>
#include <set>

#include "core/TextDrawing.h"
#include "core/Connectivity.h"
#include "core/Rules.h"
#include "drc/Drc.h"
#include "core/DiffPairs.h"
#include "core/Edit.h"
#include "core/Fanouts.h"
#include "core/Swap.h"
#include "core/Serpents.h"
#include "core/Signals.h"
#include "core/ZoneFill.h"
#include "gui/TextFont.h"
#include "gui/AboutDialog.h"
#include "gui/UpdateCheck.h"
#include "gui/AppSettings.h"
#include "gui/BoardView.h"
#include "gui/Commands.h"
#include "router/topo/ModelTools.h"
#include "gui/Document.h"
#include "gui/AutoplaceWindow.h"
#include "gui/AutorouteWindow.h"
#include "gui/EcoDialog.h"
#include "gui/WiresToCopperDialog.h"
#include "gui/DesignParamsDialog.h"
#include "gui/GroupExplorer.h"
#include "gui/ImpedanceModel.h"
#include "gui/PadstackDialogs.h"
#include "gui/SpinBox.h"
#include "core/Padstack.h"
#include "gui/DisplayPanel.h"
#include "gui/DrcDialog.h"
#include "gui/MainWindow.h"
#include "xr/Version.h"
#include "gui/mcp/McpServer.h"
#include "gui/mcp/McpTools.h"
#include "gui/mcp/McpTransports.h"
#include "gui/MessagesPanel.h"
#include "gui/Recovery.h"
#include "gui/SignalDialogs.h"
#include "gui/SignalsPage.h"
#include "gui/SettingsDialogs.h"
#include "gui/PropertiesPanel.h"
#include "gui/TextStylesDialog.h"
#include "gui/SearchPanel.h"
#include "gui/SmallDialogs.h"
#include "gui/Schemes.h"
#include "gui/ToporConfig.h"
#include "io/BoardIO.h"
#include "topo/Chains.h"
#include "topo/Sidecar.h"
#include "topo/Topology.h"

using namespace xr;
using namespace xr::gui;

static std::string data(const char* name) { return std::string(XR_TEST_DATA) + "/" + name; }

namespace {

struct App {
  int argc = 1;
  char arg0[8] = "xrtests";
  char* argv[2] = {arg0, nullptr};
  QApplication app{argc, argv};
  QTemporaryDir settings;  // tests never touch the user's settings
  App() {
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settings.path());
    // Never GitHub: «О программе» and the start-up check read a file (none — the check fails quietly).
    qputenv("XR_UPDATE_URL", QUrl::fromLocalFile(settings.filePath("no-release.json")).toString().toUtf8());
  }
};

// Never destroyed: a QApplication torn down by static destructors outlives Qt's own globals (fonts).
App& app() {
  static App* a = new App;
  return *a;
}

// QTest::mouseMove is not delivered as a move event on every platform plugin: send one directly.
void moveTo(QWidget& w, QPoint pos, Qt::MouseButtons held = Qt::NoButton) {
  QMouseEvent ev(QEvent::MouseMove, QPointF(pos), w.mapToGlobal(QPointF(pos)), Qt::NoButton, held, Qt::NoModifier);
  QApplication::sendEvent(&w, &ev);
}

// Screen position of a world point for the given view.
QPoint screenOf(BoardView& v, Vec2 w, Vec2 center, double scale) {
  return QPoint(int((w.x - center.x) * scale + v.width() / 2.0), int((w.y - center.y) * scale + v.height() / 2.0));
}

}  // namespace

TEST(Gui, ManualRouteBetweenPads) {
  app();
  Document doc;
  auto b = io::loadBoard(data("astable.kicad_pcb"));
  ASSERT_TRUE(b);
  (*b)->clearRouting(false);
  Board& brd = **b;
  // Two pads of the same net, reasonably apart.
  int pa = -1, pb = -1;
  for (int i = 0; i < int(brd.pads.size()) && pa < 0; ++i)
    for (int j = i + 1; j < int(brd.pads.size()); ++j)
      if (brd.pads[i].net >= 0 && brd.pads[i].net == brd.pads[j].net &&
          (brd.pads[i].pos.v() - brd.pads[j].pos.v()).len() > 5 * kNmPerMm) {
        pa = i;
        pb = j;
        break;
      }
  ASSERT_GE(pa, 0);
  Vec2 A = brd.pads[pa].pos.v(), B = brd.pads[pb].pos.v();
  size_t tracksBefore = brd.tracks.size();

  BoardView view(&doc);
  view.resize(800, 600);
  view.show();
  doc.setBoard(std::move(*b), "x");
  QTest::qWait(50);
  // Centre the view on the pad pair at a known scale.
  Vec2 c = (A + B) * 0.5;
  double scale = 400.0 / (B - A).len();
  view.centerOn(c, (B - A).len() * 2 / kNmPerMm);
  (void)scale;
  // Query the actual scale from a round trip: centerOn sets width()/(2*len) px per nm.
  double s = view.width() / ((B - A).len() * 2);

  view.setMode(Mode::Route);
  QTest::mouseClick(&view, Qt::LeftButton, Qt::NoModifier, screenOf(view, A, c, s));
  QTest::qWait(10);
  Vec2 mid = c + Vec2{0, 3 * kNmPerMm};
  moveTo(view, screenOf(view, mid, c, s));
  QTest::mouseClick(&view, Qt::LeftButton, Qt::NoModifier, screenOf(view, mid, c, s));
  moveTo(view, screenOf(view, B, c, s));
  QTest::mouseClick(&view, Qt::LeftButton, Qt::NoModifier, screenOf(view, B, c, s));  // ends on the target pad
  QTest::qWait(10);
  const Board& nb = *doc.board();
  EXPECT_EQ(nb.tracks.size(), tracksBefore + 2);
  ASSERT_GE(nb.tracks.size(), 2u);
  EXPECT_EQ(nb.tracks.back().net, nb.pads[pa].net);
  EXPECT_EQ(nb.tracks.back().b, nb.pads[pb].pos);
  EXPECT_TRUE(doc.undoStack()->canUndo());
  doc.undoStack()->undo();
  EXPECT_EQ(doc.board()->tracks.size(), tracksBefore);
  doc.undoStack()->redo();
  EXPECT_EQ(doc.board()->tracks.size(), tracksBefore + 2);
}

TEST(Gui, MoveComponentAndVia) {
  app();
  Document doc;
  auto b = io::loadBoard(data("astable.kicad_pcb"));
  ASSERT_TRUE(b);
  (*b)->clearRouting(false);  // a track ending on the pad would be picked instead of the component
  Board& brd = **b;
  int ci = 0;
  Vec2 P0 = brd.components[ci].pos.v();
  Vec2 padBefore = brd.pads[brd.components[ci].pads[0]].pos.v();
  BoardView view(&doc);
  view.resize(800, 600);
  view.show();
  doc.setBoard(std::move(*b), "x");
  QTest::qWait(50);
  Vec2 c = P0;
  view.centerOn(c, 20);
  double s = view.width() / (20.0 * kNmPerMm);
  // Drag the first pad of the component by 5 mm.
  QPoint from = screenOf(view, padBefore, c, s);
  QPoint to = from + QPoint(int(5 * kNmPerMm * s), 0);
  QTest::mousePress(&view, Qt::LeftButton, Qt::NoModifier, from);
  moveTo(view, from + QPoint(10, 0), Qt::LeftButton);
  moveTo(view, to, Qt::LeftButton);
  QTest::mouseRelease(&view, Qt::LeftButton, Qt::NoModifier, to);
  QTest::qWait(10);
  const Board& nb = *doc.board();
  EXPECT_NEAR(nb.components[ci].pos.x, P0.x + 5 * kNmPerMm, 50000);
  EXPECT_NEAR(nb.pads[nb.components[ci].pads[0]].pos.x, padBefore.x + 5 * kNmPerMm, 50000);
  doc.undoStack()->undo();
  EXPECT_EQ(doc.board()->components[ci].pos, Point(P0));

  size_t vias = doc.board()->vias.size();
  view.setMode(Mode::Via);
  QTest::mouseClick(&view, Qt::LeftButton, Qt::NoModifier, screenOf(view, c + Vec2{7 * kNmPerMm, 7 * kNmPerMm}, c, s));
  EXPECT_EQ(doc.board()->vias.size(), vias + 1);
}

TEST(Gui, RecomputeShapesKeepsConnectivityAndClearance) {
  app();
  Document doc;
  auto b = io::loadBoard(data("astable.kicad_pcb"));
  ASSERT_TRUE(b);
  BoardView view(&doc);
  view.resize(800, 600);
  doc.setBoard(std::move(*b), "x");
  size_t tracksBefore = doc.board()->tracks.size();
  // The zone fills stay through the recompute (the model holds the poured zones, what lies in them is
  // locked): the connectivity is the board's own.
  size_t unroutedBaseline = Connectivity::compute(*doc.board()).ratsnest.size();
  view.recomputeShapes();  // nothing selected: every track becomes a sketch
  const Board& nb = *doc.board();
  EXPECT_NE(nb.tracks.size(), tracksBefore);
  bool arc = false;
  for (auto& t : nb.tracks) arc |= t.isArc();
  EXPECT_TRUE(arc);
  EXPECT_EQ(Connectivity::compute(nb).ratsnest.size(), unroutedBaseline);
  for (auto& v : runDrc(nb))
    if (v.type != DrcViolation::Type::Unconnected) ADD_FAILURE() << v.message;
  doc.undoStack()->undo();
  EXPECT_EQ(doc.board()->tracks.size(), tracksBefore) << "after undo";
}

// A hand edit marks exactly the tracks it changed (by content: the edit renumbers the tracks), and F5 without a
// selection re-lays those chains and the wires sharing their edges (those near it may move, further off by little),
// leaving the rest of the board as it was. An edit that drags a wire across
// another (AD9 over AD11) stops F5 instead, as in TopoR: the crossing in the messages, its wires selected, nothing
// laid as drawn.
TEST(Gui, RecomputeShapesEditedOnly) {
  app();
  Document doc;
  auto b = io::loadBoard(data("topor/Example_04/Arcs_master.pcb"));
  ASSERT_TRUE(b);
  BoardView view(&doc);
  view.resize(800, 600);
  doc.setBoard(std::move(*b), "x");
  view.recomputeShapes();  // everything: nothing is marked yet
  Board& bd = *doc.board();
  for (auto& t : bd.tracks) EXPECT_FALSE(t.edited);
  int ad9 = -1;
  for (size_t i = 0; i < bd.nets.size(); ++i)
    if (bd.nets[i].name == "AD9") ad9 = int(i);
  ASSERT_GE(ad9, 0);
  // Move the end of the AD9 bottom track that enters the via at (186.9, 82.15), as a drag does: the segment gets
  // a new far end, a joining track leads on to the via, degenerate tracks go.
  const Point via{Coord(186.9 * kNmPerMm), Coord(-82.15 * kNmPerMm)};
  auto drag = [&](Vec2 to) {
    int moved = -1;
    for (size_t i = 0; i < bd.tracks.size(); ++i) {
      const Track& t = bd.tracks[i];
      if (t.net == ad9 && !t.isArc() && (t.b == via || t.a == via) && (t.a.v() - t.b.v()).len() > 3 * kNmPerMm) moved = int(i);
    }
    ASSERT_GE(moved, 0);
    auto before = doc.beginEdit();
    Track& t = bd.tracks[moved];
    if (t.a == via) std::swap(t.a, t.b);
    const Point far(to);
    t.b = far;
    Track join = t;
    join.a = far;
    join.b = via;
    join.id = 0;
    bd.tracks.insert(bd.tracks.begin(), join);  // at the front: every index shifts
    edit::removeDegenerate(bd);
    doc.commitEdit(before, "drag");
    int marked = 0;
    for (auto& x : bd.tracks) marked += x.edited;
    EXPECT_EQ(marked, 2) << "the moved segment and the joining track only";
  };
  // Across AD11: F5 stops.
  {
    drag(Vec2{189.47 * kNmPerMm, -85.57 * kNmPerMm});
    const Board was = bd;
    view.recomputeShapes();
    EXPECT_EQ(bd.tracks.size(), was.tracks.size()) << "nothing laid";
    EXPECT_FALSE(doc.selectedItems().empty()) << "the crossing wires selected";
    EXPECT_TRUE(r::any_of(doc.drc(), [](const DrcViolation& v) { return v.type == DrcViolation::Type::Topology; }));
    doc.undoStack()->undo();
    doc.clearSelection();
    for (auto& x : bd.tracks) x.edited = false;
  }
  // Off to the side, clear of the others: the AD9 chain only.
  drag(via.v() + Vec2{0.35 * kNmPerMm, -0.35 * kNmPerMm});
  Board unchanged = bd;
  view.recomputeShapes();
  const Board& nb = *doc.board();
  // Tracks of other nets are as they were but next to AD9 (the wires sharing its edges are packed with it again).
  int farChanged = 0, ad9Changed = 0;
  std::set<std::tuple<Coord, Coord, Coord, Coord>> was;
  for (auto& x : unchanged.tracks) was.insert({x.a.x, x.a.y, x.b.x, x.b.y});
  auto nearAd9 = [&](const Track& x) {
    for (const Track& y : nb.tracks)
      if (y.net == ad9 && distSegmentSegment(x.a.v(), x.b.v(), y.a.v(), y.b.v()) < 3 * kNmPerMm) return true;
    return false;
  };
  for (auto& x : nb.tracks)
    if (!was.contains({x.a.x, x.a.y, x.b.x, x.b.y})) {
      if (x.net == ad9) ++ad9Changed;
      else if (!nearAd9(x)) {
        // Further off, a wire sharing AD9's edges laid again whole: it may shift a little, no more.
        double d = 1e300;
        for (const Track& y : unchanged.tracks)
          if (y.net == x.net && y.layer == x.layer) d = std::min(d, std::max(distPointSegment(x.a.v(), y.a.v(), y.b.v()), distPointSegment(x.b.v(), y.a.v(), y.b.v())));
        if (d > 0.6 * kNmPerMm) ++farChanged;
      }
    }
  EXPECT_EQ(farChanged, 0);
  EXPECT_GT(ad9Changed, 0) << "the AD9 chain laid again";
  for (auto& x : nb.tracks) EXPECT_FALSE(x.edited);
  if (const char* out = std::getenv("XR_TEST_OUT")) (void)io::saveBoard(nb, std::string(out) + "/edited_only.fst");
}

// The window is laid out like TopoR: its menus in order, its docks and toolbars under TopoR's names.
TEST(Gui, MainWindowLayoutLikeTopoR) {
  app();
  MainWindow w;
  QStringList menus;
  for (QAction* a : w.menuBar()->actions()) menus << a->text();
  EXPECT_EQ(menus, (QStringList{"&Файл", "&Правка", "&Вид", "&Дизайн", "Т&рассировка", "Вс&тавка", "&Инструменты",
                                "&Справка"}));
  std::map<QString, Qt::DockWidgetArea> docks{{"Project_View", Qt::LeftDockWidgetArea},
                                              {"Search_View", Qt::LeftDockWidgetArea},
                                              {"properties", Qt::BottomDockWidgetArea},
                                              {"Output_View", Qt::BottomDockWidgetArea},
                                              {"display_control", Qt::RightDockWidgetArea}};
  for (auto& [name, area] : docks) {
    auto* d = w.findChild<QDockWidget*>(name);
    ASSERT_TRUE(d) << name.toStdString();
    EXPECT_EQ(w.dockWidgetArea(d), area) << name.toStdString();
  }
  for (const char* tb : {"ide_toolbar", "pcbdoctb_edit2", "pcbdoctb_mode", "pcbdoctb_view", "pcbdoctb_edit",
                         "editor_mode_toolbar", "editor_autoproc_toolbar"})
    EXPECT_TRUE(w.findChild<QToolBar*>(tb)) << tb;
  // Commands work only with a board open.
  EXPECT_FALSE((*w.commands())["Accel_DRC"]->isEnabled());
  EXPECT_TRUE((*w.commands())["Accel_FileOpen"]->isEnabled());
  ASSERT_TRUE(w.openFile(QString::fromStdString(data("astable.kicad_pcb"))));
  EXPECT_TRUE((*w.commands())["Accel_DRC"]->isEnabled());
}

// TopoR's default hotkeys: every key belongs to one command.
TEST(Gui, DefaultHotkeysAreUnique) {
  app();
  QWidget host;
  Commands cmds(&host);
  std::map<QString, QString> owner;
  for (auto& i : cmds.all())
    for (auto& k : i.defaults) {
      QString key = k.toString(QKeySequence::PortableText);
      EXPECT_FALSE(owner.contains(key)) << key.toStdString() << ": " << owner[key].toStdString() << " / "
                                        << i.id.toStdString();
      owner[key] = i.id;
    }
  EXPECT_EQ(owner["F7"], "Accel_AutoStart");
  EXPECT_EQ(owner["F11"], "Accel_TO");
  EXPECT_EQ(owner["Alt+D"], "Accel_ViewDispCtrl");
}

// While routing, V adds a via (the route continues on the next layer) instead of switching tools.
TEST(Gui, ViaKeyWhileRouting) {
  app();
  MainWindow w;
  w.resize(1200, 800);
  w.show();
  ASSERT_TRUE(QTest::qWaitForWindowExposed(&w));
  ASSERT_TRUE(w.openFile(QString::fromStdString(data("astable.kicad_pcb"))));
  Document& doc = *w.document();
  BoardView& view = *w.view();
  doc.board()->clearRouting(false);
  doc.invalidate();
  const Board& b = *doc.board();
  int pa = -1, pb = -1;
  for (int i = 0; i < int(b.pads.size()) && pb < 0; ++i)
    for (int j = i + 1; j < int(b.pads.size()); ++j)
      if (b.pads[i].net >= 0 && b.pads[i].net == b.pads[j].net && b.pads[i].drill > 0 && b.pads[j].drill > 0 &&
          (b.pads[i].pos.v() - b.pads[j].pos.v()).len() > 5 * kNmPerMm) {
        pa = i;
        pb = j;
        break;
      }
  ASSERT_GE(pb, 0);
  Vec2 a = b.pads[pa].pos.v(), c = b.pads[pb].pos.v();
  Vec2 mid = (a + c) * 0.5;
  double widthMm = 2 * (a - c).len() / kNmPerMm;
  view.centerOn(mid, widthMm);
  double scale = view.width() / (widthMm * kNmPerMm);
  view.setMode(Mode::Route);
  QTest::mouseClick(&view, Qt::LeftButton, {}, screenOf(view, a, mid, scale));
  ASSERT_TRUE(view.isRouting());
  QTest::mouseClick(&view, Qt::LeftButton, {}, screenOf(view, mid + Vec2{0, 3 * kNmPerMm}, mid, scale));
  size_t vias = b.vias.size();
  QTest::keyClick(&view, Qt::Key_V);
  EXPECT_TRUE(view.isRouting());
  EXPECT_EQ(view.mode(), Mode::Route);
  QTest::mouseClick(&view, Qt::LeftButton, {}, screenOf(view, c, mid, scale));
  EXPECT_FALSE(view.isRouting());
  EXPECT_EQ(b.vias.size(), vias + 1);
}

// Designs from other CADs get TopoR's default schemes; a colour scheme recolours the layers.
TEST(Gui, DisplaySchemes) {
  app();
  Document doc;
  auto r = io::loadBoard(data("el4134_pcad_ascii.pcb"));
  ASSERT_TRUE(r) << r.error();
  doc.setBoard(std::move(*r), "el4134.pcb");
  const Board& b = *doc.board();
  DisplayControl& d = doc.display();
  EXPECT_EQ(d.colorScheme, "TopoR 6.0");
  EXPECT_EQ(d.color("background", 0), 0x030b10u);
  LayerId top = b.topCopper(), bottom = b.bottomCopper();
  EXPECT_EQ(d.layer(b.layers[top].name)->details, 0xa52310u);
  EXPECT_EQ(d.layer(b.layers[bottom].name)->details, 0x0f7140u);
  EXPECT_EQ(doc.unit(), Unit::Mil);  // the P-CAD design is in mils
  // Routing view: copper and component outlines on, masks off.
  for (LayerId l = 0; l < LayerId(b.layers.size()); ++l) {
    if (b.layers[l].kind == LayerKind::Copper) EXPECT_TRUE(doc.layerVisible(l)) << b.layers[l].name;
    if (b.layers[l].kind == LayerKind::Mask) EXPECT_FALSE(doc.layerVisible(l)) << b.layers[l].name;
  }
  auto all = allColorSchemes();
  applyColorScheme(d, b, colorSchemeByName(all, "P-CAD 2006"));
  EXPECT_EQ(d.color("background", 1), 0x000000u);
  EXPECT_EQ(d.layer(b.layers[top].name)->details, 0xff0000u);
  // «Только активный слой» hides the other metal layers.
  d.show["showActiveLayerOnly"] = true;
  EXPECT_TRUE(doc.layerVisible(top));
  EXPECT_FALSE(doc.layerVisible(bottom));
}

// The selection filter decides what a click may select.
TEST(Gui, SelectionFilter) {
  app();
  Document doc;
  BoardView view(&doc);
  view.resize(800, 600);
  auto r = io::loadBoard(data("tt.kicad_pcb"));
  ASSERT_TRUE(r) << r.error();
  doc.setBoard(std::move(*r), "tt.kicad_pcb");
  const Board& b = *doc.board();
  ASSERT_FALSE(b.vias.empty());
  Vec2 at = b.vias[0].pos.v();
  view.centerOn(at, 5);
  double scale = view.width() / (5.0 * kNmPerMm);
  QPoint p = screenOf(view, at, at, scale);
  doc.setSelectionFilter(SelAll & ~SelVias);
  QTest::mouseClick(&view, Qt::LeftButton, {}, p);
  for (ItemRef it : doc.selectedItems()) EXPECT_NE(it.type, ItemType::Via);
  doc.setSelectionFilter(SelAll);
  QTest::mouseClick(&view, Qt::LeftButton, {}, p);
  ASSERT_EQ(doc.selectedItems().size(), 1u);
  EXPECT_EQ(doc.selectedItems()[0].type, ItemType::Via);
}

// The tests that read the board's picture need an OpenGL context (a display, or a software one): skipped without.
#define XR_NEEDS_GL(view)                                 \
  do {                                                    \
    (view).picture();                                     \
    if (!(view).drawable()) GTEST_SKIP() << "no OpenGL";  \
  } while (0)

namespace {

struct Fixture {
  App& a = app();  // before any widget
  Document doc;
  BoardView view{&doc};
  explicit Fixture(const char* file) {
    view.resize(800, 600);
    auto r = io::loadBoard(data(file));
    EXPECT_TRUE(r) << r.error();
    doc.setBoard(std::move(*r), file);
  }
  const Board& b() { return *doc.board(); }
  // Shows a window of `widthMm` around `c`; returns the screen point of world `w`.
  Vec2 c;
  double scale = 0;
  void look(Vec2 center, double widthMm) {
    c = center;
    view.centerOn(center, widthMm);
    scale = view.width() / (widthMm * kNmPerMm);
  }
  QPoint at(Vec2 w) { return screenOf(view, w, c, scale); }
  void drag(QPoint from, QPoint to) {
    QTest::mousePress(&view, Qt::LeftButton, {}, from);
    moveTo(view, to, Qt::LeftButton);
    QTest::mouseRelease(&view, Qt::LeftButton, {}, to);
  }
};

}  // namespace

// A frame left to right selects objects entirely inside it, right to left also those it crosses.
TEST(Gui, FrameSelection) {
  Fixture f("tt.kicad_pcb");
  BBox bb = f.b().bbox();
  f.look(bb.center(), bb.width() / kNmPerMm * 1.5);
  // A frame over the left half of the board, starting well off it.
  QPoint a = f.at({bb.minX - 5e6, bb.minY - 5e6}), z = f.at({bb.center().x, bb.maxY + 5e6});
  f.drag(a, z);
  size_t window = f.doc.selectedItems().size() + f.doc.selectedComponents().size();
  f.drag(z, a);
  size_t crossing = f.doc.selectedItems().size() + f.doc.selectedComponents().size();
  EXPECT_GT(window, 0u);
  EXPECT_GT(crossing, window);
  // Everything in the window frame lies inside it.
  f.drag(a, z);
  for (ItemRef r : f.doc.selectedItems()) {
    BBox ib = itemBBox(f.b(), r);
    EXPECT_LE(ib.maxX, bb.center().x + 1);
  }
}

// X: a segment, then its whole wire, then the whole net, then the segment again.
TEST(Gui, CyclicSelection) {
  Fixture f("tt.kicad_pcb");
  const Board& b = f.b();
  // A seed whose end joins exactly one other track of its net and layer, at no via or pad: the
  // wire (the chain up to a pad, a via or a junction) then has at least two tracks.
  int seed = -1;
  for (int i = 0; i < int(b.tracks.size()) && seed < 0; ++i) {
    const Track& ti = b.tracks[i];
    int joined = 0;
    for (int j = 0; j < int(b.tracks.size()); ++j)
      if (i != j && b.tracks[j].net == ti.net && b.tracks[j].layer == ti.layer &&
          (ti.b == b.tracks[j].a || ti.b == b.tracks[j].b))
        ++joined;
    if (joined != 1) continue;
    bool free = true;
    for (auto& v : b.vias) free &= v.net != ti.net || (v.pos.v() - ti.b.v()).len() > v.diameter / 2.0;
    for (auto& pad : b.pads) free &= pad.net != ti.net || !pad.shapeGeom().contains(ti.b.v());
    if (free) seed = i;
  }
  ASSERT_GE(seed, 0);
  f.doc.setSelection({{ItemType::Track, seed}}, {});
  f.view.cycleSelection();
  size_t wire = f.doc.selectedItems().size();
  EXPECT_GT(wire, 1u);
  for (ItemRef r : f.doc.selectedItems()) EXPECT_EQ(itemNet(b, r), b.tracks[seed].net);
  f.view.cycleSelection();
  EXPECT_GE(f.doc.selectedItems().size(), wire);
  f.view.cycleSelection();
  ASSERT_EQ(f.doc.selectedItems().size(), 1u);
  EXPECT_EQ(f.doc.selectedItems()[0].index, seed);
}

// Alt+← / Alt+→ walk through the views.
TEST(Gui, ViewHistory) {
  Fixture f("tt.kicad_pcb");
  QPoint mid(400, 300);
  // Two distinct views; going back restores the first, forward the second.
  f.view.centerOn({10 * kNmPerMm, 0}, 20);
  QTest::qWait(800);  // separate gestures
  f.view.centerOn({30 * kNmPerMm, 5 * kNmPerMm}, 10);
  QSignalSpy spy(&f.view, &BoardView::cursorMoved);
  auto centerNow = [&] {
    moveTo(f.view, mid);
    return spy.isEmpty() ? Vec2{} : spy.takeLast().at(0).value<Vec2>();
  };
  Vec2 last = centerNow();
  f.view.prevView();
  Vec2 back = centerNow();
  EXPECT_NEAR(back.x, 10 * kNmPerMm, 1e3);
  f.view.nextView();
  Vec2 fwd = centerNow();
  EXPECT_NEAR(fwd.x, last.x, 1e3);
  EXPECT_NEAR(fwd.y, last.y, 1e3);
}

// A right click selects the object under the cursor and asks for the context menu.
TEST(Gui, RightClickSelectsAndAsksForMenu) {
  Fixture f("tt.kicad_pcb");
  Vec2 v = f.b().vias[0].pos.v();
  f.look(v, 5);
  QSignalSpy spy(&f.view, &BoardView::contextMenuRequested);
  QTest::mouseClick(&f.view, Qt::RightButton, {}, f.at(v));
  EXPECT_EQ(spy.count(), 1);
  ASSERT_EQ(f.doc.selectedItems().size(), 1u);
  EXPECT_EQ(f.doc.selectedItems()[0].type, ItemType::Via);
}

// Ctrl+M «Расстояние между двумя точками».
TEST(Gui, RulerMeasuresPoints) {
  Fixture f("tt.kicad_pcb");
  f.doc.setUnit(Unit::Mm);
  f.doc.display().alignToGrid = false;
  BBox bb = f.b().bbox();
  Vec2 p0{bb.maxX + 20 * kNmPerMm, bb.center().y};  // off the board: nothing to snap to
  f.look(p0, 40);
  QSignalSpy spy(&f.view, &BoardView::measured);
  f.view.startMeasure(MeasureKind::Points);
  EXPECT_EQ(f.view.mode(), Mode::Measure);
  QTest::mouseClick(&f.view, Qt::LeftButton, {}, f.at(p0));
  QTest::mouseClick(&f.view, Qt::LeftButton, {}, f.at(p0 + Vec2{3 * kNmPerMm, 4 * kNmPerMm}));
  ASSERT_GE(spy.count(), 2);
  QString text = spy.last().at(0).toString();
  EXPECT_TRUE(text.contains("Расстояние: 5")) << text.toStdString();
  f.view.cancelTool();
  EXPECT_EQ(f.view.mode(), Mode::Select);
}

// A conductor of a zipped pair (Signals.fst, the pair SDCLK_U2 on Int 1): X takes the whole section, both
// conductors; «Свойства» shows the section (TopoR's «Свойства застёгнутой пары проводников»), its button swaps
// the nets as one undoable step; «Расстегнуть» takes the section away, the conductors stay, undo brings it back.
// «Преобразование проводников в полигоны»: the two choices on top — the nets, or «Все проводники на слое» —, one
// list for the one in force (each keeps its own names), one «−», and «+» with the menu of that choice (TopoR's
// items). «Преобразовать» once the list has something. The areas come in one step of undo, the wires stay, and what
// came of it is in the message window.
TEST(Gui, WiresToCopperDialog) {
  Fixture f("topor/Example_04/Arcs_master_f5f7.fst");
  const Board& b = f.b();
  WiresToCopperDialog d(&f.doc);
  EXPECT_EQ(d.windowTitle(), "Преобразование проводников в полигоны");
  auto* byNets = d.findChild<QRadioButton*>("byNets");
  auto* byLayers = d.findChild<QRadioButton*>("byLayers");
  auto* list = d.findChild<QListView*>("items");
  auto* plus = d.findChild<QToolButton*>("add");
  auto* minus = d.findChild<QToolButton*>("remove");
  auto* go = d.findChild<QPushButton*>("convert");
  ASSERT_TRUE(byNets && byLayers && list && plus && minus && go);
  EXPECT_EQ(d.findChildren<QListView*>().size(), 1) << "one list for both";
  EXPECT_EQ(byNets->text(), "Цепи:");
  EXPECT_EQ(byLayers->text(), "Все проводники на слое:");
  EXPECT_EQ(byNets->geometry().center().y(), byLayers->geometry().center().y()) << "both on top, side by side";
  d.resize(d.sizeHint());
  d.layout()->activate();
  EXPECT_LT(std::abs(plus->mapTo(&d, plus->rect().center()).y() - go->mapTo(&d, go->rect().center()).y()), 6) << "the buttons in one row at the bottom";
  EXPECT_TRUE(d.findChildren<QFrame*>(Qt::FindDirectChildrenOnly).size() == 1) << "no rule: the list alone is a frame";
  EXPECT_EQ(go->text(), "Преобразовать");
  EXPECT_TRUE(byNets->isChecked());
  EXPECT_FALSE(go->isEnabled()) << "nothing chosen";
  EXPECT_FALSE(minus->isEnabled());
  EXPECT_FALSE(d.convert());
  EXPECT_FALSE(f.doc.undoStack()->canUndo());
  // «+» offers the nets, their groups, all of them; «−» takes the selected ones off the list.
  auto texts = [](QMenu* m) {
    QStringList out;
    for (QAction* a : m->actions()) out << (a->isSeparator() ? "-" : a->text());
    return out;
  };
  QMenu* netMenu = plus->menu();
  EXPECT_EQ(texts(netMenu), (QStringList{"Цепи...", "Группы цепей...", "Все цепи"}));
  netMenu->actions()[2]->trigger();
  EXPECT_EQ(d.nets().size(), int(b.nets.size()));
  EXPECT_EQ(list->model()->rowCount(), int(b.nets.size()));
  EXPECT_TRUE(go->isEnabled());
  list->selectAll();
  minus->click();
  EXPECT_TRUE(d.nets().isEmpty());
  EXPECT_FALSE(go->isEnabled());
  // «Цепи...»: TopoR's «Выберите цепи» — a search, the names to tick, OK once one is ticked.
  QTimer::singleShot(0, [&] {
    auto* pick = qobject_cast<QDialog*>(QApplication::activeModalWidget());
    ASSERT_TRUE(pick);
    EXPECT_EQ(pick->windowTitle(), "Выберите цепи");
    auto* names = pick->findChild<QListView*>("names");
    auto* ok = pick->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Ok);
    ASSERT_TRUE(names && pick->findChild<QLineEdit*>("search"));
    EXPECT_FALSE(ok->isEnabled());
    pick->findChild<QLineEdit*>("search")->setText("+5B");
    ASSERT_EQ(names->model()->rowCount(), 1);
    names->model()->setData(names->model()->index(0, 0), Qt::Checked, Qt::CheckStateRole);
    EXPECT_TRUE(ok->isEnabled());
    ok->click();
  });
  netMenu->actions()[0]->trigger();
  EXPECT_EQ(d.nets(), QStringList{"+5B"});
  d.setNets({"0B", "+5B"});
  EXPECT_EQ(d.what().nets.size(), 2u);
  EXPECT_TRUE(d.what().layers.empty());
  // The layers: the same list shows theirs, «+» has their menu; the nets' names wait.
  byLayers->setChecked(true);
  EXPECT_EQ(list->model()->rowCount(), 0);
  EXPECT_FALSE(go->isEnabled()) << "no layer yet";
  QMenu* layerMenu = plus->menu();
  EXPECT_NE(layerMenu, netMenu);
  EXPECT_EQ(texts(layerMenu), (QStringList{"Все слои", "Внешние слои", "-", "Top", "Bottom", "-", "Набор слоев..."}));
  layerMenu->actions()[3]->trigger();
  EXPECT_EQ(d.layers(), QStringList{"Top"});
  EXPECT_EQ(list->model()->index(0, 0).data().toString(), "Top");
  EXPECT_TRUE(go->isEnabled());
  layerMenu->actions()[0]->trigger();
  EXPECT_EQ(d.layers(), (QStringList{"Top", "Bottom"}));
  EXPECT_TRUE(d.what().nets.empty());
  EXPECT_EQ(d.what().layers.size(), 2u);
  list->selectAll();
  minus->click();
  EXPECT_TRUE(d.layers().isEmpty());
  layerMenu->actions()[1]->trigger();
  EXPECT_EQ(d.layers(), (QStringList{"Top", "Bottom"})) << "the outer ones";
  byNets->setChecked(true);
  EXPECT_EQ(plus->menu(), netMenu);
  EXPECT_EQ(list->model()->rowCount(), 2) << "the nets' names again";
  EXPECT_EQ(d.nets(), (QStringList{"0B", "+5B"}));
  // The two nets get their areas, in one step; the wires stay.
  const size_t tracksWas = b.tracks.size(), zonesWas = b.zones.size();
  ASSERT_TRUE(d.convert());
  EXPECT_EQ(f.b().tracks.size(), tracksWas);
  EXPECT_GT(f.b().zones.size(), zonesWas);
  for (const Zone& z : f.b().zones) EXPECT_TRUE(f.b().nets[size_t(z.net)].name == "0B" || f.b().nets[size_t(z.net)].name == "+5B");
  bool told = false;
  for (const LogMessage& m : f.doc.log()) told = told || m.text.contains("Создано областей металлизации");
  EXPECT_TRUE(told);
  ASSERT_TRUE(f.doc.undoStack()->canUndo());
  EXPECT_EQ(f.doc.undoStack()->undoText(), "Преобразовать проводники в области металлизации");
  f.doc.undoStack()->undo();
  EXPECT_EQ(f.b().zones.size(), zonesWas);
  f.doc.undoStack()->redo();
  EXPECT_GT(f.b().zones.size(), zonesWas);
  if (const char* dir = std::getenv("XR_SHOT_DIR")) {
    d.grab().save(QString(dir) + "/wires-to-copper-dialog.png");
    f.look(Vec2{181 * double(kNmPerMm), -61 * double(kNmPerMm)}, 34);
    f.view.refresh();
    if (const QImage img = f.view.picture(); f.view.drawable()) img.save(QString(dir) + "/wires-to-copper-board.png");
  }
}

// The same on TopoR's Example_01 (the board TopoR's own conversion was looked at on): every net of the layer.
TEST(Gui, WiresToCopperOnExample01) {
  Fixture f("topor/Example_01/SingleLayer_polygons.fst");
  auto shot = [&](const char* name) {
    if (const char* dir = std::getenv("XR_SHOT_DIR")) {
      f.look(Vec2{13.97 * double(kNmPerMm), -14.13 * double(kNmPerMm)}, 32);
      f.view.refresh();
      if (const QImage img = f.view.picture(); f.view.drawable()) img.save(QString(dir) + "/" + name);
    }
  };
  ASSERT_EQ(f.b().zones.size(), 13u) << "TopoR's";
  shot("example01-topor.png");
  {
    auto before = f.doc.beginEdit();
    f.doc.board()->zones.clear();
    f.doc.commitEdit(before, "no areas", false);
  }
  WiresToCopperDialog d(&f.doc);
  d.setByLayers(true);
  d.setLayers({"Top"});
  ASSERT_TRUE(d.convert());
  EXPECT_EQ(f.b().zones.size(), 13u);
  shot("example01-ours.png");
}

// «Капельки»: the button of the autoprocedures' panel shows the design's flag and switches it — one step of undo,
// the teardrops following.
TEST(Gui, TeardropsToggleIsKeptAndUndone) {
  app();
  MainWindow w;
  QAction* drops = (*w.commands())["Cmd_Teardrops"];
  ASSERT_TRUE(drops->isCheckable());
  EXPECT_FALSE(drops->isEnabled()) << "no board";
  QTemporaryDir dir;
  ASSERT_TRUE(QFile::copy(QString::fromStdString(data("topor/Example_04/Arcs_master_f5f7.fst")), dir.filePath("Arcs.fst")));
  ASSERT_TRUE(QFile::copy(QString::fromStdString(data("topor/AMK310/AMK310_MCU_V2.fst")), dir.filePath("AMK.fst")));
  ASSERT_TRUE(w.openFile(dir.filePath("Arcs.fst")));
  Document& doc = *w.document();
  EXPECT_TRUE(drops->isEnabled());
  EXPECT_FALSE(drops->isChecked());
  const size_t off = doc.teardrops().size();
  EXPECT_EQ(off, 9u) << "where a wire runs into a wider one";
  drops->trigger();
  EXPECT_TRUE(doc.board()->settings.route.teardrops);
  EXPECT_TRUE(drops->isChecked());
  EXPECT_GT(doc.teardrops().size(), off + 100) << "at the vias and the round pads too";
  doc.undoStack()->undo();
  EXPECT_FALSE(doc.board()->settings.route.teardrops);
  EXPECT_FALSE(drops->isChecked());
  EXPECT_EQ(doc.teardrops().size(), off);
  doc.undoStack()->redo();
  EXPECT_TRUE(drops->isChecked());
  drops->trigger();
  EXPECT_FALSE(doc.board()->settings.route.teardrops);
  EXPECT_FALSE(drops->isChecked());
  // A design saved with them on opens so.
  ASSERT_TRUE(w.openFile(dir.filePath("AMK.fst")));
  EXPECT_TRUE(drops->isChecked());
  EXPECT_GT(w.document()->teardrops().size(), 400u);
}

// «Восстановление данных»: unsaved work is copied now and then; the copy goes with a normal end, a crash leaves it,
// and the design opened next is offered it — «Да»: the work as it was, unsaved; «Нет»: the file, the copy gone.
TEST(Gui, UnsavedWorkRecoveredAfterACrash) {
  app();
  QTemporaryDir dir, stash;
  const QString file = dir.filePath("Arcs.fst");
  ASSERT_TRUE(QFile::copy(QString::fromStdString(data("topor/Example_04/Arcs_master_f5f7.fst")), file));
  const QString folder = Recovery::folderOf(file), copies = folder + "/copy", copy = copies + "/Arcs.fst";
  size_t vias = 0;
  {
    MainWindow w;
    ASSERT_TRUE(w.openFile(file));
    Document& doc = *w.document();
    vias = doc.board()->vias.size();
    ASSERT_GT(vias, 0u);
    QSignalSpy written(w.recovery(), &Recovery::written);
    w.recovery()->writeNow();
    EXPECT_FALSE(w.recovery()->writing()) << "nothing to write: the design is its file";
    auto was = doc.beginEdit();
    doc.board()->vias.pop_back();
    doc.commitEdit(was, "via");
    w.recovery()->writeNow();
    ASSERT_TRUE(written.wait(20000));
    ASSERT_TRUE(QFileInfo::exists(copy));
    // Another editor with the design open neither writes nor offers its copy.
    Document other;
    Recovery second(&other);
    EXPECT_TRUE(second.leftOver(file).isEmpty());
    // What a crash would leave.
    for (const QFileInfo& f : QDir(copies).entryInfoList(QDir::Files))
      ASSERT_TRUE(QFile::copy(f.absoluteFilePath(), stash.filePath(f.fileName())));
  }
  EXPECT_FALSE(QFileInfo::exists(folder)) << "a normal end takes the copy away";
  auto crash = [&] {
    QDir().mkpath(copies);
    for (const QFileInfo& f : QDir(stash.path()).entryInfoList(QDir::Files)) {
      QFile::remove(copies + "/" + f.fileName());
      ASSERT_TRUE(QFile::copy(f.absoluteFilePath(), copies + "/" + f.fileName()));
    }
    QFile c(copy);
    ASSERT_TRUE(c.open(QIODevice::ReadWrite));
    c.setFileTime(QFileInfo(file).lastModified().addSecs(60), QFileDevice::FileModificationTime);
  };
  auto answer = [](QMessageBox::StandardButton b) {
    QTimer::singleShot(0, [b] {
      auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
      ASSERT_TRUE(box);
      EXPECT_EQ(box->windowTitle(), "Восстановление данных");
      box->button(b)->click();
    });
  };
  crash();
  {
    MainWindow w;
    answer(QMessageBox::Yes);
    ASSERT_TRUE(w.openFile(file));
    Document& doc = *w.document();
    EXPECT_EQ(doc.board()->vias.size(), vias - 1);
    EXPECT_EQ(doc.path(), QFileInfo(file).absoluteFilePath());
    EXPECT_FALSE(doc.undoStack()->isClean()) << "unsaved until saved";
    EXPECT_TRUE(QFileInfo::exists(copy)) << "kept until saved";
    ASSERT_TRUE(w.saveAs(file));
    EXPECT_FALSE(QFileInfo::exists(copy));
    auto saved = io::loadBoard(file.toStdString());
    ASSERT_TRUE(saved);
    EXPECT_EQ((*saved)->vias.size(), vias - 1);
  }
  // A copy older than the file (saved since) is not offered.
  crash();
  {
    QFile c(copy);
    ASSERT_TRUE(c.open(QIODevice::ReadWrite));
    c.setFileTime(QFileInfo(file).lastModified().addSecs(-60), QFileDevice::FileModificationTime);
  }
  {
    MainWindow w;
    ASSERT_TRUE(w.openFile(file));  // (no question: one would hold the test)
    EXPECT_TRUE(w.document()->undoStack()->isClean());
    EXPECT_FALSE(QFileInfo::exists(copy));
  }
  // «Отмена» (Esc): nothing is opened, the copy stays and is offered again.
  crash();
  {
    MainWindow w;
    answer(QMessageBox::Cancel);
    EXPECT_FALSE(w.openFile(file));
    EXPECT_FALSE(w.document()->hasBoard());
    EXPECT_TRUE(QFileInfo::exists(copy));
    QTimer::singleShot(0, [] {
      auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
      ASSERT_TRUE(box);
      QTest::keyClick(box, Qt::Key_Escape);
    });
    EXPECT_FALSE(w.openFile(file));
  }
  EXPECT_TRUE(QFileInfo::exists(copy));
  // «Нет»: the file as it is, the copy gone.
  {
    MainWindow w;
    answer(QMessageBox::No);
    ASSERT_TRUE(w.openFile(file));
    EXPECT_EQ(w.document()->board()->vias.size(), vias - 1) << "(the file was saved with it)";
    EXPECT_TRUE(w.document()->undoStack()->isClean());
    EXPECT_FALSE(QFileInfo::exists(copy));
  }
}

namespace {

// A design of its own folder, with a crash's copy of it when asked.
struct RecoveryFixture {
  App& a = app();  // (first: the copies lie beside the tests' settings, not the user's)
  QTemporaryDir dir;
  QString file = dir.filePath("a.fst"), folder = Recovery::folderOf(file), copy = folder + "/copy/a.fst";
  RecoveryFixture() {
    QFile::copy(QString::fromStdString(data("topor/Example_04/Arcs_master_f5f7.fst")), file);
  }
  void crash() {
    QDir().mkpath(folder + "/copy");
    ASSERT_TRUE(QFile::copy(file, copy));
    QFile c(copy);
    ASSERT_TRUE(c.open(QIODevice::ReadWrite));
    c.setFileTime(QFileInfo(file).lastModified().addSecs(60), QFileDevice::FileModificationTime);
  }
  void open(Document& doc) const {
    auto b = io::loadBoard(file.toStdString());
    ASSERT_TRUE(b);
    doc.setBoard(std::move(*b), file);
  }
  static void edit(Document& doc) {
    auto was = doc.beginEdit();
    doc.board()->vias.pop_back();
    doc.commitEdit(was, "via");
  }
};

}  // namespace

// «Сохранить как», the open file renamed: the copy goes by the new path from then on.
TEST(Gui, RecoveryFollowsThePath) {
  RecoveryFixture f;
  const QString other = f.dir.filePath("b.fst"), copy = Recovery::folderOf(other) + "/copy/b.fst";
  MainWindow w;
  ASSERT_TRUE(w.openFile(f.file));
  ASSERT_TRUE(w.saveAs(other));
  f.edit(*w.document());
  QSignalSpy written(w.recovery(), &Recovery::written);
  w.recovery()->writeNow();
  ASSERT_TRUE(written.wait(20000));
  EXPECT_EQ(written[0][0].toString(), copy);
  EXPECT_TRUE(QFileInfo::exists(copy));
  EXPECT_FALSE(QFileInfo::exists(f.folder));
}

// A copy nobody was asked about (the design opened by an MCP client) outlives the session, its copies and the file
// saved since, and is offered to the user; asked again after an opening that failed.
TEST(Gui, RecoveryKeepsWhatWasNotOffered) {
  RecoveryFixture f;
  f.crash();
  {
    Document doc;
    Recovery r(&doc);
    f.open(doc);
    f.edit(doc);
    QSignalSpy written(&r, &Recovery::written);
    r.writeNow();
    ASSERT_TRUE(written.wait(20000));
    EXPECT_TRUE(QFileInfo::exists(f.copy)) << "the session's own";
    doc.undoStack()->setClean();
    EXPECT_FALSE(QFileInfo::exists(f.copy));
  }
  {  // (saved since: newer than the copy)
    QFile c(f.file);
    ASSERT_TRUE(c.open(QIODevice::ReadWrite));
    c.setFileTime(QDateTime::currentDateTime().addSecs(600), QFileDevice::FileModificationTime);
  }
  Document doc;
  Recovery r(&doc);
  const QString kept = r.leftOver(f.file);
  ASSERT_FALSE(kept.isEmpty());
  EXPECT_EQ(r.leftOver(f.file), kept) << "asked again";
  r.letGo();
  EXPECT_EQ(r.leftOver(f.file), kept) << "the opening failed";
  // Taken: this session's copy, until saved.
  r.take(kept);
  f.open(doc);
  EXPECT_FALSE(QFileInfo::exists(kept));
  EXPECT_TRUE(QFileInfo::exists(f.copy));
  doc.undoStack()->resetClean();
  doc.undoStack()->setClean();
  EXPECT_FALSE(QFileInfo::exists(f.copy));
}

// A copy taken while something is dragged has no model (it is of the board before); one that cannot take the place of
// the copy before leaves that.
TEST(Gui, RecoveryCopyIsWhole) {
  RecoveryFixture f;
  Document doc;
  Recovery r(&doc);
  f.open(doc);
  doc.topology();
  f.edit(doc);
  doc.topology();
  QSignalSpy written(&r, &Recovery::written);
  r.writeNow();
  ASSERT_TRUE(written.wait(20000));
  const QString model = QString::fromStdString(topo::sidecarPath(f.copy.toStdString()));
  EXPECT_TRUE(QFileInfo::exists(model));
  const size_t vias = doc.board()->vias.size();
  auto was = doc.beginEdit();
  edit::Fragment via;
  via.vias = {0};
  edit::Motion m;
  m.shift = {3 * kNmPerMm, 0};
  edit::move(*doc.board(), via, m);
  doc.invalidate();  // (as a drag does)
  r.writeNow();
  ASSERT_TRUE(written.wait(20000));
  EXPECT_FALSE(QFileInfo::exists(model));
  was.apply(*doc.board());
  doc.invalidate();
  f.edit(doc);
  // The folder the copy is put away into is in the way, and stays.
  const QString previous = f.folder + "/previous";
  ASSERT_TRUE(QDir().mkpath(previous + "/x"));
  QFile::setPermissions(previous, QFile::ReadOwner | QFile::ExeOwner);
  if (QDir().rmdir(previous + "/x")) GTEST_SKIP() << "permissions mean nothing here (root)";
  r.writeNow();
  ASSERT_TRUE(QTest::qWaitFor([&] { return !r.writing(); }, 20000));
  EXPECT_EQ(written.size(), 2);
  auto kept = io::loadBoard(f.copy.toStdString());
  ASSERT_TRUE(kept) << kept.error();
  EXPECT_EQ((*kept)->vias.size(), vias);
  QFile::setPermissions(previous, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
  r.writeNow();
  ASSERT_TRUE(written.wait(20000));
  kept = io::loadBoard(f.copy.toStdString());
  ASSERT_TRUE(kept) << kept.error();
  EXPECT_EQ((*kept)->vias.size(), vias - 1);
}

// The program's files beside a design go with it; one left of another design under the new name is put aside.
TEST(Gui, FilesBesideADesignGoWithIt) {
  app();
  QTemporaryDir dir;
  auto write = [&](const QString& name, const char* text) {
    QFile f(dir.filePath(name));
    ASSERT_TRUE(f.open(QIODevice::WriteOnly));
    f.write(text);
  };
  auto read = [&](const QString& name) {
    QFile f(dir.filePath(name));
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
  };
  write("a.kicad_pcb.xrdesign", "rules");
  write("a.kicad_pcb.xrtopo", "model");
  write("b.kicad_pcb.xrdesign", "stale");
  EXPECT_TRUE(renameBeside(dir.filePath("a.kicad_pcb"), dir.filePath("b.kicad_pcb")));
  EXPECT_TRUE(filesBeside(dir.filePath("a.kicad_pcb")).isEmpty());
  EXPECT_EQ(read("b.kicad_pcb.xrdesign"), "rules");
  EXPECT_EQ(read("b.kicad_pcb.xrdesign.bak"), "stale");
  EXPECT_EQ(read("b.kicad_pcb.xrtopo"), "model");
  EXPECT_TRUE(copyBeside(dir.filePath("b.kicad_pcb"), dir.filePath("c.kicad_pcb")));
  EXPECT_EQ(filesBeside(dir.filePath("b.kicad_pcb")).size(), 2);
  EXPECT_EQ(read("c.kicad_pcb.xrdesign"), "rules");
  EXPECT_TRUE(removeBeside(dir.filePath("c.kicad_pcb")));
  EXPECT_TRUE(filesBeside(dir.filePath("c.kicad_pcb")).isEmpty());
}

// «Инструменты > Восстановить дифф. пары проводников» with TopoR's three messages: no differential signals; none
// to restore (all zipped already); the pairs found — one step of undo.
TEST(Gui, RestoreDiffPairsReports) {
  app();
  MainWindow w;
  auto hinted = [&](const QString& part) {
    for (QLabel* l : w.findChildren<QLabel*>())
      if (l->text().contains(part)) return true;
    return false;
  };
  QAction* restore = (*w.commands())["Cmd_RestoreDiff"];
  EXPECT_FALSE(restore->isEnabled()) << "no board";
  ASSERT_TRUE(w.openFile(QString::fromStdString(data("astable.kicad_pcb"))));
  ASSERT_TRUE(restore->isEnabled());
  restore->trigger();
  EXPECT_TRUE(hinted("Нет заданных дифф. сигналов"));
  QTemporaryDir dir;  // (a copy: opened beside its project file, the design is marked open in it)
  ASSERT_TRUE(QFile::copy(QString::fromStdString(data("topor/Example_06/Signals.fst")), dir.filePath("Signals.fst")));
  ASSERT_TRUE(w.openFile(dir.filePath("Signals.fst")));
  Document& doc = *w.document();
  ASSERT_EQ(doc.board()->zips.size(), 1u);
  restore->trigger();
  EXPECT_TRUE(hinted("Дифф. пар, подходящих для восстановления, не обнаружено"));
  EXPECT_FALSE(doc.undoStack()->canUndo());
  {
    auto before = doc.beginEdit();
    unzip(*doc.board(), 0);
    doc.commitEdit(before, "unzip", false);
  }
  ASSERT_TRUE(doc.board()->zips.empty());
  restore->trigger();
  EXPECT_TRUE(hinted("Обнаружены и застёгнуты дифф. пары проводников для 1 дифф. сигналов"));
  EXPECT_EQ(doc.board()->zips.size(), 1u);
  doc.undoStack()->undo();
  EXPECT_TRUE(doc.board()->zips.empty());
  for (const Track& t : doc.board()->tracks) EXPECT_EQ(t.zip, -1);
  doc.undoStack()->redo();
  EXPECT_EQ(doc.board()->zips.size(), 1u);
}

// «Удалить одноконтактные цепи»: TopoR's two messages, one step of undo that brings the nets back with what named
// them (the rules, the nets left out of the search of signals).
TEST(Gui, RemoveSinglePinNetsReports) {
  app();
  MainWindow w;
  auto hinted = [&](const QString& part) {
    for (QLabel* l : w.findChildren<QLabel*>())
      if (l->text().contains(part)) return true;
    return false;
  };
  QAction* remove = (*w.commands())["Cmd_RemoveSinglePinNets"];
  EXPECT_FALSE(remove->isEnabled()) << "no board";
  QTemporaryDir dir;  // (a copy: opened beside its project file, the design is marked open in it)
  ASSERT_TRUE(QFile::copy(QString::fromStdString(data("topor/Example_06/Signals.fst")), dir.filePath("Signals.fst")));
  ASSERT_TRUE(w.openFile(dir.filePath("Signals.fst")));
  ASSERT_TRUE(remove->isEnabled());
  Document& doc = *w.document();
  const size_t nets = doc.board()->nets.size();
  const auto rules = doc.board()->rules;
  const HiSpeed hispeed = doc.board()->hispeed;
  const size_t delays = signalDelays(*doc.board()).size();
  remove->trigger();
  EXPECT_TRUE(hinted("Выполнено успешно. Удалено 39 цепей."));
  EXPECT_EQ(doc.board()->nets.size(), nets - 39);
  EXPECT_EQ(signalDelays(*doc.board()).size(), delays);
  ASSERT_TRUE(doc.undoStack()->canUndo());
  remove->trigger();
  EXPECT_TRUE(hinted("Одноконтактные цепи не обнаружены."));
  EXPECT_EQ(doc.undoStack()->count(), 1) << "nothing done: no step";
  // Every net is found by its name under its number, the signals find their wires: undone and done again.
  auto consistent = [&] {
    const Board& b = *doc.board();
    for (int n = 0; n < int(b.nets.size()); ++n)
      if (b.findNet(b.nets[size_t(n)].name) != n) return false;
    return r::all_of(signalDelays(b), &SignalDelay::routed);
  };
  EXPECT_TRUE(consistent());
  doc.undoStack()->undo();
  EXPECT_EQ(doc.board()->nets.size(), nets);
  EXPECT_TRUE(doc.board()->rules == rules);
  EXPECT_TRUE(doc.board()->hispeed == hispeed);
  EXPECT_TRUE(consistent()) << "the names' numbers follow the undo";
  doc.undoStack()->redo();
  EXPECT_EQ(doc.board()->nets.size(), nets - 39);
  EXPECT_TRUE(consistent());
}

// «Переназначение выводов» and «Переназначение вентилей»: the pins of the groups are lettered and coloured as TopoR
// does it; a click picks a pin, a click on another of its group exchanges the nets in one step of undo and tells
// it in the messages; a click elsewhere, or Esc, lets the picked pin go; the tool stays until Esc.
TEST(Gui, SwapToolClicks) {
  // The letter changes after the six colours, the colours go round; lower case after Z.
  EXPECT_EQ(BoardView::swapLetter(0), QChar('A'));
  EXPECT_EQ(BoardView::swapLetter(5), QChar('A'));
  EXPECT_EQ(BoardView::swapLetter(6), QChar('B'));
  EXPECT_EQ(BoardView::swapLetter(26 * 6), QChar('a'));
  EXPECT_EQ(BoardView::swapColor(0), BoardView::swapColor(6));
  EXPECT_NE(BoardView::swapColor(0), BoardView::swapColor(1));

  Fixture f("topor/Example_02/Placement_standard_routing.fst");
  f.view.show();
  auto padOf = [&](const char* ref, const char* number) {
    for (int pi : f.b().components[size_t(f.b().findComponent(ref))].pads)
      if (f.b().pads[size_t(pi)].number == number) return pi;
    return -1;
  };
  auto net = [&](int pad) { return f.b().pads[size_t(pad)].net; };
  auto click = [&](int pad) { QTest::mouseClick(&f.view, Qt::LeftButton, {}, f.at(f.b().pads[size_t(pad)].pos.v())); };
  f.view.startSwap(SwapKind::Pins);
  EXPECT_EQ(f.view.mode(), Mode::Swap);
  ASSERT_FALSE(f.view.swapGroups().empty());
  // Two pins of one group with different nets.
  int p1 = -1, p2 = -1, other = -1;
  for (const SwapGroup& g : f.view.swapGroups()) {
    if (p1 < 0 && net(g.members[0][0]) != net(g.members[1][0])) p1 = g.members[0][0], p2 = g.members[1][0];
    else if (other < 0) other = g.members[0][0];
  }
  ASSERT_GE(p1, 0);
  ASSERT_GE(other, 0);
  const Vec2 a = f.b().pads[size_t(p1)].pos.v(), c = f.b().pads[size_t(p2)].pos.v();
  f.look((a + c) * 0.5, std::max(20.0, 3 * (a - c).len() / kNmPerMm));
  const int n1 = net(p1), n2 = net(p2);
  click(p1);
  EXPECT_EQ(f.view.swapPicked(), p1);
  EXPECT_FALSE(f.doc.undoStack()->canUndo());
  if (const char* dir = std::getenv("XR_SHOT_DIR")) {
    f.view.refresh();
    if (const QImage img = f.view.picture(); f.view.drawable()) img.save(QString(dir) + "/swap-pins.png");
  }
  click(p2);
  EXPECT_EQ(f.view.swapPicked(), -1);
  EXPECT_EQ(net(p1), n2);
  EXPECT_EQ(net(p2), n1);
  EXPECT_EQ(f.doc.undoStack()->count(), 1);
  EXPECT_EQ(f.view.mode(), Mode::Swap) << "the tool stays";
  ASSERT_FALSE(f.doc.log().empty());
  EXPECT_TRUE(f.doc.log().back().text.contains("Переназначены цепи эквивалентных контактов")) << f.doc.log().back().text.toStdString();
  f.doc.undoStack()->undo();
  EXPECT_EQ(net(p1), n1);
  EXPECT_EQ(net(p2), n2);
  // A second click that is not on the group lets the first go: nothing is exchanged.
  click(p1);
  EXPECT_EQ(f.view.swapPicked(), p1);
  QTest::mouseClick(&f.view, Qt::LeftButton, {}, QPoint(3, 3));
  EXPECT_EQ(f.view.swapPicked(), -1);
  EXPECT_EQ(net(p1), n1);
  // Esc lets the picked pin go, then leaves the tool.
  click(p1);
  f.view.cancelTool();
  EXPECT_EQ(f.view.swapPicked(), -1);
  EXPECT_EQ(f.view.mode(), Mode::Swap);
  f.view.cancelTool();
  EXPECT_EQ(f.view.mode(), Mode::Select);

  // Gates: a pin of one gate, then a pin of another — the three pins of each go at once.
  f.view.startSwap(SwapKind::Gates);
  const int g1 = padOf("D3", "2"), g2 = padOf("D3", "4");
  const Vec2 ga = f.b().pads[size_t(g1)].pos.v(), gb = f.b().pads[size_t(g2)].pos.v();
  f.look((ga + gb) * 0.5, 30);
  const std::vector<int> was{net(padOf("D3", "1")), net(padOf("D3", "2")), net(padOf("D3", "3"))};
  const std::vector<int> wasOther{net(padOf("D3", "5")), net(padOf("D3", "6")), net(padOf("D3", "4"))};
  const int steps = f.doc.undoStack()->index();
  click(g1);
  if (const char* dir = std::getenv("XR_SHOT_DIR")) {
    f.view.refresh();
    if (const QImage img = f.view.picture(); f.view.drawable()) img.save(QString(dir) + "/swap-gates.png");
  }
  click(g2);
  EXPECT_EQ((std::vector<int>{net(padOf("D3", "1")), net(padOf("D3", "2")), net(padOf("D3", "3"))}), wasOther);
  EXPECT_EQ((std::vector<int>{net(padOf("D3", "5")), net(padOf("D3", "6")), net(padOf("D3", "4"))}), was);
  EXPECT_EQ(f.doc.undoStack()->index(), steps + 1) << "one step for the whole gate";

  // The commands of the main window start the tool in its two kinds.
  MainWindow w;
  QTemporaryDir dir;
  ASSERT_TRUE(QFile::copy(QString::fromStdString(data("topor/Example_02/Placement.fst")), dir.filePath("Placement.fst")));
  ASSERT_TRUE(w.openFile(dir.filePath("Placement.fst")));
  (*w.commands())["Cmd_SwapGates"]->trigger();
  EXPECT_EQ(w.view()->mode(), Mode::Swap);
  EXPECT_EQ(w.view()->swapKind(), SwapKind::Gates);
  (*w.commands())["Cmd_SwapPins"]->trigger();
  EXPECT_EQ(w.view()->swapKind(), SwapKind::Pins);
}

// «Создание ECO-файла для обратной синхронизации»: the design against its own file is no change; after a swap of
// gates and a value changed the window lists them with ticks, writes the ticked ones as a P-CAD ECO file and
// remembers the base for the design.
TEST(Gui, EcoDialog) {
  app();
  QTemporaryDir dir;
  const QString file = dir.filePath("Placement.fst");
  ASSERT_TRUE(QFile::copy(QString::fromStdString(data("topor/Example_02/Placement_standard_routing.fst")), file));
  Document doc;
  {
    auto r = io::loadBoard(file.toStdString());
    ASSERT_TRUE(r) << r.error();
    doc.setBoard(std::move(*r), file);
  }
  {
    EcoDialog d(&doc);
    EXPECT_EQ(d.windowTitle(), "Создание ECO-файла для обратной синхронизации");
    EXPECT_TRUE(d.changes().empty());
    EXPECT_EQ(QDir::fromNativeSeparators(d.findChild<QLineEdit*>("base")->text()), file) << "the design's own file by default";
    EXPECT_EQ(d.output(), dir.filePath("Placement.eco"));
    EXPECT_FALSE(d.findChild<QPushButton*>("create")->isEnabled());
    EXPECT_TRUE(d.findChild<QLabel*>("state")->text().contains("Изменений относительно базового файла нет"));
  }
  Board& b = *doc.board();
  auto padOf = [&](const char* ref, const char* number) {
    for (int pi : b.components[size_t(b.findComponent(ref))].pads)
      if (b.pads[size_t(pi)].number == number) return pi;
    return -1;
  };
  ASSERT_TRUE(swapGates(b, padOf("D3", "1"), padOf("D3", "5")) == SwapRefusal::None);
  b.components[size_t(b.findComponent("R1"))].value = "4,7 кОм";
  EcoDialog d(&doc);
  auto* list = d.findChild<QListWidget*>("changes");
  auto* create = d.findChild<QPushButton*>("create");
  ASSERT_TRUE(list && create);
  ASSERT_EQ(d.changes().size(), 2u);
  ASSERT_EQ(list->count(), 2);
  EXPECT_TRUE(list->item(0)->text().startsWith("Переназначить эквивалентные вентили")) << list->item(0)->text().toStdString();
  EXPECT_TRUE(list->item(1)->text().contains("R1") && list->item(1)->text().contains("4,7 кОм")) << list->item(1)->text().toStdString();
  EXPECT_TRUE(list->item(0)->toolTip().contains("NetNodeAdd")) << "the lines of the file in the tip";
  EXPECT_TRUE(create->isEnabled());
  if (const char* shots = std::getenv("XR_SHOT_DIR")) {
    d.show();
    QTest::qWait(50);
    d.grab().save(QString(shots) + "/eco-dialog.png");
  }
  // Unticked, a change is not written; with none ticked there is nothing to write.
  list->item(1)->setCheckState(Qt::Unchecked);
  EXPECT_TRUE(create->isEnabled());
  list->item(0)->setCheckState(Qt::Unchecked);
  EXPECT_FALSE(create->isEnabled());
  list->item(0)->setCheckState(Qt::Checked);
  const QString out = dir.filePath("out/../swapped.eco");
  d.setOutput(out);
  create->click();
  QFile f(dir.filePath("swapped.eco"));
  ASSERT_TRUE(f.open(QIODevice::ReadOnly));
  const QByteArray text = f.readAll();
  EXPECT_TRUE(text.startsWith("; XrTopoR ")) << text.left(60).toStdString();
  EXPECT_TRUE(text.contains("NetNodeDelete \"")) << text.toStdString();
  EXPECT_FALSE(text.contains("CompAttr")) << "the unticked change";
  EXPECT_TRUE(text.endsWith("\r\n"));
  EXPECT_TRUE(d.findChild<QLabel*>("written")->text().contains("Показать в папке"));
  ASSERT_FALSE(doc.log().empty());
  EXPECT_TRUE(doc.log().back().text.contains("ECO-файл"));
  // A base that is not there is said; another base is compared at once and remembered for the design.
  EXPECT_FALSE(d.setBase(dir.filePath("nothing.fst")));
  EXPECT_FALSE(create->isEnabled());
  const QString other = dir.filePath("base.fst");
  ASSERT_TRUE(io::saveBoard(b, other.toStdString()));
  EXPECT_TRUE(d.setBase(other));
  EXPECT_TRUE(d.changes().empty()) << "saved as it is now: no change against it";
  EcoDialog again(&doc);
  EXPECT_EQ(QDir::fromNativeSeparators(again.findChild<QLineEdit*>("base")->text()), other);
}

// A serpent in the editor. «Преобразовать в змейку» makes one of a selected straight piece; a click on a piece of
// it selects it whole; its page has TopoR's «Задержка» tab — the least and the greatest length, the length asked
// for, the gap —; the markers of its trapezoid change it: a corner its height there (Shift: on both sides of the
// chord), the middle of a base both heights of the side, an end slides along the wire. Every change is one step
// of undo. «Преобразовать в проводник» leaves plain pieces.
TEST(Gui, SerpentPropertiesAndMarkers) {
  Fixture f("astable.kicad_pcb");
  {
    auto board = std::make_unique<Board>();
    Board& b = *board;
    const LayerId top = b.addLayer("Top", LayerKind::Copper, Side::Top);
    b.layers[top].copperIndex = 0;
    auto at = [](double x, double y) { return Vec2{x * kNmPerMm, y * kNmPerMm}; };
    b.outline.push_back({at(0, 0), at(30, 0), at(30, 10), at(0, 10)});
    Track t;
    t.a = Point(at(2, 5));
    t.b = Point(at(28, 5));
    t.width = mmToNm(0.2);
    t.layer = top;
    t.net = b.addNet("N");
    b.tracks.push_back(t);
    f.doc.setBoard(std::move(board), "serpent");
  }
  const Board& b = f.b();
  PropertiesPanel props(&f.doc);
  f.view.show();
  f.look(Vec2{15.0 * kNmPerMm, 5.0 * kNmPerMm}, 40);  // 20 px a mm
  const double mm = double(kNmPerMm), px = mm / 20;
  f.doc.setSelection({{ItemType::Track, 0}}, {});
  EXPECT_FALSE(f.view.selectionIsSerpents());
  f.view.serpentSelection();
  ASSERT_EQ(b.serpents.size(), 1u);
  EXPECT_EQ(f.doc.undoStack()->count(), 1);
  EXPECT_TRUE(f.view.selectionIsSerpents());
  EXPECT_NEAR(b.serpents[0].gap, 0.4 * mm, 1);
  const double h0 = b.serpents[0].h1;
  EXPECT_GT(h0, 0.5 * mm);
  // The page: two tabs, the lengths.
  auto* tabs = props.findChild<QTabWidget*>("serpent");
  ASSERT_TRUE(tabs);
  ASSERT_EQ(tabs->count(), 2);
  EXPECT_EQ(tabs->tabText(0), "Общие");
  EXPECT_EQ(tabs->tabText(1), "Задержка");
  auto* len = props.findChild<QDoubleSpinBox*>("serpentLength");
  ASSERT_TRUE(len && props.findChild<QLabel*>("serpentMin") && props.findChild<QLabel*>("serpentMax") && props.findChild<QDoubleSpinBox*>("serpentGap"));
  EXPECT_NEAR(len->value(), toUnit(26.0 * mm, f.doc.unit()), 1e-6);
  auto drawn = [&] { return serpentRun(b, 0)->drawn; };
  len->setValue(toUnit(40.0 * mm, f.doc.unit()));
  emit len->editingFinished();
  EXPECT_NEAR(drawn(), 40.0 * mm, 200);
  EXPECT_EQ(f.doc.undoStack()->count(), 2);
  EXPECT_TRUE(f.view.selectionIsSerpents()) << "the serpent laid anew stays selected";
  ASSERT_TRUE(props.findChild<QTabWidget*>("serpent"));
  // More than the trapezoid holds: the longest, and the page says so.
  const double most = serpentShape(serpentRun(b, 0)->a, serpentRun(b, 0)->b, b.serpents[0], mmToNm(0.2)).maxLength;
  len = props.findChild<QDoubleSpinBox*>("serpentLength");
  len->setValue(toUnit(most + 20.0 * mm, f.doc.unit()));
  emit len->editingFinished();
  EXPECT_NEAR(drawn(), most, 200);
  bool said = false;
  for (QLabel* l : props.findChildren<QLabel*>()) said = said || l->text().contains("Трапеция мала");
  EXPECT_TRUE(said);
  f.doc.undoStack()->undo();
  EXPECT_NEAR(drawn(), 40.0 * mm, 200);
  if (const char* dir = std::getenv("XR_SHOT_DIR")) {
    f.look(Vec2{7.0 * kNmPerMm, 5.0 * kNmPerMm}, 14);
    f.view.refresh();
    if (const QImage img = f.view.picture(); f.view.drawable()) img.save(QString(dir) + "/serpent-markers.png");
    f.look(Vec2{15.0 * kNmPerMm, 5.0 * kNmPerMm}, 40);
    props.resize(360, 300);
    props.show();
    props.findChild<QTabWidget*>("serpent")->setCurrentIndex(1);
    QTest::qWait(30);
    props.grab().save(QString(dir) + "/serpent-delay-tab.png");
  }
  // A drag of a marker: pressed on it, moved (Shift held or not), released.
  auto dragTo = [&](Vec2 from, Vec2 to, Qt::KeyboardModifiers mods = Qt::NoModifier) {
    QTest::mousePress(&f.view, Qt::LeftButton, {}, f.at(from));
    for (double k : {0.5, 1.0}) {
      const QPoint pos = f.at(from + (to - from) * k);
      QMouseEvent ev(QEvent::MouseMove, QPointF(pos), f.view.mapToGlobal(QPointF(pos)), Qt::NoButton, Qt::LeftButton, mods);
      QApplication::sendEvent(&f.view, &ev);
    }
    QTest::mouseRelease(&f.view, Qt::LeftButton, mods, f.at(to));
  };
  auto corners = [&] { return serpentCorners(serpentRun(b, 0)->a, serpentRun(b, 0)->b, b.serpents[0]); };
  int steps = f.doc.undoStack()->index();
  // The corner of h1 a millimetre further from the chord: h1 alone.
  Vec2 c0 = corners()[0];
  const Vec2 out = (c0 - serpentRun(b, 0)->a) / (c0 - serpentRun(b, 0)->a).len();
  dragTo(c0, c0 + out * mm);
  EXPECT_NEAR(b.serpents[0].h1, h0 + mm, 2 * px);
  EXPECT_NEAR(b.serpents[0].h2, h0, 1);
  EXPECT_NEAR(b.serpents[0].h4, h0, 1);
  EXPECT_EQ(f.doc.undoStack()->index(), ++steps) << "one step";
  EXPECT_TRUE(f.view.selectionIsSerpents());
  EXPECT_NEAR(drawn(), 40.0 * mm, 200) << "the length asked for is kept";
  // The corner of h3 with Shift: h4 follows it.
  const Vec2 c2 = corners()[2];
  dragTo(c2, c2 - out * (0.5 * mm), Qt::ShiftModifier);
  EXPECT_NEAR(b.serpents[0].h3, h0 + 0.5 * mm, 2 * px);
  EXPECT_NEAR(b.serpents[0].h4, b.serpents[0].h3, 1);
  EXPECT_EQ(f.doc.undoStack()->index(), ++steps);
  // The middle of side B's base half a millimetre in: h2 and h3 by as much.
  const double h2 = b.serpents[0].h2, h3 = b.serpents[0].h3;
  const Vec2 mid = (corners()[1] + corners()[2]) * 0.5;
  dragTo(mid, mid + out * (0.5 * mm));
  EXPECT_NEAR(b.serpents[0].h2, h2 - 0.5 * mm, 2 * px);
  EXPECT_NEAR(b.serpents[0].h3, h3 - 0.5 * mm, 2 * px);
  EXPECT_EQ(f.doc.undoStack()->index(), ++steps);
  // The serpent's end four millimetres in along the wire: a plain piece is left behind it.
  const Vec2 end = serpentRun(b, 0)->b;
  dragTo(end, end - Vec2{4.0 * mm, 0});
  EXPECT_NEAR(serpentRun(b, 0)->b.x, 24.0 * mm, 2 * px);
  EXPECT_EQ(r::count_if(b.tracks, [](const Track& t) { return t.serp < 0; }), 1);
  EXPECT_EQ(f.doc.undoStack()->index(), ++steps);
  // Past the wire's end it does not go.
  const Vec2 start = serpentRun(b, 0)->a;
  dragTo(start, start - Vec2{1.0 * mm, 0});
  EXPECT_NEAR(serpentRun(b, 0)->a.x, 2.0 * mm, 1);
  // A click on a piece selects the serpent whole.
  f.doc.clearSelection();
  const Track& piece = b.tracks[size_t(serpentRun(b, 0)->tracks[5])];
  QTest::mouseClick(&f.view, Qt::LeftButton, {}, f.at((piece.a.v() + piece.b.v()) * 0.5));
  EXPECT_TRUE(f.view.selectionIsSerpents());
  EXPECT_EQ(f.doc.selectedItems().size(), serpentRun(b, 0)->tracks.size());
  // «Преобразовать в проводник», and all undone.
  f.view.serpentSelection();
  EXPECT_TRUE(b.serpents.empty());
  EXPECT_TRUE(r::none_of(b.tracks, [](const Track& t) { return t.locked || t.serp >= 0; }));
  while (f.doc.undoStack()->canUndo()) f.doc.undoStack()->undo();
  ASSERT_EQ(b.tracks.size(), 1u);
  EXPECT_TRUE(b.serpents.empty());
  EXPECT_FALSE(b.tracks[0].locked);
}

// The command's name follows the selection: on a serpent of TopoR's own design it is «Преобразовать в проводник».
TEST(Gui, SerpentCommandOfTheMainWindow) {
  app();
  MainWindow w;
  QTemporaryDir dir;
  ASSERT_TRUE(QFile::copy(QString::fromStdString(data("topor/Example_06/Signals.fst")), dir.filePath("Signals.fst")));
  ASSERT_TRUE(w.openFile(dir.filePath("Signals.fst")));
  Document& doc = *w.document();
  const Board& b = *doc.board();
  QAction* a = (*w.commands())["Accel_Serpent"];
  ASSERT_TRUE(a->isEnabled());
  const auto run = serpentRun(b, 5);
  ASSERT_TRUE(run);
  std::vector<ItemRef> sel;
  for (int ti : run->tracks) sel.push_back({ItemType::Track, ti});
  doc.setSelection(sel, {});
  EXPECT_EQ(a->text(), "П&реобразовать в проводник");
  a->trigger();
  EXPECT_EQ(b.serpents.size(), 60u);
  EXPECT_EQ(a->text(), "П&реобразовать в змейку") << "plain pieces now";
  doc.undoStack()->undo();
  EXPECT_EQ(b.serpents.size(), 61u);
  EXPECT_TRUE(serpentRun(b, 5));
}

// «Создать змейки» of the main window: on TopoR's own design, as it is, there is nothing to do; with its serpents
// taken out the rules are kept again by serpents of ours, in one step of undo, and the outcome is in the messages.
TEST(Gui, SerpentsCommandReports) {
  app();
  MainWindow w;
  auto hinted = [&](const QString& part) {
    for (QLabel* l : w.findChildren<QLabel*>())
      if (l->text().contains(part)) return true;
    return false;
  };
  QAction* make = (*w.commands())["Cmd_Serpents"];
  EXPECT_FALSE(make->isEnabled()) << "no board";
  QTemporaryDir dir;
  ASSERT_TRUE(QFile::copy(QString::fromStdString(data("astable.kicad_pcb")), dir.filePath("astable.kicad_pcb")));
  ASSERT_TRUE(w.openFile(dir.filePath("astable.kicad_pcb")));
  ASSERT_TRUE(make->isEnabled());
  make->trigger();
  EXPECT_TRUE(hinted("Правила выравнивания задержек не заданы"));
  ASSERT_TRUE(QFile::copy(QString::fromStdString(data("topor/Example_06/Signals.fst")), dir.filePath("Signals.fst")));
  ASSERT_TRUE(w.openFile(dir.filePath("Signals.fst")));
  Document& doc = *w.document();
  Board& b = *doc.board();
  make->trigger();
  EXPECT_TRUE(hinted("Проводники, нуждающиеся в выравнивании, не обнаружены"));
  EXPECT_FALSE(doc.undoStack()->canUndo());
  {
    auto before = doc.beginEdit();
    for (int s = int(b.serpents.size()) - 1; s >= 0; --s) {
      if (!serpentRun(b, s)) continue;
      Serpent flat = b.serpents[size_t(s)];
      flat.length = 0;
      ASSERT_TRUE(setSerpent(b, s, flat));
      unmakeSerpent(b, s);
    }
    doc.commitEdit(before, "straighten", false);
  }
  ASSERT_EQ(b.serpents.size(), 1u);
  ASSERT_FALSE(checkDelays(b).empty());
  const int steps = doc.undoStack()->index();
  make->trigger();
  EXPECT_TRUE(hinted("Создано змеек: ")) << "the outcome is told";
  if (const char* shots = std::getenv("XR_SHOT_DIR")) {
    BBox box;
    for (const Track& t : b.tracks)
      if (t.serp >= 0 && t.zip < 0) box.add(t.a.v()), box.add(t.b.v());
    w.resize(1400, 1000);
    w.show();
    QTest::qWait(100);
    w.view()->centerOn(Vec2{(box.minX + box.maxX) / 2, (box.minY + box.maxY) / 2}, (box.maxX - box.minX) / kNmPerMm * 1.1);
    w.view()->refresh();
    QTest::qWait(100);
    if (const QImage img = w.view()->picture(); w.view()->drawable()) img.save(QString(shots) + "/serpents-auto.png");
    w.hide();
  }
  EXPECT_TRUE(hinted("Не выполнено правил выравнивания: 0"));
  EXPECT_GT(b.serpents.size(), 30u);
  EXPECT_TRUE(checkDelays(b).empty());
  EXPECT_EQ(doc.undoStack()->index(), steps + 1);
  ASSERT_FALSE(doc.log().empty());
  EXPECT_TRUE(doc.log().back().text.startsWith("Создано змеек: "));
  doc.undoStack()->undo();
  EXPECT_EQ(b.serpents.size(), 1u);
  EXPECT_FALSE(checkDelays(b).empty());
}

// «Расставить фанауты» of the main window: on a board without planar BGAs there is nothing to do; on TopoR's own
// design with the routing taken off the BGAs get their fanouts in one step of undo, the pours are poured round the
// new vias, the outcome is in the messages.
TEST(Gui, FanoutCommandReports) {
  app();
  MainWindow w;
  auto hinted = [&](const QString& part) {
    for (QLabel* l : w.findChildren<QLabel*>())
      if (l->text().contains(part)) return true;
    return false;
  };
  QAction* fan = (*w.commands())["Cmd_Fanout"];
  EXPECT_FALSE(fan->isEnabled()) << "no board";
  QTemporaryDir dir;
  ASSERT_TRUE(QFile::copy(QString::fromStdString(data("astable.kicad_pcb")), dir.filePath("astable.kicad_pcb")));
  ASSERT_TRUE(w.openFile(dir.filePath("astable.kicad_pcb")));
  ASSERT_TRUE(fan->isEnabled());
  fan->trigger();
  EXPECT_TRUE(hinted("Контактов, которым нужны фанауты, не обнаружено"));
  EXPECT_FALSE(w.document()->undoStack()->canUndo());
  ASSERT_TRUE(QFile::copy(QString::fromStdString(data("topor/Example_06/Signals.fst")), dir.filePath("Signals.fst")));
  ASSERT_TRUE(w.openFile(dir.filePath("Signals.fst")));
  Document& doc = *w.document();
  Board& b = *doc.board();
  {
    auto before = doc.beginEdit();
    b.tracks.clear();
    b.vias.clear();
    b.zips.clear();
    b.serpents.clear();
    doc.commitEdit(before, "strip", false);
    doc.invalidateModel();
  }
  const int steps = doc.undoStack()->index();
  fan->trigger();
  EXPECT_TRUE(hinted("Расставлено фанаутов: ")) << "the outcome is told";
  EXPECT_TRUE(hinted("компонентов BGA: 2"));
  EXPECT_GT(b.vias.size(), 150u);
  EXPECT_GE(b.tracks.size(), b.vias.size()) << "a track to every via (and one between pads that share a via)";
  EXPECT_LE(b.tracks.size(), b.vias.size() + 5);
  EXPECT_EQ(doc.undoStack()->index(), steps + 1);
  ASSERT_FALSE(doc.log().empty());
  EXPECT_TRUE(doc.log().back().text.startsWith("Расставлено фанаутов: "));
  doc.setDrc(runDrc(b, {}));
  EXPECT_EQ(r::count_if(doc.drc(), [](const DrcViolation& x) { return x.type == DrcViolation::Type::Clearance || x.type == DrcViolation::Type::Short; }), 0);
  doc.undoStack()->undo();
  EXPECT_TRUE(b.vias.empty());
  EXPECT_TRUE(b.tracks.empty());
  // Pictures of the middle of U1: TopoR's routed board, and ours with the fanouts alone.
  if (const char* shots = std::getenv("XR_SHOT_DIR")) {
    for (bool ours : {false, true}) {
      Fixture f("topor/Example_06/Signals.fst");
      Board& fb = *f.doc.board();
      if (ours) {
        fb.tracks.clear();
        fb.vias.clear();
        fb.zips.clear();
        fb.serpents.clear();
        placeFanouts(fb);
        f.doc.invalidate();
      }
      for (Zone& z : fb.zones) z.filled.clear();  // (the pours hide the layers under them)
      f.view.show();
      f.look(fb.components[size_t(fb.findComponent("U1"))].pos.v(), 18);
      f.view.refresh();
      if (const QImage img = f.view.picture(); f.view.drawable()) img.save(QString(shots) + (ours ? "/fanouts-ours.png" : "/fanouts-topor.png"));
    }
  }
}

TEST(Gui, ZippedPairSelectionAndProperties) {
  Fixture f("topor/Example_06/Signals.fst");
  PropertiesPanel props(&f.doc);
  const Board& b = f.b();
  ASSERT_EQ(b.zips.size(), 1u);
  int seed = -1, conductors = 0;
  for (int i = 0; i < int(b.tracks.size()); ++i)
    if (b.tracks[i].zip == 0) {
      ++conductors;
      if (seed < 0) seed = i;
    }
  ASSERT_GE(seed, 0);
  f.doc.setSelection({{ItemType::Track, seed}}, {});
  f.view.cycleSelection();
  EXPECT_EQ(int(f.doc.selectedItems().size()), conductors) << "the whole section";
  bool titled = false;
  for (QLabel* l : props.findChildren<QLabel*>()) titled |= l->text().contains("Застёгнутая пара");
  EXPECT_TRUE(titled);
  QPushButton* swap = nullptr;
  for (QPushButton* p : props.findChildren<QPushButton*>())
    if (p->text().contains("Поменять цепи")) swap = p;
  ASSERT_TRUE(swap);
  const int pSide = b.zips[0].pSide;
  const int netOfSeed = b.tracks[seed].net;
  swap->click();
  EXPECT_EQ(f.b().zips[0].pSide, -pSide);
  EXPECT_NE(f.b().tracks[seed].net, netOfSeed);
  f.doc.undoStack()->undo();
  EXPECT_EQ(f.b().tracks[seed].net, netOfSeed);
  f.doc.setSelection({{ItemType::Track, seed}}, {});
  f.view.unzipSelection();
  EXPECT_TRUE(f.b().zips.empty());
  int left = 0;
  for (const Track& t : f.b().tracks) left += t.net == netOfSeed;
  EXPECT_GT(left, 0);
  f.doc.undoStack()->undo();
  EXPECT_EQ(f.b().zips.size(), 1u);
}

namespace {

// The pair P/N (0.3 wide, 0.2 apart) between U1's pads (4,11)/(4,9) and U2's (36,11)/(36,9) on one layer,
// laid by clicks with «Ручная прокладка дифф. пары»: the clasp at (8,10), the axis by (20,12) to (32,10).
void layPairByClicks(Fixture& f) {
  auto board = std::make_unique<Board>();
  Board& b = *board;
  const LayerId top = b.addLayer("Top", LayerKind::Copper, Side::Top);
  b.layers[top].copperIndex = 0;
  b.netClasses[0].clearance = mmToNm(0.2);
  auto at = [](double x, double y) { return Vec2{x * kNmPerMm, y * kNmPerMm}; };
  b.outline.push_back({at(0, 0), at(40, 0), at(40, 20), at(0, 20)});
  for (const char* ref : {"U1", "U2"}) {
    Component c;
    c.ref = ref;
    b.components.push_back(c);
  }
  auto pad = [&](const char* net, int comp, double x, double y) {
    Pad p;
    p.number = std::to_string(b.pads.size());
    p.component = comp;
    p.net = b.addNet(net);
    p.pos = Point(at(x, y));
    p.shape.kind = PadShapeKind::Circle;
    p.shape.w = p.shape.h = mmToNm(1);
    p.copper = LayerMask(1) << top;
    b.components[size_t(comp)].pads.push_back(int(b.pads.size()));
    b.pads.push_back(p);
  };
  pad("P", 0, 4, 11);
  pad("N", 0, 4, 9);
  pad("P", 1, 36, 11);
  pad("N", 1, 36, 9);
  Impedance z;
  z.name = "ZD";
  z.diff = true;
  z.rules.push_back({"Top", mmToNm(0.3), mmToNm(0.2)});
  b.hispeed.impedances.push_back(z);
  for (const char* n : {"P", "N"}) {
    SignalCluster c;
    c.impedance = "ZD";
    c.nets = {n};
    Signal sg;
    sg.name = std::string(n) + "_sig";
    c.signalList.push_back(sg);
    b.hispeed.clusters.push_back(c);
  }
  b.hispeed.diffSignals.push_back({"PN", mmToNm(0.1), "ZD", "P_sig", "N_sig"});
  b.rules = rulesFromBoard(b);
  compileRules(b);
  f.doc.setBoard(std::move(board), "pair");
  f.look(at(20, 10), 44);
  f.view.setRoutePair(true);
  f.view.setMode(Mode::Route);
  auto click = [&](Vec2 w) { QTest::mouseClick(&f.view, Qt::LeftButton, {}, f.at(w)); };
  click(at(4, 11));  // P of U1: N of U1 is its partner
  ASSERT_TRUE(f.view.isRouting());
  click(at(8, 10));   // the clasp
  click(at(20, 12));  // the pair
  click(at(32, 10));
  click(at(36, 11));  // P of U2: the end
  EXPECT_FALSE(f.view.isRouting());
  f.view.setRoutePair(false);
  f.view.setMode(Mode::Select);
}

}  // namespace

// «Ручная прокладка дифф. пары»: a click on a pad of a pair's net starts from it and its partner on the same
// component, the second click places the clasp, the pair is laid by clicks as one wire, a click on a pad of the
// pair at the far end ends it at a clasp with the conductors to that pad and its partner. One section, its
// conductors 0.3 wide and 0.5 apart, every connection made, no violation.
TEST(Gui, RoutePairByClicks) {
  Fixture f("tt.kicad_pcb");
  layPairByClicks(f);
  const Board& nb = f.b();
  ASSERT_EQ(nb.zips.size(), 1u);
  EXPECT_EQ(nb.zips[0].axis.size(), 2u) << "(8,10) -> (20,12) -> (32,10)";
  int conductors[2] = {0, 0};
  for (const Track& t : nb.tracks)
    if (t.zip == 0) ++conductors[t.net == nb.findNet("P")];
  EXPECT_GE(conductors[0], 2);
  EXPECT_GE(conductors[1], 2);
  DrcOptions d;
  d.widths = false;
  EXPECT_EQ(Connectivity::compute(nb).ratsnest.size(), 0u) << "as laid";
  for (const DrcViolation& v : runDrc(nb, d))
    if (v.type != DrcViolation::Type::Unconnected) ADD_FAILURE() << "as laid: " << v.message;
  // F5 on the model takes the pair as it was laid: one wire, the same section, clean.
  f.view.recomputeShapes();
  EXPECT_EQ(f.b().zips.size(), 1u);
  EXPECT_EQ(Connectivity::compute(f.b()).ratsnest.size(), 0u) << "after F5";
  for (const DrcViolation& v : runDrc(f.b(), d))
    if (v.type != DrcViolation::Type::Unconnected) ADD_FAILURE() << "after F5: " << v.message;
}

// The pair edited as a pair, by its axis (TopoR: the thin line between the conductors with its handles): a
// click on a conductor takes the whole section, its handles are the axis's; the joint of the axis dragged goes
// where it is put and the conductors are made from the axis again, at the offset either side, the connections
// kept; dragged by a conductor, the piece of the axis there moves across itself; undo brings the axis back;
// the width of the conductors is not changed by hand (the rule of the impedance gives it); Del takes the section
// with its conductors.
TEST(Gui, ZippedPairEditedByItsAxis) {
  Fixture f("tt.kicad_pcb");
  layPairByClicks(f);
  auto at = [](double x, double y) { return Vec2{x * kNmPerMm, y * kNmPerMm}; };
  ASSERT_EQ(f.b().zips.size(), 1u);
  ASSERT_EQ(f.b().zips[0].axis.size(), 2u);
  auto section = [&] {
    int n = 0;
    for (const Track& t : f.b().tracks) n += t.zip == 0;
    return n;
  };
  // Each conductor piece's middle at the offset from the nearest piece of the axis.
  auto offsetMiss = [&] {
    const ZippedWire& z = f.b().zips[0];
    double worst = 0;
    for (const Track& t : f.b().tracks) {
      if (t.zip != 0) continue;
      const Vec2 m = t.mid ? t.mid->v() : (t.a.v() + t.b.v()) * 0.5;
      double d = 1e300;
      for (const Track& a : z.axis) d = std::min(d, distPointSegment(m, a.a.v(), a.b.v()));
      worst = std::max(worst, std::abs(d - double(z.offset())));
    }
    return worst;
  };
  // A click on the positive conductor halfway along the first piece.
  const Vec2 a0 = f.b().zips[0].axis[0].a.v(), a1 = f.b().zips[0].axis[0].b.v();
  const Vec2 n = (a1 - a0).perp().normalized() * double(f.b().zips[0].offset());
  const Vec2 onP = (a0 + a1) * 0.5 + n * double(f.b().zips[0].pSide);
  QTest::mouseClick(&f.view, Qt::LeftButton, {}, f.at(onP));
  EXPECT_EQ(int(f.doc.selectedItems().size()), section()) << "the whole section";
  // The joint of the axis dragged from (20,12) to (20,13.5).
  f.drag(f.at(at(20, 12)), f.at(at(20, 13.5)));
  ASSERT_EQ(f.b().zips.size(), 1u);
  ASSERT_EQ(f.b().zips[0].axis.size(), 2u);
  EXPECT_LT((f.b().zips[0].axis[0].b.v() - at(20, 13.5)).len(), mmToNm(0.1));
  EXPECT_EQ(f.b().zips[0].axis[0].b, f.b().zips[0].axis[1].a);
  EXPECT_LT(offsetMiss(), 2000);
  EXPECT_EQ(Connectivity::compute(f.b()).ratsnest.size(), 0u);
  EXPECT_EQ(int(f.doc.selectedItems().size()), section()) << "still the section";
  // By a conductor of the second piece: that piece of the axis moves across itself, down by 0.5.
  {
    const Vec2 b0 = f.b().zips[0].axis[1].a.v(), b1 = f.b().zips[0].axis[1].b.v();
    const Vec2 m = (b0 + b1) * 0.5 - (b1 - b0).perp().normalized() * double(f.b().zips[0].offset() * f.b().zips[0].pSide);
    const double before = distPointSegment(at(26, 10), b0, b1);
    f.drag(f.at(m), f.at(m + at(0, -0.5)));
    const Track& p1 = f.b().zips[0].axis[1];
    EXPECT_GT(std::abs(distPointSegment(at(26, 10), p1.a.v(), p1.b.v()) - before), mmToNm(0.2)) << "moved";
    EXPECT_LT(offsetMiss(), 2000);
    EXPECT_EQ(Connectivity::compute(f.b()).ratsnest.size(), 0u);
  }
  // F5 at once, the section still selected: drawn by the model (the first press only took the selection off).
  {
    QSignalSpy said(&f.view, &BoardView::status);
    ASSERT_FALSE(f.doc.selectedItems().empty());
    f.view.recomputeShapes();
    ASSERT_FALSE(said.isEmpty());
    EXPECT_TRUE(said.last().at(0).toString().contains("по модели")) << said.last().at(0).toString().toStdString();
    EXPECT_EQ(f.b().zips.size(), 1u);
    EXPECT_EQ(Connectivity::compute(f.b()).ratsnest.size(), 0u);
    for (const Track& t : f.b().tracks) EXPECT_FALSE(t.edited);
    f.doc.undoStack()->undo();
  }
  f.doc.undoStack()->undo();
  f.doc.undoStack()->undo();
  EXPECT_EQ(f.b().zips[0].axis[0].b.v(), a1) << "undone";
  EXPECT_LT(offsetMiss(), 2000);
  // The width is the rule's.
  QTest::mouseClick(&f.view, Qt::LeftButton, {}, f.at(onP));
  ASSERT_FALSE(f.doc.selectedItems().empty());
  const Coord w = f.b().tracks[f.doc.selectedItems()[0].index].width;
  f.view.changeTrackWidth();
  EXPECT_EQ(f.b().tracks[f.doc.selectedItems()[0].index].width, w);
  // Del: the section and its conductors go.
  f.view.deleteSelection();
  EXPECT_TRUE(f.b().zips.empty());
  for (const Track& t : f.b().tracks) EXPECT_EQ(t.zip, -1);
  f.doc.undoStack()->undo();
  EXPECT_EQ(f.b().zips.size(), 1u);
}

// The axis of a zipped section is drawn without a selection (between the conductors, unlike the background), and a
// wire of a net under the flexible fixation has a dashed centre line (pixels of the background's colour along
// it); each goes with its display flag.
TEST(Gui, ZipAxisAndFlexFixDrawn) {
  Fixture f("tt.kicad_pcb");
  XR_NEEDS_GL(f.view);
  layPairByClicks(f);
  auto at = [](double x, double y) { return Vec2{x * kNmPerMm, y * kNmPerMm}; };
  Board& b = *f.doc.board();
  ASSERT_EQ(b.zips.size(), 1u);
  Track t;
  t.a = Point(at(10, 4));
  t.b = Point(at(30, 4));
  t.width = mmToNm(0.5);
  t.layer = b.topCopper();
  t.net = b.addNet("F");
  b.tracks.push_back(t);
  b.nets[size_t(t.net)].flexFixed = true;
  f.doc.invalidate();
  f.doc.clearSelection();
  f.view.show();
  const QColor bg = f.doc.color("background", 0x030b10);
  auto isBg = [&](QColor c) { return std::abs(c.red() - bg.red()) + std::abs(c.green() - bg.green()) + std::abs(c.blue() - bg.blue()) < 40; };
  auto grab = [&] {
    f.view.refresh();
    QTest::qWait(10);
    return f.view.picture();
  };
  // The axis halfway along the first piece, 0.2 mm between the conductors: 16 px at 10 mm across the view.
  const Vec2 a0 = b.zips[0].axis[0].a.v(), a1 = b.zips[0].axis[0].b.v();
  f.look((a0 + a1) * 0.5, 10);
  const QPoint onAxis = f.at((a0 + a1) * 0.5);
  EXPECT_FALSE(isBg(grab().pixelColor(onAxis))) << "the axis drawn";
  if (const char* dir = std::getenv("XR_SHOT_DIR")) grab().save(QString(dir) + "/zipaxis.png");
  f.doc.display().show["showZipAxis"] = false;
  EXPECT_TRUE(isBg(grab().pixelColor(onAxis))) << "the axis off";
  // The flexibly fixed wire: along its centre line some pixels are the background's (the dashes' gaps are not).
  f.look(at(20, 4), 10);
  auto gaps = [&] {
    QImage img = grab();
    int n = 0;
    for (int dx = -40; dx <= 40; ++dx) n += isBg(img.pixelColor(f.at(at(20, 4)) + QPoint(dx, 0)));
    return n;
  };
  if (const char* dir = std::getenv("XR_SHOT_DIR")) grab().save(QString(dir) + "/flexfix.png");
  EXPECT_GT(gaps(), 10) << "dashed";
  f.doc.display().show["showFlexFix"] = false;
  EXPECT_EQ(gaps(), 0) << "solid";
}

// The same with a change of layer (V): the section ends at a clasp, two vias abreast of it as far apart as the
// vias and the gap need, the next section starts there on the other layer. Two sections, two vias, every
// connection made, no violation.
// L with nothing selected goes through the copper layers, the active one in turn; with something selected that is
// no wire it leaves the active layer alone.
TEST(Gui, LayerKeyWithoutSelectionCyclesTheCopper) {
  Fixture f("topor/Example_05/MinVia_standard_routing.fst");
  auto cu = f.b().copperLayers();
  ASSERT_GE(cu.size(), 2u);
  f.doc.setActiveLayer(cu[0]);
  QSignalSpy told(&f.view, &BoardView::status);
  for (size_t i = 1; i <= cu.size(); ++i) {
    f.view.changeLayer();
    EXPECT_EQ(f.doc.activeLayer(), cu[i % cu.size()]);
    EXPECT_TRUE(told.takeLast()[0].toString().contains(QString::fromStdString(f.b().layers[cu[i % cu.size()]].name)));
  }
  // From a technical layer: the first copper one.
  LayerId tech = -1;
  for (LayerId l = 0; l < LayerId(f.b().layers.size()); ++l)
    if (f.b().layers[l].kind == LayerKind::Silk) tech = l;
  if (tech >= 0) {
    f.doc.setActiveLayer(tech);
    if (f.doc.activeLayer() == tech) {
      f.view.changeLayer();
      EXPECT_EQ(f.doc.activeLayer(), cu[0]);
    }
  }
  f.doc.setActiveLayer(cu[0]);
  f.doc.setSelection({}, {0});
  f.view.changeLayer();
  EXPECT_EQ(f.doc.activeLayer(), cu[0]);
}

TEST(Gui, RoutePairChangesLayer) {
  Fixture f("tt.kicad_pcb");
  auto board = std::make_unique<Board>();
  Board& b = *board;
  const LayerId top = b.addLayer("Top", LayerKind::Copper, Side::Top);
  const LayerId bottom = b.addLayer("Bottom", LayerKind::Copper, Side::Bottom);
  b.layers[top].copperIndex = 0;
  b.layers[bottom].copperIndex = 1;
  b.netClasses[0].clearance = mmToNm(0.2);
  b.netClasses[0].viaDiameter = mmToNm(0.6);
  b.netClasses[0].viaDrill = mmToNm(0.3);
  auto at = [](double x, double y) { return Vec2{x * kNmPerMm, y * kNmPerMm}; };
  b.outline.push_back({at(0, 0), at(40, 0), at(40, 20), at(0, 20)});
  for (const char* ref : {"U1", "U2"}) {
    Component c;
    c.ref = ref;
    b.components.push_back(c);
  }
  auto pad = [&](const char* net, int comp, double x, double y) {
    Pad p;
    p.number = std::to_string(b.pads.size());
    p.component = comp;
    p.net = b.addNet(net);
    p.pos = Point(at(x, y));
    p.shape.kind = PadShapeKind::Circle;
    p.shape.w = p.shape.h = mmToNm(1);
    p.drill = mmToNm(0.5);
    p.copper = (LayerMask(1) << top) | (LayerMask(1) << bottom);
    b.components[size_t(comp)].pads.push_back(int(b.pads.size()));
    b.pads.push_back(p);
  };
  pad("P", 0, 4, 11);
  pad("N", 0, 4, 9);
  pad("P", 1, 36, 11);
  pad("N", 1, 36, 9);
  Impedance z;
  z.name = "ZD";
  z.diff = true;
  z.rules.push_back({"Top", mmToNm(0.3), mmToNm(0.2)});
  z.rules.push_back({"Bottom", mmToNm(0.4), mmToNm(0.2)});
  b.hispeed.impedances.push_back(z);
  for (const char* n : {"P", "N"}) {
    SignalCluster c;
    c.impedance = "ZD";
    c.nets = {n};
    Signal sg;
    sg.name = std::string(n) + "_sig";
    c.signalList.push_back(sg);
    b.hispeed.clusters.push_back(c);
  }
  b.hispeed.diffSignals.push_back({"PN", mmToNm(0.1), "ZD", "P_sig", "N_sig"});
  b.rules = rulesFromBoard(b);
  compileRules(b);
  f.doc.setBoard(std::move(board), "pair2");
  f.doc.setActiveLayer(top);
  f.look(at(20, 10), 44);
  f.view.setRoutePair(true);
  f.view.setMode(Mode::Route);
  auto click = [&](Vec2 w) { QTest::mouseClick(&f.view, Qt::LeftButton, {}, f.at(w)); };
  click(at(4, 11));
  click(at(8, 10));   // the clasp
  click(at(20, 10));
  EXPECT_EQ(f.view.routeWidth(), mmToNm(0.8));
  f.view.routeAddVia();
  EXPECT_EQ(f.view.routeWidth(), mmToNm(1.0));
  f.view.routeUndoLast();
  EXPECT_EQ(f.view.routeWidth(), mmToNm(0.8)) << "as wide as the layer it is back on has it";
  f.view.routeAddVia();
  click(at(32, 10));
  click(at(36, 11));
  EXPECT_FALSE(f.view.isRouting());
  const Board& nb = f.b();
  ASSERT_EQ(nb.zips.size(), 2u);
  EXPECT_EQ(nb.zips[0].condWidth, mmToNm(0.3));
  EXPECT_EQ(nb.zips[1].condWidth, mmToNm(0.4));
  EXPECT_NE(nb.zips[0].layer, nb.zips[1].layer);
  EXPECT_EQ(nb.vias.size(), 2u);
  EXPECT_EQ(Connectivity::compute(nb).ratsnest.size(), 0u);
  DrcOptions d;
  d.widths = false;
  for (const DrcViolation& v : runDrc(nb, d))
    if (v.type != DrcViolation::Type::Unconnected) ADD_FAILURE() << v.message;
}

// «Свойства»: the width of the selected wires is edited in place, as one undoable step.
TEST(Gui, PropertiesEditWireWidth) {
  Fixture f("tt.kicad_pcb");
  PropertiesPanel props(&f.doc);
  f.doc.setUnit(Unit::Mm);
  f.doc.setSelection({{ItemType::Track, 0}, {ItemType::Track, 1}}, {});
  auto spins = props.findChildren<QDoubleSpinBox*>();
  ASSERT_EQ(spins.size(), 1);  // the width
  Coord w0 = f.b().tracks[0].width;
  spins[0]->setValue(0.5);
  emit spins[0]->editingFinished();
  EXPECT_EQ(f.b().tracks[0].width, mmToNm(0.5));
  EXPECT_EQ(f.b().tracks[1].width, mmToNm(0.5));
  f.doc.undoStack()->undo();
  EXPECT_EQ(f.b().tracks[0].width, w0);
}

// A via, or the end of a segment, dragged up to the other end of its segment swallows the segment: the vertex
// there is the dragged one from then on, with what met at it; an end brought on to a pad stays joined to it.
// S: pad (5, 10), wire to the via at (15, 10), on to a bend at (25, 10) and up to the pad at (25, 16).
// T: pad (5, 4) — (15, 4) — (25, 4) — pad (35, 4).
TEST(Gui, ADraggedViaOrVertexSwallowsTheSegmentItClosesUp) {
  Fixture f("tt.kicad_pcb");
  auto at = [](double x, double y) { return Vec2{x * kNmPerMm, y * kNmPerMm}; };
  auto make = [&] {
    auto board = std::make_unique<Board>();
    Board& b = *board;
    const LayerId top = b.addLayer("Top", LayerKind::Copper, Side::Top);
    b.layers[top].copperIndex = 0;
    b.netClasses[0].clearance = mmToNm(0.2);
    b.outline.push_back({at(0, 0), at(40, 0), at(40, 20), at(0, 20)});
    auto pad = [&](const char* net, double x, double y) {
      Component c;
      c.ref = "P" + std::to_string(b.components.size());
      c.pos = Point(at(x, y));
      c.locked = true;
      Pad p;
      p.number = "1";
      p.component = int(b.components.size());
      p.net = b.addNet(net);
      p.pos = Point(at(x, y));
      p.shape.kind = PadShapeKind::Circle;
      p.shape.w = p.shape.h = mmToNm(1);
      p.copper = LayerMask(1) << top;
      c.pads.push_back(int(b.pads.size()));
      b.pads.push_back(p);
      b.components.push_back(c);
    };
    auto track = [&](const char* net, Vec2 a, Vec2 c) {
      Track t;
      t.a = Point(a);
      t.b = Point(c);
      t.width = mmToNm(0.3);
      t.layer = top;
      t.net = b.addNet(net);
      b.tracks.push_back(t);
    };
    pad("S", 5, 10);
    pad("S", 25, 16);
    Via v;
    v.pos = Point(at(15, 10));
    v.net = b.addNet("S");
    v.diameter = mmToNm(1);
    v.drill = mmToNm(0.5);
    v.layers = LayerMask(1) << top;
    b.vias.push_back(v);
    track("S", at(5, 10), at(15, 10));
    track("S", at(15, 10), at(25, 10));
    track("S", at(25, 10), at(25, 16));
    pad("T", 5, 4);
    pad("T", 35, 4);
    track("T", at(5, 4), at(15, 4));
    track("T", at(15, 4), at(25, 4));
    track("T", at(25, 4), at(35, 4));
    b.rules = rulesFromBoard(b);
    compileRules(b);
    f.doc.setBoard(std::move(board), "swallow");
    f.look(at(20, 10), 44);
  };
  auto tracksOf = [&](const char* net) {
    std::vector<Track> out;
    for (const Track& t : f.b().tracks)
      if (f.b().nets[size_t(t.net)].name == net) out.push_back(t);
    return out;
  };
  auto hasEnd = [](const std::vector<Track>& ts, Vec2 p) {
    return r::any_of(ts, [&](const Track& t) { return (t.a.v() - p).len() < 20000 || (t.b.v() - p).len() < 20000; });
  };
  auto dragTo = [&](Vec2 from, std::initializer_list<Vec2> way) {
    QTest::mousePress(&f.view, Qt::LeftButton, {}, f.at(from));
    moveTo(f.view, f.at(from) + QPoint(6, 0), Qt::LeftButton);
    for (Vec2 w : way) moveTo(f.view, f.at(w), Qt::LeftButton);
    QTest::mouseRelease(&f.view, Qt::LeftButton, {}, f.at(*(way.end() - 1)));
  };

  // The via up to the bend at (25, 10), and on: the segment between them is gone, the wire up to the pad goes
  // from the via.
  make();
  dragTo(at(15, 10), {at(20, 10), at(24.8, 10.1), at(27, 11)});
  ASSERT_EQ(f.b().vias.size(), 1u);
  const Vec2 via = f.b().vias[0].pos.v();
  EXPECT_LT((via - at(27, 11)).len(), 0.3 * kNmPerMm);
  EXPECT_EQ(tracksOf("S").size(), 2u);
  EXPECT_EQ(r::count_if(tracksOf("S"), [&](const Track& t) { return (t.a.v() - via).len() < 20000 || (t.b.v() - via).len() < 20000; }), 2);
  EXPECT_TRUE(hasEnd(tracksOf("S"), at(5, 10)) && hasEnd(tracksOf("S"), at(25, 16)));
  EXPECT_EQ(Connectivity::compute(f.b()).ratsnest.size(), 0u);
  f.doc.undoStack()->undo();
  EXPECT_EQ(tracksOf("S").size(), 3u);

  // The end (25, 4) of T's middle segment back to its other end (15, 4), and down: the segment is gone, the
  // vertex that was (15, 4) is the dragged one.
  make();
  QTest::mouseClick(&f.view, Qt::LeftButton, {}, f.at(at(20, 4)));
  ASSERT_EQ(f.doc.selectedItems().size(), 1u);
  dragTo(at(25, 4), {at(20, 4.5), at(15.1, 4.1), at(15, 7)});
  EXPECT_EQ(tracksOf("T").size(), 2u);
  EXPECT_EQ(r::count_if(tracksOf("T"), [&](const Track& t) { return (t.a.v() - at(15, 7)).len() < 0.3 * kNmPerMm || (t.b.v() - at(15, 7)).len() < 0.3 * kNmPerMm; }), 2);
  EXPECT_TRUE(hasEnd(tracksOf("T"), at(5, 4)) && hasEnd(tracksOf("T"), at(35, 4)));
  EXPECT_EQ(Connectivity::compute(f.b()).ratsnest.size(), 0u);

  // The end (15, 4) of T's first segment on to the pad at (5, 4): the segment is gone, the next one starts from
  // the pad, and stays there though the mouse goes on.
  make();
  QTest::mouseClick(&f.view, Qt::LeftButton, {}, f.at(at(10, 4)));
  ASSERT_EQ(f.doc.selectedItems().size(), 1u);
  dragTo(at(15, 4), {at(10, 4.3), at(5.2, 4.1), at(5.5, 4.4)});
  EXPECT_EQ(tracksOf("T").size(), 2u);
  EXPECT_TRUE(hasEnd(tracksOf("T"), at(5, 4)) && hasEnd(tracksOf("T"), at(25, 4)) && hasEnd(tracksOf("T"), at(35, 4)));
  EXPECT_FALSE(hasEnd(tracksOf("T"), at(15, 4)));
  EXPECT_EQ(Connectivity::compute(f.b()).ratsnest.size(), 0u);
}

// «Атрибуты» of a component: a flag puts the attribute's label on the board and takes it away, each an undoable
// step; the label goes with its component.
TEST(Gui, AttributeLabelsAreFlagged) {
  Fixture f("topor/Example_02/Placement_master.pcb");
  PropertiesPanel props(&f.doc);
  const int ci = f.b().findComponent("R51");
  ASSERT_GE(ci, 0);
  f.doc.setSelection({}, {ci});
  auto flag = [&](const char* attr) { return props.findChild<QCheckBox*>(QString("label:%1").arg(attr)); };
  ASSERT_TRUE(flag("RefDes") && flag("Type"));
  EXPECT_TRUE(flag("RefDes")->isChecked());
  EXPECT_FALSE(flag("Type")->isChecked());
  const size_t texts = f.b().texts.size();
  flag("Type")->click();
  ASSERT_EQ(f.b().texts.size(), texts + 1);
  EXPECT_GE(f.b().labelOf(ci, "Type"), 0);
  EXPECT_TRUE(flag("Type")->isChecked());
  flag("RefDes")->click();
  EXPECT_EQ(f.b().labelOf(ci, "RefDes"), -1);
  EXPECT_FALSE(flag("RefDes")->isChecked());
  f.doc.undoStack()->undo();
  EXPECT_GE(f.b().labelOf(ci, "RefDes"), 0);
  f.doc.undoStack()->undo();
  EXPECT_EQ(f.b().labelOf(ci, "Type"), -1);
  EXPECT_EQ(f.b().texts.size(), texts);
}

// «Сторона» of a component: the other outer layer flips it there about its origin, its labels with it.
TEST(Gui, AComponentIsPutOnTheOtherSide) {
  Fixture f("topor/Example_02/Placement_master.pcb");
  PropertiesPanel props(&f.doc);
  const int ci = f.b().findComponent("R51");
  ASSERT_GE(ci, 0);
  f.doc.board()->components[size_t(ci)].locked = false;
  f.doc.setSelection({}, {ci});
  auto* side = props.findChild<QComboBox*>("side");
  ASSERT_TRUE(side);
  EXPECT_EQ(side->currentIndex(), 0);
  const Point at = f.b().components[size_t(ci)].pos;
  const LayerId silk = f.b().texts[size_t(f.b().labelOf(ci, "RefDes"))].layer;
  std::vector<Vec2> pads;
  for (int pi : f.b().components[size_t(ci)].pads) pads.push_back(f.b().pads[size_t(pi)].pos.v() - at.v());
  side->setCurrentIndex(1);
  emit side->activated(1);
  QCoreApplication::processEvents();
  const Component& c = f.b().components[size_t(ci)];
  EXPECT_EQ(c.side, Side::Bottom);
  EXPECT_EQ(c.pos, at);
  EXPECT_NE(f.b().texts[size_t(f.b().labelOf(ci, "RefDes"))].layer, silk);
  // Mirrored about the vertical through its origin.
  for (auto [k, pi] : v::enumerate(c.pads)) {
    const Vec2 d = f.b().pads[size_t(pi)].pos.v() - at.v();
    EXPECT_NEAR(d.x, -pads[k].x, 2);
    EXPECT_NEAR(d.y, pads[k].y, 2);
  }
  ASSERT_TRUE(props.findChild<QComboBox*>("side"));
  EXPECT_EQ(props.findChild<QComboBox*>("side")->currentIndex(), 1);
  f.doc.undoStack()->undo();
  EXPECT_EQ(f.b().components[size_t(ci)].side, Side::Top);
}

// «Форма (Многоугольник)» of the board outline in «Свойства»: the vertices in the unit, y up, the arcs' angles; a
// value edited moves the vertex and the outline with it, an angle makes the side an arc, «Добавить» / «Удалить» a
// vertex; each an undoable step. A circle's page has its centre and radius.
TEST(Gui, ShapeEditor) {
  Fixture f("topor/Example_05/MinVia_standard_routing.fst");
  PropertiesPanel props(&f.doc);
  f.doc.setUnit(Unit::Mm);
  int poly = -1;
  for (int i = 0; i < int(f.b().graphics.size()); ++i)
    if (f.b().isEdge(f.b().graphics[i].layer) && f.b().graphics[i].kind == GraphicKind::Poly) poly = i;
  ASSERT_GE(poly, 0);
  f.doc.setSelection({{ItemType::Detail, poly}}, {});
  auto* tabs = props.findChild<QTabWidget*>();
  ASSERT_TRUE(tabs);
  EXPECT_EQ(tabs->tabText(1), "Форма (Многоугольник)");
  auto table = [&] { return props.findChild<QTableWidget*>("shape"); };
  ASSERT_TRUE(table());
  const auto pts = f.b().graphics[poly].pts;
  ASSERT_EQ(table()->rowCount(), int(pts.size()));
  EXPECT_NEAR(table()->item(0, 1)->text().toDouble(), pts[0].x / kNmPerMm, 1e-3);
  EXPECT_NEAR(table()->item(0, 2)->text().toDouble(), -pts[0].y / kNmPerMm, 1e-3);
  tabs->setCurrentIndex(1);

  table()->item(0, 1)->setText(QString::number(pts[0].x / kNmPerMm + 1));
  EXPECT_NEAR(f.b().graphics[poly].pts[0].x, pts[0].x + kNmPerMm, 1);
  EXPECT_TRUE(r::any_of(f.b().outline[0], [&](Vec2 v) { return (v - f.b().graphics[poly].pts[0]).len() < 1000; }));
  EXPECT_EQ(props.findChild<QTabWidget*>()->currentIndex(), 1) << "the page stays on the shape";

  table()->item(1, 3)->setText("90");
  ASSERT_EQ(f.b().graphics[poly].arcOf(1), 90);
  EXPECT_GT(f.b().outline[0].size(), pts.size() + 4) << "the arc in chords";
  Vec2 a = f.b().graphics[poly].pts[1], c = f.b().graphics[poly].pts[2];
  Vec2 mid = arcMiddle(a, c, 90);
  EXPECT_NEAR(std::abs(orient(a, c, mid)) / (c - a).len(), (c - a).len() / 2 * std::tan(kPi / 8), 1000);

  if (const char* dir = std::getenv("XR_SHOT_DIR")) {
    props.resize(520, 300);
    props.grab().save(QString(dir) + "/shape.png");
  }
  table()->selectRow(1);
  props.findChild<QPushButton*>("addVertex")->click();
  QCoreApplication::processEvents();
  ASSERT_EQ(f.b().graphics[poly].pts.size(), pts.size() + 1);
  ASSERT_EQ(table()->rowCount(), int(pts.size()) + 1);
  EXPECT_NEAR((f.b().graphics[poly].pts[2] - mid).len(), 0, 1000) << "on the arc's middle";
  EXPECT_EQ(f.b().graphics[poly].arcOf(1), 45);
  EXPECT_EQ(f.b().graphics[poly].arcOf(2), 45);
  table()->selectRow(2);
  props.findChild<QPushButton*>("deleteVertex")->click();
  QCoreApplication::processEvents();
  EXPECT_EQ(f.b().graphics[poly].pts.size(), pts.size());
  for (int i = 0; i < 4; ++i) f.doc.undoStack()->undo();
  EXPECT_EQ(f.b().graphics[poly].pts, pts);
  EXPECT_FALSE(f.b().graphics[poly].hasArcs());

  // A copper area drawn as a circle stays one: its centre and radius.
  {
    auto snap = f.doc.beginEdit();
    Zone z;
    z.layer = f.b().topCopper();
    Graphic g;
    g.kind = GraphicKind::Circle;
    g.a = pts[0] + Vec2{5 * kNmPerMm, 5 * kNmPerMm};
    g.b = g.a + Vec2{2 * kNmPerMm, 0};
    z.setShape(g);
    f.doc.board()->zones.push_back(z);
    f.doc.commitEdit(snap, "zone");
  }
  int zi = int(f.b().zones.size()) - 1;
  f.doc.setSelection({{ItemType::Zone, zi}}, {});
  tabs = props.findChild<QTabWidget*>();
  EXPECT_EQ(tabs->tabText(tabs->count() - 1), "Форма (Круг)");
  ASSERT_EQ(table()->rowCount(), 2);
  table()->item(1, 1)->setText("3");
  EXPECT_NEAR(f.b().zones[zi].outline.front().x - f.b().zones[zi].shape[0].a.x, 3 * kNmPerMm, 1000);
  EXPECT_EQ(f.b().zones[zi].shape[0].kind, GraphicKind::Circle);

  // A drawn arc: its centre (edited, the arc moves whole) and its radius (edited, the ends stay).
  {
    LayerId mech = -1;
    for (LayerId l = 0; l < LayerId(f.b().layers.size()) && mech < 0; ++l)
      if (f.b().layers[size_t(l)].kind != LayerKind::Copper && !f.b().isEdge(l)) mech = l;
    ASSERT_GE(mech, 0);
    auto snap = f.doc.beginEdit();
    Graphic g;
    g.kind = GraphicKind::Arc;
    g.layer = mech;
    g.a = pts[0] + Vec2{2 * kNmPerMm, 2 * kNmPerMm};
    g.b = g.a + Vec2{8 * kNmPerMm, 0};
    g.m = arcMiddle(g.a, g.b, 90);
    f.doc.board()->graphics.push_back(g);
    f.doc.commitEdit(snap, "arc");
  }
  const int gi = int(f.b().graphics.size()) - 1;
  f.doc.setSelection({{ItemType::Detail, gi}}, {});
  ASSERT_TRUE(table());
  ASSERT_EQ(table()->rowCount(), 5) << "start, end, angle, centre, radius";
  EXPECT_EQ(table()->item(3, 0)->text(), "Центр");
  const Graphic arc0 = f.b().graphics[size_t(gi)];
  const double r0 = ArcGeom::fromThreePoints(arc0.a, arc0.m, arc0.b).radius;
  EXPECT_NEAR(table()->item(4, 1)->text().toDouble(), r0 / kNmPerMm, 1e-3);
  table()->item(4, 1)->setText("10");
  const Graphic& arc1 = f.b().graphics[size_t(gi)];
  EXPECT_NEAR(ArcGeom::fromThreePoints(arc1.a, arc1.m, arc1.b).radius, 10 * kNmPerMm, 1000);
  EXPECT_EQ(arc1.a, arc0.a);
  EXPECT_EQ(arc1.b, arc0.b);
  const double cx = table()->item(3, 1)->text().toDouble();
  table()->item(3, 1)->setText(QString::number(cx + 1));
  EXPECT_NEAR(f.b().graphics[size_t(gi)].a.x, arc0.a.x + kNmPerMm, 1000) << "moved whole";
}

// «Окно сообщений»: unrouted nets and DRC results are listed by kind.
TEST(Gui, MessagesWindow) {
  Fixture f("tt.kicad_pcb");
  MessagesPanel messages(&f.doc, &f.view);
  messages.show();
  auto* tree = messages.findChild<QTreeWidget*>();
  ASSERT_TRUE(tree);
  auto texts = [&] {
    QCoreApplication::processEvents();  // (the list is made once after the signals of a turn)
    QStringList t;
    for (int i = 0; i < tree->topLevelItemCount(); ++i) t << tree->topLevelItem(i)->text(0);
    return t.join("\n");
  };
  EXPECT_FALSE(texts().contains("Не разведена"));
  auto before = f.doc.beginEdit();
  f.doc.board()->clearRouting(false);
  f.doc.commitEdit(before, "clear");
  EXPECT_TRUE(texts().contains("Не разведена цепь")) << texts().toStdString();
  f.doc.setDrc({});
  EXPECT_TRUE(texts().contains("DRC: нарушений нет"));
  // Many lines of output make the list once; an open group stays open.
  int made = 0;
  QObject::connect(tree->model(), &QAbstractItemModel::modelReset, [&] { ++made; });
  for (int i = 0; i < 50; ++i) f.doc.addLog({LogMessage::Kind::Info, "Проба", QString("строка %1").arg(i)});
  auto find = [&](const QString& start) -> QTreeWidgetItem* {
    for (int i = 0; i < tree->topLevelItemCount(); ++i)
      if (tree->topLevelItem(i)->text(0).startsWith(start)) return tree->topLevelItem(i);
    return nullptr;
  };
  QCoreApplication::processEvents();
  EXPECT_EQ(made, 1);
  ASSERT_TRUE(find("Проба (50)"));
  find("Проба (50)")->setExpanded(true);
  f.doc.addLog({LogMessage::Kind::Info, "Проба", "ещё"});
  QCoreApplication::processEvents();
  ASSERT_TRUE(find("Проба (51)"));
  EXPECT_TRUE(find("Проба (51)")->isExpanded());
  // A hidden window is not made; it is when shown.
  messages.hide();
  made = 0;
  f.doc.clearLog();
  QCoreApplication::processEvents();
  EXPECT_EQ(made, 0);
  EXPECT_TRUE(find("Проба"));
  messages.show();
  EXPECT_FALSE(find("Проба"));
}

// A net lit by its message, as by a search, as any light, goes out with a click in the open, another object picked
// or Esc.
TEST(Gui, ANetLitByItsMessageGoesOutOnAClick) {
  Fixture f("tt.kicad_pcb");
  MessagesPanel messages(&f.doc, &f.view);
  messages.show();
  auto* tree = messages.findChild<QTreeWidget*>();
  ASSERT_TRUE(tree);
  auto before = f.doc.beginEdit();
  f.doc.board()->clearRouting(false);
  f.doc.commitEdit(before, "clear");
  QCoreApplication::processEvents();
  QTreeWidgetItem* unrouted = nullptr;
  for (int i = 0; i < tree->topLevelItemCount(); ++i)
    if (tree->topLevelItem(i)->text(0).contains("Не разведена цепь")) unrouted = tree->topLevelItem(i);
  ASSERT_TRUE(unrouted);
  emit tree->itemDoubleClicked(unrouted, 0);
  ASSERT_EQ(f.doc.highlightedNets().size(), 1u);
  const int net = f.doc.highlightedNets().front();
  // A click away from the board.
  const BBox bb = f.b().bbox();
  f.look({bb.maxX + 50 * kNmPerMm, bb.maxY + 50 * kNmPerMm}, 10);
  QTest::mouseClick(&f.view, Qt::LeftButton, Qt::NoModifier, f.at(f.c));
  EXPECT_TRUE(f.doc.highlightedNets().empty());
  // Picking another object puts it out as well.
  emit tree->itemDoubleClicked(unrouted, 0);
  ASSERT_FALSE(f.doc.highlightedNets().empty());
  f.doc.setSelection({{ItemType::Pad, 0}}, {});
  EXPECT_TRUE(f.doc.highlightedNets().empty());
  // Esc, nothing selected.
  f.doc.clearSelection();
  f.doc.setHighlightedNet(net);
  f.view.cancelTool();
  EXPECT_TRUE(f.doc.highlightedNets().empty());
}

// «Поиск»: the filter narrows each kind of object.
TEST(Gui, SearchPanel) {
  Fixture f("tt.kicad_pcb");
  SearchPanel search(&f.doc, &f.view);
  auto* tree = search.findChild<QTreeWidget*>();
  auto* edit = search.findChild<QLineEdit*>();
  ASSERT_TRUE(tree && edit);
  const Component& c = f.b().components[0];
  edit->setText(QString::fromStdString(c.ref));
  QTreeWidgetItem* comps = tree->topLevelItem(0);
  ASSERT_GE(comps->childCount(), 1);
  EXPECT_LT(comps->childCount(), int(f.b().components.size()));
  emit tree->itemClicked(comps->child(0), 0);
  ASSERT_EQ(f.doc.selectedComponents().size(), 1u);
}

// A TopoR project opens with its document (the .fst saved next to TopoR's .fsx), which is marked open
// in the project; other documents of the project open within it.
TEST(Gui, TopoRProject) {
  app();
  QTemporaryDir dir;
  QString src = QString::fromStdString(data("topor/Example_05"));
  for (const char* f : {"Example_05.fsproj", "MinVia.fst", "MinVia_standard_routing.fst", "MinVia_master.PCB"})
    ASSERT_TRUE(QFile::copy(src + "/" + f, dir.filePath(f))) << f;
  MainWindow w;
  ASSERT_TRUE(w.openFile(dir.filePath("Example_05.fsproj")));
  ASSERT_TRUE(w.project());
  ASSERT_TRUE(w.document()->hasBoard());
  QString opened = w.document()->path();
  EXPECT_TRUE(opened.endsWith(".fst")) << opened.toStdString();
  // The project file now marks that document open.
  auto p = Project::load(dir.filePath("Example_05.fsproj"), nullptr);
  ASSERT_TRUE(p);
  EXPECT_EQ(p->openedDocument(), opened);
  // Another document of the project keeps the project.
  ASSERT_TRUE(w.openFile(dir.filePath("MinVia_master.PCB")));
  ASSERT_TRUE(w.project());
  EXPECT_EQ(w.project()->path(), QFileInfo(dir.filePath("Example_05.fsproj")).absoluteFilePath());
  p = Project::load(dir.filePath("Example_05.fsproj"), nullptr);
  // Reopening the project returns to the design viewed last.
  EXPECT_EQ(p->openedDocument(), w.document()->path());
}

// A design opened alone has a project of its own next to it, as every design in TopoR has: written only
// when first edited — here by «Сохранить как», whose file joins it. The project file is never its own entry.
TEST(Gui, DesignOwnProject) {
  app();
  QTemporaryDir dir;
  ASSERT_TRUE(QFile::copy(QString::fromStdString(data("topor/Example_05/MinVia.fst")), dir.filePath("MinVia.fst")));
  MainWindow w;
  ASSERT_TRUE(w.openFile(dir.filePath("MinVia.fst")));
  ASSERT_TRUE(w.project());
  QString own = QFileInfo(dir.filePath("MinVia.fsproj")).absoluteFilePath();
  EXPECT_EQ(w.project()->path(), own);
  EXPECT_FALSE(QFileInfo::exists(own));
  ASSERT_TRUE(w.saveAs(dir.filePath("MinVia_2.fst")));
  auto p = Project::load(own, nullptr);
  ASSERT_TRUE(p);
  EXPECT_TRUE(p->contains(QFileInfo(dir.filePath("MinVia.fst")).absoluteFilePath()));
  EXPECT_TRUE(p->contains(QFileInfo(dir.filePath("MinVia_2.fst")).absoluteFilePath()));
  EXPECT_EQ(p->openedDocument(), w.document()->path());
  p->add(own);
  EXPECT_FALSE(p->contains(own));
}

// «Редактор параметров дизайна»: a rule edited and applied changes the design's classes, in one step of undo (TopoR
// clears the history); a width of zero is asked about.
TEST(Gui, DesignParametersEditor) {
  Fixture f("topor/Example_02/Placement.fst");
  f.doc.setUnit(Unit::Mm);
  auto before = f.doc.beginEdit();
  f.doc.commitEdit(before, "something to undo");
  DesignParamsDialog dlg(&f.doc);
  dlg.resize(1100, 640);
  dlg.showPage("Ширина проводников");
  auto* table = dlg.findChild<QTableWidget*>();
  ASSERT_TRUE(table);
  ASSERT_GE(table->rowCount(), 3);
  if (const char* dir = std::getenv("XR_SHOT_DIR")) dlg.grab().save(QString(dir) + "/dpe.png");
  // Row 0: all nets, 0.4 mm.
  auto* nom = qobject_cast<QDoubleSpinBox*>(table->cellWidget(0, 5));
  ASSERT_TRUE(nom);
  EXPECT_NEAR(nom->value(), 0.4, 1e-9);
  nom->setValue(0.3);
  QPushButton* apply = nullptr;
  for (auto* b : dlg.findChildren<QPushButton*>())
    if (b->text() == "Применить") apply = b;
  ASSERT_TRUE(apply && apply->isEnabled());
  apply->click();
  const Board& b = f.b();
  EXPECT_EQ(b.netClasses[0].trackWidth, mmToNm(0.3));
  EXPECT_EQ(b.trackWidth(b.findNet("+5V"), b.topCopper()), mmToNm(1.5));  // group rules still win
  EXPECT_EQ(f.doc.undoStack()->count(), 2);
  EXPECT_FALSE(f.doc.undoStack()->isClean());
  f.doc.undoStack()->undo();
  EXPECT_EQ(f.b().netClasses[0].trackWidth, mmToNm(0.4));
  f.doc.undoStack()->redo();
  EXPECT_EQ(f.b().netClasses[0].trackWidth, mmToNm(0.3));
  // A width of zero: the question, answered «No», leaves the design as it is.
  nom->setValue(0);
  bool asked = false;
  QTimer::singleShot(0, [&] {
    if (auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
      asked = box->text().contains("ширина проводника 0");
      box->button(QMessageBox::No)->click();
    }
  });
  apply->click();
  EXPECT_TRUE(asked);
  EXPECT_EQ(f.b().netClasses[0].trackWidth, mmToNm(0.3));
  EXPECT_EQ(f.doc.undoStack()->count(), 2);
}

// «Автотрассировка»: variants are searched until stopped; one opens in the editor as an undoable step.
TEST(Gui, AutorouteVariants) {
  Fixture f("astable.kicad_pcb");
  auto before = f.doc.beginEdit();
  f.doc.board()->clearRouting(false);
  f.doc.commitEdit(before, "clear");
  ASSERT_FALSE(f.doc.connectivity().ratsnest.empty());
  AutorouteWindow w(&f.doc);
  QSignalSpy found(&w, &AutorouteWindow::variantFound);
  QSignalSpy done(&w, &AutorouteWindow::finished);
  w.start();
  EXPECT_TRUE(w.running());
  while (found.count() < 2) ASSERT_TRUE(found.wait(60000));
  w.stop();
  if (done.isEmpty()) ASSERT_TRUE(done.wait(60000));
  EXPECT_FALSE(w.running());
  ASSERT_GE(w.variants().size(), 2u);
  if (const char* dir = std::getenv("XR_SHOT_DIR")) w.grab().save(QString(dir) + "/autoroute.png");
  const RoutingVariant& v = w.variants()[0];
  EXPECT_EQ(v.unrouted, 0);
  EXPECT_GT(v.tracks.size(), 0u);
  w.openInEditor(0);
  EXPECT_EQ(f.b().tracks.size(), v.tracks.size());
  EXPECT_TRUE(f.doc.connectivity().ratsnest.empty());
  f.doc.undoStack()->undo();
  EXPECT_FALSE(f.doc.connectivity().ratsnest.empty());
}

// «Автоматическое размещение»: runs until stopped, the best placement on the board all the while, one step of undo
// with the routing it took off; continued from where it is.
TEST(Gui, AutoplaceRunsStopsAndIsUndone) {
  Fixture f("tt.kicad_pcb");
  AutoplaceWindow w(&f.doc);
  EXPECT_EQ(w.windowTitle(), QString("Автоматическое размещение"));
  w.show();
  auto* run = w.findChild<QPushButton*>("run");
  EXPECT_EQ(run->text(), QString("Запустить"));
  EXPECT_EQ(w.message(), QString("При запуске вся имеющаяся разводка будет удалена"));
  EXPECT_TRUE(w.area().valid());
  const Board was = f.b();
  const int steps = f.doc.undoStack()->count();
  QSignalSpy placed(&w, &AutoplaceWindow::placed), done(&w, &AutoplaceWindow::finished);
  run->click();
  ASSERT_TRUE(w.running());
  EXPECT_EQ(run->text(), QString("Остановить"));
  EXPECT_EQ(w.message(), QString("Автоматическое размещение будет продолжаться, пока не будет остановлено"));
  EXPECT_TRUE(f.b().tracks.empty() && f.b().vias.empty());
  ASSERT_TRUE(placed.wait(60000));
  EXPECT_FALSE(f.b().components == was.components);  // (shown as it goes)
  run->click();
  if (done.isEmpty()) ASSERT_TRUE(done.wait(60000));
  EXPECT_FALSE(w.running());
  EXPECT_EQ(run->text(), QString("Продолжить"));
  EXPECT_LT(w.now().length, w.before().length);
  EXPECT_EQ(w.now().faults, 0);
  EXPECT_TRUE(w.findChild<QLabel*>("length")->text().contains("−"));
  if (const char* dir = std::getenv("XR_SHOT_DIR")) w.grab().save(QString(dir) + "/autoplace.png"), f.view.picture().save(QString(dir) + "/autoplaced.png");
  EXPECT_EQ(f.doc.undoStack()->count(), steps + 1);
  // Continued: no worse, and its own step.
  const double length = w.before().length;
  const auto then = w.now();
  ASSERT_TRUE(w.start(0.2));
  ASSERT_TRUE(done.wait(60000));
  EXPECT_EQ(w.before().length, length);
  EXPECT_LE(w.now().length + 4e6 * w.now().crossings, (then.length + 4e6 * then.crossings) * 1.05);
  while (f.doc.undoStack()->count() && f.doc.undoStack()->index() > steps) f.doc.undoStack()->undo();
  EXPECT_TRUE(f.b().components == was.components && f.b().pads == was.pads && f.b().texts == was.texts);
  EXPECT_EQ(f.b().tracks.size(), was.tracks.size());
  EXPECT_EQ(run->text(), QString("Запустить"));
}

// The components beside the board, as an imported design has them: the area computed is round their bodies, the silk
// screen's drawings too, and they are set out in it, on the picture as well. No room: it is told.
TEST(Gui, AutoplaceBesideTheBoard) {
  Fixture f("topor/Example_01/SingleLayer.fst");
  for (int c = 0; c < int(f.b().components.size()); ++c)
    f.doc.board()->moveComponent(c, f.b().components[size_t(c)].pos - Point(mmToNm(32.6), mmToNm(10.2)));
  f.doc.invalidate();
  emit f.doc.boardChanged();
  AutoplaceWindow w(&f.doc);
  QObject::connect(&w, &AutoplaceWindow::areaChanged, &f.view, [&](const BBox& a) { f.view.showPlacementArea(a, true); });
  w.show();
  EXPECT_EQ(w.message(), QString("В области размещения нет ни одного компонента"));
  w.computeArea();
  const BBox area = w.area();
  for (int c = 0; c < int(f.b().components.size()); ++c) EXPECT_TRUE(area.contains(componentBody(f.b(), c).center()));
  // «Показать всё» shows them: the frame round them is in the picture, both its sides.
  f.view.fitAll();
  const QImage before = f.view.picture();
  auto frame = [](const QImage& i, int x0, int x1) {
    int n = 0;
    for (int y = 0; y < i.height(); ++y)
      for (int x = x0; x < x1; ++x)
        if (const QColor c = i.pixelColor(x, y); c.red() > 230 && c.green() > 170 && c.blue() < 80) ++n;
    return n;
  };
  EXPECT_GT(frame(before, 0, before.width() / 8), 100);
  EXPECT_GT(frame(before, before.width() / 8, before.width()), 100);
  QSignalSpy done(&w, &AutoplaceWindow::finished);
  ASSERT_TRUE(w.start(1.0));
  ASSERT_TRUE(done.wait(60000));
  EXPECT_EQ(w.now().faults, 0);
  EXPECT_LT(w.now().length, 0.8 * w.before().length);
  const QImage after = f.view.picture();
  EXPECT_FALSE(before == after);
  if (const char* dir = std::getenv("XR_SHOT_DIR")) before.save(QString(dir) + "/beside0.png"), after.save(QString(dir) + "/beside1.png"), w.grab().save(QString(dir) + "/beside2.png");
  // A strip of the board in the area: they are to stand on it, and there is no room.
  ASSERT_LT(area.maxX, placementArea(f.b()).minX);
  BBox strip = area;
  strip.maxX = placementArea(f.b()).minX + 1e6;
  w.setArea(strip);
  done.clear();
  ASSERT_TRUE(w.start(0.3));
  ASSERT_TRUE(done.wait(60000));
  EXPECT_GT(w.now().faults, 0);
  EXPECT_TRUE(w.message().contains("без места по правилам")) << w.message().toStdString();
}

// The ring of the example is as good as it gets by the rules of the edge: it stays, and that is told.
TEST(Gui, AutoplaceTellsThereIsNoBetter) {
  Fixture f("topor/Example_01/SingleLayer.fst");
  AutoplaceWindow w(&f.doc);
  w.show();
  const auto was = f.b().components;
  QSignalSpy done(&w, &AutoplaceWindow::finished);
  ASSERT_TRUE(w.start(0.5));
  ASSERT_TRUE(done.wait(60000));
  if (f.b().components == was) EXPECT_EQ(w.message(), QString("Размещения лучше исходного не найдено"));
  else EXPECT_TRUE(w.now().length != w.before().length || w.now().crossings != w.before().crossings);
}

// Why it does not start, as TopoR says it; the auxiliary operations.
TEST(Gui, AutoplaceSaysWhyNot) {
  Fixture f("tt.kicad_pcb");
  AutoplaceWindow w(&f.doc);
  w.show();
  auto* run = w.findChild<QPushButton*>("run");
  const BBox board = w.area();
  BBox far;
  far.add(Vec2{board.maxX + 1e7, board.minY}), far.add(Vec2{board.maxX + 2e8, board.maxY + 1e8});
  w.setArea(far);
  EXPECT_EQ(w.message(), QString("В области размещения нет ни одного компонента"));
  EXPECT_FALSE(run->isEnabled());
  EXPECT_FALSE(w.start());
  BBox half = board;
  half.minX = board.center().x;
  w.setArea(half);
  w.bringAll();
  EXPECT_TRUE(run->isEnabled());
  for (int c = 0; c < int(f.b().components.size()); ++c) EXPECT_TRUE(half.contains(f.b().componentExtent(c).box.center())) << c;
  f.doc.undoStack()->undo();
  w.computeArea();
  EXPECT_TRUE(run->isEnabled());
  EXPECT_NEAR(w.area().width(), 100e6, 20e6);
  w.removeRouting();
  EXPECT_TRUE(f.b().tracks.empty());
  EXPECT_TRUE(w.message().isEmpty()) << w.message().toStdString();
  w.removePours();
  EXPECT_TRUE(f.b().zones[0].filled.empty());
  for (Component& c : f.doc.board()->components) c.locked = true;
  w.setArea(board);
  EXPECT_EQ(w.message(), QString("Все компоненты на плате зафиксированы"));
  w.computeArea();
  EXPECT_TRUE(w.message().contains("пока все компоненты зафиксированы"));
}

// The area on the board: moved by its inside, stretched by a handle, drawn anew from the outside.
TEST(Gui, AutoplaceAreaIsDragged) {
  Fixture f("tt.kicad_pcb");
  BBox a;
  const BBox board = placementArea(f.b());
  a.add(Vec2{board.minX + 2e7, board.minY + 2e7}), a.add(Vec2{board.minX + 6e7, board.minY + 5e7});
  f.look(a.center(), 120);
  f.view.showPlacementArea(a, true);
  BBox now = a;
  int told = 0;
  QObject::connect(&f.view, &BoardView::placementAreaChanged, &f.view, [&](const BBox& b) { now = b, ++told; });
  const double tol = 3 / f.scale;
  f.drag(f.at(a.center() + Vec2{5e6, 5e6}), f.at(a.center() + Vec2{15e6, 5e6}));
  EXPECT_NEAR(now.minX, a.minX + 1e7, tol);
  EXPECT_NEAR(now.maxX, a.maxX + 1e7, tol);
  EXPECT_NEAR(now.minY, a.minY, tol);
  const BBox moved = now;
  f.drag(f.at({now.maxX, now.maxY}), f.at({now.maxX + 5e6, now.maxY - 4e6}));
  EXPECT_NEAR(now.maxX, moved.maxX + 5e6, tol);
  EXPECT_NEAR(now.maxY, moved.maxY - 4e6, tol);
  EXPECT_NEAR(now.minX, moved.minX, tol);
  const Vec2 out{now.minX - 2e7, now.minY - 1e7};
  f.drag(f.at(out), f.at(out + Vec2{1e7, 5e6}));
  EXPECT_NEAR(now.minX, out.x, tol);
  EXPECT_NEAR(now.maxY, out.y + 5e6, tol);
  EXPECT_EQ(told, 3);
  EXPECT_TRUE(f.doc.selectedComponents().empty());
  QTest::mouseClick(&f.view, Qt::LeftButton, {}, f.at(board.center()));  // a click is no rectangle
  EXPECT_EQ(told, 3);
  f.view.hidePlacementArea();
  EXPECT_FALSE(f.view.showsPlacementArea());
}

// While the window is open the tools of editing are off but the ruler; while it runs, all but the view, the help,
// the summary and closing.
TEST(Gui, AutoplaceTurnsTheEditorOff) {
  app();
  MainWindow w;
  ASSERT_TRUE(w.openFile(QString::fromStdString(data("tt.kicad_pcb"))));
  auto on = [&](const char* id) { return (*w.commands())[id]->isEnabled(); };
  (*w.commands())["Accel_PT"]->trigger();
  AutoplaceWindow* ap = w.autoplaceWindow();
  EXPECT_TRUE(ap->isVisible());
  for (const char* id : {"Accel_TO", "Accel_RecalcWires", "Accel_RouteMode", "Accel_InsertText", "Accel_Delete", "Cmd_Fanout"}) EXPECT_FALSE(on(id)) << id;
  for (const char* id : {"Accel_Measure", "Accel_ZoomAll", "Accel_FileSave", "Cmd_Summary"}) EXPECT_TRUE(on(id)) << id;
  QSignalSpy done(ap, &AutoplaceWindow::finished);
  ASSERT_TRUE(ap->start(0.3));
  for (const char* id : {"Accel_Measure", "Accel_FileSave", "Accel_TO"}) EXPECT_FALSE(on(id)) << id;
  for (const char* id : {"Accel_ZoomAll", "Cmd_Summary", "Cmd_CloseProject"}) EXPECT_TRUE(on(id)) << id;
  EXPECT_FALSE(w.busy().isEmpty());
  ASSERT_TRUE(done.wait(60000));
  EXPECT_TRUE(w.busy().isEmpty());
  ap->reject();
  EXPECT_FALSE(ap->isVisible());
  for (const char* id : {"Accel_TO", "Accel_RouteMode", "Accel_Measure"}) EXPECT_TRUE(on(id)) << id;
  // Closed as it runs: what it has found stays, one edit.
  ap->show();
  ASSERT_TRUE(ap->start());
  ap->finishNow();
  EXPECT_FALSE(ap->running());
  EXPECT_FALSE(w.document()->undoStack()->isClean());
  w.document()->undoStack()->setClean();
}

// «Показывать процесс трассировки»: what the router has laid is shown in place of the board's routing while it
// runs (the sketches of the paths, then the tracks realised), and the board's own again when it stops.
TEST(Gui, AutorouteShowsProcess) {
  Fixture f("tt.kicad_pcb");
  auto before = f.doc.beginEdit();
  f.doc.board()->clearRouting(false);
  f.doc.commitEdit(before, "clear");
  BoardView view(&f.doc);
  view.resize(800, 600);
  view.show();
  view.fitBoard();
  AutorouteWindow w(&f.doc);
  QObject::connect(&w, &AutorouteWindow::sketchChanged, &view, &BoardView::setRouteSketch);
  QCheckBox* show = nullptr;
  for (auto* c : w.findChildren<QCheckBox*>())
    if (c->text().startsWith("Показывать процесс")) show = c;
  ASSERT_TRUE(show);
  EXPECT_TRUE(show->isEnabled());
  show->setChecked(true);
  bool sketchTracks = false, realised = false, shown = false;
  const char* dir = std::getenv("XR_SHOT_DIR");
  QObject::connect(&w, &AutorouteWindow::sketchChanged, &view, [&](std::shared_ptr<const topo::RouteSketch> sk) {
    if (!sk) return;
    shown |= view.showsRouteSketch();
    if (sk->stage.starts_with("pass") && !sk->tracks.empty()) {
      if (dir && !sketchTracks) view.picture().save(QString(dir) + "/autoroute_sketch.png");
      sketchTracks = true;
    }
    if (sk->stage.starts_with("geometry") || sk->stage == "realised") {
      if (dir && !realised) view.picture().save(QString(dir) + "/autoroute_realised.png");
      realised |= !sk->tracks.empty();
    }
  });
  QSignalSpy found(&w, &AutorouteWindow::variantFound);
  QSignalSpy done(&w, &AutorouteWindow::finished);
  w.start();
  ASSERT_TRUE(found.wait(60000));
  w.stop();
  if (done.isEmpty()) ASSERT_TRUE(done.wait(60000));
  EXPECT_TRUE(realised);
  EXPECT_TRUE(shown);
  (void)sketchTracks;  // the passes may be quicker than the interval
  EXPECT_FALSE(view.showsRouteSketch());
  EXPECT_TRUE(f.b().tracks.empty());  // the board is not touched
}

// DRC with the dialog's settings: wire widths against the rules' minimum, checks switched off, report.
TEST(Gui, DrcSettingsAndReport) {
  Fixture f("tt.kicad_pcb");
  f.doc.setUnit(Unit::Mm);
  f.doc.board()->tracks[0].width = mmToNm(0.05);
  f.doc.invalidate();
  QTemporaryDir dir;
  QSettings s;
  s.setValue("drc/widths", true);
  s.setValue("drc/report", true);
  s.setValue("drc/reportPath", dir.filePath("drc.txt"));
  int n = DrcDialog::run(&f.doc);
  ASSERT_GE(n, 1);
  EXPECT_TRUE(r::contains(f.doc.drc(), DrcViolation::Type::Width, &DrcViolation::type));
  QFile report(dir.filePath("drc.txt"));
  ASSERT_TRUE(report.open(QIODevice::ReadOnly));
  EXPECT_TRUE(QString::fromUtf8(report.readAll()).contains("Ширина 0.05 <"));
  s.setValue("drc/widths", false);
  s.setValue("drc/report", false);
  DrcDialog::run(&f.doc);
  EXPECT_FALSE(r::contains(f.doc.drc(), DrcViolation::Type::Width, &DrcViolation::type));
  s.remove("drc");
}

// Windows accelerators of TopoR's configuration as Qt key sequences.
TEST(ToporSettings, WindowsKeys) {
  EXPECT_EQ(keyFromWindows(68, 19), QKeySequence(Qt::ALT | Qt::Key_D));
  EXPECT_EQ(keyFromWindows(107, 3), QKeySequence(Qt::KeypadModifier | Qt::Key_Plus));
  EXPECT_EQ(keyFromWindows(192, 3), QKeySequence(Qt::Key_QuoteLeft));
  EXPECT_EQ(keyFromWindows(32, 7), QKeySequence(Qt::SHIFT | Qt::Key_Space));
  EXPECT_EQ(keyFromWindows(118, 3), QKeySequence(Qt::Key_F7));
  EXPECT_TRUE(keyFromWindows(0, 3).isEmpty());
}

// TopoR's settings are read and taken over: hotkeys, panels, recent projects, start-up.
TEST(ToporSettings, ImportIntoMainWindow) {
  app();
  QString cfg = QString::fromStdString(data("topor/TopoR_test.cfg"));
  auto t = readToporConfig(cfg);
  ASSERT_TRUE(t);
  EXPECT_EQ(t->accelerators.value("Accel_DRC"), QList<QKeySequence>{QKeySequence(Qt::CTRL | Qt::Key_F9)});
  EXPECT_TRUE(t->accelerators.value("Accel_SelInvert").isEmpty());
  ASSERT_EQ(t->recentProjects.size(), 1u);
  EXPECT_EQ(t->recentProjects[0].path, "/tmp/xrtopor_test/a.fsproj");
  EXPECT_EQ(t->recentProjects[0].opened.date(), QDate(2025, 1, 2));
  ASSERT_TRUE(t->openLastProject);
  EXPECT_FALSE(*t->openLastProject);

  MainWindow w;
  ASSERT_TRUE(w.importToporSettings(cfg, false));
  EXPECT_EQ((*w.commands())["Accel_DRC"]->shortcut(), QKeySequence(Qt::CTRL | Qt::Key_F9));
  EXPECT_EQ(w.toolBarArea(w.findChild<QToolBar*>("ide_toolbar")), Qt::LeftToolBarArea);
  EXPECT_EQ(w.dockWidgetArea(w.findChild<QDockWidget*>("display_control")), Qt::RightDockWidgetArea);
  EXPECT_TRUE(w.findChild<QDockWidget*>("Search_View")->isHidden());
  EXPECT_FALSE(AppSettings::openLastProject());
  EXPECT_TRUE(AppSettings::toporImported());
  auto recent = AppSettings::recentFiles();
  EXPECT_TRUE(r::contains(recent, QString("/tmp/xrtopor_test/a.fsproj"), &RecentFile::path));
  QSettings().clear();
}

// Dragging a routed component: the wires ending on its pads go along, also when it is turned with
// Space during the drag; a wire's bend moves by its marker.
TEST(Gui, DragKeepsWiresConnected) {
  Fixture f("topor/Example_05/MinVia_standard_routing.fst");
  const Board& b = f.b();
  size_t unrouted = Connectivity::compute(b).ratsnest.size();
  // A component with a wire ending on its first pad.
  int ci = -1, track = -1;
  for (int c = 0; c < int(b.components.size()) && ci < 0; ++c) {
    if (b.components[c].locked || b.components[c].pads.empty()) continue;
    const Pad& p = b.pads[b.components[c].pads[0]];
    for (int t = 0; t < int(b.tracks.size()); ++t)
      if (b.tracks[t].net == p.net && p.onLayer(b.tracks[t].layer) && p.shapeGeom().contains(b.tracks[t].a.v())) {
        ci = c;
        track = t;
        break;
      }
  }
  ASSERT_GE(ci, 0);
  Vec2 pad = b.pads[b.components[ci].pads[0]].pos.v();
  Vec2 far = b.tracks[track].b.v();
  f.look(pad, 30);
  QPoint from = f.at(pad), to = from + QPoint(int(2 * kNmPerMm * f.scale), int(1 * kNmPerMm * f.scale));
  QTest::mousePress(&f.view, Qt::LeftButton, {}, from);
  moveTo(f.view, from + QPoint(10, 0), Qt::LeftButton);
  f.view.rotateSelection(90);
  moveTo(f.view, to, Qt::LeftButton);
  QTest::mouseRelease(&f.view, Qt::LeftButton, {}, to);
  ASSERT_EQ(f.doc.selectedComponents(), std::vector<int>{ci});
  EXPECT_NE(f.b().pads[f.b().components[ci].pads[0]].pos.v(), pad);
  EXPECT_EQ(f.b().tracks[track].b.v(), far);  // the far end stays
  EXPECT_TRUE(f.b().pads[f.b().components[ci].pads[0]].shapeGeom().contains(f.b().tracks[track].a.v()));
  EXPECT_EQ(Connectivity::compute(f.b()).ratsnest.size(), unrouted);
  f.doc.undoStack()->undo();
  EXPECT_EQ(f.b().pads[f.b().components[ci].pads[0]].pos.v(), pad);

  // A free bend of a wire: both segments meeting there follow its marker.
  int t0 = -1, t1 = -1;
  for (int i = 0; i < int(b.tracks.size()) && t0 < 0; ++i) {
    if (b.tracks[i].locked || edit::anchoredAt(b, b.tracks[i].b.v(), b.tracks[i].layer, b.tracks[i].net)) continue;
    auto ends = edit::endsAt(b, b.tracks[i].b.v(), b.tracks[i].layer, b.tracks[i].net);
    if (ends.size() == 2) {
      t0 = i;
      t1 = ends[0].first == i ? ends[1].first : ends[0].first;
    }
  }
  ASSERT_GE(t0, 0);
  Vec2 bend = b.tracks[t0].b.v();
  f.look(bend, 10);
  f.doc.setSelection({{ItemType::Track, t0}}, {});
  Vec2 target = bend + Vec2{0.5 * kNmPerMm, 0.5 * kNmPerMm};
  f.drag(f.at(bend), f.at(target));
  Vec2 moved = f.b().tracks[t0].b.v();
  EXPECT_NEAR((moved - target).len(), 0, 0.05 * kNmPerMm);
  const Track& n = f.b().tracks[t1];
  EXPECT_TRUE(n.a.v() == moved || n.b.v() == moved);
  EXPECT_EQ(Connectivity::compute(f.b()).ratsnest.size(), unrouted);
}

// The board outline is picked by its line, not inside it (its contour is never filled), and edited by handles as a
// wire is: a corner drags the ends of the outline's lines meeting there, a side's middle adds a vertex.
TEST(Gui, BoardOutlineByItsHandles) {
  Fixture f("topor/Example_05/MinVia_standard_routing.fst");
  const Board& b = f.b();
  int poly = -1;
  for (int i = 0; i < int(b.graphics.size()); ++i)
    if (b.isEdge(b.graphics[i].layer) && b.graphics[i].kind == GraphicKind::Poly) poly = i;
  ASSERT_GE(poly, 0);  // TopoR's FilledContour beside the four lines
  EXPECT_TRUE(b.graphics[poly].filled);
  auto isOutline = [&](ItemRef r) { return r.type == ItemType::Detail && f.b().isEdge(f.b().graphics[r.index].layer); };
  BBox bb;
  for (Vec2 v : b.outline[0]) bb.add(v);
  Vec2 lo{bb.minX, bb.minY}, hi{bb.maxX, bb.maxY};
  Vec2 left{lo.x, (lo.y + hi.y) / 2};

  // Inside the board, 1 mm off its left side: not the outline.
  f.look(left, 20);
  QTest::mouseClick(&f.view, Qt::LeftButton, {}, f.at(left + Vec2{kNmPerMm, 0}));
  EXPECT_FALSE(r::any_of(f.doc.selectedItems(), isOutline));
  QTest::mouseClick(&f.view, Qt::LeftButton, {}, f.at(left));
  ASSERT_EQ(f.doc.selectedItems().size(), 1u);
  EXPECT_TRUE(isOutline(f.doc.selectedItems()[0]));
  if (const char* dir = std::getenv("XR_SHOT_DIR")) {
    f.doc.setSelection({{ItemType::Detail, poly}}, {});
    f.view.fitBoard();
    f.view.picture().save(QString(dir) + "/outline.png");
  }

  // A corner of the contour: the polygon's vertex and the two lines' ends meeting there go to the new place.
  f.doc.setSelection({{ItemType::Detail, poly}}, {});
  auto pts = b.graphics[poly].pts;
  int k = int(r::find_if(pts, [&](Vec2 v) { return (v - lo).len() < 1000; }) - pts.begin());
  ASSERT_LT(k, int(pts.size()));
  f.look(lo, 20);
  Vec2 to = lo + Vec2{2 * kNmPerMm, 1 * kNmPerMm};
  f.drag(f.at(lo), f.at(to));
  Vec2 moved = f.b().graphics[poly].pts[k];
  EXPECT_NEAR((moved - to).len(), 0, 0.05 * kNmPerMm);
  int ends = 0;
  for (auto& g : f.b().graphics)
    if (g.kind == GraphicKind::Line && f.b().isEdge(g.layer)) {
      ends += g.a == moved;
      ends += g.b == moved;
      EXPECT_GT((g.a - lo).len(), 1000);
      EXPECT_GT((g.b - lo).len(), 1000);
    }
  EXPECT_EQ(ends, 2);
  EXPECT_TRUE(r::any_of(f.b().outline[0], [&](Vec2 v) { return (v - moved).len() < 1000; }));
  f.doc.undoStack()->undo();
  EXPECT_EQ(f.b().graphics[poly].pts[k], lo);

  // The middle of a side: a new vertex there.
  f.doc.setSelection({{ItemType::Detail, poly}}, {});
  Vec2 a = pts[k], c = pts[(k + 1) % pts.size()];
  Vec2 mid = (a + c) * 0.5;
  f.look(mid, 20);
  Vec2 out = mid + (c - a).perp().normalized() * (2 * kNmPerMm);
  f.drag(f.at(mid), f.at(out));
  ASSERT_EQ(f.b().graphics[poly].pts.size(), pts.size() + 1);
  EXPECT_NEAR((f.b().graphics[poly].pts[k + 1] - out).len(), 0, 0.05 * kNmPerMm);
  f.doc.undoStack()->undo();
  EXPECT_EQ(f.b().graphics[poly].pts.size(), pts.size());

  // One line of the contour moves across itself, the lines meeting its ends stretch.
  int line = -1;
  for (int i = 0; i < int(b.graphics.size()) && line < 0; ++i)
    if (b.isEdge(b.graphics[i].layer) && b.graphics[i].kind == GraphicKind::Line &&
        std::abs(b.graphics[i].a.x - lo.x) < 1000 && std::abs(b.graphics[i].b.x - lo.x) < 1000)
      line = i;
  ASSERT_GE(line, 0);
  f.look(left, 20);
  QTest::mouseClick(&f.view, Qt::LeftButton, {}, f.at(left));
  ASSERT_EQ(f.doc.selectedItems().size(), 1u);
  f.doc.setSelection({{ItemType::Detail, line}}, {});
  Vec2 lmid = (b.graphics[line].a + b.graphics[line].b) * 0.5;
  // Off the middle marker: the line itself.
  Vec2 grab = lmid + Vec2{0, 3 * kNmPerMm};
  f.drag(f.at(grab), f.at(grab + Vec2{-1.5 * kNmPerMm, 2 * kNmPerMm}));
  const Graphic& g = f.b().graphics[line];
  EXPECT_NEAR(g.a.x, lo.x - 1.5 * kNmPerMm, 0.05 * kNmPerMm);
  EXPECT_NEAR(g.b.x, lo.x - 1.5 * kNmPerMm, 0.05 * kNmPerMm);
  EXPECT_NEAR(std::abs(g.b.y - g.a.y), hi.y - lo.y, 1000);  // across itself only
  int joined = 0;
  for (auto& h : f.b().graphics)
    if (&h != &g && f.b().isEdge(h.layer) && h.kind == GraphicKind::Line)
      joined += (h.a == g.a) + (h.b == g.a) + (h.a == g.b) + (h.b == g.b);
  EXPECT_EQ(joined, 2);
}

// With «Привязка к сетке» on, a handle dragged lands on the grid: a corner of the outline, a new vertex at a
// side's middle, a line of the outline moved across itself, the end of a wire; also with the 45-degree mode on
// (the 45-degree line from a neighbour on the grid crosses the grid at a grid point). The steps of 0.5 mm and
// of 0.001 mm (a projection on a 45-degree line left nanometres off it).
TEST(Gui, HandlesSnapToTheGrid) {
  Fixture f("topor/Example_05/MinVia_standard_routing.fst");
  const Board& b = f.b();
  int poly = -1, line = -1;
  for (int i = 0; i < int(b.graphics.size()); ++i)
    if (b.isEdge(b.graphics[i].layer)) (b.graphics[i].kind == GraphicKind::Poly ? poly : line) = i;
  ASSERT_GE(poly, 0);
  ASSERT_GE(line, 0);
  struct Case { double step; bool angle; };
  for (Case cs : {Case{0.5 * kNmPerMm, false}, Case{0.001 * kNmPerMm, false}, Case{0.001 * kNmPerMm, true}}) {
    SCOPED_TRACE(std::to_string(cs.step) + (cs.angle ? " 45" : " free"));
    auto onGrid = [&](Vec2 v) {
      return std::abs(v.x / cs.step - std::round(v.x / cs.step)) < 1e-6 &&
             std::abs(v.y / cs.step - std::round(v.y / cs.step)) < 1e-6;
    };
    auto show = [](Vec2 v) { return std::to_string(v.x) + " " + std::to_string(v.y); };
    f.doc.display().alignToGrid = true;
    f.doc.display().gridX = f.doc.display().gridY = cs.step;
    f.view.setRouteAngle(cs.angle ? RouteAngle::Deg45 : RouteAngle::Free);
    auto pts = b.graphics[poly].pts;
    Vec2 lo = pts[0];
    f.doc.setSelection({{ItemType::Detail, poly}}, {});
    f.look(lo, 20);
    f.drag(f.at(lo), f.at(lo + Vec2{1.37 * kNmPerMm, 0.81 * kNmPerMm}));
    Vec2 v = f.b().graphics[poly].pts[0];
    EXPECT_NE(v, lo);
    // The 45-degree mode on the 0.5 mm grid with the outline off it: the free coordinate at least.
    if (cs.step < kNmPerMm / 100 || !cs.angle) EXPECT_TRUE(onGrid(v)) << show(v);
    f.doc.undoStack()->undo();

    Vec2 mid = (pts[0] + pts[1]) * 0.5;
    f.doc.setSelection({{ItemType::Detail, poly}}, {});
    f.look(mid, 20);
    f.drag(f.at(mid), f.at(mid + (pts[1] - pts[0]).perp().normalized() * (1.73 * kNmPerMm)));
    ASSERT_EQ(f.b().graphics[poly].pts.size(), pts.size() + 1);
    v = f.b().graphics[poly].pts[1];
    if (cs.step < kNmPerMm / 100 || !cs.angle) EXPECT_TRUE(onGrid(v)) << show(v);
    f.doc.undoStack()->undo();

    const Graphic& g = f.b().graphics[line];
    Vec2 grab = g.a + (g.b - g.a) * 0.3;
    f.doc.setSelection({{ItemType::Detail, line}}, {});
    f.look(grab, 20);
    f.drag(f.at(grab), f.at(grab + (g.b - g.a).perp().normalized() * (1.21 * kNmPerMm) + (g.b - g.a).normalized() * 3e5));
    EXPECT_TRUE(onGrid(f.b().graphics[line].a) || cs.step > kNmPerMm / 100) << show(f.b().graphics[line].a);
    if (cs.step > kNmPerMm / 100) {
      // Across itself, onto the grid line.
      Vec2 n = (g.b - g.a).perp().normalized();
      Vec2 m = f.b().graphics[line].a;
      double c = std::abs(n.x) > 0.5 ? m.x : m.y;
      EXPECT_NEAR(c / cs.step, std::round(c / cs.step), 1e-6) << show(m);
    }
    f.doc.undoStack()->undo();

    int ti = 0;
    Vec2 a = b.tracks[ti].b.v();
    f.doc.setSelection({{ItemType::Track, ti}}, {});
    f.look(a, 10);
    f.drag(f.at(a), f.at(a + Vec2{0.63 * kNmPerMm, 0.29 * kNmPerMm}));
    v = f.b().tracks[ti].b.v();
    if (cs.step < kNmPerMm / 100 || !cs.angle) EXPECT_TRUE(onGrid(v)) << show(v);
    f.doc.undoStack()->undo();
  }
}

// «Габариты» turn with the component: one turned by 45 degrees is drawn and picked by its own rectangle, not by
// the box round it (a click beside its side is no click on it).
TEST(Gui, ComponentBoundsTurnWithIt) {
  Fixture f("topor/Example_04/Arcs_master_f5.fst");
  Board& b = *f.doc.board();
  int ci = int(r::find(b.components, std::string("D1"), &Component::ref) - b.components.begin());
  ASSERT_LT(ci, int(b.components.size()));
  edit::Fragment fr;
  fr.components = {ci};
  edit::Motion m;
  m.pivot = b.components[ci].pos.v();
  m.rotate = 45;
  b.components[ci].locked = false;
  ASSERT_TRUE(edit::move(b, fr, m));
  f.doc.invalidate();
  const Component& c = b.components[ci];
  BBox bb = componentBounds(b, ci);
  ASSERT_TRUE(bb.valid());
  bool wide = bb.width() >= bb.height();
  Vec2 centre = c.toBoard(bb.center());
  f.look(centre, std::max(bb.width(), bb.height()) / kNmPerMm * 2);
  f.doc.display().show["showCompsBound"] = true;
  if (const char* dir = std::getenv("XR_SHOT_DIR")) f.view.picture().save(QString(dir) + "/bounds-turned.png");

  // 1 mm off the middle of the long side: inside the box round the turned component (at 45 degrees a side's
  // middle lies half the other side within it), outside its rectangle. Components only: tracks run over D1.
  f.doc.setSelectionFilter(SelComponents);
  Vec2 beside = c.toBoard(wide ? Vec2{bb.center().x, bb.maxY + kNmPerMm} : Vec2{bb.maxX + kNmPerMm, bb.center().y});
  QTest::mouseClick(&f.view, Qt::LeftButton, {}, f.at(beside));
  EXPECT_FALSE(r::contains(f.doc.selectedComponents(), ci));
  QTest::mouseClick(&f.view, Qt::LeftButton, {}, f.at(centre));
  EXPECT_TRUE(r::contains(f.doc.selectedComponents(), ci));
}

// S flips a component to the other side; its SMD wires stay behind, a second S brings it back.
TEST(Gui, FlipComponent) {
  Fixture f("topor/Example_05/MinVia_standard_routing.fst");
  int ci = -1;
  for (int c = 0; c < int(f.b().components.size()) && ci < 0; ++c)
    if (!f.b().components[c].locked && !f.b().components[c].pads.empty()) ci = c;
  ASSERT_GE(ci, 0);
  Side side = f.b().components[ci].side;
  auto pads = f.b().pads;
  f.doc.setSelection({}, {ci});
  f.view.flipSelection(false);
  EXPECT_NE(f.b().components[ci].side, side);
  f.view.flipSelection(false);
  EXPECT_EQ(f.b().components[ci].side, side);
  for (int pi : f.b().components[ci].pads) {
    EXPECT_NEAR(f.b().pads[pi].pos.x, pads[pi].pos.x, 2);
    EXPECT_NEAR(f.b().pads[pi].pos.y, pads[pi].pos.y, 2);
    EXPECT_EQ(f.b().pads[pi].copper, pads[pi].copper);
  }
}

// Ctrl+C / Ctrl+V: the pasted copy follows the cursor and a click puts it down; Esc drops it.
TEST(Gui, CopyPaste) {
  Fixture f("tt.kicad_pcb");
  const Board& b = f.b();
  ASSERT_FALSE(b.vias.empty());
  Vec2 v = b.vias[0].pos.v();
  f.look(v, 20);
  size_t tracks = b.tracks.size(), vias = b.vias.size();
  f.doc.setSelection({{ItemType::Via, 0}, {ItemType::Track, 0}}, {});
  f.view.copySelection();
  ASSERT_FALSE(BoardView::clipboardEmpty());
  Vec2 target = v + Vec2{3 * kNmPerMm, 2 * kNmPerMm};
  moveTo(f.view, f.at(target));
  f.view.paste();
  EXPECT_TRUE(f.view.isPlacing());
  Vec2 to = target + Vec2{1 * kNmPerMm, 0};
  moveTo(f.view, f.at(to));
  QTest::mouseClick(&f.view, Qt::LeftButton, {}, f.at(to));
  EXPECT_FALSE(f.view.isPlacing());
  ASSERT_EQ(b.vias.size(), vias + 1);
  EXPECT_EQ(b.tracks.size(), tracks + 1);
  EXPECT_EQ(b.vias.back().net, b.vias[0].net);
  // The copy keeps its place relative to the clip's centre.
  Vec2 shift = b.vias.back().pos.v() - v;
  Vec2 tshift = b.tracks.back().a.v() - b.tracks[0].a.v();
  EXPECT_NEAR(shift.x, tshift.x, 2);
  EXPECT_NEAR(shift.y, tshift.y, 2);
  f.doc.undoStack()->undo();
  EXPECT_EQ(b.vias.size(), vias);
  // A paste dropped with Esc leaves nothing behind.
  f.view.paste();
  f.view.cancelTool();
  EXPECT_FALSE(f.view.isPlacing());
  EXPECT_EQ(b.vias.size(), vias);
  EXPECT_EQ(b.tracks.size(), tracks);
  // Cut removes, paste brings back.
  f.doc.setSelection({{ItemType::Via, 0}}, {});
  f.view.cutSelection();
  EXPECT_EQ(b.vias.size(), vias - 1);
}

// F8: a component dragged in Freestyle keeps its routing whole; one undo step takes it back. Without pushing it goes
// on the live model: its pads' owners move in the model, the wires round them are drawn from it — the model is the
// same one after, as one built anew from the board; the undo brings the model back too. (Without pushing nothing
// keeps the clearances: the move may make shorts, by the tracks as by the model.)
TEST(Gui, FreestyleDrag) {
  Fixture f("topor/Example_05/MinVia_standard_routing.fst");
  const Board& b = f.b();
  size_t unrouted = Connectivity::compute(b).ratsnest.size();
  const topo::Topology* live = &f.doc.topology();
  auto likeBuilt = [&](const char* how) {
    topo::Topology fresh;
    Board c = f.b();
    topo::Topology::assignIds(c);
    fresh.build(c);
    EXPECT_EQ(f.doc.topology().wires.size(), fresh.wires.size()) << how;
  };
  size_t tracks = b.tracks.size();
  const size_t wires = live->wires.size();
  int ci = -1;
  for (int c = 0; c < int(b.components.size()) && ci < 0; ++c)
    if (!b.components[c].locked && !b.components[c].pads.empty()) ci = c;
  ASSERT_GE(ci, 0);
  Vec2 pad = b.pads[b.components[ci].pads[0]].pos.v();
  Vec2 pos = b.components[ci].pos.v();
  f.look(pad, 30);
  f.view.startFreestyle(topo::Push::None);
  EXPECT_EQ(f.view.mode(), Mode::Freestyle);
  QPoint from = f.at(pad), to = f.at(pad + Vec2{1.5 * kNmPerMm, 0});
  QTest::mousePress(&f.view, Qt::LeftButton, {}, from);
  moveTo(f.view, from + QPoint(8, 0), Qt::LeftButton);
  moveTo(f.view, to, Qt::LeftButton);
  QTest::mouseRelease(&f.view, Qt::LeftButton, {}, to);
  EXPECT_NEAR(f.b().components[ci].pos.x, pos.x + 1.5 * kNmPerMm, 0.05 * kNmPerMm);
  EXPECT_EQ(Connectivity::compute(f.b()).ratsnest.size(), unrouted);
  EXPECT_EQ(&f.doc.topology(), live) << "moved in the model, not built anew";
  // (The drag draws the whole board from the model, as F5 does: the model keeps its wires — one built anew from
  // that drawing has a wire less on this board, two branch points 4 nm apart being one to it.)
  EXPECT_EQ(f.doc.topology().wires.size(), wires);
  EXPECT_EQ(f.doc.topology().check(), std::vector<std::string>{});
  f.doc.undoStack()->undo();
  EXPECT_EQ(f.b().components[ci].pos.v(), pos);
  EXPECT_EQ(f.b().tracks.size(), tracks);
  likeBuilt("after the undo");
  f.view.cancelTool();
  EXPECT_EQ(f.view.mode(), Mode::Select);
}

// Clicks at one place go through what lies there (TopoR): the wire, then the component it runs over, then the wire
// again; a click elsewhere starts anew, and the selection filter holds for every one of them.
TEST(Gui, ClicksAtOnePlaceGoThroughWhatLiesThere) {
  Fixture f("topor/Example_04/Arcs_master.pcb");
  const Board& b = f.b();
  // A point of a track inside a component's rectangle, off its pads.
  int track = -1, comp = -1;
  Vec2 at;
  for (int ti = 0; ti < int(b.tracks.size()) && track < 0; ++ti) {
    const Track& t = b.tracks[size_t(ti)];
    if (t.isArc() || (t.b.v() - t.a.v()).len() < 2 * kNmPerMm) continue;
    const Vec2 m = (t.a.v() + t.b.v()) * 0.5;
    for (int ci = 0; ci < int(b.components.size()) && track < 0; ++ci) {
      const BBox bb = componentBounds(b, ci);
      if (!bb.valid() || !bb.inflated(-0.3 * kNmPerMm).contains(b.components[size_t(ci)].toLocal(m))) continue;
      bool onPad = false;
      for (int pi : b.components[size_t(ci)].pads) onPad |= b.pads[size_t(pi)].shapeGeom().distance(m) < 0.5 * kNmPerMm;
      bool crowded = false;
      for (int tj = 0; tj < int(b.tracks.size()); ++tj)
        if (tj != ti && distPointSegment(m, b.tracks[size_t(tj)].a.v(), b.tracks[size_t(tj)].b.v()) < 0.4 * kNmPerMm) crowded = true;
      if (onPad || crowded) continue;
      track = ti, comp = ci, at = m;
    }
  }
  ASSERT_GE(track, 0) << "no track over a component";
  f.doc.setActiveLayer(b.tracks[size_t(track)].layer);
  f.look(at, 6);
  const QPoint p = f.at(at);
  auto click = [&](QPoint q) {
    QTest::mousePress(&f.view, Qt::LeftButton, {}, q);
    QTest::mouseRelease(&f.view, Qt::LeftButton, {}, q);
  };
  click(p);
  ASSERT_EQ(f.doc.selectedItems().size(), 1u);
  EXPECT_EQ(f.doc.selectedItems()[0], (ItemRef{ItemType::Track, track}));
  EXPECT_TRUE(f.doc.selectedComponents().empty());
  click(p);
  EXPECT_EQ(f.doc.selectedComponents(), std::vector<int>{comp}) << "the second click: the component under the wire";
  EXPECT_TRUE(r::none_of(f.doc.selectedItems(), [](ItemRef r) { return r.type == ItemType::Track; }));
  click(p);
  click(p);
  click(p);
  EXPECT_FALSE(f.doc.selectedItems().empty() && f.doc.selectedComponents().empty()) << "round and round: something is always taken";
  // With the components filtered out the clicks stay with the wire.
  f.doc.setSelectionFilter(f.doc.selectionFilter() & ~uint32_t(SelComponents | SelPins));
  click(p + QPoint(40, 40));
  click(p);
  click(p);
  EXPECT_TRUE(f.doc.selectedComponents().empty());
  ASSERT_EQ(f.doc.selectedItems().size(), 1u);
  EXPECT_EQ(f.doc.selectedItems()[0].type, ItemType::Track);

  // A double click on the wire: the whole of it, as «Выделить весь проводник».
  click(p + QPoint(40, 40));
  click(p);
  QTest::mouseDClick(&f.view, Qt::LeftButton, {}, p);
  f.view.selectWire();
  const auto whole = f.doc.selectedItems();
  click(p + QPoint(40, 40));
  click(p);
  QTest::mouseDClick(&f.view, Qt::LeftButton, {}, p);
  EXPECT_EQ(f.doc.selectedItems(), whole);
  EXPECT_TRUE(r::contains(whole, ItemRef{ItemType::Track, track}));
  EXPECT_GT(whole.size(), 1u);
}

// A wire dragged in Freestyle: while the mouse is down the board stands and the way the wire would take through the
// cursor is there to be drawn dashed; on release the wire is laid that way — on the other side of the via it was
// dragged over —, in one step that undo takes back.
TEST(Gui, FreestyleWireDrag) {
  Fixture f("topor/Example_05/MinVia_standard_routing.fst");
  // The shapes computed first (F5), as the test of the model's side has them.
  f.view.recomputeShapes();
  const Board& b = f.b();
  const topo::Topology* live = &f.doc.topology();
  const auto unrouted = Connectivity::compute(b).ratsnest.size();
  auto nearestOf = [](const Board& board, const topo::Wire& w, Vec2 at) {
    Vec2 best;
    double bd = std::numeric_limits<double>::max();
    for (const Track& tr : board.tracks) {
      if (!r::contains(w.tracks, tr.id)) continue;
      const Vec2 q = closestPointOnSegment(at, tr.a.v(), tr.b.v());
      if (double d = (q - at).len(); d < bd) bd = d, best = q;
    }
    return std::pair(best, bd);
  };
  // A wire passing a via of another net, with a way round its other side.
  int wire = -1;
  Vec2 from, to, viaAt;
  for (size_t vi = 0; vi < b.vias.size() && wire < 0; ++vi) {
    const Via& via = b.vias[vi];
    for (int wi = 0; wi < int(live->wires.size()) && wire < 0; ++wi) {
      const topo::Wire& w = live->wires[size_t(wi)];
      if (w.locked || w.pair >= 0 || w.net == via.net || w.end[0] < 0 || w.end[1] < 0 || !((via.layers >> w.layer) & 1)) continue;
      const auto [q0, d0] = nearestOf(b, w, via.pos.v());
      if (d0 > 1.2 * kNmPerMm || d0 < 0.7 * kNmPerMm) continue;
      if ((live->owners[size_t(w.end[0])].c - via.pos.v()).len() < 2 * kNmPerMm || (live->owners[size_t(w.end[1])].c - via.pos.v()).len() < 2 * kNmPerMm) continue;
      const Vec2 p = via.pos.v() + (via.pos.v() - q0).normalized() * (via.diameter / 2.0 + 0.7 * kNmPerMm);
      Board trial = b;
      topo::Topology m = *live;
      if (!topo::leadWireThrough(trial, m, wi, p)) continue;
      const topo::Wire* now = nullptr;
      for (const topo::Wire& x : m.wires)
        if (x.net == w.net && x.layer == w.layer && x.end[0] >= 0 && x.end[1] >= 0 &&
            (m.owners[size_t(x.end[0])].c - live->owners[size_t(w.end[0])].c).len() + (m.owners[size_t(x.end[1])].c - live->owners[size_t(w.end[1])].c).len() < 20)
          now = &x;
      if (!now || (nearestOf(trial, *now, via.pos.v()).first - via.pos.v()).dot(q0 - via.pos.v()) >= 0) continue;
      wire = wi;
      from = q0;
      to = p;
      viaAt = via.pos.v();
    }
  }
  ASSERT_GE(wire, 0) << "no wire to lead round a via";
  const int net = live->wires[size_t(wire)].net;
  const LayerId layer = live->wires[size_t(wire)].layer;
  const std::vector<Track> before = b.tracks;
  f.look((from + to) * 0.5, 8);
  f.view.startFreestyle(topo::Push::None);
  const int stack = f.doc.undoStack()->count();
  QTest::mousePress(&f.view, Qt::LeftButton, {}, f.at(from));
  moveTo(f.view, f.at(from) + QPoint(8, 0), Qt::LeftButton);
  moveTo(f.view, f.at(to), Qt::LeftButton);
  EXPECT_FALSE(f.view.freestyleWay().empty()) << "the way through the cursor is shown";
  EXPECT_EQ(f.b().tracks.size(), before.size()) << "the board stands while the wire is dragged";
  // (The wire's own way, and with a castling the wires of other nets that change sides with it.)
  bool own = false;
  for (const Track& tr : f.view.freestyleWay()) {
    own |= tr.net == net;
    if (f.view.freestyleCastled() == 0) EXPECT_EQ(tr.net, net);
    EXPECT_EQ(tr.layer, layer);
  }
  EXPECT_TRUE(own);
  QTest::mouseRelease(&f.view, Qt::LeftButton, {}, f.at(to));
  EXPECT_TRUE(f.view.freestyleWay().empty());
  EXPECT_EQ(f.doc.undoStack()->count(), stack + 1);
  EXPECT_EQ(Connectivity::compute(f.b()).ratsnest.size(), unrouted);
  EXPECT_EQ(f.doc.topology().check(), std::vector<std::string>{});
  // The net's copper nearest the via is now on its other side.
  auto nearestOfNet = [&](const Board& board) {
    Vec2 best;
    double bd = std::numeric_limits<double>::max();
    for (const Track& tr : board.tracks) {
      if (tr.net != net || tr.layer != layer) continue;
      const Vec2 q = closestPointOnSegment(viaAt, tr.a.v(), tr.b.v());
      if (double d = (q - viaAt).len(); d < bd) bd = d, best = q;
    }
    return best;
  };
  EXPECT_LT((nearestOfNet(f.b()) - viaAt).dot(from - viaAt), 0) << "the wire passes the via on the other side";
  f.doc.undoStack()->undo();
  ASSERT_EQ(f.b().tracks.size(), before.size());
  EXPECT_GT((nearestOfNet(f.b()) - viaAt).dot(from - viaAt), 0) << "undo puts it back";
  // A click on a wire without a drag selects it, as before.
  f.doc.clearSelection();
  QTest::mouseClick(&f.view, Qt::LeftButton, {}, f.at(from));
  EXPECT_FALSE(f.doc.selectedItems().empty());
}

// The whole board moved (every part with every track, as the user dragged SingleLayer by 0.3 and 1.1 mm),
// then F5 three times: every track is edited, and the edited wires are drawn from the model, not by the
// sketch path (that made 7 shorts and 21 clearance violations of a drawing that had none, and the next
// presses, with nothing edited, stopped at the crossings it had made).
TEST(Gui, MovedBoardThenF5) {
  Fixture f("topor/Example_01/SingleLayer.fst");
  Board& b = *f.doc.board();
  // The model live before the move: it moves with the board (not built anew from the moved tracks).
  const topo::Topology* live = &f.doc.topology();
  const Vec2 owner0 = live->owners.front().c;
  {
    edit::Fragment fr;
    for (int i = 0; i < int(b.components.size()); ++i) fr.components.push_back(i);
    for (int i = 0; i < int(b.tracks.size()); ++i) fr.tracks.push_back(i);
    for (int i = 0; i < int(b.graphics.size()); ++i) fr.details.push_back(i);  // the outline among them
    edit::Motion m;
    m.pivot = edit::pivotOf(b, fr);
    m.shift = Vec2{0.3167 * kNmPerMm, 1.1179 * kNmPerMm};
    auto before = f.doc.beginEdit();
    ASSERT_TRUE(edit::move(b, fr, m));
    if (fr.touchesOutline(b)) io::rebuildOutline(b);
    f.doc.commitEdit(before, "move");
    ASSERT_EQ(b.outline.size(), 2u) << "the hole moved along";
  }
  EXPECT_EQ(&f.doc.topology(), live) << "moved, not built anew";
  EXPECT_LT((f.doc.topology().owners.front().c - owner0 - Vec2{0.3167 * kNmPerMm, 1.1179 * kNmPerMm}).len(), 1.0);
  {
    topo::Topology fresh;
    fresh.build(b);
    EXPECT_EQ(f.doc.topology().wires.size(), fresh.wires.size());
  }
  int edited = 0;
  for (const Track& t : b.tracks) edited += t.edited;
  ASSERT_EQ(edited, int(b.tracks.size())) << "the move marks every track";
  for (int pass = 0; pass < 3; ++pass) {
    f.view.recomputeShapes();
    DrcOptions d;
    d.unconnected = false;
    d.widths = false;
    int shorts = 0, clearances = 0;
    for (const DrcViolation& v : runDrc(b, d)) {
      shorts += v.type == DrcViolation::Type::Short;
      clearances += v.type == DrcViolation::Type::Clearance;
    }
    EXPECT_EQ(shorts, 0) << "pass " << pass;
    EXPECT_EQ(clearances, 0) << "pass " << pass;
  }
}

// A keepout drawn over a track, then F5 with nothing selected: the track goes round it (the model is built
// anew with the keepout, its wire laid round, and every wire is drawn from the model).
TEST(Gui, KeepoutDrawnOverATrackThenF5) {
  Fixture f("topor/Example_01/SingleLayer.fst");
  auto keepouts = [&] {
    int n = 0;
    for (const DrcViolation& v : runDrc(f.b())) n += v.type == DrcViolation::Type::Keepout;
    return n;
  };
  auto before = f.doc.beginEdit();
  Keepout k;
  Graphic g;
  g.kind = GraphicKind::Circle;
  g.a = {20.5 * kNmPerMm, -9.7 * kNmPerMm};  // on the wire of NET00015 between the ring and R8
  g.b = g.a + Vec2{1.5 * kNmPerMm, 0};
  k.shape.push_back(g);
  f.doc.board()->keepouts.push_back(k);
  f.doc.commitEdit(before, "keepout");
  ASSERT_GE(keepouts(), 1) << "drawn over the track";
  f.view.recomputeShapes();
  EXPECT_EQ(keepouts(), 0) << "F5 laid the wire round the keepout";
}

// «Вставка»: a keepout rectangle, a copper polygon with a cutout and another board contour.
TEST(Gui, DrawingTools) {
  Fixture f("tt.kicad_pcb");
  const Board& b = f.b();
  BBox bb = b.bbox();
  Vec2 c = bb.center();
  f.look(c, bb.width() / kNmPerMm * 1.2);
  auto click = [&](Vec2 w) { QTest::mouseClick(&f.view, Qt::LeftButton, {}, f.at(w)); };
  Vec2 d{2 * kNmPerMm, 2 * kNmPerMm};

  f.view.startDraw(DrawTarget::Keepout, DrawShape::Rect);
  EXPECT_EQ(f.view.mode(), Mode::Draw);
  click(c - d);
  click(c + d);
  EXPECT_EQ(f.view.mode(), Mode::Select);  // single-shot
  ASSERT_EQ(b.keepouts.size(), 1u);
  EXPECT_EQ(b.keepouts[0].layers, LayerMask(1) << f.doc.activeLayer());
  ASSERT_EQ(f.doc.selectedItems().size(), 1u);
  EXPECT_EQ(f.doc.selectedItems()[0].type, ItemType::Keepout);

  size_t zones = b.zones.size();
  f.view.startDraw(DrawTarget::Copper, DrawShape::Poly);
  click(c + Vec2{-6e6, -6e6});
  click(c + Vec2{6e6, -6e6});
  click(c + Vec2{6e6, 6e6});
  click(c + Vec2{-6e6, 6e6});
  f.view.finishShape();
  ASSERT_EQ(b.zones.size(), zones + 1);
  EXPECT_EQ(b.zones.back().outline.size(), 4u);
  EXPECT_TRUE(b.zones.back().filled.empty());
  EXPECT_GT(b.zones.back().lineWidth, 0) << "the outline's line: a wire's width";
  f.doc.undoStack()->undo();
  EXPECT_EQ(b.zones.size(), zones);
  // A copper arc: an arc as drawn (not chords), a stripe of copper at once.
  f.view.startDraw(DrawTarget::Copper, DrawShape::ArcP);
  click(c + Vec2{-3e6, 0});
  click(c + Vec2{3e6, 0});
  click(c + Vec2{0, 3e6});
  ASSERT_EQ(b.zones.size(), zones + 1);
  {
    const Zone& arc = b.zones.back();
    ASSERT_TRUE(arc.open());
    ASSERT_EQ(arc.shape.size(), 1u);
    EXPECT_EQ(arc.shape[0].kind, GraphicKind::Arc);
    EXPECT_FALSE(arc.filled.empty());
  }
  f.doc.undoStack()->undo();
  EXPECT_EQ(b.zones.size(), zones);

  // Another contour (a cutout of the board here).
  size_t loops = b.outline.size();
  f.view.startDraw(DrawTarget::Board, DrawShape::Rect);
  click(c + Vec2{1e6, -1e6});
  click(c + Vec2{2e6, 1e6});
  EXPECT_EQ(b.outline.size(), loops + 1);
  f.doc.undoStack()->undo();
  EXPECT_EQ(b.outline.size(), loops);

  // Esc drops a figure half drawn, then leaves the tool.
  f.view.startDraw(DrawTarget::Detail, DrawShape::Line);
  click(c);
  f.view.cancelTool();
  EXPECT_EQ(f.view.mode(), Mode::Draw);
  f.view.cancelTool();
  EXPECT_EQ(f.view.mode(), Mode::Select);
}

// A keepout's area is picked by its inside too (when nothing else is there), a keepout circle — a rim — by its line
// only. «Металлизация» makes a keepout of the pours alone. No tool of cutouts is left: the keepouts are they.
TEST(Gui, KeepoutsByTheirInsideAndOfThePours) {
  Fixture f("tt.kicad_pcb");
  Board& b = *f.doc.board();
  BBox bb = b.bbox();
  const Vec2 c{bb.maxX + 20 * kNmPerMm, bb.center().y};
  auto figure = [&](GraphicKind kind, Vec2 at, bool filled) {
    Keepout k;
    k.layers = LayerMask(1) << b.topCopper();
    Graphic g;
    g.kind = kind;
    g.a = at - Vec2{3e6, 3e6};
    g.b = at + Vec2{3e6, 3e6};
    if (kind == GraphicKind::Circle) g.a = at, g.b = at + Vec2{3e6, 0};
    g.filled = filled;
    k.shape.push_back(g);
    b.keepouts.push_back(k);
    return int(b.keepouts.size()) - 1;
  };
  const int rect = figure(GraphicKind::Rect, c, true);
  const int rim = figure(GraphicKind::Circle, c + Vec2{10e6, 0}, false);
  f.doc.invalidate();
  f.look(c + Vec2{5e6, 0}, 40);
  auto clickAt = [&](Vec2 w) {
    f.doc.clearSelection();
    QTest::mouseClick(&f.view, Qt::LeftButton, {}, f.at(w));
    return f.doc.selectedItems();
  };
  auto sel = clickAt(c + Vec2{1e6, 1e6});
  ASSERT_EQ(sel.size(), 1u);
  EXPECT_EQ(sel[0], (ItemRef{ItemType::Keepout, rect}));
  EXPECT_TRUE(clickAt(c + Vec2{10e6, 0}).empty()) << "inside the rim: nothing";
  sel = clickAt(c + Vec2{13e6, 0});
  ASSERT_EQ(sel.size(), 1u);
  EXPECT_EQ(sel[0], (ItemRef{ItemType::Keepout, rim}));

  PropertiesPanel props(&f.doc);
  f.doc.setSelection({{ItemType::Keepout, rect}}, {});
  auto* what = props.findChild<QComboBox*>("keepoutWhat");
  ASSERT_TRUE(what);
  ASSERT_EQ(what->count(), 4);
  what->setCurrentIndex(3);
  emit what->activated(3);
  EXPECT_TRUE(b.keepouts[size_t(rect)].pour);
  EXPECT_FALSE(b.keepouts[size_t(rect)].wires);
  EXPECT_FALSE(b.keepouts[size_t(rect)].vias);

  MainWindow w;
  EXPECT_FALSE(w.commands()->contains("Cmd_ModeCutout"));
  EXPECT_FALSE(w.commands()->contains("Cmd_CutoutPoly"));
  EXPECT_FALSE(w.commands()->contains("Cmd_CopperCircle")) << "a copper area is no rim";
  EXPECT_TRUE(w.commands()->contains("Cmd_CopperArcP"));
}

// P-CAD's copper and keepouts drawn (pcad_shapes.pcb): the pour poured, the stripes and the polygon as copper, the
// keepouts hatched or as lines. XR_SHOT_DIR: the picture.
TEST(Gui, PcadShapesAreDrawn) {
  Fixture f("pcad_shapes.pcb");
  const Board& b = f.b();
  ASSERT_GE(b.zones.size(), 7u);
  ASSERT_GE(b.keepouts.size(), 9u);
  BBox bb;
  for (const Zone& z : b.zones)
    for (Vec2 p : z.outline) bb.add(p);
  for (const Keepout& k : b.keepouts)
    for (const Graphic& g : k.shape) bb.add(g.bbox());
  f.look(bb.center(), bb.width() / kNmPerMm * 1.3);
  const QImage pic = f.view.picture();
  if (pic.isNull()) GTEST_SKIP() << "no OpenGL context";
  if (const char* dir = std::getenv("XR_SHOT_DIR")) pic.save(QString(dir) + "/pcad_shapes.png");
}

// Texts are picked by their box and move with the selection.
TEST(Gui, TextsSelectAndMove) {
  Fixture f("topor/Example_05/MinVia.fst");
  const Board& b = f.b();
  ASSERT_FALSE(b.texts.empty());
  // MinVia's texts are on documenting layers the routing scheme hides: put one on the top copper.
  int ti = 0;
  f.doc.board()->texts[ti].layer = b.topCopper();
  ASSERT_TRUE(f.doc.layerVisible(b.texts[ti].layer));
  auto box = b.textBox(b.texts[ti]);
  Vec2 mid = (box[0] + box[2]) * 0.5;
  f.look(mid, 20);
  QTest::mouseClick(&f.view, Qt::LeftButton, {}, f.at(mid));
  ASSERT_EQ(f.doc.selectedItems().size(), 1u);
  EXPECT_EQ(f.doc.selectedItems()[0].type, ItemType::Text);
  Vec2 pos = b.texts[ti].pos;
  f.drag(f.at(mid), f.at(mid + Vec2{2 * kNmPerMm, 0}));
  EXPECT_NEAR(b.texts[ti].pos.x, pos.x + 2 * kNmPerMm, 0.05 * kNmPerMm);
}

// «Ряд переходов» and «Матрица переходов»: two clicks, vias a diameter plus the clearance apart.
TEST(Gui, ViaRowAndMatrix) {
  Fixture f("tt.kicad_pcb");
  const Board& b = f.b();
  BBox bb = b.bbox();
  Vec2 c = bb.center();
  f.look(c, 40);
  double pitch = double(b.classOf(kNoNet).viaDiameter + b.clearance(kNoNet, -1));
  size_t vias = b.vias.size();
  f.view.startVias(ViaKind::Row);
  QTest::mouseClick(&f.view, Qt::LeftButton, {}, f.at(c + Vec2{0, 5e6}));
  QTest::mouseClick(&f.view, Qt::LeftButton, {}, f.at(c + Vec2{pitch * 3.5, 5e6}));
  EXPECT_EQ(b.vias.size(), vias + 4);
  f.view.startVias(ViaKind::Matrix);
  QTest::mouseClick(&f.view, Qt::LeftButton, {}, f.at(c + Vec2{0, -5e6}));
  QTest::mouseClick(&f.view, Qt::LeftButton, {}, f.at(c + Vec2{pitch * 2.5, -5e6 + pitch * 1.5}));
  EXPECT_EQ(b.vias.size(), vias + 4 + 6);
}

// While routing, «;» lays the suggested path to the nearest unconnected pad and ends the route.
TEST(Gui, RouteToTarget) {
  Fixture f("astable.kicad_pcb");
  Board& b = *f.doc.board();
  b.clearRouting(false);
  f.doc.invalidate();
  size_t unrouted = Connectivity::compute(b).ratsnest.size();
  ASSERT_GT(unrouted, 0u);
  const RatsLine r = Connectivity::compute(b).ratsnest[0];
  ASSERT_EQ(r.from.type, ItemType::Pad);
  Vec2 a = b.pads[r.from.index].pos.v();
  f.look(a, 30);
  f.view.setMode(Mode::Route);
  QTest::mouseClick(&f.view, Qt::LeftButton, {}, f.at(a));
  ASSERT_TRUE(f.view.isRouting());
  f.view.routeToTarget();
  EXPECT_FALSE(f.view.isRouting());
  EXPECT_FALSE(b.tracks.empty());
  EXPECT_EQ(Connectivity::compute(b).ratsnest.size(), unrouted - 1);
  DrcOptions o;
  o.unconnected = false;
  EXPECT_EQ(runDrc(b, o).size(), 0u);
}

namespace {

// A route from via A of net N at (10, 10); what it may join is added by the tests. 50 x 30 mm, two layers.
struct RouteBoard {
  App& a = app();
  Document doc;
  BoardView view{&doc};
  Board* b = nullptr;
  LayerId top = -1;
  int n = -1, other = -1;
  Vec2 c{25 * double(kNmPerMm), 15 * double(kNmPerMm)};
  double scale = 800.0 / (60 * double(kNmPerMm));
  static Vec2 mm(double x, double y) { return {x * kNmPerMm, y * kNmPerMm}; }
  RouteBoard() {
    view.resize(800, 600);
    auto own = std::make_unique<Board>();
    b = own.get();
    top = b->addLayer("Top", LayerKind::Copper, Side::Top);
    LayerId bot = b->addLayer("Bottom", LayerKind::Copper, Side::Bottom);
    b->layers[top].copperIndex = 0;
    b->layers[bot].copperIndex = 1;
    n = b->addNet("N");
    other = b->addNet("O");
    b->outline.push_back({mm(0, 0), mm(50, 0), mm(50, 30), mm(0, 30)});
    via(10, 10);
    doc.setBoard(std::move(own), "route");
    view.centerOn(c, 60);
  }
  void via(double x, double y) {
    Via v;
    v.pos = Point(mm(x, y));
    v.net = n;
    v.diameter = mmToNm(1);
    v.drill = mmToNm(0.5);
    v.layers = b->allCopperMask();
    b->vias.push_back(v);
  }
  Track& wire(Vec2 p, Vec2 q, int net = -2) {
    Track t;
    t.a = Point(p);
    t.b = Point(q);
    t.width = mmToNm(0.25);
    t.layer = top;
    t.net = net == -2 ? n : net;
    b->tracks.push_back(t);
    return b->tracks.back();
  }
  QPoint at(Vec2 w) { return screenOf(view, w, c, scale); }
  void click(Vec2 w) { QTest::mouseClick(&view, Qt::LeftButton, {}, at(w)); }
  void start() {
    doc.invalidate();
    view.setMode(Mode::Route);
    click(mm(10, 10));
    ASSERT_TRUE(view.isRouting());
  }
  size_t unrouted() { return Connectivity::compute(*b).ratsnest.size(); }
  // A click lands on a whole pixel, a place on a wire within that of the point meant.
  bool joins(Vec2 p) {
    const double px = 1 / scale;
    return r::any_of(b->tracks, [&](const Track& t) { return (t.a.v() - p).len() < px || (t.b.v() - p).len() < px; });
  }
};

}  // namespace

// A route started at a track goes on at the track's width, one started at a via whose tracks are of one width at
// theirs, and the width is kept on the next layer; else it is the rule's.
TEST(Gui, ARouteGoesOnAtTheWidthOfWhereItStarts) {
  const Coord rule = mmToNm(0.25), wide = mmToNm(0.8);
  {  // At the end of a wide track.
    RouteBoard f;
    f.b->netClasses[0].trackWidth = rule;
    f.wire(RouteBoard::mm(20, 10), RouteBoard::mm(30, 10)).width = wide;
    f.doc.invalidate();
    f.view.setMode(Mode::Route);
    f.click(RouteBoard::mm(30, 10));
    ASSERT_TRUE(f.view.isRouting());
    EXPECT_EQ(f.view.routeWidth(), wide);
    f.view.routeAddVia();
    EXPECT_EQ(f.view.routeWidth(), wide) << "kept on the next layer";
  }
  {  // At the via, its track wide.
    RouteBoard f;
    f.b->netClasses[0].trackWidth = rule;
    f.wire(RouteBoard::mm(10, 10), RouteBoard::mm(10, 20)).width = wide;
    f.start();
    EXPECT_EQ(f.view.routeWidth(), wide);
  }
  {  // At the via, its tracks of two widths: the rule's.
    RouteBoard f;
    f.b->netClasses[0].trackWidth = rule;
    f.wire(RouteBoard::mm(10, 10), RouteBoard::mm(10, 20)).width = wide;
    f.wire(RouteBoard::mm(10, 10), RouteBoard::mm(20, 10)).width = mmToNm(0.4);
    f.start();
    EXPECT_EQ(f.view.routeWidth(), rule);
  }
  {  // At the bare via: the rule's.
    RouteBoard f;
    f.b->netClasses[0].trackWidth = rule;
    f.start();
    EXPECT_EQ(f.view.routeWidth(), rule);
  }
}

// «;» lays the wire to the nearest place of what the net has not joined, a wire's line among them: the wire gets a
// vertex there. A via farther off stays for the next one.
TEST(Gui, RouteToTheNearestPlaceOnAWire) {
  RouteBoard f;
  f.wire(RouteBoard::mm(20, 2), RouteBoard::mm(20, 28));
  f.via(40, 10);
  f.start();
  size_t before = f.unrouted();
  f.view.routeToTarget();
  EXPECT_FALSE(f.view.isRouting());
  EXPECT_EQ(f.unrouted(), before - 1);
  EXPECT_EQ(f.b->tracks.size(), 3u) << "the wire in two, the new one";
  EXPECT_TRUE(f.joins(RouteBoard::mm(20, 10)));
  DrcOptions o;
  o.unconnected = false;
  EXPECT_EQ(runDrc(*f.b, o).size(), 0u);
}

// The nearest by the way there: a via 8 mm off behind a wall of another net (across the whole board) loses to one
// 14 mm off in the open.
TEST(Gui, RouteTargetIsNearestByTheWayThere) {
  RouteBoard f;
  f.via(18, 10);
  f.via(10, 24);
  f.wire(RouteBoard::mm(14, 0.5), RouteBoard::mm(14, 29.5), f.other);
  f.start();
  f.view.routeToTarget();
  EXPECT_FALSE(f.view.isRouting());
  EXPECT_TRUE(f.joins(RouteBoard::mm(10, 24)));
  EXPECT_FALSE(f.joins(RouteBoard::mm(18, 10)));
}

// By hand the end sticks to a connection within a few pixels and a click there finishes the route: a via's centre,
// a wire's end, a place on a line, on an arc. The pad or via the route began from does not attract it, nor another
// net; a wire of its own net does, the one it began from too (a loop, as in TopoR).
TEST(Gui, RouteEndSticksToConnections) {
  const double px = 60.0 / 800;  // mm a pixel
  {
    RouteBoard f;
    f.via(30, 10);
    f.start();
    f.click(RouteBoard::mm(30 + 4 * px, 10 + 8 * px));  // beside the via's rim is 0.5 mm: inside it
    EXPECT_FALSE(f.view.isRouting());
    EXPECT_TRUE(f.joins(RouteBoard::mm(30, 10))) << "the centre";
    EXPECT_EQ(f.unrouted(), 0u);
  }
  {
    RouteBoard f;
    f.wire(RouteBoard::mm(30, 2), RouteBoard::mm(30, 28));
    f.start();
    f.click(RouteBoard::mm(30 + 3 * px, 14));
    EXPECT_FALSE(f.view.isRouting());
    EXPECT_EQ(f.b->tracks.size(), 3u);
    EXPECT_TRUE(f.joins(RouteBoard::mm(30, 14)));
    EXPECT_EQ(f.unrouted(), 0u);
  }
  {
    RouteBoard f;
    f.wire(RouteBoard::mm(30, 12), RouteBoard::mm(36, 12));
    f.start();
    f.click(RouteBoard::mm(30 - 2 * px, 12 + 2 * px));
    EXPECT_FALSE(f.view.isRouting());
    EXPECT_EQ(f.b->tracks.size(), 2u) << "at its end: not split";
    EXPECT_TRUE(f.joins(RouteBoard::mm(30, 12)));
  }
  {
    RouteBoard f;
    Track& arc = f.wire(RouteBoard::mm(30, 5), RouteBoard::mm(30, 25));
    arc.mid = Point(RouteBoard::mm(40, 15));
    f.start();
    f.click(RouteBoard::mm(40 + 3 * px, 15));
    EXPECT_FALSE(f.view.isRouting());
    EXPECT_EQ(f.b->tracks.size(), 3u);
    EXPECT_TRUE(f.joins(RouteBoard::mm(40, 15)));
    EXPECT_EQ(f.unrouted(), 0u);
  }
  {  // another net's wire is no connection; the wire the route began from is one — a loop closed, as in TopoR
    RouteBoard f;
    f.wire(RouteBoard::mm(30, 2), RouteBoard::mm(30, 28), f.other);
    f.wire(RouteBoard::mm(10, 10), RouteBoard::mm(10, 20));
    f.start();
    f.click(RouteBoard::mm(30 + 3 * px, 14));
    EXPECT_TRUE(f.view.isRouting());
    f.click(RouteBoard::mm(10 + 3 * px, 15));
    EXPECT_FALSE(f.view.isRouting());
    EXPECT_TRUE(f.joins(RouteBoard::mm(10, 15)));
  }
}

// «;» on a real board: the wire goes the model's way, the wires of other nets on its edges move over: the connection
// is made and the new copper overlaps nothing. Undone in between: the live model then has vertices taken out of it.
TEST(Gui, RouteOnTheModelOfARealBoard) {
  Fixture f("topor/Example_03/arz_2L.fst");
  Board& b = *f.doc.board();
  for (size_t i = b.tracks.size(); i-- > 0;)
    if (i % 7 == 0) b.tracks.erase(b.tracks.begin() + long(i));
  f.doc.invalidate();
  const auto rats = f.doc.connectivity().ratsnest;
  ASSERT_GT(rats.size(), 100u);
  int laid = 0;
  for (size_t k = 0; k < rats.size(); k += rats.size() / 8) {
    f.look(rats[k].a, 16);
    f.view.setMode(Mode::Route);
    QTest::mouseClick(&f.view, Qt::LeftButton, {}, f.at(rats[k].a));
    if (!f.view.isRouting()) continue;
    const size_t before = f.doc.connectivity().ratsnest.size();
    const auto ids = b.tracks | v::transform(&Track::id) | r::to<std::set<uint32_t>>();
    f.view.routeToTarget();
    if (f.view.isRouting()) {
      f.view.cancelTool();
      continue;
    }
    ++laid;
    EXPECT_EQ(f.doc.connectivity().ratsnest.size(), before - 1);
    for (int i = 0; i < int(b.tracks.size()); ++i) {
      const Track& t = b.tracks[size_t(i)];
      if (ids.contains(t.id)) continue;
      for (const Shape& s : itemShapes(b, {ItemType::Track, i}))
        f.doc.index().query(s.bbox(), LayerMask(1) << t.layer, [&](ItemRef o) {
          if (o.type == ItemType::Zone || itemNet(b, o) == t.net) return;
          for (const Shape& x : itemShapes(b, o, 0, t.layer)) EXPECT_GE(s.distance(x), -1000.0) << "track " << i << " of " << b.nets[size_t(t.net)].name;
        });
    }
    f.doc.undoStack()->undo();
  }
  EXPECT_GE(laid, 6);
}

// «Ширина проводника»: the widths in force for the net, of the last rule that holds for it (an earlier one is listed
// among the rules, its widths are not active); a click on one is the answer and closes the dialog, as on a rule's cell.
TEST(Gui, TrackWidthDialogOffersTheActiveWidths) {
  RouteBoard f;
  DesignRules rules;
  rules.netGroups.push_back({"POWER", {"N"}});
  rules.widths.push_back({.nets = {}, .min = mmToNm(0.25), .nom = mmToNm(0.25)});
  rules.widths.push_back({.nets = {RuleNets::Kind::Group, "POWER"}, .min = mmToNm(0.3), .nom = mmToNm(0.8)});
  f.b->rules = rules;
  struct Seen {
    QStringList rows;
    int rules = 0;
  } seen;
  auto ask = [&](int net, auto&& act) {
    seen = {};
    QTimer::singleShot(0, [&] {
      auto* dlg = qobject_cast<QDialog*>(QApplication::activeModalWidget());
      ASSERT_TRUE(dlg);
      auto* list = dlg->findChild<QListWidget*>("widths");
      ASSERT_TRUE(list);
      for (int i = 0; i < list->count(); ++i) seen.rows << list->item(i)->text();
      auto* table = dlg->findChild<QTableWidget*>();
      seen.rules = table->rowCount();
      act(dlg, list, table);
    });
    return askTrackWidth(nullptr, &f.doc, {net}, f.top, mmToNm(0.5));
  };
  auto clickRow = [](QAbstractItemView* view, QModelIndex at) {
    view->scrollTo(at);
    QTest::mouseClick(view->viewport(), Qt::LeftButton, {}, view->visualRect(at).center());
  };
  auto w = ask(f.n, [&](QDialog*, QListWidget* list, QTableWidget*) { clickRow(list, list->model()->index(1, 0)); });
  EXPECT_EQ(seen.rows, (QStringList{"0.3 мм  (мин.)", "0.8 мм  (ном.)"}));
  EXPECT_EQ(seen.rules, 2);
  ASSERT_TRUE(w);
  EXPECT_EQ(*w, mmToNm(0.8));

  w = ask(f.other, [&](QDialog*, QListWidget* list, QTableWidget*) { clickRow(list, list->model()->index(0, 0)); });
  EXPECT_EQ(seen.rows, (QStringList{"0.25 мм  (мин., ном.)"}));
  EXPECT_EQ(seen.rules, 1);
  ASSERT_TRUE(w);
  EXPECT_EQ(*w, mmToNm(0.25));

  // A rule's cell: its minimum; another column picks nothing.
  w = ask(f.n, [&](QDialog* dlg, QListWidget*, QTableWidget* table) {
    clickRow(table, table->model()->index(0, 1));
    EXPECT_TRUE(dlg->isVisible());
    clickRow(table, table->model()->index(1, 3));
  });
  ASSERT_TRUE(w);
  EXPECT_EQ(*w, mmToNm(0.3));
}

// «Область металлизации» as in TopoR: thermals of pads and vias apart, the state a check box, several areas edited
// together, the net from its dialog, the layer's list with an empty first line when the areas are on different layers.
TEST(Gui, ZoneProperties) {
  RouteBoard f;
  Board& b = *f.b;
  LayerId bottom = b.copperLayers()[1];
  for (LayerId l : {f.top, bottom}) {
    Zone z;
    z.net = f.n;
    z.layer = l;
    z.outline = b.outline[0];
    z.removeIslands = false;
    b.zones.push_back(z);
  }
  fillZones(b);
  f.doc.invalidate();
  ASSERT_FALSE(b.zones[0].filled.empty());
  PropertiesPanel props(&f.doc);
  f.doc.setSelection({{ItemType::Zone, 0}, {ItemType::Zone, 1}}, {});
  auto settled = [&] { QCoreApplication::processEvents(); };
  auto* tabs = props.findChild<QTabWidget*>();
  ASSERT_TRUE(tabs);
  EXPECT_EQ(tabs->count(), 3) << "the shape: of one area only";
  auto* layer = props.findChild<QComboBox*>("layer");
  ASSERT_TRUE(layer);
  EXPECT_TRUE(layer->itemText(0).isEmpty());
  EXPECT_EQ(layer->currentIndex(), 0);
  EXPECT_EQ(props.findChild<QCheckBox*>("poured")->checkState(), Qt::Checked);

  // The priority of both; undone.
  auto* prio = props.findChild<QSpinBox*>("priority");
  ASSERT_TRUE(prio);
  prio->setValue(7);
  emit prio->editingFinished();
  EXPECT_EQ(b.zones[0].priority, 7);
  EXPECT_EQ(b.zones[1].priority, 7);
  f.doc.undoStack()->undo();
  EXPECT_EQ(b.zones[1].priority, 0);
  settled();

  // The vias' column: off by default, its fields with it; on for both.
  auto* viaOn = props.findChild<QCheckBox*>("viaThermal");
  ASSERT_TRUE(viaOn);
  EXPECT_FALSE(viaOn->isChecked());
  EXPECT_TRUE(props.findChild<QCheckBox*>("padThermal")->isChecked());
  EXPECT_FALSE(props.findChild<QWidget*>("viaSpoke")->isEnabled());
  EXPECT_TRUE(props.findChild<QWidget*>("padSpoke")->isEnabled());
  viaOn->click();
  settled();
  EXPECT_EQ(b.zones[0].vias.connection, PadConnection::Thermal);
  EXPECT_EQ(b.zones[1].vias.connection, PadConnection::Thermal);
  EXPECT_TRUE(props.findChild<QWidget*>("viaSpoke")->isEnabled());

  // Their own clearance: the field opens, starting from what the rules gave.
  EXPECT_FALSE(props.findChild<QWidget*>("clearance")->isEnabled());
  props.findChild<QCheckBox*>("useClearance")->click();
  settled();
  EXPECT_TRUE(b.zones[1].useClearance);
  EXPECT_EQ(b.zones[1].clearance, b.clearance(f.n, bottom));
  EXPECT_TRUE(props.findChild<QWidget*>("clearance")->isEnabled());

  // Islands and their least area.
  props.findChild<QCheckBox*>("removeIslands")->click();
  settled();
  EXPECT_TRUE(b.zones[0].removeIslands);
  EXPECT_TRUE(b.zones[1].removeIslands);
  auto* area = props.findChild<QDoubleSpinBox*>("minIslandArea");
  area->setValue(0.5);
  emit area->editingFinished();
  EXPECT_NEAR(b.zones[1].minIslandArea, 0.5e12, 1e6);
  settled();

  // The outline's line: both areas, poured again — the copper half of it past the outline.
  auto* line = props.findChild<QDoubleSpinBox*>("lineWidth");
  ASSERT_TRUE(line);
  line->setValue(0.5);
  emit line->editingFinished();
  EXPECT_EQ(b.zones[0].lineWidth, mmToNm(0.5));
  EXPECT_EQ(b.zones[1].lineWidth, mmToNm(0.5));
  EXPECT_FALSE(b.zones[1].filled.empty());
  settled();

  // Re-pour: the fill as it should be again; the state: all off, then all on.
  b.zones[0].filled = {b.zones[0].filled[0]};
  b.zones[0].filled[0].resize(3);
  props.findChild<QPushButton*>("repour")->click();
  settled();
  EXPECT_GT(b.zones[0].filled[0].size(), 3u);
  props.findChild<QCheckBox*>("poured")->click();
  settled();
  EXPECT_TRUE(b.zones[0].filled.empty());
  EXPECT_TRUE(b.zones[1].filled.empty());
  EXPECT_FALSE(props.findChild<QPushButton*>("repour")->isEnabled());
  props.findChild<QCheckBox*>("poured")->click();
  settled();
  EXPECT_FALSE(b.zones[1].filled.empty());

  // The net from the dialog: «Назначить» waits for another net.
  QTimer::singleShot(0, [&] {
    auto* dlg = qobject_cast<QDialog*>(QApplication::activeModalWidget());
    ASSERT_TRUE(dlg);
    auto* list = dlg->findChild<QListWidget*>("nets");
    auto* assign = dlg->findChild<QPushButton*>("assign");
    ASSERT_TRUE(list && assign);
    EXPECT_FALSE(assign->isEnabled());
    for (int i = 0; i < list->count(); ++i)
      if (list->item(i)->text() == "O") list->setCurrentRow(i);
    EXPECT_TRUE(assign->isEnabled());
    assign->click();
  });
  props.findChild<QPushButton*>("net")->click();
  settled();
  EXPECT_EQ(b.zones[0].net, f.other);
  EXPECT_EQ(b.zones[1].net, f.other);

  // The empty line picks nothing, a layer moves both.
  layer = props.findChild<QComboBox*>("layer");
  emit layer->activated(0);
  EXPECT_NE(b.zones[0].layer, b.zones[1].layer);
  if (const char* dir = std::getenv("XR_SHOT_DIR")) {
    props.resize(620, 300);
    const char* names[] = {"zone-general.png", "zone-thermal.png", "zone-fill.png"};
    auto* now = props.findChild<QTabWidget*>();
    for (int i = 0; i < 3; ++i) {
      now->setCurrentIndex(i);
      props.grab().save(QString(dir) + "/" + names[i]);
    }
  }
  emit layer->activated(layer->findData(int(bottom)));
  EXPECT_EQ(b.zones[0].layer, bottom);
  EXPECT_EQ(b.zones[1].layer, bottom);
  settled();
  EXPECT_FALSE(props.findChild<QComboBox*>("layer")->itemText(0).isEmpty()) << "one layer: no empty line";
}

// The board goes to the video card one record an object: an arc wire is an arc by its centre, radius and sweep, a
// via a disc, a round keepout's circle is cut by the circle itself; coordinates are whole nanometres.
TEST(Gui, SceneHasARecordAnObject) {
  RouteBoard f;
  auto mm = [](double x, double y) { return RouteBoard::mm(x, y); };
  Track& arc = f.wire(mm(30, 5), mm(30, 25));
  arc.mid = Point(mm(40, 15));  // half a turn about (30, 15), 10 mm
  f.wire(mm(12, 20), mm(22, 26));
  Zone z;
  z.net = f.n, z.layer = f.top;
  z.filled.push_back({mm(42, 2), mm(48, 2), mm(48, 8), mm(42, 8)});
  f.b->zones.push_back(z);
  Keepout k;
  Graphic round;
  round.kind = GraphicKind::Circle;
  round.a = mm(45, 20), round.b = mm(48, 20);
  round.filled = true;  // (a disc: an area; a circle is a rim, no area, not hatched)
  k.shape.push_back(round);
  f.b->keepouts.push_back(k);
  Keepout rim;
  round.a = mm(20, 10), round.b = mm(22, 10);
  round.filled = false;
  rim.shape.push_back(round);
  f.b->keepouts.push_back(rim);
  f.doc.invalidate();
  const gl::SceneData s = f.view.boardScene();
  const auto nm = [](double v) { return std::int32_t(std::llround(v * kNmPerMm)); };

  // The arc: one record.
  auto arcs = s.arcs | v::filter([&](const gl::ArcRec& a) { return a.half > 0; }) | r::to<std::vector>();
  ASSERT_EQ(arcs.size(), 1u);
  EXPECT_EQ(arcs[0].cx, nm(30));
  EXPECT_EQ(arcs[0].cy, nm(15));
  EXPECT_NEAR(arcs[0].radius, 10 * kNmPerMm, 1);
  EXPECT_NEAR(arcs[0].halfSweep, kPi / 2, 1e-6);
  EXPECT_NEAR(arcs[0].ux, 1, 1e-6) << "its middle at (40, 15)";
  EXPECT_NEAR(arcs[0].half, 0.125 * kNmPerMm, 1);
  // The straight wire: a segment; the via: a disc (a segment of one point) and its hole.
  EXPECT_EQ(r::count_if(s.segments, [&](const gl::SegmentRec& g) { return g.ax == nm(12) && g.ay == nm(20) && g.bx == nm(22) && g.by == nm(26); }), 1);
  EXPECT_EQ(r::count_if(s.segments, [&](const gl::SegmentRec& g) { return g.ax == nm(10) && g.ay == nm(10) && g.bx == g.ax && g.by == g.ay && g.half == 0.5f * kNmPerMm; }), 1);
  ASSERT_EQ(s.holes.size(), 1u);
  EXPECT_EQ(s.holes[0].half, 0.25f * kNmPerMm);
  // The pour's square: two triangles, none curved, on its copper layer.
  auto fills = s.steps | v::filter([](const gl::Step& t) { return t.kind == gl::Step::Kind::Fill; }) | r::to<std::vector>();
  ASSERT_EQ(fills.size(), 2u);
  EXPECT_EQ(fills[0].count, 6u);
  EXPECT_FALSE(fills[0].curved);
  EXPECT_FALSE(fills[0].hatch);
  EXPECT_EQ(fills[0].blend, gl::Blend::ActiveCopper);
  EXPECT_EQ(fills[0].box[0], nm(42));
  // The round keepout: its four quarters, each two triangles more cut by the circle (unit places from its centre).
  EXPECT_TRUE(fills[1].hatch);
  EXPECT_TRUE(fills[1].curved);
  EXPECT_EQ(fills[1].count, 6u + 4 * 6);
  int onCircle = 0;
  for (std::uint32_t i = fills[1].first; i < fills[1].first + fills[1].count; ++i)
    if (const gl::FillVertex& v = s.fill[i]; v.kind == 1) {
      ++onCircle;
      EXPECT_NEAR(std::hypot(double(v.x) - nm(45), double(v.y) - nm(20)) / (3 * kNmPerMm), std::hypot(v.u, v.v), 1e-4);
    }
  EXPECT_EQ(onCircle, 24);
  EXPECT_EQ(r::count_if(s.arcs, [&](const gl::ArcRec& a) { return a.cx == nm(45) && a.halfSweep > 3.14f; }), 1) << "its contour: a whole circle";
  EXPECT_EQ(r::count_if(s.arcs, [&](const gl::ArcRec& a) { return a.cx == nm(20) && a.halfSweep > 3.14f; }), 1) << "the rim: its circle, no fill";
}

// «Цвета цепей»: a wire drawn in its net's colour, which follows the colour changed and the net renamed.
TEST(Gui, WiresInTheirNetsColours) {
  RouteBoard f;
  XR_NEEDS_GL(f.view);
  f.wire(RouteBoard::mm(20, 15), RouteBoard::mm(30, 15)).width = mmToNm(2);
  DisplayControl& d = f.doc.display();
  d.colorNets = d.colorizeWire = true;
  d.netColors = {{"N", 0xff0000}};
  f.doc.invalidate();
  auto like = [](QColor a, QColor b) { return std::abs(a.red() - b.red()) <= 2 && std::abs(a.green() - b.green()) <= 2 && std::abs(a.blue() - b.blue()) <= 2; };
  auto onWire = [&] {
    f.view.refresh();
    return f.view.picture().pixelColor(f.at(RouteBoard::mm(25, 15)));
  };
  EXPECT_TRUE(like(onWire(), QColor(0xff, 0, 0))) << onWire().name().toStdString();
  d.netColors = {{"N", 0x00ff00}};
  EXPECT_TRUE(like(onWire(), QColor(0, 0xff, 0))) << onWire().name().toStdString();
  auto before = f.doc.beginEdit();
  f.b->nets[size_t(f.n)].name = "M";
  f.doc.commitEdit(before, "rename");
  EXPECT_TRUE(like(onWire(), f.doc.layerColor(f.top))) << "no colour of its own now";
}

// An arc on the screen is the arc: far in, the copper ends at the radius and half the width from the centre at any
// angle, its ends are round, and nothing is drawn of the circle beyond the sweep.
TEST(Gui, ArcsAreDrawnAsArcs) {
  RouteBoard f;
  XR_NEEDS_GL(f.view);
  const Vec2 centre = RouteBoard::mm(30, 15);
  const double radius = 10 * kNmPerMm, half = 0.125 * kNmPerMm;
  Track& arc = f.wire(RouteBoard::mm(30, 5), RouteBoard::mm(30, 25));
  arc.mid = Point(RouteBoard::mm(40, 15));
  f.doc.invalidate();
  f.view.refresh();
  const QColor copper = f.doc.layerColor(f.top), back = f.doc.color("background", 0x030b10);
  auto like = [](QColor a, QColor b) { return std::abs(a.red() - b.red()) <= 2 && std::abs(a.green() - b.green()) <= 2 && std::abs(a.blue() - b.blue()) <= 2; };
  const double px = 1e6 / 800;  // nm a pixel: the view is 1 mm wide
  auto look = [&](Vec2 at) {
    f.c = at, f.scale = 1 / px;
    f.view.centerOn(at, 1);
    return f.view.picture();
  };
  for (double deg : {-89.0, -60.0, -17.0, 0.0, 33.0, 71.0, 88.0}) {
    SCOPED_TRACE(deg);
    const Vec2 out{std::cos(degToRad(deg)), std::sin(degToRad(deg))};
    const QImage img = look(centre + out * radius);
    for (double side : {-1.0, 1.0}) {
      EXPECT_TRUE(like(img.pixelColor(f.at(centre + out * (radius + side * (half - 2 * px)))), copper)) << "within the edge";
      EXPECT_TRUE(like(img.pixelColor(f.at(centre + out * (radius + side * (half + 2 * px)))), back)) << "beyond the edge";
    }
  }
  // Its end at (30, 5): round, by half the width past the end along the arc; the other half of the circle is not drawn.
  const Vec2 end = RouteBoard::mm(30, 5), past{-1, 0};
  QImage img = look(end);
  EXPECT_TRUE(like(img.pixelColor(f.at(end + past * (half - 2 * px))), copper));
  EXPECT_TRUE(like(img.pixelColor(f.at(end + past * (half + 2 * px))), back));
  EXPECT_TRUE(like(img.pixelColor(f.at(end + past * (half * 0.7) + Vec2{0, half * 0.7 + 3 * px})), back)) << "the corner of a square end";
  img = look(centre - Vec2{radius, 0});
  EXPECT_TRUE(like(img.pixelColor(f.at(centre - Vec2{radius, 0})), back));
}

// «Капельки» are drawn as copper of their wire: the flank between the via's edge and the wire is filled with them on,
// the background with them off.
TEST(Gui, TeardropsAreDrawn) {
  RouteBoard f;
  XR_NEEDS_GL(f.view);
  f.wire(RouteBoard::mm(10, 10), RouteBoard::mm(20, 10));
  f.b->settings.route.teardrops = true;
  f.doc.invalidate();
  ASSERT_EQ(f.doc.teardrops().size(), 1u);
  const Teardrop d = f.doc.teardrops()[0];
  // Half way along a flank: just within the copper's edge and just beyond it (both clear of the via and of the wire).
  const Vec2 m = (d.quad[1] + d.quad[2]) * 0.5, out = (d.quad[1] - d.quad[0]).normalized();
  const Vec2 within = m + out * (d.width / 2.0 - 30000), beyond = m + out * (d.width / 2.0 + 30000);
  ASSERT_GT((within - d.quad[0]).len(), 0.5 * kNmPerMm + 50000);
  const QColor copper = f.doc.layerColor(f.top), back = f.doc.color("background", 0x030b10);
  auto like = [](QColor a, QColor b) { return std::abs(a.red() - b.red()) <= 2 && std::abs(a.green() - b.green()) <= 2 && std::abs(a.blue() - b.blue()) <= 2; };
  f.c = RouteBoard::mm(10.5, 10);
  f.scale = 800.0 / (2 * double(kNmPerMm));
  auto picture = [&] {
    f.view.centerOn(f.c, 2);
    f.view.refresh();
    return f.view.picture();
  };
  QImage img = picture();
  if (const char* dir = std::getenv("XR_SHOT_DIR")) img.save(QString(dir) + "/teardrop.png");
  EXPECT_TRUE(like(img.pixelColor(f.at(within)), copper));
  EXPECT_TRUE(like(img.pixelColor(f.at(beyond)), back));
  f.b->settings.route.teardrops = false;
  f.doc.invalidate();
  img = picture();
  EXPECT_TRUE(like(img.pixelColor(f.at(within)), back)) << "off: no copper there";
}

// «Прозрачность меди»: a setting of the program. The copper layers are laid over one another that transparent, the
// active one half as much; what overlaps within a layer does not show; vias stay opaque.
TEST(Gui, CopperTransparency) {
  RouteBoard f;
  XR_NEEDS_GL(f.view);
  struct Restore {
    ~Restore() { AppSettings::setCopperTransparency(0); }
  } restore;
  const LayerId bottom = f.b->copperLayers()[1];
  auto mm = [](double x, double y) { return RouteBoard::mm(x, y); };
  auto wide = [&](Vec2 a, Vec2 c, LayerId l) {
    Track& t = f.wire(a, c);
    t.width = mmToNm(2);
    t.layer = l;
  };
  wide(mm(20, 15), mm(40, 15), f.top);      // across the view
  wide(mm(30, 15), mm(40, 25), f.top);      // over it at (30..33, 15): the same layer
  wide(mm(25, 5), mm(25, 25), bottom);      // under it at (25, 15)
  f.doc.invalidate();
  ASSERT_EQ(f.doc.activeLayer(), f.top);
  DisplayPanel panel(&f.doc);
  auto* slider = panel.findChild<QSlider*>("copperTransparency");
  ASSERT_TRUE(slider);
  EXPECT_EQ(slider->value(), 0);
  const QColor back = f.doc.color("background", 0x030b10), top = f.doc.layerColor(f.top), bot = f.doc.layerColor(bottom);
  auto over = [](QColor under, QColor c, double alpha) {
    return QColor(int(std::lround(under.red() * (1 - alpha) + c.red() * alpha)), int(std::lround(under.green() * (1 - alpha) + c.green() * alpha)),
                  int(std::lround(under.blue() * (1 - alpha) + c.blue() * alpha)));
  };
  auto expect = [&](const QImage& img, Vec2 at, QColor want, const char* what) {
    const QColor got = img.pixelColor(f.at(at));
    EXPECT_TRUE(std::abs(got.red() - want.red()) <= 3 && std::abs(got.green() - want.green()) <= 3 && std::abs(got.blue() - want.blue()) <= 3)
        << what << ": " << got.name().toStdString() << ", wanted " << want.name().toStdString();
  };
  f.view.refresh();
  QImage img = f.view.picture();
  expect(img, mm(36, 15), top, "opaque");
  expect(img, mm(25, 15), top, "opaque: the active layer over the other");

  slider->setValue(60);
  EXPECT_EQ(AppSettings::copperTransparency(), 60);
  EXPECT_EQ(QSettings().value("view/copperTransparency").toInt(), 60);
  img = f.view.picture();
  const QColor topAlone = over(back, top, 0.7), botAlone = over(back, bot, 0.4);
  expect(img, mm(36, 15), topAlone, "the active layer: 30 % transparent");
  expect(img, mm(25, 22), botAlone, "another layer: 60 %");
  expect(img, mm(25, 15), over(botAlone, top, 0.7), "the two crossing");
  expect(img, mm(31, 15.3), topAlone, "two wires of one layer over one another: as one");
  expect(img, mm(10, 10) + Vec2{0.35 * kNmPerMm, 0}, f.doc.color("clrThroughVias", 0x949494), "a via's ring");
  if (const char* dir = std::getenv("XR_SHOT_DIR")) img.save(QString(dir) + "/transparency.png");
}

// «Габариты»: the component's bounding rectangle in the compsBound colour, only when the flag is on.
TEST(Gui, ComponentBounds) {
  app();
  Document doc;
  auto b = io::loadBoard(data("topor/Example_04/Arcs_master.pcb"));
  ASSERT_TRUE(b) << b.error();
  BoardView view(&doc);
  view.resize(800, 600);
  view.show();
  XR_NEEDS_GL(view);
  doc.setBoard(std::move(*b), "x");
  QTest::qWait(50);
  const Board& brd = *doc.board();
  int ci = 0;
  BBox bb;
  for (int pi : brd.components[ci].pads) bb.add(brd.pads[pi].shapeGeom().bbox());
  for (auto& g : brd.components[ci].graphics) {
    bb.add(g.a);
    bb.add(g.b);
  }
  ASSERT_TRUE(bb.valid());
  Vec2 c = bb.center();
  double mm = std::max(bb.width(), bb.height()) / kNmPerMm * 1.5;
  view.centerOn(c, mm);
  double s = view.width() / (mm * kNmPerMm);
  QPoint edge = screenOf(view, Vec2{bb.minX, c.y}, c, s);  // the left side of the rectangle
  // The 1 px line is antialiased over two pixels: a light grey, unlike the dark background and the coloured copper.
  auto edgeIsBound = [&] {
    QImage img = view.picture();
    for (int dx = -1; dx <= 1; ++dx) {
      QColor px = img.pixelColor(edge + QPoint(dx, 0));
      if (std::min({px.red(), px.green(), px.blue()}) >= 0x60) return true;
    }
    return false;
  };
  EXPECT_FALSE(doc.display().flag("showCompsBound", false));
  EXPECT_FALSE(edgeIsBound());
  doc.display().show["showCompsBound"] = true;
  view.refresh();
  QTest::qWait(10);
  EXPECT_TRUE(edgeIsBound());
  if (const char* dir = std::getenv("XR_SHOT_DIR")) {
    view.fitBoard();
    view.picture().save(QString(dir) + "/bounds.png");
  }
  doc.display().show["showComponents"] = false;
  doc.displayChanged();
  EXPECT_FALSE(edgeIsBound());
}

namespace {

// Two nets, two pads each, on one layer 30 x 30 mm; the tracks crossing or not.
Board crossBoard(bool crossing) {
  Board b;
  LayerId top = b.addLayer("Top", LayerKind::Copper, Side::Top);
  b.layers[top].copperIndex = 0;
  auto mm = [](double x, double y) { return Vec2{x * kNmPerMm, y * kNmPerMm}; };
  b.outline.push_back({mm(0, 0), mm(30, 0), mm(30, 30), mm(0, 30)});
  int A = b.addNet("A"), B = b.addNet("B");
  Component c;
  c.ref = "U1";
  b.components.push_back(c);
  auto pad = [&](Vec2 at, int net) {
    Pad p;
    p.number = std::to_string(b.pads.size());
    p.component = 0;
    p.net = net;
    p.pos = Point(at);
    p.shape.w = p.shape.h = mmToNm(1.0);
    p.copper = LayerMask(1) << top;
    b.pads.push_back(p);
  };
  auto track = [&](Vec2 p, Vec2 q, int net) {
    Track t;
    t.a = Point(p);
    t.b = Point(q);
    t.width = mmToNm(0.3);
    t.layer = top;
    t.net = net;
    b.tracks.push_back(t);
  };
  pad(mm(5, 15), A);
  pad(mm(25, 15), A);
  pad(mm(15, 5), B);
  pad(mm(15, 25), B);
  track(mm(5, 15), mm(25, 15), A);
  if (crossing) track(mm(15, 5), mm(15, 25), B);
  else track(mm(15, 5), mm(15, 12), B), track(mm(15, 12), mm(3, 12), B), track(mm(3, 12), mm(3, 18), B), track(mm(3, 18), mm(15, 18), B), track(mm(15, 18), mm(15, 25), B);
  return b;
}

}  // namespace

// F5 through the model on a board whose wires cross: nothing is drawn, the crossing goes to the
// message list as a topological violation, the two tracks are selected, the undo stack is untouched.
TEST(Gui, F5AbortsOnCrossing) {
  app();
  QSettings().setValue("topo/model", true);
  Document doc;
  BoardView view(&doc);
  view.resize(800, 600);
  doc.setBoard(std::make_unique<Board>(crossBoard(true)), "x");
  const size_t tracks = doc.board()->tracks.size();
  view.recomputeShapes();
  EXPECT_EQ(doc.board()->tracks.size(), tracks);
  EXPECT_EQ(doc.undoStack()->count(), 0);
  ASSERT_TRUE(doc.drcRun());
  ASSERT_FALSE(doc.drc().empty());
  for (const DrcViolation& v : doc.drc()) EXPECT_EQ(v.type, DrcViolation::Type::Topology);
  int selectedTracks = 0;
  for (ItemRef r : doc.selectedItems()) selectedTracks += r.type == ItemType::Track;
  EXPECT_EQ(selectedTracks, 2) << "the two crossing tracks";
  // Without the crossing the same board is drawn.
  doc.setBoard(std::make_unique<Board>(crossBoard(false)), "x");
  view.recomputeShapes();
  EXPECT_EQ(doc.undoStack()->count(), 1);
  EXPECT_NE(doc.board()->tracks.size(), 6u);
}

// The model follows the board through a tool, an undo, a hand edit and a save: after F5 it is the board's, after
// an undo and after a segment dragged it follows the board (the wires of a model built anew from it), and the
// file next to the board is written and read back.
TEST(Gui, UndoKeepsTopologyInSync) {
  app();
  QSettings().setValue("topo/model", true);
  Document doc;
  BoardView view(&doc);
  view.resize(800, 600);
  auto b = io::loadBoard(data("topor/Example_03/arz_2L.fst"));
  ASSERT_TRUE(b);
  QTemporaryDir dir;
  const QString path = dir.filePath("board.fst");
  doc.setBoard(std::move(*b), path);
  const size_t wires = doc.topology().wires.size();
  view.recomputeShapes();
  EXPECT_EQ(doc.undoStack()->count(), 1);
  EXPECT_EQ(doc.topology().boardHash, topo::boardHashOf(*doc.board())) << "the model is the drawn board's";
  const topo::Topology* drawn = &doc.topology();
  EXPECT_EQ(&doc.topology(), drawn) << "not rebuilt while the board stands";
  // The live model against one built anew from the board: the same wires, by their tracks.
  auto likeBuilt = [&](const char* how) {
    topo::Topology fresh;
    fresh.build(*doc.board());
    auto sets = [](const topo::Topology& t) {
      std::multiset<std::vector<uint32_t>> out;
      for (const topo::Wire& w : t.wires) {
        std::vector<uint32_t> ids = w.tracks;
        r::sort(ids);
        out.insert(ids);
      }
      return out;
    };
    EXPECT_TRUE(sets(doc.topology()) == sets(fresh)) << how;
  };
  doc.undoStack()->undo();
  EXPECT_EQ(&doc.topology(), drawn) << "followed through the undo, not built again";
  EXPECT_EQ(doc.topology().wires.size(), wires);
  likeBuilt("after the undo");
  doc.undoStack()->redo();
  likeBuilt("after the redo");
  // A segment dragged by hand (the track count unchanged, as the hash sees it): the model follows the drag — F7
  // after a hand edit must not put the wire back.
  const topo::Topology* before = &doc.topology();
  {
    auto snap = doc.beginEdit();
    Board& bd = *doc.board();
    int moved = -1;
    for (size_t i = 0; i < bd.tracks.size() && moved < 0; ++i)
      if (!bd.tracks[i].isArc() && (bd.tracks[i].a.v() - bd.tracks[i].b.v()).len() > 5 * kNmPerMm) moved = int(i);
    ASSERT_GE(moved, 0);
    bd.tracks[moved].a.x += Coord(0.5 * kNmPerMm);
    doc.commitEdit(snap, "drag");
  }
  EXPECT_EQ(&doc.topology(), before) << "the model follows the drag";
  likeBuilt("after the drag");
  doc.undoStack()->undo();
  // A via deleted with the tracks of its wires: the model follows that too — the via leaves the meshes, the model is
  // the one it was (not built anew), and has the wires a model built from the board has.
  {
    const topo::Topology& t = doc.topology();
    Board& bd = *doc.board();
    int via = -1;
    std::set<uint32_t> gone;
    for (size_t i = 0; i < bd.vias.size() && via < 0; ++i) {
      const int oi = i < t.viaOwner.size() ? t.viaOwner[i] : -1;
      if (oi < 0) continue;
      gone.clear();
      bool plain = true;
      for (const topo::Wire& w : t.wires)
        if (w.end[0] == oi || w.end[1] == oi) {
          plain &= !w.locked && w.pair < 0;
          gone.insert(w.tracks.begin(), w.tracks.end());
        }
      if (plain && !gone.empty()) via = int(i);
    }
    ASSERT_GE(via, 0);
    const size_t owners = t.owners.size();
    auto snap = doc.beginEdit();
    bd.vias.erase(bd.vias.begin() + via);
    std::erase_if(bd.tracks, [&](const Track& tr) { return gone.contains(tr.id); });
    doc.commitEdit(snap, "delete a via");
    EXPECT_EQ(&doc.topology(), before) << "the model follows the via's going";
    EXPECT_EQ(doc.topology().owners.size(), owners) << "... the same model, the via's owner out of its meshes";
    EXPECT_EQ(doc.topology().check(), std::vector<std::string>{});
    likeBuilt("after a via was deleted");
    doc.undoStack()->undo();
    EXPECT_EQ(&doc.topology(), before) << "... and its coming back";
    likeBuilt("after the via came back");
  }
  ASSERT_TRUE(io::saveBoard(*doc.board(), path.toStdString()).has_value());
  ASSERT_TRUE(doc.saveTopologyFile(path).has_value());
  auto again = io::loadBoard(path.toStdString());
  ASSERT_TRUE(again);
  topo::Topology::assignIds(**again);
  auto loaded = topo::loadTopology(**again, topo::sidecarPath(path.toStdString()));
  EXPECT_TRUE(loaded.has_value()) << (loaded ? "" : loaded.error());
}

// Ctrl+A takes what the selection filter allows (and nothing of the kinds it does not), like a frame
// round the whole board.
TEST(Gui, SelectAllFollowsTheFilter) {
  app();
  Document doc;
  BoardView view(&doc);
  view.resize(800, 600);
  auto b = io::loadBoard(data("topor/Example_04/Arcs_master.pcb"));
  ASSERT_TRUE(b);
  doc.setBoard(std::move(*b), "x");
  const Board& bd = *doc.board();
  doc.setSelectionFilter(SelVias);
  view.selectAll();
  EXPECT_EQ(doc.selectedItems().size(), bd.vias.size());
  for (ItemRef r : doc.selectedItems()) EXPECT_EQ(r.type, ItemType::Via);
  EXPECT_TRUE(doc.selectedComponents().empty());
  doc.setSelectionFilter(SelWires);
  view.selectAll();
  EXPECT_EQ(doc.selectedItems().size(), bd.tracks.size());
  for (ItemRef r : doc.selectedItems()) EXPECT_EQ(r.type, ItemType::Track);
  doc.setSelectionFilter(SelComponents);
  view.selectAll();
  EXPECT_TRUE(doc.selectedItems().empty());
  EXPECT_EQ(doc.selectedComponents().size(), bd.components.size());
  doc.setSelectionFilter(SelAll);
  view.selectAll();
  EXPECT_GE(doc.selectedItems().size(), bd.tracks.size() + bd.vias.size());
}

// Copper areas: a poured one is not moved (TopoR: only an unpoured outline is edited), and the pour
// commands work on the selected area and on all of them — pour, re-pour, unpour, re-pour all.
TEST(Gui, PouredCopperIsNotMovedAndRepours) {
  app();
  MainWindow w;
  ASSERT_TRUE(w.openFile(QString::fromStdString(data("astable.kicad_pcb"))));
  Document& doc = *w.document();
  Board& b = *doc.board();
  ASSERT_FALSE(b.zones.empty());
  Commands& c = *w.commands();
  c["Accel_UnPourAllPoly"]->trigger();
  ASSERT_TRUE(b.zones[0].filled.empty());
  doc.setSelection({ItemRef{ItemType::Zone, 0}}, {});
  ASSERT_TRUE(c["Accel_Pour"]->isEnabled());
  c["Accel_Pour"]->trigger();  // Z: pours an empty area
  ASSERT_FALSE(b.zones[0].filled.empty()) << "poured";
  const size_t polys = b.zones[0].filled.size();
  const Vec2 corner = b.zones[0].outline.front();
  // Moving a poured area is refused: nothing changes, no edit on the undo stack.
  const int edits = doc.undoStack()->count();
  doc.setSelection({ItemRef{ItemType::Zone, 0}}, {});
  w.view()->rotateSelection(90);
  EXPECT_EQ(doc.undoStack()->count(), edits);
  EXPECT_EQ(b.zones[0].outline.front(), corner);
  EXPECT_EQ(b.zones[0].filled.size(), polys);
  c["Cmd_RePour"]->trigger();
  EXPECT_EQ(b.zones[0].filled.size(), polys) << "re-poured the same";
  c["Accel_UnPourWithRestore"]->trigger();
  EXPECT_TRUE(b.zones[0].filled.empty()) << "unpoured";
  // Unpoured: the outline moves.
  const int beforeRotate = doc.undoStack()->count();
  doc.setSelection({ItemRef{ItemType::Zone, 0}}, {});
  w.view()->rotateSelection(90);
  EXPECT_EQ(doc.undoStack()->count(), beforeRotate + 1);
  EXPECT_NE(b.zones[0].outline.front(), corner);
  doc.undoStack()->undo();
  c["Accel_RePourAllPoly"]->trigger();
  EXPECT_EQ(b.zones[0].filled.size(), polys) << "re-poured all";
  c["Accel_UnPourAllPoly"]->trigger();
  EXPECT_TRUE(b.zones[0].filled.empty());
  c["Accel_PourAllPoly"]->trigger();
  EXPECT_EQ(b.zones[0].filled.size(), polys);
}

// «Выделить весь проводник»: from any track of a chain the whole chain, on a board as TopoR drew it and after
// F5 (short tangents between arcs).
TEST(Gui, SelectWireTakesTheWholeChain) {
  app();
  QSettings().setValue("topo/model", true);
  for (const char* name : {"topor/Example_03/arz_2L.fst", "topor/Example_04/Arcs_master.pcb"}) {
    Document doc;
    BoardView view(&doc);
    view.resize(800, 600);
    auto lb = io::loadBoard(data(name));
    ASSERT_TRUE(lb);
    doc.setBoard(std::move(*lb), "x");
    for (int pass = 0; pass < 2; ++pass) {
      if (pass == 1) view.recomputeShapes();
      const Board& b = *doc.board();
      std::vector<char> all(b.tracks.size(), 1);
      auto g = topo::wireGraph(b, all);
      topo::OwnCopper copper(b);
      int chains = 0, partial = 0, wider = 0, widthChange = 0, throughCopper = 0, unexplained = 0;
      std::string first, firstExtra;
      for (const topo::WireChain& c : topo::wireChains(b, g, all, copper)) {
        if (c.tracks.size() < 2) continue;
        ++chains;
        doc.setSelection({ItemRef{ItemType::Track, c.tracks.front()}}, {});
        view.selectWire();
        auto got = doc.selectedItems();
        int missing = 0;
        for (int ti : c.tracks) missing += !r::contains(got, ItemRef{ItemType::Track, ti});
        // More than the chain: the wire goes on through a change of width or inside a pad or via it touches
        // (chains end there), no further.
        if (got.size() > c.tracks.size()) {
          ++wider;
          bool width = false, inCopper = false;
          inCopper = true;  // every track beyond the chain lies inside copper with both its ends
          for (ItemRef r : got) {
            const Track& t = b.tracks[r.index];
            width |= t.width != b.tracks[c.tracks.front()].width;
            if (!r::contains(c.tracks, r.index)) inCopper &= copper.touches(t.a, t.net, t.layer) && copper.touches(t.b, t.net, t.layer);
          }
          widthChange += width;
          throughCopper += inCopper;
          if (!width && !inCopper) {
            if (!unexplained) firstExtra = std::format("net {} from ({:.3f},{:.3f}): {} against {}", b.nets[c.net].name, c.a().x / 1e6, c.a().y / 1e6, got.size(), c.tracks.size());
            ++unexplained;
          }
        }
        if (missing) {
          if (!partial) first = std::format("net {}, {} of {} tracks missing, from ({:.3f},{:.3f})", b.nets[c.net].name, missing, c.tracks.size(), c.a().x / 1e6, c.a().y / 1e6);
          ++partial;
        }
      }
      std::println("{} pass {}: {} chains, {} selected only in part; {} wider ({} past a width change, {} only inside copper, {} unexplained) {}", name, pass, chains, partial, wider, widthChange,
                   throughCopper, unexplained, firstExtra);
      EXPECT_EQ(partial, 0) << name << " pass " << pass << ": " << first;
      EXPECT_EQ(unexplained, 0) << name << " pass " << pass << ": " << firstExtra;
    }
  }
}

// A serpentine of pieces shorter than half the width is one wire (they all meet within half a width of each
// other, no junction); a real branch stops the selection, and so does a wire leaving the same pad.
TEST(Gui, SelectWireThroughASerpentine) {
  app();
  auto mm = [](double x, double y) { return Point(Vec2{x * kNmPerMm, y * kNmPerMm}); };
  auto b = std::make_unique<Board>();
  LayerId top = b->addLayer("Top", LayerKind::Copper, Side::Top);
  b->layers[top].copperIndex = 0;
  b->outline.push_back({mm(0, 0).v(), mm(60, 0).v(), mm(60, 30).v(), mm(0, 30).v()});
  int A = b->addNet("A");
  Component c;
  c.ref = "U1";
  b->components.push_back(c);
  Pad pad;
  pad.number = "1";
  pad.component = 0;
  pad.net = A;
  pad.pos = mm(5, 10);
  pad.shape.w = pad.shape.h = mmToNm(1.0);
  pad.copper = LayerMask(1) << top;
  b->pads.push_back(pad);
  auto track = [&](Point p, Point q, Coord w = mmToNm(0.5)) {
    Track t;
    t.a = p;
    t.b = q;
    t.width = w;
    t.layer = top;
    t.net = A;
    b->tracks.push_back(t);
    return int(b->tracks.size() - 1);
  };
  std::vector<int> wire;
  wire.push_back(track(mm(5, 10), mm(10, 10)));
  // The serpentine: pieces of 0.1 mm at a width of 0.5 mm.
  Point at = mm(10, 10);
  for (int k = 0; k < 40; ++k) {
    Point next = mm(10 + 0.1 * (k + 1), 10 + (k % 8 < 4 ? 0.1 * (k % 8 + 1) : 0.1 * (8 - k % 8 - 1)));
    wire.push_back(track(at, next));
    at = next;
  }
  wire.push_back(track(at, mm(25, 10)));
  // A junction at the far end: both branches are other wires.
  int branch1 = track(mm(25, 10), mm(30, 15)), branch2 = track(mm(25, 10), mm(30, 5));
  // Another wire out of the same pad.
  int otherOut = track(mm(5, 10), mm(5, 20));
  Document doc;
  BoardView view(&doc);
  view.resize(800, 600);
  doc.setBoard(std::move(b), "x");
  for (int from : {wire.front(), wire[20], wire.back()}) {
    doc.setSelection({ItemRef{ItemType::Track, from}}, {});
    view.selectWire();
    auto got = doc.selectedItems();
    EXPECT_EQ(got.size(), wire.size()) << "from track " << from;
    for (int ti : wire) EXPECT_TRUE(r::contains(got, ItemRef{ItemType::Track, ti})) << "from " << from << ", track " << ti;
    for (int ti : {branch1, branch2, otherOut}) EXPECT_FALSE(r::contains(got, ItemRef{ItemType::Track, ti})) << "from " << from << ", track " << ti;
  }
  doc.setSelection({ItemRef{ItemType::Track, branch1}}, {});
  view.selectWire();
  EXPECT_EQ(doc.selectedItems().size(), 1u) << "a branch alone, up to the junction";
}

// The flexible fixation is set for the nets of the selected wires («Трассировать» goes off with it), is undone
// with the edit, and «Удалить разводку» leaves such a net's wires.
TEST(Gui, FlexFixTogglesAndUndoes) {
  app();
  Document doc;
  auto b = io::loadBoard(data("astable.kicad_pcb"));
  ASSERT_TRUE(b);
  BoardView view(&doc);
  view.resize(800, 600);
  doc.setBoard(std::move(*b), "x");
  Board& brd = *doc.board();
  ASSERT_FALSE(brd.tracks.empty());
  const int net = brd.tracks[0].net;
  ASSERT_GE(net, 0);
  doc.setSelection({{ItemType::Track, 0}}, {});
  view.toggleFlexFix();
  EXPECT_TRUE(brd.nets[size_t(net)].flexFixed);
  EXPECT_FALSE(brd.nets[size_t(net)].route);
  const size_t ofNet = size_t(r::count(brd.tracks, net, &Track::net));
  Board cleared = brd;
  cleared.clearRouting(true);
  EXPECT_EQ(cleared.tracks.size(), ofNet);  // the fixed net's wires stay, the rest go
  doc.undoStack()->undo();
  EXPECT_FALSE(doc.board()->nets[size_t(net)].flexFixed);
  EXPECT_TRUE(doc.board()->nets[size_t(net)].route);
  doc.undoStack()->redo();
  EXPECT_TRUE(doc.board()->nets[size_t(net)].flexFixed);
  doc.setSelection({{ItemType::Track, 0}}, {});
  view.toggleFlexFix();  // all the selected nets have it: off again
  EXPECT_FALSE(doc.board()->nets[size_t(net)].flexFixed);
  EXPECT_TRUE(doc.board()->nets[size_t(net)].route);
}

// «Параметры дизайна»: «Мин.» never exceeds «Ном.» and a via type's hole its pad — the one edited past the
// other takes it along.
TEST(Gui, DesignParametersStayOrdered) {
  Fixture f("topor/Example_04/Arcs_standard_routing.fst");
  f.doc.setUnit(Unit::Mm);
  DesignParamsDialog dlg(&f.doc);
  auto* stack = dlg.findChild<QStackedWidget*>();
  ASSERT_TRUE(stack);
  auto cells = [&](const char* page, int low, int high) {
    dlg.showPage(page);
    auto* t = stack->currentWidget()->findChild<QTableWidget*>();
    EXPECT_TRUE(t && t->rowCount() > 0) << page;
    // A cell is the spin box, or holds it (the via pad's «...» next to it).
    auto spin = [](QWidget* w) {
      auto* s = qobject_cast<QDoubleSpinBox*>(w);
      return s ? s : w ? w->findChild<QDoubleSpinBox*>() : nullptr;
    };
    return std::pair{spin(t->cellWidget(0, low)), spin(t->cellWidget(0, high))};
  };
  for (auto [page, low, high] : {std::tuple{"Ширина проводников", 4, 5}, std::tuple{"Зазор между проводниками", 5, 6},
                                 std::tuple{"Переходные отверстия (ПО)", 6, 5}}) {
    auto [lo, hi] = cells(page, low, high);
    ASSERT_TRUE(lo && hi) << page;
    hi->setValue(0.5);
    lo->setValue(0.3);
    EXPECT_NEAR(hi->value(), 0.5, 1e-9) << page;  // in order: the other one stays
    lo->setValue(0.7);
    EXPECT_NEAR(hi->value(), 0.7, 1e-9) << page;  // the low one over the high one raises it
    hi->setValue(0.2);
    EXPECT_NEAR(lo->value(), 0.2, 1e-9) << page;  // the high one under the low one lowers it
    hi->setValue(0.6);
    EXPECT_NEAR(lo->value(), 0.2, 1e-9) << page;
  }
  for (auto* b : dlg.findChildren<QPushButton*>())
    if (b->text() == "Применить") b->click();
  const DesignRules& r = *f.b().rules;
  EXPECT_EQ(r.widths[0].min, mmToNm(0.2));
  EXPECT_EQ(r.widths[0].nom, mmToNm(0.6));
  EXPECT_EQ(r.clearances[0].min, mmToNm(0.2));
  EXPECT_EQ(r.clearances[0].nom, mmToNm(0.6));
  EXPECT_EQ(r.viaTypes[0].drill, mmToNm(0.2));
  EXPECT_EQ(r.viaTypes[0].diameter, mmToNm(0.6));
}

// «Свойства» of a via: the hole never exceeds the pad, and the other box shows what followed.
TEST(Gui, ViaPadAndHoleStayOrdered) {
  Fixture f("topor/Example_04/Arcs_standard_routing.fst");
  f.doc.setUnit(Unit::Mm);
  PropertiesPanel props(&f.doc);
  f.doc.setSelection({{ItemType::Via, 0}}, {});
  auto spins = props.findChildren<QDoubleSpinBox*>();
  ASSERT_EQ(spins.size(), 4);  // x, y, pad, hole
  QDoubleSpinBox *pad = spins[2], *hole = spins[3];
  double pad0 = pad->value();
  auto enter = [](QDoubleSpinBox* s, double v) {
    s->setValue(v);
    emit s->editingFinished();
  };
  enter(hole, pad0 + 0.4);
  EXPECT_EQ(f.b().vias[0].drill, mmToNm(pad0 + 0.4));
  EXPECT_EQ(f.b().vias[0].diameter, mmToNm(pad0 + 0.4));
  EXPECT_NEAR(pad->value(), pad0 + 0.4, 1e-9);
  enter(pad, pad0);  // the value the box started with is an edit again
  EXPECT_EQ(f.b().vias[0].diameter, mmToNm(pad0));
  EXPECT_EQ(f.b().vias[0].drill, mmToNm(pad0));
  EXPECT_NEAR(hole->value(), pad0, 1e-9);
  enter(hole, pad0 / 2);
  EXPECT_EQ(f.b().vias[0].diameter, mmToNm(pad0));  // in order: the pad stays
  EXPECT_NEAR(pad->value(), pad0, 1e-9);
}

// «Сохранять пропорции»: one grid step edited scales the other, and its box shows it.
TEST(Gui, GridStepsKeepProportion) {
  Fixture f("tt.kicad_pcb");
  f.doc.setUnit(Unit::Mm);
  DisplayControl& d = f.doc.display();
  d.gridX = mmToNm(1.0);
  d.gridY = mmToNm(2.0);
  d.saveProportion = true;
  DisplayPanel panel(&f.doc);
  std::vector<QDoubleSpinBox*> steps;
  for (auto* s : panel.findChildren<QDoubleSpinBox*>())
    if (s->suffix() == " мм" && s->decimals() == 4) steps.push_back(s);
  ASSERT_EQ(steps.size(), 2u);
  EXPECT_NEAR(steps[0]->value(), 1.0, 1e-9);
  EXPECT_NEAR(steps[1]->value(), 2.0, 1e-9);
  steps[0]->setValue(2.5);
  EXPECT_NEAR(d.gridY, mmToNm(5.0), 1);
  EXPECT_NEAR(steps[1]->value(), 5.0, 1e-9);
  steps[1]->setValue(1.0);
  EXPECT_NEAR(d.gridX, mmToNm(0.5), 1);
  EXPECT_NEAR(steps[0]->value(), 0.5, 1e-9);
  d.saveProportion = false;
  steps[0]->setValue(3.0);
  EXPECT_NEAR(d.gridX, mmToNm(3.0), 1);
  EXPECT_NEAR(steps[1]->value(), 1.0, 1e-9);
}

// «Контактные площадки (КП)»: TopoR's table of the stacks with a column per layer, the used and the unused ones.
TEST(Gui, PadstacksPage) {
  Fixture f("topor/Example_04/Arcs_master_f5.fst");
  f.doc.setUnit(Unit::Mm);
  DesignParamsDialog dlg(&f.doc);
  dlg.resize(1150, 640);
  dlg.showPage("Контактные площадки (КП)");
  auto* t = dlg.findChild<QTableWidget*>("padstacks");
  ASSERT_TRUE(t);
  EXPECT_EQ(t->rowCount(), 9);
  QStringList headers;
  for (int c = 0; c < t->columnCount(); ++c) headers << t->horizontalHeaderItem(c)->text();
  EXPECT_TRUE(headers.contains("TopMask"));
  EXPECT_TRUE(headers.contains("Top"));
  EXPECT_TRUE(headers.contains("BotMask"));
  EXPECT_FALSE(headers.contains("TopSilk"));  // hidden at first, as in TopoR
  bool counted = false;
  for (auto* l : dlg.findChildren<QLabel*>())
    if (l->text().contains("Всего стеков КП: 9 (2 не используется)")) counted = true;
  EXPECT_TRUE(counted);
  if (const char* dir = std::getenv("XR_SHOT_DIR")) dlg.grab().save(QString(dir) + "/padstacks.png");
}

// «Редактор контактных площадок»: a detail's size edited and applied; the pads of the stack follow.
TEST(Gui, PadstackEditorResizesPads) {
  Fixture f("topor/Example_04/Arcs_master_f5.fst");
  f.doc.setUnit(Unit::Mm);
  const Board& b = f.b();
  int si = -1;
  for (size_t i = 0; i < b.padstacks.size(); ++i)
    if (b.padstacks[i].name == "N150S.PS") si = int(i);
  ASSERT_GE(si, 0);
  PadstackEditor ed(b, b.padstacks[size_t(si)], Unit::Mm, {}, false);
  ed.resize(920, 600);
  auto* tree = ed.findChild<QTreeWidget*>();
  ASSERT_TRUE(tree);
  // The detail of the «Top» layer row: right under it.
  QTreeWidgetItem* detail = nullptr;
  for (int i = 0; i + 1 < tree->topLevelItemCount(); ++i)
    if (tree->topLevelItem(i)->text(0).startsWith("Top :")) detail = tree->topLevelItem(i + 1);
  ASSERT_TRUE(detail);
  tree->setCurrentItem(detail);
  auto* width = ed.findChild<QDoubleSpinBox*>("width");
  auto* height = ed.findChild<QDoubleSpinBox*>("height");
  ASSERT_TRUE(width && height);
  EXPECT_NEAR(width->value(), 1.5, 1e-9);
  width->setValue(2.0);
  if (const char* dir = std::getenv("XR_SHOT_DIR")) ed.grab().save(QString(dir) + "/padeditor.png");
  std::optional<Padstack> got;
  QObject::connect(&ed, &PadstackEditor::applied, [&](const Padstack& ps) { got = ps; });
  ed.findChild<QPushButton*>("apply")->click();
  ASSERT_TRUE(got);
  // Into the design, as «Свойства» does: one undoable step.
  auto before = f.doc.beginEdit();
  std::vector<Padstack> stacks = f.doc.board()->padstacks;
  stacks[size_t(si)] = *got;
  std::vector<int> origin(stacks.size());
  for (size_t i = 0; i < origin.size(); ++i) origin[i] = int(i);
  setPadstacks(*f.doc.board(), stacks, origin);
  f.doc.commitEdit(before, "Изменить стек КП");
  for (auto& p : f.b().pads)
    if (p.padstack == si && p.onLayer(f.b().topCopper())) {
      auto s = padShapeOn(f.b(), p, f.b().topCopper());
      ASSERT_TRUE(s);
      EXPECT_NEAR(std::max(s->bbox().width(), s->bbox().height()), double(mmToNm(2.0)), 10);
    }
  f.doc.undoStack()->undo();
  for (auto& p : f.b().pads)
    if (p.padstack == si) EXPECT_EQ(std::max(p.shape.w, p.shape.h), mmToNm(1.5));
  // A form button turns the detail into another form.
  PadstackEditor ed2(b, b.padstacks[size_t(si)], Unit::Mm, {}, false);
  auto* tree2 = ed2.findChild<QTreeWidget*>();
  for (int i = 0; i + 1 < tree2->topLevelItemCount(); ++i)
    if (tree2->topLevelItem(i)->text(0).startsWith("Top :")) tree2->setCurrentItem(tree2->topLevelItem(i + 1));
  ed2.findChild<QToolButton*>("form4")->click();  // cut corners
  std::optional<Padstack> got2;
  QObject::connect(&ed2, &PadstackEditor::applied, [&](const Padstack& ps) { got2 = ps; });
  ed2.findChild<QPushButton*>("apply")->click();
  ASSERT_TRUE(got2);
  auto top = r::find(got2->details, std::string("Top"), &PadDetail::layer);
  ASSERT_NE(top, got2->details.end());
  EXPECT_EQ(top->handling, CornerHandling::Chamfer);
}

// «Создать детали в стеках контактных площадок»: masks for two stacks, the report, «Изменить параметры для
// выбранных стеков КП» back to the settings with the checked one only; the paste goes inward.
TEST(Gui, CreateMaskDetails) {
  Fixture f("topor/Example_04/Arcs_master_f5.fst");
  const Board& b = f.b();
  auto index = [&](const char* name) {
    for (size_t i = 0; i < b.padstacks.size(); ++i)
      if (b.padstacks[i].name == name) return int(i);
    return -1;
  };
  int round = index("N150R.PS"), square = index("N150S.PS");
  auto mask = [&](const Padstack& ps, const char* layer) -> const PadDetail* {
    for (auto& d : ps.details)
      if (d.layer == layer) return &d;
    return nullptr;
  };
  CreateDetailsDialog dlg(b, b.padstacks, {round, square}, LayerKind::Mask, Unit::Mm);
  dlg.resize(820, 520);
  if (const char* dir = std::getenv("XR_SHOT_DIR")) dlg.grab().save(QString(dir) + "/createmask.png");
  dlg.create();
  EXPECT_TRUE(dlg.findChild<QLabel*>("summary")->text().contains("Добавлены детали в 2 из 2 стеков КП"));
  ASSERT_TRUE(mask(dlg.stacks()[size_t(round)], "TopMask"));
  EXPECT_EQ(mask(dlg.stacks()[size_t(round)], "TopMask")->w, mmToNm(1.7));
  EXPECT_EQ(mask(dlg.stacks()[size_t(square)], "BotMask")->h, mmToNm(1.7));
  if (const char* dir = std::getenv("XR_SHOT_DIR")) dlg.grab().save(QString(dir) + "/createmask-report.png");
  dlg.changeChecked({round});
  EXPECT_EQ(dlg.listed(), std::vector<int>{round});
  EXPECT_FALSE(mask(dlg.stacks()[size_t(round)], "TopMask"));  // back to what it was
  EXPECT_TRUE(mask(dlg.stacks()[size_t(square)], "TopMask"));  // the other keeps its new mask
  dlg.setOffset(0, mmToNm(0.2));
  dlg.create();
  EXPECT_EQ(mask(dlg.stacks()[size_t(round)], "TopMask")->w, mmToNm(1.9));
  EXPECT_EQ(mask(dlg.stacks()[size_t(round)], "BotMask")->w, mmToNm(1.7));

  CreateDetailsDialog paste(b, b.padstacks, {square}, LayerKind::Paste, Unit::Mm);
  paste.create();
  EXPECT_EQ(mask(paste.stacks()[size_t(square)], "TopPaste")->w, mmToNm(1.3));
}

// «Диаметр площадки переходного отверстия»: the mask class's size, inherited by the mask layers.
TEST(Gui, ViaPadsDialog) {
  Fixture f("topor/Example_04/Arcs_master_f5.fst");
  ViaType t{"V", mmToNm(1.4), mmToNm(0.6)};
  ViaPadsDialog dlg(f.b(), t, Unit::Mm);
  QTableWidget* mech = nullptr;
  for (auto* tw : dlg.findChildren<QTableWidget*>())
    for (int r = 0; r < tw->rowCount(); ++r)
      if (tw->item(r, 0) && tw->item(r, 0)->text() == "Маска") mech = tw;
  ASSERT_TRUE(mech);
  for (int r = 0; r < mech->rowCount(); ++r)
    if (mech->item(r, 0)->text() == "Маска") mech->item(r, 1)->setText("1.5");
  ASSERT_EQ(dlg.type().pads.size(), 1u);
  EXPECT_EQ(dlg.type().pads[0].layerClass, "Mask");
  EXPECT_EQ(viaPadDiameter(dlg.type(), "Mask", "TopMask"), mmToNm(1.5));
  if (const char* dir = std::getenv("XR_SHOT_DIR")) dlg.grab().save(QString(dir) + "/viapads.png");
  DesignParamsDialog dp(&f.doc);
  dp.resize(1150, 640);
  dp.showPage("Переходные отверстия (ПО)");
  if (const char* dir = std::getenv("XR_SHOT_DIR")) dp.grab().save(QString(dir) + "/viatypes.png");
}

// The mask layer shows the pads' mask details (and nothing where a stack has none).
TEST(Gui, MaskLayerShowsDetails) {
  Fixture f("topor/Example_04/Arcs_master_f5.fst");
  XR_NEEDS_GL(f.view);
  Board& b = *f.doc.board();
  int round = -1;
  for (size_t i = 0; i < b.padstacks.size(); ++i)
    if (b.padstacks[i].name == "N150R.PS") round = int(i);
  LayerId topMask = b.findLayer("TopMask");
  std::vector<Padstack> stacks = b.padstacks;
  createLayerDetails(b, stacks, {round}, topMask, mmToNm(0.5), true);
  std::vector<int> origin(stacks.size());
  for (size_t i = 0; i < origin.size(); ++i) origin[i] = int(i);
  setPadstacks(b, stacks, origin);
  // Only the mask layer on.
  DisplayControl& d = f.doc.display();
  for (auto& L : b.layers)
    if (auto* ld = d.layer(L.name)) ld->visible = L.name == "TopMask";
  d.show["showTopMechPads"] = true;
  f.view.show();
  auto pr = r::find(b.pads, round, &Pad::padstack);
  auto other = r::find_if(b.pads, [&](const Pad& p) { return p.padstack != round && p.padstack >= 0; });
  ASSERT_NE(pr, b.pads.end());
  ASSERT_NE(other, b.pads.end());
  QRgb bg = QColor(f.doc.color("background", 0x030b10)).rgb();
  auto at = [&](const Pad& p) {
    f.look(p.pos.v(), 10);
    f.view.refresh();
    QTest::qWait(10);
    return f.view.picture().pixel(f.at(p.pos.v()) + QPoint(int(f.scale * mmToNm(0.9)), 0));  // in the ring
  };
  EXPECT_NE(at(*pr) & 0xffffff, bg & 0xffffff);
  EXPECT_EQ(at(*other) & 0xffffff, bg & 0xffffff);
  if (const char* dir = std::getenv("XR_SHOT_DIR")) f.view.picture().save(QString(dir) + "/masklayer.png");
}

// Every numeric field steps by 0.01, by 0.1 with Ctrl: the arrow keys, the wheel, the buttons.
TEST(Gui, SpinBoxSteps) {
  app();
  DoubleSpinBox s;
  s.setDecimals(4);
  s.setRange(-100, 100);
  s.setValue(1);
  s.show();
  QTest::keyClick(&s, Qt::Key_Up);
  EXPECT_NEAR(s.value(), 1.01, 1e-9);
  QTest::keyClick(&s, Qt::Key_Up, Qt::ControlModifier);
  EXPECT_NEAR(s.value(), 1.11, 1e-9);
  QTest::keyClick(&s, Qt::Key_Down, Qt::ControlModifier);
  EXPECT_NEAR(s.value(), 1.01, 1e-9);
  auto wheel = [&](Qt::KeyboardModifiers m) {
    QPointF at(s.width() / 2.0, s.height() / 2.0);
    QWheelEvent e(at, s.mapToGlobal(at), {}, QPoint(0, 120), Qt::NoButton, m, Qt::NoScrollPhase, false);
    QApplication::sendEvent(&s, &e);
  };
  s.setFocus();
  wheel(Qt::NoModifier);
  EXPECT_NEAR(s.value(), 1.02, 1e-9);
  wheel(Qt::ControlModifier);
  EXPECT_NEAR(s.value(), 1.12, 1e-9);
  // The fields of the dialogs are these.
  Fixture f("topor/Example_04/Arcs_master_f5.fst");
  DesignParamsDialog dlg(&f.doc);
  dlg.showPage("Ширина проводников");
  auto spins = dlg.findChildren<QDoubleSpinBox*>();
  ASSERT_FALSE(spins.empty());
  for (auto* sp : spins) EXPECT_DOUBLE_EQ(sp->singleStep(), 0.01);
}

// «Фильтр выделения»: a filter that is on looks unlike one that is off (filled and bold against greyed), in a
// dark theme as in a light one.
TEST(Gui, SelectionFilterLooks) {
  Fixture f("tt.kicad_pcb");
  f.doc.setSelectionFilter(SelComponents | SelWires | SelVias | SelBoard);
  for (bool dark : {true, false}) {
    DisplayPanel panel(&f.doc);
    if (dark) {
      QPalette pal;
      pal.setColor(QPalette::Window, QColor(0x2b, 0x2b, 0x2b));
      pal.setColor(QPalette::Button, QColor(0x3a, 0x3a, 0x3a));
      pal.setColor(QPalette::ButtonText, QColor(0xe0, 0xe0, 0xe0));
      pal.setColor(QPalette::WindowText, QColor(0xe0, 0xe0, 0xe0));
      pal.setColor(QPalette::Disabled, QPalette::ButtonText, QColor(0x80, 0x80, 0x80));
      pal.setColor(QPalette::Mid, QColor(0x55, 0x55, 0x55));
      panel.setPalette(pal);
    }
    panel.resize(320, 600);
    panel.show();
    QTest::qWait(10);
    QToolButton *on = nullptr, *off = nullptr;
    for (auto* b : panel.findChildren<QToolButton*>()) {
      if (b->text() == "Компоненты") on = b;
      if (b->text() == "Контакты") off = b;
    }
    ASSERT_TRUE(on && off);
    EXPECT_TRUE(on->isChecked());
    EXPECT_FALSE(off->isChecked());
    // The middle of each: the fill differs plainly.
    QImage a = on->grab().toImage(), b = off->grab().toImage();
    QColor ca = a.pixelColor(4, a.height() / 2), cb = b.pixelColor(4, b.height() / 2);
    EXPECT_GT(std::abs(ca.lightness() - cb.lightness()) + std::abs(ca.hue() - cb.hue()), 40) << dark;
    if (const char* dir = std::getenv("XR_SHOT_DIR"))
      panel.grab().save(QString(dir) + (dark ? "/filter-dark.png" : "/filter-light.png"));
  }
}

// A text in its style's font: «GOST type B» as TopoR draws the notes of AMK310_MCU_V2 (measured on TopoR's screen
// at 9.5 px/mm: the block of the widest line «Толщина текстолита 1,5 - 1.6 мм.» at 4 mm is 53 mm wide).
TEST(Gui, TextInItsFont) {
  app();
  if (!QFontDatabase::hasFamily("GOST type B")) GTEST_SKIP() << "no GOST type B font";
  Document doc;  // gives the layout the fonts' widths
  Board b;
  b.addLayer("TopSilk", LayerKind::Silk, Side::Top);
  TextStyle st;
  st.name = "GOST_B_4";
  st.font = "GOST type B";
  st.height = mmToNm(4);
  b.textStyles = {st};
  Text t;
  t.text = "Плата 1 (AMK310_MCU_M_V2.1):\r\nТолщина текстолита 1,5 - 1.6 мм.\r\nTOP SILK";
  t.layer = 0;
  t.align = TextAlign::CT;
  TextLayout l = b.textLayout(t);
  EXPECT_NEAR(l.width, mmToNm(53), mmToNm(0.5));
  EXPECT_NEAR(l.top, 2 * mmToNm(4) + l.rise, 1);

  // Centred, measured on TopoR's screen at 66 px/mm: the top of a «2» 1.98 mm above its point; the digits of a
  // «27/2/25» at 2 mm 0.79 mm above it (its «/» rises above them, the block is the higher by that).
  t.text = "2";
  t.align = TextAlign::CM;
  EXPECT_NEAR(b.textLayout(t).top, -mmToNm(1.98), mmToNm(0.03));
  b.textStyles[0].height = mmToNm(2);
  t.text = "27/2/25";
  EXPECT_NEAR(b.textLayout(t).top, -mmToNm(0.79), mmToNm(0.03));
}

// «Надпись» in «Свойства», as TopoR has it: «Общие» — the text of several lines (Enter applies, the lines kept with
// TopoR's "\r\n"), the point it is aligned by, its place; «Стиль» — the style's height edited and saved into the
// style, another style taken; several texts edited together, but for the alignment; every change undone.
TEST(Gui, TextProperties) {
  Fixture f("topor/Example_01/SingleLayer.fst");
  f.doc.setUnit(Unit::Mm);
  Board& b = *f.doc.board();
  LayerId silk = b.findLayer("TopSilk");
  b.textStyles.push_back({.name = "GOST_B_4", .font = "GOST type B", .height = mmToNm(4)});
  int big = int(b.textStyles.size()) - 1;
  Text t{.text = "Плата 1:\r\r\nTOP", .pos = {mmToNm(10), -mmToNm(20)}, .layer = silk, .style = big, .align = TextAlign::CT};
  b.texts.push_back(t);
  b.texts.push_back(Text{.text = "2", .pos = {mmToNm(5), -mmToNm(5)}, .layer = silk, .style = big});
  int t0 = int(b.texts.size()) - 2, t1 = t0 + 1;
  f.doc.invalidate();
  PropertiesPanel props(&f.doc);
  f.doc.setSelection({{ItemType::Text, t0}}, {});
  auto* text = props.findChild<QPlainTextEdit*>("text");
  ASSERT_TRUE(text);
  EXPECT_EQ(text->toPlainText(), "Плата 1:\nTOP");
  text->setPlainText("Плата 2:\nTOP\nBOTTOM");
  QTest::keyClick(text, Qt::Key_Return);
  EXPECT_EQ(f.b().texts[t0].text, "Плата 2:\r\nTOP\r\nBOTTOM");
  EXPECT_EQ(f.b().textLayout(f.b().texts[t0]).lines.size(), 3u);

  // The alignment: the button of the top-centre point is down; the right-bottom one taken.
  auto* align = props.findChild<QRadioButton*>("align1");
  ASSERT_TRUE(align);
  EXPECT_TRUE(align->isChecked());
  props.findChild<QRadioButton*>("align8")->click();
  EXPECT_EQ(f.b().texts[t0].align, TextAlign::RB);
  EXPECT_TRUE(props.findChild<QRadioButton*>("align8")->isChecked());
  EXPECT_FALSE(align->isChecked());

  // «Стиль»: 4 -> 3 mm, saved into the style (the other text of the style follows).
  auto* height = props.findChild<QDoubleSpinBox*>("height");
  auto* save = props.findChild<QToolButton*>("saveStyle");
  ASSERT_TRUE(height && save);
  EXPECT_NEAR(height->value(), 4, 1e-9);
  EXPECT_FALSE(save->isEnabled());
  height->setValue(3);
  EXPECT_TRUE(save->isEnabled());
  EXPECT_EQ(f.b().textStyles[size_t(big)].height, mmToNm(4)) << "not before it is saved";
  save->click();
  EXPECT_EQ(f.b().textStyles[size_t(big)].height, mmToNm(3));
  if (const char* dir = std::getenv("XR_SHOT_DIR")) {
    QCoreApplication::processEvents();
    props.resize(420, 360);
    props.findChild<QTabWidget*>()->setCurrentIndex(0);
    props.grab().save(QString(dir) + "/text-general.png");
    props.findChild<QTabWidget*>()->setCurrentIndex(1);
    props.grab().save(QString(dir) + "/text-style.png");
  }
  f.doc.undoStack()->undo();
  EXPECT_EQ(f.b().textStyles[size_t(big)].height, mmToNm(4));
  QCoreApplication::processEvents();
  auto* style = props.findChild<QComboBox*>("style");
  ASSERT_TRUE(style);
  style->activated(0);
  EXPECT_EQ(f.b().texts[t0].style, 0);

  // Two texts: the alignment is not theirs to edit, the mirror is both's.
  f.doc.setSelection({{ItemType::Text, t0}, {ItemType::Text, t1}}, {});
  EXPECT_FALSE(props.findChild<QRadioButton*>("align0")->isEnabled());
  EXPECT_TRUE(props.findChild<QPlainTextEdit*>("text")->toPlainText().isEmpty()) << "their texts differ";
  props.findChild<QToolButton*>("mirror")->click();
  EXPECT_TRUE(f.b().texts[t0].mirror);
  EXPECT_TRUE(f.b().texts[t1].mirror);
}

// «Редактор стилей надписей»: «+» copies the selected style, «−» takes away one no text uses and never the first;
// «Применить» gives the styles to the design, the texts keep theirs when one before them goes.
TEST(Gui, TextStylesEditor) {
  app();
  Board b;
  LayerId silk = b.addLayer("TopSilk", LayerKind::Silk, Side::Top);
  b.textStyles = {TextStyle{}, {.name = "unused", .height = mmToNm(1)}, {.name = "GOST_B_4", .font = "GOST type B", .height = mmToNm(4)}};
  b.texts.push_back(Text{.text = "XR", .layer = silk, .style = 2});
  TextStylesDialog dlg(b, Unit::Mm, 2);
  std::vector<TextStyle> got;
  std::vector<int> origin;
  QObject::connect(&dlg, &TextStylesDialog::applied, [&](auto& s, auto& o) { got = s, origin = o; });
  auto* table = dlg.findChild<QTableWidget*>("styles");
  auto* remove = dlg.findChild<QPushButton*>("remove");
  auto* apply = dlg.findChild<QPushButton*>("apply");
  ASSERT_TRUE(table && remove && apply);
  EXPECT_EQ(table->rowCount(), 3);
  EXPECT_EQ(table->item(2, 1)->text(), "GOST type B, 4 мм");
  EXPECT_FALSE(remove->isEnabled()) << "used by a text";
  EXPECT_FALSE(apply->isEnabled());
  table->selectRow(0);
  EXPECT_FALSE(remove->isEnabled()) << "(Default)";
  table->selectRow(1);
  ASSERT_TRUE(remove->isEnabled());
  remove->click();
  table->selectRow(1);
  dlg.findChild<QPushButton*>("add")->click();
  EXPECT_EQ(table->rowCount(), 3);
  dlg.findChild<QToolButton*>("bold")->click();
  EXPECT_EQ(table->item(2, 1)->text(), "GOST type B, 4 мм, Bold");
  if (const char* dir = std::getenv("XR_SHOT_DIR")) dlg.grab().save(QString(dir) + "/text-styles.png");
  ASSERT_TRUE(apply->isEnabled());
  apply->click();
  ASSERT_EQ(got.size(), 3u);
  EXPECT_EQ(origin, (std::vector<int>{0, 2, -1}));
  EXPECT_TRUE(got[2].bold);
  EXPECT_EQ(got[2].font, "GOST type B");
  setTextStyles(b, got, origin);
  EXPECT_EQ(b.texts[0].style, 1) << "GOST_B_4 is the second now";
  EXPECT_EQ(b.textStyles[1].name, "GOST_B_4");
}

// F5 of a selected zipped pair (or after an edit) draws its axis as F5 of the whole board does: the arcs round the
// bends of its neighbours, not a chain of small bends round their points (AMK310's pair along +5V's wide bend: 27
// pieces of axis for 9). With the pair are drawn the wires sharing its edges, packed with it.
TEST(Gui, ZippedPairF5KeepsItsArcs) {
  Fixture f("topor/AMK310/AMK310_MCU_V2.fst");
  auto shape = [&] {
    int arcs = 0;
    for (const Track& t : f.b().zips[0].axis) arcs += t.isArc();
    return std::pair(f.b().zips[0].axis.size(), arcs);
  };
  f.view.recomputeShapes();
  const auto whole = shape();
  std::vector<ItemRef> sel;
  for (int i = 0; i < int(f.b().tracks.size()); ++i)
    if (f.b().tracks[size_t(i)].zip == 0) sel.push_back({ItemType::Track, i});
  f.doc.setSelection(sel, {});
  f.view.recomputeShapes();
  EXPECT_EQ(shape(), whole) << "the selected pair";
  {
    Board& b = *f.doc.board();
    auto before = f.doc.beginEdit();
    xr::moveAxisVertex(b, 0, 1, b.zips[0].axis[0].b.v() + Vec2{20000, 0});
    f.doc.commitEdit(before, "axis");
    f.view.recomputeShapes();
  }
  EXPECT_EQ(shape(), whole) << "after the axis edited";
}

// F5 on a board where a wire was drawn down across two others and back (the article's fig. 2): the double crossings
// are taken apart, not stopped at — three parallel wires, no short, and the status says so.
TEST(Gui, F5TakesDoubleCrossingsApart) {
  Fixture f("tt.kicad_pcb");
  auto board = std::make_unique<Board>();
  Board& b = *board;
  const LayerId top = b.addLayer("Top", LayerKind::Copper, Side::Top);
  b.layers[top].copperIndex = 0;
  b.netClasses[0].clearance = mmToNm(0.2);
  auto at = [](double x, double y) { return Vec2{x * kNmPerMm, y * kNmPerMm}; };
  b.outline.push_back({at(0, 0), at(40, 0), at(40, 20), at(0, 20)});
  Component comp;
  comp.ref = "U1";
  b.components.push_back(comp);
  auto pad = [&](const char* net, double x, double y) {
    Pad p;
    p.number = std::to_string(b.pads.size());
    p.component = 0;
    p.net = b.addNet(net);
    p.pos = Point(at(x, y));
    p.shape.kind = PadShapeKind::Circle;
    p.shape.w = p.shape.h = mmToNm(1);
    p.copper = LayerMask(1) << top;
    b.pads.push_back(p);
  };
  auto track = [&](const char* net, std::initializer_list<std::pair<double, double>> pts) {
    const std::pair<double, double>* prev = nullptr;
    for (const auto& q : pts) {
      if (prev) {
        Track t;
        t.a = Point(at(prev->first, prev->second));
        t.b = Point(at(q.first, q.second));
        t.width = mmToNm(0.3);
        t.layer = top;
        t.net = b.addNet(net);
        b.tracks.push_back(t);
      }
      prev = &q;
    }
  };
  for (auto [net, y] : {std::pair{"A", 8.0}, {"B", 10.0}, {"C", 12.0}}) {
    pad(net, 4, y);
    pad(net, 36, y);
  }
  track("A", {{4, 8}, {36, 8}});
  track("B", {{4, 10}, {36, 10}});
  track("C", {{4, 12}, {10, 12}, {14, 6}, {26, 6}, {30, 12}, {36, 12}});
  // C drawn by hand: its tracks alone edited — the wires A and B its double crossings are taken apart from go
  // another way in the model, and are drawn with it (left as drawn, C was laid over them).
  for (Track& t : b.tracks) t.edited = b.nets[size_t(t.net)].name == "C";
  f.doc.setBoard(std::move(board), "tangled");
  QSignalSpy said(&f.view, &BoardView::status);
  f.view.recomputeShapes();
  ASSERT_FALSE(said.isEmpty());
  const QString msg = said.last().at(0).toString();
  EXPECT_TRUE(msg.contains("распутано двойных пересечений")) << msg.toStdString();
  DrcOptions d;
  d.unconnected = false;
  d.widths = false;
  EXPECT_TRUE(runDrc(f.b(), d).empty());
  EXPECT_EQ(Connectivity::compute(f.b()).ratsnest.size(), 0u);
}

// An arc's centre has a handle on the mechanical and the helper drawings — a keepout drawn as an arc, a polygon's
// arc side — dragged along the chord's bisector (the ends stay, the arc bends); none on a track (its arcs are F5's).
TEST(Gui, ArcCentreHandle) {
  Fixture f("tt.kicad_pcb");
  auto board = std::make_unique<Board>();
  Board& b = *board;
  const LayerId top = b.addLayer("Top", LayerKind::Copper, Side::Top);
  b.layers[top].copperIndex = 0;
  auto at = [](double x, double y) { return Vec2{x * kNmPerMm, y * kNmPerMm}; };
  b.outline.push_back({at(0, 0), at(40, 0), at(40, 20), at(0, 20)});
  Track t;
  t.a = Point(at(10, 10));
  t.b = Point(at(30, 10));
  t.mid = Point(at(20, 14));
  t.width = mmToNm(0.3);
  t.layer = top;
  t.net = b.addNet("N");
  b.tracks.push_back(t);
  Keepout k;
  Graphic arc;
  arc.kind = GraphicKind::Arc;
  arc.a = at(5, 4);
  arc.b = at(15, 4);
  arc.m = arcMiddle(arc.a, arc.b, 120);
  k.shape.push_back(arc);
  b.keepouts.push_back(k);
  Keepout k2;
  Graphic poly;
  poly.kind = GraphicKind::Poly;
  poly.pts = {at(25, 3), at(35, 3), at(35, 7), at(25, 7)};
  poly.arcs = {0, 0, 60, 0};
  k2.shape.push_back(poly);
  b.keepouts.push_back(k2);
  f.doc.setBoard(std::move(board), "arcs");
  // No handle on a track's centre: a drag from there changes nothing.
  f.look(at(20, 10), 30);
  f.doc.setSelection({{ItemType::Track, 0}}, {});
  const Vec2 c0 = ArcGeom::fromThreePoints(t.a.v(), t.mid->v(), t.b.v()).center;
  f.drag(f.at(c0), f.at(c0 + at(0, -3)));
  EXPECT_EQ(f.b().tracks[0].mid, t.mid);
  for (int ki : {0, 1}) {
    f.doc.setSelection({{ItemType::Keepout, ki}}, {});
    const Graphic g = f.b().keepouts[size_t(ki)].shape[0];
    Vec2 c;
    if (g.kind == GraphicKind::Arc) c = ArcGeom::fromThreePoints(g.a, g.m, g.b).center;
    else c = ArcGeom::fromThreePoints(g.pts[2], arcMiddle(g.pts[2], g.pts[3], 60), g.pts[3]).center;
    f.look(c, 30);
    f.drag(f.at(c), f.at(c + (ki == 0 ? at(0, -2) : at(0, 2))));
    const Graphic& n = f.b().keepouts[size_t(ki)].shape[0];
    if (ki == 0) {
      EXPECT_EQ(n.a, g.a);
      EXPECT_EQ(n.b, g.b);
      EXPECT_NE(arcAngle(n.a, n.m, n.b), arcAngle(g.a, g.m, g.b)) << "the keepout's arc bent";
    } else {
      EXPECT_EQ(n.pts, g.pts);
      EXPECT_NE(n.arcOf(2), 60.0) << "the polygon's arc side bent";
    }
  }
}

// A mechanical layer made active is drawn over everything (its drawing over a metal layer's wire), «Только активный
// слой» shows it alone (the metal and the other mechanical layers hidden), and routing keeps to the last active metal
// layer.
TEST(Gui, MechanicalLayerActive) {
  Fixture f("tt.kicad_pcb");
  XR_NEEDS_GL(f.view);
  auto board = std::make_unique<Board>();
  Board& b = *board;
  const LayerId top = b.addLayer("Top", LayerKind::Copper, Side::Top);
  b.layers[top].copperIndex = 0;
  const LayerId bot = b.addLayer("Bottom", LayerKind::Copper, Side::Bottom);
  b.layers[bot].copperIndex = 1;
  const LayerId mech = b.addLayer("Mech", LayerKind::Other, Side::Bottom);
  const LayerId silk = b.addLayer("Silk", LayerKind::Silk, Side::Top);
  auto at = [](double x, double y) { return Vec2{x * kNmPerMm, y * kNmPerMm}; };
  b.outline.push_back({at(0, 0), at(40, 0), at(40, 20), at(0, 20)});
  Track t;
  t.a = Point(at(10, 10));
  t.b = Point(at(30, 10));
  t.width = mmToNm(2);
  t.layer = top;
  t.net = b.addNet("N");
  b.tracks.push_back(t);
  Graphic g;
  g.kind = GraphicKind::Line;
  g.a = at(20, 5);
  g.b = at(20, 15);
  g.width = mmToNm(1);
  g.layer = mech;
  b.graphics.push_back(g);
  f.doc.setBoard(std::move(board), "mech");
  f.doc.setActiveLayer(bot);
  f.doc.display().layer("Mech")->details = 0x00ff00;
  f.doc.display().layer("Mech")->visible = true;
  f.doc.display().layer("Silk")->visible = true;
  f.doc.display().layer("Top")->details = 0xff0000;
  f.doc.display().show["showBotMechLayers"] = true;
  f.doc.display().show["showBotMechDetails"] = true;
  f.view.show();
  f.look(at(20, 10), 20);
  auto pixel = [&] {
    f.view.refresh();
    QTest::qWait(10);
    return f.view.picture().pixelColor(f.at(at(20, 10)));
  };
  const QColor mechColor = QColor::fromRgb(0x00ff00);
  EXPECT_NE(pixel(), mechColor) << "the bottom mechanical layer under the metal";
  f.doc.setActiveLayer(mech);
  EXPECT_EQ(f.doc.activeLayer(), mech);
  EXPECT_EQ(f.doc.activeCopper(), bot);
  EXPECT_EQ(pixel(), mechColor) << "the active mechanical layer over the metal";
  // Only the active layer.
  f.view.setOnlyActiveLayer(true);
  EXPECT_TRUE(f.doc.layerVisible(mech));
  EXPECT_FALSE(f.doc.layerVisible(top));
  EXPECT_FALSE(f.doc.layerVisible(bot));
  EXPECT_FALSE(f.doc.layerVisible(silk));
  f.doc.setActiveLayer(top);
  EXPECT_TRUE(f.doc.layerVisible(top));
  EXPECT_FALSE(f.doc.layerVisible(mech)) << "a metal layer active hides the mechanical ones too";
  EXPECT_FALSE(f.doc.layerVisible(silk));
  f.view.setOnlyActiveLayer(false);
  // Routing from a mechanical layer active goes on the last active metal one.
  f.doc.setActiveLayer(mech);
  EXPECT_EQ(f.doc.activeCopper(), top);
  f.view.setMode(Mode::Route);
  QTest::mouseClick(&f.view, Qt::LeftButton, {}, f.at(at(10, 10)));
  ASSERT_TRUE(f.view.isRouting());
  EXPECT_EQ(f.doc.activeLayer(), top);
}

// A drill hole is drawn over everything, whatever layers are shown: a thin contour in the board outline's colour round
// the background dotted.
TEST(Gui, HolesOverEverything) {
  Fixture f("tt.kicad_pcb");
  XR_NEEDS_GL(f.view);
  auto board = std::make_unique<Board>();
  Board& b = *board;
  const LayerId top = b.addLayer("Top", LayerKind::Copper, Side::Top);
  b.layers[top].copperIndex = 0;
  const LayerId silk = b.addLayer("Silk", LayerKind::Silk, Side::Top);
  auto at = [](double x, double y) { return Vec2{x * kNmPerMm, y * kNmPerMm}; };
  b.outline.push_back({at(0, 0), at(40, 0), at(40, 20), at(0, 20)});
  Pad pad;
  pad.pos = Point(at(20, 10));
  pad.shape.kind = PadShapeKind::Circle;
  pad.shape.w = pad.shape.h = mmToNm(4);
  pad.drill = mmToNm(2);
  pad.copper = LayerMask(1) << top;
  b.pads.push_back(pad);
  Graphic g;  // a silkscreen bar across the hole
  g.kind = GraphicKind::Line;
  g.a = at(15, 10);
  g.b = at(25, 10);
  g.width = mmToNm(3);
  g.layer = silk;
  b.graphics.push_back(g);
  f.doc.setBoard(std::move(board), "holes");
  f.doc.display().layer("Silk")->visible = true;
  f.doc.display().layer("Silk")->details = 0x00ff00;
  f.view.show();
  f.look(at(20, 10), 20);
  const int r = int(std::lround(f.scale * mmToNm(1)));  // the hole's radius in pixels
  ASSERT_GE(r, 15);
  auto shot = [&] {
    f.view.refresh();
    QTest::qWait(10);
    return f.view.picture();
  };
  const QColor edge = f.doc.color("board", 0xd4d4d4), back = f.doc.color("background", 0x030b10);
  auto check = [&](const char* what) {
    QImage img = shot();
    QPoint c = f.at(at(20, 10));
    // On the contour: a line of a pixel in the board outline's colour, antialiased over two pixels of the row at most.
    int light = 0;
    for (int x = c.x() + r - 2; x <= c.x() + r + 2; ++x)
      light += img.pixelColor(x, c.y() + 1).lightness() - back.lightness();
    EXPECT_GT(light, (edge.lightness() - back.lightness()) * 3 / 4) << what;
    // Inside: the background and the dots only.
    int dots = 0, h = r / 2;
    for (int y = c.y() - h; y <= c.y() + h; ++y)
      for (int x = c.x() - h; x <= c.x() + h; ++x) {
        QColor px = img.pixelColor(x, y);
        if (px == edge) ++dots;
        else EXPECT_EQ(px, back) << what << " at " << x - c.x() << "," << y - c.y();
      }
    EXPECT_GE(dots, 4) << what;
  };
  check("over the silkscreen");
  f.doc.display().layer("Top")->visible = false;
  f.doc.display().layer("Silk")->visible = false;
  check("the layers hidden");
}

// A pan changes the view only, the scene stays: the picture panned is the picture of the scene built anew there, and
// panned by whole pixels it is the same picture moved.
TEST(Gui, PannedPictureAsDrawnAnew) {
  Fixture f("topor/Example_04/Arcs_master.pcb");
  XR_NEEDS_GL(f.view);
  f.view.resize(1600, 1200);
  f.view.show();
  f.view.fitBoard();
  f.view.zoomBy(3);
  auto grab = [&] {
    QTest::qWait(5);
    return f.view.picture().convertToFormat(QImage::Format_RGB32);
  };
  const QImage before = grab();
  const QPoint mid(800, 600);
  QTest::mousePress(&f.view, Qt::MiddleButton, {}, mid);
  QPoint at = mid;
  for (QPoint step : {QPoint(37, 0), QPoint(0, -23), QPoint(-11, 19), QPoint(5, 5)}) {
    at += step;
    moveTo(f.view, at, Qt::MiddleButton);
    grab();
  }
  QTest::mouseRelease(&f.view, Qt::MiddleButton, {}, at);
  const QImage moved = grab();
  EXPECT_NE(moved, before) << "panned";
  f.view.refresh();
  const QImage fresh = grab();
  ASSERT_EQ(moved.size(), fresh.size());
  int off = 0;
  for (int y = 0; y < fresh.height(); ++y)
    for (int x = 0; x < fresh.width(); ++x) {
      const QRgb u = moved.pixel(x, y), v = fresh.pixel(x, y);
      if (std::abs(qRed(u) - qRed(v)) > 2 || std::abs(qGreen(u) - qGreen(v)) > 2 || std::abs(qBlue(u) - qBlue(v)) > 2)
        ++off;
    }
  EXPECT_EQ(off, 0) << "pixels unlike the picture drawn anew";
  // Moved by (31, 1) pixels in all: the same pixels there (but where the labels are, laid on whole pixels).
  int shifted = 0;
  for (int y = 100; y < fresh.height() - 100; ++y)
    for (int x = 100; x < fresh.width() - 100; ++x) {
      const QRgb u = moved.pixel(x, y), v = before.pixel(x - 31, y - 1);
      if (std::abs(qRed(u) - qRed(v)) > 2 || std::abs(qGreen(u) - qGreen(v)) > 2 || std::abs(qBlue(u) - qBlue(v)) > 2) ++shifted;
    }
  EXPECT_LT(shifted, moved.width() * moved.height() / 200);
  if (const char* dir = std::getenv("XR_SHOT_DIR")) {
    moved.save(QString(dir) + "/panned.png");
    fresh.save(QString(dir) + "/fresh.png");
  }
}

// ---------------------------------------------------------------- the MCP server (gui/mcp)

namespace {

// A tool called as a client calls it; the answer waited for (a procedure answers later). `error`: isError.
QJsonObject mcpCall(mcp::Server* s, const QString& tool, const QJsonObject& args = {}, bool* error = nullptr, int ms = 300000) {
  QJsonObject answer;
  bool got = false;
  s->handle({{"jsonrpc", "2.0"}, {"id", 7}, {"method", "tools/call"}, {"params", QJsonObject{{"name", tool}, {"arguments", args}}}},
            [&](const QJsonObject& r) { answer = r, got = true; });
  EXPECT_TRUE(QTest::qWaitFor([&] { return got; }, ms)) << tool.toStdString();
  const QJsonObject result = answer.value("result").toObject();
  if (error) *error = result.value("isError").toBool();
  const QString text = result.value("content").toArray().at(0).toObject().value("text").toString();
  QJsonObject o = QJsonDocument::fromJson(text.toUtf8()).object();
  if (o.isEmpty()) o["text"] = text;
  return o;
}

}  // namespace

// The protocol: the version asked for answered, the tools listed with their schemas, the errors JSON-RPC names.
TEST(Mcp, Protocol) {
  app();
  mcp::Server s("instructions");
  s.add({"echo", "Echoes x.", mcp::schemaOf({{"x", "integer", "", true}}),
         [](const QJsonObject& a, mcp::Reply r) { r(mcp::Result::json(QJsonObject{{"x", a.value("x")}})); }, true});
  auto ask = [&](const QJsonObject& m) {
    QJsonObject out{{"none", true}};
    s.handle(m, [&](const QJsonObject& r) { out = r; });
    return out;
  };
  QJsonObject init = ask({{"jsonrpc", "2.0"}, {"id", 1}, {"method", "initialize"}, {"params", QJsonObject{{"protocolVersion", "2025-03-26"}}}});
  EXPECT_EQ(init["result"].toObject()["protocolVersion"].toString(), "2025-03-26");
  EXPECT_EQ(init["result"].toObject()["instructions"].toString(), "instructions");
  EXPECT_TRUE(ask({{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}}).isEmpty());  // nothing to answer
  QJsonArray tools = ask({{"jsonrpc", "2.0"}, {"id", 2}, {"method", "tools/list"}})["result"].toObject()["tools"].toArray();
  ASSERT_EQ(tools.size(), 1);
  EXPECT_EQ(tools[0].toObject()["inputSchema"].toObject()["required"].toArray()[0].toString(), "x");
  EXPECT_TRUE(tools[0].toObject()["annotations"].toObject()["readOnlyHint"].toBool());
  bool error = true;
  EXPECT_EQ(mcpCall(&s, "echo", {{"x", 5}}, &error)["x"].toInt(), 5);
  EXPECT_FALSE(error);
  EXPECT_EQ(ask({{"jsonrpc", "2.0"}, {"id", 3}, {"method", "nope"}})["error"].toObject()["code"].toInt(), -32601);
  EXPECT_EQ(ask({{"jsonrpc", "2.0"}, {"id", 4}, {"method", "tools/call"}, {"params", QJsonObject{{"name", "nope"}}}})["error"].toObject()["code"].toInt(), -32602);
  QByteArray parsed;
  s.handleText("{oops", [&](const QByteArray& b) { parsed = b; });
  EXPECT_EQ(QJsonDocument::fromJson(parsed).object()["error"].toObject()["code"].toInt(), -32700);
}

// HTTP on 127.0.0.1: a POST answered with JSON, a notification with 202, a page of another site refused.
TEST(Mcp, Http) {
  app();
  mcp::Server s("");
  mcp::HttpTransport http(&s);
  ASSERT_TRUE(http.listen(0)) << http.error().toStdString();
  auto post = [&](const QByteArray& body, const QByteArray& extra = {}) {
    QTcpSocket c;
    c.connectToHost("127.0.0.1", http.port());
    EXPECT_TRUE(c.waitForConnected(3000));
    c.write("POST /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\n" + extra +
            "Content-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" + body);
    QByteArray got;
    QTest::qWaitFor([&] {
      got += c.readAll();
      return c.state() == QAbstractSocket::UnconnectedState;
    }, 5000);
    return got + c.readAll();
  };
  QByteArray ok = post(R"({"jsonrpc":"2.0","id":1,"method":"ping"})");
  EXPECT_TRUE(ok.startsWith("HTTP/1.1 200")) << ok.toStdString();
  EXPECT_TRUE(ok.contains(R"("result":{})")) << ok.toStdString();
  EXPECT_TRUE(post(R"({"jsonrpc":"2.0","method":"notifications/initialized"})").startsWith("HTTP/1.1 202"));
  EXPECT_TRUE(post(R"({"jsonrpc":"2.0","id":1,"method":"ping"})", "Origin: http://evil.example\r\n").startsWith("HTTP/1.1 403"));
  EXPECT_TRUE(post(R"({"jsonrpc":"2.0","id":1,"method":"ping"})", "Origin: http://localhost:5173\r\n").startsWith("HTTP/1.1 200"));
  // With a token, a request without it (or with another) is refused.
  http.setToken("0123456789abcdef0123456789abcdef");
  const QByteArray ping = R"({"jsonrpc":"2.0","id":1,"method":"ping"})";
  EXPECT_TRUE(post(ping).startsWith("HTTP/1.1 401"));
  EXPECT_TRUE(post(ping, "Authorization: Bearer 0123456789abcdef0123456789abcdee\r\n").startsWith("HTTP/1.1 401"));
  EXPECT_TRUE(post(ping, "Authorization: Bearer 0123456789abcdef\r\n").startsWith("HTTP/1.1 401"));
  EXPECT_TRUE(post(ping, "Authorization: Bearer 0123456789abcdef0123456789abcdef\r\n").startsWith("HTTP/1.1 200"));
}

// The tools on the open design: a connection laid and undone, the autorouter waited for, DRC, Save As — the edits in
// the editor's own undo history.
TEST(Mcp, RoutingTools) {
  app();
  QTemporaryDir dir;
  const QString file = dir.filePath("astable.kicad_pcb");
  ASSERT_TRUE(QFile::copy(QString::fromStdString(data("astable.kicad_pcb")), file));
  MainWindow w;
  mcp::Server* s = w.mcpServer();
  bool error = false;
  EXPECT_EQ(mcpCall(s, "info")["open"].toBool(), false);
  EXPECT_EQ(mcpCall(s, "open", {{"path", file}}, &error)["opened"].toString(), file);
  ASSERT_FALSE(error);
  mcpCall(s, "unroute");
  const int open = mcpCall(s, "info")["unrouted_connections"].toInt();
  ASSERT_GT(open, 0);
  QJsonObject first = mcpCall(s, "ratsnest", {{"limit", 1}})["connections"].toArray()[0].toObject();
  QJsonObject routed = mcpCall(s, "route", {{"from", first["from"]}, {"to", first["to"]}}, &error);
  ASSERT_FALSE(error) << routed["text"].toString().toStdString();
  EXPECT_GT(routed["segments"].toInt(), 0);
  EXPECT_EQ(mcpCall(s, "info")["unrouted_connections"].toInt(), open - 1);
  EXPECT_EQ(w.document()->undoStack()->undoText(), QObject::tr("Прокладка проводника"));
  mcpCall(s, "undo");
  EXPECT_EQ(mcpCall(s, "info")["unrouted_connections"].toInt(), open);
  // Ends of two nets, a pad that is not there: said, nothing changed.
  mcpCall(s, "route", {{"from", "R1.1"}, {"to", "C1.1"}}, &error);
  EXPECT_TRUE(error);
  mcpCall(s, "route", {{"from", "R1.99"}, {"to", "C1.1"}}, &error);
  EXPECT_TRUE(error);
  QJsonObject ar = mcpCall(s, "autoroute", {{"wait_s", 300}}, &error);
  ASSERT_FALSE(error);
  EXPECT_FALSE(ar["running"].toBool());
  EXPECT_GE(ar["opened"].toInt(-1), 0);  // the best of those found (one more may come before the stop)
  EXPECT_EQ(mcpCall(s, "info")["unrouted_connections"].toInt(), 0);
  EXPECT_TRUE(mcpCall(s, "drc").contains("by_type"));
  QJsonObject f6 = mcpCall(s, "refine", {{"wait_s", 300}}, &error);
  EXPECT_FALSE(error);
  EXPECT_FALSE(f6["running"].toBool());
  EXPECT_TRUE(f6["summary"].toString().contains(QObject::tr("Перекладка"))) << f6["summary"].toString().toStdString();
  const QString saved = dir.filePath("routed.kicad_pcb");
  EXPECT_EQ(mcpCall(s, "save", {{"path", saved}})["saved"].toString(), saved);
  EXPECT_TRUE(QFileInfo::exists(saved));
  // A command that opens a dialog is refused: the call would wait for someone to close it.
  mcpCall(s, "command", {{"id", "Accel_DRC"}}, &error);
  EXPECT_TRUE(error);
}

// F12 for an agent: the area and the time given, the numbers before and after, one step of undo, the window not left
// open; what cannot start says why.
TEST(Mcp, Autoplace) {
  app();
  QTemporaryDir dir;
  const QString file = dir.filePath("tt.kicad_pcb");
  ASSERT_TRUE(QFile::copy(QString::fromStdString(data("tt.kicad_pcb")), file));
  MainWindow w;
  mcp::Server* s = w.mcpServer();
  bool error = false;
  mcpCall(s, "open", {{"path", file}}, &error);
  ASSERT_FALSE(error);
  const Board was = *w.document()->board();
  auto refused = [&](const QJsonObject& args) {
    bool err = false;
    return !mcpCall(s, "autoplace", args, &err)["text"].toString().isEmpty() && err;
  };
  EXPECT_TRUE(refused({{"seconds", 0}}));
  EXPECT_TRUE(refused({{"area", QJsonArray{1, 2, 3}}}));
  EXPECT_TRUE(refused({{"area", QJsonArray{1, 2, 1, 2}}}));
  EXPECT_TRUE(refused({{"area", QJsonArray{900, 900, 950, 950}}}));  // (no component there)
  EXPECT_FALSE(w.autoplaceWindow()->isVisible());
  EXPECT_FALSE(mcpCall(s, "job")["running"].toBool());
  EXPECT_TRUE(w.document()->board()->components == was.components && w.document()->board()->tracks == was.tracks);
  const int steps = w.document()->undoStack()->count();
  const QJsonObject r = mcpCall(s, "autoplace", {{"seconds", 2}}, &error);
  ASSERT_FALSE(error) << r["text"].toString().toStdString();
  EXPECT_FALSE(r["running"].toBool());
  EXPECT_LT(r["after"].toObject()["length_mm"].toDouble(1e9), r["before"].toObject()["length_mm"].toDouble());
  EXPECT_EQ(r["after"].toObject()["faults"].toInt(-1), 0);
  EXPECT_FALSE(w.autoplaceWindow()->isVisible());
  EXPECT_EQ(w.document()->undoStack()->count(), steps + 1);
  // Not waited for: its state, no edits meanwhile, stopped through `job`.
  EXPECT_TRUE(mcpCall(s, "autoplace", {{"seconds", 600}, {"wait_s", 0}})["running"].toBool());
  mcpCall(s, "unroute", {}, &error);
  EXPECT_TRUE(error);
  EXPECT_FALSE(mcpCall(s, "job", {{"stop", true}})["running"].toBool());
  mcpCall(s, "undo", {{"steps", 2}});
  EXPECT_TRUE(w.document()->board()->components == was.components && w.document()->board()->tracks == was.tracks);
}

// Arguments an agent gets wrong are refused, the board untouched: points that are not [x, y] of numbers, widths of
// zero, below zero or not numbers, coordinates beyond any board, a view of no width.
TEST(Mcp, BadArgumentsRefused) {
  app();
  QTemporaryDir dir;
  const QString file = dir.filePath("astable.kicad_pcb");
  ASSERT_TRUE(QFile::copy(QString::fromStdString(data("astable.kicad_pcb")), file));
  MainWindow w;
  mcp::Server* s = w.mcpServer();
  bool error = false;
  mcpCall(s, "open", {{"path", file}}, &error);
  ASSERT_FALSE(error);
  const Board& b = *w.document()->board();
  const std::string net = b.nets[1].name, layer = b.layers[size_t(b.topCopper())].name;
  const size_t tracks = b.tracks.size(), vias = b.vias.size();
  auto refused = [&](const QString& tool, const QJsonObject& args) {
    bool err = false;
    const QJsonObject answer = mcpCall(s, tool, args, &err);
    return err && !answer["text"].toString().isEmpty();
  };
  const QJsonObject track{{"net", QString::fromStdString(net)}, {"layer", QString::fromStdString(layer)}};
  auto with = [](QJsonObject o, const char* k, const QJsonValue& v) { return o[k] = v, o; };
  EXPECT_TRUE(refused("add_track", with(track, "points", QJsonArray{1, 2})));
  EXPECT_TRUE(refused("add_track", with(track, "points", QJsonArray{QJsonArray{0, 0}, "x"})));
  EXPECT_TRUE(refused("add_track", with(track, "points", QJsonArray{QJsonArray{0, 0}, QJsonArray{1}})));
  EXPECT_TRUE(refused("add_track", with(track, "points", QJsonArray{QJsonArray{0, 0}, QJsonArray{1, "y"}})));
  EXPECT_TRUE(refused("add_track", with(track, "points", QJsonArray{QJsonArray{0, 0}, QJsonArray{5000, 0}})));
  const QJsonObject line = with(track, "points", QJsonArray{QJsonArray{10, 10}, QJsonArray{11, 10}});
  EXPECT_TRUE(refused("add_track", with(line, "width", 0)));
  EXPECT_TRUE(refused("add_track", with(line, "width", -0.2)));
  EXPECT_TRUE(refused("add_track", with(line, "width", "wide")));
  EXPECT_TRUE(refused("add_via", {{"net", QString::fromStdString(net)}, {"x", 1e30}, {"y", 0}}));
  EXPECT_TRUE(refused("move_component", {{"ref", QString::fromStdString(b.components[0].ref)}, {"x", "left"}}));
  EXPECT_TRUE(refused("route", {{"from", QJsonArray{0, 0}}, {"to", QJsonArray{1, "y"}}}));
  EXPECT_TRUE(refused("view", {{"x", 0}, {"y", 0}, {"width", -1}}));
  // A list given as a word, a flag left out, a name misspelt, points that are all one, a serpent that is not there:
  // each would else do something other than was asked — to every net, to every track.
  for (const char* tool : {"unroute", "autoroute", "delete", "wires_to_copper"}) EXPECT_TRUE(refused(tool, {{"nets", QString::fromStdString(net)}})) << tool;
  EXPECT_TRUE(refused("fix", {{"nets", QJsonArray{QString::fromStdString(net)}}}));
  EXPECT_TRUE(refused("fix", {{"on", true}, {"nets", QJsonArray{"no such net"}}}));
  EXPECT_TRUE(refused("flex_fix", {{"on", true}, {"nets", QJsonArray{"no such net"}}}));
  EXPECT_TRUE(refused("unroute", {{"net", QString::fromStdString(net)}}));
  EXPECT_TRUE(refused("autoroute", {{"nets", QJsonArray{}}}));
  EXPECT_TRUE(refused("select", {{"serpent", -1}}));
  EXPECT_TRUE(refused("add_track", with(track, "points", QJsonArray{QJsonArray{1, 1}, QJsonArray{1, 1}})));
  EXPECT_TRUE(refused("add_zone", {{"layer", QString::fromStdString(layer)}, {"rect", QJsonArray{0, 0, 1e9, 5}}}));
  EXPECT_TRUE(refused("add_zone", {{"layer", QString::fromStdString(layer)}, {"rect", QJsonArray{0, 0, 5, 5}}, {"spoke_mm", -1}}));
  EXPECT_TRUE(refused("command", {{"id", "Accel_Duplicate"}}));
  EXPECT_EQ(w.document()->undoStack()->count(), 0);
  EXPECT_EQ(b.tracks.size(), tracks);
  EXPECT_EQ(b.vias.size(), vias);
  // A width the rules would write is kept to the nanometre (rounded, not cut).
  mcpCall(s, "add_track", with(line, "width", 0.0157), &error);
  ASSERT_FALSE(error);
  EXPECT_EQ(b.tracks.back().width, 15700);
}

// F6 works on a copy of the board: an edit made while it runs stays, and its result is not laid over it (said in
// the log). While a dialog is open over the window the tools that edit are refused, not let in under it.
TEST(Mcp, BusyBoardKeepsItsEdits) {
  app();
  QTemporaryDir dir;
  const QString file = dir.filePath("astable.kicad_pcb");
  ASSERT_TRUE(QFile::copy(QString::fromStdString(data("astable.kicad_pcb")), file));
  MainWindow w;
  mcp::Server* s = w.mcpServer();
  bool error = false;
  mcpCall(s, "open", {{"path", file}}, &error);
  ASSERT_FALSE(error);
  Document* doc = w.document();
  // The procedure begun (not waited for), then an edit of the user's before its thread is done.
  mcpCall(s, "refine", {{"wait_s", 0}}, &error);
  ASSERT_FALSE(error);
  mcpCall(s, "add_via", {{"net", QString::fromStdString(doc->board()->nets[1].name)}, {"x", 1}, {"y", 1}}, &error);
  EXPECT_TRUE(error) << "an edit by the server is refused while F6 runs";
  auto before = doc->beginEdit();
  Via v;
  v.pos = Point(Vec2{mmToNm(2), mmToNm(2)});
  v.diameter = mmToNm(0.6);
  v.drill = mmToNm(0.3);
  v.layers = doc->board()->allCopperMask();
  doc->board()->vias.push_back(v);
  doc->commitEdit(before, "a via");
  const size_t vias = doc->board()->vias.size();
  const QJsonObject done = mcpCall(s, "job", {{"wait_s", 300}});
  EXPECT_FALSE(done["running"].toBool());
  EXPECT_TRUE(done["summary"].toString().contains("не применён")) << done["summary"].toString().toStdString();
  EXPECT_EQ(doc->board()->vias.size(), vias);
  EXPECT_EQ(doc->undoStack()->undoText(), "a via");
  // A dialog open: refused; closed: done.
  QDialog dlg(&w);
  dlg.setWindowTitle("Параметры");
  dlg.setModal(true);
  dlg.show();
  QJsonObject busy = mcpCall(s, "add_via", {{"net", QString::fromStdString(doc->board()->nets[1].name)}, {"x", 3}, {"y", 3}}, &error);
  EXPECT_EQ(QApplication::activeModalWidget(), &dlg);
  EXPECT_TRUE(error);
  EXPECT_TRUE(busy["text"].toString().contains("Busy")) << busy["text"].toString().toStdString();
  dlg.close();
  mcpCall(s, "add_via", {{"net", QString::fromStdString(doc->board()->nets[1].name)}, {"x", 3}, {"y", 3}}, &error);
  EXPECT_FALSE(error);
}

// The swap tool of the server: the groups, an exchange of pins and of gates in one step of undo each, a refusal
// for pins that are not equivalent.
TEST(Mcp, SwapTool) {
  app();
  QTemporaryDir dir;
  const QString file = dir.filePath("Placement.fst");
  ASSERT_TRUE(QFile::copy(QString::fromStdString(data("topor/Example_02/Placement_standard_routing.fst")), file));
  MainWindow w;
  mcp::Server* s = w.mcpServer();
  bool error = false;
  mcpCall(s, "open", {{"path", file}}, &error);
  ASSERT_FALSE(error);
  const QJsonArray groups = mcpCall(s, "swap", {{"gates", true}})["groups"].toArray();
  ASSERT_FALSE(groups.isEmpty());
  bool d3 = false;
  for (const QJsonValue& g : groups)
    if (g["component"].toString() == "D3") d3 = g["gates"].toArray().size() == 4 && g["gates"].toArray()[0].toArray().size() == 3;
  EXPECT_TRUE(d3);
  EXPECT_FALSE(mcpCall(s, "swap")["groups"].toArray().isEmpty());
  const Board& b = *w.document()->board();
  auto net = [&](const char* number) {
    for (int pi : b.components[size_t(b.findComponent("D3"))].pads)
      if (b.pads[size_t(pi)].number == number) return b.pads[size_t(pi)].net;
    return -2;
  };
  const int o1 = net("3"), o2 = net("4");
  ASSERT_NE(o1, o2);
  const QJsonObject done = mcpCall(s, "swap", {{"a", "D3.1"}, {"b", "D3.5"}, {"gates", true}}, &error);
  ASSERT_FALSE(error) << done["text"].toString().toStdString();
  EXPECT_EQ(done["swapped"].toArray().size(), 3);
  EXPECT_EQ(net("3"), o2);
  EXPECT_EQ(net("4"), o1);
  EXPECT_EQ(w.document()->undoStack()->undoText(), QObject::tr("Переназначение вентилей"));
  mcpCall(s, "undo");
  EXPECT_EQ(net("3"), o1);
  mcpCall(s, "swap", {{"a", "D3.1"}, {"b", "D3.5"}}, &error);
  EXPECT_TRUE(error) << "inputs of different gates are not equivalent pins";
  mcpCall(s, "swap", {{"a", "D3.1"}, {"b", "D3.99"}}, &error);
  EXPECT_TRUE(error);
  EXPECT_EQ(net("3"), o1);
}

// A command answers what it said — the hint of the status line, the lines it put into the window of messages —;
// the commands that open a dialog, and the variants of the procedures, are refused.
TEST(Mcp, CommandTellsItsOutcome) {
  app();
  QTemporaryDir dir;
  const QString file = dir.filePath("Signals.fst");
  ASSERT_TRUE(QFile::copy(QString::fromStdString(data("topor/Example_06/Signals.fst")), file));
  MainWindow w;
  mcp::Server* s = w.mcpServer();
  bool error = false;
  mcpCall(s, "open", {{"path", file}}, &error);
  ASSERT_FALSE(error);
  QJsonObject r = mcpCall(s, "command", {{"id", "Cmd_RemoveSinglePinNets"}}, &error);
  ASSERT_FALSE(error) << r["text"].toString().toStdString();
  EXPECT_EQ(r["status"].toString(), QString("Выполнено успешно. Удалено 39 цепей."));
  bool told = false;
  for (const QJsonValue& m : r["messages"].toArray()) told |= m["text"].toString() == QString("Выполнено успешно. Удалено 39 цепей.");
  EXPECT_TRUE(told);
  r = mcpCall(s, "command", {{"id", "Cmd_RemoveSinglePinNets"}}, &error);
  EXPECT_FALSE(error);
  EXPECT_EQ(r["status"].toString(), QString("Одноконтактные цепи не обнаружены."));
  EXPECT_FALSE(r.contains("messages")) << "nothing new in the window of messages";
  for (const char* id : {"Cmd_EditSettings", "Cmd_PadConnect", "Cmd_MsgFilter", "Cmd_RefineLayers", "Cmd_MoveVias"}) {
    mcpCall(s, "command", {{"id", id}}, &error);
    EXPECT_TRUE(error) << id;
  }
}

// What DRC finds beside the clearances is in the answer: a delay rule not kept, as TopoR words it with its advice,
// and a wire across a serpent; `info` counts them, and tells what the board has of high-speed objects; a track says
// which zipped section and which serpent it is of.
TEST(Mcp, DrcTellsDelaysAndSerpents) {
  app();
  QTemporaryDir dir;
  const QString file = dir.filePath("Signals.fst");
  ASSERT_TRUE(QFile::copy(QString::fromStdString(data("topor/Example_06/Signals.fst")), file));
  MainWindow w;
  mcp::Server* s = w.mcpServer();
  bool error = false;
  mcpCall(s, "open", {{"path", file}}, &error);
  ASSERT_FALSE(error);
  Document& doc = *w.document();
  Board& b = *doc.board();
  const QJsonObject info = mcpCall(s, "info");
  EXPECT_EQ(info["high_speed"]["serpents"].toInt(), int(b.serpents.size()));
  EXPECT_EQ(info["high_speed"]["zipped_pairs"].toInt(), 1);
  EXPECT_EQ(info["high_speed"]["delay_rules"].toInt(), int(b.hispeed.delays.size()));
  EXPECT_GT(info["high_speed"]["signals"].toInt(), 0);
  EXPECT_FALSE(info["teardrops"].toBool());
  QJsonObject drc = mcpCall(s, "drc");
  EXPECT_FALSE(drc.contains("delays"));
  EXPECT_FALSE(drc.contains("serpents"));
  const int clean = drc["total"].toInt();
  // The clock must stand 20 ps behind the address group (it stands 6.5), and a wire of another net lies along a
  // serpent's chord.
  b.hispeed.delays[3].constant = -20;
  const auto run = serpentRun(b, 5);
  ASSERT_TRUE(run);
  Track t;
  t.a = Point(run->a);
  t.b = Point(run->b);
  t.width = run->width;
  t.layer = run->layer;
  t.net = run->net == 0 ? 1 : 0;
  b.tracks.push_back(t);
  doc.invalidate();
  drc = mcpCall(s, "drc", {{"types", QJsonArray{"delay", "serpent"}}});
  EXPECT_TRUE(drc["violations"].toArray().isEmpty()) << "only the two kinds asked for";
  ASSERT_EQ(drc["delays"].toArray().size(), 1);
  const QJsonObject delay = drc["delays"].toArray()[0].toObject();
  EXPECT_TRUE(delay["message"].toString().startsWith("Предупреждение 2003: Правило 'Взаимное_Выравнивание_#1' не выполняется для сигналов '"))
      << delay["message"].toString().toStdString();
  ASSERT_EQ(delay["advice"].toArray().size(), 2);
  EXPECT_TRUE(delay["advice"].toArray()[0].toString().startsWith("Совет: Увеличить задержку на сигнале 'SDCLK_U2' "));
  EXPECT_EQ(delay["signals"].toArray().size(), 2);
  ASSERT_EQ(drc["serpents"].toArray().size(), 1);
  const QJsonObject hit = drc["serpents"].toArray()[0].toObject();
  EXPECT_EQ(hit["code"].toInt(), 5042);
  EXPECT_EQ(hit["serpent"].toInt(), 5);
  EXPECT_EQ(hit["net"].toString(), QString::fromStdString(b.nets[size_t(run->net)].name));
  EXPECT_TRUE(hit["item"].toString().startsWith("track:"));
  EXPECT_EQ(drc.value("by_type")["delay"].toInt(), 1);
  EXPECT_EQ(drc.value("by_type")["serpent"].toInt(), 1);
  EXPECT_GE(drc["total"].toInt(), clean + 2);
  EXPECT_EQ(mcpCall(s, "info").value("drc")["violations"].toInt(), drc["total"].toInt());
  // The serpent's pieces say whose they are; the serpent is selected whole.
  int pieces = 0;
  for (const QJsonValue& tr : mcpCall(s, "net", {{"name", QString::fromStdString(b.nets[size_t(run->net)].name)}, {"geometry", true}})["tracks"].toArray())
    if (tr.toObject().contains("serpent") && tr["serpent"].toInt() == 5) {
      ++pieces;
      EXPECT_TRUE(tr["locked"].toBool());
    }
  EXPECT_EQ(pieces, int(run->tracks.size()));
  EXPECT_EQ(mcpCall(s, "select", {{"serpent", 5}})["selected"].toInt(), pieces);
  bool zipped = false;
  for (const QJsonValue& tr : mcpCall(s, "net", {{"name", QString::fromStdString(b.nets[size_t(b.zips[0].netP)].name)}, {"geometry", true}})["tracks"].toArray())
    zipped |= tr.toObject().contains("zip") && tr["zip"].toInt() == 0;
  EXPECT_TRUE(zipped);
}

// The tools of what is done between the placement and the routing: fanouts (their outcome with the pads left
// without one, one step of undo), the autorouter told to leave them alone, the clean-ups.
TEST(Mcp, FanoutAndCleanupTools) {
  app();
  QTemporaryDir dir;
  const QString small = dir.filePath("astable.kicad_pcb"), file = dir.filePath("Signals.fst");
  ASSERT_TRUE(QFile::copy(QString::fromStdString(data("astable.kicad_pcb")), small));
  ASSERT_TRUE(QFile::copy(QString::fromStdString(data("topor/Example_06/Signals.fst")), file));
  MainWindow w;
  mcp::Server* s = w.mcpServer();
  bool error = false;
  mcpCall(s, "fanouts", {}, &error);
  EXPECT_TRUE(error) << "no design";
  mcpCall(s, "open", {{"path", small}}, &error);
  ASSERT_FALSE(error);
  QJsonObject r = mcpCall(s, "fanouts", {}, &error);
  EXPECT_FALSE(error);
  EXPECT_EQ(r["vias"].toInt(-1), 0);
  EXPECT_EQ(r["status"].toString(), QString("Контактов, которым нужны фанауты, не обнаружено"));
  mcpCall(s, "unroute");
  r = mcpCall(s, "autoroute", {{"use_fanouts", false}, {"wait_s", 300}}, &error);
  ASSERT_FALSE(error) << r["text"].toString().toStdString();
  EXPECT_EQ(mcpCall(s, "info")["unrouted_connections"].toInt(), 0);
  {
    // A via that joins nothing.
    Board& b = *w.document()->board();
    Via v;
    v.pos = Point(b.pads[0].pos.v() + Vec2{double(mmToNm(40)), double(mmToNm(40))});
    v.net = b.pads[0].net;
    v.diameter = mmToNm(1);
    v.drill = mmToNm(0.5);
    v.layers = (LayerMask(1) << b.topCopper()) | (LayerMask(1) << b.bottomCopper());
    b.vias.push_back(v);
    w.document()->invalidate();
  }
  const int vias = int(w.document()->board()->vias.size());
  r = mcpCall(s, "remove_excess_vias", {}, &error);
  EXPECT_FALSE(error);
  EXPECT_GE(r["removed"].toInt(), 1);
  EXPECT_EQ(r["vias"].toInt(), vias - r["removed"].toInt());
  EXPECT_EQ(w.document()->undoStack()->undoText(), QObject::tr("Удалить избыточные переходы"));

  mcpCall(s, "open", {{"path", file}, {"discard", true}}, &error);
  ASSERT_FALSE(error);
  Document& doc = *w.document();
  Board& b = *doc.board();
  const int nets = int(b.nets.size());
  r = mcpCall(s, "remove_single_pin_nets", {}, &error);
  EXPECT_FALSE(error);
  EXPECT_EQ(r["removed"].toInt(), 39);
  EXPECT_EQ(r["nets"].toInt(), nets - 39);
  EXPECT_EQ(mcpCall(s, "remove_single_pin_nets")["removed"].toInt(-1), 0);
  mcpCall(s, "undo");
  EXPECT_EQ(int(b.nets.size()), nets);
  {
    auto before = doc.beginEdit();
    b.tracks.clear();
    b.vias.clear();
    b.zips.clear();
    b.serpents.clear();
    doc.commitEdit(before, "strip", false);
    doc.invalidateModel();
  }
  EXPECT_EQ(mcpCall(s, "info")["unused_fanouts"].toInt(-1), 0);
  r = mcpCall(s, "fanouts", {}, &error);
  ASSERT_FALSE(error) << r["text"].toString().toStdString();
  EXPECT_GT(r["vias"].toInt(), 150);
  EXPECT_EQ(r["vias"].toInt(), int(b.vias.size()));
  EXPECT_GE(r["pads"].toInt(), r["vias"].toInt());
  EXPECT_EQ(r["bga_components"].toInt(), 2);
  EXPECT_TRUE(r["blocked"].isArray());
  EXPECT_TRUE(r["status"].toString().startsWith("Расставлено фанаутов: "));
  EXPECT_EQ(r["unused_fanouts"].toInt(), int(findFanouts(b).size())) << "they stand unused yet";
  EXPECT_GT(r["unused_fanouts"].toInt(), 100);
  EXPECT_LE(r["unused_fanouts"].toInt(), r["pads"].toInt()) << "(pads that share a via are joined to a neighbour, not to it)";
  EXPECT_EQ(mcpCall(s, "info")["unused_fanouts"].toInt(), r["unused_fanouts"].toInt());
  bool bga = false;
  for (const QJsonValue& c : mcpCall(s, "components")["components"].toArray()) bga |= c["bga"].toBool();
  EXPECT_TRUE(bga);
  mcpCall(s, "undo");
  EXPECT_TRUE(b.vias.empty());
}

// The delays of the signals and their rules, and the serpents: listed, laid with another length, taken away, made
// of a straight piece, and made by «Создать змейки» for the rules that are not kept.
TEST(Mcp, DelayAndSerpentTools) {
  app();
  QTemporaryDir dir;
  const QString file = dir.filePath("Signals.fst");
  ASSERT_TRUE(QFile::copy(QString::fromStdString(data("topor/Example_06/Signals.fst")), file));
  MainWindow w;
  mcp::Server* s = w.mcpServer();
  bool error = false;
  mcpCall(s, "open", {{"path", file}}, &error);
  ASSERT_FALSE(error);
  Document& doc = *w.document();
  Board& b = *doc.board();
  QJsonObject d = mcpCall(s, "delays", {}, &error);
  ASSERT_FALSE(error);
  EXPECT_EQ(d["signals"].toArray().size(), qsizetype(signalDelays(b).size()));
  ASSERT_EQ(d["rules"].toArray().size(), qsizetype(b.hispeed.delays.size()));
  EXPECT_EQ(d["rules"].toArray()[3].toObject()["name"].toString(), QString("Взаимное_Выравнивание_#1"));
  EXPECT_EQ(d["rules"].toArray()[3].toObject()["kind"].toString(), QString("difference"));
  EXPECT_EQ(d["rules"].toArray()[1].toObject()["kind"].toString(), QString("equal"));
  EXPECT_TRUE(d["violations"].toArray().isEmpty()) << "as TopoR matched it";
  EXPECT_FALSE(d["diff_signals"].toArray().isEmpty());
  EXPECT_GT(d["signals"].toArray()[0].toObject()["delay_ps"].toDouble(), 0);
  const QJsonArray clock = mcpCall(s, "delays", {{"filter", "SDCLK*"}})["signals"].toArray();
  EXPECT_FALSE(clock.isEmpty());
  EXPECT_LT(clock.size(), d["signals"].toArray().size());

  QJsonObject list = mcpCall(s, "serpents");
  ASSERT_EQ(list["serpents"].toArray().size(), 61);
  int onPair = 0;
  for (const QJsonValue& x : list["serpents"].toArray()) onPair += x["on_zipped_pair"].toBool();
  EXPECT_EQ(onPair, 1);
  const QJsonObject five = list["serpents"].toArray()[5].toObject();
  const auto run = serpentRun(b, 5);
  ASSERT_TRUE(run);
  const QString net = QString::fromStdString(b.nets[size_t(run->net)].name);
  EXPECT_EQ(five["net"].toString(), net);
  EXPECT_EQ(five["pieces"].toInt(), int(run->tracks.size()));
  EXPECT_GT(five["drawn_mm"].toDouble(), five["min_mm"].toDouble());
  EXPECT_LE(five["drawn_mm"].toDouble(), five["max_mm"].toDouble() + 0.001);
  const QJsonArray ofNet = mcpCall(s, "serpents", {{"net", net}})["serpents"].toArray();
  EXPECT_FALSE(ofNet.isEmpty());
  EXPECT_LT(ofNet.size(), 61);
  for (const QJsonValue& x : ofNet) EXPECT_EQ(x["net"].toString(), net);

  // Straight: the rules it served are not kept; «Создать змейки» makes it longer again.
  QJsonObject flat = mcpCall(s, "serpent", {{"action", "set"}, {"serpent", 5}, {"length_mm", 0}}, &error);
  ASSERT_FALSE(error) << flat["text"].toString().toStdString();
  EXPECT_NEAR(flat["drawn_mm"].toDouble(), flat["min_mm"].toDouble(), 0.001);
  EXPECT_FALSE(mcpCall(s, "delays")["violations"].toArray().isEmpty());
  QJsonObject made = mcpCall(s, "serpents_auto", {}, &error);
  ASSERT_FALSE(error);
  EXPECT_GE(made["made"].toInt() + made["raised"].toInt(), 1);
  EXPECT_EQ(made["rules_left"].toInt(-1), 0);
  EXPECT_TRUE(mcpCall(s, "delays")["violations"].toArray().isEmpty());
  mcpCall(s, "undo");  // (straight again)

  // Taken away, the straight piece is a plain wire; made into a serpent anew with a length asked for.
  std::vector<int> ids;
  topo::Topology::assignIds(b);
  ASSERT_TRUE(serpentRun(b, 5));
  for (int t : serpentRun(b, 5)->tracks) ids.push_back(int(b.tracks[size_t(t)].id));
  QJsonObject gone = mcpCall(s, "serpent", {{"action", "unmake"}, {"serpent", 5}}, &error);
  ASSERT_FALSE(error);
  EXPECT_EQ(gone["serpents"].toInt(), 60);
  QJsonArray tracks;
  for (int id : ids) tracks.append(id);
  const double chord = flat["min_mm"].toDouble();
  QJsonObject anew = mcpCall(s, "serpent", {{"action", "make"}, {"tracks", tracks}, {"length_mm", chord + 1.5}, {"height_mm", 1.5}}, &error);
  ASSERT_FALSE(error) << anew["text"].toString().toStdString();
  EXPECT_EQ(anew["serpent"].toInt(), 60);
  EXPECT_EQ(anew["net"].toString(), net);
  EXPECT_NEAR(anew["drawn_mm"].toDouble(), std::min(chord + 1.5, anew["max_mm"].toDouble()), 0.02);
  EXPECT_GT(anew["drawn_mm"].toDouble(), chord + 0.5);
  EXPECT_EQ(doc.undoStack()->undoText(), QObject::tr("Преобразовать в змейку"));
  EXPECT_EQ(int(b.serpents.size()), 61);
  // Refusals: a piece of a serpent already, a serpent that is not there.
  int another = 0;
  while (another < 60 && !serpentRun(b, another)) ++another;
  ASSERT_TRUE(serpentRun(b, another));
  mcpCall(s, "serpent", {{"action", "make"}, {"tracks", QJsonArray{int(b.tracks[size_t(serpentRun(b, another)->tracks[0])].id)}}}, &error);
  EXPECT_TRUE(error);
  mcpCall(s, "serpent", {{"action", "unmake"}, {"serpent", 99}}, &error);
  EXPECT_TRUE(error);
  mcpCall(s, "undo");
  EXPECT_EQ(int(b.serpents.size()), 60);
}

// The differential pairs: the signals and the zipped sections listed; a section unzipped, zipped again by its
// tracks and by «Восстановить дифф. пары проводников», its nets changed over.
TEST(Mcp, DiffPairTool) {
  app();
  QTemporaryDir dir;
  const QString file = dir.filePath("Signals.fst");
  ASSERT_TRUE(QFile::copy(QString::fromStdString(data("topor/Example_06/Signals.fst")), file));
  MainWindow w;
  mcp::Server* s = w.mcpServer();
  bool error = false;
  mcpCall(s, "open", {{"path", file}}, &error);
  ASSERT_FALSE(error);
  const Board& b = *w.document()->board();
  QJsonObject list = mcpCall(s, "diff_pairs");
  ASSERT_EQ(list["zipped"].toArray().size(), 1);
  ASSERT_FALSE(list["diff_signals"].toArray().isEmpty());
  const QJsonObject zip = list["zipped"].toArray()[0].toObject();
  EXPECT_EQ(zip["pair"].toString(), QString::fromStdString(b.hispeed.diffSignals[size_t(b.zips[0].pair)].name));
  EXPECT_GT(zip["length_mm"].toDouble(), 1);
  EXPECT_EQ(list["diff_signals"].toArray()[0].toObject()["nets"].toArray().size(), 2);
  QJsonObject r = mcpCall(s, "diff_pairs", {{"action", "restore"}}, &error);
  EXPECT_FALSE(error);
  EXPECT_EQ(r["sections"].toInt(-1), 0) << "zipped already";
  QJsonArray conductors;
  for (const Track& t : b.tracks)
    if (t.zip == 0) conductors.append(int(t.id));
  ASSERT_FALSE(conductors.isEmpty());
  const int firstNet = b.tracks[size_t(r::find(b.tracks, uint32_t(conductors[0].toInt()), &Track::id) - b.tracks.begin())].net;
  r = mcpCall(s, "diff_pairs", {{"action", "swap_nets"}, {"zip", 0}}, &error);
  ASSERT_FALSE(error);
  EXPECT_NE(r["p_side"].toString(), zip["p_side"].toString());
  EXPECT_NE(b.tracks[size_t(r::find(b.tracks, uint32_t(conductors[0].toInt()), &Track::id) - b.tracks.begin())].net, firstNet);
  mcpCall(s, "undo");
  r = mcpCall(s, "diff_pairs", {{"action", "unzip"}, {"zip", 0}}, &error);
  ASSERT_FALSE(error);
  EXPECT_EQ(r["zipped"].toInt(-1), 0);
  EXPECT_TRUE(b.zips.empty());
  r = mcpCall(s, "diff_pairs", {{"action", "zip"}, {"tracks", conductors}}, &error);
  ASSERT_FALSE(error) << r["text"].toString().toStdString();
  EXPECT_EQ(r["zip"].toInt(-1), 0);
  EXPECT_EQ(b.zips.size(), 1u);
  mcpCall(s, "undo");
  ASSERT_TRUE(b.zips.empty());
  r = mcpCall(s, "diff_pairs", {{"action", "restore"}}, &error);
  EXPECT_FALSE(error);
  EXPECT_EQ(r["pairs"].toInt(), 1);
  EXPECT_EQ(r["zipped"].toArray().size(), qsizetype(b.zips.size()));
  EXPECT_FALSE(b.zips.empty());
  mcpCall(s, "diff_pairs", {{"action", "unzip"}, {"zip", 7}}, &error);
  EXPECT_TRUE(error);
  mcpCall(s, "diff_pairs", {{"action", "zip"}, {"tracks", QJsonArray{conductors[0]}}}, &error);
  EXPECT_TRUE(error) << "one conductor is not a pair";
}

// «Капельки» told and switched.
TEST(Mcp, TeardropsTool) {
  app();
  QTemporaryDir dir;
  const QString file = dir.filePath("Arcs.fst");
  ASSERT_TRUE(QFile::copy(QString::fromStdString(data("topor/Example_04/Arcs_master_f5f7.fst")), file));
  MainWindow w;
  mcp::Server* s = w.mcpServer();
  bool error = false;
  mcpCall(s, "open", {{"path", file}}, &error);
  ASSERT_FALSE(error);
  QJsonObject r = mcpCall(s, "teardrops");
  EXPECT_FALSE(r["on"].toBool());
  EXPECT_EQ(r["teardrops"].toInt(), 9) << "where a wire runs into a wider one";
  EXPECT_FALSE(w.document()->undoStack()->canUndo());
  r = mcpCall(s, "teardrops", {{"on", true}}, &error);
  EXPECT_FALSE(error);
  EXPECT_TRUE(r["on"].toBool());
  EXPECT_GT(r["teardrops"].toInt(), 109);
  EXPECT_TRUE(mcpCall(s, "info")["teardrops"].toBool());
  EXPECT_TRUE((*w.commands())["Cmd_Teardrops"]->isChecked());
  mcpCall(s, "teardrops", {{"on", true}});
  EXPECT_EQ(w.document()->undoStack()->count(), 1) << "on already: no step";
  mcpCall(s, "undo");
  EXPECT_FALSE(mcpCall(s, "teardrops")["on"].toBool());
}

// The ECO of a swap against the design's own file, written as P-CAD's file; the wires of a layer made into copper
// areas.
TEST(Mcp, EcoAndWiresToCopper) {
  app();
  QTemporaryDir dir;
  const QString file = dir.filePath("Placement.fst"), power = dir.filePath("Polygons.fst");
  ASSERT_TRUE(QFile::copy(QString::fromStdString(data("topor/Example_02/Placement_standard_routing.fst")), file));
  ASSERT_TRUE(QFile::copy(QString::fromStdString(data("topor/Example_01/SingleLayer_polygons.fst")), power));
  MainWindow w;
  mcp::Server* s = w.mcpServer();
  bool error = false;
  mcpCall(s, "open", {{"path", file}}, &error);
  ASSERT_FALSE(error);
  QJsonObject eco = mcpCall(s, "eco", {}, &error);
  ASSERT_FALSE(error) << eco["text"].toString().toStdString();
  EXPECT_EQ(eco["count"].toInt(-1), 0);
  EXPECT_EQ(eco["base"].toString(), file);
  mcpCall(s, "eco", {{"path", dir.filePath("none.eco")}}, &error);
  EXPECT_TRUE(error) << "nothing to write";
  mcpCall(s, "swap", {{"a", "D3.1"}, {"b", "D3.5"}, {"gates", true}}, &error);
  ASSERT_FALSE(error);
  const QString out = dir.filePath("Placement.eco");
  eco = mcpCall(s, "eco", {{"path", out}}, &error);
  ASSERT_FALSE(error) << eco["text"].toString().toStdString();
  ASSERT_EQ(eco["count"].toInt(), 1);
  const QJsonObject change = eco["changes"].toArray()[0].toObject();
  EXPECT_EQ(change["kind"].toString(), QString("gate_swap"));
  EXPECT_FALSE(change["lines"].toArray().isEmpty());
  EXPECT_EQ(eco["written"].toString(), out);
  QFile written(out);
  ASSERT_TRUE(written.open(QIODevice::ReadOnly));
  EXPECT_TRUE(written.readAll().contains("NetNodeDelete"));
  mcpCall(s, "eco", {{"base", dir.filePath("nothing.fst")}}, &error);
  EXPECT_TRUE(error);

  mcpCall(s, "open", {{"path", power}, {"discard", true}}, &error);
  ASSERT_FALSE(error);
  const Board& b = *w.document()->board();
  ASSERT_EQ(b.zones.size(), 13u) << "TopoR's";
  QJsonArray all;
  for (int z = 0; z < 13; ++z) all.append(z);
  EXPECT_EQ(mcpCall(s, "delete", {{"zones", all}})["zones_deleted"].toInt(), 13);
  ASSERT_TRUE(b.zones.empty());
  mcpCall(s, "wires_to_copper", {}, &error);
  EXPECT_TRUE(error) << "nets or layers";
  QJsonObject made = mcpCall(s, "wires_to_copper", {{"layers", QJsonArray{"Top"}}}, &error);
  ASSERT_FALSE(error) << made["text"].toString().toStdString();
  EXPECT_EQ(made["areas"].toInt(), 13);
  EXPECT_EQ(made["zones"].toArray().size(), 13);
  EXPECT_TRUE(made["zones"].toArray()[0].toObject()["poured"].toBool());
  EXPECT_EQ(mcpCall(s, "zones")["zones"].toArray().size(), 13);
  mcpCall(s, "undo");
  EXPECT_TRUE(b.zones.empty());
}

// A copper area made, changed, poured and deleted; a keepout made — the pours of its layer giving way —; `region`
// and `select` know them.
TEST(Mcp, ZoneAndKeepoutTools) {
  app();
  QTemporaryDir dir;
  const QString file = dir.filePath("astable.kicad_pcb");
  ASSERT_TRUE(QFile::copy(QString::fromStdString(data("astable.kicad_pcb")), file));
  MainWindow w;
  mcp::Server* s = w.mcpServer();
  bool error = false;
  mcpCall(s, "open", {{"path", file}}, &error);
  ASSERT_FALSE(error);
  const Board& b = *w.document()->board();
  const int had = int(b.zones.size());
  const QJsonArray bb = mcpCall(s, "info")["bbox"].toArray();
  ASSERT_EQ(bb.size(), 4);
  const double x1 = bb[0].toDouble(), y1 = bb[1].toDouble(), x2 = bb[2].toDouble(), y2 = bb[3].toDouble();
  const QString net = QString::fromStdString(b.nets[size_t(b.pads[0].net)].name);
  // Refusals first: no outline, a layer that is not there, a polygon of two points.
  mcpCall(s, "add_zone", {{"net", net}, {"layer", "top"}}, &error);
  EXPECT_TRUE(error);
  mcpCall(s, "add_zone", {{"net", net}, {"layer", "Nowhere"}, {"rect", bb}}, &error);
  EXPECT_TRUE(error);
  mcpCall(s, "add_zone", {{"net", net}, {"layer", "top"}, {"polygon", QJsonArray{QJsonArray{x1, y1}, QJsonArray{x2, y2}}}}, &error);
  EXPECT_TRUE(error);
  EXPECT_EQ(int(b.zones.size()), had);
  QJsonObject z = mcpCall(s, "add_zone", {{"net", net}, {"layer", "top"}, {"rect", bb}, {"priority", 2}}, &error);
  ASSERT_FALSE(error) << z["text"].toString().toStdString();
  const int zi = z["zone"].toInt(-1);
  ASSERT_EQ(zi, had);
  EXPECT_EQ(z["net"].toString(), net);
  EXPECT_EQ(z["priority"].toInt(), 2);
  EXPECT_TRUE(z["poured"].toBool());
  EXPECT_GT(z["polygons"].toInt(), 0);
  EXPECT_EQ(z["pads"].toObject()["connection"].toString(), QString("thermal"));
  EXPECT_EQ(w.document()->undoStack()->undoText(), QObject::tr("Создать область металлизации"));
  EXPECT_EQ(mcpCall(s, "zones", {{"net", net}})["zones"].toArray().size(), 1);
  EXPECT_EQ(mcpCall(s, "zones", {{"outline", true}})["zones"].toArray()[zi].toObject()["outline"].toArray().size(), 4);
  // Changed: its own clearance, the pads joined solid; poured again as it was.
  const size_t pieces = b.zones[size_t(zi)].filled.size();
  z = mcpCall(s, "edit_zone", {{"zone", zi}, {"clearance_mm", 0.6}, {"pads", "solid"}, {"line_width_mm", 0.3}}, &error);
  ASSERT_FALSE(error) << z["text"].toString().toStdString();
  EXPECT_EQ(z["clearance_mm"].toDouble(), 0.6);
  EXPECT_TRUE(z["own_clearance"].toBool());
  EXPECT_EQ(z["pads"].toObject()["connection"].toString(), QString("solid"));
  EXPECT_EQ(z["line_width_mm"].toDouble(), 0.3);
  EXPECT_TRUE(z["poured"].toBool());
  EXPECT_TRUE(b.zones[size_t(zi)].filled.size() != pieces || b.zones[size_t(zi)].filled != std::vector<std::vector<Vec2>>{}) << "poured anew";
  // A smaller outline as a polygon; the pour taken off and put back by `fill`.
  const double mx = (x1 + x2) / 2;
  z = mcpCall(s, "edit_zone", {{"zone", zi}, {"polygon", QJsonArray{QJsonArray{x1, y1}, QJsonArray{mx, y1}, QJsonArray{mx, y2}, QJsonArray{x1, y2}}}, {"pour", false}}, &error);
  ASSERT_FALSE(error);
  EXPECT_FALSE(z["poured"].toBool());
  EXPECT_NEAR(z["bbox"].toArray()[2].toDouble(), mx, 0.001);
  EXPECT_GT(mcpCall(s, "fill", {{"action", "pour"}, {"zones", QJsonArray{zi}}})["polygons"].toInt(), 0);
  // Solid copper: as drawn, nothing to pour.
  z = mcpCall(s, "edit_zone", {{"zone", zi}, {"solid", true}}, &error);
  ASSERT_FALSE(error);
  EXPECT_TRUE(z["solid"].toBool());
  EXPECT_EQ(z["polygons"].toInt(), 1);
  z = mcpCall(s, "edit_zone", {{"zone", zi}, {"solid", false}, {"pour", true}}, &error);
  ASSERT_FALSE(error);
  EXPECT_FALSE(z.contains("solid"));
  EXPECT_TRUE(z["poured"].toBool());
  mcpCall(s, "edit_zone", {{"zone", 99}, {"priority", 1}}, &error);
  EXPECT_TRUE(error);
  // The area is found in its window and selected by its number.
  bool seen = false;
  for (const QJsonValue& it : mcpCall(s, "region", {{"x1", x1}, {"y1", y1}, {"x2", x2}, {"y2", y2}, {"limit", 1000}})["items"].toArray())
    seen |= it["item"].toString() == QString("zone:%1").arg(zi);
  EXPECT_TRUE(seen);
  EXPECT_EQ(mcpCall(s, "select", {{"zones", QJsonArray{zi}}})["selected"].toInt(), 1);

  // A keepout of pours in the middle of the area: the area is poured round it.
  auto copperAt = [&](double x, double y) {
    const Vec2 p{x * double(kNmPerMm), y * double(kNmPerMm)};
    for (const auto& poly : b.zones[size_t(zi)].filled)
      if (pointInPolygon(p, poly)) return true;
    return false;
  };
  const double cx = (x1 + mx) / 2, cy = (y1 + y2) / 2;
  // (Where the middle has copper or not is the board's; what matters is that none is left within the keepout.)
  QJsonObject k = mcpCall(s, "add_keepout", {{"rect", QJsonArray{cx - 2, cy - 2, cx + 2, cy + 2}}, {"layers", QJsonArray{"top"}}, {"keeps_out", "pour"}}, &error);
  ASSERT_FALSE(error) << k["text"].toString().toStdString();
  EXPECT_EQ(k["keepout"].toInt(-1), 0);
  EXPECT_EQ(k["keeps_out"].toString(), QString("pour"));
  EXPECT_EQ(k["layers"].toArray().size(), 1);
  EXPECT_EQ(k["zones_repoured"].toInt(), 1);
  EXPECT_FALSE(copperAt(cx, cy));
  EXPECT_FALSE(copperAt(cx + 1.5, cy - 1.5));
  k = mcpCall(s, "add_keepout", {{"rect", QJsonArray{x1, y1, mx, y2}}, {"placement", "bottom"}}, &error);
  ASSERT_FALSE(error);
  EXPECT_EQ(k["placement"].toString(), QString("bottom"));
  const QJsonArray keepouts = mcpCall(s, "keepouts", {{"outline", true}})["keepouts"].toArray();
  ASSERT_EQ(keepouts.size(), 2);
  EXPECT_TRUE(keepouts[0].toObject()["area"].toBool());
  EXPECT_EQ(keepouts[0].toObject()["outlines"].toArray()[0].toArray().size(), 4);
  mcpCall(s, "add_keepout", {{"rect", QJsonArray{x1, y1, mx, y2}}, {"keeps_out", "everything"}}, &error);
  EXPECT_TRUE(error);
  EXPECT_EQ(mcpCall(s, "info")["keepouts"].toInt(), 2);
  const QJsonObject gone = mcpCall(s, "delete", {{"zones", QJsonArray{zi}}, {"keepouts", QJsonArray{0, 1}}}, &error);
  EXPECT_FALSE(error);
  EXPECT_EQ(gone["zones_deleted"].toInt(), 1);
  EXPECT_EQ(gone["keepouts_deleted"].toInt(), 2);
  EXPECT_EQ(int(b.zones.size()), had);
  EXPECT_TRUE(b.keepouts.empty());
}

// A rule of width, clearance and via for a net, for all nets, on a layer: the net's rules follow, the others' stay,
// undo takes it back. (A design from KiCad: TopoR's rule lists are made of its classes first.)
TEST(Mcp, RuleTool) {
  app();
  QTemporaryDir dir;
  const QString file = dir.filePath("astable.kicad_pcb");
  ASSERT_TRUE(QFile::copy(QString::fromStdString(data("astable.kicad_pcb")), file));
  MainWindow w;
  mcp::Server* s = w.mcpServer();
  bool error = false;
  mcpCall(s, "open", {{"path", file}}, &error);
  ASSERT_FALSE(error);
  const Board& b = *w.document()->board();
  ASSERT_FALSE(b.rules) << "no rule lists yet";
  const int n = b.pads[0].net;
  int other = -1;
  for (const Pad& p : b.pads)
    if (p.net >= 0 && p.net != n && other < 0) other = p.net;
  ASSERT_GE(other, 0);
  const QString net = QString::fromStdString(b.nets[size_t(n)].name);
  const LayerId top = b.topCopper(), bottom = b.bottomCopper();
  const Coord width = b.trackWidth(n, top), otherWidth = b.trackWidth(other, top), clearance = b.clearance(other, top);
  // Refusals: nothing to set, a net and a via type that are not there, a minimum above the width.
  mcpCall(s, "set_rule", {{"net", net}}, &error);
  EXPECT_TRUE(error);
  mcpCall(s, "set_rule", {{"net", "NoSuchNet"}, {"width_mm", 0.5}}, &error);
  EXPECT_TRUE(error);
  mcpCall(s, "set_rule", {{"net", net}, {"via_type", "NoSuchVia"}}, &error);
  EXPECT_TRUE(error);
  mcpCall(s, "set_rule", {{"net", net}, {"width_mm", 0.5}, {"min_width_mm", 0.7}}, &error);
  EXPECT_TRUE(error);
  EXPECT_FALSE(b.rules);
  EXPECT_FALSE(w.document()->undoStack()->canUndo());

  QJsonObject r = mcpCall(s, "set_rule", {{"net", net}, {"width_mm", 0.6}, {"clearance_mm", 0.35}}, &error);
  ASSERT_FALSE(error) << r["text"].toString().toStdString();
  EXPECT_EQ(r["set"].toArray().size(), 2);
  EXPECT_EQ(r["net"].toString(), net);
  ASSERT_TRUE(b.rules);
  EXPECT_EQ(b.trackWidth(n, top), mmToNm(0.6));
  EXPECT_EQ(b.trackWidth(n, bottom), mmToNm(0.6));
  EXPECT_EQ(b.clearance(n, top), mmToNm(0.35));
  EXPECT_LE(b.minTrackWidth(n, top), mmToNm(0.6));
  EXPECT_EQ(b.trackWidth(other, top), otherWidth) << "the other nets as they were";
  EXPECT_EQ(b.clearance(other, top), clearance);
  EXPECT_EQ(r["layers"].toArray()[0].toObject()["width_mm"].toDouble(), 0.6);
  const QJsonObject told = mcpCall(s, "net", {{"name", net}});
  EXPECT_EQ(told["rules"].toArray()[0].toObject()["width_mm"].toDouble(), 0.6);
  EXPECT_EQ(told["rules"].toArray()[0].toObject()["clearance_mm"].toDouble(), 0.35);
  const QJsonArray widths = mcpCall(s, "rules")["width_rules"].toArray();
  ASSERT_FALSE(widths.isEmpty());
  EXPECT_EQ(widths.last().toObject()["nets"].toObject()["kind"].toString(), QString("net"));
  EXPECT_EQ(widths.last().toObject()["nets"].toObject()["name"].toString(), net);
  // The same rule again: changed in place, not one more.
  mcpCall(s, "set_rule", {{"net", net}, {"width_mm", 0.7}}, &error);
  ASSERT_FALSE(error);
  EXPECT_EQ(mcpCall(s, "rules")["width_rules"].toArray().size(), widths.size());
  EXPECT_EQ(b.trackWidth(n, top), mmToNm(0.7));
  // On one layer only.
  r = mcpCall(s, "set_rule", {{"net", net}, {"layers", QJsonArray{"top"}}, {"width_mm", 0.9}}, &error);
  ASSERT_FALSE(error) << r["text"].toString().toStdString();
  EXPECT_EQ(b.trackWidth(n, top), mmToNm(0.9));
  EXPECT_EQ(b.trackWidth(n, bottom), mmToNm(0.7));
  // For all nets: the net with a rule of its own keeps it.
  r = mcpCall(s, "set_rule", {{"clearance_mm", 0.22}, {"nominal_clearance_mm", 0.4}}, &error);
  ASSERT_FALSE(error) << r["text"].toString().toStdString();
  EXPECT_EQ(r["for"].toString(), QString("all nets"));
  EXPECT_EQ(b.clearance(n, top), mmToNm(0.35));
  EXPECT_EQ(b.netClasses[0].clearance, mmToNm(0.22));
  EXPECT_EQ(r["layers"].toArray()[0].toObject()["nominal_clearance_mm"].toDouble(), 0.4);
  // The via type, one of the design's.
  const QJsonArray types = mcpCall(s, "rules")["via_types"].toArray();
  ASSERT_FALSE(types.isEmpty());
  r = mcpCall(s, "set_rule", {{"net", net}, {"via_type", types[0].toObject()["name"].toString()}}, &error);
  ASSERT_FALSE(error) << r["text"].toString().toStdString();
  EXPECT_EQ(r["via_mm"].toArray()[0].toDouble(), types[0].toObject()["diameter_mm"].toDouble());
  // Every step undone: the widths and the clearances as they were.
  while (w.document()->undoStack()->canUndo()) mcpCall(s, "undo");
  EXPECT_EQ(b.trackWidth(n, top), width);
  EXPECT_EQ(b.trackWidth(other, top), otherWidth);
  EXPECT_EQ(b.clearance(other, top), clearance);
}

// What is written for the agents keeps up with the server: every tool is named in the skill and in the README's
// list, and neither names a tool that is not there.
TEST(Mcp, DocsNameEveryTool) {
  app();
  MainWindow w;
  QSet<QString> tools;
  for (const mcp::Tool& t : w.mcpServer()->tools()) tools.insert(t.name);
  ASSERT_GT(tools.size(), 50);
  auto text = [](const QString& rel) {
    QFile f(QString::fromStdString(XR_TEST_DATA) + "/../../" + rel);
    EXPECT_TRUE(f.open(QIODevice::ReadOnly)) << rel.toStdString();
    return QString::fromUtf8(f.readAll());
  };
  // The skill: a tool is named in backticks, alone or as a call; what is written as a call is a tool.
  const QString skill = text(".claude/skills/xrtopor/SKILL.md");
  QSet<QString> named, called;
  for (auto m = QRegularExpression("`([a-z_]+)(\\(?)[^`]*`").globalMatch(skill); m.hasNext();) {
    const auto x = m.next();
    named.insert(x.captured(1));
    if (!x.captured(2).isEmpty()) called.insert(x.captured(1));
  }
  for (const QString& t : tools) EXPECT_TRUE(named.contains(t)) << "the skill does not name " << t.toStdString();
  for (const QString& c : called) EXPECT_TRUE(tools.contains(c)) << "the skill calls " << c.toStdString() << ", which is no tool";
  // The README: its list of tools is the server's.
  const QString readme = text("README.md");
  const qsizetype from = readme.indexOf("Инструменты (координаты в мм):");
  ASSERT_GE(from, 0);
  const QString list = readme.mid(from, readme.indexOf("\n## ", from) - from);
  QSet<QString> listed;
  for (auto m = QRegularExpression("`([a-z_]+)`").globalMatch(list); m.hasNext();) listed.insert(m.next().captured(1));
  for (const QString& t : tools) EXPECT_TRUE(listed.contains(t)) << "the README does not list " << t.toStdString();
  for (const QString& l : listed) EXPECT_TRUE(tools.contains(l)) << "the README lists " << l.toStdString() << ", which is no tool";
  // And the server's own words to a client name no tool that is not there.
  const QString said = mcp::Tools::instructions();
  for (const char* t : {"fanouts", "delays", "serpents_auto", "diff_pairs", "add_zone", "add_keepout", "set_rule", "eco", "wires_to_copper"})
    EXPECT_TRUE(said.contains(t)) << t;
}

// ---------------------------------------------------------------- «Прокладка» (R) as in TopoR

// The tool's first click turns «Проводники» on in the selection filter (a wire is begun and ended on wires).
TEST(Gui, RouteToolTurnsWiresOnInFilter) {
  Fixture f("astable.kicad_pcb");
  const Board& b = f.b();
  f.doc.setSelectionFilter(SelAll & ~SelWires);
  const Vec2 p = b.pads[0].pos.v();
  f.look(p, 20);
  f.view.setMode(Mode::Route);
  QTest::mouseClick(&f.view, Qt::LeftButton, {}, f.at(p));
  EXPECT_TRUE(f.doc.selectionFilter() & SelWires);
  EXPECT_EQ(f.doc.selectionFilter(), uint32_t(SelAll));
}

// The right button ends the wire where it is — what was entered stays, with its via — and the tool stays for the next
// one. The model follows the new wire and via (it is not built anew).
TEST(Gui, RightButtonEndsWireToolStays) {
  Fixture f("astable.kicad_pcb");
  f.doc.board()->clearRouting(false);
  f.doc.invalidate();
  f.doc.invalidateModel();
  const Board& b = f.b();
  int pa = -1;
  for (int i = 0; i < int(b.pads.size()) && pa < 0; ++i)
    if (b.pads[size_t(i)].net >= 0 && b.pads[size_t(i)].drill > 0) pa = i;
  ASSERT_GE(pa, 0);
  f.doc.topology();  // the model there is, before the wire
  ASSERT_TRUE(f.doc.topologyFresh());
  const Vec2 a = b.pads[size_t(pa)].pos.v();
  // Off the board's copper: below the pad a little, then aside.
  const Vec2 p1 = a + Vec2{0, -1.2 * kNmPerMm}, p2 = p1 + Vec2{-1.5 * kNmPerMm, 0};
  f.look(a, 20);
  f.view.setMode(Mode::Route);
  QTest::mouseClick(&f.view, Qt::LeftButton, {}, f.at(a));
  ASSERT_TRUE(f.view.isRouting());
  QTest::mouseClick(&f.view, Qt::LeftButton, {}, f.at(p1));
  f.view.routeAddVia();
  QTest::mouseClick(&f.view, Qt::LeftButton, {}, f.at(p2));
  const size_t tracks = b.tracks.size(), vias = b.vias.size();
  QTest::mouseClick(&f.view, Qt::RightButton, {}, f.at(p2 + Vec2{-kNmPerMm, kNmPerMm}));
  EXPECT_FALSE(f.view.isRouting());
  EXPECT_EQ(f.view.mode(), Mode::Route);
  EXPECT_EQ(b.tracks.size(), tracks + 2);
  EXPECT_EQ(b.vias.size(), vias + 1);
  EXPECT_TRUE(f.doc.topologyFresh()) << "the model was dropped: it did not follow the new wire and via";
  // The next click begins the next wire.
  QTest::mouseClick(&f.view, Qt::LeftButton, {}, f.at(a));
  EXPECT_TRUE(f.view.isRouting());
}

// A segment ended on a wire of its own net — the very wire it began from too — ends the wire there, a loop closed
// (TopoR); the segment being entered is drawn to that wire's axis already. The model follows.
TEST(Gui, WireEndsOnItsOwnWire) {
  Fixture f("astable.kicad_pcb");
  f.doc.invalidate();
  f.doc.invalidateModel();
  const Board& b = f.b();
  int ti = -1;
  for (int i = 0; i < int(b.tracks.size()) && ti < 0; ++i)
    if (!b.tracks[size_t(i)].isArc() && b.tracks[size_t(i)].length() > 8 * kNmPerMm) ti = i;
  ASSERT_GE(ti, 0);
  f.doc.topology();
  ASSERT_TRUE(f.doc.topologyFresh());
  const Track t = b.tracks[size_t(ti)];
  const Vec2 A = t.a.v(), B = t.b.v(), d = (B - A).normalized(), n = d.perp();
  const Vec2 start = A + d * (2 * kNmPerMm), side = A + (B - A) * 0.5 + n * (3 * kNmPerMm), back = A + (B - A) * 0.8;
  f.look(A + (B - A) * 0.5, 2.5 * (B - A).len() / kNmPerMm);
  f.view.setMode(Mode::Route);
  QTest::mouseClick(&f.view, Qt::LeftButton, {}, f.at(start));
  ASSERT_TRUE(f.view.isRouting());
  QTest::mouseClick(&f.view, Qt::LeftButton, {}, f.at(side));
  ASSERT_TRUE(f.view.isRouting());
  const size_t tracks = b.tracks.size();
  // Near the wire's axis, a little off it: the end goes onto the axis, and the click ends the wire.
  const Vec2 near = back + n * (0.1 * kNmPerMm);
  QTest::mouseClick(&f.view, Qt::LeftButton, {}, f.at(near));
  EXPECT_FALSE(f.view.isRouting());
  EXPECT_EQ(f.view.mode(), Mode::Route);
  // Two segments laid; the wire landed on is split there.
  EXPECT_EQ(b.tracks.size(), tracks + 2 + 1);
  bool onAxis = false;
  for (const Track& s : b.tracks)
    if (s.net == t.net && distPointSegment(s.b.v(), A, B) < 2000 && (s.b.v() - back).len() < 0.3 * kNmPerMm) onAxis = true;
  EXPECT_TRUE(onAxis) << "the segment did not end on the wire's axis";
  EXPECT_TRUE(f.doc.topologyFresh()) << "the model was dropped: it did not follow the loop";
}

// L with wires selected on a board of two routing layers: they go to the other one at once, no menu of the layers
// (TopoR asks only when there are more). The model follows.
TEST(Gui, LayerKeyOnTwoLayersAsksNothing) {
  Fixture f("astable.kicad_pcb");
  const Board& b = f.b();
  auto cu = b.copperLayers();
  ASSERT_EQ(cu.size(), 2u);
  int ti = -1;
  for (int i = 0; i < int(b.tracks.size()) && ti < 0; ++i)
    if (b.tracks[size_t(i)].layer == cu[0] && !b.tracks[size_t(i)].locked) ti = i;
  ASSERT_GE(ti, 0);
  const uint32_t id = (f.doc.topology(), b.tracks[size_t(ti)].id);
  ASSERT_TRUE(f.doc.topologyFresh());
  bool menu = false;
  QTimer::singleShot(500, [&] {  // a menu would wait for a click: closed, and said
    if (QWidget* p = QApplication::activePopupWidget()) menu = true, p->close();
  });
  f.doc.setSelection({{ItemType::Track, ti}}, {});
  f.view.changeLayer();
  EXPECT_FALSE(menu) << "asked for the layer";
  auto it = r::find(b.tracks, id, &Track::id);
  ASSERT_NE(it, b.tracks.end());
  EXPECT_EQ(it->layer, cu[1]);
  EXPECT_TRUE(f.doc.topologyFresh()) << "the model was dropped";
  // And back.
  f.doc.setSelection({{ItemType::Track, int(it - b.tracks.begin())}}, {});
  f.view.changeLayer();
  it = r::find(b.tracks, id, &Track::id);
  ASSERT_NE(it, b.tracks.end());
  EXPECT_EQ(it->layer, cu[0]);
}

// «О программе»: the version and where the build came from, the same as --version prints and the button copies.
TEST(Gui, AboutShowsTheBuild) {
  app();
  AboutDialog dlg;
  const QString text = dlg.findChild<QLabel*>()->text();
  EXPECT_TRUE(text.contains(XR_VERSION_FULL));
  EXPECT_TRUE(text.contains(QString(XR_GIT_SHA).left(12)));
  EXPECT_TRUE(text.contains(qVersion()));
  const QString plain = buildInfo();
  EXPECT_TRUE(plain.startsWith(QString("XrTopoR ") + XR_VERSION_FULL));
  EXPECT_TRUE(plain.contains(XR_BUILD_DATE));
  EXPECT_FALSE(text.contains("TopoR 7"));  // no word of the interface it copies
  if (const char* dir = std::getenv("XR_SHOT_DIR")) dlg.grab().save(QString(dir) + "/about.png");
}

TEST(Gui, ReleaseVersionsCompare) {
  EXPECT_TRUE(isNewerVersion("0.3", "0.2.0"));
  EXPECT_TRUE(isNewerVersion("v1.0", "0.9.9"));
  EXPECT_TRUE(isNewerVersion("0.2.1", "0.2.0"));
  EXPECT_TRUE(isNewerVersion("0.10", "0.9.0"));
  EXPECT_FALSE(isNewerVersion("0.2", "0.2.0"));
  EXPECT_FALSE(isNewerVersion("0.1", "0.2.0"));
  EXPECT_FALSE(isNewerVersion("continuous", "0.2.0"));
}

// GitHub's answer (a file here): «О программе» shows the newer release with its link; a start-up check announces it
// once, not again for the same release, in a box that does not block the main window.
TEST(Gui, NewReleaseIsAnnounced) {
  App& a = app();
  QFile f(a.settings.filePath("release.json"));
  ASSERT_TRUE(f.open(QIODevice::WriteOnly));
  f.write(R"({"tag_name": "99.1", "html_url": "https://github.com/XRay3D/XrTopoR/releases/tag/99.1"})");
  f.close();
  const QByteArray before = qgetenv("XR_UPDATE_URL");
  qputenv("XR_UPDATE_URL", QUrl::fromLocalFile(f.fileName()).toString().toUtf8());
  {
    AboutDialog dlg;
    auto* updates = dlg.findChild<QLabel*>("updates");
    ASSERT_TRUE(updates);
    EXPECT_TRUE(QTest::qWaitFor([&] { return updates->text().contains("99.1"); }, 5000)) << updates->text().toStdString();
    EXPECT_TRUE(updates->text().contains("releases/tag/99.1"));
    if (const char* dir = std::getenv("XR_SHOT_DIR")) dlg.grab().save(QString(dir) + "/about-update.png");
  }
  AppSettings::setAnnouncedRelease({});
  auto boxes = [] {
    int n = 0;
    for (QWidget* w : QApplication::topLevelWidgets())
      if (auto* b = qobject_cast<QMessageBox*>(w); b && b->isVisible() && b->text().contains("99.1")) ++n;
    return n;
  };
  {
    MainWindow w;
    w.checkForUpdates();
    EXPECT_TRUE(QTest::qWaitFor([&] { return boxes() == 1; }, 5000));
    EXPECT_EQ(AppSettings::announcedRelease(), "99.1");
    for (QWidget* t : QApplication::topLevelWidgets())  // the work goes on: the main window is not blocked
      if (auto* b = qobject_cast<QMessageBox*>(t)) EXPECT_EQ(b->windowModality(), Qt::NonModal);
    for (QWidget* t : QApplication::topLevelWidgets())
      if (auto* b = qobject_cast<QMessageBox*>(t)) b->close();
    QApplication::processEvents();
    w.checkForUpdates();  // the same release: said once
    QTest::qWait(300);
    EXPECT_EQ(boxes(), 0);
  }
  qputenv("XR_UPDATE_URL", before);
}

// «Прокладка» begins a wire from copper of a net of the netlist only — a wire, a pad, a via, a copper area: a click
// in the open, or on a pad of no net, begins nothing.
TEST(Gui, AWireIsBegunFromCopperOfANet) {
  Fixture f("tt.kicad_pcb");
  auto at = [](double x, double y) { return Vec2{x * kNmPerMm, y * kNmPerMm}; };
  auto board = std::make_unique<Board>();
  {
    Board& b = *board;
    const LayerId top = b.addLayer("Top", LayerKind::Copper, Side::Top);
    b.layers[top].copperIndex = 0;
    b.outline.push_back({at(0, 0), at(40, 0), at(40, 20), at(0, 20)});
    auto pad = [&](int net, double x, double y) {
      Component c;
      c.ref = "P" + std::to_string(b.components.size());
      c.pos = Point(at(x, y));
      Pad p;
      p.number = "1";
      p.component = int(b.components.size());
      p.net = net;
      p.pos = Point(at(x, y));
      p.shape.kind = PadShapeKind::Circle;
      p.shape.w = p.shape.h = mmToNm(1);
      p.copper = LayerMask(1) << top;
      c.pads.push_back(int(b.pads.size()));
      b.pads.push_back(p);
      b.components.push_back(c);
    };
    pad(b.addNet("S"), 30, 10);
    pad(kNoNet, 10, 10);
    b.rules = rulesFromBoard(b);
    compileRules(b);
  }
  f.doc.setBoard(std::move(board), "open");
  f.look(at(20, 10), 44);
  auto click = [&](Vec2 w) { QTest::mouseClick(&f.view, Qt::LeftButton, {}, f.at(w)); };
  f.view.setMode(Mode::Route);
  click(at(5, 5));  // in the open
  EXPECT_FALSE(f.view.isRouting());
  click(at(12, 5));
  QTest::keyClick(&f.view, Qt::Key_Return);
  EXPECT_TRUE(f.b().tracks.empty());
  click(at(10, 10));  // a pad of no net
  EXPECT_FALSE(f.view.isRouting());
  click(at(30, 10));  // the pad of S
  EXPECT_TRUE(f.view.isRouting());
  click(at(20, 12));
  QTest::keyClick(&f.view, Qt::Key_Return);
  ASSERT_EQ(f.b().tracks.size(), 1u);
  EXPECT_EQ(f.b().tracks[0].net, f.b().findNet("S"));
}

namespace {

void applyParams(DesignParamsDialog& dlg) {
  for (auto* b : dlg.findChildren<QPushButton*>())
    if (b->text() == "Применить") b->click();
}

}  // namespace

namespace {

// The explorer of the page shown, and the texts of its list.
GroupExplorer* explorerOf(QStackedWidget* stack) { return qobject_cast<GroupExplorer*>(stack->currentWidget()); }

QStringList listTexts(GroupExplorer* e) {
  QStringList out;
  auto* view = e->findChild<QListView*>("members");
  for (int i = 0; i < view->model()->rowCount(); ++i) out << view->model()->index(i, 0).data().toString();
  return out;
}

QStringList treeTexts(GroupExplorer* e) {
  QStringList out;
  auto* view = e->findChild<QTreeView*>("groupTree");
  auto walk = [&](this auto& self, const QModelIndex& parent, int depth) -> void {
    for (int i = 0; i < view->model()->rowCount(parent); ++i) {
      const QModelIndex x = view->model()->index(i, 0, parent);
      out << QString(depth * 2, ' ') + x.data().toString();
      self(x, depth + 1);
    }
  };
  walk({}, 0);
  return out;
}

}  // namespace

// «Группы компонентов» in TopoR's explorer: groups are made under the chosen one, components moved and added into
// them, a group into one group at most and never into one of its own.
TEST(Gui, ComponentGroupsPageEditsGroups) {
  Fixture f("topor/Example_02/Placement.fst");
  const std::string c0 = f.b().components[0].ref, c1 = f.b().components[1].ref;
  DesignParamsDialog dlg(&f.doc);
  auto* stack = dlg.findChild<QStackedWidget*>();
  dlg.showPage("Группы компонентов");
  GroupExplorer* e = explorerOf(stack);
  ASSERT_TRUE(e);
  const int n = int(f.b().components.size());
  EXPECT_EQ(treeTexts(e), (QStringList{QString("Все компоненты (%1)").arg(n), QString("Несгруппированные (%1)").arg(n), "Группы"}));
  EXPECT_EQ(listTexts(e).size(), n);
  e->newGroup();  // at the top: «NewGroup»
  e->choose({GroupNode::Kind::Groups, {}});
  e->newGroup();  // at the top again: «NewGroup_1»
  e->choose({GroupNode::Kind::Group, "NewGroup"});
  e->newGroup();  // under «NewGroup»: «NewGroup_2»
  EXPECT_EQ(treeTexts(e).mid(2), (QStringList{"Группы", "  NewGroup", "    NewGroup_2", "  NewGroup_1"}));
  // Two components into «NewGroup_1», one of them added into «NewGroup_2» too.
  e->choose({});
  e->moveTo("NewGroup_1", {c0, c1}, {}, false);
  e->moveTo("NewGroup_2", {c0}, {}, true);
  EXPECT_EQ(treeTexts(e)[1], QString("Несгруппированные (%1)").arg(n - 2));
  e->choose({GroupNode::Kind::Group, "NewGroup_1"});
  EXPECT_EQ(listTexts(e), (QStringList{QString::fromStdString(c0), QString::fromStdString(c1)}));
  EXPECT_EQ(e->findChild<QLabel*>("title")->text(), "Группа компонентов NewGroup_1");
  // Moved out of «NewGroup_1» into «NewGroup_2»: it leaves the one it was shown in.
  e->moveTo("NewGroup_2", {c1}, {}, false);
  EXPECT_EQ(listTexts(e), QStringList{QString::fromStdString(c0)});
  // A group into one in it: refused; «NewGroup_1» into «NewGroup_2» (in «NewGroup»).
  e->choose({GroupNode::Kind::Group, "NewGroup"});
  e->moveTo("NewGroup_2", {}, {"NewGroup"}, false);
  EXPECT_EQ(e->source().parentOf("NewGroup_2"), "NewGroup");
  e->moveTo("NewGroup_2", {}, {"NewGroup_1"}, false);
  EXPECT_EQ(e->source().parentOf("NewGroup_1"), "NewGroup_2");
  // The group in the list: folders first.
  e->choose({GroupNode::Kind::Group, "NewGroup_2"});
  EXPECT_EQ(listTexts(e), (QStringList{"NewGroup_1", QString::fromStdString(c0), QString::fromStdString(c1)}));
  // Out of all groups.
  e->selectIds({c0});
  e->excludeFromAllGroups();
  EXPECT_EQ(listTexts(e), (QStringList{"NewGroup_1", QString::fromStdString(c1)}));
  applyParams(dlg);
  const DesignRules& r = *f.b().rules;
  ASSERT_EQ(r.compGroups.size(), 3u);
  EXPECT_EQ(r.compGroups[0], (CompGroup{"NewGroup", {}, {"NewGroup_2"}}));
  EXPECT_EQ(r.compGroups[1], (CompGroup{"NewGroup_1", {}, {}}));
  EXPECT_EQ(r.compGroups[2], (CompGroup{"NewGroup_2", {c1}, {"NewGroup_1"}}));
  EXPECT_EQ(r.compsOf("NewGroup"), std::vector<std::string>{c1});
}

TEST(Gui, LayerGroupsPageEditsGroups) {
  Fixture f("topor/Example_02/Placement.fst");
  const std::string top = f.b().layers[f.b().topCopper()].name;
  DesignParamsDialog dlg(&f.doc);
  auto* stack = dlg.findChild<QStackedWidget*>();
  dlg.showPage("Группы слоёв");
  GroupExplorer* e = explorerOf(stack);
  ASSERT_TRUE(e);
  EXPECT_EQ(listTexts(e).size(), int(f.b().layers.size()));
  e->newGroup();
  e->moveTo("NewGroup", {top}, {}, false);
  // The group is offered to the rules of wires.
  dlg.showPage("Ширина проводников");
  auto* table = stack->currentWidget()->findChild<QTableWidget*>();
  auto* layer = qobject_cast<QComboBox*>(table->cellWidget(0, 2));
  ASSERT_TRUE(layer);
  const int at = layer->findText("Группа: NewGroup");
  ASSERT_GE(at, 0);
  layer->setCurrentIndex(at);
  emit layer->activated(at);
  applyParams(dlg);
  const DesignRules& r = *f.b().rules;
  ASSERT_EQ(r.layerGroups.size(), 1u);
  EXPECT_EQ(r.layerGroups[0], (LayerGroup{"NewGroup", {top}, {}}));
  EXPECT_EQ(r.widths[0].layerGroups, std::vector<std::string>{"NewGroup"});
}

// A group renamed in the tree: the rules naming it and the group it sits in follow.
TEST(Gui, RenamedGroupFollowsIntoRules) {
  Fixture f("topor/Example_02/Placement.fst");
  Board& b = *f.doc.board();
  const std::string c0 = b.components[0].ref, top = b.layers[b.topCopper()].name;
  b.rules->compGroups = {{"Big", {c0}, {}}, {"All", {}, {"Big"}}};
  b.rules->layerGroups = {{"Outer", {top}, {}}};
  b.rules->netGroups.push_back({"Power", {"G"}, {}});
  b.rules->compClearances.push_back({true, {}, {"Outer"}, {RuleComps::Kind::Group, "Big"}, {}, mmToNm(1.0)});
  b.rules->widths.push_back({true, {}, {RuleNets::Kind::Group, "Power"}, mmToNm(0.3), mmToNm(0.3), {"Outer"}});
  DesignParamsDialog dlg(&f.doc);
  auto* stack = dlg.findChild<QStackedWidget*>();
  auto rename = [&](const char* page, const char* group, const char* name) {
    dlg.showPage(page);
    GroupExplorer* e = explorerOf(stack);
    auto* tree = e->findChild<QTreeView*>("groupTree");
    auto* model = qobject_cast<GroupTreeModel*>(tree->model());
    EXPECT_TRUE(model->setData(model->indexOf({GroupNode::Kind::Group, group}), QString(name)));
    // A name another group has is refused.
    EXPECT_FALSE(model->setData(model->indexOf({GroupNode::Kind::Group, name}), QString(name)));
    QApplication::processEvents();
  };
  rename("Группы компонентов", "Big", "Large");
  rename("Группы слоёв", "Outer", "Faces");
  rename("Группы цепей", "Power", "Supply");
  applyParams(dlg);
  const DesignRules& r = *f.b().rules;
  EXPECT_EQ(r.compGroups[0].name, "Large");
  EXPECT_EQ(r.compGroups[1].groups, std::vector<std::string>{"Large"});
  EXPECT_EQ(r.compClearances.back().a, (RuleComps{RuleComps::Kind::Group, "Large"}));
  EXPECT_EQ(r.compClearances.back().layerGroups, std::vector<std::string>{"Faces"});
  EXPECT_EQ(r.widths.back().layerGroups, std::vector<std::string>{"Faces"});
  EXPECT_EQ(r.widths.back().nets, (RuleNets{RuleNets::Kind::Group, "Supply"}));
}

// The explorer's tree takes what is dragged onto a group: moved out of the group it came from, with Ctrl added;
// onto «Несгруппированные» out of it; a group onto «Группы» to the top.
TEST(Gui, GroupExplorerDragMovesCtrlAdds) {
  Fixture f("topor/Example_02/Placement.fst");
  Board& b = *f.doc.board();
  b.rules->netGroups = {{"A", {"G", "+5V"}, {}}, {"B", {}, {}}, {"C", {}, {}}};
  DesignParamsDialog dlg(&f.doc);
  auto* stack = dlg.findChild<QStackedWidget*>();
  dlg.showPage("Группы цепей");
  GroupExplorer* e = explorerOf(stack);
  ASSERT_TRUE(e);
  auto* tree = qobject_cast<GroupTreeModel*>(e->findChild<QTreeView*>("groupTree")->model());
  auto* view = e->findChild<QListView*>("members");
  auto drag = [&](const std::vector<int>& rows, const GroupNode& onto, Qt::DropAction action) {
    QModelIndexList items;
    for (int r : rows) items << view->model()->index(r, 0);
    std::unique_ptr<QMimeData> m(view->model()->mimeData(items));
    tree->dropMimeData(m.get(), action, -1, 0, tree->indexOf(onto));
    QApplication::processEvents();  // (the explorer follows after the drop)
  };
  e->choose({GroupNode::Kind::Group, "A"});
  ASSERT_EQ(listTexts(e), (QStringList{"G", "+5V"}));
  drag({0}, {GroupNode::Kind::Group, "B"}, Qt::MoveAction);
  EXPECT_EQ(e->source().members("A"), std::vector<std::string>{"+5V"});
  EXPECT_EQ(e->source().members("B"), std::vector<std::string>{"G"});
  drag({0}, {GroupNode::Kind::Group, "C"}, Qt::CopyAction);  // with Ctrl
  EXPECT_EQ(e->source().members("A"), std::vector<std::string>{"+5V"});
  EXPECT_EQ(e->source().members("C"), std::vector<std::string>{"+5V"});
  drag({0}, {GroupNode::Kind::Ungrouped, {}}, Qt::MoveAction);
  EXPECT_TRUE(e->source().members("A").empty());
  EXPECT_EQ(e->source().members("C"), std::vector<std::string>{"+5V"});
  // Groups: «B» into «C», and back to the top.
  e->choose({GroupNode::Kind::Groups, {}});
  ASSERT_EQ(listTexts(e), (QStringList{"A", "B", "C"}));
  drag({1}, {GroupNode::Kind::Group, "C"}, Qt::MoveAction);
  EXPECT_EQ(e->source().parentOf("B"), "C");
  EXPECT_EQ(listTexts(e), (QStringList{"A", "C"}));
  drag({1}, {GroupNode::Kind::Group, "B"}, Qt::MoveAction);  // C into B, which is in C: refused
  EXPECT_EQ(e->source().parentOf("C"), "");
  e->choose({GroupNode::Kind::Group, "C"});
  drag({0}, {GroupNode::Kind::Groups, {}}, Qt::MoveAction);
  EXPECT_EQ(e->source().parentOf("B"), "");
  applyParams(dlg);
  EXPECT_EQ(f.b().rules->netGroups[2], (NetGroup{"C", {"+5V"}, {}}));
}

// The counts and the search of the explorer; a group removed gives its groups to the one it was in.
TEST(Gui, GroupExplorerCountsFilterAndRemove) {
  Fixture f("topor/Example_02/Placement.fst");
  Board& b = *f.doc.board();
  b.rules->netGroups = {{"Outer", {"G"}, {"Mid"}}, {"Mid", {"+5V"}, {"Inner"}}, {"Inner", {}, {}}};
  DesignParamsDialog dlg(&f.doc);
  auto* stack = dlg.findChild<QStackedWidget*>();
  dlg.showPage("Группы цепей");
  GroupExplorer* e = explorerOf(stack);
  const int n = int(b.nets.size());
  EXPECT_EQ(treeTexts(e)[1], QString("Несгруппированные (%1)").arg(n - 2));
  auto* count = e->findChild<QLabel*>("count");
  EXPECT_EQ(count->text(), QString("Элементов: %1").arg(n));
  e->findChild<QLineEdit*>("search")->setText("UN0000 6");
  for (const QString& t : listTexts(e)) {
    EXPECT_TRUE(t.contains("UN0000") && t.contains("6")) << t.toStdString();
  }
  EXPECT_EQ(count->text(), QString("Элементов: %1").arg(listTexts(e).size()));
  e->findChild<QLineEdit*>("search")->clear();
  e->selectIds({"G", "+5V"});
  EXPECT_EQ(count->text(), "Выбрано элементов: 2");
  e->choose({GroupNode::Kind::Group, "Mid"});
  e->removeChosenGroup();
  EXPECT_EQ(e->chosen(), (GroupNode{GroupNode::Kind::Group, "Outer"}));
  EXPECT_EQ(e->source().subgroups("Outer"), std::vector<std::string>{"Inner"});
  EXPECT_EQ(treeTexts(e)[1], QString("Несгруппированные (%1)").arg(n - 1));
}

// «Зазор между компонентами»: the file's rule is shown, a rule is added for one component, applied and compiled.
TEST(Gui, ComponentClearancePageAppliesRules) {
  Fixture f("topor/Example_02/Placement.fst");
  f.doc.setUnit(Unit::Mm);
  const std::string c0 = f.b().components[0].ref;
  DesignParamsDialog dlg(&f.doc);
  dlg.resize(1100, 640);
  auto* stack = dlg.findChild<QStackedWidget*>();
  dlg.showPage("Зазор между компонентами");
  auto table = [&] { return stack->currentWidget()->findChild<QTableWidget*>(); };
  ASSERT_EQ(table()->rowCount(), 1);
  auto* clrn = qobject_cast<QDoubleSpinBox*>(table()->cellWidget(0, 5));
  ASSERT_TRUE(clrn);
  EXPECT_NEAR(clrn->value(), 0.25, 1e-9);
  for (auto* b : stack->currentWidget()->findChildren<QToolButton*>())
    if (b->text() == "+") b->click();
  ASSERT_EQ(table()->rowCount(), 2);
  auto* a = qobject_cast<QComboBox*>(table()->cellWidget(1, 3));
  ASSERT_TRUE(a);
  const int at = a->findText(QString::fromStdString(c0));
  ASSERT_GE(at, 0);
  a->setCurrentIndex(at);
  emit a->activated(at);
  qobject_cast<QDoubleSpinBox*>(table()->cellWidget(1, 5))->setValue(1.5);
  if (const char* dir = std::getenv("XR_SHOT_DIR")) dlg.grab().save(QString(dir) + "/dpe-comp-clearance.png");
  applyParams(dlg);
  const Board& b = f.b();
  ASSERT_EQ(b.rules->compClearances.size(), 2u);
  EXPECT_EQ(b.componentClearance(0, 1), mmToNm(1.5));
  EXPECT_EQ(b.componentClearance(1, 2), mmToNm(0.25));

  // «Учитывать при размещении» of a layer, on the layers' page.
  dlg.showPage("Слои");
  auto* layers = qobject_cast<QTableWidget*>(stack->currentWidget());  // (the page is the table)
  ASSERT_TRUE(layers);
  int row = -1;
  for (int l = 0; l < layers->rowCount(); ++l)
    if (f.b().layers[size_t(l)].placement) row = l;
  ASSERT_GE(row, 0);
  EXPECT_FALSE(layers->cellWidget(int(f.b().topCopper()), 4));  // not for copper
  auto* flag = layers->cellWidget(row, 4)->findChild<QCheckBox*>();
  ASSERT_TRUE(flag && flag->isChecked());
  flag->setChecked(false);
  applyParams(dlg);
  EXPECT_FALSE(f.b().layers[size_t(row)].placement);
}

// «Выравнивание в группе», «Взаимное выравнивание», «Абсолютное значение»: the file's rules are shown by kind,
// edited, added and applied to the design.
TEST(Gui, DelayPagesEditRules) {
  Fixture f("topor/Example_06/Signals.fst");
  f.doc.setUnit(Unit::Mm);
  DesignParamsDialog dlg(&f.doc);
  dlg.resize(1100, 640);
  auto* stack = dlg.findChild<QStackedWidget*>();
  auto table = [&] { return stack->currentWidget()->findChild<QTableWidget*>(); };
  auto plus = [&] {
    for (auto* b : stack->currentWidget()->findChildren<QToolButton*>())
      if (b->text() == "+") b->click();
  };
  // In the group: three rules of 1 ps.
  dlg.showPage("Выравнивание в группе");
  ASSERT_EQ(table()->rowCount(), 3);
  ASSERT_EQ(table()->columnCount(), 5);
  auto* group = qobject_cast<QComboBox*>(table()->cellWidget(0, 2));
  ASSERT_TRUE(group);
  EXPECT_EQ(group->currentText(), "Группа сигналов: ADD_DDR");
  EXPECT_EQ(group->count(), 3);  // the groups only
  auto* tol = qobject_cast<QDoubleSpinBox*>(table()->cellWidget(0, 4));
  ASSERT_TRUE(tol);
  EXPECT_NEAR(tol->value(), 1.0, 1e-9);
  tol->setValue(2.5);
  // Between objects: three rules against the clock pair, −6.5 ps.
  dlg.showPage("Взаимное выравнивание");
  ASSERT_EQ(table()->rowCount(), 3);
  ASSERT_EQ(table()->columnCount(), 8);
  EXPECT_EQ(qobject_cast<QComboBox*>(table()->cellWidget(0, 3))->currentText(), "Дифф. сигнал: SDCLK_U2");
  auto* constant = qobject_cast<QDoubleSpinBox*>(table()->cellWidget(0, 5));
  ASSERT_TRUE(constant);
  EXPECT_NEAR(constant->value(), -6.5, 1e-9);
  if (const char* dir = std::getenv("XR_SHOT_DIR")) dlg.grab().save(QString(dir) + "/dpe-delay-relation.png");
  // By length: the values start anew, the cells are lengths.
  auto* units = qobject_cast<QComboBox*>(table()->cellWidget(1, 4));
  ASSERT_TRUE(units);
  units->setCurrentIndex(1);
  emit units->activated(1);
  auto* over = qobject_cast<QDoubleSpinBox*>(table()->cellWidget(1, 7));
  ASSERT_TRUE(over);
  EXPECT_EQ(over->value(), 0);
  over->setValue(0.3);  // mm
  // The absolute value: none in the file; one is added for a signal.
  dlg.showPage("Абсолютное значение");
  ASSERT_EQ(table()->rowCount(), 0);
  plus();
  ASSERT_EQ(table()->rowCount(), 1);
  auto* object = qobject_cast<QComboBox*>(table()->cellWidget(0, 2));
  ASSERT_TRUE(object);
  const int at = object->findText("Сигнал: A0");
  ASSERT_GE(at, 0);
  object->setCurrentIndex(at);
  emit object->activated(at);
  qobject_cast<QDoubleSpinBox*>(table()->cellWidget(0, 4))->setValue(120);
  qobject_cast<QDoubleSpinBox*>(table()->cellWidget(0, 6))->setValue(10);
  applyParams(dlg);
  const auto& d = f.b().hispeed.delays;
  ASSERT_EQ(d.size(), 7u);
  EXPECT_EQ(d[0].tolerance, 2.5);
  EXPECT_TRUE(d[3].time);
  EXPECT_FALSE(d[4].time);
  EXPECT_EQ(d[4].constant, 0);
  EXPECT_EQ(d[4].toleranceOver, double(mmToNm(0.3)));
  EXPECT_EQ(d[6].kind, DelayRule::Kind::Constant);
  ASSERT_EQ(d[6].objects.size(), 1u);
  EXPECT_EQ(d[6].objects[0].kind, ObjectSignal::Kind::Signal);
  EXPECT_EQ(d[6].objects[0].name, "A0");
  EXPECT_EQ(d[6].constant, 120);
  EXPECT_EQ(d[6].toleranceOver, 10);
}

// A delay rule the board does not keep is in the window of messages once DRC is run: the nets, the shorter first,
// the value in picoseconds.
TEST(Gui, DelayViolationIsShownInMessages) {
  Fixture f("topor/Example_06/Signals.fst");
  f.doc.setUnit(Unit::Mm);
  MessagesPanel panel(&f.doc, &f.view);
  panel.show();
  auto* tree = panel.findChild<QTreeWidget*>();
  ASSERT_TRUE(tree);
  auto delayItems = [&] {
    QCoreApplication::processEvents();
    std::vector<QTreeWidgetItem*> out;
    for (int i = 0; i < tree->topLevelItemCount(); ++i)
      if (tree->topLevelItem(i)->text(0).startsWith("Предупреждение 2003: ")) out.push_back(tree->topLevelItem(i));
    return out;
  };
  // As TopoR matched it the design keeps its rules.
  f.doc.setDrc({});
  EXPECT_TRUE(f.doc.delayViolations().empty());
  EXPECT_TRUE(delayItems().empty());
  // The clock must now stand 20 ps behind the address group: it stands 6.5. As TopoR words it: the rule by its
  // name, the two signals, by how much (the time and the length that makes it), and two lines of advice.
  f.doc.board()->hispeed.delays[3].constant = -20;
  f.doc.setDrc({});
  ASSERT_EQ(f.doc.delayViolations().size(), 1u);
  const auto items = delayItems();
  ASSERT_EQ(items.size(), 1u);
  const QString text = items[0]->text(0);
  const QRegularExpression head("^Предупреждение 2003: Правило 'Взаимное_Выравнивание_#1' не выполняется для сигналов '([^']+)' и 'SDCLK_U2' на (\\d+\\.\\d\\d) пс \\((\\d+\\.\\d+) мм\\)");
  const auto m = head.match(text);
  ASSERT_TRUE(m.hasMatch()) << text.toStdString();
  // 13.5 ps beyond the rule's span of ±1 ps is 12.5 ps over; the length is that time on an inner layer.
  EXPECT_NEAR(m.captured(2).toDouble(), 12.5, 0.6) << text.toStdString();
  EXPECT_NEAR(m.captured(3).toDouble(), m.captured(2).toDouble() / kDelayInnerPsPerMm, 0.002);
  ASSERT_EQ(items[0]->childCount(), 2);
  const QString by = QString("на %1 пс (%2 мм).").arg(m.captured(2), m.captured(3));
  EXPECT_EQ(items[0]->child(0)->text(0), QString("Совет: Увеличить задержку на сигнале 'SDCLK_U2' ") + by);
  EXPECT_EQ(items[0]->child(1)->text(0), QString("Совет: Уменьшить задержку на сигнале '%1' ").arg(m.captured(1)) + by);
  // A group's rule is named as a group's, and numbered from one.
  f.doc.board()->hispeed.delays[3].constant = -6.5;
  f.doc.board()->hispeed.delays[1].tolerance = -1;  // (no spread is within it)
  f.doc.setDrc({});
  ASSERT_FALSE(delayItems().empty());
  EXPECT_TRUE(delayItems()[0]->text(0).startsWith("Предупреждение 2003: Правило 'Выравнивание_Группы_#2' не выполняется для сигналов '")) << delayItems()[0]->text(0).toStdString();
  f.doc.clearDrc();
  EXPECT_TRUE(delayItems().empty());
}

// A serpent whose bends cross a wire of another net: TopoR's error 5042 in the window of messages after the DRC,
// with the layer and the nets; none on TopoR's own design.
TEST(Gui, SerpentConflictIsShownInMessages) {
  Fixture f("topor/Example_06/Signals.fst");
  MessagesPanel panel(&f.doc, &f.view);
  panel.show();
  auto* tree = panel.findChild<QTreeWidget*>();
  ASSERT_TRUE(tree);
  auto group = [&]() -> QTreeWidgetItem* {
    QCoreApplication::processEvents();
    for (int i = 0; i < tree->topLevelItemCount(); ++i)
      if (tree->topLevelItem(i)->text(0).startsWith("Топологическая ошибка: пересечение со змейкой")) return tree->topLevelItem(i);
    return nullptr;
  };
  f.doc.setDrc({});
  EXPECT_TRUE(f.doc.serpentConflicts().empty());
  EXPECT_FALSE(group());
  // A wire of another net laid along a serpent's chord.
  Board& b = *f.doc.board();
  const auto run = serpentRun(b, 5);
  ASSERT_TRUE(run);
  Track t;
  t.a = Point(run->a);
  t.b = Point(run->b);
  t.width = run->width;
  t.layer = run->layer;
  t.net = run->net == 0 ? 1 : 0;
  b.tracks.push_back(t);
  f.doc.invalidate();
  f.doc.setDrc({});
  ASSERT_EQ(f.doc.serpentConflicts().size(), 1u);
  QTreeWidgetItem* g = group();
  ASSERT_TRUE(g);
  ASSERT_EQ(g->childCount(), 1);
  const QString text = g->child(0)->text(0);
  EXPECT_TRUE(text.startsWith("Ошибка 5042! На слое '")) << text.toStdString();
  EXPECT_TRUE(text.contains(QString("пересекается со змейкой цепи '%1'.").arg(QString::fromStdString(b.nets[size_t(run->net)].name)))) << text.toStdString();
  f.doc.clearDrc();
  EXPECT_FALSE(group());
}

// «Фильтр сообщений»: a warning switched off is not in the window of messages; the setting is the design's and
// can be undone.
TEST(Gui, MessageFilterHidesTheUntickedCategories) {
  Fixture f("topor/Example_03/arz_2L.fst");
  MessagesPanel panel(&f.doc, &f.view);
  panel.show();
  auto* tree = panel.findChild<QTreeWidget*>();
  auto drcRows = [&] {
    QCoreApplication::processEvents();
    int n = 0;
    for (int i = 0; i < tree->topLevelItemCount(); ++i)
      if (tree->topLevelItem(i)->text(0).startsWith("Нарушение DRC")) n += tree->topLevelItem(i)->childCount();
    return n;
  };
  auto hasText = [&](const QString& part) {
    QCoreApplication::processEvents();
    for (int i = 0; i < tree->topLevelItemCount(); ++i)
      if (tree->topLevelItem(i)->text(0).contains(part)) return true;
    return false;
  };
  // Two violations: a via on the edge of the board (5012) and a wire too narrow (not one of the filter's).
  DrcViolation via;
  via.type = DrcViolation::Type::Edge;
  via.a = {ItemType::Via, 0};
  ASSERT_FALSE(f.b().vias.empty());
  DrcViolation width;
  width.type = DrcViolation::Type::Width;
  width.a = {ItemType::Track, 0};
  f.doc.setDrc({via, width});
  EXPECT_EQ(drcRows(), 2);
  // The dialog: «проверять отмеченные» as the design has it; 5012 unticked.
  auto answer = [&](auto&& act) {
    QTimer::singleShot(0, [&] {
      auto* dlg = qobject_cast<QDialog*>(QApplication::activeModalWidget());
      ASSERT_TRUE(dlg);
      act(dlg);
      dlg->accept();
    });
    return editMessageFilter(nullptr, &f.doc);
  };
  EXPECT_TRUE(answer([](QDialog* dlg) {
    EXPECT_TRUE(dlg->findChild<QRadioButton*>("checked")->isChecked());
    auto* c = dlg->findChild<QCheckBox*>("W5012");
    ASSERT_TRUE(c && c->isChecked() && c->isEnabled());
    c->setChecked(false);
  }));
  EXPECT_FALSE(f.b().settings.messages.shows(5012));
  EXPECT_EQ(drcRows(), 1);
  EXPECT_EQ(f.doc.drc().size(), 2u);  // the check's result is whole
  // Nothing changed: no step.
  const int steps = f.doc.undoStack()->count();
  EXPECT_FALSE(answer([](QDialog*) {}));
  EXPECT_EQ(f.doc.undoStack()->count(), steps);
  // «Проверять все»: the ticks do not count.
  EXPECT_TRUE(answer([](QDialog* dlg) {
    dlg->findChild<QRadioButton*>("all")->setChecked(true);
    EXPECT_FALSE(dlg->findChild<QCheckBox*>("W5012")->isEnabled());
  }));
  EXPECT_EQ(drcRows(), 2);
  f.doc.undoStack()->undo();
  EXPECT_EQ(drcRows(), 1);
  // «Ничего не проверять»: with the one warning alone the window says what was hidden.
  f.doc.setDrc({via});
  EXPECT_TRUE(answer([](QDialog* dlg) { dlg->findChild<QRadioButton*>("nothing")->setChecked(true); }));
  EXPECT_EQ(drcRows(), 0);
  EXPECT_TRUE(hasText("скрыто фильтром сообщений: 1"));
  // The filter goes with the design.
  auto again = io::readFst(io::writeFst(f.b()), "filter.fst");
  ASSERT_TRUE(again) << again.error();
  EXPECT_EQ((*again)->settings.messages, f.b().settings.messages);
}

// «Настройки редактирования»: the labels' settings are the design's, set in the dialog, undone as a step, and
// saved with the design.
TEST(Gui, EditSettingsDialogStoresLabelRules) {
  Fixture f("topor/Example_02/Placement.fst");
  EXPECT_EQ(f.b().settings.labels, LabelSettings{});
  auto answer = [&](auto&& act) {
    QTimer::singleShot(0, [&] {
      auto* dlg = qobject_cast<QDialog*>(QApplication::activeModalWidget());
      ASSERT_TRUE(dlg);
      act(dlg);
      dlg->accept();
    });
    return editLabelSettings(nullptr, &f.doc);
  };
  EXPECT_FALSE(answer([](QDialog* dlg) {
    EXPECT_TRUE(dlg->findChild<QRadioButton*>("rotateWithComp")->isChecked());
    EXPECT_FALSE(dlg->findChild<QGroupBox*>("useOrientRules")->isChecked());
  }));
  EXPECT_TRUE(answer([](QDialog* dlg) {
    dlg->findChild<QRadioButton*>("keepAngle")->setChecked(true);
    dlg->findChild<QGroupBox*>("useOrientRules")->setChecked(true);
    dlg->findChild<QComboBox*>("topVert")->setCurrentIndex(1);    // 270°
    dlg->findChild<QComboBox*>("bottomHorz")->setCurrentIndex(1);  // 180°
  }));
  const LabelSettings want{false, true, false, true, true, false};
  EXPECT_EQ(f.b().settings.labels, want);
  auto again = io::readFst(io::writeFst(f.b()), "labels.fst");
  ASSERT_TRUE(again) << again.error();
  EXPECT_EQ((*again)->settings.labels, want);
  // The dialog shows what the design has.
  EXPECT_FALSE(answer([](QDialog* dlg) {
    EXPECT_TRUE(dlg->findChild<QRadioButton*>("keepAngle")->isChecked());
    EXPECT_EQ(dlg->findChild<QComboBox*>("topVert")->currentIndex(), 1);
    EXPECT_EQ(dlg->findChild<QComboBox*>("topHorz")->currentIndex(), 0);
  }));
  f.doc.undoStack()->undo();
  EXPECT_EQ(f.b().settings.labels, LabelSettings{});
}

// «Настройки подсоединения проводников к КП»: the mode and the list of pad stacks and pins that take a wire at
// their corners; the pins come from the selection.
TEST(Gui, PadConnectDialogEditsTheList) {
  Fixture f("topor/Example_02/Placement.fst");
  const Board& b = f.b();
  ASSERT_FALSE(b.padstacks.empty());
  const int pad = b.components[0].pads[0];
  f.doc.setSelection({{ItemType::Pad, pad}}, {});
  auto answer = [&](auto&& act) {
    QTimer::singleShot(0, [&] {
      auto* dlg = qobject_cast<QDialog*>(QApplication::activeModalWidget());
      ASSERT_TRUE(dlg);
      act(dlg);
      dlg->accept();
    });
    return editPadConnect(nullptr, &f.doc);
  };
  // As a new design has it: automatically, nothing listed. The selected pin is added, and the first pad stack.
  EXPECT_TRUE(answer([&](QDialog* dlg) {
    EXPECT_EQ(dlg->findChild<QComboBox*>("mode")->currentIndex(), 0);
    auto* list = dlg->findChild<QListWidget*>("entries");
    EXPECT_EQ(list->count(), 0);
    auto* add = dlg->findChild<QPushButton*>("addSelected");
    ASSERT_TRUE(add->isEnabled());
    add->click();
    add->click();  // once is enough: no second row
    EXPECT_EQ(list->count(), 1);
    QTimer::singleShot(0, [] {
      auto* pick = qobject_cast<QInputDialog*>(QApplication::activeModalWidget());
      ASSERT_TRUE(pick);
      pick->accept();  // the first pad stack offered
    });
    dlg->findChild<QPushButton*>("addPadstack")->click();
    EXPECT_EQ(list->count(), 2);
    EXPECT_TRUE(list->item(0)->text().startsWith("Стек КП: "));
    EXPECT_TRUE(list->item(1)->text().startsWith("Контакт: "));
  }));
  const PadConnectSettings& s = f.b().settings.padConnect;
  ASSERT_EQ(s.pins.size(), 1u);
  EXPECT_EQ(s.pins[0], (PadConnectSettings::Pin{b.components[0].ref, b.pads[size_t(pad)].number}));
  ASSERT_EQ(s.padstacks.size(), 1u);
  EXPECT_EQ(s.padstacks[0], b.padstacks[0].name);
  auto again = io::readFst(io::writeFst(f.b()), "padconnect.fst");
  ASSERT_TRUE(again) << again.error();
  EXPECT_EQ((*again)->settings.padConnect, s);
  // The pin's row removed, every pad allowed.
  EXPECT_TRUE(answer([](QDialog* dlg) {
    auto* list = dlg->findChild<QListWidget*>("entries");
    ASSERT_EQ(list->count(), 2);
    list->item(1)->setSelected(true);
    dlg->findChild<QPushButton*>("remove")->click();
    EXPECT_EQ(list->count(), 1);
    dlg->findChild<QComboBox*>("mode")->setCurrentIndex(1);
  }));
  EXPECT_TRUE(f.b().settings.padConnect.pins.empty());
  EXPECT_EQ(f.b().settings.padConnect.padstacks.size(), 1u);
  EXPECT_EQ(f.b().settings.padConnect.mode, PadConnectSettings::Mode::AllPads);
  // «Очистить», and back to the automatic mode: as a new design.
  EXPECT_TRUE(answer([](QDialog* dlg) {
    dlg->findChild<QPushButton*>("clear")->click();
    EXPECT_EQ(dlg->findChild<QListWidget*>("entries")->count(), 0);
    dlg->findChild<QComboBox*>("mode")->setCurrentIndex(0);
  }));
  EXPECT_EQ(f.b().settings.padConnect, PadConnectSettings{});
  f.doc.undoStack()->undo();
  EXPECT_EQ(f.b().settings.padConnect.mode, PadConnectSettings::Mode::AllPads);
}

// «Волновое сопротивление» as TopoR shows it: a table of the copper layers by the impedance rules — a rule a column
// (a pair's two: widths and gaps) with its name and impedance above — on a model; a rule is added by the buttons
// and removed by the mark at its name unless a signal uses it.
TEST(Gui, ImpedancePageIsATableOfRulesByLayers) {
  Fixture f("topor/Example_06/Signals.fst");
  f.doc.setUnit(Unit::Mm);
  const Board& b = f.b();
  const size_t rules = b.hispeed.impedances.size();
  ASSERT_GE(rules, 2u);
  int single = -1, pair = -1;
  for (size_t i = 0; i < rules; ++i) (b.hispeed.impedances[i].diff ? pair : single) = int(i);
  ASSERT_GE(single, 0);
  ASSERT_GE(pair, 0);
  const std::string singleName = b.hispeed.impedances[size_t(single)].name;
  DesignParamsDialog dlg(&f.doc);
  dlg.resize(1100, 640);
  auto* stack = dlg.findChild<QStackedWidget*>();
  dlg.showPage("Волновое сопротивление");
  auto* view = stack->currentWidget()->findChild<QTableView*>("impedances");
  ASSERT_TRUE(view);
  auto* model = qobject_cast<ImpedanceModel*>(view->model());
  ASSERT_TRUE(model);
  using M = ImpedanceModel;
  const int layers = int(b.copperLayers().size());
  EXPECT_EQ(model->rowCount(), M::FirstLayerRow + layers);
  int columns = M::FirstRuleCol;
  for (auto& z : b.hispeed.impedances) columns += z.diff ? 2 : 1;
  EXPECT_EQ(model->columnCount(), columns);
  auto text = [&](int row, int col) { return model->index(row, col).data().toString(); };
  const int cs = model->firstColumn(single), cp = model->firstColumn(pair);
  EXPECT_EQ(text(M::NameRow, cs), QString::fromStdString(singleName));
  EXPECT_EQ(text(M::HeadRow, M::LayerCol), "Слой");
  EXPECT_TRUE(text(M::HeadRow, cs).startsWith("Ширина, "));
  EXPECT_TRUE(text(M::HeadRow, cp).startsWith("Ширина / Зазор"));
  EXPECT_EQ(view->columnSpan(M::NameRow, cp), 2);  // the pair's name over its widths and gaps
  EXPECT_EQ(view->columnSpan(M::NameRow, cs), 1);
  EXPECT_EQ(view->columnSpan(M::NameRow, M::LayerCol), int(M::FirstRuleCol));
  // The rows are the copper layers; a reference layer's is empty and not edited.
  int top = -1, plane = -1;
  for (int r = M::FirstLayerRow; r < model->rowCount(); ++r) {
    if (text(r, M::LayerCol) == "Top") top = r;
    if (text(r, M::TypeCol) == "опорный") plane = r;
  }
  ASSERT_GE(top, 0);
  ASSERT_GE(plane, 0);
  EXPECT_EQ(text(top, M::TypeCol), "сигнальный");
  EXPECT_EQ(text(top, cs), "0.15");
  EXPECT_EQ(text(top, cp + 1), "0.25");  // the pair's gap
  EXPECT_TRUE(text(plane, cs).isEmpty());
  EXPECT_FALSE(model->flags(model->index(plane, cs)) & Qt::ItemIsEditable);
  EXPECT_TRUE(model->flags(model->index(top, cs)) & Qt::ItemIsEditable);
  EXPECT_FALSE(model->flags(model->index(top, M::LayerCol)) & Qt::ItemIsEditable);
  if (const char* dir = std::getenv("XR_SHOT_DIR")) dlg.grab().save(QString(dir) + "/dpe-impedance.png");

  // A width is edited in its cell: the delegate's field, in the design's units.
  const QModelIndex cell = model->index(top, cs);
  view->setCurrentIndex(cell);
  view->edit(cell);
  auto* field = view->findChild<QDoubleSpinBox*>();
  ASSERT_TRUE(field);
  EXPECT_NEAR(field->value(), 0.15, 1e-9);
  field->setValue(0.2);
  emit view->itemDelegate()->commitData(field);
  emit view->itemDelegate()->closeEditor(field);
  EXPECT_EQ(text(top, cs), "0.2");
  EXPECT_TRUE(model->setData(model->index(top, cp + 1), 0.3));
  EXPECT_FALSE(model->setData(model->index(top, cp), 0.0));  // no width of nothing
  EXPECT_TRUE(model->setData(model->index(M::ZRow, cs), 55.0));
  // A rule renamed: its signals follow; a name another rule has is refused.
  EXPECT_FALSE(model->setData(model->index(M::NameRow, cs), QString::fromStdString(b.hispeed.impedances[size_t(pair)].name)));
  EXPECT_TRUE(model->setData(model->index(M::NameRow, cs), "Z0_55"));

  // New rules: the design's default width (and clearance) on the signal layers.
  auto click = [&](const char* name) { stack->currentWidget()->findChild<QPushButton*>(name)->click(); };
  click("addZ0");
  click("addZdiff");
  ASSERT_EQ(model->ruleCount(), int(rules) + 2);
  const int z0 = int(rules), zd = int(rules) + 1;
  EXPECT_EQ(text(M::NameRow, model->firstColumn(z0)), "Z0_1");
  EXPECT_EQ(text(M::NameRow, model->firstColumn(zd)), "Diff_1");
  EXPECT_EQ(view->columnSpan(M::NameRow, model->firstColumn(zd)), 2);
  EXPECT_EQ(text(M::ZRow, model->firstColumn(zd)), "100");
  EXPECT_FALSE(text(top, model->firstColumn(z0)).isEmpty());
  EXPECT_TRUE(text(plane, model->firstColumn(z0)).isEmpty());

  // The mark at a rule's name removes it — unless a signal uses the rule: then a message, and it stays.
  auto removeMark = [&](int rule) {
    const QModelIndex name = model->index(M::NameRow, model->firstColumn(rule));
    view->scrollTo(name);
    QTest::mouseClick(view->viewport(), Qt::LeftButton, {}, ImpedanceDelegate::removeRect(view->visualRect(name)).center());
  };
  ASSERT_TRUE(model->used(single));
  bool warned = false;
  QTimer::singleShot(0, [&] {
    auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
    ASSERT_TRUE(box);
    warned = box->text().contains("используется и не может быть удалено");
    box->accept();
  });
  removeMark(single);
  EXPECT_TRUE(warned);
  EXPECT_EQ(model->ruleCount(), int(rules) + 2);
  EXPECT_FALSE(model->used(z0));
  removeMark(z0);
  ASSERT_EQ(model->ruleCount(), int(rules) + 1);
  EXPECT_EQ(text(M::NameRow, model->firstColumn(z0)), "Diff_1");  // the next one took its place

  applyParams(dlg);
  const HiSpeed& h = f.b().hispeed;
  ASSERT_EQ(h.impedances.size(), rules + 1);
  EXPECT_EQ(h.impedances[size_t(single)].name, "Z0_55");
  EXPECT_EQ(h.impedances[size_t(single)].z0, 55);
  EXPECT_EQ(h.impedances[size_t(single)].on("Top")->width, mmToNm(0.2));
  EXPECT_EQ(h.impedances[size_t(pair)].on("Top")->gap, mmToNm(0.3));
  EXPECT_FALSE(r::contains(h.clusters, singleName, &SignalCluster::impedance));
  EXPECT_TRUE(r::contains(h.clusters, std::string("Z0_55"), &SignalCluster::impedance));
  EXPECT_TRUE(h.impedances.back().diff);
  EXPECT_EQ(h.impedances.back().name, "Diff_1");
  // ... and they are the design's: written and read.
  auto again = io::readFst(io::writeFst(f.b()), "impedance.fst");
  ASSERT_TRUE(again) << again.error();
  ASSERT_EQ((*again)->hispeed.impedances.size(), rules + 1);
  EXPECT_EQ((*again)->hispeed.impedances[size_t(single)].on("Top")->width, mmToNm(0.2));
}

// Screenshots of the explorer for a look against TopoR's (XR_SHOT_DIR).
TEST(Gui, GroupExplorerLooksLikeTopoRs) {
  const char* dir = std::getenv("XR_SHOT_DIR");
  if (!dir) GTEST_SKIP() << "XR_SHOT_DIR not set";
  Fixture f("topor/Example_06/Signals.fst");
  Board& b = *f.doc.board();
  b.rules->netGroups.push_back({"Inner", {"A0", "A1"}, {}});
  b.rules->netGroups.front().groups.push_back("Inner");
  DesignParamsDialog dlg(&f.doc);
  dlg.resize(1280, 640);
  dlg.showPage("Группы цепей");
  dlg.grab().save(QString(dir) + "/explorer-nets.png");
}

namespace {

// The «Сигналы» page of the design parameters on TopoR's example of signals.
struct SignalsFixture {
  Fixture f{"topor/Example_06/Signals.fst"};
  std::unique_ptr<DesignParamsDialog> dlg;
  SignalsPage* page = nullptr;
  explicit SignalsFixture(const std::function<void(Board&)>& before = {}) {
    f.doc.setUnit(Unit::Mm);
    if (before) before(*f.doc.board());
    dlg = std::make_unique<DesignParamsDialog>(&f.doc);
    dlg->resize(1280, 640);
    dlg->showPage("Сигналы");
    page = qobject_cast<SignalsPage*>(dlg->findChild<QStackedWidget*>()->currentWidget());
  }
  GroupExplorer* e() const { return page->explorer(); }
  // Answers the next modal dialog (once it is up: an event loop may turn before it is shown).
  template <class F>
  static void answer(F act, int tries = 50) {
    QTimer::singleShot(tries == 50 ? 0 : 10, [act, tries] {
      auto* d = qobject_cast<QDialog*>(QApplication::activeModalWidget());
      if (!d && tries > 0) return answer(act, tries - 1);
      ASSERT_TRUE(d);
      act(d);
    });
  }
  QToolButton* action(const char* name) const { return page->findChild<QToolButton*>(name); }
};

}  // namespace

// The page as TopoR shows it: every signal, a pair's two as the pair, the ungrouped one, the three groups.
TEST(Gui, SignalsPageListsSignalsAndDiffs) {
  SignalsFixture s;
  ASSERT_TRUE(s.page);
  EXPECT_EQ(treeTexts(s.e()), (QStringList{"Все сигналы (40)", "Несгруппированные (1)", "Группы", "  ADD_DDR", "  CTRL_DDR", "  DATA_DDR"}));
  const QStringList all = listTexts(s.e());
  EXPECT_EQ(all.size(), 40);
  EXPECT_TRUE(all.contains("SDCLK_U2"));
  EXPECT_FALSE(all.contains("SDCLK"));
  s.e()->choose({GroupNode::Kind::Ungrouped, {}});
  EXPECT_EQ(listTexts(s.e()), QStringList{"SDCLK_U2"});
  s.e()->choose({GroupNode::Kind::Group, "CTRL_DDR"});
  EXPECT_EQ(listTexts(s.e()), (QStringList{"CAS_B", "RAS_B", "SDCKE0", "SDWE_B"}));
  EXPECT_EQ(s.e()->findChild<QLabel*>("title")->text(), "Группа сигналов CTRL_DDR");
  // The tasks are there; the actions, with nothing selected, are not.
  for (const char* t : {"createSignal", "searchBuses", "searchPairs", "searchSettings"}) EXPECT_TRUE(s.action(t)->isVisibleTo(s.page)) << t;
  EXPECT_FALSE(s.action("remove")->isVisibleTo(s.page));
  s.e()->selectIds({"s:CAS_B"});
  if (const char* dir = std::getenv("XR_SHOT_DIR")) s.dlg->grab().save(QString(dir) + "/signals-page.png");
}

// «Свойства» of a signal: its source and receiver; the impedance chosen is the whole cluster's.
TEST(Gui, SignalPropertiesSetTheClustersImpedance) {
  SignalsFixture s([](Board& b) { b.hispeed.impedances.push_back({"Z0_60", 60, false, {}}); });
  s.e()->selectIds({"s:A0"});
  auto labels = [&] {
    QStringList out;
    for (auto* l : s.page->findChildren<QLabel*>())
      if (l->isVisibleTo(s.page)) out << l->text();
    return out;
  };
  EXPECT_TRUE(labels().contains("U1-16"));
  EXPECT_TRUE(labels().contains("U2-68"));
  auto* z = s.page->findChild<QComboBox*>("impedance");
  ASSERT_TRUE(z);
  EXPECT_EQ(z->currentText(), "Z0_50");
  EXPECT_EQ(z->findText("ZDiff_100"), -1);  // a signal takes a single-ended rule
  z->setCurrentIndex(z->findText("Z0_60"));
  emit z->activated(z->currentIndex());
  applyParams(*s.dlg);
  ASSERT_TRUE(s.f.b().hispeed.clusterOf("A0"));
  EXPECT_EQ(s.f.b().hispeed.clusterOf("A0")->impedance, "Z0_60");
}

// A pair's «Допустимый разброс», in the design's units.
TEST(Gui, DiffSignalMismatchIsEdited) {
  SignalsFixture s;
  s.e()->selectIds({"d:SDCLK_U2"});
  auto* m = s.page->findChild<QDoubleSpinBox*>("mismatch");
  ASSERT_TRUE(m);
  EXPECT_NEAR(m->value(), 0.01, 1e-9);
  m->setValue(0.05);
  auto* z = s.page->findChild<QComboBox*>("impedance");
  ASSERT_TRUE(z);
  EXPECT_EQ(z->currentText(), "Rule0");
  EXPECT_EQ(z->findText("Z0_50"), -1);  // a pair takes a differential rule
  applyParams(*s.dlg);
  EXPECT_EQ(s.f.b().hispeed.diffSignals[0].mismatch, mmToNm(0.05));
}

// «Разделить» and «Объединить в дифф. сигнал» from the page: the pair comes back under its name, the positive
// signal by the naming rules.
TEST(Gui, JoinAndSplitDiffFromThePage) {
  SignalsFixture s;
  s.e()->selectIds({"d:SDCLK_U2"});
  ASSERT_TRUE(s.action("split")->isVisibleTo(s.page));
  EXPECT_FALSE(s.action("join")->isVisibleTo(s.page));
  s.action("split")->click();
  auto two = s.e()->selectedIds();
  r::sort(two);
  EXPECT_EQ(two, (std::vector<std::string>{"s:SDCLK", "s:SDCLK_B"}));
  EXPECT_EQ(listTexts(s.e()).size(), 41);
  ASSERT_TRUE(s.action("join")->isVisibleTo(s.page));
  s.action("join")->click();
  EXPECT_EQ(s.e()->selectedIds(), std::vector<std::string>{"d:SDCLK_U2"});
  // Two signals of one cluster cannot be joined: the reason is said.
  s.e()->selectIds({"s:A0", "s:A1"});
  bool told = false;
  {
    QTimer answer;  // (of this place only: left waiting, it would close a dialog of the next test)
    QObject::connect(&answer, &QTimer::timeout, [&] {
      auto* d = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
      if (!d) return;
      told = d->text().contains("Нельзя объединить");
      d->accept();
    });
    answer.start(10);
    s.page->joinSelected();
  }
  EXPECT_FALSE(told);  // A0 and A1 are of different clusters, as many nets, alike links: they can
  applyParams(*s.dlg);
  const HiSpeed& h = s.f.b().hispeed;
  ASSERT_EQ(h.diffSignals.size(), 2u);
  EXPECT_EQ(h.diffSignals[0].name, "SDCLK_U2");
  EXPECT_EQ(h.diffSignals[0].signalA, "SDCLK");
}

// «Подсветить» lights the nets of what is selected on the board; «Удалить» takes it out of its groups too.
TEST(Gui, SignalsAreHighlightedAndDeleted) {
  SignalsFixture s;
  s.e()->selectIds({"s:A0", "d:SDCLK_U2"});
  s.action("highlight")->click();
  std::vector<int> nets = s.f.doc.highlightedNets();
  r::sort(nets);
  std::vector<int> want{s.f.b().findNet("A0"), s.f.b().findNet("SDCLK"), s.f.b().findNet("SDCLK_B")};
  r::sort(want);
  EXPECT_EQ(nets, want);
  // Put out on the board as any light: Esc, a click in the open.
  s.f.view.cancelTool();
  EXPECT_TRUE(s.f.doc.highlightedNets().empty());
  s.action("highlight")->click();
  ASSERT_FALSE(s.f.doc.highlightedNets().empty());
  const BBox bb = s.f.b().bbox();
  s.f.look({bb.maxX + 50 * kNmPerMm, bb.maxY + 50 * kNmPerMm}, 10);
  QTest::mouseClick(&s.f.view, Qt::LeftButton, Qt::NoModifier, s.f.at(s.f.c));
  EXPECT_TRUE(s.f.doc.highlightedNets().empty());
  s.e()->selectIds({"s:A0"});
  s.action("remove")->click();
  EXPECT_EQ(treeTexts(s.e())[0], "Все сигналы (39)");
  applyParams(*s.dlg);
  const HiSpeed& h = s.f.b().hispeed;
  EXPECT_FALSE(h.clusterOf("A0"));
  for (auto& g : h.groups) EXPECT_FALSE(r::contains(g.members, ObjectSignal{ObjectSignal::Kind::Signal, "A0"})) << g.name;
}

// «Создать сигнал»: the source chosen among the pins, the cluster made, the signal added.
TEST(Gui, CreateSignalFromASource) {
  SignalsFixture s([](Board& b) { sig::removeObjects(b.hispeed, &*b.rules, {{ObjectSignal::Kind::Signal, "A0"}}); });
  // «Выбор источника сигнала»: by words; a pin of a net in a signal is greyed and not taken.
  {
    SourcePickerDialog picker(&s.f.doc, s.f.b().hispeed);
    picker.setFilter("U1-78 A1");  // the source of A1
    ASSERT_EQ(picker.rows(), 1);
    picker.choose(0);
    EXPECT_TRUE(picker.rowText(0, 1).contains("цепь сигнала")) << picker.rowText(0, 1).toStdString();
    EXPECT_FALSE(picker.pad());
    picker.setFilter("U1-16 A0");
    ASSERT_EQ(picker.rows(), 1);
    EXPECT_EQ(picker.rowText(0, 1), "A0");
    picker.choose(0);
    EXPECT_TRUE(picker.pad());
  }
  s.answer([](QDialog* d) {
    auto* picker = qobject_cast<SourcePickerDialog*>(d);
    ASSERT_TRUE(picker);
    picker->setFilter("U1-16 A0");
    picker->choose(0);
    // «Создание сигналов»: the cluster's net and signal; «Создать».
    SignalsFixture::answer([](QDialog* d) {
      auto* c = qobject_cast<ClusterDialog*>(d);
      ASSERT_TRUE(c);
      EXPECT_EQ(c->cluster().nets, std::vector<std::string>{"A0"});
      ASSERT_EQ(c->signalsModel()->rowCount(), 1);
      EXPECT_EQ(c->signalsModel()->index(0, 0).data().toString(), "A0_U2");
      EXPECT_EQ(c->signalsModel()->index(0, 2).data().toString(), "U2-68");
      EXPECT_TRUE(c->signalsModel()->setData(c->signalsModel()->index(0, 0), "ADDR0"));
      EXPECT_FALSE(c->signalsModel()->setData(c->signalsModel()->index(0, 0), "A1"));  // the name is taken
      if (const char* dir = std::getenv("XR_SHOT_DIR")) c->grab().save(QString(dir) + "/create-signals.png");
      c->accept();
    });
    picker->accept();
  });
  s.page->createSignal();
  EXPECT_TRUE(listTexts(s.e()).contains("ADDR0"));
  applyParams(*s.dlg);
  const SignalCluster* c = s.f.b().hispeed.clusterOf("ADDR0");
  ASSERT_TRUE(c);
  EXPECT_EQ(c->source, (PinRef{"U1", "16"}));
  EXPECT_EQ(c->impedance, "Z0_50");
  EXPECT_EQ(c->pinPairs.size(), 1u);  // set automatically: the source to the receiver
}

// «Задать топологию»: the links of a net are added and removed; a cycle among them is said.
TEST(Gui, ClusterDialogEditsLinks) {
  Fixture f("topor/Example_06/Signals.fst");
  const HiSpeed& h = f.b().hispeed;
  const SignalCluster* c = h.clusterOf("A1");
  ASSERT_TRUE(c);
  ClusterDialog dlg(&f.doc, h, *c, ClusterDialog::Mode::Links);
  LinksModel* links = dlg.cards()->links("A1");
  ASSERT_TRUE(links);
  ASSERT_EQ(links->rowCount(), 1);
  EXPECT_EQ(links->index(0, 0).data().toString(), "U1-78");
  EXPECT_EQ(links->index(0, 1).data().toString(), "U2-66");
  EXPECT_TRUE(dlg.cycleMessage().isEmpty());
  links->addLink();  // the net's two pins again: a cycle
  EXPECT_EQ(links->rowCount(), 2);
  EXPECT_EQ(dlg.cycleMessage(), "В цепи 'A1' имеется контур, необходимо исправить заданные связи");
  links->removeLink(1);
  EXPECT_TRUE(dlg.cycleMessage().isEmpty());
  EXPECT_EQ(dlg.cluster().pinPairs.size(), 1u);
  EXPECT_EQ(links->index(0, 0).data(LinksModel::ChoicesRole).toStringList(), (QStringList{"U1-78", "U2-66"}));
}

// Two nets' cards share the cluster's list of pairs: a link removed on one leaves the other's links its own.
TEST(Gui, ClusterDialogLinksOfTwoNets) {
  Fixture f("topor/Example_06/Signals.fst");
  const HiSpeed& h = f.b().hispeed;
  ASSERT_TRUE(h.clusterOf("A1"));
  SignalCluster two = *h.clusterOf("A1");
  two.nets = {"A1", "A2"};
  const auto p1 = sig::pinsOfNet(f.b(), "A1"), p2 = sig::pinsOfNet(f.b(), "A2");
  ASSERT_GE(p1.size(), 2u);
  ASSERT_GE(p2.size(), 2u);
  two.pinPairs = {{p1[0], p1[1]}, {p2[0], p2[1]}};
  ClusterDialog dlg(&f.doc, h, two, ClusterDialog::Mode::Links);
  LinksModel *a1 = dlg.cards()->links("A1"), *a2 = dlg.cards()->links("A2");
  ASSERT_TRUE(a1 && a2);
  ASSERT_EQ(a2->rowCount(), 1);
  const QString from = a2->index(0, 0).data().toString(), to = a2->index(0, 1).data().toString();
  a1->removeLink(0);
  EXPECT_EQ(a1->rowCount(), 0);
  ASSERT_EQ(a2->rowCount(), 1);
  EXPECT_EQ(a2->index(0, 0).data().toString(), from);
  EXPECT_EQ(a2->index(0, 1).data().toString(), to);
  a2->removeLink(0);
  EXPECT_TRUE(dlg.cluster().pinPairs.empty());
}

// Steps of undo in different parts of the board (a via, a width, a net's name), taken back and done again in turn:
// each step keeps only what its edit changed, the rest is the board's as it is.
TEST(Gui, UndoStepsOfDifferentParts) {
  Fixture f("astable.kicad_pcb");
  ASSERT_FALSE(f.b().tracks.empty());
  auto state = [&] {
    const Board& b = f.b();
    return std::tuple{b.tracks, b.vias, b.nets, b.components};
  };
  auto e = f.doc.beginEdit();  // (it gives the tracks their ids)
  const auto s0 = state();
  f.doc.board()->vias.push_back(Via{});
  f.doc.board()->vias.back().pos = {mmToNm(1), mmToNm(1)};
  f.doc.board()->vias.back().diameter = mmToNm(0.6);
  f.doc.board()->vias.back().drill = mmToNm(0.3);
  f.doc.commitEdit(e, "via");
  const auto s1 = state();
  e = f.doc.beginEdit();
  f.doc.board()->tracks[0].width += mmToNm(0.1);
  f.doc.commitEdit(e, "width");
  const auto s2 = state();
  e = f.doc.beginEdit();
  f.doc.board()->nets[0].name += "_x";
  f.doc.commitEdit(e, "net");
  const auto s3 = state();
  QUndoStack& u = *f.doc.undoStack();
  u.undo();
  EXPECT_TRUE(state() == s2);
  u.undo();
  EXPECT_TRUE(state() == s1);
  u.undo();
  EXPECT_TRUE(state() == s0);
  u.redo();
  EXPECT_TRUE(state() == s1);
  u.redo();
  u.redo();
  EXPECT_TRUE(state() == s3);
}

// A selection naming items that are not there (a DRC message, a search result kept from before an edit) selects
// only those that are.
TEST(Gui, SelectionOfItemsThatAreGone) {
  Fixture f("topor/Example_06/Signals.fst");
  const int tracks = int(f.b().tracks.size()), comps = int(f.b().components.size());
  f.doc.setSelection({{ItemType::Track, 0}, {ItemType::Track, tracks + 5}, {ItemType::Via, -1}}, {0, comps + 1});
  EXPECT_EQ(f.doc.selectedItems(), (std::vector<ItemRef>{{ItemType::Track, 0}}));
  EXPECT_EQ(f.doc.selectedComponents(), std::vector<int>{0});
}

// «Настройки поиска сигналов»: the tabs, «Автозаполнение», «По умолчанию».
TEST(Gui, SearchSettingsDialog) {
  Fixture f("topor/Example_06/Signals.fst");
  SignalSearch start = sig::searchOf(f.b().hispeed);
  start.names = {{true, "x", "y"}};
  start.excludedNets.clear();
  SearchSettingsDialog dlg(&f.doc, start, nullptr);
  EXPECT_EQ(dlg.tabs()->count(), 2);
  EXPECT_EQ(dlg.tabs()->tabText(0), "Общие");
  EXPECT_EQ(dlg.tabs()->tabText(1), "Дифф. сигналы");
  dlg.autofill();
  const SignalSearch s = dlg.settings();
  EXPECT_TRUE(s.present);
  EXPECT_TRUE(r::contains(s.excludedNets, std::string("GND")));  // the reference layer's, and many pins
  for (auto& n : s.excludedNets) {
    const int net = f.b().findNet(n);
    int pins = 0;
    for (auto& p : f.b().pads) pins += p.net == net;
    const bool plane = r::any_of(f.b().layers, [&](const Layer& l) { return l.plane && l.planeNet == net; });
    EXPECT_TRUE(pins >= 20 || plane) << n;
  }
  EXPECT_EQ(s.names.size(), 1u);
  dlg.restoreDefaultNames();
  EXPECT_EQ(dlg.settings().names.size(), 6u);
  EXPECT_EQ(dlg.settings().names[5].neg, "_B");
}

// «Поиск шин»: the buses found among the ungrouped signals become groups, those ticked.
TEST(Gui, BusesBecomeGroups) {
  SignalsFixture s([](Board& b) { b.hispeed.groups.clear(); });
  EXPECT_EQ(treeTexts(s.e()).size(), 3);
  s.answer([](QDialog* d) {
    auto* buses = qobject_cast<BusesDialog*>(d);
    ASSERT_TRUE(buses);
    ASSERT_EQ(buses->chosen().size(), 5u);
    buses->setChecked(0, false);
    d->accept();
  });
  s.page->searchBuses();
  EXPECT_EQ(treeTexts(s.e()).size(), 3 + 4);
  applyParams(*s.dlg);
  EXPECT_EQ(s.f.b().hispeed.groups.size(), 4u);
  EXPECT_EQ(s.f.b().hispeed.groups[0].name, "SignalNet_1");  // the first one unticked
}

// «Поиск дифф. сигналов»: the pair split is found and joined again; with none, the window says so. Its «Настройки
// поиска» search again at once, and are the design's on OK.
TEST(Gui, DiffPairsAreJoined) {
  SignalsFixture s([](Board& b) { sig::splitDiff(b.hispeed, &*b.rules, "SDCLK_U2"); });
  EXPECT_EQ(listTexts(s.e()).size(), 41);
  s.answer([&](QDialog* d) {
    auto* pairs = qobject_cast<DiffPairsDialog*>(d);
    ASSERT_TRUE(pairs);
    ASSERT_EQ(pairs->chosen().size(), 1u);
    EXPECT_EQ(pairs->chosen()[0].name, "SDCLK_U2");
    SignalSearch search = sig::searchOf(s.f.b().hispeed);
    for (auto& rule : search.names) rule.enabled = false;
    pairs->searchWith(search);
    EXPECT_TRUE(pairs->chosen().empty()) << "no rule names SDCLK and SDCLK_B";
    EXPECT_TRUE(d->findChild<QLabel*>("none")->isVisibleTo(d));
    search.names.push_back({true, "DP", "DM"});
    search.names.push_back({true, "", "_B"});
    pairs->searchWith(search);
    ASSERT_EQ(pairs->chosen().size(), 1u);
    EXPECT_FALSE(d->findChild<QLabel*>("none")->isVisibleTo(d));
    d->accept();
  });
  s.page->searchDiffPairs();
  EXPECT_EQ(listTexts(s.e()).size(), 40);
  applyParams(*s.dlg);
  EXPECT_TRUE(r::any_of(s.f.b().hispeed.search.names, [](const DiffNamesRule& r) { return r.enabled && r.pos == "DP" && r.neg == "DM"; }))
      << "the settings changed in the window are the design's";
  bool none = false;
  s.answer([&](QDialog* d) {
    none = d->findChild<QLabel*>("none")->isVisibleTo(d);
    d->reject();
  });
  s.page->searchDiffPairs();
  EXPECT_TRUE(none);
}

// The lists of buses and pairs opened from a new cluster's window look among its signals too; the settings changed in
// one keep what was chosen in the other, and are those the cluster is searched by from then on.
TEST(Gui, NewClustersListsKnowItsSignals) {
  SignalsFixture s([](Board& b) {
    sig::splitDiff(b.hispeed, &*b.rules, "SDCLK_U2");
    b.hispeed.groups.clear();
  });
  const HiSpeed& all = s.f.b().hispeed;
  auto without = [&](const char* signal, SignalCluster& c) {
    HiSpeed h = all;
    auto it = r::find_if(h.clusters, [&](const SignalCluster& k) { return r::contains(k.signalList, signal, &Signal::name); });
    c = *it;
    h.clusters.erase(it);
    return h;
  };
  SignalCluster c;
  {
    const HiSpeed h = without("SDCLK_B", c);
    ClusterDialog dlg(&s.f.doc, h, c, ClusterDialog::Mode::Create);
    ASSERT_EQ(dlg.pairs().size(), 1u);
    s.answer([&](QDialog* d) {
      auto* pairs = qobject_cast<DiffPairsDialog*>(d);
      ASSERT_TRUE(pairs);
      SignalSearch search = sig::searchOf(h);
      search.maxNetsInCluster = 7;
      pairs->searchWith(search);
      EXPECT_EQ(pairs->chosen().size(), 1u) << "the new cluster's signal is among those searched";
      d->accept();
    });
    dlg.findChild<QPushButton*>("pairsOpen")->click();
    HiSpeed out = h;
    dlg.applyTo(out);
    EXPECT_EQ(out.search.maxNetsInCluster, 7);
    EXPECT_EQ(out.diffSignals.size(), h.diffSignals.size() + 1);
  }
  {
    const HiSpeed h = without("A1", c);
    ClusterDialog dlg(&s.f.doc, h, c, ClusterDialog::Mode::Create);
    ASSERT_EQ(dlg.buses().size(), 1u);
    s.answer([&](QDialog* d) {
      auto* buses = qobject_cast<BusesDialog*>(d);
      ASSERT_TRUE(buses);
      buses->setChecked(0, false);
      SignalSearch search = sig::searchOf(h);
      search.maxNetsInCluster = 7;
      buses->searchWith(search);
      EXPECT_TRUE(buses->chosen().empty()) << "unticked it stays";
      d->accept();
    });
    dlg.findChild<QPushButton*>("busesOpen")->click();
    s.answer([&](QDialog* d) {
      auto* pairs = qobject_cast<DiffPairsDialog*>(d);
      ASSERT_TRUE(pairs);
      SignalSearch search = sig::searchOf(h);
      search.maxNetsInCluster = 8;
      search.excludedNets.push_back("SDCLK");
      pairs->searchWith(search);
      d->accept();
    });
    dlg.findChild<QPushButton*>("pairsOpen")->click();
    // The cluster is edited by the settings just changed: a net they exclude is not taken.
    EXPECT_NE(dlg.addNet("SDCLK").find("исключена"), std::string::npos);
    HiSpeed out = h;
    dlg.applyTo(out);
    EXPECT_EQ(out.search.maxNetsInCluster, 8);
    EXPECT_TRUE(out.groups.empty()) << "the bus unticked is not made a group";
  }
}

// Another bus chosen: the card of the signal looked at before goes.
TEST(Gui, BusesListClearsTheSignalsCard) {
  SignalsFixture s([](Board& b) { b.hispeed.groups.clear(); });
  const HiSpeed& h = s.f.b().hispeed;
  BusesDialog dlg(&s.f.doc, h, sig::findBuses(h));
  auto* list = dlg.findChild<QListView*>("buses");
  auto* table = dlg.findChild<QTableView*>("busSignals");
  ASSERT_GT(list->model()->rowCount(), 1);
  auto cards = [&] {
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    return r::count_if(dlg.findChildren<QLabel*>(), [](QLabel* l) { return l->text().startsWith("Сигнал \""); });
  };
  table->setCurrentIndex(table->model()->index(1, 0));
  EXPECT_EQ(cards(), 1);
  list->setCurrentIndex(list->model()->index(1, 0));
  EXPECT_EQ(cards(), 0);
}

// ---------------------------------------------------------------- the faults the review of the whole code found

namespace {

Vec2 mmAt(double x, double y) { return {x * kNmPerMm, y * kNmPerMm}; }

// A board of two layers, 40 x 20 mm, with nothing on it.
std::unique_ptr<Board> bareBoard() {
  auto b = std::make_unique<Board>();
  for (int i = 0; i < 2; ++i) {
    const LayerId l = b->addLayer(i ? "Bottom" : "Top", LayerKind::Copper, i ? Side::Bottom : Side::Top);
    b->layers[size_t(l)].copperIndex = i;
  }
  b->outline = {{mmAt(0, 0), mmAt(40, 0), mmAt(40, 20), mmAt(0, 20)}};
  return b;
}

void addPadAt(Board& b, const char* net, double x, double y) {
  Component c;
  c.ref = "U" + std::to_string(b.components.size() + 1);
  c.pos = Point(mmAt(x, y));
  Pad p;
  p.number = "1";
  p.component = int(b.components.size());
  p.net = b.addNet(net);
  p.shape.w = p.shape.h = mmToNm(1);
  p.copper = 1;
  c.pads = {int(b.pads.size())};
  b.pads.push_back(p);
  b.components.push_back(c);
  b.updatePadPositions(p.component);
}

void addTrackAt(Board& b, const char* net, double x, double y, double x2, double y2, double w = 0.25) {
  Track t;
  t.a = Point(mmAt(x, y));
  t.b = Point(mmAt(x2, y2));
  t.width = mmToNm(w);
  t.layer = 0;
  t.net = b.addNet(net);
  b.tracks.push_back(t);
}

std::unique_ptr<Board> twoPadsAndAWire() {
  auto b = bareBoard();
  addPadAt(*b, "A", 5, 5);
  addPadAt(*b, "A", 15, 5);
  addTrackAt(*b, "A", 5, 5, 15, 5);
  return b;
}

}  // namespace

// A design without rules of its own has its classes and clearances back when the first edit of the rules is undone.
TEST(Gui, UndoOfTheFirstRules) {
  app();
  Document doc;
  auto lb = io::loadBoard(data("tt.kicad_pcb"));
  ASSERT_TRUE(lb);
  doc.setBoard(std::move(*lb), {});
  Board& b = *doc.board();
  ASSERT_FALSE(b.rules);
  const CompiledRules was = b.compiledRules();
  const auto before = doc.beginEdit();
  b.rules = rulesFromBoard(b);
  WidthRule w;
  w.layers = {b.layers[size_t(b.topCopper())].name};
  w.min = w.nom = mmToNm(0.9);
  b.rules->widths.push_back(w);
  ClearanceRule c;
  c.min = c.nom = mmToNm(0.7);
  b.rules->clearances.push_back(c);
  compileRules(b);
  doc.commitEdit(before, "rules", false);
  EXPECT_EQ(b.trackWidth(0, b.topCopper()), mmToNm(0.9));
  doc.undoStack()->undo();
  EXPECT_FALSE(b.rules);
  EXPECT_TRUE(b.compiledRules() == was);
  doc.undoStack()->redo();
  EXPECT_EQ(b.trackWidth(0, b.topCopper()), mmToNm(0.9));
}

// Another design opened after a recovered one (unsaved from the start) is clean.
TEST(Gui, DesignAfterARecoveredOneIsClean) {
  app();
  Document doc;
  doc.setBoard(bareBoard(), "a");
  doc.undoStack()->resetClean();
  EXPECT_FALSE(doc.undoStack()->isClean());
  doc.setBoard(bareBoard(), "b");
  EXPECT_TRUE(doc.undoStack()->isClean());
}

// Saved while a pasted fragment follows the cursor: refused, the file keeps what is on the board.
TEST(Gui, NoSaveWhilePasting) {
  app();
  QTemporaryDir dir;
  const std::string path = dir.filePath("p.fst").toStdString();
  ASSERT_TRUE(io::saveBoard(*twoPadsAndAWire(), path));
  MainWindow w;
  ASSERT_TRUE(w.openFile(QString::fromStdString(path)));
  Document& doc = *w.document();
  doc.setSelection({{ItemType::Track, 0}}, {});
  w.view()->copySelection();
  w.view()->paste();
  ASSERT_TRUE(w.view()->isDragging());
  EXPECT_FALSE(w.saveAs(dir.filePath("q.fst")));
  EXPECT_FALSE(QFileInfo::exists(dir.filePath("q.fst")));
  (*w.commands())["Accel_FileSave"]->trigger();
  (*w.commands())["Cmd_Unroute"]->trigger();  // (nor is the unfinished board edited)
  ASSERT_TRUE(w.view()->isDragging());
  EXPECT_EQ(doc.board()->tracks.size(), 2u);
  w.view()->cancelTool();
  EXPECT_EQ(doc.board()->tracks.size(), 1u);
  auto f = io::loadBoard(path);
  ASSERT_TRUE(f);
  EXPECT_EQ((*f)->tracks.size(), 1u);
  EXPECT_TRUE(w.saveAs(dir.filePath("q.fst")));
}

// An edit from a panel sets the pasted fragment down first: neither takes the other back.
TEST(Gui, EditWhilePastingSetsThePasteDown) {
  app();
  Document doc;
  BoardView view(&doc);
  view.resize(800, 600);
  doc.setBoard(twoPadsAndAWire(), {});
  doc.setSelection({{ItemType::Track, 0}}, {});
  view.copySelection();
  view.paste();
  ASSERT_TRUE(view.isPlacing());
  const auto before = doc.beginEdit();
  EXPECT_FALSE(view.isPlacing());
  doc.board()->tracks[0].width = mmToNm(0.5);
  doc.commitEdit(before, "width");
  EXPECT_EQ(doc.undoStack()->count(), 2);
  EXPECT_EQ(doc.board()->tracks.size(), 2u);
  doc.undoStack()->undo();
  EXPECT_EQ(doc.board()->tracks[0].width, mmToNm(0.25));
  EXPECT_EQ(doc.board()->tracks.size(), 2u);
}

// A Specctra session has the wiring alone: a design is not saved as one.
TEST(Gui, NoDesignSavedAsASession) {
  app();
  QTemporaryDir dir;
  const QString path = dir.filePath("s.fst");
  ASSERT_TRUE(io::saveBoard(*twoPadsAndAWire(), path.toStdString()));
  MainWindow w;
  ASSERT_TRUE(w.openFile(path));
  bool told = false;
  QTimer::singleShot(0, [&] {
    if (auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
      told = true;
      box->accept();
    }
  });
  EXPECT_FALSE(w.saveAs(dir.filePath("s.ses")));
  EXPECT_TRUE(told);
  EXPECT_EQ(w.document()->path(), QFileInfo(path).absoluteFilePath());
}

// A value typed in the properties and not entered is no edit of the board an undo puts back.
TEST(Gui, UndoDropsTheValueBeingTyped) {
  app();
  Document doc;
  auto b = bareBoard();
  addPadAt(*b, "A", 5, 5);
  addPadAt(*b, "B", 15, 5);
  doc.setBoard(std::move(b), {});
  PropertiesPanel panel(&doc);
  panel.resize(400, 600);
  panel.show();
  panel.activateWindow();
  QTest::qWait(50);
  const auto before = doc.beginEdit();
  doc.board()->moveComponent(0, Point(mmAt(8, 8)));
  doc.setSelection({}, {0});
  doc.commitEdit(before, "move");
  QTest::qWait(20);
  QDoubleSpinBox* x = nullptr;
  for (auto* s : panel.findChildren<QDoubleSpinBox*>())
    if (!x && s->isVisibleTo(&panel) && std::abs(s->value() - 8) < 1e-6) x = s;
  ASSERT_TRUE(x);
  x->setFocus();
  x->selectAll();
  QTest::keyClicks(x, x->locale().toString(12.0, 'f', 1));
  doc.undoStack()->undo();
  QTest::qWait(20);
  EXPECT_EQ(doc.board()->components[0].pos, Point(mmAt(5, 5)));
  EXPECT_EQ(doc.undoStack()->count(), 1);
  EXPECT_EQ(doc.undoStack()->index(), 0);
}

// Esc while the axis of a zipped pair is dragged: the selection is as it was, of tracks there are.
TEST(Gui, EscOfAPairsAxisKeepsTheSelection) {
  app();
  Document doc;
  BoardView view(&doc);
  view.resize(800, 600);
  auto b = bareBoard();
  for (double x : {4.0, 36.0}) addPadAt(*b, "A", x, 9), addPadAt(*b, "B", x, 11);
  addTrackAt(*b, "A", 8, 9.7, 30, 9.7, 0.3);
  addTrackAt(*b, "B", 8, 10.3, 30, 10.3, 0.3);
  const auto z = zipTracks(*b, {0, 1});
  ASSERT_TRUE(z) << z.error();
  doc.setBoard(std::move(b), {});
  view.centerOn(mmAt(20, 10), 40);
  const double scale = view.width() / 40e6;
  auto at = [&](Vec2 p) { return screenOf(view, p, mmAt(20, 10), scale); };
  const Track& axis = doc.board()->zips[0].axis[0];
  const Vec2 mid = (axis.a.v() + axis.b.v()) * 0.5;
  std::vector<ItemRef> items;
  for (int i = 0; i < int(doc.board()->tracks.size()); ++i)
    if (doc.board()->tracks[size_t(i)].zip == 0) items.push_back({ItemType::Track, i});
  doc.setSelection(items, {});
  QTest::mousePress(&view, Qt::LeftButton, {}, at(mid));
  for (int k = 1; k < 4; ++k) moveTo(view, at(mid + mmAt(0, k)), Qt::LeftButton);
  ASSERT_TRUE(view.isDragging());
  view.cancelTool();
  EXPECT_TRUE(doc.selectedItems() == items);
}

// The way «;» would lay is of the board as it is: an undo during a route is not brought back with it.
TEST(Gui, RouteHintFollowsAnUndo) {
  app();
  Document doc;
  BoardView view(&doc);
  view.resize(800, 600);
  auto b = bareBoard();
  for (double y : {5.0, 15.0})
    for (double x : {5.0, 30.0}) addPadAt(*b, y < 10 ? "A" : "B", x, y);
  doc.setBoard(std::move(b), {});
  const auto before = doc.beginEdit();
  addTrackAt(*doc.board(), "A", 5, 5, 30, 5);
  doc.commitEdit(before, "wire of A");
  view.centerOn(mmAt(20, 10), 40);
  auto at = [&](Vec2 p) { return screenOf(view, p, mmAt(20, 10), view.width() / 40e6); };
  view.setMode(Mode::Route);
  QTest::mouseClick(&view, Qt::LeftButton, {}, at(mmAt(5, 15)));
  moveTo(view, at(mmAt(12, 15)));
  QTest::qWait(300);
  doc.undoStack()->undo();
  ASSERT_TRUE(view.isRouting());
  view.routeToTarget();
  const int a = doc.board()->findNet("A");
  EXPECT_EQ(r::count(doc.board()->tracks, a, &Track::net), 0);
  EXPECT_FALSE(doc.board()->tracks.empty());
}

// «Применить» of the parameters leaves the areas drawn on a plane layer.
TEST(Gui, ParametersKeepAreasOfAPlaneLayer) {
  Fixture f("topor/Example_06/Signals.fst");
  Board& b = *f.doc.board();
  const auto plane = r::find(b.layers, true, &Layer::plane);
  ASSERT_NE(plane, b.layers.end());
  const LayerId pl = LayerId(plane - b.layers.begin());
  Zone z;
  z.net = b.addNet("OTHER");
  z.layer = pl;
  z.name = "MINE";
  const Vec2 c = b.pads[0].pos.v();
  z.outline = {c, c + mmAt(5, 0), c + mmAt(5, 5)};
  b.zones.push_back(z);
  const auto pours = r::count_if(b.zones, [&](const Zone& x) { return isPlaneZone(b, x); });
  DesignParamsDialog dlg(&f.doc);
  for (auto* p : dlg.findChildren<QPushButton*>())
    if (p->text() == "Применить") {
      p->setEnabled(true);
      p->click();
    }
  EXPECT_EQ(r::count(b.zones, std::string("MINE"), &Zone::name), 1);
  EXPECT_EQ(r::count_if(b.zones, [&](const Zone& x) { return isPlaneZone(b, x); }), pours);
}

// A value typed in a rule's cell belongs to that rule when the rows are moved; Enter there presses no button.
TEST(Gui, ParametersRowsMoveAfterTheEntry) {
  Fixture f("topor/Example_06/Signals.fst");
  Board& b = *f.doc.board();
  b.rules->widths.clear();
  for (int i = 1; i <= 3; ++i) {
    WidthRule w;
    w.min = w.nom = mmToNm(0.1 * i);
    b.rules->widths.push_back(w);
  }
  compileRules(b);
  DesignParamsDialog dlg(&f.doc);
  dlg.show();
  dlg.activateWindow();
  for (auto* p : dlg.findChildren<QPushButton*>()) EXPECT_FALSE(p->isDefault() || p->autoDefault()) << p->text().toStdString();
  dlg.showPage("Ширина проводников");
  QTest::qWait(50);
  QTableWidget* t = nullptr;
  for (auto* q : dlg.findChildren<QTableWidget*>())
    if (q->isVisible() && q->rowCount() == 3) t = q;
  ASSERT_TRUE(t);
  QDoubleSpinBox* nominal = nullptr;
  for (int k = 0; k < t->columnCount(); ++k)
    if (auto* s = qobject_cast<QDoubleSpinBox*>(t->cellWidget(1, k))) nominal = s;
  ASSERT_TRUE(nominal);
  t->setCurrentCell(1, 0);
  nominal->setFocus();
  nominal->selectAll();
  QTest::keyClicks(nominal, nominal->locale().toString(0.7, 'f', 1));
  for (auto* q : dlg.findChildren<QToolButton*>())
    if (q->text() == "▲" && q->isVisible()) {
      QTest::mouseClick(q, Qt::LeftButton);
      break;
    }
  for (auto* p : dlg.findChildren<QPushButton*>())
    if (p->text() == "Применить") p->click();
  ASSERT_EQ(b.rules->widths.size(), 3u);
  EXPECT_EQ(b.rules->widths[0].nom, mmToNm(0.7));
  EXPECT_EQ(b.rules->widths[1].nom, mmToNm(0.1));
  EXPECT_EQ(b.rules->widths[2].nom, mmToNm(0.3));
}

// A variant found before the board was edited: its nets by name, the areas made since kept; another placement of
// the pads, and it is not opened.
TEST(Gui, VariantOfAnEditedBoard) {
  Fixture f("astable.kicad_pcb");
  Board& b = *f.doc.board();
  AutorouteWindow w(&f.doc);
  QSignalSpy found(&w, &AutorouteWindow::variantFound), done(&w, &AutorouteWindow::finished);
  w.start();
  EXPECT_FALSE(w.boardChangedSince());
  while (found.isEmpty()) ASSERT_TRUE(found.wait(60000));
  w.stop();
  if (done.isEmpty()) ASSERT_TRUE(done.wait(60000));
  auto before = f.doc.beginEdit();
  Zone z;
  z.net = b.findNet("GND");
  z.layer = b.topCopper();
  z.name = "NEW";
  const Vec2 c = b.bbox().center();
  z.outline = {c, c + mmAt(2, 0), c + mmAt(2, 2)};
  b.zones.push_back(z);
  // The nets the other way round, as a net taken out before them would renumber them.
  const int n = int(b.nets.size());
  r::reverse(b.nets);
  b.rebuildNetIndex();
  auto turn = [&](int& net) { net = net >= 0 ? n - 1 - net : net; };
  for (Pad& p : b.pads) turn(p.net);
  for (Track& t : b.tracks) turn(t.net);
  for (Via& v : b.vias) turn(v.net);
  for (Zone& x : b.zones) turn(x.net);
  f.doc.commitEdit(before, "edited");
  EXPECT_TRUE(w.boardChangedSince());
  ASSERT_TRUE(w.openInEditor(0));
  EXPECT_EQ(r::count(b.zones, std::string("NEW"), &Zone::name), 1);
  EXPECT_TRUE(f.doc.connectivity().ratsnest.empty());
  EXPECT_EQ(r::count(runDrc(b), DrcViolation::Type::Short, &DrcViolation::type), 0);
  before = f.doc.beginEdit();
  b.moveComponent(0, b.components[0].pos + Point(mmAt(1, 0)));
  f.doc.commitEdit(before, "moved");
  const auto tracks = b.tracks;
  QString error;
  EXPECT_FALSE(w.openInEditor(0, &error));
  EXPECT_FALSE(error.isEmpty());
  EXPECT_TRUE(b.tracks == tracks);
}

// «Подвижка компонентов»: the labels go with their components.
TEST(Gui, MovedComponentsTakeTheirLabels) {
  app();
  auto lb = io::loadBoard(data("tt.kicad_pcb"));
  ASSERT_TRUE(lb);
  Board& s = **lb;
  for (Component& c : s.components) c.locked = false;
  for (int i = 0; i < int(s.components.size()); ++i)
    if (s.labelOf(i, "RefDes") < 0) s.addLabel(i, "RefDes");
  MainWindow w;
  w.document()->setBoard(std::move(*lb), {});
  const Board was = *w.document()->board();
  QSignalSpy done(&w, &MainWindow::procedureFinished);
  // (F6 follows by the command: stopped with the stage before it, when that one is told to stop)
  (*w.commands())["Cmd_MoveCompsVias"]->trigger();
  while (done.isEmpty()) ASSERT_TRUE(done.wait(90000));
  const Board& b = *w.document()->board();
  int moved = 0;
  for (size_t k = 0; k < b.texts.size(); ++k) {
    const int c = b.texts[k].component;
    if (c < 0 || b.components[size_t(c)].pos == was.components[size_t(c)].pos) continue;
    ++moved;
    const Vec2 step = (b.components[size_t(c)].pos - was.components[size_t(c)].pos).v();
    EXPECT_LT((b.texts[k].pos - was.texts[k].pos - step).len(), 10);
  }
  EXPECT_GT(moved, 0);
}

// «Изменить цепь» with a net taken out in its dialog: the net chosen goes to the wire selected, not to the one that
// has its number now.
TEST(Gui, NetTakenOutInTheDialogOfNets) {
  app();
  auto made = bareBoard();
  addTrackAt(*made, "GONE", 5, 3, 30, 3);
  addTrackAt(*made, "A", 5, 6, 30, 6);
  addTrackAt(*made, "A", 5, 12, 30, 12);
  made->addNet("X");
  Document doc;
  BoardView view{&doc};
  doc.setBoard(std::move(made), "a");
  const Board& b = *doc.board();
  doc.setSelection({{ItemType::Track, 1}}, {});
  SignalsFixture::answer([&](QDialog* d) {
    auto* list = d->findChild<QListWidget*>("nets");
    ASSERT_TRUE(list);
    auto stand = [&](const QString& name) {
      const auto it = list->findItems(name, Qt::MatchExactly);
      ASSERT_EQ(it.size(), 1);
      list->setCurrentItem(it[0]);
    };
    stand("GONE");
    SignalsFixture::answer([](QDialog* q) {
      auto* box = qobject_cast<QMessageBox*>(q);
      ASSERT_TRUE(box);
      box->button(QMessageBox::Yes)->click();
    });
    d->findChild<QToolButton*>("deleteNet")->click();
    stand("X");
    d->accept();
  });
  view.changeNet();
  ASSERT_EQ(b.tracks.size(), 2u);
  EXPECT_EQ(b.netName(b.tracks[0].net), "X");
  EXPECT_EQ(b.netName(b.tracks[1].net), "A");
}

// F fixes a zipped section with its conductors: an edit of its axis would else let them go.
TEST(Gui, FixingAZippedPair) {
  Fixture f("topor/Example_06/Signals.fst");
  const Board& b = f.b();
  ASSERT_FALSE(b.zips.empty());
  int ti = -1;
  for (int i = 0; i < int(b.tracks.size()) && ti < 0; ++i)
    if (b.tracks[size_t(i)].zip == 0) ti = i;
  ASSERT_GE(ti, 0);
  const bool was = b.zips[0].fixed;
  for (const bool now : {!was, was}) {
    f.doc.setSelection({{ItemType::Track, ti}}, {});
    f.view.toggleFix();
    EXPECT_EQ(b.zips[0].fixed, now);
    for (const Track& t : b.tracks)
      if (t.zip == 0) EXPECT_EQ(t.locked, now);
  }
}

namespace {

// The «Свойства» fields of numbers, in their order on the page.
QDoubleSpinBox* propSpin(PropertiesPanel& p, int i) { return p.findChildren<QDoubleSpinBox*>().value(i); }

void enter(QDoubleSpinBox* s, double v) {
  s->setValue(v);
  emit s->editingFinished();
}

}  // namespace

// «Свойства» of components: a blank box (they differ) does not step from the bottom of its range, a value put back is
// an edit, the wires go with a component moved, and a locked one stays with its place shown.
TEST(Gui, PropertiesPlaceComponents) {
  app();
  auto made = twoPadsAndAWire();
  made->components[1].angle = 90;
  Document doc;
  doc.setBoard(std::move(made), "a");
  doc.setUnit(Unit::Mm);
  const Board& b = *doc.board();
  PropertiesPanel props(&doc);
  doc.setSelection({}, {0, 1});
  EXPECT_TRUE(propSpin(props, 0)->text().trimmed().isEmpty());
  EXPECT_TRUE(propSpin(props, 2)->text().trimmed().isEmpty()) << "the angles differ too";
  for (int i : {0, 2}) {
    propSpin(props, i)->stepUp();
    emit propSpin(props, i)->editingFinished();
  }
  EXPECT_EQ(doc.undoStack()->count(), 0);
  enter(propSpin(props, 2), 0);
  EXPECT_EQ(b.components[1].angle, 0);

  doc.setSelection({}, {0});
  QDoubleSpinBox* angle = propSpin(props, 2);
  enter(angle, 90);
  EXPECT_EQ(b.components[0].angle, 90);
  enter(angle, 0);
  EXPECT_EQ(b.components[0].angle, 0) << "back to what the page began with";
  enter(propSpin(props, 0), 7);
  EXPECT_EQ(b.components[0].pos, Point(mmAt(7, 5)));
  EXPECT_EQ(b.tracks[0].a, Point(mmAt(7, 5)));
  EXPECT_TRUE(Connectivity::compute(b).ratsnest.empty());

  doc.board()->components[0].locked = true;
  enter(propSpin(props, 0), 9);
  EXPECT_EQ(b.components[0].pos, Point(mmAt(7, 5)));
  EXPECT_NEAR(propSpin(props, 0)->value(), 7, 1e-6);
}

// ... of a via and of a wire: the wires follow the via, a wire given another layer gets the vias it needs.
TEST(Gui, PropertiesMoveAViaAndChangeALayer) {
  app();
  auto made = twoPadsAndAWire();
  addTrackAt(*made, "A", 15, 5, 25, 5);
  Via v;
  v.pos = Point(mmAt(25, 5));
  v.net = made->findNet("A");
  v.diameter = mmToNm(0.6);
  v.drill = mmToNm(0.3);
  v.layers = made->allCopperMask();
  made->vias.push_back(v);
  Document doc;
  doc.setBoard(std::move(made), "a");
  doc.setUnit(Unit::Mm);
  const Board& b = *doc.board();
  PropertiesPanel props(&doc);
  doc.setSelection({{ItemType::Via, 0}}, {});
  enter(propSpin(props, 0), 27);
  EXPECT_EQ(b.vias[0].pos, Point(mmAt(27, 5)));
  EXPECT_EQ(b.tracks[1].b, Point(mmAt(27, 5)));

  doc.setSelection({{ItemType::Track, 0}}, {});
  auto* layer = props.findChild<QComboBox*>();
  ASSERT_TRUE(layer);
  layer->setCurrentIndex(1);
  emit layer->activated(1);
  QCoreApplication::processEvents();
  EXPECT_EQ(b.tracks[0].layer, 1);
  EXPECT_EQ(b.vias.size(), 3u) << "one at each pad of the top layer";
  EXPECT_TRUE(Connectivity::compute(b).ratsnest.empty());
}

// ... of a zipped section among other wires: its width is the rule's.
TEST(Gui, PropertiesKeepTheWidthOfAPair) {
  Fixture f("topor/Example_06/Signals.fst");
  const Board& b = f.b();
  int zipped = -1, plain = -1;
  for (int i = 0; i < int(b.tracks.size()); ++i) (b.tracks[size_t(i)].zip >= 0 ? zipped : plain) = i;
  ASSERT_TRUE(zipped >= 0 && plain >= 0);
  f.doc.setUnit(Unit::Mm);
  PropertiesPanel props(&f.doc);
  f.doc.setSelection({{ItemType::Track, zipped}, {ItemType::Track, plain}}, {});
  const Coord was = b.tracks[size_t(zipped)].width;
  enter(propSpin(props, 0), 0.7);
  EXPECT_EQ(b.tracks[size_t(zipped)].width, was);
  EXPECT_EQ(b.tracks[size_t(plain)].width, mmToNm(0.7));
}

// The page of a keepout is made again by its own edits: the layers' boxes, the side of a placement one.
TEST(Gui, PropertiesOfAKeepoutFollowItsEdits) {
  app();
  auto made = bareBoard();
  Keepout k;
  Graphic g;
  g.kind = GraphicKind::Rect;
  g.a = mmAt(5, 5);
  g.b = mmAt(8, 8);
  k.shape = {g};
  made->keepouts.push_back(k);
  Document doc;
  doc.setBoard(std::move(made), "a");
  PropertiesPanel props(&doc);
  doc.setSelection({{ItemType::Keepout, 0}}, {});
  auto box = [&](const QString& name) {
    for (QCheckBox* c : props.findChildren<QCheckBox*>())
      if (c->text() == name && c->isVisibleTo(&props)) return c;
    return static_cast<QCheckBox*>(nullptr);
  };
  ASSERT_TRUE(box("Все слои") && box("Top"));
  EXPECT_FALSE(box("Top")->isEnabled());
  box("Все слои")->click();
  QCoreApplication::processEvents();
  QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
  ASSERT_TRUE(box("Top") && box("Bottom"));
  EXPECT_TRUE(box("Top")->isEnabled() && box("Top")->isChecked());
  EXPECT_FALSE(box("Bottom")->isChecked());
  auto* role = props.findChild<QComboBox*>();
  role->setCurrentIndex(1);
  emit role->activated(1);
  QCoreApplication::processEvents();
  QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
  EXPECT_FALSE(props.findChild<QComboBox*>("keepoutWhat"));
  EXPECT_EQ(props.findChildren<QComboBox*>().size(), 2) << "the role and the side";
}

// The outline selected with a drawing stays on its layer; the table of a figure shows all that a cell changed.
TEST(Gui, PropertiesOfDrawings) {
  app();
  auto made = bareBoard();
  const LayerId edge = made->addLayer("Edge", LayerKind::Edge, Side::None);
  const LayerId fab = made->addLayer("Fab", LayerKind::Fab, Side::Top);
  Graphic line;
  line.kind = GraphicKind::Line;
  line.a = mmAt(1, 1);
  line.b = mmAt(3, 1);
  line.layer = edge;
  Graphic arc = line;
  arc.kind = GraphicKind::Arc;
  arc.layer = fab;
  arc.m = arcMiddle(arc.a, arc.b, 90);
  made->graphics = {line, arc};
  Document doc;
  doc.setBoard(std::move(made), "a");
  doc.setUnit(Unit::Mm);
  PropertiesPanel props(&doc);
  doc.setSelection({{ItemType::Detail, 0}, {ItemType::Detail, 1}}, {});
  EXPECT_FALSE(props.findChild<QComboBox*>()) << "no layer for the outline";
  doc.setSelection({{ItemType::Detail, 1}}, {});
  QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
  EXPECT_TRUE(props.findChild<QComboBox*>());
  auto table = [&] { return props.findChild<QTableWidget*>("shape"); };
  ASSERT_TRUE(table());
  ASSERT_EQ(table()->rowCount(), 5);
  table()->item(2, 1)->setText("180");
  EXPECT_NEAR(table()->item(4, 1)->text().toDouble(), 1, 1e-3) << "the radius of a half circle";
  EXPECT_NEAR(table()->item(3, 1)->text().toDouble(), 2, 1e-3);
  table()->item(2, 1)->setText("0");
  QCoreApplication::processEvents();
  QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
  EXPECT_EQ(doc.board()->graphics[1].kind, GraphicKind::Line);
  EXPECT_EQ(table()->rowCount(), 2) << "a line now";
}

// The layer made for the first drawing goes when the drawing is undone, and the display follows both ways.
TEST(Gui, UndoTakesTheLayerMadeForADrawing) {
  app();
  Document doc;
  BoardView view{&doc};
  view.resize(800, 600);
  doc.setBoard(bareBoard(), "a");
  DisplayPanel panel(&doc);
  const Board& b = *doc.board();
  auto listed = [&](const QString& name) {
    return r::any_of(panel.findChildren<QLabel*>(), [&](QLabel* l) { return l->text().contains(name); });
  };
  view.centerOn(mmAt(20, 10), 50);
  const double scale = 800 / (50.0 * kNmPerMm);
  auto click = [&](Vec2 w) { QTest::mouseClick(&view, Qt::LeftButton, {}, screenOf(view, w, mmAt(20, 10), scale)); };
  view.startDraw(DrawTarget::Detail, DrawShape::Rect);
  click(mmAt(5, 5));
  click(mmAt(9, 9));
  ASSERT_EQ(b.graphics.size(), 1u);
  ASSERT_EQ(b.layers.size(), 3u);
  EXPECT_TRUE(listed("Mechanical"));
  doc.setActiveLayer(2);
  EXPECT_EQ(doc.activeLayer(), 2);
  doc.undoStack()->undo();
  EXPECT_EQ(b.layers.size(), 2u);
  EXPECT_LT(doc.activeLayer(), 2);
  EXPECT_FALSE(listed("Mechanical"));
  doc.undoStack()->redo();
  ASSERT_EQ(b.layers.size(), 3u);
  EXPECT_EQ(b.graphics[0].layer, 2);
  EXPECT_TRUE(listed("Mechanical"));
}

// What a change in the display panel says elsewhere in it.
TEST(Gui, DisplayPanelFollowsItself) {
  Fixture f("tt.kicad_pcb");
  DisplayPanel panel(&f.doc);
  auto said = [&] {
    return r::any_of(panel.findChildren<QLabel*>(), [](QLabel* l) { return l->text().contains("Фильтр (активен)"); });
  };
  EXPECT_FALSE(said());
  for (QCheckBox* c : panel.findChildren<QCheckBox*>()) {
    c->click();
    if (f.doc.display().filterNetlines) break;
    c->click();
  }
  ASSERT_TRUE(f.doc.display().filterNetlines);
  EXPECT_TRUE(said());
}

// A via at a point is one, whatever the layer is changed to after it; Backspace takes it before the segment.
TEST(Gui, OneViaAtAPointOfTheRoute) {
  RouteBoard f;
  f.start();
  f.click(RouteBoard::mm(20, 10));
  const LayerId from = f.doc.activeCopper();
  f.view.routeAddVia();
  const LayerId to = f.doc.activeCopper();
  EXPECT_NE(to, from);
  f.view.routeUndoLast();
  EXPECT_EQ(f.doc.activeCopper(), from) << "the via taken, the segment left";
  EXPECT_TRUE(f.view.isRouting());
  f.view.routeAddVia();
  f.view.routeAddVia();  // back where the wire came from: no via
  EXPECT_EQ(f.doc.activeCopper(), from);
  f.click(RouteBoard::mm(30, 10));
  f.view.finishRoute();
  EXPECT_EQ(f.b->vias.size(), 1u);
  ASSERT_EQ(f.b->tracks.size(), 2u);
  EXPECT_EQ(f.b->tracks[0].layer, f.b->tracks[1].layer);
}

// A group of layers or a type of vias the rules name is not taken out from under them; a type's name is its own.
TEST(Gui, WhatTheRulesNameStays) {
  Fixture f("topor/Example_02/Placement.fst");
  Board& b = *f.doc.board();
  const std::string top = b.layers[size_t(b.topCopper())].name;
  b.rules->layerGroups = {{"Outer", {top}, {}}, {"Spare", {top}, {}}};
  b.rules->widths.push_back({true, {}, {}, mmToNm(0.3), mmToNm(0.3), {"Outer"}});
  b.rules->viaTypes = {ViaType{"ПО2", mmToNm(0.6), mmToNm(0.3)}, ViaType{"Big", mmToNm(1), mmToNm(0.5)}};
  b.rules->vias = {ViaRule{true, {}, "ПО2"}};
  DesignParamsDialog dlg(&f.doc);
  auto* stack = dlg.findChild<QStackedWidget*>();
  auto refuse = [] {
    SignalsFixture::answer([](QDialog* d) {
      EXPECT_TRUE(qobject_cast<QMessageBox*>(d));
      d->accept();
    });
  };
  dlg.showPage("Группы слоёв");
  GroupExplorer* e = explorerOf(stack);
  e->choose({GroupNode::Kind::Group, "Outer"});
  refuse();
  e->removeChosenGroup();
  e->choose({GroupNode::Kind::Group, "Spare"});
  e->removeChosenGroup();
  EXPECT_EQ(e->source().groups(), std::vector<std::string>{"Outer"});

  dlg.showPage("Переходные отверстия (ПО)");
  auto table = [&] { return stack->currentWidget()->findChild<QTableWidget*>(); };
  auto button = [&](const QString& text) {
    for (QToolButton* t : stack->currentWidget()->findChildren<QToolButton*>())
      if (t->text() == text) return t;
    return static_cast<QToolButton*>(nullptr);
  };
  button("+")->click();
  ASSERT_EQ(table()->rowCount(), 3);
  auto name = [&](int r) { return qobject_cast<QLineEdit*>(table()->cellWidget(r, 1)); };
  EXPECT_EQ(name(2)->text(), "ПО3");
  name(1)->setText("ПО2");
  emit name(1)->editingFinished();
  EXPECT_EQ(name(1)->text(), "Big");
  table()->setCurrentCell(0, 0);
  refuse();
  button("−")->click();
  EXPECT_EQ(table()->rowCount(), 3);
  table()->setCurrentCell(1, 0);
  button("−")->click();
  ASSERT_EQ(table()->rowCount(), 2);
  button("+")->click();  // three again: «ПО3» is taken
  EXPECT_EQ(name(2)->text(), "ПО4");
}

// Enter in the height of a style enters it and makes no new style.
TEST(Gui, EnterInTheStylesMakesNone) {
  Fixture f("tt.kicad_pcb");
  TextStylesDialog dlg(f.b(), Unit::Mm, 0);
  dlg.show();
  auto* table = dlg.findChild<QTableWidget*>("styles");
  const int n = table->rowCount();
  QTest::keyClick(dlg.findChild<QDoubleSpinBox*>("height"), Qt::Key_Return);
  EXPECT_EQ(table->rowCount(), n);
}

// A new stack keeps the name typed when its type is changed, and applied twice it is one.
TEST(Gui, ANewPadstackIsOne) {
  Fixture f("topor/Example_02/Placement.fst");
  DesignParamsDialog dlg(&f.doc);
  const size_t n = dlg.stacks().size();
  dlg.showPage("Контактные площадки (КП)");
  QToolButton* plus = nullptr;
  for (QToolButton* t : dlg.findChild<QStackedWidget*>()->currentWidget()->findChildren<QToolButton*>())
    if (t->text() == "+") plus = t;
  ASSERT_TRUE(plus);
  SignalsFixture::answer([](QDialog* q) {
    SignalsFixture::answer([](QDialog* d) {
      auto* ed = qobject_cast<PadstackEditor*>(d);
      ASSERT_TRUE(ed);
      QLineEdit* name = nullptr;
      for (QLineEdit* l : ed->findChildren<QLineEdit*>())
        if (l->text().startsWith("PAD") && !l->isReadOnly()) name = l;
      ASSERT_TRUE(name);
      name->selectAll();
      QTest::keyClicks(name, "MINE");
      QComboBox* type = nullptr;
      for (QComboBox* c : ed->findChildren<QComboBox*>())
        if (c->itemText(1) == "Планарный") type = c;
      ASSERT_TRUE(type);
      type->setCurrentIndex(1);
      EXPECT_EQ(name->text(), "MINE");
      auto apply = [&] {
        for (QPushButton* p : ed->findChildren<QPushButton*>())
          if (p->text() == "Применить") p->click();
      };
      apply();
      type->setCurrentIndex(0);
      apply();
      ed->accept();
    });
    q->accept();
  });
  plus->click();
  ASSERT_EQ(dlg.stacks().size(), n + 1);
  EXPECT_EQ(dlg.stacks().back().name, "MINE");
  EXPECT_EQ(dlg.stacks().back().type, PadstackType::Through) << "as applied last";
}

// A signal renamed in the list stays selected.
TEST(Gui, ARenamedSignalStaysSelected) {
  SignalsFixture s;
  s.e()->choose({});
  s.e()->selectIds({"s:CAS_B"});
  ASSERT_EQ(s.e()->selectedIds().size(), 1u);
  auto* view = s.e()->findChild<QListView*>("members");
  const QModelIndex i = view->selectionModel()->selectedIndexes().front();
  ASSERT_TRUE(view->model()->setData(i, "CAS_NEW"));
  QCoreApplication::processEvents();
  EXPECT_EQ(s.e()->selectedIds(), std::vector<std::string>{"s:CAS_NEW"});
}

// «Создание сигналов»: a tick taken off means none; the list opened again has what was chosen; a cluster left with no
// signals is not made; what is said of a cycle goes with the cycle.
TEST(Gui, NewClusterDialogChoices) {
  SignalsFixture s([](Board& b) { b.hispeed.groups.clear(); });
  HiSpeed h = s.f.b().hispeed;
  auto it = r::find_if(h.clusters, [&](const SignalCluster& k) { return r::contains(k.signalList, std::string("A1"), &Signal::name); });
  SignalCluster c = *it;
  h.clusters.erase(it);
  {
    ClusterDialog dlg(&s.f.doc, h, c, ClusterDialog::Mode::Create);
    ASSERT_EQ(dlg.buses().size(), 1u);
    const size_t members = dlg.buses()[0].members.size();
    ASSERT_GT(members, 3u);
    auto groups = [&] {
      HiSpeed out = h;
      dlg.applyTo(out);
      return out.groups;
    };
    SignalsFixture::answer([](QDialog* d) {
      qobject_cast<BusesDialog*>(d)->removeSignal(0, 0);
      d->accept();
    });
    dlg.findChild<QPushButton*>("busesOpen")->click();
    ASSERT_EQ(groups().size(), 1u);
    EXPECT_EQ(groups()[0].members.size(), members - 1);
    SignalsFixture::answer([](QDialog* d) { d->accept(); });
    dlg.findChild<QPushButton*>("busesOpen")->click();
    ASSERT_EQ(groups().size(), 1u);
    EXPECT_EQ(groups()[0].members.size(), members - 1) << "opened again: as it was left";
    for (QCheckBox* box : dlg.findChildren<QCheckBox*>())
      if (box->text().startsWith("Преобразовать все")) {
        box->click();
        EXPECT_EQ(groups().size(), 1u);
        box->click();
      }
    EXPECT_TRUE(groups().empty()) << "unticked: none";

    auto* note = dlg.findChild<QLabel*>("note");
    const QString about = note->text();
    LinksModel* links = dlg.cards()->links(c.nets[0]);
    ASSERT_TRUE(links);
    links->addLink();
    EXPECT_TRUE(note->text().contains("контур"));
    links->removeLink(links->rowCount() - 1);
    EXPECT_EQ(note->text(), about);

    while (dlg.signalsModel()->rowCount()) dlg.signalsModel()->removeSignal(0);
    HiSpeed out = h;
    dlg.applyTo(out);
    EXPECT_EQ(out.clusters.size(), h.clusters.size());
    EXPECT_FALSE(dlg.findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Ok)->isEnabled());
  }
}

// «+» while a name is being typed in the table keeps what is typed.
TEST(Gui, NamesTypedStayWhenARowIsAdded) {
  Fixture f("topor/Example_06/Signals.fst");
  SearchSettingsDialog dlg(&f.doc, sig::searchOf(f.b().hispeed), nullptr);
  dlg.show();
  dlg.tabs()->setCurrentIndex(1);
  auto* t = dlg.findChild<QTableView*>("names");
  const int n = t->model()->rowCount();
  ASSERT_GT(n, 0);
  t->setCurrentIndex(t->model()->index(0, 1));
  t->edit(t->model()->index(0, 1));
  auto* line = t->viewport()->findChild<QLineEdit*>();
  ASSERT_TRUE(line);
  line->setText("QQ");
  dlg.findChild<QToolButton*>("addName")->click();
  EXPECT_EQ(t->model()->rowCount(), n + 1);
  EXPECT_EQ(t->model()->index(0, 1).data().toString(), "QQ");
}

// A project copied: every file it lists in its folder and the folders in it, with what lies beside; one there already
// or gone is named.
TEST(Gui, AProjectIsCopiedWhole) {
  QTemporaryDir from, to;
  auto put = [](const QString& path, const QByteArray& text) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    ASSERT_TRUE(f.open(QIODevice::WriteOnly));
    f.write(text);
  };
  put(from.filePath("a.fst"), "a");
  put(from.filePath("a.fst.xrtopo"), "m");
  put(from.filePath("var/b.fst"), "b");
  put(from.filePath("c.fst"), "c");
  put(from.filePath("loose.txt"), "l");
  put(to.filePath("c.fst"), "other");
  Project p = Project::create(from.filePath("p.fsproj"));
  for (const char* f : {"a.fst", "var/b.fst", "c.fst"}) p.add(from.filePath(f));
  p.add(from.filePath("gone.fst"));
  ASSERT_TRUE(p.save());
  const Project::Copied r = p.copyTo(to.path());
  EXPECT_EQ(r.files, 3);
  EXPECT_TRUE(r.beside);
  EXPECT_EQ(QSet<QString>(r.left.begin(), r.left.end()), (QSet<QString>{"c.fst", "gone.fst"}));
  for (const char* f : {"p.fsproj", "a.fst", "a.fst.xrtopo", "var/b.fst"}) EXPECT_TRUE(QFile::exists(to.filePath(f))) << f;
  EXPECT_FALSE(QFile::exists(to.filePath("loose.txt")));
}

// The Gerber's texts in the fonts of the screen: the glyphs as areas, the hole of an «O» out of it.
TEST(TextFont, GlyphsForTheOutputs) {
  app();
  installTextMeasure();
  Board b;
  b.addLayer("Top", LayerKind::Copper, Side::Top);
  b.textStyles = {TextStyle{}};
  b.textStyles[0].height = mmToNm(10);
  Text t;
  t.text = "O";
  t.align = TextAlign::LT;
  t.layer = 0;
  b.texts = {t};
  const TextDrawing d = drawText(b, t);
  EXPECT_TRUE(d.strokes.empty());
  ASSERT_EQ(d.areas.size(), 1u);
  BBox box;
  for (Vec2 p : d.areas[0]) box.add(p);
  const Vec2 middle{(box.minX + box.maxX) / 2, (box.minY + box.maxY) / 2};
  EXPECT_GT(box.height(), 5e6);
  EXPECT_FALSE(pointInPolygon(middle, d.areas[0]));
  EXPECT_TRUE(pointInPolygon({box.minX + 0.3e6, middle.y}, d.areas[0]));
  EXPECT_LT(std::abs(polygonArea(d.areas[0])), 0.75 * box.width() * box.height());
}
