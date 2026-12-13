#pragma once
// Files by their names as the program keeps them: UTF-8 strings. On Windows a narrow name is read in the ANSI code page
// (CP1251 on a Russian system), which has no room for most names and garbles the rest: every file is opened through
// the system's own form of its name, made here.
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>

namespace xr {

std::filesystem::path fsPath(const std::string& utf8);
std::string utf8Path(const std::filesystem::path& p);

// The whole of a file.
std::expected<std::string, std::string> readWhole(const std::string& path);
// A file written whole or not at all: the data go into a new file beside it, which then takes its place (a file that
// was there stays as it was if the writing fails — a full disk, a crash). A link is followed: the file it names is
// replaced.
std::expected<void, std::string> writeWhole(const std::string& path, std::string_view data);

}  // namespace xr
