#include <metal_stdlib>
using namespace metal;
vertex float4 cover(uint v [[vertex_id]]) {
    const float2 p[3] = {float2(-1,-1),float2(3,-1),float2(-1,3)};
    return float4(p[v],0,1);
}
struct Colors { half4 color [[color(0)]]; half4 extra [[color(1)]]; float mask [[color(2)]]; };
fragment Colors initialize(float4 p [[position]]) {
    half a = half(uint(p.x)%251)/255.0h;
    return {half4(1,1,1,a),half4(.25,.5,.75,1),1};
}
fragment Colors fetch_color(half4 old [[color(0)]]) {
    return {half4(old.rgb,old.a>0 ? 1.0h:0.0h),half4(.25,.5,.75,1),1};
}
