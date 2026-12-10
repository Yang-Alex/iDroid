#include <metal_stdlib>
using namespace metal;

kernel void y420_reads(texture2d<float, access::read> src [[texture(0)]],
                       device float4 *out [[buffer(1)]], uint p [[thread_position_in_grid]]) {
    out[p] = src.read(uint2(p % 18, p / 18));
}

kernel void y420_samples(texture2d<float> src [[texture(0)]],
                         device const float2 *at [[buffer(0)]],
                         device float4 *out [[buffer(1)]], uint p [[thread_position_in_grid]]) {
    constexpr sampler nearest(coord::normalized, address::clamp_to_edge, filter::nearest);
    constexpr sampler linear(coord::normalized, address::clamp_to_edge, filter::linear);
    constexpr sampler repeat(coord::normalized, address::repeat, filter::linear);
    constexpr sampler zero(coord::normalized, address::clamp_to_zero, filter::linear);
    constexpr sampler mirror(coord::normalized, address::mirrored_repeat, filter::linear);
    out[5*p] = src.sample(nearest, at[p]);
    out[5*p+1] = src.sample(linear, at[p]);
    out[5*p+2] = src.sample(repeat, at[p]);
    out[5*p+3] = src.sample(zero, at[p]);
    out[5*p+4] = src.sample(mirror, at[p]);
}

kernel void y420_signed_math(device const int4 *input [[buffer(0)]],
                             device int4 *out [[buffer(1)]], uint p [[thread_position_in_grid]]) {
    if (p) return;
    int4 v = input[0];
    int l = 256 * ((32768 * v.x + 127) / 255);
    int3 t = l + int3(-8,-2816,14518) * v.y + int3(11483,-5850,8) * v.z + 2048;
    out[0] = int4(t, l);
    out[1] = int4(t >> 12, 0);
    out[2] = int4(clamp(t >> 12, int3(0), int3(2048)), 0);
}
