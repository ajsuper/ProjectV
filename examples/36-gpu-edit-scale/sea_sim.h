// sea_sim.h -- the tall-cell sea: a 3D Eulerian water simulation on the GPU, a band of regular cells at the surface
// over a tall cell a column (docs/plans/tall-cell-sea.md). Example 36's; not the framework's (T12).
#pragma once

#include <filesystem>
#include <functional>
#include <vector>

#include "graphics/compute.h"

class SeaSim {
public:
    struct Settings {
        int nx = 128, nz = 128;       // columns (a 1024^3 sea chunk at 8 voxels a cell)
        int band = 20;                // regular cells a column
        float h = 0.5f;               // a cell's side, metres (8 voxels; the plan's T1, as built)
        float bandBottom = -8.0f;     // metres from the sea level
        float floorDepth = -48.0f;    // the sea floor: the tall cells' bottom
        float gravity = 9.81f;
        int vcycles = 2, smooth = 2, coarseSweeps = 40;
        // The edges (T7): a swell made at x = 0, running +x; still water pulled to at the other three. Off: walls.
        bool swell = false;
        float swellLength = 16.0f, swellAmplitude = 0.3f, zone = 8.0f, swellRamp = 6.0f;
    };

    bool create(const std::filesystem::path& shaders, const Settings& settings);
    void destroy();

    // Still water with its surface at height(x, z) (metres): the level set, velocities and pressure set from it.
    void setSurface(const std::function<float(float x, float z)>& height);
    // Which cells are solid (nx x (band + 1) x nz, x fastest, then the rows: 0 the tall cell, then the band's; nonzero
    // solid). Empty: none. A band cell that was solid and is not starts dry (sim_open.comp).
    void setSolid(const std::vector<uint8_t>& cells);
    // The sea full of the swell at its height, now (its start: no waiting for it to roll in). Queued.
    void fillWithSwell();
    // The swell's height (metres; its amplitude), from the next step.
    void setSwell(float amplitude) { s_.swellAmplitude = amplitude; }
    // A splash at the next step: the water within radius metres of centre pushed down at speed m/s.
    void splash(projv::core::vec3 centre, float radius, float speed);
    // Queues a step of dt seconds (this frame's, before the views).
    void step(float dt);
    float time() const { return time_; }
    // Queues the water's height a column (metres from the sea level; nx x nz) into heights().
    void measureHeights();
    projv::gpu::StorageBuffer heights() const { return heights_; }

    const Settings& settings() const { return s_; }
    int levels() const { return int(levels_.size()); }
    // The level set (band cells: x + nx * (row + band * z), metres, negative in the water), and velocity component axis.
    projv::gpu::StorageBuffer phi() const { return phi_[phiNow_]; }
    projv::gpu::StorageBuffer velocity(int axis) const { return vel_[velNow_][axis]; }

private:
    struct Level {
        int nx = 0, rows = 0, nz = 0;
        float h = 0.0f;
        projv::gpu::StorageBuffer P, b, r, type;
    };
    void dims(projv::graphics::ComputeJob& job, const Level& l, float dt);
    void smooth(int level, int sweeps);
    void vcycle(int level);

    Settings s_;
    float dt_ = 1.0f / 60.0f, time_ = 0.0f;
    bool solid_ = false, swellRamp_ = true;
    projv::core::vec4 splash_{0.0f}, splashSpeed_{0.0f};
    projv::gpu::StorageBuffer solidCells_, heights_, opened_;
    std::vector<uint32_t> solidWords_;
    std::vector<Level> levels_;
    projv::gpu::StorageBuffer vel_[2][3], phi_[2], volume_, none_;
    int velNow_ = 0, phiNow_ = 0, parity_ = 0;
    bool first_ = true;
    projv::graphics::ComputeJob types_, advectVel_, extrapolate_, rhs_, smooth_, residual_, restrict_, prolong_, coarsest_,
        project_, advectPhi_, redistance_, volumeJob_, correct_, waves_, heightsJob_, open_;
};

// --sim-check: W1's checks, headless (still water stays still, the volume holds, a standing wave's period). 0: passed.
int seaSimCheck(const std::filesystem::path& shaders);
