#include "gui/TextFont.h"

#include <QFontDatabase>
#include <QFontMetricsF>
#include <map>
#include <mutex>
#include <unordered_map>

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
  });
}

}  // namespace xr::gui
