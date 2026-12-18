#ifndef PROJV_VOXEL_POOL_SIZING_H
#define PROJV_VOXEL_POOL_SIZING_H

#include <algorithm>
#include <cstdint>

namespace projv::graphics {
    // How big the voxel pool may be, and how far a bank may grow (data_structures/gpuData.h, GPU_POOL_*;
    // gpu_interface.cpp sizes the pool with these). Pure arithmetic, no GPU, so it is unit-tested headlessly.

    // GPU memory as gpu::frameStats() reports it. gpuMemoryMax is the device-local heaps' *budget*, which Vulkan's
    // VK_EXT_memory_budget defines to include what the process already holds (as D3D12's does);
    // gpuMemoryUsed is what the process holds. The bytes the GPU can still give this process, or -1 when the
    // backend does not report them (GL, Metal, and Vulkan before the first frame).
    inline int64_t gpuFreeBytes(int64_t gpuMemoryMax, int64_t gpuMemoryUsed) {
        if (gpuMemoryMax <= 0 || gpuMemoryUsed < 0) return -1;
        return gpuMemoryMax > gpuMemoryUsed ? gpuMemoryMax - gpuMemoryUsed : 0;
    }

    // The pool's budget when the program set none: `fraction` of what the pool could have -- the GPU's free
    // bytes plus what the pool already holds (so a grow does not shrink the next budget, and nothing the pool
    // holds is counted twice). `fallback` when the GPU reports nothing; never below `floorBytes`.
    inline uint64_t defaultPoolBudget(int64_t freeBytes, uint64_t poolBytes, double fraction, uint64_t fallback,
                                      uint64_t floorBytes) {
        if (freeBytes < 0) return fallback;
        const uint64_t budget = uint64_t(double(uint64_t(freeBytes) + poolBytes) * fraction);
        return std::max(budget, floorBytes);
    }

    // What bounded a bank's grow (bankGrowth).
    enum class GrowLimit : uint8_t {
        Doubled,     // twice the pages: nothing near
        BankMax,     // the most pages a bank holds
        Budget,      // the budget, with the other bank's pages counted
        Copy,        // near the budget: the grow holds the old bank too while it copies, so it grows less
        GpuMemory,   // what the GPU has free now
        Share,       // straight to its share of the program's budget (budgetShare)
    };

    struct BankGrowth {
        uint32_t pages = 0;                    // the bank's new size; not more than it has: no grow
        GrowLimit limit = GrowLimit::Doubled;
        bool grows(uint32_t oldPages) const { return pages > oldPages; }
    };

    // The size a full bank of `oldPages` grows to. A grow makes a bank of the new size and copies the old one
    // across (gpu_interface.cpp growBank), so for a frame the GPU holds both: `otherPages + oldPages + new`.
    //
    // - Twice the pages (at least one more), at most `maxBankPages`, and with `otherPages` within `budgetPages`.
    // - Near the budget, by less: no more than leaves the copy inside the budget (budget - other - old), while
    //   that still grows the bank. Past that every grow's copy passes the budget for a frame; it grows by a
    //   quarter (at least a page), and only as far as the GPU has room.
    // - With the GPU's free bytes known (`freeBytes` >= 0), the new bank and `reserveBytes` (render targets,
    //   staging, what the stats have not caught up with) must fit in them. Not knowing them, the budget is all
    //   there is to go by.
    // `pages <= oldPages`: no grow. `limit` says why: Budget or BankMax, the pool is as big as it may be;
    // GpuMemory, the GPU has no room now (keep the old bank, and try again later).
    inline BankGrowth bankGrowth(uint32_t oldPages, uint32_t otherPages, uint32_t budgetPages, uint32_t maxBankPages,
                                 int64_t freeBytes, uint64_t pageBytes, uint64_t reserveBytes) {
        BankGrowth g;
        g.pages = std::max(oldPages * 2u, oldPages + 1u);
        if (g.pages > maxBankPages) { g.pages = maxBankPages; g.limit = GrowLimit::BankMax; }
        const uint32_t room = budgetPages > otherPages ? budgetPages - otherPages : 0u;
        if (g.pages > room) { g.pages = room; g.limit = GrowLimit::Budget; }
        if (g.pages <= oldPages) { g.pages = oldPages; return g; }

        // The copy: other + old + new within the budget, while that leaves a grow.
        const uint32_t copyRoom = room > oldPages ? room - oldPages : 0u;
        if (copyRoom > oldPages) {
            if (g.pages > copyRoom) { g.pages = copyRoom; g.limit = GrowLimit::Copy; }
        } else {
            const uint32_t step = std::max(1u, oldPages / 4u);
            if (g.pages > oldPages + step) { g.pages = oldPages + step; g.limit = GrowLimit::Copy; }
        }

        if (freeBytes >= 0 && pageBytes > 0) {
            const uint64_t spare = uint64_t(freeBytes) > reserveBytes ? uint64_t(freeBytes) - reserveBytes : 0u;
            const uint64_t fits = spare / pageBytes;
            if (uint64_t(g.pages) > fits) {
                g.pages = uint32_t(fits);
                g.limit = GrowLimit::GpuMemory;
                if (g.pages <= oldPages) g.pages = oldPages;
            }
        }
        return g;
    }

    // With a budget the program set (VoxelMemory::budgetBytes), how many pages a bank's first grow goes to at
    // once: its share of the budget, by what the two banks hold now (`bankBytes`, `otherBytes`: their kinds'
    // split, measured), or, when the other bank already has its share (`otherSized`), all the budget it left.
    // Growing by copy holds the old bank and the new one together, so growing a step at a time stops short of
    // the budget (at about two thirds of the GPU's free memory on an 8 GB card); one grow while the bank is
    // still small copies only that. Never less than one page, never past `maxBankPages`, and never into the
    // other bank's pages. A bank that later fills past its share grows by bankGrowth.
    inline uint32_t budgetShare(uint64_t bankBytes, uint64_t otherBytes, uint32_t otherPages, bool otherSized,
                                uint32_t budgetPages, uint32_t maxBankPages) {
        const uint32_t left = budgetPages > otherPages ? budgetPages - otherPages : 0u;
        uint32_t share = left;
        if (!otherSized) {
            const uint64_t both = bankBytes + otherBytes;
            share = both ? uint32_t((double(budgetPages) * double(bankBytes)) / double(both) + 0.5) : budgetPages / 2u;
            share = std::min(share, left);
        }
        return std::clamp(share, 1u, std::max(1u, maxBankPages));
    }
}

#endif
