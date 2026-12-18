#ifndef PROJV_RANGE_ALLOCATOR_H
#define PROJV_RANGE_ALLOCATOR_H

#include <algorithm>
#include <cstdint>
#include <vector>

namespace projv::graphics {
    // A tiny first-fit free-list suballocator over a 1D space [0, capacity) measured in abstract
    // "units". Callers choose the unit: for the tree64 texture a unit is one RGB texel (3 uint32),
    // for the voxelType texture one RGBA texel (4 uint32), for the header texture one row. It hands
    // out contiguous [offset, offset+length) ranges and reclaims them on free, coalescing adjacent
    // free ranges so a stream of alloc/free doesn't fragment into dust. alloc() returns INVALID when
    // no single free range is large enough (the caller then grows the backing texture and re-inits).
    //
    // This is the persistent GPU layout state that createTexturesForScene used to throw away: it lets
    // a blob be added, resized, or freed without repacking every other blob. It is pure CPU
    // bookkeeping (no GPU), so it is unit-testable headlessly.
    struct RangeAllocator {
        static constexpr uint32_t INVALID = 0xFFFFFFFFu;

        struct FreeRange { uint32_t offset; uint32_t length; };

        uint32_t capacity = 0;
        // Sorted by offset, non-overlapping and non-adjacent (always coalesced). Invariant maintained
        // by alloc()/free().
        std::vector<FreeRange> freeList;

        // Resets to a single free range covering [0, cap). Call after (re)sizing the backing texture.
        void reset(uint32_t cap) {
            capacity = cap;
            freeList.clear();
            if (cap > 0) freeList.push_back({0u, cap});
        }

        // Marks [offset, offset+length) as already in use (used to seed the allocator from an
        // existing packed layout, e.g. the bulk build in createTexturesForScene). Assumes the region
        // is currently free. length 0 is a no-op.
        //
        // Returns false when no free range contains the request -- normally because the caller's
        // packed layout is larger than `capacity`. On failure NOTHING is marked used, so the region
        // stays free and the next alloc() will hand it out on top of live data. Callers must treat
        // false as fatal for the layout they just built, never ignore it.
        [[nodiscard]] bool reserve(uint32_t offset, uint32_t length) {
            if (length == 0) return true;
            for (size_t i = 0; i < freeList.size(); i++) {
                FreeRange& fr = freeList[i];
                if (offset >= fr.offset && offset + length <= fr.offset + fr.length) {
                    uint32_t tailOffset = offset + length;
                    uint32_t tailLength = (fr.offset + fr.length) - tailOffset;
                    uint32_t headLength = offset - fr.offset;
                    // Rewrite this free range as the head remainder, then insert the tail remainder.
                    if (headLength > 0) {
                        fr.length = headLength;
                        if (tailLength > 0) freeList.insert(freeList.begin() + i + 1, {tailOffset, tailLength});
                    } else if (tailLength > 0) {
                        fr.offset = tailOffset;
                        fr.length = tailLength;
                    } else {
                        freeList.erase(freeList.begin() + i);
                    }
                    return true;
                }
            }
            return false;
        }

        // Allocates length units first-fit. Returns the offset, or INVALID if there is no free range
        // large enough. A zero-length allocation returns offset 0 and touches nothing (a chunk with no
        // voxelType data reads an empty [start, start) range, so the offset is never dereferenced).
        uint32_t alloc(uint32_t length) {
            if (length == 0) return 0u;
            for (size_t i = 0; i < freeList.size(); i++) {
                if (freeList[i].length >= length) {
                    uint32_t off = freeList[i].offset;
                    freeList[i].offset += length;
                    freeList[i].length -= length;
                    if (freeList[i].length == 0) freeList.erase(freeList.begin() + i);
                    return off;
                }
            }
            return INVALID;
        }

        // Returns [offset, offset+length) to the free pool, coalescing with neighbours. length 0 is a
        // no-op (mirrors a zero-length alloc).
        void free(uint32_t offset, uint32_t length) {
            if (length == 0) return;
            size_t i = 0;
            while (i < freeList.size() && freeList[i].offset < offset) i++;
            freeList.insert(freeList.begin() + i, {offset, length});
            coalesce();
        }

        // Largest single contiguous free range (0 if full). Handy for deciding when to grow.
        uint32_t largestFreeRun() const {
            uint32_t best = 0;
            for (const FreeRange& fr : freeList) if (fr.length > best) best = fr.length;
            return best;
        }

    private:
        // Merge adjacent free ranges. Assumes freeList is sorted by offset.
        void coalesce() {
            for (size_t i = 0; i + 1 < freeList.size();) {
                if (freeList[i].offset + freeList[i].length == freeList[i + 1].offset) {
                    freeList[i].length += freeList[i + 1].length;
                    freeList.erase(freeList.begin() + i + 1);
                } else {
                    i++;
                }
            }
        }
    };

    // A RangeAllocator per page of the voxel pool (docs/plans/scene-optimization.md D9): one space of
    // global texel indices, page p holding [p << pageShift, (p + 1) << pageShift), with no range crossing
    // a page -- a page is one layer of a texture array, so a range that crossed one would not be
    // contiguous in any texture. Geometry and materials allocate from the same pages, so neither has a
    // share of the pool to outgrow. First fit, page by page. Pure CPU bookkeeping, unit-tested headlessly.
    //
    // A page can be absent: taken out (dropPage) when its memory is given back, so nothing is allocated in
    // it until it is put back (restorePage). An absent page is a RangeAllocator of no capacity: it has no
    // free texels and keeps its place, so every other page keeps its index.
    struct PagedAllocator {
        static constexpr uint32_t INVALID = RangeAllocator::INVALID;

        uint32_t pageShift = 24;
        std::vector<RangeAllocator> pages;

        uint32_t pageTexels() const { return 1u << pageShift; }
        uint32_t pageCount() const { return uint32_t(pages.size()); }

        // `count` empty pages of 2^shift texels.
        void reset(uint32_t count, uint32_t shift) {
            pageShift = shift;
            pages.assign(count, RangeAllocator{});
            for (RangeAllocator& p : pages) p.reset(pageTexels());
        }

        // More empty pages after the ones there are; what they hold is untouched.
        void addPages(uint32_t count) {
            for (uint32_t i = 0; i < count; ++i) {
                pages.emplace_back();
                pages.back().reset(pageTexels());
            }
        }

        // A range of `length` texels inside one page, as a global index; INVALID when no page has room
        // (or `length` is larger than a page). Zero length returns 0 and takes nothing, as RangeAllocator.
        uint32_t alloc(uint32_t length) {
            if (length == 0) return 0u;
            if (length > pageTexels()) return INVALID;
            for (uint32_t p = 0; p < pages.size(); ++p) {
                const uint32_t local = pages[p].alloc(length);
                if (local != RangeAllocator::INVALID) return (p << pageShift) | local;
            }
            return INVALID;
        }

        void free(uint32_t global, uint32_t length) {
            if (length == 0) return;
            const uint32_t p = global >> pageShift;
            if (present(p)) pages[p].free(global & (pageTexels() - 1u), length);
        }

        bool present(uint32_t p) const { return p < pages.size() && pages[p].capacity > 0; }
        uint32_t presentCount() const {
            uint32_t n = 0;
            for (const RangeAllocator& page : pages) n += page.capacity > 0;
            return n;
        }
        uint64_t pageFreeTexels(uint32_t p) const {
            uint64_t n = 0;
            if (p < pages.size())
                for (const RangeAllocator::FreeRange& fr : pages[p].freeList) n += fr.length;
            return n;
        }
        // Takes page p out, whatever it holds (the caller has checked it holds nothing).
        void dropPage(uint32_t p) {
            if (p < pages.size()) pages[p].reset(0);
        }
        // Puts page p back, empty, adding absent pages before it if there are fewer.
        void restorePage(uint32_t p) {
            while (pages.size() <= p) {
                pages.emplace_back();
                pages.back().reset(0);
            }
            pages[p].reset(pageTexels());
        }
        // The first absent page, or pageCount() when every page is there.
        uint32_t firstAbsent() const {
            for (uint32_t p = 0; p < pages.size(); ++p)
                if (pages[p].capacity == 0) return p;
            return pageCount();
        }

        // Marks a range in use (seeding from a packed layout); false when it is not free or crosses a page.
        [[nodiscard]] bool reserve(uint32_t global, uint32_t length) {
            if (length == 0) return true;
            const uint32_t p = global >> pageShift, local = global & (pageTexels() - 1u);
            if (p >= pages.size() || uint64_t(local) + length > pageTexels()) return false;
            return pages[p].reserve(local, length);
        }

        uint64_t freeTexels() const {
            uint64_t n = 0;
            for (const RangeAllocator& p : pages)
                for (const RangeAllocator::FreeRange& fr : p.freeList) n += fr.length;
            return n;
        }

        uint32_t largestFreeRun() const {
            uint32_t best = 0;
            for (const RangeAllocator& p : pages) best = std::max(best, p.largestFreeRun());
            return best;
        }
    };
}

#endif
