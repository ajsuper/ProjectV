// sea_sim.cpp -- the tall-cell sea (sea_sim.h; shaders/sim_*.comp).
#include "sea_sim.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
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
    advectPhi_ = job("sim_advect_phi");
    redistance_ = job("sim_redistance");
    volumeJob_ = job("sim_volume");
    correct_ = job("sim_correct");
    waves_ = job("sim_waves");
    heightsJob_ = job("sim_heights");
    open_ = job("sim_open");
    for (ComputeJob* j : {&types_, &advectVel_, &extrapolate_, &rhs_, &smooth_, &residual_, &restrict_, &prolong_, &coarsest_,
                          &project_, &advectPhi_, &redistance_, &volumeJob_, &correct_, &waves_, &heightsJob_, &open_})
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
    volume_ = zeroed(16, "sea volume");
    solidCells_ = zeroed(nx * rows * nz * 4, "sea solid cells");
    heights_ = zeroed(nx * nz * 4, "sea heights");
    opened_ = zeroed(nx * rows * nz * 4, "sea opened cells");
    none_ = zeroed(16, "sea none");
    projv::core::info("SeaSim: {} x {} columns of {} cells and a tall cell, {} m cells; {} levels (coarsest {} x {} x {})", s_.nx, s_.nz,
                      s_.band, s_.h, levels_.size(), levels_.back().nx, levels_.back().rows, levels_.back().nz);
    return true;
}

void SeaSim::destroy() {
    for (ComputeJob* j : {&types_, &advectVel_, &extrapolate_, &rhs_, &smooth_, &residual_, &restrict_, &prolong_, &coarsest_,
                          &project_, &advectPhi_, &redistance_, &volumeJob_, &correct_, &waves_, &heightsJob_, &open_})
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
    drop(volume_);
    drop(none_);
    drop(solidCells_);
    drop(heights_);
    drop(opened_);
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
    first_ = true;
    const std::vector<uint8_t> zeros(16, 0);
    gpu::updateStorageBuffer(volume_, 0, zeros);
}

void SeaSim::setSolid(const std::vector<uint8_t>& cells) {
    const int nx = s_.nx, nz = s_.nz, band = s_.band, rows = band + 1;
    solid_ = !cells.empty();
    std::vector<uint32_t> words(size_t(nx) * rows * nz, 0u);
    if (cells.size() == words.size())
        for (size_t i = 0; i < words.size(); i++) words[i] = cells[i] ? 1u : 0u;
    auto bytes = [](const std::vector<uint32_t>& v) { return std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(v.data()), v.size() * 4); };
    if (solidWords_.size() == words.size()) {
        std::vector<uint32_t> opened(words.size(), 0u);
        bool any = false;
        for (size_t i = 0; i < words.size(); i++)
            if (solidWords_[i] != 0u && words[i] == 0u) opened[i] = 1u, any = true;
        if (any) {
            gpu::updateStorageBuffer(opened_, 0, bytes(opened));
            dims(open_, levels_[0], dt_);
            for (int i = 0; i < 2; i++) open_.buffer(3, phi_[i]).buffer(5, opened_).run(ivec3(nx, band, nz));
        }
    }
    solidWords_ = words;
    gpu::updateStorageBuffer(solidCells_, 0, bytes(words));
}

void SeaSim::fillWithSwell() {
    const ivec3 cells(s_.nx, s_.band + 1, s_.nz);
    const ivec3 faces[3] = {cells + ivec3(1, 0, 0), cells + ivec3(0, 1, 0), cells + ivec3(0, 0, 1)};
    dims(waves_, levels_[0], dt_);
    auto fill = [&](int mode, gpu::StorageBuffer field, ivec3 count) {
        waves_.buffer(4, field)
            .uniform("simParams", {float(mode), 1.0f, 0.0f, 0.0f})
            .uniform("simSwell", {s_.swellLength, s_.zone, s_.swellAmplitude, time_})
            .uniform("simSplash", projv::core::vec4(0.0f))
            .uniform("simSplash2", projv::core::vec4(0.0f))
            .run(count);
    };
    for (int a = 0; a < 3; a++) fill(a, vel_[velNow_][a], faces[a]);
    fill(3, phi_[phiNow_], ivec3(s_.nx, s_.band, s_.nz));
    swellRamp_ = false;
}

void SeaSim::splash(projv::core::vec3 centre, float radius, float speed) {
    splash_ = {centre.x, centre.y, centre.z, radius};
    splashSpeed_ = {speed, 0.0f, 0.0f, 0.0f};
}

void SeaSim::measureHeights() {
    dims(heightsJob_, levels_[0], dt_);
    heightsJob_.buffer(3, phi_[phiNow_]).buffer(4, heights_).run(ivec3(s_.nx, s_.nz, 1));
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

void SeaSim::step(float dt) {
    dt_ = dt;
    Level& l0 = levels_[0];
    const ivec3 cells(s_.nx, s_.band + 1, s_.nz);
    const ivec3 faces[3] = {cells + ivec3(1, 0, 0), cells + ivec3(0, 1, 0), cells + ivec3(0, 0, 1)};
    auto extrapolate = [&] {
        dims(extrapolate_, l0, dt);
        for (int a = 0; a < 3; a++)
            extrapolate_.buffer(2, l0.type).buffer(4, vel_[velNow_][a]).uniform("simParams", {float(a), 0.0f, 0.0f, 0.0f})
                .run(ivec3(s_.nx + 1, 1, s_.nz + 1));
    };

    // The velocities carried along themselves, gravity added.
    dims(advectVel_, l0, dt);
    for (int a = 0; a < 3; a++)
        advectVel_.buffer(0, vel_[velNow_][0]).buffer(1, vel_[velNow_][1]).buffer(2, vel_[velNow_][2]).buffer(3, vel_[1 - velNow_][a])
            .uniform("simParams", {float(a), 0.0f, 0.0f, 0.0f})
            .run(faces[a]);
    velNow_ = 1 - velNow_;
    // Which cells are water, the velocities carried into the air above, the divergence.
    dims(types_, l0, dt);
    types_.buffer(2, l0.type).buffer(3, phi_[phiNow_]).buffer(5, solidCells_).uniform("simParams", {solid_ ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f})
        .run(cells);
    extrapolate();
    dims(rhs_, l0, dt);
    rhs_.buffer(0, vel_[velNow_][0]).buffer(1, vel_[velNow_][1]).buffer(2, vel_[velNow_][2]).buffer(3, l0.b).buffer(4, l0.type).run(cells);
    // The pressure, and its gradient taken from the velocities.
    for (int c = 0; c < s_.vcycles; c++) vcycle(0);
    dims(project_, l0, dt);
    for (int a = 0; a < 3; a++)
        project_.buffer(0, l0.P).buffer(1, l0.b).buffer(2, l0.type).buffer(3, phi_[phiNow_]).buffer(4, vel_[velNow_][a])
            .uniform("simParams", {float(a), 1.0f, 0.0f, 0.0f})
            .run(faces[a]);
    // The edges: the swell made at one, still water at the others (a ramp in, so it does not start with a jolt).
    time_ += dt;
    auto edges = [&](int mode, gpu::StorageBuffer field, ivec3 count) {
        const float ramp = swellRamp_ ? std::min(time_ / std::max(s_.swellRamp, 1e-3f), 1.0f) : 1.0f;
        dims(waves_, l0, dt);
        waves_.buffer(4, field)
            .uniform("simParams", {float(mode), 0.0f, 0.0f, 0.0f})
            .uniform("simSwell", {s_.swellLength, s_.zone, s_.swellAmplitude * ramp * ramp * (3.0f - 2.0f * ramp), time_})
            .uniform("simSplash", splash_)
            .uniform("simSplash2", splashSpeed_)
            .run(count);
    };
    if (s_.swell || splash_.w > 0.0f)
        for (int a = 0; a < 3; a++) edges(a, vel_[velNow_][a], faces[a]);
    splash_ = projv::core::vec4(0.0f);
    extrapolate();
    // The surface carried by the water, kept a distance, its volume held.
    const ivec3 bandCells(s_.nx, s_.band, s_.nz);
    dims(advectPhi_, l0, dt);
    advectPhi_.buffer(0, vel_[velNow_][0]).buffer(1, vel_[velNow_][1]).buffer(2, vel_[velNow_][2]).buffer(3, phi_[phiNow_])
        .buffer(4, phi_[1 - phiNow_]).run(bandCells);
    phiNow_ = 1 - phiNow_;
    dims(redistance_, l0, dt);
    for (int i = 0; i < 2; i++) {
        redistance_.buffer(3, phi_[phiNow_]).buffer(4, phi_[1 - phiNow_]).run(bandCells);
        phiNow_ = 1 - phiNow_;
    }
    if (s_.swell) edges(3, phi_[phiNow_], bandCells);
    dims(volumeJob_, l0, dt);
    volumeJob_.buffer(3, phi_[phiNow_]).buffer(5, volume_).uniform("simParams", {float(parity_), 0.0f, 0.0f, 0.0f}).run(bandCells);
    dims(correct_, l0, dt);
    correct_.buffer(3, phi_[phiNow_]).buffer(5, volume_).uniform("simParams", {float(parity_), first_ ? 1.0f : 0.0f, 0.0f, 0.0f})
        .run(bandCells);
    parity_ = 1 - parity_;
    first_ = false;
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
                heights.emplace_back(pending.front().first, surfaceOf(phi, s, 0, s.nz / 2));
                pending.pop_front();
            }
        }
        for (int i = 0; i < 20 && !pending.empty(); i++) {
            gpu::frame();
            while (!pending.empty() && pending.front().second.ready()) {
                std::vector<float> phi(count);
                std::memcpy(phi.data(), pending.front().second.get()->data(), count * 4);
                heights.emplace_back(pending.front().first, surfaceOf(phi, s, 0, s.nz / 2));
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
