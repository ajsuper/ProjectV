#pragma once
// The bgfx backend's own header (docs/plans/vulkan-backend.md, D11): handles and formats in bgfx's
// terms, for the files that draw with bgfx directly -- this backend, and the UI and XR code that has a
// bgfx implementation (src/ui/dev/imgui_bgfx.cpp, src/ui/user/render_bgfx.cpp, src/xr/xr.cpp). The
// layering ctest allows bgfx in those files only.
#include <bgfx/bgfx.h>

#include "graphics/gpu/gpu.h"

namespace projv::gpu::bgfxb {
    // A gpu handle's id is bgfx's index; bgfx's invalid index (0xffff) is the handle's INVALID.
    template <typename H>
    inline uint32_t idOf(H h) { return h.idx == bgfx::kInvalidHandle ? Texture::INVALID : uint32_t(h.idx); }
    template <typename Tag>
    inline uint16_t idxOf(Handle<Tag> h) { return h.valid() ? uint16_t(h.id) : bgfx::kInvalidHandle; }

    inline bgfx::TextureHandle     toBgfx(Texture h) { return {idxOf(h)}; }
    inline bgfx::FrameBufferHandle toBgfx(Target h)  { return {idxOf(h)}; }
    inline bgfx::ShaderHandle      toBgfx(Shader h)  { return {idxOf(h)}; }
    inline bgfx::ProgramHandle     toBgfx(Program h) { return {idxOf(h)}; }
    inline bgfx::UniformHandle     toBgfx(Uniform h) { return {idxOf(h)}; }

    inline Texture fromBgfx(bgfx::TextureHandle h)     { return {idOf(h)}; }
    inline Target  fromBgfx(bgfx::FrameBufferHandle h) { return {idOf(h)}; }
    inline Shader  fromBgfx(bgfx::ShaderHandle h)      { return {idOf(h)}; }
    inline Program fromBgfx(bgfx::ProgramHandle h)     { return {idOf(h)}; }
    inline Uniform fromBgfx(bgfx::UniformHandle h)     { return {idOf(h)}; }

    bgfx::TextureFormat::Enum toBgfx(Format format);
    Format fromBgfx(bgfx::TextureFormat::Enum format);
    // TextureFlags as bgfx's texture and sampler flags.
    uint64_t textureFlags(uint32_t flags);
    uint32_t samplerFlags(uint32_t flags);

    // The window's quad, for code that submits its own fullscreen draw.
    void setFullscreenQuad();
}
