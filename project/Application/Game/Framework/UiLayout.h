#pragma once
#include "Engine/Render/RenderContext.h"
#include "Common/SceneContext.h"
#include "Framework/App.h"
#include "Common/Math/MathTypes.h"

#include <algorithm>

/// @namespace UiLayout
/// @brief 1280x720 基準で組んだ UI を実画面へ合わせる計算（各画面スクリプトで共通）
namespace UiLayout {

constexpr float kDesignW = 1280.0f; ///< UI を組むときの基準の幅
constexpr float kDesignH = 720.0f;  ///< UI を組むときの基準の高さ

/// @brief 実画面の大きさを取得する
/// @param screenW 幅の出力先。取得できなかったときは呼ぶ前の値のまま
/// @param screenH 高さの出力先。取得できなかったときは呼ぶ前の値のまま
/// @return 取得できたら true
inline bool GetScreenSize(float &screenW, float &screenH) {
  auto &rc = Chaso::GetRenderContext();
  if (!rc.Ctx() || !rc.Ctx()->app || rc.Ctx()->app->width <= 0 || rc.Ctx()->app->height <= 0) {
    return false;
  }
  screenW = static_cast<float>(rc.Ctx()->app->width);
  screenH = static_cast<float>(rc.Ctx()->app->height);
  return true;
}

/// @struct Layout
/// @brief 基準座標を実画面座標へ変換するための倍率とオフセット
struct Layout {
  float s = 1.0f;  ///< 基準 → 実ピクセルの倍率
  float ox = 0.0f; ///< 左右の余白（レターボックス）
  float oy = 0.0f; ///< 上下の余白
  float fs = 1.0f; ///< DrawString に渡す補正スケール（s ÷ フォントを読み込んだときの倍率）

  /// @brief 縦横の小さいほうの倍率で基準サイズを拡大し、余りを均等に空けたレイアウトを作る
  /// @param screenW   実画面の幅
  /// @param screenH   実画面の高さ
  /// @param fontScale フォントを読み込んだときの倍率（0 以下なら補正しない）
  /// @return レイアウト
  static Layout Fit(float screenW, float screenH, float fontScale) {
    Layout l;
    l.s = (std::min)(screenW / kDesignW, screenH / kDesignH);
    if (l.s <= 0.0f) {
      l.s = 1.0f;
    }
    l.ox = (screenW - kDesignW * l.s) * 0.5f;
    l.oy = (screenH - kDesignH * l.s) * 0.5f;
    l.fs = (fontScale > 0.0f) ? (l.s / fontScale) : 1.0f;
    return l;
  }

  /// @brief 実画面の大きさを取得してレイアウトを作る
  /// @param fontScale フォントを読み込んだときの倍率
  /// @param screenW   実画面の幅の出力先（取れなければ基準の幅）
  /// @param screenH   実画面の高さの出力先（取れなければ基準の高さ）
  /// @return レイアウト
  static Layout FitScreen(float fontScale, float &screenW, float &screenH) {
    screenW = kDesignW;
    screenH = kDesignH;
    GetScreenSize(screenW, screenH);
    return Fit(screenW, screenH, fontScale);
  }

  /// @brief 基準座標の X を実画面座標へ変換する
  /// @param x 基準座標の X
  /// @return 実画面の X
  float X(float x) const { return ox + x * s; }
  /// @brief 基準座標の Y を実画面座標へ変換する
  /// @param y 基準座標の Y
  /// @return 実画面の Y
  float Y(float y) const { return oy + y * s; }
  /// @brief 基準の長さを実画面の長さへ変換する
  /// @param v 基準の長さ
  /// @return 実画面の長さ
  float S(float v) const { return v * s; }
};

/// @brief 色の不透明度に係数を掛けた色を作る
/// @param c 元の色
/// @param a 不透明度に掛ける係数
/// @return 不透明度を変えた色
inline Chaso::Vector4 WithAlpha(const Chaso::Vector4 &c, float a) { return {c.x, c.y, c.z, c.w * a}; }

} // namespace UiLayout
