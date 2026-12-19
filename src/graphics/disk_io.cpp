#include "graphics/disk_io.h"
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>

namespace projv::graphics {
    gpu::Shader loadShader(const std::string &requested) {
        // A shader that asks for the RT cores (pjvQueryRTCores) has an RT variant beside it, <name>.rt.spv, which
        // a device with ray queries loads instead (docs/plans/ray-queries.md).
        std::string path = requested;
        if (gpu::caps().rayQuery && path.size() > 4 && path.compare(path.size() - 4, 4, ".spv") == 0) {
            // Written with its base file, after it: one clearly older is left from a shader that no longer asks
            // (a staged copy the build did not delete).
            const std::string rt = path.substr(0, path.size() - 4) + ".rt.spv";
            std::error_code ec, ecBase;
            const auto rtTime = std::filesystem::last_write_time(rt, ec);
            const auto baseTime = std::filesystem::last_write_time(path, ecBase);
            if (!ec && (ecBase || rtTime + std::chrono::seconds(2) >= baseTime)) path = rt;
        }
        std::ifstream file(path, std::ios::binary | std::ios::ate);
        if (!file.is_open()) {
            core::error("Failed to open shader: {}", path);
            return {};
        }

        std::streamsize fileSize = file.tellg();
        if (fileSize <= 0) {
            core::error("Shader file is empty or error reading size: {}", path);
            return {};
        }
        file.seekg(0, std::ios::beg);

        std::vector<char> loadedBuffer(fileSize);
        if (!file.read(loadedBuffer.data(), fileSize)) {
            core::error("Failed to read shader: {}", path);
            return {};
        }

        return gpu::createShader(std::span(reinterpret_cast<const uint8_t*>(loadedBuffer.data()), size_t(fileSize)), path);
    }

    std::vector<char> readFile(const std::string &filename) {
        core::info("Openning file {}...", filename);
        std::ifstream file(filename, std::ios::ate | std::ios::binary);

        if (!file.is_open()) {
            throw std::runtime_error("failed to open file!");
        }
        // ios::ate means read at the bottom of the file.
        size_t fileSize = (size_t)file.tellg();
        std::vector<char> buffer(fileSize);

        file.seekg(0);
        file.read(buffer.data(), fileSize);

        file.close();

        return buffer;
    }

    std::vector<Uniform> loadUniformTypes(nlohmann::json& resourceData) {
        core::info("Loading uniform types...");
        std::vector<Uniform> uniforms;
        for (const auto &uniform : resourceData["uniforms"]) {
            core::info("Uniform:: name: {} , Type: {}", uniform["name"].dump(), uniform["type"].dump());
            Uniform uniformResource;
            uniformResource.type = getUniformType(uniform["type"]);
            uniformResource.name = uniform["name"];
            uniforms.emplace_back(uniformResource);
        }
        return uniforms;
    }

    std::vector<Shader> loadShaders(nlohmann::json& resourceData, std::string rendererPath) {
        core::info("Loading shaders...");
        std::vector<Shader> shaders;
        for (const auto &shader : resourceData["shaders"]) {
            core::info("Shader:: shaderID: {}, path: {}", shader["shaderID"].dump(), shader["path"].dump());
            Shader shaderResource;
            shaderResource.shaderID = shader["shaderID"];
            if(shader["shaderID"] <= 0) core::error("ShaderID {} is less than 0!", shader["shaderID"].dump());
            shaderResource.filePath = shader["path"];
            shaderResource.shaderFileContents = readFile(shaderResource.filePath);
            shaders.emplace_back(shaderResource);
        }
        return shaders;
    }

    FrameBuffer getFrameBuffer(uint32_t frameBufferID, const std::vector<FrameBuffer>& frameBuffers) {
        for (size_t i = 0; i < frameBuffers.size(); i++) {
            if (frameBufferID == frameBuffers[i].frameBufferID) {
                return frameBuffers[i];
            }
        }
        throw std::runtime_error("Failed to find frame buffer");
    }

    bool doesFrameBufferNeedPingPong(uint32_t frameBufferID, const std::vector<RenderPass>& renderPasses) {
        for (size_t i = 0; i < renderPasses.size(); i++) {
            RenderPass renderPass = renderPasses[i];
            uint32_t frameBufferOutputID = renderPass.frameBufferOutputID;
            for (size_t j = 0; j < renderPass.frameBufferInputIDs.size(); j++) {
                if (frameBufferID == frameBufferOutputID && (renderPass.frameBufferInputIDs[j] == frameBufferOutputID)) {
                    core::info("{} detected as a ping pong frame buffer.", frameBufferID);
                    return true;
                }
            }
        }
        return false;
    }

    std::vector<Texture> setPingPongTextures(const std::vector<Texture>& texturesOld, const std::vector<RenderPass>& renderPasses, const std::vector<FrameBuffer>& frameBuffers) {
        std::vector<Texture> texturesNew = texturesOld;
        for (size_t i = 0; i < frameBuffers.size(); i++) {
            FrameBuffer frameBuffer = frameBuffers[i];
            if (frameBuffer.pingPongFBO) {
                for (size_t j = 0; j < frameBuffer.TextureIDs.size(); j++) {
                    for (size_t k = 0; k < texturesNew.size(); k++) {
                        if (frameBuffer.TextureIDs[j] == texturesNew[k].textureID) {
                            core::info("{} detected as a ping pong texture.", texturesNew[k].textureID);
                            texturesNew[k].pingPongFlag = true;
                        }
                    }
                }
            }
        }
        return texturesNew;
    }

    std::vector<FrameBuffer> setPingPongFrameBuffers(const std::vector<FrameBuffer>& frameBuffersOld, const std::vector<RenderPass>& renderPasses) {
        std::vector<FrameBuffer> frameBuffersNew = frameBuffersOld;
        for (size_t i = 0; i < frameBuffersNew.size(); i++) {
            frameBuffersNew[i].pingPongFBO = doesFrameBufferNeedPingPong(frameBuffersNew[i].frameBufferID, renderPasses);    
        }
        return frameBuffersNew;
    }

    std::vector<Texture> loadTextures(nlohmann::json& resourceData) {
        std::vector<Texture> textures;
        for (const auto &texture : resourceData["textures"]) {
            const std::string textureLabel =
                "texture " + texture.value("texID", nlohmann::json(-1)).dump() +
                " (" + texture.value("name", std::string("unnamed")) + ")";

            // Deliberately fatal, and deliberately specific. `resizable` was replaced rather than
            // extended, so a file still using it would otherwise load under a default rule and render
            // at the wrong resolution -- the failure would be a picture, not an error message.
            if (texture.contains("resizable")) {
                throw std::runtime_error(
                    "resources.json " + textureLabel + " still declares \"resizable\", which has been "
                    "replaced by \"sizeMode\". Migrate it: a render target that followed the window "
                    "becomes \"sizeMode\": \"relative\" (optionally with \"scale\", default 1.0); "
                    "anything with a size of its own -- an uploaded image, a lookup table -- becomes "
                    "\"sizeMode\": \"fixed\" keeping its resX/resY. Note that a CPUBuffer texture "
                    "declared resizable was never actually resized, so those are \"fixed\"."
                );
            }
            if (!texture.contains("sizeMode")) {
                throw std::runtime_error(
                    "resources.json " + textureLabel + " has no \"sizeMode\". Use \"relative\" for a "
                    "render target that follows the render resolution, or \"fixed\" for a texture "
                    "whose resX/resY are its real size."
                );
            }

            Texture textureResource;
            textureResource.textureID = texture["texID"];
            if(texture["texID"] <= 0) core::error("TextureID {} is less than 0!", texture["texID"].dump());
            textureResource.name = texture["name"];
            textureResource.format = getFormat(texture["format"]);
            textureResource.origin = getOrigin(texture["origin"]);
            textureResource.readBack = texture.value("readBack", false);

            const std::string sizeMode = texture["sizeMode"];
            if (sizeMode == "relative") {
                textureResource.sizeMode = TextureSizeMode::Relative;
                textureResource.scale = texture.value("scale", 1.0f);
                if (!(textureResource.scale > 0.0f)) {
                    throw std::runtime_error("resources.json " + textureLabel + " has \"scale\": " +
                        std::to_string(textureResource.scale) + ". A scale must be greater than zero.");
                }
                // Zeroed rather than carried: a relative texture's size is the render resolution times
                // its scale, and leaving a declared size here invites something reading the stale one.
                textureResource.resolutionX = 0;
                textureResource.resolutionY = 0;
            } else if (sizeMode == "fixed") {
                textureResource.sizeMode = TextureSizeMode::Fixed;
                if (!texture.contains("resX") || !texture.contains("resY")) {
                    throw std::runtime_error("resources.json " + textureLabel +
                        " is \"sizeMode\": \"fixed\" but has no resX/resY to be fixed at.");
                }
                textureResource.resolutionX = texture["resX"];
                textureResource.resolutionY = texture["resY"];
            } else {
                throw std::runtime_error("resources.json " + textureLabel + " has unknown \"sizeMode\": \"" +
                    sizeMode + "\". Expected \"relative\" or \"fixed\".");
            }

            core::info("Texture:: texID: {} , name: {} , format: {} , sizeMode: {} , scale: {} , resolution: ({}, {}) , origin: {}",
                        texture["texID"].dump(), texture["name"].dump(), texture["format"].dump(), sizeMode,
                        textureResource.scale, textureResource.resolutionX, textureResource.resolutionY,
                        texture["origin"].dump());
            textures.emplace_back(textureResource);
        }
        return textures;
    }

    // A framebuffer has no size of its own -- it is a list of texture IDs, and its size is its
    // attachments'. Every graphics API requires those attachments to match, so an inconsistent set is
    // invalid by construction and worth refusing at load rather than meeting later as a bind failure
    // or a partly-written target.
    //
    // Checked on the RULE, not on the current pixel size: two relative attachments with different
    // scales agree at some render resolutions and disagree at others, which is the worst version of
    // this bug to ship.
    void validateFrameBufferAttachmentSizes(const std::vector<FrameBuffer>& frameBuffers, const std::vector<Texture>& textures) {
        for (const FrameBuffer& frameBuffer : frameBuffers) {
            const Texture* reference = nullptr;
            for (uint32_t textureID : frameBuffer.TextureIDs) {
                const Texture* current = nullptr;
                for (const Texture& texture : textures) {
                    if (texture.textureID == textureID) { current = &texture; break; }
                }
                if (current == nullptr) {
                    throw std::runtime_error("resources.json framebuffer " + std::to_string(frameBuffer.frameBufferID) +
                        " lists textureID " + std::to_string(textureID) + ", which no texture declares.");
                }
                if (reference == nullptr) { reference = current; continue; }

                const bool sameRule = reference->sizeMode == current->sizeMode &&
                    (reference->sizeMode == TextureSizeMode::Relative
                        ? reference->scale == current->scale
                        : (reference->resolutionX == current->resolutionX &&
                           reference->resolutionY == current->resolutionY));
                if (!sameRule) {
                    throw std::runtime_error("resources.json framebuffer " + std::to_string(frameBuffer.frameBufferID) +
                        " attaches textures that resolve to different sizes: \"" + reference->name + "\" and \"" +
                        current->name + "\". Every attachment of one framebuffer must share the same sizeMode, and "
                        "the same scale (relative) or the same resX/resY (fixed).");
                }
            }
        }
    }

    std::vector<FrameBuffer> loadFrameBuffers(nlohmann::json& resourceData) {
        std::vector<FrameBuffer> frameBuffers;
        for (const auto &frameBuffer : resourceData["framebuffers"]) {
            // A literal, not a std::string: under C++20 fmt checks the format string at compile
            // time, which needs it to be a constant expression.
            core::info("Framebuffer:: fboID: {} , textureIDs: {}",
                        frameBuffer["fboID"].dump(), 
                        frameBuffer["textureIDs"].dump());
            FrameBuffer frameBufferResource;
            frameBufferResource.frameBufferID = frameBuffer["fboID"];
            for (auto &textureID : frameBuffer["textureIDs"]) {
                frameBufferResource.TextureIDs.emplace_back(textureID);
            }
            frameBuffers.emplace_back(frameBufferResource);
        }
        return frameBuffers;
    }

    std::vector<StorageBufferDesc> loadStorageBuffers(nlohmann::json& resourceData) {
        std::vector<StorageBufferDesc> buffers;
        if (!resourceData.contains("buffers")) return buffers;
        for (const auto& buffer : resourceData["buffers"]) {
            StorageBufferDesc desc;
            desc.bufferID = buffer.at("bufferID");
            desc.name = buffer.value("name", "buffer " + std::to_string(desc.bufferID));
            const auto& elements = buffer.at("elements");
            if (elements.is_string()) {
                if (elements.get<std::string>() != "pixels")
                    throw std::runtime_error("buffer \"" + desc.name + "\": \"elements\" is a count or \"pixels\"");
                desc.perPixel = true;
            } else {
                desc.elements = elements;
            }
            desc.stride = buffer.value("stride", 4u);
            if (buffer.contains("clear"))
                for (const auto& word : buffer["clear"]) desc.clear.push_back(word);
            if (desc.stride == 0 || desc.stride % 4 != 0 || (!desc.perPixel && desc.elements == 0))
                throw std::runtime_error("buffer \"" + desc.name + "\": \"stride\" is a whole number of uints, and "
                                         "\"elements\" more than zero");
            if (!desc.perPixel && desc.clear.size() * 4 > size_t(desc.elements) * desc.stride)
                throw std::runtime_error("buffer \"" + desc.name + "\": \"clear\" is longer than the buffer");
            buffers.push_back(std::move(desc));
        }
        return buffers;
    }

    std::vector<RenderPass> loadRenderPasses(nlohmann::json& dependencyGraphData) {
        std::vector<RenderPass> renderPasses;
        uint32_t renderPassID;
        for (const auto &renderPass : dependencyGraphData["renderer"]) {
            core::info("RenderPass:: shaderID: {}, frameBufferInputIDs: {}, resourceTexturesIDs: {}, "
                       "frameBufferOutputID: {}, multiPass: {}",
                        renderPass["shaderID"].dump(), 
                        renderPass["frameBufferInputIDs"].dump(),
                        renderPass["resourceTexturesIDs"].dump(),
                        renderPass["frameBufferOutputID"].dump(),
                        renderPass["multiPass"].dump());
            RenderPass renderPassDescription;
            renderPassDescription.shaderID = renderPass["shaderID"];

            for (auto &frameBufferInputID : renderPass["frameBufferInputIDs"]) {
                renderPassDescription.frameBufferInputIDs.emplace_back(frameBufferInputID);
            }

            for (auto &resourceTextureID : renderPass["resourceTexturesIDs"]) {
                renderPassDescription.textureResourceIDs.emplace_back(resourceTextureID);
            }

            renderPassDescription.frameBufferOutputID = renderPass["frameBufferOutputID"];
            renderPassDescription.multiPass = renderPass["multiPass"];
            const std::string kind = renderPass.contains("kind") ? renderPass["kind"].get<std::string>() : "fragment";
            if (kind != "fragment" && kind != "compute") {
                core::error("render.json: a pass's \"kind\" is \"{}\"; it is \"fragment\" (the default) or \"compute\"", kind);
            }
            renderPassDescription.compute = kind == "compute";
            if (renderPass.contains("bufferIDs"))
                for (const auto& bufferID : renderPass["bufferIDs"]) renderPassDescription.bufferIDs.push_back(bufferID);
            renderPassDescription.dispatchIndirect = renderPass.value("dispatchIndirect", -1);
            if (!renderPassDescription.compute && (!renderPassDescription.bufferIDs.empty() || renderPassDescription.dispatchIndirect >= 0)) {
                throw std::runtime_error("render.json: a fragment pass lists \"bufferIDs\" or \"dispatchIndirect\"; only a "
                                         "compute pass (\"kind\": \"compute\") takes buffers");
            }
            if (renderPassDescription.compute && renderPassDescription.frameBufferOutputID < 0) {
                core::error("render.json: a compute pass cannot write the window (frameBufferOutputID -1); it is run as a "
                            "fragment pass would be, and draws nothing");
            }
            renderPassDescription.multiPassPassNumber = 1; // 0 Unless specified below.
            
            renderPasses.emplace_back(renderPassDescription);
            // i = 1 because multiPassPassNumber should be 1 for the second pass of the shader.
            for(size_t i = 1; i <= renderPassDescription.multiPass; i++) {
                renderPassDescription.multiPassPassNumber = i;
                renderPasses.emplace_back(renderPassDescription);
            }
        }
        return renderPasses;
    }

    RendererSpecification loadRendererSpecification(std::string rendererPath) {
        core::info("loadRendererSpecification: loading from \"{}\"", rendererPath);
        RendererSpecification renderer;
        std::ifstream resourceJSON(rendererPath + "/resources.json");
        std::ifstream dependencyGraphJSON(rendererPath + "/render.json");

        nlohmann::json resourceData = nlohmann::json::parse(resourceJSON);
        nlohmann::json dependencyGraphData = nlohmann::json::parse(dependencyGraphJSON);

        renderer.resources.uniforms = loadUniformTypes(resourceData);
        renderer.resources.shaders = loadShaders(resourceData, rendererPath);
        renderer.resources.textures = loadTextures(resourceData);
        renderer.resources.FrameBuffers = loadFrameBuffers(resourceData);
        renderer.resources.buffers = loadStorageBuffers(resourceData);
        renderer.dependencyGraph.renderPasses = loadRenderPasses(dependencyGraphData);
        for (const RenderPass& pass : renderer.dependencyGraph.renderPasses) {
            std::vector<uint32_t> named = pass.bufferIDs;
            if (pass.dispatchIndirect >= 0) named.push_back(uint32_t(pass.dispatchIndirect));
            for (uint32_t id : named)
                if (std::none_of(renderer.resources.buffers.begin(), renderer.resources.buffers.end(),
                                 [id](const StorageBufferDesc& b) { return b.bufferID == id; }))
                    throw std::runtime_error("render.json: a pass names buffer " + std::to_string(id) +
                                             ", which resources.json's \"buffers\" does not declare");
        }
        renderer.resources.FrameBuffers = setPingPongFrameBuffers(renderer.resources.FrameBuffers, renderer.dependencyGraph.renderPasses);
        renderer.resources.textures = setPingPongTextures(renderer.resources.textures, renderer.dependencyGraph.renderPasses, renderer.resources.FrameBuffers); // Ping pong textures depend on other resources to be specified.

        // The textures a compute pass writes are storage images (docs/plans/compute-passes.md).
        for (const RenderPass& pass : renderer.dependencyGraph.renderPasses) {
            if (!pass.compute) continue;
            for (const FrameBuffer& frameBuffer : renderer.resources.FrameBuffers) {
                if (int(frameBuffer.frameBufferID) != pass.frameBufferOutputID) continue;
                for (Texture& texture : renderer.resources.textures)
                    if (std::find(frameBuffer.TextureIDs.begin(), frameBuffer.TextureIDs.end(), texture.textureID) != frameBuffer.TextureIDs.end())
                        texture.storage = true;
            }
        }

        // Refused here rather than at bind time: a framebuffer whose attachments resolve to different
        // sizes cannot be created correctly at any resolution.
        validateFrameBufferAttachmentSizes(renderer.resources.FrameBuffers, renderer.resources.textures);

        core::render("loadRendererSpecification: {} shaders {} textures {} framebuffers {} renderpasses",
                     renderer.resources.shaders.size(),
                     renderer.resources.textures.size(),
                     renderer.resources.FrameBuffers.size(),
                     renderer.dependencyGraph.renderPasses.size());

        return renderer;
    }
}
