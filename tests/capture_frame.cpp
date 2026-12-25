#include "independent_capture.hpp"

#include <lz4.h>

#include <cstdlib>
#include <iostream>

#include <array>
#include <cstring>
#include <random>

using lsm::lnx::CaptureFrame;
using lsm::lnx::CaptureRegion;
using lsm::lnx::RegionFrame;

static void check(bool passed, const char* message) {
    if (!passed) {
        std::cerr << message << '\n';
        std::exit(1);
    }
}

int main() {
    CaptureFrame frame;
    std::vector<uint8_t> pixels;
    check(frame.parse("F 42 1 1 0 4"), "one tightly packed BGRA pixel");
    check(frame.decode(std::string("\x0a\x00\x57\xff", 4), pixels) &&
          pixels == std::vector<uint8_t>{10, 0, 87, 255}, "raw pixels preserve zeroes, line breaks and alpha");

    const std::string raw(64, '\x17');
    std::string compressed(LZ4_compressBound(raw.size()), '\0');
    int size = LZ4_compress_default(raw.data(), compressed.data(), raw.size(), compressed.size());
    check(size > 0, "test fixture compresses");
    compressed.resize(size);
    check(frame.parse("F 42 4 4 1 " + std::to_string(size)) && frame.decode(compressed, pixels) &&
          pixels == std::vector<uint8_t>(64, 0x17), "raw LZ4 block decodes to BGRA frame");
    check(!frame.decode(compressed.substr(1), pixels), "truncated frame rejected");
    check(frame.parse("F 42 4 5 1 " + std::to_string(size)) && !frame.decode(compressed, pixels),
          "decompressed size must match the declared dimensions");

    for (const char* invalid : {
        "F 0 1 1 0 4", "F 42 1 1 0 3", "F 42 1 1 1 5", "F 42 -1 1 0 4",
        "F 42 4097 1 0 16388", "F 42 1 1 2 4", "F 42 1 1 0 -4", "F 42 1 1 0 4 extra"
    }) check(!frame.parse(invalid), invalid);

    // Region frames (protocol 2).
    RegionFrame regions;
    check(regions.parse("R 42 100 50 3") && regions.wid == 42 && regions.w == 100 && regions.h == 50 && regions.count == 3,
          "region frame header");
    for (const char* invalid : {"R 0 10 10 1", "R 42 10 10 -1", "R 42 10 10 17", "R 42 0 10 1", "R 42 4097 10 1",
                                "R 42 10 10 1 x", "F 42 10 10 1", "R 42 10 10", "R 42 10 -10 1"})
        check(!regions.parse(invalid), invalid);
    CaptureRegion region;
    check(region.parse("2 3 4 5 0 80", 10, 10) && region.x == 2 && region.y == 3 && region.w == 4 && region.h == 5 &&
          !region.compressed, "raw region");
    for (const char* invalid : {"7 0 4 1 0 16", "0 7 1 4 0 16", "-1 0 1 1 0 4", "0 0 0 1 0 4", "0 0 1 1 0 5",
                                "0 0 1 1 1 4", "0 0 1 1 2 4", "0 0 1 1 0 4 more", "0 0 1 1 0", "",
                                "2147483647 0 2 1 0 8", "0 2147483647 1 2 0 8"})
        check(!region.parse(invalid, 10, 10), invalid);

    // Round trip: random frames, random sets of regions encoded the way LSMCapture does (rows of
    // each region, LZ4 when that is smaller), decoded and copied into the host's last frame.
    std::mt19937 rng(7);
    auto pick = [&](int lo, int hi) { return std::uniform_int_distribution<int>(lo, hi)(rng); };
    for (int round = 0; round < 10000; ++round) {
        const int w = pick(1, 64), h = pick(1, 64);
        std::vector<uint8_t> before(size_t(w) * h * 4), after;
        for (auto& b : before) b = uint8_t(pick(0, 3) * 60);   // repetitive, so LZ4 wins sometimes
        after = before;
        const int n = pick(1, 16);
        std::string header = "R 9 " + std::to_string(w) + " " + std::to_string(h) + " " + std::to_string(n);
        check(regions.parse(header), "fuzz header");
        std::vector<uint8_t> host = before;
        for (int i = 0; i < n; ++i) {
            const int rw = pick(1, w), rh = pick(1, h), rx = pick(0, w - rw), ry = pick(0, h - rh);
            std::string rows;
            for (int y = ry; y < ry + rh; ++y)
                for (int x = rx; x < rx + rw; ++x)
                    for (int c = 0; c < 4; ++c) {
                        const uint8_t v = uint8_t(pick(0, 1) ? pick(0, 255) : 17);
                        after[(size_t(y) * w + x) * 4 + c] = v;
                        rows.push_back(char(v));
                    }
            std::string packed(LZ4_compressBound(int(rows.size())), '\0');
            int psize = LZ4_compress_default(rows.data(), packed.data(), int(rows.size()), int(packed.size()));
            const bool lz4 = psize > 0 && size_t(psize) < rows.size();
            const std::string& wire = lz4 ? packed.substr(0, psize) : rows;
            const std::string line = std::to_string(rx) + " " + std::to_string(ry) + " " + std::to_string(rw) + " " +
                                     std::to_string(rh) + " " + (lz4 ? "1 " : "0 ") + std::to_string(wire.size());
            check(region.parse(line, w, h), "fuzz region line");
            std::vector<uint8_t> out(size_t(rw) * rh * 4);
            check(region.decode(wire, out.data()), "fuzz region decodes");
            for (int y = 0; y < rh; ++y)
                std::memcpy(&host[(size_t(ry + y) * w + rx) * 4], &out[size_t(y) * rw * 4], size_t(rw) * 4);
            if (lz4) check(!region.decode(wire.substr(0, wire.size() - 1), out.data()), "truncated region rejected");
        }
        check(host == after, "regions rebuild the guest's frame");
    }

    // Odd tiled width (e.g. w=945, h=200 where 945*4 != 64-byte aligned stride) multi-region patch round-trip.
    {
        const int w = 945, h = 200;
        std::vector<uint8_t> before(size_t(w) * h * 4, 0x20), after = before;
        std::vector<std::array<int, 4>> rects = {
            {0, 0, 945, 32},
            {19, 64, 626, 96},
            {913, 32, 32, 168},
        };
        std::vector<uint8_t> host = before;
        RegionFrame rf;
        check(rf.parse("R 67 945 200 3") && rf.w == w && rf.h == h && rf.count == 3, "odd-width R header");
        for (const auto& rc : rects) {
            const int rx = rc[0], ry = rc[1], rw = rc[2], rh = rc[3];
            std::string rows(size_t(rw) * rh * 4, 0);
            for (int y = 0; y < rh; ++y) {
                for (int x = 0; x < rw; ++x) {
                    const uint8_t b = uint8_t((rx + x) & 0xFF);
                    const uint8_t g = uint8_t((ry + y) & 0xFF);
                    const uint8_t r = uint8_t(((rx + x) ^ (ry + y)) & 0xFF);
                    const size_t dst_off = (size_t(ry + y) * w + (rx + x)) * 4;
                    const size_t src_off = (size_t(y) * rw + x) * 4;
                    after[dst_off + 0] = b; after[dst_off + 1] = g; after[dst_off + 2] = r; after[dst_off + 3] = 255;
                    rows[src_off + 0] = char(b); rows[src_off + 1] = char(g); rows[src_off + 2] = char(r); rows[src_off + 3] = char(255);
                }
            }
            std::string packed(LZ4_compressBound(int(rows.size())), 0);
            int psize = LZ4_compress_default(rows.data(), packed.data(), int(rows.size()), int(packed.size()));
            const bool lz4 = psize > 0 && size_t(psize) < rows.size();
            const std::string& wire = lz4 ? packed.substr(0, psize) : rows;
            CaptureRegion cr;
            const std::string line = std::to_string(rx) + " " + std::to_string(ry) + " " + std::to_string(rw) + " " +
                                     std::to_string(rh) + " " + (lz4 ? "1 " : "0 ") + std::to_string(wire.size());
            check(cr.parse(line, w, h), "odd-width region parse");
            std::vector<uint8_t> out(size_t(rw) * rh * 4);
            check(cr.decode(wire, out.data()), "odd-width region decode");
            for (int y = 0; y < rh; ++y)
                std::memcpy(&host[(size_t(ry + y) * w + rx) * 4], &out[size_t(y) * rw * 4], size_t(rw) * 4);
        }
        check(host == after, "odd-width 945px multi-region patch matches exact pixels");
    }

    // Random lines never pass as regions that leave the frame.
    for (int round = 0; round < 100000; ++round) {
        std::string line;
        for (int i = 0, n = pick(0, 7); i < n; ++i)
            line += (i ? " " : "") + std::to_string(pick(-3, 3) == 0 ? -pick(0, 99999) : pick(0, 99));
        if (region.parse(line, 64, 64))
            check(region.x >= 0 && region.y >= 0 && region.x + region.w <= 64 && region.y + region.h <= 64 &&
                  region.size == (region.compressed ? region.size : size_t(region.w) * region.h * 4), line.c_str());
    }
}
