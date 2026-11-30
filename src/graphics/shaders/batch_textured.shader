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
layout(location = 2) out vec2 v_virtual_position;

void main()
{
    v_texcoords = a_texcoords;
    v_color = a_color;
    v_virtual_position = a_position;
    vec2 clip = a_position * u_proj.xy + u_proj.zw;
    gl_Position = vec4(clip, 0.0, 1.0);
}

[fragment]
#version 450
layout(set = 2, binding = 0) uniform sampler2D u_texture;
layout(set = 2, binding = 1) uniform sampler2D u_circleMask;

layout(location = 0) in vec2 v_texcoords;
layout(location = 1) in vec4 v_color;
layout(location = 2) in vec2 v_virtual_position;
layout(set = 3, binding = 0) uniform ClipUBO { vec4 u_circle_clip; };

layout(location = 0) out vec4 o_color;

void main()
{
    float coverage = 1.0;
    if (u_circle_clip.w > 0.5)
    {
        vec2 mask_uv = (v_virtual_position - (u_circle_clip.xy - u_circle_clip.zz))
            / (2.0 * u_circle_clip.z);
        coverage = 1.0 - texture(u_circleMask, mask_uv).a;
    }
    else if (u_circle_clip.w < -0.5)
    {
        coverage = step(distance(v_virtual_position, u_circle_clip.xy), u_circle_clip.z);
    }
    if (coverage <= 0.0)
        discard;
    o_color = texture(u_texture, v_texcoords) * v_color;
    o_color.a *= coverage;
}
