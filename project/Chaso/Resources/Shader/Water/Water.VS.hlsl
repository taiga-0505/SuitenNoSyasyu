// =============================================================================
// Water.VS.hlsl - 海面・水面の頂点シェーダー
//
// Gerstner 波で頂点を変位させ、それっぽい海面のうねりを作る。
//   - 主波 3 本（GetWaveDef）＋ 障害物ごとの反射波（鏡像法）
//   - 詳細波（OceanWaves.hlsli）の変位。法線は PS 側でピクセルごとに求める
//   - インタラクティブ波紋（WaveSimulation.CS のハイトマップ）の高さ
// 法線は主波（＋反射波）の接線・従法線から求め、PS へ渡す。
// =============================================================================

#include "Water.hlsli"

// b0: WVP 行列（VS 用）
struct TransformationMatrix
{
    float4x4 WVP;                   ///< World-View-Projection 行列
    float4x4 World;                 ///< World 行列
    float4x4 worldInverseTranspose; ///< World の逆転置行列（ここでは未使用）
};

ConstantBuffer<TransformationMatrix> gTransformationMatrix : register(b0);

// b6: 水面パラメータ（WaterParams.hlsli）と波の式（WaterWaves.hlsli。t8 の FFT 変位もここで宣言）
#include "WaterWaves.hlsli"

Texture2D<float4> gInteractiveWave : register(t4); // r: 高さ, g: 引き波の泡, b: 波頭の白波, a: 墨（VS では高さだけ使う）
SamplerState gSamplerClamp : register(s2);

struct VertexShaderInput
{
    float4 position : POSITION0; ///< 頂点位置（ローカル）
    float2 texcoord : TEXCOORD0; ///< テクスチャ座標
    float3 normal   : NORMAL0;   ///< 法線（使わない。波から求め直す）
};


/// @brief エントリポイント。波で頂点を変位させ、PS 用の情報を詰める
/// @param input 頂点入力
/// @return クリップ空間位置など出力
VertexShaderOutput main(VertexShaderInput input)
{
    VertexShaderOutput output;

    // ワールド空間での頂点位置（波計算用）
    float4 worldPos = mul(input.position, gTransformationMatrix.World);

    // =========================
    // 波と障害物の干渉計算
    // =========================
    // 入射波（Gerstner 3 成分）と、障害物で反射した波を合わせて計算する。
    // 反射の詳細は ComputeGerstnerWave / AccumulateReflection を参照。
    GerstnerResult wave = ComputeGerstnerWave(worldPos.xyz, gTime);

    // インタラクティブ波紋のサンプリング
    // ハイトマップはカメラに合わせて動く窓（gWaveWindow）を覆う。窓の縁では 0 へフェードさせる
    float2 waveUV = WaveWindowUV(worldPos.xz, gWaveWindow);
    float interactiveHeight = gInteractiveWave.SampleLevel(gSamplerClamp, waveUV, 0).r
                            * WaveWindowEdgeFade(waveUV);

    // 変位適用
    worldPos.xyz += wave.offset;
    worldPos.y += interactiveHeight;

    // 法線を接線・従法線から計算（外積）
    // ※ 波紋の法線はここでは足さない。PS がピクセルごとに求めて合成する
    //   （以前は VS と PS の両方で足していて、波紋の傾きが二重に入っていた）
    float3 N = normalize(cross(wave.binormal, wave.tangent));

    // 変位後のワールド位置を WVP で投影
    // World 逆行列を使って元のローカルに戻してから WVP する代わりに、
    // 直接 View*Proj を適用するために、World の逆を避けて VP を使う
    // ※ 現状この VP は単位行列 × WVP × 単位行列で、以降どこからも使っていない（下の簡易版で投影している）
    float4x4 VP = mul(
        mul(float4x4(1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1), gTransformationMatrix.WVP),
        float4x4(1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1)
    );

    // 簡易的に: 元のローカル空間に offset を加えて WVP で変換
    // （offset はワールドで求めた値なので、World に回転・拡縮が無い前提）
    float4 displacedLocal = input.position;
    displacedLocal.xyz += wave.offset;
    displacedLocal.y += interactiveHeight;
    output.position = mul(displacedLocal, gTransformationMatrix.WVP);

    output.texcoord = input.texcoord;
    output.normal = N;
    output.worldPosition = worldPos.xyz;
    output.instColor = float4(1, 1, 1, 1);
    output.waveHeight = wave.offset.y + interactiveHeight;

    // 変位前の XZ（グリッドは平面なので線形補間しても正確）と、主波の水平変位の偏微分
    output.restXZ = worldPos.xz - wave.offset.xz;
    output.mainJacobian = float3(wave.tangent.x - 1.0, wave.binormal.z - 1.0, wave.tangent.z);

    return output;
}
