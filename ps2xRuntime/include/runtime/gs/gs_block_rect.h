#pragma once

// Which GS memory blocks a rectangle of a buffer occupies (session 19, AMPLITUDE_RECOMP.md 4 #170).
// Used by the GPU backend to decide whether a texture or CLUT read really touches pixels a GL render
// target holds; checked against the GS memory model's own per-pixel addressing in ps2_gs_tests.

#include "runtime/gs/gs_types.h"

#include <algorithm>
#include <cstdint>
#include <vector>

namespace gsblocks
{
    // Block arrangement within a page: 8x4 blocks (CT32/CT24/T8) or 4x8 (CT16/T4).
    constexpr uint8_t kWide[4][8] = {{0, 1, 4, 5, 16, 17, 20, 21},
                                     {2, 3, 6, 7, 18, 19, 22, 23},
                                     {8, 9, 12, 13, 24, 25, 28, 29},
                                     {10, 11, 14, 15, 26, 27, 30, 31}};
    constexpr uint8_t kTall[8][4] = {{0, 2, 8, 10}, {1, 3, 9, 11}, {4, 6, 12, 14}, {5, 7, 13, 15},
                                     {16, 18, 24, 26}, {17, 19, 25, 27}, {20, 22, 28, 30}, {21, 23, 29, 31}};
    constexpr uint32_t kBlocksInMemory = 512u * 32u; // 4 MB of 8 KB pages

    // Global block numbers the rectangle [x0,x1) x [y0,y1) of a buffer (base block, width in 64-pixel
    // units) occupies, sorted and unique. False when the format's arrangement is not modelled here
    // (CT16S, the Z and H formats) or the rectangle spans more than maxCells blocks: callers then
    // keep their conservative page rule.
    inline bool rectBlocks(uint32_t baseBlock, uint32_t bw64, uint8_t psm, uint32_t x0, uint32_t y0, uint32_t x1,
                           uint32_t y1, std::vector<uint32_t> &out, uint32_t maxCells = 512u)
    {
        bool tall = false;
        uint32_t pw = 64u, ph = 32u;
        switch (psm)
        {
        case GS_PSM_CT32:
        case GS_PSM_CT24:
            break;
        case GS_PSM_T8:
            pw = 128u;
            ph = 64u;
            break;
        case GS_PSM_CT16:
            tall = true;
            ph = 64u;
            break;
        case GS_PSM_T4:
            tall = true;
            pw = 128u;
            ph = 128u;
            break;
        default:
            return false;
        }
        if (x1 <= x0 || y1 <= y0)
            return false;
        const uint32_t cols = tall ? 4u : 8u, rows = tall ? 8u : 4u;
        const uint32_t bw = pw / cols, bh = ph / rows;
        const uint32_t bx0 = x0 / bw, bx1 = (x1 + bw - 1u) / bw;
        const uint32_t by0 = y0 / bh, by1 = (y1 + bh - 1u) / bh;
        if ((bx1 - bx0) * (by1 - by0) > maxCells)
            return false;
        const uint32_t pagesPerRow = std::max<uint32_t>(1u, (std::max<uint32_t>(bw64, 1u) * 64u) / pw);
        out.clear();
        for (uint32_t by = by0; by < by1; ++by)
        {
            for (uint32_t bx = bx0; bx < bx1; ++bx)
            {
                const uint32_t page = ((by * bh) / ph) * pagesPerRow + (bx * bw) / pw;
                const uint32_t inPage = tall ? kTall[by % rows][bx % cols] : kWide[by % rows][bx % cols];
                out.push_back((baseBlock + page * 32u + inPage) % kBlocksInMemory);
            }
        }
        std::sort(out.begin(), out.end());
        out.erase(std::unique(out.begin(), out.end()), out.end());
        return true;
    }

    // Session 29, the inverse: where block `block` lies in a buffer (base block, width in 64-pixel
    // units, format) - its cell [x, x + w) x [y, y + h) in pixels. False for formats not modelled
    // here, or a block below the buffer's base.
    inline bool blockCell(uint32_t baseBlock, uint32_t bw64, uint8_t psm, uint32_t block, uint32_t &x, uint32_t &y,
                          uint32_t &w, uint32_t &h)
    {
        bool tall = false;
        uint32_t pw = 64u, ph = 32u;
        switch (psm)
        {
        case GS_PSM_CT32:
        case GS_PSM_CT24:
            break;
        case GS_PSM_T8:
            pw = 128u;
            ph = 64u;
            break;
        case GS_PSM_CT16:
            tall = true;
            ph = 64u;
            break;
        case GS_PSM_T4:
            tall = true;
            pw = 128u;
            ph = 128u;
            break;
        default:
            return false;
        }
        if (block < baseBlock)
            return false;
        const uint32_t cols = tall ? 4u : 8u, rows = tall ? 8u : 4u;
        w = pw / cols;
        h = ph / rows;
        const uint32_t pagesPerRow = std::max<uint32_t>(1u, (std::max<uint32_t>(bw64, 1u) * 64u) / pw);
        const uint32_t rel = block - baseBlock, page = rel / 32u, inPage = rel % 32u;
        for (uint32_t r = 0; r < rows; ++r)
            for (uint32_t c = 0; c < cols; ++c)
                if ((tall ? kTall[r][c] : kWide[r][c]) == inPage)
                {
                    x = (page % pagesPerRow) * pw + c * w;
                    y = (page / pagesPerRow) * ph + r * h;
                    return true;
                }
        return false;
    }

    inline bool sortedIntersect(const std::vector<uint32_t> &a, const std::vector<uint32_t> &b)
    {
        size_t i = 0, j = 0;
        while (i < a.size() && j < b.size())
        {
            if (a[i] == b[j])
                return true;
            if (a[i] < b[j])
                ++i;
            else
                ++j;
        }
        return false;
    }
}
