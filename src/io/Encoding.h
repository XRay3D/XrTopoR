#pragma once
#include <string>

namespace xr::io {

bool isValidUtf8(const std::string& s);
std::string cp1251ToUtf8(const std::string& s);
std::string utf8ToCp1251(const std::string& s);
// Returns s if it is valid UTF-8, otherwise decodes it as CP1251.
std::string toUtf8(const std::string& s);

// P-CAD takes the byte of the small «я» of CP1251 (0xFF) for the end of the file, its own export with one it does not
// open: what is written for it has the capital instead. Of a UTF-8 text, and of the bytes of a file for it.
std::string withoutSmallYa(std::string utf8);
std::string withoutSmallYaByte(std::string cp1251);

}  // namespace xr::io
