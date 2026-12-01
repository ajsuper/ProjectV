#include "graphics/camera.h"

#include <cmath>

namespace projv::graphics {
    CameraBasis cameraBasis(core::vec3 forward) {
        // Line for line pjv_camera.sc's pjvCameraBasis, and so pjvPerspectiveRay's and
        // utils::rayDirectionThroughImage's.
        CameraBasis basis;
        basis.forward = glm::normalize(forward);
        core::vec3 worldUp = std::abs(basis.forward.y) > 0.999f ? core::vec3(0.0f, 0.0f, 1.0f)
                                                                : core::vec3(0.0f, 1.0f, 0.0f);
        basis.right = glm::normalize(glm::cross(basis.forward, worldUp));
        basis.up = glm::normalize(glm::cross(basis.right, basis.forward));
        return basis;
    }

    static core::vec2 toNdc(core::vec2 uv) {
        return core::vec2(uv.x, 1.0f - uv.y) * 2.0f - 1.0f;
    }

    // A perspective camera's basis: the no-roll one, or with CameraView::up, one that rolls.
    // pjv_camera.sc's pjvViewBasis.
    static CameraBasis perspectiveBasis(const CameraView& camera) {
        if (glm::dot(camera.up, camera.up) <= 0.0f) return cameraBasis(camera.forward);
        CameraBasis basis;
        basis.forward = glm::normalize(camera.forward);
        basis.right = glm::normalize(glm::cross(basis.forward, camera.up));
        basis.up = glm::normalize(glm::cross(basis.right, basis.forward));
        return basis;
    }

    // Foveation (CameraView::foveation): an image coordinate u (0..1) between edge tangents a and b to its
    // tangent, and back. k = 0 is linear. pjv_camera.sc's pjvFoveatedTangent and pjvFoveatedCoord.
    static float foveatedTangent(float u, float a, float b, float k) {
        if (k <= 0.0f) return a + (b - a) * u;
        const float ga = std::atan(k * a);
        return std::tan(ga + u * (std::atan(k * b) - ga)) / k;
    }
    static float foveatedCoord(float t, float a, float b, float k) {
        if (k <= 0.0f) return (t - a) / (b - a);
        const float ga = std::atan(k * a);
        return (std::atan(k * t) - ga) / (std::atan(k * b) - ga);
    }

    // CameraView::frustum set: left < right and bottom < top. pjv_camera.sc's pjvHasFrustum.
    static bool hasFrustum(const core::vec4& f) {
        return f.y > f.x && f.z > f.w;
    }

    core::vec3 cameraRayOrigin(const CameraView& camera, core::vec2 uv, core::vec2 resolution) {
        if (camera.orthographicHeight <= 0.0f) return camera.position;
        CameraBasis basis = cameraBasis(camera.forward);
        core::vec2 ndc = toNdc(uv);
        float aspectRatio = resolution.y > 0.0f ? resolution.x / resolution.y : 1.0f;
        float halfHeight = camera.orthographicHeight * 0.5f;
        return camera.position - basis.forward * camera.orthographicBackoff +
               basis.right * (ndc.x * halfHeight * aspectRatio) + basis.up * (ndc.y * halfHeight);
    }

    core::vec3 cameraRayDirection(const CameraView& camera, core::vec2 uv, core::vec2 resolution) {
        if (camera.orthographicHeight > 0.0f) return cameraBasis(camera.forward).forward;
        CameraBasis basis = perspectiveBasis(camera);
        if (hasFrustum(camera.frustum)) {
            // Off-centre: uv runs from the left edge's tangent to the right's, the top's to the bottom's.
            const core::vec4& f = camera.frustum;
            const float k = camera.foveation;
            return glm::normalize(basis.right * foveatedTangent(uv.x, f.x, f.y, k) +
                                  basis.up * foveatedTangent(uv.y, f.z, f.w, k) + basis.forward);
        }
        core::vec2 ndc = toNdc(uv);
        float aspectRatio = resolution.y > 0.0f ? resolution.x / resolution.y : 1.0f;
        float scale = std::tan(glm::radians(camera.verticalFovDegrees * 0.5f));
        return glm::normalize(basis.right * (ndc.x * scale * aspectRatio) + basis.up * (ndc.y * scale) +
                              basis.forward);
    }

    core::vec2 cameraWorldToUV(const CameraView& camera, core::vec3 point, core::vec2 resolution, bool* inFront) {
        CameraBasis basis = camera.orthographicHeight > 0.0f ? cameraBasis(camera.forward) : perspectiveBasis(camera);
        float aspectRatio = resolution.y > 0.0f ? resolution.x / resolution.y : 1.0f;
        core::vec3 d = point - camera.position;
        float z = glm::dot(d, basis.forward);
        core::vec2 ndc;
        if (camera.orthographicHeight > 0.0f) {
            float halfHeight = camera.orthographicHeight * 0.5f;
            if (inFront) *inFront = z + camera.orthographicBackoff > 0.0f;
            ndc = core::vec2(glm::dot(d, basis.right) / (halfHeight * aspectRatio), glm::dot(d, basis.up) / halfHeight);
        } else if (hasFrustum(camera.frustum)) {
            if (inFront) *inFront = z > 1e-4f;
            const core::vec4& f = camera.frustum;
            const float x = glm::dot(d, basis.right) / z, y = glm::dot(d, basis.up) / z;
            return core::vec2(foveatedCoord(x, f.x, f.y, camera.foveation), foveatedCoord(y, f.z, f.w, camera.foveation));
        } else {
            float scale = std::tan(glm::radians(camera.verticalFovDegrees * 0.5f));
            if (inFront) *inFront = z > 1e-4f;
            ndc = core::vec2(glm::dot(d, basis.right) / (z * scale * aspectRatio), glm::dot(d, basis.up) / (z * scale));
        }
        return core::vec2(ndc.x * 0.5f + 0.5f, 1.0f - (ndc.y * 0.5f + 0.5f));
    }

    void setCamera(ConstructedRenderer& renderer, const CameraView& camera) {
        renderer.camera = camera;
    }

    std::array<core::vec4, CAMERA_UNIFORM_COUNT> cameraUniformValues(const CameraView& camera, const CameraView& previous) {
        auto pos = [](const CameraView& c) { return core::vec4(c.position, c.verticalFovDegrees); };
        auto dir = [](const CameraView& c) { return core::vec4(c.forward, c.orthographicHeight); };
        // w: tan(fov / 2), in double precision -- what a shader's constant field of view folded to at compile
        // time, so a renderer that used one draws the same pixels; and no tan() per pixel.
        auto lens = [](const CameraView& c) {
            // An off-centre frustum's half height, as a tangent: what a pass sizing a pixel by the
            // field of view needs (CameraView::frustum).
            const double tanHalfFov = hasFrustum(c.frustum)
                ? 0.5 * double(c.frustum.z - c.frustum.w)
                : std::tan(double(c.verticalFovDegrees) * 3.14159265358979323846 / 360.0);
            return core::vec4(c.orthographicBackoff, c.nearPlane, c.farPlane, float(tanHalfFov));
        };
        // w 1: the camera rolls (CameraView::up set); 0 keeps the no-roll basis.
        auto up = [](const CameraView& c) { return core::vec4(c.up, glm::dot(c.up, c.up) > 0.0f ? 1.0f : 0.0f); };
        return {pos(camera), dir(camera), lens(camera),
                core::vec4(camera.jitter, previous.jitter),
                pos(previous), dir(previous), lens(previous),
                up(camera), camera.frustum, up(previous), previous.frustum,
                core::vec4(camera.foveation, previous.foveation, 0.0f, 0.0f)};
    }
}
