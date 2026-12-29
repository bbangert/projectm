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

#include "ProjectM.hpp"

#include "Logging.hpp"
#include "Preset.hpp"
#include "PresetFactoryManager.hpp"
#include "TimeKeeper.hpp"

#include <Audio/PCM.hpp>

#include <Renderer/CopyTexture.hpp>
#include <Renderer/OpenGL.h>
#include <Renderer/PresetTransition.hpp>
#include <Renderer/ShaderCache.hpp>
#include <Renderer/Texture.hpp>
#include <Renderer/TextureManager.hpp>
#include <Renderer/TouchRenderer.hpp>
#include <Renderer/TransitionShaderManager.hpp>
#include <Renderer/VertexIndexArray.hpp>

#include <UserSprites/SpriteManager.hpp>

#include <array>
#include <cstdlib>
#include <stdexcept>
#include <utility>

namespace libprojectM {

namespace {

/**
 * @brief Saves the framebuffer bindings and the viewport, and restores them when destroyed.
 */
class FramebufferStateGuard
{
public:
    FramebufferStateGuard()
    {
#ifdef USE_GLES2
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &m_drawFramebuffer);
#else
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &m_drawFramebuffer);
        glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &m_readFramebuffer);
#endif
        glGetIntegerv(GL_VIEWPORT, m_viewport.data());
    }

    ~FramebufferStateGuard()
    {
#ifdef USE_GLES2
        Rebind(GL_FRAMEBUFFER, m_drawFramebuffer);
#else
        Rebind(GL_DRAW_FRAMEBUFFER, m_drawFramebuffer);
        Rebind(GL_READ_FRAMEBUFFER, m_readFramebuffer);
#endif
        glViewport(m_viewport[0], m_viewport[1], m_viewport[2], m_viewport[3]);
    }

    FramebufferStateGuard(const FramebufferStateGuard&) = delete;
    auto operator=(const FramebufferStateGuard&) -> FramebufferStateGuard& = delete;

private:
    static void Rebind(GLenum target, GLint framebuffer)
    {
        // A framebuffer deleted meanwhile can't be bound again.
        auto const name = static_cast<GLuint>(framebuffer);
        glBindFramebuffer(target, name == 0 || glIsFramebuffer(name) ? name : 0);
    }

    GLint m_drawFramebuffer{};
#ifndef USE_GLES2
    GLint m_readFramebuffer{};
#endif
    std::array<GLint, 4> m_viewport{};
};

/**
 * @brief Saves the scissor test state and box, and restores them when destroyed.
 */
class ScissorStateGuard
{
public:
    ScissorStateGuard()
        : m_scissorEnabled(glIsEnabled(GL_SCISSOR_TEST))
    {
        glGetIntegerv(GL_SCISSOR_BOX, m_scissorBox.data());
    }

    ~ScissorStateGuard()
    {
        glScissor(m_scissorBox[0], m_scissorBox[1], m_scissorBox[2], m_scissorBox[3]);
        if (m_scissorEnabled)
        {
            glEnable(GL_SCISSOR_TEST);
        }
        else
        {
            glDisable(GL_SCISSOR_TEST);
        }
    }

    ScissorStateGuard(const ScissorStateGuard&) = delete;
    auto operator=(const ScissorStateGuard&) -> ScissorStateGuard& = delete;

private:
    GLboolean m_scissorEnabled{};
    std::array<GLint, 4> m_scissorBox{};
};

} // namespace

ProjectM::ProjectM()
    : m_presetFactoryManager(std::make_unique<PresetFactoryManager>())
{
    Initialize();
}

ProjectM::~ProjectM()
{
    // Can't use "=default" in the header due to unique_ptr requiring the actual type declarations.
}

void ProjectM::PresetSwitchRequestedEvent(bool) const
{
}

void ProjectM::PresetSwitchFailedEvent(const std::string&, const std::string&) const
{
}

void ProjectM::PresetLoadResultEvent(const std::string&, const PresetLoadResult&) const
{
}

void ProjectM::LoadPresetFile(const std::string& presetFilename, bool smoothTransition)
{
    PresetLoadResult result;
    auto preset = CreatePreset(presetFilename, nullptr, result);
    const bool loaded = preset != nullptr && SwitchToPreset(std::move(preset), !smoothTransition, result);

    // After the transition started, so a preset the callbacks load replaces this one.
    ReportPresetLoad(presetFilename, result, loaded);
}

void ProjectM::LoadPresetData(std::istream& presetData, bool smoothTransition)
{
    PresetLoadResult result;
    auto preset = CreatePreset("", &presetData, result);
    const bool loaded = preset != nullptr && SwitchToPreset(std::move(preset), !smoothTransition, result);

    // After the transition started, so a preset the callbacks load replaces this one.
    ReportPresetLoad("", result, loaded);
}

auto ProjectM::PreloadPresetFile(const std::string& presetFilename) -> PresetLoadResult
{
    return PreloadPreset(presetFilename, nullptr);
}

auto ProjectM::PreloadPresetData(std::istream& presetData) -> PresetLoadResult
{
    return PreloadPreset("", &presetData);
}

auto ProjectM::ActivatePreloadedPreset(bool smoothTransition) -> bool
{
    if (!m_preloadedPreset)
    {
        return false;
    }

    const std::string presetFilename = std::move(m_preloadedPresetFilename);
    m_preloadedPresetFilename.clear();
    auto result = m_preloadedPreset->LoadResult();
    if (SwitchToPreset(std::move(m_preloadedPreset), !smoothTransition, result))
    {
        return true;
    }

    // The preload already reported the successful load, so only a failed switch is reported.
    ReportPresetLoad(presetFilename, result, false);
    return false;
}

void ProjectM::DiscardPreloadedPreset()
{
    m_preloadedPreset.reset();
    m_preloadedPresetFilename.clear();
}

auto ProjectM::PreloadPreset(const std::string& presetFilename, std::istream* presetData) -> PresetLoadResult
{
    PresetLoadResult result;
    bool preloaded{false};
    {
        // Destroying, creating and warming up a preset binds its own framebuffers.
        FramebufferStateGuard framebufferState;

        DiscardPreloadedPreset();

        auto preset = CreatePreset(presetFilename, presetData, result);
        if (preset)
        {
            try
            {
                WarmUpPreset(*preset);
                m_preloadedPreset = std::move(preset);
                m_preloadedPresetFilename = presetFilename;
                preloaded = true;
            }
            catch (const std::exception& ex)
            {
                LOG_ERROR(std::string("[ProjectM] Error warming up preset: ") + ex.what());
                result.status = PresetLoadResult::Status::OtherError;
                result.stage = PresetLoadResult::NoStage;
                result.message = ex.what();
            }
        }
    }

    // The callbacks may load or preload another preset.
    ReportPresetLoad(presetFilename, result, preloaded);
    return result;
}

void ProjectM::WarmUpPreset(Preset& preset)
{
    if (m_windowWidth == 0 || m_windowHeight == 0)
    {
        return;
    }

    // One frame clipped to a single pixel: drivers that compile shader variants on the first draw
    // (e.g. Mesa vc4) do it now, at almost no fill cost. Neither expressions nor per-frame random
    // values are evaluated, so the first displayed frame is that of a freshly loaded preset.
    ScissorStateGuard scissorState;
    glEnable(GL_SCISSOR_TEST);
    glScissor(0, 0, 1, 1);
    preset.RenderWarmUpFrame(m_audioStorage.GetFrameAudioData(), GetRenderContext());

    // The clipped frame left mostly unwritten images (feedback buffers, blur textures, motion
    // vector u/v map) for the next one, which must start like a freshly loaded preset.
    glDisable(GL_SCISSOR_TEST);
    preset.ResetFirstFrame();

    glFlush();
}

auto ProjectM::CreatePreset(const std::string& presetFilename, std::istream* presetData,
                            PresetLoadResult& loadResult) -> std::unique_ptr<Preset>
{
    std::unique_ptr<Preset> preset;
    try
    {
        m_textureManager->PurgeTextures();
        if (presetData != nullptr)
        {
            preset = m_presetFactoryManager->CreatePresetFromStream(".milk", *presetData);
        }
        else
        {
            preset = m_presetFactoryManager->CreatePresetFromFile(presetFilename);
        }

        if (preset == nullptr)
        {
            throw std::runtime_error("[ProjectM] The preset factory returned no preset.");
        }

        preset->Initialize(GetRenderContext());
        loadResult = preset->LoadResult();
    }
    catch (const std::exception& ex)
    {
        LOG_ERROR(ex.what());

        loadResult = PresetLoadResult();
        loadResult.status = PresetLoadResult::Status::OtherError;
        loadResult.message = ex.what();
        return nullptr;
    }

    return preset;
}

void ProjectM::ReportPresetLoad(const std::string& presetFilename, const PresetLoadResult& result, bool loaded)
{
    PresetLoadResultEvent(presetFilename, result);
    if (!loaded)
    {
        PresetSwitchFailedEvent(presetFilename, result.message);
    }
}

void ProjectM::SetTexturePaths(std::vector<std::string> texturePaths)
{
    m_textureSearchPaths = std::move(texturePaths);
    m_textureManager = std::make_unique<Renderer::TextureManager>(m_textureSearchPaths);
    if (m_textureLoadCallback)
    {
        m_textureManager->SetTextureLoadCallback(m_textureLoadCallback);
    }
}

void ProjectM::ResetTextures()
{
    m_textureManager = std::make_unique<Renderer::TextureManager>(m_textureSearchPaths);
    if (m_textureLoadCallback)
    {
        m_textureManager->SetTextureLoadCallback(m_textureLoadCallback);
    }
}

void ProjectM::SetPresetShaderCacheDirectory(std::string directory)
{
    m_presetShaderCacheDirectory = std::move(directory);
}

void ProjectM::SetTextureLoadCallback(Renderer::TextureLoadCallback callback)
{
    m_textureLoadCallback = std::move(callback);
    if (m_textureManager)
    {
        m_textureManager->SetTextureLoadCallback(m_textureLoadCallback);
    }
}

void ProjectM::RenderFrame(uint32_t targetFramebufferObject, uint32_t* borrowed, Renderer::FrameTrial* trial)
{
    // Don't render if window area is zero.
    if (m_windowWidth == 0 || m_windowHeight == 0)
    {
        return;
    }

    // Internal images are rendered with the color depth of the target framebuffer.
    m_targetColorBits = (trial || borrowed) ? 8 : QueryColorBits(targetFramebufferObject);

    // Update FPS and other timer values.
    m_timeKeeper->UpdateTimers();

    // Update and retrieve audio data
    m_audioStorage.UpdateFrameAudioData(m_timeKeeper->SecondsSinceLastFrame(), m_frameCount);
    auto audioData = m_audioStorage.GetFrameAudioData();

    // Check if the preset isn't locked, and we've not already notified the user
    if (!m_presetChangeNotified)
    {
        // If preset is done and we're not already switching
        if (m_timeKeeper->PresetProgressA() >= 1.0 && !m_timeKeeper->IsSmoothing())
        {
            m_presetChangeNotified = true;
            PresetSwitchRequestedEvent(false);
        }
        else if (m_hardCutEnabled &&
                 m_frameCount > 50 &&
                 (audioData.vol - m_previousFrameVolume > m_hardCutSensitivity) &&
                 m_timeKeeper->CanHardCut())
        {
            m_presetChangeNotified = true;
            PresetSwitchRequestedEvent(true);
        }
    }

    // If no preset is active, load the idle preset.
    if (!m_activePreset)
    {
        LoadIdlePreset();
        if (!m_activePreset)
        {
            return;
        }

        m_activePreset->Initialize(GetRenderContext());
    }

    if (m_timeKeeper->IsSmoothing() && m_transitioningPreset != nullptr)
    {
        // ToDo: check if new preset is loaded.

        if (m_timeKeeper->SmoothRatio() >= 1.0)
        {
            m_timeKeeper->EndSmoothing();
        }
    }

    auto renderContext = GetRenderContext();

    if (m_transition != nullptr && m_transitioningPreset != nullptr)
    {
        if (m_transition->IsDone(m_timeKeeper->GetFrameTime()))
        {
            m_activePreset = std::move(m_transitioningPreset);
            m_transitioningPreset.reset();
            m_transition.reset();
        }
        else
        {
            m_transitioningPreset->RenderFrame(audioData, renderContext);
        }
    }


    if (trial && !m_transition && !m_transitioningPreset && m_spriteManager->ActiveSpriteCount() == 0)
    {
        renderContext.trial = trial;
    }
    m_activePreset->RenderFrame(audioData, renderContext);
    if (m_touchRenderer) m_touchRenderer->Clear();
    if (trial && trial->direct)
    {
        ++m_frameCount;
        m_previousFrameVolume = audioData.vol;
        return;
    }

    if (borrowed && !m_transition && !m_transitioningPreset && m_spriteManager->ActiveSpriteCount() == 0)
    {
        auto output = m_activePreset->OutputTexture();
        if (output && output->TextureID() != 0)
        {
            *borrowed = output->TextureID();
            ++m_frameCount;
            m_previousFrameVolume = audioData.vol;
            return;
        }
    }


#ifdef USE_GLES2
    glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(targetFramebufferObject));
#else
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(targetFramebufferObject));
#endif
    glViewport(0, 0, renderContext.viewportSizeX, renderContext.viewportSizeY);

#if defined(USE_GLES) && !defined(USE_GLES2)
    // On WebGL2 / Chrome ANGLE, the default framebuffer's draw buffer must
    // be explicitly set to GL_BACK after preset rendering, which may leave
    // per-FBO draw buffer state that leaks into FBO 0 on some drivers.
    if (targetFramebufferObject == 0)
    {
        GLenum backBuf = GL_BACK;
        glDrawBuffers(1, &backBuf);
    }
#endif

    if (m_transition != nullptr && m_transitioningPreset != nullptr)
    {
        m_transition->Draw(*m_activePreset, *m_transitioningPreset, renderContext, audioData, m_timeKeeper->GetFrameTime());
    }
    else
    {
        m_textureCopier->Draw(*renderContext.shaderCache, m_activePreset->OutputTexture(), false, false);
    }

    // Draw user sprites
    m_spriteManager->Draw(audioData, renderContext, targetFramebufferObject, {m_activePreset, m_transitioningPreset});

    m_frameCount++;
    m_previousFrameVolume = audioData.vol;
}

auto ProjectM::QueryColorBits(uint32_t framebufferObject) -> int
{
#ifdef USE_GLES2
    return 8;
#else
    GLint previousFramebuffer{};
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previousFramebuffer);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(framebufferObject));

    // The default framebuffer's color buffer has a different name in OpenGL and OpenGL ES.
#ifdef USE_GLES
    const GLenum defaultColorBuffer = GL_BACK;
#else
    const GLenum defaultColorBuffer = GL_BACK_LEFT;
#endif
    const GLenum attachment = framebufferObject == 0 ? defaultColorBuffer : GL_COLOR_ATTACHMENT0;

    // The size can only be queried if there is a color buffer.
    GLint objectType{GL_NONE};
    GLint redBits{};
    glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, attachment, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &objectType);
    if (objectType != GL_NONE)
    {
        glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, attachment, GL_FRAMEBUFFER_ATTACHMENT_RED_SIZE, &redBits);
    }

    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(previousFramebuffer));

    return redBits > 8 ? redBits : 8;
#endif
}

void ProjectM::Initialize()
{
    // Check OpenGL first before allocating any additional memory.
    CheckGLSLVersion();

    m_timeKeeper = std::make_unique<TimeKeeper>(m_presetDuration,
                                                m_softCutDuration,
                                                m_hardCutDuration,
                                                m_easterEgg);

    m_textureManager = std::make_unique<Renderer::TextureManager>(m_textureSearchPaths);
    m_shaderCache = std::make_unique<Renderer::ShaderCache>();

    m_transitionShaderManager = std::make_unique<Renderer::TransitionShaderManager>();

    m_textureCopier = std::make_unique<Renderer::CopyTexture>();

    m_spriteManager = std::make_unique<UserSprites::SpriteManager>();

    m_touchRenderer = std::make_unique<Renderer::TouchRenderer>();

    m_presetFactoryManager->initialize();

    LoadIdlePreset();

    m_timeKeeper->StartPreset();
}

void ProjectM::CheckGLSLVersion()
{
    auto glslVersion = Renderer::Shader::GetShaderLanguageVersion();

    if (glslVersion.major == 0)
    {
        std::string error = "Could not retrieve OpenGL shader language version. Is OpenGL available and the context initialized?";
        LOG_FATAL(error);
        throw std::runtime_error(error);
    }
#if defined(USE_GLES2)
    // Any GLES 2.0+ context provides GLSL ES 1.00; the loader already verified the context version.
    static_cast<void>(glslVersion);
#elif defined(USE_GLES)
    if (glslVersion.major < 3)
    {
        std::string error = "OpenGL ES shading language version 3.00 or higher is required, but the current context only provides version " + std::to_string(glslVersion.major) + "." + std::to_string(glslVersion.minor) + ".";
        LOG_FATAL(error);
        throw std::runtime_error(error);
    }
#else
    if (glslVersion.major < 3 || (glslVersion.major == 3 && glslVersion.minor < 30))
    {
        std::string error = "OpenGL shading language version 3.30 or higher is required, but the current context only provides version " + std::to_string(glslVersion.major) + "." + std::to_string(glslVersion.minor) + ".";
        LOG_FATAL(error);
        throw std::runtime_error(error);
    }
#endif
}

void ProjectM::LoadIdlePreset()
{
    LoadPresetFile("idle://Geiss & Sperl - Feedback (projectM idle HDR mix).milk", false);
    assert(m_activePreset);
}

void ProjectM::SetWindowSize(uint32_t width, uint32_t height)
{
    /** Stash the new dimensions */
    m_windowWidth = width;
    m_windowHeight = height;
}

auto ProjectM::SwitchToPreset(std::unique_ptr<Preset> preset, bool hardCut, PresetLoadResult& result) -> bool
{
    try
    {
        StartPresetTransition(std::move(preset), hardCut);
        return true;
    }
    catch (const std::exception& ex)
    {
        LOG_ERROR(std::string("[ProjectM] Error switching to preset: ") + ex.what());
        result.message = ex.what();
    }
    catch (...)
    {
        LOG_ERROR("[ProjectM] Unknown error switching to preset.");
        result.message = "Unknown error switching to the preset.";
    }

    result.status = PresetLoadResult::Status::OtherError;
    result.stage = PresetLoadResult::NoStage;
    return false;
}

void ProjectM::StartPresetTransition(std::unique_ptr<Preset>&& preset, bool hardCut)
{
    if (preset == nullptr)
    {
        return;
    }

    // Everything that can throw comes first, so a failure leaves the displayed presets and any
    // running transition as they were. A running transition is finished by this switch, so its
    // destination preset is the image the new preset starts from.
    auto* const previousPreset = m_transitioningPreset != nullptr ? m_transitioningPreset.get() : m_activePreset.get();
    if (previousPreset != nullptr && !m_presetStartClean)
    {
        previousPreset->PrepareOutputTexture();
        preset->DrawInitialImage(previousPreset->OutputTexture(), GetRenderContext());
    }

#ifdef PROJECTM_TEST_HOOKS
    if (std::getenv("PROJECTM_TEST_FAIL_PRESET_SWITCH") != nullptr)
    {
        throw std::runtime_error("Preset switch failure forced by PROJECTM_TEST_FAIL_PRESET_SWITCH.");
    }
#endif

    std::unique_ptr<Renderer::PresetTransition> transition;
    if (!hardCut)
    {
        transition = std::make_unique<Renderer::PresetTransition>(m_transitionShaderManager->RandomTransition(), m_softCutDuration, m_timeKeeper->GetFrameTime());
    }

    m_presetChangeNotified = m_presetLocked;

    // If already in a transition, force immediate completion.
    if (m_transitioningPreset != nullptr)
    {
        m_activePreset = std::move(m_transitioningPreset);
    }

    if (hardCut)
    {
        m_activePreset = std::move(preset);
        m_transition.reset();
        m_timeKeeper->StartPreset();
    }
    else
    {
        m_transitioningPreset = std::move(preset);
        m_transition = std::move(transition);
        m_timeKeeper->StartSmoothing();
    }
}

auto ProjectM::WindowWidth() -> int
{
    return m_windowWidth;
}

auto ProjectM::WindowHeight() -> int
{
    return m_windowHeight;
}

auto ProjectM::AddUserSprite(const std::string& type, const std::string& spriteData) -> uint32_t
{
    return m_spriteManager->Spawn(type, spriteData, GetRenderContext());
}

void ProjectM::DestroyUserSprite(uint32_t spriteIdentifier)
{
    m_spriteManager->Destroy(spriteIdentifier);
}

void ProjectM::DestroyAllUserSprites()
{
    m_spriteManager->DestroyAll();
}

auto ProjectM::UserSpriteCount() const -> uint32_t
{
    return m_spriteManager->ActiveSpriteCount();
}

void ProjectM::SetUserSpriteLimit(uint32_t maxSprites)
{
    m_spriteManager->SpriteSlots(maxSprites);
}

auto ProjectM::UserSpriteLimit() const -> uint32_t
{
    return m_spriteManager->SpriteSlots();
}

auto ProjectM::UserSpriteIdentifiers() const -> std::vector<uint32_t>
{
    return m_spriteManager->ActiveSpriteIdentifiers();
}

auto ProjectM::UserSpriteGetVariableValue(uint32_t spriteId, const std::string& variableName) const -> double
{
    return m_spriteManager->GetSpriteVariableValue(spriteId, variableName);
}

void ProjectM::UserSpriteSetVariableValue(uint32_t spriteId, const std::string& variableName, double value)
{
    m_spriteManager->SetSpriteVariableValue(spriteId, variableName, value);
}

void ProjectM::BurnInTexture(uint32_t openGlTextureId, int left, int top, int width, int height)
{
    if (m_activePreset)
    {
        m_activePreset->BindFramebuffer();
        m_textureCopier->Draw(*m_shaderCache, openGlTextureId, m_windowWidth, m_windowHeight, left, top, width, height);
    }

    if (m_transitioningPreset)
    {
        m_transitioningPreset->BindFramebuffer();
        m_textureCopier->Draw(*m_shaderCache, openGlTextureId, m_windowWidth, m_windowHeight, left, top, width, height);
    }

    Renderer::Framebuffer::Unbind();
}

void ProjectM::SetPresetLocked(bool locked)
{
    // ToDo: Add a preset switch timer separate from the display timer and reset to 0 when
    //       disabling the preset switch lock.
    m_presetLocked = locked;
    m_presetChangeNotified = locked;
}

auto ProjectM::PresetLocked() const -> bool
{
    return m_presetLocked;
}

void ProjectM::SetPresetStartClean(bool enabled)
{
    m_presetStartClean = enabled;
}

auto ProjectM::PresetStartClean() const -> bool
{
    return m_presetStartClean;
}

void ProjectM::SetFrameTime(double secondsSinceStart)
{
    m_timeKeeper->SetFrameTime(secondsSinceStart);
}

double ProjectM::GetFrameTime()
{
    return m_timeKeeper->GetFrameTime();
}

void ProjectM::SetBeatSensitivity(float sensitivity)
{
    m_beatSensitivity = std::min(std::max(0.0f, sensitivity), 2.0f);
}

auto ProjectM::GetBeatSensitivity() const -> float
{
    return m_beatSensitivity;
}

auto ProjectM::SoftCutDuration() const -> double
{
    return m_softCutDuration;
}

void ProjectM::SetSoftCutDuration(double seconds)
{
    m_softCutDuration = seconds;
    m_timeKeeper->ChangeSoftCutDuration(seconds);
}

auto ProjectM::HardCutDuration() const -> double
{
    return m_hardCutDuration;
}

void ProjectM::SetHardCutDuration(double seconds)
{
    m_hardCutDuration = static_cast<int>(seconds);
    m_timeKeeper->ChangeHardCutDuration(seconds);
}

auto ProjectM::HardCutEnabled() const -> bool
{
    return m_hardCutEnabled;
}

void ProjectM::SetHardCutEnabled(bool enabled)
{
    m_hardCutEnabled = enabled;
}

auto ProjectM::HardCutSensitivity() const -> float
{
    return m_hardCutSensitivity;
}

void ProjectM::SetHardCutSensitivity(float sensitivity)
{
    m_hardCutSensitivity = sensitivity;
}

void ProjectM::SetPresetDuration(double seconds)
{
    m_timeKeeper->ChangePresetDuration(seconds);
}

auto ProjectM::PresetDuration() const -> double
{
    return m_timeKeeper->PresetDuration();
}

auto ProjectM::TargetFramesPerSecond() const -> int32_t
{
    return m_targetFps;
}

void ProjectM::SetTargetFramesPerSecond(int32_t fps)
{
    m_targetFps = fps;
}

auto ProjectM::AspectCorrection() const -> bool
{
    return m_aspectCorrection;
}

void ProjectM::SetAspectCorrection(bool enabled)
{
    m_aspectCorrection = enabled;
}

auto ProjectM::EasterEgg() const -> float
{
    return m_easterEgg;
}

void ProjectM::SetEasterEgg(float value)
{
    m_easterEgg = value;
    m_timeKeeper->ChangeEasterEgg(value);
}

void ProjectM::MeshSize(uint32_t& meshResolutionX, uint32_t& meshResolutionY) const
{
    meshResolutionX = m_meshX;
    meshResolutionY = m_meshY;
}

void ProjectM::SetMeshSize(uint32_t meshResolutionX, uint32_t meshResolutionY)
{
    m_meshX = meshResolutionX;
    m_meshY = meshResolutionY;

    if (ConstrainMeshSize(m_meshX, m_meshY))
    {
        LOG_WARN("Mesh size " + std::to_string(meshResolutionX) + "x" + std::to_string(meshResolutionY) +
                 " exceeds the 16-bit vertex indices of OpenGL ES 2.0, using " +
                 std::to_string(m_meshX) + "x" + std::to_string(m_meshY) + ".");
    }
}

auto ProjectM::ConstrainMeshSize(uint32_t& meshResolutionX, uint32_t& meshResolutionY) -> bool
{
    // Need multiples of two, otherwise will not render a horizontal and/or vertical bar in the center of the warp mesh.
    if (meshResolutionX % 2 == 1)
    {
        meshResolutionX++;
    }

    if (meshResolutionY % 2 == 1)
    {
        meshResolutionY++;
    }

    // Constrain per-pixel mesh size to sensible limits
    meshResolutionX = std::max(8u, std::min(300u, meshResolutionX));
    meshResolutionY = std::max(8u, std::min(300u, meshResolutionY));

    bool reduced = false;
#ifdef USE_GLES2
    // The warp mesh has (x + 1) * (y + 1) vertices, drawn with 16-bit indices.
    while (static_cast<size_t>(meshResolutionX + 1) * (meshResolutionY + 1) > Renderer::VertexIndexArray::MaxVertexCount)
    {
        if (meshResolutionX >= meshResolutionY)
        {
            meshResolutionX -= 2;
        }
        else
        {
            meshResolutionY -= 2;
        }
        reduced = true;
    }
#endif
    return reduced;
}

void ProjectM::TexelOffsets(float& texelOffsetX, float& texelOffsetY) const
{
    texelOffsetX = m_texelOffsetX;
    texelOffsetY = m_texelOffsetY;
}

void ProjectM::SetTexelOffsets(float texelOffsetX, float texelOffsetY)
{
    m_texelOffsetX = texelOffsetX;
    m_texelOffsetY = texelOffsetY;
}

auto ProjectM::PCM() -> libprojectM::Audio::PCM&
{
    return m_audioStorage;
}

void ProjectM::Touch(float, float, int, int)
{
    // UNIMPLEMENTED
}

void ProjectM::TouchDrag(float, float, int)
{
    // UNIMPLEMENTED
}

void ProjectM::TouchDestroy(float, float)
{
    // UNIMPLEMENTED
}

void ProjectM::TouchDestroyAll()
{
    // UNIMPLEMENTED
}

void ProjectM::AddTouchPoint(int index, float x, float y, float size, float pressure)
{
    if (m_touchRenderer)
    {
        m_touchRenderer->AddTouch(index, x, y, size, pressure);
    }
}

void ProjectM::ClearTouchPoints()
{
    if (m_touchRenderer)
    {
        m_touchRenderer->Clear();
    }
}

auto ProjectM::GetRenderContext() -> Renderer::RenderContext
{
    Renderer::RenderContext ctx{};
    ctx.viewportSizeX = m_windowWidth;
    ctx.viewportSizeY = m_windowHeight;
    ctx.time = static_cast<float>(m_timeKeeper->GetRunningTime());
    ctx.progress = static_cast<float>(m_timeKeeper->PresetProgressA());
    ctx.fps = static_cast<float>(m_targetFps);
    ctx.frame = m_frameCount;
    ctx.preserveFeedback = (m_feedbackOptions & 1024) != 0;
    ctx.neonMesh = (m_feedbackOptions & 512) != 0;
    ctx.directClassic = (m_feedbackOptions & 256) != 0;
    ctx.meshMath = (m_feedbackOptions & 128) != 0;
    ctx.meshInvariants = (m_feedbackOptions & 64) != 0;
    ctx.meshArithmetic = (m_feedbackOptions & 32) != 0;
    ctx.discardTiles = (m_feedbackOptions & 16) != 0;
    ctx.foldFlips = (m_feedbackOptions & 8) != 0;
    ctx.flipDraws = &m_flipDraws;
    ctx.cacheFlip = (m_feedbackOptions & 1) != 0;
    ctx.omitUnusedVectors = (m_feedbackOptions & 2) != 0;
    ctx.retainGeometry = (m_feedbackOptions & 4) != 0;
    ctx.aspectX = (m_windowHeight > m_windowWidth) ? static_cast<float>(m_windowWidth) / static_cast<float>(m_windowHeight) : 1.0f;
    ctx.aspectY = (m_windowWidth > m_windowHeight) ? static_cast<float>(m_windowHeight) / static_cast<float>(m_windowWidth) : 1.0f;
    ctx.invAspectX = 1.0f / ctx.aspectX;
    ctx.invAspectY = 1.0f / ctx.aspectY;

    ctx.perPixelMeshX = static_cast<int>(m_meshX);
    ctx.perPixelMeshY = static_cast<int>(m_meshY);

    ctx.texelOffsetX = m_texelOffsetX;
    ctx.texelOffsetY = m_texelOffsetY;

    ctx.targetColorBits = m_targetColorBits;

    ctx.textureManager = m_textureManager.get();
    ctx.shaderCache = m_shaderCache.get();
    ctx.presetShaderCacheDirectory = &m_presetShaderCacheDirectory;
    ctx.touchRenderer = m_touchRenderer.get();

    if (m_transition)
    {
        ctx.blendProgress = m_transition->Progress(ctx.time);
    }
    else
    {
        ctx.blendProgress = 0.0;
    }

    return ctx;
}

} // namespace libprojectM
