// What the user layer's two GPU render interfaces share (render_common.h).
#include "render_common.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <utility>

#include <RmlUi/Core/DecorationTypes.h>
#include <RmlUi/Core/Dictionary.h>
#include <RmlUi/Core/Log.h>

#include "core/log.h"

// stb_image decodes the documents' images (PNG, TGA, JPEG, BMP...): its code compiled here, static, so a
// program with its own copy of stb_image links beside it.
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_TGA
#define STBI_ONLY_JPEG
#define STBI_ONLY_BMP
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#endif
#include <stb_image.h>
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

namespace projv::ui::user::render {
    Rml::Colourf toFloat(Rml::ColourbPremultiplied c) {
        return Rml::Colourf(c.red / 255.0f, c.green / 255.0f, c.blue / 255.0f, c.alpha / 255.0f);
    }

    void sigmaToParameters(float desired, int& passLevel, float& sigma) {
        constexpr int maxPasses = 10;
        constexpr float maxSinglePassSigma = 3.0f;
        const int scaled = int(desired * (2.0f / maxSinglePassSigma));
        int level = 0;
        while ((1 << (level + 1)) <= scaled) level++;   // floor(log2(scaled)), 0 for scaled < 2
        passLevel = std::clamp(level, 0, maxPasses);
        sigma = std::clamp(desired / float(1 << passLevel), 0.0f, maxSinglePassSigma);
    }

    void blurWeights(float sigma, float out[BLUR_WEIGHTS]) {
        float normalisation = 0.0f;
        for (int i = 0; i < BLUR_WEIGHTS; i++) {
            if (std::abs(sigma) < 0.1f) out[i] = float(i == 0);
            else out[i] = std::exp(-float(i * i) / (2.0f * sigma * sigma)) / (std::sqrt(2.0f * 3.14159265f) * sigma);
            normalisation += (i == 0 ? 1.0f : 2.0f) * out[i];
        }
        for (int i = 0; i < BLUR_WEIGHTS; i++) out[i] /= normalisation;
    }

    Rml::CompiledFilterHandle compileFilter(const Rml::String& name, const Rml::Dictionary& parameters) {
        Filter f;
        if (name == "opacity") {
            f.type = FilterType::Passthrough;
            f.blendFactor = Rml::Get(parameters, "value", 1.0f);
        } else if (name == "blur") {
            f.type = FilterType::Blur;
            f.sigma = Rml::Get(parameters, "sigma", 1.0f);
        } else if (name == "drop-shadow") {
            f.type = FilterType::DropShadow;
            f.sigma = Rml::Get(parameters, "sigma", 0.0f);
            f.colour = Rml::Get(parameters, "color", Rml::Colourb()).ToPremultiplied();
            f.offset = Rml::Get(parameters, "offset", Rml::Vector2f(0.0f));
        } else if (name == "brightness") {
            f.type = FilterType::ColorMatrix;
            const float value = Rml::Get(parameters, "value", 1.0f);
            f.matrix = Rml::Matrix4f::Diag(value, value, value, 1.0f);
        } else if (name == "contrast") {
            f.type = FilterType::ColorMatrix;
            const float value = Rml::Get(parameters, "value", 1.0f);
            const float grey = 0.5f - 0.5f * value;
            f.matrix = Rml::Matrix4f::Diag(value, value, value, 1.0f);
            f.matrix.SetColumn(3, Rml::Vector4f(grey, grey, grey, 1.0f));
        } else if (name == "invert") {
            f.type = FilterType::ColorMatrix;
            const float value = std::clamp(Rml::Get(parameters, "value", 1.0f), 0.0f, 1.0f);
            const float inverted = 1.0f - 2.0f * value;
            f.matrix = Rml::Matrix4f::Diag(inverted, inverted, inverted, 1.0f);
            f.matrix.SetColumn(3, Rml::Vector4f(value, value, value, 1.0f));
        } else if (name == "grayscale") {
            f.type = FilterType::ColorMatrix;
            const float value = Rml::Get(parameters, "value", 1.0f), rev = 1.0f - value;
            const Rml::Vector3f g = value * Rml::Vector3f(0.2126f, 0.7152f, 0.0722f);
            f.matrix = Rml::Matrix4f::FromRows({g.x + rev, g.y, g.z, 0.0f}, {g.x, g.y + rev, g.z, 0.0f},
                                               {g.x, g.y, g.z + rev, 0.0f}, {0.0f, 0.0f, 0.0f, 1.0f});
        } else if (name == "sepia") {
            f.type = FilterType::ColorMatrix;
            const float value = Rml::Get(parameters, "value", 1.0f), rev = 1.0f - value;
            const Rml::Vector3f r = value * Rml::Vector3f(0.393f, 0.769f, 0.189f);
            const Rml::Vector3f g = value * Rml::Vector3f(0.349f, 0.686f, 0.168f);
            const Rml::Vector3f b = value * Rml::Vector3f(0.272f, 0.534f, 0.131f);
            f.matrix = Rml::Matrix4f::FromRows({r.x + rev, r.y, r.z, 0.0f}, {g.x, g.y + rev, g.z, 0.0f},
                                               {b.x, b.y, b.z + rev, 0.0f}, {0.0f, 0.0f, 0.0f, 1.0f});
        } else if (name == "hue-rotate") {
            // https://www.w3.org/TR/filter-effects-1/#attr-valuedef-type-huerotate
            f.type = FilterType::ColorMatrix;
            const float value = Rml::Get(parameters, "value", 1.0f);
            const float s = std::sin(value), c = std::cos(value);
            f.matrix = Rml::Matrix4f::FromRows(
                {0.213f + 0.787f * c - 0.213f * s, 0.715f - 0.715f * c - 0.715f * s, 0.072f - 0.072f * c + 0.928f * s, 0.0f},
                {0.213f - 0.213f * c + 0.143f * s, 0.715f + 0.285f * c + 0.140f * s, 0.072f - 0.072f * c - 0.283f * s, 0.0f},
                {0.213f - 0.213f * c - 0.787f * s, 0.715f - 0.715f * c + 0.715f * s, 0.072f + 0.928f * c + 0.072f * s, 0.0f},
                {0.0f, 0.0f, 0.0f, 1.0f});
        } else if (name == "saturate") {
            f.type = FilterType::ColorMatrix;
            const float value = Rml::Get(parameters, "value", 1.0f);
            f.matrix = Rml::Matrix4f::FromRows(
                {0.213f + 0.787f * value, 0.715f - 0.715f * value, 0.072f - 0.072f * value, 0.0f},
                {0.213f - 0.213f * value, 0.715f + 0.285f * value, 0.072f - 0.072f * value, 0.0f},
                {0.213f - 0.213f * value, 0.715f - 0.715f * value, 0.072f + 0.928f * value, 0.0f},
                {0.0f, 0.0f, 0.0f, 1.0f});
        }
        if (f.type == FilterType::Invalid) {
            Rml::Log::Message(Rml::Log::LT_WARNING, "Unsupported filter type '%s'.", name.c_str());
            return 0;
        }
        return reinterpret_cast<Rml::CompiledFilterHandle>(new Filter(f));
    }

    Rml::CompiledFilterHandle maskImageFilter() {
        Filter* filter = new Filter;
        filter->type = FilterType::MaskImage;
        return reinterpret_cast<Rml::CompiledFilterHandle>(filter);
    }

    void releaseFilter(Rml::CompiledFilterHandle filter) { delete reinterpret_cast<Filter*>(filter); }

    Rml::CompiledShaderHandle compileShader(const Rml::String& name, const Rml::Dictionary& parameters) {
        Shader s;
        const bool repeating = Rml::Get(parameters, "repeating", false);
        if (name == "linear-gradient") {
            s.function = repeating ? GradientFunction::RepeatingLinear : GradientFunction::Linear;
            s.p = Rml::Get(parameters, "p0", Rml::Vector2f(0.0f));
            s.v = Rml::Get(parameters, "p1", Rml::Vector2f(0.0f)) - s.p;
        } else if (name == "radial-gradient") {
            s.function = repeating ? GradientFunction::RepeatingRadial : GradientFunction::Radial;
            s.p = Rml::Get(parameters, "center", Rml::Vector2f(0.0f));
            s.v = Rml::Vector2f(1.0f) / Rml::Get(parameters, "radius", Rml::Vector2f(1.0f));
        } else if (name == "conic-gradient") {
            s.function = repeating ? GradientFunction::RepeatingConic : GradientFunction::Conic;
            s.p = Rml::Get(parameters, "center", Rml::Vector2f(0.0f));
            const float angle = Rml::Get(parameters, "angle", 0.0f);
            s.v = {std::cos(angle), std::sin(angle)};
        } else {
            Rml::Log::Message(Rml::Log::LT_WARNING, "Unsupported shader type '%s'.", name.c_str());
            return 0;
        }
        auto it = parameters.find("color_stop_list");
        if (it == parameters.end() || it->second.GetType() != Rml::Variant::COLORSTOPLIST) return 0;
        const Rml::ColorStopList& stops = it->second.GetReference<Rml::ColorStopList>();
        for (size_t i = 0; i < stops.size() && i < size_t(MAX_STOPS); i++) {
            s.positions.push_back(stops[i].position.number);
            s.colours.push_back(toFloat(stops[i].color));
        }
        return reinterpret_cast<Rml::CompiledShaderHandle>(new Shader(std::move(s)));
    }

    void releaseShader(Rml::CompiledShaderHandle shader) { delete reinterpret_cast<Shader*>(shader); }

    bool loadImage(const std::string& source, Rml::Vector2i& dimensions, std::vector<Rml::byte>& pixels, bool& pixelArt) {
        std::ifstream file(source, std::ios::binary);
        if (!file) {
            core::warn("ui: no image at '{}'", source);
            return false;
        }
        std::vector<char> bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        int width = 0, height = 0, channels = 0;
        stbi_uc* image = stbi_load_from_memory(reinterpret_cast<const stbi_uc*>(bytes.data()), int(bytes.size()), &width,
                                               &height, &channels, 4);
        if (!image) {
            core::warn("ui: '{}' is not an image the UI can read ({})", source, stbi_failure_reason());
            return false;
        }
        pixels.assign(image, image + size_t(width) * height * 4);
        stbi_image_free(image);
        for (size_t i = 0; i < pixels.size(); i += 4) {
            const unsigned a = pixels[i + 3];
            for (int c = 0; c < 3; c++) pixels[i + c] = Rml::byte((pixels[i + c] * a + 127) / 255);
        }
        dimensions = {width, height};
        const std::string stem = std::filesystem::path(source).stem().string();
        pixelArt = stem.size() >= 6 && stem.compare(stem.size() - 6, 6, ".pixel") == 0;
        return true;
    }
}
