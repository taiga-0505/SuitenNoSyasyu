#pragma once
#include <d3d12.h>

namespace Chaso {
// =============================================================================
// 水面の高さマップ（GPU で計算して CPU へ読み戻す）
// =============================================================================
// 水面の形（主波・反射波・詳細波・FFT オーシャン）は GPU（WaterWaves.hlsli）にしか持たない。
// 浮力など CPU 側で水面の高さが要る処理のために、水面メッシュ全体を覆う高さマップを
// Compute Shader（WaterSurface.CS.hlsl）で毎フレーム作り、READBACK バッファ経由で CPU へ写す。
//
//   ・CPU から読むのは RenderCommon.h の SampleWaterWaveHeight / SampleWaterWaveNormal
//   ・GPU の完了を待たないので、CPU が読む値は数フレーム（CommandContext::kMaxFrames 前後）前のもの
//   ・インタラクティブ波紋は含めない（Chaso::SampleInteractiveWaterHeight で別に足す）
//
// ここに並ぶ関数はエンジン内部用（RenderWater.cpp / RenderCommon.cpp から呼ぶ）。

/// @brief 高さマップの一辺（テクセル）
inline constexpr int kWaterSurfaceMapSize = 512;

/// @brief 高さマップのテクスチャと読み戻しバッファを作る（RenderContext の初期化後に呼ぶ）
void InitWaterSurface();

/// @brief 高さマップのリソースを破棄する（GPU の完了待ちの後に呼ぶ前提）
void TermWaterSurface();

/// @brief このフレームの高さマップ計算を始める（水面を描くときに呼ぶ）
/// @param minX  高さマップが覆う範囲の最小のワールド X
/// @param minZ  高さマップが覆う範囲の最小のワールド Z
/// @param sizeX 範囲の幅（m）
/// @param sizeZ 範囲の奥行き（m）
/// @return このフレームにまだ計算を積んでいなければ true（呼んだ側が RecordWaterSurface を積む）
/// @details 読み戻しが終わったデータを CPU 配列へ写すのもここで行う。1 フレームに 2 回目以降は false。
bool BeginWaterSurfaceUpdate(float minX, float minZ, float sizeX, float sizeZ);

/// @brief 高さマップの計算と読み戻しのコピーをコマンドリストへ記録する
/// @param cl          コマンドリスト
/// @param waterParams 水面パラメータ（b6）の GPU アドレス。Water.VS と同じ値を送ったもの
/// @note BeginWaterSurfaceUpdate が true を返したフレームに、3D コマンドの実行中に 1 回だけ呼ぶ。
void RecordWaterSurface(ID3D12GraphicsCommandList *cl, D3D12_GPU_VIRTUAL_ADDRESS waterParams);

} // namespace Chaso
