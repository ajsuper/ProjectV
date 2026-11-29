#ifndef PROJECTV_MINECRAFT_MODELS_HPP
#define PROJECTV_MINECRAFT_MODELS_HPP

// Minecraft block shapes, read from the game's own block models.
//
// A block is not a cube. A slab is half of one, a torch is a 2x10x2 stick, a fence is a post with
// arms that depend on its neighbours, a flower is two crossed planes at 45 degrees, fire is four
// planes leaning in. The game knows each shape from two kinds of JSON in its client jar:
//
//   - blockstates/<block>.json maps a block's *state* (its properties: type=top, facing=east,
//     north=true, ...) to one or more models, each optionally turned by 90-degree steps about X
//     then Y. Either as "variants" (one key per state) or as "multipart" (a list of parts, each
//     applied when its condition holds -- how fences, walls, panes, fire and redstone are built).
//   - models/block/<model>.json is a list of *elements*: boxes in 1/16ths of a block, from/to,
//     optionally rotated by up to 45 degrees about one axis, with a texture and UV rectangle per
//     face. Models inherit from a parent and name their textures through "#variables".
//
// So the importer does what the game's model baker does, but into voxels: every block state
// resolves to a list of placed elements, and the voxelizer fills each block's NxNxN sub-grid by
// testing voxel centres against those elements and sampling the face texture they lie under.
// That is the whole trick that makes slabs half-height and torches thin. Nothing is hand-modelled
// except the handful of blocks the game draws as entities rather than models (chests, beds,
// banners, signs, heads, shulker boxes) and the fluids, which have no model at all.
//
// Assets come from a stack of sources, searched in order: resource packs first, then the vanilla
// jar. A labPBR pack (like Embrace Pixels) ships only the _n/_s companion maps, so colour and
// shape come from the jar and the material channels from the pack.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/log.h"
#include "nlohmann/json.hpp"
#include "stb_image.h"

#include "minecraft_import.hpp"
#include "zip_archive.hpp"

namespace minecraft {

// ---- Small vector math ---------------------------------------------------------------------
//
// Model space is block-local, 0..16 per axis, +X east, +Y up, +Z south.

struct V3 {
    float x = 0, y = 0, z = 0;
    float operator[](int axis) const { return axis == 0 ? x : (axis == 1 ? y : z); }
    float& operator[](int axis) { return axis == 0 ? x : (axis == 1 ? y : z); }
};
inline V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline V3 operator-(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline V3 operator*(V3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }

struct M3 {
    float m[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
    V3 operator*(V3 v) const {
        return {m[0][0] * v.x + m[0][1] * v.y + m[0][2] * v.z,
                m[1][0] * v.x + m[1][1] * v.y + m[1][2] * v.z,
                m[2][0] * v.x + m[2][1] * v.y + m[2][2] * v.z};
    }
    M3 operator*(const M3& o) const {
        M3 r;
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++)
                r.m[i][j] = m[i][0] * o.m[0][j] + m[i][1] * o.m[1][j] + m[i][2] * o.m[2][j];
        return r;
    }
    M3 transposed() const {
        M3 r;
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++) r.m[i][j] = m[j][i];
        return r;
    }
};

// A right-handed rotation about a coordinate axis. Element rotations use this directly; blockstate
// rotations turn the other way (y=90 takes north to east), so they pass the angle negated.
inline M3 axisRotation(int axis, float degrees) {
    float radians = degrees * 3.14159265358979f / 180.0f;
    float c = std::cos(radians), s = std::sin(radians);
    // Snap the quarter turns, so a 90-degree blockstate rotation is exact and keeps boxes aligned.
    if (std::abs(c) < 1e-6f) c = 0.0f;
    if (std::abs(s) < 1e-6f) s = 0.0f;
    M3 r;
    if (axis == 0) { r.m[1][1] = c; r.m[1][2] = -s; r.m[2][1] = s; r.m[2][2] = c; }
    if (axis == 1) { r.m[0][0] = c; r.m[0][2] = s; r.m[2][0] = -s; r.m[2][2] = c; }
    if (axis == 2) { r.m[0][0] = c; r.m[0][1] = -s; r.m[1][0] = s; r.m[1][1] = c; }
    return r;
}

// Faces, in the order the game names them. The direction each one faces is FACE_NORMALS[face].
enum Face { DOWN = 0, UP, NORTH, SOUTH, WEST, EAST, FACE_COUNT };
constexpr int FACE_NORMALS[FACE_COUNT][3] = {{0, -1, 0}, {0, 1, 0}, {0, 0, -1}, {0, 0, 1}, {-1, 0, 0}, {1, 0, 0}};
constexpr int FACE_AXIS[FACE_COUNT] = {1, 1, 2, 2, 0, 0};

inline int faceFromName(const std::string& name) {
    static const char* NAMES[FACE_COUNT] = {"down", "up", "north", "south", "west", "east"};
    for (int face = 0; face < FACE_COUNT; face++)
        if (name == NAMES[face]) return face;
    if (name == "bottom") return DOWN; // Older models spell it this way.
    return -1;
}

// The face whose normal is closest to a direction -- which face a rotated face has become.
inline int faceFromDirection(V3 direction) {
    int best = UP;
    float bestDot = -2.0f;
    for (int face = 0; face < FACE_COUNT; face++) {
        float dot = direction.x * FACE_NORMALS[face][0] + direction.y * FACE_NORMALS[face][1] +
                    direction.z * FACE_NORMALS[face][2];
        if (dot > bestDot) { bestDot = dot; best = face; }
    }
    return best;
}

// ---- Textures ------------------------------------------------------------------------------

struct Image {
    int width = 0, height = 0;
    std::vector<uint8_t> rgba;

    bool empty() const { return rgba.empty(); }
    // u, v in 0..1 across the image, v down. Nearest texel, like the game.
    const uint8_t* texel(float u, float v) const {
        int x = std::clamp(int(std::floor(u * float(width))), 0, width - 1);
        int y = std::clamp(int(std::floor(v * float(height))), 0, height - 1);
        return rgba.data() + (size_t(y) * size_t(width) + size_t(x)) * 4;
    }
};

// One texture and its labPBR companions. labPBR (the format Embrace Pixels and most current packs
// use): _s.png R = perceptual smoothness, G = F0 (230 and up means metal), A = emission 0..254
// with 255 meaning none; _n.png A = height, 255 at the surface.
struct Texture {
    Image color, normal, specular;
    bool translucent = false; // Some texel has partial alpha: glass, water, ice. Not cutout.
};

struct TexelSample {
    uint8_t r = 0, g = 0, b = 0, a = 0;
    float glossiness = 0, metallic = 0, emissive = 0;
    float height = 1; // 0..1, 1 = the undisplaced surface.
};

// ---- Models --------------------------------------------------------------------------------

// The tintindex the fluid box uses: water is water-coloured even when it fills a mangrove's leaves.
constexpr int WATER_TINT = 1000;

struct ElementFace {
    bool present = false;
    float uv[4] = {0, 0, 16, 16};
    bool hasUV = false;
    int rotation = 0;          // 0/90/180/270: the texture turned clockwise on the face.
    int tintIndex = -1;        // >= 0: multiplied by the biome colour (grass, leaves, water).
    int cullFace = -1;         // Hidden when the neighbour on this side is a full opaque block.
    const Texture* texture = nullptr;
};

struct Element {
    V3 from, to;
    bool rotated = false;
    V3 origin{8, 8, 8};
    int axis = 1;
    float angle = 0;
    bool rescale = false;
    ElementFace faces[FACE_COUNT];
};

struct Model {
    std::vector<Element> elements;
};

// A model as a blockstate places it: turned by quarter turns about X then Y, and with uvlock the
// textures stay pinned to the world instead of turning with the model.
struct PlacedModel {
    const Model* model = nullptr;
    int rotationX = 0, rotationY = 0;
    bool uvlock = false;
};

// What the rasterizer needs to know about one element of one placed model, precomputed once per
// block state.
struct PlacedElement {
    const Element* element = nullptr;
    M3 toModel;               // World (block-local) direction -> model direction; the inverse turn.
    M3 toWorld;               // Model -> world.
    M3 toLocal;               // Model -> element-local, undoing the element's own rotation...
    V3 localScale{1, 1, 1};   // ...and its rescale, per local axis.
    bool uvlock = false;
    bool axisAligned = true;  // No element rotation: the shell can be iterated face by face.
    V3 worldMin, worldMax;    // Bounds in block units, after every rotation.
    int worldFace[FACE_COUNT];// The world face each model face points at.
    bool fluid = false;       // Height decided per block from the block above (water, lava).
};

// Everything the voxelizer needs to draw one block state.
struct BlockShape {
    std::vector<PlacedElement> elements;
    bool fullOpaque = false;  // Hides the touching faces of its neighbours.
    bool selfCulling = false; // Hides faces against the same block: glass to glass, water to water.
    bool leaves = false;      // Hides faces against any leaves unless fancy leaves are asked for.
    int fluid = 0;            // 0 none, 1 water (also waterlogged), 2 lava.
    float fluidHeight = 16;   // Surface height when the block above is not the same fluid.
    std::string tint;         // Which colour tintindex faces take: "grass", "foliage", "water", ...
    float emissiveFallback = 0; // >0: glows in game but the pack gave no emission. 1 = whole texture.
    bool brightTexelsOnly = false; // ...and only its bright texels glow (a torch's flame, not stick).
};

/**
 * The asset stack: resource packs (directories or zips) searched before the vanilla jar.
 */
class AssetStore {
public:
    /**
     * Adds a source. Earlier sources win.
     * @param path A directory holding assets/, or a .zip / .jar.
     * @return bool False if it could not be opened.
     */
    bool add(const std::filesystem::path& path) {
        std::error_code error;
        Source source;
        source.label = path.filename().string();
        if (std::filesystem::is_directory(path, error)) {
            source.directory = path;
        } else {
            source.archive = std::make_unique<zip::Archive>();
            if (!source.archive->open(path)) return false;
        }
        sources_.push_back(std::move(source));
        return true;
    }

    bool empty() const { return sources_.empty(); }

    // `path` is archive-relative: "assets/minecraft/models/block/stone.json".
    bool read(const std::string& path, std::vector<uint8_t>& out) const {
        for (const Source& source : sources_) {
            if (source.archive) {
                if (source.archive->read(path, out)) return true;
                continue;
            }
            std::ifstream stream(source.directory / path, std::ios::binary);
            if (!stream) continue;
            out.assign(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
            return true;
        }
        return false;
    }

private:
    struct Source {
        std::string label;
        std::filesystem::path directory;
        std::unique_ptr<zip::Archive> archive;
    };
    std::vector<Source> sources_;
};

/**
 * Finds the newest release client jar in the usual launcher locations (and the Flatpak's), for
 * when --mc-assets is not given. Release version names are all digits and dots.
 */
inline std::filesystem::path findVanillaJar() {
    const char* home = std::getenv("HOME");
    if (home == nullptr) return {};
    std::vector<std::filesystem::path> roots = {
        std::filesystem::path(home) / ".minecraft" / "versions",
        std::filesystem::path(home) / ".var/app/com.mojang.Minecraft/.minecraft/versions",
    };
    auto versionKey = [](const std::string& name) {
        std::vector<int> parts;
        size_t start = 0;
        while (start <= name.size()) {
            size_t dot = name.find('.', start);
            if (dot == std::string::npos) dot = name.size();
            parts.push_back(std::atoi(name.substr(start, dot - start).c_str()));
            start = dot + 1;
        }
        return parts;
    };

    std::filesystem::path best;
    std::vector<int> bestKey;
    std::error_code error;
    for (const auto& root : roots) {
        if (!std::filesystem::is_directory(root, error)) continue;
        for (const auto& entry : std::filesystem::directory_iterator(root, error)) {
            std::string name = entry.path().filename().string();
            if (name.empty() || name.find_first_not_of("0123456789.") != std::string::npos) continue;
            std::filesystem::path jar = entry.path() / (name + ".jar");
            if (!std::filesystem::is_regular_file(jar, error)) continue;
            std::vector<int> key = versionKey(name);
            if (best.empty() || key > bestKey) { best = jar; bestKey = key; }
        }
    }
    return best;
}

namespace detail {

// startsWith / endsWith come from minecraft_blocks.hpp.

// "minecraft:block/stone" or "block/stone" -> {"minecraft", "block/stone"}.
inline std::pair<std::string, std::string> splitLocation(const std::string& location) {
    size_t colon = location.find(':');
    if (colon == std::string::npos) return {"minecraft", location};
    return {location.substr(0, colon), location.substr(colon + 1)};
}

// The dye colours, for the entity-drawn blocks that have no texture to read (beds, banners, ...).
// The longest matching prefix wins, so "light_blue_bed" is light blue rather than blue.
inline std::optional<projv::Color> dyeColorOf(const std::string& name) {
    std::optional<projv::Color> best;
    size_t bestLength = 0;
    for (const NamedColor& dye : dyeColors()) {
        std::string prefix = std::string(dye.name) + "_";
        if (startsWith(name, prefix) && prefix.size() > bestLength) {
            best = projv::Color{dye.r, dye.g, dye.b};
            bestLength = prefix.size();
        }
    }
    return best;
}

} // namespace detail

/**
 * Loads and caches models, textures and blockstates from an AssetStore, and turns block states into
 * BlockShapes.
 */
class ModelLibrary {
public:
    explicit ModelLibrary(const AssetStore& assets) : assets_(assets) {}

    // Blocks whose shape could not be read and were drawn as a plain cube instead.
    const std::vector<std::string>& fallbackBlocks() const { return fallbackBlocks_; }

    /**
     * Builds the shape of one block state.
     */
    BlockShape shapeFor(const BlockState& state) {
        auto [blockNamespace, name] = detail::splitLocation(state.id);
        BlockShape shape;
        shape.tint = tintFamily(name);
        lightSource(name, state, shape);

        const bool waterlogged = state.property("waterlogged") == "true" || name == "kelp" ||
                                 name == "kelp_plant" || name == "seagrass" || name == "tall_seagrass" ||
                                 name == "bubble_column";
        if (name == "water" || name == "lava" || waterlogged) {
            shape.fluid = name == "lava" ? 2 : 1;
            int level = std::atoi(state.property("level").c_str());
            // A source or a waterlogged block sits at 8/9 of a block; flowing water steps down by
            // 1/9 per level; levels 8+ are falling and fill the block.
            shape.fluidHeight = level >= 8 ? 16.0f : 16.0f * float(8 - std::min(level, 7)) / 9.0f;
            if (waterlogged) shape.fluidHeight = 16.0f * 8.0f / 9.0f;
            addFluid(shape, shape.fluid == 2 ? "minecraft:block/lava_still" : "minecraft:block/water_still");
            if (name == "water" || name == "lava" || name == "bubble_column") {
                shape.selfCulling = true;
                return shape;
            }
        }

        std::vector<PlacedModel> placed = resolveBlockstate(blockNamespace, name, state);
        bool anyElements = false;
        for (const PlacedModel& model : placed) {
            if (model.model == nullptr) continue;
            for (const Element& element : model.model->elements) {
                shape.elements.push_back(place(element, model));
                anyElements = true;
            }
        }
        if (!anyElements) anyElements = addEntityShape(shape, name, state);
        if (!anyElements) {
            // No model and not a block we know how to draw: the 1:1 path's full cube, in the flat
            // colour, is still better than a hole in the build.
            fallbackBlocks_.push_back(state.id);
            addBox(shape, {0, 0, 0}, {16, 16, 16}, flatTexture(state.color), 0, true);
        }

        shape.selfCulling = shape.selfCulling || name.find("glass") != std::string::npos ||
                            name == "ice" || name == "slime_block" || name == "honey_block";
        shape.leaves = name.find("leaves") != std::string::npos;
        shape.fullOpaque = isFullOpaque(shape, name);
        return shape;
    }

    /**
     * Samples a face's texture for a voxel, with the tint, the labPBR channels and the fallback
     * emission applied. Returns alpha 0 for a cutout texel.
     */
    static TexelSample sample(const Texture& texture, float u, float v, const BlockShape& shape, int tintIndex) {
        TexelSample out;
        const uint8_t* texel = texture.color.texel(u, v);
        out.r = texel[0]; out.g = texel[1]; out.b = texel[2]; out.a = texel[3];
        if (tintIndex >= 0) {
            projv::Color tint = tintColor(tintIndex == WATER_TINT ? std::string("water") : shape.tint);
            out.r = uint8_t(out.r * tint.r / 255);
            out.g = uint8_t(out.g * tint.g / 255);
            out.b = uint8_t(out.b * tint.b / 255);
        }
        bool packEmission = false;
        if (!texture.specular.empty()) {
            const uint8_t* spec = texture.specular.texel(u, v);
            out.glossiness = spec[0] / 255.0f;
            out.metallic = spec[1] >= 230 ? 1.0f : 0.0f;
            if (spec[3] < 255) { out.emissive = spec[3] / 254.0f; packEmission = true; }
        }
        if (!texture.normal.empty()) out.height = texture.normal.texel(u, v)[3] / 255.0f;
        if (!packEmission && shape.emissiveFallback > 0.0f) {
            if (!shape.brightTexelsOnly) {
                out.emissive = shape.emissiveFallback;
            } else {
                float luminance = (0.299f * out.r + 0.587f * out.g + 0.114f * out.b) / 255.0f;
                out.emissive = luminance > 0.6f ? shape.emissiveFallback : 0.0f;
            }
        }
        return out;
    }

    static projv::Color tintColor(const std::string& family) {
        // The game's default (plains) colours; a world's real ones depend on its biomes.
        if (family == "grass") return {0x91, 0xBD, 0x59};
        if (family == "birch") return {0x80, 0xA7, 0x55};
        if (family == "spruce") return {0x61, 0x99, 0x61};
        if (family == "mangrove") return {0x92, 0xC6, 0x48};
        if (family == "lily_pad") return {0x20, 0x80, 0x30};
        if (family == "water") return {0x3F, 0x76, 0xE4};
        if (family == "redstone") return {0xC8, 0x10, 0x00};
        if (family == "stem") return {0xB0, 0xB0, 0x30};
        return {0x77, 0xAB, 0x2F}; // foliage
    }

    // Every texture referenced by the shapes built so far, for the palette pre-pass.
    const std::deque<Texture>& textures() const { return textureStorage_; }

private:
    // ---- JSON and textures -------------------------------------------------------------------

    bool readJson(const std::string& path, nlohmann::json& out) {
        std::vector<uint8_t> bytes;
        if (!assets_.read(path, bytes)) return false;
        out = nlohmann::json::parse(bytes.begin(), bytes.end(), nullptr, false);
        return !out.is_discarded();
    }

    bool readImage(const std::string& path, Image& image) {
        std::vector<uint8_t> bytes;
        if (!assets_.read(path, bytes)) return false;
        int width = 0, height = 0, channels = 0;
        unsigned char* pixels = stbi_load_from_memory(bytes.data(), int(bytes.size()), &width, &height, &channels, 4);
        if (pixels == nullptr) return false;
        // Animated textures are a vertical strip of square frames; the first frame stands in.
        int rows = (height > width && height % width == 0) ? width : height;
        image.width = width;
        image.height = rows;
        image.rgba.assign(pixels, pixels + size_t(width) * size_t(rows) * 4);
        stbi_image_free(pixels);
        return true;
    }

    const Texture* texture(const std::string& location) {
        auto cached = textures_.find(location);
        if (cached != textures_.end()) return cached->second;

        auto [blockNamespace, path] = detail::splitLocation(location);
        std::string base = "assets/" + blockNamespace + "/textures/" + path;
        Texture loaded;
        const Texture* result = nullptr;
        if (readImage(base + ".png", loaded.color)) {
            readImage(base + "_n.png", loaded.normal);
            readImage(base + "_s.png", loaded.specular);
            for (size_t i = 3; i < loaded.color.rgba.size(); i += 4) {
                uint8_t alpha = loaded.color.rgba[i];
                if (alpha > 0 && alpha < 255) { loaded.translucent = true; break; }
            }
            textureStorage_.push_back(std::move(loaded));
            result = &textureStorage_.back();
        }
        textures_.emplace(location, result);
        return result;
    }

    const Texture* flatTexture(projv::Color color) {
        uint32_t key = (uint32_t(color.r) << 16) | (uint32_t(color.g) << 8) | color.b;
        auto cached = flatTextures_.find(key);
        if (cached != flatTextures_.end()) return cached->second;
        Texture flat;
        flat.color.width = flat.color.height = 1;
        flat.color.rgba = {color.r, color.g, color.b, 255};
        textureStorage_.push_back(std::move(flat));
        flatTextures_.emplace(key, &textureStorage_.back());
        return &textureStorage_.back();
    }

    // ---- Models ------------------------------------------------------------------------------

    // Reads a model and its parents into a flat element list with textures resolved.
    const Model* model(const std::string& location) {
        auto cached = models_.find(location);
        if (cached != models_.end()) return cached->second;

        // Walk the parent chain. Elements come from the nearest model that has any; texture
        // variables are merged with the child's overriding the parent's.
        std::map<std::string, std::string> variables;
        nlohmann::json elements;
        std::string current = location;
        for (int depth = 0; depth < 16 && !current.empty(); depth++) {
            auto [modelNamespace, path] = detail::splitLocation(current);
            if (detail::startsWith(path, "builtin/")) break;
            nlohmann::json json;
            if (!readJson("assets/" + modelNamespace + "/models/" + path + ".json", json)) break;
            if (json.contains("textures") && json["textures"].is_object()) {
                for (auto& [key, value] : json["textures"].items())
                    if (value.is_string()) variables.emplace(key, value.get<std::string>()); // child wins
            }
            if (elements.is_null() && json.contains("elements") && json["elements"].is_array())
                elements = json["elements"];
            current = json.value("parent", "");
        }

        auto resolveVariable = [&](std::string reference) -> std::string {
            for (int depth = 0; depth < 8 && !reference.empty() && reference[0] == '#'; depth++) {
                auto found = variables.find(reference.substr(1));
                if (found == variables.end()) return {};
                reference = found->second;
            }
            return (!reference.empty() && reference[0] == '#') ? std::string() : reference;
        };

        Model built;
        if (elements.is_array()) {
            for (const nlohmann::json& source : elements) {
                Element element;
                if (!readVector(source, "from", element.from) || !readVector(source, "to", element.to)) continue;
                if (source.contains("rotation") && source["rotation"].is_object()) {
                    const nlohmann::json& rotation = source["rotation"];
                    readVector(rotation, "origin", element.origin);
                    std::string axis = rotation.value("axis", "y");
                    element.axis = axis == "x" ? 0 : (axis == "z" ? 2 : 1);
                    element.angle = rotation.value("angle", 0.0f);
                    element.rescale = rotation.value("rescale", false);
                    element.rotated = element.angle != 0.0f;
                }
                if (source.contains("faces") && source["faces"].is_object()) {
                    for (auto& [faceName, faceJson] : source["faces"].items()) {
                        int face = faceFromName(faceName);
                        if (face < 0 || !faceJson.is_object()) continue;
                        ElementFace& out = element.faces[face];
                        std::string textureName = resolveVariable(faceJson.value("texture", ""));
                        if (textureName.empty()) continue;
                        out.texture = texture(textureName);
                        if (out.texture == nullptr) continue;
                        out.present = true;
                        if (faceJson.contains("uv") && faceJson["uv"].is_array() && faceJson["uv"].size() == 4) {
                            for (int i = 0; i < 4; i++) out.uv[i] = faceJson["uv"][i].get<float>();
                            out.hasUV = true;
                        }
                        out.rotation = ((faceJson.value("rotation", 0) % 360) + 360) % 360;
                        out.tintIndex = faceJson.value("tintindex", -1);
                        if (faceJson.contains("cullface") && faceJson["cullface"].is_string())
                            out.cullFace = faceFromName(faceJson["cullface"].get<std::string>());
                    }
                }
                built.elements.push_back(element);
            }
        }

        modelStorage_.push_back(std::move(built));
        const Model* result = &modelStorage_.back();
        models_.emplace(location, result);
        return result;
    }

    static bool readVector(const nlohmann::json& json, const char* key, V3& out) {
        if (!json.contains(key) || !json[key].is_array() || json[key].size() != 3) return false;
        out = {json[key][0].get<float>(), json[key][1].get<float>(), json[key][2].get<float>()};
        return true;
    }

    // ---- Blockstates -------------------------------------------------------------------------

    static PlacedModel firstModel(const nlohmann::json& apply) {
        // A list is a weighted random choice in game; the first entry is as good as any.
        const nlohmann::json& choice = apply.is_array() ? (apply.empty() ? apply : apply[0]) : apply;
        PlacedModel placed;
        if (!choice.is_object()) return placed;
        placed.rotationX = choice.value("x", 0);
        placed.rotationY = choice.value("y", 0);
        placed.uvlock = choice.value("uvlock", false);
        return placed;
    }

    static std::string modelName(const nlohmann::json& apply) {
        const nlohmann::json& choice = apply.is_array() ? (apply.empty() ? apply : apply[0]) : apply;
        return choice.is_object() ? choice.value("model", "") : std::string();
    }

    // "facing=east,half=bottom": every listed property must match the state.
    static bool variantMatches(const std::string& key, const BlockState& state) {
        size_t start = 0;
        while (start < key.size()) {
            size_t comma = key.find(',', start);
            if (comma == std::string::npos) comma = key.size();
            std::string pair = key.substr(start, comma - start);
            size_t equals = pair.find('=');
            if (equals != std::string::npos &&
                state.property(pair.substr(0, equals)) != pair.substr(equals + 1)) return false;
            start = comma + 1;
        }
        return true;
    }

    // A multipart "when": {"north": "true|low"}, or {"OR": [...]} / {"AND": [...]}.
    static bool conditionHolds(const nlohmann::json& when, const BlockState& state) {
        if (!when.is_object()) return true;
        for (auto& [key, value] : when.items()) {
            if (key == "OR" || key == "AND") {
                if (!value.is_array()) continue;
                bool any = false, all = true;
                for (const nlohmann::json& term : value) {
                    bool holds = conditionHolds(term, state);
                    any = any || holds;
                    all = all && holds;
                }
                if (key == "OR" ? !any : !all) return false;
                continue;
            }
            std::string allowed = value.is_string() ? value.get<std::string>() : value.dump();
            std::string actual = state.property(key);
            bool matched = false;
            size_t start = 0;
            while (start <= allowed.size()) {
                size_t bar = allowed.find('|', start);
                if (bar == std::string::npos) bar = allowed.size();
                if (allowed.substr(start, bar - start) == actual) { matched = true; break; }
                start = bar + 1;
            }
            if (!matched) return false;
        }
        return true;
    }

    std::vector<PlacedModel> resolveBlockstate(const std::string& blockNamespace, std::string name, const BlockState& state) {
        nlohmann::json json;
        if (!readJson("assets/" + blockNamespace + "/blockstates/" + name + ".json", json)) {
            // Blocks renamed since the world was saved.
            static const std::unordered_map<std::string, std::string> RENAMED = {
                {"grass", "short_grass"}, {"chain", "iron_chain"}, {"iron_chain", "chain"},
                {"grass_path", "dirt_path"},
            };
            auto renamed = RENAMED.find(name);
            if (renamed == RENAMED.end() ||
                !readJson("assets/" + blockNamespace + "/blockstates/" + renamed->second + ".json", json)) return {};
        }

        std::vector<PlacedModel> placed;
        auto add = [&](const nlohmann::json& apply) {
            PlacedModel model = firstModel(apply);
            std::string location = modelName(apply);
            if (location.empty()) return;
            model.model = this->model(location);
            placed.push_back(model);
        };

        if (json.contains("variants") && json["variants"].is_object()) {
            const nlohmann::json* chosen = nullptr;
            for (auto& [key, apply] : json["variants"].items()) {
                if (variantMatches(key, state)) { chosen = &apply; break; }
            }
            // A state with properties the jar does not know (an older or newer world): any
            // variant beats nothing.
            if (chosen == nullptr && !json["variants"].empty()) chosen = &json["variants"].begin().value();
            if (chosen != nullptr) add(*chosen);
        } else if (json.contains("multipart") && json["multipart"].is_array()) {
            for (const nlohmann::json& part : json["multipart"]) {
                if (!part.contains("apply")) continue;
                if (part.contains("when") && !conditionHolds(part["when"], state)) continue;
                add(part["apply"]);
            }
        }
        return placed;
    }

    // ---- Placing elements --------------------------------------------------------------------

    static PlacedElement place(const Element& element, const PlacedModel& model) {
        PlacedElement placed;
        placed.element = &element;
        placed.uvlock = model.uvlock;
        // Blockstate turns: X first, then Y, each the opposite way to a right-handed rotation.
        placed.toWorld = axisRotation(1, -float(model.rotationY)) * axisRotation(0, -float(model.rotationX));
        placed.toModel = placed.toWorld.transposed();
        placed.axisAligned = !element.rotated;

        if (element.rotated) {
            placed.toLocal = axisRotation(element.axis, -element.angle);
            if (element.rescale) {
                float scale = 1.0f / std::cos(element.angle * 3.14159265358979f / 180.0f);
                for (int axis = 0; axis < 3; axis++)
                    if (axis != element.axis) placed.localScale[axis] = scale;
            }
        }

        for (int face = 0; face < FACE_COUNT; face++) {
            V3 normal{float(FACE_NORMALS[face][0]), float(FACE_NORMALS[face][1]), float(FACE_NORMALS[face][2])};
            placed.worldFace[face] = faceFromDirection(placed.toWorld * normal);
        }

        // World bounds: the element's eight corners through both rotations.
        placed.worldMin = {1e9f, 1e9f, 1e9f};
        placed.worldMax = {-1e9f, -1e9f, -1e9f};
        for (int corner = 0; corner < 8; corner++) {
            V3 local{(corner & 1) ? element.to.x : element.from.x, (corner & 2) ? element.to.y : element.from.y,
                     (corner & 4) ? element.to.z : element.from.z};
            V3 modelPoint = local;
            if (element.rotated) {
                V3 offset = local - element.origin;
                for (int axis = 0; axis < 3; axis++) offset[axis] *= placed.localScale[axis];
                modelPoint = element.origin + placed.toLocal.transposed() * offset;
            }
            V3 world = placed.toWorld * (modelPoint - V3{8, 8, 8}) + V3{8, 8, 8};
            for (int axis = 0; axis < 3; axis++) {
                placed.worldMin[axis] = std::min(placed.worldMin[axis], world[axis]);
                placed.worldMax[axis] = std::max(placed.worldMax[axis], world[axis]);
            }
        }
        return placed;
    }

    // An unrotated box with the same texture on every face; for fluids and entity-drawn blocks.
    void addBox(BlockShape& shape, V3 from, V3 to, const Texture* texture, int rotationY, bool cull,
                int tintIndex = -1, bool fluid = false) {
        Element element;
        element.from = from;
        element.to = to;
        for (int face = 0; face < FACE_COUNT; face++) {
            element.faces[face].present = texture != nullptr;
            element.faces[face].texture = texture;
            element.faces[face].tintIndex = tintIndex;
            bool flush = (face == DOWN && from.y <= 0) || (face == UP && to.y >= 16) ||
                         (face == NORTH && from.z <= 0) || (face == SOUTH && to.z >= 16) ||
                         (face == WEST && from.x <= 0) || (face == EAST && to.x >= 16);
            element.faces[face].cullFace = (cull && flush) ? face : -1;
        }
        syntheticElements_.push_back(element);
        PlacedModel model;
        model.rotationY = rotationY;
        PlacedElement placed = place(syntheticElements_.back(), model);
        placed.fluid = fluid;
        shape.elements.push_back(placed);
    }

    void addFluid(BlockShape& shape, const std::string& textureName) {
        const Texture* still = texture(textureName);
        if (still == nullptr) return;
        // Full height here; the rasterizer lowers the top to fluidHeight unless the block above is
        // the same fluid.
        addBox(shape, {0, 0, 0}, {16, 16, 16}, still, 0, true, shape.fluid == 1 ? WATER_TINT : -1, true);
    }

    static int facingRotation(const BlockState& state) {
        std::string facing = state.property("facing");
        if (facing == "east") return 90;
        if (facing == "south") return 180;
        if (facing == "west") return 270;
        return 0;
    }

    // Blocks the game draws as block entities: their blockstate names a model with no elements.
    // Approximated as boxes in the block's own colour, which is what matters at voxel scale.
    bool addEntityShape(BlockShape& shape, const std::string& name, const BlockState& state) {
        projv::Color color = state.color;
        if (auto dye = detail::dyeColorOf(name)) color = *dye;
        const Texture* flat = flatTexture(color);
        int turn = facingRotation(state);

        if (name == "chest" || name == "trapped_chest" || name == "ender_chest") {
            addBox(shape, {1, 0, 1}, {15, 14, 15}, flat, turn, true);
            return true;
        }
        if (detail::endsWith(name, "_bed")) {
            addBox(shape, {0, 3, 0}, {16, 9, 16}, flat, turn, true);
            addBox(shape, {0, 0, 0}, {3, 3, 3}, flatTexture({60, 40, 25}), turn, true); // a leg
            return true;
        }
        if (detail::endsWith(name, "shulker_box")) {
            addBox(shape, {0, 0, 0}, {16, 16, 16}, flat, 0, true);
            return true;
        }
        if (detail::endsWith(name, "_wall_banner")) {
            // Faces the way it is facing, hung on the wall behind it, hanging into the block below.
            addBox(shape, {1.33f, -10.67f, 14.67f}, {14.67f, 16, 16}, flat, turn, false);
            return true;
        }
        if (detail::endsWith(name, "_banner")) {
            int rotation = int(std::lround(std::atoi(state.property("rotation").c_str()) / 4.0)) % 4 * 90;
            addBox(shape, {7.33f, 0, 7.33f}, {8.67f, 28, 8.67f}, flatTexture({110, 85, 55}), rotation, false);
            addBox(shape, {1.33f, 2.67f, 8.67f}, {14.67f, 28, 9.67f}, flat, rotation, false);
            return true;
        }
        if (detail::endsWith(name, "_wall_sign")) {
            addBox(shape, {0, 4.33f, 14.25f}, {16, 12.67f, 15.75f}, flat, turn, false);
            return true;
        }
        if (detail::endsWith(name, "_sign") && name.find("hanging") == std::string::npos) {
            int rotation = int(std::lround(std::atoi(state.property("rotation").c_str()) / 4.0)) % 4 * 90;
            addBox(shape, {7.33f, 0, 7.33f}, {8.67f, 9.33f, 8.67f}, flat, rotation, false);
            addBox(shape, {0, 9.33f, 7.33f}, {16, 17.67f, 8.67f}, flat, rotation, false);
            return true;
        }
        if (detail::endsWith(name, "_wall_head") || detail::endsWith(name, "_wall_skull")) {
            addBox(shape, {4, 4, 8}, {12, 12, 16}, flat, turn, false);
            return true;
        }
        if (detail::endsWith(name, "_head") || detail::endsWith(name, "_skull")) {
            addBox(shape, {4, 0, 4}, {12, 8, 12}, flat, 0, false);
            return true;
        }
        if (name == "bell") {
            addBox(shape, {5, 6, 5}, {11, 13, 11}, flatTexture({226, 184, 76}), 0, false);
            addBox(shape, {4, 4, 4}, {12, 6, 12}, flatTexture({226, 184, 76}), 0, false);
            return true;
        }
        if (name == "end_portal" || name == "end_gateway") {
            addBox(shape, {0, 0, 0}, {16, 12, 16}, flatTexture({10, 12, 20}), 0, true);
            return true;
        }
        if (name == "decorated_pot") {
            addBox(shape, {1, 0, 1}, {15, 16, 15}, flatTexture({150, 80, 60}), 0, true);
            return true;
        }
        return false;
    }

    // A block hides its neighbours' faces only if one of its elements is the whole, unrotated
    // cube with every face drawn and no see-through texel on any of them.
    static bool isFullOpaque(const BlockShape& shape, const std::string& name) {
        if (name.find("leaves") != std::string::npos) return false;
        for (const PlacedElement& placed : shape.elements) {
            const Element& element = *placed.element;
            if (placed.fluid || element.rotated) continue;
            if (element.from.x > 0 || element.from.y > 0 || element.from.z > 0) continue;
            if (element.to.x < 16 || element.to.y < 16 || element.to.z < 16) continue;
            bool solid = true;
            for (const ElementFace& face : element.faces) {
                if (!face.present || face.texture == nullptr || face.texture->translucent) { solid = false; break; }
                const std::vector<uint8_t>& rgba = face.texture->color.rgba;
                for (size_t i = 3; i < rgba.size() && solid; i += 4)
                    if (rgba[i] < 255) solid = false;
            }
            if (solid) return true;
        }
        return false;
    }

    static std::string tintFamily(const std::string& name) {
        if (name == "birch_leaves") return "birch";
        if (name == "spruce_leaves") return "spruce";
        if (name == "mangrove_leaves") return "mangrove";
        if (name == "lily_pad") return "lily_pad";
        if (name == "redstone_wire") return "redstone";
        if (detail::endsWith(name, "_stem") && (name.find("melon") != std::string::npos ||
                                               name.find("pumpkin") != std::string::npos)) return "stem";
        if (name == "water" || name == "bubble_column") return "water";
        if (name == "grass_block" || name == "short_grass" || name == "grass" || name == "tall_grass" ||
            name == "fern" || name == "large_fern" || name == "potted_fern" || name == "sugar_cane" ||
            name == "bush") return "grass";
        return "foliage";
    }

    // The blocks that light up in game. When the pack's specular map carries emission it wins; this
    // is for the blocks it does not cover. A whole-texture emitter glows everywhere; a partial one
    // (a torch) only where its texture is bright -- the flame, not the stick.
    static void lightSource(const std::string& name, const BlockState& state, BlockShape& shape) {
        static const std::unordered_map<std::string, float> WHOLE = {
            {"lava", 1.0f}, {"glowstone", 1.0f}, {"sea_lantern", 1.0f}, {"shroomlight", 1.0f},
            {"fire", 1.0f}, {"soul_fire", 0.7f}, {"magma_block", 0.3f}, {"ochre_froglight", 1.0f},
            {"verdant_froglight", 1.0f}, {"pearlescent_froglight", 1.0f}, {"beacon", 1.0f},
            {"glow_lichen", 0.4f}, {"crying_obsidian", 0.4f},
        };
        static const std::unordered_map<std::string, float> PARTIAL = {
            {"torch", 1.0f}, {"wall_torch", 1.0f}, {"soul_torch", 0.7f}, {"soul_wall_torch", 0.7f},
            {"lantern", 1.0f}, {"soul_lantern", 0.7f}, {"jack_o_lantern", 1.0f}, {"end_rod", 1.0f},
            {"campfire", 1.0f}, {"soul_campfire", 0.7f}, {"sea_pickle", 0.4f}, {"cave_vines", 0.8f},
            {"cave_vines_plant", 0.8f}, {"redstone_torch", 0.5f}, {"redstone_wall_torch", 0.5f},
            {"redstone_lamp", 1.0f}, {"respawn_anchor", 0.8f}, {"amethyst_cluster", 0.3f},
        };
        // Blocks with a lit/berries property only glow in that state.
        if (state.property("lit") == "false") return;
        if ((name == "cave_vines" || name == "cave_vines_plant") && state.property("berries") != "true") return;
        if (name == "redstone_lamp" && state.property("lit") != "true") return;
        if (detail::endsWith(name, "candle") && state.property("lit") == "true") {
            shape.emissiveFallback = 0.6f;
            shape.brightTexelsOnly = true;
            return;
        }
        if (auto whole = WHOLE.find(name); whole != WHOLE.end()) {
            shape.emissiveFallback = whole->second;
            return;
        }
        if (auto partial = PARTIAL.find(name); partial != PARTIAL.end()) {
            shape.emissiveFallback = partial->second;
            shape.brightTexelsOnly = true;
        }
    }

    const AssetStore& assets_;
    std::unordered_map<std::string, const Texture*> textures_;
    std::unordered_map<uint32_t, const Texture*> flatTextures_;
    std::deque<Texture> textureStorage_;
    std::unordered_map<std::string, const Model*> models_;
    std::deque<Model> modelStorage_;
    std::deque<Element> syntheticElements_;
    std::vector<std::string> fallbackBlocks_;
};

// ---- Rasterizing ---------------------------------------------------------------------------

/**
 * Texture coordinates (0..1, v down) on a face for a point, following the game's default UV rules:
 * each face is unwrapped as seen from outside the block. `from`/`to` are the element's box in its
 * own space and `p` the point in that space.
 */
inline void faceCoordinates(int face, V3 p, V3 from, V3 to, float& s, float& t) {
    auto fraction = [](float value, float low, float high) {
        return high - low > 1e-4f ? std::clamp((value - low) / (high - low), 0.0f, 1.0f) : 0.5f;
    };
    switch (face) {
    case UP:    s = fraction(p.x, from.x, to.x);         t = fraction(p.z, from.z, to.z); break;
    case DOWN:  s = fraction(p.x, from.x, to.x);         t = 1.0f - fraction(p.z, from.z, to.z); break;
    case NORTH: s = 1.0f - fraction(p.x, from.x, to.x);  t = 1.0f - fraction(p.y, from.y, to.y); break;
    case SOUTH: s = fraction(p.x, from.x, to.x);         t = 1.0f - fraction(p.y, from.y, to.y); break;
    case WEST:  s = fraction(p.z, from.z, to.z);         t = 1.0f - fraction(p.y, from.y, to.y); break;
    default:    s = 1.0f - fraction(p.z, from.z, to.z);  t = 1.0f - fraction(p.y, from.y, to.y); break;
    }
}

// The UV rectangle the game gives a face that names none: the face's own extent on the 16x16 texture.
inline void defaultUV(int face, V3 from, V3 to, float uv[4]) {
    switch (face) {
    case UP:    uv[0] = from.x; uv[1] = from.z; uv[2] = to.x; uv[3] = to.z; break;
    case DOWN:  uv[0] = from.x; uv[1] = 16 - to.z; uv[2] = to.x; uv[3] = 16 - from.z; break;
    case NORTH: uv[0] = 16 - to.x; uv[1] = 16 - to.y; uv[2] = 16 - from.x; uv[3] = 16 - from.y; break;
    case SOUTH: uv[0] = from.x; uv[1] = 16 - to.y; uv[2] = to.x; uv[3] = 16 - from.y; break;
    case WEST:  uv[0] = from.z; uv[1] = 16 - to.y; uv[2] = to.z; uv[3] = 16 - from.y; break;
    default:    uv[0] = 16 - to.z; uv[1] = 16 - to.y; uv[2] = 16 - from.z; uv[3] = 16 - from.y; break;
    }
}

struct RasterSettings {
    int subdivision = 16;  // Voxels per block edge.
    int relief = 1;        // Voxels the height map may carve into a face; 0 draws faces flat.
    uint8_t alphaCutoff = 128;
};

// What the rasterizer reports for each voxel it fills.
struct VoxelHit {
    int x, y, z; // Chunk-local voxel coordinates.
    TexelSample sample;
    bool translucent; // The texture has partial alpha (glass, water), so low alpha means see-through.
};

/**
 * Fills one block's voxels.
 *
 * Only a shell is filled: the voxels within `relief` layers of a face that can be seen. A face is
 * hidden when it names a cullface and the neighbour that way hides it (`neighbourHides`), so a
 * stone block buried but for its top contributes one layer of voxels, and a block buried on every
 * side contributes nothing -- voxel counts follow the visible surface, not the volume.
 *
 * @param shape The block's shape.
 * @param cellOrigin The block's minimum corner, in chunk-local voxels (may be outside the chunk).
 * @param chunkSize Voxels per chunk edge; voxels outside 0..chunkSize are clipped.
 * @param neighbourHides For a world face, whether the neighbour that way hides this block's face.
 * @param fluidAbove True if the block above is the same fluid, so a fluid fills to the top.
 * @param emit Called once per filled voxel, possibly more than once for the same voxel.
 */
template <typename NeighbourHides, typename Emit>
void rasterizeBlock(const BlockShape& shape, const int cellOrigin[3], int chunkSize, const RasterSettings& settings,
                    NeighbourHides&& neighbourHides, bool fluidAbove, Emit&& emit) {
    const int N = settings.subdivision;
    const float voxel = 16.0f / float(N); // Voxel edge in model units.

    for (const PlacedElement& placed : shape.elements) {
        const Element& element = *placed.element;
        V3 from = element.from, to = element.to;
        if (placed.fluid && !fluidAbove) to.y = std::min(to.y, shape.fluidHeight);

        // Which faces can be seen. Fluids hide against their own kind as well as solid blocks.
        bool visible[FACE_COUNT];
        bool anyVisible = false;
        for (int face = 0; face < FACE_COUNT; face++) {
            const ElementFace& elementFace = element.faces[face];
            visible[face] = elementFace.present;
            if (visible[face] && elementFace.cullFace >= 0) {
                // A lowered fluid surface is not flush with the block above, so nothing hides it.
                bool flushTop = !(placed.fluid && face == UP && to.y < 16.0f);
                int worldFace = placed.worldFace[elementFace.cullFace];
                if (flushTop && neighbourHides(worldFace, placed.fluid)) visible[face] = false;
            }
            anyVisible = anyVisible || visible[face];
        }
        if (!anyVisible) continue;

        // Per local axis: an element thinner than a voxel (a plane, a torch at low subdivision) is
        // widened to the voxel's own extent along that axis, so it lands as one unbroken layer.
        float halfThickness[3] = {0, 0, 0};
        bool thin[3] = {false, false, false};
        for (int axis = 0; axis < 3; axis++) {
            if (to[axis] - from[axis] >= voxel) continue;
            thin[axis] = true;
            V3 direction{};
            direction[axis] = 1.0f;
            if (element.rotated) direction = placed.toLocal.transposed() * direction;
            direction = placed.toWorld * direction;
            float support = 0.5f * voxel * (std::abs(direction.x) + std::abs(direction.y) + std::abs(direction.z));
            halfThickness[axis] = std::max((to[axis] - from[axis]) * 0.5f, support / placed.localScale[axis]);
        }

        // World bounds of this element, in chunk voxels; widened by one voxel for planes.
        V3 worldMin = placed.worldMin, worldMax = placed.worldMax;
        if (placed.fluid) worldMax.y = std::min(worldMax.y, to.y);
        int lo[3], hi[3];
        for (int axis = 0; axis < 3; axis++) {
            lo[axis] = cellOrigin[axis] + int(std::floor(worldMin[axis] / voxel)) - 1;
            hi[axis] = cellOrigin[axis] + int(std::ceil(worldMax[axis] / voxel)) + 1;
            lo[axis] = std::max(lo[axis], 0);
            hi[axis] = std::min(hi[axis], chunkSize);
        }
        if (lo[0] >= hi[0] || lo[1] >= hi[1] || lo[2] >= hi[2]) continue;

        auto visit = [&](int vx, int vy, int vz) {
            V3 world{(float(vx - cellOrigin[0]) + 0.5f) * voxel, (float(vy - cellOrigin[1]) + 0.5f) * voxel,
                     (float(vz - cellOrigin[2]) + 0.5f) * voxel};
            V3 model = placed.toModel * (world - V3{8, 8, 8}) + V3{8, 8, 8};
            V3 local = model;
            if (element.rotated) {
                local = placed.toLocal * (model - element.origin);
                for (int axis = 0; axis < 3; axis++) local[axis] /= placed.localScale[axis];
                local = local + element.origin;
            }

            // Inside test, half-open so a 2-wide box at 8 voxels per block is one voxel, not two.
            float distance[FACE_COUNT];
            for (int axis = 0; axis < 3; axis++) {
                if (thin[axis]) {
                    float middle = (from[axis] + to[axis]) * 0.5f;
                    if (std::abs(local[axis] - middle) > halfThickness[axis]) return;
                } else if (local[axis] < from[axis] || local[axis] >= to[axis]) {
                    return;
                }
            }
            for (int face = 0; face < FACE_COUNT; face++) {
                int axis = FACE_AXIS[face];
                if (thin[axis]) { distance[face] = 0.0f; continue; }
                float toFace = (face == DOWN || face == NORTH || face == WEST) ? local[axis] - from[axis]
                                                                             : to[axis] - local[axis];
                distance[face] = toFace * placed.localScale[axis] / voxel; // in voxels
            }

            int nearest = -1;
            for (int face = 0; face < FACE_COUNT; face++) {
                if (!visible[face]) continue;
                if (nearest < 0 || distance[face] < distance[nearest]) nearest = face;
            }
            if (nearest < 0) return;
            int layer = int(std::floor(distance[nearest]));
            int axis = FACE_AXIS[nearest];
            // Relief only on faces thick enough to carve without punching through.
            int relief = (!thin[axis] && (to[axis] - from[axis]) / voxel >= 2.0f * float(settings.relief + 1))
                             ? settings.relief : 0;
            if (layer > relief) return;

            const ElementFace& face = element.faces[nearest];
            float s, t, uv[4];
            if (placed.uvlock) {
                // The texture stays put in the world: unwrap the world face at the world point.
                int worldFace = placed.worldFace[nearest];
                faceCoordinates(worldFace, world, {0, 0, 0}, {16, 16, 16}, s, t);
                uv[0] = 0; uv[1] = 0; uv[2] = 16; uv[3] = 16;
            } else {
                faceCoordinates(nearest, local, from, to, s, t);
                if (face.hasUV) std::copy(face.uv, face.uv + 4, uv);
                else defaultUV(nearest, from, to, uv);
                // A clockwise texture turn: the face's top-right corner shows the texture's top-left.
                for (int turn = 0; turn < face.rotation / 90; turn++) {
                    float turnedS = t, turnedT = 1.0f - s;
                    s = turnedS; t = turnedT;
                }
            }
            float u = (uv[0] + s * (uv[2] - uv[0])) / 16.0f;
            float v = (uv[1] + t * (uv[3] - uv[1])) / 16.0f;

            TexelSample sample = ModelLibrary::sample(*face.texture, u, v, shape, face.tintIndex);
            if (sample.a < settings.alphaCutoff && !face.texture->translucent) return;
            if (sample.a < 8) return; // Even glass has texels that are simply empty.
            if (relief > 0) {
                int carve = int(std::lround((1.0f - sample.height) * float(relief)));
                if (layer < carve) return;
            }
            emit(VoxelHit{vx, vy, vz, sample, face.texture->translucent});
        };

        if (placed.axisAligned && !thin[0] && !thin[1] && !thin[2]) {
            // An axis-aligned box: visit only the slabs under its visible faces, not its interior.
            int depth = settings.relief + 1;
            for (int face = 0; face < FACE_COUNT; face++) {
                if (!visible[face]) continue;
                int worldFace = placed.worldFace[face];
                int axis = FACE_AXIS[worldFace];
                int slabLo[3] = {lo[0], lo[1], lo[2]}, slabHi[3] = {hi[0], hi[1], hi[2]};
                bool negative = FACE_NORMALS[worldFace][axis] < 0;
                int edge = negative ? cellOrigin[axis] + int(std::floor(worldMin[axis] / voxel))
                                    : cellOrigin[axis] + int(std::ceil(worldMax[axis] / voxel));
                if (negative) { slabLo[axis] = std::max(lo[axis], edge); slabHi[axis] = std::min(hi[axis], edge + depth); }
                else { slabLo[axis] = std::max(lo[axis], edge - depth); slabHi[axis] = std::min(hi[axis], edge); }
                for (int z = slabLo[2]; z < slabHi[2]; z++)
                    for (int y = slabLo[1]; y < slabHi[1]; y++)
                        for (int x = slabLo[0]; x < slabHi[0]; x++) visit(x, y, z);
            }
        } else {
            for (int z = lo[2]; z < hi[2]; z++)
                for (int y = lo[1]; y < hi[1]; y++)
                    for (int x = lo[0]; x < hi[0]; x++) visit(x, y, z);
        }
    }
}

} // namespace minecraft

#endif // PROJECTV_MINECRAFT_MODELS_HPP
