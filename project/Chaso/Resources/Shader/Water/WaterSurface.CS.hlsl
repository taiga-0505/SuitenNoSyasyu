// =============================================================================
// WaterSurface.CS.hlsl - 水面の高さマップ（CPU 読み戻し用）
//
// Water.VS.hlsl と同じ変位（WaterWaves.hlsli）から、ワールド XZ の格子ごとの水面の高さを求める。
// RenderWaterSurface.cpp がこれを READBACK バッファへコピーし、浮力などの CPU 側が
// RC::SampleWaterWaveHeight で読む。式を GPU にしか置かないための仕組み。
//
// 波の変位は横（XZ）にも動くので、「変位後に (x, z) へ来る元の格子点 s」を
// s = (x, z) - offset(s).xz の不動点反復で探してから、その s の高さを書く。
// インタラクティブ波紋（t4）は入れない（波紋は RC::SampleInteractiveWaterHeight で別に足す）。
// =============================================================================

#include "WaterWaves.hlsli"

/// @brief 高さマップが覆う範囲
cbuffer SurfaceParams : register(b0)
{
    float2 gOrigin;     ///< テクセル (0, 0) の中心のワールド XZ
    float2 gTexelSize;  ///< 1 テクセルのワールド幅（m。XZ）
    uint2  gSize;       ///< 高さマップのテクセル数
    uint   gIterations; ///< XZ 変位の逆解きの反復回数
    float  gPad;        ///< 未使用
};

RWTexture2D<float> gOutHeight : register(u0); ///< 静水面からの高さ（m）

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= gSize.x || id.y >= gSize.y) {
        return;
    }
    float2 p = gOrigin + float2(id.xy) * gTexelSize;

    // 変位後に p へ来る元の格子点 s を探す（steepness が 1 未満なら数回で収束する）
    float2 s = p;
    GerstnerResult wave = ComputeGerstnerWave(float3(s.x, 0.0f, s.y), gTime);
    [loop]
    for (uint i = 0; i < gIterations; ++i) {
        s = p - wave.offset.xz;
        wave = ComputeGerstnerWave(float3(s.x, 0.0f, s.y), gTime);
    }
    gOutHeight[id.xy] = wave.offset.y;
}
