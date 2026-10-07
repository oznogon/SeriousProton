#include "graphics/shader.h"

namespace sp
{
Shader::Shader(const string& shader_name, const string&, const std::vector<string>&,
    const std::unordered_map<string, int>&)
: name(shader_name), program(0)
{
}

Shader::Shader(const string& shader_name, P<ResourceStream>, const std::vector<string>&,
    const std::unordered_map<string, int>&)
: name(shader_name), program(0)
{
}

Shader::Shader(const string& shader_name, const string& code,
    const std::unordered_map<string, int>& mapping)
: Shader(shader_name, code, {}, mapping)
{
}

Shader::Shader(const string& shader_name, P<ResourceStream> code,
    const std::unordered_map<string, int>& mapping)
: Shader(shader_name, code, {}, mapping)
{
}

void Shader::bind()
{
}

int Shader::getUniformLocation(const string&)
{
    return -1;
}

int Shader::getAttributeLocation(const string&)
{
    return -1;
}
}
