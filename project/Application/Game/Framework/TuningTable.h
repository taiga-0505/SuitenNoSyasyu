#pragma once
#include "Common/EngineConfig.h"

#include <nlohmann/json.hpp>

#include <span>

#if RC_ENABLE_IMGUI
#include "imgui/imgui.h"
#endif

/// @namespace TuningTable
/// @brief スクリプトの調整値を「名前・変数・ドラッグ幅・範囲」の表で持ち、
///        シーン JSON への保存 / 読み込みと Inspector（ImGui）での調整を表 1 つから行う
/// @details 調整値を 1 か所（表）に書けば、
///          - Serialize でシーン JSON に書き出し（エディタのシーン保存でファイルへ書き戻る）
///          - Deserialize で読み込み
///          - OnImGui でスライダーを出す
///          の 3 つがそろう。値を足すときに 3 か所を直す必要がない。
namespace TuningTable {

/// @struct Field
/// @brief 調整値 1 つ
struct Field {
  const char *key;    ///< JSON のキー兼 Inspector の表示名
  float *value;       ///< 調整する変数
  float speed;        ///< ドラッグ 1 ピクセルあたりの変化量
  float min;          ///< 下限
  float max;          ///< 上限
  const char *help;   ///< 説明（Inspector でマウスを乗せると出る。nullptr 可）
};

/// @brief 表の値を JSON へ書き出す
/// @param j      書き出し先
/// @param fields 調整値の表
inline void Save(nlohmann::json &j, std::span<const Field> fields) {
  for (const Field &f : fields) {
    j[f.key] = *f.value;
  }
}

/// @brief JSON から表の値を読み込む（キーが無い値は今の値のまま）
/// @param j      読み込み元
/// @param fields 調整値の表
inline void Load(const nlohmann::json &j, std::span<const Field> fields) {
  for (const Field &f : fields) {
    if (j.contains(f.key) && j[f.key].is_number()) {
      *f.value = j[f.key].get<float>();
    }
  }
}

/// @brief 表の値を Inspector に並べる
/// @param fields 調整値の表
/// @param title  折りたたみ見出し（nullptr なら見出しなしで並べる）
inline void Draw(std::span<const Field> fields, const char *title = "Tuning") {
#if RC_ENABLE_IMGUI
  if (title && !ImGui::CollapsingHeader(title, ImGuiTreeNodeFlags_DefaultOpen)) {
    return;
  }
  for (const Field &f : fields) {
    ImGui::DragFloat(f.key, f.value, f.speed, f.min, f.max);
    if (f.help && ImGui::IsItemHovered()) {
      ImGui::SetTooltip("%s", f.help);
    }
  }
#else
  (void)fields;
  (void)title;
#endif
}

} // namespace TuningTable
