#version 450

layout(location = 0) in vec4 v_color;
layout(location = 1) in vec2 v_uv;

layout(location = 0) out vec4 o_color;

layout(set = 0, binding = 0) uniform sampler2D u_texture;

layout(push_constant) uniform Push {
    // x = color_scale (1.0 / 2.0 / 4.0)
    // y = alpha_ref (0..1)
    // z = alpha_sign (+1 for GREATER/GE, -1 for LESS/LE, 0 for ALWAYS/NEVER)
    // w = alpha_eps (threshold for (a - ref) * sign < eps -> discard)
    vec4 params;
} pc;

void main() {
    vec4 t = texture(u_texture, v_uv);
    vec4 c = vec4(t.rgb * v_color.rgb * pc.params.x, t.a * v_color.a);
    if ((c.a - pc.params.y) * pc.params.z < pc.params.w) {
        discard;
    }
    o_color = c;
}
