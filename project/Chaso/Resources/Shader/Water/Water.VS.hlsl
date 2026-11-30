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

// b6: 水面パラメータ（PS と共有、VS でも波の計算に使用）
cbuffer WaterParams : register(b6)
{
    float  gTime;         ///< 経過時間（秒）
    float  gWaveHeight;   ///< 主波の高さスケール
    float  gWaveSpeed;    ///< 主波の速度スケール
    float  gWaveFreq;     ///< 主波の周波数

    float  gWaveHeight2;  ///< 第 2 波の高さ
    float  gWaveSpeed2;   ///< 第 2 波の速度
    float  gWaveFreq2;    ///< 第 2 波の周波数
    float  gWaveSteepness; ///< Gerstner の鋭さ（0〜1）

    float4 gWaterShallowColor;  ///< 浅瀬の色
    float4 gWaterDeepColor;     ///< 深海の色

    float  gFresnelPower;       ///< フレネル指数
    float  gSpecularPower;      ///< スペキュラ指数
    float  gNormalScrollSpeed;  ///< 法線マップスクロール速度
    float  gNormalStrength;     ///< 法線マップ強度

    float4 gInvScreenSize; ///< xy: 画面サイズの逆数
    float4 gCameraNearFar; ///< x: near, y: far
    float4 gFoamParams;    ///< x: foamDepth, y: foamScale, z: 波の高さによる色付けの強さ（crestTint）
    float4 gFoamColor;     ///< 泡の色（rgb）と強さ（a）

    float4 gObstacles[4];  ///< 障害物（xyz: 位置, w: 半径）
    float4 gObstacleCount; ///< x: 障害物の数, y: 反射の強さ, z: 反射の到達範囲（半径倍率）

    float4 gOceanParams;   ///< x: 詳細波の強さ, y: 尖り（choppy）, z: 白波の強さ, w: 頂点で変位させる最短波長（m）
    float4 gOceanParams2;  ///< x: 透明度（m）, y: 遠景フェード距離（m）, z: 法線マップのタイルサイズ（m。0 = 従来 UV）, w: 白波の量
    float4 gSssColor;      ///< rgb: 波頭を透ける光の色, a: 強さ
    float4 gRefractParams; ///< x: 屈折が有効（1/0）, y: 歪みの強さ（画面 UV）, z: 交差部のフェード幅（m）
    float4 gWaveWindow;    ///< 波紋ハイトマップの範囲。xy: 中心のワールド XZ, z: 一辺（m）
    float4 gInkColor;      ///< 水面の墨の色（rgb）と強さ（a。PS だけが使う）
    float4 gFFTParams;     ///< FFT オーシャン。x: 高さスケール（0 で無効）, y: 1/タイルサイズ, z: 尖り, w: タイルサイズ（m）
    float4 gFFTParams2;    ///< x: 波の高さのおおよその振幅（m）, y: 1 テクセルのワールド幅（m）
    float4 gWindParams;    ///< 風向きの回転（主波・詳細波の向きをまとめて回す）。x: cos, y: sin, z: 角度（rad）
    float4 gHazeParams;    ///< 水平線の霞み。x: 霞みの距離（m。0 で無効）, y: 最大の濃さ（0〜1）, z: 霞み始める距離（m）
    float4 gGlowColor;     ///< 水の自己発光。rgb: 色, a: 強さ（0 で無効）
};

#include "OceanWaves.hlsli"

Texture2D<float4> gInteractiveWave : register(t4); // r: 高さ, g: 引き波の泡, b: 波頭の白波, a: 墨（VS では高さだけ使う）
SamplerState gSamplerClamp : register(s2);

// t8: FFT オーシャンの変位（RenderFFTOcean。x: Dx, y: 高さ, z: Dz, w: ∂Dx/∂z。高さスケール 1・尖り 1 の生の値）
Texture2D<float4> gFFTDisplacement : register(t8);
static const int kFFTTexSize = 256; ///< FFT テクスチャの一辺（RC::kFFTOceanSize と揃える）

/// @brief FFT オーシャンの変位をタイルを繰り返して読む（双線形・ラップ）
/// @param xz 変位前のワールド XZ
/// @return 変位（xyz。高さスケールと尖りを掛け済み）。無効なら 0
/// @details VS から使えるラップのサンプラが無い（s0 は PS 専用）ので、Load 4 回で補間する。
///          クランプのサンプラで frac(uv) を読むとタイルの継ぎ目に 1 テクセルの段差が出るため。
float3 SampleFFTDisplacement(float2 xz)
{
    if (gFFTParams.x <= 0.0f) {
        return float3(0, 0, 0);
    }
    float2 t = xz * gFFTParams.y * kFFTTexSize - 0.5f;
    float2 f = frac(t);
    int2 i0 = int2(floor(t)) & (kFFTTexSize - 1);
    int2 i1 = (i0 + 1) & (kFFTTexSize - 1);
    float4 d00 = gFFTDisplacement.Load(int3(i0.x, i0.y, 0));
    float4 d10 = gFFTDisplacement.Load(int3(i1.x, i0.y, 0));
    float4 d01 = gFFTDisplacement.Load(int3(i0.x, i1.y, 0));
    float4 d11 = gFFTDisplacement.Load(int3(i1.x, i1.y, 0));
    float4 d = lerp(lerp(d00, d10, f.x), lerp(d01, d11, f.x), f.y);
    float s = gFFTParams.x;
    float lambda = gFFTParams.z;
    return s * float3(lambda * d.x, d.y, lambda * d.z);
}

struct VertexShaderInput
{
    float4 position : POSITION0; ///< 頂点位置（ローカル）
    float2 texcoord : TEXCOORD0; ///< テクスチャ座標
    float3 normal   : NORMAL0;   ///< 法線（使わない。波から求め直す）
};

// =====================================================
// Gerstner 波
// =====================================================
// 3 方向の平面波を重ね合わせて海面を作り、
// さらに障害物ごとの「反射波」を鏡像法で足し込む。
/// @struct GerstnerResult
/// @brief Gerstner 波の合計結果
struct GerstnerResult
{
    float3 offset;   ///< 頂点の変位（ワールド）
    float3 tangent;  ///< X 方向の接線（変位後の面の ∂P/∂x）
    float3 binormal; ///< Z 方向の従法線（変位後の面の ∂P/∂z）
};

// 1 つの平面波の定義
//
// ※ 位相を dot(dir, x) * freq + timePhase と組み立てるとき、
//    位相が一定になる点は timePhase が減るほど dir 方向へ移動する。
//    したがって timePhase に -speed * time を入れると波は +dir へ進む。
//    以前は +speed * time だったため dir と実際の進行方向が逆で、
//    反射波が「波が来る側」ではなく反対側に出てしまっていた。
struct WaveDef
{
    float2 dir;       ///< 波が実際に進む向き（正規化済み）
    float  freq;      ///< 空間周波数
    float  timePhase; ///< 時間項（-speed * time）
    float  steepness; ///< Gerstner の鋭さ
    float  amp;       ///< 振幅
};

static const int kWaveCount    = 3; ///< 重ね合わせる平面波の数
static const int kMaxObstacles = 4; ///< CB が保持できる障害物の最大数

/// @brief index 本目の主波の定義を返す
/// @param index 主波の番号（0: 主波, 1: 副波, 2: 微細波）
/// @param time  経過時間（秒）
/// @return 平面波の定義
WaveDef GetWaveDef(int index, float time)
{
    WaveDef w;
    // 下の向きは「風向きの回転 0」のときのもの。最後に gWindParams の角度だけまとめて回す
    if (index == 0) {
        // 主波（X 方向寄り）
        w.dir       = normalize(float2(0.7, 0.5));
        w.freq      = gWaveFreq;
        w.timePhase = -gWaveSpeed * time;
        w.steepness = gWaveSteepness;
        w.amp       = gWaveHeight;
    } else if (index == 1) {
        // 副波（Z 方向寄り、位相をずらす）
        w.dir       = normalize(float2(0.3, 0.8));
        w.freq      = gWaveFreq2;
        w.timePhase = -gWaveSpeed2 * time;
        w.steepness = gWaveSteepness * 0.8;
        w.amp       = gWaveHeight2;
    } else {
        // 微細波（高周波のディテール）
        w.dir       = normalize(float2(-0.4, 0.6));
        w.freq      = gWaveFreq * 2.5;
        w.timePhase = -gWaveSpeed * 1.3 * time;
        w.steepness = gWaveSteepness * 0.3;
        w.amp       = gWaveHeight * 0.25;
    }
    // 風向きの回転（RC::WaterSurface::GetWave と同じ回し方）
    w.dir = float2(w.dir.x * gWindParams.x - w.dir.y * gWindParams.y,
                   w.dir.x * gWindParams.y + w.dir.y * gWindParams.x);
    return w;
}

/// @brief 平面波を 1 成分ぶん Gerstner として加算する
/// @details 入射波・反射波のどちらも同じ式を通すため、反射波も横方向変位と法線への寄与を持つ。
/// @param result    加算先（inout）
/// @param dir       波の進行方向（正規化済み）
/// @param freq      空間周波数
/// @param phase     この頂点での位相（rad）
/// @param steepness Gerstner の鋭さ
/// @param amp       振幅
void AccumulateGerstner(inout GerstnerResult result, float2 dir, float freq,
                        float phase, float steepness, float amp)
{
    float s = sin(phase);
    float c = cos(phase);

    result.offset.x += steepness * amp * dir.x * c;
    result.offset.z += steepness * amp * dir.y * c;
    result.offset.y += amp * s;

    // 接線 / 従法線への影響（交差項 dx*dz も入れる。斜めの波で法線が正しく傾くように）
    float wa = steepness * freq * amp * s;
    result.tangent.x  -= wa * dir.x * dir.x;
    result.tangent.y  += dir.x * freq * amp * c;
    result.tangent.z  -= wa * dir.x * dir.y;
    result.binormal.x -= wa * dir.x * dir.y;
    result.binormal.z -= wa * dir.y * dir.y;
    result.binormal.y += dir.y * freq * amp * c;
}

/// @brief 詳細波（OceanWaves.hlsli）の変位だけを求める
/// @details 法線は PS でピクセルごとに求めるので、ここでは接線に入れない。
///          頂点間隔より短い波は表現できず折り返しノイズになるため、minWavelength 未満はフェードアウトさせる。
/// @note CPU 側 WaterSurface::Evaluate() と同じ式。
/// @param xz   変位前のワールド XZ
/// @param time 経過時間（秒）
/// @return 詳細波による変位（ワールド）
float3 ComputeDetailOffset(float2 xz, float time)
{
    float3 offset = float3(0, 0, 0);
    float detail = gOceanParams.x;
    if (detail <= 0.0) {
        return offset;
    }
    float minLambda = max(gOceanParams.w, 1e-3);

    [unroll]
    for (int i = 0; i < kDetailWaveCount; ++i)
    {
        DetailWave w = GetDetailWave(i, gWaveFreq, gWaveSpeed, gWaveHeight, detail, gOceanParams.y, gWindParams.z);
        float lambda = kTwoPi / w.k;
        float fade = smoothstep(minLambda, minLambda * 1.5, lambda);
        float ph = DetailPhase(w, xz, time);
        float s = sin(ph);
        float c = cos(ph);
        offset.x += w.qa * w.dir.x * c * fade;
        offset.z += w.qa * w.dir.y * c * fade;
        offset.y += w.amp * s * fade;
    }
    return offset;
}

// =====================================================
// 障害物への反射（鏡像法）
// =====================================================
// 頂点 pos から見た障害物表面の外向き法線 n を求め、
//   ・波の進行方向を n で反射させた方向に進む波を作る
//   ・その波の位相は円周上の反射点における入射波の位相から接続する
// ことで、「入射波が跳ね返って外へ伝播する」波を作る。
// 独立した sin 波を足す旧実装と違い、周波数・位相・進行方向が入射波と連続する。
// 反射点では入射波と反射波が同位相になるので、壁際で振幅が倍になる（定在波の腹）。
/// @brief 入射波 w の、各障害物での反射波を加算する
/// @param result          加算先（inout）
/// @param w               入射波の定義
/// @param posXZ           頂点のワールド XZ
/// @param obstacleCount   障害物の数（kMaxObstacles 以下）
/// @param reflectStrength 反射波の強さ（1.0 で入射波と同じ振幅）
/// @param reflectRange    反射波の到達範囲（障害物半径に対する倍率）
void AccumulateReflection(inout GerstnerResult result, WaveDef w, float2 posXZ,
                          int obstacleCount, float reflectStrength, float reflectRange)
{
    [loop]
    for (int i = 0; i < obstacleCount; ++i)
    {
        float2 obsXZ  = gObstacles[i].xz;
        float  radius = max(gObstacles[i].w, 0.001f);

        float2 toP  = posXZ - obsXZ;
        float  dist = length(toP);
        if (dist < 1e-4f) {
            continue; // 中心では法線が定義できない
        }

        // 障害物表面の外向き法線（円柱なので中心からの方向がそのまま法線）
        float2 n = toP / dist;

        // 波がこの面に向かって進んでいるか（w.dir は実際の進行方向）
        float facing = -dot(w.dir, n);
        if (facing <= 0.0f) {
            continue; // 波が当たらない裏側には反射波を作らない
        }

        // 円周上の反射点と、反射後に波が進む向き
        float2 hitPoint = obsXZ + n * radius;
        float2 refDir   = reflect(w.dir, n);

        // 位相の接続：反射点での入射波の位相を引き継ぎ、そこから反射方向へ進ませる
        float hitPhase = dot(w.dir, hitPoint) * w.freq + w.timePhase;
        float refPhase = hitPhase + dot(refDir, posXZ - hitPoint) * w.freq;

        // 反射点から離れるほど減衰（円柱から広がるぶん振幅が落ちる）。
        // fade^2 だと岩の際 2〜3 頂点しか残らず、その範囲は岩自体に隠れて見えない。
        // smoothstep は外周で滑らかに 0 になりつつ中間域が fade^2 の約 2 倍残る。
        float travel = distance(posXZ, hitPoint);
        float fade   = saturate(1.0f - travel / (radius * reflectRange));
        fade = fade * fade * (3.0f - 2.0f * fade);

        // 斜め入射の弱まりは残しつつ、真正面付近だけに寄らないよう角度の効きを緩める
        // （sqrt なので接線方向では 0 のまま＝つなぎ目は連続）
        float angleTerm = sqrt(saturate(facing));

        float atten = fade * angleTerm * reflectStrength;

        AccumulateGerstner(result, refDir, w.freq, refPhase, w.steepness, w.amp * atten);
    }
}

/// @brief 主波 3 本・反射波・詳細波・FFT オーシャンをすべて合わせた変位と接線・従法線を求める
/// @details 障害物の内側では変位を 0 に寄せ、メッシュが岩を突き抜けないようにする。
/// @param pos  変位前のワールド位置
/// @param time 経過時間（秒）
/// @return 変位と接線・従法線（接線・従法線には詳細波・FFT を含めない）
GerstnerResult ComputeGerstnerWave(float3 pos, float time)
{
    GerstnerResult result;
    result.offset   = float3(0, 0, 0);
    result.tangent  = float3(1, 0, 0);
    result.binormal = float3(0, 0, 1);

    int   obstacleCount   = min((int)gObstacleCount.x, kMaxObstacles);
    float reflectStrength = (gObstacleCount.y > 0.0f) ? gObstacleCount.y : 1.0f;
    float reflectRange    = (gObstacleCount.z > 0.0f) ? gObstacleCount.z : 3.0f;

    [unroll]
    for (int k = 0; k < kWaveCount; ++k)
    {
        WaveDef w = GetWaveDef(k, time);

        // 入射波（減衰させない。反射波と干渉させることで跳ね返りに見せる）
        float phase = dot(w.dir, pos.xz) * w.freq + w.timePhase;
        AccumulateGerstner(result, w.dir, w.freq, phase, w.steepness, w.amp);

        // 反射波
        AccumulateReflection(result, w, pos.xz, obstacleCount, reflectStrength, reflectRange);
    }

    // 詳細波（変位のみ。法線は PS）
    result.offset += ComputeDetailOffset(pos.xz, time);

    // FFT オーシャン（変位のみ。法線と白波のヤコビアンは PS がテクスチャから読む）
    result.offset += SampleFFTDisplacement(pos.xz);

    // 障害物の内側では水面を平らに寄せ、メッシュが岩を突き抜けないようにする
    float insideMask = 1.0f;
    [loop]
    for (int j = 0; j < obstacleCount; ++j)
    {
        float r = max(gObstacles[j].w, 0.001f);
        float d = distance(pos.xz, gObstacles[j].xz);
        insideMask = min(insideMask, smoothstep(r * 0.6f, r, d));
    }
    result.offset   *= insideMask;
    result.tangent   = lerp(float3(1, 0, 0), result.tangent, insideMask);
    result.binormal  = lerp(float3(0, 0, 1), result.binormal, insideMask);

    return result;
}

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
