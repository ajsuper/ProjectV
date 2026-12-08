#ifndef PROJV_CAMERA_VIEW_H
#define PROJV_CAMERA_VIEW_H

#include "core/math.h"

namespace projv {
    /**
     * Where a renderer looks from, and how it projects. Set on a renderer with graphics::setCamera;
     * the renderer driver uploads it, and the view that renderer last drew from as the previous frame,
     * before every pass (pjv_engine.sc's pjvCamera* uniforms, read through pjv_camera.sc).
     *
     * The basis is derived from `forward` alone, with no roll: right = forward x worldUp, where
     * worldUp is +y, or +z when forward is within 0.999 of vertical (graphics::cameraBasis).
     * Plan: docs/plans/shader-library.md, D4.
     */
    struct CameraView {
        core::vec3 position{0.0f, 0.0f, 0.0f};
        core::vec3 forward{0.0f, 0.0f, 1.0f};   ///< Need not be unit length.
        float verticalFovDegrees = 60.0f;       ///< Perspective only.
        float orthographicHeight = 0.0f;        ///< World units the image spans vertically; 0 is perspective.
        float orthographicBackoff = 0.0f;       ///< Orthographic rays start this far behind position.
        float nearPlane = 0.05f;
        float farPlane = 10000.0f;
        core::vec2 jitter{0.0f, 0.0f};          ///< Sub-pixel offset of this frame's samples, in pixels.

        /**
         * The image's up, for a camera that rolls (a headset eye): the basis is then forward, right =
         * forward x up, and up re-orthogonalised. Zero (the default) keeps the no-roll basis above.
         * Perspective only.
         */
        core::vec3 up{0.0f, 0.0f, 0.0f};

        /**
         * An off-centre perspective, as a headset eye has: the tangents of the angles from forward to
         * the image's left, right, top and bottom edges (left and bottom negative; OpenXR's XrFovf, as
         * tangents). All zero (the default) is the centred frustum verticalFovDegrees and the image's
         * aspect make. Perspective only.
         */
        core::vec4 frustum{0.0f, 0.0f, 0.0f, 0.0f};

        /**
         * Foveation, with an off-centre frustum (a headset eye's): the image's coordinate along each axis is
         * atan(k * tangent), normalised across the frustum, instead of the tangent -- its pixels dense round the
         * forward axis and sparse toward the edges (k = 1: half as dense 45 degrees out). Undone on the way to
         * the display (xr/'s output pass). 0 (the default): an ordinary image, even in the tangent.
         */
        float foveation = 0.0f;
    };

    /**
     * How many vec4 camera uniforms the driver uploads (pjv_engine.sc): pjvCameraPos, pjvCameraDir,
     * pjvCameraLens, pjvCameraJitter, pjvPrevCameraPos, pjvPrevCameraDir, pjvPrevCameraLens,
     * pjvCameraUp, pjvCameraFrustum, pjvPrevCameraUp, pjvPrevCameraFrustum, pjvCameraFoveation.
     */
    inline constexpr int CAMERA_UNIFORM_COUNT = 12;
}

#endif
