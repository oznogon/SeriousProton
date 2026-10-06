[vertex]
#version 450
// 2D batched textured quads. Projection is passed as a packed vec4
// (2/vw, -2/vh, -1, +1) so the shader needs no mat3 (mat3 has awkward
// std140 padding and no SDL vertex-uniform advantage over this).
// Matches the GL project_matrix built in RenderTarget::finish().
layout(set = 1, binding = 0) uniform VertUBO
{
    vec4 u_proj;
};

layout(location = 0) in vec2 a_position;
layout(location = 1) in vec2 a_texcoords;
layout(location = 2) in vec4 a_color;

layout(location = 0) out vec2 v_texcoords;
layout(location = 1) out vec4 v_color;

void main()
{
    v_texcoords = a_texcoords;
    v_color = a_color;
    vec2 clip = a_position * u_proj.xy + u_proj.zw;
    gl_Position = vec4(clip, 0.0, 1.0);
}

[fragment]
#version 450
layout(set = 2, binding = 0) uniform sampler2D u_texture;

layout(location = 0) in vec2 v_texcoords;
layout(location = 1) in vec4 v_color;

layout(location = 0) out vec4 o_color;

void main()
{
    o_color = texture(u_texture, v_texcoords) * v_color;
}
