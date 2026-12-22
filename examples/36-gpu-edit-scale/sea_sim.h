// sea_sim.h -- the tall-cell sea: a 3D water simulation on the GPU, a band of regular cells at the surface over a
// tall cell a column (docs/plans/tall-cell-sea.md). The band's water is particles (APIC, section F): they carry it
// and where it is, to the voxel; the grid solves its pressure. Example 36's; not the framework's (T12).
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
        // The pressure solve: conjugate gradients' iterations, each with a V-cycle (smooth sweeps a level, coarseSweeps
        // on the coarsest) as its preconditioner.
        int vcycles = 4, smooth = 2, coarseSweeps = 40;
        // The edges (T7): a swell made at x = 0, running +x; still water pulled to at the other three. Off: walls.
        bool swell = false;
        float swellLength = 16.0f, swellAmplitude = 0.3f, zone = 8.0f, swellRamp = 6.0f;
        // The particles (F-D1): room for this many, eight a cell of water; a particle's radius (the level set's), the
        // step one climbs onto the land unstopped (metres).
        int particles = 3'000'000;
        float particleRadius = 0.14f, climb = 0.0625f;
        float spread = 0.0f;
        // A drain (a cylinder: x, z its centre and y its radius in metres from the grid's corner, w its top from the
        // sea level; radius 0 none): the particles in it removed. A source (at: centre, w its radius; velocity, w its
        // flow in m^3/s, 0 none): particles made in a disc across its velocity, as a pipe's mouth pours.
        projv::core::vec4 drain{0.0f}, sourceAt{0.0f}, sourceVelocity{0.0f};
        // Vorticity confinement's strength (0: none): the spin the 1/2 m cells smooth away given back.
        float vorticity = 0.0f;
        // Whitewater made a second by a water particle at most, from air trapped and on crests (white_make.comp: kta,
        // kwc).
        float whiteTrapped = 40.0f, whiteCrest = 40.0f;
    };

    bool create(const std::filesystem::path& shaders, const Settings& settings);
    void destroy();

    // Still water with its surface at height(x, z) (metres): the level set, velocities and pressure set from it.
    void setSurface(const std::function<float(float x, float z)>& height);
    // Which cells are solid (nx x (band + 1) x nz, x fastest, then the rows: 0 the tall cell, then the band's; nonzero
    // solid). Empty: none. A cell opened under water, or sealed in by land beside water, fills at once; one open to the
    // air holds none until the water beside it runs in (flip_fill.comp).
    void setSolid(const std::vector<uint8_t>& cells);
    // The land the particles meet, at the voxel (flip_land.sc): a voxel column's voxels in the band (side x side
    // columns, x fastest), a bit each from the band's bottom up -- ceil(band rows' voxels / 32) words a column --
    // voxelsPerMetre a metre. Overhangs and caves too, as a height a column could not. Without it, only the walls and
    // the solid cells.
    void setLand(projv::gpu::StorageBuffer bits, int side, float voxelsPerMetre);
    // The sea full of the swell at its height, now (its start: no waiting for it to roll in), for x below upToX
    // metres (the rest as it is: land, or a dry valley). Queued.
    void fillWithSwell(float upToX = 1e30f);
    // The swell's height (metres; its amplitude), from the next step.
    void setSwell(float amplitude) { s_.swellAmplitude = amplitude; }
    void setVorticity(float strength) { s_.vorticity = strength; }
    // The source's speed (m/s, along its direction), from the next step; its flow follows (its disc's area times it).
    void setSourceSpeed(float speed) {
        const float now = std::sqrt(s_.sourceVelocity.x * s_.sourceVelocity.x + s_.sourceVelocity.y * s_.sourceVelocity.y +
                                    s_.sourceVelocity.z * s_.sourceVelocity.z);
        const float scale = now > 0.0f ? speed / now : 0.0f;
        s_.sourceVelocity = projv::core::vec4(s_.sourceVelocity.x * scale, s_.sourceVelocity.y * scale, s_.sourceVelocity.z * scale,
                                              3.14159265f * s_.sourceAt.w * s_.sourceAt.w * speed);
    }
    // A splash at the next step: the water within radius metres of centre pushed down at speed m/s.
    void splash(projv::core::vec3 centre, float radius, float speed);
    // Queues a step of dt seconds (this frame's, before the views).
    void step(float dt);
    float time() const { return time_; }
    // Queues the water's height a column (metres from the sea level; nx x nz) into heights().
    void measureHeights();
    projv::gpu::StorageBuffer heights() const { return heights_; }
    // With them: the surface's flow a column (u, w in m/s, the water's just under the surface; nx x nz vec2).
    projv::gpu::StorageBuffer flow() const { return flow_; }
    // A column's floor as the simulation sees it: the top of its solid cells, metres from the sea level (a half-metre
    // step; the land drawn is the voxels').
    projv::gpu::StorageBuffer floors() const { return floors_; }
    // Queues the water drawn from the particles, in 3D (occupancy()); and in surface() a voxel column's water top
    // (side x side, setLand's) as a float's bits of its height over the band's bottom plus a metre (0: none), then a
    // column's lowest air under water (voxels over the band's bottom + 1; 0: none).
    void splatSurface();
    projv::gpu::StorageBuffer surface() const { return drawn_; }
    // The spray splatSurface draws apart from the surface: its voxels, a bit each as setLand's (the band's, a column).
    projv::gpu::StorageBuffer spray() const { return spray_; }
    // The water's voxels in the band, from splatSurface: a bit a voxel, ceil(band voxels / 32) words a voxel column
    // (flip_land.sc's layout), filled (flip_occupancy.comp).
    projv::gpu::StorageBuffer occupancy() const { return occupancy_; }
    // The foam splatSurface made this step a voxel column (uint, 64 a fast particle; flip_splat.comp).
    projv::gpu::StorageBuffer foamMade() const { return foamAdd_; }
    // The free list ([0]: how many of the particles' room are free).
    projv::gpu::StorageBuffer freeParticles() const { return free_; }
    projv::gpu::StorageBuffer particles() const { return particles_; }
    projv::gpu::StorageBuffer cellCounts() const { return cells_; }   // a band cell's particles: ivec4, .w how many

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
    void solve();
    void clear(projv::gpu::StorageBuffer b, size_t words, int value = 0);
    void flipUniforms(projv::graphics::ComputeJob& job, float dt);
    void resetParticles();
    float swellNow() const;   // the swell's amplitude now (ramped in)

    Settings s_;
    float dt_ = 1.0f / 60.0f, time_ = 0.0f;
    bool solid_ = false, swellRamp_ = true;
    projv::core::vec4 splash_{0.0f}, splashSpeed_{0.0f};
    projv::gpu::StorageBuffer solidCells_, heights_, flow_, floors_, opened_;
    std::vector<uint32_t> solidWords_;
    std::vector<Level> levels_;
    projv::gpu::StorageBuffer vel_[2][3], phi_[2], none_;
    int velNow_ = 0, phiNow_ = 0;
    projv::graphics::ComputeJob types_, advectVel_, extrapolate_, rhs_, smooth_, residual_, restrict_, prolong_, coarsest_,
        project_, redistance_, waves_, heightsJob_;
    projv::graphics::ComputeJob g2p_, cull_, p2g_, resolve_, phiJob_, seed_, splat_, clear_, fill_;
    projv::graphics::ComputeJob apply_, dot_, dotFinish_, axpy_;   // the solve's conjugate gradients
    projv::graphics::ComputeJob emit_;                            // the source's particles
    projv::graphics::ComputeJob vorticity_;                       // confinement
    projv::graphics::ComputeJob occupancyJob_;                    // the water's voxels filled
    projv::graphics::ComputeJob whiteMake_, whiteMove_, whiteDraw_;  // the whitewater (white_common.sc)
    static constexpr int WHITE_ROOM = 1 << 20;
    projv::gpu::StorageBuffer white_, whiteFree_;
    projv::gpu::StorageBuffer vort_, force_;                      // its vorticity and force a cell (vec4)
    float emitCarry_ = 0.0f;                                      // a particle's fraction left from the last step
    projv::gpu::StorageBuffer cgR_, cgZ_, cgP_, cgQ_, cgPartial_, cgScalars_;
    projv::gpu::StorageBuffer particles_, free_, acc_[3], cells_, drawn_, spray_, foamAdd_, marked_, occupancy_, ground_;
    int groundSide_ = 0;
    float voxelsPerMetre_ = 16.0f;
    bool reset_ = true;
    uint32_t seedCounter_ = 0;
};

// --sim-check: W1's checks, headless (still water stays still, the volume holds, a standing wave's period). 0: passed.
int seaSimCheck(const std::filesystem::path& shaders);
