// =============================================================================
// WaterParams.hlsli - 水面パラメータの定数バッファ（b6）
//
// Water.VS / Water.PS / WaterSurface.CS で共有する。並びは RenderWater.cpp の WaterParamsCB と完全に一致させること。
// =============================================================================

#ifndef WATER_PARAMS_HLSLI
#define WATER_PARAMS_HLSLI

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

#endif // WATER_PARAMS_HLSLI
