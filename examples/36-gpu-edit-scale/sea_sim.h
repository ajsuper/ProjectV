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
    };

    bool create(const std::filesystem::path& shaders, const Settings& settings);
    void destroy();

    // Still water with its surface at height(x, z) (metres): the level set, velocities and pressure set from it.
    void setSurface(const std::function<float(float x, float z)>& height);
    // Queues a step of dt seconds (this frame's, before the views).
    void step(float dt);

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
    float dt_ = 1.0f / 60.0f;
    std::vector<Level> levels_;
    projv::gpu::StorageBuffer vel_[2][3], phi_[2], volume_, none_;
    int velNow_ = 0, phiNow_ = 0, parity_ = 0;
    bool first_ = true;
    projv::graphics::ComputeJob types_, advectVel_, extrapolate_, rhs_, smooth_, residual_, restrict_, prolong_, coarsest_,
        project_, advectPhi_, redistance_, volumeJob_, correct_;
};

// --sim-check: W1's checks, headless (still water stays still, the volume holds, a standing wave's period). 0: passed.
int seaSimCheck(const std::filesystem::path& shaders);
