#include "gui/BoardView.h"

#include "core/ZoneFill.h"
#include "core/DiffPairs.h"
#include "core/Padstack.h"

#include <QApplication>
#include <QKeyEvent>
#include <QMenu>
#include <QSettings>
#include <QMouseEvent>
#include <QPainter>
#include <QFontMetricsF>
#include <QPainterPath>
#include <QStaticText>
#include <QWheelEvent>
#include <algorithm>
#include <bit>
#include <cmath>
#include <map>
#include <numeric>
#include <ranges>
#include <unordered_map>
#include <unordered_set>

#include "core/Parallel.h"
#include "core/Prof.h"
#include "gui/AppSettings.h"
#include "gui/Schemes.h"
#include "gui/SmallDialogs.h"
#include "gui/TextFont.h"
#include "io/BoardIO.h"
#include "router/topo/Optimizer.h"
#include "router/topo/ModelTools.h"
#include "topo/Chains.h"
#include "router/topo/Wires.h"
#include "router/topo/Refine.h"

namespace xr::gui {

BoardView::BoardView(Document* doc, QWidget* parent) : QOpenGLWidget(parent), doc_(doc) {
  QSurfaceFormat fmt = format();
  fmt.setVersion(3, 3);
  fmt.setProfile(QSurfaceFormat::CoreProfile);
  fmt.setSamples(4);  // the fills' edges; the strokes' are found in their shaders
  fmt.setStencilBufferSize(8);
  setFormat(fmt);
  setMouseTracking(true);
  setFocusPolicy(Qt::StrongFocus);
  setAutoFillBackground(false);
  connect(doc_, &Document::boardReplaced, this, [this] {
    dropTools();
    views_.clear();
    viewPos_ = -1;
    viewTimer_.invalidate();
    cycleSeed_ = -1;
    fitBoard();
    autoFit_ = true;
    refresh();  // (a view's change alone draws the scene it has: this one is of another board)
  });
  connect(doc_, &Document::boardChanged, this, [this] {
    // An undo, or an edit from elsewhere, may take away the item a route goes from.
    if (route_.on && route_.from && (!doc_->itemExists(*route_.from) || itemNet(*doc_->board(), *route_.from) != route_.net)) cancelTool();
    // ... and the way shown to the target (with the wires that make room for it) is of the board as it was.
    if (route_.on) updateRouteHint();
    if (mode_ == Mode::Swap) swapMarks();  // (pads and their nets may be other)
    if (measureObjA_ && !measureB_) {  // (the object measured from may be another under its number)
      measureObjA_.reset();
      measureA_.reset();
    }
    refresh();
  });
  // An edit from elsewhere (a panel, the messages) while a pasted fragment follows the cursor: it is set down first,
  // or the next move of the mouse would take the edit back.
  connect(doc_, &Document::aboutToEdit, this, [this] {
    if (placing_) finishDrag();
  });
  // The selection and the DRC's marks are a scene of their own: the board's stays as it is.
  connect(doc_, &Document::selectionChanged, this, &BoardView::refreshMarks);
  connect(doc_, &Document::highlightChanged, this, &BoardView::refreshMarks);
  connect(doc_, &Document::appearanceChanged, this, qOverload<>(&QWidget::update));
  connect(doc_, &Document::layersChanged, this, [this] {
    // The 45° routing mode follows «Привязка к углу» of the display settings.
    if (doc_->hasBoard() && doc_->display().snapToAngle != (angle_ == RouteAngle::Deg45))
      setRouteAngle(doc_->display().snapToAngle ? RouteAngle::Deg45 : RouteAngle::Free);
    emit viewChanged();
    refresh();
  });
  connect(doc_, &Document::drcChanged, this, &BoardView::refreshMarks);
}

// ---------------------------------------------------------------- view transform

QPointF BoardView::toScreen(Vec2 w) const {
  return {(w.x - center_.x) * scale_ + width() / 2.0, (w.y - center_.y) * scale_ + height() / 2.0};
}

Vec2 BoardView::toWorld(QPointF s) const {
  return {(s.x() - width() / 2.0) / scale_ + center_.x, (s.y() - height() / 2.0) / scale_ + center_.y};
}

void BoardView::fitBoard() {
  if (!doc_->hasBoard()) { refresh(); return; }
  pushView();
  BBox bb = doc_->board()->bbox();
  if (!bb.valid()) { setView({}, 1e-5); refresh(); return; }
  bb = bb.inflated(2 * kNmPerMm);
  setView(bb.center(), std::min(width() / bb.width(), height() / bb.height()));
  update();
}

void BoardView::setView(Vec2 centre, double scale) {
  constexpr double kReach = 1e9;
  center_ = {std::clamp(centre.x, -kReach, kReach), std::clamp(centre.y, -kReach, kReach)};
  if (std::isfinite(scale) && scale > 0) scale_ = std::clamp(scale, kMinScale, kMaxScale);
}

void BoardView::fitAll() {
  if (!doc_->hasBoard()) return;
  pushView();
  const Board& b = *doc_->board();
  BBox bb = b.bbox();
  for (auto& t : b.tracks) {
    bb.add(t.a.v());
    bb.add(t.b.v());
  }
  for (auto& v : b.vias) bb.add(v.pos.v());
  for (auto& g : b.graphics) bb.add(g.bbox());
  for (const Pad& p : b.pads) bb.add(p.shapeGeom().bbox());  // (those beside the board too)
  for (const Component& c : b.components)
    for (const Graphic& g : c.graphics) bb.add(g.bbox());
  if (areaShown_ && area_.valid()) bb.add(area_);
  if (!bb.valid()) return;
  bb = bb.inflated(2 * kNmPerMm);
  setView(bb.center(), std::min(width() / bb.width(), height() / bb.height()));
  update();
}

QString BoardView::benchmark(int frames) {
  QString out;
  makeCurrent();
  out += QString("renderer: %1\n").arg(reinterpret_cast<const char*>(context()->functions()->glGetString(GL_RENDERER)));
  doneCurrent();
  // `whole`: the step's own work (the edit of a drag) is timed with the frame.
  auto series = [&](const QString& name, const std::function<void(int)>& step, bool whole = false) {
    std::vector<double> ms;
    for (int i = 0; i < frames; ++i) {
      QElapsedTimer t;
      if (whole) t.start();
      step(i);
      if (!whole) t.start();
      frameNow();
      ms.push_back(double(t.nsecsElapsed()) / 1e6);
    }
    r::sort(ms);
    double sum = 0;
    for (double m : ms) sum += m;
    out += QString("%1: mean %2 ms, median %3, max %4\n")
               .arg(name, -10)
               .arg(sum / double(ms.size()), 0, 'f', 2)
               .arg(ms[ms.size() / 2], 0, 'f', 2)
               .arg(ms.back(), 0, 'f', 2);
  };
  const int transparencyWas = AppSettings::copperTransparency();
  for (int transparency : {0, 65}) {  // «Прозрачность меди»: each copper layer drawn apart and laid over the others
    AppSettings::setCopperTransparency(transparency);
    const QString tag = transparency ? QString("/t%1").arg(transparency) : QString();
    fitAll();
    series("whole" + tag, [&](int) { sceneDirty_ = true; });
    const Vec2 c0 = center_;
    const double s0 = scale_;
    // The wheel turned: the scale changes about the middle, a step in and a step out.
    series("wheel" + tag, [&](int i) {
      QWheelEvent wheel(QPointF(width() / 2.0, height() / 2.0), mapToGlobal(QPointF(width() / 2.0, height() / 2.0)), {}, QPoint(0, i % 2 ? -120 : 120),
                        Qt::NoButton, {}, Qt::NoScrollPhase, false);
      QCoreApplication::sendEvent(this, &wheel);
    }, true);
    center_ = c0;
    scale_ = s0 * 4;
    series("zoom4" + tag, [&](int) { sceneDirty_ = true; });
    series("pan" + tag, [&](int i) { center_ = c0 + Vec2{double(i % 25) * 20 / scale_, double(i % 25) * 7 / scale_}; });
    center_ = c0;
    // A component dragged: the press on the one nearest the middle of the view, then the moves — the edit and the
    // frame of each.
    setMode(Mode::Select);
    doc_->clearSelection();
    int nearest = -1;
    {
      const Board& b = *doc_->board();
      for (int ci = 0; ci < int(b.components.size()); ++ci)
        if (nearest < 0 || (b.components[size_t(ci)].pos.v() - c0).len2() < (b.components[size_t(nearest)].pos.v() - c0).len2()) nearest = ci;
    }
    if (nearest >= 0) {
      const QPointF at = toScreen(doc_->board()->components[size_t(nearest)].pos.v());
      QMouseEvent press(QEvent::MouseButtonPress, at, mapToGlobal(at), Qt::LeftButton, Qt::LeftButton, {});
      QCoreApplication::sendEvent(this, &press);
      series("drag" + tag, [&](int i) {
        const QPointF to = at + QPointF(double(i % 12 + 2) * 4, double(i % 7 + 2) * 3);
        QMouseEvent move(QEvent::MouseMove, to, mapToGlobal(to), Qt::NoButton, Qt::LeftButton, {});
        QCoreApplication::sendEvent(this, &move);
      }, true);
      QKeyEvent esc(QEvent::KeyPress, Qt::Key_Escape, {});
      QCoreApplication::sendEvent(this, &esc);
      QMouseEvent release(QEvent::MouseButtonRelease, at, mapToGlobal(at), Qt::LeftButton, {}, {});
      QCoreApplication::sendEvent(this, &release);
      if (doc_->undoStack()->canUndo()) doc_->undoStack()->undo();
    }
    if (transparency) continue;
    setMode(Mode::Measure);
    const QPointF mid(width() / 2.0, height() / 2.0);
    QMouseEvent press(QEvent::MouseButtonPress, mid, mapToGlobal(mid), Qt::LeftButton, Qt::LeftButton, {});
    QMouseEvent release(QEvent::MouseButtonRelease, mid, mapToGlobal(mid), Qt::LeftButton, {}, {});
    QCoreApplication::sendEvent(this, &press);
    QCoreApplication::sendEvent(this, &release);
    series("cursor", [&](int i) {
      const QPointF at = mid + QPointF(double(i % 25) * 7, double(i % 7) * 5);
      QMouseEvent move(QEvent::MouseMove, at, mapToGlobal(at), Qt::NoButton, {}, {});
      QCoreApplication::sendEvent(this, &move);
    });
    setMode(Mode::Select);
  }
  AppSettings::setCopperTransparency(transparencyWas);
  Prof::get().report("render");
  return out;
}

void BoardView::centerAtCursor() {
  pushView();
  setView(cursor_, scale_);
  update();
}

void BoardView::centerOn(Vec2 p, double widthMm) {
  pushView();
  setView(p, widthMm > 0 ? width() / (widthMm * kNmPerMm) : scale_);
  update();
}

void BoardView::zoomBy(double factor) {
  pushView();
  setView(center_, scale_ * factor);
  update();
}

void BoardView::resizeEvent(QResizeEvent* e) {
  QOpenGLWidget::resizeEvent(e);
  if (autoFit_ && doc_->hasBoard()) {
    BBox bb = doc_->board()->bbox();
    if (bb.valid()) {
      bb = bb.inflated(2 * kNmPerMm);
      setView(bb.center(), std::min(width() / bb.width(), height() / bb.height()));
    }
  }
  update();
}

// ---------------------------------------------------------------- layers (picking and selecting: BoardPick.cpp)

bool BoardView::ratsnestVisible() const { return doc_->hasBoard() && doc_->display().flag("showNetLines"); }
bool BoardView::onlyActiveLayer() const { return doc_->hasBoard() && doc_->display().flag("showActiveLayerOnly", false); }

Vec2 BoardView::snapped(Vec2 w) const {
  if (!doc_->hasBoard() || !doc_->display().alignToGrid) return w;
  const DisplayControl& d = doc_->display();
  return {std::round(w.x / d.gridX) * d.gridX, std::round(w.y / d.gridY) * d.gridY};
}

// ---------------------------------------------------------------- painting

// Boxes that surely hold what is drawn of an item (for skipping what lies outside the part drawn).
static BBox around(Vec2 c, double h) { return {c.x - h, c.y - h, c.x + h, c.y + h}; }
static BBox padBox(const Pad& p) {
  double h = std::max<double>(std::max(p.shape.w, p.shape.h), p.drill);
  for (Vec2 q : p.shape.poly) h = std::max(h, 2 * std::max(std::abs(q.x), std::abs(q.y)));
  return around(p.pos.v(), h);  // (twice the half size: a pad's shape on another layer may be larger)
}

// The board's scenes are in nanometres: a change of the view (pan, zoom, fit, size) is update() alone, the scenes as
// they are drawn anew where it puts them. refresh() is for a change of what is drawn.
void BoardView::refresh() {
  sceneDirty_ = true;
  update();
}

void BoardView::refreshMarks() {
  marksDirty_ = true;
  update();
}

BBox BoardView::viewBox(double marginPx) const {
  const Vec2 half{(width() / 2.0 + marginPx) / scale_, (height() / 2.0 + marginPx) / scale_};
  return {center_.x - half.x, center_.y - half.y, center_.x + half.x, center_.y + half.y};
}

void BoardView::drawTools(QPainter& p) {
  if (areaShown_) drawPlacementArea(p);
  if (mode_ == Mode::Draw) drawDrawing(p);
  if (mode_ == Mode::Swap) drawSwap(p);
  if (mode_ == Mode::Via && viaStart_) {
    double r = px(doc_->board()->classOf(viaNet_).viaDiameter / 2.0);
    p.setPen(QPen(QColor(0xff, 0xff, 0x60), 1));
    p.setBrush(Qt::NoBrush);
    for (Vec2 v : viaSites(snapped(cursor_))) p.drawEllipse(toScreen(v), std::max(r, 2.0), std::max(r, 2.0));
  }
  if (route_.on && !routePair_)
    if (auto magnet = routeMagnet(cursor_)) {  // the place a click ends the route on
      p.setPen(QPen(Qt::white, 1.5));
      p.setBrush(Qt::NoBrush);
      p.drawEllipse(toScreen(magnet->at), 6.0, 6.0);
    }
  if (drag_ == Drag::None || !dragMoved_) {
    p.setPen(QPen(QColor(0x20, 0x20, 0x20), 1));
    p.setBrush(QColor(0xf0, 0xf0, 0xf0));
    for (const Marker& m : markers()) {
      QPointF c = toScreen(markerPos(m));
      if (m.kind == Marker::End) p.drawRect(QRectF(c - QPointF(3, 3), QSizeF(6, 6)));
      else if (m.kind == Marker::Middle) p.drawEllipse(c, 3.5, 3.5);
      else {  // an arc's centre: a cross in a ring, the radii to the arc's ends dashed (it may lie far off the arc)
        const QPen keep = p.pen();
        p.setPen(QPen(QColor(0xf0, 0xf0, 0xf0), 1, Qt::DashLine));
        if (auto arc = markerArc(m))
          for (int e = 0; e < 2; ++e) p.drawLine(c, toScreen((*arc)[size_t(e)]));
        p.setPen(keep);
        p.drawEllipse(c, 6, 6);
        p.drawLine(c - QPointF(6, 0), c + QPointF(6, 0));
        p.drawLine(c - QPointF(0, 6), c + QPointF(0, 6));
      }
    }
  }
  if (frameStart_) {
    // Window (→) solid, crossing (←) dashed, as in TopoR.
    bool crossing = frameEnd_.x() < frameStart_->x();
    QColor c = crossing ? QColor(0x40, 0xc0, 0x40) : QColor(0x50, 0x90, 0xff);
    p.setPen(QPen(c, 1, crossing ? Qt::DashLine : Qt::SolidLine));
    QColor fill = c;
    fill.setAlpha(40);
    p.setBrush(fill);
    p.drawRect(QRectF(*frameStart_, frameEnd_).normalized());
  }
  if (mode_ == Mode::Measure && measureA_) {
    Vec2 b = measureB_ ? *measureB_ : (measureKind_ == MeasureKind::Points ? snapped(cursor_) : cursor_);
    p.setPen(QPen(QColor(0xff, 0xff, 0x60), 1, Qt::DashLine));
    p.drawLine(toScreen(*measureA_), toScreen(b));
    p.setBrush(QColor(0xff, 0xff, 0x60));
    p.drawEllipse(toScreen(*measureA_), 3, 3);
    if (measureKind_ == MeasureKind::Points && !measureB_) {
      Unit u = doc_->unit();
      p.drawText(toScreen(b) + QPointF(10, -6), formatLength((b - *measureA_).len(), u, 3) + " " + unitName(u));
    }
  }
}

// Special colour of a net («Цепи» tab), if any and enabled for this kind of object.
void BoardView::prepareScene() const {
  const DisplayControl& d = doc_->display();
  SceneLookups& s = lookups_;
  s.thin = d.flag("showThinWires", false);
  s.flexFix = d.flag("showFlexFix");
  s.background = doc_->color("background", 0x030b10);
  const Board& b = *doc_->board();
  if (s.revision == doc_->revision() && s.colorsFrom == d.netColors && s.netColors.size() == b.nets.size()) return;
  s.revision = doc_->revision();
  s.colorsFrom = d.netColors;
  std::unordered_map<std::string_view, QRgb> byName;
  for (const NetColor& nc : d.netColors) byName.try_emplace(nc.net, QRgb(nc.color));  // (the first of a name, as before)
  s.netColors.assign(b.nets.size(), std::nullopt);
  for (size_t n = 0; n < b.nets.size(); ++n)
    if (auto it = byName.find(b.nets[n].name); it != byName.end()) s.netColors[n] = it->second;
}

std::optional<QColor> BoardView::netColor(int net, bool enabledForKind) const {
  if (net < 0 || !doc_->display().colorNets || !enabledForKind || net >= int(lookups_.netColors.size())) return std::nullopt;
  if (const auto& c = lookups_.netColors[size_t(net)]) return QColor::fromRgb(*c);
  return std::nullopt;
}

// The labels in pixels: component names, pin names and nets. A label is laid out once and kept (a text drawn into a
// rectangle is laid out anew every time: four milliseconds a frame for a board's worth), and drawn with the others
// of its size and colour.
void BoardView::drawLabels(QPainter& p) {
  const Board& b = *doc_->board();
  const DisplayControl& d = doc_->display();
  const BBox view = viewBox(64);
  struct Draw {
    QPointF at;
    const QStaticText* text;
  };
  std::map<std::pair<int, QRgb>, std::vector<Draw>> groups;  // by font size and colour
  if (labels_.size() > 50000) labels_.clear();
  // The label centred in x on `at`; in y its top, middle or bottom there (-1, 0, 1).
  auto put = [&](int size, const QColor& c, QPointF at, int vertical, const std::string& text) {
    auto [it, fresh] = labels_.try_emplace({size, text});
    QStaticText& st = it->second;
    if (fresh) {
      QFont f = font();
      f.setPixelSize(size);
      st.setText(QString::fromStdString(text));
      st.setTextFormat(Qt::PlainText);
      st.setPerformanceHint(QStaticText::AggressiveCaching);
      st.prepare({}, f);
    }
    const QSizeF sz = st.size();
    const double y = vertical < 0 ? at.y() : vertical > 0 ? at.y() - sz.height() : at.y() - sz.height() / 2;
    groups[{size, c.rgb()}].push_back({QPointF(std::round(at.x() - sz.width() / 2), std::round(y)), &st});
  };
  // Component names at the component origin.
  if (d.flag("showCompsDes") && px(0.6 * kNmPerMm) >= 3) {
    const int size = std::clamp(int(px(1.0 * kNmPerMm)), 7, 18);
    const QColor c = doc_->color("compsName", 0xffffff);
    for (int ci = 0; ci < int(b.components.size()); ++ci)
      if (componentVisible(ci) && view.contains(b.components[ci].pos.v())) put(size, c, toScreen(b.components[ci].pos.v()), 0, b.components[ci].ref);
  }
  // Pin names and nets inside pads big enough on screen.
  bool names = d.flag("showPinsName"), nets = d.flag("showPinsNet");
  // (none is big enough when the largest is not: the pads in view are asked of the index only when one may be)
  if (labelPads_.revision != doc_->revision() || labelPads_.count != b.pads.size()) {
    labelPads_ = {doc_->revision(), b.pads.size(), 0};
    for (const Pad& pad : b.pads) labelPads_.largest = std::max(labelPads_.largest, double(std::min(pad.shape.w, pad.shape.h)));
  }
  if ((names || nets) && px(labelPads_.largest) >= 14) {
    const LayerMask vis = visibleCopper();
    const QColor nameColor = doc_->color("pinsName", 0xbad3ef), netColor = doc_->color("pinsNet", 0xbad3ef);
    std::vector<int> inView;
    doc_->index().query(view, vis, [&](ItemRef r) {
      if (r.type == ItemType::Pad) inView.push_back(r.index);
    });
    r::sort(inView);  // (in the board's order, as before: one label over another the same way)
    inView.erase(std::unique(inView.begin(), inView.end()), inView.end());
    for (int pi : inView) {
      const Pad& pad = b.pads[size_t(pi)];
      double size = px(double(std::min(pad.shape.w, pad.shape.h)));
      if (size < 14 || !(pad.copper & vis) || !view.intersects(padBox(pad))) continue;
      if (pad.component >= 0 && !componentVisible(pad.component)) continue;
      const int font = std::clamp(int(size / 3), 6, 14);
      const QPointF at = toScreen(pad.pos.v());
      if (names) put(font, nameColor, nets ? at - QPointF(0, size / 2) : at, nets ? -1 : 0, pad.number);
      if (nets && pad.net >= 0) put(font, netColor, names ? at + QPointF(0, size / 2) : at, names ? 1 : 0, b.nets[pad.net].name);
    }
  }
  QFont f = font();
  for (auto& [key, draws] : groups) {
    f.setPixelSize(key.first);
    p.setFont(f);
    p.setPen(QColor::fromRgb(key.second));
    for (const Draw& dr : draws) p.drawStaticText(dr.at, *dr.text);
  }
}

void BoardView::setRouteSketch(std::shared_ptr<const topo::RouteSketch> sketch) {
  if (!sketch && !sketch_) return;
  sketch_ = std::move(sketch);
  refresh();
}

// ---------------------------------------------------------------- the autoplacement's area

void BoardView::showPlacementArea(const BBox& area, bool editable) {
  if (!areaShown_) {
    cancelTool();
    setMode(Mode::Select);
    doc_->clearSelection();
  }
  areaShown_ = true;
  areaEditable_ = editable;
  areaSides_ = 0;
  area_ = area;
  update();
}

void BoardView::hidePlacementArea() {
  areaShown_ = areaEditable_ = false;
  areaSides_ = 0;
  setCursor(Qt::ArrowCursor);
  update();
}

int BoardView::areaSidesAt(QPointF at) const {
  if (!area_.valid()) return 0;
  const QPointF a = toScreen({area_.minX, area_.minY}), b = toScreen({area_.maxX, area_.maxY});
  constexpr double kNear = 6;
  if (at.x() < a.x() - kNear || at.x() > b.x() + kNear || at.y() < a.y() - kNear || at.y() > b.y() + kNear) return 0;
  // The handles: at the corners and the middles of the sides.
  auto near = [&](double v, double lo, double hi) { return std::abs(v - lo) <= kNear ? 1 : std::abs(v - hi) <= kNear ? 3 : std::abs(v - (lo + hi) / 2) <= kNear ? 2 : 0; };
  const int x = near(at.x(), a.x(), b.x()), y = near(at.y(), a.y(), b.y());
  if (x && y && !(x == 2 && y == 2)) return (x == 1 ? 1 : x == 3 ? 4 : 0) | (y == 1 ? 2 : y == 3 ? 8 : 0);
  return 15;
}

void BoardView::areaDrag(Vec2 to) {
  const Vec2 d = to - areaFrom_;
  BBox r = areaWas_;
  if (areaSides_ & 1) r.minX += d.x;
  if (areaSides_ & 2) r.minY += d.y;
  if (areaSides_ & 4) r.maxX += d.x;
  if (areaSides_ & 8) r.maxY += d.y;
  area_ = {};  // (a side drawn past the other changes places with it)
  area_.add(Vec2{r.minX, r.minY});
  area_.add(Vec2{r.maxX, r.maxY});
  update();
}

void BoardView::drawPlacementArea(QPainter& p) {
  if (!area_.valid()) return;
  const QRectF r = QRectF(toScreen({area_.minX, area_.minY}), toScreen({area_.maxX, area_.maxY})).normalized();
  p.setBrush(Qt::NoBrush);
  p.setPen(QPen(Qt::black, 3));
  p.drawRect(r);
  p.setPen(QPen(QColor(0xff, 0xc0, 0x20), 1.5, Qt::DashLine));
  p.drawRect(r);
  if (!areaEditable_) return;
  p.setPen(QPen(QColor(0x20, 0x20, 0x20), 1));
  p.setBrush(QColor(0xff, 0xc0, 0x20));
  const QPointF c = r.center();
  for (QPointF at : {r.topLeft(), r.topRight(), r.bottomLeft(), r.bottomRight(), QPointF(c.x(), r.top()), QPointF(c.x(), r.bottom()),
                     QPointF(r.left(), c.y()), QPointF(r.right(), c.y())})
    p.drawRect(QRectF(at - QPointF(3.5, 3.5), QSizeF(7, 7)));
}

// ---------------------------------------------------------------- mouse / keys

void BoardView::mousePressEvent(QMouseEvent* e) {
  setFocus();
  lastMouse_ = e->position();
  if (e->button() == Qt::MiddleButton) {
    panning_ = true;
    return;
  }
  if (placing_ && (e->button() == Qt::LeftButton || e->button() == Qt::RightButton)) {
    // A click places the pasted fragment, the right button drops it.
    if (e->button() == Qt::LeftButton) finishDrag();
    else cancelDrag();
    return;
  }
  if (e->button() == Qt::RightButton) {
    rightDown_ = true;
    rightMoved_ = false;
    rightPos_ = e->position();
    return;
  }
  if (e->button() != Qt::LeftButton || !doc_->hasBoard()) return;
  if (areaShown_ && mode_ != Mode::Measure) {
    if (!areaEditable_) return;
    areaFrom_ = toWorld(e->position());
    areaWas_ = areaKept_ = area_;
    areaSides_ = areaSidesAt(e->position());
    if (!areaSides_) {  // outside: another rectangle is drawn from here
      areaSides_ = 4 | 8;
      areaWas_ = {areaFrom_.x, areaFrom_.y, areaFrom_.x, areaFrom_.y};
    }
    return;
  }
  // TopoR: the first click of «Прокладка» turns «Проводники» on in the selection filter — a wire is begun from
  // a wire, and ended on one, as often as from a pad.
  if (mode_ == Mode::Route && !std::exchange(routeFilterSet_, true) && !(doc_->selectionFilter() & SelWires))
    doc_->setSelectionFilter(doc_->selectionFilter() | SelWires);
  // One more plain click where the last one was goes on to the next thing lying there (on release, if it was no
  // drag); any other press starts from the top.
  const bool plain = !(e->modifiers() & (Qt::ShiftModifier | Qt::ControlModifier));
  const bool again = mode_ == Mode::Select && plain && (e->position() - cyclePos_).manhattanLength() <= 3 && (!cycleSkipItems_.empty() || !cycleSkipComps_.empty());
  std::vector<ItemRef> skipItems;
  std::vector<int> skipComps;
  if (again) {  // (this press is read as the first one was: it may be the start of a drag of what is selected)
    skipItems = std::move(cycleSkipItems_);
    skipComps = std::move(cycleSkipComps_);
  }
  cycleSkipItems_.clear();
  cycleSkipComps_.clear();
  cyclePending_ = false;
  Pick pk = pick(e->position());
  if (again) {
    cycleSkipItems_ = std::move(skipItems);
    cycleSkipComps_ = std::move(skipComps);
  }
  cyclePos_ = e->position();
  Vec2 w = snapped(toWorld(e->position()));
  emit clicked(w);
  switch (mode_) {
    case Mode::Select: {
      bool add = e->modifiers() & (Qt::ShiftModifier | Qt::ControlModifier);
      // A marker of a selected segment edits it; the segment itself moves in parallel.
      if (!add)
        if (auto mk = markerAt(e->position())) {
          startDrag(mk->serp >= 0 ? Drag::Serpent : mk->kind == Marker::End ? Drag::Vertex : mk->kind == Marker::Middle ? Drag::Bend : Drag::Centre, w, mk);
          if (pk.item || pk.component >= 0) pendingClick_ = pk;  // a click there still selects
          cyclePending_ = again;  // (... the next thing, when it is one more click at the same place)
          if (!again) cycleTook(pk);
          break;
        }
      if (!pk.item && pk.component < 0) {
        // Empty spot: a frame selection starts (a click alone clears the selection).
        frameStart_ = frameEnd_ = e->position();
        if (!add) doc_->clearSelection();
        break;
      }
      if (add) {
        clickSelect(pk, e->modifiers());
        break;
      }
      // Pressing a selected object drags the whole selection; a click without a drag selects it alone.
      bool selected = (pk.component >= 0 && r::contains(doc_->selectedComponents(), pk.component)) ||
                      (pk.component < 0 && pk.item && r::contains(doc_->selectedItems(), *pk.item));
      if (again && !doc_->selectedItems().empty() + !doc_->selectedComponents().empty() > 0) {
        pendingClick_ = pk;
        cyclePending_ = true;
      } else if (selected) {
        pendingClick_ = pk;
        cycleTook(pk);
      } else {
        clickSelect(pk, {});
        cycleTook(pk);
      }
      edit::Fragment f = selectedFragment();
      // A conductor of a zipped section, the section alone selected: the piece of its axis there moves across
      // itself, the conductors made again from it.
      if (pk.item && pk.item->type == ItemType::Track && f.components.empty() && f.vias.empty() && f.zones.empty() &&
          f.keepouts.empty() && f.texts.empty() && f.details.empty())
        if (const int z = doc_->board()->tracks[pk.item->index].zip;
            z >= 0 && r::all_of(f.tracks, [&](int ti) { return doc_->board()->tracks[ti].zip == z; })) {
          const auto& axis = doc_->board()->zips[size_t(z)].axis;
          double bd = std::numeric_limits<double>::max();
          dragPiece_ = -1;
          for (int k = 0; k < int(axis.size()); ++k)
            if (double dd = distPointSegment(w, axis[k].a.v(), axis[k].b.v()); dd < bd) bd = dd, dragPiece_ = k;
          if (dragPiece_ >= 0) {
            dragZip_ = z;
            startDrag(Drag::AxisPiece, w);
            break;
          }
        }
      if (!f.empty()) {
        // One straight segment of a wire, or one drawn line or arc, moves across itself.
        bool alone = f.components.empty() && f.vias.empty() && f.zones.empty() && f.keepouts.empty() && f.texts.empty();
        bool segment = alone && ((f.tracks.size() == 1 && f.details.empty()) ||
                                 (f.tracks.empty() && f.details.size() == 1 &&
                                  (doc_->board()->graphics[f.details[0]].kind == GraphicKind::Line ||
                                   doc_->board()->graphics[f.details[0]].kind == GraphicKind::Arc)));
        startDrag(segment ? Drag::Segment : Drag::Fragment, w);
      }
      break;
    }
    case Mode::Freestyle: {
      bool add = e->modifiers() & (Qt::ShiftModifier | Qt::ControlModifier);
      if (!pk.item && pk.component < 0) {
        // A branch point of a wire, or a frame selection.
        double tol = 6 / scale_;
        if (auto bp = !add ? topo::branchPointAt(*doc_->board(), toWorld(e->position()), tol) : std::nullopt) {
          fsTarget_ = *bp;
          startDrag(Drag::Freestyle, w);
          doc_->clearSelection();
          break;
        }
        frameStart_ = frameEnd_ = e->position();
        if (!add) doc_->clearSelection();
        break;
      }
      if (pk.item && pk.item->type == ItemType::Track) {
        if (auto bp = topo::branchPointAt(*doc_->board(), pk.snap, 6 / scale_); bp && !add) {
          fsTarget_ = *bp;
          startDrag(Drag::Freestyle, w);
          break;
        }
        // A wire is not moved, its shape is computed — but it is led another way: dragged, the way it would take
        // through the cursor is shown dashed, and laid on release. A click without a drag selects.
        if (add) {
          clickSelect(pk, e->modifiers());
          break;
        }
        pendingClick_ = pk;
        fsWireTrack_ = pk.item->index;
        startDrag(Drag::FreestyleWire, w);
        break;
      }
      bool selected = (pk.component >= 0 && r::contains(doc_->selectedComponents(), pk.component)) ||
                      (pk.component < 0 && pk.item && r::contains(doc_->selectedItems(), *pk.item));
      if (add || !selected) clickSelect(pk, e->modifiers());
      if (add) break;
      fsTarget_ = freestyleTarget();
      if (!fsTarget_.fragment.empty()) startDrag(Drag::Freestyle, w);
      break;
    }
    case Mode::Route: {
      if (routePair_) {
        if (!route_.on) pairStart(pk);
        else pairAddPoint(constrained(route_.last, w), pk);
        break;
      }
      if (!route_.on) {
        // A wire is begun from copper of a net of the netlist — a wire, a pad, a via, a copper area — and from
        // nothing else: a click in the open, or on copper of no net, begins none.
        const bool copper = pk.item && (pk.item->type == ItemType::Track || pk.item->type == ItemType::Pad || pk.item->type == ItemType::Via || pk.item->type == ItemType::Zone);
        if (!copper || itemNet(*doc_->board(), *pk.item) < 0) {
          emit status(tr("Прокладка начинается с проводника, контакта, перехода или металлизации, у которых назначена цепь"));
          break;
        }
        routeStart(pk, pk.snap);
      } else if (auto m = routeMagnet(toWorld(e->position()))) routeLand(*m);
      else routeAddPoint(constrained(route_.last, pk.item && itemNet(*doc_->board(), *pk.item) == route_.net ? pk.snap : w), pk);
      break;
    }
    case Mode::Via: {
      Board& b = *doc_->board();
      if (viaKind_ != ViaKind::Single) {
        if (!viaStart_) {
          viaStart_ = pk.item ? pk.snap : w;
          viaNet_ = pk.item ? itemNet(b, *pk.item) : kNoNet;
          emit status(tr("Укажите вторую точку %1").arg(viaKind_ == ViaKind::Row ? tr("ряда") : tr("матрицы")));
          break;
        }
        auto sites = viaSites(w);
        auto before = doc_->beginEdit();
        const NetClass& nc = b.classOf(viaNet_);
        for (Vec2 p : sites) {
          Via v;
          v.pos = Point(p);
          v.net = viaNet_;
          v.diameter = nc.viaDiameter;
          v.drill = nc.viaDrill;
          v.layers = b.allCopperMask();
          b.vias.push_back(v);
        }
        viaStart_.reset();
        doc_->commitEdit(before, viaKind_ == ViaKind::Row ? tr("Ряд переходов") : tr("Матрица переходов"));
        emit status(tr("Добавлено переходов: %1").arg(sites.size()));
        break;
      }
      auto before = doc_->beginEdit();
      Via v;
      v.pos = Point(w);
      v.net = pk.item ? itemNet(b, *pk.item) : kNoNet;
      const NetClass& nc = b.classOf(v.net);
      v.diameter = nc.viaDiameter;
      v.drill = nc.viaDrill;
      v.layers = b.allCopperMask();
      b.vias.push_back(v);
      doc_->commitEdit(before, tr("Добавить переход"));
      break;
    }
    case Mode::Measure: measureClick(pk, w); break;
    case Mode::Swap: swapClick(swapPadAt(toWorld(e->position()))); break;
    case Mode::Draw: drawClick(drawPts_.empty() ? w : constrained(drawPts_.back(), w)); break;
    case Mode::Text: {
      Board& b = *doc_->board();
      LayerId active = doc_->activeLayer();
      // New texts go on the active layer when it is a documenting one, else on the top silk screen.
      LayerId layer = active >= 0 && b.layers[active].kind != LayerKind::Copper ? active : -1;
      for (LayerId l = 0; l < LayerId(b.layers.size()) && layer < 0; ++l)
        if (b.layers[l].kind == LayerKind::Silk && b.layers[l].side == Side::Top) layer = l;
      if (layer < 0) layer = active;
      Text t;
      t.pos = w;
      t.layer = layer;
      if (!askText(this, doc_, t)) break;
      auto before = doc_->beginEdit();
      b.texts.push_back(t);
      doc_->commitEdit(before, tr("Создать надпись"));
      doc_->setSelection({{ItemType::Text, int(b.texts.size()) - 1}}, {});
      if (!drawSticky_) setMode(Mode::Select);
      break;
    }
  }
  refresh();
}

void BoardView::startMeasure(MeasureKind k) {
  if (mode_ != Mode::Measure) measureReturn_ = mode_;
  measureKind_ = k;
  measureA_.reset();
  measureB_.reset();
  measureObjA_.reset();
  setMode(Mode::Measure);
}

void BoardView::measureClick(const Pick& pk, Vec2 w) {
  const Board& b = *doc_->board();
  Unit u = doc_->unit();
  auto len = [&](double nm) { return formatLength(nm, u, 3) + " " + unitName(u); };
  if (measureKind_ == MeasureKind::Points) {
    Vec2 p = pk.item ? pk.snap : w;
    if (!measureA_ || measureB_) {
      measureA_ = p;
      measureB_.reset();
      emit measured(tr("Расстояние: укажите вторую точку"));
      return;
    }
    measureB_ = p;
    Vec2 d = *measureB_ - *measureA_;
    emit measured(tr("Расстояние: %1;  dx: %2;  dy: %3").arg(len(d.len()), len(std::abs(d.x)), len(std::abs(d.y))));
    return;
  }
  if (!pk.item) return;
  if (!measureObjA_ || measureB_) {
    measureObjA_ = pk.item;
    measureA_ = pk.snap;
    measureB_.reset();
    emit measured(tr("Расстояние между объектами: укажите второй объект"));
    return;
  }
  double best = std::numeric_limits<double>::max();
  for (auto& s1 : itemShapes(b, *measureObjA_))
    for (auto& s2 : itemShapes(b, *pk.item)) best = std::min(best, s1.distance(s2));
  measureB_ = pk.snap;
  emit measured(tr("Расстояние между объектами: %1").arg(len(std::max(0.0, best))));
}

void BoardView::pushView() {
  autoFit_ = false;
  // Steps of one gesture (wheel turns) merge into one history entry.
  bool merge = viewTimer_.isValid() && viewTimer_.elapsed() < 700 && viewPos_ >= 0;
  viewTimer_.restart();
  if (merge) return;
  views_.resize(size_t(viewPos_ + 1));
  views_.push_back({center_, scale_});
  if (views_.size() > 100) views_.erase(views_.begin());
  viewPos_ = int(views_.size()) - 1;
}

// History: views_[viewPos_] is the view before the latest change; views_[viewPos_ + 1], when present,
// the current one (recorded on the first step back so that «Следующий вид» returns to it).
void BoardView::prevView() {
  if (viewPos_ < 0) return;
  if (viewPos_ == int(views_.size()) - 1) views_.push_back({center_, scale_});
  setView(views_[size_t(viewPos_)].center, views_[size_t(viewPos_)].scale);
  --viewPos_;
  viewTimer_.invalidate();
  update();
}

void BoardView::nextView() {
  if (viewPos_ + 2 >= int(views_.size())) return;
  ++viewPos_;
  setView(views_[size_t(viewPos_ + 1)].center, views_[size_t(viewPos_ + 1)].scale);
  viewTimer_.invalidate();
  update();
}

void BoardView::mouseMoveEvent(QMouseEvent* e) {
  QPointF pos = e->position();
  cursor_ = toWorld(pos);
  emit cursorMoved(cursor_);
  if (rightDown_ && !rightMoved_ && (pos - rightPos_).manhattanLength() > 4) {
    rightMoved_ = true;
    pushView();
  }
  if (panning_ || (rightDown_ && rightMoved_)) {
    QPointF d = pos - lastMouse_;
    setView(center_ - Vec2{d.x() / scale_, d.y() / scale_}, scale_);
    lastMouse_ = pos;
    update();  // (the board's picture is moved, not drawn anew)
    return;
  }
  if (areaShown_ && mode_ != Mode::Measure) {
    if (areaSides_) areaDrag(cursor_);
    else {
      const int at = areaEditable_ ? areaSidesAt(pos) : 0;
      setCursor(!areaEditable_ ? Qt::ArrowCursor
                : at == 0      ? Qt::CrossCursor
                : at == 15     ? Qt::SizeAllCursor
                : at == 3 || at == 12 ? Qt::SizeFDiagCursor
                : at == 6 || at == 9  ? Qt::SizeBDiagCursor
                : at == 1 || at == 4  ? Qt::SizeHorCursor
                                      : Qt::SizeVerCursor);
    }
    lastMouse_ = pos;
    return;
  }
  if (frameStart_) {
    frameEnd_ = pos;
    update();  // (the frame is drawn over the board's picture)
    return;
  }
  if (drag_ != Drag::None && doc_->hasBoard()) {
    if (!dragMoved_) {
      if ((pos - dragScreen_).manhattanLength() < 4) return;
      // TopoR: nothing moves while fixed objects are among the moved ones.
      const Board& b = *doc_->board();
      if (drag_ == Drag::FreestyleWire) {
        // The wire of the model the pressed track is drawn of; a fixed one, a pair's, one of a flexibly fixed net
        // keeps its way.
        const Pick click = *pendingClick_;
        dragBefore_ = doc_->beginEdit();  // (gives the tracks their ids)
        const topo::Topology& t = doc_->topology();
        fsWire_ = -1;
        if (fsWireTrack_ >= 0 && fsWireTrack_ < int(b.tracks.size()))
          for (int wi = 0; wi < int(t.wires.size()) && fsWire_ < 0; ++wi)
            if (r::contains(t.wires[size_t(wi)].tracks, b.tracks[size_t(fsWireTrack_)].id)) fsWire_ = wi;
        const bool leads = fsWire_ >= 0 && !t.wires[size_t(fsWire_)].locked && t.wires[size_t(fsWire_)].pair < 0 && !b.flexFixed(t.wires[size_t(fsWire_)].net);
        if (!leads) {
          emit status(fsWire_ < 0 ? tr("Проводник не найден в модели: перекладка невозможна")
                      : b.flexFixed(t.wires[size_t(fsWire_)].net) ? tr("Цепь с гибкой фиксацией: путь проводника не меняется")
                                                                  : tr("Зафиксированный проводник или дифф. пара: перекладка запрещена"));
          cancelDrag();
          clickSelect(click, {});
          return;
        }
        dragMoved_ = true;
        pendingClick_.reset();
      }
      bool locked = drag_ == Drag::FreestyleWire || drag_ == Drag::Serpent ? false  // (a serpent's trapezoid is its own handle)
                    : drag_ == Drag::Freestyle ? edit::hasLocked(b, fsTarget_.fragment)
                    : drag_ == Drag::Fragment || drag_ == Drag::Segment ? edit::hasLocked(b, dragFragment_)
                    : drag_ == Drag::AxisPiece                          ? b.zips[size_t(dragZip_)].fixed
                    : dragMarker_.zip >= 0                              ? b.zips[size_t(dragMarker_.zip)].fixed
                                                                        : dragMarker_.item.type == ItemType::Track && b.tracks[dragMarker_.item.index].locked;
      if (locked) {
        emit status(tr("Среди выделенных объектов есть зафиксированные: перемещение запрещено"));
        cancelDrag();
        return;
      }
      // TopoR: a poured copper area is not moved, only an unpoured outline is.
      if ((drag_ == Drag::Fragment || drag_ == Drag::Segment) && edit::hasPoured(b, dragFragment_)) {
        emit status(tr("Залитую область металлизации нельзя перемещать: снимите заливку"));
        cancelDrag();
        return;
      }
      dragMoved_ = true;
      pendingClick_.reset();
      if (drag_ != Drag::FreestyleWire) dragBefore_ = doc_->beginEdit();
      if (drag_ == Drag::Freestyle) {
        // Re-shaping renumbers the wires: only components and vias stay selected.
        auto items = doc_->selectedItems();
        std::erase_if(items, [](ItemRef r) { return r.type == ItemType::Track || r.type == ItemType::Zone; });
        doc_->setSelection(std::move(items), doc_->selectedComponents());
        fsLast_ = dragStart_;
      }
    }
    dragSymmetric_ = e->modifiers() & Qt::ShiftModifier;
    if (drag_ == Drag::Freestyle) freestyleBy(snapped(cursor_) - fsLast_, 0);
    else if (drag_ == Drag::FreestyleWire) freestyleWireBy();
    else applyDrag();
    return;
  }
  if (mode_ == Mode::Select && !panning_ && !frameStart_)
    setCursor(markerAt(pos) ? Qt::SizeAllCursor : Qt::ArrowCursor);
  if (route_.on || mode_ == Mode::Measure || (mode_ == Mode::Draw && !drawPts_.empty()) || (mode_ == Mode::Via && viaStart_))
    update();  // (the tools are drawn over the board's picture)
  lastMouse_ = pos;
}

void BoardView::mouseReleaseEvent(QMouseEvent* e) {
  if (e->button() == Qt::MiddleButton) {
    panning_ = false;
    return;
  }
  if (e->button() == Qt::RightButton) {
    bool click = rightDown_ && !rightMoved_;
    rightDown_ = false;
    if (!click || !doc_->hasBoard() || (areaShown_ && mode_ != Mode::Measure)) return;
    if (mode_ == Mode::Draw && !drawPts_.empty()) {
      finishShape();  // a polygon or line ends with the right button
      return;
    }
    if (mode_ == Mode::Route && route_.on) {
      // TopoR: the wire ends where it is (what was entered stays), the tool stays for the next one.
      finishRoute();
      return;
    }
    if (route_.on || mode_ == Mode::Route || mode_ == Mode::Measure || mode_ == Mode::Draw || mode_ == Mode::Text) {
      // In a tool the right button ends it, as TopoR's «Вернуться в основной режим».
      emit contextMenuRequested(e->globalPosition().toPoint());
      return;
    }
    // The object under the cursor becomes the selection unless it is already selected.
    Pick pk = pick(e->position());
    bool selected = (pk.item && r::contains(doc_->selectedItems(), *pk.item)) ||
                    (pk.component >= 0 && r::contains(doc_->selectedComponents(), pk.component));
    if (!selected && (pk.item || pk.component >= 0)) clickSelect(pk, {});
    emit contextMenuRequested(e->globalPosition().toPoint());
    return;
  }
  if (areaSides_ && e->button() == Qt::LeftButton) {
    areaSides_ = 0;
    if (px(area_.width()) < 4 || px(area_.height()) < 4) area_ = areaKept_;  // (a click, no rectangle)
    update();
    const BBox &a = area_, &k = areaKept_;
    if (a.minX != k.minX || a.minY != k.minY || a.maxX != k.maxX || a.maxY != k.maxY) emit placementAreaChanged(area_);
    return;
  }
  if (frameStart_) {
    QRectF r = QRectF(*frameStart_, frameEnd_).normalized();
    bool crossing = frameEnd_.x() < frameStart_->x();
    if (r.width() > 3 || r.height() > 3)
      selectInFrame(r, crossing, e->modifiers() & (Qt::ShiftModifier | Qt::ControlModifier));
    frameStart_.reset();
    refresh();
    return;
  }
  if (drag_ != Drag::None && e->button() == Qt::LeftButton) finishDrag();
}

void BoardView::mouseDoubleClickEvent(QMouseEvent* e) {
  if (areaShown_) return;
  // On a wire: the whole of it (the first click took the segment).
  if (mode_ == Mode::Select && e->button() == Qt::LeftButton && doc_->hasBoard() &&
      !(e->modifiers() & (Qt::ShiftModifier | Qt::ControlModifier))) {
    const auto items = doc_->selectedItems();
    if (items.size() == 1 && items[0].type == ItemType::Track && doc_->selectedComponents().empty()) {
      selectWire();
      cycleSkipItems_.clear();
      cycleSkipComps_.clear();
      cyclePending_ = false;
    }
  }
  if (mode_ == Mode::Route && route_.on && e->button() == Qt::LeftButton) finishRoute();
  if (mode_ == Mode::Draw && e->button() == Qt::LeftButton) finishShape();
}

void BoardView::wheelEvent(QWheelEvent* e) {
  pushView();
  double f = std::pow(1.0015, e->angleDelta().y());
  Vec2 before = toWorld(e->position());
  setView(center_, scale_ * f);
  Vec2 after = toWorld(e->position());
  setView(center_ + (before - after), scale_);
  update();
}

void BoardView::keyPressEvent(QKeyEvent* e) {
  // Everything else is a window command (see Commands), so user hotkeys apply while routing too.
  if (e->key() == Qt::Key_Return || e->key() == Qt::Key_Enter) {
    if (mode_ == Mode::Draw) finishShape();
    else finishRoute();
    return;
  }
  QWidget::keyPressEvent(e);
}

// ---------------------------------------------------------------- editing actions

void BoardView::startFreestyle(topo::Push push) {
  push_ = push;
  setMode(Mode::Freestyle);
}

void BoardView::setMode(Mode m) {
  if (route_.on) cancelTool();
  if (drag_ != Drag::None) cancelDrag();
  mode_ = m;
  if (m == Mode::Route) routeFilterSet_ = false;
  setCursor(m == Mode::Select || m == Mode::Freestyle ? Qt::ArrowCursor : Qt::CrossCursor);
  drawPts_.clear();
  frameStart_.reset();
  emit modeChanged(m);
  switch (m) {
    case Mode::Select: emit status(tr("Выделять и перемещать объекты")); break;
    case Mode::Freestyle:
      emit status(push_ == topo::Push::None    ? tr("Freestyle: перемещение без подталкивания и соблюдения зазоров")
                  : push_ == topo::Push::Vias ? tr("Freestyle: перемещение с подталкиванием переходов")
                                              : tr("Freestyle: перемещение с подталкиванием компонентов и переходов"));
      break;
    case Mode::Route:
      emit status(routePair_ ? tr("Прокладка дифф. пары: щёлкните контакт цепи дифференциального сигнала")
                             : tr("Прокладка проводника: щёлкните контакт, с которого начать"));
      break;
    case Mode::Via: emit status(tr("Создание переходов: щёлкните место перехода")); break;
    case Mode::Measure:
      emit status(measureKind_ == MeasureKind::Points ? tr("Линейка: укажите первую точку")
                                                      : tr("Линейка: укажите первый объект"));
      break;
    case Mode::Draw: {
      static const char* what[] = {"контур платы", "запрет", "область металлизации", "деталь"};
      QString how;
      switch (drawShape_) {
        case DrawShape::Poly: how = tr("щёлкайте вершины; двойной щелчок, Enter или правая кнопка — завершить"); break;
        case DrawShape::Rect: how = tr("щёлкните две противоположные вершины"); break;
        case DrawShape::Disk:
        case DrawShape::Circle: how = tr("щёлкните центр, затем точку окружности"); break;
        case DrawShape::Line: how = tr("щёлкайте точки линии; двойной щелчок, Enter или правая кнопка — завершить"); break;
        case DrawShape::ArcC: how = tr("щёлкните центр, начало и конец дуги (против часовой стрелки)"); break;
        case DrawShape::ArcP: how = tr("щёлкните начало, конец и точку дуги"); break;
      }
      emit status(tr("Создание: %1 — %2; Backspace — убрать точку, Esc — отмена").arg(tr(what[int(drawTarget_)]), how));
      break;
    }
    case Mode::Text: emit status(tr("Создание надписи: щёлкните место надписи")); break;
    case Mode::Swap:
      emit status(swapGroups_.empty() ? (swapKind_ == SwapKind::Pins ? tr("Переназначение выводов: в дизайне нет функционально эквивалентных выводов")
                                                                      : tr("Переназначение вентилей: в дизайне нет функционально эквивалентных вентилей"))
                  : swapKind_ == SwapKind::Pins ? tr("Переназначение выводов: щёлкните контакт, затем эквивалентный ему контакт той же группы")
                                                : tr("Переназначение вентилей: щёлкните контакт вентиля, затем контакт эквивалентного вентиля"));
      break;
  }
  refresh();
}

void BoardView::setRouteAngle(RouteAngle a) {
  if (angle_ == a) return;
  angle_ = a;
  // «Привязка к углу» of the display settings is the 45° mode.
  if (doc_->hasBoard() && doc_->display().snapToAngle != (a == RouteAngle::Deg45)) {
    doc_->display().snapToAngle = a == RouteAngle::Deg45;
    doc_->displayChanged();
  }
  emit routeAngleChanged(a);
  refresh();
}

void BoardView::setRatsnestVisible(bool on) {
  if (!doc_->hasBoard()) return;
  doc_->display().show["showNetLines"] = on;
  doc_->displayChanged();
}

void BoardView::setOnlyActiveLayer(bool on) {
  if (!doc_->hasBoard()) return;
  doc_->display().show["showActiveLayerOnly"] = on;
  doc_->displayChanged();
}

void BoardView::deleteSelection() {
  if (!doc_->hasBoard() || drag_ != Drag::None) return;
  auto items = doc_->selectedItems();
  auto comps = doc_->selectedComponents();
  if (items.empty() && comps.empty()) return;
  Board& b = *doc_->board();
  edit::Fragment f = selectedFragment();
  f.components.clear();  // components belong to the netlist
  if (f.empty()) return;
  bool outline = f.touchesOutline(b);
  auto before = doc_->beginEdit();
  edit::erase(b, f);
  if (outline) syncOutline();
  doc_->clearSelection();
  doc_->commitEdit(before, tr("Удалить"));
}

void BoardView::rotateSelection(double deg) {
  if (!doc_->hasBoard()) return;
  if (drag_ == Drag::Freestyle && dragMoved_ && !fsTarget_.vertex) {
    freestyleBy({}, deg);
    return;
  }
  if (mode_ == Mode::Freestyle && drag_ == Drag::None) {
    // Turned in Freestyle, the wires are re-shaped as well.
    fsTarget_ = freestyleTarget();
    if (fsTarget_.fragment.empty()) return;
    if (edit::hasLocked(*doc_->board(), fsTarget_.fragment)) {
      emit status(tr("Среди выделенных объектов есть зафиксированные: перемещение запрещено"));
      return;
    }
    auto before = doc_->beginEdit();
    auto r = topo::freestyle(*doc_->board(), doc_->topology(), fsTarget_, {}, deg, edit::pivotOf(*doc_->board(), fsTarget_.fragment), push_);
    doc_->setSelection({}, doc_->selectedComponents());
    doc_->commitEdit(before, tr("Повернуть"), false);  // (the model turned with the board)
    doc_->markTopologyFresh();
    if (r.lockedWire) emit status(tr("К объекту подходит зафиксированный проводник: поворот запрещён"));
    else if (r.blocked) emit status(push_ == topo::Push::None ? tr("Поворот остановлен: дальше объект не проходит") : tr("Поворот ограничен зазорами"));
    doc_->invalidate();
    refresh();
    return;
  }
  if (drag_ == Drag::Fragment && dragMoved_) {
    // Space while dragging turns what is being dragged.
    dragRotate_ += deg;
    applyDrag();
    return;
  }
  transformSelection(deg, false, tr("Повернуть"));
}

void BoardView::flipSelection(bool vertical) {
  if (!doc_->hasBoard()) return;
  if (drag_ == Drag::Fragment && dragMoved_) {
    // A flip after the motion so far: about the screen axis through the pivot.
    dragRotate_ = (vertical ? 180 : 0) - dragRotate_;
    dragMirror_ = !dragMirror_;
    applyDrag();
    return;
  }
  transformSelection(vertical ? 180 : 0, true, vertical ? tr("Перевернуть вертикально") : tr("Перевернуть горизонтально"));
}

edit::Fragment BoardView::selectedFragment() const {
  edit::Fragment f;
  if (!doc_->hasBoard()) return f;
  f.components = doc_->selectedComponents();
  for (ItemRef r : doc_->selectedItems()) {
    if (r.type == ItemType::Track) f.tracks.push_back(r.index);
    if (r.type == ItemType::Via) f.vias.push_back(r.index);
    if (r.type == ItemType::Zone) f.zones.push_back(r.index);
    if (r.type == ItemType::Keepout) f.keepouts.push_back(r.index);
    if (r.type == ItemType::Text) f.texts.push_back(r.index);
    if (r.type == ItemType::Detail) f.details.push_back(r.index);
  }
  // A zipped section goes whole: the pair is edited as a pair (its conductors are made from its axis).
  const Board& b = *doc_->board();
  std::vector<int> zips;
  for (int ti : f.tracks)
    if (b.tracks[ti].zip >= 0 && !r::contains(zips, b.tracks[ti].zip)) zips.push_back(b.tracks[ti].zip);
  for (int z : zips)
    for (ItemRef r : sectionTracks(z))
      if (!r::contains(f.tracks, r.index)) f.tracks.push_back(r.index);
  return f;
}

std::vector<ItemRef> BoardView::sectionTracks(int zip) const {
  std::vector<ItemRef> out;
  const Board& b = *doc_->board();
  for (int i = 0; i < int(b.tracks.size()); ++i)
    if (b.tracks[i].zip == zip) out.push_back({ItemType::Track, i});
  return out;
}

void BoardView::selectSection(int zip) {
  auto items = sectionTracks(zip);
  auto cur = doc_->selectedItems();
  if (cur.size() != items.size() || !r::all_of(items, [&](ItemRef r) { return r::contains(cur, r); })) doc_->setSelection(std::move(items), {});
}

void BoardView::editMarked(const std::function<void(std::vector<Graphic>&, int)>& fn) {
  Board& b = *doc_->board();
  edit::editFigure(b, dragMarker_.item, dragMarker_.part, fn);
  if (dragMarker_.item.type == ItemType::Detail && b.isEdge(b.graphics[dragMarker_.item.index].layer)) syncOutline();
}

void BoardView::syncOutline() { io::rebuildOutline(*doc_->board()); }

void BoardView::transformSelection(double rotate, bool mirror, const QString& title) {
  edit::Fragment f = selectedFragment();
  if (f.empty()) return;
  Board& b = *doc_->board();
  if (edit::hasLocked(b, f)) {
    emit status(tr("Среди выделенных объектов есть зафиксированные: перемещение запрещено"));
    return;
  }
  if (edit::hasPoured(b, f)) {
    emit status(tr("Залитую область металлизации нельзя перемещать: снимите заливку"));
    return;
  }
  auto before = doc_->beginEdit();
  edit::Motion m;
  m.pivot = edit::pivotOf(b, f);
  m.rotate = rotate;
  m.mirror = mirror;
  edit::move(b, f, m);
  if (f.touchesOutline(b)) syncOutline();
  auto map = edit::removeDegenerate(b);
  auto items = doc_->selectedItems();
  std::erase_if(items, [&](ItemRef& r) {
    if (r.type != ItemType::Track) return false;
    r.index = map[r.index];
    return r.index < 0;
  });
  doc_->commitEdit(before, title);
  doc_->setSelection(std::move(items), doc_->selectedComponents());
}

// ---------------------------------------------------------------- drags

std::vector<BoardView::Marker> BoardView::markers() const {
  std::vector<Marker> out;
  if (!doc_->hasBoard() || mode_ != Mode::Select) return out;
  const Board& b = *doc_->board();
  auto items = doc_->selectedItems();
  if (items.size() > 200) return out;  // markers of a whole board would hide it
  // The middle marker only when the side is long enough on screen to hold three.
  auto roomy = [&](Vec2 a, Vec2 c) { return px((c - a).len()) > 30; };
  auto figure = [&](ItemRef r, int part, const Graphic& g) {
    auto vs = edit::figureVertices(g);
    for (int k = 0; k < int(vs.size()); ++k) out.push_back({r, part, Marker::End, k});
    // The centres of its arcs: a drawn arc's, a polygon's arc sides' (any figure: a detail, a keepout, an area).
    if (g.kind == GraphicKind::Arc) out.push_back({r, part, Marker::Centre, 0});
    if (g.kind == GraphicKind::Poly)
      for (int k = 0; k < int(g.pts.size()); ++k)
        if (g.arcOf(size_t(k)) != 0) out.push_back({r, part, Marker::Centre, k});
    for (int k = 0; Vec2 m : edit::figureMiddles(g)) {
      double near = std::numeric_limits<double>::max();
      for (Vec2 v : vs) near = std::min(near, (v - m).len());
      if (px(near) > 15) out.push_back({r, part, Marker::Middle, k});
      ++k;
    }
  };
  std::vector<int> zips;  // the sections of the selected conductors: their axes take the handles
  std::vector<int> serps;  // the serpents of the selected pieces: their trapezoids take the handles
  for (ItemRef r : items) {
    if (r.type == ItemType::Track) {
      if (r.index >= int(b.tracks.size())) continue;
      const Track& t = b.tracks[r.index];
      if (t.zip >= 0) {
        if (!r::contains(zips, t.zip)) zips.push_back(t.zip);
        continue;
      }
      if (t.serp >= 0) {
        if (!r::contains(serps, t.serp)) serps.push_back(t.serp);
        continue;
      }
      out.push_back({r, 0, Marker::End, 0});
      out.push_back({r, 0, Marker::End, 1});
      if (roomy(t.a.v(), t.b.v())) out.push_back({r, 0, Marker::Middle, 0});
    } else if (r.type == ItemType::Keepout) {
      const auto& sh = b.keepouts[r.index].shape;
      for (int k = 0; k < int(sh.size()); ++k) figure(r, k, sh[k]);
    } else if (r.type == ItemType::Zone && !b.zones[r.index].filled.empty()) {
      continue;  // TopoR: a poured area's shape is not edited
    } else if (auto g = edit::figureOf(b, r)) {
      figure(r, 0, *g);
    }
  }
  for (int z : zips) {
    const auto& axis = b.zips[size_t(z)].axis;
    for (int k = 0; k <= int(axis.size()) && !axis.empty(); ++k) out.push_back({{ItemType::Track, -1}, 0, Marker::End, k, z});
    for (int k = 0; k < int(axis.size()); ++k)
      if (roomy(axis[k].a.v(), axis[k].b.v())) out.push_back({{ItemType::Track, -1}, 0, Marker::Middle, k, z});
  }
  for (int sp : serps)
    if (serps.size() <= 8 && serpentRun(b, sp))
      for (int k = 0; k < 8; ++k) out.push_back({{ItemType::Track, -1}, 0, k < 4 ? Marker::End : Marker::Middle, k, -1, sp});
  return out;
}

Vec2 BoardView::markerPos(const Marker& m) const {
  const Board& b = *doc_->board();
  if (m.serp >= 0) {
    const auto run = serpentRun(b, m.serp);
    if (!run || m.serp >= int(b.serpents.size())) return {};
    const auto c = serpentCorners(run->a, run->b, b.serpents[size_t(m.serp)]);
    switch (m.vertex) {
      case 4: return (c[0] + c[3]) * 0.5;
      case 5: return (c[1] + c[2]) * 0.5;
      case 6: return run->a;
      case 7: return run->b;
      default: return c[size_t(std::clamp(m.vertex, 0, 3))];
    }
  }
  if (m.zip >= 0) {
    const auto& axis = b.zips[size_t(m.zip)].axis;
    const int n = int(axis.size());
    if (n == 0) return {};
    if (m.kind == Marker::End) return m.vertex < n ? axis[size_t(m.vertex)].a.v() : axis.back().b.v();
    const Track& t = axis[size_t(std::min(m.vertex, n - 1))];
    return t.mid ? t.mid->v() : (t.a.v() + t.b.v()) * 0.5;
  }
  if (m.kind == Marker::Centre) {
    auto arc = markerArc(m);
    return arc ? (*arc)[2] : Vec2{};
  }
  if (m.item.type == ItemType::Track) {
    const Track& t = b.tracks[m.item.index];
    if (m.kind == Marker::End) return m.vertex ? t.b.v() : t.a.v();
    return t.mid ? t.mid->v() : (t.a.v() + t.b.v()) * 0.5;
  }
  auto g = edit::figureOf(b, m.item, m.part);
  if (!g) return {};
  auto pts = m.kind == Marker::End ? edit::figureVertices(*g) : edit::figureMiddles(*g);
  return m.vertex < int(pts.size()) ? pts[m.vertex] : Vec2{};
}

std::optional<std::array<Vec2, 3>> BoardView::markerArc(const Marker& m) const {
  const Board& b = *doc_->board();
  Vec2 a, c, mid;
  if (m.item.type == ItemType::Track) {
    if (m.item.index < 0 || m.item.index >= int(b.tracks.size()) || !b.tracks[m.item.index].mid) return std::nullopt;
    const Track& t = b.tracks[m.item.index];
    a = t.a.v();
    c = t.b.v();
    mid = t.mid->v();
  } else {
    auto f = edit::figureOf(b, m.item, m.part);
    if (!f) return std::nullopt;
    if (f->kind == GraphicKind::Arc) {
      a = f->a;
      c = f->b;
      mid = f->m;
    } else if (f->kind == GraphicKind::Poly && m.vertex >= 0 && m.vertex < int(f->pts.size()) && f->arcOf(size_t(m.vertex)) != 0) {
      a = f->pts[size_t(m.vertex)];
      c = f->pts[(size_t(m.vertex) + 1) % f->pts.size()];
      mid = arcMiddle(a, c, f->arcOf(size_t(m.vertex)));
    } else {
      return std::nullopt;
    }
  }
  const ArcGeom g = ArcGeom::fromThreePoints(a, mid, c);
  if (!g.valid) return std::nullopt;
  return std::array<Vec2, 3>{a, c, g.center};
}

std::optional<BoardView::Marker> BoardView::markerAt(QPointF screen) const {
  std::optional<Marker> best;
  double bd = 8;  // px (an arc's centre is the larger one; the others within 6)
  for (const Marker& m : markers()) {
    QPointF d = toScreen(markerPos(m)) - screen;
    double dist = std::hypot(d.x(), d.y());
    if (dist <= (m.kind == Marker::Centre ? bd : std::min(bd, 6.0))) {
      bd = dist;
      best = m;
    }
  }
  return best;
}

void BoardView::startDrag(Drag kind, Vec2 at, std::optional<Marker> marker) {
  drag_ = kind;
  fsByModel_ = false;
  dragMoved_ = false;
  dragScreen_ = lastMouse_;
  dragStart_ = at;
  dragFragment_ = selectedFragment();
  dragPivot_ = edit::pivotOf(*doc_->board(), dragFragment_);
  dragRotate_ = 0;
  dragMirror_ = false;
  dragMarker_ = marker ? *marker : Marker{};
  dragBefore_.reset();
  dragEaten_.clear();
  dragItems_ = doc_->selectedItems();
  dragComps_ = doc_->selectedComponents();
}

bool BoardView::dragSwallowing(Vec2 target, double tol, LayerMask layers, int net, const std::function<Vec2()>& anchor, const std::function<const Shape*()>& copper,
                               const std::function<void(Vec2)>& put) {
  Board& b = *doc_->board();
  for (Vec2 q : dragEaten_) put(q);
  // A vertex put on a pad or via is joined to it, and stays: dragged on, it would pull the segment out again.
  auto joined = [&] { return !dragEaten_.empty() && !copper() && edit::anchoredAt(b, dragEaten_.back(), LayerId(std::countr_zero(layers)), net); };
  for (int guard = 0; guard < 16 && !joined(); ++guard) {
    const std::optional<Vec2> q = edit::closedUpEnd(b, anchor(), copper(), layers, net, target, tol);
    if (!q) break;
    dragEaten_.push_back(*q);
    put(*q);
  }
  return !joined();
}

void BoardView::applyDrag() {
  ProfScope whole("drag.edit");
  Board& b = *doc_->board();
  {
    ProfScope ps("drag.restore");
    dragBefore_->apply(b);
  }
  Vec2 to = snapped(cursor_);
  Vec2 d = to - dragStart_;
  edit::Motion m;
  m.pivot = dragPivot_;
  m.rotate = dragRotate_;
  m.mirror = dragMirror_;
  switch (drag_) {
    case Drag::None:
    case Drag::Freestyle: break;
    case Drag::Serpent: {
      // A marker of a serpent's trapezoid. The corners (0–3) set the height there; the middles of the bases (4, 5)
      // move the base, both its heights by as much; the serpent's start and end (6, 7) slide along its line.
      // Shift: the other side of the chord follows (the trapezoid stays symmetric).
      const int serp = dragMarker_.serp;
      const auto run = serpentRun(b, serp);
      if (!run || serp >= int(b.serpents.size())) break;
      Serpent sp = b.serpents[size_t(serp)];
      const double C = (run->b - run->a).len();
      if (C < 1) break;
      const Vec2 dir = (run->b - run->a) / C, nA{dir.y, -dir.x};
      const double least = serpentMinHeight(run->width);
      const auto corner = serpentCorners(run->a, run->b, sp);
      double* h[4] = {&sp.h1, &sp.h2, &sp.h3, &sp.h4};
      const int part = dragMarker_.vertex;
      const Vec2 cursor = cursor_;  // (the heights are not on the grid: the chord need not be)
      if (part < 4) {
        const bool sideA = part == 0 || part == 3;
        const Vec2 end = part < 2 ? run->a : run->b;
        *h[part] = std::max(least, (cursor - end).dot(nA) * (sideA ? 1.0 : -1.0));
        if (dragSymmetric_) *h[part ^ 1] = *h[part];  // (0 ↔ 1 at the start, 2 ↔ 3 at the end)
        setSerpent(b, serp, sp);
      } else if (part < 6) {
        const bool sideA = part == 4;
        const Vec2 mid = sideA ? (corner[0] + corner[3]) * 0.5 : (corner[1] + corner[2]) * 0.5;
        const double by = (cursor - mid).dot(nA) * (sideA ? 1.0 : -1.0);
        for (int k : sideA ? std::array{0, 3} : std::array{1, 2}) *h[k] = std::max(least, *h[k] + by);
        if (dragSymmetric_)
          for (int k : sideA ? std::array{1, 2} : std::array{0, 3}) *h[k] = std::max(least, *h[k] + by);
        setSerpent(b, serp, sp);
      } else {
        const Vec2 end = part == 6 ? run->a : run->b;
        const Vec2 at = end + dir * (to - end).dot(dir);
        setSerpent(b, serp, sp, part == 6 ? &at : nullptr, part == 7 ? &at : nullptr);  // (refused: as it was)
      }
      break;
    }
    case Drag::Fragment: {
      // A via or a lone pad alone, not turned: it swallows the segments it closes up on its way.
      const edit::Fragment& f = dragFragment_;
      const bool plain = dragRotate_ == 0 && !dragMirror_ && f.tracks.empty() && f.zones.empty() && f.keepouts.empty() && f.texts.empty() && f.details.empty();
      // (When the thing's copper covers the segment's other end.)
      if (plain && f.vias.size() == 1 && f.components.empty()) {
        const int vi = f.vias[0];
        const Vec2 home = b.vias[size_t(vi)].pos.v();
        Shape disc;
        auto copper = [&]() -> const Shape* { return &(disc = Shape::circle(b.vias[size_t(vi)].pos.v(), b.vias[size_t(vi)].diameter / 2.0)); };
        auto put = [&](Vec2 q) {
          edit::Motion step;
          step.shift = q - b.vias[size_t(vi)].pos.v();
          edit::move(b, f, step);
        };
        const Vec2 target = home + d;
        if (dragSwallowing(target, b.vias[size_t(vi)].diameter / 2.0, b.vias[size_t(vi)].layers, b.vias[size_t(vi)].net,
                           [&] { return b.vias[size_t(vi)].pos.v(); }, copper, put))
          put(target);
        break;
      }
      if (plain && f.components.size() == 1 && f.vias.empty() && b.components[size_t(f.components[0])].pads.size() == 1) {
        const int pi = b.components[size_t(f.components[0])].pads[0];
        const Vec2 home = b.pads[size_t(pi)].pos.v();
        Shape shape;
        auto copper = [&]() -> const Shape* { return &(shape = b.pads[size_t(pi)].shapeGeom()); };
        auto put = [&](Vec2 q) {
          edit::Motion step;
          step.shift = q - b.pads[size_t(pi)].pos.v();
          edit::move(b, f, step);
        };
        const Vec2 target = home + d;
        const PadShape& ps = b.pads[size_t(pi)].shape;
        if (dragSwallowing(target, double(std::min(ps.w, ps.h)) / 2.0, b.pads[size_t(pi)].copper, b.pads[size_t(pi)].net,
                           [&] { return b.pads[size_t(pi)].pos.v(); }, copper, put))
          put(target);
        break;
      }
      m.shift = d;
      edit::move(b, dragFragment_, m);
      if (dragFragment_.touchesOutline(b)) syncOutline();
      break;
    }
    case Drag::Segment: {
      // A straight segment (of a wire or a drawn line) moves across itself, so its neighbours keep their
      // directions roughly.
      bool track = !dragFragment_.tracks.empty();
      Vec2 a = track ? b.tracks[dragFragment_.tracks[0]].a.v() : b.graphics[dragFragment_.details[0]].a;
      Vec2 c = track ? b.tracks[dragFragment_.tracks[0]].b.v() : b.graphics[dragFragment_.details[0]].b;
      bool arc = track ? b.tracks[dragFragment_.tracks[0]].isArc() : b.graphics[dragFragment_.details[0]].kind == GraphicKind::Arc;
      Vec2 n = (c - a).perp().normalized();
      // With the grid on, the moved segment's start goes to the grid along the normal.
      m.shift = arc || n.len2() == 0 ? d : snappedOnLine(a + n * d.dot(n), n) - a;
      if (track) edit::move(b, dragFragment_, m);
      else edit::moveFigureSide(b.graphics, dragFragment_.details[0], m.shift);
      if (dragFragment_.touchesOutline(b)) syncOutline();
      break;
    }
    case Drag::AxisPiece: {
      // As a segment of a wire: a straight piece of the axis across itself, to the grid along its normal.
      const Track& t = b.zips[size_t(dragZip_)].axis[size_t(dragPiece_)];
      Vec2 n = (t.b.v() - t.a.v()).perp().normalized();
      Vec2 shift = t.isArc() || n.len2() == 0 ? d : snappedOnLine(t.a.v() + n * d.dot(n), n) - t.a.v();
      moveAxisPiece(b, dragZip_, dragPiece_, shift);
      selectSection(dragZip_);
      break;
    }
    case Drag::Centre:
      // The centre along the chord's bisector: the ends stay, the arc bends round it the way it turned.
      if (dragMarker_.item.type == ItemType::Track) {
        Track& t = b.tracks[dragMarker_.item.index];
        if (t.mid) t.mid = Point(arcMiddle(t.a.v(), t.b.v(), arcAngleAbout(t.a.v(), t.b.v(), to, arcAngle(t.a.v(), t.mid->v(), t.b.v()))));
      } else {
        editMarked([&](std::vector<Graphic>& list, int i) {
          Graphic& g = list[i];
          if (g.kind == GraphicKind::Arc) g.m = arcMiddle(g.a, g.b, arcAngleAbout(g.a, g.b, to, arcAngle(g.a, g.m, g.b)));
          const size_t k = size_t(dragMarker_.vertex);
          if (g.kind == GraphicKind::Poly && k < g.pts.size() && g.arcOf(k) != 0) {
            g.arcs.resize(g.pts.size(), 0);
            g.arcs[k] = arcAngleAbout(g.pts[k], g.pts[(k + 1) % g.pts.size()], to, g.arcs[k]);
          }
        });
      }
      break;
    case Drag::Vertex:
      if (dragMarker_.zip >= 0) {
        // A vertex of the axis (an end: the clasp), held to its neighbour in the angle mode.
        const auto& axis = b.zips[size_t(dragMarker_.zip)].axis;
        const int k = dragMarker_.vertex;
        Vec2 other = k > 0 ? axis[size_t(k - 1)].a.v() : axis[0].b.v();
        moveAxisVertex(b, dragMarker_.zip, k, constrained(other, to));
        selectSection(dragMarker_.zip);
      } else if (dragMarker_.item.type == ItemType::Track) {
        // The end of a segment: it swallows the segments it closes up — its own, or one that meets it there —,
        // the vertex at their other end is the dragged one from then on; on a pad or via it stays joined.
        const int ti = dragMarker_.item.index, end = dragMarker_.vertex;
        const double px = (toWorld(QPointF(6, 0)) - toWorld(QPointF(0, 0))).len();
        auto anchor = [&] { return dragMarker_.vertex ? b.tracks[size_t(ti)].b.v() : b.tracks[size_t(ti)].a.v(); };
        auto put = [&](Vec2 q) { edit::moveVertex(b, ti, end, q); };
        // (Within six pixels of the other end, between three quarters of the wire's width and two widths.)
        const double w = double(b.tracks[size_t(ti)].width);
        if (dragSwallowing(to, std::clamp(px, 0.75 * w, 2.0 * w), LayerMask(1) << b.tracks[size_t(ti)].layer, b.tracks[size_t(ti)].net, anchor,
                           [] { return static_cast<const Shape*>(nullptr); }, put)) {
          const Track& t = b.tracks[size_t(ti)];
          const Vec2 other = end ? t.a.v() : t.b.v();
          edit::moveVertex(b, ti, end, dragEaten_.empty() ? constrained(other, to) : to);
        }
      } else {
        editMarked([&](std::vector<Graphic>& list, int i) {
          // The angle mode holds the dragged vertex to its previous neighbour, as a wire's end to the other.
          auto vs = edit::figureVertices(list[i]);
          int k = dragMarker_.vertex;
          Vec2 from = vs.size() > 1 ? vs[(k + vs.size() - 1) % vs.size()] : vs[k];
          edit::moveFigureVertex(list, i, k, list[i].kind == GraphicKind::Circle ? to : constrained(from, to));
        });
      }
      break;
    case Drag::Bend:
      if (dragMarker_.zip >= 0) {
        // The middle of a piece of the axis: an arc bends, a straight piece gets a new vertex there.
        const Track& t = b.zips[size_t(dragMarker_.zip)].axis[size_t(dragMarker_.vertex)];
        bendAxis(b, dragMarker_.zip, dragMarker_.vertex, t.isArc() ? to : constrained(t.a.v(), to));
        selectSection(dragMarker_.zip);
      } else if (dragMarker_.item.type == ItemType::Track) {
        int ti = dragMarker_.item.index;
        const Track& t = b.tracks[ti];
        if (t.isArc()) {
          edit::bendTrack(b, ti, to);
        } else {
          // The middle of a straight segment becomes a new bend of the wire.
          Vec2 mid = (t.a.v() + t.b.v()) * 0.5;
          Vec2 a = t.a.v();
          edit::splitTrack(b, ti, mid);
          edit::moveVertex(b, ti, 1, constrained(a, to));
        }
      } else {
        editMarked([&](std::vector<Graphic>& list, int i) {
          // The angle mode holds a new vertex to the side's start; arcs and rectangle sides go where they are put.
          const Graphic& g = list[i];
          bool free = g.kind != GraphicKind::Line && (g.kind != GraphicKind::Poly || g.arcOf(dragMarker_.vertex) != 0);
          Vec2 from = edit::figureVertices(g)[g.kind == GraphicKind::Line ? 0 : dragMarker_.vertex];
          edit::bendFigure(list, i, dragMarker_.vertex, free ? to : constrained(from, to));
        });
      }
      break;
  }
  doc_->invalidate();
  refresh();
}

// ---------------------------------------------------------------- creation tools

void BoardView::startDraw(DrawTarget target, DrawShape shape) {
  if (!doc_->hasBoard()) return;
  drawSticky_ = QApplication::keyboardModifiers() & Qt::ShiftModifier;
  drawTarget_ = target;
  drawShape_ = shape;
  setMode(Mode::Draw);
}

// ---------------------------------------------------------------- the swap tool

void BoardView::startSwap(SwapKind kind) {
  if (!doc_->hasBoard()) return;
  swapKind_ = kind;
  swapPicked_ = -1;  // (one picked for the other kind is no first of this one)
  swapMarks();
  setMode(Mode::Swap);
}

void BoardView::swapMarks() {
  const Board& b = *doc_->board();
  swapGroups_ = swapKind_ == SwapKind::Pins ? pinGroups(b) : gateGroups(b);
  swapPlace_ = swapPlaces(b, swapGroups_);
  if (swapPicked_ >= int(swapPlace_.size()) || (swapPicked_ >= 0 && swapPlace_[size_t(swapPicked_)].group < 0)) swapPicked_ = -1;
}

// As TopoR: a letter [A–Z, a–z] and one of six colours; the colours go round, then the letter changes.
QChar BoardView::swapLetter(int group) {
  const int n = (group / 6) % 52;
  return QChar(n < 26 ? 'A' + n : 'a' + (n - 26));
}

QColor BoardView::swapColor(int group) {
  static const QRgb six[] = {0xd040c0, 0x30a8d8, 0xd8a020, 0x40b050, 0xd85040, 0x7868e0};
  return QColor::fromRgb(six[((group % 6) + 6) % 6]);
}

int BoardView::swapPadAt(Vec2 w) const {
  const Board& b = *doc_->board();
  const LayerMask vis = visibleCopper();
  for (int pi = 0; pi < int(b.pads.size()) && pi < int(swapPlace_.size()); ++pi) {
    const Pad& p = b.pads[size_t(pi)];
    if (swapPlace_[size_t(pi)].group < 0 || !(p.copper & vis)) continue;
    if (p.component >= 0 && !componentVisible(p.component)) continue;
    if (p.shapeGeom().contains(w)) return pi;
  }
  return -1;
}

void BoardView::swapClick(int pad) {
  Board& b = *doc_->board();
  auto name = [&](int pi) {
    const Pad& p = b.pads[size_t(pi)];
    return QString("%1-%2").arg(QString::fromStdString(b.components[size_t(p.component)].ref), QString::fromStdString(p.number));
  };
  const int picked = swapPicked_;
  swapPicked_ = -1;
  if (pad >= 0 && picked < 0) {  // the first click picks
    swapPicked_ = pad;
    emit status(swapKind_ == SwapKind::Pins ? tr("Выбран контакт %1: щёлкните эквивалентный ему контакт").arg(name(pad))
                                            : tr("Выбран вентиль контакта %1: щёлкните контакт эквивалентного вентиля").arg(name(pad)));
    refresh();
    return;
  }
  // The second on one of the same group exchanges; elsewhere it lets the first go, as TopoR does.
  const SwapPlace a = picked >= 0 ? swapPlace_[size_t(picked)] : SwapPlace{}, c = pad >= 0 ? swapPlace_[size_t(pad)] : SwapPlace{};
  if (picked < 0 || pad < 0 || a.group != c.group || a.member == c.member) {
    refresh();
    return;
  }
  auto before = doc_->beginEdit();
  auto netName = [&](int n) { return n >= 0 ? QString::fromStdString(b.nets[size_t(n)].name) : QString(); };
  SwappedPads done;
  const SwapRefusal why = swapKind_ == SwapKind::Pins ? swapPins(b, picked, pad, &done) : swapGates(b, picked, pad, &done);
  if (why != SwapRefusal::None) {
    emit status(why == SwapRefusal::Locked ? tr("К контактам подходят зафиксированные проводники или переходы: переназначение запрещено")
                                            : tr("Контакты не эквивалентны"));
    refresh();
    return;
  }
  doc_->invalidateModel();  // (the pins' nets are other)
  doc_->commitEdit(before, swapKind_ == SwapKind::Pins ? tr("Переназначение выводов") : tr("Переназначение вентилей"));
  const QString group = tr("Переназначение");
  for (auto [pa, pb] : done)  // (the nets after the exchange: the first pin has the second's)
    doc_->addLog({LogMessage::Kind::Info, group,
                  tr("Переназначены цепи эквивалентных контактов ‘%1’ и ‘%2’. Цепи: ‘%3’, ‘%4’")
                      .arg(name(pa), name(pb), netName(b.pads[size_t(pb)].net), netName(b.pads[size_t(pa)].net))});
  emit status(swapKind_ == SwapKind::Pins ? tr("Переназначены выводы %1 и %2").arg(name(picked), name(pad))
                                          : tr("Переназначены вентили контактов %1 и %2").arg(name(picked), name(pad)));
}

// The letters of the groups, in the pads (the colours are the overlay scene's).
void BoardView::drawSwap(QPainter& p) {
  const Board& b = *doc_->board();
  const LayerMask vis = visibleCopper();
  const BBox view = viewBox(64);
  QFont f = font();
  f.setBold(true);
  int fontSize = -1;
  for (int pi = 0; pi < int(b.pads.size()) && pi < int(swapPlace_.size()); ++pi) {
    const Pad& pad = b.pads[size_t(pi)];
    const int g = swapPlace_[size_t(pi)].group;
    if (g < 0 || !(pad.copper & vis) || !view.intersects(padBox(pad))) continue;
    if (pad.component >= 0 && !componentVisible(pad.component)) continue;
    const double size = px(double(std::min(pad.shape.w, pad.shape.h)));
    if (size < 9) continue;
    // Gates: the gate's number within its group after the letter (ours: which pins are of one gate).
    const bool gates = swapKind_ == SwapKind::Gates;
    const int fs = std::clamp(int(size * (gates ? 0.5 : 0.7)), 7, 22);
    if (fs != fontSize) {
      f.setPixelSize(fontSize = fs);
      p.setFont(f);
    }
    p.setPen(Qt::white);
    const QPointF at = toScreen(pad.pos.v());
    QString text(swapLetter(g));
    if (gates) text += QString::number(swapPlace_[size_t(pi)].member + 1);
    p.drawText(QRectF(at.x() - size, at.y() - size, 2 * size, 2 * size), Qt::AlignCenter, text);
  }
}

void BoardView::startVias(ViaKind kind) {
  if (!doc_->hasBoard()) return;
  viaKind_ = kind;
  viaStart_.reset();
  setMode(Mode::Via);
  if (kind != ViaKind::Single)
    emit status(kind == ViaKind::Row ? tr("Ряд переходов: щёлкните центр первого перехода")
                                     : tr("Матрица переходов: щёлкните угол прямоугольника"));
}

// Via centres of a row (along the line to `to`) or a matrix (filling the rectangle), one via diameter
// plus the clearance apart.
std::vector<Vec2> BoardView::viaSites(Vec2 to) const {
  std::vector<Vec2> out;
  if (!viaStart_) return out;
  const Board& b = *doc_->board();
  const NetClass& nc = b.classOf(viaNet_);
  double pitch = double(nc.viaDiameter + b.clearance(viaNet_, -1));
  if (pitch <= 0) return out;
  Vec2 a = *viaStart_, d = to - a;
  if (viaKind_ == ViaKind::Row) {
    int n = int(d.len() / pitch) + 1;
    Vec2 dir = d.normalized();
    for (int i = 0; i < n && i < 1000; ++i) out.push_back(a + dir * (pitch * i));
  } else {
    int nx = int(std::abs(d.x) / pitch) + 1, ny = int(std::abs(d.y) / pitch) + 1;
    double sx = d.x < 0 ? -pitch : pitch, sy = d.y < 0 ? -pitch : pitch;
    for (int j = 0; j < ny && nx * ny <= 10000; ++j)
      for (int i = 0; i < nx; ++i) out.push_back(a + Vec2{sx * i, sy * j});
  }
  return out;
}

void BoardView::startText() {
  if (!doc_->hasBoard()) return;
  drawSticky_ = QApplication::keyboardModifiers() & Qt::ShiftModifier;
  setMode(Mode::Text);
}

void BoardView::drawClick(Vec2 w) {
  if (!drawPts_.empty() && (w - drawPts_.back()).len() * scale_ < 1) return;  // the second click of a double click
  drawPts_.push_back(w);
  size_t need = 0;
  switch (drawShape_) {
    case DrawShape::Rect:
    case DrawShape::Disk:
    case DrawShape::Circle: need = 2; break;
    case DrawShape::ArcC:
    case DrawShape::ArcP: need = 3; break;
    case DrawShape::Poly:
    case DrawShape::Line: break;
  }
  if (need && drawPts_.size() >= need) finishShape();
  refresh();
}

// The figure of a drawing tool from its points (empty if they do not make one yet).
std::vector<Graphic> figureOf(DrawShape shape, const std::vector<Vec2>& pts) {
  std::vector<Graphic> out;
  Graphic g;
  switch (shape) {
    case DrawShape::Poly:
      if (pts.size() < 3) break;
      g.kind = GraphicKind::Poly;
      g.pts = pts;
      g.filled = true;
      out.push_back(g);
      break;
    case DrawShape::Rect:
      if (pts.size() < 2 || pts[0].x == pts[1].x || pts[0].y == pts[1].y) break;
      g.kind = GraphicKind::Rect;  // edited as a rectangle
      g.a = pts[0];
      g.b = pts[1];
      g.filled = true;
      out.push_back(g);
      break;
    case DrawShape::Disk:
    case DrawShape::Circle:
      if (pts.size() < 2 || pts[0] == pts[1]) break;
      g.kind = GraphicKind::Circle;
      g.a = pts[0];
      g.b = pts[0] + Vec2{(pts[1] - pts[0]).len(), 0};
      g.filled = shape == DrawShape::Disk;
      out.push_back(g);
      break;
    case DrawShape::Line:
      for (size_t i = 1; i < pts.size(); ++i) {
        g.kind = GraphicKind::Line;
        g.a = pts[i - 1];
        g.b = pts[i];
        out.push_back(g);
      }
      break;
    case DrawShape::ArcC: {
      if (pts.size() < 3) break;
      // Counter-clockwise on screen from the start to the direction of the end (Y down: decreasing angles).
      Vec2 c = pts[0], st = pts[1], en = pts[2];
      double a0 = std::atan2(st.y - c.y, st.x - c.x), a1 = std::atan2(en.y - c.y, en.x - c.x);
      double sweep = -normalizeAngle(a0 - a1);
      if (sweep == 0) sweep = -2 * kPi;
      auto arc = ArcGeom::fromCenter(c, st, sweep);
      if (!arc.valid) break;
      g.kind = GraphicKind::Arc;
      g.a = arc.start();
      g.m = arc.mid();
      g.b = arc.end();
      out.push_back(g);
      break;
    }
    case DrawShape::ArcP: {
      if (pts.size() < 3) break;
      if (!ArcGeom::fromThreePoints(pts[0], pts[2], pts[1]).valid) break;
      g.kind = GraphicKind::Arc;
      g.a = pts[0];
      g.m = pts[2];
      g.b = pts[1];
      out.push_back(g);
      break;
    }
  }
  return out;
}

void BoardView::finishShape() {
  if (mode_ != Mode::Draw) return;
  auto fig = figureOf(drawShape_, drawPts_);
  drawPts_.clear();
  if (fig.empty()) {
    refresh();
    return;
  }
  createShape(std::move(fig));
  if (!drawSticky_) setMode(Mode::Select);
  refresh();
}

void BoardView::createShape(std::vector<Graphic> fig) {
  Board& b = *doc_->board();
  LayerId active = doc_->activeLayer();
  LayerId copper = doc_->activeCopper();
  if (b.layers[copper].plane) copper = b.topCopper();
  // A copper area: one closed figure (a polygon, a rectangle, a disc), or lines and arcs end to start — a stripe
  // of copper —, all as drawn (the arcs are arcs; they become chords in the copper only).
  Zone area;
  if (drawTarget_ == DrawTarget::Copper) {
    area.layer = copper;
    area.lineWidth = b.trackWidth(kNoNet, copper);
    if (fig.front().closed()) fig.resize(1);
    area.setShape(fig);
    if (area.outline.size() < (area.open() ? 2u : 3u)) return;
    refreshSolidZone(area);
  }
  auto before = doc_->beginEdit();
  ItemRef made;
  QString title;
  switch (drawTarget_) {
    case DrawTarget::Board: {
      LayerId edge = -1;
      for (LayerId l = 0; l < LayerId(b.layers.size()) && edge < 0; ++l)
        if (b.layers[l].kind == LayerKind::Edge) edge = l;
      if (edge < 0) edge = b.addLayer("Board_outline", LayerKind::Edge, Side::None);
      // An outline without drawings (Specctra) becomes drawings first, so that it is built again with the new one.
      if (!r::contains(b.graphics, edge, &Graphic::layer))
        for (auto& loop : b.outline) {
          Graphic g;
          g.kind = GraphicKind::Poly;
          g.layer = edge;
          g.pts = loop;
          g.width = mmToNm(0.2);
          b.graphics.push_back(g);
        }
      for (auto& g : fig) {
        g.layer = edge;
        g.width = mmToNm(0.2);
        g.filled = false;
        b.graphics.push_back(g);
      }
      made = {ItemType::Detail, int(b.graphics.size()) - 1};
      syncOutline();
      title = tr("Создать контур платы");
      break;
    }
    case DrawTarget::Keepout: {
      Keepout k;
      k.layers = LayerMask(1) << copper;
      k.shape = std::move(fig);
      b.keepouts.push_back(std::move(k));
      made = {ItemType::Keepout, int(b.keepouts.size()) - 1};
      title = tr("Создать запрет");
      break;
    }
    case DrawTarget::Copper: {
      b.zones.push_back(std::move(area));
      made = {ItemType::Zone, int(b.zones.size()) - 1};
      title = tr("Создать область металлизации");
      break;
    }
    case DrawTarget::Detail: {
      // On the active layer when it is not copper, else on the first mechanical (or documenting) layer.
      LayerId layer = active >= 0 && b.layers[active].kind != LayerKind::Copper && b.layers[active].kind != LayerKind::Edge ? active : -1;
      for (LayerKind kind : {LayerKind::Other, LayerKind::Fab, LayerKind::Silk})
        for (LayerId l = 0; l < LayerId(b.layers.size()) && layer < 0; ++l)
          if (b.layers[l].kind == kind) layer = l;
      if (layer < 0) layer = b.addLayer("Mechanical", LayerKind::Other, Side::None);
      for (auto& g : fig) {
        g.layer = layer;
        g.width = mmToNm(0.1);
        b.graphics.push_back(g);
      }
      made = {ItemType::Detail, int(b.graphics.size()) - 1};
      title = tr("Создать деталь");
      break;
    }
  }
  doc_->commitEdit(before, title);
  doc_->setSelection({made}, {});
}

void BoardView::drawDrawing(QPainter& p) {
  if (drawPts_.empty()) return;
  std::vector<Vec2> pts = drawPts_;
  pts.push_back(constrained(drawPts_.back(), snapped(cursor_)));
  QColor c(0xff, 0xff, 0x60);
  p.setPen(QPen(c, 1, Qt::DashLine));
  p.setBrush(Qt::NoBrush);
  // (The figure itself is in the overlay's scene: buildOverlayScene.)
  if (drawShape_ == DrawShape::ArcC && pts.size() == 2) {
    // The radius so far.
    p.drawLine(toScreen(pts[0]), toScreen(pts[1]));
    double r = px((pts[1] - pts[0]).len());
    p.drawEllipse(toScreen(pts[0]), r, r);
    return;
  }
  p.setPen(QPen(c, 1));
  p.setBrush(c);
  for (Vec2 v : drawPts_) p.drawEllipse(toScreen(v), 2.5, 2.5);
}

topo::FreestyleTarget BoardView::freestyleTarget() const {
  topo::FreestyleTarget tg;
  tg.fragment = selectedFragment();
  tg.fragment.tracks.clear();  // (wires are not moved with the objects: their shape is computed)
  tg.fragment.zones.clear();
  return tg;
}

void BoardView::freestyleBy(Vec2 shift, double rotate) {
  if (shift.len2() == 0 && rotate == 0) return;
  Board& b = *doc_->board();
  Vec2 pivot = fsTarget_.vertex ? *fsTarget_.vertex : edit::pivotOf(b, fsTarget_.fragment);
  // On the live model: the target's owners move in it (and what they push), the wires round them are drawn from it.
  const topo::FreestyleResult r = topo::freestyle(b, doc_->topology(), fsTarget_, shift, rotate, pivot, push_);
  fsByModel_ = true;
  fsLast_ += r.moved;
  if (r.lockedWire) emit status(tr("К объекту подходит зафиксированный проводник: перемещение запрещено"));
  else if (r.blocked)
    emit status(push_ == topo::Push::None ? tr("Перемещение остановлено: дальше объект не проходит")
                                          : tr("Перемещение ограничено зазорами: объекты, которые нельзя подтолкнуть"));
  doc_->invalidate();
  refresh();
}

void BoardView::freestyleWireBy() {
  const std::optional<topo::WireThrough> way = topo::wireThrough(*doc_->board(), doc_->topology(), fsWire_, snapped(cursor_));
  fsWay_ = way ? way->tracks : std::vector<Track>{};
  fsCastled_ = way ? int(way->castled.size()) : 0;
  if (way) fsWay_.insert(fsWay_.end(), way->others.begin(), way->others.end());  // (a castling: the wires that change sides with it)
  fsWaySqueezed_ = way && way->squeezed;
  emit status(!way ? tr("Через эту точку проводник не проходит")
              : fsWaySqueezed_ && fsCastled_ > 0 ? tr("Рокировка: проводник и ещё %1 поменяются сторонами, но места не хватает — будут нарушения зазоров").arg(fsCastled_)
              : fsWaySqueezed_ ? tr("Путь проводника: места не хватает, проводник будет втиснут")
              : fsCastled_ > 0 ? tr("Рокировка: проводник и ещё %1 лягут по новому пути после отпускания мыши").arg(fsCastled_)
                               : tr("Путь проводника после отпускания мыши"));
  update();  // (the board is as it was: the way is drawn over its picture)
}

void BoardView::finishDrag() {
  Drag kind = drag_;
  drag_ = Drag::None;
  if (kind == Drag::FreestyleWire && dragMoved_) {
    // The wire laid the way shown: its tracks give way to it, the model follows, the shapes are computed.
    const bool shown = !fsWay_.empty();
    fsWay_.clear();
    dragMoved_ = false;
    if (shown && topo::leadWireThrough(*doc_->board(), doc_->topology(), fsWire_, snapped(cursor_))) {
      auto items = doc_->selectedItems();
      std::erase_if(items, [](ItemRef r) { return r.type == ItemType::Track; });  // (drawn anew: other tracks)
      doc_->setSelection(std::move(items), doc_->selectedComponents());
      doc_->commitEdit(*dragBefore_, tr("Переложить проводник"), false);
      doc_->markTopologyFresh();
      emit status(tr("Проводник переложен"));
    } else {
      emit status(tr("Через эту точку проводник не проходит: оставлен как был"));
    }
    dragBefore_.reset();
    doc_->invalidate();
    refresh();
    return;
  }
  if (placing_) {
    placing_ = false;
    if (dragFragment_.touchesOutline(*doc_->board())) syncOutline();
    doc_->invalidate();
    doc_->commitEdit(*pasteBefore_, tr("Вставить"));
    pasteBefore_.reset();
    dragBefore_.reset();
    emit status(tr("Вставлено"));
    refresh();
    return;
  }
  if (!dragMoved_) {
    if (cyclePending_) {
      // The next thing under the cursor, past those the clicks here have taken; after the last, the first again.
      cyclePending_ = false;
      Pick next = pick(cyclePos_);
      if (!next.item && next.component < 0) {
        cycleSkipItems_.clear();
        cycleSkipComps_.clear();
        next = pick(cyclePos_);
      }
      if (next.item || next.component >= 0) {
        clickSelect(next, {});
        cycleTook(next);
      }
    } else if (pendingClick_) {
      clickSelect(*pendingClick_, {});
    }
    pendingClick_.reset();
    return;
  }
  cyclePending_ = false;
  cycleSkipItems_.clear();  // (a drag: the next click here starts from the top)
  cycleSkipComps_.clear();
  Board& b = *doc_->board();
  if (kind == Drag::Vertex && dragMarker_.item.type != ItemType::Track)
    editMarked([](std::vector<Graphic>& list, int i) { edit::tidyFigure(list[i]); });
  auto map = edit::removeDegenerate(b);
  auto items = doc_->selectedItems();
  std::erase_if(items, [&](ItemRef& r) {
    if (r.type != ItemType::Track) return false;
    r.index = r.index < int(map.size()) ? map[r.index] : -1;
    return r.index < 0;
  });
  if (kind == Drag::Serpent) {  // (laid anew: other tracks)
    items.clear();
    for (int i = 0; i < int(b.tracks.size()); ++i)
      if (b.tracks[size_t(i)].serp == dragMarker_.serp) items.push_back({ItemType::Track, i});
    doc_->invalidateModel();
  }
  const int zip = kind == Drag::AxisPiece ? dragZip_ : dragMarker_.zip;
  if ((kind == Drag::AxisPiece || ((kind == Drag::Vertex || kind == Drag::Bend) && zip >= 0)) && zip < int(b.zips.size())) items = sectionTracks(zip);
  QString title = kind == Drag::Serpent ? tr("Изменить змейку")
                  : kind == Drag::Freestyle ? tr("Перемещение Freestyle")
                  : kind == Drag::Fragment ? (dragFragment_.components.empty() ? tr("Переместить") : tr("Переместить компонент"))
                  : kind == Drag::Segment ? tr("Переместить сегмент")
                  : kind == Drag::AxisPiece || dragMarker_.zip >= 0 ? tr("Изменить форму дифф. пары")
                  : dragMarker_.item.type == ItemType::Track ? tr("Изменить форму проводника")
                                                             : tr("Изменить форму");
  if (kind == Drag::Freestyle && fsByModel_) {
    // The model moved with the board: handed back as it is (followed again, it would move twice).
    doc_->commitEdit(*dragBefore_, title, false);
    doc_->markTopologyFresh();
  } else {
    doc_->commitEdit(*dragBefore_, title);
  }
  fsByModel_ = false;
  dragBefore_.reset();
  doc_->setSelection(std::move(items), doc_->selectedComponents());
  refresh();
}

void BoardView::dropTools() {
  placing_ = false;
  pasteBefore_.reset();
  drag_ = Drag::None;
  dragMoved_ = false;
  dragBefore_.reset();
  pendingClick_.reset();
  fsByModel_ = false;
  fsWay_.clear();
  route_ = {};
  drawPts_.clear();
  viaStart_.reset();
  swapPicked_ = -1;
}

void BoardView::cancelDrag() {
  if (placing_) {
    placing_ = false;
    pasteBefore_->apply(*doc_->board());
    pasteBefore_.reset();
    dragMoved_ = false;
    dragBefore_.reset();
    drag_ = Drag::None;
    doc_->invalidate();
    doc_->clearSelection();
    emit status(tr("Вставка отменена"));
    refresh();
    return;
  }
  if (dragMoved_ && dragBefore_) {
    dragBefore_->apply(*doc_->board());
    doc_->invalidate();
    if (fsByModel_) doc_->invalidateModel();  // the steps moved the model too
    // The steps may have selected the pieces they made: the selection is as the drag found it.
    if (doc_->selectedItems() != dragItems_ || doc_->selectedComponents() != dragComps_) doc_->setSelection(dragItems_, dragComps_);
  }
  fsByModel_ = false;
  fsWay_.clear();
  drag_ = Drag::None;
  dragMoved_ = false;
  dragBefore_.reset();
  pendingClick_.reset();
  refresh();
}

void BoardView::changeTrackWidth() {
  if (!doc_->hasBoard()) return;
  Board& b = *doc_->board();
  Coord cur = route_.on ? route_.width : 0;
  std::vector<int> nets;
  LayerId layer = route_.on ? route_.layer : doc_->activeCopper();
  if (route_.on) nets.push_back(route_.net);
  for (ItemRef r : doc_->selectedItems())
    if (r.type == ItemType::Track) {
      cur = b.tracks[r.index].width;
      layer = b.tracks[r.index].layer;
      if (!r::contains(nets, b.tracks[r.index].net)) nets.push_back(b.tracks[r.index].net);
    }
  if (!route_.on && nets.empty()) return;
  if (!route_.on && r::any_of(doc_->selectedItems(), [&](ItemRef r) { return r.type == ItemType::Track && b.tracks[r.index].zip >= 0; })) {
    emit status(tr("Ширина проводников застёгнутой дифф. пары задаётся правилом волнового сопротивления"));
    return;
  }
  std::erase(nets, kNoNet);
  auto w = askTrackWidth(this, doc_, nets, layer, cur > 0 ? cur : b.netClasses[0].trackWidth);
  if (!w) return;
  if (route_.on) {
    route_.width = *w;
    route_.widthOwn = true;
    refresh();
    return;
  }
  auto before = doc_->beginEdit();
  for (ItemRef r : doc_->selectedItems())
    if (r.type == ItemType::Track) b.tracks[r.index].width = *w;
  doc_->commitEdit(before, tr("Изменить ширину"));
}

// The zipped sections the selected tracks are conductors of.
std::vector<int> BoardView::selectedZips() const {
  std::vector<int> out;
  if (!doc_->hasBoard()) return out;
  const Board& b = *doc_->board();
  for (ItemRef r : doc_->selectedItems())
    if (r.type == ItemType::Track && r.index < int(b.tracks.size()) && b.tracks[r.index].zip >= 0 && !r::contains(out, b.tracks[r.index].zip))
      out.push_back(b.tracks[r.index].zip);
  return out;
}

std::vector<int> BoardView::selectedSerpents() const {
  std::vector<int> out;
  if (!doc_->hasBoard()) return out;
  const Board& b = *doc_->board();
  for (ItemRef r : doc_->selectedItems())
    if (r.type == ItemType::Track && r.index < int(b.tracks.size()) && b.tracks[r.index].zip < 0 && b.tracks[r.index].serp >= 0 &&
        !r::contains(out, b.tracks[r.index].serp))
      out.push_back(b.tracks[r.index].serp);
  return out;
}

bool BoardView::selectionIsSerpents() const {
  if (!doc_->hasBoard()) return false;
  const Board& b = *doc_->board();
  const auto items = doc_->selectedItems();
  return !items.empty() && doc_->selectedComponents().empty() && r::all_of(items, [&](ItemRef r) {
    return r.type == ItemType::Track && r.index < int(b.tracks.size()) && b.tracks[r.index].zip < 0 && b.tracks[r.index].serp >= 0;
  });
}

void BoardView::serpentSelection() {
  if (!doc_->hasBoard()) return;
  Board& b = *doc_->board();
  std::vector<int> tracks;
  for (ItemRef r : doc_->selectedItems())
    if (r.type == ItemType::Track) tracks.push_back(r.index);
  if (tracks.empty()) {
    emit status(tr("Преобразовать в змейку: выделите прямой фрагмент проводника"));
    return;
  }
  if (selectionIsSerpents()) {  // «Преобразовать в проводник»
    std::vector<int> serps = selectedSerpents();
    r::sort(serps, std::greater{});  // (taken away from the last: the others keep their numbers)
    auto before = doc_->beginEdit();
    for (int sp : serps) unmakeSerpent(b, sp);
    doc_->invalidateModel();
    doc_->commitEdit(before, tr("Преобразовать в проводник"), false);
    emit status(tr("Змейка преобразована в проводник"));
    return;
  }
  auto before = doc_->beginEdit();
  std::string why;
  const int serp = makeSerpent(b, tracks, &why);
  if (serp < 0) {  // (nothing changed: makeSerpent checks everything first)
    static const std::map<std::string, const char*> said{
        {"an arc", QT_TR_NOOP("в выделении есть дуга")},
        {"a conductor of a zipped pair", QT_TR_NOOP("проводник застёгнутой дифф. пары")},
        {"a serpent already", QT_TR_NOOP("в выделении есть участок змейки")},
        {"fixed", QT_TR_NOOP("проводник зафиксирован")},
        {"not one wire", QT_TR_NOOP("выделены участки разных проводников")},
        {"not one after another", QT_TR_NOOP("участки не идут подряд")},
        {"not a straight fragment", QT_TR_NOOP("фрагмент не прямой")},
        {"too short", QT_TR_NOOP("фрагмент слишком короткий")},
        {"too short for a bend", QT_TR_NOOP("фрагмент короче двух шагов змейки")},
    };
    const auto it = said.find(why);
    emit status(tr("Преобразовать в змейку нельзя: %1").arg(it != said.end() ? tr(it->second) : QString::fromStdString(why)));
    return;
  }
  doc_->invalidateModel();
  doc_->commitEdit(before, tr("Преобразовать в змейку"), false);
  std::vector<ItemRef> sel;
  for (int i = 0; i < int(b.tracks.size()); ++i)
    if (b.tracks[size_t(i)].serp == serp) sel.push_back({ItemType::Track, i});
  doc_->setSelection(sel, {});
  emit status(tr("Змейка создана: задайте требуемую длину на вкладке «Задержка» или меняйте трапецию маркерами"));
}

// «Застегнуть проводники»: the selected tracks of two nets (any: zipTracks), a chain each on one layer.
void BoardView::zipSelection() {
  if (!doc_->hasBoard()) return;
  Board& b = *doc_->board();
  std::vector<int> tracks;
  for (ItemRef r : doc_->selectedItems())
    if (r.type == ItemType::Track) tracks.push_back(r.index);
  auto before = doc_->beginEdit();
  auto z = zipTracks(b, tracks);
  if (!z) {  // (nothing changed: zipTracks checks everything first)
    emit status(tr("Застегнуть проводники нельзя: %1").arg(QString::fromStdString(z.error())));
    return;
  }
  doc_->commitEdit(before, tr("Застегнуть проводники"));
  std::vector<ItemRef> sel;
  for (int i = 0; i < int(b.tracks.size()); ++i)
    if (b.tracks[i].zip == *z) sel.push_back({ItemType::Track, i});
  doc_->setSelection(sel, {});
  emit status(tr("Проводники застёгнуты"));
}

// «Расстегнуть проводники»: the sections of the selected conductors go, the conductors stay.
void BoardView::unzipSelection() {
  std::vector<int> zips = selectedZips();
  if (zips.empty()) return;
  Board& b = *doc_->board();
  auto before = doc_->beginEdit();
  r::sort(zips, std::greater<>());
  for (int z : zips) unzip(b, z);
  doc_->commitEdit(before, tr("Расстегнуть проводники"));
  emit status(tr("Проводники расстёгнуты: %1").arg(zips.size()));
}

// «Поменять цепи местами» (Alt+Space): each selected section's conductors take each other's net.
void BoardView::swapZipNets() {
  std::vector<int> zips = selectedZips();
  if (zips.empty()) return;
  Board& b = *doc_->board();
  auto before = doc_->beginEdit();
  for (int z : zips) xr::swapZipNets(b, z);
  doc_->commitEdit(before, tr("Поменять цепи местами"));
}

void BoardView::recomputeShapes() {
  if (!doc_->hasBoard()) return;
  Board& b = *doc_->board();
  std::vector<char> chosen(b.tracks.size(), 0);
  bool any = false;
  for (ItemRef r : doc_->selectedItems())
    if (r.type == ItemType::Track) { chosen[r.index] = 1; any = true; }
  // Nothing selected: the tracks edited since the last computation only (their chains, with the
  // rest of the copper as it lies), when the setting says so and there are any; else everything.
  bool local = any;
  const bool model = QSettings().value("topo/model", true).toBool();
  // By the model (the live one: it has followed every edit): the selected wires, else the edited ones, else all of
  // them; the rest as they lie. What the model cannot take (wires an edit made cross, a wire through another net's
  // copper) stops it, the wires concerned selected, as in TopoR — no sketch path laying them as drawn.
  if (model) {
    for (ItemRef r : doc_->selectedItems())
      if (r.type == ItemType::Track && !b.tracks[r.index].locked) b.tracks[r.index].edited = true;
    const bool edited = r::any_of(b.tracks, [](const Track& t) { return t.edited && !t.locked; });
    recomputeShapesModel(any || (edited && QSettings().value("f5/editedOnly", true).toBool()));
    return;
  }
  if (!any && QSettings().value("f5/editedOnly", true).toBool()) {
    for (size_t i = 0; i < b.tracks.size(); ++i)
      if (b.tracks[i].edited && !b.tracks[i].locked) { chosen[i] = 1; any = true; }
    local = any;
    // By the model: the edited wires drawn from it, the rest as they lie (the sketch path on every track
    // of a board moved whole made 7 shorts of nothing on SingleLayer); when the model stops at a crossing
    // the edit made, the sketch path lays the chains as drawn.
    if (any && model && recomputeShapesModel(true)) return;
  }
  if (!any && model) {
    recomputeShapesModel();
    return;
  }
  if (!any)
    for (size_t i = 0; i < b.tracks.size(); ++i) chosen[i] = !b.tracks[i].locked;
  std::vector<int> nets;  // junctions settle on the re-laid nets only (all when everything is re-laid)
  if (local)
    for (size_t i = 0; i < b.tracks.size(); ++i)
      if (chosen[i] && b.tracks[i].net != kNoNet && !r::contains(nets, b.tracks[i].net)) nets.push_back(b.tracks[i].net);
  auto before = doc_->beginEdit();
  auto st = topo::reshapeTracks(b, std::move(chosen), {.local = local});
  int settled = topo::settleJunctions(b, nets);
  for (auto& t : b.tracks) t.edited = false;
  doc_->clearSelection();
  doc_->commitEdit(before, tr("Расчёт формы проводников"), false);
  QString msg = tr("Расчёт формы проводников: %1 проводник(ов), %2 дуг, ветвлений стянуто %3").arg(st.wires).arg(st.arcs).arg(settled);
  // Narrowing is the last resort (topo/Narrowing.h): said when it was taken.
  if (st.narrowedWires > 0) msg += tr("; заужено проводников: %1").arg(st.narrowedWires);
  if (!st.crossingNets.empty()) {
    QStringList pairs;
    for (auto [n1, n2] : st.crossingNets)
      pairs << QString("%1/%2").arg(QString::fromStdString(b.nets[n1].name), QString::fromStdString(b.nets[n2].name));
    msg += tr("; топологическое пересечение проводников: %1 (уложены как нарисованы)").arg(pairs.join(", "));
  }
  emit status(msg);
}

// F5 on the topological model (ModelTools.h): every unlocked wire drawn from the model. Stopped by a
// violation (wires crossing, a wire through another net's pad) nothing changes and the wires concerned
// are selected, the violations in the message list.
bool BoardView::recomputeShapesModel(bool editedOnly) {
  Board& b = *doc_->board();
  auto before = doc_->beginEdit();
  topo::Topology& t = doc_->topology();
  topo::F5ModelOptions o;
  o.editedOnly = editedOnly;
  auto res = topo::runF5Model(b, t, o);
  if (!res.drawn) {
    auto drc = topo::topologyViolations(b, t, res.violations);
    doc_->invalidateModel();  // (worked on, and not the board's now)
    std::vector<ItemRef> sel;
    for (const DrcViolation& v : drc) {
      if (v.a.type == ItemType::Track) sel.push_back(v.a);
      if (v.hasB) sel.push_back(v.b);
    }
    r::sort(sel, {}, [](ItemRef x) { return std::pair(x.type, x.index); });
    sel.erase(r::unique(sel).begin(), sel.end());
    doc_->setDrc(drc);
    doc_->setSelection(sel, {});
    emit status(tr("Расчёт формы прерван: топологических нарушений %1 (проводники выделены, см. окно сообщений)").arg(drc.size()));
    return false;
  }
  for (auto& tr : b.tracks) tr.edited = false;
  doc_->clearSelection();
  doc_->commitEdit(before, tr("Расчёт формы проводников"), false);
  doc_->markTopologyFresh();
  QString msg = tr("Расчёт формы проводников по модели: %1 проводник(ов), %2 дуг, переполненных рёбер %3")
                    .arg(res.wires)
                    .arg(res.stats.arcs)
                    .arg(res.stats.overflowEdges);
  if (res.junctionMoves > 0) msg += tr("; ветвлений сдвинуто: %1").arg(res.junctionMoves);
  if (res.spareLinks > 0) msg += tr("; снято лишних проводников (дубли, петли): %1, переходов %2").arg(res.spareLinks).arg(res.spareVias);
  if (res.stats.narrowedWires > 0) msg += tr("; заужено проводников: %1").arg(res.stats.narrowedWires);
  if (res.ledOut > 0) msg += tr("; выведено из чужой меди проводников: %1").arg(res.ledOut);
  // (Taken apart when the model was built, here or before: said once.)
  if (topo::Topology& live = doc_->topology(); live.untangled > 0) {
    msg += tr("; распутано двойных пересечений: %1").arg(live.untangled);
    live.untangled = 0;
  }
  if (topo::Topology& live = doc_->topology(); live.twins > 0) {
    msg += tr("; совпадающих дорожек объединено: %1").arg(live.twins);
    live.twins = 0;
  }
  emit status(msg);
  return true;
}

void BoardView::cancelTool() {
  if (drag_ != Drag::None) {
    cancelDrag();
    return;
  }
  if (route_.on) {
    route_ = {};
    emit status(tr("Прокладка отменена"));
    refresh();
    return;
  }
  if (mode_ == Mode::Draw && !drawPts_.empty()) {
    drawPts_.clear();
    refresh();
    return;
  }
  if (mode_ == Mode::Via && viaStart_) {
    viaStart_.reset();
    refresh();
    return;
  }
  if (mode_ == Mode::Swap && swapPicked_ >= 0) {  // the pin picked first is let go
    swapPicked_ = -1;
    refresh();
    return;
  }
  if (mode_ == Mode::Measure) setMode(measureReturn_);
  else if (mode_ != Mode::Select) setMode(Mode::Select);
  else doc_->clearSelection();
}

// ---------------------------------------------------------------- layers, nets and the clipboard of the selection
// (the routing tool: BoardRoute.cpp)

void BoardView::changeLayer() {
  if (route_.on) {
    routeAddVia();
    return;
  }
  if (!doc_->hasBoard()) return;
  Board& b = *doc_->board();
  if (doc_->selectedItems().empty() && doc_->selectedComponents().empty()) {
    // Nothing selected: the next copper layer becomes the active one.
    LayerId l = nextCopper(doc_->activeLayer());
    doc_->setActiveLayer(l);
    emit status(tr("Активный слой: %1").arg(QString::fromStdString(b.layers[l].name)));
    refresh();
    return;
  }
  std::vector<int> tracks = selectedFragment().tracks;
  if (tracks.empty()) {
    emit status(tr("Выделите участки проводников"));
    return;
  }
  std::vector<LayerId> layers;  // the routing layers (no plane)
  for (LayerId l : b.copperLayers())
    if (!b.layers[l].plane) layers.push_back(l);
  LayerId layer = -1;
  if (layers.size() < 3) {
    // Two layers (or one): nothing to ask — the wires go to the other one (a selection on both: the other one of the
    // first wire's).
    const LayerId from = b.tracks[size_t(tracks.front())].layer;
    for (LayerId l : layers)
      if (l != from) layer = l;
    if (layer < 0) {
      emit status(tr("Другого слоя для проводников нет"));
      return;
    }
  } else {
    // TopoR: the layers are offered in a menu at the cursor.
    QMenu menu(this);
    for (LayerId l : layers) {
      QAction* a = menu.addAction(QString::fromStdString(b.layers[l].name));
      a->setData(l);
      a->setCheckable(true);
      a->setChecked(r::all_of(tracks, [&](int ti) { return b.tracks[ti].layer == l; }));
    }
    QAction* chosen = menu.exec(QCursor::pos());
    if (!chosen) return;
    layer = chosen->data().toInt();
  }
  if (r::any_of(tracks, &Track::locked, of(b.tracks)))
    emit status(tr("Зафиксированные участки проводников остались на своём слое"));
  auto before = doc_->beginEdit();
  edit::LayerChange vias = edit::changeLayer(b, tracks, layer);
  {  // a section moved has its conductors made again, a via gone renumbers the rest: the selection by what is there
    auto items = doc_->selectedItems();
    std::erase_if(items, [&](ItemRef r) {
      return (r.type == ItemType::Track && r.index >= int(b.tracks.size())) || (r.type == ItemType::Via && vias.removed);
    });
    doc_->setSelection(std::move(items), doc_->selectedComponents());
  }
  doc_->commitEdit(before, tr("Изменить слой"));
  if (vias.added || vias.removed) emit status(tr("Переходов добавлено: %1, удалено: %2").arg(vias.added).arg(vias.removed));
  refresh();
}

void BoardView::straighten() {
  if (!doc_->hasBoard()) return;
  std::vector<int> tracks = selectedFragment().tracks;
  if (tracks.empty()) return;
  Board& b = *doc_->board();
  auto before = doc_->beginEdit();
  int made = edit::straighten(b, tracks);
  if (!made) {
    emit status(tr("Спрямить можно цепочку нефиксированных сегментов одного проводника без ветвлений"));
    return;
  }
  doc_->commitEdit(before, tr("Спрямить"));
  // The new segments stay selected (they are appended).
  std::vector<ItemRef> items;
  for (size_t i = b.tracks.size() - size_t(made); i < b.tracks.size(); ++i) items.push_back({ItemType::Track, int(i)});
  doc_->setSelection(std::move(items), {});
}

void BoardView::unlinkSelection() {
  if (!doc_->hasBoard()) return;
  edit::Fragment f = selectedFragment();
  if (f.components.empty() && f.vias.empty()) return;
  auto before = doc_->beginEdit();
  int n = edit::unlink(*doc_->board(), f);
  if (!n) return;
  doc_->setSelection({}, f.components);
  doc_->commitEdit(before, tr("Отсоединить"));
  emit status(tr("Отсоединено участков проводников: %1").arg(n));
}

void BoardView::changeNet() {
  if (!doc_->hasBoard()) return;
  Board& b = *doc_->board();
  edit::Fragment f = selectedFragment();
  std::vector<int> pads;
  int current = kNoNet;
  for (ItemRef r : doc_->selectedItems()) {
    if (r.type == ItemType::Pad) pads.push_back(r.index);
    if (current == kNoNet) current = itemNet(b, r);
  }
  if (f.tracks.empty() && f.vias.empty() && f.zones.empty() && pads.empty()) {
    emit status(tr("Выделите проводники, переходы, контакты или области металлизации"));
    return;
  }
  QStringList what;
  if (!f.tracks.empty()) what << tr("проводники");
  if (!f.vias.empty()) what << tr("переходы");
  if (!pads.empty()) what << tr("контакты");
  if (!f.zones.empty()) what << tr("обл. металлизации");
  auto net = askNet(this, doc_, current, what.join(", "));
  if (!net) return;
  // (a net taken out in the dialog took its wires with it: the selection is numbered anew)
  f = selectedFragment();
  pads.clear();
  for (ItemRef r : doc_->selectedItems())
    if (r.type == ItemType::Pad) pads.push_back(r.index);
  if (f.tracks.empty() && f.vias.empty() && f.zones.empty() && pads.empty()) return;
  auto before = doc_->beginEdit();
  edit::changeNet(b, f, pads, *net);
  if (*net == kNoNet && !f.tracks.empty()) doc_->clearSelection();  // (the wires given no net are gone)
  doc_->commitEdit(before, tr("Изменить цепь"));
}

static edit::Clip& clipboard() {
  static edit::Clip c;
  return c;
}

bool BoardView::clipboardEmpty() { return clipboard().empty(); }

void BoardView::copySelection() {
  if (!doc_->hasBoard()) return;
  edit::Fragment f = selectedFragment();
  f.components.clear();
  if (f.empty()) {
    emit status(tr("Копируются проводники, переходы, области металлизации, запреты, надписи и детали"));
    return;
  }
  clipboard() = edit::copy(*doc_->board(), f);
  emit status(tr("Скопировано объектов: %1")
                  .arg(f.tracks.size() + f.vias.size() + f.zones.size() + f.keepouts.size() + f.texts.size() + f.details.size()));
}

void BoardView::cutSelection() {
  if (!doc_->hasBoard()) return;
  edit::Fragment f = selectedFragment();
  f.components.clear();
  if (f.empty()) return;
  clipboard() = edit::copy(*doc_->board(), f);
  auto before = doc_->beginEdit();
  bool outline = f.touchesOutline(*doc_->board());
  edit::erase(*doc_->board(), f);
  if (outline) syncOutline();
  doc_->clearSelection();
  doc_->commitEdit(before, tr("Вырезать"));
}

void BoardView::duplicateSelection() {
  copySelection();
  if (!clipboard().empty()) paste();
}

void BoardView::paste() {
  if (!doc_->hasBoard()) return;
  if (clipboard().empty()) {
    emit status(tr("Буфер обмена пуст"));
    return;
  }
  if (drag_ != Drag::None) cancelDrag();
  if (mode_ != Mode::Select) setMode(Mode::Select);
  Board& b = *doc_->board();
  pasteBefore_ = doc_->beginEdit();
  Vec2 at = snapped(cursor_);
  edit::Fragment f = edit::paste(b, clipboard(), at);
  if (f.empty()) {
    pasteBefore_.reset();
    emit status(tr("В дизайне нет слоёв скопированных объектов"));
    return;
  }
  doc_->invalidate();
  std::vector<ItemRef> items;
  for (int i : f.tracks) items.push_back({ItemType::Track, i});
  for (int i : f.vias) items.push_back({ItemType::Via, i});
  for (int i : f.zones) items.push_back({ItemType::Zone, i});
  for (int i : f.keepouts) items.push_back({ItemType::Keepout, i});
  for (int i : f.texts) items.push_back({ItemType::Text, i});
  for (int i : f.details) items.push_back({ItemType::Detail, i});
  doc_->setSelection(std::move(items), {});
  startDrag(Drag::Fragment, at);
  dragMoved_ = true;
  dragBefore_ = doc_->beginEdit();
  placing_ = true;
  emit status(tr("Вставка: щёлкните, где разместить; Space — повернуть, Esc — отмена"));
  refresh();
}

void BoardView::viaKey() {
  if (route_.on) routeAddVia();
  else startVias(ViaKind::Single);
}

void BoardView::selectCopper(int toporIndex) {
  if (!doc_->hasBoard()) return;
  const Board& b = *doc_->board();
  int n = b.copperCount();
  int idx = toporIndex == 0 ? n - 1 : toporIndex - 1;  // copper index: 0 = top
  if (idx < 0 || idx >= n) return;
  LayerId l = b.copperByIndex(idx);
  if (route_.on) {
    routeAddVia(l);
    if (route_.layer != l) return;  // (a pair with nothing laid yet stays on its layer)
  }
  doc_->setActiveLayer(l);
}

void BoardView::toggleMetalLayers() {
  if (!doc_->hasBoard()) return;
  auto& show = doc_->display().show;
  show["showSignalLayers"] = !doc_->display().flag("showSignalLayers");
  doc_->displayChanged();
}

// TopoR's «гибкая фиксация» of a net: its topology stays (the autorouter and F6 leave it, F7 leaves its vias),
// the shape of its wires does not. Set for the nets of the selected wires and vias unless all of them have it;
// «Трассировать» goes the other way, as in TopoR.
void BoardView::toggleFlexFix() {
  if (!doc_->hasBoard()) return;
  Board& b = *doc_->board();
  std::set<int> nets;
  for (ItemRef r : doc_->selectedItems())
    if (r.type == ItemType::Track || r.type == ItemType::Via)
      if (int net = itemNet(b, r); net >= 0) nets.insert(net);
  if (nets.empty()) {
    emit status(tr("Гибкая фиксация: выделите проводник или переход цепи"));
    return;
  }
  const bool all = r::all_of(nets, &Net::flexFixed, of(b.nets));
  auto before = doc_->beginEdit();
  for (int n : nets) {
    b.nets[size_t(n)].flexFixed = !all;
    b.nets[size_t(n)].route = all;
  }
  doc_->commitEdit(before, all ? tr("Снять гибкую фиксацию") : tr("Гибкая фиксация"), false);
  emit status((all ? tr("Гибкая фиксация снята, цепей: %1") : tr("Гибкая фиксация включена, цепей: %1")).arg(nets.size()));
  refresh();
}

void BoardView::toggleFix() {
  if (!doc_->hasBoard()) return;
  auto items = doc_->selectedItems();
  auto comps = doc_->selectedComponents();
  if (items.empty() && comps.empty()) return;
  Board& b = *doc_->board();
  // Like TopoR: all become fixed unless all already are.
  bool allFixed = true;
  for (ItemRef r : items) {
    if (r.type == ItemType::Track) allFixed = allFixed && b.tracks[r.index].locked;
    if (r.type == ItemType::Via) allFixed = allFixed && b.vias[r.index].locked;
  }
  for (int ci : comps) allFixed = allFixed && b.components[ci].locked;
  auto before = doc_->beginEdit();
  for (ItemRef r : items) {
    if (r.type == ItemType::Track) edit::fixTrack(b, r.index, !allFixed);
    if (r.type == ItemType::Via) b.vias[r.index].locked = !allFixed;
  }
  for (int ci : comps) b.components[ci].locked = !allFixed;
  doc_->commitEdit(before, allFixed ? tr("Расфиксировать") : tr("Фиксировать"));
}

}  // namespace xr::gui
