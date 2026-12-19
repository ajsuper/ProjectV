// What the user layer's two GPU render interfaces share (render_bgfx.cpp, render_vulkan.cpp): RmlUi's
// filters and gradients as compiled for its shaders (docs/plans/ui.md D20), the blur's kernel, and images
// decoded for documents. Not a public header: only src/ui/user/ includes RmlUi (D2).
#ifndef PROJV_UI_USER_RENDER_COMMON_H
#define PROJV_UI_USER_RENDER_COMMON_H

#include <string>
#include <vector>

#include <RmlUi/Core/DecorationTypes.h>
#include <RmlUi/Core/Dictionary.h>
#include <RmlUi/Core/RenderInterface.h>

namespace projv::ui::user::render {
    // The engine shaders, in the order of the interfaces' Program enums.
    constexpr const char* FRAGMENT_SHADERS[] = {"rmlui", "rmlui_pass", "rmlui_matrix", "rmlui_mask",
                                                "rmlui_blur", "rmlui_shadow", "rmlui_gradient"};

    enum class FilterType { Invalid, Passthrough, Blur, DropShadow, ColorMatrix, MaskImage };
    struct Filter {
        FilterType type = FilterType::Invalid;
        float blendFactor = 1.0f;          // Passthrough (opacity)
        float sigma = 0.0f;                // Blur, DropShadow
        Rml::Vector2f offset{0.0f, 0.0f};  // DropShadow
        Rml::ColourbPremultiplied colour;  // DropShadow
        Rml::Matrix4f matrix = Rml::Matrix4f::Identity();   // ColorMatrix
    };

    // Must match rmlui_gradient.frag.
    enum class GradientFunction { Linear, Radial, Conic, RepeatingLinear, RepeatingRadial, RepeatingConic };
    constexpr int MAX_STOPS = 16;
    struct Shader {
        GradientFunction function = GradientFunction::Linear;
        Rml::Vector2f p{0.0f, 0.0f}, v{0.0f, 0.0f};
        std::vector<float> positions;
        std::vector<Rml::Colourf> colours;   // premultiplied
    };

    // RenderInterface's CompileFilter and CompileShader: null (and logged) for what is not supported.
    Rml::CompiledFilterHandle compileFilter(const Rml::String& name, const Rml::Dictionary& parameters);
    Rml::CompiledShaderHandle compileShader(const Rml::String& name, const Rml::Dictionary& parameters);
    inline const Filter& filterOf(Rml::CompiledFilterHandle h) { return *reinterpret_cast<const Filter*>(h); }
    inline const Shader& shaderOf(Rml::CompiledShaderHandle h) { return *reinterpret_cast<const Shader*>(h); }
    void releaseFilter(Rml::CompiledFilterHandle filter);
    void releaseShader(Rml::CompiledShaderHandle shader);
    // A filter that reads the mask image (SaveLayerAsMaskImage).
    Rml::CompiledFilterHandle maskImageFilter();

    // Blur kernel of seven taps (four distinct weights), downsampled first for a large sigma.
    constexpr int BLUR_WEIGHTS = 4;
    void sigmaToParameters(float desired, int& passLevel, float& sigma);
    void blurWeights(float sigma, float out[BLUR_WEIGHTS]);

    Rml::Colourf toFloat(Rml::ColourbPremultiplied c);

    // An image file as RGBA8, premultiplied (RmlUi draws textures so; files are not). `pixelArt`: its name
    // ends ".pixel" ("pickaxe.pixel.png"), so it is sampled nearest and stays crisp when drawn larger.
    // False (logged) when there is no such file or it is not an image.
    bool loadImage(const std::string& source, Rml::Vector2i& dimensions, std::vector<Rml::byte>& pixels, bool& pixelArt);
}

#endif
