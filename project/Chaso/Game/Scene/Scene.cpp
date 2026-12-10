#include "Scene.h"
#include "SceneFlow.h"
#include "Prefab.h"
#include "ECS/Entity.h"
#include "ECS/TransformComponent.h"
#include "ECS/LightComponent.h"
#include "ECS/CameraComponent.h"
#include "ECS/ColliderComponent.h"
#include "ECS/RigidbodyComponent.h"
#include "ECS/NativeScriptComponent.h"
#include "ECS/ScriptableEntity.h"
#include "Common/Math/MathUtils.h"
#include "Common/Log/Log.h"
#include "RenderCommon.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <unordered_map>
#include <utility>
#include <string>

namespace Chaso {
void Scene::DrawLightGizmos(uint32_t selectedEntityId) {
#if RC_ENABLE_IMGUI
  if (selectedEntityId == 0) return; // 未選択時は描画しない
  for (auto& e : entities_) {
    if (e->Id() != selectedEntityId) continue;
    if (!e->IsVisible()) continue;
    auto* tr = e->GetComponent<TransformComponent>();
    if (!tr) continue;
    Chaso::Vector3 pos = tr->position;

    // ==========================================================
    // Directional Light — 平行矢印の束（太陽光のイメージ）
    // ==========================================================
    if (auto* dirLight = e->GetComponent<DirectionalLightComponent>()) {
      if (!dirLight->visible) continue;
      Chaso::Vector3 d = Normalize(dirLight->direction);
      float arrowLen = 3.0f;
      float spread  = 1.0f; // 矢印の間隔

      // direction に直交するベクトルを 2 本作る
      Chaso::Vector3 up = {0.0f, 1.0f, 0.0f};
      float dot = d.x * up.x + d.y * up.y + d.z * up.z;
      if (std::abs(dot) > 0.99f) up = {1.0f, 0.0f, 0.0f};

      Chaso::Vector3 right = {
        d.y * up.z - d.z * up.y,
        d.z * up.x - d.x * up.z,
        d.x * up.y - d.y * up.x
      };
      float rLen = std::sqrt(right.x * right.x + right.y * right.y + right.z * right.z);
      if (rLen > 1e-6f) { right.x /= rLen; right.y /= rLen; right.z /= rLen; }

      Chaso::Vector3 upLocal = {
        right.y * d.z - right.z * d.y,
        right.z * d.x - right.x * d.z,
        right.x * d.y - right.y * d.x
      };

      // 中央 + 上下左右の 5 本の平行矢印
      float offsets[][2] = {{0,0}, {1,0}, {-1,0}, {0,1}, {0,-1}};
      for (auto& off : offsets) {
        Chaso::Vector3 origin = {
          pos.x + right.x * off[0] * spread + upLocal.x * off[1] * spread,
          pos.y + right.y * off[0] * spread + upLocal.y * off[1] * spread,
          pos.z + right.z * off[0] * spread + upLocal.z * off[1] * spread
        };
        Chaso::Vector3 tip = {
          origin.x + d.x * arrowLen,
          origin.y + d.y * arrowLen,
          origin.z + d.z * arrowLen
        };
        Chaso::DrawLine3D(origin, tip, dirLight->color, true);

        // 矢じり（先端から斜め 2 本）
        float headLen = 0.5f;
        Chaso::Vector3 back = {-d.x, -d.y, -d.z};
        Chaso::Vector3 h1 = {
          tip.x + (back.x + right.x * 0.4f) * headLen,
          tip.y + (back.y + right.y * 0.4f) * headLen,
          tip.z + (back.z + right.z * 0.4f) * headLen
        };
        Chaso::Vector3 h2 = {
          tip.x + (back.x - right.x * 0.4f) * headLen,
          tip.y + (back.y - right.y * 0.4f) * headLen,
          tip.z + (back.z - right.z * 0.4f) * headLen
        };
        Chaso::DrawLine3D(tip, h1, dirLight->color, true);
        Chaso::DrawLine3D(tip, h2, dirLight->color, true);
      }
    }

    // ==========================================================
    // Point Light — 3 軸リング球
    // ==========================================================
    if (auto* ptLight = e->GetComponent<PointLightComponent>()) {
      if (!ptLight->visible) continue;
      Chaso::DrawSphereRings3D(pos, ptLight->radius, ptLight->color, 32, true);
    }

    // ==========================================================
    // Spot Light — コーン（三角錐）
    // ==========================================================
    if (auto* spLight = e->GetComponent<SpotLightComponent>()) {
      if (!spLight->visible) continue;

      Chaso::Vector3 d = Normalize(spLight->direction);
      float dist = spLight->distance;

      // ライト本体と同じくオフセットを適用した位置を起点にする
      Chaso::Vector3 spotPos = spLight->ResolvePosition(tr->position, tr->rotation);

      // コーンの底面半径 = distance * tan(acos(cosAngle))
      float cosA = spLight->cosAngle;
      if (cosA < 0.001f) cosA = 0.001f;
      if (cosA > 0.999f) cosA = 0.999f;
      float sinA = std::sqrt(1.0f - cosA * cosA);
      float baseRadius = dist * (sinA / cosA);

      // コーン先端
      Chaso::Vector3 tip = {
        spotPos.x + d.x * dist,
        spotPos.y + d.y * dist,
        spotPos.z + d.z * dist
      };

      // 中心線
      Chaso::DrawLine3D(spotPos, tip, spLight->color, true);

      // 直交ベクトル
      Chaso::Vector3 up = {0.0f, 1.0f, 0.0f};
      float dot = d.x * up.x + d.y * up.y + d.z * up.z;
      if (std::abs(dot) > 0.99f) up = {1.0f, 0.0f, 0.0f};

      Chaso::Vector3 right = {
        d.y * up.z - d.z * up.y,
        d.z * up.x - d.x * up.z,
        d.x * up.y - d.y * up.x
      };
      float rLen = std::sqrt(right.x * right.x + right.y * right.y + right.z * right.z);
      if (rLen > 1e-6f) { right.x /= rLen; right.y /= rLen; right.z /= rLen; }

      Chaso::Vector3 upLocal = {
        right.y * d.z - right.z * d.y,
        right.z * d.x - right.x * d.z,
        right.x * d.y - right.y * d.x
      };

      // 底面円 + 4 本の側面線
      constexpr int kSeg = 24;
      constexpr float kPi2 = 6.2831853f;
      Chaso::Vector4 coneColor = {spLight->color.x, spLight->color.y, spLight->color.z, 0.5f};

      Chaso::Vector3 prevPt = {};
      for (int i = 0; i <= kSeg; ++i) {
        float angle = kPi2 * static_cast<float>(i) / static_cast<float>(kSeg);
        float cx = std::cos(angle);
        float cy = std::sin(angle);

        Chaso::Vector3 pt = {
          tip.x + (right.x * cx + upLocal.x * cy) * baseRadius,
          tip.y + (right.y * cx + upLocal.y * cy) * baseRadius,
          tip.z + (right.z * cx + upLocal.z * cy) * baseRadius
        };

        if (i > 0) {
          Chaso::DrawLine3D(prevPt, pt, coneColor, true);
        }
        // 4 本の側面線（0°, 90°, 180°, 270°）
        if (i % (kSeg / 4) == 0 && i < kSeg) {
          Chaso::DrawLine3D(spotPos, pt, spLight->color, true);
        }
        prevPt = pt;
      }
    }

    // ==========================================================
    // Area Light — 四角形 + 法線方向の矢印
    // ==========================================================
    if (auto* arLight = e->GetComponent<AreaLightComponent>()) {
      if (!arLight->visible) continue;

      float hw = arLight->halfWidth;
      float hh = arLight->halfHeight;
      float hr = arLight->range * 0.5f; // range の半分を Z 方向に

      // AABB（ライトの照射ボリューム）
      Chaso::Vector3 mn = {pos.x - hw, pos.y - hh, pos.z - hr};
      Chaso::Vector3 mx = {pos.x + hw, pos.y + hh, pos.z + hr};
      Chaso::DrawAABB3D(mn, mx, arLight->color, true);

      // 法線方向の矢印（Z+ 方向）
      float arrowLen = 1.5f;
      Chaso::Vector3 nTip = {pos.x, pos.y, pos.z + arrowLen};
      Chaso::DrawLine3D(pos, nTip, arLight->color, true);

      // 矢じり
      float hl = 0.3f;
      Chaso::DrawLine3D(nTip, {nTip.x + hl, nTip.y, nTip.z - hl}, arLight->color, true);
      Chaso::DrawLine3D(nTip, {nTip.x - hl, nTip.y, nTip.z - hl}, arLight->color, true);
      Chaso::DrawLine3D(nTip, {nTip.x, nTip.y + hl, nTip.z - hl}, arLight->color, true);
      Chaso::DrawLine3D(nTip, {nTip.x, nTip.y - hl, nTip.z - hl}, arLight->color, true);
    }
  }
#endif
}

void Scene::DrawCameraGizmos(uint32_t selectedEntityId, float aspect) {
#if RC_ENABLE_IMGUI
  if (selectedEntityId == 0 && !showAllGizmos_) return;
  // 全デバッグ描画（showAllGizmos_）中は選択に関係なく全カメラの視錐台を描く
  for (auto& e : entities_) {
    if (!showAllGizmos_ && e->Id() != selectedEntityId) continue;
    if (!e->IsVisible()) continue;
    auto* tr = e->GetComponent<TransformComponent>();
    auto* cam = e->GetComponent<CameraComponent>();
    if (!tr || !cam) continue;

    Chaso::Vector4 frustumColor = {0.5f, 0.8f, 1.0f, 1.0f}; // 水色
    Chaso::DrawFrustum3D(tr->position, tr->rotation,
                      cam->fovY, aspect, cam->nearZ, cam->farZ,
                      frustumColor, true);
  }
#endif
}

void Scene::DrawColliderGizmos(uint32_t selectedEntityId) {
#if RC_ENABLE_IMGUI
  if (selectedEntityId == 0 && !showColliderGizmos_ && !showAllGizmos_) return;
  for (auto& e : entities_) {
    if (!showColliderGizmos_ && !showAllGizmos_ && e->Id() != selectedEntityId) continue;
    if (!e || !e->IsActive() || e->IsPendingDestroy() || !e->IsVisible()) continue;
    auto* tr = e->GetComponent<TransformComponent>();
    auto* col = e->GetComponent<ColliderComponent>();
    if (!tr || !col || !col->IsEnabled()) continue;

    Chaso::Vector4 colColor = {0.2f, 1.0f, 0.2f, 1.0f}; // 黄緑色
    // スケールを反映したコライダー中心のワールド座標を求める（回転は考慮しない）
    Chaso::Vector3 scaledCenter = {
      col->center.x * tr->scale.x,
      col->center.y * tr->scale.y,
      col->center.z * tr->scale.z
    };
    Chaso::Vector3 worldCenter = {
      tr->position.x + scaledCenter.x,
      tr->position.y + scaledCenter.y,
      tr->position.z + scaledCenter.z
    };

    // 球はスケールの最大成分で半径を拡大し、AABB は各軸のスケールを掛けた箱で描く
    // （Capsule はどちらの分岐にも入らず描画されない）
    if (col->shape == ColliderComponent::Shape::Sphere) {
        float maxScale = (std::max)((std::max)(std::abs(tr->scale.x), std::abs(tr->scale.y)), std::abs(tr->scale.z));
        Chaso::DrawSphereRings3D(worldCenter, col->radius * maxScale, colColor, 16, true);
    } else if (col->shape == ColliderComponent::Shape::AABB) {
        Chaso::Vector3 scaledSize = {
            std::abs(col->size.x * tr->scale.x),
            std::abs(col->size.y * tr->scale.y),
            std::abs(col->size.z * tr->scale.z)
        };
        Chaso::Vector3 halfSize = { scaledSize.x * 0.5f, scaledSize.y * 0.5f, scaledSize.z * 0.5f };
        Chaso::Vector3 minPos = { worldCenter.x - halfSize.x, worldCenter.y - halfSize.y, worldCenter.z - halfSize.z };
        Chaso::Vector3 maxPos = { worldCenter.x + halfSize.x, worldCenter.y + halfSize.y, worldCenter.z + halfSize.z };
        Chaso::DrawAABB3D(minPos, maxPos, colColor, true);
    }
  }
#endif
}

// ============================================================
// 当たり判定付き移動（キャラクターコントローラー用）
// ============================================================
namespace {

/// @brief コライダーのワールド空間での形状（AABB / 球）
struct ColliderVolume {
    bool isSphere = false;              ///< 球なら true、AABB なら false
    Chaso::Vector3 center{0.0f, 0.0f, 0.0f}; ///< ワールド空間での中心
    Chaso::Vector3 half{0.0f, 0.0f, 0.0f}; ///< AABB の半サイズ
    float radius = 0.0f;                ///< 球の半径
};

/// @brief エンティティのコライダーをワールド空間の形状に変換する
/// @param e 対象のエンティティ（nullptr なら false）
/// @param overridePos TransformComponent::position の代わりに使う位置
/// @param shrink 形状を内側に縮める量（m）。各寸法は 0.001 未満にならないようクランプする
/// @param out 変換結果の形状を受け取る
/// @return 変換できたら true。エンティティ・Transform・コライダーが無い / 無効なら false
bool BuildColliderVolume(Entity* e, const Chaso::Vector3& overridePos, float shrink,
                         ColliderVolume& out) {
    if (!e) return false;
    auto* tr = e->GetComponent<TransformComponent>();
    auto* col = e->GetComponent<ColliderComponent>();
    if (!tr || !col || !col->IsEnabled()) return false;

    const Chaso::Vector3 scaledCenter = {
        col->center.x * tr->scale.x,
        col->center.y * tr->scale.y,
        col->center.z * tr->scale.z
    };
    out.center = Chaso::Add(overridePos, scaledCenter);

    if (col->shape == ColliderComponent::Shape::Sphere) {
        out.isSphere = true;
        const float maxScale = (std::max)((std::max)(std::abs(tr->scale.x), std::abs(tr->scale.y)),
                                          std::abs(tr->scale.z));
        out.radius = (std::max)(0.001f, col->radius * maxScale - shrink);
    } else {
        // Capsule は未実装のため AABB として扱う
        // （ResolveCollisions の詳細判定では Capsule は判定対象外で、扱いが一致していない点に注意）
        out.isSphere = false;
        out.half = {
            (std::max)(0.001f, std::abs(col->size.x * tr->scale.x * 0.5f) - shrink),
            (std::max)(0.001f, std::abs(col->size.y * tr->scale.y * 0.5f) - shrink),
            (std::max)(0.001f, std::abs(col->size.z * tr->scale.z * 0.5f) - shrink)
        };
    }
    return true;
}

/// @brief 2 つの形状が重なっているか判定する
/// @param a 判定する形状 1
/// @param b 判定する形状 2
/// @return 重なっていれば true
bool VolumesOverlap(const ColliderVolume& a, const ColliderVolume& b) {
    if (!a.isSphere && !b.isSphere) {
        const Chaso::Vector3 minA = Chaso::Sub(a.center, a.half), maxA = Chaso::Add(a.center, a.half);
        const Chaso::Vector3 minB = Chaso::Sub(b.center, b.half), maxB = Chaso::Add(b.center, b.half);
        return Chaso::CheckCollisionAabbAabb(minA, maxA, minB, maxB).hit;
    }
    if (a.isSphere && b.isSphere) {
        return Chaso::CheckCollisionSphereSphere(a.center, a.radius, b.center, b.radius).hit;
    }
    // 球 vs AABB
    const ColliderVolume& s = a.isSphere ? a : b;
    const ColliderVolume& box = a.isSphere ? b : a;
    const Chaso::Vector3 minB = Chaso::Sub(box.center, box.half), maxB = Chaso::Add(box.center, box.half);
    return Chaso::CheckCollisionSphereAabb(s.center, s.radius, minB, maxB).hit;
}

/// @brief ResolveCollisions の距離による粗い除外に足す安全マージン（m）
inline constexpr float kBroadPhaseDistanceMargin = 3.0f;

/// @brief 衝突した 2 体の速度を直す（反発・摩擦）
/// @param rb1   1 体目の剛体（無ければ nullptr）
/// @param dyn1  1 体目が物理で動くか（Rigidbody あり・非 Kinematic）
/// @param rb2   2 体目の剛体
/// @param dyn2  2 体目が物理で動くか
/// @param n     衝突の法線（1 → 2 向き、正規化済み）
/// @details 反発係数・摩擦係数は 2 体のうち大きい方を使う（壁に Rigidbody が無くても、
///          ボール側に設定すれば跳ねる・止まる）。
///          両方とも 0（既定）のときは以前と同じく「相手に向かう速度だけを各自で打ち消す」。
void ApplyContactVelocity(RigidbodyComponent* rb1, bool dyn1, RigidbodyComponent* rb2, bool dyn2,
                          const Chaso::Vector3& n) {
    const float e = (std::max)(rb1 ? rb1->restitution : 0.0f, rb2 ? rb2->restitution : 0.0f);
    const float mu = (std::max)(rb1 ? rb1->friction : 0.0f, rb2 ? rb2->friction : 0.0f);

    if (!(e > 0.0f) && !(mu > 0.0f)) {
        // 以前の挙動（反発も摩擦も無し）
        if (dyn1) {
            const float vDotN = Chaso::Dot(rb1->velocity, n);
            if (vDotN > 0.0f) rb1->velocity = Chaso::Sub(rb1->velocity, Chaso::Mul(n, vDotN)); // e1 が e2 へ向かっている
        }
        if (dyn2) {
            const float vDotN = Chaso::Dot(rb2->velocity, n);
            if (vDotN < 0.0f) rb2->velocity = Chaso::Sub(rb2->velocity, Chaso::Mul(n, vDotN)); // e2 が e1 へ向かっている
        }
        return;
    }

    // 力積による解決（動かない側は質量無限大 = 逆質量 0）
    const float inv1 = dyn1 ? 1.0f / rb1->EffectiveMass() : 0.0f;
    const float inv2 = dyn2 ? 1.0f / rb2->EffectiveMass() : 0.0f;
    const float invSum = inv1 + inv2;
    if (!(invSum > 0.0f)) return;

    const Chaso::Vector3 zero{0.0f, 0.0f, 0.0f};
    Chaso::Vector3 v1 = dyn1 ? rb1->velocity : zero;
    Chaso::Vector3 v2 = dyn2 ? rb2->velocity : zero;
    const Chaso::Vector3 vRel = Chaso::Sub(v2, v1);
    const float vn = Chaso::Dot(vRel, n);
    if (vn >= 0.0f) return; // 離れていく途中なら何もしない

    // 遅い衝突は跳ねさせない（床に置いた物が細かく跳ね続けるのを防ぐ）
    const float eUse = (-vn > PhysicsSettings::Get().bounceThreshold) ? std::clamp(e, 0.0f, 1.0f) : 0.0f;
    const float jn = -(1.0f + eUse) * vn / invSum;
    v1 = Chaso::Sub(v1, Chaso::Mul(n, jn * inv1));
    v2 = Chaso::Add(v2, Chaso::Mul(n, jn * inv2));

    // 摩擦（クーロン摩擦。接線方向の力積を「摩擦係数 × 法線方向の力積」までに抑える）
    if (mu > 0.0f) {
        const Chaso::Vector3 vRel2 = Chaso::Sub(v2, v1);
        const Chaso::Vector3 vt = Chaso::Sub(vRel2, Chaso::Mul(n, Chaso::Dot(vRel2, n)));
        const float vtLen = Chaso::Length(vt);
        if (vtLen > 1e-6f) {
            const Chaso::Vector3 t = Chaso::Mul(vt, 1.0f / vtLen);
            const float jt = (std::max)(-vtLen / invSum, -mu * jn); // 負の値（滑る向きの逆）
            v1 = Chaso::Sub(v1, Chaso::Mul(t, jt * inv1));
            v2 = Chaso::Add(v2, Chaso::Mul(t, jt * inv2));
        }
    }

    if (dyn1) rb1->velocity = v1;
    if (dyn2) rb2->velocity = v2;
}

} // namespace

bool Scene::TestBlockingOverlap(Entity* self, const Chaso::Vector3& testPos, float skin,
                                Entity** hitOut) {
    if (hitOut) *hitOut = nullptr;
    if (!self) return false;

    auto* selfCol = self->GetComponent<ColliderComponent>();
    if (!selfCol || !selfCol->IsEnabled() || selfCol->isTrigger) return false;

    ColliderVolume selfVol;
    if (!BuildColliderVolume(self, testPos, skin, selfVol)) return false;

    // BVH が一度も作られていない（UpdateEntities を通らずに呼ばれた）場合はここで作る
    if (broadphase_.IsDirty()) {
        broadphase_.Sync(entities_);
    }

    // 粗い判定（Broad-phase）: 自身の形状を包む箱と重なる候補だけを BVH から引く。
    // 以前は全エンティティを走査し「XZ 平面で中心から 3m 以内」で絞っていたが、
    // それだと中心が遠い大きな壁（長い塀など）を取りこぼしていた。
    const Chaso::Vector3 selfHalf = selfVol.isSphere
        ? Chaso::Vector3{selfVol.radius, selfVol.radius, selfVol.radius}
        : selfVol.half;
    const Chaso::BoundingBox queryBox = Chaso::BoundingBox::FromCenterHalf(selfVol.center, selfHalf);

    // 重なった相手が複数あるときは、以前と同じく entities_ の並びで最も前のものを返す
    // （MoveWithCollision が「どの障害物にめり込んでいるか」を比べるため、毎回同じ相手を返す必要がある）
    Entity* best = nullptr;
    uint32_t bestOrder = UINT32_MAX;
    broadphase_.QueryBox(queryBox, [&](const ColliderBroadphase::Entry& en) {
        if (en.order >= bestOrder) return true;
        // Sync 以降に破棄されたエンティティを触らないよう、生存を確かめてから使う
        const std::shared_ptr<Entity> other = en.weak.lock();
        if (!other || other.get() == self) return true;
        if (!other->IsActive() || other->IsPendingDestroy()) return true;

        auto* otherCol = other->GetComponent<ColliderComponent>();
        if (!otherCol || !otherCol->IsEnabled() || otherCol->isTrigger) return true;
        // レイヤーマスクが噛み合わない組み合わせは無視する
        if ((selfCol->layer & otherCol->layer) == 0) return true;

        auto* otherTr = other->GetComponent<TransformComponent>();
        if (!otherTr) return true;

        ColliderVolume otherVol;
        if (!BuildColliderVolume(other.get(), otherTr->position, 0.0f, otherVol)) return true;

        if (VolumesOverlap(selfVol, otherVol)) {
            best = other.get(); // entities_ が保持しているので、ここを抜けても生きている
            bestOrder = en.order;
        }
        return true;
    });

    if (best) {
        if (hitOut) *hitOut = best;
        return true;
    }
    return false;
}

Chaso::Vector3 Scene::MoveWithCollision(Entity* self, const Chaso::Vector3& delta, float maxStep,
                                     float skin) {
    Chaso::Vector3 moved{0.0f, 0.0f, 0.0f};
    if (!self) return moved;
    auto* tr = self->GetComponent<TransformComponent>();
    if (!tr) return moved;

    const Chaso::Vector3 startPos = tr->position;

    // コライダーが無い場合は従来通りそのまま移動する
    if (!self->GetComponent<ColliderComponent>()) {
        tr->position = Chaso::Add(startPos, delta);
        return delta;
    }

    // --- 移動量を maxStep 以下に分割する（トンネリング対策の本体）---
    // 分割数 = 最大成分 / maxStep。deltaTime のスパイクで delta が大きくなっても
    // 1 回の判定で進む距離は必ず maxStep 以下に保たれるため、薄い壁も飛び越えない。
    const float maxComponent = (std::max)((std::max)(std::abs(delta.x), std::abs(delta.y)),
                                          std::abs(delta.z));
    if (maxComponent <= 0.0f) return moved;

    const float safeStep = (maxStep > 0.0001f) ? maxStep : 0.1f;
    int steps = static_cast<int>(std::ceil(maxComponent / safeStep));
    if (steps < 1) steps = 1;
    if (steps > 64) steps = 64; // 極端な delta でのコスト爆発を防ぐ上限

    const Chaso::Vector3 step = Chaso::Mul(delta, 1.0f / static_cast<float>(steps));

    for (int i = 0; i < steps; ++i) {
        // このステップ開始時点で既にめり込んでいるか
        Entity* stuckHit = nullptr;
        const bool stuckAtStart = TestBlockingOverlap(self, tr->position, skin, &stuckHit);

        // 軸ごとに個別に試す。ブロックされた軸だけ取り消すので
        // 斜め移動で壁に当たっても残りの成分で壁に沿ってスライドする。
        const float stepAxis[3] = {step.x, step.y, step.z};
        for (int axis = 0; axis < 3; ++axis) {
            if (stepAxis[axis] == 0.0f) continue;

            Chaso::Vector3 candidate = tr->position;
            if (axis == 0) candidate.x += stepAxis[axis];
            else if (axis == 1) candidate.y += stepAxis[axis];
            else candidate.z += stepAxis[axis];

            Entity* candHit = nullptr;
            const bool candOverlap = TestBlockingOverlap(self, candidate, skin, &candHit);

            if (candOverlap) {
                // 通常時：障害物と重なる移動はブロック
                if (!stuckAtStart) {
                    continue;
                }

                // スタック脱出中：別の障害物に当たる場合はブロック
                if (candHit != stuckHit) {
                    continue;
                }

                // スタック中の同一障害物に対して、中心から離れる（脱出する）方向の移動のみ許可
                if (auto* obsTr = stuckHit ? stuckHit->GetComponent<TransformComponent>() : nullptr) {
                    const float curDx = tr->position.x - obsTr->position.x;
                    const float curDz = tr->position.z - obsTr->position.z;
                    const float curDistSq = curDx * curDx + curDz * curDz;

                    const float candDx = candidate.x - obsTr->position.x;
                    const float candDz = candidate.z - obsTr->position.z;
                    const float candDistSq = candDx * candDx + candDz * candDz;

                    // 障害物中心に近づく（さらに深くめり込む）場合はブロック
                    if (candDistSq <= curDistSq) {
                        continue;
                    }
                } else {
                    continue;
                }
            }
            tr->position = candidate;
        }
    }

    moved = Chaso::Sub(tr->position, startPos);
    // 動いたぶんを BVH に反映し、同じフレームで後から動く他のキャラクターの判定に使わせる
    if (moved.x != 0.0f || moved.y != 0.0f || moved.z != 0.0f) {
        broadphase_.Refresh(self);
    }
    return moved;
}

// ============================================================
// 当たり判定クエリ（Raycast / SphereCast / Overlap）
// ============================================================
namespace {

/// @brief 方向ベクトルの長さが 0 とみなす閾値（2 乗）
inline constexpr float kQueryMinDirLenSq = 1e-12f;

/// @brief SphereCast vs AABB の反復で「接した」とみなす距離（m）
inline constexpr float kSweepContactEpsilon = 1e-4f;

/// @brief SphereCast vs AABB の反復の上限回数（かすめるだけの軌道で打ち切るため）
inline constexpr int kSweepMaxIterations = 64;

/// @brief エンティティが絞り込み条件を満たし、判定できる形状を持つかを調べて形状を作る
/// @param e      調べるエンティティ
/// @param filter 絞り込み条件
/// @param out    ワールド空間での形状
/// @return 判定対象なら true
bool BuildQueryVolume(Entity* e, const QueryFilter& filter, ColliderVolume& out) {
    if (!e || e == filter.ignore) return false;
    if (!e->IsActive() || e->IsPendingDestroy()) return false;
    auto* col = e->GetComponent<ColliderComponent>();
    if (!col || !col->IsEnabled()) return false;
    if (col->isTrigger && !filter.includeTriggers) return false;
    if ((col->layer & filter.layerMask) == 0) return false;
    auto* tr = e->GetComponent<TransformComponent>();
    if (!tr) return false;
    return BuildColliderVolume(e, tr->position, 0.0f, out);
}

/// @brief レイと形状の交差（最初に入る位置）
/// @param o     起点
/// @param d     方向（正規化済み）
/// @param maxT  最大距離
/// @param vol   形状
/// @param tOut  当たった距離
/// @param nOut  当たった面の法線
/// @return [0, maxT] で当たれば true
bool RayVsVolume(const Chaso::Vector3& o, const Chaso::Vector3& d, float maxT, const ColliderVolume& vol,
                 float& tOut, Chaso::Vector3& nOut) {
    if (vol.isSphere) {
        const Chaso::Vector3 oc = Chaso::Sub(o, vol.center);
        const float c = Chaso::Dot(oc, oc) - vol.radius * vol.radius;
        if (c <= 0.0f) { // 起点が球の中
            tOut = 0.0f;
            nOut = Chaso::Mul(d, -1.0f);
            return true;
        }
        const float b = Chaso::Dot(oc, d);
        if (b > 0.0f) return false; // 球から遠ざかる向き
        const float disc = b * b - c;
        if (disc < 0.0f) return false;
        const float t = -b - std::sqrt(disc);
        if (t < 0.0f || t > maxT) return false;
        tOut = t;
        nOut = Chaso::SafeNormalize(Chaso::Sub(Chaso::Add(o, Chaso::Mul(d, t)), vol.center), Chaso::Mul(d, -1.0f));
        return true;
    }

    // AABB（スラブ法。どの軸の面から入ったかを覚えて法線にする）
    const float oo[3] = {o.x, o.y, o.z};
    const float dd[3] = {d.x, d.y, d.z};
    const float lo[3] = {vol.center.x - vol.half.x, vol.center.y - vol.half.y, vol.center.z - vol.half.z};
    const float hi[3] = {vol.center.x + vol.half.x, vol.center.y + vol.half.y, vol.center.z + vol.half.z};
    float tEnter = 0.0f;
    float tExit = maxT;
    int enterAxis = -1;
    float enterSign = 0.0f;
    for (int a = 0; a < 3; ++a) {
        if (std::abs(dd[a]) < 1e-8f) {
            if (oo[a] < lo[a] || oo[a] > hi[a]) return false; // 平行かつスラブの外
            continue;
        }
        const float inv = 1.0f / dd[a];
        float tn = (lo[a] - oo[a]) * inv;
        float tf = (hi[a] - oo[a]) * inv;
        float sign = -1.0f; // lo 側の面（法線は -軸）から入る
        if (tn > tf) {
            std::swap(tn, tf);
            sign = 1.0f;    // hi 側の面（法線は +軸）から入る
        }
        if (tn > tEnter) {
            tEnter = tn;
            enterAxis = a;
            enterSign = sign;
        }
        if (tf < tExit) tExit = tf;
        if (tEnter > tExit) return false;
    }
    tOut = tEnter;
    if (enterAxis < 0) {
        nOut = Chaso::Mul(d, -1.0f); // 起点が箱の中
    } else {
        float n[3] = {0.0f, 0.0f, 0.0f};
        n[enterAxis] = enterSign;
        nOut = {n[0], n[1], n[2]};
    }
    return true;
}

/// @brief 点に最も近い AABB 上の点
Chaso::Vector3 ClosestPointOnBox(const Chaso::Vector3& p, const ColliderVolume& box) {
    return {
        std::clamp(p.x, box.center.x - box.half.x, box.center.x + box.half.x),
        std::clamp(p.y, box.center.y - box.half.y, box.center.y + box.half.y),
        std::clamp(p.z, box.center.z - box.half.z, box.center.z + box.half.z)};
}

/// @brief 球を飛ばしたときの形状との最初の接触
/// @param o      球の中心の起点
/// @param r      球の半径
/// @param d      方向（正規化済み）
/// @param maxT   最大距離
/// @param vol    相手の形状
/// @param tOut   接触したときに球の中心が進んだ距離
/// @param pOut   接点（相手の表面上）
/// @param nOut   接点の法線（相手の外向き）
/// @return [0, maxT] で接触すれば true
bool SphereSweepVsVolume(const Chaso::Vector3& o, float r, const Chaso::Vector3& d, float maxT,
                         const ColliderVolume& vol, float& tOut, Chaso::Vector3& pOut, Chaso::Vector3& nOut) {
    if (vol.isSphere) {
        // 半径を足した球に対するレイと同じ
        ColliderVolume grown = vol;
        grown.radius = vol.radius + r;
        if (!RayVsVolume(o, d, maxT, grown, tOut, nOut)) return false;
        pOut = Chaso::Add(vol.center, Chaso::Mul(nOut, vol.radius));
        if (tOut == 0.0f) { // 起点で重なっている：接点は相手の中心から自分へ向かう方向の表面
            nOut = Chaso::SafeNormalize(Chaso::Sub(o, vol.center), Chaso::Mul(d, -1.0f));
            pOut = Chaso::Add(vol.center, Chaso::Mul(nOut, vol.radius));
        }
        return true;
    }

    // 球 vs AABB：保守的前進法（Conservative Advancement）。
    // 「今の球と箱の隙間」だけ進めば決して箱を突き抜けないので、それを繰り返して接触点に寄せる。
    // 点と凸形状の距離は直線上で凸関数なので、隙間が広がり始めたら以後当たらない（早期打ち切り）。
    float t = 0.0f;
    for (int i = 0; i < kSweepMaxIterations; ++i) {
        const Chaso::Vector3 p = Chaso::Add(o, Chaso::Mul(d, t));
        const Chaso::Vector3 q = ClosestPointOnBox(p, vol);
        const Chaso::Vector3 diff = Chaso::Sub(p, q);
        const float dist = Chaso::Length(diff);
        if (dist <= r + kSweepContactEpsilon) {
            tOut = t;
            pOut = q;
            // 球の中心が箱の中にある（dist = 0）ときは進行方向の逆を法線にする
            nOut = (dist > 1e-6f) ? Chaso::Mul(diff, 1.0f / dist) : Chaso::Mul(d, -1.0f);
            return true;
        }
        // 箱から遠ざかっている（距離の微分 >= 0）なら以後は近づかない
        if (Chaso::Dot(d, diff) >= 0.0f) return false;
        t += dist - r;
        if (t > maxT) return false;
    }
    return false; // かすめるだけの軌道で収束しなかった
}

} // namespace

bool Scene::Raycast(const Chaso::Vector3& origin, const Chaso::Vector3& direction, float maxDistance,
                    RaycastHit& outHit, const QueryFilter& filter) {
    if (!(maxDistance > 0.0f) || Chaso::LengthSq(direction) <= kQueryMinDirLenSq) return false;
    const Chaso::Vector3 dir = Chaso::SafeNormalize(direction);
    if (broadphase_.IsDirty()) broadphase_.Sync(entities_);

    bool found = false;
    uint32_t bestOrder = UINT32_MAX;
    broadphase_.QueryRay(origin, dir, maxDistance, 0.0f,
        [&](const ColliderBroadphase::Entry& en, float currentMax) {
            const std::shared_ptr<Entity> e = en.weak.lock();
            ColliderVolume vol;
            if (!e || !BuildQueryVolume(e.get(), filter, vol)) return currentMax;
            float t = 0.0f;
            Chaso::Vector3 n{};
            if (!RayVsVolume(origin, dir, currentMax, vol, t, n)) return currentMax;
            // 同じ距離なら entities_ の並びで前の物（毎回同じ結果になるように）
            if (found && (t > outHit.distance || (t == outHit.distance && en.order > bestOrder))) {
                return currentMax;
            }
            found = true;
            bestOrder = en.order;
            outHit.entity = e.get(); // entities_ が保持しているので、ここを抜けても生きている
            outHit.distance = t;
            outHit.point = Chaso::Add(origin, Chaso::Mul(dir, t));
            outHit.normal = n;
            // これより遠い候補は調べなくてよい（t = 0 だと打ち切りになるので少しだけ残す）
            return (std::max)(t, 1e-6f);
        });
    return found;
}

size_t Scene::RaycastAll(const Chaso::Vector3& origin, const Chaso::Vector3& direction, float maxDistance,
                         std::vector<RaycastHit>& outHits, const QueryFilter& filter) {
    outHits.clear();
    if (!(maxDistance > 0.0f) || Chaso::LengthSq(direction) <= kQueryMinDirLenSq) return 0;
    const Chaso::Vector3 dir = Chaso::SafeNormalize(direction);
    if (broadphase_.IsDirty()) broadphase_.Sync(entities_);

    std::vector<std::pair<uint32_t, RaycastHit>> hits; // (entities_ の添え字, 当たり)
    broadphase_.QueryRay(origin, dir, maxDistance, 0.0f,
        [&](const ColliderBroadphase::Entry& en, float currentMax) {
            const std::shared_ptr<Entity> e = en.weak.lock();
            ColliderVolume vol;
            if (!e || !BuildQueryVolume(e.get(), filter, vol)) return currentMax;
            RaycastHit h;
            if (!RayVsVolume(origin, dir, maxDistance, vol, h.distance, h.normal)) return currentMax;
            h.entity = e.get();
            h.point = Chaso::Add(origin, Chaso::Mul(dir, h.distance));
            hits.emplace_back(en.order, h);
            return currentMax; // 全部欲しいので範囲は縮めない
        });

    std::sort(hits.begin(), hits.end(), [](const auto& a, const auto& b) {
        if (a.second.distance != b.second.distance) return a.second.distance < b.second.distance;
        return a.first < b.first;
    });
    outHits.reserve(hits.size());
    for (auto& [order, h] : hits) outHits.push_back(h);
    return outHits.size();
}

bool Scene::SphereCast(const Chaso::Vector3& origin, float radius, const Chaso::Vector3& direction,
                       float maxDistance, RaycastHit& outHit, const QueryFilter& filter) {
    if (!(radius > 0.0f)) return Raycast(origin, direction, maxDistance, outHit, filter);
    if (!(maxDistance >= 0.0f) || Chaso::LengthSq(direction) <= kQueryMinDirLenSq) return false;
    const Chaso::Vector3 dir = Chaso::SafeNormalize(direction);
    if (broadphase_.IsDirty()) broadphase_.Sync(entities_);

    bool found = false;
    uint32_t bestOrder = UINT32_MAX;
    // maxDistance = 0（その場の重なりだけ調べる）でも BVH を辿れるよう、上限は少しだけ残す
    const float searchMax = (std::max)(maxDistance, 1e-6f);
    broadphase_.QueryRay(origin, dir, searchMax, radius,
        [&](const ColliderBroadphase::Entry& en, float currentMax) {
            const std::shared_ptr<Entity> e = en.weak.lock();
            ColliderVolume vol;
            if (!e || !BuildQueryVolume(e.get(), filter, vol)) return currentMax;
            float t = 0.0f;
            Chaso::Vector3 p{}, n{};
            if (!SphereSweepVsVolume(origin, radius, dir, (std::min)(currentMax, maxDistance), vol, t, p, n)) {
                return currentMax;
            }
            if (found && (t > outHit.distance || (t == outHit.distance && en.order > bestOrder))) {
                return currentMax;
            }
            found = true;
            bestOrder = en.order;
            outHit.entity = e.get();
            outHit.distance = t;
            outHit.point = p;
            outHit.normal = n;
            return (std::max)(t, 1e-6f);
        });
    return found;
}

size_t Scene::OverlapSphere(const Chaso::Vector3& center, float radius, std::vector<Entity*>& out,
                            const QueryFilter& filter) {
    out.clear();
    if (!(radius >= 0.0f)) return 0;
    if (broadphase_.IsDirty()) broadphase_.Sync(entities_);

    ColliderVolume self;
    self.isSphere = true;
    self.center = center;
    self.radius = radius;

    std::vector<std::pair<uint32_t, Entity*>> found;
    broadphase_.QueryBox(Chaso::BoundingBox::FromCenterHalf(center, {radius, radius, radius}),
        [&](const ColliderBroadphase::Entry& en) {
            const std::shared_ptr<Entity> e = en.weak.lock();
            ColliderVolume vol;
            if (!e || !BuildQueryVolume(e.get(), filter, vol)) return true;
            if (VolumesOverlap(self, vol)) found.emplace_back(en.order, e.get());
            return true;
        });
    std::sort(found.begin(), found.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    out.reserve(found.size());
    for (auto& [order, e] : found) out.push_back(e);
    return out.size();
}

size_t Scene::OverlapBox(const Chaso::Vector3& center, const Chaso::Vector3& halfExtents,
                         std::vector<Entity*>& out, const QueryFilter& filter) {
    out.clear();
    ColliderVolume self;
    self.isSphere = false;
    self.center = center;
    self.half = {std::abs(halfExtents.x), std::abs(halfExtents.y), std::abs(halfExtents.z)};
    if (broadphase_.IsDirty()) broadphase_.Sync(entities_);

    std::vector<std::pair<uint32_t, Entity*>> found;
    broadphase_.QueryBox(Chaso::BoundingBox::FromCenterHalf(center, self.half),
        [&](const ColliderBroadphase::Entry& en) {
            const std::shared_ptr<Entity> e = en.weak.lock();
            ColliderVolume vol;
            if (!e || !BuildQueryVolume(e.get(), filter, vol)) return true;
            if (VolumesOverlap(self, vol)) found.emplace_back(en.order, e.get());
            return true;
        });
    std::sort(found.begin(), found.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    out.reserve(found.size());
    for (auto& [order, e] : found) out.push_back(e);
    return out.size();
}

// ScriptableEntity::Raycast / SphereCast の実体（MoveAndSlide と同じ理由でこの翻訳単位に置く）
bool ScriptableEntity::Raycast(const Chaso::Vector3& origin, const Chaso::Vector3& direction,
                               float maxDistance, RaycastHit& outHit, const QueryFilter& filter) {
    Scene* scene = GetScene();
    if (!scene) return false;
    QueryFilter f = filter;
    if (!f.ignore) f.ignore = GetEntity(); // 自分自身には当てない
    return scene->Raycast(origin, direction, maxDistance, outHit, f);
}

bool ScriptableEntity::SphereCast(const Chaso::Vector3& origin, float radius, const Chaso::Vector3& direction,
                                  float maxDistance, RaycastHit& outHit, const QueryFilter& filter) {
    Scene* scene = GetScene();
    if (!scene) return false;
    QueryFilter f = filter;
    if (!f.ignore) f.ignore = GetEntity(); // 自分自身には当てない
    return scene->SphereCast(origin, radius, direction, maxDistance, outHit, f);
}

// ============================================================
// プレハブの生成
// ============================================================

std::shared_ptr<Entity> Scene::InstantiatePrefab(const std::string& path, const Chaso::Vector3* position) {
    const nlohmann::json* prefab = Prefab::Load(path);
    if (!prefab) return nullptr;
    return InstantiatePrefabJson(*prefab, position);
}

std::shared_ptr<Entity> Scene::InstantiatePrefabJson(const nlohmann::json& prefab,
                                                     const Chaso::Vector3* position) {
    // { "entities": [...] } でも、エンティティの配列そのものでも受け付ける
    const nlohmann::json* arr = nullptr;
    if (prefab.is_array()) {
        arr = &prefab;
    } else if (prefab.is_object()) {
        auto it = prefab.find("entities");
        if (it != prefab.end()) arr = &*it;
    }
    if (!arr || !arr->is_array() || arr->empty()) {
        Log::Print("[Prefab] 形式が正しくないため生成できません");
        return nullptr;
    }

    // プレハブ内の GUID を新しい GUID へ付け替える（同じプレハブを何個生成してもぶつからないように）
    std::unordered_map<uint64_t, uint64_t> guidRemap;
    for (const auto& ej : *arr) {
        if (ej.is_object() && ej.contains("guid")) {
            guidRemap[ej["guid"].get<uint64_t>()] = Entity::GenerateGUID();
        }
    }

    std::vector<std::shared_ptr<Entity>> created;
    created.reserve(arr->size());
    Chaso::Vector3 offset{0.0f, 0.0f, 0.0f};
    for (const auto& ej : *arr) {
        if (!ej.is_object()) continue;
        auto entity = std::make_shared<Entity>();
        entity->Deserialize(ej);

        if (auto it = guidRemap.find(entity->Guid()); it != guidRemap.end()) {
            entity->SetGuid(it->second);
        } else {
            entity->SetGuid(Entity::GenerateGUID());
        }
        if (auto it = guidRemap.find(entity->ParentGuid()); it != guidRemap.end()) {
            entity->SetParentGuid(it->second);
        } else {
            entity->SetParentGuid(0); // プレハブの外の親は持ち込まない（ルートはシーン直下に置く）
        }

        auto* tr = entity->GetComponent<TransformComponent>();
        if (created.empty() && position && tr) {
            // ルートを position に置き、子孫も同じだけずらす（位置はワールド座標で持っているため）
            offset = Chaso::Sub(*position, tr->position);
        }
        if (tr) tr->position = Chaso::Add(tr->position, offset);

        if (auto* nsc = entity->GetComponent<NativeScriptComponent>()) {
            nsc->SetScene(this);
            nsc->SetSceneContext(currentContext_);
        }
        created.push_back(std::move(entity));
    }
    if (created.empty()) return nullptr;

    // 更新ループ中に呼ばれても安全なように pendingEntities_ 経由で追加する。
    // ランタイム（モデル・テクスチャ等）の初期化は、スクリプトが CreateEntity した物と同じくその場で行う。
    for (const auto& e : created) AddEntity(e);
    for (const auto& e : created) InitDynamicEntityRuntime(*e);
    return created.front();
}

std::shared_ptr<Entity> ScriptableEntity::InstantiatePrefab(const std::string& path,
                                                            const Chaso::Vector3& position) {
    Scene* scene = GetScene();
    if (!scene) {
        Log::Print("[Script] InstantiatePrefab: シーンが未設定です (" + path + ")");
        return nullptr;
    }
    return scene->InstantiatePrefab(path, &position);
}

// ScriptableEntity::MoveAndSlide の実体。
// 宣言は Engine/ECS/ScriptableEntity.h（Scene は前方宣言のみ）にあるため、
// Scene の完全型が見えるこの翻訳単位で定義する。
Chaso::Vector3 ScriptableEntity::MoveAndSlide(const Chaso::Vector3& delta, float maxStep) {
    Scene* scene = GetScene();
    Entity* e = GetEntity();
    if (!e) return {0.0f, 0.0f, 0.0f};

    if (!scene) {
        // シーン未設定時（単体テスト等）は従来通り直接移動
        if (auto* tr = e->GetComponent<TransformComponent>()) {
            tr->position = Chaso::Add(tr->position, delta);
        }
        return delta;
    }
    return scene->MoveWithCollision(e, delta, maxStep);
}

// ScriptableEntity::RequestSceneChange の実体。
// 宣言は Engine/ECS/ScriptableEntity.h（SceneContext は前方宣言のみ）にあるため、
// SceneContext の完全型が見えるこの翻訳単位で定義する。
//
// 経路は ScriptableEntity -> SceneContext::requestSceneChange -> SceneManager::RequestChange
// の一方向。エンジン層（ECS）がアプリ層（SceneManager）を型として知らずに済む。
bool ScriptableEntity::RequestSceneChange(const std::string& name) {
    return RequestSceneChange(name, SceneTransitions::kDissolve);
}

bool ScriptableEntity::RequestSceneChange(const std::string& name,
                                          const std::string& transition) {
    SceneContext* ctx = GetSceneContext();
    if (!ctx) {
        Log::Print("[Script] RequestSceneChange: SceneContext が未設定です (" + name + ")");
        return false;
    }

    // 編集モード（Stopped）や一時停止中は遷移させない。
    // DataDrivenScene::Update は停止中も dt=0 で UpdateEntities を回すため、
    // 入力トリガで遷移を書くとエディタで編集中に飛んで未保存の変更が消える。
    if (!ctx->IsPlaying()) {
        return false;
    }

    if (!ctx->requestSceneChange) {
        Log::Print("[Script] RequestSceneChange: 受け口が未結線です (" + name + ")");
        return false;
    }

    // 演出名はここで型へ変換する（不明な名前は既定の Dissolve）
    return ctx->requestSceneChange(name, ParseSceneTransition(transition));
}

// ScriptableEntity::LookupTransition / RequestTransition の実体。
// 遷移元は「このスクリプトが載っているシーン」。遷移表は SceneFlow（Resources/SceneFlow.json）。
bool ScriptableEntity::LookupTransition(const std::string& trigger, std::string& outTarget,
                                        std::string& outTransition, const std::string& arg) {
    outTarget.clear();
    outTransition = SceneTransitions::kDissolve;
    Scene* scene = GetScene();
    if (!scene) {
        Log::Print("[Script] LookupTransition: シーンが未設定です (" + trigger + ")");
        return false;
    }
    SceneFlowResult result;
    if (!SceneFlow::Get().Resolve(scene->Name(), trigger, arg, result)) {
        return false;
    }
    outTarget = result.target;
    outTransition = result.transition;
    return true;
}

bool ScriptableEntity::RequestTransition(const std::string& trigger, const std::string& arg) {
    std::string target;
    std::string transition;
    if (!LookupTransition(trigger, target, transition, arg)) {
        return false;
    }
    if (target.empty()) {
        Log::Print("[Script] RequestTransition: 遷移先が空です (" + trigger + ")");
        return false;
    }
    return RequestSceneChange(target, transition);
}

void Scene::ResolveCollisions() {
    // ------------------------------------------------------------------
    // 粗い判定（Broad-phase）: DynamicBVH で「AABB が重なっている可能性のある組」だけを列挙する。
    // 以前は全エンティティの総当たり（O(N^2)）で、1 万個では毎フレーム約 5000 万ペアを調べていた。
    //
    // 処理順は以前の二重ループ（i 昇順 → j 昇順）と同じになるよう、ペアを並べてから回す。
    // 押し出しで位置が変わるのは以前と同じくペアごとに逐次反映される。
    // BVH の葉は ColliderBroadphase::kFatMargin だけ太らせてあるので、
    // このループ中の押し出しで少し動いた物同士も候補から漏れない。
    //
    // 有効／無効・位置などの「状態」は以前どおりペアごとに読む（OnCollision の中で
    // コライダーが無効化される等、同フレーム内の変化を取りこぼさないため）。
    // コンポーネントのポインタは Sync 時点のもの（以前の ColliderCache と同じ扱い）。
    // ------------------------------------------------------------------
    broadphase_.Sync(entities_);

    static std::vector<std::pair<uint32_t, uint32_t>> s_pairs; // 毎フレーム clear して使い回す
    // コライダーデバッグ表示中は全ペアを（接触点を描くため）、それ以外は
    // 「押し出し対象か OnCollision を受けるスクリプトを持つ」側を含むペアだけを調べる
    broadphase_.CollectPairs(showColliderGizmos_, s_pairs);

    for (const auto& [i, j] : s_pairs) {
        auto& e1 = entities_[i];
        if (!e1 || !e1->IsActive() || e1->IsPendingDestroy()) continue;
        const ColliderBroadphase::Entry* c1 = broadphase_.EntryAt(i);
        const ColliderBroadphase::Entry* c2 = broadphase_.EntryAt(j);
        if (!c1 || !c2) continue;

        auto* tr1 = c1->tr;
        auto* col1 = c1->col;
        if (!tr1 || !col1 || !col1->IsEnabled()) continue;

        auto* rb1 = c1->rb;
        auto* nsc1 = c1->nsc;

        // 物理押し出しを行わず、OnCollision コールバックを受け取るスクリプトも無く、
        // コライダーデバッグ表示も無効なペア（壁 vs 壁 など）は何も起きないので最初に弾く。
        // （isKinematic は実行中に変わり得るので、下で改めて判定する。ここは粗い前振り分け）
        if (!c1->interesting && !c2->interesting && !showColliderGizmos_) {
            continue;
        }

        auto& e2 = entities_[j];
        if (!e2 || !e2->IsActive() || e2->IsPendingDestroy()) continue;
        auto* tr2 = c2->tr;
        auto* col2 = c2->col;
        if (!tr2 || !col2 || !col2->IsEnabled()) continue;

        // レイヤーマスクが噛み合わない組み合わせは即スキップ
        if ((col1->layer & col2->layer) == 0) continue;

        auto* rb2 = c2->rb;
        const bool isDynamic1 = (rb1 && !rb1->isKinematic);
        const bool isDynamic2 = (rb2 && !rb2->isKinematic);

        auto* nsc2 = c2->nsc;

        // 物理押し出しを行わず、OnCollision コールバックを受け取るスクリプトも無く、
        // コライダーデバッグ表示も無効なペアは幾何判定を行わずに早期スキップ
        if (!isDynamic1 && !isDynamic2 && !nsc1 && !nsc2 && !showColliderGizmos_) {
            continue;
        }

        // 両者のスケールを反映したコライダー中心のワールド座標を求める
        Chaso::Vector3 scaledCenter1 = {
            col1->center.x * tr1->scale.x,
            col1->center.y * tr1->scale.y,
            col1->center.z * tr1->scale.z
        };
        Chaso::Vector3 center1 = Chaso::Add(tr1->position, scaledCenter1);

        Chaso::Vector3 scaledCenter2 = {
            col2->center.x * tr2->scale.x,
            col2->center.y * tr2->scale.y,
            col2->center.z * tr2->scale.z
        };
        Chaso::Vector3 center2 = Chaso::Add(tr2->position, scaledCenter2);

        // 粗い距離判定（Broad-phase）：互いの最大バウンディング半径＋マージンより離れていれば交差判定をスキップ
        const float approxExtent1 = (col1->shape == ColliderComponent::Shape::Sphere)
            ? (col1->radius * (std::max)({ std::abs(tr1->scale.x), std::abs(tr1->scale.y), std::abs(tr1->scale.z) }))
            : (0.5f * (std::max)({ std::abs(col1->size.x * tr1->scale.x), std::abs(col1->size.y * tr1->scale.y), std::abs(col1->size.z * tr1->scale.z) }));
        const float approxExtent2 = (col2->shape == ColliderComponent::Shape::Sphere)
            ? (col2->radius * (std::max)({ std::abs(tr2->scale.x), std::abs(tr2->scale.y), std::abs(tr2->scale.z) }))
            : (0.5f * (std::max)({ std::abs(col2->size.x * tr2->scale.x), std::abs(col2->size.y * tr2->scale.y), std::abs(col2->size.z * tr2->scale.z) }));
        const float broadDistance = approxExtent1 + approxExtent2 + kBroadPhaseDistanceMargin;
        const float broadDistanceSq = broadDistance * broadDistance;
        const float dx = center1.x - center2.x;
        const float dy = center1.y - center2.y;
        const float dz = center1.z - center2.z;
        if (dx * dx + dy * dy + dz * dz > broadDistanceSq) continue;

        // 形状の組み合わせごとに詳細判定（Narrow-phase）を行う。
        // Capsule を含む組み合わせはどの分岐にも入らず、result.hit は false のまま。
        Chaso::CollisionResult result;
        bool reverseNormal = false;

        if (col1->shape == ColliderComponent::Shape::Sphere && col2->shape == ColliderComponent::Shape::Sphere) {
            float r1 = col1->radius * (std::max)((std::max)(std::abs(tr1->scale.x), std::abs(tr1->scale.y)), std::abs(tr1->scale.z));
            float r2 = col2->radius * (std::max)((std::max)(std::abs(tr2->scale.x), std::abs(tr2->scale.y)), std::abs(tr2->scale.z));
            result = Chaso::CheckCollisionSphereSphere(center1, r1, center2, r2);
        } else if (col1->shape == ColliderComponent::Shape::AABB && col2->shape == ColliderComponent::Shape::AABB) {
            Chaso::Vector3 h1 = { std::abs(col1->size.x * tr1->scale.x * 0.5f), std::abs(col1->size.y * tr1->scale.y * 0.5f), std::abs(col1->size.z * tr1->scale.z * 0.5f) };
            Chaso::Vector3 h2 = { std::abs(col2->size.x * tr2->scale.x * 0.5f), std::abs(col2->size.y * tr2->scale.y * 0.5f), std::abs(col2->size.z * tr2->scale.z * 0.5f) };
            Chaso::Vector3 min1 = Chaso::Sub(center1, h1); Chaso::Vector3 max1 = Chaso::Add(center1, h1);
            Chaso::Vector3 min2 = Chaso::Sub(center2, h2); Chaso::Vector3 max2 = Chaso::Add(center2, h2);
            result = Chaso::CheckCollisionAabbAabb(min1, max1, min2, max2);
        } else if (col1->shape == ColliderComponent::Shape::Sphere && col2->shape == ColliderComponent::Shape::AABB) {
            float r1 = col1->radius * (std::max)((std::max)(std::abs(tr1->scale.x), std::abs(tr1->scale.y)), std::abs(tr1->scale.z));
            Chaso::Vector3 h2 = { std::abs(col2->size.x * tr2->scale.x * 0.5f), std::abs(col2->size.y * tr2->scale.y * 0.5f), std::abs(col2->size.z * tr2->scale.z * 0.5f) };
            Chaso::Vector3 min2 = Chaso::Sub(center2, h2); Chaso::Vector3 max2 = Chaso::Add(center2, h2);
            result = Chaso::CheckCollisionSphereAabb(center1, r1, min2, max2);
        } else if (col1->shape == ColliderComponent::Shape::AABB && col2->shape == ColliderComponent::Shape::Sphere) {
            float r2 = col2->radius * (std::max)((std::max)(std::abs(tr2->scale.x), std::abs(tr2->scale.y)), std::abs(tr2->scale.z));
            Chaso::Vector3 h1 = { std::abs(col1->size.x * tr1->scale.x * 0.5f), std::abs(col1->size.y * tr1->scale.y * 0.5f), std::abs(col1->size.z * tr1->scale.z * 0.5f) };
            Chaso::Vector3 min1 = Chaso::Sub(center1, h1); Chaso::Vector3 max1 = Chaso::Add(center1, h1);
            result = Chaso::CheckCollisionSphereAabb(center2, r2, min1, max1);
            reverseNormal = true; // 球→AABB の法線＝ 2→1 向きなので、後で 1→2 向きに反転する
        }

        if (result.hit) {
            // コールバック呼び出し
            if (nsc1) {
                for (auto& entry : nsc1->scripts) {
                    if (entry.instance) entry.instance->OnCollision(e2.get(), result.contactPoint);
                }
            }
            if (nsc2) {
                for (auto& entry : nsc2->scripts) {
                    if (entry.instance) entry.instance->OnCollision(e1.get(), result.contactPoint);
                }
            }

            // 衝突位置のデバッグ描画
            if (showColliderGizmos_) {
                Chaso::DrawSphereRings3D(result.contactPoint, 0.5f, {1.0f, 0.0f, 0.0f, 1.0f}, 8, false);
            }

            // Trigger の場合は物理的な押し出しを行わない
            if (col1->isTrigger || col2->isTrigger) continue;

            // 両方とも動かない場合は物理解決をスキップ
            if (!isDynamic1 && !isDynamic2) continue;

            // 法線を e1 → e2 向きにそろえる
            Chaso::Vector3 normal = reverseNormal ? Chaso::Mul(result.normal, -1.0f) : result.normal;

            // めり込み量の押し出し配分を求める。
            // 両方動的なら相手の質量比で分け（軽い方が多く動く）、片方だけ動的ならその側が全量を負う。
            float m1 = rb1 ? rb1->mass : 1.0f;
            float m2 = rb2 ? rb2->mass : 1.0f;
            float ratio1 = 0.0f;
            float ratio2 = 0.0f;

            if (isDynamic1 && isDynamic2) {
                if (m1 + m2 > 0.0f) {
                    ratio1 = m2 / (m1 + m2);
                    ratio2 = m1 / (m1 + m2);
                } else {
                    ratio1 = 0.5f; ratio2 = 0.5f;
                }
            } else if (isDynamic1) {
                ratio1 = 1.0f; ratio2 = 0.0f;
            } else if (isDynamic2) {
                ratio1 = 0.0f; ratio2 = 1.0f;
            }

            Chaso::Vector3 push1 = Chaso::Mul(normal, -result.depth * ratio1);
            Chaso::Vector3 push2 = Chaso::Mul(normal, result.depth * ratio2);

            // 押し出したうえで、速度を衝突に合わせて直す（反発・摩擦）
            if (isDynamic1) tr1->position = Chaso::Add(tr1->position, push1);
            if (isDynamic2) tr2->position = Chaso::Add(tr2->position, push2);
            ApplyContactVelocity(rb1, isDynamic1, rb2, isDynamic2, normal);
        }
    }
}

} // namespace Chaso
