#include "MilkdropShader.hpp"

#include "PresetState.hpp"
#include "Utils.hpp"

#include <MilkdropStaticShaders.hpp>

#include <Logging.hpp>

#ifdef USE_GLES2
#include <Renderer/Platform/GladLoader.hpp>
#endif

#include <glm/gtc/matrix_transform.hpp>
#include <glm/mat4x4.hpp>

#include <algorithm>
#include <set>

namespace libprojectM {
namespace MilkdropPreset {

using libprojectM::MilkdropPreset::MilkdropStaticShaders;

void ShaderStageResult::RecordFailure(const Renderer::ShaderException& exception)
{
    if (failed)
    {
        message.append(" Fallback: ").append(exception.message());
        return;
    }

    failed = true;
    kind = exception.kind();
    message = exception.message();
}

static auto floatRand = []() { return static_cast<float>(rand() % 7381) / 7380.0f; };

MilkdropShader::MilkdropShader(ShaderType type)
    : m_type(type)
    , m_randValues({floatRand(), floatRand(), floatRand(), floatRand()})
{
    unsigned int index = 0;
    do
    {
        for (int i = 0; i < 4; i++)
        {
            float const m_randTranslationMult = 1;
            float const rotMult = 0.9f * powf(index / 8.0f, 3.2f);
            m_randTranslation[index].x = (floatRand() * 2 - 1) * m_randTranslationMult;
            m_randTranslation[index].y = (floatRand() * 2 - 1) * m_randTranslationMult;
            m_randTranslation[index].z = (floatRand() * 2 - 1) * m_randTranslationMult;
            m_randRotationCenters[index].x = floatRand() * 6.28f;
            m_randRotationCenters[index].y = floatRand() * 6.28f;
            m_randRotationCenters[index].z = floatRand() * 6.28f;
            m_randRotationSpeeds[index].x = (floatRand() * 2 - 1) * rotMult;
            m_randRotationSpeeds[index].y = (floatRand() * 2 - 1) * rotMult;
            m_randRotationSpeeds[index].z = (floatRand() * 2 - 1) * rotMult;
            index++;
        }
    } while (index < sizeof(m_randTranslation) / sizeof(m_randTranslation[0]));
}

void MilkdropShader::LoadCode(const std::string& presetShaderCode)
{
    m_fragmentShaderCode = presetShaderCode;

    m_samplers = PresetShaderTranslator::GetReferencedSamplers(m_fragmentShaderCode);
    m_preprocessedCode = PresetShaderTranslator::PreprocessPresetShader(Stage(), PresetShaderTranslator::RuntimeTarget(), m_fragmentShaderCode);
}

void MilkdropShader::LoadTexturesAndCompile(PresetState& presetState)
{
    // Now request the textures and descriptors from the texture manager.
    for (const auto* group : {&m_samplers.names, &m_samplers.unprefixed})
    {
        const auto first = m_textureSamplerDescriptors.size();
        for (const auto& name : *group)
        {
            auto const samplerClass = PresetShaderTranslator::ClassifySampler(name);
            switch (samplerClass.kind)
            {
                case PresetShaderTranslator::SamplerKind::Main: {
                    Renderer::TextureSamplerDescriptor desc(presetState.mainTexture.lock(),
                                                            presetState.renderContext.textureManager->GetSampler(name),
                                                            name,
                                                            "main");
                    m_mainTextureDescriptors.push_back(std::move(desc));
                    continue;
                }

                case PresetShaderTranslator::SamplerKind::Blur:
                    UpdateMaxBlurLevel(static_cast<BlurTexture::BlurLevel>(samplerClass.blurLevel));
                    continue;

                case PresetShaderTranslator::SamplerKind::Random: {
                    // First look up the random texture index in the preset state so the texture matches between warp and composite shaders
                    int const randomSlot = samplerClass.randomSlot;
                    if (presetState.randomTextureDescriptors.find(randomSlot) != presetState.randomTextureDescriptors.end())
                    {
                        // Use existing texture descriptor.
                        m_textureSamplerDescriptors.push_back(presetState.randomTextureDescriptors.at(randomSlot));
                        continue;
                    }

                    // Slot empty, request a new random texture.
                    auto desc = presetState.renderContext.textureManager->GetRandomTexture(name);

                    // Also store a copy in preset state!
                    presetState.randomTextureDescriptors.insert({randomSlot, desc});

                    m_textureSamplerDescriptors.push_back(std::move(desc));
                    continue;
                }

                case PresetShaderTranslator::SamplerKind::Texture:
                    break;
            }

            auto desc = presetState.renderContext.textureManager->GetTexture(name);
            m_textureSamplerDescriptors.push_back(std::move(desc));
        }

        if (group == &m_samplers.unprefixed)
        {
            for (auto index = first; index < m_textureSamplerDescriptors.size(); ++index)
            {
                m_textureSamplerDescriptors[index].PrefixSampler(false);
            }
        }
    }

    // Now that we have the textures, transpile the code.
    TranspileHLSLShader(presetState, m_preprocessedCode);

    // Update blur texture level if shader was compiled successfully.
    presetState.blurTexture.SetRequiredBlurLevel(MaxBlurLevel());
}

void MilkdropShader::LoadVariables(const PresetState& presetState, const PerFrameContext& perFrameContext,
                                   const Renderer::Sampler* mainSamplerOverride)
{
    // These are the inputs: http://www.geisswerks.com/milkdrop/milkdrop_preset_authoring.html#3f6

    auto floatTime = static_cast<float>(presetState.renderContext.time);
    auto timeSincePresetStartWrapped = floatTime - static_cast<int>(floatTime / 10000.0) * 10000;
    auto mipX = logf(static_cast<float>(presetState.renderContext.viewportSizeX)) / logf(2.0f);
    auto mipY = logf(static_cast<float>(presetState.renderContext.viewportSizeY)) / logf(2.0f);
    auto mipAvg = 0.5f * (mipX + mipY);

    BlurTexture::Values blurMin;
    BlurTexture::Values blurMax;
    BlurTexture::GetSafeBlurMinMaxValues(perFrameContext, blurMin, blurMax);

    m_shader.Bind();

    m_shader.SetUniformMat4x4("vertex_transformation", PresetState::orthogonalProjection);

    glm::vec4 randFrame{};
    if (!presetState.warmUpFrame)
    {
        randFrame = {floatRand(), floatRand(), floatRand(), floatRand()};
    }
    m_shader.SetUniformFloat4("rand_frame", randFrame);
    m_shader.SetUniformFloat4("rand_preset", {m_randValues[0],
                                              m_randValues[1],
                                              m_randValues[2],
                                              m_randValues[3]});

    m_shader.SetUniformFloat4("_c0", {presetState.renderContext.aspectX,
                                      presetState.renderContext.aspectY,
                                      1.0f / presetState.renderContext.aspectX,
                                      1.0f / presetState.renderContext.aspectY});
    m_shader.SetUniformFloat4("_c1", {0.0,
                                      0.0,
                                      0.0,
                                      0.0});
    m_shader.SetUniformFloat4("_c2", {timeSincePresetStartWrapped,
                                      presetState.renderContext.fps,
                                      presetState.renderContext.frame,
                                      presetState.renderContext.progress});
    m_shader.SetUniformFloat4("_c3", {presetState.audioData.bass,
                                      presetState.audioData.mid,
                                      presetState.audioData.treb,
                                      presetState.audioData.vol});
    m_shader.SetUniformFloat4("_c4", {presetState.audioData.bassAtt,
                                      presetState.audioData.midAtt,
                                      presetState.audioData.trebAtt,
                                      presetState.audioData.volAtt});
    m_shader.SetUniformFloat4("_c5", {blurMax[0] - blurMin[0],
                                      blurMin[0],
                                      blurMax[1] - blurMin[1],
                                      blurMin[1]});
    m_shader.SetUniformFloat4("_c6", {blurMax[2] - blurMin[2],
                                      blurMin[2],
                                      blurMin[0],
                                      blurMax[0]});
#ifdef PROJECTM_TEXEL_OFFSETS
    if (m_texelOffsets)
    {
        const float x = 1.0f / static_cast<float>(presetState.renderContext.viewportSizeX);
        const float y = 1.0f / static_cast<float>(presetState.renderContext.viewportSizeY);
        m_shader.SetUniformFloat4("pmTexelOffsets", {4 * x, 4 * y, 12 * x, 12 * y});
    }
#endif
    m_shader.SetUniformFloat4("_c7", {presetState.renderContext.viewportSizeX,
                                      presetState.renderContext.viewportSizeY,
                                      1.0f / static_cast<float>(presetState.renderContext.viewportSizeX),
                                      1.0f / static_cast<float>(presetState.renderContext.viewportSizeY)});

    m_shader.SetUniformFloat4("_c8", {0.5f + 0.5f * cosf(floatTime * 0.329f + 1.2f),
                                      0.5f + 0.5f * cosf(floatTime * 1.293f + 3.9f),
                                      0.5f + 0.5f * cosf(floatTime * 5.070f + 2.5f),
                                      0.5f + 0.5f * cosf(floatTime * 20.051f + 5.4f)});

    m_shader.SetUniformFloat4("_c9", {0.5f + 0.5f * sinf(floatTime * 0.329f + 1.2f),
                                      0.5f + 0.5f * sinf(floatTime * 1.293f + 3.9f),
                                      0.5f + 0.5f * sinf(floatTime * 5.070f + 2.5f),
                                      0.5f + 0.5f * sinf(floatTime * 20.051f + 5.4f)});

    m_shader.SetUniformFloat4("_c10", {0.5f + 0.5f * cosf(floatTime * 0.0050f + 2.7f),
                                       0.5f + 0.5f * cosf(floatTime * 0.0085f + 5.3f),
                                       0.5f + 0.5f * cosf(floatTime * 0.0133f + 4.5f),
                                       0.5f + 0.5f * cosf(floatTime * 0.0217f + 3.8f)});

    m_shader.SetUniformFloat4("_c11", {0.5f + 0.5f * sinf(floatTime * 0.0050f + 2.7f),
                                       0.5f + 0.5f * sinf(floatTime * 0.0085f + 5.3f),
                                       0.5f + 0.5f * sinf(floatTime * 0.0133f + 4.5f),
                                       0.5f + 0.5f * sinf(floatTime * 0.0217f + 3.8f)});

    m_shader.SetUniformFloat4("_c12", {mipX,
                                       mipY,
                                       mipAvg,
                                       0});
    m_shader.SetUniformFloat4("_c13", {blurMin[1],
                                       blurMax[1],
                                       blurMin[2],
                                       blurMax[2]});


    std::array<glm::mat4, 24> tempMatrices{};

    // write matrices
    for (int i = 0; i < 20; i++)
    {
        glm::mat4 const rotationX = glm::rotate(glm::mat4(1.0f), m_randRotationCenters[i].x + m_randRotationSpeeds[i].x * floatTime, glm::vec3(1.0f, 0.0f, 0.0f));
        glm::mat4 const rotationY = glm::rotate(glm::mat4(1.0f), m_randRotationCenters[i].y + m_randRotationSpeeds[i].y * floatTime, glm::vec3(0.0f, 1.0f, 0.0f));
        glm::mat4 const rotationZ = glm::rotate(glm::mat4(1.0f), m_randRotationCenters[i].z + m_randRotationSpeeds[i].z * floatTime, glm::vec3(0.0f, 0.0f, 1.0f));

        glm::mat4 const randomTranslation = glm::translate(glm::mat4(1.0f), glm::vec3(m_randTranslation[i].x, m_randTranslation[i].y, m_randTranslation[i].z));

        tempMatrices[i] = randomTranslation * rotationX;
        tempMatrices[i] = rotationZ * tempMatrices[i];
        tempMatrices[i] = rotationY * tempMatrices[i];
    }

    // the last 4 are totally random, each frame
    for (int i = 20; i < 24 && !presetState.warmUpFrame; i++)
    {
        glm::mat4 const rotationX = glm::rotate(glm::mat4(1.0f), floatRand() * 6.28f, glm::vec3(1.0f, 0.0f, 0.0f));
        glm::mat4 const rotationY = glm::rotate(glm::mat4(1.0f), floatRand() * 6.28f, glm::vec3(0.0f, 1.0f, 0.0f));
        glm::mat4 const rotationZ = glm::rotate(glm::mat4(1.0f), floatRand() * 6.28f, glm::vec3(0.0f, 0.0f, 1.0f));

        glm::mat4 const randomTranslation = glm::translate(glm::mat4(1.0f), glm::vec3(floatRand(), floatRand(), floatRand()));

        tempMatrices[i] = randomTranslation * rotationX;
        tempMatrices[i] = rotationZ * tempMatrices[i];
        tempMatrices[i] = rotationY * tempMatrices[i];
    }

    m_shader.SetUniformMat3x4("rot_s1", tempMatrices[0]);
    m_shader.SetUniformMat3x4("rot_s2", tempMatrices[1]);
    m_shader.SetUniformMat3x4("rot_s3", tempMatrices[2]);
    m_shader.SetUniformMat3x4("rot_s4", tempMatrices[3]);
    m_shader.SetUniformMat3x4("rot_d1", tempMatrices[4]);
    m_shader.SetUniformMat3x4("rot_d2", tempMatrices[5]);
    m_shader.SetUniformMat3x4("rot_d3", tempMatrices[6]);
    m_shader.SetUniformMat3x4("rot_d4", tempMatrices[7]);
    m_shader.SetUniformMat3x4("rot_f1", tempMatrices[8]);
    m_shader.SetUniformMat3x4("rot_f2", tempMatrices[9]);
    m_shader.SetUniformMat3x4("rot_f3", tempMatrices[10]);
    m_shader.SetUniformMat3x4("rot_f4", tempMatrices[11]);
    m_shader.SetUniformMat3x4("rot_vf1", tempMatrices[12]);
    m_shader.SetUniformMat3x4("rot_vf2", tempMatrices[13]);
    m_shader.SetUniformMat3x4("rot_vf3", tempMatrices[14]);
    m_shader.SetUniformMat3x4("rot_vf4", tempMatrices[15]);
    m_shader.SetUniformMat3x4("rot_uf1", tempMatrices[16]);
    m_shader.SetUniformMat3x4("rot_uf2", tempMatrices[17]);
    m_shader.SetUniformMat3x4("rot_uf3", tempMatrices[18]);
    m_shader.SetUniformMat3x4("rot_uf4", tempMatrices[19]);
    m_shader.SetUniformMat3x4("rot_rand1", tempMatrices[20]);
    m_shader.SetUniformMat3x4("rot_rand2", tempMatrices[21]);
    m_shader.SetUniformMat3x4("rot_rand3", tempMatrices[22]);
    m_shader.SetUniformMat3x4("rot_rand4", tempMatrices[23]);

    // set program uniform "_q[a-h]" values (_qa.x, _qa.y, _qa.z, _qa.w, _qb.x, _qb.y ... ) alias q[1-32]
    for (int i = 0; i < QVarCount; i += 4)
    {
        std::string varName = "_q";
        varName.push_back(static_cast<char>('a' + i / 4));
        m_shader.SetUniformFloat4(varName.c_str(), {presetState.frameQVariables[i],
                                                    presetState.frameQVariables[i + 1],
                                                    presetState.frameQVariables[i + 2],
                                                    presetState.frameQVariables[i + 3]});
    }

    BindTextures(presetState, mainSamplerOverride);
}

void MilkdropShader::BindTextures(const PresetState& presetState, const Renderer::Sampler* mainSamplerOverride)
{
    // Bind all texture and sampler descriptors. This includes the main and blur textures.
    for (auto& desc : m_mainTextureDescriptors)
    {
        // Update main texture, swaps every frame.
        desc.Texture(presetState.mainTexture);
    }
    for (auto& desc : m_textureSamplerDescriptors)
    {
        if (desc.Empty())
        {
            desc.TryUpdate(*presetState.renderContext.textureManager);
        }
    }

#ifdef USE_GLES2
    if (!Renderer::Platform::GladLoader::Instance().HasSamplerObjects())
    {
        BindTexturesWithoutSamplerObjects(presetState, mainSamplerOverride);
        return;
    }
#else
    static_cast<void>(mainSamplerOverride);
#endif

    GLint textureUnit{0};
    for (auto& desc : m_mainTextureDescriptors)
    {
        desc.Bind(textureUnit, m_shader);
        textureUnit++;
    }
    presetState.blurTexture.Bind(textureUnit, m_shader);
    for (auto& desc : m_textureSamplerDescriptors)
    {
        desc.Bind(textureUnit, m_shader);
        textureUnit++;
    }
}

#ifdef USE_GLES2
void MilkdropShader::BindTexturesWithoutSamplerObjects(const PresetState& presetState, const Renderer::Sampler* mainSamplerOverride)
{
    // Resolve all textures first: making a copy draws, which unbinds the program and textures.
    m_textureStateCopies.Begin();
    auto& shaderCache = *presetState.renderContext.shaderCache;
    const auto resolve = [this, &shaderCache](const Renderer::TextureSamplerDescriptor& desc, const Renderer::Sampler* sampler) {
        if (desc.Empty() || sampler == nullptr)
        {
            return desc;
        }
        Renderer::TextureSamplerDescriptor resolved = desc;
        resolved.Texture(m_textureStateCopies.Resolve(shaderCache, desc.Texture(), sampler->WrapMode(), sampler->FilterMode()));
        return resolved;
    };

    std::vector<Renderer::TextureSamplerDescriptor> mainDescriptors;
    mainDescriptors.reserve(m_mainTextureDescriptors.size());
    for (const auto& desc : m_mainTextureDescriptors)
    {
        // The caller rebinds unit 0 with its own sampler, which then applies to the texture there.
        const bool overridden = mainDescriptors.empty() && mainSamplerOverride != nullptr;
        mainDescriptors.push_back(resolve(desc, overridden ? mainSamplerOverride : desc.Sampler().get()));
    }

    std::vector<Renderer::TextureSamplerDescriptor> otherDescriptors;
    otherDescriptors.reserve(m_textureSamplerDescriptors.size());
    for (const auto& desc : m_textureSamplerDescriptors)
    {
        otherDescriptors.push_back(resolve(desc, desc.Sampler().get()));
    }

    m_shader.Bind();

    GLint textureUnit{0};
    for (const auto& desc : mainDescriptors)
    {
        desc.Bind(textureUnit, m_shader);
        textureUnit++;
    }
    presetState.blurTexture.Bind(textureUnit, m_shader);
    for (const auto& desc : otherDescriptors)
    {
        desc.Bind(textureUnit, m_shader);
        textureUnit++;
    }
}
#endif

auto MilkdropShader::Shader() -> Renderer::Shader&
{
    return m_shader;
}

auto MilkdropShader::LoadedFromCache() const -> bool
{
    return m_loadedFromCache;
}

auto MilkdropShader::Stage() const -> PresetShaderTranslator::Stage
{
    return m_type == ShaderType::WarpShader ? PresetShaderTranslator::Stage::Warp : PresetShaderTranslator::Stage::Composite;
}

auto MilkdropShader::MaxBlurLevel() const -> BlurTexture::BlurLevel
{
    return static_cast<BlurTexture::BlurLevel>(m_samplers.blurLevel);
}

#ifdef PROJECTM_TEXEL_OFFSETS
// Hoist only known, positive multiples of the feedback texel size.
// Match the pinned translator's spelling. Leave dynamic distances alone.
static bool FoldTexelOffsets(std::string& source)
{
    const auto body = source.find("void PS(");
    if (body == std::string::npos || source.find("pmTexelOffsets") != std::string::npos ||
        source.find("uniform vec4 _c7;") == std::string::npos)
        return false;

    bool changed = false;
    const auto fold = [&](const std::string& scale, const std::string& components) {
        const std::string expression = "mult0((_c7).zw,vec2 (" + scale + "))";
        const std::string offset = "pmTexelOffsets." + components;
        auto pos = body;
        while ((pos = source.find(expression, pos)) != std::string::npos)
        {
            source.replace(pos, expression.size(), offset);
            pos += offset.size();
            changed = true;
        }
    };
    // Accept a local constant only when its declaration and this one
    // read account for every occurrence, excluding reassignment/shadowing.
    const auto declaration = source.find("float pixelDistance = float( 4 );", body);
    const auto use = source.find("mult0((_c7).zw,vec2 (pixelDistance))", declaration);
    if (use != std::string::npos && source.find("pixelDistance") == declaration + 6 &&
        source.find("pixelDistance", declaration + 7) == source.find("pixelDistance", use) &&
        source.find("pixelDistance", source.find("pixelDistance", use) + 1) == std::string::npos)
        fold("pixelDistance", "xy");
    fold("4", "xy");
    fold("12", "zw");
    if (changed)
        source.insert(body, "uniform vec4 pmTexelOffsets;\n");
    return changed;
}

#endif
// Transform the final GLSL in memory, including cached translations.
// Only change direct, filtered reads of main. Preserve arbitrary UV
// arithmetic, other textures, blur and the motion-vector coordinates.
static bool FoldMainSamples(std::string& source, const std::set<std::string>& names)
{
#ifdef USE_GLES2
    const std::string sample = "texture2D";
#else
    const std::string sample = "texture";
#endif
    const std::string helper = "pmNativeMain";
    if (source.find(helper) != std::string::npos) return false;
    bool used = false;
    for (const auto& name : names)
    {
        if (PresetShaderTranslator::ClassifySampler(name).kind != PresetShaderTranslator::SamplerKind::Main) continue;
        const auto id = "sampler_" + name;
        const std::string decl = "uniform sampler2D ";
        const auto call = sample + "(";
        size_t pos = 0;
        while ((pos = source.find(id, pos)) != std::string::npos)
        {
            const auto end = pos + id.size();
            if (pos >= decl.size() && source.compare(pos - decl.size(), decl.size(), decl) == 0 &&
                source[end] == ';')
            {
                pos = end;
                continue;
            }
            // Point sampling has different tie-breaking at texel edges.
            const auto lower = Utils::ToLower(name);
            if ((lower != "main" && lower != "fw_main" && lower != "fc_main") ||
                pos < call.size() || source.compare(pos - call.size(), call.size(), call) != 0 ||
                source[end] != ',') return false;
            source.replace(pos - call.size(), sample.size(), helper);
            pos = end + helper.size() - sample.size();
            used = true;
        }
    }
    if (used)
    {
        const auto at = source.find("uniform sampler2D ");
        if (at == std::string::npos) return false;
        source.insert(at, "vec4 " + helper + "(sampler2D s, vec2 uv) { return " + sample +
                          "(s, vec2(uv.x, 1.0 - uv.y)); }\n");
    }
    return true;
}

void MilkdropShader::TranspileHLSLShader(const PresetState& presetState, const std::string& program)
{
    // Collect unique samplers and texsize uniforms
    PresetShaderTranslator::Declarations declarations;
    for (const auto& desc : m_mainTextureDescriptors)
    {
        declarations.samplers.insert(desc.SamplerDeclaration());
        declarations.texSizes.insert(desc.TexSizeDeclaration());
    }
    for (const auto& desc : presetState.blurTexture.GetDescriptorsForBlurLevel(MaxBlurLevel()))
    {
        declarations.samplers.insert(desc.SamplerDeclaration());
        // No texsize_blur1 etc.
    }
    for (const auto& desc : m_textureSamplerDescriptors)
    {
        declarations.samplers.insert(desc.SamplerDeclaration());
        declarations.texSizes.insert(desc.TexSizeDeclaration());
    }

    auto const target = PresetShaderTranslator::RuntimeTarget();
    std::string glsl;
    const auto* cacheDirectory = presetState.renderContext.presetShaderCacheDirectory;
    if (cacheDirectory != nullptr && !cacheDirectory->empty())
    {
        auto const key = PresetShaderTranslator::CacheKey(Stage(), target, program, declarations);
        m_loadedFromCache = PresetShaderTranslator::ReadCachedShader(*cacheDirectory, key, glsl);
        LOG_DEBUG(std::string("[MilkdropShader] Pre-translated ") + PresetShaderTranslator::StageName(Stage()) + " shader " + key + (m_loadedFromCache ? " found." : " not found."));
    }
    if (!m_loadedFromCache)
    {
        glsl = PresetShaderTranslator::TranslateToGlsl(Stage(), target, program, declarations);
    }

    const auto vertex = m_type == ShaderType::WarpShader
                            ? MilkdropStaticShaders::Get()->GetPresetWarpVertexShader()
                            : MilkdropStaticShaders::Get()->GetPresetCompVertexShader();
    // The translator also emits discard for HLSL clip(). Keep the destination
    // intact if any path might leave pixels unwritten, including cached GLSL.
    m_writesAllPixels = glsl.find("discard") == std::string::npos;
    // An offset scanout viewport can round UVs across nearest-texel ties.
    const auto pointSampled = [](const auto& descriptor) {
        const auto sampler = descriptor.Sampler();
        return sampler && sampler->FilterMode() == GL_NEAREST;
    };
    m_supportsDirectOutput = m_writesAllPixels &&
        std::none_of(m_mainTextureDescriptors.begin(), m_mainTextureDescriptors.end(), pointSampled) &&
        std::none_of(m_textureSamplerDescriptors.begin(), m_textureSamplerDescriptors.end(), pointSampled);
    m_samplesNative = false;
    m_texelOffsets = false;
    if (presetState.renderContext.foldFlips)
    {
        auto native = glsl;
        if (FoldMainSamples(native, m_samplers.names))
        {
#ifdef PROJECTM_TEXEL_OFFSETS
            if (native.find("mult0((_c7).zw,vec2 (") != std::string::npos)
            {
                auto offsets = native;
                if (FoldTexelOffsets(offsets))
                {
                    try
                    {
                        m_shader.CompileProgram(vertex, offsets, true);
                        m_samplesNative = true;
                        m_texelOffsets = true;
                        return;
                    }
                    catch (const Renderer::ShaderException&)
                    {
                        // Retry the usual folded variant without the extra uniform.
                    }
                }
            }
#endif
            try
            {
                m_shader.CompileProgram(vertex, native, true);
                m_samplesNative = true;
                return;
            }
            catch (const Renderer::ShaderException&)
            {
                // The driver's compiler rejected the variant. Retry the original.
            }
        }
    }
    m_shader.CompileProgram(vertex, glsl);
}

void MilkdropShader::UpdateMaxBlurLevel(BlurTexture::BlurLevel requestedLevel)
{
    PresetShaderTranslator::RaiseBlurLevel(m_samplers, static_cast<int>(requestedLevel));
}

} // namespace MilkdropPreset
} // namespace libprojectM
