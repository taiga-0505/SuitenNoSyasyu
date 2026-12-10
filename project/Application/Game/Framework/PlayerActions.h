#pragma once
#include "ECS/Entity.h"
#include "Engine/Common/Math/MathTypes.h"
#include <cstdint>
#include <vector>

/// @brief 自機のアクション（弾き返し・大墨）と敵弾のあいだの受け渡し
/// @details 敵弾のスクリプト（FeatherScript / InkBlobScript / WaterBullet の敵弾）と
///          自機（RailShooterController）は互いを知らないので、ここを通して伝える。
///
///   - 撃ち手：敵弾を出すときに SetOwner() で撃った敵を弾に書いておく。
///   - 弾き返し：敵弾が自機の弾に撃ち落とされたら PushDeflect() で位置と撃ち手を積む。
///               自機が毎フレーム TakeDeflects() で受け取り、撃ち手へ追尾する墨弾を返す。
///   - 大墨：自機が撃つたびに BombSerial() を 1 増やす。敵弾は生まれたときの番号を覚えておき、
///           番号が変わっていたら（＝大墨を撃たれたら）その場で消える。
namespace PlayerActions {

/// @brief 撃ち落とされた敵弾 1 発ぶん
struct Deflect {
  Chaso::Vector3 position{0.0f, 0.0f, 0.0f}; ///< 撃ち落とされた位置（ワールド座標）
  uint64_t owner = 0;                     ///< 撃った敵の GUID（分からなければ 0）
};

/// @brief まだ自機が受け取っていない弾き返しの一覧
/// @return 一覧（自機が TakeDeflects で空にする）
inline std::vector<Deflect> &DeflectQueue() {
  static std::vector<Deflect> s_queue;
  return s_queue;
}

/// @brief 敵弾が撃ち落とされたことを積む
/// @param position 撃ち落とされた位置
/// @param owner    撃った敵の GUID（GetOwner の値。分からなければ 0）
inline void PushDeflect(const Chaso::Vector3 &position, uint64_t owner) {
  auto &q = DeflectQueue();
  if (q.size() < 64) q.push_back({position, owner}); // 取りこぼし防止の上限（自機がいないシーンで溜まり続けない）
}

/// @brief 積まれた弾き返しを受け取り、一覧を空にする
/// @param out 受け取り先（前の中身は消える）
inline void TakeDeflects(std::vector<Deflect> &out) {
  out.clear();
  out.swap(DeflectQueue());
}

/// @brief 大墨の通し番号（撃つたびに増える）
/// @return 通し番号への参照
inline uint32_t &BombSerial() {
  static uint32_t s_serial = 0;
  return s_serial;
}

/// @brief 弾に撃ち手（撃った敵）の GUID を書く（タグは int なので上下 32bit に分ける）
/// @param bullet 弾のエンティティ
/// @param owner  撃った敵の GUID
inline void SetOwner(Chaso::Entity &bullet, uint64_t owner) {
  bullet.SetTag("owner_lo", static_cast<int>(static_cast<uint32_t>(owner & 0xFFFFFFFFull)));
  bullet.SetTag("owner_hi", static_cast<int>(static_cast<uint32_t>(owner >> 32)));
}

/// @brief 弾に書かれた撃ち手の GUID を読む
/// @param bullet 弾のエンティティ
/// @return 撃った敵の GUID（書かれていなければ 0）
inline uint64_t GetOwner(const Chaso::Entity &bullet) {
  const uint64_t lo = static_cast<uint32_t>(bullet.GetTagInt("owner_lo", 0));
  const uint64_t hi = static_cast<uint32_t>(bullet.GetTagInt("owner_hi", 0));
  return lo | (hi << 32);
}

/// @brief 自機の追尾弾に狙う敵の GUID を書く（WaterBullet が読む）
/// @param bullet 自機の弾のエンティティ
/// @param target 狙う敵の GUID（0 で追尾しない）
inline void SetHomingTarget(Chaso::Entity &bullet, uint64_t target) {
  bullet.SetTag("homing_lo", static_cast<int>(static_cast<uint32_t>(target & 0xFFFFFFFFull)));
  bullet.SetTag("homing_hi", static_cast<int>(static_cast<uint32_t>(target >> 32)));
}

/// @brief 自機の弾に書かれた追尾先の GUID を読む
/// @param bullet 自機の弾のエンティティ
/// @return 狙う敵の GUID（追尾しないなら 0）
inline uint64_t GetHomingTarget(const Chaso::Entity &bullet) {
  const uint64_t lo = static_cast<uint32_t>(bullet.GetTagInt("homing_lo", 0));
  const uint64_t hi = static_cast<uint32_t>(bullet.GetTagInt("homing_hi", 0));
  return lo | (hi << 32);
}

} // namespace PlayerActions
