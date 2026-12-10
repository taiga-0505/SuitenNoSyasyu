#pragma once

#include "IComponent.h"
#include "Math/MathTypes.h"
#include "Render/Systems/RenderFFTOcean.h"
#include <string>
#include <nlohmann/json.hpp>

namespace Chaso {
/// @class WaterComponent
/// @brief 水面（海・湖）を描画するコンポーネント
/// @details 波のシミュレーション・水の色・描画のパラメータを持つ。
///          実際のメッシュは実行時に生成する細かく分割した平面。
class WaterComponent : public IComponent {
public:
  int meshHandle = -1;     ///< 内部で生成したメッシュのハンドル（細分割した平面）
  int normalMapHandle = -1; ///< 法線マップのテクスチャハンドル
  bool visible = true;     ///< 表示するか

  /// @brief 風向きの回転 0 のときの向き（rad）。atan2(0.5, 0.7) = 主波 0 の向き
  /// @details OceanWaves.hlsli の kWindAngle と同じ値。windDirection（度）をシェーダーへ渡す回転角に直すのに使う
  static constexpr float kDefaultWindAngle = 0.620249486f;

  // --- 波のパラメータ ---
  float waveHeight  = 0.3f;  ///< 第 1 波の振幅
  float waveSpeed   = 1.5f;  ///< 第 1 波の速さ
  float waveFreq    = 0.8f;  ///< 第 1 波の周波数
  float waveHeight2 = 0.15f; ///< 第 2 波の振幅
  float waveSpeed2  = 1.0f;  ///< 第 2 波の速さ
  float waveFreq2   = 1.2f;  ///< 第 2 波の周波数
  float waveSteepness = 0.4f; ///< Gerstner 波の尖り（0〜1）
  /// @brief 風向き（度。+X から +Z へ回る向き）。主波・詳細波・FFT の波の向きをまとめて決める
  /// @details 既定値は従来の固定の向き（主波 0 の向き = atan2(0.5, 0.7) ≒ 35.5 度）。この値なら見た目は以前と同じ
  float windDirection = kDefaultWindAngle * 57.29577951f;

  /// @brief 主波・詳細波を従来の向きから回す角度
  /// @return windDirection と従来の風向き（kDefaultWindAngle）の差（rad）
  float WindRotation() const { return windDirection * 0.01745329252f - kDefaultWindAngle; }

  // --- 水の色 ---
  Chaso::Vector4 shallowColor = {0.1f, 0.5f, 0.6f, 0.85f}; ///< 浅瀬の色（RGBA）
  Chaso::Vector4 deepColor    = {0.02f, 0.1f, 0.25f, 0.95f}; ///< 深みの色（RGBA）

  // --- マテリアルのパラメータ ---
  float fresnelPower = 3.0f;      ///< フレネルの指数
  float specularPower = 128.0f;   ///< 鏡面ハイライトの鋭さ
  float normalScrollSpeed = 0.03f; ///< 法線マップのスクロール速度
  float normalStrength = 0.6f;    ///< 法線マップの強さ

  float environmentCoeff = 0.5f;  ///< 環境マップの映り込み係数
  float crestTint = 0.0f;         ///< 波の高さによる色付けの強さ（0 で無効。真上視点で山と谷を色で見せる）

  // --- 海のリアルさ（OceanWaves.hlsli / Water.PS.hlsl）---
  float detailStrength   = 1.0f;   ///< 詳細波（風向きのまわりの短い波 8 本）の強さ。0 で従来の 3 波だけ
  float choppiness       = 0.6f;   ///< 詳細波の尖り（0〜1。山が鋭く、谷が平らになる）
  float whitecapStrength = 0.8f;   ///< 波頭の白波の濃さ（0 で無効）
  float whitecapCoverage = 0.5f;   ///< 白波の量（0〜1。大きいほど広く出る）
  Chaso::Vector4 sssColor   = {0.10f, 0.62f, 0.52f, 0.9f}; ///< 波頭を透ける光の色 (rgb) と強さ (a)。a=0 で無効
  float clarity          = 3.0f;   ///< 透明度 m。奥の物体がこの距離より近いと浅瀬色に寄せて透かす（0 で無効）
  float detailFadeDistance = 150.0f; ///< この距離に向けて細かい法線を弱め、太陽の照り返しを広げる（0 で無効）
  float normalTileSize   = 0.0f;   ///< 法線マップ 1 枚のワールドサイズ m（0 で従来どおり平面の UV に貼る）

  // --- 水平線の霞み ---
  float hazeDistance      = 0.0f; ///< 霞みの距離 m（霞み始めてからこの距離で約 63% 霞む。0 で無効）
  float hazeMax           = 1.0f; ///< 霞みの最大の濃さ（0〜1）
  float hazeStartDistance = 0.0f; ///< 霞み始める距離 m

  // --- 水の自己発光 ---
  /// @brief 水そのものが光る色 (rgb) と強さ (a。0 で無効)
  /// @details 光源に照らされなくても足される発光。洞窟の入口から水中へ差し込んだ光で
  ///          水が下から光って見える「青の洞窟」のような見た目に使う。正面ほど強く、掠める角度（映り込み）では弱い
  Chaso::Vector4 glowColor = {0.05f, 0.45f, 0.85f, 0.0f};

  // --- 屈折（スクリーンテクスチャ）---
  bool  refraction         = true;  ///< 水を描く前の画面を法線で歪めて透かす（false で従来の αブレンド）
  float refractionStrength = 0.04f; ///< 歪みの強さ（画面 UV）
  float edgeFade           = 0.5f;  ///< 物体との交差部をぼかす幅 m

  // --- FFT オーシャン（RenderFFTOcean。主波・詳細波に足す）---
  // ※ 浮力などの CPU 側にも入る（Chaso::SampleWaterWaveHeight は GPU で計算した水面を読む）
  // ※ 風向きは主波・詳細波と共通の windDirection を使う
  // ※ 常設: 既定で有効。シーン JSON に fftEnabled が無い水面もすべて FFT を足す。
  //   切りたい水面だけ fftEnabled = false（または fftHeightScale = 0）を保存する
  bool  fftEnabled     = true;  ///< FFT オーシャンを足すか（既定で有効）
  float fftTileSize    = 128.0f; ///< タイル 1 枚のワールドサイズ m（これより長い波は表せない）
  float fftWindSpeed   = 8.0f;  ///< 風速 m/s（有義波高はおよそ 0.18 × 風速² / 9.8）
  float fftHeightScale = 1.0f;  ///< 高さの倍率
  float fftChoppiness  = 1.0f;  ///< 尖り（水平変位の倍率）
  float fftSmallWaveCutoff = 0.05f; ///< これより短い波を弱める長さ m
  uint32_t fftSeed     = 1;     ///< 乱数の種

  /// @brief FFT オーシャンの設定を組み立てる
  /// @return RenderFFTOcean に渡す設定
  Chaso::FFTOceanSettings ToFFTSettings() const {
    Chaso::FFTOceanSettings s;
    s.enabled = fftEnabled && visible;
    s.tileSize = fftTileSize;
    s.windSpeed = fftWindSpeed;
    s.windDirectionDeg = windDirection; // 主波・詳細波と同じ風向き
    s.smallWaveCutoff = fftSmallWaveCutoff;
    s.seed = fftSeed;
    s.heightScale = fftHeightScale;
    s.choppiness = fftChoppiness;
    return s;
  }

  /// @brief 頂点で表現できる最短波長（頂点 4 つぶん）。これより短い詳細波は変位させず、法線だけで描く
  /// @return 平面の長辺を segments で割った間隔の 4 倍（ワールド単位）
  float MinDisplacedWavelength() const {
    const float size = (planeWidth > planeHeight) ? planeWidth : planeHeight;
    const float segs = (segments > 0) ? static_cast<float>(segments) : 1.0f;
    return 4.0f * size / segs;
  }

  // --- メッシュ生成 ---
  float planeWidth  = 100.0f;  ///< 水面の幅
  float planeHeight = 100.0f;  ///< 水面の奥行き
  uint32_t segments = 128;     ///< 平面の分割数（1 軸あたり）

  std::string normalMapPath;  ///< シリアライズ用の法線マップのパス

  /// @brief 有効なメッシュが設定されているかを返す
  /// @return meshHandle が 0 以上なら true
  bool HasMesh() const { return meshHandle >= 0; }

  /// @brief コンポーネントの型名を返す
  /// @return "WaterComponent"
  const char* TypeName() const override { return "WaterComponent"; }

  /// @brief 波・色・マテリアル・メッシュ生成のパラメータを JSON に書き出す
  /// @return ハンドル以外の設定値をすべて格納した JSON
  nlohmann::json Serialize() const override {
    return {
      {"visible", visible},
      {"waveHeight", waveHeight},
      {"waveSpeed", waveSpeed},
      {"waveFreq", waveFreq},
      {"waveHeight2", waveHeight2},
      {"waveSpeed2", waveSpeed2},
      {"waveFreq2", waveFreq2},
      {"waveSteepness", waveSteepness},
      {"windDirection", windDirection},
      {"shallowColor", {shallowColor.x, shallowColor.y, shallowColor.z, shallowColor.w}},
      {"deepColor", {deepColor.x, deepColor.y, deepColor.z, deepColor.w}},
      {"fresnelPower", fresnelPower},
      {"specularPower", specularPower},
      {"normalScrollSpeed", normalScrollSpeed},
      {"normalStrength", normalStrength},
      {"environmentCoeff", environmentCoeff},
      {"crestTint", crestTint},
      {"detailStrength", detailStrength},
      {"choppiness", choppiness},
      {"whitecapStrength", whitecapStrength},
      {"whitecapCoverage", whitecapCoverage},
      {"sssColor", {sssColor.x, sssColor.y, sssColor.z, sssColor.w}},
      {"clarity", clarity},
      {"detailFadeDistance", detailFadeDistance},
      {"normalTileSize", normalTileSize},
      {"refraction", refraction},
      {"refractionStrength", refractionStrength},
      {"edgeFade", edgeFade},
      {"hazeDistance", hazeDistance},
      {"hazeMax", hazeMax},
      {"hazeStartDistance", hazeStartDistance},
      {"glowColor", {glowColor.x, glowColor.y, glowColor.z, glowColor.w}},
      {"fftEnabled", fftEnabled},
      {"fftTileSize", fftTileSize},
      {"fftWindSpeed", fftWindSpeed},
      {"fftHeightScale", fftHeightScale},
      {"fftChoppiness", fftChoppiness},
      {"fftSmallWaveCutoff", fftSmallWaveCutoff},
      {"fftSeed", fftSeed},
      {"planeWidth", planeWidth},
      {"planeHeight", planeHeight},
      {"segments", segments},
      {"normalMapPath", normalMapPath}
    };
  }

  /// @brief JSON から波・色・マテリアル・メッシュ生成のパラメータを読み込む
  /// @param j 読み込み元の JSON（含まれていないキーは現在の値のまま）
  void Deserialize(const nlohmann::json& j) override {
    if (j.contains("visible")) visible = j["visible"].get<bool>();
    if (j.contains("waveHeight")) waveHeight = j["waveHeight"].get<float>();
    if (j.contains("waveSpeed")) waveSpeed = j["waveSpeed"].get<float>();
    if (j.contains("waveFreq")) waveFreq = j["waveFreq"].get<float>();
    if (j.contains("waveHeight2")) waveHeight2 = j["waveHeight2"].get<float>();
    if (j.contains("waveSpeed2")) waveSpeed2 = j["waveSpeed2"].get<float>();
    if (j.contains("waveFreq2")) waveFreq2 = j["waveFreq2"].get<float>();
    if (j.contains("waveSteepness")) waveSteepness = j["waveSteepness"].get<float>();
    if (j.contains("windDirection")) windDirection = j["windDirection"].get<float>();
    if (j.contains("shallowColor")) {
      auto& c = j["shallowColor"];
      shallowColor = {c[0].get<float>(), c[1].get<float>(), c[2].get<float>(), c[3].get<float>()};
    }
    if (j.contains("deepColor")) {
      auto& c = j["deepColor"];
      deepColor = {c[0].get<float>(), c[1].get<float>(), c[2].get<float>(), c[3].get<float>()};
    }
    if (j.contains("fresnelPower")) fresnelPower = j["fresnelPower"].get<float>();
    if (j.contains("specularPower")) specularPower = j["specularPower"].get<float>();
    if (j.contains("normalScrollSpeed")) normalScrollSpeed = j["normalScrollSpeed"].get<float>();
    if (j.contains("normalStrength")) normalStrength = j["normalStrength"].get<float>();
    if (j.contains("environmentCoeff")) environmentCoeff = j["environmentCoeff"].get<float>();
    if (j.contains("crestTint")) crestTint = j["crestTint"].get<float>();
    if (j.contains("detailStrength")) detailStrength = j["detailStrength"].get<float>();
    if (j.contains("choppiness")) choppiness = j["choppiness"].get<float>();
    if (j.contains("whitecapStrength")) whitecapStrength = j["whitecapStrength"].get<float>();
    if (j.contains("whitecapCoverage")) whitecapCoverage = j["whitecapCoverage"].get<float>();
    if (j.contains("sssColor")) {
      auto& c = j["sssColor"];
      sssColor = {c[0].get<float>(), c[1].get<float>(), c[2].get<float>(), c[3].get<float>()};
    }
    if (j.contains("clarity")) clarity = j["clarity"].get<float>();
    if (j.contains("detailFadeDistance")) detailFadeDistance = j["detailFadeDistance"].get<float>();
    if (j.contains("normalTileSize")) normalTileSize = j["normalTileSize"].get<float>();
    if (j.contains("refraction")) refraction = j["refraction"].get<bool>();
    if (j.contains("refractionStrength")) refractionStrength = j["refractionStrength"].get<float>();
    if (j.contains("edgeFade")) edgeFade = j["edgeFade"].get<float>();
    if (j.contains("hazeDistance")) hazeDistance = j["hazeDistance"].get<float>();
    if (j.contains("hazeMax")) hazeMax = j["hazeMax"].get<float>();
    if (j.contains("hazeStartDistance")) hazeStartDistance = j["hazeStartDistance"].get<float>();
    if (j.contains("glowColor") && j["glowColor"].size() >= 4) {
      auto& c = j["glowColor"];
      glowColor = {c[0].get<float>(), c[1].get<float>(), c[2].get<float>(), c[3].get<float>()};
    }
    if (j.contains("fftEnabled")) fftEnabled = j["fftEnabled"].get<bool>();
    if (j.contains("fftTileSize")) fftTileSize = j["fftTileSize"].get<float>();
    if (j.contains("fftWindSpeed")) fftWindSpeed = j["fftWindSpeed"].get<float>();
    if (j.contains("fftHeightScale")) fftHeightScale = j["fftHeightScale"].get<float>();
    if (j.contains("fftChoppiness")) fftChoppiness = j["fftChoppiness"].get<float>();
    if (j.contains("fftSmallWaveCutoff")) fftSmallWaveCutoff = j["fftSmallWaveCutoff"].get<float>();
    if (j.contains("fftSeed")) fftSeed = j["fftSeed"].get<uint32_t>();
    if (j.contains("planeWidth")) planeWidth = j["planeWidth"].get<float>();
    if (j.contains("planeHeight")) planeHeight = j["planeHeight"].get<float>();
    if (j.contains("segments")) segments = j["segments"].get<uint32_t>();
    if (j.contains("normalMapPath")) normalMapPath = j["normalMapPath"].get<std::string>();
  }
};

} // namespace Chaso
