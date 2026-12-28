// SPDX-License-Identifier: MPL-2.0
Texture2D<float4> frame : register(t0);
#if PACKED
// The view of a Y410 texture reads U, Y, and V as red, green, and blue.
RWTexture2D<unorm float4> picture : register(u0);
#else
RWTexture2D<unorm float> picture : register(u0);
#endif

#if BITS == 8
// The 8-bit code of a 10-bit studio range value.
float code(float value) {
    return round(clamp(value / 4.0, 0.0, 255.0)) / 255.0;
}
#else
// A 10-bit code in the upper 10 bits of a 16-bit value.
float code(float value) {
    return round(clamp(value, 0.0, 1023.0)) * 64.0 / 65535.0;
}
#endif

// A 10-bit code in a 10-bit channel.
float packed(float value) {
    return round(clamp(value, 0.0, 1023.0)) / 1023.0;
}

// SMPTE ST 2084 from nits.
float3 pq(float3 nits) {
    const float m1 = 0.1593017578125;
    const float m2 = 78.84375;
    const float c1 = 0.8359375;
    const float c2 = 18.8515625;
    const float c3 = 18.6875;
    float3 l = pow(saturate(nits / 10000.0), m1);
    return pow((c1 + c2 * l) / (1.0 + c3 * l), m2);
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    uint width;
    uint rows;
    picture.GetDimensions(width, rows);
#if PACKED
    uint height = rows;
#else
    uint height = rows / 3;
#endif
    if (id.x >= width || id.y >= height) {
        return;
    }
    float3 rgb = frame[id.xy].rgb;
#if HDR
    const float3x3 bt709_to_bt2020 = {
        0.6274040, 0.3292820, 0.0433136,
        0.0690970, 0.9195400, 0.0113612,
        0.0163916, 0.0880132, 0.8955950
    };
    rgb = pq(mul(bt709_to_bt2020, rgb) * 80.0);
    const float kr = 0.2627;
    const float kb = 0.0593;
#else
    rgb = saturate(rgb);
    const float kr = 0.2126;
    const float kb = 0.0722;
#endif
    float y = kr * rgb.r + (1.0 - kr - kb) * rgb.g + kb * rgb.b;
    float cb = (rgb.b - y) / (2.0 * (1.0 - kb));
    float cr = (rgb.r - y) / (2.0 * (1.0 - kr));
#if PACKED
    picture[id.xy] = float4(packed(512.0 + 896.0 * cb), packed(64.0 + 876.0 * y), packed(512.0 + 896.0 * cr), 1.0);
#else
    picture[id.xy] = code(64.0 + 876.0 * y);
    picture[uint2(id.x, id.y + height)] = code(512.0 + 896.0 * cb);
    picture[uint2(id.x, id.y + 2 * height)] = code(512.0 + 896.0 * cr);
#endif
}
