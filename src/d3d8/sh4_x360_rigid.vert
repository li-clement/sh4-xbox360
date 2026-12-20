#version 450

layout(location = 0) in vec3 a_pos;
layout(location = 1) in vec4 a_color;
layout(location = 2) in vec2 a_uv;
layout(location = 3) in vec3 a_normal;

layout(location = 0) out vec4 v_color;
layout(location = 1) out vec2 v_uv;

layout(push_constant) uniform Push {
    mat4 mvp;
    vec4 amb;
    vec4 ddir0;
    vec4 ddir1;
    vec4 ddir2;
    vec4 dcol0;
    vec4 dcol1;
    vec4 dcol2;
    vec4 ppos0;
    vec4 ppos1;
    vec4 ppos2;
    vec4 ppos3;
    vec4 pcol0;
    vec4 pcol1;
    vec4 pcol2;
    vec4 pcol3;
    vec4 patt0;
    vec4 patt1;
    vec4 patt2;
    vec4 patt3;
    vec4 tail_mul;
    vec4 lw_ctrl;
    vec4 col_fix;
    vec4 col_mask;
} pc;

void main() {
    gl_Position = pc.mvp * vec4(a_pos, 1.0);

    vec4 L = pc.amb;
    L += max(dot(a_normal, pc.ddir0.xyz), pc.ddir0.w) * pc.dcol0;
    L += max(dot(a_normal, pc.ddir1.xyz), pc.ddir1.w) * pc.dcol1;
    L += max(dot(a_normal, pc.ddir2.xyz), pc.ddir2.w) * pc.dcol2;

    vec3 d0 = pc.ppos0.xyz - a_pos;
    float invd0 = inversesqrt(max(dot(d0, d0), 1e-12));
    float nd0 = max(dot(d0, a_normal) * invd0, pc.patt0.z);
    float at0 = clamp(invd0 * pc.patt0.x + pc.patt0.y, pc.patt0.z, pc.patt0.w);
    L += (nd0 * at0) * pc.pcol0;

    vec3 d1 = pc.ppos1.xyz - a_pos;
    float invd1 = inversesqrt(max(dot(d1, d1), 1e-12));
    float nd1 = max(dot(d1, a_normal) * invd1, pc.patt1.z);
    float at1 = clamp(invd1 * pc.patt1.x + pc.patt1.y, pc.patt1.z, pc.patt1.w);
    L += (nd1 * at1) * pc.pcol1;

    vec3 d2 = pc.ppos2.xyz - a_pos;
    float invd2 = inversesqrt(max(dot(d2, d2), 1e-12));
    float nd2 = max(dot(d2, a_normal) * invd2, pc.patt2.z);
    float at2 = clamp(invd2 * pc.patt2.x + pc.patt2.y, pc.patt2.z, pc.patt2.w);
    L += (nd2 * at2) * pc.pcol2;

    vec3 d3 = pc.ppos3.xyz - a_pos;
    float invd3 = inversesqrt(max(dot(d3, d3), 1e-12));
    float nd3 = max(dot(d3, a_normal) * invd3, pc.patt3.z);
    float at3 = clamp(invd3 * pc.patt3.x + pc.patt3.y, pc.patt3.z, pc.patt3.w);
    L += (nd3 * at3) * pc.pcol3;

    L.w = L.w * pc.lw_ctrl.x + pc.lw_ctrl.y;

    vec4 od0 = L * (a_color * pc.lw_ctrl.z + pc.tail_mul) + a_color * pc.lw_ctrl.w;
    vec4 cl = clamp(od0, 0.0, 1.0);

    vec3 rgb = mix(pc.col_fix.rgb, cl.rgb, pc.col_mask.x);
    float alp = mix(pc.col_fix.a, cl.a, pc.col_mask.y);
    rgb = mix(rgb, 1.0 - rgb, pc.col_mask.z);
    alp = mix(alp, 1.0 - alp, pc.col_mask.w);

    v_color = vec4(rgb, alp);
    v_uv = a_uv;
}
