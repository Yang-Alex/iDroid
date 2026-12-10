#include <metal_stdlib>
using namespace metal;
struct V { float4 position [[position]]; uint triangle [[flat]]; };
struct Params { float alpha[4]; };
struct Colors { half4 color [[color(0)]]; half4 unused [[color(1)]]; float unused2 [[color(2)]]; };
vertex V cover(uint id [[vertex_id]]) {
    const float2 p[3]={float2(-1,-1),float2(3,-1),float2(-1,3)};
    return {float4(p[id%3],0,1),id/3};
}
fragment Colors dest_over(V in [[stage_in]],constant Params&p [[buffer(0)]],device atomic_uint*counter [[buffer(1)]]) {
    half a=half(p.alpha[in.triangle]);half3 rgb;
    switch(in.triangle&3u){
    case 0:rgb=half3(.25h,.5h,.75h);break;
    case 1:rgb=half3(.75h,.25h,.125h);break;
    case 2:rgb=half3(.125h,.75h,.5h);break;
    default:rgb=half3(.5h,.125h,.25h);break;}
    atomic_fetch_add_explicit(counter,1u,memory_order_relaxed);
    return {half4(rgb*a,a),half4(0),0};
}
