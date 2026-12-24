// ProjectV falling-sand demo (docs/plans/falling-sand.md): a 3D falling-sand sandbox -- sand, water, oil, lava,
// steam and fire as cells with a velocity each, falling, splashing, layering by density, rising and fading.
//
//   ./falling_sand_demo                    the test scene, drawn with film (window.cpp: its controls)
//   ./falling_sand_demo --headless-check   (or FALLING_SAND_SELFTEST=1) no window: the automaton's checks, run
//                                          headless; prints SANDTEST lines, exits 0 or 1
//
// The tools come in F4.
#include <array>
#include <chrono>
#include <memory>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "automaton.h"
#include "beside.h"
#include "maps.h"
#include "structure.h"
#include "test_scene.h"
#include "workers.h"

namespace {

    using falling_sand::Automaton;
    using falling_sand::Kind;
    namespace mat = falling_sand::mat;
    using projv::core::ivec3;

    int g_checks = 0, g_failed = 0;
    double g_tickMs = 0.0;
    uint64_t g_ticks = 0;

    void check(bool ok, const std::string& what) {
        ++g_checks;
        if (!ok) ++g_failed;
        std::printf("SANDTEST: %s %s\n", ok ? "ok  " : "FAIL", what.c_str());
        std::fflush(stdout);
    }

    void run(Automaton& world, int ticks) {
        const auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < ticks; ++i) world.tick();
        g_tickMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        g_ticks += uint64_t(ticks);
    }

    // Ticks until nothing moved for `quiet` ticks in a row, at most `limit`; the ticks it took, or -1.
    int runUntilStill(Automaton& world, int limit, int quiet = 30) {
        int still = 0;
        for (int i = 0; i < limit; ++i) {
            run(world, 1);
            still = world.movedLastTick() == 0 ? still + 1 : 0;
            if (still >= quiet) return i + 1;
        }
        return -1;
    }

    void forEachCell(const Automaton& world, const std::function<void(ivec3, uint8_t)>& fn) {
        const ivec3 s = world.size();
        for (int z = 0; z < s.z; ++z)
            for (int y = 0; y < s.y; ++y)
                for (int x = 0; x < s.x; ++x) fn(ivec3(x, y, z), world.cell(ivec3(x, y, z)).material);
    }

    bool isSand(uint8_t m) { return m >= mat::Sand && m < mat::Sand + mat::SandShades; }

    Automaton makeWorld(ivec3 blocks) {
        Automaton world(blocks, falling_sand::demoMaterials());
        const ivec3 s = world.size();
        for (int z = 0; z < s.z; ++z)
            for (int x = 0; x < s.x; ++x) world.set(ivec3(x, 0, z), mat::Stone);   // a stone floor
        return world;
    }

    // Sand poured at a point piles into a cone, and comes to rest with no grain over air.
    void checkCone() {
        Automaton world = makeWorld(ivec3(4, 4, 4));
        const ivec3 spout(32, 58, 32);
        int poured = 0;
        for (int t = 0; t < 2000; ++t) {
            if (world.cell(spout).material == mat::Air) {
                world.set(spout, falling_sand::sandAt(spout + ivec3(0, t, 0)), ivec3(0, -256, 0));
                ++poured;
            }
            run(world, 1);
        }
        const int took = runUntilStill(world, 6000);
        check(took >= 0, "a sand pile comes to rest (" + std::to_string(took) + " ticks after the pour)");
        run(world, falling_sand::kAwakeTicks + 1);
        check(world.awakeBlocks() == 0, "at rest, every block is asleep (" + std::to_string(world.awakeBlocks()) + " awake)");
        check(world.workingBlocks() == 0 && world.ownBlocks() > 0,
              "at rest, no block is a working block: all in the record (" + std::to_string(world.workingBlocks()) +
                  " working, " + std::to_string(world.ownBlocks()) + " held encoded)");
        {   // D22: the walker's peek reads the record as it is, without making a block working; outside is as asked
            std::vector<uint8_t> peeked;
            const ivec3 low(-2), high = world.size() + ivec3(2);
            world.peekMaterials(low, high, peeked, mat::Stone);
            const size_t working = world.workingBlocks();
            const ivec3 n = high - low;
            int wrong = 0;
            for (int z = low.z; z < high.z; ++z)
                for (int y = low.y; y < high.y; ++y)
                    for (int x = low.x; x < high.x; ++x) {
                        const ivec3 p(x, y, z);
                        const ivec3 q = p - low;
                        wrong += peeked[size_t(q.x) + size_t(n.x) * (size_t(q.y) + size_t(n.y) * size_t(q.z))] !=
                                 world.cell(p).material;
                    }
            check(working == 0 && wrong == 0, "a peek at the cells wakes no block and reads them as they are (" +
                                                  std::to_string(working) + " made working, " + std::to_string(wrong) + " wrong)");
            run(world, falling_sand::kAwakeTicks + 1);   // what cell() made working, put away again
        }

        int height = 0, grains = 0, floating = 0;
        double radius = 0.0;
        forEachCell(world, [&](ivec3 p, uint8_t m) {
            if (!isSand(m)) return;
            ++grains;
            height = std::max(height, p.y);
            radius = std::max(radius, std::hypot(double(p.x - spout.x), double(p.z - spout.z)));
            if (world.cell(p - ivec3(0, 1, 0)).material == mat::Air) ++floating;
        });
        check(grains == poured, "every grain poured is there (" + std::to_string(grains) + " of " +
                                    std::to_string(poured) + ")");
        check(floating == 0, "no grain rests over air (" + std::to_string(floating) + ")");
        char line[160];
        std::snprintf(line, sizeof line, "%d grains pile into a cone: %d high, %.1f across, slope %.2f", grains,
                      height, 2.0 * radius, height / std::max(radius, 1.0));
        check(height >= 4 && radius >= 4.0 && height / radius > 0.3 && height / radius < 2.0, line);
    }

    // Water poured into a basin from above, as the window's spout does, comes to rest flat: no holes or bumps left
    // in its surface by the splashes and wanders (a little water may come or go for it, a settled surface's).
    void checkPouredPool() {
        Automaton world = makeWorld(ivec3(3, 3, 3));
        for (int y = 1; y < 40; ++y)   // a 40 x 40 basin: walls at x, z = 40
            for (int i = 0; i <= 40; ++i) {
                world.set(ivec3(40, y, i), mat::Stone);
                world.set(ivec3(i, y, 40), mat::Stone);
            }
        int poured = 0;
        for (int t = 0; t < 900; ++t) {
            for (int dz = -1; dz <= 1; ++dz)
                for (int dx = -1; dx <= 1; ++dx) {
                    const ivec3 q(20 + dx, 44, 20 + dz);
                    if (world.cell(q).material == mat::Air) {
                        world.set(q, mat::Water, ivec3(0, -512, 0));
                        ++poured;
                    }
                }
            run(world, 1);
        }
        const int took = runUntilStill(world, 8000);
        std::map<int, int> depths;
        std::vector<int> depth(40 * 40, 0);
        for (int z = 0; z < 40; ++z)
            for (int x = 0; x < 40; ++x) {
                for (int y = 1; y < 40; ++y) depth[z * 40 + x] += world.cell(ivec3(x, y, z)).material == mat::Water;
                ++depths[depth[z * 40 + x]];
            }
        int level = 0, most = 0;
        for (auto [d, n] : depths)
            if (n > most) most = n, level = d;
        // Smooth: the water a whole number of layers deep but for one tidy patch -- counted as the edges between
        // neighbouring columns of different depths (a patch's outline; each hole or bump on its own adds four).
        int edges = 0;
        for (int z = 0; z < 40; ++z)
            for (int x = 0; x < 40; ++x) {
                if (x + 1 < 40) edges += depth[z * 40 + x] != depth[z * 40 + x + 1];
                if (z + 1 < 40) edges += depth[z * 40 + x] != depth[(z + 1) * 40 + x];
            }
        const long kept = long(world.counts()[mat::Water]);
        char line[220];
        std::snprintf(line, sizeof line, "a poured pool comes to rest smooth (%d edges between columns of different depths, level %d; at "
                      "rest %d ticks after the pour; %ld of %d poured kept)", edges, level, took, kept, poured);
        check(took >= 0 && edges <= 120 && kept <= poured && (poured - kept) * 20 <= poured, line);
        // Sand poured into the settled pool sinks through it and lifts the water; the water comes to rest again
        // with what it had, not more (a hole filling rule that grew layers filled the whole scene).
        for (int t = 0; t < 600; ++t) {
            const ivec3 q(12 + (t % 7), 44, 26 - (t % 5));
            if (world.cell(q).material == mat::Air) world.set(q, falling_sand::sandAt(q), ivec3(0, -256, 0));
            run(world, 1);
        }
        const int again = runUntilStill(world, 8000);
        const long after = long(world.counts()[mat::Water]);
        // Never more (a rule that made water once filled the whole scene); a little less is the settled surface's
        // lone cells evaporating, which the user accepted.
        check(again >= 0 && after <= kept && (kept - after) * 20 <= kept,
              "sand poured into it: the water comes to rest again, never with more (" + std::to_string(after) + " of " +
                  std::to_string(kept) + ", at rest " + std::to_string(again) + " ticks after)");
    }

    // Water dumped in a corner of a basin levels out.
    void checkWaterLevels() {
        Automaton world = makeWorld(ivec3(4, 2, 4));
        for (int y = 1; y < 32; ++y)   // a 32 x 32 basin: walls at x = 32 and z = 32
            for (int i = 0; i <= 32; ++i) {
                world.set(ivec3(32, y, i), mat::Stone);
                world.set(ivec3(i, y, 32), mat::Stone);
            }
        for (int z = 0; z < 16; ++z)
            for (int y = 1; y <= 16; ++y)
                for (int x = 0; x < 16; ++x) world.set(ivec3(x, y, z), mat::Water);   // 4,096: 4 deep when level
        run(world, 1800);
        int low = 1 << 30, high = 0, offLevel = 0;
        for (int z = 0; z < 32; ++z)
            for (int x = 0; x < 32; ++x) {
                int depth = 0;
                for (int y = 1; y < 32; ++y) depth += world.cell(ivec3(x, y, z)).material == mat::Water;
                low = std::min(low, depth);
                high = std::max(high, depth);
                offLevel += depth != 4;
            }
        check(world.counts()[mat::Water] == 4096, "no water is lost or made");
        // Flat to a voxel: every column within one cell of the level, nearly all of them on it (a bump and a hole
        // that came to rest apart stay, as the restlessness budget means them to).
        check(low >= 3 && high <= 5 && offLevel * 50 <= 1024,
              "water dumped in a corner levels out over the basin (depth " + std::to_string(low) + " to " +
                  std::to_string(high) + ", " + std::to_string(offLevel) + " of 1024 columns off the level of 4)");
        const int rest = runUntilStill(world, 3000);
        check(rest >= 0, "the levelled pool comes to rest (" + std::to_string(rest) + " ticks later)");
    }

    // A tank of everything mixed sorts itself by density: lava, sand, water, oil, bottom to top.
    void checkLayers() {
        Automaton world = makeWorld(ivec3(2, 4, 2));
        const uint8_t order[4] = {mat::Lava, mat::Sand, mat::Water, mat::Oil};
        for (int z = 0; z < 32; ++z)
            for (int y = 1; y <= 40; ++y)
                for (int x = 0; x < 32; ++x) {
                    const uint32_t h = uint32_t(x * 73856093u ^ y * 19349663u ^ z * 83492791u) % 4;
                    world.set(ivec3(x, y, z), order[h] == mat::Sand ? falling_sand::sandAt(ivec3(x, y, z)) : order[h]);
                }
        const std::vector<uint64_t> before = world.counts();
        run(world, 4000);

        double sum[4] = {0, 0, 0, 0};
        uint64_t n[4] = {0, 0, 0, 0};
        uint64_t inverted = 0, movable = 0;
        auto rank = [&](uint8_t m) {
            if (isSand(m)) return 1;
            for (int i = 0; i < 4; ++i)
                if (order[i] == m) return i;
            return -1;
        };
        forEachCell(world, [&](ivec3 p, uint8_t m) {
            const int r = rank(m);
            if (r < 0) return;
            sum[r] += p.y;
            ++n[r];
            ++movable;
            const int above = rank(world.cell(p + ivec3(0, 1, 0)).material);
            if (above >= 0 && above < r) ++inverted;   // something heavier right above a lighter cell
        });
        const std::vector<uint64_t> after = world.counts();
        bool same = true;
        for (size_t i = 0; i < before.size(); ++i) same = same && before[i] == after[i];
        check(same, "sorting makes and loses nothing");
        char line[200];
        std::snprintf(line, sizeof line, "mean heights bottom to top: lava %.1f, sand %.1f, water %.1f, oil %.1f",
                      sum[0] / n[0], sum[1] / n[1], sum[2] / n[2], sum[3] / n[3]);
        check(sum[0] / n[0] < sum[1] / n[1] && sum[1] / n[1] < sum[2] / n[2] && sum[2] / n[2] < sum[3] / n[3], line);
        std::snprintf(line, sizeof line, "%llu of %llu cells have something heavier right above them",
                      (unsigned long long)inverted, (unsigned long long)movable);
        check(inverted * 200 <= movable, line);
    }

    // Steam and fire rise, and are gone by the end of their lives.
    void checkGases() {
        for (const uint8_t gas : {mat::Steam, mat::Fire}) {
            Automaton world = makeWorld(ivec3(2, 4, 2));
            for (int z = 0; z < 32; ++z)
                for (int y = 1; y <= 4; ++y)
                    for (int x = 0; x < 32; ++x) world.set(ivec3(x, y, z), gas);
            auto meanY = [&] {
                double s = 0;
                uint64_t n = 0;
                forEachCell(world, [&](ivec3 p, uint8_t m) {
                    if (m == gas) s += p.y, ++n;
                });
                return n ? s / double(n) : 0.0;
            };
            const double start = meanY();
            run(world, 20);
            const double later = meanY();
            const std::string name = world.materials()[gas].name;
            char line[160];
            std::snprintf(line, sizeof line, "%s rises (mean height %.1f, a third of a second later %.1f)",
                          name.c_str(), start, later);
            check(later > start + 2.0, line);
            const int life = world.materials()[gas].lifeMax + world.materials()[gas].lifeTicks * 2;
            run(world, life);
            check(world.counts()[gas] == 0, name + " is gone after its life (" + std::to_string(life) + " ticks)");
        }
    }

    // A ball of water dropped from high spreads wider on landing than the same ball set down: D4's splash.
    void checkSplash() {
        double spread[2];
        for (int dropped = 0; dropped < 2; ++dropped) {
            Automaton world = makeWorld(ivec3(4, 4, 4));
            const ivec3 centre(32, dropped ? 50 : 7, 32);
            for (int z = -5; z <= 5; ++z)
                for (int y = -5; y <= 5; ++y)
                    for (int x = -5; x <= 5; ++x)
                        if (x * x + y * y + z * z <= 25) world.set(centre + ivec3(x, y, z), mat::Water);
            // Until it touches the floor, then 20 ticks more.
            int touched = -1;
            for (int t = 0; t < 400; ++t) {
                run(world, 1);
                if (touched < 0) {
                    bool down = false;
                    for (int z = 0; z < 64 && !down; ++z)
                        for (int x = 0; x < 64 && !down; ++x) down = world.cell(ivec3(x, 1, z)).material == mat::Water;
                    if (down) touched = t;
                }
                if (touched >= 0 && t >= touched + 20) break;
            }
            // How far it reaches: the 95th percentile of the water's distance from the axis.
            std::vector<double> r;
            forEachCell(world, [&](ivec3 p, uint8_t m) {
                if (m == mat::Water) r.push_back(std::hypot(double(p.x - 32), double(p.z - 32)));
            });
            std::sort(r.begin(), r.end());
            spread[dropped] = r[r.size() * 95 / 100];
        }
        char line[160];
        std::snprintf(line, sizeof line,
                      "a ball of water dropped 2 m splashes wider than one set down (%.1f cells across vs %.1f, "
                      "a third of a second after touching)",
                      2 * spread[1], 2 * spread[0]);
        check(spread[1] > spread[0] * 1.25, line);
    }

    // The same start gives the same world (D3), and sleeping blocks change nothing (D5): a block asleep is one
    // that would not have changed had it run.
    // A program's record (D17), as the window's: its own palette slots -- each material somewhere else, its shades
    // and white water slots of their own -- in tables the program writes from takeChanged after each tick.
    struct ProgramRecord {
        std::vector<projv::utils::TileTable> blocks;
        std::array<uint8_t, 256> slotOf{}, rushOf{}, materialOfSlot{};
        std::array<uint8_t, 256 * falling_sand::kMaxShades> shadeOf{};
        explicit ProgramRecord(Automaton& world) : blocks(size_t(world.blocks().x * world.blocks().y * world.blocks().z)) {
            for (int m = 1; m < int(world.materials().size()); ++m) {
                slotOf[size_t(m)] = uint8_t(40 + m);
                materialOfSlot[size_t(40 + m)] = uint8_t(m);
                for (int k = 0; k < falling_sand::kMaxShades; ++k) {
                    shadeOf[size_t(m * falling_sand::kMaxShades + k)] = uint8_t(100 + m * 8 + k);
                    materialOfSlot[size_t(100 + m * 8 + k)] = uint8_t(m);
                }
            }
            rushOf[mat::Water] = 7;
            materialOfSlot[7] = mat::Water;
            world.setRecord([this](ivec3 b, projv::utils::TileBlockCells& cells) {
                                projv::utils::readTileBlock(blocks[at(b)], ivec3(0), cells);
                            }, materialOfSlot);
            this->world = &world;
        }
        Automaton* world = nullptr;
        size_t at(ivec3 b) const { return size_t(b.x + world->blocks().x * (b.y + world->blocks().y * b.z)); }
        void writeBack() {
            projv::utils::TileBlockCells cells;
            for (uint32_t b : world->takeChanged(size_t(-1))) {
                world->blockMaterials(b, slotOf.data(), rushOf.data(), shadeOf.data(), cells.data());
                projv::utils::TileTableBuilder builder(falling_sand::kBlock);
                builder.add(ivec3(0), cells);
                blocks[b] = builder.finish();
            }
        }
    };

    void checkDeterminism() {
        uint64_t hashes[4];
        falling_sand::Workers workers(32);
        for (int i = 0; i < 4; ++i) {
            Automaton world = makeWorld(ivec3(2, 2, 2));
            world.setSleep(i != 2);
            if (i == 3) world.setWorkers(&workers);
            for (int z = 4; z < 28; ++z)
                for (int y = 10; y < 24; ++y)
                    for (int x = 4; x < 28; ++x) {
                        const uint32_t h = uint32_t(x * 2654435761u ^ y * 40503u ^ z * 2246822519u) % 7;
                        const uint8_t m[7] = {mat::Air, mat::Water, mat::Oil, mat::Lava, mat::Steam, mat::Fire,
                                              falling_sand::sandAt(ivec3(x, y, z))};
                        world.set(ivec3(x, y, z), m[h], ivec3(int(h) * 40 - 120, 0, 60 - int(h) * 20));
                    }
            run(world, 600);
            hashes[i] = world.hash();
        }
        char line[120];
        std::snprintf(line, sizeof line, "two runs of a mixed scene end the same (%016llx)", (unsigned long long)hashes[0]);
        check(hashes[0] == hashes[1], line);
        check(hashes[0] == hashes[2], "sleeping blocks change nothing: the same end with every block run each tick");
        check(hashes[0] == hashes[3], "the same end on 32 threads as on one (D7)");

        // D17: a pool and a dune settle and are put away, a ball of sand dropped in wakes them -- read back from the
        // record -- and they settle again: the same end with the automaton's own record, the program's (its own
        // palette slots, written back each tick as the window does) and with sleep off.
        uint64_t ends[3];
        size_t asleep[3] = {}, workingAfter[3] = {};
        uint64_t worldTicks[3] = {};
        for (int i = 0; i < 3; ++i) {
            Automaton world = makeWorld(ivec3(3, 2, 3));
            world.setSleep(i != 2);
            std::unique_ptr<ProgramRecord> record = i == 1 ? std::make_unique<ProgramRecord>(world) : nullptr;
            auto step = [&](int limit) {   // until every block is asleep (the same tick in every mode)
                for (int t = 0; t < limit && (t < 10 || world.awakeBlocks() > 0); ++t) {
                    if (record) record->writeBack();
                    run(world, 1);
                }
                if (record) record->writeBack();
            };
            for (int z = 4; z < 44; ++z)
                for (int x = 4; x < 44; ++x)
                    for (int y = 1; y < 5; ++y)
                        world.set(ivec3(x, y, z), x < 20 ? falling_sand::sandAt(ivec3(x, y + 3 * (x % 5), z)) : mat::Water);
            step(12000);
            asleep[i] = world.workingBlocks();
            for (int z = 28; z < 34; ++z)
                for (int y = 20; y < 26; ++y)
                    for (int x = 28; x < 34; ++x) world.set(ivec3(x, y, z), falling_sand::sandAt(ivec3(x, y, z)));
            step(12000);
            workingAfter[i] = world.workingBlocks();
            worldTicks[i] = world.tickCount();
            ends[i] = world.hash();
        }
        check(ends[0] == ends[1] && ends[0] == ends[2] && asleep[0] == 0 && asleep[1] == 0,
              "a settled pool woken from the record ends the same with the automaton's record, the program's and sleep off (" +
                  std::to_string(worldTicks[1]) + " ticks, " + std::to_string(asleep[1]) + " working blocks once settled, " + std::to_string(workingAfter[1]) + " after)");
    }

    // Reactions (D14), with the demo's table: oil touching fire burns away; lava poured into water leaves stone and
    // makes steam; steam that runs out now and then condenses to water (rain); and the same end on any thread count
    // and with sleep off, reactions and all.
    void checkReactions() {
        {
            Automaton world = makeWorld(ivec3(2, 2, 2));
            world.setReactions(falling_sand::demoReactions());
            for (int z = 8; z < 24; ++z)
                for (int x = 8; x < 24; ++x)
                    for (int y = 1; y <= 2; ++y) world.set(ivec3(x, y, z), mat::Oil);
            run(world, 120);
            const uint64_t before = world.counts()[mat::Oil];
            for (int z = 14; z < 18; ++z)   // a match on the oil's surface: fire in the air just over it
                for (int x = 14; x < 18; ++x)
                    for (int y = 1; y < 8; ++y)
                        if (world.cell(ivec3(x, y, z)).material == mat::Air) {
                            if (world.cell(ivec3(x, y - 1, z)).material == mat::Oil) world.set(ivec3(x, y, z), mat::Fire);
                            break;
                        }
            run(world, 2400);   // 40 s: fires burn slowly (the user)
            const uint64_t after = world.counts()[mat::Oil];
            check(before > 400 && after * 5 < before, "oil touched by fire burns away (" + std::to_string(before) + " oil cells, " +
                                                          std::to_string(after) + " left)");
        }
        {
            Automaton world = makeWorld(ivec3(2, 2, 2));
            world.setReactions(falling_sand::demoReactions());
            for (int z = 0; z < 32; ++z)
                for (int x = 0; x < 32; ++x)
                    for (int y = 1; y <= 6; ++y) world.set(ivec3(x, y, z), mat::Water);
            const uint64_t stoneBefore = world.counts()[mat::Stone];
            uint64_t steamMost = 0;
            for (int t = 0; t < 600; ++t) {
                if (t < 90)
                    for (int dz = -1; dz <= 1; ++dz)
                        for (int dx = -1; dx <= 1; ++dx) world.set(ivec3(16 + dx, 20, 16 + dz), mat::Lava, ivec3(0, -256, 0));
                run(world, 1);
                steamMost = std::max<uint64_t>(steamMost, world.counts()[mat::Steam]);
            }
            const uint64_t stone = world.counts()[mat::Stone] - stoneBefore;
            check(stone > 20 && steamMost > 20, "lava poured into water leaves stone and makes steam (" + std::to_string(stone) +
                                                    " stone made, " + std::to_string(steamMost) + " steam at most)");
        }
        {
            Automaton world = makeWorld(ivec3(2, 2, 2));
            world.setReactions(falling_sand::demoReactions());
            for (int z = 10; z < 22; ++z)
                for (int y = 16; y < 22; ++y)
                    for (int x = 10; x < 22; ++x) world.set(ivec3(x, y, z), mat::Steam);
            run(world, 2400);   // steam lives 240-480 ticks
            const uint64_t water = world.counts()[mat::Water], steam = world.counts()[mat::Steam];
            check(steam == 0 && water > 100 && water < 864 / 2,
                  "steam running out condenses to water now and then: rain (" + std::to_string(water) + " of 864 cells)");
        }
        {   // a wooden block lit at one corner burns through, where it stands, to ash
            Automaton world = makeWorld(ivec3(2, 2, 2));
            world.setReactions(falling_sand::demoReactions());
            for (int z = 8; z < 20; ++z)
                for (int y = 1; y < 7; ++y)
                    for (int x = 8; x < 20; ++x) world.set(ivec3(x, y, z), mat::Wood);
            const uint64_t wood = world.counts()[mat::Wood];
            uint64_t burningMost = 0;
            int ticks = 0;
            for (int t = 0; t < 20000 && (world.counts()[mat::Wood] > 0 || world.counts()[mat::Burning] > 0); ++t) {
                if (t < 120)   // fire poured on one corner for 2 s (a match alone goes out)
                    for (int z = 8; z < 12; ++z)
                        for (int x = 8; x < 12; ++x)
                            if (world.cell(ivec3(x, 7, z)).material == mat::Air) world.set(ivec3(x, 7, z), mat::Fire);
                run(world, 1);
                ticks = t + 1;
                if (t % 10 == 0) burningMost = std::max<uint64_t>(burningMost, world.counts()[mat::Burning]);
            }
            const auto counts = world.counts();
            check(counts[mat::Wood] * 10 < wood && burningMost > 40 && counts[mat::Ash] > wood / 3,
                  "wood with fire poured on a corner burns through where it stands, to ash, in " + std::to_string(ticks) + " ticks (" +
                      std::to_string(wood) + " wood, " +
                      std::to_string(counts[mat::Wood]) + " left, " + std::to_string(burningMost) + " burning at most, " +
                      std::to_string(counts[mat::Ash]) + " ash)");
        }
        {   // oxygen: a closed wooden room, filled with oxygen or air, lit in one wall -- oxygen burns it far faster
            int halfBurnt[2] = {-1, -1};
            for (int o = 0; o < 2; ++o) {
                Automaton world = makeWorld(ivec3(2, 2, 2));
                world.setReactions(falling_sand::demoReactions());
                for (int z = 6; z <= 22; ++z)
                    for (int y = 1; y <= 13; ++y)
                        for (int x = 6; x <= 22; ++x) {
                            const bool wall = x <= 7 || x >= 21 || z <= 7 || z >= 21 || y <= 2 || y >= 12;
                            const ivec3 p(x, y, z);
                            if (wall) world.set(p, mat::Wood);
                            else if (o == 1) world.set(p, mat::Oxygen);
                        }
                const uint64_t wood = world.counts()[mat::Wood];
                world.set(ivec3(7, 6, 14), mat::Burning);
                for (int t = 0; t < 12000 && halfBurnt[o] < 0; ++t) {
                    run(world, 1);
                    if (t % 20 == 19 && world.counts()[mat::Wood] * 2 < wood) halfBurnt[o] = t + 1;
                }
            }
            check(halfBurnt[1] > 0 && (halfBurnt[0] < 0 || halfBurnt[1] * 3 < halfBurnt[0]),
                  "oxygen makes fire spread: a wooden room half burnt by tick " + std::to_string(halfBurnt[1]) +
                      " filled with oxygen, " + (halfBurnt[0] < 0 ? std::string("not by 12000") : "by " + std::to_string(halfBurnt[0])) +
                      " with air");
        }
        uint64_t hashes[3];
        falling_sand::Workers workers(32);
        for (int i = 0; i < 3; ++i) {
            Automaton world = makeWorld(ivec3(2, 2, 2));
            world.setReactions(falling_sand::demoReactions());
            world.setSleep(i != 1);
            if (i == 2) world.setWorkers(&workers);
            for (int z = 4; z < 28; ++z)
                for (int y = 1; y < 24; ++y)
                    for (int x = 4; x < 28; ++x) {
                        const uint32_t h = uint32_t(x * 2654435761u ^ y * 40503u ^ z * 2246822519u) % 8;
                        const uint8_t m[8] = {mat::Air, mat::Water, mat::Oil, mat::Lava, mat::Wood, mat::Fire,
                                              falling_sand::sandAt(ivec3(x, y, z)), mat::Air};
                        world.set(ivec3(x, y, z), m[h], ivec3(int(h) * 40 - 120, 0, 60 - int(h) * 20));
                    }
            run(world, 600);
            hashes[i] = world.hash();
        }
        check(hashes[0] == hashes[1] && hashes[0] == hashes[2],
              "reacting: the same end with sleep off and on 32 threads as on one");
    }

    // The maps (D16): each builds; the cascade's route runs -- water poured on the first chute goes down the
    // switchback to the terraces, and never comes out more than went in.
    void checkMaps() {
        falling_sand::Workers workers(falling_sand::automatonThreads());
        const ivec3 blocks = ivec3(falling_sand::kSceneX, falling_sand::kSceneY, falling_sand::kSceneZ) / falling_sand::kBlock;
        for (int m = 0; m < int(falling_sand::Map::Count); ++m) {
            Automaton world(blocks, falling_sand::demoMaterials());
            falling_sand::buildMap(world, falling_sand::Map(m));
            const auto counts = world.counts();
            check(counts[mat::Stone] > 256u * 256u * 3u, std::string("the ") + falling_sand::mapName(falling_sand::Map(m)) +
                                                             " map builds (" + std::to_string(counts[mat::Stone]) + " stone)");
        }
        Automaton world(blocks, falling_sand::demoMaterials());
        falling_sand::buildMap(world, falling_sand::Map::Cascade);
        world.setWorkers(&workers);
        uint64_t poured = 0;
        int reached = -1;
        for (int t = 0; t < 3000 && reached < 0; ++t) {
            if (t < 300)
                for (int z = 62; z <= 68; ++z)
                    for (int x = 90; x <= 92; ++x)
                        if (world.cell(ivec3(x, 75, z)).material == mat::Air) {
                            world.set(ivec3(x, 75, z), mat::Water, ivec3(128, 0, 0));
                            ++poured;
                        }
            run(world, 1);
            if (t % 50 == 49) {
                uint64_t onTerraces = 0;
                for (int z = 146; z <= 168; ++z)
                    for (int x = 8; x <= 100; ++x)
                        for (int y = 5; y <= 26; ++y) onTerraces += world.cell(ivec3(x, y, z)).material == mat::Water;
                if (onTerraces >= 50) reached = t + 1;
            }
        }
        const uint64_t water = world.counts()[mat::Water];
        check(reached > 0 && water <= poured, "cascade: water poured on the first chute runs down the switchback to the terraces (" +
                                                  std::to_string(poured) + " poured, there by tick " + std::to_string(reached) + ", " +
                                                  std::to_string(water) + " water)");
    }

    // D18, pressure. A box of stone with spaces carved out of it.
    Automaton stoneWorld(ivec3 blocks) {
        Automaton world(blocks, falling_sand::demoMaterials());
        const ivec3 s = world.size();
        for (int z = 0; z < s.z; ++z)
            for (int y = 0; y < s.y; ++y)
                for (int x = 0; x < s.x; ++x) world.set(ivec3(x, y, z), mat::Stone);
        return world;
    }
    void carve(Automaton& world, ivec3 low, ivec3 high, uint8_t m = mat::Air) {
        for (int z = low.z; z <= high.z; ++z)
            for (int y = low.y; y <= high.y; ++y)
                for (int x = low.x; x <= high.x; ++x) world.set(ivec3(x, y, z), m);
    }
    // The highest water cell in a column box.
    int surface(const Automaton& world, ivec3 low, ivec3 high) {
        int top = -1;
        for (int z = low.z; z <= high.z; ++z)
            for (int y = low.y; y <= high.y; ++y)
                for (int x = low.x; x <= high.x; ++x)
                    if (world.cell(ivec3(x, y, z)).material == mat::Water) top = std::max(top, y);
        return top;
    }
    void checkPressure() {
        // A U-tube: two wells 40 cells apart, joined under the floor; water poured into one finds one level in both.
        uint64_t hashes[3];
        falling_sand::Workers workers(32);
        for (int i = 0; i < 3; ++i) {
            Automaton world = stoneWorld(ivec3(4, 3, 2));
            world.setSleep(i != 1);
            if (i == 2) world.setWorkers(&workers);
            const ivec3 leftLow(4, 3, 8), leftHigh(11, 46, 23), rightLow(52, 3, 8), rightHigh(59, 46, 23);
            carve(world, leftLow, leftHigh);
            carve(world, rightLow, rightHigh);
            carve(world, ivec3(4, 3, 8), ivec3(59, 6, 23), mat::Water);          // the channel under the floor, full
            carve(world, ivec3(4, 7, 8), ivec3(11, 40, 23), mat::Water);         // the left well, to 40
            const uint64_t water = world.counts()[mat::Water];
            int took = -1;
            for (int t = 0; t < 20000 && took < 0; t += 20) {
                run(world, 20);
                if (world.awakeBlocks() == 0) took = t + 20;
            }
            const int left = surface(world, leftLow, leftHigh), right = surface(world, rightLow, rightHigh);
            hashes[i] = world.hash();
            if (i == 0)
                check(took > 0 && std::abs(left - right) <= 1 && world.counts()[mat::Water] == water,
                      "pressure: a U-tube 40 cells wide finds one level (left " + std::to_string(left) + ", right " +
                          std::to_string(right) + ", at rest by tick " + std::to_string(took) + ", " +
                          std::to_string(world.counts()[mat::Water]) + " of " + std::to_string(water) + " water)");
        }
        check(hashes[0] == hashes[1] && hashes[0] == hashes[2], "pressure: the same end with sleep off and on 32 threads");
        {   // A reservoir with a pipe out of its foot, turned up below its level into a closed basin: a jet, until the two are level.
            Automaton world = stoneWorld(ivec3(4, 4, 2));
            carve(world, ivec3(4, 1, 8), ivec3(19, 62, 23));                     // the reservoir, open above
            carve(world, ivec3(4, 1, 8), ivec3(19, 40, 23), mat::Water);
            carve(world, ivec3(20, 2, 14), ivec3(40, 3, 16), mat::Water);        // the pipe, full
            carve(world, ivec3(39, 4, 14), ivec3(40, 14, 16), mat::Water);       // its riser, to 14
            carve(world, ivec3(26, 15, 4), ivec3(60, 62, 28));                   // open air over the outlet
            carve(world, ivec3(39, 15, 14), ivec3(40, 15, 16));
            const uint64_t water = world.counts()[mat::Water];
            int highest = 0;
            for (int t = 0; t < 3000; ++t) {
                run(world, 1);
                for (int y = 16; y < 62; ++y)
                    if (world.cell(ivec3(40, y, 15)).material == mat::Water || world.cell(ivec3(39, y, 15)).material == mat::Water)
                        highest = std::max(highest, y);
            }
            const int still = runUntilStill(world, 20000);
            const int level = surface(world, ivec3(4, 1, 8), ivec3(19, 62, 23));
            const int basin = surface(world, ivec3(26, 15, 4), ivec3(60, 62, 28));
            const uint64_t left = world.counts()[mat::Water];
            check(still >= 0 && highest >= 15 + 4 && std::abs(level - basin) <= 1 && left <= water && (water - left) * 50 <= water,
                  "pressure: a reservoir with its pipe turned up below its level jets " + std::to_string(highest - 15) +
                      " cells over the outlet and fills the basin round it to its own level (" + std::to_string(level) +
                      " and " + std::to_string(basin) + "; " + std::to_string(left) + " of " + std::to_string(water) +
                      " water: lone cells of the splash evaporate)");
        }
        {   // A sealed tank under a column of water: full, no way out -- nothing moves, and it sleeps.
            Automaton world = stoneWorld(ivec3(2, 4, 2));
            carve(world, ivec3(4, 2, 4), ivec3(27, 20, 27), mat::Water);
            carve(world, ivec3(14, 21, 14), ivec3(16, 50, 16), mat::Water);
            carve(world, ivec3(14, 51, 14), ivec3(16, 60, 16));
            const uint64_t water = world.counts()[mat::Water];
            const int took = runUntilStill(world, 2000);
            run(world, falling_sand::kAwakeTicks + 2);
            check(took >= 0 && took < 200 && world.counts()[mat::Water] == water && world.workingBlocks() == 0,
                  "pressure: a sealed tank under a column stays full and still (at rest " + std::to_string(took) +
                      " ticks in, " + std::to_string(world.workingBlocks()) + " working blocks)");
        }
    }

    // D21, compression: gases carry an amount, spread and push by it; burning makes pressure; exhaust sinks and smothers.
    uint64_t gasIn(const Automaton& world, ivec3 low, ivec3 high) {   // the amounts of every gas in a box
        uint64_t total = 0;
        for (int z = low.z; z <= high.z; ++z)
            for (int y = low.y; y <= high.y; ++y)
                for (int x = low.x; x <= high.x; ++x) {
                    const auto& c = world.cell(ivec3(x, y, z));
                    if (world.materials()[c.material].kind == Kind::Gas) total += c.amount;
                }
        return total;
    }
    void checkCompression() {
        {   // A tank of fuel gas at four atmospheres, a hole in its side: it empties as a jet, and no gas is made or lost.
            Automaton world = stoneWorld(ivec3(4, 2, 2));
            carve(world, ivec3(4, 4, 8), ivec3(19, 19, 23), mat::FuelGas);
            for (int z = 8; z <= 23; ++z)
                for (int y = 4; y <= 19; ++y)
                    for (int x = 4; x <= 19; ++x) world.setAmount(ivec3(x, y, z), 4 * falling_sand::kAmbient);
            carve(world, ivec3(22, 1, 1), ivec3(62, 30, 30));                   // open air beside it
            carve(world, ivec3(20, 10, 14), ivec3(21, 13, 17));                  // the hole, 4 x 4
            const uint64_t gas = world.amountOf(mat::FuelGas), inside = gasIn(world, ivec3(4, 4, 8), ivec3(19, 19, 23));
            int fastest = 0;
            for (int t = 0; t < 600; ++t) {
                run(world, 1);
                for (int x = 22; x < 30; ++x)
                    for (int y = 9; y < 15; ++y) fastest = std::max<int>(fastest, std::abs(world.cell(ivec3(x, y, 15)).velocity[0]));
            }
            const uint64_t left = gasIn(world, ivec3(4, 4, 8), ivec3(19, 19, 23));
            check(world.amountOf(mat::FuelGas) == gas && left * 3 < inside * 2 && fastest > falling_sand::kVelocityOne,
                  "compression: a tank at 4 atm let out through a hole jets (" + std::to_string(fastest * 100 / falling_sand::kVelocityOne) +
                      "/100 of a cell a tick) and empties (" + std::to_string(left * 100 / inside) + "% left in 10 s); gas kept: " +
                      std::to_string(world.amountOf(mat::FuelGas)) + " of " + std::to_string(gas));
        }
        {   // A sealed chamber of fuel gas, lit: it holds the pressure its burning made, until a hole lets it out.
            Automaton world = stoneWorld(ivec3(4, 2, 2));
            world.setReactions(falling_sand::demoReactions());
            const ivec3 low(4, 4, 8), high(19, 19, 23);
            carve(world, low, high, mat::FuelGas);
            carve(world, ivec3(22, 1, 1), ivec3(62, 30, 30));
            const uint64_t before = gasIn(world, low, high);
            world.set(ivec3(12, 4, 15), mat::Fire);
            run(world, 120);
            const uint64_t burnt = gasIn(world, low, high);
            carve(world, ivec3(20, 10, 14), ivec3(21, 13, 17));
            run(world, 600);
            const uint64_t opened = gasIn(world, low, high);
            check(burnt > 3 * before && opened * 2 < burnt,
                  "compression: fuel gas burnt in a sealed chamber holds its pressure (" + std::to_string(burnt * 10 / std::max<uint64_t>(before, 1)) +
                      "/10 of its gas before) until opened (" + std::to_string(opened * 100 / std::max<uint64_t>(burnt, 1)) + "% left 10 s later)");
        }
        {   // Exhaust poured over a pit pools in it and puts out the fire burning at its bottom; the same fire under air burns on.
            int burning[2];
            for (int e = 0; e < 2; ++e) {
                Automaton world = stoneWorld(ivec3(3, 3, 3));
                world.setReactions(falling_sand::demoReactions());
                carve(world, ivec3(12, 4, 12), ivec3(35, 47, 35));                   // the pit, open above
                carve(world, ivec3(0, 30, 0), ivec3(47, 47, 47));
                carve(world, ivec3(18, 4, 18), ivec3(29, 7, 29), mat::Wood);
                for (int z = 18; z <= 29; ++z)
                    for (int x = 18; x <= 29; ++x) {
                        world.set(ivec3(x, 7, z), mat::Burning);
                        world.setHeat(ivec3(x, 7, z), 120);
                    }
                for (int t = 0; t < 600; ++t) {
                    if (e == 1 && t < 300)   // exhaust poured in over the pit
                        for (int z = 14; z <= 33; z += 2)
                            for (int x = 14; x <= 33; x += 2)
                                if (world.cell(ivec3(x, 40, z)).material == mat::Air) world.set(ivec3(x, 40, z), mat::Exhaust);
                    run(world, 1);
                }
                burning[e] = int(world.counts()[mat::Burning]);
            }
            check(burning[0] > 20 && burning[1] == 0, "compression: exhaust pools in a pit and puts out the fire in it (" +
                                                          std::to_string(burning[1]) + " cells burning after 10 s; " +
                                                          std::to_string(burning[0]) + " under air)");
        }
        {   // A chamber of gas at eight atmospheres under a column of water: the water is pushed up the pipe.
            Automaton world = stoneWorld(ivec3(2, 4, 2));
            carve(world, ivec3(8, 2, 8), ivec3(23, 9, 23), mat::Oxygen);
            for (int z = 8; z <= 23; ++z)
                for (int y = 2; y <= 9; ++y)
                    for (int x = 8; x <= 23; ++x) world.setAmount(ivec3(x, y, z), 8 * falling_sand::kAmbient);
            carve(world, ivec3(14, 10, 14), ivec3(17, 30, 17), mat::Water);
            carve(world, ivec3(14, 31, 14), ivec3(17, 62, 17));
            carve(world, ivec3(4, 50, 4), ivec3(27, 62, 27));
            int highest = 0;
            for (int t = 0; t < 300; ++t) {
                run(world, 1);
                highest = std::max(highest, surface(world, ivec3(4, 31, 4), ivec3(27, 62, 27)));
            }
            check(highest >= 36, "compression: gas at 8 atm under a column of water pushes it up the pipe (to " +
                                     std::to_string(highest) + ", from 30)");
        }
        uint64_t hashes[3];   // a mixed scene of gases, fuel and fire: the same end on any thread count and with sleep off
        falling_sand::Workers workers(32);
        for (int i = 0; i < 3; ++i) {
            Automaton world = makeWorld(ivec3(2, 2, 2));
            world.setReactions(falling_sand::demoReactions());
            world.setSleep(i != 1);
            if (i == 2) world.setWorkers(&workers);
            for (int z = 4; z < 28; ++z)
                for (int y = 1; y < 20; ++y)
                    for (int x = 4; x < 28; ++x) {
                        const uint32_t h = uint32_t(x * 2654435761u ^ y * 40503u ^ z * 2246822519u) % 6;
                        const uint8_t m[6] = {mat::Air, mat::FuelGas, mat::Oxygen, mat::Steam, mat::Water, mat::Air};
                        world.set(ivec3(x, y, z), m[h]);
                        if (m[h] == mat::FuelGas) world.setAmount(ivec3(x, y, z), 16 + int(h * 7 % 40));
                    }
            world.set(ivec3(16, 10, 16), mat::Fire);
            run(world, 400);
            hashes[i] = world.hash();
        }
        check(hashes[0] == hashes[1] && hashes[0] == hashes[2], "compression: the same end with sleep off and on 32 threads");
    }

    // D19, blasts. Cells that are not gas or air, in the grid and in flight: what a blast must not make or lose.
    uint64_t solids(const Automaton& world) {
        const auto n = world.counts();
        uint64_t total = 0;
        for (size_t m = 1; m < n.size(); ++m)
            if (world.materials()[m].kind != Kind::Gas) total += n[m];
        return total;
    }
    void checkBlasts() {
        {   // A blast at the foot of a stone wall: a crater, the rubble thrown out of it, and no cell made or lost.
            Automaton world = makeWorld(ivec3(4, 2, 4));
            carve(world, ivec3(20, 1, 8), ivec3(43, 24, 55), mat::Stone);
            const uint64_t before = solids(world), stone = world.counts()[mat::Stone];
            world.blast(ivec3(19, 4, 32), 8, 8);
            run(world, 1);
            const int flying = int(world.particles().size());
            int t = 0;
            for (; t < 2000 && !world.particles().empty(); ++t) run(world, 1);
            runUntilStill(world, 4000);
            int outside = 0;   // rubble come to rest off the wall
            forEachCell(world, [&](ivec3 p, uint8_t m) { outside += m == mat::Rubble && (p.x < 20 || p.y > 24); });
            const auto n = world.counts();
            check(n[mat::Stone] < stone && n[mat::Rubble] > 0 && flying > 10 && outside * 3 > int(n[mat::Rubble]) && solids(world) == before,
                  "blasts: a blast at a stone wall leaves a crater (" + std::to_string(stone - n[mat::Stone]) + " stone broken, " +
                      std::to_string(flying) + " cells flung, all landed by tick " + std::to_string(t) + ", " + std::to_string(outside) +
                      " of " + std::to_string(n[mat::Rubble]) + " rubble outside the wall); no cell made or lost (" +
                      std::to_string(solids(world)) + " of " + std::to_string(before) + ")");
        }
        {   // A pile of gunpowder lit at one grain goes up as one.
            Automaton world = makeWorld(ivec3(4, 2, 4));
            world.setReactions(falling_sand::demoReactions());
            carve(world, ivec3(24, 1, 24), ivec3(39, 4, 39), mat::Gunpowder);
            const uint64_t powder = world.counts()[mat::Gunpowder];
            run(world, 30);
            int top = 10;   // the pile has slumped: a match just over its top
            while (top > 0 && world.cell(ivec3(31, top, 31)).material != mat::Gunpowder) --top;
            world.set(ivec3(31, top + 1, 31), mat::Fire);
            int first = -1, gone = -1;
            for (int t = 0; t < 600 && gone < 0; ++t) {
                run(world, 1);
                const uint64_t left = world.counts()[mat::Gunpowder];
                if (first < 0 && left < powder) first = t;
                if (left == 0) gone = t;
            }
            check(first >= 0 && gone >= 0 && gone - first <= 3, "blasts: a pile of " + std::to_string(powder) + " gunpowder lit at one grain goes up as one (" +
                                                                    std::to_string(gone - first) + " ticks from the first grain to the last)");
        }
        uint64_t hashes[3];
        falling_sand::Workers workers(32);
        for (int i = 0; i < 3; ++i) {
            Automaton world = makeWorld(ivec3(4, 2, 4));
            world.setReactions(falling_sand::demoReactions());
            world.setSleep(i != 1);
            if (i == 2) world.setWorkers(&workers);
            carve(world, ivec3(20, 1, 8), ivec3(43, 20, 55), mat::Stone);
            carve(world, ivec3(8, 1, 8), ivec3(18, 6, 18), mat::Water);
            carve(world, ivec3(8, 1, 40), ivec3(14, 3, 46), mat::Gunpowder);
            carve(world, ivec3(44, 1, 8), ivec3(55, 10, 20), mat::Wood);
            world.blast(ivec3(19, 4, 20), 7, 8);
            world.set(ivec3(8, 4, 40), mat::Fire);
            run(world, 400);
            hashes[i] = world.hash();
        }
        check(hashes[0] == hashes[1] && hashes[0] == hashes[2], "blasts: the same end with sleep off and on 32 threads");
    }

    // D20, structure through physics: the automaton, a scene of it, physics and the structure, run a frame at a time
    // (a tick, the copy synced, a fixed step, bodies at rest baked back). `body(frame, structure)`.
    template <typename Body>
    void withPhysics(Automaton& world, Body&& body) {
        projv::Application app;
        double now = 0.0;
        app.clock = [&now] { return now; };
        projv::Scene& scene = app.world.ctx().emplace<projv::Scene>();
        falling_sand::SandScene drawn = falling_sand::buildScene(scene, world);
        world.takeChanged(size_t(-1));
        world.takeStructureChanged();
        falling_sand::Structure::install(app, world.size());
        app.runStartup();
        falling_sand::Structure structure(app, scene, drawn, world);
        double part[4] = {0, 0, 0, 0};
        double phys[3] = {0, 0, 0}, physWorst[3] = {0, 0, 0};
        int physN[3] = {0, 0, 0};
        int frames = 0;
        auto frame = [&] {
            auto t = std::chrono::steady_clock::now();
            auto lap = [&](int i) { const auto n = std::chrono::steady_clock::now(); part[i] += std::chrono::duration<double, std::milli>(n - t).count(); t = n; };
            world.tick();
            lap(0);
            structure.sync(scene);
            lap(1);
            now += 1.0 / 60.0;
            app.runFrame();
            {
                const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
                const int phase = structure.stats().falls == 0 ? 0 : structure.falling() > 0 ? 1 : 2;
                phys[phase] += ms, physN[phase]++, physWorst[phase] = std::max(physWorst[phase], ms);
            }
            lap(2);
            structure.bake(scene);
            falling_sand::writeBack(scene, drawn, world, size_t(-1));
            lap(3);
            ++frames;
        };
        body(frame, structure);
        if (std::getenv("SAND_STRUCTURE_TIMES"))
            std::printf("SANDTEST: %d frames: tick %.2f, sync %.2f, physics %.2f, bake and write-back %.2f ms a frame\n", frames,
                        part[0] / frames, part[1] / frames, part[2] / frames, part[3] / frames);
        if (std::getenv("SAND_STRUCTURE_TIMES"))
            for (int i = 0; i < 3; ++i)
                std::printf("SANDTEST:   physics %s: %d frames, %.2f ms mean, %.1f worst\n", i == 0 ? "before a fall" : i == 1 ? "with a body" : "after, none",
                            physN[i], physN[i] ? phys[i] / physN[i] : 0.0, physWorst[i]);
    }

    void checkStructure() {
        {   // A stone bridge on two piers, cut beside each and in the middle: it falls in two, lands, and is baked back.
            Automaton world = makeWorld(ivec3(8, 8, 8));
            carve(world, ivec3(0, 1, 0), ivec3(127, 3, 127), mat::Stone);                 // the floor
            carve(world, ivec3(20, 4, 56), ivec3(27, 39, 71), mat::Stone);               // the piers
            carve(world, ivec3(100, 4, 56), ivec3(107, 39, 71), mat::Stone);
            carve(world, ivec3(20, 40, 56), ivec3(107, 43, 71), mat::Stone);             // the span
            withPhysics(world, [&](auto& frame, falling_sand::Structure& st) {
                for (int t = 0; t < 10; ++t) frame();
                carve(world, ivec3(28, 40, 56), ivec3(29, 43, 71));
                carve(world, ivec3(98, 40, 56), ivec3(99, 43, 71));
                carve(world, ivec3(63, 40, 56), ivec3(64, 43, 71));
                const uint64_t stone = world.counts()[mat::Stone];
                int t = 0, most = 0;
                for (; t < 1200 && (t < 30 || st.falling() > 0); ++t) {
                    frame();
                    most = std::max(most, int(st.falling()));
                }
                int low = 0;   // the span's stone come down between the piers
                forEachCell(world, [&](ivec3 p, uint8_t m) { low += m == mat::Stone && p.x > 30 && p.x < 97 && p.y >= 4 && p.y < 20; });
                const auto& n = st.stats();
                check(n.falls == 2 && most == 2 && st.falling() == 0 && world.counts()[mat::Stone] == stone && low > 0,
                      "structure: a stone bridge cut in the middle and at its piers falls in two (" + std::to_string(n.falls) +
                          " bodies, " + std::to_string(n.fallen) + " cells), lands and is baked back by frame " + std::to_string(t) +
                          " (" + std::to_string(low) + " stone below the span); no cell lost (" + std::to_string(world.counts()[mat::Stone]) +
                          " of " + std::to_string(stone) + " stone, " + std::to_string(n.lost) + " lost)");
            });
        }
        // A leaning tree whose neck burns through falls onto the next tree, is baked back against it, and its burning
        // crown lights it. The same end on 1 thread and 32.
        uint64_t hashes[2];
        falling_sand::Workers workers(32);
        for (int run = 0; run < 2; ++run) {
            Automaton world = makeWorld(ivec3(8, 8, 8));
            world.setReactions(falling_sand::demoReactions());
            if (run == 1) world.setWorkers(&workers);
            carve(world, ivec3(0, 1, 0), ivec3(127, 3, 127), mat::Stone);
            // Tree A: a neck, a trunk leaning toward +x, a crown out over its lean, a burning patch on its far side.
            carve(world, ivec3(31, 4, 63), ivec3(31, 5, 63), mat::Burning);
            for (int y = 6; y <= 70; ++y) carve(world, ivec3(30 + (y - 6) / 4, y, 62), ivec3(32 + (y - 6) / 4, y, 64), mat::Wood);
            carve(world, ivec3(40, 66, 56), ivec3(58, 76, 70), mat::Wood);
            carve(world, ivec3(56, 74, 61), ivec3(58, 76, 65), mat::Burning);
            // Tree B, upright, 14 cells past A's crown.
            carve(world, ivec3(80, 4, 62), ivec3(82, 76, 64), mat::Wood);
            carve(world, ivec3(72, 66, 56), ivec3(90, 78, 70), mat::Wood);
            auto burningInB = [&] {
                int n = 0;
                forEachCell(world, [&](ivec3 p, uint8_t m) { n += m == mat::Burning && p.x >= 70; });
                return n;
            };
            withPhysics(world, [&](auto& frame, falling_sand::Structure& st) {
                int fell = -1, baked = -1, lit = -1, beforeFall = -1;
                for (int t = 0; t < 60 * 60 && lit < 0; ++t) {
                    frame();
                    if (fell < 0 && st.stats().falls > 0) fell = t, beforeFall = burningInB();
                    if (fell >= 0 && baked < 0 && st.stats().baked > 0) baked = t;
                    if (baked >= 0 && t % 30 == 0 && burningInB() > 0) lit = t;
                }
                // How far A reaches now: its crown stood to x 58, B's begins at 72.
                int reach = 0;
                forEachCell(world, [&](ivec3 p, uint8_t m) {
                    const bool inB = (p.x >= 80 && p.x <= 82 && p.z >= 62 && p.z <= 64 && p.y <= 76) ||
                                     (p.x >= 72 && p.x <= 90 && p.y >= 66 && p.y <= 78 && p.z >= 56 && p.z <= 70);
                    if (world.materials()[m].kind == Kind::Static && p.y >= 4 && !inB) reach = std::max(reach, p.x);
                });
                if (run == 0)
                    check(fell >= 0 && baked >= 0 && lit >= 0 && beforeFall == 0 && reach >= 68,
                          "structure: a leaning tree whose neck burns through falls (" + std::to_string(fell / 60) + " s) against the next (to x " +
                              std::to_string(reach) + ", from 58), is baked back (" +
                              std::to_string(baked / 60) + " s, " + std::to_string(st.stats().bakedCells) + " cells, " +
                              std::to_string(st.stats().lost) + " lost) and lights the tree it lands on (" + std::to_string(lit / 60) +
                              " s; " + std::to_string(beforeFall) + " burning in it before the fall)");
                hashes[run] = world.hash();
            });
        }
        check(hashes[0] == hashes[1], "structure: the same end on 1 thread and 32");
        {   // The grove: the middle tree's foot lit; it burns through and falls, and the fire goes on in the trees it hits.
            falling_sand::Workers grove(falling_sand::automatonThreads());
            Automaton world(ivec3(falling_sand::kSceneX, falling_sand::kSceneY, falling_sand::kSceneZ) / falling_sand::kBlock,
                            falling_sand::demoMaterials());
            world.setReactions(falling_sand::demoReactions());
            world.setWorkers(&grove);
            falling_sand::buildMap(world, falling_sand::Map::Grove);
            const int foot = falling_sand::kFloor;
            carve(world, ivec3(127, foot, 127), ivec3(129, foot + 1, 129), mat::Burning);
            withPhysics(world, [&](auto& frame, falling_sand::Structure& st) {
                auto burningElsewhere = [&] {   // burning wood beyond the middle tree's own cell of the grove
                    int n = 0;
                    forEachCell(world, [&](ivec3 p, uint8_t m) {
                        n += m == mat::Burning && (std::abs(p.x - 128) > 15 || std::abs(p.z - 128) > 15);
                    });
                    return n;
                };
                const int most = std::getenv("SAND_GROVE_SECONDS") ? std::atoi(std::getenv("SAND_GROVE_SECONDS")) * 60 : 60 * 60;
                int t = 0, before = -1;
                for (; t < most && st.stats().baked == 0; ++t) {
                    frame();
                    if (before < 0 && st.stats().falls > 0) before = burningElsewhere();
                }
                for (int i = 0; i < 60 * 10; ++i) frame();
                const int after = burningElsewhere();
                const auto& n = st.stats();
                check(n.falls >= 1 && n.baked >= 1 && after > before,
                      "structure: in the grove, a tree lit at its foot falls into its neighbours, and the fire spreads on (fell and baked back by " +
                          std::to_string(t / 60) + " s; cells burning past its own: " + std::to_string(before) + " at the fall, " +
                          std::to_string(after) + " 10 s after the bake; sync " + std::to_string(int(n.syncMs)) + " ms, bakes " +
                          std::to_string(int(n.bakeMs)) + " ms in all)");
            });
        }
    }

    // Fire's heat: a wooden slab lit at one cell -- cool at first, it barely spreads (time to put it out), then heats
    // and grows; lit hot it spreads far faster; water poured on early puts it out; fuel gas goes up in flame.
    Automaton woodSlab() {
        Automaton world = makeWorld(ivec3(3, 1, 3));
        world.setReactions(falling_sand::demoReactions());
        for (int z = 4; z < 44; ++z)
            for (int y = 1; y <= 4; ++y)
                for (int x = 4; x < 44; ++x) world.set(ivec3(x, y, z), mat::Wood);
        return world;
    }
    // A fire: a 3 x 3 patch of the slab's top burning, at `heat`.
    void light(Automaton& world, int heat = 40) {
        for (int z = 23; z <= 25; ++z)
            for (int x = 23; x <= 25; ++x) {
                world.set(ivec3(x, 4, z), mat::Burning);
                world.setHeat(ivec3(x, 4, z), heat);
            }
    }
    void checkFireHeat() {
        {   // a spark: one burning cell, cool, goes out by itself
            Automaton world = woodSlab();
            const uint64_t wood = world.counts()[mat::Wood];
            world.set(ivec3(24, 4, 24), mat::Burning);
            run(world, 1200);
            const uint64_t burning = world.counts()[mat::Burning], lost = wood - world.counts()[mat::Wood];
            check(burning == 0 && lost <= 4, "a spark on wood goes out by itself (" + std::to_string(lost) + " wood lost)");
        }
        {
            Automaton world = woodSlab();
            light(world);
            uint64_t at10s = 0, most = 0;
            int grown = -1;
            for (int t = 1; t <= 6000; ++t) {
                run(world, 1);
                if (t % 20 != 0) continue;
                const uint64_t burning = world.counts()[mat::Burning];
                if (t == 600) at10s = burning;
                most = std::max(most, burning);
                if (grown < 0 && burning >= 300) grown = t;
            }
            check(at10s <= 30 && grown > 600, "a fire starts slow and grows: " + std::to_string(at10s) +
                                                   " wood burning after 10 s, 300 by tick " + std::to_string(grown) +
                                                   ", " + std::to_string(most) + " at most");
        }
        uint64_t lost[2];
        for (int hot = 0; hot < 2; ++hot) {
            Automaton world = woodSlab();
            const uint64_t wood = world.counts()[mat::Wood];
            light(world, hot ? 250 : 40);
            run(world, 600);
            lost[hot] = wood - world.counts()[mat::Wood];
        }
        check(lost[1] >= 4 * std::max<uint64_t>(lost[0], 1), "a hot fire spreads faster than a cool one: " + std::to_string(lost[1]) +
                                                                  " wood caught in 10 s, against " + std::to_string(lost[0]));
        {
            Automaton world = woodSlab();
            const uint64_t wood = world.counts()[mat::Wood];
            light(world);
            run(world, 300);
            for (int z = 4; z < 44; ++z)
                for (int x = 4; x < 44; ++x)
                    for (int y = 5; y <= 6; ++y)
                        if (world.cell(ivec3(x, y, z)).material == mat::Air) world.set(ivec3(x, y, z), mat::Water);
            for (int t = 0; t < 2400; t += 200) {
                run(world, 200);
            }
            const uint64_t left = world.counts()[mat::Wood], burning = world.counts()[mat::Burning];
            check(burning == 0 && left * 100 >= wood * 98, "water poured on a young fire puts it out (" + std::to_string(wood - left) +
                                                               " of " + std::to_string(wood) + " wood lost)");
        }
        {
            Automaton world = makeWorld(ivec3(2, 2, 2));
            world.setReactions(falling_sand::demoReactions());
            for (int z = 6; z <= 22; ++z)
                for (int y = 1; y <= 13; ++y)
                    for (int x = 6; x <= 22; ++x) {
                        const bool shell = x == 6 || x == 22 || z == 6 || z == 22 || y == 1 || y == 13;
                        world.set(ivec3(x, y, z), shell ? mat::Stone : mat::FuelGas);
                    }
            const uint64_t gas = world.counts()[mat::FuelGas];
            world.set(ivec3(14, 2, 14), mat::Fire);
            run(world, 240);
            const uint64_t left = world.counts()[mat::FuelGas];
            check(left * 20 < gas, "fuel gas goes up in flame: " + std::to_string(gas - left) + " of " + std::to_string(gas) +
                                       " burnt in 4 s");
        }
    }

    // Debugging aid: the settled-pool scenario with sleep on and off in lockstep; the first tick they differ and where.
    void checkDiverge() {
        Automaton a = makeWorld(ivec3(3, 2, 3)), b = makeWorld(ivec3(3, 2, 3));
        b.setSleep(false);
        if (const char* v = std::getenv("SAND_PRESSURE")) a.pressureOn(std::atoi(v) != 0), b.pressureOn(std::atoi(v) != 0);
        for (Automaton* w : {&a, &b})
            for (int z = 4; z < 44; ++z)
                for (int x = 4; x < 44; ++x)
                    for (int y = 1; y < 5; ++y)
                        w->set(ivec3(x, y, z), x < 20 ? falling_sand::sandAt(ivec3(x, y + 3 * (x % 5), z)) : mat::Water);
        for (int t = 0; t < 12000; ++t) {
            if (t == 4000)
                for (Automaton* w : {&a, &b})
                    for (int z = 28; z < 34; ++z)
                        for (int y = 20; y < 26; ++y)
                            for (int x = 28; x < 34; ++x) w->set(ivec3(x, y, z), falling_sand::sandAt(ivec3(x, y, z)));
            run(a, 1);
            run(b, 1);
            {
                const auto ma = a.awakeMask(), mb = b.awakeMask();
                int n = 0;
                for (size_t i = 0; i < ma.size(); ++i) n += ma[i] != mb[i];
                if (n) std::printf("SANDTEST: tick %d: %d blocks awake in one and not the other (%zu on, %zu off)\n", t, n,
                                   a.awakeBlocks(), b.awakeBlocks());
            }
            int diffs = 0;
            forEachCell(a, [&](ivec3 p, uint8_t m) {
                const falling_sand::Cell& ca = a.cell(p);
                const falling_sand::Cell& cb = b.cell(p);
                const bool lifeDiffers = (ca.state & 0x7f) != (cb.state & 0x7f);
                if (m != cb.material || ca.velocity[0] != cb.velocity[0] || ca.velocity[1] != cb.velocity[1] ||
                    ca.velocity[2] != cb.velocity[2] || lifeDiffers || ca.spare != cb.spare || ca.amount != cb.amount ||
                    ca.fraction[0] != cb.fraction[0] || ca.fraction[1] != cb.fraction[1] || ca.fraction[2] != cb.fraction[2]) {
                    if (diffs < 12)
                        std::printf("SANDTEST:   life %d/%d spare %d/%d amount %d/%d fraction %d,%d,%d/%d,%d,%d\n", ca.state & 0x7f,
                                    cb.state & 0x7f, ca.spare, cb.spare, ca.amount, cb.amount, ca.fraction[0], ca.fraction[1],
                                    ca.fraction[2], cb.fraction[0], cb.fraction[1], cb.fraction[2]);
                    if (diffs++ < 12)
                        std::printf("SANDTEST: tick %d: at %d,%d,%d (block %d,%d,%d) on %d v %d,%d,%d off %d v %d,%d,%d; awake on %zu\n", t,
                                    p.x, p.y, p.z, p.x >> 4, p.y >> 4, p.z >> 4, m, ca.velocity[0], ca.velocity[1], ca.velocity[2],
                                    cb.material, cb.velocity[0], cb.velocity[1], cb.velocity[2], a.awakeBlocks());
                }
            });
            if (diffs) {
                std::printf("SANDTEST: %d cells differ at tick %d\n", diffs, t);
                return;
            }
        }
        std::printf("SANDTEST: no difference in 12000 ticks\n");
    }

    // D10: ticks beside the frame -- the record held for them, what is drawn read meanwhile, their changes written back
    // between -- end as ticks in line do.
    void checkBeside() {
        const ivec3 size(falling_sand::kSceneX, falling_sand::kSceneY, falling_sand::kSceneZ);
        falling_sand::Workers workers(falling_sand::automatonThreads());
        uint64_t ends[2];
        size_t read = 0, decoded = 0;
        for (int beside = 0; beside < 2; ++beside) {
            projv::Scene scene;
            Automaton world(size / falling_sand::kBlock, falling_sand::demoMaterials());
            falling_sand::buildMap(world, falling_sand::Map::Basin);
            world.setWorkers(&workers);
            world.setReactions(falling_sand::demoReactions());
            const falling_sand::SandScene drawn = falling_sand::buildScene(scene, world);
            world.takeChanged(size_t(-1));
            falling_sand::attachRecord(scene, drawn, world);
            const std::vector<falling_sand::Spout> spouts = falling_sand::mapSpouts(falling_sand::Map::Basin, size);
            auto tick = [&] {
                for (const falling_sand::Spout& sp : spouts) falling_sand::pour(world, sp, sp.material >= 0 ? uint8_t(sp.material) : uint8_t(mat::Water), 2);
                world.tick();
                decoded += world.lastTickStats().decoded;
            };
            std::vector<uint8_t> seen;
            falling_sand::Beside thread;
            for (int t = 0; t < 400; ++t) {
                if (beside) {
                    falling_sand::holdRecord(scene, drawn);
                    thread.start(tick);
                    do {
                        falling_sand::peekDrawn(scene, drawn, ivec3(t % 200, 0, 40), ivec3(t % 200 + 40, 60, 80), seen, mat::Air);
                        for (uint8_t m : seen) read += m != mat::Air;
                    } while (thread.running());
                    thread.wait();
                    falling_sand::releaseRecord(drawn);
                } else tick();
                falling_sand::writeBack(scene, drawn, world, 256);
            }
            ends[beside] = world.hash();
        }
        check(ends[0] == ends[1] && read > 0 && decoded > 0,
              "400 ticks beside the frame end as in line (" + std::to_string(decoded) + " blocks read from the record)");
    }

    int headlessCheck() {
        if (const char* only = std::getenv("SAND_CHECK_ONLY")) {   // one group: structure, blasts, compression, pressure, determinism, beside
            const std::string o = only;
            if (o == "structure") checkStructure();
            else if (o == "blasts") checkBlasts();
            else if (o == "compression") checkCompression();
            else if (o == "pressure") checkPressure();
            else if (o == "determinism") checkDeterminism();
            else if (o == "beside") checkBeside();
            else if (o == "diverge") checkDiverge();
            std::printf("SANDTEST: %s (%d checks, %d failed)\n", g_failed ? "FAIL" : "PASS", g_checks, g_failed);
            return g_failed ? 1 : 0;
        }
        checkCone();
        checkWaterLevels();
        checkPouredPool();
        checkLayers();
        checkGases();
        checkSplash();
        checkDeterminism();
        checkBeside();
        checkReactions();
        checkFireHeat();
        checkMaps();
        checkPressure();
        checkCompression();
        checkBlasts();
        checkStructure();
        std::printf("SANDTEST: %.3f ms a tick on average over %llu ticks (worlds of 32^3 to 64^3 cells, one thread)\n",
                    g_tickMs / double(std::max<uint64_t>(g_ticks, 1)), (unsigned long long)g_ticks);
        std::printf("SANDTEST: %s (%d checks%s)\n", g_failed ? "FAIL" : "PASS", g_checks,
                    g_failed ? (", " + std::to_string(g_failed) + " failed").c_str() : "");
        return g_failed ? 1 : 0;
    }

    // --bench: the test scene without a window, on one thread and on the pool -- ms a tick and blocks awake over
    // time, and what is still moving at the end.
    // Resident memory, in MB (Linux: /proc/self/statm; elsewhere 0).
    double residentMB() {
        double mb = 0.0;
        if (FILE* f = std::fopen("/proc/self/statm", "r")) {
            unsigned long pages = 0, resident = 0;
            if (std::fscanf(f, "%lu %lu", &pages, &resident) == 2) mb = double(resident) * 4096.0 / (1024.0 * 1024.0);
            std::fclose(f);
        }
        return mb;
    }

    int bench(falling_sand::Map map, ivec3 cells) {
        std::vector<unsigned> counts = {1u, falling_sand::automatonThreads()};
        if (const char* list = std::getenv("SAND_THREADS")) {   // e.g. SAND_THREADS=1,4,8,16
            counts.clear();
            for (const char* c = list; *c;) {
                counts.push_back(unsigned(std::strtoul(c, const_cast<char**>(&c), 10)));
                if (*c == ',') ++c;
            }
        }
        const bool spout = std::getenv("SAND_SPOUT") != nullptr;   // water poured all the while, as the window's Space
        for (const unsigned threads : counts) {
            falling_sand::Workers workers(threads);
            const double before = residentMB();
            const auto built = std::chrono::steady_clock::now();
            Automaton world(cells / falling_sand::kBlock, falling_sand::demoMaterials());
            falling_sand::buildMap(world, map);
            if (threads > 1) world.setWorkers(&workers);
            const std::vector<falling_sand::Spout> spouts = falling_sand::mapSpouts(map, cells);
            std::printf("SANDBENCH: %2u threads: the %s map, %d x %d x %d cells, built in %.0f ms; %zu working blocks, "
                        "%.0f MB resident (%.0f MB more)\n",
                        threads, falling_sand::mapName(map), cells.x, cells.y, cells.z,
                        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - built).count(),
                        world.workingBlocks(), residentMB(), residentMB() - before);
            if (const char* v = std::getenv("SAND_PRESSURE")) world.pressureOn(std::atoi(v) != 0);
            const int seconds = std::getenv("SAND_SECONDS") ? std::max(1, std::atoi(std::getenv("SAND_SECONDS"))) : 30;
            const int only = std::getenv("SAND_ONLY") ? std::atoi(std::getenv("SAND_ONLY")) : -1;   // one material's spouts
            for (int second = 0; second < seconds; ++second) {
                const auto start = std::chrono::steady_clock::now();
                uint64_t moved = 0;
                size_t decoded = 0, putAway = 0, pressureCells = 0, pressureMoved = 0, pressureBig = 0;
                double pressureMs = 0.0, pressureWorst = 0.0, pressureSummarise = 0.0, pressureFlood = 0.0;
                double decodeMs = 0.0, putAwayMs = 0.0, normaliseMs = 0.0, startMs = 0.0, phasesMs = 0.0, afterMs = 0.0, wakeMs = 0.0;
                double blocksRun = 0.0, updated[5] = {};
                for (int i = 0; i < 60; ++i) {
                    if (spout)
                        for (const falling_sand::Spout& sp : spouts) {
                            if (only >= 0 && sp.material != only) continue;
                            const uint8_t m = sp.material >= 0 ? uint8_t(sp.material)
                                              : std::getenv("SAND_SPOUT_STEAM") ? mat::Steam : mat::Water;
                            falling_sand::pour(world, sp, m, m == mat::Steam ? 0 : 2);
                        }
                    world.tick();
                    moved += world.movedLastTick();
                    const auto& st = world.lastTickStats();
                    decoded += st.decoded, putAway += st.putAway;
                    decodeMs += st.decodeMs, putAwayMs += st.putAwayMs, normaliseMs += st.normaliseMs;
                    startMs += st.startMs, phasesMs += st.phasesMs, afterMs += st.afterMs, wakeMs += st.wakeMs;
                    blocksRun += double(st.blocksRun);
                    for (int k = 0; k < 5; ++k) updated[k] += double(st.updated[k]);
                    const auto& pr = world.lastPressure();
                    if (world.tickCount() % falling_sand::kPressureEvery == 1)
                        pressureMs += pr.ms, pressureWorst = std::max(pressureWorst, pr.ms), pressureCells = pr.blocks,
                        pressureMoved += pr.moved, pressureBig = pr.summarised, pressureSummarise += pr.summariseMs,
                        pressureFlood += pr.floodMs;
                }
                const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count() / 60.0;
                if (second % 5 == 0 || second == seconds - 1)
                    std::printf("SANDBENCH: %2u threads, second %2d: %6.2f ms a tick, %4zu blocks awake, %llu moves a tick\n",
                                threads, second, ms, world.awakeBlocks(), (unsigned long long)(moved / 60));
                if (second % 5 == 0 || second == seconds - 1)
                    std::printf("SANDBENCH:   %.0f MB resident; %zu working (%.1f MB); a tick: %zu decoded (%.2f ms), %zu put away (%.2f ms), normalise %.2f ms\n",
                                residentMB(), world.workingBlocks(), double(world.workingBytes()) / (1 << 20), decoded / 60, decodeMs / 60,
                                putAway / 60, putAwayMs / 60, normaliseMs / 60);
                if (second % 5 == 0 || second == seconds - 1)
                    std::printf("SANDBENCH:   a tick's parts: start %.2f ms (decode in it), phases %.2f, blasts to pressure %.2f, wake %.2f, normalise %.2f, put away %.2f\n",
                                startMs / 60, phasesMs / 60, afterMs / 60, wakeMs / 60, normaliseMs / 60, putAwayMs / 60);
                if (second % 5 == 0 || second == seconds - 1)
                    std::printf("SANDBENCH:   a tick: %.0f blocks run; cells updated: %.3f M static, %.3f M powder, %.3f M liquid, %.3f M gas\n",
                                blocksRun / 60, updated[1] / 60e6, updated[2] / 60e6, updated[3] / 60e6, updated[4] / 60e6);
                if (second % 5 == 0 || second == seconds - 1)
                    std::printf("SANDBENCH:   pressure: %.2f ms a tick (a pass at worst %.2f; summaries %.2f, flood %.2f a tick), %zu blocks in bodies, %zu moved a second, %zu summaries made in the last pass\n",
                                pressureMs / 60, pressureWorst, pressureSummarise / 60, pressureFlood / 60, pressureCells, pressureMoved, pressureBig);
            }
            if (std::getenv("SAND_AWAKE_MAP")) {   // where the awake blocks are: by height, and from above
                const std::vector<uint8_t> awake = world.awakeMask();
                const ivec3 b = cells / falling_sand::kBlock;
                std::vector<int> column(size_t(b.x * b.z), 0), level(size_t(b.y), 0);
                for (int z = 0; z < b.z; ++z)
                    for (int y = 0; y < b.y; ++y)
                        for (int x = 0; x < b.x; ++x)
                            if (awake[size_t(x) + size_t(b.x) * (size_t(y) + size_t(b.y) * size_t(z))])
                                ++column[size_t(x + b.x * z)], ++level[size_t(y)];
                std::printf("SANDBENCH: awake by block row (y):");
                for (int y = 0; y < b.y; ++y) std::printf(" %d", level[size_t(y)]);
                std::printf("\nSANDBENCH: awake blocks a column, from above (x across, z down; . none, 1-9, # more):\n");
                for (int z = 0; z < b.z; ++z) {
                    std::string row;
                    for (int x = 0; x < b.x; ++x) {
                        const int n = column[size_t(x + b.x * z)];
                        row += n == 0 ? '.' : n > 9 ? '#' : char('0' + n);
                    }
                    std::printf("SANDBENCH: %s\n", row.c_str());
                }
            }
            world.measure(true);
            world.tick();
            const auto& st = world.lastTickStats();
            for (int ph = 0; ph < 8; ++ph)
                std::printf("SANDBENCH: %2u threads, phase %d: %3zu blocks, %6.2f ms wall, blocks %6.2f ms summed, %5.2f ms the slowest\n",
                            threads, ph, st.blocks[ph], st.phaseMs[ph], st.blockSumMs[ph], st.blockMaxMs[ph]);
            std::printf("SANDBENCH: %2u threads: after %d s, %llu cells moved in a tick; the world's hash %016llx\n", threads, seconds,
                        (unsigned long long)world.movedLastTick(), (unsigned long long)world.hash());
        }
        return 0;
    }

} // namespace

int runWindow(const char* map, ivec3 cells);   // window.cpp

int main(int argc, char** argv) {
    bool headless = std::getenv("FALLING_SAND_SELFTEST") != nullptr;
    for (int i = 1; i < argc; ++i)
        if (std::strcmp(argv[i], "--headless-check") == 0) headless = true;
    if (headless) return headlessCheck();
    const char* map = std::getenv("SAND_MAP");
    const char* world = std::getenv("SAND_WORLD");
    bool benching = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--bench") == 0) benching = true;
        if (std::strcmp(argv[i], "--map") == 0 && i + 1 < argc) map = argv[++i];
        if (std::strcmp(argv[i], "--world") == 0 && i + 1 < argc) world = argv[++i];
    }
    // D23: the world's size, each axis a multiple of the sand scene's chunk (128 cells), at least the plot's.
    ivec3 cells(falling_sand::kSceneX, falling_sand::kSceneY, falling_sand::kSceneZ);
    if (world) {
        ivec3 c;
        if (std::sscanf(world, "%dx%dx%d", &c.x, &c.y, &c.z) != 3 || c.x % 128 || c.y % 128 || c.z % 128 ||
            c.x < falling_sand::kSceneX || c.y < falling_sand::kSceneY || c.z < falling_sand::kSceneZ) {
            std::fprintf(stderr, "falling sand: --world WxHxD, each a multiple of 128, at least 256x128x256 (not \"%s\")\n", world);
            return 1;
        }
        cells = c;
    }
    if (benching) {
        falling_sand::Map m = falling_sand::Map::Basin;
        if (map && !falling_sand::mapByName(map, m)) {
            std::fprintf(stderr, "falling sand: no map \"%s\"\n", map);
            return 1;
        }
        return bench(m, cells);
    }
    return runWindow(map, cells);
}
