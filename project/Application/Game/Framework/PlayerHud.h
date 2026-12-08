#pragma once

/// @brief 自機の HUD（左下の武器表示・墨隠れのゲージ・HP ゲージ・墨ゲージ）の置き場所
/// @details 描くのは RailShooterController。チュートリアル（TutorialScript）も同じ場所を
///          指し示すので、位置の決め方をここ 1 か所にまとめている。
///          座標は画面のピクセル（左上 0,0）。左下に寄せて置くので、画面の高さだけで決まる。
namespace PlayerHud {

/// @brief 画面上の矩形（ピクセル）
struct Rect {
  float x0 = 0.0f; ///< 左
  float y0 = 0.0f; ///< 上
  float x1 = 0.0f; ///< 右
  float y1 = 0.0f; ///< 下

  /// @brief 中心の X
  float CenterX() const { return (x0 + x1) * 0.5f; }
  /// @brief 中心の Y
  float CenterY() const { return (y0 + y1) * 0.5f; }
};

inline constexpr float kLeft = 20.0f;         ///< 左端からの余白
inline constexpr float kWeaponSize = 20.0f;   ///< 武器のマスの大きさ
inline constexpr float kWeaponStep = 25.0f;   ///< 武器のマスの間隔（左端どうし）
inline constexpr float kWeaponFromBottom = 80.0f; ///< 武器のマスの上端（画面の下端から）
inline constexpr float kBarW = 300.0f;        ///< HP ゲージの幅
inline constexpr float kBarH = 16.0f;         ///< HP ゲージ・墨ゲージの高さ
inline constexpr float kBarFromBottom = 50.0f; ///< HP ゲージの上端（画面の下端から）
inline constexpr float kInkGaugeGap = 16.0f;  ///< HP ゲージと墨ゲージの間
inline constexpr float kInkGaugeW = 180.0f;   ///< 墨ゲージの幅
inline constexpr float kCloakGaugeW = 90.0f;  ///< 墨隠れのゲージの幅
inline constexpr float kCloakGaugeH = 8.0f;   ///< 墨隠れのゲージの高さ

/// @brief i 番目の武器のマス
/// @param i 武器の番号（0 始まり）
/// @param screenH 画面の高さ（ピクセル）
inline Rect WeaponSlot(int i, float screenH) {
  const float x = kLeft + kWeaponStep * static_cast<float>(i);
  const float y = screenH - kWeaponFromBottom;
  return {x, y, x + kWeaponSize, y + kWeaponSize};
}

/// @brief 武器のマス全体（count 個ぶん）
inline Rect WeaponSlots(int count, float screenH) {
  const Rect first = WeaponSlot(0, screenH);
  const Rect last = WeaponSlot(count > 0 ? count - 1 : 0, screenH);
  return {first.x0, first.y0, last.x1, last.y1};
}

/// @brief 墨隠れのゲージ（武器のマスの右）
/// @param weaponCount 武器の数
/// @param screenH 画面の高さ（ピクセル）
inline Rect CloakGauge(int weaponCount, float screenH) {
  const float x = kLeft + kWeaponStep * static_cast<float>(weaponCount) + 10.0f;
  const float y = screenH - kWeaponFromBottom + 6.0f;
  return {x, y, x + kCloakGaugeW, y + kCloakGaugeH};
}

/// @brief HP ゲージ（武器のマスの下）
inline Rect HpBar(float screenH) {
  const float y = screenH - kBarFromBottom;
  return {kLeft, y, kLeft + kBarW, y + kBarH};
}

/// @brief 墨ゲージ（HP ゲージの右）
inline Rect InkGauge(float screenH) {
  const Rect hp = HpBar(screenH);
  const float x = hp.x1 + kInkGaugeGap;
  return {x, hp.y0, x + kInkGaugeW, hp.y1};
}

} // namespace PlayerHud
