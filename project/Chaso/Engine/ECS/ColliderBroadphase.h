#pragma once

// ============================================================================
// ColliderBroadphase
// ----------------------------------------------------------------------------
// ColliderComponent を持つエンティティを DynamicBVH に登録し、
// 「重なっている可能性のある組」だけを高速に列挙する（当たり判定の粗い判定）。
//
// 以前の Scene::ResolveCollisions は全エンティティの総当たり（O(N^2)）で、
// 1 万個では毎フレーム約 5000 万ペアを調べていた。BVH で候補を絞るので
// O(N log N) 程度になる。
//
// 使い方（Scene から）:
//   Sync(entities)                ... フレーム中に 1〜2 回。追加・削除・移動を BVH に反映
//   CollectPairs(...)             ... 重なり候補のペアを entities の添え字で列挙
//   QueryBox(box, cb)             ... 箱と重なる候補を列挙（キャラクター移動の判定用）
//   Refresh(e)                    ... 1 体だけ動かした直後に位置を反映
//
// 注意: QueryBox で受け取る Entry の tr / col 等は「直前の Sync 時点」のポインタ。
//       Sync 以降にエンティティが破棄されている可能性があるので、QueryBox の中では
//       必ず Entry::weak.lock() で生存を確かめてから触ること（Scene が面倒を見る）。
//       CollectPairs は Sync 直後に使う前提（その時点の entities 添え字を返す）。
// ============================================================================

#include "Math/DynamicBVH.h"
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

namespace Chaso {
class Entity;
class TransformComponent;
class ColliderComponent;
class RigidbodyComponent;
class NativeScriptComponent;

/// @class ColliderBroadphase
/// @brief コライダーの粗い判定（ブロードフェーズ）
class ColliderBroadphase {
public:
  /// @struct Entry
  /// @brief 1 エンティティ分の登録情報（Sync 時点のコンポーネントをキャッシュしている）
  struct Entry {
    std::weak_ptr<Entity> weak;            ///< 対象（Sync 後に破棄された場合でも安全に判定できるよう弱参照で持つ）
    Entity *entity = nullptr;              ///< 照合用の生ポインタ（逆参照は weak.lock() 後に行うこと）
    TransformComponent *tr = nullptr;      ///< Sync 時点の Transform
    ColliderComponent *col = nullptr;      ///< Sync 時点の Collider
    RigidbodyComponent *rb = nullptr;      ///< Sync 時点の Rigidbody（無ければ nullptr）
    NativeScriptComponent *nsc = nullptr;  ///< Sync 時点のスクリプト（無ければ nullptr）
    Chaso::Vector3 lastCenter{0.0f, 0.0f, 0.0f}; ///< 前回登録時の中心（移動量の先読み用）
    uint32_t entityId = 0;                 ///< 照合用の ID（ポインタ再利用対策）
    uint32_t stamp = 0;                    ///< 最後に Sync で見つかったときの番号
    uint32_t order = 0;                    ///< entities 配列での添え字
    int32_t proxy = Chaso::DynamicBVH::kNullNode; ///< BVH の葉番号
    bool interesting = false;              ///< 押し出し対象（動的 Rigidbody）か OnCollision を受けるか
    bool inUse = false;                    ///< 使用中か
  };

  /// @brief entities の内容を BVH に反映する
  /// @details 非アクティブ・破棄予定・コライダー無効のエンティティは登録から外す。
  ///          呼び出し後、EntryAt(i) で entities[i] のキャッシュを引ける。
  /// @param entities シーンのエンティティ一覧
  void Sync(const std::vector<std::shared_ptr<Entity>> &entities);

  /// @brief 1 エンティティの位置だけを BVH に反映する（未登録なら何もしない）
  /// @param e 位置を反映するエンティティ
  /// @note Sync が必要な状態（IsDirty()）のときは何もしない。
  void Refresh(Entity *e);

  /// @brief 重なり候補のペアを (i, j)（entities の添え字、i < j、昇順）で列挙する
  /// @param includeAll false なら「片方以上が interesting」なペアだけ（以前のループと同じ絞り込み）
  /// @param out 出力先（clear してから詰める）
  void CollectPairs(bool includeAll, std::vector<std::pair<uint32_t, uint32_t>> &out) const;

  /// @brief box と重なる候補を列挙する
  /// @param box 判定する箱
  /// @param cb  bool(const Entry&)。false を返すと打ち切る
  template <class Callback> void QueryBox(const Chaso::BoundingBox &box, Callback &&cb) const {
    bvh_.Query(box, [&](int32_t proxy) {
      const Entry &en = entries_[bvh_.GetUserData(proxy)];
      return cb(en);
    });
  }

  /// @brief 線分（origin + dir * t, 0 <= t <= maxT）が通る候補を列挙する
  /// @param origin  起点
  /// @param dir     方向（正規化済み）
  /// @param maxT    最大距離
  /// @param inflate 候補の箱を広げる量（レイなら 0、SphereCast なら半径）
  /// @param cb      float(const Entry&, float currentMaxT)。新しい上限を返す（0 以下で打ち切り）
  template <class Callback>
  void QueryRay(const Chaso::Vector3 &origin, const Chaso::Vector3 &dir, float maxT, float inflate,
                Callback &&cb) const {
    bvh_.RayCast(origin, dir, maxT, inflate, [&](int32_t proxy, float currentMaxT) {
      const Entry &en = entries_[bvh_.GetUserData(proxy)];
      return cb(en, currentMaxT);
    });
  }

  /// @brief entities[order] の登録情報を取得する
  /// @param order 直前の Sync に渡した entities の添え字
  /// @return 登録情報（未登録・範囲外なら nullptr）
  const Entry *EntryAt(uint32_t order) const {
    if (order >= orderToEntry_.size()) return nullptr;
    const int32_t idx = orderToEntry_[order];
    return (idx >= 0) ? &entries_[idx] : nullptr;
  }

  /// @brief エンティティの増減があったことを知らせる（次の Query 前に Sync が必要になる）
  void MarkDirty() { dirty_ = true; }

  /// @brief Sync が必要か（一度も Sync していない、または MarkDirty された）
  /// @return Sync が必要なら true
  bool IsDirty() const { return dirty_; }

  /// @brief 直前の Sync に渡した entities の要素数（増減の検出用）
  /// @return entities の要素数
  size_t SyncedEntityCount() const { return orderToEntry_.size(); }

  /// @brief 全登録を破棄する
  void Clear();

  /// @brief 登録数
  /// @return BVH に登録されている葉の数
  int32_t Count() const { return bvh_.GetProxyCount(); }

  /// @brief コライダーのワールド AABB（Scene の判定と同じ式。Capsule は AABB 扱い）
  /// @param tr  エンティティの Transform
  /// @param col エンティティの Collider
  /// @param out 計算した AABB の出力先
  /// @return 有限の値で計算できたら true（NaN / 無限大が混ざったら false）
  static bool ComputeBounds(const TransformComponent &tr, const ColliderComponent &col,
                            Chaso::BoundingBox &out);

  /// @brief BVH の葉を太らせる量（m）
  /// @details ResolveCollisions のループ中に押し出しで少し動いた物同士も候補に残るよう、
  ///          押し出し量（めり込み深さ）より十分大きく取る。
  static constexpr float kFatMargin = 0.25f;

private:
  /// @brief 空き登録を 1 つ確保する（空きが無ければ entries_ を伸ばす）
  /// @return 確保した entries_ の添え字
  int32_t AcquireEntry_();

  /// @brief 登録を解放し、BVH の葉も破棄する
  /// @param idx 解放する entries_ の添え字
  void ReleaseEntry_(int32_t idx);

  Chaso::DynamicBVH bvh_{kFatMargin, 2.0f}; ///< 本体の BVH
  std::vector<Entry> entries_;           ///< 登録情報の配列（解放分は freeEntries_ で再利用する）
  std::vector<int32_t> freeEntries_;     ///< 空いている entries_ の添え字
  std::vector<int32_t> orderToEntry_; ///< entities の添え字 → entries_ の添え字（-1 = 未登録）
  uint32_t stamp_ = 0;                   ///< Sync ごとに増える番号（0 は使わない）
  bool dirty_ = true;                    ///< Sync が必要か
};

} // namespace Chaso
