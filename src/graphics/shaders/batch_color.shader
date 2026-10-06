[vertex]
#version 450
// 2D batched color-only quads/lines. Same projection packing as batch_textured.
layout(set = 1, binding = 0) uniform VertUBO
{
    vec4 u_proj;
};

layout(location = 0) in vec2 a_position;
layout(location = 1) in vec4 a_color;

layout(location = 0) out vec4 v_color;

void main()
{
    v_color = a_color;
    vec2 clip = a_position * u_proj.xy + u_proj.zw;
    gl_Position = vec4(clip, 0.0, 1.0);
}

[fragment]
#version 450
layout(location = 0) in vec4 v_color;

layout(location = 0) out vec4 o_color;

void main()
{
    o_color = v_color;
}
