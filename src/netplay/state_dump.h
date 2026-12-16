#pragma once
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>
#include "netplay/state_hash.h"

namespace openshao::netplay {
inline constexpr unsigned kMaxDumpFrames = 16;

// Parses the --dump-at list: comma-separated frame numbers of 1 or more, at most kMaxDumpFrames of them. The result is
// sorted and without duplicates. False for anything else, including an empty list or an empty item.
bool ParseDumpFrames(const std::string& text, std::vector<uint32_t>& frames);

// Writes every block the hash covers (the same MemoryView and scan as HashBlocks) to dir/frame-NNNNNN.bin, through a
// .tmp file that is renamed when complete. dir must exist.
//
// File format, little endian:
//   header   char magic[4] = "OSD1", u32 version = 1, u32 frame, u32 block count
//   per block, in address order:
//            u32 va, u8 kind (RegionKind), u8 pad[3], u32 committed-page bitmap (bit i = page i of the block, 16 bits used),
//            then kHashBlock (64 KiB) bytes; pages that are not committed are zeros
bool WriteDump(const MemoryView& view, uint32_t frame, const std::filesystem::path& dir, std::string& error);
}  // namespace openshao::netplay
