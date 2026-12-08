//
// Created by micha on 20/10/2025.
//
#include <fstream>
#include <sstream>
#include "Material.h"

#include <iostream>
#include <glm/gtc/type_ptr.hpp>

#include "../../editor/Editor.h"
#include "../Components/Camera.h"
#include "../Components/Light.h"


namespace core {
    Texture* Material::defaultTexture = nullptr;

    Material::Material(const std::string &vertexShaderPath, const std::string &fragmentShaderPath)
        : vertexShaderPath(vertexShaderPath), fragmentShaderPath(fragmentShaderPath) {
        const GLuint vertexShader = GenerateShader(vertexShaderPath, GL_VERTEX_SHADER);
        const GLuint fragmentShader = GenerateShader(fragmentShaderPath, GL_FRAGMENT_SHADER);

        const unsigned int program = GenerateShaderProgram(vertexShader, fragmentShader);

        shaderProgram = program;
    }
    Material::~Material() {
        glDeleteProgram(shaderProgram);
    }

    void Material::SetTexture2D(const std::string& name, const GLuint tex) {
        textures2D[name] = tex;
    }
    void Material::SetTexture3D(const std::string& name, const GLuint tex) {
        textures3D[name] = tex;
    }
    void Material::SetVec3(const std::string& name, const glm::vec3& value) {
        vec3Uniforms[name] = value;
    }
    void Material::SetVec4(const std::string& name, const glm::vec4& value) {
        vec4Uniforms[name] = value;
    }
    void Material::SetMat4(const std::string& name, const glm::mat4& value) {
        mat4Uniforms[name] = value;
    }
    void Material::SetFloat(const std::string& name, float value) {
        floatUniforms[name] = value;
    }
    void Material::SetInt(const std::string& name, int value) {
        intUniforms[name] = value;
    }

    void UploadLights(GLuint shader, const std::vector<Light*>& lights)
    {
        glUseProgram(shader);

        for (int i = 0; i < lights.size(); i++)
        {
            const Light* light = lights[i];

            // Build uniform name dynamically
            std::string base = "lights[" + std::to_string(i) + "].";

            glUniform1i(glGetUniformLocation(shader, (base + "type").c_str()),
                        light->lightType);

            glUniform4fv(glGetUniformLocation(shader, (base + "color").c_str()),
                         1, glm::value_ptr(light->color));

            glUniform3fv(glGetUniformLocation(shader, (base + "position").c_str()),
                         1, glm::value_ptr(light->gameObject->transform.position));

            glUniform3fv(glGetUniformLocation(shader, (base + "rotation").c_str()),
                         1, glm::value_ptr(light->gameObject->transform.forward));

            glUniform1f(glGetUniformLocation(shader, (base + "attenuation").c_str()), light->attenuation);
        }

        GLint loc = glGetUniformLocation(shader, "lightsAmount");
        if (loc == -1) return;
        glUniform1i(loc, lights.size());
    }
    void Material::Bind() {
        glUseProgram(shaderProgram);

        if (textures2D.find("_MainTex") == textures2D.end()) {
            if (defaultTexture == nullptr) defaultTexture = new Texture("Assets/textures/white.png");
            this->SetTexture2D("_MainTex", defaultTexture->getId());
        }

        this->SetFloat("smoothness", this->smoothness);
        this->SetFloat("metallic", this->metallic);

        UploadLights(shaderProgram, editor::Editor::activeScene->lights);

        this->SetVec4("ambientColor", editor::Editor::activeScene->ambientColor);
        this->SetFloat("ambientIntensity", editor::Editor::activeScene->ambientIntensity);

        { // bind viewDirection
            GLint loc = glGetUniformLocation(shaderProgram, "cameraPos");
            if (loc != -1) {
                glUniform3fv(loc, 1, glm::value_ptr(Camera::GetMainCamera()->gameObject->transform.position));
            }
        }

        // upload uniforms
        for (auto& [name, value] : vec3Uniforms) {
            GLint loc = glGetUniformLocation(shaderProgram, name.c_str());
            if (loc == -1) continue; // uniform not found
            glUniform3fv(loc, 1, glm::value_ptr(value));
        }
        for (auto& [name, value] : vec4Uniforms) {
            GLint loc = glGetUniformLocation(shaderProgram, name.c_str());
            if (loc == -1) continue; // uniform not found
            glUniform4fv(loc, 1, glm::value_ptr(value));
        }
        for (auto& [name, value] : mat4Uniforms) {
            GLint loc = glGetUniformLocation(shaderProgram, name.c_str());
            if (loc == -1) continue; // uniform not found
            glUniformMatrix4fv(loc, 1, GL_FALSE, glm::value_ptr(value));
        }
        for (auto& [name, value] : floatUniforms) {
            GLint loc = glGetUniformLocation(shaderProgram, name.c_str());
            if (loc == -1) continue; // uniform not found
            glUniform1f(loc, value);
        }
        for (auto& [name, value] : intUniforms) {
            GLint loc = glGetUniformLocation(shaderProgram, name.c_str());
            if (loc == -1) continue;
            glUniform1i(loc, value);
        }

        // bind textures
        int i = 0;
        for (auto& [name, tex] : textures2D) {
            glActiveTexture(GL_TEXTURE0 + i);
            glBindTexture(GL_TEXTURE_2D, tex);
            glUniform1i(glGetUniformLocation(shaderProgram, name.c_str()), i);
            i++;
        }
        for (auto& [name, tex] : textures3D) {
            glActiveTexture(GL_TEXTURE0 + i);
            glBindTexture(GL_TEXTURE_3D, tex);
            glUniform1i(glGetUniformLocation(shaderProgram, name.c_str()), i);
            i++;
        }
    }

    // Private
    // Replaces every `#include "file"` line with that file's contents, recursively. Paths are relative to the file that includes them.
    inline std::string ExpandIncludes(const std::filesystem::path& path, int depth = 0) {
        if (depth > 8) {
            std::cerr << "Include nesting too deep (circular include?) in " << path << std::endl;
            return "";
        }
        std::ifstream file(path);
        if (!file) {
            std::cerr << "Can't open shader file " << path << std::endl;
            return "";
        }

        std::string result;
        std::string line;
        int lineNumber = 0;
        while (std::getline(file, line)) {
            lineNumber++;
            const size_t firstChar = line.find_first_not_of(" \t");
            const bool isInclude = firstChar != std::string::npos && line.compare(firstChar, 8, "#include") == 0;
            if (!isInclude) {
                result += line + "\n";
                continue;
            }
            const size_t openQuote = line.find('"', firstChar);
            const size_t closeQuote = line.find('"', openQuote + 1);
            const std::string includeName = line.substr(openQuote + 1, closeQuote - openQuote - 1);
            result += ExpandIncludes(path.parent_path() / includeName, depth + 1);
            result += "#line " + std::to_string(lineNumber + 1) + "\n";
        }
        return result;
    }

    GLuint Material::GenerateShader(const std::string &shaderPath, GLuint shaderType) {
        const std::string shaderText = ExpandIncludes(shaderPath);
        const GLuint shader = glCreateShader(shaderType);
        const char *s_str = shaderText.c_str();
        glShaderSource(shader, 1, &s_str, nullptr);
        glCompileShader(shader);
        GLint success = 0;
        glGetShaderiv(shader, GL_COMPILE_STATUS, &success);
        if (!success) {
            char infoLog[512];
            glGetShaderInfoLog(shader, 512, nullptr, infoLog);
            printf("Error! Shader issue [%s]: %s\n", shaderPath.c_str(), infoLog);
        }
        return shader;
    }

    const unsigned int Material::GenerateShaderProgram(const GLuint vertexShader, const GLuint fragmentShader) {
        int success;
        char infoLog[512];
        const unsigned int modelShaderProgram = glCreateProgram();
        glAttachShader(modelShaderProgram, vertexShader);
        glAttachShader(modelShaderProgram, fragmentShader);
        glLinkProgram(modelShaderProgram);
        glGetProgramiv(modelShaderProgram, GL_LINK_STATUS, &success);
        if (!success) {
            glGetProgramInfoLog(modelShaderProgram, 512, nullptr, infoLog);
            printf("Error! Making Shader Program: %s\n", infoLog);
        }

        glDeleteShader(vertexShader);
        glDeleteShader(fragmentShader);

        return modelShaderProgram;
    }
}
