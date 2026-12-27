#include "core/Edit.h"
#include "io/BoardIO.h"

#include "core/Files.h"
#include "core/Padstack.h"
#include "io/Encoding.h"
#include "io/topor/Fst.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace xr::io {

static std::string lower(std::string s) {
  for (auto& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

Format detectFormat(const std::string& path) {
  std::string ext = lower(utf8Path(fsPath(path).extension()));
  if (ext == ".kicad_pcb") return Format::Kicad;
  if (ext == ".dsn") return Format::Dsn;
  if (ext == ".ses") return Format::Ses;
  if (ext == ".fst") return Format::Fst;
  if (ext == ".pcb") {
    std::ifstream f(fsPath(path), std::ios::binary);
    if (!f) return Format::Pcad;  // a file to be written
    char buf[16] = {};
    f.read(buf, 11);
    if (std::string(buf, 11) == "ACCEL_ASCII") return Format::Pcad;
    return Format::Unknown;  // binary P-CAD is not supported
  }
  return Format::Unknown;
}

Result<std::string> readFile(const std::string& path) { return readWhole(path); }

Result<void> writeFile(const std::string& path, const std::string& data) { return writeWhole(path, data); }

Result<BoardPtr> loadBoard(const std::string& path) {
  Format fmt = detectFormat(path);
  auto text = readFile(path);
  if (!text) return std::unexpected(text.error());
  Result<BoardPtr> b;
  // A reader that throws on what it cannot read (a number that is not one) says so like the others do.
  try {
    switch (fmt) {
      case Format::Kicad: b = readKicad(*text, path); break;
      case Format::Dsn: b = readDsn(*text, path); break;
      case Format::Pcad: b = readPcad(*text, path); break;
      case Format::Fst: b = readFst(*text, path); break;
      default: return std::unexpected("unsupported file format: " + path);
    }
  } catch (const std::exception& e) {
    return std::unexpected(path + ": " + e.what());
  }
  // The crumbs with a loose end go as the design comes in (core/Edit.h; the twins where its model is built).
  if (b) (*b)->junkRemoved = edit::removeJunkTracks(**b, false);
  if (b && (*b)->name.empty()) (*b)->name = utf8Path(fsPath(path).stem());
  // Every pad has a stack: those the reader did not give one share one with the pads alike.
  if (b) buildPadstacksFromPads(**b);
  // What the format does not keep, from the file beside it (one that does not read leaves the design as its file has it).
  if (b && keepsDesignMeta(fmt)) {
    const std::string metaPath = designMetaPath(path);
    std::error_code ec;
    if (std::filesystem::exists(fsPath(metaPath), ec)) {
      (*b)->designMeta.path = metaPath;
      auto meta = readFile(metaPath);
      if (!meta) (*b)->designMeta.error = meta.error();
      else if (auto r = applyDesignMeta(**b, *meta, metaPath, fmt); !r) (*b)->designMeta.error = r.error();
    }
  }
  return b;
}

static Result<void> saveDesign(const Board& b, const std::string& path) {
  switch (detectFormat(path)) {
    case Format::Kicad: {
      auto r = writeFile(path, writeKicad(b));
      if (!r) return r;
      // The board's net classes live in the project file: an existing one next to the target is kept,
      // otherwise the source board's project is copied, or one is generated from the model.
      auto pro = fsPath(path).replace_extension(".kicad_pro");
      std::error_code ec;
      if (std::filesystem::exists(pro, ec)) return r;
      if (b.source && b.source->format == SourceDoc::Format::Kicad) {
        auto srcPro = fsPath(b.source->path).replace_extension(".kicad_pro");
        if (std::filesystem::exists(srcPro, ec) && std::filesystem::copy_file(srcPro, pro, ec)) return r;
      }
      return writeFile(utf8Path(pro), writeKicadProject(b));
    }
    case Format::Pcad: {
      auto text = writePcad(b);
      if (!text) return std::unexpected(text.error());
      return writeFile(path, *text);
    }
    case Format::Dsn: return writeFile(path, writeDsn(b));
    case Format::Ses: return writeFile(path, writeSes(b));
    case Format::Fst: return writeFile(path, writeFst(b));
    default: return std::unexpected("unsupported output format: " + path);
  }
}

Result<std::string> setAside(const std::string& path) {
  std::error_code ec;
  if (!std::filesystem::exists(fsPath(path), ec)) return std::string();
  std::string to = path + ".bak";
  for (int i = 2; std::filesystem::exists(fsPath(to), ec); ++i) to = path + ".bak" + std::to_string(i);
  std::filesystem::rename(fsPath(path), fsPath(to), ec);
  if (ec) return std::unexpected(path + ": " + ec.message());
  return to;
}

static bool readsAsDesign(const std::string& path) {
  try {
    auto text = readFile(path);
    return text && readFst(*text, path);
  } catch (const std::exception&) {
    return false;
  }
}

Result<void> saveBoard(const Board& b, const std::string& path) {
  if (auto r = saveDesign(b, path); !r) return r;
  if (!keepsDesignMeta(detectFormat(path))) return {};
  // One that did not read as the design was opened, and does not still (half synchronised, damaged): the design's rules
  // and signals may be got back from it, and this board is without them.
  if (const std::string meta = designMetaPath(path); !b.designMeta.error.empty())
    if (!readsAsDesign(meta))
      if (auto r = setAside(meta); !r)
        return std::unexpected("the design is saved, the file of its rules and signals beside it is not: " + r.error());
  // (By the names P-CAD's file has.)
  if (auto r = writeFile(designMetaPath(path), detectFormat(path) == Format::Pcad ? withoutSmallYa(writeDesignMeta(b)) : writeDesignMeta(b)); !r)
    return std::unexpected("the design is saved, the file of its rules and signals beside it is not: " + r.error());
  return {};
}

void rebuildOutline(Board& b) {
  for (LayerId l = 0; l < LayerId(b.layers.size()); ++l)
    if (b.isEdge(l)) {
      buildOutline(b, l);
      return;
    }
}

void buildOutline(Board& b, LayerId edgeLayer) {
  // Collect open chains and closed loops from graphics on the edge layer.
  std::vector<Polyline> chains;
  auto collect = [&](const Graphic& g) {
    if (g.layer != edgeLayer) return;
    auto p = g.path();
    if (g.closed() && !p.empty()) p.push_back(p.front());
    if (p.size() >= 2) chains.push_back(std::move(p));
  };
  for (auto& g : b.graphics) collect(g);
  for (auto& c : b.components)
    for (auto& g : c.graphics) collect(g);

  const double tol = 20000;  // 20 um
  // What of a piece may stick out past the place where another meets it: a line drawn a little over the end of the
  // arc it runs into is the same corner (P-CAD draws the board's edge of loose lines and arcs, and nothing makes
  // their ends meet: RMT19M_A68U's left side has two lines 0.25 mm over the ends of their arcs — its contour did
  // not close, the slot inside the board was taken for the board, and no copper area could be poured).
  const double kStub = 1.0 * kNmPerMm;
  auto near = [&](Vec2 a, Vec2 c) { return (a - c).len() <= tol; };
  auto lengthOf = [](const Polyline& c, size_t from, size_t to) {
    double sum = 0;
    for (size_t k = from; k + 1 <= to; ++k) sum += (c[k + 1] - c[k]).len();
    return sum;
  };
  std::vector<Polyline> loops;
  std::vector<bool> used(chains.size(), false);
  // Closed figures (polygons, rectangles, circles) are loops of their own; only open pieces chain up,
  // and a chain stops growing as soon as it closes.
  auto closed = [&](const Polyline& c) { return c.size() >= 4 && near(c.front(), c.back()); };
  // The loop grown at its end by one piece: end to end; or the loop's end lies on the piece (the piece goes on from
  // there by its longer part, the short one being what stuck out); or the piece's end lies on the loop's last
  // stretch, a little before its end (the loop is cut back to it).
  auto extend = [&](Polyline& loop) {
    const Vec2 end = loop.back();
    for (size_t j = 0; j < chains.size(); ++j) {
      if (used[j] || chains[j].size() < 2 || closed(chains[j])) continue;
      const Polyline& c = chains[j];
      if (near(end, c.front())) loop.insert(loop.end(), c.begin() + 1, c.end());
      else if (near(end, c.back())) loop.insert(loop.end(), c.rbegin() + 1, c.rend());
      else continue;
      used[j] = true;
      return true;
    }
    for (size_t j = 0; j < chains.size(); ++j) {
      if (used[j] || chains[j].size() < 2 || closed(chains[j])) continue;
      const Polyline& c = chains[j];
      for (size_t k = 0; k + 1 < c.size(); ++k) {
        if (distPointSegment(end, c[k], c[k + 1]) > tol) continue;
        const Vec2 at = closestPointOnSegment(end, c[k], c[k + 1]);
        const double before = lengthOf(c, 0, k) + (at - c[k]).len(), after = (c[k + 1] - at).len() + lengthOf(c, k + 1, c.size() - 1);
        if (std::min(before, after) > kStub) continue;  // (a real tee: not this corner)
        if (after >= before) loop.insert(loop.end(), c.begin() + long(k) + 1, c.end());
        else loop.insert(loop.end(), c.rbegin() + long(c.size() - 1 - k), c.rend());
        used[j] = true;
        return true;
      }
    }
    if (loop.size() >= 2) {
      const Vec2 a = loop[loop.size() - 2];
      for (size_t j = 0; j < chains.size(); ++j) {
        if (used[j] || chains[j].size() < 2 || closed(chains[j])) continue;
        const Polyline& c = chains[j];
        for (bool front : {true, false}) {
          const Vec2 e = front ? c.front() : c.back();
          if (distPointSegment(e, a, end) > tol || (e - end).len() > kStub || (e - a).len() <= tol) continue;
          loop.back() = e;
          if (front) loop.insert(loop.end(), c.begin() + 1, c.end());
          else loop.insert(loop.end(), c.rbegin() + 1, c.rend());
          used[j] = true;
          return true;
        }
      }
    }
    return false;
  };
  // The loop closed on itself the same three ways: its ends met, or one of them lies on the stretch at the other.
  auto close = [&](Polyline& loop) {
    if (loop.size() < 4) return false;
    if (near(loop.front(), loop.back())) return true;
    if (distPointSegment(loop.back(), loop[0], loop[1]) <= tol && (loop.back() - loop[0]).len() <= kStub) {
      loop.front() = loop.back();
      return true;
    }
    if (distPointSegment(loop.front(), loop[loop.size() - 2], loop.back()) <= tol && (loop.front() - loop.back()).len() <= kStub) {
      loop.back() = loop.front();
      return true;
    }
    return false;
  };
  for (size_t i = 0; i < chains.size(); ++i) {
    if (used[i] || chains[i].size() < 2) continue;
    used[i] = true;
    Polyline loop = chains[i];
    while (!close(loop)) {
      if (extend(loop)) continue;
      r::reverse(loop);  // (at its other end)
      if (!extend(loop)) break;
    }
    if (close(loop)) {
      loop.pop_back();
      if (loop.size() >= 3) loops.push_back(loop);
    }
  }
  r::sort(loops, std::greater{}, [](const Polyline& p) { return std::abs(polygonArea(p)); });
  b.outline = std::move(loops);
}

}  // namespace xr::io
