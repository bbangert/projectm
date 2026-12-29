#include "Shader.hpp"

#include <Logging.hpp>
#include <glm/gtc/type_ptr.hpp>

#include <string>
#include <vector>

namespace libprojectM {
namespace Renderer {

#ifdef USE_GLES2
namespace {

/**
 * GLSL ES 1.00 has no layout(location = N) qualifiers. The vertex attribute indices the meshes use
 * (Mesh: 0-2, PerPixelMesh: 3-4, FinalComposite: 3) are bound by attribute name before linking.
 */
struct AttributeLocation
{
    const char* name;
    GLuint location;
};

constexpr AttributeLocation AttributeLocations[] = {
    {"vertex_position", 0},
    {"position", 0},
    {"iPosition", 0},
    {"vertex_color", 1},
    {"vertex_texture", 2},
    {"tex_coord", 2},
    {"vertex_rad_ang", 3},
    {"rad_ang", 3},
    {"warp_uv", 4},
};

void BindAttributeLocations(GLuint program)
{
    for (const auto& attribute : AttributeLocations)
    {
        glBindAttribLocation(program, attribute.location, attribute.name);
    }
}

/**
 * Logs active attributes that have no fixed location, as they would get an arbitrary index.
 */
void CheckAttributeLocations(GLuint program)
{
    GLint attributeCount{};
    GLint maxNameLength{};
    glGetProgramiv(program, GL_ACTIVE_ATTRIBUTES, &attributeCount);
    glGetProgramiv(program, GL_ACTIVE_ATTRIBUTE_MAX_LENGTH, &maxNameLength);
    std::vector<char> name(static_cast<size_t>(maxNameLength) + 1);

    for (GLint index = 0; index < attributeCount; index++)
    {
        GLint size{};
        GLenum type{};
        glGetActiveAttrib(program, static_cast<GLuint>(index), maxNameLength, nullptr, &size, &type, name.data());

        bool known = false;
        for (const auto& attribute : AttributeLocations)
        {
            if (std::string(attribute.name) == name.data())
            {
                known = true;
                break;
            }
        }
        if (!known)
        {
            LOG_WARN(std::string("[Shader] Vertex attribute \"") + name.data() + "\" has no fixed location in the GLES2 attribute table.");
        }
    }
}

} // namespace
#endif
namespace {

/**
 * @brief Owns an OpenGL shader object and deletes it when going out of scope.
 *
 * Shader objects are only needed until the program is linked. Holding them in this class makes sure
 * they are deleted on every path, including when compiling or linking throws.
 */
class ShaderObject
{
public:
    explicit ShaderObject(GLuint shader)
        : m_shader(shader)
    {
    }

    ~ShaderObject()
    {
        if (m_shader != 0)
        {
            glDeleteShader(m_shader);
        }
    }

    ShaderObject(const ShaderObject&) = delete;
    auto operator=(const ShaderObject&) -> ShaderObject& = delete;
    ShaderObject(ShaderObject&&) = delete;
    auto operator=(ShaderObject&&) -> ShaderObject& = delete;

    /**
     * @brief Returns the shader object's name.
     * @return The OpenGL shader object.
     */
    auto Get() const -> GLuint
    {
        return m_shader;
    }

    /**
     * @brief Gives up ownership of the shader object without deleting it.
     * @return The OpenGL shader object, which the caller must delete.
     */
    auto Release() -> GLuint
    {
        const GLuint shader = m_shader;
        m_shader = 0;
        return shader;
    }

private:
    GLuint m_shader{}; //!< The owned shader object, or 0.
};

} // namespace

Shader::Shader()
    : m_shaderProgram(glCreateProgram())
{
}

Shader::~Shader()
{
    if (m_shaderProgram)
    {
        glDeleteProgram(m_shaderProgram);
    }
}

void Shader::CompileProgram(const std::string& vertexShaderSource,
                            const std::string& fragmentShaderSource, bool speculative)
{
    // The shader objects are deleted when leaving this function, also if the fragment shader
    // fails to compile or linking fails, as they are no longer needed after linking.
    const ShaderObject vertexShader(CompileShader(vertexShaderSource, GL_VERTEX_SHADER, speculative));
    const ShaderObject fragmentShader(CompileShader(fragmentShaderSource, GL_FRAGMENT_SHADER, speculative));

    glAttachShader(m_shaderProgram, vertexShader.Get());
    glAttachShader(m_shaderProgram, fragmentShader.Get());

#ifdef USE_GLES2
    BindAttributeLocations(m_shaderProgram);
#endif

    glLinkProgram(m_shaderProgram);

    glDetachShader(m_shaderProgram, vertexShader.Get());
    glDetachShader(m_shaderProgram, fragmentShader.Get());

    GLint programLinked;
    glGetProgramiv(m_shaderProgram, GL_LINK_STATUS, &programLinked);
    if (programLinked == GL_TRUE)
    {
#ifdef USE_GLES2
        CheckAttributeLocations(m_shaderProgram);
#endif
        return;
    }

    GLint infoLogLength{};
    glGetProgramiv(m_shaderProgram, GL_INFO_LOG_LENGTH, &infoLogLength);
    std::vector<char> message(infoLogLength + 1);
    glGetProgramInfoLog(m_shaderProgram, infoLogLength, nullptr, message.data());

    std::string linkError = "[Shader] Error linking compiled shader program: " + std::string(message.data());
    if (speculative)
    {
        LOG_DEBUG(linkError);
    }
    else
    {
        LOG_ERROR(linkError);
    }
    LOG_DEBUG("[Shader] Vertex shader source: " + vertexShaderSource);
    LOG_DEBUG("[Shader] Fragment shader source: " + fragmentShaderSource);
    throw ShaderException(linkError, ShaderException::Kind::Link);
}

bool Shader::Validate(std::string& validationMessage) const
{
    GLint result{GL_FALSE};
    int infoLogLength;

    glValidateProgram(m_shaderProgram);

    glGetProgramiv(m_shaderProgram, GL_VALIDATE_STATUS, &result);
    glGetProgramiv(m_shaderProgram, GL_INFO_LOG_LENGTH, &infoLogLength);
    if (infoLogLength > 0)
    {
        std::vector<char> validationErrorMessage(infoLogLength + 1);
        glGetProgramInfoLog(m_shaderProgram, infoLogLength, nullptr, validationErrorMessage.data());
        validationMessage = std::string(validationErrorMessage.data());
    }

    return result;
}

void Shader::Bind() const
{
    if (m_shaderProgram > 0)
    {
        glUseProgram(m_shaderProgram);
    }
}

void Shader::Unbind()
{
    glUseProgram(0);
}

void Shader::SetUniformFloat(const char* uniform, float value) const
{
    auto location = glGetUniformLocation(m_shaderProgram, uniform);
    if (location < 0)
    {
        return;
    }
    glUniform1fv(location, 1, &value);
}

void Shader::SetUniformInt(const char* uniform, int value) const
{
    auto location = glGetUniformLocation(m_shaderProgram, uniform);
    if (location < 0)
    {
        return;
    }
    glUniform1iv(location, 1, &value);
}

void Shader::SetUniformFloat2(const char* uniform, const glm::vec2& values) const
{
    auto location = glGetUniformLocation(m_shaderProgram, uniform);
    if (location < 0)
    {
        return;
    }
    glUniform2fv(location, 1, glm::value_ptr(values));
}

void Shader::SetUniformInt2(const char* uniform, const glm::ivec2& values) const
{
    auto location = glGetUniformLocation(m_shaderProgram, uniform);
    if (location < 0)
    {
        return;
    }
    glUniform2iv(location, 1, glm::value_ptr(values));
}

void Shader::SetUniformFloat3(const char* uniform, const glm::vec3& values) const
{
    auto location = glGetUniformLocation(m_shaderProgram, uniform);
    if (location < 0)
    {
        return;
    }
    glUniform3fv(location, 1, glm::value_ptr(values));
}

void Shader::SetUniformInt3(const char* uniform, const glm::ivec3& values) const
{
    auto location = glGetUniformLocation(m_shaderProgram, uniform);
    if (location < 0)
    {
        return;
    }
    glUniform3iv(location, 1, glm::value_ptr(values));
}

void Shader::SetUniformFloat4(const char* uniform, const glm::vec4& values) const
{
    auto location = glGetUniformLocation(m_shaderProgram, uniform);
    if (location < 0)
    {
        return;
    }
    glUniform4fv(location, 1, glm::value_ptr(values));
}

void Shader::SetUniformInt4(const char* uniform, const glm::ivec4& values) const
{
    auto location = glGetUniformLocation(m_shaderProgram, uniform);
    if (location < 0)
    {
        return;
    }
    glUniform4iv(location, 1, glm::value_ptr(values));
}

void Shader::SetUniformMat3x4(const char* uniform, const glm::mat3x4& values) const
{
    auto location = glGetUniformLocation(m_shaderProgram, uniform);
    if (location < 0)
    {
        return;
    }
#ifdef USE_GLES2
    // GLES 2 has no non-square matrices. The uniform is declared mat4 there, holding the three
    // columns of the mat3x4 and a zero fourth column.
    const glm::mat4x4 padded(values[0], values[1], values[2], glm::vec4(0.0f));
    glUniformMatrix4fv(location, 1, GL_FALSE, glm::value_ptr(padded));
#else
    glUniformMatrix3x4fv(location, 1, GL_FALSE, glm::value_ptr(values));
#endif
}

void Shader::SetUniformMat4x4(const char* uniform, const glm::mat4x4& values) const
{
    auto location = glGetUniformLocation(m_shaderProgram, uniform);
    if (location < 0)
    {
        return;
    }
    glUniformMatrix4fv(location, 1, GL_FALSE, glm::value_ptr(values));
}

GLuint Shader::CompileShader(const std::string& source, GLenum type, bool speculative)
{
    GLint shaderCompiled{};

    ShaderObject shader(glCreateShader(type));
    const auto* shaderSourceCStr = source.c_str();
    glShaderSource(shader.Get(), 1, &shaderSourceCStr, nullptr);

    glCompileShader(shader.Get());

    glGetShaderiv(shader.Get(), GL_COMPILE_STATUS, &shaderCompiled);
    if (shaderCompiled == GL_TRUE)
    {
        return shader.Release();
    }

    GLint infoLogLength{};
    glGetShaderiv(shader.Get(), GL_INFO_LOG_LENGTH, &infoLogLength);
    std::vector<char> message(infoLogLength + 1);
    glGetShaderInfoLog(shader.Get(), infoLogLength, nullptr, message.data());

    std::string compileError = "[Shader] Error compiling " + std::string(type == GL_VERTEX_SHADER ? "vertex" : "fragment") + " shader: " + std::string(message.data());
    if (speculative)
    {
        LOG_DEBUG(compileError);
    }
    else
    {
        LOG_ERROR(compileError);
    }
    LOG_DEBUG("[Shader] Failed source: " + source);
    throw ShaderException(compileError, ShaderException::Kind::Compile);
}

auto Shader::GetShaderLanguageVersion() -> Shader::GlslVersion
{
    const char* shaderLanguageVersion = reinterpret_cast<const char*>(glGetString(GL_SHADING_LANGUAGE_VERSION));

    if (shaderLanguageVersion == nullptr)
    {
        return {};
    }

    std::string shaderLanguageVersionString(shaderLanguageVersion);

    // Some OpenGL implementations add non-standard-conforming text in front, e.g. WebGL, which returns "OpenGL ES GLSL ES 3.00 ..."
    // Find the first digit and start there.
    auto firstDigit = shaderLanguageVersionString.find_first_of("0123456789");
    if (firstDigit != std::string::npos && firstDigit != 0)
    {
        shaderLanguageVersionString = shaderLanguageVersionString.substr(firstDigit);
    }

    // Cut off the vendor-specific information, if any
    auto spacePos = shaderLanguageVersionString.find(' ');
    if (spacePos != std::string::npos)
    {
        shaderLanguageVersionString.resize(spacePos);
    }

    auto dotPos = shaderLanguageVersionString.find('.');
    if (dotPos == std::string::npos)
    {
        return {};
    }

    int versionMajor = std::stoi(shaderLanguageVersionString.substr(0, dotPos));
    int versionMinor = std::stoi(shaderLanguageVersionString.substr(dotPos + 1));

    return {versionMajor, versionMinor};
}

} // namespace Renderer
} // namespace libprojectM
