#include "netplay/state_dump.h"
#include <algorithm>
#include <cstdio>
#include <fstream>
#include <system_error>

namespace openshao::netplay {
namespace {
void Put32(uint8_t* out, uint32_t v) {
    for (int i = 0; i < 4; ++i) out[i] = uint8_t(v >> (8 * i));
}
}  // namespace

bool ParseDumpFrames(const std::string& text, std::vector<uint32_t>& frames) {
    frames.clear();
    size_t begin = 0;
    for (;;) {
        const size_t comma = text.find(',', begin);
        const std::string item = text.substr(begin, comma == std::string::npos ? std::string::npos : comma - begin);
        if (item.empty() || item.size() > 9) return false;
        uint32_t value = 0;
        for (char c : item) {
            if (c < '0' || c > '9') return false;
            value = value * 10 + uint32_t(c - '0');
        }
        if (value == 0) return false;
        frames.push_back(value);
        if (frames.size() > kMaxDumpFrames) return false;
        if (comma == std::string::npos) break;
        begin = comma + 1;
    }
    std::sort(frames.begin(), frames.end());
    frames.erase(std::unique(frames.begin(), frames.end()), frames.end());
    return true;
}

bool WriteDump(const MemoryView& view, uint32_t frame, const std::filesystem::path& dir, std::string& error) {
    char name[32];
    std::snprintf(name, sizeof(name), "frame-%06u.bin", unsigned(frame));
    const std::filesystem::path final_path = dir / name;
    std::filesystem::path temp_path = final_path;
    temp_path += ".tmp";
    std::ofstream out(temp_path, std::ios::binary | std::ios::trunc);
    if (!out) { error = "cannot create the memory dump"; return false; }
    uint8_t head[16] = {'O', 'S', 'D', '1'};
    Put32(head + 4, 1);
    Put32(head + 8, frame);
    out.write(reinterpret_cast<const char*>(head), sizeof(head));
    uint32_t count = 0;
    // Block record: u32 va, u8 kind, 3 bytes of padding, u32 bitmap (12 bytes), then the data.
    std::vector<uint8_t> body(12 + kHashBlock);
    ScanBlocks(view, [&](const BlockPages& block) {
        std::fill(body.begin(), body.end(), uint8_t(0));
        Put32(body.data(), block.va);
        body[4] = uint8_t(block.kind);
        Put32(body.data() + 8, block.mask);
        for (uint32_t i = 0; i < kHashBlock / kHashPage; ++i)
            if (block.page[i]) std::copy(block.page[i], block.page[i] + kHashPage, body.begin() + 12 + size_t(i) * kHashPage);
        out.write(reinterpret_cast<const char*>(body.data()), std::streamsize(body.size()));
        ++count;
    });
    Put32(head + 12, count);
    out.seekp(12);
    out.write(reinterpret_cast<const char*>(head + 12), 4);
    out.close();
    if (!out) {
        error = "cannot write the memory dump";
        std::error_code ignored;
        std::filesystem::remove(temp_path, ignored);
        return false;
    }
    std::error_code ec;
    std::filesystem::rename(temp_path, final_path, ec);
    if (ec) { error = "cannot finish the memory dump"; return false; }
    return true;
}
}  // namespace openshao::netplay
