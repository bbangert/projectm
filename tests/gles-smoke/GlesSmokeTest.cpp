/**
 * @file GlesSmokeTest.cpp
 * @brief Headless runtime smoke test for the OpenGL ES builds (ES 3 and the ES 2 backend).
 *
 * Creates an OpenGL ES context with EGL on either the Mesa surfaceless platform or a GBM device
 * (e.g. a DRM render node), renders presets into an FBO and checks the result:
 *  - the context is the ES major version the library was built for (2 for ENABLE_GLES2),
 *  - every frame completes without GL errors,
 *  - the last frame of each preset is not entirely black,
 *  - on the ES 2 backend, the static warp mesh geometry is uploaded once per preset, not per frame.
 *
 * Usage:
 *   projectM-gles-smoke [--gbm <device>] [--size <w>x<h>] [--frames <n>] [--texture-path <dir>]
 *                       [--dump <prefix>] [--expect-failure <preset>] [--shader-cache-dir <dir>]
 *                       [--require-cached] [--expect-color <rrggbb>] [--expect-load-status <status>]
 *                       [--preset-list <file>] [--preload] [--hard-cut] [--start-clean]
 *                       [--callback-load <preset.milk>] [--dump-first <n>] [--fail-switch <index>]
 *                       <preset.milk>...
 *
 * --require-cached fails a preset unless all its shader stages came from the shader cache,
 * --expect-color checks that the last frame is that color, --expect-load-status checks the
 * preset load result ("ok", "translate_error", "compile_error", "link_error" or "other_error",
 * optionally followed by ":warp" or ":comp"). --preset-list reads preset paths, one per line.
 *
 * Per preset, load_ms is the time of the load call and first_ms the time of the first frame
 * after it (the GLSL backend compile usually happens on the first draw). With --preload, presets
 * are loaded with projectm_preload_preset_file() + projectm_activate_preloaded_preset(), timed
 * as preload_ms and activate_ms (load_ms is their sum). A failed preload or activation fails the
 * preset unless it is expected to fail, and the preload must leave the application's framebuffer
 * bindings, viewport, scissor state and clear color as they were. --hard-cut switches without
 * blending, --start-clean enables projectm_set_preset_start_clean(). With --callback-load, the
 * load result callback of each preset's load loads the given preset with a hard cut.
 *
 * --dump writes the last frame of each preset to <prefix><index>.ppm, and with --dump-first also
 * its first n frames to <prefix><index>_<frame>.ppm.
 *
 * --fail-switch makes the switch to the preset at the given zero-based position fail, with the
 * PROJECTM_TEST_FAIL_PRESET_SWITCH hook of a library built with BUILD_TESTING and
 * ENABLE_GLES_SMOKE_TEST. That preset is expected to fail like with --expect-failure, except that
 * its preload succeeds.
 *
 * An expected failure must also be reported to the load result callback as "other_error". With
 * --expect-color, the frames after a failed load must still show the previous preset in that
 * color, unless no preset was loaded before.
 *
 * On the ES 2 backend, PROJECTM_GLES2_NO_SAMPLER_OBJECTS=1 exercises the per-texture sampler state
 * fallback.
 *
 * Each preset after the first is loaded with a soft transition, which also exercises the transition
 * shaders. Exits 0 when all checks pass.
 *
 * Mesa answers an ES 2.0 context request with its highest ES version; on llvmpipe, set
 * MESA_GLES_VERSION_OVERRIDE=2.0 to get a real 2.0 context for the ES 2 backend.
 */

#include <projectM-4/projectM.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>

#ifdef PROJECTM_SMOKE_HAVE_GBM
#include <fcntl.h>
#include <gbm.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <vector>

#ifndef EGL_PLATFORM_SURFACELESS_MESA
#define EGL_PLATFORM_SURFACELESS_MESA 0x31DD
#endif
#ifndef EGL_PLATFORM_GBM_KHR
#define EGL_PLATFORM_GBM_KHR 0x31D7
#endif
#ifndef GL_READ_FRAMEBUFFER
#define GL_READ_FRAMEBUFFER 0x8CA8
#endif
#ifndef GL_DRAW_FRAMEBUFFER
#define GL_DRAW_FRAMEBUFFER 0x8CA9
#endif
#ifndef GL_DRAW_FRAMEBUFFER_BINDING
#define GL_DRAW_FRAMEBUFFER_BINDING 0x8CA6
#endif
#ifndef GL_READ_FRAMEBUFFER_BINDING
#define GL_READ_FRAMEBUFFER_BINDING 0x8CAA
#endif

namespace {

#ifdef PROJECTM_SMOKE_GLES2
constexpr int ContextMajorVersion = 2;
#else
constexpr int ContextMajorVersion = 3;
#endif

struct Options
{
    std::string gbmDevice;
    int width{640};
    int height{360};
    int frames{60};
    int expectedLineIndices{-1};
    std::string texturePath;
    std::string dumpPrefix;
    std::set<std::string> expectFailure;
    std::string shaderCacheDir;
    bool requireCached{false};
    bool expectColor{false};
    unsigned char expectedColor[3]{};
    std::string expectLoadStatus;
    bool preload{false};
    bool hardCut{false};
    bool startClean{false};
    std::string callbackLoad;
    int dumpFirst{0};
    int failSwitch{-1};
    std::vector<std::string> presets;
};

struct LoadResult
{
    bool reported{false};
    projectm_preset_load_status status{PROJECTM_PRESET_LOAD_OK};
    projectm_preset_shader_stage stage{PROJECTM_PRESET_SHADER_NONE};
    std::string message;
    uint32_t shaderStages{};
    uint32_t cachedStages{};
};

struct PresetResult
{
    std::string preset;
    bool switchFailed{false};
    std::string failureMessage;
    unsigned glErrors{};
    double meanMs{};
    double maxMs{};
    double nonBlackFraction{};
    double meanLuma{};
    double loadMs{};
    double preloadMs{};
    double activateMs{};
    double firstFrameMs{};
    bool preloadFailed{false};
    bool activateFailed{false};
    bool glStateChanged{false};
    LoadResult load;
    double colorMatchFraction{};
    unsigned meshUploads{};
};

std::vector<std::string> g_switchFailures;
std::string g_lastSwitchFailureMessage;
LoadResult g_lastLoadResult;
projectm_handle g_projectM{};
std::string g_callbackLoad;
bool g_inCallbackLoad{false};

auto StatusName(projectm_preset_load_status status) -> const char*
{
    switch (status)
    {
        case PROJECTM_PRESET_LOAD_OK:
            return "ok";
        case PROJECTM_PRESET_LOAD_TRANSLATE_ERROR:
            return "translate_error";
        case PROJECTM_PRESET_LOAD_COMPILE_ERROR:
            return "compile_error";
        case PROJECTM_PRESET_LOAD_LINK_ERROR:
            return "link_error";
        case PROJECTM_PRESET_LOAD_OTHER_ERROR:
        default:
            return "other_error";
    }
}

auto StatusWithStage(const LoadResult& result) -> std::string
{
    std::string text = StatusName(result.status);
    if (result.stage == PROJECTM_PRESET_SHADER_WARP)
    {
        text += ":warp";
    }
    else if (result.stage == PROJECTM_PRESET_SHADER_COMPOSITE)
    {
        text += ":comp";
    }
    return text;
}

void LoadResultCallback(const projectm_preset_load_result* result, void*)
{
    g_lastLoadResult.reported = true;
    g_lastLoadResult.status = result->status;
    g_lastLoadResult.stage = result->stage;
    g_lastLoadResult.message = result->message ? result->message : "";
    g_lastLoadResult.shaderStages = result->shader_stages;
    g_lastLoadResult.cachedStages = result->cached_stages;

    if (!g_callbackLoad.empty() && !g_inCallbackLoad)
    {
        g_inCallbackLoad = true;
        projectm_load_preset_file(g_projectM, g_callbackLoad.c_str(), false);
        g_inCallbackLoad = false;
    }
}

auto ReadPresetList(const std::string& path, std::vector<std::string>& presets) -> bool
{
    FILE* file = std::fopen(path.c_str(), "r");
    if (file == nullptr)
    {
        return false;
    }
    char line[4096];
    while (std::fgets(line, sizeof(line), file) != nullptr)
    {
        std::string entry(line);
        while (!entry.empty() && (entry.back() == '\n' || entry.back() == '\r'))
        {
            entry.pop_back();
        }
        if (!entry.empty())
        {
            presets.push_back(entry);
        }
    }
    std::fclose(file);
    return true;
}

void LogCallback(const char* message, projectm_log_level level, void*)
{
    static const char* const names[] = {"NOTSET", "TRACE", "DEBUG", "INFO", "WARN", "ERROR", "FATAL"};
    const int index = std::max(0, std::min(6, static_cast<int>(level)));
    std::fprintf(stderr, "[projectM %s] %s\n", names[index], message);
}

void SwitchFailedCallback(const char* presetFilename, const char* message, void*)
{
    g_switchFailures.emplace_back(presetFilename ? presetFilename : "");
    g_lastSwitchFailureMessage = message ? message : "";
}

/**
 * Application GL state that preloading must not change: framebuffer bindings, viewport, scissor
 * and clear color.
 */
struct AppGLState
{
    GLint drawFramebuffer{};
    GLint readFramebuffer{};
    GLint viewport[4]{};
    GLint scissorBox[4]{};
    GLboolean scissorEnabled{};
    GLfloat clearColor[4]{};

    static auto Current() -> AppGLState
    {
        AppGLState state;
#ifdef PROJECTM_SMOKE_GLES2
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &state.drawFramebuffer);
        state.readFramebuffer = state.drawFramebuffer;
#else
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &state.drawFramebuffer);
        glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &state.readFramebuffer);
#endif
        glGetIntegerv(GL_VIEWPORT, state.viewport);
        glGetIntegerv(GL_SCISSOR_BOX, state.scissorBox);
        state.scissorEnabled = glIsEnabled(GL_SCISSOR_TEST);
        glGetFloatv(GL_COLOR_CLEAR_VALUE, state.clearColor);
        return state;
    }

    auto operator==(const AppGLState& other) const -> bool
    {
        return drawFramebuffer == other.drawFramebuffer && readFramebuffer == other.readFramebuffer &&
               std::equal(viewport, viewport + 4, other.viewport) &&
               std::equal(scissorBox, scissorBox + 4, other.scissorBox) &&
               scissorEnabled == other.scissorEnabled &&
               std::equal(clearColor, clearColor + 4, other.clearColor);
    }
};

constexpr int MeshSizeX = 48;
constexpr int MeshSizeY = 36;

// The library's buffer uploads go through these wrappers, which count the ones of the warp mesh
// triangle list. It is recognized by its size, as no other index buffer has that many entries.
#ifdef PROJECTM_SMOKE_GLES2
constexpr GLsizeiptr WarpMeshIndexBytes = MeshSizeX * MeshSizeY * 6 * sizeof(GLushort);
#else
constexpr GLsizeiptr WarpMeshIndexBytes = MeshSizeX * MeshSizeY * 6 * sizeof(GLuint);
#endif
PFNGLBUFFERDATAPROC g_bufferData{};
PFNGLBUFFERSUBDATAPROC g_bufferSubData{};
unsigned g_warpMeshIndexUploads{};

void GL_APIENTRY CountingBufferData(GLenum target, GLsizeiptr size, const void* data, GLenum usage)
{
    if (target == GL_ELEMENT_ARRAY_BUFFER && size == WarpMeshIndexBytes)
    {
        g_warpMeshIndexUploads++;
    }
    g_bufferData(target, size, data, usage);
}

void GL_APIENTRY CountingBufferSubData(GLenum target, GLintptr offset, GLsizeiptr size, const void* data)
{
    if (target == GL_ELEMENT_ARRAY_BUFFER && size == WarpMeshIndexBytes)
    {
        g_warpMeshIndexUploads++;
    }
    g_bufferSubData(target, offset, size, data);
}

PFNGLDRAWELEMENTSPROC g_drawElements{};
int g_lineIndices{};

void GL_APIENTRY CountingDrawElements(GLenum mode, GLsizei count, GLenum type, const void* indices)
{
    if (mode == GL_LINES)
    {
        g_lineIndices += count;
    }
    g_drawElements(mode, count, type, indices);
}

void* LoadProc(const char* name, void*)
{
    auto* function = reinterpret_cast<void*>(eglGetProcAddress(name));
    if (function != nullptr && std::strcmp(name, "glBufferData") == 0)
    {
        g_bufferData = reinterpret_cast<PFNGLBUFFERDATAPROC>(function);
        return reinterpret_cast<void*>(&CountingBufferData);
    }
    if (function != nullptr && std::strcmp(name, "glBufferSubData") == 0)
    {
        g_bufferSubData = reinterpret_cast<PFNGLBUFFERSUBDATAPROC>(function);
        return reinterpret_cast<void*>(&CountingBufferSubData);
    }
    if (function != nullptr && std::strcmp(name, "glDrawElements") == 0)
    {
        g_drawElements = reinterpret_cast<PFNGLDRAWELEMENTSPROC>(function);
        return reinterpret_cast<void*>(&CountingDrawElements);
    }
    return function;
}

auto HasExtension(const char* extensions, const char* name) -> bool
{
    if (extensions == nullptr)
    {
        return false;
    }
    const size_t length = std::strlen(name);
    for (const char* p = std::strstr(extensions, name); p != nullptr; p = std::strstr(p + length, name))
    {
        if ((p == extensions || p[-1] == ' ') && (p[length] == ' ' || p[length] == '\0'))
        {
            return true;
        }
    }
    return false;
}

auto ParseOptions(int argc, char** argv, Options& options) -> bool
{
    for (int i = 1; i < argc; i++)
    {
        const std::string arg = argv[i];
        auto next = [&]() -> const char* {
            if (i + 1 >= argc)
            {
                std::fprintf(stderr, "Missing value for %s\n", arg.c_str());
                std::exit(2);
            }
            return argv[++i];
        };

        if (arg == "--gbm")
        {
            options.gbmDevice = next();
        }
        else if (arg == "--size")
        {
            if (std::sscanf(next(), "%dx%d", &options.width, &options.height) != 2)
            {
                return false;
            }
        }
        else if (arg == "--expect-line-indices")
        {
            options.expectedLineIndices = std::atoi(next());
        }
        else if (arg == "--frames")
        {
            options.frames = std::max(1, std::atoi(next()));
        }
        else if (arg == "--texture-path")
        {
            options.texturePath = next();
        }
        else if (arg == "--dump")
        {
            options.dumpPrefix = next();
        }
        else if (arg == "--expect-failure")
        {
            options.expectFailure.insert(next());
        }
        else if (arg == "--shader-cache-dir")
        {
            options.shaderCacheDir = next();
        }
        else if (arg == "--require-cached")
        {
            options.requireCached = true;
        }
        else if (arg == "--expect-color")
        {
            unsigned int color{};
            if (std::sscanf(next(), "%6x", &color) != 1)
            {
                return false;
            }
            options.expectColor = true;
            options.expectedColor[0] = static_cast<unsigned char>(color >> 16);
            options.expectedColor[1] = static_cast<unsigned char>(color >> 8);
            options.expectedColor[2] = static_cast<unsigned char>(color);
        }
        else if (arg == "--expect-load-status")
        {
            options.expectLoadStatus = next();
        }
        else if (arg == "--preload")
        {
            options.preload = true;
        }
        else if (arg == "--hard-cut")
        {
            options.hardCut = true;
        }
        else if (arg == "--start-clean")
        {
            options.startClean = true;
        }
        else if (arg == "--callback-load")
        {
            options.callbackLoad = next();
        }
        else if (arg == "--dump-first")
        {
            options.dumpFirst = std::max(0, std::atoi(next()));
        }
        else if (arg == "--fail-switch")
        {
            options.failSwitch = std::atoi(next());
        }
        else if (arg == "--preset-list")
        {
            const char* listFile = next();
            if (!ReadPresetList(listFile, options.presets))
            {
                std::fprintf(stderr, "Cannot read %s\n", listFile);
                std::exit(2);
            }
        }

        else if (arg.rfind("--", 0) == 0)
        {
            return false;
        }
        else
        {
            options.presets.push_back(arg);
        }
    }
    return !options.presets.empty();
}

void DumpPPM(const std::string& path, const std::vector<unsigned char>& rgba, int width, int height)
{
    FILE* file = std::fopen(path.c_str(), "wb");
    if (file == nullptr)
    {
        return;
    }
    std::fprintf(file, "P6\n%d %d\n255\n", width, height);
    for (int y = height - 1; y >= 0; y--)
    {
        for (int x = 0; x < width; x++)
        {
            std::fwrite(&rgba[(static_cast<size_t>(y) * width + x) * 4], 1, 3, file);
        }
    }
    std::fclose(file);
}

} // namespace

int main(int argc, char** argv)
{
    Options options;
    if (!ParseOptions(argc, argv, options))
    {
        std::fprintf(stderr, "usage: %s [--gbm <device>] [--size WxH] [--frames N] [--expect-line-indices N] [--texture-path DIR] "
                             "[--dump PREFIX] [--expect-failure PRESET] [--shader-cache-dir DIR] [--require-cached] "
                             "[--expect-color RRGGBB] [--expect-load-status STATUS[:STAGE]] [--preset-list FILE] [--preload] [--hard-cut] "
                             "[--start-clean] [--callback-load PRESET] [--dump-first N] [--fail-switch INDEX] preset.milk...\n",
                     argv[0]);
        return 2;
    }

    // EGL display: GBM device (e.g. /dev/dri/renderD128) or the Mesa surfaceless platform.
    auto getPlatformDisplay = reinterpret_cast<PFNEGLGETPLATFORMDISPLAYEXTPROC>(eglGetProcAddress("eglGetPlatformDisplayEXT"));
    if (getPlatformDisplay == nullptr)
    {
        std::fprintf(stderr, "FAIL: eglGetPlatformDisplayEXT is not available\n");
        return 1;
    }

    EGLDisplay display = EGL_NO_DISPLAY;
#ifdef PROJECTM_SMOKE_HAVE_GBM
    int drmFd = -1;
    gbm_device* gbm = nullptr;
#endif
    if (!options.gbmDevice.empty())
    {
#ifdef PROJECTM_SMOKE_HAVE_GBM
        drmFd = open(options.gbmDevice.c_str(), O_RDWR | O_CLOEXEC);
        if (drmFd < 0)
        {
            std::fprintf(stderr, "FAIL: cannot open %s\n", options.gbmDevice.c_str());
            return 1;
        }
        gbm = gbm_create_device(drmFd);
        display = gbm ? getPlatformDisplay(EGL_PLATFORM_GBM_KHR, gbm, nullptr) : EGL_NO_DISPLAY;
#else
        std::fprintf(stderr, "FAIL: built without GBM support\n");
        return 1;
#endif
    }
    else
    {
        display = getPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, nullptr);
    }

    EGLint eglMajor{};
    EGLint eglMinor{};
    if (display == EGL_NO_DISPLAY || !eglInitialize(display, &eglMajor, &eglMinor))
    {
        std::fprintf(stderr, "FAIL: EGL initialization failed (0x%x)\n", eglGetError());
        return 1;
    }
    eglBindAPI(EGL_OPENGL_ES_API);

    const EGLint configAttributes[] = {
        EGL_RENDERABLE_TYPE, ContextMajorVersion == 2 ? EGL_OPENGL_ES2_BIT : EGL_OPENGL_ES3_BIT,
        EGL_SURFACE_TYPE, 0,
        EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_NONE};
    EGLConfig config{};
    EGLint configCount{};
    eglChooseConfig(display, configAttributes, &config, 1, &configCount);
    if (configCount < 1)
    {
        // Surfaceless contexts don't need a config if EGL_KHR_no_config_context is available.
        config = EGL_NO_CONFIG_KHR;
    }

    const EGLint contextAttributes[] = {EGL_CONTEXT_MAJOR_VERSION, ContextMajorVersion, EGL_CONTEXT_MINOR_VERSION, 0, EGL_NONE};
    EGLContext context = eglCreateContext(display, config, EGL_NO_CONTEXT, contextAttributes);
    if (context == EGL_NO_CONTEXT || !eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, context))
    {
        std::fprintf(stderr, "FAIL: creating an OpenGL ES %d.0 context failed (0x%x)\n", ContextMajorVersion, eglGetError());
        return 1;
    }

    const char* glVersion = reinterpret_cast<const char*>(glGetString(GL_VERSION));
    const char* glRenderer = reinterpret_cast<const char*>(glGetString(GL_RENDERER));
    const char* glExtensions = reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS));
    std::printf("EGL %d.%d, platform %s\n", eglMajor, eglMinor, options.gbmDevice.empty() ? "surfaceless" : options.gbmDevice.c_str());
    std::printf("GL_RENDERER: %s\nGL_VERSION: %s\nGL_SHADING_LANGUAGE_VERSION: %s\n",
                glRenderer, glVersion, reinterpret_cast<const char*>(glGetString(GL_SHADING_LANGUAGE_VERSION)));

    int contextMajor{};
    if (glVersion == nullptr || std::sscanf(glVersion, "OpenGL ES %d", &contextMajor) != 1 || contextMajor != ContextMajorVersion)
    {
        std::fprintf(stderr, "FAIL: expected an OpenGL ES %d.x context, got \"%s\"\n", ContextMajorVersion, glVersion ? glVersion : "(null)");
        return 1;
    }

    // Extension entry points relevant to the ES 2 backend. eglGetProcAddress may return dispatch
    // stubs for unsupported functions, so the extension string is reported as well.
    struct ExtensionProbe
    {
        const char* extension;
        std::vector<const char*> functions;
    };
    const ExtensionProbe probes[] = {
        {"GL_OES_vertex_array_object", {"glGenVertexArraysOES", "glBindVertexArrayOES", "glDeleteVertexArraysOES"}},
        {"GL_MESA_sampler_objects", {"glGenSamplers", "glBindSampler", "glSamplerParameteri", "glDeleteSamplers"}},
        {"GL_EXT_draw_buffers", {"glDrawBuffersEXT"}},
    };
    for (const auto& probe : probes)
    {
        std::string resolved;
        for (const auto* function : probe.functions)
        {
            resolved += std::string(" ") + function + (eglGetProcAddress(function) ? "=ok" : "=NULL");
        }
        std::printf("EXT %s: %s;%s\n", probe.extension, HasExtension(glExtensions, probe.extension) ? "listed" : "not listed", resolved.c_str());
    }

    // Render target
    GLuint targetTexture{};
    GLuint targetFramebuffer{};
    glGenTextures(1, &targetTexture);
    glBindTexture(GL_TEXTURE_2D, targetTexture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, options.width, options.height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glGenFramebuffers(1, &targetFramebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, targetFramebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, targetTexture, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
    {
        std::fprintf(stderr, "FAIL: render target framebuffer is incomplete\n");
        return 1;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);

    // Bound for reading during preloads on ES 3, so restoring the read and draw bindings is checked
    // separately.
    GLuint readProbeFramebuffer{};
    glGenFramebuffers(1, &readProbeFramebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, readProbeFramebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);

    projectm_set_log_callback(&LogCallback, false, nullptr);
    projectm_set_log_level(PROJECTM_LOG_LEVEL_INFO, false);

    auto startTime = std::chrono::steady_clock::now();
    projectm_handle projectM = projectm_create_with_opengl_load_proc(&LoadProc, nullptr);
    auto createMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - startTime).count();
    if (projectM == nullptr)
    {
        std::fprintf(stderr, "FAIL: projectm_create_with_opengl_load_proc() failed\n");
        return 1;
    }
    std::printf("projectM created in %.1f ms\n", createMs);

    projectm_set_window_size(projectM, static_cast<size_t>(options.width), static_cast<size_t>(options.height));
    projectm_set_mesh_size(projectM, MeshSizeX, MeshSizeY);
    projectm_set_preset_locked(projectM, true);
    projectm_set_preset_start_clean(projectM, options.startClean);
    projectm_set_soft_cut_duration(projectM, 0.5);
    projectm_set_preset_switch_failed_event_callback(projectM, &SwitchFailedCallback, nullptr);
    projectm_set_preset_load_result_event_callback(projectM, &LoadResultCallback, nullptr);
    g_projectM = projectM;
    g_callbackLoad = options.callbackLoad;
    if (!options.shaderCacheDir.empty())
    {
        projectm_set_shader_cache_dir(projectM, options.shaderCacheDir.c_str());
    }
    if (!options.texturePath.empty())
    {
        const char* paths[] = {options.texturePath.c_str()};
        projectm_set_texture_search_paths(projectM, paths, 1);
    }

    bool success = true;
    double frameTime = 0.0;
    std::vector<float> pcm(2 * 735);
    std::vector<unsigned char> pixels(static_cast<size_t>(options.width) * options.height * 4);
    std::vector<PresetResult> results;

    for (size_t presetIndex = 0; presetIndex < options.presets.size(); presetIndex++)
    {
        PresetResult result;
        result.preset = options.presets[presetIndex];
        const size_t failuresBefore = g_switchFailures.size();
        const unsigned uploadsBefore = g_warpMeshIndexUploads;

        g_lastLoadResult = LoadResult();
        const bool smooth = presetIndex > 0 && !options.hardCut;
        const bool failSwitch = static_cast<int>(presetIndex) == options.failSwitch;
        const auto loadStart = std::chrono::steady_clock::now();
        if (options.preload)
        {
            // An application framebuffer and viewport, as when preloading between frames.
#ifdef PROJECTM_SMOKE_GLES2
            glBindFramebuffer(GL_FRAMEBUFFER, targetFramebuffer);
#else
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, targetFramebuffer);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, readProbeFramebuffer);
#endif
            glViewport(3, 5, options.width / 2, options.height / 2);
            glEnable(GL_SCISSOR_TEST);
            glScissor(7, 11, 13, 17);
            glClearColor(0.25f, 0.5f, 0.75f, 1.0f);
            const AppGLState appState = AppGLState::Current();

            const auto preloadStatus = projectm_preload_preset_file(projectM, result.preset.c_str());
            result.preloadFailed = preloadStatus == PROJECTM_PRESET_LOAD_OTHER_ERROR;
            result.glStateChanged = !(AppGLState::Current() == appState);

            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            glViewport(0, 0, options.width, options.height);
            glDisable(GL_SCISSOR_TEST);
            glScissor(0, 0, options.width, options.height);
            glClearColor(0.0f, 0.0f, 0.0f, 0.0f);

            const auto activateStart = std::chrono::steady_clock::now();
            if (failSwitch)
            {
                setenv("PROJECTM_TEST_FAIL_PRESET_SWITCH", "1", 1);
            }
            result.activateFailed = !projectm_activate_preloaded_preset(projectM, smooth);
            unsetenv("PROJECTM_TEST_FAIL_PRESET_SWITCH");
            const auto activateEnd = std::chrono::steady_clock::now();
            result.preloadMs = std::chrono::duration<double, std::milli>(activateStart - loadStart).count();
            result.activateMs = std::chrono::duration<double, std::milli>(activateEnd - activateStart).count();
        }
        else
        {
            if (failSwitch)
            {
                setenv("PROJECTM_TEST_FAIL_PRESET_SWITCH", "1", 1);
            }
            projectm_load_preset_file(projectM, result.preset.c_str(), smooth);
            unsetenv("PROJECTM_TEST_FAIL_PRESET_SWITCH");
        }
        result.loadMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - loadStart).count();
        result.switchFailed = g_switchFailures.size() != failuresBefore;
        result.failureMessage = result.switchFailed ? g_lastSwitchFailureMessage : "";
        result.load = g_lastLoadResult;

        std::vector<double> frameMs;
        for (int frame = 0; frame < options.frames; frame++)
        {
            // 30 fps of a stereo 110 Hz + 1.3 kHz mix with a 2 Hz amplitude envelope.
            for (size_t i = 0; i < pcm.size() / 2; i++)
            {
                const double t = frameTime + static_cast<double>(i) / 44100.0;
                const auto envelope = static_cast<float>(0.5 + 0.5 * std::sin(2.0 * M_PI * 2.0 * t));
                pcm[2 * i] = envelope * static_cast<float>(0.6 * std::sin(2.0 * M_PI * 110.0 * t));
                pcm[2 * i + 1] = envelope * static_cast<float>(0.3 * std::sin(2.0 * M_PI * 1300.0 * t));
            }
            projectm_pcm_add_float(projectM, pcm.data(), static_cast<unsigned int>(pcm.size() / 2), PROJECTM_STEREO);
            projectm_set_frame_time(projectM, frameTime);
            frameTime += 1.0 / 30.0;

            const auto frameStart = std::chrono::steady_clock::now();
            g_lineIndices = 0;
            projectm_opengl_render_frame_fbo(projectM, targetFramebuffer);
            if (options.expectedLineIndices >= 0 && g_lineIndices != options.expectedLineIndices)
            {
                std::fprintf(stderr, "FAIL: frame %d drew %d line indices, expected %d\n",
                             frame, g_lineIndices, options.expectedLineIndices);
                success = false;
            }
            glFinish();
            frameMs.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - frameStart).count());

            for (GLenum error = glGetError(); error != GL_NO_ERROR; error = glGetError())
            {
                if (result.glErrors++ == 0)
                {
                    std::fprintf(stderr, "GL error 0x%04x after frame %d of %s\n", error, frame, result.preset.c_str());
                }
            }

            if (frame < options.dumpFirst && !options.dumpPrefix.empty())
            {
                glBindFramebuffer(GL_FRAMEBUFFER, targetFramebuffer);
                glReadPixels(0, 0, options.width, options.height, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
                glBindFramebuffer(GL_FRAMEBUFFER, 0);
                DumpPPM(options.dumpPrefix + std::to_string(presetIndex) + "_" + std::to_string(frame) + ".ppm", pixels, options.width, options.height);
            }
        }

        result.firstFrameMs = frameMs.front();

        // Skip the first frames (shader compiles) for the timing.
        const size_t skip = std::min<size_t>(5, frameMs.size() - 1);
        double sum = 0.0;
        for (size_t i = skip; i < frameMs.size(); i++)
        {
            sum += frameMs[i];
            result.maxMs = std::max(result.maxMs, frameMs[i]);
        }
        result.meanMs = sum / static_cast<double>(frameMs.size() - skip);

        glBindFramebuffer(GL_FRAMEBUFFER, targetFramebuffer);
        glReadPixels(0, 0, options.width, options.height, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        if (glGetError() != GL_NO_ERROR)
        {
            result.glErrors++;
        }

        size_t nonBlack = 0;
        size_t colorMatches = 0;
        double lumaSum = 0.0;
        for (size_t i = 0; i < pixels.size(); i += 4)
        {
            const int maxChannel = std::max({pixels[i], pixels[i + 1], pixels[i + 2]});
            nonBlack += maxChannel > 8 ? 1 : 0;
            lumaSum += 0.299 * pixels[i] + 0.587 * pixels[i + 1] + 0.114 * pixels[i + 2];
            bool matches = true;
            for (int channel = 0; channel < 3; channel++)
            {
                matches = matches && std::abs(static_cast<int>(pixels[i + channel]) - options.expectedColor[channel]) <= 8;
            }
            colorMatches += matches ? 1 : 0;
        }
        const double pixelCount = static_cast<double>(pixels.size() / 4);
        result.nonBlackFraction = static_cast<double>(nonBlack) / pixelCount;
        result.meanLuma = lumaSum / pixelCount;
        result.colorMatchFraction = static_cast<double>(colorMatches) / pixelCount;

        if (!options.dumpPrefix.empty())
        {
            DumpPPM(options.dumpPrefix + std::to_string(presetIndex) + ".ppm", pixels, options.width, options.height);
        }

        result.meshUploads = g_warpMeshIndexUploads - uploadsBefore;

        const std::string baseName = result.preset.substr(result.preset.find_last_of('/') + 1);
        const bool expectFailure = failSwitch || options.expectFailure.count(baseName) > 0;
        bool ok = result.glErrors == 0 && result.switchFailed == expectFailure && !result.glStateChanged;
        if (options.preload)
        {
            ok = ok && result.preloadFailed == (expectFailure && !failSwitch) && result.activateFailed == expectFailure;
        }
        if (expectFailure)
        {
            ok = ok && result.load.reported && result.load.status == PROJECTM_PRESET_LOAD_OTHER_ERROR;
        }
        const bool previousPresetShown = presetIndex > 0 && std::any_of(results.begin(), results.end(), [](const PresetResult& previous) {
            return !previous.switchFailed;
        });
        if (!result.switchFailed && !result.activateFailed)
        {
            ok = ok && (options.expectColor ? result.colorMatchFraction > 0.99 : result.nonBlackFraction > 0.001);
        }
        else if (options.expectColor && previousPresetShown)
        {
            ok = ok && result.colorMatchFraction > 0.99;
        }
        const std::string loadStatus = StatusWithStage(result.load);
        if (!options.expectLoadStatus.empty())
        {
            ok = ok && result.load.reported &&
                 (loadStatus == options.expectLoadStatus || StatusName(result.load.status) == options.expectLoadStatus);
        }
        if (options.requireCached)
        {
            ok = ok && result.load.cachedStages == result.load.shaderStages;
        }
        success = success && ok;

        char preloadTimes[128] = "";
        if (options.preload)
        {
            std::snprintf(preloadTimes, sizeof(preloadTimes), " preload_ms=%.1f activate_ms=%.1f%s%s%s", result.preloadMs, result.activateMs,
                          result.preloadFailed ? " preload_failed" : "", result.activateFailed ? " activate_failed" : "",
                          result.glStateChanged ? " gl_state_changed" : "");
        }
        std::printf("%s %s: frames=%d load_ms=%.1f%s first_ms=%.1f mean=%.2f ms max=%.2f ms gl_errors=%u non_black=%.1f%% mean_luma=%.1f "
                    "load=%s stages=%u cached=%u%s%s\n",
                    ok ? "PASS" : "FAIL", baseName.c_str(), options.frames, result.loadMs, preloadTimes, result.firstFrameMs, result.meanMs, result.maxMs,
                    result.glErrors, 100.0 * result.nonBlackFraction, result.meanLuma, loadStatus.c_str(),
                    result.load.shaderStages, result.load.cachedStages,
                    result.switchFailed ? " switch_failed=" : "", result.switchFailed ? (expectFailure ? "expected" : result.failureMessage.c_str()) : "");
        if (result.load.status != PROJECTM_PRESET_LOAD_OK && !result.switchFailed)
        {
            std::printf("    load message: %.300s\n", result.load.message.c_str());
        }
        results.push_back(result);
    }

    projectm_destroy(projectM);

    size_t loadedPresets = 0;
    for (const auto& result : results)
    {
        loadedPresets += result.switchFailed ? 0 : 1;
    }
    std::printf("Warp mesh index buffer uploads: %u for %zu loaded presets\n", g_warpMeshIndexUploads, loadedPresets);
#ifdef PROJECTM_SMOKE_GLES2
    // The mesh is uploaded once per rendered preset. A preset that fails to load leaves projectM's
    // idle preset rendering, which uploads its own mesh, so the count is checked per supplied
    // preset: at most one new upload each, and some upload for the loaded ones overall.
    for (const auto& result : results)
    {
        if (result.meshUploads > 1)
        {
            std::fprintf(stderr, "FAIL: %u warp mesh index buffer uploads for %s, expected at most one\n", result.meshUploads,
                         result.preset.c_str());
            success = false;
        }
    }
    if (loadedPresets > 0 && g_warpMeshIndexUploads == 0)
    {
        std::fprintf(stderr, "FAIL: expected a warp mesh index buffer upload for the loaded presets\n");
        success = false;
    }
#endif

    glDeleteFramebuffers(1, &readProbeFramebuffer);
    glDeleteFramebuffers(1, &targetFramebuffer);
    glDeleteTextures(1, &targetTexture);
    eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroyContext(display, context);
    eglTerminate(display);
#ifdef PROJECTM_SMOKE_HAVE_GBM
    if (gbm != nullptr)
    {
        gbm_device_destroy(gbm);
    }
    if (drmFd >= 0)
    {
        close(drmFd);
    }
#endif

    std::printf("%s\n", success ? "RESULT: PASS" : "RESULT: FAIL");
    return success ? 0 : 1;
}
