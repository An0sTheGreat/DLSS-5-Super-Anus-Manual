// Compute shader around the Vulkan neural pass (compiled to SPIR-V by scripts; see vulkan_nr_range.hpp).
// Enshrouded's DLSS output is unbounded linear HDR and the neural network produces NaN tiles around very
// bright pixels, so the pass sees a normalised, range-compressed image:
//   mode 0: Dst = compress(Src)         (game output -> scratch, the plugin's colour input and the "native" reference)
//   mode 1: Dst = expand(Dst), in place (neural result -> game output; each pixel only touches itself)
//   mode 2: Dst = resolve(Src, Dst)     (transfer / sharpness on the neural result, in the compressed domain;
//                                        Src is the untouched snapshot, so the in-place write is race free)
// Conversion: the game's encoding is decoded to nits, divided by diffuse white so reference white is 1.0, then
// rolled off above `knee` with x -> knee + r*u/(1+u), u = (x-knee)/r, r = 1-knee (monotonic, < 1, exactly
// invertible). Alpha is untouched.
[[vk::binding(0, 0)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> Src;
[[vk::binding(1, 0)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> Dst;
struct Params
{
    uint width; uint height; float knee; uint mode;
    float transfer;       // resolve: neural edit multiplier (>= 1; below 1 is applied by the plugin's intensity)
    float sharpness;      // resolve: 0..1 spatial sharpening anchored on the native snapshot
    uint encoding;        // 0/1 linear BT.709, 2 sRGB, 3 BT.2100 PQ, 4 scRGB, 5 scRGB-nl
    float diffuse_white;  // nits
};
[[vk::push_constant]] Params P;

static const float kMaxInput = 65504.0;             // fp16 limit; also clamps +inf
static const float kMaxFraction = 4095.0 / 4096.0;  // bounds the expanded range (~4095 * r above the knee)
static const float3 kLuma = float3(0.2126, 0.7152, 0.0722);

float3 SrgbToLinear(float3 v) { return select(v <= 0.04045, v / 12.92, pow((v + 0.055) / 1.055, 2.4)); }
float3 LinearToSrgb(float3 v) { return select(v <= 0.0031308, v * 12.92, 1.055 * pow(v, 1.0 / 2.4) - 0.055); }
float3 PqToNits(float3 v)
{
    const float m1 = 0.1593017578125, m2 = 78.84375, c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
    const float3 p = pow(v, 1.0 / m2);
    return 10000.0 * pow(max(p - c1, 0.0) / (c2 - c3 * p), 1.0 / m1);
}
float3 NitsToPq(float3 nits)
{
    const float m1 = 0.1593017578125, m2 = 78.84375, c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
    const float3 y = pow(nits / 10000.0, m1);
    return pow((c1 + c2 * y) / (1.0 + c3 * y), m2);
}

float3 Sanitize(float3 x) { return select(x == x, clamp(x, 0.0, kMaxInput), 0.0); }   // NaN -> 0, +inf -> fp16 max

float3 ToNormalised(float3 encoded)
{
    const float3 x = Sanitize(encoded);
    float3 nits;
    if (P.encoding == 2) nits = SrgbToLinear(min(x, 1.0)) * 100.0;
    else if (P.encoding == 3) nits = PqToNits(min(x, 1.0));
    else if (P.encoding == 4) nits = x * 80.0;
    else if (P.encoding == 5) nits = pow(x, 2.2) * 80.0;
    else nits = x * 100.0;
    return nits / P.diffuse_white;
}

float3 FromNormalised(float3 normalised)
{
    const float3 nits = normalised * P.diffuse_white;
    if (P.encoding == 2) return LinearToSrgb(min(nits / 100.0, 1.0));
    if (P.encoding == 3) return NitsToPq(min(nits, 10000.0));
    if (P.encoding == 4) return nits / 80.0;
    if (P.encoding == 5) return pow(nits / 80.0, 1.0 / 2.2);
    return nits / 100.0;
}

float3 Compress(float3 encoded)
{
    const float3 x = Sanitize(ToNormalised(encoded));
    const float r = 1.0 - P.knee;
    const float3 u = max(x - P.knee, 0.0) / r;
    return min(x, P.knee) + r * u / (1.0 + u);
}

float3 Expand(float3 y)
{
    y = select(y == y, max(y, 0.0), 0.0);
    const float r = 1.0 - P.knee;
    const float3 s = min(max(y - P.knee, 0.0) / r, kMaxFraction);
    return FromNormalised(min(y, P.knee) + r * s / (1.0 - s));
}

float3 NativeAt(int2 p)
{
    return Src[clamp(p, int2(0, 0), int2(P.width, P.height) - 1)].rgb;
}

// Same arithmetic as the DX12 resolve (neural_resample.hlsl, residual path without edge protection) at 100%
// resolution. Colour strength is applied by the plugin, so it is 1 here.
float3 Resolve(int2 pixel, float3 native, float3 neural)
{
    const float3 edit = neural - native;
    float3 result = native + edit * P.transfer;
    if (P.sharpness > 0)
    {
        const float3 e = NativeAt(pixel + int2(1, 0)), w = NativeAt(pixel - int2(1, 0));
        const float3 n = NativeAt(pixel - int2(0, 1)), s = NativeAt(pixel + int2(0, 1));
        const float minY = min(dot(native, kLuma), min(min(dot(e, kLuma), dot(w, kLuma)), min(dot(n, kLuma), dot(s, kLuma))));
        const float maxY = max(dot(native, kLuma), max(max(dot(e, kLuma), dot(w, kLuma)), max(dot(n, kLuma), dot(s, kLuma))));
        const float range = maxY - minY;
        const float gain = P.sharpness * (0.2 + 0.8 * saturate(1 - range / (abs(maxY) + 1e-4)));
        if (range > 1e-5) result += (native - (e + w + n + s) * 0.25) * gain;
    }
    return result;
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= P.width || id.y >= P.height) return;
    if (P.mode == 0) { const float4 c = Src[id.xy]; Dst[id.xy] = float4(Compress(c.rgb), c.a); }
    else if (P.mode == 1) { const float4 c = Dst[id.xy]; Dst[id.xy] = float4(Expand(c.rgb), c.a); }
    else { const float4 c = Dst[id.xy]; Dst[id.xy] = float4(Resolve(int2(id.xy), Src[id.xy].rgb, c.rgb), c.a); }
}
