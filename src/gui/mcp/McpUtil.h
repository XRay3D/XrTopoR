#pragma once
// What the tools of the MCP server share: units, the names items go by in the answers, the arguments' helpers.
#include <QJsonArray>
#include <QJsonObject>
#include <QRegularExpression>
#include <QString>
#include <cmath>
#include <functional>
#include <vector>

#include "core/Board.h"
#include "core/Connectivity.h"
#include "core/SpatialIndex.h"
#include "geom/Ranges.h"

namespace xr::gui::mcp {

// ---------------------------------------------------------------- units and names

inline double mm(double nm) { return std::round(nm / 1e3) / 1e3; }  // to the micrometre
inline QJsonArray xy(Vec2 p) { return {mm(p.x), mm(p.y)}; }
inline Vec2 nmAt(double xMm, double yMm) { return {xMm * kNmPerMm, yMm * kNmPerMm}; }
inline QString qs(const std::string& s) { return QString::fromStdString(s); }

inline QString padRef(const Board& b, int i) {
  const Pad& p = b.pads[size_t(i)];
  if (p.component < 0) return QString("pad:%1").arg(i);
  return qs(b.components[size_t(p.component)].ref) + "." + qs(p.number);
}

inline QString layerName(const Board& b, LayerId l) { return l >= 0 && l < LayerId(b.layers.size()) ? qs(b.layers[size_t(l)].name) : QString(); }

inline QString netName(const Board& b, int net) { return net >= 0 && net < int(b.nets.size()) ? qs(b.nets[size_t(net)].name) : QString(); }

inline QJsonArray layerNames(const Board& b, LayerMask m) {
  QJsonArray out;
  for (LayerId l : b.copperLayers())
    if ((m >> l) & 1) out.append(layerName(b, l));
  return out;
}

inline QString describe(const Board& b, ItemRef r) {
  switch (r.type) {
    case ItemType::Pad: return padRef(b, r.index);
    case ItemType::Track: return QString("track:%1").arg(b.tracks[size_t(r.index)].id);
    case ItemType::Via: return QString("via:%1").arg(b.vias[size_t(r.index)].id);
    case ItemType::Zone: return QString("zone:%1").arg(r.index);
    case ItemType::Keepout: return QString("keepout:%1").arg(r.index);
    case ItemType::Text: return QString("text:%1").arg(r.index);
    case ItemType::Detail: return QString("detail:%1").arg(r.index);
  }
  return {};
}

// A copper layer by its name (any case), or "top" / "bottom"; -1: none such.
inline LayerId copperLayer(const Board& b, const QString& name) {
  if (name.compare("top", Qt::CaseInsensitive) == 0) return b.topCopper();
  if (name.compare("bottom", Qt::CaseInsensitive) == 0) return b.bottomCopper();
  for (LayerId l : b.copperLayers())
    if (layerName(b, l).compare(name, Qt::CaseInsensitive) == 0) return l;
  return -1;
}

inline int findPad(const Board& b, const QString& ref) {
  const qsizetype dot = ref.lastIndexOf('.');
  if (dot <= 0) return -1;
  const int c = b.findComponent(ref.left(dot).toStdString());
  if (c < 0) return -1;
  const std::string number = ref.mid(dot + 1).toStdString();
  for (int p : b.components[size_t(c)].pads)
    if (b.pads[size_t(p)].number == number) return p;
  return -1;
}

inline int trackById(const Board& b, uint32_t id) {
  auto it = r::find(b.tracks, id, &Track::id);
  return it == b.tracks.end() ? -1 : int(it - b.tracks.begin());
}
inline int viaById(const Board& b, uint32_t id) {
  auto it = r::find(b.vias, id, &Via::id);
  return it == b.vias.end() ? -1 : int(it - b.vias.begin());
}

// A filter: a wildcard pattern when it has * or ?, else a part of the name; any case.
inline std::function<bool(const QString&)> matcher(const QString& f) {
  if (f.isEmpty()) return [](const QString&) { return true; };
  if (f.contains('*') || f.contains('?')) {
    QRegularExpression re(QRegularExpression::wildcardToRegularExpression(f), QRegularExpression::CaseInsensitiveOption);
    return [re](const QString& s) { return re.match(s).hasMatch(); };
  }
  return [f](const QString& s) { return s.contains(f, Qt::CaseInsensitive); };
}

inline std::vector<int> unroutedByNet(const Board& b, const Connectivity& c) {
  std::vector<int> n(b.nets.size(), 0);
  for (const RatsLine& l : c.ratsnest)
    if (l.net >= 0) ++n[size_t(l.net)];
  return n;
}

// What a track is besides its line: an arc's middle, the fixation, the zipped section and the serpent it is of.
inline void trackExtras(QJsonObject& o, const Track& t) {
  if (t.mid) o["mid"] = xy(t.mid->v());
  if (t.locked) o["locked"] = true;
  if (t.zip >= 0) o["zip"] = t.zip;
  if (t.serp >= 0) o["serpent"] = t.serp;
}

// The whole numbers of an array argument.
inline std::vector<int> intsArg(const QJsonObject& a, const char* k) {
  std::vector<int> out;
  for (auto v : a.value(k).toArray()) out.push_back(v.toInt(-1));
  return out;
}

inline int intArg(const QJsonObject& a, const char* k, int def) { return a.contains(k) ? a.value(k).toInt(def) : def; }

}  // namespace xr::gui::mcp

// The tools that need a design: answer that none is open, else `b` is the board.
#define NEED_BOARD                                                            \
  if (!w_->document()->hasBoard()) {                                          \
    reply(Result::fail("No design is open: open(path) first"));             \
    return;                                                                   \
  }                                                                           \
  Board& b = *w_->document()->board();                                       \
  (void)b
