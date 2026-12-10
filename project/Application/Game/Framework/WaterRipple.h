#pragma once
#include "RenderCommon.h"
#include "Common/Math/MathTypes.h"

#include <algorithm>

/// @namespace WaterRipple
/// @brief 水面シミュレーションへの波源追加と、着水しぶき（EnemyAI / PlayerController / MoveCollider で共通）
namespace WaterRipple {

constexpr float kPlaneSize = 100.0f; ///< 波シミュレーションが覆う水面の一辺（ワールド m）

/// @struct SplashTuning
/// @brief 着水しぶきの調整値
struct SplashTuning {
  static constexpr float kSpeedFactor = 0.1f;      ///< 衝撃係数 = 落下速度 × これ × 重さ × kWeightFactor
  static constexpr float kWeightFactor = 0.2f;     ///< 同上の重さ側の係数
  static constexpr float kImpactMin = 0.1f;        ///< 衝撃係数の下限
  static constexpr float kImpactMax = 5.0f;        ///< 衝撃係数の上限
  static constexpr float kRadiusBase = 0.05f;      ///< 波紋の半径（UV）の基本値
  static constexpr float kRadiusPerImpact = 0.02f; ///< 衝撃係数 1 あたりの半径の増分
  static constexpr float kStrengthBase = 0.5f;     ///< 波紋の強さの基本値
  static constexpr float kStrengthPerImpact = 0.5f; ///< 衝撃係数 1 あたりの強さの増分
  static constexpr float kCountBase = 8.0f;        ///< しぶき粒の基本数
  static constexpr float kCountPerImpact = 8.0f;   ///< 衝撃係数 1 あたりの粒の増分
  static constexpr int kCountMax = 30;             ///< しぶき粒の上限
  static constexpr float kScaleBase = 0.15f;       ///< 粒の大きさの基本値
  static constexpr float kScaleStep = 0.05f;       ///< 粒ごとに 4 段階で変える大きさの刻み
  static constexpr float kScalePerImpact = 0.3f;   ///< 衝撃係数 1 あたりの大きさの倍率の増分
  static constexpr float kAlpha = 0.85f;           ///< 粒の不透明度
};

/// @brief ワールド座標を波シミュレーションの UV（0〜1）へ変換する
/// @param pos ワールド座標（y は使わない）
/// @return 水面 UV
inline Chaso::Vector2 WorldToUv(const Chaso::Vector3 &pos) {
  return Chaso::Vector2(pos.x / kPlaneSize + 0.5f, pos.z / kPlaneSize + 0.5f);
}

/// @brief 水面に波源を 1 つ足す
/// @param pos      ワールド座標
/// @param radius   半径（UV）
/// @param strength 強さ（負ならへこませる）
inline void AddSource(const Chaso::Vector3 &pos, float radius, float strength) {
  Chaso::WaveSource source;
  source.uv = WorldToUv(pos);
  source.radius = radius;
  source.strength = strength;
  Chaso::AddWaveSource(source);
}

/// @brief 移動の航跡を立てる（前の位置をへこませ、今の位置を押し上げる）
/// @param prevPos  1 フレーム前の位置
/// @param curPos   今の位置
/// @param strength 強さ（速さ × 係数）
/// @param radius   半径（UV）
/// @param withPrev 前の位置のへこみも足すか（初回フレームは前の位置が無効なので false）
inline void AddWake(const Chaso::Vector3 &prevPos, const Chaso::Vector3 &curPos, float strength, float radius,
                    bool withPrev = true) {
  if (withPrev) {
    AddSource(prevPos, radius, -strength);
  }
  AddSource(curPos, radius, strength);
}

/// @brief 着水地点に波紋と水しぶきを出す
/// @param pos         着水位置
/// @param impactSpeed 着水時の落下速度の大きさ
/// @param weight      重さ（大きいほど波紋・しぶきが強くなる）
inline void SpawnLandingSplash(const Chaso::Vector3 &pos, float impactSpeed, float weight) {
  using T = SplashTuning;
  const float impactFactor =
      std::clamp((impactSpeed * T::kSpeedFactor) * (weight * T::kWeightFactor), T::kImpactMin, T::kImpactMax);

  // 水面の波紋
  AddSource(pos, T::kRadiusBase + impactFactor * T::kRadiusPerImpact,
            T::kStrengthBase + impactFactor * T::kStrengthPerImpact);

  // 水しぶきは Entity を作らず、エンジンのエフェクト粒として出す
  const int splashCount =
      (std::min)(static_cast<int>(T::kCountBase + impactFactor * T::kCountPerImpact), T::kCountMax);
  for (int i = 0; i < splashCount; ++i) {
    Chaso::EffectParticleSpawn splash;
    splash.kind = Chaso::EffectParticleKind::Splash;
    splash.position = pos;
    splash.scale = (T::kScaleBase + static_cast<float>(i % 4) * T::kScaleStep) * (1.0f + impactFactor * T::kScalePerImpact);
    // 粒ごとに青〜水色の範囲で少しずつ色を変える
    const float r = 0.3f + static_cast<float>(i % 3) * 0.15f;
    const float g = 0.6f + static_cast<float>(i % 2) * 0.2f;
    splash.color = {r, g, 1.0f, T::kAlpha};
    splash.impactFactor = impactFactor;
    Chaso::SpawnEffectParticle(splash);
  }
}

} // namespace WaterRipple
