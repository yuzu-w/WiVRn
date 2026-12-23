#ifdef USE_FP16
#extension GL_EXT_shader_16bit_storage : require
#extension GL_EXT_shader_explicit_arithmetic_types_float16 : require
#define sfp float16_t
#else
#define sfp float
#endif

// Exact fused 4-level radius=4 (9x9=81) correlation lookup for SEA-RAFT(S).
// Properly honors ncnn VkMat cstep per tensor AND native FP16/FP32 storage!
// All coordinates & dot-product accumulations are strictly FP32.

layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;

layout(constant_id = 0)  const int H0 = 48;
layout(constant_id = 1)  const int W0 = 48;
layout(constant_id = 2)  const int C  = 256;
layout(constant_id = 3)  const float INV_SQRT_C = 0.0625;
layout(constant_id = 4)  const int H1 = 24;
layout(constant_id = 5)  const int W1 = 24;
layout(constant_id = 6)  const int H2 = 12;
layout(constant_id = 7)  const int W2 = 12;
layout(constant_id = 8)  const int H3 = 6;
layout(constant_id = 9)  const int W3 = 6;
layout(constant_id = 10) const int CS_F1  = 2304;
layout(constant_id = 11) const int CS_F20 = 2304;
layout(constant_id = 12) const int CS_F21 = 576;
layout(constant_id = 13) const int CS_F22 = 144;
layout(constant_id = 14) const int CS_F23 = 36;
layout(constant_id = 15) const int CS_FLO = 2304;
layout(constant_id = 16) const int CS_OUT = 2304;

layout(binding = 0) readonly buffer b_f1  { sfp d_f1[];  };
layout(binding = 1) readonly buffer b_f20 { sfp d_f20[]; };
layout(binding = 2) readonly buffer b_f21 { sfp d_f21[]; };
layout(binding = 3) readonly buffer b_f22 { sfp d_f22[]; };
layout(binding = 4) readonly buffer b_f23 { sfp d_f23[]; };
layout(binding = 5) readonly buffer b_flo { sfp d_flo[]; };
layout(binding = 6) writeonly buffer b_out { sfp d_out[]; };

shared float s_f1[256];

void main() {
    int x = int(gl_WorkGroupID.x);
    int y = int(gl_WorkGroupID.y);
    int tid = int(gl_LocalInvocationID.x);
    int pix = y * W0 + x;

    for (int c = tid; c < C; c += 64) {
        s_f1[c] = float(d_f1[c * CS_F1 + pix]);
    }
    barrier();

    float fx = float(x) + float(d_flo[pix]);
    float fy = float(y) + float(d_flo[CS_FLO + pix]);

    for (int idx = tid; idx < 324; idx += 64) {
        int lvl = idx / 81;
        int k = idx - lvl * 81;
        int di = k / 9 - 4;
        int dj = k % 9 - 4;

        float scale = (lvl == 0) ? 1.0 : ((lvl == 1) ? 0.5 : ((lvl == 2) ? 0.25 : 0.125));
        int hl = (lvl == 0) ? H0 : ((lvl == 1) ? H1 : ((lvl == 2) ? H2 : H3));
        int wl = (lvl == 0) ? W0 : ((lvl == 1) ? W1 : ((lvl == 2) ? W2 : W3));

        float sx = fx * scale + float(di);
        float sy = fy * scale + float(dj);

        float dot_val = 0.0;
        if (sx >= -1.0 && sx <= float(wl) && sy >= -1.0 && sy <= float(hl)) {
            int x0 = int(floor(sx));
            int y0 = int(floor(sy));
            int x1 = x0 + 1;
            int y1 = y0 + 1;
            float wx = sx - float(x0);
            float wy = sy - float(y0);
            float w00 = (1.0 - wy) * (1.0 - wx);
            float w01 = (1.0 - wy) * wx;
            float w10 = wy * (1.0 - wx);
            float w11 = wy * wx;

            bool i00 = (y0 >= 0 && y0 < hl && x0 >= 0 && x0 < wl);
            bool i01 = (y0 >= 0 && y0 < hl && x1 >= 0 && x1 < wl);
            bool i10 = (y1 >= 0 && y1 < hl && x0 >= 0 && x0 < wl);
            bool i11 = (y1 >= 0 && y1 < hl && x1 >= 0 && x1 < wl);
            int p00 = y0 * wl + x0, p01 = y0 * wl + x1, p10 = y1 * wl + x0, p11 = y1 * wl + x1;

            if (lvl == 0) {
                for (int c = 0; c < C; ++c) {
                    int base = c * CS_F20;
                    float v = (i00 ? w00 * float(d_f20[base + p00]) : 0.0)
                            + (i01 ? w01 * float(d_f20[base + p01]) : 0.0)
                            + (i10 ? w10 * float(d_f20[base + p10]) : 0.0)
                            + (i11 ? w11 * float(d_f20[base + p11]) : 0.0);
                    dot_val += s_f1[c] * v;
                }
            } else if (lvl == 1) {
                for (int c = 0; c < C; ++c) {
                    int base = c * CS_F21;
                    float v = (i00 ? w00 * float(d_f21[base + p00]) : 0.0)
                            + (i01 ? w01 * float(d_f21[base + p01]) : 0.0)
                            + (i10 ? w10 * float(d_f21[base + p10]) : 0.0)
                            + (i11 ? w11 * float(d_f21[base + p11]) : 0.0);
                    dot_val += s_f1[c] * v;
                }
            } else if (lvl == 2) {
                for (int c = 0; c < C; ++c) {
                    int base = c * CS_F22;
                    float v = (i00 ? w00 * float(d_f22[base + p00]) : 0.0)
                            + (i01 ? w01 * float(d_f22[base + p01]) : 0.0)
                            + (i10 ? w10 * float(d_f22[base + p10]) : 0.0)
                            + (i11 ? w11 * float(d_f22[base + p11]) : 0.0);
                    dot_val += s_f1[c] * v;
                }
            } else {
                for (int c = 0; c < C; ++c) {
                    int base = c * CS_F23;
                    float v = (i00 ? w00 * float(d_f23[base + p00]) : 0.0)
                            + (i01 ? w01 * float(d_f23[base + p01]) : 0.0)
                            + (i10 ? w10 * float(d_f23[base + p10]) : 0.0)
                            + (i11 ? w11 * float(d_f23[base + p11]) : 0.0);
                    dot_val += s_f1[c] * v;
                }
            }
        }
        d_out[idx * CS_OUT + pix] = sfp(dot_val * INV_SQRT_C);
    }
}
