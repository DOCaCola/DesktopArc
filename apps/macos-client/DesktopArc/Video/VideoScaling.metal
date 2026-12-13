// SPDX-License-Identifier: MPL-2.0

#include <metal_stdlib>
using namespace metal;

struct ScaledVertex {
    float4 position [[position]];
    float2 textureCoordinate;
};

/// Covers the drawable with a triangle strip of four corners, which take
/// the frame's texture from the shown part of the video. The source holds
/// the top left corner of that part in xy and its size in zw, in fractions
/// of the video's width and height.
vertex ScaledVertex videoVertex(uint vertexID [[vertex_id]], constant float4 &source [[buffer(0)]]) {
    float2 corner = float2(vertexID & 1, vertexID >> 1);
    ScaledVertex out;
    out.position = float4(corner.x * 2 - 1, 1 - corner.y * 2, 0, 1);
    out.textureCoordinate = source.xy + corner * source.zw;
    return out;
}

fragment float4 videoFragment(ScaledVertex in [[stage_in]], texture2d<float> frame [[texture(0)]]) {
    constexpr sampler bilinear(filter::linear, address::clamp_to_edge);
    return float4(frame.sample(bilinear, in.textureCoordinate).rgb, 1);
}
