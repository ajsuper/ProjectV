// projv_glslc: a shader compiled to SPIR-V for the Vulkan backend (docs/plans/vulkan-backend.md, D4).
// The shaders are GLSL 4.50 with the engine's compat header (pjv_compat.glsl: bgfx's spellings, mul(),
// SAMPLER2D, ...), their inputs and outputs declared with locations (V7 ported them once from bgfx's
// $input/$output). glslang's relaxed Vulkan rules gather every loose uniform into one block: binding 0 in
// a vertex shader, 1 in a fragment or compute shader (docs/plans/compute-passes.md). A compute shader is
// compiled with PJV_STAGE_COMPUTE defined.
//
//   projv_glslc -f shader.frag -o shader.spv --type v|f|c [-i dir]... [--define A;B=1] [--header symbol]
//   projv_glslc --reflect shader.spv      the interface, one line each, sorted

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#if __has_include(<SPIRV/GlslangToSpv.h>)   // glslang's source tree (external/glslang)
#include <SPIRV/GlslangToSpv.h>
#include <SPIRV/Logger.h>
#else                                        // an installed glslang (vcpkg's)
#include <glslang/SPIRV/GlslangToSpv.h>
#include <glslang/SPIRV/Logger.h>
#endif
#include <glslang/Public/ResourceLimits.h>
#include <glslang/Public/ShaderLang.h>

#include "spirv_reflect.h"

namespace fs = std::filesystem;

namespace {
    std::optional<std::string> readText(const fs::path& path) {
        std::ifstream in(path, std::ios::binary);
        if (!in) return std::nullopt;
        std::ostringstream s;
        s << in.rdbuf();
        return s.str();
    }

    std::vector<std::string> splitList(const std::string& text, char by) {
        std::vector<std::string> out;
        std::string item;
        std::istringstream s(text);
        while (std::getline(s, item, by)) {
            item.erase(0, item.find_first_not_of(" \t\r"));
            item.erase(item.find_last_not_of(" \t\r") + 1);
            if (!item.empty()) out.push_back(item);
        }
        return out;
    }

    // ---- options ----------------------------------------------------------------------------------
    struct Options {
        fs::path input, output;
        std::vector<fs::path> includeDirs;
        std::vector<std::string> defines;
        std::string header;
        bool fragment = false;
        bool compute = false;
    };

    const std::regex includeLine(R"(^\s*#\s*include\s*([<"])([^>"]+)[>"])");

    // An #include as the shaders write it: "x" beside the including file first, then the include
    // directories.
    std::optional<fs::path> resolveInclude(const std::string& name, bool local, const fs::path& from,
                                           const std::vector<fs::path>& dirs) {
        const std::string& wanted = name;
        if (local && fs::exists(from.parent_path() / wanted)) return fs::absolute(from.parent_path() / wanted);
        for (const fs::path& dir : dirs)
            if (fs::exists(dir / wanted)) return fs::absolute(dir / wanted);
        if (!local && fs::exists(from.parent_path() / wanted)) return fs::absolute(from.parent_path() / wanted);
        return std::nullopt;
    }

    // ---- glslang ----------------------------------------------------------------------------------
    class Includer : public glslang::TShader::Includer {
    public:
        Includer(fs::path main, std::vector<fs::path> dirs) : dirs_(std::move(dirs)) { stack_.push_back(std::move(main)); }

        IncludeResult* includeSystem(const char* name, const char* from, size_t depth) override {
            return include(name, from, depth, false);
        }
        IncludeResult* includeLocal(const char* name, const char* from, size_t depth) override {
            return include(name, from, depth, true);
        }
        void releaseInclude(IncludeResult* result) override {
            if (result == nullptr) return;
            delete static_cast<std::string*>(result->userData);
            delete result;
        }

    private:
        IncludeResult* include(const char* name, const char* from, size_t, bool local) {
            const fs::path includer = from != nullptr && *from != '\0' ? fs::path(from) : stack_.front();
            std::optional<fs::path> path = resolveInclude(name, local, includer, dirs_);
            if (!path) return nullptr;
            std::optional<std::string> text = readText(*path);
            if (!text) return nullptr;
            auto* data = new std::string(std::move(*text));
            return new IncludeResult(path->string(), data->data(), data->size(), data);
        }
        std::vector<fs::path> dirs_;
        std::vector<fs::path> stack_;
    };

    // `rtCores`: the variant for a device with ray queries (docs/plans/ray-queries.md): GL_EXT_ray_query on and
    // PJV_RT_CORES_COMPILED defined, so pjv_scene.sc compiles the hardware walk. `asksRtCores`, when given, is set
    // to whether the shader calls pjvQueryRTCores (its preprocessed text names it past the library's definition).
    bool compile(const Options& o, const std::string& source, std::vector<uint32_t>& spirv, bool rtCores = false,
                 bool* asksRtCores = nullptr) {
        const EShLanguage stage = o.compute ? EShLangCompute : o.fragment ? EShLangFragment : EShLangVertex;
        glslang::TShader shader(stage);
        // GLSL 4.50, or 4.60 for a shader asking for ray queries, which need it.
        const bool rayQuery = rtCores || source.find("GL_EXT_ray_query") != std::string::npos;
        std::string preamble = std::string(rayQuery ? "#version 460\n" : "#version 450\n") +
                               "#extension GL_GOOGLE_include_directive : require\n"
                               "#extension GL_GOOGLE_cpp_style_line_directive : require\n";
        if (rtCores) preamble += "#extension GL_EXT_ray_query : require\n#define PJV_RT_CORES_COMPILED 1\n";
        if (o.compute) preamble += "#define PJV_STAGE_COMPUTE 1\n";
        for (const std::string& d : o.defines) {
            const size_t eq = d.find('=');
            preamble += "#define " + (eq == std::string::npos ? d : d.substr(0, eq) + " " + d.substr(eq + 1)) + "\n";
        }
        preamble += "#line 1 \"" + o.input.generic_string() + "\"\n";
        const std::string text = preamble + source;
        const char* strings[] = {text.c_str()};
        const int lengths[] = {int(text.size())};
        const std::string fileName = o.input.string();
        const char* names[] = {fileName.c_str()};
        shader.setStringsWithLengthsAndNames(strings, lengths, names, 1);
        shader.setEntryPoint("main");
        shader.setEnvInput(glslang::EShSourceGlsl, stage, glslang::EShClientVulkan, 100);
        shader.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_3);
        shader.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_6);
        shader.setEnvInputVulkanRulesRelaxed();
        shader.setGlobalUniformBlockName("pjv_uniforms");
        shader.setGlobalUniformSet(0);
        shader.setGlobalUniformBinding(o.fragment || o.compute ? 1 : 0);
        const EShMessages messages = EShMessages(EShMsgDefault | EShMsgSpvRules | EShMsgVulkanRules);
        if (asksRtCores != nullptr) {
            glslang::TShader probe(stage);
            probe.setStringsWithLengthsAndNames(strings, lengths, names, 1);
            probe.setEntryPoint("main");
            probe.setEnvInput(glslang::EShSourceGlsl, stage, glslang::EShClientVulkan, 100);
            probe.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_3);
            probe.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_6);
            probe.setEnvInputVulkanRulesRelaxed();
            Includer probeIncludes(fs::absolute(o.input), o.includeDirs);
            std::string text;
            size_t mentions = 0;
            if (probe.preprocess(GetDefaultResources(), rayQuery ? 460 : 450, ECoreProfile, false, false, messages, &text, probeIncludes))
                for (size_t at = text.find("pjvQueryRTCores"); at != std::string::npos; at = text.find("pjvQueryRTCores", at + 1)) mentions++;
            *asksRtCores = mentions >= 2;
        }
        Includer includer(fs::absolute(o.input), o.includeDirs);
        if (!shader.parse(GetDefaultResources(), rayQuery ? 460 : 450, ECoreProfile, false, false, messages, includer)) {
            std::fprintf(stderr, "%s\n%s", shader.getInfoLog(), shader.getInfoDebugLog());
            return false;
        }
        glslang::TProgram program;
        program.addShader(&shader);
        if (!program.link(messages)) {
            std::fprintf(stderr, "%s\n%s", program.getInfoLog(), program.getInfoDebugLog());
            return false;
        }
        glslang::SpvOptions options;
        options.validate = true;
        spv::SpvBuildLogger logger;
        glslang::GlslangToSpv(*program.getIntermediate(stage), spirv, &logger, &options);
        if (const std::string log = logger.getAllMessages(); !log.empty()) std::fprintf(stderr, "%s", log.c_str());
        return !spirv.empty();
    }

    bool writeOutput(const Options& o, const std::vector<uint32_t>& spirv) {
        // Written whole or not at all: a half-written file must not look up to date to the build.
        const fs::path temporary = fs::path(o.output.string() + ".tmp");
        {
            std::ofstream out(temporary, std::ios::binary);
            if (!out) return false;
            if (o.header.empty()) {
                out.write(reinterpret_cast<const char*>(spirv.data()), std::streamsize(spirv.size() * 4));
            } else {
                const auto* bytes = reinterpret_cast<const uint8_t*>(spirv.data());
                const size_t size = spirv.size() * 4;
                out << "static const uint8_t " << o.header << "[" << size << "] =\n{\n";
                char hex[8];
                for (size_t i = 0; i < size; i++) {
                    std::snprintf(hex, sizeof(hex), "0x%02x,", bytes[i]);
                    out << (i % 16 == 0 ? "\t" : " ") << hex << (i % 16 == 15 || i + 1 == size ? "\n" : "");
                }
                out << "};\n";
            }
            if (!out) return false;
        }
        std::error_code ec;
        fs::rename(temporary, o.output, ec);
        return !ec;
    }

    // ---- --reflect --------------------------------------------------------------------------------
    // One line per uniform the shader reads ("uniform name type count"), per sampler ("sampler name
    // stage"), storage image ("image name slot"), storage buffer ("buffer name slot") and vertex input
    // ("attribute name"), sorted.
    bool reflectSpv(const std::vector<uint8_t>& b, std::vector<std::string>& lines) {
        SpvReflectShaderModule module;
        if (spvReflectCreateShaderModule(b.size(), b.data(), &module) != SPV_REFLECT_RESULT_SUCCESS) return false;
        uint32_t n = 0;
        spvReflectEnumerateDescriptorBindings(&module, &n, nullptr);
        std::vector<SpvReflectDescriptorBinding*> bindings(n);
        spvReflectEnumerateDescriptorBindings(&module, &n, bindings.data());
        for (const SpvReflectDescriptorBinding* d : bindings) {
            if (d->descriptor_type == SPV_REFLECT_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) {
                if (d->accessed) lines.push_back(std::string("sampler ") + d->name + " " + std::to_string(int(d->binding) - 2));
            } else if (d->descriptor_type == SPV_REFLECT_DESCRIPTOR_TYPE_UNIFORM_BUFFER) {
                for (uint32_t m = 0; m < d->block.member_count; m++) {
                    const SpvReflectBlockVariable& v = d->block.members[m];
                    if (v.flags & SPV_REFLECT_VARIABLE_FLAGS_UNUSED) continue;
                    const char* type = v.numeric.matrix.column_count == 4 ? "mat4"
                                     : v.numeric.matrix.column_count == 3 ? "mat3" : "vec4";
                    const uint32_t count = v.array.dims_count > 0 ? v.array.dims[0] : 1;
                    lines.push_back(std::string("uniform ") + v.name + " " + type + " " + std::to_string(count));
                }
            } else if (d->descriptor_type == SPV_REFLECT_DESCRIPTOR_TYPE_STORAGE_IMAGE) {
                lines.push_back(std::string("image ") + d->name + " " + std::to_string(int(d->binding) - 18));
            } else if (d->descriptor_type == SPV_REFLECT_DESCRIPTOR_TYPE_STORAGE_BUFFER) {
                lines.push_back(std::string("buffer ") + d->name + " " + std::to_string(int(d->binding) - 26));
            } else {
                lines.push_back(std::string("other ") + d->name);
            }
        }
        if (module.shader_stage == SPV_REFLECT_SHADER_STAGE_VERTEX_BIT) {
            spvReflectEnumerateInputVariables(&module, &n, nullptr);
            std::vector<SpvReflectInterfaceVariable*> inputs(n);
            spvReflectEnumerateInputVariables(&module, &n, inputs.data());
            for (const SpvReflectInterfaceVariable* v : inputs)
                if (!(v->decoration_flags & SPV_REFLECT_DECORATION_BUILT_IN)) lines.push_back(std::string("attribute ") + v->name);
        }
        spvReflectDestroyShaderModule(&module);
        return true;
    }

    int reflect(const fs::path& path) {
        std::ifstream in(path, std::ios::binary);
        std::vector<uint8_t> b((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        std::vector<std::string> lines;
        uint32_t magic = 0;
        if (b.size() >= 4) std::memcpy(&magic, b.data(), 4);
        const bool ok = magic == 0x07230203u && reflectSpv(b, lines);
        if (!ok) {
            std::fprintf(stderr, "projv_glslc: cannot read %s\n", path.string().c_str());
            return 1;
        }
        std::sort(lines.begin(), lines.end());
        for (const std::string& l : lines) std::printf("%s\n", l.c_str());
        return 0;
    }
}

int main(int argc, char** argv) {
    Options o;
    std::string type;
    for (int i = 1; i < argc; i++) {
        const std::string a = argv[i];
        auto value = [&]() -> std::string {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "projv_glslc: %s needs a value\n", a.c_str());
                std::exit(2);
            }
            return argv[++i];
        };
        if (a == "--reflect") return reflect(value());
        else if (a == "-f") o.input = value();
        else if (a == "-o") o.output = value();
        else if (a == "--type") type = value();
        else if (a == "-i") o.includeDirs.push_back(value());
        else if (a == "--define") for (const std::string& d : splitList(value(), ';')) o.defines.push_back(d);
        else if (a == "--header") o.header = value();
        else {
            std::fprintf(stderr, "projv_glslc: unknown argument %s\n", a.c_str());
            return 2;
        }
    }
    if (o.input.empty() || o.output.empty() || (type != "v" && type != "f" && type != "c")) {
        std::fprintf(stderr, "usage: projv_glslc -f shader -o out.spv --type v|f|c [-i dir]... [--define A;B=1] [--header symbol]\n"
                             "       projv_glslc --reflect shader.spv\n");
        return 2;
    }
    o.fragment = type == "f";
    o.compute = type == "c";
    const std::optional<std::string> source = readText(o.input);
    if (!source) {
        std::fprintf(stderr, "projv_glslc: cannot read %s\n", o.input.string().c_str());
        return 1;
    }

    glslang::InitializeProcess();
    std::vector<uint32_t> spirv, rtSpirv;
    bool asksRtCores = false;
    bool compiled = compile(o, *source, spirv, false, o.header.empty() ? &asksRtCores : nullptr);
    // A shader calling pjvQueryRTCores gets a second file beside the first, <name>.rt.spv, the hardware walk
    // compiled in; the loader takes it where the device has ray queries. Gone again when the call is.
    Options rt = o;
    rt.output = fs::path(o.output).replace_extension(".rt.spv");
    if (compiled && asksRtCores) compiled = compile(o, *source, rtSpirv, true);
    glslang::FinalizeProcess();
    if (!compiled) return 1;
    if (!writeOutput(o, spirv) || (asksRtCores && !writeOutput(rt, rtSpirv))) {
        std::fprintf(stderr, "projv_glslc: cannot write %s\n", o.output.string().c_str());
        return 1;
    }
    if (!asksRtCores && o.header.empty()) {
        std::error_code ec;
        fs::remove(rt.output, ec);
    }
    return 0;
}
