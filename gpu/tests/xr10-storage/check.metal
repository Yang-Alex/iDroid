#include <metal_stdlib>
using namespace metal;

kernel void xr10_write(texture2d<float, access::write> dst [[texture(0)]],
                       device const float4 *input [[buffer(0)]],
                       uint2 p [[thread_position_in_grid]]) {
    dst.write(input[p.x & 15], p);
}

kernel void xr10_read(texture2d<float, access::read> src [[texture(0)]],
                      device float4 *output [[buffer(0)]],
                      uint2 p [[thread_position_in_grid]]) {
    output[p.x] = src.read(p);
}

kernel void xr10_write_phase(texture2d<float, access::write> dst [[texture(0)]],
                             device const float4 *input [[buffer(0)]],
                             constant uint &phase [[buffer(1)]],
                             uint2 p [[thread_position_in_grid]]) {
    float4 v = input[p.x & 15];
    v.a = float(phase) / 255.0f;
    dst.write(v, p);
}

kernel void xr10_read_write(texture2d<float, access::read_write> dst [[texture(0)]],
                            device float4 *before [[buffer(0)]],
                            uint2 p [[thread_position_in_grid]]) {
    float4 v = dst.read(p);
    before[p.y * 32 + p.x] = v;
    dst.write(float4(v.b, v.r * 0.5f, v.g + 0.25f, 1.0f - v.a), p);
}

kernel void xr10_read_write_alpha_step(texture2d<float, access::read_write> dst [[texture(0)]],
                                       device float4 *before [[buffer(0)]],
                                       uint2 p [[thread_position_in_grid]]) {
    float4 v = dst.read(p);
    before[p.x] = v;
    v.a += 1.0f / 255.0f;
    dst.write(v, p);
}
