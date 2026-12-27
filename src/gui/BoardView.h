#pragma once
// Interactive board canvas: rendering, zoom/pan, picking, selection (click, frame, cyclic), moving
// fragments with the wires attached to them, editing wires by their markers, manual routing, vias and
// the ruler — with TopoR's mouse conventions.
#include <QElapsedTimer>
#include <QImage>
#include <QOpenGLWidget>
#include <QPainterPath>
#include <QStaticText>
#include <map>
#include <array>
#include <functional>
#include <optional>
#include <unordered_map>
#include <vector>

#include "core/Edit.h"
#include "core/Serpents.h"
#include "core/Swap.h"
#include "gui/Document.h"
#include "gui/gl/Renderer.h"
#include "gui/gl/Scene.h"
#include "router/topo/Freestyle.h"
#include "router/topo/TopoRouter.h"

namespace xr::gui {

enum class Mode { Select, Freestyle, Route, Via, Measure, Draw, Text, Swap };
// Creation tools of the «Вставка» menu: what is drawn and with which figure.
enum class DrawTarget { Board, Keepout, Copper, Detail };
enum class DrawShape { Poly, Rect, Disk, Circle, Line, ArcC, ArcP };
enum class ViaKind { Single, Row, Matrix };
enum class MeasureKind { Points, Objects };
enum class SwapKind { Pins, Gates };
enum class RouteAngle { Free, Deg45, Arc };

// The figure a drawing tool makes of the points clicked so far.
std::vector<Graphic> figureOf(DrawShape shape, const std::vector<Vec2>& pts);

// The board is drawn by the video card (gui/gl): the view keeps its scenes and gives them to the renderer; what is
// in pixels (labels, handles, the selection frame, the ruler) is painted over the frame.
class BoardView : public QOpenGLWidget {
  Q_OBJECT
 public:
  explicit BoardView(Document* doc, QWidget* parent = nullptr);
  ~BoardView() override;

  Mode mode() const { return mode_; }
  RouteAngle routeAngle() const { return angle_; }
  bool ratsnestVisible() const;
  bool onlyActiveLayer() const;
  bool isRouting() const { return route_.on; }
  // The way of the wire being dragged in Freestyle, as it is drawn dashed (empty: no drag, or no way).
  const std::vector<Track>& freestyleWay() const { return fsWay_; }
  int freestyleCastled() const { return fsCastled_; }
  // Frame times of the rendering (xrtopor --render-bench): the whole board and zoomed in (drawn anew), panned (the
  // picture moved), the cursor moved with the ruler (the tools only); `frames` of each, painted at once.
  QString benchmark(int frames);
  // The board's scene is built anew (an edit, the selection, the display settings); update() alone draws the frame
  // from the scene as it is (a pan, a zoom, the tools, the route being laid).
  void refresh();
  void refreshMarks();  // the selection or the DRC's marks changed: their scene alone
  // The frame as drawn, from the framebuffer (QWidget::grab() does not reach it without a window on screen).
  QImage picture();
  // The board's scene as it would be drawn now (the tests look at its records).
  gl::SceneData boardScene() const {
    gl::SceneData s;
    buildBoardScene(s);
    return s;
  }
  bool drawable() const { return glOk_; }  // false: no OpenGL 3.3 context
  // The autorouter's progress shown in place of the board's tracks and vias (null: the board's again).
  void setRouteSketch(std::shared_ptr<const topo::RouteSketch> sketch);
  bool showsRouteSketch() const { return sketch_ != nullptr; }
  // The autoplacement's area, while its window is open: a rectangle the left button sets, moves by its edge or its
  // inside and stretches by its handles (`editable`); nothing else of the board is picked meanwhile. Not valid:
  // none set yet.
  void showPlacementArea(const BBox& area, bool editable);
  void hidePlacementArea();
  bool showsPlacementArea() const { return areaShown_; }

 public slots:
  void setMode(Mode m);
  void startFreestyle(topo::Push push);  // F8 and its sub-modes
  // A creation tool; one object unless Shift is held when it is chosen (TopoR's single-shot tools).
  void startDraw(DrawTarget target, DrawShape shape);
  void startText();
  void startVias(ViaKind kind);  // «Ряд переходов» / «Матрица переходов»: two clicks
  // «Переназначение выводов» / «Переназначение вентилей»: the pins of every group of equivalent ones are filled
  // with the group's colour and lettered; a click picks a pin, a click on another of its group exchanges them.
  void startSwap(SwapKind kind);
  SwapKind swapKind() const { return swapKind_; }
  // The groups shown, the pad's place among them, the pad picked (-1 none), a group's letter and colour.
  const std::vector<SwapGroup>& swapGroups() const { return swapGroups_; }
  int swapPicked() const { return swapPicked_; }
  static QChar swapLetter(int group);
  static QColor swapColor(int group);
  DrawTarget drawTarget() const { return drawTarget_; }
  void finishShape();  // Enter / double click / right click: the polygon or line drawn so far
  void setRouteAngle(RouteAngle a);
  void setRatsnestVisible(bool on);
  void setOnlyActiveLayer(bool on);
  void fitBoard();
  void fitAll();          // board, components and everything drawn
  void centerAtCursor();  // «Перейти в центр»: the point under the cursor becomes the view centre
  void centerOn(Vec2 p, double widthMm = 0);
  void zoomBy(double factor);
  void deleteSelection();
  void rotateSelection(double deg);  // with the attached wires; while dragging, turns the dragged fragment
  void flipSelection(bool vertical);  // S / Y: to the other side, about the vertical / horizontal axis
  void changeLayer();                 // L: a via while routing, the layer menu for the selected wires, the next copper layer active with nothing selected
  void straighten();                  // C
  void unlinkSelection();             // U
  void changeNet();                   // Shift+N
  void invertSelection();
  // Clipboard (wires, vias, copper areas): a paste follows the cursor until a click places it.
  void copySelection();
  void cutSelection();
  void paste();
  void duplicateSelection();
  static bool clipboardEmpty();
  bool isPlacing() const { return placing_; }
  bool isDragging() const { return drag_ != Drag::None; }
  void cancelTool();
  void finishRoute();
  // Via + layer change while routing: to the next copper layer, or the one named. Where a via was just put, only the
  // layer changes; back on the layer the wire came by, the via goes.
  void routeAddVia(std::optional<LayerId> to = {});
  Coord routeWidth() const { return route_.width; }  // the width of the track being laid
  void toggleLayer();      // L: while routing, a via to the next copper layer
  void viaKey();           // V: a via while routing, otherwise the via tool
  void routeUndoLast();    // Backspace: drops the last routed segment (and its via)
  void routeToTarget();    // «;»: the suggested path to the target is laid and the route finished
  void nextTarget();       // Q: the next unconnected object of the net becomes the target
  void selectCopper(int toporIndex);  // 0 = bottom, 1 = top, 2..9 = inner layers (with a via while routing)
  void toggleMetalLayers();           // all copper layers on/off
  void toggleFix();                   // F: lock/unlock the selection
  void toggleFlexFix();               // the flexible fixation of the nets of the selected wires and vias
  void selectAll();
  void cycleSelection();             // X: segment → wire → net
  void selectWire();                 // whole wires (chains up to pads, vias, junctions) of the selected segments
  void selectNet();                  // everything of the selected objects' nets
  void startMeasure(MeasureKind k);  // Ctrl+M: the ruler; Esc returns to the previous mode
  void prevView();                   // Alt+←
  void nextView();                   // Alt+→
  void changeTrackWidth();
  // The differential pairs' zipped sections: zip the selected tracks of a pair, unzip the selected sections,
  // swap their nets.
  void zipSelection();
  // «Преобразовать в змейку»: the selected straight fragment of a wire becomes a serpent; when the selection is of
  // serpents — «Преобразовать в проводник»: they become plain pieces.
  void serpentSelection();
  // The serpents the selected tracks are pieces of (single wires').
  std::vector<int> selectedSerpents() const;
  bool selectionIsSerpents() const;  // every selected track is a piece of a serpent (and something is selected)
  void unzipSelection();
  void swapZipNets();
  std::vector<int> selectedZips() const;
  void recomputeShapes();  // F5: selected (or all) tracks become sketches and are re-realised
  bool recomputeShapesModel(bool editedOnly = false);  // false: stopped by the model's violations  // F5 on the topological model (everything unlocked)

 signals:
  void cursorMoved(Vec2 world);
  void clicked(Vec2 world);  // left button pressed on the board (origin of dx/dy in the status bar)
  void status(const QString& text);
  void modeChanged(Mode m);
  void routeAngleChanged(RouteAngle a);
  void viewChanged();  // ratsnest / only-active-layer toggles
  void contextMenuRequested(QPoint globalPos);  // right click (the object under it is selected first)
  void measured(const QString& text);
  void placementAreaChanged(const xr::BBox& area);  // by the mouse

 protected:
  void initializeGL() override;
  void paintGL() override;
  void mousePressEvent(QMouseEvent*) override;
  void mouseMoveEvent(QMouseEvent*) override;
  void mouseReleaseEvent(QMouseEvent*) override;
  void mouseDoubleClickEvent(QMouseEvent*) override;
  void wheelEvent(QWheelEvent*) override;
  void keyPressEvent(QKeyEvent*) override;
  void resizeEvent(QResizeEvent*) override;

 private:
  // A handle of a selected wire segment or figure (board outline, detail, keepout, unpoured copper area): squares
  // at the vertices drag them, circles at the middles bend.
  struct Marker {
    ItemRef item{ItemType::Track, -1};
    int part = 0;  // a keepout's figure
    enum Kind { End, Middle, Centre } kind = End;  // Centre: an arc's (dragged along the chord's bisector)
    int vertex = 0;  // End: a track's end (0 = a, 1 = b) or a figure's vertex; Middle: a figure's side
    int zip = -1;    // the axis of a zipped section (item unused): End its vertex k, Middle the middle of piece k
    // A serpent's trapezoid (item unused), `vertex`: 0–3 its corners in the order of the heights h1–h4; 4, 5 the
    // middles of the bases of side A and side B; 6, 7 the serpent's start and end (the middles of the lateral sides).
    int serp = -1;
  };
  std::optional<Marker> markerAt(QPointF screen) const;  // markers of the selected objects
  std::vector<Marker> markers() const;
  Vec2 markerPos(const Marker& m) const;
  // The arc a Centre marker is of: its ends and its centre (a track's, a drawn arc's, a polygon's arc side `vertex`).
  std::optional<std::array<Vec2, 3>> markerArc(const Marker& m) const;

  edit::Fragment selectedFragment() const;
  // Moves the selection by an edit::Motion built around its pivot (rotations and flips).
  void transformSelection(double rotate, bool mirror, const QString& title);
  enum class Drag { None, Fragment, Segment, Vertex, Bend, Freestyle, FreestyleWire, AxisPiece, Centre, Serpent };
  void freestyleBy(Vec2 shift, double rotate);  // one Freestyle move of fsTarget_
  topo::FreestyleTarget freestyleTarget() const;  // the selected components and vias
  void startDrag(Drag kind, Vec2 at, std::optional<Marker> marker = {});
  void applyDrag();
  void finishDrag();
  void cancelDrag();
  // The board was replaced: whatever a tool or a drag holds of the old one (indices, snapshots) is forgotten, not
  // applied.
  void dropTools();

  struct Pick {
    std::optional<ItemRef> item;
    int component = -1;
    Vec2 snap;  // pad/via centre or the click point
  };
  QPointF toScreen(Vec2 w) const;
  Vec2 toWorld(QPointF s) const;
  double px(double nm) const { return nm * scale_; }
  Pick pick(QPointF screen) const;
  LayerMask visibleCopper() const;
  bool layerVisible(LayerId l) const;

  // The scenes (BoardScene.cpp): the board in the order it is drawn, the selection and the marks, the tool's work.
  void buildBoardScene(gl::SceneData& out) const;
  void buildHighlightScene(gl::SceneData& out) const;
  void buildOverlayScene(gl::SceneData& out) const;
  void sceneLayer(gl::SceneBuilder& sb, LayerId l) const;
  void sceneTrack(gl::SceneBuilder& sb, const Track& t, const QColor& c) const;
  void sceneFlexFix(gl::SceneBuilder& sb, const Track& t) const;
  void sceneText(gl::SceneBuilder& sb, const Text& t, const QColor& c) const;
  void sceneGraphic(gl::SceneBuilder& sb, const Graphic& g, const QColor& c) const;
  void sceneKeepout(gl::SceneBuilder& sb, const Keepout& k, const QColor& c) const;
  BBox viewBox(double marginPx = 0) const;  // the part of the board in view
  void releaseGl();  // the renderer's objects freed, with the context current
  void frameNow();
  void drawLabels(QPainter& p);
  std::optional<QColor> netColor(int net, bool enabledForKind) const;
  // What every object of a scene asks: the nets' colours by number (by name they were a search of the list for each
  // one), the settings of the wires (by name in a map, a string made for each). Made ready before a scene is built.
  struct SceneLookups {
    quint64 revision = ~quint64(0);
    std::vector<NetColor> colorsFrom;
    std::vector<std::optional<QRgb>> netColors;
    bool thin = false, flexFix = true;
    QColor background;
  };
  mutable SceneLookups lookups_;
  struct LabelPads {
    quint64 revision = ~quint64(0);
    size_t count = 0;
    double largest = 0;  // the largest of the pads' smaller sides, nm
  } labelPads_;
  void prepareScene() const;
  bool componentVisible(int ci) const;
  // A text is shown with «Тексты», a component's label with its component and «Ярлыки» of its kind.
  bool textShown(const Text& t) const;
  Vec2 snapped(Vec2 w) const;  // «Привязка к сетке»
  void pushView();             // records the view for Alt+← / Alt+→
  void selectInFrame(QRectF screenRect, bool crossing, bool add);
  void clickSelect(const Pick& pk, Qt::KeyboardModifiers mods);
  std::vector<ItemRef> wireOf(int track) const;  // the chain of one layer up to a pad, a via or a junction
  void measureClick(const Pick& pk, Vec2 w);
  void drawTools(QPainter& p);  // selection frame, ruler
  void drawDrawing(QPainter& p);  // the figure being drawn
  void drawClick(Vec2 w);
  void createShape(std::vector<Graphic> figure);  // what the drawing tool makes of a finished figure
  bool keepoutVisible(const Keepout& k) const;
  void syncOutline();  // board outline from its drawings, after they changed
  // fn(list, index) on the figure of the dragged marker (edit::editFigure), the outline built again after it.
  void editMarked(const std::function<void(std::vector<Graphic>&, int)>& fn);

  // Routing tool state
  void routeStart(const Pick& pk, Vec2 at);
  void routeAddPoint(Vec2 at, const Pick& pk);
  Vec2 constrained(Vec2 from, Vec2 to) const;
  LayerId nextCopper(LayerId l) const;  // the copper layer after `l`, cyclic; the first for a layer that is no copper
  Vec2 snappedOnLine(Vec2 p, Vec2 dir) const;
  std::optional<Track> makeSegment(Vec2 from, Vec2 to) const;  // honours angle mode (arc)
  double rubberMargin(const Track& t) const;

  // The placement area: which sides the cursor takes at a point (1 left, 2 top, 4 right, 8 bottom; all: it moves).
  int areaSidesAt(QPointF screen) const;
  void areaDrag(Vec2 to);
  void drawPlacementArea(QPainter& p);
  bool areaShown_ = false, areaEditable_ = false;
  BBox area_;
  int areaSides_ = 0;  // being dragged; 0: no drag
  Vec2 areaFrom_;      // of the drag
  BBox areaWas_, areaKept_;  // the rectangle dragged from, the one there was before

  Document* doc_;
  Mode mode_ = Mode::Select;
  RouteAngle angle_ = RouteAngle::Free;
  Vec2 center_;
  double scale_ = 1e-5;  // px per nm
  static constexpr double kMinScale = 1e-7, kMaxScale = 1e-2;
  // The view's centre within ±1 m of the origin (the GPU draws in 32-bit nanometres from it), the scale as the wheel
  // allows. A scale that is not a positive number is left as it was.
  void setView(Vec2 centre, double scale);
  gl::Renderer renderer_;
  std::map<std::pair<int, std::string>, QStaticText> labels_;  // the labels laid out, by font size and text
  mutable std::unordered_map<std::string, QPainterPath> textPaths_;  // a text's outlines in its own frame, by style and text
  gl::SceneData boardScene_, highlightScene_, overlayScene_;
  bool sceneDirty_ = true;  // the board's and the selection's scenes are built anew at the next frame
  bool marksDirty_ = false;  // ... the selection's alone
  std::array<double, 6> keptView_{};  // the view the picture kept by the renderer was drawn for
  bool glOk_ = false;
  QPointF lastMouse_;
  Vec2 cursor_;
  bool panning_ = false;
  // right button: context menu on click, panning on drag
  bool rightDown_ = false, rightMoved_ = false;
  QPointF rightPos_;
  // frame selection (screen coordinates)
  std::optional<QPointF> frameStart_;
  QPointF frameEnd_;
  // X: cyclic selection
  int cycleSeed_ = -1, cycleLevel_ = 0;
  // view history
  struct ViewState {
    Vec2 center;
    double scale;
  };
  std::vector<ViewState> views_;
  int viewPos_ = -1;
  bool autoFit_ = false;  // the board is shown whole until the user changes the view
  QElapsedTimer viewTimer_;
  // ruler
  MeasureKind measureKind_ = MeasureKind::Objects;
  Mode measureReturn_ = Mode::Select;
  std::optional<Vec2> measureA_, measureB_;
  std::optional<ItemRef> measureObjA_;
  // drags: a fragment (selection), one segment (parallel transfer), a vertex or the bend of a segment
  Drag drag_ = Drag::None;
  bool dragMoved_ = false;  // past the threshold: a drag, not a click
  QPointF dragScreen_;
  Vec2 dragStart_;
  // The other ends of the segments a dragged via, lone pad or wire vertex has swallowed on its way, in their order
  // (edit::closedUpEnd): the thing is put on each in turn before it goes on to the cursor.
  std::vector<ItemRef> dragItems_;  // the selection as the drag began: back with it when the drag is dropped
  std::vector<int> dragComps_;
  std::vector<Vec2> dragEaten_;
  // Drags the thing through the swallowed ends and on to `target`: `anchor` says where it stands, `put` moves it
  // to a point; a segment closed up on the way is swallowed. False: it stays on a pad or via it was joined to.
  bool dragSwallowing(Vec2 target, double tol, LayerMask layers, int net, const std::function<Vec2()>& anchor, const std::function<const Shape*()>& copper,
                      const std::function<void(Vec2)>& put);
  edit::Fragment dragFragment_;
  Vec2 dragPivot_;
  double dragRotate_ = 0;
  bool dragMirror_ = false;
  Marker dragMarker_;
  bool dragSymmetric_ = false;  // Shift held: a serpent's trapezoid changed on both sides of the chord
  int dragZip_ = -1, dragPiece_ = -1;  // Drag::AxisPiece: the section and the piece of its axis
  // The tracks of a zipped section (its conductors); the selection made them after its axis was edited.
  std::vector<ItemRef> sectionTracks(int zip) const;
  void selectSection(int zip);
  std::optional<EditSnapshot> dragBefore_;
  std::optional<Pick> pendingClick_;  // press on a selected object: selects it alone if not dragged
  // Clicks at one place go through what lies there, one after another (TopoR: the wire, then the component under
  // it, ...): where the last plain click was, what it and the clicks before it there have taken already (pick()
  // passes those by), and whether the press now down is one more such click.
  QPointF cyclePos_{-1e9, -1e9};
  std::vector<ItemRef> cycleSkipItems_;
  std::vector<int> cycleSkipComps_;
  // What a click looks for besides the index, kept until the board changes (the document's revision) or the layers
  // shown do: the components' frames by their visible drawings, the texts' boxes (laid out with their fonts).
  struct PickCache {
    quint64 revision = ~quint64(0);
    std::vector<char> shown;
    std::vector<BBox> components;
    std::vector<std::array<Vec2, 4>> texts;
  };
  mutable PickCache pickCache_;
  const PickCache& pickCache() const;
  bool cyclePending_ = false;
  void cycleTook(const Pick& pk);
  bool placing_ = false;                // a pasted fragment follows the cursor
  // vias: a single one, or a row / matrix between two clicks
  // the swap tool: the groups of the board as it is, each pad's place, the pad picked first
  SwapKind swapKind_ = SwapKind::Pins;
  std::vector<SwapGroup> swapGroups_;
  std::vector<SwapPlace> swapPlace_;
  int swapPicked_ = -1;
  void swapMarks();              // the groups anew (the mode entered, the board changed)
  int swapPadAt(Vec2 w) const;   // the pad of a group under a point; -1 none
  void swapClick(int pad);
  void drawSwap(QPainter& p);    // the letters
  ViaKind viaKind_ = ViaKind::Single;
  std::optional<Vec2> viaStart_;
  int viaNet_ = kNoNet;
  std::vector<Vec2> viaSites(Vec2 to) const;
  // drawing tools
  DrawTarget drawTarget_ = DrawTarget::Board;
  DrawShape drawShape_ = DrawShape::Poly;
  bool drawSticky_ = false;
  std::vector<Vec2> drawPts_;
  // Freestyle: the board changes step by step (wires re-shaped), so a drag goes on from where it is.
  topo::Push push_ = topo::Push::None;
  // This Freestyle drag went on the live model (its steps moved the model and the board together), or also by the
  // tracks (a turn, pushing), or left the model and the board apart: the model is then stale after it.
  bool fsByModel_ = false;  // the drag moved the model (Freestyle works in it)
  // A wire dragged in Freestyle: the track pressed, the model's wire it is of, and the way through the cursor as it
  // would be laid on release — drawn dashed (empty: there is none).
  int fsWireTrack_ = -1, fsWire_ = -1;
  std::vector<Track> fsWay_;
  bool fsWaySqueezed_ = false;
  int fsCastled_ = 0;  // the wires of other nets that change sides with the dragged one
  void freestyleWireBy();  // the way through the cursor, found anew
  topo::FreestyleTarget fsTarget_;
  Vec2 fsLast_;
  std::optional<EditSnapshot> pasteBefore_;
  // routing (BoardRoute.cpp)
  bool routeFilterSet_ = false;  // the first click of the tool turned «Проводники» on in the selection filter
  std::shared_ptr<const topo::RouteSketch> sketch_;
  const std::vector<Track>& shownTracks() const { return sketch_ ? sketch_->tracks : doc_->board()->tracks; }
  const std::vector<Via>& shownVias() const { return sketch_ ? sketch_->vias : doc_->board()->vias; }
  // Where a route ends on what is not joined yet: the wire `track` (-1: a pad, a via) is split there.
  struct RouteLanding {
    Vec2 at;
    int track = -1;
  };
  // A differential pair laid by hand (TopoR's «Ручная прокладка дифф. пары»): from a pad of a pair's net and its
  // partner, the conductors converge to the clasp the second click places; the pair is laid as one wire (its
  // axis in Route::tracks, as wide as the pair) up to a pad of the pair, where a clasp ends it and the conductors
  // go to that pad and its partner; V: a clasp, two vias, a clasp on the next layer.
  struct PairRoute {
    int pair = -1, netP = kNoNet, netN = kNoNet;
    Coord w = 0, gap = 0;
    bool clasp = false;     // the section's first clasp placed: Route::tracks is its axis from Route::last on
    Vec2 fromP, fromN;      // where the section's conductors start from (the pads, or the vias of a change of layer)
    int pSide = 0;          // the positive conductor's side of the axis, from the first section's start
    struct Section {
      LayerId layer;
      std::vector<Track> axis;
      Vec2 fromP, fromN, toP, toN;
      bool hasTo = false;
      Coord w = 0, gap = 0;  // by the pair's rule on the layer
    };
    std::vector<Section> done;
    std::vector<Via> vias;
  };
  // The route being laid (routeStart sets it, a cancel or another board drops it whole).
  struct Route {
    bool on = false;
    int net = kNoNet;
    LayerId layer = 0;
    Coord width = 0;
    // The width was not the rule's: taken from the track the routing started at, or set by hand (W). It is kept on
    // the next layer too; the rule's width follows the layer only when it is the rule's.
    bool widthOwn = false;
    std::vector<Track> tracks;
    std::vector<Via> vias;
    std::vector<LayerId> viaFrom;  // the layer each via was come to by
    Vec2 last;
    std::optional<Vec2> dir;  // direction of the last segment (for tangent arcs)
    // TopoR's target and suggested path: the nearest point of what the net has not joined yet on the routing layer
    // (a pad, a via, a place on a wire), nearest by the way to it over the model's triangles, and that way
    // (dashed, as it will be laid); none found: a pointer. Q takes the next of the groups not joined.
    std::optional<ItemRef> from;
    int targetIndex = 0;
    std::optional<RouteLanding> target, landing;
    std::vector<Track> moved;  // what finishRoute puts on the board for the tracks, when the wire goes the model's way
    std::vector<Track> hint;
    std::vector<Track> hintBoard;  // the board's tracks with the wires that make room for it moved over («;» lays them)
    PairRoute pair;
  } route_;
  // The width a route starting there continues with: the track's own; at a pad or via, that of the tracks of the net
  // that leave it on the layer, when they are of one width; else the rule's.
  Coord routeWidthAt(const Pick& pk, LayerId layer) const;
  void updateRouteHint();
  bool routeAtVia() const;  // a via was just put where the route stands
  void routeOnLayer(LayerId layer);
  int routeFromCluster() const;
  // The connection under the world point `w`, within a few pixels: a pad's or a via's centre, a wire's end or the
  // nearest point of its line or arc, of the routing layer and not joined to where the route began.
  std::optional<RouteLanding> routeMagnet(Vec2 w) const;
  void routeLand(const RouteLanding& at);  // the last segment to `at`, and the route is finished
  bool routePair_ = false;  // the mode's variant: a differential pair
  void pairStart(const Pick& pk);
  void pairAddPoint(Vec2 at, const Pick& pk);
  void pairAddVia(LayerId to);
  void pairUndoLast();
  void pairFinish(std::optional<std::pair<Vec2, Vec2>> endPads);
  // The pad of the pair's other net next to the item (same component first), its point.
  std::optional<Vec2> partnerOf(ItemRef item, int otherNet) const;
  // A section's conductors (offsetRun of the axis), the stubs from where it starts and ends.
  std::vector<Track> pairCopper(const PairRoute::Section& s) const;

 public:
  void setRoutePair(bool on) { routePair_ = on; }
};

}  // namespace xr::gui
