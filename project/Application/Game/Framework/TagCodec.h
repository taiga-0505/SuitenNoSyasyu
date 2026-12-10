#pragma once
#include <cmath>

/// @namespace TagCodec
/// @brief エンティティのタグ（int しか持てない）に小数を固定小数で詰める / 取り出す
/// @details 方向・角度・長さは 1/1000 刻み（mrad / mm / 千分率）、速さ・秒は 1/10 刻みで持たせる。
///          書く側と読む側で倍率がずれると値が化けるので、倍率はここにしか書かない。
namespace TagCodec {

constexpr float kMilli = 1000.0f; ///< 1/1000 刻み（方向ベクトルの成分、mrad、mm）
constexpr float kDeci = 10.0f;    ///< 1/10 刻み（弾の速さ、寿命の秒）

/// @brief 小数を 1/1000 刻みの int にする（0 に向けて切り捨て）
/// @param v 値
/// @return v × 1000 の整数部
inline int ToMilli(float v) { return static_cast<int>(v * kMilli); }
/// @brief 小数を 1/1000 刻みの int にする（四捨五入）
/// @param v 値
/// @return v × 1000 を丸めた値
inline int ToMilliRounded(float v) { return static_cast<int>(std::lround(v * kMilli)); }
/// @brief 1/1000 刻みの int を小数に戻す
/// @param v タグの値
/// @return v ÷ 1000
inline float FromMilli(int v) { return static_cast<float>(v) / kMilli; }

/// @brief 小数を 1/10 刻みの int にする（0 に向けて切り捨て）
/// @param v 値
/// @return v × 10 の整数部
inline int ToDeci(float v) { return static_cast<int>(v * kDeci); }
/// @brief 1/10 刻みの int を小数に戻す
/// @param v タグの値
/// @return v ÷ 10
inline float FromDeci(int v) { return static_cast<float>(v) / kDeci; }

} // namespace TagCodec
