// projv_glslc: a shader in bgfx's dialect, compiled for the Vulkan backend (docs/plans/vulkan-backend.md,
// D4, V2.1). The port is made in memory, each time, so the bgfx build keeps reading the same sources
// until V7, when --port writes what is then committed:
//
//   - `$input` / `$output` become `in` / `out` declarations, typed and qualified by varying.def.sc, at
//     locations taken from their semantic (COLORn: n, TEXCOORDn: 4 + n; attributes have their own
//     table), so two stages agree whichever varying.def.sc declared them;
//   - gl_FragColor and gl_FragData[n] become `layout(location = n) out vec4` outputs;
//   - `#include <bgfx_shader.sh>` reaches pjv_compat.glsl;
//   - the bgfx uniforms a shader names (u_viewProj, ...) are declared, and glslang's relaxed Vulkan
//     rules gather every loose uniform into one block: binding 0 in a vertex shader, 1 in a fragment.
//
//   projv_glslc -f shader.frag -o shader.spv --type f [--varyingdef file] [-i dir]... [--define A;B=1]
//               [--header symbol] [--port ported.glsl]
//   projv_glslc --reflect shader.spv|shader.bin      the interface, one line each, sorted (V2's check)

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

#include <SPIRV/GlslangToSpv.h>
#include <SPIRV/Logger.h>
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

    // ---- varying.def.sc ---------------------------------------------------------------------------
    struct Varying {
        std::string qualifiers, type, name, semantic;
    };

    std::map<std::string, Varying> readVaryings(const std::string& text) {
        std::map<std::string, Varying> out;
        static const std::regex line(
            R"(^\s*((?:(?:flat|smooth|noperspective|centroid)\s+)*)(\w+)\s+(\w+)\s*:\s*(\w+))");
        std::istringstream s(text);
        std::string l;
        while (std::getline(s, l)) {
            std::smatch m;
            if (!std::regex_search(l, m, line)) continue;
            out[m[3]] = {m[1], m[2], m[3], m[4]};
        }
        return out;
    }

    // Where a semantic goes. Varyings: COLOR0-3 at 0-3, TEXCOORD0-9 at 4-13. Attributes: their own table
    // (the backend binds a vertex attribute by name, so only uniqueness matters).
    int semanticIndex(const std::string& semantic, const char* base) {
        const size_t n = std::strlen(base);
        if (semantic.compare(0, n, base) != 0) return -1;
        const std::string digits = semantic.substr(n);
        return digits.empty() ? 0 : std::atoi(digits.c_str());
    }

    int varyingLocation(const std::string& semantic) {
        if (int i = semanticIndex(semantic, "COLOR"); i >= 0) return i;
        if (int i = semanticIndex(semantic, "TEXCOORD"); i >= 0) return 4 + i;
        return -1;
    }

    int attributeLocation(const std::string& semantic) {
        if (semantic == "POSITION") return 0;
        if (semanticIndex(semantic, "NORMAL") >= 0) return 1;
        if (semanticIndex(semantic, "TANGENT") >= 0) return 2;
        if (semanticIndex(semantic, "BITANGENT") >= 0) return 3;
        if (int i = semanticIndex(semantic, "COLOR"); i >= 0) return 4 + i;
        if (semanticIndex(semantic, "BLENDINDICES") >= 0) return 8;
        if (semanticIndex(semantic, "BLENDWEIGHT") >= 0) return 9;
        if (int i = semanticIndex(semantic, "TEXCOORD"); i >= 0) return 10 + i;
        return -1;
    }

    // ---- the port ---------------------------------------------------------------------------------
    struct Options {
        fs::path input, output, varyingDef, port;
        std::vector<fs::path> includeDirs;
        std::vector<std::string> defines;
        std::string header;
        bool fragment = false;
    };

    const std::regex includeLine(R"(^\s*#\s*include\s*([<"])([^>"]+)[>"])");

    // An #include as the shaders write it: "x" beside the including file first, then the include
    // directories; bgfx_shader.sh is pjv_compat.glsl.
    std::optional<fs::path> resolveInclude(const std::string& name, bool local, const fs::path& from,
                                           const std::vector<fs::path>& dirs) {
        const std::string wanted = name == "bgfx_shader.sh" ? "pjv_compat.glsl" : name;
        if (local && fs::exists(from.parent_path() / wanted)) return fs::absolute(from.parent_path() / wanted);
        for (const fs::path& dir : dirs)
            if (fs::exists(dir / wanted)) return fs::absolute(dir / wanted);
        if (!local && fs::exists(from.parent_path() / wanted)) return fs::absolute(from.parent_path() / wanted);
        return std::nullopt;
    }

    // A file's `$input` / `$output` lines: their names added to `inputs` / `outputs` (once each, in order),
    // and the text returned with the lines blank, so the line numbers hold. A variant that includes a
    // sibling shader (the scene editor's albedo_lean.frag) declares its stage's varyings through it.
    std::string takeDollars(const std::string& text, std::vector<std::string>* inputs, std::vector<std::string>* outputs) {
        static const std::regex dollar(R"(^\s*\$(input|output)\s+(.*)$)");
        std::istringstream lines(text);
        std::string l, out;
        while (std::getline(lines, l)) {
            std::smatch m;
            if (!std::regex_match(l, m, dollar)) {
                out += l + "\n";
                continue;
            }
            std::string list = m[2];
            if (size_t c = list.find("//"); c != std::string::npos) list.resize(c);
            std::vector<std::string>* into = m[1] == "input" ? inputs : outputs;
            if (into != nullptr)
                for (const std::string& name : splitList(list, ','))
                    if (std::find(into->begin(), into->end(), name) == into->end()) into->push_back(name);
            out += "\n";
        }
        return out;
    }

    // The token rewrite every file gets: the fragment outputs by the names projv_glslc declares.
    std::string rewriteOutputs(std::string text) {
        static const std::regex fragData(R"(\bgl_FragData\b)"), fragColor(R"(\bgl_FragColor\b)");
        text = std::regex_replace(text, fragData, "pjv_FragData");
        return std::regex_replace(text, fragColor, "pjv_FragColor");
    }

    // What a shader and everything it includes uses, read once ahead of the compile (a file under an
    // #if not taken counts too: an output or uniform too many costs nothing).
    struct Scan {
        int fragData = 0;   // outputs gl_FragData[0 .. fragData-1]
        bool fragColor = false;
        std::set<std::string> predefined;
        std::vector<std::string> inputs, outputs;   // $input / $output, the shader's and its includes'
    };

    const std::vector<std::pair<std::string, std::string>> PREDEFINED = {
        {"u_viewRect", "vec4"}, {"u_viewTexel", "vec4"},   {"u_view", "mat4"},
        {"u_invView", "mat4"},  {"u_proj", "mat4"},        {"u_invProj", "mat4"},
        {"u_viewProj", "mat4"}, {"u_invViewProj", "mat4"}, {"u_model[32]", "mat4"},
        {"u_modelView", "mat4"}, {"u_modelViewProj", "mat4"}, {"u_alphaRef4", "vec4"},
    };

    void scan(const fs::path& file, const std::vector<fs::path>& dirs, Scan& out, std::set<fs::path>& seen) {
        if (!seen.insert(fs::absolute(file)).second) return;
        std::optional<std::string> text = readText(file);
        if (!text) return;
        takeDollars(*text, &out.inputs, &out.outputs);
        static const std::regex fragData(R"(\bgl_FragData\s*\[\s*(\d+)\s*\])");
        for (std::sregex_iterator it(text->begin(), text->end(), fragData), end; it != end; ++it)
            out.fragData = std::max(out.fragData, std::stoi((*it)[1]) + 1);
        if (std::regex_search(*text, std::regex(R"(\bgl_FragData\b)")) && out.fragData == 0) out.fragData = 8;
        if (std::regex_search(*text, std::regex(R"(\bgl_FragColor\b)"))) out.fragColor = true;
        for (const auto& [decl, type] : PREDEFINED) {
            const std::string name = decl.substr(0, decl.find('['));
            if (std::regex_search(*text, std::regex("\\b" + name + "\\b"))) out.predefined.insert(name);
        }
        std::istringstream lines(*text);
        std::string l;
        while (std::getline(lines, l)) {
            std::smatch m;
            if (!std::regex_search(l, m, includeLine)) continue;
            if (std::optional<fs::path> p = resolveInclude(m[2], m[1] == "\"", file, dirs)) scan(*p, dirs, out, seen);
        }
    }

    struct Ported {
        std::string preamble;   // declarations ahead of the source
        std::string body;       // the source, its $input/$output lines blanked
    };

    std::optional<Ported> port(const Options& o, std::string& error) {
        std::optional<std::string> source = readText(o.input);
        if (!source) {
            error = "cannot read " + o.input.string();
            return std::nullopt;
        }
        std::optional<std::string> defText = readText(o.varyingDef);
        if (!defText) {
            error = "cannot read " + o.varyingDef.string();
            return std::nullopt;
        }
        const std::map<std::string, Varying> varyings = readVaryings(*defText);

        Scan s;
        std::set<fs::path> seen;
        scan(o.input, o.includeDirs, s, seen);
        const std::vector<std::string>& inputs = s.inputs;
        const std::vector<std::string>& outputs = s.outputs;
        const std::string body = takeDollars(*source, nullptr, nullptr);

        std::string p;
        p += o.fragment ? "#define BGFX_SHADER_TYPE_FRAGMENT 1\n" : "#define BGFX_SHADER_TYPE_VERTEX 1\n";
        for (const std::string& d : o.defines) {
            const size_t eq = d.find('=');
            p += "#define " + (eq == std::string::npos ? d : d.substr(0, eq) + " " + d.substr(eq + 1)) + "\n";
        }
        auto declare = [&](const std::string& name, const char* direction, bool attribute) -> bool {
            auto it = varyings.find(name);
            if (it == varyings.end()) {
                error = name + " is not in " + o.varyingDef.string();
                return false;
            }
            const Varying& v = it->second;
            const int location = attribute ? attributeLocation(v.semantic) : varyingLocation(v.semantic);
            if (location < 0) {
                error = name + ": no location for semantic " + v.semantic;
                return false;
            }
            p += "layout(location = " + std::to_string(location) + ") " + (attribute ? "" : v.qualifiers) + direction + " " +
                 v.type + " " + v.name + ";\n";
            return true;
        };
        for (const std::string& name : inputs)
            if (!declare(name, "in", !o.fragment)) return std::nullopt;
        for (const std::string& name : outputs)
            if (!declare(name, "out", false)) return std::nullopt;
        if (o.fragment) {
            if (s.fragData > 0) {
                p += "layout(location = 0) out vec4 pjv_FragData[" + std::to_string(s.fragData) + "];\n";
                if (s.fragColor) p += "#define pjv_FragColor pjv_FragData[0]\n";
            } else if (s.fragColor) {
                p += "layout(location = 0) out vec4 pjv_FragColor;\n";
            }
        }
        for (const auto& [decl, type] : PREDEFINED)
            if (s.predefined.contains(decl.substr(0, decl.find('[')))) p += "uniform " + type + " " + decl + ";\n";
        return Ported{p, rewriteOutputs(body)};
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
            auto* data = new std::string(rewriteOutputs(takeDollars(*text, nullptr, nullptr)));
            return new IncludeResult(path->string(), data->data(), data->size(), data);
        }
        std::vector<fs::path> dirs_;
        std::vector<fs::path> stack_;
    };

    bool compile(const Options& o, const Ported& ported, std::vector<uint32_t>& spirv) {
        const EShLanguage stage = o.fragment ? EShLangFragment : EShLangVertex;
        glslang::TShader shader(stage);
        const std::string preamble = "#version 450\n#extension GL_GOOGLE_include_directive : require\n"
                                     "#extension GL_GOOGLE_cpp_style_line_directive : require\n" +
                                     ported.preamble + "#line 1 \"" + o.input.generic_string() + "\"\n";
        const std::string text = preamble + ported.body;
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
        shader.setGlobalUniformBinding(o.fragment ? 1 : 0);
        const EShMessages messages = EShMessages(EShMsgDefault | EShMsgSpvRules | EShMsgVulkanRules);
        Includer includer(fs::absolute(o.input), o.includeDirs);
        if (!shader.parse(GetDefaultResources(), 450, ECoreProfile, false, false, messages, includer)) {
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
    // stage") and per vertex input ("attribute name"), sorted: the same for a .spv and a bgfx .bin.
    const char* attributeName(uint16_t id) {
        switch (id) {
            case 0x0001: return "a_position";
            case 0x0002: return "a_normal";
            case 0x0003: return "a_tangent";
            case 0x0004: return "a_bitangent";
            case 0x0005: return "a_color0";
            case 0x0006: return "a_color1";
            case 0x0018: return "a_color2";
            case 0x0019: return "a_color3";
            case 0x000e: return "a_indices";
            case 0x000f: return "a_weight";
            default: break;
        }
        static char buffer[32];
        if (id >= 0x0010 && id <= 0x0017) {
            std::snprintf(buffer, sizeof(buffer), "a_texcoord%d", id - 0x0010);
            return buffer;
        }
        std::snprintf(buffer, sizeof(buffer), "attribute_%04x", id);
        return buffer;
    }

    bool reflectBin(const std::vector<uint8_t>& b, std::vector<std::string>& lines) {
        size_t at = 0;
        auto need = [&](size_t n) { return at + n <= b.size(); };
        auto u8 = [&]() { return need(1) ? b[at++] : uint8_t(0); };
        auto u16 = [&]() { uint16_t v = 0; if (need(2)) std::memcpy(&v, &b[at], 2); at += 2; return v; };
        auto u32 = [&]() { uint32_t v = 0; if (need(4)) std::memcpy(&v, &b[at], 4); at += 4; return v; };
        const uint32_t magic = u32();
        const bool vertex = (magic & 0xff) == 'V';
        u32();
        u32();
        const uint16_t count = u16();
        for (uint16_t i = 0; i < count && need(1); i++) {
            const uint8_t nameSize = u8();
            const std::string name(reinterpret_cast<const char*>(&b[at]), nameSize);
            at += nameSize;
            const uint8_t type = u8() & 0x0f;
            const uint8_t num = u8();
            const uint16_t reg = u16();
            u16();
            u8();
            u8();
            u16();
            if (reg == 0xffff) continue;
            if (type == 0) lines.push_back("sampler " + name + " " + std::to_string(reg - 2));
            else lines.push_back("uniform " + name + " " + (type == 3 ? "mat3" : type == 4 ? "mat4" : "vec4") + " " +
                                 std::to_string(std::max<int>(num, 1)));
        }
        const uint32_t codeSize = u32();
        at += codeSize + 1;
        if (vertex) {
            const uint8_t attributes = u8();
            for (uint8_t i = 0; i < attributes; i++) lines.push_back(std::string("attribute ") + attributeName(u16()));
        }
        return at <= b.size();
    }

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
        const bool ok = magic == 0x07230203u ? reflectSpv(b, lines) : reflectBin(b, lines);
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
        else if (a == "--varyingdef") o.varyingDef = value();
        else if (a == "-i") o.includeDirs.push_back(value());
        else if (a == "--define") for (const std::string& d : splitList(value(), ';')) o.defines.push_back(d);
        else if (a == "--header") o.header = value();
        else if (a == "--port") o.port = value();
        else {
            std::fprintf(stderr, "projv_glslc: unknown argument %s\n", a.c_str());
            return 2;
        }
    }
    if (o.input.empty() || (o.output.empty() && o.port.empty()) || (type != "v" && type != "f")) {
        std::fprintf(stderr, "usage: projv_glslc -f shader -o out.spv --type v|f [--varyingdef file] [-i dir]... "
                             "[--define A;B=1] [--header symbol] [--port ported.glsl]\n"
                             "       projv_glslc --reflect shader.spv|shader.bin\n");
        return 2;
    }
    o.fragment = type == "f";
    if (o.varyingDef.empty()) o.varyingDef = o.input.parent_path() / "varying.def.sc";

    std::string error;
    std::optional<Ported> ported = port(o, error);
    if (!ported) {
        std::fprintf(stderr, "%s: %s\n", o.input.string().c_str(), error.c_str());
        return 1;
    }
    if (!o.port.empty()) {
        std::string text = ported->preamble + ported->body;
        text = std::regex_replace(text, std::regex(R"(#\s*include\s*<bgfx_shader\.sh>)"), "#include <pjv_compat.glsl>");
        std::ofstream(o.port, std::ios::binary) << text;
        if (o.output.empty()) return 0;
    }

    glslang::InitializeProcess();
    std::vector<uint32_t> spirv;
    const bool compiled = compile(o, *ported, spirv);
    glslang::FinalizeProcess();
    if (!compiled) return 1;
    if (!writeOutput(o, spirv)) {
        std::fprintf(stderr, "projv_glslc: cannot write %s\n", o.output.string().c_str());
        return 1;
    }
    return 0;
}
