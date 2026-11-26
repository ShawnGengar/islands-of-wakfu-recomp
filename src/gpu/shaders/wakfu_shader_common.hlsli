#ifndef WAKFU_SHADER_COMMON_HLSLI_INCLUDED
#define WAKFU_SHADER_COMMON_HLSLI_INCLUDED

#define SPEC_CONSTANT_R11G11B10_NORMAL  (1u << 0)
#define SPEC_CONSTANT_ALPHA_TEST        (1u << 1)

#if !defined(__cplusplus)

#define FLT_MIN asfloat(0xff7fffff)
#define FLT_MAX asfloat(0x7f7fffff)

struct PushConstants
{
    uint64_t VertexShaderConstants;
    uint64_t PixelShaderConstants;
    uint64_t SharedConstants;
};

[[vk::push_constant]] ConstantBuffer<PushConstants> g_PushConstants;

// SharedConstants byte layout (16-byte / uint4 aligned blocks):
//   [  0 ..  63] Texture1DDescriptorIndices[16]
//   [ 64 .. 127] Texture2DDescriptorIndices[16]
//   [128 .. 191] Texture3DDescriptorIndices[16]
//   [192 .. 255] TextureCubeDescriptorIndices[16]
//   [256 .. 319] SamplerDescriptorIndices[16]
//   [320 .. 323] Booleans (uint bitmask)
//   [324 .. 327] SwappedTexcoords (uint bitmask)
//   [328 .. 335] HalfPixelOffset (float2)
//   [336 .. 339] AlphaThreshold (float)
//   [352 .. 863] LoopConstants (int4[32], 16 bytes each)
//   [864 .. 1375] VertexStreamDescriptors (32 x 16 bytes: uint64_t bda, uint32_t byteSize, uint32_t pad)
#define g_Booleans         vk::RawBufferLoad<uint>(g_PushConstants.SharedConstants + 320, 0x4)
#define g_SwappedTexcoords vk::RawBufferLoad<uint>(g_PushConstants.SharedConstants + 324, 0x4)
#define g_HalfPixelOffset  vk::RawBufferLoad<float2>(g_PushConstants.SharedConstants + 328, 0x8)
#define g_AlphaThreshold   vk::RawBufferLoad<float>(g_PushConstants.SharedConstants + 336, 0x4)

[[vk::constant_id(0)]] const uint g_SpecConstants = 0;
#define g_SpecConstants() g_SpecConstants

Texture1D<float4>   g_Texture1DDescriptorHeap[]   : register(t0, space0);
Texture2D<float4>   g_Texture2DDescriptorHeap[]   : register(t0, space1);
Texture3D<float4>   g_Texture3DDescriptorHeap[]   : register(t0, space2);
TextureCube<float4> g_TextureCubeDescriptorHeap[] : register(t0, space3);
SamplerState        g_SamplerDescriptorHeap[]     : register(s0, space4);
ByteAddressBuffer   g_VertexStreamHeap[]          : register(t0, space5);
RWByteAddressBuffer g_MemExportBuffer             : register(u0, space6);

float4 loadShaderConst(int index)
{
#ifdef XENOS_PIXEL_SHADER
    uint clamped = uint(clamp(index, 0, 223));
    return vk::RawBufferLoad<float4>(g_PushConstants.PixelShaderConstants + uint64_t(clamped) * 16, 0x10);
#else
    uint clamped = uint(clamp(index, 0, 255));
    return vk::RawBufferLoad<float4>(g_PushConstants.VertexShaderConstants + uint64_t(clamped) * 16, 0x10);
#endif
}

int4 loadLoopConst(uint index)
{
    uint clamped = min(index, 31u);
    return vk::RawBufferLoad<int4>(g_PushConstants.SharedConstants + 352 + uint64_t(clamped) * 16, 0x10);
}

uint getTexture1DDimensions(Texture1D<float4> texture)
{
    uint dim;
    texture.GetDimensions(dim);
    return max(dim, 1u);
}

uint2 getTexture2DDimensions(Texture2D<float4> texture)
{
    uint2 dim;
    texture.GetDimensions(dim.x, dim.y);
    return max(dim, uint2(1u, 1u));
}

uint3 getTexture3DDimensions(Texture3D<float4> texture)
{
    uint3 dim;
    texture.GetDimensions(dim.x, dim.y, dim.z);
    return max(dim, uint3(1u, 1u, 1u));
}

float4 tfetch1D(uint resourceDescriptorIndex, uint samplerDescriptorIndex, float texCoord, float offset)
{
    Texture1D<float4> texture = g_Texture1DDescriptorHeap[resourceDescriptorIndex];
    float coord = texCoord + offset / float(getTexture1DDimensions(texture));
#ifdef XENOS_PIXEL_SHADER
    return texture.Sample(g_SamplerDescriptorHeap[samplerDescriptorIndex], coord);
#else
    return texture.SampleLevel(g_SamplerDescriptorHeap[samplerDescriptorIndex], coord, 0.0f);
#endif
}

float4 tfetch2D(uint resourceDescriptorIndex, uint samplerDescriptorIndex, float2 texCoord, float2 offset)
{
    Texture2D<float4> texture = g_Texture2DDescriptorHeap[resourceDescriptorIndex];
    float2 coord = texCoord + offset / float2(getTexture2DDimensions(texture));
#ifdef XENOS_PIXEL_SHADER
    return texture.Sample(g_SamplerDescriptorHeap[samplerDescriptorIndex], coord);
#else
    return texture.SampleLevel(g_SamplerDescriptorHeap[samplerDescriptorIndex], coord, 0.0f);
#endif
}

float4 tfetch3D(uint resourceDescriptorIndex, uint samplerDescriptorIndex, float3 texCoord, float3 offset)
{
    Texture3D<float4> texture = g_Texture3DDescriptorHeap[resourceDescriptorIndex];
    float3 coord = texCoord + offset / float3(getTexture3DDimensions(texture));
#ifdef XENOS_PIXEL_SHADER
    return texture.Sample(g_SamplerDescriptorHeap[samplerDescriptorIndex], coord);
#else
    return texture.SampleLevel(g_SamplerDescriptorHeap[samplerDescriptorIndex], coord, 0.0f);
#endif
}

struct CubeMapData
{
    float3 cubeMapDirections[2];
    uint cubeMapIndex;
};

float4 tfetchCube(uint resourceDescriptorIndex, uint samplerDescriptorIndex, float3 texCoord, inout CubeMapData cubeMapData)
{
    uint idx = min(uint(max(texCoord.z, 0.0f)), 1u);
    float3 dir = cubeMapData.cubeMapDirections[idx];
#ifdef XENOS_PIXEL_SHADER
    return g_TextureCubeDescriptorHeap[resourceDescriptorIndex].Sample(g_SamplerDescriptorHeap[samplerDescriptorIndex], dir);
#else
    return g_TextureCubeDescriptorHeap[resourceDescriptorIndex].SampleLevel(g_SamplerDescriptorHeap[samplerDescriptorIndex], dir, 0.0f);
#endif
}

float4 getWeights1D(uint resourceDescriptorIndex, uint samplerDescriptorIndex, float texCoord, float offset)
{
    Texture1D<float4> texture = g_Texture1DDescriptorHeap[resourceDescriptorIndex];
    float w = select(isnan(texCoord), 0.0f, frac(texCoord * float(getTexture1DDimensions(texture)) + offset - 0.5f));
    return float4(w, 0.0f, 0.0f, 0.0f);
}

float4 getWeights2D(uint resourceDescriptorIndex, uint samplerDescriptorIndex, float2 texCoord, float2 offset)
{
    Texture2D<float4> texture = g_Texture2DDescriptorHeap[resourceDescriptorIndex];
    float2 w = select(isnan(texCoord), 0.0f, frac(texCoord * float2(getTexture2DDimensions(texture)) + offset - 0.5f));
    return float4(w, 0.0f, 0.0f);
}

float4 getWeights3D(uint resourceDescriptorIndex, uint samplerDescriptorIndex, float3 texCoord, float3 offset)
{
    Texture3D<float4> texture = g_Texture3DDescriptorHeap[resourceDescriptorIndex];
    float3 w = select(isnan(texCoord), 0.0f, frac(texCoord * float3(getTexture3DDimensions(texture)) + offset - 0.5f));
    return float4(w, 0.0f);
}

float4 tfetchR11G11B10(uint4 value)
{
    if (g_SpecConstants() & SPEC_CONSTANT_R11G11B10_NORMAL)
    {
        return float4(
            (value.x & 0x00000400 ? -1.0f : 0.0f) + ((value.x & 0x3FF) / 1024.0f),
            (value.x & 0x00200000 ? -1.0f : 0.0f) + (((value.x >> 11) & 0x3FF) / 1024.0f),
            (value.x & 0x80000000 ? -1.0f : 0.0f) + (((value.x >> 22) & 0x1FF) / 512.0f),
            0.0f);
    }
    else
    {
        return asfloat(value);
    }
}

float4 tfetchTexcoord(uint swappedTexcoords, float4 value, uint semanticIndex)
{
    return (swappedTexcoords & (1u << min(semanticIndex, 31u))) != 0 ? value.yxwz : value;
}

float4 vfetchRaw(uint constIndex, uint elementIndex, uint strideDwords, int offsetDwords)
{
    uint slot = constIndex & 0x1Fu;
    uint64_t streamInfoAddr = g_PushConstants.SharedConstants + 864ull + uint64_t(slot) * 16ull;
    uint64_t streamBda = vk::RawBufferLoad<uint64_t>(streamInfoAddr, 0x8);
    uint streamBytes = vk::RawBufferLoad<uint>(streamInfoAddr + 8ull, 0x4);
    uint strideBytes = max(strideDwords, 1u) * 4u;
    int byteAddr = int(elementIndex * strideBytes) + offsetDwords * 4;
    if (streamBda == 0ull || byteAddr < 0 || uint(byteAddr) + 16u > streamBytes)
        return float4(0.0f, 0.0f, 0.0f, 0.0f);
    return vk::RawBufferLoad<float4>(streamBda + uint64_t(uint(byteAddr)), 0x4);
}

void flushMemExport(float4 eA, float4 eM0, float4 eM1, float4 eM2, float4 eM3, float4 eM4)
{
    uint offsetBytes = asuint(eA.x);
    if (offsetBytes != 0u)
    {
        g_MemExportBuffer.Store4(0, asuint(eM0));
    }
}

float4 cube(float4 value, inout CubeMapData cubeMapData)
{
    uint index = min(cubeMapData.cubeMapIndex, 1u);
    cubeMapData.cubeMapDirections[index] = value.xyz;
    cubeMapData.cubeMapIndex = min(cubeMapData.cubeMapIndex + 1u, 1u);
    return float4(0.0f, 0.0f, 0.0f, float(index));
}

float4 dst(float4 src0, float4 src1)
{
    float4 dest;
    dest.x = 1.0f;
    dest.y = src0.y * src1.y;
    dest.z = src0.z;
    dest.w = src1.w;
    return dest;
}

float4 max4(float4 src0)
{
    return max(max(src0.x, src0.y), max(src0.z, src0.w));
}

#endif

#endif
