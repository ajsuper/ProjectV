// The shader library's mechanisms that run without a GPU: the embedded engine shaders' table, the
// capture tolerance its milestones are checked by, and the CPU camera model (docs/plans/shader-library.md,
// D3, D5 and D4).

#include <doctest/doctest.h>

#include <cmath>
#include <cstring>
#include <vector>

#include "graphics/camera.h"
#include "graphics/engine_shaders.h"
#include "utils/picking.h"
#include "../../tools/imgdiff/imgdiff.h"

TEST_CASE("engine shaders: vs_quad is embedded for the platform's shader profile") {
#if defined(__APPLE__)
    const std::string_view profile = "metal";
#else
    const std::string_view profile = "spirv";
#endif
    std::span<const uint8_t> bytes = projv::graphics::engineShader("vs_quad", profile);
    REQUIRE(bytes.size() > 16);
#if defined(PROJV_GPU_VULKAN)
    // The Vulkan backend's: SPIR-V from projv_glslc, whole words.
    uint32_t magic = 0;
    std::memcpy(&magic, bytes.data(), 4);
    CHECK(magic == 0x07230203u);
    CHECK(bytes.size() % 4 == 0);
#else
    // A bgfx shader binary starts with its magic: 'V' 'S' 'H' and a version.
    CHECK(std::memcmp(bytes.data(), "VSH", 3) == 0);
#endif

    CHECK(projv::graphics::engineShader("no_such_shader", profile).empty());
    CHECK(projv::graphics::engineShader("vs_quad", "noop").empty());
}

TEST_CASE("imgdiff: the D5 limits") {
    const size_t pixels = 10000;
    std::vector<uint8_t> a(pixels * 4, 128), b = a;

    SUBCASE("identical") {
        projv::imgdiff::Result r = projv::imgdiff::compare(a, b, pixels, 4);
        CHECK(r.pass);
        CHECK(r.largest == 0);
    }
    SUBCASE("alpha is ignored") {
        for (size_t p = 0; p < pixels; ++p) b[p * 4 + 3] = 0;
        CHECK(projv::imgdiff::compare(a, b, pixels, 4).pass);
    }
    SUBCASE("one step on one channel of every pixel is a shift, and fails the mean") {
        for (size_t p = 0; p < pixels; ++p) b[p * 4] += 1;   // mean 1/(3*255) = 0.13%
        projv::imgdiff::Result r = projv::imgdiff::compare(a, b, pixels, 4);
        CHECK(r.overFraction == 0.0);
        CHECK(r.meanAbsolute == doctest::Approx(1.0 / (3.0 * 255.0)));
        CHECK_FALSE(r.pass);   // 0.13% > 0.1%: a whole-image shift is a change, however small
    }
    SUBCASE("a few flipped pixels pass, and the largest is reported") {
        for (size_t p = 0; p < 10; ++p) b[p * 4 + 1] = 255;   // 0.1% of pixels
        projv::imgdiff::Result r = projv::imgdiff::compare(a, b, pixels, 4);
        CHECK(r.pass);
        CHECK(r.largest == 127);
    }
    SUBCASE("more than one pixel in a thousand off by more than two steps fails") {
        for (size_t p = 0; p < 11; ++p) b[p * 4 + 2] = 131;
        CHECK_FALSE(projv::imgdiff::compare(a, b, pixels, 4).pass);
    }
    SUBCASE("mismatched sizes do not pass") {
        CHECK_FALSE(projv::imgdiff::compare(a, std::vector<uint8_t>(4), pixels, 4).pass);
    }
}

// --- The camera model (S2) ----------------------------------------------------------------------

namespace {
    projv::CameraView testView(projv::core::vec3 forward) {
        projv::CameraView view;
        view.position = projv::core::vec3(3.0f, -2.0f, 7.5f);
        view.forward = forward;
        return view;
    }
}

TEST_CASE("camera: the ray matches the picking ray the engine has always used") {
    const projv::core::vec2 resolution(1280.0f, 720.0f);
    for (projv::core::vec3 forward : {projv::core::vec3(0.3f, -0.2f, 1.0f), projv::core::vec3(-1.0f, 0.0f, 0.0f),
                                      projv::core::vec3(0.0f, 1.0f, 0.0f), projv::core::vec3(0.001f, -1.0f, 0.0005f)}) {
        projv::CameraView view = testView(forward);
        for (projv::core::vec2 uv : {projv::core::vec2(0.5f), projv::core::vec2(0.0f), projv::core::vec2(0.9f, 0.13f)}) {
            projv::core::vec3 a = projv::graphics::cameraRayDirection(view, uv, resolution);
            projv::core::vec3 b = projv::utils::rayDirectionThroughImage(uv, resolution, forward, 60.0f);
            CHECK(glm::length(a - b) < 1e-6f);
            CHECK(projv::graphics::cameraRayOrigin(view, uv, resolution) == view.position);
        }
    }
}

TEST_CASE("camera: world to uv inverts the ray, perspective and orthographic") {
    const projv::core::vec2 resolution(800.0f, 600.0f);
    for (float orthoHeight : {0.0f, 12.0f}) {
        projv::CameraView view = testView(projv::core::vec3(0.4f, -0.3f, 0.8f));
        view.verticalFovDegrees = 45.0f;
        view.orthographicHeight = orthoHeight;
        view.orthographicBackoff = 5.0f;
        for (projv::core::vec2 uv : {projv::core::vec2(0.5f), projv::core::vec2(0.1f, 0.85f), projv::core::vec2(0.97f, 0.02f)}) {
            projv::core::vec3 point = projv::graphics::cameraRayOrigin(view, uv, resolution) +
                                      projv::graphics::cameraRayDirection(view, uv, resolution) * 20.0f;
            bool inFront = false;
            projv::core::vec2 back = projv::graphics::cameraWorldToUV(view, point, resolution, &inFront);
            CHECK(inFront);
            CHECK(back.x == doctest::Approx(uv.x).epsilon(1e-4));
            CHECK(back.y == doctest::Approx(uv.y).epsilon(1e-4));
        }
        bool inFront = true;
        projv::graphics::cameraWorldToUV(view, view.position - glm::normalize(view.forward) * 50.0f, resolution, &inFront);
        CHECK_FALSE(inFront);
    }
}

TEST_CASE("camera: a centred frustum given as tangents is the field of view it describes") {
    const projv::core::vec2 resolution(1600.0f, 900.0f);
    projv::CameraView fov = testView(projv::core::vec3(0.4f, -0.3f, 0.8f));
    fov.verticalFovDegrees = 50.0f;
    projv::CameraView tangents = fov;
    const float t = std::tan(glm::radians(25.0f)), a = resolution.x / resolution.y;
    tangents.frustum = projv::core::vec4(-t * a, t * a, t, -t);
    for (projv::core::vec2 uv : {projv::core::vec2(0.5f), projv::core::vec2(0.0f), projv::core::vec2(0.83f, 0.21f)}) {
        projv::core::vec3 x = projv::graphics::cameraRayDirection(fov, uv, resolution);
        projv::core::vec3 y = projv::graphics::cameraRayDirection(tangents, uv, resolution);
        CHECK(glm::length(x - y) < 1e-5f);
    }
}

TEST_CASE("camera: an off-centre, rolled view (a headset eye) inverts its own ray") {
    const projv::core::vec2 resolution(1550.0f, 1620.0f);
    projv::CameraView eye = testView(projv::core::vec3(0.1f, -0.2f, -1.0f));
    eye.up = projv::core::vec3(0.3f, 1.0f, 0.0f);                       // the head tilted
    eye.frustum = projv::core::vec4(-1.03f, 0.84f, 0.93f, -1.15f);     // Quest 3's left eye, about
    for (float foveation : {0.0f, 1.0f, 2.0f})
    for (projv::core::vec2 uv : {projv::core::vec2(0.5f), projv::core::vec2(0.02f, 0.9f), projv::core::vec2(0.97f, 0.05f)}) {
        eye.foveation = foveation;
        projv::core::vec3 point = eye.position + projv::graphics::cameraRayDirection(eye, uv, resolution) * 15.0f;
        bool inFront = false;
        projv::core::vec2 back = projv::graphics::cameraWorldToUV(eye, point, resolution, &inFront);
        CHECK(inFront);
        CHECK(back.x == doctest::Approx(uv.x).epsilon(1e-4));
        CHECK(back.y == doctest::Approx(uv.y).epsilon(1e-4));
    }
}

TEST_CASE("camera: foveation keeps the frustum's edges and puts its pixels round the forward axis") {
    const projv::core::vec2 resolution(1000.0f, 1000.0f);
    projv::CameraView eye = testView(projv::core::vec3(0.0f, 0.0f, -1.0f));
    eye.up = projv::core::vec3(0.0f, 1.0f, 0.0f);
    eye.frustum = projv::core::vec4(-1.2f, 1.0f, 1.0f, -1.2f);
    eye.foveation = 1.0f;
    // The image's edges are still the frustum's: the corner rays agree with the unfoveated camera's.
    projv::CameraView even = eye;
    even.foveation = 0.0f;
    for (projv::core::vec2 uv : {projv::core::vec2(0.0f), projv::core::vec2(1.0f), projv::core::vec2(0.0f, 1.0f)})
        CHECK(glm::length(projv::graphics::cameraRayDirection(eye, uv, resolution) -
                          projv::graphics::cameraRayDirection(even, uv, resolution)) < 1e-5f);
    // Straight ahead lands nearer its own place in the image than an even image puts it ... and a pixel there
    // spans less of the view: the middle is denser.
    const projv::core::vec3 ahead = eye.position + projv::core::vec3(0.0f, 0.0f, -10.0f);
    const projv::core::vec2 foveated = projv::graphics::cameraWorldToUV(eye, ahead, resolution);
    const projv::core::vec2 plain = projv::graphics::cameraWorldToUV(even, ahead, resolution);
    CHECK(std::abs(foveated.x - plain.x) < 0.1f);
    const float step = 0.001f;
    auto angle = [&](const projv::CameraView& c, projv::core::vec2 uv) {
        return std::acos(glm::dot(projv::graphics::cameraRayDirection(c, uv, resolution),
                                  projv::graphics::cameraRayDirection(c, uv + projv::core::vec2(step, 0.0f), resolution)));
    };
    CHECK(angle(eye, foveated) < angle(even, plain));                                   // denser in the middle
    CHECK(angle(eye, projv::core::vec2(0.98f, 0.5f)) > angle(even, projv::core::vec2(0.98f, 0.5f)));   // sparser out
}

TEST_CASE("camera: up rolls the image") {
    const projv::core::vec2 resolution(1000.0f, 1000.0f);
    projv::CameraView view = testView(projv::core::vec3(0.0f, 0.0f, 1.0f));
    view.verticalFovDegrees = 90.0f;
    // Rolled a quarter turn: the image's top is +x.
    view.up = projv::core::vec3(1.0f, 0.0f, 0.0f);
    projv::core::vec3 top = projv::graphics::cameraRayDirection(view, projv::core::vec2(0.5f, 0.0f), resolution);
    CHECK(top.x == doctest::Approx(std::sqrt(0.5f)));
    CHECK(top.y == doctest::Approx(0.0f));
    // Unset, it is the engine's no-roll camera.
    view.up = projv::core::vec3(0.0f);
    top = projv::graphics::cameraRayDirection(view, projv::core::vec2(0.5f, 0.0f), resolution);
    CHECK(top.y == doctest::Approx(std::sqrt(0.5f)));
}

TEST_CASE("camera: the uniforms are laid out as pjv_engine.sc declares them") {
    projv::CameraView now = testView(projv::core::vec3(0.0f, 0.0f, 2.0f));
    now.verticalFovDegrees = 50.0f;
    now.orthographicHeight = 4.0f;
    now.orthographicBackoff = 1.5f;
    now.nearPlane = 0.1f;
    now.farPlane = 900.0f;
    now.jitter = projv::core::vec2(0.25f, -0.5f);
    projv::CameraView before = testView(projv::core::vec3(1.0f, 0.0f, 0.0f));
    before.jitter = projv::core::vec2(0.125f, 0.375f);

    auto u = projv::graphics::cameraUniformValues(now, before);
    CHECK(u[0] == projv::core::vec4(now.position, 50.0f));           // pjvCameraPos
    CHECK(u[1] == projv::core::vec4(0.0f, 0.0f, 2.0f, 4.0f));        // pjvCameraDir, as set
    CHECK(u[2].x == 1.5f);                                           // pjvCameraLens: backoff,
    CHECK(u[2].y == 0.1f);                                           // near,
    CHECK(u[2].z == 900.0f);                                         // far,
    CHECK(u[2].w == doctest::Approx(std::tan(25.0 * 3.14159265358979 / 180.0)));   // tan(fov / 2)
    CHECK(u[3] == projv::core::vec4(0.25f, -0.5f, 0.125f, 0.375f));  // pjvCameraJitter
    CHECK(u[4] == projv::core::vec4(before.position, 60.0f));        // pjvPrevCameraPos
    CHECK(u[5] == projv::core::vec4(1.0f, 0.0f, 0.0f, 0.0f));        // pjvPrevCameraDir
    CHECK(u[6].w == 0.57735026f);                                    // pjvPrevCameraLens: tan(30 degrees), as a float
    CHECK(u[7] == projv::core::vec4(0.0f));                          // pjvCameraUp: unset, no roll
    CHECK(u[8] == projv::core::vec4(0.0f));                          // pjvCameraFrustum: unset, centred

    now.up = projv::core::vec3(0.0f, 2.0f, 0.0f);
    now.frustum = projv::core::vec4(-1.0f, 0.8f, 0.9f, -1.1f);
    before.frustum = projv::core::vec4(-0.5f, 0.5f, 0.5f, -0.5f);
    u = projv::graphics::cameraUniformValues(now, before);
    CHECK(u[7] == projv::core::vec4(0.0f, 2.0f, 0.0f, 1.0f));        // pjvCameraUp, w: set
    CHECK(u[8] == now.frustum);                                      // pjvCameraFrustum
    CHECK(u[9] == projv::core::vec4(0.0f));                          // pjvPrevCameraUp
    CHECK(u[10] == before.frustum);                                  // pjvPrevCameraFrustum
}
