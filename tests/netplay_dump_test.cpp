#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <vector>
#include "netplay/state_dump.h"

using namespace openshao::netplay;
namespace fs = std::filesystem;
static unsigned failures = 0;
static void Check(bool ok, const char* what) {
    if (!ok) { std::printf("FAIL: %s\n", what); ++failures; }
}
static uint32_t Get32(const std::vector<uint8_t>& data, size_t at) {
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i) v |= uint32_t(data[at + i]) << (8 * i);
    return v;
}
struct Fake {
    std::map<uint32_t, std::vector<uint8_t>> pages;
    void Commit(uint32_t va, uint8_t fill) { pages[va].assign(kHashPage, fill); }
    MemoryView View() {
        return {[this](uint32_t va) -> const uint8_t* {
                    const auto it = pages.find(va);
                    return it == pages.end() ? nullptr : it->second.data();
                }, 0x10000, 0x20000};
    }
};
int main(int argc, char** argv) {
    const fs::path dir = fs::path(argc > 1 ? argv[1] : ".") / "netplay-dump-test";  // not the executable's own name
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);

    std::vector<uint32_t> frames;
    Check(ParseDumpFrames("120,60,120", frames) && frames == std::vector<uint32_t>({60, 120}), "frames are sorted and unique");
    Check(!ParseDumpFrames("", frames), "an empty list is refused");
    Check(!ParseDumpFrames("60,,120", frames), "an empty item is refused");
    Check(!ParseDumpFrames("0", frames), "frame 0 is refused");
    Check(!ParseDumpFrames("60x", frames), "a non-number is refused");
    Check(ParseDumpFrames("1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16", frames) && frames.size() == 16, "16 frames are accepted");
    Check(!ParseDumpFrames("1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17", frames), "17 frames are refused");

    Fake memory;
    memory.Commit(0x00010000, 0xAA);   // image block, page 0
    memory.Commit(0x00012000, 0xBB);   // image block, page 2
    memory.Commit(0x00400000, 0xCC);   // virtual block
    memory.Commit(0x80100000, 0xDD);   // physical block
    std::string error;
    Check(WriteDump(memory.View(), 120, dir, error), "the dump is written");
    const fs::path file = dir / "frame-000120.bin";
    Check(fs::exists(file), "the file has the frame number in its name");
    Check(!fs::exists(dir / "frame-000120.bin.tmp"), "no .tmp file is left");
    std::ifstream in(file, std::ios::binary);
    const std::vector<uint8_t> data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    constexpr size_t kRecord = 12 + kHashBlock;
    Check(data.size() == 16 + 3 * kRecord, "the file holds the header and three blocks");
    if (data.size() != 16 + 3 * kRecord) return 1;
    Check(std::memcmp(data.data(), "OSD1", 4) == 0, "magic");
    Check(Get32(data, 4) == 1, "version");
    Check(Get32(data, 8) == 120, "frame");
    Check(Get32(data, 12) == 3, "block count");
    // First block: the image block at 0x10000 with pages 0 and 2.
    Check(Get32(data, 16) == 0x10000, "first block address");
    Check(data[20] == uint8_t(RegionKind::Image), "first block kind");
    Check(data[21] == 0 && data[22] == 0 && data[23] == 0, "padding is zero");
    Check(Get32(data, 24) == 0x5, "committed-page bitmap");
    const size_t bytes = 28;
    Check(data[bytes] == 0xAA && data[bytes + kHashPage - 1] == 0xAA, "page 0 bytes");
    Check(data[bytes + kHashPage] == 0 && data[bytes + 2 * kHashPage - 1] == 0, "an uncommitted page is zeros");
    Check(data[bytes + 2 * kHashPage] == 0xBB, "page 2 bytes");
    // Second and third blocks keep address order and their kinds.
    Check(Get32(data, 16 + kRecord) == 0x400000 && data[20 + kRecord] == uint8_t(RegionKind::Virtual), "second block");
    Check(Get32(data, 16 + 2 * kRecord) == 0x80100000u && data[20 + 2 * kRecord] == uint8_t(RegionKind::Physical), "third block");
    Check(data[28 + 2 * kRecord] == 0xDD, "third block bytes");

    // The dump covers what the hash covers.
    size_t scanned = 0;
    ScanBlocks(memory.View(), [&](const BlockPages&) { ++scanned; });
    Check(scanned == HashBlocks(memory.View()).size() && scanned == 3, "the dump and the hash scan the same blocks");

    Check(!WriteDump(memory.View(), 1, dir / "missing" / "deeper", error), "a missing folder is an error");
    fs::remove_all(dir, ec);
    if (failures) { std::printf("%u failure(s)\n", failures); return 1; }
    std::printf("netplay_dump_test: ok\n");
    return 0;
}
