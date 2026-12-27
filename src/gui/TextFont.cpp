#include "gui/TextFont.h"

#include <QFontDatabase>
#include <QFontMetricsF>
#include <QPainterPath>
#include <map>
#include <mutex>
#include <unordered_map>

#include "core/TextDrawing.h"
#include "geom/Geometry.h"

namespace xr::gui {

namespace {

// The family a style's font name is drawn in, asked of the font database once per name (it takes a lock of its own
// and looks through every family).
QString resolvedFamily(const std::string& font) {
  static std::mutex m;
  static std::unordered_map<std::string, QString> known;
  std::lock_guard lock(m);
  auto [it, fresh] = known.try_emplace(font);
  if (fresh) {
    const QString family = QString::fromStdString(font);
    it->second = QFontDatabase::hasFamily(family) ? family : QStringLiteral("Sans");
  }
  return it->second;
}

// The outlines of a line's glyphs, each with its holes on cuts to them (setTextGlyphs).
std::vector<Polyline> lineGlyphs(const TextStyle& st, std::string_view line) {
  const QFont f = textFont(st);
  const QFontMetricsF fm(f);
  const double k = double(st.height) / (fm.ascent() + fm.descent());  // nm per font pixel
  QPainterPath path;
  path.addText(0, fm.capHeight(), f, QString::fromUtf8(line.data(), qsizetype(line.size())));
  std::vector<Polyline> rings;
  for (const QPolygonF& ring : path.simplified().toSubpathPolygons()) {
    Polyline p;
    for (QPointF q : ring)
      if (const Vec2 at{q.x() * k, q.y() * k}; p.empty() || (at - p.back()).len() > 1) p.push_back(at);
    if (p.size() > 1 && (p.front() - p.back()).len() <= 1) p.pop_back();
    if (p.size() >= 3) rings.push_back(std::move(p));
  }
  // A contour in an odd number of others is a hole, of the smallest of them.
  std::vector<std::vector<size_t>> in(rings.size());
  for (size_t i = 0; i < rings.size(); ++i)
    for (size_t j = 0; j < rings.size(); ++j)
      if (i != j && pointInPolygon(rings[i].front(), rings[j])) in[i].push_back(j);
  std::vector<std::vector<Polyline>> holes(rings.size());
  for (size_t i = 0; i < rings.size(); ++i)
    if (in[i].size() % 2 == 1) holes[r::min_element(in[i], {}, [&](size_t j) { return std::abs(polygonArea(rings[j])); })[0]].push_back(rings[i]);
  std::vector<Polyline> out;
  for (size_t i = 0; i < rings.size(); ++i)
    if (in[i].size() % 2 == 0) out.push_back(fracture(rings[i], std::move(holes[i])));
  return out;
}

}  // namespace

QFont textFont(const TextStyle& st) {
  QFont f(resolvedFamily(st.font));
  f.setPixelSize(100);
  f.setBold(st.bold);
  f.setItalic(st.italic);
  return f;
}

void installTextMeasure() {
  static std::once_flag once;
  std::call_once(once, [] {
    setTextMeasure([](const TextStyle& st, std::string_view line) {
      // The metrics of a font and the measures of a line in it (in the font's pixels: the style's height scales
      // them) are kept: a board's layout asks for the same few fonts and labels over and over.
      struct Font {
        QFontMetricsF metrics;
        double cell;  // ascent and descent
      };
      struct Line {
        double width, gap;
      };
      static std::mutex m;  // the board's layout may be asked from worker threads
      static std::map<std::tuple<std::string, bool, bool>, Font> fonts;
      static std::unordered_map<std::string, Line> lines;
      constexpr size_t kMaxLines = 200000;
      std::lock_guard lock(m);
      auto fi = fonts.find({st.font, st.bold, st.italic});
      if (fi == fonts.end()) {
        QFontMetricsF fm(textFont(st));
        fi = fonts.emplace(std::tuple{st.font, st.bold, st.italic}, Font{fm, fm.ascent() + fm.descent()}).first;
      }
      const Font& f = fi->second;
      std::string key = st.font;
      key += '\0';
      key += char('0' + st.bold * 2 + st.italic);
      key += line;
      auto li = lines.find(key);
      if (li == lines.end()) {
        if (lines.size() >= kMaxLines) lines.clear();
        const QString s = QString::fromUtf8(line.data(), qsizetype(line.size()));
        li = lines.emplace(std::move(key), Line{f.metrics.horizontalAdvance(s), std::max(0.0, -f.metrics.tightBoundingRect(s).top() - f.metrics.capHeight())}).first;
      }
      const double k = double(st.height) / f.cell;  // nm per font pixel
      return TextExtent{li->second.width * k, li->second.gap * k};
    });
    setTextGlyphs(lineGlyphs);
  });
}

}  // namespace xr::gui
