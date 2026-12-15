#pragma once
#include <cstdint>
#include <string>
#include <vector>
// sysFolder: the extracted game's sys/ folder, with a trailing slash
bool disc_open(const std::string& sysFolder);
bool disc_read(uint64_t off, uint32_t len, uint32_t dst);
const std::vector<uint8_t>& disc_fst();
const std::vector<uint8_t>& disc_boot();
