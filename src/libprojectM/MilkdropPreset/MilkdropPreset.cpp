/**
 * projectM -- Milkdrop-esque visualisation SDK
 * Copyright (C)2003-2004 projectM Team
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
 * See 'LICENSE.txt' included within this release
 *
 */

#include "MilkdropPreset.hpp"

#include "Factory.hpp"
#include "MilkdropPresetExceptions.hpp"
#include "PresetFileParser.hpp"

#include <Logging.hpp>
#include <Renderer/TouchRenderer.hpp>

#include <cstring>

#include <array>
#include <cctype>

namespace libprojectM {
namespace MilkdropPreset {

namespace {

/**
 * @brief Returns whether 16-bit floating-point textures can be rendered to.
 *
 * Always true in OpenGL 3.3 and OpenGL ES 3.2. OpenGL ES 3.0 and 3.1 can only render to them with
 * the EXT_color_buffer_float or EXT_color_buffer_half_float extension.
 */
#ifndef USE_GLES2
auto CanRenderToHalfFloat() -> bool
{
#ifdef USE_GLES
    if (GLAD_GL_ES_VERSION_3_2)
    {
        return true;
    }

    GLint extensionCount{};
    glGetIntegerv(GL_NUM_EXTENSIONS, &extensionCount);
    for (GLint index = 0; index < extensionCount; index++)
    {
        const auto* extension = reinterpret_cast<const char*>(glGetStringi(GL_EXTENSIONS, static_cast<GLuint>(index)));
        if (extension != nullptr &&
            (std::strcmp(extension, "GL_EXT_color_buffer_float") == 0 ||
             std::strcmp(extension, "GL_EXT_color_buffer_half_float") == 0))
        {
            return true;
        }
    }

    return false;
#else
    return true;
#endif
}

#endif
} // anonymous namespace

MilkdropPreset::MilkdropPreset(const std::string& absoluteFilePath)
    : m_absoluteFilePath(absoluteFilePath)
    , m_perFrameContext(m_state.globalMemory, &m_state.globalRegisters)
    , m_perPixelContext(m_state.globalMemory, &m_state.globalRegisters)
    , m_motionVectors(m_state)
    , m_waveform(m_state)
    , m_darkenCenter(m_state)
    , m_border(m_state)
{
    Load(absoluteFilePath);
}

MilkdropPreset::MilkdropPreset(std::istream& presetData)
    : m_perFrameContext(m_state.globalMemory, &m_state.globalRegisters)
    , m_perPixelContext(m_state.globalMemory, &m_state.globalRegisters)
    , m_motionVectors(m_state)
    , m_waveform(m_state)
    , m_darkenCenter(m_state)
    , m_border(m_state)
{
    Load(presetData);
}

void MilkdropPreset::Initialize(const Renderer::RenderContext& renderContext)
{
    assert(renderContext.textureManager);
    m_state.renderContext = renderContext;
    m_state.blurTexture.Initialize(renderContext);
    m_state.LoadShaders();

    // Initialize variables and code now we have a proper render state.
    CompileCodeAndRunInitExpressions();

#ifndef USE_GLES2
    // The next frame reads this frame's map. Only omit it if the preset
    // cannot enable vectors, including through case-insensitive EEL code.
    if (renderContext.omitUnusedVectors && m_state.mvA == 0.0f)
    {
        auto code = m_state.perFrameInitCode.Code() + "\n" + m_state.perFrameCode.Code();
        for (auto& c : code)
        {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        if (code.find("mv_a") == std::string::npos)
        {
            m_motionVectorUVMap.reset();
        }
    }
#endif

    // Update framebuffer and texture sizes if needed
    m_framebuffer.SetSize(renderContext.viewportSizeX, renderContext.viewportSizeY);
    if (m_motionVectorUVMap)
    {
        m_motionVectorUVMap->SetSize(renderContext.viewportSizeX, renderContext.viewportSizeY);
    }
    if (m_state.mainTexture.expired())
    {
        m_state.mainTexture = m_framebuffer.GetColorAttachmentTexture(1, 0);
    }

    m_perPixelMesh.CompileWarpShader(m_state);
    m_finalComposite.CompileCompositeShader(m_state);
}

auto MilkdropPreset::LoadResult() const -> PresetLoadResult
{
    PresetLoadResult result;

    auto addStage = [&result](uint32_t stage, const ShaderStageResult& stageResult, const MilkdropShader* activeShader) {
        if (activeShader != nullptr)
        {
            result.shaderStages |= stage;
            if (activeShader->LoadedFromCache())
            {
                result.cachedStages |= stage;
            }
        }

        if (!stageResult.failed || result.status != PresetLoadResult::Status::Ok)
        {
            return;
        }

        switch (stageResult.kind)
        {
            case Renderer::ShaderException::Kind::Translate:
                result.status = PresetLoadResult::Status::TranslateError;
                break;
            case Renderer::ShaderException::Kind::Compile:
                result.status = PresetLoadResult::Status::CompileError;
                break;
            case Renderer::ShaderException::Kind::Link:
                result.status = PresetLoadResult::Status::LinkError;
                break;
            case Renderer::ShaderException::Kind::Other:
                result.status = PresetLoadResult::Status::OtherError;
                break;
        }
        result.stage = stage;
        result.message = stageResult.message;
    };

    addStage(PresetLoadResult::WarpStage, m_perPixelMesh.WarpShaderResult(), m_perPixelMesh.WarpShader());
    addStage(PresetLoadResult::CompositeStage, m_finalComposite.CompositeShaderResult(), m_finalComposite.CompositeShader());

    return result;
}

void MilkdropPreset::RenderWarmUpFrame(const libprojectM::Audio::FrameAudioData& audioData, const Renderer::RenderContext& renderContext)
{
    m_state.warmUpFrame = true;
    try
    {
        RenderFrame(audioData, renderContext);
    }
    catch (...)
    {
        m_state.warmUpFrame = false;
        throw;
    }
    m_state.warmUpFrame = false;
}

void MilkdropPreset::ResetFirstFrame()
{
    // Skips the motion vectors, which read the u/v map before the next warp writes all of it.
    m_isFirstFrame = true;

    m_state.blurTexture.Reset();
    m_waveform.Reset();

    // Blank like newly allocated buffers, for a preset that starts clean or without an initial image.
    std::array<GLfloat, 4> clearColor{};
    glGetFloatv(GL_COLOR_CLEAR_VALUE, clearColor.data());
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    m_framebuffer.BindDraw(m_previousFrameBuffer);
    glClear(GL_COLOR_BUFFER_BIT);
    m_framebuffer.BindDraw(m_currentFrameBuffer);
    glClear(GL_COLOR_BUFFER_BIT);
    glClearColor(clearColor[0], clearColor[1], clearColor[2], clearColor[3]);
}

void MilkdropPreset::RenderFrame(const libprojectM::Audio::FrameAudioData& audioData, const Renderer::RenderContext& renderContext)
{
    m_state.audioData = audioData;
    m_state.renderContext = renderContext;

    // Retain feedback across a live resolution trial, including its rollback.
    // The other attachment is only observable when a shader can discard.
    const bool preserve = renderContext.preserveFeedback && !m_state.warmUpFrame && !m_isFirstFrame &&
                          (m_framebuffer.Width() != renderContext.viewportSizeX ||
                           m_framebuffer.Height() != renderContext.viewportSizeY);
    if (preserve)
    {
        const auto previous = m_framebuffer.GetColorAttachmentTexture(m_previousFrameBuffer, 0);
        const auto current = m_framebuffer.GetColorAttachmentTexture(m_currentFrameBuffer, 0);
        m_framebuffer.SetSize(renderContext.viewportSizeX, renderContext.viewportSizeY);
        glViewport(0, 0, renderContext.viewportSizeX, renderContext.viewportSizeY);
        m_flipTexture.Draw(*renderContext.shaderCache, previous, m_framebuffer, m_previousFrameBuffer);
        const auto* warp = m_perPixelMesh.WarpShader();
        const auto* composite = m_finalComposite.CompositeShader();
        if ((warp && !warp->WritesAllPixels()) || (composite && !composite->WritesAllPixels()))
        {
            m_flipTexture.Draw(*renderContext.shaderCache, current, m_framebuffer, m_currentFrameBuffer);
        }
    }

    // Update framebuffer and u/v texture size if needed
    if (preserve || m_framebuffer.SetSize(renderContext.viewportSizeX, renderContext.viewportSizeY))
    {
        if (m_motionVectorUVMap)
        {
            m_motionVectorUVMap->SetSize(renderContext.viewportSizeX, renderContext.viewportSizeY);
        }
        m_isFirstFrame = true;
    }

    // Use the color depth of the target framebuffer for all images of the preset.
    UpdateColorFormat(Renderer::RenderTargetColorFormat(renderContext.targetColorBits));

    m_state.mainTexture = m_framebuffer.GetColorAttachmentTexture(m_previousFrameBuffer, 0);

    // First evaluate per-frame code
    PerFrameUpdate();

    glViewport(0, 0, renderContext.viewportSizeX, renderContext.viewportSizeY);

    m_framebuffer.Bind(m_previousFrameBuffer);
    // Motion vector field. Drawn to the previous frame texture before warping it.
    // Only do it after drawing one frame after init or resize.
    if (!m_isFirstFrame)
    {
#ifdef USE_GLES2
        m_motionVectors.Draw(m_perFrameContext, m_perPixelMesh.LastWarpUVs());
#else
        m_motionVectors.Draw(m_perFrameContext, m_motionVectorUVMap ? m_motionVectorUVMap->Texture() : nullptr);
#endif
    }

    // Motion vectors have already modified the feedback source.
    const auto* warp = m_perPixelMesh.WarpShader();
    m_state.nativeWarp = warp ? warp->SamplesNative() : renderContext.foldFlips;
    if (!m_state.nativeWarp)
    {
        if (!m_flipValid || m_isFirstFrame || !(*m_perFrameContext.mv_a < 0.0001f))
        {
            if (renderContext.flipDraws) ++*renderContext.flipDraws;
            m_flipTexture.Draw(*renderContext.shaderCache, m_framebuffer.GetColorAttachmentTexture(m_previousFrameBuffer, 0), nullptr, true, false);
        }
        m_state.mainTexture = m_flipTexture.Texture();
    }
    m_flipValid = false;

    // We now draw to the current framebuffer.
    m_framebuffer.Bind(m_currentFrameBuffer);

    if (m_motionVectorUVMap)
    {
        // Add motion vector u/v texture for the warp mesh draw and clean both buffers.
        m_framebuffer.SetAttachment(m_currentFrameBuffer, 1, m_motionVectorUVMap);
    }

    // A full clear lets tile renderers skip loading the stale destination.
    // Feedback lives in the other framebuffer. The warp also overwrites UVs.
    if (renderContext.discardTiles && (!warp || warp->WritesAllPixels()))
    {
        glClear(GL_COLOR_BUFFER_BIT);
    }

    // Draw previous frame image warped via per-pixel mesh and warp shader
    m_perPixelMesh.Draw(m_state, m_perFrameContext, m_perPixelContext);

    if (m_motionVectorUVMap)
    {
        // Remove the u/v texture from the framebuffer.
        m_framebuffer.RemoveColorAttachment(m_currentFrameBuffer, 1);
    }

    // Update blur textures
    {
        const auto warpedImage = m_framebuffer.GetColorAttachmentTexture(m_previousFrameBuffer, 0);
        assert(warpedImage.get());
        m_state.blurTexture.Update(*warpedImage, m_perFrameContext);
    }

    // Draw audio-data-related stuff
    for (auto& shape : m_customShapes)
    {
        shape->Draw();
    }
    for (auto& wave : m_customWaveforms)
    {
        wave->Draw(m_perFrameContext);
    }
    m_waveform.Draw(m_perFrameContext);

    // Done in DrawSprites() in Milkdrop
    if (*m_perFrameContext.darken_center > 0)
    {
        m_darkenCenter.Draw();
    }
    m_border.Draw(m_perFrameContext);

    // Draw interactive finger touch waveforms into the preset FBO before compositing
    if (renderContext.touchRenderer != nullptr)
    {
        renderContext.touchRenderer->Draw(audioData, renderContext);
    }

    const auto* composite = m_finalComposite.CompositeShader();
    const bool nativeComposite = composite ? composite->SamplesNative() : renderContext.foldFlips;
    if (nativeComposite)
    {
        m_state.mainTexture = m_framebuffer.GetColorAttachmentTexture(m_currentFrameBuffer, 0);
    }
    else
    {
        if (renderContext.flipDraws) ++*renderContext.flipDraws;
        m_flipTexture.Draw(*renderContext.shaderCache, m_framebuffer.GetColorAttachmentTexture(m_currentFrameBuffer, 0), nullptr, true, false);
        m_state.mainTexture = m_flipTexture.Texture();
    }

    // We no longer need the previous frame image, use it to render the final composite.
    auto* trial = renderContext.trial;
    m_state.renderContext.trial = nullptr;
    // The composite target becomes the next warp destination after the swap.
    // Both stages need its history if they can discard pixels.
    // Classic echo and gamma start with a full-screen overwrite. Without
    // folded flips they still need the internal post-composite flip.
    const bool directComposite = composite ? composite->SupportsDirectOutput()
                                           : renderContext.directClassic && nativeComposite && m_state.gammaAdj >= 0.0f;
    m_direct = trial && trial->y >= 0 && directComposite && (!warp || warp->WritesAllPixels());
    if (trial)
    {
        trial->direct = m_direct;
        trial->adaptable = m_adaptable;
    }
    if (m_direct)
    {
        glBindFramebuffer(GL_FRAMEBUFFER, trial->destination);
        glViewport(0, trial->y, trial->width > 0 ? trial->width : renderContext.viewportSizeX,
                   trial->height > 0 ? trial->height : renderContext.viewportSizeY);
    }
    else
    {
        m_framebuffer.BindRead(m_currentFrameBuffer);
        m_framebuffer.BindDraw(m_previousFrameBuffer);
    }

    if (renderContext.discardTiles && (!composite || composite->WritesAllPixels()))
    {
        if (!m_direct)
        {
            glClear(GL_COLOR_BUFFER_BIT);
        }
#if defined(USE_GLES) && !defined(USE_GLES2)
        else if (trial->destination == 0)
        {
            // Only the scanout crop is displayed. Never invalidate a caller's
            // FBO, which may contain other content outside the viewport.
            const GLenum color = GL_COLOR;
            glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, &color);
        }
#endif
    }
    m_finalComposite.Draw(m_state, m_perFrameContext);

    if (!nativeComposite && !m_finalComposite.HasCompositeShader())
    {
        if (renderContext.flipDraws) ++*renderContext.flipDraws;
        // Flip texture again in "previous" framebuffer as old-school effects are still upside down.
        m_flipTexture.Draw(*renderContext.shaderCache, m_framebuffer.GetColorAttachmentTexture(m_previousFrameBuffer, 0), m_framebuffer, m_previousFrameBuffer, true, false);
    }

    // Classic compositing swaps out the scratch texture. A warm-up draw
    // only covers a scissored pixel and must never seed the cache.
    m_flipValid = !nativeComposite && renderContext.cacheFlip && !m_state.warmUpFrame && m_finalComposite.HasCompositeShader();

    // Swap framebuffer IDs for the next frame.
    std::swap(m_currentFrameBuffer, m_previousFrameBuffer);

    m_isFirstFrame = false;
}

void MilkdropPreset::PrepareOutputTexture()
{
    if (!m_direct) return;
    m_framebuffer.Bind(m_currentFrameBuffer);
    glViewport(0, 0, m_framebuffer.Width(), m_framebuffer.Height());
    if (m_finalComposite.HasCompositeShader())
    {
        m_finalComposite.Replay(m_state);
    }
    else
    {
        // Classic effects depend only on the retained frame state.
        m_finalComposite.Draw(m_state, m_perFrameContext);
    }
    Renderer::Framebuffer::Unbind();
    m_direct = false;
}

void MilkdropPreset::UpdateColorFormat(const Renderer::ColorFormat& colorFormat)
{
    // The flip texture swaps its attachment with those of the framebuffer, so all three are checked.
    bool changed = false;
    for (int framebufferIndex = 0; framebufferIndex < 2; framebufferIndex++)
    {
        changed |= m_framebuffer.SetColorAttachmentFormat(framebufferIndex, 0, colorFormat.internalFormat, colorFormat.format, colorFormat.type);
    }
    m_flipTexture.SetColorFormat(colorFormat);
    m_state.blurTexture.SetColorFormat(colorFormat);

    if (changed)
    {
        // The previous image is lost, like after resizing.
        m_isFirstFrame = true;
    }
}

auto MilkdropPreset::OutputTexture() const -> std::shared_ptr<Renderer::Texture>
{
    // the composited image is always stored in the "current" framebuffer after a frame is rendered.
    return m_framebuffer.GetColorAttachmentTexture(m_currentFrameBuffer, 0);
}

void MilkdropPreset::DrawInitialImage(const std::shared_ptr<Renderer::Texture>& image, const Renderer::RenderContext& renderContext)
{
    m_framebuffer.SetSize(renderContext.viewportSizeX, renderContext.viewportSizeY);

    m_flipValid = false;
    // Render to previous framebuffer, as this is the image used to draw the next frame on.
    m_flipTexture.Draw(*renderContext.shaderCache, image, m_framebuffer, m_previousFrameBuffer);
}

void MilkdropPreset::BindFramebuffer()
{
    // External sprite or burn-in writes can modify feedback.
    m_flipValid = false;
    if (m_framebuffer.Width() > 0 && m_framebuffer.Height() > 0)
    {
        m_framebuffer.BindDraw(m_previousFrameBuffer);
    }
}

void MilkdropPreset::PerFrameUpdate()
{
    m_perFrameContext.LoadStateVariables(m_state);
    m_perPixelContext.LoadStateReadOnlyVariables(m_state, m_perFrameContext);

    if (!m_state.warmUpFrame)
    {
        m_perFrameContext.ExecutePerFrameCode();
    }

    m_perPixelContext.LoadPerFrameQVariables(m_state, m_perFrameContext);

    // Clamp gamma and echo zoom values
    *m_perFrameContext.gamma = std::max(0.0, std::min(8.0, *m_perFrameContext.gamma));
    *m_perFrameContext.echo_zoom = std::max(0.001, std::min(1000.0, *m_perFrameContext.echo_zoom));
}

void MilkdropPreset::Load(const std::string& pathname)
{
    LOG_DEBUG("[MilkdropPreset] Loading preset from file \"" + pathname + "\".")

    SetFilename(ParseFilename(pathname));

    PresetFileParser parser;

    if (!parser.Read(pathname))
    {
        const std::string error = "[MilkdropPreset] Could not parse preset file \"" + pathname + "\".";
        LOG_ERROR(error)
        throw MilkdropPresetLoadException(error);
    }

    InitializePreset(parser);
}

void MilkdropPreset::Load(std::istream& stream)
{
    LOG_DEBUG("[MilkdropPreset] Loading preset from stream.");

    PresetFileParser parser;

    if (!parser.Read(stream))
    {
        const std::string error =  "[MilkdropPreset] Could not parse preset data.";
        LOG_ERROR(error)
        throw MilkdropPresetLoadException(error);
    }

    InitializePreset(parser);
}

void MilkdropPreset::InitializePreset(PresetFileParser& parsedFile)
{
    // Create the offscreen rendering surfaces.
#ifndef USE_GLES2
    // The motion vector u/v map stores texture coordinates. If half floats can't be rendered to,
    // 10 bits per coordinate are still enough for the motion vector start points.
    if (CanRenderToHalfFloat())
    {
        m_motionVectorUVMap = std::make_shared<Renderer::TextureAttachment>(GL_RG16F, GL_RG, GL_FLOAT, 0, 0);
    }
    else
    {
        m_motionVectorUVMap = std::make_shared<Renderer::TextureAttachment>(GL_RGB10_A2, GL_RGBA, GL_UNSIGNED_INT_2_10_10_10_REV, 0, 0);
    }
#endif
    m_framebuffer.CreateColorAttachment(0, 0); // Main image 1
    m_framebuffer.CreateColorAttachment(1, 0); // Main image 2

    Renderer::Framebuffer::Unbind();

    // Load global init variables into the state
    m_state.Initialize(parsedFile);

    // Avoid changing the number of executions for shared/stateful expressions.
    auto pixel = m_state.perPixelCode.Code();
    for (auto& c : pixel) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    auto frame = m_state.perFrameInitCode.Code() + "\n" + m_state.perFrameCode.Code();
    for (auto& c : frame) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    m_adaptable = frame.find("mesh") == std::string::npos && !pixel.empty() && pixel.find("reg") == std::string::npos &&
                  pixel.find("megabuf") == std::string::npos && pixel.find("rand") == std::string::npos &&
                  pixel.find("mesh") == std::string::npos && pixel.find('[') == std::string::npos;

    // Register code context variables
    m_perFrameContext.RegisterBuiltinVariables();
    m_perPixelContext.RegisterBuiltinVariables();

    // Custom waveforms:
    for (int i = 0; i < CustomWaveformCount; i++)
    {
        auto wave = std::make_unique<CustomWaveform>(m_state);
        wave->Initialize(parsedFile, i);
        m_customWaveforms[i] = std::move(wave);
    }

    // Custom shapes:
    for (int i = 0; i < CustomShapeCount; i++)
    {
        auto shape = std::make_unique<CustomShape>(m_state);
        shape->Initialize(parsedFile, i);
        m_customShapes[i] = std::move(shape);
    }

    // Preload shaders
    LoadShaderCode();
}

void MilkdropPreset::CompileCodeAndRunInitExpressions()
{
    // Per-frame init and code
    m_perFrameContext.LoadStateVariables(m_state);
    m_perFrameContext.EvaluateInitCode(m_state);
    m_perFrameContext.CompilePerFrameCode(m_state.perFrameCode);

    // Per-vertex code
    m_perPixelContext.CompilePerPixelCode(m_state.perPixelCode, m_state.renderContext.meshArithmetic,
                                           m_state.renderContext.meshInvariants, m_state.renderContext.meshMath,
                                           m_state.renderContext.neonMesh);

    for (int i = 0; i < CustomWaveformCount; i++)
    {
        auto& wave = m_customWaveforms[i];
        wave->CompileCodeAndRunInitExpressions(m_perFrameContext);
    }

    for (int i = 0; i < CustomShapeCount; i++)
    {
        auto& shape = m_customShapes[i];
        shape->CompileCodeAndRunInitExpressions();
    }
}

void MilkdropPreset::LoadShaderCode()
{
    m_perPixelMesh.LoadWarpShader(m_state);
    m_finalComposite.LoadCompositeShader(m_state);
}

auto MilkdropPreset::ParseFilename(const std::string& filename) -> std::string
{
    const std::size_t start = filename.find_last_of('/');

    if (start == std::string::npos || start >= (filename.length() - 1))
    {
        return "";
    }

    return filename.substr(start + 1, filename.length());
}


} // namespace MilkdropPreset
} // namespace libprojectM
