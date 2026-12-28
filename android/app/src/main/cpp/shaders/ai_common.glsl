// AI noise reduction (0.34.0): shared maths for ai_pack.comp / ai_apply.comp.
// Must match tools/npu/denoiser.py (channel_ab, model_input) exactly: the model
// was trained on that encoding.
//
// The quad texel is (R, mean(Gr, Gb), B) white-balanced and lens-shading corrected
// (unpack.comp); alpha = 1 for a clipped highlight, else 0.1 x shading gain.
// Noise: Var(x) = a*x + b per channel, a = S*g, b = O*g^2 with g = wb gain x
// shading gain, halved for G (mean of two photosites). S/O are the calibrated
// (true) noise of this frame, not the NR-character-adjusted ones.

layout(push_constant) uniform AiPush {
    vec4 so;     // x: S, y: O, z: strength 0..1, w: unused
    vec4 quant;  // x: input scale, y: input zero point, z: output scale, w: output zero point
    vec4 model;  // x: grain scale, y: |detail| clip (hpMax), z: zMax, w: unused
} A;

const int kAiWgX = 16, kAiWgY = 8, kAiApron = 2; // 5x5 box mean = apron 2
const int kAiTileW = kAiWgX + 2 * kAiApron, kAiTileH = kAiWgY + 2 * kAiApron;

float aiShade(float alpha) { return alpha > 0.5 ? 1.0 : max(alpha * 10.0, 1.0); }

void aiChannelAB(float alpha, out vec3 a, out vec3 b) {
    vec3 g = P.wbGains.rgb * aiShade(alpha);
    const vec3 half_ = vec3(1.0, 0.5, 1.0);
    a = A.so.x * g * half_;
    b = max(A.so.y * g * g * half_, vec3(1e-7));
}

// Generalised Anscombe Transform: noise sigma ~= 1 at every brightness.
vec3 aiGat(vec3 x, vec3 a, vec3 b) {
    return clamp((2.0 / a) * sqrt(max(a * max(x, vec3(0.0)) + 0.375 * a * a + b, vec3(0.0))), vec3(0.0), vec3(A.model.z));
}

// Mäkitalo & Foi (2013) closed-form approximation of the exact unbiased inverse
// (same as tools/npu/noise_model.py gat_inverse(exact=False)).
float aiGatInverse1(float z, float a, float b) {
    float sigma2 = b / (a * a);
    float d = max(z, 0.0);
    float dMin = 2.0 * sqrt(0.375 + sigma2);
    if (d <= dMin) return 0.0;
    float invD = 1.0 / d;
    float invD2 = invD * invD;
    const float kSqrt32 = 1.22474487139;
    float yP = 0.25 * d * d + 0.25 * kSqrt32 * invD - 1.375 * invD2 + 0.625 * kSqrt32 * invD2 * invD - 0.125 - sigma2;
    return max(a * yP, 0.0);
}

vec3 aiGatInverse(vec3 z, vec3 a, vec3 b) {
    return vec3(aiGatInverse1(z.r, a.r, b.r), aiGatInverse1(z.g, a.g, b.g), aiGatInverse1(z.b, a.b, b.b));
}

#ifndef AI_NO_TILE
// Staged Anscombe values of the workgroup tile + apron (clipped texels marked by alpha).
shared vec3 sZ[kAiTileH][kAiTileW];

void aiLoadTile(ivec2 size) {
    ivec2 origin = ivec2(gl_WorkGroupID.xy) * ivec2(kAiWgX, kAiWgY) - kAiApron;
    for (uint i = gl_LocalInvocationIndex; i < uint(kAiTileW * kAiTileH); i += uint(kAiWgX * kAiWgY)) {
        ivec2 t = ivec2(int(i) % kAiTileW, int(i) / kAiTileW);
        vec4 c = imageLoad(quadIn, clamp(origin + t, ivec2(0), size - 1)); // edge replication, as box_mean()
        vec3 a, b;
        aiChannelAB(c.a, a, b);
        sZ[t.y][t.x] = aiGat(c.rgb, a, b);
    }
    barrier();
}

vec3 aiBoxMean(ivec2 local) {
    vec3 s = vec3(0.0);
    for (int dy = -2; dy <= 2; ++dy)
        for (int dx = -2; dx <= 2; ++dx) s += sZ[local.y + kAiApron + dy][local.x + kAiApron + dx];
    return s / 25.0;
}
#endif // AI_NO_TILE
