// A renderer's passes turned on and off by name, and its render scale (graphics/perform_renderer.h):
// what a program's quality presets are made of. CPU only: no pass is drawn.
#include <doctest/doctest.h>

#include "graphics/gpu_interface.h"
#include "graphics/perform_renderer.h"

#include <cstring>
#include <memory>

using projv::BGFXDependencyGraph;
using projv::ConstructedRenderer;
namespace graphics = projv::graphics;

TEST_CASE("passes are turned off and on by name") {
    ConstructedRenderer renderer;
    for (const char* name : {"gbuffer", "dof", "bloom_down1", "bloom_down2"}) {
        BGFXDependencyGraph pass;
        pass.name = name;
        renderer.dependencyGraph.push_back(pass);
    }
    CHECK(graphics::setPassEnabled(renderer, "dof", false) == 1);
    CHECK_FALSE(renderer.dependencyGraph[1].enabled);
    CHECK(renderer.dependencyGraph[0].enabled);
    CHECK(renderer.dependencyGraph[2].enabled);
    CHECK(graphics::setPassEnabled(renderer, "bloom", false) == 0);   // whole names only
    CHECK(graphics::setPassEnabled(renderer, "dof", true) == 1);
    CHECK(renderer.dependencyGraph[1].enabled);
}

TEST_CASE("a render scale sizes the targets, never below one pixel") {
    CHECK(graphics::renderTargetSize({1600, 900}, 1.0f) == projv::core::ivec2(1600, 900));
    CHECK(graphics::renderTargetSize({1600, 900}, 0.5f) == projv::core::ivec2(800, 450));
    CHECK(graphics::renderTargetSize({1601, 901}, 0.5f) == projv::core::ivec2(801, 451));   // rounded, not cut
    CHECK(graphics::renderTargetSize({3, 1}, 0.1f) == projv::core::ivec2(1, 1));
    CHECK(graphics::renderTargetSize({1600, 900}, 0.0f) == projv::core::ivec2(1600, 900));  // unset: whole
}

TEST_CASE("a uniform is set from a const value, a reference or a temporary") {
    auto renderer = std::make_shared<ConstructedRenderer>();
    const projv::core::vec3 direction(1.0f, 2.0f, 3.0f);   // const: once logged as an unknown type and dropped
    graphics::setUniformToValue(renderer, "direction", direction);
    const projv::core::vec4& colour = projv::core::vec4(0.5f);
    graphics::setUniformToValue(renderer, "colour", colour);
    graphics::setUniformToValue(renderer, "scale", 2.0f);
    const projv::core::mat4 transform(1.0f);
    graphics::setUniformToValue(renderer, "transform", transform);

    auto read = [&](const char* name, float* out, size_t count) {
        const auto it = renderer->resources.uniformValues.find(name);
        REQUIRE(it != renderer->resources.uniformValues.end());
        REQUIRE(it->second.size() == count * sizeof(float));
        std::memcpy(out, it->second.data(), count * sizeof(float));
    };
    float v[16];
    read("direction", v, 4);
    CHECK(v[0] == 1.0f); CHECK(v[1] == 2.0f); CHECK(v[2] == 3.0f); CHECK(v[3] == 0.0f);   // widened to a vec4
    read("colour", v, 4);
    CHECK(v[3] == 0.5f);
    read("scale", v, 4);
    CHECK(v[0] == 2.0f); CHECK(v[1] == 0.0f);
    read("transform", v, 16);
    CHECK(v[0] == 1.0f); CHECK(v[1] == 0.0f); CHECK(v[15] == 1.0f);
}
