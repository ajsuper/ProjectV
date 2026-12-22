// sea_sim.cpp -- the tall-cell sea (sea_sim.h; shaders/sim_*.comp).
#include "sea_sim.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <string>

#include "core/log.h"
#include "graphics/gpu/gpu.h"
#include "graphics/render_instance.h"

namespace gpu = projv::gpu;
using projv::graphics::ComputeJob;
using projv::core::ivec3;


namespace {
    gpu::StorageBuffer zeroed(size_t bytes, const char* name) {
        gpu::StorageBuffer b = gpu::createStorageBuffer(std::max<size_t>(bytes, 16), name);
        if (b.valid()) {
            const std::vector<uint8_t> zeros(std::max<size_t>(bytes, 16), 0);
            gpu::updateStorageBuffer(b, 0, zeros);
        }
        return b;
    }
}

bool SeaSim::create(const std::filesystem::path& shaders, const Settings& settings) {
    s_ = settings;
    // From the start, a second time too (main.cpp's restart: destroy, then create).
    time_ = 0.0f;
    velNow_ = phiNow_ = 0;
    solid_ = false;
    reset_ = true;
    seedCounter_ = 0;
    emitCarry_ = 0.0f;
    auto job = [&](const char* name) { return ComputeJob((shaders / (std::string(name) + ".spv")).string()); };
    types_ = job("sim_types");
    advectVel_ = job("sim_advect_vel");
    extrapolate_ = job("sim_extrapolate");
    rhs_ = job("sim_rhs");
    smooth_ = job("sim_smooth");
    residual_ = job("sim_residual");
    restrict_ = job("sim_restrict");
    prolong_ = job("sim_prolong");
    coarsest_ = job("sim_coarsest");
    project_ = job("sim_project");
    redistance_ = job("sim_redistance");
    waves_ = job("sim_waves");
    heightsJob_ = job("sim_heights");
    g2p_ = job("flip_g2p");
    cull_ = job("flip_cull");
    p2g_ = job("flip_p2g");
    resolve_ = job("flip_resolve");
    phiJob_ = job("flip_phi");
    seed_ = job("flip_seed");
    splat_ = job("flip_splat");
    clear_ = job("sim_clear");
    fill_ = job("flip_fill");
    apply_ = job("sim_apply");
    dot_ = job("sim_dot");
    dotFinish_ = job("sim_dot_finish");
    axpy_ = job("sim_axpy");
    emit_ = job("flip_emit");
    vorticity_ = job("sim_vorticity");
    occupancyJob_ = job("flip_occupancy");
    whiteMake_ = job("white_make");
    whiteMove_ = job("white_move");
    whiteDraw_ = job("white_draw");
    for (ComputeJob* j : {&types_, &advectVel_, &extrapolate_, &rhs_, &smooth_, &residual_, &restrict_, &prolong_, &coarsest_,
                          &project_, &redistance_, &waves_, &heightsJob_, &g2p_, &cull_, &p2g_, &resolve_, &phiJob_, &seed_, &splat_, &clear_, &fill_,
                          &apply_, &dot_, &dotFinish_, &axpy_, &emit_, &vorticity_, &occupancyJob_, &whiteMake_, &whiteMove_, &whiteDraw_})
        if (!j->valid()) return false;

    // The levels: halved in x, z and the band's rows (the tall cell stays a row) until one group can solve it.
    Level l{s_.nx, s_.band + 1, s_.nz, s_.h};
    int band = s_.band;
    for (;;) {
        const size_t cells = size_t(l.nx) * l.rows * l.nz;
        l.P = zeroed(cells * 4, "sea pressure");
        l.b = zeroed(cells * 4, "sea divergence");
        l.r = zeroed(cells * 4, "sea residual");
        l.type = zeroed(cells * 4, "sea cells");
        levels_.push_back(l);
        if (cells <= 1024 || l.nx % 2 || l.nz % 2 || l.nx < 4 || l.nz < 2) break;
        band = (band + 1) / 2;
        l = Level{l.nx / 2, band + 1, l.nz / 2, l.h * 2.0f};
    }
    const size_t nx = size_t(s_.nx), nz = size_t(s_.nz), rows = size_t(s_.band + 1);
    for (int i = 0; i < 2; i++) {
        vel_[i][0] = zeroed((nx + 1) * rows * nz * 4, "sea u");
        vel_[i][1] = zeroed(nx * (rows + 1) * nz * 4, "sea v");
        vel_[i][2] = zeroed(nx * rows * (nz + 1) * 4, "sea w");
        phi_[i] = zeroed(nx * size_t(s_.band) * nz * 4, "sea level set");
    }
    solidCells_ = zeroed(nx * rows * nz * 4, "sea solid cells");
    heights_ = zeroed(nx * nz * 4, "sea heights");
    flow_ = zeroed(nx * nz * 8, "sea surface flow");
    floors_ = zeroed(nx * nz * 4, "sea floors");
    none_ = zeroed(16, "sea none");
    opened_ = zeroed(nx * rows * nz * 4, "sea opened cells");
    for (gpu::StorageBuffer* b : {&cgR_, &cgZ_, &cgP_, &cgQ_}) *b = zeroed(nx * rows * nz * 4, "sea solve vector");
    cgPartial_ = zeroed((nx * rows * nz + 255) / 256 * 4, "sea solve sums");
    cgScalars_ = zeroed(16, "sea solve scalars");
    particles_ = gpu::createStorageBuffer(size_t(s_.particles) * 64, "sea particles");
    free_ = gpu::createStorageBuffer((size_t(s_.particles) + 1) * 4, "sea free particles");
    acc_[0] = gpu::createStorageBuffer((nx + 1) * rows * nz * 8, "sea particle sums u");
    acc_[1] = gpu::createStorageBuffer(nx * (rows + 1) * nz * 8, "sea particle sums v");
    acc_[2] = gpu::createStorageBuffer(nx * rows * (nz + 1) * 8, "sea particle sums w");
    cells_ = gpu::createStorageBuffer(nx * size_t(s_.band) * nz * 16, "sea particle cells");
    white_ = gpu::createStorageBuffer(size_t(WHITE_ROOM) * 32, "sea whitewater");
    whiteFree_ = gpu::createStorageBuffer((size_t(WHITE_ROOM) + 1) * 4, "sea free whitewater");
    for (gpu::StorageBuffer b : {particles_, free_, acc_[0], acc_[1], acc_[2], cells_, white_, whiteFree_})
        if (!b.valid()) return false;
    reset_ = true;
    projv::core::info("SeaSim: {} x {} columns of {} cells and a tall cell, {} m cells; {} levels (coarsest {} x {} x {}); room for {} particles",
                      s_.nx, s_.nz, s_.band, s_.h, levels_.size(), levels_.back().nx, levels_.back().rows, levels_.back().nz, s_.particles);
    return true;
}

void SeaSim::destroy() {
    for (ComputeJob* j : {&types_, &advectVel_, &extrapolate_, &rhs_, &smooth_, &residual_, &restrict_, &prolong_, &coarsest_,
                          &project_, &redistance_, &waves_, &heightsJob_, &g2p_, &cull_, &p2g_, &resolve_, &phiJob_, &seed_, &splat_, &clear_, &fill_,
                          &apply_, &dot_, &dotFinish_, &axpy_, &emit_, &vorticity_, &occupancyJob_, &whiteMake_, &whiteMove_, &whiteDraw_})
        j->destroy();
    auto drop = [](gpu::StorageBuffer& b) {
        if (b.valid()) gpu::destroy(b);
        b = {};
    };
    for (Level& l : levels_)
        for (gpu::StorageBuffer* b : {&l.P, &l.b, &l.r, &l.type}) drop(*b);
    levels_.clear();
    for (auto& set : vel_)
        for (gpu::StorageBuffer& b : set) drop(b);
    drop(phi_[0]);
    drop(phi_[1]);
    drop(none_);
    drop(solidCells_);
    drop(heights_);
    drop(flow_);
    drop(floors_);
    for (gpu::StorageBuffer* b : {&opened_, &particles_, &free_, &acc_[0], &acc_[1], &acc_[2], &cells_, &drawn_, &spray_, &foamAdd_, &marked_, &occupancy_, &white_, &whiteFree_}) drop(*b);
    for (gpu::StorageBuffer* b : {&cgR_, &cgZ_, &cgP_, &cgQ_, &cgPartial_, &cgScalars_, &vort_, &force_}) drop(*b);
    ground_ = {};
    solidWords_.clear();
}

void SeaSim::setSurface(const std::function<float(float, float)>& height) {
    const int nx = s_.nx, nz = s_.nz, band = s_.band;
    std::vector<float> phi(size_t(nx) * band * nz);
    for (int z = 0; z < nz; z++)
        for (int x = 0; x < nx; x++) {
            const float top = height((float(x) + 0.5f) * s_.h, (float(z) + 0.5f) * s_.h);
            for (int y = 0; y < band; y++) phi[size_t(x + nx * (y + band * z))] = s_.bandBottom + (float(y) + 0.5f) * s_.h - top;
        }
    const auto bytes = std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(phi.data()), phi.size() * 4);
    gpu::updateStorageBuffer(phi_[0], 0, bytes);
    gpu::updateStorageBuffer(phi_[1], 0, bytes);
    phiNow_ = 0;
    reset_ = true;
}

void SeaSim::setSolid(const std::vector<uint8_t>& cells) {
    const int nx = s_.nx, nz = s_.nz, band = s_.band, rows = band + 1;
    solid_ = !cells.empty();
    std::vector<uint32_t> words(size_t(nx) * rows * nz, 0u);
    if (cells.size() == words.size())
        for (size_t i = 0; i < words.size(); i++) words[i] = cells[i] ? 1u : 0u;
    auto bytes = [](const std::vector<uint32_t>& v) { return std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(v.data()), v.size() * 4); };
    gpu::updateStorageBuffer(solidCells_, 0, bytes(words));
    // The cells opened: water where nothing else could stand in them (flip_fill.comp).
    if (solidWords_.size() == words.size() && !reset_) {
        std::vector<uint32_t> opened(words.size(), 0u);
        bool any = false;
        for (size_t i = 0; i < words.size(); i++)
            if (solidWords_[i] != 0u && words[i] == 0u) opened[i] = 1u, any = true;
        if (any) {
            gpu::updateStorageBuffer(opened_, 0, bytes(opened));
            flipUniforms(fill_, dt_);
            fill_.buffer(2, solidCells_).buffer(3, particles_).buffer(4, ground_.valid() ? ground_ : none_).buffer(5, opened_)
                .buffer(6, phi_[phiNow_]).buffer(7, free_)
                .run(ivec3(nx, band, nz));
        }
    }
    solidWords_ = words;
}

void SeaSim::setLand(gpu::StorageBuffer bits, int side, float voxelsPerMetre) {
    ground_ = bits;
    groundSide_ = side;
    voxelsPerMetre_ = voxelsPerMetre;
}

void SeaSim::clear(gpu::StorageBuffer b, size_t words, int value) {
    constexpr size_t row = 65535u * 256u;
    clear_.buffer(0, b).uniform("simParams", {float(words), float(value), 0.0f, 0.0f})
        .run(ivec3(int(std::min(words, row)), int((words + row - 1) / row), 1));
}

float SeaSim::swellNow() const {
    const float ramp = swellRamp_ ? std::min(time_ / std::max(s_.swellRamp, 1e-3f), 1.0f) : 1.0f;
    return s_.swellAmplitude * ramp * ramp * (3.0f - 2.0f * ramp);
}

void SeaSim::flipUniforms(ComputeJob& job, float dt) {
    dims(job, levels_[0], dt);
    job.uniform("flipParams", {float(s_.particles), s_.particleRadius, 4096.0f, float(seedCounter_)})
        .uniform("flipGround", {ground_.valid() ? 1.0f : 0.0f, voxelsPerMetre_, float(groundSide_), s_.climb})
        .uniform("flipZones", {s_.swell ? s_.zone : 0.0f, s_.swellLength, swellNow(), time_})
        .uniform("flipDrain", s_.drain)
        .uniform("flipSourceAt", s_.sourceAt)
        .uniform("flipSourceVel", s_.sourceVelocity);
}

// Every particle gone, every index free; the next step seeds the water the level set holds.
void SeaSim::resetParticles() {
    clear(white_, size_t(WHITE_ROOM) * 8);
    {
        std::vector<int32_t> list(size_t(WHITE_ROOM) + 1);
        list[0] = WHITE_ROOM;
        for (int i = 0; i < WHITE_ROOM; i++) list[size_t(i) + 1] = WHITE_ROOM - 1 - i;
        gpu::updateStorageBuffer(whiteFree_, 0, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(list.data()), list.size() * 4));
    }
    clear(particles_, size_t(s_.particles) * 16);
    std::vector<int32_t> list(size_t(s_.particles) + 1);
    list[0] = s_.particles;
    for (int i = 0; i < s_.particles; i++) list[size_t(i) + 1] = s_.particles - 1 - i;
    gpu::updateStorageBuffer(free_, 0, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(list.data()), list.size() * 4));
}

void SeaSim::splatSurface() {
    if (groundSide_ <= 0) return;
    const size_t columns = size_t(groundSide_) * size_t(groundSide_);
    const int words = (int(std::lround(float(s_.band) * s_.h * voxelsPerMetre_)) + 31) / 32;
    const size_t bits = columns * size_t(words);
    if (!drawn_.valid()) drawn_ = gpu::createStorageBuffer(columns * 8, "sea water's tops");
    for (gpu::StorageBuffer* b : {&spray_, &marked_, &occupancy_})
        if (!b->valid()) *b = gpu::createStorageBuffer(bits * 4, "sea voxels");
    clear(spray_, bits);
    clear(marked_, bits);
    if (!foamAdd_.valid()) foamAdd_ = gpu::createStorageBuffer(columns * 4, "sea foam made");
    clear(foamAdd_, columns);
    // The particles' balls, then the gaps between them and the deep water filled (flip_splat.comp, flip_occupancy.comp).
    flipUniforms(splat_, dt_);
    splat_.buffer(0, marked_).buffer(2, foamAdd_).buffer(3, particles_).buffer(5, spray_).buffer(6, phi_[phiNow_]).buffer(7, cells_)
        .uniform("flipSplat", {0.0f, voxelsPerMetre_, float(groundSide_), 0.17f})
        .run(ivec3(s_.particles, 1, 1));
    // The whitewater: its voxels white, its foam counted into the columns (white_draw.comp).
    flipUniforms(whiteDraw_, dt_);
    whiteDraw_.buffer(2, foamAdd_).buffer(5, white_).buffer(6, spray_)
        .uniform("whiteDraw", {float(WHITE_ROOM), voxelsPerMetre_, float(groundSide_), float(std::lround(float(s_.band) * s_.h * voxelsPerMetre_))})
        .run(ivec3(WHITE_ROOM, 1, 1));
    // Filled into occupancy_, smoothed into marked_, smoothed again into occupancy_ (the top and lowest air written).
    flipUniforms(occupancyJob_, dt_);
    occupancyJob_.buffer(2, ground_).buffer(4, drawn_).buffer(6, phi_[phiNow_])
        .uniform("flipOccupancy", {float(groundSide_), float(words), voxelsPerMetre_, s_.h * voxelsPerMetre_});
    const struct { gpu::StorageBuffer from, to; float mode, last; } passes[3] = {
        {marked_, occupancy_, 0.0f, 0.0f}, {occupancy_, marked_, 1.0f, 0.0f}, {marked_, occupancy_, 1.0f, 1.0f}};
    for (const auto& pass : passes)
        occupancyJob_.buffer(0, pass.from).buffer(1, pass.to).uniform("flipOccupancyMode", {pass.mode, pass.last, 0.0f, 0.0f})
            .run(ivec3(groundSide_, groundSide_, 1));
}

void SeaSim::fillWithSwell(float upToX) {
    const ivec3 cells(s_.nx, s_.band + 1, s_.nz);
    const ivec3 faces[3] = {cells + ivec3(1, 0, 0), cells + ivec3(0, 1, 0), cells + ivec3(0, 0, 1)};
    dims(waves_, levels_[0], dt_);
    auto fill = [&](int mode, gpu::StorageBuffer field, ivec3 count) {
        waves_.buffer(4, field)
            .uniform("simParams", {float(mode), 1.0f, std::min(upToX, 1e30f), 0.0f})
            .uniform("simSwell", {s_.swellLength, s_.zone, s_.swellAmplitude, time_})
            .uniform("simSplash", projv::core::vec4(0.0f))
            .uniform("simSplash2", projv::core::vec4(0.0f))
            .run(count);
    };
    for (int a = 0; a < 3; a++) fill(a, vel_[velNow_][a], faces[a]);
    fill(3, phi_[phiNow_], ivec3(s_.nx, s_.band, s_.nz));
    swellRamp_ = false;
    reset_ = true;   // the particles seeded again from it
}

void SeaSim::splash(projv::core::vec3 centre, float radius, float speed) {
    splash_ = {centre.x, centre.y, centre.z, radius};
    splashSpeed_ = {speed, 0.0f, 0.0f, 0.0f};
}

void SeaSim::measureHeights() {
    dims(heightsJob_, levels_[0], dt_);
    heightsJob_.buffer(0, vel_[velNow_][0]).buffer(1, levels_[0].type).buffer(2, vel_[velNow_][2]).buffer(3, phi_[phiNow_]).buffer(4, heights_).buffer(5, flow_).buffer(6, floors_)
        .run(ivec3(s_.nx, s_.nz, 1));
}

void SeaSim::dims(ComputeJob& job, const Level& l, float dt) {
    job.uniform("simDims", {float(l.nx), float(l.rows), float(l.nz), l.h});
    job.uniform("simGeom", {s_.bandBottom - s_.floorDepth, s_.bandBottom, dt, s_.gravity});
}

void SeaSim::smooth(int level, int sweeps) {
    Level& l = levels_[size_t(level)];
    dims(smooth_, l, dt_);
    smooth_.buffer(0, l.P).buffer(1, l.b).buffer(2, l.type).buffer(3, level == 0 ? phi_[phiNow_] : none_);
    for (int s = 0; s < sweeps; s++)
        for (int colour = 0; colour < 2; colour++)
            smooth_.uniform("simParams", {float(colour), level == 0 ? 1.0f : 0.0f, 0.0f, 0.0f}).run(ivec3(l.nx, l.rows, l.nz));
}

void SeaSim::vcycle(int level) {
    Level& l = levels_[size_t(level)];
    if (level + 1 == int(levels_.size())) {
        dims(coarsest_, l, dt_);
        coarsest_.buffer(0, l.P).buffer(1, l.b).buffer(2, l.type).buffer(3, level == 0 ? phi_[phiNow_] : none_)
            .uniform("simParams", {0.0f, level == 0 ? 1.0f : 0.0f, float(s_.coarseSweeps), 0.0f})
            .runGroups(ivec3(1, 1, 1));
        return;
    }
    smooth(level, s_.smooth);
    dims(residual_, l, dt_);
    residual_.buffer(0, l.P).buffer(1, l.b).buffer(2, l.type).buffer(3, level == 0 ? phi_[phiNow_] : none_).buffer(4, l.r)
        .uniform("simParams", {0.0f, level == 0 ? 1.0f : 0.0f, 0.0f, 0.0f})
        .run(ivec3(l.nx, l.rows, l.nz));
    Level& c = levels_[size_t(level) + 1];
    dims(restrict_, c, dt_);
    restrict_.buffer(0, l.type).buffer(1, l.r).buffer(2, c.type).buffer(3, c.b).buffer(4, c.P)
        .uniform("simParams", {float(l.nx), float(l.rows), float(l.nz), 0.0f})
        .run(ivec3(c.nx, c.rows, c.nz));
    vcycle(level + 1);
    dims(prolong_, l, dt_);
    prolong_.buffer(0, l.P).buffer(2, l.type).buffer(4, c.P).uniform("simParams", {float(c.nx), float(c.rows), float(c.nz), 0.0f})
        .run(ivec3(l.nx, l.rows, l.nz));
    smooth(level, s_.smooth);
}

// The pressure (levels_[0].P, from the last step's) for the divergence in levels_[0].b: conjugate gradients, each
// iteration's residual smoothed by one V-cycle (MGPCG). The V-cycles alone ran away where the land is thin or
// floats (a coarse cell is water when any of its eight is, so the coarse levels see channels the fine one has not),
// and an edit's pit or lump threw the sea about; as conjugate gradients' preconditioner they only speed it.
void SeaSim::solve() {
    Level& l0 = levels_[0];
    const ivec3 cells(l0.nx, l0.rows, l0.nz);
    const int n = l0.nx * l0.rows * l0.nz, groups = (n + 255) / 256;
    auto dot = [&](gpu::StorageBuffer a, gpu::StorageBuffer b, int mode) {
        dot_.buffer(0, a).buffer(1, b).buffer(2, cgPartial_).uniform("simParams", {float(n), 0.0f, 0.0f, 0.0f}).run(ivec3(n, 1, 1));
        dotFinish_.buffer(2, cgPartial_).buffer(3, cgScalars_).uniform("simParams", {float(groups), float(mode), 0.0f, 0.0f})
            .runGroups(ivec3(1, 1, 1));
    };
    auto axpy = [&](int mode) {
        axpy_.buffer(0, l0.P).buffer(1, cgR_).buffer(2, cgP_).buffer(3, cgQ_).buffer(4, cgZ_).buffer(5, cgScalars_)
            .uniform("simParams", {float(mode), float(n), 0.0f, 0.0f})
            .run(ivec3(n, 1, 1));
    };
    auto precondition = [&] {   // z = M^-1 r: a V-cycle from zero, on r
        const gpu::StorageBuffer P = l0.P, b = l0.b;
        l0.P = cgZ_;
        l0.b = cgR_;
        clear(cgZ_, size_t(n));
        vcycle(0);
        l0.P = P;
        l0.b = b;
    };
    // r = b - A x
    dims(residual_, l0, dt_);
    residual_.buffer(0, l0.P).buffer(1, l0.b).buffer(2, l0.type).buffer(3, phi_[phiNow_]).buffer(4, cgR_)
        .uniform("simParams", {0.0f, 1.0f, 0.0f, 0.0f})
        .run(cells);
    precondition();
    axpy(2);   // p = z
    dot(cgR_, cgZ_, 0);
    static const int iterations = s_.vcycles;
    for (int k = 0; k < iterations; k++) {
        dims(apply_, l0, dt_);
        apply_.buffer(0, cgP_).buffer(1, l0.b).buffer(2, l0.type).buffer(3, phi_[phiNow_]).buffer(4, cgQ_)
            .uniform("simParams", {0.0f, 1.0f, 0.0f, 0.0f})
            .run(cells);
        dot(cgP_, cgQ_, 1);   // alpha
        axpy(0);              // x += alpha p, r -= alpha q
        if (k + 1 == iterations) break;
        precondition();
        dot(cgR_, cgZ_, 2);   // beta
        axpy(1);              // p = z + beta p
    }
}

void SeaSim::step(float dt) {
    dt_ = dt;
    Level& l0 = levels_[0];
    const ivec3 cells(s_.nx, s_.band + 1, s_.nz), bandCells(s_.nx, s_.band, s_.nz);
    const ivec3 faces[3] = {cells + ivec3(1, 0, 0), cells + ivec3(0, 1, 0), cells + ivec3(0, 0, 1)};
    const size_t nx = size_t(s_.nx), nz = size_t(s_.nz), rows = size_t(s_.band + 1);
    const size_t faceCount[3] = {(nx + 1) * rows * nz, nx * (rows + 1) * nz, nx * rows * (nz + 1)};
    const ivec3 particles(s_.particles, 1, 1);
    gpu::StorageBuffer ground = ground_.valid() ? ground_ : none_;
    seedCounter_++;
    auto extrapolate = [&] {
        dims(extrapolate_, l0, dt);
        for (int a = 0; a < 3; a++)
            extrapolate_.buffer(2, l0.type).buffer(4, vel_[velNow_][a]).uniform("simParams", {float(a), 0.0f, 0.0f, 0.0f})
                .run(ivec3(s_.nx + 1, 1, s_.nz + 1));
    };
    auto seed = [&](bool start) {
        flipUniforms(seed_, dt);
        seed_.buffer(0, vel_[velNow_][0]).buffer(1, vel_[velNow_][1]).buffer(2, vel_[velNow_][2]).buffer(3, particles_).buffer(4, ground)
            .buffer(5, free_).buffer(6, phi_[phiNow_]).buffer(7, cells_)
            .uniform("simParams", {0.0f, start ? 1.0f : 0.0f, 0.0f, 0.0f})
            .run(bandCells);
    };
    if (reset_) {   // the water the level set holds, as particles
        resetParticles();
        seed(true);
        reset_ = false;
    }

    // The particles carried by the last step's velocities (read from the grid: APIC), kept out of the land.
    flipUniforms(g2p_, dt);
    g2p_.buffer(0, vel_[velNow_][0]).buffer(1, vel_[velNow_][1]).buffer(2, vel_[velNow_][2]).buffer(3, particles_).buffer(4, ground)
        .buffer(5, free_).buffer(6, phi_[phiNow_]).buffer(7, cells_)
        .run(particles);
    // The source's water this step: its flow over a particle's share of a cell (eight a cell).
    if (s_.sourceAt.w > 0.0f && s_.sourceVelocity.w > 0.0f) {
        emitCarry_ += s_.sourceVelocity.w * dt / (s_.h * s_.h * s_.h / 8.0f);
        const int count = int(emitCarry_);
        emitCarry_ -= float(count);
        if (count > 0) {
            flipUniforms(emit_, dt);
            emit_.buffer(3, particles_).buffer(4, ground).buffer(5, free_)
                .uniform("flipEmit", {float(count), float(seedCounter_ * 7919u), 0.0f, 0.0f})
                .run(ivec3(count, 1, 1));
        }
    }
    // None left in the land's cells (the grid holds those still).
    if (solid_) {
        flipUniforms(cull_, dt);
        cull_.buffer(2, solidCells_).buffer(3, particles_).buffer(5, free_).run(particles);
    }
    // Their velocities given to the faces, their places summed into their cells.
    for (int a = 0; a < 3; a++) clear(acc_[a], faceCount[a] * 2);
    clear(cells_, nx * size_t(s_.band) * nz * 4);
    flipUniforms(p2g_, dt);
    p2g_.buffer(3, particles_).buffer(4, acc_[0]).buffer(5, acc_[1]).buffer(6, acc_[2]).buffer(7, cells_).run(particles);
    // The grid's own carried (the tall cells', the air's), gravity added; then the particles' where they reached.
    dims(advectVel_, l0, dt);
    for (int a = 0; a < 3; a++)
        advectVel_.buffer(0, vel_[velNow_][0]).buffer(1, vel_[velNow_][1]).buffer(2, vel_[velNow_][2]).buffer(3, vel_[1 - velNow_][a])
            .uniform("simParams", {float(a), 0.0f, 0.0f, 0.0f})
            .run(faces[a]);
    velNow_ = 1 - velNow_;
    flipUniforms(resolve_, dt);
    for (int a = 0; a < 3; a++)
        resolve_.buffer(3, vel_[velNow_][a]).buffer(4, acc_[a]).uniform("simParams", {float(a), 0.0f, 0.0f, 0.0f}).run(faces[a]);
    // The level set from the particles, made a distance again (the edges hold the particles themselves to the swell
    // and still water: flip_g2p.comp, flip_seed.comp).
    flipUniforms(phiJob_, dt);
    phiJob_.buffer(2, l0.type).buffer(4, phi_[phiNow_]).buffer(7, cells_).run(bandCells);
    dims(redistance_, l0, dt);
    for (int i = 0; i < 2; i++) {
        redistance_.buffer(3, phi_[phiNow_]).buffer(4, phi_[1 - phiNow_]).run(bandCells);
        phiNow_ = 1 - phiNow_;
    }
    time_ += dt;
    auto edges = [&](int mode, gpu::StorageBuffer field, ivec3 count) {
        dims(waves_, l0, dt);
        waves_.buffer(4, field)
            .uniform("simParams", {float(mode), 0.0f, 0.0f, 0.0f})
            .uniform("simSwell", {s_.swellLength, s_.zone, swellNow(), time_})
            .uniform("simSplash", splash_)
            .uniform("simSplash2", splashSpeed_)
            .run(count);
    };

    // Which cells are water, the velocities carried into the air above, the divergence.
    dims(types_, l0, dt);
    types_.buffer(2, l0.type).buffer(3, phi_[phiNow_]).buffer(5, solidCells_).uniform("simParams", {solid_ ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f})
        .run(cells);
    extrapolate();
    // The spin the cells smoothed away, given back where the water turns (before the solve, which keeps it divergence
    // free).
    if (s_.vorticity > 0.0f) {
        const size_t cellCount = nx * rows * nz;
        if (!vort_.valid()) vort_ = gpu::createStorageBuffer(cellCount * 16, "sea vorticity");
        if (!force_.valid()) force_ = gpu::createStorageBuffer(cellCount * 16, "sea vorticity force");
        dims(vorticity_, l0, dt);
        vorticity_.buffer(0, vel_[velNow_][0]).buffer(1, vel_[velNow_][1]).buffer(2, vel_[velNow_][2]).buffer(3, vort_).buffer(4, force_)
            .buffer(5, l0.type).buffer(6, vel_[velNow_][0]);
        for (int pass = 0; pass < 2; pass++) vorticity_.uniform("simParams", {float(pass), s_.vorticity, 0.0f, 0.0f}).run(cells);
        for (int a = 0; a < 3; a++)
            vorticity_.buffer(6, vel_[velNow_][a]).uniform("simParams", {float(2 + a), s_.vorticity, 0.0f, 0.0f}).run(faces[a]);
    }
    dims(rhs_, l0, dt);
    rhs_.buffer(0, vel_[velNow_][0]).buffer(1, vel_[velNow_][1]).buffer(2, vel_[velNow_][2]).buffer(3, l0.b).buffer(4, l0.type).buffer(5, cells_)
        .uniform("simParams", {s_.spread, 0.0f, 0.0f, 0.0f})
        .run(cells);
    // The pressure, and its gradient taken from the velocities.
    solve();
    dims(project_, l0, dt);
    for (int a = 0; a < 3; a++)
        project_.buffer(0, l0.P).buffer(1, l0.b).buffer(2, l0.type).buffer(3, phi_[phiNow_]).buffer(4, vel_[velNow_][a])
            .uniform("simParams", {float(a), 1.0f, 0.0f, 0.0f})
            .run(faces[a]);
    // The edges: the swell made at one, still water at the others (a ramp in, so it does not start with a jolt).
    if ((s_.swell || splash_.w > 0.0f))
        for (int a = 0; a < 3; a++) edges(a, vel_[velNow_][a], faces[a]);
    splash_ = projv::core::vec4(0.0f);
    extrapolate();
    // Water made where the grid says it is: the edges' zones, the deep rising into the band.
    seed(false);
    // The whitewater (white_common.sc): what there is carried by the water, then what the water makes now.
    flipUniforms(whiteMove_, dt);
    whiteMove_.buffer(0, vel_[velNow_][0]).buffer(1, vel_[velNow_][1]).buffer(2, vel_[velNow_][2]).buffer(4, ground).buffer(5, white_)
        .buffer(6, phi_[phiNow_]).buffer(7, whiteFree_)
        .uniform("whiteMove", {0.6f, 1.2f, 0.3f, float(WHITE_ROOM)})
        .run(ivec3(WHITE_ROOM, 1, 1));
    flipUniforms(whiteMake_, dt);
    whiteMake_.buffer(0, vel_[velNow_][0]).buffer(1, vel_[velNow_][1]).buffer(2, vel_[velNow_][2]).buffer(3, particles_).buffer(4, ground)
        .buffer(5, white_).buffer(6, phi_[phiNow_]).buffer(7, whiteFree_)
        .uniform("whiteMake", {s_.whiteTrapped, s_.whiteCrest, 0.12f, 4.0f})
        .uniform("whiteLimits", {1.0f, 5.0f, 1.0f, 5.0f})
        .uniform("whiteEnergy", {1.5f, 10.0f, 2.0f, 8.0f})
        .run(particles);
}

// ---- --sim-check ----------------------------------------------------------------------------------------------------

namespace {
    template <typename T>
    bool readAll(gpu::StorageBuffer b, size_t count, std::vector<T>& out) {
        const auto back = gpu::readback(b, 0, count * sizeof(T));
        for (int i = 0; i < 20 && !back.ready(); i++) gpu::frame();
        if (!back.ready()) return false;
        out.resize(count);
        std::memcpy(out.data(), back.get()->data(), count * sizeof(T));
        return true;
    }
    // A column's surface height from the level set (metres): where it crosses zero, the lowest crossing from below.
    float surfaceOf(const std::vector<float>& phi, const SeaSim::Settings& s, int x, int z) {
        for (int y = 0; y + 1 < s.band; y++) {
            const float a = phi[size_t(x + s.nx * (y + s.band * z))], b = phi[size_t(x + s.nx * (y + 1 + s.band * z))];
            if (a < 0.0f && b >= 0.0f) return s.bandBottom + (float(y) + 0.5f + a / (a - b)) * s.h;
        }
        return s.bandBottom + float(s.band) * s.h;
    }
    double volumeOf(const std::vector<float>& phi, float h) {
        double v = 0.0;
        for (float p : phi) v += std::clamp(0.5 - double(p) / h, 0.0, 1.0);
        return v;
    }
    double gpuMs() {
        double ms = 0.0;
        for (const gpu::PassTime& p : gpu::frameStats().passes)
            if (p.view == gpu::COMPUTE_BEFORE) ms += p.gpuMs;
        return ms;
    }
}

int seaSimCheck(const std::filesystem::path& shaders) {
    projv::graphics::RenderInstance ri;
    if (!ri.initializeHeadless(64, 64)) return 2;
    gpu::setProfiling(true);
    int failures = 0;
    auto check = [&](bool ok, const std::string& what) {
        std::printf("%s: %s\n", ok ? "ok" : "FAIL", what.c_str());
        if (!ok) failures++;
        return ok;
    };
    const float dt = 1.0f / 60.0f;

    // Still water, the whole sea's grid: a minute, nothing should move, nothing be lost.
    {
        SeaSim sim;
        SeaSim::Settings s;
        const int steps = 3600;
        if (!check(sim.create(shaders, s), "the sim's passes load")) return 1;
        sim.setSurface([](float, float) { return 0.0f; });
        std::vector<float> phi0;
        for (int i = 0; i < 2; i++) gpu::frame();
        readAll(sim.phi(), size_t(s.nx) * s.band * s.nz, phi0);
        std::vector<double> ms;
        const auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < steps; i++) {
            sim.step(dt);
            gpu::frame();
            if (i > 10) ms.push_back(gpuMs());
        }
        const double wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        std::sort(ms.begin(), ms.end());
        std::vector<float> phi, v, u;
        readAll(sim.phi(), size_t(s.nx) * s.band * s.nz, phi);
        readAll(sim.velocity(1), size_t(s.nx) * (s.band + 2) * s.nz, v);
        readAll(sim.velocity(0), size_t(s.nx + 1) * (s.band + 1) * s.nz, u);
        float fastest = 0.0f;
        for (int z = 0; z < s.nz; z++)
            for (int y = 1; y <= s.band; y++)
                for (int x = 0; x < s.nx; x++) {
                    if (phi[size_t(x + s.nx * (y - 1 + s.band * z))] > -s.h) continue;   // only the water's
                    fastest = std::max(fastest, std::abs(v[size_t(x + s.nx * (y + (s.band + 2) * z))]));
                    fastest = std::max(fastest, std::abs(u[size_t(x + (s.nx + 1) * (y + (s.band + 1) * z))]));
                }
        const double v0 = volumeOf(phi0, s.h), v1 = volumeOf(phi, s.h);
        check(fastest < 0.001f, "still water stays still: the fastest water after 60 s moves " + std::to_string(fastest * 1000.0f) + " mm/s");
        check(std::abs(v1 - v0) <= 0.001 * v0, "the volume holds: " + std::to_string(v1 / v0 * 100.0 - 100.0) + "% after 60 s");
        std::printf("  a step on the GPU: %.2f ms (median), %.2f at the 90th percentile; %.1f s for 3600 steps\n", ms[ms.size() / 2],
                    ms[ms.size() * 9 / 10], wall);
        sim.destroy();
    }

    // A standing wave in a closed basin 16 m long: one wavelength, its period deep water's.
    {
        SeaSim sim;
        SeaSim::Settings s;
        s.nx = int(16.0f / s.h);
        s.nz = 8;
        const float length = float(s.nx) * s.h, amplitude = 0.1f, k = 6.2831853f / length;
        if (!sim.create(shaders, s)) return 1;
        sim.setSurface([&](float x, float) { return amplitude * std::cos(k * x); });
        // The surface at the basin's end, across it (the wave is the same across: the mean takes out the particles'
        // noise in a shallow cell, one or two of them).
        auto endSurface = [&](const std::vector<float>& phi) {
            float sum = 0.0f;
            for (int z = 0; z < s.nz; z++) sum += surfaceOf(phi, s, 0, z);
            return sum / float(s.nz);
        };
        std::deque<std::pair<float, projv::gpu::Pending<std::vector<uint8_t>>>> pending;
        std::vector<std::pair<float, float>> heights;   // time, the surface at the basin's end
        const size_t count = size_t(s.nx) * s.band * s.nz;
        for (int i = 0; i < 600; i++) {
            sim.step(dt);
            pending.emplace_back(float(i + 1) * dt, gpu::readback(sim.phi(), 0, count * 4));
            gpu::frame();
            while (!pending.empty() && pending.front().second.ready()) {
                std::vector<float> phi(count);
                std::memcpy(phi.data(), pending.front().second.get()->data(), count * 4);
                heights.emplace_back(pending.front().first, endSurface(phi));
                pending.pop_front();
            }
        }
        for (int i = 0; i < 20 && !pending.empty(); i++) {
            gpu::frame();
            while (!pending.empty() && pending.front().second.ready()) {
                std::vector<float> phi(count);
                std::memcpy(phi.data(), pending.front().second.get()->data(), count * 4);
                heights.emplace_back(pending.front().first, endSurface(phi));
                pending.pop_front();
            }
        }
        std::vector<float> crossings;
        float highest = 0.0f;
        for (size_t i = 1; i < heights.size(); i++) {
            const auto [t0, h0] = heights[i - 1];
            const auto [t1, h1] = heights[i];
            if ((h0 < 0.0f) != (h1 < 0.0f)) crossings.push_back(t0 + (t1 - t0) * h0 / (h0 - h1));
            if (heights[i].first > 7.0f) highest = std::max(highest, std::abs(h1));
        }
        const float depth = -s.floorDepth;   // still water stands at 0
        const float expected = 6.2831853f / std::sqrt(s.gravity * k * std::tanh(k * depth));
        float period = 0.0f;
        if (crossings.size() >= 3) period = 2.0f * (crossings.back() - crossings.front()) / float(crossings.size() - 1);
        check(crossings.size() >= 3 && std::abs(period - expected) <= 0.05f * expected,
              "a standing wave's period is deep water's: " + std::to_string(period) + " s, expected " + std::to_string(expected) + " s (" +
                  std::to_string(crossings.size()) + " crossings in 10 s)");
        std::printf("  its height in the last 3 s: %.3f m of %.3f m at the start\n", highest, amplitude);
        sim.destroy();
    }
    std::printf("%s: %d\n", failures == 0 ? "PASS" : "FAIL", failures);
    return failures == 0 ? 0 : 1;
}
