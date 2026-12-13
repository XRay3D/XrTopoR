#include "core/Files.h"

#include <fstream>
#include <sstream>

namespace xr {

namespace fs = std::filesystem;

fs::path fsPath(const std::string& utf8) { return fs::path(std::u8string_view(reinterpret_cast<const char8_t*>(utf8.data()), utf8.size())); }

std::string utf8Path(const fs::path& p) {
  const std::u8string u = p.u8string();
  return std::string(u.begin(), u.end());
}

std::expected<std::string, std::string> readWhole(const std::string& path) {
  std::ifstream f(fsPath(path), std::ios::binary);
  if (!f) return std::unexpected("cannot open " + path);
  std::ostringstream ss;
  ss << f.rdbuf();
  if (f.bad()) return std::unexpected("cannot read " + path);
  return std::move(ss).str();
}

std::expected<void, std::string> writeWhole(const std::string& path, std::string_view data) {
  std::error_code ec;
  fs::path target = fsPath(path);
  if (fs::is_symlink(fs::symlink_status(target, ec))) {  // (a file not there yet is no error here)
    target = fs::canonical(target, ec);
    if (ec) return std::unexpected("cannot write " + path + ": " + ec.message());
  }
  fs::path tmp = target;
  tmp += ".xrtmp";
  {
    std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
    if (!f) return std::unexpected("cannot write " + path);
    f.write(data.data(), std::streamsize(data.size()));
    f.close();  // (the last of the data reach the disk here: an error at closing is a failed write too)
    if (!f) {
      fs::remove(tmp, ec);
      return std::unexpected("write failed (the disk full?): " + path);
    }
  }
  // The file keeps the permissions it had.
  if (const auto st = fs::status(target, ec); !ec && fs::exists(st)) fs::permissions(tmp, st.permissions(), ec);
  fs::rename(tmp, target, ec);
  if (std::error_code e1; ec && fs::exists(target, e1)) {  // (a system that does not rename over a file: it goes first)
    std::error_code e2;
    if (fs::remove(target, e2)) fs::rename(tmp, target, ec);
  }
  if (ec) {
    std::error_code e2;
    fs::remove(tmp, e2);
    return std::unexpected("cannot replace " + path + ": " + ec.message());
  }
  return {};
}

}  // namespace xr
