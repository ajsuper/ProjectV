// How big the voxel pool may be and how far a bank grows (graphics/voxel_pool_sizing.h): a grow holds the old
// bank and the new one until its copy is done, so near the budget it grows by less, and never past what the
// GPU reports free (docs/plans/known-latent-issues.md #32).

#include "doctest/doctest.h"

#include "graphics/voxel_pool_sizing.h"

using namespace projv::graphics;

namespace {
    constexpr uint64_t kPage = 256ull << 20;   // GPU_POOL_PAGE_BYTES
    constexpr uint64_t kGB = 1ull << 30;
    constexpr uint64_t kReserve = 512ull << 20;
    constexpr int64_t kUnknown = -1;
}

TEST_CASE("pool sizing: free GPU memory is the budget less what the process holds") {
    CHECK(gpuFreeBytes(8 * int64_t(kGB), 3 * int64_t(kGB)) == 5 * int64_t(kGB));
    CHECK(gpuFreeBytes(4 * int64_t(kGB), 5 * int64_t(kGB)) == 0);    // over budget: nothing free, not negative
    CHECK(gpuFreeBytes(0, 0) == -1);                                  // not reported
    CHECK(gpuFreeBytes(-INT64_MAX, -INT64_MAX) == -1);               // bgfx's "not reported"
    CHECK(gpuFreeBytes(8 * int64_t(kGB), -INT64_MAX) == -1);
}

TEST_CASE("pool sizing: the default budget is a share of free memory plus the pool, so it does not grow with the pool") {
    const uint64_t fallback = 512ull << 20, floorBytes = 256ull << 20;
    CHECK(defaultPoolBudget(kUnknown, 0, 0.85, fallback, floorBytes) == fallback);
    CHECK(defaultPoolBudget(int64_t(4 * kGB), 2 * kGB, 0.5, fallback, floorBytes) == 3 * kGB);
    CHECK(defaultPoolBudget(0, 0, 0.85, fallback, floorBytes) == floorBytes);
    // The pool grows by 1 GB: free shrinks by the same, and the budget stays where it was. (Counting the pool
    // on top of gpuMemoryMax, which already holds it, raised the budget by 0.85 GB a GB grown.)
    const uint64_t before = defaultPoolBudget(int64_t(5 * kGB), 2 * kGB, 0.85, fallback, floorBytes);
    const uint64_t after = defaultPoolBudget(int64_t(4 * kGB), 3 * kGB, 0.85, fallback, floorBytes);
    CHECK(before == after);
}

TEST_CASE("pool sizing: far from the budget a bank doubles") {
    const BankGrowth g = bankGrowth(2, 2, 20, 12, kUnknown, kPage, kReserve);
    CHECK(g.pages == 4u);
    CHECK(g.limit == GrowLimit::Doubled);
    CHECK(g.grows(2));
    CHECK(bankGrowth(0, 0, 20, 12, kUnknown, kPage, kReserve).pages == 1u);   // at least one page more
    const BankGrowth roomy = bankGrowth(3, 1, 24, 12, int64_t(20 * kGB), kPage, kReserve);
    CHECK(roomy.pages == 6u);
    CHECK(roomy.limit == GrowLimit::Doubled);
}

TEST_CASE("pool sizing: a bank stops at its most pages and at the budget") {
    const BankGrowth atMax = bankGrowth(8, 0, 48, 12, kUnknown, kPage, kReserve);
    CHECK(atMax.pages == 12u);
    CHECK(atMax.limit == GrowLimit::BankMax);
    const BankGrowth full = bankGrowth(12, 0, 48, 12, kUnknown, kPage, kReserve);
    CHECK_FALSE(full.grows(12));
    CHECK(full.pages == 12u);
    CHECK(full.limit == GrowLimit::BankMax);
    const BankGrowth spent = bankGrowth(6, 4, 10, 12, kUnknown, kPage, kReserve);   // 6 + 4 = the budget
    CHECK_FALSE(spent.grows(6));
    CHECK(spent.limit == GrowLimit::Budget);
    const BankGrowth lowered = bankGrowth(6, 4, 8, 12, kUnknown, kPage, kReserve);  // the program lowered it
    CHECK_FALSE(lowered.grows(6));
    CHECK(lowered.pages == 6u);
}

TEST_CASE("pool sizing: near the budget a grow leaves room for its copy") {
    // Budget 22 pages (5.5 GB), the other bank 2: doubling 6 to 12 holds 2 + 6 + 12 = 20 while it copies,
    // inside; doubling 8 to 16 would hold 26. The copy's room is 22 - 2 - 8 = 12 pages.
    CHECK(bankGrowth(6, 2, 22, 12, kUnknown, kPage, kReserve).pages == 12u);
    const BankGrowth g = bankGrowth(8, 2, 22, 12, kUnknown, kPage, kReserve);
    CHECK(g.pages == 12u);
    CHECK(g.limit == GrowLimit::BankMax);
    const BankGrowth copy = bankGrowth(8, 2, 20, 16, kUnknown, kPage, kReserve);
    CHECK(copy.pages == 10u);   // 20 - 2 - 8: the copy fills the budget, no more
    CHECK(copy.limit == GrowLimit::Copy);
    CHECK(copy.pages < 16u);    // less than double
}

TEST_CASE("pool sizing: past half the budget a grow is a quarter, and only where the GPU has room") {
    // Old 10 of a 22-page budget, other 2: no grow keeps its copy inside the budget (10 + 11 + 2 > 22).
    const BankGrowth blind = bankGrowth(10, 2, 22, 16, kUnknown, kPage, kReserve);
    CHECK(blind.pages == 12u);   // 10 + 10/4
    CHECK(blind.limit == GrowLimit::Copy);
    // The GPU has 1.25 GB free: with the reserve, three pages fit -- not even the old bank's size.
    const BankGrowth tight = bankGrowth(10, 2, 22, 16, int64_t(kGB + kGB / 4), kPage, kReserve);
    CHECK_FALSE(tight.grows(10));
    CHECK(tight.pages == 10u);
    CHECK(tight.limit == GrowLimit::GpuMemory);
    // 4 GB free: fourteen pages fit beside the reserve, so the quarter step (twelve) stands.
    const BankGrowth ample = bankGrowth(10, 2, 22, 16, int64_t(4 * kGB), kPage, kReserve);
    CHECK(ample.pages == 12u);
}

TEST_CASE("pool sizing: the GPU's free memory bounds a grow the budget allows") {
    // The issue's case: a 5.5 GB budget (22 pages) on an 8 GB card with 3 GB free. A bank of 5 pages may double
    // to 10 by the budget (2 + 5 + 10 < 22), but 10 pages are 2.5 GB, and 3 GB less the reserve holds 10 only
    // just; with 2.5 GB free it holds 8.
    CHECK(bankGrowth(5, 2, 22, 12, int64_t(3 * kGB), kPage, kReserve).pages == 10u);
    const BankGrowth g = bankGrowth(5, 2, 22, 12, int64_t(5 * kGB / 2), kPage, kReserve);
    CHECK(g.pages == 8u);
    CHECK(g.limit == GrowLimit::GpuMemory);
    // Nothing free: no grow, and the caller keeps the old bank rather than repacking.
    const BankGrowth none = bankGrowth(5, 2, 22, 12, 0, kPage, kReserve);
    CHECK_FALSE(none.grows(5));
    CHECK(none.limit == GrowLimit::GpuMemory);
}

TEST_CASE("pool sizing: with a program budget a bank's first grow goes to its share, by the measured split") {
    // 18 pages of budget, the banks holding 300 and 200 MB: 60% and 40%.
    CHECK(budgetShare(300 * (1ull << 20), 200 * (1ull << 20), 1, false, 18, 12) == 11);   // 10.8, rounded
    CHECK(budgetShare(200 * (1ull << 20), 300 * (1ull << 20), 1, false, 18, 12) == 7);    // 7.2
    // The other bank has its share: this one takes what it left.
    CHECK(budgetShare(200 * (1ull << 20), 300 * (1ull << 20), 11, true, 18, 12) == 7);
    // Never into the other bank's pages, never past a bank's most, never under a page.
    CHECK(budgetShare(900, 100, 4, false, 10, 12) == 6);
    CHECK(budgetShare(1, 0, 1, false, 40, 12) == 12);
    CHECK(budgetShare(0, 1, 18, true, 18, 12) == 1);
    // Nothing measured yet: half each.
    CHECK(budgetShare(0, 0, 1, false, 18, 12) == 9);
}
