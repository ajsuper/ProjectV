// The voxel pool's allocator (graphics/range_allocator.h, PagedAllocator): one space of texel indices over
// pages, no range crossing a page, geometry and materials from the same pages
// (docs/plans/scene-optimization.md D8, D9).

#include "doctest/doctest.h"

#include <algorithm>
#include <random>
#include <vector>

#include "graphics/range_allocator.h"

using projv::graphics::PagedAllocator;

TEST_CASE("paged allocator: ranges stay inside one page and fill the pages in order") {
    PagedAllocator a;
    a.reset(3, 8);   // pages of 256 texels
    const uint32_t first = a.alloc(200);
    CHECK(first == 0u);
    const uint32_t second = a.alloc(100);   // does not fit page 0's 56 left: page 1
    CHECK(second == 256u);
    const uint32_t third = a.alloc(56);     // fits page 0's tail
    CHECK(third == 200u);
    CHECK(a.alloc(257) == PagedAllocator::INVALID);   // larger than a page
    CHECK(a.alloc(0) == 0u);
    CHECK(a.freeTexels() == 3u * 256u - 356u);
}

TEST_CASE("paged allocator: full, then freed, then grown") {
    PagedAllocator a;
    a.reset(2, 8);
    CHECK(a.alloc(256) == 0u);
    CHECK(a.alloc(256) == 256u);
    CHECK(a.alloc(1) == PagedAllocator::INVALID);
    a.free(256, 256);
    CHECK(a.alloc(10) == 256u);
    a.addPages(1);
    CHECK(a.alloc(250) == 512u);   // page 1 has 246 left
    CHECK(a.pageCount() == 3u);
}

TEST_CASE("paged allocator: a dropped page is skipped and keeps its place until restored") {
    PagedAllocator a;
    a.reset(3, 8);
    CHECK(a.alloc(256) == 0u);
    a.dropPage(1);
    CHECK_FALSE(a.present(1));
    CHECK(a.presentCount() == 2u);
    CHECK(a.firstAbsent() == 1u);
    CHECK(a.alloc(10) == 512u);   // page 1 is absent: page 2
    CHECK(a.freeTexels() == 246u);
    CHECK_FALSE(a.reserve(256, 1));
    a.free(300, 5);               // in an absent page: nothing
    CHECK(a.pageFreeTexels(1) == 0u);
    a.restorePage(1);
    CHECK(a.alloc(10) == 256u);
    a.restorePage(5);             // past the end: pages 3 and 4 come absent
    CHECK(a.pageCount() == 6u);
    CHECK(a.presentCount() == 4u);
    CHECK(a.firstAbsent() == 3u);
    CHECK(a.alloc(256) == 5u * 256u);
}

TEST_CASE("paged allocator: reserve seeds a packed layout and refuses a range across a page") {
    PagedAllocator a;
    a.reset(2, 8);
    CHECK(a.reserve(0, 100));
    CHECK(a.reserve(256, 256));
    CHECK_FALSE(a.reserve(200, 100));   // crosses into page 1
    CHECK_FALSE(a.reserve(50, 10));     // already used
    CHECK(a.alloc(156) == 100u);
    CHECK(a.alloc(1) == PagedAllocator::INVALID);
}

TEST_CASE("paged allocator: random alloc and free never overlap and never cross a page") {
    PagedAllocator a;
    a.reset(4, 10);
    std::mt19937 rng(7);
    struct Live { uint32_t at, len; };
    std::vector<Live> live;
    for (int step = 0; step < 20000; ++step) {
        if (live.empty() || rng() % 3 != 0) {
            const uint32_t len = 1 + rng() % 300;
            const uint32_t at = a.alloc(len);
            if (at == PagedAllocator::INVALID) continue;
            REQUIRE((at >> 10) == ((at + len - 1) >> 10));
            for (const Live& l : live) REQUIRE((at + len <= l.at || l.at + l.len <= at));
            live.push_back({at, len});
        } else {
            const size_t i = rng() % live.size();
            a.free(live[i].at, live[i].len);
            live.erase(live.begin() + long(i));
        }
    }
    uint64_t used = 0;
    for (const Live& l : live) used += l.len;
    CHECK(a.freeTexels() + used == 4u * 1024u);
}
